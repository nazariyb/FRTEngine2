// The streamable manager over the real dev pipeline (M6 V16, decisions 36 and 41's proof; piece G6): CRegistryCatalog over a
// registry of a scratch project with non-ASCII paths, C6's CBuildService over a DDC of its own (never the machine's), S0's
// CDdcChunkSource, A6's CIoDispatcher over CBlockingIoBackend, the test builders (TestBuilders.h) behind two small test
// importers, and the test asset types (TestAssetTypes.h: the records are frt.Raw, which the local type registry loads as
// models). Invariants:
// - V16: a cold-DDC LoadNow of a model whose build reads an upstream that is not built (NotReady once) and that has a hard
//   dependency ends: the wait ticks the build service, so the restart builds the upstream and the model on the main
//   thread's commits inside the one PumpUntil - restarts 1, three steps, the payload Ready with its dependency settled
//   first, no Failed change - in interactive and deterministic mode, with 1 and 4 workers. Each runs in a child process
//   (10 s, then killed), so a deadlock fails the test instead of hanging the suite.
// - Decision 36: under a warm BuildState, a value whose bytes changed under the DDC (a flipped byte: the raw hash, checked
//   in Debug and Development) or whose file is gone is a miss: the load rebuilds once, publishes the right payload with no
//   LOAD001 and no Failed change, and the record is written again; a second load reads it with no rebuild.
// - An empty and a warm DDC publish the same GetChanges sequence in deterministic mode (§8.10's proof at the manager).
// - Decision 55: a hot reload that registers a game builder again under another CodeStamp rebuilds its resident outputs
//   (a held one reloads through a shadow, an unheld Cached one is freed); under the same CodeStamp nothing builds or reloads.
// Every wait is bounded (M7 decisions 39, 40): PumpUntil and WaitUntilComplete with a deadline, test::LoadNowWithin
// (BoundedWaits.h), or V16's child process, killed after 10 s.
#include <gtest/gtest.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <system_error>
#include <thread>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Builders/TestBuilders.h"
#include "Assets/Registry/AssetRegistryTestAccess.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Runtime/BoundedWaits.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/TestAssetTypes.h"
#include "Log/LogCapture.h"

#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/BuilderRegistry.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "BuildConfig.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/IoBackend.h"
#include "Platform/ModuleRelease.h"
#include "Platform/Platform.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;


#if FRT_WITH_DEV_TOOLS
namespace
{
// ---------------- The route from a test file to a test builder ----------------


// A test importer: records frt.Raw, names one builder for the main asset and - for a model - one Hard edge per "hard
// <guid>" line of its source.
class CStreamTestImporter final : public IAssetImporter
{
public:
	CStreamTestImporter (
		FStringLiteral Name,
		std::span<const FStringLiteral> Extensions,
		FStringLiteral Builder,
		FStringView Version,
		bool bInHardEdges)
		: BuilderName(Builder)
		, bHardEdges(bInHardEdges)
	{
		Desc.Name = Name;
		Desc.Extensions = Extensions;
		Desc.AnalyzeVersion = SGuid::Parse(Version).value_or(SGuid {});
		Desc.MainType = EAssetTypeIndex::Raw;
		Desc.bAvailable = true;
	}

	virtual const SImporterDesc& GetInfo () const noexcept override { return Desc; }

	virtual bool Analyze (const SAnalyzeInput& Input, const SResolvedSettings&, SAnalyzeResult& Out) const override
	{
		if (!bHardEdges)
		{
			return true;
		}
		const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Input.Path);
		if (!bytes)
		{
			return false;
		}
		const FStringView text(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size()));
		for (const SGuid& guid : test::CTestAssetType::ParseHardDependencies(text))
		{
			SEdgeDecl edge;
			edge.Target = SAssetId { guid, 0u };
			edge.Flags = EDepFlags::Hard | EDepFlags::Declared;
			Out.Edges.push_back(std::move(edge));
		}
		return true;
	}

	virtual void GetBuilds (const SAnalyzeResult&, std::vector<SBuildRequest>& Out) const override
	{
		Out.push_back(SBuildRequest { BuilderName, 0u });
	}

private:
	SImporterDesc Desc {};
	FStringLiteral BuilderName;
	bool bHardEdges = false;
};


constexpr FStringLiteral CountExtensions[] = { ".stcount" };
constexpr FStringLiteral ModelExtensions[] = { ".stmodel" };
const CStreamTestImporter GCountImporter(
	"Test.StreamCountImporter",
	CountExtensions,
	"Test.Counting",
	"5b1c9d2e3f4a4b5c8d6e7f8091a2b3c4",
	false);
const CStreamTestImporter GModelImporter(
	"Test.StreamModelImporter",
	ModelExtensions,
	"Test.Upstream",
	"6c2d0e3f4a5b4c6d9e7f8091a2b3c4d5",
	true);

reflect::SRegisterContext MakeRegisterContext ()
{
	reflect::SRegisterContext context;
	context.ModuleName = "Core-Test.Streaming";
	for (uint8& byte : context.CodeStamp.Bytes)
	{
		byte = 0x6Bu;
	}
	return context;
}

// No assertion here: the child process calls it before GoogleTest exists.
bool RegisterPipeline ()
{
	static const reflect::SRegisterContext context = MakeRegisterContext();
	bool bRegistered = RegisterGameImporter(GCountImporter, context);
	bRegistered = RegisterGameImporter(GModelImporter, context) && bRegistered;
	for (test::CTestBuilderBase* builder : {
		static_cast<test::CTestBuilderBase*>(&test::GCountingTestBuilder),
		static_cast<test::CTestBuilderBase*>(&test::GUpstreamTestBuilder)
	})
	{
		bRegistered = CBuilderRegistry::Get().RegisterModule(*builder, context) && bRegistered;
		builder->ResetBuildCount();
	}
	return bRegistered;
}

void UnregisterPipeline ()
{
	(void)UnregisterGameImporter(GCountImporter);
	(void)UnregisterGameImporter(GModelImporter);
	(void)CBuilderRegistry::Get().Unregister(test::GCountingTestBuilder);
	(void)CBuilderRegistry::Get().Unregister(test::GUpstreamTestBuilder);
}

std::vector<uint8> ReadBytes (const std::filesystem::path& Path)
{
	std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path);
	return bytes ? std::move(*bytes) : std::vector<uint8>();
}

// The scratch project: U (an upstream the model's build reads), H (the model's hard dependency), Model, two more blobs.
void WriteProject (const test::rules::CRulesTree& Tree)
{
	Tree.WriteEngineRules("FormatVersion: 1\n");
	Tree.WriteProjectRules("FormatVersion: 1\n");
	Tree.WriteProjectContent("Data/U.stcount", "upstream data");
	Tree.WriteProjectContent("Data/H.stcount", "hard data");
	Tree.WriteProjectContent("Data/A.stcount", "alpha");
	Tree.WriteProjectContent("Data/B.stcount", "beta");
	Tree.WriteProjectContent(
		"Data/Model.stmodel",
		FString::Format(
			"upstream {}\nhard {}\n", MakeProvisionalGuid("/Project/Data/U.stcount").ToString(),
			MakeProvisionalGuid("/Project/Data/H.stcount").ToString()).View());
}

/**
 * The model's Hard edge, committed as the registry's own: game importers are recorded ImporterUnavailable until the
 * stage-2 fix to FindAssetImporter (S1 hand-off, "unowned fixes" 2), so the registry never runs CStreamTestImporter's
 * Analyze; the build service still builds the file (it finds the game importer itself). Owner thread, after the scan.
 */
void CommitModelEdges (CAssetRegistry& Registry)
{
	const CRegistryView& view = Registry.Live();
	SAssetData data;
	const std::optional<SRecordId> record = view.FindByPath("/Project/Data/Model.stmodel");
	if (!record || !view.GetRecord(*record, data))
	{
		return;
	}
	SRegistryDelta delta;
	SRecordUpsert model;
	model.FileMountPath = "/Project/Data/Model.stmodel";
	model.Guid = data.Id.Guid;
	model.Type = data.Type;
	model.AssetType = data.AssetType;
	model.Importer = GModelImporter.GetInfo().Name;
	model.ImportStatus = EImportStatus::Analyzed;
	SEdgeDecl edge;
	edge.Target = SAssetId { MakeProvisionalGuid("/Project/Data/H.stcount"), 0u };
	edge.Flags = EDepFlags::Hard | EDepFlags::Declared;
	model.Edges.push_back(std::move(edge));
	delta.RecordUpserts.push_back(std::move(model));
	SAssetRegistryTestAccess::Commit(Registry, std::move(delta));
	Registry.Pump();
}


/**
 * The dev runtime over a scratch project, in this process or the child's: a registry, a DDC, the build service, the chunk
 * source, the dispatcher over CBlockingIoBackend, the catalog and a manager over the test asset types. Shut down in the
 * order the stage does (decision 50).
 */
class CBuildWorld
{
public:
	CBuildWorld (const SMountRoots& Roots, const std::filesystem::path& DdcDir, uint32 Threads)
		: Pool(jobs::SWorkerPoolDesc { .ThreadCount = Threads, .Name = "FRT StreamBuild" })
		, Backend(platform::CreateBlockingIoBackend())
	{
		bOk = Ddc.Open(DdcDir);
		SAssetRegistryDesc registryDesc;
		registryDesc.Mounts = std::make_shared<const CMountTable>(CMountTable::Resolve(Roots, nullptr));
		registryDesc.Pool = &Pool;
		Registry = std::make_unique<CAssetRegistry>(std::move(registryDesc));
		Registry->Start();
		bOk = bOk && Registry->WaitForInitialScan(60.0);
		if (bOk)
		{
			CommitModelEdges(*Registry);
		}
		ProjectDir = Roots.ProjectDir;
		Table.StartUp();
		Source = std::make_unique<CDdcChunkSource>(Ddc.GetRoot());
		Dispatcher = std::make_unique<CIoDispatcher>(*Backend, *Source, Pool, &Heap);
		Catalog = std::make_unique<CRegistryCatalog>(*Registry);
		MakeService();
	}

	~CBuildWorld ()
	{
		DropManager();
		Service.reset();
		Catalog.reset();
		Dispatcher->DrainForBarrier();
		(void)Dispatcher->DrainCompletions([] (SIoGroupResult&) {});
		Pool.CancelAllAndDrain();
		Dispatcher.reset();
		Source.reset();
		(void)Table.ShutDown();
		Registry->ShutDown();
		Registry.reset();
		Ddc.Close();
	}

	void MakeService ()
	{
		SBuildServiceDesc desc;
		desc.Ddc = &Ddc;
		desc.Registry = Registry.get();
		desc.Pool = &Pool;
		desc.ChunkSource = Source.get();
		desc.Dispatcher = Dispatcher.get();
		desc.Heap = &Heap;
		desc.StateRoot = ProjectDir;
		desc.bWriter = true;
		Service = CreateBuildService(desc);
		bOk = bOk && Service != nullptr;
	}

	CStreamableManager& MakeManager (bool bDeterministic)
	{
		SStreamableDesc desc;
		desc.Catalog = Catalog.get();
		desc.Dispatcher = Dispatcher.get();
		desc.BuildProvider = Service.get();
		desc.AssetTypes = &Types.Registry;
		desc.WorkerPool = &Pool;
		desc.Heap = &Heap;
		Manager = std::make_unique<CStreamableManager>(desc);
		Engine().SetDeterministic(bDeterministic, 0u);
		return *Manager;
	}

	void DropManager ()
	{
		if (Manager)
		{
			Handles.clear();
			Engine().UnloadAll();
			Manager.reset();
		}
	}

	[[nodiscard]] CStreamableManager::CEngineAccess Engine () { return test::CStreamableTestAccess::Engine(*Manager); }

	[[nodiscard]] SAssetId64 IdOf (FStringView MountPath) const
	{
		const CRegistryView& view = Registry->Live();
		SAssetData data;
		const std::optional<SRecordId> record = view.FindByPath(MountPath);
		return record && view.GetRecord(*record, data) ? data.Id64 : SAssetId64 {};
	}

	void Pump ()
	{
		++Frame;
		Engine().Pump(SPumpParams { Frame, 1000.0 });
	}

	CDerivedDataCache Ddc;
	jobs::CWorkerPool Pool;
	std::unique_ptr<CAssetRegistry> Registry;
	std::filesystem::path ProjectDir;
	CAssetHeap Heap;
	CSlotTable Table { 4096u };
	std::unique_ptr<platform::IIoBackend> Backend;
	std::unique_ptr<CDdcChunkSource> Source;
	std::unique_ptr<CIoDispatcher> Dispatcher;
	std::unique_ptr<CBuildService> Service;
	std::unique_ptr<CRegistryCatalog> Catalog;
	test::STestAssetTypes Types;
	std::unique_ptr<CStreamableManager> Manager;
	std::vector<CStreamableHandle> Handles;
	uint64 Frame = 0u;
	bool bOk = false;
};


SMountRoots RootsOf (const test::rules::CRulesTree& Tree)
{
	SMountRoots roots;
	roots.EngineDir = Tree.Tree.EngineDir();
	roots.EngineContentDir = Tree.Tree.EngineContent();
	roots.EngineConfigDir = Tree.Tree.EngineConfig();
	roots.ProjectDir = Tree.Tree.ProjectDir();
	return roots;
}


// ---------------- V16's child ----------------

// "Core-Test --frt-test-child=streamable-cold-load <engine> <engine content> <engine config> <project> <ddc> <threads>
// <interactive|deterministic>": one LoadNow of the model over a cold DDC, then one Pump; prints the facts the parent checks.
int RunStreamableColdLoad (std::span<const FString> Arguments)
{
	if (Arguments.size() < 7u || !RegisterPipeline())
	{
		return 2;
	}
	SMountRoots roots;
	roots.EngineDir = Arguments[0].ToPath();
	roots.EngineContentDir = Arguments[1].ToPath();
	roots.EngineConfigDir = Arguments[2].ToPath();
	roots.ProjectDir = Arguments[3].ToPath();
	const uint32 threads = Arguments[5].View().TryParse<uint32>().value_or(1u);
	const bool bDeterministic = Arguments[6] == "deterministic";
	auto* world = new CBuildWorld(roots, Arguments[4].ToPath(), threads);   // never deleted: the process exits holding it
	if (!world->bOk)
	{
		return 3;
	}
	CStreamableManager& manager = world->MakeManager(bDeterministic);
	const SAssetId64 model = world->IdOf("/Project/Data/Model.stmodel");
	const SAssetId64 hard = world->IdOf("/Project/Data/H.stcount");
	if (!model.IsValid() || !hard.IsValid())
	{
		return 4;
	}
	const SBuildServiceCounters before = world->Service->GetCounters();
	const HAsset slot = manager.LoadNowSlot(model);
	const SBuildServiceCounters after = world->Service->GetCounters();
	world->Pump();
	uint32 failed = 0u;
	uint32 published = 0u;
	for (const SStreamableChange& change : manager.GetChanges())
	{
		failed += change.Change == EAssetChange::Failed ? 1u : 0u;
		published += change.Change == EAssetChange::Published ? 1u : 0u;
	}
	const auto* payload = static_cast<const test::STestModel*>(assets::detail::GetPayload(slot));
	const bool bDepSettled = payload != nullptr && payload->Deps.size() == 1u && payload->bDepsSettled
		&& payload->Deps[0] == world->Table.Find(hard);
	std::printf(
		"steps-before=%llu restarts=%llu steps=%llu upstream-builds=%u model-builds=%u state=%s deps-settled=%d failed=%u published=%u\n",
		static_cast<unsigned long long>(before.Steps),
		static_cast<unsigned long long>(after.Restarts - before.Restarts),
		static_cast<unsigned long long>(after.Steps - before.Steps), test::GCountingTestBuilder.GetBuildCount(),
		test::GUpstreamTestBuilder.GetBuildCount(), assets::detail::IsReady(slot) ? "Ready" : "other",
		bDepSettled ? 1 : 0, failed, published);
	std::fflush(stdout);
	std::_Exit(0);   // the world is not torn down: nothing here needs it
}

const bool bColdLoadRegistered = test::RegisterChildMode("streamable-cold-load", &RunStreamableColdLoad);

void RunColdLoadChild (uint32 Threads, bool bDeterministic)
{
	test::rules::CRulesTree tree(
		FString::Format("Потік збірки 流 {} {}", Threads, bDeterministic ? "det" : "int").View());
	WriteProject(tree);
	const std::filesystem::path ddc = tree.Tree.Root / FStringView("Кеш DDC").ToPath();
	const std::vector<FString> arguments = {
		FString(test::ChildModeSwitch) + "streamable-cold-load", FString::FromPath(tree.Tree.EngineDir()),
		FString::FromPath(tree.Tree.EngineContent()), FString::FromPath(tree.Tree.EngineConfig()),
		FString::FromPath(tree.Tree.ProjectDir()), FString::FromPath(ddc), FString::Format("{}", Threads),
		FString(bDeterministic ? "deterministic" : "interactive")
	};
	test::CTestProcess child;
	FString error;
	ASSERT_TRUE(child.Start(platform::GetExecutablePath(), arguments, false, {}, &error)) << error.CStr();
	child.CloseInput();
	const int32 code = child.Wait(std::chrono::seconds(10));
	if (code == -1)
	{
		child.Kill();
		FAIL() << "the cold load did not end within 10 s: a deadlock\n"
			<< child.ReadOutput().CStr() << child.ReadErrors().CStr();
	}
	const FString output = child.ReadOutput();
	ASSERT_EQ(code, 0) << output.CStr() << child.ReadErrors().CStr();
	EXPECT_TRUE(output.Contains("steps-before=0 ")) << output.CStr();
	EXPECT_TRUE(output.Contains(" restarts=1 ")) << "NotReady once, then built: " << output.CStr();
	EXPECT_TRUE(output.Contains(" steps=2 "))
		<< "the model and its hard dependency (the upstream builds inside the model's restart): " << output.CStr();
	EXPECT_TRUE(output.Contains(" upstream-builds=2 "))
		<< "U through the restart, H through its own ensure: " << output.CStr();
	EXPECT_TRUE(output.Contains(" model-builds=2 ")) << "NotReady, then Ok: " << output.CStr();
	EXPECT_TRUE(output.Contains(" state=Ready ")) << output.CStr();
	EXPECT_TRUE(output.Contains(" deps-settled=1 ")) << "the hard dependency finalized first: " << output.CStr();
	EXPECT_TRUE(output.Contains(" failed=0 ")) << output.CStr();
	EXPECT_TRUE(output.Contains(" published=2")) << "the model and its hard dependency: " << output.CStr();
}
}


TEST(StreamableColdLoad, AColdLoadNowWithARestartEndsInteractivelyWithOneWorker)
{
	RunColdLoadChild(1u, false);
}

TEST(StreamableColdLoad, AColdLoadNowWithARestartEndsInteractivelyWithFourWorkers)
{
	RunColdLoadChild(4u, false);
}

TEST(StreamableColdLoad, AColdLoadNowWithARestartEndsDeterministicallyWithOneWorker)
{
	RunColdLoadChild(1u, true);
}

TEST(StreamableColdLoad, AColdLoadNowWithARestartEndsDeterministicallyWithFourWorkers)
{
	RunColdLoadChild(4u, true);
}


// ---------------- Decision 36 and the empty-versus-warm proof ----------------


class StreamableBuildTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Tree = std::make_unique<test::rules::CRulesTree>(FString::Format("Потік 流 {}", test->name()).View());
		WriteProject(*Tree);
		ASSERT_TRUE(RegisterPipeline());
		World = std::make_unique<CBuildWorld>(RootsOf(*Tree), Tree->Tree.Root / FStringView("Кеш DDC").ToPath(), 4u);
		ASSERT_TRUE(World->bOk);
	}

	virtual void TearDown () override
	{
		World.reset();
		UnregisterPipeline();
		Tree.reset();
	}

	std::unique_ptr<test::rules::CRulesTree> Tree;
	std::unique_ptr<CBuildWorld> World;
};


namespace
{
enum class EDamage : uint8
{
	FlippedByte,
	Deleted,
};

void RunMissCase (CBuildWorld& World, EDamage Damage)
{
	const SAssetId64 a = World.IdOf("/Project/Data/A.stcount");
	ASSERT_TRUE(a.IsValid());
	// A warm BuildState: built once, then a new service over it publishes the recorded locations without I/O.
	ASSERT_EQ(World.Service->EnsureNow(a), EEnsureResult::Ready);
	const std::vector<SDdcValueLocation> locations =
		World.Service->GetLocations(a).value_or(std::vector<SDdcValueLocation>());
	ASSERT_EQ(locations.size(), 1u);
	World.Service.reset();
	World.MakeService();
	ASSERT_TRUE(World.bOk);
	test::GCountingTestBuilder.ResetBuildCount();
	const std::filesystem::path file = World.Ddc.GetRoot() / locations[0].File.ToPath();
	const std::vector<uint8> original = ReadBytes(file);
	ASSERT_GT(original.size(), locations[0].Offset);
	if (Damage == EDamage::FlippedByte)
	{
		std::vector<uint8> bytes = original;
		bytes[static_cast<size_t>(locations[0].Offset)] ^= 0xFFu;
		ASSERT_TRUE(platform::WriteFileBytes(file, bytes));
	}
	else
	{
		std::error_code ec;
		ASSERT_TRUE(std::filesystem::remove(file, ec)) << ec.message();
	}

	CStreamableManager& manager = World.MakeManager(false);
	test::CLogCapture capture;
	const HAsset slot = test::LoadNowWithin(manager, a, 10.0);
	World.Pump();
	EXPECT_TRUE(assets::detail::IsReady(slot)) << "Ready (Cached after the Pump: the load's request is gone)";
	const auto* payload = static_cast<const test::STestBlob*>(assets::detail::GetPayload(slot));
	ASSERT_NE(payload, nullptr);
	EXPECT_EQ(payload->Text, "counting:alpha");
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 1u) << "rebuilt once";
	EXPECT_EQ(World.Service->GetCounters().Misses, 1u);
	EXPECT_EQ(manager.GetStats().ReadFailuresTotal, 1u);
	EXPECT_EQ(manager.GetStats().FailedTotal, 0u);
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		EXPECT_FALSE(entry.Line.Contains("LOAD001")) << entry.Line.CStr();
	}
	const std::vector<uint8> rewritten = ReadBytes(file);
	ASSERT_GE(rewritten.size(), locations[0].Offset + locations[0].StoredSize) << "the record is written again";
	EXPECT_EQ(
		FStringView(reinterpret_cast<const char*>(rewritten.data()) + locations[0].Offset, locations[0].StoredSize),
		"counting:alpha");

	// A second load (a new manager over the same service) reads the new record and builds nothing.
	World.DropManager();
	CStreamableManager& second = World.MakeManager(false);
	const HAsset again = test::LoadNowWithin(second, a, 10.0);
	EXPECT_TRUE(assets::detail::IsReady(again));
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 1u) << "no rebuild";
	EXPECT_EQ(World.Service->GetCounters().Misses, 1u);
}
}


#if !FRT_BUILD_RELEASE
TEST_F(StreamableBuildTest, AValueWithAFlippedByteIsAMissRebuiltOnceAndTheNextLoadReadsTheNewRecord)
{
	RunMissCase(*World, EDamage::FlippedByte);
}
#endif

TEST_F(StreamableBuildTest, AValueFileDeletedAfterEnsureIsAMissRebuiltOnceAndTheNextLoadReadsTheNewRecord)
{
	RunMissCase(*World, EDamage::Deleted);
}

// §8.10's proof at the manager: the same requests over frames publish the same sequence from an empty DDC (every asset
// built, the model through a restart) and from the warm one (every location published from BuildState at Ensure).
TEST_F(StreamableBuildTest, AnEmptyAndAWarmDdcPublishTheSameSequenceInDeterministicMode)
{
	const SAssetId64 ids[] = {
		World->IdOf("/Project/Data/A.stcount"), World->IdOf("/Project/Data/Model.stmodel"),
		World->IdOf("/Project/Data/B.stcount")
	};
	const auto run = [&] ()
	{
		CStreamableManager& manager = World->MakeManager(true);
		std::vector<FString> sequence;
		for (uint32 frame = 0u; frame < 6u; ++frame)
		{
			if (frame < 3u)
			{
				World->Handles.push_back(manager.Request(std::span<const SAssetId64>(&ids[frame], 1u)));
			}
			World->Pump();
			for (const SStreamableChange& change : manager.GetChanges())
			{
				sequence.push_back(FString::Format(
					"{}:{:016x}:{}:{}", World->Frame, change.Id.Value, static_cast<int>(change.Change),
					change.ContentVersion));
			}
		}
		World->DropManager();
		return sequence;
	};
	const std::vector<FString> empty = run();
	const uint32 counted = test::GCountingTestBuilder.GetBuildCount();
	const uint32 upstream = test::GUpstreamTestBuilder.GetBuildCount();
	EXPECT_EQ(counted, 4u) << "the empty DDC built A, H, B and the model's upstream";
	EXPECT_EQ(upstream, 2u) << "the model: NotReady, then built";
	World->Service.reset();
	World->MakeService();
	World->Frame = 0u;
	const std::vector<FString> warm = run();
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), counted) << "the warm run built nothing";
	// The model's step records an Upstream input, which only a restart can check (C6: upstream steps are built but not
	// committed), so a warm ensure runs its builder once more up to NeedInputs and then hits the DDC.
	EXPECT_LE(test::GUpstreamTestBuilder.GetBuildCount(), upstream + 1u);
	EXPECT_EQ(warm, empty);
	EXPECT_EQ(empty.size(), 4u) << "A, H, the model and B published";
}


namespace
{
// Bytes standing in for a game module's image in the reload test: no type, builder or callback lies in them.
constexpr uint8 GReloadedImageBytes[16] = {};


struct SReloadOutcome
{
	uint32 Reloaded = 0u;   // Reloaded changes of the held asset
	uint32 Failed = 0u;     // Failed changes of either asset
	bool bIdle = false;     // the manager and the build service went idle (not the 10 s timeout)
};


/**
 * A hot reload of the module that registered Test.Counting, as CGameModule::Load runs it: the barrier over the module's
 * image (the builder released with it), the "new" module's builder registered under CodeStamp bytes Stamp, the load
 * notified to every listener and the asset stage's resume (CEngineAccess::OnModuleLoaded). Then frames until the held
 * asset reloaded (or, with bExpectReload false, at least 10 frames) and both the manager and the build service are idle.
 */
SReloadOutcome ReloadCountingModule (
	CBuildWorld& World,
	uint8 Stamp,
	SAssetId64 Held,
	SAssetId64 Released,
	bool bExpectReload)
{
	const platform::SModuleImage image { GReloadedImageBytes, GReloadedImageBytes + sizeof(GReloadedImageBytes) };
	platform::SModuleReleaseSteps steps;
	steps.DrainPool = [&] { World.Pool.CancelAllAndDrain(); };
	steps.Unload = [] { (void)CBuilderRegistry::Get().Unregister(test::GCountingTestBuilder); };
	platform::RunModuleRelease(image, steps);
	World.Pool.BumpEpoch();
	reflect::SRegisterContext context = MakeRegisterContext();
	for (uint8& byte : context.CodeStamp.Bytes)
	{
		byte = Stamp;
	}
	SReloadOutcome outcome;
	if (!CBuilderRegistry::Get().RegisterModule(test::GCountingTestBuilder, context))
	{
		ADD_FAILURE() << "Test.Counting did not register again";
		return outcome;
	}
	platform::NotifyModuleLoaded(platform::SModuleLoadInfo { image, {} });
	World.Engine().OnModuleLoaded();
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	for (uint32 frame = 1u; std::chrono::steady_clock::now() < deadline; ++frame)
	{
		World.Pump();
		for (const SStreamableChange& change : World.Manager->GetChanges())
		{
			outcome.Reloaded += change.Id == Held && change.Change == EAssetChange::Reloaded ? 1u : 0u;
			outcome.Failed +=
				(change.Id == Held || change.Id == Released) && change.Change == EAssetChange::Failed ? 1u : 0u;
		}
		if ((bExpectReload ? outcome.Reloaded != 0u : frame >= 10u) && World.Manager->IsIdle()
			&& World.Service->IsIdle())
		{
			outcome.bIdle = true;
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	return outcome;
}
}


// Decision 55 at the manager: a game builder's outputs never go stale across a hot reload of its module. Test.Counting's
// outputs are frt.Raw, a Core type, so no barrier unbinds their slots and nothing else ensures them again: the build
// service's DrainChanged names them once the builder is registered again under another CodeStamp. Reloaded with the same
// CodeStamp (the same image), nothing is listed, built or reloaded; reloaded with another (a rebuilt DLL), the held Ready
// payload reloads through a shadow - one rebuild, one Reloaded change, ContentVersion + 1, no Failed change - and the
// unheld Cached one is freed, built again only when it is requested again.
TEST_F(StreamableBuildTest, AModuleReloadUnderAnotherCodeStampRebuildsItsBuildersResidentOutputsAndTheSameStampNone)
{
	const SAssetId64 a = World->IdOf("/Project/Data/A.stcount");
	const SAssetId64 b = World->IdOf("/Project/Data/B.stcount");
	ASSERT_TRUE(a.IsValid() && b.IsValid());
	CStreamableManager& manager = World->MakeManager(false);
	CStreamableHandle held = manager.Request(std::span<const SAssetId64>(&a, 1u));
	ASSERT_TRUE(held.WaitUntilComplete(10.0));
	{
		CStreamableHandle once = manager.Request(std::span<const SAssetId64>(&b, 1u));
		ASSERT_TRUE(once.WaitUntilComplete(10.0));
	}
	World->Pump();
	const HAsset slotA = held.GetSlot();
	const HAsset slotB = World->Table.Find(b);
	ASSERT_EQ(assets::detail::GetState(slotA), EAssetState::Ready);
	ASSERT_EQ(assets::detail::GetState(slotB), EAssetState::Cached);
	ASSERT_EQ(test::GCountingTestBuilder.GetBuildCount(), 2u) << "A and B, built once each";
	const uint32 version = assets::detail::GetContentVersion(slotA);
	test::CLogCapture capture;

	const SReloadOutcome same = ReloadCountingModule(*World, 0x6Bu, a, b, false);
	EXPECT_TRUE(same.bIdle);
	EXPECT_EQ(same.Reloaded, 0u) << "the same CodeStamp: the same keys, nothing stale";
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 2u);
	EXPECT_EQ(assets::detail::GetState(slotB), EAssetState::Cached) << "the soft cache keeps what is still current";
	EXPECT_EQ(assets::detail::GetContentVersion(slotA), version);

	const SReloadOutcome rebuilt = ReloadCountingModule(*World, 0x6Cu, a, b, true);
	EXPECT_TRUE(rebuilt.bIdle) << "the held asset reloaded within 10 s";
	EXPECT_EQ(rebuilt.Reloaded, 1u) << "the held payload swapped for the new builder's output";
	EXPECT_EQ(rebuilt.Failed, 0u);
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 3u) << "A rebuilt once; B not until it is requested";
	EXPECT_EQ(assets::detail::GetState(slotA), EAssetState::Ready);
	EXPECT_EQ(assets::detail::GetContentVersion(slotA), version + 1u);
	const auto* payload = static_cast<const test::STestBlob*>(assets::detail::GetPayload(slotA));
	ASSERT_NE(payload, nullptr);
	EXPECT_EQ(payload->Text, "counting:alpha");
	EXPECT_FALSE(assets::detail::FindResident(b).IsValid()) << "the stale Cached payload was freed";

	CStreamableHandle again = manager.Request(std::span<const SAssetId64>(&b, 1u));
	ASSERT_TRUE(again.WaitUntilComplete(10.0));
	EXPECT_FALSE(again.HasFailures());
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 4u) << "B built by the new builder at its next request";
	const auto* payloadB = static_cast<const test::STestBlob*>(assets::detail::GetPayload(again.GetSlot()));
	ASSERT_NE(payloadB, nullptr);
	EXPECT_EQ(payloadB->Text, "counting:beta");
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		EXPECT_FALSE(entry.Line.Contains("LOAD001") || entry.Line.Contains("LOAD003")) << entry.Line.CStr();
	}
}
#endif
