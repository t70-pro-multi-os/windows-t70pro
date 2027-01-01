// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// UMDF2 SensorsCx driver for the MT6789 SCP sensor hub (ACPI SNS0).
//
// Firmware (ScpBootDxe) starts the SCP; SNS0 is present only when it did.
// This driver speaks the stock sensorhub protocol over mailbox 2:
//   prepare: READY handshake, ring headers for the six shared-memory
//            payloads, SHARE_MEMORY, TIMESYNC, LIST, stored calibration
//            (CONFIG), then one SensorsCx sensor per listed hub type;
//   running: the passive interrupt captures mailbox notifications. One
//            worker drains the shared rings and reports converted samples;
//   power:   S0 idle retains requested wake sensors with the stock
//            notification mask. D0 entry also restores ordinary streams.
//            In D0 the time sync repeats every 10 s, as stock.
// Mailbox words are only touched with aligned 32-bit accesses.
//
#define WIN32_NO_STATUS
#include <windows.h>
#define T70_TRACE_DRIVER "MtkSensors"
#define T70_TRACE_FAILURES_ONLY
#define T70_TRACE_UMDF
#include "../Tools/T70DriverTrace.h"
#undef T70_TRACE_UMDF
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <wdf.h>
#include <cfgmgr32.h>
#include "../MtkSpm/ScpAwakeIo.h"
#include <sensorscx.h>
#include <sensorsutils.h>
#include "ScpHub.h"
#include "SensorReport.h"
#include "Diagnostics.h"
#include "../Tools/T70UserDelay.h"

#define SNS_CFG_BYTES 0x1000U
#define SNS_DATA_BYTES 0x100000U
#define SNS_AUX_BYTES 0x13200U
/* Stock sensor/2.0/sensorhub limits. */
#define SNS_ACK_MS 100U       /* ipi_comm.c:92 */
#define SNS_ACK_ATTEMPTS 11U  /* sensor_comm.c:95-108: ten retries */
#define SNS_BUSY_MS 10U       /* ipi_comm.c:56-59: ten 1 ms sleeps */
#define SNS_READY_MS 5000U    /* ready.c:85 */
#define SNS_PNP_READY_MS 20U /* quick mailbox handshake before deferred recovery */
#define SNS_READY_RETRIES 2U
#define SNS_READY_RECHECK_MS 1000U
#define SNS_AWAKE_IO_MS 2000U /* exceeds the provider's 1 s acknowledgement budget */
#define SNS_LIST_MS 100U      /* sensor_list.c:73 */
#define SNS_LIST_ATTEMPTS 4U  /* sensor_list.c:123-128: three retries */
#define SNS_SYNC_MS 10000U    /* timesync.c:217 */
#define SNS_CATALOG_REFRESHES 3U
#define SNS_CATALOG_RECHECK_MS 500U
#define SNS_QUEUE 24U
#define SNS_MAX_DATA 7U
#define SNS_MAX_SENSORS (MTK_HUB_TYPE_LIMIT - 1U)
#define SNS_MAX_PROPERTIES 7U
#define SNS_MAX_ENUM 8U
#define SNS_MBOX_GSIV 502U
#define SNS_MAX_THRESHOLDS 3U
#define SNS_MAX_FIELD_PROPERTIES 3U
#define SNS_CAL_MAX 48U
#define SNS_MAX_ITEM_LAG_NS 2000000000LL
/* All accelerometer variants in the stock T70 SensorListV2 advertise this maximum. */
#define SNS_STOCK_ACCEL_FIFO_SAMPLES 4500U

#define SNS_LIST_BYTES(Count) (FIELD_OFFSET(SENSOR_COLLECTION_LIST, List) + (Count) * sizeof(SENSOR_VALUE_PAIR))
#define SNS_KEYS_BYTES(Count) (FIELD_OFFSET(SENSOR_PROPERTY_LIST, List) + (Count) * sizeof(PROPERTYKEY))

typedef union { SENSOR_COLLECTION_LIST List; UCHAR Bytes[SNS_LIST_BYTES(SNS_MAX_DATA)]; } SNS_DATA_LIST;
typedef union { SENSOR_COLLECTION_LIST List; UCHAR Bytes[SNS_LIST_BYTES(SNS_MAX_ENUM)]; } SNS_ENUM_LIST;
typedef union { SENSOR_COLLECTION_LIST List; UCHAR Bytes[SNS_LIST_BYTES(SNS_MAX_PROPERTIES)]; } SNS_PROPERTY_LIST;
typedef union { SENSOR_COLLECTION_LIST List; UCHAR Bytes[SNS_LIST_BYTES(SNS_MAX_THRESHOLDS)]; } SNS_THRESHOLD_LIST;
typedef union { SENSOR_COLLECTION_LIST List; UCHAR Bytes[SNS_LIST_BYTES(SNS_MAX_FIELD_PROPERTIES)]; } SNS_FIELD_LIST;
typedef union { SENSOR_PROPERTY_LIST List; UCHAR Bytes[SNS_KEYS_BYTES(SNS_MAX_DATA)]; } SNS_KEY_LIST;

typedef enum { SnsCfg = 0, SnsMbox, SnsData, SnsAux, SnsRegionCount } SNS_REGION;

typedef struct _SNS_DEVICE SNS_DEVICE;

typedef struct {
    uint32_t Write;
    BOOLEAN Pending;
    int64_t ScpNs;
    LONGLONG FileTime;
} SNS_NOTIFICATION;

typedef struct {
    SNS_DEVICE *Device;
    MTK_WIN_SENSOR Kind;
    uint8_t HubType;
    BOOLEAN Created;
    BOOLEAN ZtsPressure;
    BOOLEAN Started;
    BOOLEAN Enabled;
    BOOLEAN WakeRequested;
    BOOLEAN IdleReference;
    BOOLEAN TimingDirty;
    BOOLEAN StopPending; /* last control may have left a producer running */
    SENSOROBJECT Object;
    MTK_REPORT_STATE Report;
    ULONG BatchLatencyMs; /* Requested SensorsCx policy, including across D0. */
    ULONG BatchFifoSamples;
    uint64_t MaxBatchLatencyNs; /* Include previously enabled batches still in flight. */
    /* Pedometer: last hub count and accumulated walking time. */
    BOOLEAN StepHave;
    uint32_t StepLast;
    uint64_t StepTimeNs;
    int64_t StepDurationMs;
    GUID TypeGuid;
    GUID SubTypeGuid;
    GUID CategoryGuid;
    GUID UniqueId;
    WCHAR Manufacturer[17];
    WCHAR Model[17];
    SNS_ENUM_LIST Enumeration;
    SNS_PROPERTY_LIST Properties;
    SNS_KEY_LIST Fields;
    SNS_DATA_LIST Data;
} SNS_SENSOR;

typedef struct {
    SNS_SENSOR *Sensor;
} SNS_SENSOR_CONTEXT;

typedef struct {
    unsigned Count;
    struct { SENSOROBJECT Object; SNS_DATA_LIST Data; } Entry[SNS_QUEUE];
} SNS_QUEUE_LIST;

struct _SNS_DEVICE {
    WDFDEVICE Device;
    WDFWAITLOCK Lock;
    WDFTIMER SyncTimer;
    WDFWORKITEM ServiceWork;
    WDFWORKITEM StoreWork;
    volatile LONG StoreState; /* 0 idle, 1 writing, 2 write requested */
    BOOLEAN InD0;
    BOOLEAN ServiceReady;
    BOOLEAN ServiceQueued;
    BOOLEAN IdleConfigured;
    BOOLEAN WakeInterrupt;
    BOOLEAN WakeArmed;
    BOOLEAN IdleWithWake;     /* R6: hundreds of short S0 idle cycles per hour */
    uint32_t LastArmMask;
    WDFINTERRUPT Interrupt;
    PVOID Base[SnsRegionCount];
    SIZE_T Bytes[SnsRegionCount];
    PHYSICAL_ADDRESS Phys[SnsRegionCount];
    MTK_HUB_LINK Link;
    MTK_HUB_RING Rings[MtkHubPayloadCount];
    MTK_HUB_LIST List;
    MTK_HUB_LIST ListReply;
    unsigned CatalogRefreshes;
    unsigned LateListChecks; /* piggyback on existing time sync ticks */
    unsigned UnmaskAttempts; /* a new driver object can inherit a masked SCP */
    uint8_t ListBytes[0x1000];
    BOOLEAN HubUp;          /* bring-up completed */
    BOOLEAN StartupPending; /* mapped, waiting for READY to bring the hub up */
    unsigned ReadyRetries;
    WDFIOTARGET AwakeTarget;
    BOOLEAN Running;        /* READY handling restarts the hub */
    BOOLEAN ReadySeen;
    BOOLEAN ListPending;
    BOOLEAN ListSeen;
    BOOLEAN Masked;
    BOOLEAN ClockRestored; /* successful pre-LIST sync while notifications are masked */
    BOOLEAN RestartPending; /* the SCP restarted and is not set up again yet */
    BOOLEAN HibernateExit;  /* set in D0Exit for S4/Fast Startup resume */
    uint32_t ListWrite;
    SNS_NOTIFICATION Events[2]; /* ordinary and super rings, independent cursors */
    int LastAckStatus;
    uint8_t Cal[MTK_HUB_TYPE_LIMIT][SNS_CAL_MAX];
    BOOLEAN CalValid[MTK_HUB_TYPE_LIMIT];
    BOOLEAN CalDirty[MTK_HUB_TYPE_LIMIT];
    /* The first slots keep the stock ordering. Additional hub types each
     * get one slot, keyed by their wire ID for the lifetime of this device. */
    ULONG ScalarBytes[SNS_MAX_THRESHOLDS + 1U];
    ULONG StepThresholdBytes;
    unsigned SensorSlots;
    unsigned NextStop;
    SNS_SENSOR Sensors[SNS_MAX_SENSORS];
    SNS_SENSOR *ByType[MTK_HUB_TYPE_LIMIT];
    MTK_SENSORS_DIAG Diag;
    /* Only the scheduled service worker dispatches these reports. */
    SNS_QUEUE_LIST Queue;
};

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(SNS_DEVICE, SnsDeviceContext)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(SNS_SENSOR_CONTEXT, SnsSensorContext)

EVT_WDF_DRIVER_DEVICE_ADD SnsDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE SnsPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE SnsReleaseHardware;
EVT_WDF_TIMER SnsSyncTimer;
EVT_WDF_WORKITEM SnsServiceWork;
EVT_WDF_WORKITEM SnsStoreWork;
EVT_WDF_DEVICE_D0_ENTRY SnsD0Entry;
EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED SnsD0Ready;
EVT_WDF_DEVICE_D0_EXIT SnsD0Exit;
EVT_WDF_DEVICE_ARM_WAKE_FROM_S0 SnsArmWake;
EVT_WDF_DEVICE_DISARM_WAKE_FROM_S0 SnsDisarmWake;
EVT_WDF_DEVICE_WAKE_FROM_S0_TRIGGERED SnsWakeTriggered;
EVT_WDF_INTERRUPT_ISR SnsIsr;
EVT_SENSOR_DRIVER_START_SENSOR SnsStart;
EVT_SENSOR_DRIVER_STOP_SENSOR SnsStop;
EVT_SENSOR_DRIVER_ENABLE_WAKE SnsEnableWake;
EVT_SENSOR_DRIVER_DISABLE_WAKE SnsDisableWake;
EVT_SENSOR_DRIVER_GET_SUPPORTED_DATA_FIELDS SnsGetFields;
EVT_SENSOR_DRIVER_GET_DATA_FIELD_PROPERTIES SnsGetFieldProperties;
EVT_SENSOR_DRIVER_GET_PROPERTIES SnsGetProperties;
EVT_SENSOR_DRIVER_GET_DATA_INTERVAL SnsGetInterval;
EVT_SENSOR_DRIVER_SET_DATA_INTERVAL SnsSetInterval;
EVT_SENSOR_DRIVER_SET_BATCH_LATENCY SnsSetBatchLatency;
EVT_SENSOR_DRIVER_GET_DATA_THRESHOLDS SnsGetThresholds;
EVT_SENSOR_DRIVER_SET_DATA_THRESHOLDS SnsSetThresholds;
EVT_SENSOR_DRIVER_DEVICE_IO_CONTROL SnsIoControl;

// ---- Static sensor description -------------------------------------------

typedef struct {
    uint8_t HubType;
    const GUID *Type;
    const GUID *Category;
    uint8_t DataCount;              /* including the timestamp */
    const PROPERTYKEY *Data[SNS_MAX_DATA];
    const PROPERTYKEY *Thresholds[SNS_MAX_THRESHOLDS];
    /* Range of the vector fields (Windows units), from the stock HAL limits. */
    float Range;
    float Resolution;
} SNS_KIND;

/* Stock sensors.mt6789.so limits: accelerometer 39.2266 m/s^2 (4 g) at
 * 0.0012 m/s^2, gyroscope 34.9066 rad/s (2000 deg/s) at 0.0011 rad/s,
 * magnetometer 4912 uT at 0.15 uT, light 65535 lux at 1 lux. */
static const SNS_KIND SnsKinds[MtkWinHubCustom + 1] = {
    [MtkWinAccelerometer] = { MtkHubAccelerometer, &GUID_SensorType_Accelerometer3D, &GUID_SensorCategory_Motion, 4,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_AccelerationX_Gs, &PKEY_SensorData_AccelerationY_Gs, &PKEY_SensorData_AccelerationZ_Gs },
        { &PKEY_SensorData_AccelerationX_Gs, &PKEY_SensorData_AccelerationY_Gs, &PKEY_SensorData_AccelerationZ_Gs },
        4.0f, 0.0012f / MTK_STANDARD_GRAVITY },
    [MtkWinGyrometer] = { MtkHubGyroscope, &GUID_SensorType_Gyrometer3D, &GUID_SensorCategory_Motion, 4,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_AngularVelocityX_DegreesPerSecond,
          &PKEY_SensorData_AngularVelocityY_DegreesPerSecond, &PKEY_SensorData_AngularVelocityZ_DegreesPerSecond },
        { &PKEY_SensorData_AngularVelocityX_DegreesPerSecond, &PKEY_SensorData_AngularVelocityY_DegreesPerSecond,
          &PKEY_SensorData_AngularVelocityZ_DegreesPerSecond },
        2000.0f, 0.0011f * MTK_DEGREES_PER_RADIAN },
    [MtkWinMagnetometer] = { MtkHubMagnetometer, &GUID_SensorType_Magnetometer3D, &GUID_SensorCategory_Orientation, 5,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_MagneticFieldStrengthX_Microteslas,
          &PKEY_SensorData_MagneticFieldStrengthY_Microteslas, &PKEY_SensorData_MagneticFieldStrengthZ_Microteslas,
          &PKEY_SensorData_MagnetometerAccuracy },
        { &PKEY_SensorData_MagneticFieldStrengthX_Microteslas, &PKEY_SensorData_MagneticFieldStrengthY_Microteslas,
          &PKEY_SensorData_MagneticFieldStrengthZ_Microteslas },
        4912.0f, 0.15f },
    [MtkWinAmbientLight] = { MtkHubLight, &GUID_SensorType_AmbientLight, &GUID_SensorCategory_Light, 2,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_LightLevel_Lux },
        { &PKEY_SensorData_LightLevel_Lux, &PKEY_SensorData_LightLevel_Lux_Threshold_AbsoluteDifference },
        65535.0f, 1.0f },
    [MtkWinProximity] = { MtkHubProximity, &GUID_SensorType_Proximity, &GUID_SensorCategory_Biometric, 2,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_ProximityDetection },
        { NULL }, 0.0f, 0.0f },
    [MtkWinPedometer] = { MtkHubStepCounter, &GUID_SensorType_Pedometer, &GUID_SensorCategory_Motion, 5,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_PedometerReset, &PKEY_SensorData_PedometerStepType,
          &PKEY_SensorData_PedometerStepCount, &PKEY_SensorData_PedometerStepDuration_Ms },
        { &PKEY_SensorData_PedometerStepCount }, 0.0f, 0.0f },
    [MtkWinOrientation] = { MtkHubRotationVector, &GUID_SensorType_Orientation, &GUID_SensorCategory_Orientation, 7,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_QuaternionX, &PKEY_SensorData_QuaternionY,
          &PKEY_SensorData_QuaternionZ, &PKEY_SensorData_QuaternionW, &PKEY_SensorData_MagnetometerAccuracy,
          &PKEY_SensorData_DeclinationAngle_Degrees },
        { &PKEY_SensorData_RotationAngle_Degrees }, 0.0f, 0.0f },
    [MtkWinRelativeOrientation] = { MtkHubGameRotationVector, &GUID_SensorType_RelativeOrientation, &GUID_SensorCategory_Orientation, 5,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_QuaternionX, &PKEY_SensorData_QuaternionY,
          &PKEY_SensorData_QuaternionZ, &PKEY_SensorData_QuaternionW },
        { &PKEY_SensorData_RotationAngle_Degrees }, 0.0f, 0.0f },
    [MtkWinGeomagneticOrientation] = { MtkHubGeomagneticRotationVector, &GUID_SensorType_GeomagneticOrientation,
        &GUID_SensorCategory_Orientation, 7,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_QuaternionX, &PKEY_SensorData_QuaternionY,
          &PKEY_SensorData_QuaternionZ, &PKEY_SensorData_QuaternionW, &PKEY_SensorData_MagnetometerAccuracy,
          &PKEY_SensorData_DeclinationAngle_Degrees },
        { &PKEY_SensorData_RotationAngle_Degrees }, 0.0f, 0.0f },
    [MtkWinGravityVector] = { MtkHubGravity, &GUID_SensorType_GravityVector, &GUID_SensorCategory_Motion, 4,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_AccelerationX_Gs, &PKEY_SensorData_AccelerationY_Gs, &PKEY_SensorData_AccelerationZ_Gs },
        { &PKEY_SensorData_AccelerationX_Gs, &PKEY_SensorData_AccelerationY_Gs, &PKEY_SensorData_AccelerationZ_Gs },
        4.0f, 0.0012f / MTK_STANDARD_GRAVITY },
    [MtkWinLinearAccelerometer] = { MtkHubLinearAcceleration, &GUID_SensorType_LinearAccelerometer, &GUID_SensorCategory_Motion, 4,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_AccelerationX_Gs, &PKEY_SensorData_AccelerationY_Gs, &PKEY_SensorData_AccelerationZ_Gs },
        { &PKEY_SensorData_AccelerationX_Gs, &PKEY_SensorData_AccelerationY_Gs, &PKEY_SensorData_AccelerationZ_Gs },
        4.0f, 0.0012f / MTK_STANDARD_GRAVITY },
    [MtkWinSimpleOrientation] = { MtkHubDeviceOrientation, &GUID_SensorType_SimpleDeviceOrientation, &GUID_SensorCategory_Orientation, 2,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_SimpleDeviceOrientation },
        { NULL }, 0.0f, 0.0f },
    [MtkWinEuler] = { MtkHubOrientation, &GUID_SensorType_Custom, &GUID_SensorCategory_Other, 4,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_CustomValue0, &PKEY_SensorData_CustomValue1, &PKEY_SensorData_CustomValue2 },
        { NULL }, 0.0f, 0.0f },
    [MtkWinRawMag] = { MtkHubMagnetometerUncalibrated, &GUID_SensorType_Custom, &GUID_SensorCategory_Other, 7,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_CustomValue0, &PKEY_SensorData_CustomValue1, &PKEY_SensorData_CustomValue2, &PKEY_SensorData_CustomValue3, &PKEY_SensorData_CustomValue4, &PKEY_SensorData_CustomValue5 },
        { NULL }, 0.0f, 0.0f },
    [MtkWinRawGyro] = { MtkHubGyroscopeUncalibrated, &GUID_SensorType_Custom, &GUID_SensorCategory_Other, 7,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_CustomValue0, &PKEY_SensorData_CustomValue1, &PKEY_SensorData_CustomValue2, &PKEY_SensorData_CustomValue3, &PKEY_SensorData_CustomValue4, &PKEY_SensorData_CustomValue5 },
        { NULL }, 0.0f, 0.0f },
    [MtkWinSignificantMotion] = { MtkHubSignificantMotion, &GUID_SensorType_Custom, &GUID_SensorCategory_Other, 2,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_CustomValue0 },
        { NULL }, 0.0f, 0.0f },
    [MtkWinStepDetector] = { MtkHubStepDetector, &GUID_SensorType_Custom, &GUID_SensorCategory_Other, 2,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_CustomValue0 },
        { NULL }, 0.0f, 0.0f },
    [MtkWinTilt] = { MtkHubTilt, &GUID_SensorType_Custom, &GUID_SensorCategory_Other, 2,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_CustomValue0 },
        { NULL }, 0.0f, 0.0f },
    [MtkWinWakeGesture] = { MtkHubWakeGesture, &GUID_SensorType_Custom, &GUID_SensorCategory_Other, 2,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_CustomValue0 },
        { NULL }, 0.0f, 0.0f },
    [MtkWinRawAccel] = { MtkHubAccelerometerUncalibrated, &GUID_SensorType_Custom, &GUID_SensorCategory_Other, 7,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_CustomValue0, &PKEY_SensorData_CustomValue1, &PKEY_SensorData_CustomValue2, &PKEY_SensorData_CustomValue3, &PKEY_SensorData_CustomValue4, &PKEY_SensorData_CustomValue5 },
        { NULL }, 0.0f, 0.0f },
    [MtkWinGlance] = { MtkHubGlance, &GUID_SensorType_Custom, &GUID_SensorCategory_Other, 2,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_CustomValue0 },
        { NULL }, 0.0f, 0.0f },
    [MtkWinPickup] = { MtkHubPickup, &GUID_SensorType_Custom, &GUID_SensorCategory_Other, 2,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_CustomValue0 },
        { NULL }, 0.0f, 0.0f },
    [MtkWinStationary] = { MtkHubStationary, &GUID_SensorType_Custom, &GUID_SensorCategory_Other, 2,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_CustomValue0 },
        { NULL }, 0.0f, 0.0f },
    [MtkWinMotion] = { MtkHubMotion, &GUID_SensorType_Custom, &GUID_SensorCategory_Other, 2,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_CustomValue0 },
        { NULL }, 0.0f, 0.0f },
    [MtkWinRgbw] = { MtkHubRgbw, &GUID_SensorType_Custom, &GUID_SensorCategory_Other, 7,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_CustomValue0, &PKEY_SensorData_CustomValue1, &PKEY_SensorData_CustomValue2, &PKEY_SensorData_CustomValue3, &PKEY_SensorData_CustomValue4, &PKEY_SensorData_CustomValue5 },
        { NULL }, 0.0f, 0.0f },
    [MtkWinGyroTemperature] = { MtkHubGyroTemperature, &GUID_SensorType_Custom, &GUID_SensorCategory_Other, 7,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_CustomValue0, &PKEY_SensorData_CustomValue1, &PKEY_SensorData_CustomValue2, &PKEY_SensorData_CustomValue3, &PKEY_SensorData_CustomValue4, &PKEY_SensorData_CustomValue5 },
        { NULL }, 0.0f, 0.0f },
    [MtkWinSar] = { MtkHubSar, &GUID_SensorType_Custom, &GUID_SensorCategory_Other, 7,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_CustomValue0, &PKEY_SensorData_CustomValue1, &PKEY_SensorData_CustomValue2, &PKEY_SensorData_CustomValue3, &PKEY_SensorData_CustomValue4, &PKEY_SensorData_CustomValue5 },
        { NULL }, 0.0f, 0.0f },
    [MtkWinBarometer] = { MtkHubBarometer, &GUID_SensorType_Barometer, &GUID_SensorCategory_Environmental, 2,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_AtmosphericPressure_Bars },
        { &PKEY_SensorData_AtmosphericPressure_Bars }, 1.57286f, 0.0000016f },
    [MtkWinHinge] = { MtkHubHinge, &GUID_SensorType_HingeAngle, &GUID_SensorCategory_Orientation, 2,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_HingeAngle },
        { &PKEY_SensorData_HingeAngle }, 360.0f, 1.0f },
    [MtkWinHubCustom] = { 0, &GUID_SensorType_Custom, &GUID_SensorCategory_Other, 7,
        { &PKEY_SensorData_Timestamp, &PKEY_SensorData_CustomValue0, &PKEY_SensorData_CustomValue1,
          &PKEY_SensorData_CustomValue2, &PKEY_SensorData_CustomValue3, &PKEY_SensorData_CustomValue4,
          &PKEY_SensorData_CustomValue5 },
        { NULL }, 0.0f, 0.0f },
};

static const WCHAR *const SnsCustomNames[MtkWinHubCustom + 1] = {
    [MtkWinEuler] = L"Euler orientation",
    [MtkWinRawMag] = L"Uncalibrated magnetometer",
    [MtkWinRawGyro] = L"Uncalibrated gyroscope",
    [MtkWinSignificantMotion] = L"Significant motion",
    [MtkWinStepDetector] = L"Step detector",
    [MtkWinTilt] = L"Tilt detector",
    [MtkWinWakeGesture] = L"Wake gesture",
    [MtkWinRawAccel] = L"Uncalibrated accelerometer",
    [MtkWinGlance] = L"Glance gesture",
    [MtkWinPickup] = L"Pick-up gesture",
    [MtkWinStationary] = L"Stationary detection",
    [MtkWinMotion] = L"Motion detection",
    [MtkWinRgbw] = L"RGBW channels",
    [MtkWinGyroTemperature] = L"Gyroscope temperature report",
    [MtkWinSar] = L"SAR proximity report",
    [MtkWinHubCustom] = L"SCP sensor report",
};

/* Fixed persistent ids: {5C1E0D3A-8F42-4B6E-9A71-3D2C6B8E40xx}, xx = MTK_WIN_SENSOR. */
static const GUID SnsUniqueBase = { 0x5c1e0d3a, 0x8f42, 0x4b6e, { 0x9a, 0x71, 0x3d, 0x2c, 0x6b, 0x8e, 0x40, 0x00 } };

/* Shared-memory payloads: region and offset (stock scp-mem-tbl ids 2, 8..12). */
static const struct { uint8_t Region; uint32_t Offset; uint32_t Bytes; } SnsShare[MtkHubPayloadCount] = {
    { SnsData, 0x0, 0x100000 }, { SnsAux, 0x0, 0x10000 }, { SnsAux, 0x10000, 0x1000 },
    { SnsAux, 0x11000, 0x2000 }, { SnsAux, 0x13000, 0x100 }, { SnsAux, 0x13100, 0x100 },
};

static const int32_t SnsProximityDefault[2] = { 6200, 5800 };

// ---- Small helpers ---------------------------------------------------------

static void SnsZero(void *To, size_t Bytes) { RtlZeroMemory(To, Bytes); }

/* Field compare: IsEqualGUID needs memcmp, which this runtime does not link. */
static BOOLEAN SnsGuidEqual(const GUID *A, const GUID *B)
{
    if (A->Data1 != B->Data1 || A->Data2 != B->Data2 || A->Data3 != B->Data3) return FALSE;
    for (unsigned Index = 0; Index < 8; ++Index)
        if (A->Data4[Index] != B->Data4[Index]) return FALSE;
    return TRUE;
}

static BOOLEAN SnsKeyEqual(const PROPERTYKEY *A, const PROPERTYKEY *B)
{
    return A->pid == B->pid && SnsGuidEqual(&A->fmtid, &B->fmtid);
}

static ULONG SnsRead(SNS_DEVICE *D, SNS_REGION Region, ULONG Offset)
{
    return WDF_READ_REGISTER_ULONG(D->Device, (PULONG)((PUCHAR)D->Base[Region] + Offset));
}

static VOID SnsWrite(SNS_DEVICE *D, SNS_REGION Region, ULONG Offset, ULONG Value)
{
    WDF_WRITE_REGISTER_ULONG(D->Device, (PULONG)((PUCHAR)D->Base[Region] + Offset), Value);
}

static VOID SnsReadWords(SNS_DEVICE *D, SNS_REGION Region, ULONG Offset, UCHAR *Out, ULONG Bytes)
{
    for (ULONG Index = 0; Index < Bytes / 4U; ++Index) {
        ULONG Word = SnsRead(D, Region, Offset + Index * 4U);
        Out[Index * 4U] = (UCHAR)Word;
        Out[Index * 4U + 1U] = (UCHAR)(Word >> 8);
        Out[Index * 4U + 2U] = (UCHAR)(Word >> 16);
        Out[Index * 4U + 3U] = (UCHAR)(Word >> 24);
    }
}

static LONGLONG SnsNowFileTime(void)
{
    FILETIME Time;
    GetSystemTimePreciseAsFileTime(&Time);
    return (LONGLONG)(((ULONGLONG)Time.dwHighDateTime << 32) | Time.dwLowDateTime);
}

static uint32_t SnsBit(MTK_WIN_SENSOR Kind)
{
    return (unsigned)Kind < MtkWinSensorCount ? 1U << (unsigned)Kind : 0;
}

static uint32_t SnsTypeBit(uint8_t Type) { return 1U << (Type % 32U); }

// ---- Diagnostics -----------------------------------------------------------

/* Called with the lock held; SnsStoreWork writes the record. */
static VOID SnsDiagWrite(SNS_DEVICE *D)
{
    D->Diag.Writes++;
    D->Diag.TickMs = (uint32_t)GetTickCount64();
    if (InterlockedExchange(&D->StoreState, 2) == 0) WdfWorkItemEnqueue(D->StoreWork);
}

static VOID SnsStage(SNS_DEVICE *D, MTK_SNS_STAGE Stage, NTSTATUS Status)
{
    D->Diag.Stage = (uint32_t)Stage;
    D->Diag.StageStatus = Status;
    if (!NT_SUCCESS(Status) && !D->Diag.FailedStage) {
        D->Diag.FailedStage = (uint32_t)Stage;
        D->Diag.FailedStatus = Status;
    }
    SnsDiagWrite(D);
}

/* Counters are written when they reach a power of two: early events are
 * always visible, a steady stream costs a logarithmic number of writes. */
static VOID SnsCount(SNS_DEVICE *D, uint32_t *Counter)
{
    uint32_t Value = ++*Counter;
    if ((Value & (Value - 1U)) == 0) SnsDiagWrite(D);
}

// ---- Mailbox 2 -------------------------------------------------------------

/* mtk_mbox_isr clears the shared SPM wake latch (post_cb, scp_clr_spm_reg)
 * before the pins: a message sent on a freed pin keeps its wake. */
static VOID SnsMboxClear(SNS_DEVICE *D, ULONG Pins)
{
    SnsWrite(D, SnsCfg, MTK_HUB_CFG_SPM_CLEAR, 1U);
    SnsWrite(D, SnsMbox, MTK_HUB_MBOX_CLR, Pins);
}

/* SPM0 owns the awake request registers. Its interface gives this UMDF
 * driver a bounded vote and drops the vote if a host process closes its file. */
static VOID SnsCloseAwakeTarget(SNS_DEVICE *D)
{
    if (!D->AwakeTarget) return;
    WdfIoTargetClose(D->AwakeTarget);
    WdfObjectDelete(D->AwakeTarget);
    D->AwakeTarget = NULL;
}

static NTSTATUS SnsOpenAwakeTarget(SNS_DEVICE *D)
{
    if (D->AwakeTarget) return STATUS_SUCCESS;

    WCHAR Names[512] = {0};
    GUID Interface = GUID_DEVINTERFACE_MTK_SCP_AWAKE;
    if (CM_Get_Device_Interface_ListW(&Interface, NULL, Names, ARRAYSIZE(Names),
                                     CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS)
        return STATUS_DEVICE_NOT_READY;
    unsigned Length = 0;
    while (Length + 1 < ARRAYSIZE(Names) && Names[Length]) ++Length;
    if (!Length) return STATUS_DEVICE_NOT_READY;
    if (Length + 1 >= ARRAYSIZE(Names) || Names[Length + 1])
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    WDFIOTARGET Target;
    NTSTATUS Status = WdfIoTargetCreate(D->Device, WDF_NO_OBJECT_ATTRIBUTES, &Target);
    if (!NT_SUCCESS(Status)) return Status;
    UNICODE_STRING Name = {(USHORT)(Length * sizeof(WCHAR)), (USHORT)((Length + 1) * sizeof(WCHAR)), Names};
    WDF_IO_TARGET_OPEN_PARAMS Open;
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&Open, &Name, GENERIC_WRITE);
    Open.ShareAccess = FILE_SHARE_READ | FILE_SHARE_WRITE;
    Status = WdfIoTargetOpen(Target, &Open);
    if (!NT_SUCCESS(Status)) {
        WdfObjectDelete(Target);
        return Status;
    }
    D->AwakeTarget = Target;
    return STATUS_SUCCESS;
}

static NTSTATUS SnsAwakeIoctl(SNS_DEVICE *D, ULONG Code)
{
    WDF_REQUEST_SEND_OPTIONS Options;
    WDF_REQUEST_SEND_OPTIONS_INIT(&Options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options, WDF_REL_TIMEOUT_IN_MS(SNS_AWAKE_IO_MS));
    NTSTATUS Status = WdfIoTargetSendIoctlSynchronously(D->AwakeTarget, NULL, Code,
        NULL, NULL, &Options, NULL);
    if (!NT_SUCCESS(Status)) SnsCloseAwakeTarget(D);
    return Status;
}

static BOOLEAN SnsWaitFlag(SNS_DEVICE *D, BOOLEAN *Flag, ULONG Ms);
static BOOLEAN SnsPollPins(SNS_DEVICE *D, NTSTATUS *Control);
static VOID SnsQueueService(SNS_DEVICE *D);

static NTSTATUS SnsAcquireAwake(SNS_DEVICE *D, BOOLEAN Ready)
{
    NTSTATUS Status = SnsOpenAwakeTarget(D);
    D->Diag.AwakeOpenStatus = Status;
    if (NT_SUCCESS(Status)) {
        ++D->Diag.AwakeAcquireRequests;
        Status = SnsAwakeIoctl(D, IOCTL_MTK_SCP_AWAKE_ACQUIRE);
        D->Diag.AwakeAcquireStatus = Status;
    }
    if (!NT_SUCCESS(Status)) {
        SnsCount(D, &D->Diag.AwakeErrors);
        /* A provider may disappear between interface discovery and open. */
        if (Status == STATUS_OBJECT_NAME_NOT_FOUND || Status == STATUS_NO_SUCH_DEVICE ||
            Status == STATUS_DEVICE_REMOVED || Status == STATUS_DELETE_PENDING)
            Status = STATUS_DEVICE_NOT_READY;
        if (Ready) D->Diag.ReadyTxStatus = Status;
        /* UMDF can surface the SPM provider's STATUS_IO_TIMEOUT as a
         * Win32 HRESULT. Preserve the transport result in diagnostics. */
        if (Status == HRESULT_FROM_WIN32(ERROR_SEM_TIMEOUT) || Status == HRESULT_FROM_WIN32(ERROR_TIMEOUT))
            return STATUS_IO_TIMEOUT;
        return Status;
    }
    ++D->Diag.AwakeTransactions;
    return STATUS_SUCCESS;
}

static VOID SnsReleaseAwake(SNS_DEVICE *D)
{
    D->Diag.AwakeReleaseStatus = SnsAwakeIoctl(D, IOCTL_MTK_SCP_AWAKE_RELEASE);
    if (!NT_SUCCESS(D->Diag.AwakeReleaseStatus)) SnsCount(D, &D->Diag.AwakeErrors);
}

/* The caller owns one awake vote until the response or the deadline. */
static NTSTATUS SnsPostHeld(SNS_DEVICE *D, uint32_t Pin, const uint8_t *Frame, size_t Bytes,
                            ULONG ReadyMs, const MTK_HUB_LINK *Next)
{
    NTSTATUS Status = STATUS_SUCCESS;
    const ULONG Bit = 1U << Pin;
    const ULONGLONG Start = GetTickCount64();
    while (SnsRead(D, SnsMbox, MTK_HUB_MBOX_SET) & Bit) {
        /* Sleep(1) can consume a whole system timer tick. */
        if (GetTickCount64() - Start >= SNS_BUSY_MS) {
            Status = STATUS_DEVICE_BUSY;
            break;
        }
        /* A previous transmit can itself be blocked by an inbound pin. */
        if (Pin == MTK_HUB_PIN_CONTROL && SnsPollPins(D, NULL)) {
            SnsQueueService(D);
            if (D->RestartPending) return STATUS_DEVICE_NOT_READY;
        }
        T70UserDelayMs(1);
    }
    if (NT_SUCCESS(Status)) {
        for (size_t Index = 0; Index < Bytes / 4U; ++Index) {
            const uint8_t *P = Frame + Index * 4U;
            SnsWrite(D, SnsMbox, Pin * 8U + (ULONG)Index * 4U,
                     (ULONG)P[0] | ((ULONG)P[1] << 8) | ((ULONG)P[2] << 16) | ((ULONG)P[3] << 24));
        }
        MemoryBarrier();
        if (ReadyMs) D->Diag.ReadyTxHeader = SnsRead(D, SnsMbox, Pin * 8U);
        /* Only a frame actually handed to the SCP consumes a sequence.
         * Both pins and the reply callbacks are serialized by D->Lock. */
        D->Link = *Next;
        SnsWrite(D, SnsMbox, MTK_HUB_MBOX_SET, Bit);
        if (ReadyMs) {
            ++D->Diag.ReadyTxCount;
            D->Diag.ReadyTxSet = SnsRead(D, SnsMbox, MTK_HUB_MBOX_SET);
        }
    }
    if (ReadyMs) {
        D->Diag.ReadyTxStatus = Status;
        if (NT_SUCCESS(Status)) {
            /* Keep the hub awake while its sensor task prepares its startup reply. */
            if (!SnsWaitFlag(D, &D->ReadySeen, ReadyMs)) Status = STATUS_DEVICE_NOT_READY;
            D->Diag.ReadyWaitTxSet = SnsRead(D, SnsMbox, MTK_HUB_MBOX_SET);
            D->Diag.ReadyWaitRxSet = SnsRead(D, SnsMbox, MTK_HUB_MBOX_CLR);
        }
    }
    return Status;
}

/* The passive ISR needs this same lock. While waiting for a control reply
 * we own both receive pins, including DATA produced by other streams. */
static NTSTATUS SnsControl(SNS_DEVICE *D, uint8_t Type, uint8_t Command, const void *Payload, uint8_t PayloadBytes)
{
    uint8_t Frame[MTK_HUB_CONTROL_MAX];
    NTSTATUS Status = STATUS_IO_TIMEOUT;
    if (D->RestartPending) return STATUS_DEVICE_NOT_READY;
    D->Diag.LastCommand = ((uint32_t)Type << 8) | Command;
    /* An unconfirmed D0 stop has a deferred recovery path. Keep one
     * immediate retry for a lost reply. Final power-down has no timer. */
    const unsigned Attempts = Command == MtkHubDisable && D->InD0 ? 2U : SNS_ACK_ATTEMPTS;
    for (unsigned Attempt = 0; Attempt < Attempts; ++Attempt) {
        MTK_HUB_LINK Next = D->Link;
        size_t Bytes = MtkHubBuildControl(&Next, Type, Command, Payload, PayloadBytes, Frame);
        ULONGLONG Start;
        if (!Bytes) return STATUS_INVALID_PARAMETER;
        Status = SnsAcquireAwake(D, FALSE);
        if (NT_SUCCESS(Status)) {
            Status = SnsPostHeld(D, MTK_HUB_PIN_CONTROL, Frame, Bytes, 0, &Next);
            if (!NT_SUCCESS(Status)) SnsReleaseAwake(D);
        }
        if (!NT_SUCCESS(Status)) {
            MtkHubCancelPending(&D->Link);
            if (Status != STATUS_DEVICE_BUSY) return Status;
            continue;
        }
        Start = GetTickCount64();
        Status = STATUS_IO_TIMEOUT;
        for (;;) {
            const BOOLEAN Received = SnsPollPins(D, &Status);
            if (D->RestartPending) { Status = STATUS_DEVICE_NOT_READY; break; }
            if (Status != STATUS_IO_TIMEOUT || GetTickCount64() - Start >= SNS_ACK_MS) break;
            if (!Received) T70UserDelayMs(1);
        }
        SnsReleaseAwake(D);
        if (NT_SUCCESS(Status)) return Status;
        MtkHubCancelPending(&D->Link);
        if (D->RestartPending) return STATUS_DEVICE_NOT_READY;
        if (Status == STATUS_IO_TIMEOUT) {
            SnsCount(D, &D->Diag.AckTimeouts);
            /* A timed-out clock payload is already stale. The next tick
             * supplies a fresh clock pair without holding up other streams. */
            if (Command == MtkHubTimeSync) break;
        }
    }
    return Status;
}

static NTSTATUS SnsNotify(SNS_DEVICE *D, uint8_t Command, ULONG ReadyMs)
{
    uint8_t Frame[MTK_HUB_NOTIFY_BYTES];
    MTK_HUB_LINK Next = D->Link;
    if (!MtkHubBuildNotify(&Next, 0, Command, NULL, Frame)) return STATUS_INVALID_PARAMETER;
    NTSTATUS Status = SnsAcquireAwake(D, ReadyMs != 0);
    if (!NT_SUCCESS(Status)) return Status;
    Status = SnsPostHeld(D, MTK_HUB_PIN_NOTIFY_OUT, Frame, sizeof(Frame), ReadyMs, &Next);
    if (NT_SUCCESS(Status) && Command == MtkHubNotifyList) {
        D->ListPending = TRUE;
        if (!SnsWaitFlag(D, &D->ListSeen, SNS_LIST_MS)) Status = STATUS_IO_TIMEOUT;
        D->ListPending = FALSE;
    }
    SnsReleaseAwake(D);
    return Status;
}

// ---- Reports ---------------------------------------------------------------

C_ASSERT(MtkWinSensorCount <= 32);
C_ASSERT(MtkWinSensorCount <= SNS_MAX_SENSORS);
C_ASSERT(MTK_HUB_TYPE_LIMIT <= 96);

static BOOLEAN SnsNameIs(const char Name[16], const char *Expected)
{
    for (unsigned I = 0; I < 16; ++I) {
        if (Name[I] != Expected[I]) return FALSE;
        if (!Name[I]) return TRUE;
    }
    return FALSE;
}

/* Private IDs can mean different things on other hub builds. Use only
 * combinations identified by the tablet's own SensorListV2. */
static BOOLEAN SnsMatchesCatalog(const MTK_HUB_LIST *List, uint8_t Type)
{
    if (!MtkHubListHas(List, Type)) return FALSE;
    const char *Name = List->Name[Type];
    switch (Type) {
    case MtkHubRgbw: return SnsNameIs(Name, "vc36658_rgb");
    case MtkHubGyroTemperature:
        return SnsNameIs(Name, "lsm6dso_temp") || SnsNameIs(Name, "icm4263x_temp") ||
               SnsNameIs(Name, "bmi320_temp");
    case MtkHubSar: return SnsNameIs(Name, "aw9610x_sar") || SnsNameIs(Name, "sx9310");
    default: return TRUE;
    }
}

static SNS_SENSOR *SnsByHubType(SNS_DEVICE *D, uint8_t Type)
{
    SNS_SENSOR *S = Type < MTK_HUB_TYPE_LIMIT ? D->ByType[Type] : NULL;
    return S && S->Created ? S : NULL;
}

static VOID SnsSetFloat(SENSOR_VALUE_PAIR *Pair, float Value) { Pair->Value.vt = VT_R4; Pair->Value.fltVal = Value; }
static VOID SnsSetUlong(SENSOR_VALUE_PAIR *Pair, ULONG Value) { Pair->Value.vt = VT_UI4; Pair->Value.ulVal = Value; }
static VOID SnsSetBool(SENSOR_VALUE_PAIR *Pair, BOOLEAN Value) { Pair->Value.vt = VT_BOOL; Pair->Value.boolVal = Value ? VARIANT_TRUE : VARIANT_FALSE; }

/* Convert one decoded item into a report; returns TRUE if one is due. */
static BOOLEAN SnsConvert(SNS_DEVICE *D, SNS_SENSOR *S, const MTK_HUB_ITEM *Item, LONGLONG FileTime)
{
    float Scaled[6] = { 0 }, Values[MTK_REPORT_VALUES] = { 0 };
    SENSOR_VALUE_PAIR *Pairs = S->Data.List.List;
    uint64_t TimeNs = Item->Timestamp > 0 ? (uint64_t)Item->Timestamp : 0;
    BOOLEAN Reset = FALSE;
    uint32_t Steps = 0;

    if (SnsCustomNames[S->Kind]) {
        /* Keep the hub coordinate frame and all six components including bias.
         * Deliver every trigger, even when consecutive payloads are identical. */
        unsigned Count = SnsKinds[S->Kind].DataCount - 1U;
        const BOOLEAN Paced = Count > 1 && S->Kind != MtkWinSar && S->Kind != MtkWinHubCustom;
        if (Paced && !MtkReportIntervalDue(&S->Report, TimeNs)) return FALSE;
        if (!MtkHubScale(&D->List, Item, Scaled, Count)) return FALSE;
        if (Paced && !MtkReportChanged(&S->Report, S->Kind, Scaled)) return FALSE;
        MtkReportCommit(&S->Report, S->Kind, Scaled, TimeNs);
        for (unsigned Index = 0; Index < Count; ++Index) SnsSetFloat(&Pairs[1 + Index], Scaled[Index]);
        Pairs[0].Value.vt = VT_FILETIME;
        Pairs[0].Value.filetime.dwLowDateTime = (DWORD)FileTime;
        Pairs[0].Value.filetime.dwHighDateTime = (DWORD)((ULONGLONG)FileTime >> 32);
        return TRUE;
    }
    /* Preserve every step transition, even if its report will be delayed.
     * On-change sensors use the raw word and have no time gate. */
    if (S->Kind == MtkWinPedometer || S->Kind == MtkWinProximity || S->Kind == MtkWinSimpleOrientation) {
        if (!MtkHubListHas(&D->List, Item->Type)) return FALSE;
    } else {
        if (!MtkReportIntervalDue(&S->Report, TimeNs)) return FALSE;
        unsigned Count = SnsKinds[S->Kind].DataCount == 2 ? 1 : 3;
        if (!MtkHubScale(&D->List, Item, Scaled, Count)) return FALSE;
    }
    switch (S->Kind) {
    case MtkWinAccelerometer: case MtkWinGyrometer: case MtkWinMagnetometer:
    case MtkWinGravityVector: case MtkWinLinearAccelerometer:
        if (!MtkWinConvertVector(S->Kind, Scaled, Values)) return FALSE;
        break;
    case MtkWinBarometer:
        /* Stock IIO/Android pressure is in hPa. SensorsCx reports bars. */
        if (Scaled[0] <= 0.0f || Scaled[0] > (S->ZtsPressure ? 1200.0f : 1572.86f)) return FALSE;
        Values[0] = Scaled[0] / 1000.0f;
        break;
    case MtkWinHinge:
        if (Scaled[0] < 0.0f || Scaled[0] > 360.0f) return FALSE;
        Values[0] = Scaled[0];
        break;
    case MtkWinAmbientLight:
        if (Item->Value[0] < 0) return FALSE;
        Values[0] = Scaled[0];
        break;
    case MtkWinProximity:
        /* The STK3x1x oneshot word is 0 (near) or 1 (far).
         * Its second word is a raw count without a distance scale. */
        if ((uint32_t)Item->Value[0] > 1U) return FALSE;
        Values[0] = Item->Value[0] == 0 ? 1.0f : 0.0f;
        break;
    case MtkWinSimpleOrientation: {
        /* Android quadrants are counterclockwise. Android state 1 puts
         * +Xa up, which is +Yw and therefore upright on this panel. */
        uint32_t Quadrant = (uint32_t)Item->Value[0];
        if (Quadrant > 3U) return FALSE;
        Values[0] = (float)((Quadrant + 3U) % 4U);
        break;
    }
    case MtkWinPedometer:
        /* Reject corrupt counts and older samples before touching the
         * reset and duration history. A new session can restart its clock. */
        if (Item->Value[0] < 0 || Item->Timestamp < 0 ||
            (S->Report.HaveLast && TimeNs < S->StepTimeNs)) return FALSE;
        Steps = (uint32_t)Item->Value[0];
        Values[0] = (float)Steps;
        break;
    default:
        if (!MtkWinConvertQuaternion(Scaled, 0, Values)) return FALSE;
        break;
    }
    if (S->Kind == MtkWinPedometer) {
        /* The hub counter only drops when the SCP restarted: report a reset. */
        if (S->StepHave && Steps < S->StepLast) { Reset = TRUE; S->StepDurationMs = 0; }
        else if (S->StepHave && Steps > S->StepLast && TimeNs > S->StepTimeNs) {
            int64_t Elapsed = (int64_t)((TimeNs - S->StepTimeNs) / 1000000U);
            int64_t Limit = (int64_t)(Steps - S->StepLast) * 2000;
            S->StepDurationMs += Elapsed < Limit ? Elapsed : Limit;
        }
        S->StepHave = TRUE;
        S->StepLast = Steps;
        S->StepTimeNs = TimeNs;
        if (!Reset && !MtkReportDue(&S->Report, S->Kind, Values, TimeNs)) return FALSE;
    } else if (!MtkReportChanged(&S->Report, S->Kind, Values)) {
        return FALSE;
    }
    MtkReportCommit(&S->Report, S->Kind, Values, TimeNs);

    Pairs[0].Value.vt = VT_FILETIME;
    Pairs[0].Value.filetime.dwLowDateTime = (DWORD)FileTime;
    Pairs[0].Value.filetime.dwHighDateTime = (DWORD)((ULONGLONG)FileTime >> 32);
    switch (S->Kind) {
    case MtkWinAmbientLight: case MtkWinBarometer: case MtkWinHinge:
        SnsSetFloat(&Pairs[1], Values[0]);
        break;
    case MtkWinProximity:
        SnsSetBool(&Pairs[1], Values[0] != 0.0f);
        break;
    case MtkWinSimpleOrientation:
        SnsSetUlong(&Pairs[1], (ULONG)Values[0]);
        break;
    case MtkWinPedometer:
        SnsSetBool(&Pairs[1], Reset);
        SnsSetUlong(&Pairs[2], PedometerStepType_Unknown);
        SnsSetUlong(&Pairs[3], Steps);
        Pairs[4].Value.vt = VT_I8;
        Pairs[4].Value.hVal.QuadPart = S->StepDurationMs;
        break;
    case MtkWinOrientation: case MtkWinRelativeOrientation: case MtkWinGeomagneticOrientation:
        for (unsigned Index = 0; Index < 4; ++Index) SnsSetFloat(&Pairs[1 + Index], Values[Index]);
        if (S->Kind != MtkWinRelativeOrientation) {
            SnsSetUlong(&Pairs[5], MtkWinMagnetometerAccuracy(Item->Accuracy));
            /* SensorsCx requires this field at initialization and fills it
             * with the location-derived magnetic declination on each report. */
            SnsSetFloat(&Pairs[6], 0.0f);
        }
        break;
    default:
        for (unsigned Index = 0; Index < 3; ++Index) SnsSetFloat(&Pairs[1 + Index], Values[Index]);
        if (S->Kind == MtkWinMagnetometer) SnsSetUlong(&Pairs[4], MtkWinMagnetometerAccuracy(Item->Accuracy));
        break;
    }
    return TRUE;
}

// ---- Shared memory ---------------------------------------------------------

static VOID SnsRingHeaderWrite(SNS_DEVICE *D, unsigned Payload, const uint8_t Header[MTK_HUB_RING_HEADER])
{
    for (unsigned Word = 0; Word < 4; ++Word) {
        const uint8_t *P = Header + Word * 4U;
        SnsWrite(D, (SNS_REGION)SnsShare[Payload].Region, SnsShare[Payload].Offset + Word * 4U,
                 (ULONG)P[0] | ((ULONG)P[1] << 8) | ((ULONG)P[2] << 16) | ((ULONG)P[3] << 24));
    }
}

static VOID SnsRingStoreRead(SNS_DEVICE *D, unsigned Payload)
{
    SnsWrite(D, (SNS_REGION)SnsShare[Payload].Region, SnsShare[Payload].Offset, D->Rings[Payload].Read);
}

static NTSTATUS SnsShareMemory(SNS_DEVICE *D)
{
    MTK_HUB_SHARE_ENTRY Entries[MtkHubPayloadCount];
    uint8_t Payload[36];
    NTSTATUS Status;
    for (unsigned Index = 0; Index < MtkHubPayloadCount; ++Index) {
        uint8_t Header[MTK_HUB_RING_HEADER];
        if (!MtkHubRingInit(&D->Rings[Index], SnsShare[Index].Bytes,
                            MtkHubPayloadItemBytes((MTK_HUB_PAYLOAD)Index), Header))
            return STATUS_INTERNAL_ERROR;
        SnsRingHeaderWrite(D, Index, Header);
        Entries[Index].PayloadType = (uint8_t)Index;
        Entries[Index].Base = (uint32_t)D->Phys[SnsShare[Index].Region].QuadPart + SnsShare[Index].Offset;
    }
    SnsZero(D->Events, sizeof(D->Events));
    MemoryBarrier();
    /* Stock sends the payload table in two controls of at most four. */
    Status = SnsControl(D, 0, MtkHubShareMemory, Payload, MtkHubSharePayload(Payload, Entries, 4));
    if (NT_SUCCESS(Status))
        Status = SnsControl(D, 0, MtkHubShareMemory, Payload, MtkHubSharePayload(Payload, Entries + 4, 2));
    return Status;
}

NTSTATUS MtkSnsReadCounter(ULONGLONG *Counter);

static NTSTATUS SnsTimeSync(SNS_DEVICE *D)
{
    ULONGLONG Boot, Scheduler;
    FILETIME WallTime;
    SYSTEMTIME Utc, Local;
    MTK_HUB_TIME_SYNC Time;
    uint8_t Payload[MTK_HUB_TIME_SYNC_BYTES];

    /* Stock timesync_comm_with_nolock collects boot time, CNTVCT,
     * sched_clock and local wall time. The Win32 interrupt-time APIs
     * provide elapsed time with and without sleep in 100 ns units. */
    QueryInterruptTimePrecise(&Boot);
    NTSTATUS Status = MtkSnsReadCounter(&Time.Counter);
    if (!NT_SUCCESS(Status)) return Status;
    QueryUnbiasedInterruptTimePrecise(&Scheduler);
    GetSystemTimePreciseAsFileTime(&WallTime);
    if (!FileTimeToSystemTime(&WallTime, &Utc) ||
        !SystemTimeToTzSpecificLocalTime(NULL, &Utc, &Local) ||
        Boot > INT64_MAX / 100 || Scheduler > INT64_MAX / 100)
        return STATUS_INVALID_DEVICE_STATE;

    Time.BootNs = Boot * 100;
    Time.SchedulerNs = Scheduler * 100;
    ULONGLONG WallTicks = ((ULONGLONG)WallTime.dwHighDateTime << 32) | WallTime.dwLowDateTime;
    Time.Microsecond = (uint32_t)(WallTicks % 10000000ULL / 10ULL);
    Time.Second = Local.wSecond;
    Time.Minute = Local.wMinute;
    Time.Hour = Local.wHour;
    Time.Day = Local.wDay;
    Time.Month = Local.wMonth;
    return SnsControl(D, 0, MtkHubTimeSync, Payload, MtkHubTimeSyncPayload(Payload, &Time));
}

/* Apply calibration only to newly confirmed types in this SCP session. */
static VOID SnsRestoreConfig(SNS_DEVICE *D, const uint32_t *PreviousMask)
{
    for (uint8_t Type = 1; Type < MTK_HUB_TYPE_LIMIT; ++Type) {
        MTK_HUB_CONFIG_LAYOUT Layout;
        if (!D->CalValid[Type] || !MtkHubListHas(&D->List, Type) ||
            (PreviousMask && (PreviousMask[Type / 32U] & SnsTypeBit(Type))) ||
            !MtkHubConfigLayout(Type, &Layout)) continue;
        (VOID)SnsControl(D, Type, MtkHubConfig, D->Cal[Type],
                         (uint8_t)(Layout.BiasBytes + Layout.CaliBytes + Layout.TempBytes));
    }
}

static uint64_t SnsBatchLatency(const SNS_SENSOR *S)
{
    return MtkReportBatchLatencyNs(S->Kind, S->Report.IntervalMs, S->BatchLatencyMs, S->BatchFifoSamples);
}

static NTSTATUS SnsEnable(SNS_DEVICE *D, SNS_SENSOR *S)
{
    if (!MtkHubListHas(&D->List, S->HubType)) return STATUS_DEVICE_NOT_READY;
    uint8_t Payload[16];
    const uint64_t Latency = SnsBatchLatency(S);
    uint8_t Bytes = MtkHubEnablePayload(Payload, MtkReportHubPeriodNs(S->Kind, S->Report.IntervalMs), Latency);
    const uint32_t Timeouts = D->Diag.AckTimeouts;
    NTSTATUS Status = SnsControl(D, S->HubType, MtkHubEnable, Payload, Bytes);
    if (NT_SUCCESS(Status)) {
        S->Enabled = TRUE;
        S->StopPending = FALSE;
        if (Latency > S->MaxBatchLatencyNs) S->MaxBatchLatencyNs = Latency;
        D->Diag.EnabledMask |= SnsBit(S->Kind);
    } else if (!S->Enabled && D->Diag.AckTimeouts != Timeouts) {
        /* The SCP may have acted on ENABLE before its reply was lost. */
        S->StopPending = TRUE;
    }
    return Status;
}

static NTSTATUS SnsDisable(SNS_DEVICE *D, SNS_SENSOR *S)
{
    NTSTATUS Status = SnsControl(D, S->HubType, MtkHubDisable, NULL, 0);
    /* Without an acknowledgement the hub may keep sending; samples of a
     * stopped sensor are dropped either way. */
    S->Enabled = FALSE;
    S->StopPending = Status == STATUS_IO_TIMEOUT || Status == STATUS_DEVICE_BUSY;
    D->Diag.EnabledMask &= ~SnsBit(S->Kind);
    return Status;
}

static BOOLEAN SnsWakeCapable(const SNS_SENSOR *S)
{
    if (!S->Device->WakeInterrupt) return FALSE;
    /* The stock AP transceiver identifies these delivered types as wake
     * causes. Streaming and fusion types use the ordinary notifications. */
    switch (S->Kind) {
    case MtkWinProximity:
    case MtkWinSignificantMotion:
    case MtkWinStepDetector:
    case MtkWinWakeGesture:
    case MtkWinGlance:
    case MtkWinPickup:
    case MtkWinStationary:
    case MtkWinMotion:
        return TRUE;
    default:
        return FALSE;
    }
}

static BOOLEAN SnsWanted(const SNS_SENSOR *S)
{
    return S->Started || S->WakeRequested;
}

/* One outstanding stop per healthy sync tick. Rotate the starting slot
 * so one silent sensor cannot block the rest. A new enable supersedes
 * the old request, including enables for wake. */
static VOID SnsRetryStop(SNS_DEVICE *D)
{
    for (unsigned N = 0; N < D->SensorSlots; ++N) {
        if (D->NextStop >= D->SensorSlots) D->NextStop = 0;
        SNS_SENSOR *S = &D->Sensors[D->NextStop++];
        if (!S->StopPending || SnsWanted(S) || !MtkHubListHas(&D->List, S->HubType)) continue;
        (VOID)SnsDisable(D, S);
        break;
    }
}

static WDFKEY SnsOpenKey(SNS_DEVICE *D)
{
    WDFKEY Key = NULL;
    (VOID)WdfDeviceOpenRegistryKey(D->Device, PLUGPLAY_REGKEY_DEVICE | WDF_REGKEY_DEVICE_SUBKEY,
                                   KEY_READ | KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &Key);
    return Key;
}

static VOID SnsSaveCalibration(SNS_DEVICE *D, WDFKEY Key)
{
    WCHAR NameBuffer[8] = L"Cal";
    UNICODE_STRING Name;
    for (uint8_t Type = 1; Type < MTK_HUB_TYPE_LIMIT; ++Type) {
        MTK_HUB_CONFIG_LAYOUT Layout;
        uint8_t Blob[SNS_CAL_MAX];
        if (!D->CalDirty[Type] || !MtkHubConfigLayout(Type, &Layout)) continue;
        WdfWaitLockAcquire(D->Lock, NULL);
        D->CalDirty[Type] = FALSE;
        D->Diag.CalibrationSaves++;
        RtlCopyMemory(Blob, D->Cal[Type], sizeof(Blob));
        WdfWaitLockRelease(D->Lock);
        NameBuffer[3] = (WCHAR)(L'0' + Type / 10U);
        NameBuffer[4] = (WCHAR)(L'0' + Type % 10U);
        NameBuffer[5] = 0;
        Name.Buffer = NameBuffer;
        Name.Length = 5 * sizeof(WCHAR);
        Name.MaximumLength = sizeof(NameBuffer);
        (VOID)WdfRegistryAssignValue(Key, &Name, REG_BINARY,
                                     (ULONG)(Layout.BiasBytes + Layout.CaliBytes + Layout.TempBytes), Blob);
    }
}

/* A hive flush "blocks modifications to all keys by all processes" in the hive
 * until it completes (MSDN, RegFlushKey): the registry is written here, never
 * under the lock that the hub, SensorsCx and power callbacks need. The record
 * is read without that lock, so it also shows where a long bring-up stands. */
VOID SnsStoreWork(WDFWORKITEM Work)
{
    DECLARE_CONST_UNICODE_STRING(Name, L"MtkSensorsDiag");
    SNS_DEVICE *D = SnsDeviceContext((WDFDEVICE)WdfWorkItemGetParentObject(Work));
    MTK_SENSORS_DIAG Diag;
    do {
        InterlockedExchange(&D->StoreState, 1);
        WDFKEY Key = SnsOpenKey(D);
        if (!Key) continue;
        SnsSaveCalibration(D, Key);
        RtlCopyMemory(&Diag, &D->Diag, sizeof(Diag));
        (VOID)WdfRegistryAssignValue(Key, &Name, REG_BINARY, sizeof(Diag), &Diag);
        WdfRegistryClose(Key);
    } while (InterlockedCompareExchange(&D->StoreState, 0, 1) != 1);
}

static VOID SnsLoadCalibration(SNS_DEVICE *D)
{
    WCHAR NameBuffer[8] = L"Cal";
    UNICODE_STRING Name;
    WDFKEY Key = SnsOpenKey(D);
    SnsZero(D->CalValid, sizeof(D->CalValid));
    for (uint8_t Type = 1; Type < MTK_HUB_TYPE_LIMIT; ++Type) {
        MTK_HUB_CONFIG_LAYOUT Layout;
        ULONG Bytes = 0, ValueType = 0;
        uint8_t Blob[SNS_CAL_MAX];
        ULONG Want;
        if (!MtkHubConfigLayout(Type, &Layout)) continue;
        Want = Layout.BiasBytes + Layout.CaliBytes + Layout.TempBytes;
        SnsZero(D->Cal[Type], sizeof(D->Cal[Type]));
        NameBuffer[3] = (WCHAR)(L'0' + Type / 10U);
        NameBuffer[4] = (WCHAR)(L'0' + Type % 10U);
        NameBuffer[5] = 0;
        Name.Buffer = NameBuffer;
        Name.Length = 5 * sizeof(WCHAR);
        Name.MaximumLength = sizeof(NameBuffer);
        if (Key && Want <= sizeof(Blob) &&
            NT_SUCCESS(WdfRegistryQueryValue(Key, &Name, sizeof(Blob), Blob, &Bytes, &ValueType)) &&
            ValueType == REG_BINARY && Bytes == Want) {
            RtlCopyMemory(D->Cal[Type], Blob, Want);
            D->CalValid[Type] = TRUE;
        } else if (Type == MtkHubProximity) {
            /* Stock HAL default thresholds {high, low} when nothing is stored. */
            for (unsigned Index = 0; Index < 2; ++Index) {
                uint32_t Value = (uint32_t)SnsProximityDefault[Index];
                for (unsigned Byte = 0; Byte < 4; ++Byte)
                    D->Cal[Type][Layout.BiasBytes + Index * 4U + Byte] = (uint8_t)(Value >> (Byte * 8U));
            }
            D->CalValid[Type] = TRUE;
        }
    }
    if (Key) WdfRegistryClose(Key);
}

// ---- Notification handling ------------------------------------------------

static NTSTATUS SnsRestartHub(SNS_DEVICE *D);
static NTSTATUS SnsContinueStartup(SNS_DEVICE *D);
static VOID SnsStartTimeSync(SNS_DEVICE *D);
static NTSTATUS SnsCreateSensors(SNS_DEVICE *D);

/* Both stock ring layouts start with type, action, accuracy, timestamp
 * and six 32-bit words. The super record has ten extra words beyond the
 * fields used by these sensors. Consume the entire stride in either case. */
static BOOLEAN SnsDrainRing(SNS_DEVICE *D, SNS_QUEUE_LIST *Queue, MTK_HUB_PAYLOAD Payload)
{
    MTK_HUB_RING *Ring = &D->Rings[Payload];
    SNS_NOTIFICATION *Event = &D->Events[Payload];
    const uint32_t Base = SnsShare[Payload].Offset + MTK_HUB_RING_HEADER;
    const SNS_REGION Region = (SNS_REGION)SnsShare[Payload].Region;
    unsigned Budget = 4096;
    while (Event->Pending && Budget) {
        uint32_t Offset = 0, Bytes = 0;
        MTK_HUB_STATUS Status = MtkHubRingSpan(Ring, Event->Write, &Offset, &Bytes);
        if (Status == MtkHubEmpty) { Event->Pending = FALSE; break; }
        if (Status != MtkHubOk) {
            /* Impossible position: resynchronise to it, as stock does. */
            SnsCount(D, &D->Diag.RingCorrupt);
            Ring->Read = Ring->ItemBytes && Event->Write < Ring->BufferBytes &&
                         Event->Write % Ring->ItemBytes == 0 ? Event->Write : 0;
            SnsRingStoreRead(D, Payload);
            Event->Pending = FALSE;
            break;
        }
        while (Bytes >= Ring->ItemBytes && Budget) {
            uint8_t Raw[MTK_HUB_ITEM_BYTES];
            MTK_HUB_ITEM Item;
            SNS_SENSOR *S;
            if (Queue->Count == SNS_QUEUE) { SnsRingStoreRead(D, Payload); return TRUE; }
            SnsReadWords(D, Region, Base + Offset, Raw, sizeof(Raw));
            MtkHubRingAdvance(Ring, Ring->ItemBytes);
            Offset += Ring->ItemBytes;
            Bytes -= Ring->ItemBytes;
            --Budget;
            D->Diag.Items++;
            if (MtkHubDecodeItem(Raw, &Item) != MtkHubOk) { SnsCount(D, &D->Diag.ItemsSkipped); continue; }
            if (Item.Action == MtkHubActionBias || Item.Action == MtkHubActionCali || Item.Action == MtkHubActionTemp) {
                MTK_HUB_CONFIG_LAYOUT Layout;
                if (MtkHubConfigLayout(Item.Type, &Layout) &&
                    MtkHubConfigUpdate(Item.Type, &Item, D->Cal[Item.Type], sizeof(D->Cal[Item.Type]))) {
                    D->CalValid[Item.Type] = TRUE;
                    D->CalDirty[Item.Type] = TRUE;
                }
                continue;
            }
            if (Item.Action != MtkHubActionData) continue;
            S = SnsByHubType(D, Item.Type);
            if (!S || !SnsWanted(S) || !S->Enabled || !D->InD0 || D->RestartPending ||
                (D->Masked && !S->WakeRequested)) continue;
            {
                /* The notification anchors the clock. Include the latency of
                 * older batches that can still arrive after a policy change. */
                const int64_t MaxLag = SNS_MAX_ITEM_LAG_NS + (int64_t)S->MaxBatchLatencyNs;
                int64_t Lag = 0;
                if (Item.Timestamp >= 0 && Event->ScpNs > Item.Timestamp)
                    Lag = Event->ScpNs - Item.Timestamp;
                if (Lag > MaxLag) Lag = MaxLag;
                if (SnsConvert(D, S, &Item, Event->FileTime - Lag / 100)) {
                    Queue->Entry[Queue->Count].Object = S->Object;
                    RtlCopyMemory(&Queue->Entry[Queue->Count].Data, &S->Data, sizeof(S->Data));
                    Queue->Count++;
                }
            }
        }
        SnsRingStoreRead(D, Payload);
    }
    return Event->Pending && Budget == 0;
}

static BOOLEAN SnsDrain(SNS_DEVICE *D, SNS_QUEUE_LIST *Queue)
{
    BOOLEAN More = SnsDrainRing(D, Queue, MtkHubPayloadData);
    return SnsDrainRing(D, Queue, MtkHubPayloadSuper) || More;
}

static VOID SnsHandleNotify(SNS_DEVICE *D, const MTK_HUB_NOTIFY *Notify)
{
    D->Diag.LastNotify = ((uint32_t)Notify->Type << 8) | Notify->Command;
    switch (Notify->Command) {
    case MtkHubNotifyData:
    case MtkHubNotifyFull:
    case MtkHubNotifySuperData:
    case MtkHubNotifySuperFull: {
        MTK_HUB_PAYLOAD Payload = (Notify->Command == MtkHubNotifySuperData ||
            Notify->Command == MtkHubNotifySuperFull) ? MtkHubPayloadSuper : MtkHubPayloadData;
        MTK_HUB_RING *Ring = &D->Rings[Payload];
        SNS_NOTIFICATION *Event = &D->Events[Payload];
        uint32_t Write = MtkHubNotifyWritePosition(Notify);
        ULONGLONG Counter;
        ++D->Diag.DataNotifies;
        if (!D->Running) {
            /* Nothing enabled during initial sharing or a restart. */
            Ring->Read = Ring->ItemBytes && Write < Ring->BufferBytes &&
                         Write % Ring->ItemBytes == 0 ? Write : 0;
            Event->Pending = FALSE;
            SnsRingStoreRead(D, Payload);
            break;
        }
        Event->Write = Write;
        Event->ScpNs = MtkHubNotifyScpTime(Notify);
        Event->FileTime = SnsNowFileTime();
        /* timesync_filter_set: both sides read the 13 MHz CNTVCT, so its
         * difference is the time the notification took to get here. */
        if (NT_SUCCESS(MtkSnsReadCounter(&Counter)))
            Event->ScpNs += (int64_t)(Counter - MtkHubNotifyCounter(Notify)) * 1000 / 13;
        Event->Pending = TRUE;
        break;
    }
    case MtkHubNotifyReady:
        if (!D->Running) { D->ReadySeen = TRUE; break; }
        /* The SCP restarted: shared memory, calibration and enables are gone. */
        SnsCount(D, &D->Diag.Readies);
        D->RestartPending = TRUE;
        D->WakeArmed = FALSE;
        D->Diag.ArmedWakeMask = 0;
        break;
    case MtkHubNotifyList:
        /* The LIST reply echoes the request sequence and type zero.
         * Ignore a late or unrelated response without ending this wait. */
        if (!D->ListPending || D->ListSeen || Notify->Type != 0 ||
            Notify->Sequence != D->Link.Sequence) {
            SnsCount(D, &D->Diag.OtherDropped);
            break;
        }
        D->ListWrite = (uint32_t)Notify->Value[0];
        D->ListSeen = TRUE;
        break;
    default:
        SnsCount(D, &D->Diag.OtherDropped);
        break;
    }
}

/* Snapshot both inbound frames before freeing their pins. Clearing the
 * shared SPM latch after freeing either pin could lose a new wakeup. */
static BOOLEAN SnsPollPins(SNS_DEVICE *D, NTSTATUS *Control)
{
    const ULONG AckPin = 1U << MTK_HUB_PIN_ACK;
    const ULONG NotifyPin = 1U << MTK_HUB_PIN_NOTIFY_IN;
    const ULONG Pending = SnsRead(D, SnsMbox, MTK_HUB_MBOX_CLR);
    if (!Pending) return FALSE;
    uint8_t Ack[MTK_HUB_ACK_BYTES], Frame[MTK_HUB_NOTIFY_BYTES];
    if (Pending & AckPin) SnsReadWords(D, SnsMbox, MTK_HUB_PIN_ACK * 8U, Ack, sizeof(Ack));
    if (Pending & NotifyPin) SnsReadWords(D, SnsMbox, MTK_HUB_PIN_NOTIFY_IN * 8U, Frame, sizeof(Frame));
    SnsMboxClear(D, Pending);

    if ((Pending & AckPin) && Control) {
        int Firmware = 0;
        MTK_HUB_STATUS Result = MtkHubAcceptAck(&D->Link, Ack, &Firmware);
        if (Result == MtkHubOk) {
            ++D->Diag.Acks;
            *Control = STATUS_SUCCESS;
        } else if (Result == MtkHubRefused) {
            D->LastAckStatus = Firmware;
            D->Diag.LastFirmwareStatus = Firmware;
            SnsCount(D, &D->Diag.Refused);
            *Control = STATUS_DEVICE_PROTOCOL_ERROR;
        }
        /* Stale, corrupt and mismatched replies leave the deadline intact. */
    }
    if (Pending & NotifyPin) {
        MTK_HUB_NOTIFY Notify;
        ++D->Diag.Notifies;
        if (MtkHubParseNotify(Frame, &Notify) == MtkHubOk) SnsHandleNotify(D, &Notify);
        else SnsCount(D, &D->Diag.OtherDropped);
        /* The ISR will no longer see this pin. Dispatch from the normal
         * worker after the caller has committed the stream state. */
        if (Control) SnsQueueService(D);
    }
    /* Mailbox 2 is level-triggered. Clear unused inbound pins as well. */
    if (Pending & ~(AckPin | NotifyPin)) SnsCount(D, &D->Diag.OtherDropped);
    return TRUE;
}

static BOOLEAN SnsPoll(SNS_DEVICE *D)
{
    return SnsPollPins(D, NULL);
}

static BOOLEAN SnsDispatch(SNS_DEVICE *D, SNS_QUEUE_LIST *Queue)
{
    BOOLEAN FirstReport = FALSE;
    for (unsigned Index = 0; Index < Queue->Count; ++Index) {
        SENSOROBJECT Object = Queue->Entry[Index].Object;
        uint8_t Type = SnsSensorContext(Object)->Sensor->HubType;
        SensorsCxSensorDataReady(Object, &Queue->Entry[Index].Data.List);
        if (!(D->Diag.ReportedByType[Type / 32U] & SnsTypeBit(Type))) {
            D->Diag.ReportedByType[Type / 32U] |= SnsTypeBit(Type);
            FirstReport = TRUE;
        }
        D->Diag.Reports++;
    }
    Queue->Count = 0;
    return FirstReport;
}

static BOOLEAN SnsServicePending(SNS_DEVICE *D)
{
    if (D->StartupPending) return D->ReadySeen;
    return D->RestartPending || D->Events[MtkHubPayloadData].Pending || D->Events[MtkHubPayloadSuper].Pending;
}

static VOID SnsQueueService(SNS_DEVICE *D)
{
    if (D->ServiceReady && !D->ServiceQueued && SnsServicePending(D)) {
        D->ServiceQueued = TRUE;
        WdfWorkItemEnqueue(D->ServiceWork);
    }
}

VOID SnsServiceWork(WDFWORKITEM Work)
{
    SNS_DEVICE *D = SnsDeviceContext((WDFDEVICE)WdfWorkItemGetParentObject(Work));
    SNS_QUEUE_LIST *Queue = &D->Queue;
    for (unsigned Round = 0; Round < 64; ++Round) {
        WdfWaitLockAcquire(D->Lock, NULL);
        if (!D->ServiceReady || !SnsServicePending(D)) {
            D->ServiceQueued = FALSE;
            WdfWaitLockRelease(D->Lock);
            return;
        }
        if (D->StartupPending) (VOID)SnsContinueStartup(D);
        else if (D->RestartPending && NT_SUCCESS(SnsRestartHub(D))) SnsStartTimeSync(D);
        Queue->Count = 0;
        if (D->HubUp) (VOID)SnsDrain(D, Queue);
        WdfWaitLockRelease(D->Lock);

        BOOLEAN FirstReport = SnsDispatch(D, Queue);
        if (FirstReport) {
            WdfWaitLockAcquire(D->Lock, NULL);
            SnsDiagWrite(D);
            WdfWaitLockRelease(D->Lock);
        }
    }
    WdfWaitLockAcquire(D->Lock, NULL);
    D->ServiceQueued = FALSE;
    SnsQueueService(D);
    WdfWaitLockRelease(D->Lock);
}

BOOLEAN SnsIsr(WDFINTERRUPT Interrupt, ULONG MessageId)
{
    SNS_DEVICE *D = SnsDeviceContext(WdfInterruptGetDevice(Interrupt));
    BOOLEAN Seen = FALSE;
    UNREFERENCED_PARAMETER(MessageId);
    WdfWaitLockAcquire(D->Lock, NULL);
    D->Diag.Interrupts++;
    /* Save the wake cursor and clear the inbound pins before returning.
     * Reporting and restart I/O run on the worker once D0 is ready. */
    for (unsigned Round = 0; Round < 8 && SnsPoll(D); ++Round) Seen = TRUE;
    SnsQueueService(D);
    WdfWaitLockRelease(D->Lock);
    return Seen;
}

/* Poll the mailbox (no interrupt yet) until Flag is set or the time is up. */
static BOOLEAN SnsWaitFlag(SNS_DEVICE *D, BOOLEAN *Flag, ULONG Ms)
{
    ULONGLONG Start = GetTickCount64();
    for (;;) {
        BOOLEAN Received = SnsPoll(D);
        if (*Flag) return TRUE;
        if (GetTickCount64() - Start >= Ms) return FALSE;
        if (!Received) T70UserDelayMs(1);
    }
}

// ---- Bring-up --------------------------------------------------------------

static BOOLEAN SnsCatalogComplete(const SNS_DEVICE *D)
{
    for (unsigned Slot = 0; Slot < D->SensorSlots; ++Slot) {
        const SNS_SENSOR *S = &D->Sensors[Slot];
        if (!MtkHubListHas(&D->List, S->HubType)) return FALSE;
        if (!S->Created && !SnsMatchesCatalog(&D->List, S->HubType)) return FALSE;
    }
    return TRUE;
}

static BOOLEAN SnsReadListReply(SNS_DEVICE *D)
{
    MTK_HUB_RING *Ring = &D->Rings[MtkHubPayloadList];
    const uint32_t Base = SnsShare[MtkHubPayloadList].Offset + MTK_HUB_RING_HEADER;
    uint32_t Offset, Bytes;

    Ring->Read = 0;
    SnsRingStoreRead(D, MtkHubPayloadList);
    D->ListSeen = FALSE;
    D->ListWrite = 0;
    ++D->Diag.ListRequests;
    if (!NT_SUCCESS(SnsNotify(D, MtkHubNotifyList, 0)) || D->RestartPending) return FALSE;
    /* A list reply starts at byte zero in its dedicated ring. Parse only
     * complete records from a validated snapshot. */
    if (MtkHubRingSpan(Ring, D->ListWrite, &Offset, &Bytes) != MtkHubOk ||
        Offset != 0 || Bytes > sizeof(D->ListBytes)) return FALSE;
    SnsReadWords(D, SnsAux, Base, D->ListBytes, Bytes);
    MtkHubRingAdvance(Ring, Bytes);
    SnsRingStoreRead(D, MtkHubPayloadList);
    MtkHubListReset(&D->ListReply);
    MTK_HUB_STATUS Result = MtkHubListParse(&D->ListReply, D->ListBytes, Bytes);
    ++D->Diag.ListReplies;
    for (unsigned Index = 0; Index < ARRAYSIZE(D->Diag.ZeroGainMask); ++Index)
        D->Diag.ZeroGainMask[Index] |= D->ListReply.ZeroGainMask[Index];
    return Result == MtkHubOk;
}

static NTSTATUS SnsReadList(SNS_DEVICE *D, unsigned Attempts)
{
    for (unsigned Attempt = 0; Attempt < Attempts && !D->RestartPending; ++Attempt) {
        if (!SnsReadListReply(D)) continue;
        for (uint8_t Type = 1; Type < MTK_HUB_TYPE_LIMIT; ++Type) {
            /* Valid partial replies may arrive in either order. A created
             * sensor keeps its identity and units for this device lifetime. */
            if (!MtkHubListHas(&D->ListReply, Type)) continue;
            SNS_SENSOR *Existing = SnsByHubType(D, Type);
            if (Existing && Existing->Kind != MtkWinHubCustom && !SnsMatchesCatalog(&D->ListReply, Type))
                continue;
            if (!MtkHubListHas(&D->List, Type)) ++D->List.Count;
            else if (Existing || SnsMatchesCatalog(&D->List, Type) ||
                     !SnsMatchesCatalog(&D->ListReply, Type)) continue;
            D->List.Gain[Type] = D->ListReply.Gain[Type];
            RtlCopyMemory(D->List.Name[Type], D->ListReply.Name[Type], sizeof(D->List.Name[Type]));
            RtlCopyMemory(D->List.Vendor[Type], D->ListReply.Vendor[Type], sizeof(D->List.Vendor[Type]));
            D->Diag.ListMask[Type / 32U] |= SnsTypeBit(Type);
            if (!D->ByType[Type]) {
                /* A list has one entry per valid wire type. Stock slots
                 * are preassigned, so this index is bounded by 68. */
                if (D->SensorSlots >= ARRAYSIZE(D->Sensors)) return STATUS_DEVICE_CONFIGURATION_ERROR;
                SNS_SENSOR *S = &D->Sensors[D->SensorSlots++];
                S->Kind = MtkWinHubCustom;
                S->HubType = Type;
                D->ByType[Type] = S;
            }
        }
        /* One valid reply is enough for PnP. Resolve remaining entries
         * from the D0 timer so an absent part never holds up startup. */
        D->Diag.ListCount = D->List.Count;
        return STATUS_SUCCESS;
    }
    return STATUS_DEVICE_NOT_READY;
}

/* A slow reply leaves startup pending for a later interrupt or the D0
 * retry timer. Give the timer the full stock budget (ready.c:76-85). */
static NTSTATUS SnsRequestReady(SNS_DEVICE *D, ULONG ReadyMs)
{
    const ULONGLONG Start = GetTickCount64();
    /* Drop what the previous owner of the mailbox left behind. */
    while (SnsPoll(D) && GetTickCount64() - Start < ReadyMs) { }
    D->ReadySeen = FALSE;
    NTSTATUS Status = SnsNotify(D, MtkHubNotifyReady, ReadyMs);
    D->Diag.ReadyWaitMs = (uint32_t)(GetTickCount64() - Start);
    SnsStage(D, MtkSnsStageReady, Status);
    return Status;
}

static NTSTATUS SnsInitialReady(SNS_DEVICE *D, ULONG ReadyMs)
{
    UCHAR Table[MTK_HUB_FIRMWARE_STATUS_BYTES];
    /* ACPI provider, little-endian table ID "T7SC". */
    ULONG Size = GetSystemFirmwareTable(0x41435049U, 0x43533754U, Table, sizeof(Table));
    if (!MtkHubFirmwareReady(Table, Size)) return SnsRequestReady(D, ReadyMs);
    D->ReadySeen = TRUE;
    D->Diag.ReadyWaitMs = 0;
    SnsStage(D, MtkSnsStageReady, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

static VOID SnsResetCatalog(SNS_DEVICE *D)
{
    MtkHubListReset(&D->List);
    SnsZero(D->Diag.ListMask, sizeof(D->Diag.ListMask));
    D->Diag.ListCount = 0;
    D->CatalogRefreshes = SNS_CATALOG_REFRESHES;
    D->LateListChecks = 2;
}

/* Keep the stock pre-LIST order on every new SCP. A failed clock
 * transfer still needs the normal retry following UNMASK. */
static VOID SnsSyncCatalogClock(SNS_DEVICE *D)
{
    NTSTATUS Status = SnsTimeSync(D);
    D->ClockRestored = D->Masked && NT_SUCCESS(Status);
    SnsStage(D, MtkSnsStageTimeSync, Status);
}

/* After READY: shared memory, time base, list, calibration. */
static NTSTATUS SnsBringUp(SNS_DEVICE *D)
{
    NTSTATUS Status;
    D->Running = FALSE;
    D->RestartPending = FALSE;
    D->ReadySeen = FALSE;
    MtkHubCancelPending(&D->Link);

    Status = SnsShareMemory(D);
    SnsStage(D, MtkSnsStageShare, Status);
    if (!NT_SUCCESS(Status)) return Status;

    /* Stock sensor hub initialization proceeds to LIST after a
     * failed time-sync request (sensorhub driver and timesync.c). */
    SnsSyncCatalogClock(D);

    SnsResetCatalog(D);
    Status = SnsReadList(D, SNS_LIST_ATTEMPTS);
    SnsStage(D, MtkSnsStageList, Status);
    if (!NT_SUCCESS(Status)) return Status;

    SnsRestoreConfig(D, NULL);
    SnsStage(D, MtkSnsStageConfig, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

/* D0 return in the stock PM_POST_SUSPEND order (transceiver.c:813-817):
 * unmask, then time sync, whatever the hub answers. Then bring the streams
 * in line with what SensorsCx asked for. */
static NTSTATUS SnsResume(SNS_DEVICE *D)
{
    NTSTATUS Status = STATUS_SUCCESS;
    /* A PnP restart destroys the old UMDF context while the SCP still
     * remembers its MASK_NOTIFY. Restore notifications before enabling
     * any subscriptions, even on a new device's first D0 entry. */
    if (D->Masked) D->UnmaskAttempts = 2;
    if (D->UnmaskAttempts) {
        --D->UnmaskAttempts;
        Status = SnsControl(D, 0, MtkHubUnmaskNotify, NULL, 0);
        if (NT_SUCCESS(Status)) D->UnmaskAttempts = 0;
        if (D->Masked && !D->ClockRestored) (VOID)SnsTimeSync(D);
        D->ClockRestored = FALSE;
        D->Masked = FALSE;
    }
    for (unsigned Kind = 0; Kind < D->SensorSlots; ++Kind) {
        SNS_SENSOR *S = &D->Sensors[Kind];
        NTSTATUS Operation;
        if (!S->Created || !MtkHubListHas(&D->List, S->HubType)) continue;
        if (SnsWanted(S) == S->Enabled) {
            if (S->Enabled && S->TimingDirty) {
                Operation = SnsEnable(D, S);
                if (NT_SUCCESS(Operation)) S->TimingDirty = FALSE;
                if (NT_SUCCESS(Status)) Status = Operation;
            }
            continue;
        }
        if (S->Enabled) Operation = SnsDisable(D, S);
        else {
            MtkReportRestart(&S->Report);
            Operation = SnsEnable(D, S);
            if (NT_SUCCESS(Operation)) S->TimingDirty = FALSE;
        }
        if (NT_SUCCESS(Status)) Status = Operation;
    }
    return Status;
}

/* Preserve the Windows objects across an SCP restart. Restore streams
 * only after the new hub instance confirms the corresponding wire type. */
static NTSTATUS SnsRestartHub(SNS_DEVICE *D)
{
    NTSTATUS Status;
    /* Whatever was enabled went away with the old SCP instance. */
    for (unsigned Kind = 0; Kind < D->SensorSlots; ++Kind) {
        D->Sensors[Kind].Enabled = FALSE;
        D->Sensors[Kind].StopPending = FALSE;
        D->Sensors[Kind].MaxBatchLatencyNs = 0;
        D->Diag.EnabledMask &= ~SnsBit(D->Sensors[Kind].Kind);
    }
    D->RestartPending = FALSE;
    Status = SnsShareMemory(D);
    if (!NT_SUCCESS(Status)) { SnsStage(D, MtkSnsStageShare, Status); return Status; }
    SnsSyncCatalogClock(D);
    SnsResetCatalog(D);
    NTSTATUS ListStatus = SnsReadList(D, 1);
    if (D->RestartPending) return STATUS_DEVICE_NOT_READY;
    if (NT_SUCCESS(ListStatus)) {
        SnsRestoreConfig(D, NULL);
        ListStatus = SnsCreateSensors(D);
    }
    Status = SnsResume(D);
    SnsStage(D, MtkSnsStageD0, NT_SUCCESS(Status) ? ListStatus : Status);
    return Status;
}

// ---- Sensor objects --------------------------------------------------------

static VOID SnsSetKey(SENSOR_VALUE_PAIR *Pair, const PROPERTYKEY *Key) { Pair->Key = *Key; }

static VOID SnsAscii(WCHAR Out[17], const char In[16], const WCHAR *Fallback)
{
    unsigned Count = 0;
    for (unsigned Index = 0; Index < 16 && In[Index]; ++Index)
        Out[Count++] = (In[Index] >= 0x20 && In[Index] < 0x7f) ? (WCHAR)In[Index] : L'?';
    if (!Count)
        while (Fallback[Count] && Count < 16) { Out[Count] = Fallback[Count]; ++Count; }
    Out[Count] = 0;
}

static ULONG SnsAccelerometerBatchCapacity(const SNS_DEVICE *D)
{
    ULONG Capacity = SNS_STOCK_ACCEL_FIFO_SAMPLES;
    /* Either shared event ring can carry samples. Leave its empty slot and
     * use the smaller usable capacity as an upper bound for batching. */
    for (unsigned Payload = MtkHubPayloadData; Payload <= MtkHubPayloadSuper; ++Payload) {
        const MTK_HUB_RING *Ring = &D->Rings[Payload];
        const ULONG Slots = Ring->BufferBytes / Ring->ItemBytes;
        if (Capacity >= Slots) Capacity = Slots - 1U;
    }
    return Capacity;
}

static VOID SnsDescribe(SNS_DEVICE *D, SNS_SENSOR *S)
{
    const SNS_KIND *K = &SnsKinds[S->Kind];
    SENSOR_VALUE_PAIR *P;
    unsigned Count = 0;

    S->ZtsPressure = S->Kind == MtkWinBarometer && SnsNameIs(D->List.Name[S->HubType], "zts8032");
    if (S->Kind == MtkWinAccelerometer) S->BatchFifoSamples = SnsAccelerometerBatchCapacity(D);
    S->TypeGuid = *K->Type;
    S->CategoryGuid = *K->Category;
    S->UniqueId = SnsUniqueBase;
    S->UniqueId.Data4[7] = (UCHAR)S->Kind;
    if (S->Kind == MtkWinHubCustom) {
        S->UniqueId.Data4[6] = 0x42;
        S->UniqueId.Data4[7] = S->HubType;
    }
    SnsAscii(S->Manufacturer, D->List.Vendor[S->HubType], L"MediaTek");
    SnsAscii(S->Model, D->List.Name[S->HubType], L"SCP sensor hub");

    SENSOR_COLLECTION_LIST_INIT(&S->Enumeration.List, sizeof(S->Enumeration));
    P = S->Enumeration.List.List;
    SnsSetKey(&P[Count], &DEVPKEY_Sensor_Type); P[Count].Value.vt = VT_CLSID; P[Count++].Value.puuid = &S->TypeGuid;
    SnsSetKey(&P[Count], &DEVPKEY_Sensor_Category); P[Count].Value.vt = VT_CLSID; P[Count++].Value.puuid = &S->CategoryGuid;
    SnsSetKey(&P[Count], &DEVPKEY_Sensor_Manufacturer); P[Count].Value.vt = VT_LPWSTR; P[Count++].Value.pwszVal = S->Manufacturer;
    SnsSetKey(&P[Count], &DEVPKEY_Sensor_Model); P[Count].Value.vt = VT_LPWSTR; P[Count++].Value.pwszVal = S->Model;
    SnsSetKey(&P[Count], &DEVPKEY_Sensor_ConnectionType); SnsSetUlong(&P[Count++], SensorConnectionType_Integrated);
    SnsSetKey(&P[Count], &DEVPKEY_Sensor_PersistentUniqueId); P[Count].Value.vt = VT_CLSID; P[Count++].Value.puuid = &S->UniqueId;
    if (S->Kind == MtkWinAccelerometer || S->Kind == MtkWinSimpleOrientation ||
        S->Kind == MtkWinAmbientLight) {
        SnsSetKey(&P[Count], &DEVPKEY_Sensor_IsPrimary);
        SnsSetBool(&P[Count++], TRUE);
    }
    if (S->Kind == MtkWinAmbientLight) { SnsSetKey(&P[Count], &DEVPKEY_LightSensor_AutoBrightnessPreferred); SnsSetBool(&P[Count++], TRUE); }
    if (S->Kind == MtkWinProximity) { SnsSetKey(&P[Count], &DEVPKEY_Sensor_ProximityType); SnsSetUlong(&P[Count++], ProximityType_ObjectProximity); }
    if (SnsCustomNames[S->Kind]) {
        SnsSetKey(&P[Count], &DEVPKEY_Sensor_Name);
        P[Count].Value.vt = VT_LPWSTR;
        P[Count++].Value.pwszVal = S->Kind == MtkWinHubCustom ? S->Model : (PWSTR)SnsCustomNames[S->Kind];
        S->SubTypeGuid = SnsUniqueBase;
        S->SubTypeGuid.Data4[6] = S->Kind == MtkWinHubCustom ? 0x43 : 0x41;
        S->SubTypeGuid.Data4[7] = S->HubType;
        SnsSetKey(&P[Count], &DEVPKEY_Sensor_VendorDefinedSubType);
        P[Count].Value.vt = VT_CLSID;
        P[Count++].Value.puuid = &S->SubTypeGuid;
    }
    S->Enumeration.List.Count = Count;

    SENSOR_COLLECTION_LIST_INIT(&S->Properties.List, sizeof(S->Properties));
    P = S->Properties.List.List;
    Count = 0;
    SnsSetKey(&P[Count], &PKEY_Sensor_Type); P[Count].Value.vt = VT_CLSID; P[Count++].Value.puuid = &S->TypeGuid;
    SnsSetKey(&P[Count], &PKEY_Sensor_State); SnsSetUlong(&P[Count++], SensorState_Idle);
    SnsSetKey(&P[Count], &PKEY_Sensor_MinimumDataInterval_Ms); SnsSetUlong(&P[Count++], MtkWinSensorLimits(S->Kind)->MinimumIntervalMs);
    SnsSetKey(&P[Count], &PKEY_Sensor_MaximumDataFieldSize_Bytes); SnsSetUlong(&P[Count++], (ULONG)SNS_LIST_BYTES(K->DataCount));
    if (S->Kind == MtkWinOrientation || S->Kind == MtkWinRelativeOrientation || S->Kind == MtkWinGeomagneticOrientation) {
        SnsSetKey(&P[Count], &PKEY_OrientationSensor_GyroscopeUsed);
        SnsSetBool(&P[Count++], S->Kind != MtkWinGeomagneticOrientation);
    }
    if (S->Kind == MtkWinPedometer) {
        SnsSetKey(&P[Count], &PKEY_SensorData_SupportedStepTypes);
        SnsSetUlong(&P[Count++], PedometerStepType_Unknown);
    }
    if (S->BatchFifoSamples) {
        SnsSetKey(&P[Count], &PKEY_Sensor_FifoReservedSize_Samples);
        SnsSetUlong(&P[Count++], 0); /* The shared rings reserve no per-sensor slots. */
        SnsSetKey(&P[Count], &PKEY_Sensor_FifoMaxSize_Samples);
        SnsSetUlong(&P[Count++], S->BatchFifoSamples);
    }
    /* This capability is for S0 idle; the enumeration property describes
     * wake from system sleep states. */
    const BOOLEAN Wake = SnsWakeCapable(S);
    if (Wake || S->BatchFifoSamples) {
        SnsSetKey(&P[Count], &PKEY_Sensor_WakeCapable);
        SnsSetBool(&P[Count++], Wake);
    }
    S->Properties.List.Count = Count;

    S->Fields.List.AllocatedSizeInBytes = sizeof(S->Fields);
    S->Fields.List.Count = K->DataCount;
    SENSOR_COLLECTION_LIST_INIT(&S->Data.List, (ULONG)SNS_LIST_BYTES(K->DataCount));
    for (unsigned Index = 0; Index < K->DataCount; ++Index) {
        S->Fields.List.List[Index] = *K->Data[Index];
        S->Data.List.List[Index].Key = *K->Data[Index];
    }
    S->Data.List.Count = K->DataCount;
}

static NTSTATUS SnsRegisterSensor(SNS_DEVICE *D, SNS_SENSOR *S)
{
    WDF_OBJECT_ATTRIBUTES Attributes;
    SENSOR_CONFIG Config;
    SENSOROBJECT Object;

    S->Device = D;
    MtkReportInit(&S->Report, S->Kind);
    SnsDescribe(D, S);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, SNS_SENSOR_CONTEXT);
    NTSTATUS Status = SensorsCxSensorCreate(D->Device, &Attributes, &Object);
    if (!NT_SUCCESS(Status)) return Status;
    SnsSensorContext(Object)->Sensor = S;
    S->Object = Object;
    SENSOR_CONFIG_INIT(&Config);
    Config.pEnumerationList = &S->Enumeration.List;
    Status = SensorsCxSensorInitialize(Object, &Config);
    if (!NT_SUCCESS(Status)) {
        SnsSensorContext(Object)->Sensor = NULL;
        S->Object = NULL;
        WdfObjectDelete(Object);
        return Status;
    }
    S->Created = TRUE;
    D->Diag.CreatedMask |= SnsBit(S->Kind);
    return STATUS_SUCCESS;
}

static NTSTATUS SnsCreateSensors(SNS_DEVICE *D)
{
    NTSTATUS FirstError = STATUS_SUCCESS;
    BOOLEAN AnyCreated = FALSE;
    for (unsigned Slot = 0; Slot < D->SensorSlots; ++Slot) {
        SNS_SENSOR *S = &D->Sensors[Slot];
        if (S->Created) {
            AnyCreated = TRUE;
            continue;
        }
        uint8_t Type = S->HubType;
        if (!MtkHubListHas(&D->List, Type)) continue;
        /* The vendor codes 55..57 also have other meanings. Give a partial
         * list time to identify the model before exposing its raw data. */
        if (Slot < MtkWinSensorCount) {
            if (SnsMatchesCatalog(&D->List, Type)) S->Kind = (MTK_WIN_SENSOR)Slot;
            else if (D->CatalogRefreshes) continue;
            else S->Kind = MtkWinHubCustom;
        }
        NTSTATUS Status = SnsRegisterSensor(D, S);
        uint32_t Bit = SnsTypeBit(Type);
        if (!NT_SUCCESS(Status)) {
            D->Diag.RegistrationFailed[Type / 32U] |= Bit;
            D->Diag.LastRegistrationType = Type;
            D->Diag.LastRegistrationStatus = Status;
            if (NT_SUCCESS(FirstError)) FirstError = Status;
            continue;
        }
        D->Diag.RegistrationFailed[Type / 32U] &= ~Bit;
        D->Diag.CreatedByType[Type / 32U] |= Bit;
        AnyCreated = TRUE;
    }
    /* A rejected descriptor must not take down the other streams. */
    return AnyCreated ? STATUS_SUCCESS : FirstError;
}

static SNS_SENSOR *SnsFromObject(SENSOROBJECT Object)
{
    SNS_SENSOR_CONTEXT *Context = SnsSensorContext(Object);
    return Context ? Context->Sensor : NULL;
}

static VOID SnsSetState(SNS_SENSOR *S, SENSOR_STATE State)
{
    for (ULONG Index = 0; Index < S->Properties.List.Count; ++Index)
        if (SnsKeyEqual(&S->Properties.List.List[Index].Key, &PKEY_Sensor_State))
            S->Properties.List.List[Index].Value.ulVal = (ULONG)State;
}

// ---- SensorsCx callbacks ---------------------------------------------------

static NTSTATUS SnsReferenceD0(SNS_DEVICE *D, BOOLEAN *Reference)
{
    *Reference = FALSE;
    if (!D->IdleConfigured) return STATUS_SUCCESS;
    /* Waiting for D0 can call our power callbacks, which need the device lock. */
    NTSTATUS Status = WdfDeviceStopIdle(D->Device, TRUE);
    *Reference = NT_SUCCESS(Status);
    return Status;
}

static BOOLEAN SnsCanConfigure(SNS_DEVICE *D)
{
    return D->HubUp && D->InD0 && !D->Masked && !D->RestartPending;
}

/* Only bypass a repeated request if there is no work left to reconcile.
 * New requests still take the D0 reference outside the device lock and
 * recheck the state afterwards. */
static BOOLEAN SnsAlreadyApplied(SNS_SENSOR *S, BOOLEAN Wake, BOOLEAN Request)
{
    SNS_DEVICE *D = S->Device;
    WdfWaitLockAcquire(D->Lock, NULL);
    BOOLEAN Applied = SnsCanConfigure(D) && !D->UnmaskAttempts &&
        !S->TimingDirty && !S->StopPending && (Wake ? S->WakeRequested : S->Started) == Request &&
        S->Enabled == SnsWanted(S) &&
        S->IdleReference == (D->IdleConfigured && S->Started && !S->WakeRequested);
    WdfWaitLockRelease(D->Lock);
    return Applied;
}

NTSTATUS SnsStart(SENSOROBJECT Object)
{
    SNS_SENSOR *S = SnsFromObject(Object);
    SNS_DEVICE *D;
    NTSTATUS Status;
    BOOLEAN Reference;
    if (!S) return STATUS_INVALID_PARAMETER;
    if (SnsAlreadyApplied(S, FALSE, TRUE)) return STATUS_SUCCESS;
    D = S->Device;
    Status = SnsReferenceD0(D, &Reference);
    if (!NT_SUCCESS(Status)) return Status;

    WdfWaitLockAcquire(D->Lock, NULL);
    if (!SnsCanConfigure(D)) Status = STATUS_DEVICE_NOT_READY;
    else {
        if (!S->Started) MtkReportRestart(&S->Report);
        if (!S->Enabled) Status = SnsEnable(D, S);
        if (NT_SUCCESS(Status)) {
            S->Started = TRUE;
            if (Reference && !S->WakeRequested && !S->IdleReference) {
                S->IdleReference = TRUE;
                Reference = FALSE;
            }
            D->Diag.StartedMask |= SnsBit(S->Kind);
            SnsSetState(S, SensorState_Active);
        }
    }
    SnsDiagWrite(D);
    WdfWaitLockRelease(D->Lock);
    if (Reference) WdfDeviceResumeIdle(D->Device);
    return Status;
}

NTSTATUS SnsStop(SENSOROBJECT Object)
{
    SNS_SENSOR *S = SnsFromObject(Object);
    SNS_DEVICE *D;
    BOOLEAN Reference;
    if (!S) return STATUS_INVALID_PARAMETER;
    D = S->Device;
    WdfWaitLockAcquire(D->Lock, NULL);
    if (!S->Started && !S->IdleReference && (!S->Enabled || S->WakeRequested)) {
        WdfWaitLockRelease(D->Lock);
        return STATUS_SUCCESS;
    }
    Reference = S->IdleReference;
    S->IdleReference = FALSE;
    S->Started = FALSE;
    D->Diag.StartedMask &= ~SnsBit(S->Kind);
    if (!S->WakeRequested) {
        if (S->Enabled && SnsCanConfigure(D)) (VOID)SnsDisable(D, S);
        SnsSetState(S, SensorState_Idle);
    }
    SnsDiagWrite(D);
    WdfWaitLockRelease(D->Lock);
    if (Reference) WdfDeviceResumeIdle(D->Device);
    return STATUS_SUCCESS;
}

NTSTATUS SnsEnableWake(SENSOROBJECT Object)
{
    SNS_SENSOR *S = SnsFromObject(Object);
    if (!S) return STATUS_INVALID_PARAMETER;
    if (!SnsWakeCapable(S)) return STATUS_NOT_SUPPORTED;
    SNS_DEVICE *D = S->Device;
    if (SnsAlreadyApplied(S, TRUE, TRUE)) return STATUS_SUCCESS;
    BOOLEAN Reference, StreamReference = FALSE;
    NTSTATUS Status = SnsReferenceD0(D, &Reference);
    if (!NT_SUCCESS(Status)) return Status;

    WdfWaitLockAcquire(D->Lock, NULL);
    if (!SnsCanConfigure(D)) Status = STATUS_DEVICE_NOT_READY;
    else {
        if (!S->Enabled) {
            MtkReportRestart(&S->Report);
            Status = SnsEnable(D, S);
        }
        if (NT_SUCCESS(Status)) {
            S->WakeRequested = TRUE;
            D->Diag.RequestedWakeMask |= SnsBit(S->Kind);
            StreamReference = S->IdleReference;
            S->IdleReference = FALSE;
            SnsSetState(S, SensorState_Active);
        }
    }
    SnsDiagWrite(D);
    WdfWaitLockRelease(D->Lock);
    if (StreamReference) WdfDeviceResumeIdle(D->Device);
    if (Reference) WdfDeviceResumeIdle(D->Device);
    return Status;
}

NTSTATUS SnsDisableWake(SENSOROBJECT Object)
{
    SNS_SENSOR *S = SnsFromObject(Object);
    if (!S) return STATUS_INVALID_PARAMETER;
    if (!SnsWakeCapable(S)) return STATUS_NOT_SUPPORTED;
    SNS_DEVICE *D = S->Device;
    if (SnsAlreadyApplied(S, TRUE, FALSE)) return STATUS_SUCCESS;
    BOOLEAN Reference;
    NTSTATUS Status = SnsReferenceD0(D, &Reference);
    if (!NT_SUCCESS(Status)) return Status;

    WdfWaitLockAcquire(D->Lock, NULL);
    S->WakeRequested = FALSE;
    D->Diag.RequestedWakeMask &= ~SnsBit(S->Kind);
    if (S->Started) {
        if (Reference && !S->IdleReference) {
            S->IdleReference = TRUE;
            Reference = FALSE;
        }
    } else {
        if (S->Enabled && SnsCanConfigure(D)) Status = SnsDisable(D, S);
        SnsSetState(S, SensorState_Idle);
    }
    SnsDiagWrite(D);
    WdfWaitLockRelease(D->Lock);
    if (Reference) WdfDeviceResumeIdle(D->Device);
    return Status;
}

static NTSTATUS SnsCopyList(PSENSOR_COLLECTION_LIST Source, PSENSOR_COLLECTION_LIST Target, PULONG Size)
{
    ULONG Needed;
    if (!Size) return STATUS_INVALID_PARAMETER;
    Needed = CollectionsListGetMarshalledSize(Source);
    *Size = Needed;
    if (!Target) return STATUS_SUCCESS;
    if (Target->AllocatedSizeInBytes < Needed) return STATUS_INSUFFICIENT_RESOURCES;
    return CollectionsListCopyAndMarshall(Target, Source);
}

NTSTATUS SnsGetFields(SENSOROBJECT Object, PSENSOR_PROPERTY_LIST Fields, PULONG Size)
{
    SNS_SENSOR *S = SnsFromObject(Object);
    ULONG Needed;
    if (!S || !Size) return STATUS_INVALID_PARAMETER;
    Needed = (ULONG)SNS_KEYS_BYTES(S->Fields.List.Count);
    *Size = Needed;
    if (!Fields) return STATUS_SUCCESS;
    if (Fields->AllocatedSizeInBytes < Needed) return STATUS_INSUFFICIENT_RESOURCES;
    Fields->Count = S->Fields.List.Count;
    RtlCopyMemory(Fields->List, S->Fields.List.List, S->Fields.List.Count * sizeof(PROPERTYKEY));
    return STATUS_SUCCESS;
}

NTSTATUS SnsGetProperties(SENSOROBJECT Object, PSENSOR_COLLECTION_LIST Properties, PULONG Size)
{
    SNS_SENSOR *S = SnsFromObject(Object);
    NTSTATUS Status;
    if (!S) return STATUS_INVALID_PARAMETER;
    WdfWaitLockAcquire(S->Device->Lock, NULL);
    Status = SnsCopyList(&S->Properties.List, Properties, Size);
    WdfWaitLockRelease(S->Device->Lock);
    return Status;
}

NTSTATUS SnsGetFieldProperties(SENSOROBJECT Object, const PROPERTYKEY *Field, PSENSOR_COLLECTION_LIST Properties, PULONG Size)
{
    SNS_SENSOR *S = SnsFromObject(Object);
    const SNS_KIND *K;
    SNS_FIELD_LIST List;
    BOOLEAN Known = FALSE;
    if (!S || !Field || !Size) return STATUS_INVALID_PARAMETER;
    K = &SnsKinds[S->Kind];
    if (K->Resolution == 0.0f) return STATUS_NOT_SUPPORTED;
    BOOLEAN Zts = S->ZtsPressure;
    BOOLEAN Positive = S->Kind == MtkWinAmbientLight || S->Kind == MtkWinBarometer || S->Kind == MtkWinHinge;
    for (unsigned Index = 1; Index < K->DataCount; ++Index)
        if (SnsKeyEqual(Field, K->Data[Index]) && !SnsKeyEqual(Field, &PKEY_SensorData_MagnetometerAccuracy)) Known = TRUE;
    if (!Known) return STATUS_NOT_SUPPORTED;
    if (!Properties) {
        *Size = S->Device->ScalarBytes[3];
        return STATUS_SUCCESS;
    }
    SENSOR_COLLECTION_LIST_INIT(&List.List, sizeof(List));
    SnsSetKey(&List.List.List[0], &PKEY_SensorDataField_Resolution); SnsSetFloat(&List.List.List[0], Zts ? 0.000005f : K->Resolution);
    SnsSetKey(&List.List.List[1], &PKEY_SensorDataField_RangeMinimum);
    SnsSetFloat(&List.List.List[1], Positive ? 0.0f : -K->Range);
    SnsSetKey(&List.List.List[2], &PKEY_SensorDataField_RangeMaximum); SnsSetFloat(&List.List.List[2], Zts ? 1.2f : K->Range);
    List.List.Count = 3;
    return SnsCopyList(&List.List, Properties, Size);
}

NTSTATUS SnsGetInterval(SENSOROBJECT Object, PULONG Ms)
{
    SNS_SENSOR *S = SnsFromObject(Object);
    if (!S || !Ms) return STATUS_INVALID_PARAMETER;
    WdfWaitLockAcquire(S->Device->Lock, NULL);
    *Ms = S->Report.IntervalMs;
    WdfWaitLockRelease(S->Device->Lock);
    return STATUS_SUCCESS;
}

/* Called with the device lock. An active ENABLE replaces the timing while
 * keeping the sample ring and report history; a refused one leaves the old
 * timing, as transceiver_batch does. An idle sensor takes it when enabled. */
static NTSTATUS SnsSetTiming(SNS_SENSOR *S, ULONG IntervalMs, ULONG BatchLatencyMs)
{
    SNS_DEVICE *D = S->Device;
    const ULONG OldInterval = S->Report.IntervalMs;
    const ULONG OldBatch = S->BatchLatencyMs;
    const uint64_t OldLatency = SnsBatchLatency(S);

    S->Report.IntervalMs = IntervalMs;
    S->BatchLatencyMs = BatchLatencyMs;
    if (!S->Enabled ||
        (OldLatency == SnsBatchLatency(S) &&
         MtkReportHubPeriodNs(S->Kind, OldInterval) == MtkReportHubPeriodNs(S->Kind, IntervalMs)))
        return STATUS_SUCCESS;
    if (!SnsCanConfigure(D)) {
        S->TimingDirty = TRUE;
        return STATUS_SUCCESS;
    }

    NTSTATUS Status = SnsEnable(D, S);
    if (!NT_SUCCESS(Status)) {
        S->Report.IntervalMs = OldInterval;
        S->BatchLatencyMs = OldBatch;
    } else {
        S->TimingDirty = FALSE;
        if (OldLatency) {
            /* Deliver what was buffered under the old latency. */
            (VOID)SnsControl(D, S->HubType, MtkHubFlush, NULL, 0);
        }
    }
    return Status;
}

NTSTATUS SnsSetInterval(SENSOROBJECT Object, ULONG Ms)
{
    SNS_SENSOR *S = SnsFromObject(Object);
    if (!S) return STATUS_INVALID_PARAMETER;
    WdfWaitLockAcquire(S->Device->Lock, NULL);
    NTSTATUS Status = SnsSetTiming(S, MtkReportClampInterval(S->Kind, Ms), S->BatchLatencyMs);
    WdfWaitLockRelease(S->Device->Lock);
    return Status;
}

NTSTATUS SnsSetBatchLatency(SENSOROBJECT Object, ULONG Ms)
{
    SNS_SENSOR *S = SnsFromObject(Object);
    if (!S) return STATUS_INVALID_PARAMETER;
    if (!S->BatchFifoSamples) return Ms ? STATUS_NOT_SUPPORTED : STATUS_SUCCESS;

    WdfWaitLockAcquire(S->Device->Lock, NULL);
    NTSTATUS Status = SnsSetTiming(S, S->Report.IntervalMs, Ms);
    WdfWaitLockRelease(S->Device->Lock);
    return Status;
}

NTSTATUS SnsGetThresholds(SENSOROBJECT Object, PSENSOR_COLLECTION_LIST Thresholds, PULONG Size)
{
    SNS_SENSOR *S = SnsFromObject(Object);
    SNS_THRESHOLD_LIST List;
    const SNS_KIND *K;
    unsigned Count;
    if (!S || !Size) return STATUS_INVALID_PARAMETER;
    K = &SnsKinds[S->Kind];
    Count = MtkWinThresholdCount(S->Kind);
    if (!Thresholds) {
        *Size = S->Kind == MtkWinPedometer ? S->Device->StepThresholdBytes : S->Device->ScalarBytes[Count];
        return STATUS_SUCCESS;
    }
    SENSOR_COLLECTION_LIST_INIT(&List.List, sizeof(List));
    WdfWaitLockAcquire(S->Device->Lock, NULL);
    for (unsigned Index = 0; Index < Count; ++Index) {
        SnsSetKey(&List.List.List[Index], K->Thresholds[Index]);
        if (S->Kind == MtkWinPedometer) SnsSetUlong(&List.List.List[Index], (ULONG)S->Report.Threshold[Index]);
        else SnsSetFloat(&List.List.List[Index], S->Report.Threshold[Index]);
    }
    WdfWaitLockRelease(S->Device->Lock);
    List.List.Count = Count;
    return SnsCopyList(&List.List, Thresholds, Size);
}

NTSTATUS SnsSetThresholds(SENSOROBJECT Object, PSENSOR_COLLECTION_LIST Thresholds)
{
    SNS_SENSOR *S = SnsFromObject(Object);
    const SNS_KIND *K;
    float Values[3];
    unsigned Count;
    NTSTATUS Status = STATUS_SUCCESS;
    if (!S || !Thresholds) return STATUS_INVALID_PARAMETER;
    K = &SnsKinds[S->Kind];
    Count = MtkWinThresholdCount(S->Kind);
    if (Thresholds->AllocatedSizeInBytes < SNS_LIST_BYTES(0) ||
        Thresholds->Count > (Thresholds->AllocatedSizeInBytes - SNS_LIST_BYTES(0)) / sizeof(SENSOR_VALUE_PAIR))
        return STATUS_INVALID_PARAMETER;
    WdfWaitLockAcquire(S->Device->Lock, NULL);
    for (unsigned Index = 0; Index < 3; ++Index) Values[Index] = S->Report.Threshold[Index];
    for (ULONG Entry = 0; Entry < Thresholds->Count && NT_SUCCESS(Status); ++Entry) {
        const SENSOR_VALUE_PAIR *Pair = &Thresholds->List[Entry];
        unsigned Index = Count;
        for (unsigned Key = 0; Key < Count; ++Key)
            if (SnsKeyEqual(&Pair->Key, K->Thresholds[Key])) Index = Key;
        if (Index == Count) Status = STATUS_INVALID_PARAMETER;
        else if (Pair->Value.vt == VT_R4) Values[Index] = Pair->Value.fltVal;
        else if (Pair->Value.vt == VT_UI4 && S->Kind == MtkWinPedometer) Values[Index] = (float)Pair->Value.ulVal;
        else Status = STATUS_INVALID_PARAMETER;
    }
    if (NT_SUCCESS(Status) && !MtkReportSetThresholds(&S->Report, S->Kind, Values)) Status = STATUS_INVALID_PARAMETER;
    WdfWaitLockRelease(S->Device->Lock);
    return Status;
}

NTSTATUS SnsIoControl(SENSOROBJECT Object, WDFREQUEST Request, size_t Out, size_t In, ULONG Code)
{
    UNREFERENCED_PARAMETER(Object); UNREFERENCED_PARAMETER(Request);
    UNREFERENCED_PARAMETER(Out); UNREFERENCED_PARAMETER(In); UNREFERENCED_PARAMETER(Code);
    return STATUS_NOT_SUPPORTED;
}

// ---- PnP and power ---------------------------------------------------------

static NTSTATUS SnsMap(SNS_DEVICE *D, SNS_REGION Region, PCM_PARTIAL_RESOURCE_DESCRIPTOR R)
{
    /* Register pages are page aligned; the scp_share payloads (ids 2 and
     * 8..12) start at 0x100 multiples inside the LK reservation. */
    static const ULONG Minimum[SnsRegionCount] = { SNS_CFG_BYTES, MTK_HUB_MBOX_BYTES, SNS_DATA_BYTES, SNS_AUX_BYTES };
    ULONG Length = R->u.Memory.Length;
    if (Length < Minimum[Region] || (Region >= SnsData && Length != Minimum[Region]) ||
        (R->u.Memory.Start.QuadPart & (Region < SnsData ? 0xFFF : 0x3)) || R->u.Memory.Start.QuadPart <= 0 ||
        (ULONGLONG)R->u.Memory.Start.QuadPart + Length > 0x100000000ULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    D->Phys[Region] = R->u.Memory.Start;
    D->Bytes[Region] = Length;
    return WdfDeviceMapIoSpace(D->Device, R->u.Memory.Start, Length, MmNonCached, &D->Base[Region]);
}

static VOID SnsUnmap(SNS_DEVICE *D)
{
    for (unsigned Region = 0; Region < SnsRegionCount; ++Region) {
        if (D->Base[Region]) WdfDeviceUnmapIoSpace(D->Device, D->Base[Region], D->Bytes[Region]);
        D->Base[Region] = NULL;
    }
}

static NTSTATUS SnsConnectInterrupt(SNS_DEVICE *D, PCM_PARTIAL_RESOURCE_DESCRIPTOR Raw,
    PCM_PARTIAL_RESOURCE_DESCRIPTOR Translated)
{
    WDF_INTERRUPT_CONFIG Config;
    BOOLEAN Wake;
    if (!Raw || Raw->Type != CmResourceTypeInterrupt || Raw->u.Interrupt.Vector != SNS_MBOX_GSIV ||
        ((Raw->Flags | Translated->Flags) & (CM_RESOURCE_INTERRUPT_LATCHED | CM_RESOURCE_INTERRUPT_MESSAGE)) ||
        Raw->ShareDisposition == CmResourceShareShared || Translated->ShareDisposition == CmResourceShareShared)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    Wake = ((Raw->Flags | Translated->Flags) & CM_RESOURCE_INTERRUPT_WAKE_HINT) != 0;
    if (Wake || D->IdleConfigured) {
        WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS Idle;
        WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS_INIT(&Idle, IdleCanWakeFromS0);
        Idle.DxState = PowerDeviceD3;
        Idle.ExcludeD3Cold = WdfTrue;
        Idle.Enabled = Wake ? WdfTrue : WdfFalse;
        NTSTATUS Status = WdfDeviceAssignS0IdleSettings(D->Device, &Idle);
        if (!NT_SUCCESS(Status)) return Status;
        D->IdleConfigured = Wake;
    }

    WDF_INTERRUPT_CONFIG_INIT(&Config, SnsIsr, NULL);
    Config.PassiveHandling = TRUE;
    Config.CanWakeDevice = Wake;
    Config.InterruptRaw = Raw;
    Config.InterruptTranslated = Translated;
    NTSTATUS Status = WdfInterruptCreate(D->Device, &Config, WDF_NO_OBJECT_ATTRIBUTES, &D->Interrupt);
    D->WakeInterrupt = NT_SUCCESS(Status) && Wake;
    return Status;
}

static NTSTATUS SnsInitializeHub(SNS_DEVICE *D)
{
    NTSTATUS Status = SnsBringUp(D);
    if (NT_SUCCESS(Status)) {
        Status = SnsCreateSensors(D);
        SnsStage(D, MtkSnsStageSensors, Status);
    }
    D->HubUp = D->Running = NT_SUCCESS(Status);
    if (D->HubUp) D->UnmaskAttempts = 2;
    D->StartupPending = !D->HubUp;
    return Status;
}

static BOOLEAN SnsCalibrationPending(const SNS_DEVICE *D)
{
    for (unsigned Type = 1; Type < MTK_HUB_TYPE_LIMIT; ++Type)
        if (D->CalDirty[Type]) return TRUE;
    return FALSE;
}

/* Preserve the first idle cycle, every failure, the recovery and changed
 * calibration. After that, sample successful wake cycles on the return
 * to D0 at powers of two. Suppression never changes a firmware operation. */
static VOID SnsPowerStage(SNS_DEVICE *D, MTK_SNS_STAGE Stage, NTSTATUS Status)
{
    const uint32_t Exits = D->Diag.D0Exits;
    if (D->IdleWithWake && Exits > 1 && NT_SUCCESS(Status) && NT_SUCCESS(D->Diag.StageStatus) &&
        (Stage == MtkSnsStageDx || (Exits & (Exits - 1U))) && !SnsCalibrationPending(D)) {
        D->Diag.Stage = (uint32_t)Stage;
        D->Diag.StageStatus = Status;
        return;
    }
    SnsStage(D, Stage, Status);
}

static BOOLEAN SnsCatalogDiscoveryPending(const SNS_DEVICE *D)
{
    if (!D->CatalogRefreshes) return FALSE;
    for (unsigned Slot = 0; Slot < D->SensorSlots; ++Slot) {
        const SNS_SENSOR *S = &D->Sensors[Slot];
        if (!S->Created || !MtkHubListHas(&D->List, S->HubType)) return TRUE;
    }
    return FALSE;
}

static VOID SnsStartTimeSync(SNS_DEVICE *D)
{
    if (D->StartupPending && !D->ReadyRetries) return;
    const ULONG Ms = D->StartupPending ? SNS_READY_RECHECK_MS :
        SnsCatalogDiscoveryPending(D) ? SNS_CATALOG_RECHECK_MS : SNS_SYNC_MS;
    WdfTimerStart(D->SyncTimer, WDF_REL_TIMEOUT_IN_MS(Ms));
}

static NTSTATUS SnsContinueStartup(SNS_DEVICE *D)
{
    NTSTATUS Status = SnsInitializeHub(D);
    if (!NT_SUCCESS(Status)) return Status;
    Status = SnsResume(D);
    SnsStage(D, MtkSnsStageD0, Status);
    SnsStartTimeSync(D);
    return Status;
}

NTSTATUS SnsPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    T70_TRACE_ENTRY();
    SNS_DEVICE *D = SnsDeviceContext(Device);
    NTSTATUS Status = STATUS_SUCCESS;
    ULONG Memory = 0, Interrupts = 0, Count = WdfCmResourceListGetCount(Translated);

    WdfWaitLockAcquire(D->Lock, NULL);
    D->Diag.Magic = MTK_SENSORS_DIAG_MAGIC;
    D->Diag.Version = MTK_SENSORS_DIAG_VERSION;
    D->Diag.Bytes = MTK_SENSORS_DIAG_BYTES;

    for (ULONG Index = 0; Index < Count && NT_SUCCESS(Status); ++Index) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR R = WdfCmResourceListGetDescriptor(Translated, Index);
        if (!R) { Status = STATUS_DEVICE_CONFIGURATION_ERROR; break; }
        if (R->Type == CmResourceTypeMemory) {
            if (Memory >= SnsRegionCount) Status = STATUS_DEVICE_CONFIGURATION_ERROR;
            else Status = SnsMap(D, (SNS_REGION)Memory++, R);
        } else if (R->Type == CmResourceTypeInterrupt) {
            if (Interrupts++ || D->Interrupt) { Status = STATUS_DEVICE_CONFIGURATION_ERROR; break; }
            Status = SnsConnectInterrupt(D, WdfCmResourceListGetDescriptor(Raw, Index), R);
        }
    }
    if (NT_SUCCESS(Status) && (Memory != SnsRegionCount || Interrupts != 1)) Status = STATUS_DEVICE_CONFIGURATION_ERROR;
    D->Diag.DataPhys = (uint64_t)D->Phys[SnsData].QuadPart;
    D->Diag.DataBytes = (uint32_t)D->Bytes[SnsData];
    D->Diag.AuxPhys = (uint64_t)D->Phys[SnsAux].QuadPart;
    D->Diag.AuxBytes = (uint32_t)D->Bytes[SnsAux];
    SnsStage(D, MtkSnsStageResources, Status);
    if (NT_SUCCESS(Status)) SnsStage(D, MtkSnsStageInterrupt, STATUS_SUCCESS);

    if (NT_SUCCESS(Status)) {
        SnsLoadCalibration(D);
        D->Running = FALSE;
        D->StartupPending = TRUE;
        Status = SnsInitialReady(D, SNS_PNP_READY_MS);
        if (NT_SUCCESS(Status)) Status = SnsInitializeHub(D);
        /* A silent hub leaves the driver loaded, waiting for the next READY. */
        if (Status == STATUS_DEVICE_BUSY || Status == STATUS_DEVICE_NOT_READY || Status == STATUS_IO_TIMEOUT)
            Status = STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(Status)) SnsCloseAwakeTarget(D);
    WdfWaitLockRelease(D->Lock);
    if (!NT_SUCCESS(Status)) SnsUnmap(D);
    return (NTSTATUS)T70_TRACE_RESULT(Status);
}

/* timesync_timer_func: sync and re-arm; only D0 keeps the timer running. */
VOID SnsSyncTimer(WDFTIMER Timer)
{
    SNS_DEVICE *D = SnsDeviceContext((WDFDEVICE)WdfTimerGetParentObject(Timer));
    WdfWaitLockAcquire(D->Lock, NULL);
    if (D->InD0 && D->StartupPending && D->ReadyRetries) {
        /* SPM0 can be published after SensorsCx enters D0. Retry the
         * operation after PnP has returned, without resetting the SCP. */
        --D->ReadyRetries;
        if (D->ReadySeen || NT_SUCCESS(SnsInitialReady(D, SNS_READY_MS))) (VOID)SnsContinueStartup(D);
        if (!D->HubUp) SnsStartTimeSync(D);
    } else if (D->InD0 && D->HubUp) {
        if (SnsCanConfigure(D)) {
            if (D->UnmaskAttempts) {
                NTSTATUS Status = SnsResume(D);
                SnsStage(D, MtkSnsStageD0, Status);
            }
            const BOOLEAN Quick = SnsCatalogDiscoveryPending(D);
            if (!Quick && NT_SUCCESS(SnsTimeSync(D))) SnsRetryStop(D);
            /* Some hubs publish the optical pair late. Bound these checks
             * to two normal sync ticks. Never start a polling timer for a
             * part that may not be fitted. */
            const BOOLEAN Late = !Quick && D->LateListChecks &&
                (!MtkHubListHas(&D->List, MtkHubLight) || !MtkHubListHas(&D->List, MtkHubProximity));
            if (Quick || Late) {
                /* Retry every missing type, including independent failures
                 * creating an object from a valid earlier list. */
                if (Quick) --D->CatalogRefreshes;
                else --D->LateListChecks;
                uint32_t PreviousMask[ARRAYSIZE(D->Diag.ListMask)];
                RtlCopyMemory(PreviousMask, D->Diag.ListMask, sizeof(PreviousMask));
                uint32_t PreviousCount = D->List.Count;
                if (!SnsCatalogComplete(D)) (VOID)SnsReadList(D, 1);
                if (!D->RestartPending) {
                    SnsRestoreConfig(D, PreviousMask);
                    NTSTATUS Status = SnsCreateSensors(D);
                    if (D->List.Count > PreviousCount && NT_SUCCESS(Status)) Status = SnsResume(D);
                    if (Quick || D->List.Count > PreviousCount || !NT_SUCCESS(Status) || !D->LateListChecks)
                        SnsStage(D, MtkSnsStageD0, Status);
                }
                SnsQueueService(D);
            }
            if (!Quick && SnsCalibrationPending(D)) SnsDiagWrite(D);
        }
        SnsStartTimeSync(D);
    }
    WdfWaitLockRelease(D->Lock);
}

/* Prevent rearming first. A queued callback may already be waiting for
 * the same lock, so join it only after dropping the lock. */
static VOID SnsStopService(SNS_DEVICE *D)
{
    WdfWaitLockAcquire(D->Lock, NULL);
    D->InD0 = FALSE;
    D->ServiceReady = FALSE;
    WdfWaitLockRelease(D->Lock);
    WdfTimerStop(D->SyncTimer, TRUE);
    WdfWorkItemFlush(D->ServiceWork);
}

/* Stock leaves subscribed wake sensors enabled when it masks the normal
 * notification stream. Quiesce every other subscription before arming. */
static NTSTATUS SnsQuiesceStreams(SNS_DEVICE *D, BOOLEAN KeepWake)
{
    NTSTATUS Status = STATUS_SUCCESS;
    for (unsigned Kind = 0; Kind < D->SensorSlots; ++Kind) {
        SNS_SENSOR *S = &D->Sensors[Kind];
        if ((S->Enabled || (S->StopPending && MtkHubListHas(&D->List, S->HubType))) &&
            (!KeepWake || !S->WakeRequested)) {
            NTSTATUS Stop = SnsDisable(D, S);
            if (NT_SUCCESS(Status)) Status = Stop;
        }
    }
    return Status;
}

NTSTATUS SnsArmWake(WDFDEVICE Device)
{
    SNS_DEVICE *D = SnsDeviceContext(Device);
    NTSTATUS Status = STATUS_SUCCESS;
    uint32_t WakeMask = 0;
    WdfWaitLockAcquire(D->Lock, NULL);
    D->WakeArmed = FALSE;

    for (unsigned Kind = 0; Kind < D->SensorSlots; ++Kind) {
        SNS_SENSOR *S = &D->Sensors[Kind];
        if (!S->WakeRequested) continue;
        WakeMask |= SnsBit(S->Kind);
        if (!S->Enabled) Status = STATUS_DEVICE_NOT_READY;
    }
    if (WakeMask) {
        if (!D->WakeInterrupt || !SnsCanConfigure(D)) Status = STATUS_DEVICE_NOT_READY;
        if (NT_SUCCESS(Status)) Status = SnsQuiesceStreams(D, TRUE);
        if (NT_SUCCESS(Status)) {
            D->Masked = TRUE; /* even unanswered it may have been applied */
            Status = SnsControl(D, 0, MtkHubMaskNotify, NULL, 0);
        }
        if (NT_SUCCESS(Status)) D->WakeArmed = TRUE;
        else if (D->HubUp && D->InD0 && !D->RestartPending) (VOID)SnsResume(D);
    }
    const BOOLEAN Publish = !NT_SUCCESS(Status) || Status != D->Diag.WakeArmStatus ||
                            WakeMask != D->LastArmMask;
    D->Diag.WakeArmStatus = Status;
    D->Diag.ArmedWakeMask = D->WakeArmed ? WakeMask : 0;
    D->LastArmMask = WakeMask;
    if (Publish) SnsDiagWrite(D);
    WdfWaitLockRelease(D->Lock);
    return Status;
}

VOID SnsDisarmWake(WDFDEVICE Device)
{
    SNS_DEVICE *D = SnsDeviceContext(Device);
    WdfWaitLockAcquire(D->Lock, NULL);
    if (D->WakeArmed) {
        D->WakeArmed = FALSE;
        D->Diag.ArmedWakeMask = 0;
        if (D->HubUp && D->InD0 && !D->RestartPending) (VOID)SnsResume(D);
    }
    WdfWaitLockRelease(D->Lock);
}

VOID SnsWakeTriggered(WDFDEVICE Device)
{
    SNS_DEVICE *D = SnsDeviceContext(Device);
    WdfWaitLockAcquire(D->Lock, NULL);
    ++D->Diag.WakeSignals;
    WdfWaitLockRelease(D->Lock);
}

NTSTATUS SnsReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    T70_TRACE_ENTRY();
    SNS_DEVICE *D = SnsDeviceContext(Device);
    unsigned References = 0;
    UNREFERENCED_PARAMETER(Translated);
    SnsStopService(D);
    WdfWaitLockAcquire(D->Lock, NULL);
    if (D->HubUp) (VOID)SnsQuiesceStreams(D, FALSE);
    for (unsigned Kind = 0; Kind < D->SensorSlots; ++Kind) {
        SNS_SENSOR *S = &D->Sensors[Kind];
        if (S->IdleReference) {
            S->IdleReference = FALSE;
            ++References;
        }
    }
    D->WakeInterrupt = D->WakeArmed = FALSE;
    D->Diag.ArmedWakeMask = 0;
    /* WDF deletes the PrepareHardware interrupt after ReleaseHardware. */
    D->Interrupt = NULL;
    D->HubUp = FALSE;
    D->StartupPending = FALSE;
    D->Running = FALSE;
    SnsCloseAwakeTarget(D);
    SnsStage(D, MtkSnsStageReleased, STATUS_SUCCESS);
    WdfWaitLockRelease(D->Lock);
    for (unsigned Index = 0; Index < References; ++Index)
        WdfDeviceResumeIdle(Device);
    SnsUnmap(D);
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

NTSTATUS SnsD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous)
{
    T70_TRACE_POWER(Previous);
    SNS_DEVICE *D = SnsDeviceContext(Device);
    UNREFERENCED_PARAMETER(Previous);
    WdfWaitLockAcquire(D->Lock, NULL);
    D->Diag.D0Entries++;
    D->ReadyRetries = SNS_READY_RETRIES;
    D->InD0 = TRUE;
    D->WakeArmed = FALSE;
    D->Diag.ArmedWakeMask = 0;
    /* Resource rebalancing releases old references but can retain open
     * SensorsCx objects. Restore their ordinary streaming references. */
    if (D->IdleConfigured) {
        for (unsigned Kind = 0; Kind < D->SensorSlots; ++Kind) {
            SNS_SENSOR *S = &D->Sensors[Kind];
            if (S->Started && !S->WakeRequested && !S->IdleReference)
                S->IdleReference = NT_SUCCESS(WdfDeviceStopIdle(Device, FALSE));
        }
    }
    /* Hibernation and fast startup end in a firmware boot with a new SCP,
     * which waits for READY and has no shared memory (ready.c:77-85).
     * WdfDeviceGetSystemPowerAction returns PowerActionNone on S4 resume in
     * D0Entry, so combine it with HibernateExit latched during D0Exit. */
    {
        BOOLEAN FromHibernate = D->HibernateExit ||
            WdfDeviceGetSystemPowerAction(Device) == PowerActionHibernate;
        D->HibernateExit = FALSE;
        if (FromHibernate) {
            D->Running = FALSE;
            /* A new firmware boot starts at READY sequence zero. */
            D->Link.Sequence = 0;
            /* SnsD0Ready continues a start that was still pending. */
            if (!NT_SUCCESS(SnsInitialReady(D, SNS_PNP_READY_MS))) D->HubUp = FALSE;
            D->Running = D->RestartPending = D->HubUp;
            D->StartupPending = !D->HubUp;
        }
    }
    if (D->HubUp) {
        /* A control ACK clears the shared SPM latch. Capture a pending wake
         * notification before the first UNMASK_NOTIFY transaction. */
        (VOID)SnsPoll(D);
        if (D->RestartPending) (VOID)SnsRestartHub(D);
        else SnsPowerStage(D, MtkSnsStageD0, SnsResume(D));
        SnsStartTimeSync(D);
    }
    D->IdleWithWake = FALSE;
    WdfWaitLockRelease(D->Lock);
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

NTSTATUS SnsD0Ready(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous)
{
    T70_TRACE_POWER(Previous);
    SNS_DEVICE *D = SnsDeviceContext(Device);
    UNREFERENCED_PARAMETER(Previous);
    WdfWaitLockAcquire(D->Lock, NULL);
    D->ServiceReady = D->InD0 && (D->HubUp || D->StartupPending);
    if (D->ServiceReady) {
        (VOID)SnsPoll(D);
        SnsQueueService(D);
        if (D->StartupPending) SnsStartTimeSync(D);
    }
    WdfWaitLockRelease(D->Lock);
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

NTSTATUS SnsD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target)
{
    T70_TRACE_POWER(Target);
    SNS_DEVICE *D = SnsDeviceContext(Device);
    NTSTATUS Status = STATUS_SUCCESS;
    SnsStopService(D);
    WdfWaitLockAcquire(D->Lock, NULL);
    D->Diag.D0Exits++;
    D->ClockRestored = FALSE;
    D->HibernateExit = (WdfDeviceGetSystemPowerAction(Device) == PowerActionHibernate);
    if (D->HubUp) {
        if (Target != WdfPowerDeviceD3 || !D->WakeArmed) {
            Status = SnsQuiesceStreams(D, FALSE);
            NTSTATUS Mask = SnsControl(D, 0, MtkHubMaskNotify, NULL, 0);
            if (NT_SUCCESS(Status)) Status = Mask;
            D->Masked = TRUE;
            D->WakeArmed = FALSE;
            D->Diag.ArmedWakeMask = 0;
        }
    }
    SnsCloseAwakeTarget(D);
    D->IdleWithWake = Target == WdfPowerDeviceD3 && D->WakeArmed && !D->HibernateExit &&
                      NT_SUCCESS(D->Diag.StageStatus);
    SnsPowerStage(D, MtkSnsStageDx, Status);
    WdfWaitLockRelease(D->Lock);
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

/* The threshold and field-property layouts contain inline scalars only.
 * Ask SensorsUtils for each shape once, before registering any callbacks. */
static VOID SnsInitScalarSizes(SNS_DEVICE *D)
{
    SNS_THRESHOLD_LIST L;
    SENSOR_COLLECTION_LIST_INIT(&L.List, sizeof(L));
    L.List.Count = 0;
    D->ScalarBytes[0] = CollectionsListGetMarshalledSize(&L.List);
    for (unsigned I = 0; I < SNS_MAX_THRESHOLDS; ++I) {
        SnsSetKey(&L.List.List[I], SnsKinds[MtkWinAccelerometer].Thresholds[I]);
        SnsSetFloat(&L.List.List[I], 0.0f);
        L.List.Count++;
        D->ScalarBytes[I + 1] = CollectionsListGetMarshalledSize(&L.List);
    }
    L.List.Count = 1;
    SnsSetKey(&L.List.List[0], &PKEY_SensorData_PedometerStepCount);
    SnsSetUlong(&L.List.List[0], 0);
    D->StepThresholdBytes = CollectionsListGetMarshalledSize(&L.List);
}

NTSTATUS SnsDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    T70_TRACE_ENTRY();
    WDF_PNPPOWER_EVENT_CALLBACKS Callbacks;
    WDF_POWER_POLICY_EVENT_CALLBACKS Policy;
    WDF_OBJECT_ATTRIBUTES Attributes;
    SENSOR_CONTROLLER_CONFIG Config;
    WDFDEVICE Device;
    SNS_DEVICE *D;
    NTSTATUS Status;
    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Callbacks);
    Callbacks.EvtDevicePrepareHardware = SnsPrepareHardware;
    Callbacks.EvtDeviceReleaseHardware = SnsReleaseHardware;
    Callbacks.EvtDeviceD0Entry = SnsD0Entry;
    Callbacks.EvtDeviceD0EntryPostInterruptsEnabled = SnsD0Ready;
    Callbacks.EvtDeviceD0Exit = SnsD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &Callbacks);
    WDF_POWER_POLICY_EVENT_CALLBACKS_INIT(&Policy);
    Policy.EvtDeviceArmWakeFromS0 = SnsArmWake;
    Policy.EvtDeviceDisarmWakeFromS0 = SnsDisarmWake;
    Policy.EvtDeviceWakeFromS0Triggered = SnsWakeTriggered;
    WdfDeviceInitSetPowerPolicyEventCallbacks(Init, &Policy);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, SNS_DEVICE);
    Status = SensorsCxDeviceInitConfig(Init, &Attributes, 0);
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);
    Status = WdfDeviceCreate(&Init, &Attributes, &Device);
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);
    D = SnsDeviceContext(Device);
    SnsZero(D, sizeof(*D));
    D->Device = Device;
    SnsInitScalarSizes(D);
    D->SensorSlots = MtkWinSensorCount;
    for (unsigned Kind = 0; Kind < MtkWinSensorCount; ++Kind) {
        SNS_SENSOR *S = &D->Sensors[Kind];
        S->Kind = (MTK_WIN_SENSOR)Kind;
        S->HubType = SnsKinds[Kind].HubType;
        D->ByType[S->HubType] = S;
    }
    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ParentObject = Device;
    Status = WdfWaitLockCreate(&Attributes, &D->Lock);
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);

    WDF_TIMER_CONFIG Timer;
    WDF_TIMER_CONFIG_INIT(&Timer, SnsSyncTimer);
    Timer.AutomaticSerialization = FALSE;
    Attributes.ExecutionLevel = WdfExecutionLevelPassive;
    Status = WdfTimerCreate(&Timer, &Attributes, &D->SyncTimer);
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);

    WDF_WORKITEM_CONFIG Work;
    WDF_WORKITEM_CONFIG_INIT(&Work, SnsServiceWork);
    Work.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ParentObject = Device;
    Status = WdfWorkItemCreate(&Work, &Attributes, &D->ServiceWork);
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);
    WDF_WORKITEM_CONFIG_INIT(&Work, SnsStoreWork);
    Work.AutomaticSerialization = FALSE;
    Status = WdfWorkItemCreate(&Work, &Attributes, &D->StoreWork);
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);

    SENSOR_CONTROLLER_CONFIG_INIT(&Config);
    Config.DriverIsPowerPolicyOwner = WdfTrue;
    Config.EvtSensorStart = SnsStart;
    Config.EvtSensorStop = SnsStop;
    Config.EvtSensorEnableWake = SnsEnableWake;
    Config.EvtSensorDisableWake = SnsDisableWake;
    Config.EvtSensorGetSupportedDataFields = SnsGetFields;
    Config.EvtSensorGetDataFieldProperties = SnsGetFieldProperties;
    Config.EvtSensorGetDataInterval = SnsGetInterval;
    Config.EvtSensorSetDataInterval = SnsSetInterval;
    Config.EvtSensorSetBatchLatency = SnsSetBatchLatency;
    Config.EvtSensorGetDataThresholds = SnsGetThresholds;
    Config.EvtSensorSetDataThresholds = SnsSetThresholds;
    Config.EvtSensorGetProperties = SnsGetProperties;
    Config.EvtSensorDeviceIoControl = SnsIoControl;
    return (NTSTATUS)T70_TRACE_RESULT(SensorsCxDeviceInitialize(Device, &Config));
}

NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING Path)
{
    T70_TRACE_ENTRY();
    WDF_DRIVER_CONFIG Config;
    WDF_DRIVER_CONFIG_INIT(&Config, SnsDeviceAdd);
    return (NTSTATUS)T70_TRACE_RESULT(WdfDriverCreate(Driver, Path, WDF_NO_OBJECT_ATTRIBUTES, &Config, WDF_NO_HANDLE));
}

void __cdecl __security_init_cookie(void);
BOOL WINAPI SnsDllMain(HINSTANCE Instance, DWORD Reason, LPVOID Reserved)
{
    UNREFERENCED_PARAMETER(Instance); UNREFERENCED_PARAMETER(Reserved);
    if (Reason == DLL_PROCESS_ATTACH) __security_init_cookie();
    return TRUE;
}

#undef T70_TRACE_FAILURES_ONLY
#undef T70_TRACE_DRIVER
