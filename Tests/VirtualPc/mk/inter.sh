#!/bin/bash
# Test only: the stick as a user gets it (no answer file); Setup's pages are
# driven by key presses sent through the harness's cmd file.
set -euo pipefail
S=/mnt/mac/private/tmp/claude-501/-Users-you--tmp/b787dcb2-42ea-4d7b-93c1-f4cf5d10879c/scratchpad/mk
W=~/woaq/kit-test/inter
mkdir "$W" && cd "$W"
cp --sparse=always ../full/stick.img inter-stick.img
truncate -s 64G target.img
cp /usr/share/AAVMF/AAVMF_VARS.fd vars.fd
VARS=$PWD/vars.fd MINUTES=90 EVERY=120 STICK_BOOT=1 python3 -I "$S/run-virt.py" inter $PWD/inter-stick.img $PWD/target.img
