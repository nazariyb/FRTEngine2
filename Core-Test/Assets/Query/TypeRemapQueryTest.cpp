// Queries over a snapshot loaded by a process that numbers the game types differently (M5 verification item "snapshot
// type remap", the query half; critic edit [1]): a writer child (Core-TestGame's `base` variant) commits a typed fixture
// and writes the snapshot; a reader child (`insert`: a type registered before the others, so every game TypeId moves)
// loads it. Both answer `type:`, `rows type:`, an enum-name query, a name-target `ref:` and the lookups with the same
// counts; the reader first proves its TypeIds differ from the writer's, else the test is vacuous. Core-TestGame exists
// in Debug and Development only; Release skips, saying why.
#include <gtest/gtest.h>

#include <cstdio>
#include <filesystem>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "TestGame/TestGame.h"

#include "Assets/AssetTypes.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Registry/Snapshot.h"
#include "Engine/Engine.h"
#include "Engine/GameModule.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::registry_test;


#if !FRT_MONOLITHIC
namespace
{
using namespace frt::test_game;

reflect::TypeId FindType (FStringView Name)
{
	return reflect::CTypeRegistry::Get().Find(Name).Type;
}

STagValue EnumBits (uint64 Bits)
{
	STagValue value;
	value.Type = ETagType::Enum;
	value.Bits = Bits;
	return value;
}

// Two weapons (Fire and Kinetic, the first with a row reference by name), an ammo table of two rows, a texture.
SRegistryDelta MakeContent ()
{
	const reflect::TypeId weapon = FindType(WeaponTypeName);
	const reflect::TypeId row = FindType(AmmoRowTypeName);
	SRegistryDelta delta;
	delta.Mounts.push_back(MakeMount("Project", ProjectMountId));
	AddTexture(delta, "/Project/Textures/Rifle.png");
	for (const auto& [path, damage, kind] : {
		std::tuple(FStringView("/Project/Data/Rifle.frt"), 10, 1u),
		std::tuple(FStringView("/Project/Data/Pistol.frt"), 6, 0u)
	})
	{
		delta.FileUpserts.push_back(MakeFile(path));
		SRecordUpsert record = MakeRecord(path, weapon, "Document");
		record.Flags = ERecordFlags::Primary;
		record.Tags = {
			MakeIntTag("Damage", damage),
			STagDecl { "RoundsPerMinute", STagValue::FromDouble(600.0) },
			STagDecl { "DamageType", EnumBits(kind) }
		};
		if (kind == 1u)
		{
			SEdgeDecl ammo;
			ammo.TargetName = "DataTable:Ammo#Rifle556";
			ammo.Flags = EDepFlags::Row | EDepFlags::Declared;
			ammo.FieldPath = "Ammo";
			ammo.ExpectedType = row;
			record.Edges.push_back(std::move(ammo));
		}
		delta.RecordUpserts.push_back(std::move(record));
	}
	delta.FileUpserts.push_back(MakeFile("/Project/Data/Ammo.frt"));
	SRecordUpsert table = MakeRecord("/Project/Data/Ammo.frt", reflect::core_types::Get().DataTable, "Document");
	for (const auto& [key, damage] : { std::pair(FStringView("Rifle556"), 12), std::pair(FStringView("Pistol9"), 8) })
	{
		SSubEntryDecl sub;
		sub.Label = FString(key);
		sub.SubId = MakeRowId(key);
		sub.Type = row;
		sub.Tags = {
			MakeIntTag("Damage", damage),
			STagDecl { "Speed", STagValue::FromDouble(900.0) },
			STagDecl { "Caliber", STagValue::FromName("5.56") }
		};
		table.SubEntries.push_back(std::move(sub));
	}
	delta.RecordUpserts.push_back(std::move(table));
	return delta;
}

// The answers both children print, one line.
FString DescribeAnswers (const CRegistryView& View)
{
	std::vector<SRecordId> records;
	const auto count = [&] (FStringView Text) { return View.RunText(Text, records).value_or(~0u); };
	const std::optional<SRecordId> rifle = View.FindPrimary("Weapon", "Rifle");
	const std::optional<SRecordId> row = View.FindPrimaryText("DataTable:Ammo#Rifle556");
	return FString::Format(
		"answers weapons={} weaponsShort={} rows={} rowsDamage={} fire={} kinetic={} refRow={} dataAssets={} primary={} row={} referrers={}",
		count("type:TestGame.Weapon"), count("type:Weapon"), count("rows type:TestGame.AmmoRow"),
		count("rows type:AmmoRow Damage>=10"), count("DamageType=Fire"), count("DamageType=kinetic"),
		count("ref:DataTable:Ammo#Rifle556"), count("type:frt.DataAsset"), rifle.has_value() ? 1 : 0,
		row.has_value() ? 1 : 0, row ? View.GetRowReferrerCount(*row) : ~0u);
}

int RunTypeRemapQueryChild (std::span<const FString> Arguments)
{
	if (Arguments.size() != 3u)
	{
		return 2;
	}
	const FString variant = Arguments[0];
	const std::filesystem::path snapshot = Arguments[1].ToPath() / "AssetRegistry.snapshot";
	const bool bWrite = Arguments[2] == "write";
	const SGuid projectId = *SGuid::Parse("7a3c9e1f2b4d48a6b8c0d2e4f6a8b0c2");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 1u });
	const CCoreModuleReleaseListener core;
	CGameModule module(&pool);
	module.SetQuiet(true);
	platform::SetEnvironmentValue("FRT_TEST_GAME_VARIANT", variant);
	if (!module.Load(ModuleName, GetTestBinariesDir()))
	{
		std::fprintf(stderr, "load: %s\n", module.GetLoadError().CStr());
		return 3;
	}
	std::printf(
		"types weapon=%u row=%u damage=%u\n", static_cast<unsigned>(FindType(WeaponTypeName)),
		static_cast<unsigned>(FindType(AmmoRowTypeName)), static_cast<unsigned>(FindType(DamageTypeName)));
	CRegistryStore store;
	if (bWrite)
	{
		store.Commit(MakeContent());
		const MountId mounts[] = { ProjectMountId };
		FString error;
		if (!WriteSnapshot(store.Live(), mounts, snapshot, projectId, 0u, &error))
		{
			std::fprintf(stderr, "write: %s\n", error.CStr());
			return 4;
		}
	}
	else
	{
		const SSnapshotSource sources[] = { SSnapshotSource { snapshot, projectId, false, 0u } };
		const std::vector<SMountUpsert> mounts = { MakeMount("Project", ProjectMountId) };
		const SSnapshotLoadResult load = LoadSnapshots(store, sources, mounts);
		if (load.Files.size() != 1u || load.Files[0].State != ESnapshotFileState::Loaded)
		{
			return 5;
		}
		std::printf("pending=%u\n", store.GetPendingCount());
	}
	std::printf("%s\n", DescribeAnswers(store.Live()).CStr());
	return 0;
}

const bool bTypeRemapQueryChildRegistered = test::RegisterChildMode("query-type-remap", &RunTypeRemapQueryChild);

FString FindLine (FStringView Output, FStringView Prefix)
{
	for (FStringView rest = Output; !rest.IsEmpty();)
	{
		const SStringSplit split = rest.SplitFirst('\n');
		if (!split)
		{
			const FStringView last = rest.TrimStartAndEnd();
			return last.StartsWith(Prefix) ? FString(last) : FString();
		}
		const FStringView trimmed = split.Left.TrimStartAndEnd();
		if (trimmed.StartsWith(Prefix))
		{
			return FString(trimmed);
		}
		rest = split.Right;
	}
	return FString();
}
}


TEST(TypeRemapQueryTest, ASnapshotLoadedUnderAnotherTypeNumberingAnswersEveryQueryAsItsWriterDid)
{
	std::error_code ec;
	const std::filesystem::path module = GetModuleFile(GetTestBinariesDir(), ModuleName);
	ASSERT_TRUE(std::filesystem::is_regular_file(module, ec))
		<< FString::FromPath(module).CStr() << " is not built: build Core-TestGame";
	const std::filesystem::path dir = std::filesystem::temp_directory_path()
		/ FString::Format("FRT Запити нумерація {}", platform::GetCurrentProcessId()).ToPath();
	std::filesystem::remove_all(dir, ec);
	ASSERT_TRUE(std::filesystem::create_directories(dir, ec));
	const auto run = [&] (FStringView Variant, FStringView Role)
	{
		const std::vector<FString> arguments = {
			FString(test::ChildModeSwitch) + "query-type-remap", FString(Variant), FString::FromPath(dir), FString(Role)
		};
		return test::RunProcess(platform::GetExecutablePath(), arguments);
	};

	const test::SProcessResult writer = run("base", "write");
	ASSERT_EQ(writer.ExitCode, 0) << writer.Output.CStr() << writer.Errors.CStr();
	const test::SProcessResult reader = run("insert", "read");
	ASSERT_EQ(reader.ExitCode, 0) << reader.Output.CStr() << reader.Errors.CStr();

	const FString writerTypes = FindLine(writer.Output.View(), "types ");
	const FString readerTypes = FindLine(reader.Output.View(), "types ");
	ASSERT_FALSE(writerTypes.IsEmpty()) << writer.Output.CStr();
	ASSERT_NE(writerTypes, readerTypes) << "the insert variant did not move the TypeIds: vacuous";
	EXPECT_EQ(FindLine(reader.Output.View(), "pending="), "pending=0");
	const FString answers = FindLine(writer.Output.View(), "answers ");
	EXPECT_EQ(
		answers,
		"answers weapons=2 weaponsShort=2 rows=2 rowsDamage=1 fire=1 kinetic=1 refRow=1 dataAssets=2 primary=1 row=1 referrers=1");
	EXPECT_EQ(FindLine(reader.Output.View(), "answers "), answers) << "the same counts under the other numbering";
	std::filesystem::remove_all(dir, ec);
}
#else
TEST(TypeRemapQueryTest, ASnapshotLoadedUnderAnotherTypeNumberingAnswersEveryQueryAsItsWriterDid)
{
	GTEST_SKIP() << "Release is monolithic: Core-TestGame exists in Debug and Development only";
}
#endif
