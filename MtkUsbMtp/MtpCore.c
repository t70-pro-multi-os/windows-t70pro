/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "MtpCore.h"

#include <string.h>

/* PTP operations/datasets and the MTP extension use the same USB container
 * header. The Android FunctionFS responder on this board uses that framing
 * with one bulk pair and a separate interrupt IN event endpoint. */
enum {
  MtpHeaderBytes = 12,
  MtpObjectInfoBytes = 52,
  MtpCommand = 1,
  MtpData = 2,
  MtpResponse = 3,
  MtpEvent = 4,

  MtpGetDeviceInfo = 0x1001,
  MtpOpenSession = 0x1002,
  MtpCloseSession = 0x1003,
  MtpGetStorageIds = 0x1004,
  MtpGetStorageInfo = 0x1005,
  MtpGetNumObjects = 0x1006,
  MtpGetObjectHandles = 0x1007,
  MtpGetObjectInfo = 0x1008,
  MtpGetObject = 0x1009,
  MtpDeleteObject = 0x100b,
  MtpSendObjectInfo = 0x100c,
  MtpSendObject = 0x100d,
  MtpGetDevicePropDesc = 0x1014,
  MtpGetDevicePropValue = 0x1015,
  MtpGetPartialObject = 0x101b,
  MtpGetObjectPropsSupported = 0x9801,
  MtpGetObjectPropDesc = 0x9802,
  MtpGetObjectPropValue = 0x9803,
  MtpGetObjectPropList = 0x9805,

  MtpObjectAdded = 0x4002,
  MtpObjectRemoved = 0x4003,
  MtpDeviceFriendlyName = 0xd402,
  MtpPropStorage = 0xdc01,
  MtpPropFormat = 0xdc02,
  MtpPropProtection = 0xdc03,
  MtpPropSize = 0xdc04,
  MtpPropAssociation = 0xdc05,
  MtpPropAssociationDescription = 0xdc06,
  MtpPropFileName = 0xdc07,
  MtpPropCreated = 0xdc08,
  MtpPropModified = 0xdc09,
  MtpPropParent = 0xdc0b,
  MtpPropPersistentId = 0xdc41,
  MtpPropName = 0xdc44,

  MtpTypeU16 = 0x0004,
  MtpTypeU32 = 0x0006,
  MtpTypeU64 = 0x0008,
  MtpTypeU128 = 0x000a,
  MtpTypeString = 0xffff
};

typedef struct {
  uint16_t Code;
  uint8_t MinParams, MaxParams;
} MTP_OPERATION;

static const MTP_OPERATION Operations[] = {
  { MtpGetDeviceInfo, 0, 0 }, { MtpOpenSession, 1, 1 },
  { MtpCloseSession, 0, 0 }, { MtpGetStorageIds, 0, 0 },
  { MtpGetStorageInfo, 1, 1 }, { MtpGetNumObjects, 1, 3 },
  { MtpGetObjectHandles, 1, 3 }, { MtpGetObjectInfo, 1, 1 },
  { MtpGetObject, 1, 1 }, { MtpDeleteObject, 1, 2 },
  { MtpSendObjectInfo, 0, 2 }, { MtpSendObject, 0, 0 },
  { MtpGetDevicePropDesc, 1, 1 }, { MtpGetDevicePropValue, 1, 1 },
  { MtpGetPartialObject, 3, 3 }, { MtpGetObjectPropsSupported, 1, 1 },
  { MtpGetObjectPropDesc, 2, 2 }, { MtpGetObjectPropValue, 2, 2 },
  { MtpGetObjectPropList, 3, 5 }
};

typedef struct {
  uint16_t Code, Type;
} MTP_PROPERTY;

static const MTP_PROPERTY Properties[] = {
  { MtpPropStorage, MtpTypeU32 },
  { MtpPropFormat, MtpTypeU16 },
  { MtpPropProtection, MtpTypeU16 },
  { MtpPropSize, MtpTypeU64 },
  { MtpPropAssociation, MtpTypeU16 },
  { MtpPropAssociationDescription, MtpTypeU32 },
  { MtpPropFileName, MtpTypeString },
  { MtpPropCreated, MtpTypeString },
  { MtpPropModified, MtpTypeString },
  { MtpPropParent, MtpTypeU32 },
  { MtpPropPersistentId, MtpTypeU128 },
  { MtpPropName, MtpTypeString }
};

#define MTP_COUNT(Array) (sizeof(Array) / sizeof((Array)[0]))

static uint16_t
MtpGet16(const uint8_t *Data)
{
  return (uint16_t)(Data[0] | (uint16_t)Data[1] << 8);
}

static uint32_t
MtpGet32(const uint8_t *Data)
{
  return MtpGet16(Data) | (uint32_t)MtpGet16(Data + 2) << 16;
}

static void
MtpPut16(uint8_t *Data, uint16_t Value)
{
  Data[0] = (uint8_t)Value;
  Data[1] = (uint8_t)(Value >> 8);
}

static void
MtpPut32(uint8_t *Data, uint32_t Value)
{
  MtpPut16(Data, (uint16_t)Value);
  MtpPut16(Data + 2, (uint16_t)(Value >> 16));
}

static void
MtpPutHeader(uint8_t *Data, uint32_t Length, uint16_t Type, uint16_t Code, uint32_t Id)
{
  MtpPut32(Data, Length);
  MtpPut16(Data + 4, Type);
  MtpPut16(Data + 6, Code);
  MtpPut32(Data + 8, Id);
}

static bool
MtpCancelled(const MTK_MTP_CORE *Core)
{
  return Core->Transport.IsCancelled != NULL &&
         Core->Transport.IsCancelled(Core->Transport.Context, Core->Transaction);
}

static void
MtpSetActive(MTK_MTP_CORE *Core, bool Active)
{
  if (Core->Active != Active) {
    Core->Active = Active;
    if (Core->Transport.TransactionChanged != NULL) {
      Core->Transport.TransactionChanged(Core->Transport.Context, Core->Transaction, Active);
    }
  }
}

static MTK_MTP_RESULT
MtpSendChunk(MTK_MTP_CORE *Core, const uint8_t *Data, size_t Length, bool End)
{
  if (MtpCancelled(Core)) {
    return MtkMtpCancelled;
  }
  if (Core->Transport.Send(Core->Transport.Context, Data, Length, End)) {
    return MtkMtpOk;
  }
  return MtpCancelled(Core) ? MtkMtpCancelled : MtkMtpTransportError;
}

static MTK_MTP_RESULT
MtpReplyParams(MTK_MTP_CORE *Core, MTK_MTP_RESPONSE Code,
               const uint32_t *Params, uint8_t Count)
{
  uint8_t response[MtpHeaderBytes + 3 * sizeof(uint32_t)];
  uint32_t length = MtpHeaderBytes + (uint32_t)Count * 4U;
  MTK_MTP_RESULT result;

  if (((uint32_t)Code & UINT32_C(0xfffff000)) != 0x2000 &&
      ((uint32_t)Code & UINT32_C(0xfffff000)) != 0xa000) {
    Code = MtkMtpRcGeneralError;
  }
  MtpPutHeader(response, length, MtpResponse, (uint16_t)Code, Core->Transaction);
  for (uint8_t i = 0; i < Count; ++i) {
    MtpPut32(response + MtpHeaderBytes + (size_t)i * 4U, Params[i]);
  }
  result = MtpSendChunk(Core, response, length, true);
  if (result == MtkMtpOk) {
    MtpSetActive(Core, false);
  }
  return result;
}

static MTK_MTP_RESULT
MtpReply(MTK_MTP_CORE *Core, MTK_MTP_RESPONSE Code)
{
  return MtpReplyParams(Core, Code, NULL, 0);
}

static void
MtpNotify(MTK_MTP_CORE *Core, uint16_t Code, uint32_t Handle)
{
  if (Core->Transport.SendEvent != NULL) {
    uint8_t event[MtpHeaderBytes + sizeof(uint32_t)];

    MtpPutHeader(event, sizeof(event), MtpEvent, Code, Core->Transaction);
    MtpPut32(event + MtpHeaderBytes, Handle);
    (void)Core->Transport.SendEvent(Core->Transport.Context, event, sizeof(event));
  }
}

typedef enum { MtpBuffered, MtpMeasure, MtpStream } MTP_WRITE_MODE;

typedef struct {
  MTK_MTP_CORE *Core;
  MTP_WRITE_MODE Mode;
  MTK_MTP_RESULT Result;
  uint32_t Size, Limit;
  size_t Used;
  bool Sent;
} MTP_WRITER;

static void
MtpWriterInit(MTP_WRITER *Writer, MTK_MTP_CORE *Core, MTP_WRITE_MODE Mode, uint32_t Limit)
{
  *Writer = (MTP_WRITER){
    .Core = Core, .Mode = Mode, .Result = MtkMtpOk, .Limit = Limit,
    .Used = MtpHeaderBytes
  };
  if (Mode == MtpStream) {
    MtpPutHeader(Core->Buffer, Limit + MtpHeaderBytes, MtpData,
                 Core->Operation, Core->Transaction);
  }
}

static void
MtpWrite(MTP_WRITER *Writer, const uint8_t *Data, size_t Length)
{
  if (Writer->Result != MtkMtpOk) {
    return;
  }
  if (Length > Writer->Limit - Writer->Size) {
    Writer->Result = MtkMtpInvalid;
    return;
  }

  Writer->Size += (uint32_t)Length;
  if (Writer->Mode == MtpMeasure) {
    return;
  }

  while (Length != 0) {
    size_t count;

    /* Keep a full final buffer queued so End terminates it exactly once. */
    if (Writer->Used == MTK_MTP_IO_BYTES) {
      Writer->Result = MtpSendChunk(Writer->Core, Writer->Core->Buffer,
                                    MTK_MTP_IO_BYTES, false);
      if (Writer->Result != MtkMtpOk) {
        return;
      }
      Writer->Sent = true;
      Writer->Used = 0;
    }
    count = MTK_MTP_IO_BYTES - Writer->Used;
    if (count > Length) {
      count = Length;
    }
    memcpy(Writer->Core->Buffer + Writer->Used, Data, count);
    Writer->Used += count;
    Data += count;
    Length -= count;
  }
}

static void
MtpWrite8(MTP_WRITER *Writer, uint8_t Value)
{
  MtpWrite(Writer, &Value, 1);
}

static void
MtpWrite16(MTP_WRITER *Writer, uint16_t Value)
{
  uint8_t bytes[2];

  MtpPut16(bytes, Value);
  MtpWrite(Writer, bytes, sizeof(bytes));
}

static void
MtpWrite32(MTP_WRITER *Writer, uint32_t Value)
{
  uint8_t bytes[4];

  MtpPut32(bytes, Value);
  MtpWrite(Writer, bytes, sizeof(bytes));
}

static void
MtpWrite64(MTP_WRITER *Writer, uint64_t Value)
{
  MtpWrite32(Writer, (uint32_t)Value);
  MtpWrite32(Writer, (uint32_t)(Value >> 32));
}

static void
MtpWriteString(MTP_WRITER *Writer, const MTK_MTP_STRING *Value)
{
  if (Value->Length == 0) {
    MtpWrite8(Writer, 0);
    return;
  }
  MtpWrite8(Writer, (uint8_t)(Value->Length + 1U));
  for (uint16_t i = 0; i < Value->Length; ++i) {
    MtpWrite16(Writer, Value->Text[i]);
  }
  MtpWrite16(Writer, 0);
}

static void
MtpWriteAscii(MTP_WRITER *Writer, const char *Value)
{
  size_t length = strlen(Value);

  if (length == 0) {
    MtpWrite8(Writer, 0);
    return;
  }
  MtpWrite8(Writer, (uint8_t)(length + 1));
  for (size_t i = 0; i < length; ++i) {
    MtpWrite16(Writer, (uint8_t)Value[i]);
  }
  MtpWrite16(Writer, 0);
}

static MTK_MTP_RESULT
MtpFinishWriter(MTP_WRITER *Writer, MTK_MTP_RESPONSE Code)
{
  MTK_MTP_CORE *core = Writer->Core;
  MTK_MTP_RESULT result;

  if (Writer->Result == MtkMtpCancelled || Writer->Result == MtkMtpTransportError) {
    return Writer->Result;
  }
  if (Writer->Result != MtkMtpOk ||
      (Writer->Mode == MtpStream && Writer->Size != Writer->Limit &&
       Code == MtkMtpRcOk)) {
    Code = MtkMtpRcGeneralError;
  }
  if (Code != MtkMtpRcOk) {
    /* Once part of a declared data container is sent, the only recovery is
     * pipe/transport reset. An error response would look like file bytes. */
    return Writer->Sent ? MtkMtpTransportError : MtpReply(core, Code);
  }
  if (Writer->Mode == MtpBuffered) {
    MtpPutHeader(core->Buffer, Writer->Size + MtpHeaderBytes, MtpData,
                 core->Operation, core->Transaction);
  }
  result = MtpSendChunk(core, core->Buffer, Writer->Used, true);
  return result == MtkMtpOk ? MtpReply(core, MtkMtpRcOk) : result;
}

static bool
MtpValidHandle(uint32_t Handle)
{
  return Handle != 0 && Handle != MTK_MTP_ROOT;
}

static bool
MtpKnownFormat(uint32_t Format)
{
  return Format == MTK_MTP_FORMAT_FILE || Format == MTK_MTP_FORMAT_FOLDER;
}

static bool
MtpValidString(const MTK_MTP_STRING *String)
{
  if (String->Length > MTK_MTP_MAX_STRING) {
    return false;
  }
  for (uint16_t i = 0; i < String->Length; ++i) {
    uint16_t c = String->Text[i];

    if (c == 0 || (c >= 0xdc00 && c <= 0xdfff)) {
      return false;
    }
    if (c >= 0xd800 && c <= 0xdbff) {
      if (++i == String->Length || String->Text[i] < 0xdc00 ||
          String->Text[i] > 0xdfff) {
        return false;
      }
    }
  }
  return true;
}

static bool
MtpLeafName(const MTK_MTP_STRING *Name)
{
  if (!MtpValidString(Name) || Name->Length == 0 ||
      Name->Text[Name->Length - 1] == '.' || Name->Text[Name->Length - 1] == ' ') {
    return false;
  }
  for (uint16_t i = 0; i < Name->Length; ++i) {
    uint16_t c = Name->Text[i];

    switch (c) {
      case '"': case '*': case '/': case ':': case '<':
      case '>': case '?': case '\\': case '|':
        return false;
      default:
        if (c < 0x20) {
          return false;
        }
        break;
    }
  }
  return true;
}

static bool
MtpValidObject(const MTK_MTP_OBJECT *Object)
{
  return MtpValidHandle(Object->Handle) && Object->Parent != MTK_MTP_ROOT &&
         Object->Parent != Object->Handle && MtpKnownFormat(Object->Format) &&
         MtpLeafName(&Object->Name) && MtpValidString(&Object->Created) &&
         MtpValidString(&Object->Modified);
}

static MTK_MTP_RESPONSE
MtpLookup(MTK_MTP_CORE *Core, uint32_t Handle, MTK_MTP_OBJECT *Object)
{
  MTK_MTP_RESPONSE status;

  if (!MtpValidHandle(Handle)) {
    return MtkMtpRcInvalidHandle;
  }
  memset(Object, 0, sizeof(*Object));
  status = Core->Store.Lookup(Core->Store.Context, Handle, Object);
  if (status == MtkMtpRcOk &&
      (Object->Handle != Handle || !MtpValidObject(Object))) {
    return MtkMtpRcGeneralError;
  }
  return status;
}

static MTK_MTP_RESPONSE
MtpCheckParent(MTK_MTP_CORE *Core, uint32_t Parent)
{
  MTK_MTP_OBJECT object;
  MTK_MTP_RESPONSE status;

  if (!MtpValidHandle(Parent)) {
    return MtkMtpRcOk;
  }
  status = MtpLookup(Core, Parent, &object);
  if (status == MtkMtpRcOk && object.Format != MTK_MTP_FORMAT_FOLDER) {
    return MtkMtpRcInvalidParent;
  }
  return status;
}

static MTK_MTP_RESPONSE
MtpListAt(MTK_MTP_CORE *Core, uint64_t Cookie, uint32_t Index,
          uint32_t Parent, uint16_t Format, MTK_MTP_OBJECT *Object)
{
  MTK_MTP_RESPONSE status;

  memset(Object, 0, sizeof(*Object));
  status = Core->Store.ListAt(Core->Store.Context, Cookie, Index, Object);
  if (status == MtkMtpRcOk &&
      (!MtpValidObject(Object) || (Format != 0 && Format != Object->Format) ||
       (Parent != 0 && Object->Parent != (Parent == MTK_MTP_ROOT ? 0 : Parent)))) {
    return MtkMtpRcGeneralError;
  }
  return status;
}

static bool
MtpEnabled(const MTK_MTP_CORE *Core, uint16_t Operation)
{
  switch (Operation) {
    case MtpSendObjectInfo:
    case MtpSendObject:
      return Core->Store.BeginUpload != NULL;
    case MtpDeleteObject:
      return Core->Store.Delete != NULL;
    default:
      return true;
  }
}

static MTK_MTP_RESULT
MtpDeviceInfo(MTK_MTP_CORE *Core)
{
  MTP_WRITER writer;
  uint32_t count = 0;
  bool added = Core->Transport.SendEvent != NULL && MtpEnabled(Core, MtpSendObject);
  bool removed = Core->Transport.SendEvent != NULL && MtpEnabled(Core, MtpDeleteObject);

  MtpWriterInit(&writer, Core, MtpBuffered, MTK_MTP_IO_BYTES - MtpHeaderBytes);
  MtpWrite16(&writer, 100); /* PTP 1.0 */
  MtpWrite32(&writer, 6);   /* Microsoft MTP extension */
  MtpWrite16(&writer, 100);
  MtpWriteAscii(&writer, "microsoft.com: 1.0;");
  MtpWrite16(&writer, 0);   /* Standard functional mode */
  for (size_t i = 0; i < MTP_COUNT(Operations); ++i) {
    if (MtpEnabled(Core, Operations[i].Code)) {
      ++count;
    }
  }
  MtpWrite32(&writer, count);
  for (size_t i = 0; i < MTP_COUNT(Operations); ++i) {
    if (MtpEnabled(Core, Operations[i].Code)) {
      MtpWrite16(&writer, Operations[i].Code);
    }
  }
  MtpWrite32(&writer, (uint32_t)added + (uint32_t)removed);
  if (added) {
    MtpWrite16(&writer, MtpObjectAdded);
  }
  if (removed) {
    MtpWrite16(&writer, MtpObjectRemoved);
  }
  MtpWrite32(&writer, 1);
  MtpWrite16(&writer, MtpDeviceFriendlyName);
  MtpWrite32(&writer, 0); /* Capture formats */
  MtpWrite32(&writer, 2); /* Playback formats */
  MtpWrite16(&writer, MTK_MTP_FORMAT_FILE);
  MtpWrite16(&writer, MTK_MTP_FORMAT_FOLDER);
  MtpWriteAscii(&writer, Core->Identity.Manufacturer);
  MtpWriteAscii(&writer, Core->Identity.Model);
  MtpWriteAscii(&writer, Core->Identity.DeviceVersion);
  MtpWriteAscii(&writer, Core->Identity.Serial);
  return MtpFinishWriter(&writer, MtkMtpRcOk);
}

static MTK_MTP_RESULT
MtpDeviceProperty(MTK_MTP_CORE *Core)
{
  MTP_WRITER writer;

  if (Core->Params[0] != MtpDeviceFriendlyName) {
    return MtpReply(Core, MtkMtpRcDevicePropNotSupported);
  }
  MtpWriterInit(&writer, Core, MtpBuffered, MTK_MTP_IO_BYTES - MtpHeaderBytes);
  if (Core->Operation == MtpGetDevicePropDesc) {
    MtpWrite16(&writer, MtpDeviceFriendlyName);
    MtpWrite16(&writer, MtpTypeString);
    MtpWrite8(&writer, 0);
    MtpWriteAscii(&writer, Core->Identity.FriendlyName); /* Factory default */
  }
  MtpWriteAscii(&writer, Core->Identity.FriendlyName);
  if (Core->Operation == MtpGetDevicePropDesc) {
    MtpWrite8(&writer, 0); /* No form */
  }
  return MtpFinishWriter(&writer, MtkMtpRcOk);
}

static MTK_MTP_RESULT
MtpStorage(MTK_MTP_CORE *Core)
{
  MTK_MTP_STORAGE storage = {0};
  MTK_MTP_RESPONSE status;
  MTP_WRITER writer;

  if (Core->Operation == MtpGetStorageInfo && Core->Params[0] != MTK_MTP_STORAGE_ID) {
    return MtpReply(Core, MtkMtpRcInvalidStorage);
  }
  status = Core->Store.GetStorage(Core->Store.Context, &storage);
  MtpWriterInit(&writer, Core, MtpBuffered, MTK_MTP_IO_BYTES - MtpHeaderBytes);
  if (Core->Operation == MtpGetStorageIds) {
    if (status == MtkMtpRcStoreNotAvailable) {
      MtpWrite32(&writer, 0);
      return MtpFinishWriter(&writer, MtkMtpRcOk);
    }
    MtpWrite32(&writer, 1);
    MtpWrite32(&writer, MTK_MTP_STORAGE_ID);
  } else if (status == MtkMtpRcOk) {
    uint16_t access = 0; /* Read/write */

    if (storage.ReadOnly || !MtpEnabled(Core, MtpSendObject)) {
      access = !storage.ReadOnly && MtpEnabled(Core, MtpDeleteObject) ? 2 : 1;
    }
    MtpWrite16(&writer, 3); /* Fixed RAM */
    MtpWrite16(&writer, 2); /* Generic hierarchical filesystem */
    MtpWrite16(&writer, access);
    MtpWrite64(&writer, storage.Capacity);
    MtpWrite64(&writer, storage.FreeBytes);
    MtpWrite32(&writer, storage.FreeObjects);
    MtpWriteAscii(&writer, Core->Identity.StorageDescription);
    MtpWriteAscii(&writer, Core->Identity.VolumeLabel);
  }
  return MtpFinishWriter(&writer, status);
}

static MTK_MTP_RESULT
MtpObjectHandles(MTK_MTP_CORE *Core)
{
  const uint32_t *params = Core->Params;
  MTK_MTP_RESPONSE status;
  MTP_WRITER writer;
  MTK_MTP_OBJECT object;
  uint64_t cookie = 0;
  uint32_t count = 0;

  if (params[0] != MTK_MTP_STORAGE_ID && params[0] != UINT32_MAX) {
    return MtpReply(Core, MtkMtpRcInvalidStorage);
  }
  if (params[1] != 0 && !MtpKnownFormat(params[1])) {
    return MtpReply(Core, MtkMtpRcInvalidFormat);
  }
  status = MtpCheckParent(Core, params[2]);
  if (status == MtkMtpRcOk) {
    status = Core->Store.ListOpen(Core->Store.Context, params[2], (uint16_t)params[1],
                                  &cookie, &count);
  }
  if (status != MtkMtpRcOk) {
    return MtpReply(Core, status);
  }
  if (Core->Operation == MtpGetNumObjects || count > (MTK_MTP_MAX_FILE - 4U) / 4U) {
    Core->Store.ListClose(Core->Store.Context, cookie);
    if (Core->Operation == MtpGetNumObjects) {
      return MtpReplyParams(Core, MtkMtpRcOk, &count, 1);
    }
    return MtpReply(Core, MtkMtpRcObjectTooLarge);
  }
  MtpWriterInit(&writer, Core, MtpStream, 4U + count * 4U);
  MtpWrite32(&writer, count);
  for (uint32_t i = 0; i < count && writer.Result == MtkMtpOk; ++i) {
    if (MtpCancelled(Core)) {
      writer.Result = MtkMtpCancelled;
      break;
    }
    status = MtpListAt(Core, cookie, i, params[2], (uint16_t)params[1], &object);
    if (status != MtkMtpRcOk) {
      break;
    }
    MtpWrite32(&writer, object.Handle);
  }
  Core->Store.ListClose(Core->Store.Context, cookie);
  return MtpFinishWriter(&writer, status);
}

static uint64_t
MtpObjectSize(const MTK_MTP_OBJECT *Object)
{
  return Object->Format == MTK_MTP_FORMAT_FOLDER ? 0 : Object->Size;
}

static uint16_t
MtpAssociationType(const MTK_MTP_OBJECT *Object)
{
  return Object->Format == MTK_MTP_FORMAT_FOLDER ? 1 : 0;
}

static MTK_MTP_RESULT
MtpObjectInfo(MTK_MTP_CORE *Core)
{
  MTK_MTP_OBJECT object;
  MTK_MTP_RESPONSE status = MtpLookup(Core, Core->Params[0], &object);
  MTP_WRITER writer;
  uint64_t size;
  uint8_t fixed[MtpObjectInfoBytes] = {0};

  if (status != MtkMtpRcOk) {
    return MtpReply(Core, status);
  }
  size = MtpObjectSize(&object);
  MtpPut32(fixed, MTK_MTP_STORAGE_ID);
  MtpPut16(fixed + 4, object.Format);
  MtpPut16(fixed + 6, object.ReadOnly ? 1 : 0);
  MtpPut32(fixed + 8, size > UINT32_MAX ? UINT32_MAX : (uint32_t)size);
  MtpPut32(fixed + 38, object.Parent);
  MtpPut16(fixed + 42, MtpAssociationType(&object));
  /* Thumbnail, image dimensions, association description and sequence are 0. */
  MtpWriterInit(&writer, Core, MtpBuffered, MTK_MTP_IO_BYTES - MtpHeaderBytes);
  MtpWrite(&writer, fixed, sizeof(fixed));
  MtpWriteString(&writer, &object.Name);
  MtpWriteString(&writer, &object.Created);
  MtpWriteString(&writer, &object.Modified);
  MtpWrite8(&writer, 0); /* Keywords */
  return MtpFinishWriter(&writer, MtkMtpRcOk);
}

static const MTP_PROPERTY *
MtpFindProperty(uint32_t Code)
{
  for (size_t i = 0; i < MTP_COUNT(Properties); ++i) {
    if (Properties[i].Code == Code) {
      return &Properties[i];
    }
  }
  return NULL;
}

static void
MtpPropertyValue(MTP_WRITER *Writer, const MTK_MTP_OBJECT *Object, uint16_t Code)
{
  switch (Code) {
    case MtpPropStorage: MtpWrite32(Writer, MTK_MTP_STORAGE_ID); break;
    case MtpPropFormat: MtpWrite16(Writer, Object->Format); break;
    case MtpPropProtection: MtpWrite16(Writer, Object->ReadOnly ? 1 : 0); break;
    case MtpPropSize: MtpWrite64(Writer, MtpObjectSize(Object)); break;
    case MtpPropAssociation: MtpWrite16(Writer, MtpAssociationType(Object)); break;
    case MtpPropAssociationDescription: MtpWrite32(Writer, 0); break;
    case MtpPropFileName:
    case MtpPropName: MtpWriteString(Writer, &Object->Name); break;
    case MtpPropCreated: MtpWriteString(Writer, &Object->Created); break;
    case MtpPropModified: MtpWriteString(Writer, &Object->Modified); break;
    case MtpPropParent: MtpWrite32(Writer, Object->Parent); break;
    case MtpPropPersistentId: MtpWrite(Writer, Object->PersistentId, 16); break;
  }
}

static MTK_MTP_RESULT
MtpObjectProperty(MTK_MTP_CORE *Core)
{
  const uint32_t *params = Core->Params;
  MTK_MTP_OBJECT object = {0};
  const MTP_PROPERTY *property;
  MTK_MTP_RESPONSE status;
  MTP_WRITER writer;

  MtpWriterInit(&writer, Core, MtpBuffered, MTK_MTP_IO_BYTES - MtpHeaderBytes);
  if (Core->Operation == MtpGetObjectPropsSupported) {
    if (params[0] != 0 && !MtpKnownFormat(params[0])) {
      return MtpReply(Core, MtkMtpRcInvalidFormat);
    }
    MtpWrite32(&writer, MTP_COUNT(Properties));
    for (size_t i = 0; i < MTP_COUNT(Properties); ++i) {
      MtpWrite16(&writer, Properties[i].Code);
    }
  } else if (Core->Operation == MtpGetObjectPropDesc) {
    property = MtpFindProperty(params[0]);
    if (property == NULL) {
      return MtpReply(Core, MtkMtpRcObjectPropNotSupported);
    }
    if (!MtpKnownFormat(params[1])) {
      return MtpReply(Core, MtkMtpRcInvalidFormat);
    }
    object.Format = (uint16_t)params[1];
    MtpWrite16(&writer, property->Code);
    MtpWrite16(&writer, property->Type);
    MtpWrite8(&writer, 0); /* Read-only after creation */
    MtpPropertyValue(&writer, &object, property->Code); /* DefaultValue */
    MtpWrite32(&writer, 0); /* No property group */
    MtpWrite8(&writer, (property->Code == MtpPropCreated ||
                        property->Code == MtpPropModified) ? 3 : 0);
  } else {
    property = MtpFindProperty(params[1]);
    if (property == NULL) {
      return MtpReply(Core, MtkMtpRcObjectPropNotSupported);
    }
    status = MtpLookup(Core, params[0], &object);
    if (status != MtkMtpRcOk) {
      return MtpReply(Core, status);
    }
    MtpPropertyValue(&writer, &object, property->Code);
  }
  return MtpFinishWriter(&writer, MtkMtpRcOk);
}

typedef struct {
  const MTP_PROPERTY *Property;
  MTK_MTP_OBJECT Head;
  uint64_t Cookie;
  uint32_t Parent, Count;
  uint16_t Format;
  bool HaveHead;
} MTP_PROP_LIST;

static void
MtpWriteObjectProperties(MTP_WRITER *Writer, const MTP_PROP_LIST *List,
                         const MTK_MTP_OBJECT *Object)
{
  const MTP_PROPERTY *property = List->Property;
  size_t count = 1;

  if (property == NULL) {
    property = Properties;
    count = MTP_COUNT(Properties);
  }
  for (size_t i = 0; i < count; ++i) {
    MtpWrite32(Writer, Object->Handle);
    MtpWrite16(Writer, property[i].Code);
    MtpWrite16(Writer, property[i].Type);
    MtpPropertyValue(Writer, Object, property[i].Code);
  }
}

static MTK_MTP_RESPONSE
MtpWritePropList(MTP_WRITER *Writer, const MTP_PROP_LIST *List, uint32_t Elements)
{
  MTK_MTP_OBJECT object;

  MtpWrite32(Writer, Elements);
  if (List->HaveHead) {
    MtpWriteObjectProperties(Writer, List, &List->Head);
  }
  for (uint32_t i = 0; i < List->Count && Writer->Result == MtkMtpOk; ++i) {
    MTK_MTP_RESPONSE status;

    if (MtpCancelled(Writer->Core)) {
      Writer->Result = MtkMtpCancelled;
      break;
    }
    status = MtpListAt(Writer->Core, List->Cookie, i, List->Parent, List->Format, &object);
    if (status != MtkMtpRcOk) {
      return status;
    }
    MtpWriteObjectProperties(Writer, List, &object);
  }
  return MtkMtpRcOk;
}

static MTK_MTP_RESULT
MtpObjectPropList(MTK_MTP_CORE *Core)
{
  const uint32_t *params = Core->Params;
  uint32_t handle = params[0], depth = params[4];
  bool enumerate = false;
  MTP_PROP_LIST list = {0};
  MTK_MTP_RESPONSE status;
  MTP_WRITER writer;
  uint64_t entries;

  if (params[1] != 0 && !MtpKnownFormat(params[1])) {
    return MtpReply(Core, MtkMtpRcInvalidFormat);
  }
  list.Format = (uint16_t)params[1];
  if (params[2] == 0) {
    return MtpReply(Core, params[3] == 0 ? MtkMtpRcParameterNotSupported :
                    MtkMtpRcGroupNotSupported);
  }
  if (params[2] != UINT32_MAX) {
    list.Property = MtpFindProperty(params[2]);
    if (list.Property == NULL) {
      return MtpReply(Core, MtkMtpRcObjectPropNotSupported);
    }
  }

  if (handle == MTK_MTP_ROOT || (handle == 0 && depth == UINT32_MAX)) {
    enumerate = true; /* All objects */
  } else if (depth > 1) {
    return MtpReply(Core, MtkMtpRcDepthNotSupported);
  } else if (handle == 0) {
    enumerate = depth == 1;
    list.Parent = MTK_MTP_ROOT;
  } else {
    status = MtpLookup(Core, handle, &list.Head);
    if (status != MtkMtpRcOk) {
      return MtpReply(Core, status);
    }
    list.HaveHead = list.Format == 0 || list.Format == list.Head.Format;
    enumerate = depth == 1 && list.Head.Format == MTK_MTP_FORMAT_FOLDER;
    list.Parent = handle;
  }
  if (enumerate) {
    status = Core->Store.ListOpen(Core->Store.Context, list.Parent, list.Format,
                                  &list.Cookie, &list.Count);
    if (status != MtkMtpRcOk) {
      return MtpReply(Core, status);
    }
  }

  entries = (uint64_t)list.Count + (uint64_t)list.HaveHead;
  if (list.Property == NULL) {
    entries *= MTP_COUNT(Properties);
  }
  /* Even the smallest property entry needs 8 bytes plus a value. */
  if (entries > (MTK_MTP_MAX_FILE - 4U) / 9U) {
    status = MtkMtpRcObjectTooLarge;
    MtpWriterInit(&writer, Core, MtpBuffered, 0);
  } else {
    MtpWriterInit(&writer, Core, MtpMeasure, MTK_MTP_MAX_FILE);
    status = MtpWritePropList(&writer, &list, (uint32_t)entries);
    if (writer.Result == MtkMtpOk && status == MtkMtpRcOk) {
      MtpWriterInit(&writer, Core, MtpStream, writer.Size);
      status = MtpWritePropList(&writer, &list, (uint32_t)entries);
    } else if (writer.Result == MtkMtpInvalid) {
      writer.Result = MtkMtpOk;
      status = MtkMtpRcObjectTooLarge;
    }
  }
  if (enumerate) {
    Core->Store.ListClose(Core->Store.Context, list.Cookie);
  }
  return MtpFinishWriter(&writer, status);
}

static MTK_MTP_RESULT
MtpReadObject(MTK_MTP_CORE *Core)
{
  bool partial = Core->Operation == MtpGetPartialObject;
  MTK_MTP_OBJECT object;
  MTK_MTP_RESPONSE status = MtpLookup(Core, Core->Params[0], &object);
  MTK_MTP_RESULT result = MtkMtpOk;
  uint64_t cookie = 0, fileSize = 0, length;
  uint64_t offset = partial ? Core->Params[1] : 0;
  uint32_t remaining, actual;
  size_t used = MtpHeaderBytes;
  bool sent = false;

  if (status != MtkMtpRcOk) {
    return MtpReply(Core, status);
  }
  if (object.Format == MTK_MTP_FORMAT_FOLDER) {
    return MtpReply(Core, MtkMtpRcInvalidHandle);
  }
  if (MtpCancelled(Core)) {
    return MtkMtpCancelled;
  }
  status = Core->Store.ReadOpen(Core->Store.Context, object.Handle, &cookie, &fileSize);
  if (status != MtkMtpRcOk) {
    return MtpReply(Core, status);
  }

  length = fileSize > offset ? fileSize - offset : 0;
  if (partial && length > Core->Params[2]) {
    length = Core->Params[2];
  }
  if (length > MTK_MTP_MAX_FILE) {
    Core->Store.ReadClose(Core->Store.Context, cookie);
    return MtpReply(Core, MtkMtpRcObjectTooLarge);
  }
  actual = (uint32_t)length;
  remaining = actual;
  MtpPutHeader(Core->Buffer, actual + MtpHeaderBytes, MtpData,
               Core->Operation, Core->Transaction);
  do {
    size_t count = MTK_MTP_IO_BYTES - used;

    if (MtpCancelled(Core)) {
      result = MtkMtpCancelled;
      break;
    }
    if (count > remaining) {
      count = remaining;
    }
    if (count != 0) {
      status = Core->Store.ReadAt(Core->Store.Context, cookie, offset,
                                 Core->Buffer + used, count);
      if (status != MtkMtpRcOk) {
        break;
      }
    }
    remaining -= (uint32_t)count;
    result = MtpSendChunk(Core, Core->Buffer, used + count, remaining == 0);
    if (result != MtkMtpOk) {
      break;
    }
    sent = true;
    offset += count;
    used = 0;
  } while (remaining != 0);
  Core->Store.ReadClose(Core->Store.Context, cookie);

  if (result != MtkMtpOk) {
    return result;
  }
  if (MtpCancelled(Core)) {
    return MtkMtpCancelled;
  }
  if (status != MtkMtpRcOk) {
    return sent ? MtkMtpTransportError : MtpReply(Core, status);
  }
  return partial ? MtpReplyParams(Core, MtkMtpRcOk, &actual, 1) :
                   MtpReply(Core, MtkMtpRcOk);
}

static MTK_MTP_RESULT
MtpDelete(MTK_MTP_CORE *Core)
{
  MTK_MTP_OBJECT object;
  MTK_MTP_STORAGE storage = {0};
  MTK_MTP_RESPONSE status;
  MTK_MTP_RESULT result;

  /* Exported storage is never a target for an all-objects delete. */
  if (!MtpValidHandle(Core->Params[0])) {
    return MtpReply(Core, MtkMtpRcInvalidHandle);
  }
  status = MtpLookup(Core, Core->Params[0], &object);
  if (status != MtkMtpRcOk) {
    return MtpReply(Core, status);
  }
  if (Core->Params[1] != 0 && Core->Params[1] != object.Format) {
    return MtpReply(Core, MtkMtpRcInvalidFormat);
  }
  if (object.ReadOnly) {
    return MtpReply(Core, MtkMtpRcObjectWriteProtected);
  }
  status = Core->Store.GetStorage(Core->Store.Context, &storage);
  if (status != MtkMtpRcOk || storage.ReadOnly) {
    return MtpReply(Core, status == MtkMtpRcOk ? MtkMtpRcStoreReadOnly : status);
  }
  if (MtpCancelled(Core)) {
    return MtkMtpCancelled;
  }
  status = Core->Store.Delete(Core->Store.Context, object.Handle);
  result = MtpReply(Core, status);
  if (result == MtkMtpOk && status == MtkMtpRcOk) {
    MtpNotify(Core, MtpObjectRemoved, object.Handle);
  }
  return result;
}

static void
MtpForgetUpload(MTK_MTP_CORE *Core)
{
  Core->UploadPending = false;
  Core->EmptyUpload = false;
  Core->UploadCookie = 0;
  Core->PendingHandle = 0;
  Core->PendingSize = 0;
  Core->UploadWritten = 0;
}

static void
MtpAbortUpload(MTK_MTP_CORE *Core)
{
  if (Core->UploadPending) {
    Core->Store.AbortUpload(Core->Store.Context, Core->UploadCookie);
  }
  MtpForgetUpload(Core);
}

static bool
MtpParseString(const uint8_t **Data, const uint8_t *End, MTK_MTP_STRING *String)
{
  uint8_t count;

  if (*Data == End) {
    return false;
  }
  count = *(*Data)++;
  if (count == 0) {
    String->Length = 0;
    return true;
  }
  if ((size_t)(End - *Data) < (size_t)count * 2U) {
    return false;
  }

  String->Length = (uint16_t)(count - 1);
  for (uint16_t i = 0; i < String->Length; ++i) {
    String->Text[i] = MtpGet16(*Data);
    *Data += 2;
  }
  if (MtpGet16(*Data) != 0) {
    return false;
  }
  *Data += 2;
  return MtpValidString(String);
}

static MTK_MTP_RESULT
MtpFinishObjectInfo(MTK_MTP_CORE *Core)
{
  const uint8_t *data = Core->Buffer;
  const uint8_t *cursor = data + MtpObjectInfoBytes;
  const uint8_t *end = data + Core->BodyBytes;
  MTK_MTP_UPLOAD upload = {0};
  MTK_MTP_STRING keywords;
  MTK_MTP_STORAGE storage = {0};
  MTK_MTP_RESPONSE status;
  MTK_MTP_RESULT result;
  uint32_t params[3] = {MTK_MTP_STORAGE_ID, 0, 0};
  uint16_t association;

  upload.Format = MtpGet16(data + 4);
  upload.Size = MtpGet32(data + 8);
  association = MtpGet16(data + 42);
  if (!MtpKnownFormat(upload.Format)) {
    return MtpReply(Core, MtkMtpRcInvalidFormat);
  }
  if (upload.Size > MTK_MTP_MAX_FILE) {
    return MtpReply(Core, MtkMtpRcObjectTooLarge);
  }
  /* Source StorageID/Parent in the dataset cannot select a destination.
   * Once accepted, only the two operation parameters control placement. */
  upload.Parent = Core->Params[1] == MTK_MTP_ROOT ? 0 : Core->Params[1];
  if (MtpGet16(data + 6) != 0 ||
      (upload.Format == MTK_MTP_FORMAT_FOLDER && (upload.Size != 0 || association > 1)) ||
      (upload.Format == MTK_MTP_FORMAT_FILE && association != 0) ||
      !MtpParseString(&cursor, end, &upload.Name) ||
      !MtpParseString(&cursor, end, &upload.Created) ||
      !MtpParseString(&cursor, end, &upload.Modified) ||
      !MtpParseString(&cursor, end, &keywords) || cursor != end ||
      !MtpLeafName(&upload.Name)) {
    return MtpReply(Core, MtkMtpRcInvalidDataset);
  }

  status = MtpCheckParent(Core, upload.Parent);
  if (status == MtkMtpRcOk) {
    status = Core->Store.GetStorage(Core->Store.Context, &storage);
  }
  if (status != MtkMtpRcOk) {
    return MtpReply(Core, status);
  }
  if (storage.ReadOnly || upload.Size > storage.FreeBytes || storage.FreeObjects == 0) {
    return MtpReply(Core, storage.ReadOnly ? MtkMtpRcStoreReadOnly : MtkMtpRcStoreFull);
  }
  if (MtpCancelled(Core)) {
    return MtkMtpCancelled;
  }

  status = Core->Store.BeginUpload(Core->Store.Context, &upload,
                                   &Core->UploadCookie, &Core->PendingHandle);
  if (status != MtkMtpRcOk) {
    MtpForgetUpload(Core);
    return MtpReply(Core, status);
  }
  Core->UploadPending = true;
  Core->PendingSize = (uint32_t)upload.Size;
  if (!MtpValidHandle(Core->PendingHandle)) {
    MtpAbortUpload(Core);
    return MtpReply(Core, MtkMtpRcGeneralError);
  }
  params[1] = upload.Parent == 0 ? MTK_MTP_ROOT : upload.Parent;
  params[2] = Core->PendingHandle;
  if (upload.Size == 0) {
    /* The object is complete at SendObjectInfo. Accept one optional empty
     * SendObject from initiators that still send the data phase. */
    if (MtpCancelled(Core)) {
      return MtkMtpCancelled;
    }
    status = Core->Store.CommitUpload(Core->Store.Context, Core->UploadCookie);
    if (status != MtkMtpRcOk) {
      MtpAbortUpload(Core);
      return MtpReply(Core, status);
    }
    MtpForgetUpload(Core);
    Core->EmptyUpload = true;
  }

  result = MtpReplyParams(Core, MtkMtpRcOk, params, 3);
  if (result == MtkMtpOk && upload.Size == 0) {
    MtpNotify(Core, MtpObjectAdded, params[2]);
  }
  return result;
}

static MTK_MTP_RESULT
MtpFinishObjectData(MTK_MTP_CORE *Core)
{
  uint32_t handle = Core->PendingHandle;
  MTK_MTP_RESPONSE status;
  MTK_MTP_RESULT result;

  if (Core->EmptyUpload) {
    MtpForgetUpload(Core);
    return MtpReply(Core, MtkMtpRcOk);
  }
  if (Core->UploadWritten != Core->PendingSize) {
    return MtpReply(Core, MtkMtpRcIncompleteTransfer);
  }
  if (MtpCancelled(Core)) {
    return MtkMtpCancelled;
  }
  status = Core->Store.CommitUpload(Core->Store.Context, Core->UploadCookie);
  if (status != MtkMtpRcOk) {
    return MtpReply(Core, status);
  }
  MtpForgetUpload(Core);
  result = MtpReply(Core, MtkMtpRcOk);
  if (result == MtkMtpOk) {
    MtpNotify(Core, MtpObjectAdded, handle);
  }
  return result;
}

static MTK_MTP_RESPONSE
MtpCheckCommand(const MTK_MTP_CORE *Core)
{
  const MTP_OPERATION *operation = NULL;

  for (size_t i = 0; i < MTP_COUNT(Operations); ++i) {
    if (Operations[i].Code == Core->Operation) {
      operation = &Operations[i];
      break;
    }
  }
  if (operation == NULL || !MtpEnabled(Core, Core->Operation)) {
    return MtkMtpRcOperationNotSupported;
  }
  if (Core->ParamCount < operation->MinParams || Core->ParamCount > operation->MaxParams) {
    return MtkMtpRcInvalidParameter;
  }
  if (Core->Transaction == UINT32_MAX) {
    return MtkMtpRcInvalidTransaction;
  }
  switch (Core->Operation) {
    case MtpGetDeviceInfo:
    case MtpOpenSession:
    case MtpGetDevicePropDesc:
    case MtpGetDevicePropValue:
      return MtkMtpRcOk;
    default:
      if (Core->Session == 0) {
        return MtkMtpRcSessionNotOpen;
      }
      return Core->Transaction == 0 ? MtkMtpRcInvalidTransaction : MtkMtpRcOk;
  }
}

static MTK_MTP_RESULT
MtpRunCommand(MTK_MTP_CORE *Core)
{
  MTK_MTP_RESPONSE status = MtpCheckCommand(Core);
  MTK_MTP_RESULT result;

  if (MtpCancelled(Core)) {
    return MtkMtpCancelled;
  }
  if (Core->Operation != MtpSendObject) {
    MtpAbortUpload(Core);
  }

  /* A data-out initiator can send its data before reading a response. Drain
   * that matching, bounded frame even when the operation will be refused. */
  if (Core->Operation == MtpSendObjectInfo || Core->Operation == MtpSendObject) {
    if (status == MtkMtpRcOk) {
      if (Core->Operation == MtpSendObjectInfo && Core->Params[0] != 0 &&
          Core->Params[0] != MTK_MTP_STORAGE_ID) {
        status = MtkMtpRcInvalidStorage;
      } else if (Core->Operation == MtpSendObject && !Core->UploadPending &&
                 !Core->EmptyUpload) {
        status = MtkMtpRcNoValidObjectInfo;
      }
    }
    Core->AwaitingData = MtpData;
    Core->DiscardResponse = (uint16_t)status;
    return MtkMtpOk;
  }

  if (status != MtkMtpRcOk) {
    return MtpReply(Core, status);
  }
  switch (Core->Operation) {
    case MtpGetDeviceInfo:
      return MtpDeviceInfo(Core);
    case MtpOpenSession:
      if (Core->Session != 0) {
        return MtpReplyParams(Core, MtkMtpRcSessionAlreadyOpen, &Core->Session, 1);
      }
      if (Core->Params[0] == 0) {
        return MtpReply(Core, MtkMtpRcInvalidParameter);
      }
      result = MtpReply(Core, MtkMtpRcOk);
      if (result == MtkMtpOk) {
        Core->Session = Core->Params[0];
      }
      return result;
    case MtpCloseSession:
      result = MtpReply(Core, MtkMtpRcOk);
      if (result == MtkMtpOk) {
        Core->Session = 0;
      }
      return result;
    case MtpGetStorageIds:
    case MtpGetStorageInfo:
      return MtpStorage(Core);
    case MtpGetNumObjects:
    case MtpGetObjectHandles:
      return MtpObjectHandles(Core);
    case MtpGetObjectInfo:
      return MtpObjectInfo(Core);
    case MtpGetObject:
    case MtpGetPartialObject:
      return MtpReadObject(Core);
    case MtpDeleteObject:
      return MtpDelete(Core);
    case MtpGetDevicePropDesc:
    case MtpGetDevicePropValue:
      return MtpDeviceProperty(Core);
    case MtpGetObjectPropsSupported:
    case MtpGetObjectPropDesc:
    case MtpGetObjectPropValue:
      return MtpObjectProperty(Core);
    case MtpGetObjectPropList:
      return MtpObjectPropList(Core);
    default:
      return MtpReply(Core, MtkMtpRcOperationNotSupported);
  }
}

static void
MtpClearPacket(MTK_MTP_CORE *Core)
{
  Core->Used = 0;
  Core->HeaderUsed = 0;
  Core->Kind = 0;
  Core->BodyBytes = 0;
  Core->Remaining = 0;
}

static void
MtpDropTransaction(MTK_MTP_CORE *Core)
{
  MtpAbortUpload(Core);
  MtpClearPacket(Core);
  Core->AwaitingData = 0;
  Core->DiscardResponse = 0;
  MtpSetActive(Core, false);
  Core->Transaction = 0;
}

static bool
MtpAcceptHeader(MTK_MTP_CORE *Core, const uint8_t *Header)
{
  uint32_t length = MtpGet32(Header);
  uint16_t kind = MtpGet16(Header + 4);
  uint16_t code = MtpGet16(Header + 6);
  uint32_t id = MtpGet32(Header + 8);

  if (length < MtpHeaderBytes || length == UINT32_MAX) {
    return false;
  }
  Core->BodyBytes = length - MtpHeaderBytes;
  Core->Remaining = Core->BodyBytes;

  if (kind == MtpCommand) {
    if (Core->Active || Core->BodyBytes > sizeof(Core->Command) ||
        (Core->BodyBytes & 3U) != 0) {
      return false;
    }
    Core->Transaction = id;
    Core->Operation = code;
    Core->ParamCount = (uint8_t)(Core->BodyBytes / 4U);
    MtpSetActive(Core, true);
  } else if (kind == MtpData) {
    if (Core->AwaitingData != MtpData || code != Core->Operation || id != Core->Transaction) {
      return false;
    }
    if (Core->DiscardResponse == MtkMtpRcOk) {
      if (code == MtpSendObjectInfo &&
          (Core->BodyBytes < MtpObjectInfoBytes || Core->BodyBytes > sizeof(Core->Buffer))) {
        Core->DiscardResponse = MtkMtpRcInvalidDataset;
      } else if (code == MtpSendObject && Core->BodyBytes != Core->PendingSize) {
        Core->DiscardResponse = Core->BodyBytes > Core->PendingSize ?
                                MtkMtpRcStoreFull : MtkMtpRcIncompleteTransfer;
      }
    }
    Core->UploadWritten = 0;
  } else {
    return false;
  }
  Core->Kind = (uint8_t)kind;
  return true;
}

static void
MtpConsumePayload(MTK_MTP_CORE *Core, const uint8_t *Data, size_t Bytes)
{
  Core->Remaining -= (uint32_t)Bytes;
  if (Core->Kind == MtpCommand) {
    memcpy(Core->Command + Core->Used, Data, Bytes);
    Core->Used += (uint32_t)Bytes;
  } else if (Core->DiscardResponse == MtkMtpRcOk) {
    if (Core->Operation == MtpSendObjectInfo) {
      memcpy(Core->Buffer + Core->Used, Data, Bytes);
      Core->Used += (uint32_t)Bytes;
    } else {
      MTK_MTP_RESPONSE status = Core->Store.WriteUpload(Core->Store.Context,
                                                       Core->UploadCookie,
                                                       Core->UploadWritten, Data, Bytes);
      if (status == MtkMtpRcOk) {
        Core->UploadWritten += (uint32_t)Bytes;
      } else {
        Core->DiscardResponse = (uint16_t)status;
      }
    }
  }
}

static MTK_MTP_RESULT
MtpFinishPacket(MTK_MTP_CORE *Core)
{
  if (Core->Kind == MtpCommand) {
    memset(Core->Params, 0, sizeof(Core->Params));
    for (uint8_t i = 0; i < Core->ParamCount; ++i) {
      Core->Params[i] = MtpGet32(Core->Command + (size_t)i * 4U);
    }
    return MtpRunCommand(Core);
  }
  Core->AwaitingData = 0;
  if (Core->DiscardResponse != MtkMtpRcOk) {
    return MtpReply(Core, (MTK_MTP_RESPONSE)Core->DiscardResponse);
  }
  return Core->Operation == MtpSendObjectInfo ? MtpFinishObjectInfo(Core) :
                                                MtpFinishObjectData(Core);
}

static bool
MtpIdentityString(const char **Value, const char *Default)
{
  if (*Value == NULL) {
    *Value = Default;
  }
  for (size_t i = 0; i <= MTK_MTP_MAX_STRING; ++i) {
    uint8_t c = (uint8_t)(*Value)[i];

    if (c == 0) {
      return true;
    }
    if (c < 0x20 || c > 0x7e) {
      return false;
    }
  }
  return false;
}

MTK_MTP_RESULT
MtkMtpCoreInitialize(MTK_MTP_CORE *Core, const MTK_MTP_STORE *Store,
                     const MTK_MTP_TRANSPORT *Transport, const MTK_MTP_IDENTITY *Identity)
{
  MTK_MTP_IDENTITY identity = {0};
  bool upload;

  if (Core == NULL || Store == NULL || Transport == NULL || Transport->Send == NULL ||
      Store->GetStorage == NULL || Store->Lookup == NULL || Store->ListOpen == NULL ||
      Store->ListAt == NULL || Store->ListClose == NULL || Store->ReadOpen == NULL ||
      Store->ReadAt == NULL || Store->ReadClose == NULL) {
    return MtkMtpInvalid;
  }
  upload = Store->BeginUpload != NULL;
  if (upload != (Store->WriteUpload != NULL) || upload != (Store->CommitUpload != NULL) ||
      upload != (Store->AbortUpload != NULL)) {
    return MtkMtpInvalid;
  }

  if (Identity != NULL) {
    identity = *Identity;
  }
  if (!MtpIdentityString(&identity.Manufacturer, "Teclast") ||
      !MtpIdentityString(&identity.Model, "T70 Pro") ||
      !MtpIdentityString(&identity.DeviceVersion, "1.0") ||
      !MtpIdentityString(&identity.Serial, "") ||
      !MtpIdentityString(&identity.FriendlyName, "T70 Pro") ||
      !MtpIdentityString(&identity.StorageDescription, "Internal storage") ||
      !MtpIdentityString(&identity.VolumeLabel, "")) {
    return MtkMtpInvalid;
  }
  memset(Core, 0, sizeof(*Core));
  Core->Store = *Store;
  Core->Transport = *Transport;
  Core->Identity = identity;
  Core->Initialized = true;
  return MtkMtpOk;
}

enum {
  MtpInputStream = 1,
  MtpInputUsbOut = 2
};

static MTK_MTP_RESULT
MtpStartInput(MTK_MTP_CORE *Core, const uint8_t *Data, size_t Bytes, uint8_t Mode)
{
  if (Core == NULL || !Core->Initialized || (Bytes != 0 && Data == NULL)) {
    return MtkMtpInvalid;
  }
  if (Core->Faulted) {
    return MtkMtpProtocolError;
  }
  if (Core->InputMode != 0 && Core->InputMode != Mode) {
    return MtkMtpInvalid;
  }
  Core->InputMode = Mode;
  return MtkMtpOk;
}

static void
MtpLatchCancelStatus(MTK_MTP_CORE *Core)
{
  if (++Core->DeviceStatusGeneration == 0) {
    ++Core->DeviceStatusGeneration;
  }
  Core->CancelStatusPending = true;
}

static MTK_MTP_RESULT
MtpInputFailed(MTK_MTP_CORE *Core, MTK_MTP_RESULT Result)
{
  MtpDropTransaction(Core);
  if (Result == MtkMtpCancelled) {
    MtpLatchCancelStatus(Core);
  } else {
    Core->Faulted = true;
  }
  return Result;
}

static MTK_MTP_RESULT
MtpCompletePacket(MTK_MTP_CORE *Core)
{
  MTK_MTP_RESULT result = MtpFinishPacket(Core);

  if (result == MtkMtpOk) {
    MtpClearPacket(Core);
  }
  return result;
}

MTK_MTP_RESULT
MtkMtpCoreFeedUsbOut(MTK_MTP_CORE *Core, const uint8_t *Data, size_t Bytes)
{
  bool sealed = Bytes < MTK_MTP_IO_BYTES;
  bool splitHeader = false;
  MTK_MTP_RESULT result = MtpStartInput(Core, Data, Bytes, MtpInputUsbOut);

  if (result != MtkMtpOk) {
    return result;
  }
  if (Core->Active && MtpCancelled(Core)) {
    return MtpInputFailed(Core, MtkMtpCancelled);
  }
  if (Bytes > MTK_MTP_IO_BYTES) {
    return MtpInputFailed(Core, MtkMtpProtocolError);
  }

  if (Core->Kind == 0) {
    uint32_t length;

    if (Bytes < MtpHeaderBytes) {
      return MtpInputFailed(Core, MtkMtpProtocolError);
    }
    length = MtpGet32(Data);
    /* Appendix H permits a separate first transfer containing exactly the
     * DATA header. The matching operation and ID are checked below. */
    splitHeader = Bytes == MtpHeaderBytes && length > MtpHeaderBytes &&
                  MtpGet16(Data + 4) == MtpData;
    if (length < Bytes || (sealed && length != Bytes && !splitHeader) ||
        !MtpAcceptHeader(Core, Data)) {
      return MtpInputFailed(Core, MtkMtpProtocolError);
    }
    Data += MtpHeaderBytes;
    Bytes -= MtpHeaderBytes;
  } else if (Bytes > Core->Remaining || (sealed && Bytes != Core->Remaining)) {
    return MtpInputFailed(Core, MtkMtpProtocolError);
  }

  if (MtpCancelled(Core)) {
    return MtpInputFailed(Core, MtkMtpCancelled);
  }
  if (Bytes != 0) {
    MtpConsumePayload(Core, Data, Bytes);
  }
  /* A full read may leave an exact-length phase waiting for its ZLP. Keep
   * that phase pending so a nonzero next read faults before any commit. */
  if (!sealed || splitHeader) {
    return MtkMtpOk;
  }
  result = MtpCompletePacket(Core);
  return result == MtkMtpOk ? result : MtpInputFailed(Core, result);
}

MTK_MTP_RESULT
MtkMtpCoreFeed(MTK_MTP_CORE *Core, const uint8_t *Data, size_t Bytes)
{
  MTK_MTP_RESULT result = MtpStartInput(Core, Data, Bytes, MtpInputStream);

  if (result != MtkMtpOk) {
    return result;
  }

  while (Bytes != 0) {
    size_t count;

    if (Core->Active && MtpCancelled(Core)) {
      result = MtkMtpCancelled;
      break;
    }
    if (Core->Kind == 0) {
      count = MtpHeaderBytes - Core->HeaderUsed;
      if (count > Bytes) {
        count = Bytes;
      }
      memcpy(Core->Header + Core->HeaderUsed, Data, count);
      Core->HeaderUsed += (uint8_t)count;
      Data += count;
      Bytes -= count;
      if (Core->HeaderUsed != MtpHeaderBytes) {
        break;
      }
      if (!MtpAcceptHeader(Core, Core->Header)) {
        result = MtkMtpProtocolError;
        break;
      }
    }

    count = Bytes;
    if (count > Core->Remaining) {
      count = Core->Remaining;
    }
    if (count > MTK_MTP_IO_BYTES) {
      count = MTK_MTP_IO_BYTES;
    }
    if (MtpCancelled(Core)) {
      result = MtkMtpCancelled;
      break;
    }
    if (count != 0) {
      MtpConsumePayload(Core, Data, count);
      Data += count;
      Bytes -= count;
    }
    if (Core->Remaining == 0) {
      result = MtpCompletePacket(Core);
      if (result != MtkMtpOk) {
        break;
      }
    }
  }

  return result == MtkMtpOk ? result : MtpInputFailed(Core, result);
}

bool
MtkMtpCoreCancel(MTK_MTP_CORE *Core, uint32_t Transaction)
{
  if (Core == NULL || !Core->Initialized || !Core->Active ||
      Transaction != Core->Transaction) {
    return false;
  }
  MtpDropTransaction(Core);
  MtpLatchCancelStatus(Core);
  return true;
}

void
MtkMtpCoreReset(MTK_MTP_CORE *Core)
{
  if (Core != NULL && Core->Initialized) {
    MtpDropTransaction(Core);
    Core->Session = 0;
    Core->Faulted = false;
    Core->CancelStatusPending = false;
    Core->InputMode = 0;
  }
}

uint64_t
MtkMtpCorePeekDeviceStatus(const MTK_MTP_CORE *Core, uint8_t Out[4])
{
  uint16_t status = MtkMtpRcGeneralError;
  uint64_t token = 0;

  if (Core != NULL && Core->Initialized) {
    if (Core->CancelStatusPending) {
      status = MtkMtpRcTransactionCancelled;
      token = Core->DeviceStatusGeneration;
    } else if (!Core->Faulted) {
      status = Core->Active ? MtkMtpRcDeviceBusy : MtkMtpRcOk;
    }
  }
  MtpPut16(Out, 4);
  MtpPut16(Out + 2, status);
  return token;
}

bool
MtkMtpCoreAcknowledgeDeviceStatus(MTK_MTP_CORE *Core, uint64_t Token)
{
  if (Core == NULL || !Core->Initialized || Token == 0 ||
      !Core->CancelStatusPending || Token != Core->DeviceStatusGeneration) {
    return false;
  }
  Core->CancelStatusPending = false;
  return true;
}

void
MtkMtpCoreDeviceStatus(MTK_MTP_CORE *Core, uint8_t Out[4])
{
  (void)MtkMtpCorePeekDeviceStatus(Core, Out);
}
