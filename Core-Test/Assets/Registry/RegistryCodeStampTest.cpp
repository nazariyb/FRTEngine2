// Per-configuration CodeStamps end to end (M6 decision 9, user decision (b); design §5.2, §5.3, §6.3.1; M5 note 21): the
// configurations of one checkout share a project's snapshot, so a type table keeps one (configuration id, CodeStamp) pair
// per configuration beside a TagSchemaHash that mixes no stamp. Invariants, start by start of a writer registry over a
// project of Core-TestGame's types (a real game DLL: TestGame.Weapon has an upgrader and a computed tag, TestGame.Gadget,
// TestGame.AmmoRow and Test.Named have no function) and two Core types' files:
//	- configuration A writes the snapshot; B (another configuration id and another build of the module) re-gathers
//	  exactly the types with functions, once; A again re-gathers nothing; A with a new build re-gathers those types once;
//	  B again, still at its own build, re-gathers nothing (its pair was kept);
//	- a type without functions never re-gathers on any stamp change, and neither does a Core type - except one given a
//	  stamp by the test (M5 note 21: a Core type with functions), which re-gathers like a game type, once, while every
//	  other Core type stays untouched;
//	- TYPETABLES of an older layout are refused whole and counted, and the start after that re-gathers nothing.
// Each start is a new CAssetRegistry over the snapshot the last one wrote at its Quiesce; the starts run in one child
// process (RegisterChildMode), because the configuration and the stamps are process-wide test overrides
// (CodeStampTestUtils.h). Core-TestGame exists in Debug and Development only: in Release the test skips. The ten
// starts take under a second in Debug and Development, the child process included.
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "TestProcess.h"

#if !FRT_MONOLITHIC
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <vector>

#include "Assets/Registry/CodeStampTestUtils.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Snapshot/SnapshotTestUtils.h"
#include "Assets/Vcs/GitTestUtils.h"
#include "TestGame/TestGame.h"

#include "Assets/AssetRegistry.h"
#include "Assets/MountPaths.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/Snapshot.h"
#include "Engine/Engine.h"
#include "Engine/GameModule.h"
#include "Jobs/WorkerPool.h"
#include "Platform/Platform.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;


namespace
{
using code_stamp_test::CScopedCodeStamps;
using code_stamp_test::MakeTestStamp;


// One start of the matrix: the configuration, the module build it runs (none: the DLL's own) and the stamps the test
// gives Core types; bOlderTypeTables patches the snapshot's TYPETABLES to M5's layout first.
struct SStart
{
	const char* Name;
	EStampConfiguration Configuration;
	uint8 ModuleBuild;
	bool bCoreTypeStamped;
	bool bOlderTypeTables;
};


// The snapshot file's TYPETABLES entry set to layout 4 (what an M5 build wrote). False when there is none.
bool PatchTypeTablesToM5Layout (const std::filesystem::path& Snapshot)
{
	std::vector<uint8> bytes = snapshot_test::ReadBytes(Snapshot);
	if (bytes.size() < SnapshotHeaderBytes)
	{
		return false;
	}
	const uint64 count = binary::ReadLittleEndianAt(bytes, 12u, 4u);
	for (uint64 i = 0u; i < count; ++i)
	{
		const size_t entry = SnapshotHeaderBytes + static_cast<size_t>(i) * SnapshotSectionEntryBytes;
		if (entry + SnapshotSectionEntryBytes <= bytes.size()
			&& static_cast<ESnapshotSection>(binary::ReadLittleEndianAt(bytes, entry, 4u))
				== ESnapshotSection::TypeTables)
		{
			binary::WriteLittleEndianAt(bytes, entry + 4u, 4u, 4u);
			snapshot_test::WriteBytes(Snapshot, bytes);
			return true;
		}
	}
	return false;
}

/**
 * The matrix (SStart), one line per start: what it analyzed, how many times it re-gathered each type of the project
 * (CAssetRegistry::GetTypeReGatherCount), the stamp drops and layout refusals its snapshot load counted. Exit 0 when every
 * start ran; 2-5 when the project or the module could not be set up (printed).
 */
int RunCodeStampChild (std::span<const FString> /*Arguments*/)
{
	FRT_TEST_MEMORY_POOL();
	const test::rules::CRulesTree tree("Штампи коду");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent(
		"Зброя/Rifle.frt", "$type: TestGame.Weapon\n$version: 2\nDamage: 12\nRoundsPerMinute: 600\n");
	tree.WriteProjectContent(
		"Дані/Ammo.frt",
		"$type: frt.DataTable\n$rowType: TestGame.AmmoRow\nRows:\n  Rifle556: { Damage: 12, Caliber: \"5.56\" }\n  Pistol9: { Damage: 8, Caliber: 9mm }\n");
	tree.WriteProjectContent("Дані/Drone.frt", "$type: TestGame.Gadget\nCharges: 4\n");
	tree.WriteProjectContent("Дані/Alpha.frt", "$type: Test.Named\nDisplayName: Alpha\n");
	tree.WriteProjectContent("Input/IA_Jump.frtinputaction", "version: 1\naction: IA_Jump\ntype: Button\n");
	tree.WriteProjectContent(
		"Input/IAM_Play.frtinputmap", "version: 1\naction: IA_Fire\ntype: Button\nbind: MouseButton Left\n");

	test::CScopedEnvironment variant("FRT_TEST_GAME_VARIANT", "base");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	const CCoreModuleReleaseListener core;
	CGameModule module(&pool);
	module.SetQuiet(true);
	if (!module.Load(test_game::ModuleName, test_game::GetTestBinariesDir()))
	{
		std::printf("module not loaded: %s\n", module.GetLoadError().CStr());
		return 2;
	}
	if (module.GetRefusedTypeCount() != 0u)
	{
		std::printf(
			"%u type(s) refused: %s\n", module.GetRefusedTypeCount(),
			FString(reflect::CTypeRegistry::Get().GetLastErrorText()).CStr());
		return 3;
	}
	const reflect::TypeId weapon = reflect::CTypeRegistry::Get().Find(test_game::WeaponTypeName).Type;
	if (!GetTypeCodeStamp(weapon).IsValid()
		|| GetTypeCodeStamp(reflect::CTypeRegistry::Get().Find(test_game::GadgetTypeName).Type).IsValid())
	{
		std::printf("the weapon has no stamp, or the gadget has one\n");
		return 4;
	}

	const SStart starts[] = {
		{ "A", EStampConfiguration::Debug, 0u, false, false },
		{ "B", EStampConfiguration::Development, 1u, false, false },
		{ "A-again", EStampConfiguration::Debug, 0u, false, false },
		{ "A-rebuilt", EStampConfiguration::Debug, 2u, false, false },
		{ "A-rebuilt-again", EStampConfiguration::Debug, 2u, false, false },
		{ "B-again", EStampConfiguration::Development, 1u, false, false },
		{ "A-core-stamped", EStampConfiguration::Debug, 2u, true, false },
		{ "A-core-stamped-again", EStampConfiguration::Debug, 2u, true, false },
		{ "A-older-typetables", EStampConfiguration::Debug, 2u, true, true },
		{ "A-after-older", EStampConfiguration::Debug, 2u, true, false },
	};
	const FStringView typeNames[] = {
		test_game::WeaponTypeName, test_game::AmmoRowTypeName, "frt.DataTable", test_game::GadgetTypeName,
		test_game::NamedTypeName, "frt.InputAction", "frt.InputActionMap"
	};
	const char* const labels[] = { "weapon", "ammo-row", "table", "gadget", "named", "action", "map" };
	for (const SStart& start : starts)
	{
		std::vector<std::pair<FString, hash::SContentHash>> typeStamps;
		if (start.bCoreTypeStamped)
		{
			typeStamps.emplace_back(FString("frt.InputAction"), MakeTestStamp(200u));
		}
		const CScopedCodeStamps stamps(
			start.Configuration, start.ModuleBuild != 0u ? MakeTestStamp(start.ModuleBuild) : hash::SContentHash {},
			std::move(typeStamps));
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
		desc.Pool = &pool;
		desc.bWriter = true;
		CAssetRegistry registry(std::move(desc));
		if (start.bOlderTypeTables && !PatchTypeTablesToM5Layout(registry.GetSnapshotPath()))
		{
			std::printf("%s: no snapshot to patch\n", start.Name);
			return 5;
		}
		registry.Start();
		const bool bScanned = registry.WaitForInitialScan(60.0);
		const bool bIdle = test::WaitUntil([&]
		{
			pool.PumpCompletions();
			registry.Pump();
			return registry.IsIdle();
		}, std::chrono::seconds(60));
		FString line = FString::Format(
			"{} scanned={} idle={} analyzed={}", start.Name, bScanned ? 1 : 0, bIdle ? 1 : 0,
			registry.GetCounters().Analyzed);
		for (size_t i = 0u; i < std::size(typeNames); ++i)
		{
			line += FString::Format(" {}={}", labels[i], registry.GetTypeReGatherCount(typeNames[i]));
		}
		line += FString::Format(
			" stamp-dropped={} layout-refused={}", registry.GetCounters().TypeTablesStampDropped,
			registry.GetCounters().TypeTableLayoutsRefused);
		registry.Quiesce();
		registry.ShutDown();
		std::printf("%s\n", line.CStr());
		std::fflush(stdout);
	}
	module.Unload();
	return 0;
}

const bool bCodeStampChildRegistered = test::RegisterChildMode("registry-code-stamps", &RunCodeStampChild);
}


TEST(RegistryCodeStampTest, EachConfigurationReGathersTheTypesWithFunctionsOnceAndSwitchingBackReGathersNothing)
{
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::is_regular_file(
		test_game::GetModuleFile(test_game::GetTestBinariesDir(), test_game::ModuleName), ec))
		<< "Core-TestGame is not built: build Core-Test (it builds the module)";
	const std::vector<FString> arguments { FString(test::ChildModeSwitch) + "registry-code-stamps" };
	const test::SProcessResult result =
		test::RunProcess(platform::GetExecutablePath(), arguments, {}, std::chrono::seconds(180));
	ASSERT_EQ(result.ExitCode, 0) << "the starts did not finish (killed after 180 s, or a setup failure): "
		<< result.Output.CStr() << result.Errors.CStr();
	// Per start: analyzed records, then re-gathers per type. Only the weapon has functions; frt.InputAction is the Core
	// type the test stamps from A-core-stamped on.
	EXPECT_EQ(
		result.Output.Replace("\r\n", "\n"),
		"A scanned=1 idle=1 analyzed=6 weapon=0 ammo-row=0 table=0 gadget=0 named=0 action=0 map=0 stamp-dropped=0 layout-refused=0\n"
		"B scanned=1 idle=1 analyzed=1 weapon=1 ammo-row=0 table=0 gadget=0 named=0 action=0 map=0 stamp-dropped=1 layout-refused=0\n"
		"A-again scanned=1 idle=1 analyzed=0 weapon=0 ammo-row=0 table=0 gadget=0 named=0 action=0 map=0 stamp-dropped=0 layout-refused=0\n"
		"A-rebuilt scanned=1 idle=1 analyzed=1 weapon=1 ammo-row=0 table=0 gadget=0 named=0 action=0 map=0 stamp-dropped=1 layout-refused=0\n"
		"A-rebuilt-again scanned=1 idle=1 analyzed=0 weapon=0 ammo-row=0 table=0 gadget=0 named=0 action=0 map=0 stamp-dropped=0 layout-refused=0\n"
		"B-again scanned=1 idle=1 analyzed=0 weapon=0 ammo-row=0 table=0 gadget=0 named=0 action=0 map=0 stamp-dropped=0 layout-refused=0\n"
		"A-core-stamped scanned=1 idle=1 analyzed=1 weapon=0 ammo-row=0 table=0 gadget=0 named=0 action=1 map=0 stamp-dropped=1 layout-refused=0\n"
		"A-core-stamped-again scanned=1 idle=1 analyzed=0 weapon=0 ammo-row=0 table=0 gadget=0 named=0 action=0 map=0 stamp-dropped=0 layout-refused=0\n"
		"A-older-typetables scanned=1 idle=1 analyzed=6 weapon=0 ammo-row=0 table=0 gadget=0 named=0 action=0 map=0 stamp-dropped=0 layout-refused=1\n"
		"A-after-older scanned=1 idle=1 analyzed=0 weapon=0 ammo-row=0 table=0 gadget=0 named=0 action=0 map=0 stamp-dropped=0 layout-refused=0\n")
		<< result.Errors.CStr();
}
#else
TEST(RegistryCodeStampTest, EachConfigurationReGathersTheTypesWithFunctionsOnceAndSwitchingBackReGathersNothing)
{
	GTEST_SKIP() << "Core-TestGame is a game DLL; the monolithic Release loads none";
}
#endif
