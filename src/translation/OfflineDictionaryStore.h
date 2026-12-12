#pragma once

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace translation {

struct OfflineDictionaryDefinition {
    std::wstring label; // e.g. "n.", "vt.", "[网络]"
    std::wstring text;
};

struct OfflineDictionaryEntry {
    std::wstring word;
    std::wstring phonetic;
    std::vector<OfflineDictionaryDefinition> definitions;

    // Formats the dictionary entry as readable Markdown for TranslationResultWindow.
    std::wstring FormatAsMarkdown() const;
};

// True for bare single English words (1..45 ASCII Latin letters, no spaces/punctuation).
bool IsSingleEnglishWordCandidate(std::wstring_view text) noexcept;

// Lazy-loaded offline English-Chinese dictionary (MIT-licensed ECDICT CSV / CSV.GZ
// format) with automatic idle memory eviction (default 90 seconds).
class OfflineDictionaryStore {
public:
    static constexpr DWORD kDefaultIdleTimeoutMs = 90000;

    explicit OfflineDictionaryStore(DWORD idleTimeoutMs = kDefaultIdleTimeoutMs);
    ~OfflineDictionaryStore();

    OfflineDictionaryStore(const OfflineDictionaryStore&) = delete;
    OfflineDictionaryStore& operator=(const OfflineDictionaryStore&) = delete;

    static OfflineDictionaryStore& Shared();

    // Configures an explicit dictionary file path (for custom installations or tests).
    // If unset, searches `<exeDir>/resources/dict/ecdict.csv.gz`,
    // `<exeDir>/dict/ecdict.csv.gz`, and `%LOCALAPPDATA%/ZenCrop/dict/ecdict.csv.gz`.
    void SetDictionaryPath(std::wstring path);

    // Loads entries directly from UTF-8 CSV or RFC 1952 gzip-compressed CSV bytes
    // (primarily for unit tests or embedded data).
    bool LoadFromCsvUtf8(std::string_view csvUtf8);
    bool LoadFromGzipBytes(const uint8_t* data, size_t size);

    // Looks up a bare English word (case-insensitive). Lazy-loads on first hit
    // and resets the idle eviction deadline.
    std::optional<OfflineDictionaryEntry> Lookup(std::wstring_view word);

    // Forces immediate release of in-memory index (returns memory to OS).
    void ReleaseNow();

    // Explicit teardown before process exit (cancels and closes the threadpool
    // timer outside CRT atexit / loader shutdown).
    void Shutdown();

    bool IsLoaded() const;
    size_t EntryCount() const;
    bool HasDictionaryFile() const;

private:
    struct IndexEntry {
        uint32_t wordOff = 0;
        uint32_t wordLen = 0;
        uint32_t phonOff = 0;
        uint32_t phonLen = 0;
        uint32_t meanOff = 0;
        uint32_t meanLen = 0;
    };

    struct ParsedTable {
        std::string arena;
        std::vector<IndexEntry> entries;
    };

    bool EnsureLoaded();
    static bool ParseCsvToTable(std::string_view csvUtf8, ParsedTable& out);
    std::wstring ResolveDictionaryFilePathLocked() const;
    void ArmIdleTimerLocked();
    void DisarmIdleTimerLocked();
    static VOID CALLBACK OnIdleTimer(PTP_CALLBACK_INSTANCE instance, PVOID context, PTP_TIMER timer);

    DWORD idleTimeoutMs_ = kDefaultIdleTimeoutMs;
    mutable std::mutex mutex_;
    std::mutex loadMutex_;
    std::wstring explicitPath_;
    std::string arena_;
    std::vector<IndexEntry> entries_;
    bool loaded_ = false;
    bool shutDown_ = false;
    uint64_t pathGeneration_ = 0;
    ULONGLONG idleDeadlineTick_ = 0;
    PTP_TIMER tpTimer_ = nullptr;
};

} // namespace translation
