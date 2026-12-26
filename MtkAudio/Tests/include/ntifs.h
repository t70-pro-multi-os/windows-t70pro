// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_AUDIO_TEST_NTIFS_H
#define MTK_AUDIO_TEST_NTIFS_H
#include <ntddk.h>
struct SECURITY_SUBJECT_CONTEXT {void *ClientToken,*PrimaryToken;};
static thread_local bool SpeechAdmin,SpeechRestricted,SpeechImpersonating;
static inline void *PsGetCurrentThread(){return &SpeechAdmin;}
static inline void SeCaptureSubjectContext(SECURITY_SUBJECT_CONTEXT *C){
 C->ClientToken=SpeechImpersonating?C:nullptr;
 C->PrimaryToken=PsGetCurrentThread();
}
static inline void *SeQuerySubjectContextToken(SECURITY_SUBJECT_CONTEXT *C){
 return C->ClientToken?C->ClientToken:C->PrimaryToken;
}
static inline bool SeTokenIsAdmin(void *){return SpeechAdmin;}
static inline bool SeTokenIsRestricted(void *){return SpeechRestricted;}
static inline void SeReleaseSubjectContext(SECURITY_SUBJECT_CONTEXT *){}
#endif
