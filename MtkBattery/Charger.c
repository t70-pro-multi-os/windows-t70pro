/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * SC89890H owner on BAT0. BAT0 _CRS lists, in this order, the charger at
 * I2C6 0x6A (shared with ACAD's operation region), GPIO48 (charge enable,
 * active low) and GPIO86 (boost enable), and BAT0.CPIN samples both pins.
 * Without those resources the driver is a gauge only and never writes the
 * charger. Every charger access runs at PASSIVE_LEVEL under Charger->Lock;
 * every bus request is bounded (50 ms).
 */
#include <ntifs.h>
#include <wdf.h>
#include <initguid.h>
#include <acpiioct.h>
#include <poclass.h>
#include <wdmguid.h>
#include <spb.h>
#include <gpio.h>
#include "Charger.h"
#include "../MtkGpio/OutputReadyInterface.h"

#define CHG_IO_TIMEOUT_MS 50
#define CHG_MIN_BUDGET_MS 100U
#define CHG_FAST_TICKS 15L
#define CHG_PIN_SAMPLE_MASK 0xFF000000UL
#define CHG_PIN_SAMPLE 0x01000000UL
#define CHG_REG0C_BOOST_FAULT 0x40U

static ULONGLONG ChgNowMs(void) { return KeQueryInterruptTime() / 10000ULL; }

static VOID
ChgClose (WDFIOTARGET *Slot)
{
  WDFIOTARGET Target = *Slot;
  *Slot = NULL;
  if (Target != NULL) {
    WdfIoTargetClose(Target);
    WdfObjectDelete(Target);
  }
}

/* A first GPIO output open may itself write before ConnectIoPins. Only the
 * GPIO provider that advertises the enabled output-ready interface supports
 * that ordering. Require the same passive system-thread context as MtkUsb. */
static BOOLEAN
ChgOutputReady (VOID)
{
  PZZWSTR Paths = NULL;
  BOOLEAN Ready = FALSE;
  NTSTATUS Status;

  if (KeGetCurrentIrql() != PASSIVE_LEVEL || !PsIsSystemThread(PsGetCurrentThread())) {
    return FALSE;
  }
  Status = IoGetDeviceInterfaces(&GUID_DEVINTERFACE_MTK_GPIO_OUTPUT_READY, NULL, 0, &Paths);
  if (Status != STATUS_SUCCESS || Paths == NULL) {
    if (Paths != NULL) {
      ExFreePool(Paths);
    }
    return FALSE;
  }
  if (*Paths != UNICODE_NULL) {
    UNICODE_STRING First;
    ULONG End;
    RtlInitUnicodeString(&First, Paths);
    End = First.Length / sizeof(WCHAR);
    Ready = (BOOLEAN)(Paths[End] == UNICODE_NULL && Paths[End + 1] == UNICODE_NULL);
  }
  ExFreePool(Paths);
  return Ready;
}

static NTSTATUS
ChgOpen (
  MTK_BATTERY_CHARGER *C,
  ULONGLONG Connection,
  BOOLEAN Pin,
  WDFIOTARGET *Out
  )
{
  static const WCHAR Prefix[] = L"\\Device\\RESOURCE_HUB\\";
  static const WCHAR Hex[] = L"0123456789abcdef";
  WCHAR NameBuffer[RTL_NUMBER_OF(Prefix) + 16];
  UNICODE_STRING Name;
  WDF_IO_TARGET_OPEN_PARAMS Open;
  WDFIOTARGET Target;
  NTSTATUS Status;
  ULONG Position = (ULONG)(RTL_NUMBER_OF(Prefix) - 1);
  ULONG Digit;

  /* The Resource Hub name is the 16-digit hexadecimal connection ID. */
  RtlCopyMemory(NameBuffer, Prefix, Position * sizeof(WCHAR));
  for (Digit = 0; Digit < 16; Digit++) {
    NameBuffer[Position + Digit] = Hex[(Connection >> ((15 - Digit) * 4)) & 0xF];
  }
  NameBuffer[Position + 16] = UNICODE_NULL;
  RtlInitUnicodeString(&Name, NameBuffer);
  Status = WdfIoTargetCreate(C->Device, WDF_NO_OBJECT_ATTRIBUTES, &Target);
  if (!NT_SUCCESS(Status)) {
    return Status;
  }
  /* The charger is shared with ACAD; a pin is an exclusive output. */
  WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&Open, &Name,
      Pin ? GENERIC_WRITE : GENERIC_READ | GENERIC_WRITE);
  Open.ShareAccess = Pin ? 0 : FILE_SHARE_READ | FILE_SHARE_WRITE;
  Open.CreateDisposition = FILE_OPEN;
  Open.FileAttributes = FILE_ATTRIBUTE_NORMAL;
  Status = WdfIoTargetOpen(Target, &Open);
  if (NT_SUCCESS(Status)) {
    *Out = Target;
  } else {
    WdfObjectDelete(Target);
  }
  return Status;
}

static NTSTATUS
ChgIoctl (
  WDFIOTARGET Target,
  ULONG Code,
  PWDF_MEMORY_DESCRIPTOR Input,
  PWDF_MEMORY_DESCRIPTOR Output,
  PULONG_PTR Bytes
  )
{
  WDF_REQUEST_SEND_OPTIONS Options;
  WDF_REQUEST_SEND_OPTIONS_INIT(&Options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
  WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options, WDF_REL_TIMEOUT_IN_MS(CHG_IO_TIMEOUT_MS));
  return WdfIoTargetSendIoctlSynchronously(Target, NULL, Code, Input, Output, &Options, Bytes);
}

static WDFIOTARGET
ChgBus (MTK_BATTERY_CHARGER *C)
{
  if (KeGetCurrentIrql() != PASSIVE_LEVEL || !C->Resources) {
    return NULL;
  }
  if (C->I2c == NULL) {
    C->LastBusStatus = ChgOpen(C, C->I2cConnection, FALSE, &C->I2c);
  }
  return C->I2c;
}

static int
ChgRead (void *Context, uint8_t Register, uint8_t *Value)
{
  MTK_BATTERY_CHARGER *C = Context;
  SPB_TRANSFER_LIST_AND_ENTRIES(2) Sequence;
  WDF_MEMORY_DESCRIPTOR Input;
  WDFIOTARGET Target = ChgBus(C);
  ULONG_PTR Bytes = 0;
  NTSTATUS Status;

  if (Target == NULL || Value == NULL) {
    return 1;
  }
  SPB_TRANSFER_LIST_INIT(&Sequence.List, 2);
  Sequence.List.Transfers[0] =
    SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionToDevice, 0, &Register, 1);
  Sequence.List.Transfers[1] =
    SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionFromDevice, 0, Value, 1);
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Input, &Sequence, sizeof(Sequence));
  Status = ChgIoctl(Target, IOCTL_SPB_EXECUTE_SEQUENCE, &Input, NULL, &Bytes);
  if (NT_SUCCESS(Status) && Bytes != 2) {
    Status = STATUS_DEVICE_DATA_ERROR;
  }
  if (!NT_SUCCESS(Status)) {
    /* A fresh open recovers from an I2C controller restart. */
    C->LastBusStatus = Status;
    ChgClose(&C->I2c);
    return 1;
  }
  return 0;
}

static int
ChgWrite (void *Context, uint8_t Register, uint8_t Value)
{
  MTK_BATTERY_CHARGER *C = Context;
  SPB_TRANSFER_LIST Sequence;
  UCHAR Pair[2];
  WDF_MEMORY_DESCRIPTOR Input;
  WDFIOTARGET Target = ChgBus(C);
  ULONG_PTR Bytes = 0;
  NTSTATUS Status;

  if (Target == NULL) {
    return 1;
  }
  Pair[0] = Register;
  Pair[1] = Value;
  SPB_TRANSFER_LIST_INIT(&Sequence, 1);
  Sequence.Transfers[0] =
    SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionToDevice, 0, Pair, sizeof(Pair));
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Input, &Sequence, sizeof(Sequence));
  Status = ChgIoctl(Target, IOCTL_SPB_EXECUTE_SEQUENCE, &Input, NULL, &Bytes);
  if (NT_SUCCESS(Status) && Bytes != sizeof(Pair)) {
    Status = STATUS_DEVICE_DATA_ERROR;
  }
  if (!NT_SUCCESS(Status)) {
    C->LastBusStatus = Status;
    ChgClose(&C->I2c);
    return 1;
  }
  return 0;
}

static NTSTATUS
ChgEvalInteger (
  MTK_BATTERY_CHARGER *C,
  const char Name[4],
  PULONG Value
  )
{
  ACPI_EVAL_INPUT_BUFFER In = {0};
  UCHAR Storage[sizeof(ACPI_EVAL_OUTPUT_BUFFER) + sizeof(ULONGLONG)] = {0};
  PACPI_EVAL_OUTPUT_BUFFER Out = (PACPI_EVAL_OUTPUT_BUFFER)Storage;
  WDF_MEMORY_DESCRIPTOR Input, Output;
  WDF_REQUEST_SEND_OPTIONS Options;
  ULONG_PTR Returned = 0;
  ULONGLONG Result = 0;
  NTSTATUS Status;
  USHORT Bytes;

  In.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
  RtlCopyMemory(In.MethodName, Name, 4);
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Input, &In, sizeof(In));
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Output, Storage, sizeof(Storage));
  WDF_REQUEST_SEND_OPTIONS_INIT(&Options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
  WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options, WDF_REL_TIMEOUT_IN_MS(500));
  Status = WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(C->Device), NULL,
      IOCTL_ACPI_EVAL_METHOD, &Input, &Output, &Options, &Returned);
  if (!NT_SUCCESS(Status)) {
    return Status;
  }
  if (Returned < sizeof(*Out) || Returned > sizeof(Storage) ||
      Out->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE || Out->Count != 1 ||
      Out->Length < sizeof(*Out) || Out->Length > Returned ||
      Out->Argument[0].Type != ACPI_METHOD_ARGUMENT_INTEGER) {
    return STATUS_DEVICE_DATA_ERROR;
  }
  Bytes = Out->Argument[0].DataLength;
  if ((Bytes != sizeof(ULONG) && Bytes != sizeof(ULONGLONG)) ||
      Out->Length < FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument[0].Data) + Bytes) {
    return STATUS_DEVICE_DATA_ERROR;
  }
  RtlCopyMemory(&Result, Storage + FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument[0].Data), Bytes);
  if (Result > MAXULONG) {
    return STATUS_DEVICE_DATA_ERROR;
  }
  *Value = (ULONG)Result;
  return STATUS_SUCCESS;
}

/* BAT0.CPIN: GPIO48 in byte 0, GPIO86 in byte 1 (mode 7:4, latch 2,
 * direction 1, level 0), bit 24 set for two equal samples. */
static int
ChgReadPins (MTK_BATTERY_CHARGER *C, ULONG *Sample)
{
  ULONG Value = 0;
  if (!NT_SUCCESS(ChgEvalInteger(C, "CPIN", &Value)) ||
      (Value & CHG_PIN_SAMPLE_MASK) != CHG_PIN_SAMPLE) {
    return 1;
  }
  C->PinSample = Value;
  *Sample = Value;
  return 0;
}

static VOID
ChgPinState (ULONG Pins, UCHAR Pin, MTK_SC8989X_OTG_GPIO_STATE *Gpio)
{
  UCHAR Byte = (UCHAR)(Pins >> (Pin == MTK_SC8989X_OTG_GPIO_ENABLE_PIN ? 0 : 8));
  Gpio->Mode = (uint32_t)(Byte >> 4);
  Gpio->Direction = (uint8_t)((Byte >> 1) & 1U);
  Gpio->PhysicalValue = (uint8_t)(Byte & 1U);
}

/* Change only the output latch of a pin that is a GPIO output. */
static int
ChgWritePin (MTK_BATTERY_CHARGER *C, UCHAR Pin, UCHAR Value)
{
  MTK_SC8989X_OTG_GPIO_STATE Gpio;
  WDF_MEMORY_DESCRIPTOR Input, Output;
  ULONG Index = Pin == MTK_SC8989X_OTG_GPIO_ENABLE_PIN ? 0 : 1;
  UCHAR Data = Value ? 1 : 0;
  ULONG Pins;
  NTSTATUS Status;

  if (KeGetCurrentIrql() != PASSIVE_LEVEL || !C->Resources || ChgReadPins(C, &Pins)) {
    return 1;
  }
  ChgPinState(Pins, Pin, &Gpio);
  if (Gpio.Mode != MTK_SC8989X_OTG_GPIO_MODE_GPIO ||
      Gpio.Direction != MTK_SC8989X_OTG_GPIO_DIRECTION_OUTPUT) {
    return 1;
  }
  /* Kept connected until release: connecting an output is done once. */
  if (C->Pin[Index] == NULL) {
    /* Connecting an output can perform the first write. Fail closed if this
     * provider does not advertise the required ordering. */
    if (!ChgOutputReady()) {
      C->LastBusStatus = STATUS_DEVICE_NOT_READY;
      return 1;
    }
    Status = ChgOpen(C, C->PinConnection[Index], TRUE, &C->Pin[Index]);
    if (!NT_SUCCESS(Status)) {
      C->LastBusStatus = Status;
      return 1;
    }
  } else if (Value && !ChgOutputReady()) {
    /* Like MtkUsb, a retained target may still be driven low for cleanup,
     * but it must not drive an output high after provider admission is lost. */
    C->LastBusStatus = STATUS_DEVICE_NOT_READY;
    return 1;
  }
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Input, &Data, sizeof(Data));
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Output, &Data, sizeof(Data));
  Status = ChgIoctl(C->Pin[Index], IOCTL_GPIO_WRITE_PINS, &Input, &Output, NULL);
  if (!NT_SUCCESS(Status)) {
    C->LastBusStatus = Status;
    return 1;
  }
  return 0;
}

static int
ChgWriteEnablePin (void *Context, uint8_t Value)
{
  return ChgWritePin(Context, MTK_SC8989X_OTG_GPIO_ENABLE_PIN, Value);
}

static int
ChgDelay (void *Context, uint32_t Milliseconds)
{
  LARGE_INTEGER Interval;
  UNREFERENCED_PARAMETER(Context);
  Interval.QuadPart = -(LONGLONG)Milliseconds * 10000LL;
  return NT_SUCCESS(KeDelayExecutionThread(KernelMode, FALSE, &Interval)) ? 0 : 1;
}

static uint64_t
ChgNow (void *Context)
{
  UNREFERENCED_PARAMETER(Context);
  return ChgNowMs();
}

/* Shared boost core callbacks. */
static MTK_SC8989X_OTG_STATUS
ChgOtgEvidence (void *Context, MTK_SC8989X_OTG_EVIDENCE *Out)
{
  MTK_BATTERY_CHARGER *C = Context;
  MTK_CHARGER_TCPC_EVIDENCE Tcpc;
  ULONG Pins;

  if (C == NULL || Out == NULL) {
    return MtkSc8989xOtgInvalid;
  }
  RtlZeroMemory(Out, sizeof(*Out));
  if (ChgRead(C, MTK_SC8989X_OTG_REG_PART_ID, &Out->ScPartIdRegister) ||
      ChgRead(C, MTK_SC8989X_OTG_REG_CHARGE_CONTROL, &Out->ScReg00) ||
      ChgRead(C, MTK_SC8989X_OTG_REG_BOOST_CONTROL, &Out->ScReg03) ||
      ChgRead(C, MTK_SC8989X_OTG_REG_BOOST_LIMIT, &Out->ScReg0A)) {
    return MtkSc8989xOtgIoError;
  }
  /* Starting a boost needs the port; adopting and stopping one do not. */
  if (!C->Cleaning) {
    if (!C->ClientBound) {
      return MtkSc8989xOtgNotReady;
    }
    RtlZeroMemory(&Tcpc, sizeof(Tcpc));
    if (C->Client.ReadTcpc(C->Client.Context, &Tcpc) != 0) {
      return MtkSc8989xOtgIoError;
    }
    Out->Husb311VendorId = Tcpc.VendorId;
    Out->Husb311DeviceId = Tcpc.DeviceId;
    Out->Husb311PowerStatus = Tcpc.PowerStatus;
    Out->Husb311VendorStatusReg97 = Tcpc.VendorStatus97;
    Out->Husb311CcStatus = Tcpc.CcStatus;
    Out->Husb311RoleControl = Tcpc.RoleControl;
    Out->Husb311TcpcControl = Tcpc.TcpcControl;
    Out->Husb311PowerControl = Tcpc.PowerControl;
  }
  if (ChgReadPins(C, &Pins)) {
    return MtkSc8989xOtgIoError;
  }
  ChgPinState(Pins, MTK_SC8989X_OTG_GPIO_ENABLE_PIN, &Out->Gpio48);
  ChgPinState(Pins, MTK_SC8989X_OTG_GPIO_OTG_PIN, &Out->Gpio86);
  return MtkSc8989xOtgSuccess;
}

static MTK_SC8989X_OTG_STATUS
ChgOtgUpdate (void *Context, uint8_t Register, uint8_t Mask, uint8_t Value)
{
  MTK_BATTERY_CHARGER *C = Context;
  uint8_t Old;
  uint8_t Boost;
  BOOLEAN Profile = (BOOLEAN)(Register == MTK_SC8989X_OTG_REG_BOOST_LIMIT &&
                              Mask == MTK_SC8989X_OTG_BOOST_PROFILE_MASK);

  if (C == NULL || Mask == 0 || (Value & (uint8_t)~Mask) != 0 ||
      (!(Register == MTK_SC8989X_OTG_REG_CHARGE_CONTROL && Mask == MTK_SC8989X_OTG_REG00_CLEAR_MASK) &&
       !(Register == MTK_SC8989X_OTG_REG_BOOST_CONTROL &&
         (Mask == MTK_SC8989X_OTG_REG03_CLEAR_MASK || Mask == MTK_SC8989X_OTG_REG03_BOOST_MASK)) &&
       !Profile)) {
    return MtkSc8989xOtgInvalid;
  }
  if (Profile) {
    if (ChgRead(C, MTK_SC8989X_OTG_REG_BOOST_CONTROL, &Boost)) {
      return MtkSc8989xOtgIoError;
    }
    if ((Boost & MTK_SC8989X_OTG_REG03_BOOST_MASK) != 0) {
      return MtkSc8989xOtgNotReady;
    }
  }
  if (ChgRead(C, Register, &Old)) {
    return MtkSc8989xOtgIoError;
  }
  if (Register == MTK_SC8989X_OTG_REG_BOOST_CONTROL &&
      Mask == MTK_SC8989X_OTG_REG03_BOOST_MASK && Value != 0) {
    /* The port re-checks itself right before VBUS goes on. */
    if (C->Cleaning || !C->ClientBound || !ChgOutputReady() ||
        C->Client.ConfirmVbusOn(C->Client.Context, C->Otg.InitialHusb311CcStatus,
                                C->Otg.InitialHusb311RoleControl) != 0) {
      return MtkSc8989xOtgNotReady;
    }
  }
  return ChgWrite(C, Register, (uint8_t)((Old & (uint8_t)~Mask) | Value)) ?
    MtkSc8989xOtgIoError : MtkSc8989xOtgSuccess;
}

static MTK_SC8989X_OTG_STATUS
ChgOtgWriteGpio (void *Context, uint8_t Pin, uint8_t Value)
{
  if (Context == NULL || (Pin != MTK_SC8989X_OTG_GPIO_ENABLE_PIN &&
      Pin != MTK_SC8989X_OTG_GPIO_OTG_PIN) || Value > 1) {
    return MtkSc8989xOtgInvalid;
  }
  return ChgWritePin(Context, Pin, Value) ? MtkSc8989xOtgNotReady : MtkSc8989xOtgSuccess;
}

static NTSTATUS
ChgOtgStatus (MTK_SC8989X_OTG_STATUS Status)
{
  switch (Status) {
  case MtkSc8989xOtgSuccess: return STATUS_SUCCESS;
  case MtkSc8989xOtgInvalid: return STATUS_INVALID_PARAMETER;
  case MtkSc8989xOtgNotReady: return STATUS_DEVICE_NOT_READY;
  case MtkSc8989xOtgBusy: return STATUS_DEVICE_BUSY;
  case MtkSc8989xOtgIoError: return STATUS_IO_DEVICE_ERROR;
  case MtkSc8989xOtgConflict: return STATUS_DEVICE_CONFIGURATION_ERROR;
  case MtkSc8989xOtgUnsupported: return STATUS_NOT_SUPPORTED;
  default: return STATUS_DEVICE_HARDWARE_ERROR;
  }
}

static VOID
ChgQueueWork (MTK_BATTERY_CHARGER *C)
{
  if (InterlockedCompareExchange(&C->WorkQueued, 1, 0) == 0) {
    WdfWorkItemEnqueue(C->Work);
  }
}

static NTSTATUS
ChgResultLocked (
  MTK_BATTERY_CHARGER *C,
  MTK_CHARGER_VBUS_RESULT *R,
  NTSTATUS Status,
  BOOLEAN Fresh,
  PBOOLEAN BoostEvidenceValid
  )
{
  ULONG Pins;
  BOOLEAN Failed = FALSE;
  BOOLEAN Reg03Valid = FALSE;
  BOOLEAN Reg0CValid = FALSE;

  if (BoostEvidenceValid != NULL) {
    *BoostEvidenceValid = FALSE;
  }
  RtlZeroMemory(R, sizeof(*R));
  R->Size = sizeof(*R);
  R->Status = Status;
  R->CoreStatus = (uint8_t)C->Otg.LastStatus;
  R->CoreState = (uint8_t)C->Otg.State;
  R->OwnedMask = C->Otg.OwnedMask;
  R->RestoredMask = C->Otg.RestoredMask;
  R->Sequence = C->VbusSequence;
  R->State = C->VbusState;
  R->Reason = C->VbusReason;
  if (Fresh) {
    if (!C->Resources) {
      R->Status = STATUS_NOT_SUPPORTED;
      return STATUS_NOT_SUPPORTED;
    }
    if (ChgRead(C, 0x14, &R->ScPartId)) {
      R->Status = STATUS_IO_DEVICE_ERROR;
      return STATUS_IO_DEVICE_ERROR;
    }
    if (!MtkChargerCorePartSupported(R->ScPartId)) {
      R->Status = STATUS_NOT_SUPPORTED;
      return STATUS_NOT_SUPPORTED;
    }
    if (ChgRead(C, 0x00, &R->ScReg00)) {
      Failed = TRUE;
    }
    Reg03Valid = (BOOLEAN)(ChgRead(C, 0x03, &R->ScReg03) == 0);
    if (!Reg03Valid) {
      Failed = TRUE;
    }
    if (ChgRead(C, 0x0A, &R->ScReg0A)) {
      Failed = TRUE;
    }
    if (ChgRead(C, 0x0B, &R->ScReg0B)) {
      Failed = TRUE;
    }
    Reg0CValid = (BOOLEAN)(ChgRead(C, 0x0C, &R->ScReg0C) == 0);
    if (!Reg0CValid) {
      Failed = TRUE;
    }
    if (!ChgReadPins(C, &Pins)) {
      R->Gpio48 = (uint8_t)Pins;
      R->Gpio86 = (uint8_t)(Pins >> 8);
    } else {
      Failed = TRUE;
    }
    if (BoostEvidenceValid != NULL) {
      /* A valid latched boost fault must be handled even if the read of
       * REG03 failed. Never infer a reset from a failed read of REG03. */
      *BoostEvidenceValid = (BOOLEAN)(Reg03Valid ||
          (Reg0CValid && (R->ScReg0C & CHG_REG0C_BOOST_FAULT)));
    }
    if (Failed) {
      R->Status = STATUS_IO_DEVICE_ERROR;
      return STATUS_IO_DEVICE_ERROR;
    }
  }
  return STATUS_SUCCESS;
}

static VOID
ChgSetVbusState (MTK_BATTERY_CHARGER *C, UCHAR State, UCHAR Reason, NTSTATUS Status)
{
  if (C->VbusState != State || C->VbusReason != Reason) {
    C->VbusSequence++;
  }
  C->VbusState = State;
  C->VbusReason = Reason;
  C->VbusStatus = Status;
  /* The boost core moved GPIO48: reprogram it on the next cycle. */
  C->Core.PinLevel = 0xFF;
}

/* C->Lock held and the OTG core idle. Take over a live source only when
 * the charger reports OTG and the boost core can verify the source pins. */
static NTSTATUS
ChgReconcileSourceLocked (MTK_BATTERY_CHARGER *C, UCHAR Reg03, UCHAR Reg0B)
{
  if (!MtkChargerCoreMaySourceVbus(Reg03, Reg0B)) {
    ULONG Pins;
    return !ChgReadPins(C, &Pins) && ((Pins >> 8) & 0xFFU) == 2U ?
      STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
  }
  if (!(Reg03 & MTK_SC8989X_OTG_REG03_BOOST_MASK) || (Reg0B >> 5) != 7U)
    return STATUS_DEVICE_NOT_READY;

  C->Cleaning = TRUE;
  MTK_SC8989X_OTG_STATUS Result = MtkSc8989xOtgAdoptLiveSource(&C->Otg);
  C->Cleaning = FALSE;
  if (Result != MtkSc8989xOtgSuccess) return ChgOtgStatus(Result);

  ChgSetVbusState(C, MtkChargerVbusAdopted, MtkChargerVbusReasonNone, STATUS_SUCCESS);
  InterlockedExchange(&C->Fast, CHG_FAST_TICKS);
  return STATUS_SUCCESS;
}

/* Turn the boost off (Disable, then RetryCleanup once). */
static NTSTATUS
ChgStopBoostLocked (MTK_BATTERY_CHARGER *C, UCHAR Reason, BOOLEAN NotifyClient)
{
  MTK_SC8989X_OTG_STATUS Status;
  BOOLEAN Asked = C->ClientAskedBoost;
  NTSTATUS Result;

  if (!C->OtgReady) {
    return STATUS_SUCCESS;
  }
  C->Cleaning = TRUE;
  Status = MtkSc8989xOtgDisable(&C->Otg);
  if (Status == MtkSc8989xOtgQuarantined) {
    Status = MtkSc8989xOtgRetryCleanup(&C->Otg);
  }
  C->Cleaning = FALSE;
  Result = ChgOtgStatus(Status);
  ChgSetVbusState(C, (UCHAR)(MtkSc8989xOtgIsQuarantined(&C->Otg) ? MtkChargerVbusFaulted
                                                               : MtkChargerVbusOff),
                  Reason, Result);
  C->ClientAskedBoost = FALSE;
  if (NotifyClient && Asked && C->ClientBound && C->Client.VbusStopped != NULL) {
    (void)ChgResultLocked(C, &C->Stopped, Result, FALSE, NULL);
    C->StopPending = TRUE;
    ChgQueueWork(C);
  }
  return Result;
}

/* A boost the charger dropped by itself: REG0C BOOST_FAULT or OTG_CONFIG lost. */
static BOOLEAN
ChgCheckBoostLocked (MTK_BATTERY_CHARGER *C, UCHAR Reg03, UCHAR Reg0C)
{
  if (!C->OtgReady || !MtkSc8989xOtgIsOutputEnabled(&C->Otg)) {
    return FALSE;
  }
  if ((Reg0C & CHG_REG0C_BOOST_FAULT) != 0) {
    (void)ChgStopBoostLocked(C, MtkChargerVbusReasonBoostFault, TRUE);
    return TRUE;
  } else if ((Reg03 & MTK_SC8989X_OTG_REG03_BOOST_MASK) == 0) {
    (void)ChgStopBoostLocked(C, MtkChargerVbusReasonChargerReset, TRUE);
    return TRUE;
  }
  return FALSE;
}

/* MTK_CHARGER_INTERFACE */
static NTSTATUS NTAPI
ChgBind (PVOID Context, const MTK_CHARGER_CLIENT *Client, PULONGLONG Token)
{
  MTK_BATTERY_CHARGER *C = Context;
  WDFSPINLOCK InputLock;

  if (C == NULL || Client == NULL || Token == NULL || Client->Size < sizeof(*Client) ||
      Client->ReadTcpc == NULL || Client->ConfirmVbusOn == NULL ||
      KeGetCurrentIrql() != PASSIVE_LEVEL) {
    return STATUS_INVALID_PARAMETER;
  }
  WdfWaitLockAcquire(C->Lock, NULL);
  if (C->ClientBound) {
    WdfWaitLockRelease(C->Lock);
    return STATUS_DEVICE_BUSY;
  }
  RtlCopyMemory(&C->Client, Client, sizeof(C->Client));
  MtkChargerCoreForgetSource(&C->Core);
  C->ClientBinds++;
  InputLock = C->InputLock;
  WdfSpinLockAcquire(InputLock);
  C->Token = ((ULONGLONG)C->ClientBinds << 32) | (ULONG)(KeQueryInterruptTime() | 1);
  C->ClientBound = TRUE;
  C->InputValid = FALSE;
  C->PendingValid = FALSE;
  WdfSpinLockRelease(InputLock);
  *Token = C->Token;
  WdfWaitLockRelease(C->Lock);
  return STATUS_SUCCESS;
}

/* The port worker and BAT0 shutdown serialize on C->Lock. Recheck the
 * physical boost pin even when the last recorded OTG state was idle. */
static NTSTATUS
ChgRestoreSinkLocked (MTK_BATTERY_CHARGER *C)
{
  MTK_CHARGER_CORE_IO Io = { C, ChgRead, ChgWrite, NULL, NULL, NULL };
  ULONG Pins;

  if (!C->Core.SinkIsolationOwned) return STATUS_SUCCESS;
  if (!C->Resources || !C->OtgReady || C->Otg.State != MtkSc8989xOtgStateIdle ||
      C->VbusState != MtkChargerVbusOff || ChgReadPins(C, &Pins) ||
      ((Pins >> 8) & 0xFFU) != 2U) { /* GPIO86 output, latch and level low */
    return STATUS_DEVICE_NOT_READY;
  }
  C->LastResult = MtkChargerCoreRestoreInput(&C->Core, &Io);
  return C->LastResult == MtkChargerCoreOk ? STATUS_SUCCESS : STATUS_DEVICE_HARDWARE_ERROR;
}

static NTSTATUS NTAPI
ChgUnbind (PVOID Context, ULONGLONG Token, ULONG BudgetMs)
{
  MTK_BATTERY_CHARGER *C = Context;
  NTSTATUS Status = STATUS_SUCCESS;

  UNREFERENCED_PARAMETER(BudgetMs);
  if (C == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
    return STATUS_INVALID_PARAMETER;
  }
  WdfWaitLockAcquire(C->Lock, NULL);
  if (Token != C->Token || Token == 0) {
    WdfWaitLockRelease(C->Lock);
    return STATUS_INVALID_PARAMETER;
  }
  if (!C->ClientBound) {
    WdfWaitLockRelease(C->Lock);
    return STATUS_SUCCESS;
  }
  if (C->ClientAskedBoost ||
      (C->OtgReady && (MtkSc8989xOtgIsOutputEnabled(&C->Otg) ||
                       MtkSc8989xOtgIsQuarantined(&C->Otg)))) {
    Status = ChgStopBoostLocked(C, MtkChargerVbusReasonUnbind, FALSE);
  }
  if (NT_SUCCESS(Status) && InterlockedCompareExchange(&C->Active, 0, 0)) {
    Status = ChgRestoreSinkLocked(C);
  }
  /* Detach even if hardware cleanup failed; Status reports that failure. */
  WdfSpinLockAcquire(C->InputLock);
  C->ClientBound = FALSE;
  C->AwaitPortQuery = FALSE;
  C->InputValid = FALSE;
  C->PendingValid = FALSE;
  RtlZeroMemory(&C->Input, sizeof(C->Input));
  WdfSpinLockRelease(C->InputLock);
  C->StopPending = FALSE;
  C->ClientAskedBoost = FALSE;
  RtlZeroMemory(&C->Client, sizeof(C->Client));
  InterlockedExchange(&C->Fast, CHG_FAST_TICKS);
  WdfWaitLockRelease(C->Lock);
  return Status;
}

/* Caller holds C->Lock. A new kind, or a port that sources, suspends or
 * hard-resets, retires the old source before the report is published. */
static VOID
ChgRecordInputLocked (MTK_BATTERY_CHARGER *C, const MTK_CHARGER_INPUT *Input)
{
  if (!C->InputValid || C->Input.Kind != Input->Kind ||
      (Input->Flags & (MTK_CHARGER_INPUT_SOURCING | MTK_CHARGER_INPUT_SUSPEND_SINK |
                       MTK_CHARGER_INPUT_HARD_RESET))) {
    MtkChargerCoreForgetSource(&C->Core);
  }
  WdfSpinLockAcquire(C->InputLock);
  C->Input = *Input;
  C->Input.Flags &= (uint8_t)~MTK_CHARGER_INPUT_NO_WAIT;
  C->InputValid = TRUE;
  WdfSpinLockRelease(C->InputLock);
}

/* Caller holds C->Lock. Record the NO_WAIT report kept while another holder
 * had the lock, unless its client went away or the port must be read again
 * (AwaitPortQuery: the client then sees InputRequired and reports again). */
static VOID
ChgApplyPendingLocked (MTK_BATTERY_CHARGER *C)
{
  MTK_CHARGER_INPUT Input;
  ULONGLONG Token;
  BOOLEAN Pending;

  WdfSpinLockAcquire(C->InputLock);
  Pending = C->PendingValid;
  Input = C->Pending;
  Token = C->PendingToken;
  C->PendingValid = FALSE;
  WdfSpinLockRelease(C->InputLock);
  if (Pending && C->ClientBound && Token == C->Token && !C->AwaitPortQuery &&
      InterlockedCompareExchange(&C->Active, 0, 0) != 0) {
    ChgRecordInputLocked(C, &Input);
  }
}

/* A NO_WAIT report that found the lock held (a charger poll can hold it for
 * about 100 ms, a BC1.2 detection for up to 920 ms): keep the newest one for
 * the holder and ask for a charging cycle. The USB port answers PD within
 * 24-30 ms and must not wait here. */
static NTSTATUS
ChgKeepReport (MTK_BATTERY_CHARGER *C, ULONGLONG Token, const MTK_CHARGER_INPUT *Input)
{
  NTSTATUS Status = STATUS_SUCCESS;

  if (InterlockedCompareExchange(&C->Active, 0, 0) == 0) {
    return STATUS_DEVICE_NOT_READY;
  }
  WdfSpinLockAcquire(C->InputLock);
  if (!C->ClientBound || Token == 0 || Token != C->Token) {
    Status = STATUS_INVALID_PARAMETER;
  } else {
    C->Pending = *Input;
    C->PendingToken = Token;
    C->PendingValid = TRUE;
  }
  WdfSpinLockRelease(C->InputLock);
  if (NT_SUCCESS(Status)) {
    InterlockedIncrement(&C->ReportsKept);
    InterlockedExchange(&C->Fast, CHG_FAST_TICKS);
    if (C->RequestPoll != NULL) {
      C->RequestPoll(C->RequestContext);
    }
  }
  return Status;
}

static NTSTATUS NTAPI
ChgReportInput (PVOID Context, ULONGLONG Token, const MTK_CHARGER_INPUT *Input)
{
  MTK_BATTERY_CHARGER *C = Context;
  NTSTATUS Status = STATUS_SUCCESS;

  if (C == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL || Input == NULL || Input->Size != sizeof(*Input) ||
      Input->Kind > MtkChargerInputPdPps || Input->Rp > MtkChargerRp3000 ||
      Input->Bc12 > MtkChargerBc12NonStandard) {
    return STATUS_INVALID_PARAMETER;
  }
  if ((Input->Flags & MTK_CHARGER_INPUT_NO_WAIT) &&
      !(Input->Flags & (MTK_CHARGER_INPUT_SUSPEND_SINK | MTK_CHARGER_INPUT_CONFIRM_DATA_LINES))) {
    LONGLONG NoWait = 0;
    if (WdfWaitLockAcquire(C->Lock, &NoWait) != STATUS_SUCCESS) {
      return ChgKeepReport(C, Token, Input);
    }
  } else {
    WdfWaitLockAcquire(C->Lock, NULL);
  }
  /* An older kept report goes first; this one replaces it. */
  ChgApplyPendingLocked(C);
  if (!C->ClientBound || Token != C->Token) {
    Status = STATUS_INVALID_PARAMETER;
  } else if (!InterlockedCompareExchange(&C->Active, 0, 0) || C->AwaitPortQuery) {
    Status = STATUS_DEVICE_NOT_READY;
  } else if (Input->Flags & MTK_CHARGER_INPUT_CONFIRM_DATA_LINES) {
    MTK_CHARGER_CORE_IO Io = { C, ChgRead, ChgWrite, NULL, NULL, ChgNow };
    ULONG Pins;

    if (!(Input->Flags & MTK_CHARGER_INPUT_DATA_ACTIVE) ||
        (Input->Flags & (MTK_CHARGER_INPUT_SOURCING | MTK_CHARGER_INPUT_HARD_RESET |
                         MTK_CHARGER_INPUT_REQUESTING | MTK_CHARGER_INPUT_SUSPEND_SINK)) ||
        (Input->Kind != MtkChargerInputTypec && Input->Kind != MtkChargerInputPdFixed)) {
      Status = STATUS_INVALID_PARAMETER;
    } else if (!C->Resources || !C->OtgReady || C->Otg.State != MtkSc8989xOtgStateIdle ||
               C->VbusState != MtkChargerVbusOff || C->Core.SinkIsolationOwned ||
               ChgReadPins(C, &Pins) || ((Pins >> 8) & 0xFFU) != 2U) {
      Status = STATUS_DEVICE_NOT_READY;
    } else {
      switch (MtkChargerCorePrepareDataLines(&C->Core, &Io)) {
      case MtkChargerCoreOk: break;
      case MtkChargerCoreDataNotReady: Status = STATUS_DEVICE_NOT_READY; break;
      case MtkChargerCoreUnsupported: Status = STATUS_NOT_SUPPORTED; break;
      default: Status = STATUS_DEVICE_HARDWARE_ERROR; break;
      }
    }
  } else if (Input->Flags & MTK_CHARGER_INPUT_SUSPEND_SINK) {
    MTK_CHARGER_CORE_IO Io = { C, ChgRead, ChgWrite, NULL, NULL, NULL };
    UCHAR Reg14;
    ULONG Pins;
    if (Input->Kind != MtkChargerInputNone || (Input->Flags & MTK_CHARGER_INPUT_SOURCING)) {
      Status = STATUS_INVALID_PARAMETER;
    } else if (!C->Resources || !C->OtgReady || C->Otg.State != MtkSc8989xOtgStateIdle ||
               InterlockedCompareExchange(&C->Active, 0, 0) == 0 ||
               ChgRead(C, 0x14, &Reg14) || !MtkChargerCorePartSupported(Reg14) ||
               ChgReadPins(C, &Pins) || ((Pins >> 8) & 0xFFU) != 2U) {
      Status = STATUS_DEVICE_NOT_READY;
    } else {
      MTK_CHARGER_CORE_RESULT Result = MtkChargerCoreSuspendInput(&C->Core, &Io);
      if (Result == MtkChargerCoreBoostUnowned) Status = STATUS_DEVICE_NOT_READY;
      else if (Result != MtkChargerCoreOk) Status = STATUS_DEVICE_HARDWARE_ERROR;
    }
  }
  if (NT_SUCCESS(Status)) {
    /* Two port reports can arrive between polls, with VBUS still high.
     * Retire the old source here, before the next report can hide detach. */
    ChgRecordInputLocked(C, Input);
  }
  WdfWaitLockRelease(C->Lock);
  if (NT_SUCCESS(Status)) {
    InterlockedExchange(&C->Fast, CHG_FAST_TICKS);
    if (C->RequestPoll != NULL) {
      C->RequestPoll(C->RequestContext);
    }
  }
  return Status;
}

static BOOLEAN
ChgExternalInput (MTK_BATTERY_CHARGER *C)
{
  BOOLEAN External;
  WdfSpinLockAcquire(C->InputLock);
  External = (BOOLEAN)(C->InputValid && C->Input.Kind != MtkChargerInputNone);
  WdfSpinLockRelease(C->InputLock);
  return External;
}

static NTSTATUS NTAPI
ChgSetVbusSource (PVOID Context, ULONGLONG Token, BOOLEAN Enable, ULONG BudgetMs,
                  MTK_CHARGER_VBUS_RESULT *Result)
{
  MTK_BATTERY_CHARGER *C = Context;
  MTK_SC8989X_OTG_STATUS Otg;
  ULONGLONG Start = ChgNowMs();
  NTSTATUS Status = STATUS_SUCCESS;

  if (C == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
    return STATUS_INVALID_PARAMETER;
  }
  if (BudgetMs == 0) {
    BudgetMs = MTK_CHARGER_DEFAULT_BUDGET_MS;
  }
  WdfWaitLockAcquire(C->Lock, NULL);
  ChgApplyPendingLocked(C);
  if (!C->ClientBound || Token != C->Token) {
    WdfWaitLockRelease(C->Lock);
    return STATUS_INVALID_PARAMETER;
  }
  if (!C->Resources || !C->OtgReady || InterlockedCompareExchange(&C->Active, 0, 0) == 0) {
    Status = C->Resources ? STATUS_DEVICE_NOT_READY : STATUS_NOT_SUPPORTED;
  } else if (Enable && !C->InputValid) {
    Status = STATUS_DEVICE_NOT_READY;
  } else if (Enable && ChgExternalInput(C)) {
    /* The port reports a source on VBUS (an audio accessory that supplies
     * VBUS among them): the boost never drives against it. The core's
     * vSafe0V and partner checks refuse it as well. */
    Status = STATUS_INVALID_DEVICE_STATE;
  } else if (Enable) {
    if (MtkSc8989xOtgIsQuarantined(&C->Otg)) {
      C->Cleaning = TRUE;
      (void)MtkSc8989xOtgRetryCleanup(&C->Otg);
      C->Cleaning = FALSE;
    }
    if (MtkSc8989xOtgIsOutputEnabled(&C->Otg)) {
      /* Already on: keep it (an adopted boost becomes the client's). */
      C->ClientAskedBoost = TRUE;
      ChgSetVbusState(C, MtkChargerVbusOn, MtkChargerVbusReasonRequest, STATUS_SUCCESS);
    } else if (MtkSc8989xOtgIsQuarantined(&C->Otg)) {
      Status = STATUS_DEVICE_HARDWARE_ERROR;
      ChgSetVbusState(C, MtkChargerVbusFaulted, MtkChargerVbusReasonRequest, Status);
    } else if (BudgetMs < CHG_MIN_BUDGET_MS) {
      Status = STATUS_IO_TIMEOUT;
      C->VbusReason = MtkChargerVbusReasonBudget;
    } else {
      /* The core starts from charging enabled at the pin (GPIO48 low). */
      if (ChgWritePin(C, MTK_SC8989X_OTG_GPIO_ENABLE_PIN, 0)) {
        Status = STATUS_DEVICE_NOT_READY;
      } else {
        C->Cleaning = FALSE;
        Otg = MtkSc8989xOtgEnableCold(&C->Otg);
        Status = ChgOtgStatus(Otg);
        if (NT_SUCCESS(Status)) {
          C->ClientAskedBoost = TRUE;
          ChgSetVbusState(C, MtkChargerVbusOn, MtkChargerVbusReasonRequest, Status);
          if (ChgNowMs() - Start > BudgetMs) {
            (void)ChgStopBoostLocked(C, MtkChargerVbusReasonBudget, FALSE);
            Status = STATUS_IO_TIMEOUT;
          }
        } else {
          ChgSetVbusState(C, (UCHAR)(MtkSc8989xOtgIsQuarantined(&C->Otg) ?
                                     MtkChargerVbusFaulted : MtkChargerVbusOff),
                          MtkChargerVbusReasonRequest, Status);
        }
      }
    }
  } else {
    /* Idle software cannot attest that an inherited hardware source is off. */
    if (C->Otg.State == MtkSc8989xOtgStateIdle) {
      UCHAR Reg03, Reg0B;
      if (ChgRead(C, 0x03, &Reg03) || ChgRead(C, 0x0B, &Reg0B)) {
        Status = STATUS_IO_DEVICE_ERROR;
      } else {
        Status = ChgReconcileSourceLocked(C, Reg03, Reg0B);
      }
    }
    if (NT_SUCCESS(Status)) {
      C->ClientAskedBoost = TRUE;
      Status = ChgStopBoostLocked(C, MtkChargerVbusReasonRequest, FALSE);
    }
  }
  C->VbusStatus = Status;
  if (Result != NULL && Result->Size >= sizeof(*Result)) {
    BOOLEAN BoostEvidenceValid = FALSE;
    BOOLEAN FreshOwner = (BOOLEAN)(C->Resources && C->OtgReady &&
        InterlockedCompareExchange(&C->Active, 0, 0) != 0);
    NTSTATUS SnapshotStatus;

    if (!FreshOwner) {
      (void)ChgResultLocked(C, Result, Status, FALSE, NULL);
    } else {
      SnapshotStatus = ChgResultLocked(C, Result, Status, TRUE, &BoostEvidenceValid);
      if (BoostEvidenceValid &&
          ChgCheckBoostLocked(C, Result->ScReg03, Result->ScReg0C)) {
        NTSTATUS ResultStatus = Status;
        if (C->VbusState == MtkChargerVbusFaulted || NT_SUCCESS(Status)) {
          ResultStatus = C->VbusStatus;
        }
        SnapshotStatus = ChgResultLocked(C, Result, ResultStatus, TRUE, NULL);
        if (NT_SUCCESS(SnapshotStatus)) {
          Status = ResultStatus;
        }
      }
      if (!NT_SUCCESS(SnapshotStatus)) {
        Status = SnapshotStatus;
        Result->Status = SnapshotStatus;
      }
    }
  }
  InterlockedExchange(&C->Fast, CHG_FAST_TICKS);
  WdfWaitLockRelease(C->Lock);
  return Status;
}

static NTSTATUS NTAPI
ChgQueryVbusSource (PVOID Context, ULONGLONG Token, MTK_CHARGER_VBUS_RESULT *Result)
{
  MTK_BATTERY_CHARGER *C = Context;
  BOOLEAN BoostEvidenceValid = FALSE;
  BOOLEAN BoostChecked = FALSE;
  NTSTATUS SnapshotStatus;
  NTSTATUS Status;

  if (C == NULL || Result == NULL || Result->Size < sizeof(*Result) ||
      KeGetCurrentIrql() != PASSIVE_LEVEL) {
    return STATUS_INVALID_PARAMETER;
  }
  if (Result->Request & MTK_CHARGER_QUERY_NO_WAIT) {
    LONGLONG NoWait = 0;
    if (WdfWaitLockAcquire(C->Lock, &NoWait) != STATUS_SUCCESS) {
      /* A charger poll holds the owner. The port keeps its last sample. */
      InterlockedIncrement(&C->QueriesBusy);
      Result->Status = STATUS_DEVICE_BUSY;
      return STATUS_DEVICE_BUSY;
    }
  } else {
    WdfWaitLockAcquire(C->Lock, NULL);
  }
  ChgApplyPendingLocked(C);
  if (!C->ClientBound || Token != C->Token) {
    WdfWaitLockRelease(C->Lock);
    return STATUS_INVALID_PARAMETER;
  }
  if (!C->Resources) {
    (void)ChgResultLocked(C, Result, STATUS_NOT_SUPPORTED, FALSE, NULL);
    WdfWaitLockRelease(C->Lock);
    return STATUS_NOT_SUPPORTED;
  }
  if (InterlockedCompareExchange(&C->Active, 0, 0) == 0) {
    (void)ChgResultLocked(C, Result, STATUS_DEVICE_NOT_READY, FALSE, NULL);
    WdfWaitLockRelease(C->Lock);
    return STATUS_DEVICE_NOT_READY;
  }

  Status = (C->VbusState == MtkChargerVbusFaulted) ? C->VbusStatus : STATUS_SUCCESS;
  SnapshotStatus = ChgResultLocked(C, Result, Status, TRUE, &BoostEvidenceValid);
  if (BoostEvidenceValid) {
    BoostChecked = ChgCheckBoostLocked(C, Result->ScReg03, Result->ScReg0C);
  }
  if (BoostChecked) {
    Status = C->VbusStatus;
    SnapshotStatus = ChgResultLocked(C, Result, Status, TRUE, NULL);
  }

  if (!NT_SUCCESS(SnapshotStatus)) {
    Status = SnapshotStatus;
    Result->Status = SnapshotStatus;
  } else if (C->VbusState == MtkChargerVbusFaulted ||
             (BoostChecked && !NT_SUCCESS(C->VbusStatus))) {
    Status = C->VbusStatus;
    Result->Status = Status;
  } else {
    /* Only a fresh successful query can precede the first post-D0 report.
     * Leave InputRequired asserted until ReportInput actually succeeds. */
    C->AwaitPortQuery = FALSE;
    Result->InputRequired = (uint8_t)!C->InputValid;
    /* A prior command error does not make a fresh, healthy owner query fail. */
    Status = STATUS_SUCCESS;
    Result->Status = STATUS_SUCCESS;
  }
  WdfWaitLockRelease(C->Lock);
  return Status;
}

static NTSTATUS NTAPI
ChgQuerySinkPolicy (PVOID Context, MTK_CHARGER_SINK_POLICY *Policy)
{
  UNREFERENCED_PARAMETER(Context);
  if (Policy == NULL || Policy->Size < sizeof(*Policy)) {
    return STATUS_INVALID_PARAMETER;
  }
  /* Stock sink capabilities: 5 V 2 A and 9 V 2 A fixed, no PPS (mtk_pd). */
  RtlZeroMemory(Policy, sizeof(*Policy));
  Policy->Size = sizeof(*Policy);
  Policy->MinVoltageMv = 5000;
  Policy->MaxVoltageMv = 9000;
  Policy->MaxCurrentMa = 2000;
  Policy->MaxPowerMw = 18000;
  Policy->AllowPps = 0;
  Policy->Features = MTK_CHARGER_SINK_POLICY_SUSPEND | MTK_CHARGER_SINK_POLICY_CONFIRM_DATA_LINES;
  return STATUS_SUCCESS;
}

typedef struct {
  MTK_BATTERY_CHARGER *Charger;
} CHG_WORK_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CHG_WORK_CONTEXT, ChgWorkContext)

/* Tell the client about a boost the owner stopped by itself, outside the lock. */
static VOID
ChgWorkItem (WDFWORKITEM WorkItem)
{
  MTK_BATTERY_CHARGER *C = ChgWorkContext(WorkItem)->Charger;
  MTK_CHARGER_VBUS_STOPPED Callback = NULL;
  MTK_CHARGER_VBUS_RESULT Result;
  PVOID ClientContext = NULL;

  InterlockedExchange(&C->WorkQueued, 0);
  WdfWaitLockAcquire(C->Lock, NULL);
  if (C->StopPending && C->ClientBound) {
    Callback = C->Client.VbusStopped;
    ClientContext = C->Client.Context;
    Result = C->Stopped;
  }
  C->StopPending = FALSE;
  WdfWaitLockRelease(C->Lock);
  if (Callback != NULL) {
    Callback(ClientContext, &Result);
  }
}

/* Windows can call at DISPATCH_LEVEL. Only publish the limit and ask
 * the existing passive worker to re-evaluate the current source. */
static DEVICE_PASSIVE_COOLING ChgPassiveCooling;
static VOID
ChgPassiveCooling (PVOID Context, ULONG Percentage)
{
  MTK_BATTERY_CHARGER *C = Context;
  if (C == NULL || Percentage > 100U) return;
  LONG Reduction = (LONG)(100U - Percentage);
  if (InterlockedExchange(&C->CoolingReduction, Reduction) == Reduction) return;
  InterlockedExchange(&C->Fast, CHG_FAST_TICKS);
  if (C->RequestPoll) C->RequestPoll(C->RequestContext);
}

static NTSTATUS
ChgRegisterCooling (WDFDEVICE Device, MTK_BATTERY_CHARGER *C)
{
  THERMAL_COOLING_INTERFACE Interface = {0};
  WDF_QUERY_INTERFACE_CONFIG Query;
  Interface.Size = sizeof(Interface);
  Interface.Version = THERMAL_COOLING_INTERFACE_VERSION;
  Interface.Context = C;
  Interface.InterfaceReference = WdfDeviceInterfaceReferenceNoOp;
  Interface.InterfaceDereference = WdfDeviceInterfaceDereferenceNoOp;
  Interface.PassiveCooling = ChgPassiveCooling;
  WDF_QUERY_INTERFACE_CONFIG_INIT(&Query, (PINTERFACE)&Interface, &GUID_THERMAL_COOLING_INTERFACE, NULL);
  return WdfDeviceAddQueryInterface(Device, &Query);
}

/* MtkUsb queries this interface across device stacks. Its target-removal
 * callbacks stop the consumer and release this reference before closing. */
static VOID
ChgInterfaceReference (PVOID Context)
{
  MTK_BATTERY_CHARGER *C = Context;
  WdfObjectReference(C->Device);
}

static VOID
ChgInterfaceDereference (PVOID Context)
{
  MTK_BATTERY_CHARGER *C = Context;
  WdfObjectDereference(C->Device);
}

NTSTATUS
BatteryChargerCreate (
  WDFDEVICE Device,
  MTK_BATTERY_CHARGER *C,
  VOID (*RequestPoll)(PVOID),
  PVOID RequestContext
  )
{
  WDF_OBJECT_ATTRIBUTES Attributes;
  WDF_WORKITEM_CONFIG WorkConfig;
  WDF_QUERY_INTERFACE_CONFIG QueryConfig;
  MTK_CHARGER_INTERFACE Interface;
  NTSTATUS Status;

  C->Device = Device;
  C->RequestPoll = RequestPoll;
  C->RequestContext = RequestContext;
  MtkChargerCoreInitialize(&C->Core);
  WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
  Attributes.ParentObject = Device;
  Status = WdfWaitLockCreate(&Attributes, &C->Lock);
  if (NT_SUCCESS(Status)) {
    Status = WdfSpinLockCreate(&Attributes, &C->InputLock);
  }
  if (!NT_SUCCESS(Status)) {
    return Status;
  }
  WDF_WORKITEM_CONFIG_INIT(&WorkConfig, ChgWorkItem);
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, CHG_WORK_CONTEXT);
  Attributes.ParentObject = Device;
  Status = WdfWorkItemCreate(&WorkConfig, &Attributes, &C->Work);
  if (!NT_SUCCESS(Status)) {
    return Status;
  }
  ChgWorkContext(C->Work)->Charger = C;

  RtlZeroMemory(&Interface, sizeof(Interface));
  Interface.Header.Size = sizeof(Interface);
  Interface.Header.Version = MTK_CHARGER_INTERFACE_VERSION;
  Interface.Header.Context = C;
  Interface.Header.InterfaceReference = ChgInterfaceReference;
  Interface.Header.InterfaceDereference = ChgInterfaceDereference;
  Interface.Bind = ChgBind;
  Interface.Unbind = ChgUnbind;
  Interface.ReportInput = ChgReportInput;
  Interface.SetVbusSource = ChgSetVbusSource;
  Interface.QueryVbusSource = ChgQueryVbusSource;
  Interface.QuerySinkPolicy = ChgQuerySinkPolicy;
  WDF_QUERY_INTERFACE_CONFIG_INIT(&QueryConfig, (PINTERFACE)&Interface, &GUID_MTK_CHARGER_INTERFACE, NULL);
  Status = WdfDeviceAddQueryInterface(Device, &QueryConfig);
  if (!NT_SUCCESS(Status)) {
    return Status;
  }
  Status = ChgRegisterCooling(Device, C);
  if (!NT_SUCCESS(Status)) return Status;
  return WdfDeviceCreateDeviceInterface(Device, &GUID_DEVINTERFACE_MTK_CHARGER, NULL);
}

NTSTATUS
BatteryChargerPrepare (
  MTK_BATTERY_CHARGER *C,
  WDFCMRESLIST Translated
  )
{
  ULONG Count = Translated != NULL ? WdfCmResourceListGetCount(Translated) : 0;
  ULONGLONG Connections[3] = {0};
  ULONG Seen = 0;
  ULONG Index;
  MTK_SC8989X_OTG_IO Io;

  for (Index = 0; Index < Count; ++Index) {
    PCM_PARTIAL_RESOURCE_DESCRIPTOR D = WdfCmResourceListGetDescriptor(Translated, Index);
    ULONGLONG Id;
    if (D == NULL) break;
    if (D->Type != CmResourceTypeConnection) continue;
    /* Resource Hub IDs are opaque. The AML contract fixes the order:
     * SC89890H, charge enable, boost enable. Never drive an ambiguous pair. */
    Id = ((ULONGLONG)D->u.Connection.IdHighPart << 32) | D->u.Connection.IdLowPart;
    if (!Id || Seen >= RTL_NUMBER_OF(Connections) ||
        (Seen > 0 && Id == Connections[0]) || (Seen > 1 && Id == Connections[1])) break;
    if (Seen == 0) {
      if (D->u.Connection.Class != CM_RESOURCE_CONNECTION_CLASS_SERIAL ||
          D->u.Connection.Type != CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C) break;
    } else if (D->u.Connection.Class != CM_RESOURCE_CONNECTION_CLASS_GPIO ||
               D->u.Connection.Type != CM_RESOURCE_CONNECTION_TYPE_GPIO_IO) {
      break;
    }
    Connections[Seen++] = Id;
  }
  WdfWaitLockAcquire(C->Lock, NULL);
  C->Resources = (BOOLEAN)(Index == Count && Seen == RTL_NUMBER_OF(Connections));
  C->I2cConnection = Connections[0];
  C->PinConnection[0] = Connections[1];
  C->PinConnection[1] = Connections[2];
  if (C->Resources && !C->OtgReady) {
    Io.Context = C;
    Io.ReadFreshEvidence = ChgOtgEvidence;
    Io.UpdateScRegisterBits = ChgOtgUpdate;
    Io.WriteGpio = ChgOtgWriteGpio;
    RtlZeroMemory(&C->Otg, sizeof(C->Otg));
    C->OtgReady = (BOOLEAN)(MtkSc8989xOtgInitialize(&C->Otg, &Io) == MtkSc8989xOtgSuccess);
  }
  WdfWaitLockRelease(C->Lock);
  return STATUS_SUCCESS;
}

/* A deliberate thermal stop also leaves GPIO48 high. Do not hand
 * that state to boost cleanup on resume: it would pulse charge-enable
 * before a fresh battery temperature is available. */
static BOOLEAN
ChgRetainedStop (MTK_BATTERY_CHARGER *C)
{
  UCHAR Reg03;
  ULONG Pins;
  /* The old source contract expires at stop. Check the retained inhibit
   * independently using the actual charger and both GPIOs. */
  return C->Core.PinLevel == 1 && !C->Core.Target.ChargeEnable &&
    C->Otg.State == MtkSc8989xOtgStateIdle && C->VbusState == MtkChargerVbusOff &&
    !ChgRead(C, MTK_SC8989X_OTG_REG_BOOST_CONTROL, &Reg03) &&
    !(Reg03 & (MTK_SC8989X_OTG_REG03_BOOST_MASK | MTK_SC8989X_OTG_REG03_CLEAR_MASK)) &&
    !ChgReadPins(C, &Pins) && (Pins & 0xffffU) == 0x0207U;
}

VOID
BatteryChargerStart (MTK_BATTERY_CHARGER *C)
{
  MTK_SC8989X_OTG_STATUS Status;
  BOOLEAN RetainedStop;

  WdfWaitLockAcquire(C->Lock, NULL);
  InterlockedExchange(&C->Active, 1);
  RetainedStop = (BOOLEAN)(C->Resources && C->OtgReady && ChgRetainedStop(C));
  if (C->Resources && C->OtgReady && !MtkSc8989xOtgIsOutputEnabled(&C->Otg) &&
      !MtkSc8989xOtgIsQuarantined(&C->Otg) && !RetainedStop) {
    /* A boost left on by an earlier stage stays on, owned, until the
     * client keeps it or turns it off. */
    C->Cleaning = TRUE;
    Status = MtkSc8989xOtgAdopt(&C->Otg);
    C->Cleaning = FALSE;
    if (Status == MtkSc8989xOtgSuccess && MtkSc8989xOtgIsOutputEnabled(&C->Otg)) {
      UCHAR Reg03 = 0;
      ULONG Pins = 0;
      /* Adopt also takes a lone GPIO48 high (charging held off) as a source
       * position. Without OTG_CONFIG or GPIO86 there is no boost: undo it. */
      if (!ChgRead(C, MTK_SC8989X_OTG_REG_BOOST_CONTROL, &Reg03) && !ChgReadPins(C, &Pins) &&
          (Reg03 & MTK_SC8989X_OTG_REG03_BOOST_MASK) == 0 && ((Pins >> 8) & 1U) == 0) {
        C->Cleaning = TRUE;
        (void)MtkSc8989xOtgDisable(&C->Otg);
        C->Cleaning = FALSE;
        ChgSetVbusState(C, (UCHAR)(MtkSc8989xOtgIsQuarantined(&C->Otg) ? MtkChargerVbusFaulted
                                                                       : MtkChargerVbusOff),
                        MtkChargerVbusReasonNone, ChgOtgStatus(C->Otg.LastStatus));
      } else {
        ChgSetVbusState(C, MtkChargerVbusAdopted, MtkChargerVbusReasonNone, STATUS_SUCCESS);
      }
    }
  }
  /* Only the freshly verified high inhibit survives. A second D0 cycle
   * before the first poll must check it again instead of undoing it. */
  C->Core.PinLevel = RetainedStop ? 1U : 0xFFU;
  C->Core.VsysMv = 0;
  C->Core.VsysWaiting = 1;
  C->Core.VsysWaitStartMs = ChgNowMs();
  InterlockedExchange(&C->Fast, CHG_FAST_TICKS);
  WdfWaitLockRelease(C->Lock);
}

/* C->Lock serializes the port callback and polling. Discard both the
 * cached offer and the policy's hold state, not the thermal hysteresis. */
static VOID
ChgForgetPortLocked (MTK_BATTERY_CHARGER *C)
{
  C->AwaitPortQuery = C->ClientBound;
  WdfSpinLockAcquire(C->InputLock);
  C->InputValid = FALSE;
  C->PendingValid = FALSE;
  RtlZeroMemory(&C->Input, sizeof(C->Input));
  WdfSpinLockRelease(C->InputLock);
  MtkChargerCoreForgetSource(&C->Core);
}

NTSTATUS
BatteryChargerStop (MTK_BATTERY_CHARGER *C)
{
  NTSTATUS Status = STATUS_SUCCESS;

  WdfWaitLockAcquire(C->Lock, NULL);
  LONG WasActive = InterlockedExchange(&C->Active, 0);
  if (C->Resources && C->OtgReady &&
      (MtkSc8989xOtgIsOutputEnabled(&C->Otg) || MtkSc8989xOtgIsQuarantined(&C->Otg))) {
    C->ClientAskedBoost = (BOOLEAN)(C->ClientAskedBoost || C->ClientBound);
    Status = ChgStopBoostLocked(C, MtkChargerVbusReasonOwnerStop, TRUE);
  }
  if (WasActive) ChgForgetPortLocked(C);
  if (WasActive && NT_SUCCESS(Status)) {
    Status = ChgRestoreSinkLocked(C);
  }
  WdfWaitLockRelease(C->Lock);
  return Status;
}

VOID
BatteryChargerRelease (MTK_BATTERY_CHARGER *C)
{
  BatteryChargerStop(C);
  WdfWorkItemFlush(C->Work);
  WdfWaitLockAcquire(C->Lock, NULL);
  ChgClose(&C->I2c);
  ChgClose(&C->Pin[0]);
  ChgClose(&C->Pin[1]);
  C->Resources = FALSE;
  WdfWaitLockRelease(C->Lock);
}

BOOLEAN
BatteryChargerWantsFastPoll (MTK_BATTERY_CHARGER *C)
{
  LONG Ticks = InterlockedCompareExchange(&C->Fast, 0, 0);
  if (Ticks <= 0) {
    return FALSE;
  }
  InterlockedCompareExchange(&C->Fast, Ticks - 1, Ticks);
  return TRUE;
}

BOOLEAN
BatteryChargerPoll (
  MTK_BATTERY_CHARGER *C,
  const MTK_BATTERY_STATE *Battery,
  MTK_BATTERY_CHARGER_STATE *State,
  USHORT *SystemMv
  )
{
  static const MTK_CHARGER_CORE_IO IoTemplate = {
    NULL, ChgRead, ChgWrite, ChgWriteEnablePin, ChgDelay, ChgNow
  };
  MTK_CHARGER_CORE_IO Io = IoTemplate;
  MTK_CHARGER_CORE_INPUTS In;
  BOOLEAN Changed;
  BOOLEAN WasPresent, WasValid;

  *State = MtkBatteryChargerUnknown;
  *SystemMv = 0;
  if (!C->Resources || InterlockedCompareExchange(&C->Active, 0, 0) == 0 ||
      KeGetCurrentIrql() != PASSIVE_LEVEL) {
    return FALSE;
  }
  RtlZeroMemory(&In, sizeof(In));
  In.UiPercent = -1;
  if (Battery != NULL) {
    In.TemperatureDeciC = Battery->TemperatureDeciC;
    In.TemperatureValid = (uint8_t)((Battery->Flags & MTK_BATTERY_STATE_TEMPERATURE_VALID) != 0);
    In.BatteryVoltageMv = Battery->VoltageMv;
    In.BatteryVoltageValid = 1;
    In.UiPercent = Battery->UiPercent;
  }
  /* Serialize the client's lifetime with taking and applying its offer. */
  WdfWaitLockAcquire(C->Lock, NULL);
  ChgApplyPendingLocked(C);
  WdfSpinLockAcquire(C->InputLock);
  In.InputValid = (uint8_t)(C->ClientBound && C->InputValid);
  In.Input = C->Input;
  WdfSpinLockRelease(C->InputLock);
  Io.Context = C;

  if (C->OtgReady && MtkSc8989xOtgIsQuarantined(&C->Otg)) {
    C->Cleaning = TRUE;
    if (MtkSc8989xOtgRetryCleanup(&C->Otg) == MtkSc8989xOtgSuccess) {
      ChgSetVbusState(C, MtkChargerVbusOff, C->VbusReason, STATUS_SUCCESS);
    }
    C->Cleaning = FALSE;
  }
  In.OtgActive = (uint8_t)(C->OtgReady && C->Otg.State != MtkSc8989xOtgStateIdle &&
                           C->Otg.State != MtkSc8989xOtgStateUninitialized);
  In.CoolingReduction = (uint8_t)InterlockedCompareExchange(&C->CoolingReduction, 0, 0);
  WasPresent = C->Core.VbusPresent;
  WasValid = C->Core.Valid;
  C->LastResult = MtkChargerCorePoll(&C->Core, &Io, &In);
  if (C->LastResult == MtkChargerCoreBoostUnowned && C->OtgReady &&
      C->Otg.State == MtkSc8989xOtgStateIdle) {
    (void)ChgReconcileSourceLocked(C, C->Core.Regs[0x03], C->Core.Regs[0x0B]);
  }
  /* A lost sample can conceal a disconnect. Retire an external offer on
   * the falling edge only, so a persistent bus outage does not trigger
   * an endless cycle of USB reports and immediate battery work. Keep
   * source and sink-isolation commands under their own state machines. */
  if (In.InputValid && !In.OtgActive && In.Input.Kind != MtkChargerInputNone &&
      !(In.Input.Flags & (MTK_CHARGER_INPUT_SOURCING | MTK_CHARGER_INPUT_SUSPEND_SINK)) &&
      ((WasValid && !C->Core.Valid) || (WasPresent && !C->Core.VbusPresent))) {
    ChgForgetPortLocked(C);
  }
  if (C->Core.Valid && C->LastResult != MtkChargerCoreUnsupported) {
    /* This poll may have adopted the source. Check its fault latch from
     * the same sample, since reading REG0C can clear that evidence. */
    ChgCheckBoostLocked(C, C->Core.Regs[0x03], C->Core.Regs[0x0C]);
  }
  switch (!C->Core.Valid || C->LastResult == MtkChargerCoreIoError ||
          C->LastResult == MtkChargerCoreUnsupported || C->LastResult == MtkChargerCoreBoostUnowned ?
          MtkChargerCoreFault : C->Core.State) {
  case MtkChargerCoreBoosting: /* Our own VBUS is not an AC input. */
  case MtkChargerCoreOffline: *State = MtkBatteryChargerOffline; break;
  case MtkChargerCoreCharging: *State = MtkBatteryChargerCharging; break;
  case MtkChargerCoreDone: *State = MtkBatteryChargerDone; break;
  case MtkChargerCoreNotCharging: *State = MtkBatteryChargerNotCharging; break;
  default: *State = MtkBatteryChargerUnknown; break;
  }
  if (C->Core.Valid && C->LastResult != MtkChargerCoreIoError &&
      C->LastResult != MtkChargerCoreUnsupported && C->Core.VsysMv > 2400U) {
    *SystemMv = (USHORT)C->Core.VsysMv;
  }
  Changed = (BOOLEAN)(C->Core.State != C->LastState || C->Core.Target.Limits != C->LastLimits);
  C->LastState = C->Core.State;
  C->LastLimits = C->Core.Target.Limits;
  if (C->Core.VbusPresent != WasPresent) {
    InterlockedExchange(&C->Fast, CHG_FAST_TICKS);
  }
  /* A report kept during this cycle; its RequestPoll runs the next one. */
  ChgApplyPendingLocked(C);
  WdfWaitLockRelease(C->Lock);
  return Changed;
}

C_ASSERT(sizeof(((MTK_BATTERY_DIAG *)0)->Regs) >= MTK_CHARGER_CORE_REGISTERS + 4);

VOID
BatteryChargerDiag (MTK_BATTERY_CHARGER *C, MTK_BATTERY_DIAG *R)
{
  ULONG Index;

  WdfWaitLockAcquire(C->Lock, NULL);
  if (C->Resources) R->Flags |= MTK_BATTERY_DIAG_CHARGER_RESOURCES;
  if (InterlockedCompareExchange(&C->Active, 0, 0) != 0) R->Flags |= MTK_BATTERY_DIAG_CHARGER_ACTIVE;
  if (C->ClientBound) R->Flags |= MTK_BATTERY_DIAG_CLIENT_BOUND;
  if (C->OtgReady && MtkSc8989xOtgIsOutputEnabled(&C->Otg)) R->Flags |= MTK_BATTERY_DIAG_BOOST_ON;
  if (C->InputValid) R->Flags |= MTK_BATTERY_DIAG_INPUT_VALID;
  R->ChargerState = C->Core.State;
  R->ChargerResult = C->LastResult;
  R->Limits = C->Core.Target.Limits;
  R->InputMa = C->Core.Target.InputMa;
  R->ChargeMa = C->Core.Target.ChargeMa;
  R->CvMv = C->Core.Target.CvMv;
  R->VindpmMv = C->Core.Target.VindpmMv;
  R->VbusMv = C->Core.VbusMv;
  R->VsysMv = C->Core.VsysMv;
  R->VbatMv = C->Core.VbatMv;
  R->ChargeAdcMa = C->Core.ChargeCurrentMa;
  for (Index = 0; Index < MTK_CHARGER_CORE_REGISTERS; ++Index) {
    R->Regs[Index] = C->Core.Regs[Index];
  }
  R->Regs[MTK_CHARGER_CORE_REGISTERS] = C->Core.Bc12;
  R->Regs[MTK_CHARGER_CORE_REGISTERS + 1] = C->Core.Fault0C;
  R->Regs[MTK_CHARGER_CORE_REGISTERS + 2] = C->Core.PinLevel;
  R->Regs[MTK_CHARGER_CORE_REGISTERS + 3] = C->Core.Bc12Attempts;
  R->Kicks = C->Core.Kicks;
  R->Polls = C->Core.Polls;
  R->ReadFailures = C->Core.ReadFailures;
  R->WriteFailures = C->Core.WriteFailures;
  R->VerifyFailures = C->Core.VerifyFailures;
  R->Bc12Runs = C->Core.Bc12Runs;
  R->Input = (ULONG)C->Input.Kind | ((ULONG)C->Input.Rp << 8) | ((ULONG)C->Input.Bc12 << 16) |
             ((ULONG)C->Input.Flags << 24);
  R->InputSequence = C->Input.Sequence;
  R->InputVoltageMv = C->Input.VoltageMv;
  R->InputCurrentMa = C->Input.CurrentMa;
  R->Vbus = (ULONG)C->VbusState | ((ULONG)C->VbusReason << 8) | ((ULONG)C->Otg.State << 16) |
            ((ULONG)C->Otg.LastStatus << 24);
  R->VbusSequence = C->VbusSequence;
  R->VbusStatus = C->VbusStatus;
  R->OtgMasks = (ULONG)C->Otg.OwnedMask | ((ULONG)C->Otg.RestoredMask << 8);
  R->PinSample = C->PinSample;
  R->ClientBinds = C->ClientBinds;
  R->LastBusStatus = C->LastBusStatus;
  WdfWaitLockRelease(C->Lock);
}
