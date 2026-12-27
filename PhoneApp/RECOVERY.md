# Cellular recovery and verification

Use the existing Windows repository in its parent firmware checkout on the Linux ARM64 builder. Run these commands at the Windows repository root. Keep the working tree and all toolchain inputs shared with the existing driver builds.

## WPF SDK

Use the shared Linux ARM64 SDK in `~/work/dotnet`. Restore [Microsoft .NET SDK 10.0.405](https://builds.dotnet.microsoft.com/dotnet/Sdk/10.0.405/dotnet-sdk-10.0.405-linux-arm64.tar.gz) from the official archive if absent. Match the SHA-512 from the [release metadata](https://dotnetcli.blob.core.windows.net/dotnet/release-metadata/10.0/releases.json) before extracting. The verified SDK payload digest was `edd11c67120c01ca567547f5eaf018fbff6dad7f3bf09b2528b81f4e52c99aec931be3a486552578b988937ef3fabf7a097e9d9fdc91473c79503ae3cee8d7bb`. Remove the temporary archive after extracting it. The build uses NuGet.org to restore the matching Windows Desktop and win-arm64 runtime packs and the Windows 10.0.26100 SDK targeting package for WinRT. `EnableWindowsTargeting` is enabled for the cross-build. SDK state and NuGet packages stay with the shared SDK. Project intermediates and the published application go under the chosen output directory.

## Inputs

Use the SDK and WDK 10.0.26100 packages pinned in `prepare-toolchain.py`, Clang with the MSVC target, LLD, LLVM tools including llvm-rc, GCC with ASan and UBSan, and the existing Python environment with pefile, Unicorn and Pillow. Restore the following Visual Studio 2022 14.44.35207 payloads if missing. Each link includes the archive SHA-256 in the directory immediately preceding the file name. Verify the digest before extracting the Contents/VC/Tools/MSVC tree into its directory.

- [CRT headers](https://download.visualstudio.microsoft.com/download/pr/c610cd8c-801b-44b8-a80a-82cc382aeb43/852382a9aa73502b7849c1bcadfb603ba7175c4e8b60e6aba03c7de711d4ece5/Microsoft.VC.14.44.17.14.CRT.Headers.base.vsix) go in `Toolchain/msvc-crt-include`.
- [ARM64 desktop CRT](https://download.visualstudio.microsoft.com/download/pr/67cf767c-5e71-47c2-a54a-cd5631e28942/ba1aeca6d6470d2b3b318ec7bffb3e61f9a736cfb76d8a7d18e004a8e7c26651/Microsoft.VC.14.44.17.14.CRT.ARM64.Desktop.base.vsix) goes in `Toolchain/msvc-crt-desktop-arm64`.
- Keep the read-only stock speaker fixture with the existing firmware inputs. Its expected SHA-256 is `4bb530416e53d20bdb4e42fd63a77e04c7d1aa26ced0c24404752bf967385bd5`. It is only used for the speaker tests and optional audio staging. Omit the fixture argument and the entire `--stock-acf` option if it is unavailable. The resulting audio package leaves the speakers disabled.

## Windows Phone Service

The Windows 11 ARM64 26300.9457 install image was inspected offline. Both Home and Pro register `PhoneSvc` with `PhoneService.dll` and `TapiSrv` with `tapisrv.dll` in the SYSTEM hive. Both include `PhoneProviders.dll` and `PhoneOm.dll`. Neither includes `MSRil.sys`, `RilProxy.dll`, `IhvRilProxy.dll`, or `CellularAPI.dll`. The service's internal factory loader uses COM. A public contract for supplying a modem-backed PhoneSvc line was not found in the Windows SDK or WDK. Microsoft documents the [IHV RIL requirement for mobile phone functions](https://learn.microsoft.com/en-us/windows-hardware/test/hlk/testref/mobile-broadband-testing-prerequisites) and [TAPI provider loading by TapiSrv](https://learn.microsoft.com/en-us/windows/win32/tapi/tapi-server) separately.

Use native 64-bit PowerShell to check the services and files on the installed Windows build. These commands read system configuration and file presence.

```powershell
Get-Service -Name PhoneSvc, TapiSrv, WwanSvc, SmsRouter |
    Select-Object Name, Status

foreach ($name in 'PhoneSvc', 'TapiSrv') {
    $key = "HKLM:\SYSTEM\CurrentControlSet\Services\$name\Parameters"
    Get-ItemProperty -LiteralPath $key -Name ServiceDll |
        Select-Object PSPath, ServiceDll
}

$system32 = Join-Path $env:SystemRoot 'System32'
foreach ($file in 'PhoneService.dll', 'PhoneProviders.dll', 'PhoneOm.dll',
                  'drivers\MSRil.sys', 'RilProxy.dll', 'IhvRilProxy.dll', 'CellularAPI.dll') {
    [pscustomobject]@{
        Component = $file
        Present = Test-Path -LiteralPath (Join-Path $system32 $file) -PathType Leaf
    }
}
```

Both editions register the `Windows.ApplicationModel.Calls.VoipCallCoordinator` runtime class in `VoipRT.dll`. [The optional MSIX](Package/README.md) provides the application identity for this API. The bridge reports the current modem call to PhoneSvc through its [documented app call API](https://learn.microsoft.com/en-us/uwp/api/windows.applicationmodel.calls.voipcallcoordinator). On Windows 11 24H2 and later it uses the outgoing-call options API, which documents the `voipCall` capability. A registered runtime class establishes availability in the image. Package activation and call control still require runtime verification.

Verify a new incoming and outgoing call on each SIM after launching the packaged app. Confirm that Windows reports the correct slot, routes each answer, reject and end action to that same call, and clears the system call session on modem disconnect. Also cover an old system action arriving after a SIM or call change, failure to activate the Windows API, and switching audio routes in the WPF call screen. An open WPF process is needed to observe the modem.

## Build and test

Choose an unused output directory. The scripts refuse to overwrite packages. Use the repository environment with the shared toolchain already prepared.

```sh
export PYTHONDONTWRITEBYTECODE=1
out="$HOME/out/cellular"
mkdir -p "$out"
export TMPDIR="$out"
python="$(realpath ../..)/.venv/bin/python"
acf="$(realpath ../..)/analysis/stock-binaries/vendor_a_firmware/aw882xx_acf.bin"
"$python" PhoneApp/build.py --output-dir "$out/app"
"$python" PhoneApp/Tests/SmsTest.py
"$python" PhoneApp/Tests/BridgeTest.py
"$python" MtkWwan/test-package.py
"$python" MtkWwan/test-ring.py
"$python" MtkWwan/build-mdm.py --test-cooling --output-dir "$out/mdm"
"$python" MtkAudio/test-audio-config.py --linux-system-sanitizers "$acf"
"$python" MtkAudio/test-audio-config.py --linux-system-thread-sanitizer "$acf"
"$python" MtkAudio/build.py --output-dir "$out/audio" --stock-acf "$acf"
```

For a differential test, set VENDOR_IMG to the existing stock vendor.img in the Android vendor inputs, then run `"$python" MtkWwan/Tests/VoiceHalTest.py "$VENDOR_IMG"`. This requires dump.erofs. It reads the matching library into memory, emulates its serializers using fixed route and controller inputs, and compares wired and speaker frames with the driver. No vendor binary is saved. See [the protocol notes](../MtkWwan/VOICE.md) for the modeled assumptions.

The executable is `app/Cellular.exe`. The modem and audio packages are unsigned. Do not distribute the stock fixture. The build does not install anything. Remove the temporary build outputs after verification.

The app build tests call actions, simulated voice leases, the ARM64 KS interface and the native bridge. It checks the Windows GUI apphost, icon, DPI and privilege manifest, the bundled desktop runtime and the exact native DLL. The SMS and bridge suites exercise per-slot calls, messages and the managed/native ABI under mocks. This is an independent app. Do not use the setup kit's /register command.

## Optional UI checks

Use `"$python" PhoneApp/build.py --preview-test --output-dir "$out/ui"` to produce a separate test executable. Run `Preview.exe` only in a disposable Windows ARM64 test environment with Korean and Segoe fonts. The test uses the production WPF visual tree with synthetic SIM states and writes six PNGs in its current directory. The test entry point does not open the phone interface. Never ship that build. The preview was also exercised with ARM64 Wine, Xvfb, the Korean Windows fonts and ReadyToRun disabled in the disposable test environment. Wine needed full bundle extraction for that test. Normal publication extracts only native dependencies.

Neither emulation nor rendering proves device registration, live SMS delivery, audible speech or Windows screen-off behavior. Remove the temporary render environment and test outputs once reviewed.
