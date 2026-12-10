#include "ocr/layout/PaddleDocPageRectify.h"

#include <cmath>
#include <iostream>
#include <limits>

static int g_fail = 0;
static void Expect(bool cond, const char* name) {
    if (!cond) { std::cerr << "FAIL " << name << "\n"; ++g_fail; }
    else { std::cout << "PASS " << name << "\n"; }
}

int main() {
    // 1. Low confidence -> inactive.
    {
        LayoutPageWarpParams w{ true, 12.0f, 0.5f, 4.0f, 0.1f, 0.1f };
        const auto plan = PlanPaddleDocPageCorrection(1000, 1400, w);
        Expect(!plan.IsActive(), "low confidence (<0.9) produces no correction");
    }

    // 2. Upright small noise (real Gate-0 values: roll=0.31, shear=0.65, conf=0.9999) -> inactive.
    {
        LayoutPageWarpParams w{ true, 0.31f, 0.9999f, 0.65f, 0.002f, -0.001f };
        const auto plan = PlanPaddleDocPageCorrection(1200, 1600, w);
        Expect(!plan.IsActive(), "upright noise below 2-deg gate produces no correction");
    }

    // 3. Pure quarter turns -> exact rot90K with no homography resampling.
    {
        LayoutPageWarpParams w90{ true, 90.2f, 0.99f, 0.1f, 0.0f, 0.0f };
        const auto p90 = PlanPaddleDocPageCorrection(1200, 1600, w90);
        Expect(p90.IsActive() && !p90.hasHomography && p90.rot90K == 3,
            "roll=+90 deg plans exact rot90K=3 (no homography)");

        LayoutPageWarpParams w180{ true, 180.0f, 0.99f, 0.0f, 0.0f, 0.0f };
        const auto p180 = PlanPaddleDocPageCorrection(1200, 1600, w180);
        Expect(p180.IsActive() && !p180.hasHomography && p180.rot90K == 2,
            "roll=+180 deg plans exact rot90K=2");

        LayoutPageWarpParams w270{ true, 270.0f, 0.99f, 0.0f, 0.0f, 0.0f };
        const auto p270 = PlanPaddleDocPageCorrection(1200, 1600, w270);
        Expect(p270.IsActive() && !p270.hasHomography && p270.rot90K == 1,
            "roll=+270 deg plans exact rot90K=1");
    }

    // 4. Significant tilt (roll=5.0 deg) -> full homography.
    {
        LayoutPageWarpParams w{ true, 5.0f, 0.99f, 0.0f, 0.0f, 0.0f };
        const auto plan = PlanPaddleDocPageCorrection(1000, 1400, w);
        Expect(plan.IsActive() && plan.hasHomography && plan.rot90K == 0,
            "5-deg tilt plans full 3x3 homography");
        bool allFinite = true;
        for (double v : plan.homography) allFinite &= std::isfinite(v);
        Expect(allFinite, "planned homography entries are all finite");
    }

    // 5. Extreme keystone clamped by _MIN_DENOM = 0.15 so canvas never folds.
    {
        LayoutPageWarpParams w{ true, 0.0f, 0.99f, 0.0f, 1.4f, 1.4f };
        std::array<double, 9> h{};
        Expect(BuildPaddleDocPageHomography(1000, 1000, w, h, 0.0, 0.0, 0.0),
            "extreme keystone builds clamped homography");
        // Verify projective denominator stays >= 0.15 at all 4 canvas corners!
        bool denomSafe = true;
        for (double x : { 0.0, 1000.0 }) {
            for (double y : { 0.0, 1000.0 }) {
                const double denom = h[6] * x + h[7] * y + h[8];
                if (denom < 0.149) denomSafe = false;
            }
        }
        Expect(denomSafe, "projective denominator stays >= 0.15 across entire canvas");
    }

    // 6. Non-finite inputs are safely rejected.
    {
        LayoutPageWarpParams w{ true, std::numeric_limits<float>::quiet_NaN(), 0.99f, 0.0f, 0.0f, 0.0f };
        const auto plan = PlanPaddleDocPageCorrection(1000, 1000, w);
        Expect(!plan.IsActive(), "NaN warp_params safely yields no correction");
    }

    if (g_fail) return 1;
    std::cout << "ALL PASSED\n";
    return 0;
}
