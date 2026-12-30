// SPDX-License-Identifier: GPL-2.0-or-later
// user settings changed at run time from the in-game menu (ps4_overlay.h) and kept
// in order1886.ini (ORDER1886_CONFIG overrides the path). Environment variables override the file at
// start. Readers load the atomics every frame; writers are the menu and Load().

#pragma once


#include <atomic>
#include <cstdint>
#include <cstdio>
#include "ps4_perf_stats.h"

namespace Ps4Settings {

// Published before GPU threads start. Guest VMULSS reads one aligned 32-bit value.
// Auto follows the generation that is actually presented. With N generated frames per real one the
// amount is divided by the multiplier, 1/(N+1) (DLSS-FG Programming Guide 310.7.0: half for single
// frame generation, 1/4 at 4x). A history reset or a cut shows a real frame on its own, so the
// reduced amount is held for AutoBlurGrace real frames; with generation off or given up it ends at
// once. Until a generated frame has been presented the authored amount stays.
inline float* auto_blur_scale = nullptr;
constexpr unsigned AutoBlurGrace = 10;
inline unsigned auto_blur_misses = 0; ///< presenting thread only

/// Called once per real frame by the presenting thread. `generated` is the number of generated
/// frames presented with it, `generation_on` whether frame generation is still asked for and able.
inline void UpdateAutoBlur(unsigned generated, bool generation_on) {
    if (!auto_blur_scale) {
        return;
    }
    std::atomic_ref<float> scale(*auto_blur_scale);
    const float before = scale.load(std::memory_order_relaxed);
    float after = before;
    if (!generation_on) {
        after = 1.0f;
        auto_blur_misses = 0;
    } else if (generated) {
        after = 1.0f / static_cast<float>(generated + 1);
        auto_blur_misses = 0;
    } else if (before < 1.0f && ++auto_blur_misses >= AutoBlurGrace) {
        after = 1.0f;
        auto_blur_misses = 0;
    }
    if (after == before) {
        return;
    }
    scale.store(after, std::memory_order_relaxed);
    static unsigned said = 0; // menus and videos also change it
    if (said < 64) {
        ++said;
        std::printf("Motion blur: Auto scale %.3f (%s)\n", after,
                    after < 1.0f ? "generated frames presented" : "no generated frames");
    }
}

enum Upscaler : int { UpscalerOff = 0, UpscalerFsr3 = 1, UpscalerFsr4 = 2, UpscalerFsr411 = 3,
                      UpscalerTaa = 4, UpscalerDlss = 5, UpscalerCount };
/// FSR 4 v07 or FSR 4.1.1: the same inputs, settings and placement in the frame.
inline bool IsFsr4(int upscaler) {
    return upscaler == UpscalerFsr4 || upscaler == UpscalerFsr411;
}
enum Preset : int { NativeAA = 0, Quality, Balanced, Performance, UltraPerformance, PresetCount };
enum DebugView : int { DebugNone = 0, DebugReactive = 1, DebugMotion = 2, DebugViewCount };

/// Live output resolutions: the upscaler's output and the UI host targets.
inline constexpr int OutputWidths[] = {1280, 1920, 2560, 3840};
inline constexpr int OutputHeights[] = {720, 1080, 1440, 2160};
inline constexpr int OutputCount = 4;
/// -1: the presentation frame follows the window. Otherwise the frame is created at the
/// selected size (fit to the game's aspect) and the swapchain blit fits it to the window.
inline constexpr int OutputAutomatic = -1;
inline constexpr int OutputDefault = OutputAutomatic;

struct Values {
    std::atomic<int> upscaler{UpscalerOff};
    /// The upscaler runtime.ini or ORDER1886_UPSCALER asked for, before Load forces it off.
    std::atomic<int> requested_upscaler{UpscalerOff};
    std::atomic<int> preset{NativeAA};
    std::atomic<bool> sharpen{false};
    std::atomic<float> sharpness{0.3f};
    std::atomic<bool> jitter{false};
    std::atomic<bool> reactive{false};
    std::atomic<bool> object_motion{false};
    std::atomic<float> reactive_scale{1.0f};
    std::atomic<float> reactive_threshold{0.2f};
    std::atomic<float> reactive_max{0.9f};
    std::atomic<int> debug_view{DebugNone};
    std::atomic<bool> show_fps{true};
    /// Performance overlay (ps4_perf_stats.h): items shown, font size and background opacity
    /// in percent, corner (0 top left, 1 top right, 2 bottom left, 3 bottom right), layout
    /// (0 one line, 1 one item per line). menu_tab: the menu's last tab.
    std::atomic<unsigned> overlay_items{Ps4PerfStats::DefaultItems};
    std::atomic<int> overlay_scale{100}, overlay_corner{1}, overlay_opacity{50}, overlay_layout{1};
    std::atomic<int> menu_tab{0};
    /// The game's code reads these floats directly.
    // Graphics (ps4_graphics.h). Live: applied on the next frame.
    std::atomic<int> display_mode{0};
    std::atomic<bool> vsync{true};
    std::atomic<int> fps_limit{30};
    /// Pipelines compile off the GPU thread; a draw waiting for one is skipped meanwhile
    /// (docs/verification/2026-10-24-async-pipeline-compile.md).
    std::atomic<bool> async_shaders{true};
    std::atomic<bool> fsr1{false};
    std::atomic<bool> rcas{false};
    std::atomic<int> rcas_strength{75};
    /// Set by the presenter: sharpening ran on the last frame (it needs FSR 1 when the game's
    /// image is smaller than the window).
    std::atomic<bool> rcas_applied{false};
    /// Set by the presenter: the game's image and the window it is shown in, in pixels.
    std::atomic<int> image_width{0}, image_height{0}, window_width{0}, window_height{0};
    std::atomic<int> frames_queued{1};
    /// NVIDIA Reflex (VK_NV_low_latency2): 0 off, 1 on, 2 on with boost. Live.
    std::atomic<int> reflex{0};
    /// DLSS Frame Generation (vk_order_framegen.cpp): how many frames are generated between two
    /// real ones: 0 off, 1 (2x), 2 (3x) or 3 (4x). Off by default. Live. It runs with Reflex.
    std::atomic<int> frame_generation{0};
    /// Who generates them: 0 DLSS-G, 1 AMD FSR 3 frame interpolation (2x). From
    /// ORDER1886_FG_PROVIDER=fsr; fixed at launch.
    std::atomic<int> fg_provider{0};
    /// Frame generation also gets the picture without the interface (vk_order_uisplit.h). Live.
    std::atomic<bool> fg_hudless{false};
    /// Reflex 2 Frame Warp (vk_order_warp.cpp), and the most it may turn the picture, in tenths of
    /// a degree. Off by default. Live. It runs with Reflex and not while frames are generated.
    std::atomic<bool> frame_warp{false};
    std::atomic<int> frame_warp_reach{19};
    /// The Reflex mode to run with: the chosen one, and at least 1 while frames are generated.
    int ReflexMode() const {
        const int mode = reflex.load();
        return mode == 0 && (frame_generation.load() || frame_warp.load()) ? 1 : mode;
    }
    /// Which sharpening pass `rcas` and `rcas_strength` drive: 0 RCAS, 1 NVIDIA NVSharpen,
    /// 2 AMD FidelityFX CAS. Live.
    std::atomic<int> sharpener{0};
    /// DLSS 5 neural rendering over the film pass (vk_order_neural.cpp). Off by default. Live.
    /// Strength, detail, local tone and skin detail are percentages; skin -1 is the model's own.
    std::atomic<bool> neural_rendering{false}, neural_auto_mask{true};
    std::atomic<int> neural_strength{100}, neural_style{1}, neural_detail{100};
    std::atomic<int> neural_local_tone{0}, neural_skin{-1}, neural_preset{0};
    /// The model's size as a percentage of the picture (100, 75, 50 or 25) and how many times it
    /// runs over its own result (1 to 3). Live.
    std::atomic<int> neural_scale{100}, neural_passes{1};
    /// Controller vibration strength in percent; 0 turns it off (runtime_pad.c). Live.
    std::atomic<int> vibration{100};
    std::atomic<bool> mouse_look{true}, mouse_invert_y{false};
    std::atomic<int> mouse_sensitivity{100};
    std::atomic<int> bar_fill{0}; // cinematic bars: 0 keep, 1 zoom, 2 stretch
    std::atomic<int> mash_assist{1}; // presses per real press while the game's mash meter runs
    // Startup: run.py turns them into patches and environment variables; "Apply and restart".
    std::atomic<bool> deferred_readback{false};
    std::atomic<bool> stale_readback{false};
    /// Ps4Graphics::Anisotropies; the samplers read startup_anisotropy.
    std::atomic<int> anisotropy{0};
    int startup_anisotropy = 0;
    /// Set before an "Apply and restart"; cleared once the new launch shows the game. run.py
    /// restores the previous startup options when a launch never cleared it.
    std::atomic<bool> restart_unconfirmed{false};
    /// The engine rate this launch really runs at (run.py's ORDER1886_ENGINE_FPS): 60 when the frame
    /// rate patch does not apply to this game build.
    bool startup_deferred_readback = false, startup_stale_readback = false;
    // FSR 4 checks (menu): the provider's auto exposure, the jitter sign it is given.
    std::atomic<bool> fsr4_auto_exposure{false};
    std::atomic<bool> fsr4_invert_jitter{false};
    std::atomic<int> active_render_width{0}, active_render_height{0};
    std::atomic<int> output_res{OutputDefault}; ///< index into OutputWidths, or OutputAutomatic
    /// Live resolution and preset changes (run.sh): 0 off by default (startup patch, fastest
    /// on the Steam Deck and older GPUs), -1 auto (strong discrete GPUs), 1 on. On restart.
    std::atomic<int> live_resolution{0};
    /// Why FSR 4 cannot run (assets, device features), or null. Set by the renderer.
    std::atomic<const char*> fsr4_problem{nullptr};
    std::atomic<bool> fsr4_supported{false}, fsr411_supported{false};
    /// DLSS (ps4_dlss.dll, NVIDIA RTX) is ready, or why not (null before the device exists).
    std::atomic<bool> dlss_supported{false};
    std::atomic<const char*> dlss_problem{nullptr};

    /// Startup settings for the explicit ORDER1886_RENDER_RES compatibility patch only.
    int startup_preset = NativeAA;
    int startup_upscaler = UpscalerOff;
    bool startup_object_motion = false;
    int startup_output_res = OutputDefault;
    int startup_live_resolution = 0;
};

Values& Get();

/// Reads the file, then the environment overrides. Called once at start.
void Load();
/// The in-game menu is opt-in through ORDER1886_SETTINGS_MENU=1. The menu, its tabs and
/// the live settings it edits are not gameplay-qualified for this title, so a launch that
/// does not ask for it behaves exactly as before.
bool MenuEnabled();
/// Checks the loaded choice before the first frame; unsupported FSR 4 uses FSR 3.1. `problem`
/// is recorded whenever FSR 4 is unavailable, so the reason exists even if nobody asked for it.
void ConfigureUpscalerSupport(bool fsr4, bool fsr411, const char* problem = nullptr);
/// After device creation: DLSS availability; a DLSS setting falls back to FSR 3.1 without it.
void ConfigureDlssSupport(bool available, const char* problem);
/// Startup-patched scene dimensions cannot change until run.sh prepares a new image.
bool FixedRenderSession();
/// A startup graphics option differs from the one this launch started with.
bool GraphicsNeedRestart();
/// Writes the file (menu changes).
void Save();
/// ORDER1886_LIVE_SETTINGS=<file> names a launcher-owned file of "name value" lines.
bool LiveEnabled();
/// Applies what changed in that file, at most four times a second; one thread only (the
/// presenter). Only names whose readers look again every frame are accepted, and only a
/// value that differs from the file's last one, so the keys and the menu keep their say.
void PollLive();

/// Render resolution divisor of a preset (1.0 native, 1.5 quality, ...).
float PresetScale(int preset);
const char* PresetName(int preset);
const char* UpscalerName(int upscaler);

} // namespace Ps4Settings
