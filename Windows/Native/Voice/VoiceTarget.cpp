#include "VoiceTarget.h"

#include <ole2.h>
#include <UIAutomation.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstring>
#include <utility>

namespace xmjd::voice {
using Microsoft::WRL::ComPtr;
struct AccessibleEdit {
    ComPtr<IUIAutomation2> automation;
    ComPtr<IUIAutomationElement> element;
};

namespace {
constexpr std::size_t kMaxFieldUnits = 64000;
constexpr UINT kMessageMs = 110;
constexpr std::size_t kMaxWindowTextUnits = 512;

struct Focus {
    HWND foreground = nullptr;
    HWND edit = nullptr;
    DWORD process = 0;
    DWORD thread = 0;
    DWORD editProcess = 0;
    DWORD editThread = 0;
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
    focus.editThread = GetWindowThreadProcessId(thread.hwndFocus, &focus.editProcess);
    if (!focus.editThread || GetAncestor(thread.hwndFocus, GA_ROOT) != focus.foreground) return {};
    focus.edit = thread.hwndFocus;
    return focus;
}

EditSnapshot identity(const Focus& focus) {
    EditSnapshot snapshot;
    snapshot.foreground = focus.foreground;
    snapshot.edit = focus.edit;
    snapshot.process = focus.process;
    snapshot.thread = focus.thread;
    snapshot.editProcess = focus.editProcess;
    snapshot.editThread = focus.editThread;
    return snapshot;
}

bool sameFocus(const Focus& focus, const EditSnapshot& snapshot) {
    return focus.foreground == snapshot.foreground && focus.edit == snapshot.edit &&
           focus.process == snapshot.process && focus.thread == snapshot.thread &&
           focus.editProcess == snapshot.editProcess && focus.editThread == snapshot.editThread;
}

enum class NativeEdit { None, Standard, Rich };

NativeEdit nativeEdit(HWND window) {
    wchar_t actual[32]{};
    wchar_t real[32]{};
    if (!window || !IsWindowUnicode(window) || !GetClassNameW(window, actual, ARRAYSIZE(actual)) ||
        !RealGetWindowClassW(window, real, ARRAYSIZE(real))) return NativeEdit::None;
    if (_wcsicmp(actual, L"Edit") == 0 && _wcsicmp(real, L"Edit") == 0)
        return NativeEdit::Standard;
    for (const auto* name : {L"RichEdit20W", L"RichEdit50W", L"RichEditD2DPT"})
        if (_wcsicmp(actual, name) == 0) return NativeEdit::Rich;
    return NativeEdit::None;
}

bool send(HWND window, UINT message, WPARAM w, LPARAM l, DWORD_PTR& result) {
    return SendMessageTimeoutW(window, message, w, l, SMTO_ABORTIFHUNG | SMTO_BLOCK | SMTO_ERRORONEXIT,
        kMessageMs, &result) != 0;
}

std::optional<DWORD> writeClipboard(HWND owner, std::wstring_view text) {
    if (!owner || text.empty() || !OpenClipboard(owner)) return {};
    const auto size = (text.size() + 1) * sizeof(wchar_t);
    const auto data = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, size);
    bool placed = false;
    if (data) {
        if (auto* bytes = GlobalLock(data)) {
            std::memcpy(bytes, text.data(), text.size() * sizeof(wchar_t));
            GlobalUnlock(data);
            placed = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, data) != nullptr;
        }
        if (!placed) GlobalFree(data);
    }
    CloseClipboard();
    if (!placed || GetClipboardOwner() != owner) return {};
    return GetClipboardSequenceNumber();
}

bool nativeNonPassword(HWND edit) {
    DWORD_PTR mask = 0;
    return !(GetWindowLongPtrW(edit, GWL_STYLE) & ES_PASSWORD) &&
        send(edit, EM_GETPASSWORDCHAR, 0, 0, mask) && !mask;
}

bool notepad4Document(const Focus& focus) {
    // Notepad4's main Scintilla document has no UIA editor or password
    // property on Windows. Accept that precise document (not every custom
    // control or other dialog). Selection and content are checked separately.
    if (focus.process != focus.editProcess || focus.thread != focus.editThread ||
        !IsWindowUnicode(focus.edit) || !IsWindowEnabled(focus.edit) || !IsWindowVisible(focus.edit)) return false;
    wchar_t top[24]{}, edit[24]{};
    if (!GetClassNameW(focus.foreground, top, ARRAYSIZE(top)) || wcscmp(top, L"Notepad4") != 0 ||
        !RealGetWindowClassW(focus.edit, edit, ARRAYSIZE(edit)) || wcscmp(edit, L"Scintilla") != 0) return false;
    constexpr UINT kScintillaGetFocus = 2381;
    DWORD_PTR focused = 0;
    return send(focus.edit, kScintillaGetFocus, 0, 0, focused) && focused == TRUE;
}

EditMethod windowMethod(const Focus& focus) {
    wchar_t name[32]{};
    if (focus.edit != focus.foreground || !GetClassNameW(focus.edit, name, ARRAYSIZE(name)) ||
        wcscmp(name, L"Chrome_WidgetWin_1") != 0) return EditMethod::AccessibleValue;
    // Browsers implement APPCOMMAND_PASTE. An Electron widget can share the
    // same class but ignore that command, so use its window text input instead.
    const auto process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, focus.process);
    if (!process) return EditMethod::AccessibleValue;
    wchar_t path[MAX_PATH]{};
    DWORD length = ARRAYSIZE(path);
    const auto read = QueryFullProcessImageNameW(process, 0, path, &length);
    CloseHandle(process);
    if (!read) return EditMethod::AccessibleValue;
    const auto slash = std::wstring_view(path, length).find_last_of(L"\\/");
    const auto executable = path + (slash == std::wstring_view::npos ? 0 : slash + 1);
    return _wcsicmp(executable, L"chrome.exe") == 0 || _wcsicmp(executable, L"msedge.exe") == 0
        ? EditMethod::BrowserPaste : EditMethod::WindowText;
}

ComPtr<IUIAutomation2> createAutomation() {
    ComPtr<IUIAutomation2> automation;
    if (FAILED(CoCreateInstance(__uuidof(CUIAutomation8), nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(automation.GetAddressOf())))) return {};
    if (FAILED(automation->put_ConnectionTimeout(250)) || FAILED(automation->put_TransactionTimeout(250))) return {};
    return automation;
}

bool belongsToFocus(IUIAutomation2* automation, IUIAutomationElement* element, const Focus& focus) {
    int process = 0;
    UIA_HWND window = nullptr;
    if (FAILED(element->get_CurrentProcessId(&process)) ||
        FAILED(element->get_CurrentNativeWindowHandle(&window))) return false;
    if (window) return GetAncestor(static_cast<HWND>(window), GA_ROOT) == focus.foreground;
    if (DWORD(process) == focus.editProcess || DWORD(process) == focus.process) return true;
    // Hosted accessibility trees can be owned by a separate renderer process.
    // Require a real HWND ancestor in the foreground tree in that case.
    ComPtr<IUIAutomationTreeWalker> walker;
    if (FAILED(automation->get_RawViewWalker(walker.GetAddressOf())) || !walker) return false;
    ComPtr<IUIAutomationElement> node(element);
    for (int depth = 0; depth < 8; ++depth) {
        ComPtr<IUIAutomationElement> parent;
        if (FAILED(walker->GetParentElement(node.Get(), parent.GetAddressOf())) || !parent ||
            FAILED(parent->get_CurrentNativeWindowHandle(&window))) break;
        if (window) return GetAncestor(static_cast<HWND>(window), GA_ROOT) == focus.foreground;
        node = std::move(parent);
    }
    return false;
}

bool explicitNonPassword(IUIAutomationElement* element) {
    VARIANT property;
    VariantInit(&property);
    const auto status = element->GetCurrentPropertyValueEx(UIA_IsPasswordPropertyId, TRUE, &property);
    const bool safe = SUCCEEDED(status) && property.vt == VT_BOOL && property.boolVal == VARIANT_FALSE;
    VariantClear(&property);
    return safe;
}

struct AccessibleFocus {
    ComPtr<IUIAutomationElement> element;
    bool editor = false;
    bool unresolved = false;
};

bool editorRole(IUIAutomationElement* element, CONTROLTYPEID type) {
    if (type == UIA_EditControlTypeId) return true;
    if (type != UIA_DocumentControlTypeId && type != UIA_CustomControlTypeId) return false;
    BSTR role = nullptr;
    const auto status = element->get_CurrentAriaRole(&role);
    const bool editable = status == S_OK && role && (_wcsicmp(role, L"textbox") == 0 || _wcsicmp(role, L"searchbox") == 0);
    SysFreeString(role);
    return editable;
}

AccessibleFocus focusedAccessible(IUIAutomation2* automation, const Focus& focus) {
    ComPtr<IUIAutomationElement> element;
    if (FAILED(automation->GetFocusedElement(element.GetAddressOf())) || !element ||
        !belongsToFocus(automation, element.Get(), focus)) return {{}, false, true};
    CONTROLTYPEID type = 0;
    BOOL focused = FALSE;
    if (FAILED(element->get_CurrentControlType(&type)) ||
        FAILED(element->get_CurrentHasKeyboardFocus(&focused))) return {};
    if (editorRole(element.Get(), type)) {
        if (!explicitNonPassword(element.Get())) return {};
        return {std::move(element), true, false};
    }
    // Some providers return the focused line or span inside a rich editor.
    // Resolve its owner rather than discarding the editable target.
    if (type == UIA_TextControlTypeId || type == UIA_GroupControlTypeId || type == UIA_CustomControlTypeId) {
        ComPtr<IUIAutomationTreeWalker> walker;
        if (SUCCEEDED(automation->get_RawViewWalker(walker.GetAddressOf())) && walker) {
            auto child = element;
            for (int depth = 0; depth < 5; ++depth) {
                ComPtr<IUIAutomationElement> parent;
                CONTROLTYPEID kind = 0;
                if (FAILED(walker->GetParentElement(child.Get(), parent.GetAddressOf())) || !parent ||
                    FAILED(parent->get_CurrentControlType(&kind)) || kind == UIA_WindowControlTypeId ||
                    kind == UIA_PaneControlTypeId) break;
                if (editorRole(parent.Get(), kind)) {
                    if (!belongsToFocus(automation, parent.Get(), focus) || !explicitNonPassword(parent.Get())) return {};
                    return {std::move(parent), true, false};
                }
                child = std::move(parent);
            }
        }
    }
    // A top-level accessibility proxy can report IsPassword=false even while
    // its underlying web field is a password. Do not treat a proxy as a field.
    if (type == UIA_PaneControlTypeId || type == UIA_DocumentControlTypeId || type == UIA_WindowControlTypeId)
        return {{}, false, true};
    if (!focused) return {{}, false, true};
    if (!explicitNonPassword(element.Get())) return {};
    return {std::move(element), false, false};
}

BOOL CALLBACK findWebViewport(HWND window, LPARAM data) {
    wchar_t name[40]{};
    if (GetClassNameW(window, name, ARRAYSIZE(name)) &&
        _wcsicmp(name, L"Chrome_RenderWidgetHostHWND") == 0 && IsWindowVisible(window)) {
        *reinterpret_cast<HWND*>(data) = window;
        return FALSE;
    }
    return TRUE;
}

AccessibleFocus resolveAccessible(IUIAutomation2* automation, const Focus& focus) {
    auto target = focusedAccessible(automation, focus);
    if (!target.unresolved) return target;
    HWND viewport = nullptr;
    EnumChildWindows(focus.foreground, findWebViewport, reinterpret_cast<LPARAM>(&viewport));
    // Query the provider itself to wake a lazily initialized AX tree.
    ComPtr<IUIAutomationElement> root;
    if (FAILED(automation->ElementFromHandle(viewport ? viewport : focus.edit, root.GetAddressOf())) || !root)
        return target;
    const auto original = identity(focus);
    for (int i = 0; i < 3 && target.unresolved; ++i) {
        if (!sameFocus(currentFocus(), original)) return {};
        target = focusedAccessible(automation, focus);
        if (target.unresolved && i < 2) Sleep(40);
    }
    if (!target.unresolved) return target;
    // Some hosted providers expose keyboard focus through the viewport tree
    // while the desktop-level UIA focus API still returns the outer host.
    VARIANT property{};
    property.vt = VT_BOOL;
    property.boolVal = VARIANT_TRUE;
    ComPtr<IUIAutomationCondition> keyboardFocus, editType, condition;
    if (FAILED(automation->CreatePropertyCondition(UIA_HasKeyboardFocusPropertyId, property,
        keyboardFocus.GetAddressOf()))) return {};
    property.vt = VT_I4;
    property.lVal = UIA_EditControlTypeId;
    if (FAILED(automation->CreatePropertyCondition(UIA_ControlTypePropertyId, property, editType.GetAddressOf())) ||
        FAILED(automation->CreateAndCondition(keyboardFocus.Get(), editType.Get(), condition.GetAddressOf()))) return {};
    ComPtr<IUIAutomationElement> element;
    BOOL focused = FALSE;
    if (FAILED(root->FindFirst(TreeScope_Subtree, condition.Get(), element.GetAddressOf())) || !element ||
        FAILED(element->get_CurrentHasKeyboardFocus(&focused)) || !focused ||
        !belongsToFocus(automation, element.Get(), focus) || !explicitNonPassword(element.Get())) return {};
    return {std::move(element), true, false};
}

ComPtr<IUIAutomationValuePattern> writableValue(IUIAutomationElement* element) {
    BOOL enabled = FALSE, readOnly = TRUE;
    ComPtr<IUIAutomationValuePattern> value;
    if (FAILED(element->get_CurrentIsEnabled(&enabled)) || !enabled ||
        FAILED(element->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(value.GetAddressOf()))) ||
        !value || FAILED(value->get_CurrentIsReadOnly(&readOnly)) || readOnly) return {};
    return value;
}

std::optional<std::wstring> readValue(IUIAutomationValuePattern* value) {
    BSTR raw = nullptr;
    const auto status = value->get_CurrentValue(&raw);
    const auto length = SysStringLen(raw);
    std::optional<std::wstring> text;
    if (status == S_OK && length <= kMaxFieldUnits) text.emplace(raw ? raw : L"", length);
    SysFreeString(raw);
    return text;
}

bool plainTextBox(IUIAutomationElement* element) {
    // These class names describe framework text boxes, not rich document editors.
    BSTR framework = nullptr, name = nullptr;
    const bool plain = SUCCEEDED(element->get_CurrentFrameworkId(&framework)) && framework &&
        (wcscmp(framework, L"WPF") == 0 || wcscmp(framework, L"XAML") == 0) &&
        SUCCEEDED(element->get_CurrentClassName(&name)) && name && wcscmp(name, L"TextBox") == 0;
    SysFreeString(name);
    SysFreeString(framework);
    return plain;
}

std::optional<std::wstring> textFromRange(IUIAutomationTextRange* range) {
    BSTR raw = nullptr;
    const auto status = range->GetText(static_cast<int>(kMaxFieldUnits + 1), &raw);
    const auto length = SysStringLen(raw);
    std::optional<std::wstring> result;
    if (status == S_OK && length <= kMaxFieldUnits) result.emplace(raw ? raw : L"", length);
    SysFreeString(raw);
    return result;
}

bool readAccessibleSelection(IUIAutomationElement* element, EditSnapshot& snapshot, bool readDocument) {
    ComPtr<IUIAutomationTextPattern> pattern;
    ComPtr<IUIAutomationTextRangeArray> ranges;
    ComPtr<IUIAutomationTextRange> selection, document;
    int count = 0;
    if (FAILED(element->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(pattern.GetAddressOf()))) || !pattern ||
        FAILED(pattern->GetSelection(ranges.GetAddressOf())) || !ranges ||
        FAILED(ranges->get_Length(&count)) || count < 0 || count > 1 ||
        FAILED(pattern->get_DocumentRange(document.GetAddressOf())) || !document) return false;
    if (count == 1) {
        if (FAILED(ranges->GetElement(0, selection.GetAddressOf())) || !selection) return false;
    } else {
        ComPtr<IUIAutomationTextPattern2> pattern2;
        BOOL active = FALSE;
        if (FAILED(element->GetCurrentPatternAs(UIA_TextPattern2Id, IID_PPV_ARGS(pattern2.GetAddressOf()))) || !pattern2 ||
            FAILED(pattern2->GetCaretRange(&active, selection.GetAddressOf())) || !active || !selection) return false;
    }
    if (readDocument) {
        BOOL enabled = FALSE;
        if (FAILED(element->get_CurrentIsEnabled(&enabled)) || !enabled) return false;
        auto value = writableValue(element);
        if (!value) {
            VARIANT readOnly{};
            const auto status = selection->GetAttributeValue(UIA_IsReadOnlyAttributeId, &readOnly);
            const bool writable = status == S_OK && readOnly.vt == VT_BOOL && readOnly.boolVal == VARIANT_FALSE;
            VariantClear(&readOnly);
            if (!writable) return false;
        }
        auto text = textFromRange(document.Get());
        if (!text) return false;
        snapshot.text = std::move(*text);
    }
    ComPtr<IUIAutomationTextRange> prefixRange;
    if (FAILED(document->Clone(prefixRange.GetAddressOf())) || !prefixRange ||
        FAILED(prefixRange->MoveEndpointByRange(TextPatternRangeEndpoint_End, selection.Get(),
            TextPatternRangeEndpoint_Start))) return false;
    const auto prefix = textFromRange(prefixRange.Get());
    const auto selected = textFromRange(selection.Get());
    // Chromium can compare adjacent inline DOM boundaries as separate positions.
    // Use the actual selected text and its prefix, in the same document text.
    if (!prefix || !selected || prefix->size() + selected->size() > snapshot.text.size() ||
        snapshot.text.compare(0, prefix->size(), *prefix) ||
        snapshot.text.compare(prefix->size(), selected->size(), *selected)) return false;
    snapshot.selectionStart = static_cast<DWORD>(prefix->size());
    snapshot.selectionEnd = static_cast<DWORD>(prefix->size() + selected->size());
    return true;
}

bool readAccessibleEdit(IUIAutomationElement* element, IUIAutomationValuePattern* value, EditSnapshot& snapshot) {
    auto text = readValue(value);
    if (!text) return false;
    snapshot.text = std::move(*text);
    return snapshot.text.empty() || (plainTextBox(element) && readAccessibleSelection(element, snapshot, false));
}

bool writableNative(HWND window) {
    return nativeEdit(window) != NativeEdit::None && IsWindowEnabled(window) && IsWindowVisible(window) &&
        !(GetWindowLongPtrW(window, GWL_STYLE) &
            (ES_PASSWORD | ES_READONLY | ES_UPPERCASE | ES_LOWERCASE | ES_NUMBER | ES_OEMCONVERT));
}

std::wstring normalizeLines(std::wstring_view source, NativeEdit kind) {
    std::wstring text;
    text.reserve(source.size());
    for (std::size_t i = 0; i < source.size(); ++i) {
        if (source[i] == L'\r' || source[i] == L'\n') {
            if (source[i] == L'\r' && i + 1 < source.size() && source[i + 1] == L'\n') ++i;
            text += kind == NativeEdit::Rich ? L"\r" : L"\r\n";
        } else text += source[i];
    }
    return text;
}

std::optional<std::wstring> readWindowText(HWND edit) {
    DWORD_PTR units = 0;
    if (!send(edit, WM_GETTEXTLENGTH, 0, 0, units) || units > kMaxFieldUnits) return {};
    std::wstring text(units + 1, L'\0');
    DWORD_PTR written = 0;
    if (!send(edit, WM_GETTEXT, text.size(), reinterpret_cast<LPARAM>(text.data()), written) ||
        written != units) return {};
    text.resize(written);
    return text;
}

std::optional<EditSnapshot> readEdit(const Focus& focus) {
    if (!writableNative(focus.edit)) return {};
    auto text = readWindowText(focus.edit);
    if (!text) return {};
    // RichEdit selection offsets count a paragraph break as one UTF-16 unit.
    if (nativeEdit(focus.edit) == NativeEdit::Rich) *text = normalizeLines(*text, NativeEdit::Rich);
    // Our text cap is below 65535 UTF-16 units, so the packed result avoids
    // passing two output pointers across processes.
    DWORD_PTR packed = 0;
    if (!send(focus.edit, EM_GETSEL, 0, 0, packed) || packed == static_cast<DWORD_PTR>(-1)) return {};
    const auto start = LOWORD(packed), end = HIWORD(packed);
    if (start > end || end > text->size()) return {};
    auto snapshot = identity(focus);
    snapshot.selectionStart = start;
    snapshot.selectionEnd = end;
    snapshot.text = std::move(*text);
    return snapshot;
}

std::optional<EditSnapshot> readScintilla(const Focus& focus) {
    if (!notepad4Document(focus)) return {};
    // Scintilla messages here are scalar only. The document pointer is an
    // opaque identity, never dereferenced across processes.
    constexpr UINT getReadOnly = 2140, getCodePage = 2137, getDocument = 2357, getSelectionCount = 2570,
        getSelectionMode = 2423, getStart = 2143, getEnd = 2145, getEol = 2030, countCodeUnits = 2715,
        getCaretVirtualSpace = 2581, getAnchorVirtualSpace = 2583;
    const auto query = [&](UINT message, DWORD_PTR& result) { return send(focus.edit, message, 0, 0, result); };
    DWORD_PTR codePage = 0, readOnly = 0, count = 0, mode = 0, document = 0, start = 0, end = 0,
        startUnits = 0, endUnits = 0, eol = 0, caretVirtual = 0, anchorVirtual = 0;
    if (!query(getReadOnly, readOnly) || readOnly || !query(getCodePage, codePage) || codePage != CP_UTF8 ||
        !query(getDocument, document) || !document || !query(getSelectionCount, count) || count != 1 ||
        !query(getSelectionMode, mode) || mode != 0 || !query(getEol, eol) || eol > 2 ||
        !query(getCaretVirtualSpace, caretVirtual) || caretVirtual ||
        !query(getAnchorVirtualSpace, anchorVirtual) || anchorVirtual ||
        !query(getStart, start) || !query(getEnd, end) || start > end || end > 4 * kMaxFieldUnits ||
        !send(focus.edit, countCodeUnits, 0, start, startUnits) || !send(focus.edit, countCodeUnits, 0, end, endUnits))
        return {};
    auto text = readWindowText(focus.edit);
    DWORD_PTR latestDocument = 0;
    if (!text || startUnits > endUnits || endUnits > text->size() ||
        !query(getDocument, latestDocument) || latestDocument != document) return {};
    auto snapshot = identity(focus);
    snapshot.method = EditMethod::ScintillaPaste;
    snapshot.document = document;
    snapshot.lineEnding = static_cast<unsigned>(eol);
    snapshot.selectionStart = static_cast<DWORD>(startUnits);
    snapshot.selectionEnd = static_cast<DWORD>(endUnits);
    snapshot.text = std::move(*text);
    return snapshot;
}

bool sameContent(const EditSnapshot& a, const EditSnapshot& b) {
    return a.document == b.document && a.lineEnding == b.lineEnding &&
        a.selectionStart == b.selectionStart && a.selectionEnd == b.selectionEnd && a.text == b.text;
}

ComPtr<IUIAutomationElement> originalElement(const EditSnapshot& original, const Focus& focus) {
    if (!original.accessible || !sameFocus(focus, original)) return {};
    const auto& session = *original.accessible;
    auto target = focusedAccessible(session.automation.Get(), focus);
    if (target.unresolved) {
        // The desktop UIA focus query can briefly return a host proxy after
        // a selection changes. The original element may still positively
        // report keyboard focus within the same native window.
        BOOL stillFocused = FALSE;
        if (SUCCEEDED(session.element->get_CurrentHasKeyboardFocus(&stillFocused)) && stillFocused &&
            belongsToFocus(session.automation.Get(), session.element.Get(), focus) &&
            explicitNonPassword(session.element.Get()))
            target = {session.element, true, false};
    }
    BOOL same = FALSE;
    if (!target.editor || !target.element ||
        FAILED(session.automation->CompareElements(session.element.Get(), target.element.Get(), &same)) || !same)
        return {};
    return target.element;
}

bool sameAccessibleContent(const EditSnapshot& original, const Focus& focus, IUIAutomationElement* element) {
    if (!element) return false;
    auto current = identity(focus);
    bool read = false;
    if (original.method == EditMethod::AccessibleValue) {
        const auto value = writableValue(element);
        read = value && readAccessibleEdit(element, value.Get(), current);
    } else {
        read = readAccessibleSelection(element, current, true);
    }
    return read && sameContent(original, current) && sameFocus(currentFocus(), original);
}
} // namespace

Target captureTarget(bool captureEdit) {
    const auto focus = currentFocus();
    if (!focus.edit || focus.process == GetCurrentProcessId() || focus.editProcess == GetCurrentProcessId()) return {};
    auto snapshot = identity(focus);
    if (nativeEdit(focus.edit) != NativeEdit::None) {
        if (!nativeNonPassword(focus.edit) || !sameFocus(currentFocus(), snapshot)) return {};
        return {true, captureEdit ? readEdit(focus) : std::nullopt};
    }
    if (notepad4Document(focus)) {
        auto edit = captureEdit ? readScintilla(focus) : std::nullopt;
        if (!sameFocus(currentFocus(), snapshot)) return {};
        return {true, std::move(edit)};
    }
    auto automation = createAutomation();
    if (!automation) return {};
    auto target = resolveAccessible(automation.Get(), focus);
    if (!target.element || !sameFocus(currentFocus(), snapshot)) return {};
    if (!captureEdit || !target.editor) return {true, {}};
    snapshot.method = windowMethod(focus);
    auto readable = snapshot.method != EditMethod::AccessibleValue &&
        readAccessibleSelection(target.element.Get(), snapshot, true);
    if (!readable) {
        // Whole-value writes remain limited to empty and known plain text boxes.
        snapshot = identity(focus);
        snapshot.method = EditMethod::AccessibleValue;
        const auto value = writableValue(target.element.Get());
        readable = value && readAccessibleEdit(target.element.Get(), value.Get(), snapshot);
    }
    if (!readable || !sameFocus(currentFocus(), snapshot)) return {true, {}};
    snapshot.accessible = std::make_shared<AccessibleEdit>(AccessibleEdit{std::move(automation), std::move(target.element)});
    return {true, std::move(snapshot)};
}

bool accessibleTargetUnchanged(const EditSnapshot& original) {
    const auto focus = currentFocus();
    const auto element = originalElement(original, focus);
    return sameAccessibleContent(original, focus, element.Get());
}

bool copyVoiceText(HWND owner, std::wstring_view text) { return writeClipboard(owner, text).has_value(); }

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

namespace {
std::wstring scintillaNewlines(std::wstring_view text, unsigned eol) {
    auto result = normalizeLines(text, eol == 0 ? NativeEdit::Standard : NativeEdit::Rich);
    if (eol == 2) std::replace(result.begin(), result.end(), L'\r', L'\n');
    return result;
}

Delivery pasteScintilla(const EditSnapshot& original, std::wstring_view transcript, HWND owner, const Focus& focus) {
    if (transcript.size() > kMaxFieldUnits) return Delivery::Unchanged;
    const auto current = readScintilla(focus);
    const auto insertion = scintillaNewlines(transcript, original.lineEnding);
    const auto expected = replacementText(original, insertion, true, kMaxFieldUnits);
    if (!current || !sameContent(original, *current) || !expected || !sameFocus(currentFocus(), original))
        return Delivery::Unchanged;
    const auto sequence = writeClipboard(owner, transcript);
    if (!sequence) return Delivery::Unchanged;
    const auto focused = currentFocus();
    const auto verified = sameFocus(focused, original) ? readScintilla(focused) : std::nullopt;
    if (GetClipboardSequenceNumber() != *sequence) return Delivery::Unconfirmed;
    if (!verified || !sameContent(original, *verified) || !sameFocus(currentFocus(), original))
        return Delivery::ClipboardOnly;
    DWORD_PTR ignored = 0;
    if (!send(original.edit, WM_PASTE, 0, 0, ignored)) return Delivery::Unconfirmed;
    const auto after = readScintilla(focused);
    if (!after || after->document != original.document || GetClipboardSequenceNumber() != *sequence)
        return Delivery::Unconfirmed;
    if (after->text == *expected) {
        const auto caret = original.selectionStart + insertion.size();
        return after->selectionStart == caret && after->selectionEnd == caret
            ? Delivery::Inserted : Delivery::InsertedCaretUnknown;
    }
    return sameContent(original, *after) ? Delivery::ClipboardOnly : Delivery::Unconfirmed;
}

Delivery pasteBrowser(const EditSnapshot& original, std::wstring_view transcript,
                      std::wstring_view expected, HWND owner) {
    const auto sequence = writeClipboard(owner, transcript);
    if (!sequence) return Delivery::Unchanged;
    const auto focus = currentFocus();
    const auto element = originalElement(original, focus);
    const bool unchanged = sameAccessibleContent(original, focus, element.Get());
    if (GetClipboardSequenceNumber() != *sequence) return Delivery::Unconfirmed;
    if (!unchanged || !sameFocus(currentFocus(), original)) return Delivery::ClipboardOnly;
    DWORD_PTR handled = 0;
    if (!send(original.edit, WM_APPCOMMAND, reinterpret_cast<WPARAM>(original.edit),
        MAKELPARAM(0, APPCOMMAND_PASTE), handled)) return Delivery::Unconfirmed;
    // The browser handles the command on the UI thread and updates the AX tree
    // after the edit runs in the renderer. Never dispatch a second command.
    bool changed = false;
    for (int i = 0; i < 8; ++i) {
        const auto active = currentFocus();
        if (!sameFocus(active, original) || GetClipboardSequenceNumber() != *sequence) return Delivery::Unconfirmed;
        const auto edited = originalElement(original, active);
        auto after = identity(active);
        if (edited && readAccessibleSelection(edited.Get(), after, true)) {
            if (after.text == expected ||
                normalizeLines(after.text, NativeEdit::Rich) == normalizeLines(expected, NativeEdit::Rich))
                return Delivery::InsertedCaretUnknown;
            changed |= after.text != original.text;
        }
        if (i < 7) Sleep(25);
    }
    return handled || changed ? Delivery::Unconfirmed : Delivery::ClipboardOnly;
}

bool windowTextSupported(std::wstring_view text) {
    if (text.size() > kMaxWindowTextUnits) return false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto c = text[i];
        // Do not send Return, Tab, or any other control character as a window
        // input event. Fall back intact rather than submitting or changing focus.
        if (c < 0x20 || c == 0x7f || (c >= 0xdc00 && c <= 0xdfff)) return false;
        if (c >= 0xd800 && c <= 0xdbff &&
            (++i == text.size() || text[i] < 0xdc00 || text[i] > 0xdfff)) return false;
    }
    return true;
}

Delivery writeChromeWidget(const EditSnapshot& original, std::wstring_view transcript) {
    if (!windowTextSupported(transcript)) return Delivery::Unchanged;
    for (const auto key : {VK_CONTROL, VK_SHIFT, VK_MENU, VK_LWIN, VK_RWIN})
        if (GetAsyncKeyState(key) & 0x8000) return Delivery::Unchanged;
    LASTINPUTINFO started{sizeof(started)};
    if (!GetLastInputInfo(&started)) return Delivery::Unchanged;
    std::size_t sent = 0;
    const auto deadline = GetTickCount64() + 2800;
    while (sent < transcript.size()) {
        const auto stop = std::min(sent + 12, transcript.size());
        // Re-resolve focus for every character, including while a script is
        // responding to previous input. Windows never sends these messages to
        // the desktop keyboard stream or a newly activated window.
        while (sent < stop) {
            const auto focus = currentFocus();
            const auto element = originalElement(original, focus);
            LASTINPUTINFO latest{sizeof(latest)};
            if (!element || !GetLastInputInfo(&latest) || latest.dwTime != started.dwTime ||
                !sameFocus(currentFocus(), original) || GetTickCount64() >= deadline)
                return sent ? Delivery::Partial : Delivery::Unchanged;
            DWORD_PTR ignored = 0;
            const auto first = transcript[sent];
            if (!send(original.edit, WM_CHAR, first, 1, ignored))
                return sent ? Delivery::Partial : Delivery::Unconfirmed;
            ++sent;
            if (first >= 0xd800 && first <= 0xdbff) {
                if (!sameFocus(currentFocus(), original) ||
                    !send(original.edit, WM_CHAR, transcript[sent], 1, ignored)) return Delivery::Partial;
                ++sent;
            }
        }
        auto expected = original;
        expected.text.replace(original.selectionStart, original.selectionEnd - original.selectionStart, transcript.substr(0, sent));
        expected.selectionStart = expected.selectionEnd = static_cast<DWORD>(original.selectionStart + sent);
        bool matched = false;
        for (int i = 0; i < 6 && GetTickCount64() < deadline; ++i) {
            const auto focus = currentFocus();
            const auto element = originalElement(original, focus);
            if (!element) return Delivery::Partial;
            auto current = identity(focus);
            if (readAccessibleSelection(element.Get(), current, true) && current.text == expected.text) {
                matched = sameContent(expected, current);
                if (!matched && sent == transcript.size()) return Delivery::InsertedCaretUnknown;
                if (matched) break;
            }
            if (i < 5) Sleep(15);
        }
        if (!matched) return sent < transcript.size() ? Delivery::Partial : Delivery::Unconfirmed;
    }
    return Delivery::Inserted;
}
} // namespace

Delivery deliverToEdit(const EditSnapshot& original, std::wstring_view transcript, HWND clipboardOwner) {
    if (!original.edit) return Delivery::Unchanged;
    const auto focus = currentFocus();
    if (!sameFocus(focus, original)) return Delivery::Unchanged;
    if (original.method == EditMethod::ScintillaPaste) return pasteScintilla(original, transcript, clipboardOwner, focus);
    if (original.accessible) {
        const auto element = originalElement(original, focus);
        if (!sameAccessibleContent(original, focus, element.Get())) return Delivery::Unchanged;
        const auto expected = replacementText(original, transcript, original.method == EditMethod::BrowserPaste, kMaxFieldUnits);
        if (!expected) return Delivery::Unchanged;
        if (original.method == EditMethod::BrowserPaste) return pasteBrowser(original, transcript, *expected, clipboardOwner);
        if (original.method == EditMethod::WindowText) return writeChromeWidget(original, transcript);
        const auto value = writableValue(element.Get());
        if (!value || !sameFocus(currentFocus(), original)) return Delivery::Unchanged;
        const auto insertion = SysAllocStringLen(expected->data(), static_cast<UINT>(expected->size()));
        if (!insertion) return Delivery::Unchanged;
        const auto status = value->SetValue(insertion);
        SysFreeString(insertion);
        if (status != S_OK) return Delivery::Unconfirmed;
        // A web renderer may acknowledge the action before its AX cache updates.
        // Read back from the same element and never send a second write.
        for (int i = 0; i < 4; ++i) {
            const auto after = readValue(value.Get());
            if (after == expected) return Delivery::InsertedCaretUnknown;
            if (after && *after != original.text) break;
            if (i < 3) Sleep(25);
        }
        return Delivery::Unconfirmed;
    }
    if (!nativeNonPassword(focus.edit)) return Delivery::Unchanged;
    const auto current = readEdit(focus);
    if (!current || !sameContent(original, *current)) return Delivery::Unchanged;
    DWORD_PTR limit = 0;
    if (!send(focus.edit, EM_GETLIMITTEXT, 0, 0, limit)) return Delivery::Unchanged;
    const bool multiline = (GetWindowLongPtrW(focus.edit, GWL_STYLE) & ES_MULTILINE) != 0;
    if (transcript.size() > kMaxFieldUnits) return Delivery::Unchanged;
    const auto insertion = multiline ? normalizeLines(transcript, nativeEdit(focus.edit)) : std::wstring(transcript);
    const auto expected = replacementText(original, insertion, multiline, limit);
    if (!expected || !nativeNonPassword(focus.edit) || !sameFocus(currentFocus(), original) ||
        !writableNative(focus.edit)) return Delivery::Unchanged;
    DWORD_PTR result = 0;
    if (!send(focus.edit, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(insertion.c_str()), result))
        return Delivery::Unconfirmed; // a timed-out write must never be retried
    const auto after = readEdit(focus);
    if (!after || after->text != *expected) return Delivery::Unconfirmed;
    const auto caret = original.selectionStart + insertion.size();
    return after->selectionStart == caret && after->selectionEnd == caret
        ? Delivery::Inserted : Delivery::InsertedCaretUnknown;
}
} // namespace xmjd::voice
