#!/bin/bash
# Test only: a disk shaped like the tablet internal storage for the launcher:
# 60 GPT basic-data partitions without a file system (Android's), plus one
# FAT partition that must keep its drive letter.
set -euo pipefail
W=${W:-$HOME/woaq/vmtest-20261129b}
mkdir -p "$W" && cd "$W"
rm -f parts.img
truncate -s 8G parts.img
{
  echo "label: gpt"
  for i in $(seq 1 60); do echo "size=64MiB, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7, name=android$i"; done
  echo "size=64MiB, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7, name=fatdata"
} | /usr/sbin/sfdisk -q parts.img
start=$(/usr/sbin/sfdisk -J parts.img | python3 -c 'import json,sys; p=json.load(sys.stdin)["partitiontable"]["partitions"]; print([x for x in p if x.get("name")=="fatdata"][0]["start"])')
mkfs.fat -F 16 -n FATDATA --offset "$start" parts.img 65536 >/dev/null
/usr/sbin/sfdisk -l parts.img | tail -3
ls -ls parts.img
