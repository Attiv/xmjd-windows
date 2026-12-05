#pragma once

#include <windows.h>
#include <optional>
#include <string>
#include <string_view>

namespace xmjd::voice {

struct EditSnapshot {
    HWND foreground = nullptr;
    HWND edit = nullptr;
    DWORD process = 0;
    DWORD thread = 0;
    DWORD selectionStart = 0;
    DWORD selectionEnd = 0;
    std::wstring text;
};

struct Target {
    bool canRecord = false;
    std::optional<EditSnapshot> edit;
};

enum class Delivery { Unchanged, Inserted, InsertedCaretUnknown, Unconfirmed };
Target captureTarget(bool captureEdit);
Delivery deliverToEdit(const EditSnapshot& original, std::wstring_view transcript);
std::optional<std::wstring> replacementText(const EditSnapshot& original, std::wstring_view transcript,
                                            bool multiline, std::size_t limit);

} // namespace xmjd::voice
