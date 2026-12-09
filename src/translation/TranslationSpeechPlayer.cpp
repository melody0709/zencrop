#include "TranslationSpeechPlayer.h"

#include "TranslationTextUtils.h"

#include <windows.h>
#include <objbase.h>
#include <sapi.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

namespace translation {
namespace {

constexpr size_t kMaxSpeechChars = 4000;

std::wstring CleanTextForSpeech(std::wstring_view raw) {
    std::wstring out;
    out.reserve((std::min)(raw.size(), kMaxSpeechChars));
    bool prevSpace = true;
    for (const wchar_t ch : raw) {
        if (out.size() >= kMaxSpeechChars) break;
        if (ch == L'`' || ch == L'*' || ch == L'#' || ch == L'>' || ch == L'\r') continue;
        if (ch == L'\n' || ch == L'\t' || ch == L' ') {
            if (!prevSpace) {
                out.push_back(L' ');
                prevSpace = true;
            }
            continue;
        }
        out.push_back(ch);
        prevSpace = false;
    }
    TruncateUtf16Safe(out, kMaxSpeechChars);
    while (!out.empty() && out.back() == L' ') out.pop_back();
    return out;
}

std::vector<const wchar_t*> PreferredSapiLangFilters(std::wstring_view text, std::wstring_view hint) {
    if (hint == L"zh-Hans") return {L"Language=804"};
    if (hint == L"zh-Hant") return {L"Language=404", L"Language=C04", L"Language=804"};
    if (hint == L"en") return {L"Language=409", L"Language=809"};
    if (hint == L"ja") return {L"Language=411"};
    if (hint == L"ko") return {L"Language=412"};

    size_t han = 0;
    size_t kana = 0;
    size_t hangul = 0;
    size_t latin = 0;
    for (const wchar_t ch : text) {
        const unsigned int u = static_cast<unsigned int>(ch);
        if ((u >= 0x4E00 && u <= 0x9FFF) || (u >= 0x3400 && u <= 0x4DBF)) ++han;
        else if ((u >= 0x3040 && u <= 0x30FF) || (u >= 0x31F0 && u <= 0x31FF)) ++kana;
        else if ((u >= 0xAC00 && u <= 0xD7AF)) ++hangul;
        else if ((u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z')) ++latin;
    }
    if (kana > 0) return {L"Language=411"};
    if (hangul > 0) return {L"Language=412"};
    if (han > 0 && han * 3 >= latin) return {L"Language=804"};
    if (latin > 0) return {L"Language=409", L"Language=809"};
    return {};
}

void TrySelectVoice(ISpVoice* voice, const std::vector<const wchar_t*>& langFilters) {
    if (!voice) return;
    if (langFilters.empty()) {
        voice->SetVoice(nullptr);
        return;
    }
    ISpObjectTokenCategory* category = nullptr;
    if (FAILED(CoCreateInstance(CLSID_SpObjectTokenCategory, nullptr, CLSCTX_ALL,
                                IID_ISpObjectTokenCategory, reinterpret_cast<void**>(&category))) ||
        !category) {
        voice->SetVoice(nullptr);
        return;
    }
    bool selected = false;
    if (SUCCEEDED(category->SetId(SPCAT_VOICES, FALSE))) {
        for (const wchar_t* filter : langFilters) {
            IEnumSpObjectTokens* tokens = nullptr;
            if (SUCCEEDED(category->EnumTokens(filter, nullptr, &tokens)) && tokens) {
                ISpObjectToken* token = nullptr;
                ULONG fetched = 0;
                if (SUCCEEDED(tokens->Next(1, &token, &fetched)) && fetched == 1 && token) {
                    if (SUCCEEDED(voice->SetVoice(token))) {
                        selected = true;
                    }
                    token->Release();
                }
                tokens->Release();
            }
            if (selected) break;
        }
    }
    category->Release();
    if (!selected) {
        voice->SetVoice(nullptr);
    }
}

} // namespace

struct TranslationSpeechPlayer::Impl {
    enum class CmdKind { None, Speak, Stop };

    std::mutex mutex;
    HANDLE wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::jthread worker;
    bool shutdown = false;
    CmdKind pendingCmd = CmdKind::None;
    uint64_t commandSeq = 0;
    std::wstring pendingText;
    std::wstring pendingHint;
    uintptr_t pendingOwner = 0;
    std::atomic<uintptr_t> activeOwner{0};
    std::atomic<bool> speaking{false};

    ~Impl() {
        if (wakeEvent) {
            CloseHandle(wakeEvent);
            wakeEvent = nullptr;
        }
    }

    void SignalWake() noexcept {
        if (wakeEvent) SetEvent(wakeEvent);
    }

    void EnsureWorkerLocked() {
        if (shutdown || worker.joinable()) return;
        worker = std::jthread([this](std::stop_token) { WorkerLoop(); });
    }

    void WorkerLoop() {
        const HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        ISpVoice* voice = nullptr;
        if (SUCCEEDED(hrInit)) {
            CoCreateInstance(CLSID_SpVoice, nullptr, CLSCTX_ALL,
                             IID_ISpVoice, reinterpret_cast<void**>(&voice));
        }

        auto pumpMessages = []() {
            MSG msg = {};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        };

        for (;;) {
            CmdKind cmd = CmdKind::None;
            uint64_t seq = 0;
            std::wstring text;
            std::wstring hint;
            uintptr_t owner = 0;
            bool isSpeakingNow = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (shutdown) break;
                if (pendingCmd != CmdKind::None) {
                    cmd = pendingCmd;
                    pendingCmd = CmdKind::None;
                    seq = commandSeq;
                    text = std::move(pendingText);
                    hint = std::move(pendingHint);
                    owner = pendingOwner;
                }
                isSpeakingNow = speaking.load(std::memory_order_acquire);
            }

            if (cmd == CmdKind::None) {
                const DWORD waitMs = (voice && isSpeakingNow) ? 150 : INFINITE;
                if (wakeEvent) {
                    const DWORD res = MsgWaitForMultipleObjectsEx(
                        1, &wakeEvent, waitMs, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
                    if (res == WAIT_OBJECT_0 + 1) {
                        pumpMessages();
                    }
                } else {
                    Sleep(waitMs == INFINITE ? 150 : waitMs);
                }

                // Re-check status when speaking and timer woke up.
                if (voice && speaking.load(std::memory_order_acquire)) {
                    uint64_t statusSeq = 0;
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        if (shutdown || pendingCmd != CmdKind::None) continue;
                        statusSeq = commandSeq;
                    }
                    SPVOICESTATUS status = {};
                    if (SUCCEEDED(voice->GetStatus(&status, nullptr)) &&
                        status.dwRunningState == SPRS_DONE) {
                        std::lock_guard<std::mutex> lock(mutex);
                        if (commandSeq == statusSeq && pendingCmd == CmdKind::None) {
                            speaking.store(false, std::memory_order_release);
                            activeOwner.store(0, std::memory_order_release);
                        }
                    }
                }
                continue;
            }

            if (cmd == CmdKind::Stop) {
                if (voice) {
                    voice->Speak(L"", SPF_ASYNC | SPF_PURGEBEFORESPEAK, nullptr);
                }
                std::lock_guard<std::mutex> lock(mutex);
                if (commandSeq == seq && pendingCmd == CmdKind::None) {
                    speaking.store(false, std::memory_order_release);
                    activeOwner.store(0, std::memory_order_release);
                }
                pumpMessages();
                continue;
            }

            if (cmd == CmdKind::Speak) {
                if (!voice || text.empty()) {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (commandSeq == seq && pendingCmd == CmdKind::None) {
                        speaking.store(false, std::memory_order_release);
                        activeOwner.store(0, std::memory_order_release);
                    }
                    continue;
                }
                // Silence any prior utterance immediately before enumerating/switching SAPI voices.
                voice->Speak(L"", SPF_ASYNC | SPF_PURGEBEFORESPEAK, nullptr);
                TrySelectVoice(voice, PreferredSapiLangFilters(text, hint));
                const HRESULT hr = voice->Speak(
                    text.c_str(),
                    SPF_ASYNC | SPF_PURGEBEFORESPEAK | SPF_IS_NOT_XML,
                    nullptr);
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (commandSeq == seq && pendingCmd == CmdKind::None) {
                        if (SUCCEEDED(hr)) {
                            activeOwner.store(owner, std::memory_order_release);
                            speaking.store(true, std::memory_order_release);
                        } else {
                            speaking.store(false, std::memory_order_release);
                            activeOwner.store(0, std::memory_order_release);
                        }
                    }
                }
                pumpMessages();
                continue;
            }
        }

        if (voice) {
            voice->Speak(L"", SPF_ASYNC | SPF_PURGEBEFORESPEAK, nullptr);
            voice->Release();
        }
        speaking.store(false, std::memory_order_release);
        activeOwner.store(0, std::memory_order_release);
        if (SUCCEEDED(hrInit)) CoUninitialize();
    }
};

TranslationSpeechPlayer::TranslationSpeechPlayer() : impl_(new Impl()) {}

TranslationSpeechPlayer::~TranslationSpeechPlayer() {
    Shutdown();
    delete impl_;
    impl_ = nullptr;
}

void TranslationSpeechPlayer::Shutdown() {
    if (!impl_) return;
    std::jthread toJoin;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->shutdown && !impl_->worker.joinable()) return;
        impl_->shutdown = true;
        impl_->pendingCmd = Impl::CmdKind::Stop;
        ++impl_->commandSeq;
        impl_->speaking.store(false, std::memory_order_release);
        impl_->activeOwner.store(0, std::memory_order_release);
        toJoin = std::move(impl_->worker);
    }
    impl_->SignalWake();
    if (toJoin.joinable()) toJoin.join();
}

TranslationSpeechPlayer& TranslationSpeechPlayer::Shared() {
    static TranslationSpeechPlayer instance;
    return instance;
}

bool TranslationSpeechPlayer::ToggleSpeak(
    std::wstring_view text, std::wstring_view langHint, uintptr_t ownerTag) {
    if (!impl_) return false;
    const std::wstring clean = CleanTextForSpeech(text);
    if (clean.empty()) return false;

    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->shutdown) return false;
    if (impl_->speaking.load(std::memory_order_acquire) &&
        ownerTag != 0 &&
        impl_->activeOwner.load(std::memory_order_acquire) == ownerTag) {
        impl_->pendingCmd = Impl::CmdKind::Stop;
        ++impl_->commandSeq;
        impl_->speaking.store(false, std::memory_order_release);
        impl_->activeOwner.store(0, std::memory_order_release);
        impl_->SignalWake();
        return false;
    }
    impl_->EnsureWorkerLocked();
    impl_->pendingCmd = Impl::CmdKind::Speak;
    ++impl_->commandSeq;
    impl_->pendingText = clean;
    impl_->pendingHint = std::wstring(langHint);
    impl_->pendingOwner = ownerTag;
    impl_->activeOwner.store(ownerTag, std::memory_order_release);
    impl_->speaking.store(true, std::memory_order_release);
    impl_->SignalWake();
    return true;
}

void TranslationSpeechPlayer::Stop(uintptr_t ownerTag) {
    if (!impl_) return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (ownerTag != 0 &&
        impl_->activeOwner.load(std::memory_order_acquire) != ownerTag) {
        return;
    }
    impl_->speaking.store(false, std::memory_order_release);
    impl_->activeOwner.store(0, std::memory_order_release);
    ++impl_->commandSeq;
    if (!impl_->worker.joinable()) return;
    impl_->pendingCmd = Impl::CmdKind::Stop;
    impl_->SignalWake();
}

bool TranslationSpeechPlayer::IsSpeaking(uintptr_t ownerTag) const noexcept {
    if (!impl_ || !impl_->speaking.load(std::memory_order_acquire)) return false;
    if (ownerTag == 0) return true;
    return impl_->activeOwner.load(std::memory_order_acquire) == ownerTag;
}

} // namespace translation
