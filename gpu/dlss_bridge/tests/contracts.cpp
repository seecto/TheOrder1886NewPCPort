#include "validation.h"
#include "nr_runtimes.h"
#include <cstdlib>
#include <iostream>
#include <limits>
#include <set>
#include <string>

static void Check(bool condition, const char* message) {
    if (!condition) { std::cerr << message << '\n'; std::exit(1); }
}

// Only signed files are accepted, and each refusal and each unsupported case has its own words.
static void NeuralRuntimes() {
    const std::string tested = "2bc19bc09a7b89dd44f73e2ac0108fcc586e2154bdd0830f242f4f040e28789f";
    const std::string community = "cdfa6c1ec784867182164c7836f324f087b5c9f374d0c9fe46f54999feabf3ed";
    Check(!order_nr::FileProblem(tested), "the tested runtime was refused");
    const auto* runtime = order_nr::Find(tested);
    Check(runtime && runtime->min_architecture == 0x1B0 && std::string(runtime->min_driver) == "615.0" &&
          std::string(runtime->version) == "310.9.16.0", "wrong floors for the tested runtime");
    Check(!order_nr::Find(community), "a community file is listed as a runtime");
    std::set<std::string> reasons;
    for (const std::string& hash : {std::string(), community, std::string(64, '0')}) {
        const char* problem = order_nr::FileProblem(hash);
        Check(problem != nullptr, "an unaccepted file was not refused");
        reasons.insert(problem);
    }
    Check(reasons.size() == 3, "refusals share a reason");
    Check(std::string(order_nr::FileProblem(community)).find("openNR") != std::string::npos &&
          std::string(order_nr::FileProblem(community)).find("official") == std::string::npos,
          "the community file is not named for what it is");
    // The community file is accepted from its own folder only, by its own pin.
    Check(!order_nr::CommunityFileProblem(community, order_nr::CommunityHash), "the pinned openNR file was refused");
    for (const std::string& hash : {std::string(), tested, std::string(64, '0')})
        Check(order_nr::CommunityFileProblem(hash, order_nr::CommunityHash) != nullptr,
              "a file that is not the pinned openNR file was accepted");
    const auto gpu = order_nr::Unavailable(true, true, 0, 0);
    const auto driver = order_nr::Unavailable(false, true, 0, 0);
    const auto other = order_nr::Unavailable(false, false, 0, -1);
    Check(gpu.find("GeForce RTX 50") != std::string::npos && gpu.find("driver") == std::string::npos,
          "unsupported GPU reason");
    Check(driver.find("615.0") != std::string::npos, "old driver reason");
    Check(other.find("available=0") != std::string::npos && other != gpu && other != driver,
          "unexplained refusal reason");
}

int main() {
    NeuralRuntimes();
    OrderUpscaleConfig config{1920, 1080, 3840, 2160, ORDER_UPSCALE_HDR};
    OrderUpscaleFrame frame{};
    frame.command_buffer = reinterpret_cast<VkCommandBuffer>(1);
    auto image = [](uintptr_t id, VkFormat format, VkImageUsageFlags usage, uint32_t w, uint32_t h) {
        return OrderUpscaleImage{reinterpret_cast<VkImage>(id), reinterpret_cast<VkImageView>(id),
                                 format, w, h, usage, VK_IMAGE_LAYOUT_GENERAL};
    };
    frame.color = image(1, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT, 1920, 1080);
    frame.depth = image(2, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT, 1920, 1080);
    frame.motion = image(3, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT, 1920, 1080);
    frame.output = image(4, VK_FORMAT_R16G16B16A16_SFLOAT,
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 3840, 2160);
    frame.render_width = 1920; frame.render_height = 1080;
    frame.motion_scale_x = frame.motion_scale_y = frame.pre_exposure = 1;
    frame.frame_time_ms = 16.67f; frame.camera_near = 0.1f;
    frame.camera_far = 1000; frame.vertical_fov = 1;
    char error[128]{};
    Check(order_dlss::ValidateConfig(config, error, sizeof(error)), "valid config rejected");
    Check(order_dlss::ValidateFrame(frame, config, error, sizeof(error)), "valid frame rejected");
    auto reject = [&](OrderUpscaleFrame bad) {
        error[0] = 0;
        Check(!order_dlss::ValidateFrame(bad, config, error, sizeof(error)), "invalid frame accepted");
        Check(error[0] != 0, "missing actionable error");
    };
    auto bad = frame; bad.command_buffer = VK_NULL_HANDLE; reject(bad);
    bad = frame; bad.render_width = 0; reject(bad);
    bad = frame; bad.render_width = 1921; reject(bad);
    bad = frame; bad.depth.image = VK_NULL_HANDLE; reject(bad);
    bad = frame; bad.motion.view = VK_NULL_HANDLE; reject(bad);
    bad = frame; bad.color.format = VK_FORMAT_R8G8B8A8_UNORM; reject(bad);
    bad = frame; bad.depth.format = VK_FORMAT_D32_SFLOAT; reject(bad);
    bad = frame; bad.motion.format = VK_FORMAT_R32G32_SFLOAT; reject(bad);
    bad = frame; bad.output.width = 1920; reject(bad);
    bad = frame; bad.color.width = 1919; reject(bad);
    bad = frame; bad.color.usage = VK_IMAGE_USAGE_STORAGE_BIT; reject(bad);
    bad = frame; bad.output.usage = VK_IMAGE_USAGE_SAMPLED_BIT; reject(bad);
    bad = frame; bad.output.usage = VK_IMAGE_USAGE_STORAGE_BIT; reject(bad);
    bad = frame; bad.output.image = bad.color.image; reject(bad);
    bad = frame; bad.depth.layout = VK_IMAGE_LAYOUT_UNDEFINED; reject(bad);
    bad = frame; bad.output.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; reject(bad);
    bad = frame; bad.jitter_x = std::numeric_limits<float>::quiet_NaN(); reject(bad);
    bad = frame; bad.pre_exposure = 0; reject(bad);
    bad = frame; bad.frame_time_ms = -1; reject(bad);
    bad = frame; bad.motion_scale_x = 0; reject(bad);
    bad = frame; bad.camera_far = bad.camera_near; reject(bad);
    bad = frame; bad.vertical_fov = 4; reject(bad);
    bad = frame; bad.reset_history = 2; reject(bad);
    auto invalid = config; invalid.max_render_width = 0;
    Check(!order_dlss::ValidateConfig(invalid, error, sizeof(error)), "zero config accepted");
    invalid = config; invalid.flags |= 0x80000000u;
    Check(!order_dlss::ValidateConfig(invalid, error, sizeof(error)), "unknown flags accepted");
    std::cout << "DLSS CPU contracts passed (23 invalid frames, 2 invalid configs)\n";
}
