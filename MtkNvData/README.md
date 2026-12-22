# MtkNvData

Gives the drivers this tablet's own NVRAM: the modem's calibration and identity
and the Wi-Fi and Bluetooth records. They lie in ext4 partitions of the stock
system on the internal UFS disk, which is only read, never written or mounted.
MtkWlan links the reader directly. During KMDF PrepareHardware it reads
`nvdata:/APCFG/APRDEB/WIFI` before starting the radio. It accepts 2048 bytes
or a 2050-byte record with a valid marker and checksum. The Wi-Fi core sends
that payload as command 0x48 after the domain settings on each start, as in
gen4m `wlanLoadManufactureData` for soc2_2. The registry value
`MtkWlanNvramStatus` records the read result. If the record is unavailable
or invalid the core skips the command. A successful read does not imply
association with an access point.

- `MtkExt4.c`: ext4 with its journal replayed in memory, in plain C.
- `MtkNvData.c`: finds the disk, copies the modem's folders once into its store
  on NTFS and reads single records. `MtkNvData.h` describes the calls and the
  recorded report, which has no names and no contents.

What is read here identifies and calibrates one tablet: never log or share it.

`python3 test-nvdata.py` needs e2fsprogs, gcc, clang and `../Toolchain`. It
compares images made by mke2fs, clean and with a journal to replay, runs the
import on a small model of Windows and compiles both sources for ARM64.
`--fuzz SECONDS --jobs N` also feeds damaged images to the reader. These tests
do not replace a run on the tablet.
