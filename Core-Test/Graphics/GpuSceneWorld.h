#pragma once

// The GPU scene as the renderer attaches it, without a device (M9a decisions 24-26, 30, 31, 33; piece R9b), for the tests of
// the scene's model entries (GpuSceneKeyTest, SceneExtractionTest): a streamable test world holding Core's frt.Mesh, frt.Model
// and frt.Material loaders (Graphics/ModelTestWorld.h), the scene's GpuGeometry pool over Core-Test's FakeGeometryDevice, and
// the helpers they share: a transient material of a given roughness, a fan mesh through MakeMesh, a scene instance of a
// model. Not in Headless, whose Core has no GPU scene.

#if !defined(FRT_HEADLESS)
#include <chrono>
#include <initializer_list>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#include "Graphics/FakeGeometryDevice.h"
#include "Graphics/GpuSceneTestAccess.h"
#include "Graphics/ModelTestWorld.h"

#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/MaterialType.h"
#include "Assets/Types/MeshType.h"
#include "Engine/AssetStage.h"
#include "Functional/FunctionRef.h"
#include "Graphics/Mesh.h"
#include "Graphics/Model.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/Scene/GpuScene.h"


namespace frt::test
{
/**
 * The GPU scene as the renderer attaches it, without a device: the scene's GpuGeometry pool over the fake device, registered
 * with the world's manager, attached to its dispatcher with Gpu (its budget: ComputeGpuPoolBudgets(Gpu).Geometry; a small
 * one is how a test makes budget pressure without the dev seam, M9b decision 14) and installed, the fake backend given a
 * device. Frame() is one engine frame: the full Pump (step 8: the pool's TickCpu, its LRU under pressure, then the manager's
 * walk), then the scene's model work (CGpuSceneTestAccess::UpdateModels) with the manager's GPU tick inside. Torn down as
 * CGpuScene::Shutdown and the renderer's detach do it: the entries first, then the pool.
 */
class CGpuSceneWorld
{
public:
	static constexpr double WaitSeconds = 10.0;

	explicit CGpuSceneWorld (const assets::SGpuResidencyDesc& Gpu = assets::SGpuResidencyDesc {})
	{
		CGpuSceneTestAccess::InitGeometry(Scene, Device);
		Engine().RegisterPool(Scene.GetGeometry());
		Engine().AttachGpuDevice(&DeviceToken);
		Scene.GetGeometry().Attach(Engine().GetIoDispatcher(), Gpu);
		Installed.emplace(Scene.GetGeometry());
		Render.ExternalWaits = &Waits;
	}

	~CGpuSceneWorld ()
	{
		CGpuSceneTestAccess::DropModelEntries(Scene);
		(void)Scene.GetGeometry().DrainForDetach(WaitSeconds);
		Engine().UnregisterPool(Scene.GetGeometry());
		Installed.reset();
		Scene.GetGeometry().ReleaseAll();
		Engine().AttachGpuDevice(nullptr);
	}

	CGpuSceneWorld (const CGpuSceneWorld&) = delete;
	CGpuSceneWorld& operator= (const CGpuSceneWorld&) = delete;

	[[nodiscard]] test::CStreamableTestWorld& World () { return Models.World; }
	[[nodiscard]] assets::CStreamableManager::CEngineAccess Engine () { return Models.World.Engine(); }
	[[nodiscard]] assets::SGeometryPoolStats Stats () const { return Scene.GetGeometry().GetStats(); }

	CGpuSceneTestAccess::SModelUpdate Frame (std::initializer_list<graphics::SSceneInstance> Instances = {})
	{
		World().Pump();
		const CGpuSceneTestAccess::SModelUpdate result = CGpuSceneTestAccess::UpdateModels(Scene, Render,
			std::span<const graphics::SSceneInstance>(Instances.begin(), Instances.size()), [this] { Engine().TickGpu(Render); });
		Waits.clear();
		return result;
	}

	CGpuSceneTestAccess::SModelUpdate Frame (std::span<const graphics::SSceneInstance> Instances)
	{
		World().Pump();
		const CGpuSceneTestAccess::SModelUpdate result = CGpuSceneTestAccess::UpdateModels(Scene, Render, Instances,
			[this] { Engine().TickGpu(Render); });
		Waits.clear();
		return result;
	}

	// Frames drawing Instances until Count TLAS instances are left; false after WaitSeconds.
	bool FramesUntilDrawn (std::span<const graphics::SSceneInstance> Instances, uint32 Count)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(WaitSeconds);
		while (Frame(Instances).TlasInstances < Count)
		{
			if (std::chrono::steady_clock::now() > deadline)
			{
				return false;
			}
			std::this_thread::yield();
		}
		return true;
	}

	// Frames drawing Instances until Done holds; false after WaitSeconds.
	bool FramesUntil (std::span<const graphics::SSceneInstance> Instances, TFunctionRef<bool ()> Done)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(WaitSeconds);
		while (!Done())
		{
			if (std::chrono::steady_clock::now() > deadline)
			{
				return false;
			}
			(void)Frame(Instances);
			std::this_thread::yield();
		}
		return true;
	}

	test::CModelTestWorld Models;   // first: the world outlives the scene and the pool
	test::CFakeGeometryDevice Device;
	graphics::CGpuScene Scene;
	std::optional<assets::CScopedGeometryPool> Installed;
	graphics::CRenderContext Render;
	std::vector<platform::SNativeFence> Waits;
	int DeviceToken = 0;
};

// A transient material whose roughness is Roughness (the façade's way: frt.Material's transient chunk), Ready on return.
inline assets::TAssetPtr<graphics::SMaterial> MakeMaterial (CGpuSceneWorld& World, float Roughness, uint64 Identity)
{
	graphics::SMaterial material;
	material.Roughness = Roughness;
	const assets::SAssetHeapBlock chunk = assets::MakeTransientMaterialChunk(material);
	assets::CStreamableHandle handle = CAssetStage::RegisterTransient(World.World().Get(), assets::SDerivedIdentity { "GpuSceneKeyTest", Identity },
		FStringView("frt.Material"), std::span<const assets::SAssetHeapBlock>(&chunk, 1u));
	return handle.Get<graphics::SMaterial>(0u);
}

// A mesh of TriangleCount triangles (a fan over TriangleCount + 2 vertices of size Size) in one section, through MakeMesh.
inline graphics::SMesh MakeFan (uint32 TriangleCount, float Size)
{
	std::vector<graphics::SVertex> vertices(TriangleCount + 2u);
	for (uint32 v = 0u; v < vertices.size(); ++v)
	{
		vertices[v].Position = Vector3f(Size * static_cast<float>(v), v % 2u == 0u ? 0.0f : Size, 0.0f);
		vertices[v].Normal = Vector3f(0.0f, 0.0f, 1.0f);
	}
	std::vector<uint32> indices;
	for (uint32 t = 0u; t < TriangleCount; ++t)
	{
		indices.insert(indices.end(), { 0u, t + 1u, t + 2u });
	}
	return graphics::MakeMesh(vertices, indices);
}

inline graphics::SSceneInstance InstanceOf (const assets::TAssetPtr<graphics::SRenderModel>& Model, uint64 Key)
{
	graphics::SSceneInstance instance;
	instance.Model = Model.Get();
	instance.ModelHandle = Model.GetSlot();
	instance.ObjectToWorld = { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f };
	instance.Key = Key;
	return instance;
}

}
#endif
