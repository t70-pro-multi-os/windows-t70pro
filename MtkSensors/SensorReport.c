/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "SensorReport.h"

/*
 * Defaults follow Microsoft "Filtering sensor data" (report interval) and the
 * per-type threshold pages: 0.1 g, 0.1 deg/s, 5 uT, 25 % plus 1 lux for
 * light, 1 step, 10 degrees for orientations, 0.02 g for gravity and linear
 * acceleration. Minimum intervals stay above the stock HAL limits
 * (2.5 ms motion, 20 ms magnetometer, light at most 1 s) and below the
 * Microsoft light requirement of 250 ms.
 */
static const MTK_WIN_SENSOR_LIMITS Limits[MtkWinSensorCount] = {
    [MtkWinAccelerometer] = { 5U, 100U, 200U, { 0.1f, 0.1f, 0.1f } },
    [MtkWinGyrometer] = { 5U, 100U, 200U, { 0.1f, 0.1f, 0.1f } },
    [MtkWinMagnetometer] = { 20U, 100U, 200U, { 5.0f, 5.0f, 5.0f } },
    [MtkWinAmbientLight] = { 200U, 1000U, 1000U, { 0.25f, 1.0f, 0.0f } },
    [MtkWinProximity] = { 100U, 100U, 200U, { 0.0f, 0.0f, 0.0f } },
    [MtkWinPedometer] = { 100U, 1000U, 1000U, { 1.0f, 0.0f, 0.0f } },
    [MtkWinOrientation] = { 10U, 50U, 200U, { 10.0f, 0.0f, 0.0f } },
    [MtkWinRelativeOrientation] = { 10U, 100U, 200U, { 10.0f, 0.0f, 0.0f } },
    [MtkWinGeomagneticOrientation] = { 20U, 100U, 200U, { 10.0f, 0.0f, 0.0f } },
    [MtkWinGravityVector] = { 10U, 100U, 200U, { 0.02f, 0.02f, 0.02f } },
    [MtkWinLinearAccelerometer] = { 10U, 100U, 200U, { 0.02f, 0.02f, 0.02f } },
    [MtkWinSimpleOrientation] = { 120U, 120U, 120U, { 0.0f, 0.0f, 0.0f } },
    [MtkWinEuler] = { 5U, 50U, 200U, { 0 } },
    [MtkWinRawMag] = { 20U, 50U, 200U, { 0 } },
    [MtkWinRawGyro] = { 3U, 50U, 80U, { 0 } },
    [MtkWinSignificantMotion] = { 1U, 50U, 100U, { 0 } },
    [MtkWinStepDetector] = { 1U, 50U, 100U, { 0 } },
    [MtkWinTilt] = { 1U, 50U, 100U, { 0 } },
    [MtkWinWakeGesture] = { 1U, 50U, 100U, { 0 } },
    [MtkWinRawAccel] = { 3U, 50U, 80U, { 0 } },
    [MtkWinGlance] = { 1U, 50U, 100U, { 0 } },
    [MtkWinPickup] = { 1U, 50U, 100U, { 0 } },
    [MtkWinStationary] = { 1U, 50U, 100U, { 0 } },
    [MtkWinMotion] = { 1U, 50U, 100U, { 0 } },
    [MtkWinRgbw] = { 1U, 100U, 1000U, { 0 } },
    [MtkWinGyroTemperature] = { 5U, 100U, 200U, { 0 } },
    [MtkWinSar] = { 1U, 50U, 100U, { 0 } },
    [MtkWinBarometer] = { 100U, 200U, 1000U, { 0 } },
    [MtkWinHinge] = { 1U, 50U, 1000U, { 10.0f, 0, 0 } },
};

unsigned MtkWinThresholdCount(MTK_WIN_SENSOR Sensor)
{
    switch (Sensor) {
    case MtkWinAccelerometer: case MtkWinGyrometer: case MtkWinMagnetometer:
    case MtkWinGravityVector: case MtkWinLinearAccelerometer: return 3;
    case MtkWinAmbientLight: return 2;
    case MtkWinPedometer: case MtkWinOrientation: case MtkWinRelativeOrientation:
    case MtkWinBarometer: case MtkWinHinge:
    case MtkWinGeomagneticOrientation: return 1;
    default: return 0; /* discrete sensors report changes without thresholds */
    }
}

static int Finite(float Value)
{
    return Value == Value && Value <= 3.0e38f && Value >= -3.0e38f;
}

static float Absolute(float Value)
{
    return Value < 0.0f ? -Value : Value;
}

/* Clang emits an ARM64 FSQRT with -fno-math-errno. Keep the original
 * handling of a tiny negative radicand from a rounded rotation vector. */
static float Root(float Value)
{
    return Value > 0.0f ? __builtin_sqrtf(Value) : 0.0f;
}

/* acos(x) in degrees for x in [0, 1], as 2 asin(sqrt((1 - x) / 2)) with a
 * truncated series: exact to well under 0.01 degree up to 60 degrees (all
 * threshold use) and monotonic over the whole range. */
static float ArcCosDegrees(float X)
{
    if (X >= 1.0f) return 0.0f;
    if (X <= 0.0f) return 90.0f;
    const float S = Root((1.0f - X) * 0.5f); /* sin(theta / 2) */
    float Term = S, Sum = S;
    const float S2 = S * S;
    /* asin(s) = s + s^3/6 + 3 s^5/40 + 5 s^7/112 + 35 s^9/1152 + ... */
    static const float Coefficient[] = { 1.0f / 6.0f, 3.0f / 40.0f, 5.0f / 112.0f,
                                         35.0f / 1152.0f, 63.0f / 2816.0f, 231.0f / 13312.0f,
                                         143.0f / 10240.0f };
    for (unsigned Index = 0; Index < sizeof(Coefficient) / sizeof(Coefficient[0]); ++Index) {
        Term *= S2;
        Sum += Coefficient[Index] * Term;
    }
    return 2.0f * Sum * MTK_DEGREES_PER_RADIAN;
}

float MtkQuaternionAngle(const float A[4], const float B[4])
{
    if (!A || !B) return 0.0f;
    float Dot = A[0] * B[0] + A[1] * B[1] + A[2] * B[2] + A[3] * B[3];
    if (Dot < 0.0f) Dot = -Dot;
    return 2.0f * ArcCosDegrees(Dot);
}

const MTK_WIN_SENSOR_LIMITS *MtkWinSensorLimits(MTK_WIN_SENSOR Sensor)
{
    static const MTK_WIN_SENSOR_LIMITS Custom = { 1U, 100U, 1000U, { 0 } };
    if (Sensor == MtkWinHubCustom) return &Custom;
    return (unsigned)Sensor < MtkWinSensorCount ? &Limits[Sensor] : 0;
}

int MtkWinConvertVector(MTK_WIN_SENSOR Sensor, const float AndroidSi[3], float Out[3])
{
    float Scale;
    if (!AndroidSi || !Out) return 0;
    for (unsigned Index = 0; Index < 3; ++Index)
        if (!Finite(AndroidSi[Index])) return 0;
    switch (Sensor) {
    case MtkWinAccelerometer:
    case MtkWinGravityVector:
    case MtkWinLinearAccelerometer: Scale = -1.0f / MTK_STANDARD_GRAVITY; break;
    case MtkWinGyrometer: Scale = MTK_DEGREES_PER_RADIAN; break;
    case MtkWinMagnetometer: Scale = 1.0f; break;
    default: return 0;
    }
    /* Xw = -Ya, Yw = Xa, Zw = Za; computed before writing so Out may alias. */
    const float X = -AndroidSi[1] * Scale;
    const float Y = AndroidSi[0] * Scale;
    const float Z = AndroidSi[2] * Scale;
    Out[0] = X;
    Out[1] = Y;
    Out[2] = Z;
    return 1;
}

int MtkWinConvertQuaternion(const float AndroidXyzw[4], int HaveW, float Out[4])
{
    if (!AndroidXyzw || !Out) return 0;
    const unsigned Count = HaveW ? 4U : 3U;
    for (unsigned Index = 0; Index < Count; ++Index)
        if (!Finite(AndroidXyzw[Index]) || Absolute(AndroidXyzw[Index]) > 1.01f) return 0;
    const float Ax = AndroidXyzw[0], Ay = AndroidXyzw[1], Az = AndroidXyzw[2];
    const float Xyz = Ax * Ax + Ay * Ay + Az * Az;
    if (Xyz > 1.02f) return 0;
    const float Aw = HaveW ? AndroidXyzw[3] : Root(1.0f - Xyz);
    const float C = 0.70710678118654752f;
    /* Hamilton product qa * (C, 0, 0, -C) in W, X, Y, Z order. */
    float W = C * (Aw + Az), X = C * (Ax - Ay), Y = C * (Ax + Ay), Z = C * (Az - Aw);
    const float Norm = Root(W * W + X * X + Y * Y + Z * Z);
    if (Norm < 0.5f) return 0;
    if (W < 0.0f) { W = -W; X = -X; Y = -Y; Z = -Z; }
    Out[0] = X / Norm;
    Out[1] = Y / Norm;
    Out[2] = Z / Norm;
    Out[3] = W / Norm;
    return 1;
}

uint32_t MtkWinMagnetometerAccuracy(int AndroidStatus)
{
    /* Android: 0 unreliable, 1 low, 2 medium, 3 high. Microsoft asks drivers
     * never to report Unknown; low accuracy still needs calibration. */
    if (AndroidStatus >= 3) return MTK_WIN_MAG_HIGH;
    if (AndroidStatus == 2) return MTK_WIN_MAG_APPROXIMATE;
    return MTK_WIN_MAG_UNRELIABLE;
}

void MtkReportInit(MTK_REPORT_STATE *State, MTK_WIN_SENSOR Sensor)
{
    const MTK_WIN_SENSOR_LIMITS *Limit = MtkWinSensorLimits(Sensor);
    if (!State || !Limit) return;
    MTK_REPORT_STATE Next = {0};
    for (unsigned Index = 0; Index < 3; ++Index) Next.Threshold[Index] = Limit->DefaultThreshold[Index];
    Next.IntervalMs = Limit->DefaultIntervalMs;
    *State = Next;
}

void MtkReportRestart(MTK_REPORT_STATE *State)
{
    if (!State) return;
    for (unsigned Index = 0; Index < MTK_REPORT_VALUES; ++Index) State->Last[Index] = 0.0f;
    State->LastTimeNs = 0;
    State->LastCount = 0;
    State->HaveLast = 0;
}

uint32_t MtkReportClampInterval(MTK_WIN_SENSOR Sensor, uint32_t RequestedMs)
{
    const MTK_WIN_SENSOR_LIMITS *Limit = MtkWinSensorLimits(Sensor);
    if (!Limit) return 0;
    return RequestedMs < Limit->MinimumIntervalMs ? Limit->MinimumIntervalMs : RequestedMs;
}

uint64_t MtkReportHubPeriodNs(MTK_WIN_SENSOR Sensor, uint32_t IntervalMs)
{
    const MTK_WIN_SENSOR_LIMITS *Limit = MtkWinSensorLimits(Sensor);
    if (!Limit) return 0;
    uint32_t Ms = MtkReportClampInterval(Sensor, IntervalMs);
    /* Longer intervals are decimated by MtkReportDue; the hub keeps a rate
     * that still tracks changes for the change-sensitivity test. */
    if (Ms > Limit->MaximumHubIntervalMs) Ms = Limit->MaximumHubIntervalMs;
    return (uint64_t)Ms * 1000000ULL;
}

uint64_t MtkReportBatchLatencyNs(MTK_WIN_SENSOR Sensor, uint32_t IntervalMs,
                                 uint32_t LatencyMs, uint32_t FifoSamples)
{
    if (FifoSamples < 2U || LatencyMs < MtkReportClampInterval(Sensor, IntervalMs)) return 0;
    uint64_t Request = (uint64_t)LatencyMs * 1000000ULL;
    /* Keep room for the sample that ends the batching interval. Use the
     * actual hub period, which can be shorter than the report interval. */
    uint64_t Limit = MtkReportHubPeriodNs(Sensor, IntervalMs) * (FifoSamples - 1U);
    return Request < Limit ? Request : Limit;
}

int MtkReportSetThresholds(MTK_REPORT_STATE *State, MTK_WIN_SENSOR Sensor,
                           const float Threshold[3])
{
    if (!State || !Threshold || !MtkWinSensorLimits(Sensor)) return 0;
    const unsigned Count = MtkWinThresholdCount(Sensor);
    for (unsigned Index = 0; Index < Count; ++Index)
        if (!Finite(Threshold[Index]) || Threshold[Index] < 0.0f) return 0;
    for (unsigned Index = 0; Index < Count; ++Index) State->Threshold[Index] = Threshold[Index];
    return 1;
}

int MtkReportIntervalDue(const MTK_REPORT_STATE *State, uint64_t TimeNs)
{
    if (!State) return 0;
    if (!State->HaveLast) return 1;
    const uint64_t Interval = (uint64_t)State->IntervalMs * 1000000ULL;
    if (TimeNs <= State->LastTimeNs) return 0;
    return TimeNs - State->LastTimeNs >= Interval - Interval / 8U;
}

int MtkReportDue(const MTK_REPORT_STATE *State, MTK_WIN_SENSOR Sensor,
                 const float Values[MTK_REPORT_VALUES], uint64_t TimeNs)
{
    if (Sensor != MtkWinProximity && Sensor != MtkWinSimpleOrientation &&
        !MtkReportIntervalDue(State, TimeNs)) return 0;
    return MtkReportChanged(State, Sensor, Values);
}

int MtkReportChanged(const MTK_REPORT_STATE *State, MTK_WIN_SENSOR Sensor,
                     const float Values[MTK_REPORT_VALUES])
{
    if (!State || !Values || !MtkWinSensorLimits(Sensor)) return 0;
    if (!State->HaveLast) return 1;
    switch (Sensor) {
    case MtkWinProximity:
        return (Values[0] != 0.0f) != (State->LastCount != 0U);
    case MtkWinSimpleOrientation:
        return Values[0] != State->Last[0];
    case MtkWinPedometer: {
        if (!Finite(Values[0]) || Values[0] < 0.0f) return 0;
        const float Grown = Values[0] - (float)State->LastCount;
        if (Grown < 0.0f) return 1; /* counter reset */
        return State->Threshold[0] == 0.0f ? Grown > 0.0f : Grown >= State->Threshold[0];
    }
    case MtkWinOrientation:
    case MtkWinRelativeOrientation:
    case MtkWinGeomagneticOrientation:
        if (State->Threshold[0] == 0.0f) return 1;
        return MtkQuaternionAngle(Values, State->Last) >= State->Threshold[0];
    case MtkWinAmbientLight: {
        const float Change = Absolute(Values[0] - State->Last[0]);
        if (State->Threshold[0] == 0.0f && State->Threshold[1] == 0.0f) return 1;
        return Change >= State->Threshold[0] * Absolute(State->Last[0]) &&
               Change >= State->Threshold[1];
    }
    default: {
        int Streaming = 1;
        for (unsigned Index = 0; Index < 3; ++Index) {
            if (State->Threshold[Index] != 0.0f) Streaming = 0;
            else continue;
            if (Absolute(Values[Index] - State->Last[Index]) >= State->Threshold[Index]) return 1;
        }
        return Streaming;
    }
    }
}

void MtkReportCommit(MTK_REPORT_STATE *State, MTK_WIN_SENSOR Sensor,
                     const float Values[MTK_REPORT_VALUES], uint64_t TimeNs)
{
    if (!State || !Values || !MtkWinSensorLimits(Sensor)) return;
    for (unsigned Index = 0; Index < MTK_REPORT_VALUES; ++Index) State->Last[Index] = Values[Index];
    if (Sensor == MtkWinProximity) State->LastCount = Values[0] != 0.0f;
    else if (Sensor == MtkWinPedometer)
        State->LastCount = Values[0] <= 0.0f ? 0U :
            Values[0] >= 4294967295.0f ? 0xffffffffU : (uint32_t)Values[0];
    State->LastTimeNs = TimeNs;
    State->HaveLast = 1;
}
