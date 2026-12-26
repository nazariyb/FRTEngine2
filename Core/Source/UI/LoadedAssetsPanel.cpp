#include "UI/LoadedAssetsPanel.h"

#include <algorithm>
#include <cstring>
#include <optional>
#include <unordered_map>
#include <utility>

#include "Asserts.h"
#include "Assets/AssetRef.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/Runtime/BuildProvider.h"
#include "Assets/Runtime/CpuDataPool.h"
#include "Assets/Runtime/LoadPipeline.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Types/DataTable.h"
#include "Assets/Types/MaterialType.h"
#include "Assets/Types/MeshType.h"
#include "Assets/Types/MeshTypes.h"
#include "Assets/Types/RawType.h"
#include "Assets/Types/TextureType.h"
#include "Graphics/Mesh.h"
#include "Graphics/Model.h"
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
// which a later Refresh checks against the table before it uses them, the manager's link, through which every call
// reaches the manager only while it runs, and the payload view's cache keys: the addresses of the payloads it was built from,
// compared with the next Refresh's and never read through (a payload a reload freed is told apart by its slot's
// ContentVersion, which the keys hold too).
//
// A material slot (frt.Material, M7 decision 27; piece V7) has no data payload to draw: its payload is the
// graphics::SMaterial the material asset type finalized (Assets/Types/MaterialType.h; M9a decision 4), which is no
// reflected struct. The view shows it as the authored descriptor instead - a copy of its fields as an SMaterialData (its
// texture ids as the descriptor's references) drawn through CTypedInstanceAccess, its name and the slot's ContentVersion -
// and is rebuilt when the payload or the ContentVersion changes (a reload swaps the payload, decision 33).
//
// A texture slot (frt.Texture, M8; piece V8) shows its payload - graphics::STexture: size, mips, colour space, format, mean
// colour, tight and footprint bytes - and, in the note's second line, the installed GpuTextures pool's state for it through
// assets::ITexturePool::GetSlotState (queued, written, published, failed, the SRV, the bytes the pool charges it), the only
// way code outside the renderer reaches the pool. A reload's shadow asks for its owner's entry (LoadPipeline.h's OwnerOf:
// the pool admits a shadow's texture as its owner's replacement, decision 19), and shows the payload its load finalized,
// which waits there for the swap while its slot serves the placeholder. The bytes are the pool's charge for the slot
// (Admit to Remove, a pending replacement's included; CGpuTexturePool::GetResidentBytes sums them), not the published-only
// STexturePoolStats::ResidentBytes; the window's stats show both. The view is rebuilt when the pool's state for the slot or
// the installed pool changes, not only the slot's payload or state: a texture is Ready (CPU-finalized) long before it
// publishes. A texture whose GPU writes failed (decision 18) stays Ready and keeps a pool entry with nothing queued,
// written, published or charged: the line says failed (the state's bFailed), with no SRV until the pool has made the dev
// checker and the checker's SRV after.
//
// A mesh slot (frt.Mesh, M9a; piece V9) shows its payload - graphics::SMesh: counts, sections, bounds, the vertex and RT layouts,
// whether it has an RT stream, its CPU bytes - and, in the note's last line, the installed GpuGeometry pool's state for it through
// assets::IGeometryPool::GetSlotState (admitted, GPU uses, queued, kept at zero uses with its kept tick (M9b decision 8), published
// and the ContentVersion its buffers were written from, failed, the GPU bytes it charges, the raw SRVs), the way the texture view
// shows its pool's; a reload's shadow asks for its
// owner's entry (the pool admits a shadow's mesh as its owner's replacement, decision 33). A model slot (frt.Model) shows its
// mesh and its materials, each a link (GetPayloadLinks) the window draws as a button that selects its slot. A material slot's
// view also lists its textures by id and mount path (links too) and the leaves its payload holds away from SMaterial{}'s
// values: the cooked present mask itself is Decode's and not kept (MaterialType.cpp), so that is its trace in the payload.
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
// A material payload's fields as the authored descriptor (every leaf; each texture its payload id), for the view's typed
// access: SMaterial is no reflected struct (M9a decision 4).
[[nodiscard]] graphics::SMaterialData ToMaterialData (const graphics::SMaterial& Material)
{
	graphics::SMaterialData data;
	data.Albedo.Color = Material.DiffuseAlbedo;
	data.Albedo.Texture = Material.BaseColorTexture;
	data.Metallic = Material.Metallic;
	data.Roughness = Material.Roughness;
	data.Emissive.Color = Material.Emissive;
	data.Emissive.Intensity = Material.EmissiveIntensity;
	data.Emissive.Texture = Material.EmissiveTexture;
	data.MetallicRoughnessTexture = Material.MetallicRoughnessTexture;
	data.Normal.Texture = Material.NormalTexture;
	data.Normal.Scale = Material.NormalScale;
	data.Occlusion.Texture = Material.OcclusionTexture;
	data.Occlusion.Strength = Material.OcclusionStrength;
	data.Alpha.Mode = Material.AlphaMode;
	data.Alpha.Cutoff = Material.AlphaCutoff;
	data.bDoubleSided = Material.bDoubleSided;
	data.Specular.Factor = Material.SpecularFactor;
	data.Specular.Ior = Material.Ior;
	data.Specular.Transmission = Material.Transmission;
	return data;
}

[[nodiscard]] bool IsTextureSlot (const CStreamableManager::SImpl& Impl, HAsset Slot) noexcept
{
	return GetAssetTypeName(Impl, Slot) == FStringView(assets::TextureTypeName);
}

[[nodiscard]] bool IsMeshSlot (const CStreamableManager::SImpl& Impl, HAsset Slot) noexcept
{
	return GetAssetTypeName(Impl, Slot) == FStringView(assets::MeshTypeName);
}

// A resident slot's payload when the slot is of the asset type TypeName, else null (a placeholder, another type, a slot that
// went). A reload's shadow serves the placeholder from its slot and keeps its finalized payload in its load until the swap
// (LoadPipeline.h: bSwapReady): that one. Main thread.
[[nodiscard]] const void* FindResidentPayload (
	const CStreamableManager::SImpl& Impl,
	HAsset Slot,
	FStringView TypeName) noexcept
{
	if (!Impl.Table.IsLive(Slot) || !IsResidentState(Impl.Table.GetState(Slot))
		|| GetAssetTypeName(Impl, Slot) != TypeName)
	{
		return nullptr;
	}
	if (const assets::SSlotLoad* const load = Impl.LoadOf(Slot); load != nullptr && load->ShadowOf.IsValid())
	{
		return load->bSwapReady ? load->Payload : nullptr;
	}
	const void* const payload = Impl.Table.GetPayload(Slot);
	return payload != nullptr && payload != CSlotTable::GetUnboundSentinel() ? payload : nullptr;
}

[[nodiscard]] const graphics::STexture* FindTexturePayload (const CStreamableManager::SImpl& Impl, HAsset Slot) noexcept
{
	return static_cast<const graphics::STexture*>(FindResidentPayload(Impl, Slot, assets::TextureTypeName));
}

[[nodiscard]] const graphics::SMesh* FindMeshPayload (const CStreamableManager::SImpl& Impl, HAsset Slot) noexcept
{
	return static_cast<const graphics::SMesh*>(FindResidentPayload(Impl, Slot, assets::MeshTypeName));
}

[[nodiscard]] bool IsSameGeometryState (
	const assets::SGeometryPoolSlotState& A,
	const assets::SGeometryPoolSlotState& B) noexcept
{
	return A.bAdmitted == B.bAdmitted && A.Uses == B.Uses && A.bQueued == B.bQueued && A.bPublished == B.bPublished
		&& A.bFailed == B.bFailed && A.PublishedContentVersion == B.PublishedContentVersion && A.Bytes == B.Bytes
		&& A.IndexSrv == B.IndexSrv && A.RtVertexSrv == B.RtVertexSrv && A.bKept == B.bKept && A.KeptTick == B.KeptTick;
}

// How many of a mesh's sections the view lists, one line each; a larger table ends with how many more it has.
constexpr uint32 MaxListedSections = 8u;

// "2399 vertices, 12636 indices, 1 section(s), bounds (-0.693, 0.099, -0.613) .. (0.962, 1.640, 0.539); vertex layout Vertex72 (72
// bytes), RT stream Rt28 (28 bytes); 290444 CPU bytes (vertices 172728, indices 50544, RT 67172)", then a line per section.
[[nodiscard]] FString DescribeMeshPayload (const graphics::SMesh& Mesh)
{
	const uint64 vertexBytes = static_cast<uint64>(Mesh.Vertices.size()) * assets::SVertexBytes;
	const uint64 indexBytes = static_cast<uint64>(Mesh.Indices.size()) * sizeof(uint32);
	const uint64 rtBytes = Mesh.RtVertices.size();
	const uint64 sectionBytes = static_cast<uint64>(Mesh.Sections.size()) * sizeof(graphics::SMeshSection);
	FString text = FString::Format(
		"{} vertices, {} indices, {} section(s), bounds ({:.3f}, {:.3f}, {:.3f}) .. ({:.3f}, {:.3f}, {:.3f}); vertex layout Vertex72 "
		"({} bytes), RT stream {}; {} CPU bytes (vertices {}, indices {}, RT {}, sections {})",
		Mesh.Vertices.size(), Mesh.Indices.size(), Mesh.Sections.size(), Mesh.BoundsMin.x, Mesh.BoundsMin.y,
		Mesh.BoundsMin.z, Mesh.BoundsMax.x, Mesh.BoundsMax.y, Mesh.BoundsMax.z, assets::SVertexBytes,
		Mesh.HasRtStream() ? FString::Format("Rt28 ({} bytes)", assets::SRtVertexBytes) : FString("none"),
		vertexBytes + indexBytes + rtBytes + sectionBytes, vertexBytes, indexBytes, rtBytes, sectionBytes);
	const uint32 listed = std::min(static_cast<uint32>(Mesh.Sections.size()), MaxListedSections);
	for (uint32 i = 0u; i < listed; ++i)
	{
		const graphics::SMeshSection& section = Mesh.Sections[i];
		text.AppendFormat(
			"\nsection {}: indices {} +{}, vertices {} +{}, material {}, area {:.4g}", i, section.IndexOffset,
			section.IndexCount, section.VertexOffset, section.VertexCount, section.MaterialIndex, section.Area);
	}
	if (Mesh.Sections.size() > listed)
	{
		text.AppendFormat("\n... and {} more section(s)", Mesh.Sections.size() - listed);
	}
	return text;
}

// The pool's line: "GpuGeometry: admitted, 1 GPU use(s), published from content version 2; 393216 GPU bytes charged; index SRV 7,
// RT vertex SRV 8", or why there is none - as DescribeTexturePoolState says the texture pool's. A mesh admitted and never drawn
// (decision 25: no use, no buffer) says so; one whose writes failed says failed; one published at zero uses says "kept since
// tick <t>" (M9b decision 8: charged until the LRU releases it under budget pressure or a use re-uses it).
[[nodiscard]] FString DescribeGeometryPoolState (
	const assets::IGeometryPool* Pool,
	const assets::SGeometryPoolSlotState& State,
	bool bFinalized)
{
	constexpr assets::SGeometryPoolSlotState empty {};
	if (Pool == nullptr)
	{
		return "GpuGeometry: no GPU pool is installed in this host";
	}
	if (IsSameGeometryState(State, empty))
	{
		return bFinalized
			? "GpuGeometry: no entry for it"
			: "GpuGeometry: no entry for it (the pool admits a mesh when it finalizes)";
	}
	FString states = State.bAdmitted ? FString("admitted") : FString("not admitted");
	states.AppendFormat(", {} GPU use(s)", State.Uses);
	if (State.bQueued)
	{
		states += ", queued";
	}
	if (State.bFailed)
	{
		states += ", failed";
	}
	if (State.bKept)
	{
		states.AppendFormat(", kept since tick {}", State.KeptTick);
	}
	const FString published = State.bPublished
			? FString::Format("published from content version {}", State.PublishedContentVersion)
		: State.Uses == 0u
			? FString("not published (no GPU use: it has no buffer until a model that names it is drawn)")
		: FString("not published");
	const FString srvs = State.IndexSrv == empty.IndexSrv && State.RtVertexSrv == empty.RtVertexSrv
		? FString("no SRVs")
		: FString::Format("index SRV {}, RT vertex SRV {}", State.IndexSrv, State.RtVertexSrv);
	return FString::Format("GpuGeometry: {}, {}; {} GPU bytes charged; {}", states, published, State.Bytes, srvs);
}

// The leaves a material payload holds away from SMaterial{}'s values, a bit per EMaterialLeaf: what the window can show of the
// present mask, which the material type's Decode reads and does not keep.
[[nodiscard]] uint64 GetLeavesAwayFromDefaults (const graphics::SMaterial& Material) noexcept
{
	using graphics::EMaterialLeaf;
	const graphics::SMaterial defaults;
	const auto color = [] (const SColor& A, const SColor& B)
	{
		return A.R != B.R || A.G != B.G || A.B != B.B || A.A != B.A;
	};
	const std::pair<EMaterialLeaf, bool> leaves[] = {
		{ EMaterialLeaf::AlbedoColor, color(Material.DiffuseAlbedo, defaults.DiffuseAlbedo) },
		{ EMaterialLeaf::AlbedoTexture, Material.BaseColorTexture.Id.IsValid() },
		{ EMaterialLeaf::Metallic, Material.Metallic != defaults.Metallic },
		{ EMaterialLeaf::Roughness, Material.Roughness != defaults.Roughness },
		{ EMaterialLeaf::EmissiveColor, color(Material.Emissive, defaults.Emissive) },
		{ EMaterialLeaf::EmissiveIntensity, Material.EmissiveIntensity != defaults.EmissiveIntensity },
		{ EMaterialLeaf::EmissiveTexture, Material.EmissiveTexture.Id.IsValid() },
		{ EMaterialLeaf::MetallicRoughnessTexture, Material.MetallicRoughnessTexture.Id.IsValid() },
		{ EMaterialLeaf::NormalTexture, Material.NormalTexture.Id.IsValid() },
		{ EMaterialLeaf::NormalScale, Material.NormalScale != defaults.NormalScale },
		{ EMaterialLeaf::OcclusionTexture, Material.OcclusionTexture.Id.IsValid() },
		{ EMaterialLeaf::OcclusionStrength, Material.OcclusionStrength != defaults.OcclusionStrength },
		{ EMaterialLeaf::AlphaMode, Material.AlphaMode != defaults.AlphaMode },
		{ EMaterialLeaf::AlphaCutoff, Material.AlphaCutoff != defaults.AlphaCutoff },
		{ EMaterialLeaf::DoubleSided, Material.bDoubleSided != defaults.bDoubleSided },
		{ EMaterialLeaf::SpecularFactor, Material.SpecularFactor != defaults.SpecularFactor },
		{ EMaterialLeaf::SpecularIor, Material.Ior != defaults.Ior },
		{ EMaterialLeaf::SpecularTransmission, Material.Transmission != defaults.Transmission },
	};
	uint64 mask = 0u;
	for (const auto& [leaf, bAway] : leaves)
	{
		mask |= bAway ? graphics::GetMaterialLeafBit(leaf) : 0u;
	}
	return mask;
}

[[nodiscard]] FStringView GetTextureFormatName (assets::ETextureFormat Format) noexcept
{
	switch (Format)
	{
		case assets::ETextureFormat::Rgba8Unorm: return "Rgba8Unorm";
	}
	return "?";
}

[[nodiscard]] bool IsSameTextureState (
	const assets::STexturePoolSlotState& A,
	const assets::STexturePoolSlotState& B) noexcept
{
	return A.bQueued == B.bQueued && A.bWritten == B.bWritten && A.bPublished == B.bPublished && A.bFailed == B.bFailed
		&& A.Srv == B.Srv && A.Bytes == B.Bytes;
}

// "256x128, 9 mip(s), Srgb, Rgba8Unorm, mean colour (0.004, 0.250, 0.500, 1.000); 174752 tight bytes, 196608 footprint bytes".
[[nodiscard]] FString DescribeTexturePayload (const graphics::STexture& Texture)
{
	return FString::Format(
		"{}x{}, {} mip(s), {}, {}, mean colour ({:.3f}, {:.3f}, {:.3f}, {:.3f}); {} tight bytes, {} footprint bytes",
		Texture.Width, Texture.Height, Texture.MipCount, assets::GetTextureColorSpaceName(Texture.ColorSpace),
		GetTextureFormatName(Texture.Format), Texture.MeanColor[0], Texture.MeanColor[1], Texture.MeanColor[2],
		Texture.MeanColor[3], Texture.TightBytes, Texture.FootprintBytes);
}

// The pool's line: "GpuTextures: queued, written; no SRV; 196608 bytes charged", or why there is none. bAdmitted: the texture
// (its owner's, for a reload's shadow) finalized into the pool, whose Admit is Finalize's last step; either way an empty
// state is no entry (for a finalized texture, a pool installed after its Finalize), and only a texture not yet finalized
// says why. A texture whose GPU writes failed or were refused (decision 18) keeps its entry with nothing queued, written,
// published or charged, and its state's bFailed says so: "failed", with no SRV until the pool has made the generated
// checker (its next GPU tick after the first failure) and the checker's SRV after (CGpuTexturePool::GetSrv; the payload
// view exists only in dev builds, where the checker is made).
[[nodiscard]] FString DescribeTexturePoolState (
	const assets::ITexturePool* Pool,
	const assets::STexturePoolSlotState& State,
	bool bAdmitted)
{
	constexpr assets::STexturePoolSlotState empty {};
	if (Pool == nullptr)
	{
		return "GpuTextures: no GPU pool is installed in this host";
	}
	if (IsSameTextureState(State, empty))
	{
		return bAdmitted
			? "GpuTextures: no entry for it"
			: "GpuTextures: no entry for it (the pool admits a texture when it finalizes)";
	}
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
	add(State.bFailed, "failed");
	const FString srv = State.Srv == empty.Srv ? FString("no SRV")
		: State.bFailed ? FString::Format("the checker's SRV {}", State.Srv)
		: FString::Format("SRV {}", State.Srv);
	return FString::Format(
		"GpuTextures: {}; {}; {} bytes charged",
		states.IsEmpty() ? FString("not queued, written or published") : states, srv, State.Bytes);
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

	virtual bool AssetToText (SAssetId64 Id, assets::SArchiveRef& Out) const override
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

	virtual bool RowToText (const assets::SRowKey& Row, assets::SArchiveRef& Out) const override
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
		if (Impl->Table.IsLive(table) && IsResidentState(Impl->Table.GetState(table))
			&& GetAssetTypeName(*Impl, table) == DataTableTypeName)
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
	std::vector<std::pair<uint32, uint32>> Requests;   // the open requests' keys (SImpl::FindRequest), in issue order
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
	// A material slot's view: its payload's fields as the descriptor, copied (Access reads it while the view lasts).
	graphics::SMaterialData MaterialData;
#endif
	FString PayloadNote;
	// The view's cache keys (the payload addresses among them are compared, never read through past the call that read them).
	HAsset ViewSlot;
	const void* ViewPayload = nullptr;
	uint32 ViewVersion = 0u;
	uint32 ViewRow = ~0u;
	EAssetState ViewState = EAssetState::Registered;
	// A texture slot's view also follows the installed pool and its state for the slot's owner (null and empty for any other).
	const assets::ITexturePool* ViewTexturePool = nullptr;
	assets::STexturePoolSlotState ViewTextureState;
	const graphics::STexture* ViewTexturePayload = nullptr;   // a shadow's comes from its load, not its slot (FindTexturePayload)
	// A mesh slot's view follows the installed GpuGeometry pool and its state for the slot's owner too (M9a).
	const assets::IGeometryPool* ViewGeometryPool = nullptr;
	assets::SGeometryPoolSlotState ViewGeometryState;
	const graphics::SMesh* ViewMeshPayload = nullptr;
	// The other slots the payload names (a model's mesh and materials, a material's textures), their slots and states read at
	// every Refresh.
	std::vector<SLoadedAssetLink> Links;
	std::vector<bool> LinkHandles;   // per link: made from a payload's handle (its slot kept while live), else found by its id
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

	// The Index-th listed request while it is open, else null.
	[[nodiscard]] const assets::SRequest* FindListedRequest (uint32 Index) const noexcept
	{
		const CStreamableManager::SImpl* const impl = GetManagerImpl();
		return impl != nullptr && Index < Requests.size()
			? impl->FindRequest(Requests[Index].first, Requests[Index].second)
			: nullptr;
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
		ViewTexturePool = nullptr;
		ViewTextureState = assets::STexturePoolSlotState {};
		ViewTexturePayload = nullptr;
		ViewGeometryPool = nullptr;
		ViewGeometryState = assets::SGeometryPoolSlotState {};
		ViewMeshPayload = nullptr;
		Links.clear();
		LinkHandles.clear();
		bViewBuilt = false;
	}

	// A link, as the view shows it (Role: what the payload names it as): to the slot a payload's handle names (Handle: a
	// transient's slot is found by no id lookup), else to whichever slot has Id at each Refresh (a texture a material names).
	void AddLink (const CStreamableManager::SImpl& Impl, FStringView Role, SAssetId64 Id, HAsset Handle = {})
	{
		SLoadedAssetLink& link = Links.emplace_back();
		link.Role = FString(Role);
		link.Id = Id;
		link.Slot = Handle;
		Impl.Catalog.GetDebugName(Id, link.Name);
		LinkHandles.push_back(Handle.IsValid());
	}

	// Each link's slot, state and name now (a model's mesh may load or go, a texture be claimed or renamed, after the view was
	// built). True when a name moved: the view's note names the links, so the caller builds the view again.
	bool RefreshLinks (const CStreamableManager::SImpl& Impl)
	{
		bool bRenamed = false;
		FString name;
		for (size_t i = 0u; i < Links.size(); ++i)
		{
			SLoadedAssetLink& link = Links[i];
			const HAsset slot = LinkHandles[i] ? link.Slot : link.Id.IsValid() ? Impl.Table.Find(link.Id) : HAsset {};
			link.Slot = Impl.Table.IsLive(slot) ? slot : HAsset {};
			link.State = link.Slot.IsValid() ? Impl.Table.GetState(link.Slot) : EAssetState::Registered;
			name.Clear();
			Impl.Catalog.GetDebugName(link.Id, name);
			bRenamed = bRenamed || name != link.Name;
		}
		return bRenamed;
	}

	void UpdatePayloadView (const CStreamableManager::SImpl& Impl);
#if FRT_WITH_EDITOR_DATA
	void UpdateMaterialView (
		const CStreamableManager::SImpl& Impl,
		EAssetState State,
		const reflect::SWalkOptions& Options);
	void UpdateTextureView (const CStreamableManager::SImpl& Impl, EAssetState State);
	void UpdateMeshView (const CStreamableManager::SImpl& Impl, EAssetState State);
	void UpdateModelView (const CStreamableManager::SImpl& Impl, EAssetState State);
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
	const bool bTexture = IsTextureSlot(Impl, Selection);
	const assets::ITexturePool* const texturePool = bTexture ? assets::GetInstalledTexturePool() : nullptr;
	const assets::STexturePoolSlotState textureState =
		texturePool != nullptr ? texturePool->GetSlotState(Impl.OwnerOf(Selection)) : assets::STexturePoolSlotState {};
	const graphics::STexture* const texturePayload = bTexture ? FindTexturePayload(Impl, Selection) : nullptr;
	const bool bMesh = IsMeshSlot(Impl, Selection);
	const assets::IGeometryPool* const geometryPool = bMesh ? assets::GetInstalledGeometryPool() : nullptr;
	const assets::SGeometryPoolSlotState geometryState = geometryPool != nullptr
		? geometryPool->GetSlotState(Impl.OwnerOf(Selection))
		: assets::SGeometryPoolSlotState {};
	const graphics::SMesh* const meshPayload = bMesh ? FindMeshPayload(Impl, Selection) : nullptr;
	if (bViewBuilt && ViewSlot == Selection && ViewPayload == payload && ViewVersion == version && ViewState == state
		&& ViewRow == SelectedRow && ViewTexturePool == texturePool
		&& IsSameTextureState(ViewTextureState, textureState) && ViewTexturePayload == texturePayload
		&& ViewGeometryPool == geometryPool && IsSameGeometryState(ViewGeometryState, geometryState)
		&& ViewMeshPayload == meshPayload)
	{
		// A link renamed (a material's texture whose file moved while the material is shown): the note names it, so it is built again.
		if (!RefreshLinks(Impl))
		{
			return;
		}
	}
	ResetView();
	bViewBuilt = true;
	ViewSlot = Selection;
	ViewPayload = payload;
	ViewVersion = version;
	ViewState = state;
	ViewRow = SelectedRow;
	ViewTexturePool = texturePool;
	ViewTextureState = textureState;
	ViewTexturePayload = texturePayload;
	ViewGeometryPool = geometryPool;
	ViewGeometryState = geometryState;
	ViewMeshPayload = meshPayload;

	if (payload == nullptr || payload == CSlotTable::GetUnboundSentinel() || state == EAssetState::Unbound
		|| state == EAssetState::Unloading)
	{
		PayloadNote = FString::Format("no payload ({})", GetAssetStateName(state));
		return;
	}
	References.Bind(&Impl);
	const reflect::SWalkOptions options { .References = &References };
	if (GetAssetTypeName(Impl, Selection) == MaterialTypeName)
	{
		UpdateMaterialView(Impl, state, options);
		return;
	}
	if (bTexture)
	{
		UpdateTextureView(Impl, state);
		return;
	}
	if (bMesh)
	{
		UpdateMeshView(Impl, state);
		return;
	}
	if (GetAssetTypeName(Impl, Selection) == FStringView(assets::ModelTypeName))
	{
		UpdateModelView(Impl, state);
		RefreshLinks(Impl);
		return;
	}
	// A slot that is not resident serves its type's placeholder (§8.9, decision 23): shown, and named as one.
	const FString prefix =
		IsResidentState(state) ? FString() : FString::Format("placeholder ({}): ", GetAssetStateName(state));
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
		PayloadNote = FString::Format(
			"{}row {} of {}: {} ({})", prefix, SelectedRow + 1u, count, data->GetKey(SelectedRow), info->Name);
		return;
	}
	if (assetType == RawTypeName)
	{
		const auto* raw = static_cast<const assets::SRawPayload*>(payload);
		PayloadNote = FString::Format("{}{} byte(s) of raw data", prefix, raw->Bytes.size());
		return;
	}
	// Input maps and actions too: documents the DataAsset builder builds, each with an asset type of its own. Asked by the
	// manager's own entry, since its registry need not be the process-wide one.
	if (const assets::EAssetTypeIndex kind = table.GetAssetType(Selection);
		Impl.Types.IsValid(kind) && assets::IsDataAssetKind(Impl.Types.Get(kind)))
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
 * A material slot's view (M7 decision 27; M9a decision 4): its payload, the SMaterial its slot serves (a placeholder while it
 * is not resident: the note says so), shown as the authored descriptor - every field, each texture its id - with its name
 * and the slot's ContentVersion. Nothing is kept of the payload past the call but the copy.
 */
void CLoadedAssetsModel::SImpl::UpdateMaterialView (
	const CStreamableManager::SImpl& Impl,
	EAssetState State,
	const reflect::SWalkOptions& Options)
{
	const FString handles = IsResidentState(State)
		? FString()
		: FString::Format("handles get the placeholder ({}); ", GetAssetStateName(State));
	const auto* const material = static_cast<const graphics::SMaterial*>(Impl.Table.GetPayload(Selection));
	if (material == nullptr)
	{
		PayloadNote = FString::Format("{}{}: no payload", handles, MaterialTypeName);
		return;
	}
	const FString head = FString::Format(
		"{}{}: payload '{}' at content version {}", handles, MaterialTypeName, material->Name,
		Impl.Table.GetContentVersion(Selection));
	const reflect::TypeId type = reflect::core_types::Get().Material;
	const reflect::STypeInfo* const info = reflect::CTypeRegistry::Get().Get(type);
	if (info == nullptr || info->Kind != reflect::EKind::Struct || info->Size != sizeof(graphics::SMaterialData))
	{
		PayloadNote = FString::Format("{}; this process has no {} type to show its data", head, MaterialTypeName);
		return;
	}
	MaterialData = ToMaterialData(*material);
	Access.emplace(type, &MaterialData, Options);
	// M9a (piece V9): its textures by id, as the catalog names them (links: the window selects a claimed one's slot), and the leaves
	// the payload holds away from SMaterial{}'s values (the cooked present mask is Decode's: the payload keeps none).
	const std::pair<FStringView, SAssetId64> textures[] = {
		{
			graphics::MaterialLeafPaths[static_cast<uint32>(graphics::EMaterialLeaf::AlbedoTexture)],
			material->BaseColorTexture.Id
		},
		{
			graphics::MaterialLeafPaths[static_cast<uint32>(graphics::EMaterialLeaf::EmissiveTexture)],
			material->EmissiveTexture.Id
		},
		{
			graphics::MaterialLeafPaths[static_cast<uint32>(graphics::EMaterialLeaf::MetallicRoughnessTexture)],
			material->MetallicRoughnessTexture.Id
		},
		{
			graphics::MaterialLeafPaths[static_cast<uint32>(graphics::EMaterialLeaf::NormalTexture)],
			material->NormalTexture.Id
		},
		{
			graphics::MaterialLeafPaths[static_cast<uint32>(graphics::EMaterialLeaf::OcclusionTexture)],
			material->OcclusionTexture.Id
		},
	};
	FString textureLine;
	for (const auto& [leaf, id] : textures)
	{
		if (id.IsValid())
		{
			AddLink(Impl, leaf, id);
			textureLine.AppendFormat(
				"{}{} {:016x} {}", textureLine.IsEmpty() ? "" : "; ", leaf, id.Value, Links.back().Name);
		}
	}
	const uint64 away = GetLeavesAwayFromDefaults(*material);
	FString leaves;
	for (uint32 leaf = 0u; leaf < graphics::MaterialLeafCount; ++leaf)
	{
		if ((away & (uint64 { 1u } << leaf)) != 0u)
		{
			leaves.AppendFormat("{}{}", leaves.IsEmpty() ? "" : ", ", graphics::MaterialLeafPaths[leaf]);
		}
	}
	PayloadNote = FString::Format(
		"{}\ntextures: {}\nleaves away from SMaterial's defaults ({:05x}; the present mask is not kept past Decode): {}",
		head, textureLine.IsEmpty() ? FString("none") : textureLine, away, leaves.IsEmpty() ? FString("none") : leaves);
	RefreshLinks(Impl);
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
	const FString payload = texture != nullptr
			? FString::Format("{}: {}", assets::TextureTypeName, DescribeTexturePayload(*texture))
		: owner != Selection ? FString::Format("{}: the reload's data is not finalized yet", assets::TextureTypeName)
		: FString::Format("placeholder ({}): {}'s empty payload", GetAssetStateName(State), assets::TextureTypeName);
	const FString reload = owner != Selection
		? FString::Format(" (a reload of slot {}: the pool holds its texture as that slot's replacement)", owner.Index)
		: FString();
	const bool bAdmitted = owner != Selection || texture != nullptr;   // a shadow's owner is resident; a resident slot finalized
	PayloadNote = FString::Format(
		"{}{}\n{}", payload, reload, DescribeTexturePoolState(ViewTexturePool, ViewTextureState, bAdmitted));
}

/**
 * A mesh slot's view (M9a; piece V9): its payload (a placeholder while it is not resident: an empty mesh, decision 36) and,
 * last, the installed GpuGeometry pool's state for it, both read now; no fields (SMesh is no reflected struct). A reload's shadow
 * shows the payload its load finalized and says whose entry the pool holds it in: its owner's (decision 33).
 */
void CLoadedAssetsModel::SImpl::UpdateMeshView (const CStreamableManager::SImpl& Impl, EAssetState State)
{
	const graphics::SMesh* const mesh = ViewMeshPayload;
	const HAsset owner = Impl.OwnerOf(Selection);
	const FString payload = mesh != nullptr
			? FString::Format("{}: {}", assets::MeshTypeName, DescribeMeshPayload(*mesh))
		: owner != Selection ? FString::Format("{}: the reload's data is not finalized yet", assets::MeshTypeName)
		: FString::Format("placeholder ({}): {}'s empty mesh", GetAssetStateName(State), assets::MeshTypeName);
	const FString reload = owner != Selection
		? FString::Format("\n(a reload of slot {}: the pool holds its mesh as that slot's replacement)", owner.Index)
		: FString();
	PayloadNote = FString::Format(
		"{}{}\n{}", payload, reload,
		DescribeGeometryPoolState(ViewGeometryPool, ViewGeometryState, owner != Selection || mesh != nullptr));
}

/**
 * A model slot's view (M9a; piece V9): its payload, graphics::SRenderModel - the mesh and the materials its handles name, in
 * Assimp's order (decision 21) - each a link the window draws as a button that selects its slot; a placeholder (a model with no
 * mesh and no material, decision 36) says so.
 */
void CLoadedAssetsModel::SImpl::UpdateModelView (const CStreamableManager::SImpl& Impl, EAssetState State)
{
	const auto* const model =
		static_cast<const graphics::SRenderModel*>(FindResidentPayload(Impl, Selection, assets::ModelTypeName));
	if (model == nullptr)
	{
		PayloadNote = FString::Format(
			"placeholder ({}): {} with no mesh and no material", GetAssetStateName(State), assets::ModelTypeName);
		return;
	}
	const auto idOf = [&Impl] (HAsset Slot)
	{
		return Impl.Table.IsLive(Slot) ? Impl.Table.GetId64(Slot) : SAssetId64 {};
	};
	AddLink(Impl, "mesh", idOf(model->Mesh.Handle), model->Mesh.Handle);
	FString text = FString::Format(
		"{}: mesh {}; {} material(s)", assets::ModelTypeName,
		Links.back().Name.IsEmpty() ? FString("none") : Links.back().Name, model->Materials.size());
	for (uint32 i = 0u; i < model->Materials.size(); ++i)
	{
		AddLink(
			Impl, FString::Format("material {}", i).View(), idOf(model->Materials[i].Handle),
			model->Materials[i].Handle);
		text.AppendFormat("\nmaterial {}: {}", i, Links.back().Name.IsEmpty() ? FString("none") : Links.back().Name);
	}
	PayloadNote = std::move(text);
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

	std::vector<std::pair<uint64, std::pair<uint32, uint32>>> requests;
	for (uint32 index = 0u; index < impl.RequestHighWater; ++index)
	{
		const assets::SRequest* const request = impl.GetRequest(index);
		const uint32 generation = request != nullptr ? request->Generation.load(std::memory_order_relaxed) : 0u;
		if (generation != 0u)
		{
			requests.push_back({ request->Sequence, { index, generation } });
		}
	}
	std::sort(requests.begin(), requests.end());
	self.Requests.clear();
	for (const auto& [sequence, key] : requests)
	{
		self.Requests.push_back(key);
	}

	self.SyncLoads.assign(impl.SyncLoadLocations.begin(), impl.SyncLoadLocations.end());
	std::sort(
		self.SyncLoads.begin(), self.SyncLoads.end(),
		[] (const FString& A, const FString& B) { return A.Compare(B.View()) < 0; });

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
				keyed.emplace_back(
					bState ? static_cast<uint64>(table.GetState(slot)) : GetChargedBytes(table, slot), slot);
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
	self.Requests.clear();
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

uint32 CLoadedAssetsModel::GetRequestCount () const noexcept
{
	return static_cast<uint32>(Impl->Requests.size());
}

SLoadedAssetRequest CLoadedAssetsModel::DescribeRequest (uint32 Index) const
{
	frt_assert(Index < Impl->Requests.size());
	SLoadedAssetRequest line;
	const assets::SRequest* const request = Impl->FindListedRequest(Index);
	if (request == nullptr)
	{
		return line;
	}
	const CStreamableManager::SImpl& impl = *Impl->GetManagerImpl();
	line.Key = request->Generation.load(std::memory_order_relaxed);
	line.Sequence = request->Sequence;
	line.Requester = FString::Format("{}:{}", request->RequesterFile, request->RequesterLine);
	line.Set = request->SetTag != 0u ? assets::detail::GetLoadSetName(request->SetTag) : FString();
	line.Priority = request->Priority;
	line.Assets = static_cast<uint32>(request->Entries.size());
	if (const assets::SRequestExpansion* const expansion = request->Expansion.get())
	{
		for (const assets::SRequestPart& part : expansion->Parts)
		{
			if (part.Query != nullptr)
			{
				line.Roots.push_back(FString("a query's answer"));
			}
			for (const assets::SRequestRoot& root : part.Roots)
			{
				line.Roots.push_back(impl.DescribeRoot(root));
			}
			for (const FString& bundle : part.Bundles)
			{
				if (std::find(line.Bundles.begin(), line.Bundles.end(), bundle) == line.Bundles.end())
				{
					line.Bundles.push_back(bundle);
				}
			}
		}
		line.Leaving = static_cast<uint32>(expansion->Leaving.size());
	}
	if (request->IsComplete())
	{
		const bool bFailures = (request->Flags.load(std::memory_order_acquire) & assets::SRequest::FlagFailures) != 0u;
		line.State = bFailures ? FString("complete with failures") : FString("complete");
	}
	else if (request->bAdmissionHeld)
	{
		line.State = FString("held by admission control");
	}
	else if (request->Unresolved != 0u)
	{
		line.State = FString(impl.bGated ? "waiting for a module to come back" : "waiting for the asset scan");
	}
	else
	{
		line.State = FString::Format("loading ({}%)", request->ProgressPermille.load(std::memory_order_relaxed) / 10u);
	}
	return line;
}

std::vector<SLoadedAssetRequestEntry> CLoadedAssetsModel::DescribeRequestEntries (uint32 Index) const
{
	frt_assert(Index < Impl->Requests.size());
	std::vector<SLoadedAssetRequestEntry> lines;
	const assets::SRequest* const request = Impl->FindListedRequest(Index);
	if (request == nullptr)
	{
		return lines;
	}
	const CStreamableManager::SImpl& impl = *Impl->GetManagerImpl();
	const auto add = [&] (const assets::SRequestEntry& Entry, FString Origin, bool bLeaving)
	{
		SLoadedAssetRequestEntry& line = lines.emplace_back();
		const bool bLive = impl.Table.IsLive(Entry.Slot);
		line.Slot = bLive ? Entry.Slot : HAsset {};
		line.State = bLive ? impl.Table.GetState(Entry.Slot)
			: Entry.bResolved ? EAssetState::Failed
			: EAssetState::Registered;
		const SAssetId64 id = Entry.Id.IsValid() ? Entry.Id : bLive ? impl.Table.GetId64(Entry.Slot) : SAssetId64 {};
		line.Name = id.IsValid() ? GetDebugName(impl, id) : !Entry.Path.IsEmpty() ? Entry.Path : FString("?");
		line.Origin = std::move(Origin);
		line.bLeaving = bLeaving;
	};
	for (size_t i = 0u; i < request->Entries.size(); ++i)
	{
		add(request->Entries[i], impl.DescribeOrigin(*request, i), false);
	}
	if (request->Expansion != nullptr)
	{
		for (const assets::SRequestEntry& entry : request->Expansion->Leaving)
		{
			add(entry, FString("no longer asked for: held until the new assets have loaded"), true);
		}
	}
	return lines;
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
	if (impl == nullptr || impl->Provider == nullptr || !impl->Table.IsLive(Slot)
		|| impl->Table.GetState(Slot) != EAssetState::Failed)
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
		assets::CStreamableHandle handle =
			manager.Request(std::span<const SAssetId64>(&id, 1u), assets::ELoadPriority::High);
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
		log::Warning(
			log::Assets,
			"Loaded assets: Retry of {} did not complete within {} s and nothing else held it: its load stopped", name,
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
		log::Warning(
			log::Assets, "Loaded assets: Retry of {} did not complete within {} s: {}, it keeps loading", name,
			TimeoutSeconds, GetAssetStateName(state));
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

std::span<const SLoadedAssetLink> CLoadedAssetsModel::GetPayloadLinks () const noexcept
{
	return Impl->Links;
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
		Out.push_back(
			SLoadedAssetField { Field.Path, Field.Value.IsValid() ? FormatReflectedValue(Field.Value) : FString("~") });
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
			text.AppendFormat(
				"{}{} {}", text.IsEmpty() ? "" : ", ", GetAssetStateName(static_cast<EAssetState>(state)),
				Stats.SlotsPerState[state]);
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
		default: return FString::Format("Retry of {}: {}", Name, GetAssetStateName(State));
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
	ui::TextUnformatted(FString::Format(
		"Requests: {} open; reads in flight {} ({:.2f} MiB); decodes {}; finalize pending {}", stats.Requests,
		stats.ReadsInFlight, ToMiB(stats.BytesInFlight), stats.DecodesQueued, stats.FinalizePending));
	ui::TextUnformatted(FString::Format(
		"CpuData: {:.2f} of {:.2f} MiB charged (every slot's CPU bytes); soft cache {} slot(s), {:.2f} MiB; evictions {}",
		ToMiB(stats.CpuDataResidentBytes), ToMiB(stats.CpuDataBudgetBytes), stats.SoftCacheCount,
		ToMiB(stats.SoftCacheBytes), stats.EvictionsTotal));
	ui::TextUnformatted(FString::Format(
		"Admission: {} waiting, {} waits in all; published {}, failed {}, read failures {}", stats.AdmissionWaiting,
		stats.AdmissionWaitsTotal, stats.PublishedTotal, stats.FailedTotal, stats.ReadFailuresTotal));
	ui::TextUnformatted(FString::Format(
		"Serial LoadNow calls {}; sync loads in gameplay {}; deterministic waits {}", stats.LoadNowTotal,
		stats.SyncLoadsInGameplay, stats.DeterministicWaitsTotal));
	const std::span<const FString> syncLoads = Model.GetSyncLoadLocations();
	if (!syncLoads.empty()
		&& ImGui::TreeNode(
			"##syncloads", "Sync loads in gameplay: first locations (%u)", static_cast<uint32>(syncLoads.size())))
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
	ui::TextUnformatted(FString::Format(
		"GpuTextures: {} published ({:.2f} MiB), {} pending, staging {:.2f} MiB (peak {:.2f}); charged {:.2f} of {:.2f} MiB",
		stats.ResidentCount, ToMiB(stats.ResidentBytes), stats.PendingCount, ToMiB(stats.StagingBytes),
		ToMiB(stats.PeakStagingBytes), ToMiB(pool->GetResidentBytes()), ToMiB(pool->GetBudgetBytes())));
	ui::TextUnformatted(FString::Format(
		"Textures since attach: claimed {}, published {}, replaced {}, failed {}; uploaded {:.2f} MiB; order breaks: "
		"issue {}, claim {}; report timeouts {}",
		stats.Claimed, stats.Published, stats.Replaced, stats.Failed, ToMiB(stats.UploadedBytes),
		stats.IssueOrderBreaks, stats.ClaimOrderBreaks, stats.ReportTimeouts));
}

// The installed GpuGeometry pool's figures (M9a decision 44's geometry line, extended by M9b decision 34; piece V9): what is
// published now and its bytes, of them what is kept at zero uses, what waits (meshes, BLAS records queued), the pool's charge
// against its budget, its heaps, and the counts since it was attached, the LRU's releases and the deferred BLAS builds among
// them.
void DrawGeometryPool ()
{
	const assets::IGeometryPool* const pool = assets::GetInstalledGeometryPool();
	if (pool == nullptr)
	{
		ImGui::TextDisabled("GpuGeometry: no GPU pool is installed.");
		return;
	}
	const assets::SGeometryPoolStats stats = pool->GetStats();
	ui::TextUnformatted(FString::Format(
		"GpuGeometry: {} published ({:.2f} MiB, of which kept {:.2f} MiB), {} pending; charged {:.2f} of {:.2f} MiB; {} heap(s), "
		"{:.2f} MiB placed; BLASes {:.2f} MiB, {} queued",
		stats.ResidentCount, ToMiB(stats.ResidentBytes), ToMiB(stats.KeptBytes), stats.PendingCount,
		ToMiB(pool->GetResidentBytes()), ToMiB(pool->GetBudgetBytes()), stats.Heaps, ToMiB(stats.PlacedBytes),
		ToMiB(stats.BlasBytes), stats.BlasQueued));
	ui::TextUnformatted(FString::Format(
		"Meshes since attach: used {} (cooked {}, transient {}), published {}, replaced {}, released {} (lru {}), failed {}; "
		"uploaded {:.2f} MiB ({} cooked uploads); BLAS built {} (cooked {}, deferred {}), compacted {}; geometry wait {:.1f} ms total, {:.1f} ms max; report "
		"timeouts {}",
		stats.Used, stats.UsedCooked, stats.UsedTransient, stats.Published, stats.Replaced, stats.Released,
		stats.LruReleases, stats.Failed, ToMiB(stats.UploadedBytes), stats.UploadsCooked, stats.BlasBuilt,
		stats.BlasBuiltCooked, stats.BlasDeferred, stats.Compacted, stats.WaitMsTotal, stats.WaitMsMax,
		stats.ReportTimeouts));
}

void DrawSets (const CLoadedAssetsModel& Model)
{
	const std::span<const SLoadedAssetSet> sets = Model.GetSets();
	if (sets.empty())
	{
		ImGui::TextDisabled("No load set holds a slot.");
		return;
	}
	constexpr ImGuiTableFlags flags =
		ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingFixedFit;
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

FStringView GetPriorityName (assets::ELoadPriority Priority) noexcept
{
	switch (Priority)
	{
		case assets::ELoadPriority::Background: return "Background";
		case assets::ELoadPriority::Normal: return "Normal";
		case assets::ELoadPriority::High: return "High";
		case assets::ELoadPriority::Critical: return "Critical";
	}
	return "?";
}

FString JoinNames (std::span<const FString> Names)
{
	FString text;
	for (const FString& name : Names)
	{
		text.AppendFormat("{}{}", text.IsEmpty() ? "" : ", ", name);
	}
	return text;
}

// One tree node per open request; an open one lists its assets, each a button that selects its slot.
void DrawRequests (CLoadedAssetsModel& Model)
{
	if (Model.GetRequestCount() == 0u)
	{
		ImGui::TextDisabled("No request is open.");
		return;
	}
	const float height =
		std::min(240.0f, ImGui::GetTextLineHeightWithSpacing() * static_cast<float>(Model.GetRequestCount() + 6u));
	if (ImGui::BeginChild("##requests", ImVec2(0.0f, height)))
	{
		for (uint32 i = 0u; i < Model.GetRequestCount(); ++i)
		{
			const SLoadedAssetRequest request = Model.DescribeRequest(i);
			FString line = FString::Format("{}: ", request.Sequence);
			if (!request.Roots.empty())
			{
				line.AppendFormat(
					"{} [{}], ", JoinNames(request.Roots),
					request.Bundles.empty() ? FString("no bundle") : JoinNames(request.Bundles));
			}
			line.AppendFormat("{} asset(s), {}, {}", request.Assets, GetPriorityName(request.Priority), request.State);
			if (request.Leaving != 0u)
			{
				line.AppendFormat(", {} leaving", request.Leaving);
			}
			if (!request.Set.IsEmpty())
			{
				line.AppendFormat(", set {}", request.Set);
			}
			line.AppendFormat(", from {}", ShortRequester(request.Requester));
			ImGui::PushID(static_cast<int>(request.Key));   // an opened request stays the one that is open when an earlier one goes
			if (ImGui::TreeNode("##request", "%s", line.CStr()))
			{
				int row = 0;
				for (const SLoadedAssetRequestEntry& entry : Model.DescribeRequestEntries(i))
				{
					ImGui::PushID(row++);
					const FString text = FString::Format(
						"{}: {}{}{}", entry.Name, GetAssetStateName(entry.State), entry.Origin.IsEmpty() ? "" : ", ",
						entry.Origin);
					if (ImGui::Selectable(text.CStr(), entry.Slot.IsValid() && Model.GetSelection() == entry.Slot)
						&& entry.Slot.IsValid())
					{
						Model.Select(entry.Slot);
					}
					ImGui::PopID();
				}
				ImGui::TreePop();
			}
			ImGui::PopID();
		}
	}
	ImGui::EndChild();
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
		DrawGeometryPool();
	}
	if (ImGui::CollapsingHeader("Load sets"))
	{
		DrawSets(Model);
	}
	if (ImGui::CollapsingHeader("Requests"))
	{
		DrawRequests(Model);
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
	constexpr ImGuiTableFlags tableFlags = ImGuiTableFlags_Resizable | ImGuiTableFlags_RowBg
		| ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX
		| ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_Sortable;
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
				sort = column.ColumnIndex == 1 ? ELoadedAssetsSort::Name
					: column.ColumnIndex == 3 ? ELoadedAssetsSort::State
					: column.ColumnIndex == 7 ? ELoadedAssetsSort::Bytes
					: ELoadedAssetsSort::Slot;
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
				if (ImGui::Selectable(
					FString::Format("{}", row.Slot.Index).CStr(), bSelected, ImGuiSelectableFlags_SpanAllColumns))
				{
					Model.Select(row.Slot);
				}
				ImGui::TableNextColumn();
				ui::TextUnformatted(row.bReload ? FString::Format("{} (a reload)", row.Name) : row.Name);
				ImGui::TableNextColumn();
				ui::TextUnformatted(
					row.Type.IsEmpty()
						? row.AssetType
						: FString::Format("{} ({})", row.Type, assets::GetShortTypeName(row.AssetType)));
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
				// The other slots the payload names (a model's mesh and materials, a material's textures): a button each selects it.
				const std::span<const SLoadedAssetLink> links = Model.GetPayloadLinks();
				HAsset linked;
				for (uint32 i = 0u; i < links.size(); ++i)
				{
					const SLoadedAssetLink& link = links[i];
					ImGui::BeginDisabled(!link.Slot.IsValid());
					if (ImGui::SmallButton(
						FString::Format(
							"{}: {} ({})##link{}", link.Role,
							link.Name.IsEmpty() ? FString::Format("{:016x}", link.Id.Value) : link.Name,
							link.Slot.IsValid() ? FStringView(GetAssetStateName(link.State)) : FStringView("no slot"),
							i).CStr()))
					{
						linked = link.Slot;
					}
					ImGui::EndDisabled();
				}
				if (linked.IsValid())
				{
					Model.Select(linked);
				}
				// A resident texture's mean colour (its cooked header's, which the pool publishes with its SRV), as a swatch.
				if (const graphics::STexture* texture = Model.HasManager()
					? FindTexturePayload(CStreamableManager::SImpl::Of(*Manager), selection)
					: nullptr)
				{
					const float* const mean = texture->MeanColor;
					ImGui::ColorButton(
						"mean colour", ImVec4(mean[0], mean[1], mean[2], mean[3]), ImGuiColorEditFlags_AlphaPreviewHalf,
						ImVec2(48.0f, 16.0f));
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

#endif   // !FRT_HEADLESS
