#include "Assets/Types/TextureType.h"

#include <array>
#include <iterator>
#include <utility>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Types/CookedLayout.h"
#include "BuildConfig.h"
#include "Memory/Memory.h"


// frt.Texture's loader and the installed GpuTextures pool (TextureType.h; AssetManager-Design §6.2, §8.5, §8.9, §9.1; M8
// decisions 4, 7, 8, 16, 19; pieces S0b and R8a).
//
// Decode (a worker) checks the Header chunk through ReadCookedContainer and ReadCookedTexturePayload - the magic, the byte
// order, the type id and version, the payload and its mip table against the plan of its size - then that the chunks the
// pipeline read are the ones its bulk table names, each of its raw size, and passes every block through: no copy, the bulk
// stays in the CAssetHeap blocks the reads filled (or the decoder decompressed). Finalize (the main thread) makes the
// payload, graphics::STexture, in TLSF, charges its footprint bytes to the slot table's GpuTextures column and hands the
// mip table and the bulk blocks to the installed pool under the context's Owner and IssueOrder; with no pool installed it
// fails, LOAD001 in dev builds and LOAD003 in a package. Unload tells the installed pool - Remove for a payload of its own
// slot, CancelReplacement for a reload's shadow never swapped in (Slot != Owner), nothing for the old payload of a swap,
// whose resource the pool releases when the replacement publishes - and with no pool installed it does nothing (the
// detach released every resource, decision 16). The pool's own charge drops synchronously in its Remove, which is what the
// manager's eviction measures (decision 49).
namespace frt::assets
{
namespace
{
ITexturePool* InstalledPool = nullptr;

// The slot table's ResidentBytes column of the GpuTextures pool (SlotTable.h: CpuData 0, GpuTextures 1, GpuGeometry 2,
// Audio 3; CpuDataPool.h names the first).
constexpr uint32 GpuTexturesPoolColumn = 1u;

// A texture that cannot load is LOAD001 in dev builds and LOAD003 in a package, which has nothing to rebuild (§13.4).
constexpr uint32 TextureLoadFailure = FRT_WITH_DEV_TOOLS ? Load001 : Load003;

EDecodeResult FailDecode (SDecodeOutput& Out, FString Text)
{
	Out.ErrorCode = TextureLoadFailure;
	Out.ErrorText = std::move(Text);
	return EDecodeResult::Failed;
}

EFinalizeResult FailFinalize (SFinalizeContext& Context, FString Text)
{
	Context.ErrorCode = TextureLoadFailure;
	Context.ErrorText = std::move(Text);
	return EFinalizeResult::Failed;
}

[[nodiscard]] std::span<const uint8> BytesOf (const SAssetHeapBlock& Block) noexcept
{
	return std::span<const uint8>(static_cast<const uint8*>(Block.GetData()), static_cast<size_t>(Block.GetSize()));
}

void SetCharge (HAsset Slot, uint64 Bytes) noexcept
{
	if (CSlotTable* const table = CSlotTable::GetCurrent(); table != nullptr && table->IsLive(Slot))
	{
		table->SetResidentBytes(Slot, GpuTexturesPoolColumn, Bytes);
	}
}


class CTextureType final : public IAssetType
{
public:
	CTextureType () noexcept
	{
		Info.Name = TextureTypeName;
		Info.TypeVersion = TextureTypeVersion;
		Info.Runtime = this;
	}

	virtual const SAssetTypeInfo& GetInfo () const override { return Info; }

	virtual EDecodeResult Decode (const SDecodeInput& In, SDecodeOutput& Out) const override
	{
		if (In.Chunks.empty() || !In.Chunks[0].IsValid())
		{
			return FailDecode(Out, FString("the texture has no header chunk"));
		}
		SCookedContainerView container;
		FString error;
		if (!ReadCookedContainer(BytesOf(In.Chunks[0]), container, error))
		{
			return FailDecode(Out, FString::Format("its header chunk is no cooked container: {}", error));
		}
		SCookedTexture texture;
		if (!ReadCookedTexturePayload(container, texture, error))
		{
			return FailDecode(Out, FString::Format("its header is no cooked texture: {}", error));
		}
		if (In.Chunks.size() != static_cast<size_t>(container.BulkCount) + 1u)
		{
			return FailDecode(
				Out,
				FString::Format(
					"{} bulk chunk(s) were read, its header names {}", In.Chunks.size() - 1u, container.BulkCount));
		}
		for (uint32 i = 0u; i < container.BulkCount; ++i)
		{
			const SAssetHeapBlock& block = In.Chunks[1u + i];
			const uint64 expected = container.GetBulk(i).RawSize;
			if (!block.IsValid() || block.GetSize() != expected)
			{
				return FailDecode(
					Out,
					FString::Format(
						"bulk chunk {} holds {} bytes, its header says {}", i + 1u, block.GetSize(), expected));
			}
		}
		// Every block through as it is: the Header for Finalize, then the bulk, which the pool writes from and frees.
		Out.Blocks.assign(In.Chunks.begin(), In.Chunks.end());
		Out.Values[0] = container.BulkCount;
		return EDecodeResult::Ok;
	}

	virtual EFinalizeResult Finalize (SFinalizeContext& Context, SDecodeOutput&& In, void*& InOutPayload) const override
	{
		ITexturePool* const pool = InstalledPool;
		if (pool == nullptr)
		{
			return FailFinalize(Context, FString::Format("{} has no GPU pool in this host", TextureTypeName));
		}
		if (In.Blocks.empty() || !In.Blocks[0].IsValid())
		{
			return FailFinalize(Context, FString("the decoded texture is gone"));
		}
		SCookedTexture texture;
		FString error;
		if (!ReadCookedTextureHeader(BytesOf(In.Blocks[0]), texture, error))
		{
			return FailFinalize(Context, FString::Format("its header is no cooked texture: {}", error));
		}
		if (memory::DefaultPool::GetPrimaryInstance() == nullptr)
		{
			return FailFinalize(Context, FString("no TLSF pool holds payloads on this thread"));
		}

		graphics::STexture* const payload = memory::NewUnmanaged<graphics::STexture>();
		payload->Width = texture.Width;
		payload->Height = texture.Height;
		payload->MipCount = texture.GetMipCount();
		payload->ColorSpace = texture.ColorSpace;
		payload->Format = texture.Format;
		const std::array<float, 4> mean = texture.GetMeanColor();
		for (uint32 i = 0u; i < 4u; ++i)
		{
			payload->MeanColor[i] = mean[i];
		}
		payload->TightBytes = texture.TightBytes;
		payload->FootprintBytes = texture.FootprintBytes;

		// The bulk blocks, the Header left behind (the payload copied what it needs): the pool owns them now.
		std::vector<SAssetHeapBlock> bulk(
			std::make_move_iterator(In.Blocks.begin() + 1), std::make_move_iterator(In.Blocks.end()));
		In.Blocks.clear();
		SetCharge(Context.Slot, payload->FootprintBytes);
		pool->Admit(Context.Owner, Context.IssueOrder, *payload, texture.Mips, std::move(bulk));
		InOutPayload = payload;
		return EFinalizeResult::Done;
	}

	virtual void Unload (void* Payload, SUnloadContext& Context) const override
	{
		if (Payload == nullptr)
		{
			return;
		}
		if (Context.bSwapped)
		{
			// The slot holds the new payload now: its charge is the new texture's.
			const CSlotTable* const table = CSlotTable::GetCurrent();
			const auto* const now =
				table != nullptr ? static_cast<const graphics::STexture*>(table->GetPayload(Context.Slot)) : nullptr;
			SetCharge(Context.Slot, now != nullptr ? now->FootprintBytes : 0u);
		}
		else
		{
			SetCharge(Context.Slot, 0u);
		}
		if (ITexturePool* const pool = InstalledPool)
		{
			if (Context.bSwapped)
			{
				// The old texture stays published until the replacement publishes; the pool releases it then (decision 19).
			}
			else if (Context.Slot != Context.Owner)
			{
				pool->CancelReplacement(Context.Owner);
			}
			else
			{
				pool->Remove(Context.Owner);
			}
		}
		memory::DestroyUnmanaged(Payload);
	}

	virtual const void* GetPlaceholder (
		EPlaceholder /*Kind*/,
		reflect::TypeId /*Type*/,
		reflect::TypeId /*RowType*/) const override
	{
		// Loading and Failed alike: whether a texture is on the GPU is the pool's state, not the payload's.
		static const graphics::STexture placeholder {};
		return &placeholder;
	}

	virtual IResidencyPool* GetPool () const override { return InstalledPool; }

	virtual uint64 GetReloadCost (const void* Payload) const override
	{
		return Payload != nullptr ? static_cast<const graphics::STexture*>(Payload)->FootprintBytes : 0u;
	}

private:
	SAssetTypeInfo Info;
};
}


const IAssetType& GetTextureAssetType () noexcept
{
	static const CTextureType type;
	return type;
}

void SetTexturePool (ITexturePool* Pool) noexcept
{
	InstalledPool = Pool;
}

ITexturePool* GetInstalledTexturePool () noexcept
{
	return InstalledPool;
}
}
