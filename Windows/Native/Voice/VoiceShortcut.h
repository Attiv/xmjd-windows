#pragma once

#include <windows.h>

#include <bitset>
#include <optional>
#include <string>
#include <string_view>

namespace xmjd::voice {

inline constexpr unsigned kLeftCtrl = 1u << 0, kRightCtrl = 1u << 1;
inline constexpr unsigned kLeftShift = 1u << 2, kRightShift = 1u << 3;
inline constexpr unsigned kLeftAlt = 1u << 4, kRightAlt = 1u << 5;
inline constexpr unsigned kEitherCtrl = 1u << 8, kEitherShift = 1u << 9, kEitherAlt = 1u << 10;

struct VoiceShortcut {
    unsigned modifiers = kEitherCtrl | kEitherAlt;
    unsigned key = 'V';
    bool operator==(const VoiceShortcut& other) const {
        return key == other.key && modifiers == other.modifiers;
    }
};

bool validShortcut(VoiceShortcut shortcut);
bool modifierOnly(VoiceShortcut shortcut);
std::optional<UINT> registerModifiers(VoiceShortcut shortcut);
std::wstring shortcutLabel(VoiceShortcut shortcut);
std::wstring encodeShortcut(VoiceShortcut shortcut);
std::optional<VoiceShortcut> decodeShortcut(std::wstring_view value);
bool shortcutHeld(VoiceShortcut shortcut);
unsigned sideKey(unsigned key, unsigned scan, bool extended);

enum class ShortcutAction : unsigned { None, Pressed, Released, Interrupted, Captured, Rejected, CancelCapture };
struct ShortcutDecision {
    ShortcutAction action = ShortcutAction::None;
    bool suppress = false;
    VoiceShortcut captured;
};

// One physical gesture recognizer, with no app/clipboard or audio operations.
class ShortcutKeys {
public:
    ShortcutKeys(VoiceShortcut shortcut, bool hold, bool recording)
        : shortcut_(shortcut), hold_(hold), recording_(recording) {}
    void seed(unsigned key);
    ShortcutDecision key(unsigned key, bool down, ULONGLONG now);
    ShortcutDecision tick(ULONGLONG now);
    ShortcutDecision interrupt();

private:
    bool otherKeysDown(unsigned key) const;
    VoiceShortcut shortcut_;
    bool hold_;
    bool recording_;
    std::bitset<256> down_;
    unsigned modifiers_ = 0;
    unsigned pendingModifier_ = 0;
    unsigned swallowed_ = 0;
    ULONGLONG pressedAt_ = 0;
    bool active_ = false;
    bool captured_ = false;
};
} // namespace xmjd::voice
