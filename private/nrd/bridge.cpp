#include "bridge.h"
#include <NRD.h>
#include <cstring>
#include <initializer_list>

static_assert(NRD_VERSION_MAJOR == 4 && NRD_VERSION_MINOR == 17 && NRD_VERSION_BUILD == 1);
constexpr nrd::Identifier id = 1;

static void* Create(nrd::Denoiser type) {
    auto lib = nrd::GetLibraryDesc();
    if (lib->normalEncoding != nrd::NormalEncoding::RGBA8_UNORM) return nullptr;
    nrd::DenoiserDesc denoiser{id, type};
    nrd::InstanceCreationDesc config{};
    config.denoisers = &denoiser;
    config.denoisersNum = 1;
    nrd::Instance* instance = nullptr;
    return nrd::CreateInstance(config, instance) == nrd::Result::SUCCESS ? instance : nullptr;
}

SHADOW_API void* ShadowCreate(uint32_t size, uint32_t plan) {
    if (size != sizeof(ShadowFrame) || plan != sizeof(ShadowPlan)) return nullptr;
    return Create(nrd::Denoiser::SIGMA_SHADOW);
}

SHADOW_API void* OcclusionCreate(uint32_t size, uint32_t plan) {
    if (size != sizeof(OcclusionFrame) || plan != sizeof(ShadowPlan)) return nullptr;
    return Create(nrd::Denoiser::REBLUR_DIFFUSE_OCCLUSION);
}

SHADOW_API void ShadowDestroy(void* handle) {
    if (handle) nrd::DestroyInstance(*static_cast<nrd::Instance*>(handle));
}

// Return Vulkan format numbers, keeping the SDK format enum private.
static uint32_t Format(nrd::Format value) {
    using F = nrd::Format;
    switch (value) {
    case F::R8_UNORM: return 9;
    case F::R8_UINT: return 13;
    case F::RG8_UNORM: return 16;
    case F::RGBA8_UNORM: return 37;
    case F::R16_UNORM: return 70;
    case F::R16_UINT: return 74;
    case F::R16_SFLOAT: return 76;
    case F::RG16_SFLOAT: return 83;
    case F::R32_UINT: return 98;
    case F::R32_SFLOAT: return 100;
    default: return 0;
    }
}

static int Schedule(void* handle, const ShadowFrame* frame, ShadowPlan* out, const OcclusionFrame* ao) {
    if (!handle || !frame || !out) return 1;
    out->count = 0;
    if (!frame->width || !frame->height || frame->width > 8192 || frame->height > 8192) return 2;
    auto& instance = *static_cast<nrd::Instance*>(handle);
    nrd::CommonSettings common{};
    for (auto size : {common.resourceSize, common.resourceSizePrev, common.rectSize, common.rectSizePrev}) {
        size[0] = uint16_t(frame->width);
        size[1] = uint16_t(frame->height);
    }
    for (auto dst : {common.viewToClipMatrix, common.viewToClipMatrixPrev})
        std::memcpy(dst, frame->projection, sizeof(frame->projection));
    for (auto dst : {common.worldToViewMatrix, common.worldToViewMatrixPrev})
        std::memcpy(dst, frame->view, sizeof(frame->view));
    common.frameIndex = frame->index;
    common.accumulationMode = nrd::AccumulationMode::RESTART;
    nrd::SigmaSettings sigma{};
    std::memcpy(sigma.lightDirection, frame->sun, sizeof(frame->sun));
    sigma.maxStabilizedFrameNum = 0;
    nrd::ReblurSettings reblur{};
    if (ao) {
        if (!(ao->radius > 0 && ao->radius <= 100)) return 8;
        if (!(ao->max_blur_pixels >= 1 && ao->max_blur_pixels <= 64)) return 9;
        reblur.maxBlurRadius = ao->max_blur_pixels;
        if (ao->history_frames != 6 && ao->history_frames != 30) return 10;
        reblur.maxAccumulatedFrameNum = ao->history_frames;
        reblur.hitDistanceParameters = {ao->radius, 1e-6f, 1.f, -25.f};
        common.motionVectorScale[0] = 1.f / frame->width;
        common.motionVectorScale[1] = 1.f / frame->height;
        std::memcpy(common.cameraJitter, ao->jitter, sizeof(ao->jitter));
        std::memcpy(common.cameraJitterPrev, ao->reset ? ao->jitter : ao->previous_jitter, sizeof(ao->jitter));
        if (!ao->reset) {
            common.accumulationMode = nrd::AccumulationMode::CONTINUE;
            std::memcpy(common.viewToClipMatrixPrev, ao->previous_projection, sizeof(frame->projection));
            std::memcpy(common.worldToViewMatrixPrev, ao->previous_view, sizeof(frame->view));
        }
    }
    if (nrd::SetCommonSettings(instance, common) != nrd::Result::SUCCESS ||
        nrd::SetDenoiserSettings(instance, id, ao ? static_cast<const void*>(&reblur) : &sigma) != nrd::Result::SUCCESS) return 3;
    auto desc = nrd::GetInstanceDesc(instance);
    auto offsets = nrd::GetLibraryDesc()->spirvBindingOffsets;
    out->sampler_set = desc->constantBufferAndSamplersSpaceIndex;
    out->resource_set = desc->resourcesSpaceIndex;
    out->sampler_base = offsets.samplerOffset + desc->samplersBaseRegisterIndex;
    out->constant_binding = offsets.constantBufferOffset + desc->constantBufferRegisterIndex;
    const nrd::DispatchDesc* dispatches{};
    uint32_t count{};
    if (nrd::GetComputeDispatches(instance, &id, 1, dispatches, count) != nrd::Result::SUCCESS ||
        !count || count > 32 || desc->samplersNum != 2) return 4;
    for (uint32_t i = 0; i < count; ++i) {
        const auto& d = dispatches[i];
        auto& p = out->passes[i];
        if (d.pipelineIndex >= desc->pipelinesNum || d.resourcesNum > 16 ||
            d.constantBufferDataSize > sizeof(p.constants)) return 5;
        auto code = desc->pipelines[d.pipelineIndex].computeShaderSPIRV;
        if (!code.bytecode || !code.size || code.size > UINT32_MAX || code.size % 4) return 6;
        p.spirv = code.bytecode;
        p.bytes = uint32_t(code.size);
        p.entry = desc->shaderEntryPoint;
        p.name = d.name;
        p.pipeline = d.pipelineIndex;
        p.x = d.gridWidth;
        p.y = d.gridHeight;
        p.count = d.resourcesNum;
        p.constant_bytes = d.constantBufferDataSize;
        if (p.constant_bytes) std::memcpy(p.constants, d.constantBufferData, p.constant_bytes);
        uint32_t read = offsets.textureOffset + desc->resourcesBaseRegisterIndex;
        uint32_t write = offsets.storageTextureAndBufferOffset + desc->resourcesBaseRegisterIndex;
        for (uint32_t j = 0; j < p.count; ++j) {
            const auto& r = d.resources[j];
            auto& im = p.images[j];
            im = {};
            im.writable = r.descriptorType == nrd::DescriptorType::STORAGE_TEXTURE;
            im.binding = im.writable ? write++ : read++;
            im.divisor = 1;
            using R = nrd::ResourceType;
            switch (r.type) {
            case R::IN_MV: im.slot = Motion; break;
            case R::IN_DIFF_HITDIST: im.slot = HitDistance; break;
            case R::OUT_DIFF_HITDIST: im.slot = Occlusion; break;
            case R::IN_VIEWZ: im.slot = Depth; break;
            case R::IN_NORMAL_ROUGHNESS: im.slot = Normal; break;
            case R::IN_PENUMBRA: im.slot = Penumbra; break;
            case R::OUT_SHADOW_TRANSLUCENCY: im.slot = Visibility; break;
            case R::PERMANENT_POOL:
            case R::TRANSIENT_POOL: {
                const bool permanent = r.type == R::PERMANENT_POOL;
                im.slot = permanent ? History : Scratch;
                im.index = r.indexInPool;
                if (im.index >= (permanent ? desc->permanentPoolSize : desc->transientPoolSize)) return 7;
                auto tex = (permanent ? desc->permanentPool : desc->transientPool)[im.index];
                im.divisor = tex.downsampleFactor;
                im.format = Format(tex.format);
                if (!im.format || !im.divisor) return 100 + int(tex.format);
                break;
            }
            default: return 200 + int(r.type);
            }
        }
    }
    out->count = count;
    return 0;
}

SHADOW_API int ShadowSchedule(void* handle, const ShadowFrame* frame, ShadowPlan* out) {
    return Schedule(handle, frame, out, nullptr);
}

SHADOW_API int OcclusionSchedule(void* handle, const OcclusionFrame* frame, ShadowPlan* out) {
    return frame ? Schedule(handle, &frame->current, out, frame) : 1;
}
