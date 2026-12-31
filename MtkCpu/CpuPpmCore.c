// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "CpuPpmCore.h"

static int Digit(uint16_t C) { return C>='0'&&C<='9'; }
static uint16_t Upper(uint16_t C) { return C>='a'&&C<='z'?(uint16_t)(C-'a'+'A'):C; }
static int Match(const uint16_t *S,uint32_t N,uint32_t At,const char *Text,uint32_t Length) {
  if(At>N||Length>N-At)return 0;
  for(uint32_t I=0;I<Length;I++)if(Upper(S[At+I])!=(uint16_t)Text[I])return 0;
  return 1;
}
int MtkCpuPpmBuild(const uint32_t *FrequenciesKhz, uint32_t Count,
  uint32_t CapacityDmipsMhz, MTK_CPU_PPM_DOMAIN *Output) {
  MTK_CPU_PPM_DOMAIN Result = {0};
  if (!Count || Count > MTK_CPU_PPM_MAX_OPPS) return 0;
  Result.Count = Count;
  for (uint32_t Index = 0; Index < Count; ++Index) {
    uint32_t Performance = (uint32_t)(((uint64_t)FrequenciesKhz[Index] * CapacityDmipsMhz + 512000U) / 1024000U);
    if (!Performance || (Index && Performance >= Result.Performance[Index - 1U])) return 0;
    Result.FrequencyKhz[Index] = FrequenciesKhz[Index];
    Result.Performance[Index] = Performance;
  }
  *Output = Result;
  return 1;
}

uint32_t MtkCpuPpmSelect(const MTK_CPU_PPM_DOMAIN *Domain, uint32_t Minimum,
                         uint32_t Desired, uint32_t Maximum) {
  uint32_t Target = Desired > Minimum ? Desired : Minimum;
  /* An unachievable wish clamps to the ceiling; a real floor (Minimum above
   * it) still wins (MSDN PEP_PPM_PERF_SET absolute bounds). */
  if (Target > Maximum) Target = Minimum > Maximum ? Minimum : Maximum;
  uint32_t First = 0, Last = Domain->Count ? Domain->Count - 1U : 0;
  /* Both tests become false at most once as the table goes down. The second
   * permits the first slower OPP when no OPP in the request window exists. */
  while (First < Last) {
    uint32_t Middle = First + (Last - First + 1U) / 2U;
    if (Domain->Performance[Middle] >= Target ||
        (Target <= Maximum && Domain->Performance[Middle - 1U] > Maximum))
      First = Middle;
    else
      Last = Middle - 1U;
  }
  return First;
}

int MtkCpuPpmUidFromDeviceId(const uint16_t *Id,uint32_t Characters,uint32_t *Uid) {
  uint32_t Found=UINT32_MAX,Length=Characters,LastSlash=UINT32_MAX;
  if(!Id||!Uid)return 0;
  while(Length&&Id[Length-1U]==0U)Length--;
  for(uint32_t I=0;I<Length;I++) {
    if(Id[I]=='\\')LastSlash=I;
    if(I+4U<=Length&&Match(Id,Length,I,"CPU",3U)&&Digit(Id[I+3U])) {
      uint32_t Value=0,J=I+3U;
      while(J<Length&&Digit(Id[J])) {
        Value=Value*10U+(uint32_t)(Id[J]-'0');
        if(Value>7U)return 0;
        J++;
      }
      if(J<Length&&Id[J]!=0U&&Id[J]!='\\'&&Id[J]!='.'&&Id[J]!='&'&&Id[J]!='#')continue;
      if(Found!=UINT32_MAX&&Found!=Value)return 0;
      Found=Value;
    }
  }
  if(Found==UINT32_MAX) {
    int HasHid=0;
    for(uint32_t I=0;I+8U<=Length;I++)if(Match(Id,Length,I,"ACPI0007",8U)){HasHid=1;break;}
    if(HasHid&&LastSlash!=UINT32_MAX&&LastSlash+1U<Length) {
      uint32_t Value=0;
      for(uint32_t I=LastSlash+1U;I<Length;I++) {
        if(!Digit(Id[I]))return 0;
        Value=Value*10U+(uint32_t)(Id[I]-'0');
        if(Value>7U)return 0;
      }
      Found=Value;
    }
  }
  if(Found>7U)return 0;
  *Uid=Found;return 1;
}
