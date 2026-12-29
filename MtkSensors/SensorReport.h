/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_SENSOR_REPORT_H
#define MTK_SENSOR_REPORT_H

#include <stdint.h>

/*
 * Windows-side conversion and report filtering, independent of WDF.
 *
 * Input values are in the Android device frame, which the SCP firmware
 * produces after applying each chip's mounting direction: +X right, +Y up
 * and +Z out of the screen with the tablet held in its natural landscape
 * orientation. Units are SI (m/s^2, rad/s, uT, lux, cm, steps).
 *
 * Windows expects the frame of the native panel orientation. The panel is
 * portrait native and stock declares ro.surface_flinger.
 * primary_display_orientation=ORIENTATION_270: landscape content is turned
 * 270 degrees clockwise onto the panel, so the panel's first scan line lies
 * along the natural right edge. Hence
 *     Xw = -Ya,  Yw = Xa,  Zw = Za
 * (a proper rotation of +90 degrees about Z). Windows reports acceleration
 * as the gravity vector (screen up reads Z = -1 g) while Android reports the
 * specific force (screen up reads Z = +9.81), so acceleration is negated.
 */

#define MTK_STANDARD_GRAVITY 9.80665f
#define MTK_DEGREES_PER_RADIAN 57.29577951308232f

typedef enum {
    MtkWinAccelerometer = 0,
    MtkWinGyrometer,
    MtkWinMagnetometer,
    MtkWinAmbientLight,
    MtkWinProximity,
    MtkWinPedometer,
    MtkWinOrientation,             /* rotation vector, magnetic north */
    MtkWinRelativeOrientation,     /* game rotation vector */
    MtkWinGeomagneticOrientation,  /* geomagnetic rotation vector */
    MtkWinGravityVector,
    MtkWinLinearAccelerometer,
    MtkWinSimpleOrientation,
    MtkWinEuler,
    MtkWinRawMag,
    MtkWinRawGyro,
    MtkWinSignificantMotion,
    MtkWinStepDetector,
    MtkWinTilt,
    MtkWinWakeGesture,
    MtkWinRawAccel,
    MtkWinGlance,
    MtkWinPickup,
    MtkWinStationary,
    MtkWinMotion,
    MtkWinRgbw,
    MtkWinGyroTemperature,
    MtkWinSar,
    MtkWinBarometer,
    MtkWinHinge,
    MtkWinSensorCount, /* Stable stock catalog size and diagnostic mask order. */
    MtkWinHubCustom    /* Shared format for additional, identified-by-wire reports. */
} MTK_WIN_SENSOR;

/* MAGNETOMETER_ACCURACY values from sensorsdef.h. */
#define MTK_WIN_MAG_UNRELIABLE 1U
#define MTK_WIN_MAG_APPROXIMATE 2U
#define MTK_WIN_MAG_HIGH 3U

/*
 * Values are four floats: vectors use [0..2]; light, proximity (0/1),
 * step count and simple orientation use [0]; quaternions are X, Y, Z, W.
 */
#define MTK_REPORT_VALUES 4

typedef struct {
    float Threshold[3];       /* axes; ALS: [0] fraction, [1] absolute lux;
                                 pedometer: [0] steps; orientations: [0] degrees */
    float Last[MTK_REPORT_VALUES];
    uint64_t LastTimeNs;      /* SCP time of the last report */
    uint32_t LastCount;       /* pedometer step count, proximity state */
    uint32_t IntervalMs;
    uint8_t HaveLast;
} MTK_REPORT_STATE;

typedef struct {
    uint32_t MinimumIntervalMs;
    uint32_t DefaultIntervalMs;
    uint32_t MaximumHubIntervalMs; /* slowest rate requested from the hub */
    float DefaultThreshold[3];
} MTK_WIN_SENSOR_LIMITS;

/* Number of thresholds a sensor exposes (one per data-field key). */
unsigned MtkWinThresholdCount(MTK_WIN_SENSOR Sensor);

const MTK_WIN_SENSOR_LIMITS *MtkWinSensorLimits(MTK_WIN_SENSOR Sensor);

/* Frame and unit conversion; Out is in Windows units (g, deg/s, uT). */
int MtkWinConvertVector(MTK_WIN_SENSOR Sensor, const float AndroidSi[3], float Out[3]);

/*
 * Android rotation vectors map the device frame to east-north-up; so do the
 * Windows orientation quaternions. With Rw = Ra * M^T (M the frame change
 * above), qw = qa * (cos 45, 0, 0, -sin 45). Input X, Y, Z and, when
 * HaveW is 0, W = sqrt(1 - |xyz|^2) as the stock HAL derives it. Output is
 * X, Y, Z, W, normalized with W >= 0.
 */
int MtkWinConvertQuaternion(const float AndroidXyzw[4], int HaveW, float Out[4]);

/* Android SENSOR_STATUS_* (0..3) to MAGNETOMETER_ACCURACY. Never Unknown. */
uint32_t MtkWinMagnetometerAccuracy(int AndroidStatus);

/* Defaults for a newly created sensor. */
void MtkReportInit(MTK_REPORT_STATE *State, MTK_WIN_SENSOR Sensor);

/* Keep interval and thresholds; the next sample is always reported. */
void MtkReportRestart(MTK_REPORT_STATE *State);

/* Clamp a requested report interval to what the sensor supports. */
uint32_t MtkReportClampInterval(MTK_WIN_SENSOR Sensor, uint32_t RequestedMs);

/* Hub sampling period for a report interval (ns). */
uint64_t MtkReportHubPeriodNs(MTK_WIN_SENSOR Sensor, uint32_t IntervalMs);
/* Requested Windows latency in ms, bounded by the samples the hub can retain. */
uint64_t MtkReportBatchLatencyNs(MTK_WIN_SENSOR Sensor, uint32_t IntervalMs,
                                 uint32_t LatencyMs, uint32_t FifoSamples);

/* Validate and store thresholds; returns 0 if any is negative or not finite. */
int MtkReportSetThresholds(MTK_REPORT_STATE *State, MTK_WIN_SENSOR Sensor,
                           const float Threshold[3]);

/* Continuous data can reject an early sample before converting it.
 * MtkReportChanged handles just the value/threshold part of the decision. */
int MtkReportIntervalDue(const MTK_REPORT_STATE *State, uint64_t TimeNs);
int MtkReportChanged(const MTK_REPORT_STATE *State, MTK_WIN_SENSOR Sensor,
                     const float Values[MTK_REPORT_VALUES]);

/*
 * Decide whether a converted sample must be reported. The first sample after
 * a reset always is. After that the report interval must have elapsed
 * (allowing one eighth of jitter) and the change sensitivity must be met:
 *  - vectors: any axis changed by at least its threshold; all zero streams;
 *  - light: both the relative and the absolute change are met; both zero
 *    streams;
 *  - proximity and simple orientation: report state changes immediately;
 *  - pedometer: the step count grew by at least the threshold;
 *  - orientations: the rotation since the last report reached the angle.
 */
int MtkReportDue(const MTK_REPORT_STATE *State, MTK_WIN_SENSOR Sensor,
                 const float Values[MTK_REPORT_VALUES], uint64_t TimeNs);

void MtkReportCommit(MTK_REPORT_STATE *State, MTK_WIN_SENSOR Sensor,
                     const float Values[MTK_REPORT_VALUES], uint64_t TimeNs);

/* Rotation between two unit quaternions, degrees (2 acos |q1.q2|). */
float MtkQuaternionAngle(const float A[4], const float B[4]);

#endif
