#include "Assets/Types/MaterialType.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <new>
#include <optional>
#include <utility>
#include <vector>

#include "Asserts.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Types/CookedContainer.h"
#include "Assets/Types/DataAssetType.h"
#include "Graphics/Render/MaterialApply.h"
#include "Memory/Memory.h"
#include "Reflect/CookedWriter.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"


// frt.Material's loader (MaterialType.h; AssetManager-Design §14.1, §8.5, §8.9, §9.1; M7 decisions 3, 10, 12, 22-24; M8
// decision 11: a decided texture is its id; M9a decisions 4, 33, 35: the payload is the SMaterial, a reload swaps it).
namespace frt::assets
{
namespace
{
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


constexpr uint32 DecodedMaterialAlign =
	alignof(SDecodedMaterial) < 16u ? 16u : static_cast<uint32>(alignof(SDecodedMaterial));
constexpr uint64 DecodedMaterialBytes =
	(sizeof(SDecodedMaterial) + alignof(SAssetId64) - 1u) / alignof(SAssetId64) * alignof(SAssetId64);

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

// The payload's Name (decision 4; dev builds, which keep slot names): a document's file stem ("floor_mat0"), a model
// material's "<model stem>:<label>" ("Duck:blinn3-fx"), a transient's generator; empty in Release.
FString MaterialNameOf (HAsset Slot)
{
#if FRT_WITH_DEV_TOOLS
	const CSlotTable* const table = CSlotTable::GetCurrent();
	const FStringView debugName = table != nullptr ? table->GetDebugName(Slot) : FStringView();
	if (!debugName.StartsWith('/'))
	{
		return FString(debugName);
	}
	FStringView path = debugName;
	FStringView label;
	if (const uint32 hash = debugName.Find('#'); hash != FStringView::NotFound)
	{
		path = debugName.Left(hash);
		label = debugName.RightChop(hash + 1u);
		if (label.StartsWith(FStringView("material:")))
		{
			label = label.RightChop(9u);
		}
	}
	FStringView stem = path;
	if (const uint32 slash = stem.FindLast('/'); slash != FStringView::NotFound)
	{
		stem = stem.RightChop(slash + 1u);
	}
	if (const uint32 dot = stem.Find('.'); dot != FStringView::NotFound && dot > 0u)
	{
		stem = stem.Left(dot);
	}
	return label.IsEmpty() ? FString(stem) : FString::Format("{}:{}", stem, label);
#else
	(void)Slot;
	return FString();
#endif
}

// The checks of a material's Header chunk (MaterialData.h's layout, decision 12); empty when it is one.
FString CheckMaterialHeader (const SCookedDataView& View, const reflect::STypeInfo& Info)
{
	if (View.Header.TypeVersion != graphics::MaterialTypeVersion)
	{
		return FString::Format(
			"payload layout version {}, this build reads {}", View.Header.TypeVersion, graphics::MaterialTypeVersion);
	}
	if (!detail::IsCookedTypeIdOf(Info, View.Header.TypeId))
	{
		return FString::Format(
			"the payload is of another type than {} (type id {:016x})", Info.Name, View.Header.TypeId);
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

	virtual const SAssetTypeInfo& GetInfo () const override { return Info; }

	// Worker, pure: the Header checked, the mask read, the stream read onto an SMaterialData in a block of its own with the
	// import table as authored (canonical ids need the catalog, which only Finalize has, decision 22).
	virtual EDecodeResult Decode (const SDecodeInput& In, SDecodeOutput& Out) const override
	{
		if (In.Chunks.empty() || !In.Chunks[0].IsValid())
		{
			return FailDecode(Out, Load001, FString("the material has no header chunk"));
		}
		const reflect::STypeInfo* const info = reflect::CTypeRegistry::Get().Get(In.Type);
		if (info == nullptr || In.Type != reflect::core_types::Get().Material
			|| info->Size != sizeof(graphics::SMaterialData))
		{
			return FailDecode(
				Out, Load001,
				FString::Format(
					"{} is not frt.Material's registered data type",
					info != nullptr ? info->Name : FStringView("its type")));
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
			return FailDecode(
				Out, Load001,
				FString::Format(
					"the present mask has bits past the {} leaves ({:016x})", graphics::MaterialLeafCount, mask));
		}

		CAssetHeap& heap = In.Heap != nullptr ? *In.Heap : CAssetHeap::Get();
		SAssetHeapBlock block = heap.Allocate(
			DecodedMaterialBytes + uint64 { view.ImportCount } * sizeof(SAssetId64), DecodedMaterialAlign,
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
		if (reflect::ReadCooked(
			In.Type, stream, &decoded->Data, std::span<const SAssetId64>(authored, view.ImportCount)) != stream.size())
		{
			decoded->~SDecodedMaterial();
			return FailDecode(
				Out, Load004,
				FString::Format(
					"the cooked payload of {} does not read (an import index outside its table of {}, or "
					"bytes the type cannot take)",
					info->Name, view.ImportCount));
		}
		// No CAssetHeap bytes stay with the slot: Finalize frees the decoded block and makes the payload on the TLSF pool,
		// which the manager's TLSF delta around Finalize charges (AssetType.h's SDecodeOutput, §8.7).
		Out.ResidentBytes = 0u;
		Out.Values[0] = view.ImportCount;
		Out.Blocks.push_back(In.Chunks[0]);
		Out.Blocks.push_back(std::move(block));
		return EDecodeResult::Ok;
	}

	// Main thread: the canonical texture ids (decision 22), the payload made from the asset over SMaterial{}'s values (M9a
	// decision 4), the decoded block freed before returning.
	virtual EFinalizeResult Finalize (SFinalizeContext& Context, SDecodeOutput&& In, void*& InOutPayload) const override
	{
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
		SCookedDataView view;
		if (!ReadCookedDataChunk(In.Blocks[0].GetBytes(), view) || view.ImportCount != decoded.ImportCount)
		{
			release();
			return FailFinalize(Context, Load001, FString("the decoded header is gone"));
		}
		if (memory::DefaultPool::GetPrimaryInstance() == nullptr)
		{
			release();
			return FailFinalize(Context, Load001, FString("no TLSF pool holds payloads on this thread"));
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

		// The payload (decision 4): what the asset decides over SMaterial{}'s values, each decided texture its canonical id,
		// UseBaseColorTexture set when the base colour id has a record.
		const std::array<SAssetId64, graphics::MaterialTextureCount> textureIds = graphics::GetMaterialTextureIds(data);
		graphics::SMaterial* const payload = memory::NewUnmanaged<graphics::SMaterial>();
		graphics::ApplyMaterialData(data, mask, [&missing] (SAssetId64 Texture)
		{
			return std::find(missing.begin(), missing.end(), Texture) == missing.end();
		}, textureIds, MaterialNameOf(Context.Slot).View(), *payload);
		InOutPayload = payload;
		return EFinalizeResult::Done;
	}

	// The payload is freed whoever unloads it: the slot's own, a swap's old payload (bSwapped, decision 33) or a shadow's
	// that was never swapped in. The CpuData charge goes with the slot (the pool drops it).
	virtual void Unload (void* Payload, SUnloadContext& /*Context*/) const override
	{
		if (Payload == nullptr)
		{
			return;
		}
		auto* const material = static_cast<graphics::SMaterial*>(Payload);
		material->~SMaterial();
		memory::DestroyUnmanaged(material);
	}

	virtual const void* GetPlaceholder (
		EPlaceholder /*Kind*/,
		reflect::TypeId /*Type*/,
		reflect::TypeId /*RowType*/) const override
	{
		return &GetMaterialPlaceholder();
	}

	virtual IResidencyPool* GetPool () const override { return GetDataTypesPool(); }

	virtual uint64 GetReloadCost (const void* Payload) const override
	{
		return Payload != nullptr ? sizeof(graphics::SMaterial) : 0u;
	}

private:
	SAssetTypeInfo Info;
};
}


const IAssetType& GetMaterialAssetType () noexcept
{
	static const CMaterialType type;
	return type;
}


SAssetHeapBlock MakeTransientMaterialChunk (const graphics::SMaterial& Material, const ICatalog* Catalog)
{
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	const reflect::TypeId type = reflect::core_types::Get().Material;
	const reflect::STypeInfo* const info = registry.Get(type);
	if (info == nullptr || info->Size != sizeof(graphics::SMaterialData))
	{
		return {};
	}
	// Every leaf decided, each the material's value (a texture null: a transient names no import).
	graphics::SMaterialData data;
	data.Albedo.Color = Material.DiffuseAlbedo;
	data.Metallic = Material.Metallic;
	data.Roughness = Material.Roughness;
	data.Emissive.Color = Material.Emissive;
	data.Emissive.Intensity = Material.EmissiveIntensity;
	data.Normal.Scale = Material.NormalScale;
	data.Occlusion.Strength = Material.OcclusionStrength;
	data.Alpha.Mode = Material.AlphaMode;
	data.Alpha.Cutoff = Material.AlphaCutoff;
	data.bDoubleSided = Material.bDoubleSided;
	data.Specular.Factor = Material.SpecularFactor;
	data.Specular.Ior = Material.Ior;
	data.Specular.Transmission = Material.Transmission;
	// The textures (decision 5): each id the catalog names persistently, as an import of the chunk's table in first-use order;
	// the writer's sink answers each reference with its import's index. A retired id (an alias) resolves first, as a cooked
	// document's import does (decision 22): FindAssetId takes canonical ids only, and the transient names the canonical one.
	std::vector<SCookedImport> imports;
	std::vector<SAssetId64> importIds;
	const auto keep = [&] (const TSoftAssetRef<graphics::STexture>& From, TSoftAssetRef<graphics::STexture>& To)
	{
		const SAssetId64 canonical =
			From.Id.IsValid() && Catalog != nullptr ? Catalog->ResolveAlias(From.Id) : SAssetId64 {};
		const std::optional<SAssetId> persistent = canonical.IsValid() ? Catalog->FindAssetId(canonical) : std::nullopt;
		if (!persistent.has_value() || !persistent->Guid.IsValid())
		{
			return;   // no import to give: null, as a document's texture with no record would resolve to nothing
		}
		To.Id = canonical;
		if (std::find(importIds.begin(), importIds.end(), canonical) == importIds.end())
		{
			importIds.push_back(canonical);
			imports.push_back(SCookedImport { persistent->Guid, persistent->SubId });
		}
	};
	keep(Material.BaseColorTexture, data.Albedo.Texture);
	keep(Material.EmissiveTexture, data.Emissive.Texture);
	keep(Material.MetallicRoughnessTexture, data.MetallicRoughnessTexture);
	keep(Material.NormalTexture, data.Normal.Texture);
	keep(Material.OcclusionTexture, data.Occlusion.Texture);
	reflect::cooked::SReferenceSink sink;
	sink.User = &importIds;
	sink.ImportIndex = [] (void* User, SAssetId64 Target, EDepFlags /*Flags*/) -> uint32
	{
		const std::vector<SAssetId64>& ids = *static_cast<const std::vector<SAssetId64>*>(User);
		return static_cast<uint32>(std::find(ids.begin(), ids.end(), Target) - ids.begin());   // every kept texture is listed
	};

	// MaterialData.h's payload: the present mask, little endian, then the cooked stream.
	std::vector<uint8> payload(8u);
	const uint64 mask = graphics::MaterialAllLeavesMask;
	for (uint32 i = 0u; i < 8u; ++i)
	{
		payload[i] = static_cast<uint8>(mask >> (8u * i));
	}
	if (!reflect::cooked::WriteValue(registry, type, &data, reflect::cooked::EVariant::Cook, sink, payload))
	{
		return {};
	}
	SCookedDataHeader header;
	header.TypeVersion = graphics::MaterialTypeVersion;
	header.TypeId = GetCookedTypeId(info->Name);
	header.SchemaHash = GetCookedHashPrefix(info->Schema.SchemaHashCook);
	std::vector<uint8> chunk;
	WriteCookedDataChunk(header, imports, payload, chunk);
	SAssetHeapBlock block = CAssetHeap::Get().Allocate(
		chunk.size(), 16u,
		SAssetHeapTag { EAssetHeapClass::Decode, static_cast<uint16>(EAssetTypeIndex::Material), 0u });
	if (block.IsValid())
	{
		std::memcpy(block.GetData(), chunk.data(), chunk.size());
	}
	return block;
}
}
