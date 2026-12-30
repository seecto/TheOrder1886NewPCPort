// Private adapter of the ambient occlusion denoiser. Included after Pass in vk_order_ao.cpp.
// Only the plan ABI is shared with the DLL. All Vulkan ownership stays here.
struct ShadowAdapter {
    using A = vk::AccessFlagBits2;
    using S = vk::PipelineStageFlagBits2;
    using D = vk::DescriptorType;
    using L = vk::ImageLayout;
    HMODULE module{};
    decltype(&ShadowDestroy) destroy{};
    void* context{};
    VmaAllocator allocator{};
    decltype(&vmaCreateImage) create_image = vmaCreateImage;
    VkBuffer constants{};
    VmaAllocation memory{};
    vk::UniqueSampler linear;
    vk::UniqueDescriptorSetLayout resources, uniforms;
    vk::UniqueDescriptorPool pool;
    vk::DescriptorSet set;
    vk::UniquePipelineLayout layout;
    std::array<vk::UniquePipeline, 32> pipelines;
    std::array<std::string, 32> labels;
    Target penumbra, encoded, motion, packed;
    decltype(&OcclusionSchedule) temporal{};
    ShadowFrame previous{};
    u32 restarts{};
    std::array<float, 2> prior_jitter{};
    std::array<float, 3> prior_eye{};
    std::array<Target, 16> temporary, history;
    bool first = true;
    u32 late_targets{};

    ~ShadowAdapter() {
        if (context) destroy(context);
        if (module) FreeLibrary(module);
        if (constants) vmaDestroyBuffer(allocator, constants, memory);
    }

    bool Init(Pass& pass, const Instance& instance) {
        wchar_t path[MAX_PATH]{};
        const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (!length || length >= MAX_PATH) return false;
        const auto dll = std::filesystem::path(path).parent_path() / L"order_sigma.dll";
        module = LoadLibraryExW(dll.c_str(), nullptr,
                                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) return false;
        const auto create = reinterpret_cast<decltype(&OcclusionCreate)>(GetProcAddress(module, "OcclusionCreate"));
        temporal = reinterpret_cast<decltype(temporal)>(GetProcAddress(module, "OcclusionSchedule"));
        destroy = reinterpret_cast<decltype(destroy)>(GetProcAddress(module, "ShadowDestroy"));
        if (!create || !temporal || !destroy) return false;
        context = create(sizeof(OcclusionFrame), sizeof(ShadowPlan));
        if (!context) return false;
        auto device = pass.device;
        allocator = instance.GetAllocator();
        const VkBufferCreateInfo ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 2048,
            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};
        const VmaAllocationCreateInfo alloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (!Success(vk::Result(vmaCreateBuffer(allocator, &ci, &alloc, &constants, &memory, nullptr)), "constants"))
            return false;
        if (!Keep(linear, device.createSamplerUnique({
            .magFilter = vk::Filter::eLinear, .minFilter = vk::Filter::eLinear,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge}))) return false;
        const auto stage = vk::ShaderStageFlagBits::eCompute;
        const vk::DescriptorSetLayoutBinding globals[]{
            {0, D::eSampler, 1, stage, &*pass.nearest}, {1, D::eSampler, 1, stage, &*linear},
            {2, D::eUniformBuffer, 1, stage}};
        if (!Keep(uniforms, device.createDescriptorSetLayoutUnique({.bindingCount=3,.pBindings=globals}))) return false;
        const vk::DescriptorPoolSize sizes[]{{D::eSampler, 2}, {D::eUniformBuffer, 1}};
        if (!Keep(pool, device.createDescriptorPoolUnique({.maxSets=1,.poolSizeCount=2,.pPoolSizes=sizes}))) return false;
        auto sets_result = device.allocateDescriptorSets({.descriptorPool=*pool, .descriptorSetCount=1,
                                                   .pSetLayouts=&*uniforms});
        if (!Success(sets_result.result, "descriptor sets") || sets_result.value.empty()) return false;
        set = sets_result.value.front();
        const vk::DescriptorBufferInfo info{constants, 0, ci.size};
        device.updateDescriptorSets(vk::WriteDescriptorSet{.dstSet=set,.dstBinding=2,.descriptorCount=1,
                                     .descriptorType=D::eUniformBuffer,.pBufferInfo=&info}, {});
        std::array<vk::DescriptorSetLayoutBinding, 16> bindings{};
        const u32 stores = 4, total = 16;
        for (u32 i = 0; i < total; ++i)
            bindings[i] = {i < stores ? 3+i : 20+i-stores, i < stores ? D::eStorageImage : D::eSampledImage, 1, stage};
        if (!Keep(resources, device.createDescriptorSetLayoutUnique({
            .flags=vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount=total,.pBindings=bindings.data()}))) return false;
        const vk::DescriptorSetLayout sets[]{*resources, *uniforms};
        if (!Keep(layout, device.createPipelineLayoutUnique({.setLayoutCount=2,.pSetLayouts=sets}))) return false;
        return true;
    }

    // The caller has finished work at the old extent. Keep immutable device
    // objects, but make the provider restart with empty history and a fresh pool.
    bool ResetExtent() {
        if (first) return true;
        const auto create = reinterpret_cast<decltype(&OcclusionCreate)>(
            GetProcAddress(module, "OcclusionCreate"));
        if (!create) return false;
        void* next = create(sizeof(OcclusionFrame), sizeof(ShadowPlan));
        if (!next) return false;
        destroy(context);
        context = next;
        auto release = [](Target& target) {
            target.view.reset();
            target.image.reset();
        };
        for (auto& target : temporary) release(target);
        for (auto& target : history) release(target);
        release(motion);
        release(packed);
        release(penumbra);
        release(encoded);
        previous = {};
        prior_jitter = {};
        prior_eye = {};
        first = true;
        return true;
    }

    static bool Success(vk::Result status, const char* operation) {
        if (status == vk::Result::eSuccess) return true;
        std::printf("NRD resource failure: %s result=%d\n", operation, int(status));
        ASSERT_MSG(status != vk::Result::eErrorDeviceLost, "DEVICE_LOST creating {}", operation);
        return false;
    }

    template<class T>
    static bool Keep(T& target, vk::ResultValue<T>&& result) {
        if (!Success(result.result, "device object")) return false;
        target = std::move(result.value);
        return true;
    }

    bool Allocate(Target& target, Pass& pass, vk::Format format, u32 divisor = 1) {
        const vk::ImageCreateInfo ci{
            .imageType = vk::ImageType::e2D, .format = format,
            .extent = {(pass.width+divisor-1)/divisor, (pass.height+divisor-1)/divisor, 1},
            .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage};
        const VkImageCreateInfo image_ci = static_cast<VkImageCreateInfo>(ci);
        const VmaAllocationCreateInfo alloc{.flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
                                             .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkImage image{};
        VmaAllocation memory{};
        VmaAllocationInfo info{};
        auto result = create_image(allocator, &image_ci, &alloc, &image, &memory, &info);
        if (!Success(vk::Result(result), "image")) return false;
        auto& owner = target.image.emplace(pass.device, allocator);
        owner.image = image;
        owner.allocation = memory;
        owner.size_bytes = info.size;
        owner.image_ci = ci;
        return Keep(target.view, pass.device.createImageViewUnique({
            .image = owner.image, .viewType = vk::ImageViewType::e2D, .format = format,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}}));
    }

    bool AllocateSignals(Pass& pass) {
        return Allocate(motion, pass, vk::Format::eR16G16Sfloat) &&
               Allocate(packed, pass, vk::Format::eR8G8B8A8Unorm) &&
               Allocate(penumbra, pass, vk::Format::eR8Unorm) &&
               Allocate(encoded, pass, vk::Format::eR8Unorm);
    }

    bool EnsurePipelines(Pass& pass, const ShadowPlan* plan, u32 frame) {
        u32 created{};
        std::chrono::steady_clock::duration build_time{};
        for (u32 i = 0; i < plan->count; ++i) {
            const auto& p = plan->passes[i];
            if (p.pipeline >= pipelines.size() || p.count > 16u || p.constant_bytes > 2048 ||
                p.constant_bytes % 4 || !p.bytes || p.bytes % 4 || !p.x || !p.y) return false;
            auto& pipeline = pipelines[p.pipeline];
            if (!pipeline) {
                const auto start = std::chrono::steady_clock::now();
                std::vector<u32> code(p.bytes / 4);
                std::memcpy(code.data(), p.spirv, p.bytes);
                auto shader = pass.device.createShaderModuleUnique({.codeSize=p.bytes, .pCode=code.data()});
                if (!Success(shader.result, "shader module")) return false;
                auto built = pass.device.createComputePipelineUnique({}, vk::ComputePipelineCreateInfo{
                    .stage={.stage=vk::ShaderStageFlagBits::eCompute,.module=*shader.value,.pName=p.entry},
                    .layout=*layout});
                if (!Success(built.result, "compute pipeline")) return false;
                pipeline = std::move(built.value);
                build_time += std::chrono::steady_clock::now() - start;
                ++created;
                // The next SDK schedule may invalidate the name before recording.
                labels[p.pipeline] = p.name ? p.name : "REBLUR compute";
            }
        }
        if (created) {
            std::printf("REBLUR pipeline build: count=%u ms=%.3f frame=%u\n", created,
                        std::chrono::duration<double, std::milli>(build_time).count(),
                        unsigned(frame));
        }
        return true;
    }

    std::shared_ptr<ShadowPlan> Plan(Pass& pass, const Instance& instance,
                                     const RayPush& ray, const OrderSceneView& scene,
                                     std::array<float, 2> jitter = {}) {
        if (!penumbra.image && !AllocateSignals(pass)) return {};
        ShadowFrame f{pass.width, pass.height, scene.frame};
        f.projection[0] = 1.0f / ray.ndc_to_view[0];
        f.projection[5] = 1.0f / ray.ndc_to_view[1];
        f.projection[10] = ray.world_to_view[0][3];
        f.projection[11] = 1.0f;
        f.projection[14] = ray.world_to_view[1][3];
        f.view[15] = 1.0f;
        for (u32 i = 0; i < 3; ++i) {
            for (u32 j = 0; j < 3; ++j) {
                f.view[4*j+i] = ray.world_to_view[j][i];
                f.view[12+i] -= f.view[4*j+i] * scene.eye[j];
            }
        }
        auto plan = std::make_shared<ShadowPlan>();
        if (!first && f.index == previous.index) return {};
        OcclusionFrame inputs{};
        inputs.current = f;
        inputs.radius = ray.radius;
        static const float max_blur = Setting("ORDER1886_REBLUR_RADIUS", 30.f);
        inputs.max_blur_pixels = max_blur;
        static const bool short_history = Setting("ORDER1886_REBLUR_SHORT", 0) == 1;
        inputs.history_frames = short_history ? 6 : 30;
        if (first) std::printf("REBLUR history cap %u frames\n", inputs.history_frames);
        if (first) std::printf("REBLUR maximum spatial radius %.2f px\n", max_blur);
        inputs.reset = first || f.index != previous.index + 1;
        std::memcpy(inputs.previous_projection, previous.projection, sizeof(f.projection));
        std::memcpy(inputs.previous_view, previous.view, sizeof(f.view));
        for (u32 i = 0; i < 2; ++i) {
            inputs.jitter[i] = -jitter[i];
            inputs.previous_jitter[i] = prior_jitter[i];
            prior_jitter[i] = inputs.jitter[i];
            inputs.reset |= std::abs(f.projection[5*i] - previous.projection[5*i]) > 0.05f;
        }
        float facing = 0;
        for (u32 i = 0; i < 3; ++i) {
            facing += f.view[4*i+2] * previous.view[4*i+2];
            inputs.reset |= std::abs(scene.eye[i] - prior_eye[i]) > 1.0f;
            prior_eye[i] = scene.eye[i];
        }
        inputs.reset |= facing < 0.94f;
        if (inputs.reset) ++restarts;
        const int error = temporal(context, &inputs, plan.get());
        previous = f;
        if (error || !plan->count || plan->count > 32 || plan->resource_set != 0 ||
            plan->sampler_set != 1 || plan->constant_binding != 2 || plan->sampler_base != 0) {
            std::printf("REBLUR adapter rejected plan %d\n", error);
            return {};
        }
        if (!EnsurePipelines(pass, plan.get(), f.index)) return {};
        for (u32 i = 0; i < plan->count; ++i) {
            const auto& p = plan->passes[i];
            for (u32 j = 0; j < p.count; ++j) {
                const auto& r = p.images[j];
                if (r.writable ? (r.binding < 3 || r.binding > 6u) : (r.binding < 20 || r.binding > 31u))
                    return {};
                if (r.slot != Scratch && r.slot != History) continue;
                if (r.index >= temporary.size() || !r.divisor) return {};
                auto& t = (r.slot == Scratch ? temporary : history)[r.index];
                if (!t.image) {
                    if (!first) {
                        std::printf("REBLUR late target: count=%u slot=%s index=%u frame=%u\n",
                                    ++late_targets,
                                    r.slot == Scratch ? "scratch" : "history",
                                    unsigned(r.index), unsigned(f.index));
                        return {};
                    }
                    const auto format = static_cast<vk::Format>(r.format);
                    if (!Allocate(t, pass, format, r.divisor)) return {};
                }
            }
        }
        if (first) std::printf("REBLUR temporal plan: %ux%u, %u dispatches incl. clears\n",
                               pass.width, pass.height, plan->count);
        first = false;
        return plan;
    }

    void Begin(vk::CommandBuffer cmd, bool initialise) const {
        if (!initialise) return;
        const auto init = [&](const Target& t) {
            if (!t.image) return;
            const vk::ImageMemoryBarrier2 b{
                .dstStageMask=S::eComputeShader, .dstAccessMask=A::eShaderRead|A::eShaderWrite,
                .newLayout=L::eGeneral, .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .image=*t.image,
                .subresourceRange={vk::ImageAspectFlagBits::eColor,0,1,0,1}};
            cmd.pipelineBarrier2({.imageMemoryBarrierCount=1,.pImageMemoryBarriers=&b});
        };
        init(penumbra);
        init(encoded);
        init(motion);
        init(packed);
        for (auto& t : temporary) init(t);
        for (auto& t : history) init(t);
    }

    void Execute(vk::CommandBuffer cmd, const ShadowPlan& plan, vk::ImageView depth) const {
        const auto barrier = [&](vk::PipelineStageFlags2 src, vk::AccessFlags2 from,
                                 vk::PipelineStageFlags2 dst, vk::AccessFlags2 to) {
            const vk::MemoryBarrier2 b{.srcStageMask=src,.srcAccessMask=from,
                                        .dstStageMask=dst,.dstAccessMask=to};
            cmd.pipelineBarrier2({.memoryBarrierCount=1,.pMemoryBarriers=&b});
        };
        const auto point = vk::PipelineBindPoint::eCompute;
        cmd.bindDescriptorSets(point, *layout, 1, set, {});
        for (u32 i = 0; i < plan.count; ++i) {
            const auto& p = plan.passes[i];
            cmd.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{.pLabelName=labels[p.pipeline].c_str()});
            if (p.constant_bytes) {
                barrier(S::eComputeShader | S::eTransfer, A::eUniformRead | A::eTransferWrite,
                        S::eTransfer, A::eTransferWrite);
                cmd.updateBuffer(constants, 0, p.constant_bytes, p.constants);
                barrier(S::eTransfer, A::eTransferWrite, S::eComputeShader, A::eUniformRead);
            }
            std::array<vk::DescriptorImageInfo,16> info{};
            std::array<vk::WriteDescriptorSet,16> writes{};
            for (u32 j = 0; j < p.count; ++j) {
                const auto& r = p.images[j];
                info[j].imageLayout = L::eGeneral;
                switch (r.slot) {
                case Depth: info[j].imageView = depth; break;
                case Normal: info[j].imageView = *packed.view; break;
                case ::Motion: info[j].imageView = *motion.view; break;
                case HitDistance: info[j].imageView = *penumbra.view; break;
                case ::Occlusion: info[j].imageView = *encoded.view; break;
                case Penumbra: info[j].imageView = *penumbra.view; break;
                case Visibility: info[j].imageView = *encoded.view; break;
                case Scratch: info[j].imageView = *temporary[r.index].view; break;
                case History: info[j].imageView = *history[r.index].view; break;
                }
                writes[j] = {.dstBinding=r.binding,.descriptorCount=1,
                             .descriptorType=r.writable ? D::eStorageImage : D::eSampledImage,
                             .pImageInfo=&info[j]};
            }
            cmd.bindPipeline(point, *pipelines[p.pipeline]);
            cmd.pushDescriptorSetKHR(point, *layout, 0, {p.count, writes.data()});
            cmd.dispatch(p.x, p.y, 1);
            barrier(S::eComputeShader, A::eShaderWrite, S::eComputeShader, A::eShaderRead|A::eShaderWrite);
            cmd.endDebugUtilsLabelEXT();
        }
    }
};
