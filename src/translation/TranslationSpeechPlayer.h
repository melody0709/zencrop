#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace translation {

// Lightweight Windows SAPI (ISpVoice) asynchronous TTS player.
// Runs on a lazy STA worker thread so UI threads never block on COM/audio init.
// Zero external dependencies; automatically selects a matching system voice
// (Chinese / English / Japanese / Korean) when installed.
class TranslationSpeechPlayer {
public:
    static TranslationSpeechPlayer& Shared();

    // Toggles playback for `(ownerTag, text)`. If the same owner is already
    // actively speaking, stops playback and returns false. Otherwise starts
    // speaking `text` asynchronously and returns true.
    bool ToggleSpeak(std::wstring_view text, std::wstring_view langHint, uintptr_t ownerTag);

    // Stops any active playback owned by `ownerTag` (0 stops unconditionally).
    void Stop(uintptr_t ownerTag = 0);

    // Explicit shutdown before process exit (joins the STA worker outside CRT atexit).
    void Shutdown();

    bool IsSpeaking(uintptr_t ownerTag = 0) const noexcept;

private:
    TranslationSpeechPlayer();
    ~TranslationSpeechPlayer();

    TranslationSpeechPlayer(const TranslationSpeechPlayer&) = delete;
    TranslationSpeechPlayer& operator=(const TranslationSpeechPlayer&) = delete;

    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace translation
