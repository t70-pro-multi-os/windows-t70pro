# Run in the builder VM: sign the driver packages in share/ (one folder per
# driver with its .inf and .sys) inside an isolated WinPE, then collect them.
set -e
W=$(cd "$(dirname "$0")" && pwd)
cd $W
python3 prepare-sign.py
timeout 3000 python3 run-winpe.py service
python3 collect-sign.py
