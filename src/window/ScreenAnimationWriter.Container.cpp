#include "window/ScreenAnimationWriter.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <miniz.h>
#include <webp/encode.h>

namespace zencrop::capture {
namespace {

void PutBig(std::span<BYTE> bytes, uint32_t value) {
    for (auto it = bytes.rbegin(); it != bytes.rend(); ++it, value >>= 8) *it = static_cast<BYTE>(value);
}

void PutLittle(std::span<BYTE> bytes, uint32_t value) {
    for (BYTE& byte : bytes) {
        byte = static_cast<BYTE>(value);
        value >>= 8;
    }
}

} // namespace

void ScreenAnimationWriter::WriteBytes(std::span<const BYTE> bytes) {
    if (bytes.empty()) return;
    ULONG written = 0;
    winrt::check_hresult(stream_->Write(bytes.data(), static_cast<ULONG>(bytes.size()), &written));
    if (written != bytes.size()) winrt::throw_hresult(STG_E_WRITEFAULT);
}

void ScreenAnimationWriter::Seek(uint32_t offset) {
    LARGE_INTEGER position{};
    position.QuadPart = offset;
    winrt::check_hresult(stream_->Seek(position, STREAM_SEEK_SET, nullptr));
}

uint32_t ScreenAnimationWriter::PendingMilliseconds() const {
    // Round both endpoints to avoid accumulating error at fractional frame intervals.
    const auto milliseconds = (pendingEnd_ + 5'000) / 10'000 - (pendingStart_ + 5'000) / 10'000;
    return static_cast<uint32_t>((std::max)(int64_t{1}, milliseconds));
}

void ScreenAnimationWriter::WritePngChunk(
    std::string_view type, std::span<const BYTE> data, std::span<const BYTE> prefix) {
    const std::span tag{reinterpret_cast<const BYTE*>(type.data()), type.size()};
    std::array<BYTE, 4> field{};
    PutBig(field, static_cast<uint32_t>(prefix.size() + data.size()));
    WriteBytes(field);
    WriteBytes(tag);
    WriteBytes(prefix);
    WriteBytes(data);
    auto crc = mz_crc32(0, tag.data(), tag.size());
    if (!prefix.empty()) crc = mz_crc32(crc, prefix.data(), prefix.size());
    if (!data.empty()) crc = mz_crc32(crc, data.data(), data.size());
    PutBig(field, static_cast<uint32_t>(crc));
    WriteBytes(field);
}

void ScreenAnimationWriter::OpenApng() {
    constexpr std::array<BYTE, 8> signature{137, 'P', 'N', 'G', 13, 10, 26, 10};
    WriteBytes(signature);
    std::array<BYTE, 13> header{};
    PutBig(std::span(header).subspan<0, 4>(), width_);
    PutBig(std::span(header).subspan<4, 4>(), height_);
    header[8] = 8; // Bit depth.
    header[9] = 2; // RGB.
    WritePngChunk("IHDR", header);
    WriteApngControl();
    constexpr std::array<BYTE, 1> srgb{0};
    WritePngChunk("sRGB", srgb);
}

void ScreenAnimationWriter::WriteApngControl() {
    std::array<BYTE, 8> control{};
    PutBig(std::span(control).subspan<0, 4>(), frameCount_);
    PutBig(std::span(control).subspan<4, 4>(), loop_ ? 0 : 1);
    WritePngChunk("acTL", control);
}

void ScreenAnimationWriter::WriteApngFrame() {
    const auto [x, y, width, height] = pendingArea_;
    const size_t stride = width_ * 4;
    const size_t rowBytes = 1 + width * 3;
    pngRows_.resize(rowBytes * height);
    for (INT row = 0; row < height; ++row) {
        const BYTE* source = pendingPixels_.data() + (y + row) * stride + x * 4;
        BYTE* target = pngRows_.data() + row * rowBytes;
        *target++ = 2; // PNG Up filter, relative to the previous row in this frame.
        constexpr BYTE zero[3]{};
        for (INT col = 0; col < width; ++col, source += 4) {
            const BYTE* above = row ? source - stride : zero;
            *target++ = static_cast<BYTE>(source[2] - above[2]);
            *target++ = static_cast<BYTE>(source[1] - above[1]);
            *target++ = static_cast<BYTE>(source[0] - above[0]);
        }
    }
    const auto inputSize = static_cast<mz_ulong>(pngRows_.size());
    auto compressedSize = mz_compressBound(inputSize);
    pngCompressed_.resize(compressedSize);
    if (mz_compress2(pngCompressed_.data(), &compressedSize, pngRows_.data(), inputSize, 1) != MZ_OK) {
        winrt::throw_hresult(E_FAIL);
    }
    std::array<BYTE, 26> frame{};
    PutBig(std::span(frame).subspan<0, 4>(), pngSequence_++);
    PutBig(std::span(frame).subspan<4, 4>(), width);
    PutBig(std::span(frame).subspan<8, 4>(), height);
    PutBig(std::span(frame).subspan<12, 4>(), x);
    PutBig(std::span(frame).subspan<16, 4>(), y);
    PutBig(std::span(frame).subspan<20, 2>(), PendingMilliseconds());
    PutBig(std::span(frame).subspan<22, 2>(), 1000);
    WritePngChunk("fcTL", frame);
    const auto pixels = std::span(pngCompressed_).first(compressedSize);
    if (frameCount_ == 0) {
        WritePngChunk("IDAT", pixels);
    } else {
        std::array<BYTE, 4> sequence{};
        PutBig(sequence, pngSequence_++);
        WritePngChunk("fdAT", pixels, sequence);
    }
}

void ScreenAnimationWriter::OpenWebP() {
    auto header = std::to_array<BYTE>({
        'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'E', 'B', 'P',
        'V', 'P', '8', 'X', 10, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        'A', 'N', 'I', 'M', 6, 0, 0, 0, 0, 0, 0, 255, static_cast<BYTE>(loop_ ? 0 : 1), 0});
    PutLittle(std::span(header).subspan<24, 3>(), width_ - 1);
    PutLittle(std::span(header).subspan<27, 3>(), height_ - 1);
    WriteBytes(header);
    webpSize_ = static_cast<uint32_t>(header.size() - 8);
}

void ScreenAnimationWriter::WriteWebPFrame() {
    const auto [left, top, changedWidth, changedHeight] = pendingArea_;
    // ANMF stores offsets in units of two pixels.
    const INT x = left & ~1;
    const INT y = top & ~1;
    const INT width = changedWidth + (left - x);
    const INT height = changedHeight + (top - y);

    WebPConfig config;
    if (!WebPConfigInit(&config) || !WebPConfigLosslessPreset(&config, 1)) winrt::throw_hresult(E_FAIL);
    WebPPicture picture;
    if (!WebPPictureInit(&picture)) winrt::throw_hresult(E_FAIL);
    const std::unique_ptr<WebPPicture, decltype(&WebPPictureFree)> picturePixels(&picture, WebPPictureFree);
    WebPMemoryWriter encoded;
    WebPMemoryWriterInit(&encoded);
    const std::unique_ptr<WebPMemoryWriter, decltype(&WebPMemoryWriterClear)> encodedPixels(&encoded, WebPMemoryWriterClear);
    picture.use_argb = 1;
    picture.width = width;
    picture.height = height;
    picture.writer = WebPMemoryWrite;
    picture.custom_ptr = &encoded;
    const UINT stride = width_ * 4;
    if (!WebPPictureImportBGRX(&picture, pendingPixels_.data() + y * size_t{stride} + x * 4, stride) ||
        !WebPEncode(&config, &picture)) winrt::throw_hresult(E_FAIL);

    // The encoder yields a simple RIFF/WebP file containing one padded VP8L chunk.
    if (encoded.size < 20 || (encoded.size & 1) != 0 || std::memcmp(encoded.mem + 12, "VP8L", 4) != 0) {
        winrt::throw_hresult(E_FAIL);
    }
    const auto payload = std::span(encoded.mem, encoded.size).subspan(12);
    std::array<BYTE, 24> frame{'A', 'N', 'M', 'F'};
    if (uint64_t{webpSize_} + frame.size() + payload.size() > 0xfffffff6u) {
        winrt::throw_hresult(HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE));
    }
    PutLittle(std::span(frame).subspan<4, 4>(), static_cast<uint32_t>(16 + payload.size()));
    PutLittle(std::span(frame).subspan<8, 3>(), x / 2);
    PutLittle(std::span(frame).subspan<11, 3>(), y / 2);
    PutLittle(std::span(frame).subspan<14, 3>(), width - 1);
    PutLittle(std::span(frame).subspan<17, 3>(), height - 1);
    PutLittle(std::span(frame).subspan<20, 3>(), PendingMilliseconds());
    frame[23] = 2; // Replace pixels and keep the canvas for subsequent frames.
    WriteBytes(frame);
    WriteBytes(payload);
    webpSize_ += static_cast<uint32_t>(frame.size() + payload.size());
}

HRESULT ScreenAnimationWriter::FinalizeContainer() {
    if (format_ == ScreenRecordingFormat::Apng) {
        WritePngChunk("IEND", {});
        Seek(8 + 12 + 13); // PNG signature and IHDR.
        WriteApngControl();
    } else {
        Seek(4);
        std::array<BYTE, 4> size{};
        PutLittle(size, webpSize_);
        WriteBytes(size);
    }
    return stream_->Commit(STGC_DEFAULT);
}

} // namespace zencrop::capture
