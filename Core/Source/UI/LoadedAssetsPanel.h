#pragma once

#include <memory>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Runtime/AssetHandle.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Containers/String.h"


namespace frt::reflect
{
class IReflectedAccess;
}


/**
 * The Loaded assets window (AssetManager-Design §8.11, M6 decision 29; piece N6; M7 decision 27, piece V7): the
 * streamable manager's debug view, opened from the debug tools (UI/DebugTools.h), so the Launcher has it as well as the
 * editor (whose registry "Assets" panel keeps its name). It shows
 * - the manager's stats: slots per state, requests, reads and bytes in flight, the decode queue, CpuData resident and
 *   budget, the soft cache, evictions, admission waits, the serial LoadNow count and SyncLoadsInGameplay with the first
 *   location of each such load;
 * - the load sets that hold slots, with their slots' resident bytes;
 * - a virtualized list of every live slot (debug name, asset type and reflected type, state, the three counts, the bytes
 *   its pools charge, ContentVersion, first requester), filtered and sorted, of which only the visible rows are formatted;
 * - ExplainResidency of the selected slot, Retry on a Failed one (IBuildProvider::Retry, decision 54, then a request
 *   waited for inside a loading phase), "Dump loaded" to the log;
 * - where editor data is compiled (FRT_WITH_EDITOR_DATA), the selected payload drawn read-only through
 *   reflect::CTypedInstanceAccess and ui::DrawReflectedObject: a data asset's instance, a table's selected row, a raw
 *   file's size, and (M7) a material slot's entry in the installed material bridge - a copy of its decoded
 *   SMaterialData, with a note naming the live SMaterial's Version and address, the leaves its present mask decides
 *   and where the other fields come from (the first caller's default, or SMaterial's). The view also rebuilds when the
 *   live Version or the installed bridge changes, so a late default's re-apply shows. (M8, piece V8) A texture slot's
 *   payload, graphics::STexture (size, mips, colour space, format, mean colour, tight and footprint bytes), with the
 *   installed GpuTextures pool's state for it (assets::ITexturePool::GetSlotState: queued, written, published, failed, the
 *   SRV, the bytes it charges), rebuilt when that state changes too. References in a payload are shown as the catalog
 *   names their targets. (M9a, piece V9; decisions 3, 4, 21-25, 33) A mesh slot's payload, graphics::SMesh (its counts,
 *   sections, bounds, vertex and RT layouts, whether it has an RT stream, its CPU bytes), with the installed GpuGeometry
 *   pool's state for it (assets::IGeometryPool::GetSlotState: admitted, GPU uses, queued, published and the ContentVersion
 *   its buffers were written from, failed, the GPU bytes it charges, the raw SRVs); a model slot's, graphics::SRenderModel:
 *   its mesh and its materials, each a link to its slot (GetPayloadLinks: the window draws them as buttons that select it);
 *   a material slot's v10 view, its payload's fields with each texture's id and mount path (links too) and the leaves the
 *   payload holds away from SMaterial's defaults - the cooked present mask itself is not kept past Decode;
 * - the installed GpuTextures and GpuGeometry pools' figures beside the manager's stats (M8: published, pending, staging,
 *   charged; M9a: meshes used, published and pending, their GPU bytes, BLASes, the main thread's geometry wait), and the
 *   CpuData pool's charge of every slot beside its resident bytes (M9a decision 23: a texture's or a mesh's CPU copy is
 *   charged too, though only the CpuData pool's own slots count against its budget).
 *
 * CLoadedAssetsModel is the window without ImGui (what Core-Test checks: the rows it would draw); CLoadedAssetsPanel draws
 * it (ImGui builds; Headless builds declare Draw and define nothing). Both read the streamable manager the caller passes -
 * the debug tools pass the process's current one (the asset stage's), none before a stage exists - and hold no request
 * or ref of it across frames, only its link (Assets/Runtime/LoadPipeline.h: the token its decode completions hold, cleared
 * when it goes), through which every call reaches it while it runs. So a host may end its asset stage, or replace it,
 * whether the window is open, closed or collapsed: a manager that went is never read again, and nothing read from one
 * (a selection, a payload view) carries over to the next, even one made at the same address. Main thread.
 */
namespace frt::ui
{
// A slot's line in the list: what DescribeRow formats for a row the list shows.
struct SLoadedAssetRow
{
	assets::HAsset Slot;
	assets::SAssetId64 Id;
	FString Name;               // the catalog's debug name ("Blank.SceneData:BlankScene", a mount path, the id in hex)
	FString AssetType;          // the asset type's name ("frt.DataAsset"); "?" when the manager's registry has none
	FString Type;               // the reflected type's name ("Blank.SceneData"); empty when the slot has none
	assets::EAssetState State = assets::EAssetState::Registered;
	uint32 PublicRefs = 0u;
	uint32 PrivateRefs = 0u;
	uint32 Pins = 0u;
	uint64 Bytes = 0u;          // what its residency pools charge it (the slot table's ResidentBytes columns, summed)
	uint32 ContentVersion = 0u;
	FString FirstRequester;     // "file:line"; empty when none was recorded (a dependency, Release)
	FString Error;              // a Failed slot's error text
	bool bReload = false;       // a hidden slot loading a resident asset's new data (decision 37)
};

// A load set that holds slots, as the slot table lists it on them.
struct SLoadedAssetSet
{
	FString Name;               // the set's name ("Global", "World:Sponza"); "set <tag>" when it is gone
	uint32 Tag = 0u;
	uint32 Slots = 0u;
	uint64 ResidentBytes = 0u;  // its slots' CPU charges (the CpuData column, every slot's since M9a decision 23: CLoadSet::GetResidentBytes)
};

// Another slot the selected payload names (M9a, piece V9): a model's mesh and materials (by the payload's handles: a transient's
// slot no id lookup finds), a material's textures (by id) - what the window draws as a button that selects it. Slot is invalid
// when no live slot has it (a texture never claimed, a handle's slot that went).
struct SLoadedAssetLink
{
	FString Role;               // "mesh", "material 0", "albedo.texture"
	assets::HAsset Slot;
	assets::SAssetId64 Id;
	FString Name;               // the catalog's debug name of its id
	assets::EAssetState State = assets::EAssetState::Registered;
};

// One field of the selected payload as the window shows it: its path and its value as one line (ui::FormatReflectedValue).
struct SLoadedAssetField
{
	FString Path;
	FString Value;
};

// The list's order (the window's sortable columns).
enum class ELoadedAssetsSort : uint8
{
	Slot,    // slot index (the table's order)
	Name,
	State,
	Bytes,
};

class FRT_CORE_API CLoadedAssetsModel
{
public:
	CLoadedAssetsModel ();
	~CLoadedAssetsModel ();

	CLoadedAssetsModel (const CLoadedAssetsModel&) = delete;
	CLoadedAssetsModel& operator= (const CLoadedAssetsModel&) = delete;

	/**
	 * Reads Manager now: its stats, the load sets, the sync-load locations and the list of live slots that pass the
	 * filter, in the chosen order (only the sort column's values are computed for every slot); drops a selection whose
	 * slot is gone and rebuilds the payload view when the selection's payload changed. A manager other than the last
	 * Refresh's (told apart by its link, not its address) starts from nothing: the selection goes too. Main thread,
	 * outside the manager's Pump.
	 */
	void Refresh (assets::CStreamableManager& Manager);
	// Forgets the manager and everything read from it (the window's state when no manager runs).
	void Clear ();
	// The last Refresh's manager still runs. Every call below that reads the manager reads nothing once it went (an empty
	// row or text, no Retry), until a Refresh with the next one.
	[[nodiscard]] bool HasManager () const noexcept;

	// Text: a case-insensitive part of the debug name (empty: every slot); bFailedOnly: Failed slots only. Applies at the
	// next Refresh.
	void SetFilter (FStringView Text, bool bFailedOnly);
	void SetSort (ELoadedAssetsSort Sort, bool bDescending);

	[[nodiscard]] const assets::SStreamingStats& GetStats () const noexcept;
	// Every slot's CPU charge (CCpuDataPool::GetChargedBytes, M9a decision 23), beside the stats' CpuDataResidentBytes (the CpuData
	// pool's own slots, what its budget acts on).
	[[nodiscard]] uint64 GetCpuDataChargedBytes () const noexcept;
	[[nodiscard]] std::span<const SLoadedAssetSet> GetSets () const noexcept;
	// The "file:line" of each synchronous load counted outside a loading phase, sorted.
	[[nodiscard]] std::span<const FString> GetSyncLoadLocations () const noexcept;
	// Live slots in the manager's table, and how many of them the filter lets through.
	[[nodiscard]] uint32 GetLiveCount () const noexcept;
	[[nodiscard]] uint32 GetRowCount () const noexcept;
	[[nodiscard]] assets::HAsset GetRowSlot (uint32 Index) const noexcept;
	// The Index-th row, formatted now (the list formats only the rows it shows). Index < GetRowCount().
	[[nodiscard]] SLoadedAssetRow DescribeRow (uint32 Index) const;
	// The same for any live slot of the last Refresh's manager; an empty row (invalid Slot) for a stale one.
	[[nodiscard]] SLoadedAssetRow DescribeSlot (assets::HAsset Slot) const;

	// ---- The selection ----
	void Select (assets::HAsset Slot);
	[[nodiscard]] assets::HAsset GetSelection () const noexcept;
	// CStreamableManager::ExplainResidency of the selection; empty when none.
	[[nodiscard]] FString ExplainSelection () const;
	// A table's row the payload view shows (clamped to its rows at the next Refresh).
	void SelectRow (uint32 Row);
	[[nodiscard]] uint32 GetSelectedRow () const noexcept;

	// ---- Actions ----
	// Slot is Failed because its build failed, and the manager has a build provider (dev hosts): what a Retry can load
	// again. A read, decode or finalize failure loads again only after its asset changes, by itself.
	[[nodiscard]] bool CanRetry (assets::HAsset Slot) const;
	/**
	 * Decision 54's Retry: IBuildProvider::Retry(the slot's id), then one High request of it, waited for (at most
	 * TimeoutSeconds) inside a loading phase - so the window holds nothing afterwards and the wait is no gameplay sync
	 * load - and released: a slot nothing else holds drops to the soft cache. Returns the slot's state after it. When the
	 * wait times out the request is cancelled instead: a slot something else holds keeps loading (a loading state is
	 * returned), and the load of one nothing else holds stops and its slot goes (Registered is returned, as for a slot
	 * that is gone). A slot CanRetry refuses is left alone (its state is returned).
	 */
	assets::EAssetState Retry (assets::HAsset Slot, double TimeoutSeconds = 10.0);
	// CStreamableManager::DumpLoaded, logged at Info under the assets category and returned.
	FString DumpLoaded () const;

	// ---- The payload view (FRT_WITH_EDITOR_DATA; elsewhere every call answers none) ----
	// The selection's payload as a read-only accessor: a data asset's instance, a table's selected row or a material's
	// decoded data (a copy of its bridge entry's, M7); null otherwise.
	[[nodiscard]] reflect::IReflectedAccess* GetPayloadAccess () const noexcept;
	// What the payload view says above the fields: "placeholder (Loading)", "row 2 of 5: Rifle", "4096 bytes",
	// "frt.Material: live version 3 at 0x...; decides albedo.texture, roughness; the other fields are the first caller's
	// default", or why there is no view.
	[[nodiscard]] FStringView GetPayloadNote () const noexcept;
	// The payload's top-level fields as one line each (what the view draws, flattened): false when there is no accessor.
	bool DescribePayload (std::vector<SLoadedAssetField>& Out) const;
	// The other slots the selection's payload names (a model's mesh and materials, a material's textures), read with the view.
	[[nodiscard]] std::span<const SLoadedAssetLink> GetPayloadLinks () const noexcept;

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};

class FRT_CORE_API CLoadedAssetsPanel
{
public:
	// The window's name: saved ImGui layouts find it by it.
	static constexpr const char* Name = "Loaded assets";

	CLoadedAssetsPanel ();
	~CLoadedAssetsPanel ();

	CLoadedAssetsPanel (const CLoadedAssetsPanel&) = delete;
	CLoadedAssetsPanel& operator= (const CLoadedAssetsPanel&) = delete;

	// The process's current streamable manager (the asset stage's), or null before a stage exists and after it ends: what
	// the debug tools draw the window over.
	[[nodiscard]] static assets::CStreamableManager* GetCurrentManager () noexcept;

	// The window, while *bOpen (its close button clears it): refreshed from Manager every frame it is drawn, or a line
	// saying no streamable manager runs when Manager is null. ImGui builds only, inside an ImGui frame.
	void Draw (assets::CStreamableManager* Manager, bool* bOpen);

	[[nodiscard]] CLoadedAssetsModel& GetModel () noexcept { return Model; }

private:
	CLoadedAssetsModel Model;
	FString FilterText;
	bool bFailedOnly = false;
	FString LastAction;   // what the last Retry or Dump did, shown under the buttons
};

// "Ready", "WaitingDeps", ...: the state's name as the window and the manager's logs spell it.
[[nodiscard]] FRT_CORE_API FStringLiteral GetAssetStateName (assets::EAssetState State) noexcept;
}
