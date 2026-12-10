#include "PaddleDocLayoutPlugin.h"
#include "PaddleDocLayoutD2Ro.h"
#include "OcrUtils.h"
#include "core/NarrowStringUtils.h"

#include <clipper2/clipper.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <vector>

namespace {

constexpr double kQuadClipperScale = 1000.0;
constexpr double kQuadClipperInvArea = 1.0 / (kQuadClipperScale * kQuadClipperScale);

struct QuadCandidate {
    int classId = -1;
    float confidence = 0.0f;
    std::array<double, 8> quad{}; // x1,y1,x2,y2,x3,y3,x4,y4
    double left = 0.0;
    double top = 0.0;
    double right = 0.0;
    double bottom = 0.0;
    int readingOrder = 0;
    size_t queryIndex = 0;
    size_t geomIndex = 0; // Index into prebuilt QuadGeometryCache
};

struct QuadGeomEntry {
    Clipper2Lib::Paths64 repaired;
    double polyArea = 0.0;
    double minX = 0.0;
    double minY = 0.0;
    double maxX = 0.0;
    double maxY = 0.0;
};

double ComputeShoelaceArea(const std::array<double, 8>& q)
{
    double sum = 0.0;
    for (int i = 0; i < 4; ++i) {
        const int j = (i + 1) % 4;
        sum += q[static_cast<size_t>(i * 2)] * q[static_cast<size_t>(j * 2 + 1)] -
               q[static_cast<size_t>(j * 2)] * q[static_cast<size_t>(i * 2 + 1)];
    }
    return std::abs(sum) * 0.5;
}

QuadGeomEntry BuildQuadGeometry(const std::array<double, 8>& q)
{
    QuadGeomEntry entry;
    entry.minX = (std::min)({ q[0], q[2], q[4], q[6] });
    entry.maxX = (std::max)({ q[0], q[2], q[4], q[6] });
    entry.minY = (std::min)({ q[1], q[3], q[5], q[7] });
    entry.maxY = (std::max)({ q[1], q[3], q[5], q[7] });

    Clipper2Lib::Path64 path;
    path.reserve(4);
    for (int i = 0; i < 4; ++i) {
        const double x = q[static_cast<size_t>(i * 2)];
        const double y = q[static_cast<size_t>(i * 2 + 1)];
        if (!std::isfinite(x) || !std::isfinite(y)) return entry;
        path.emplace_back(
            static_cast<int64_t>(std::llround(x * kQuadClipperScale)),
            static_cast<int64_t>(std::llround(y * kQuadClipperScale)));
    }
    // Equivalent to shapely make_valid / buffer(0): self-union resolves bow-ties.
    Clipper2Lib::Paths64 subject;
    subject.push_back(std::move(path));
    entry.repaired = Clipper2Lib::Union(subject, Clipper2Lib::FillRule::NonZero);
    entry.polyArea = std::abs(Clipper2Lib::Area(entry.repaired)) * kQuadClipperInvArea;
    return entry;
}

double QuadIntersectionArea(const QuadGeomEntry& a, const QuadGeomEntry& b)
{
    if (a.maxX <= b.minX || b.maxX <= a.minX ||
        a.maxY <= b.minY || b.maxY <= a.minY) {
        return 0.0;
    }
    if (a.repaired.empty() || b.repaired.empty()) return 0.0;
    const Clipper2Lib::Paths64 inter = Clipper2Lib::Intersect(
        a.repaired, b.repaired, Clipper2Lib::FillRule::NonZero);
    if (inter.empty()) return 0.0;
    return std::abs(Clipper2Lib::Area(inter)) * kQuadClipperInvArea;
}

bool IsProtectedOverlapClass(int classId)
{
    // {"image", "table", "seal", "chart"} -> {14, 21, 20, 3}
    return classId == 14 || classId == 21 || classId == 20 || classId == 3;
}

class PaddleDocLayoutV4Plugin final : public IPaddleDocLayoutPlugin {
public:
    LayoutModelFamily Family() const override {
        return LayoutModelFamily::PPDocLayoutV4;
    }

    const wchar_t* Name() const override {
        return L"PP-DocLayoutV4";
    }

    bool BindAndValidateSession(
        const LayoutSessionIoMeta& meta,
        LayoutTensorBinding& binding,
        std::string& error) const override
    {
        binding = {};
        if (!LayoutPluginHasStandardInputs(meta)) {
            error = "V4 requires inputs (im_shape, image, scale_factor)";
            return false;
        }
        for (size_t i = 0; i < meta.outputs.size(); ++i) {
            const std::string& name = meta.outputs[i].name;
            if (LayoutPluginIsOutputName(name, "fetch_name_0", "boxes")) {
                binding.boxesIndex = static_cast<int>(i);
            } else if (LayoutPluginIsOutputName(name, "fetch_name_1", "bbox_num")) {
                binding.bboxNumIndex = static_cast<int>(i);
            } else if (LayoutPluginIsOutputName(name, "fetch_name_2", "qi")) {
                binding.qiIndex = static_cast<int>(i);
            } else if (LayoutPluginIsOutputName(name, "fetch_name_3", "rel_logits")) {
                binding.relLogitsIndex = static_cast<int>(i);
            } else if (LayoutPluginIsOutputName(name, "fetch_name_4", "roor_logits")) {
                binding.roorLogitsIndex = static_cast<int>(i);
            } else if (LayoutPluginIsOutputName(name, "fetch_name_5", "warp_params")) {
                binding.warpParamsIndex = static_cast<int>(i);
            }
        }
        if (binding.boxesIndex < 0 || binding.bboxNumIndex < 0 ||
            binding.qiIndex < 0 || binding.relLogitsIndex < 0 ||
            binding.roorLogitsIndex < 0) {
            error = "V4 requires outputs fetch_name_0..4 (boxes, bbox_num, qi, rel_logits, roor_logits)";
            return false;
        }

        const auto& boxes = meta.outputs[static_cast<size_t>(binding.boxesIndex)];
        const auto& bboxNum = meta.outputs[static_cast<size_t>(binding.bboxNumIndex)];
        const auto& qi = meta.outputs[static_cast<size_t>(binding.qiIndex)];
        const auto& rel = meta.outputs[static_cast<size_t>(binding.relLogitsIndex)];
        const auto& roor = meta.outputs[static_cast<size_t>(binding.roorLogitsIndex)];

        bool valid =
            boxes.type == LayoutTensorElementType::Float &&
            boxes.shape.size() == 2 &&
            (boxes.shape[0] == 300 || boxes.shape[0] == -1) &&
            boxes.shape[1] == 10 &&
            bboxNum.type == LayoutTensorElementType::Int32 &&
            bboxNum.shape.size() == 1 &&
            (bboxNum.shape[0] == 1 || bboxNum.shape[0] == -1) &&
            (qi.type == LayoutTensorElementType::Int64 || qi.type == LayoutTensorElementType::Int32) &&
            (qi.shape.size() == 2 || qi.shape.size() == 1) &&
            rel.type == LayoutTensorElementType::Float &&
            rel.shape.size() == 3 &&
            roor.type == LayoutTensorElementType::Float &&
            roor.shape.size() == 3;

        if (valid && binding.warpParamsIndex >= 0) {
            const auto& warp = meta.outputs[static_cast<size_t>(binding.warpParamsIndex)];
            const bool warpOk =
                warp.type == LayoutTensorElementType::Float &&
                ((warp.shape.size() == 2 && warp.shape[1] == 5) ||
                 (warp.shape.size() == 1 && warp.shape[0] == 5));
            valid &= warpOk;
        }

        if (!valid) {
            error = "V4 session output shape/type contract mismatch";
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
        auto validIdx = [&](int idx) {
            return idx >= 0 && static_cast<size_t>(idx) < outputs.size();
        };
        if (!validIdx(binding.boxesIndex) || !validIdx(binding.bboxNumIndex) ||
            !validIdx(binding.qiIndex) || !validIdx(binding.relLogitsIndex) ||
            !validIdx(binding.roorLogitsIndex)) {
            out.stageCounts.error = "[LayoutEngine] V4 required output tensor missing";
            return false;
        }

        const auto& boxes = outputs[static_cast<size_t>(binding.boxesIndex)];
        const auto& bboxNum = outputs[static_cast<size_t>(binding.bboxNumIndex)];
        const auto& qiTensor = outputs[static_cast<size_t>(binding.qiIndex)];
        const auto& relTensor = outputs[static_cast<size_t>(binding.relLogitsIndex)];
        const auto& roorTensor = outputs[static_cast<size_t>(binding.roorLogitsIndex)];

        if (boxes.type != LayoutTensorElementType::Float ||
            boxes.shape.size() != 2 || boxes.shape[0] < 0 || boxes.shape[1] != 10 ||
            !boxes.data) {
            out.stageCounts.error = "[LayoutEngine] V4 boxes must have shape [N,10] FLOAT";
            return false;
        }
        if (bboxNum.type != LayoutTensorElementType::Int32 ||
            bboxNum.shape.size() != 1 || bboxNum.shape[0] != 1 || !bboxNum.data) {
            out.stageCounts.error = "[LayoutEngine] V4 bbox_num tensor runtime contract mismatch";
            return false;
        }
        if ((qiTensor.type != LayoutTensorElementType::Int64 &&
             qiTensor.type != LayoutTensorElementType::Int32) ||
            !qiTensor.data) {
            out.stageCounts.error = "[LayoutEngine] V4 qi tensor runtime contract mismatch";
            return false;
        }
        if (relTensor.type != LayoutTensorElementType::Float ||
            relTensor.shape.size() != 3 || relTensor.shape[0] < 1 ||
            relTensor.shape[1] <= 0 || relTensor.shape[1] != relTensor.shape[2] ||
            !relTensor.data) {
            out.stageCounts.error = "[LayoutEngine] V4 rel_logits tensor runtime contract mismatch";
            return false;
        }
        if (roorTensor.type != LayoutTensorElementType::Float ||
            roorTensor.shape.size() != 3 || roorTensor.shape[0] < 1 ||
            roorTensor.shape[1] != relTensor.shape[1] ||
            roorTensor.shape[2] != relTensor.shape[2] ||
            !roorTensor.data) {
            out.stageCounts.error = "[LayoutEngine] V4 roor_logits tensor runtime contract mismatch";
            return false;
        }

        const size_t boxCapacity = static_cast<size_t>(boxes.shape[0]);
        const int32_t rawCount = static_cast<const int32_t*>(bboxNum.data)[0];
        if (!ValidatePaddleDocBboxCount(rawCount, boxCapacity, 0, false)) {
            out.stageCounts.error = "[LayoutEngine] V4 bbox_num prefix is outside output capacity";
            return false;
        }
        const size_t validCount = static_cast<size_t>(rawCount);

        const size_t qiCapacity = qiTensor.shape.size() == 2
            ? static_cast<size_t>(qiTensor.shape[0] * qiTensor.shape[1])
            : (qiTensor.shape.size() == 1 ? static_cast<size_t>(qiTensor.shape[0]) : 0);
        if (validCount > qiCapacity) {
            out.stageCounts.error = "[LayoutEngine] V4 qi capacity smaller than bbox_num";
            return false;
        }

        // Optional warp_params (full-page only; never populated for tiled crops).
        if (!ctx.isTile && validIdx(binding.warpParamsIndex)) {
            const auto& warpTensor = outputs[static_cast<size_t>(binding.warpParamsIndex)];
            const size_t warpElems = warpTensor.shape.size() == 2
                ? static_cast<size_t>(warpTensor.shape[0] * warpTensor.shape[1])
                : (warpTensor.shape.size() == 1 ? static_cast<size_t>(warpTensor.shape[0]) : 0);
            if (warpTensor.type == LayoutTensorElementType::Float &&
                warpTensor.data && warpElems >= 5) {
                const float* w = static_cast<const float*>(warpTensor.data);
                if (std::isfinite(w[0]) && std::isfinite(w[1]) && std::isfinite(w[2]) &&
                    std::isfinite(w[3]) && std::isfinite(w[4])) {
                    out.warpParams.valid = true;
                    out.warpParams.rollDeg = w[0];
                    out.warpParams.quadrantConf = w[1];
                    out.warpParams.shearDeg = w[2];
                    out.warpParams.kx = w[3];
                    out.warpParams.ky = w[4];
                }
            }
        }

        const float* boxesData = static_cast<const float*>(boxes.data);
        const size_t queryCount = static_cast<size_t>(relTensor.shape[1]);
        const float* relData = static_cast<const float*>(relTensor.data);
        const float* roorData = static_cast<const float*>(roorTensor.data);

        auto readQi = [&](size_t idx) -> int64_t {
            if (qiTensor.type == LayoutTensorElementType::Int64) {
                return static_cast<const int64_t*>(qiTensor.data)[idx];
            }
            return static_cast<int64_t>(static_cast<const int32_t*>(qiTensor.data)[idx]);
        };

        out.stageCounts.raw = validCount;
        if (ctx.logDetails) {
            const size_t dumpCount = (std::min)(static_cast<size_t>(10), validCount);
            for (size_t i = 0; i < dumpCount; ++i) {
                const float* row = boxesData + i * 10;
                const float xMin = (std::min)({ row[2], row[4], row[6], row[8] });
                const float yMin = (std::min)({ row[3], row[5], row[7], row[9] });
                const float xMax = (std::max)({ row[2], row[4], row[6], row[8] });
                const float yMax = (std::max)({ row[3], row[5], row[7], row[9] });
                OutputDebugStringA(NarrowFormatLayoutQueryRow(
                    i, static_cast<int>(row[0]), row[1], xMin, yMin, xMax, yMax,
                    static_cast<int>(readQi(i))).c_str());
            }
        }

        // Step 1: Score filtering (preserve raw float quad corners — including slight
        // negative/out-of-bounds corners — and derive rounded AABB).
        std::vector<QuadCandidate> kept;
        std::vector<int64_t> keptQi;
        kept.reserve(validCount);
        keptQi.reserve(validCount);
        for (size_t i = 0; i < validCount; ++i) {
            const float* row = boxesData + i * 10;
            const int classId = static_cast<int>(row[0]);
            const float score = row[1];
            if (classId < 0 || classId >= LAYOUT_NUM_CLASSES) continue;
            if (!PaddleDocScorePasses(ctx.profile, classId, score)) continue;

            QuadCandidate c;
            c.classId = classId;
            c.confidence = score;
            bool finite = true;
            for (int k = 0; k < 8; ++k) {
                c.quad[static_cast<size_t>(k)] = static_cast<double>(row[2 + k]);
                if (!std::isfinite(c.quad[static_cast<size_t>(k)])) finite = false;
            }
            if (!finite) continue;
            c.left = static_cast<double>(PaddleDocRoundNearestEven(
                (std::min)({ c.quad[0], c.quad[2], c.quad[4], c.quad[6] })));
            c.top = static_cast<double>(PaddleDocRoundNearestEven(
                (std::min)({ c.quad[1], c.quad[3], c.quad[5], c.quad[7] })));
            c.right = static_cast<double>(PaddleDocRoundNearestEven(
                (std::max)({ c.quad[0], c.quad[2], c.quad[4], c.quad[6] })));
            c.bottom = static_cast<double>(PaddleDocRoundNearestEven(
                (std::max)({ c.quad[1], c.quad[3], c.quad[5], c.quad[7] })));
            c.queryIndex = i;
            c.geomIndex = kept.size();
            kept.push_back(c);
            keptQi.push_back(readQi(i));
        }
        out.stageCounts.scorePassed = kept.size();
        if (kept.empty()) {
            return true;
        }

        // Step 2: D^2RO reading order on score-passed queries.
        const std::vector<int> d2roOrder = ComputePaddleDocD2RoOrder(
            keptQi, relData, roorData, queryCount);
        for (size_t i = 0; i < kept.size() && i < d2roOrder.size(); ++i) {
            kept[i].readingOrder = d2roOrder[i];
        }

        // Build repaired quad geometry once for all score-passed candidates.
        std::vector<QuadGeomEntry> geomCache;
        geomCache.reserve(kept.size());
        for (const auto& c : kept) {
            geomCache.push_back(BuildQuadGeometry(c.quad));
        }

        // Step 3: Quad NMS (same=0.60, diff=0.98).
        if (ctx.profile.layoutNms && kept.size() > 1) {
            std::vector<size_t> order(kept.size());
            std::iota(order.begin(), order.end(), 0);
            std::stable_sort(order.begin(), order.end(),
                [&kept](size_t a, size_t b) {
                    return kept[a].confidence > kept[b].confidence;
                });

            std::vector<QuadCandidate> nmsResult;
            nmsResult.reserve(kept.size());
            std::vector<uint8_t> suppressed(kept.size(), 0);
            for (size_t p = 0; p < order.size(); ++p) {
                const size_t cur = order[p];
                if (suppressed[cur]) continue;
                nmsResult.push_back(kept[cur]);
                const auto& curGeom = geomCache[kept[cur].geomIndex];
                for (size_t q = p + 1; q < order.size(); ++q) {
                    const size_t other = order[q];
                    if (suppressed[other]) continue;
                    const auto& otherGeom = geomCache[kept[other].geomIndex];
                    const double inter = QuadIntersectionArea(curGeom, otherGeom);
                    const double uni = curGeom.polyArea + otherGeom.polyArea - inter;
                    const double iou = uni > 0.0 ? inter / uni : 0.0;
                    const double thr = kept[cur].classId == kept[other].classId
                        ? ctx.profile.nmsSameClass
                        : ctx.profile.nmsCrossClass;
                    if (iou >= thr) {
                        suppressed[other] = 1;
                    }
                }
            }
            kept = std::move(nmsResult);
        }
        out.stageCounts.nmsKept = kept.size();

        // Step 4: Drop near-full-page `image` (classId == 14) unless all boxes are large.
        if (kept.size() > 1 && ctx.imageWidth > 0 && ctx.imageHeight > 0) {
            const double areaThres = ctx.imageWidth > ctx.imageHeight
                ? ctx.profile.landscapeImageAreaMax
                : ctx.profile.portraitImageAreaMax;
            const double pageArea =
                static_cast<double>(ctx.imageWidth) * static_cast<double>(ctx.imageHeight);
            std::vector<uint8_t> isLarge(kept.size(), 0);
            size_t largeCount = 0;
            for (size_t i = 0; i < kept.size(); ++i) {
                if (kept[i].classId == 14) {
                    const double qArea = ComputeShoelaceArea(kept[i].quad);
                    if (qArea > areaThres * pageArea) {
                        isLarge[i] = 1;
                        ++largeCount;
                    }
                }
            }
            if (largeCount > 0 && largeCount < kept.size()) {
                std::vector<QuadCandidate> filtered;
                filtered.reserve(kept.size() - largeCount);
                for (size_t i = 0; i < kept.size(); ++i) {
                    if (!isLarge[i]) filtered.push_back(kept[i]);
                }
                kept = std::move(filtered);
            }
        }
        out.stageCounts.imageAreaKept = kept.size();

        // Step 5: Quad containment merge (`large` for classes {3, 5, 6, 15, 17}, >= 0.90).
        if (kept.size() > 1) {
            std::vector<uint8_t> keepMask(kept.size(), 1);
            for (int category : { 3, 5, 6, 15, 17 }) {
                if (PaddleDocMergeBboxMode(category) != LayoutMergeBboxMode::Large) continue;
                for (size_t i = 0; i < kept.size(); ++i) {
                    if (!keepMask[i]) continue;
                    const auto& geomI = geomCache[kept[i].geomIndex];
                    if (geomI.polyArea <= 0.0) continue;
                    for (size_t j = 0; j < kept.size(); ++j) {
                        if (i == j || kept[j].classId != category) continue;
                        const double inter = QuadIntersectionArea(
                            geomI, geomCache[kept[j].geomIndex]);
                        if (inter / geomI.polyArea >= ctx.profile.largeInnerCoverage) {
                            keepMask[i] = 0;
                            break;
                        }
                    }
                }
            }
            std::vector<QuadCandidate> merged;
            merged.reserve(kept.size());
            for (size_t i = 0; i < kept.size(); ++i) {
                if (keepMask[i]) merged.push_back(kept[i]);
            }
            kept = std::move(merged);
        }
        out.stageCounts.classModeKept = kept.size();

        // Step 6: Sort by D^2RO reading order.
        std::stable_sort(kept.begin(), kept.end(),
            [](const QuadCandidate& a, const QuadCandidate& b) {
                return a.readingOrder < b.readingOrder;
            });

        // Step 7: Restructure boxes (clamp derived AABB only; drop reference=18 & empty).
        std::vector<QuadCandidate> restructured;
        restructured.reserve(kept.size());
        for (auto& c : kept) {
            if (c.classId == 18) continue; // drop "reference" (matches filter_boxes)
            const double xmin = (std::max)(0.0, c.left);
            const double ymin = (std::max)(0.0, c.top);
            const double xmax = (std::min)(static_cast<double>(ctx.imageWidth), c.right);
            const double ymax = (std::min)(static_cast<double>(ctx.imageHeight), c.bottom);
            if (xmax <= xmin || ymax <= ymin) continue;
            c.left = xmin;
            c.top = ymin;
            c.right = xmax;
            c.bottom = ymax;
            restructured.push_back(c);
        }

        // Step 8: Quad overlap filter (exact port of PaddleX 3.8 filter_boxes quad path).
        std::vector<uint8_t> dropped(restructured.size(), 0);
        std::vector<double> shoelaceAreas(restructured.size(), 0.0);
        for (size_t i = 0; i < restructured.size(); ++i) {
            shoelaceAreas[i] = ComputeShoelaceArea(restructured[i].quad);
        }

        for (size_t i = 0; i < restructured.size(); ++i) {
            const double w = restructured[i].right - restructured[i].left;
            const double h = restructured[i].bottom - restructured[i].top;
            if (w < ctx.profile.minBoxEdge || h < ctx.profile.minBoxEdge) {
                dropped[i] = 1;
            }
            for (size_t j = i + 1; j < restructured.size(); ++j) {
                if (dropped[i] || dropped[j]) continue;
                const auto& geomI = geomCache[restructured[i].geomIndex];
                const auto& geomJ = geomCache[restructured[j].geomIndex];
                const double smallArea = (std::min)(geomI.polyArea, geomJ.polyArea);
                const double overlapRatio = smallArea > 0.0
                    ? QuadIntersectionArea(geomI, geomJ) / smallArea
                    : 0.0;

                const bool iInline = (restructured[i].classId == 15);
                const bool jInline = (restructured[j].classId == 15);
                if (iInline || jInline) {
                    if (overlapRatio > 0.5) {
                        if (iInline) dropped[i] = 1;
                        if (jInline) dropped[j] = 1;
                        continue;
                    }
                }

                if (overlapRatio > 0.7) {
                    const int ci = restructured[i].classId;
                    const int cj = restructured[j].classId;
                    const bool iProt = IsProtectedOverlapClass(ci);
                    const bool jProt = IsProtectedOverlapClass(cj);
                    if ((iProt || jProt) && ci != cj) {
                        const bool hasTable = (ci == 21 || cj == 21);
                        if (!hasTable || (iProt && jProt)) {
                            continue;
                        }
                    }
                    if (shoelaceAreas[i] >= shoelaceAreas[j]) {
                        dropped[j] = 1;
                    } else {
                        dropped[i] = 1;
                    }
                }
            }
        }

        out.regions.reserve(restructured.size());
        int finalOrder = 0;
        for (size_t i = 0; i < restructured.size(); ++i) {
            if (dropped[i]) continue;
            const auto& c = restructured[i];
            const auto* info = GetLayoutClassInfo(c.classId);
            if (!info) continue;

            LayoutRegion region;
            region.bbox = {
                static_cast<LONG>(c.left) + ctx.offsetX,
                static_cast<LONG>(c.top) + ctx.offsetY,
                static_cast<LONG>(c.right) + ctx.offsetX,
                static_cast<LONG>(c.bottom) + ctx.offsetY,
            };
            region.classId = c.classId;
            region.className = info->name;
            region.confidence = c.confidence;
            region.readingOrder = ctx.readingOrderBase + finalOrder++;
            region.vlmPrompt = info->vlmPrompt;
            region.headingLevel = info->headingLevel;
            region.polygonFromMask = false;
            region.hasCustomPolygon = true;
            region.queryIndex = c.queryIndex;
            region.polygon.reserve(4);
            for (int pt = 0; pt < 4; ++pt) {
                region.polygon.push_back({
                    static_cast<float>(c.quad[static_cast<size_t>(pt * 2)]) + static_cast<float>(ctx.offsetX),
                    static_cast<float>(c.quad[static_cast<size_t>(pt * 2 + 1)]) + static_cast<float>(ctx.offsetY),
                });
            }
            out.regions.push_back(std::move(region));
        }

        out.stageCounts.overlapKept = out.regions.size();
        out.stageCounts.finalCount = out.regions.size();
        OutputDebugStringA(NarrowFormatLayoutPostprocessStats(
            out.stageCounts.raw, out.stageCounts.scorePassed,
            out.stageCounts.nmsKept, out.stageCounts.imageAreaKept,
            out.stageCounts.classModeKept, out.stageCounts.polygonFallbacks,
            out.stageCounts.overlapKept, out.stageCounts.finalCount,
            out.stageCounts.exactScoreTies, 0).c_str());
        return true;
    }
};

} // namespace

const IPaddleDocLayoutPlugin& GetPaddleDocLayoutV4Plugin()
{
    static const PaddleDocLayoutV4Plugin kInstance;
    return kInstance;
}
