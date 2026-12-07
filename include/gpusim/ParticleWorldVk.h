#pragma once
#include "ParticleWorldBase.h"
#include <vulkan/vulkan.h>
#include <array>
#include <functional>
#include <string>
#include <vector>

struct VkParticleBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    void* mapped = nullptr;
    void* handle = nullptr;
};

struct VkParticleImage {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    void* handle = nullptr;
};

class VkParticleHost {
public:
    virtual ~VkParticleHost() = default;

    [[nodiscard]] virtual VkDevice Device() const = 0;

    virtual VkParticleBuffer CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool hostVisible) = 0;
    virtual void DestroyBuffer(VkParticleBuffer& buffer) = 0;

    virtual VkParticleImage CreateImage(VkExtent2D size, uint32_t layers, VkFormat format, VkImageUsageFlags usage, VkImageViewType viewType) = 0;
    virtual void DestroyImage(VkParticleImage& image) = 0;

    virtual void ImmediateSubmit(const std::function<void(VkCommandBuffer)>& record) = 0;
    virtual VkShaderModule CompileShader(const std::string& path, VkShaderStageFlagBits stage) = 0;

    [[nodiscard]] virtual uint32_t FrameIndex() const = 0;
    [[nodiscard]] virtual uint32_t FrameOverlap() const = 0;
};

struct VkParticleTargets {
    VkFormat colour = VK_FORMAT_UNDEFINED;
    VkFormat depth = VK_FORMAT_UNDEFINED;
    VkFormat stencil = VK_FORMAT_UNDEFINED;
};

class ParticleWorldVk : public ParticleWorldBase {
public:
    ParticleWorldVk(VkParticleHost& host, const VkParticleTargets& targets);
    ~ParticleWorldVk() override;

    void Initialize(uint32_t maxParticles, const std::string& shaderDir);

    void SetDepthView(const VkImageView view, const VkImageLayout layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) { m_depthView = view; m_depthLayout = layout; }
    void SetTextureArray(const VkImageView view) { m_textureArray = view; }

    void Dispatch(VkCommandBuffer cmd, float dt);
    void Render(VkCommandBuffer cmd) const;

    uint32_t ReadbackAliveCount() const override;

protected:
    void ClearGpu() override { m_pendingClear = true; }

private:
    void CreateBuffers();
    void UploadInitialData() const;
    void CreateImages();
    void CreateDescriptors();
    void CreatePipelines(const std::string& shaderDir);
    VkPipeline CreateComputePipeline(const std::string& path) const;
    VkPipeline CreateBillboardPipeline(const std::string& vertPath, const std::string& fragPath) const;

    void WriteTextureSet(uint32_t frame) const;
    void RecordClear(VkCommandBuffer cmd);
    void RecordLutUpload(VkCommandBuffer cmd);
    void RecordReadback(VkCommandBuffer cmd);
    void Push(VkCommandBuffer cmd, const void* data, uint32_t size) const;
    static void ComputeBarrier(VkCommandBuffer cmd, VkPipelineStageFlags2 extraDst = 0, VkAccessFlags2 extraAccess = 0);

    VkParticleHost& m_host;
    VkDevice m_device = VK_NULL_HANDLE;
    VkParticleTargets m_targets;
    bool m_initialized = false;
    bool m_pendingClear = false;

    VkParticleBuffer m_particles;
    VkParticleBuffer m_deadList;
    VkParticleBuffer m_deadCount;
    VkParticleBuffer m_indirect;
    VkParticleBuffer m_sortKeys;
    VkParticleBuffer m_emitters;
    VkParticleBuffer m_sortKeysAlt;
    VkParticleBuffer m_histogram;
    VkParticleBuffer m_sortCount;
    VkParticleBuffer m_sortDispatch;
    VkParticleBuffer m_worldUbo;
    VkParticleBuffer m_cameraUbo;
    VkParticleBuffer m_identity;
    VkParticleBuffer m_lutStaging;
    VkParticleBuffer m_readback;

    VkParticleImage m_lutColour;
    VkParticleImage m_lutScalar;
    VkParticleImage m_placeholderDepth;
    VkParticleImage m_placeholderArray;
    VkSampler m_sampler = VK_NULL_HANDLE;
    VkSampler m_depthSampler = VK_NULL_HANDLE;

    VkImageView m_depthView = VK_NULL_HANDLE;
    VkImageLayout m_depthLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkImageView m_textureArray = VK_NULL_HANDLE;

    VkDescriptorPool m_pool = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_bufferLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_uboLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_textureLayout = VK_NULL_HANDLE;
    VkDescriptorSet m_bufferSet = VK_NULL_HANDLE;
    VkDescriptorSet m_uboSet = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> m_textureSets;
    VkPipelineLayout m_layout = VK_NULL_HANDLE;

    VkPipeline m_spawn = VK_NULL_HANDLE;
    VkPipeline m_update = VK_NULL_HANDLE;
    VkPipeline m_lifetime = VK_NULL_HANDLE;
    VkPipeline m_collision = VK_NULL_HANDLE;
    VkPipeline m_keygen = VK_NULL_HANDLE;
    VkPipeline m_indirectArgs = VK_NULL_HANDLE;
    VkPipeline m_radixCount = VK_NULL_HANDLE;
    VkPipeline m_radixPrefix = VK_NULL_HANDLE;
    VkPipeline m_radixScatter = VK_NULL_HANDLE;
    VkPipeline m_billboard = VK_NULL_HANDLE;

    std::vector<GpuEmitterData> m_emitterScratch;
    std::vector<bool> m_readbackValid;
    uint32_t m_cachedDeadCount = 0xFFFFFFFFu;

    static constexpr uint32_t k_threadGroup = 256;
    static constexpr uint32_t k_radixBuckets = 256;
    static constexpr uint32_t k_pushSize = 32;
    static constexpr VkDeviceSize k_lutRowBytes = k_lutWidth * 8;
};
