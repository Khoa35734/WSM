// WsmManager.exe — True Native Win32 + Windows 11 DWM Dark/Mica + Embedded WebView2 Desktop Application
// No external Edge browser window, no --app= flag, no browser chrome.
// Automatically starts wsmd.exe in the background and hosts the WSM Manager interface inside a native HWND.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <dwmapi.h>
#include <shlobj.h>
#include <wrl.h>
#include <WebView2.h>

#include "wsm/paths.hpp"
#include "wsm/runtime_password.hpp"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "user32.lib")

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace {

ComPtr<ICoreWebView2Controller> g_controller;
ComPtr<ICoreWebView2> g_webview;
std::atomic<bool> g_password_busy{false};
std::atomic<bool> g_polling_wsmd{false};
std::atomic<bool> g_navigating_to_daemon{false};
uint16_t g_daemon_port = wsm::core::kDefaultDaemonPort;

constexpr UINT kPasswordResult = WM_APP + 42;
constexpr UINT kWsmdPollResult = WM_APP + 43;
struct PasswordResult { bool ok; std::string error; };

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

std::wstring json_string(const std::wstring& value) {
    std::wstring out = L"\"";
    for (wchar_t c : value) {
        if (c == L'\\' || c == L'\"') { out += L'\\'; out += c; }
        else if (c == L'\n') out += L"\\n";
        else if (c == L'\r') out += L"\\r";
        else if (c == L'\t') out += L"\\t";
        else if (c >= 32) out += c;
    }
    return out + L"\"";
}

std::wstring html_escape(const std::string& s) {
    std::wstring out;
    for (wchar_t c : utf8_to_wide(s)) {
        switch (c) {
            case L'&': out += L"&amp;"; break;
            case L'<': out += L"&lt;"; break;
            case L'>': out += L"&gt;"; break;
            case L'"': out += L"&quot;"; break;
            default: out += c; break;
        }
    }
    return out;
}

void send_password_result(const wchar_t* action, bool ok, const std::string& value) {
    if (!g_webview) return;
    std::wstring json = L"{\"type\":\"runtimePassword\",\"action\":" + json_string(action) +
        L",\"ok\":" + (ok ? L"true" : L"false") + (ok && wcscmp(action, L"get") == 0 ? L",\"password\":" : L",\"message\":") +
        json_string(utf8_to_wide(value)) + L"}";
    g_webview->PostWebMessageAsJson(json.c_str());
}

bool probe_wsmd_port(uint16_t port) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    DWORD to = 400;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    bool ok = false;
    if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
        static constexpr const char req[] = "GET /api/health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
        send(s, req, static_cast<int>(sizeof(req) - 1), 0);
        std::string resp;
        char buf[512];
        int n = 0;
        while ((n = recv(s, buf, sizeof(buf), 0)) > 0) {
            resp.append(buf, static_cast<size_t>(n));
            if (resp.size() >= 1024) break;
        }
        ok = resp.find("\"service\":\"wsmd\"") != std::string::npos;
    }
    closesocket(s);
    return ok;
}

bool is_wsmd_healthy(uint16_t& out_port) {
    const uint16_t configured = wsm::core::resolve_daemon_port();
    if (probe_wsmd_port(configured)) {
        out_port = configured;
        return true;
    }
    if (configured != wsm::core::kDefaultDaemonPort && probe_wsmd_port(wsm::core::kDefaultDaemonPort)) {
        out_port = wsm::core::kDefaultDaemonPort;
        return true;
    }
    return false;
}

std::wstring exe_dir() {
    wchar_t buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::filesystem::path(buf).parent_path().wstring();
}

void start_wsmd_process() {
    std::wstring wsmd_path = exe_dir() + L"\\wsmd.exe";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(wsmd_path.c_str(), nullptr, nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW, nullptr, exe_dir().c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

void navigate_to_app() {
    if (!g_webview) return;
    const bool ready = std::filesystem::exists(wsm::core::resolve_wsm_root() + "\\runtime\\config\\runtime-ready.json");
    std::wstring url = L"http://127.0.0.1:" + std::to_wstring(g_daemon_port) + (ready ? L"/" : L"/setup");
    if (ready && wcsstr(GetCommandLineW(), L"--settings")) url += L"#settings";
    g_navigating_to_daemon = true;
    g_webview->Navigate(url.c_str());
}

void show_starting_screen() {
    if (!g_webview) return;
    g_navigating_to_daemon = false;
    static constexpr const wchar_t kHtml[] =
        L"<!doctype html><html><head><meta charset='utf-8'><style>"
        L"body{margin:0;height:100vh;display:flex;align-items:center;justify-content:center;"
        L"background:#10121a;color:#f3f5fb;font:15px/1.5 -apple-system,BlinkMacSystemFont,'Segoe UI',sans-serif;}"
        L".box{text-align:center;max-width:420px;padding:32px;}"
        L".spin{width:28px;height:28px;margin:0 auto 18px;border:3px solid rgba(255,255,255,.14);"
        L"border-top-color:#3156ff;border-radius:50%;animation:r .9s linear infinite;}"
        L"@keyframes r{to{transform:rotate(360deg)}}"
        L"h2{margin:0 0 8px;font-size:18px;font-weight:600;}"
        L"p{margin:0;color:#9aa3b2;font-size:13px;}"
        L"</style></head><body><div class='box'><div class='spin'></div>"
        L"<h2>Starting WSM service&hellip;</h2>"
        L"<p>Preparing the local runtime daemon. This window will open automatically.</p>"
        L"</div></body></html>";
    g_webview->NavigateToString(kHtml);
}

void show_startup_error_screen() {
    if (!g_webview) return;
    g_navigating_to_daemon = false;
    std::string tail;
    {
        std::ifstream f(std::filesystem::path(wsm::core::resolve_wsm_root()) / "logs" / "wsmd.log", std::ios::binary);
        if (f) {
            tail.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
            if (tail.size() > 1500) tail = tail.substr(tail.size() - 1500);
        }
    }
    const std::wstring log_block = tail.empty()
        ? L"No entries recorded in logs\\wsmd.log."
        : html_escape(tail);
    const std::wstring html =
        L"<!doctype html><html><head><meta charset='utf-8'><style>"
        L"body{margin:0;min-height:100vh;display:flex;align-items:center;justify-content:center;"
        L"background:#10121a;color:#f3f5fb;font:14px/1.5 -apple-system,BlinkMacSystemFont,'Segoe UI',sans-serif;}"
        L".card{max-width:560px;padding:28px 32px;background:#171a24;border:1px solid rgba(255,255,255,.08);border-radius:12px;}"
        L"h2{margin:0 0 8px;font-size:18px;font-weight:600;}"
        L"p{margin:0 0 14px;color:#b2bac9;}"
        L"pre{margin:0 0 18px;padding:12px;background:#0d0f16;border-radius:8px;color:#cbd3e0;font-size:12px;"
        L"white-space:pre-wrap;word-break:break-word;max-height:180px;overflow:auto;}"
        L"button{background:#3156ff;color:#fff;border:0;border-radius:8px;padding:9px 18px;font:600 13px inherit;cursor:pointer;}"
        L"button:hover{background:#2747d9;}"
        L"</style></head><body><div class='card'>"
        L"<h2>WSM background service did not respond</h2>"
        L"<p><code>wsmd.exe</code> did not start listening on localhost within 30 seconds. "
        L"Check if security software blocked it or retry below.</p>"
        L"<pre>" + log_block + L"</pre>"
        L"<button onclick=\"window.chrome.webview.postMessage('wsmd:retry')\">Retry</button>"
        L"</div></body></html>";
    g_webview->NavigateToString(html.c_str());
}

void start_wsmd_waiter(HWND hwnd) {
    if (g_polling_wsmd.exchange(true)) return;
    show_starting_screen();
    std::thread([hwnd] {
        start_wsmd_process();
        uint16_t port = wsm::core::kDefaultDaemonPort;
        bool ok = false;
        for (int i = 0; i < 200; ++i) {
            if (is_wsmd_healthy(port)) {
                ok = true;
                break;
            }
            if (i == 33) start_wsmd_process();
            Sleep(150);
        }
        PostMessageW(hwnd, kWsmdPollResult, static_cast<WPARAM>(port), ok ? 1 : 0);
    }).detach();
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case kPasswordResult: {
            auto* result = reinterpret_cast<PasswordResult*>(lParam);
            g_password_busy = false;
            if (result) { send_password_result(L"set", result->ok, result->error); delete result; }
            return 0;
        }
        case kWsmdPollResult: {
            g_polling_wsmd = false;
            if (lParam != 0) {
                g_daemon_port = static_cast<uint16_t>(wParam);
                navigate_to_app();
            } else {
                show_startup_error_screen();
            }
            return 0;
        }
        case WM_SIZE:
            if (g_controller) {
                RECT bounds{};
                GetClientRect(hwnd, &bounds);
                g_controller->put_Bounds(bounds);
            }
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            mmi->ptMinTrackSize.x = 960;
            mmi->ptMinTrackSize.y = 640;
            return 0;
        }
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WSADATA wsa{};
    const bool wsa_ok = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.lpszClassName = L"WsmNativeManagerWindow";
    wc.hIcon = LoadIconW(hInstance, MAKEINTRESOURCEW(1));
    wc.hIconSm = static_cast<HICON>(LoadImageW(hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, 16, 16, 0));
    RegisterClassExW(&wc);

    int sw = GetSystemMetrics(SM_CXSCREEN);
    int sh = GetSystemMetrics(SM_CYSCREEN);
    int w = 1280, h = 820;
    int x = (sw - w) / 2, y = (sh - h) / 2;

    HWND hwnd = CreateWindowExW(
        0, L"WsmNativeManagerWindow", L"WSM",
        WS_OVERLAPPEDWINDOW, x, y, w, h,
        nullptr, nullptr, hInstance, nullptr
    );
    if (!hwnd) {
        if (wsa_ok) WSACleanup();
        CoUninitialize();
        return 1;
    }

    // Enable Windows 11 Immersive Dark Titlebar & Mica Backdrop
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    const COLORREF caption = RGB(16, 18, 26), caption_text = RGB(243, 245, 251);
    DwmSetWindowAttribute(hwnd, 35 /* DWMWA_CAPTION_COLOR */, &caption, sizeof(caption));
    DwmSetWindowAttribute(hwnd, 36 /* DWMWA_TEXT_COLOR */, &caption_text, sizeof(caption_text));
    DWORD backdrop = 2; /* DWMSBT_MAINWINDOW (Mica) */
    DwmSetWindowAttribute(hwnd, 38 /* DWMWA_SYSTEMBACKDROP_TYPE */, &backdrop, sizeof(backdrop));

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    std::wstring user_data_dir = utf8_to_wide(wsm::core::resolve_wsm_root() + "\\cache\\webview2");
    std::filesystem::create_directories(user_data_dir);

    CreateCoreWebView2EnvironmentWithOptions(
        nullptr, user_data_dir.c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [hwnd](HRESULT result, ICoreWebView2Environment* env) -> HRESULT {
                if (FAILED(result) || !env) return result;
                env->CreateCoreWebView2Controller(
                    hwnd,
                    Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [hwnd](HRESULT res, ICoreWebView2Controller* ctrl) -> HRESULT {
                            if (FAILED(res) || !ctrl) return res;
                            g_controller = ctrl;
                            g_controller->get_CoreWebView2(&g_webview);

                            ComPtr<ICoreWebView2Settings> settings;
                            if (SUCCEEDED(g_webview->get_Settings(&settings))) {
                                settings->put_AreDefaultContextMenusEnabled(FALSE);
                                settings->put_AreDevToolsEnabled(FALSE);
                                settings->put_IsStatusBarEnabled(FALSE);
                                settings->put_IsZoomControlEnabled(FALSE);
                            }

                            RECT bounds{};
                            GetClientRect(hwnd, &bounds);
                            g_controller->put_Bounds(bounds);
                            // Transparent WebView so the window's Mica backdrop shows through.
                            ComPtr<ICoreWebView2Controller2> c2;
                            if (SUCCEEDED(g_controller.As(&c2))) c2->put_DefaultBackgroundColor({0, 0, 0, 0});

                            g_webview->add_NavigationCompleted(
                                Callback<ICoreWebView2NavigationCompletedEventHandler>(
                                    [hwnd](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
                                        BOOL success = TRUE;
                                        COREWEBVIEW2_WEB_ERROR_STATUS status = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
                                        if (args && SUCCEEDED(args->get_IsSuccess(&success)) && !success &&
                                            g_navigating_to_daemon.load()) {
                                            args->get_WebErrorStatus(&status);
                                            if (status != COREWEBVIEW2_WEB_ERROR_STATUS_OPERATION_CANCELED) {
                                                start_wsmd_waiter(hwnd);
                                            }
                                        }
                                        return S_OK;
                                    }).Get(),
                                nullptr);

                            // Drag and drop: the page posts dropped files ("install"); a web page
                            // can't see file paths, so the host reads them and hands them back.
                            g_webview->add_WebMessageReceived(
                                Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                    [hwnd](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                                        LPWSTR raw_source = nullptr;
                                        std::wstring source;
                                        if (SUCCEEDED(args->get_Source(&raw_source)) && raw_source) source = raw_source;
                                        CoTaskMemFree(raw_source);
                                        const std::wstring allowed = L"http://127.0.0.1:" + std::to_wstring(g_daemon_port) + L"/";
                                        const bool trusted = source == allowed || source.rfind(allowed + L"#", 0) == 0;
                                        const bool local_splash = source == L"about:blank";
                                        LPWSTR raw_message = nullptr;
                                        if (SUCCEEDED(args->TryGetWebMessageAsString(&raw_message)) && raw_message) {
                                            std::wstring message(raw_message); CoTaskMemFree(raw_message);
                                            if (local_splash && message == L"wsmd:retry") {
                                                start_wsmd_waiter(hwnd);
                                                return S_OK;
                                            }
                                            if (trusted) {
                                                if (message == L"runtime-password:capabilities") {
                                                    send_password_result(L"capabilities", true, "");
                                                    return S_OK;
                                                }
                                                if (message == L"runtime-password:get") {
                                                    std::string password, error;
                                                    bool ok = !g_password_busy && wsm::runtime::read_runtime_password(wsm::core::resolve_wsm_root(), password, error);
                                                    if (g_password_busy) error = "A password change is in progress.";
                                                    send_password_result(L"get", ok, ok ? password : error);
                                                    return S_OK;
                                                }
                                                const std::wstring prefix = L"runtime-password:set:";
                                                if (message.rfind(prefix, 0) == 0) {
                                                    std::wstring proposed = message.substr(prefix.size());
                                                    std::string password;
                                                    for (wchar_t c : proposed) {
                                                        if (c < 32 || c > 126) { send_password_result(L"set", false, "Use standard printable characters without line breaks."); return S_OK; }
                                                        password.push_back(static_cast<char>(c));
                                                    }
                                                    if (g_password_busy.exchange(true)) { send_password_result(L"set", false, "A password change is already in progress."); return S_OK; }
                                                    const std::string root = wsm::core::resolve_wsm_root();
                                                    std::thread([hwnd, root, password] {
                                                        auto* result = new PasswordResult{};
                                                        try {
                                                            result->ok = wsm::runtime::change_runtime_password(root, password, result->error);
                                                        } catch (...) {
                                                            result->ok = false;
                                                            result->error = "The password change stopped unexpectedly. Check the runtime and any pending password file before retrying.";
                                                        }
                                                        if (!PostMessageW(hwnd, kPasswordResult, 0, reinterpret_cast<LPARAM>(result))) delete result;
                                                    }).detach();
                                                    return S_OK;
                                                }
                                            }
                                        }
                                        ComPtr<ICoreWebView2WebMessageReceivedEventArgs2> a2;
                                        ComPtr<ICoreWebView2ObjectCollectionView> objs;
                                        if (FAILED(ComPtr<ICoreWebView2WebMessageReceivedEventArgs>(args).As(&a2)) ||
                                            FAILED(a2->get_AdditionalObjects(&objs)) || !objs) return S_OK;
                                        UINT32 n = 0;
                                        objs->get_Count(&n);
                                        for (UINT32 i = 0; i < n; ++i) {
                                            ComPtr<IUnknown> o;
                                            ComPtr<ICoreWebView2File> file;
                                            LPWSTR path = nullptr;
                                            if (FAILED(objs->GetValueAtIndex(i, &o)) || FAILED(o.As(&file)) ||
                                                FAILED(file->get_Path(&path)) || !path) continue;
                                            std::wstring json = L"{\"installPath\":\"";
                                            for (const wchar_t* c = path; *c; ++c) {
                                                if (*c == L'\\' || *c == L'"') json += L'\\';
                                                json += *c;
                                            }
                                            json += L"\"}";
                                            CoTaskMemFree(path);
                                            if (g_webview) g_webview->PostWebMessageAsJson(json.c_str());
                                        }
                                        return S_OK;
                                    }).Get(),
                                nullptr);

                            if (is_wsmd_healthy(g_daemon_port)) {
                                navigate_to_app();
                            } else {
                                start_wsmd_waiter(hwnd);
                            }
                            return S_OK;
                        }
                    ).Get()
                );
                return S_OK;
            }
        ).Get()
    );

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_webview.Reset();
    g_controller.Reset();
    if (wsa_ok) WSACleanup();
    CoUninitialize();
    return 0;
}
