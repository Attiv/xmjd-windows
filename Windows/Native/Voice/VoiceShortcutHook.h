#pragma once

#include "VoiceShortcut.h"

#include <memory>

namespace xmjd::voice {

// Owned by the voice companion. The hook runs in its own message loop so
// audio, device I/O and UI Automation cannot delay the keyboard callback.
class VoiceShortcutHook {
public:
    VoiceShortcutHook();
    ~VoiceShortcutHook();
    bool start(HWND receiver, UINT message, unsigned generation, VoiceShortcut shortcut, bool hold, bool recording);
    std::optional<ShortcutDecision> next();
    void stop();

private:
    struct Thread;
    std::unique_ptr<Thread> thread_;
};
} // namespace xmjd::voice
