#include "window/ScreenRecordingAv1.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <filesystem>
#include <format>
#include <memory>
#include <span>
#include <string_view>
#include <vector>
#include <winrt/base.h>

namespace zencrop::capture {
namespace {

std::wstring FindFfmpeg() {
    const DWORD length = GetEnvironmentVariableW(L"PATH", nullptr, 0);
    if (!length) return {};
    std::wstring path(length, L'\0');
    const DWORD copied = GetEnvironmentVariableW(L"PATH", path.data(), length);
    if (!copied || copied >= length) return {};
    path.resize(copied);
    std::wstring_view remaining(path);
    while (!remaining.empty()) {
        const auto separator = remaining.find(L';');
        auto field = remaining.substr(0, separator);
        if (field.size() >= 2 && field.front() == L'"' && field.back() == L'"') field = field.substr(1, field.size() - 2);
        const std::filesystem::path dir(field);
        if (dir.is_absolute()) {
            const auto candidate = dir / L"ffmpeg.exe";
            const DWORD attributes = GetFileAttributesW(candidate.c_str());
            if (attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY)) return candidate.native();
        }
        if (separator == std::wstring_view::npos) break;
        remaining.remove_prefix(separator + 1);
    }
    return {};
}

struct CloseKernelHandle {
    void operator()(HANDLE handle) const noexcept { CloseHandle(handle); }
};
using ScopedHandle = std::unique_ptr<void, CloseKernelHandle>;

bool OpenPipe(ScopedHandle& reader, ScopedHandle& writer) {
    SECURITY_ATTRIBUTES inheritable{sizeof(inheritable), nullptr, TRUE};
    HANDLE read = nullptr, write = nullptr;
    if (!CreatePipe(&read, &write, &inheritable, 0)) return false;
    reader.reset(read);
    writer.reset(write);
    return SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0) != FALSE;
}

DWORD ReadPipe(HANDLE reader, std::span<char> bytes) {
    DWORD available = 0, count = 0;
    if (!PeekNamedPipe(reader, nullptr, 0, nullptr, &available, nullptr) || !available ||
        !ReadFile(reader, bytes.data(), (std::min)(available, static_cast<DWORD>(bytes.size())), &count, nullptr)) return 0;
    return count;
}

class FfmpegProgress {
public:
    FfmpegProgress(int64_t durationUs, std::atomic<int>& percent) : durationUs_(durationUs), percent_(percent) {}
    ~FfmpegProgress() {
        if (startup.lpAttributeList) DeleteProcThreadAttributeList(startup.lpAttributeList);
    }

    bool Open() {
        if (durationUs_ <= 0) return false;
        SECURITY_ATTRIBUTES inheritable{sizeof(inheritable), nullptr, TRUE};
        if (!OpenPipe(reader_, writer) || !OpenPipe(errorReader_, errorWriter)) return false;
        const HANDLE nullDevice = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (nullDevice == INVALID_HANDLE_VALUE) return false;
        null_.reset(nullDevice);

        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        if (!bytes) return false;
        attributes_.resize(bytes);
        auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes_.data());
        if (!InitializeProcThreadAttributeList(list, 1, 0, &bytes)) return false;
        startup.lpAttributeList = list;
        inherited_ = {writer.get(), errorWriter.get(), nullDevice};
        if (!UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
            inherited_.data(), sizeof(inherited_), nullptr, nullptr)) return false;
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdOutput = writer.get();
        startup.StartupInfo.hStdError = errorWriter.get();
        startup.StartupInfo.hStdInput = nullDevice;
        percent_.store(0);
        return true;
    }

    void Read() {
        std::array<char, 4096> errors{};
        if (const auto count = ReadPipe(errorReader_.get(), errors)) {
            errors_.append(errors.data(), count);
            constexpr size_t tail = 1024;
            if (errors_.size() > tail) errors_.erase(0, errors_.size() - tail);
        }
        std::array<char, 1024> bytes{};
        const auto count = ReadPipe(reader_.get(), bytes);
        if (!count) return;
        pending_.append(bytes.data(), count);
        size_t start = 0;
        for (auto end = pending_.find('\n', start); end != std::string::npos; end = pending_.find('\n', start)) {
            auto line = std::string_view(pending_).substr(start, end - start);
            start = end + 1;
            if (line.ends_with('\r')) line.remove_suffix(1);
            constexpr std::string_view key = "out_time_us=";
            if (!line.starts_with(key)) continue;
            line.remove_prefix(key.size());
            int64_t time = 0;
            const auto [after, error] = std::from_chars(line.data(), line.data() + line.size(), time);
            if (error != std::errc{} || after != line.data() + line.size() || time < 0) continue;
            const int value = time >= durationUs_ ? 99
                : static_cast<int>(100.0 * static_cast<double>(time) / static_cast<double>(durationUs_));
            percent_.store((std::max)(percent_.load(), value));
        }
        pending_.erase(0, start);
        if (pending_.size() > bytes.size()) pending_.clear();
    }

    std::wstring Diagnostic() const {
        const auto end = errors_.find_last_not_of(" \t\r\n");
        if (end == std::string::npos) return {};
        const auto text = winrt::to_hstring(std::string_view(errors_).substr(0, end + 1));
        return std::wstring(text.c_str(), text.size());
    }

    STARTUPINFOEXW startup{{sizeof(STARTUPINFOEXW)}};
    ScopedHandle writer, errorWriter;

private:
    int64_t durationUs_;
    std::atomic<int>& percent_;
    ScopedHandle reader_, errorReader_, null_;
    std::array<HANDLE, 3> inherited_{};
    std::vector<std::byte> attributes_;
    std::string pending_;
    std::string errors_;
};

HRESULT RunFfmpeg(const std::wstring& exe, const std::wstring& args, DWORD timeout, const auto& cancelled,
    FfmpegProgress* progress = nullptr) {
    if (cancelled()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
    ScopedHandle job(CreateJobObjectW(nullptr, nullptr));
    if (!job) return HRESULT_FROM_WIN32(GetLastError());
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        return HRESULT_FROM_WIN32(GetLastError());
    }

    const bool captureProgress = progress && progress->Open();
    auto command = std::format(L"\"{}\" -hide_banner -loglevel error -nostdin -n {}{}", exe,
        captureProgress ? L"-nostats -progress pipe:1 " : L"", args);
    const auto directory = std::filesystem::path(exe).parent_path();
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    const DWORD flags = CREATE_SUSPENDED | CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS;
    if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, captureProgress,
            captureProgress ? flags | EXTENDED_STARTUPINFO_PRESENT : flags, nullptr, directory.c_str(),
            captureProgress ? &progress->startup.StartupInfo : &startup, &process)) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    if (captureProgress) {
        progress->writer.reset();
        progress->errorWriter.reset();
    }
    ScopedHandle child(process.hProcess), thread(process.hThread);
    if (!AssignProcessToJobObject(job.get(), child.get()) || ResumeThread(thread.get()) == static_cast<DWORD>(-1)) {
        const auto error = GetLastError();
        TerminateProcess(child.get(), error);
        WaitForSingleObject(child.get(), INFINITE);
        return HRESULT_FROM_WIN32(error);
    }
    const auto launched = GetTickCount64();
    for (;;) {
        if (captureProgress) progress->Read();
        const DWORD wait = WaitForSingleObject(child.get(), 50);
        if (wait == WAIT_OBJECT_0) {
            if (captureProgress) progress->Read();
            DWORD code = 1;
            return GetExitCodeProcess(child.get(), &code) && code == 0 ? S_OK : E_FAIL;
        }
        DWORD error = ERROR_SUCCESS;
        if (wait == WAIT_FAILED) error = GetLastError();
        else if (cancelled()) error = ERROR_CANCELLED;
        else if (timeout != INFINITE && GetTickCount64() - launched >= timeout) error = ERROR_TIMEOUT;
        if (!error) continue;
        TerminateJobObject(job.get(), error);
        WaitForSingleObject(child.get(), INFINITE);
        return HRESULT_FROM_WIN32(error);
    }
}

} // namespace

std::optional<ScreenRecordingAv1> ScreenRecordingAv1::Probe(const std::wstring& samplePath, unsigned width,
    unsigned height, unsigned fps, unsigned quality, std::stop_token stop) {
    ScreenRecordingAv1 exporter;
    exporter.executable_ = FindFfmpeg();
    if (exporter.executable_.empty()) return std::nullopt;
    const auto cancelled = [&] { return stop.stop_requested(); };
    const auto input = std::format(L"-f lavfi -i color=c=gray:s={}x{}:r={} -frames:v 4 -pix_fmt yuv420p ", width, height, fps);
    for (const auto* encoder : {L"-c:v libsvtav1 -preset 10", L"-c:v libaom-av1 -cpu-used 8 -row-mt 1"}) {
        exporter.encoderArgs_ = std::format(L"{} -crf {} -b:v 0", encoder, 49 - quality * 39 / 100);
        auto result = RunFfmpeg(exporter.executable_,
            std::format(L"{}{} \"{}\"", input, exporter.encoderArgs_, samplePath), 12'000, cancelled);
        if (SUCCEEDED(result)) {
            result = RunFfmpeg(exporter.executable_,
                std::format(L"-i \"{}\" -map 0:v:0 -frames:v 1 -f null -", samplePath), 8'000, cancelled);
        }
        DeleteFileW(samplePath.c_str());
        if (SUCCEEDED(result)) return exporter;
        if (cancelled()) break;
    }
    return std::nullopt;
}

HRESULT ScreenRecordingAv1::Export(const std::wstring& source, const std::wstring& target, int64_t durationUs,
    const std::atomic_bool& cancel, std::atomic<int>& percent, std::wstring& diagnostic) const {
    const auto args = std::format(L"-i \"{}\" -map 0:v:0 -map 0:a? {} -pix_fmt yuv420p -c:a copy -movflags +faststart \"{}\"",
        source, encoderArgs_, target);
    FfmpegProgress progress(durationUs, percent);
    const auto result = RunFfmpeg(executable_, args, INFINITE, [&] { return cancel.load(); }, &progress);
    if (FAILED(result) && result != HRESULT_FROM_WIN32(ERROR_CANCELLED)) diagnostic = progress.Diagnostic();
    return result;
}

} // namespace zencrop::capture
