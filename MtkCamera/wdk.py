# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Shared WDK cross-compilation helpers for the camera drivers.

Compiles ARM64 kernel C with clang in cl mode against the pinned WDK/SDK in
Windows/Toolchain, links with lld-link, checks the PE flags and, for KMDF
images, the framework bind information the way Wdf01000 does
(Windows/kmdf_bind.py). Host tests build with gcc (clang on macOS) under
ASan/UBSan.
"""
import hashlib
import json
import re
import subprocess
import sys
from pathlib import Path

CAMERA = Path(__file__).resolve().parent
SENSOR_SOURCES = [CAMERA / "CameraSensor.c", *sorted((CAMERA / "Sensors").glob("*.c"))]
WINDOWS = CAMERA.parent
ROOT = WINDOWS.parent
TOOLCHAIN = WINDOWS / "Toolchain"
WDK = TOOLCHAIN / "microsoft.windows.wdk.arm64/c"
SDK = TOOLCHAIN / "microsoft.windows.sdk.cpp/c"
VERSION = "10.0.26100.0"
KM = WDK / f"Lib/{VERSION}/km/ARM64"
KMDF_INCLUDE = WDK / "Include/wdf/kmdf/1.33"
KMDF_LIB = WDK / "Lib/wdf/kmdf/ARM64/1.33"
DARWIN = sys.platform == "darwin"
HOST_CC = "clang" if DARWIN else "gcc"


def run(*command, cwd=None):
    result = subprocess.run([str(arg) for arg in command], stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, cwd=cwd)
    if result.returncode:
        sys.stdout.write(result.stdout)
        raise SystemExit(f"command failed ({result.returncode}): {command[0]} {command[-1]}")
    return result.stdout


def includes():
    return [WDK / f"Include/{VERSION}/km", WDK / f"Include/{VERSION}/shared",
            SDK / f"Include/{VERSION}/shared", SDK / f"Include/{VERSION}/ucrt",
            SDK / f"Include/{VERSION}/um",
            next((TOOLCHAIN / "msvc-crt-headers").rglob("excpt.h")).parent, KMDF_INCLUDE]


def overlay(work):
    """A case-insensitive view of the Microsoft headers on a case-sensitive host."""
    path = Path(work) / "wdk-overlay.json"
    if not path.exists():
        path.write_text(json.dumps({"version": 0, "case-sensitive": False, "roots": [
            {"type": "directory", "name": str(folder), "contents": [
                {"type": "file", "name": str(p.relative_to(folder)), "external-contents": str(p)}
                for p in folder.rglob("*") if p.is_file()]} for folder in includes()]}))
    return path


def kernel_flags(work, extra=()):
    return ["clang", "--driver-mode=cl", "--target=arm64-pc-windows-msvc",
            "/nologo", "/c", "/kernel", "/O2", "/GS", "/Zl", "/W4", "/WX", "/Gy", "/Gw",
            "/D_ARM64_", "/DWIN64", "/DWINVER=0x0A00", "/D_WIN32_WINNT=0x0A00",
            "/DNTDDI_VERSION=0x0A000010",
            # wdffuncenum.h sets WdfMinimumVersionRequired from KMDF_VERSION_MINOR;
            # without it the value is (ULONG)-1 and the framework refuses to bind.
            "/DKMDF_VERSION_MAJOR=1", "/DKMDF_VERSION_MINOR=33",
            "/clang:-Wno-invalid-token-paste", "/clang:-Wno-nonportable-include-path",
            "/clang:-Wno-ignored-attributes", "/clang:-Wno-unknown-pragmas",
            "/clang:-ivfsoverlay", "/clang:" + str(overlay(work)),
            "/I" + str(CAMERA), "/I" + str(ROOT / "Silicon/MediaTek/MediaTekPkg/Include"),
            *["/imsvc" + str(folder) for folder in includes()], *extra]


def compile_kernel(work, sources, extra=()):
    objects = []
    for source in sources:
        obj = Path(work) / (Path(source).stem + ".obj")
        run(*kernel_flags(work, extra), "/Tc" + str(source), "/Fo" + str(obj))
        objects.append(obj)
    return objects


def link_driver(work, objects, image, kmdf, libraries=()):
    link_map = Path(work) / (Path(image).stem + ".map")
    entry = "FxDriverEntry" if kmdf else "GsDriverEntry"
    framework = [KMDF_LIB / "wdfdriverentry.lib", KMDF_LIB / "wdfldr.lib"] if kmdf else []
    run("lld-link", "/nologo", "/driver:wdm", "/release", "/machine:arm64", "/entry:" + entry,
        "/nodefaultlib", "/subsystem:native,10.00", "/opt:ref", "/dynamicbase", "/nxcompat",
        "/tsaware:no", "/Brepro", "/out:" + str(image), "/map:" + str(link_map), *objects,
        *framework, KM / "ntoskrnl.lib", KM / "hal.lib", KM / "libcntpr.lib",
        KM / "bufferoverflowfastfailk.lib", *libraries)
    return link_map


def verify_image(image, link_map, kmdf, required_imports=()):
    info = run("llvm-readobj", "--file-headers", "--coff-imports", image)
    for field in ("IMAGE_FILE_MACHINE_ARM64", "IMAGE_SUBSYSTEM_NATIVE",
                  "IMAGE_DLL_CHARACTERISTICS_WDM_DRIVER", *required_imports):
        if field not in info:
            raise SystemExit(f"{Path(image).name}: missing {field}")
    if "TERMINAL_SERVER_AWARE" in info:
        raise SystemExit(f"{Path(image).name}: Terminal Server aware flag must be clear")
    report = {"imports": sorted(set(re.findall(r"^\s*Symbol: (\S+)", info, re.M)))}
    if kmdf:
        report["kmdf_bind"] = json.loads(run(sys.executable, WINDOWS / "kmdf_bind.py", image,
                                             "--map", link_map))
    return report


def host_test(work, name, sources, defines=(), include=(), libs=("-lm",), flags=()):
    exe = Path(work) / name
    run(HOST_CC, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all", *flags,
        "-I", CAMERA, *[f"-I{path}" for path in include], *[f"-D{d}" for d in defines],
        *sources, "-o", exe, *libs)
    return run(exe).strip()


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()
