// Floating caption overlay for the Sherpa ASR example (Windows only).
//
// A small always-on-top window shows the recognized speech the way
// nvoiceai_realtime_sherpa_asr prints it to the console. It stays above other
// applications and never takes the keyboard focus away from them.
//
//   - Drag the window to move it
//   - Drag the bottom-right corner to resize it
//   - Click the "x" in the top-right corner to quit

#define UNICODE
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>

#include <algorithm>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "NvoiceAiSdk.h"
#include "ConfigLoader.h"
#include "SherpaOnnxManager.h"
#include "common.h"

namespace {

const wchar_t kTitle[] = L"NvoiceAI Captions";
const wchar_t kWindowClass[] = L"NvoiceAiCaptionOverlay";
const size_t kMaxLines = 20;                    // finished captions kept, the window shows the latest that fit
const BYTE kOpacity = 215;                      // 0 = invisible, 255 = opaque
const COLORREF kBackground = RGB(16, 16, 16);
const COLORREF kTextColor = RGB(255, 255, 255);
const COLORREF kDimColor = RGB(160, 160, 160);  // caption still being spoken, status and controls
const UINT kTopmostIntervalMs = 1000;

struct Captions {
    std::mutex mutex;
    std::deque<std::wstring> lines;  // finished segments, oldest first
    std::wstring partial;            // segment still being spoken
    std::wstring status;             // shown while there is no caption yet
    int segment_index = 0;
};

Captions g_captions;
HWND g_window = nullptr;
HFONT g_font = nullptr;
int g_dpi = 96;

int Scale(int value) {
    return MulDiv(value, g_dpi, 96);
}

std::wstring Widen(const std::string& utf8) {
    int size = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring wide(size, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), size);
    return wide;
}

void SetStatus(const wchar_t* status) {
    {
        std::lock_guard<std::mutex> lock(g_captions.mutex);
        g_captions.status = status;
    }
    InvalidateRect(g_window, nullptr, FALSE);
}

// Called from the SDK audio thread with the text recognized so far in the current segment
void ShowRecognizedText(std::string text, bool segment_finished) {
    // Lowercase for display like the console example (ASCII only, which keeps UTF-8 intact)
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    }

    {
        std::lock_guard<std::mutex> lock(g_captions.mutex);
        std::wstring caption;
        if (!text.empty()) {
            caption = std::to_wstring(g_captions.segment_index) + L": " + Widen(text);
        }

        if (!segment_finished) {
            if (caption == g_captions.partial) return;
            g_captions.partial = caption;
        } else {
            if (caption.empty() && g_captions.partial.empty()) return;
            g_captions.partial.clear();
            if (!caption.empty()) {
                g_captions.lines.push_back(caption);
                g_captions.segment_index++;
                if (g_captions.lines.size() > kMaxLines) g_captions.lines.pop_front();
            }
        }
    }
    InvalidateRect(g_window, nullptr, FALSE);
}

// Speech recognition callback - integrates ASR into audio processing pipeline
void capture_postprocess_callback(
    const float* mic,
    const float* nearend,
    const float* farend,
    const float* mix,
    size_t frames,
    void* user_data) {

    if (!user_data) return;

    SherpaOnnxManager* asr_manager = reinterpret_cast<SherpaOnnxManager*>(user_data);

    // Accept the processed near-end audio for speech recognition
    asr_manager->AcceptWaveform(nearend, static_cast<int32_t>(frames));
    asr_manager->DecodeUntilReady();

    static std::string last_text;  // only used by the audio thread
    std::string text = asr_manager->GetResultText();

    if (asr_manager->IsEndpoint()) {
        // End of speech: the segment becomes a finished caption line
        ShowRecognizedText(text, true);
        last_text.clear();
        asr_manager->ResetStream();
    } else if (text != last_text) {
        ShowRecognizedText(text, false);
        last_text = text;
    }
}

RECT CloseButtonRect(const RECT& client) {
    int size = Scale(24);
    return {client.right - size, client.top, client.right, client.top + size};
}

RECT ResizeGripRect(const RECT& client) {
    int size = Scale(18);
    return {client.right - size, client.bottom - size, client.right, client.bottom};
}

void Paint(HDC dc, const RECT& client) {
    HBRUSH background = CreateSolidBrush(kBackground);
    FillRect(dc, &client, background);
    DeleteObject(background);

    int saved = SaveDC(dc);
    SelectObject(dc, g_font);
    SetBkMode(dc, TRANSPARENT);

    // Close button and resize grip
    SetTextColor(dc, kDimColor);
    RECT close = CloseButtonRect(client);
    DrawTextW(dc, L"\u00D7", 1, &close, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    HPEN pen = CreatePen(PS_SOLID, Scale(1), kDimColor);
    SelectObject(dc, pen);
    for (int i = 1; i <= 3; ++i) {
        int margin = Scale(4);
        int offset = margin + Scale(4) * i;
        MoveToEx(dc, client.right - offset, client.bottom - margin, nullptr);
        LineTo(dc, client.right - margin, client.bottom - offset);
    }

    // Newest text first: it is drawn at the bottom and older lines stack up above it
    std::vector<std::pair<std::wstring, COLORREF>> items;
    {
        std::lock_guard<std::mutex> lock(g_captions.mutex);
        if (!g_captions.partial.empty()) items.emplace_back(g_captions.partial, kDimColor);
        for (auto it = g_captions.lines.rbegin(); it != g_captions.lines.rend(); ++it) {
            items.emplace_back(*it, kTextColor);
        }
        if (items.empty() && !g_captions.status.empty()) items.emplace_back(g_captions.status, kDimColor);
    }

    int padding = Scale(12);
    RECT area{client.left + padding, client.top + padding, client.right - Scale(24), client.bottom - padding};
    IntersectClipRect(dc, area.left, area.top, area.right, area.bottom);

    int y = area.bottom;
    for (size_t i = 0; i < items.size(); ++i) {
        const std::wstring& text = items[i].first;
        RECT measure{area.left, 0, area.right, 0};
        int height = DrawTextW(dc, text.c_str(), static_cast<int>(text.size()), &measure,
                               DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
        // Older lines are shown only when they fit completely; the newest one always is
        if (i > 0 && y - height < area.top) break;

        y -= height;
        RECT line{area.left, y, area.right, y + height};
        SetTextColor(dc, items[i].second);
        DrawTextW(dc, text.c_str(), static_cast<int>(text.size()), &line, DT_WORDBREAK | DT_NOPREFIX);
        y -= Scale(4);
    }

    RestoreDC(dc, saved);
    DeleteObject(pen);
}

LRESULT CALLBACK OverlayProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    enum class Drag { None, Move, Resize };
    static Drag drag = Drag::None;
    static POINT drag_start;  // screen position of the mouse when the drag began
    static RECT drag_rect;    // window rectangle when the drag began

    switch (msg) {
        case WM_MOUSEACTIVATE:
            // Keep the focus in the application underneath (e.g. a game)
            return MA_NOACTIVATE;

        case WM_LBUTTONDOWN: {
            POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            RECT client;
            GetClientRect(hwnd, &client);
            RECT close = CloseButtonRect(client);
            RECT grip = ResizeGripRect(client);
            if (PtInRect(&close, pt)) {
                PostMessageW(hwnd, WM_CLOSE, 0, 0);
                return 0;
            }
            drag = PtInRect(&grip, pt) ? Drag::Resize : Drag::Move;
            ClientToScreen(hwnd, &pt);
            drag_start = pt;
            GetWindowRect(hwnd, &drag_rect);
            SetCapture(hwnd);
            return 0;
        }

        case WM_MOUSEMOVE: {
            if (drag == Drag::None) break;
            POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            ClientToScreen(hwnd, &pt);
            int dx = pt.x - drag_start.x;
            int dy = pt.y - drag_start.y;
            if (drag == Drag::Move) {
                SetWindowPos(hwnd, nullptr, drag_rect.left + dx, drag_rect.top + dy, 0, 0,
                             SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            } else {
                int width = std::max(Scale(200), static_cast<int>(drag_rect.right - drag_rect.left) + dx);
                int height = std::max(Scale(60), static_cast<int>(drag_rect.bottom - drag_rect.top) + dy);
                SetWindowPos(hwnd, nullptr, 0, 0, width, height, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
            return 0;
        }

        case WM_LBUTTONUP:
            if (drag != Drag::None) ReleaseCapture();
            return 0;

        case WM_CAPTURECHANGED:
            drag = Drag::None;
            return 0;

        case WM_SETCURSOR: {
            if (LOWORD(lparam) != HTCLIENT) break;
            POINT pt;
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            RECT client;
            GetClientRect(hwnd, &client);
            RECT close = CloseButtonRect(client);
            RECT grip = ResizeGripRect(client);
            LPCWSTR cursor = PtInRect(&close, pt) ? IDC_ARROW : PtInRect(&grip, pt) ? IDC_SIZENWSE : IDC_SIZEALL;
            SetCursor(LoadCursorW(nullptr, cursor));
            return TRUE;
        }

        case WM_TIMER:
            // Other always-on-top windows (e.g. full-screen players) can cover the overlay, so re-raise it
            SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            return 0;

        case WM_SIZE:
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            RECT client;
            GetClientRect(hwnd, &client);

            // Draw off-screen first to avoid flicker
            HDC buffer_dc = CreateCompatibleDC(dc);
            HBITMAP buffer = CreateCompatibleBitmap(dc, client.right, client.bottom);
            HGDIOBJ old_bitmap = SelectObject(buffer_dc, buffer);
            Paint(buffer_dc, client);
            BitBlt(dc, 0, 0, client.right, client.bottom, buffer_dc, 0, 0, SRCCOPY);
            SelectObject(buffer_dc, old_bitmap);
            DeleteObject(buffer);
            DeleteDC(buffer_dc);

            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_CLOSE:
            // The window is destroyed by WinMain once the audio processing has stopped
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

bool CreateOverlay(HINSTANCE instance) {
    g_dpi = static_cast<int>(GetDpiForSystem());
    // Microsoft YaHei UI covers Latin and Chinese itself, so both render with one consistent weight
    g_font = CreateFontW(-Scale(20), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                         OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                         DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = OverlayProc;
    wc.hInstance = instance;
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&wc)) return false;

    // Start like subtitles: centered near the bottom of the primary screen
    RECT work;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int width = std::min(Scale(720), static_cast<int>(work.right - work.left));
    int height = Scale(140);
    int x = work.left + (work.right - work.left - width) / 2;
    int y = work.bottom - height - Scale(60);

    // TOPMOST keeps it above other applications, NOACTIVATE keeps the focus in them,
    // LAYERED makes it translucent and APPWINDOW gives it a taskbar button
    g_window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_APPWINDOW,
                               kWindowClass, kTitle, WS_POPUP | WS_SYSMENU,
                               x, y, width, height, nullptr, nullptr, instance, nullptr);
    if (!g_window) return false;

    SetLayeredWindowAttributes(g_window, 0, kOpacity, LWA_ALPHA);
    SetTimer(g_window, 1, kTopmostIntervalMs, nullptr);
    ShowWindow(g_window, SW_SHOWNOACTIVATE);
    UpdateWindow(g_window);
    return true;
}

// The configuration and model paths are relative to the SDK folder. When started from
// elsewhere (e.g. double-clicked in build\Release), look for that folder above the executable.
void EnterSdkFolder(const std::filesystem::path& config_file) {
    std::error_code ec;
    if (config_file.is_absolute() || std::filesystem::exists(config_file, ec)) return;

    wchar_t exe[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return;
    for (std::filesystem::path dir = std::filesystem::path(exe).parent_path();; dir = dir.parent_path()) {
        if (std::filesystem::exists(dir / config_file, ec)) {
            SetCurrentDirectoryW(dir.c_str());
            return;
        }
        if (!dir.has_relative_path()) return;
    }
}

int Fail(const std::wstring& message) {
    if (g_window) ShowWindow(g_window, SW_HIDE);
    MessageBoxW(nullptr, message.c_str(), kTitle, MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
    return -1;
}

}  // namespace

int WINAPI WinMain(HINSTANCE instance, HINSTANCE, LPSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_SYSTEM_AWARE);

    if (__argc > 2) {
        return Fail(L"Usage: nvoiceai_realtime_sherpa_asr_overlay [config_file_path]");
    }
    std::string config_file_path = (__argc == 2) ? __argv[1] : "configs/config_sherpa_asr.json";
    EnterSdkFolder(config_file_path);

    if (!CreateOverlay(instance)) {
        return Fail(L"Failed to create the caption window");
    }
    SetStatus(L"Loading speech model...");
    UpdateWindow(g_window);

    // Load configuration
    if (!ConfigLoader::load(config_file_path)) {
        return Fail(L"Failed to load the configuration file:\n" + Widen(config_file_path));
    }
    const auto& sherpa_config = ConfigLoader::getSherpaOnnxConfig();
    if (!sherpa_config.enabled) {
        return Fail(L"Speech recognition (sherpa_onnx) is disabled in:\n" + Widen(config_file_path));
    }

    // Initialize ASR manager
    SherpaOnnxManager asr_manager;
    if (!asr_manager.Init(sherpa_config)) {
        return Fail(L"Failed to initialize SherpaOnnx ASR.\nCheck that the model files are in:\n" +
                    Widen(sherpa_config.model_dir));
    }

    // Create SDK instance and initialize audio processing (AEC/NS/Gain) from the configuration file
    NvoiceAiSdk sdk(config_file_path);
    sdk.setLoggingLevel(LOGGING_LEVEL);
    if (!sdk.initAudioProcessing(config_file_path)) {
        return Fail(L"Failed to initialize audio processing");
    }

    // Start real-time audio processing with ASR callback
    if (!sdk.start(capture_postprocess_callback, &asr_manager)) {
        return Fail(L"Failed to start audio capture.\nCheck the microphone in Windows Sound settings.");
    }
    SetStatus(L"Listening...");

    // Run until the window is closed
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    sdk.stop();
    DestroyWindow(g_window);
    DeleteObject(g_font);
    return 0;
}
