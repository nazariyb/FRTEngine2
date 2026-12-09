#include "Assets/Types/MaterialType.h"

#include <algorithm>
#include <new>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Asserts.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Types/CookedContainer.h"
#include "Assets/Types/DataAssetType.h"
#include "Graphics/Render/MaterialApply.h"
#include "Memory/Memory.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"


// frt.Material's loader and the material bridge (MaterialType.h; AssetManager-Design §14.1, §8.5, §8.9; M7 decisions 3, 4,
// 10, 12, 22-24; piece R7; M8 decision 11: a decided texture is its id, its string empty).
namespace frt::assets
{
// The bridge's state: one entry per material GUID (by its SAssetId64), node-based so that an entry's address (GetEntry)
// survives later insertions; each live object's id (FindByLive's reverse map, M8 decision 10: kept wherever an entry gets
// its live object or loses it); per material, the decided texture ids its last Finalize found no record for (M8 decision
// 11: the base colour flag's "a decided id with a record"); the ABA test's seam.
struct CMaterialBridge::SImpl
{
	std::unordered_map<uint64, SMaterialBridgeEntry> Entries;
	std::unordered_map<const graphics::SMaterial*, uint64> IdsByLive;
	std::unordered_map<uint64, std::vector<SAssetId64>> MissingTextures;
	bool bUnloadDropsLive = false;

	// Entry (Id's) gets its live object: a new one, never an address another entry holds.
	void SetLive (uint64 Id, SMaterialBridgeEntry& Entry, memory::TRefShared<graphics::SMaterial> Live)
	{
		Entry.Shared = std::move(Live);
		[[maybe_unused]] const bool bInserted = IdsByLive.emplace(Entry.Shared.GetRawIgnoringLifetime(), Id).second;
		frt_assert(bInserted);
	}

	// Id's entry goes, with its live object's reverse mapping (the ABA test's seam).
	void DropEntry (uint64 Id)
	{
		const auto it = Entries.find(Id);
		if (it == Entries.end())
		{
			return;
		}
		if (it->second.Shared)
		{
			IdsByLive.erase(it->second.Shared.GetRawIgnoringLifetime());
		}
		Entries.erase(it);
	}

	// A nested class has its enclosing class's access: the material asset type reaches a bridge's state through this.
	[[nodiscard]] static SImpl& Of (CMaterialBridge& Bridge) noexcept { return *Bridge.Impl; }

	// Whether material Id's decided texture Texture has a record (M8 decision 11): every id but those its last Finalize
	// found no record for (an apply with no Finalize - the façade's default, a test's ApplyAsset - finds none missing).
	[[nodiscard]] bool TextureExists (uint64 Id, SAssetId64 Texture) const
	{
		const auto it = MissingTextures.find(Id);
		return it == MissingTextures.end() || std::find(it->second.begin(), it->second.end(), Texture) == it->second.end();
	}

	// Decision 4's recompute of Entry's (Id's) live object from scratch: its default (or SMaterial{}) overlaid with what the
	// asset decides; Version + 1 from the live object's own.
	void Recompute (uint64 Id, SMaterialBridgeEntry& Entry) const
	{
		static const graphics::SMaterial noDefault {};
		graphics::ApplyMaterialData(Entry.Data, Entry.PresentMask, Entry.bHasDefault ? Entry.Default : noDefault,
			[this, Id] (SAssetId64 Texture) { return TextureExists(Id, Texture); }, Entry.TextureIds, *Entry.Shared.GetRawIgnoringLifetime());
	}
};


namespace
{
CMaterialBridge* InstalledBridge = nullptr;
// Every SetMaterialBridge so far (GetMaterialBridgeInstallCount).
uint64 BridgeInstallCount = 0u;

// §8.8, §17 R2: the bridge, its live objects and the installed pointer are the main thread's - the slot table's bound one
// while a stage runs (any thread when none runs: tools and the bridge's unit tests).
bool IsMaterialThread () noexcept
{
	const CSlotTable* const table = CSlotTable::GetCurrent();
	return table == nullptr || !table->IsStarted() || table->IsMainThread();
}

// Decode's output for one material: the decoded data in a CAssetHeap block of its own (Blocks[1]; Blocks[0] keeps the
// Header chunk for Finalize's import table), worker-constructible (MaterialData.h), with the mask and the import table as
// authored (MakeAssetId64 of each import, in table order), which map the data's references to Finalize's canonical ids.
struct SDecodedMaterial
{
	graphics::SMaterialData Data;
	uint64 PresentMask = 0u;
	uint32 ImportCount = 0u;
	// Followed in the block by ImportCount SAssetId64 (GetAuthored).
};

constexpr uint32 DecodedMaterialAlign = alignof(SDecodedMaterial) < 16u ? 16u : static_cast<uint32>(alignof(SDecodedMaterial));
constexpr uint64 DecodedMaterialBytes = (sizeof(SDecodedMaterial) + alignof(SAssetId64) - 1u) / alignof(SAssetId64) * alignof(SAssetId64);

SAssetId64* GetAuthored (SDecodedMaterial& Decoded) noexcept
{
	return reinterpret_cast<SAssetId64*>(reinterpret_cast<uint8*>(&Decoded) + DecodedMaterialBytes);
}

EDecodeResult FailDecode (SDecodeOutput& Out, uint32 Code, FString Text)
{
	Out.ErrorCode = Code;
	Out.ErrorText = std::move(Text);
	return EDecodeResult::Failed;
}

EFinalizeResult FailFinalize (SFinalizeContext& Context, uint32 Code, FString Text)
{
	Context.ErrorCode = Code;
	Context.ErrorText = std::move(Text);
	return EFinalizeResult::Failed;
}

// The checks of a material's Header chunk (MaterialData.h's layout, decision 12); empty when it is one.
FString CheckMaterialHeader (const SCookedDataView& View, const reflect::STypeInfo& Info)
{
	if (View.Header.TypeVersion != graphics::MaterialTypeVersion)
	{
		return FString::Format("payload layout version {}, this build reads {}", View.Header.TypeVersion, graphics::MaterialTypeVersion);
	}
	if (!detail::IsCookedTypeIdOf(Info, View.Header.TypeId))
	{
		return FString::Format("the payload is of another type than {} (type id {:016x})", Info.Name, View.Header.TypeId);
	}
	if (View.Header.SchemaHash != GetCookedHashPrefix(Info.Schema.SchemaHashCook))
	{
		return FString::Format("the payload was cooked for another schema of {} (rebuild it)", Info.Name);
	}
	if (View.Header.LayoutHash != 0u)
	{
		return FString("a material's header names a layout");
	}
	if (View.Payload.size() < 8u)
	{
		return FString::Format("the payload holds {} bytes, less than its present mask", View.Payload.size());
	}
	return FString();
}

/**
 * The Loading and Failed placeholder of a material slot (decision 24): one engine-owned SMaterial whose GPU table values
 * equal the GPU scene's slot 0 (the neutral grey dielectric of CGpuScene::Update: base colour 0.8 grey, roughness 0.6,
 * metallic 0, no texture, no emission, opaque, IOR 1.5). Holds no string, so it allocates nothing.
 */
const graphics::SMaterial& GetMaterialPlaceholder () noexcept
{
	static const graphics::SMaterial placeholder = []
	{
		graphics::SMaterial material;
		material.DiffuseAlbedo = SColor(0.8f, 0.8f, 0.8f, 1.0f);
		material.Metallic = 0.0f;
		material.Roughness = 0.6f;
		material.NormalScale = 1.0f;
		material.OcclusionStrength = 1.0f;
		material.Emissive = SColor::Black;
		material.EmissiveIntensity = 0.0f;
		material.AlphaMode = graphics::EAlphaMode::Opaque;
		material.AlphaCutoff = 0.5f;
		material.bDoubleSided = false;
		material.SpecularFactor = 1.0f;
		material.Ior = 1.5f;
		material.Transmission = 0.0f;
		return material;
	}();
	return placeholder;
}

class CMaterialType final : public IAssetType
{
public:
	CMaterialType () noexcept
	{
		Info.Name = "frt.Material";
		Info.TypeVersion = graphics::MaterialTypeVersion;
		Info.Runtime = this;
		Info.DocumentType = "frt.Material";
		Info.DocumentBuilder = "Material";
	}

	const SAssetTypeInfo& GetInfo () const override { return Info; }

	// Worker, pure: the Header checked, the mask read, the stream read onto an SMaterialData in a block of its own with the
	// import table as authored (canonical ids need the catalog, which only Finalize has, decision 22).
	EDecodeResult Decode (const SDecodeInput& In, SDecodeOutput& Out) const override
	{
		if (In.Chunks.empty() || !In.Chunks[0].IsValid())
		{
			return FailDecode(Out, Load001, FString("the material has no header chunk"));
		}
		const reflect::STypeInfo* const info = reflect::CTypeRegistry::Get().Get(In.Type);
		if (info == nullptr || In.Type != reflect::core_types::Get().Material || info->Size != sizeof(graphics::SMaterialData))
		{
			return FailDecode(Out, Load001, FString::Format("{} is not frt.Material's registered data type", info != nullptr ? info->Name
				: FStringView("its type")));
		}
		SCookedDataView view;
		FString error;
		if (!ReadCookedDataChunk(In.Chunks[0].GetBytes(), view, &error))
		{
			return FailDecode(Out, Load001, std::move(error));
		}
		if (FString why = CheckMaterialHeader(view, *info); !why.IsEmpty())
		{
			return FailDecode(Out, Load001, std::move(why));
		}
		const uint64 mask = ReadCookedLe(view.Payload, 0u, 8u);
		if ((mask & ~graphics::MaterialAllLeavesMask) != 0u)
		{
			return FailDecode(Out, Load001, FString::Format("the present mask has bits past the {} leaves ({:016x})", graphics::MaterialLeafCount,
				mask));
		}

		CAssetHeap& heap = In.Heap != nullptr ? *In.Heap : CAssetHeap::Get();
		SAssetHeapBlock block = heap.Allocate(DecodedMaterialBytes + uint64 { view.ImportCount } * sizeof(SAssetId64), DecodedMaterialAlign,
			SAssetHeapTag { EAssetHeapClass::Decode, In.Tag.AssetType, In.Tag.LoadSet });
		if (!block.IsValid())
		{
			return FailDecode(Out, Load001, FString("no memory for the decoded material"));
		}
		SDecodedMaterial* const decoded = new (block.GetData()) SDecodedMaterial();
		decoded->PresentMask = mask;
		decoded->ImportCount = view.ImportCount;
		SAssetId64* const authored = GetAuthored(*decoded);
		for (uint32 i = 0u; i < view.ImportCount; ++i)
		{
			const SCookedImport import = view.GetImport(i);
			// A zero GUID names the material itself, never a texture: no texture leaf can hold it.
			authored[i] = import.Guid.IsValid() ? MakeAssetId64(SAssetId { import.Guid, import.SubId }) : SAssetId64 {};
		}
		const std::span<const uint8> stream = view.Payload.subspan(8u);
		if (reflect::ReadCooked(In.Type, stream, &decoded->Data, std::span<const SAssetId64>(authored, view.ImportCount)) != stream.size())
		{
			decoded->~SDecodedMaterial();
			return FailDecode(Out, Load004, FString::Format("the cooked payload of {} does not read (an import index outside its table of {}, or "
				"bytes the type cannot take)", info->Name, view.ImportCount));
		}
		// What the slot keeps once Finalize has run: the live object, whose bytes the bridge owns (decision 4).
		Out.ResidentBytes = sizeof(graphics::SMaterial);
		Out.Values[0] = view.ImportCount;
		Out.Blocks.push_back(In.Chunks[0]);
		Out.Blocks.push_back(std::move(block));
		return EDecodeResult::Ok;
	}

	// Main thread: the canonical texture ids, the bridge entry and the live object recomputed (decisions 3, 4, 10); the
	// decoded block freed before returning; the payload is the live object.
	EFinalizeResult Finalize (SFinalizeContext& Context, SDecodeOutput&& In, void*& InOutPayload) const override
	{
		CMaterialBridge* const bridge = GetInstalledMaterialBridge();
		if (In.Blocks.size() < 2u || !In.Blocks[1].IsValid())
		{
			return FailFinalize(Context, Load001, FString("the decoded material is gone"));
		}
		SAssetHeapBlock block = std::move(In.Blocks[1]);
		SDecodedMaterial& decoded = *static_cast<SDecodedMaterial*>(block.GetData());
		const auto release = [&]
		{
			decoded.~SDecodedMaterial();
			block.Reset();
			In.Blocks.clear();
		};
		if (bridge == nullptr)
		{
			release();
			return FailFinalize(Context, Load001, FString("no material bridge is installed (the asset stage installs one)"));
		}
		SCookedDataView view;
		if (!ReadCookedDataChunk(In.Blocks[0].GetBytes(), view) || view.ImportCount != decoded.ImportCount)
		{
			release();
			return FailFinalize(Context, Load001, FString("the decoded header is gone"));
		}

		// Each reference the data holds as authored becomes the canonical id its import resolves to (decision 22); one the
		// catalog does not know keeps its authored id and is a decided texture with no record (M8 decision 11).
		std::vector<SAssetId64> canonical;
		detail::ResolveCookedImports(Context, view, canonical);
		const SAssetId64* const authored = GetAuthored(decoded);
		std::vector<SAssetId64> missing;
		const auto toCanonical = [&] (assets::TSoftAssetRef<graphics::STexture>& Ref)
		{
			if (!Ref.Id.IsValid())
			{
				return;
			}
			for (uint32 i = 0u; i < decoded.ImportCount; ++i)
			{
				if (authored[i] == Ref.Id)
				{
					const SCookedImport import = view.GetImport(i);
					Ref.Id = canonical[i];
					if (import.Guid.IsValid() && !Context.ResolveId(SAssetId { import.Guid, import.SubId }).IsValid())
					{
						missing.push_back(Ref.Id);
					}
					return;
				}
			}
		};
		graphics::SMaterialData data = decoded.Data;
		const uint64 mask = decoded.PresentMask;
		toCanonical(data.Albedo.Texture);
		toCanonical(data.Emissive.Texture);
		toCanonical(data.MetallicRoughnessTexture);
		toCanonical(data.Normal.Texture);
		toCanonical(data.Occlusion.Texture);
		release();

		const std::array<SAssetId64, graphics::MaterialTextureCount> textureIds = graphics::GetMaterialTextureIds(data);
		CMaterialBridge::SImpl& state = CMaterialBridge::SImpl::Of(*bridge);
		if (missing.empty())
		{
			state.MissingTextures.erase(Context.Id.Value);
		}
		else
		{
			state.MissingTextures[Context.Id.Value] = std::move(missing);
		}
		memory::TRefShared<graphics::SMaterial> live = bridge->ApplyAsset(Context.Id, data, mask, textureIds);
		InOutPayload = live.GetRawIgnoringLifetime();
		return EFinalizeResult::Done;
	}

	// The CpuData charge goes with the slot (the pool drops it); the bridge entry and the live object stay (decision 4),
	// unless the ABA test's seam asks the installed bridge to drop them.
	void Unload (void* /*Payload*/, SUnloadContext& Context) const override
	{
		if (CMaterialBridge* const bridge = GetInstalledMaterialBridge())
		{
			CMaterialBridge::SImpl& state = CMaterialBridge::SImpl::Of(*bridge);
			if (state.bUnloadDropsLive)
			{
				state.DropEntry(Context.Id.Value);
			}
		}
	}

	const void* GetPlaceholder (EPlaceholder /*Kind*/, reflect::TypeId /*Type*/, reflect::TypeId /*RowType*/) const override
	{
		return &GetMaterialPlaceholder();
	}

	IResidencyPool* GetPool () const override { return GetDataTypesPool(); }

	uint64 GetReloadCost (const void* Payload) const override { return Payload != nullptr ? sizeof(graphics::SMaterial) : 0u; }

private:
	SAssetTypeInfo Info;
};
}


const IAssetType& GetMaterialAssetType () noexcept
{
	static const CMaterialType type;
	return type;
}


CMaterialBridge::CMaterialBridge ()
	: Impl(std::make_unique<SImpl>())
{
}

CMaterialBridge::~CMaterialBridge () = default;

memory::TRefShared<graphics::SMaterial> CMaterialBridge::RegisterDefault (SAssetId64 Id, const graphics::SMaterial& Default,
	const std::filesystem::path& SourcePath)
{
	frt_assert(IsMaterialThread());
	SMaterialBridgeEntry& entry = Impl->Entries[Id.Value];
	if (!entry.Shared)
	{
		// The live object, filled with the default (its derived state, its name) until the first Finalize decides more.
		graphics::SMaterial live;
		live.SourcePath = SourcePath;
		Impl->SetLive(Id.Value, entry, memory::NewShared<graphics::SMaterial>(std::move(live)));
		entry.Default = Default;
		entry.bHasDefault = true;
		Impl->Recompute(Id.Value, entry);
		return entry.Shared;
	}
	graphics::SMaterial& live = *entry.Shared.GetRawIgnoringLifetime();
	if (live.SourcePath.empty())
	{
		live.SourcePath = SourcePath;
	}
	if (!entry.bHasDefault)
	{
		// A handle loaded it first, with no default: this one is the first, and re-applies at once.
		entry.Default = Default;
		entry.bHasDefault = true;
		Impl->Recompute(Id.Value, entry);
	}
	return entry.Shared;
}

memory::TRefShared<graphics::SMaterial> CMaterialBridge::ApplyAsset (SAssetId64 Id, const graphics::SMaterialData& Data, uint64 PresentMask,
	std::span<const SAssetId64> TextureIds)
{
	frt_assert(IsMaterialThread());
	frt_assert(TextureIds.empty() || TextureIds.size() == graphics::MaterialTextureCount);
	SMaterialBridgeEntry& entry = Impl->Entries[Id.Value];
	if (!entry.Shared)
	{
		Impl->SetLive(Id.Value, entry, memory::NewShared<graphics::SMaterial>());
	}
	entry.Data = Data;
	entry.PresentMask = PresentMask;
	if (TextureIds.empty())
	{
		const std::array<SAssetId64, graphics::MaterialTextureCount> authored = graphics::GetMaterialTextureIds(Data);
		entry.TextureIds.assign(authored.begin(), authored.end());
	}
	else
	{
		entry.TextureIds.assign(TextureIds.begin(), TextureIds.end());
	}
	Impl->Recompute(Id.Value, entry);
	return entry.Shared;
}

memory::TRefShared<graphics::SMaterial> CMaterialBridge::FindLive (SAssetId64 Id) const
{
	const auto it = Impl->Entries.find(Id.Value);
	return it != Impl->Entries.end() ? it->second.Shared : memory::TRefShared<graphics::SMaterial> {};
}

const SMaterialBridgeEntry* CMaterialBridge::GetEntry (SAssetId64 Id) const
{
	const auto it = Impl->Entries.find(Id.Value);
	return it != Impl->Entries.end() ? &it->second : nullptr;
}

const SMaterialBridgeEntry* CMaterialBridge::FindByLive (const graphics::SMaterial* Live) const
{
	if (Live == nullptr)
	{
		return nullptr;
	}
	const auto it = Impl->IdsByLive.find(Live);
	return it != Impl->IdsByLive.end() ? GetEntry(SAssetId64 { it->second }) : nullptr;
}

void CMaterialBridge::ForEachLive (TFunctionRef<void (SAssetId64 Id, const SMaterialBridgeEntry& Entry)> Visit) const
{
	for (const auto& [id, entry] : Impl->Entries)
	{
		if (entry.Shared)
		{
			Visit(SAssetId64 { id }, entry);
		}
	}
}

bool CMaterialBridge::IsEmpty () const
{
	for (const auto& [id, entry] : Impl->Entries)
	{
		if (entry.Shared)
		{
			return false;
		}
	}
	return true;
}

void CMaterialBridge::SetUnloadDropsLiveForTest (bool bDrop) noexcept
{
	Impl->bUnloadDropsLive = bDrop;
}


void SetMaterialBridge (CMaterialBridge* Bridge) noexcept
{
	frt_assert(IsMaterialThread());
	InstalledBridge = Bridge;
	++BridgeInstallCount;
}

CMaterialBridge* GetInstalledMaterialBridge () noexcept
{
	return InstalledBridge;
}

uint64 GetMaterialBridgeInstallCount () noexcept
{
	return BridgeInstallCount;
}
}
