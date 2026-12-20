/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "../Front.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint32_t Marker, Previous, RecordedStage, RecordedDetail;
    int32_t RecordedStatus, OpenStatus;
    unsigned Writes, Deletes, Opens, Queries, DmaCreates, Records;
    bool Present;
    unsigned char Buffer[32];
} MODEL;

uint32_t MtkWlanCoreDmaBytes(void) { return 32; }
static bool MarkerRead(void *Context, uint32_t *Value)
{
    MODEL *M = Context;
    *Value = M->Marker;
    return M->Present;
}
static void MarkerWrite(void *Context, uint32_t Value)
{
    MODEL *M = Context;
    M->Marker = Value;
    M->Present = true;
    ++M->Writes;
}
static void MarkerDelete(void *Context)
{
    MODEL *M = Context;
    M->Present = false;
    ++M->Deletes;
}
static void Record(void *Context, uint32_t Stage, int32_t Status, uint32_t Detail)
{
    MODEL *M = Context;
    M->RecordedStage = Stage;
    M->RecordedStatus = Status;
    M->RecordedDetail = Detail;
    ++M->Records;
}
static int32_t Open(void *Context)
{
    MODEL *M = Context;
    ++M->Opens;
    return M->OpenStatus;
}
static int32_t Query(void *Context)
{
    MODEL *M = Context;
    ++M->Queries;
    return FRONT_STATUS_SUCCESS;
}
static int32_t CreateDma(void *Context, uint32_t Bytes, MTK_WLAN_DMA_REGION *Region)
{
    MODEL *M = Context;
    assert(Bytes == sizeof(M->Buffer));
    ++M->DmaCreates;
    Region->Va = M->Buffer;
    Region->Bytes = sizeof(M->Buffer);
    Region->Bus = 0x10000;
    return FRONT_STATUS_SUCCESS;
}
static void Run(uint32_t Previous, bool Present, int32_t OpenStatus)
{
    MODEL Model = {.Marker = Previous, .Present = Present, .OpenStatus = OpenStatus};
    FRONT_OS Os = {.Context = &Model, .MarkerRead = MarkerRead, .MarkerWrite = MarkerWrite,
                   .MarkerDelete = MarkerDelete, .RecordStart = Record, .OpenProvider = Open,
                   .QueryInterface = Query, .CreateDma = CreateDma};
    FRONT Front;
    memset(&Front, 0, sizeof(Front));
    Front.Os = &Os;
    Front.DmaQuiesced = true;
    assert(FrontPrepare(&Front) == OpenStatus);
    assert(Model.Opens == 1 && Model.Deletes == 1 && !Model.Present);
    if (OpenStatus == FRONT_STATUS_SUCCESS) {
        assert(Front.Prepared && Model.Queries == 1 && Model.DmaCreates == 1 && Model.Writes == 3);
        assert(Model.Records == (unsigned)(Present && Previous != 0));
        if (Present && Previous) {
            assert(Model.RecordedStage == MtkWlanFrontInterrupted);
            assert(Model.RecordedStatus == FRONT_STATUS_REQUEST_ABORTED);
            assert(Model.RecordedDetail == Previous);
        }
    } else {
        assert(!Front.Prepared && !Model.Queries && !Model.DmaCreates && Model.Writes == 1);
        assert(Model.RecordedStage == MtkWlanFrontProvider && Model.RecordedStatus == OpenStatus);
    }
}
int main(void)
{
    Run(0, false, FRONT_STATUS_SUCCESS);
    Run(0x103, true, FRONT_STATUS_SUCCESS);
    Run(FRONT_MARKER_MALFORMED, true, FRONT_STATUS_SUCCESS);
    Run(0x103, true, FRONT_STATUS_DEVICE_NOT_READY);
    puts("WLAN surviving-marker and provider-failure checks passed");
    return 0;
}
