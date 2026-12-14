// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_AFE_DL1_INTERRUPT_H
#define MTK_AFE_DL1_INTERRUPT_H
#include "WaveCyclicService.h"
/* Whole AFE MCU interrupt-domain ownership is REQUIRED, not merely ownership of
 * DL1/bit0. All other memifs and firmware/DSP users must be independently ruled
 * out before connecting this ISR. Stock clears all selected MCU bits, including
 * named IRQ31; this port intentionally reproduces that algorithm, not an
 * unproved selective W1C optimization. No other client's notification is routed.
 * Nonpaged stable context/providers, ordered synchronous 32-bit register I/O at
 * device DIRQL. OS ISR serialization plus external removal/rundown required.
 * Read/write callbacks report exact complete success (zero), never pending.
 * This is an actual ISR entry but does not call IoConnectInterruptEx or enable
 * hardware. Notify precedes clear as in stock. A later write failure can follow
 * notification; Faulted latches to prevent duplicate notification on retry.
 * Every selected status bit is cleared even when notification is refused. Once
 * Faulted, the ISR never notifies: it disables only the owned IRQ0, IRQ13 and
 * IRQ14 enables and clears all selected status bits, claiming the line when
 * it did so, so a faulted level source cannot storm. Removed forbids all register access; the
 * owner publishes it before Faulted. Integration must still disconnect/recover
 * a faulted source. No automatic reset.
 * IRQ31 physical meaning/concurrent-clear behavior remain source-derived, not
 * separately hardware-tested. Do not attach to a shared/partially owned domain.
 */
struct MTK_AFE_DL1_INTERRUPT {
 void *IoContext;
 NTSTATUS (*Read32)(void *,ULONG,ULONG *);
 NTSTATUS (*Write32)(void *,ULONG,ULONG);
 MTK_WAVECYCLIC_SERVICE *Service;
 bool DomainExclusive; // established by real adapter, not user-controlled proof
 volatile LONG Faulted;
 ULONG LastMask;
 // Written by the ISR, read by diagnostics outside the interrupt lock: both
 // only through interlocked operations.
 volatile LONG LastError;
 void (*OnFault)(void *,NTSTATUS)=nullptr;
 void *FaultContext=nullptr;
 volatile LONG Removed=0; // set before Faulted on surprise removal; no MMIO after
 volatile LONG *AccessClosed=nullptr; // owner's mapped-access gate during adapter sleep
 // Microphone: the VUL12 capture stream's service, attached and detached
 // only under this interrupt's lock while IRQ13 runs (stock irq_data
 // MT6789_IRQ_13 for VUL12). A refused notification turns IRQ13 off, detaches
 // and latches CaptureFaulted without faulting the speaker path. The service
 // storage outlives every attachment that was not detached under the lock.
 MTK_WAVECYCLIC_SERVICE *CaptureService=nullptr;
 volatile LONG CaptureFaulted=0;
 // FM receiver: the VUL2 (UL3) capture stream's service, the same contract
 // on IRQ14 (stock irq_data MT6789_IRQ_14 for VUL2). IRQ14 is routed to the
 // AP (AFE_IRQ_MCU_EN bit 14) only while that stream runs, so outside it an
 // IRQ14 status bit is never selected and never claimed. A refused
 // notification turns IRQ14 off, detaches and latches FmFaulted.
 MTK_WAVECYCLIC_SERVICE *FmService=nullptr;
 volatile LONG FmFaulted=0;
 // Diagnostic counters (MtkRenderDiag): every call, IRQ0 (DL1) events,
 // calls that found no selected status bit (returned FALSE), IRQ14 (VUL2)
 // events.
 volatile LONG Calls=0,Dl1=0,Unclaimed=0,Fm=0;
};
BOOLEAN MtkAfeDl1Interrupt(PKINTERRUPT Interrupt,void *Context);
#endif
