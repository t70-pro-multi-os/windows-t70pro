#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Test only, in the builder: a stick image made from a kit by the Linux
# stick maker (whose Setup-image servicing starts its own Windows PE virtual
# machine for DISM), a copy of it with the test answer file, a blank target
# disk and fresh firmware variables.
#   make-stick.sh KIT_DIR WORK_DIR        env: ISO
set -euo pipefail
KIT=$(realpath "$1")
W=$2
ISO=${ISO:-/mnt/mac/Users/you/Downloads/Windows11_Client_arm64_ko-kr_26300_9457.iso}
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$W"
cd "$W"
rm -f stick.img test-stick.img target.img vars.fd
truncate -s 16G stick.img
L=$(sudo losetup -fP --show stick.img)
trap 'sudo losetup -d "$L" 2>/dev/null || true' EXIT
sudo python3 -I "$KIT/make-usb.py" --iso "$ISO" --disk "$L" --yes 2>&1 | tr '\r' '\n' |
    grep -vE "iB of|scanned|^\s*$|^  [0-9]+ min$" > make-usb.log
sudo losetup -d "$L"
trap - EXIT
tail -3 make-usb.log
cp --sparse=always stick.img test-stick.img
mcopy -i test-stick.img@@1048576 "$HERE/mk/autounattend-full.xml" ::/autounattend.xml
truncate -s 64G target.img
cp /usr/share/AAVMF/AAVMF_VARS.fd vars.fd
ls -ls
