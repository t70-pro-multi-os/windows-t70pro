#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the phone UI logic tests and build the stand-alone ARM64 Windows dialog."""
import argparse
import hashlib
import json
import os
import struct
import sys
from pathlib import Path
import subprocess
import tempfile

import pefile

APP = Path(__file__).resolve().parent
SDK = APP.parent / "Toolchain"
INC = SDK / "microsoft.windows.sdk.cpp/c/Include/10.0.26100.0"
LIB = SDK / "microsoft.windows.sdk.cpp.arm64/c"
CRT_INCLUDE = next((SDK / "msvc-crt-include").rglob("vcruntime.h")).parent
CRT_LIB = next((SDK / "msvc-crt-desktop-arm64").rglob("libcmt.lib")).parent
SOURCES = ("CallLogic.c", "Mobile.c", "SpeechClient.c", "SpeechDevice.c", "PhoneDevice.c", "Phone.c", "SmsPdu.c", "Sms.c")
LIBRARIES = ("kernel32.Lib", "User32.Lib", "Gdi32.Lib", "Ole32.Lib", "OleAut32.Lib",
             "AdvAPI32.Lib", "ComCtl32.Lib", "cfgmgr32.lib", "mbnapi_uuid.lib", "Uuid.Lib",
             "setupapi.lib", "shell32.lib", "dwmapi.lib")


def run(*command, cwd=None):
    subprocess.run([str(x) for x in command], cwd=cwd, check=True)


def icon(path):
    # Render the same two white shapes at every shell icon size. All
    # intermediate resources live in the private build directory.
    from PIL import Image, ImageDraw
    from io import BytesIO
    canvas = Image.new("RGBA", (512, 512), (0, 120, 215, 255))
    pen = ImageDraw.Draw(canvas)
    pen.polygon([(86, 90), (170, 90), (198, 177), (154, 212),
                 (171, 248), (209, 291), (253, 329), (294, 346),
                 (328, 304), (416, 334), (416, 419), (348, 427),
                 (279, 411), (211, 377), (147, 319), (103, 246),
                 (80, 177)], fill="white")
    pen.line([(237, 91), (421, 91), (421, 219), (356, 219),
              (300, 264), (300, 219), (237, 219), (237, 81)],
             fill="white", width=20, joint="curve")
    pen.line([(272, 154), (386, 154)], fill="white", width=17)
    sizes = (16, 20, 24, 32, 40, 48, 64, 128, 256)
    header = bytearray(struct.pack("<HHH", 0, 1, len(sizes)))
    images = bytearray()
    for n in sizes:
        png = BytesIO()
        canvas.resize((n, n), Image.Resampling.LANCZOS).save(png, format="PNG")
        header += struct.pack("<BBBBHHII", n % 256, n % 256, 0, 0, 1, 32,
                              png.tell(), 6 + len(sizes) * 16 + len(images))
        images += png.getvalue()
    path.write_bytes(header + images)


def verify(exe):
    with pefile.PE(str(exe)) as image:
        if image.FILE_HEADER.Machine != 0xAA64 or image.OPTIONAL_HEADER.Subsystem != 2:
            raise ValueError("Expected a native ARM64 Windows GUI")
        resources = {r.id for r in image.DIRECTORY_ENTRY_RESOURCE.entries}
        if not {3, 5, 14, 24} <= resources or (APP / "Phone.manifest").read_bytes() not in exe.read_bytes():
            raise ValueError("Missing dialog or manifest")
        imports = {item.name for lib in image.DIRECTORY_ENTRY_IMPORT for item in lib.imports}
        required = {b"DeviceIoControl", b"CoCreateInstance", b"CM_Get_Device_Interface_ListW",
                    b"CreateDialogParamW", b"SetupDiGetClassDevsW"}
        if required - imports:
            raise ValueError(f"Missing imported functions {required - imports}")
        if any(lib.dll.lower().startswith((b"msvcp", b"vcruntime", b"ucrtbase"))
               for lib in image.DIRECTORY_ENTRY_IMPORT):
            raise ValueError("Unexpected dependency on a C runtime DLL")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", required=True, type=Path)
    args = parser.parse_args()
    out = args.output_dir.expanduser().resolve()
    if out.exists():
        parser.error("choose a new output directory")
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="phone-", dir=out.parent) as tmp:
        work = Path(tmp)
        os.environ["TMPDIR"] = tmp
        test = work / "CallTest"
        run("cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            APP / "CallLogic.c", APP / "Mobile.c", APP / "Tests/CallTest.c", "-o", test)
        run(test)
        modem = APP.parent / "MtkWwan"
        integration = work / "integration"
        run("cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            APP / "CallLogic.c", APP / "SmsPdu.c", modem / "MbimCore.c",
            modem / "AtEngine.c", APP / "Tests/IntegrationTest.c", "-o", integration)
        run(integration)
        speech = work / "speech"
        run("cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            APP / "SpeechClient.c", modem / "MdmVoice.c", APP / "Tests/VoiceTest.c", "-o", speech)
        run(speech)
        includes = [CRT_INCLUDE, INC / "shared", INC / "um", INC / "ucrt"]
        overlay = work / "headers.json"
        overlay.write_text(json.dumps({"version": 0, "case-sensitive": False, "roots": [
            {"type": "directory", "name": str(d), "contents": [
                {"type": "file", "name": str(f.relative_to(d)), "external-contents": str(f)}
                for f in d.rglob("*") if f.is_file()]} for d in includes]}))
        flags = ("clang", "--driver-mode=cl", "--target=arm64-pc-windows-msvc", "/nologo",
                 "/c", "/Zl", "/W4", "/WX", "/O2", "/MT", "/GS", "/Gy", "/utf-8",
                 "/D_ARM64_", "/DUNICODE", "/D_UNICODE", "/D_WIN32_WINNT=0x0A00",
                 "/DWINVER=0x0A00", "/DNTDDI_VERSION=0x0A000010",
                 "/clang:-Wno-nonportable-include-path", "/clang:-ivfsoverlay",
                 "/clang:" + str(overlay), *("/imsvc" + str(d) for d in includes))
        objects = []
        for source in SOURCES:
            obj = work / (source + ".obj")
            run(*flags, "/Tc" + str(APP / source), "/Fo" + str(obj))
            objects.append(obj)
        # Run the actual ARM64 device client against an in-memory KS filter
        # and modem. The harness traps unexpected operating system imports.
        driver = work / "MdmVoice.obj"
        harness = work / "SpeechDeviceTest.obj"
        run(*flags, "/GS-", "/Tc" + str(modem / "MdmVoice.c"), "/Fo" + str(driver))
        run(*flags, "/GS-", "/Tc" + str(APP / "Tests/SpeechDeviceTest.c"), "/Fo" + str(harness))
        res = work / "Phone.res"
        icon(work / "Cellular.ico")
        run("llvm-rc", "/C", "65001", "/I", work, "/FO", res, "Phone.rc", cwd=APP)
        exe = work / "Cellular.exe"
        user = LIB / "um/arm64"
        libs = {p.name.lower(): p for p in user.iterdir()}
        run("lld-link", "/machine:arm64", "/subsystem:windows,10.0", "/opt:ref", "/nodefaultlib",
            "/entry:wWinMainCRTStartup", "/dynamicbase", "/nxcompat", "/Brepro", "/manifest:no",
            "/out:" + str(exe), *objects, res,
            *(libs[name.lower()] for name in LIBRARIES),
            CRT_LIB / "libcmt.lib", CRT_LIB / "libvcruntime.lib", LIB / "ucrt/arm64/libucrt.lib")
        mock = work / "SpeechDeviceTest.exe"
        run("lld-link", "/nologo", "/machine:arm64", "/subsystem:native", "/nodefaultlib",
            "/opt:ref", "/entry:TestMain", "/out:" + str(mock), driver, harness,
            work / "SpeechClient.c.obj", CRT_LIB / "libcmt.lib", CRT_LIB / "libvcruntime.lib",
            LIB / "ucrt/arm64/libucrt.lib", libs["kernel32.lib"])
        run(sys.executable, "-B", APP.parent / "test-request.py", mock, "--test-name", "SpeechDevice",
            "--production-source", APP / "SpeechDevice.c", "--production-source", APP / "SpeechClient.c",
            "--production-source", modem / "MdmVoice.c", "--test-source", APP / "Tests/SpeechDeviceTest.c",
            "--report", work / "speech-device.json")
        verify(exe)
        out.mkdir()
        print("Cellular.exe ARM64 GUI, resources, imports and static CRT verified",
              hashlib.sha256(exe.read_bytes()).hexdigest())
        exe.rename(out / exe.name)


if __name__ == "__main__":
    main()
