/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_USB_FUNCTION_CORE_H
#define MTK_USB_FUNCTION_CORE_H

#include <stdbool.h>
#include <stdint.h>

#define MTK_MUSB_FUNCTION_EP0_PACKET 64U
#define MTK_MUSB_FUNCTION_BULK_IN 0x81U
#define MTK_MUSB_FUNCTION_BULK_OUT 0x01U
#define MTK_MUSB_FUNCTION_INTERRUPT_IN 0x82U
#define MTK_MUSB_FUNCTION_INTERRUPT_MAX_PACKET 64U
#define MTK_MUSB_FUNCTION_NO_ADDRESS 0xffU

/* Set all these bits freshly for Connect. The caller owns the controller and
 * has drained its previous owner, DMA and QMU. Clocks and the USB2 PHY are
 * live in B-device mode. The connector owner has independently verified
 * Type-C UFP, the direct data route, external VBUS, boost off and release of
 * D+/D- by charger detection. The function stack has requested the pull-up. */
enum {
  MtkMusbFunctionExclusive = 1U << 0,
  MtkMusbFunctionPhyReady = 1U << 1,
  MtkMusbFunctionConnectorReady = 1U << 2,
  MtkMusbFunctionPullupRequested = 1U << 3,
  MtkMusbFunctionConnectReady = 0x0fU
};

typedef enum {
  MtkMusbFunctionOk,
  MtkMusbFunctionInvalid,
  MtkMusbFunctionNotReady,
  MtkMusbFunctionBusy,
  MtkMusbFunctionStale,
  MtkMusbFunctionBufferTooSmall,
  MtkMusbFunctionUnsupported,
  MtkMusbFunctionProtocolError,
  MtkMusbFunctionIoError,
  MtkMusbFunctionHalted
} MTK_MUSB_FUNCTION_RESULT;

typedef enum {
  MtkMusbFunctionSpeedUnknown,
  MtkMusbFunctionFullSpeed,
  MtkMusbFunctionHighSpeed
} MTK_MUSB_FUNCTION_SPEED;

/* Ordered, width-specific accesses to offsets in the MUSB core. FIFO
 * accesses repeatedly use the same byte address. A failed write may have
 * taken effect. All MMIO calls require the same continuing controller lease
 * and caller serialization
 * with every user of these registers and INDEX. The caller owns MTK L1INTM:
 * enable only TX/RX/common for this PIO client, and do not pre-acknowledge
 * the common/TX/RX status consumed by Service. */
typedef struct {
  void *Context;
  bool (*Read8)(void *Context, uint32_t Offset, uint8_t *Value);
  bool (*Read16)(void *Context, uint32_t Offset, uint16_t *Value);
  bool (*Write8)(void *Context, uint32_t Offset, uint8_t Value);
  bool (*Write16)(void *Context, uint32_t Offset, uint16_t Value);
} MTK_MUSB_FUNCTION_IO;

enum {
  MtkMusbFunctionEventReset = 1U << 0,
  MtkMusbFunctionEventDetach = 1U << 1,
  MtkMusbFunctionEventSetup = 1U << 2,
  MtkMusbFunctionEventControlIn = 1U << 3,
  MtkMusbFunctionEventControlOutReady = 1U << 4,
  MtkMusbFunctionEventControlStatus = 1U << 5,
  MtkMusbFunctionEventControlAborted = 1U << 6,
  MtkMusbFunctionEventBulkIn = 1U << 7,
  MtkMusbFunctionEventBulkOutReady = 1U << 8,
  MtkMusbFunctionEventSuspend = 1U << 9,
  MtkMusbFunctionEventResume = 1U << 10,
  MtkMusbFunctionEventInterruptIn = 1U << 11
};

typedef struct {
  uint64_t BusToken;
  /* SetupToken identifies Setup. ControlToken identifies a control data or
   * status event, or an abort. Status and the next Setup can arrive together. */
  uint64_t SetupToken;
  uint64_t ControlToken;
  uint32_t Flags;
  MTK_MUSB_FUNCTION_SPEED Speed;
  uint8_t Setup[8]; /* Wire order, unchanged. */
} MTK_MUSB_FUNCTION_EVENTS;

typedef enum {
  MtkMusbFunctionAwaitSetup,
  MtkMusbFunctionControlDataIn,
  MtkMusbFunctionControlOutUnarmed,
  MtkMusbFunctionControlDataOut,
  MtkMusbFunctionControlNeedsStatusIn,
  MtkMusbFunctionControlStatus
} MTK_MUSB_FUNCTION_CONTROL_PHASE;

/* Embedded state. Initialize once while unowned; the fields are private to
 * the engine. Control and bus tokens remain distinct across reconnects. */
typedef struct {
  MTK_MUSB_FUNCTION_IO Io;
  uint64_t BusToken;
  uint64_t SetupToken;
  MTK_MUSB_FUNCTION_CONTROL_PHASE ControlPhase;
  MTK_MUSB_FUNCTION_SPEED Speed;
  uint16_t ControlRemaining;
  uint16_t BulkPacket;
  uint16_t InterruptPacket;
  uint8_t SetupAddress;
  uint8_t PendingAddress;
  bool SetupNoDataIn;
  bool ControlInPending;
  bool ControlStatusIrq;
  bool BulkInPending;
  bool InterruptInPending;
  bool Claimed;
  bool Connected;
  bool Suspended;
  bool Faulted;
} MTK_MUSB_FUNCTION;

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionInitialize(MTK_MUSB_FUNCTION *Core, const MTK_MUSB_FUNCTION_IO *Io);

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionConnect(MTK_MUSB_FUNCTION *Core, uint32_t Prerequisites);

/* Keep the controller clocked and owned until Disconnect succeeds. If an
 * I/O error prevents clearing the pull-up, the platform must isolate the
 * controller before transferring ownership. */
MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionDisconnect(MTK_MUSB_FUNCTION *Core);

/* CableValid includes the connector's current data role and external VBUS.
 * Detach wins over reset; either invalidates all existing transfers. Drain
 * Service once more after a reset for any SETUP already buffered by hardware.
 * Busy and BufferTooSmall do not consume a packet. */
MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionService(MTK_MUSB_FUNCTION *Core, bool CableValid,
                       MTK_MUSB_FUNCTION_EVENTS *Events);

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionAcceptControlOut(MTK_MUSB_FUNCTION *Core, uint64_t SetupToken);

/* The final OUT packet is copied but its RXPKTRDY remains held until the
 * caller authorizes status IN or stalls. Length receives the packet size. */
MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionReadControlOut(MTK_MUSB_FUNCTION *Core, uint64_t SetupToken,
                              uint8_t *Data, uint16_t Capacity, uint16_t *Length);

/* Last arms hardware status OUT as part of the final data packet. If the
 * response is shorter than wLength and ends on 64 bytes, submit the full
 * packet with Last=false and then submit a data ZLP with Last=true. */
MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionWriteControlIn(MTK_MUSB_FUNCTION *Core, uint64_t SetupToken,
                              const uint8_t *Data, uint16_t Length, bool Last);

/* A valid standard SET_ADDRESS requires its matching 0..127 address.
 * For all other requests pass MTK_MUSB_FUNCTION_NO_ADDRESS. The MUSB sends
 * the status ZLP and Service writes FADDR after status completion. */
MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionArmStatusIn(MTK_MUSB_FUNCTION *Core, uint64_t SetupToken, uint8_t Address);

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionStallControl(MTK_MUSB_FUNCTION *Core, uint64_t SetupToken);

/* One single-buffered bulk pair; 64-byte FS or 512-byte HS MAXP. In the
 * T70 8192-byte SRAM, EP0 uses 0x000-0x03f, the stock allocator starts
 * at 0x200, EP1 TX uses 0x200-0x3ff, and EP1 RX uses 0x400-0x5ff.
 * EP2 TX reserves 0x600-0x63f for interrupt IN. Enable on configuration
 * and disable on deconfiguration; reset automatically disables the pair. The
 * caller retires outstanding bulk requests on disable, detach or reset. */
MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionConfigureBulk(MTK_MUSB_FUNCTION *Core, uint64_t BusToken, bool Enable);

/* Caller keeps transfer ownership until the BulkIn event. Both calls accept
 * a zero-byte packet. An undersized OUT buffer gets the needed packet length
 * with the FIFO and RXPKTRDY intact. A bulk protocol error leaves the
 * packet unconsumed; disable the pair to retire it before reconfiguration. */
MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionWriteBulkIn(MTK_MUSB_FUNCTION *Core, uint64_t BusToken,
                           const uint8_t *Data, uint16_t Length);

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionReadBulkOut(MTK_MUSB_FUNCTION *Core, uint64_t BusToken,
                           uint8_t *Data, uint16_t Capacity, uint16_t *Length);

/* EP2 IN is single-buffered and supports one transaction with a descriptor
 * wMaxPacketSize from 1 through 64 at either speed. Retire requests before
 * disabling with zero. Disable before applying a different packet size.
 * A submitted packet is owned until the InterruptIn event, reset or detach. */
MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionConfigureInterruptIn(MTK_MUSB_FUNCTION *Core, uint64_t BusToken,
                                    uint16_t MaxPacket);

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionWriteInterruptIn(MTK_MUSB_FUNCTION *Core, uint64_t BusToken,
                                const uint8_t *Data, uint16_t Length);

/* Cancel a configured EP1 OUT, EP1 IN or EP2 IN transfer under the
 * caller's endpoint/INDEX serialization, including during link suspend.
 * Success drains that FIFO and its interrupt receipt, retaining the link,
 * endpoint configuration, halt and data toggle. Busy leaves a pending
 * reset/detach to Service. An unprovable FIFO state faults the core. */
MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionAbortEndpoint(MTK_MUSB_FUNCTION *Core, uint64_t BusToken, uint8_t EndpointAddress);

/* Addresses: bulk IN/OUT and interrupt IN. SENDSTALL is the halt state;
 * EP0 uses StallControl. Setting halt on an active IN packet or buffered
 * OUT data returns Busy. Drain these before retrying. Clearing always
 * restarts at DATA0; it keeps loaded packets, except an OUT packet that
 * raced setting halt. */
MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionGetHalt(MTK_MUSB_FUNCTION *Core, uint64_t BusToken,
                       uint8_t EndpointAddress, bool *Halted);

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionSetHalt(MTK_MUSB_FUNCTION *Core, uint64_t BusToken,
                       uint8_t EndpointAddress, bool Halted);

#endif
