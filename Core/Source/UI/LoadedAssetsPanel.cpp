#include "UI/LoadedAssetsPanel.h"

#include <algorithm>
#include <cstring>
#include <optional>
#include <unordered_map>
#include <utility>

#include "Asserts.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRef.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/Runtime/BuildProvider.h"
#include "Assets/Runtime/CpuDataPool.h"
#include "Assets/Runtime/LoadPipeline.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Types/DataTable.h"
#include "Assets/Types/MaterialType.h"
#include "Assets/Types/RawType.h"
#include "Assets/Types/TextureType.h"
#include "Graphics/Render/MaterialData.h"
#include "Graphics/Render/TextureAsset.h"
#include "Log/Log.h"
#include "Reflect/ReflectedAccess.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeDesc.h"
#include "Reflect/TypeRegistry.h"
#include "UI/ReflectedObjectWidgets.h"


// The Loaded assets window (LoadedAssetsPanel.h; M6 decision 29, piece N6). The model reads the manager's insides
// (Assets/Runtime/LoadPipeline.h: its slot table, catalog, asset-type registry, build provider and sync-load locations)
// the way the manager's own DumpLoaded does, on the main thread, and keeps nothing of them past the call but slot handles,
// which a later Refresh checks against the table before it uses them, and the manager's link, through which every call
// reaches the manager only while it runs.
//
// A material slot (frt.Material, M7 decision 27; piece V7) has no data payload to draw: its payload is the live
// graphics::SMaterial the bridge keeps (Assets/Types/MaterialType.h). The view shows the installed bridge's entry for it
// instead - a copy of the decoded SMaterialData drawn through CTypedInstanceAccess, the present mask as the decided leaves'
// key paths (MaterialLeafPaths), the live object's Version and address - and is rebuilt when the live Version or the
// installed bridge changes, not only the slot's ContentVersion (a default registered after the first Finalize re-applies
// without a new payload, decision 4). The copy keeps nothing of the bridge past the call.
//
// A texture slot (frt.Texture, M8; piece V8) shows its payload - graphics::STexture: size, mips, colour space, format, mean
// colour, tight and footprint bytes - and, in the note's second line, the installed GpuTextures pool's state for it through
// assets::ITexturePool::GetSlotState (queued, written, published, the SRV, the bytes the pool charges it), the only way code
// outside the renderer reaches the pool. A reload's shadow asks for its owner's entry (LoadPipeline.h's OwnerOf: the pool
// admits a shadow's texture as its owner's replacement, decision 19), and shows the payload its load finalized, which waits
// there for the swap while its slot serves the placeholder. The bytes are the pool's charge for the slot
// (Admit to Remove, a pending replacement's included; CGpuTexturePool::GetResidentBytes sums them), not the published-only
// STexturePoolStats::ResidentBytes; the window's stats show both. The view is rebuilt when the pool's state for the slot or
// the installed pool changes, not only the slot's payload or state: a texture is Ready (CPU-finalized) long before it
// publishes. A texture whose GPU writes failed (decision 18) stays Ready and keeps a pool entry with nothing queued,
// written, published or charged: the line says failed and names the dev checker's SRV once the pool has made it, and before
// that names both a failure and no entry, which GetSlotState cannot tell apart.
namespace frt::ui
{
using assets::CSlotTable;
using assets::CStreamableManager;
using assets::EAssetState;
using assets::ESlotCount;
using assets::HAsset;
using assets::SAssetId64;

FStringLiteral GetAssetStateName (EAssetState State) noexcept
{
	switch (State)
	{
		case EAssetState::Registered: return "Registered";
		case EAssetState::Queued: return "Queued";
		case EAssetState::Building: return "Building";
		case EAssetState::Reading: return "Reading";
		case EAssetState::Decoding: return "Decoding";
		case EAssetState::WaitingDeps: return "WaitingDeps";
		case EAssetState::Finalizing: return "Finalizing";
		case EAssetState::Ready: return "Ready";
		case EAssetState::Cached: return "Cached";
		case EAssetState::Failed: return "Failed";
		case EAssetState::Unloading: return "Unloading";
		case EAssetState::Unbound: return "Unbound";
	}
	return "?";
}

namespace
{
constexpr FStringView DataAssetTypeName = "frt.DataAsset";
constexpr FStringView DataTableTypeName = "frt.DataTable";
constexpr FStringView MaterialTypeName = "frt.Material";
constexpr FStringView RawTypeName = "frt.Raw";

[[nodiscard]] bool IsResidentState (EAssetState State) noexcept
{
	return State == EAssetState::Ready || State == EAssetState::Cached;
}

// The bytes every residency pool charges the slot (CpuData, GpuTextures, GpuGeometry, Audio).
[[nodiscard]] uint64 GetChargedBytes (const CSlotTable& Table, HAsset Slot) noexcept
{
	uint64 bytes = 0u;
	for (uint32 pool = 0u; pool < assets::SlotPoolCount; ++pool)
	{
		bytes += Table.GetResidentBytes(Slot, pool);
	}
	return bytes;
}

[[nodiscard]] FString GetDebugName (const CStreamableManager::SImpl& Impl, SAssetId64 Id)
{
	FString name;
	Impl.Catalog.GetDebugName(Id, name);
	return name;
}

[[nodiscard]] FStringView GetAssetTypeName (const CStreamableManager::SImpl& Impl, HAsset Slot) noexcept
{
	const assets::EAssetTypeIndex assetType = Impl.Table.GetAssetType(Slot);
	return Impl.Types.IsValid(assetType) ? Impl.Types.Get(assetType).Name : FStringView("?");
}

#if FRT_WITH_EDITOR_DATA
// The installed material bridge's entry for Id when it holds a live object for it, else null (M7 decisions 3, 4). Main
// thread; valid until the bridge adds an entry.
[[nodiscard]] const assets::SMaterialBridgeEntry* FindLiveMaterialEntry (SAssetId64 Id)
{
	const assets::CMaterialBridge* const bridge = assets::GetInstalledMaterialBridge();
	const assets::SMaterialBridgeEntry* const entry = bridge != nullptr ? bridge->GetEntry(Id) : nullptr;
	return entry != nullptr && entry->Shared ? entry : nullptr;
}

// The live Version of Id's material (0 when the installed bridge has no live object for it): every recompute bumps it.
[[nodiscard]] uint32 GetLiveMaterialVersion (SAssetId64 Id)
{
	const assets::SMaterialBridgeEntry* const entry = FindLiveMaterialEntry(Id);
	return entry != nullptr ? entry->Shared.GetRawIgnoringLifetime()->Version : 0u;
}

// The key paths of the leaves a present mask decides, in leaf order ("albedo.texture, roughness"); "no field" for none.
[[nodiscard]] FString DescribeDecidedLeaves (uint64 Mask)
{
	FString text;
	for (uint32 leaf = 0u; leaf < graphics::MaterialLeafCount; ++leaf)
	{
		if ((Mask & graphics::GetMaterialLeafBit(static_cast<graphics::EMaterialLeaf>(leaf))) != 0u)
		{
			text.AppendFormat("{}{}", text.IsEmpty() ? "" : ", ", graphics::MaterialLeafPaths[leaf]);
		}
	}
	return text.IsEmpty() ? FString("no field") : text;
}

[[nodiscard]] bool IsTextureSlot (const CStreamableManager::SImpl& Impl, HAsset Slot) noexcept
{
	return GetAssetTypeName(Impl, Slot) == FStringView(assets::TextureTypeName);
}

// A resident texture slot's payload, else null (a placeholder, another type, a slot that went). A reload's shadow serves the
// placeholder from its slot and keeps its finalized payload in its load until the swap (LoadPipeline.h: bSwapReady): that one.
// Main thread.
[[nodiscard]] const graphics::STexture* FindTexturePayload (const CStreamableManager::SImpl& Impl, HAsset Slot) noexcept
{
	if (!Impl.Table.IsLive(Slot) || !IsResidentState(Impl.Table.GetState(Slot)) || !IsTextureSlot(Impl, Slot))
	{
		return nullptr;
	}
	if (const assets::SSlotLoad* const load = Impl.LoadOf(Slot); load != nullptr && load->ShadowOf.IsValid())
	{
		return load->bSwapReady ? static_cast<const graphics::STexture*>(load->Payload) : nullptr;
	}
	const void* const payload = Impl.Table.GetPayload(Slot);
	return payload != nullptr && payload != CSlotTable::GetUnboundSentinel() ? static_cast<const graphics::STexture*>(payload) : nullptr;
}

[[nodiscard]] FStringView GetTextureFormatName (assets::ETextureFormat Format) noexcept
{
	switch (Format)
	{
		case assets::ETextureFormat::Rgba8Unorm: return "Rgba8Unorm";
	}
	return "?";
}

[[nodiscard]] bool IsSameTextureState (const assets::STexturePoolSlotState& A, const assets::STexturePoolSlotState& B) noexcept
{
	return A.bQueued == B.bQueued && A.bWritten == B.bWritten && A.bPublished == B.bPublished && A.Srv == B.Srv && A.Bytes == B.Bytes;
}

// "256x128, 9 mip(s), Srgb, Rgba8Unorm, mean colour (0.004, 0.250, 0.500, 1.000); 174752 tight bytes, 196608 footprint bytes".
[[nodiscard]] FString DescribeTexturePayload (const graphics::STexture& Texture)
{
	return FString::Format("{}x{}, {} mip(s), {}, {}, mean colour ({:.3f}, {:.3f}, {:.3f}, {:.3f}); {} tight bytes, {} footprint bytes", Texture.Width,
		Texture.Height, Texture.MipCount, assets::GetTextureColorSpaceName(Texture.ColorSpace), GetTextureFormatName(Texture.Format), Texture.MeanColor[0],
		Texture.MeanColor[1], Texture.MeanColor[2], Texture.MeanColor[3], Texture.TightBytes, Texture.FootprintBytes);
}

// The pool's line: "GpuTextures: queued, written; no SRV; 196608 bytes charged", or why there is none. bAdmitted: the texture
// (its owner's, for a reload's shadow) finalized into the pool, whose Admit is Finalize's last step; else an empty state is no
// entry. A texture whose GPU writes failed or were refused (decision 18) keeps its entry with nothing queued, written,
// published or charged, and GetSlotState has no flag for it: the line reads it from the SRV, since the pool answers an
// unpublished owner texture with an SRV only when it failed, the generated checker's (CGpuTexturePool::GetSrv; the payload
// view exists only in dev builds, where the checker is made). Until the pool has made the checker (its next GPU tick after
// the first failure) a failed texture's state is the empty one, which is also an admitted texture's with no entry (a pool
// installed after its Finalize), so that line names both.
[[nodiscard]] FString DescribeTexturePoolState (const assets::ITexturePool* Pool, const assets::STexturePoolSlotState& State, bool bAdmitted)
{
	constexpr assets::STexturePoolSlotState empty {};
	if (Pool == nullptr)
	{
		return "GpuTextures: no GPU pool is installed in this host";
	}
	if (IsSameTextureState(State, empty))
	{
		if (!bAdmitted)
		{
			return "GpuTextures: no entry for it (the pool admits a texture when it finalizes)";
		}
		constexpr uint32 failureCode = FRT_WITH_DEV_TOOLS ? assets::Load001 : assets::Load003;   // the pool's failure line's code
		return FString::Format("GpuTextures: nothing queued, written, published or charged: its GPU writes failed ({} names it; its SRV is the "
			"checker's once the pool has made it), or the pool has no entry for it", FormatDiagnosticCode(failureCode));
	}
	const bool bFailed = !State.bPublished && State.Srv != empty.Srv;
	FString states;
	const auto add = [&states] (bool bSet, FStringView Name)
	{
		if (bSet)
		{
			states.AppendFormat("{}{}", states.IsEmpty() ? "" : ", ", Name);
		}
	};
	// Queued or written beside failed is a reload's replacement: the failed texture stays the owner's until it publishes.
	add(State.bQueued, "queued");
	add(State.bWritten, "written");
	add(State.bPublished, "published");
	add(bFailed, "failed");
	const FString srv = State.Srv == empty.Srv ? FString("no SRV")
		: bFailed ? FString::Format("the checker's SRV {}", State.Srv)
		: FString::Format("SRV {}", State.Srv);
	return FString::Format("GpuTextures: {}; {}; {} bytes charged", states.IsEmpty() ? FString("not queued, written or published") : states, srv,
		State.Bytes);
}
#endif

/**
 * Payload references as the window shows them (reflect::IReferenceText for CTypedInstanceAccess): the target's debug name
 * as the path, and its identity - the slot table's when the target has a slot, else one made from the 64-bit id, for
 * display only (the accessor is read-only, so it is never written back). A row of a resident table is named by its key.
 * Main thread, while the manager it is bound to runs.
 */
class CPayloadReferenceText final : public reflect::IReferenceText
{
public:
	void Bind (const CStreamableManager::SImpl* InImpl) noexcept { Impl = InImpl; }

	bool AssetToText (SAssetId64 Id, assets::SArchiveRef& Out) const override
	{
		if (Impl == nullptr || !Id.IsValid())
		{
			return false;
		}
		Out = assets::SArchiveRef {};
		Out.Id = IdentityOf(Id);
		Impl->Catalog.GetDebugName(Id, Out.Path);
		return true;
	}

	bool RowToText (const assets::SRowKey& Row, assets::SArchiveRef& Out) const override
	{
		if (Impl == nullptr || Row.IsNull())
		{
			return false;
		}
		Out = assets::SArchiveRef {};
		Out.Id = IdentityOf(Row.Table);
		Impl->Catalog.GetDebugName(Row.Table, Out.Path);
		Out.Row = RowKeyOf(Row);
		return true;
	}

private:
	[[nodiscard]] assets::SAssetId IdentityOf (SAssetId64 Id) const
	{
		const HAsset slot = Impl->Table.Find(Id);
		if (Impl->Table.IsLive(slot))
		{
			const assets::SAssetId id = Impl->Table.GetAssetId(slot);
			if (id.IsValid())
			{
				return id;
			}
		}
		assets::SAssetId made;
		std::memcpy(made.Guid.Bytes, &Id.Value, sizeof(Id.Value));
		made.Guid.Bytes[assets::SGuid::Size - 1u] = 0x6Eu;   // never all zero: a null reference reads as one
		return made;
	}

	[[nodiscard]] FString RowKeyOf (const assets::SRowKey& Row) const
	{
		const HAsset table = Impl->Table.Find(Row.Table);
		if (Impl->Table.IsLive(table) && IsResidentState(Impl->Table.GetState(table)) && GetAssetTypeName(*Impl, table) == DataTableTypeName)
		{
			if (const auto* payload = static_cast<const assets::CDataTable*>(Impl->Table.GetPayload(table)))
			{
				const auto* row = static_cast<const uint8*>(payload->FindByRowRef(Row.RowId));
				const auto* rows = static_cast<const uint8*>(payload->GetRowData());
				if (row != nullptr && rows != nullptr && payload->GetRowStride() != 0u)
				{
					return FString(payload->GetKey(static_cast<uint32>((row - rows) / payload->GetRowStride())));
				}
			}
		}
		return FString::Format("#{:016x}", Row.RowId);
	}

	const CStreamableManager::SImpl* Impl = nullptr;
};
}


struct CLoadedAssetsModel::SImpl
{
	// The manager the last Refresh read, and its link (LoadPipeline.h: what its decode completions hold, cleared when the
	// manager goes). Every call reaches the manager only while the link still names it, so neither a manager that went nor
	// one made since at the same address (it has a link of its own) is reached through the pointer.
	CStreamableManager* Manager = nullptr;
	std::shared_ptr<assets::SManagerLink> Link;
	assets::SStreamingStats Stats;
	std::vector<SLoadedAssetSet> Sets;
	std::vector<FString> SyncLoads;
	std::vector<HAsset> Rows;
	uint32 LiveCount = 0u;

	FString Filter;
	bool bFailedOnly = false;
	ELoadedAssetsSort Sort = ELoadedAssetsSort::Slot;
	bool bDescending = false;

	HAsset Selection;
	uint32 SelectedRow = 0u;

	// The payload view, rebuilt when what it was built from changes (FRT_WITH_EDITOR_DATA).
	CPayloadReferenceText References;
#if FRT_WITH_EDITOR_DATA
	std::optional<reflect::CTypedInstanceAccess> Access;
	// A material slot's view: the bridge entry's decoded data, copied (Access reads it while the view lasts).
	graphics::SMaterialData MaterialData;
#endif
	FString PayloadNote;
	HAsset ViewSlot;
	const void* ViewPayload = nullptr;
	uint32 ViewVersion = 0u;
	uint32 ViewRow = ~0u;
	EAssetState ViewState = EAssetState::Registered;
	// A material slot's view also follows the live object's Version and the installed bridge (0 for any other slot).
	uint32 ViewMaterialVersion = 0u;
	uint64 ViewBridgeInstalls = 0u;
	// A texture slot's view also follows the installed pool and its state for the slot's owner (null and empty for any other).
	const assets::ITexturePool* ViewTexturePool = nullptr;
	assets::STexturePoolSlotState ViewTextureState;
	const graphics::STexture* ViewTexturePayload = nullptr;   // a shadow's comes from its load, not its slot (FindTexturePayload)
	bool bViewBuilt = false;

	// The last Refresh's manager while it runs, else null.
	[[nodiscard]] CStreamableManager::SImpl* GetManagerImpl () const noexcept
	{
		return Link != nullptr ? Link->Impl : nullptr;
	}
	[[nodiscard]] CStreamableManager* GetManager () const noexcept
	{
		return GetManagerImpl() != nullptr ? Manager : nullptr;
	}

	void ResetView ()
	{
#if FRT_WITH_EDITOR_DATA
		Access.reset();
#endif
		PayloadNote.Clear();
		ViewSlot = HAsset {};
		ViewPayload = nullptr;
		ViewVersion = 0u;
		ViewRow = ~0u;
		ViewState = EAssetState::Registered;
		ViewMaterialVersion = 0u;
		ViewBridgeInstalls = 0u;
		ViewTexturePool = nullptr;
		ViewTextureState = assets::STexturePoolSlotState {};
		ViewTexturePayload = nullptr;
		bViewBuilt = false;
	}

	void UpdatePayloadView (const CStreamableManager::SImpl& Impl);
#if FRT_WITH_EDITOR_DATA
	void UpdateMaterialView (const CStreamableManager::SImpl& Impl, EAssetState State, const reflect::SWalkOptions& Options);
	void UpdateTextureView (const CStreamableManager::SImpl& Impl, EAssetState State);
#endif
};

void CLoadedAssetsModel::SImpl::UpdatePayloadView (const CStreamableManager::SImpl& Impl)
{
#if FRT_WITH_EDITOR_DATA
	const CSlotTable& table = Impl.Table;
	if (!table.IsLive(Selection))
	{
		ResetView();
		return;
	}
	const void* payload = table.GetPayload(Selection);
	const EAssetState state = table.GetState(Selection);
	const uint32 version = table.GetContentVersion(Selection);
	const bool bMaterial = GetAssetTypeName(Impl, Selection) == MaterialTypeName;
	const uint32 materialVersion = bMaterial ? GetLiveMaterialVersion(table.GetId64(Selection)) : 0u;
	const uint64 bridgeInstalls = bMaterial ? assets::GetMaterialBridgeInstallCount() : 0u;
	const bool bTexture = IsTextureSlot(Impl, Selection);
	const assets::ITexturePool* const texturePool = bTexture ? assets::GetInstalledTexturePool() : nullptr;
	const assets::STexturePoolSlotState textureState = texturePool != nullptr ? texturePool->GetSlotState(Impl.OwnerOf(Selection))
		: assets::STexturePoolSlotState {};
	const graphics::STexture* const texturePayload = bTexture ? FindTexturePayload(Impl, Selection) : nullptr;
	if (bViewBuilt && ViewSlot == Selection && ViewPayload == payload && ViewVersion == version && ViewState == state && ViewRow == SelectedRow
		&& ViewMaterialVersion == materialVersion && ViewBridgeInstalls == bridgeInstalls && ViewTexturePool == texturePool
		&& IsSameTextureState(ViewTextureState, textureState) && ViewTexturePayload == texturePayload)
	{
		return;
	}
	ResetView();
	bViewBuilt = true;
	ViewSlot = Selection;
	ViewPayload = payload;
	ViewVersion = version;
	ViewState = state;
	ViewRow = SelectedRow;
	ViewMaterialVersion = materialVersion;
	ViewBridgeInstalls = bridgeInstalls;
	ViewTexturePool = texturePool;
	ViewTextureState = textureState;
	ViewTexturePayload = texturePayload;

	if (payload == nullptr || payload == CSlotTable::GetUnboundSentinel() || state == EAssetState::Unbound || state == EAssetState::Unloading)
	{
		PayloadNote = FString::Format("no payload ({})", GetAssetStateName(state));
		return;
	}
	References.Bind(&Impl);
	const reflect::SWalkOptions options { .References = &References };
	if (bMaterial)
	{
		UpdateMaterialView(Impl, state, options);
		return;
	}
	if (bTexture)
	{
		UpdateTextureView(Impl, state);
		return;
	}
	// A slot that is not resident serves its type's placeholder (§8.9, decision 23): shown, and named as one.
	const FString prefix = IsResidentState(state) ? FString() : FString::Format("placeholder ({}): ", GetAssetStateName(state));
	const FStringView assetType = GetAssetTypeName(Impl, Selection);
	if (assetType == DataTableTypeName)
	{
		const auto* data = static_cast<const assets::CDataTable*>(payload);
		const uint32 count = data->GetCount();
		if (count == 0u)
		{
			PayloadNote = FString::Format("{}an empty table", prefix);
			return;
		}
		SelectedRow = std::min(SelectedRow, count - 1u);
		ViewRow = SelectedRow;
		const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(data->GetRowTypeId());
		if (info == nullptr || info->Kind != reflect::EKind::Struct)
		{
			PayloadNote = FString::Format("{}{} row(s) of a row type this process does not know", prefix, count);
			return;
		}
		Access.emplace(data->GetRowTypeId(), data->GetRow(SelectedRow), options);
		PayloadNote = FString::Format("{}row {} of {}: {} ({})", prefix, SelectedRow + 1u, count, data->GetKey(SelectedRow), info->Name);
		return;
	}
	if (assetType == RawTypeName)
	{
		const auto* raw = static_cast<const assets::SRawPayload*>(payload);
		PayloadNote = FString::Format("{}{} byte(s) of raw data", prefix, raw->Bytes.size());
		return;
	}
	if (assetType == DataAssetTypeName)
	{
		const reflect::TypeId type = table.GetType(Selection);
		const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(type);
		if (info == nullptr || info->Kind != reflect::EKind::Struct)
		{
			PayloadNote = FString::Format("{}a data asset of a type this process does not know", prefix);
			return;
		}
		Access.emplace(type, payload, options);
		PayloadNote = FString::Format("{}{}", prefix, info->Name);
		return;
	}
	PayloadNote = FString::Format("no payload view for {}", assetType);
#else
	if (Impl.Table.IsLive(Selection))
	{
		PayloadNote = "payloads are shown where editor data is compiled";
	}
	else
	{
		ResetView();
	}
#endif
}

#if FRT_WITH_EDITOR_DATA
/**
 * A material slot's view (M7 decision 27): the installed bridge's entry for it. The note names the live object's Version and
 * address, the leaves the asset decides (its present mask) and where the other fields come from (the first caller's
 * default, or SMaterial's when no caller registered one); the fields are a copy of the decoded SMaterialData. A slot that is
 * not resident still shows its entry, since the live object the façade hands out keeps the caller's default (first load)
 * or its last good values (a failed reload), while handles get the placeholder (decision 24): the note says so. An entry
 * the façade registered that no Finalize has filled yet (no texture ids, MaterialType.h) has no fields to show.
 */
void CLoadedAssetsModel::SImpl::UpdateMaterialView (const CStreamableManager::SImpl& Impl, EAssetState State, const reflect::SWalkOptions& Options)
{
	const FString handles = IsResidentState(State) ? FString() : FString::Format("handles get the placeholder ({}); ", GetAssetStateName(State));
	if (assets::GetInstalledMaterialBridge() == nullptr)
	{
		PayloadNote = FString::Format("{}{}: no material bridge is installed", handles, MaterialTypeName);
		return;
	}
	const assets::SMaterialBridgeEntry* const entry = FindLiveMaterialEntry(Impl.Table.GetId64(Selection));
	if (entry == nullptr)
	{
		PayloadNote = FString::Format("{}{}: the material bridge holds no live object for it", handles, MaterialTypeName);
		return;
	}
	const graphics::SMaterial& live = *entry->Shared.GetRawIgnoringLifetime();
	const FString head = FString::Format("{}{}: live version {} at 0x{:x}", handles, MaterialTypeName, live.Version,
		reinterpret_cast<uintptr_t>(&live));
	const FStringView rest = entry->bHasDefault ? FStringView("the first caller's default") : FStringView("SMaterial's (no caller registered a default)");
	if (entry->TextureIds.empty())
	{
		PayloadNote = FString::Format("{}; nothing decoded yet, every field is {}", head, rest);
		return;
	}
	const reflect::TypeId type = reflect::core_types::Get().Material;
	const reflect::STypeInfo* const info = reflect::CTypeRegistry::Get().Get(type);
	if (info == nullptr || info->Kind != reflect::EKind::Struct || info->Size != sizeof(graphics::SMaterialData))
	{
		PayloadNote = FString::Format("{}; this process has no {} type to show its data", head, MaterialTypeName);
		return;
	}
	MaterialData = entry->Data;
	Access.emplace(type, &MaterialData, Options);
	PayloadNote = FString::Format("{}; decides {}; the other fields are {}", head, DescribeDecidedLeaves(entry->PresentMask), rest);
}

/**
 * A texture slot's view (M8; piece V8): two lines, its payload (a placeholder while it is not resident: graphics::STexture{},
 * whose GPU presence is the pool's) and the installed pool's state for it, both read now; no fields (STexture is no reflected
 * struct). A reload's shadow shows the payload its load finalized (its slot serves the placeholder until the swap) and says
 * whose entry the pool holds it in: its owner's, whose replacement the shadow's texture is (decision 19). The payload and the
 * pool's state were read by UpdatePayloadView, which rebuilds the view when either changes.
 */
void CLoadedAssetsModel::SImpl::UpdateTextureView (const CStreamableManager::SImpl& Impl, EAssetState State)
{
	const graphics::STexture* const texture = ViewTexturePayload;
	const HAsset owner = Impl.OwnerOf(Selection);
	const FString payload = texture != nullptr ? FString::Format("{}: {}", assets::TextureTypeName, DescribeTexturePayload(*texture))
		: owner != Selection ? FString::Format("{}: the reload's data is not finalized yet", assets::TextureTypeName)
		: FString::Format("placeholder ({}): {}'s empty payload", GetAssetStateName(State), assets::TextureTypeName);
	const FString reload = owner != Selection ? FString::Format(" (a reload of slot {}: the pool holds its texture as that slot's replacement)", owner.Index)
		: FString();
	const bool bAdmitted = owner != Selection || texture != nullptr;   // a shadow's owner is resident; a resident slot finalized
	PayloadNote = FString::Format("{}{}\n{}", payload, reload, DescribeTexturePoolState(ViewTexturePool, ViewTextureState, bAdmitted));
}
#endif


CLoadedAssetsModel::CLoadedAssetsModel ()
	: Impl(std::make_unique<SImpl>())
{}

CLoadedAssetsModel::~CLoadedAssetsModel () = default;

void CLoadedAssetsModel::Refresh (CStreamableManager& Manager)
{
	SImpl& self = *Impl;
	CStreamableManager::SImpl& impl = CStreamableManager::SImpl::Of(Manager);
	if (self.Link != impl.Link)
	{
		// Another manager (by its link: one made where a gone one was has a new link), or the first: nothing read from the
		// last one holds - a slot handle of its table can name another asset in this one's. A selection made while no
		// manager was read (none yet, or after Clear) is this one's.
		const bool bKeepSelection = self.Link == nullptr;
		const HAsset selection = bKeepSelection ? self.Selection : HAsset {};
		const uint32 selectedRow = bKeepSelection ? self.SelectedRow : 0u;
		Clear();
		self.Manager = &Manager;
		self.Link = impl.Link;
		self.Selection = selection;
		self.SelectedRow = selectedRow;
	}
	const CSlotTable& table = impl.Table;
	self.Stats = Manager.GetStats();

	// One walk over the live slots: the sets they list, and the ones the filter lets through (in slot order).
	std::unordered_map<uint32, SLoadedAssetSet> sets;
	self.Rows.clear();
	self.LiveCount = 0u;
	FString name;
	table.ForEachLive([&] (HAsset Slot)
	{
		++self.LiveCount;
		for (const uint32 tag : table.GetSets(Slot))
		{
			SLoadedAssetSet& set = sets[tag];
			set.Tag = tag;
			++set.Slots;
			set.ResidentBytes += table.GetResidentBytes(Slot, assets::CpuDataPoolColumn);
		}
		if (self.bFailedOnly && table.GetState(Slot) != EAssetState::Failed)
		{
			return;
		}
		if (!self.Filter.IsEmpty())
		{
			name.Clear();
			impl.Catalog.GetDebugName(table.GetId64(Slot), name);
			if (!name.Contains<ESearchCase::IgnoreCase>(self.Filter.View()))
			{
				return;
			}
		}
		self.Rows.push_back(Slot);
	});

	self.Sets.clear();
	self.Sets.reserve(sets.size());
	for (auto& [tag, set] : sets)
	{
		set.Name = assets::detail::GetLoadSetName(tag);
		if (set.Name.IsEmpty())
		{
			set.Name = FString::Format("set {}", tag);
		}
		self.Sets.push_back(std::move(set));
	}
	std::sort(self.Sets.begin(), self.Sets.end(), [] (const SLoadedAssetSet& A, const SLoadedAssetSet& B)
	{
		const int32 order = A.Name.Compare(B.Name.View());
		return order != 0 ? order < 0 : A.Tag < B.Tag;
	});

	self.SyncLoads.assign(impl.SyncLoadLocations.begin(), impl.SyncLoadLocations.end());
	std::sort(self.SyncLoads.begin(), self.SyncLoads.end(), [] (const FString& A, const FString& B) { return A.Compare(B.View()) < 0; });

	// The order: slot order as walked; any other column sorts by its value, ties in slot order.
	const bool bDescending = self.bDescending;
	switch (self.Sort)
	{
		case ELoadedAssetsSort::Slot:
			if (bDescending)
			{
				std::reverse(self.Rows.begin(), self.Rows.end());
			}
			break;
		case ELoadedAssetsSort::Name:
		{
			std::vector<std::pair<FString, HAsset>> named;
			named.reserve(self.Rows.size());
			for (const HAsset slot : self.Rows)
			{
				named.emplace_back(GetDebugName(impl, table.GetId64(slot)), slot);
			}
			std::stable_sort(named.begin(), named.end(), [bDescending] (const auto& A, const auto& B)
			{
				const int32 order = A.first.Compare(B.first.View());
				return bDescending ? order > 0 : order < 0;
			});
			for (size_t i = 0u; i < named.size(); ++i)
			{
				self.Rows[i] = named[i].second;
			}
			break;
		}
		case ELoadedAssetsSort::State:
		case ELoadedAssetsSort::Bytes:
		{
			const bool bState = self.Sort == ELoadedAssetsSort::State;
			std::vector<std::pair<uint64, HAsset>> keyed;
			keyed.reserve(self.Rows.size());
			for (const HAsset slot : self.Rows)
			{
				keyed.emplace_back(bState ? static_cast<uint64>(table.GetState(slot)) : GetChargedBytes(table, slot), slot);
			}
			std::stable_sort(keyed.begin(), keyed.end(), [bDescending] (const auto& A, const auto& B)
			{
				return bDescending ? A.first > B.first : A.first < B.first;
			});
			for (size_t i = 0u; i < keyed.size(); ++i)
			{
				self.Rows[i] = keyed[i].second;
			}
			break;
		}
	}

	if (!table.IsLive(self.Selection))
	{
		self.Selection = HAsset {};
	}
	self.UpdatePayloadView(impl);
}

void CLoadedAssetsModel::Clear ()
{
	SImpl& self = *Impl;
	self.Manager = nullptr;
	self.Link.reset();
	self.Stats = assets::SStreamingStats {};
	self.Sets.clear();
	self.SyncLoads.clear();
	self.Rows.clear();
	self.LiveCount = 0u;
	self.Selection = HAsset {};
	self.SelectedRow = 0u;
	self.ResetView();
	self.References.Bind(nullptr);
}

bool CLoadedAssetsModel::HasManager () const noexcept
{
	return Impl->GetManagerImpl() != nullptr;
}

void CLoadedAssetsModel::SetFilter (FStringView Text, bool bFailedOnly)
{
	Impl->Filter = Text;
	Impl->bFailedOnly = bFailedOnly;
}

void CLoadedAssetsModel::SetSort (ELoadedAssetsSort Sort, bool bDescending)
{
	Impl->Sort = Sort;
	Impl->bDescending = bDescending;
}

const assets::SStreamingStats& CLoadedAssetsModel::GetStats () const noexcept
{
	return Impl->Stats;
}

std::span<const SLoadedAssetSet> CLoadedAssetsModel::GetSets () const noexcept
{
	return Impl->Sets;
}

std::span<const FString> CLoadedAssetsModel::GetSyncLoadLocations () const noexcept
{
	return Impl->SyncLoads;
}

uint32 CLoadedAssetsModel::GetLiveCount () const noexcept
{
	return Impl->LiveCount;
}

uint32 CLoadedAssetsModel::GetRowCount () const noexcept
{
	return static_cast<uint32>(Impl->Rows.size());
}

HAsset CLoadedAssetsModel::GetRowSlot (uint32 Index) const noexcept
{
	return Index < Impl->Rows.size() ? Impl->Rows[Index] : HAsset {};
}

SLoadedAssetRow CLoadedAssetsModel::DescribeRow (uint32 Index) const
{
	frt_assert(Index < Impl->Rows.size());
	return DescribeSlot(GetRowSlot(Index));
}

SLoadedAssetRow CLoadedAssetsModel::DescribeSlot (HAsset Slot) const
{
	SLoadedAssetRow row;
	const CStreamableManager::SImpl* impl = Impl->GetManagerImpl();
	if (impl == nullptr || !impl->Table.IsLive(Slot))
	{
		return row;
	}
	const CSlotTable& table = impl->Table;
	row.Slot = Slot;
	row.Id = table.GetId64(Slot);
	row.Name = GetDebugName(*impl, row.Id);
	row.AssetType = GetAssetTypeName(*impl, Slot);
	row.Type = assets::GetTypeName(table.GetType(Slot));
	row.State = table.GetState(Slot);
	row.PublicRefs = table.GetCount(Slot, ESlotCount::Public);
	row.PrivateRefs = table.GetCount(Slot, ESlotCount::Private);
	row.Pins = table.GetCount(Slot, ESlotCount::InFlight);
	row.Bytes = GetChargedBytes(table, Slot);
	row.ContentVersion = table.GetContentVersion(Slot);
	const assets::SSlotRequester requester = table.GetFirstRequester(Slot);
	if (requester.IsSet())
	{
		row.FirstRequester = FString::Format("{}:{}", requester.File, requester.Line);
	}
	row.Error = table.GetErrorText(Slot);
	const assets::SSlotLoad* load = impl->LoadOf(Slot);
	row.bReload = load != nullptr && load->ShadowOf.IsValid();
	return row;
}

void CLoadedAssetsModel::Select (HAsset Slot)
{
	if (Impl->Selection != Slot)
	{
		Impl->Selection = Slot;
		Impl->SelectedRow = 0u;
	}
}

HAsset CLoadedAssetsModel::GetSelection () const noexcept
{
	return Impl->Selection;
}

FString CLoadedAssetsModel::ExplainSelection () const
{
	FString text;
	const CStreamableManager::SImpl* impl = Impl->GetManagerImpl();
	if (impl != nullptr && impl->Table.IsLive(Impl->Selection))
	{
		Impl->GetManager()->ExplainResidency(impl->Table.GetId64(Impl->Selection), text);
	}
	return text;
}

void CLoadedAssetsModel::SelectRow (uint32 Row)
{
	Impl->SelectedRow = Row;
}

uint32 CLoadedAssetsModel::GetSelectedRow () const noexcept
{
	return Impl->SelectedRow;
}

bool CLoadedAssetsModel::CanRetry (HAsset Slot) const
{
	// Decision 54's Retry is a failed build's. A request loads a Failed slot again only for that (or after its asset
	// changed, which reloads it by itself: V10, CStreamableManager's NeedsRetry), so a slot whose read, decode or finalize
	// failed, or whose id was unknown, would stay Failed.
	const CStreamableManager::SImpl* impl = Impl->GetManagerImpl();
	if (impl == nullptr || impl->Provider == nullptr || !impl->Table.IsLive(Slot) || impl->Table.GetState(Slot) != EAssetState::Failed)
	{
		return false;
	}
	const assets::SSlotLoad* load = impl->LoadOf(Slot);
	return load != nullptr && load->Failed == assets::EFailCause::Build;
}

EAssetState CLoadedAssetsModel::Retry (HAsset Slot, double TimeoutSeconds)
{
	CStreamableManager::SImpl* impl = Impl->GetManagerImpl();
	if (impl == nullptr || !impl->Table.IsLive(Slot))
	{
		return EAssetState::Registered;
	}
	if (!CanRetry(Slot))
	{
		return impl->Table.GetState(Slot);
	}
	const SAssetId64 id = impl->Table.GetId64(Slot);
	const FString name = GetDebugName(*impl, id);
	impl->Provider->Retry(id);
	bool bDone = true;
	{
		// The request lives only for this call: the window holds nothing between frames (a host may end its stage while
		// the window is open). Done, it is released; timed out, it is cancelled, so a load nothing else holds or pins stops
		// now and its slot goes (as a release would make it go at the next Pump), and one something else holds keeps loading.
		CStreamableManager& manager = *Impl->GetManager();
		assets::SLoadingPhaseScope phase = manager.BeginLoadingPhase("Loaded assets: Retry");
		assets::CStreamableHandle handle = manager.Request(std::span<const SAssetId64>(&id, 1u), assets::ELoadPriority::High);
		bDone = phase.End(TimeoutSeconds);
		if (bDone)
		{
			handle.Release();
		}
		else
		{
			handle.Cancel();
		}
	}
	if (!impl->Table.IsLive(Slot))
	{
		log::Warning(log::Assets, "Loaded assets: Retry of {} did not complete within {} s and nothing else held it: its load stopped", name,
			TimeoutSeconds);
		return EAssetState::Registered;
	}
	const EAssetState state = impl->Table.GetState(Slot);
	if (bDone)
	{
		log::Info(log::Assets, "Loaded assets: Retry of {}: {}", name, GetAssetStateName(state));
	}
	else
	{
		log::Warning(log::Assets, "Loaded assets: Retry of {} did not complete within {} s: {}, it keeps loading", name, TimeoutSeconds,
			GetAssetStateName(state));
	}
	return state;
}

FString CLoadedAssetsModel::DumpLoaded () const
{
	FString text;
	CStreamableManager* manager = Impl->GetManager();
	if (manager == nullptr)
	{
		return text;
	}
	manager->DumpLoaded(text);
	log::Info(log::Assets, "Loaded assets: Dump loaded\n{}", text.View().TrimEnd("\n"));
	return text;
}

reflect::IReflectedAccess* CLoadedAssetsModel::GetPayloadAccess () const noexcept
{
#if FRT_WITH_EDITOR_DATA
	return Impl->Access.has_value() ? &*Impl->Access : nullptr;
#else
	return nullptr;
#endif
}

FStringView CLoadedAssetsModel::GetPayloadNote () const noexcept
{
	return Impl->PayloadNote.View();
}

bool CLoadedAssetsModel::DescribePayload (std::vector<SLoadedAssetField>& Out) const
{
	Out.clear();
	const reflect::IReflectedAccess* access = GetPayloadAccess();
	if (access == nullptr)
	{
		return false;
	}
	(void)access->ForEachField("", [&] (const reflect::SReflectedField& Field)
	{
		Out.push_back(SLoadedAssetField { Field.Path, Field.Value.IsValid() ? FormatReflectedValue(Field.Value) : FString("~") });
	});
	return true;
}


// ---------------- CLoadedAssetsPanel ----------------

CLoadedAssetsPanel::CLoadedAssetsPanel () = default;
CLoadedAssetsPanel::~CLoadedAssetsPanel () = default;

CStreamableManager* CLoadedAssetsPanel::GetCurrentManager () noexcept
{
	return assets::detail::GetCurrentStreamableManager();
}
}


#if !defined(FRT_HEADLESS)

#include "imgui.h"

#include "UI/ImGuiString.h"


namespace frt::ui
{
namespace
{
constexpr double MiB = 1024.0 * 1024.0;

[[nodiscard]] double ToMiB (uint64 Bytes) noexcept
{
	return static_cast<double>(Bytes) / MiB;
}

// "Queued 2, Ready 10, Failed 1": the states that have slots, in state order.
FString FormatSlotsPerState (const assets::SStreamingStats& Stats)
{
	FString text;
	for (uint32 state = 0u; state < assets::AssetStateCount; ++state)
	{
		if (Stats.SlotsPerState[state] != 0u)
		{
			text.AppendFormat("{}{} {}", text.IsEmpty() ? "" : ", ", GetAssetStateName(static_cast<EAssetState>(state)), Stats.SlotsPerState[state]);
		}
	}
	return text.IsEmpty() ? FString("none") : text;
}

// What the window says under its buttons after a Retry (CLoadedAssetsModel::Retry's answer).
FString DescribeRetry (FStringView Name, EAssetState State)
{
	switch (State)
	{
		case EAssetState::Registered:
			return FString::Format("Retry of {} timed out and nothing else held it: its load stopped", Name);
		case EAssetState::Queued:
		case EAssetState::Building:
		case EAssetState::Reading:
		case EAssetState::Decoding:
		case EAssetState::WaitingDeps:
		case EAssetState::Finalizing:
			return FString::Format("Retry of {} timed out: {}, it keeps loading", Name, GetAssetStateName(State));
		default:
			return FString::Format("Retry of {}: {}", Name, GetAssetStateName(State));
	}
}

// The file name of a "path:line" requester, for the list (the full text is in the tooltip and in ExplainResidency).
FStringView ShortRequester (FStringView Requester) noexcept
{
	const uint32 slash = Requester.FindLastOf("/\\");
	return slash != FStringView::NotFound ? Requester.RightChop(slash + 1u) : Requester;
}

void DrawStats (const CLoadedAssetsModel& Model)
{
	const assets::SStreamingStats& stats = Model.GetStats();
	ui::TextUnformatted(FString::Format("Slots: {} live ({})", Model.GetLiveCount(), FormatSlotsPerState(stats)));
	ui::TextUnformatted(FString::Format("Requests: {} open; reads in flight {} ({:.2f} MiB); decodes {}; finalize pending {}", stats.Requests,
		stats.ReadsInFlight, ToMiB(stats.BytesInFlight), stats.DecodesQueued, stats.FinalizePending));
	ui::TextUnformatted(FString::Format("CpuData: {:.2f} of {:.2f} MiB; soft cache {} slot(s), {:.2f} MiB; evictions {}", ToMiB(stats.CpuDataResidentBytes),
		ToMiB(stats.CpuDataBudgetBytes), stats.SoftCacheCount, ToMiB(stats.SoftCacheBytes), stats.EvictionsTotal));
	ui::TextUnformatted(FString::Format("Admission: {} waiting, {} waits in all; published {}, failed {}, read failures {}", stats.AdmissionWaiting,
		stats.AdmissionWaitsTotal, stats.PublishedTotal, stats.FailedTotal, stats.ReadFailuresTotal));
	ui::TextUnformatted(FString::Format("Serial LoadNow calls {}; sync loads in gameplay {}; deterministic waits {}", stats.LoadNowTotal,
		stats.SyncLoadsInGameplay, stats.DeterministicWaitsTotal));
	const std::span<const FString> syncLoads = Model.GetSyncLoadLocations();
	if (!syncLoads.empty() && ImGui::TreeNode("##syncloads", "Sync loads in gameplay: first locations (%u)", static_cast<uint32>(syncLoads.size())))
	{
		for (const FString& location : syncLoads)
		{
			ui::TextUnformatted(location);
		}
		ImGui::TreePop();
	}
}

// The installed GpuTextures pool's figures (M8, piece V8; decision 31's textures line): what is published now and its bytes
// (STexturePoolStats::ResidentBytes, published only), what waits, the staging bytes, the pool's charge against its budget
// (IResidencyPool::GetResidentBytes: Admit to Remove, pending replacements included), and the counts since it was attached.
void DrawTexturePool ()
{
	const assets::ITexturePool* const pool = assets::GetInstalledTexturePool();
	if (pool == nullptr)
	{
		ImGui::TextDisabled("GpuTextures: no GPU pool is installed.");
		return;
	}
	const assets::STexturePoolStats stats = pool->GetStats();
	ui::TextUnformatted(FString::Format("GpuTextures: {} published ({:.2f} MiB), {} pending, staging {:.2f} MiB (peak {:.2f}); charged {:.2f} of {:.2f} MiB",
		stats.ResidentCount, ToMiB(stats.ResidentBytes), stats.PendingCount, ToMiB(stats.StagingBytes), ToMiB(stats.PeakStagingBytes),
		ToMiB(pool->GetResidentBytes()), ToMiB(pool->GetBudgetBytes())));
	ui::TextUnformatted(FString::Format("Textures since attach: claimed {}, published {}, replaced {}, failed {}; uploaded {:.2f} MiB; order breaks: "
		"issue {}, claim {}; report timeouts {}", stats.Claimed, stats.Published, stats.Replaced, stats.Failed, ToMiB(stats.UploadedBytes),
		stats.IssueOrderBreaks, stats.ClaimOrderBreaks, stats.ReportTimeouts));
}

void DrawSets (const CLoadedAssetsModel& Model)
{
	const std::span<const SLoadedAssetSet> sets = Model.GetSets();
	if (sets.empty())
	{
		ImGui::TextDisabled("No load set holds a slot.");
		return;
	}
	constexpr ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingFixedFit;
	if (ImGui::BeginTable("##sets", 3, flags))
	{
		ImGui::TableSetupColumn("Set");
		ImGui::TableSetupColumn("Slots");
		ImGui::TableSetupColumn("Resident");
		ImGui::TableHeadersRow();
		for (const SLoadedAssetSet& set : sets)
		{
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			ui::TextUnformatted(set.Name);
			ImGui::TableNextColumn();
			ui::TextUnformatted(FString::Format("{}", set.Slots));
			ImGui::TableNextColumn();
			ui::TextUnformatted(FString::Format("{:.3f} MiB", ToMiB(set.ResidentBytes)));
		}
		ImGui::EndTable();
	}
}
}

void CLoadedAssetsPanel::Draw (CStreamableManager* Manager, bool* bOpen)
{
	if (bOpen != nullptr && !*bOpen)
	{
		return;
	}
	if (!ImGui::Begin(Name, bOpen))
	{
		ImGui::End();
		return;
	}
	if (Manager == nullptr)
	{
		Model.Clear();
		ImGui::TextDisabled("No streamable manager runs (no asset stage).");
		ImGui::End();
		return;
	}
	Model.SetFilter(FilterText.View(), bFailedOnly);
	Model.Refresh(*Manager);

	if (ImGui::CollapsingHeader("Stats", ImGuiTreeNodeFlags_DefaultOpen))
	{
		DrawStats(Model);
		DrawTexturePool();
	}
	if (ImGui::CollapsingHeader("Load sets"))
	{
		DrawSets(Model);
	}

	if (ImGui::Button("Dump loaded"))
	{
		const FString dump = Model.DumpLoaded();
		LastAction = FString::Format("Dumped {} slot(s) to the log", Model.GetLiveCount());
	}
	ImGui::SameLine();
	ImGui::SetNextItemWidth(220.0f);
	ui::InputTextWithHint("##filter", "filter by name", FilterText, ui::SMaxBytes(255u));
	ImGui::SameLine();
	ImGui::Checkbox("Failed only", &bFailedOnly);
	ImGui::SameLine();
	ImGui::TextDisabled("%u of %u slot(s)", Model.GetRowCount(), Model.GetLiveCount());
	if (!LastAction.IsEmpty())
	{
		ImGui::TextDisabled("%s", LastAction.CStr());
	}

	// The slot list: only the rows the clipper shows are formatted.
	constexpr ImGuiTableFlags tableFlags = ImGuiTableFlags_Resizable | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY
		| ImGuiTableFlags_ScrollX | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_Sortable;
	const float listHeight = std::max(120.0f, ImGui::GetContentRegionAvail().y * 0.5f);
	if (ImGui::BeginTable("##slots", 10, tableFlags, ImVec2(0.0f, listHeight)))
	{
		ImGui::TableSetupScrollFreeze(1, 1);
		ImGui::TableSetupColumn("Slot", ImGuiTableColumnFlags_DefaultSort);
		ImGui::TableSetupColumn("Name");
		ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_NoSort);
		ImGui::TableSetupColumn("State");
		ImGui::TableSetupColumn("Public", ImGuiTableColumnFlags_NoSort);
		ImGui::TableSetupColumn("Private", ImGuiTableColumnFlags_NoSort);
		ImGui::TableSetupColumn("Pins", ImGuiTableColumnFlags_NoSort);
		ImGui::TableSetupColumn("Bytes", ImGuiTableColumnFlags_PreferSortDescending);
		ImGui::TableSetupColumn("Version", ImGuiTableColumnFlags_NoSort);
		ImGui::TableSetupColumn("First requester", ImGuiTableColumnFlags_NoSort);
		ImGui::TableHeadersRow();
		if (ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs(); specs != nullptr && specs->SpecsDirty)
		{
			// Applied from the next Refresh on.
			ELoadedAssetsSort sort = ELoadedAssetsSort::Slot;
			bool bDescending = false;
			if (specs->SpecsCount > 0)
			{
				const ImGuiTableColumnSortSpecs& column = specs->Specs[0];
				sort = column.ColumnIndex == 1 ? ELoadedAssetsSort::Name : column.ColumnIndex == 3 ? ELoadedAssetsSort::State
					: column.ColumnIndex == 7 ? ELoadedAssetsSort::Bytes : ELoadedAssetsSort::Slot;
				bDescending = column.SortDirection == ImGuiSortDirection_Descending;
			}
			Model.SetSort(sort, bDescending);
			specs->SpecsDirty = false;
		}

		ImGuiListClipper clipper;
		clipper.Begin(static_cast<int>(Model.GetRowCount()));
		while (clipper.Step())
		{
			for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
			{
				const SLoadedAssetRow row = Model.DescribeRow(static_cast<uint32>(i));
				ImGui::PushID(i);
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				const bool bSelected = Model.GetSelection() == row.Slot;
				if (ImGui::Selectable(FString::Format("{}", row.Slot.Index).CStr(), bSelected, ImGuiSelectableFlags_SpanAllColumns))
				{
					Model.Select(row.Slot);
				}
				ImGui::TableNextColumn();
				ui::TextUnformatted(row.bReload ? FString::Format("{} (a reload)", row.Name) : row.Name);
				ImGui::TableNextColumn();
				ui::TextUnformatted(row.Type.IsEmpty() ? row.AssetType : FString::Format("{} ({})", row.Type, assets::GetShortTypeName(row.AssetType)));
				ImGui::TableNextColumn();
				if (row.State == EAssetState::Failed)
				{
					ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "%s", GetAssetStateName(row.State).CStr());
					if (!row.Error.IsEmpty() && ImGui::IsItemHovered())
					{
						ImGui::SetTooltip("%s", row.Error.CStr());
					}
				}
				else
				{
					ui::TextUnformatted(GetAssetStateName(row.State));
				}
				ImGui::TableNextColumn();
				ImGui::Text("%u", row.PublicRefs);
				ImGui::TableNextColumn();
				ImGui::Text("%u", row.PrivateRefs);
				ImGui::TableNextColumn();
				ImGui::Text("%u", row.Pins);
				ImGui::TableNextColumn();
				ImGui::Text("%llu", static_cast<unsigned long long>(row.Bytes));
				ImGui::TableNextColumn();
				ImGui::Text("%u", row.ContentVersion);
				ImGui::TableNextColumn();
				ui::TextUnformatted(ShortRequester(row.FirstRequester));
				if (!row.FirstRequester.IsEmpty() && ImGui::IsItemHovered())
				{
					ImGui::SetTooltip("%s", row.FirstRequester.CStr());
				}
				ImGui::PopID();
			}
		}
		ImGui::EndTable();
	}

	// The selection: its residency, Retry, its payload.
	const HAsset selection = Model.GetSelection();
	if (selection.IsValid())
	{
		const SLoadedAssetRow row = Model.DescribeSlot(selection);
		ImGui::SeparatorText("Selection");
		ui::TextUnformatted(FString::Format("{} - {}", row.Name, GetAssetStateName(row.State)));
		if (!row.Error.IsEmpty())
		{
			ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "%s", row.Error.CStr());
		}
		if (Model.CanRetry(selection))
		{
			ImGui::SameLine();
			if (ImGui::Button("Retry"))
			{
				LastAction = DescribeRetry(row.Name.View(), Model.Retry(selection));
			}
		}
		if (ImGui::BeginChild("##selection", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None))
		{
			if (ImGui::TreeNodeEx("Residency", ImGuiTreeNodeFlags_DefaultOpen))
			{
				ui::TextUnformatted(Model.ExplainSelection());
				ImGui::TreePop();
			}
#if FRT_WITH_EDITOR_DATA
			if (ImGui::TreeNodeEx("Payload", ImGuiTreeNodeFlags_DefaultOpen))
			{
				ui::TextUnformatted(Model.GetPayloadNote());
				// A resident texture's mean colour (its cooked header's, which the pool publishes with its SRV), as a swatch.
				if (const graphics::STexture* texture = Model.HasManager() ? FindTexturePayload(CStreamableManager::SImpl::Of(*Manager), selection) : nullptr)
				{
					const float* const mean = texture->MeanColor;
					ImGui::ColorButton("mean colour", ImVec4(mean[0], mean[1], mean[2], mean[3]), ImGuiColorEditFlags_AlphaPreviewHalf, ImVec2(48.0f, 16.0f));
					ImGui::SameLine();
					ImGui::TextDisabled("mean colour");
				}
				if (row.AssetType.View() == FStringView("frt.DataTable") && Model.GetPayloadAccess() != nullptr)
				{
					int shown = static_cast<int>(Model.GetSelectedRow()) + 1;
					ImGui::SetNextItemWidth(120.0f);
					if (ImGui::InputInt("Row", &shown))
					{
						Model.SelectRow(static_cast<uint32>(std::max(shown, 1) - 1));
					}
				}
				if (reflect::IReflectedAccess* access = Model.GetPayloadAccess())
				{
					ImGui::PushID("payload");
					SReflectedObjectOptions options;
					options.bShowNote = false;
					options.bDefaultOpen = true;
					DrawReflectedObject(*access, options);
					ImGui::PopID();
				}
				ImGui::TreePop();
			}
#endif
		}
		ImGui::EndChild();
	}
	ImGui::End();
}
}

#endif // !FRT_HEADLESS
