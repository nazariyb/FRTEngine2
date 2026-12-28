#pragma once

#include <algorithm>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <system_error>
#include <vector>

#include "Assets/Runtime/FakeIoBackend.h"
#include "Assets/Runtime/TestAssetTypes.h"

#include "Assets/AssetId.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/Catalog/CatalogView.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/PrimaryAssetId.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/BuildProvider.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Containers/String.h"
#include "Hash/Compression.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Process.h"
#include "Platform/Timestamp.h"


/**
 * The streamable manager's test world (M6 brief, G6; the only fake catalog):
 *
 * - CFakeCatalog: an ICatalog over records the test adds (id, asset type, reflected type, path, row type, hard edges),
 *   aliases, rows, primary names and former ones, bundles, a settable initial-scan state, ids it reports changed, a hook
 *   run in every Tick (a registry committing during a wait), a settable next deadline and the view the test built
 *   (SetView). A record added by its SAssetId hands that id out (FindAssetId, so the manager's slot carries it, M9a's S0
 *   amendment O20); one added by its id64 alone has none to hand out, and FindAssetId answers nullopt for it, as M6's
 *   catalogs did for every record. Every primary asset and bundle member counts as shipped, but the members a test gives
 *   SetOmittedBundleMembers. Every label is known, but for the sub-assets that a test gives SetUnlabelled.
 * - CFakeBuildProvider: an IBuildProvider whose answer per id the test scripts - Ready (the default for an id it was never
 *   told about), Building for a number of ticks (or until Finish), Failed - with the calls it received recorded; a build
 *   that finishes, a rebuild after ReportReadFailure and a Retry run the test's OnBuilt first (to publish the chunks).
 * - CStreamableTestAccess: the fixture class CStreamableManager::CEngineAccess befriends (Pump, SetDeterministic,
 *   UnloadAll ...).
 * - CStreamableTestWorld: a manager over all of these, with its own CAssetHeap, slot table, worker pool, CFakeIoBackend (or
 *   one wrapping CBlockingIoBackend over real files), CDdcChunkSource under a non-ASCII temp directory and CIoDispatcher;
 *   AddAsset publishes an asset's chunks (one file per asset) and describes it to the catalog (AddChunks publishes them
 *   alone, for a world whose manager reads another catalog: SStreamableWorldDesc::Catalog, a real registry's or a cooked
 *   one). Its destructor releases, unloads, drains and checks the fake's ViolationCount and the heap's counters in that
 *   order.
 */
namespace frt::test
{
// Deterministic test ids: the canonical id64 of GUID n (so "upstream <guid>" lines resolve through the catalog too).
[[nodiscard]] inline assets::SGuid TestGuid (uint32 N) noexcept
{
	assets::SGuid guid;
	guid.Bytes[0] = 0xA5u;
	guid.Bytes[1] = 0x6Cu;
	std::memcpy(guid.Bytes + 4u, &N, sizeof(N));
	guid.Bytes[15] = 0x01u;
	return guid;
}

[[nodiscard]] inline SAssetId64 TestId (uint32 N) noexcept
{
	return assets::MakeAssetId64(assets::SAssetId { TestGuid(N), 0u });
}


class CFakeCatalog final : public assets::ICatalog
{
public:
	struct SRecord
	{
		assets::SCatalogEntry Entry;
		FString Path;
		std::vector<std::pair<SAssetId64, bool>> HardDeps;
		std::optional<assets::SAssetId> AssetId;   // FindAssetId's answer: set by the SAssetId form of Add
	};


	void Add (
		SAssetId64 Id,
		assets::EAssetTypeIndex AssetType,
		reflect::TypeId Type = reflect::InvalidTypeId,
		FStringView Path = {},
		reflect::TypeId RowType = reflect::InvalidTypeId)
	{
		SRecord& record = Records[Id.Value];
		record.Entry.AssetType = AssetType;
		record.Entry.Type = Type;
		record.Entry.Index = static_cast<uint32>(Records.size() - 1u);
		record.Entry.RowType = RowType;
		record.Path = Path;
	}

	// The same, keyed by MakeAssetId64(Id), with Id the persistent id FindAssetId hands out.
	void Add (
		const assets::SAssetId& Id,
		assets::EAssetTypeIndex AssetType,
		reflect::TypeId Type = reflect::InvalidTypeId,
		FStringView Path = {},
		reflect::TypeId RowType = reflect::InvalidTypeId)
	{
		const SAssetId64 id = assets::MakeAssetId64(Id);
		Add(id, AssetType, Type, Path, RowType);
		Records[id.Value].AssetId = Id;
	}

	void AddHardDependency (SAssetId64 Owner, SAssetId64 Target, bool bRow = false)
	{
		Records[Owner.Value].HardDeps.emplace_back(Target, bRow);
	}

	void Remove (SAssetId64 Id) { Records.erase(Id.Value); }
	void AddAlias (SAssetId64 Alias, SAssetId64 Canonical) { Aliases[Alias.Value] = Canonical.Value; }
	void AddRow (SAssetId64 Table, FStringView Key, SAssetId64 Row) { Rows[{ Table.Value, FString(Key) }] = Row.Value; }

	// Id is the primary asset Alias:Name (its current name). The alias is interned, as its type's registration would.
	void AddPrimary (FStringView Alias, FStringView Name, SAssetId64 Id)
	{
		const uint32 alias = assets::InternPrimaryAlias(Alias);
		RemovePrimary(Id);
		Primaries[{ alias, FString(Name).FoldCase() }] = Id.Value;
		PrimaryIds[Id.Value] = assets::SPrimaryAssetId { alias, FString(Name) };
	}

	// Id is no primary asset any more; its former names and bundles stay.
	void RemovePrimary (SAssetId64 Id)
	{
		std::erase_if(Primaries, [Id] (const auto& Entry) { return Entry.second == Id.Value; });
		PrimaryIds.erase(Id.Value);
	}

	// Alias:Name resolves to Id while no live name is equal to it; it is no name of Id's to list.
	void AddFormerPrimary (FStringView Alias, FStringView Name, SAssetId64 Id)
	{
		FormerPrimaries[{ assets::InternPrimaryAlias(Alias), FString(Name).FoldCase() }] = Id.Value;
	}

	// Owner's bundle Bundle holds exactly Members (a repeated call replaces it). Owner is primary: AddPrimary.
	void SetBundle (SAssetId64 Owner, FStringView Bundle, std::span<const SAssetId64> Members)
	{
		std::set<uint64>& members = Bundles[{ Owner.Value, FString(Bundle).FoldCase() }];
		members.clear();
		for (const SAssetId64 member : Members)
		{
			members.insert(member.Value);
		}
	}

	void SetBundle (SAssetId64 Owner, FStringView Bundle, std::initializer_list<SAssetId64> Members)
	{
		SetBundle(Owner, Bundle, std::span<const SAssetId64>(Members.begin(), Members.size()));
	}

	// The members of Owner's bundle Bundle that the cook leaves out: exactly Members, which only ForEachOmittedBundleMember
	// visits. The bundle is there then, with no other member until SetBundle gives it some.
	void SetOmittedBundleMembers (SAssetId64 Owner, FStringView Bundle, std::initializer_list<SAssetId64> Members)
	{
		const std::pair<uint64, FString> key { Owner.Value, FString(Bundle).FoldCase() };
		(void)Bundles[key];
		std::set<uint64>& omitted = OmittedMembers[key];
		omitted.clear();
		for (const SAssetId64 member : Members)
		{
			omitted.insert(member.Value);
		}
	}

	void RemoveBundle (SAssetId64 Owner, FStringView Bundle)
	{
		const std::pair<uint64, FString> key { Owner.Value, FString(Bundle).FoldCase() };
		Bundles.erase(key);
		OmittedMembers.erase(key);
	}

	// What GetView answers; the test keeps what the view's spans point into.
	void SetView (const assets::SCatalogView& InView) { View = InView; }
	void SetInitialScanComplete (bool bComplete) { bScanComplete = bComplete; }
	void MarkChanged (SAssetId64 Id) { Changed.push_back(Id); }

	// Runs at the start of every Tick, with its scope (a registry committing a delta inside a wait or a frame).
	std::function<void(assets::EPumpScope)> OnTick;
	// What GetNextDeadline answers (platform-clock seconds; negative: none).
	double NextDeadline = -1.0;
	uint32 FrameTicks = 0u;
	uint32 WaitTicks = 0u;

	[[nodiscard]] bool Contains (SAssetId64 Id) const { return Records.contains(Id.Value); }

	// ---- ICatalog ----
	[[nodiscard]] virtual SAssetId64 ResolveAlias (SAssetId64 Id) const override
	{
		if (Records.contains(Id.Value))
		{
			return Id;
		}
		const auto it = Aliases.find(Id.Value);
		return it != Aliases.end() && Records.contains(it->second) ? SAssetId64 { it->second } : SAssetId64 {};
	}

	[[nodiscard]] virtual std::optional<assets::SCatalogEntry> Find (SAssetId64 Id) const override
	{
		const auto it = Records.find(Id.Value);
		return it != Records.end() ? std::optional<assets::SCatalogEntry>(it->second.Entry) : std::nullopt;
	}

	virtual void ForEachHardDependency (
		SAssetId64 Id,
		TFunctionRef<void(SAssetId64 Target, bool bRow)> Visit) const override
	{
		const auto it = Records.find(Id.Value);
		if (it == Records.end())
		{
			return;
		}
		for (const auto& [target, bRow] : it->second.HardDeps)
		{
			Visit(target, bRow);
		}
	}

	[[nodiscard]] virtual std::optional<SAssetId64> ResolvePath (FStringView MountPath) const override
	{
		for (const auto& [id, record] : Records)
		{
			if (record.Path == MountPath)
			{
				return SAssetId64 { id };
			}
		}
		return std::nullopt;
	}

	[[nodiscard]] virtual std::optional<SAssetId64> ResolvePrimary (FStringView Alias, FStringView Name) const override
	{
		const std::optional<uint32> alias = assets::FindPrimaryAlias(Alias);
		if (!alias.has_value())
		{
			return std::nullopt;
		}
		const std::pair<uint32, FString> key { *alias, FString(Name).FoldCase() };
		for (const auto* names : { &Primaries, &FormerPrimaries })
		{
			if (const auto it = names->find(key); it != names->end())
			{
				return SAssetId64 { it->second };
			}
		}
		return std::nullopt;
	}

	[[nodiscard]] virtual std::optional<SAssetId64> ResolveRow (SAssetId64 Table, FStringView RowKey) const override
	{
		const auto it = Rows.find({ Table.Value, FString(RowKey) });
		return it != Rows.end() ? std::optional<SAssetId64>(SAssetId64 { it->second }) : std::nullopt;
	}

	virtual void GetDebugName (SAssetId64 Id, FString& Out) const override
	{
		const auto it = Records.find(Id.Value);
		Out +=
			it != Records.end() && !it->second.Path.IsEmpty() ? it->second.Path : FString::Format("{:016x}", Id.Value);
	}

	[[nodiscard]] virtual bool IsInitialScanComplete () const override { return bScanComplete; }

	virtual void Tick (assets::EPumpScope Scope) override
	{
		(Scope == assets::EPumpScope::Wait ? WaitTicks : FrameTicks) += 1u;
		if (OnTick)
		{
			OnTick(Scope);
		}
	}

	[[nodiscard]] virtual double GetNextDeadline () const override { return NextDeadline; }

	virtual void DrainChanged (TFunctionRef<void(SAssetId64 Id)> Visit) override
	{
		std::vector<SAssetId64> changed;
		changed.swap(Changed);
		for (const SAssetId64 id : changed)
		{
			Visit(id);
		}
	}

	[[nodiscard]] virtual std::optional<assets::SAssetId> FindAssetId (SAssetId64 Id) const override
	{
		const auto it = Records.find(Id.Value);
		return it != Records.end() ? it->second.AssetId : std::nullopt;
	}

	virtual bool ForEachBundleMember (
		SAssetId64 Id,
		FStringView Bundle,
		TFunctionRef<void(SAssetId64 Member)> Visit) const override
	{
		const auto it = Bundles.find({ Id.Value, FString(Bundle).FoldCase() });
		if (it == Bundles.end() || !PrimaryIds.contains(Id.Value))
		{
			return false;
		}
		for (const uint64 member : it->second)
		{
			Visit(SAssetId64 { member });
		}
		return true;
	}

	virtual void ForEachPrimary (
		FStringView Alias,
		TFunctionRef<void(FStringView Name, SAssetId64 Id)> Visit) const override
	{
		const std::optional<uint32> alias = assets::FindPrimaryAlias(Alias);
		for (const auto& [name, id] : Primaries)
		{
			if (alias == name.first)
			{
				Visit(PrimaryIds.at(id).Name, SAssetId64 { id });
			}
		}
	}

	[[nodiscard]] virtual bool GetPrimaryId (SAssetId64 Id, assets::SPrimaryAssetId& Out) const override
	{
		const auto it = PrimaryIds.find(Id.Value);
		if (it == PrimaryIds.end())
		{
			return false;
		}
		Out = it->second;
		return true;
	}

	[[nodiscard]] virtual const assets::SCatalogView* GetView () const override { return &View; }

	// Asset's file is the one that may have the sub-asset Id, which no record here names; an Asset with an invalid Id: none is.
	void SetUnlabelled (SAssetId64 Id, const assets::UnlabelledAsset_D& Asset) { Unlabelled[Id.Value] = Asset; }

	[[nodiscard]] virtual assets::UnlabelledAsset_D FindUnlabelledAsset (
		SAssetId64 Id,
		FStringView MountPath) const override
	{
		const auto it = MountPath.IsEmpty() ? Unlabelled.find(Id.Value) : Unlabelled.end();
		return it != Unlabelled.end() ? it->second : assets::UnlabelledAsset_D {};
	}

	// A change of Id is known and not listed yet, or no more.
	void SetHeldBack (SAssetId64 Id, bool bHeld)
	{
		bHeld ? (void)HeldBack.insert(Id.Value) : (void)HeldBack.erase(Id.Value);
	}

	[[nodiscard]] virtual bool HoldsChangeOf (SAssetId64 Id) const override { return HeldBack.contains(Id.Value); }

	void SetPathLookup (bool bPaths) noexcept { bPathLookup = bPaths; }
	[[nodiscard]] virtual bool HasPathLookup () const override { return bPathLookup; }

	virtual void ForEachOmittedBundleMember (
		SAssetId64 Id,
		FStringView Bundle,
		TFunctionRef<void(SAssetId64 Member)> Visit) const override
	{
		const auto it = OmittedMembers.find({ Id.Value, FString(Bundle).FoldCase() });
		if (it == OmittedMembers.end() || !PrimaryIds.contains(Id.Value))
		{
			return;
		}
		for (const uint64 member : it->second)
		{
			Visit(SAssetId64 { member });
		}
	}

private:
	std::map<uint64, SRecord> Records;
	std::map<uint64, uint64> Aliases;
	std::map<std::pair<uint64, FString>, uint64> Rows;
	// (alias, folded name) -> id: the current names, and the former ones; by id, the name as it is shown.
	std::map<std::pair<uint32, FString>, uint64> Primaries;
	std::map<std::pair<uint32, FString>, uint64> FormerPrimaries;
	std::map<uint64, assets::SPrimaryAssetId> PrimaryIds;
	// (owner, folded bundle name) -> its members, by id: the shipped ones, and those left out.
	std::map<std::pair<uint64, FString>, std::set<uint64>> Bundles;
	std::map<std::pair<uint64, FString>, std::set<uint64>> OmittedMembers;
	assets::SCatalogView View;
	std::map<uint64, assets::UnlabelledAsset_D> Unlabelled;
	std::vector<SAssetId64> Changed;
	std::set<uint64> HeldBack;
	bool bScanComplete = true;
	bool bPathLookup = true;
};


class CFakeBuildProvider final : public assets::IBuildProvider
{
public:
	static constexpr uint32 Held = ~0u;   // Building until Finish

	// Publishes an id's chunks when a build of it finishes (a first build, a rebuild after a read failure, a Retry).
	std::function<void(SAssetId64)> OnBuilt;
	uint32 RebuildTicks = 1u;

	void SetReady (SAssetId64 Id) { Assets[Id.Value] = SAsset {}; }
	void SetBuilding (SAssetId64 Id, uint32 Ticks) { Assets[Id.Value] = SAsset { EState::Building, Ticks, {} }; }
	void SetFailed (SAssetId64 Id, FStringView Why) { Assets[Id.Value] = SAsset { EState::Failed, 0u, FString(Why) }; }

	// A held build finishes now (OnBuilt runs) and Ensure answers Ready.
	void Finish (SAssetId64 Id)
	{
		Assets[Id.Value] = SAsset {};
		if (OnBuilt)
		{
			OnBuilt(Id);
		}
	}

	void MarkChanged (SAssetId64 Id) { Changed.push_back(Id); }

	uint32 Ensures = 0u;
	uint32 ReadFailures = 0u;
	uint32 Retries = 0u;
	uint32 Builds = 0u;   // builds that finished
	std::vector<std::pair<SAssetId64, assets::ELoadPriority>> Escalations;
	std::vector<assets::ELoadPriority> EnsurePriorities;

	// ---- IBuildProvider ----
	[[nodiscard]] virtual assets::EEnsureResult Ensure (SAssetId64 Id, assets::ELoadPriority Priority) override
	{
		++Ensures;
		EnsurePriorities.push_back(Priority);
		const auto it = Assets.find(Id.Value);
		if (it == Assets.end())
		{
			return assets::EEnsureResult::Ready;
		}
		switch (it->second.State)
		{
			case EState::Building: return assets::EEnsureResult::Building;
			case EState::Failed: return assets::EEnsureResult::Failed;
			default: return assets::EEnsureResult::Ready;
		}
	}

	virtual void Escalate (SAssetId64 Id, assets::ELoadPriority Priority) override
	{
		Escalations.emplace_back(Id, Priority);
	}

	virtual void Retry (SAssetId64 Id) override
	{
		++Retries;
		const auto it = Assets.find(Id.Value);
		if (it != Assets.end() && it->second.State == EState::Failed)
		{
			it->second = SAsset { EState::Building, 1u, {} };
		}
	}

	virtual void Tick (assets::EPumpScope /*Scope*/) override
	{
		std::vector<uint64> finished;
		for (auto& [id, asset] : Assets)
		{
			if (asset.State == EState::Building && asset.TicksLeft != Held && --asset.TicksLeft == 0u)
			{
				finished.push_back(id);
			}
		}
		for (const uint64 id : finished)
		{
			Assets[id] = SAsset {};
			++Builds;
			if (OnBuilt)
			{
				OnBuilt(SAssetId64 { id });
			}
		}
	}

	virtual void RunTransient (
		SAssetId64 /*Id*/,
		std::shared_ptr<const assets::DocumentSnapshot_D> /*Document*/,
		uint64 /*Revision*/) override
	{}

	[[nodiscard]] virtual assets::EEnsureResult ReportReadFailure (SAssetId64 Id) override
	{
		++ReadFailures;
		Assets[Id.Value] = SAsset { EState::Building, RebuildTicks, {} };
		return assets::EEnsureResult::Building;
	}

	virtual bool GetFailure (SAssetId64 Id, FString& Out) const override
	{
		const auto it = Assets.find(Id.Value);
		if (it == Assets.end() || it->second.State != EState::Failed)
		{
			return false;
		}
		Out += it->second.Failure;
		return true;
	}

	// Now while a counted build runs (a wait polls the ticks along), none otherwise.
	[[nodiscard]] virtual double GetNextDeadline () const override
	{
		const bool bCounting = std::any_of(Assets.begin(), Assets.end(), [] (const auto& Entry)
		{
			return Entry.second.State == EState::Building && Entry.second.TicksLeft != Held;
		});
		return bCounting ? platform::TimestampToSeconds(platform::ReadTimestamp()) : -1.0;
	}

	[[nodiscard]] virtual bool IsIdle () const override
	{
		return std::none_of(
			Assets.begin(), Assets.end(), [] (const auto& Entry) { return Entry.second.State == EState::Building; });
	}

	virtual void DrainChanged (TFunctionRef<void(SAssetId64 Id)> Visit) override
	{
		std::vector<SAssetId64> changed;
		changed.swap(Changed);
		for (const SAssetId64 id : changed)
		{
			Visit(id);
		}
	}

private:
	enum class EState : uint8
	{
		Ready,
		Building,
		Failed,
	};


	struct SAsset
	{
		EState State = EState::Ready;
		uint32 TicksLeft = 0u;
		FString Failure;
	};


	std::map<uint64, SAsset> Assets;
	std::vector<SAssetId64> Changed;
};


// The fixture CStreamableManager::CEngineAccess befriends.
class CStreamableTestAccess
{
public:
	[[nodiscard]] static assets::CStreamableManager::CEngineAccess Engine (assets::CStreamableManager& Manager)
	{
		return assets::CStreamableManager::CEngineAccess(Manager);
	}
};


struct SStreamableWorldDesc
{
	uint64 Seed = 1u;
	CFakeIoBackend::EMode Mode = CFakeIoBackend::EMode::Scheduled;
	double MaxDelayMs = 0.0;
	double LateFraction = 0.0;
	double LateDelayMs = 0.0;
	bool bProvider = false;   // a CFakeBuildProvider (dev: unknown ids are LOAD001, read failures are misses)
	uint32 Threads = 2u;
	platform::IIoBackend* Inner = nullptr;                // the fake wraps it (CBlockingIoBackend): the chunks are written to real files
	bool bSharedFile = false;                             // every asset's chunks in one file (one open: a request's groups go out as one batch)
	FStringView Name = "Streamable";                      // part of the temp directory's name
	uint64 CpuDataBudgetBytes = 512ull * 1024u * 1024u;   // SStreamableDesc's
	uint32 SoftCacheMinFrames = 120u;
	assets::CLoadSet* ModuleSet = nullptr;   // the stage's sets the barrier clears and checks (SStreamableDesc)
	assets::CLoadSet* GlobalSet = nullptr;
	// The manager's catalog instead of the world's fake (a real registry's CRegistryCatalog, a CCookedRegistry); it outlives
	// the world. AddChunks then publishes what the manager reads.
	assets::ICatalog* Catalog = nullptr;
	// The manager's asset types instead of the world's family (Types: Model at Raw's index, Blob at Texture's, ...): a test of
	// a real registry's records of other asset types (a glTF's frt.Model, frt.Mesh and frt.Material) puts test types at
	// their indices; it outlives the world.
	const assets::CAssetTypeRegistry* AssetTypes = nullptr;
};


class CStreamableTestWorld
{
public:
	explicit CStreamableTestWorld (const SStreamableWorldDesc& Desc = {})
		: Fake(MakeFakeDesc(Desc))
		, Pool(jobs::SWorkerPoolDesc { .ThreadCount = Desc.Threads, .Name = "FRT StreamTest" })
		, Root(MakeRoot(Desc.Name))
		, Source(Root)
		, Dispatcher(Fake, Source, Pool, &Heap)
	{
		bWritesFiles = Desc.Inner != nullptr;
		bSharedFile = Desc.bSharedFile;
		if (Desc.Inner != nullptr)
		{
			Fake.SetInner(Desc.Inner);
		}
		Table.StartUp();
		if (Desc.bProvider)
		{
			Provider.OnBuilt = [this] (SAssetId64 Id) { Republish(Id); };
		}
		assets::SStreamableDesc desc;
		desc.Catalog = Desc.Catalog != nullptr ? Desc.Catalog : &Catalog;
		desc.Dispatcher = &Dispatcher;
		desc.BuildProvider = Desc.bProvider ? &Provider : nullptr;
		desc.AssetTypes = Desc.AssetTypes != nullptr ? Desc.AssetTypes : &Types.Registry;
		desc.WorkerPool = &Pool;
		desc.Heap = &Heap;
		desc.CpuDataBudgetBytes = Desc.CpuDataBudgetBytes;
		desc.SoftCacheMinFrames = Desc.SoftCacheMinFrames;
		desc.ModuleSet = Desc.ModuleSet;
		desc.GlobalSet = Desc.GlobalSet;
		Manager = std::make_unique<assets::CStreamableManager>(desc);
	}

	~CStreamableTestWorld ()
	{
		ShutDown();
		std::error_code ec;
		std::filesystem::remove_all(Root, ec);
	}

	CStreamableTestWorld (const CStreamableTestWorld&) = delete;
	CStreamableTestWorld& operator= (const CStreamableTestWorld&) = delete;

	// Releases what the test still holds, unloads every slot, drains the dispatcher and the pool, destroys the manager and
	// shuts the slot table down; afterwards ViolationCount and the heap's counters can be checked. Idempotent.
	void ShutDown ()
	{
		if (!Manager)
		{
			return;
		}
		Handles.clear();
		Engine().UnloadAll();
		Dispatcher.DrainForBarrier();
		(void)Dispatcher.DrainCompletions([] (assets::SIoGroupResult&) {});
		Pool.CancelAllAndDrain();
		Manager.reset();
		(void)Dispatcher.DrainCompletions([] (assets::SIoGroupResult&) {});
		LeakedSlots = Table.ShutDown();
		for (const SAssetId64 id : Published)
		{
			Source.Forget(id);
		}
	}

	[[nodiscard]] assets::CStreamableManager& Get () { return *Manager; }

	[[nodiscard]] assets::CStreamableManager::CEngineAccess Engine ()
	{
		return CStreamableTestAccess::Engine(*Manager);
	}

	// One frame: CEngineAccess::Pump with the next frame number.
	void Pump (double FinalizeBudgetMs = 1000.0)
	{
		++Frame;
		Engine().Pump(assets::SPumpParams { Frame, FinalizeBudgetMs });
	}

	// Publishes an asset's chunks (chunk 0 the Header) as one file served by the fake (or written to disk when the fake
	// wraps a real backend), and adds it to the catalog. Zstd stores each chunk as one zstd frame.
	void AddAsset (
		SAssetId64 Id,
		assets::EAssetTypeIndex AssetType,
		std::vector<FString> Chunks,
		assets::EChunkCodec Codec = assets::EChunkCodec::None,
		reflect::TypeId Type = reflect::InvalidTypeId)
	{
		Catalog.Add(Id, AssetType, Type, FString::Format("/Project/Test/{:016x}", Id.Value));
		AddChunks(Id, std::move(Chunks), Codec);
	}

	// Publishes an asset's chunks as AddAsset does, without describing it to the fake catalog.
	void AddChunks (SAssetId64 Id, std::vector<FString> Chunks, assets::EChunkCodec Codec = assets::EChunkCodec::None)
	{
		SAssetFiles& files = Assets[Id.Value];
		files.Chunks = std::move(Chunks);
		files.Codec = Codec;
		Republish(Id);
	}

	// Writes the asset's file and publishes its locations again (what a finished build does). With bSharedFile the chunks
	// are appended to the one shared file (an asset published once).
	void Republish (SAssetId64 Id)
	{
		const auto it = Assets.find(Id.Value);
		if (it == Assets.end())
		{
			return;
		}
		const SAssetFiles& asset = it->second;
		const FString file =
			bSharedFile ? FString("c/shared.chunk") : FString::Format("c/{:016x}-{}.chunk", Id.Value, asset.Version);
		std::vector<uint8> own;
		std::vector<uint8>& bytes = bSharedFile ? SharedBytes : own;
		std::vector<assets::SDdcValueLocation> locations;
		for (const FString& chunk : asset.Chunks)
		{
			const std::span<const uint8> raw(reinterpret_cast<const uint8*>(chunk.GetData()), chunk.Len());
			std::vector<uint8> stored(raw.begin(), raw.end());
			if (asset.Codec == assets::EChunkCodec::Zstd)
			{
				stored = compression::CompressZstd(raw);
			}
			bytes.resize((bytes.size() + 15u) & ~size_t(15u), 0xA5u);
			assets::SDdcValueLocation& location = locations.emplace_back();
			location.File = file;
			location.Offset = bytes.size();
			location.StoredSize = static_cast<uint32>(stored.size());
			location.RawSize = static_cast<uint32>(raw.size());
			location.Codec = asset.Codec;
			location.RawHash = hash::HashContent(raw);
			bytes.insert(bytes.end(), stored.begin(), stored.end());
		}
		(void)Source.Publish(Id, locations);
		Published.insert(Id);
		const FString path = PathOf(file);
		if (bWritesFiles && bSharedFile)
		{
			bSharedDirty = true;   // written once, by WriteSharedFile, before the first request reads it
		}
		else if (bWritesFiles)
		{
			std::error_code ec;
			std::filesystem::create_directories(path.ToPath().parent_path(), ec);
			(void)platform::WriteFileBytes(path.ToPath(), bytes);
		}
		else
		{
			Fake.AddFile(path, bytes);
		}
	}

	// bSharedFile over real files: writes the shared file once every asset was added.
	void WriteSharedFile ()
	{
		if (!bSharedDirty)
		{
			return;
		}
		bSharedDirty = false;
		const FString path = PathOf("c/shared.chunk");
		std::error_code ec;
		std::filesystem::create_directories(path.ToPath().parent_path(), ec);
		(void)platform::WriteFileBytes(path.ToPath(), SharedBytes);
	}

	// Changes an asset's chunks: the next publication (a build finishing, Republish) serves them.
	void SetChunks (SAssetId64 Id, std::vector<FString> Chunks)
	{
		SAssetFiles& asset = Assets[Id.Value];
		asset.Chunks = std::move(Chunks);
		++asset.Version;
	}

	// The absolute path the dispatcher's open task asks the backend for (CDdcChunkSource's).
	[[nodiscard]] FString PathOf (FStringView File) const
	{
		const std::optional<uint32> index = Source.FindFileIndex(File);
		FString path;
		if (index.has_value())
		{
			(void)Source.OpenFile(*index, path);
		}
		return path;
	}

	[[nodiscard]] FString FileOf (SAssetId64 Id) const
	{
		const auto it = Assets.find(Id.Value);
		return PathOf(FString::Format("c/{:016x}-{}.chunk", Id.Value, it != Assets.end() ? it->second.Version : 0u));
	}

	// The payload text of a slot (every test payload is an STestBlob).
	[[nodiscard]] FString TextOf (assets::HAsset Slot) const
	{
		const auto* payload = static_cast<const STestBlob*>(assets::detail::GetPayload(Slot));
		return payload != nullptr ? payload->Text : FString("<null>");
	}

	[[nodiscard]] assets::EAssetState StateOf (assets::HAsset Slot) const { return Table.GetState(Slot); }

	[[nodiscard]] uint32 CountOf (assets::HAsset Slot, assets::ESlotCount Count) const
	{
		return Table.GetCount(Slot, Count);
	}

	// Declared first, destroyed last: every block goes back into it. The fake comes before any destination (liveness).
	assets::CAssetHeap Heap;
	CFakeIoBackend Fake;
	assets::CSlotTable Table { 64u * 1024u };
	jobs::CWorkerPool Pool;
	std::filesystem::path Root;
	assets::CDdcChunkSource Source;
	assets::CIoDispatcher Dispatcher;
	CFakeCatalog Catalog;
	CFakeBuildProvider Provider;
	STestAssetTypes Types;
	std::unique_ptr<assets::CStreamableManager> Manager;
	std::vector<assets::CStreamableHandle> Handles;   // released first at ShutDown
	uint64 Frame = 0u;
	uint32 LeakedSlots = 0u;

private:
	struct SAssetFiles
	{
		std::vector<FString> Chunks;
		assets::EChunkCodec Codec = assets::EChunkCodec::None;
		uint32 Version = 0u;
	};


	static CFakeIoBackend::SDesc MakeFakeDesc (const SStreamableWorldDesc& Desc)
	{
		CFakeIoBackend::SDesc fake;
		fake.Seed = Desc.Seed;
		fake.Mode = Desc.Mode;
		fake.MaxDelayMs = Desc.MaxDelayMs;
		fake.LateFraction = Desc.LateFraction;
		fake.LateDelayMs = Desc.LateDelayMs;
		fake.bReportCancelledAtOnce = Desc.Mode == CFakeIoBackend::EMode::ManualStep;
		return fake;
	}

	static std::filesystem::path MakeRoot (FStringView Name)
	{
		static std::atomic<uint32> counter { 0u };
		return std::filesystem::temp_directory_path()
			/ FString::Format("FRT Потік 流 {} {} {}", Name, platform::GetCurrentProcessId(), counter.fetch_add(1u))
				.ToPath();
	}

	std::map<uint64, SAssetFiles> Assets;
	std::set<SAssetId64> Published;
	std::vector<uint8> SharedBytes;
	bool bWritesFiles = false;
	bool bSharedFile = false;
	bool bSharedDirty = false;
};
}
