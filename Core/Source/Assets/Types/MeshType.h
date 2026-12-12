#pragma once

#include <DirectXMath.h>

#include "Asserts.h"
#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Runtime/AssetHandle.h"
#include "Assets/Runtime/AssetSpan.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Types/MeshTypes.h"
#include "Containers/String.h"
#include "Graphics/Render/GraphicsCoreTypes.h"


/**
 * frt.Mesh at run time (AssetManager-Design §6.2, §8.5, §8.7, §8.9, §9.1; M9a decisions 22-26, 33, 36, 37; pieces S0b, R9a
 * and R9b): the asset type that loads a cooked mesh, and the GPU pool it hands the mesh's streams to.
 *
 * The mesh asset type (GetMeshAssetType; frt.Mesh's SAssetTypeInfo::Runtime from R9b, Assets/CoreAssetTypes.cpp): Decode
 * (worker) validates the cooked Header (Assets/Types/MeshTypes.h) and passes the stream blocks through; Finalize (main
 * thread) makes the graphics::SMesh payload, whose streams are TAssetSpans adopting those blocks (no copy, decision 3),
 * and, with a pool installed, admits them to it under SFinalizeContext::Owner with its IssueOrder (IGeometryPool::Admit:
 * no GPU object yet, decision 25); with none (the Headless hosts, decision 37) it is CPU-only. Unload tells the installed
 * pool (Remove; nothing for a swap's old payload; CancelReplacement for a reload's shadow, decision 33). Its placeholders
 * are an empty mesh, Loading and Failed alike (decision 36). Until R9b its Decode and Finalize refuse ("arrives with R9b")
 * and nothing registers it.
 *
 * The pool (decisions 23-26): the renderer's CGpuGeometryPool (Graphics/Render/Scene/GpuGeometryPool.h) implements
 * IGeometryPool, which is all asset code, the asset stage's exit lines and the Loaded assets window see of it. Residency on
 * the GPU is driven by GPU uses at first draw (the GPU scene's AddGpuUse, a counted use of an already loaded mesh), not by
 * Admit: an admitted mesh nobody draws has no buffer. The renderer installs the pool at CRenderer::AttachAssets, after
 * the GpuTextures pool, and removes it at detach (SetGeometryPool); Headless hosts install none. Eviction and admission
 * are the streamable manager's (M8 decision 49). IResidencyPool and IGeometryPool are implemented and called by Core only
 * and are not module ABI (decision 7): a game asset type's GetPool() answers null. Main thread only (§8.8): every member,
 * and the installed pointer.
 */
namespace frt::assets
{
class IAssetType;

// The mesh asset type: frt.Mesh's loader, a stateless singleton (R9b's; until then its Decode and Finalize refuse).
[[nodiscard]] FRT_CORE_API const IAssetType& GetMeshAssetType () noexcept;

/**
 * What a mesh's Finalize admits (decisions 22, 25, 33): its streams and section table as TAssetSpans over the blocks its load
 * decoded, which the pool copies (one reference each) and keeps while it writes from them and while that version is
 * published - so a published version's sections and CPU streams stay alive until its buffers are released, whatever the
 * payload does meanwhile. The vertex count is Vertices.size(), the index count Indices.size(); RtVertices holds
 * Vertices.size() x SRtVertexBytes bytes (empty for a mesh without an RT stream, which the pool never draws in RT). An
 * empty mesh (no vertex or no index) is admitted and never written (decision 25).
 */
struct SGeometryStreams
{
	TAssetSpan<graphics::SVertex> Vertices;
	TAssetSpan<uint32> Indices;
	TAssetSpan<uint8> RtVertices;
	TAssetSpan<graphics::SMeshSection> Sections;
	DirectX::XMFLOAT3 BoundsMin = { 0.0f, 0.0f, 0.0f };
	DirectX::XMFLOAT3 BoundsMax = { 0.0f, 0.0f, 0.0f };
	bool bTransient = false;   // a transient mesh (FromMesh, decision 34): the geometry line counts it apart
	bool bHasRtStream = false; // SMesh::Flags' MeshFlagHasRtStream, set by the mesh type at Admit: the mesh has an RT stream,
	                           // which the pool writes and builds BLASes from. The pool keeps it per version and its RT code
	                           // reads it, never RtVertices.empty(), which M12's file-source writes may leave empty (M9b
	                           // decision 18)
	FStringView DebugName;     // the mesh's mount path or transient name: valid during Admit only (the pool copies it)
};

// One mesh's state in the pool (the Loaded assets window, tests), by its owner slot.
struct SGeometryPoolSlotState
{
	bool bAdmitted = false;           // the pool holds its CPU streams (Admit to Remove)
	uint32 Uses = 0u;                 // GPU uses now (AddGpuUse less RemoveGpuUse)
	bool bQueued = false;             // used, its buffers not yet written (a replacement's too)
	bool bPublished = false;          // its buffers visible to the GPU scene (GetBuffers answers)
	bool bFailed = false;             // its writes failed or were refused: its uses draw nothing until a replacement publishes
	uint32 PublishedContentVersion = 0u;   // the slot's ContentVersion its published buffers were written from: their payload's,
	                                       // which a newer payload that failed to upload leaves behind the slot's (G3-5)
	uint64 Bytes = 0u;                // the GpuGeometry charge while published: each buffer's size rounded up to GpuBufferPlacementAlignment,
	                                  // also the slot's GpuGeometry column (SlotTable.h), which the Loaded assets window adds up (G4-7)
	uint32 IndexSrv = ~0u;            // the published buffers' raw SRVs' bindless indices (~0u: none)
	uint32 RtVertexSrv = ~0u;
	bool bKept = false;               // published at zero GPU uses: still charged, its buffers kept until the pool's LRU releases
	                                  // them under budget pressure or a new use re-uses them with no write (M9b decision 4)
	uint64 KeptTick = 0u;             // while kept: the pool's TickSerial at the RemoveGpuUse that dropped its last use, the
	                                  // LRU's last-used key (EvictionOrder.h, M9b decision 5); 0 when not kept
};

/**
 * The pool's figures (decision 44's exit line, extended by M9b decision 34: "[assets] geometry: used <c> (cooked <k>,
 * transient <t>), published <p>, replaced <r>, released <l> (lru <lr>), kept <kb> MiB, uploaded <u> MiB, wait <w> ms total,
 * <wm> ms max, blas built <b> (cooked <bk>, deferred <bd>), compacted <cp>, blas <bb> MiB, ... heaps <h> (<hb> MiB
 * placed)"; the Loaded assets window). Counts since the pool was attached unless marked now.
 */
struct SGeometryPoolStats
{
	uint32 Used = 0u;                 // distinct meshes given a GPU use
	uint32 UsedCooked = 0u;
	uint32 UsedTransient = 0u;
	uint32 BuffersCreated = 0u;
	uint64 UploadedBytes = 0u;        // bytes written to buffers
	uint32 UploadsCooked = 0u;        // writes of cooked meshes' buffers, re-uploads included (decision 44's reload line; S1-54)
	uint32 Published = 0u;            // distinct meshes published (a replacement's publication counts in Replaced)
	uint32 Replaced = 0u;             // replacements published (decision 33)
	uint32 Released = 0u;             // buffer sets released (the LRU's, LruReleases; Remove; a replaced version; a kept version a
	                                  // replacement's Admit made stale, M9b decision 8)
	uint32 Failed = 0u;               // meshes whose writes failed or were refused
	uint32 BlasBuilt = 0u;            // BLAS builds
	uint32 BlasBuiltCooked = 0u;      // of them, of cooked meshes
	uint32 Compacted = 0u;            // BLAS compactions
	uint64 BlasBytes = 0u;            // now: the BLASes' allocated (or compacted) bytes, measured; in no slot's charge (decision 30)
	uint32 Heaps = 0u;                // now: the pool's placement heaps (its CGpuHeapAllocator's)
	uint64 PlacedBytes = 0u;          // now: bytes its buffers take in those heaps
	uint32 ReportTimeouts = 0u;       // batches not reported within decision 26's 30 s (each logged once)
	double WaitMsTotal = 0.0;         // the main thread's time blocked waiting for geometry batches (decision 26)
	double WaitMsMax = 0.0;
	uint32 ResidentCount = 0u;        // now: meshes with published buffers
	uint64 ResidentBytes = 0u;        // now: their GpuGeometry charge
	uint32 PendingCount = 0u;         // now: used meshes not yet published
	uint32 LruReleases = 0u;          // of Released, the kept buffer sets the pool's LRU released under budget pressure (M9b
	                                  // decision 5): the exit line's "lru"
	uint64 KeptBytes = 0u;            // now: the GpuGeometry charge of the published versions at zero GPU uses, kept until the
	                                  // LRU releases them (M9b decision 4): the exit line's "kept"
	uint32 BlasDeferred = 0u;         // of BlasBuilt, the builds that waited in the BLAS queue at least one Update past the one
	                                  // that queued them (BlasBuildsPerFrame, M9b decision 16): the exit line's "deferred"
	uint32 BlasQueued = 0u;           // now: BLAS records in the queue that serving would build (the Loaded assets window; M9b decision 16)
};

/**
 * The GpuGeometry pool as asset code sees it (decisions 23, 25). Admit, Remove and CancelReplacement come from the mesh
 * type's Finalize and Unload (main thread, inside a Pump or a wait round); the pool's ticks come from the manager
 * (IResidencyPool); the GPU uses come from the GPU scene, which holds the concrete pool (CGpuGeometryPool::AddGpuUse).
 */
class IGeometryPool : public IResidencyPool
{
public:
	/**
	 * Owner's mesh is loaded: Streams its CPU data, which the pool keeps (Streams' blocks, one reference each) and writes from
	 * at its next GPU tick once a GPU use asks for it. Order is the load's issue order. Admit of an Owner the pool holds is a
	 * replacement (decision 33): the old version stays published until the new one is written and published.
	 */
	virtual void Admit (HAsset Owner, SIssueOrder Order, const SGeometryStreams& Streams) = 0;
	// Owner's slot unloads: its buffers are released whatever its uses (after any write in flight reported), its BLASes with
	// them; its charge drops now.
	virtual void Remove (HAsset Owner) = 0;
	// A reload's shadow is unloaded unswapped (decision 33): Owner's pending replacement is dropped; the published version is
	// untouched.
	virtual void CancelReplacement (HAsset Owner) = 0;
	[[nodiscard]] virtual SGeometryPoolSlotState GetSlotState (HAsset Owner) const = 0;
	[[nodiscard]] virtual SGeometryPoolStats GetStats () const = 0;
};

/**
 * The pool the mesh type hands meshes to: the renderer installs its own at AttachAssets and removes it at detach; a test
 * installs its own through CScopedGeometryPool. Null: none (the mesh type is CPU-only). Main thread.
 */
FRT_CORE_API void SetGeometryPool (IGeometryPool* Pool) noexcept;
[[nodiscard]] FRT_CORE_API IGeometryPool* GetInstalledGeometryPool () noexcept;

/**
 * A test's pool, installed for the scope's life (decision 57): the constructor installs Pool, the destructor puts back what
 * was installed before. Core-Test's main fails a test that leaves a pool installed. Main thread.
 */
class CScopedGeometryPool
{
public:
	explicit CScopedGeometryPool (IGeometryPool& Pool)
		: Installed(&Pool)
		, Previous(GetInstalledGeometryPool())
	{
		SetGeometryPool(Installed);
	}

	~CScopedGeometryPool ()
	{
		frt_assert(GetInstalledGeometryPool() == Installed);
		SetGeometryPool(Previous);
	}

	CScopedGeometryPool (const CScopedGeometryPool&) = delete;
	CScopedGeometryPool& operator= (const CScopedGeometryPool&) = delete;

private:
	IGeometryPool* Installed = nullptr;
	IGeometryPool* Previous = nullptr;
};
}
