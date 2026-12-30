// SPDX-License-Identifier: GPL-2.0-or-later
// The Order's frame after DLSS Super Resolution, at the output size. The resolve evaluates DLSS from
// R (1920x800) to O (3840x1600); every guest pass that carries the picture from there to the screen
// (forward draws into the resolve output, the motion blur and depth of field passes, the fog blur
// composite, tonemap, FXAA, HUD and the letterbox into the display buffer) is drawn into an O-size
// image standing in for its guest target. Passes that only measure the picture (luminance, bloom)
// keep reading the R images, which are written back from the O images before anything else runs. A
// pass the chain does not know that touches one of its images ends the chain for that frame.
// Depth-only draws stay on the guest's depth, which offscreen UI passes share with the HUD; the
// HUD's O-size depth is copied from it again after it changes.
//
// The HUD and display handling follows IgorAugustoHH/The-Order-1886-PC-Port
// (vk_temporal_upscaler.cpp, GPL-2.0-or-later), reimplemented here.
//
// Off (no DLSS output larger than the render size) every method returns without touching anything.
#pragma once

#include <array>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/image.h"
#include "video_core/texture_cache/types.h"

namespace VideoCore {
class TextureCache;
}

namespace Vulkan {

class Instance;
class Scheduler;
class Runtime;
class CameraMotion;
class SceneTargets;

class TemporalUpscaler {
public:
    TemporalUpscaler(const Instance& instance, Scheduler& scheduler,
                     VideoCore::TextureCache& texture_cache, Runtime& runtime, CameraMotion&,
                     SceneTargets&);

    /// Super Resolution is configured: DLSS with ORDER1886_DLSS_OUTPUT.
    [[nodiscard]] static bool Enabled();

    static constexpr bool OnFrameStart() {
        return false;
    }
    static constexpr bool RasterScaling() {
        return false;
    }
    /// LOD bias of the scene's material samplers while upscaling, log2(render / output) with
    /// ORDER1886_SR_MIP_BIAS=1 (off by default), else zero. Zero until the first resolve.
    [[nodiscard]] float SceneMipBias() const;
    static constexpr std::array<float, 2> Jitter() {
        return {};
    }
    /// The draw being bound reads output-size images by pixel position: its FragCoord stays in
    /// output pixels instead of being mapped back to the guest's.
    [[nodiscard]] bool NativeFragCoord() const {
        return armed && role == Role::Composite;
    }

    /// The experimental focus composite (ORDER1886_SR_DOF) is being bound.
    [[nodiscard]] bool FocusCompositeDraw() const;
    /// Each sampled image of that draw: refuses the pass if one it fetches by output pixel was not
    /// redirected and is smaller than the output.
    void CheckFocusFetch(u32 binding, bool redirected, u32 width, u32 height);

    /// Changes whenever the redirection of a draw with the same targets would.
    [[nodiscard]] u64 RedirectState() const {
        return armed ? 1u | u64(role) << 1 | epoch << 8 : 0;
    }

    /// Every draw, before its resources are bound: what the draw is in the chain, and the
    /// write-back of the images finished before it. `colors` holds the bound colour targets.
    void OnDraw(u64 vs_hash, u64 ps_hash, std::span<const VideoCore::ImageId> colors,
                VideoCore::ImageId depth);
    /// Every dispatch, before its resources are bound.
    void OnDispatch(u64 cs_hash);

    struct Target {
        vk::ImageView view;
        vk::ImageLayout layout;
        u32 width, height;
        bool native_ui = false;
    };
    bool RedirectColor(VideoCore::ImageId color, const VideoCore::ImageViewInfo& view,
                       Target& target);
    bool RedirectDepth(VideoCore::ImageId depth, Target& target);
    /// A sampled (or storage) binding. True when `view` was replaced by the output-size image.
    bool RedirectSampled(VideoCore::ImageId image, const VideoCore::ImageViewInfo& info,
                         vk::ImageView& view, vk::ImageLayout& layout);
    /// Whether RedirectSampled has to see `image` (read on the texture helper thread).
    [[nodiscard]] bool RedirectsSampled(VideoCore::ImageId image);

    /// The output-size image standing in for `id` in this frame, kept in General layout.
    struct Standing {
        vk::Image image;
        vk::Format format;
        u32 width, height;
    };
    [[nodiscard]] std::optional<Standing> StandIn(VideoCore::ImageId id) const;

    /// The DLSS result of this frame, for the resolve: the O-size image standing in for the
    /// resolve output, in General layout. The caller records the copy into it.
    [[nodiscard]] vk::Image ArmResolve(VideoCore::ImageId output, u32 width, u32 height,
                                       u32 output_width, u32 output_height);
    /// True once when a frame reached the display without a resolve: the history is stale.
    [[nodiscard]] bool TakeSkippedFrame() {
        const bool value = skipped;
        skipped = false;
        return value;
    }

    /// Presenter: the output-size display buffer standing in for the guest one at `address`.
    struct Display {
        vk::Image image;
        vk::Format format;
        u32 width, height;
        vk::ImageLayout layout; ///< the presenter leaves it in ShaderReadOnlyOptimal
    };
    bool DisplayOverride(VAddr address, Display& display);

private:
    enum class Role : u32 { None, Scene, Blur, Dof, Composite, Tonemap, Fxaa, Hud, Display };

    /// An image of the chain and the views the guest's descriptors ask of it.
    struct Surface {
        struct View {
            vk::Format format;
            vk::ComponentMapping mapping;
            vk::UniqueImageView view;
        };
        VideoCore::UniqueImage image{};
        std::vector<View> views; ///< destroyed before the image
        vk::Format format{};
        u32 width = 0, height = 0;
    };
    /// The stand-in for one guest colour or depth image.
    struct Standin {
        VideoCore::ImageId id{};
        Surface surface;
        u64 epoch = 0; ///< the frame it was last written in
    };
    struct DisplaySurface {
        Surface surface;
        vk::ImageLayout layout = vk::ImageLayout::eUndefined;
        bool valid = false;
    };

    Role Classify(u64 vs_hash, u64 ps_hash, std::span<const VideoCore::ImageId> colors,
                  VideoCore::ImageId depth);
    [[nodiscard]] bool DepthFits(VideoCore::ImageId depth);
    /// The entry of `id` written in this frame, or null.
    [[nodiscard]] const Standin* Live(VideoCore::ImageId id, u64* uid = nullptr) const;
    Standin* Ensure(std::unordered_map<u64, Standin>& entries, VideoCore::ImageId id, bool depth);
    /// The output-size copy of a render-size depth, made at its first use in the frame.
    Standin& DepthCopy(VideoCore::ImageId depth);
    void Create(Surface& surface, vk::Format format, u32 width, u32 height, bool depth,
                vk::ImageAspectFlags aspect);
    vk::ImageView View(Surface& surface, vk::Format format, vk::ComponentMapping mapping,
                       vk::ImageAspectFlags aspect);
    void Retire(Surface&& surface);
    /// Copies every written image but `keep` back into its guest image.
    void WriteBack(u64 keep);
    void FullBarrier();
    void Disarm();
    void Break(const char* what, u64 hash);
    void Invalidate(VAddr address);

    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::TextureCache& texture_cache;
    Runtime& runtime;

    u32 width = 0, height = 0;               ///< R
    u32 output_width = 0, output_height = 0; ///< O
    u64 epoch = 0;
    bool armed = false;    ///< from a resolve to the end of its display pass
    bool resolved = false; ///< a resolve happened since the last display pass
    bool skipped = false;
    bool after_blur = false, displayed = false;
    bool focus_refused = false;
    static constexpr u64 BrokenReportFrames = 600;
    u64 resolved_frames = 0, broken_frames = 0;
    u32 broken_recent = 0; ///< since the last report
    Role role = Role::None; ///< of the draw being bound
    u64 hash = 0;           ///< its pixel or compute shader
    u64 write_uid = 0;      ///< the chain image it writes, not to be sampled from itself
    u64 last_write = 0;
    u64 output_uid = 0, tonemap_uid = 0, fxaa_uid = 0;
    VAddr display_address = 0;

    std::unordered_map<u64, Standin> colors; ///< by guest image uid
    std::unordered_map<u64, Standin> depths;
    std::vector<u64> dirty; ///< colour uids drawn since their last write-back
    std::unordered_set<u64> logged;
    std::mutex display_mutex;
    std::unordered_map<VAddr, DisplaySurface> displays;
};

} // namespace Vulkan
