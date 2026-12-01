// S-D/S-F-EXIT: shared renderer registry + vector-tool dispatch contract.
// Locks registry table membership and shared-vector vs product-side split.
// Does not pull full GDI draw link surface.

#include "screenshot/render/AnnotationRendererRegistry.h"
#include "screenshot/AnnotationEditController.h"
#include "screenshot/RecordingMouseEffects.h"
#include "window/ScreenAnimationWriter.h"
#include "window/ScreenRecording.h"
#include "window/ScreenRecordingScaler.h"
#include "window/WindowCapturePrivacy.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <gdiplus.h>
#include <iostream>
#include <iterator>

static int g_fail = 0;
static void Expect(bool c, const char* n)
{
    if (!c) {
        std::cerr << "FAIL " << n << "\n";
        ++g_fail;
    } else {
        std::cout << "PASS " << n << "\n";
    }
}

static std::filesystem::path RecordingTestDirectory() {
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const auto dir = std::filesystem::path(exe).parent_path().parent_path().parent_path() / L"artifacts" / L"tests";
    std::filesystem::create_directories(dir);
    return dir;
}

static void CheckGifFrameDurations()
{
    using namespace zencrop::capture;
    winrt::init_apartment();
    wchar_t path[MAX_PATH]{};
    if (GetTempFileNameW(RecordingTestDirectory().c_str(), L"gif", 0, path)) {
        try {
            ScreenAnimationWriter writer(ScreenRecordingFormat::Gif, true);
            writer.Open(path, 2, 2);
            std::array<DWORD, 16> pixels{};
            for (int i = 0; i < 5; ++i) {
                for (size_t x = 0; x < pixels.size(); ++x) {
                    pixels[x] = x % 2 == 0 || (i == 3 && x % 4 == 3 && x / 4 >= 2) ? 0xffffffffu : 0xff000000u;
                }
                if (i != 1) writer.Update(reinterpret_cast<const BYTE*>(pixels.data()), 16, 4, 4);
                writer.Write(i * 1'000'000, (i + 1) * 1'000'000);
            }
            winrt::check_hresult(writer.Finalize());
            writer.Close();

            winrt::com_ptr<IWICImagingFactory> factory;
            winrt::check_hresult(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(factory.put())));
            winrt::com_ptr<IWICBitmapDecoder> decoder;
            winrt::check_hresult(factory->CreateDecoderFromFilename(path, nullptr, GENERIC_READ,
                WICDecodeMetadataCacheOnLoad, decoder.put()));
            UINT frames = 0;
            winrt::check_hresult(decoder->GetFrameCount(&frames));
            Expect(frames == 3, "GIF coalesces adjacent identical frames and preserves a return to the first frame");
            for (UINT i = 0; i < (std::min)(frames, 3u); ++i) {
                winrt::com_ptr<IWICBitmapFrameDecode> frame;
                winrt::check_hresult(decoder->GetFrame(i, frame.put()));
                winrt::com_ptr<IWICMetadataQueryReader> metadata;
                winrt::check_hresult(frame->GetMetadataQueryReader(metadata.put()));
                PROPVARIANT delay{};
                winrt::check_hresult(metadata->GetMetadataByName(L"/grctlext/Delay", &delay));
                Expect(delay.vt == VT_UI2 && delay.uiVal == (i == 0 ? 30 : 10), "GIF frame keeps its total delay");
                PropVariantClear(&delay);
                if (i != 0) {
                    UINT width = 0, height = 0;
                    winrt::check_hresult(frame->GetSize(&width, &height));
                    Expect(width == 1 && height == 1, "GIF changes flush a one-pixel frame");
                    for (auto field : {L"/imgdesc/Left", L"/imgdesc/Top"}) {
                        PROPVARIANT value{};
                        winrt::check_hresult(metadata->GetMetadataByName(field, &value));
                        Expect(value.vt == VT_UI2 && value.uiVal == 1, "GIF changed area keeps its original position");
                        PropVariantClear(&value);
                    }
                }
                winrt::com_ptr<IWICFormatConverter> converter;
                winrt::check_hresult(factory->CreateFormatConverter(converter.put()));
                winrt::check_hresult(converter->Initialize(frame.get(), GUID_WICPixelFormat32bppBGR,
                    WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom));
                std::array<BYTE, 16> decoded{};
                winrt::check_hresult(converter->CopyPixels(nullptr, 8, static_cast<UINT>(decoded.size()), decoded.data()));
                Expect(i == 1 ? decoded[0] == 255 : decoded[0] >= 120 && decoded[0] <= 135,
                    "GIF downscaling averages fine vertical stripes");
            }
        } catch (const winrt::hresult_error&) {
            Expect(false, "GIF recording can be written and decoded");
        }
        DeleteFileW(path);
    } else {
        Expect(false, "GIF test output path is writable");
    }
    winrt::uninit_apartment();
}

static void CheckAnimationContainer(zencrop::capture::ScreenRecordingFormat format, bool loop) {
    using namespace zencrop::capture;
    const bool webp = format == ScreenRecordingFormat::WebP;
    wchar_t path[MAX_PATH]{};
    if (!GetTempFileNameW(RecordingTestDirectory().c_str(), L"ani", 0, path)) {
        Expect(false, "animation test output path is writable");
        return;
    }
    winrt::init_apartment();
    try {
        ScreenAnimationWriter writer(format, loop);
        writer.Open(path, 4, 4);
        std::array<DWORD, 16> pixels{};
        for (int i = 0; i < 5; ++i) {
            pixels.back() = i == 3 ? 0x00a43cfe : 0;
            if (i != 1) writer.Update(reinterpret_cast<const BYTE*>(pixels.data()), 16, 4, 4);
            writer.Write(i * 1'000'000, (i + 1) * 1'000'000);
        }
        winrt::check_hresult(writer.Finalize());
        writer.Close();

        std::ifstream file(std::filesystem::path{path}, std::ios::binary);
        const std::string data{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
        const auto read = [&](size_t offset, unsigned count) {
            uint32_t value = 0;
            for (unsigned i = 0; i < count; ++i) {
                value = (value << 8) | static_cast<uint8_t>(data.at(offset + (webp ? count - 1 - i : i)));
            }
            return value;
        };
        if (webp) Expect(read(4, 4) + 8 == data.size(), "WebP RIFF size covers the complete recording");
        using Frame = std::array<uint32_t, 5>;
        std::vector<Frame> frames;
        const size_t chunkOverhead = webp ? 8 : 12;
        bool sawLoop = false;
        for (size_t offset = webp ? 12 : 8; offset + chunkOverhead <= data.size();) {
            const auto size = read(offset + (webp ? 4 : 0), 4);
            const auto type = std::string_view(data).substr(offset + (webp ? 0 : 4), 4);
            const size_t body = offset + 8;
            const size_t next = offset + chunkOverhead + size + (webp ? size % 2 : 0);
            winrt::check_bool(next <= data.size());
            if (type == "ANIM" || type == "acTL") {
                sawLoop = read(body + 4, webp ? 2 : 4) == (loop ? 0u : 1u);
                if (!webp) Expect(read(body, 4) == 3, "APNG header keeps final frame count");
            } else if (type == "ANMF") {
                frames.push_back({2 * read(body, 3), 2 * read(body + 3, 3),
                    1 + read(body + 6, 3), 1 + read(body + 9, 3), read(body + 12, 3)});
            } else if (type == "fcTL") {
                Expect(read(body + 22, 2) == 1000, "APNG records millisecond frame timing");
                frames.push_back({read(body + 12, 4), read(body + 16, 4), read(body + 4, 4),
                    read(body + 8, 4), read(body + 20, 2)});
            }
            offset = next;
        }
        const Frame delta = webp ? Frame{2, 2, 2, 2, 100} : Frame{3, 3, 1, 1, 100};
        Expect(sawLoop, "animation container honors the loop preference");
        Expect(frames == std::vector<Frame>{{0, 0, 4, 4, 300}, delta, delta},
            "animation coalesces holds and keeps the smallest valid change rectangle");
    } catch (...) {
        Expect(false, "animation recording can be written and read");
    }
    DeleteFileW(path);
    winrt::uninit_apartment();
}

static void CheckRecordingTrail() {
    RecordingMouseEffects effects;
    effects.trailColor = 0x13e897;
    effects.trailDurationMs = 1000;
    constexpr RECT selection{100, 200, 2020, 1280};
    const auto pixel = [](const RecordingMouseEffectLayer& layer, POINT p) -> DWORD {
        if (!PtInRect(&layer.bounds, p)) return 0;
        return layer.pixels[static_cast<size_t>(p.y - layer.bounds.top) * (layer.bounds.right - layer.bounds.left) +
            p.x - layer.bounds.left];
    };
    const auto render = [&](UINT width, UINT height) {
        RecordingMouseEffectLayer layer;
        effects.RenderPreview(layer, width, height);
        return layer;
    };
    effects.Sample(selection, 0, POINT{180, 400});
    Expect(effects.Sample(selection, 160'000, POINT{1300, 400}), "moving inside the region creates a recording trail");
    const auto reduced = render(480, 270);
    const auto full = render(1920, 1080);
    Expect(pixel(reduced, {140, 50}) == 0xff13e897 && pixel(reduced, {140, 48}) == 0xff13e897 &&
        pixel(full, {560, 202}) == 0xff13e897, "a fast, scaled stroke stays continuous and keeps its output thickness");
    RecordingMouseEffectLayer recorded;
    effects.RenderRecording(recorded, 480, 270, selection, 16);
    Expect(pixel(recorded, {140, 48}) != 0, "the recorder draws fresh trail samples");
    effects.RenderRecording(recorded, 480, 270, selection, 900);
    Expect(pixel(recorded, {140, 50}) && !pixel(recorded, {140, 48}), "the recorded trail tapers without UI sampling");
    effects.RenderRecording(recorded, 480, 270, selection, 1016);
    Expect(recorded.pixels.empty(), "the recorded trail expires without UI sampling");
    Expect(effects.Sample(selection, 2'000'000), "leaving the region keeps the aging trail visible");
    effects.Sample(selection, 2'160'000, POINT{1500, 400});
    effects.Sample(selection, 2'320'000, POINT{1900, 400});
    const auto split = render(480, 270);
    Expect(pixel(split, {140, 50}) && !pixel(split, {325, 50}) && pixel(split, {400, 50}),
        "re-entering starts a separate stroke");
    Expect(!effects.Sample(selection, 12'400'000), "the old trail expires after its configured lifetime");
    effects.Clear();
    for (LONG i = 0; i < 60; ++i) {
        effects.Sample(selection, i * 160'000, POINT{180 + i * 20, 400});
    }
    Expect(pixel(render(480, 270), {95, 50}) != 0, "60 Hz sampling retains a one-second history");
    effects.Clear();
    effects.Sample(selection, 0, POINT{180, 280});
    effects.Sample(selection, 0, POINT{580, 680});
    const auto diagonal = render(480, 270);
    Expect(std::ranges::any_of(diagonal.pixels, [](DWORD p) { return p > 0 && p >> 24 < 255; }),
        "a diagonal recording trail has antialiased edges");
    effects.Sample(selection, 0, POINT{180, 280});
    Expect(diagonal.pixels == render(480, 270).pixels,
        "repeated coverage does not stack opacity at a trail crossing");
}

static void CheckRecordingRippleDelivery() {
    RecordingMouseEffects effects;
    effects.clickColor = 0x00ff0000u;
    effects.rippleDurationMs = 250;
    constexpr RECT selection{100, 200, 220, 320};
    constexpr POINT point{160, 260};
    RecordingMouseEffectLayer preview, recorded;
    effects.AddClick(point, 1000, true);
    effects.Sample(selection, 10'000'000);
    effects.Sample(selection, 13'200'000);
    effects.RenderPreview(preview, 120, 120);
    Expect(preview.pixels.empty(), "desktop ripple expires at its configured time");
    effects.RenderRecording(recorded, 120, 120, selection, 1320);
    Expect(std::ranges::any_of(recorded.pixels, [](DWORD p) { return p >> 24 >= 50; }),
        "a late recording frame can consume a visible ripple after the preview expires");
    effects.RenderRecording(recorded, 120, 120, selection, 1330);
    Expect(recorded.pixels.empty(), "an expired ripple is delivered to the recorder only once");

    effects.AddClick(point, 1500, true);
    effects.RenderRecording(recorded, 120, 120, selection, 1530);
    Expect(!recorded.pixels.empty(), "the recorder can draw a click before the UI timer handles it");
    effects.AddClick(point, 1700);
    effects.RenderRecording(recorded, 120, 120, selection, 1760);
    Expect(recorded.pixels.empty(), "preparation clicks stay out of the recording");
    effects.AddClick(point, 2000, true);
    effects.RenderRecording(recorded, 120, 120, selection, 2450);
    Expect(recorded.pixels.empty(), "the recorder drops a ripple outside its bounded catch-up interval");

    effects.AddClick(point, 0xfffffff0u, true);
    effects.RenderRecording(recorded, 120, 120, selection, 0x1'0000'0020ull);
    Expect(!recorded.pixels.empty(), "the recorder preserves ripple timing across a 32-bit input clock wrap");

    const DWORD beforePause = GetTickCount();
    effects.AddClick(point, beforePause, true);
    effects.Clear();
    effects.AddClick(point, beforePause, true);
    effects.RenderRecording(recorded, 120, 120, selection, GetTickCount64() + 50);
    Expect(recorded.pixels.empty(), "pause discards unsampled ripples and delayed clicks from before the pause");
}

static void CheckRecordingAreaFilter() {
    std::array<DWORD, 24> source{};
    for (size_t y = 0; y < 3; ++y) {
        for (size_t x = 0; x < 7; ++x) {
            source[y * 8 + x] = 0xff000000 + ((x == 2 || x == 4) ? 0xff0000 : 0) + (y == 1 ? 255 : 0);
        }
    }
    std::array<DWORD, 6> target{};
    zencrop::capture::ScreenRecordingBgraScaler scaler(7, 3, 3, 2);
    scaler.Copy(reinterpret_cast<const BYTE*>(source.data()), 8 * sizeof(DWORD), target);
    for (size_t i = 0; i < target.size(); ++i) {
        const auto red = static_cast<int>((target[i] >> 16) & 255);
        const auto blue = static_cast<int>(target[i] & 255);
        Expect(std::abs(red - (i % 3 == 1 ? 146 : 36)) <= 1 && std::abs(blue - 85) <= 1 &&
            (target[i] >> 24) == 255 && !(target[i] & 0xff00), "fractional resize preserves the area-weighted BGRA color");
    }
}

int main()
{
    using namespace zencrop::capture;
    CheckGifFrameDurations();
    for (auto format : {ScreenRecordingFormat::Apng, ScreenRecordingFormat::WebP}) {
        CheckAnimationContainer(format, false);
        CheckAnimationContainer(format, true);
    }
    CheckRecordingTrail();
    CheckRecordingRippleDelivery();
    CheckRecordingAreaFilter();
    ScreenRecordingClock clock;
    clock.now = 1'000;
    clock.SetOrigin();
    clock.changes = {{1'100, 0, true}, {1'500, 400, false}, {1'600, 400, true}};
    clock.now = 1'800;
    Expect(clock.At(1'099).mediaTime == 99 && clock.At(1'099).until == 1'100,
        "audio before a missed pause stops at the suspension boundary");
    Expect(clock.At(1'100).suspended && clock.At(1'499).mediaTime == 100 && clock.At(1'499).until == 1'500,
        "audio slices cover an entire suspension between worker reads");
    Expect(!clock.At(1'500).suspended && clock.At(1'599).mediaTime == 199,
        "capture resumes at the same media time");
    Expect(clock.At(clock.now).suspended && clock.At(clock.now).mediaTime == 200,
        "an open suspension freezes the output clock");
    clock.SetOrigin();
    clock.changes.push_back({2'000, 800, false});
    clock.now = 2'050;
    Expect(clock.At(2'050).mediaTime == 50, "time before the attempt is excluded from its new media origin");
    ScreenRecordingControl control;
    control.SetPaused(true);
    control.SetPaused(false);
    ScreenRecordingClock backlog;
    control.ReadClock(backlog);
    Expect(backlog.changes.size() == 2 && backlog.changes.front().suspended && !backlog.changes.back().suspended,
        "rapid pause and resume both reach the recording worker");
    Expect(!ScreenRecordingOutputFits({0, 0, 3840, 32}, 360) && ScreenRecordingOutputFits({0, 0, 3840, 32}, 1080),
        "recording preflight uses the selected output limit");
    Expect(!ScreenRecordingOutputFits({0, 0, 32, 3840}, 360) && ScreenRecordingOutputFits({0, 0, 32, 3840}, 1080),
        "portrait recording preflight uses the transposed output limit");
    Expect(!RequireWindowCaptureExclusion(nullptr), "recording exclusion fails closed for an invalid window");

    int n = 0;
    const auto* rows = ScreenshotAnnotationRendererRegistry(n);
    Expect(rows != nullptr, "registry non-null");
    Expect(n >= 13, "registry has all tools");

    // Shared vector tools.
    Expect(ScreenshotAnnotationRendererIsSharedVectorTool(
               ScreenshotToolbarCommand::ToolGeometry),
        "geometry shared");
    Expect(ScreenshotAnnotationRendererIsSharedVectorTool(
               ScreenshotToolbarCommand::ToolArrow),
        "arrow shared");
    Expect(ScreenshotAnnotationRendererIsSharedVectorTool(
               ScreenshotToolbarCommand::ToolMarker),
        "marker shared");
    Expect(ScreenshotAnnotationRendererIsSharedVectorTool(
               ScreenshotToolbarCommand::ToolPencil),
        "pencil shared");
    Expect(ScreenshotAnnotationRendererIsSharedVectorTool(
               ScreenshotToolbarCommand::ToolBrokenLine),
        "broken shared");

    // Product-side residual (source-pixel / batch / edit decoration).
    Expect(!ScreenshotAnnotationRendererIsSharedVectorTool(
               ScreenshotToolbarCommand::ToolText),
        "text product");
    Expect(!ScreenshotAnnotationRendererIsSharedVectorTool(
               ScreenshotToolbarCommand::ToolWatermark),
        "wm product");
    Expect(!ScreenshotAnnotationRendererIsSharedVectorTool(
               ScreenshotToolbarCommand::ToolSerial),
        "serial product");
    Expect(!ScreenshotAnnotationRendererIsSharedVectorTool(
               ScreenshotToolbarCommand::ToolMosaic),
        "mosaic product");
    Expect(!ScreenshotAnnotationRendererIsSharedVectorTool(
               ScreenshotToolbarCommand::ToolAutoMosaic),
        "automosaic product");
    Expect(!ScreenshotAnnotationRendererIsSharedVectorTool(
               ScreenshotToolbarCommand::ToolEraser),
        "eraser product");
    Expect(!ScreenshotAnnotationRendererIsSharedVectorTool(
               ScreenshotToolbarCommand::ToolMagnifier),
        "mag product");
    Expect(!ScreenshotAnnotationRendererIsSharedVectorTool(
               ScreenshotToolbarCommand::ToolHighLight),
        "hl product");

    // Registry rows consistent with IsSharedVectorTool.
    int sharedCount = 0;
    int productCount = 0;
    for (int i = 0; i < n; ++i) {
        const bool shared = rows[i].sharedVectorDispatch;
        Expect(ScreenshotAnnotationRendererIsSharedVectorTool(rows[i].type) == shared,
            "row lookup consistent");
        if (shared) ++sharedCount;
        else ++productCount;
    }
    Expect(sharedCount == 5, "5 shared vector tools");
    Expect(productCount >= 8, "product residual tools present");

    // Dispatch without hdc/pixels → Skipped for HDC tools; Marker may skip pixels.
    {
        AnnotationDocument doc;
        ScreenshotAnnotation ann;
        ann.type = ScreenshotToolbarCommand::ToolGeometry;
        ann.id = L"g";
        ScreenshotAnnotationRenderLocalSpace space; // null hdc
        ScreenshotAnnotationRenderFallbacks fb;
        const auto r = ScreenshotAnnotationDispatchRenderLocal(doc, ann, space, fb);
        Expect(r == ScreenshotAnnotationRenderDispatchResult::Skipped, "geometry no hdc skip");
    }
    {
        AnnotationDocument doc;
        ScreenshotAnnotation ann;
        ann.type = ScreenshotToolbarCommand::ToolText;
        ann.id = L"t";
        ScreenshotAnnotationRenderLocalSpace space;
        ScreenshotAnnotationRenderFallbacks fb;
        const auto r = ScreenshotAnnotationDispatchRenderLocal(doc, ann, space, fb);
        Expect(r == ScreenshotAnnotationRenderDispatchResult::NeedsProductSide,
            "text needs product");
    }

    Gdiplus::GdiplusStartupInput input;
    ULONG_PTR gdiplus{};
    Expect(Gdiplus::GdiplusStartup(&gdiplus, &input, nullptr) == Gdiplus::Ok, "initialize recording renderer");
    if (gdiplus) {
        constexpr int side = 128;
        const std::vector<DWORD> base(side * side, 0xfff4f4f4u);
        std::vector<DWORD> output(base.size());
        AnnotationEditController editor;
        editor.InitializeBlank({0, 0, side, side});
        editor.ApplyToolbarCommand(ScreenshotToolbarCommand::ToolPencil, nullptr, {});
        editor.HandleLButtonDown({15, 17}, false);
        editor.HandleMouseMove({80, 63});
        const auto live = editor.CaptureRenderSnapshot();
        Expect(live.HasContent() && live.Render(output.data(), side, side, base.data()) && output != base,
            "still uncommitted pen stroke is visible in the recording render");
        editor.HandleLButtonUp({80, 63});
        const auto committed = editor.CaptureRenderSnapshot();
        Expect(editor.Undo(), "live annotation is part of recording undo history");
        const auto undone = editor.CaptureRenderSnapshot();
        Expect(!undone.HasContent() && undone.Render(output.data(), side, side, base.data()) && output == base,
            "undo returns recording pixels to the clean desktop");
        Expect(committed.Render(output.data(), side, side, base.data()) && output != base,
            "immutable recording snapshot retains its older revision after undo");
        auto layeredBase = base;
        layeredBase[0] = 0x80607080u;
        layeredBase[1] = 0x00304050u;
        Expect(committed.Render(output.data(), side, side, layeredBase.data()) &&
            output[0] == layeredBase[0] && output[1] == layeredBase[1],
            "annotation compositing preserves untouched semitransparent and transparent pixels");

        editor.ApplyToolbarCommand(ScreenshotToolbarCommand::ToolMosaic, nullptr, {});
        editor.HandleLButtonDown({20, 20}, false);
        editor.HandleMouseMove({103, 104});
        editor.HandleLButtonUp({103, 104});
        const auto mosaic = editor.CaptureRenderSnapshot();
        auto checker = base;
        for (size_t index = 0; index < checker.size(); ++index) checker[index] = index % 2 ? 0xffffffffu : 0xff000000u;
        Expect(mosaic.NeedsDesktop() && mosaic.Render(output.data(), side, side, checker.data()) && output != checker &&
            output[40 * side + 40] == output[40 * side + 41] && output.front() == checker.front(),
            "mosaic transforms the current recording frame only within its region");
        for (auto& pixel : checker) pixel = (pixel == 0xffffffffu) ? 0xff00ffffu : 0xff800013u;
        const DWORD oldMosaic = output[40 * side + 40];
        Expect(mosaic.Render(output.data(), side, side, checker.data()) && output[40 * side + 40] != oldMosaic,
            "an existing mosaic uses the next frame rather than a frozen screenshot");

        RecordingMouseEffects effects;
        effects.clickColor = 0x00ff0000u;
        const RECT toolbarPanels[]{{5, 5, 20, 20}, {21, 21, 35, 35}};
        effects.SetToolbarRects(toolbarPanels);
        effects.AddClick({10, 10}, GetTickCount());
        effects.AddClick({25, 25}, GetTickCount());
        const RECT region{0, 0, side, side};
        Expect(!effects.Sample(region, 0), "toolbar mouse input cannot create a video ripple");
        effects.AddClick({40, 40}, GetTickCount());
        Expect(effects.Sample(region, 1'000'000), "desktop click is available at the next video slot");
        output = base;
        RecordingMouseEffectLayer layer;
        effects.RenderPreview(layer, side, side);
        const auto pixel = layer.pixels[static_cast<size_t>(40 - layer.bounds.top) *
            (layer.bounds.right - layer.bounds.left) + 47 - layer.bounds.left];
        Expect((pixel >> 24) > 0 && (pixel >> 24) < 255 && (pixel >> 24) == ((pixel >> 16) & 255),
            "on-screen ripple uses a bounded premultiplied transparent layer");
        layer.BlendInto(output, side);
        Expect(output != base, "click ripple is rendered into the frame pixels");
        Expect(!effects.Sample(region, 6'000'000), "click ripple expires on the active recording clock");
        const DWORD beforePopupClosed = GetTickCount();
        effects.AddClick({40, 40}, beforePopupClosed);
        effects.Clear();
        Expect(!effects.Sample(region, 6'000'000), "pause discards queued clicks and existing mouse history");
        effects.AddClick({40, 40}, beforePopupClosed);
        Expect(!effects.Sample(region, 6'000'000), "late popup click cannot enter resumed recording");
        effects.AddClick({40, 40}, GetTickCount() + 1);
        Expect(effects.Sample(region, 6'500'000), "new desktop clicks still appear after the popup");

        Gdiplus::GdiplusShutdown(gdiplus);
    }

    if (g_fail) return 1;
    std::cout << "ALL PASSED\n";
    return 0;
}
