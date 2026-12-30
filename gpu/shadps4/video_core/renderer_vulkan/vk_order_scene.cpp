// SPDX-License-Identifier: GPL-2.0-or-later
// See vk_order_scene.h. Everything but LearnOrderShader runs on the recording thread.
#include "video_core/renderer_vulkan/vk_order_scene.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <fmt/format.h>

#include "common/alignment.h"
#include "core/memory.h"
#include "video_core/amdgpu/regs.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/host_shaders/order_mask_comp.h"
#include "video_core/host_shaders/order_skin_comp.h"
#include "video_core/renderer_vulkan/order_vertex_model.h"
#include "video_core/renderer_vulkan/order_face_redraw.h"
#include "video_core/renderer_vulkan/vk_frame_capture.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_order_scene_census.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/texture_cache/texture_cache.h"

#include <vk_mem_alloc.h>

namespace Vulkan {
namespace {

std::mutex models_mutex;
std::unordered_map<u64, OrderVertexModel> models;
// Selection follows the exact module ID in the pipeline key, not the first
// translation seen for a native program. A different permutation cannot inherit it.
std::unordered_map<u64, bool> skinned_variants;
std::unordered_map<u64, OrderCutOutModel> cut_outs;

const OrderVertexModel& ModelOf(u64 pgm_hash) {
    static const OrderVertexModel unseen{.problem = "not seen"};
    std::scoped_lock lock{models_mutex};
    const auto it = models.find(pgm_hash);
    return it == models.end() ? unseen : it->second; // elements never move or go
}

const OrderCutOutModel& CutOutOf(u64 pgm_hash) {
    static const OrderCutOutModel solid;
    std::scoped_lock lock{models_mutex};
    const auto it = cut_outs.find(pgm_hash);
    return it == cut_outs.end() ? solid : it->second;
}

constexpr u32 TrianglesPerFrame = 150'000; ///< new meshes read and built in one frame
/// A static object nobody draws any more. Kept long, a sheet drawn once while a level started hid
/// the whole view from the rays for minutes: everything turned dark and the frame rate fell to 8.
constexpr u32 KeepStaticFrames = 120;
/// ORDER1886_RT_KEEP_FRAMES, unattended tests: the same, in frames.
u32 KeptStaticFrames() {
    static const u32 frames = [] {
        const char* env = std::getenv("ORDER1886_RT_KEEP_FRAMES");
        return env && env[0] ? u32(std::strtoul(env, nullptr, 10)) : KeepStaticFrames;
    }();
    return frames;
}
constexpr u32 MeshesCheckedPerFrame = 48;  ///< source memory compared with what was built
constexpr u32 MasksPerFrame = 8;           ///< materials whose alpha is copied in one frame
constexpr u32 MaskSize = 512;              ///< at most, in both directions
constexpr u32 KeepMaskFrames = 1200;       ///< a material nobody draws any more
constexpr u32 BoneBytes = 1024 * 48;

using Matrix = std::array<float, 12>; ///< 3x4 by rows, as the instances want it
constexpr Matrix Identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};

struct Memory {
    VkBuffer buffer{};
    VmaAllocation allocation{};
    u8* mapped{};
    u64 address{};
    u64 size{};
};

u64 Mix(u64 hash, u64 value) {
    hash = (hash ^ value) * 0x9E3779B97F4A7C15ull;
    return hash ^ (hash >> 32);
}

template <typename T>
u64 HashWords(const T& value, u64 hash = 0x1886) {
    static_assert(sizeof(T) % 4 == 0);
    std::array<u32, sizeof(T) / 4> words;
    std::memcpy(words.data(), &value, sizeof(T));
    for (const u32 word : words) {
        hash = Mix(hash, word);
    }
    return hash;
}

struct MeshKey {
    VAddr positions, indices;
    u32 stride, index_size, num_indices, first_vertex;
    bool operator==(const MeshKey&) const = default;
};

struct MeshKeyHash {
    size_t operator()(const MeshKey& key) const {
        return HashWords(key);
    }
};

struct Structure {
    Memory memory;
    vk::AccelerationStructureKHR handle{};
    u64 address{};
};

struct SkinVertex { // order_skin.comp
    float position[3];
    u16 bones[8];
    u8 weights[8];
};

/// One character (or a part of one) in its current pose.
struct Pose {
    Memory positions;
    Structure structure;
    std::vector<u8> bones;
    Matrix object;
    std::array<float, 3> at{}; ///< where it was when `bones` were copied
    u32 drawn_frame = 0;
    bool built = false, changed = false;
};

/// The alpha of a cut-out material.
struct Mask {
    Memory bytes;
    u32 width = 0, height = 0;
    float lod = 0.0f;
    VideoCore::TextureCache::ImageDesc desc;
    u32 last_frame = 0;
    bool ready = false;
};

/// What the rays need to test a mesh of such a material: the CutOut of order_rt.comp.
struct CutOut {
    u64 uvs, mask;
    u32 size, least;
    float scale[2];
};

struct Mesh {
    enum class State : u8 { Waiting, Ready, Unusable };
    MeshKey key{};
    State state = State::Waiting;
    bool skinned = false;
    bool wide_bones = false; ///< 16-bit bone indices
    bool head = false;       ///< with a second set of bones, and shapes that are left out here
    // As the game draws it.
    bool two_sided = false, clockwise = false;
    // Cut-out materials.
    std::shared_ptr<Mask> mask;
    VAddr uv_source = 0;
    u32 uv_stride = 0;
    std::array<float, 2> uv_scale{1.0f, 1.0f};
    u32 least_alpha = 128;
    Memory uvs; ///< two half floats for every corner of every triangle
    std::array<VAddr, 2> bone_indices{}, weights{};
    u32 vertices = 0, first = 0; ///< the range of vertices its indices reach
    u32 last_frame = 0, last_drawn = 0;
    u64 sample = 0; ///< hash of a few vertices and indices of the source
    Structure structure;
    // Characters.
    Memory bind_pose, indices;
    vk::AccelerationStructureBuildSizesInfoKHR pose_sizes; ///< of every pose's structure
    u32 bones_used = BoneBytes / 48;
    std::array<float, 3> anchor{}; ///< one of its vertices, and the bone that moves it
    u32 anchor_bone = 0;
    std::vector<std::unique_ptr<Pose>> poses; ///< by order of appearance in a frame
    u32 poses_frame = 0, poses_used = 0;
    std::unordered_map<VAddr, u32> pose_of_bones;
};

struct Placed {
    Mesh* mesh;
    Matrix transform;
    u32 frame;
};

/// One build: the geometry description is linked to it only when it is recorded.
struct Job {
    vk::AccelerationStructureGeometryKHR geometry;
    vk::AccelerationStructureBuildGeometryInfoKHR info;
    vk::AccelerationStructureBuildRangeInfoKHR range;
    u64 scratch_size;
};

struct Skin { // the push constants of order_skin.comp
    u64 vertices, bones, positions;
    u32 count;
};

class Scene {
public:
    void Take(const OrderSceneDraw& draw);
    void OnFrame() {
        ++frame;
        moving_before.swap(moving);
        moving.clear();
        moving_seen.clear();
    }
    std::optional<OrderSceneView> Build(Rasterizer& rasterizer);
    u64 Report(u32 width, u32 height);

private:
    struct Upload {
        Memory memory;
        u64 tick = 0;
    };

    const Instance* instance = nullptr;
    Scheduler* scheduler = nullptr;
    vk::Device device;
    bool usable = true;
    u32 frame = 1;
    std::unordered_map<MeshKey, std::unique_ptr<Mesh>, MeshKeyHash> meshes;
    std::vector<Mesh*> waiting;
    std::unordered_map<u64, Placed> still;
    std::vector<Placed> moving, moving_before;
    std::unordered_map<u64, u32> moving_seen; ///< index in `moving`
    std::array<float, 16> view_projection{};
    std::array<float, 3> eye{}; ///< of the last frame
    u32 view_frame = 0;
    VAddr view_depth = 0;
    u32 check_at = 0;
    u32 announced = 0;
    std::vector<std::unique_ptr<Upload>> uploads;
    std::unordered_map<u64, std::shared_ptr<Mask>> masks;
    Structure top;
    u32 top_capacity = 0;
    Memory scratch;
    vk::UniquePipelineLayout skin_layout;
    vk::UniquePipeline skin_pipeline;
    vk::UniqueSampler mask_sampler;
    vk::UniqueDescriptorSetLayout mask_set;
    vk::UniquePipelineLayout mask_layout;
    vk::UniquePipeline mask_pipeline;

    Mesh* Find(const OrderSceneDraw& draw, const Shader::Info& vs, const OrderVertexModel& model);
    void Place(Mesh* mesh, const Matrix& transform, bool fixed, u64 identity);
    void PlaceInstances(const OrderSceneDraw& draw, const Shader::Info& vs,
                        const OrderVertexModel& model, Mesh* mesh, const Matrix& object);
    void PlaceCharacter(const Shader::Info& vs, const OrderVertexModel& model, Mesh& mesh,
                        const Matrix& object);
    void FindCutOut(const OrderSceneDraw& draw, const Shader::Info& vs,
                    const OrderVertexModel& model, Mesh& mesh);
    u64 Sample(const Mesh& mesh) const;
    void CheckSources();
    void Drop(Mesh& mesh);

    void Create(Rasterizer& rasterizer);
    Memory Allocate(u64 size, vk::BufferUsageFlags usage, VmaAllocationCreateFlags host);
    void Free(Memory& memory);
    void Free(Structure& structure);
    const Memory& Acquire(u64 size);
    Structure MakeStructure(u64 size, vk::AccelerationStructureTypeKHR type);
    bool ReadMesh(Mesh& mesh, std::vector<Job>& jobs);
    void ReadCoordinates(Mesh& mesh);
    void CopyMasks(Rasterizer& rasterizer);
    void PoseCharacters(std::vector<Skin>& skins, std::vector<Job>& jobs);
};

Scene scene;

constexpr VmaAllocationCreateFlags HostWrite =
    VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
constexpr VmaAllocationCreateFlags HostRead =
    VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
constexpr auto BuildInput = vk::BufferUsageFlagBits::eStorageBuffer |
                            vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR;

// ---- reading the game ----

bool Readable(VAddr address, u64 size) {
    return address >= 0x10000 && size != 0 && size < 256_MB &&
           Core::Memory::Instance()->ClampRangeSize(address, size) == size;
}

template <typename T>
T* At(VAddr address) {
    return reinterpret_cast<T*>(address);
}

/// Four columns of four constants to the rows of a 3x4 matrix.
bool ReadColumns(std::span<const u32> flat, u32 at, Matrix& out) {
    if (at == OrderVertexModel::None || at + 16 > flat.size()) {
        return false;
    }
    for (u32 column = 0; column < 4; ++column) {
        for (u32 row = 0; row < 3; ++row) {
            const float value = std::bit_cast<float>(flat[at + column * 4 + row]);
            if (!std::isfinite(value)) {
                return false;
            }
            out[row * 4 + column] = value;
        }
    }
    return true;
}

std::array<float, 3> Transform(const Matrix& m, const std::array<float, 3>& v) {
    std::array<float, 3> out;
    for (u32 row = 0; row < 3; ++row) {
        out[row] = m[row * 4] * v[0] + m[row * 4 + 1] * v[1] + m[row * 4 + 2] * v[2] + m[row * 4 + 3];
    }
    return out;
}

float Distance(const std::array<float, 3>& a, const std::array<float, 3>& b) {
    return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
}

Matrix Multiply(const Matrix& a, const Matrix& b) {
    Matrix out;
    for (u32 row = 0; row < 3; ++row) {
        for (u32 column = 0; column < 4; ++column) {
            out[row * 4 + column] = a[row * 4] * b[column] + a[row * 4 + 1] * b[4 + column] +
                                    a[row * 4 + 2] * b[8 + column] +
                                    (column == 3 ? a[row * 4 + 3] : 0.0f);
        }
    }
    return out;
}

Mesh* Scene::Find(const OrderSceneDraw& draw, const Shader::Info& vs,
                  const OrderVertexModel& model) {
    if (model.positions >= vs.buffers.size()) {
        return nullptr;
    }
    const auto sharp = vs.buffers[model.positions].GetSharp(vs);
    const auto& regs = draw.regs;
    const MeshKey key{
        .positions = sharp.base_address,
        .indices = draw.indices,
        .stride = static_cast<u32>(sharp.stride),
        .index_size =
            regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16 ? 2u : 4u,
        .num_indices = regs.num_indices,
        .first_vertex = draw.first_vertex,
    };
    auto& mesh = meshes[key];
    if (!mesh) {
        mesh = std::make_unique<Mesh>();
        mesh->key = key;
        mesh->skinned = model.kind == OrderVertexModel::Kind::Skinned;
        const bool known = !mesh->skinned || (model.bones[0] < vs.buffers.size() &&
                                              model.weights[0] < vs.buffers.size() &&
                                              model.matrices < vs.buffers.size());
        if (key.stride < 12 || key.num_indices < 3 || !known ||
            draw.buffers.IsRegionGpuModified(key.positions, key.stride)) {
            mesh->state = Mesh::State::Unusable;
        } else {
            if (mesh->skinned) {
                mesh->head = model.bones[1] < vs.buffers.size() &&
                             model.weights[1] < vs.buffers.size();
                for (u32 set = 0; set < (mesh->head ? 2u : 1u); ++set) {
                    const auto bones = vs.buffers[model.bones[set]].GetSharp(vs);
                    mesh->bone_indices[set] = bones.base_address;
                    mesh->weights[set] = vs.buffers[model.weights[set]].GetSharp(vs).base_address;
                    mesh->wide_bones =
                        bones.GetDataFmt() == AmdGpu::DataFormat::Format16_16_16_16;
                }
            }
            waiting.push_back(mesh.get());
        }
    }
    mesh->last_frame = frame;
    return mesh->state == Mesh::State::Unusable ? nullptr : mesh.get();
}

void Scene::FindCutOut(const OrderSceneDraw& draw, const Shader::Info& vs,
                       const OrderVertexModel& model, Mesh& mesh) {
    const auto& control = draw.regs.depth_shader_control;
    const auto* ps = draw.pipeline.GetStages()[static_cast<u32>(Shader::SwStage::Fragment)];
    if (!ps || !(control.kill_enable || control.coverage_to_mask_enable ||
                 control.mask_export_enable)) {
        return;
    }
    const auto& cut_out = CutOutOf(ps->pgm_hash);
    if (cut_out.image >= ps->images.size()) {
        return; // several layers, mostly cloth: near enough to solid
    }
    const auto uv = std::ranges::find_if(model.halves, [&](const auto& output) {
        return output.location == cut_out.location && output.component == cut_out.component;
    });
    if (uv == model.halves.end() || uv->buffer >= vs.buffers.size()) {
        return;
    }
    const auto& resource = ps->images[cut_out.image];
    const auto sharp = resource.GetSharp(*ps);
    if (!sharp.Valid() || sharp.GetType() != AmdGpu::ImageType::Color2D) {
        return;
    }
    const u64 hash = HashWords(sharp);
    auto& mask = masks[hash];
    if (!mask) {
        const u32 width = sharp.width + 1, height = sharp.height + 1;
        mask = std::make_shared<Mask>();
        mask->width = std::clamp(width, 4u, MaskSize) & ~3u;
        mask->height = std::min(height, MaskSize);
        mask->lod = std::max(std::log2(float(std::max(width, height)) / float(MaskSize)), 0.0f);
        mask->desc = {sharp, resource};
    }
    mask->last_frame = frame;
    const auto flat = ps->FlatUserData();
    const auto coordinates = vs.buffers[uv->buffer].GetSharp(vs);
    mesh.mask = mask;
    mesh.least_alpha = cut_out.linear ? 186 : 128; // half, as the shader sees it
    mesh.uv_source = coordinates.base_address;
    mesh.uv_stride = static_cast<u32>(coordinates.stride);
    for (u32 axis = 0; axis < 2; ++axis) {
        const u32 constant = cut_out.scale_constant[axis];
        mesh.uv_scale[axis] = cut_out.scale[axis] *
                              (constant < flat.size() ? std::bit_cast<float>(flat[constant]) : 1.0f);
    }
}

void Scene::Place(Mesh* mesh, const Matrix& transform, bool fixed, u64 identity) {
    const u64 hash = Mix(Mix(identity, reinterpret_cast<u64>(mesh)), HashWords(transform));
    if (fixed) {
        const auto [it, added] = still.try_emplace(hash, Placed{mesh, transform, frame});
        it->second.frame = frame;
        return;
    }
    const auto [it, added] = moving_seen.try_emplace(hash, static_cast<u32>(moving.size()));
    if (added) {
        moving.push_back({mesh, transform, frame});
    }
}

void Scene::PlaceInstances(const OrderSceneDraw& draw, const Shader::Info& vs,
                           const OrderVertexModel& model, Mesh* mesh, const Matrix& object) {
    const auto flat = vs.FlatUserData();
    if (model.records >= vs.buffers.size() || model.remap >= vs.buffers.size() ||
        model.matrices >= vs.buffers.size() || model.record_index >= flat.size()) {
        return;
    }
    const VAddr records = vs.buffers[model.records].GetSharp(vs).base_address;
    const VAddr remap = vs.buffers[model.remap].GetSharp(vs).base_address;
    const VAddr matrices = vs.buffers[model.matrices].GetSharp(vs).base_address;
    std::array<u32, 5> record; // {first matrix, first instance, matrix stride, -, instances}
    if (!Readable(records, sizeof(record))) {
        return;
    }
    std::memcpy(record.data(), At<const void>(records), sizeof(record));
    const u32 count = std::min<u32>(draw.regs.num_instances.NumInstances(), 4096);
    const VAddr slots = remap + (u64(record[1]) + u64(record[4]) * flat[model.record_index] +
                                 draw.first_instance) *
                                    sizeof(u16);
    if (!Readable(slots, count * sizeof(u16))) {
        return;
    }
    const bool fixed = object == Identity;
    for (u32 i = 0; i < count; ++i) {
        u16 slot;
        std::memcpy(&slot, At<const u16>(slots) + i, sizeof(slot));
        const VAddr at = matrices + (u64(record[0]) + u64(record[2]) * slot) * 4;
        std::array<float, 12> c;
        if (!Readable(at, sizeof(c))) {
            continue;
        }
        std::memcpy(c.data(), At<const void>(at), sizeof(c));
        if (!std::ranges::all_of(c, [](float v) { return std::isfinite(v); })) {
            continue;
        }
        const Matrix own{c[0], c[3], c[6], c[9],  c[1], c[4],
                         c[7], c[10], c[2], c[5], c[8], c[11]};
        Place(mesh, fixed ? own : Multiply(object, own), fixed, at);
    }
}

void Scene::PlaceCharacter(const Shader::Info& vs, const OrderVertexModel& model, Mesh& mesh,
                           const Matrix& object) {
    const auto sharp = vs.buffers[model.matrices].GetSharp(vs);
    const u32 bytes = std::min<u32>(sharp.GetSize(), mesh.bones_used * 48);
    if (bytes < 48 || !Readable(sharp.base_address, bytes)) {
        return;
    }
    if (mesh.poses_frame != frame) {
        mesh.poses_frame = frame;
        mesh.poses_used = 0;
        mesh.pose_of_bones.clear();
    }
    const auto [it, added] = mesh.pose_of_bones.try_emplace(sharp.base_address, mesh.poses_used);
    if (!added) {
        return; // another pass over the same character
    }
    if (++mesh.poses_used > mesh.poses.size()) {
        mesh.poses.push_back(std::make_unique<Pose>());
    }
    Pose& pose = *mesh.poses[it->second];
    pose.object = object;
    pose.drawn_frame = frame;

    // Those far away take turns, unless they went somewhere else.
    std::array<float, 3> at{};
    if ((mesh.anchor_bone + 1) * 48 <= bytes) {
        Matrix bone;
        std::memcpy(bone.data(), At<const u8>(sharp.base_address) + mesh.anchor_bone * 48, 48);
        at = Transform(object, Transform(bone, mesh.anchor));
    }
    const float distance = Distance(at, eye);
    const u32 turns = distance < 8.0f ? 1 : distance < 20.0f ? 4 : 12;
    if (pose.built && (frame + it->second + mesh.key.num_indices / 3) % turns != 0 &&
        Distance(at, pose.at) < 0.1f) {
        return;
    }
    pose.bones.resize(bytes);
    std::memcpy(pose.bones.data(), At<const void>(sharp.base_address), bytes);
    pose.at = at;
    pose.changed = true;
}

void Scene::Take(const OrderSceneDraw& draw) {
    const auto& regs = draw.regs;
    if (!usable || !draw.indices || draw.indirect || !regs.depth_control.depth_enable ||
        !regs.depth_control.depth_write_enable ||
        regs.primitive_type != AmdGpu::PrimitiveType::TriangleList) {
        return;
    }
    const auto& vs = draw.pipeline.GetStage(Shader::SwStage::Vertex);
    const auto& model = ModelOf(vs.pgm_hash);
    if (model.kind == OrderVertexModel::Kind::Unknown) {
        return;
    }
    const auto flat = vs.FlatUserData();
    Matrix object;
    if (!ReadColumns(flat, model.object, object)) {
        return;
    }
    const auto& viewport = regs.viewports[0];
    if (std::abs(viewport.xscale) > std::abs(viewport.yscale) * 1.2f) {
        // The first pass of a frame that is not a square shadow map is the camera's. Glass and
        // other transparent things follow with a depth buffer of their own.
        const VAddr depth = regs.depth_buffer.DepthAddress();
        if (view_frame != frame && model.view_projection + 16 <= flat.size()) {
            std::memcpy(view_projection.data(), &flat[model.view_projection], 64);
            view_frame = frame;
            view_depth = depth;
        }
        if (depth != view_depth) {
            return;
        }
    }
    Mesh* mesh = Find(draw, vs, model);
    if (!mesh) {
        return;
    }
    if (mesh->last_drawn == 0) {
        const auto cull = regs.polygon_control.CullingMode();
        mesh->two_sided = cull == AmdGpu::CullMode::None;
        mesh->clockwise = (regs.polygon_control.front_face == AmdGpu::FrontFace::Clockwise) !=
                          (cull == AmdGpu::CullMode::Front);
    }
    mesh->last_drawn = frame;
    FindCutOut(draw, vs, model, *mesh);
    switch (model.kind) {
    case OrderVertexModel::Kind::Rigid:
        Place(mesh, object, object == Identity, 0);
        break;
    case OrderVertexModel::Kind::Instanced:
        PlaceInstances(draw, vs, model, mesh, object);
        break;
    case OrderVertexModel::Kind::Skinned:
        PlaceCharacter(vs, model, *mesh, object);
        break;
    default:
        break;
    }
}

// ---- memory ----

Memory Scene::Allocate(u64 size, vk::BufferUsageFlags usage, VmaAllocationCreateFlags host) {
    const VkBufferCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = static_cast<VkBufferUsageFlags>(usage |
                                                 vk::BufferUsageFlagBits::eShaderDeviceAddress),
    };
    const VmaAllocationCreateInfo allocation{
        .flags = host,
        .usage = host == HostRead ? VMA_MEMORY_USAGE_AUTO_PREFER_HOST
                                  : VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .requiredFlags =
            host ? static_cast<VkMemoryPropertyFlags>(VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) : 0u,
    };
    Memory memory{.size = size};
    VmaAllocationInfo result{};
    const VkResult made = vmaCreateBuffer(instance->GetAllocator(), &info, &allocation,
                                          &memory.buffer, &memory.allocation, &result);
    ASSERT_MSG(made == VK_SUCCESS, "Ray-tracing scene: no memory for {} bytes", size);
    memory.mapped = static_cast<u8*>(result.pMappedData);
    memory.address = device.getBufferAddress({.buffer = memory.buffer});
    return memory;
}

void Scene::Free(Memory& memory) {
    if (memory.buffer) {
        scheduler->DeferOperation([allocator = instance->GetAllocator(), m = memory] {
            vmaDestroyBuffer(allocator, m.buffer, m.allocation);
        });
    }
    memory = {};
}

void Scene::Free(Structure& structure) {
    if (structure.handle) {
        scheduler->DeferOperation(
            [d = device, h = structure.handle] { d.destroyAccelerationStructureKHR(h); });
    }
    Free(structure.memory);
    structure = {};
}

/// Host memory for this submission.
const Memory& Scene::Acquire(u64 size) {
    const u64 tick = scheduler->CurrentTick();
    Upload* best = nullptr;
    for (auto& upload : uploads) {
        if (upload->memory.size >= size && upload->tick < tick && scheduler->IsFree(upload->tick) &&
            (!best || upload->memory.size < best->memory.size)) {
            best = upload.get();
        }
    }
    if (!best) {
        uploads.push_back(std::make_unique<Upload>());
        best = uploads.back().get();
        best->memory = Allocate(std::bit_ceil(std::max<u64>(size, 64_KB)), BuildInput, HostWrite);
    }
    best->tick = tick;
    return best->memory;
}

Structure Scene::MakeStructure(u64 size, vk::AccelerationStructureTypeKHR type) {
    Structure structure;
    structure.memory =
        Allocate(size, vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR, 0);
    structure.handle = Check(device.createAccelerationStructureKHR({
        .buffer = structure.memory.buffer,
        .size = size,
        .type = type,
    }));
    structure.address =
        device.getAccelerationStructureAddressKHR({.accelerationStructure = structure.handle});
    return structure;
}

void Scene::Create(Rasterizer& rasterizer) {
    instance = &rasterizer.GetRuntime().GetInstance();
    scheduler = &rasterizer.GetRuntime().GetScheduler();
    device = instance->GetDevice();
    usable = instance->IsRayQueryControlEnabled();
    if (!usable) {
        std::printf("Ray tracing: not available on this device\n");
        std::fflush(stdout);
        return;
    }
    const vk::PushConstantRange range{vk::ShaderStageFlagBits::eCompute, 0, 28};
    skin_layout = Check(device.createPipelineLayoutUnique({
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    }));
    const auto make = [&](std::span<const u32> code, vk::PipelineLayout layout) {
        const auto module = CompileSPV(code, device);
        auto pipeline = Check(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                              .module = module,
                              .pName = "main"},
                    .layout = layout,
                }));
        device.destroyShaderModule(module);
        return pipeline;
    };
    skin_pipeline = make(ORDER_SKIN_COMP, *skin_layout);

    mask_sampler = Check(device.createSamplerUnique({
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .maxLod = VK_LOD_CLAMP_NONE,
    }));
    const vk::DescriptorSetLayoutBinding binding{0, vk::DescriptorType::eCombinedImageSampler, 1,
                                                 vk::ShaderStageFlagBits::eCompute, &*mask_sampler};
    mask_set = Check(device.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = 1,
        .pBindings = &binding,
    }));
    mask_layout = Check(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &*mask_set,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    }));
    mask_pipeline = make(ORDER_MASK_COMP, *mask_layout);
}

// ---- meshes ----

/// A hash of a few places of the mesh in the game's memory, 0 if it is not there any more.
u64 Scene::Sample(const Mesh& mesh) const {
    const MeshKey& key = mesh.key;
    u64 hash = 0;
    for (u32 i = 0; i < 4; ++i) {
        const u64 vertex = u64(key.first_vertex) + mesh.first + u64(mesh.vertices - 1) * i / 3;
        const u64 index = u64(key.num_indices - 3) * i / 3;
        const VAddr position = key.positions + vertex * key.stride,
                    triangle = key.indices + index * key.index_size;
        if (!Readable(position, 12) || !Readable(triangle, 4)) {
            return 0;
        }
        std::array<u32, 4> words;
        std::memcpy(words.data(), At<const void>(position), 12);
        std::memcpy(words.data() + 3, At<const void>(triangle), 4);
        hash = HashWords(words, hash + 1);
    }
    return hash;
}

void Scene::Drop(Mesh& mesh) {
    Free(mesh.structure);
    Free(mesh.bind_pose);
    Free(mesh.indices);
    Free(mesh.uvs);
    for (auto& pose : mesh.poses) {
        Free(pose->positions);
        Free(pose->structure);
    }
    const auto of_mesh = [&](const Placed& placed) { return placed.mesh == &mesh; };
    std::erase_if(moving, of_mesh);
    std::erase_if(moving_before, of_mesh);
    std::erase(waiting, &mesh);
    meshes.erase(MeshKey{mesh.key});
}

/// The game streams its levels in and out of fixed pools: a mesh whose memory holds something
/// else by now is gone, and so are its objects. A few are looked at every frame.
void Scene::CheckSources() {
    std::unordered_set<const Mesh*> gone;
    const u32 from = check_at >= meshes.size() ? 0 : check_at;
    u32 index = 0;
    for (auto& [key, mesh] : meshes) {
        const bool turn = index >= from && index < from + MeshesCheckedPerFrame;
        ++index;
        if (!turn) {
            continue;
        }
        const bool old = frame - mesh->last_frame > (mesh->skinned ? 120u : KeptStaticFrames());
        if (old || (mesh->state == Mesh::State::Ready && Sample(*mesh) != mesh->sample)) {
            gone.insert(mesh.get());
        }
    }
    check_at = from + MeshesCheckedPerFrame;
    if (gone.empty()) {
        return;
    }
    std::erase_if(still, [&](const auto& entry) { return gone.contains(entry.second.mesh); });
    for (const Mesh* mesh : gone) {
        Drop(*const_cast<Mesh*>(mesh));
    }
}

vk::AccelerationStructureGeometryKHR Triangles(u64 vertices, u32 count, u64 indices,
                                               u32 index_size) {
    vk::AccelerationStructureGeometryKHR geometry{};
    geometry.geometryType = vk::GeometryTypeKHR::eTriangles;
    geometry.flags = vk::GeometryFlagBitsKHR::eOpaque;
    vk::AccelerationStructureGeometryTrianglesDataKHR triangles{};
    triangles.vertexFormat = vk::Format::eR32G32B32Sfloat;
    triangles.vertexData.deviceAddress = vertices;
    triangles.vertexStride = 12;
    triangles.maxVertex = count - 1;
    triangles.indexType = index_size == 2 ? vk::IndexType::eUint16 : vk::IndexType::eUint32;
    triangles.indexData.deviceAddress = indices;
    geometry.geometry.triangles = triangles;
    return geometry;
}

/// Copies a mesh out of the game's memory; static ones also get their build.
bool Scene::ReadMesh(Mesh& mesh, std::vector<Job>& jobs) {
    const MeshKey& key = mesh.key;
    const u32 count = key.num_indices / 3 * 3;
    const u64 index_bytes = u64(count) * key.index_size;
    if (!Readable(key.indices, index_bytes)) {
        return false;
    }
    u32 low = ~0u, high = 0;
    const auto scan = [&](const auto* indices) {
        for (u32 i = 0; i < count; ++i) {
            low = std::min<u32>(low, indices[i]);
            high = std::max<u32>(high, indices[i]);
        }
    };
    key.index_size == 2 ? scan(At<const u16>(key.indices)) : scan(At<const u32>(key.indices));
    const u32 vertices = high - low + 1;
    const u64 first = u64(key.first_vertex) + low;
    const VAddr source = key.positions + first * key.stride;
    if (vertices > 2'000'000 || !Readable(source, u64(vertices - 1) * key.stride + 12)) {
        return false;
    }
    mesh.first = low;
    mesh.vertices = vertices;
    const auto copy_indices = [&](u8* to) {
        const auto rebase = [&]<typename T>(T* out, const T* in) {
            for (u32 i = 0; i < count; ++i) {
                out[i] = static_cast<T>(in[i] - low);
            }
        };
        key.index_size == 2 ? rebase(reinterpret_cast<u16*>(to), At<const u16>(key.indices))
                            : rebase(reinterpret_cast<u32*>(to), At<const u32>(key.indices));
    };
    if (mesh.skinned) {
        const u32 sets = mesh.head ? 2 : 1;
        const u64 extent = u64(vertices - 1) * key.stride + 8;
        for (u32 set = 0; set < sets; ++set) {
            if (!Readable(mesh.bone_indices[set] + first * key.stride, extent) ||
                !Readable(mesh.weights[set] + first * key.stride, extent - 4)) {
                return false;
            }
        }
        // ponytail: host-visible video memory; a copy to the rest of it if this ever runs out
        mesh.bind_pose = Allocate(u64(vertices) * sizeof(SkinVertex), BuildInput, HostWrite);
        mesh.indices = Allocate(index_bytes, BuildInput, HostWrite);
        copy_indices(mesh.indices.mapped);
        u32 last_bone = 0;
        for (u32 i = 0; i < vertices; ++i) {
            const u64 at = u64(i) * key.stride;
            SkinVertex vertex{};
            std::memcpy(vertex.position, At<const u8>(source + at), 12);
            for (u32 set = 0; set < sets; ++set) {
                const u8* bones = At<const u8>(mesh.bone_indices[set] + first * key.stride + at);
                if (mesh.wide_bones) {
                    std::memcpy(vertex.bones + set * 4, bones, 8);
                } else {
                    std::copy_n(bones, 4, vertex.bones + set * 4);
                }
                std::memcpy(vertex.weights + set * 4,
                            At<const u8>(mesh.weights[set] + first * key.stride + at), 4);
            }
            std::memcpy(mesh.bind_pose.mapped + u64(i) * sizeof(vertex), &vertex, sizeof(vertex));
            for (u32 b = 0; b < 8; ++b) {
                last_bone = std::max<u32>(last_bone, vertex.weights[b] ? vertex.bones[b] : 0);
            }
            if (i == 0) {
                std::copy_n(vertex.position, 3, mesh.anchor.begin());
                mesh.anchor_bone =
                    vertex.bones[std::ranges::max_element(vertex.weights) - vertex.weights];
            }
        }
        mesh.bones_used = std::min(last_bone + 1, BoneBytes / 48);
    } else {
        const u64 vertex_bytes = u64(vertices) * 12;
        const Memory& upload = Acquire(vertex_bytes + index_bytes);
        for (u32 i = 0; i < vertices; ++i) {
            std::memcpy(upload.mapped + u64(i) * 12, At<const u8>(source + u64(i) * key.stride), 12);
        }
        copy_indices(upload.mapped + vertex_bytes);
        Job job{};
        job.geometry = Triangles(upload.address, vertices, upload.address + vertex_bytes,
                                 key.index_size);
        job.info.type = vk::AccelerationStructureTypeKHR::eBottomLevel;
        job.info.flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace;
        job.info.geometryCount = 1;
        job.info.pGeometries = &job.geometry;
        job.range.primitiveCount = count / 3;
        const auto sizes = device.getAccelerationStructureBuildSizesKHR(
            vk::AccelerationStructureBuildTypeKHR::eDevice, job.info, job.range.primitiveCount);
        mesh.structure = MakeStructure(sizes.accelerationStructureSize, job.info.type);
        job.info.dstAccelerationStructure = mesh.structure.handle;
        job.scratch_size = sizes.buildScratchSize;
        jobs.push_back(job);
    }
    mesh.sample = Sample(mesh);
    return true;
}

void Scene::ReadCoordinates(Mesh& mesh) {
    const MeshKey& key = mesh.key;
    const u32 count = key.num_indices / 3 * 3;
    const VAddr source =
        mesh.uv_source + (u64(key.first_vertex) + mesh.first) * mesh.uv_stride;
    if (!Readable(key.indices, u64(count) * key.index_size) ||
        !Readable(source, u64(mesh.vertices - 1) * mesh.uv_stride + 4)) {
        mesh.mask.reset();
        return;
    }
    mesh.uvs = Allocate(u64(count) * 4, vk::BufferUsageFlagBits::eStorageBuffer, HostWrite);
    for (u32 i = 0; i < count; ++i) {
        const u32 index = key.index_size == 2 ? At<const u16>(key.indices)[i]
                                              : At<const u32>(key.indices)[i];
        if (index >= mesh.first && index - mesh.first < mesh.vertices) {
            std::memcpy(mesh.uvs.mapped + u64(i) * 4,
                        At<const u8>(source + u64(index - mesh.first) * mesh.uv_stride), 4);
        }
    }
}

/// Copies the alpha of a few new materials for the rays, and forgets those out of use.
void Scene::CopyMasks(Rasterizer& rasterizer) {
    struct Copy {
        vk::ImageView view;
        struct {
            u64 mask;
            u32 size[2];
            float lod;
        } constants;
    };
    std::vector<Copy> copies;
    auto& textures = rasterizer.GetTextureCache();
    auto& runtime = rasterizer.GetRuntime();
    for (auto it = masks.begin(); it != masks.end();) {
        Mask& mask = *it->second;
        if (frame - mask.last_frame > KeepMaskFrames && it->second.use_count() == 1) {
            Free(mask.bytes);
            it = masks.erase(it);
            continue;
        }
        ++it;
        if (mask.ready || mask.last_frame != frame || copies.size() == MasksPerFrame) {
            continue;
        }
        const auto id = textures.FindImage(mask.desc);
        auto& view = textures.FindTexture(id, mask.desc);
        auto& image = textures.GetImage(id);
        runtime.Transit(&image, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eShaderRead,
                        mask.desc.view_info.range);
        mask.bytes = Allocate(u64(mask.width) * mask.height,
                              vk::BufferUsageFlagBits::eStorageBuffer, 0);
        mask.ready = true;
        copies.push_back({*view.image_view,
                          {mask.bytes.address, {mask.width, mask.height}, mask.lod}});
    }
    if (copies.empty()) {
        return;
    }
    runtime.FlushBarriers();
    scheduler->EndRendering();
    scheduler->Record([copies = std::move(copies), pipeline = *mask_pipeline,
                       layout = *mask_layout](vk::CommandBuffer cmdbuf) {
        const auto compute = vk::ShaderStageFlagBits::eCompute;
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
        for (const Copy& copy : copies) {
            const vk::DescriptorImageInfo info{{}, copy.view,
                                               vk::ImageLayout::eShaderReadOnlyOptimal};
            const vk::WriteDescriptorSet write{
                .dstBinding = 0,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                .pImageInfo = &info};
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, write);
            cmdbuf.pushConstants(layout, compute, 0, 20, &copy.constants);
            cmdbuf.dispatch((copy.constants.size[0] / 4 + 7) / 8, (copy.constants.size[1] + 7) / 8,
                            1);
        }
        const vk::MemoryBarrier2 barrier{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead};
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
    });
}

void Scene::PoseCharacters(std::vector<Skin>& skins, std::vector<Job>& jobs) {
    std::vector<std::pair<Mesh*, Pose*>> changed;
    u64 bytes = 0;
    for (auto& [key, mesh] : meshes) {
        if (mesh->state != Mesh::State::Ready) {
            continue;
        }
        for (auto& pose : mesh->poses) {
            if (pose->changed) {
                changed.emplace_back(mesh.get(), pose.get());
                bytes += Common::AlignUp(pose->bones.size(), 16);
            }
        }
    }
    if (changed.empty()) {
        return;
    }
    const Memory& bones = Acquire(bytes);
    u64 at = 0;
    for (auto [mesh, pose] : changed) {
        std::memcpy(bones.mapped + at, pose->bones.data(), pose->bones.size());
        if (!pose->positions.buffer) {
            pose->positions = Allocate(u64(mesh->vertices) * 12, BuildInput, 0);
        }
        skins.push_back({mesh->bind_pose.address, bones.address + at, pose->positions.address,
                         mesh->vertices});
        at += Common::AlignUp(pose->bones.size(), 16);
        // A refit keeps the tree of the pose it was built for: start over now and then.
        const bool rebuild = !pose->built || (frame + jobs.size()) % 64 == 0;
        Job job{};
        job.geometry = Triangles(pose->positions.address, mesh->vertices, mesh->indices.address,
                                 mesh->key.index_size);
        job.info.type = vk::AccelerationStructureTypeKHR::eBottomLevel;
        job.info.flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace |
                         vk::BuildAccelerationStructureFlagBitsKHR::eAllowUpdate;
        job.info.mode = rebuild ? vk::BuildAccelerationStructureModeKHR::eBuild
                                : vk::BuildAccelerationStructureModeKHR::eUpdate;
        job.info.geometryCount = 1;
        job.info.pGeometries = &job.geometry;
        job.range.primitiveCount = mesh->key.num_indices / 3;
        auto& sizes = mesh->pose_sizes;
        if (!sizes.accelerationStructureSize) {
            sizes = device.getAccelerationStructureBuildSizesKHR(
                vk::AccelerationStructureBuildTypeKHR::eDevice, job.info,
                job.range.primitiveCount);
        }
        if (!pose->structure.handle) {
            pose->structure = MakeStructure(sizes.accelerationStructureSize, job.info.type);
        }
        job.info.srcAccelerationStructure =
            rebuild ? vk::AccelerationStructureKHR{} : pose->structure.handle;
        job.info.dstAccelerationStructure = pose->structure.handle;
        job.scratch_size = rebuild ? sizes.buildScratchSize : sizes.updateScratchSize;
        jobs.push_back(job);
        pose->built = true;
        pose->changed = false;
    }
}

// ---- a frame ----

/// The point every ray of the camera starts from: what the projection sends to x = y = w = 0.
std::array<float, 3> Eye(const std::array<float, 16>& m) {
    const u32 rows[3] = {0, 1, 3};
    double a[3][4]; // clip = column 0 * x + column 1 * y + column 2 * z + column 3
    for (u32 r = 0; r < 3; ++r) {
        for (u32 c = 0; c < 4; ++c) {
            a[r][c] = double(m[c * 4 + rows[r]]) * (c == 3 ? -1.0 : 1.0);
        }
    }
    const auto determinant = [&](u32 x, u32 y, u32 z) {
        return a[0][x] * (a[1][y] * a[2][z] - a[1][z] * a[2][y]) -
               a[0][y] * (a[1][x] * a[2][z] - a[1][z] * a[2][x]) +
               a[0][z] * (a[1][x] * a[2][y] - a[1][y] * a[2][x]);
    };
    const double d = determinant(0, 1, 2);
    return {float(determinant(3, 1, 2) / d), float(determinant(0, 3, 2) / d),
            float(determinant(0, 1, 3) / d)};
}

std::optional<OrderSceneView> Scene::Build(Rasterizer& rasterizer) {
    if (!instance) {
        Create(rasterizer);
    }
    if (!usable || view_frame != frame) {
        return std::nullopt;
    }
    CheckSources();
    std::vector<Job> jobs;
    std::vector<Skin> skins;
    std::ranges::stable_sort(waiting, std::greater{}, [](const Mesh* m) { return m->last_frame; });
    size_t read = 0;
    for (u32 triangles = 0; read < waiting.size() && triangles < TrianglesPerFrame; ++read) {
        Mesh& mesh = *waiting[read];
        mesh.state = ReadMesh(mesh, jobs) ? Mesh::State::Ready : Mesh::State::Unusable;
        triangles += mesh.key.num_indices / 3;
    }
    waiting.erase(waiting.begin(), waiting.begin() + read);
    PoseCharacters(skins, jobs);
    for (auto& [key, mesh] : meshes) {
        if (mesh->mask && !mesh->uvs.buffer && mesh->state == Mesh::State::Ready) {
            ReadCoordinates(*mesh);
        }
    }
    CopyMasks(rasterizer);

    // Everything static, what moved this frame, and what moved only in the frame before.
    std::vector<vk::AccelerationStructureInstanceKHR> objects;
    objects.reserve(still.size() + 512);
    std::vector<CutOut> cutouts;
    std::unordered_map<const Mesh*, u32> cut_out_of;
    // Kinds of objects for the masks of rays: order_rt.comp.
    const auto add = [&](const Matrix& t, u64 structure, u32 mask, const Mesh* mesh) {
        vk::AccelerationStructureInstanceKHR object{};
        std::memcpy(&object.transform, t.data(), sizeof(Matrix));
        object.mask = mask;
        // A mirrored object turns its triangles around, but not for a ray, which sees them as they
        // are in the mesh.
        const float turn = t[0] * (t[5] * t[10] - t[6] * t[9]) - t[1] * (t[4] * t[10] - t[6] * t[8]) +
                           t[2] * (t[4] * t[9] - t[5] * t[8]);
        object.flags = 0;
        if (mesh->two_sided) {
            object.flags |= VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
        }
        if (mesh->clockwise != (turn < 0.0f)) {
            object.flags |= VK_GEOMETRY_INSTANCE_TRIANGLE_FRONT_COUNTERCLOCKWISE_BIT_KHR;
        }
        if (mesh->mask) {
            const Mask& material = *mesh->mask;
            if (!material.ready || !mesh->uvs.buffer) {
                return; // its holes are not known yet
            }
            const auto [at, added] = cut_out_of.try_emplace(mesh, static_cast<u32>(cutouts.size()));
            if (added) {
                cutouts.push_back({mesh->uvs.address, material.bytes.address,
                                   material.width | material.height << 16, mesh->least_alpha,
                                   {mesh->uv_scale[0], mesh->uv_scale[1]}});
            }
            object.instanceCustomIndex = at->second;
            object.mask = mesh->skinned ? 8 : mask; // hair; order_rt.comp
            object.flags |= VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR;
        }
        object.accelerationStructureReference = structure;
        objects.push_back(object);
    };
    std::erase_if(still, [&](const auto& entry) {
        return frame - entry.second.frame > KeptStaticFrames();
    });
    for (const auto& [hash, placed] : still) {
        if (placed.mesh->state == Mesh::State::Ready) {
            add(placed.transform, placed.mesh->structure.address, 1, placed.mesh);
        }
    }
    const size_t fixed = objects.size();
    std::unordered_set<const Mesh*> current;
    for (const auto& placed : moving) {
        current.insert(placed.mesh);
        if (placed.mesh->state == Mesh::State::Ready) {
            add(placed.transform, placed.mesh->structure.address, 2, placed.mesh);
        }
    }
    for (const auto& placed : moving_before) {
        if (!current.contains(placed.mesh) && placed.mesh->state == Mesh::State::Ready) {
            add(placed.transform, placed.mesh->structure.address, 2, placed.mesh);
        }
    }
    const size_t moved = objects.size() - fixed;
    for (const auto& [key, mesh] : meshes) {
        for (const auto& pose : mesh->poses) {
            if (pose->built && frame - pose->drawn_frame <= 1) {
                add(pose->object, pose->structure.address, mesh->head ? 16 : 4, mesh.get());
            }
        }
    }
    if (objects.empty()) {
        return std::nullopt; // nothing was read either
    }
    if (FrameCapture::Audit()) {
        FrameCapture::AuditNote(fmt::format("rt scene: objects {} static {} moving {}",
                                            objects.size(), fixed, moved));
    }
    const u64 list_bytes = objects.size() * sizeof(objects[0]);
    const Memory& list = Acquire(list_bytes + cutouts.size() * sizeof(CutOut));
    std::memcpy(list.mapped, objects.data(), list_bytes);
    std::memcpy(list.mapped + list_bytes, cutouts.data(), cutouts.size() * sizeof(CutOut));

    Job all{};
    all.geometry.geometryType = vk::GeometryTypeKHR::eInstances;
    vk::AccelerationStructureGeometryInstancesDataKHR instances{};
    instances.data.deviceAddress = list.address;
    all.geometry.geometry.instances = instances;
    all.info.type = vk::AccelerationStructureTypeKHR::eTopLevel;
    all.info.flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace;
    all.info.geometryCount = 1;
    all.info.pGeometries = &all.geometry;
    all.range.primitiveCount = static_cast<u32>(objects.size());
    const u32 wanted = std::max(top_capacity, std::bit_ceil(all.range.primitiveCount));
    const auto sizes = device.getAccelerationStructureBuildSizesKHR(
        vk::AccelerationStructureBuildTypeKHR::eDevice, all.info, wanted);
    if (wanted != top_capacity) {
        Free(top);
        top = MakeStructure(sizes.accelerationStructureSize, all.info.type);
        top_capacity = wanted;
    }
    all.info.dstAccelerationStructure = top.handle;

    // Every build of the batch works in its own piece of one scratch buffer.
    const u64 alignment = std::max<u64>(
        instance->GetRayQueryProperties().minAccelerationStructureScratchOffsetAlignment, 1);
    u64 needed = sizes.buildScratchSize, at = 0;
    for (const Job& job : jobs) {
        at += Common::AlignUp(job.scratch_size, alignment);
    }
    needed = std::max(needed, at) + alignment;
    if (scratch.size < needed) {
        Free(scratch);
        scratch =
            Allocate(std::bit_ceil(needed), vk::BufferUsageFlagBits::eStorageBuffer, 0);
    }
    const u64 scratch_base = Common::AlignUp(scratch.address, alignment);
    all.info.scratchData.deviceAddress = scratch_base;
    at = 0;
    for (Job& job : jobs) {
        job.info.scratchData.deviceAddress = scratch_base + at;
        at += Common::AlignUp(job.scratch_size, alignment);
    }

    if (frame >= announced) {
        announced = frame + 600;
        u64 triangles = 0;
        u32 unusable = 0;
        for (const auto& [key, mesh] : meshes) {
            triangles += mesh->state == Mesh::State::Ready ? key.num_indices / 3 : 0;
            unusable += mesh->state == Mesh::State::Unusable;
        }
        std::printf("Ray tracing: %zu meshes (%zu waiting, %u unusable), %llu triangles; %zu "
                    "static, %zu moving, %zu character objects; %zu meshes with holes\n",
                    meshes.size(), waiting.size(), unusable,
                    static_cast<unsigned long long>(triangles), fixed, moved,
                    objects.size() - fixed - moved, cutouts.size());
        std::fflush(stdout);
    }

    scheduler->EndRendering();
    if (auto* const profiler = GpuProfiler::Get()) {
        profiler->Mark(0xA0B0, [] { return std::string{"ray tracing: scene"}; });
    }
    scheduler->Record([jobs = std::move(jobs), all, skins = std::move(skins),
                       pipeline = *skin_pipeline,
                       layout = *skin_layout](vk::CommandBuffer cmdbuf) mutable {
        using Stage = vk::PipelineStageFlagBits2;
        using Access = vk::AccessFlagBits2;
        const auto build = Stage::eAccelerationStructureBuildKHR;
        const auto wait = [&](vk::PipelineStageFlags2 from, vk::AccessFlags2 writes,
                              vk::PipelineStageFlags2 to, vk::AccessFlags2 reads) {
            const vk::MemoryBarrier2 barrier{.srcStageMask = from,
                                             .srcAccessMask = writes,
                                             .dstStageMask = to,
                                             .dstAccessMask = reads};
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
        };
        // The rays and the builds of the frame before.
        wait(Stage::eComputeShader | build,
             Access::eAccelerationStructureWriteKHR | Access::eShaderWrite,
             Stage::eComputeShader | build,
             Access::eAccelerationStructureReadKHR | Access::eAccelerationStructureWriteKHR |
                 Access::eShaderRead | Access::eShaderWrite);
        if (!skins.empty()) {
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
            for (const Skin& skin : skins) {
                cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, 28, &skin);
                cmdbuf.dispatch((skin.count + 63) / 64, 1, 1);
            }
            wait(Stage::eComputeShader, Access::eShaderWrite, build, Access::eShaderRead);
        }
        if (!jobs.empty()) {
            std::vector<vk::AccelerationStructureBuildGeometryInfoKHR> infos;
            std::vector<const vk::AccelerationStructureBuildRangeInfoKHR*> ranges;
            for (Job& job : jobs) {
                job.info.pGeometries = &job.geometry; // the jobs have moved since
                infos.push_back(job.info);
                ranges.push_back(&job.range);
            }
            cmdbuf.buildAccelerationStructuresKHR(infos, ranges);
            wait(build, Access::eAccelerationStructureWriteKHR, build,
                 Access::eAccelerationStructureReadKHR | Access::eAccelerationStructureWriteKHR);
        }
        all.info.pGeometries = &all.geometry;
        const auto* range = &all.range;
        cmdbuf.buildAccelerationStructuresKHR(all.info, range);
        wait(build, Access::eAccelerationStructureWriteKHR, Stage::eComputeShader,
             Access::eAccelerationStructureReadKHR);
    });
    eye = Eye(view_projection);
    OrderSceneView view{.structure = top.address,
                        .cutouts = list.address + list_bytes,
                        .eye = eye,
                        .frame = frame};
    return view;
}

u64 Scene::Report(u32 width, u32 height) {
    const std::string name = OrderSceneCheckFile(frame, width / 2, height / 2 * 2);
    if (name.empty() || !usable || !instance) {
        return 0;
    }
    const u64 size = 20 + u64(width / 2) * (height / 2) * 4 * 2;
    const Memory memory = Allocate(size, vk::BufferUsageFlagBits::eStorageBuffer, HostRead);
    std::memset(memory.mapped, 0, size);
    scheduler->DeferOperation([memory, name, allocator = instance->GetAllocator()] {
        std::array<u32, 5> counts;
        std::memcpy(counts.data(), memory.mapped, 20);
        const double share = 100.0 / (double(counts[0]) + counts[1] + counts[2] + counts[3]);
        std::printf("Ray tracing check: %.2f%% of the pixels agree with the depth, %.2f%% meet "
                    "something nearer, %.2f%% something farther, %.2f%% nothing; %.2f%% of the first are fronts\n",
                    share * counts[0], share * counts[1], share * counts[2], share * counts[3],
                    100.0 * counts[4] / std::max(counts[0], 1u));
        std::fflush(stdout);
        if (std::FILE* file = std::fopen(name.c_str(), "wb")) {
            std::fwrite(memory.mapped + 20, 1, memory.size - 20, file);
            std::fclose(file);
        }
        vmaDestroyBuffer(allocator, memory.buffer, memory.allocation);
    });
    return memory.address;
}

} // namespace

bool OrderRayTracingRequested() {
    static const bool requested = [] {
        const char* env = std::getenv("ORDER1886_RT");
        return env && env[0] == '1';
    }();
    return requested;
}

bool OrderSceneEnabled() {
    return OrderRayTracingRequested() || OrderSceneCensusEnabled();
}

void LearnOrderShader(u64 pgm_hash, std::span<const u32> spirv, u64 variant_hash) {
    const bool scene_enabled = OrderSceneEnabled();
    const bool face_models = FaceRedraw::NeedsVertexModels();
    if (!scene_enabled && !face_models) {
        return;
    }
    bool vertex = false;
    for (size_t i = 5; i + 1 < spirv.size() && (spirv[i] >> 16) != 0; i += spirv[i] >> 16) {
        if ((spirv[i] & 0xFFFF) == 15) { // OpEntryPoint
            if (spirv[i + 1] == 4 && scene_enabled) { // Fragment
                const auto cut_out = OrderCutOutReader{spirv}.Read();
                std::scoped_lock lock{models_mutex};
                cut_outs.try_emplace(pgm_hash, cut_out);
            }
            if (spirv[i + 1] != 0) { // Vertex
                return;
            }
            vertex = true;
            break;
        }
    }
    if (!vertex) return;
    {
        std::scoped_lock lock{models_mutex};
        if ((!scene_enabled || models.contains(pgm_hash)) &&
            (!face_models || skinned_variants.contains(variant_hash))) return;
    }
    const auto model = OrderVertexModelReader{spirv}.Read();
    std::scoped_lock lock{models_mutex};
    if (scene_enabled) models.try_emplace(pgm_hash, model);
    if (face_models && variant_hash) {
        skinned_variants.try_emplace(variant_hash, model.kind == OrderVertexModel::Kind::Skinned);
    }
}

bool IsOrderSkinnedVertexShader(u64 variant_hash) {
    std::scoped_lock lock{models_mutex};
    const auto found = skinned_variants.find(variant_hash);
    return found != skinned_variants.end() && found->second;
}

void OnOrderSceneDraw(const OrderSceneDraw& draw) {
    if (OrderRayTracingRequested()) {
        scene.Take(draw);
    }
    NoteOrderSceneDraw(draw, ModelOf(draw.pipeline.GetStage(Shader::SwStage::Vertex).pgm_hash));
}

void OnOrderSceneFrame() {
    scene.OnFrame();
    NoteOrderSceneFrame();
}

std::optional<OrderSceneView> BuildOrderScene(Rasterizer& rasterizer) {
    return scene.Build(rasterizer);
}

u64 OrderSceneReport(u32 width, u32 height) {
    return scene.Report(width, height);
}

} // namespace Vulkan
