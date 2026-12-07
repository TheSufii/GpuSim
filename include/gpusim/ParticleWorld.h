#pragma once
#include "GpuSimulation.h"
#include "ParticleWorldBase.h"
#include <glm/glm.hpp>
#include <vector>
#include <memory>
#include <string>

class ParticleWorld : public ParticleWorldBase, public GpuSimulation
{
public:
    ParticleWorld() = default;
    ~ParticleWorld() override;

    // maxParticles must be a multiple of 256 (thread group size).
    // shaderDir is cached and used for internal (keygen/sort/collision) shaders.
    void Initialize(uint32_t maxParticles, const char* shaderDir);
    void SetShaderDefines(std::vector<std::string> defines) { m_shaderDefines = std::move(defines); }

    // Loads core shaders, adds spawn/update/lifetime/indirect
    // stages and the default billboard render stage. User provides billboard shader.
    void SetupDefault(GLuint billboardShader);

    void SetDepthTexture(GLuint tex) { m_depthTexture = tex; }

    const GLuint* DepthTextureRef() const { return &m_depthTexture; }

    void SetCamera(const glm::mat4& view, const glm::mat4& proj) override;

    GLuint CreateTextureArray(const std::vector<const uint8_t*>& layerPixels, uint32_t resolution);

    void SetParticleTextureArray(GLuint arr) { m_textureArray = arr; m_ownsTextureArray = false; }

    void Dispatch(float deltaTime) override;
    void Render() override;

    uint32_t ReadbackAliveCount() const override;
    const GpuProfiler* GetProfiler() const override { return &m_profiler; }

protected:
    void ClearGpu() override;

private:
    void InitializeDeadList();
    void InitializeSortBuffers();
    void InitializeEmitterBuffer();
    void InitializeUBOs();
    void LoadInternalShaders();         

    void Finalize();                     // appends internal stages once, before first dispatch

    uint32_t UploadEmitterData(float dt); // returns total spawn count this frame
    void     UploadWorldParams(float dt);
    void     BindUBOs();

    // buffers
    GLuint m_deadListBuffer = 0;
    GLuint m_deadCountBuffer = 0;
    GLuint m_sortBuffer = 0;
    GLuint m_sortBufferAlt = 0;
    GLuint m_histogramBuffer = 0;
    GLuint m_sortCountBuffer = 0;     // alive entries compacted by keygen (zeroed each frame)
    GLuint m_sortDispatchBuffer = 0;  // dispatch-indirect args for the radix passes
    GLuint m_emitterBuffer = 0;
    GLuint m_worldUBO = 0;
    GLuint m_cameraUBO = 0;

    // async alive-count readback
    mutable GLuint          m_aliveReadback = 0;
    mutable const uint32_t* m_aliveMapped = nullptr;
    mutable GLsync          m_aliveFence = 0;
    mutable uint32_t        m_cachedDeadCount = 0xFFFFFFFFu;   // > max until first result -> alive 0

    // internal shaders
    GLuint m_keygenShader = 0;
    GLuint m_radixCountShader = 0;
    GLuint m_radixPrefixShader = 0;
    GLuint m_radixScatterShader = 0;
    GLuint m_indirectShader = 0;
    GLuint m_collisionShader = 0;

    GLuint m_depthTexture = 0;

    // textures
    GLuint m_textureArray = 0;
    bool   m_ownsTextureArray = false;

    // lifetime-curve LUT atlases (one row per emitter), baked each frame
    void   InitializeLifetimeLUTs();
    void   BakeLifetimeLUTs();
    GLuint m_lutColour = 0;   // RGBA8  k_lutWidth x k_maxEmitters : colour+alpha over life
    GLuint m_lutScalar = 0;   // R32F   k_lutWidth x k_maxEmitters : size over life

    bool   m_finalized = false;
    std::string m_shaderDir;
    std::vector<std::string> m_shaderDefines;

    static constexpr uint32_t k_radixBuckets = 256;
    static constexpr uint32_t k_threadGroup = 256;
};