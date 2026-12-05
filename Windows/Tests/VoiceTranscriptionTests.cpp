#include <winsock2.h>
#include <objbase.h>
#include <UIAutomation.h>
#include <wrl/client.h>

#include "VoiceCapture.h"
#include "VoiceProfile.h"
#include "VoiceTarget.h"
#include "VoiceTranscription.h"

#include <array>
#include <cctype>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>

#define CHECK(condition) do { \
    if (!(condition)) { std::cerr << "CHECK failed at " << __LINE__ << ": " #condition "\n"; return 1; } \
} while (false)

namespace {
using namespace xmjd::voice;

class LoopbackServer {
public:
    LoopbackServer(std::string response, HANDLE cancel = nullptr)
        : listener_(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) {
        if (listener_ == INVALID_SOCKET) return;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int size = sizeof(address);
        if (bind(listener_, reinterpret_cast<const sockaddr*>(&address), size) != 0 ||
            getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &size) != 0 ||
            listen(listener_, 1) != 0) return;
        port_ = ntohs(address.sin_port);
        worker_ = std::thread([this, response = std::move(response), cancel] { serve(response, cancel); });
    }

    ~LoopbackServer() {
        join();
        if (listener_ != INVALID_SOCKET) closesocket(listener_);
    }

    void join() { if (worker_.joinable()) worker_.join(); }

    std::wstring url() const {
        return L"http://127.0.0.1:" + std::to_wstring(port_) + L"/v1/audio/transcriptions?test=1";
    }

    unsigned short port() const { return port_; }
    const std::string& request() const { return request_; } // after join

private:
    void serve(const std::string& response, HANDLE cancel) {
        fd_set ready;
        FD_ZERO(&ready);
        FD_SET(listener_, &ready);
        timeval timeout{4, 0};
        if (select(0, &ready, nullptr, nullptr, &timeout) != 1) return;
        const SOCKET client = accept(listener_, nullptr, nullptr);
        if (client == INVALID_SOCKET) return;
        const DWORD receiveTimeout = 4000;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&receiveTimeout), sizeof(receiveTimeout));
        const auto readRequest = [&] {
            char bytes[4096];
            while (request_.size() < 64 * 1024) {
                const auto count = recv(client, bytes, sizeof(bytes), 0);
                if (count <= 0) return false;
                request_.append(bytes, count);
                const auto headersEnd = request_.find("\r\n\r\n");
                if (headersEnd == std::string::npos) continue;
                auto headers = request_.substr(0, headersEnd);
                for (auto& ch : headers) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                const std::string prefix = "\r\ncontent-length:";
                const auto at = headers.find(prefix);
                if (at == std::string::npos) return false;
                const auto length = std::strtoul(headers.c_str() + at + prefix.size(), nullptr, 10);
                if (request_.size() - (headersEnd + 4) >= length) return true;
            }
            return false;
        };
        if (readRequest()) {
            if (cancel) {
                // The request body is in flight/received, but no result has arrived.
                SetEvent(cancel);
                char byte;
                recv(client, &byte, 1, 0);
            } else {
                send(client, response.data(), static_cast<int>(response.size()), 0);
            }
        }
        closesocket(client);
    }

    SOCKET listener_;
    unsigned short port_ = 0;
    std::thread worker_;
    std::string request_;
};

int checkWire(const std::string& wav) {
    std::cout << "Checking WAV and endpoint rules." << std::endl;
    CHECK(wav.size() == 50 && wav.substr(0, 4) == "RIFF" && wav.substr(8, 8) == "WAVEfmt ");
    CHECK(wav.substr(24, 4) == std::string("\x80\x3e\x00\x00", 4));
    CHECK(wav.substr(40) == std::string("\x06\x00\x00\x00\x00\x80\x00\x00\xff\x7f", 10));
    CHECK(encodeWav({}).empty());
    CHECK(encodeWav(std::vector<std::int16_t>(kMaximumSamples + 1)).empty());

    const auto dash = parseEndpoint(L"https://DASHSCOPE.aliyuncs.com/api/v1/services/aigc/multimodal-generation/generation/?q=1");
    CHECK(dash && dash->provider == Provider::DashScope && dash->tls && dash->port == 443);
    CHECK(dash->resource.back() == L'1');
    CHECK(!parseEndpoint(L"https://name:secret@example.invalid/v1"));
    CHECK(!parseEndpoint(L"https://example.invalid/v1#fragment"));
    CHECK(!parseEndpoint(L"http://example.invalid/v1"));
    CHECK(!parseEndpoint(L"http://localhost.example.invalid/v1"));
    const auto local = parseEndpoint(L"http://127.0.0.1:1234/v1/audio/transcriptions");
    CHECK(local && !local->tls && local->port == 1234 && local->provider == Provider::Multipart);
    const auto nonDash = parseEndpoint(L"https://dashscope.aliyuncs.com.example.invalid/api/v1/services/aigc/multimodal-generation/generation");
    CHECK(nonDash && nonDash->provider == Provider::Multipart);

    std::cout << "Checking request fixtures." << std::endl;
    CHECK(!makeRequestBody(Provider::Multipart, L"model\r\nx", wav, L"Fixture"));
    CHECK(!makeRequestBody(Provider::Multipart, L"model", wav, L"bad\r\nheader"));
    CHECK(!makeRequestBody(Provider::Multipart, L"model", wav.substr(0, 48), L"Fixture"));
    const auto multipart = makeRequestBody(Provider::Multipart, L"whisper-1", wav, L"Fixture");
    CHECK(multipart && multipart->headers == L"Content-Type: multipart/form-data; boundary=Fixture\r\n");
    CHECK(multipart->bytes == "--Fixture\r\nContent-Disposition: form-data; name=\"model\"\r\n\r\nwhisper-1\r\n"
        "--Fixture\r\nContent-Disposition: form-data; name=\"language\"\r\n\r\nzh\r\n"
        "--Fixture\r\nContent-Disposition: form-data; name=\"response_format\"\r\n\r\njson\r\n"
        "--Fixture\r\nContent-Disposition: form-data; name=\"file\"; filename=\"voice.wav\"\r\n"
        "Content-Type: audio/wav\r\n\r\n" + wav + "\r\n--Fixture--\r\n");

    const auto json = makeRequestBody(Provider::DashScope, L"qwen-\"fixture\"", wav, L"");
    CHECK(json && json->headers == L"Content-Type: application/json\r\nX-DashScope-SSE: disable\r\n");
    CHECK(json->bytes.find("\"model\":\"qwen-\\\"fixture\\\"\"") != std::string::npos);
    CHECK(json->bytes.find("data:audio/wav;base64,UklGRioAAABXQVZFZm10IBAAAAABAAEAgD4AAAB9AAACABAAZGF0YQYAAAAAgAAA/38=\"") != std::string::npos);
    CHECK(json->bytes.find("\"parameters\":{\"format\":\"wav\",\"sample_rate\":\"16000\"}") != std::string::npos);

    std::cout << "Checking response fixtures." << std::endl;
    CHECK(extractTranscript(Provider::Multipart, 200, u8"{\"text\":\"你好，Windows\"}").text == L"你好，Windows");
    CHECK(extractTranscript(Provider::DashScope, 200, R"({"output":{"text":"first"}})").text == L"first");
    CHECK(extractTranscript(Provider::DashScope, 200, R"({"output":{"output":{"sentence":{"text":"next"}}}})").text == L"next");
    CHECK(extractTranscript(Provider::DashScope, 200, R"({"output":[]})").error == Error::InvalidResponse);
    CHECK(extractTranscript(Provider::Multipart, 200, R"({"text":"\u0000"})").error == Error::InvalidResponse);
    CHECK(extractTranscript(Provider::Multipart, 200, R"({"text":67})").error == Error::InvalidResponse);
    CHECK(extractTranscript(Provider::Multipart, 200, R"({"text":"  "})").error == Error::InvalidResponse);
    CHECK(extractTranscript(Provider::Multipart, 200, "\xff").error == Error::InvalidResponse);
    const auto auth = extractTranscript(Provider::Multipart, 401, R"({"error":{"message":"untrusted"}})");
    CHECK(auth.error == Error::Http && auth.detail == 401 && auth.text.empty());
    return 0;
}

int checkTransport(const std::string& wav) {
    std::cout << "Checking HTTP on loopback." << std::endl;
    struct Winsock {
        WSADATA data{};
        int result = WSAStartup(MAKEWORD(2, 2), &data);
        ~Winsock() { if (result == 0) WSACleanup(); }
    } winsock;
    CHECK(winsock.result == 0);

    const std::string json = u8"{\"text\":\"本地转写\"}";
    LoopbackServer ok("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
        std::to_string(json.size()) + "\r\nConnection: close\r\n\r\n" + json);
    CHECK(ok.port());
    const auto text = transcribe({ok.url(), L"whisper-1"}, L"", wav, nullptr);
    CHECK(text.error == Error::None && text.text == L"本地转写");
    ok.join();
    CHECK(ok.request().find("POST /v1/audio/transcriptions?test=1 HTTP/1.1") != std::string::npos);
    CHECK(ok.request().find(wav) != std::string::npos);
    CHECK(transcribe({ok.url(), L"whisper-1"}, L"secret", wav, nullptr).error == Error::InvalidConfiguration);

    LoopbackServer redirect("HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:1/other\r\n"
        "Content-Length: 0\r\nConnection: close\r\n\r\n");
    CHECK(redirect.port());
    const auto refused = transcribe({redirect.url(), L"whisper-1"}, L"", wav, nullptr);
    CHECK(refused.error == Error::Http && refused.detail == 302);

    struct Signal {
        HANDLE handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ~Signal() { if (handle) CloseHandle(handle); }
    } stop, cancel;
    CHECK(stop.handle && cancel.handle);
    LoopbackServer slow("", cancel.handle);
    CHECK(slow.port());
    const auto interrupted = transcribe({slow.url(), L"whisper-1"}, L"", wav, cancel.handle);
    CHECK(interrupted.error == Error::Cancelled && interrupted.text.empty());
    CHECK(captureWav(stop.handle, cancel.handle).error == CaptureError::Cancelled);
    CHECK(ResetEvent(cancel.handle) && SetEvent(stop.handle));
    CHECK(captureWav(stop.handle, cancel.handle).error == CaptureError::NoAudio);
    return 0;
}

int checkSettingsAndDelivery() {
    Profile profile;
    CHECK(profile.silenceSeconds == 3);
    CHECK(!validProfile(profile)); // no endpoint or consent on first launch
    profile.service.url = L"https://example.invalid/v1/audio/transcriptions";
    profile.key = L"example-key";
    CHECK(validProfile(profile));
    profile.key = L"bad\r\nheader";
    CHECK(!validProfile(profile));
    eraseSecret(profile.key);
    CHECK(profile.key.empty());
    profile.shortcut = {0, 'A'};
    CHECK(!validProfile(profile));
    profile.shortcut = {0, VK_RCONTROL};
    CHECK(validProfile(profile));
    profile.silenceSeconds = 0;
    CHECK(!validProfile(profile));
    profile.silenceSeconds = 31;
    CHECK(!validProfile(profile));
    profile.silenceSeconds = 12;
    CHECK(validProfile(profile));

    EditSnapshot field;
    field.text = L"前旧后";
    field.selectionStart = 1;
    field.selectionEnd = 2;
    CHECK(replacementText(field, L"测试", false, 4) == std::optional<std::wstring>(L"前测试后"));
    CHECK(!replacementText(field, L"过长", false, 3));
    CHECK(!replacementText(field, L"一\n二", false, 10));
    CHECK(replacementText(field, L"一\r\n二", true, 10) == std::optional<std::wstring>(L"前一\r\n二后"));
    field.selectionEnd = 50;
    CHECK(!replacementText(field, L"不替换", true, 100));
    CHECK(deliverToEdit(field, L"无目标不输入") == Delivery::Unchanged);
    return 0;
}

int checkSilence() {
    const std::array<std::int16_t, kSampleRate / 20> quiet{};
    std::array<std::int16_t, kSampleRate / 20> voice{};
    voice.fill(2000);
    const auto observeQuiet = [&](SilenceEndpoint& endpoint, unsigned chunks) {
        while (chunks--) endpoint.observe(quiet.data(), quiet.size());
    };
    SilenceEndpoint unopened(3);
    CHECK(unopened.observe(quiet.data(), quiet.size()) == 0);
    observeQuiet(unopened, 58);
    CHECK(!unopened.ended());
    observeQuiet(unopened, 1);
    CHECK(unopened.ended() && !unopened.heardVoice());

    SilenceEndpoint pause(3);
    CHECK(pause.observe(voice.data(), voice.size()) > 0 && !pause.heardVoice());
    pause.observe(voice.data(), voice.size());
    CHECK(pause.heardVoice());
    observeQuiet(pause, 35);
    pause.observe(voice.data(), voice.size());
    pause.observe(voice.data(), voice.size());
    observeQuiet(pause, 59);
    CHECK(!pause.ended());
    observeQuiet(pause, 1);
    CHECK(pause.ended());

    SilenceEndpoint click(1);
    observeQuiet(click, 18);
    click.observe(voice.data(), voice.size());
    observeQuiet(click, 1);
    CHECK(click.ended() && !click.heardVoice());
    return 0;
}

int checkShortcut() {
    const VoiceShortcut rightCtrl{0, VK_RCONTROL};
    const VoiceShortcut rightCtrlV{kRightCtrl, 'V'};
    CHECK(decodeShortcut(L"0") == VoiceShortcut{});
    CHECK(decodeShortcut(L"1") == (VoiceShortcut{kEitherCtrl | kEitherAlt, VK_SPACE}));
    CHECK(decodeShortcut(L"2") == (VoiceShortcut{kEitherCtrl | kEitherShift, VK_F9}));
    CHECK(encodeShortcut(VoiceShortcut{}) == L"0");
    CHECK(decodeShortcut(encodeShortcut(rightCtrl)) == rightCtrl);
    CHECK(decodeShortcut(encodeShortcut(rightCtrlV)) == rightCtrlV);
    CHECK(!decodeShortcut(L"0:65") && !decodeShortcut(L"2:163") && !decodeShortcut(L"2:86:1"));
    CHECK(registerModifiers(VoiceShortcut{}) == static_cast<UINT>(MOD_CONTROL | MOD_ALT));
    CHECK(!registerModifiers(rightCtrl) && !registerModifiers(rightCtrlV));
    CHECK(sideKey(VK_CONTROL, 0x1d, true) == VK_RCONTROL);
    CHECK(sideKey(VK_CONTROL, 0x1d, false) == VK_LCONTROL);
    CHECK(sideKey(VK_SHIFT, 0x36, false) == VK_RSHIFT);
    CHECK(sideKey(VK_MENU, 0x38, false) == VK_LMENU);

    using Action = ShortcutAction;
    ShortcutKeys toggle(rightCtrl, false, false);
    CHECK(toggle.key(VK_LCONTROL, true, 0).action == Action::None);
    CHECK(toggle.key(VK_LCONTROL, false, 5).action == Action::None);
    CHECK(!toggle.key(VK_RCONTROL, true, 10).suppress);
    CHECK(!toggle.key(VK_RCONTROL, true, 12).suppress);
    auto hit = toggle.key(VK_RCONTROL, false, 50);
    CHECK(hit.action == Action::Pressed && !hit.suppress);
    toggle.key(VK_RCONTROL, true, 60);
    CHECK(!toggle.key('C', true, 80).suppress);
    toggle.key('C', false, 100);
    CHECK(toggle.key(VK_RCONTROL, false, 110).action == Action::None);
    toggle.key(VK_RCONTROL, true, 120);
    CHECK(toggle.interrupt().action == Action::None); // Ctrl+click
    CHECK(toggle.key(VK_RCONTROL, false, 130).action == Action::None);
    toggle.seed('A');
    toggle.key(VK_RCONTROL, true, 140);
    CHECK(toggle.key(VK_RCONTROL, false, 150).action == Action::None);
    toggle.key('A', false, 160);
    toggle.key(VK_RCONTROL, true, 170);
    toggle.key(VK_LSHIFT, true, 180);
    toggle.key(VK_LSHIFT, false, 190);
    CHECK(toggle.key(VK_RCONTROL, false, 200).action == Action::None);

    ShortcutKeys hold(rightCtrl, true, false);
    hold.key(VK_RCONTROL, true, 100);
    CHECK(hold.tick(279).action == Action::None);
    CHECK(hold.key(VK_RCONTROL, false, 279).action == Action::None);
    hold.key(VK_RCONTROL, true, 300);
    CHECK(hold.tick(480).action == Action::Pressed);
    CHECK(hold.tick(481).action == Action::None);
    CHECK(hold.key(VK_RCONTROL, false, 600).action == Action::Released);
    hold.key(VK_RCONTROL, true, 700);
    CHECK(hold.tick(880).action == Action::Pressed);
    CHECK(hold.key('V', true, 900).action == Action::Interrupted);
    CHECK(hold.key(VK_RCONTROL, false, 910).action == Action::None);

    ShortcutKeys combo(rightCtrlV, true, false);
    combo.key(VK_LCONTROL, true, 1);
    CHECK(!combo.key('V', true, 2).suppress);
    combo.key('V', false, 3);
    combo.key(VK_RCONTROL, true, 4);
    CHECK(!combo.key('V', true, 5).suppress); // the extra left Ctrl is not part of the chord
    combo.key('V', false, 6);
    combo.key(VK_LCONTROL, false, 7);
    hit = combo.key('V', true, 8);
    CHECK(hit.action == Action::Pressed && hit.suppress);
    hit = combo.key('V', true, 9);
    CHECK(hit.action == Action::None && hit.suppress);
    CHECK(combo.key(VK_RCONTROL, false, 10).action == Action::Released);
    CHECK(combo.key('V', false, 11).suppress);

    ShortcutKeys recorder({}, false, true);
    CHECK(recorder.key('Q', true, 1).action == Action::Rejected);
    CHECK(recorder.key('Q', false, 2).suppress);
    recorder.key(VK_RCONTROL, true, 3);
    hit = recorder.key('V', true, 4);
    CHECK(hit.action == Action::Captured && hit.captured == rightCtrlV && hit.suppress);
    CHECK(recorder.key('V', false, 5).suppress);
    ShortcutKeys soloRecorder({}, false, true);
    soloRecorder.key(VK_RCONTROL, true, 1);
    hit = soloRecorder.key(VK_RCONTROL, false, 2);
    CHECK(hit.action == Action::Captured && hit.captured == rightCtrl && !hit.suppress);
    ShortcutKeys cancelRecorder({}, false, true);
    CHECK(cancelRecorder.key(VK_ESCAPE, true, 1).action == Action::CancelCapture);
    return 0;
}
} // namespace

int main(int argc, char** argv) {
    // Opt-in interactive fixture only. The PID guard prevents probing or
    // typing into any unrelated foreground application.
    if (argc == 4 && std::string_view(argv[1]) == "--desktop-target-fixture") {
        DWORD process = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &process);
        CHECK(process && process == std::strtoul(argv[2], nullptr, 10));
        const auto mode = std::string_view(argv[3]);
        CHECK(mode == "native" || mode == "rich" || mode == "rich-multiline" ||
              mode == "accessible" || mode == "selected" || mode == "password" || mode == "notepad4" ||
              mode == "notepad4-paste" || mode == "electron" || mode == "electron-switch" || mode == "browser-paste");
        CHECK(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)));
        const auto test = [&]() -> int {
            const auto target = captureTarget(true);
            if (mode == "password") {
                CHECK(!target.canRecord && !target.edit);
                return 0;
            }
            CHECK(target.canRecord);
            if (mode == "notepad4") {
                CHECK(target.edit && target.edit->method == EditMethod::ScintillaPaste);
                return 0;
            }
            CHECK(target.edit && target.edit->process == process);
            const bool electron = mode == "electron" || mode == "electron-switch";
            const bool browser = mode == "browser-paste";
            const bool scintilla = mode == "notepad4-paste";
            CHECK(bool(target.edit->accessible) == (mode == "accessible" || mode == "selected" || electron || browser));
            if (mode == "accessible" || scintilla) {
                CHECK(target.edit->text.empty());
            } else if (mode == "rich-multiline") {
                CHECK(target.edit->text == L"AB\rCD");
                CHECK(target.edit->selectionStart == 3 && target.edit->selectionEnd == 4);
            } else {
                CHECK(electron || browser ? target.edit->text.compare(0, 3, L"ABC") == 0 : target.edit->text == L"ABC");
                CHECK(target.edit->selectionStart == 1 && target.edit->selectionEnd == 2);
            }
            if (electron) CHECK(target.edit->method == EditMethod::WindowText);
            if (browser) CHECK(target.edit->method == EditMethod::BrowserPaste);
            if (scintilla) CHECK(target.edit->method == EditMethod::ScintillaPaste);
            if (electron) CHECK(deliverToEdit(*target.edit, L"must not\nsend") == Delivery::Unchanged);
            auto changed = *target.edit;
            changed.selectionEnd += 1;
            CHECK(deliverToEdit(changed, L"must not write") == Delivery::Unchanged);
            if (mode == "electron-switch") {
                using Microsoft::WRL::ComPtr;
                ComPtr<IUIAutomation> automation;
                ComPtr<IUIAutomationElement> root, other;
                ComPtr<IUIAutomationCondition> condition;
                CHECK(SUCCEEDED(CoCreateInstance(__uuidof(CUIAutomation8), nullptr, CLSCTX_INPROC_SERVER,
                    IID_PPV_ARGS(automation.GetAddressOf()))));
                CHECK(SUCCEEDED(automation->ElementFromHandle(target.edit->foreground, root.GetAddressOf())) && root);
                VARIANT name{};
                name.vt = VT_BSTR;
                name.bstrVal = SysAllocString(L"XMJD fixture alternate");
                const auto status = automation->CreatePropertyCondition(UIA_NamePropertyId, name, condition.GetAddressOf());
                VariantClear(&name);
                CHECK(SUCCEEDED(status) && condition);
                CHECK(SUCCEEDED(root->FindFirst(TreeScope_Subtree, condition.Get(), other.GetAddressOf())) && other);
                CHECK(SUCCEEDED(other->SetFocus()));
                BOOL focused = FALSE;
                for (int i = 0; i < 25 && !focused; ++i) {
                    Sleep(15);
                    CHECK(SUCCEEDED(other->get_CurrentHasKeyboardFocus(&focused)));
                }
                CHECK(focused);
                CHECK(deliverToEdit(*target.edit, L"must not write") == Delivery::Unchanged);
                return 0;
            }
            // Clipboard fixtures run only on an empty clipboard; never read or
            // destroy a user's existing clipboard to run this smoke test.
            HWND clipboard = nullptr;
            if (browser || scintilla) {
                CHECK(CountClipboardFormats() == 0);
                clipboard = CreateWindowExW(0, L"Static", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
                CHECK(clipboard);
            }
            const auto deliveryText = electron ? L"\u6D4B\u8BD5 Windows \u8BED\u97F3\U0001F3A4"
                : mode == "rich-multiline" || scintilla ? L"\u6D4B\n\u8BD5" : L"\u6D4B\u8BD5";
            const auto delivered = deliverToEdit(*target.edit, deliveryText, clipboard);
            if (clipboard) {
                if (OpenClipboard(clipboard)) {
                    if (GetClipboardOwner() == clipboard) EmptyClipboard();
                    CloseClipboard();
                }
                DestroyWindow(clipboard);
            }
            if (delivered != Delivery::Inserted && delivered != Delivery::InsertedCaretUnknown)
                std::cerr << "Fixture delivery status=" << static_cast<int>(delivered) << '\n';
            CHECK(delivered == Delivery::Inserted || delivered == Delivery::InsertedCaretUnknown);
            return 0;
        }();
        CoUninitialize();
        return test;
    }
    const auto wav = encodeWav({-32768, 0, 32767});
    if (checkWire(wav) || checkTransport(wav) || checkSettingsAndDelivery() || checkSilence() || checkShortcut()) return 1;
    std::cout << "Voice request, response and cancel tests passed.\n";
    return 0;
}
