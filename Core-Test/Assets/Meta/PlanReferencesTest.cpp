// The commands that change what refers to what (Assets/Meta/PlanReferences.cpp, design §4.6, §12.6): consolidate, replace
// references, refresh references, prune aliases, extract materials, confirm a rename; each planned over a real registry's view and
// run by AssetCommands_T, which has to plan the same. Invariants:
// - a plan writes nothing, and a refusal comes before the first write and names what is in the way;
// - nothing goes before the source code has been read, since it may name what would go;
// - after a consolidation whatever found the asset that went finds the other one, by every GUID, path and name it had, its rows
//   and sub-assets too, and also when that one is consolidated in its turn; no referrer is written;
// - a replaced reference leads to the new asset in every file that could be written, and those that cannot be are named;
// - a refresh changes no file that says nothing old, none of this repository's own, and a second one changes nothing;
// - an alias goes only while nothing says it, and nothing that cannot be read may say it; with Safety.IdLedger on, the ledger has
//   it before the meta loses it, META010 stays silent, and no undo takes a line out of the ledger;
// - an extracted material is what the model's own was, bit for bit, and a second extraction changes nothing;
// - a confirmed rename heals REF005 and a key of a CSV table (REF006), and what the meta says of the part goes along;
// - a file that somebody saved after the plan is not trashed;
// - what is undone, done again and undone once more has every byte that it had each time (ReferenceWorld_T::Undo).
#include <gtest/gtest.h>

#include "BuildConfig.h"
#include "TestCommon.h"
#include "TestProcess.h"

#if FRT_WITH_DEV_TOOLS
#include <algorithm>
#include <fcntl.h>
#include <filesystem>
#include <io.h>
#include <memory>
#include <optional>
#include <share.h>
#include <sys/stat.h>
#include <system_error>
#include <utility>
#include <vector>

#include "../../../Templates/Blank/Source/BlankData.h"
#include "ReferenceCommandsTestUtils.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Browsing/PickerQuery.h"
#include "Assets/Meta/AssetCommandPlanners.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "EnginePaths.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Reflect/ReflectMacros.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::references;


FRT_REFLECT_STRUCT(frt::test::references::AmmoRow_D, meta::TableRow)
	FRT_FIELD(Damage)
	FRT_FIELD(Icon)
	FRT_FIELD(Next)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::references::Gun_D, meta::Primary("PlanGun"))
	FRT_FIELD(Icon)
	FRT_FIELD(Look)
	FRT_FIELD(Ammo)
	FRT_FIELD(Next)
	FRT_FIELD(Needs)
	FRT_FIELD(More)
FRT_REFLECT_END()


// ---------------- Consolidate ----------------

TEST(ConsolidateTest, WhateverFoundTheAssetThatGoesFindsTheOtherAndNoReferrerIsWritten)
{
	ReferenceWorld_T world("Заміна");
	WritePictures(world);
	world.Open();
	const Files_T before = world.Capture();
	const SAssetCommand command = MakeConsolidate(kGuidB, kGuidA);

	const AssetCommandPlan_D plan = world.Plan(command);
	ASSERT_EQ(plan.Uses.size(), 4u);
	EXPECT_EQ(plan.Uses[0].UserPath, "/Project/Зброя/Лук.frt");
	EXPECT_EQ(plan.Uses[0].Kind, AssetUseKind_E::Reference);
	EXPECT_EQ(plan.Uses[0].Where, "Icon");
	EXPECT_EQ(plan.Uses[1].Kind, AssetUseKind_E::Path) << "the sword says a path";
	EXPECT_TRUE(plan.Choices.empty());
	EXPECT_TRUE(plan.LeftBehind.empty()) << Join(plan.LeftBehind).CStr();

	(void)world.Run(command);
	for (const FStringView guid : { FStringView(kGuidB), FStringView(kOldGuid), FStringView(kGuidA) })
	{
		EXPECT_EQ(world.Where(IdOf(guid)), "/Project/Арт/Нова.png") << FString(guid).CStr();
	}
	EXPECT_EQ(world.Where("/Project/Арт/Стара.png"), "/Project/Арт/Нова.png");
	EXPECT_EQ(world.Where("/Project/Арт/Давня.png"), "/Project/Арт/Нова.png");
	EXPECT_EQ(world.EdgesOf("Зброя/Спис.frt"), "Icon: /Project/Арт/Нова.png (old)");
	EXPECT_EQ(
		world.EdgesOf("Зброя/Меч.frt"), "Icon: /Project/Арт/Нова.png (old) | More.0: /Project/Арт/Нова.png (old)");

	const Files_T after = world.Capture();
	EXPECT_FALSE(world.Exists("Арт/Стара.png"));
	EXPECT_FALSE(world.Exists("Арт/Стара.png.meta"));
	for (const auto& [path, bytes] : before)
	{
		if (path.Contains(".frt"))
		{
			EXPECT_EQ(after.at(path), bytes) << path.CStr() << ": no referrer is written";
		}
	}
	world.Undo();
	EXPECT_EQ(world.ChangesSince(before), "");
	EXPECT_EQ(world.Where(IdOf(kOldGuid)), "/Project/Арт/Стара.png");
}

// B into A, then A into C: B's rows are C's. Fails when only the GUID of the one that goes is handed on, not its Aliases.
TEST(ConsolidateTest, AChainHandsOnEveryIdOfTheFirstWithItsRowsAndPaths)
{
	ReferenceWorld_T world("Ланцюг");
	world.WriteTable("Дані/Перша.frt", kGuidB, "  Rifle: { Damage: 1 }\n  Bow: { Damage: 2 }\n");
	world.WriteTable("Дані/Друга.frt", kGuidA, "  Rifle: { Damage: 3 }\n  Bow: { Damage: 4 }\n");
	world.WriteTable("Дані/Третя.frt", kGuidC, "  Rifle: { Damage: 5 }\n  Bow: { Damage: 6 }\n");
	world.WriteGun("Зброя/Лук.frt", kGuidD, FString::Format("Ammo: {}\n", RefTo(kGuidB, {}, ", row: Bow")));
	world.WriteGun("Зброя/Меч.frt", kGuidE, "Ammo: \"DataTable:Перша#Rifle\"\n");
	world.Open();
	const Files_T before = world.Capture();

	for (const SAssetOpStep& step : world.Plan(MakeConsolidate(kGuidB, kGuidA)).Op.Steps)
	{
		const std::optional<std::vector<uint8>> bytes =
			platform::ReadFileBytes(world.Abs(step.Path.View().RightChop(FStringView("/Project/").Len())));
		ASSERT_TRUE(bytes.has_value());
		EXPECT_EQ(step.Kind == EAssetOpStep::Trash ? step.Hash : step.PriorHash, hash::HashContent(*bytes))
			<< step.Path.CStr() << ": the step says which file it means";
	}
	(void)world.Run(MakeConsolidate(kGuidB, kGuidA));
	(void)world.Run(MakeConsolidate(kGuidA, kGuidC));
	EXPECT_EQ(world.Where(IdOf(kGuidB)), "/Project/Дані/Третя.frt");
	EXPECT_EQ(world.Where(IdOf(kGuidB, "row:Bow")), "/Project/Дані/Третя.frt#Bow");
	EXPECT_EQ(world.Where(IdOf(kGuidA, "row:Rifle")), "/Project/Дані/Третя.frt#Rifle");
	EXPECT_EQ(world.Where("/Project/Дані/Перша.frt#Rifle"), "/Project/Дані/Третя.frt#Rifle");
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Ammo: /Project/Дані/Третя.frt#Bow (old)");
	EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Ammo: /Project/Дані/Третя.frt#Rifle (old)");

	const SAssetMeta meta = world.ReadMeta("Дані/Третя.frt");
	EXPECT_EQ(meta.Aliases.size(), 2u);
	EXPECT_EQ(meta.FormerPaths.size(), 2u);
	EXPECT_EQ(meta.FormerNames.size(), 2u);
	world.Undo();
	world.Undo();
	EXPECT_EQ(world.ChangesSince(before), "");
}

TEST(ConsolidateTest, TheNameOfAPrimaryAssetFindsTheOneThatTookItsPlace)
{
	ReferenceWorld_T world("Назва");
	world.WriteGun("Зброя/Лук.frt", kGuidB, {}, "FormerNames:\n  - Дуга\n  - Спис\n");
	world.WriteGun("Зброя/Арбалет.frt", kGuidA, {});
	world.WriteGun("Зброя/Спис.frt", kGuidC, {});
	world.WriteGun("Зброя/Меч.frt", kGuidD, "Next: \"PlanGun:Лук\"\n");
	world.Open();
	const auto named = [&world] (FStringView Name) { return world.Where(world.View().FindPrimary("PlanGun", Name)); };
	ASSERT_EQ(named("Дуга"), "/Project/Зброя/Лук.frt");

	const AssetCommandPlan_D plan = world.Plan(MakeConsolidate(kGuidB, kGuidA));
	EXPECT_EQ(
		Join(plan.Notes),
		"The name 'PlanGun:Спис' is that of '/Project/Зброя/Спис.frt' now: it finds that asset, not "
		"'/Project/Зброя/Арбалет.frt' (NAME003).");
	(void)world.Run(MakeConsolidate(kGuidB, kGuidA));
	EXPECT_EQ(named("Лук"), "/Project/Зброя/Арбалет.frt");
	EXPECT_EQ(named("Дуга"), "/Project/Зброя/Арбалет.frt");
	EXPECT_EQ(named("Спис"), "/Project/Зброя/Спис.frt");
	EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Next: /Project/Зброя/Арбалет.frt (old)");
}

// The picture was renamed once, and the model still names its first file. Fails when FormerPaths are not handed on.
TEST(ConsolidateTest, AModelThatNamesAnOldFileOfTheOneThatWentStillBuilds)
{
	ReferenceWorld_T world("Модель");
	world.WritePng("Арт/Дошка.png", kGuidB, 10u, "FormerPaths:\n  - /Project/Арт/plank.png\n");
	world.WritePng("Арт/Нова.png", kGuidA, 90u);
	world.WriteModel("Арт/Щит.gltf", kGuidC, { "Дерево=plank.png" });
	world.Open();
	ASSERT_EQ(world.Build("/Project/Арт/Щит.gltf#material:Дерево"), "");

	(void)world.Run(MakeConsolidate(kGuidB, kGuidA));
	EXPECT_EQ(world.Where("/Project/Арт/plank.png"), "/Project/Арт/Нова.png");
	EXPECT_EQ(world.Build("/Project/Арт/Щит.gltf"), "");
	EXPECT_EQ(world.Build("/Project/Арт/Щит.gltf#material:Дерево"), "");
}

TEST(ConsolidateTest, SeveralAssetsGoIntoOneAtOnceAndWhatTheyAreReadWithStays)
{
	ReferenceWorld_T world("Кілька");
	world.WriteModel("Арт/Один.gltf", kGuidB, { "Дуб" });
	world.WriteModel("Арт/Другий.gltf", kGuidC, { "Дуб" });
	world.WriteModel("Арт/Новий.gltf", kGuidA, { "Дуб" });
	world.WriteGun(
		"Зброя/Лук.frt", kGuidD, FString::Format("Look: {}\n", RefTo(kGuidB, {}, ", sub: \"material:Дуб\"")));
	world.WriteGun(
		"Зброя/Меч.frt", kGuidE, FString::Format("Look: {}\n", RefTo(kGuidC, {}, ", sub: \"material:Дуб\"")));
	world.Open();
	const Files_T before = world.Capture();
	const SAssetCommand command = MakeCommand(
		AssetCommandKind_E::Consolidate,
		{ MakeItem(IdOf(kGuidB), IdOf(kGuidA)), MakeItem(IdOf(kGuidC), IdOf(kGuidA)) });
	EXPECT_EQ(Join(world.Plan(command).LeftBehind), "/Project/Арт/Др.bin | /Project/Арт/Од.bin");
	(void)world.Run(command);
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Look: /Project/Арт/Новий.gltf#material:Дуб (old)");
	EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Look: /Project/Арт/Новий.gltf#material:Дуб (old)");
	EXPECT_TRUE(world.Exists("Арт/Од.bin"));
	world.Undo();
	EXPECT_EQ(world.ChangesSince(before), "");
}

TEST(ConsolidateTest, WhatTheOtherHasNoCounterpartForRefusesItAndADifferentLabelDoesNot)
{
	ReferenceWorld_T world("Рядки");
	world.WriteTable(
		"Дані/Набої.frt", kGuidB, "  A: {}\n  B: {}\n  C: {}\n  D: {}\n  E: {}\n  F: {}\n  G: {}\n  Unused: {}\n");
	// `A` is called Alpha here, and has A's id.
	world.WriteTable("Дані/Інші.frt", kGuidA, FString::Format("  Alpha: {{ $id: ${:016x} }}\n", MakeRowId("A")));
	for (const FStringView row : { "A", "B", "C", "D", "E", "F", "G" })
	{
		world.WriteGun(
			FString::Format("Зброя/{}.frt", row), SGuid::NewRandom().ToString(),
			FString::Format("Ammo: {}\n", RefTo(kGuidB, {}, FString::Format(", row: {}", row))));
	}
	world.Open();
	EXPECT_EQ(
		RefusalOf(world, MakeConsolidate(kGuidB, kGuidA)),
		"'/Project/Дані/Інші.frt' has nothing for 'B' ('/Project/Зброя/B.frt' refers to it), 'C' ('/Project/Зброя/C.frt' "
		"refers to it), 'D' ('/Project/Зброя/D.frt' refers to it), 'E' ('/Project/Зброя/E.frt' refers to it), 'F' "
		"('/Project/Зброя/F.frt' refers to it) and 1 more");

	for (const FStringView row : { "B", "C", "D", "E", "F", "G" })
	{
		std::error_code ec;
		std::filesystem::remove(world.Abs(FString::Format("Зброя/{}.frt", row)), ec);
		std::filesystem::remove(world.Abs(FString::Format("Зброя/{}.frt.meta", row)), ec);
	}
	world.Scan();
	(void)world.Run(MakeConsolidate(kGuidB, kGuidA));
	EXPECT_EQ(world.EdgesOf("Зброя/A.frt"), "Ammo: /Project/Дані/Інші.frt#Alpha (old)");
}

// The gun that needs the missing row goes by the same command, so nobody is left who would not find it.
TEST(ConsolidateTest, WhatTheAssetsThatGoSayOfEachOtherIsNoReason)
{
	ReferenceWorld_T world("Разом");
	world.WriteTable("Дані/Набої.frt", kGuidB, "  Bow: {}\n");
	world.WriteTable("Дані/Інші.frt", kGuidA, "  Rifle: {}\n");
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Ammo: {}\n", RefTo(kGuidB, {}, ", row: Bow")));
	world.WriteGun("Зброя/Меч.frt", kGuidD, {});
	world.Open();
	EXPECT_EQ(
		RefusalOf(world, MakeConsolidate(kGuidB, kGuidA)),
		"'/Project/Дані/Інші.frt' has nothing for 'Bow' ('/Project/Зброя/Лук.frt' refers to it)");
	const Files_T before = world.Capture();
	(void)world.Run(MakeCommand(
		AssetCommandKind_E::Consolidate,
		{ MakeItem(IdOf(kGuidB), IdOf(kGuidA)), MakeItem(IdOf(kGuidC), IdOf(kGuidD)) }));
	EXPECT_FALSE(world.Exists("Зброя/Лук.frt"));
	world.Undo();
	EXPECT_EQ(world.ChangesSince(before), "");
}

TEST(ConsolidateTest, ACodeUseOfARowThatTheOtherLacksRefusesIt)
{
	ReferenceWorld_T world("Код");
	world.WriteTable("Дані/Набої.frt", kGuidB, "  Bow: {}\n");
	world.WriteTable("Дані/Інші.frt", kGuidA, "  Rifle: {}\n");
	world.WriteCode("Гра.cpp", "FRT_ASSET(\"/Project/Дані/Набої.frt#Bow\")");
	world.Open();
	EXPECT_EQ(
		RefusalOf(world, MakeConsolidate(kGuidB, kGuidA)),
		"'/Project/Дані/Інші.frt' has nothing for 'Bow' ('Source/Гра.cpp:3' refers to it)");
}

TEST(ConsolidateTest, ABrokenOrNewerMetaOfEitherRefusesItBeforeTheFirstWrite)
{
	constexpr FStringLiteral kNewer = "a newer engine wrote it";
	constexpr FStringLiteral kBroken = "is broken";
	constexpr FStringLiteral kMerged = " has merge conflicts: resolve them first";
	for (const FStringView which : { "Арт/Стара.png", "Арт/Нова.png" })
	{
		for (const FStringView why : { kNewer.View(), kBroken.View(), kMerged.View() })
		{
			SCOPED_TRACE(FString::Format("{} {}", which, why).CStr());
			ReferenceWorld_T world("Зламана");
			WritePictures(world);
			world.Open();
			// Behind the registry's back: the plan reads what is there, not what was scanned.
			const FString meta = GetMetaPath(which);
			const FString text = world.Read(meta);
			world.Tree.WriteProjectContent(
				meta,
				why == kNewer
					? text.Replace("FormatVersion: 1", "FormatVersion: 99")
					: text + (why == kBroken ? "Labels: [ 1\n" : "<<<<<<< HEAD\n"));
			const FString refusal = RefusalOf(world, MakeConsolidate(kGuidB, kGuidA));
			EXPECT_TRUE(refusal.Contains(why == kMerged ? GetMountPathLeaf(meta) : meta.View())) << refusal.CStr();
			EXPECT_TRUE(refusal.Contains(why)) << refusal.CStr();
		}
	}
}

// Whoever puts one asset in the place of another hears that a document may name it which nothing can read.
TEST(ConsolidateTest, WhatCannotBeReadIsNamedByAConsolidationAndByAReplacement)
{
	constexpr FStringLiteral kNote = "1 document cannot be read, so what it uses is not known: Щит.frt";
	for (const bool bMerging : { true, false })
	{
		SCOPED_TRACE(bMerging ? "in the middle of a merge" : "after it");
		ReferenceWorld_T world(bMerging ? "Нечитане" : "Прочитане");
		WritePictures(world);
		world.WriteGun(
			"Зброя/Щит.frt", kGuidF, bMerging ? "<<<<<<< HEAD\nIcon: null\n=======\n>>>>>>> гілка\n" : "Icon: null\n");
		world.Open();
		const auto countNotes = [&kNote] (const AssetCommandPlan_D& Plan)
		{
			return std::ranges::count(Plan.Notes, FString(kNote));
		};
		const ptrdiff_t expected = bMerging ? 1 : 0;
		EXPECT_EQ(countNotes(world.Plan(MakeConsolidate(kGuidB, kGuidA))), expected);
		EXPECT_EQ(countNotes(world.Plan(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)), false)), expected)
			<< "beside the one that has to be changed by hand";
		EXPECT_EQ(countNotes(world.Plan(MakeReplace(IdOf(kOlderGuid), IdOf(kGuidA)))), expected)
			<< "an id that nothing has";
	}
}

TEST(ConsolidateTest, OnlyAnAssetOfTheSameTypeThatDoesNotNeedTheOtherCanTakeItsPlace)
{
	ReferenceWorld_T world("Типи");
	WritePictures(world);
	world.WriteGun("Зброя/Пара.frt", kGuidF, FString::Format("Needs: {}\n", RefTo(kGuidC)));
	world.Tree.WriteEngineContent("Рушій.png", world.Read("Арт/Нова.png"));
	world.Tree.WriteEngineContent("Рушій.png.meta", FString::Format("FormatVersion: 1\nGuid: {}\n", kOlderGuid));
	world.Open();
	EXPECT_EQ(
		RefusalOf(world, MakeConsolidate(kGuidB, kGuidC)),
		"'/Project/Арт/Стара.png' is a Texture, and '/Project/Зброя/Лук.frt' a Gun: only an asset of the same type can take "
		"its place");
	EXPECT_EQ(
		RefusalOf(world, MakeConsolidate(kGuidC, kGuidF)),
		"'/Project/Зброя/Пара.frt' needs '/Project/Зброя/Лук.frt' itself: it would refer to itself in its place");
	EXPECT_EQ(RefusalOf(world, MakeConsolidate(kGuidB, kGuidB)), "'/Project/Арт/Стара.png' cannot take its own place");
	EXPECT_EQ(
		RefusalOf(world, MakeConsolidate(kGuidB, kOlderGuid)),
		"These files are in engine and project: do it in two steps");
	EXPECT_EQ(
		RefusalOf(world, MakeCommand(AssetCommandKind_E::Consolidate, { MakeItem(IdOf(kGuidB)) })),
		"choose what takes the place of '/Project/Арт/Стара.png'");
	const auto refusalOfTwo = [&world] (FStringView Gone, FStringView Taker, FStringView OtherGone, FStringView Other)
	{
		return RefusalOf(
			world,
			MakeCommand(
				AssetCommandKind_E::Consolidate,
				{ MakeItem(IdOf(Gone), IdOf(Taker)), MakeItem(IdOf(OtherGone), IdOf(Other)) }));
	};
	EXPECT_EQ(
		refusalOfTwo(kGuidC, kGuidD, kGuidC, kGuidE), "two assets cannot take the place of '/Project/Зброя/Лук.frt'");
	EXPECT_EQ(
		refusalOfTwo(kGuidC, kGuidD, kGuidD, kGuidE),
		"'/Project/Зброя/Спис.frt' is to go itself: it cannot take the place of '/Project/Зброя/Лук.frt'");
}

// The GUID is handed on, and the id of the row stays what the referrer says: another row of that name is not what it finds.
TEST(ConsolidateTest, ARowOfThatNameWithAnotherIdIsNoCounterpart)
{
	ReferenceWorld_T world("Той самий ключ");
	world.WriteTable("Дані/Набої.frt", kGuidB, "  Bow: {}\n");
	world.WriteTable("Дані/Інші.frt", kGuidA, FString::Format("  Bow: {{ $id: ${:016x} }}\n", 77u));
	world.WriteTable("Дані/Треті.frt", kGuidE, "  Bow: {}\n");
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Ammo: {}\n", RefTo(kGuidB, {}, ", row: Bow")));
	world.WriteGun("Зброя/Меч.frt", kGuidD, "Ammo: \"DataTable:Набої#Bow\"\n");
	world.Open();
	EXPECT_EQ(
		RefusalOf(world, MakeConsolidate(kGuidB, kGuidA)),
		"'/Project/Дані/Інші.frt' has nothing for 'Bow', which has another id there ('/Project/Зброя/Лук.frt' refers to it)");
	(void)world.Run(MakeConsolidate(kGuidB, kGuidE));
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Ammo: /Project/Дані/Треті.frt#Bow (old)");
	EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Ammo: /Project/Дані/Треті.frt#Bow (old)");
}

// Each is based on a material of the model, whose meta has the model use both. The model is read for the base, and its meta is not.
TEST(ConsolidateTest, TwoMaterialsOfOneModelDoNotNeedEachOther)
{
	ReferenceWorld_T world("Два матеріали");
	WriteExtracted(world);
	world.Open();
	EXPECT_EQ(
		RefusalOf(world, MakeConsolidate(kGuidC, kGuidE)),
		"'/Project/Арт/Ялина.frt' needs '/Project/Арт/Сосна.frt' itself: it would refer to itself in its place")
		<< "this one is based on the other";
	(void)world.Run(MakeConsolidate(kGuidB, kGuidC));
	EXPECT_EQ(
		world.EdgesOf("Арт/Щит.gltf"),
		"SubAssets.Remap.material:Дерево: /Project/Арт/Сосна.frt (old) | SubAssets.Remap.material:Залізо: "
		"/Project/Арт/Сосна.frt | materials: /Project/Арт/Щит.gltf#material:#default | meshes: /Project/Арт/Щит.gltf#mesh:#flat");
	EXPECT_EQ(world.Build("/Project/Арт/Щит.gltf"), "");
	EXPECT_EQ(world.Build("/Project/Арт/Сосна.frt"), "");
	world.Undo();
}

// One command, and only both of its replacements together make a circle.
TEST(ConsolidateTest, TwoThatWouldNeedEachOtherAfterwardsAreRefused)
{
	ReferenceWorld_T world("Коло");
	world.WriteGun("Зброя/Лук.frt", kGuidB, {});
	world.WriteGun("Зброя/Меч.frt", kGuidC, {});
	world.WriteGun("Зброя/Арбалет.frt", kGuidA, FString::Format("Needs: {}\n", RefTo(kGuidC)));
	world.WriteGun("Зброя/Шабля.frt", kGuidD, FString::Format("Needs: {}\n", RefTo(kGuidB)));
	world.Open();
	(void)world.Plan(MakeConsolidate(kGuidB, kGuidA));
	(void)world.Plan(MakeConsolidate(kGuidC, kGuidD));
	EXPECT_EQ(
		RefusalOf(
			world,
			MakeCommand(
				AssetCommandKind_E::Consolidate,
				{ MakeItem(IdOf(kGuidB), IdOf(kGuidA)), MakeItem(IdOf(kGuidC), IdOf(kGuidD)) })),
		"'/Project/Зброя/Арбалет.frt' needs '/Project/Зброя/Лук.frt' itself: it would refer to itself in its place | "
		"'/Project/Зброя/Шабля.frt' needs '/Project/Зброя/Меч.frt' itself: it would refer to itself in its place");
}

// Somebody gave the file another GUID, and the registry has not seen it: the one that referrers say would be handed to nobody.
TEST(ConsolidateTest, AMetaWithAnotherGuidThanTheRegistryKnowsRefusesIt)
{
	for (const FStringView which : { "Арт/Стара.png", "Арт/Нова.png" })
	{
		SCOPED_TRACE(FString(which).CStr());
		ReferenceWorld_T world("Чужий GUID");
		WritePictures(world);
		world.Open();
		world.WriteMeta(which, kGuidF);
		EXPECT_EQ(
			RefusalOf(world, MakeConsolidate(kGuidB, kGuidA)),
			FString::Format(
				"'/Project/{0}' cannot be replaced: '/Project/{0}.meta' has another GUID than the asset: it was changed, or "
				"two files have one GUID",
				which));
	}
}

TEST(ConsolidateTest, BeforeTheCodeHasBeenReadNothingGoes)
{
	ReferenceWorld_T world("Код не читано");
	WritePictures(world);
	world.Open();
	world.StartCommands(false);
	EXPECT_EQ(
		RefusalOf(world, MakeConsolidate(kGuidB, kGuidA)),
		"the source code has not been read yet: it may still name what would go");
}

TEST(ConsolidateTest, AFileThatSomebodySavesAfterThePlanIsNotTrashed)
{
	ReferenceWorld_T world("Збережено");
	WritePictures(world);
	world.Open();
	for (const FStringView saved : { "Арт/Стара.png", "Арт/Стара.png.meta", "Арт/Нова.png.meta" })
	{
		SCOPED_TRACE(FString(saved).CStr());
		AssetCommandPlan_D plan = world.Plan(MakeConsolidate(kGuidB, kGuidA));
		std::vector<SDiagnostic> problems;
		ASSERT_TRUE(HashStepFiles(plan.Op, *world.GetMounts(), &world.View(), problems))
			<< DescribeProblems(problems).CStr();
		const FString old = world.Capture().at(FString(saved));
		world.Tree.WriteProjectContent(saved, old + "\n");
		const Files_T before = world.Capture();
		AssetOpOutcome_D outcome;
		AssetOpRequest_D request;
		request.Mount = ProjectMountId;
		request.Op = std::move(plan.Op);
		request.OnDone = [&outcome] (const AssetOpOutcome_D& Outcome) { outcome = Outcome; };
		(void)world.Repairs().SubmitOp(std::move(request));
		ASSERT_TRUE(world.Repairs().WaitForOps(60.0));
		EXPECT_EQ(outcome.State, AssetOpState_E::NotApplied);
		EXPECT_EQ(world.ChangesSince(before), "");
		world.Tree.WriteProjectContent(saved, old);
		world.Scan();
	}
}


// The GUID of an asset that went finds the other one, and what was meant for the first is still not meant for that: here a
// command that waited behind the consolidation, or that somebody makes from an old list.
TEST(ConsolidateTest, WhatWasMeantForTheAssetThatWentIsNotDoneToTheOneThatTookItsPlace)
{
	ReferenceWorld_T world("Пішла");
	WritePictures(world);
	world.WritePng("Арт/Третя.png", kGuidF, 50u);
	world.Open();
	const uint64 first = world.Commands->Submit(MakeConsolidate(kGuidB, kGuidA));
	const uint64 second = world.Commands->Submit(MakeConsolidate(kGuidB, kGuidF));
	(void)world.End(first);
	const FString why =
		"the asset b0000000000040008000000000000002 is not here any more: it was made into '/Project/Арт/Нова.png'";
	EXPECT_EQ(DescribeProblems(world.End(second, AssetCommandState_E::Refused).Problems), why);
	const Files_T before = world.Capture();
	for (const SAssetCommand& command :
		{ MakeConsolidate(kGuidB, kGuidF), MakePrune(kGuidB), MakeReplace(IdOf(kGuidB), IdOf(kGuidF), true) })
	{
		EXPECT_EQ(RefusalOf(world, command), why);
	}
	for (const AssetCommandKind_E kind :
		{ AssetCommandKind_E::Delete, AssetCommandKind_E::Move, AssetCommandKind_E::Duplicate })
	{
		const FStringView to = kind == AssetCommandKind_E::Delete ? "" : "/Project/Арт/Інша.png";
		const SAssetCommand command = MakeCommand(kind, { MakeItem(IdOf(kGuidB), {}, {}, to) });
		EXPECT_EQ(DescribeProblems(world.Run(command, AssetCommandState_E::Refused).Problems), why)
			<< static_cast<uint32>(kind);
	}
	EXPECT_EQ(world.ChangesSince(before), "");

	(void)world.Run(MakeConsolidate(kGuidF, kGuidB));
	EXPECT_EQ(world.Where(IdOf(kGuidF)), "/Project/Арт/Нова.png")
		<< "to take a place, whoever is found by the GUID will do";
}

TEST(ConsolidateTest, WhatWasMeantForAPartOfTheAssetThatWentIsNotDoneToTheOther)
{
	ReferenceWorld_T world("Частина");
	world.WriteModel("Арт/Один.gltf", kGuidB, { "Дуб" });
	world.WriteModel("Арт/Новий.gltf", kGuidA, { "Дуб" });
	world.WriteCsv("Дані/Ціни.csv", kGuidC, "Name,Damage\nBow,3\n");
	world.WriteCsv("Дані/Нові.csv", kGuidD, "Name,Damage\nBow,3\nRifle,4\n");
	world.Open();
	(void)world.Run(MakeConsolidate(kGuidB, kGuidA));
	(void)world.Run(MakeConsolidate(kGuidC, kGuidD));
	EXPECT_EQ(
		RefusalOf(world, MakeCommand(AssetCommandKind_E::ExtractMaterials, { MakeItem(IdOf(kGuidB, "material:Дуб")) })),
		"the asset b0000000000040008000000000000002 is not here any more: it was made into '/Project/Арт/Новий.gltf'");
	EXPECT_EQ(
		RefusalOf(world, MakeConfirm(kGuidC, "row:Crossbow", "row:Rifle")),
		"the asset c0000000000040008000000000000003 is not here any more: it was made into '/Project/Дані/Нові.csv'");
}

// Crossbow was Bow once and kept that id. Here somebody says each: the key of today, whose own id is that of another row in the
// table that stays, and the id. Only the table that goes knows that the two are one, or the id ledger.
TEST(ConsolidateTest, AnIdThatARowHadNeverFindsAnotherRowInTheOneThatTakesItsPlace)
{
	for (const bool bIdLedger : { false, true })
	{
		SCOPED_TRACE(bIdLedger ? "with the id ledger" : "without the id ledger");
		ReferenceWorld_T world("Інший рядок");
		world.WriteTable(
			"Дані/Набої.frt", kGuidB, FString::Format("  Crossbow: {{ $id: ${:016x} }}\n", MakeRowId("Bow")));
		world.WriteTable("Дані/Інші.frt", kGuidA, "  Bow: {}\n  Crossbow: {}\n");
		world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Ammo: {}\n", RefTo(kGuidB, {}, ", row: Crossbow")));
		world.WriteGun(
			"Зброя/Меч.frt", kGuidD,
			FString::Format(
				"Ammo: {}\n", RefTo(kGuidB, {}, FString::Format(", row: Crossbow, id: ${:016x}", MakeRowId("Bow")))));
		world.Open(bIdLedger);
		if (bIdLedger)
		{
			world.Settle(60000u);
			test::rules::WriteFile(world.GetLedger(), "FormatVersion: 99\n");
			const AssetCommandOutcome_D refused =
				world.Run(MakeConsolidate(kGuidB, kGuidA), AssetCommandState_E::Refused);
			EXPECT_TRUE(DescribeProblems(refused.Problems).Contains("the id ledger was not written"))
				<< DescribeProblems(refused.Problems).CStr();
			std::filesystem::remove(world.GetLedger());
		}
		else
		{
			EXPECT_EQ(
				RefusalOf(world, MakeConsolidate(kGuidB, kGuidA)),
				"'/Project/Зброя/Лук.frt' says an id that 'Crossbow' had before, which does not lead to it in "
				"'/Project/Дані/Інші.frt': replace the references first");
			(void)world.Run(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)));
		}
		(void)world.Run(MakeConsolidate(kGuidB, kGuidA));
		EXPECT_EQ(HasLine(world, IdOf(kGuidB, "row:Crossbow"), IdOf(kGuidB, "row:Bow")), bIdLedger);
		world.Close();
		world.Open(bIdLedger);
		const FString bow = FString::Format("Ammo: /Project/Дані/Інші.frt#Bow{}", bIdLedger ? " (old)" : "");
		EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), bow);
		EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), bow);
	}
}

// The other table renamed its row too, and leads from the new key to the old id; but not whoever comes with the GUID that it took
// over.
TEST(ConsolidateTest, ARowThatBothTablesRenamedIsNotFoundByItsNewKeyEither)
{
	ReferenceWorld_T world("Обидві");
	const FString row = FString::Format("  Crossbow: {{ $id: ${:016x} }}\n", MakeRowId("Bow"));
	world.WriteTable("Дані/Набої.frt", kGuidB, row);
	world.WriteTable("Дані/Інші.frt", kGuidA, row);
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Ammo: {}\n", RefTo(kGuidB, {}, ", row: Crossbow")));
	world.Open();
	EXPECT_EQ(
		RefusalOf(world, MakeConsolidate(kGuidB, kGuidA)),
		"'/Project/Зброя/Лук.frt' says an id that 'Crossbow' had before, which does not lead to it in "
		"'/Project/Дані/Інші.frt': replace the references first");
	(void)world.Run(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)));
	(void)world.Run(MakeConsolidate(kGuidB, kGuidA));
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Ammo: /Project/Дані/Інші.frt#Crossbow");
}


// ---------------- Replace references ----------------

TEST(ReplaceReferencesTest, EveryReferrerGetsTheNewOneAndTheOldOneStaysAsItIs)
{
	ReferenceWorld_T world("Посилання");
	world.WritePng("Арт/Стара.png", kGuidB, 10u, FString::Format("Aliases:\n  - {}\n", kOldGuid));
	world.WritePng("Арт/Нова.png", kGuidA, 90u);
	world.WriteGun(
		"Зброя/Лук.frt", kGuidC,
		FString::Format(
			"Icon: {}\nMore:\n  - {}\n  - {}\n", RefTo(kGuidB, "/Project/Арт/Стара.png"), RefTo(kOldGuid),
			RefTo(kGuidA)));
	world.WriteTable("Дані/Набої.frt", kGuidD, FString::Format("  Bow: {{ Icon: {} }}\n", RefTo(kGuidB)));
	world.Open();
	const Files_T before = world.Capture();

	(void)world.Run(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)));
	EXPECT_EQ(
		world.Read("Зброя/Лук.frt"),
		FString::Format(
			"$type: RefPlan.Gun\nIcon: {}\nMore:\n  - {}\n  - {}\n", RefTo(kGuidA, "/Project/Арт/Нова.png"),
			RefTo(kGuidA), RefTo(kGuidA)))
		<< "every one of the three, though the registry knows one place, and the hint goes along";
	EXPECT_FALSE(world.Read("Дані/Набої.frt").Contains(kGuidB));
	EXPECT_EQ(world.Read("Арт/Стара.png.meta"), before.at("Арт/Стара.png.meta"));
	EXPECT_TRUE(world.Exists("Арт/Стара.png"));
	const AssetCommandPlan_D again = world.Plan(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)));
	EXPECT_TRUE(again.Choices.empty() && again.Notes.empty()) << "who shows the plan says that there is nobody";
	world.Undo();
	EXPECT_EQ(world.ChangesSince(before), "");
}

// The referrers that no command can write are lines that say why, and nothing is written until somebody leaves them out.
TEST(ReplaceReferencesTest, ATableAModelAndTheCodeAreNamedBeforeTheFirstWriteAndTheRestCanBeDoneWithoutThem)
{
	ReferenceWorld_T world("Решта");
	world.WritePng("Арт/Стара.png", kGuidB, 10u);
	world.WritePng("Арт/Нова.png", kGuidA, 90u);
	world.WriteCsv("Дані/Ціни.csv", kGuidC, "Name,Damage,Icon\nBow,3,/Project/Арт/Стара.png\n");
	world.WriteModel("Арт/Щит.gltf", kGuidD, { "Дерево=%D0%A1%D1%82%D0%B0%D1%80%D0%B0.png" });
	world.WriteGun("Зброя/Лук.frt", kGuidE, FString::Format("# мій лук\nIcon: {}\n", RefTo(kGuidB)));
	world.WriteGun("Зброя/Меч.frt", kGuidF, "Icon: /Project/Арт/Стара.png\n");
	world.WriteCode("Гра.cpp", FString::Format("FRT_ASSET(\"{}\", \"/Project/Арт/Стара.png\")", kGuidB));
	world.Open();
	const Files_T before = world.Capture();

	const AssetCommandPlan_D plan = world.Plan(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)), false);
	EXPECT_TRUE(plan.Refusals.empty()) << "it can be done without them";
	EXPECT_EQ(
		world.Shorten(DescribeChoices(plan)),
		"/Project/Арт/Щит.gltf (the model names it by its path: change it in the tool that wrote the model) | "
		"/Project/Дані/Ціни.csv:2 (a CSV table is changed in a spreadsheet or a text editor) | "
		"/Project/Зброя/Лук.frt | "
		"/Project/Зброя/Меч.frt (it names it by its path, not by a reference: pick it there) | "
		"Source/Гра.cpp:3 (change it in your code editor)");
	EXPECT_EQ(
		Join(plan.Notes),
		"The # comments go in '/Project/Зброя/Лук.frt': a file that the engine writes keeps none, only what stands under "
		"$note.")
		<< "whoever is asked about the rest hears what else is lost";
	const AssetCommandOutcome_D refused =
		world.Run(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)), AssetCommandState_E::Refused);
	EXPECT_EQ(
		DescribeProblems(refused.Problems),
		"'/Project/Арт/Щит.gltf': the model names it by its path: change it in the tool that wrote the model")
		<< "it says which of them";
	EXPECT_EQ(world.ChangesSince(before), "");

	(void)world.Run(MakeReplace(IdOf(kGuidB), IdOf(kGuidA), true));
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Icon: /Project/Арт/Нова.png");
	EXPECT_EQ(world.ChangesSince(before), "changed Зброя/Лук.frt") << "and nothing else is written";
}

// How the dialog asks: every line first, then the ones that somebody ticked.
TEST(ReplaceReferencesTest, BeforeAnythingIsChosenTheLinesAreThereAndOnlyTheTickedOnesAreWritten)
{
	ReferenceWorld_T world("Рядок");
	WritePictures(world);
	world.WriteGun("Зброя/Лук2.frt", kGuidF, FString::Format("Icon: {}\n", RefTo(kGuidB)));
	world.Open();
	const AssetCommandPlan_D open = world.Plan(MakeReplace(IdOf(kGuidB), {}), false);
	EXPECT_TRUE(open.Refusals.empty());
	ASSERT_EQ(open.Choices.size(), 4u) << DescribeChoices(open).CStr();
	EXPECT_EQ(open.Choices[2].Uses, 2u) << "the sword has two";

	SAssetCommand one = MakeReplace(IdOf(kGuidB), IdOf(kGuidA));
	one.Items.front().From = "/Project/Зброя/Лук2.frt";
	(void)world.Run(one);
	EXPECT_EQ(world.EdgesOf("Зброя/Лук2.frt"), "Icon: /Project/Арт/Нова.png");
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Icon: /Project/Арт/Стара.png");
}

// A cell is changed by hand, so its line is said; a command may name the whole table or the one line.
TEST(ReplaceReferencesTest, EachLineOfATableThatNamesItIsALineOfThePlan)
{
	ReferenceWorld_T world("Рядки таблиці");
	world.WritePng("Арт/Стара.png", kGuidB, 10u);
	world.WritePng("Арт/Нова.png", kGuidA, 90u);
	world.WriteCsv(
		"Дані/Ціни.csv", kGuidC,
		"Damage;Icon;Key;Note\n1;/Project/Арт/Стара.png;Bow.One\n2;;Rifle\n3;/Project/Арт/Стара.png;Longbow;\"two\nlines\"\n"
		"4;/Project/Арт/Стара.png;Spear\n5;;Axe\n6;;Pike\n7;;Mace\n8;/Project/Арт/Стара.png;Whip\n",
		"  Delimiter: \";\"\n  KeyColumn: Key\n");
	world.Open();
	const AssetCommandPlan_D plan = world.Plan(MakeReplace(IdOf(kGuidB), {}), false);
	std::vector<FString> subjects;
	for (const PlanChoice_D& choice : plan.Choices)
	{
		subjects.push_back(choice.Subject);
		EXPECT_EQ(choice.Uses, 1u) << choice.Subject.CStr();
	}
	EXPECT_EQ(
		Join(subjects),
		"/Project/Дані/Ціни.csv:2 | /Project/Дані/Ціни.csv:4 | /Project/Дані/Ціни.csv:6 | /Project/Дані/Ціни.csv:10");
	SAssetCommand command = MakeReplace(IdOf(kGuidB), {});
	command.Items.front().From = "/Project/Дані/Ціни.csv";
	EXPECT_EQ(world.Plan(command, false).Choices.size(), 4u);
	command.Items.front().From = "/Project/Дані/Ціни.csv:6";
	EXPECT_EQ(world.Plan(command, false).Choices.size(), 1u);
}

// What is open and not saved would be lost under the write, also when some lines can only be left out.
TEST(ReplaceReferencesTest, AnUnsavedReferrerIsToBeSavedFirst)
{
	ReferenceWorld_T world("Не збережено");
	WritePictures(world);
	world.Open();
	world.Edit("Зброя/Спис.frt", "Next", RefTo(kGuidE));
	world.Edit("Зброя/Меч.frt", "Next", RefTo(kGuidD));
	const AssetCommandPlan_D plan = world.Plan(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)), false);
	EXPECT_EQ(Join(plan.DirtyDocuments), "/Project/Зброя/Спис.frt") << "the sword is not written";
	EXPECT_TRUE(world.Plan(MakeReplace(IdOf(kGuidB), {}), false).DirtyDocuments.empty()) << "nothing is chosen yet";
}

TEST(ReplaceReferencesTest, OneMaterialOfAModelTakesThePlaceOfAnother)
{
	ReferenceWorld_T world("Заміна в моделі");
	WriteExtracted(world);
	world.Open();
	EXPECT_EQ(
		DescribeChoices(world.Plan(MakeReplace(IdOf(kGuidC), IdOf(kGuidE)), false)),
		"/Project/Арт/Щит.gltf | /Project/Арт/Ялина.frt (it is what takes the place, and cannot refer to itself)");
	(void)world.Run(MakeReplace(IdOf(kGuidB), IdOf(kGuidC)));
	EXPECT_TRUE(world.Read("Арт/Щит.gltf.meta")
		.Contains(FString::Format("\"material:Дерево\": {}\n", RefTo(kGuidC, "/Project/Арт/Сосна.frt"))))
		<< world.Read("Арт/Щит.gltf.meta").CStr();
	EXPECT_EQ(world.Build("/Project/Арт/Щит.gltf"), "");
}

TEST(ReplaceReferencesTest, AReferenceToNothingCanBeGivenSomethingAndIsToldWhatItMayHaveMeant)
{
	ReferenceWorld_T world("Ніщо");
	world.WritePng("Арт/Нова.png", kGuidA, 90u);
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Icon: {}\n", RefTo(kGuidB, "/Project/Старе/Нова.png")));
	world.Open();
	ASSERT_EQ(world.CodesOf("Зброя/Лук.frt"), "REF001");
	const AssetCommandPlan_D open = world.Plan(MakeReplace(IdOf(kGuidB), {}), false);
	EXPECT_EQ(DescribeChoices(open), "/Project/Зброя/Лук.frt");
	EXPECT_EQ(Join(open.Notes), "It may be '/Project/Арт/Нова.png': its file has the same name.");

	(void)world.Run(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)));
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Icon: /Project/Арт/Нова.png");
	EXPECT_EQ(world.CodesOf("Зброя/Лук.frt"), "");
	world.Undo();
	EXPECT_EQ(world.CodesOf("Зброя/Лук.frt"), "REF001");
}

TEST(ReplaceReferencesTest, ARowOrAPartIsReplacedAloneAndAWholeAssetWithItsParts)
{
	ReferenceWorld_T world("Частини");
	world.WriteTable("Дані/Набої.frt", kGuidB, "  Bow: {}\n  Rifle: {}\n");
	world.WriteTable("Дані/Інші.frt", kGuidA, FString::Format("  Bow: {{}}\n  Gun: {{ $id: ${:016x} }}\n", 77u));
	world.WriteModel("Арт/Щит.gltf", kGuidD, { "Дерево", "Залізо" });
	world.WriteGun(
		"Зброя/Лук.frt", kGuidC,
		FString::Format(
			"Ammo: {}\nLook: {}\n", RefTo(kGuidB, {}, ", row: Rifle"),
			RefTo(kGuidD, {}, ", sub: \"material:Дерево\"")));
	world.WriteGun("Зброя/Меч.frt", kGuidE, FString::Format("Ammo: {}\n", RefTo(kGuidB, {}, ", row: Bow")));
	world.Open();

	const AssetCommandPlan_D whole = world.Plan(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)), false);
	EXPECT_EQ(
		DescribeChoices(whole),
		"/Project/Зброя/Лук.frt ('/Project/Дані/Інші.frt' has no 'Rifle') | /Project/Зброя/Меч.frt");

	const SAssetId gun { IdOf(kGuidA).Guid, 77u };
	(void)world.Run(MakeReplace(IdOf(kGuidB, "row:Rifle"), gun));
	EXPECT_TRUE(world.Read("Зброя/Лук.frt").Contains("row: Gun, id: $000000000000004d"))
		<< world.Read("Зброя/Лук.frt").CStr();
	(void)world.Run(MakeReplace(IdOf(kGuidD, "material:Дерево"), IdOf(kGuidD, "material:Залізо")));
	EXPECT_EQ(
		world.EdgesOf("Зброя/Лук.frt"),
		"Ammo: /Project/Дані/Інші.frt#Gun | Look: /Project/Арт/Щит.gltf#material:Залізо");
	(void)world.Run(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)));
	EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Ammo: /Project/Дані/Інші.frt#Bow");
}

// The rows of its own table say it too, and lose it otherwise when it goes.
TEST(ReplaceReferencesTest, ARowThatItsOwnTableNamesIsReplacedThereToo)
{
	ReferenceWorld_T world("Своя таблиця");
	const FString toOld = RefTo(kGuidB, {}, ", row: Bow");
	world.WriteTable(
		"Дані/Набої.frt", kGuidB,
		FString::Format("  Bow: {{}}\n  Rifle: {{ Next: {} }}\n  Gun: {{}}\n  Sling: {{ Next: {} }}\n", toOld, toOld));
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Ammo: {}\n", toOld));
	world.Open();
	(void)world.Run(MakeReplace(IdOf(kGuidB, "row:Bow"), IdOf(kGuidB, "row:Gun")));
	EXPECT_EQ(
		world.EdgesOf("Дані/Набої.frt"),
		"Rows.Rifle.Next: /Project/Дані/Набої.frt#Gun | Rows.Sling.Next: /Project/Дані/Набої.frt#Gun");
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Ammo: /Project/Дані/Набої.frt#Gun");
	EXPECT_EQ(
		DescribeChoices(world.Plan(MakeReplace(IdOf(kGuidB, "row:Gun"), IdOf(kGuidB, "row:Rifle")), false)),
		"/Project/Дані/Набої.frt (it is what takes the place, and cannot refer to itself) | /Project/Зброя/Лук.frt");
}

// A model says in its meta which file its material is: that is a referrer like any other, and the model is not written.
TEST(ReplaceReferencesTest, AModelsMetaIsRewrittenAndNotTheModel)
{
	ReferenceWorld_T world("Мета");
	world.Write("Арт/Дуб.frt", "$type: frt.Material\n$version: 4\n", kGuidB);
	world.Write("Арт/Сосна.frt", "$type: frt.Material\n$version: 4\n", kGuidA);
	world.WriteModel(
		"Арт/Щит.gltf", kGuidD, { "Дерево" },
		FString::Format("SubAssets:\n  Remap:\n    \"material:Дерево\": {}\n", RefTo(kGuidB, "/Project/Арт/Дуб.frt")));
	world.Open();
	const Files_T before = world.Capture();
	(void)world.Run(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)));
	EXPECT_EQ(world.ChangesSince(before), "changed Арт/Щит.gltf.meta");
	EXPECT_TRUE(world.Read("Арт/Щит.gltf.meta")
		.Contains(FString::Format("\"material:Дерево\": {}\n", RefTo(kGuidA, "/Project/Арт/Сосна.frt"))))
		<< world.Read("Арт/Щит.gltf.meta").CStr();
	world.Undo();
	EXPECT_EQ(world.ChangesSince(before), "");
}

TEST(ReplaceReferencesTest, WhatWouldNotFitOrWouldNeedItselfIsNamedAtItsReferrer)
{
	ReferenceWorld_T world("Не те");
	WritePictures(world);
	world.WriteGun("Зброя/Пара.frt", kGuidF, FString::Format("Needs: {}\nNext: {}\n", RefTo(kGuidC), RefTo(kGuidC)));
	world.WriteGun("Зброя/Ціль.frt", kOlderGuid, FString::Format("Needs: {}\n", RefTo(kGuidF)));
	world.Open();
	const AssetCommandPlan_D type = world.Plan(MakeReplace(IdOf(kGuidB), IdOf(kGuidF)), false);
	ASSERT_FALSE(type.Choices.empty());
	EXPECT_EQ(type.Choices.front().Refusal, "it wants a Texture, and '/Project/Зброя/Пара.frt' is a Gun");
	EXPECT_EQ(
		DescribeChoices(world.Plan(MakeReplace(IdOf(kGuidC), IdOf(kOlderGuid)), false)),
		"/Project/Зброя/Пара.frt ('/Project/Зброя/Ціль.frt' needs it: the two would need each other)");
	EXPECT_EQ(
		DescribeChoices(world.Plan(MakeReplace(IdOf(kGuidC), IdOf(kGuidF)), false)),
		"/Project/Зброя/Пара.frt (it is what takes the place, and cannot refer to itself)");
	EXPECT_EQ(
		RefusalOf(world, MakeReplace(IdOf(kGuidB), IdOf(kGuidB))),
		"'/Project/Арт/Стара.png' cannot take its own place");
}


// The gun got another reference after the registry read it, and nobody has looked yet whether that one finds its part in the
// one that takes the place.
TEST(ReplaceReferencesTest, AReferenceThatIsNewInTheFileIsLookedAtToo)
{
	ReferenceWorld_T world("Нове посилання");
	world.WriteTable("Дані/Набої.frt", kGuidB, "  Bow: {}\n  Rifle: {}\n");
	world.WriteTable("Дані/Інші.frt", kGuidA, "  Bow: {}\n");
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Ammo: {}\n", RefTo(kGuidB, {}, ", row: Bow")));
	world.Open();
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Ammo: {}\n", RefTo(kGuidB, {}, ", row: Rifle")));
	const Files_T before = world.Capture();
	EXPECT_EQ(
		DescribeChoices(world.Plan(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)), false)),
		"/Project/Зброя/Лук.frt (it has changed since it was read: try again)");
	EXPECT_EQ(world.ChangesSince(before), "");
	world.Scan();
	EXPECT_EQ(
		DescribeChoices(world.Plan(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)), false)),
		"/Project/Зброя/Лук.frt ('/Project/Дані/Інші.frt' has no 'Rifle')");
}

// "Б" was "А" and "В" was "Б", so that the id which belongs to the label "Б" is the other's: only the first label, or the
// id itself, says which is meant.
TEST(ReplaceReferencesTest, APartWhoseLabelMeansAnotherOneIsSaidByItsId)
{
	ReferenceWorld_T world("Чужа назва");
	world.WriteModel(
		"Арт/Щит.gltf", kGuidA, { "Б", "В" },
		"SubAssets:\n  Renamed:\n    \"material:Б\": \"material:А\"\n    \"material:В\": \"material:Б\"\n");
	world.WriteModel("Арт/Старий.gltf", kGuidB, { "Дуб" });
	world.WriteGun(
		"Зброя/Лук.frt", kGuidC, FString::Format("Look: {}\n", RefTo(kGuidB, {}, ", sub: \"material:Дуб\"")));
	world.Open();
	ASSERT_EQ(world.Where(IdOf(kGuidA, "material:А")), "/Project/Арт/Щит.gltf#material:Б");
	ASSERT_EQ(world.Where(IdOf(kGuidA, "material:Б")), "/Project/Арт/Щит.gltf#material:В");
	(void)world.Run(MakeReplace(IdOf(kGuidB, "material:Дуб"), IdOf(kGuidA, "material:А")));
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Look: /Project/Арт/Щит.gltf#material:Б")
		<< world.Read("Зброя/Лук.frt").CStr();
	world.Undo();
	(void)world.Run(MakeReplace(IdOf(kGuidB, "material:Дуб"), IdOf(kGuidA, "material:Б")));
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Look: /Project/Арт/Щит.gltf#material:В (old)")
		<< world.Read("Зброя/Лук.frt").CStr();

	for (const FStringView label : { "material:А", "material:Б" })
	{
		const std::optional<SRecordId> part = world.View().Find(IdOf(kGuidA, label));
		ASSERT_TRUE(part.has_value());
		const FString copied = MakeReferenceText(world.View(), *part);
		EXPECT_EQ(FindByReferenceText(world.View(), copied), part) << copied.CStr();
	}
}


// ---------------- Refresh references ----------------


TEST(RefreshReferencesTest, WhatSaysAFormerGuidPathOrKeySaysTodaysAndASecondRunChangesNothing)
{
	ReferenceWorld_T world("Свіжі");
	WriteStale(world);
	world.Open();
	const Files_T before = world.Capture();
	(void)world.Run(MakeRefresh());
	EXPECT_EQ(
		world.Read("Зброя/Лук.frt"),
		FString::Format(
			"$type: RefPlan.Gun\nIcon: {}\nAmmo: {}\nMore:\n  - {}\n", RefTo(kGuidA, "/Project/Арт/Нова.png"),
			RefTo(kGuidB, {}, FString::Format(", row: Crossbow, id: ${:016x}", MakeRowId("Bow"))),
			RefTo(kGuidA, "/Project/Арт/Нова.png")));
	EXPECT_EQ(world.Read("Окремо/Меч.frt"), FString::Format("$type: RefPlan.Gun\nIcon: {}\n", RefTo(kGuidA)));
	EXPECT_EQ(world.CountProblems(Ref006), 0u);
	const Files_T after = world.Capture();
	uint32 changed = 0u;
	for (const auto& [path, bytes] : before)
	{
		changed += after.at(path) != bytes ? 1u : 0u;
	}
	EXPECT_EQ(changed, 2u);

	EXPECT_TRUE(world.Plan(MakeRefresh()).Op.Steps.empty()) << "a second run changes nothing";
	world.Undo();
	EXPECT_EQ(world.ChangesSince(before), "");
}

// The registry keeps one hint of each GUID, that of the file it read first. Fails when that one is taken for every file's.
TEST(RefreshReferencesTest, EachFileIsReadForItsOwnHint)
{
	for (const bool bHintsOnly : { false, true })
	{
		SCOPED_TRACE(bHintsOnly);
		ReferenceWorld_T world("Підказки");
		world.WritePng("Арт/Нова.png", kGuidA, 90u);
		const FStringView hints[] = { "", "/Project/Арт/Нова.png", "/Project/Арт/Давня.png", "/Project/Арт/Стара.png" };
		const FStringView guids[] = { kGuidB, kGuidC, kGuidD, kGuidE };
		for (uint32 gun = 0u; gun < 4u; ++gun)
		{
			world.WriteGun(
				FString::Format("Зброя/{}.frt", gun), guids[gun],
				FString::Format("Icon: {}\n", RefTo(kGuidA, hints[gun])));
			world.WriteGun(
				FString::Format("Зброя/{}.frt", 7u - gun), SGuid::NewRandom().ToString(),
				FString::Format("Icon: {}\n", RefTo(kGuidA, hints[gun])));
		}
		world.Open();
		SAssetCommand command = MakeRefresh();
		command.Options.bHintsOnly = bHintsOnly;
		EXPECT_EQ(world.Plan(command).Op.Steps.size(), 4u);
		(void)world.Run(command);
		for (uint32 gun = 0u; gun < 8u; ++gun)
		{
			const FStringView hint = hints[std::min(gun, 7u - gun)];
			EXPECT_EQ(
				world.Read(FString::Format("Зброя/{}.frt", gun)),
				FString::Format(
					"$type: RefPlan.Gun\nIcon: {}\n", RefTo(kGuidA, hint.IsEmpty() ? hint : "/Project/Арт/Нова.png")));
		}
		EXPECT_TRUE(world.Plan(command).Op.Steps.empty());
	}
}

TEST(RefreshReferencesTest, TheHintsAloneLeaveEveryGuidAndKeyAsItIs)
{
	ReferenceWorld_T world("Підказки");
	WriteStale(world);
	world.Open();
	(void)world.Run(MakeRefresh("/Project", true));
	EXPECT_EQ(
		world.Read("Зброя/Лук.frt"),
		FString::Format(
			"$type: RefPlan.Gun\nIcon: {}\nAmmo: {}\nMore:\n  - {}\n", RefTo(kOldGuid, "/Project/Арт/Нова.png"),
			RefTo(kGuidB, {}, ", row: Bow"), RefTo(kGuidA, "/Project/Арт/Нова.png")));
	EXPECT_TRUE(world.Read("Окремо/Меч.frt").Contains(kOldGuid));
}

// A folder's refresh is about what its files refer to; an asset's also about whoever refers to it.
TEST(RefreshReferencesTest, OnlyTheFilesOfTheCommandAndWhatRefersToThemAreLookedAt)
{
	ReferenceWorld_T world("Обсяг");
	WriteStale(world);
	world.WriteGun("Окремо/Текст.frt", kGuidF, "Icon: /Project/Арт/Інша.png\n");
	world.WriteMeta(
		"Арт/Нова.png", kGuidA,
		FString::Format("Aliases:\n  - {}\nFormerPaths:\n  - /Project/Арт/Інша.png\n", kOldGuid));
	world.Open();
	const auto files = [&world] (const SAssetCommand& Command)
	{
		std::vector<FString> paths;
		for (const SAssetOpStep& step : world.Plan(Command).Op.Steps)
		{
			paths.push_back(step.Path);
		}
		return Join(paths);
	};
	EXPECT_EQ(files(MakeRefresh("/Project/Окремо")), "/Project/Окремо/Меч.frt");
	EXPECT_EQ(files(MakeRefresh("/Project/Дані/Набої.frt")), "/Project/Зброя/Лук.frt");
	EXPECT_EQ(
		files(MakeCommand(AssetCommandKind_E::RefreshReferences, { MakeItem(IdOf(kGuidA)) })),
		"/Project/Зброя/Лук.frt | /Project/Окремо/Меч.frt");
	EXPECT_EQ(
		Join(world.Plan(MakeRefresh("/Project/Окремо")).Notes),
		"By an old path or name, which only whoever wrote it can change: '/Project/Окремо/Текст.frt'.");
	EXPECT_EQ(RefusalOf(world, MakeRefresh("/Project/Немає")), "'/Project/Немає' is not there any more");
}

TEST(RefreshReferencesTest, AFileOfANewerEngineAndOneWithCommentsAreNamed)
{
	ReferenceWorld_T world("Коментар");
	WriteStale(world);
	world.Open();
	world.Tree.WriteProjectContent(
		"Окремо/Меч.frt", FString::Format("$type: RefPlan.Gun\n# чому\nIcon: {}\n", RefTo(kOldGuid)));
	world.Tree.WriteProjectContent(
		"Зброя/Лук.frt", FString::Format("$type: RefPlan.Gun\n$version: 9\nIcon: {}\n", RefTo(kOldGuid)));
	world.Scan();
	const AssetCommandPlan_D plan = world.Plan(MakeRefresh());
	ASSERT_EQ(plan.Op.Steps.size(), 1u);
	const FString notes = Join(plan.Notes);
	EXPECT_TRUE(notes.Contains("'/Project/Зброя/Лук.frt' stays as it is: a newer engine wrote it")) << notes.CStr();
	EXPECT_TRUE(notes.Contains("The # comments go in '/Project/Окремо/Меч.frt'")) << notes.CStr();
}

TEST(RefreshReferencesTest, AFileThatNoOperationCanHoldIsNamedAndTheOthersArePlanned)
{
	ReferenceWorld_T world("Завеликий");
	WriteStale(world);
	FString note;
	for (uint32 part = 0u; part < 1u << 20u; ++part)
	{
		note += "0123456789abcdef";
	}
	world.WriteGun(
		"Зброя/Великий.frt", SGuid::NewRandom().ToString(),
		FString::Format("$note: {}\nIcon: {}\n", note, RefTo(kOldGuid)));
	world.Open();
	const AssetCommandPlan_D plan = world.Plan(MakeRefresh());
	EXPECT_EQ(plan.Op.Steps.size(), 2u);
	EXPECT_TRUE(Join(plan.Notes).Contains("'/Project/Зброя/Великий.frt' is too large for an operation"))
		<< Join(plan.Notes).CStr();
}


// The engine's content and both templates', where they lie: planned, never written.
TEST(RefreshReferencesTest, NothingInThisRepositorySaysAnOldNamePathOrGuid)
{
	const test::CScopedTestTypes types(
		{ test::TypeDescOf<SBlankSceneData>(), test::TypeDescOf<SBlankShapeRow>() }, "Blank");
	for (const FStringView name : { "Demo", "Blank" })
	{
		SCOPED_TRACE(FString(name).CStr());
		SMountRoots roots;
		roots.EngineDir = paths::GetEngineDir();
		roots.EngineContentDir = roots.EngineDir / "Core" / "Content";
		roots.EngineConfigDir = roots.EngineDir / "Core" / "Config";
		roots.ProjectDir = roots.EngineDir / "Templates" / name.ToPath();
		jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 4u, .Name = "Repository References" });
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(CMountTable::Resolve(roots, nullptr));
		desc.Pool = &pool;
		desc.bLoadSnapshots = false;
		CAssetRegistry registry(desc);
		registry.Start();
		ASSERT_TRUE(registry.WaitForInitialScan(120.0));
		uint32 references = 0u;
		registry.Live().ForEachRecord([&] (SRecordId Record)
		{
			registry.Live().ForEachDependency(
				Record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView&) { ++references; });
		});
		EXPECT_GT(references, name == "Demo" ? 100u : 2u);
		for (const SMount& mount : desc.Mounts->GetMounts())
		{
			const CAssetWriter writer(SAssetWriterDesc { desc.Mounts.get(), mount.OwnerRoot });
			PlanContext_H context;
			context.View = &registry.Live();
			context.Mounts = desc.Mounts.get();
			context.Rules = &registry.GetRules();
			context.Writer = &writer;
			AssetCommandPlan_D plan;
			EXPECT_TRUE(PlanRefreshReferences(context, MakeRefresh(FString::Format("/{}", mount.Name)), plan))
				<< DescribeRefusals(plan).CStr();
			EXPECT_TRUE(plan.Op.Steps.empty()) << (plan.Op.Steps.empty() ? "" : plan.Op.Steps.front().Path.CStr());
			EXPECT_EQ(Join(plan.Notes), "") << mount.Name.CStr();
		}
		registry.ShutDown();
	}
}


// Refreshing gives every reference of a GUID the one of today, so a file that has changed waits as well.
TEST(RefreshReferencesTest, AFileThatHasChangedSinceItWasReadStaysAsItIs)
{
	ReferenceWorld_T world("Свіже");
	world.WritePng("Арт/Нова.png", kGuidA, 90u, FString::Format("Aliases:\n  - {}\n", kOldGuid));
	const FString icon = FString::Format("Icon: {}\n", RefTo(kOldGuid));
	world.WriteGun("Зброя/Лук.frt", kGuidC, icon);
	world.Open();
	EXPECT_EQ(world.Plan(MakeRefresh()).Op.Steps.size(), 1u);
	world.WriteGun("Зброя/Лук.frt", kGuidC, icon + "# later\n");
	const AssetCommandPlan_D plan = world.Plan(MakeRefresh());
	EXPECT_TRUE(plan.Op.Steps.empty());
	EXPECT_EQ(
		Join(plan.Notes), "'/Project/Зброя/Лук.frt' stays as it is: it has changed since it was read: try again.");
}


// ---------------- Prune aliases ----------------

TEST(PruneAliasesTest, OnlyWhatNothingSaysAnyMoreGoes)
{
	ReferenceWorld_T world("Старі");
	world.WritePng(
		"Арт/Нова.png", kGuidA, 90u,
		FString::Format("Aliases:\n  - {}\n  - {}\n  - {}\n  - {}\n", kGuidB, kGuidC, kOldGuid, kOlderGuid));
	world.WriteGun("Зброя/Лук.frt", kGuidD, FString::Format("Icon: {}\n", RefTo(kGuidB)));
	// Nobody can read this one: it may mean the asset all the same, however it writes the GUID.
	world.Write(
		"Зброя/Зламаний.frt", "$type: RefPlan.Gun\nIcon: { $asset: 0A000000-0000-4000-8000-000000000007\n  : [\n",
		kGuidE);
	world.WriteCode("Гра.cpp", FString::Format("FRT_ASSET(\"{}\", \"/Project/Арт/Нова.png\")", kGuidC));
	world.Open();
	const Files_T before = world.Capture();

	const AssetCommandPlan_D plan = world.Plan(MakePrune(kGuidA));
	EXPECT_EQ(plan.Notes.size(), 3u) << Join(plan.Notes).CStr();
	(void)world.Run(MakePrune(kGuidA));
	const std::vector<SGuid> left = world.ReadMeta("Арт/Нова.png").Aliases;
	EXPECT_EQ(left, (std::vector { IdOf(kGuidB).Guid, IdOf(kGuidC).Guid, IdOf(kOldGuid).Guid }));
	EXPECT_EQ(world.Where(IdOf(kOlderGuid)), "nothing");
	EXPECT_EQ(
		RefusalOf(world, MakePrune(kGuidA, kGuidB)),
		"b0000000000040008000000000000002 is still needed: '/Project/Зброя/Лук.frt' has it");
	EXPECT_FALSE(platform::Stat(world.GetLedger()).has_value()) << "the switch is off";
	world.Undo();
	EXPECT_EQ(world.ChangesSince(before), "");

	world.StartCommands(false);
	EXPECT_EQ(
		RefusalOf(world, MakePrune(kGuidA)), "the source code has not been read yet: it may still name what would go");
}


// Another program holds a file that the registry could not read either: it may say the GUID, so the GUID stays.
TEST(PruneAliasesTest, AFileThatNobodyCanReadNowMaySayTheOldGuid)
{
	ReferenceWorld_T world("Зайнятий");
	world.WritePng("Арт/Нова.png", kGuidA, 90u, FString::Format("Aliases:\n  - {}\n", kOldGuid));
	world.Write("Зброя/Зламаний.frt", "$type: RefPlan.Gun\nIcon: [\n", kGuidE);
	world.Open();
	const SAssetCommand all = MakePrune(kGuidA);
	EXPECT_EQ(world.Plan(all).Op.Steps.size(), 1u) << "it does not say it";
	const Files_T before = world.Capture();
	{
		int held = -1;
		const std::filesystem::path broken = world.Abs("Зброя/Зламаний.frt");
		ASSERT_TRUE(test::WaitUntil([&]
		{
			return _wsopen_s(&held, broken.c_str(), _O_RDONLY | _O_BINARY, _SH_DENYRW, _S_IREAD) == 0;
		})) << "somebody else has it open";
		AssetCommandPlan_D plan;
		const PlanContext_H context = world.MakeContext(world.View(), *world.Repairs().GetWriterOf(ProjectMountId));
		EXPECT_TRUE(ReferenceWorld_T::RunPlanner(context, all, plan));
		EXPECT_TRUE(plan.Op.Steps.empty());
		EXPECT_EQ(
			Join(plan.Notes),
			"0a000000000040008000000000000007 stays in '/Project/Арт/Нова.png.meta': '/Project/Зброя/Зламаний.frt' cannot be "
			"read, and may have it.");
		AssetCommandPlan_D one;
		EXPECT_FALSE(ReferenceWorld_T::RunPlanner(context, MakePrune(kGuidA, kOldGuid), one));
		EXPECT_EQ(
			DescribeRefusals(one),
			"0a000000000040008000000000000007 may still be needed: '/Project/Зброя/Зламаний.frt' cannot be read");
		_close(held);
	}
	EXPECT_EQ(world.ChangesSince(before), "");
}

// NAME003: several assets had the name, or another one has it now. The fix takes it out of the meta of one of them.
TEST(PruneAliasesTest, AFormerNameGoesUnlessSomebodyFindsTheAssetByIt)
{
	ReferenceWorld_T world("Колишня назва");
	world.WriteGun("Зброя/Лук.frt", kGuidA, {}, "FormerNames:\n  - Дуга\n  - Меч\n  - Самостріл\n");
	world.WriteGun("Зброя/Спис.frt", kGuidB, {}, "FormerNames:\n  - Дуга\n");
	world.WriteGun("Зброя/Меч.frt", kGuidC, "Next: \"PlanGun:Дуга\"\n");
	world.WriteGun("Зброя/Сокира.frt", kGuidD, "Next: \"PlanGun:Самостріл\"\nNeeds: \"PlanGun:Меч\"\n");
	world.Open();
	ASSERT_EQ(world.Where(world.View().FindPrimary("PlanGun", "Дуга")), "nothing");
	const Files_T before = world.Capture();
	(void)world.Run(MakePrune(kGuidA, "Дуга"));
	EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Next: /Project/Зброя/Спис.frt (old)") << "one is left, and it is found";
	(void)world.Run(MakePrune(kGuidA, "Меч"));
	EXPECT_EQ(Join(world.ReadMeta("Зброя/Лук.frt").FormerNames), "Самостріл");
	EXPECT_EQ(
		RefusalOf(world, MakePrune(kGuidA, "Самостріл")),
		"'Самостріл' is still needed: '/Project/Зброя/Сокира.frt' finds '/Project/Зброя/Лук.frt' by it");
	EXPECT_EQ(
		RefusalOf(world, MakePrune(kGuidA, "Лук")), "'Лук' is no alias and no former name of '/Project/Зброя/Лук.frt'");
	world.Undo();
	world.Undo();
	EXPECT_EQ(world.ChangesSince(before), "");
}

// An edit that is not saved may say the old GUID, and only its file is looked at.
TEST(PruneAliasesTest, WhatIsNotSavedIsToBeSavedFirst)
{
	ReferenceWorld_T world("Правка");
	world.WritePng("Арт/Нова.png", kGuidA, 90u, FString::Format("Aliases:\n  - {}\n", kOldGuid));
	world.WriteGun("Зброя/Лук.frt", kGuidD, {});
	world.Open();
	world.Edit("Зброя/Лук.frt", "Next", RefTo(kGuidD));
	EXPECT_EQ(Join(world.Plan(MakePrune(kGuidA)).DirtyDocuments), "/Project/Зброя/Лук.frt");
	world.WriteMeta("Арт/Нова.png", kGuidA);
	EXPECT_TRUE(world.Plan(MakePrune(kGuidA)).DirtyDocuments.empty()) << "nothing goes";
}

// The operation is planned right after the save, and the registry may not have read the file yet.
TEST(PruneAliasesTest, WhatWasSavedAMomentAgoIsReadAgain)
{
	ReferenceWorld_T world("Збережене");
	world.WritePng("Арт/Нова.png", kGuidA, 90u, FString::Format("Aliases:\n  - {}\n", kOldGuid));
	world.WriteGun("Зброя/Лук.frt", kGuidD, {});
	world.Open();
	EXPECT_EQ(world.Plan(MakePrune(kGuidA)).Op.Steps.size(), 1u) << "nobody says it";
	world.WriteGun("Зброя/Лук.frt", kGuidD, FString::Format("Icon: {}\n", RefTo(kOldGuid)));
	const AssetCommandPlan_D plan = world.Plan(MakePrune(kGuidA));
	EXPECT_TRUE(plan.Op.Steps.empty());
	EXPECT_EQ(
		Join(plan.Notes),
		"0a000000000040008000000000000007 stays in '/Project/Арт/Нова.png.meta': '/Project/Зброя/Лук.frt' still has it.");
}


// A file that says the name, and that the registry could not read or has not read yet, may find the asset by it.
TEST(PruneAliasesTest, AFileThatIsNotReadMaySayTheFormerNameOrTheGuid)
{
	const FString name = "Next: \"plangun:САМОСТРІЛ\"\n";
	struct Text_D
	{
		const char* File;
		FString Before;   // empty: the file is as it is from the first
		FString Text;
	};
	const Text_D texts[] = {
		{ "Зброя/Зламаний.frt", {}, FString::Format("$type: RefPlan.Gun\n{}  : [\n", name) },
		{ "Дані/Зламана.csv", {}, FString::Format("Name,Damage\n\"PlanGun:Самостріл {},3\n", kOldGuid) },
		{ "Зброя/Щойно.frt", "$type: RefPlan.Gun\n", FString::Format("$type: RefPlan.Gun\n{}", name) }
	};
	for (const Text_D& text : texts)
	{
		SCOPED_TRACE(text.File);
		ReferenceWorld_T world("Назва у файлі");
		world.WriteGun(
			"Зброя/Лук.frt", kGuidA, {}, FString::Format("Aliases:\n  - {}\nFormerNames:\n  - Самостріл\n", kOldGuid));
		const bool bTable = FStringView(text.File).EndsWith(".csv");
		const FStringView rest = bTable ? "Settings:\n  RowType: RefPlan.AmmoRow\n" : "";
		world.Write(text.File, text.Before.IsEmpty() ? text.Text : text.Before, kGuidE, rest);
		world.Open();
		world.Write(text.File, text.Text);
		EXPECT_EQ(
			RefusalOf(world, MakePrune(kGuidA, "Самостріл")),
			FString::Format("'Самостріл' may still be needed: '/Project/{}' has it", text.File));
		if (bTable)
		{
			EXPECT_EQ(
				RefusalOf(world, MakePrune(kGuidA, kOldGuid)),
				FString::Format("{} is still needed: '/Project/{}' has it", kOldGuid, text.File));
		}
	}
}


// ---------------- With the id ledger ----------------


TEST(IdLedgerCommandsTest, EachCommandLeavesItsLineAndNoUndoTakesItAway)
{
	ReferenceWorld_T world("Книга");
	WritePictures(world);
	world.WriteCsv("Дані/Ціни.csv", kGuidF, "Name,Damage\nCrossbow,3\n");
	world.WriteGun("Зброя/Ціна.frt", kOlderGuid, FString::Format("Ammo: {}\n", RefTo(kGuidF, {}, ", row: Bow")));
	world.Open(true);
	world.Settle(60000u);
	const Files_T before = world.Capture();

	(void)world.Run(MakeConsolidate(kGuidB, kGuidA));
	world.Settle(60000u);
	EXPECT_TRUE(HasLine(world, IdOf(kGuidB), IdOf(kGuidA)));
	EXPECT_EQ(world.CountProblems(Meta010), 0u);

	(void)world.Run(MakeConsolidate(kGuidC, kGuidD));
	world.Settle(60000u);
	EXPECT_TRUE(HasLine(world, IdOf(kGuidC), IdOf(kGuidD)));
	EXPECT_TRUE(HasLine(world, {}, IdOf(kGuidD), "PlanGun:Лук")) << "a name is an id of a primary asset";
	EXPECT_EQ(world.CountProblems(Meta010), 0u);

	(void)world.Run(MakeConfirm(kGuidF, "row:Bow", "row:Crossbow"));
	world.Settle(60000u);
	EXPECT_TRUE(HasLine(world, IdOf(kGuidF, "row:Crossbow"), IdOf(kGuidF, "row:Bow")));
	EXPECT_EQ(world.CountProblems(Meta010), 0u);

	world.Undo();
	world.Undo();
	world.Undo();
	world.Settle(60000u);
	EXPECT_EQ(world.ChangesSince(before), "");
	EXPECT_TRUE(HasLine(world, IdOf(kGuidB), IdOf(kGuidA))) << "an undo takes nothing out of the ledger";
	EXPECT_TRUE(HasLine(world, {}, IdOf(kGuidD), "PlanGun:Лук"));
	EXPECT_TRUE(HasLine(world, IdOf(kGuidF, "row:Crossbow"), IdOf(kGuidF, "row:Bow")));
	EXPECT_EQ(world.CountProblems(Meta010), 0u);
}

// The meta loses the GUID only after the ledger has it: with the ledger behind, in the way, and written.
TEST(IdLedgerCommandsTest, APrunedAliasIsInTheLedgerFirstAndWithoutItNothingIsPruned)
{
	ReferenceWorld_T world("Книга2");
	world.WritePng("Арт/Нова.png", kGuidA, 90u, FString::Format("Aliases:\n  - {}\n", kOldGuid));
	test::rules::WriteFile(world.GetLedger(), "FormatVersion: 99\nEntries: []\n");   // a newer engine's
	world.Open(true);
	const Files_T before = world.Capture();
	const AssetCommandOutcome_D refused = world.Run(MakePrune(kGuidA), AssetCommandState_E::Refused);
	ASSERT_EQ(refused.Problems.size(), 1u);
	EXPECT_TRUE(
		refused.Problems.front().Message.StartsWith("the id ledger was not written, and an old id would be lost"))
		<< refused.Problems.front().Message.CStr();
	EXPECT_EQ(world.ChangesSince(before), "");

	std::error_code ec;
	std::filesystem::remove(world.GetLedger(), ec);
	EXPECT_EQ(
		Join(world.Plan(MakePrune(kGuidA)).Notes),
		"The id ledger gets what it lacks first, so that the old ids still lead to these assets.");
	EXPECT_FALSE(platform::Stat(world.GetLedger()).has_value()) << "a plan writes no ledger either";
	(void)world.Run(MakePrune(kGuidA));
	EXPECT_TRUE(HasLine(world, IdOf(kOldGuid), IdOf(kGuidA)));
	EXPECT_TRUE(world.ReadMeta("Арт/Нова.png").Aliases.empty());
	world.Undo();
	EXPECT_TRUE(HasLine(world, IdOf(kOldGuid), IdOf(kGuidA)));
	EXPECT_EQ(world.ChangesSince(before), "");
}


// A name that the ledger alone keeps is the asset's as well: it goes with it into another one, and home again with an undo, for
// the ledger is only ever added to and says nothing of the undo.
TEST(IdLedgerCommandsTest, AFormerNameThatOnlyTheLedgerKeepsIsHandedOn)
{
	ReferenceWorld_T world("Книга3");
	world.WriteGun("Зброя/Лук.frt", kGuidB, {});
	world.WriteGun("Зброя/Арбалет.frt", kGuidA, {});
	test::rules::WriteFile(
		world.GetLedger(),
		FString::Format(
			"FormatVersion: 1\nEntries:\n  - {{ Retired: \"PlanGun:Дуга\", Canonical: {}, Kind: FormerName }}\n",
			kGuidB));
	world.Open(true);
	const auto named = [&world] (FStringView Name) { return world.Where(world.View().FindPrimary("PlanGun", Name)); };
	ASSERT_EQ(named("Дуга"), "/Project/Зброя/Лук.frt");
	(void)world.Run(MakeConsolidate(kGuidB, kGuidA));
	world.Settle(60000u);
	EXPECT_EQ(named("Дуга"), "/Project/Зброя/Арбалет.frt");
	EXPECT_EQ(named("Лук"), "/Project/Зброя/Арбалет.frt");
	world.Undo();
	world.Settle(60000u);
	for (uint32 start = 0u; start < 2u; ++start)
	{
		EXPECT_EQ(named("Дуга"), "/Project/Зброя/Лук.frt") << "home again: " << start;
		world.Close();
		world.Open(true);
	}
}

// The registry has not read yet that the meta has the alias, so the ledger could not be given it either.
TEST(IdLedgerCommandsTest, AnAliasThatTheRegistryHasNotReadYetIsNotPruned)
{
	ReferenceWorld_T world("Щойно");
	world.WritePng("Арт/Нова.png", kGuidA, 90u);
	world.Open(true);
	world.WriteMeta("Арт/Нова.png", kGuidA, FString::Format("Aliases:\n  - {}\n", kOldGuid));
	EXPECT_EQ(
		RefusalOf(world, MakePrune(kGuidA)),
		"'/Project/Арт/Нова.png.meta' has changed and is not read again yet: try again");
	world.Scan();
	(void)world.Run(MakePrune(kGuidA));
	EXPECT_TRUE(HasLine(world, IdOf(kOldGuid), IdOf(kGuidA)));
}

// Likewise the ids that the rows of a table had before, when the table goes.
TEST(IdLedgerCommandsTest, ATableThatTheRegistryHasNotReadAgainYetIsNotReplaced)
{
	ReferenceWorld_T world("Щойно2");
	world.WriteTable("Дані/Набої.frt", kGuidA, "  Pistol: {}\n");
	world.WriteTable("Дані/Інші.frt", kGuidB, "  Pistol: {}\n");
	world.Open(true);
	world.Write(
		"Дані/Набої.frt",
		world.Read("Дані/Набої.frt")
			.Replace("Pistol: {}", FString::Format("Rifle: {{ $id: ${:016x} }}", MakeRowId("Pistol"))));
	EXPECT_EQ(
		RefusalOf(world, MakeConsolidate(kGuidA, kGuidB)),
		"'/Project/Дані/Набої.frt' has changed and is not read again yet: try again");
	world.Scan();
	(void)world.Run(MakeConsolidate(kGuidA, kGuidB));
	EXPECT_TRUE(HasLine(world, IdOf(kGuidA, "row:Rifle"), IdOf(kGuidA, "row:Pistol")));
}

// The ledger has two answers for the old GUID, as after two consolidations of which one was undone. While a meta has the GUID
// its asset is found; without it the ledger would lead to the other one, and so would what leads to the GUID.
TEST(IdLedgerCommandsTest, AnAliasStaysWhereTheLedgerWouldLeadToAnotherAsset)
{
	ReferenceWorld_T world("Книга5");
	world.WritePng("Арт/Нова.png", kGuidA, 90u, FString::Format("Aliases:\n  - {}\n", kOldGuid));
	world.WritePng("Арт/Інша.png", kGuidB, 10u, FString::Format("Aliases:\n  - {}\n", kGuidE));
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Icon: {}\n", RefTo(kOlderGuid)));
	test::rules::WriteFile(
		world.GetLedger(),
		FString::Format(
			"FormatVersion: 1\nEntries:\n"
			"  - {{ Retired: {0}, Canonical: {2}, Kind: Consolidation }}\n"
			"  - {{ Retired: {0}, Canonical: {3}, Kind: Consolidation }}\n"
			"  - {{ Retired: {1}, Canonical: {0}, Kind: Consolidation }}\n"
			"  - {{ Retired: {4}, Canonical: {2}, Kind: Consolidation }}\n"
			"  - {{ Retired: {4}, Canonical: {3}, Kind: Consolidation }}\n",
			kOldGuid, kOlderGuid, kGuidA, kGuidB, kGuidE));
	world.Open(true);
	ASSERT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Icon: /Project/Арт/Нова.png (old)");
	const AssetCommandPlan_D plan = world.Plan(MakePrune(kGuidA));
	EXPECT_TRUE(plan.Op.Steps.empty());
	EXPECT_EQ(
		Join(plan.Notes),
		"0a000000000040008000000000000007 stays in '/Project/Арт/Нова.png.meta': without it the id ledger leads to "
		"'/Project/Арт/Інша.png'.");
	EXPECT_EQ(
		RefusalOf(world, MakePrune(kGuidA, kOldGuid)),
		"0a000000000040008000000000000007 is still needed: without it the id ledger leads to '/Project/Арт/Інша.png'");
	(void)world.Run(MakePrune(kGuidB, kGuidE));
	world.Settle(60000u);
	EXPECT_EQ(world.Where(IdOf(kGuidE)), "/Project/Арт/Інша.png") << "the ledger's last answer is that one";
}

// A name that the metas give to one asset and the ledger to another is that of the first, before and afterwards.
TEST(IdLedgerCommandsTest, ANameGoesOnFindingTheAssetWhoseMetaHasIt)
{
	ReferenceWorld_T world("Книга4");
	world.WriteGun("Зброя/Лук.frt", kGuidB, {}, "FormerNames:\n  - Праща\n  - Спис\n");
	world.WriteGun("Зброя/Арбалет.frt", kGuidA, {});
	world.WriteGun("Зброя/Меч.frt", kGuidC, {}, "FormerNames:\n  - Дуга\n");
	world.WriteGun("Зброя/Ніж.frt", kGuidD, {}, "FormerNames:\n  - Спис\n");
	test::rules::WriteFile(
		world.GetLedger(),
		FString::Format(
			"FormatVersion: 1\nEntries:\n"
			"  - {{ Retired: \"PlanGun:Дуга\", Canonical: {}, Kind: FormerName }}\n"
			"  - {{ Retired: \"PlanGun:Праща\", Canonical: {}, Kind: FormerName }}\n"
			"  - {{ Retired: \"PlanGun:Спис\", Canonical: {}, Kind: FormerName }}\n",
			kGuidB, kGuidC, kGuidC));
	world.Open(true);
	const auto named = [&world] (FStringView Name) { return world.Where(world.View().FindPrimary("PlanGun", Name)); };
	ASSERT_EQ(named("Дуга"), "/Project/Зброя/Меч.frt");
	ASSERT_EQ(named("Праща"), "/Project/Зброя/Лук.frt");
	EXPECT_EQ(
		Join(world.Plan(MakeConsolidate(kGuidB, kGuidA)).Notes),
		"The name 'PlanGun:Спис' is also a former name of '/Project/Зброя/Ніж.frt': it finds none of them until one drops it "
		"(NAME003).");
	(void)world.Run(MakeConsolidate(kGuidB, kGuidA));
	EXPECT_EQ(named("Дуга"), "/Project/Зброя/Меч.frt");
	EXPECT_EQ(named("Праща"), "/Project/Зброя/Арбалет.frt");
	EXPECT_EQ(world.CountProblems(Name003), 2u) << "of the two metas that say it";
}

// The ledger says that the row Pistol of a table that is gone is the row Rifle here, where there is a Pistol as well: whoever
// writes the reference anew writes Rifle.
TEST(IdLedgerCommandsTest, ARowThatTheLedgerLeadsToAnotherOneIsWrittenAsThatOne)
{
	ReferenceWorld_T world("Книга4");
	world.WriteTable("Дані/Набої.frt", kGuidA, "  Pistol: {}\n  Rifle: {}\n");
	world.WriteTable("Дані/Інші.frt", kGuidB, "  Pistol: {}\n  Rifle: {}\n");
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Ammo: {}\n", RefTo(kOldGuid, {}, ", row: Pistol")));
	const auto idOf = [] (FStringView Guid, FStringView Row)
	{
		return FString::Format("{}#{:016x}", Guid, MakeRowId(Row));
	};
	test::rules::WriteFile(
		world.GetLedger(),
		FString::Format(
			"FormatVersion: 1\nEntries:\n  - {{ Retired: {}, Canonical: {}, Kind: Consolidation }}\n"
			"  - {{ Retired: \"{}\", Canonical: \"{}\", Kind: Alias }}\n",
			kOldGuid, kGuidA, idOf(kOldGuid, "Pistol"), idOf(kGuidA, "Rifle")));
	world.Open(true);
	ASSERT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Ammo: /Project/Дані/Набої.frt#Rifle (old)");
	(void)world.Run(MakeRefresh());
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Ammo: /Project/Дані/Набої.frt#Rifle")
		<< world.Read("Зброя/Лук.frt").CStr();
	world.Undo();
	(void)world.Run(MakeReplace(IdOf(kGuidA), IdOf(kGuidB)));
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Ammo: /Project/Дані/Інші.frt#Rifle")
		<< world.Read("Зброя/Лук.frt").CStr();
}


// ---------------- Extract materials ----------------


TEST(ExtractMaterialsTest, AnExtractedMaterialIsWhatTheModelsOwnWasAndASecondExtractionChangesNothing)
{
	ReferenceWorld_T world("Матеріали");
	world.WritePng("Арт/wood.png", kGuidB, 10u);
	world.WriteModel("Арт/Щит.gltf", kGuidA, { "Дерево=wood.png", "Залізо" });
	world.WriteGun(
		"Зброя/Лук.frt", kGuidC, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Дерево\"")));
	world.Open();
	const Files_T before = world.Capture();
	const std::vector<std::vector<uint8>> own = world.ValuesOf("/Project/Арт/Щит.gltf#material:Дерево");
	ASSERT_FALSE(own.empty());

	const AssetCommandPlan_D plan = world.Plan(MakeExtract({ "material:Дерево", "material:Залізо" }));
	EXPECT_EQ(
		DescribeChoices(plan),
		"material:Дерево -> /Project/Арт/Щит_Дерево.frt | material:Залізо -> /Project/Арт/Щит_Залізо.frt");
	(void)world.Run(MakeExtract({ "material:Дерево" }));
	EXPECT_EQ(
		world.Read("Арт/Щит_Дерево.frt"),
		FString::Format(
			"$type: frt.Material\n$version: 4\nbase: {}\n",
			RefTo(kGuidA, "/Project/Арт/Щит.gltf", ", sub: \"material:Дерево\"")));
	const FString guid = world.ReadMeta("Арт/Щит_Дерево.frt").Guid.ToString();
	EXPECT_TRUE(world.Read("Арт/Щит.gltf.meta")
		.Contains(FString::Format("\"material:Дерево\": {}", RefTo(guid, "/Project/Арт/Щит_Дерево.frt"))))
		<< world.Read("Арт/Щит.gltf.meta").CStr();
	EXPECT_EQ(world.ValuesOf("/Project/Арт/Щит_Дерево.frt"), own) << "the picture does not change";
	EXPECT_EQ(world.Build("/Project/Арт/Щит.gltf"), "");

	const AssetCommandPlan_D again = world.Plan(MakeExtract({ "material:Дерево" }));
	EXPECT_EQ(DescribeChoices(again), "material:Дерево -> /Project/Арт/Щит_Дерево.frt (it has a file already)");
	EXPECT_TRUE(again.Op.Steps.empty());
	world.Undo();
	EXPECT_EQ(world.ChangesSince(before), "");
}

TEST(ExtractMaterialsTest, ANewFileTakesNoNameThatIsTakenAndNoPlaceBehindALink)
{
	ReferenceWorld_T world("Імена");
	world.WriteModel("Арт/Щит.gltf", kGuidA, { "a/b", "a:b", "" });
	world.Write("Арт/Щит_a_b.frt", "$type: frt.Material\n$version: 4\n", kGuidB);
	test::rules::MakeDirectories(world.Tree.Tree.Root / "Деінде");
	ASSERT_TRUE(test::discovery::MakeJunction(world.Abs("Лінк"), world.Tree.Tree.Root / "Деінде"));
	world.Open();
	EXPECT_EQ(
		DescribeChoices(world.Plan(MakeExtract({ "material:a/b", "material:a:b", "material:#2" }))),
		"material:a/b -> /Project/Арт/Щит_a_b_1.frt | material:a:b -> /Project/Арт/Щит_a_b_2.frt | "
		"material:#2 -> /Project/Арт/Щит_2.frt");
	const auto refusal = [&world] (FStringView To) { return RefusalOf(world, MakeExtract({ "material:a/b" }, To)); };
	EXPECT_EQ(
		refusal("/Project/Лінк/Новий.frt"),
		"'/Project/Лінк/Новий.frt' cannot be the material's file: '/Project/Лінк' is a link to another place");
	EXPECT_EQ(
		refusal("/Project/Немає/Новий.frt"),
		"'/Project/Немає/Новий.frt' cannot be the material's file: '/Project/Немає' is no folder");
	EXPECT_EQ(
		refusal("/Project/Арт/Щит_a_b.frt"),
		"'/Project/Арт/Щит_a_b.frt' cannot be the material's file: it is there already");
	EXPECT_EQ(
		refusal("/Project/Арт/Новий.txt"),
		"'/Project/Арт/Новий.txt' cannot be the material's file: it is no path of a document that this command writes");
	EXPECT_TRUE(refusal("/Project/Арт/con.frt").Contains("is not a portable name"));
}


// A file that no scan takes would be made and never be there, and the model would lose its material.
TEST(ExtractMaterialsTest, AFileThatTheRulesLeaveOutIsNotMade)
{
	ReferenceWorld_T world("Правила");
	world.WriteModel("Арт/Щит.gltf", kGuidA, { "Дерево" });
	world.Tree.WriteProjectContent("Арт/Assets.yml", "FormatVersion: 1\nScan:\n  Exclude: [ \"*.frt\" ]\n");
	world.Tree.WriteProjectContent("Без/Assets.yml", "FormatVersion: 1\nTypes:\n  Exclude: [ frt.Material ]\n");
	world.Tree.WriteProjectContent("Тихо/Assets.yml", "FormatVersion: 1\nScan:\n  Quiet: [ \"*.frt\" ]\n");
	test::rules::MakeDirectories(world.Abs("Добре"));
	world.Open();
	const FString own = RefusalOf(world, MakeExtract({ "material:Дерево" }));
	EXPECT_TRUE(own.StartsWith("'/Project/Арт/Щит_Дерево.frt' cannot be the material's file: the rules leave it out: "))
		<< own.CStr();
	EXPECT_TRUE(own.Contains("Арт/Assets.yml")) << own.CStr();
	EXPECT_EQ(
		RefusalOf(world, MakeExtract({ "material:Дерево" }, "/Project/Без/Новий.frt")),
		"'/Project/Без/Новий.frt' cannot be the material's file: the rules leave out every Material there");
	(void)world.Run(MakeExtract({ "material:Дерево" }, "/Project/Добре/Новий.frt"));
	EXPECT_EQ(world.Build("/Project/Добре/Новий.frt"), "");
}

// Somebody wrote `Remap` as a list: what they meant by it is not for the command to throw away.
TEST(ExtractMaterialsTest, ARemapThatIsNoMapIsLeftToAPerson)
{
	ReferenceWorld_T world("Не мапа");
	world.WriteModel("Арт/Щит.gltf", kGuidA, { "Дерево" }, "SubAssets:\n  Remap:\n    - \"material:Дерево\"\n");
	world.Open();
	EXPECT_EQ(
		RefusalOf(world, MakeExtract({ "material:Дерево" })),
		"no material of '/Project/Арт/Щит.gltf' can be extracted: 'SubAssets.Remap' in its meta is no map: mend it by hand");
}


TEST(ExtractMaterialsTest, AMaterialWhoseLabelMeansAnotherOneIsBasedOnItself)
{
	ReferenceWorld_T world("Своя основа");
	world.WriteModel(
		"Арт/Щит.gltf", kGuidA, { "Б", "В" },
		"SubAssets:\n  Renamed:\n    \"material:Б\": \"material:А\"\n    \"material:В\": \"material:Б\"\n");
	world.Open();
	const Files_T before = world.Capture();
	(void)world.Run(MakeExtract({ "material:А", "material:Б" }));
	EXPECT_EQ(world.EdgesOf("Арт/Щит_Б.frt"), "base: /Project/Арт/Щит.gltf#material:Б")
		<< world.Read("Арт/Щит_Б.frt").CStr();
	EXPECT_EQ(world.EdgesOf("Арт/Щит_В.frt"), "base: /Project/Арт/Щит.gltf#material:В (old)")
		<< world.Read("Арт/Щит_В.frt").CStr();
	EXPECT_TRUE(world.Read("Арт/Щит.gltf.meta").Contains("\"material:Б\": { $asset"))
		<< world.Read("Арт/Щит.gltf.meta").CStr();
	EXPECT_EQ(world.Build("/Project/Арт/Щит_Б.frt"), "");
	world.Undo();
	EXPECT_EQ(world.ChangesSince(before), "");
}

// The new file would be found by no other platform, or could not be deleted: said before anything is written.
TEST(ExtractMaterialsTest, ANameThatMakesThePathTooLongIsRefused)
{
	ReferenceWorld_T world("Довга назва");
	const FString name = FString::Repeat("Щ", 90u);
	world.WriteModel("Арт/Щит.gltf", kGuidA, { name, "Дуб" });
	world.Open();
	const FString label = FString::Format("material:{}", name);
	const FString refusal = RefusalOf(world, MakeExtract({ label }));
	EXPECT_TRUE(refusal.Contains("UTF-8 bytes long in its mount, over the portable limit of 180")) << refusal.CStr();
	const FString chosen =
		RefusalOf(world, MakeExtract({ "material:Дуб" }, FString::Format("/Project/Арт/{}.frt", name)));
	EXPECT_TRUE(chosen.Contains("UTF-8 bytes long in its mount, over the portable limit of 180")) << chosen.CStr();
	(void)world.Run(MakeExtract({ label }, "/Project/Арт/Коротка.frt"));
}


// ---------------- Confirm rename ----------------

TEST(ConfirmRenameTest, ARenamedMaterialOfAModelIsFoundAgain)
{
	ReferenceWorld_T world("Перейменовано");
	world.WriteModel("Арт/Щит.gltf", kGuidA, { "Дуб", "Залізо" });
	world.WriteGun(
		"Зброя/Лук.frt", kGuidC, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Дерево\"")));
	world.WriteGun(
		"Зброя/Меч.frt", kGuidD, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Залізо\"")));
	world.Open();
	ASSERT_EQ(world.CodesOf("Зброя/Лук.frt"), "REF005");
	const Files_T before = world.Capture();

	const AssetCommandPlan_D open = world.Plan(MakeConfirm(kGuidA), false);
	EXPECT_TRUE(open.Refusals.empty());
	EXPECT_EQ(DescribeChoices(open), "material:Дерево -> material:Дуб [material:Дуб]")
		<< "the iron one is in use, so it is none of the new ones";
	(void)world.Run(MakeConfirm(kGuidA, "material:Дерево", "material:Дуб"));
	EXPECT_EQ(world.CodesOf("Зброя/Лук.frt"), "");
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Look: /Project/Арт/Щит.gltf#material:Дуб");
	EXPECT_EQ(
		RefusalOf(world, MakeConfirm(kGuidA)), "nothing refers to a part of '/Project/Арт/Щит.gltf' that is gone");
	world.Undo();
	EXPECT_EQ(world.ChangesSince(before), "");
	EXPECT_EQ(world.CodesOf("Зброя/Лук.frt"), "REF005");
}

// "material:#0" is a material that has no name in the source, and may get one, or lose it. What the settings make does not.
TEST(ConfirmRenameTest, APartWithoutANameIsLikeAnyOther)
{
	const auto write = [] (const ReferenceWorld_T& World, FStringView Old, FStringView New)
	{
		World.WriteModel("Арт/Щит.gltf", kGuidA, { New });
		World.WritePng("Арт/Стара.png", kGuidB, 10u);
		World.WriteGun(
			"Зброя/Лук.frt", kGuidC,
			FString::Format(
				"Look: {}\nIcon: {}\n", RefTo(kGuidA, {}, FString::Format(", sub: \"{}\"", Old)),
				RefTo(kGuidB, {}, ", sub: \"variant:Мала\"")));
	};
	{
		ReferenceWorld_T world("Отримав назву");
		write(world, "material:#0", "Дуб");
		world.Open();
		EXPECT_EQ(
			DescribeChoices(world.Plan(MakeConfirm(kGuidA), false)), "material:#0 -> material:Дуб [material:Дуб]");
		(void)world.Run(MakeConfirm(kGuidA, "material:#0", "material:Дуб"));
		EXPECT_TRUE(world.EdgesOf("Зброя/Лук.frt").Contains("Look: /Project/Арт/Щит.gltf#material:Дуб"));
		EXPECT_EQ(
			DescribeChoices(world.Plan(MakeConfirm(kGuidB), false)),
			"variant:Мала (the file's settings make it, not its source)");
	}
	ReferenceWorld_T world("Втратив назву");
	write(world, "material:Дуб", "");
	world.Open();
	EXPECT_EQ(DescribeChoices(world.Plan(MakeConfirm(kGuidA), false)), "material:Дуб -> material:#0 [material:#0]");
	(void)world.Run(MakeConfirm(kGuidA, "material:Дуб", "material:#0"));
	EXPECT_TRUE(world.EdgesOf("Зброя/Лук.frt").Contains("Look: /Project/Арт/Щит.gltf#material:#0"));
}

// The meta names a part by the label that it has now: the file that is used for it, and its settings.
TEST(ConfirmRenameTest, WhatTheMetaSaysOfThePartIsSaidOfItsNewName)
{
	for (const bool bSecond : { false, true })
	{
		SCOPED_TRACE(bSecond ? "renamed before" : "the first time");
		const FStringView last = bSecond ? "material:Бук" : "material:Дерево";
		ReferenceWorld_T world("Рядки мети");
		world.Write(
			"Арт/Файл.frt",
			FString::Format(
				"$type: frt.Material\n$version: 4\nbase: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Дерево\"")),
			kGuidB);
		world.WriteModel(
			"Арт/Щит.gltf", kGuidA, { "Дуб", "Залізо" },
			FString::Format(
				"SubAssets:\n{}  Remap:\n    \"{}\": {}\n    \"material:Залізо\": {}\n  Overrides:\n    \"{}\": {{ MaxSize: 64 "
				"}}\n",
				bSecond ? "  Renamed:\n    \"material:Бук\": \"material:Дерево\"\n" : "", last, RefTo(kGuidB),
				RefTo(kGuidB), last));
		world.Open();
		const Files_T before = world.Capture();
		(void)world.Run(MakeConfirm(kGuidA, last, "material:Дуб"));
		const FString meta = world.Read("Арт/Щит.gltf.meta");
		EXPECT_TRUE(meta.Contains(FString::Format("\"material:Дуб\": {}\n", RefTo(kGuidB)))) << meta.CStr();
		EXPECT_TRUE(meta.Contains("  Overrides:\n    \"material:Дуб\":\n      MaxSize: 64\n")) << meta.CStr();
		EXPECT_FALSE(meta.Contains("Бук")) << meta.CStr();
		EXPECT_LT(meta.View().Find("Дуб\": { $asset"), meta.View().Find("Залізо\": { $asset")) << "it keeps its place";
		EXPECT_TRUE(world.EdgesOf("Арт/Щит.gltf").Contains("SubAssets.Remap.material:Дуб: /Project/Арт/Файл.frt"))
			<< world.EdgesOf("Арт/Щит.gltf").CStr();
		EXPECT_EQ(world.Build("/Project/Арт/Щит.gltf"), "");
		world.Undo();
		EXPECT_EQ(world.ChangesSince(before), "");
	}
}

TEST(ConfirmRenameTest, ALineOfARowKeepsItsForm)
{
	ReferenceWorld_T world("Рядок рядка");
	world.WriteCsv(
		"Дані/Ціни.csv", kGuidA, "Name,Damage\nCrossbow,3\n", "SubAssets:\n  Overrides:\n    Bow: { Note: 1 }\n");
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Ammo: {}\n", RefTo(kGuidA, {}, ", row: Bow")));
	world.Open();
	(void)world.Run(MakeConfirm(kGuidA, "row:Bow", "row:Crossbow"));
	const FString meta = world.Read("Дані/Ціни.csv.meta");
	EXPECT_TRUE(meta.Contains("  Overrides:\n    Crossbow:\n      Note: 1\n")) << meta.CStr();
	EXPECT_TRUE(meta.Contains("\"row:Crossbow\": \"row:Bow\"")) << meta.CStr();
}

// Somebody has given the new name a line already: that one is the newer word, and the old one is told of.
TEST(ConfirmRenameTest, ALineThatTheNewNameHasAlreadyStays)
{
	ReferenceWorld_T world("Два рядки");
	world.Write("Арт/Файл.frt", "$type: frt.Material\n$version: 4\n", kGuidB);
	world.Write("Арт/Другий.frt", "$type: frt.Material\n$version: 4\n", kGuidD);
	world.WriteModel(
		"Арт/Щит.gltf", kGuidA, { "Дуб" },
		FString::Format(
			"SubAssets:\n  Remap:\n    \"material:Дерево\": {}\n    \"material:Дуб\": {}\n", RefTo(kGuidB),
			RefTo(kGuidD)));
	world.WriteGun(
		"Зброя/Лук.frt", kGuidC, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Дерево\"")));
	world.Open();
	EXPECT_EQ(
		Join(world.Plan(MakeConfirm(kGuidA, "material:Дерево", "material:Дуб")).Notes),
		"'SubAssets.Remap' in the meta has a line for 'material:Дуб' already: the one for 'material:Дерево' stays as it is, "
		"and does nothing.");
	(void)world.Run(MakeConfirm(kGuidA, "material:Дерево", "material:Дуб"));
	EXPECT_TRUE(world.EdgesOf("Арт/Щит.gltf").Contains("SubAssets.Remap.material:Дуб: /Project/Арт/Другий.frt"));
}

// Oak became beech, which was confirmed, and is oak again: it has its own id, and nothing is left to say.
TEST(ConfirmRenameTest, ARenameThatIsTakenBackLeavesNoLine)
{
	ReferenceWorld_T world("Назад");
	world.WriteModel(
		"Арт/Щит.gltf", kGuidA, { "Дуб", "Клен" }, "SubAssets:\n  Renamed:\n    \"material:Бук\": \"material:Дуб\"\n");
	world.WriteGun(
		"Зброя/Лук.frt", kGuidC, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Дуб\"")));
	world.WriteGun(
		"Зброя/Меч.frt", kGuidD, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Бук\"")));
	world.Open();
	EXPECT_EQ(DescribeChoices(world.Plan(MakeConfirm(kGuidA), false)), "material:Бук -> material:Дуб [material:Дуб]")
		<< "its first name is in use, and by that it is known";
	EXPECT_EQ(
		RefusalOf(world, MakeConfirm(kGuidA, "material:Бук", "material:Клен")),
		"'material:Дуб' is what 'material:Бук' was first, and is in the file again: it can only be that")
		<< "two parts cannot have one id";
	(void)world.Run(MakeConfirm(kGuidA, "material:Бук", "material:Дуб"));
	EXPECT_FALSE(world.Read("Арт/Щит.gltf.meta").Contains("Renamed")) << world.Read("Арт/Щит.gltf.meta").CStr();
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Look: /Project/Арт/Щит.gltf#material:Дуб");
	EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Look: /Project/Арт/Щит.gltf#material:Дуб");
}

TEST(ConfirmRenameTest, ARenamedThatIsNoMapIsLeftToAPerson)
{
	ReferenceWorld_T world("Не мапа2");
	world.WriteModel("Арт/Щит.gltf", kGuidA, { "Дуб" }, "SubAssets:\n  Renamed: \"material:Дуб was Дерево\"\n");
	world.WriteGun(
		"Зброя/Лук.frt", kGuidC, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Дерево\"")));
	world.Open();
	EXPECT_EQ(
		RefusalOf(world, MakeConfirm(kGuidA, "material:Дерево", "material:Дуб")),
		"no rename in '/Project/Арт/Щит.gltf' can be confirmed: 'SubAssets.Renamed' in its meta is no map: mend it by hand");
}

TEST(ConfirmRenameTest, WhereTwoMayBeMeantAPersonSaysWhich)
{
	ReferenceWorld_T world("Два");
	world.WriteModel("Арт/Щит.gltf", kGuidA, { "Дуб", "Сталь" });
	world.WriteGun(
		"Зброя/Лук.frt", kGuidC, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Дерево\"")));
	world.WriteGun(
		"Зброя/Меч.frt", kGuidD, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Залізо\"")));
	world.Open();
	EXPECT_EQ(
		DescribeChoices(world.Plan(MakeConfirm(kGuidA), false)),
		"material:Дерево [material:Дуб | material:Сталь] | material:Залізо [material:Дуб | material:Сталь]");
	(void)world.Run(MakeConfirm(kGuidA), AssetCommandState_E::Refused);
	{
		ReferenceWorld_T one("Один новий");
		one.WriteModel("Арт/Щит.gltf", kGuidA, { "Дуб" });
		one.WriteGun(
			"Зброя/Лук.frt", kGuidC, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Дерево\"")));
		one.WriteGun(
			"Зброя/Меч.frt", kGuidD, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Залізо\"")));
		one.Open();
		EXPECT_EQ(
			DescribeChoices(one.Plan(MakeConfirm(kGuidA), false)),
			"material:Дерево [material:Дуб] | material:Залізо [material:Дуб]")
			<< "one new label cannot be both of the old ones";
	}

	const auto refusal = [&world] (std::vector<std::pair<FStringView, FStringView>> Pairs)
	{
		SAssetCommand command = MakeCommand(AssetCommandKind_E::ConfirmRename, {});
		for (const auto& [old, label] : Pairs)
		{
			command.Items.push_back(MakeItem(IdOf(kGuidA), {}, old, label));
		}
		return RefusalOf(world, command);
	};
	EXPECT_EQ(
		refusal({ { "material:Дерево", "material:Дуб" }, { "material:Залізо", "material:Дуб" } }),
		"'material:Дуб' cannot be the new name of two parts");
	EXPECT_EQ(refusal({ { "material:Дерево", "material:Скло" } }), "'/Project/Арт/Щит.gltf' has no 'material:Скло'");
	EXPECT_EQ(
		refusal({ { "material:Дуб", "material:Сталь" } }),
		"'/Project/Арт/Щит.gltf' still has 'material:Дуб': nothing was renamed");
	EXPECT_EQ(refusal({ { "material:Дерево", "mesh:0" } }), "'/Project/Арт/Щит.gltf' has no 'mesh:0'");
}

TEST(ConfirmRenameTest, AKeyThatWasRenamedInACsvTableResolvesWithRef006)
{
	ReferenceWorld_T world("Ключ");
	world.WriteCsv("Дані/Ціни.csv", kGuidA, "Name,Damage\nCrossbow,3\nRifle,4\n");
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Ammo: {}\n", RefTo(kGuidA, {}, ", row: Bow")));
	world.WriteGun("Зброя/Меч.frt", kGuidD, "Ammo: \"DataTable:Ціни#Bow\"\n");
	world.WriteGun("Зброя/Спис.frt", kGuidE, FString::Format("Ammo: {}\n", RefTo(kGuidA, {}, ", row: Rifle")));
	world.Open();
	ASSERT_EQ(world.CodesOf("Зброя/Лук.frt"), "REF002");
	const AssetCommandPlan_D open = world.Plan(MakeConfirm(kGuidA), false);
	EXPECT_EQ(DescribeChoices(open), "row:Bow -> row:Crossbow [row:Crossbow]");
	ASSERT_EQ(open.Choices.size(), 1u);
	EXPECT_EQ(open.Choices.front().Uses, 2u) << "the one by name as well";

	// A person says a key, and need not know what the meta calls it.
	(void)world.Run(MakeConfirm(kGuidA, "Bow", "Crossbow"));
	EXPECT_TRUE(world.Read("Дані/Ціни.csv.meta").Contains("\"row:Crossbow\": \"row:Bow\""))
		<< world.Read("Дані/Ціни.csv.meta").CStr();
	EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Ammo: /Project/Дані/Ціни.csv#Crossbow (old)");
	EXPECT_EQ(world.CodesOf("Зброя/Меч.frt"), "REF006");
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Ammo: /Project/Дані/Ціни.csv#Crossbow");
}

TEST(ConfirmRenameTest, BeforeTheCodeHasBeenReadItIsSaid)
{
	ReferenceWorld_T world("Код не читано2");
	world.WriteCsv("Дані/Ціни.csv", kGuidA, "Name,Damage\nCrossbow,3\n");
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Ammo: {}\n", RefTo(kGuidA, {}, ", row: Bow")));
	world.Open();
	world.StartCommands(false);
	const AssetCommandPlan_D plan = world.Plan(MakeConfirm(kGuidA), false);
	EXPECT_EQ(DescribeChoices(plan), "row:Bow -> row:Crossbow [row:Crossbow]");
	EXPECT_EQ(Join(plan.Notes), "The source code has not been read yet: what it names is not listed.");
}

// Bow became Crossbow, which was confirmed, and now Crossbow is Arbalest. Whoever says either is to find it.
TEST(ConfirmRenameTest, ASecondRenameKeepsTheFirstIdAndWhoeverSaysTheNameBetweenSaysTheNewOne)
{
	ReferenceWorld_T world("Двічі");
	world.WriteCsv(
		"Дані/Ціни.csv", kGuidA, "Name,Damage\nArbalest,3\n",
		"# ціни\nSubAssets:\n  Renamed:\n    \"row:Crossbow\": \"row:Bow\"\n");
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("# лук\nAmmo: {}\n", RefTo(kGuidA, {}, ", row: Bow")));
	world.WriteGun("Зброя/Меч.frt", kGuidD, FString::Format("# меч\nAmmo: {}\n", RefTo(kGuidA, {}, ", row: Crossbow")));
	world.WriteGun("Зброя/Спис.frt", kGuidE, "Ammo: \"DataTable:Ціни#Crossbow\"\n");
	world.Open();
	const Files_T before = world.Capture();
	const AssetCommandPlan_D open = world.Plan(MakeConfirm(kGuidA), false);
	EXPECT_EQ(DescribeChoices(open), "row:Crossbow -> row:Arbalest [row:Arbalest]");
	EXPECT_EQ(
		Join(open.Notes),
		"These say a name that the part had in between, and have to be changed by hand: '/Project/Зброя/Спис.frt'. | "
		"The # comments go in '/Project/Дані/Ціни.csv.meta', '/Project/Зброя/Меч.frt': a file that the engine writes keeps "
		"none, only what stands under $note.")
		<< "a dialog asks with this plan, and nobody sees the next one";
	const AssetCommandPlan_D plan = world.Plan(MakeConfirm(kGuidA, "row:Crossbow", "row:Arbalest"));
	EXPECT_EQ(Join(plan.Notes), Join(open.Notes));

	(void)world.Run(MakeConfirm(kGuidA, "row:Crossbow", "row:Arbalest"));
	const FString meta = world.Read("Дані/Ціни.csv.meta");
	EXPECT_TRUE(meta.Contains("\"row:Arbalest\": \"row:Bow\"")) << meta.CStr();
	EXPECT_FALSE(meta.Contains("Crossbow")) << meta.CStr();
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Ammo: /Project/Дані/Ціни.csv#Arbalest");
	EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Ammo: /Project/Дані/Ціни.csv#Arbalest");
	world.Undo();
	EXPECT_EQ(world.ChangesSince(before), "");
}

// The dialog that asks for the new name offers to save what the answer writes, since the command would be refused otherwise.
TEST(ConfirmRenameTest, APlanThatWaitsForTheNameSaysWhichReferrerIsNotSaved)
{
	ReferenceWorld_T world("Двічі без збереження");
	world.WriteCsv(
		"Дані/Ціни.csv", kGuidA, "Name,Damage\nArbalest,3\n",
		"SubAssets:\n  Renamed:\n    \"row:Crossbow\": \"row:Bow\"\n");
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Ammo: {}\n", RefTo(kGuidA, {}, ", row: Bow")));
	world.WriteGun("Зброя/Меч.frt", kGuidD, FString::Format("Ammo: {}\n", RefTo(kGuidA, {}, ", row: Crossbow")));
	world.Open();
	world.Edit("Зброя/Лук.frt", "Next", RefTo(kGuidD));
	EXPECT_EQ(Join(world.Plan(MakeConfirm(kGuidA), false).DirtyDocuments), "") << "the answer does not write it";
	world.Edit("Зброя/Меч.frt", "Next", RefTo(kGuidC));
	EXPECT_EQ(Join(world.Plan(MakeConfirm(kGuidA), false).DirtyDocuments), "/Project/Зброя/Меч.frt");
	SAssetCommand command = MakeConfirm(kGuidA, "row:Crossbow", "row:Arbalest");
	EXPECT_EQ(Join(world.Plan(command).DirtyDocuments), "/Project/Зброя/Меч.frt");
	(void)world.Run(command, AssetCommandState_E::Refused);
	command.Options.bSaveDirty = true;
	(void)world.Run(command);
	EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Ammo: /Project/Дані/Ціни.csv#Arbalest | Next: /Project/Зброя/Лук.frt");
	EXPECT_TRUE(world.Documents->Find(IdOf(kGuidC))->IsDirty()) << "the other one is left alone";
}


TEST(ConfirmRenameTest, ASecondRenameOfAMaterialDoesTheSame)
{
	ReferenceWorld_T world("Двічі модель");
	world.WriteModel(
		"Арт/Щит.gltf", kGuidA, { "Сосна" }, "SubAssets:\n  Renamed:\n    \"material:Дуб\": \"material:Дерево\"\n");
	world.WriteGun(
		"Зброя/Лук.frt", kGuidC, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Дерево\"")));
	world.WriteGun(
		"Зброя/Меч.frt", kGuidD, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Дуб\"")));
	world.Open();
	EXPECT_EQ(
		DescribeChoices(world.Plan(MakeConfirm(kGuidA), false)), "material:Дуб -> material:Сосна [material:Сосна]");
	(void)world.Run(MakeConfirm(kGuidA, "material:Дуб", "material:Сосна"));
	EXPECT_TRUE(world.Read("Арт/Щит.gltf.meta").Contains("\"material:Сосна\": \"material:Дерево\""));
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Look: /Project/Арт/Щит.gltf#material:Сосна");
	EXPECT_TRUE(world.EdgesOf("Зброя/Меч.frt").StartsWith("Look: /Project/Арт/Щит.gltf#material:Сосна"))
		<< world.EdgesOf("Зброя/Меч.frt").CStr();
}

// "М" was "Н" once, so the id that belongs to the label "Н" is that of "М", and "Н" has the id that "Л" had.
TEST(ConfirmRenameTest, ANewNameThatMeansAnotherPartIsSaidByItsId)
{
	ReferenceWorld_T world("Двічі чужа");
	world.WriteModel(
		"Арт/Щит.gltf", kGuidA, { "Н", "М" },
		"SubAssets:\n  Renamed:\n    \"material:Л\": \"material:О\"\n    \"material:М\": \"material:Н\"\n");
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Л\"")));
	world.Open();
	(void)world.Run(MakeConfirm(kGuidA, "material:Л", "material:Н"));
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Look: /Project/Арт/Щит.gltf#material:Н")
		<< world.Read("Зброя/Лук.frt").CStr();
}
#endif
