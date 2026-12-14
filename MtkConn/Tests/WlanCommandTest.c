/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "../WlanCommand.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    MTK_WLAN_COMMAND_REGISTERS Registers;
    assert(MtkWlanCommandRegisters(MtkWlanFirmwareDownloadRing, &Registers) == MtkWlanCommandSuccess);
    assert(Registers.Base == 0x4330 && Registers.Count == 0x4334 &&
           Registers.Producer == 0x4338 && Registers.Consumer == 0x433c &&
           Registers.BaseExtension == 0x450c);
    assert(MtkWlanCommandRegisters(MtkWlanCommandRing, &Registers) == MtkWlanCommandSuccess);
    assert(Registers.Base == 0x43f0 && Registers.Producer == 0x43f8 &&
           Registers.Consumer == 0x43fc && Registers.BaseExtension == 0x453c);
    assert(MtkWlanCommandRegisters((MTK_WLAN_COMMAND_RING_ID)0, &Registers) == MtkWlanCommandInvalid);
    assert(Registers.Base == 0x43f0);

    MTK_WLAN_COMMAND_DESCRIPTOR Entries[3] = {0};
    MTK_WLAN_COMMAND_QUEUE Queue;
    uint32_t Slot = 99, Producer = 99;
    assert(MtkWlanCommandQueueInit(&Queue, Entries, 1) == MtkWlanCommandInvalid);
    assert(MtkWlanCommandQueueInit(&Queue, Entries, 3) == MtkWlanCommandSuccess);
    assert(MtkWlanCommandPrepare(&Queue, UINT64_C(0xffffffff0), 17, &Slot, &Producer) == MtkWlanCommandInvalid);
    assert(MtkWlanCommandPrepare(&Queue, UINT64_C(0x1000000000), 1, &Slot, &Producer) == MtkWlanCommandInvalid);
    assert(MtkWlanCommandPrepare(&Queue, 0x1020, 0x4000, &Slot, &Producer) == MtkWlanCommandInvalid);
    assert(Slot == 99 && Producer == 99 && Entries[0].Control == 0 && Queue.Producer == 0);

    assert(MtkWlanCommandPrepare(&Queue, UINT64_C(0xa12345678), 0x234, &Slot, &Producer) == MtkWlanCommandSuccess);
    const unsigned char Expected[16] = {
        0x78, 0x56, 0x34, 0x12, 0, 0, 0x34, 0x42, 0, 0, 0, 0, 0xa, 0, 0, 0
    };
    assert(Slot == 0 && Producer == 1 && memcmp(&Entries[0], Expected, sizeof Expected) == 0);
    assert(MtkWlanCommandPrepare(&Queue, UINT64_C(0xffffffff0), 16, &Slot, &Producer) == MtkWlanCommandSuccess);
    assert(Slot == 1 && Producer == 2);
    assert(MtkWlanCommandPrepare(&Queue, 0x2000, 64, &Slot, &Producer) == MtkWlanCommandFull);
    assert(Slot == 1 && Producer == 2 && Entries[2].Control == 0);

    assert(MtkWlanCommandComplete(&Queue, 1, &Slot) == MtkWlanCommandPending);
    Entries[0].Control |= UINT32_C(0x80000000);
    assert(MtkWlanCommandComplete(&Queue, 0, &Slot) == MtkWlanCommandPending);
    assert(MtkWlanCommandComplete(&Queue, UINT32_MAX, &Slot) == MtkWlanCommandBadConsumer);
    assert(MtkWlanCommandComplete(&Queue, 1, &Slot) == MtkWlanCommandSuccess && Slot == 0);
    assert(MtkWlanCommandComplete(&Queue, 0, &Slot) == MtkWlanCommandBadConsumer && Slot == 0);

    assert(MtkWlanCommandPrepare(&Queue, 0x2000, 64, &Slot, &Producer) == MtkWlanCommandSuccess);
    assert(Slot == 2 && Producer == 0);
    Entries[2].Control |= UINT32_C(0x80000000);
    assert(MtkWlanCommandComplete(&Queue, 0, &Slot) == MtkWlanCommandPending && Slot == 2);
    Entries[1].Control |= UINT32_C(0x80000000);
    assert(MtkWlanCommandComplete(&Queue, 0, &Slot) == MtkWlanCommandSuccess && Slot == 1);
    assert(MtkWlanCommandComplete(&Queue, 0, &Slot) == MtkWlanCommandSuccess && Slot == 2);
    assert(MtkWlanCommandComplete(&Queue, 0, &Slot) == MtkWlanCommandPending);
    assert(MtkWlanCommandPrepare(&Queue, 0x3000, 8, &Slot, &Producer) == MtkWlanCommandSuccess);
    assert(Slot == 0 && Producer == 1 && Entries[0].Control == UINT32_C(0x40080000));
    puts("SOC2_1X1 WLAN command DMA: address, descriptor and ring ownership checks passed");
    return 0;
}
