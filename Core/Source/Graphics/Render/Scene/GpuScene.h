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
#include "Graphics/Render/Scene/GpuGeometryPool.h"
#include "Graphics/Render/Scene/GpuTexturePool.h"
#include "Shared/SceneData.h"


namespace frt::test
{
class CGpuSceneTestAccess;   // Core-Test's fixture: an Update's material and model entries without a device
}

namespace frt::assets
{
class CAssetManager;
}

namespace frt::graphics
{
struct SRenderModel;
struct SMaterial;

// One TLAS instance as described by the game side for this frame: a Ready model's slot (M9a decision 31: the scene's keys
// are HAssets) and its payload, valid from the frame's Pump to its Update (§8.3).
struct SSceneInstance
{
	const SRenderModel* Model = nullptr;
	assets::HAsset ModelHandle;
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
	uint64 BlasBytes = 0u;       // the GpuGeometry pool's BLAS records' (measured, in no charge)
	uint32 BlasCompacted = 0u;   // of them, the compacted ones: one per record, whatever its model count (M9b decision 15)
	uint32 TexturesResident = 0u;
	uint32 TexturesPending = 0u;
	uint64 TextureBytes = 0u;
};

// Raster preview draw (one per instance x section).
struct SSceneDraw
{
	// The section's mesh's vertex and index buffers, which the passes bind through nvrhi (brief 2.3): the stride is their
	// programs' input layout's (sizeof(SVertex)), the index format R32_UINT their index binding's. Raw pointers to buffers
	// the GpuGeometry pool publishes (M9a decision 33): every Update rebuilds the draws, and a released mesh's buffers go
	// through the device's fence-keyed queue (CDevice::Destroy), so no draw outlives its buffers.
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
 * that into GPU tables. Its model and material entries are keyed by the slot's HAsset, each recording the ContentVersion it
 * was built for and refreshing in place when it moves (asset-manager M9a decision 31):
 *   - a model's mesh gets a GPU use at its first draw (decisions 25, 26): the GpuGeometry pool this scene owns (Geometry)
 *     creates its three buffers - the compact ray tracing stream (28 B), the raster vertices, the indices - placed, writes
 *     them from the mesh's resident CPU blocks and publishes them in the same Update's residency tick; the scene reads only
 *     the published version (decision 33),
 *   - a BLAS per model's mesh, published version and per-section opacity, shared by the models that draw one mesh alike
 *     (M9b decision 15), built by the pool's one queue, at most [Assets] BlasBuildsPerFrame an Update (M9b decision 16),
 *     and compacted three frames later (decision 30); a model drawn before its BLAS is built (or whose build failed) is
 *     drawn in raster and is an inactive TLAS instance, which no ray hits (M9b decision 17),
 *   - material table entries with their textures, claimed by the ids the material payload holds (M8 decision 10, M9a
 *     decision 32) and made resident by the GpuTextures pool this scene owns (Textures),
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
	 * cleared at its detach, after ReleaseAssetClaims: the streamable manager's Request for every claim, IsIdle for
	 * IsStreamingIdle. Null: no claim is taken (every texture slot renders its factors).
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
	// Whether the last Update found an existing material entry whose slot's ContentVersion had moved (asset-manager M7
	// decision 23, M9a decision 33): a reload swapped in a new payload - a file save, a `base:` edit, an inspector edit - so
	// every view's histories restart (CRenderer::PrepareScene's ResetAccumulation). An entry the Update created does not
	// count.
	[[nodiscard]] bool HasMaterialVersionChanged () const { return bMaterialVersionChanged; }
	// Whether in the last Update a frame instance's model gained the BLAS it lacked the last time it was an instance (M9b
	// decision 43 item 6, K2F): it had published buffers and no BLAS then, an inactive TLAS instance drawn in raster (decision
	// 17: its record waited in the GpuGeometry pool's queue, or its build failed, or its mesh had no RT stream), and its TLAS
	// instance names a BLAS now. The path-traced histories gathered light while raster drew the model and the TLAS lacked
	// it - the denoiser's, the radiance cache's and, in a path-traced frame, the temporal upscaler's - so
	// CRenderer::RecordRaytracing restarts them in this frame. Raster reads no acceleration structure, so nothing raster uses
	// restarts (decision 17), nor does auto exposure. It follows the model, not its record: a model whose key changed while
	// its record waited (a republished mesh, an opacity flip) lands through its new record, built in its first serve, and a
	// record built while its model was not drawn lands in the Update that draws the model with it again. A model whose BLAS
	// is built in the Update it is first an instance never raises it, so no model of the templates raises it at the default
	// 16; at BlasBuildsPerFrame 0 only a model drawn without a BLAS for another reason (its build failed, or its mesh has no
	// RT stream) raises it, once a new version of its mesh gets one.
	[[nodiscard]] bool HasDeferredBlasLanded () const { return bDeferredBlasLanded; }
	// The Updates run so far (one per rendered frame).
	[[nodiscard]] uint64 GetUpdateCount () const { return FrameNumber; }
#if FRT_WITH_DEV_TOOLS
	/**
	 * The material entries' regression check (asset-manager M7 decision 24, M9a decision 33; dev builds), reading only: for
	 * every material entry the last Update drew - its EnsureMaterial ran in that Update; transients' entries included - the
	 * entry's recorded ContentVersion equals its slot's and its table row equals what WriteMaterialData writes for the
	 * slot's current payload, texture indices aside. An entry the last Update did not draw is not compared: only a drawn
	 * material's entry is brought up to date. Exact only at the end of an Update, which RequestMaterialEntriesCheck asks
	 * for: from the next frame's Pump on a reload may swap a payload no Update has seen yet. Checked counts the entries
	 * compared, Undrawn the live entries left out as not drawn, Mismatched the compared ones that differ, FirstMismatch names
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
	// the texture and geometry writes are issued and published (after the geometry-use pass, before EnsureModel and
	// EnsureMaterial), while one is set; nothing is called while none is. CRenderer::AttachAssets sets it to the attached
	// streamable manager's CEngineAccess::TickGpu, which ticks the manager's registered GPU pools - the GpuTextures pool
	// (Textures) from M8, then the GpuGeometry pool (Geometry) from M9a - and clears it when it detaches. Shutdown clears it
	// too.
	void SetResidencyTick (TUniqueFunction<void (CRenderContext&)> Tick);
#if FRT_WITH_DEV_TOOLS
	/**
	 * The texture claims' regression check (M8 decision 10; dev builds), reading only, exact at the end of an Update: for
	 * every material entry the last Update drew whose claims are taken, each slot's claim equals the id the material payload
	 * holds for it (M9a decision 32; null: none), and so does the claim's request: a claim of an id (with a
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
	CGpuGeometryPool& GetGeometry () { return Geometry; }
	const CGpuGeometryPool& GetGeometry () const { return Geometry; }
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

	/**
	 * A model's entry (M9a decisions 25, 30, 31, 33), keyed by the model slot's HAsset: the ContentVersion it was built for,
	 * the mesh it holds a GPU use of (one use per mesh per entry; a mesh HAsset change or a released use adds one again), the
	 * published mesh version its geometry rows and BLAS were made from, and this Update's published buffers (null: nothing
	 * published, so no draw and no TLAS instance) and BLAS. Undrawn for 600 Updates (today's rule; for one Update while the
	 * GpuGeometry pool is over budget, M9b decision 7), it releases its BLAS, then its use, and goes; the use's mesh keeps
	 * its buffers until the pool's LRU takes them (M9b decision 4), with no BLAS (decision 6).
	 */
	struct SModelEntry
	{
		uint32 ContentVersion = 0u;
		assets::HAsset Mesh;
		bool bMeshUsed = false;
		uint32 MeshContentVersion = 0u;
		// What the entry's geometry rows (its range of the geometry table, triangle count and bounds) were last built from,
		// beside MeshContentVersion and SectionCount (decision 31's in-place refresh): the published mesh's HAsset - another
		// mesh, even of the same ContentVersion and section count, has other buffers and SRVs - and the model's
		// ContentVersion, whose payload swap may name other materials for the same sections.
		assets::HAsset RowsMesh;
		uint32 RowsModelVersion = 0u;
		uint64 OpacitySignature = 0u;
		uint32 GeometryBase = 0u;                // into the geometry table
		uint32 SectionCount = 0u;
		uint64 TriangleCount = 0u;
		uint32 EmissiveTriangleCount = 0u;       // per instance of this model
		DirectX::XMFLOAT3 BoundsMin = {};
		DirectX::XMFLOAT3 BoundsMax = {};
		uint64 LastUsedFrame = 0u;
		const SGeometryBuffers* Published = nullptr;   // this Update's: GetBuffers of Mesh (valid until the pool's next tick)
		nvrhi::rt::IAccelStruct* Blas = nullptr;       // this Update's BLAS (its record's, read after the queue was served:
		                                               // ServeBlases), null when it has none: published buffers with no BLAS
		                                               // are drawn in raster, an inactive TLAS instance (M9b decision 17)
		uint64 BlasBytes = 0u;
		// The last Update in which the entry was an instance (its model drawn with published buffers) left it an inactive TLAS
		// instance, with no BLAS: the next Update that gives it one raises HasDeferredBlasLanded (M9b decision 43 item 6, K2F).
		// Set and cleared by ServeBlases only, so an Update in which the model is not an instance (not drawn, or nothing
		// published) keeps it.
		bool bInactiveInstance = false;
	};

	// The HAsset keys' hash and equality (index and generation): a slot freed and reused is another key (decision 31).
	struct SAssetHash
	{
		[[nodiscard]] size_t operator() (assets::HAsset Slot) const noexcept
		{
			return std::hash<uint64> {}((uint64 { KeyGeneration(Slot) } << 32u) | Slot.Index);
		}
	};
	struct SAssetKeyEqual
	{
		[[nodiscard]] bool operator() (assets::HAsset A, assets::HAsset B) const noexcept
		{
			return A.Index == B.Index && KeyGeneration(A) == KeyGeneration(B);
		}
	};
	// A key's generation: the slot's, or 0 while Core-Test's key seam is set (dev builds; GpuSceneKeyTest's "the check can
	// fail": keyed by the slot index alone, its ABA scenario fails).
	[[nodiscard]] static uint32 KeyGeneration (assets::HAsset Slot) noexcept
	{
#if FRT_WITH_DEV_TOOLS
		return bKeyBySlotIndexForTest ? 0u : Slot.Generation;
#else
		return Slot.Generation;
#endif
	}
#if FRT_WITH_DEV_TOOLS
	static bool bKeyBySlotIndexForTest;   // the key seam, set only by CGpuSceneTestAccess
#endif

	// One texture slot's claim (M8 decision 10, M9a decision 32): the id the material payload holds for it (null: no claim),
	// the request that holds it and its slot, which the pool answers by (GetSrv, GetAverageColor: no SRV and white for a null
	// HAsset), and the slot's space. Slot is the request's, read again once per Update that draws the entry
	// (RefreshClaimSlots): a Normal request the GpuTextures budget holds (decision 8) has no slot until the manager admits it.
	struct STextureClaim
	{
		assets::SAssetId64 Id;
		assets::HAsset Slot;
		assets::CStreamableHandle Handle;
		assets::ETextureColorSpace Space = assets::ETextureColorSpace::Srgb;
	};

	// The four texture slots, in claim order: base colour, normal, metallic-roughness, emissive (assets::MaterialTextureSlots).
	static constexpr uint32 TextureSlotCount = 4u;

	struct SMaterialEntry
	{
		uint32 Index = 0u;
		uint32 ContentVersion = 0u;   // the slot's ContentVersion the entry was last written for (M9a decision 31)
		// The Update (FrameNumber) whose EnsureMaterial last saw the entry's material, the last that drew it: only an entry
		// of the Update a check ends is compared (CheckMaterialEntries), and one undrawn for 600 Updates releases its claims.
		uint64 EnsuredUpdate = 0u;
		std::array<STextureClaim, TextureSlotCount> Claims;
		// The pool's residency epoch the row was last written at (decision 13): a row follows the epoch when drawn.
		uint64 Epoch = ~0ull;
		bool bClaimed = false;    // Claims hold ContentVersion's claims; false before the first and after a release (decision 12)
		bool bReleased = false;   // its claims were released (undrawn for 600 Updates, or ReleaseAssetClaims): retaken silently
	};

	// Decision 26's geometry-use pass, before the residency tick: each frame instance's model entry (made when new, its
	// ContentVersion recorded) holds a GPU use of its model's mesh, added in instance order when the entry is new, its mesh
	// HAsset changed or its use was released. A changed mesh HAsset releases the model's BLAS, then the old mesh's use, so
	// that mesh, kept if it was its last use, has no BLAS (M9b decision 6).
	void AddGeometryUses ();
	// After the tick: the entry's published buffers for this Update (decisions 30, 33), its geometry facts taken from the
	// published version when it changed, and its BLAS record asked of the pool (EnsureBlas: found or queued, never built:
	// ServeBlases builds and reads it); nothing published leaves Published null (no draw, no TLAS instance).
	SModelEntry& EnsureModel (CRenderContext& Context, const SSceneInstance& Instance, bool& bOutChanged);
	// Right after the EnsureModel loop (M9b decision 16): the pool's one BLAS build site (ServeBlasQueue), then each frame
	// instance's model entry given its record's BLAS as the pool holds it now (FindBlas), so a BLAS built this Update is in
	// this Update's TLAS, and the BlasBuilt check that follows sees it. Sets HasDeferredBlasLanded (decision 43 item 6) when
	// an instance's entry that was an inactive instance the last time it was one has a BLAS now, and records which entries
	// are inactive instances this Update: every Update runs it, so the flag is the Update's own.
	void ServeBlases (CRenderContext& Context);
	// After ServeBlases: the frame instances whose model has nothing published this Update go (no draw, no TLAS instance,
	// decision 25); one with published buffers stays whatever its BLAS, drawn in raster and, without its BLAS (its record
	// queued past this Update, or failed), an inactive TLAS instance (M9b decision 17).
	void DropUndrawableInstances ();
	// Update's model work, after the residency tick's publications and before ReleaseUndrawnModels, in this order: the
	// compactions due (UpdateCompaction), the EnsureModel loop over the frame instances, ServeBlases, the BlasBuilt check (a
	// BLAS built this Update sets bOutChanged, so a deferred build's landing changes the scene) and DropUndrawableInstances.
	// One member so the Core-Test seam (CGpuSceneTestAccess::UpdateModels) runs Update's own sequence, not a copy of it.
	void UpdateModelEntries (CRenderContext& Context, bool& bOutChanged);
	// The geometry table's rows, as Update rebuilds them when the table or a material row is dirty: one contiguous range per
	// model of ModelOrder (the frame instances' models by first use), a row per section of the model's published version (its
	// SRVs, offsets, material row and flags), and each entry's GeometryBase and EmissiveTriangleCount. A section registers its
	// triangles as emitters (the light tables, whose next-event estimation reads an emitter's triangle through its row's RT
	// vertex SRV: Lights.hlsli, LoadTriangle) only when its material is emissive and its mesh has an RT stream: a model over a
	// mesh with none is drawn in raster and never ray traced (M9b decision 17), and lights nothing.
	void BuildGeometryRows (const std::vector<const SSceneInstance*>& ModelOrder);
	// createAccelStruct, and the structure joins the backend's guard as "acceleration structure '<debugName>'". A
	// description nvrhi refuses (its validation layer returns no structure, after its error line) throws, as
	// CDevice::CreateBuffer does.
	nvrhi::rt::AccelStructHandle CreateAccelStruct (const nvrhi::rt::AccelStructDesc& Desc);
	// The 600-frame rule over model entries (decision 25): an entry undrawn for UndrawnModelFrames Updates releases its BLAS,
	// then its GPU use (the pool keeps the mesh's buffers, M9b decision 4), and goes. While the GpuGeometry pool is over
	// budget (assets::IsOverBudget, read when this runs, at the end of Update), the wait is none: an entry this Update did not
	// draw goes at once, one this Update drew never (M9b decision 7).
	void ReleaseUndrawnModels ();
	uint32 EnsureMaterial (assets::HAsset Material, bool& bOutChanged);
	// The material payload Material names now (its placeholder while it loads or failed), and the slot's ContentVersion;
	// null for a null, stale or dead handle.
	static const SMaterial* GetMaterialPayload (assets::HAsset Material, uint32* OutContentVersion = nullptr);
	// The id Material claims for TextureSlot (decision 32: its payload's field; null: none).
	static assets::SAssetId64 ResolveClaim (const SMaterial& Material, uint32 TextureSlot);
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
	static constexpr uint64 UndrawnModelFrames = 600u;
	// What a row write (or an epoch move) shows of Entry's claims: decision 28 at run time - one MIG002 per (texture, slot
	// space) whose published texture was built in another space - and in dev builds decision 18's referrer chain - once per
	// (texture, material, slot), the claiming material and slot of a Failed texture - its GPU writes failed, or its load
	// failed before the pool saw it (the pool's or the load's LOAD001 line names the texture; both answer the dev checker).
	void ReportClaims (const SMaterial& Material, assets::HAsset MaterialSlot, const SMaterialEntry& Entry);
	void WriteMaterialData (const SMaterial& Material, SMaterialEntry& Entry);
	// The four texture indices of Entry's row: the pool's SRVs of its claims' slots.
	void WriteTextureIndices (const SMaterialEntry& Entry, gpu::SMaterialData& Out) const;
	// The mean colour of a material's texture slot (white until published, and for no claim, decision 14); white without an entry.
	DirectX::XMFLOAT4 GetTextureAverage (assets::HAsset Material, uint32 TextureSlot) const;
	// WriteMaterialData's values but the four texture indices, which Out keeps (CheckMaterialEntries compares with them).
	static void WriteMaterialFactors (const SMaterial& Material, gpu::SMaterialData& Out);
	void UploadTable (CRenderContext& Context, rhi::SGpuBuffer& Buffer, const void* Data, uint64 Size, uint32 Stride, FStringView Name);
	// The flags BuildTlas passes to the TLAS's build call: the description's (DescriptionFlags) with AllowEmptyInstances ORed
	// in (M9b decision 17: an inactive instance, a model whose BLAS waits or failed, names no BLAS, which nvrhi's validation
	// layer refuses without it). One function, so the hardware test's TLAS (GpuGeometryPoolGpuTest) builds with the very flags.
	static nvrhi::rt::AccelStructBuildFlags TlasBuildCallFlags (nvrhi::rt::AccelStructBuildFlags DescriptionFlags);
	void BuildTlas (CRenderContext& Context);
	void BakeSky (CRenderContext& Context);
	void BakeEnergyLut (CRenderContext& Context);
	void BuildLightTables (CRenderContext& Context);
	void UpdateRasterLighting ();

	rhi::CDevice* Device = nullptr;
	rhi::CLiveNvrhiObjects* LiveObjects = nullptr;
	rhi::CPipelineLibrary* Pipelines = nullptr;
	// The GpuTextures pool (M8 decision 5), which replaced CTextureManager, and the GpuGeometry pool (M9a decision 24):
	// registered, attached and installed by CRenderer::AttachAssets, geometry after textures.
	CGpuTexturePool Textures;
	CGpuGeometryPool Geometry;
	// SetAssets': the asset manager claims go through; null while none is attached.
	assets::CAssetManager* Assets = nullptr;
	// SetResidencyTick's: empty while no streamable manager is attached to the renderer.
	TUniqueFunction<void (CRenderContext&)> ResidencyTick;
	// The (texture, slot space) pairs MIG002 named (decision 28).
	std::unordered_set<uint64> SpaceMismatchLogged;
	std::unordered_set<uint64> FailedClaimLogged;   // dev: the (texture, material, slot) referrer lines logged

	// Frame description.
	std::vector<SSceneInstance> FrameInstances;
	std::vector<gpu::SLightData> FrameLights;
	std::vector<gpu::SPortalData> FramePortals;
	SSceneSky FrameSky;

	// Persistent GPU data.
	std::unordered_map<assets::HAsset, SModelEntry, SAssetHash, SAssetKeyEqual> Models;
	std::unordered_map<assets::HAsset, SMaterialEntry, SAssetHash, SAssetKeyEqual> MaterialEntries;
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
	bool bDeferredBlasLanded = false;       // HasDeferredBlasLanded, set by the Update in progress (ServeBlases)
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
