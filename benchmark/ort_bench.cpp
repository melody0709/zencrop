// ORT 纯推理基准：直接用 ORT C API，不链接产品代码。
// 目的：隔离测量 SetIntraOpNumThreads / SetInterOpNumThreads / ExecutionMode 对
// PP-OCRv6 det/rec 与 PP-DocLayoutV3/V4 推理耗时的影响，作为 P2/P6 的基线。
//
// 用法：
//   ort_bench.exe <det|rec|layout> <model.onnx> <intraThreads> [interThreads] [mode] [runs]
// 输出：JSON 行（median/mean/min/max + 预热与 session 创建耗时）。

#define ORT_NO_EXCEPTIONS
#include "onnxruntime_c_api.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <string>
#include <vector>

static const OrtApi* g_ort = nullptr;

static bool Check(OrtStatus* s, const char* what) {
    if (!s) return true;
    fprintf(stderr, "ORT error at %s: %s\n", what, g_ort->GetErrorMessage(s));
    g_ort->ReleaseStatus(s);
    return false;
}

using Clock = std::chrono::steady_clock;
static double MsSince(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

int main(int argc, char** argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: %s <det|rec|layout> <model.onnx> <intra> [inter] [mode] [runs]\n", argv[0]);
        return 2;
    }
    const std::string kind = argv[1];
    const char* modelPath = argv[2];
    const int intra = atoi(argv[3]);
    const int inter = argc > 4 ? atoi(argv[4]) : 1;
    const std::string mode = argc > 5 ? argv[5] : "seq";
    const int runs = argc > 6 ? atoi(argv[6]) : 20;

    g_ort = OrtGetApiBase()->GetApi(ORT_API_VERSION);
    if (!g_ort) { fprintf(stderr, "GetApi failed\n"); return 3; }

    OrtEnv* env = nullptr;
    if (!Check(g_ort->CreateEnv(ORT_LOGGING_LEVEL_ERROR, "bench", &env), "CreateEnv")) return 3;

    OrtSessionOptions* opts = nullptr;
    if (!Check(g_ort->CreateSessionOptions(&opts), "CreateSessionOptions")) return 3;
    g_ort->SetSessionGraphOptimizationLevel(opts, ORT_ENABLE_ALL);
    g_ort->SetIntraOpNumThreads(opts, intra);
    g_ort->SetInterOpNumThreads(opts, inter);
    if (mode == "par") {
        g_ort->SetSessionExecutionMode(opts, ORT_PARALLEL);
    } else {
        g_ort->SetSessionExecutionMode(opts, ORT_SEQUENTIAL);
    }
    // P5 量化：导出 ORT 图优化后的模型，用于统计实际执行图的节点构成
    const char* dumpPath = getenv("DUMP_OPT");
    if (dumpPath && *dumpPath) {
        const std::wstring wDump(dumpPath, dumpPath + std::strlen(dumpPath));
        g_ort->SetOptimizedModelFilePath(opts, wDump.c_str());
    }

    // session 创建耗时（冷启动指标，对应 P4 的唯一收益点）
    auto tCreate = Clock::now();
    OrtSession* session = nullptr;
    const std::wstring wModelPath(modelPath, modelPath + std::strlen(modelPath));
    if (!Check(g_ort->CreateSession(env, wModelPath.c_str(), opts, &session), "CreateSession")) return 4;
    const double createMs = MsSince(tCreate);
    g_ort->ReleaseSessionOptions(opts);

    OrtAllocator* alloc = nullptr;
    g_ort->GetAllocatorWithDefaultOptions(&alloc);

    // 读取输入/输出名
    size_t nIn = 0, nOut = 0;
    g_ort->SessionGetInputCount(session, &nIn);
    g_ort->SessionGetOutputCount(session, &nOut);
    std::vector<std::string> inNames, outNames;
    for (size_t i = 0; i < nIn; ++i) {
        char* n = nullptr;
        g_ort->SessionGetInputName(session, i, alloc, &n);
        inNames.emplace_back(n ? n : "");
        if (n) g_ort->AllocatorFree(alloc, n);
    }
    for (size_t i = 0; i < nOut; ++i) {
        char* n = nullptr;
        g_ort->SessionGetOutputName(session, i, alloc, &n);
        outNames.emplace_back(n ? n : "");
        if (n) g_ort->AllocatorFree(alloc, n);
    }

    OrtMemoryInfo* memInfo = nullptr;
    g_ort->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &memInfo);

    // 按模型类型构造输入张量（形状与产品预处理一致）
    std::vector<std::vector<float>> blobs;
    std::vector<std::vector<int64_t>> shapes;
    std::vector<OrtValue*> inTensors;
    int64_t imageH = 0, imageW = 0, batch = 1;

    if (kind == "det") {
        // det：按产品 BuildPPOcrV6DetectionInput 的算法推导（detLimitType=min, limit=960）。
        // 双列文档 1216x1711 -> 1216x1696；可用 DET_W / DET_H 环境变量覆盖。
        const char* ew = getenv("DET_W");
        const char* eh = getenv("DET_H");
        imageW = ew ? atoll(ew) : 1216;
        imageH = eh ? atoll(eh) : 1696;
        blobs.emplace_back((size_t)3 * imageH * imageW, 0.0f);
        shapes.push_back({ 1, 3, imageH, imageW });
    } else if (kind == "rec") {
        // rec：固定高 48，宽 >= 320；测 batch=8 的典型分桶
        const char* eb = getenv("REC_BATCH");
        const char* ew = getenv("REC_W");
        batch = eb ? atoll(eb) : 8;
        imageH = 48;
        imageW = ew ? atoll(ew) : 320;
        blobs.emplace_back((size_t)batch * 3 * imageH * imageW, 0.0f);
        shapes.push_back({ batch, 3, imageH, imageW });
    } else {
        // layout：固定 800x800，三个输入
        imageH = 800; imageW = 800;
        blobs.emplace_back((size_t)3 * imageH * imageW, 0.0f);
        shapes.push_back({ 1, 3, imageH, imageW });
        blobs.emplace_back(std::vector<float>{ 800.0f, 800.0f });
        shapes.push_back({ 1, 2 });
        blobs.emplace_back(std::vector<float>{ 1.0f, 1.0f });
        shapes.push_back({ 1, 2 });
    }

    // 填充确定性伪随机数据，避免全零导致某些内核走捷径。
    // 注意：只填图像张量，**不得**覆盖 im_shape / scale_factor 这类元数据张量，
    // 否则模型内部 Resize 会算出错误尺寸并触发 OrtValue shape verification failed。
    unsigned int seed = 12345u;
    for (size_t bi = 0; bi < blobs.size(); ++bi) {
        if (kind == "layout" && bi >= 1) continue;  // blobs[1]=im_shape, blobs[2]=scale_factor
        for (auto& v : blobs[bi]) {
            seed = seed * 1103515245u + 12345u;
            v = ((float)((seed >> 16) & 0x7FFF) / 32768.0f - 0.5f) * 2.0f;
        }
    }

    fprintf(stderr, "[diag] nIn=%zu nOut=%zu\n", nIn, nOut);
    for (size_t i = 0; i < inNames.size(); ++i) fprintf(stderr, "[diag] in[%zu]=%s\n", i, inNames[i].c_str());
    for (size_t i = 0; i < outNames.size(); ++i) fprintf(stderr, "[diag] out[%zu]=%s\n", i, outNames[i].c_str());
    for (size_t i = 0; i < shapes.size(); ++i) {
        fprintf(stderr, "[diag] shape[%zu]=", i);
        for (auto d : shapes[i]) fprintf(stderr, "%lld ", (long long)d);
        fprintf(stderr, "| elems=%zu\n", blobs[i].size());
    }

    // 按名字绑定（layout 有 3 个输入，det/rec 只有 1 个）
    for (size_t i = 0; i < inNames.size(); ++i) {
        const std::string& nm = inNames[i];
        size_t blobIdx = 0;
        if (kind == "layout") {
            if (nm == "im_shape") blobIdx = 1;
            else if (nm == "image") blobIdx = 0;
            else if (nm == "scale_factor") blobIdx = 2;
            else blobIdx = (i == 0) ? 1 : (i == 1 ? 0 : 2);
        }
        OrtValue* t = nullptr;
        if (!Check(g_ort->CreateTensorWithDataAsOrtValue(
                memInfo, blobs[blobIdx].data(), blobs[blobIdx].size() * sizeof(float),
                shapes[blobIdx].data(), shapes[blobIdx].size(),
                ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &t), "CreateTensor")) return 5;
        inTensors.push_back(t);
    }

    std::vector<const char*> inNamePtrs, outNamePtrs;
    for (auto& s : inNames) inNamePtrs.push_back(s.c_str());
    for (auto& s : outNames) outNamePtrs.push_back(s.c_str());
    std::vector<OrtValue*> outputs(outNames.size(), nullptr);

    auto runOnce = [&]() -> bool {
        OrtStatus* st = g_ort->Run(session, nullptr,
            inNamePtrs.data(), (const OrtValue* const*)inTensors.data(), inTensors.size(),
            outNamePtrs.data(), outNamePtrs.size(), outputs.data());
        if (st) { Check(st, "Run"); return false; }
        for (auto* v : outputs) if (v) { g_ort->ReleaseValue(v); v = nullptr; }
        return true;
    };

    // 预热
    const int warmup = 3;
    for (int i = 0; i < warmup; ++i) if (!runOnce()) return 6;

    std::vector<double> samples;
    samples.reserve(runs);
    for (int i = 0; i < runs; ++i) {
        auto t0 = Clock::now();
        if (!runOnce()) return 6;
        samples.push_back(MsSince(t0));
    }

    std::vector<double> sorted = samples;
    std::sort(sorted.begin(), sorted.end());
    const double median = sorted[sorted.size() / 2];
    const double mean = std::accumulate(samples.begin(), samples.end(), 0.0) / samples.size();
    const double p10 = sorted[sorted.size() / 10];
    const double p90 = sorted[(size_t)(sorted.size() * 9 / 10)];

    printf("{\"kind\":\"%s\",\"model\":\"%s\",\"intra\":%d,\"inter\":%d,\"mode\":\"%s\","
           "\"batch\":%lld,\"h\":%lld,\"w\":%lld,\"runs\":%d,"
           "\"create_ms\":%.2f,\"median_ms\":%.3f,\"mean_ms\":%.3f,\"min_ms\":%.3f,\"max_ms\":%.3f,"
           "\"p10_ms\":%.3f,\"p90_ms\":%.3f}\n",
           kind.c_str(), modelPath, intra, inter, mode.c_str(),
           (long long)batch, (long long)imageH, (long long)imageW, runs,
           createMs, median, mean, sorted.front(), sorted.back(), p10, p90);

    for (auto* t : inTensors) g_ort->ReleaseValue(t);
    g_ort->ReleaseMemoryInfo(memInfo);
    g_ort->ReleaseSession(session);
    g_ort->ReleaseEnv(env);
    return 0;
}
