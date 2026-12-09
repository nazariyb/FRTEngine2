#pragma once

#include <DirectXMath.h>

#include <optional>
#include <unordered_map>
#include <vector>

#include "BuildConfig.h"
#include "Containers/String.h"
#include "Functional/UniqueFunction.h"
#include "Graphics/Render/GraphicsCoreTypes.h"
#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/Scene/TextureManager.h"
#include "Shared/SceneData.h"


namespace frt::test
{
class CGpuSceneTestAccess;   // Core-Test's fixture: an Update's material entries without a device (MaterialBridgeTest)
}

namespace frt::graphics
{
struct SRenderModel;
struct SMaterial;

// One TLAS instance as described by the game side for this frame.
struct SSceneInstance
{
	const SRenderModel* Model = nullptr;
	DirectX::XMFLOAT3X4 ObjectToWorld = {};   // render space, D3D12 instance layout (rows of the 3x4)
	uint64 Key = 0u;                          // stable identity, used to find last frame's transform
	bool bHelper = false;                     // debug geometry: camera rays only, not lit/shadowing
};

struct SSceneSky
{
	SSkyConstants Constants;
	float SunAngularRadius = 0.004654f;       // radians (~0.267 deg, the real sun)
	bool bSunEnabled = true;
	bool bSkyEnabled = true;
};

struct SSceneStats
{
	uint32 Instances = 0u;
	uint32 Models = 0u;
	uint64 Triangles = 0u;
	uint32 Materials = 0u;
	uint32 AnalyticLights = 0u;
	uint32 EmissiveTriangles = 0u;
	uint64 BlasBytes = 0u;
	uint32 BlasCompacted = 0u;
	uint32 TexturesResident = 0u;
	uint32 TexturesPending = 0u;
	uint64 TextureBytes = 0u;
};

// Raster preview draw (one per instance x section).
struct SSceneDraw
{
	// The section's model's vertex and index buffers, which the passes bind through nvrhi (brief 2.3): the stride is their
	// programs' input layout's (sizeof(SVertex)), the index format R32_UINT their index binding's. Raw pointers to buffers
	// the model's entry owns: every Update rebuilds the draws, and an evicted model's buffers go through the device's
	// fence-keyed queue (CDevice::Destroy), so no draw outlives its buffers.
	nvrhi::IBuffer* VertexBuffer = nullptr;
	nvrhi::IBuffer* IndexBuffer = nullptr;
	uint32 InstanceIndex = 0u;
	uint32 GeometryIndex = 0u;     // global SGeometryData index
	uint32 IndexCount = 0u;
	uint32 IndexOffset = 0u;
	int32 VertexOffset = 0;
	bool bAlphaBlend = false;
	bool bAlphaTested = false;     // alpha-masked material: depth-only passes must run the alpha test
	bool bHelper = false;          // debug geometry (portal quads): seen by the camera, casts no shadow
	DirectX::XMFLOAT3 BoundsMin = {};   // world-space AABB of the section (culling)
	DirectX::XMFLOAT3 BoundsMax = {};
};

// Raster preview stand-in for an emissive instance: a sphere light of the same power and area,
// centred on the emitting surface (exact for emissive spheres). The path tracer samples the
// emissive triangles themselves; a rasterizer cannot afford that per pixel.
struct SRasterEmitter
{
	DirectX::XMFLOAT3 Position = {};
	float Radius = 0.0f;
	DirectX::XMFLOAT3 Radiance = {};   // mean emitted radiance over the emitting area
	float Power = 0.0f;                // luminance flux, the ranking key
	uint32 InstanceIndex = 0u;         // the emitter itself, left out of its own shadow map
};

// Energy balance of an enclosed scene (one that declares sky portals), the raster preview's
// substitute for global illumination: the "ambient term" of progressive radiosity (Cohen et al.
// 1988). Everything that enters through the portals or is emitted inside bounces until it is
// absorbed or leaves through a portal; spread evenly over the enclosure, the interreflected
// light is a uniform radiance Flux * Albedo / (1 - Albedo) / (pi * Area) per channel.
struct SRasterAmbient
{
	bool bEnclosed = false;
	DirectX::XMFLOAT3 Radiance = {};   // uniform indirect radiance inside the enclosure
	DirectX::XMFLOAT3 Albedo = {};     // area-weighted mean reflectance (portal openings count as 0)
	DirectX::XMFLOAT3 Flux = {};       // power entering through the portals + emitted inside (W)
	float Area = 0.0f;                 // surface area, portal openings included (m^2)
	// The portals with their normals turned toward the interior. Which side is inside is taken
	// from the geometry, not from the authored normal (the path tracer only uses its line): the
	// side of the opening that holds the area-weighted centroid of the scene's surfaces.
	std::vector<gpu::SPortalData> Portals;
};

/**
 * GPU-side mirror of the scene: everything the path tracer and the raster preview read.
 *
 * The game describes the scene every frame (instances, lights, portals, sky). Update() turns
 * that into GPU tables, creating per-model data lazily from the CPU arrays of SRenderModel:
 *   - a compact ray tracing vertex stream (28 B) + the index buffer, raster vertex buffer,
 *   - one BLAS per model, an nvrhi acceleration structure (PreferFastTrace | AllowCompaction), compacted three
 *     frames after its build,
 *   - material table entries with streamed textures,
 *   - emissive triangles registered as lights, a Walker alias table over all lights,
 *   - the baked sky environment + its luminance pyramid when sky parameters change,
 *   - a TLAS rebuilt every frame (cheap, best traversal quality; no refit drift), into one of two nvrhi acceleration
 *     structures in turn.
 * Nothing the GPU may still read is released early: replaced resources go through the
 * device's deferred-release queue.
 */
class FRT_CORE_API CGpuScene
{
public:
	CGpuScene () = default;
	CGpuScene (const CGpuScene&) = delete;
	CGpuScene& operator= (const CGpuScene&) = delete;

	// LiveObjects: the backend's live-object guard, which every acceleration structure joins (brief 4.0 rule 9): they
	// come from nvrhi directly, without a bindless slot, so not through CDevice, which keeps its guard to itself.
	// WorkerPool: where texture streaming decodes (CTextureManager::Initialize).
	void Initialize (rhi::CDevice& Device, rhi::CLiveNvrhiObjects& LiveObjects, rhi::CPipelineLibrary& Pipelines,
		jobs::CWorkerPool& WorkerPool);
	void Shutdown ();

	// ---- frame description ----
	void BeginFrame ();
	void AddInstance (const SSceneInstance& Instance);
	void AddLight (const gpu::SLightData& Light);
	void AddPortal (const gpu::SPortalData& Portal);
	void SetSky (const SSceneSky& Sky);

	// Records uploads, AS builds and bakes. Returns true if anything that changes the image
	// (besides the camera) changed since last frame: progressive accumulation must restart.
	bool Update (CRenderContext& Context);
	// Whether the last Update found an existing material entry whose material's Version had moved (asset-manager M7
	// decision 23): a reload wrote the live object - a file save, a `base:` edit, an inspector edit - so every view's
	// histories restart (CRenderer::PrepareScene's ResetAccumulation). An entry the Update created does not count.
	[[nodiscard]] bool HasMaterialVersionChanged () const { return bMaterialVersionChanged; }
	// The Updates run so far (one per rendered frame).
	[[nodiscard]] uint64 GetUpdateCount () const { return FrameNumber; }
#if FRT_WITH_DEV_TOOLS
	/**
	 * The GPU side of the material bridge's regression check (asset-manager M7 decision 24; dev builds), reading only: for
	 * every live material the installed bridge holds that has an entry here (keys the bridge does not hold, FromMesh's
	 * transient materials among them, are skipped: decision 46) and that the last Update drew - its EnsureMaterial ran in
	 * that Update - the entry's Version equals the material's and its table row equals what WriteMaterialData writes for
	 * the material's current values, texture indices aside. An entry the last Update did not draw is not compared: entries
	 * are never erased and only a drawn material's entry is brought up to date, so a material no instance draws any more
	 * keeps the Version it was last drawn with after it reloads, and no geometry reads its row. Exact only at the end of
	 * an Update, which RequestMaterialEntriesCheck asks for: entries exist only after one, and from the next frame's Pump
	 * on a reload's Finalize may write a material no Update has seen yet. Checked counts the entries compared, Undrawn the
	 * live bridge materials' entries left out as not drawn, Mismatched the compared ones that differ, FirstMismatch names
	 * the first.
	 */
	struct SMaterialEntriesCheck
	{
		uint32 Checked = 0u;
		uint32 Undrawn = 0u;
		uint32 Mismatched = 0u;
		FString FirstMismatch;
	};
	[[nodiscard]] SMaterialEntriesCheck CheckMaterialEntries () const;
	// Asks the next Update to run CheckMaterialEntries as its last step, right after it wrote the frame's material entries
	// and before anything can write a material again; GetRequestedMaterialEntriesCheck holds that result from then on, and
	// nothing while the request waits for an Update (a new request drops the last result).
	void RequestMaterialEntriesCheck ()
	{
		bMaterialEntriesCheckRequested = true;
		RequestedMaterialEntriesCheck.reset();
	}
	[[nodiscard]] const std::optional<SMaterialEntriesCheck>& GetRequestedMaterialEntriesCheck () const { return RequestedMaterialEntriesCheck; }
#endif

	// The asset system's GPU residency tick (asset-manager M6 decision 40): Update calls it once, with its context, where
	// texture uploads are recorded (before EnsureModel and EnsureMaterial issue new requests), while one is set; nothing is
	// called while none is. CRenderer::AttachAssets sets it to the attached streamable manager's CEngineAccess::TickGpu,
	// which ticks the manager's registered GPU pools (none before M8, so in M6 it records nothing), and clears it when it
	// detaches. Shutdown clears it too.
	void SetResidencyTick (TUniqueFunction<void (CRenderContext&)> Tick);

	void FillFrameConstants (gpu::SFrameConstants& Frame) const;
	// The TLAS the last Update built and returned home, or Tlas[0], never built, before the first Update: both TLAS
	// objects exist from Initialize to Shutdown.
	nvrhi::rt::IAccelStruct* GetTlas () const;
	const std::vector<SSceneDraw>& GetDraws () const { return Draws; }
	const SSceneStats& GetStats () const { return Stats; }
	CTextureManager& GetTextures () { return Textures; }
	// Nothing is loading: the scene was described at least once and every texture it requested
	// is resident (or failed to load).
	bool IsStreamingIdle () const { return FrameNumber > 0u && Textures.GetPendingCount() == 0u; }
	float GetSceneRadius () const { return SceneRadius; }
	DirectX::XMFLOAT3 GetSceneCenter () const { return SceneCenter; }
	DirectX::XMFLOAT3 GetSceneBoundsMin () const { return SceneMin; }
	DirectX::XMFLOAT3 GetSceneBoundsMax () const { return SceneMax; }

	// ---- raster preview inputs (no ray tracing needed) ----
	const std::vector<SRasterEmitter>& GetRasterEmitters () const { return RasterEmitters; }
	const SRasterAmbient& GetRasterAmbient () const { return RasterAmbient; }
	// Sky radiance pre-integrated against GGX lobes: Texture3D, xy = equal-area octahedral
	// direction, z = perceptual roughness (slice i = i / (SkyPrefilterSlices - 1)).
	uint32 GetSkyPrefilteredSrv () const { return SkyPrefiltered.Srv; }
	// Cosine-convolved sky: irradiance E(n) for a surface facing n (equal-area octahedral, RGBA16F).
	uint32 GetSkyIrradianceSrv () const { return SkyIrradiance.Srv; }
	static constexpr uint32 SkyPrefilterSize = 128u;
	static constexpr uint32 SkyPrefilterSlices = 8u;
	static constexpr uint32 SkyIrradianceSize = 32u;

	// Light selection: weight sun and sky by the power entering through the portals (closed
	// interiors) instead of over the scene disk. Changes noise only, never the expectation.
	bool bPortalWeightedLightSelection = true;

private:
	// Core-Test: drives EnsureMaterial and the check as an Update does, without a device.
	friend class frt::test::CGpuSceneTestAccess;

	struct SModelEntry
	{
		uint64 ModelIdentity = 0u;               // SRenderModel::Identity: the address may be reused
		uint32 GeometryVersion = 0u;
		uint64 OpacitySignature = 0u;
		rhi::SGpuBuffer RtVertices;
		rhi::SGpuBuffer RasterVertices;
		rhi::SGpuBuffer Indices;
		nvrhi::rt::AccelStructHandle Blas;       // a new object per build and per compaction
		// The BLAS's data buffer as allocated (getAccelStructMemoryRequirements, GetResourceAllocationInfo's size), for
		// the compaction's no-gain test and the BLAS stat: nvrhi tells no other size of it.
		uint64 BlasSize = 0u;
		rhi::SGpuBuffer CompactedSizeQuery;      // default heap UAV (postbuild info target)
		rhi::SGpuBuffer CompactedSizeReadback;
		uint64 CompactionRequestFrame = 0u;
		bool bCompacted = false;
		bool bCompactionQueried = false;
		uint32 GeometryBase = 0u;                // into the geometry table
		uint32 SectionCount = 0u;
		uint64 TriangleCount = 0u;
		uint32 EmissiveTriangleCount = 0u;       // per instance of this model
		DirectX::XMFLOAT3 BoundsMin = {};
		DirectX::XMFLOAT3 BoundsMax = {};
		uint64 LastUsedFrame = 0u;
		// Object-space area and area-weighted centroid per section (raster energy balance).
		std::vector<float> SectionArea;
		std::vector<DirectX::XMFLOAT3> SectionCentroid;
		std::vector<DirectX::XMFLOAT3> SectionBoundsMin;
		std::vector<DirectX::XMFLOAT3> SectionBoundsMax;
	};

	struct SMaterialEntry
	{
		uint32 Index = 0u;
		uint32 Version = 0u;
		// The Update (FrameNumber) whose EnsureMaterial last saw the entry's material, the last that drew it: only an entry
		// of the Update a check ends is compared (CheckMaterialEntries).
		uint64 EnsuredUpdate = 0u;
		CTextureManager::HTexture BaseColor = CTextureManager::InvalidHandle;
		CTextureManager::HTexture Normal = CTextureManager::InvalidHandle;
		CTextureManager::HTexture MetallicRoughness = CTextureManager::InvalidHandle;
		CTextureManager::HTexture Emissive = CTextureManager::InvalidHandle;
		bool bTexturesResolved = false;
	};

	SModelEntry& EnsureModel (CRenderContext& Context, const SRenderModel& Model, bool& bOutChanged);
	// createAccelStruct, and the structure joins the backend's guard as "acceleration structure '<debugName>'". A
	// description nvrhi refuses (its validation layer returns no structure, after its error line) throws, as
	// CDevice::CreateBuffer does.
	nvrhi::rt::AccelStructHandle CreateAccelStruct (const nvrhi::rt::AccelStructDesc& Desc);
	void BuildBlas (CRenderContext& Context, const SRenderModel& Model, SModelEntry& Entry);
	void UpdateCompaction (CRenderContext& Context);
	uint32 EnsureMaterial (const SMaterial* Material, bool& bOutChanged);
	void WriteMaterialData (const SMaterial& Material, SMaterialEntry& Entry);
	// WriteMaterialData's values but the four texture indices, which Out keeps (CheckMaterialEntries compares with them).
	static void WriteMaterialFactors (const SMaterial& Material, gpu::SMaterialData& Out);
	void UploadTable (CRenderContext& Context, rhi::SGpuBuffer& Buffer, const void* Data, uint64 Size, uint32 Stride, FStringView Name);
	void BuildTlas (CRenderContext& Context);
	void BakeSky (CRenderContext& Context);
	void BakeEnergyLut (CRenderContext& Context);
	void BuildLightTables (CRenderContext& Context);
	void UpdateRasterLighting ();

	rhi::CDevice* Device = nullptr;
	rhi::CLiveNvrhiObjects* LiveObjects = nullptr;
	rhi::CPipelineLibrary* Pipelines = nullptr;
	CTextureManager Textures;
	// SetResidencyTick's: empty while no streamable manager is attached to the renderer.
	TUniqueFunction<void (CRenderContext&)> ResidencyTick;

	// Frame description.
	std::vector<SSceneInstance> FrameInstances;
	std::vector<gpu::SLightData> FrameLights;
	std::vector<gpu::SPortalData> FramePortals;
	SSceneSky FrameSky;

	// Persistent GPU data.
	std::unordered_map<const SRenderModel*, SModelEntry> Models;
	std::unordered_map<const SMaterial*, SMaterialEntry> MaterialEntries;
	std::vector<gpu::SMaterialData> MaterialTable;
	std::vector<gpu::SGeometryData> GeometryTable;
	std::vector<gpu::SInstanceData> InstanceTable;
	std::vector<gpu::SEmissiveTriangle> EmissiveTriangles;
	std::vector<gpu::SLightData> LightTable;
	std::vector<gpu::SAliasEntry> AliasTable;
	std::unordered_map<uint64, DirectX::XMFLOAT3X4> PreviousTransforms;

	rhi::SGpuBuffer MaterialBuffer;
	rhi::SGpuBuffer GeometryBuffer;
	rhi::SGpuBuffer InstanceBuffer;
	rhi::SGpuBuffer LightBuffer;
	rhi::SGpuBuffer EmissiveBuffer;
	rhi::SGpuBuffer AliasBuffer;
	rhi::SGpuBuffer PortalBuffer;

	// Built in turn, one per Update: CurrentTlas advances before each build, so frame 1 builds Tlas[1]. Each one doubles
	// its topLevelMaxInstances, as a new object, before a build of more instances than it holds.
	nvrhi::rt::AccelStructHandle Tlas[rhi::MaxFramesInFlight];
	std::vector<nvrhi::rt::InstanceDesc> TlasInstances;   // this frame's, rebuilt by every BuildTlas
	uint32 CurrentTlas = 0u;

	rhi::SGpuTexture SkyEnvironment;
	rhi::SGpuTexture SkyPyramid;
	rhi::SGpuTexture EnergyLut;
	rhi::HPipeline SkyBakePipeline = rhi::InvalidPipelineHandle;
	rhi::HPipeline SkyPyramidPipeline = rhi::InvalidPipelineHandle;
	rhi::HPipeline EnergyLutPipeline = rhi::InvalidPipelineHandle;
	rhi::SGpuTexture SkyPrefiltered;
	rhi::SGpuTexture SkyIrradiance;
	rhi::HPipeline SkyPrefilterPipeline = rhi::InvalidPipelineHandle;
	rhi::HPipeline SkyIrradiancePipeline = rhi::InvalidPipelineHandle;
	std::vector<SRasterEmitter> RasterEmitters;
	SRasterAmbient RasterAmbient;
	float LoggedAmbientLuminance = -1.0f;
	uint64 SkyHash = 0u;
	bool bEnergyLutBaked = false;
	float SkyAverageLuminance = 0.0f;
	static constexpr uint32 SkyEnvironmentSize = 256u;

	uint32 SunLightIndex = FRT_INVALID_INDEX;
	uint32 SkyLightIndex = FRT_INVALID_INDEX;
	uint64 GeometryLayoutHash = 0u;
	uint64 EmissiveLayoutHash = 0u;
	uint64 LightHash = 0u;
	uint64 InstanceHash = 0u;
	bool bMaterialTableDirty = true;
	bool bMaterialVersionChanged = false;   // HasMaterialVersionChanged, set by the Update in progress
#if FRT_WITH_DEV_TOOLS
	bool bMaterialEntriesCheckRequested = false;                        // RequestMaterialEntriesCheck, for the next Update
	std::optional<SMaterialEntriesCheck> RequestedMaterialEntriesCheck;   // what that Update's check found
#endif
	bool bGeometryTableDirty = true;
	float SceneRadius = 10.0f;
	DirectX::XMFLOAT3 SceneCenter = {};
	DirectX::XMFLOAT3 SceneMin = { -10.0f, -10.0f, -10.0f };
	DirectX::XMFLOAT3 SceneMax = { 10.0f, 10.0f, 10.0f };

	std::vector<SSceneDraw> Draws;
	SSceneStats Stats;
	uint64 FrameNumber = 0u;
};
}
