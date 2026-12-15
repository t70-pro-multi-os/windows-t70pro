/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "MtpCore.h"

#include <string.h>
#ifdef MTK_MTP_TEST_PE
#define assert(condition) ((condition) ? (void)0 : __builtin_trap())
#define puts(message) ((void)(message))
#define main TestMain
#else
#include <assert.h>
#include <stdio.h>
#endif

enum {
  BulkHeader = 12,
  CommandType = 1,
  DataType = 2,
  ResponseType = 3,
  EventType = 4,
  DeviceInfo = 0x1001,
  OpenSession = 0x1002,
  CloseSession = 0x1003,
  StorageIds = 0x1004,
  StorageInfo = 0x1005,
  NumObjects = 0x1006,
  ObjectHandles = 0x1007,
  ObjectInfo = 0x1008,
  GetObject = 0x1009,
  DeleteObject = 0x100b,
  SendObjectInfo = 0x100c,
  SendObject = 0x100d,
  DevicePropDesc = 0x1014,
  DevicePropValue = 0x1015,
  PartialObject = 0x101b,
  PropsSupported = 0x9801,
  PropDesc = 0x9802,
  PropValue = 0x9803,
  PropList = 0x9805,
  TestFolder = 10,
  TestFile = 20,
  TestReadOnly = 21,
  FileBytes = 9000,
  UploadBytes = 10043,
  MaxObjects = 40
};

typedef struct {
  uint8_t Wire[65536];
  size_t WireBytes, Cursor, SendCalls;
  size_t EndAt[64], Containers;
  uint8_t Event[16];
  unsigned Events, BeginNotifications, EndNotifications;
  uint32_t PublishedId;
  bool PublishedActive;
  size_t FailSendAt, CancelSendAt;
  uint32_t CancelId;
  bool CancelFlag;
} TRANSPORT_FIXTURE;

typedef struct {
  MTK_MTP_OBJECT Objects[MaxObjects];
  uint32_t Snapshot[MaxObjects];
  uint32_t ObjectCount, SnapshotCount, NextHandle;
  bool ReadOnly, Missing, ListActive, ReadActive, StageActive;
  bool FailWrite, FailCommit, FailBegin, InvalidHandle;
  size_t FailReadAt, Reads, FailsListAt, ListCalls;
  uint32_t ReadHandle, StageHandle;
  MTK_MTP_UPLOAD StageDescription;
  uint8_t Stage[UploadBytes], PublishedFile[UploadBytes];
  size_t LargestWrite, StageSize;
  unsigned Opens, Closes, ReadOpens, ReadCloses, ListOpens, ListCloses;
  unsigned Commits, Aborts, Deletes, AbortsWhileActive;
} STORE_FIXTURE;

typedef struct {
  MTK_MTP_CORE Core;
  TRANSPORT_FIXTURE Transport;
  STORE_FIXTURE Store;
} FIXTURE;

typedef struct {
  const uint8_t *Body;
  size_t Size;
} DATASET;

static uint16_t
Get16(const uint8_t *Data)
{
  return (uint16_t)(Data[0] + 256U * Data[1]);
}

static uint32_t
Get32(const uint8_t *Data)
{
  return (uint32_t)Get16(Data) + (uint32_t)Get16(Data + 2) * UINT32_C(65536);
}

static uint64_t
Get64(const uint8_t *Data)
{
  return (uint64_t)Get32(Data) + (uint64_t)Get32(Data + 4) * UINT64_C(4294967296);
}

static void
Put16(uint8_t *Data, uint16_t Value)
{
  Data[0] = (uint8_t)Value;
  Data[1] = (uint8_t)(Value / 256U);
}

static void
Put32(uint8_t *Data, uint32_t Value)
{
  Put16(Data, (uint16_t)Value);
  Put16(Data + 2, (uint16_t)(Value / UINT32_C(65536)));
}

static void
MakeHeader(uint8_t *Header, unsigned Type, unsigned Code, uint32_t Id, uint32_t Size)
{
  Put32(Header, Size + BulkHeader);
  Put16(Header + 4, (uint16_t)Type);
  Put16(Header + 6, (uint16_t)Code);
  Put32(Header + 8, Id);
}

static uint8_t
FilePattern(uint64_t Offset)
{
  return (uint8_t)((Offset * 23U + 11U) ^ (Offset >> 4));
}

static void
Name(MTK_MTP_STRING *String, const char *Ascii)
{
  size_t length = strlen(Ascii);

  assert(length <= MTK_MTP_MAX_STRING);
  String->Length = (uint16_t)length;
  for (size_t i = 0; i < length; ++i) {
    String->Text[i] = (uint8_t)Ascii[i];
  }
}

static void
AddObject(STORE_FIXTURE *Store, uint32_t Handle, uint32_t Parent,
          uint16_t Format, uint64_t Size, const char *Leaf, bool ReadOnly)
{
  MTK_MTP_OBJECT *object;

  assert(Store->ObjectCount < MaxObjects);
  object = &Store->Objects[Store->ObjectCount++];
  memset(object, 0, sizeof(*object));
  object->Handle = Handle;
  object->Parent = Parent;
  object->Format = Format;
  object->Size = Size;
  object->ReadOnly = ReadOnly;
  Put32(object->PersistentId, Handle);
  object->PersistentId[15] = 0xc1;
  Name(&object->Name, Leaf);
  Name(&object->Created, "20260105T130442");
  Name(&object->Modified, "20260106T020100");
}

static MTK_MTP_OBJECT *
FindObject(STORE_FIXTURE *Store, uint32_t Handle)
{
  for (uint32_t i = 0; i < Store->ObjectCount; ++i) {
    if (Store->Objects[i].Handle == Handle) {
      return &Store->Objects[i];
    }
  }
  return NULL;
}

static MTK_MTP_RESPONSE
Storage(void *Context, MTK_MTP_STORAGE *Result)
{
  FIXTURE *fixture = Context;

  if (fixture->Store.Missing) {
    return MtkMtpRcStoreNotAvailable;
  }
  Result->Capacity = UINT64_C(0x1234567810);
  Result->FreeBytes = UINT64_C(0x1023456700);
  Result->FreeObjects = UINT32_MAX;
  Result->ReadOnly = fixture->Store.ReadOnly;
  return MtkMtpRcOk;
}

static MTK_MTP_RESPONSE
Lookup(void *Context, uint32_t Handle, MTK_MTP_OBJECT *Result)
{
  FIXTURE *fixture = Context;
  MTK_MTP_OBJECT *object = FindObject(&fixture->Store, Handle);

  if (fixture->Store.Missing) {
    return MtkMtpRcStoreNotAvailable;
  }
  if (object == NULL) {
    return MtkMtpRcInvalidHandle;
  }
  *Result = *object;
  return MtkMtpRcOk;
}

static MTK_MTP_RESPONSE
ListOpen(void *Context, uint32_t Parent, uint16_t Format, uint64_t *Cookie, uint32_t *Count)
{
  FIXTURE *fixture = Context;
  STORE_FIXTURE *store = &fixture->Store;

  assert(!store->ListActive);
  if (store->Missing) {
    return MtkMtpRcStoreNotAvailable;
  }
  store->ListActive = true;
  store->SnapshotCount = 0;
  for (uint32_t i = 0; i < store->ObjectCount; ++i) {
    const MTK_MTP_OBJECT *object = &store->Objects[i];

    if ((Parent == 0 || object->Parent == (Parent == MTK_MTP_ROOT ? 0 : Parent)) &&
        (Format == 0 || object->Format == Format)) {
      store->Snapshot[store->SnapshotCount++] = i;
    }
  }
  *Count = store->SnapshotCount;
  *Cookie = 0;
  ++store->ListOpens;
  return MtkMtpRcOk;
}

static MTK_MTP_RESPONSE
ListAt(void *Context, uint64_t Cookie, uint32_t Index, MTK_MTP_OBJECT *Result)
{
  FIXTURE *fixture = Context;
  STORE_FIXTURE *store = &fixture->Store;

  assert(store->ListActive && Cookie == 0 && Index < store->SnapshotCount);
  if (++store->ListCalls == store->FailsListAt) {
    return MtkMtpRcAccessDenied;
  }
  *Result = store->Objects[store->Snapshot[Index]];
  return MtkMtpRcOk;
}

static void
ListClose(void *Context, uint64_t Cookie)
{
  FIXTURE *fixture = Context;

  assert(fixture->Store.ListActive && Cookie == 0);
  fixture->Store.ListActive = false;
  ++fixture->Store.ListCloses;
}

static MTK_MTP_RESPONSE
ReadOpen(void *Context, uint32_t Handle, uint64_t *Cookie, uint64_t *Size)
{
  FIXTURE *fixture = Context;
  STORE_FIXTURE *store = &fixture->Store;
  MTK_MTP_OBJECT *object = FindObject(store, Handle);

  assert(!store->ReadActive && object != NULL && object->Format == MTK_MTP_FORMAT_FILE);
  store->ReadActive = true;
  store->ReadHandle = Handle;
  *Size = object->Size;
  *Cookie = UINT64_C(0x123456789a);
  ++store->ReadOpens;
  return MtkMtpRcOk;
}

static MTK_MTP_RESPONSE
ReadAt(void *Context, uint64_t Cookie, uint64_t Offset, uint8_t *Data, size_t Bytes)
{
  FIXTURE *fixture = Context;
  STORE_FIXTURE *store = &fixture->Store;
  MTK_MTP_OBJECT *object = FindObject(store, store->ReadHandle);

  assert(store->ReadActive && Cookie == UINT64_C(0x123456789a));
  assert(object != NULL && Offset + Bytes <= object->Size && Bytes <= MTK_MTP_IO_BYTES);
  if (++store->Reads == store->FailReadAt) {
    return MtkMtpRcIncompleteTransfer;
  }
  for (size_t i = 0; i < Bytes; ++i) {
    Data[i] = store->ReadHandle < 0x100 ? FilePattern(Offset + i) :
                                       store->PublishedFile[Offset + i];
  }
  return MtkMtpRcOk;
}

static void
ReadClose(void *Context, uint64_t Cookie)
{
  FIXTURE *fixture = Context;

  assert(fixture->Store.ReadActive && Cookie == UINT64_C(0x123456789a));
  fixture->Store.ReadActive = false;
  ++fixture->Store.ReadCloses;
}

static MTK_MTP_RESPONSE
BeginUpload(void *Context, const MTK_MTP_UPLOAD *Upload, uint64_t *Cookie, uint32_t *Handle)
{
  FIXTURE *fixture = Context;
  STORE_FIXTURE *store = &fixture->Store;

  assert(!store->StageActive && fixture->Transport.PublishedActive);
  if (store->FailBegin) {
    return MtkMtpRcAccessDenied;
  }
  assert(Upload->Size <= sizeof(store->Stage));
  store->StageDescription = *Upload;
  store->StageActive = true;
  store->StageSize = 0;
  store->StageHandle = store->InvalidHandle ? 0 : store->NextHandle++;
  *Cookie = 8;
  *Handle = store->StageHandle;
  ++store->Opens;
  return MtkMtpRcOk;
}

static MTK_MTP_RESPONSE
WriteUpload(void *Context, uint64_t Cookie, uint64_t Offset,
            const uint8_t *Data, size_t Bytes)
{
  FIXTURE *fixture = Context;
  STORE_FIXTURE *store = &fixture->Store;

  assert(store->StageActive && Cookie == 8 && fixture->Transport.PublishedActive);
  assert(Bytes != 0 && Offset <= store->StageSize &&
         Offset + Bytes <= store->StageDescription.Size && Bytes <= MTK_MTP_IO_BYTES);
  if (store->FailWrite) {
    store->FailWrite = false;
    return MtkMtpRcStoreFull;
  }
  memcpy(store->Stage + Offset, Data, Bytes);
  if (Offset + Bytes > store->StageSize) {
    store->StageSize = (size_t)Offset + Bytes;
  }
  if (Bytes > store->LargestWrite) {
    store->LargestWrite = Bytes;
  }
  return MtkMtpRcOk;
}

static MTK_MTP_RESPONSE
CommitUpload(void *Context, uint64_t Cookie)
{
  FIXTURE *fixture = Context;
  STORE_FIXTURE *store = &fixture->Store;
  const MTK_MTP_UPLOAD *description = &store->StageDescription;
  MTK_MTP_OBJECT *object;

  assert(store->StageActive && Cookie == 8 && fixture->Transport.PublishedActive);
  assert(store->StageSize == description->Size && FindObject(store, store->StageHandle) == NULL);
  if (store->FailCommit) {
    store->FailCommit = false;
    return MtkMtpRcAccessDenied;
  }
  AddObject(store, store->StageHandle, description->Parent, description->Format,
            description->Size, "placeholder.bin", false);
  object = FindObject(store, store->StageHandle);
  assert(object != NULL);
  object->Name = description->Name;
  object->Created = description->Created;
  object->Modified = description->Modified;
  if (store->StageSize != 0) {
    memcpy(store->PublishedFile, store->Stage, store->StageSize);
  }
  store->StageActive = false;
  ++store->Closes;
  ++store->Commits;
  return MtkMtpRcOk;
}

static void
AbortUpload(void *Context, uint64_t Cookie)
{
  FIXTURE *fixture = Context;

  assert(fixture->Store.StageActive && Cookie == 8);
  fixture->Store.StageActive = false;
  ++fixture->Store.Closes;
  ++fixture->Store.Aborts;
  if (fixture->Transport.PublishedActive) {
    ++fixture->Store.AbortsWhileActive;
  }
}

static MTK_MTP_RESPONSE
Delete(void *Context, uint32_t Handle)
{
  FIXTURE *fixture = Context;
  STORE_FIXTURE *store = &fixture->Store;
  MTK_MTP_OBJECT *object = FindObject(store, Handle);

  assert(object != NULL && fixture->Transport.PublishedActive);
  for (uint32_t i = 0; i < store->ObjectCount; ++i) {
    if (store->Objects[i].Parent == Handle) {
      return MtkMtpRcAccessDenied;
    }
  }
  *object = store->Objects[--store->ObjectCount];
  ++store->Deletes;
  return MtkMtpRcOk;
}

static bool
Send(void *Context, const uint8_t *Data, size_t Bytes, bool End)
{
  FIXTURE *fixture = Context;
  TRANSPORT_FIXTURE *transport = &fixture->Transport;

  assert(transport->PublishedActive);
  assert(Bytes != 0 && Bytes <= MTK_MTP_IO_BYTES && (End || Bytes == MTK_MTP_IO_BYTES));
  assert(Bytes <= sizeof(transport->Wire) - transport->WireBytes);
  ++transport->SendCalls;
  if (transport->SendCalls == transport->CancelSendAt) {
    transport->CancelFlag = true;
    transport->CancelId = transport->PublishedId;
    return false;
  }
  if (transport->SendCalls == transport->FailSendAt) {
    return false;
  }
  memcpy(transport->Wire + transport->WireBytes, Data, Bytes);
  transport->WireBytes += Bytes;
  if (End) {
    assert(transport->Containers < sizeof(transport->EndAt) / sizeof(transport->EndAt[0]));
    transport->EndAt[transport->Containers++] = transport->WireBytes;
  }
  return true;
}

static bool
Event(void *Context, const uint8_t *Data, size_t Bytes)
{
  FIXTURE *fixture = Context;

  assert(!fixture->Transport.PublishedActive);
  assert(Bytes == sizeof(fixture->Transport.Event));
  ++fixture->Transport.Events;
  memcpy(fixture->Transport.Event, Data, Bytes);
  return true;
}

static bool
Cancelled(void *Context, uint32_t Id)
{
  FIXTURE *fixture = Context;

  assert(fixture->Transport.PublishedActive && fixture->Transport.PublishedId == Id);
  return fixture->Transport.CancelFlag && fixture->Transport.CancelId == Id;
}

static void
TransactionChanged(void *Context, uint32_t Id, bool Active)
{
  FIXTURE *fixture = Context;
  TRANSPORT_FIXTURE *transport = &fixture->Transport;

  assert(transport->PublishedActive != Active);
  if (Active) {
    ++transport->BeginNotifications;
    transport->PublishedId = Id;
  } else {
    assert(transport->PublishedId == Id && !fixture->Store.ReadActive &&
           !fixture->Store.ListActive);
    ++transport->EndNotifications;
  }
  transport->PublishedActive = Active;
}

static void
Init(FIXTURE *Fixture, bool Writable)
{
  const MTK_MTP_STORE store = {
    .Context = Fixture, .GetStorage = Storage, .Lookup = Lookup,
    .ListOpen = ListOpen, .ListAt = ListAt, .ListClose = ListClose,
    .ReadOpen = ReadOpen, .ReadAt = ReadAt, .ReadClose = ReadClose,
    .BeginUpload = Writable ? BeginUpload : NULL, .WriteUpload = Writable ? WriteUpload : NULL,
    .CommitUpload = Writable ? CommitUpload : NULL, .AbortUpload = Writable ? AbortUpload : NULL,
    .Delete = Writable ? Delete : NULL
  };
  const MTK_MTP_TRANSPORT transport = {
    .Context = Fixture, .Send = Send, .SendEvent = Writable ? Event : NULL,
    .IsCancelled = Cancelled, .TransactionChanged = TransactionChanged
  };
  const MTK_MTP_IDENTITY identity = {
    .Serial = "T7000001", .FriendlyName = "T70 Pro MTP", .VolumeLabel = "Main"
  };

  memset(Fixture, 0, sizeof(*Fixture));
  assert(MtkMtpCoreInitialize(&Fixture->Core, &store, &transport, &identity) == MtkMtpOk);
  Fixture->Store.NextHandle = 0x100;
  AddObject(&Fixture->Store, TestFolder, 0, MTK_MTP_FORMAT_FOLDER, 0, "DCIM", false);
  AddObject(&Fixture->Store, TestFile, TestFolder, MTK_MTP_FORMAT_FILE, FileBytes, "one.bin", false);
  AddObject(&Fixture->Store, TestReadOnly, 0, MTK_MTP_FORMAT_FILE, 17, "locked.bin", true);
}

static void
ClearWire(FIXTURE *Fixture)
{
  assert(!Fixture->Transport.PublishedActive);
  Fixture->Transport.WireBytes = 0;
  Fixture->Transport.Cursor = 0;
  Fixture->Transport.SendCalls = 0;
  Fixture->Transport.Containers = 0;
}

static MTK_MTP_RESULT
Command(FIXTURE *Fixture, uint16_t Op, uint32_t Id, const uint32_t *Params, uint32_t Count)
{
  uint8_t command[BulkHeader + 20];

  assert(Count <= 5);
  MakeHeader(command, CommandType, Op, Id, Count * 4U);
  for (uint32_t i = 0; i < Count; ++i) {
    Put32(command + BulkHeader + i * 4U, Params[i]);
  }
  assert(MtkMtpCoreFeed(&Fixture->Core, command, 5) == MtkMtpOk);
  return MtkMtpCoreFeed(&Fixture->Core, command + 5, 7U + Count * 4U);
}

static DATASET
Next(FIXTURE *Fixture, unsigned Type, unsigned Code, uint32_t Id)
{
  TRANSPORT_FIXTURE *transport = &Fixture->Transport;
  const uint8_t *packet = transport->Wire + transport->Cursor;
  uint32_t size;

  assert(transport->WireBytes - transport->Cursor >= BulkHeader);
  size = Get32(packet);
  assert(size >= BulkHeader && size <= transport->WireBytes - transport->Cursor);
  assert(Get16(packet + 4) == Type && Get16(packet + 6) == Code);
  assert(Get32(packet + 8) == Id);
  transport->Cursor += size;
  return (DATASET){packet + BulkHeader, size - BulkHeader};
}

static DATASET
Reply(FIXTURE *Fixture, uint32_t Id, MTK_MTP_RESPONSE Code, size_t Params)
{
  DATASET dataset = Next(Fixture, ResponseType, Code, Id);

  assert(dataset.Size == Params * 4U);
  assert(Fixture->Transport.Cursor == Fixture->Transport.WireBytes);
  assert(!Fixture->Transport.PublishedActive &&
         Fixture->Transport.BeginNotifications == Fixture->Transport.EndNotifications);
  return dataset;
}

static DATASET
RequestData(FIXTURE *Fixture, uint16_t Op, uint32_t Id, const uint32_t *Params, uint32_t Count)
{
  DATASET dataset;

  ClearWire(Fixture);
  assert(Command(Fixture, Op, Id, Params, Count) == MtkMtpOk);
  dataset = Next(Fixture, DataType, Op, Id);
  Reply(Fixture, Id, MtkMtpRcOk, 0);
  return dataset;
}

static void
RequestReply(FIXTURE *Fixture, uint16_t Op, uint32_t Id, const uint32_t *Params,
             uint32_t Count, MTK_MTP_RESPONSE Code)
{
  ClearWire(Fixture);
  assert(Command(Fixture, Op, Id, Params, Count) == MtkMtpOk);
  Reply(Fixture, Id, Code, 0);
}

static void
Open(FIXTURE *Fixture)
{
  const uint32_t session[] = {23};

  RequestReply(Fixture, OpenSession, 0, session, 1, MtkMtpRcOk);
}

static void
CheckEvent(FIXTURE *Fixture, unsigned Type, uint32_t Id, uint32_t Handle)
{
  const uint8_t *event = Fixture->Transport.Event;

  assert(Get32(event) == sizeof(Fixture->Transport.Event) && Get16(event + 4) == EventType);
  assert(Get16(event + 6) == Type && Get32(event + 8) == Id && Get32(event + 12) == Handle);
}

static size_t
CheckString(const uint8_t *Data, size_t Size, const char *Ascii)
{
  size_t length = strlen(Ascii);

  assert(Size != 0);
  if (length == 0) {
    assert(Data[0] == 0);
    return 1;
  }
  assert(Data[0] == length + 1 && Size >= 1U + (length + 1U) * 2U);
  for (size_t i = 0; i < length; ++i) {
    assert(Get16(Data + 1 + i * 2U) == (uint8_t)Ascii[i]);
  }
  assert(Get16(Data + 1 + length * 2U) == 0);
  return 1U + (length + 1U) * 2U;
}

static uint16_t
DeviceStatus(FIXTURE *Fixture)
{
  uint8_t status[4];

  MtkMtpCoreDeviceStatus(&Fixture->Core, status);
  assert(Get16(status) == sizeof(status));
  return Get16(status + 2);
}

static uint64_t
PeekDeviceStatus(FIXTURE *Fixture, MTK_MTP_RESPONSE Expected)
{
  uint8_t status[4];
  uint64_t token = MtkMtpCorePeekDeviceStatus(&Fixture->Core, status);

  assert(Get16(status) == sizeof(status) && Get16(status + 2) == Expected);
  return token;
}

static void
AcknowledgeCancellation(FIXTURE *Fixture)
{
  uint64_t token = PeekDeviceStatus(Fixture, MtkMtpRcTransactionCancelled);

  assert(token != 0 && MtkMtpCoreAcknowledgeDeviceStatus(&Fixture->Core, token));
  assert(PeekDeviceStatus(Fixture, MtkMtpRcOk) == 0);
}

static bool
ArrayContains(const uint8_t *Array, size_t Size, uint16_t Value)
{
  assert(Size >= 4 && Get32(Array) <= (Size - 4) / 2);
  for (uint32_t i = 0; i < Get32(Array); ++i) {
    if (Get16(Array + 4U + i * 2U) == Value) {
      return true;
    }
  }
  return false;
}

static void
TestDiscovery(bool Writable)
{
  FIXTURE f;
  DATASET data;
  const uint8_t *cursor;
  size_t remaining;
  uint32_t count;
  const uint32_t session[] = {77};
  const uint32_t store[] = {MTK_MTP_STORAGE_ID};
  const uint32_t friendlyName[] = {0xd402};

  Init(&f, Writable);
  RequestReply(&f, StorageIds, 1, NULL, 0, MtkMtpRcSessionNotOpen);

  data = RequestData(&f, DeviceInfo, 0, NULL, 0);
  assert(Get16(data.Body) == 100 && Get32(data.Body + 2) == 6 && Get16(data.Body + 6) == 100);
  cursor = data.Body + 8 + CheckString(data.Body + 8, data.Size - 8, "microsoft.com: 1.0;");
  assert(Get16(cursor) == 0);
  cursor += 2;
  remaining = data.Size - (size_t)(cursor - data.Body);
  assert(ArrayContains(cursor, remaining, PropList) && ArrayContains(cursor, remaining, GetObject));
  assert(ArrayContains(cursor, remaining, PartialObject));
  assert(ArrayContains(cursor, remaining, SendObjectInfo) == Writable);
  assert(ArrayContains(cursor, remaining, SendObject) == Writable);
  assert(ArrayContains(cursor, remaining, DeleteObject) == Writable);
  assert(!ArrayContains(cursor, remaining, 0x9808));
  count = Get32(cursor);
  cursor += 4U + count * 2U;
  assert(Get32(cursor) == (Writable ? 2U : 0U));
  if (Writable) {
    assert(Get16(cursor + 4) == 0x4002 && Get16(cursor + 6) == 0x4003);
  }
  cursor += 4U + Get32(cursor) * 2U;
  assert(Get32(cursor) == 1 && Get16(cursor + 4) == 0xd402);
  cursor += 6;
  assert(Get32(cursor) == 0 && Get32(cursor + 4) == 2);
  assert(Get16(cursor + 8) == MTK_MTP_FORMAT_FILE && Get16(cursor + 10) == MTK_MTP_FORMAT_FOLDER);
  cursor += 12;
  cursor += CheckString(cursor, data.Size - (size_t)(cursor - data.Body), "Teclast");
  cursor += CheckString(cursor, data.Size - (size_t)(cursor - data.Body), "T70 Pro");
  cursor += CheckString(cursor, data.Size - (size_t)(cursor - data.Body), "1.0");
  cursor += CheckString(cursor, data.Size - (size_t)(cursor - data.Body), "T7000001");
  assert(cursor == data.Body + data.Size);

  data = RequestData(&f, DevicePropDesc, 0, friendlyName, 1);
  assert(Get16(data.Body) == 0xd402 && Get16(data.Body + 2) == 0xffff && data.Body[4] == 0);
  cursor = data.Body + 5;
  cursor += CheckString(cursor, data.Size - 5, "T70 Pro MTP");
  cursor += CheckString(cursor, data.Size - (size_t)(cursor - data.Body), "T70 Pro MTP");
  assert(cursor + 1 == data.Body + data.Size && cursor[0] == 0);
  data = RequestData(&f, DevicePropValue, 1, friendlyName, 1);
  assert(CheckString(data.Body, data.Size, "T70 Pro MTP") == data.Size);

  Open(&f);
  ClearWire(&f);
  assert(Command(&f, OpenSession, 1, session, 1) == MtkMtpOk);
  data = Reply(&f, 1, MtkMtpRcSessionAlreadyOpen, 1);
  assert(Get32(data.Body) == 23);
  data = RequestData(&f, StorageIds, 2, NULL, 0);
  assert(data.Size == 8 && Get32(data.Body) == 1 && Get32(data.Body + 4) == MTK_MTP_STORAGE_ID);
  data = RequestData(&f, StorageInfo, 3, store, 1);
  assert(Get16(data.Body) == 3 && Get16(data.Body + 2) == 2);
  assert(Get16(data.Body + 4) == (Writable ? 0 : 1));
  assert(Get64(data.Body + 6) == UINT64_C(0x1234567810));
  assert(Get64(data.Body + 14) == UINT64_C(0x1023456700));
  assert(Get32(data.Body + 22) == UINT32_MAX);
  cursor = data.Body + 26;
  cursor += CheckString(cursor, data.Size - 26, "Internal storage");
  cursor += CheckString(cursor, data.Size - (size_t)(cursor - data.Body), "Main");
  assert(cursor == data.Body + data.Size);
  f.Store.Missing = true;
  data = RequestData(&f, StorageIds, 4, NULL, 0);
  assert(data.Size == 4 && Get32(data.Body) == 0);
  RequestReply(&f, StorageInfo, 5, store, 1, MtkMtpRcStoreNotAvailable);
  RequestReply(&f, CloseSession, 6, NULL, 0, MtkMtpRcOk);
  RequestReply(&f, CloseSession, 7, NULL, 0, MtkMtpRcSessionNotOpen);
  RequestReply(&f, 0x9808, 8, NULL, 0, MtkMtpRcOperationNotSupported);
}

static void
TestBrowse(void)
{
  FIXTURE f;
  DATASET data;
  const uint8_t *cursor;
  uint32_t params[5] = {UINT32_MAX, 0, MTK_MTP_ROOT, 0, 0};

  Init(&f, true);
  Open(&f);
  data = RequestData(&f, ObjectHandles, 1, params, 3);
  assert(data.Size == 12 && Get32(data.Body) == 2);
  assert(Get32(data.Body + 4) == TestFolder && Get32(data.Body + 8) == TestReadOnly);
  params[2] = TestFolder;
  data = RequestData(&f, ObjectHandles, 2, params, 3);
  assert(data.Size == 8 && Get32(data.Body) == 1 && Get32(data.Body + 4) == TestFile);
  params[1] = MTK_MTP_FORMAT_FOLDER;
  data = RequestData(&f, ObjectHandles, 3, params, 3);
  assert(data.Size == 4 && Get32(data.Body) == 0);
  params[1] = 0;
  params[2] = 0;
  ClearWire(&f);
  assert(Command(&f, NumObjects, 4, params, 3) == MtkMtpOk);
  data = Reply(&f, 4, MtkMtpRcOk, 1);
  assert(Get32(data.Body) == 3);
  params[2] = TestFile;
  RequestReply(&f, ObjectHandles, 5, params, 3, MtkMtpRcInvalidParent);
  params[0] = 0x00010002;
  RequestReply(&f, ObjectHandles, 6, params, 3, MtkMtpRcInvalidStorage);

  params[0] = TestFile;
  data = RequestData(&f, ObjectInfo, 7, params, 1);
  assert(Get32(data.Body) == MTK_MTP_STORAGE_ID &&
         Get16(data.Body + 4) == MTK_MTP_FORMAT_FILE && Get16(data.Body + 6) == 0 &&
         Get32(data.Body + 8) == FileBytes && Get32(data.Body + 38) == TestFolder &&
         Get16(data.Body + 42) == 0);
  cursor = data.Body + 52;
  cursor += CheckString(cursor, data.Size - 52, "one.bin");
  cursor += CheckString(cursor, data.Size - (size_t)(cursor - data.Body), "20260105T130442");
  cursor += CheckString(cursor, data.Size - (size_t)(cursor - data.Body), "20260106T020100");
  cursor += CheckString(cursor, data.Size - (size_t)(cursor - data.Body), "");
  assert(cursor == data.Body + data.Size);

  params[0] = MTK_MTP_FORMAT_FILE;
  data = RequestData(&f, PropsSupported, 8, params, 1);
  assert(Get32(data.Body) == 12 && ArrayContains(data.Body, data.Size, 0xdc41));
  params[0] = 0xdc09;
  params[1] = MTK_MTP_FORMAT_FILE;
  data = RequestData(&f, PropDesc, 9, params, 2);
  assert(data.Size == 11 && Get16(data.Body) == 0xdc09 && Get16(data.Body + 2) == 0xffff &&
         data.Body[4] == 0 && data.Body[5] == 0 && Get32(data.Body + 6) == 0 && data.Body[10] == 3);

  params[0] = TestFile;
  params[1] = 0xdc41;
  data = RequestData(&f, PropValue, 10, params, 2);
  assert(data.Size == 16 && Get32(data.Body) == TestFile && data.Body[15] == 0xc1);
  params[1] = 0xdc04;
  data = RequestData(&f, PropValue, 11, params, 2);
  assert(data.Size == 8 && Get64(data.Body) == FileBytes);
  params[1] = 0x100dc04;
  RequestReply(&f, PropValue, 12, params, 2, MtkMtpRcObjectPropNotSupported);

  params[0] = TestFolder;
  params[1] = 0;
  params[2] = 0xdc0b;
  params[4] = 1;
  data = RequestData(&f, PropList, 13, params, 5);
  assert(data.Size == 28 && Get32(data.Body) == 2);
  assert(Get32(data.Body + 4) == TestFolder && Get16(data.Body + 8) == 0xdc0b &&
         Get16(data.Body + 10) == 6 && Get32(data.Body + 12) == 0);
  assert(Get32(data.Body + 16) == TestFile && Get32(data.Body + 24) == TestFolder);
  params[1] = MTK_MTP_FORMAT_FILE;
  data = RequestData(&f, PropList, 14, params, 5);
  assert(data.Size == 16 && Get32(data.Body) == 1 && Get32(data.Body + 4) == TestFile);
  params[0] = 0;
  params[1] = 0;
  params[4] = 0;
  data = RequestData(&f, PropList, 15, params, 5);
  assert(data.Size == 4 && Get32(data.Body) == 0);
  params[4] = 1;
  data = RequestData(&f, PropList, 16, params, 5);
  assert(data.Size == 28 && Get32(data.Body) == 2);
  params[0] = TestFolder;
  params[4] = 2;
  RequestReply(&f, PropList, 17, params, 5, MtkMtpRcDepthNotSupported);
  params[2] = 0;
  params[3] = 1;
  RequestReply(&f, PropList, 18, params, 5, MtkMtpRcGroupNotSupported);

  for (uint32_t i = f.Store.ObjectCount; i < MaxObjects; ++i) {
    AddObject(&f.Store, 100 + i, 0, MTK_MTP_FORMAT_FILE, i, "fixture-long-name.bin", false);
  }
  params[0] = 0;
  params[2] = UINT32_MAX;
  params[3] = 0;
  params[4] = UINT32_MAX;
  data = RequestData(&f, PropList, 19, params, 5);
  assert(Get32(data.Body) == MaxObjects * 12 && data.Size > MTK_MTP_IO_BYTES);
  assert(f.Transport.SendCalls > f.Transport.Containers && f.Transport.Containers == 2);
  assert(f.Store.ListOpens == f.Store.ListCloses);
}

static size_t
WriteString(uint8_t *Dest, const char *Value)
{
  size_t length = strlen(Value);

  if (length == 0) {
    Dest[0] = 0;
    return 1;
  }
  assert(length <= MTK_MTP_MAX_STRING);
  Dest[0] = (uint8_t)(length + 1);
  for (size_t i = 0; i < length; ++i) {
    Put16(Dest + 1 + i * 2U, (uint8_t)Value[i]);
  }
  Put16(Dest + 1 + length * 2U, 0);
  return 1U + (length + 1U) * 2U;
}

static size_t
MakeInfo(uint8_t *Data, const char *Leaf, uint16_t Format, uint32_t Size)
{
  uint8_t *cursor = Data + 52;

  memset(Data, 0, 52);
  Put32(Data, 0x0f070129); /* Source values do not select a destination. */
  Put16(Data + 4, Format);
  Put32(Data + 8, Size);
  Put32(Data + 38, 0x05000210);
  Put16(Data + 42, Format == MTK_MTP_FORMAT_FOLDER ? 1 : 0);
  cursor += WriteString(cursor, Leaf);
  cursor += WriteString(cursor, "");
  cursor += WriteString(cursor, "20261216T020304");
  cursor += WriteString(cursor, "");
  return (size_t)(cursor - Data);
}

static void
StartOut(FIXTURE *Fixture, uint16_t Op, uint32_t Id, const uint32_t *Params, uint32_t Count)
{
  ClearWire(Fixture);
  assert(Command(Fixture, Op, Id, Params, Count) == MtkMtpOk);
  assert(Fixture->Transport.PublishedActive && Fixture->Transport.PublishedId == Id);
  assert(Fixture->Transport.WireBytes == 0 && DeviceStatus(Fixture) == MtkMtpRcDeviceBusy);
}

static MTK_MTP_RESULT
DataOut(FIXTURE *Fixture, uint16_t Op, uint32_t Id, const uint8_t *Data, size_t Length)
{
  uint8_t header[BulkHeader];
  MTK_MTP_RESULT result;

  assert(Length <= MTK_MTP_MAX_FILE);
  MakeHeader(header, DataType, Op, Id, (uint32_t)Length);
  assert(MtkMtpCoreFeed(&Fixture->Core, header, 11) == MtkMtpOk);
  if (Length != 0) {
    uint8_t fragment[3];
    size_t first = Length < 2 ? Length : 2;

    fragment[0] = header[11];
    memcpy(fragment + 1, Data, first);
    result = MtkMtpCoreFeed(&Fixture->Core, fragment, first + 1);
    if (result != MtkMtpOk || Length == first) {
      return result;
    }
    return MtkMtpCoreFeed(&Fixture->Core, Data + first, Length - first);
  }
  return MtkMtpCoreFeed(&Fixture->Core, header + 11, 1);
}

static DATASET
SendInfo(FIXTURE *Fixture, uint32_t Id, uint32_t Parent, const char *Leaf,
         uint16_t Format, uint32_t Size, MTK_MTP_RESPONSE Expected)
{
  const uint32_t params[] = {MTK_MTP_STORAGE_ID, Parent};
  uint8_t info[1024];
  size_t bytes = MakeInfo(info, Leaf, Format, Size);

  StartOut(Fixture, SendObjectInfo, Id, params, 2);
  assert(DataOut(Fixture, SendObjectInfo, Id, info, bytes) == MtkMtpOk);
  return Reply(Fixture, Id, Expected, Expected == MtkMtpRcOk ? 3 : 0);
}

static void
TestTransfers(void)
{
  FIXTURE f;
  DATASET data;
  uint8_t input[UploadBytes];
  uint32_t params[3] = {TestFile, 0, 0};
  uint32_t handle;

  Init(&f, true);
  Open(&f);
  data = RequestData(&f, GetObject, 1, params, 1);
  assert(data.Size == FileBytes && f.Transport.SendCalls == 4 && f.Transport.Containers == 2);
  assert(f.Transport.EndAt[0] == FileBytes + BulkHeader);
  for (size_t i = 0; i < data.Size; ++i) {
    assert(data.Body[i] == FilePattern(i));
  }

  params[1] = 15;
  params[2] = MTK_MTP_IO_BYTES - BulkHeader;
  ClearWire(&f);
  assert(Command(&f, PartialObject, 2, params, 3) == MtkMtpOk);
  data = Next(&f, DataType, PartialObject, 2);
  assert(data.Size == params[2] && f.Transport.EndAt[0] == MTK_MTP_IO_BYTES);
  assert(f.Transport.SendCalls == 2); /* A full final data chunk has no extra callback. */
  assert(data.Body[0] == FilePattern(15) && data.Body[data.Size - 1] == FilePattern(15 + data.Size - 1));
  data = Reply(&f, 2, MtkMtpRcOk, 1);
  assert(Get32(data.Body) == params[2]);
  params[1] = FileBytes + 10;
  ClearWire(&f);
  assert(Command(&f, PartialObject, 3, params, 3) == MtkMtpOk);
  data = Next(&f, DataType, PartialObject, 3);
  assert(data.Size == 0 && Get32(Reply(&f, 3, MtkMtpRcOk, 1).Body) == 0);
  assert(f.Store.ReadOpens == f.Store.ReadCloses);

  data = SendInfo(&f, 4, MTK_MTP_ROOT, "from-host.bin", MTK_MTP_FORMAT_FILE,
                  sizeof(input), MtkMtpRcOk);
  assert(Get32(data.Body) == MTK_MTP_STORAGE_ID && Get32(data.Body + 4) == MTK_MTP_ROOT);
  handle = Get32(data.Body + 8);
  assert(f.Store.StageActive && !FindObject(&f.Store, handle) && f.Transport.Events == 0);
  for (size_t i = 0; i < sizeof(input); ++i) {
    input[i] = (uint8_t)~FilePattern(i);
  }
  StartOut(&f, SendObject, 5, NULL, 0);
  assert(DataOut(&f, SendObject, 5, input, sizeof(input)) == MtkMtpOk);
  Reply(&f, 5, MtkMtpRcOk, 0);
  assert(f.Store.Commits == 1 && f.Store.LargestWrite == MTK_MTP_IO_BYTES);
  assert(f.Store.Opens == f.Store.Closes && f.Transport.Events == 1);
  CheckEvent(&f, 0x4002, 5, handle);

  params[0] = handle;
  data = RequestData(&f, GetObject, 6, params, 1);
  assert(data.Size == sizeof(input) && memcmp(data.Body, input, data.Size) == 0);
  RequestReply(&f, DeleteObject, 7, params, 1, MtkMtpRcOk);
  assert(f.Transport.Events == 2 && FindObject(&f.Store, handle) == NULL);
  CheckEvent(&f, 0x4003, 7, handle);

  data = SendInfo(&f, 8, TestFolder, "subfolder", MTK_MTP_FORMAT_FOLDER, 0, MtkMtpRcOk);
  assert(Get32(data.Body + 4) == TestFolder && f.Store.Commits == 2);
  handle = Get32(data.Body + 8);
  assert(FindObject(&f.Store, handle)->Parent == TestFolder && f.Transport.Events == 3);
  CheckEvent(&f, 0x4002, 8, handle);

  StartOut(&f, SendObject, 9, NULL, 0);
  assert(DataOut(&f, SendObject, 9, NULL, 0) == MtkMtpOk);
  Reply(&f, 9, MtkMtpRcOk, 0);
  assert(f.Store.Commits == 2 && f.Transport.Events == 3);

  data = SendInfo(&f, 10, MTK_MTP_ROOT, "empty.dat", MTK_MTP_FORMAT_FILE, 0, MtkMtpRcOk);
  params[0] = Get32(data.Body + 8);
  data = RequestData(&f, GetObject, 11, params, 1);
  assert(data.Size == 0 && f.Store.Commits == 3);
  StartOut(&f, SendObject, 12, NULL, 0);
  assert(DataOut(&f, SendObject, 12, NULL, 0) == MtkMtpOk);
  Reply(&f, 12, MtkMtpRcNoValidObjectInfo, 0);

  params[0] = TestReadOnly;
  RequestReply(&f, DeleteObject, 13, params, 1, MtkMtpRcObjectWriteProtected);
  params[0] = MTK_MTP_ROOT;
  RequestReply(&f, DeleteObject, 14, params, 1, MtkMtpRcInvalidHandle);
  params[0] = TestFolder;
  RequestReply(&f, DeleteObject, 15, params, 1, MtkMtpRcAccessDenied);
}

static void
TestUploadErrors(void)
{
  FIXTURE f;
  DATASET data;
  uint8_t info[1024], input[10] = {1, 3, 4, 7, 9, 0, 6, 1, 5, 8};
  size_t length;
  uint32_t handle;
  const uint32_t dest[] = {MTK_MTP_STORAGE_ID, MTK_MTP_ROOT};

  Init(&f, true);
  Open(&f);
  SendInfo(&f, 1, MTK_MTP_ROOT, "..", MTK_MTP_FORMAT_FILE, 10, MtkMtpRcInvalidDataset);
  SendInfo(&f, 2, MTK_MTP_ROOT, "../escape", MTK_MTP_FORMAT_FILE, 10, MtkMtpRcInvalidDataset);
  SendInfo(&f, 3, MTK_MTP_ROOT, "C:\\escape", MTK_MTP_FORMAT_FILE, 10, MtkMtpRcInvalidDataset);
  SendInfo(&f, 4, MTK_MTP_ROOT, "file:stream", MTK_MTP_FORMAT_FILE, 10, MtkMtpRcInvalidDataset);
  SendInfo(&f, 5, MTK_MTP_ROOT, "trail. ", MTK_MTP_FORMAT_FILE, 10, MtkMtpRcInvalidDataset);
  SendInfo(&f, 6, TestFile, "valid", MTK_MTP_FORMAT_FILE, 10, MtkMtpRcInvalidParent);
  SendInfo(&f, 7, MTK_MTP_ROOT, "large", MTK_MTP_FORMAT_FILE,
           UINT32_MAX, MtkMtpRcObjectTooLarge);
  length = MakeInfo(info, "bad", MTK_MTP_FORMAT_FILE, 10);
  info[52] = 255; /* String count extends beyond the dataset. */
  StartOut(&f, SendObjectInfo, 8, dest, 2);
  assert(DataOut(&f, SendObjectInfo, 8, info, length) == MtkMtpOk);
  Reply(&f, 8, MtkMtpRcInvalidDataset, 0);
  length = MakeInfo(info, "bad", MTK_MTP_FORMAT_FILE, 10);
  Put16(info + 53, 0xd800); /* An isolated high surrogate. */
  StartOut(&f, SendObjectInfo, 9, dest, 2);
  assert(DataOut(&f, SendObjectInfo, 9, info, length) == MtkMtpOk);
  Reply(&f, 9, MtkMtpRcInvalidDataset, 0);
  assert(f.Store.Opens == 0);

  f.Store.ReadOnly = true;
  SendInfo(&f, 10, MTK_MTP_ROOT, "valid", MTK_MTP_FORMAT_FILE, 10, MtkMtpRcStoreReadOnly);
  f.Store.ReadOnly = false;
  f.Store.FailBegin = true;
  SendInfo(&f, 11, MTK_MTP_ROOT, "valid", MTK_MTP_FORMAT_FILE, 10, MtkMtpRcAccessDenied);
  f.Store.FailBegin = false;
  f.Store.InvalidHandle = true;
  SendInfo(&f, 12, MTK_MTP_ROOT, "valid", MTK_MTP_FORMAT_FILE, 10, MtkMtpRcGeneralError);
  assert(f.Store.Aborts == 1);
  f.Store.InvalidHandle = false;

  data = SendInfo(&f, 13, TestFolder, "retry", MTK_MTP_FORMAT_FILE,
                  sizeof(input), MtkMtpRcOk);
  handle = Get32(data.Body + 8);
  StartOut(&f, SendObject, 14, NULL, 0);
  assert(DataOut(&f, SendObject, 14, input, sizeof(input) - 1) == MtkMtpOk);
  Reply(&f, 14, MtkMtpRcIncompleteTransfer, 0);
  assert(f.Store.StageActive && f.Store.StageSize == 0 && FindObject(&f.Store, handle) == NULL);

  f.Store.FailWrite = true;
  StartOut(&f, SendObject, 15, NULL, 0);
  assert(DataOut(&f, SendObject, 15, input, sizeof(input)) == MtkMtpOk);
  Reply(&f, 15, MtkMtpRcStoreFull, 0);
  assert(f.Store.StageActive && f.Store.StageSize == 0 && FindObject(&f.Store, handle) == NULL);

  f.Store.FailCommit = true;
  StartOut(&f, SendObject, 16, NULL, 0);
  assert(DataOut(&f, SendObject, 16, input, sizeof(input)) == MtkMtpOk);
  Reply(&f, 16, MtkMtpRcAccessDenied, 0);
  assert(f.Store.StageActive && f.Store.StageSize == sizeof(input) &&
         FindObject(&f.Store, handle) == NULL && f.Transport.Events == 0);

  StartOut(&f, SendObject, 17, NULL, 0);
  assert(DataOut(&f, SendObject, 17, input, sizeof(input)) == MtkMtpOk);
  Reply(&f, 17, MtkMtpRcOk, 0);
  assert(!f.Store.StageActive && FindObject(&f.Store, handle) != NULL && f.Store.Commits == 1);
  CheckEvent(&f, 0x4002, 17, handle);

  SendInfo(&f, 18, MTK_MTP_ROOT, "next-op", MTK_MTP_FORMAT_FILE, 10, MtkMtpRcOk);
  assert(f.Store.StageActive);
  (void)RequestData(&f, StorageIds, 19, NULL, 0);
  assert(!f.Store.StageActive && f.Store.Aborts == 2);
  SendInfo(&f, 20, MTK_MTP_ROOT, "closed", MTK_MTP_FORMAT_FILE, 10, MtkMtpRcOk);
  RequestReply(&f, CloseSession, 21, NULL, 0, MtkMtpRcOk);
  assert(!f.Store.StageActive && f.Store.Aborts == 3 && f.Store.Opens == f.Store.Closes);
}

static void
TestCancellationAndReset(void)
{
  FIXTURE f;
  uint8_t packet[BulkHeader + 2];
  const uint32_t object[] = {TestFile};
  DATASET data;
  uint32_t reserved;
  unsigned ends;

  Init(&f, true);
  assert(MtkMtpCoreFeed(&f.Core, NULL, 0) == MtkMtpOk);
  Open(&f);
  data = SendInfo(&f, 1, MTK_MTP_ROOT, "cancelled.bin", MTK_MTP_FORMAT_FILE, 10, MtkMtpRcOk);
  reserved = Get32(data.Body + 8);
  StartOut(&f, SendObject, 2, NULL, 0);
  MakeHeader(packet, DataType, SendObject, 2, 10);
  packet[12] = 0x43;
  packet[13] = 0x34;
  assert(MtkMtpCoreFeed(&f.Core, packet, sizeof(packet)) == MtkMtpOk);
  assert(f.Store.StageSize == 2 && f.Transport.PublishedActive);
  assert(!MtkMtpCoreCancel(&f.Core, 1) && f.Store.StageActive);
  ends = f.Transport.EndNotifications;
  assert(MtkMtpCoreCancel(&f.Core, 2) && f.Store.AbortsWhileActive == 1);
  assert(!f.Transport.PublishedActive && f.Transport.EndNotifications == ends + 1);
  assert(FindObject(&f.Store, reserved) == NULL && f.Transport.WireBytes == 0);
  AcknowledgeCancellation(&f);
  (void)RequestData(&f, StorageIds, 3, NULL, 0);

  ClearWire(&f);
  f.Transport.CancelSendAt = 2;
  assert(Command(&f, GetObject, 4, object, 1) == MtkMtpCancelled);
  assert(f.Transport.WireBytes == MTK_MTP_IO_BYTES && f.Transport.Containers == 0);
  assert(f.Store.ReadCloses == f.Store.ReadOpens && !f.Transport.PublishedActive);
  AcknowledgeCancellation(&f);
  f.Transport.CancelSendAt = 0;
  /* The adapter keys the flag to the published transaction ID. */
  (void)RequestData(&f, StorageIds, 5, NULL, 0);

  SendInfo(&f, 6, MTK_MTP_ROOT, "stale-data", MTK_MTP_FORMAT_FILE, 10, MtkMtpRcOk);
  StartOut(&f, SendObject, 7, NULL, 0);
  MakeHeader(packet, DataType, SendObject, 6, 10);
  assert(MtkMtpCoreFeed(&f.Core, packet, sizeof(packet)) == MtkMtpProtocolError);
  assert(!f.Store.StageActive && f.Store.Aborts == 2 && !f.Transport.PublishedActive);
  assert(DeviceStatus(&f) == MtkMtpRcGeneralError);
  assert(MtkMtpCoreFeed(&f.Core, NULL, 0) == MtkMtpProtocolError);
  MtkMtpCoreReset(&f.Core);
  RequestReply(&f, StorageIds, 8, NULL, 0, MtkMtpRcSessionNotOpen);

  Open(&f);
  SendInfo(&f, 9, MTK_MTP_ROOT, "reset-me", MTK_MTP_FORMAT_FILE, 10, MtkMtpRcOk);
  StartOut(&f, SendObject, 10, NULL, 0);
  MakeHeader(packet, DataType, SendObject, 10, 10);
  assert(MtkMtpCoreFeed(&f.Core, packet, 6) == MtkMtpOk);
  MtkMtpCoreReset(&f.Core);
  assert(!f.Store.StageActive && f.Store.Aborts == 3 && f.Store.AbortsWhileActive == 3);
  assert(!f.Transport.PublishedActive && DeviceStatus(&f) == MtkMtpRcOk);
  RequestReply(&f, StorageIds, 11, NULL, 0, MtkMtpRcSessionNotOpen);

  Open(&f);
  ClearWire(&f);
  f.Store.FailReadAt = f.Store.Reads + 1;
  assert(Command(&f, GetObject, 12, object, 1) == MtkMtpOk);
  Reply(&f, 12, MtkMtpRcIncompleteTransfer, 0);
  ClearWire(&f);
  f.Store.FailReadAt = f.Store.Reads + 2;
  assert(Command(&f, GetObject, 13, object, 1) == MtkMtpTransportError);
  assert(f.Transport.WireBytes == MTK_MTP_IO_BYTES && f.Transport.Containers == 0);
  assert(f.Store.ReadOpens == f.Store.ReadCloses && !f.Transport.PublishedActive);
  MtkMtpCoreReset(&f.Core);

  Open(&f);
  ClearWire(&f);
  f.Transport.FailSendAt = 1;
  assert(Command(&f, StorageIds, 14, NULL, 0) == MtkMtpTransportError);
  assert(f.Transport.WireBytes == 0 && !f.Transport.PublishedActive);
  MtkMtpCoreReset(&f.Core);
  assert(f.Store.Opens == f.Store.Closes && f.Store.ReadOpens == f.Store.ReadCloses &&
         f.Store.ListOpens == f.Store.ListCloses && f.Store.Commits == 0 && f.Transport.Events == 0);
  assert(f.Transport.BeginNotifications == f.Transport.EndNotifications);
}

static void
TestFraming(void)
{
  FIXTURE f;
  uint8_t commands[2 * BulkHeader];
  uint8_t packet[BulkHeader * 2 + 8 + 1024];
  size_t body;
  uint32_t handle;
  DATASET data;

  Init(&f, true);
  Open(&f);
  ClearWire(&f);
  MakeHeader(commands, CommandType, StorageIds, 1, 0);
  MakeHeader(commands + BulkHeader, CommandType, StorageIds, 2, 0);
  assert(MtkMtpCoreFeed(&f.Core, commands, sizeof(commands)) == MtkMtpOk);
  for (uint32_t i = 1; i <= 2; ++i) {
    data = Next(&f, DataType, StorageIds, i);
    assert(data.Size == 8 && Get32(data.Body + 4) == MTK_MTP_STORAGE_ID);
    assert(Next(&f, ResponseType, MtkMtpRcOk, i).Size == 0);
  }

  body = MakeInfo(packet + BulkHeader * 2 + 8, "combined", MTK_MTP_FORMAT_FILE, 0);
  MakeHeader(packet, CommandType, SendObjectInfo, 3, 8);
  Put32(packet + BulkHeader, MTK_MTP_STORAGE_ID);
  Put32(packet + BulkHeader + 4, MTK_MTP_ROOT);
  MakeHeader(packet + BulkHeader + 8, DataType, SendObjectInfo, 3, (uint32_t)body);
  ClearWire(&f);
  assert(MtkMtpCoreFeed(&f.Core, packet, body + BulkHeader * 2 + 8) == MtkMtpOk);
  data = Reply(&f, 3, MtkMtpRcOk, 3);
  handle = Get32(data.Body + 8);
  assert(FindObject(&f.Store, handle) != NULL && f.Store.Commits == 1);

  MakeHeader(commands, CommandType, StorageIds, 4, 3);
  assert(MtkMtpCoreFeed(&f.Core, commands, BulkHeader) == MtkMtpProtocolError);
  MtkMtpCoreReset(&f.Core);
  MakeHeader(commands, CommandType, DeviceInfo, 0, 0);
  Put32(commands, UINT32_MAX);
  assert(MtkMtpCoreFeed(&f.Core, commands, BulkHeader) == MtkMtpProtocolError);
  MtkMtpCoreReset(&f.Core);
  assert(!f.Transport.PublishedActive);

  Init(&f, false);
  Open(&f);
  StartOut(&f, SendObjectInfo, 1, NULL, 0);
  assert(DataOut(&f, SendObjectInfo, 1, NULL, 0) == MtkMtpOk);
  Reply(&f, 1, MtkMtpRcOperationNotSupported, 0);
  assert(f.Store.Opens == 0 && f.Store.Aborts == 0 && f.Transport.Events == 0);
}

static MTK_MTP_RESULT
UsbCommand(FIXTURE *Fixture, uint16_t Op, uint32_t Id, const uint32_t *Params, uint32_t Count)
{
  uint8_t packet[BulkHeader + 20];

  assert(Count <= 5);
  MakeHeader(packet, CommandType, Op, Id, Count * 4U);
  for (uint32_t i = 0; i < Count; ++i) {
    Put32(packet + BulkHeader + i * 4U, Params[i]);
  }
  return MtkMtpCoreFeedUsbOut(&Fixture->Core, packet, BulkHeader + Count * 4U);
}

static void
UsbOpen(FIXTURE *Fixture)
{
  const uint32_t session = 23;

  ClearWire(Fixture);
  assert(UsbCommand(Fixture, OpenSession, 0, &session, 1) == MtkMtpOk);
  Reply(Fixture, 0, MtkMtpRcOk, 0);
}

static uint32_t
UsbStage(FIXTURE *Fixture, uint32_t Id, uint32_t Size, bool Split)
{
  uint8_t packet[1024];
  const uint32_t dest[] = {MTK_MTP_STORAGE_ID, MTK_MTP_ROOT};
  size_t info = MakeInfo(packet + BulkHeader, "bulk.bin", MTK_MTP_FORMAT_FILE, Size);

  ClearWire(Fixture);
  assert(UsbCommand(Fixture, SendObjectInfo, Id, dest, 2) == MtkMtpOk);
  assert(Fixture->Transport.PublishedActive && Fixture->Transport.WireBytes == 0);
  MakeHeader(packet, DataType, SendObjectInfo, Id, (uint32_t)info);
  if (Split) {
    assert(MtkMtpCoreFeedUsbOut(&Fixture->Core, packet, BulkHeader) == MtkMtpOk);
    assert(Fixture->Transport.PublishedActive && Fixture->Transport.WireBytes == 0);
    assert(MtkMtpCoreFeedUsbOut(&Fixture->Core, packet + BulkHeader, info) == MtkMtpOk);
  } else {
    assert(MtkMtpCoreFeedUsbOut(&Fixture->Core, packet, BulkHeader + info) == MtkMtpOk);
  }
  return Get32(Reply(Fixture, Id, MtkMtpRcOk, 3).Body + 8);
}

static void
UsbStartObject(FIXTURE *Fixture, uint32_t Id)
{
  ClearWire(Fixture);
  assert(UsbCommand(Fixture, SendObject, Id, NULL, 0) == MtkMtpOk);
  assert(Fixture->Transport.PublishedActive && Fixture->Transport.WireBytes == 0);
}

static void
TestUsbOutValid(void)
{
  FIXTURE f;
  uint8_t packet[MTK_MTP_IO_BYTES + 35];
  uint32_t handle;

  Init(&f, true);
  UsbOpen(&f);
  assert(MtkMtpCoreFeed(&f.Core, NULL, 0) == MtkMtpInvalid);

  /* 512 bytes from a 4096-byte read already includes the USB boundary. */
  handle = UsbStage(&f, 1, 512U - BulkHeader, false);
  UsbStartObject(&f, 2);
  MakeHeader(packet, DataType, SendObject, 2, 512U - BulkHeader);
  memset(packet + BulkHeader, 0x41, 512U - BulkHeader);
  assert(MtkMtpCoreFeedUsbOut(&f.Core, packet, 512) == MtkMtpOk);
  Reply(&f, 2, MtkMtpRcOk, 0);
  assert(FindObject(&f.Store, handle) != NULL && f.Store.Commits == 1);
  CheckEvent(&f, 0x4002, 2, handle);

  /* A full read of the entire container cannot commit before its ZLP. */
  handle = UsbStage(&f, 3, MTK_MTP_IO_BYTES - BulkHeader, false);
  UsbStartObject(&f, 4);
  MakeHeader(packet, DataType, SendObject, 4, MTK_MTP_IO_BYTES - BulkHeader);
  memset(packet + BulkHeader, 0x53, MTK_MTP_IO_BYTES - BulkHeader);
  assert(MtkMtpCoreFeedUsbOut(&f.Core, packet, MTK_MTP_IO_BYTES) == MtkMtpOk);
  assert(f.Store.StageSize == (size_t)MTK_MTP_IO_BYTES - BulkHeader && f.Store.Commits == 1);
  assert(FindObject(&f.Store, handle) == NULL && f.Transport.WireBytes == 0);
  assert(f.Transport.PublishedActive && DeviceStatus(&f) == MtkMtpRcDeviceBusy);
  assert(MtkMtpCoreFeedUsbOut(&f.Core, NULL, 0) == MtkMtpOk);
  Reply(&f, 4, MtkMtpRcOk, 0);
  assert(f.Store.Commits == 2 && FindObject(&f.Store, handle) != NULL);

  /* Appendix H splits the header from a stream of one full read and a
   * short read. The transfer length counts the payload bytes only here. */
  handle = UsbStage(&f, 5, sizeof(packet), true);
  UsbStartObject(&f, 6);
  MakeHeader(packet, DataType, SendObject, 6, sizeof(packet));
  assert(MtkMtpCoreFeedUsbOut(&f.Core, packet, BulkHeader) == MtkMtpOk);
  assert(f.Store.StageSize == 0 && f.Transport.PublishedActive);
  memset(packet, 0x67, sizeof(packet));
  assert(MtkMtpCoreFeedUsbOut(&f.Core, packet, MTK_MTP_IO_BYTES) == MtkMtpOk);
  assert(f.Store.StageSize == MTK_MTP_IO_BYTES && f.Store.Commits == 2);
  assert(MtkMtpCoreFeedUsbOut(&f.Core, packet + MTK_MTP_IO_BYTES, 35) == MtkMtpOk);
  Reply(&f, 6, MtkMtpRcOk, 0);
  assert(f.Store.Commits == 3 && FindObject(&f.Store, handle) != NULL);
  assert(memcmp(f.Store.PublishedFile, packet, sizeof(packet)) == 0);

  handle = UsbStage(&f, 7, MTK_MTP_IO_BYTES, true);
  UsbStartObject(&f, 8);
  MakeHeader(packet, DataType, SendObject, 8, MTK_MTP_IO_BYTES);
  assert(MtkMtpCoreFeedUsbOut(&f.Core, packet, BulkHeader) == MtkMtpOk);
  memset(packet, 0x75, MTK_MTP_IO_BYTES);
  assert(MtkMtpCoreFeedUsbOut(&f.Core, packet, MTK_MTP_IO_BYTES) == MtkMtpOk);
  assert(f.Store.Commits == 3 && f.Transport.PublishedActive);
  assert(MtkMtpCoreFeedUsbOut(&f.Core, NULL, 0) == MtkMtpOk);
  Reply(&f, 8, MtkMtpRcOk, 0);
  assert(f.Store.Commits == 4 && FindObject(&f.Store, handle) != NULL);

  handle = UsbStage(&f, 9, 0, false);
  assert(f.Store.Commits == 5 && FindObject(&f.Store, handle) != NULL);
  UsbStartObject(&f, 10);
  MakeHeader(packet, DataType, SendObject, 10, 0);
  assert(MtkMtpCoreFeedUsbOut(&f.Core, packet, BulkHeader) == MtkMtpOk);
  Reply(&f, 10, MtkMtpRcOk, 0);
  assert(f.Store.Commits == 5 && f.Transport.Events == 5 && f.Store.Aborts == 0);
}

static void
TestUsbOutSealedErrors(void)
{
  FIXTURE f;
  uint8_t packet[MTK_MTP_IO_BYTES];
  size_t info;
  uint32_t handle;
  const uint32_t existing = TestFile;

  Init(&f, true);
  UsbOpen(&f);
  ClearWire(&f);
  MakeHeader(packet, CommandType, DeleteObject, 1, 4);
  Put32(packet + BulkHeader, existing);
  assert(MtkMtpCoreFeedUsbOut(&f.Core, packet, BulkHeader) == MtkMtpProtocolError);
  assert(MtkMtpCoreFeedUsbOut(&f.Core, packet + BulkHeader, 4) == MtkMtpProtocolError);
  assert(f.Store.Deletes == 0 && f.Transport.WireBytes == 0 && !f.Transport.PublishedActive);
  MtkMtpCoreReset(&f.Core);

  UsbOpen(&f);
  ClearWire(&f);
  MakeHeader(packet, CommandType, SendObjectInfo, 2, 8);
  Put32(packet + BulkHeader, MTK_MTP_STORAGE_ID);
  Put32(packet + BulkHeader + 4, MTK_MTP_ROOT);
  info = MakeInfo(packet + 2 * BulkHeader + 8, "coalesced", MTK_MTP_FORMAT_FILE, 0);
  MakeHeader(packet + BulkHeader + 8, DataType, SendObjectInfo, 2, (uint32_t)info);
  assert(MtkMtpCoreFeedUsbOut(&f.Core, packet, 2 * BulkHeader + 8 + info) == MtkMtpProtocolError);
  assert(f.Store.Opens == 0 && f.Store.Commits == 0 && f.Transport.WireBytes == 0);
  MtkMtpCoreReset(&f.Core);

  UsbOpen(&f);
  handle = UsbStage(&f, 3, 10, false);
  UsbStartObject(&f, 4);
  MakeHeader(packet, DataType, SendObject, 4, 10);
  packet[BulkHeader] = 0x08;
  assert(MtkMtpCoreFeedUsbOut(&f.Core, packet, BulkHeader + 1) == MtkMtpProtocolError);
  assert(MtkMtpCoreFeedUsbOut(&f.Core, packet + BulkHeader, 9) == MtkMtpProtocolError);
  assert(f.Store.StageSize == 0 && !f.Store.StageActive && f.Store.Aborts == 1);
  assert(FindObject(&f.Store, handle) == NULL && f.Transport.WireBytes == 0);
  MtkMtpCoreReset(&f.Core);

  UsbOpen(&f);
  handle = UsbStage(&f, 5, 10, false);
  UsbStartObject(&f, 6);
  MakeHeader(packet, DataType, SendObject, 6, 10);
  memset(packet + BulkHeader, 9, 10);
  MakeHeader(packet + BulkHeader + 10, CommandType, CloseSession, 7, 0);
  assert(MtkMtpCoreFeedUsbOut(&f.Core, packet, 2 * BulkHeader + 10) == MtkMtpProtocolError);
  assert(f.Store.StageSize == 0 && f.Store.Aborts == 2 && f.Store.Commits == 0);
  assert(FindObject(&f.Store, handle) == NULL && f.Transport.WireBytes == 0);
  MtkMtpCoreReset(&f.Core);

  UsbOpen(&f);
  handle = UsbStage(&f, 8, MTK_MTP_IO_BYTES - BulkHeader, false);
  UsbStartObject(&f, 9);
  MakeHeader(packet, DataType, SendObject, 9, MTK_MTP_IO_BYTES - BulkHeader);
  memset(packet + BulkHeader, 0xaa, MTK_MTP_IO_BYTES - BulkHeader);
  assert(MtkMtpCoreFeedUsbOut(&f.Core, packet, sizeof(packet)) == MtkMtpOk);
  assert(f.Store.Commits == 0 && f.Transport.PublishedActive);
  assert(UsbCommand(&f, StorageIds, 10, NULL, 0) == MtkMtpProtocolError);
  assert(FindObject(&f.Store, handle) == NULL && f.Store.Aborts == 3 && f.Store.Commits == 0);
  assert(!f.Transport.PublishedActive && DeviceStatus(&f) == MtkMtpRcGeneralError);
  MtkMtpCoreReset(&f.Core);

  UsbOpen(&f);
  handle = UsbStage(&f, 11, MTK_MTP_IO_BYTES + 1U, false);
  UsbStartObject(&f, 12);
  MakeHeader(packet, DataType, SendObject, 12, MTK_MTP_IO_BYTES + 1U);
  memset(packet + BulkHeader, 0xcc, MTK_MTP_IO_BYTES - BulkHeader);
  assert(MtkMtpCoreFeedUsbOut(&f.Core, packet, sizeof(packet)) == MtkMtpOk);
  assert(MtkMtpCoreFeedUsbOut(&f.Core, NULL, 0) == MtkMtpProtocolError);
  assert(FindObject(&f.Store, handle) == NULL && f.Store.Aborts == 4 && f.Store.Commits == 0);
  MtkMtpCoreReset(&f.Core);

  UsbOpen(&f);
  handle = UsbStage(&f, 13, 10, false);
  UsbStartObject(&f, 14);
  MakeHeader(packet, DataType, SendObject, 14, 10);
  assert(MtkMtpCoreFeedUsbOut(&f.Core, packet, BulkHeader) == MtkMtpOk);
  memset(packet, 0x99, 9);
  assert(MtkMtpCoreFeedUsbOut(&f.Core, packet, 9) == MtkMtpProtocolError);
  assert(FindObject(&f.Store, handle) == NULL && f.Store.Aborts == 5 && f.Store.Commits == 0);
  MtkMtpCoreReset(&f.Core);

  UsbOpen(&f);
  (void)UsbStage(&f, 15, 0, false);
  UsbStartObject(&f, 16);
  assert(MtkMtpCoreFeedUsbOut(&f.Core, NULL, 0) == MtkMtpProtocolError);
  assert(f.Store.Commits == 1 && f.Transport.WireBytes == 0);
  assert(f.Store.Opens == f.Store.Closes && f.Transport.BeginNotifications == f.Transport.EndNotifications);
}

static void
TestDeviceStatusAcknowledgement(void)
{
  FIXTURE f;
  uint64_t first, second, third, afterReset;

  Init(&f, true);
  UsbOpen(&f);
  assert(PeekDeviceStatus(&f, MtkMtpRcOk) == 0);
  (void)UsbStage(&f, 1, 10, false);
  UsbStartObject(&f, 2);
  assert(PeekDeviceStatus(&f, MtkMtpRcDeviceBusy) == 0);
  assert(MtkMtpCoreCancel(&f.Core, 2));
  first = PeekDeviceStatus(&f, MtkMtpRcTransactionCancelled);
  assert(first != 0 && PeekDeviceStatus(&f, MtkMtpRcTransactionCancelled) == first);
  assert(DeviceStatus(&f) == MtkMtpRcTransactionCancelled);
  assert(!MtkMtpCoreAcknowledgeDeviceStatus(&f.Core, 0));

  (void)UsbStage(&f, 3, 10, false);
  UsbStartObject(&f, 4);
  assert(MtkMtpCoreCancel(&f.Core, 4));
  second = PeekDeviceStatus(&f, MtkMtpRcTransactionCancelled);
  assert(second != 0 && second != first);
  assert(!MtkMtpCoreAcknowledgeDeviceStatus(&f.Core, first));
  assert(PeekDeviceStatus(&f, MtkMtpRcTransactionCancelled) == second);
  assert(MtkMtpCoreAcknowledgeDeviceStatus(&f.Core, second));
  assert(!MtkMtpCoreAcknowledgeDeviceStatus(&f.Core, second));
  assert(PeekDeviceStatus(&f, MtkMtpRcOk) == 0);

  (void)UsbStage(&f, 5, 10, false);
  UsbStartObject(&f, 6);
  assert(MtkMtpCoreCancel(&f.Core, 6));
  third = PeekDeviceStatus(&f, MtkMtpRcTransactionCancelled);
  assert(third != 0);
  assert(MtkMtpCoreFeedUsbOut(&f.Core, NULL, 0) == MtkMtpProtocolError);
  assert(PeekDeviceStatus(&f, MtkMtpRcTransactionCancelled) == third);
  MtkMtpCoreReset(&f.Core);
  assert(!MtkMtpCoreAcknowledgeDeviceStatus(&f.Core, third));
  assert(PeekDeviceStatus(&f, MtkMtpRcOk) == 0);

  UsbOpen(&f);
  (void)UsbStage(&f, 7, 10, false);
  UsbStartObject(&f, 8);
  assert(MtkMtpCoreCancel(&f.Core, 8));
  afterReset = PeekDeviceStatus(&f, MtkMtpRcTransactionCancelled);
  assert(afterReset != 0 && afterReset != third);
  assert(!MtkMtpCoreAcknowledgeDeviceStatus(&f.Core, third));
  assert(MtkMtpCoreAcknowledgeDeviceStatus(&f.Core, afterReset));
  assert(PeekDeviceStatus(&f, MtkMtpRcOk) == 0);
}

int
main(void)
{
  TestDiscovery(true);
  TestDiscovery(false);
  TestBrowse();
  TestTransfers();
  TestUploadErrors();
  TestCancellationAndReset();
  TestFraming();
  TestUsbOutValid();
  TestUsbOutSealedErrors();
  TestDeviceStatusAcknowledgement();
  puts("MtkUsbMtp core tests passed");
  return 0;
}
