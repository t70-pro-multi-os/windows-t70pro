#!/bin/bash
# Builds import-test-cert.exe (ARM64, no CRT) with clang + lld-link and the
# Windows SDK import libraries in Windows/Toolchain (prepare-toolchain fetches them).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
lib=$here/../../Toolchain/microsoft.windows.sdk.cpp.arm64/c/um/arm64
out=${1:-$here/import-test-cert.exe}
clang --target=aarch64-pc-windows-msvc -O2 -ffreestanding -fno-stack-protector -mno-stack-arg-probe \
  -c "$here/import-test-cert.c" -o "${out%.exe}.obj"
lld-link /nologo /entry:Start /subsystem:console /nodefaultlib /machine:arm64 \
  "$lib/kernel32.Lib" "$lib/Crypt32.Lib" "${out%.exe}.obj" "/out:$out"
rm -f "${out%.exe}.obj"
echo "$out"
