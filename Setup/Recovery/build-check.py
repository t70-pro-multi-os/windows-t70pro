#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Cross-compile the ARM64 WinPE recovery target check."""
import argparse
import json
import shutil
import subprocess
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
TOOLS = HERE.parent.parent / "Toolchain"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    output = parser.parse_args().out.resolve()
    if output.exists():
        parser.error("choose a new output file")
    output.parent.mkdir(parents=True, exist_ok=True)
    sdk = TOOLS / "microsoft.windows.sdk.cpp/c/Include/10.0.26100.0"
    library = TOOLS / "microsoft.windows.sdk.cpp.arm64/c/um/arm64"
    crt = next((TOOLS / "msvc-crt-headers").rglob("excpt.h")).parent
    includes = [sdk / name for name in ("shared", "um", "ucrt")] + [crt]

    with tempfile.TemporaryDirectory(prefix="woa-repair-check-") as work:
        work = Path(work)
        obj = work / "check.obj"
        exe = work / "check.exe"
        overlay = work / "headers.json"
        overlay.write_text(json.dumps({
            "version": 0, "case-sensitive": False,
            "roots": [{
                "type": "directory", "name": str(folder),
                "contents": [
                    {"type": "file", "name": str(p.relative_to(folder)), "external-contents": str(p)}
                    for p in folder.rglob("*") if p.is_file()
                ],
            } for folder in includes],
        }))
        subprocess.run(
            ["clang", "--driver-mode=cl", "--target=arm64-pc-windows-msvc",
             "/nologo", "/c", "/O2", "/GS", "/Zl", "/W4", "/WX", "/D_ARM64_", "/DWIN64",
             "/D_WIN32_WINNT=0x0A00", "/DUNICODE", "/D_UNICODE",
             "/clang:-Wno-nonportable-include-path", "/clang:-Wno-invalid-token-paste",
             "/clang:-Wno-ignored-attributes", "/clang:-ivfsoverlay", f"/clang:{overlay}",
             *(f"/imsvc{p}" for p in includes), f"/Tc{HERE / 'WoaCheckRepairTarget.c'}",
             f"/Fo{obj}"], check=True,
        )
        subprocess.run(
            ["lld-link", "/nologo", "/machine:arm64", "/nodefaultlib", "/subsystem:console,10.0",
             "/dynamicbase", "/nxcompat", "/Brepro", "/entry:WoaCheckRepairTarget",
             f"/out:{exe}", str(obj), str(library / "kernel32.Lib"), str(library / "BufferOverflowU.lib")],
            check=True,
        )
        headers = subprocess.check_output(["llvm-readobj", "--file-headers", "--coff-imports", exe], text=True)
        if "IMAGE_FILE_MACHINE_ARM64" not in headers or "kernel32.dll" not in headers.casefold():
            raise SystemExit("The recovery target check is not a native ARM64 WinPE executable")
        shutil.copyfile(exe, output)


if __name__ == "__main__":
    main()
