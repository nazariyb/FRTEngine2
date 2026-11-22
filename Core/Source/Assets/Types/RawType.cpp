#include "Assets/Types/RawType.h"

#include <new>
#include <optional>
#include <type_traits>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Pipeline/Builders/RawBuilder.h"
#include "Assets/Types/DataAssetType.h"


// frt.Raw's loader (RawType.h).
namespace frt::assets
{
namespace
{
// The payload in a block of its own: the span first (the payload pointer is the holder's address), then what keeps the
// bytes and the holder alive.
struct SRawHolder
{
	SRawPayload Payload;
	SAssetHeapBlock Data;
	SAssetHeapBlock Self;
};

static_assert(std::is_standard_layout_v<SRawHolder>, "the payload pointer (the first member) is the holder's address");

EDecodeResult FailDecode (SDecodeOutput& Out, FString Text)
{
	Out.ErrorCode = Load001;
	Out.ErrorText = std::move(Text);
	return EDecodeResult::Failed;
}

class CRawType final : public IAssetType
{
public:
	CRawType () noexcept
	{
		Info.Name = RawTypeName;
		Info.TypeVersion = RawTypeVersion;
		Info.Runtime = this;
	}

	const SAssetTypeInfo& GetInfo () const override { return Info; }

	EDecodeResult Decode (const SDecodeInput& In, SDecodeOutput& Out) const override
	{
		if (In.Chunks.empty() || !In.Chunks[0].IsValid())
		{
			return FailDecode(Out, FString("the raw asset has no header chunk"));
		}
		const std::optional<uint64> size = ReadRawHeader(In.Chunks[0].GetBytes());
		if (!size.has_value())
		{
			return FailDecode(Out, FString("the header chunk is not frt.Raw's"));
		}
		if (*size == 0u)
		{
			return EDecodeResult::Ok;   // an empty file: no bytes to hold
		}
		if (In.Chunks.size() < 2u || In.Chunks[1].GetSize() != *size)
		{
			return FailDecode(Out, FString::Format("the data chunk holds {} bytes, the header says {}",
				In.Chunks.size() < 2u ? 0u : In.Chunks[1].GetSize(), *size));
		}
		Out.Blocks.push_back(In.Chunks[1]);
		Out.Values[0] = *size;
		Out.ResidentBytes = *size;
		return EDecodeResult::Ok;
	}

	EFinalizeResult Finalize (SFinalizeContext& Context, SDecodeOutput&& In, void*& InOutPayload) const override
	{
		const SAssetHeapTag tag { EAssetHeapClass::Payload, static_cast<uint16>(Context.AssetType), 0u };
		SAssetHeapBlock block = CAssetHeap::Get().Allocate(sizeof(SRawHolder), alignof(SRawHolder) < 16u ? 16u : alignof(SRawHolder), tag);
		if (!block.IsValid())
		{
			Context.ErrorCode = Load001;
			Context.ErrorText = FString("no memory for the raw payload");
			return EFinalizeResult::Failed;
		}
		SRawHolder* const holder = new (block.GetData()) SRawHolder();
		if (!In.Blocks.empty())
		{
			holder->Data = std::move(In.Blocks[0]);
			holder->Payload.Bytes = std::span<const uint8>(holder->Data.GetBytes());
		}
		holder->Self = std::move(block);
		InOutPayload = &holder->Payload;
		return EFinalizeResult::Done;
	}

	void Unload (void* Payload, SUnloadContext& /*Context*/) const override
	{
		if (Payload == nullptr)
		{
			return;
		}
		SRawHolder* const holder = static_cast<SRawHolder*>(Payload);
		SAssetHeapBlock self = std::move(holder->Self);
		holder->~SRawHolder();
		self.Reset();
	}

	const void* GetPlaceholder (EPlaceholder /*Kind*/, reflect::TypeId /*Type*/, reflect::TypeId /*RowType*/) const override
	{
		static const SRawPayload empty {};
		return &empty;
	}

	IResidencyPool* GetPool () const override { return GetDataTypesPool(); }

	uint64 GetReloadCost (const void* Payload) const override
	{
		return Payload != nullptr ? static_cast<const SRawPayload*>(Payload)->Bytes.size() : 0u;
	}

private:
	SAssetTypeInfo Info;
};
}


const IAssetType& GetRawType () noexcept
{
	static const CRawType type;
	return type;
}
}
