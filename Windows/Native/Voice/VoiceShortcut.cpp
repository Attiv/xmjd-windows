#include "VoiceShortcut.h"

namespace xmjd::voice {
namespace {
struct Modifier {
    unsigned key, bit;
    const wchar_t* name;
};
constexpr Modifier kSides[] = {
    {VK_LCONTROL, kLeftCtrl, L"左 Ctrl"}, {VK_RCONTROL, kRightCtrl, L"右 Ctrl"},
    {VK_LSHIFT, kLeftShift, L"左 Shift"}, {VK_RSHIFT, kRightShift, L"右 Shift"},
    {VK_LMENU, kLeftAlt, L"左 Alt"}, {VK_RMENU, kRightAlt, L"右 Alt"},
};
constexpr unsigned kPhysical = kLeftCtrl | kRightCtrl | kLeftShift | kRightShift | kLeftAlt | kRightAlt;
constexpr unsigned kGeneric = kEitherCtrl | kEitherShift | kEitherAlt;
constexpr unsigned kCtrl = kLeftCtrl | kRightCtrl, kShift = kLeftShift | kRightShift, kAlt = kLeftAlt | kRightAlt;
constexpr unsigned kLeftWin = 1u << 6, kRightWin = 1u << 7;
constexpr ULONGLONG kModifierHoldDelayMs = 180;
constexpr VoiceShortcut kLegacyShortcuts[] = {
    {}, {kEitherCtrl | kEitherAlt, VK_SPACE}, {kEitherCtrl | kEitherShift, VK_F9},
};

unsigned modifierBit(unsigned key) {
    for (const auto& side : kSides) if (side.key == key) return side.bit;
    if (key == VK_LWIN) return kLeftWin;
    if (key == VK_RWIN) return kRightWin;
    return 0;
}

bool functionKey(unsigned key) { return key >= VK_F1 && key <= VK_F24 && key != VK_F12; }
bool normalKey(unsigned key) {
    return functionKey(key) || (key >= '0' && key <= '9') || (key >= 'A' && key <= 'Z') ||
        (key >= VK_NUMPAD0 && key <= VK_DIVIDE) || key == VK_SPACE || key == VK_RETURN ||
        key == VK_INSERT || (key >= VK_PRIOR && key <= VK_DOWN) ||
        (key >= VK_OEM_1 && key <= VK_OEM_3) || (key >= VK_OEM_4 && key <= VK_OEM_8) ||
        key == VK_OEM_102;
}

bool groupsMatch(unsigned actual, unsigned wanted, bool exact) {
    if (exact && (actual & ~kPhysical)) return false;
    const auto group = [=](unsigned bits, unsigned either) {
        const unsigned held = actual & bits;
        if (wanted & either) return held != 0;
        return exact ? held == (wanted & bits) : (held & wanted) == (wanted & bits);
    };
    return group(kCtrl, kEitherCtrl) && group(kShift, kEitherShift) && group(kAlt, kEitherAlt);
}

bool pressed(unsigned key) { return (GetAsyncKeyState(static_cast<int>(key)) & 0x8000) != 0; }

std::wstring keyLabel(unsigned key) {
    for (const auto& side : kSides) if (side.key == key) return side.name;
    if ((key >= 'A' && key <= 'Z') || (key >= '0' && key <= '9')) return std::wstring(1, wchar_t(key));
    if (functionKey(key)) return L"F" + std::to_wstring(key - VK_F1 + 1);
    if (key >= VK_NUMPAD0 && key <= VK_NUMPAD9) return L"小键盘 " + std::to_wstring(key - VK_NUMPAD0);
    if (key == VK_SPACE) return L"Space";
    const auto scan = MapVirtualKeyW(key, MAPVK_VK_TO_VSC_EX);
    wchar_t name[64]{};
    if (scan && GetKeyNameTextW((scan & 0xff) << 16 | ((scan >> 8) != 0 ? 1L << 24 : 0), name, ARRAYSIZE(name)))
        return name;
    return L"VK " + std::to_wstring(key);
}

std::optional<unsigned> number(std::wstring_view text, unsigned limit) {
    if (text.empty() || text.size() > 4) return {};
    unsigned result = 0;
    for (const auto c : text) {
        if (c < L'0' || c > L'9') return {};
        result = result * 10 + (c - L'0');
    }
    if (result > limit) return {};
    return result;
}
} // namespace

unsigned sideKey(unsigned key, unsigned scan, bool extended) {
    if (key == VK_CONTROL) return extended ? VK_RCONTROL : VK_LCONTROL;
    if (key == VK_MENU) return extended ? VK_RMENU : VK_LMENU;
    if (key == VK_SHIFT) return scan == 0x36 ? VK_RSHIFT : VK_LSHIFT;
    return key;
}

bool modifierOnly(VoiceShortcut shortcut) { return (modifierBit(shortcut.key) & kPhysical) != 0; }

bool validShortcut(VoiceShortcut shortcut) {
    const auto mask = shortcut.modifiers;
    if (modifierOnly(shortcut)) return mask == 0;
    return normalKey(shortcut.key) && (mask || functionKey(shortcut.key)) &&
        !(mask & ~(kPhysical | kGeneric)) &&
        (!(mask & kEitherCtrl) || !(mask & kCtrl)) &&
        (!(mask & kEitherShift) || !(mask & kShift)) &&
        (!(mask & kEitherAlt) || !(mask & kAlt));
}

std::optional<UINT> registerModifiers(VoiceShortcut shortcut) {
    if (!validShortcut(shortcut) || modifierOnly(shortcut) || (shortcut.modifiers & kPhysical)) return {};
    const auto wanted = shortcut.modifiers;
    return (wanted & kEitherCtrl ? MOD_CONTROL : 0u) | (wanted & kEitherShift ? MOD_SHIFT : 0u) |
        (wanted & kEitherAlt ? MOD_ALT : 0u);
}

std::wstring shortcutLabel(VoiceShortcut shortcut) {
    std::wstring label;
    const auto append = [&](std::wstring_view name) {
        if (!label.empty()) label += L" + ";
        label += name;
    };
    if (shortcut.modifiers & kEitherCtrl) append(L"Ctrl");
    if (shortcut.modifiers & kEitherShift) append(L"Shift");
    if (shortcut.modifiers & kEitherAlt) append(L"Alt");
    for (const auto& side : kSides) if (shortcut.modifiers & side.bit) append(side.name);
    append(keyLabel(shortcut.key));
    return label;
}

std::wstring encodeShortcut(VoiceShortcut shortcut) {
    for (unsigned i = 0; i < ARRAYSIZE(kLegacyShortcuts); ++i)
        if (shortcut == kLegacyShortcuts[i]) return std::to_wstring(i);
    return std::to_wstring(shortcut.modifiers) + L":" + std::to_wstring(shortcut.key);
}

std::optional<VoiceShortcut> decodeShortcut(std::wstring_view value) {
    // Versions 0.1.5+33/34 stored an index into the three preset shortcuts.
    if (value.size() == 1 && value[0] >= L'0' && value[0] <= L'2') return kLegacyShortcuts[value[0] - L'0'];
    const auto colon = value.find(L':');
    if (colon == value.npos) return {};
    const auto mask = number(value.substr(0, colon), kPhysical | kGeneric);
    const auto key = number(value.substr(colon + 1), 255);
    if (!mask || !key || !validShortcut({*mask, *key})) return {};
    return VoiceShortcut{*mask, *key};
}

bool shortcutHeld(VoiceShortcut shortcut) {
    if (!pressed(shortcut.key)) return false;
    unsigned bits = 0;
    for (const auto& side : kSides) if (pressed(side.key)) bits |= side.bit;
    return groupsMatch(bits, shortcut.modifiers, false);
}

void ShortcutKeys::seed(unsigned key) {
    if (key >= down_.size()) return;
    down_.set(key);
    modifiers_ |= modifierBit(key);
}

bool ShortcutKeys::otherKeysDown(unsigned key) const {
    return down_.count() > (down_[key] ? 1u : 0u);
}

ShortcutDecision ShortcutKeys::key(unsigned key, bool down, ULONGLONG now) {
    if (!key || key >= down_.size()) return {};
    const auto bit = modifierBit(key);
    const bool repeated = down_[key];
    const bool alone = !otherKeysDown(key);
    down_.set(key, down);
    if (down) modifiers_ |= bit;
    else modifiers_ &= ~bit;

    ShortcutDecision result;
    if (swallowed_ == key) {
        result.suppress = true;
        if (!down) swallowed_ = 0;
    }
    if (recording_) {
        if (captured_) return result;
        if (bit) {
            if (down && !repeated) pendingModifier_ = alone && (bit & kPhysical) ? key : 0;
            if (!down && pendingModifier_ == key) {
                pendingModifier_ = 0;
                captured_ = true;
                return {ShortcutAction::Captured, false, {0, key}};
            }
            return result;
        }
        if (!down) return result;
        pendingModifier_ = 0;
        swallowed_ = key;
        const VoiceShortcut candidate{modifiers_, key};
        if (key == VK_ESCAPE) {
            captured_ = true;
            return {ShortcutAction::CancelCapture, true, {}};
        }
        if (repeated) return {ShortcutAction::None, true, {}};
        if (!validShortcut(candidate)) return {ShortcutAction::Rejected, true, {}};
        captured_ = true;
        return {ShortcutAction::Captured, true, candidate};
    }

    if (modifierOnly(shortcut_)) {
        if (down && key != shortcut_.key) return interrupt();
        if (key != shortcut_.key) return {};
        if (down && !repeated && alone) {
            pendingModifier_ = key;
            pressedAt_ = now;
        } else if (!down && pendingModifier_) {
            pendingModifier_ = 0;
            if (!hold_) return {ShortcutAction::Pressed, false, {}};
            if (active_) {
                active_ = false;
                return {ShortcutAction::Released, false, {}};
            }
        }
        return {};
    }

    if (active_ && (!down_[shortcut_.key] || !groupsMatch(modifiers_, shortcut_.modifiers, false))) {
        active_ = false;
        result.action = ShortcutAction::Released;
    }
    if (down && !repeated && key == shortcut_.key && groupsMatch(modifiers_, shortcut_.modifiers, true)) {
        swallowed_ = key;
        active_ = hold_;
        return {ShortcutAction::Pressed, true, {}};
    }
    return result;
}

ShortcutDecision ShortcutKeys::tick(ULONGLONG now) {
    if (!recording_ && hold_ && pendingModifier_ && !active_ && now - pressedAt_ >= kModifierHoldDelayMs) {
        active_ = true;
        return {ShortcutAction::Pressed, false, {}};
    }
    return {};
}

ShortcutDecision ShortcutKeys::interrupt() {
    if (!pendingModifier_) return {};
    pendingModifier_ = 0;
    if (!active_) return {};
    active_ = false;
    return {ShortcutAction::Interrupted, false, {}};
}
} // namespace xmjd::voice
