#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Test the native bridge and publish Cellular as a self-contained Windows ARM64 WPF app."""
import argparse
import hashlib
import json
import mmap
import os
import struct
import sys
from pathlib import Path
import subprocess
import tempfile
import xml.etree.ElementTree as ET

import pefile

APP = Path(__file__).resolve().parent
SDK = APP.parent / "Toolchain"
INC = SDK / "microsoft.windows.sdk.cpp/c/Include/10.0.26100.0"
LIB = SDK / "microsoft.windows.sdk.cpp.arm64/c"
CRT_INCLUDE = next((SDK / "msvc-crt-include").rglob("vcruntime.h")).parent
CRT_LIB = next((SDK / "msvc-crt-desktop-arm64").rglob("libcmt.lib")).parent
MODEM = APP.parent / "MtkWwan"
DOTNET = Path.home() / "work/dotnet"
SOURCES = ("CallLogic.c", "SpeechClient.c", "SpeechDevice.c", "PhoneDevice.c",
           "SmsPdu.c", "SmsSim.c", "Sms.c", "Bridge.c")
LIBRARIES = ("kernel32.Lib", "User32.Lib", "Ole32.Lib", "OleAut32.Lib",
             "AdvAPI32.Lib", "cfgmgr32.lib", "mbnapi_uuid.lib", "Uuid.Lib", "setupapi.lib")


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


def verify_native(dll):
    with pefile.PE(str(dll)) as image:
        if (image.FILE_HEADER.Machine != 0xAA64 or not image.is_dll() or
                image.OPTIONAL_HEADER.Magic != 0x20B or not image.OPTIONAL_HEADER.AddressOfEntryPoint):
            raise ValueError("Expected an ARM64 DLL with CRT startup")
        exports = {s.name for s in image.DIRECTORY_ENTRY_EXPORT.symbols if not s.forwarder}
        required = {b"Cellular" + api for api in (b"Start", b"Stop", b"Read", b"Call", b"Audio",
                                                 b"Data", b"Send", b"Refresh", b"Receive")}
        if required - exports:
            raise ValueError(f"Missing native bridge exports {required - exports}")
        imports = {item.name for lib in image.DIRECTORY_ENTRY_IMPORT for item in lib.imports}
        required = {b"DeviceIoControl", b"CoCreateInstance", b"CM_Get_Device_Interface_ListW",
                    b"SetupDiGetClassDevsW"}
        if required - imports:
            raise ValueError(f"Missing native device imports {required - imports}")
        if any(lib.dll.lower().startswith((b"msvcp", b"vcruntime", b"ucrtbase", b"api-ms-win-crt-"))
               for lib in image.DIRECTORY_ENTRY_IMPORT):
            raise ValueError("Unexpected dependency on a C runtime DLL")
    print(f"{dll.name} ARM64, {len(exports)} exports, device imports and static CRT verified", flush=True)


def verify_bundle(exe, dll):
    with pefile.PE(str(exe), fast_load=True) as image:
        if (image.FILE_HEADER.Machine != 0xAA64 or image.is_dll() or
                image.OPTIONAL_HEADER.Subsystem != 2 or image.OPTIONAL_HEADER.Magic != 0x20B):
            raise ValueError("Expected an ARM64 Windows GUI apphost")
        image.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_RESOURCE"]])
        resources = {r.id: r for r in image.DIRECTORY_ENTRY_RESOURCE.entries}
        if not {3, 14, 24} <= resources.keys():
            raise ValueError("Missing executable icon or application manifest")
        data = resources[24].directory.entries[0].directory.entries[0].data.struct
        manifest = ET.fromstring(image.get_data(data.OffsetToData, data.Size).rstrip(b"\0"))
        level = manifest.find(".//{*}requestedExecutionLevel")
        if (level is None or level.get("level") != "highestAvailable" or level.get("uiAccess") != "false"
                or manifest.findtext(".//{*}dpiAwareness") != "PerMonitorV2"):
            raise ValueError("Unexpected application privilege or DPI settings")

    # .NET 10 HostModel/Bundle/Bundler.cs, Manifest.cs and FileEntry.cs.
    # Read the version 6 bundle directory from the Windows apphost. Require
    # the exact verified DLL at the root as an extractable NativeBinary.
    marker = bytes.fromhex("8b1202b96a612038727b930214d7a03213f5b9e6efae3318ee3b2dce24b36aae")
    with exe.open("rb") as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as bundle:
        pos = bundle.find(marker)
        if pos < 8:
            raise ValueError("Missing .NET bundle signature")
        header, = struct.unpack_from("<Q", bundle, pos - 8)
        if not pos < header < len(bundle) or struct.unpack_from("<I", bundle, header)[0] != 6:
            raise ValueError("Missing or unsupported .NET bundle directory")
        entries = bundle[header:]
        for name in (b"Cellular.dll", b"Cellular.runtimeconfig.json", b"System.Private.CoreLib.dll",
                     b"PresentationFramework.dll", b"System.Windows.Forms.dll", b"Microsoft.Windows.SDK.NET.dll",
                     b"WinRT.Runtime.dll"):
            if bytes([len(name)]) + name not in entries:
                raise ValueError(f"Missing self-contained desktop component {name!r}")
        native = dll.read_bytes()
        offset = bundle.find(native, 0, header)
        name = dll.name.encode("ascii")
        # Three 64-bit fields (offset, size, compressed size), type and a
        # length-prefixed UTF-8 filename. Compression is off for this project.
        if offset < 0 or struct.pack("<QQQBB", offset, len(native), 0, 2, len(name)) + name not in entries:
            raise ValueError(f"{dll.name} was not bundled as a native library")
        return hashlib.sha256(bundle).hexdigest()


def test_host(work):
    for name, sources in (
        ("CallTest", [APP / "CallLogic.c"]),
        ("IntegrationTest", [APP / "CallLogic.c", APP / "SmsPdu.c", MODEM / "MbimCore.c", MODEM / "AtEngine.c"]),
        ("VoiceTest", [APP / "SpeechClient.c", MODEM / "MdmVoice.c"]),
    ):
        test = work / name
        run("cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            *sources, APP / "Tests" / (name + ".c"), "-o", test)
        run(test)


def build_native(work):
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
    libs = {p.name.lower(): p for p in (LIB / "um/arm64").iterdir()}
    crt = (CRT_LIB / "libcmt.lib", CRT_LIB / "libvcruntime.lib", LIB / "ucrt/arm64/libucrt.lib")
    link = ("lld-link", "/nologo", "/machine:arm64", "/nodefaultlib", "/opt:ref")
    dll = work / "Cellular.Native.dll"
    run(*link, "/dll", "/subsystem:windows,10.0", "/entry:_DllMainCRTStartup", "/noimplib",
        "/dynamicbase", "/nxcompat", "/Brepro", "/manifest:no", "/out:" + str(dll), *objects,
        *(libs[name.lower()] for name in LIBRARIES), *crt)
    verify_native(dll)

    # The harness includes the production device clients and call logic,
    # replacing Windows calls with in-memory KS and modem responses.
    driver = work / "MdmVoice.obj"
    harness = work / "SpeechDeviceTest.obj"
    run(*flags, "/GS-", "/Tc" + str(MODEM / "MdmVoice.c"), "/Fo" + str(driver))
    run(*flags, "/GS-", "/Tc" + str(APP / "Tests/SpeechDeviceTest.c"), "/Fo" + str(harness))
    mock = work / "SpeechDeviceTest.exe"
    run(*link, "/subsystem:native", "/entry:TestMain", "/out:" + str(mock), driver, harness,
        work / "SpeechClient.c.obj", *crt, libs["kernel32.lib"])
    run(sys.executable, "-B", APP.parent / "test-request.py", mock, "--test-name", "SpeechDevice",
        "--production-source", APP / "SpeechDevice.c", "--production-source", APP / "SpeechClient.c",
        "--production-source", APP / "PhoneDevice.c", "--production-source", APP / "CallLogic.c",
        "--production-source", MODEM / "MdmVoice.c", "--test-source", APP / "Tests/SpeechDeviceTest.c",
        "--report", work / "speech-device.json")
    return dll


def desktop(work, check, preview=False):
    # Pass output roots as global properties before the SDK props import.
    # Restore, WPF markup compilation and publish must see the same paths.
    props = ("-p:Configuration=Release", f"-p:CellularWork={work}",
             f"-p:BaseIntermediateOutputPath={work}/obj/", f"-p:BaseOutputPath={work}/bin/",
             "--disable-build-servers")
    if preview:
        props += ("-p:VisualTest=true", "-p:IncludeAllContentForSelfExtract=true")
    project = APP / "Cellular.csproj"
    dotnet = DOTNET / "dotnet"
    config = work / "NuGet.Config"
    config.write_text('<configuration><packageSources><clear/>'
                      '<add key="nuget.org" value="https://api.nuget.org/v3/index.json"/>'
                      '</packageSources></configuration>')
    run(dotnet, "restore", project, "--configfile", config, *props)
    assets = json.loads((work / "obj/project.assets.json").read_bytes())
    if not any(target.endswith("/win-arm64") for target in assets["targets"]):
        raise ValueError("Missing win-arm64 restore target")
    if check:
        print("Windows Desktop restore and native checks passed. Publish skipped.")
        return
    target = work / "publish"
    run(dotnet, "publish", project, "--no-restore", "--output", target, *props)
    exe = target / "Cellular.exe"
    if set(target.iterdir()) != {exe}:
        raise ValueError("Expected exactly one published file, Cellular.exe")
    return exe


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", required=True, type=Path, help="New directory under ~/out")
    parser.add_argument("--check", action="store_true",
                        help="Run native tests, verify the DLL and restore WPF without publishing")
    parser.add_argument("--preview-test", action="store_true", help="Build only a non-device WPF render test")
    args = parser.parse_args()
    out = args.output_dir.expanduser().resolve()
    if out.exists() or (Path.home() / "out").resolve() not in out.parents:
        parser.error("choose a new output directory under ~/out")
    out.mkdir(parents=True)
    try:
        with tempfile.TemporaryDirectory(prefix=".cellular-", dir=out) as tmp:
            work = Path(tmp)
            os.environ.update(TMPDIR=tmp, TMP=tmp, TEMP=tmp, PYTHONDONTWRITEBYTECODE="1",
                              DOTNET_ROOT=str(DOTNET), DOTNET_CLI_HOME=str(DOTNET / "home"),
                              NUGET_PACKAGES=str(DOTNET / "packages"), DOTNET_CLI_TELEMETRY_OPTOUT="1",
                              DOTNET_NOLOGO="1", DOTNET_CLI_WORKLOAD_UPDATE_NOTIFY_DISABLE="1")
            test_host(work)
            dll = build_native(work)
            icon(work / "Cellular.ico")
            exe = desktop(work, args.check, args.preview_test)
            if exe:
                digest = verify_bundle(exe, dll)
                exe.rename(out / ("Preview.exe" if args.preview_test else exe.name))
                print("WPF ARM64 single file verified, SHA256", digest)
    finally:
        if not any(out.iterdir()):
            out.rmdir()


if __name__ == "__main__":
    main()
