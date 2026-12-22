# MtkNvData

Gives the drivers this tablet's own NVRAM: the modem's calibration and identity
and the Wi-Fi and Bluetooth records. They lie in ext4 partitions of the stock
system on the internal UFS disk, which is only read, never written or mounted.
This is not a driver: MtkWwan, MtkWlan and MtkBtif compile the two sources in.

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
