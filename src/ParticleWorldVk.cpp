#include "ParticleWorldVk.h"
#include "SimBindings.h"
#include "log.h"
#include <glm/gtc/packing.hpp>
#include <cassert>
#include <cstring>

namespace {
    constexpr VkBufferUsageFlags k_storage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    constexpr VkBufferUsageFlags k_dst = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    constexpr VkBufferUsageFlags k_src = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;

    constexpr VkPipelineStageFlags2 k_shaderStages = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    constexpr VkShaderStageFlags k_pushStages = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;

    struct BillboardPush {
        uint32_t hasTextureArray;
        uint32_t softEnabled;
        float nearPlane;
        float farPlane;
        float softFade;
    };

    struct SortPush {
        uint32_t bitShift;
        uint32_t pingPong;
    };

    uint32_t Groups(const uint32_t count) {
        return (count + 255) / 256;
    }

    void GlobalBarrier(VkCommandBuffer cmd, const VkPipelineStageFlags2 srcStage, const VkAccessFlags2 srcAccess, const VkPipelineStageFlags2 dstStage, const VkAccessFlags2 dstAccess) {
        VkMemoryBarrier2 barrier {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2
        };
        barrier.srcStageMask = srcStage;
        barrier.srcAccessMask = srcAccess;
        barrier.dstStageMask = dstStage;
        barrier.dstAccessMask = dstAccess;

        VkDependencyInfo dep {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO
        };
        dep.memoryBarrierCount = 1;
        dep.pMemoryBarriers = &barrier;

        vkCmdPipelineBarrier2(cmd, &dep);
    }

    void ImageBarrier(VkCommandBuffer cmd, VkImage image, const VkImageLayout from, const VkImageLayout to,
            const VkPipelineStageFlags2 srcStage, const VkAccessFlags2 srcAccess, const VkPipelineStageFlags2 dstStage, const VkAccessFlags2 dstAccess) {
        VkImageMemoryBarrier2 barrier {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2
        };
        barrier.srcStageMask = srcStage;
        barrier.srcAccessMask = srcAccess;
        barrier.dstStageMask = dstStage;
        barrier.dstAccessMask = dstAccess;
        barrier.oldLayout = from;
        barrier.newLayout = to;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = {
            VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1
        };

        VkDependencyInfo dep {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO
        };
        dep.imageMemoryBarrierCount = 1;
        dep.pImageMemoryBarriers = &barrier;

        vkCmdPipelineBarrier2(cmd, &dep);
    }
}

ParticleWorldVk::ParticleWorldVk(VkParticleHost& host, const VkParticleTargets& targets) : m_host(host), m_targets(targets) {
}

ParticleWorldVk::~ParticleWorldVk() {
    if (!m_device) {
        return;
    }

    vkDeviceWaitIdle(m_device);

    const std::array pipelines = {
        m_spawn, m_update, m_lifetime, m_collision, m_keygen,
        m_indirectArgs, m_radixCount, m_radixPrefix, m_radixScatter, m_billboard
    };

    for (const VkPipeline pipeline : pipelines) {
        if (pipeline) {
            vkDestroyPipeline(m_device, pipeline, nullptr);
        }
    }

    if (m_layout) vkDestroyPipelineLayout(m_device, m_layout, nullptr);
    if (m_pool) vkDestroyDescriptorPool(m_device, m_pool, nullptr);
    if (m_bufferLayout) vkDestroyDescriptorSetLayout(m_device, m_bufferLayout, nullptr);
    if (m_uboLayout) vkDestroyDescriptorSetLayout(m_device, m_uboLayout, nullptr);
    if (m_textureLayout) vkDestroyDescriptorSetLayout(m_device, m_textureLayout, nullptr);
    if (m_sampler) vkDestroySampler(m_device, m_sampler, nullptr);
    if (m_depthSampler) vkDestroySampler(m_device, m_depthSampler, nullptr);

    const std::array images = {
        &m_lutColour, &m_lutScalar, &m_placeholderDepth, &m_placeholderArray
    };

    for (VkParticleImage* image : images) {
        if (image->image) {
            m_host.DestroyImage(*image);
        }
    }

    const std::array buffers = {
        &m_particles, &m_deadList, &m_deadCount, &m_indirect, &m_sortKeys, &m_emitters, &m_sortKeysAlt,
        &m_histogram, &m_sortCount, &m_sortDispatch, &m_worldUbo, &m_cameraUbo, &m_identity, &m_lutStaging, &m_readback
    };

    for (VkParticleBuffer* buffer : buffers) {
        if (buffer->buffer) {
            m_host.DestroyBuffer(*buffer);
        }
    }
}

void ParticleWorldVk::Initialize(const uint32_t maxParticles, const std::string& shaderDir) {
    assert(maxParticles % k_threadGroup == 0 && "maxParticles must be a multiple of 256");
    assert(!m_initialized);

    m_device = m_host.Device();
    m_maxParticles = maxParticles;

    std::string dir = shaderDir;
    if (!dir.empty() && dir.back() != '/' && dir.back() != '\\') {
        dir += '/';
    }

    CreateBuffers();
    UploadInitialData();
    CreateImages();
    CreateDescriptors();
    CreatePipelines(dir);

    m_initialized = m_spawn && m_update && m_lifetime && m_collision && m_keygen &&
        m_indirectArgs && m_radixCount && m_radixPrefix && m_radixScatter && m_billboard;
    if (!m_initialized) {
        LOG_ERROR("ParticleWorldVk: pipeline creation failed, particles disabled");
    }
}

void ParticleWorldVk::CreateBuffers() {
    const VkDeviceSize max = m_maxParticles;
    const VkDeviceSize groups = max / k_threadGroup;

    m_particles = m_host.CreateBuffer(max * sizeof(Particle), k_storage | k_dst, false);
    m_deadList = m_host.CreateBuffer(max * sizeof(uint32_t), k_storage | k_dst, false);
    m_deadCount = m_host.CreateBuffer(sizeof(uint32_t), k_storage | k_dst | k_src, false);
    m_indirect = m_host.CreateBuffer(sizeof(DrawArraysIndirectCommand), k_storage | k_dst | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, false);
    m_sortKeys = m_host.CreateBuffer(max * sizeof(SortEntry), k_storage | k_dst, false);
    m_sortKeysAlt = m_host.CreateBuffer(max * sizeof(SortEntry), k_storage, false);
    m_emitters = m_host.CreateBuffer(k_maxEmitters * sizeof(GpuEmitterData), k_storage | k_dst, false);
    m_histogram = m_host.CreateBuffer(k_radixBuckets * groups * sizeof(uint32_t), k_storage, false);
    m_sortCount = m_host.CreateBuffer(sizeof(uint32_t), k_storage | k_dst, false);
    m_sortDispatch = m_host.CreateBuffer(3 * sizeof(uint32_t), k_storage | k_dst | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, false);
    m_worldUbo = m_host.CreateBuffer(sizeof(WorldParams), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | k_dst, false);
    m_cameraUbo = m_host.CreateBuffer(sizeof(CameraParams), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | k_dst, false);
    m_identity = m_host.CreateBuffer(max * sizeof(uint32_t), k_src | k_dst, false);
    m_lutStaging = m_host.CreateBuffer(2 * k_maxEmitters * k_lutRowBytes, k_src | k_dst, false);

    const uint32_t frames = m_host.FrameOverlap();
    m_readback = m_host.CreateBuffer(frames * sizeof(uint32_t), k_dst, true);
    std::memset(m_readback.mapped, 0xFF, frames * sizeof(uint32_t));
    m_readbackValid.assign(frames, false);
}

void ParticleWorldVk::UploadInitialData() const {
    const VkDeviceSize identityBytes = m_maxParticles * sizeof(uint32_t);
    const VkDeviceSize sortBytes = m_maxParticles * sizeof(SortEntry);

    VkParticleBuffer staging = m_host.CreateBuffer(identityBytes + sortBytes, k_src, true);
    auto* indices = static_cast<uint32_t*>(staging.mapped);
    for (uint32_t i = 0; i < m_maxParticles; ++i) {
        indices[i] = i;
    }

    auto* entries = reinterpret_cast<SortEntry*>(static_cast<uint8_t*>(staging.mapped) + identityBytes);
    for (uint32_t i = 0; i < m_maxParticles; ++i) {
        entries[i] = { 0, 0xFFFFFFFFu };
    }

    m_host.ImmediateSubmit([&](VkCommandBuffer cmd) {
        const VkBufferCopy identityCopy { 0, 0, identityBytes };
        vkCmdCopyBuffer(cmd, staging.buffer, m_identity.buffer, 1, &identityCopy);
        vkCmdCopyBuffer(cmd, staging.buffer, m_deadList.buffer, 1, &identityCopy);

        const VkBufferCopy sortCopy { identityBytes, 0, sortBytes };
        vkCmdCopyBuffer(cmd, staging.buffer, m_sortKeys.buffer, 1, &sortCopy);

        vkCmdFillBuffer(cmd, m_particles.buffer, 0, VK_WHOLE_SIZE, 0);
        vkCmdFillBuffer(cmd, m_deadCount.buffer, 0, VK_WHOLE_SIZE, m_maxParticles);
        vkCmdFillBuffer(cmd, m_sortCount.buffer, 0, VK_WHOLE_SIZE, 0);
        vkCmdFillBuffer(cmd, m_emitters.buffer, 0, VK_WHOLE_SIZE, 0);
        vkCmdFillBuffer(cmd, m_worldUbo.buffer, 0, VK_WHOLE_SIZE, 0);
        vkCmdFillBuffer(cmd, m_cameraUbo.buffer, 0, VK_WHOLE_SIZE, 0);

        const uint32_t dispatch[3] = { 0, 1, 1 };
        vkCmdUpdateBuffer(cmd, m_sortDispatch.buffer, 0, sizeof(dispatch), dispatch);

        const DrawArraysIndirectCommand draw { 0, 1, 0, 0 };
        vkCmdUpdateBuffer(cmd, m_indirect.buffer, 0, sizeof(draw), &draw);

        GlobalBarrier(cmd, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            k_shaderStages | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT |
            VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT
        );
    });

    m_host.DestroyBuffer(staging);
}

void ParticleWorldVk::CreateImages() {
    constexpr VkImageUsageFlags lutUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    m_lutColour = m_host.CreateImage({ k_lutWidth, k_maxEmitters }, 1,
        VK_FORMAT_R16G16B16A16_SFLOAT, lutUsage, VK_IMAGE_VIEW_TYPE_2D);
    m_lutScalar = m_host.CreateImage({ k_lutWidth, k_maxEmitters }, 1,
        VK_FORMAT_R16G16B16A16_SFLOAT, lutUsage, VK_IMAGE_VIEW_TYPE_2D);

    m_placeholderDepth = m_host.CreateImage({ 1, 1 }, 1,
        VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_VIEW_TYPE_2D);
    m_placeholderArray = m_host.CreateImage({ 1, 1 }, 1,
        VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_VIEW_TYPE_2D_ARRAY);

    VkSamplerCreateInfo info {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO
    };
    info.magFilter = VK_FILTER_LINEAR;
    info.minFilter = VK_FILTER_LINEAR;
    info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.maxLod = VK_LOD_CLAMP_NONE;
    vkCreateSampler(m_device, &info, nullptr, &m_sampler);

    info.magFilter = VK_FILTER_NEAREST;
    info.minFilter = VK_FILTER_NEAREST;
    info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    vkCreateSampler(m_device, &info, nullptr, &m_depthSampler);
}

void ParticleWorldVk::CreateDescriptors() {
    const auto makeLayout = [this](const VkDescriptorType type, const uint32_t count) {
        std::vector<VkDescriptorSetLayoutBinding> bindings(count);
        for (uint32_t i = 0; i < count; ++i) {
            bindings[i] = { i, type, 1, k_pushStages, nullptr };
        }

        VkDescriptorSetLayoutCreateInfo info {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO
        };
        info.bindingCount = count;
        info.pBindings = bindings.data();

        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        vkCreateDescriptorSetLayout(m_device, &info, nullptr, &layout);
        return layout;
    };

    m_bufferLayout = makeLayout(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, SimBindings::UserBindingStart);
    m_uboLayout = makeLayout(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2);
    m_textureLayout = makeLayout(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4);

    const uint32_t frames = m_host.FrameOverlap();
    const VkDescriptorPoolSize sizes[] = {
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, SimBindings::UserBindingStart },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4 * frames },
    };

    VkDescriptorPoolCreateInfo poolInfo { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    poolInfo.maxSets = 2 + frames;
    poolInfo.poolSizeCount = 3;
    poolInfo.pPoolSizes = sizes;
    vkCreateDescriptorPool(m_device, &poolInfo, nullptr, &m_pool);

    std::vector layouts = {
        m_bufferLayout, m_uboLayout
    };
    layouts.insert(layouts.end(), frames, m_textureLayout);
    std::vector<VkDescriptorSet> sets(layouts.size());

    VkDescriptorSetAllocateInfo allocInfo {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO
    };
    allocInfo.descriptorPool = m_pool;
    allocInfo.descriptorSetCount = static_cast<uint32_t>(layouts.size());
    allocInfo.pSetLayouts = layouts.data();
    vkAllocateDescriptorSets(m_device, &allocInfo, sets.data());

    m_bufferSet = sets[0];
    m_uboSet = sets[1];
    m_textureSets.assign(sets.begin() + 2, sets.end());

    const VkBuffer storage[SimBindings::UserBindingStart] = {
        m_particles.buffer, m_deadList.buffer, m_deadCount.buffer, m_indirect.buffer, m_sortKeys.buffer,
        m_emitters.buffer, m_sortKeysAlt.buffer, m_histogram.buffer, m_sortCount.buffer, m_sortDispatch.buffer
    };
    const VkBuffer ubos[2] = {
        m_cameraUbo.buffer, m_worldUbo.buffer
    };

    VkDescriptorBufferInfo infos[SimBindings::UserBindingStart + 2];
    VkWriteDescriptorSet writes[SimBindings::UserBindingStart + 2];
    for (uint32_t i = 0; i < SimBindings::UserBindingStart + 2; ++i) {
        const bool isUbo = i >= SimBindings::UserBindingStart;
        const uint32_t binding = isUbo ? i - SimBindings::UserBindingStart : i;
        infos[i] = {
            isUbo ? ubos[binding] : storage[binding], 0, VK_WHOLE_SIZE
        };

        writes[i] = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET
        };
        writes[i].dstSet = isUbo ? m_uboSet : m_bufferSet;
        writes[i].dstBinding = binding;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = isUbo ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &infos[i];
    }
    vkUpdateDescriptorSets(m_device, SimBindings::UserBindingStart + 2, writes, 0, nullptr);

    for (uint32_t frame = 0; frame < frames; ++frame) {
        WriteTextureSet(frame);
    }

    const VkDescriptorSetLayout setLayouts[] = {
        m_bufferLayout, m_uboLayout, m_textureLayout
    };
    constexpr VkPushConstantRange push {
        k_pushStages, 0, k_pushSize
    };

    VkPipelineLayoutCreateInfo layoutInfo {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO
    };
    layoutInfo.setLayoutCount = 3;
    layoutInfo.pSetLayouts = setLayouts;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &push;
    vkCreatePipelineLayout(m_device, &layoutInfo, nullptr, &m_layout);
}

void ParticleWorldVk::WriteTextureSet(const uint32_t frame) const {
    const VkDescriptorImageInfo images[4] = {
        { m_depthSampler, m_depthView ? m_depthView : m_placeholderDepth.view,
            m_depthView ? m_depthLayout : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
        },
        { m_sampler, m_textureArray ? m_textureArray : m_placeholderArray.view,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
        },
        { m_sampler, m_lutColour.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
        { m_sampler, m_lutScalar.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
    };

    VkWriteDescriptorSet writes[4];
    for (uint32_t i = 0; i < 4; ++i) {
        writes[i] = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET
        };
        writes[i].dstSet = m_textureSets[frame];
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[i].pImageInfo = &images[i];
    }
    vkUpdateDescriptorSets(m_device, 4, writes, 0, nullptr);
}

void ParticleWorldVk::CreatePipelines(const std::string& shaderDir) {
    m_spawn = CreateComputePipeline(shaderDir + "particle_spawn.glsl");
    m_update = CreateComputePipeline(shaderDir + "particle_update.glsl");
    m_lifetime = CreateComputePipeline(shaderDir + "particle_lifetime.glsl");
    m_collision = CreateComputePipeline(shaderDir + "particle_collision.glsl");
    m_keygen = CreateComputePipeline(shaderDir + "particle_sort_keygen.glsl");
    m_indirectArgs = CreateComputePipeline(shaderDir + "particle_indirect.glsl");
    m_radixCount = CreateComputePipeline(shaderDir + "particle_sort_radix_count.glsl");
    m_radixPrefix = CreateComputePipeline(shaderDir + "particle_sort_radix_prefix.glsl");
    m_radixScatter = CreateComputePipeline(shaderDir + "particle_sort_radix_scatter.glsl");
    m_billboard = CreateBillboardPipeline(shaderDir + "particle_billboard.vert", shaderDir + "particle_billboard.frag");
}

VkPipeline ParticleWorldVk::CreateComputePipeline(const std::string& path) const {
    VkShaderModule module = m_host.CompileShader(path, VK_SHADER_STAGE_COMPUTE_BIT);
    if (!module) {
        LOG_ERROR("ParticleWorldVk: failed to compile {}", path);
        return VK_NULL_HANDLE;
    }

    VkComputePipelineCreateInfo info {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO
    };
    info.stage = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO
    };
    info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    info.stage.module = module;
    info.stage.pName = "main";
    info.layout = m_layout;

    VkPipeline pipeline = VK_NULL_HANDLE;
    vkCreateComputePipelines(m_device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
    vkDestroyShaderModule(m_device, module, nullptr);
    return pipeline;
}

VkPipeline ParticleWorldVk::CreateBillboardPipeline(const std::string& vertPath, const std::string& fragPath) const {
    VkShaderModule vert = m_host.CompileShader(vertPath, VK_SHADER_STAGE_VERTEX_BIT);
    VkShaderModule frag = m_host.CompileShader(fragPath, VK_SHADER_STAGE_FRAGMENT_BIT);
    if (!vert || !frag) {
        LOG_ERROR("ParticleWorldVk: failed to compile billboard shaders");
        if (vert) vkDestroyShaderModule(m_device, vert, nullptr);
        if (frag) vkDestroyShaderModule(m_device, frag, nullptr);
        return VK_NULL_HANDLE;
    }

    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vert, .pName = "main" },

        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = frag, .pName = "main" },
    };

    VkPipelineVertexInputStateCreateInfo vertexInput {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO
    };

    VkPipelineInputAssemblyStateCreateInfo inputAssembly {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO
    };
    inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo viewport {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO
    };
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo raster {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO
    };
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.lineWidth = 1.f;

    VkPipelineMultisampleStateCreateInfo multisample {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO
    };
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineDepthStencilStateCreateInfo depth {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO
    };
    depth.depthTestEnable = VK_TRUE;
    depth.depthWriteEnable = VK_FALSE;
    depth.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;

    VkPipelineColorBlendAttachmentState blendAttachment {};
    blendAttachment.blendEnable = VK_TRUE;
    blendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
    blendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
    blendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    blendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;
    blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

    VkPipelineColorBlendStateCreateInfo blend {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO
    };
    blend.attachmentCount = 1;
    blend.pAttachments = &blendAttachment;

    constexpr VkDynamicState dynamicStates[] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR
    };
    VkPipelineDynamicStateCreateInfo dynamic {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO
    };
    dynamic.dynamicStateCount = 2;
    dynamic.pDynamicStates = dynamicStates;

    VkPipelineRenderingCreateInfo rendering {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO
    };
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachmentFormats = &m_targets.colour;
    rendering.depthAttachmentFormat = m_targets.depth;
    rendering.stencilAttachmentFormat = m_targets.stencil;

    VkGraphicsPipelineCreateInfo info {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO
    };
    info.pNext = &rendering;
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &vertexInput;
    info.pInputAssemblyState = &inputAssembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &multisample;
    info.pDepthStencilState = &depth;
    info.pColorBlendState = &blend;
    info.pDynamicState = &dynamic;
    info.layout = m_layout;

    VkPipeline pipeline = VK_NULL_HANDLE;
    vkCreateGraphicsPipelines(m_device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
    vkDestroyShaderModule(m_device, vert, nullptr);
    vkDestroyShaderModule(m_device, frag, nullptr);
    return pipeline;
}

void ParticleWorldVk::Push(VkCommandBuffer cmd, const void* data, const uint32_t size) const {
    vkCmdPushConstants(cmd, m_layout, k_pushStages, 0, size, data);
}

void ParticleWorldVk::ComputeBarrier(VkCommandBuffer cmd, const VkPipelineStageFlags2 extraDst, const VkAccessFlags2 extraAccess) {
    GlobalBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | extraDst,
        VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | extraAccess
    );
}

void ParticleWorldVk::RecordClear(VkCommandBuffer cmd) {
    vkCmdFillBuffer(cmd, m_particles.buffer, 0, VK_WHOLE_SIZE, 0);

    const VkBufferCopy copy {
        0, 0, m_maxParticles * sizeof(uint32_t)
    };
    vkCmdCopyBuffer(cmd, m_identity.buffer, m_deadList.buffer, 1, &copy);

    vkCmdFillBuffer(cmd, m_deadCount.buffer, 0, VK_WHOLE_SIZE, m_maxParticles);
    m_pendingClear = false;
}

void ParticleWorldVk::RecordLutUpload(VkCommandBuffer cmd) {
    std::vector<VkBufferImageCopy> colourCopies;
    std::vector<VkBufferImageCopy> scalarCopies;
    constexpr VkDeviceSize scalarBase = k_maxEmitters * k_lutRowBytes;

    BakeDirtyLutRows([&](const uint32_t row, const glm::vec4* colour, const glm::vec4* scalar) {
        uint64_t packed[k_lutWidth];

        for (uint32_t i = 0; i < k_lutWidth; ++i) {
            packed[i] = glm::packHalf4x16(colour[i]);
        }
        const VkDeviceSize colourOffset = row * k_lutRowBytes;
        vkCmdUpdateBuffer(cmd, m_lutStaging.buffer, colourOffset, k_lutRowBytes, packed);

        for (uint32_t i = 0; i < k_lutWidth; ++i) {
            packed[i] = glm::packHalf4x16(scalar[i]);
        }
        const VkDeviceSize scalarOffset = scalarBase + row * k_lutRowBytes;
        vkCmdUpdateBuffer(cmd, m_lutStaging.buffer, scalarOffset, k_lutRowBytes, packed);

        VkBufferImageCopy region {};
        region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        region.imageOffset = { 0, static_cast<int32_t>(row), 0 };
        region.imageExtent = { k_lutWidth, 1, 1 };

        region.bufferOffset = colourOffset;
        colourCopies.push_back(region);
        region.bufferOffset = scalarOffset;
        scalarCopies.push_back(region);
    });

    if (colourCopies.empty()) {
        return;
    }

    GlobalBarrier(cmd, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);

    std::array imgs = {
        m_lutColour.image, m_lutScalar.image
    };

    constexpr VkPipelineStageFlags2 sampleStages = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    for (const VkImage image : imgs) {
        ImageBarrier(cmd, image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            sampleStages, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT
        );
    }

    vkCmdCopyBufferToImage(cmd, m_lutStaging.buffer, m_lutColour.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        static_cast<uint32_t>(colourCopies.size()), colourCopies.data());
    vkCmdCopyBufferToImage(cmd, m_lutStaging.buffer, m_lutScalar.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        static_cast<uint32_t>(scalarCopies.size()), scalarCopies.data());

    for (const VkImage image : imgs) {
        ImageBarrier(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, sampleStages, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT
        );
    }
}

void ParticleWorldVk::RecordReadback(VkCommandBuffer cmd) {
    const uint32_t frame = m_host.FrameIndex();

    GlobalBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT
    );

    const VkBufferCopy copy {
        0, frame * sizeof(uint32_t), sizeof(uint32_t)
    };
    vkCmdCopyBuffer(cmd, m_deadCount.buffer, m_readback.buffer, 1, &copy);

    GlobalBarrier(cmd, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT
    );
    m_readbackValid[frame] = true;
}

void ParticleWorldVk::Dispatch(VkCommandBuffer cmd, const float dt) {
    if (!m_initialized) {
        return;
    }

    const uint32_t frame = m_host.FrameIndex();
    if (m_readbackValid[frame]) {
        m_cachedDeadCount = static_cast<const uint32_t*>(m_readback.mapped)[frame];
    }

    m_totalTime += dt;
    WriteTextureSet(frame);

    GlobalBarrier(cmd, k_shaderStages | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT
    );

    if (m_pendingClear) {
        RecordClear(cmd);
    }

    const uint32_t spawnCount = BuildEmitterData(dt, m_emitterScratch);
    m_lastSpawnCount = spawnCount;
    if (!m_emitterScratch.empty()) {
        vkCmdUpdateBuffer(cmd, m_emitters.buffer, 0, m_emitterScratch.size() * sizeof(GpuEmitterData), m_emitterScratch.data());
    }

    const WorldParams world = BuildWorldParams(dt);
    vkCmdUpdateBuffer(cmd, m_worldUbo.buffer, 0, sizeof(WorldParams), &world);
    vkCmdUpdateBuffer(cmd, m_cameraUbo.buffer, 0, sizeof(CameraParams), &m_camera);
    vkCmdFillBuffer(cmd, m_sortCount.buffer, 0, VK_WHOLE_SIZE, 0);

    RecordLutUpload(cmd);

    GlobalBarrier(cmd, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        k_shaderStages, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_UNIFORM_READ_BIT
    );

    const VkDescriptorSet sets[3] = {
        m_bufferSet, m_uboSet, m_textureSets[frame]
    };
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_layout, 0,
        3, sets, 0, nullptr
    );

    const uint32_t groups = m_maxParticles / k_threadGroup;

    if (spawnCount > 0) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_spawn);
        Push(cmd, &spawnCount, sizeof(spawnCount));
        vkCmdDispatch(cmd, Groups(spawnCount), 1, 1);
        ComputeBarrier(cmd);
    }

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_update);
    vkCmdDispatch(cmd, groups, 1, 1);
    ComputeBarrier(cmd);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_lifetime);
    vkCmdDispatch(cmd, groups, 1, 1);
    ComputeBarrier(cmd);

    if (m_collisionEnabled && m_depthView) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_collision);
        vkCmdDispatch(cmd, groups, 1, 1);
        ComputeBarrier(cmd);
    }

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_keygen);
    vkCmdDispatch(cmd, groups, 1, 1);
    ComputeBarrier(cmd);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_indirectArgs);
    vkCmdDispatch(cmd, 1, 1, 1);
    ComputeBarrier(cmd, VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);

    for (uint32_t pass = 0; pass < 4; ++pass) {
        const SortPush push { pass * 8, pass & 1 };

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_radixCount);
        Push(cmd, &push, sizeof(push));
        vkCmdDispatchIndirect(cmd, m_sortDispatch.buffer, 0);
        ComputeBarrier(cmd);

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_radixPrefix);
        vkCmdDispatch(cmd, 1, 1, 1);
        ComputeBarrier(cmd);

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_radixScatter);
        Push(cmd, &push, sizeof(push));
        vkCmdDispatchIndirect(cmd, m_sortDispatch.buffer, 0);
        ComputeBarrier(cmd);
    }

    GlobalBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
        VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT
    );

    RecordReadback(cmd);
}

void ParticleWorldVk::Render(VkCommandBuffer cmd) const {
    if (!m_initialized) {
        return;
    }

    const uint32_t frame = m_host.FrameIndex();
    const VkDescriptorSet sets[3] = {
        m_bufferSet, m_uboSet, m_textureSets[frame]
    };

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_billboard);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_layout, 0,
        3, sets, 0, nullptr
    );

    const BillboardPush push {
        m_textureArray ? 1u : 0u, m_depthView ? 1u : 0u, m_near, m_far, m_softFade
    };
    Push(cmd, &push, sizeof(push));

    vkCmdDrawIndirect(cmd, m_indirect.buffer, 0, 1, sizeof(DrawArraysIndirectCommand));
}

uint32_t ParticleWorldVk::ReadbackAliveCount() const {
    return m_cachedDeadCount <= m_maxParticles ? m_maxParticles - m_cachedDeadCount : 0;
}
