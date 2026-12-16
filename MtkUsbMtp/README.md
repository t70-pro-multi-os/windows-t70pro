# T70 Pro Windows USB file transfer

The ARM64 T70UsbMtp responder uses the USB function controller provided by
the full-Windows URS profile. The USBFN configuration creates
USBFN\MTKUSBMTP. The function INF inherits the signed inbox GenericUSBFn
driver and starts T70UsbMtp as LocalService when the function interface
arrives.

The responder supports an MTP session with a logical store, folder and file
enumeration, metadata, object and partial-object reads, uploads, deletion,
and object events. It exports one explicitly configured local directory.
An upload is published by renaming its staging file after the complete data
phase. Folder deletion uses the filesystem's empty-directory operation.
Whole-file USB transfers use the standard 32-bit container length.

## Build and test

Run the pinned SDK build from the repository root.

    python3 Windows/MtkUsbMtp/build.py --output-dir PATH --test

The build verifies the ARM64 executable and its Windows imports. Tests
exercise MTP framing, enumeration, reads and uploads, transport
cancellation, and the file store with simulated Windows file handles.
The package includes the unsigned OEM INF and the two offline registry
generators. The optional Windows filesystem smoke test takes a scratch
directory and tests the backend with real local file handles.

    .\T70MtpFileSmoke.exe D:\TestScratch

## Provision a full-Windows test installation

The T70 install kit can provision this function during Setup. Supply the
legacy Setup boot image and the full-Windows URS boot image to the kit
builder, and include the signed MTP function package. Setup configures
the dedicated ProgramData transfer folder and records the USB composition
in the new Windows registry. The full-Windows firmware profile is used
when booting the installed Windows. [Install kit](../Setup/README.md)

For a manually provisioned test image:

1. Build the T70 full-Windows ACPI profile with T70_WINDOWS_URS=1 and stage
   the signed connector, role controller, host and function controller
   packages. The OEM function package also needs a signed catalog.
2. Choose and create the local export directory. Grant the T70UsbMtp
   service SID below access to the chosen directory. Use modify access
   for bidirectional transfer or read access with the read-only service
   setting.
3. Generate and apply the registry settings before loading the function
   PDO, then stage the OEM function INF. Retain the configured serial
   across service updates. [Descriptor and binding details](CONFIGURATION.md)

The command below grants modify access to the directory explicitly chosen
in PowerShell.

    $directory = 'D:\T70Transfer'
    New-Item -ItemType Directory -Path $directory -Force
    $sid = 'S-1-5-80-1219649311-3551544549-2997892932-493782532-1975023645'
    icacls $directory /grant ('*{0}:(OI)(CI)M' -f $sid)

Generate the stock MTP-only composition and the local service settings.
Run these from the driver package directory.

    python configure.py --vid 0x0e8d --pid 0x2008 --manufacturer Teclast --product T70Pro_ROW --output usbfn.reg
    python configure_service.py --export-directory 'D:\T70Transfer' --output service.reg

The same executable can run interactively against a selected directory.

    .\T70UsbMtp.exe --console 'D:\T70Transfer' device-serial --read-only

Physical PC enumeration, live transfers, and suspend and reconnect behavior
require verification on the tablet.
