#include "Graphics/Render/Scene/WorldExtraction.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <utility>

#include "Entity.h"
#include "WorldScene.h"
#if FRT_WITH_DEV_TOOLS
#include "Assets/Runtime/StreamableManager.h"
#endif
#include "ECS/CoreComponents.h"
#include "ECS/World.h"
#include "Graphics/Camera.h"
#include "Graphics/GeometryScript.h"
#include "Graphics/Model.h"
#include "Graphics/SceneExtraction.h"
#include "Graphics/Render/Scene/GpuScene.h"


namespace frt::graphics
{
namespace
{

gpu::float3 ToFloat3 (const Vector3f& V)
{
	return { V.x, V.y, V.z };
}

float Length (const Vector3f& V)
{
	return std::sqrt(V.x * V.x + V.y * V.y + V.z * V.z);
}

Vector3f Cross (const Vector3f& A, const Vector3f& B)
{
	return Vector3f(A.y * B.z - A.z * B.y, A.z * B.x - A.x * B.z, A.x * B.y - A.y * B.x);
}

float Dot (const Vector3f& A, const Vector3f& B)
{
	return A.x * B.x + A.y * B.y + A.z * B.z;
}

// Render-space light from the CPU description (positions/directions already render space).
gpu::SLightData ConvertLight (const SLight& Light)
{
	constexpr float kPi = 3.14159265358979323846f;
	gpu::SLightData out = {};
	const Vector3f color = Vector3f(Light.Emission.R, Light.Emission.G, Light.Emission.B) * Light.Intensity;
	out.Position = ToFloat3(Light.Position);
	out.Flags = gpu::LightFlag_CastsShadows;
	switch (static_cast<ELightType>(Light.Type))
	{
		case ELightType::Directional:
		{
			// Authored directional lights get a small disk (0.5 deg) for soft, MIS-able shadows.
			const float angularRadius = 0.5f * kPi / 180.0f;
			out.Type = gpu::LightType_Sun;
			out.Radius = std::cos(angularRadius);
			out.SolidAngle = 2.0f * kPi * (1.0f - out.Radius);
			Vector3f toLight = Light.Direction * -1.0f;
			const float len = Length(toLight);
			toLight = len > 0.0f ? toLight * (1.0f / len) : Vector3f(0.0f, 1.0f, 0.0f);
			out.AxisU = ToFloat3(toLight);
			out.Radiance = ToFloat3(color * (1.0f / out.SolidAngle));
			break;
		}
		case ELightType::AreaQuad:
		{
			out.Type = gpu::LightType_Rect;
			Vector3f u = Light.Edge1;
			Vector3f v = Light.Edge2;
			// Rect lights emit along cross(AxisU, AxisV); orient that toward the authored facing.
			if (Dot(Cross(u, v), Light.Direction) < 0.0f)
			{
				std::swap(u, v);
			}
			out.AxisU = ToFloat3(u);
			out.AxisV = ToFloat3(v);
			out.SolidAngle = 4.0f * Length(Cross(u, v));
			out.Radiance = ToFloat3(color);
			break;
		}
		case ELightType::Point:
		default:
			out.Type = gpu::LightType_Sphere;
			out.Radius = 0.0f;
			out.Radiance = ToFloat3(color); // intensity for point lights
			break;
	}
	return out;
}

gpu::SPortalData ConvertPortal (const SPortal& Portal)
{
	gpu::SPortalData out = {};
	out.Center = ToFloat3(Portal.Center);
	out.Normal = ToFloat3(Portal.Normal);
	out.AxisU = ToFloat3(Portal.Edge1);
	out.AxisV = ToFloat3(Portal.Edge2);
	out.Flags = (Portal.Flags & portal_flags::Ellipse) ? gpu::PortalFlag_Ellipse : 0u;
	const float rectArea = 4.0f * Length(Cross(Portal.Edge1, Portal.Edge2));
	out.Area = out.Flags & gpu::PortalFlag_Ellipse ? rectArea * 0.78539816f : rectArea;
	return out;
}

Vector3f TransformDirectionDx (const DirectX::XMFLOAT4X4& RenderMatrix, const Vector3f& LocalDirection)
{
	using namespace DirectX;
	const XMVECTOR v = XMVector3TransformNormal(XMVectorSet(LocalDirection.x, LocalDirection.y, LocalDirection.z, 0.0f), XMLoadFloat4x4(&RenderMatrix));
	XMFLOAT3 out;
	XMStoreFloat3(&out, v);
	return Vector3f(out.x, out.y, out.z);
}

// Decision 24's rule for a legacy entity (M9a decision 36: only a Ready model is an instance, so a placeholder never becomes
// a draw or a TLAS instance): a portal's quad is shown when its portal is enabled and the option says so - read here, never
// written into its RenderModel->bVisible - and every other entity's model when its bVisible is set.
bool IsInstance (const CEntity& Entity, const SRenderExtractOptions& Options)
{
	const Comp_RenderModel* renderModel = Entity.RenderModel.GetRawIgnoringLifetime();
	if (renderModel == nullptr || !renderModel->Model.IsReady())
	{
		return false;
	}
	const Comp_Portal* portal = Entity.Portal.GetRawIgnoringLifetime();
	return portal != nullptr ? portal->bEnabled && Options.bShowPortalMeshes : renderModel->bVisible;
}

#if FRT_WITH_DEV_TOOLS
// The seams (detail::SetExtractionTestHook, SetExtractionInstanceObserver). Main thread, as extraction is.
TUniqueFunction<void (CWorldScene&)> GExtractionTestHook;
TUniqueFunction<void (const SSceneInstance&)> GExtractionInstanceObserver;
#endif

#if FRT_WITH_DEV_TOOLS && FRT_ASSERTIONS_ENABLED
/**
 * What extraction must leave as it found it (M9b decision 25 (c)): everything M9a's extraction wrote - a portal's quad
 * model and its bVisible - and what a const world still lets a const_cast or a test hook write. The legacy list: its
 * entity count, and per entity its address, its render model's address, the model's handle (index, generation), bVisible,
 * its portal's address and bEnabled. The ECS: how many pools the world has, each pool's component id, size and last dense
 * entity, and the change and structural versions of the four pools extraction reads (absent: 0). IComponentPool has no
 * version, and giving it one is a game-ABI vtable change (M10's v11), so a pool extraction does not read is covered by its
 * size and its last entity: a remove followed by an add that keeps the size moves the last entity (swap-and-pop fills the
 * hole with it, the add appends) unless the two leave the pool's entities exactly as they were, while an add followed by a
 * remove, or a write to a component's value, can keep both. Not covered: STransform's mutable matrix scratch, a cache
 * GetMatrix recomputes from the TRS on every read.
 */
struct SWorldDigest
{
	uint32 Entities = 0u;
	uint32 Pools = 0u;
	uint64 EntityHash = 0u;
	uint64 PoolHash = 0u;

	bool operator== (const SWorldDigest&) const = default;
};

uint64 MixDigest (uint64 Hash, uint64 Value)
{
	// splitmix64's finalizer over the running hash and the value: order-sensitive, and no field cancels another.
	uint64 z = Hash ^ (Value + 0x9E3779B97F4A7C15ull + (Hash << 6u) + (Hash >> 2u));
	z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9ull;
	z = (z ^ (z >> 27u)) * 0x94D049BB133111EBull;
	return z ^ (z >> 31u);
}

uint64 MixAddress (uint64 Hash, const void* Address)
{
	return MixDigest(Hash, static_cast<uint64>(reinterpret_cast<uintptr_t>(Address)));
}

template <class T>
uint64 MixPoolVersions (uint64 Hash, const CWorld& World)
{
	const TComponentPool<T>* pool = World.FindPool<T>();
	Hash = MixDigest(Hash, pool != nullptr ? pool->GetVersion() : 0u);
	return MixDigest(Hash, pool != nullptr ? pool->GetStructuralVersion() : 0u);
}

SWorldDigest ComputeWorldDigest (const CWorldScene& World)
{
	SWorldDigest digest;
	const TArray<memory::TRefShared<CEntity>>& entities = World.GetEntities();
	digest.Entities = entities.Count();
	for (uint32 i = 0u; i < entities.Count(); ++i)
	{
		const CEntity* entity = entities[i].GetRawIgnoringLifetime();
		digest.EntityHash = MixAddress(digest.EntityHash, entity);
		if (entity == nullptr)
		{
			continue;
		}
		const Comp_RenderModel* renderModel = entity->RenderModel.GetRawIgnoringLifetime();
		digest.EntityHash = MixAddress(digest.EntityHash, renderModel);
		if (renderModel != nullptr)
		{
			const assets::HAsset model = renderModel->Model.GetSlot();
			digest.EntityHash = MixDigest(digest.EntityHash, (static_cast<uint64>(model.Generation) << 32u) | model.Index);
			digest.EntityHash = MixDigest(digest.EntityHash, renderModel->bVisible ? 1u : 0u);
		}
		const Comp_Portal* portal = entity->Portal.GetRawIgnoringLifetime();
		digest.EntityHash = MixAddress(digest.EntityHash, portal);
		if (portal != nullptr)
		{
			digest.EntityHash = MixDigest(digest.EntityHash, portal->bEnabled ? 1u : 0u);
		}
	}

	const CWorld& ecs = World.GetEcsWorld();
	ecs.ForEachPool([&digest] (const IComponentPool& Pool)
	{
		++digest.Pools;
		const uint32 count = Pool.Count();
		digest.PoolHash = MixDigest(digest.PoolHash, Pool.GetComponentId());
		digest.PoolHash = MixDigest(digest.PoolHash, count);
		digest.PoolHash = MixDigest(digest.PoolHash, count > 0u ? Pool.EntityAt(count - 1u).Value : 0u);
	});
	digest.PoolHash = MixPoolVersions<Comp_WorldTransform>(digest.PoolHash, ecs);
	digest.PoolHash = MixPoolVersions<Comp_Light>(digest.PoolHash, ecs);
	digest.PoolHash = MixPoolVersions<Comp_Portal>(digest.PoolHash, ecs);
	digest.PoolHash = MixPoolVersions<Comp_RenderModel>(digest.PoolHash, ecs);
	return digest;
}

// Names the digest on stderr, then asserts - as RegisterTransient names its scope - so a child-process test reads both.
void CheckWorldDigest (const SWorldDigest& Before, const SWorldDigest& After)
{
	const bool bWorldDigestUnchanged = Before == After;
	if (!bWorldDigestUnchanged)
	{
		std::fprintf(stderr, "ExtractRenderScene changed the world it reads: world digest before (entities %u, pools %u, %016llx, %016llx), "
			"after (entities %u, pools %u, %016llx, %016llx); extraction must write nothing (M9b decision 25)\n",
			Before.Entities, Before.Pools, static_cast<unsigned long long>(Before.EntityHash), static_cast<unsigned long long>(Before.PoolHash),
			After.Entities, After.Pools, static_cast<unsigned long long>(After.EntityHash), static_cast<unsigned long long>(After.PoolHash));
		std::fflush(stderr);
	}
	frt_assert(bWorldDigestUnchanged);
}
#endif
}


void BuildPortalMeshes (CWorldScene& World)
{
	// Every portal, enabled or not (decision 23): M9a made the quad lazily for an enabled portal, so a portal enabled later
	// still got one; decision 24's rule reads bEnabled when it draws.
	TArray<memory::TRefShared<CEntity>>& entities = World.GetEntities();
	for (uint32 i = 0u; i < entities.Count(); ++i)
	{
		CEntity* entity = entities[i].GetRawIgnoringLifetime();
		if (entity == nullptr || !entity->Portal || !entity->RenderModel || entity->RenderModel->Model)
		{
			continue;
		}
		const Comp_Portal& cp = *entity->Portal;
		entity->RenderModel->Model = SRenderModel::FromMesh(mesh::BuildPortalQuad(cp.Edge1, cp.Edge2, cp.Normal));
	}
}

void ExtractRenderScene (const CWorldScene& World, const SRenderExtractOptions& Options, CGpuScene& Scene)
{
	// Decision 25 (c), dev builds only (nothing of it in Release): a transient registered from here on asserts, naming this
	// scope; the world's digest after the body - and the test hook - must equal the one before it.
#if FRT_WITH_DEV_TOOLS
	const assets::SNoTransientScope noTransients("ExtractRenderScene");
#endif
#if FRT_WITH_DEV_TOOLS && FRT_ASSERTIONS_ENABLED
	const SWorldDigest before = ComputeWorldDigest(World);
#endif
	const auto addInstance = [&Scene] (const SSceneInstance& Instance)
	{
#if FRT_WITH_DEV_TOOLS
		if (GExtractionInstanceObserver)
		{
			GExtractionInstanceObserver(Instance);
		}
#endif
		Scene.AddInstance(Instance);
	};

	Scene.BeginFrame();

	// ---- Legacy CEntity list: instances, lights, portals ----
	const TArray<memory::TRefShared<CEntity>>& entities = World.GetEntities();
	for (uint32 i = 0; i < entities.Count(); ++i)
	{
		const CEntity* entity = entities[i].GetRawIgnoringLifetime();
		if (!entity)
		{
			continue;
		}

		if (entity->Portal && entity->Portal->bEnabled)
		{
			const Comp_Portal& cp = *entity->Portal;
			const DirectX::XMFLOAT4X4& m = entity->Transform.GetMatrix();
			SPortal portal;
			portal.Center = math::ToDirectXCoordinates(entity->Transform.GetTranslation());
			portal.Edge1 = TransformDirectionDx(m, cp.Edge1);
			portal.Edge2 = TransformDirectionDx(m, cp.Edge2);
			Vector3f n = Cross(portal.Edge1, portal.Edge2);
			const float nl = Length(n);
			n = nl > 0.0f ? n * (1.0f / nl) : Vector3f(0.0f, 1.0f, 0.0f);
			if (Dot(n, TransformDirectionDx(m, cp.Normal)) < 0.0f)
			{
				n = n * -1.0f;
			}
			portal.Normal = n;
			portal.Flags = cp.Shape == Comp_Portal::EShape::Ellipse ? portal_flags::Ellipse : 0u;
			Scene.AddPortal(ConvertPortal(portal));
		}

		if (entity->Light && entity->Light->bEnabled)
		{
			const Comp_Light& cl = *entity->Light;
			SLight light;
			light.Position = math::ToDirectXCoordinates(entity->Transform.GetTranslation());
			light.Emission = cl.Color;
			light.Intensity = cl.Intensity;
			light.Direction = math::ToDirectXCoordinates(cl.Direction);
			light.Edge1 = math::ToDirectXCoordinates(cl.Edge1);
			light.Edge2 = math::ToDirectXCoordinates(cl.Edge2);
			light.Type = static_cast<uint32>(cl.Kind == Comp_Light::EKind::Directional ? ELightType::Directional
				: (cl.Kind == Comp_Light::EKind::AreaQuad ? ELightType::AreaQuad : ELightType::Point));
			Scene.AddLight(ConvertLight(light));
		}

		// A portal's visualisation quad (BuildPortalMeshes, at BuildWorld) is a helper: camera rays only.
		if (IsInstance(*entity, Options))
		{
			SSceneInstance instance;
			instance.Model = entity->RenderModel->Model.Get();
			instance.ModelHandle = entity->RenderModel->Model.GetHandle().Handle;
			instance.ObjectToWorld = entity->Transform.GetRaytracingTransform();
			instance.Key = (1ull << 62u) | entity->Id;
			instance.bHelper = static_cast<bool>(entity->Portal);
			addInstance(instance);
		}
	}

	// ---- ECS ----
	{
		TArray<SMeshInstance> ecsInstances;
		ExtractMeshInstances(World.GetEcsWorld(), Vector3r::ZeroVector, ecsInstances);
		for (uint32 i = 0; i < ecsInstances.Count(); ++i)
		{
			const SMeshInstance& src = ecsInstances[i];
			SSceneInstance instance;
			instance.Model = src.Model;
			instance.ModelHandle = src.ModelHandle;
			for (uint32 row = 0u; row < 3u; ++row)
			{
				for (uint32 col = 0u; col < 4u; ++col)
				{
					instance.ObjectToWorld.m[row][col] = src.Transform.M[row][col];
				}
			}
			instance.Key = (1ull << 63u) | static_cast<uint64>(src.Entity.Value);
			addInstance(instance);
		}

		TArray<SLight> ecsLights;
		ExtractLights(World.GetEcsWorld(), ecsLights);
		for (uint32 i = 0; i < ecsLights.Count(); ++i)
		{
			Scene.AddLight(ConvertLight(ecsLights[i]));
		}
		TArray<SPortal> ecsPortals;
		ExtractPortals(World.GetEcsWorld(), ecsPortals);
		for (uint32 i = 0; i < ecsPortals.Count(); ++i)
		{
			Scene.AddPortal(ConvertPortal(ecsPortals[i]));
		}
	}

	// ---- Sky ----
	{
		SSceneSky sky;
		sky.Constants = World.Environment.Sky;
		sky.SunAngularRadius = World.Environment.SunAngularRadius;
		Scene.SetSky(sky);
	}

#if FRT_WITH_DEV_TOOLS
	if (GExtractionTestHook)
	{
		// The test's write where extraction runs (decision 25 (d)). The world is the caller's own, never a const object: a
		// test passes one it made.
		GExtractionTestHook(const_cast<CWorldScene&>(World));
	}
#endif
#if FRT_WITH_DEV_TOOLS && FRT_ASSERTIONS_ENABLED
	CheckWorldDigest(before, ComputeWorldDigest(World));
#endif
}

SCameraView MakeCameraView (const CCamera& Camera)
{
	SCameraView view;
	const Vector3f position = math::ToDirectXCoordinates(Camera.Transform.GetTranslation());
	const Vector3f forward = math::ToDirectXCoordinates(Camera.GetLookDirection());
	view.Position = { position.x, position.y, position.z };
	view.Forward = { forward.x, forward.y, forward.z };
	view.Up = { 0.0f, 1.0f, 0.0f };
	view.FieldOfViewY = Camera.FieldOfViewY;
	view.NearZ = Camera.NearZ;
	return view;
}

#if FRT_WITH_DEV_TOOLS
void detail::SetExtractionTestHook (TUniqueFunction<void (CWorldScene&)> Hook)
{
	GExtractionTestHook = std::move(Hook);
}

void detail::SetExtractionInstanceObserver (TUniqueFunction<void (const SSceneInstance&)> Observer)
{
	GExtractionInstanceObserver = std::move(Observer);
}
#endif
}
