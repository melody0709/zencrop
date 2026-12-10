#include "PaddleDocLayoutPlugin.h"
#include "PaddleDocLayoutPostprocess.h"
#include "OcrUtils.h"
#include "core/NarrowStringUtils.h"

#include <algorithm>
#include <cstring>

namespace {

class PaddleDocLayoutV3Plugin final : public IPaddleDocLayoutPlugin {
public:
    LayoutModelFamily Family() const override {
        return LayoutModelFamily::PPDocLayoutV3;
    }

    const wchar_t* Name() const override {
        return L"PP-DocLayoutV3";
    }

    bool BindAndValidateSession(
        const LayoutSessionIoMeta& meta,
        LayoutTensorBinding& binding,
        std::string& error) const override
    {
        binding = {};
        if (!LayoutPluginHasStandardInputs(meta)) {
            error = "V3 requires inputs (im_shape, image, scale_factor)";
            return false;
        }
        for (size_t i = 0; i < meta.outputs.size(); ++i) {
            const std::string& name = meta.outputs[i].name;
            if (LayoutPluginIsOutputName(name, "fetch_name_0", "boxes")) {
                binding.boxesIndex = (int)i;
            } else if (LayoutPluginIsOutputName(name, "fetch_name_1", "bbox_num")) {
                binding.bboxNumIndex = (int)i;
            } else if (LayoutPluginIsOutputName(name, "fetch_name_2", "masks")) {
                binding.masksIndex = (int)i;
            }
        }
        if (binding.boxesIndex < 0 || binding.bboxNumIndex < 0 || binding.masksIndex < 0) {
            error = "V3 requires outputs (boxes/fetch_name_0, bbox_num/fetch_name_1, masks/fetch_name_2)";
            return false;
        }

        const auto& boxes = meta.outputs[(size_t)binding.boxesIndex];
        const auto& bboxNum = meta.outputs[(size_t)binding.bboxNumIndex];
        const auto& masks = meta.outputs[(size_t)binding.masksIndex];

        const bool valid =
            boxes.type == LayoutTensorElementType::Float &&
            boxes.shape.size() == 2 &&
            (boxes.shape[0] == 300 || boxes.shape[0] == -1) &&
            boxes.shape[1] == 7 &&
            bboxNum.type == LayoutTensorElementType::Int32 &&
            bboxNum.shape.size() == 1 &&
            (bboxNum.shape[0] == 1 || bboxNum.shape[0] == -1) &&
            masks.type == LayoutTensorElementType::Int32 &&
            masks.shape.size() == 3 &&
            (masks.shape[0] == 300 || masks.shape[0] == -1) &&
            masks.shape[1] == 200 &&
            masks.shape[2] == 200;
        if (!valid) {
            error = "V3 session output shape/type contract mismatch";
            return false;
        }
        return true;
    }

    bool DecodeAndPostprocess(
        const LayoutTensorBinding& binding,
        const std::vector<LayoutRuntimeTensor>& outputs,
        const LayoutDecodeContext& ctx,
        LayoutDecodeOutput& out) const override
    {
        out = {};
        if (binding.boxesIndex < 0 || (size_t)binding.boxesIndex >= outputs.size()) {
            out.stageCounts.error = "[LayoutEngine] boxes output index is invalid";
            return false;
        }
        const auto& boxes = outputs[(size_t)binding.boxesIndex];
        if (boxes.type != LayoutTensorElementType::Float ||
            boxes.shape.size() != 2 || boxes.shape[0] != 300 || boxes.shape[1] != 7 ||
            !boxes.data) {
            out.stageCounts.error = "[LayoutEngine] V3 boxes must have shape [300,7]";
            return false;
        }

        if (binding.bboxNumIndex < 0 || (size_t)binding.bboxNumIndex >= outputs.size()) {
            out.stageCounts.error = "[LayoutEngine] bbox_num output missing";
            return false;
        }
        const auto& bboxNum = outputs[(size_t)binding.bboxNumIndex];
        if (bboxNum.type != LayoutTensorElementType::Int32 ||
            bboxNum.shape.size() != 1 || bboxNum.shape[0] != 1 || !bboxNum.data) {
            out.stageCounts.error = "[LayoutEngine] bbox_num tensor runtime contract mismatch";
            return false;
        }

        if (binding.masksIndex < 0 || (size_t)binding.masksIndex >= outputs.size()) {
            out.stageCounts.error = "[LayoutEngine] V3 masks output missing";
            return false;
        }
        const auto& masks = outputs[(size_t)binding.masksIndex];
        if (masks.type != LayoutTensorElementType::Int32 ||
            masks.shape.size() != 3 || masks.shape[0] != 300 ||
            masks.shape[1] != 200 || masks.shape[2] != 200 || !masks.data) {
            out.stageCounts.error = "[LayoutEngine] V3 masks tensor runtime contract mismatch";
            return false;
        }

        const float* boxesData = static_cast<const float*>(boxes.data);
        const int32_t* countData = static_cast<const int32_t*>(bboxNum.data);
        const int32_t* masksData = static_cast<const int32_t*>(masks.data);
        const size_t boxCapacity = (size_t)boxes.shape[0];
        const size_t columns = (size_t)boxes.shape[1];
        const size_t maskCapacity = (size_t)masks.shape[0];

        if (!ValidatePaddleDocBboxCount(countData[0], boxCapacity, maskCapacity, true)) {
            out.stageCounts.error = "[LayoutEngine] bbox_num prefix is outside output capacity";
            return false;
        }
        const size_t validCount = (size_t)countData[0];

        if (ctx.logDetails) {
            const size_t dumpCount = (std::min)((size_t)10, validCount);
            for (size_t index = 0; index < dumpCount; ++index) {
                const float* row = boxesData + index * columns;
                OutputDebugStringA(NarrowFormatLayoutQueryRow(
                    index, (int)row[0], row[1], row[2], row[3], row[4], row[5],
                    (int)row[6]).c_str());
            }
        }

        std::vector<PaddleDocLayoutCandidate> candidates;
        candidates.reserve(validCount);
        for (size_t index = 0; index < validCount; ++index) {
            const float* row = boxesData + index * columns;
            candidates.push_back({
                (int)row[0], row[1], row[2], row[3], row[4], row[5],
                (int)row[6], index, {}, false
            });
        }

        PaddleDocMaskTensorView maskView{ masksData, maskCapacity, 200, 200 };
        PaddleDocPostprocessOptions options;
        options.profile = ctx.profile;
        options.imageWidth = ctx.imageWidth;
        options.imageHeight = ctx.imageHeight;
        options.modelInputWidth = ctx.modelInputWidth;
        options.modelInputHeight = ctx.modelInputHeight;
        options.offsetX = ctx.offsetX;
        options.offsetY = ctx.offsetY;
        options.readingOrderBase = ctx.readingOrderBase;

        PaddleDocPostprocessStats stats;
        auto processed = PostprocessPaddleDocLayoutCandidates(
            std::move(candidates), maskView, options, &stats);

        out.stageCounts.raw = stats.raw;
        out.stageCounts.scorePassed = stats.scorePassed;
        out.stageCounts.nmsKept = stats.nmsKept;
        out.stageCounts.imageAreaKept = stats.imageAreaKept;
        out.stageCounts.classModeKept = stats.classModeKept;
        out.stageCounts.polygonFallbacks = stats.polygonFallbacks;
        out.stageCounts.overlapKept = stats.overlapKept;
        out.stageCounts.finalCount = stats.finalCount;
        out.stageCounts.exactScoreTies = stats.exactScoreTies;
        out.stageCounts.polygonDegraded = stats.v3PolygonDegraded;
        out.stageCounts.error = stats.error;

        if (!stats.error.empty()) {
            OutputDebugStringA("[LayoutEngine] Official postprocess failed: ");
            OutputDebugStringA(stats.error.c_str());
            OutputDebugStringA("\n");
            return false;
        }

        out.regions.reserve(processed.size());
        for (auto& candidate : processed) {
            const auto* info = GetLayoutClassInfo(candidate.classId);
            if (!info) continue;
            LayoutRegion region;
            region.bbox = {
                (LONG)PaddleDocRoundNearestEven(candidate.left),
                (LONG)PaddleDocRoundNearestEven(candidate.top),
                (LONG)PaddleDocRoundNearestEven(candidate.right),
                (LONG)PaddleDocRoundNearestEven(candidate.bottom),
            };
            region.classId = candidate.classId;
            region.className = info->name;
            region.confidence = candidate.confidence;
            region.readingOrder = candidate.readingOrder;
            region.vlmPrompt = info->vlmPrompt;
            region.headingLevel = info->headingLevel;
            region.polygonFromMask = candidate.polygonFromMask;
            region.hasCustomPolygon = false;
            region.queryIndex = candidate.queryIndex;
            region.polygon.reserve(candidate.polygon.size());
            for (const auto& point : candidate.polygon) {
                region.polygon.push_back({ point.x, point.y });
            }
            out.regions.push_back(std::move(region));
        }

        OutputDebugStringA(NarrowFormatLayoutPostprocessStats(
            stats.raw, stats.scorePassed, stats.nmsKept, stats.imageAreaKept,
            stats.classModeKept, stats.polygonFallbacks, stats.overlapKept,
            stats.finalCount, stats.exactScoreTies, stats.v3PolygonDegraded ? 1 : 0).c_str());
        return true;
    }
};

} // namespace

const IPaddleDocLayoutPlugin& GetPaddleDocLayoutV3Plugin()
{
    static const PaddleDocLayoutV3Plugin kInstance;
    return kInstance;
}
