# T70 Pro USBFN MTP configuration

`configure.py` writes a UTF-16LE Windows Registry Editor file for one PTP/MTP interface. Run it offline and pass the board identity explicitly. The generator requires only Python 3.8 or later.

```sh
python3 configure.py --vid 0x0e8d --pid 0x2008 \
  --manufacturer Teclast --product T70Pro_ROW --output t70-mtp.reg
```

The example uses the stock V1.08 **MTP-only** identity. The archived `vendor_a/etc/init/hw/init.mt6789.usb.rc` sets `0E8D` at lines 7–11 and selects `2008` at lines 168–170 with zero ACM ports. Lines 191–198 bind `ffs.mtp` when its responder is ready. The MTP+ADB and ADB-only rules use `201D` and `201C` respectively at lines 201–203 and 136–138. The script SHA-256 is `407c22a58ad3eb565af7b9bfa6ba9b6ed0aa20458b6560a6c08b6d11708fa32b`.

## Binding on the prepared Pro image

The prepared Windows 11 Pro ARM64 image reports build `26300.9457`. Its active `ControlSet001` has no `Control\USBFN` key. The generator creates an empty `USBFN\Default` key if necessary and preserves any existing default values. The installed UFX opens this key at RVA `0x42DC0` before reading the OEM key, even with default interfaces disabled. ARM64 replay of `UfxRegistryDeviceReadDevice` at RVA `0x45118` succeeded with all default values missing.

The generated file selects `CurrentConfiguration=MtkUsbMtp` and uses `IncludeDefaultCfg=0`. The single entry in `InterfaceList` selects `Interfaces\MtkUsbMtp`. The installed UFX prepends `USBFN\` to that name and passes `USBFN\MtkUsbMtp` to `WdfPdoInitAddHardwareID` at RVA `0x37C40`. The OEM INF matches `USBFN\MTKUSBMTP` using the same identifier in uppercase. The registry interface GUID is `{970AF48D-8898-412F-A0CF-AADF96F4363A}`. [Microsoft USBFN registry layout, pinned revision](https://github.com/MicrosoftDocs/windows-driver-docs/blob/9200c269a81be4c37b92a989e67b0dc64833b7eb/windows-driver-docs-pr/usbcon/usb-registry-settings-for-a-function-controller-driver.md)

The OEM INF uses the inbox USB setup class and inherits `genericusbfn.Install.NT` and `genericusbfn.Install.NT.Services`. The prepared image's `genericusbfn.inf` defines both sections and associates the `genericusbfn` kernel service. The INF SHA-256 is `8c2538a69516754ca4e3d1b23967ac1d1df40fc90168aace7f06ac7cbb3c600d`. The Driver Store and component inventory contain GenericUSBFn and the host-side `wpdmtp.inf`, with no inbox USB MTP responder. [Microsoft INF service association](https://learn.microsoft.com/en-us/windows-hardware/drivers/install/inf-addservice-directive)

## LocalService responder

Package `T70UsbMtp.exe` and the signed catalog with `MtkUsbMtpFunction.inf`. The INF copies the EXE to DIRID 13 and installs a separate demand-start `T70UsbMtp` service as LocalService. The service's unrestricted SID is derived from the uppercase UTF-16LE service name. The child device uses `FILE_DEVICE_SECURE_OPEN` and grants read/write access to that SID and interactive users. Arrival of the OEM interface GUID starts the service. [Microsoft device security](https://learn.microsoft.com/en-us/windows-hardware/drivers/kernel/sddl-for-device-objects) · [Microsoft device-interface service triggers](https://learn.microsoft.com/en-us/windows-hardware/drivers/install/best-practices-win32services-interacting-with-devices)

The responder reads `ExportDirectory`, `Serial`, and optional `ReadOnly` from `HKLM\SYSTEM\CurrentControlSet\Services\T70UsbMtp\Parameters`. Provision those values before publishing the function interface. When the responder opens the device, `IOCTL_GENERICUSBFN_GET_CLASS_INFO` yields the pipe IDs and `IOCTL_GENERICUSBFN_ACTIVATE_USB_BUS` enables bus communication. The responder supplies MTP session, object, and event handling. The still-image interface class `06/01/01` matches the USB model in the host-side `wpdmtp.inf`. [Microsoft GenericUSBFn service flow, pinned revision](https://github.com/MicrosoftDocs/windows-driver-docs/blob/9200c269a81be4c37b92a989e67b0dc64833b7eb/windows-driver-docs-pr/usbcon/user-mode-services-ufx.md)

## Descriptor and control requests

| Endpoint | Transfer | Full speed | High speed |
| --- | --- | --- | --- |
| EP0 | Control | 64 bytes | 64 bytes |
| `0x01` | Bulk OUT | 64 bytes | 512 bytes |
| `0x81` | Bulk IN | 64 bytes | 512 bytes |
| `0x82` | Interrupt IN | 28 bytes, 6 ms | 28 bytes, 4 ms |

`bNumEndpoints=3` counts only non-control endpoints. The EP2 `bInterval` field is 6 at both speeds. The interrupt template encodes `wMaxPacketSize=0x009C`. In the prepared UFX `10.0.26100.1` image, `BuildUfxEndpointDescriptor` at RVA `0x3D120` consumes bit `0x0080` on interrupt endpoints and suppresses speed-based packet-size replacement. The emitted size is `0x001C`. For bulk endpoints, `DescriptorUpdateEndpointDescriptor` at RVA `0x9E90` sets 64 bytes at FS and 512 at HS. Offline ARM64 replay confirmed both speed paths and found that an unmarked interrupt size becomes 1024 at HS, above this controller driver's 64-byte limit. The UFX binary SHA-256 is `f8a4385efe96d6ef59a5e89fc92ab40d9a8e165e01675edc3217481283197d39`. [USB-IF USB 2.0 specification](https://www.usb.org/document-library/usb-20-specification)

`ClassEndpointRequestEnabled` stays `0` globally and on the interface. Still-image class requests use EP0 with the interface recipient. Use the assigned interface number in `wIndex`, which is zero for the single-interface composition. `wValue` is zero.

| Request | `bmRequestType` | `bRequest` | Data stage |
| --- | --- | --- | --- |
| Cancel | `0x21` | `0x64` | 6 bytes OUT, little-endian `0x4001` and 32-bit transaction ID |
| Get Extended Event Data | `0xA1` | `0x65` | IN, bounded by `wLength` |
| Device Reset | `0x21` | `0x66` | None, `wLength=0` |
| Get Device Status | `0xA1` | `0x67` | IN, bounded by `wLength` |

The responder reads the cancel payload on the control pipe, targets the matching transfer's overlapped I/O, and completes the EP0 status handshake IN. Cancellation completion can race with transfer completion. Observe the completion before reusing the request or its buffers, and keep the class setup listener available for Get Device Status. A responder can use `CancelIoEx` on its own transfer requests to accomplish the MTP cancellation. [USB-IF Still Image Capture Device Definition 1.0, §5.2](https://www.usb.org/document-library/still-image-capture-device-definition-10-and-errata-16-mar-2007) · [Microsoft CancelIoEx](https://learn.microsoft.com/en-us/windows/win32/api/ioapiset/nf-ioapiset-cancelioex)

Run the offline registry and descriptor checks with `python3 -B -m unittest -v` from this directory.
