#include "OfflineDictionaryStore.h"

#include "TranslationTextUtils.h"

#include <miniz.h>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <utility>

namespace translation {
namespace {

bool IsAsciiLetter(wchar_t ch) noexcept {
    return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z');
}

std::string ToLowerAscii(std::wstring_view word) {
    std::string out;
    out.reserve(word.size());
    for (const wchar_t ch : word) {
        if (ch >= L'A' && ch <= L'Z') out.push_back(static_cast<char>(ch - L'A' + L'a'));
        else out.push_back(static_cast<char>(ch));
    }
    return out;
}

std::wstring TrimWideStr(std::wstring_view s) {
    size_t start = 0;
    while (start < s.size() && iswspace(s[start])) ++start;
    size_t end = s.size();
    while (end > start && iswspace(s[end - 1])) --end;
    return std::wstring(s.substr(start, end - start));
}

// Splits a leading part-of-speech or domain label like `n.`, `vt.`, `[网络]` from a gloss.
OfflineDictionaryDefinition ParseDefinitionLine(std::wstring_view rawLine) {
    const std::wstring trimmed = TrimWideStr(rawLine);
    if (trimmed.empty()) return {};

    size_t pos = 0;
    while (pos < trimmed.size()) {
        while (pos < trimmed.size() && iswspace(trimmed[pos])) ++pos;
        if (pos < trimmed.size() && trimmed[pos] == L'[') {
            const size_t close = trimmed.find(L']', pos + 1);
            if (close != std::wstring::npos && close > pos + 1) {
                pos = close + 1;
                continue;
            }
            break;
        }
        // Match short Latin POS tag ending in '.' (e.g. `n.`, `adj.`, `vt.`).
        size_t p = pos;
        while (p < trimmed.size() && p - pos < 8 &&
               (IsAsciiLetter(trimmed[p]) || trimmed[p] == L'&' || trimmed[p] == L'/' || trimmed[p] == L',')) {
            ++p;
        }
        if (p > pos && p < trimmed.size() && trimmed[p] == L'.') {
            pos = p + 1;
            continue;
        }
        break;
    }

    if (pos > 0 && pos < trimmed.size()) {
        const std::wstring label = TrimWideStr(std::wstring_view(trimmed).substr(0, pos));
        const std::wstring body = TrimWideStr(std::wstring_view(trimmed).substr(pos));
        if (!label.empty() && !body.empty()) {
            return {label, body};
        }
    }
    return {{}, trimmed};
}

// Parses RFC 1952 gzip (including multi-member streams) with strict header
// bounds checks, a hard 64 MiB uncompressed output cap, and CRC32/ISIZE check.
bool DecompressGzip(const uint8_t* data, size_t size, std::string& out) {
    constexpr size_t kMaxUncompressedBytes = 64u * 1024u * 1024u;
    if (!data || size < 18) return false;
    out.clear();

    size_t pos = 0;
    while (pos < size) {
        if (size - pos < 18) return false;
        if (data[pos] != 0x1F || data[pos + 1] != 0x8B || data[pos + 2] != 8) return false;
        const uint8_t flags = data[pos + 3];
        size_t offset = pos + 10;
        if (flags & 0x04) { // FEXTRA
            if (size - offset < 2) return false;
            const size_t xlen = static_cast<size_t>(data[offset]) |
                (static_cast<size_t>(data[offset + 1]) << 8);
            offset += 2;
            if (xlen > size - offset) return false;
            offset += xlen;
        }
        if (flags & 0x08) { // FNAME
            while (offset < size && data[offset] != 0) ++offset;
            if (offset >= size) return false;
            ++offset;
        }
        if (flags & 0x10) { // FCOMMENT
            while (offset < size && data[offset] != 0) ++offset;
            if (offset >= size) return false;
            ++offset;
        }
        if (flags & 0x02) { // FHCRC
            if (size - offset < 2) return false;
            offset += 2;
        }
        if (size - offset < 8) return false;

        struct InflateSink {
            std::string* dest = nullptr;
            size_t maxTotal = 0;
            mz_ulong crc = MZ_CRC32_INIT;
            size_t memberBytes = 0;
            bool overflow = false;
        } sink{&out, kMaxUncompressedBytes};

        auto putBuf = [](const void* buf, int len, void* user) -> int {
            if (len < 0) return 0;
            auto* s = static_cast<InflateSink*>(user);
            const size_t n = static_cast<size_t>(len);
            if (n > s->maxTotal || s->dest->size() > s->maxTotal - n) {
                s->overflow = true;
                return 0;
            }
            s->dest->append(static_cast<const char*>(buf), n);
            s->crc = mz_crc32(s->crc, static_cast<const unsigned char*>(buf), n);
            s->memberBytes += n;
            return 1;
        };

        size_t inBytes = size - offset - 8;
        const int ok = tinfl_decompress_mem_to_callback(
            data + offset, &inBytes, putBuf, &sink, 0);
        // tinfl_decompress_mem_to_callback returns 1 on TINFL_STATUS_DONE,
        // 0 on inflate failure, and -1 (TINFL_STATUS_FAILED) on OOM.
        if (ok != 1 || sink.overflow) {
            out.clear();
            return false;
        }
        if (offset + inBytes > size || size - (offset + inBytes) < 8) {
            out.clear();
            return false;
        }
        const uint8_t* trailer = data + offset + inBytes;
        const uint32_t expectedCrc =
            static_cast<uint32_t>(trailer[0]) |
            (static_cast<uint32_t>(trailer[1]) << 8) |
            (static_cast<uint32_t>(trailer[2]) << 16) |
            (static_cast<uint32_t>(trailer[3]) << 24);
        const uint32_t expectedSize =
            static_cast<uint32_t>(trailer[4]) |
            (static_cast<uint32_t>(trailer[5]) << 8) |
            (static_cast<uint32_t>(trailer[6]) << 16) |
            (static_cast<uint32_t>(trailer[7]) << 24);
        if (static_cast<uint32_t>(sink.crc) != expectedCrc ||
            static_cast<uint32_t>(sink.memberBytes & 0xFFFFFFFFu) != expectedSize) {
            out.clear();
            return false;
        }
        pos = offset + inBytes + 8;
    }
    return !out.empty();
}

std::wstring ExecutableDirectory() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) return {};
        if (len < buf.size()) {
            buf.resize(len);
            return std::filesystem::path(buf).parent_path().wstring();
        }
        if (buf.size() >= 32768) return {};
        buf.resize(buf.size() * 2);
    }
}

std::wstring EnvVarWide(const wchar_t* name) {
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0) return {};
    std::wstring value(needed, L'\0');
    const DWORD written = GetEnvironmentVariableW(name, value.data(), needed);
    if (written == 0 || written >= needed) return {};
    value.resize(written);
    return value;
}

} // namespace

std::wstring OfflineDictionaryEntry::FormatAsMarkdown() const {
    std::wstring md;
    md += L"### " + word + L"\n";
    if (!phonetic.empty()) {
        md += L"`/" + phonetic + L"/`\n\n";
    } else {
        md += L"\n";
    }
    for (const auto& def : definitions) {
        if (!def.label.empty()) {
            md += L"- **" + def.label + L"** " + def.text + L"\n";
        } else if (!def.text.empty()) {
            md += L"- " + def.text + L"\n";
        }
    }
    while (!md.empty() && md.back() == L'\n') md.pop_back();
    return md;
}

bool IsSingleEnglishWordCandidate(std::wstring_view text) noexcept {
    size_t start = 0;
    while (start < text.size() && iswspace(text[start])) ++start;
    size_t end = text.size();
    while (end > start && iswspace(text[end - 1])) --end;
    const std::wstring_view trimmed = text.substr(start, end - start);
    if (trimmed.empty() || trimmed.size() > 45) return false;
    bool hasLetter = false;
    for (const wchar_t ch : trimmed) {
        if (IsAsciiLetter(ch)) {
            hasLetter = true;
        } else if (ch == L'-' || ch == L'\'') {
            continue;
        } else {
            return false;
        }
    }
    return hasLetter;
}

OfflineDictionaryStore::OfflineDictionaryStore(DWORD idleTimeoutMs)
    : idleTimeoutMs_(idleTimeoutMs) {
    if (idleTimeoutMs_ > 0) {
        tpTimer_ = CreateThreadpoolTimer(&OfflineDictionaryStore::OnIdleTimer, this, nullptr);
    }
}

OfflineDictionaryStore::~OfflineDictionaryStore() {
    Shutdown();
}

OfflineDictionaryStore& OfflineDictionaryStore::Shared() {
    static OfflineDictionaryStore instance;
    return instance;
}

void OfflineDictionaryStore::Shutdown() {
    PTP_TIMER timerToClose = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        shutDown_ = true;
        std::vector<IndexEntry>().swap(entries_);
        std::string().swap(arena_);
        loaded_ = false;
        timerToClose = std::exchange(tpTimer_, nullptr);
    }
    if (timerToClose) {
        SetThreadpoolTimer(timerToClose, nullptr, 0, 0);
        WaitForThreadpoolTimerCallbacks(timerToClose, TRUE);
        CloseThreadpoolTimer(timerToClose);
    }
}

void OfflineDictionaryStore::SetDictionaryPath(std::wstring path) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++pathGeneration_;
    explicitPath_ = std::move(path);
    std::vector<IndexEntry>().swap(entries_);
    std::string().swap(arena_);
    loaded_ = false;
    DisarmIdleTimerLocked();
}

void OfflineDictionaryStore::DisarmIdleTimerLocked() {
    if (tpTimer_) {
        SetThreadpoolTimer(tpTimer_, nullptr, 0, 0);
    }
}

void OfflineDictionaryStore::ArmIdleTimerLocked() {
    if (idleTimeoutMs_ == 0 || shutDown_ || !tpTimer_) return;
    idleDeadlineTick_ = GetTickCount64() + idleTimeoutMs_;
    const LONGLONG rel100ns = -static_cast<LONGLONG>(idleTimeoutMs_) * 10000LL;
    FILETIME ft = {};
    ft.dwLowDateTime = static_cast<DWORD>(static_cast<ULONGLONG>(rel100ns) & 0xFFFFFFFFULL);
    ft.dwHighDateTime = static_cast<DWORD>(static_cast<ULONGLONG>(rel100ns) >> 32);
    const DWORD windowMs = (std::min)(idleTimeoutMs_ / 4, DWORD{1000});
    SetThreadpoolTimer(tpTimer_, &ft, 0, windowMs);
}

VOID CALLBACK OfflineDictionaryStore::OnIdleTimer(PTP_CALLBACK_INSTANCE, PVOID context, PTP_TIMER) {
    auto* self = static_cast<OfflineDictionaryStore*>(context);
    if (!self) return;
    std::lock_guard<std::mutex> lock(self->mutex_);
    if (!self->loaded_ || self->shutDown_) return;
    const ULONGLONG now = GetTickCount64();
    if (now < self->idleDeadlineTick_) {
        const ULONGLONG remMs = self->idleDeadlineTick_ - now;
        if (self->tpTimer_) {
            const LONGLONG rel100ns = -static_cast<LONGLONG>(remMs) * 10000LL;
            FILETIME ft = {};
            ft.dwLowDateTime = static_cast<DWORD>(static_cast<ULONGLONG>(rel100ns) & 0xFFFFFFFFULL);
            ft.dwHighDateTime = static_cast<DWORD>(static_cast<ULONGLONG>(rel100ns) >> 32);
            SetThreadpoolTimer(self->tpTimer_, &ft, 0, (std::min)(static_cast<DWORD>(remMs / 4), DWORD{1000}));
        }
        return;
    }
    std::vector<IndexEntry>().swap(self->entries_);
    std::string().swap(self->arena_);
    self->loaded_ = false;
}

bool OfflineDictionaryStore::ParseCsvToTable(std::string_view csvUtf8, ParsedTable& out) {
    out.arena.clear();
    out.entries.clear();
    out.arena.reserve(csvUtf8.size());
    out.entries.reserve(56000);

    size_t i = 0;
    // Skip optional UTF-8 BOM.
    if (csvUtf8.size() >= 3 &&
        static_cast<unsigned char>(csvUtf8[0]) == 0xEF &&
        static_cast<unsigned char>(csvUtf8[1]) == 0xBB &&
        static_cast<unsigned char>(csvUtf8[2]) == 0xBF) {
        i = 3;
    }

    auto readField = [&](std::string& field, bool& endOfRow) -> bool {
        field.clear();
        endOfRow = false;
        if (i >= csvUtf8.size()) return false;
        if (csvUtf8[i] == '"') {
            ++i;
            while (i < csvUtf8.size()) {
                if (csvUtf8[i] == '"') {
                    if (i + 1 < csvUtf8.size() && csvUtf8[i + 1] == '"') {
                        field.push_back('"');
                        i += 2;
                    } else {
                        ++i;
                        break;
                    }
                } else {
                    field.push_back(csvUtf8[i++]);
                }
            }
            // Skip any stray characters/spaces between closing quote and separator/EOL.
            while (i < csvUtf8.size() && csvUtf8[i] != ',' && csvUtf8[i] != '\r' && csvUtf8[i] != '\n') {
                ++i;
            }
            if (i < csvUtf8.size() && csvUtf8[i] == ',') {
                ++i;
            } else {
                if (i < csvUtf8.size() && csvUtf8[i] == '\r') ++i;
                if (i < csvUtf8.size() && csvUtf8[i] == '\n') ++i;
                endOfRow = true;
            }
            return true;
        }
        while (i < csvUtf8.size()) {
            const char ch = csvUtf8[i];
            if (ch == ',') {
                ++i;
                return true;
            }
            if (ch == '\r' || ch == '\n') {
                if (ch == '\r' && i + 1 < csvUtf8.size() && csvUtf8[i + 1] == '\n') ++i;
                ++i;
                endOfRow = true;
                return true;
            }
            field.push_back(ch);
            ++i;
        }
        endOfRow = true;
        return true;
    };

    auto appendArena = [&](std::string_view s, uint32_t& off, uint32_t& len) -> bool {
        if (out.arena.size() > 0xFFFFFFFFu - s.size()) return false;
        off = static_cast<uint32_t>(out.arena.size());
        len = static_cast<uint32_t>(s.size());
        out.arena.append(s.data(), s.size());
        return true;
    };

    std::string f0, f1, f2, discard;
    while (i < csvUtf8.size()) {
        if (csvUtf8[i] == '#' || csvUtf8[i] == '\r' || csvUtf8[i] == '\n') {
            const size_t nl = csvUtf8.find('\n', i);
            if (nl == std::string_view::npos) break;
            i = nl + 1;
            continue;
        }
        bool eor0 = false, eor1 = false, eor2 = false;
        if (!readField(f0, eor0) || eor0) continue;
        if (!readField(f1, eor1) || eor1) continue;
        if (!readField(f2, eor2)) continue;
        while (!eor2 && i < csvUtf8.size()) {
            readField(discard, eor2);
        }
        if (!f0.empty()) {
            for (char& c : f0) {
                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            }
            // Strip stray literal `\r` sequences sometimes present in raw ECDICT rows.
            size_t cr = 0;
            while ((cr = f2.find("\\r", cr)) != std::string::npos) {
                f2.erase(cr, 2);
            }
            IndexEntry idx;
            if (!appendArena(f0, idx.wordOff, idx.wordLen) ||
                !appendArena(f1, idx.phonOff, idx.phonLen) ||
                !appendArena(f2, idx.meanOff, idx.meanLen)) {
                return false;
            }
            out.entries.push_back(idx);
        }
    }

    if (out.entries.empty()) return false;
    auto entryWord = [&](const IndexEntry& e) noexcept {
        return std::string_view(out.arena.data() + e.wordOff, e.wordLen);
    };
    const auto cmp = [&](const IndexEntry& a, const IndexEntry& b) noexcept {
        return entryWord(a) < entryWord(b);
    };
    if (!std::is_sorted(out.entries.begin(), out.entries.end(), cmp)) {
        std::sort(out.entries.begin(), out.entries.end(), cmp);
    }
    return true;
}

bool OfflineDictionaryStore::LoadFromCsvUtf8(std::string_view csvUtf8) {
    ParsedTable table;
    if (!ParseCsvToTable(csvUtf8, table)) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (shutDown_) return false;
    arena_ = std::move(table.arena);
    entries_ = std::move(table.entries);
    loaded_ = true;
    ArmIdleTimerLocked();
    return true;
}

bool OfflineDictionaryStore::LoadFromGzipBytes(const uint8_t* data, size_t size) {
    std::string csvUtf8;
    if (!DecompressGzip(data, size, csvUtf8)) return false;
    return LoadFromCsvUtf8(csvUtf8);
}

std::wstring OfflineDictionaryStore::ResolveDictionaryFilePathLocked() const {
    auto existsFile = [](const std::wstring& p) {
        if (p.empty()) return false;
        const DWORD attrs = GetFileAttributesW(p.c_str());
        return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
    };
    if (!explicitPath_.empty()) {
        return existsFile(explicitPath_) ? explicitPath_ : std::wstring{};
    }
    const std::wstring exeDir = ExecutableDirectory();
    if (!exeDir.empty()) {
        for (const wchar_t* rel : {
                 L"\\resources\\dict\\ecdict.csv.gz",
                 L"\\dict\\ecdict.csv.gz",
                 L"\\resources\\dict\\ecdict.csv",
                 L"\\dict\\ecdict.csv"}) {
            const std::wstring candidate = exeDir + rel;
            if (existsFile(candidate)) return candidate;
        }
    }
    const std::wstring localAppData = EnvVarWide(L"LOCALAPPDATA");
    if (!localAppData.empty()) {
        for (const wchar_t* rel : {L"\\ZenCrop\\dict\\ecdict.csv.gz", L"\\ZenCrop\\dict\\ecdict.csv"}) {
            const std::wstring candidate = localAppData + rel;
            if (existsFile(candidate)) return candidate;
        }
    }
    return {};
}

bool OfflineDictionaryStore::HasDictionaryFile() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (loaded_ && !entries_.empty()) return true;
    return !ResolveDictionaryFilePathLocked().empty();
}

bool OfflineDictionaryStore::EnsureLoaded() {
    // Simultaneous cold lookups share one decompression without holding the UI probe lock.
    std::lock_guard loadLock(loadMutex_);
    std::wstring path;
    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shutDown_) return false;
        if (loaded_) return true;
        generation = pathGeneration_;
        path = ResolveDictionaryFilePathLocked();
    }
    if (path.empty()) return false;

    // Perform disk read, decompression, and CSV parsing outside `mutex_` so
    // concurrent queries and UI probes are never blocked by I/O.
    std::ifstream file(std::filesystem::path(path), std::ios::binary | std::ios::ate);
    if (!file) return false;
    const std::streamsize size = file.tellg();
    if (size <= 0 || size > 32 * 1024 * 1024) return false;
    file.seekg(0, std::ios::beg);
    std::vector<uint8_t> raw(static_cast<size_t>(size));
    if (!file.read(reinterpret_cast<char*>(raw.data()), size)) return false;

    std::string csvUtf8;
    if (raw.size() >= 2 && raw[0] == 0x1F && raw[1] == 0x8B) {
        if (!DecompressGzip(raw.data(), raw.size(), csvUtf8)) return false;
    } else {
        csvUtf8.assign(reinterpret_cast<const char*>(raw.data()), raw.size());
    }
    ParsedTable table;
    if (!ParseCsvToTable(csvUtf8, table)) return false;

    std::lock_guard<std::mutex> lock(mutex_);
    if (shutDown_ || pathGeneration_ != generation) return false;
    if (!loaded_) {
        arena_ = std::move(table.arena);
        entries_ = std::move(table.entries);
        loaded_ = true;
    }
    ArmIdleTimerLocked();
    return true;
}

std::optional<OfflineDictionaryEntry> OfflineDictionaryStore::Lookup(std::wstring_view word) {
    if (!IsSingleEnglishWordCandidate(word)) return std::nullopt;
    const std::wstring trimmed = TrimWideStr(word);
    const std::string key = ToLowerAscii(trimmed);

    std::string wordUtf8, phonUtf8, meanUtf8;
    bool found = false;
    for (int attempt = 0; attempt < 3; ++attempt) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (shutDown_) return std::nullopt;
            if (loaded_) {
                if (entries_.empty()) return std::nullopt;
                ArmIdleTimerLocked();
                const char* base = arena_.data();
                const auto it = std::lower_bound(
                    entries_.begin(), entries_.end(), std::string_view(key),
                    [base](const IndexEntry& rec, std::string_view k) noexcept {
                        return std::string_view(base + rec.wordOff, rec.wordLen) < k;
                    });
                if (it == entries_.end() ||
                    std::string_view(base + it->wordOff, it->wordLen) != key) {
                    return std::nullopt;
                }
                wordUtf8.assign(base + it->wordOff, it->wordLen);
                phonUtf8.assign(base + it->phonOff, it->phonLen);
                meanUtf8.assign(base + it->meanOff, it->meanLen);
                found = true;
                break;
            }
        }
        if (!EnsureLoaded()) return std::nullopt;
    }
    if (!found) return std::nullopt;

    OfflineDictionaryEntry entry;
    entry.word = Utf8ToWide(wordUtf8);
    entry.phonetic = Utf8ToWide(phonUtf8);
    const std::wstring meanings = Utf8ToWide(meanUtf8);
    size_t pos = 0;
    while (pos <= meanings.size()) {
        const size_t nl = meanings.find(L'\n', pos);
        const std::wstring_view line = nl == std::wstring_view::npos
            ? std::wstring_view(meanings).substr(pos)
            : std::wstring_view(meanings).substr(pos, nl - pos);
        auto def = ParseDefinitionLine(line);
        if (!def.text.empty()) entry.definitions.push_back(std::move(def));
        if (nl == std::wstring_view::npos) break;
        pos = nl + 1;
    }
    return entry;
}

void OfflineDictionaryStore::ReleaseNow() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<IndexEntry>().swap(entries_);
    std::string().swap(arena_);
    loaded_ = false;
    DisarmIdleTimerLocked();
}

bool OfflineDictionaryStore::IsLoaded() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return loaded_;
}

size_t OfflineDictionaryStore::EntryCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}

} // namespace translation
