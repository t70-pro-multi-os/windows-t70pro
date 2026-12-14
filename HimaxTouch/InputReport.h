// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef HIMAX_INPUT_REPORT_H
#define HIMAX_INPUT_REPORT_H
#include <Library/HimaxCore.h>

/* Raw HX83132 frames use the stock portrait panel frame: X=0..1400, Y=0..2240.
 * The Windows desktop scans the same panel as a 2240x1400 landscape display, so
 * reports are transformed before they reach VHF. The device key exposes the
 * selected mapping as the "MtkOrientation" DWORD:
 *   0 portrait passthrough (X=rawX, Y=rawY)
 *   1 landscape, shared corner (X=rawY, Y=rawX)
 *   2 landscape, Y flipped   (X=rawY, Y=1400-rawX)   [default]
 *   3 landscape, X flipped   (X=2240-rawY, Y=rawX)
 *   4 landscape, both flipped (X=2240-rawY, Y=1400-rawX)
 * Windows display rotation still applies on top of the hardware mapping. */
#pragma pack(push,1)
typedef struct {
  unsigned char ContactId, Flags;
  unsigned short X, Y;
  unsigned char Pressure;
} HM_HID_CONTACT;
typedef struct {
  unsigned char ReportId, ContactCount;
  HM_HID_CONTACT Contacts[HM_MAX_CONTACTS];
  unsigned short ScanTime;
} HM_HID_REPORT;
#pragma pack(pop)
typedef struct {
  unsigned short ActiveMask;
  HM_HID_CONTACT Last[HM_MAX_CONTACTS];
} HM_HID_STATE;
typedef char HM_HID_REPORT_SIZE_MUST_BE_74[(sizeof(HM_HID_REPORT)==74)?1:-1];

/* Pen input report 3 (integrated pen collection). Flags: bit0 Tip, bit1
 * Barrel, bit2 Secondary Barrel, bit3 In Range. X/Y are in 1/10 of the touch
 * units, tilt in 0.01 degree, Serial/Serial2 the low and high 32 bits of the
 * pen ID (0 while unknown). */
#define HM_PEN_REPORT_ID 3
#define HM_PEN_TIP 0x01
#define HM_PEN_BARREL 0x02
#define HM_PEN_BARREL2 0x04
#define HM_PEN_IN_RANGE 0x08
#define HM_PEN_PRESSURE_MAX 4095
#define HM_PEN_TILT_MAX 60
#pragma pack(push,1)
typedef struct {
  unsigned char ReportId, Flags;
  unsigned short X, Y, Pressure;
  short TiltX, TiltY;
  unsigned int Serial, Serial2;
} HM_HID_PEN_REPORT;
#pragma pack(pop)
typedef char HM_HID_PEN_REPORT_SIZE_MUST_BE_20[(sizeof(HM_HID_PEN_REPORT)==20)?1:-1];
/* What the host was last told about the pen, plus the pen ID being assembled
 * from ID frames (four parts of two bytes) and the last battery byte. */
typedef struct {
  unsigned char InRange, Tip, IdParts, BatteryValid, Battery;
  unsigned short X, Y;
  unsigned char Id[8];
  unsigned int Serial, Serial2;
  unsigned IdMatches, IdMismatches;
} HM_PEN_STATE;

#define HM_RAW_X_MAX 1400
#define HM_RAW_Y_MAX 2240
#define HM_SCREEN_X_MAX 2240
#define HM_SCREEN_Y_MAX 1400
#define HM_PEN_RAW_X_MAX (HM_RAW_X_MAX*HM_PEN_RATIO)
#define HM_PEN_RAW_Y_MAX (HM_RAW_Y_MAX*HM_PEN_RATIO)

typedef enum {
  HmOrientationPortrait = 0,
  HmOrientationLandscapeXY = 1,
  HmOrientationLandscapeXYFlipY = 2,
  HmOrientationLandscapeXYFlipX = 3,
  HmOrientationLandscapeXYFlipXY = 4
} HM_ORIENTATION;

int HmOrientationValid(HM_ORIENTATION Orientation);
void HmOrientationScreenBounds(HM_ORIENTATION Orientation,
                               unsigned *XMax,unsigned *YMax);
int HmBuildHidReport(const HM_FRAME *Frame,HM_ORIENTATION Orientation,
                     const HM_HID_STATE *Previous,
                     HM_HID_REPORT *Report,HM_HID_STATE *Next);
int HmBuildMaxContactsFeature(unsigned char *Buffer,unsigned Length);
void HmOrientationPenBounds(HM_ORIENTATION Orientation,
                            unsigned *XMax,unsigned *YMax);
/* Sample is a decoded pen block, or NULL when the pen must be taken out of
 * range (stop, fault). Returns 1 with Report filled when the host must be
 * told something, else 0; Next is the state after the report and is valid
 * whenever the arguments are. A sample without the pen ends an in-range pen
 * with one report at its last position. The first report with the tip up
 * after a tip-down report repeats the last tip-down position. */
int HmBuildPenReport(const HM_PEN *Sample,HM_ORIENTATION Orientation,
                     const HM_PEN_STATE *Previous,
                     HM_HID_PEN_REPORT *Report,HM_PEN_STATE *Next);
#endif
