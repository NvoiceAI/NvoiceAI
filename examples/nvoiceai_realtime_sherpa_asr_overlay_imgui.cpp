// Cross-platform floating caption overlay for Sherpa ASR using Dear ImGui
// 
// Two small always-on-top windows show recognized speech:
//   - Left window : near-end speech (microphone, after echo cancellation)
//   - Right window: far-end speech (system audio), in a smaller font
//
// Works on Windows, macOS, and Linux using Dear ImGui and GLFW/SDL2 backends
//
// User interactions:
//   - Drag window to move it
//   - Drag bottom-right corner to resize (ImGui default)
//   - Click "x" in top-right corner to close window
//   - Closing both windows quits the program
//
// When enabled in config.json, audio is saved as mic.wav, near.wav, far.wav and mix.wav

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstdio>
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

// Dear ImGui headers
#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl3.h>
#include <GLFW/glfw3.h>

#include <glm/glm.hpp>

namespace {

// Window state for near-end and far-end caption windows
struct CaptionWindowState {
    std::string title;
    ImVec2 position;
    ImVec2 size;
    std::deque<std::string> lines;
    std::string partial;  // In-progress (not yet final) recognition text
    std::mutex lines_mutex;
    bool is_open{true};
    ImFont* font{nullptr};
    float font_scale{1.0f};
};

struct RecognitionState {
    CaptionWindowState near_window;
    CaptionWindowState far_window;
};

// Context passed to the SDK audio callback (lives for the whole run)
struct AsrContext {
    SherpaOnnxManager* near_asr{nullptr};
    SherpaOnnxManager* far_asr{nullptr};
    CaptionWindowState* near_window{nullptr};
    CaptionWindowState* far_window{nullptr};
};

constexpr int MAX_CAPTION_LINES = 20;
constexpr int MAX_CAPTION_LENGTH = 256;

// Add text to caption window, managing scrolling
void AddCaption(CaptionWindowState& window, const std::string& text) {
    std::lock_guard<std::mutex> lock(window.lines_mutex);
    
    if (window.lines.size() >= MAX_CAPTION_LINES) {
        window.lines.pop_front();
    }
    
    std::string trimmed = text;
    trimmed.erase(0, trimmed.find_first_not_of(" \n\r\t"));
    trimmed.erase(trimmed.find_last_not_of(" \n\r\t") + 1);
    
    if (!trimmed.empty()) {
        window.lines.push_back(trimmed);
    }
}

// Clear captions
void ClearCaptions(CaptionWindowState& window) {
    std::lock_guard<std::mutex> lock(window.lines_mutex);
    window.lines.clear();
    window.partial.clear();
}

// Render caption window with ImGui. apply_layout forces the stored position/size this frame.
void RenderCaptionWindow(CaptionWindowState& window, bool apply_layout = false) {
    if (!window.is_open) return;
    
    const ImGuiCond cond = apply_layout ? ImGuiCond_Always : ImGuiCond_FirstUseEver;
    ImGui::SetNextWindowPos(window.position, cond);
    ImGui::SetNextWindowSize(window.size, cond);
    ImGui::SetNextWindowBgAlpha(0.35f);  // Mostly transparent so the overlay can sit over other apps
    
    // Resizable (no AlwaysAutoResize, which would ignore the size); stays below the board handles
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoBringToFrontOnFocus;
    
    if (ImGui::Begin(window.title.c_str(), &window.is_open, flags)) {
        // Store position and size for next frame
        window.position = ImGui::GetWindowPos();
        window.size = ImGui::GetWindowSize();
        
        // Scale the text so captions are readable
        ImGui::SetWindowFontScale(window.font_scale);
        
        {
            std::lock_guard<std::mutex> lock(window.lines_mutex);
            
            if (window.lines.empty() && window.partial.empty()) {
                ImGui::TextDisabled("Waiting for speech...");
            } else {
                for (const auto& line : window.lines) {
                    ImGui::TextWrapped("%s", line.c_str());
                }
                if (!window.partial.empty()) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.6f, 0.9f, 1.0f, 1.0f));
                    ImGui::TextWrapped("%s", window.partial.c_str());
                    ImGui::PopStyleColor();
                }
            }
        }
        
        // Keep the newest text visible
        ImGui::SetScrollHereY(1.0f);
        ImGui::SetWindowFontScale(1.0f);
    }
    ImGui::End();
}

// Sentence case for English output: "HELLO WORLD. I AM HERE" -> "Hello world. I am here"
// Non-ASCII (e.g. Chinese) bytes are left unchanged.
std::string ToSentenceCase(std::string text) {
    bool sentence_start = true;
    for (size_t i = 0; i < text.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(text[i]);
        if (std::isalpha(c)) {
            bool prev_alpha = i > 0 && std::isalpha(static_cast<unsigned char>(text[i - 1]));
            bool next_alpha = i + 1 < text.size() && std::isalpha(static_cast<unsigned char>(text[i + 1]));
            if ((c == 'I' || c == 'i') && !prev_alpha && !next_alpha) {
                text[i] = 'I';  // Standalone pronoun "I"
            } else if (sentence_start) {
                text[i] = static_cast<char>(std::toupper(c));
            } else {
                text[i] = static_cast<char>(std::tolower(c));
            }
            sentence_start = false;
        } else if (c == '.' || c == '!' || c == '?') {
            sentence_start = true;
        }
    }
    return text;
}

// Feed one frame to a recognizer: show live partial text, commit the segment at each endpoint
void RecognizeFrame(SherpaOnnxManager& asr, const float* samples, size_t frames,
                    CaptionWindowState& window) {
    asr.AcceptWaveform(samples, static_cast<int32_t>(frames));
    asr.DecodeUntilReady();

    std::string text = ToSentenceCase(asr.GetResultText());
    {
        std::lock_guard<std::mutex> lock(window.lines_mutex);
        window.partial = text;
    }

    if (asr.IsEndpoint()) {
        AddCaption(window, text);
        {
            std::lock_guard<std::mutex> lock(window.lines_mutex);
            window.partial.clear();
        }
        asr.ResetStream();
    }
}

// SDK audio callback (runs on the audio thread), same pipeline as nvoiceai_realtime_sherpa_asr.c
void OnAudioFrame(const float* mic, const float* nearend, const float* farend,
                  const float* mix, size_t frameSize, void* user_data) {
    (void)mic;
    (void)mix;
    auto* ctx = static_cast<AsrContext*>(user_data);
    if (!ctx) return;
    if (nearend) RecognizeFrame(*ctx->near_asr, nearend, frameSize, *ctx->near_window);
    if (farend) RecognizeFrame(*ctx->far_asr, farend, frameSize, *ctx->far_window);
}

// Initialize ImGui with platform-specific backend
bool InitializeImGui(GLFWwindow* window) {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    
    ImGui::StyleColorsDark();
    
    // Highlight caption window edges so they can be found and resized/moved
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowBorderSize = 3.0f;
    style.WindowRounding = 0.0f;  // Square edges so the two windows attach without gaps
    style.Colors[ImGuiCol_Border] = ImVec4(1.0f, 0.55f, 0.0f, 1.0f);
    style.Colors[ImGuiCol_ResizeGrip] = ImVec4(1.0f, 0.55f, 0.0f, 0.8f);
    style.Colors[ImGuiCol_ResizeGripHovered] = ImVec4(1.0f, 0.7f, 0.3f, 1.0f);
    style.Colors[ImGuiCol_ResizeGripActive] = ImVec4(1.0f, 0.85f, 0.5f, 1.0f);
    style.Colors[ImGuiCol_TitleBgActive] = ImVec4(0.85f, 0.4f, 0.0f, 0.9f);
    style.Colors[ImGuiCol_TitleBg] = ImVec4(0.55f, 0.25f, 0.0f, 0.6f);
    
    // Load a CJK-capable font; the built-in ImGui font has no Chinese glyphs ("????")
    const std::vector<std::string> cjk_font_paths = {
        // macOS
        "/System/Library/Fonts/PingFang.ttc",
        "/System/Library/Fonts/STHeiti Medium.ttc",
        "/System/Library/Fonts/Hiragino Sans GB.ttc",
        // Windows
        "C:/Windows/Fonts/msyh.ttc",
        "C:/Windows/Fonts/simhei.ttf",
        // Linux
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
    };
    for (const auto& path : cjk_font_paths) {
        if (!std::filesystem::exists(path)) continue;
        ImFont* font = io.Fonts->AddFontFromFileTTF(
            path.c_str(), 36.0f, nullptr, io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
        if (font) {
            io.FontDefault = font;
            break;
        }
    }
    if (io.FontDefault == nullptr || io.FontDefault == io.Fonts->Fonts[0]) {
        fprintf(stderr, "Warning: no CJK font found; Chinese text will show as '?'\n");
    }
    
    // Setup platform/renderer backends
    ImGui_ImplGlfw_InitForOpenGL(window, true);
    
#ifdef __APPLE__
    const char* glsl_version = "#version 150";
#else
    const char* glsl_version = "#version 130";
#endif
    ImGui_ImplOpenGL3_Init(glsl_version);
    
    return true;
}

void CleanupImGui() {
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
}

}  // namespace

int main(int argc, char* argv[]) {
    // Parse command line arguments
    // Default config: configs/config_sherpa_asr_overlay.json
    // Usage: nvoiceai_realtime_sherpa_asr_overlay_imgui [path_to_config]
    std::string config_file = "configs/config_sherpa_asr_overlay.json";
    if (argc > 1) {
        config_file = argv[1];
    }
    
    // Load configuration
    if (!ConfigLoader::load(config_file)) {
        fprintf(stderr, "Failed to load configuration from %s\n", config_file.c_str());
        fprintf(stderr, "Usage: nvoiceai_realtime_sherpa_asr_overlay_imgui [config_file]\n");
        fprintf(stderr, "Default: configs/config_sherpa_asr_overlay.json\n");
        return 1;
    }
    
    // Create SDK with config (C++ API)
    auto sdk = std::make_unique<NvoiceAiSdk>(config_file);
    
    // Initialize audio processing
    if (!sdk->initAudioProcessing(config_file)) {
        fprintf(stderr, "Failed to initialize audio processing\n");
        return 1;
    }
    
    // Initialize Sherpa ONNX recognizers: one for near-end, one for far-end
    auto near_asr = std::make_unique<SherpaOnnxManager>();
    auto far_asr = std::make_unique<SherpaOnnxManager>();
    if (!near_asr->Init(ConfigLoader::getSherpaOnnxConfig()) ||
        !far_asr->Init(ConfigLoader::getSherpaOnnxConfig())) {
        fprintf(stderr, "Failed to initialize Sherpa ONNX recognizer\n");
        return 1;
    }
    
    // Setup GLFW
    if (!glfwInit()) {
        fprintf(stderr, "Failed to initialize GLFW\n");
        return 1;
    }
    
    // GL 3.3 + GLSL 150
#ifdef __APPLE__
    const char* glsl_version = "#version 150";
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 2);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GL_TRUE);
#else
    const char* glsl_version = "#version 130";
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);
#endif
    
    // Overlay window: transparent background, always on top, resizable and movable (OS title bar)
    glfwWindowHint(GLFW_TRANSPARENT_FRAMEBUFFER, GLFW_TRUE);
    glfwWindowHint(GLFW_DECORATED, GLFW_TRUE);
    glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);
    glfwWindowHint(GLFW_FLOATING, GLFW_TRUE);
    
    // Create the window for the GL context (visible: it is the caption overlay)
    GLFWwindow* window = glfwCreateWindow(1280, 720, "NvoiceAI Captions", NULL, NULL);
    if (!window) {
        fprintf(stderr, "Failed to create GLFW window\n");
        glfwTerminate();
        return 1;
    }
    
    glfwMakeContextCurrent(window);
    glfwSetWindowPos(window, 100, 40);  // Initial position; move/resize with the title bar and edges
    glfwSwapInterval(1);  // Enable vsync
    
    // Setup ImGui
    if (!InitializeImGui(window)) {
        fprintf(stderr, "Failed to initialize ImGui\n");
        glfwDestroyWindow(window);
        glfwTerminate();
        return 1;
    }
    
    // Create recognition state
    RecognitionState recognition_state;
    recognition_state.near_window.title = "Near-End Speech";
    recognition_state.near_window.position = {100, 100};
    recognition_state.near_window.size = {760, 640};
    recognition_state.near_window.font_scale = 1.0f;   // 36 px base font
    
    recognition_state.far_window.title = "Far-End Speech";
    recognition_state.far_window.position = {880, 100};
    recognition_state.far_window.size = {640, 480};
    recognition_state.far_window.font_scale = 0.75f;
    
    // Start audio processing with the ASR callback
    AsrContext asr_ctx;
    asr_ctx.near_asr = near_asr.get();
    asr_ctx.far_asr = far_asr.get();
    asr_ctx.near_window = &recognition_state.near_window;
    asr_ctx.far_window = &recognition_state.far_window;

    std::atomic<bool> audio_running{false};
    if (!sdk->start(OnAudioFrame, &asr_ctx)) {
        fprintf(stderr, "Failed to start audio processing\n");
    } else {
        audio_running.store(true);
    }
    
    // Main loop
    bool show_demo_window = false;
    ImVec4 clear_color = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);  // Fully transparent background
    
    while (!glfwWindowShouldClose(window)) {
        glfwPollEvents();
        
        // Start ImGui frame
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();
        
        // Attach the two caption windows to the background: equal halves, no gap.
        // Re-applied whenever the background size changes (including at startup).
        // After that, the user can still move and resize each caption window.
        static ImVec2 last_board_size(-1.0f, -1.0f);
        const ImVec2 board_size = ImGui::GetIO().DisplaySize;
        const bool relayout = (board_size.x != last_board_size.x || board_size.y != last_board_size.y);
        if (relayout) {
            last_board_size = board_size;
            const float half = std::floor(board_size.x / 2.0f);
            recognition_state.near_window.position = ImVec2(0.0f, 0.0f);
            recognition_state.near_window.size = ImVec2(half, board_size.y);
            recognition_state.far_window.position = ImVec2(half, 0.0f);
            recognition_state.far_window.size = ImVec2(half, board_size.y);
        }
        RenderCaptionWindow(recognition_state.near_window, relayout);
        RenderCaptionWindow(recognition_state.far_window, relayout);

        // Board handles, drawn on top of the caption windows as small tiles:
        // top-left tile moves the background window, bottom-right tile resizes it
        {
            static bool moving = false;
            static bool resizing = false;
            static int start_win_x = 0, start_win_y = 0, start_win_w = 0, start_win_h = 0;
            static double start_sx = 0.0, start_sy = 0.0;  // Mouse position in screen coordinates
            const float tile = 28.0f;
            ImGuiIO& io = ImGui::GetIO();

            // Current window geometry and mouse position in screen coordinates
            int cur_x = 0, cur_y = 0, cur_w = 0, cur_h = 0;
            glfwGetWindowPos(window, &cur_x, &cur_y);
            glfwGetWindowSize(window, &cur_w, &cur_h);
            const double mouse_sx = cur_x + io.MousePos.x;
            const double mouse_sy = cur_y + io.MousePos.y;

            const ImGuiWindowFlags tile_flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                                ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                                ImGuiWindowFlags_NoBringToFrontOnFocus;
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
            ImGui::SetNextWindowBgAlpha(0.0f);

            // Move tile (top-left)
            ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
            ImGui::SetNextWindowSize(ImVec2(tile, tile));
            ImGui::Begin("##move_tile", nullptr, tile_flags);
            ImGui::InvisibleButton("##move", ImVec2(tile, tile));
            if (ImGui::IsItemActivated()) {
                moving = true;
                start_win_x = cur_x;
                start_win_y = cur_y;
                start_sx = mouse_sx;
                start_sy = mouse_sy;
            }
            {
                ImDrawList* dl = ImGui::GetWindowDrawList();
                const ImVec2 p = ImGui::GetWindowPos();
                for (int i = 0; i < 3; ++i) {
                    const float y = p.y + 9.0f + i * 5.0f;
                    dl->AddLine(ImVec2(p.x + 6.0f, y), ImVec2(p.x + tile - 6.0f, y),
                                IM_COL32(255, 140, 0, 220), 2.0f);
                }
            }
            ImGui::End();

            // Resize tile (bottom-right)
            ImGui::SetNextWindowPos(ImVec2(board_size.x - tile, board_size.y - tile));
            ImGui::SetNextWindowSize(ImVec2(tile, tile));
            ImGui::Begin("##resize_tile", nullptr, tile_flags);
            ImGui::InvisibleButton("##resize", ImVec2(tile, tile));
            if (ImGui::IsItemActivated()) {
                resizing = true;
                start_win_w = cur_w;
                start_win_h = cur_h;
                start_sx = mouse_sx;
                start_sy = mouse_sy;
            }
            {
                ImDrawList* dl = ImGui::GetWindowDrawList();
                const ImVec2 p = ImGui::GetWindowPos();
                dl->AddLine(ImVec2(p.x + tile - 8.0f, p.y + tile - 2.0f), ImVec2(p.x + tile - 2.0f, p.y + tile - 8.0f),
                            IM_COL32(255, 140, 0, 220), 2.0f);
                dl->AddLine(ImVec2(p.x + tile - 14.0f, p.y + tile - 2.0f), ImVec2(p.x + tile - 2.0f, p.y + tile - 14.0f),
                            IM_COL32(255, 140, 0, 220), 2.0f);
            }
            ImGui::End();

            ImGui::PopStyleVar(2);

            if (moving) {
                if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                    glfwSetWindowPos(window,
                                     start_win_x + static_cast<int>(mouse_sx - start_sx),
                                     start_win_y + static_cast<int>(mouse_sy - start_sy));
                } else {
                    moving = false;
                }
            }
            if (resizing) {
                if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                    const int new_w = std::max(300, start_win_w + static_cast<int>(mouse_sx - start_sx));
                    const int new_h = std::max(200, start_win_h + static_cast<int>(mouse_sy - start_sy));
                    glfwSetWindowSize(window, new_w, new_h);
                } else {
                    resizing = false;
                }
            }
        }
        
        // Outline the hidden overlay board (the full transparent window area) so its edges are visible
        {
            ImDrawList* bg = ImGui::GetBackgroundDrawList();
            const ImVec2 board_min(0.0f, 0.0f);
            const ImVec2 board_max = ImGui::GetIO().DisplaySize;
            bg->AddRectFilled(board_min, board_max, IM_COL32(255, 140, 0, 20));
            bg->AddRect(board_min, board_max, IM_COL32(255, 140, 0, 200), 0.0f, 0, 3.0f);
        }
        
        // Check if both windows are closed
        if (!recognition_state.near_window.is_open && 
            !recognition_state.far_window.is_open) {
            break;  // Exit main loop
        }
        
        // Rendering
        ImGui::Render();
        
        int display_w, display_h;
        glfwGetFramebufferSize(window, &display_w, &display_h);
        glViewport(0, 0, display_w, display_h);
        glClearColor(clear_color.x * clear_color.w, 
                     clear_color.y * clear_color.w,
                     clear_color.z * clear_color.w, 
                     clear_color.w);
        glClear(GL_COLOR_BUFFER_BIT);
        
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        
        glfwSwapBuffers(window);
    }
    
    // Cleanup
    if (audio_running.load()) {
        sdk->stop();
    }
    
    CleanupImGui();
    glfwDestroyWindow(window);
    glfwTerminate();
    
    sdk.reset();  // Destroys NvoiceAiSdk
    
    return 0;
}
