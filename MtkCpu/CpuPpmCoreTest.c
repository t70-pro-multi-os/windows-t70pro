// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "CpuPpmCore.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static unsigned Checks;
#define CHECK(X) do { Checks++;assert(X); } while(0)

/* Stock cpufreq_table_find_index_dl (kernel-6.12/include/linux/cpufreq.h) on a
 * descending table: the slowest speed that is not below the target, or the
 * fastest one when the target is above the table. */
static uint32_t StockIndex(const MTK_CPU_PPM_DOMAIN *D,uint32_t Target) {
  uint32_t Best=0;
  for(uint32_t I=0;I<D->Count;I++) {
    if(D->Performance[I]==Target)return I;
    if(D->Performance[I]>Target){Best=I;continue;}
    return I?Best:I;
  }
  return Best;
}

static void CheckSelect(const MTK_CPU_PPM_DOMAIN *D) {
  uint32_t Highest=D->Performance[0],Lowest=D->Performance[D->Count-1U];
  for(uint32_t Desired=0;Desired<=Highest+2U;Desired++) {
    CHECK(MtkCpuPpmSelect(D,0,Desired,Highest)==StockIndex(D,Desired));
    for(uint32_t Step=0;Step<4U;Step++) {
      uint32_t Maximum=Desired+Step*37U,Index=MtkCpuPpmSelect(D,0,Desired,Maximum);
      CHECK(Index<D->Count&&(D->Performance[Index]<=Maximum||Index==D->Count-1U));
      /* The limit is the only reason to miss the request. */
      CHECK(D->Performance[Index]>=Desired||!Index||D->Performance[Index-1U]>Maximum);
      CHECK(D->Performance[Index]<=Desired||Index==D->Count-1U||D->Performance[Index+1U]<Desired);
    }
  }
  CHECK(MtkCpuPpmSelect(D,0,Highest,Lowest)==D->Count-1U&&MtkCpuPpmSelect(D,0,0,0)==D->Count-1U);
  /* MinimumPerformance is an absolute floor (MSDN PEP_PPM_PERF_SET): a request
   * below it selects the floor, and the floor beats an incompatible ceiling. */
  for(uint32_t Minimum=0;Minimum<=Highest;Minimum+=37U)
    for(uint32_t Desired=0;Desired<=Highest+2U;Desired++)
      CHECK(MtkCpuPpmSelect(D,Minimum,Desired,Highest)==StockIndex(D,Desired>Minimum?Desired:Minimum));
  CHECK(MtkCpuPpmSelect(D,Highest,0,Lowest)==0&&
        MtkCpuPpmSelect(D,(Lowest+Highest)/2U,Lowest,Lowest)==StockIndex(D,(Lowest+Highest)/2U));
}

int main(void) {
  /* Limits of the stock policies: 500-2000 MHz on cpu0-5, 725-2200 MHz on
   * cpu6-7; capacity-dmips-mhz 383 and 1024. */
  static const uint32_t Little[]={2000000,1800000,1500000,1000000,500000};
  static const uint32_t Big[]={2200000,1900000,1300000,725000};
  static const uint32_t Repeated[]={2000000,1500000,1500000},Rising[]={500000,2000000},Empty[]={0,0};
  uint32_t Many[MTK_CPU_PPM_MAX_OPPS+1U],Uid=99;
  MTK_CPU_PPM_DOMAIN D[MTK_CPU_PPM_DOMAINS],Kept;
  CHECK(MtkCpuPpmBuild(Little,5,383,&D[0])&&MtkCpuPpmBuild(Big,4,1024,&D[1]));
  CHECK(D[0].Count==5&&D[0].Performance[0]==748&&D[0].Performance[1]==673&&D[0].Performance[2]==561&&
        D[0].Performance[3]==374&&D[0].Performance[4]==187&&D[0].FrequencyKhz[4]==500000);
  CHECK(D[1].Count==4&&D[1].Performance[0]==2200&&D[1].Performance[1]==1900&&D[1].Performance[2]==1300&&
        D[1].Performance[3]==725&&D[1].FrequencyKhz[0]==2200000);
  CheckSelect(&D[0]);CheckSelect(&D[1]);

  for(uint32_t I=0;I<=MTK_CPU_PPM_MAX_OPPS;I++)Many[I]=(2200U-40U*I)*1000U;
  CHECK(MtkCpuPpmBuild(Many,MTK_CPU_PPM_MAX_OPPS,383,&D[0])&&D[0].Count==MTK_CPU_PPM_MAX_OPPS);
  CheckSelect(&D[0]);
  Kept=D[0];
  CHECK(!MtkCpuPpmBuild(Many,MTK_CPU_PPM_MAX_OPPS+1U,383,&D[0])&&!MtkCpuPpmBuild(Many,0,383,&D[0]));
  CHECK(!MtkCpuPpmBuild(Repeated,3,383,&D[0])&&!MtkCpuPpmBuild(Rising,2,383,&D[0])&&
        !MtkCpuPpmBuild(Empty,1,383,&D[0])&&!memcmp(&Kept,&D[0],sizeof(Kept)));

  static const uint16_t Namespace0[]={ '\\','_','S','B','.','C','P','U','0' };
  static const uint16_t Namespace7[]={ '\\','_','S','B','.','C','P','U','7' };
  static const uint16_t Pnp6[]={ 'A','C','P','I','\\','A','C','P','I','0','0','0','7','\\','6' };
  static const uint16_t Bad[]={ 'A','C','P','I','\\','O','T','H','E','R','\\','6' };
  static const uint16_t Pnp8[]={ 'A','C','P','I','\\','A','C','P','I','0','0','0','7','\\','8' };
  CHECK(MtkCpuPpmUidFromDeviceId(Namespace0,sizeof(Namespace0)/2,&Uid)&&Uid==0);
  CHECK(MtkCpuPpmUidFromDeviceId(Namespace7,sizeof(Namespace7)/2,&Uid)&&Uid==7);
  CHECK(MtkCpuPpmUidFromDeviceId(Pnp6,sizeof(Pnp6)/2,&Uid)&&Uid==6);
  Uid=99;CHECK(!MtkCpuPpmUidFromDeviceId(Bad,sizeof(Bad)/2,&Uid)&&Uid==99);
  Uid=99;CHECK(!MtkCpuPpmUidFromDeviceId(Pnp8,sizeof(Pnp8)/2,&Uid)&&Uid==99);
  printf("CPU PPM scale/domain mapping: %u checks passed\n",Checks);
  return 0;
}
