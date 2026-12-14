#include "jolt_simulation.hpp"
#include <Jolt/Jolt.h>
#include <Jolt/RegisterTypes.h>
#include <Jolt/Core/Factory.h>
#include <Jolt/Core/JobSystemSingleThreaded.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Collision/BroadPhase/BroadPhaseLayerInterfaceTable.h>
#include <Jolt/Physics/Collision/BroadPhase/ObjectVsBroadPhaseLayerFilterTable.h>
#include <Jolt/Physics/Collision/ObjectLayerPairFilterTable.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/SoftBody/SoftBodyCreationSettings.h>
#include <Jolt/Physics/SoftBody/SoftBodyMotionProperties.h>
#include <Jolt/Physics/SoftBody/SoftBodySharedSettings.h>
#include <Jolt/Compute/CPU/ComputeSystemCPU.h>
#include <Jolt/Compute/CPU/ComputeBufferCPU.h>
#include <Jolt/Compute/ComputeQueue.h>
#include <Jolt/Physics/Hair/Hair.h>
#include <Jolt/Physics/Hair/HairSettings.h>
#include <Jolt/Physics/Hair/HairShaders.h>
#include <Jolt/Shaders/HairWrapper.h>
#include "jolt_card_queue.hpp"
#include <algorithm>
#include <cmath>
#include <optional>
#include <stdexcept>

namespace nane {
namespace {

struct Registration {
    std::unique_ptr<JPH::Factory> factory;
    Registration() {
        JPH::RegisterDefaultAllocator();
        factory = std::make_unique<JPH::Factory>();
        JPH::Factory::sInstance = factory.get();
        JPH::RegisterTypes();
    }
    ~Registration() {
        JPH::UnregisterTypes();
        JPH::Factory::sInstance = nullptr;
    }
};

void ensure_registered() {
    static const Registration registration;
}

JPH::Vec3 vec(glm::vec3 p) { return {p.x, p.y, p.z}; }
glm::vec3 from(JPH::Vec3 p) { return {p.GetX(), p.GetY(), p.GetZ()}; }
bool finite(glm::vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

struct World {
    JPH::BroadPhaseLayerInterfaceTable broad{1, 1};
    JPH::ObjectLayerPairFilterTable pairs{1};
    std::optional<JPH::ObjectVsBroadPhaseLayerFilterTable> filter;
    JPH::PhysicsSystem system;
    explicit World(unsigned capacity) {
        pairs.EnableCollision(0, 0);
        filter.emplace(broad, 1, pairs, 1);
        system.Init(capacity, 0, capacity * 4, capacity * 4, broad, *filter, pairs);
    }
};

template<class T> JPH::Ref<T> make_reference() {
    auto object = std::make_unique<T>();
    return JPH::Ref<T>(object.release());
}
}

struct JoltSimulation::Impl {
    World world{1024};
    JPH::TempAllocatorImpl scratch{8U * 1024U * 1024U};
    JPH::JobSystemSingleThreaded jobs{JPH::cMaxPhysicsJobs};
    double accumulator = 0;
};

JoltSimulation::JoltSimulation() { ensure_registered(); impl_ = std::make_unique<Impl>(); }
JoltSimulation::~JoltSimulation() = default;

JoltSimulation::Body JoltSimulation::add_static_box(glm::vec3 p, glm::vec3 half) {
    if (!finite(p) || !finite(half) || glm::any(glm::lessThanEqual(half, glm::vec3(0)))) return invalid;
    JPH::BoxShapeSettings shape(vec(half), 0);
    shape.SetEmbedded();
    JPH::BodyCreationSettings body(&shape, vec(p), JPH::Quat::sIdentity(), JPH::EMotionType::Static, 0);
    return impl_->world.system.GetBodyInterface().CreateAndAddBody(body, JPH::EActivation::DontActivate).GetIndexAndSequenceNumber();
}

JoltSimulation::Body JoltSimulation::add_ball(glm::vec3 p, float r, glm::vec3 velocity) {
    if (!finite(p) || !(r > 0) || !std::isfinite(r) || !finite(velocity)) return invalid;
    JPH::SphereShapeSettings shape(r);
    shape.SetEmbedded();
    JPH::BodyCreationSettings body(&shape, vec(p), JPH::Quat::sIdentity(), JPH::EMotionType::Dynamic, 0);
    body.mLinearVelocity = vec(velocity);
    body.mRestitution = 0.68f;
    body.mMotionQuality = JPH::EMotionQuality::LinearCast;
    return impl_->world.system.GetBodyInterface().CreateAndAddBody(body, JPH::EActivation::Activate).GetIndexAndSequenceNumber();
}

JoltSimulation::Body JoltSimulation::add_curtain(glm::vec3 p, unsigned nx, unsigned ny, float spacing) {
    if (!finite(p) || nx < 2 || ny < 2 || nx > 64 || ny > 64 || !(spacing > 0) || !std::isfinite(spacing)) return invalid;
    auto mesh = make_reference<JPH::SoftBodySharedSettings>();
    for (unsigned y = 0; y < ny; ++y) for (unsigned x = 0; x < nx; ++x) {
        mesh->mVertices.emplace_back(JPH::Float3(x * spacing, -float(y) * spacing, 0),
            JPH::Float3(0, 0, 0), y == 0 ? 0.0f : 1.0f);
        if (x && y) {
            const unsigned i = y * nx + x;
            mesh->AddFace({i - nx - 1, i - 1, i});
            mesh->AddFace({i - nx - 1, i, i - nx});
        }
    }
    JPH::SoftBodySharedSettings::VertexAttributes material(0.000002f, 0.000002f, 0.0008f);
    mesh->CreateConstraints(&material, 1);
    mesh->Optimize();
    JPH::SoftBodyCreationSettings body(mesh, vec(p), JPH::Quat::sIdentity(), JPH::ObjectLayer{0});
    body.mUpdatePosition = false;
    body.mFacesDoubleSided = true;
    body.mVertexRadius = std::min(0.025f, spacing * 0.1f);
    return impl_->world.system.GetBodyInterface().CreateAndAddSoftBody(body, JPH::EActivation::Activate).GetIndexAndSequenceNumber();
}

bool JoltSimulation::launch(Body id, glm::vec3 p, glm::vec3 velocity) {
    glm::vec3 previous{};
    if (!finite(p) || !finite(velocity) || !position(id, previous)) return false;
    auto& system = impl_->world.system;
    const JPH::BodyID body(id);
    if (!system.GetBodyLockInterfaceNoLock().TryGetBody(body)->IsDynamic() ||
        system.GetBodyLockInterfaceNoLock().TryGetBody(body)->IsSoftBody()) return false;
    auto& api = system.GetBodyInterface();
    api.SetPositionRotationAndVelocity(body, vec(p), JPH::Quat::sIdentity(), vec(velocity), JPH::Vec3::sZero());
    api.ActivateBody(body);
    return true;
}

bool JoltSimulation::advance(float seconds) {
    if (!(seconds >= 0) || !std::isfinite(seconds)) return false;
    constexpr double step = 1.0 / 120.0;
    impl_->accumulator = std::min(impl_->accumulator + seconds, 8 * step);
    while (impl_->accumulator >= step) {
        impl_->accumulator -= step;
        if (impl_->world.system.Update(static_cast<float>(step), 1, &impl_->scratch, &impl_->jobs) != JPH::EPhysicsUpdateError::None) return false;
    }
    return true;
}

bool JoltSimulation::position(Body id, glm::vec3& result) const noexcept {
    if ((id & JPH::BodyID::cBroadPhaseBit) != 0) return false;
    auto* body = impl_->world.system.GetBodyLockInterfaceNoLock().TryGetBody(JPH::BodyID(id));
    if (!body) return false;
    result = from(body->GetPosition());
    return true;
}

bool JoltSimulation::cloth_vertices(Body id, std::span<NaneVector3> out) const noexcept {
    if ((id & JPH::BodyID::cBroadPhaseBit) != 0) return false;
    auto* body = impl_->world.system.GetBodyLockInterfaceNoLock().TryGetBody(JPH::BodyID(id));
    if (!body || !body->IsSoftBody()) return false;
    const auto& verts = static_cast<const JPH::SoftBodyMotionProperties*>(body->GetMotionProperties())->GetVertices();
    if (verts.size() != out.size()) return false;
    const auto transform = body->GetCenterOfMassTransform();
    for (std::size_t i = 0; i < out.size(); ++i) {
        const auto p = from(transform * verts[i].mPosition);
        out[i] = {p.x, p.y, p.z};
    }
    return true;
}

struct JoltCardHair::Impl {
    // Card skinning already consumes a CPU bone palette. For three guides the
    // CPU compute backend gives us those offsets without a GPU readback.
    World world{4};
    JPH::ComputeSystemCPU compute;
    JPH::HairShaders shaders;
    CardHairQueue queue;
    JPH::HairSettings settings;
    std::unique_ptr<JPH::Hair> hair;
    std::array<HairGuide, 3> guides;
    std::array<glm::vec3, 3> offsets{};
    glm::vec3 previous_head{};
    bool first = true;
    double accumulator = 0;

    explicit Impl(const std::array<HairGuide, 3>& source) : guides(source) {
        settings.SetEmbedded();
        JPH::HairRegisterShaders(&compute);
        shaders.Init(&compute);
        queue.prepare(shaders);
        settings.mGridSize = JPH::UVec4(4, 4, 4, 0);
        settings.mNumIterationsPerSecond = 120;
        JPH::HairSettings::Material material;
        material.mEnableCollision = false;
        material.mGridVelocityFactor = {0, 0};
        material.mSimulationStrandsFraction = 1.0f;
        material.mGlobalPose = {0.18f, 0.055f};
        settings.mMaterials.push_back(material);
        settings.mScalpInverseBindPose.push_back(JPH::Mat44::sIdentity());
        settings.mScalpNumSkinWeightsPerVertex = 1;
        JPH::Array<JPH::HairSettings::SVertex> vertices;
        JPH::Array<JPH::HairSettings::SStrand> strands;
        for (unsigned i = 0; i < guides.size(); ++i) {
            const auto& guide = guides[i];
            if (!finite(guide.root) || !finite(guide.tip) || glm::length(guide.tip - guide.root) < 0.001f)
                throw std::invalid_argument("Invalid Jolt hair guide");
            // A small rigid scalp patch at the root supplies its attachment frame.
            for (auto offset : {glm::vec3(-0.01f, 0, -0.01f), glm::vec3(0, 0, 0.012f), glm::vec3(0.01f, 0, -0.01f)}) {
                JPH::Float3 pos;
                vec(guide.root + offset).StoreFloat3(&pos);
                settings.mScalpVertices.push_back(pos);
                JPH::HairSettings::SkinWeight weight{};
                weight.mJointIdx = 0;
                weight.mWeight = 1;
                settings.mScalpSkinWeights.push_back(weight);
            }
            settings.mScalpTriangles.emplace_back(3*i, 3*i+1, 3*i+2);
            for (unsigned k = 0; k < 4; ++k) {
                JPH::Float3 pos;
                vec(glm::mix(guide.root, guide.tip, k / 3.0f)).StoreFloat3(&pos);
                vertices.emplace_back(pos, k == 0 ? 0.0f : 1.0f);
            }
            strands.emplace_back(4*i, 4*i+4, 0);
        }
        settings.InitRenderAndSimulationStrands(vertices, strands);
        float distance = 0;
        settings.Init(distance);
        settings.InitCompute(&compute);
        hair = std::make_unique<JPH::Hair>(&settings, JPH::RVec3::sZero(), JPH::Quat::sIdentity(), JPH::ObjectLayer{0});
        hair->Init(&compute);
        const auto identity = JPH::Mat44::sIdentity();
        hair->Update(settings.mMaxDeltaTime, identity, &identity, world.system, shaders, &compute, &queue);
        hair->OnTeleported();
    }
};

JoltCardHair::JoltCardHair(const std::array<HairGuide, 3>& guides) {
    ensure_registered();
    impl_ = std::make_unique<Impl>(guides);
}
JoltCardHair::~JoltCardHair() = default;

void JoltCardHair::reset() noexcept {
    impl_->first = true;
    impl_->accumulator = 0;
    impl_->offsets = {};
}

std::array<glm::vec3, 3> JoltCardHair::update(glm::vec3 head, glm::quat q, float seconds) {
    auto& s = *impl_;
    if (!finite(head) || !finite({q.x,q.y,q.z}) || !std::isfinite(q.w) || glm::dot(q,q) < 0.001f ||
        !std::isfinite(seconds) || seconds < 0) { reset(); return {}; }
    constexpr float step = 1.0f / 60;
    s.accumulator += seconds;
    if (s.first || seconds > 0.1f || glm::distance(head, s.previous_head) > 0.6f) {
        s.hair->OnTeleported();
        s.accumulator = step;
        s.first = false;
    }
    if (s.accumulator < step) return s.offsets;
    const unsigned ticks = std::min(4U, static_cast<unsigned>(std::min(s.accumulator, 0.1) / step));
    s.accumulator = std::fmod(s.accumulator, step);
    s.previous_head = head;
    q = glm::normalize(q);
    s.hair->SetPosition(vec(head));
    s.hair->SetRotation({q.x, q.y, q.z, q.w});
    const auto joint = s.hair->GetWorldTransform();
    s.hair->Update(ticks * step, joint.Inversed(), &joint, s.world.system, s.shaders, &s.compute, &s.queue);
    const auto* buffer = static_cast<const JPH::ComputeBufferCPU*>(s.hair->GetRenderPositionsCB());
    const auto* verts = static_cast<const JPH::Float3*>(buffer->GetData());
    for (unsigned i = 0; i < s.offsets.size(); ++i) {
        glm::vec3 delta = from(JPH::Vec3(verts[s.settings.mRenderStrands[i].mEndVtx - 1])) - s.guides[i].tip;
        const float length = glm::length(delta);
        s.offsets[i] = finite(delta) ? delta * (0.035f / std::max(0.035f, length)) : glm::vec3(0);
    }
    return s.offsets;
}
} // namespace nane
