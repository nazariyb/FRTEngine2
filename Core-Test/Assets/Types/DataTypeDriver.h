#pragma once

// Drives one IAssetType without a manager (M6 piece H6; the manager-level versions are H6b's DataTypesLoadTest): the
// chunks go into CAssetHeap blocks, Decode runs on a CWorkerPool task, Finalize runs on this thread until Done or Failed
// with an SFinalizeContext over a started slot table (B6's) whose slot holds the asset, counting Continues, and every
// payload made is unloaded at the end.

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
	bool bWorkerPayload = false;     // Decode built the payload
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
		for (const auto& [payload, type] : Loaded)
		{
			assets::SUnloadContext context;
			type->Unload(payload, context);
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
	SDriveResult Load (const assets::IAssetType& Type, std::span<const std::vector<uint8>> Chunks, const assets::SAssetId& Id,
		assets::EAssetTypeIndex AssetType, reflect::TypeId DataType, reflect::TypeId RowType, bool bDeterministic = true)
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

		for (const std::vector<uint8>& chunk : Chunks)
		{
			assets::SAssetHeapBlock block = assets::CAssetHeap::Get().Allocate(chunk.empty() ? 1u : chunk.size(), 64u,
				assets::SAssetHeapTag { assets::EAssetHeapClass::Test, static_cast<uint16>(AssetType), 0u });
			if (!chunk.empty())
			{
				std::copy(chunk.begin(), chunk.end(), static_cast<uint8*>(block.GetData()));
			}
			result.Chunks.push_back(std::move(block));
		}
		// A chunk's block is exactly its bytes: an empty chunk is an empty block.
		for (size_t i = 0u; i < Chunks.size(); ++i)
		{
			if (Chunks[i].empty())
			{
				result.Chunks[i].Reset();
			}
		}

		assets::SDecodeInput in;
		in.Slot = result.Slot;
		in.Id = init.Id64;
		in.AssetType = AssetType;
		in.Type = DataType;
		in.RowType = RowType;
		in.Chunks = result.Chunks;
		in.Heap = &assets::CAssetHeap::Get();
		in.Tag = assets::SAssetHeapTag { assets::EAssetHeapClass::Decode, static_cast<uint16>(AssetType), 0u };
		assets::SDecodeOutput out;
		bool bDone = false;
		Pool.Submit(jobs::EWorkPriority::High, jobs::NoCancelGroup, [&]
		{
			DecodeThread = std::this_thread::get_id();
			result.Decode = Type.Decode(in, out);
			bDone = true;
		});
		Pool.PumpUntil([&] { return bDone; });
		if (result.Decode != assets::EDecodeResult::Ok)
		{
			result.ErrorCode = out.ErrorCode;
			result.ErrorText = out.ErrorText;
			return result;
		}
		result.bWorkerPayload = out.WorkerPayload != nullptr;

		assets::SFinalizeContext context;
		context.Slot = result.Slot;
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
			return result;
		}
		result.Payload = payload;
		Loaded.emplace(payload, &Type);
		Table.SetPayload(result.Slot, payload);
		Table.SetState(result.Slot, assets::EAssetState::Ready);
		return result;
	}

	void Unload (void* Payload)
	{
		const auto found = Loaded.find(Payload);
		if (found != Loaded.end())
		{
			assets::SUnloadContext context;
			found->second->Unload(Payload, context);
			Loaded.erase(found);
		}
	}

	// Authored id -> canonical id (decision 22's alias resolution, as the catalog would answer it).
	std::map<uint64, assets::SAssetId64> Aliases;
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

	std::map<void*, const assets::IAssetType*> Loaded;
};
}
