#pragma once

#include "LayoutEngine.h"
#include "PaddleDocLayoutProfile.h"

#include <cstdint>
#include <string>
#include <vector>

// Pure C++ plugin contract between the thin LayoutEngine host (ONNX Runtime
// lifecycle, preprocessing, tiled fallback) and per-version PP-DocLayout
// decoders (V2, V3, V4, Legacy, and future V5...).
//
// Plugins receive plain tensor views instead of OrtValue* so every version can
// be unit-tested hermetically without loading ONNX weights.

enum class LayoutTensorElementType {
    Undefined = 0,
    Float,
    Int32,
    Int64,
    Other,
};

struct LayoutTensorMeta {
    std::string name;
    LayoutTensorElementType type = LayoutTensorElementType::Undefined;
    std::vector<int64_t> shape;
};

struct LayoutSessionIoMeta {
    std::vector<std::string> inputNames;
    std::vector<LayoutTensorMeta> outputs;
};

struct LayoutTensorBinding {
    int boxesIndex = -1;
    int bboxNumIndex = -1;
    int masksIndex = -1;      // V3 only: fetch_name_2 [300,200,200] INT32
    int qiIndex = -1;         // V4 only: fetch_name_2 [1,300] INT64
    int relLogitsIndex = -1;  // V4 only: fetch_name_3 [1,300,300] FLOAT
    int roorLogitsIndex = -1; // V4 only: fetch_name_4 [1,300,300] FLOAT
    int warpParamsIndex = -1; // V4 optional: fetch_name_5 [1,5] FLOAT
};

struct LayoutRuntimeTensor {
    std::string name;
    LayoutTensorElementType type = LayoutTensorElementType::Undefined;
    std::vector<int64_t> shape;
    const void* data = nullptr;
};

struct LayoutDecodeContext {
    PaddleDocLayoutProfile profile;
    int imageWidth = 0;
    int imageHeight = 0;
    int modelInputWidth = 800;
    int modelInputHeight = 800;
    LONG offsetX = 0;
    LONG offsetY = 0;
    int readingOrderBase = 0;
    bool logDetails = false;
    bool isTile = false;
};

struct LayoutDecodeOutput {
    std::vector<LayoutRegion> regions;
    LayoutDetectionStageCounts stageCounts;
    LayoutPageWarpParams warpParams;
};

class IPaddleDocLayoutPlugin {
public:
    virtual ~IPaddleDocLayoutPlugin() = default;

    virtual LayoutModelFamily Family() const = 0;
    virtual const wchar_t* Name() const = 0;

    virtual bool BindAndValidateSession(
        const LayoutSessionIoMeta& meta,
        LayoutTensorBinding& binding,
        std::string& error) const = 0;

    virtual bool DecodeAndPostprocess(
        const LayoutTensorBinding& binding,
        const std::vector<LayoutRuntimeTensor>& outputs,
        const LayoutDecodeContext& ctx,
        LayoutDecodeOutput& out) const = 0;
};

inline bool LayoutPluginHasStandardInputs(const LayoutSessionIoMeta& meta)
{
    if (meta.inputNames.size() != 3) return false;
    bool sawImage = false;
    bool sawImageShape = false;
    bool sawScaleFactor = false;
    for (const auto& name : meta.inputNames) {
        sawImage |= (name == "image");
        sawImageShape |= (name == "im_shape");
        sawScaleFactor |= (name == "scale_factor");
    }
    return sawImage && sawImageShape && sawScaleFactor;
}

inline bool LayoutPluginIsOutputName(
    const std::string& name,
    const char* canonical,
    const char* alias = nullptr)
{
    return name == canonical || (alias != nullptr && name == alias);
}
