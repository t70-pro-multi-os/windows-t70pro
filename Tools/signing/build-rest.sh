#!/bin/bash
# Run in the builder VM: the drivers with their own build scripts.
O=$(cd "$(dirname "$0")" && pwd)/build2
cd ~/teclast-t70pro/Mu-Silicium || exit 1
try() { # name, command...
  local n=$1; shift
  for i in $(seq 1 40); do
    rm -rf $O/$n
    if "$@" > $O/$n.log 2>&1; then echo "$n ok"; return; fi
    if grep -q -i lock $O/$n.log && [ $i -lt 40 ]; then sleep 30; continue; fi
    echo "$n FAIL"; tail -8 $O/$n.log; return
  done
}
try wwan-driver python3 Windows/build.py --wwan-driver --output-dir $O/wwan-driver
try btif python3 Windows/MtkBtif/build.py --prototype --output-dir $O/btif
try conn python3 Windows/MtkConn/build.py --stock-firmware Windows/Build/audit-20261123-mtkconn --output-dir $O/conn
try gnss python3 Windows/MtkGnss/build.py --output-dir $O/gnss
