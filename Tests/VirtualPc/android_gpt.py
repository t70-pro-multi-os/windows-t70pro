# SPDX-License-Identifier: BSD-2-Clause-Patent
# Stock V1.08 scatter, UFS LU2 (preloader is on LU0/LU1, not seen by Windows).
STOCK = """misc para expdb frp nvcfg nvdata vbmeta_a vbmeta_system_a vbmeta_vendor_a vbmeta_b vbmeta_system_b
vbmeta_vendor_b metadata persist protect1 protect2 seccfg otp md1img_a spmfw_a pi_img_a dpm_a scp_a sspm_a
mcupm_a gz_a lk_a boot_a vendor_boot_a init_boot_a dtbo_a tee_a sec1 proinfo nvram boot_para dram_para
connsys_bt_a connsys_wifi_a connsys_gnss_a logo md1img_b spmfw_b pi_img_b dpm_b scp_b sspm_b mcupm_b gz_b
lk_b boot_b vendor_boot_b init_boot_b connsys_bt_b connsys_wifi_b connsys_gnss_b dtbo_b tee_b super userdata
flashinfo""".split()


def make_ufs(path):
    """Sparse 4 KiB LU2 with synthetic extents and GUIDs. The Android names,
    order and disk capacity are the stock board's. All data blocks are blank."""
    import struct
    import uuid
    import zlib

    block = 4096
    last = 127959826432 // block - 1
    mbr = bytearray(block)
    mbr[446:462] = struct.pack('<B3sB3sII', 0, b'\0\2\0', 0xee, b'\xff' * 3, 1, last)
    mbr[510:512] = b'\x55\xaa'
    table = bytearray(128 * 128)
    basic = uuid.UUID('EBD0A0A2-B9E5-4433-87C0-68B6B72699C7').bytes_le
    first = 256
    for i, name in enumerate(STOCK):
        end = first + 255
        if name == 'super':
            end = first + 2621440 - 1
        elif name == 'userdata':
            end = last - 8193
        elif name == 'flashinfo':
            end = last - 256
        struct.pack_into('<16s16sQQQ72s', table, 128 * i, basic, uuid.UUID(int=i + 1).bytes_le,
                         first, end, 0, name.encode('utf-16-le'))
        first = end + 1

    def header(mine, other, lba):
        data = bytearray(block)
        struct.pack_into('<8sIIIIQQQQ16sQIII', data, 0, b'EFI PART', 0x10000, 92, 0, 0, mine, other,
                         6, last - 5, uuid.UUID(int=20261226).bytes_le, lba, 128, 128, zlib.crc32(table))
        struct.pack_into('<I', data, 16, zlib.crc32(data[:92]))
        return data

    with path.open('xb') as f:
        f.truncate((last + 1) * block)
        f.write(mbr + header(1, last, 2) + table)
        f.seek((last - 4) * block)
        f.write(table + header(last, 1, last - 4))
