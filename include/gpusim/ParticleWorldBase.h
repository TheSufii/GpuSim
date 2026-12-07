#pragma once
#include "ParticleEmitter.h"
#include "ParticleTypes.h"
#include <glm/glm.hpp>
#include <functional>
#include <memory>
#include <string>
#include <vector>

class ParticleWorldRegistry;
class GpuProfiler;

class ParticleWorldBase {
public:
    ParticleWorldBase() = default;
    virtual ~ParticleWorldBase();

    ParticleWorldBase(const ParticleWorldBase&) = delete;
    ParticleWorldBase& operator=(const ParticleWorldBase&) = delete;

    ParticleEmitter* CreateEmitter();
    ParticleEmitter* CreateEmitter(const EmitterDesc& desc);
    void DestroyEmitter(ParticleEmitter* e);

    void Clear();

    [[nodiscard]] ParticleEmitter* GetEmitter(const uint32_t index) { return index < m_emitters.size() ? m_emitters[index].get() : nullptr; }
    [[nodiscard]] const ParticleEmitter* GetEmitter(const uint32_t index) const { return index < m_emitters.size() ? m_emitters[index].get() : nullptr; }

    [[nodiscard]] uint32_t GetEmitterCount() const { return static_cast<uint32_t>(m_emitters.size()); }
    [[nodiscard]] uint32_t GetActiveEmitterCount() const;
    [[nodiscard]] uint32_t GetLastSpawnCount() const { return m_lastSpawnCount; }
    [[nodiscard]] uint32_t GetMaxParticles() const { return m_maxParticles; }

    void RegisterWith(ParticleWorldRegistry& registry, const std::string& name);
    [[nodiscard]] const std::string& GetName() const { return m_name; }

    void SetCollisionEnabled(const bool b) { m_collisionEnabled = b; }
    void SetNearFar(const float n, const float f) { m_near = n; m_far = f; }
    void SetSoftFadeDistance(const float d) { m_softFade = d; }
    virtual void SetCamera(const glm::mat4& view, const glm::mat4& proj);

    virtual uint32_t ReadbackAliveCount() const = 0;
    virtual const GpuProfiler* GetProfiler() const { return nullptr; }

protected:
    virtual void ClearGpu() = 0;

    uint32_t BuildEmitterData(float dt, std::vector<GpuEmitterData>& out);
    WorldParams BuildWorldParams(float dt) const;
    void BakeDirtyLutRows(const std::function<void(uint32_t row, const glm::vec4* colour, const glm::vec4* scalar)>& upload);

    static constexpr uint32_t k_maxEmitters = 256;
    static constexpr uint32_t k_lutWidth = 64;

    uint32_t m_maxParticles = 0;
    float m_totalTime = 0.f;
    uint32_t m_lastSpawnCount = 0;

    bool m_collisionEnabled = false;
    float m_near = 0.1f;
    float m_far = 1000.f;
    float m_softFade = 0.5f;
    CameraParams m_camera{};

    std::vector<std::unique_ptr<ParticleEmitter>> m_emitters;

private:
    ParticleWorldRegistry* m_registry = nullptr;
    std::string m_name = "Particle World";

    struct FreeSlot {
        uint32_t index;
        float reuseAfter;
    };

    std::vector<FreeSlot> m_freeSlots;
};
