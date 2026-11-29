#!/bin/bash
# Run in the builder VM: build the named driver targets into build2/<target>,
# retrying while another build holds the shared lock.
O=$(cd "$(dirname "$0")" && pwd)/build2
cd ~/teclast-t70pro/Mu-Silicium || exit 1
mkdir -p $O
for t in "$@"; do
  for i in $(seq 1 40); do
    rm -rf $O/$t
    case $t in
      i2c) cmd=(python3 Windows/build.py --output-dir $O/$t) ;;
      *)   cmd=(python3 Windows/build.py --$t --output-dir $O/$t) ;;
    esac
    if "${cmd[@]}" > $O/$t.log 2>&1; then echo "$t ok"; break; fi
    if grep -q -i lock $O/$t.log && [ $i -lt 40 ]; then sleep 30; continue; fi
    echo "$t FAIL"; tail -5 $O/$t.log; break
  done
done
