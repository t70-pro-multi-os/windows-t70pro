# MT6789 Windows display-only driver

`MtkDisplay.sys` is a software display-only miniport for an inherited BGRX8
scanout. It is based on Microsoft's MIT-licensed KMDOD DDI/mode-management
code, pinned in `upstream.json`. All sources and outputs stay in builder.

The driver binds only to `ACPI\HANA678E`: GPU0 is the panel's one display
adapter. `maliwddm` binds the same device and ranks higher, so this driver runs
only where `maliwddm` is not installed. If neither is there, or the bound driver
fails to start, Windows draws through Microsoft Basic Display on
`ROOT\BasicDisplay`. GPU0's `_DEP` starts SPM0 first, so the set also needs
MtkSpm. Start validates the exact `_HID`
and a bounded 48-byte `DFBI` buffer, then calls
`DxgkCbAcquirePostDisplayOwnership`. Base, pitch, size, geometry and byte order
must agree with the POST owner. No panel, DSI, GPU, clock, PHY or secure-monitor
register address is guessed. GOP publishes this information only at EBS after
live DT/reservation, owned mode and uncached memory-attribute checks. The GOP
producer is included in the FV and retries after runtime-FDT publication.
It only publishes validated live geometry at EBS; stock LK video tags alone
provide no pitch/format. Without a valid record the start fails at the handoff
check and Microsoft Basic Display draws.

Implemented paths:

- Reserve/map the validated POST framebuffer as UC, keep the POST image until
  WDDM commits a mode or changes source visibility, maintain black output while
  hidden, and release the mapping on stop.
- One internal target at the inherited native resolution; native and transposed
  32-bit source modes. Validate pinned modes and transformations before changing
  the active mapping. Unsupported modes preserve the existing framebuffer.
- Synchronous software present with 0/90/180/270 degree counter-clockwise rotation,
  scroll destinations, dirty rectangles, a full repaint after visibility/mode
  changes, and bounded work for overlapping rectangles. Snapshot and validate
  every rectangle before any write; probe/lock/map the complete pitched source
  and unwind allocations/MDLs on failures.
- A passive-level per-device mutex serializes level-zero presents with mode,
  visibility and lifecycle updates. Crash-display callbacks remain nonpaged and
  never wait for that mutex.
- Child/status/capability, software-pointer fallback, crash screen, black POST
  ownership handback, and repeated stop. No fake interrupts, threads or VSync
  timings. No async completion is advertised. GPU0 lists the Mali interrupts, and
  Windows starts a miniport there only with an interrupt routine: the sample's
  routine is registered and claims none, as nothing unmasks a GPU source.

Valid D1/D2/D3 notifications succeed while blanking and unmapping the inherited
buffer. All scanout writes, including crash writes, stay gated. A bound source
has a best-effort paged shadow in physical orientation (width × height × 4).
Each validated present updates it even with the monitor off. An explicit hide,
path removal or rotation change invalidates the previous image. On a visible,
validated D0 the last valid image is copied to the new pitch without waiting
for another present. The next present still repaints the whole display.
Without a shadow, gated frames are counted as dropped and a new present is
required. Stop and removal release the shadow.

A D0 transition calls `DxgkCbAcquirePostDisplayOwnership` and validates
fresh ACPI/layout data before mapping again, including adapter and monitor
ordering. When Dxgk has no current POST mode (failure or `Width` 0, normal outside
hibernate resume) the validated DFBI describes the scanout. Start and D0 accept the boot-time `D3DDDI_ID_UNINITIALIZED` target
and ignore an `R8G8B8` report. D0 to D0 changes nothing, and visibility requested
without a child D0 notification brings the scanout back. A failed reacquisition
stays unmapped and reports the actual status. A later D0 or visibility-on
request can retry the check without reusing the rejected geometry. Native
geometry changes are rejected until mode rebuilding is supported.
The driver can operate the panel backlight when its ACPI device owns the
DISP_PWM0 window and firmware leaves the PWM clocks and waveform active.
It exposes the WDDM version 1 and 2 brightness interfaces for the internal
target. Both firmware defaults use the inherited startup duty. Version 2
provides timed percentage ramps for Windows ambient-light brightness.
A new brightness request or display power transition cancels an older ramp.
Source hide and monitor or adapter D1–D3 set the owned PWM duty to zero.
Brightness changes received while dark update the saved level. The driver
restores it after visible D0 scanout is ready, or on POST handback with the
PWM clock available. A clock or readback failure leaves restoration pending
for a later D0, visibility notification or brightness request. Adapter stop
releases the PWM mapping. The platform boot path supplies panel and DSI
initialization.

Build: `../.venv/bin/python Windows/build.py --display` from the repository root
(use `/home/builder/teclast-t70pro/.venv/bin/python` for this workspace).
Tests: the same command with `--test`; the runner acquires the shared build lock.
The portable copy engine is run with ASan/UBSan. Actual ARM64 production DOD
callbacks run under Unicorn with kernel/Dxgk/ACPI/MDL mocks, including mode
creation, commit, four rotations, bad ACPI/layouts, pool/MDL/map failures,
crash output, and lifecycle cleanup. The PWM suite exercises inherited timing,
commit and rollback. The ARM64 test also exercises both brightness interfaces,
smooth transitions, power-state and clock guards, and interface lifetime.
Golden pixel matrices anchor rotation to
the documented Windows direction. Exception dispatch itself is not emulated;
Windows SEH and real concurrent scheduling require Windows validation.

The package is unsigned. Windows on the tablet loaded 0.1.3.0 to 0.1.4.1 from
2026-12-11 to 12-15, on the display node that GPU0 has replaced: 0.1.3.0 failed
its start with 0xC00000E5, 0.1.4.0 ended in Code 43, and no scanout is recorded.
This version, InfVerif/HLK, performance, real IRQs and panel state are untested.
No installation or tablet state change is part of these offline commands.

Sources:
- https://github.com/microsoft/Windows-driver-samples/tree/47e616d951b7a5aa379d7727d394d9ddc08ebd3b/video/KMDOD
- https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/nc-d3dkmddi-dxgkddi_presentdisplayonly
- https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmdt/ne-d3dkmdt-_d3dkmdt_vidpn_present_path_rotation
- https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/dispmprt/nc-dispmprt-dxgkcb_acquire_post_display_ownership

## Display power diagnostics

The service key `HKLM\SYSTEM\CurrentControlSet\Services\MtkDisplay` contains
two best-effort REG_BINARY values. `MtkDisplayStart` records startup, and
`MtkDisplayPower` holds eight 112-byte little-endian entries. The sequence
starts at 1. A zero sequence marks an unused slot. The driver takes each
snapshot under the present mutex and writes it after releasing the mutex.
No pixels are written to the registry.

| Byte offset | Fields in order (32 bits unless indicated) |
| --- | --- |
| 0 | Version 1, sequence, event (1 adapter, 2 child, 3 visibility), requested state or visibility, power action |
| 20 | Adapter and monitor DEVICE_POWER_STATE, flags (1 mapped and ready, 2 hidden, 4 allocated, 8 valid frame, 16 bound) |
| 32 | Resume NTSTATUS, MTK_START_STEP, MTK_CHECK_STEP, check NTSTATUS, POST NTSTATUS |
| 52 | POST width, height, pitch, physical base (64 bits) |
| 72 | DFBI width, height, pitch, POST format, DFBI base (64 bits) |
| 96 | Successful presents, presents copied only to the shadow, drops, restores |

A zero step means no check was made. The check and POST fields are meaningful
only for steps reached. The POST fields are captured before any DFBI fallback.
A successful adapter check with the monitor still off does not map or relight
the display. Check the next child or visibility event for the ready flag and
a change in the restore count. These counters cover one driver start.

## Direct3D 11 and 12 software execution

`DirectX.cxx` builds `Windows/Build/MtkDirectX.exe`, an ARM64 Windows application.
It explicitly selects Microsoft WARP (CPU) for D3D11 and D3D12. It compiles HLSL
vertex/pixel shaders, draws a full-screen triangle into a 64x64 RGBA target and
checks every staging/readback pixel. D3D12 records real resource transitions and
copy commands and waits for a queue fence before mapping. A timeout, device
removal or unconfirmed completion prevents reuse/release of submitted resources
until process teardown. Win32 failures with an empty last-error code remain errors.

```sh
# builder, repository root; existing SDK/toolchain only
../.venv/bin/python Windows/MtkDisplay/build-directx.py
# Windows ARM64, after the platform actually boots and provides a display
MtkDirectX.exe
MtkDirectX.exe --show11
MtkDirectX.exe --show12
```

The optional window paths present a flip-discard double-buffered DXGI swap chain
for ten seconds, or until closed. No argument runs both offscreen draw/readback
checks. Exit 0 means both checks succeeded in that execution; 1 means failure;
64 means invalid arguments. DLL availability and feature creation errors are
returned unchanged. D3D12 WARP availability depends on the Windows image; no
Windows optional component is installed by the build or app.

The build verifies real ARM64 PE imports, including the SDK's ordinal import for
D3D12CreateDevice. The production pixel validator passes 6,188 ASan/UBSan checks;
the actual ARM64 app runs through 57 success/failure scenarios with explicit
Win32/DXGI/D3D/COM mocks. Those mocks validate API ordering, barriers, fence-before-
map, presentation, cleanup and in-flight resource retention. They do not execute
HLSL, WARP, a Windows runtime or the Mali GPU. Reports are
`Windows/Build/directx-{verification,tests}.json`.

This supplies an explicit software DirectX consumer and a future runtime check.
It does not turn the display-only driver into a Mali render driver or make every
application select WARP. Mali acceleration still requires a WDDM render miniport
and matching D3D user driver (scheduling, GPU MMU/contexts, shader compiler,
resource management, synchronization and power/reset). The stock Linux kbase
module and Android EGL/Vulkan binaries use different kernel/runtime interfaces.

Direct3D references:
- https://learn.microsoft.com/en-us/windows/win32/direct3d12/creating-a-basic-direct3d-12-component
- https://learn.microsoft.com/en-us/windows/win32/direct3d12/readback-data-using-heaps
- https://learn.microsoft.com/en-us/windows/win32/direct3d12/user-mode-heap-synchronization
