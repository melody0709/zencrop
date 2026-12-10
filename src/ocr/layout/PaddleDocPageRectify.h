#pragma once

#include "LayoutEngine.h"

#include <array>

// Exact C++23 port of PaddleX 3.8 pipelines/components/common/page_rectify.py.
// Converts PP-DocLayoutV4's 5-element warp_params (roll_deg, quadrant_conf,
// shear_deg, kx, ky) into either a 3x3 rectifying homography or an exact
// quarter-turn rotation count (rot90K in {0,1,2,3}, counter-clockwise).

struct PaddleDocPageCorrection {
    bool hasHomography = false;
    std::array<double, 9> homography = {
        1.0, 0.0, 0.0,
        0.0, 1.0, 0.0,
        0.0, 0.0, 1.0
    };
    int rot90K = 0; // 0 = none, 1 = 90 CCW, 2 = 180, 3 = 90 CW (matches np.rot90)

    bool IsActive() const {
        return hasHomography || ((rot90K % 4) != 0);
    }
};

void SplitPaddleDocRoll(double rollDeg, int& outQuadrant, double& outResidualDeg);

double ComputePaddleDocKeystoneDeg(
    int imageWidth,
    int imageHeight,
    double kx,
    double ky);

bool BuildPaddleDocPageHomography(
    int imageWidth,
    int imageHeight,
    const LayoutPageWarpParams& warp,
    std::array<double, 9>& outHomography,
    double minRoll = 0.3,
    double minShear = 0.3,
    double minTilt = 0.005,
    double maxTilt = 1.5);

PaddleDocPageCorrection PlanPaddleDocPageCorrection(
    int imageWidth,
    int imageHeight,
    const LayoutPageWarpParams& warp,
    double confThresh = 0.9,
    double minRoll = 2.0,
    double minShear = 2.0,
    double minKeystone = 2.0);
