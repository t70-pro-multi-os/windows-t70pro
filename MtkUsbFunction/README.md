# MUSB USB function controller

The KMDF driver is a UFX 1.1 client for EP0, the EP1 bulk IN/OUT pair,
and EP2 interrupt IN. It links the MUSB FunctionCore for PIO transfers
and endpoint halt. The role child requests the V2 Peer.h interface
from the board owner before D0.

The board owner must lease sole function-mode access, drain the prior
owner/DMA/QMU, retain the MMIO mapping and clocks through release, and
qualify the direct mux, sink/UFP, external VBUS, boost off, and data-line
release. Ready returns the provider's current evidence at DISPATCH_LEVEL.
The function child owns GSIV160, an exclusive level line, and masks the
L1 groups until its worker drains the TX, RX and common interrupts.
Whenever the lease's L1 registers answer and an enabled group is
pending, the ISR masks every group and claims the interrupt, also
before EvtInterruptEnable, after the D0 exit mask, after a fault and for
groups it does not own; only a live child queues its DPC. Every L1 write
drops the groups it does not own. EvtInterruptDisable masks again under
the interrupt lock before KMDF disconnects the line. The worker repeats the
connector and BAT0 check before requesting the pull-up. The provider
serializes the SOFTCONN write with lease revocation.

EP0 status and IN transfers retire on the core's bus events. The bulk
queues use the USBFN transfer MDL and move at most one packet per pipe per
pump. Cancel retires an active control transfer with a STALL where safe.
Bulk and interrupt cancellation drain the affected FIFO and interrupt
receipt while preserving the link and data toggle. If the FIFO cannot be
verified idle, the client disconnects before reusing transfer storage.
SET/GET_PIPE_STATE uses the backend's persistent halt and DATA0 reset.
EP2 (0x82) sends one notification packet per request, up to the
descriptor's 1–64 byte limit. The host sets the poll rate with the
descriptor interval (1–255 at full speed and 1–16 at high speed).
The request completes on the interrupt IN receipt. An unstaged
notification can be cancelled without disconnecting.

A controller recovery that would require a board reset belongs to the
role owner. USB charging remains with the connector/charger owner.

Build with the pinned WDK from the repository root.

    python3 Windows/MtkUsbFunction/build.py --output-dir PATH --test

The build produces an unsigned SYS and a link map. The optional test runs
the actual ARM64 transfer callbacks against a synthetic controller, and
the interrupt callbacks against a model of the provider's L1 registers.
Once the board's URS PDO and peer are integrated, --urs-parent-hid renders
an INF for the function child. The USB function composition is configured
separately.
