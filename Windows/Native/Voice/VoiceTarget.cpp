#include "VoiceTarget.h"

#include <ole2.h>
#include <UIAutomation.h>
#include <wrl/client.h>

#include <algorithm>
#include <utility>

namespace xmjd::voice {
namespace {
using Microsoft::WRL::ComPtr;
constexpr std::size_t kMaxFieldUnits = 64000;
constexpr UINT kMessageMs = 110;

struct Focus {
    HWND foreground = nullptr;
    HWND edit = nullptr;
    DWORD process = 0;
    DWORD thread = 0;
};

Focus currentFocus() {
    Focus focus;
    focus.foreground = GetForegroundWindow();
    if (!focus.foreground) return {};
    focus.thread = GetWindowThreadProcessId(focus.foreground, &focus.process);
    GUITHREADINFO thread{};
    thread.cbSize = sizeof(thread);
    if (!focus.thread || !GetGUIThreadInfo(focus.thread, &thread) || !thread.hwndFocus ||
        (thread.flags & (GUI_INMENUMODE | GUI_INMOVESIZE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE))) return {};
    DWORD process = 0;
    if (GetWindowThreadProcessId(thread.hwndFocus, &process) != focus.thread || process != focus.process) return {};
    focus.edit = thread.hwndFocus;
    return focus;
}

bool sameFocus(const Focus& focus, const EditSnapshot& snapshot) {
    return focus.foreground == snapshot.foreground && focus.edit == snapshot.edit &&
           focus.process == snapshot.process && focus.thread == snapshot.thread;
}

bool nativeEdit(HWND window) {
    wchar_t actual[24]{};
    wchar_t real[24]{};
    return window && IsWindowUnicode(window) &&
        GetClassNameW(window, actual, ARRAYSIZE(actual)) && RealGetWindowClassW(window, real, ARRAYSIZE(real)) &&
        _wcsicmp(actual, L"Edit") == 0 && _wcsicmp(real, L"Edit") == 0;
}

bool send(HWND window, UINT message, WPARAM w, LPARAM l, DWORD_PTR& result) {
    return SendMessageTimeoutW(window, message, w, l, SMTO_ABORTIFHUNG | SMTO_BLOCK | SMTO_ERRORONEXIT,
        kMessageMs, &result) != 0;
}

bool nonPasswordFocus(const Focus& focus) {
    if (nativeEdit(focus.edit)) {
        DWORD_PTR mask = 0;
        return !(GetWindowLongPtrW(focus.edit, GWL_STYLE) & ES_PASSWORD) &&
            send(focus.edit, EM_GETPASSWORDCHAR, 0, 0, mask) && !mask;
    }
    ComPtr<IUIAutomation2> automation;
    if (FAILED(CoCreateInstance(__uuidof(CUIAutomation8), nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(automation.GetAddressOf())))) return false;
    if (FAILED(automation->put_ConnectionTimeout(160)) || FAILED(automation->put_TransactionTimeout(160))) return false;
    ComPtr<IUIAutomationElement> element;
    int process = 0;
    BOOL focused = FALSE;
    if (FAILED(automation->GetFocusedElement(element.GetAddressOf())) || !element ||
        FAILED(element->get_CurrentProcessId(&process)) || DWORD(process) != focus.process ||
        FAILED(element->get_CurrentHasKeyboardFocus(&focused)) || !focused) return false;
    VARIANT property;
    VariantInit(&property);
    const auto status = element->GetCurrentPropertyValueEx(UIA_IsPasswordPropertyId, TRUE, &property);
    const bool safe = SUCCEEDED(status) && property.vt == VT_BOOL && property.boolVal == VARIANT_FALSE;
    VariantClear(&property);
    return safe;
}

bool standardEdit(HWND window) {
    return nativeEdit(window) && IsWindowEnabled(window) && IsWindowVisible(window) &&
        !(GetWindowLongPtrW(window, GWL_STYLE) &
            (ES_PASSWORD | ES_READONLY | ES_UPPERCASE | ES_LOWERCASE | ES_NUMBER | ES_OEMCONVERT));
}

std::optional<EditSnapshot> readEdit(const Focus& focus) {
    if (!standardEdit(focus.edit)) return {};
    DWORD_PTR units = 0;
    if (!send(focus.edit, WM_GETTEXTLENGTH, 0, 0, units) || units > kMaxFieldUnits) return {};
    std::wstring text(units + 1, L'\0');
    DWORD_PTR written = 0;
    if (!send(focus.edit, WM_GETTEXT, text.size(), reinterpret_cast<LPARAM>(text.data()), written) ||
        written != units) return {};
    text.resize(written);
    // Our text cap is below 65535 UTF-16 units, so the packed result avoids
    // passing two output pointers across processes.
    DWORD_PTR packed = 0;
    if (!send(focus.edit, EM_GETSEL, 0, 0, packed) || packed == static_cast<DWORD_PTR>(-1)) return {};
    const auto start = LOWORD(packed), end = HIWORD(packed);
    if (start > end || end > text.size()) return {};
    return EditSnapshot{focus.foreground, focus.edit, focus.process, focus.thread, start, end, std::move(text)};
}

bool sameContent(const EditSnapshot& a, const EditSnapshot& b) {
    return a.selectionStart == b.selectionStart && a.selectionEnd == b.selectionEnd && a.text == b.text;
}
} // namespace

Target captureTarget(bool captureEdit) {
    const auto focus = currentFocus();
    if (!focus.edit || focus.process == GetCurrentProcessId() || !nonPasswordFocus(focus))
        return {};
    const auto rechecked = currentFocus();
    if (rechecked.foreground != focus.foreground || rechecked.edit != focus.edit ||
        rechecked.process != focus.process || rechecked.thread != focus.thread) return {};
    return {true, captureEdit ? readEdit(focus) : std::nullopt};
}

std::optional<std::wstring> replacementText(const EditSnapshot& original, std::wstring_view transcript,
                                            bool multiline, std::size_t limit) {
    if (transcript.empty() || transcript.size() > kMaxFieldUnits || transcript.find(L'\0') != std::wstring_view::npos ||
        original.selectionStart > original.selectionEnd || original.selectionEnd > original.text.size() ||
        (!multiline && transcript.find_first_of(L"\r\n") != std::wstring_view::npos)) return {};
    const auto unselected = original.text.size() - (original.selectionEnd - original.selectionStart);
    if (unselected + transcript.size() > std::min(limit, kMaxFieldUnits)) return {};
    auto expected = original.text;
    expected.replace(original.selectionStart, original.selectionEnd - original.selectionStart, transcript);
    return expected;
}

Delivery deliverToEdit(const EditSnapshot& original, std::wstring_view transcript) {
    if (!original.edit) return Delivery::Unchanged;
    auto focus = currentFocus();
    if (!sameFocus(focus, original) || !nonPasswordFocus(focus)) return Delivery::Unchanged;
    focus = currentFocus();
    if (!sameFocus(focus, original)) return Delivery::Unchanged;
    const auto current = readEdit(focus);
    if (!current || !sameContent(original, *current)) return Delivery::Unchanged;
    DWORD_PTR limit = 0;
    if (!send(focus.edit, EM_GETLIMITTEXT, 0, 0, limit)) return Delivery::Unchanged;
    const bool multiline = (GetWindowLongPtrW(focus.edit, GWL_STYLE) & ES_MULTILINE) != 0;
    const auto expected = replacementText(original, transcript, multiline, limit);
    if (!expected || !sameFocus(currentFocus(), original) || !standardEdit(focus.edit)) return Delivery::Unchanged;
    const std::wstring insertion(transcript);
    DWORD_PTR result = 0;
    if (!send(focus.edit, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(insertion.c_str()), result))
        return Delivery::Unconfirmed; // a timed-out write must never be retried
    const auto after = readEdit(focus);
    if (!after || after->text != *expected) return Delivery::Unconfirmed;
    const auto caret = original.selectionStart + transcript.size();
    return after->selectionStart == caret && after->selectionEnd == caret
        ? Delivery::Inserted : Delivery::InsertedCaretUnknown;
}
} // namespace xmjd::voice
