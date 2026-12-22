#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host tests of MtkExt4.c on images made by e2fsprogs and of MtkNvData.c on a
small model of Windows, and an ARM64 compile of both with the WDK. The journals
are written here from the jbd2 format and by debugfs, and e2fsck has to replay
them to the same result. --fuzz SECONDS also runs libFuzzer over the metadata
of seven images."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import random
import re
import shutil
import struct
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
TOOLCHAIN = HERE.parent / "Toolchain"
PATH = os.environ.get("PATH", "") + ":/usr/sbin:/sbin:/opt/homebrew/opt/e2fsprogs/sbin"
MKE2FS, DEBUGFS, E2FSCK = (shutil.which(name, path=PATH) for name in ("mke2fs", "debugfs", "e2fsck"))
# /system/etc/mke2fs.conf of the stock image, less the types that it has no use
# for here: fs_mgr runs "mke2fs -t ext4 -b 4096", which adds "small" below 512 MiB.
CONFIG = """[defaults]
    base_features = sparse_super,large_file,filetype,dir_index,ext_attr
    default_mntopts = acl,user_xattr
    enable_periodic_fsck = 0
    blocksize = 4096
    inode_size = 256
    inode_ratio = 16384
    reserved_ratio = 1.0
[fs_types]
    ext4 = {
        features = has_journal,extent,huge_file,dir_nlink,extra_isize,uninit_bg
        inode_size = 256
    }
    small = {
        blocksize = 1024
        inode_size = 128
        inode_ratio = 4096
    }
"""
STOCK = "none,has_journal,extent,huge_file,dir_nlink,extra_isize,uninit_bg,sparse_super,large_file,filetype," \
        "dir_index,ext_attr"
OK, NOT_FOUND, FOREIGN, UNSUPPORTED, CORRUPT, CHECKSUM = 0, 2, 5, 6, 7, 8
MAGIC = 0xc03b3998
ESCAPED, SAME_UUID, LAST = 1, 2, 8
WIDE, SUMS2, SUMS3 = 2, 8, 16


def quiet(*command, **options):
    return subprocess.run([str(arg) for arg in command], check=True, stdout=subprocess.PIPE,
                          stderr=subprocess.DEVNULL, text=True, **options).stdout


def crc32c(data, value=0xffffffff, table=[]):
    if not table:
        for index in range(256):
            for _ in range(8):
                index = index >> 1 ^ (0x82f63b78 if index & 1 else 0)
            table.append(index)
    for byte in data:
        value = table[(value ^ byte) & 255] ^ value >> 8
    return value


def make_tree(root):
    """Files of every shape the reader distinguishes."""
    rng = random.Random(6789)
    deep = root / "md/NVRAM/CALIBRAT/a/b/c"
    many = root / "md/NVRAM/NVD_DATA"
    for folder in (deep, many, root / "md/EMPTY", root / "md_cmn"):
        folder.mkdir(parents=True)
    (root / "md/none").write_bytes(b"")
    for size in (1, 60, 1023, 1024, 1025, 4095, 4096, 4097, 65536, 300001):
        (deep / f"SIZE_{size}").write_bytes(rng.randbytes(size))
    (root / "md/big").write_bytes(rng.randbytes(2_500_000))
    for index in range(600):  # several blocks, so a hashed directory after a rebuild
        (many / f"A_LONG_NVRAM_FILE_NAME_{index:04}_000").write_bytes(rng.randbytes(index % 90))
    with open(root / "md/holes", "wb") as sparse:  # more extents than a node holds
        for index in range(500):
            sparse.seek(index * 12288 + 4096)
            sparse.write(rng.randbytes(700))
        sparse.truncate(500 * 12288 + 5)
    for index, name in enumerate((b"a:b*c?d\"e<f>g|h\\i", b"\xc3\xa4\xff\x01", b".x", b"...", b"n" * 255)):
        Path(os.fsdecode(os.path.join(os.fsencode(root / "md_cmn"), name))).write_bytes(bytes([index]) * 5000)
    os.symlink("big", root / "md/link")
    (root / "md/none").chmod(0o440)
    for path in root.rglob("*"):
        if not path.is_symlink():
            os.utime(path, (1_600_000_000, 1_500_000_000 + len(path.name)))


def listing(root):
    """Everything below root: kind, mode, time and contents."""
    found = {}
    for path in sorted(root.rglob("*")):
        info = path.lstat()
        if path.is_symlink() or path.name == "lost+found":
            continue
        found[str(path.relative_to(root))] = (info.st_mode, int(info.st_mtime) if path.is_file() else 0,
                                              path.read_bytes() if path.is_file() else None)
    return found


class Bench:
    def __init__(self, work):
        self.work = work
        (work / "mke2fs.conf").write_text(CONFIG)
        self.binary = work / "Ext4Test"
        self.checks = 0
        self.compiler = os.environ.get("CC") or shutil.which("gcc") or shutil.which("clang")
        quiet(self.compiler, "-std=c11", "-D_DEFAULT_SOURCE", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
              "-fsanitize=address,undefined", "-fno-sanitize-recover=all", HERE / "Tests/Ext4Test.c", "-o", self.binary)
        self.source = work / "source"
        make_tree(self.source)
        self.expected = listing(self.source)

    def image(self, name, size, source=None, *options, block=4096):
        """Without options just as the stock system formats it."""
        path = self.work / f"{name}.img"
        quiet(MKE2FS, "-q", "-t", "ext4", "-b", block, *options, "-U", "b8b6f2f6-7a55-4b6c-8b19-0d4b0a6e6789",
              "-d", source or self.source, path, size, env={**os.environ, "MKE2FS_CONFIG": self.work / "mke2fs.conf"})
        return path

    def read(self, image, folder="", status=OK):
        """The tree and {incompat, ro_compat, journal features, replayed blocks, files, folders, others}."""
        target = Path(tempfile.mkdtemp(dir=self.work))
        result = subprocess.run([self.binary, image, folder, target], capture_output=True, text=True)
        assert result.returncode == status, (image.name, folder, result.returncode, status, result.stderr[-3000:])
        self.checks += 1
        found = listing(target)
        subprocess.run(["chmod", "-R", "u+rwx", target], check=True)
        shutil.rmtree(target)
        return found, [int(value, 0) for value in result.stdout.split()]

    def recovered(self, image, *command):
        """The same image after e2fsprogs replayed its journal."""
        path = image.with_suffix(".recovered")
        shutil.copyfile(image, path)
        subprocess.run([*command, path], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        return path


def debug(image, *commands):
    script = image.with_suffix(".cmd")
    script.write_text("\n".join(commands) + "\n")
    return quiet(DEBUGFS, "-w", "-f", script, image)


def blocks_of(image, name):
    """Those with data, from "(0-11):130-141, (IND):142, (12):143"."""
    runs = re.findall(r"\(\d+(?:-\d+)?\):(\d+)(?:-(\d+))?", quiet(DEBUGFS, "-R", f"stat {name}", image))
    return [block for first, last in runs for block in range(int(first), int(last or first) + 1)]


def check_shapes(bench):
    shapes = {
        "stock": (4096, 128, "64M", ""), "k4": (4096, 256, "64M", STOCK),
        "small": (1024, 128, "16M", STOCK), "k1": (1024, 256, "16M", STOCK), "k2": (2048, 512, "16M", STOCK),
        "projid": (4096, 512, "32M", STOCK), "wide": (4096, 256, "32M", STOCK + ",64bit,flex_bg"),
        "wide-k1": (1024, 256, "24M", STOCK + ",64bit,flex_bg,resize_inode"),
        "sums": (4096, 256, "32M", STOCK.replace("uninit_bg", "metadata_csum") + ",64bit,flex_bg"),
    }
    for name, (block, inode, size, features) in shapes.items():
        image = bench.image(name, size, None, *(("-O", features, "-I", inode) if features else ()), block=block)
        assert struct.unpack_from("<H", image.read_bytes(), 1024 + 0x58)[0] == inode
        for indexed in (False, True):
            if indexed:  # hashed directories, as the kernel makes them
                subprocess.run([E2FSCK, "-fyD", image], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                assert "Indexed directory" in quiet(DEBUGFS, "-R", "stat /md/NVRAM/NVD_DATA", image) or \
                    "0x81000" in quiet(DEBUGFS, "-R", "stat /md/NVRAM/NVD_DATA", image)
            found, numbers = bench.read(image)
            assert found == bench.expected, name
            assert numbers[0] == (0x2c2 if "64bit" in features else 0x42) and not numbers[3] and numbers[6] == 1
        found, _ = bench.read(image, "md/NVRAM")
        assert set(found) == {key[9:] for key in bench.expected if key.startswith("md/NVRAM/")}
        bench.read(image, "md/nvram", NOT_FOUND)
        bench.read(image, "md/big/x", NOT_FOUND)

    small = bench.source / "md/NVRAM/CALIBRAT"  # protect1 and protect2 are 8 MiB, half of it journal
    stock = bench.image("stock-8M", "8M", small)
    assert bench.read(stock)[0] == listing(small)
    data = bytearray(stock.read_bytes())

    def damaged(offset, value, status):
        path = bench.work / "damaged.img"
        path.write_bytes(data[:offset] + value + data[offset + len(value):])
        return bench.read(path, "", status)[1]

    for bit in (0x8, 0x10, 0x100, 0x400, 0x1000, 0x2000, 0x4000, 0x8000, 0x10000, 0x20000, 0x80000000):
        assert damaged(1024 + 0x60, struct.pack("<I", 0x42 | bit), UNSUPPORTED)[0] == 0x42 | bit
    damaged(1024 + 0x38, b"\0", FOREIGN)
    damaged(1024 + 0x18, struct.pack("<I", 3), UNSUPPORTED)      # 8 KiB blocks
    damaged(1024 + 0x04, struct.pack("<I", 2049), CORRUPT)       # larger than the partition
    damaged(1024 + 0x58, struct.pack("<H", 192), CORRUPT)        # inode size
    damaged(1024 + 0x28, struct.pack("<I", 0), CORRUPT)          # inodes per group
    damaged(4096 + 0x0c, b"\xff", CHECKSUM)                      # group descriptor
    inline = bench.image("inline", "8M", small, "-O", "inline_data", "-I", 256)
    assert bench.read(inline, "", UNSUPPORTED)[1][0] == 0x8042


def repaired(image):
    """With a lost+found from e2fsck, which the fstab flag "check" runs: it has no extents."""
    debug(image, "rmdir /lost+found")
    subprocess.run([E2FSCK, "-fy", image], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    assert "BLOCKS:" in quiet(DEBUGFS, "-R", "stat /lost+found", image)
    return image


def check_maps(bench):
    """Block maps instead of extents."""
    small = bench.source / "md/NVRAM/CALIBRAT"
    found, numbers = bench.read(repaired(bench.image("repaired", "8M", small)))
    assert found == listing(small) and numbers[5] == len([path for path in small.rglob("*") if path.is_dir()]) + 1

    mapped = bench.image("mapped", "8M", small, "-O", "^extent")
    found, numbers = bench.read(mapped)
    assert found == listing(small) and numbers[0] == 2, numbers
    source = bench.work / "maps"
    source.mkdir()
    with open(source / "all", "wb") as sparse:  # both ends of the direct, single, double and triple part
        for block in (0, 11, 12, 267, 268, 523, 524, 65803, 65804, 66059, 66060):
            sparse.seek(block * 1024)
            sparse.write(random.Random(block).randbytes(1024))
        sparse.truncate(66100 * 1024 + 5)
    deep = bench.image("maps", "96M", source, "-O", "^extent", block=1024)
    with open(deep, "r+b") as file:
        file.write(b"\xff" * 1024)  # block 0, which stands for a hole
    assert "(TIND)" in quiet(DEBUGFS, "-R", "stat /all", deep) and bench.read(deep)[0] == listing(source)
    for field in ("block[3]", "block[IND]", "block[DIND]", "block[TIND]"):
        for value in (1, 96 << 10):  # the super block, and the first one outside
            path = bench.recovered(deep, "true")
            debug(path, f"sif /all {field} {value}")
            bench.read(path, "", CORRUPT)


class Log:
    """A jbd2 journal written into an image, block by block."""

    def __init__(self, image, features, start, sequence=0xfffffffd):
        self.image, self.features, self.sequence = image, features, sequence
        self.data = bytearray(image.read_bytes())
        self.block = 1024 << struct.unpack_from("<I", self.data, 1024 + 0x18)[0]
        self.where = blocks_of(image, "<8>")
        self.place = 1 + (start - 1) % (len(self.where) - 1)
        self.uuid = bytes(range(100, 116))
        self.seed = crc32c(self.uuid)
        self.used, self.time = 0, 1000
        head = struct.pack(">III III II I III", MAGIC, 4, 0, self.block, len(self.where), 1, sequence, self.place, 0,
                           0, features | 1, 0) + self.uuid + struct.pack(">I", 1)
        head = bytearray(head.ljust(1024, b"\0"))
        if features & (SUMS2 | SUMS3):
            head[0x50] = 4
            struct.pack_into(">I", head, 0xfc, crc32c(head))
        self.put(self.where[0], bytes(head).ljust(self.block, b"\0"))
        struct.pack_into("<I", self.data, 1024 + 0x60, struct.unpack_from("<I", self.data, 1024 + 0x60)[0] | 4)

    def put(self, block, contents):
        self.data[block * self.block:(block + 1) * self.block] = contents

    def get(self, block):
        return bytes(self.data[block * self.block:(block + 1) * self.block])

    def append(self, contents):
        self.used += 1
        assert self.used < len(self.where)
        self.put(self.where[self.place], contents)
        self.place = self.place + 1 if self.place + 1 < len(self.where) else 1

    def seal(self, body, bad=False):
        if self.features & (SUMS2 | SUMS3):
            body = body[:self.block - 4].ljust(self.block - 4, b"\0")
            return body + struct.pack(">I", crc32c(body + b"\0\0\0\0", self.seed) ^ bad)
        return body.ljust(self.block, b"\0")

    def head(self, kind):
        return struct.pack(">III", MAGIC, kind, self.sequence)

    def blocks(self, copies, uuid=True, bad=False):
        """A descriptor block and the copies {block: contents} it describes."""
        body, log = self.head(1), []
        for index, (number, contents) in enumerate(copies):
            flags = (0 if uuid and not index else SAME_UUID) | (LAST if index == len(copies) - 1 else 0)
            if contents[:4] == struct.pack(">I", MAGIC):
                contents, flags = bytes(4) + contents[4:], flags | ESCAPED
            total = crc32c(contents, crc32c(struct.pack(">I", self.sequence), self.seed)) \
                if self.features & (SUMS2 | SUMS3) else 0
            if self.features & SUMS3:
                body += struct.pack(">IIII", number, flags, 0, total)
            else:
                body += struct.pack(">IHH", number, total & 0xffff, flags) + bytes(
                    (4 if self.features & WIDE else 0) + (2 if self.features & SUMS2 else 0))
            if not flags & SAME_UUID:
                body += self.uuid
            log.append(contents)
        self.append(self.seal(body, bad))
        for contents in log:
            self.append(contents)

    def revoke(self, *numbers):
        size = ">Q" if self.features & WIDE else ">I"
        records = b"".join(struct.pack(size, number) for number in numbers)
        self.append(self.seal(self.head(5) + struct.pack(">I", 16 + len(records)) + records))

    def commit(self, bad=False, torn=False, time=None):
        self.time += 10
        body = bytearray((self.head(2) + bytes(36) + struct.pack(">QI", time or self.time, 7)).ljust(self.block, b"\0"))
        if self.features & (SUMS2 | SUMS3):
            struct.pack_into(">I", body, 16, crc32c(body, self.seed) ^ bad)
        if torn:  # the sectors after the first keep what was there before
            body[512:] = b"\x5a" * (self.block - 512)
        self.append(bytes(body))
        self.sequence = self.sequence + 1 & 0xffffffff

    def write(self):
        self.image.write_bytes(self.data)


def check_journal(bench, name, block, features, *options):
    """The changes of a real edit, block by block, in several transactions."""
    rng = random.Random(name)
    before = bench.image(name, "16M", None, *options, block=block)
    after = before.with_suffix(".after")
    shutil.copyfile(before, after)
    fresh = bench.work / f"{name}-fresh"
    fresh.write_bytes(struct.pack(">I", MAGIC) * (3 * block // 4) + b"end")  # every block has to be escaped
    debug(after, "mkdir /md/NEW", *(f"write {fresh} /md/NEW/file{index}" for index in range(8)), "rm /md/big",
          "rm /md/NVRAM/NVD_DATA/A_LONG_NVRAM_FILE_NAME_0123_000", f"write {fresh} /md/NVRAM/NVD_DATA/ANOTHER")
    target = bench.read(after)[0]
    assert "md/NEW/file7" in target and "md/big" not in target and target != bench.expected
    old, new = before.read_bytes(), bytearray(after.read_bytes())
    new[1024 + 0x60] |= 4  # the kernel's copies of the super block have the recovery flag
    log = Log(before, features, start=len(new) // block)  # wraps around the end of the journal
    changed = [number for number in range(len(new) // block)
               if old[number * block:][:block] != new[number * block:][:block] and number not in log.where]
    rng.shuffle(changed)
    final = {number: bytes(new[number * block:][:block]) for number in changed}
    untouched = blocks_of(before, "/md/NVRAM/CALIBRAT/a/b/c/SIZE_300001")[:12]
    junk = {number: rng.randbytes(block) for number in changed + untouched}
    third = len(changed) // 3
    assert third > 3 and len(untouched) == 12 and not set(untouched) & set(changed)

    # 1: contents that later transactions replace or revoke.
    log.blocks([(number, junk[number]) for number in changed[:third] + untouched[:8]], uuid=False)
    log.commit()
    # 2: a third of the final contents; a revoke of this and of the older transaction.
    log.revoke(*untouched[:4])
    log.blocks([(number, final[number]) for number in changed[:third]])
    log.blocks([(untouched[8], junk[untouched[8]]), (untouched[9], junk[untouched[9]])])
    log.revoke(untouched[8], untouched[9], 7 << 32 | changed[0] if features & WIDE else untouched[8])
    log.commit()
    # 3: written again after a revoke, which counts, and then in the same transaction once more.
    log.revoke(*untouched[4:8], *changed[third:2 * third])
    log.commit()
    log.blocks([(number, junk[number]) for number in changed[third:2 * third]])
    log.blocks([(number, final[number]) for number in changed[third:]])
    log.commit()
    done = bytes(log.data), log.used, log.place, log.sequence, log.time
    wrapped = log.place < len(log.where) // 2
    assert wrapped

    def variant(expected, status=OK, oracle=True, replayed=len(changed)):
        log.write()
        found, numbers = bench.read(before, "", status)
        if status == OK:
            assert found == expected, (name, set(found) ^ set(expected))
            assert numbers[0] & 4 and numbers[2] == features | 1 and numbers[3] == replayed, numbers
            for command in ((E2FSCK, "-fy", "-E", "journal_only"), (DEBUGFS, "-w", "-R", "jr")) if oracle else ():
                # The writer above models the format only if e2fsprogs replays it alike.
                clean = bench.recovered(before, *command)
                found, numbers = bench.read(clean)
                assert found == expected and not numbers[0] & 4, command
        log.data = bytearray(done[0])
        log.used, log.place, log.sequence, log.time = done[1:]

    variant(target)
    log.blocks([(changed[0], junk[changed[0]])])  # the crash came before the commit block
    variant(target)
    log.sequence = log.sequence - 3 & 0xffffffff  # left from an older round of the log
    log.blocks([(changed[1], junk[changed[1]])])
    log.commit()
    variant(target)
    log.append(bytes(block))
    variant(target)
    if features & (SUMS2 | SUMS3):
        log.blocks([(untouched[0], junk[untouched[0]])])
        log.commit()
        log.blocks([(untouched[0], old[untouched[0] * block:][:block])])
        log.commit(torn=True)  # Linux takes the header alone; e2fsck 1.47 does not
        variant(target, oracle=False, replayed=len(changed) + 1)
        log.blocks([(changed[0], junk[changed[0]])], bad=True)
        log.commit(time=5)  # stale: its time is before the last commit
        variant(target)
        log.blocks([(changed[0], junk[changed[0]])])
        log.commit(time=5, bad=True)
        variant(target)
        log.blocks([(changed[0], junk[changed[0]])], bad=True)
        log.commit()
        variant(None, CHECKSUM)
        log.blocks([(changed[0], junk[changed[0]])])
        log.commit(bad=True)
        variant(None, CHECKSUM)
        log.blocks([(untouched[0], junk[untouched[0]])])
        log.put(log.where[log.place - 1 or len(log.where) - 1], bytes(block))  # the copy itself is damaged
        log.commit()
        variant(None, CHECKSUM)
    log.blocks([(len(new) // block, bytes(block))])
    log.commit()
    variant(None, CORRUPT)
    head = log.where[0] * block

    def header(offset, value, status):
        struct.pack_into(">I", log.data, head + offset, value)
        if features & (SUMS2 | SUMS3):
            struct.pack_into(">I", log.data, head + 0xfc, 0)
            struct.pack_into(">I", log.data, head + 0xfc, crc32c(log.data[head:head + 1024]))
        variant(None, status)

    header(0x0c, block * 2, CORRUPT)
    header(0x10, len(log.where) + 1, CORRUPT)
    header(0x14, 0, CORRUPT)
    header(0x1c, len(log.where), CORRUPT)
    header(0x24, 1, UNSUPPORTED)                    # version 1 checksums
    header(0x28, features | 1 | 4, UNSUPPORTED)     # asynchronous commit
    header(0x28, features | 1 | 0x20, UNSUPPORTED)  # fast commit
    header(0x28, features | 1 | 0x18, UNSUPPORTED)
    struct.pack_into("<I", log.data, 1024 + 0xe0, 0)
    variant(None, CORRUPT)
    struct.pack_into(">I", log.data, head + 0x1c, 0)  # emptied: nothing is replayed
    if features & (SUMS2 | SUMS3):
        struct.pack_into(">I", log.data, head + 0xfc, 0)
        struct.pack_into(">I", log.data, head + 0xfc, crc32c(log.data[head:head + 1024]))
    log.write()
    found, numbers = bench.read(before)
    assert found == bench.expected and not numbers[3]
    log.data = bytearray(done[0])
    log.write()


def check_debugfs(bench):
    """Journals of an independent writer; it ties checksums to metadata_csum."""
    for block in (1024, 4096):
        for option, features in (("", 0), ("-c -v 2", SUMS2), ("-c -v 3", SUMS3)):
            image = bench.image(f"debugfs-{block}-{features}", "16M", None,
                                *(("-O", "metadata_csum,^uninit_bg") if features else ()), block=block)
            texts = {"first": b"1" * 3 * block, "magic": struct.pack(">I", MAGIC) * (block // 4), "lost": b"2" * block}
            for name, contents in texts.items():
                (bench.work / name).write_bytes(contents)
            number = blocks_of(image, "/md/big")
            for transaction in (f"-b {number[0]},{number[1]},{number[2]} {bench.work / 'first'}",
                                f"-b {number[1]} {bench.work / 'magic'}", f"-r {number[2]}",
                                f"-b {number[3]} -c {bench.work / 'lost'}"):  # -c leaves the commit block out
                debug(image, f"jo {option}", f"jw {transaction}", "jc")
            expected = dict(bench.expected)
            mode, time, data = expected["md/big"]
            expected["md/big"] = mode, time, texts["first"][:block] + texts["magic"] + data[2 * block:]
            found, numbers = bench.read(image)
            assert found == expected and numbers[2] & 0x18 == features and numbers[3] == 2, numbers
            assert bench.read(bench.recovered(image, E2FSCK, "-fy", "-E", "journal_only"))[0] == expected


def trailer(record):
    """NVM_SetCheckNo of libnvram.so: 0xaa and a sum that adds even bytes and xors odd ones."""
    total = 0
    for index, byte in enumerate(record):
        total = total ^ byte if index & 1 else total + byte & 0xff
    return record + bytes((0xaa, total))


def check_windows(bench):
    rng = random.Random(1)
    source, images = bench.work / "windows", bench.work / "images"
    images.mkdir()

    def make(root, files, folders=()):
        for name in folders:
            (root / name).mkdir(parents=True, exist_ok=True)
        for name, contents in files.items():
            path = Path(os.fsdecode(os.path.join(os.fsencode(root), name)))
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(rng.randbytes(contents) if isinstance(contents, int) else contents)

    wifi = rng.randbytes(2048)
    make(source / "nvdata", {
        b"md/big": 70000, b"md/none": 0, b"md/a:b?\x01": 5000, b"md/\xc3\xa4": 10, b"md/NVRAM/NVD_DATA/X_000": 100,
        b"md/NVRAM/CALIBRAT/Y_000": 4096, b"md/holes": b"1" * 9000 + bytes(9000) + b"2",
        b"md_cmn/common": 300, b"md_cmn/sub/one": 20, b"APCFG/APRDEB/WIFI": trailer(wifi), b"APCFG/APRDEB/PLAIN": wifi,
        b"APCFG/APRDEB/BT_Addr": trailer(rng.randbytes(6136)), b"APCFG/APRDEB/BADSUM": wifi[1:2] + trailer(wifi)[1:],
        b"APCFG/APRDEB/BADMARK": wifi + b"\xab" + trailer(wifi)[-1:]}, ["md/NVRAM/EMPTY"])
    make(source / "protect1", {b"md/NVRAM/IMPORTNT/P_000": 700, b"md/second": 5000})
    make(source / "protect2", {b"md/NVRAM/IMPORTNT/P_000": 700, b"md/third": 5000})
    make(source / "nvcfg", {b"one": 100, b"folder/two": 200})
    (source / "nvdata/md/none").chmod(0o440)
    (source / "nvdata/md/link").symlink_to("big")
    for path in sorted(source.rglob("*"), reverse=True):
        os.utime(path, (1_600_000_000, 1_500_000_000 + len(path.name)), follow_symlinks=False)

    def image(name, folder, size="8M", *options):
        path = bench.image(f"images/{name}", size, folder, *options)
        assert path.stat().st_size == int(size[:-1]) << 20
        return path

    nvdata = image("nvdata", source / "nvdata", "64M")
    log = Log(nvdata, 0, 1, 7)  # one block of a file is only in the journal
    number = blocks_of(nvdata, "/md/big")[3]
    log.blocks([(number, log.get(number))])
    log.commit()
    log.put(number, bytes(4096))
    log.write()
    image("protect1", source / "protect1")
    image("protect2", source / "protect2")
    repaired(image("nvcfg", source / "nvcfg", "32M"))

    (images / "foreign.img").write_bytes(bytes(8 << 20))
    for name, offset, value in (("feature", 1024 + 0x61, b"\x04"), ("group", 4096 + 0x0c, b"\xff")):
        data = bytearray((images / "protect1.img").read_bytes())
        data[offset:offset + 1] = value
        (images / f"{name}.img").write_bytes(data)
    make(bench.work / "empty", {b"other": 10})
    make(bench.work / "file", {b"md": 10})
    make(bench.work / "case", {b"md/Name": 10, b"md/NAME": 10})
    make(bench.work / "deep", {b"md/" + b"d/" * 30 + b"end": 10})
    make(bench.work / "loop", {b"md/sub/one": 10})
    for name in ("empty", "file", "case", "deep", "loop"):
        image(name, bench.work / name)
    debug(images / "loop.img", "link /md /md/sub/again")
    make(bench.work / "web", {}, ["md" + "/a" * 12])  # 2^12 ways through 12 folders
    image("web", bench.work / "web", "8M", "-N", 128)
    debug(images / "web.img", *(f"link /md{'/a' * depth} /md{'/a' * (depth - 1)}/b" for depth in range(1, 13)))

    binary = bench.work / "NvDataTest"
    quiet(bench.compiler, "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fshort-wchar", "-Wno-multichar",
          "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-I", HERE / "Tests/include",
          HERE / "Tests/NvDataTest.c", HERE / "MtkExt4.c", "-o", binary)
    print(quiet(binary, source, images).strip())


def check_arm64(bench):
    """Compile as the drivers that take these sources do."""
    version = "10.0.26100.0"
    wdk, sdk = (TOOLCHAIN / name / f"c/Include/{version}" for name in ("microsoft.windows.wdk.arm64",
                                                                       "microsoft.windows.sdk.cpp"))
    includes = [wdk / "km", wdk / "shared", sdk / "shared", sdk / "ucrt", sdk / "um",
                next((TOOLCHAIN / "msvc-crt-headers").rglob("excpt.h")).parent]
    overlay = bench.work / "wdk.json"
    overlay.write_text(json.dumps({"version": 0, "case-sensitive": False, "roots": [
        {"type": "directory", "name": str(folder), "contents": [
            {"type": "file", "name": str(path.relative_to(folder)), "external-contents": str(path)}
            for path in folder.rglob("*") if path.is_file()]} for folder in includes]}))
    for name in ("MtkExt4", "MtkNvData"):
        target = bench.work / f"{name}.obj"
        quiet("clang", "--driver-mode=cl", "--target=arm64-pc-windows-msvc", "/nologo", "/c", "/kernel", "/O2", "/GS",
              "/Zl", "/W4", "/WX", "/Gy", "/D_ARM64_", "/DWIN64", "/DWINVER=0x0A00", "/D_WIN32_WINNT=0x0A00",
              "/DNTDDI_VERSION=0x0A000010", "/clang:-Wno-invalid-token-paste", "/clang:-Wno-nonportable-include-path",
              "/clang:-Wno-ignored-attributes", "/clang:-ivfsoverlay", f"/clang:{overlay}",
              *(f"/imsvc{folder}" for folder in includes), f"/Tc{HERE / name}.c", f"/Fo{target}")
        assert "IMAGE_FILE_MACHINE_ARM64" in quiet("llvm-readobj", "--file-headers", target)
    print("MtkNvData: ARM64 kernel objects compiled with the WDK")


def fuzz(bench, seconds, jobs):
    binary = bench.work / "Ext4Fuzz"
    quiet("clang", "-std=c11", "-D_DEFAULT_SOURCE", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-DFUZZ",
          "-fsanitize=fuzzer,address,undefined", "-fno-sanitize-recover=all", HERE / "Tests/Ext4Test.c", "-o", binary)
    images = [bench.work / f"{name}.img"
              for name in ("stock-8M", "mapped", "wide-k1", "j4", "j1-wide", "j4-v3", "j1-v2")]

    def run(image):
        folder = Path(tempfile.mkdtemp(dir=bench.work))
        result = subprocess.run([binary, f"-max_total_time={seconds}", "-max_len=112", "-print_final_stats=1", folder],
                                cwd=folder, env={**os.environ, "EXT4_IMAGE": image}, capture_output=True, text=True)
        assert result.returncode == 0, (image.name, result.stderr[-6000:])
        return next(int(line.split()[-1]) for line in result.stderr.splitlines() if "number_of_executed_units" in line)

    with ThreadPoolExecutor(jobs) as pool:
        counts = zip(images, pool.map(run, images))
        print("MtkExt4 fuzzing: " + ", ".join(f"{image.stem} {count} runs" for image, count in counts))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fuzz", type=int, default=0, metavar="SECONDS", help="per image")
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args()
    if not (MKE2FS and DEBUGFS and E2FSCK):
        parser.error("e2fsprogs is needed")
    with tempfile.TemporaryDirectory(prefix="mtk-nvdata-") as directory:
        bench = Bench(Path(directory))
        check_shapes(bench)
        check_maps(bench)
        for name, block, features in (("j4", 4096, 0), ("j1", 1024, 0), ("j4-v2", 4096, SUMS2), ("j4-v3", 4096, SUMS3),
                                      ("j1-v2", 1024, SUMS2)):
            check_journal(bench, name, block, features)
        for name, block, features in (("j1-wide", 1024, WIDE), ("j4-wide-v2", 4096, WIDE | SUMS2),
                                      ("j4-wide-v3", 4096, WIDE | SUMS3)):
            check_journal(bench, name, block, features, "-O", "64bit,flex_bg")
        check_journal(bench, "j1-mapped", 1024, 0, "-O", "^extent")
        check_debugfs(bench)
        print(f"MtkExt4: {bench.checks} trees compared")
        check_windows(bench)
        check_arm64(bench)
        if args.fuzz:
            fuzz(bench, args.fuzz, args.jobs)


if __name__ == "__main__":
    main()
