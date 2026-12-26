#include "Assets/Types/RawType.h"

#include <new>
#include <optional>
#include <type_traits>
#include <utility>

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

	virtual const SAssetTypeInfo& GetInfo () const override { return Info; }

	virtual EDecodeResult Decode (const SDecodeInput& In, SDecodeOutput& Out) const override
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
		if (*size != 0u && (In.Chunks.size() < 2u || In.Chunks[1].GetSize() != *size))
		{
			return FailDecode(
				Out,
				FString::Format(
					"the data chunk holds {} bytes, the header says {}",
					In.Chunks.size() < 2u ? 0u : In.Chunks[1].GetSize(), *size));
		}
		// The payload, built here (a span and two block references, no TLSF) in a block of its own that is the output's only
		// block, Blocks[0], with WorkerPayload: a payload of the slot's asset type and load set (SDecodeInput::Tag), which
		// Finalize, which only adopts it, does not know.
		CAssetHeap& heap = In.Heap != nullptr ? *In.Heap : CAssetHeap::Get();
		SAssetHeapBlock self = heap.Allocate(
			sizeof(SRawHolder), alignof(SRawHolder) < 16u ? 16u : alignof(SRawHolder),
			SAssetHeapTag { EAssetHeapClass::Payload, In.Tag.AssetType, In.Tag.LoadSet });
		if (!self.IsValid())
		{
			return FailDecode(Out, FString("no memory for the raw payload"));
		}
		SRawHolder* const holder = new (self.GetData()) SRawHolder();
		if (*size != 0u)
		{
			holder->Data = In.Chunks[1];   // an empty file holds no bytes
			holder->Payload.Bytes = std::span<const uint8>(holder->Data.GetBytes());
		}
		Out.Values[0] = *size;
		Out.ResidentBytes = *size + self.GetSize();
		Out.WorkerPayload = &holder->Payload;
		Out.Blocks.push_back(std::move(self));
		return EDecodeResult::Ok;
	}

	virtual EFinalizeResult Finalize (SFinalizeContext& Context, SDecodeOutput&& In, void*& InOutPayload) const override
	{
		if (In.WorkerPayload == nullptr || In.Blocks.empty() || !In.Blocks[0].IsValid())
		{
			Context.ErrorCode = Load001;
			Context.ErrorText = FString("the decoded raw payload is gone");
			return EFinalizeResult::Failed;
		}
		// Adopted: its block (Blocks[0]) now owns itself until Unload.
		SRawHolder* const holder = static_cast<SRawHolder*>(std::exchange(In.WorkerPayload, nullptr));
		holder->Self = std::move(In.Blocks[0]);
		InOutPayload = &holder->Payload;
		return EFinalizeResult::Done;
	}

	virtual void Unload (void* Payload, SUnloadContext& /*Context*/) const override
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

	virtual const void* GetPlaceholder (
		EPlaceholder /*Kind*/,
		reflect::TypeId /*Type*/,
		reflect::TypeId /*RowType*/) const override
	{
		static const SRawPayload empty {};
		return &empty;
	}

	virtual IResidencyPool* GetPool () const override { return GetDataTypesPool(); }

	virtual uint64 GetReloadCost (const void* Payload) const override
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
