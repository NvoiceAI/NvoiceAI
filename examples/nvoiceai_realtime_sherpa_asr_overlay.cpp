// Floating caption overlay for the Sherpa ASR example (Windows only).
//
// Two small always-on-top windows show the recognized speech the way
// nvoiceai_realtime_sherpa_asr prints it to the console:
//
//   - Left window : near-end speech (the microphone, after echo cancellation)
//   - Right window: far-end speech (the system audio), in a smaller font
//
// Each window has its own speech recognizer running on its own thread, so both
// update at the same time. The windows stay above other applications and never
// take the keyboard focus away from them.
//
// When enabled in the "output" section of the configuration file, the audio is
// also saved as mic.wav, near.wav, far.wav and mix.wav, like nvoiceai_realtime_simple does.
//
//   - Drag a window to move it
//   - Drag its bottom-right corner to resize it
//   - Click the "x" in its top-right corner to close it (closing both quits)

#define UNICODE
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <sndfile.h>

#include "NvoiceAiSdk.h"
#include "ConfigLoader.h"
#include "SherpaOnnxManager.h"
#include "common.h"

namespace {

const wchar_t kWindowClass[] = L"NvoiceAiCaptionOverlay";
const wchar_t kErrorTitle[] = L"NvoiceAI Captions";
const size_t kMaxLines = 20;                     // finished captions kept, a window shows the latest that fit
const size_t kMaxPendingSamples = 16000 * 30;    // audio waiting for recognition, about 30 s
const BYTE kOpacity = 215;                       // 0 = invisible, 255 = opaque
const COLORREF kBackground = RGB(16, 16, 16);
const COLORREF kTextColor = RGB(255, 255, 255);
const COLORREF kDimColor = RGB(160, 160, 160);   // caption still being spoken, status and controls
const UINT kTopmostIntervalMs = 1000;
const UINT kStartupFailed = WM_APP + 1;

// One caption window together with the speech recognizer that feeds it
struct Channel {
    const wchar_t* title;
    const wchar_t* listening_status;
    int font_size;  // pixels at 100% display scaling

    HWND window = nullptr;
    HFONT font = nullptr;
    std::atomic<bool> closed{false};

    // Captions, shared between the recognition thread and the UI thread
    std::mutex captions_mutex;
    std::deque<std::wstring> lines;  // finished segments, oldest first
    std::wstring partial;            // segment still being spoken
    std::wstring status;             // shown while there is no caption yet
    int segment_index = 0;

    // Audio handed over by the SDK audio thread, waiting for the recognition thread
    std::mutex audio_mutex;
    std::condition_variable audio_ready;
    std::vector<float> pending;

    SherpaOnnxManager asr;
    std::thread recognizer;
};

using Channels = std::array<Channel*, 2>;  // near-end, far-end

// Audio files written by the SDK audio thread; a file that is not open is not written
struct Recordings {
    SNDFILE* mic = nullptr;      // microphone input
    SNDFILE* nearend = nullptr;  // echo-cancelled near-end output
    SNDFILE* farend = nullptr;   // far-end (system audio)
    SNDFILE* mix = nullptr;      // mix of the near-end and far-end outputs
};

Recordings g_recordings;
int g_dpi = 96;
int g_open_windows = 0;
std::atomic<bool> g_recognizing{false};

int Scale(int value) {
    return MulDiv(value, g_dpi, 96);
}

std::wstring Widen(const std::string& utf8) {
    int size = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring wide(size, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), size);
    return wide;
}

void SetStatus(Channel& channel, const wchar_t* status) {
    {
        std::lock_guard<std::mutex> lock(channel.captions_mutex);
        channel.status = status;
    }
    InvalidateRect(channel.window, nullptr, FALSE);
}

// Called from a recognition thread with the text recognized so far in the current segment
void ShowRecognizedText(Channel& channel, std::string text, bool segment_finished) {
    // Lowercase for display like the console example (ASCII only, which keeps UTF-8 intact)
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    }

    {
        std::lock_guard<std::mutex> lock(channel.captions_mutex);
        std::wstring caption;
        if (!text.empty()) {
            caption = std::to_wstring(channel.segment_index) + L": " + Widen(text);
        }

        if (!segment_finished) {
            if (caption == channel.partial) return;
            channel.partial = caption;
        } else {
            if (caption.empty() && channel.partial.empty()) return;
            channel.partial.clear();
            if (!caption.empty()) {
                channel.lines.push_back(caption);
                channel.segment_index++;
                if (channel.lines.size() > kMaxLines) channel.lines.pop_front();
            }
        }
    }
    InvalidateRect(channel.window, nullptr, FALSE);
}

// Recognition thread of one channel: turns the audio queued by the SDK callback into captions
void RecognizeLoop(Channel& channel) {
    std::vector<float> samples;
    std::string last_text;

    for (;;) {
        {
            std::unique_lock<std::mutex> lock(channel.audio_mutex);
            channel.audio_ready.wait(lock, [&] { return !channel.pending.empty() || !g_recognizing; });
            if (!g_recognizing) return;
            samples.clear();
            samples.swap(channel.pending);
        }

        channel.asr.AcceptWaveform(samples.data(), static_cast<int32_t>(samples.size()));
        channel.asr.DecodeUntilReady();
        std::string text = channel.asr.GetResultText();

        if (channel.asr.IsEndpoint()) {
            // End of speech: the segment becomes a finished caption line
            ShowRecognizedText(channel, text, true);
            last_text.clear();
            channel.asr.ResetStream();
        } else if (text != last_text) {
            ShowRecognizedText(channel, text, false);
            last_text = text;
        }
    }
}

void StartRecognizers(const Channels& channels) {
    g_recognizing = true;
    for (Channel* channel : channels) {
        channel->recognizer = std::thread(RecognizeLoop, std::ref(*channel));
    }
}

void StopRecognizers(const Channels& channels) {
    g_recognizing = false;
    for (Channel* channel : channels) {
        { std::lock_guard<std::mutex> lock(channel->audio_mutex); }
        channel->audio_ready.notify_one();
        if (channel->recognizer.joinable()) channel->recognizer.join();
    }
}

void QueueAudio(Channel& channel, const float* samples, size_t frames) {
    if (channel.closed || !samples) return;
    {
        std::lock_guard<std::mutex> lock(channel.audio_mutex);
        // Recognition cannot keep up: skip the backlog rather than fall further and further behind
        if (channel.pending.size() > kMaxPendingSamples) channel.pending.clear();
        channel.pending.insert(channel.pending.end(), samples, samples + frames);
    }
    channel.audio_ready.notify_one();
}

// Creates the audio files in the given directory. Returns an error message, which is empty on success.
std::wstring OpenRecordings(const std::string& directory, int sample_rate) {
    const std::filesystem::path dir = Widen(directory);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    SF_INFO info{};
    info.samplerate = sample_rate;
    info.channels = 1;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;

    const struct { SNDFILE** file; const wchar_t* name; } files[] = {
        {&g_recordings.mic, L"mic.wav"},
        {&g_recordings.nearend, L"near.wav"},
        {&g_recordings.farend, L"far.wav"},
        {&g_recordings.mix, L"mix.wav"},
    };
    for (const auto& entry : files) {
        const std::filesystem::path path = dir / entry.name;
        *entry.file = sf_wchar_open(path.c_str(), SFM_WRITE, &info);
        if (!*entry.file) {
            return L"Failed to create the audio file:\n" + std::filesystem::absolute(path, ec).make_preferred().wstring();
        }
    }
    return L"";
}

void CloseRecordings() {
    for (SNDFILE** file : {&g_recordings.mic, &g_recordings.nearend, &g_recordings.farend, &g_recordings.mix}) {
        if (*file) sf_close(*file);
        *file = nullptr;
    }
}

// Speech recognition callback - integrates ASR into audio processing pipeline.
// It saves the audio when that is enabled, and hands it over to the recognition threads, so
// that neither the audio processing nor the other window ever waits for a recognizer.
void capture_postprocess_callback(
    const float* mic,
    const float* nearend,
    const float* farend,
    const float* mix,
    size_t frames,
    void* user_data) {

    // Write audio data to WAV files
    if (g_recordings.mic && mic) sf_write_float(g_recordings.mic, mic, frames);
    if (g_recordings.nearend && nearend) sf_write_float(g_recordings.nearend, nearend, frames);
    if (g_recordings.farend && farend) sf_write_float(g_recordings.farend, farend, frames);
    if (g_recordings.mix && mix) sf_write_float(g_recordings.mix, mix, frames);

    if (!user_data) return;

    const Channels& channels = *reinterpret_cast<const Channels*>(user_data);
    QueueAudio(*channels[0], nearend, frames);
    QueueAudio(*channels[1], farend, frames);
}

RECT CloseButtonRect(const RECT& client) {
    int size = Scale(24);
    return {client.right - size, client.top, client.right, client.top + size};
}

RECT ResizeGripRect(const RECT& client) {
    int size = Scale(18);
    return {client.right - size, client.bottom - size, client.right, client.bottom};
}

void Paint(HDC dc, const RECT& client, Channel& channel) {
    HBRUSH background = CreateSolidBrush(kBackground);
    FillRect(dc, &client, background);
    DeleteObject(background);

    int saved = SaveDC(dc);
    SelectObject(dc, channel.font);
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
        std::lock_guard<std::mutex> lock(channel.captions_mutex);
        if (!channel.partial.empty()) items.emplace_back(channel.partial, kDimColor);
        for (auto it = channel.lines.rbegin(); it != channel.lines.rend(); ++it) {
            items.emplace_back(*it, kTextColor);
        }
        if (items.empty() && !channel.status.empty()) items.emplace_back(channel.status, kDimColor);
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

    Channel* channel = reinterpret_cast<Channel*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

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
            if (drag == Drag::None || GetCapture() != hwnd) break;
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
            if (!channel) break;
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            RECT client;
            GetClientRect(hwnd, &client);

            // Draw off-screen first to avoid flicker
            HDC buffer_dc = CreateCompatibleDC(dc);
            HBITMAP buffer = CreateCompatibleBitmap(dc, client.right, client.bottom);
            HGDIOBJ old_bitmap = SelectObject(buffer_dc, buffer);
            Paint(buffer_dc, client, *channel);
            BitBlt(dc, 0, 0, client.right, client.bottom, buffer_dc, 0, 0, SRCCOPY);
            SelectObject(buffer_dc, old_bitmap);
            DeleteObject(buffer);
            DeleteDC(buffer_dc);

            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_CLOSE:
            // Closing a window stops its recognition; the windows are destroyed by WinMain
            // once the audio processing has stopped
            if (channel && !channel->closed.exchange(true)) {
                ShowWindow(hwnd, SW_HIDE);
                if (--g_open_windows == 0) PostQuitMessage(0);
            }
            return 0;

        case kStartupFailed:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

bool CreateOverlay(HINSTANCE instance, Channel& channel, int x, int y, int width, int height) {
    // Microsoft YaHei UI covers Latin and Chinese itself, so both render with one consistent weight
    channel.font = CreateFontW(-Scale(channel.font_size), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                               OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                               DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");

    // TOPMOST keeps it above other applications, NOACTIVATE keeps the focus in them,
    // LAYERED makes it translucent and APPWINDOW gives it a taskbar button
    channel.window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_APPWINDOW,
                                     kWindowClass, channel.title, WS_POPUP | WS_SYSMENU,
                                     x, y, width, height, nullptr, nullptr, instance, nullptr);
    if (!channel.window) return false;

    SetWindowLongPtrW(channel.window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&channel));
    SetLayeredWindowAttributes(channel.window, 0, kOpacity, LWA_ALPHA);
    SetTimer(channel.window, 1, kTopmostIntervalMs, nullptr);
    g_open_windows++;
    SetStatus(channel, L"Loading speech model...");
    ShowWindow(channel.window, SW_SHOWNOACTIVATE);
    UpdateWindow(channel.window);
    return true;
}

bool CreateOverlays(HINSTANCE instance, const Channels& channels) {
    g_dpi = static_cast<int>(GetDpiForSystem());

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = OverlayProc;
    wc.hInstance = instance;
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&wc)) return false;

    // Start like subtitles: side by side, centered near the bottom of the primary screen
    RECT work;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int work_width = work.right - work.left;
    int gap = Scale(16);
    int width = std::min(Scale(560), (work_width - gap) / 2);
    int height = Scale(140);
    int x = work.left + (work_width - 2 * width - gap) / 2;
    int y = work.bottom - height - Scale(60);

    for (Channel* channel : channels) {
        if (!CreateOverlay(instance, *channel, x, y, width, height)) return false;
        x += width + gap;
    }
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

// Loads the speech models and starts the real-time audio processing.
// Returns an error message, which is empty on success.
std::wstring StartRecognition(const std::string& config_file_path, const Channels& channels,
                              std::unique_ptr<NvoiceAiSdk>& sdk) {
    // Load configuration
    if (!ConfigLoader::load(config_file_path)) {
        return L"Failed to load the configuration file:\n" + Widen(config_file_path);
    }
    const auto& sherpa_config = ConfigLoader::getSherpaOnnxConfig();
    if (!sherpa_config.enabled) {
        return L"Speech recognition (sherpa_onnx) is disabled in:\n" + Widen(config_file_path);
    }

    // Initialize one ASR manager per window, so that they can recognize at the same time
    for (Channel* channel : channels) {
        if (!channel->asr.Init(sherpa_config)) {
            return L"Failed to initialize SherpaOnnx ASR.\nCheck that the model files are in:\n" +
                   Widen(sherpa_config.model_dir);
        }
    }

    // Create SDK instance and initialize audio processing (AEC/NS/Gain) from the configuration file
    sdk = std::make_unique<NvoiceAiSdk>(config_file_path);
    sdk->setLoggingLevel(LOGGING_LEVEL);
    if (!sdk->initAudioProcessing(config_file_path)) {
        return L"Failed to initialize audio processing";
    }

    // Save the audio at its different stages when enabled in the "output" configuration
    const auto& output_config = ConfigLoader::getOutputConfig();
    if (output_config.save_audio_files_enabled) {
        std::wstring error = OpenRecordings(output_config.save_audio_files_directory, sdk->sampleRate());
        if (!error.empty()) return error;
    }

    // Start real-time audio processing with ASR callback
    StartRecognizers(channels);
    if (!sdk->start(capture_postprocess_callback, const_cast<Channels*>(&channels))) {
        return L"Failed to start audio capture.\nCheck the microphone in Windows Sound settings.";
    }
    for (Channel* channel : channels) {
        SetStatus(*channel, channel->listening_status);
    }
    return L"";
}

int Fail(const std::wstring& message) {
    MessageBoxW(nullptr, message.c_str(), kErrorTitle, MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
    return -1;
}

}  // namespace

int WINAPI WinMain(HINSTANCE instance, HINSTANCE, LPSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_SYSTEM_AWARE);

    if (__argc > 2) {
        return Fail(L"Usage: nvoiceai_realtime_sherpa_asr_overlay [config_file_path]");
    }
    std::string config_file_path = (__argc == 2) ? __argv[1] : "configs/config_sherpa_asr_overlay.json";
    EnterSdkFolder(config_file_path);

    // The system audio usually speaks much more than the user, so its captions are smaller
    Channel nearend{L"NvoiceAI Captions - Microphone", L"Listening to the microphone...", 20};
    Channel farend{L"NvoiceAI Captions - System audio", L"Listening to the system audio...", 15};
    const Channels channels{&nearend, &farend};
    std::unique_ptr<NvoiceAiSdk> sdk;

    if (!CreateOverlays(instance, channels)) {
        return Fail(L"Failed to create the caption windows");
    }

    // Load the models in the background, so that the windows are usable right away
    std::wstring error;
    std::thread startup([&] {
        error = StartRecognition(config_file_path, channels, sdk);
        if (!error.empty()) PostMessageW(nearend.window, kStartupFailed, 0, 0);
    });

    // Run until the windows are closed
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    startup.join();
    if (sdk) sdk->stop();
    // Destroying the SDK ends its device monitoring too, so no more audio can arrive while the files close
    sdk.reset();
    CloseRecordings();
    StopRecognizers(channels);
    for (Channel* channel : channels) {
        DestroyWindow(channel->window);
        DeleteObject(channel->font);
    }
    return error.empty() ? 0 : Fail(error);
}
