#pragma once

#include <windows.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace xmjd::voice {

struct AccessibleEdit;

enum class EditMethod { NativeEdit, AccessibleValue, BrowserPaste, WindowText, ScintillaPaste };

struct EditSnapshot {
    HWND foreground = nullptr;
    HWND edit = nullptr;
    DWORD process = 0;
    DWORD thread = 0;
    DWORD editProcess = 0;
    DWORD editThread = 0;
    DWORD selectionStart = 0;
    DWORD selectionEnd = 0;
    std::wstring text;
    EditMethod method = EditMethod::NativeEdit;
    DWORD_PTR document = 0;
    unsigned lineEnding = 0;
    std::shared_ptr<AccessibleEdit> accessible;
};

struct Target {
    bool canRecord = false;
    std::optional<EditSnapshot> edit;
};

enum class Delivery { Unchanged, Inserted, InsertedCaretUnknown, Unconfirmed, Partial, ClipboardOnly };
Target captureTarget(bool captureEdit);
bool accessibleTargetUnchanged(const EditSnapshot& original);
bool copyVoiceText(HWND owner, std::wstring_view text);
Delivery deliverToEdit(const EditSnapshot& original, std::wstring_view transcript, HWND clipboardOwner = nullptr);
std::optional<std::wstring> replacementText(const EditSnapshot& original, std::wstring_view transcript,
                                            bool multiline, std::size_t limit);

} // namespace xmjd::voice
