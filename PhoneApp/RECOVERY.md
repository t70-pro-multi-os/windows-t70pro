# Cellular recovery and verification

Use the existing Windows repository in its parent firmware checkout on the Linux ARM64 builder. Run these commands at the Windows repository root. Keep the working tree and all toolchain inputs shared with the existing driver builds.

## Inputs

Use the SDK and WDK 10.0.26100 packages pinned in `prepare-toolchain.py`, Clang with the MSVC target, LLD, LLVM tools including llvm-rc, GCC with ASan and UBSan, and the existing Python environment with pefile, Unicorn and Pillow. Restore the following Visual Studio 2022 14.44.35207 payloads if missing. Each link includes the archive SHA-256 in the directory immediately preceding the file name. Verify the digest before extracting the Contents/VC/Tools/MSVC tree into its directory.

- [CRT headers](https://download.visualstudio.microsoft.com/download/pr/c610cd8c-801b-44b8-a80a-82cc382aeb43/852382a9aa73502b7849c1bcadfb603ba7175c4e8b60e6aba03c7de711d4ece5/Microsoft.VC.14.44.17.14.CRT.Headers.base.vsix) go in `Toolchain/msvc-crt-include`.
- [ARM64 desktop CRT](https://download.visualstudio.microsoft.com/download/pr/67cf767c-5e71-47c2-a54a-cd5631e28942/ba1aeca6d6470d2b3b318ec7bffb3e61f9a736cfb76d8a7d18e004a8e7c26651/Microsoft.VC.14.44.17.14.CRT.ARM64.Desktop.base.vsix) goes in `Toolchain/msvc-crt-desktop-arm64`.
- Keep the read-only stock speaker fixture with the existing firmware inputs. Its expected SHA-256 is `4bb530416e53d20bdb4e42fd63a77e04c7d1aa26ced0c24404752bf967385bd5`. It is only used for the speaker tests and optional audio staging. Omit the fixture argument and the entire `--stock-acf` option if it is unavailable. The resulting audio package leaves the speakers disabled.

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
"$python" MtkWwan/test-package.py
"$python" MtkWwan/test-ring.py
"$python" MtkWwan/build-mdm.py --test-cooling --output-dir "$out/mdm"
"$python" MtkAudio/test-audio-config.py --linux-system-sanitizers "$acf"
"$python" MtkAudio/test-audio-config.py --linux-system-thread-sanitizer "$acf"
"$python" MtkAudio/build.py --output-dir "$out/audio" --stock-acf "$acf"
```

For a differential test, set VENDOR_IMG to the existing stock vendor.img in the Android vendor inputs, then run `"$python" MtkWwan/Tests/VoiceHalTest.py "$VENDOR_IMG"`. This requires dump.erofs. It reads the matching library into memory, emulates its serializers using fixed route and controller inputs, and compares wired and speaker frames with the driver. No vendor binary is saved. See [the protocol notes](../MtkWwan/VOICE.md) for the modeled assumptions.

The executable is `app/Cellular.exe`. The modem and audio packages are unsigned. Do not distribute the stock fixture. The build does not install anything. Remove the temporary build outputs after verification.

The app build checks touch targets and call actions, connects the production UI command builder and SMS decoder to the simulated modem, and verifies ARM64 PE imports, icon, dialog and manifest. The build also runs the voice lease tests and an ARM64 simulation of the KS filter and modem interface. The SMS suite separately exercises the COM backend under ARM64 emulation. Host and emulated tests have no radio, live SMS, actual Windows COM service, audio hardware or interactive Windows desktop. A successful build does not verify these on the tablet.
