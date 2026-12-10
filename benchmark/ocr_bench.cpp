// OCR 推理基线基准：走产品真实代码路径（LayoutEngine / PPOcrV6 runtime），
// 避免独立 harness 与产品预处理不一致导致的形状/契约偏差。
//
// 用法：
//   ocr_bench.exe <layout|ppocrv6> <modelPath> <threads> <runs> <img1> [img2 ...]
// 输出 JSON 行。

#include "core/Settings.h"
#include "image/BitmapCodec.h"
#include "ocr/OcrUtils.h"
#include "ocr/engine/PPOcrV6OrtSession.h"
#include "ocr/layout/LayoutEngine.h"

#include <windows.h>
#include <gdiplus.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <string>
#include <vector>

// 产品 LoadOcrSettings 在此由基准自行提供，线程数通过环境变量注入。
static int g_benchThreads = 4;

OcrSettings LoadOcrSettings() {
    OcrSettings s;
    s.layoutModelFamily = L"auto";
    s.layoutThresholdProfile = L"official";
    s.docUsePhysicalSorting = false;
    s.ppocrv6CpuThreads = g_benchThreads;
    s.ppocrv6RecBatchSize = 8;
    return s;
}

using Clock = std::chrono::steady_clock;
static double MsSince(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

struct Stats {
    double median = 0, mean = 0, minv = 0, maxv = 0, p10 = 0, p90 = 0;
};

static Stats ComputeStats(std::vector<double> v) {
    Stats s;
    if (v.empty()) return s;
    std::sort(v.begin(), v.end());
    s.median = v[v.size() / 2];
    s.mean = std::accumulate(v.begin(), v.end(), 0.0) / v.size();
    s.minv = v.front();
    s.maxv = v.back();
    s.p10 = v[v.size() / 10];
    s.p90 = v[(size_t)(v.size() * 9 / 10)];
    return s;
}

int main(int argc, char** argv) {
    if (argc < 5) {
        fprintf(stderr, "usage: %s <layout|ppocrv6|rec> <modelPath> <threads> <runs> [img...]\n", argv[0]);
        return 2;
    }
    const std::string kind = argv[1];
    if (kind != "rec" && argc < 6) {
        fprintf(stderr, "usage: %s <layout|ppocrv6|rec> <modelPath> <threads> <runs> [img...]\n", argv[0]);
        return 2;
    }
    const std::wstring modelPath = std::wstring(argv[2], argv[2] + strlen(argv[2]));
    g_benchThreads = atoi(argv[3]);
    const int runs = atoi(argv[4]);

    Gdiplus::GdiplusStartupInput gdiInput;
    ULONG_PTR gdiToken = 0;
    Gdiplus::GdiplusStartup(&gdiToken, &gdiInput, nullptr);

    // 载入样张（rec 模式不需要图片）
    std::vector<HBITMAP> images;
    std::vector<std::string> names;
    for (int i = 5; i < argc; ++i) {
        const std::wstring p = std::wstring(argv[i], argv[i] + strlen(argv[i]));
        std::wstring err;
        HBITMAP bm = ImageCodec::LoadHBitmapFromFile(p, &err);
        if (!bm) {
            fprintf(stderr, "skip (load failed): %s\n", argv[i]);
            continue;
        }
        images.push_back(bm);
        names.push_back(argv[i]);
    }
    if (kind != "rec" && images.empty()) { fprintf(stderr, "no images loaded\n"); return 3; }

    double initMs = 0;
    std::vector<double> allSamples;
    std::vector<size_t> regionCounts;

    if (kind == "layout") {
        LayoutEngine engine;
        auto tInit = Clock::now();
        if (!engine.Initialize(modelPath)) {
            fprintf(stderr, "LayoutEngine Initialize failed\n");
            return 4;
        }
        initMs = MsSince(tInit);

        // 预热
        for (size_t i = 0; i < images.size(); ++i) engine.Detect(images[i]);

        for (int r = 0; r < runs; ++r) {
            for (size_t i = 0; i < images.size(); ++i) {
                auto t0 = Clock::now();
                auto regions = engine.Detect(images[i]);
                allSamples.push_back(MsSince(t0));
                if (r == 0) regionCounts.push_back(regions.size());
            }
        }
    } else if (kind == "rec") {
        // rec：直接构造典型文本行裁剪，测 RunPPOcrV6RecognitionBatch（含 CTC 解码）
        PPOcrV6Config cfg;
        cfg.modelDir = modelPath;
        cfg.variant = L"small";
        cfg.detModelPath = modelPath + L"\\small\\det\\inference.onnx";
        cfg.recModelPath = modelPath + L"\\small\\rec\\inference.onnx";
        cfg.dictPath = modelPath + L"\\small\\rec\\ppocrv6_rec_dict.txt";
        cfg.cpuThreads = g_benchThreads;
        cfg.recBatchSize = 8;
        cfg.provider = L"cpu";

        std::wstring err;
        auto tInit = Clock::now();
        auto runtime = AcquirePPOcrV6Runtime(cfg, err);
        if (!runtime) {
            fprintf(stderr, "AcquirePPOcrV6Runtime failed: %ls\n", err.c_str());
            return 4;
        }
        initMs = MsSince(tInit);

        // 模拟一页 24 行文本：宽 320（产品 kMinWidth），高 48
        constexpr int kLines = 24, kH = 48, kW = 320;
        std::vector<PPOcrV6RecognitionInput> inputs(kLines);
        for (int i = 0; i < kLines; ++i) {
            inputs[i].width = kW;
            inputs[i].chw.assign((size_t)3 * kH * kW, 0.0f);
            inputs[i].sourceBoxIndex = (size_t)i;
            for (size_t k = 0; k < inputs[i].chw.size(); ++k) {
                inputs[i].chw[k] = (float)((k * 2654435761u + i) % 1000) / 1000.0f - 0.5f;
            }
        }

        for (int r = 0; r < runs; ++r) {
            auto t0 = Clock::now();
            std::vector<PPOcrV6RecognitionResult> results;
            RunPPOcrV6RecognitionBatch(*runtime, inputs, results, err);
            allSamples.push_back(MsSince(t0));
            if (r == 0) regionCounts.push_back(results.size());
        }
    } else {
        // ppocrv6：det + rec 端到端
        PPOcrV6Config cfg;
        cfg.modelDir = modelPath;
        cfg.variant = L"small";
        cfg.detModelPath = modelPath + L"\\small\\det\\inference.onnx";
        cfg.recModelPath = modelPath + L"\\small\\rec\\inference.onnx";
        cfg.dictPath = modelPath + L"\\small\\rec\\ppocrv6_rec_dict.txt";
        cfg.cpuThreads = g_benchThreads;
        cfg.recBatchSize = 8;
        cfg.provider = L"cpu";

        std::wstring err;
        auto tInit = Clock::now();
        auto runtime = AcquirePPOcrV6Runtime(cfg, err);
        if (!runtime) {
            fprintf(stderr, "AcquirePPOcrV6Runtime failed: %ls\n", err.c_str());
            return 4;
        }
        initMs = MsSince(tInit);

        for (int r = 0; r < runs; ++r) {
            for (size_t i = 0; i < images.size(); ++i) {
                BITMAP bm = {};
                GetObject(images[i], sizeof(BITMAP), &bm);
                auto t0 = Clock::now();
                auto det = BuildPPOcrV6DetectionInput(images[i], cfg, bm.bmWidth, bm.bmHeight);
                if (det.chw.empty()) continue;
                PPOcrV6TensorOutput out;
                std::vector<int64_t> shape = { 1, 3, det.height, det.width };
                RunPPOcrV6Detector(*runtime, det.chw, shape, out, err);
                allSamples.push_back(MsSince(t0));
            }
        }
    }

    Stats s = ComputeStats(allSamples);
    printf("{\"kind\":\"%s\",\"threads\":%d,\"runs\":%d,\"images\":%zu,\"init_ms\":%.1f,"
           "\"median_ms\":%.2f,\"mean_ms\":%.2f,\"min_ms\":%.2f,\"max_ms\":%.2f,"
           "\"p10_ms\":%.2f,\"p90_ms\":%.2f,\"samples\":%zu}\n",
           kind.c_str(), g_benchThreads, runs, images.size(), initMs,
           s.median, s.mean, s.minv, s.maxv, s.p10, s.p90, allSamples.size());

    for (auto bm : images) DeleteObject(bm);
    Gdiplus::GdiplusShutdown(gdiToken);
    return 0;
}
