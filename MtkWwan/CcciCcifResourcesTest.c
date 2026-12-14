/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "CcciCcifResources.h"
#include <stdio.h>
#include <string.h>

static unsigned Checks, Failure;
#define CHECK(X) do { ++Checks; if (!(X) && !Failure) Failure = __LINE__; } while (0)

static void TestValidAndUnorderedResources(void)
{
  MTK_CCCI_CCIF_RESOURCE R[4]={
    {MtkCcciCcifResourceInterrupt,259U,0U,1U,1U,0U},
    {MtkCcciCcifResourceMemory,UINT64_C(0x1020a000),0x1000U,0U,0U,0U},
    {MtkCcciCcifResourceInterrupt,258U,0U,1U,1U,0U},
    {MtkCcciCcifResourceMemory,UINT64_C(0x10209000),0x1000U,0U,0U,0U}
  };
  MTK_CCCI_CCIF_RESOURCE_MAP Map={0};
  CHECK(MtkCcciCcifMapResources(R,4U,&Map)==MtkCcciCcifResourceSuccess);
  CHECK(Map.ApBase==UINT64_C(0x10209000));
  CHECK(Map.ModemBase==UINT64_C(0x1020a000));
  CHECK(Map.DataInterrupt==258U && Map.ExceptionInterrupt==259U);
}

static void TestRejectsMalformedResourcesAtomically(void)
{
  MTK_CCCI_CCIF_RESOURCE R[4]={
    {MtkCcciCcifResourceMemory,UINT64_C(0x10209000),0x1000U,0U,0U,0U},
    {MtkCcciCcifResourceMemory,UINT64_C(0x1020a000),0x1000U,0U,0U,0U},
    {MtkCcciCcifResourceInterrupt,258U,0U,1U,1U,0U},
    {MtkCcciCcifResourceInterrupt,259U,0U,1U,1U,0U}
  };
  MTK_CCCI_CCIF_RESOURCE_MAP Map,Before;
  memset(&Map,0xa5,sizeof(Map)); Before=Map;
  CHECK(MtkCcciCcifMapResources(NULL,4U,&Map)==MtkCcciCcifResourceInvalid);
  CHECK(memcmp(&Map,&Before,sizeof(Map))==0);
  CHECK(MtkCcciCcifMapResources(R,3U,&Map)==MtkCcciCcifResourceMismatch);
  CHECK(memcmp(&Map,&Before,sizeof(Map))==0);

  R[1].Start=R[0].Start;
  CHECK(MtkCcciCcifMapResources(R,4U,&Map)==MtkCcciCcifResourceMismatch);
  CHECK(memcmp(&Map,&Before,sizeof(Map))==0);
  R[1].Start=UINT64_C(0x1020a000); R[1].Length=0x2000U;
  CHECK(MtkCcciCcifMapResources(R,4U,&Map)==MtkCcciCcifResourceMismatch);
  R[1].Length=0x1000U; R[0].Shared=1U;
  CHECK(MtkCcciCcifMapResources(R,4U,&Map)==MtkCcciCcifResourceMismatch);
  R[0].Shared=0U; R[2].LevelTriggered=0U;
  CHECK(MtkCcciCcifMapResources(R,4U,&Map)==MtkCcciCcifResourceMismatch);
  R[2].LevelTriggered=1U; R[2].ActiveHigh=0U;
  CHECK(MtkCcciCcifMapResources(R,4U,&Map)==MtkCcciCcifResourceMismatch);
  R[2].ActiveHigh=1U; R[3].Start=260U;
  CHECK(MtkCcciCcifMapResources(R,4U,&Map)==MtkCcciCcifResourceMismatch);
  CHECK(memcmp(&Map,&Before,sizeof(Map))==0);
}

int main(void)
{
  TestValidAndUnorderedResources();
  TestRejectsMalformedResourcesAtomically();
  if (Failure) {
    fprintf(stderr,"CcciCcifResourcesTest failed at line %u after %u checks\n",
            Failure,Checks);
    return (int)Failure;
  }
  printf("HANA6798 CCIF resource map: %u checks passed\n",Checks);
  return 0;
}
