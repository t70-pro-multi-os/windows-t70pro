#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build and run the NV store core test natively (no Windows, no tablet)."""
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
NV = ROOT / "Platforms/Teclast/t70proPkg/EmuTpmPkg"


def main():
    with tempfile.TemporaryDirectory(prefix="emutpm-nv-store-") as directory:
        binary = Path(directory) / "nv-store-core-test"
        subprocess.check_call(["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", f"-I{NV / 'Include'}",
                               str(HERE / "NvStoreCoreTest.c"), str(HERE / "NvStoreCore.c"),
                               str(NV / "Library/EmuTpmNvLib/NvImage.c"), "-o", str(binary)])
        result = subprocess.run([str(binary)], capture_output=True, text=True)
        sys.stdout.write(result.stdout)
        sys.stderr.write(result.stderr)
        return result.returncode


if __name__ == "__main__":
    sys.exit(main())
