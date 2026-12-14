#!/bin/bash
set -euo pipefail
S=/mnt/mac/private/tmp/claude-501/-Users-you--tmp/b787dcb2-42ea-4d7b-93c1-f4cf5d10879c/scratchpad/mk
cd ~/woaq/kit-test/full2
L=$(sudo losetup -fP --show data.img); sudo udevadm settle; sleep 1
sudo ntfs-3g ${L}p1 /tmp/woa-data
sudo mv /tmp/woa-data/woatest/result /tmp/woa-data/woatest/result-${N}
sudo cp "$S/wintest/woatest/pick-disk.ps1" /tmp/woa-data/woatest/pick-disk.ps1
sed "s/$/\r/" "$S/wintest/woatest/run-test.cmd" | sudo tee /tmp/woa-data/woatest/run-test.cmd >/dev/null
if [ -n "${KIT:-}" ]; then sudo mv /tmp/woa-data/woatest/kit /tmp/woa-data/woatest/kit-before-$N && sudo cp -r "$S/$KIT" /tmp/woa-data/woatest/kit; fi
sudo umount /tmp/woa-data && sudo losetup -d "$L"
RUN=full2-p4-$N bash "$S/full-p4b.sh"
