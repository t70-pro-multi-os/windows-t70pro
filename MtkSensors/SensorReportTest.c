/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "SensorReport.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static unsigned Checks;
#define CHECK(X) do { ++Checks; if (!(X)) { printf("%s:%d: %s\n", __FILE__, __LINE__, #X); exit(1); } } while (0)
#define NEAR(A, B) (fabsf((A) - (B)) < 1e-4f)
#define MS(X) ((uint64_t)(X) * 1000000ULL)

static void Frames(void)
{
    float Out[3];
    /* Natural landscape, screen up: Android reads +g on Z, Windows -1 g. */
    const float FaceUp[3] = { 0.0f, 0.0f, MTK_STANDARD_GRAVITY };
    CHECK(MtkWinConvertVector(MtkWinAccelerometer, FaceUp, Out));
    CHECK(NEAR(Out[0], 0.0f) && NEAR(Out[1], 0.0f) && NEAR(Out[2], -1.0f));
    /* Natural right edge up (portrait panel upright, its top along that
     * edge): Android +X reads +g, Windows "top of screen up" reads Y = -1. */
    const float RightUp[3] = { MTK_STANDARD_GRAVITY, 0.0f, 0.0f };
    CHECK(MtkWinConvertVector(MtkWinAccelerometer, RightUp, Out));
    CHECK(NEAR(Out[0], 0.0f) && NEAR(Out[1], -1.0f) && NEAR(Out[2], 0.0f));
    /* Natural top edge up: Android +Y reads +g. That edge is the panel's
     * left side, so Windows "right side up" is false: X = +1. */
    const float TopUp[3] = { 0.0f, MTK_STANDARD_GRAVITY, 0.0f };
    CHECK(MtkWinConvertVector(MtkWinAccelerometer, TopUp, Out));
    CHECK(NEAR(Out[0], 1.0f) && NEAR(Out[1], 0.0f) && NEAR(Out[2], 0.0f));
    /* Gyro: same rotation, radians to degrees, no sign change. */
    const float Spin[3] = { 1.0f, 2.0f, 3.0f };
    CHECK(MtkWinConvertVector(MtkWinGyrometer, Spin, Out));
    CHECK(NEAR(Out[0], -2.0f * MTK_DEGREES_PER_RADIAN) &&
          NEAR(Out[1], 1.0f * MTK_DEGREES_PER_RADIAN) &&
          NEAR(Out[2], 3.0f * MTK_DEGREES_PER_RADIAN));
    const float Field[3] = { 10.0f, -20.0f, 30.0f };
    CHECK(MtkWinConvertVector(MtkWinMagnetometer, Field, Out));
    CHECK(NEAR(Out[0], 20.0f) && NEAR(Out[1], 10.0f) && NEAR(Out[2], 30.0f));
    /* The mapping is a proper rotation: right-handed, lengths preserved. */
    float Ex[3], Ey[3];
    const float X[3] = { 1, 0, 0 }, Y[3] = { 0, 1, 0 };
    CHECK(MtkWinConvertVector(MtkWinMagnetometer, X, Ex));
    CHECK(MtkWinConvertVector(MtkWinMagnetometer, Y, Ey));
    CHECK(NEAR(Ex[0] * Ey[1] - Ex[1] * Ey[0], 1.0f));
    /* In place, and rejected input. */
    float Same[3] = { 1.0f, 2.0f, 3.0f };
    CHECK(MtkWinConvertVector(MtkWinMagnetometer, Same, Same));
    CHECK(NEAR(Same[0], -2.0f) && NEAR(Same[1], 1.0f) && NEAR(Same[2], 3.0f));
    const float Bad[3] = { NAN, 0.0f, 0.0f };
    CHECK(!MtkWinConvertVector(MtkWinMagnetometer, Bad, Out));
    CHECK(!MtkWinConvertVector(MtkWinAmbientLight, Field, Out));
    CHECK(!MtkWinConvertVector(MtkWinSensorCount, Field, Out));
    CHECK(!MtkWinConvertVector(MtkWinGyrometer, NULL, Out));
    CHECK(MtkWinMagnetometerAccuracy(0) == MTK_WIN_MAG_UNRELIABLE);
    CHECK(MtkWinMagnetometerAccuracy(1) == MTK_WIN_MAG_UNRELIABLE);
    CHECK(MtkWinMagnetometerAccuracy(2) == MTK_WIN_MAG_APPROXIMATE);
    CHECK(MtkWinMagnetometerAccuracy(3) == MTK_WIN_MAG_HIGH);
    CHECK(MtkWinMagnetometerAccuracy(-1) == MTK_WIN_MAG_UNRELIABLE);
}

static void Vectors(void)
{
    MTK_REPORT_STATE S;
    MtkReportInit(&S, MtkWinAccelerometer);
    CHECK(S.IntervalMs == 100U && NEAR(S.Threshold[0], 0.1f) && !S.HaveLast);
    const float A[4] = { 0.0f, 0.0f, -1.0f, 0.0f };
    /* The first sample is always reported. */
    CHECK(MtkReportDue(&S, MtkWinAccelerometer, A, MS(1)));
    MtkReportCommit(&S, MtkWinAccelerometer, A, MS(1));
    const float Small[4] = { 0.05f, 0.0f, -1.0f, 0.0f }, Big[4] = { 0.0f, 0.12f, -1.0f, 0.0f };
    CHECK(!MtkReportDue(&S, MtkWinAccelerometer, Small, MS(101)));
    /* Interval not yet elapsed (beyond jitter allowance) blocks a change. */
    CHECK(!MtkReportDue(&S, MtkWinAccelerometer, Big, MS(80)));
    CHECK(MtkReportDue(&S, MtkWinAccelerometer, Big, MS(89)));
    CHECK(!MtkReportDue(&S, MtkWinAccelerometer, Big, MS(1)));
    CHECK(MtkReportDue(&S, MtkWinAccelerometer, Big, MS(101)));
    /* All-zero thresholds stream once per interval. */
    const float Zero[3] = { 0, 0, 0 };
    CHECK(MtkReportSetThresholds(&S, MtkWinAccelerometer, Zero));
    CHECK(MtkReportDue(&S, MtkWinAccelerometer, A, MS(101)));
    CHECK(!MtkReportDue(&S, MtkWinAccelerometer, A, MS(50)));
    /* One zero axis threshold with others set: only real changes count. */
    const float Mixed[3] = { 0.0f, 0.5f, 0.5f };
    CHECK(MtkReportSetThresholds(&S, MtkWinAccelerometer, Mixed));
    CHECK(!MtkReportDue(&S, MtkWinAccelerometer, A, MS(200)));
    CHECK(MtkReportDue(&S, MtkWinAccelerometer, (const float[4]){ 0.0f, 0.5f, -1.0f, 0.0f }, MS(200)));
    const float Negative[3] = { -1.0f, 0, 0 }, Nan[3] = { NAN, 0, 0 };
    CHECK(!MtkReportSetThresholds(&S, MtkWinAccelerometer, Negative));
    CHECK(!MtkReportSetThresholds(&S, MtkWinAccelerometer, Nan));
    CHECK(NEAR(S.Threshold[1], 0.5f));
    /* Restart keeps configuration and forces the next report. */
    S.IntervalMs = 250U;
    MtkReportRestart(&S);
    CHECK(S.IntervalMs == 250U && NEAR(S.Threshold[1], 0.5f) && !S.HaveLast);
    CHECK(MtkReportDue(&S, MtkWinAccelerometer, A, MS(1)));
}

static void Light(void)
{
    MTK_REPORT_STATE S;
    MtkReportInit(&S, MtkWinAmbientLight);
    CHECK(S.IntervalMs == 1000U && NEAR(S.Threshold[0], 0.25f) && NEAR(S.Threshold[1], 1.0f));
    S.IntervalMs = 200U;
    float V[4] = { 100.0f, 0, 0, 0 };
    CHECK(MtkReportDue(&S, MtkWinAmbientLight, V, MS(5)));
    MtkReportCommit(&S, MtkWinAmbientLight, V, MS(5));
    V[0] = 120.0f; /* 20 %: relative test fails */
    CHECK(!MtkReportDue(&S, MtkWinAmbientLight, V, MS(300)));
    V[0] = 126.0f; /* 26 % and 26 lux */
    CHECK(MtkReportDue(&S, MtkWinAmbientLight, V, MS(300)));
    CHECK(!MtkReportDue(&S, MtkWinAmbientLight, V, MS(100)));
    /* Dark: 0.5 -> 0.9 lux is 80 % but under the 1 lux absolute floor. */
    V[0] = 0.5f;
    MtkReportCommit(&S, MtkWinAmbientLight, V, MS(400));
    V[0] = 0.9f;
    CHECK(!MtkReportDue(&S, MtkWinAmbientLight, V, MS(700)));
    V[0] = 1.6f;
    CHECK(MtkReportDue(&S, MtkWinAmbientLight, V, MS(700)));
    const float Stream[3] = { 0, 0, 0 };
    CHECK(MtkReportSetThresholds(&S, MtkWinAmbientLight, Stream));
    V[0] = 0.5f;
    CHECK(MtkReportDue(&S, MtkWinAmbientLight, V, MS(700)));
}

static void Proximity(void)
{
    MTK_REPORT_STATE S;
    MtkReportInit(&S, MtkWinProximity);
    float Far[4] = { 0, 0, 0, 0 }, Near[4] = { 1, 0, 0, 0 };
    CHECK(MtkReportDue(&S, MtkWinProximity, Far, MS(1)));
    MtkReportCommit(&S, MtkWinProximity, Far, MS(1));
    CHECK(!MtkReportDue(&S, MtkWinProximity, Far, MS(500)));
    /* A change is reported immediately, interval or not. */
    CHECK(MtkReportDue(&S, MtkWinProximity, Near, MS(2)));
    MtkReportCommit(&S, MtkWinProximity, Near, MS(2));
    CHECK(S.LastCount == 1U && !MtkReportDue(&S, MtkWinProximity, Near, MS(3)));
}

static void Pedometer(void)
{
    MTK_REPORT_STATE S;
    MtkReportInit(&S, MtkWinPedometer);
    float Steps[4] = { 10, 0, 0, 0 };
    CHECK(MtkReportDue(&S, MtkWinPedometer, Steps, MS(1)));
    MtkReportCommit(&S, MtkWinPedometer, Steps, MS(1));
    CHECK(S.LastCount == 10U);
    CHECK(!MtkReportDue(&S, MtkWinPedometer, Steps, MS(2000)));
    Steps[0] = 11;
    CHECK(!MtkReportDue(&S, MtkWinPedometer, Steps, MS(500)));
    CHECK(MtkReportDue(&S, MtkWinPedometer, Steps, MS(1001)));
    const float Ten[3] = { 10, 0, 0 };
    CHECK(MtkReportSetThresholds(&S, MtkWinPedometer, Ten));
    CHECK(!MtkReportDue(&S, MtkWinPedometer, Steps, MS(1001)));
    Steps[0] = 20;
    CHECK(MtkReportDue(&S, MtkWinPedometer, Steps, MS(1001)));
    Steps[0] = 3; /* hub counter restarted */
    CHECK(MtkReportDue(&S, MtkWinPedometer, Steps, MS(1001)));
    Steps[0] = -1;
    CHECK(!MtkReportDue(&S, MtkWinPedometer, Steps, MS(1001)));
}

/* Rotate v by unit quaternion q (X, Y, Z, W): q v q*. */
static void Rotate(const float Q[4], const float V[3], float Out[3])
{
    const float X = Q[0], Y = Q[1], Z = Q[2], W = Q[3];
    const float Tx = 2 * (Y * V[2] - Z * V[1]), Ty = 2 * (Z * V[0] - X * V[2]), Tz = 2 * (X * V[1] - Y * V[0]);
    Out[0] = V[0] + W * Tx + (Y * Tz - Z * Ty);
    Out[1] = V[1] + W * Ty + (Z * Tx - X * Tz);
    Out[2] = V[2] + W * Tz + (X * Ty - Y * Tx);
}

static void Quaternions(void)
{
    float Q[4], V[3];
    /* Natural frame aligned with east-north-up: Windows +Y (the natural right
     * edge) points east, Windows +X (natural down) points south. */
    const float Identity[4] = { 0, 0, 0, 1 };
    CHECK(MtkWinConvertQuaternion(Identity, 1, Q));
    CHECK(NEAR(Q[0], 0) && NEAR(Q[1], 0) && NEAR(Q[2], -0.70710678f) && NEAR(Q[3], 0.70710678f));
    Rotate(Q, (const float[3]){ 0, 1, 0 }, V);
    CHECK(NEAR(V[0], 1) && NEAR(V[1], 0) && NEAR(V[2], 0));
    Rotate(Q, (const float[3]){ 1, 0, 0 }, V);
    CHECK(NEAR(V[0], 0) && NEAR(V[1], -1) && NEAR(V[2], 0));
    /* W derived when absent, as the HAL does. */
    CHECK(MtkWinConvertQuaternion(Identity, 0, Q));
    CHECK(NEAR(Q[3], 0.70710678f));
    /* Natural device yawed 90 degrees left (Android q = rotation +90 about
     * Z): natural right edge points north, so Windows +Y points north. */
    const float Yaw[4] = { 0, 0, 0.70710678f, 0.70710678f };
    CHECK(MtkWinConvertQuaternion(Yaw, 1, Q));
    Rotate(Q, (const float[3]){ 0, 1, 0 }, V);
    CHECK(NEAR(V[0], 0) && NEAR(V[1], 1) && NEAR(V[2], 0));
    CHECK(Q[3] >= 0.0f && NEAR(Q[0] * Q[0] + Q[1] * Q[1] + Q[2] * Q[2] + Q[3] * Q[3], 1.0f));
    /* The W >= 0 convention flips the sign of -q. */
    const float Negative[4] = { 0, 0, -0.70710678f, -0.70710678f };
    CHECK(MtkWinConvertQuaternion(Negative, 1, Q) && Q[3] >= 0.0f);
    const float Bad[4] = { 2.0f, 0, 0, 0 }, Long[4] = { 0.8f, 0.8f, 0, 0 };
    CHECK(!MtkWinConvertQuaternion(Bad, 1, Q));
    CHECK(!MtkWinConvertQuaternion(Long, 0, Q));
    CHECK(!MtkWinConvertQuaternion(NULL, 0, Q));
    /* Angles. */
    const float A[4] = { 0, 0, 0, 1 };
    const float B[4] = { 0, 0, 0.0871557f, 0.9961947f }; /* 10 degrees about Z */
    CHECK(fabsf(MtkQuaternionAngle(A, B) - 10.0f) < 0.01f);
    const float C[4] = { 0, 0, -0.0871557f, -0.9961947f }; /* same rotation */
    CHECK(fabsf(MtkQuaternionAngle(B, C)) < 0.05f);
    const float D[4] = { 0, 0, 1, 0 };
    CHECK(fabsf(MtkQuaternionAngle(A, D) - 180.0f) < 0.05f);
    /* Orientation report: angle threshold. */
    MTK_REPORT_STATE S;
    MtkReportInit(&S, MtkWinOrientation);
    CHECK(S.IntervalMs == 50U && NEAR(S.Threshold[0], 10.0f));
    CHECK(MtkReportDue(&S, MtkWinOrientation, A, MS(1)));
    MtkReportCommit(&S, MtkWinOrientation, A, MS(1));
    const float Five[4] = { 0, 0, 0.0436194f, 0.9990482f };
    CHECK(!MtkReportDue(&S, MtkWinOrientation, Five, MS(100)));
    const float Twelve[4] = { 0, 0, 0.1045285f, 0.9945219f };
    CHECK(MtkReportDue(&S, MtkWinOrientation, Twelve, MS(100)));
    CHECK(!MtkReportDue(&S, MtkWinOrientation, Twelve, MS(10)));
    const float Zero[3] = { 0, 0, 0 };
    CHECK(MtkReportSetThresholds(&S, MtkWinOrientation, Zero));
    CHECK(MtkReportDue(&S, MtkWinOrientation, A, MS(100)));
    /* Gravity and linear acceleration use the accelerometer convention. */
    float G[3];
    CHECK(MtkWinConvertVector(MtkWinGravityVector, (const float[3]){ 0, 0, MTK_STANDARD_GRAVITY }, G));
    CHECK(NEAR(G[2], -1.0f));
    CHECK(MtkWinConvertVector(MtkWinLinearAccelerometer, (const float[3]){ MTK_STANDARD_GRAVITY, 0, 0 }, G));
    CHECK(NEAR(G[1], -1.0f));
    CHECK(MtkWinThresholdCount(MtkWinProximity) == 0U && MtkWinThresholdCount(MtkWinAmbientLight) == 2U);
}

static void Intervals(void)
{
    CHECK(MtkReportClampInterval(MtkWinAccelerometer, 1U) == 5U);
    CHECK(MtkReportClampInterval(MtkWinAccelerometer, 16U) == 16U);
    CHECK(MtkReportClampInterval(MtkWinAmbientLight, 10U) == 200U);
    CHECK(MtkReportClampInterval(MtkWinSensorCount, 10U) == 0U);
    CHECK(MtkReportHubPeriodNs(MtkWinAccelerometer, 16U) == MS(16));
    CHECK(MtkReportHubPeriodNs(MtkWinAccelerometer, 5000U) == MS(200));
    CHECK(MtkReportHubPeriodNs(MtkWinAmbientLight, 5000U) == MS(1000));
    CHECK(MtkWinSensorLimits(MtkWinSensorCount) == NULL);
}

static void BatchLatency(void)
{
    CHECK(MtkReportBatchLatencyNs(MtkWinAccelerometer, 16, 0, 861) == 0);
    CHECK(MtkReportBatchLatencyNs(MtkWinAccelerometer, 16, 15, 861) == 0);
    CHECK(MtkReportBatchLatencyNs(MtkWinAccelerometer, 16, 250, 0) == 0);
    CHECK(MtkReportBatchLatencyNs(MtkWinAccelerometer, 16, 250, 1) == 0);
    CHECK(MtkReportBatchLatencyNs(MtkWinSensorCount, 16, 250, 861) == 0);
    CHECK(MtkReportBatchLatencyNs(MtkWinAccelerometer, 16, 250, 861) == MS(250));
    CHECK(MtkReportBatchLatencyNs(MtkWinAccelerometer, 5, UINT32_MAX, 861) == MS(4300));
    CHECK(MtkReportBatchLatencyNs(MtkWinAccelerometer, 5000, UINT32_MAX, 861) == MS(172000));
}

static void ReportGating(void)
{
    const MTK_WIN_SENSOR types[] = {MtkWinOrientation, MtkWinRelativeOrientation, MtkWinGeomagneticOrientation,
        MtkWinAccelerometer, MtkWinMagnetometer, MtkWinGyrometer, MtkWinAmbientLight, MtkWinRawAccel};
    for (unsigned k = 0; k < sizeof(types) / sizeof(types[0]); ++k) {
        MTK_REPORT_STATE state;
        MtkReportInit(&state, types[k]);
        state.IntervalMs = 1000;
        CHECK(MtkReportIntervalDue(&state, 0));
        float v[4] = {0, 0, 0, 1};
        MtkReportCommit(&state, types[k], v, MS(10));
        CHECK(!MtkReportIntervalDue(&state, MS(10)));
        CHECK(!MtkReportIntervalDue(&state, MS(885)-1));
        CHECK(MtkReportIntervalDue(&state, MS(885)));
        MtkReportRestart(&state);
        CHECK(MtkReportIntervalDue(&state, 1));
    }
    float out[4];
    for (unsigned i = 0; i <= 1000; ++i) {
        const float q[4] = {0,0,(float)i / 1000,0};
        CHECK(MtkWinConvertQuaternion(q, 0, out));
        CHECK(NEAR(out[2]*out[2]+out[3]*out[3],1.0f));
    }
}

int main(void)
{
    ReportGating();
    Frames();
    Vectors();
    Light();
    Proximity();
    Pedometer();
    Quaternions();
    Intervals();
    BatchLatency();
    printf("SensorReport: %u checks passed\n", Checks);
    return 0;
}
