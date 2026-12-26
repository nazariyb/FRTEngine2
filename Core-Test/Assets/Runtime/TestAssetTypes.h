#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <mutex>
#include <new>
#include <vector>

#include "Assets/AssetId.h"
#include "Assets/AssetTypes.h"
#include "Assets/Runtime/AssetHandle.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/AssetType.h"
#include "Containers/String.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeDesc.h"


/**
 * The test asset-type family (M6 brief, G6; the only test IAssetTypes): what the streamable manager's tests load, each type
 * with a Loading and a Failed placeholder of its own (text "<kind>:loading", "<kind>:failed") and counters of its Decode,
 * Finalize and Unload calls and of its payloads destroyed.
 *
 * - Blob (a CPU blob): the payload's Text is chunk 0's bytes, then "|" and each bulk chunk's.
 * - Model (model-like): a Blob whose chunk 0 may name its hard dependencies in lines "hard <32 hex digits>" (built from such
 *   a source by TestBuilders.h's NotReady-once builder, CUpstreamTestBuilder, which keeps the source in its output and
 *   reads the "upstream <guid>" lines itself): Finalize resolves each named asset (SubId 0) through the context's
 *   ResolveId and FindSlot, so its payload lists the slots of its hard dependencies and whether each had settled (Ready or
 *   Failed) when it finalized - dependencies first. Lines "import-own <label>" name its own sub-assets as a cooked model's
 *   import table does (M9a decision 21: {zero GUID, MakeSubId(label)}, "this asset", §4.5): after the hard ones, each is
 *   resolved the same way, its canonical id in OwnIds (invalid when nothing answers it) and its slot in Deps (invalid then,
 *   which clears bDepsSettled; the model still finalizes, as with a hard GUID the catalog lacks).
 * - Continue: Finalize returns Continue ContinueSteps times (a partial payload exists from the first call on), then Done.
 * - Worker (worker-constructible): Decode builds the payload inside a CAssetHeap block, Finalize adopts it.
 *
 * Hooks: a decode gate (Decode waits, at most 10 s, while it is closed), a finalize hook (runs inside every Finalize: a
 * LoadNow there must assert), an unload hook (runs first in every Unload, with its context), and text markers - chunk 0
 * starting "fail-decode" fails Decode, "fail-finalize" fails Finalize. A type names no residency pool (the manager charges
 * its slots to its CpuData pool) unless a test sets Pool (a second pool of its own, M8 decision 49, charged through the
 * hooks); the reload cost, the eviction order's tie-break, is the payload's text length.
 *
 * STestBlob is the reflected payload ("Test.RuntimeBlob", TestAssetTypes.cpp), for typed handles; a test registers it with
 * test::CScopedTestTypes and gives its catalog records that TypeId. Every payload derives from it.
 */
namespace frt::test
{
using assets::SAssetId64;


struct STestBlob
{
	FString Text;
	int32 Number = 0;

	std::atomic<uint32>* DestroyCounter = nullptr;   // the type's, for payloads it made; a copy counts nothing

	STestBlob () = default;

	explicit STestBlob (FStringView InText, std::atomic<uint32>* Counter = nullptr)
		: Text(InText)
		, DestroyCounter(Counter)
	{}

	STestBlob (const STestBlob& Other)
		: Text(Other.Text)
		, Number(Other.Number)
	{}

	STestBlob& operator= (const STestBlob& Other)
	{
		Text = Other.Text;
		Number = Other.Number;
		return *this;
	}

	~STestBlob ()
	{
		if (DestroyCounter != nullptr)
		{
			DestroyCounter->fetch_add(1u, std::memory_order_relaxed);
		}
	}
};


struct STestModel : STestBlob
{
	using STestBlob::STestBlob;
	std::vector<assets::HAsset> Deps;   // the hard dependencies' slots, then the own imports'
	std::vector<SAssetId64> OwnIds;     // what each "import-own" line resolved to, in order
	bool bDepsSettled = true;
};


struct STestWorkerPayload : STestBlob
{
	using STestBlob::STestBlob;
	assets::SAssetHeapBlock Self;   // the block it lives in: adopted by Finalize, released after the destructor by Unload
};


// A gate a decode waits at while closed (at most 10 s, so a test cannot hang on it).
class CTestGate
{
public:
	void Close ()
	{
		const std::lock_guard lock(Mutex);
		bOpen = false;
	}

	void Open ()
	{
		{
			const std::lock_guard lock(Mutex);
			bOpen = true;
		}
		Changed.notify_all();
	}

	void Pass ()
	{
		std::unique_lock lock(Mutex);
		++Entered;
		Changed.notify_all();
		Changed.wait_for(lock, std::chrono::seconds(10), [this] () { return bOpen; });
	}

	// Until Count passes have entered (at most 10 s).
	bool WaitForEntered (uint32 Count)
	{
		std::unique_lock lock(Mutex);
		return Changed.wait_for(lock, std::chrono::seconds(10), [&] () { return Entered >= Count; });
	}

	[[nodiscard]] uint32 GetEntered () const
	{
		const std::lock_guard lock(Mutex);
		return Entered;
	}

private:
	mutable std::mutex Mutex;
	std::condition_variable Changed;
	bool bOpen = true;
	uint32 Entered = 0u;
};


class CTestAssetType final : public assets::IAssetType
{
public:
	enum class EKind : uint8
	{
		Blob,
		Model,
		Continue,
		Worker,
	};

	CTestAssetType (EKind InKind, FStringView InName)
		: Kind(InKind)
		, Name(InName)
		, Loading(FString::Format("{}:loading", InName))
		, Failed(FString::Format("{}:failed", InName))
	{
		Info.Name = Name;
		Info.Runtime = this;
	}

	// ---- What tests set and read ----
	CTestGate DecodeGate;
	std::function<void(const assets::SFinalizeContext&)> FinalizeHook;
	std::function<void(const assets::SUnloadContext&)> UnloadHook;
	assets::IResidencyPool* Pool = nullptr;   // GetPool's answer; null: the manager's CpuData pool
	uint32 ContinueSteps = 3u;
	std::atomic<uint32> Decodes { 0u };
	std::atomic<uint32> Finalizes { 0u };
	std::atomic<uint32> Unloads { 0u };
	std::atomic<uint32> Destroyed { 0u };

	[[nodiscard]] EKind GetKind () const noexcept { return Kind; }
	[[nodiscard]] const assets::SAssetTypeInfo& GetInfoRef () const noexcept { return Info; }
	[[nodiscard]] const STestBlob& GetLoading () const noexcept { return Loading; }
	[[nodiscard]] const STestBlob& GetFailed () const noexcept { return Failed; }

	void ResetCounters () noexcept
	{
		Decodes = 0u;
		Finalizes = 0u;
		Unloads = 0u;
		Destroyed = 0u;
	}

	// ---- IAssetType ----
	[[nodiscard]] virtual const assets::SAssetTypeInfo& GetInfo () const override { return Info; }

	virtual assets::EDecodeResult Decode (const assets::SDecodeInput& In, assets::SDecodeOutput& Out) const override
	{
		const_cast<CTestAssetType*>(this)->DecodeGate.Pass();
		const_cast<CTestAssetType*>(this)->Decodes.fetch_add(1u, std::memory_order_relaxed);
		const FString text = TextOf(In.Chunks);
		if (text.StartsWith("fail-decode"))
		{
			Out.ErrorText = "the test decoder refuses it";
			return assets::EDecodeResult::Failed;
		}
		if (Kind == EKind::Worker)
		{
			assets::SAssetHeapBlock block =
				In.Heap->Allocate(sizeof(STestWorkerPayload), alignof(STestWorkerPayload), In.Tag);
			if (!block)
			{
				Out.ErrorText = "no memory";
				return assets::EDecodeResult::Failed;
			}
			Out.WorkerPayload =
				new (block.GetData()) STestWorkerPayload(text, &const_cast<CTestAssetType*>(this)->Destroyed);
			Out.Blocks.push_back(std::move(block));
			Out.ResidentBytes = sizeof(STestWorkerPayload);
			return assets::EDecodeResult::Ok;
		}
		Out.Blocks.assign(In.Chunks.begin(), In.Chunks.end());
		Out.Values[0] = In.Chunks.size();
		Out.ResidentBytes = text.Len();   // what the CpuData pool charges besides the TLSF delta (the payload keeps the text)
		if (Kind == EKind::Model)
		{
			const std::vector<assets::SGuid> upstreams = ParseHardDependencies(text);
			if (!upstreams.empty())
			{
				assets::SAssetHeapBlock block =
					In.Heap->Allocate(upstreams.size() * sizeof(assets::SGuid), 16u, In.Tag);
				std::memcpy(block.GetData(), upstreams.data(), upstreams.size() * sizeof(assets::SGuid));
				Out.Blocks.push_back(std::move(block));
			}
			Out.Values[1] = upstreams.size();
			const std::vector<uint64> own = ParseOwnImports(text);
			if (!own.empty())
			{
				assets::SAssetHeapBlock block = In.Heap->Allocate(own.size() * sizeof(uint64), 16u, In.Tag);
				std::memcpy(block.GetData(), own.data(), own.size() * sizeof(uint64));
				Out.Blocks.push_back(std::move(block));
			}
			Out.Values[2] = own.size();
		}
		return assets::EDecodeResult::Ok;
	}

	virtual assets::EFinalizeResult Finalize (
		assets::SFinalizeContext& Ctx,
		assets::SDecodeOutput&& In,
		void*& InOutPayload) const override
	{
		const_cast<CTestAssetType*>(this)->Finalizes.fetch_add(1u, std::memory_order_relaxed);
		if (FinalizeHook)
		{
			FinalizeHook(Ctx);
		}
		std::atomic<uint32>* counter = &const_cast<CTestAssetType*>(this)->Destroyed;
		switch (Kind)
		{
			case EKind::Worker:
			{
				auto* payload = static_cast<STestWorkerPayload*>(In.WorkerPayload);
				payload->Self = std::move(In.Blocks[0]);
				InOutPayload = payload;
				return assets::EFinalizeResult::Done;
			}
			case EKind::Continue:
			{
				if (InOutPayload == nullptr)
				{
					InOutPayload = new STestBlob("partial", counter);
				}
				if (Ctx.Step < ContinueSteps)
				{
					return assets::EFinalizeResult::Continue;
				}
				static_cast<STestBlob*>(InOutPayload)->Text = TextOf(
					std::span<const assets::SAssetHeapBlock>(In.Blocks.data(), static_cast<size_t>(In.Values[0])));
				return assets::EFinalizeResult::Done;
			}
			default: break;
		}
		const size_t chunkCount = static_cast<size_t>(In.Values[0]);
		const FString text = TextOf(std::span<const assets::SAssetHeapBlock>(In.Blocks.data(), chunkCount));
		if (text.StartsWith("fail-finalize"))
		{
			Ctx.ErrorText = "the test type refuses to finalize it";
			return assets::EFinalizeResult::Failed;
		}
		if (Kind == EKind::Blob)
		{
			InOutPayload = new STestBlob(text, counter);
			return assets::EFinalizeResult::Done;
		}
		auto* model = new STestModel(text, counter);
		const size_t upstreams = static_cast<size_t>(In.Values[1]);
		if (upstreams != 0u)
		{
			const auto* guids = static_cast<const assets::SGuid*>(In.Blocks[chunkCount].GetData());
			for (size_t i = 0u; i < upstreams; ++i)
			{
				const SAssetId64 canonical = Ctx.ResolveId(assets::SAssetId { guids[i], 0u });
				const assets::HAsset slot = Ctx.FindSlot(canonical);
				model->Deps.push_back(slot);
				model->bDepsSettled = model->bDepsSettled && slot.IsValid();
			}
		}
		const size_t own = static_cast<size_t>(In.Values[2]);
		if (own != 0u)
		{
			const auto* subIds =
				static_cast<const uint64*>(In.Blocks[chunkCount + (upstreams != 0u ? 1u : 0u)].GetData());
			for (size_t i = 0u; i < own; ++i)
			{
				// "This asset" (§4.5): a zero GUID, the sub-asset's SubId; the manager gives it the owner's GUID.
				const SAssetId64 canonical = Ctx.ResolveId(assets::SAssetId { assets::SGuid {}, subIds[i] });
				const assets::HAsset slot = canonical.IsValid() ? Ctx.FindSlot(canonical) : assets::HAsset {};
				model->OwnIds.push_back(canonical);
				model->Deps.push_back(slot);
				model->bDepsSettled = model->bDepsSettled && slot.IsValid();
			}
		}
		InOutPayload = model;
		return assets::EFinalizeResult::Done;
	}

	virtual void Unload (void* Payload, assets::SUnloadContext& Ctx) const override
	{
		if (UnloadHook)
		{
			UnloadHook(Ctx);
		}
		const_cast<CTestAssetType*>(this)->Unloads.fetch_add(1u, std::memory_order_relaxed);
		switch (Kind)
		{
			case EKind::Worker:
			{
				auto* payload = static_cast<STestWorkerPayload*>(Payload);
				assets::SAssetHeapBlock self = std::move(payload->Self);
				payload->~STestWorkerPayload();
				self.Reset();
				break;
			}
			case EKind::Model: delete static_cast<STestModel*>(Payload); break;
			default: delete static_cast<STestBlob*>(Payload); break;
		}
	}

	[[nodiscard]] virtual const void* GetPlaceholder (
		assets::EPlaceholder Placeholder,
		reflect::TypeId /*Type*/,
		reflect::TypeId /*RowType*/) const override
	{
		return Placeholder == assets::EPlaceholder::Loading ? &Loading : &Failed;
	}

	// Pool, null by default: the manager charges the slot to its CpuData pool.
	[[nodiscard]] virtual assets::IResidencyPool* GetPool () const override { return Pool; }

	// The eviction tie-break (§8.7): the payload's text length, so tests can order equal candidates by it.
	[[nodiscard]] virtual uint64 GetReloadCost (const void* Payload) const override
	{
		return Payload != nullptr ? static_cast<const STestBlob*>(Payload)->Text.Len() : 0u;
	}

	// ---- Helpers ----

	// The chunks' bytes as text: chunk 0, then "|" and each later one.
	[[nodiscard]] static FString TextOf (std::span<const assets::SAssetHeapBlock> Chunks)
	{
		FString text;
		for (size_t i = 0u; i < Chunks.size(); ++i)
		{
			if (i != 0u)
			{
				text += "|";
			}
			text +=
				FStringView(static_cast<const char*>(Chunks[i].GetData()), static_cast<uint32>(Chunks[i].GetSize()));
		}
		return text;
	}

	// The GUIDs of the "hard <32 hex digits>" words of Text: a model's hard dependencies.
	[[nodiscard]] static std::vector<assets::SGuid> ParseHardDependencies (FStringView Text)
	{
		std::vector<assets::SGuid> guids;
		constexpr FStringLiteral prefix = "hard ";
		for (uint32 at = Text.Find(prefix); at != FStringView::NotFound; at = Text.Find(prefix, at + 1u))
		{
			if (at + prefix.Len() + assets::SGuid::TextLength <= Text.Len())
			{
				if (const std::optional<assets::SGuid> guid =
					assets::SGuid::Parse(Text.Mid(at + prefix.Len(), assets::SGuid::TextLength)))
				{
					guids.push_back(*guid);
				}
			}
		}
		return guids;
	}

	// MakeSubId of each "import-own <label>" line's label (to the line's end, or a chunk's "|"): a model's own sub-assets.
	[[nodiscard]] static std::vector<uint64> ParseOwnImports (FStringView Text)
	{
		std::vector<uint64> subIds;
		constexpr FStringLiteral prefix = "import-own ";
		for (uint32 at = Text.Find(prefix); at != FStringView::NotFound; at = Text.Find(prefix, at + 1u))
		{
			const uint32 start = at + prefix.Len();
			uint32 end = start;
			while (end < Text.Len() && Text[end] != '\n' && Text[end] != '|')
			{
				++end;
			}
			if (end > start)
			{
				subIds.push_back(assets::MakeSubId(Text.Mid(start, end - start)));
			}
		}
		return subIds;
	}

private:
	EKind Kind;
	FString Name;
	STestBlob Loading;
	STestBlob Failed;
	assets::SAssetTypeInfo Info;
};


/**
 * The family in a local CAssetTypeRegistry, at fixed indices: 0 an unknown type with no runtime, 1 Model (index 1 is
 * EAssetTypeIndex::Raw, which the build service's test importers record, so a real registry's records load as models),
 * 2 Blob, 3 Continue, 4 Worker. Give it to SStreamableDesc::AssetTypes.
 */
struct STestAssetTypes
{
	CTestAssetType Model { CTestAssetType::EKind::Model, "Test.Model" };
	CTestAssetType Blob { CTestAssetType::EKind::Blob, "Test.Blob" };
	CTestAssetType Continue { CTestAssetType::EKind::Continue, "Test.Continue" };
	CTestAssetType Worker { CTestAssetType::EKind::Worker, "Test.Worker" };
	assets::CAssetTypeRegistry Registry;

	static constexpr assets::EAssetTypeIndex ModelIndex = static_cast<assets::EAssetTypeIndex>(1u);
	static constexpr assets::EAssetTypeIndex BlobIndex = static_cast<assets::EAssetTypeIndex>(2u);
	static constexpr assets::EAssetTypeIndex ContinueIndex = static_cast<assets::EAssetTypeIndex>(3u);
	static constexpr assets::EAssetTypeIndex WorkerIndex = static_cast<assets::EAssetTypeIndex>(4u);

	STestAssetTypes ()
	{
		assets::SAssetTypeInfo unknown;
		unknown.Name = "Test.Unknown";
		(void)Registry.Register(unknown);
		(void)Registry.Register(Model.GetInfoRef());
		(void)Registry.Register(Blob.GetInfoRef());
		(void)Registry.Register(Continue.GetInfoRef());
		(void)Registry.Register(Worker.GetInfoRef());
	}

	[[nodiscard]] bool IsRegistered () const noexcept
	{
		return Registry.GetCount() == 5u && Registry.Get(ModelIndex).Runtime == &Model
			&& Registry.Get(WorkerIndex).Runtime == &Worker;
	}

	void ResetCounters () noexcept
	{
		Model.ResetCounters();
		Blob.ResetCounters();
		Continue.ResetCounters();
		Worker.ResetCounters();
	}
};
}


FRT_DECLARE_TYPE(frt::test::STestBlob, "Test.RuntimeBlob");
