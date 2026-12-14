#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check that MtkSd.inf gives sdport the command tables sdstor.sys needs.

sdport.sys (10.0.26100, the WinPE and Setup image of build 26300) loads two
256-byte tables in SdPortInitialize -> SdhostLoadGlobalRegistryValues from
<miniport service key>\\Parameters, values SdCmdFlags and SdAppCmdFlags
(REG_BINARY pairs of command index and flags, SdhostGetRegistryCommandFlags).
Both tables start zeroed. SdhostPdoDeviceCommand checks every command a child
function driver sends (sdstor.sys uses it for SEND_CID, SEND_CSD and all block
I/O) and fails it with STATUS_ACCESS_DENIED when the flags do not allow it.
MtkSd 0.2.7.0 had no such values: the card initialised, then sdstor's first
command (CMD10, SdStorInitializeFdoDevice) was refused and START failed with
0xC0000022 (11-30 device run).

Usage: test-inf.py [--inf MtkSd.inf] [--sdbus-inf sdbus.inf]
"""
import argparse
from pathlib import Path
import re

root = Path(__file__).resolve().parent
parser = argparse.ArgumentParser()
parser.add_argument("--inf", type=Path, default=root / "MtkSd.inf")
parser.add_argument("--sdbus-inf", type=Path,
                    help="inbox sdbus.inf (UTF-16) to compare the tables with")
args = parser.parse_args()

ACCESS_DENIED = 0xC0000022
MEDIA_WRITE_PROTECTED = 0xC00000A2
INVALID_PARAMETER = 0xC000000D
QUEUED = 0

# SDBUS_FUNCTION_TYPE kept in the PDO extension (+0xb4) and returned as
# property 4, which sdstor compares with 2 before treating the card as SD.
SDIO, SD_MEMORY, SD_COMBO = 1, 2, 3
STANDARD, APP = 0, 1                      # SD_COMMAND_CLASS
CMD_ONLY, SINGLE, MULTI, MULTI_NO_STOP = 1, 2, 3, 4   # SD_TRANSFER_TYPE
READ, WRITE = 1, 2                        # SD_TRANSFER_DIRECTION
R1, R1B, R2 = 2, 3, 4                     # SD_RESPONSE_TYPE (ntddsd.h)

# The table that the inbox sdbus.inf writes for its own sdport-based host
# (SDBUSServiceReg) and that the WDK sdhc sample INF uses.
INBOX_CMD = {0x05: 0x01, 0x06: 0x01, 0x08: 0x11, 0x09: 0x19, 0x0A: 0x19,
             0x0D: 0x11, 0x10: 0x01, 0x11: 0x01, 0x12: 0x01, 0x17: 0x01,
             0x18: 0x05, 0x19: 0x05, 0x1A: 0x01, 0x1B: 0x01, 0x1C: 0x01,
             0x20: 0x05, 0x21: 0x05, 0x26: 0x05, 0x2A: 0x01, 0x34: 0x02,
             0x35: 0x02, 0x37: 0x01, 0x38: 0x01, 0x22: 0x01, 0x23: 0x05,
             0x24: 0x01, 0x25: 0x01}
INBOX_APP = {0x06: 0x01, 0x0D: 0x01, 0x16: 0x01, 0x17: 0x01, 0x33: 0x01,
             0x12: 0x01, 0x19: 0x01, 0x1A: 0x01, 0x26: 0x01, 0x2B: 0x01,
             0x2C: 0x01, 0x2D: 0x01, 0x2E: 0x01, 0x2F: 0x01, 0x30: 0x01,
             0x31: 0x01}

# SDCMD_DESCRIPTORs in sdstor.sys 10.0.26100.8972 that reach an SD memory
# card: (name, class, command, transfer type, direction, response).
SDSTOR_SD_COMMANDS = (
    ("SendCidDesc", STANDARD, 10, CMD_ONLY, WRITE, R2),
    ("SendCsdDesc", STANDARD, 9, CMD_ONLY, WRITE, R2),
    ("SdCmdDescSendStatus", STANDARD, 13, CMD_ONLY, 0, R1),
    ("SdReadSingleBlockDesc", STANDARD, 17, SINGLE, READ, R1),
    ("SdReadMultiBlockDesc", STANDARD, 18, MULTI, READ, R1),
    ("SdReadMultiBlockNoCmd12Desc", STANDARD, 18, MULTI_NO_STOP, READ, R1),
    ("SdWriteSingleBlockDesc", STANDARD, 24, SINGLE, WRITE, R1),
    ("SdWriteMultiBlockDesc", STANDARD, 25, MULTI, WRITE, R1),
    ("SdWriteMultiBlockNoCmd12Desc", STANDARD, 25, MULTI_NO_STOP, WRITE, R1),
    ("SdGetMediaIdDesc", APP, 44, SINGLE, READ, R1),
)

# sdstor never erases an SD card (no TRIM for SD; sdport completes
# SDRF_ERASE_COMMAND without a command). CMD32/33/38 arrive only through the
# IOCTL_SFFDISK_DEVICE_COMMAND pass-through (SdStorSffdiskDeviceCommand),
# whose own sdstor.inf table lists 20, 21 and 26. sdport then turns a
# CMD_ONLY descriptor into a command without a direction.
SFFDISK_ERASE_COMMANDS = (
    ("ERASE_WR_BLK_START", STANDARD, 32, CMD_ONLY, 0, R1),
    ("ERASE_WR_BLK_END", STANDARD, 33, CMD_ONLY, 0, R1),
    ("ERASE", STANDARD, 38, CMD_ONLY, 0, R1B),
)


def logical_lines(text):
    """INF lines with comments removed and backslash continuations joined."""
    out, pending = [], ""
    for raw in text.splitlines():
        line = raw.split(";", 1)[0].rstrip()
        if line.endswith("\\"):
            pending += line[:-1] + " "
            continue
        line = (pending + line).strip()
        pending = ""
        if line:
            out.append(line)
    assert not pending, "INF ends inside a continued line"
    return out


def sections(text):
    """Section name (lower case) to its lines; repeated sections merge, as in setupapi."""
    result, current = {}, None
    for line in logical_lines(text):
        if line.startswith("[") and line.endswith("]"):
            current = line[1:-1].strip().lower()
            result.setdefault(current, [])
        elif current is not None:
            result[current].append(line)
    return result


def keyed(lines):
    values = {}
    for line in lines:
        if "=" in line:
            key, value = line.split("=", 1)
            values.setdefault(key.strip().lower(), []).append(value.strip())
    return values


def service_tables(text):
    """The REG_BINARY Parameters values an AddService section writes to HKR."""
    found = sections(text)
    install = keyed(found["install.nt.services"])
    services = [v for v in install.get("addservice", []) if v.split(",")[0].strip().lower() == "mtksd"]
    assert len(services) == 1, services
    fields = [f.strip() for f in services[0].split(",")]
    assert int(fields[1], 0) & 0x2, "MtkSd is not the function driver (SPSVCINST_ASSOCSERVICE)"
    service = keyed(found[fields[2].lower()])
    values = {}
    for name in ",".join(service.get("addreg", [])).split(","):
        name = name.strip().lower()
        if not name:
            continue
        for line in found[name]:
            parts = [p.strip() for p in line.split(",")]
            if len(parts) < 4 or parts[0].upper() != "HKR":
                continue
            key, value, flags = parts[1].strip('"'), parts[2].strip('"'), int(parts[3] or "0", 0)
            assert flags == 1, (value, "must be FLG_ADDREG_BINVALUETYPE (REG_BINARY)")
            data = bytes(int(b, 16) for b in parts[4:] if b)
            values[(key.lower(), value)] = data
    return values


def load_table(data):
    """SdhostGetRegistryCommandFlags: table[index] = flags for each pair."""
    table = bytearray(256)
    if data is None:
        return table
    assert len(data) % 2 == 0 and data, "SdCmdFlags data must be index/flags pairs"
    for index in range(0, len(data), 2):
        table[data[index]] = data[index + 1]
    return table


def device_command(cmd_table, app_table, function_type, command_class, index,
                   transfer, direction, response, write_protected=False):
    """SdhostPdoDeviceCommand, sdport 10.0.26100 0x1c0002ed8..0x1c0002fe8."""
    if command_class == STANDARD:
        flags = cmd_table[index]
    elif command_class == APP:
        flags = app_table[index]
    else:
        return INVALID_PARAMETER
    if transfer == 0 or response == 0 or (transfer != CMD_ONLY and direction == 0):
        return INVALID_PARAMETER
    if flags & 3 == 0:
        return ACCESS_DENIED
    if function_type in (SD_MEMORY, SD_COMBO) and not flags & 1:
        return ACCESS_DENIED
    if function_type == SDIO and not flags & 2:
        return ACCESS_DENIED
    if function_type == SD_COMBO and command_class == APP:
        return ACCESS_DENIED
    if flags & 4 and write_protected:
        return MEDIA_WRITE_PROTECTED
    return QUEUED


def check_sd_memory(cmd_table, app_table):
    for name, cls, index, transfer, direction, response in SDSTOR_SD_COMMANDS:
        status = device_command(cmd_table, app_table, SD_MEMORY, cls, index, transfer, direction, response)
        assert status == QUEUED, (name, hex(status))
        protected = device_command(cmd_table, app_table, SD_MEMORY, cls, index, transfer, direction,
                                   response, write_protected=True)
        expected = MEDIA_WRITE_PROTECTED if direction == WRITE and transfer != CMD_ONLY else QUEUED
        assert protected == expected, (name, "write protection", hex(protected))
    # The card answers SEND_CSD and SEND_CID only in standby with its RCA.
    for index in (9, 10):
        assert cmd_table[index] & 0x18 == 0x18, ("CMD%d needs deselect and RCA" % index)
    assert cmd_table[13] & 0x10, "CMD13 needs the RCA"
    # Erase reaches the slot, and sdport refuses it while write protected.
    for name, cls, index, transfer, direction, response in SFFDISK_ERASE_COMMANDS:
        status = device_command(cmd_table, app_table, SD_MEMORY, cls, index, transfer, direction, response)
        assert status == QUEUED, (name, hex(status))
        protected = device_command(cmd_table, app_table, SD_MEMORY, cls, index, transfer, direction,
                                   response, write_protected=True)
        assert protected == MEDIA_WRITE_PROTECTED, (name, "write protection", hex(protected))


def inbox_tables(path):
    text = path.read_bytes().decode("utf-16")
    found = sections(text)
    tables = {}
    for line in found["sdbusservicereg"]:
        parts = [p.strip() for p in line.split(",")]
        if parts[0].upper() == "HKR" and parts[2] in ("SdCmdFlags", "SdAppCmdFlags"):
            tables[parts[2]] = bytes(int(b, 16) for b in parts[4:] if b)
    return tables


text = args.inf.read_text()
version = keyed(sections(text)["version"])
strings = keyed(sections(text)["strings"])
assert re.fullmatch(r"\d\d/\d\d/\d{4},\d+\.\d+\.\d+\.\d+", version["driverver"][0]), version
assert "read-only" not in strings["description"][0].lower(), strings["description"]

# The 0.2.7.0 service key had no Parameters: model that card start first.
empty = load_table(None)
assert device_command(empty, empty, SD_MEMORY, STANDARD, 10, CMD_ONLY, WRITE, R2) == ACCESS_DENIED

values = service_tables(text)
cmd_data = values.get(("parameters", "SdCmdFlags"))
app_data = values.get(("parameters", "SdAppCmdFlags"))
assert cmd_data is not None and app_data is not None, \
    "MtkSd.inf must write Parameters SdCmdFlags and SdAppCmdFlags for sdport"
cmd_table, app_table = load_table(cmd_data), load_table(app_data)
check_sd_memory(cmd_table, app_table)
assert cmd_table == load_table(bytes(b for pair in INBOX_CMD.items() for b in pair))
assert app_table == load_table(bytes(b for pair in INBOX_APP.items() for b in pair))
if args.sdbus_inf:
    inbox = inbox_tables(args.sdbus_inf)
    assert load_table(inbox["SdCmdFlags"]) == cmd_table, "SdCmdFlags differs from sdbus.inf"
    assert load_table(inbox["SdAppCmdFlags"]) == app_table, "SdAppCmdFlags differs from sdbus.inf"
print("MtkSd.inf: sdport SdCmdFlags %d and SdAppCmdFlags %d entries; sdstor's %d SD commands pass"
      % (len(cmd_data) // 2, len(app_data) // 2, len(SDSTOR_SD_COMMANDS)))
