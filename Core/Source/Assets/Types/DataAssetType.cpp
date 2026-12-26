#include "Assets/Types/DataAssetType.h"

#include <atomic>
#include <new>

#include "Asserts.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Types/CookedContainer.h"
#include "Log/Log.h"
#include "Reflect/CookedWriter.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"


// The loader of data assets (DataAssetType.h).
namespace frt::assets
{
namespace
{
std::atomic<IResidencyPool*> GDataTypesPool { nullptr };

// The instance sits HolderBytes into its block, after this holder (so a type aligned up to HolderBytes is aligned).
constexpr uint32 HolderBytes = 64u;


struct SDataAssetHolder
{
	SAssetHeapBlock Self;   // the block itself, from Finalize on (empty for a worker-built payload not published yet)
	uint64 Bytes = 0u;      // the block's size: the payload's resident bytes
	reflect::TypeId Type = reflect::InvalidTypeId;
};


static_assert(sizeof(SDataAssetHolder) <= HolderBytes && alignof(SDataAssetHolder) <= HolderBytes);

SDataAssetHolder* GetHolder (const void* Payload) noexcept
{
	return reinterpret_cast<SDataAssetHolder*>(static_cast<uint8*>(const_cast<void*>(Payload)) - HolderBytes);
}

EDecodeResult FailDecode (SDecodeOutput& Out, uint32 Code, FString Text)
{
	Out.ErrorCode = Code;
	Out.ErrorText = std::move(Text);
	return EDecodeResult::Failed;
}

// Whether this build can construct an instance of Info in a holder's block: bound, with a descriptor, aligned up to
// HolderBytes.
bool IsConstructible (const reflect::STypeInfo& Info) noexcept
{
	return Info.bBound && Info.Desc != nullptr && Info.Desc->Construct != nullptr && Info.Alignment <= HolderBytes
		&& Info.Size != 0u;
}

// The block an instance of Info lives in (its holder first), allocated as Tag (a payload of the slot's asset type and load
// set); empty when the type cannot be constructed or the block cannot be had.
SAssetHeapBlock AllocateInstance (const reflect::STypeInfo& Info, CAssetHeap& Heap, const SAssetHeapTag& Tag)
{
	return IsConstructible(Info) ? Heap.Allocate(HolderBytes + Info.Size, HolderBytes, Tag) : SAssetHeapBlock {};
}

// A new instance of Info in Block (AllocateInstance's), default-constructed, its holder filled; null when the type cannot be
// constructed or Block cannot hold it.
void* ConstructInstance (const reflect::STypeInfo& Info, const SAssetHeapBlock& Block)
{
	if (!IsConstructible(Info) || Block.GetSize() < HolderBytes + Info.Size)
	{
		return nullptr;
	}
	uint8* const data = static_cast<uint8*>(Block.GetData());
	SDataAssetHolder* const holder = new (data) SDataAssetHolder();
	holder->Bytes = Block.GetSize();
	holder->Type = Info.Id;
	void* const instance = data + HolderBytes;
	Info.Desc->Construct(instance);
	return instance;
}

// Destroys an instance ConstructInstance made, with its type's code when it is bound, and drops the holder's own reference.
void DestroyInstance (void* Instance) noexcept
{
	SDataAssetHolder* const holder = GetHolder(Instance);
	const reflect::STypeInfo* const info = reflect::CTypeRegistry::Get().Get(holder->Type);
	if (info != nullptr && info->bBound && info->Desc != nullptr && info->Desc->Destruct != nullptr)
	{
		info->Desc->Destruct(Instance);
	}
	else
	{
		log::Warning(
			log::Assets, "a payload of {} is freed without its destructor: its type is not bound",
			info != nullptr ? info->Name : FStringView("an unregistered type"));
	}
	SAssetHeapBlock self = std::move(holder->Self);
	holder->~SDataAssetHolder();
	self.Reset();
}

// The checks of a data asset's Header chunk against the registry's Type; empty when it is one.
FString CheckDataHeader (const SCookedDataView& View, const reflect::STypeInfo& Info)
{
	if (View.Header.TypeVersion != DataAssetTypeVersion)
	{
		return FString::Format(
			"payload layout version {}, this build reads {}", View.Header.TypeVersion, DataAssetTypeVersion);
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
		return FString("a data asset's header names a layout");
	}
	return FString();
}


class CDataAssetType final : public IAssetType
{
public:
	// The asset type InInfo describes: this fills in what every data asset has in common.
	explicit CDataAssetType (const SAssetTypeInfo& InInfo) noexcept
		: Info(InInfo)
	{
		Info.TypeVersion = DataAssetTypeVersion;
		Info.Runtime = this;
	}

	virtual const SAssetTypeInfo& GetInfo () const override { return Info; }

	virtual EDecodeResult Decode (const SDecodeInput& In, SDecodeOutput& Out) const override
	{
		if (In.Chunks.empty() || !In.Chunks[0].IsValid())
		{
			return FailDecode(Out, Load001, FString("the asset has no header chunk"));
		}
		const reflect::STypeInfo* const info = reflect::CTypeRegistry::Get().Get(In.Type);
		if (info == nullptr || info->Kind != reflect::EKind::Struct || !info->bFinalized)
		{
			return FailDecode(
				Out, Load001,
				FString::Format(
					"{} is no registered data-asset type", info != nullptr ? info->Name : FStringView("its type")));
		}
		SCookedDataView view;
		FString error;
		if (!ReadCookedDataChunk(In.Chunks[0].GetBytes(), view, &error))
		{
			return FailDecode(Out, Load001, std::move(error));
		}
		if (FString why = CheckDataHeader(view, *info); !why.IsEmpty())
		{
			return FailDecode(Out, Load001, std::move(why));
		}
		Out.Values[0] = view.ImportCount;
		Out.ResidentBytes = HolderBytes + info->Size;
		// The payload's own block, allocated here for every data asset: counted as a payload of the slot's asset type and
		// load set (SDecodeInput::Tag, which Finalize does not have), not as a decode output. Empty when the type cannot be
		// constructed: Finalize reports why.
		CAssetHeap& heap = In.Heap != nullptr ? *In.Heap : CAssetHeap::Get();
		SAssetHeapBlock block =
			AllocateInstance(*info, heap, SAssetHeapTag { EAssetHeapClass::Payload, In.Tag.AssetType, In.Tag.LoadSet });
		if (!info->bWorkerConstructible || info->bHasRefs || !block.IsValid())
		{
			// Finalize constructs it (TLSF, or references to resolve) from the cooked stream (Blocks[0]) into that block
			// (Blocks[1]).
			Out.Blocks.push_back(In.Chunks[0]);
			if (block.IsValid())
			{
				Out.Blocks.push_back(std::move(block));
			}
			return EDecodeResult::Ok;
		}
		void* const instance = ConstructInstance(*info, block);
		if (reflect::ReadCooked(In.Type, view.Payload, instance, {}) != view.Payload.size())
		{
			DestroyInstance(instance);
			return FailDecode(
				Out, Load004,
				FString::Format(
					"the cooked payload of {} does not read (an import index outside its table of {}, or "
					"bytes the type cannot take)",
					info->Name, view.ImportCount));
		}
		// Built here: the payload's block is Blocks[0] and the output's only block (SDecodeOutput's contract); the Header
		// chunk is not kept, the instance holds everything it read.
		Out.WorkerPayload = instance;
		Out.ResidentBytes = block.GetSize();
		Out.Blocks.push_back(std::move(block));
		return EDecodeResult::Ok;
	}

	virtual EFinalizeResult Finalize (SFinalizeContext& Context, SDecodeOutput&& In, void*& InOutPayload) const override
	{
		if (In.WorkerPayload != nullptr)
		{
			// Built on the worker: its block (Blocks[0]) now owns itself until Unload.
			frt_assert(In.Blocks.size() == 1u);
			GetHolder(In.WorkerPayload)->Self = std::move(In.Blocks[0]);
			InOutPayload = In.WorkerPayload;
			In.WorkerPayload = nullptr;
			return EFinalizeResult::Done;
		}
		const reflect::STypeInfo* const info = reflect::CTypeRegistry::Get().Get(Context.Type);
		SCookedDataView view;
		if (info == nullptr || In.Blocks.empty() || !ReadCookedDataChunk(In.Blocks[0].GetBytes(), view))
		{
			return FailFinalize(Context, Load001, FString("the decoded header is gone"));
		}
		// The block Decode allocated for it (Blocks[1]); none when the type could not be constructed then.
		SAssetHeapBlock block = In.Blocks.size() > 1u ? std::move(In.Blocks[1]) : SAssetHeapBlock {};
		void* const instance = ConstructInstance(*info, block);
		if (instance == nullptr)
		{
			return FailFinalize(
				Context, Load001,
				FString::Format(
					"{} cannot be constructed (not bound, or aligned beyond {} bytes)", info->Name, HolderBytes));
		}
		std::vector<SAssetId64> imports;
		detail::ResolveCookedImports(Context, view, imports);
		if (reflect::ReadCooked(Context.Type, view.Payload, instance, imports) != view.Payload.size())
		{
			DestroyInstance(instance);
			return FailFinalize(
				Context, Load004,
				FString::Format(
					"the cooked payload of {} does not read (an import index outside its table of {}, "
					"or bytes the type cannot take)",
					info->Name, view.ImportCount));
		}
		GetHolder(instance)->Self = std::move(block);
		InOutPayload = instance;
		return EFinalizeResult::Done;
	}

	virtual void Unload (void* Payload, SUnloadContext& /*Context*/) const override
	{
		if (Payload != nullptr)
		{
			DestroyInstance(Payload);
		}
	}

	virtual const void* GetPlaceholder (
		EPlaceholder /*Kind*/,
		reflect::TypeId Type,
		reflect::TypeId /*RowType*/) const override
	{
		return reflect::CTypeRegistry::Get().GetDefaultInstance(Type);
	}

	virtual IResidencyPool* GetPool () const override { return GetDataTypesPool(); }

	virtual uint64 GetReloadCost (const void* Payload) const override
	{
		return Payload != nullptr ? GetHolder(Payload)->Bytes : 0u;
	}

private:
	static EFinalizeResult FailFinalize (SFinalizeContext& Context, uint32 Code, FString Text)
	{
		Context.ErrorCode = Code;
		Context.ErrorText = std::move(Text);
		return EFinalizeResult::Failed;
	}

	SAssetTypeInfo Info;
};
}


const IAssetType& GetDataAssetType () noexcept
{
	static const CDataAssetType type({ .Name = "frt.DataAsset" });
	return type;
}

const IAssetType& GetInputActionMapType () noexcept
{
	static const CDataAssetType type({
		.Name = "frt.InputActionMap",
		.Role = EAssetRole::Primary,
		.PrimaryAlias = "InputMap",
		.DocumentType = "frt.InputActionMap"
	});
	return type;
}

const IAssetType& GetInputActionType () noexcept
{
	static const CDataAssetType type({ .Name = "frt.InputAction", .DocumentType = "frt.InputAction" });
	return type;
}

void SetDataTypesPool (IResidencyPool* Pool) noexcept
{
	GDataTypesPool.store(Pool, std::memory_order_release);
}

IResidencyPool* GetDataTypesPool () noexcept
{
	return GDataTypesPool.load(std::memory_order_acquire);
}


namespace detail
{
void ResolveCookedImports (const SFinalizeContext& Context, const SCookedDataView& View, std::vector<SAssetId64>& Out)
{
	Out.clear();
	Out.reserve(View.ImportCount);
	SGuid self;
	bool bSelfKnown = false;
	for (uint32 i = 0u; i < View.ImportCount; ++i)
	{
		const SCookedImport import = View.GetImport(i);
		SAssetId authored { import.Guid, import.SubId };
		if (!import.Guid.IsValid())
		{
			// "This asset": its own GUID from its slot (the main id is the context's own).
			if (!bSelfKnown)
			{
				const CSlotTable* const table = CSlotTable::GetCurrent();
				self = table != nullptr ? table->GetAssetId(Context.Slot).Guid : SGuid {};
				bSelfKnown = true;
			}
			if (!self.IsValid())
			{
				Out.push_back(import.SubId == 0u ? Context.Id : SAssetId64 {});
				continue;
			}
			authored.Guid = self;
		}
		const SAssetId64 canonical = Context.ResolveId(authored);
		Out.push_back(canonical.IsValid() ? canonical : MakeAssetId64(authored));
	}
}

bool IsCookedTypeIdOf (const reflect::STypeInfo& Info, uint64 TypeId) noexcept
{
	if (GetCookedTypeId(Info.Name) == TypeId)
	{
		return true;
	}
	for (const FStringView former : Info.FormerTypeNames)
	{
		if (GetCookedTypeId(former) == TypeId)
		{
			return true;
		}
	}
	return false;
}
}
}
