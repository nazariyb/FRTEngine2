#pragma once

#include <DirectXMath.h>

#include <array>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "BuildConfig.h"
#include "Assets/AssetId.h"
#include "Assets/Runtime/AssetHandle.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/TextureTypes.h"
#include "Containers/String.h"
#include "Functional/UniqueFunction.h"
#include "Graphics/Render/GraphicsCoreTypes.h"
#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/Scene/GpuTexturePool.h"
#include "Shared/SceneData.h"


namespace frt::test
{
class CGpuSceneTestAccess;   // Core-Test's fixture: an Update's material entries without a device (MaterialBridgeTest)
}

namespace frt::assets
{
class CAssetManager;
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

// What CGpuScene::EnsureModel computes on the CPU from a model's streams before it uploads them (asset-manager M9a decision
// 19): the RT vertex stream (gpu::RtVertexStride bytes per vertex), the bounds over every vertex (zero without one), and per
// section its surface area, its area-weighted centroid (zero without area) and its bounds (the model's without a triangle).
struct SModelGpuInputs
{
	std::vector<uint8> RtVertices;
	DirectX::XMFLOAT3 BoundsMin = {};
	DirectX::XMFLOAT3 BoundsMax = {};
	std::vector<float> SectionArea;
	std::vector<DirectX::XMFLOAT3> SectionCentroid;
	std::vector<DirectX::XMFLOAT3> SectionBoundsMin;
	std::vector<DirectX::XMFLOAT3> SectionBoundsMax;
};

#if FRT_WITH_DEV_TOOLS
// Test seam (M9a piece K9a, decision 19; dev builds with the renderer): EnsureModel's CPU part for Model - the one function
// EnsureModel calls - on the calling thread, into Out (replaced). ModelKernelGoldenTest records and checks
// Core-Test/Assets/Golden/MeshKernel-Demo.txt through it. Until R9b deletes it.
FRT_CORE_API void ComputeModelGpuInputsForTest (const SRenderModel& Model, SModelGpuInputs& Out);
#endif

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
 *   - material table entries with their textures, claimed from the asset system (M8 decision 10) and made resident by the
 *     GpuTextures pool this scene owns (Textures),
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
	// Backend: the GpuTextures pool's device side (CGpuTexturePool::Initialize: creation, the native resource for I/O).
	void Initialize (rhi::CDevice& Device, rhi::IGpuBackend& Backend, rhi::CLiveNvrhiObjects& LiveObjects, rhi::CPipelineLibrary& Pipelines);
	// Every claim released (ReleaseAssetClaims), then the pool's resources and the scene's own.
	void Shutdown ();

	/**
	 * The asset manager the scene claims material textures through (M8 decision 10), set by CRenderer::AttachAssets and
	 * cleared at its detach, after ReleaseAssetClaims: CAssetManager::Resolve for a default string, the streamable manager's
	 * Request for every claim, IsIdle for IsStreamingIdle. Null: no claim is taken (every texture slot renders its factors).
	 * A manager that holds Ready or Cached textures no pool entry backs - attached again after a detach, whose ReleaseAll left
	 * them without a resource (S1 row 38) - is named in one "[assets] error" line: only a new load makes them resident.
	 */
	void SetAssets (assets::CAssetManager* InAssets);
	/**
	 * Every material entry drops its texture claims (decision 16): the detach's first step, and CEngine::UnloadGameModuleForExit's
	 * before the exit's leak report, so the renderer's claims are no leak. The pool keeps its resources; the rows keep their
	 * SRVs, which nothing samples once nothing is drawn. An entry drawn again afterwards claims the same ids again silently
	 * (decision 12 (b)).
	 */
	void ReleaseAssetClaims ();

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
	// the texture writes are issued and published (before EnsureModel and EnsureMaterial issue new claims), while one is
	// set; nothing is called while none is. CRenderer::AttachAssets sets it to the attached streamable manager's
	// CEngineAccess::TickGpu, which ticks the manager's registered GPU pools - the GpuTextures pool (Textures) from M8 - and
	// clears it when it detaches. Shutdown clears it too.
	void SetResidencyTick (TUniqueFunction<void (CRenderContext&)> Tick);
#if FRT_WITH_DEV_TOOLS
	/**
	 * The texture claims' regression check (M8 decision 10; dev builds), reading only, exact at the end of an Update: for
	 * every material entry the last Update drew whose claims are taken, each slot's claim equals what decision 10's rule gives
	 * for the material's current values (the bridge entry's canonical id for a texture leaf the asset decides, else the
	 * default string resolved in the slot's space, else none), and so does the claim's request: a claim of an id (with a
	 * manager attached) holds one request of that id, its slot is the request's and holds that id, and it has one while the
	 * manager is idle (only a request decision 8's budget holds has none); no claim holds no request and no slot. The row's
	 * texture index equals the pool's SRV for the claim's slot. Checked counts the entries compared, Stale the ones that
	 * differ, FirstStale names the first. Logs `[assets] texture claims: <n> checked, <s> stale` as it ends.
	 */
	struct STextureClaimsCheck
	{
		uint32 Checked = 0u;
		uint32 Stale = 0u;
		FString FirstStale;
	};
	STextureClaimsCheck CheckTextureClaims () const;
#endif

	void FillFrameConstants (gpu::SFrameConstants& Frame) const;
	// The TLAS the last Update built and returned home, or Tlas[0], never built, before the first Update: both TLAS
	// objects exist from Initialize to Shutdown.
	nvrhi::rt::IAccelStruct* GetTlas () const;
	const std::vector<SSceneDraw>& GetDraws () const { return Draws; }
	const SSceneStats& GetStats () const { return Stats; }
	CGpuTexturePool& GetTextures () { return Textures; }
	const CGpuTexturePool& GetTextures () const { return Textures; }
	// Nothing is loading (M8 decision 15): the scene was described at least once and the attached asset manager is idle -
	// which folds every registered pool's IsIdle, the GpuTextures pool's included (nothing queued, written or unpublished);
	// without one, the first condition alone. The capture gate (CAutomation::Update) is this one check.
	bool IsStreamingIdle () const;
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

	// One texture slot's claim (M8 decision 10): what decision 10's rule gave (Id; null: no claim), the request that holds it
	// and its slot, which the pool answers by (GetSrv, GetAverageColor: no SRV and white for a null HAsset), and the slot's
	// space. Slot is the request's, read again once per Update that draws the entry (RefreshClaimSlots): a Normal request the
	// GpuTextures budget holds (decision 8) has no slot until the manager admits it. A default string's claim keeps its mount
	// path (DefaultPath); bUnresolved: one that resolved to nothing, tried again in every Update that draws the entry until it
	// resolves; it renders the factors meanwhile.
	struct STextureClaim
	{
		assets::SAssetId64 Id;
		assets::HAsset Slot;
		assets::CStreamableHandle Handle;
		assets::ETextureColorSpace Space = assets::ETextureColorSpace::Srgb;
		FString DefaultPath;
		bool bUnresolved = false;
	};

	// The four texture slots, in claim order: base colour, normal, metallic-roughness, emissive (assets::MaterialTextureSlots).
	static constexpr uint32 TextureSlotCount = 4u;

	struct SMaterialEntry
	{
		uint32 Index = 0u;
		uint32 Version = 0u;
		// The Update (FrameNumber) whose EnsureMaterial last saw the entry's material, the last that drew it: only an entry
		// of the Update a check ends is compared (CheckMaterialEntries), and one undrawn for 600 Updates releases its claims.
		uint64 EnsuredUpdate = 0u;
		std::array<STextureClaim, TextureSlotCount> Claims;
		// The pool's residency epoch the row was last written at (decision 13): a row follows the epoch when drawn.
		uint64 Epoch = ~0ull;
		bool bClaimed = false;    // Claims hold Version's claims; false before the first and after a release (decision 12)
		bool bReleased = false;   // its claims were released (undrawn for 600 Updates, or ReleaseAssetClaims): retaken silently
	};

	SModelEntry& EnsureModel (CRenderContext& Context, const SRenderModel& Model, bool& bOutChanged);
	// createAccelStruct, and the structure joins the backend's guard as "acceleration structure '<debugName>'". A
	// description nvrhi refuses (its validation layer returns no structure, after its error line) throws, as
	// CDevice::CreateBuffer does.
	nvrhi::rt::AccelStructHandle CreateAccelStruct (const nvrhi::rt::AccelStructDesc& Desc);
	void BuildBlas (CRenderContext& Context, const SRenderModel& Model, SModelEntry& Entry);
	void UpdateCompaction (CRenderContext& Context);
	uint32 EnsureMaterial (const SMaterial* Material, bool& bOutChanged);
	// Decision 10's rule for one slot of Material: the id it claims (null: none) and, for a default string, its mount path
	// (OutDefaultPath). bOutUnresolved: a non-empty default string that resolved to nothing (one Info line per distinct path).
	assets::SAssetId64 ResolveClaim (const SMaterial& Material, uint32 TextureSlot, FString& OutDefaultPath, bool& bOutUnresolved) const;
	// The id a default string's mount path claims in Space (decision 26: its `variant:<Space>` first); null when neither resolves.
	assets::SAssetId64 ResolveDefault (FStringView MountPath, assets::ETextureColorSpace Space) const;
	// Takes Entry's claims for Material's current values (decision 10), then releases the previous ones (decision 12 (a): an
	// unchanged id is the same slot and stays resident).
	void TakeClaims (const SMaterial& Material, SMaterialEntry& Entry);
	static void ReleaseClaims (SMaterialEntry& Entry);
	// SetAssets of a manager: one error line counting its Ready and Cached textures no pool entry backs - those a detached
	// pool released (S1 row 38), which only a new load makes resident again.
	void NameUnbackedTextures (assets::CAssetManager& Manager) const;
	// Each claim's slot set to its request's again; true when one moved (a held request admitted, decision 8).
	static bool RefreshClaimSlots (SMaterialEntry& Entry);
	// Decision 12 (b): every entry undrawn for UndrawnClaimFrames Updates releases its claims (Update, after the materials).
	void ReleaseUndrawnClaims ();
	static constexpr uint64 UndrawnClaimFrames = 600u;
	// Each claim whose default string did not resolve tries again; true when one now claims a texture.
	bool RetryUnresolved (SMaterialEntry& Entry);
	// What a row write (or an epoch move) shows of Entry's claims: decision 28 at run time - one MIG002 per (texture, slot
	// space) whose published texture was built in another space - and in dev builds decision 18's referrer chain - once per
	// (texture, material, slot), the claiming material and slot of a Failed texture - its GPU writes failed, or its load
	// failed before the pool saw it (the pool's or the load's LOAD001 line names the texture; both answer the dev checker).
	void ReportClaims (const SMaterial& Material, const SMaterialEntry& Entry);
	void WriteMaterialData (const SMaterial& Material, SMaterialEntry& Entry);
	// The four texture indices of Entry's row: the pool's SRVs of its claims' slots.
	void WriteTextureIndices (const SMaterialEntry& Entry, gpu::SMaterialData& Out) const;
	// The mean colour of a material's texture slot (white until published, and for no claim, decision 14); white without an entry.
	DirectX::XMFLOAT4 GetTextureAverage (const SMaterial* Material, uint32 TextureSlot) const;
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
	// The GpuTextures pool (M8 decision 5), which replaced CTextureManager: registered, attached and installed by
	// CRenderer::AttachAssets.
	CGpuTexturePool Textures;
	// SetAssets': the asset manager claims go through; null while none is attached.
	assets::CAssetManager* Assets = nullptr;
	// SetResidencyTick's: empty while no streamable manager is attached to the renderer.
	TUniqueFunction<void (CRenderContext&)> ResidencyTick;
	// The distinct default strings whose resolution failed, each logged once (decision 10), and the (texture, slot space)
	// pairs MIG002 named (decision 28).
	mutable std::unordered_set<FString> UnresolvedLogged;
	std::unordered_set<uint64> SpaceMismatchLogged;
	std::unordered_set<uint64> FailedClaimLogged;   // dev: the (texture, material, slot) referrer lines logged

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
