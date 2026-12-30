// SPDX-License-Identifier: GPL-2.0-or-later
// The Order's own newer camera, for Frame Warp.
//
// Frame Warp turns a finished frame to a camera that is newer than the one it was drawn with. The
// game computes its camera in its simulation, ahead of the frame the GPU is drawing, so the newer
// camera is somewhere in guest memory when a frame is presented. This finds it: after the camera
// has held still, the guest's memory is searched for copies of its rotation; from then on each
// copy is read at the moment a frame is presented and compared with the camera of the next frame,
// once the GPU draws it. A copy that keeps being right is a later camera of the game's own, and
// only such a copy is used. Nothing is predicted from input.
#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>
#include "common/types.h"

namespace Vulkan {

/// World to view, row major: the rows are the view's x, y and z axes in the world.
using ViewRotation = std::array<float, 9>;

/// Angle between two rotations in radians (accurate for small angles).
[[nodiscard]] float RotationAngle(const ViewRotation& a, const ViewRotation& b);

/// The camera a frame was drawn with.
struct FrameView {
    bool valid = false;
    u64 index = 0; ///< one per captured frame
    ViewRotation rotation{};
    float ndc_to_view_x = 0, ndc_to_view_y = 0;
    float near_plane = 0, far_plane = 0, depth_a = 0, depth_b = 0;
};

class OrderCameraLead {
public:
    [[nodiscard]] static OrderCameraLead& Get();

    /// GPU command thread, at the flip: the camera of the frame being prepared. Invalid when the
    /// game drew no scene for it (menus, videos, loading).
    [[nodiscard]] FrameView Capture();

    /// Present thread, right before the frame drawn with `view` is presented: the game's newer
    /// camera, when a copy of it is trusted.
    [[nodiscard]] std::optional<ViewRotation> AtPresent(const FrameView& view);

private:
    OrderCameraLead() = default;
    ~OrderCameraLead();

    struct Candidate {
        u64 address = 0;
        u32 stride = 4; ///< floats between the stored vectors
        std::array<u8, 3> row{};
        std::array<float, 3> sign{};
        bool transposed = false;
        u64 hits = 0; ///< bit history of the last 64 moving frames
        u32 seen = 0; ///< moving frames scored, up to 64
        ViewRotation read{};
        u64 read_index = ~0ull; ///< the frame `read` was taken before presenting
    };

    void Score(const FrameView& now);
    void StartScan(const ViewRotation& rotation);
    void Scan(ViewRotation rotation);
    void Report();
    /// Right in at least 90 % of enough moving frames.
    [[nodiscard]] static bool Right(const Candidate& candidate);
    [[nodiscard]] const Candidate* Best() const;
    static bool Read(const Candidate& candidate, ViewRotation& out);

    std::mutex mutex;
    std::vector<Candidate> candidates;
    std::thread scan_thread;
    std::atomic<bool> scanning{false};
    std::atomic<bool> stop{false};
    u64 camera_serial = 0; ///< of the last captured camera
    u64 frame_index = 0;
    FrameView previous{};
    u32 still_frames = 0;
    u64 next_scan_at = 0; ///< frame index
    u64 moving_frames = 0, newer = 0, presented = 0;
    u64 used_address = 0; ///< of the copy last used
};

} // namespace Vulkan
