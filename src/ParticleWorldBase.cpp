#include "ParticleWorldBase.h"
#include "ParticleWorldRegistry.h"
#include <cassert>

ParticleWorldBase::~ParticleWorldBase() {
    if (m_registry) {
        m_registry->Unregister(this);
    }
}

ParticleEmitter* ParticleWorldBase::CreateEmitter() {
    for (size_t i = 0; i < m_freeSlots.size(); ++i) {
        if (m_freeSlots[i].reuseAfter <= m_totalTime) {
            uint32_t idx = m_freeSlots[i].index;
            m_freeSlots[i] = m_freeSlots.back();
            m_freeSlots.pop_back();

            ParticleEmitter* e = m_emitters[idx].get();
            *e = ParticleEmitter{};
            e->m_index = idx;
            return e;
        }
    }

    if (m_emitters.size() >= k_maxEmitters) return nullptr;
    auto e = std::make_unique<ParticleEmitter>();
    e->m_index = static_cast<uint32_t>(m_emitters.size());
    ParticleEmitter* ptr = e.get();
    m_emitters.push_back(std::move(e));
    return ptr;
}

ParticleEmitter* ParticleWorldBase::CreateEmitter(const EmitterDesc& desc) {
    ParticleEmitter* e = CreateEmitter();
    if (e) e->Configure(desc);
    return e;
}

void ParticleWorldBase::DestroyEmitter(ParticleEmitter* e) {
    assert(e);
    e->SetActive(false);
    m_freeSlots.push_back({ e->GetIndex(), m_totalTime + e->m_maxLifetime });
}

void ParticleWorldBase::Clear() {
    m_emitters.clear();
    m_freeSlots.clear();
    m_lastSpawnCount = 0;
    ClearGpu();
}

uint32_t ParticleWorldBase::GetActiveEmitterCount() const {
    uint32_t count = 0;
    for (const auto& e : m_emitters)
        if (e->IsActive()) ++count;
    return count;
}

void ParticleWorldBase::RegisterWith(ParticleWorldRegistry& registry, const std::string& name) {
    m_name = name;
    m_registry = &registry;
    registry.Register(this);
}

void ParticleWorldBase::SetCamera(const glm::mat4& view, const glm::mat4& proj) {
    m_camera.view = view;
    m_camera.proj = proj;
    m_camera.invView = glm::inverse(view);
    m_camera.invProj = glm::inverse(proj);
}

uint32_t ParticleWorldBase::BuildEmitterData(float dt, std::vector<GpuEmitterData>& out) {
    out.clear();
    out.reserve(m_emitters.size());

    uint32_t offset = 0;
    for (auto& e : m_emitters) {
        GpuEmitterData d = e->BuildGpuData(dt);
        d.spawnOffset = offset;
        offset += d.spawnCount;
        out.push_back(d);
    }
    return offset;
}

WorldParams ParticleWorldBase::BuildWorldParams(float dt) const {
    WorldParams p{};
    p.deltaTime = dt;
    p.time = m_totalTime;
    p.maxParticles = m_maxParticles;
    p.emitterCount = static_cast<uint32_t>(m_emitters.size());
    return p;
}

void ParticleWorldBase::BakeDirtyLutRows(const std::function<void(uint32_t, const glm::vec4*, const glm::vec4*)>& upload) {
    glm::vec4 colour[k_lutWidth];
    glm::vec4 scalar[k_lutWidth];

    for (uint32_t e = 0; e < m_emitters.size(); ++e) {
        ParticleEmitter& em = *m_emitters[e];
        if (!em.m_lutDirty) continue;
        em.m_lutDirty = false;

        for (uint32_t i = 0; i < k_lutWidth; ++i) {
            float t = float(i) / float(k_lutWidth - 1);
            colour[i] = glm::max(EvalGradient(em.m_colourOverLife, em.m_colourStopCount, t), 0.f);
            scalar[i] = glm::vec4(EvalCurve(em.m_sizeOverLife, em.m_sizeKeyCount, t), 0.f, 0.f, 0.f);
        }

        upload(e, colour, scalar);
    }
}
