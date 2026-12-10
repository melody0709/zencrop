#include "PaddleDocPageRectify.h"

#include <algorithm>
#include <cmath>

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kMinDenom = 0.15;

std::array<double, 9> Identity3x3()
{
    return {
        1.0, 0.0, 0.0,
        0.0, 1.0, 0.0,
        0.0, 0.0, 1.0
    };
}

std::array<double, 9> Mul3x3(
    const std::array<double, 9>& a,
    const std::array<double, 9>& b)
{
    std::array<double, 9> out{};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            out[static_cast<size_t>(r * 3 + c)] =
                a[static_cast<size_t>(r * 3 + 0)] * b[static_cast<size_t>(0 * 3 + c)] +
                a[static_cast<size_t>(r * 3 + 1)] * b[static_cast<size_t>(1 * 3 + c)] +
                a[static_cast<size_t>(r * 3 + 2)] * b[static_cast<size_t>(2 * 3 + c)];
        }
    }
    return out;
}

bool IsCloseToIdentity(const std::array<double, 9>& m)
{
    const auto eye = Identity3x3();
    for (size_t i = 0; i < 9; ++i) {
        // Matches np.allclose defaults: rtol=1e-5, atol=1e-8.
        if (std::abs(m[i] - eye[i]) > 1e-8 + 1e-5 * std::abs(eye[i])) {
            return false;
        }
    }
    return true;
}

std::array<double, 9> MakeProjective(double kx, double ky, double w, double h)
{
    const double half = 0.5 * (std::abs(kx) + std::abs(ky));
    if (1.0 - half < kMinDenom && half > 1e-12) {
        const double s = (1.0 - kMinDenom) / half;
        kx *= s;
        ky *= s;
    }
    auto m = Identity3x3();
    m[6] = kx / w;
    m[7] = ky / h;
    return m;
}

int RoundHalfToEvenInt(double x)
{
    return static_cast<int>(PaddleDocRoundNearestEven(x));
}

int PositiveMod4(int v)
{
    int r = v % 4;
    return r < 0 ? r + 4 : r;
}

} // namespace

void SplitPaddleDocRoll(double rollDeg, int& outQuadrant, double& outResidualDeg)
{
    const int n = RoundHalfToEvenInt(rollDeg / 90.0);
    outQuadrant = PositiveMod4(n);
    outResidualDeg = rollDeg - 90.0 * static_cast<double>(n);
}

double ComputePaddleDocKeystoneDeg(
    int imageWidth,
    int imageHeight,
    double kx,
    double ky)
{
    if (imageWidth <= 0 || imageHeight <= 0) return 0.0;
    const double w = static_cast<double>(imageWidth);
    const double h = static_cast<double>(imageHeight);
    const double ax = std::atan(std::abs(kx) * h / (2.0 * w));
    const double ay = std::atan(std::abs(ky) * w / (2.0 * h));
    return (std::max)(ax, ay) * (180.0 / kPi);
}

bool BuildPaddleDocPageHomography(
    int imageWidth,
    int imageHeight,
    const LayoutPageWarpParams& warp,
    std::array<double, 9>& outHomography,
    double minRoll,
    double minShear,
    double minTilt,
    double maxTilt)
{
    outHomography = Identity3x3();
    if (!warp.valid || imageWidth <= 0 || imageHeight <= 0) return false;

    const double roll = static_cast<double>(warp.rollDeg);
    const double shear = static_cast<double>(warp.shearDeg);
    const double kx = static_cast<double>(warp.kx);
    const double ky = static_cast<double>(warp.ky);
    if (!std::isfinite(roll) || !std::isfinite(shear) ||
        !std::isfinite(kx) || !std::isfinite(ky)) {
        return false;
    }

    const double w = static_cast<double>(imageWidth);
    const double h = static_cast<double>(imageHeight);
    const double side = (std::max)(w, h);

    // Right to left: projectivity, then roll, then shear (RQ order).
    auto m = Identity3x3();
    const double maxAbsK = (std::max)(std::abs(kx), std::abs(ky));
    if (maxAbsK >= minTilt && maxAbsK <= maxTilt) {
        m = MakeProjective(kx, ky, side, side);
    }
    if (std::abs(roll) >= minRoll) {
        const double a = roll * (kPi / 180.0);
        const double c = std::cos(a);
        const double s = std::sin(a);
        const std::array<double, 9> rot = {
            c, -s, 0.0,
            s,  c, 0.0,
            0.0, 0.0, 1.0
        };
        m = Mul3x3(rot, m);
    }
    if (std::abs(shear) >= minShear) {
        const double t = std::tan(shear * (kPi / 180.0));
        const std::array<double, 9> sh = {
            1.0, t, 0.0,
            0.0, 1.0, 0.0,
            0.0, 0.0, 1.0
        };
        m = Mul3x3(sh, m);
    }

    if (IsCloseToIdentity(m)) return false;

    const bool oddQuadrant = (PositiveMod4(RoundHalfToEvenInt(roll / 90.0)) % 2) == 1;
    const double outW = oddQuadrant ? h : w;
    const double outH = oddQuadrant ? w : h;

    const std::array<double, 9> sqIn = {
        side / w, 0.0, 0.0,
        0.0, side / h, 0.0,
        0.0, 0.0, 1.0
    };
    const std::array<double, 9> sqOutInv = {
        outW / side, 0.0, 0.0,
        0.0, outH / side, 0.0,
        0.0, 0.0, 1.0
    };
    const std::array<double, 9> ctr = {
        1.0, 0.0, -side / 2.0,
        0.0, 1.0, -side / 2.0,
        0.0, 0.0, 1.0
    };
    const std::array<double, 9> ctrInv = {
        1.0, 0.0, side / 2.0,
        0.0, 1.0, side / 2.0,
        0.0, 0.0, 1.0
    };

    outHomography = Mul3x3(sqOutInv, Mul3x3(ctrInv, Mul3x3(m, Mul3x3(ctr, sqIn))));
    return true;
}

PaddleDocPageCorrection PlanPaddleDocPageCorrection(
    int imageWidth,
    int imageHeight,
    const LayoutPageWarpParams& warp,
    double confThresh,
    double minRoll,
    double minShear,
    double minKeystone)
{
    PaddleDocPageCorrection plan;
    if (!warp.valid || imageWidth <= 0 || imageHeight <= 0) return plan;

    const double roll = static_cast<double>(warp.rollDeg);
    const double conf = static_cast<double>(warp.quadrantConf);
    const double shear = static_cast<double>(warp.shearDeg);
    const double kx = static_cast<double>(warp.kx);
    const double ky = static_cast<double>(warp.ky);
    if (!std::isfinite(roll) || !std::isfinite(conf) ||
        !std::isfinite(shear) || !std::isfinite(kx) || !std::isfinite(ky)) {
        return plan;
    }
    if (conf < confThresh) return plan;

    int q = 0;
    double residual = 0.0;
    SplitPaddleDocRoll(roll, q, residual);

    const bool significant =
        std::abs(residual) >= minRoll ||
        std::abs(shear) >= minShear ||
        ComputePaddleDocKeystoneDeg(imageWidth, imageHeight, kx, ky) >= minKeystone;

    if (significant) {
        std::array<double, 9> h{};
        if (BuildPaddleDocPageHomography(
                imageWidth, imageHeight, warp, h, 0.0, 0.0, 0.0)) {
            plan.hasHomography = true;
            plan.homography = h;
            return plan;
        }
    }

    if (q != 0) {
        plan.rot90K = PositiveMod4(-q);
    }
    return plan;
}
