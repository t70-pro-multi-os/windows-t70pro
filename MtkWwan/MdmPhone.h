/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_WWAN_MDM_PHONE_H
#define MTK_WWAN_MDM_PHONE_H

#include <stdint.h>

#define MDM_PHONE_VERSION 1U

#define MDM_PHONE_ACTION_DIAL 1U
#define MDM_PHONE_ACTION_ANSWER 2U
#define MDM_PHONE_ACTION_HANGUP 3U /* also rejects an incoming call */
#define MDM_PHONE_ACTION_REFRESH 4U

#define MDM_PHONE_STATE_IDLE 0U
#define MDM_PHONE_STATE_RINGING 1U
#define MDM_PHONE_STATE_DIALING 2U
#define MDM_PHONE_STATE_ACTIVE 3U
#define MDM_PHONE_STATE_ENDING 4U

#define MDM_PHONE_IMS_UNKNOWN 0U
#define MDM_PHONE_IMS_NOT_REGISTERED 1U
#define MDM_PHONE_IMS_REGISTERED 2U

/* Use the Sequence returned by the most recent status read, including for
   refresh. Only Dial takes a number (optional '+' then digits and a NUL). */
typedef struct {
  uint32_t Version, Action, Sequence;
  char Number[32];
} MDM_PHONE_REQUEST;

/* Pending is an action or zero. Result is zero for normal operation and
   otherwise an AT_RESULT error. Only State reports the call's progress.
   Number belongs to the current call. Never persist or log this structure. */
typedef struct {
  uint32_t Version, Sequence, State, Ims, Pending, Result;
  uint32_t SmsReady, SmsStorageKnown, SmsEvents;
  char Number[32];
} MDM_PHONE_STATUS;

#endif
