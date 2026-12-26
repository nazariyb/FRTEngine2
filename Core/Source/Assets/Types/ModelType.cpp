#include "Assets/Types/ModelType.h"

#include <cstring>
#include <span>
#include <utility>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Types/MeshTypes.h"
#include "BuildConfig.h"
#include "Graphics/Mesh.h"
#include "Graphics/Model.h"
#include "Memory/Memory.h"
#include "Reflect/TypeRegistry.h"


// frt.Model's loader (ModelType.h; AssetManager-Design §6.2, §8.5, §8.9, §9.1; M9a decisions 2, 21, 33, 36; pieces S0b and
// R9b).
//
// Decode (a worker) checks the Header chunk through ReadCookedModel - the container (type, version, no bulk entry, no hash),
// the payload's size for its material count, every import index inside the import table, no node table - and that no bulk
// chunk came with it, then makes one block for the model's material handles, filled by Finalize. Finalize (the main thread)
// reads the import table again and resolves each import the payload indexes - the mesh, then each Assimp material in
// index order - as the data types resolve theirs (DataAssetType.h's ResolveCookedImports: a zero GUID is the model itself,
// its slot's GUID with the import's sub-id; any other id through SFinalizeContext::ResolveId, the catalog's alias index),
// and takes the slot of each through FindSlot: the slots the manager pinned for the load (decision 2: the payload's
// handles name them, and the revive rule keys on the slots FindSlot gave, so a Cached model whose mesh was made again in
// another slot loads again in its own). A slot is taken in whatever state it is in: a Failed material's handle serves that
// material's Failed placeholder. A material import that names no slot keeps a null handle (the GPU scene draws the
// default material for it, as for an out-of-range MaterialIndex); a mesh import that names no slot fails the model, which
// would draw nothing. A slot of another type than its import's role (a malformed import table naming the mesh as a
// material, say) fails the model too, naming the import: its payload would be read as the role's (the GPU scene reads a
// material handle's payload as an SMaterial). A slot with no type at all - the Failed slot of an id no catalog holds, whose
// own failure logged it - is no mismatch. The payload, graphics::SRenderModel (Graphics/Model.h), lives in TLSF, its
// Materials a TAssetSpan over Decode's block. Unload frees it; a model holds no GPU data (its slots are CpuData, its
// mesh's pool is the mesh's). A model that cannot load is LOAD001 in dev builds and LOAD003 in a package (§13.4), and its
// slot serves the Failed placeholder, a model with no mesh and no material, as Loading does (decision 36).
namespace frt::assets
{
namespace
{
constexpr uint32 ModelLoadFailure = FRT_WITH_DEV_TOOLS ? Load001 : Load003;

using SMaterialHandle = TAssetHandle<graphics::SMaterial>;

// Decode's output blocks: the Header (its import table, read again by Finalize), then the material handles (empty for a
// model with no material).
enum EDecodedBlock : uint32
{
	HeaderBlock,
	HandlesBlock,
	DecodedBlockCount,
};

EDecodeResult FailDecode (SDecodeOutput& Out, FString Text)
{
	Out.ErrorCode = ModelLoadFailure;
	Out.ErrorText = std::move(Text);
	return EDecodeResult::Failed;
}

EFinalizeResult FailFinalize (SFinalizeContext& Context, FString Text)
{
	Context.ErrorCode = ModelLoadFailure;
	Context.ErrorText = std::move(Text);
	return EFinalizeResult::Failed;
}

[[nodiscard]] std::span<const uint8> BytesOf (const SAssetHeapBlock& Block) noexcept
{
	return std::span<const uint8>(static_cast<const uint8*>(Block.GetData()), static_cast<size_t>(Block.GetSize()));
}

// Empty when Slot may serve as a T (its type is T's, or it has none: a reference that resolves to nothing); else what it is.
template <typename T>
[[nodiscard]] FString DescribeWrongType (HAsset Slot)
{
	const CSlotTable* const table = CSlotTable::GetCurrent();
	const reflect::TypeId type = table != nullptr ? table->GetType(Slot) : reflect::InvalidTypeId;
	if (type == reflect::InvalidTypeId || type == detail::TRefTypeIds<T>::GetType())
	{
		return FString();
	}
	const reflect::STypeInfo* const info = reflect::CTypeRegistry::Get().Get(type);
	return FString::Format(
		"an asset of type {}, not {}", info != nullptr ? info->Name : FStringView("an unregistered type"),
		reflect::TTypeTraits<T>::Name);
}

[[nodiscard]] FString DescribeImport (uint32 Index, const SCookedImport& Import)
{
	return FString::Format(
		"import {}: {}, sub-id {:016x}", Index, Import.Guid.IsValid() ? Import.Guid.ToString() : FString("this asset"),
		Import.SubId);
}


// Finalize's imports, resolved as authored (decision 22) and taken through FindSlot (decision 2).
class CImportResolver
{
public:
	explicit CImportResolver (const SFinalizeContext& InContext) noexcept
		: Context(InContext)
	{}

	// The canonical id Import names, or invalid when none can be known.
	[[nodiscard]] SAssetId64 Resolve (const SCookedImport& Import)
	{
		SAssetId authored { Import.Guid, Import.SubId };
		if (!authored.Guid.IsValid())
		{
			// This asset: its own GUID from its slot; without one the manager answers sub-id 0 (the asset itself) alone.
			authored.Guid = GetSelf();
			if (!authored.Guid.IsValid())
			{
				return Context.ResolveId(SAssetId { SGuid {}, Import.SubId });
			}
		}
		const SAssetId64 canonical = Context.ResolveId(authored);
		return canonical.IsValid() ? canonical : MakeAssetId64(authored);
	}

	[[nodiscard]] HAsset FindSlot (const SCookedImport& Import)
	{
		const SAssetId64 canonical = Resolve(Import);
		return canonical.IsValid() ? Context.FindSlot(canonical) : HAsset {};
	}

private:
	[[nodiscard]] SGuid GetSelf ()
	{
		if (!bSelfKnown)
		{
			const CSlotTable* const table = CSlotTable::GetCurrent();
			Self = table != nullptr ? table->GetAssetId(Context.Slot).Guid : SGuid {};
			bSelfKnown = true;
		}
		return Self;
	}

	const SFinalizeContext& Context;
	SGuid Self;
	bool bSelfKnown = false;
};


class CModelType final : public IAssetType
{
public:
	CModelType () noexcept
	{
		Info.Name = ModelTypeName;
		Info.TypeVersion = ModelTypeVersion;
		Info.Runtime = this;
	}

	virtual const SAssetTypeInfo& GetInfo () const override { return Info; }

	virtual EDecodeResult Decode (const SDecodeInput& In, SDecodeOutput& Out) const override
	{
		if (In.Chunks.empty() || !In.Chunks[0].IsValid())
		{
			return FailDecode(Out, FString("the model has no header chunk"));
		}
		if (In.Chunks.size() != 1u)
		{
			return FailDecode(
				Out, FString::Format("{} bulk chunk(s) were read, a model has none", In.Chunks.size() - 1u));
		}
		SCookedModel model;
		FString error;
		if (!ReadCookedModel(BytesOf(In.Chunks[0]), model, error))
		{
			return FailDecode(Out, FString::Format("its header is no cooked model: {}", error));
		}
		const uint64 materialCount = model.MaterialImports.size();
		SAssetHeapBlock handles;
		if (materialCount != 0u)
		{
			if (In.Heap == nullptr)
			{
				return FailDecode(Out, FString("no heap to decode into"));
			}
			const uint64 bytes = materialCount * sizeof(SMaterialHandle);
			handles = In.Heap->Allocate(
				bytes, 16u, SAssetHeapTag { EAssetHeapClass::Decode, In.Tag.AssetType, In.Tag.LoadSet });
			if (!handles.IsValid())
			{
				return FailDecode(Out, FString::Format("no memory for the model's {} material handles", materialCount));
			}
			std::memset(handles.GetData(), 0, static_cast<size_t>(bytes));   // null handles until Finalize resolves them
		}
		Out.Blocks.clear();
		Out.Blocks.push_back(In.Chunks[0]);
		Out.Blocks.push_back(std::move(handles));
		Out.Values[0] = materialCount;
		Out.ResidentBytes = Out.Blocks[HandlesBlock].IsValid() ? Out.Blocks[HandlesBlock].GetSize() : 0u;
		return EDecodeResult::Ok;
	}

	virtual EFinalizeResult Finalize (SFinalizeContext& Context, SDecodeOutput&& In, void*& InOutPayload) const override
	{
		if (In.Blocks.size() != DecodedBlockCount || !In.Blocks[HeaderBlock].IsValid())
		{
			return FailFinalize(Context, FString("the decoded model is gone"));
		}
		SCookedModel model;
		FString error;
		if (!ReadCookedModel(BytesOf(In.Blocks[HeaderBlock]), model, error))
		{
			return FailFinalize(Context, FString::Format("its header is no cooked model: {}", error));
		}
		const uint64 materialCount = model.MaterialImports.size();
		if (materialCount != In.Values[0] || (materialCount != 0u) != In.Blocks[HandlesBlock].IsValid())
		{
			return FailFinalize(Context, FString("the decoded model's material handles are not its header's"));
		}
		if (memory::DefaultPool::GetPrimaryInstance() == nullptr)
		{
			return FailFinalize(Context, FString("no TLSF pool holds payloads on this thread"));
		}

		CImportResolver imports(Context);
		const SCookedImport& meshImport = model.Imports[model.MeshImport];
		const HAsset mesh = imports.FindSlot(meshImport);
		if (!mesh.IsValid())
		{
			return FailFinalize(
				Context,
				FString::Format(
					"its mesh ({}) is no asset this load holds", DescribeImport(model.MeshImport, meshImport)));
		}
		if (FString wrong = DescribeWrongType<graphics::SMesh>(mesh); !wrong.IsEmpty())
		{
			return FailFinalize(
				Context, FString::Format("its mesh ({}) is {}", DescribeImport(model.MeshImport, meshImport), wrong));
		}
		if (materialCount != 0u)
		{
			auto* const handles = static_cast<SMaterialHandle*>(In.Blocks[HandlesBlock].GetData());
			for (uint64 i = 0u; i < materialCount; ++i)
			{
				const SCookedImport& import = model.Imports[model.MaterialImports[i]];
				const HAsset material = imports.FindSlot(import);
				if (FString wrong = material.IsValid() ? DescribeWrongType<graphics::SMaterial>(material) : FString();
					!wrong.IsEmpty())
				{
					std::memset(handles, 0, static_cast<size_t>(materialCount * sizeof(SMaterialHandle)));
					return FailFinalize(
						Context,
						FString::Format(
							"its material {} ({}) is {}", i, DescribeImport(model.MaterialImports[i], import), wrong));
				}
				handles[i] = SMaterialHandle { material };
			}
		}

		graphics::SRenderModel* const payload = memory::NewUnmanaged<graphics::SRenderModel>();
		payload->Mesh = TAssetHandle<graphics::SMesh> { mesh };
		payload->Materials = MakeAssetSpan<SMaterialHandle>(In.Blocks[HandlesBlock], 0u, materialCount);
		In.Blocks.clear();   // the Header goes; the handles' block is the payload's
		InOutPayload = payload;
		return EFinalizeResult::Done;
	}

	virtual void Unload (void* Payload, SUnloadContext& /*Context*/) const override
	{
		if (Payload == nullptr)
		{
			return;
		}
		auto* const model = static_cast<graphics::SRenderModel*>(Payload);
		model->~SRenderModel();
		memory::DestroyUnmanaged(model);
	}

	virtual const void* GetPlaceholder (
		EPlaceholder /*Kind*/,
		reflect::TypeId /*Type*/,
		reflect::TypeId /*RowType*/) const override
	{
		// Loading and Failed alike, a model with no mesh and no material (decision 36): it draws nothing.
		static const graphics::SRenderModel placeholder {};
		return &placeholder;
	}

	// CpuData: a model holds no GPU data (its mesh does).
	virtual IResidencyPool* GetPool () const override { return nullptr; }

	virtual uint64 GetReloadCost (const void* Payload) const override
	{
		return Payload != nullptr
			? uint64 { static_cast<const graphics::SRenderModel*>(Payload)->Materials.size() } * sizeof(SMaterialHandle)
			: 0u;
	}

private:
	SAssetTypeInfo Info;
};
}


const IAssetType& GetModelAssetType () noexcept
{
	static const CModelType type;
	return type;
}
}
