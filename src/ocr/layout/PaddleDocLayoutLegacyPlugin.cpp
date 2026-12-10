#include "PaddleDocLayoutPlugin.h"
#include "OcrUtils.h"
#include "core/NarrowStringUtils.h"

#include <algorithm>

namespace {

bool ShouldKeepDetectedLayoutClassLegacy(int classId) {
    const auto* info = GetLayoutClassInfo(classId);
    if (!info) return false;

    if (info->skipRecognition && !info->cropImage) {
        return info->ignoreInMarkdown;
    }

    return true;
}

class PaddleDocLayoutLegacyPlugin final : public IPaddleDocLayoutPlugin {
public:
    LayoutModelFamily Family() const override {
        return LayoutModelFamily::Unknown;
    }

    const wchar_t* Name() const override {
        return L"Legacy";
    }

    bool BindAndValidateSession(
        const LayoutSessionIoMeta& meta,
        LayoutTensorBinding& binding,
        std::string& error) const override
    {
        binding = {};
        if (meta.inputNames.size() < 3 || meta.outputs.empty()) {
            error = "Legacy layout model requires at least 3 inputs and 1 output";
            return false;
        }
        binding.boxesIndex = 0;
        OutputDebugStringA(
            "[LayoutEngine] WARNING: unknown layout family; using explicit legacy postprocess\n");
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
            boxes.shape.size() != 2 || boxes.shape[0] < 0 || boxes.shape[1] < 6 ||
            !boxes.data) {
            out.stageCounts.error = "[LayoutEngine] boxes tensor runtime contract mismatch";
            return false;
        }

        const float* boxesData = static_cast<const float*>(boxes.data);
        const size_t validCount = (size_t)boxes.shape[0];
        const size_t columns = (size_t)boxes.shape[1];

        if (ctx.logDetails) {
            const size_t dumpCount = (std::min)((size_t)10, validCount);
            for (size_t index = 0; index < dumpCount; ++index) {
                const float* row = boxesData + index * columns;
                OutputDebugStringA(NarrowFormatLayoutQueryRow(
                    index, (int)row[0], row[1], row[2], row[3], row[4], row[5],
                    columns >= 7 ? (int)row[6] : (int)index).c_str());
            }
        }

        out.stageCounts.raw = validCount;
        for (size_t index = 0; index < validCount; ++index) {
            const float* row = boxesData + index * columns;
            const int classId = (int)row[0];
            if (classId < 0 || classId >= LAYOUT_NUM_CLASSES ||
                !PaddleDocScorePasses(ctx.profile, classId, row[1]) ||
                !ShouldKeepDetectedLayoutClassLegacy(classId)) {
                continue;
            }
            const double left = (std::max)(0.0, (double)row[2]);
            const double top = (std::max)(0.0, (double)row[3]);
            const double right = (std::min)((double)ctx.imageWidth, (double)row[4]);
            const double bottom = (std::min)((double)ctx.imageHeight, (double)row[5]);
            if (right - left < 10.0 || bottom - top < 10.0) continue;
            const auto* info = GetLayoutClassInfo(classId);
            LayoutRegion region;
            region.bbox = {
                (LONG)left + ctx.offsetX, (LONG)top + ctx.offsetY,
                (LONG)right + ctx.offsetX, (LONG)bottom + ctx.offsetY
            };
            region.classId = classId;
            region.className = info->name;
            region.confidence = row[1];
            region.readingOrder = ctx.readingOrderBase +
                (columns >= 7 ? (int)row[6] : (int)index);
            region.vlmPrompt = info->vlmPrompt;
            region.headingLevel = info->headingLevel;
            region.queryIndex = index;
            region.polygon = {
                {(float)region.bbox.left, (float)region.bbox.top},
                {(float)region.bbox.right, (float)region.bbox.top},
                {(float)region.bbox.right, (float)region.bbox.bottom},
                {(float)region.bbox.left, (float)region.bbox.bottom},
            };
            out.regions.push_back(std::move(region));
        }

        out.stageCounts.scorePassed = out.regions.size();
        out.stageCounts.nmsKept = out.regions.size();
        out.stageCounts.imageAreaKept = out.regions.size();
        out.stageCounts.classModeKept = out.regions.size();
        out.stageCounts.overlapKept = out.regions.size();
        out.stageCounts.finalCount = out.regions.size();
        return true;
    }
};

} // namespace

const IPaddleDocLayoutPlugin& GetPaddleDocLayoutLegacyPlugin()
{
    static const PaddleDocLayoutLegacyPlugin kInstance;
    return kInstance;
}
