// Documents of a real game module's types across its reloads (design §6.7, §5.3; M5 piece H5, verification items):
// - changing a C++ default changes the tag query result after a module reload (Core-TestGame base -> default:
//   `Damage>=11` flips);
// - the test DLL unloaded with Document Analyze jobs in flight: a job blocked inside the module while base -> default
//   reloads never commits its old-epoch result, its file is analyzed again exactly once and ends with the new default;
//   a non-worker-constructible type's main-thread step in progress at the barrier is dropped at Discard and runs once
//   under the new epoch;
// - the snapshot type remap end to end with real .frt documents (child processes): a process whose TypeIds moved
//   (insert) loads the snapshot by name, 0 Analyze, the same tags and edges; renamed keeps the records through
//   FormerTypeNames; field re-gathers only the type that gained a column, which is then queryable.
// The renamed variant is loaded in a child process only: once TestGame.Blaster has been registered, registering
// TestGame.Weapon again in the same process gives it a new TypeId (a known gap, M5-Stage2-Handoff), which would move the
// TypeIds later tests of this process expect. Routing through a FormerTypeName in process: DocumentRegistryTest.
// Core-TestGame exists in Debug and Development only: in Release (monolithic) these skip, saying why.
#include <gtest/gtest.h>

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <thread>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Documents/DocumentTestTypes.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Vcs/GitTestUtils.h"
#include "Reflect/ScopedTestTypes.h"
#include "TestGame/TestGame.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Registry/RegistryView.h"
#include "Engine/Engine.h"
#include "Engine/GameModule.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/ModuleRelease.h"
#include "Platform/Platform.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::registry_test;


#if !FRT_MONOLITHIC
namespace
{
using namespace frt::test_game;

::testing::AssertionResult IsTestGameBuilt ()
{
	std::error_code ec;
	const std::filesystem::path file = GetModuleFile(GetTestBinariesDir(), ModuleName);
	return std::filesystem::is_regular_file(file, ec)
		? ::testing::AssertionSuccess()
		: (::testing::AssertionFailure() << FString::FromPath(file).CStr()
			<< " is not built: build Core-TestGame (it builds with Core-Test)");
}


// Core-TestGame loaded through CGameModule as the engine loads a game, with its own pool.
struct SGame
{
	explicit SGame (uint32 Threads = 2u)
		: Environment("FRT_TEST_GAME_VARIANT", "base")
		, Pool(jobs::SWorkerPoolDesc { .ThreadCount = Threads })
		, Module(&Pool)
	{
		Module.SetQuiet(true);
	}

	::testing::AssertionResult Load (FStringView Variant)
	{
		platform::SetEnvironmentValue("FRT_TEST_GAME_VARIANT", Variant);
		if (!Module.Load(ModuleName, GetTestBinariesDir()))
		{
			return ::testing::AssertionFailure() << Module.GetLoadError().CStr();
		}
		if (Module.GetRefusedTypeCount() != 0u)
		{
			return ::testing::AssertionFailure() << FString(reflect::CTypeRegistry::Get().GetLastErrorText()).CStr();
		}
		return ::testing::AssertionSuccess();
	}

	test::CScopedEnvironment Environment;
	jobs::CWorkerPool Pool;
	const CCoreModuleReleaseListener Core;
	CGameModule Module;
};


constexpr FStringLiteral RiflePath = "/Project/Weapons/Rifle.frt";
constexpr FStringLiteral IconGuid = "0a1b2c3d4e5f40718293a4b5c6d7e8f9";

void WriteFixture (const test::rules::CRulesTree& Tree, bool bWithDamage)
{
	Tree.WriteEngineRules("FormatVersion: 1\n");
	Tree.WriteProjectRules("FormatVersion: 1\n");
	const FString ammo = MakeProvisionalGuid("/Project/Data/Ammo.frt").ToString();
	Tree.WriteProjectContent(
		"Weapons/Rifle.frt",
		FString::Format(
			"$type: TestGame.Weapon\n$version: 2\n{}DamageType: Fire\nIcon: {{ $asset: {}, path: /Project/Textures/Icon.png }}\n"
			"SpareAmmo: {{ $asset: {}, row: Rifle556 }}\n",
			bWithDamage ? "Damage: 12\n" : "", IconGuid, ammo).View());
	Tree.WriteProjectContent(
		"Data/Ammo.frt",
		"$type: frt.DataTable\n$rowType: TestGame.AmmoRow\nRows:\n  Rifle556: { Damage: 9, Caliber: \"5.56\" }\n  Pistol9: { Speed: 250 }\n");
	Tree.WriteProjectContent("Gadgets/Grapple.frt", "$type: TestGame.Gadget\nCharges: 5\n");
}

std::optional<int64> GetIntTag (const CRegistryView& View, FStringView Path, FStringView Key)
{
	const SRecordId record = FindRecord(View, Path);
	STagValue value;
	return record.IsValid() && View.GetTag(record, Key, value) ? std::optional<int64>(value.AsInt64()) : std::nullopt;
}

uint32 Count (const CRegistryView& View, FStringView Query)
{
	std::vector<SRecordId> records;
	SDiagnostic error;
	const std::optional<uint32> count = View.RunText(Query, records, &error);
	EXPECT_TRUE(count.has_value()) << Query.ToStdString() << ": " << error.Message.CStr();
	return count.value_or(0u);
}

// ---- The unload with Analyze jobs in flight ----

std::atomic<SModuleGate*> GGate = nullptr;
std::atomic<BlockInModuleFunction> GBlock = nullptr;
std::atomic<uint32> GRifleAnalyses = 0u;

// Every Analyze of the rifle is counted; the first blocks inside the module's code until the barrier releases it.
void BlockRifleInModule (FStringView MountPath)
{
	if (MountPath != RiflePath)
	{
		return;
	}
	const BlockInModuleFunction block = GBlock.load();
	SModuleGate* gate = GGate.load();
	if (GRifleAnalyses.fetch_add(1u) == 0u && block != nullptr && gate != nullptr)
	{
		block(gate);
	}
}


// Releases the gate from another thread once the barrier's Gate phase ran (after 10 s: the test fails, it does not hang).
class CGateReleaser final : public platform::IModuleReleaseListener
{
public:
	explicit CGateReleaser (SModuleGate& InGate)
		: Gate(InGate)
	{
		bAdded = platform::AddModuleReleaseListener(*this);
		Thread = std::thread([this]
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			while (!bGateSeen.load() && std::chrono::steady_clock::now() < deadline)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			bTimedOut = !bGateSeen.load();
			Gate.Release.store(true);
		});
	}

	virtual ~CGateReleaser () override
	{
		Gate.Release.store(true);
		Thread.join();
		if (bAdded)
		{
			platform::RemoveModuleReleaseListener(*this);
		}
	}

	virtual void OnModuleRelease (platform::EModuleReleasePhase Phase, const platform::SModuleImage& /*Image*/) override
	{
		if (Phase == platform::EModuleReleasePhase::Gate)
		{
			bGateSeen.store(true);
		}
	}

	SModuleGate& Gate;
	std::thread Thread;
	std::atomic<bool> bGateSeen = false;
	std::atomic<bool> bTimedOut = false;
	bool bAdded = false;
};


// ---- The snapshot remap's child process ----

FString ReadText (const std::filesystem::path& Path)
{
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytesUncached(Path);
	return bytes
		? FString(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())))
		: FString();
}

// The flags of the record line under the dump's "file <Path> " line ("Primary|LoadedThroughRedirect", "-"); empty when
// the dump has no such record.
FString RecordFlagsOf (FStringView Dump, FStringView Path)
{
	const FString fileLine = FString::Format("file {} ", Path);
	const uint32 file = Dump.Find(fileLine.View());
	if (file == FStringView::NotFound)
	{
		return {};
	}
	const FStringView rest = Dump.RightChop(file);
	const uint32 record = rest.Find("\n    record ");
	if (record == FStringView::NotFound)
	{
		return {};
	}
	const FStringView line = rest.RightChop(record + 1u).SplitFirst('\n').Left;
	const uint32 flags = line.Find(" flags=");
	return flags == FStringView::NotFound ? FString() : FString(line.RightChop(flags + 7u).SplitFirst(' ').Left);
}

FString ReplaceAll (FString Text, FStringView From, FStringView To)
{
	FString out;
	FStringView rest = Text.View();
	for (uint32 at = rest.Find(From); at != FStringView::NotFound; at = rest.Find(From))
	{
		out += rest.Left(at);
		out += To;
		rest = rest.RightChop(at + From.Len());
	}
	out += rest;
	return out;
}

/**
 * Arguments: the variant ("none": no module), the project directory (the rules tree's root), the dump file. Loads the
 * variant, runs a writer registry over the project (its snapshot loaded when there is one, written at shut-down), prints
 * the game TypeIds, the Analyze count and what the query `Weight=5` matches, and writes the registry's dump.
 */
int RunDocumentRemapChild (std::span<const FString> Arguments)
{
	if (Arguments.size() != 3u)
	{
		return 2;
	}
	const FString variant = Arguments[0];
	SGame game(1u);
	if (variant != "none" && !game.Load(variant.View()))
	{
		std::fprintf(stderr, "load failed\n");
		return 3;
	}
	const std::filesystem::path root = Arguments[1].ToPath();
	SAssetRegistryDesc desc;
	SMountRoots roots;   // the layout of test::rules::CRulesTree
	roots.EngineDir = root / "Engine";
	roots.EngineContentDir = roots.EngineDir / "Content";
	roots.EngineConfigDir = roots.EngineDir / "Config";
	roots.ProjectDir = root / FStringView("Проєкт 项目").ToPath();
	desc.Mounts = std::make_shared<const CMountTable>(CMountTable::Resolve(roots, nullptr));
	desc.Pool = &game.Pool;
	desc.bWriter = true;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	if (!registry.WaitForInitialScan(60.0) || !test::WaitUntil([&]
		{
			game.Pool.PumpCompletions();
			registry.Pump();
			return registry.IsIdle();
		}, std::chrono::seconds(60)))
	{
		return 4;
	}
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	std::vector<SRecordId> found;
	const std::optional<uint32> weight = registry.Live().RunText("Weight=5", found);
	std::printf(
		"weapon=%u row=%u gadget=%u\nanalyzed=%u weight=%d\n", static_cast<unsigned>(types.Find(WeaponTypeName).Type),
		static_cast<unsigned>(types.Find(AmmoRowTypeName).Type), static_cast<unsigned>(types.Find(GadgetTypeName).Type),
		static_cast<unsigned>(registry.GetCounters().Analyzed), weight.has_value() ? static_cast<int>(*weight) : -1);
	const FString dump = Dump(registry.Live(), EDumpFlags::NoFolders);
	registry.ShutDown();
	return platform::WriteFileBytes(
		Arguments[2].ToPath(),
		std::span<const uint8>(reinterpret_cast<const uint8*>(dump.GetData()), dump.Len()))
		? 0
		: 5;
}

const bool bDocumentRemapChildRegistered = test::RegisterChildMode("document-type-remap", &RunDocumentRemapChild);
}


TEST(DocumentModuleTest, ChangingACppDefaultChangesTheTagQueryResultAfterAModuleReload)
{
	ASSERT_TRUE(IsTestGameBuilt());
	const test::rules::CRulesTree tree("Типове значення");
	WriteFixture(tree, false);
	SGame game;
	ASSERT_TRUE(game.Load("base"));
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &game.Pool;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(test::WaitUntil([&]
	{
		game.Pool.PumpCompletions();
		registry.Pump();
		return registry.IsIdle();
	}, std::chrono::seconds(60)));
	EXPECT_EQ(GetIntTag(registry.Live(), RiflePath, "Damage"), 10);
	EXPECT_EQ(Count(registry.Live(), "Damage>=11"), 0u);
	EXPECT_EQ(Count(registry.Live(), "DamageType=2"), 0u) << "Fire is 1";
	EXPECT_EQ(Count(registry.Live(), "DamageType=1"), 1u);
	const uint64 analyzed = registry.GetCounters().Analyzed;

	// The default variant changes TestGame.Weapon's Damage default to 11: only that type is gathered again.
	ASSERT_TRUE(game.Load("default"));
	ASSERT_TRUE(test::WaitUntil([&]
	{
		game.Pool.PumpCompletions();
		registry.Pump();
		return registry.IsIdle();
	}, std::chrono::seconds(60)));
	EXPECT_EQ(GetIntTag(registry.Live(), RiflePath, "Damage"), 11);
	EXPECT_EQ(Count(registry.Live(), "Damage>=11"), 1u);
	EXPECT_EQ(registry.GetCounters().Analyzed - analyzed, 1u)
		<< "the rifle alone: the gadget's and the rows' types did not change";

	registry.ShutDown();
}

TEST(DocumentModuleTest, UnloadingTheTestGameWithDocumentAnalyzeJobsInFlightCommitsOnlyTheNewEpochsResults)
{
	ASSERT_TRUE(IsTestGameBuilt());
	FRT_TEST_MEMORY_POOL();
	using namespace frt::test::documents;
	const test::CScopedTestTypes gearTypes { test::TypeDescOf<SGearRow>() };
	constexpr uint32 GearRows = 30u;
	const test::rules::CRulesTree tree("Вивантаження з роботою");
	WriteFixture(tree, false);
	FString gear("$type: frt.DataTable\n$rowType: DocTest.GearRow\nRows:\n");
	for (uint32 i = 0u; i < GearRows; ++i)
	{
		gear.AppendFormat("  G{:02}: {{ Parts: [ {} ] }}\n", i, i);
	}
	tree.WriteProjectContent("Data/Gear.frt", gear.View());

	SGame game;
	ASSERT_TRUE(game.Load("base"));
	SModuleGate gate;
	GGate = &gate;
	GBlock = reinterpret_cast<BlockInModuleFunction>(game.Module.FindSymbol(BlockInModuleName));
	ASSERT_NE(GBlock.load(), nullptr);
	GRifleAnalyses = 0u;
	SProbe& probe = GetProbe();
	probe.SpinMicroseconds.store(300u);
	const uint32 gearBefore = probe.GearComputes.load();

	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &game.Pool;
	desc.bLoadSnapshots = false;
	desc.AnalyzeBatchFiles = 1u;   // the rifle's job alone blocks
	desc.FrameBudgetMs = 0.0;      // one delta a Pump: every committed state of the rifle is seen
	CAssetRegistry registry(std::move(desc));
	// Destroyed before the registry on every exit, a failed ASSERT's included: a job still blocked in the module is let
	// go, so the registry's shut-down never waits for it (the run fails instead of hanging).
	struct SGateGuard
	{
		SModuleGate& Gate;
		~SGateGuard ()
		{
			GBlock = nullptr;
			GGate = nullptr;
			Gate.Release.store(true);
		}
	} gateGuard { gate };
	registry.SetAnalyzeHookForTest(&BlockRifleInModule);
	registry.Start();

	// Every commit of the rifle's record, with its Damage (the per-epoch commit record: an old-epoch commit would show 10).
	// The commit that ends the initial scan is one more: it says that the rifle's icon is not there (REF001).
	std::vector<int64> rifleCommits;
	std::vector<int64> commitsThatMissTheIcon;
	uint64 rifleRevision = 0u;
	const auto pump = [&]
	{
		game.Pool.PumpCompletions();
		registry.Pump();
		const SRecordId record = FindRecord(registry.Live(), RiflePath);
		SAssetData data;
		if (record.IsValid() && registry.Live().GetRecord(record, data) && data.Revision != rifleRevision)
		{
			rifleRevision = data.Revision;
			bool bMissesTheIcon = false;
			registry.Live().ForEachDiagnosticAt(RiflePath, [&] (EProblemSource, const SDiagnostic& Problem)
			{
				bMissesTheIcon = bMissesTheIcon || Problem.Code == kRef001;
			});
			(bMissesTheIcon ? commitsThatMissTheIcon : rifleCommits)
				.push_back(GetIntTag(registry.Live(), RiflePath, "Damage").value_or(-1));
		}
	};
	// The rifle's Analyze is blocked in the module, and the gear table's main-thread step has begun, not finished.
	ASSERT_TRUE(test::WaitUntil([&]
	{
		pump();
		return gate.Entered.load() && probe.GearComputes.load() != gearBefore;
	}, std::chrono::seconds(30)));
	ASSERT_LT(probe.GearComputes.load() - gearBefore, GearRows);
	const uint64 droppedBefore = registry.GetCounters().DeferredDropped;
	{
		CGateReleaser releaser(gate);
		GBlock = nullptr;   // the module goes: the hook must not call into it again
		ASSERT_TRUE(game.Load("default"));
		EXPECT_FALSE(releaser.bTimedOut.load()) << "the barrier's drain waited for the blocked job";
	}
	EXPECT_EQ(gate.Returned.load(), 1);
	EXPECT_EQ(registry.GetCounters().DeferredDropped - droppedBefore, 1u) << "Discard dropped the step in progress";
	const uint32 gearAtBarrier = probe.GearComputes.load();
	ASSERT_TRUE(test::WaitUntil([&]
	{
		pump();
		return registry.IsInitialScanComplete() && registry.IsIdle();
	}, std::chrono::seconds(60)));
	probe.SpinMicroseconds.store(0u);
	registry.SetAnalyzeHookForTest(nullptr);
	GGate = nullptr;

	EXPECT_EQ(GetIntTag(registry.Live(), RiflePath, "Damage"), 11) << "the new default";
	EXPECT_EQ(commitsThatMissTheIcon, std::vector<int64> { 11 }) << "said once, when the scan is over";
	// Its analysis is a commit of its own unless it was the last of the scan: then the same Pump ended the scan.
	EXPECT_LE(rifleCommits.size(), 1u) << "the blocked job's old-epoch result was never committed";
	for (const int64 damage : rifleCommits)
	{
		EXPECT_EQ(damage, 11);
	}
	EXPECT_EQ(GRifleAnalyses.load(), 2u) << "the blocked job's file analyzed again, exactly once";
	EXPECT_EQ(probe.GearComputes.load() - gearAtBarrier, GearRows) << "the dropped step ran once under the new epoch";
	EXPECT_GE(registry.GetCounters().DeferredGathers, 1u);
	STagValue parts;
	const SRecordId row = FindRecord(registry.Live(), "/Project/Data/Gear.frt#G07");
	ASSERT_TRUE(registry.Live().GetTag(row, "PartCount", parts));
	EXPECT_EQ(parts.AsInt64(), 1);
	registry.ShutDown();
}

TEST(DocumentModuleTest, ASnapshotOfDocumentsLoadsByNameInAProcessWhoseTypeIdsMoved)
{
	ASSERT_TRUE(IsTestGameBuilt());
	const test::rules::CRulesTree tree("Документи і нумерація");
	WriteFixture(tree, true);
	const std::filesystem::path root = tree.Tree.Root;
	const std::filesystem::path local = root / FStringView("Проєкт 项目").ToPath() / "Local";
	const std::filesystem::path saved = root / "SavedLocal";
	std::error_code ec;
	const auto run = [&] (FStringView Variant)
	{
		const std::vector<FString> arguments = {
			FString(test::ChildModeSwitch) + "document-type-remap", FString(Variant), FString::FromPath(root),
			FString::FromPath(root / FString::Format("{}.txt", Variant).ToPath())
		};
		return test::RunProcess(platform::GetExecutablePath(), arguments, {}, std::chrono::seconds(120));
	};
	// Each later run starts from the snapshot base wrote.
	const auto restore = [&]
	{
		std::filesystem::remove_all(local, ec);
		std::filesystem::copy(saved, local, std::filesystem::copy_options::recursive, ec);
	};

	const test::SProcessResult base = run("base");
	ASSERT_EQ(base.ExitCode, 0) << base.Output.CStr() << base.Errors.CStr();
	EXPECT_TRUE(base.Output.View().Contains("analyzed=3 ")) << base.Output.CStr();
	const FString baseDump = ReadText(root / "base.txt");
	ASSERT_TRUE(baseDump.View().Contains("type=TestGame.Weapon assetType=frt.DataAsset")) << baseDump.CStr();
	ASSERT_TRUE(baseDump.View().Contains("tag Damage = 12")) << baseDump.CStr();
	std::filesystem::copy(local, saved, std::filesystem::copy_options::recursive, ec);
	ASSERT_FALSE(ec) << ec.message();

	// insert: every game TypeId moved by one (else the test proves nothing); nothing is analyzed, the dump is the same.
	const test::SProcessResult insert = run("insert");
	ASSERT_EQ(insert.ExitCode, 0) << insert.Output.CStr() << insert.Errors.CStr();
	ASSERT_NE(FString(insert.Output.View().SplitFirst('\n').Left), FString(base.Output.View().SplitFirst('\n').Left))
		<< "the insert variant did not move the TypeIds: vacuous";
	EXPECT_TRUE(insert.Output.View().Contains("analyzed=0")) << insert.Output.CStr();
	EXPECT_EQ(ReadText(root / "insert.txt"), baseDump) << "tags, edges and type names equal";

	// renamed: the records survive through FormerTypeNames (the tag schema hash holds no type names: no re-gather). The
	// rifle, whose stored type name is now a FormerTypeName of TestGame.Blaster, decodes LoadedThroughRedirect (as an
	// Analyze through the old name flags it; is:redirected and resave --redirected find it); nothing else changes.
	restore();
	const test::SProcessResult renamed = run("renamed");
	ASSERT_EQ(renamed.ExitCode, 0) << renamed.Output.CStr() << renamed.Errors.CStr();
	EXPECT_TRUE(renamed.Output.View().Contains("analyzed=0")) << renamed.Output.CStr();
	const FString renamedDump = ReadText(root / "renamed.txt");
	const FString rifleFlags = RecordFlagsOf(renamedDump.View(), RiflePath);
	EXPECT_TRUE(rifleFlags.View().Contains("LoadedThroughRedirect")) << renamedDump.CStr();
	EXPECT_FALSE(RecordFlagsOf(baseDump.View(), RiflePath).View().Contains("LoadedThroughRedirect")) << baseDump.CStr();
	EXPECT_FALSE(RecordFlagsOf(renamedDump.View(), "/Project/Data/Ammo.frt").View().Contains("LoadedThroughRedirect"));
	EXPECT_FALSE(
		RecordFlagsOf(renamedDump.View(), "/Project/Gadgets/Grapple.frt").View().Contains("LoadedThroughRedirect"));
	FString withoutFlag =
		ReplaceAll(ReplaceAll(renamedDump, "|LoadedThroughRedirect", ""), "flags=LoadedThroughRedirect ", "flags=- ");
	EXPECT_EQ(ReplaceAll(std::move(withoutFlag), "TestGame.Blaster", "TestGame.Weapon"), baseDump);

	// field: TestGame.Weapon gained a searchable field, so the rifle alone is gathered again, and the column answers.
	restore();
	const test::SProcessResult field = run("field");
	ASSERT_EQ(field.ExitCode, 0) << field.Output.CStr() << field.Errors.CStr();
	EXPECT_TRUE(field.Output.View().Contains("analyzed=1 weight=1")) << field.Output.CStr();
	std::filesystem::remove_all(saved, ec);
}
#else
TEST(DocumentModuleTest, ChangingACppDefaultChangesTheTagQueryResultAfterAModuleReload)
{
	GTEST_SKIP() << "Release is monolithic: Core-TestGame exists in Debug and Development only";
}

TEST(DocumentModuleTest, UnloadingTheTestGameWithDocumentAnalyzeJobsInFlightCommitsOnlyTheNewEpochsResults)
{
	GTEST_SKIP() << "Release is monolithic: Core-TestGame exists in Debug and Development only";
}

TEST(DocumentModuleTest, ASnapshotOfDocumentsLoadsByNameInAProcessWhoseTypeIdsMoved)
{
	GTEST_SKIP() << "Release is monolithic: Core-TestGame exists in Debug and Development only";
}
#endif
