#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the T70 USB MTP responder and exercise its USB function interfaces."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
WINDOWS = HERE.parent
ROOT = WINDOWS.parent
TOOLS = WINDOWS / "Toolchain"
SDK = TOOLS / "microsoft.windows.sdk.cpp/c"
LIB = TOOLS / "microsoft.windows.sdk.cpp.arm64/c/um/arm64"
CRT = WINDOWS / "FmRadioApp/FmCrt.c"
APP = ("Service.c", "Transport.c", "MtpCore.c", "WinStore.c", "FileName.c")
LIBS = ("kernel32.Lib", "AdvAPI32.Lib", "bcrypt.lib", "cfgmgr32.lib", "ntdll.lib",
        "shell32.lib", "BufferOverflowU.lib")


def run(command, cwd=None):
    argv = [str(arg) for arg in command]
    proc = subprocess.run(argv, text=True, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, cwd=cwd)
    if proc.returncode:
        print(proc.stdout, end="")
        raise SystemExit(f"{argv[0]} exited {proc.returncode}")
    return proc.stdout


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def python_with_unicorn():
    if importlib.util.find_spec("unicorn"):
        return sys.executable
    candidate = ROOT.parent / ".venv/bin/python"
    if candidate.is_file() and subprocess.run([candidate, "-c", "import unicorn"],
                                              capture_output=True).returncode == 0:
        return candidate
    raise SystemExit("The ARM64 tests need a Python interpreter with Unicorn.")


def compile_sources(work, flags, sources, prefix="", extra=()):
    output = []
    for source in sources:
        path = HERE / source
        obj = work / (prefix + path.stem + ".obj")
        run([*flags, *extra, "/Tc" + str(path), "/Fo" + str(obj)])
        output.append(obj)
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--test", action="store_true", help="exercise portable and ARM64 USBFN paths")
    args = parser.parse_args()
    output = args.output_dir.resolve()
    if output.exists():
        parser.error("--output-dir must be new")

    package = HERE / "MtkUsbMtpFunction.inf"
    files = [HERE / name for name in (*APP, "Transport.h", "MtpCore.h", "WinStore.h",
             "FileName.h", "configure.py", "CONFIGURATION.md", "README.md", "configure_service.py")]
    files.append(package)
    files += [CRT, Path(__file__).resolve()]
    if args.test:
        files += [HERE / stem for stem in ("MtpCoreTest.c", "FileNameTest.c", "TransportTest.c", "WinStoreTest.c",
                                           "ServiceTest.c", "WinStoreSmoke.c", "test_configure.py", "test_service_config.py")]
        files.append(WINDOWS / "test-request.py")
    proofs = {str(path.relative_to(ROOT)): digest(path) for path in files}
    includes = [SDK / "Include/10.0.26100.0" / name for name in ("shared", "um", "ucrt")]
    includes.append(next((TOOLS / "msvc-crt-headers").rglob("excpt.h")).parent)

    with tempfile.TemporaryDirectory(prefix="t70-usb-mtp-") as temp:
        work = Path(temp)
        overlay = work / "headers.json"
        overlay.write_text(json.dumps({"version": 0, "case-sensitive": False, "roots": [
            {"type": "directory", "name": str(root), "contents": [
                {"type": "file", "name": str(path.relative_to(root)), "external-contents": str(path)}
                for path in root.rglob("*") if path.is_file()]} for root in includes]}))
        flags = ["clang", "--driver-mode=cl", "--target=arm64-pc-windows-msvc", "/nologo", "/c",
                 "/O2", "/Zl", "/W4", "/WX", "/Gy", "/D_ARM64_", "/DWIN64",
                 "/DWINVER=0x0A00", "/D_WIN32_WINNT=0x0A00", "/DNTDDI_VERSION=0x0A000010",
                 "/DUNICODE", "/D_UNICODE", "/clang:-Wno-nonportable-include-path",
                 "/clang:-Wno-invalid-token-paste", "/clang:-Wno-ignored-attributes",
                 "/clang:-ivfsoverlay", "/clang:" + str(overlay), "/I" + str(HERE),
                 *["/imsvc" + str(p) for p in includes]]
        runtime = work / "MtpCrt.obj"
        run([*flags, "/GS-", "/clang:-ffreestanding", "/Tc" + str(CRT), "/Fo" + str(runtime)])
        objects = compile_sources(work, flags, APP, extra=("/GS",))
        link = ["lld-link", "/nologo", "/machine:arm64", "/nodefaultlib", "/opt:ref",
                "/dynamicbase", "/nxcompat", "/highentropyva", "/Brepro", "/noimplib"]
        app = work / "T70UsbMtp.exe"
        run([*link, "/subsystem:console,10.0", "/entry:MtpEntry", "/out:" + str(app),
             *objects, runtime, *[LIB / lib for lib in LIBS]])
        pe = run(["llvm-readobj", "--file-headers", "--coff-imports", app])
        for value in ("IMAGE_FILE_MACHINE_ARM64", "IMAGE_SUBSYSTEM_WINDOWS_CUI",
                      "IMAGE_DLL_CHARACTERISTICS_DYNAMIC_BASE", "IMAGE_DLL_CHARACTERISTICS_NX_COMPAT",
                      "NtCreateFile", "NtSetInformationFile", "StartServiceCtrlDispatcherW",
                      "CM_Get_Device_Interface_ListW", "BCryptGenRandom"):
            if value not in pe:
                raise SystemExit(f"ARM64 responder image lacks {value}")
        dlls = sorted(set(name.lower() for name in re.findall(r"^\s*Name: ([\w.-]+\.dll)", pe, re.M | re.I)))
        expected = {"kernel32.dll", "advapi32.dll", "bcrypt.dll", "cfgmgr32.dll", "ntdll.dll", "shell32.dll"}
        if set(dlls) != expected:
            raise SystemExit(f"Unexpected Windows dependencies {dlls}")

        report = {"scope": "Unsigned user-mode ARM64 MTP responder; USB and filesystem hardware not exercised.",
                  "binary_sha256": digest(app), "binary_bytes": app.stat().st_size,
                  "windows_imports": dlls, "source_sha256": proofs}
        test_reports = []
        smoke = None
        if args.test:
            runner = python_with_unicorn()
            suites = [
                ("T70MtpProtocol", ["MtpCore.c", "MtpCoreTest.c"], ["MtpCore.c"], True,
                 "ARM64 MTP responder with deterministic storage, transport, cancellation and reset fixtures."),
                ("T70MtpFileName", ["FileName.c", "FileNameTest.c"], ["FileName.c"], True,
                 "ARM64 UTF-16 leaf-name validation for the directory-relative export."),
                ("T70MtpTransport", ["TransportTest.c"], ["Transport.c"], False,
                 "ARM64 GenericUSBFn transport with Win32 and USBFN requests mocked."),
                ("T70MtpWinStore", ["MtpCore.c", "FileName.c", "WinStoreTest.c"], ["WinStore.c", "MtpCore.c"], False,
                 "ARM64 MTP transfer and file store with modeled Windows directory and file handles."),
                ("T70MtpService", ["MtpCore.c", "FileName.c", "Transport.c", "WinStore.c", "ServiceTest.c"],
                 ["Service.c", "MtpCore.c"], False,
                 "ARM64 EP0 cancellation, reset and status acknowledgement with modeled USBFN control requests."),
            ]
            for name, sources, production, native, scope in suites:
                if native:
                    host = work / (name + "-host")
                    run(["clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                         "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                         *[HERE / path for path in sources], "-o", host])
                    run([host])
                test_objects = compile_sources(work, flags, sources, prefix=name + "-",
                    # Unicorn commits the whole test stack before entry.
                    extra=("/GS-", "/DMTK_MTP_TEST_PE", "/clang:-mno-stack-arg-probe"))
                exe = work / (name + "-test.exe")
                # The service fixture embeds the real source, including its
                # unused SCM entry point. The emulator traps any real import.
                test_libs = [LIB / lib for lib in LIBS] if name == "T70MtpService" else []
                run([*link, "/subsystem:native", "/entry:TestMain", "/out:" + str(exe),
                     *test_objects, runtime, *test_libs])
                path = work / (name + "-tests.json")
                command = [runner, WINDOWS / "test-request.py", exe, "--test-name", name, "--report", path]
                for source in production:
                    command += ["--production-source", HERE / source]
                run([*command, "--test-source", HERE / sources[-1]])
                observed = json.loads(path.read_text())
                observed["scope"] = scope
                observed["coverage"] = {
                    "T70MtpProtocol": ["Sessions, storage, object metadata and WPD property queries.",
                        "Streaming, atomic upload, cancellation tokens and USB short-packet framing."],
                    "T70MtpFileName": ["Leaf-name validation, UTF-16, device names, path separators and staging-name protection."],
                    "T70MtpTransport": ["Interface discovery, activation, endpoint IDs, cancel/drain, ZLPs, and EP0 status."],
                    "T70MtpWinStore": ["Directory-relative file handles, identity and reparse checks.",
                        "Object read, atomic publish, retry, abort and deletion."],
                    "T70MtpService": ["EP0 ACK before endpoint cancellation, rejection of malformed or stale cancellation.",
                        "Device Reset and cancellation status across an aborted control handshake."],
                }[name]
                path.write_text(json.dumps(observed, indent=2) + "\n")
                test_reports.append(path)
            (work / "configuration-tests.log").write_text(run([
                sys.executable, "-B", "-m", "unittest", "-v", "test_configure", "test_service_config"], cwd=HERE))
            test_reports.append(work / "configuration-tests.log")
            report["tests"] = [p.name for p in test_reports]
            smoke = work / "T70MtpFileSmoke.exe"
            smoke_objects = compile_sources(work, flags, ["WinStore.c", "FileName.c", "WinStoreSmoke.c"],
                                            prefix="smoke-", extra=("/GS",))
            run([*link, "/subsystem:console,10.0", "/entry:MtpSmokeEntry", "/out:" + str(smoke),
                 *smoke_objects, runtime, *[LIB / lib for lib in LIBS]])
            report["windows_filesystem_smoke"] = {"binary": smoke.name, "sha256": digest(smoke),
                                                    "status": "built; run in a Windows scratch directory"}

        if any(digest(ROOT / name) != original for name, original in proofs.items()):
            raise SystemExit("MTP sources changed during the build")
        output.mkdir(parents=True)
        copy = [app, package, HERE / "configure.py", HERE / "configure_service.py",
                HERE / "CONFIGURATION.md", HERE / "README.md", *test_reports]
        if smoke:
            copy.append(smoke)
        for path in copy:
            shutil.copyfile(path, output / path.name)
        (output / "verification.json").write_text(json.dumps(report, indent=2) + "\n")
        print(f"{app.name}: {report['binary_bytes']} bytes; sha256 {report['binary_sha256']}")


if __name__ == "__main__":
    main()
