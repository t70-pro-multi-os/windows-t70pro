#!/bin/bash
# Test only: virtual stick from kit 20261129b (UFS 0.3.1.0, SD 0.2.7.0,
# launcher with :ReleaseLetters); the target is parts.img from make-many-parts.sh.
set -euo pipefail
ISO=/mnt/mac/Users/you/Downloads/Windows11_Client_arm64_ko-kr_26300_9457.iso
KIT=/mnt/mac/Users/you/.tmp/teclast-t70pro/install-kit-20261129b
W=~/woaq/vmtest-20261129b
mkdir -p $W && cd $W
rm -f stick.img
truncate -s 16G stick.img
L=$(sudo losetup -fP --show stick.img)
trap 'sudo losetup -d "$L" 2>/dev/null || true' EXIT
sudo python3 -I "$KIT/make-usb.py" --iso "$ISO" --disk "$L" --yes 2>&1 | tr '\r' '\n' | grep -vE "iB of|scanned|^\s*$" > make-usb.log
sudo losetup -d "$L"; trap - EXIT
tail -3 make-usb.log
cp /usr/share/AAVMF/AAVMF_VARS.fd vars.fd
ls -ls
