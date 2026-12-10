#include "ocr/layout/PaddleDocLayoutPluginRegistry.h"

#include <cmath>
#include <cstdint>
#include <iostream>
#include <vector>

static int g_fail = 0;
static void Expect(bool cond, const char* name) {
    if (!cond) { std::cerr << "FAIL " << name << "\n"; ++g_fail; }
    else { std::cout << "PASS " << name << "\n"; }
}

int main() {
    const IPaddleDocLayoutPlugin& v4 = ResolvePaddleDocLayoutPlugin(LayoutModelFamily::PPDocLayoutV4);

    // Bind 6-output session (with warp_params)
    LayoutSessionIoMeta meta6;
    meta6.inputNames = { "im_shape", "image", "scale_factor" };
    meta6.outputs = {
        { "fetch_name_0", LayoutTensorElementType::Float, { -1, 10 } },
        { "fetch_name_1", LayoutTensorElementType::Int32, { -1 } },
        { "fetch_name_2", LayoutTensorElementType::Int64, { -1, 300 } },
        { "fetch_name_3", LayoutTensorElementType::Float, { -1, 300, 300 } },
        { "fetch_name_4", LayoutTensorElementType::Float, { -1, 300, 300 } },
        { "fetch_name_5", LayoutTensorElementType::Float, { -1, 5 } },
    };
    LayoutTensorBinding binding;
    std::string bindErr;
    Expect(v4.BindAndValidateSession(meta6, binding, bindErr), "V4 6-output bind succeeds");

    // Synthetic detections (6 rows, Q=6):
    // 0: doc_title (6), score 0.95, quad with slightly negative x/y corners (-12.5, -3.2) -> MUST survive!
    // 1: text (22), score 0.90, inside doc_title (0) -> dropped by large containment!
    // 2: text (22), score 0.88, lower paragraph
    // 3: text (22), score 0.50, duplicate of (2) -> dropped by quad NMS!
    // 4: reference (18), score 0.99 -> dropped by filter_boxes!
    // 5: image (14), score 0.85, covers 95% of page -> dropped by large image filter!
    const size_t Q = 6;
    std::vector<float> boxes = {
        // cls, score, x1, y1, x2, y2, x3, y3, x4, y4
        6.0f,  0.95f, -12.5f, -3.2f, 400.0f, -2.0f, 400.0f, 80.0f, -10.0f, 80.0f,
        22.0f, 0.90f,  10.0f, 10.0f, 200.0f, 10.0f, 200.0f, 60.0f,  10.0f, 60.0f,
        22.0f, 0.88f,  50.0f, 200.0f, 600.0f, 200.0f, 600.0f, 320.0f, 50.0f, 320.0f,
        22.0f, 0.50f,  52.0f, 202.0f, 598.0f, 202.0f, 598.0f, 318.0f, 52.0f, 318.0f,
        18.0f, 0.99f,  50.0f, 500.0f, 400.0f, 500.0f, 400.0f, 560.0f, 50.0f, 560.0f,
        14.0f, 0.85f,   0.0f,   0.0f, 990.0f,   0.0f, 990.0f, 990.0f,  0.0f, 990.0f,
    };
    std::vector<int32_t> bboxNum = { 6 };
    std::vector<int64_t> qi = { 0, 1, 2, 3, 4, 5 };
    std::vector<float> rel(Q * Q, 0.0f);
    std::vector<float> roor(Q * Q, -10.0f);
    // D2RO order: row 2 BEFORE row 0!
    roor[2 * Q + 0] = 5.0f;
    std::vector<float> warp = { 3.5f, 0.99f, 0.2f, 0.01f, -0.02f };

    std::vector<LayoutRuntimeTensor> outputs = {
        { "fetch_name_0", LayoutTensorElementType::Float, { 6, 10 }, boxes.data() },
        { "fetch_name_1", LayoutTensorElementType::Int32, { 1 }, bboxNum.data() },
        { "fetch_name_2", LayoutTensorElementType::Int64, { 1, 6 }, qi.data() },
        { "fetch_name_3", LayoutTensorElementType::Float, { 1, 6, 6 }, rel.data() },
        { "fetch_name_4", LayoutTensorElementType::Float, { 1, 6, 6 }, roor.data() },
        { "fetch_name_5", LayoutTensorElementType::Float, { 1, 5 }, warp.data() },
    };

    LayoutDecodeContext ctx;
    ctx.profile = BuildPaddleDocLayoutProfile(
        LayoutModelFamily::PPDocLayoutV4, LayoutThresholdProfile::Official);
    ctx.imageWidth = 1000;
    ctx.imageHeight = 1000;

    LayoutDecodeOutput out;
    Expect(v4.DecodeAndPostprocess(binding, outputs, ctx, out), "V4 decode succeeds");
    Expect(out.regions.size() == 2, "only doc_title (0) and paragraph (2) survive all V4 filters");
    if (out.regions.size() == 2) {
        Expect(out.regions[0].classId == 22 && out.regions[1].classId == 6,
            "D2RO order places row 2 before row 0");
        const auto& title = out.regions[1];
        Expect(title.bbox.left == 0 && title.bbox.top == 0 &&
            title.bbox.right == 400 && title.bbox.bottom == 80,
            "negative quad corners have derived AABB clamped to [0,W]x[0,H]");
        Expect(title.hasCustomPolygon && !title.polygonFromMask && title.polygon.size() == 4,
            "V4 region sets hasCustomPolygon=true and preserves 4-point quad");
        Expect(std::abs(title.polygon[0].x - (-12.5f)) < 1e-3f &&
            std::abs(title.polygon[0].y - (-3.2f)) < 1e-3f,
            "raw negative quad corner coordinates are preserved intact");
    }
    Expect(out.warpParams.valid && std::abs(out.warpParams.rollDeg - 3.5f) < 1e-3f,
        "full-page V4 decode exposes warp_params");

    // Tile mode MUST suppress warp_params.
    ctx.isTile = true;
    LayoutDecodeOutput tileOut;
    Expect(v4.DecodeAndPostprocess(binding, outputs, ctx, tileOut), "V4 tile decode succeeds");
    Expect(!tileOut.warpParams.valid, "tile mode suppresses warp_params");

    // 5-output model (no warp_params) also binds cleanly.
    LayoutSessionIoMeta meta5 = meta6;
    meta5.outputs.pop_back();
    LayoutTensorBinding binding5;
    Expect(v4.BindAndValidateSession(meta5, binding5, bindErr) && binding5.warpParamsIndex == -1,
        "V4 5-output bind succeeds with optional warp_params absent");

    if (g_fail) return 1;
    std::cout << "ALL PASSED\n";
    return 0;
}
