#pragma once

// Drives one IAssetType without a manager (M6 piece H6; the manager-level versions are H6b's DataTypesLoadTest): the
// chunks go into CAssetHeap blocks, Decode runs on a CWorkerPool task, Finalize runs on this thread until Done or Failed
// with an SFinalizeContext over a started slot table (B6's) whose slot holds the asset, counting Continues, and every
// payload made is unloaded at the end. The contexts say what the manager's say for a load that is no reload (M8
// decision 19): Owner is the load's own Slot, IssueOrder grows with every Load (one request each), and every Unload is
// told the payload's slot and id, as Slot and Owner, unswapped.

#include <functional>
#include <map>
#include <span>
#include <thread>
#include <vector>

#include "Assets/AssetId.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Runtime/SlotTable.h"
#include "Jobs/WorkerPool.h"


namespace frt::test::datatypes
{
struct SDriveResult
{
	assets::EDecodeResult Decode = assets::EDecodeResult::Failed;
	assets::EFinalizeResult Finalize = assets::EFinalizeResult::Failed;
	void* Payload = nullptr;
	bool bWorkerPayload = false;         // Decode built the payload
	bool bPayloadInFirstBlock = false;   // ... inside Blocks[0] (SDecodeOutput's contract)
	uint32 DecodedBlocks = 0u;           // SDecodeOutput::Blocks.size()
	uint32 Continues = 0u;
	uint32 ErrorCode = 0u;
	FString ErrorText;
	assets::HAsset Slot;
	std::vector<assets::SAssetHeapBlock> Chunks;   // the chunks as the decoder saw them
};


class CTypeDriver
{
public:
	CTypeDriver ()
		: Table(1u << 16u)
		, Pool(jobs::SWorkerPoolDesc { .ThreadCount = 1u, .Name = "H6 Decode" })
	{
		Table.StartUp();
	}

	~CTypeDriver ()
	{
		for (const auto& [payload, loaded] : Loaded)
		{
			assets::SUnloadContext context = MakeUnloadContext(loaded);
			loaded.Type->Unload(payload, context);
		}
		Loaded.clear();
		Table.ShutDown();
	}

	CTypeDriver (const CTypeDriver&) = delete;
	CTypeDriver& operator= (const CTypeDriver&) = delete;

	/**
	 * Decodes and finalizes Chunks as an asset of Id (its slot created with the type's Loading placeholder). Canonical import
	 * ids are MakeAssetId64 of the authored id unless Aliases maps it. The payload stays loaded until Unload or the end.
	 */
	SDriveResult Load (
		const assets::IAssetType& Type,
		std::span<const std::vector<uint8>> Chunks,
		const assets::SAssetId& Id,
		assets::EAssetTypeIndex AssetType,
		reflect::TypeId DataType,
		reflect::TypeId RowType,
		bool bDeterministic = true)
	{
		SDriveResult result;
		assets::SSlotInit init;
		init.Id = Id;
		init.Id64 = assets::MakeAssetId64(Id);
		init.AssetType = AssetType;
		init.Type = DataType;
		init.RowType = RowType;
		init.Payload = Type.GetPlaceholder(assets::EPlaceholder::Loading, DataType, RowType);
		init.bMapId = Table.Find(init.Id64).IsValid() == false;
		result.Slot = Table.CreateSlot(init);

		result.Chunks = MakeChunks(Chunks, AssetType);
		assets::SDecodeInput in;
		in.Slot = result.Slot;
		in.Id = init.Id64;
		in.AssetType = AssetType;
		in.Type = DataType;
		in.RowType = RowType;
		in.Chunks = result.Chunks;
		in.Heap = &assets::CAssetHeap::Get();
		in.Tag = assets::SAssetHeapTag { assets::EAssetHeapClass::Decode, static_cast<uint16>(AssetType), LoadSet };
		assets::SDecodeOutput out;
		result.Decode = Decode(Type, in, out);
		if (result.Decode != assets::EDecodeResult::Ok)
		{
			result.ErrorCode = out.ErrorCode;
			result.ErrorText = out.ErrorText;
			return result;
		}
		result.bWorkerPayload = out.WorkerPayload != nullptr;
		result.DecodedBlocks = static_cast<uint32>(out.Blocks.size());
		if (result.bWorkerPayload && !out.Blocks.empty())
		{
			const uint8* const first = static_cast<const uint8*>(out.Blocks[0].GetData());
			const uint8* const payload = static_cast<const uint8*>(out.WorkerPayload);
			result.bPayloadInFirstBlock = payload >= first && payload < first + out.Blocks[0].GetSize();
		}

		assets::SFinalizeContext context;
		context.Slot = result.Slot;
		context.Owner = result.Slot;                                      // no reload: the load's own slot (decision 19)
		context.IssueOrder = assets::SIssueOrder { ++IssuedLoads, 0u };   // one request per Load, in Load order
		context.Id = init.Id64;
		context.AssetType = AssetType;
		context.Type = DataType;
		context.RowType = RowType;
		context.bDeterministic = bDeterministic;
		context.Manager = this;
		context.ResolveIdFn = &CTypeDriver::ResolveThunk;
		void* payload = nullptr;
		for (;;)
		{
			context.Step = result.Continues;
			result.Finalize = Type.Finalize(context, std::move(out), payload);
			if (result.Finalize != assets::EFinalizeResult::Continue)
			{
				break;
			}
			++result.Continues;
		}
		if (result.Finalize != assets::EFinalizeResult::Done)
		{
			result.ErrorCode = context.ErrorCode;
			result.ErrorText = context.ErrorText;
			if (out.WorkerPayload != nullptr)
			{
				// Discarded before Finalize adopted it: Unload, then the blocks (the pipeline's order).
				assets::SUnloadContext unload =
					MakeUnloadContext(SLoaded { &Type, result.Slot, init.Id64, AssetType, DataType });
				Type.Unload(out.WorkerPayload, unload);
				out.WorkerPayload = nullptr;
			}
			return result;
		}
		result.Payload = payload;
		Loaded.emplace(payload, SLoaded { &Type, result.Slot, init.Id64, AssetType, DataType });
		Table.SetPayload(result.Slot, payload);
		Table.SetState(result.Slot, assets::EAssetState::Ready);
		return result;
	}

	// Chunks in CAssetHeap blocks (the reader's class Test), each block exactly its chunk: an empty chunk is an empty block.
	[[nodiscard]] static std::vector<assets::SAssetHeapBlock> MakeChunks (
		std::span<const std::vector<uint8>> Chunks,
		assets::EAssetTypeIndex AssetType)
	{
		std::vector<assets::SAssetHeapBlock> blocks;
		for (const std::vector<uint8>& chunk : Chunks)
		{
			assets::SAssetHeapBlock block;
			if (!chunk.empty())
			{
				block = assets::CAssetHeap::Get().Allocate(
					chunk.size(), 64u,
					assets::SAssetHeapTag { assets::EAssetHeapClass::Test, static_cast<uint16>(AssetType), 0u });
				std::copy(chunk.begin(), chunk.end(), static_cast<uint8*>(block.GetData()));
			}
			blocks.push_back(std::move(block));
		}
		return blocks;
	}

	// Type's Decode of In on the driver's worker (DecodeThread records it), into Out.
	assets::EDecodeResult Decode (
		const assets::IAssetType& Type,
		const assets::SDecodeInput& In,
		assets::SDecodeOutput& Out)
	{
		assets::EDecodeResult decoded = assets::EDecodeResult::Failed;
		bool bDone = false;
		Pool.Submit(jobs::EWorkPriority::High, jobs::NoCancelGroup, [&]
		{
			DecodeThread = std::this_thread::get_id();
			decoded = Type.Decode(In, Out);
			bDone = true;
		});
		Pool.PumpUntil([&] { return bDone; });
		return decoded;
	}

	void Unload (void* Payload)
	{
		const auto found = Loaded.find(Payload);
		if (found != Loaded.end())
		{
			assets::SUnloadContext context = MakeUnloadContext(found->second);
			found->second.Type->Unload(Payload, context);
			Loaded.erase(found);
		}
	}

	// Authored id -> canonical id (decision 22's alias resolution, as the catalog would answer it).
	std::map<uint64, assets::SAssetId64> Aliases;
	// The load set Decode's blocks are tagged with (SDecodeInput::Tag: the slot's set).
	uint32 LoadSet = 0u;
	std::thread::id DecodeThread;
	assets::CSlotTable Table;
	jobs::CWorkerPool Pool;

private:
	static assets::SAssetId64 ResolveThunk (void* Manager, const assets::SAssetId& Authored)
	{
		const CTypeDriver& driver = *static_cast<const CTypeDriver*>(Manager);
		const assets::SAssetId64 authored = assets::MakeAssetId64(Authored);
		const auto found = driver.Aliases.find(authored.Value);
		return found != driver.Aliases.end() ? found->second : authored;
	}


	// A payload Load made: its type, and the slot and identity its Unload is told.
	struct SLoaded
	{
		const assets::IAssetType* Type = nullptr;
		assets::HAsset Slot;
		assets::SAssetId64 Id;
		assets::EAssetTypeIndex AssetType = assets::EAssetTypeIndex::Invalid;
		reflect::TypeId DataType = reflect::InvalidTypeId;
	};


	[[nodiscard]] static assets::SUnloadContext MakeUnloadContext (const SLoaded& Loaded)
	{
		assets::SUnloadContext context;
		context.Slot = Loaded.Slot;
		context.Owner = Loaded.Slot;
		context.Id = Loaded.Id;
		context.AssetType = Loaded.AssetType;
		context.Type = Loaded.DataType;
		return context;
	}

	std::map<void*, SLoaded> Loaded;
	uint64 IssuedLoads = 0u;
};
}
