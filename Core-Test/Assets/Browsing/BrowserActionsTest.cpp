// What the Content Browser's menus, keys and drags do (Assets/Browsing/BrowserActions.h). Invariants:
// - an action that is not one for what is selected is not shown, and one that is refused says why;
// - a mount, a part of a file, a row, what is read-only and what a command is at work on are changed by nothing;
// - a part or a row beside its own file is no reason against anything, and the command names the file alone;
// - a name is refused with its reason, and a rename changes nothing but the name;
// - what a drag says is what its command does, and none leaves its owner root or goes into itself;
// - a copied C++ reference is read back by the scan of the source code as what it names.
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>

#include "TestCommon.h"

#include "Assets/Browsing/BrowsingTestWorld.h"

#include "Assets/AssetTypes.h"
#include "Assets/Browsing/BrowserActions.h"
#include "Assets/Browsing/PickerQuery.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/CodeUseScan.h"
#include "Reflect/DataTree.h"

#if FRT_WITH_DEV_TOOLS
using namespace frt;
using namespace frt::assets;
using test::browsing::BrowsingWorld_T;


namespace
{
struct ActionsWorld_T : BrowsingWorld_T
{
	ActionsWorld_T ()
	{
		SRegistryDelta delta;
		registry_test::AddTexture(delta, "/Engine/White.png");
		AddTable(
			delta, "/Project/Data/Prices.csv", test::CScopedTestTypes::Find<test::browsing::AmmoRow_D>(), { "Nut" });
		Store.Commit(std::move(delta));
	}

	[[nodiscard]] BrowserFacts_H Facts () const
	{
		BrowserFacts_H facts { View() };
		facts.FindOwnerRoot = [this] (MountId Mount) -> std::optional<uint32>
		{
			return Mount == EngineMountId && !bOwnsEngine ? std::nullopt : std::optional<uint32>(Mount);
		};
		facts.IsTouched = [this] (const SAssetId& Asset, FStringView MountPath)
		{
			return (Asset.IsValid() && Asset == Touched) || (!TouchedPath.IsEmpty() && MountPath == TouchedPath);
		};
		facts.HasBuild = [this] (const SAssetId& Asset) { return Asset != WithoutBuild; };
		facts.FindBuild = [this] (const SAssetId& Asset)
		{
			return AssetBuild_D { !BuildOf.IsValid() || Asset == BuildOf ? Build : EBuildStatus::Ok };
		};
		facts.IsInspectable = [this] (SRecordId Record)
		{
			SAssetData data;
			return View().GetRecord(Record, data) && data.MountPath.View().EndsWith(".frt");
		};
		return facts;
	}

	[[nodiscard]] SelectionEntry_D At (FStringView Path) const
	{
		return View().FindFolder(Path) ? SelectionEntry_D { {}, FString(Path) } : EntryOf(Path);
	}

	[[nodiscard]] BrowserTargets_D Select (std::initializer_list<const char*> Paths) const
	{
		std::vector<SelectionEntry_D> entries;
		for (const char* const path : Paths)
		{
			entries.push_back(At(path));
		}
		return MakeBrowserTargets(Facts(), entries);
	}

	// "-": it is not shown; empty: it can run; else why not.
	[[nodiscard]] FString Judge (std::initializer_list<const char*> Paths, BrowserAction_E Action) const
	{
		const BrowserVerdict_D verdict = JudgeBrowserAction(Facts(), Select(Paths), Action);
		return verdict.bShown ? verdict.Refusal : FString("-");
	}

	[[nodiscard]] std::optional<SAssetCommand> Make (
		std::initializer_list<const char*> Paths,
		BrowserAction_E Action) const
	{
		return MakeBrowserCommand(Facts(), Select(Paths), Action);
	}

	// What a drop says: the text, or "no: " and the refusal.
	[[nodiscard]] FString Drop (std::initializer_list<const char*> Paths, FStringView Folder, bool bDuplicate = false)
	{
		std::vector<SelectionEntry_D> entries;
		for (const char* const path : Paths)
		{
			entries.push_back(At(path));
		}
		BrowserDrop_D drop = JudgeBrowserDrop(Facts(), entries, Folder, bDuplicate);
		EXPECT_NE(drop.Command.has_value(), !drop.Refusal.IsEmpty());
		Dropped = std::move(drop.Command);
		return drop.Refusal.IsEmpty() ? drop.Text : FString::Format("no: {}", drop.Refusal);
	}

	bool bOwnsEngine = false;
	SAssetId Touched;
	FString TouchedPath;
	EBuildStatus Build = EBuildStatus::Ok;
	SAssetId BuildOf;   // of which alone Build is; not valid: of all
	SAssetId WithoutBuild;
	std::optional<SAssetCommand> Dropped;
};


constexpr const char* kTexture = "/Project/Images/Rock2.png";
constexpr const char* kModel = "/Project/Models/Crate.gltf";
constexpr const char* kSkin = "/Project/Models/Crate.gltf#material:Skin";
constexpr const char* kTable = "/Project/Data/Weapons.frt";
constexpr const char* kRow = "/Project/Data/Weapons.frt#Axe";
constexpr const char* kCsv = "/Project/Data/Prices.csv";
constexpr const char* kMaterial = "/Project/Models/Old/M_Rust.frt";
constexpr const char* kFolder = "/Project/Models";
constexpr const char* kEngineTexture = "/Engine/White.png";
}


TEST(BrowserActionsTest, WhatIsNotForASelectionIsNotShown)
{
	FRT_TEST_MEMORY_POOL();
	ActionsWorld_T world;
	world.Build = EBuildStatus::Failed;
	using enum BrowserAction_E;
	const auto shown = [&] (std::initializer_list<const char*> Paths)
	{
		FString names;
		for (uint32 i = 0u; i < static_cast<uint32>(Count); ++i)
		{
			const auto action = static_cast<BrowserAction_E>(i);
			if (JudgeBrowserAction(world.Facts(), world.Select(Paths), action).bShown)
			{
				names.Append(names.IsEmpty() ? "" : " ").Append(enum_::ToString(action));
			}
		}
		return names;
	};
	EXPECT_EQ(
		shown({ kFolder }),
		"Open Create Import NewFolder Rename Duplicate Delete OpenFolderRules ShowInExplorer ExpandAll RefreshReferences");
	EXPECT_EQ(
		shown({ kTexture }),
		"Open Rename Duplicate Delete EditSource ShowInExplorer CopyReference CopyCppReference CopyCppPath FindReferences "
		"ReplaceReferences RefreshReferences Rebuild RetryBuild RebuildEveryTime ExplainSettings");
	EXPECT_EQ(
		shown({ kModel }),
		"Open Rename Duplicate Delete EditSource ShowInExplorer CopyReference CopyCppReference CopyCppPath FindReferences "
		"ReplaceReferences RefreshReferences Rebuild RetryBuild RebuildEveryTime ExplainSettings ExtractMaterials "
		"ConfirmRename");
	EXPECT_EQ(
		shown({ kCsv }),
		"Open Rename Duplicate Delete EditSource ShowInExplorer CopyReference CopyCppReference CopyCppPath FindReferences "
		"ReplaceReferences RefreshReferences Rebuild RetryBuild RebuildEveryTime ExplainSettings EditInSpreadsheet "
		"ConfirmRename");
	// Code cannot name a part of a file or a row.
	EXPECT_EQ(
		shown({ kSkin }),
		"Open Rename Duplicate Delete EditSource ShowInExplorer CopyReference FindReferences ReplaceReferences Rebuild "
		"RetryBuild ExplainSettings ExtractMaterials ConfirmRename");
	EXPECT_EQ(
		shown({ kRow }),
		"Open Rename Duplicate Delete EditSource ShowInExplorer CopyReference FindReferences ReplaceReferences");
	EXPECT_EQ(shown({ kTexture, kFolder }), "Open Rename Duplicate Delete ShowInExplorer RefreshReferences");
	EXPECT_EQ(
		shown({ kModel, kSkin }),
		"Open Rename Duplicate Delete EditSource ShowInExplorer CopyReference Rebuild RetryBuild ExtractMaterials");
	EXPECT_EQ(shown({}), "");
	world.Build = EBuildStatus::Ok;
	EXPECT_EQ(world.Judge({ kTexture }, RetryBuild), "-");
}

TEST(BrowserActionsTest, WhatIsRefusedSaysWhy)
{
	FRT_TEST_MEMORY_POOL();
	ActionsWorld_T world;
	using enum BrowserAction_E;
	for (const BrowserAction_E action : { Rename, Duplicate, Delete })
	{
		EXPECT_EQ(world.Judge({ "/Project" }, action), "a mount");
		EXPECT_EQ(world.Judge({ kSkin }, action), "part of Crate.gltf");
		EXPECT_EQ(world.Judge({ kRow }, action), "rows are edited in the file for now");
		EXPECT_EQ(world.Judge({ kEngineTexture }, action), "/Engine is read-only");
		EXPECT_EQ(world.Judge({ kTexture }, action), "");
		EXPECT_EQ(world.Judge({ kFolder }, action), "");
	}
	EXPECT_EQ(world.Judge({ kTexture, kMaterial }, Rename), "one at a time");
	EXPECT_EQ(world.Judge({ kTexture, kMaterial }, Delete), "");
	// One among many is enough.
	EXPECT_EQ(world.Judge({ kTexture, kEngineTexture }, Delete), "/Engine is read-only");
	EXPECT_EQ(world.Judge({ "/Engine" }, NewFolder), "/Engine is read-only");
	EXPECT_EQ(world.Judge({ "/Engine" }, ShowInExplorer), "");
	// What the browser can show, and what waits for the import settings.
	EXPECT_EQ(world.Judge({ kMaterial }, Open), "");
	EXPECT_EQ(world.Judge({ kTable }, Open), "");
	EXPECT_EQ(world.Judge({ kCsv }, Open), "");
	EXPECT_EQ(world.Judge({ kFolder }, Open), "");
	EXPECT_EQ(world.Judge({ kTexture }, Open), "its settings are in its .meta file for now");

	world.Touched = world.IdOf(kTexture);
	EXPECT_EQ(world.Judge({ kMaterial, kTexture }, Delete), "a command is at work on it");
	EXPECT_EQ(world.Judge({ kTexture }, CopyReference), "");
	EXPECT_FALSE(world.Make({ kTexture }, Delete));

	EXPECT_EQ(RefuseBrowserFolder(world.Facts(), ""), "choose a folder first");
	EXPECT_EQ(RefuseBrowserFolder(world.Facts(), "/Project/Gone"), "choose a folder first");
	EXPECT_EQ(RefuseBrowserFolder(world.Facts(), "/Engine"), "/Engine is read-only");
	EXPECT_EQ(RefuseBrowserFolder(world.Facts(), "/Project/Models"), "");
	BrowserFacts_H facts = world.Facts();
	facts.EngineHint = "Ask it to";
	EXPECT_EQ(RefuseBrowserFolder(facts, "/Engine"), "/Engine is read-only. Ask it to");
	// With the reason that the editor has for it.
	facts.WhyReadOnly = [] (FStringView Mount) { return FString::Format("{} is somebody else's", Mount); };
	EXPECT_EQ(RefuseBrowserFolder(facts, "/Engine"), "/Engine is read-only: Engine is somebody else's. Ask it to");
	const SelectionEntry_D foreign = world.At(kEngineTexture);
	EXPECT_EQ(
		JudgeBrowserAction(facts, MakeBrowserTargets(facts, { &foreign, 1u }), Delete).Refusal,
		"/Engine is read-only: Engine is somebody else's. Ask it to");
	facts.FindOwnerRoot = [] (MountId) { return std::optional<uint32>(); };
	facts.WhyReadOnly = [] (FStringView) { return FString("another editor has it open"); };
	EXPECT_EQ(RefuseBrowserFolder(facts, "/Project"), "/Project is read-only: another editor has it open");
	world.bOwnsEngine = true;
	EXPECT_EQ(world.Judge({ kEngineTexture }, Delete), "");
	EXPECT_EQ(RefuseBrowserFolder(world.Facts(), "/Engine"), "");
}

TEST(BrowserActionsTest, WithoutTheFocusedOneTheFirstTakesItsPlace)
{
	FRT_TEST_MEMORY_POOL();
	ActionsWorld_T world;
	using enum BrowserAction_E;
	const auto expectFocus = [&] (std::vector<SelectionEntry_D> Entries, const char* Focused, const char* Expected)
	{
		const SelectionEntry_D focused =
			Focused != nullptr ? world.At(Focused) : SelectionEntry_D { {}, "/Project/Gone" };
		const BrowserTargets_D targets = MakeBrowserTargets(world.Facts(), Entries, &focused);
		const BrowserTargets_D alone = world.Select({ Expected });
		EXPECT_EQ(targets.Focused, alone.Focused);
		EXPECT_EQ(targets.FocusedPath, alone.FocusedPath);
		EXPECT_EQ(targets.FocusedFile, alone.FocusedFile);
		EXPECT_EQ(targets.FocusedRecord, alone.FocusedRecord);
		EXPECT_EQ(targets.bModel, alone.bModel);
		EXPECT_EQ(targets.bTable, alone.bTable);
		EXPECT_EQ(targets.bCsv, alone.bCsv);
	};
	expectFocus({ world.At(kCsv), world.At(kTexture) }, kTexture, kTexture);
	expectFocus({ world.At(kCsv), world.At(kFolder) }, kFolder, kFolder);
	// It is not shown, for a search leaves it out.
	expectFocus({ world.At(kCsv), world.At(kTexture) }, kMaterial, kCsv);
	expectFocus({ world.At(kModel) }, kMaterial, kModel);
	// It is gone, and so is the first one.
	expectFocus({ { {}, "/Project/Gone" }, world.At(kTable) }, nullptr, kTable);
	const SelectionEntry_D hidden = world.At(kTexture);
	const SelectionEntry_D table = world.At(kTable);
	const BrowserTargets_D targets = MakeBrowserTargets(world.Facts(), { &table, 1u }, &hidden);
	EXPECT_TRUE(JudgeBrowserAction(world.Facts(), targets, Open).CanRun());
	EXPECT_EQ(MakeBrowserCommand(world.Facts(), targets, EditSource)->Items[0].Asset, world.IdOf(kTable));
}

TEST(BrowserActionsTest, ASelectedFieldStandsForItsAsset)
{
	FRT_TEST_MEMORY_POOL();
	ActionsWorld_T world;
	const SelectionEntry_D whole = world.At(kMaterial);
	const SelectionEntry_D other = world.At(kTexture);
	const SelectionEntry_D field { whole.Asset, "albedo.texture" };
	const std::vector<SelectionEntry_D> entries { other, field };
	const BrowserTargets_D targets = MakeBrowserTargets(world.Facts(), entries, &field);
	EXPECT_EQ(targets.Focused, whole) << "the name field of a tile goes by its entry";
	EXPECT_EQ(targets.Entries, (std::vector<SelectionEntry_D> { other, whole }));
}

TEST(BrowserActionsTest, ForSeveralItDoesNotMatterWhichOneHasTheFocus)
{
	FRT_TEST_MEMORY_POOL();
	ActionsWorld_T world;
	SRegistryDelta delta;
	registry_test::AddTexture(delta, "/Project/M_Pinned.png");
	delta.RecordUpserts.back().Guid = SGuid::NewRandom();   // as its .meta has it
	const SAssetId pinned { delta.RecordUpserts.back().Guid };
	world.Store.Commit(std::move(delta));
	world.Build = EBuildStatus::Failed;
	world.BuildOf = world.IdOf(kTexture);
	world.WithoutBuild = world.IdOf(kMaterial);
	using enum BrowserAction_E;
	const auto judge = [&] (std::initializer_list<const char*> Paths, BrowserAction_E Action)
	{
		std::vector<SelectionEntry_D> entries;
		for (const char* const path : Paths)
		{
			entries.push_back(world.At(path));
		}
		std::optional<BrowserVerdict_D> first;
		std::vector<SAssetId> firstItems;
		for (const SelectionEntry_D& focused : entries)
		{
			const BrowserTargets_D targets = MakeBrowserTargets(world.Facts(), entries, &focused);
			const BrowserVerdict_D verdict = JudgeBrowserAction(world.Facts(), targets, Action);
			std::vector<SAssetId> items;
			if (const std::optional<SAssetCommand> command = MakeBrowserCommand(world.Facts(), targets, Action))
			{
				for (const AssetCommandItem_D& item : command->Items)
				{
					items.push_back(item.Asset);
				}
			}
			EXPECT_EQ(first.value_or(verdict), verdict) << enum_::ToString(Action).GetData();
			EXPECT_TRUE(!first || firstItems == items) << enum_::ToString(Action).GetData();
			first = verdict;
			firstItems = items;
		}
		return std::pair(first->bShown ? first->Refusal : FString("-"), firstItems);
	};
	using Items_T = std::vector<SAssetId>;
	const SAssetId failed = world.IdOf(kTexture);
	EXPECT_EQ(judge({ kModel, kTexture, kMaterial }, RetryBuild), std::pair(FString(), Items_T { failed }));
	EXPECT_EQ(
		judge({ kMaterial, kModel, kTexture }, Rebuild), std::pair(FString(), Items_T { world.IdOf(kModel), failed }));
	EXPECT_EQ(judge({ kTexture, kMaterial }, RebuildEveryTime), std::pair(FString(), Items_T { failed }));
	EXPECT_EQ(judge({ kModel, kMaterial }, RetryBuild).first, "-");
	EXPECT_EQ(judge({ kModel, kFolder }, Rebuild).first, "-");
	EXPECT_EQ(judge({ kModel, kTexture }, ExtractMaterials).first, "-");
	EXPECT_EQ(judge({ kModel, kTexture }, EditSource).first, "one at a time");
	EXPECT_EQ(judge({ kModel, kFolder }, EditSource).first, "-");
	EXPECT_EQ(judge({ kModel, kFolder }, ShowInExplorer).first, "one at a time");
	// One that no constant can name would be left out of the text.
	EXPECT_EQ(world.Judge({ "/Project/M_Pinned.png" }, CopyCppReference), "");
	EXPECT_NE(judge({ "/Project/M_Pinned.png", kTexture }, CopyCppReference).first, "");
	EXPECT_EQ(world.IdOf("/Project/M_Pinned.png"), pinned);
}

// The source of a model names its materials or only counts them ("material:#1"). The one that the engine puts in the place of
// a missing one is in no source.
TEST(BrowserActionsTest, AMaterialWithoutANameIsExtractedToo)
{
	FRT_TEST_MEMORY_POOL();
	ActionsWorld_T world;
	SRegistryDelta delta;
	const auto addModel = [&delta] (FStringView Path, std::initializer_list<const char*> Labels)
	{
		SRecordUpsert& model = ActionsWorld_T::Add(delta, Path, ActionsWorld_T::GetCore().Model, "Model.Gltf");
		for (const char* const label : Labels)
		{
			model.SubEntries.push_back({ label, 0u, ActionsWorld_T::GetCore().Material, ERecordFlags::None });
		}
	};
	constexpr const char* hall = "/Project/Models/Hall.gltf";
	constexpr const char* plain = "/Project/Models/Plain.gltf";
	addModel(hall, { "material:#0", "material:#1", "material:Door", "material:#default" });
	addModel(plain, { "material:#default" });
	world.Store.Commit(std::move(delta));
	using enum BrowserAction_E;
	const auto extracted = [&] (const char* Path)
	{
		std::vector<FString> names;
		if (const std::optional<SAssetCommand> command = world.Make({ Path }, ExtractMaterials))
		{
			for (const AssetCommandItem_D& item : command->Items)
			{
				names.push_back(world.NameOf(item.Asset));
			}
		}
		std::ranges::sort(names);
		return names;
	};
	using Names_T = std::vector<FString>;
	EXPECT_EQ(world.Judge({ hall }, ExtractMaterials), "");
	EXPECT_EQ(extracted(hall), (Names_T { "material:#0", "material:#1", "material:Door" }));
	EXPECT_EQ(world.Judge({ "/Project/Models/Hall.gltf#material:#1" }, ExtractMaterials), "");
	EXPECT_EQ(extracted("/Project/Models/Hall.gltf#material:#1"), (Names_T { "material:#1" }));
	for (const char* const path : { plain, "/Project/Models/Hall.gltf#material:#default" })
	{
		EXPECT_EQ(world.Judge({ path }, ExtractMaterials), "it has no materials") << path;
		EXPECT_TRUE(extracted(path).empty()) << path;
	}
}

TEST(BrowserActionsTest, EachActionMakesItsCommand)
{
	FRT_TEST_MEMORY_POOL();
	ActionsWorld_T world;
	using enum BrowserAction_E;
	const std::optional<SAssetCommand> erase = world.Make({ kTexture, kFolder }, Delete);
	ASSERT_TRUE(erase);
	EXPECT_EQ(erase->Kind, AssetCommandKind_E::Delete);
	ASSERT_EQ(erase->Items.size(), 2u);
	EXPECT_EQ(erase->Items[0].Asset, world.IdOf(kTexture));
	EXPECT_TRUE(erase->Items[0].From.IsEmpty());
	EXPECT_EQ(erase->Items[1].From, kFolder);
	const std::optional<SAssetCommand> copy = world.Make({ kTexture }, Duplicate);
	ASSERT_TRUE(copy);
	EXPECT_EQ(copy->Kind, AssetCommandKind_E::Duplicate);
	EXPECT_TRUE(copy->Items[0].To.IsEmpty());   // the next free name

	// The file of a part, and the materials of a model.
	const std::optional<SAssetCommand> edit = world.Make({ kSkin }, EditSource);
	ASSERT_TRUE(edit);
	EXPECT_EQ(edit->Items[0].Asset, world.IdOf(kModel));
	for (const char* const path : { kModel, kSkin })
	{
		const std::optional<SAssetCommand> extract = world.Make({ path }, ExtractMaterials);
		ASSERT_TRUE(extract);
		EXPECT_EQ(extract->Kind, AssetCommandKind_E::ExtractMaterials);
		ASSERT_EQ(extract->Items.size(), 1u);
		EXPECT_EQ(extract->Items[0].Asset, world.IdOf(kSkin));
	}
	EXPECT_EQ(world.Make({ kModel }, ConfirmRename)->Items[0].Asset, world.IdOf(kModel));
	EXPECT_EQ(world.Make({ kRow }, ReplaceReferences)->Items[0].Asset, world.IdOf(kRow));
	EXPECT_EQ(world.Make({ kCsv }, EditInSpreadsheet)->Kind, AssetCommandKind_E::EditSource);

	// A nonce that no build had, each time another.
	const std::optional<SAssetCommand> first = world.Make({ kTexture, kMaterial }, RebuildEveryTime);
	const std::optional<SAssetCommand> second = world.Make({ kTexture, kMaterial }, RebuildEveryTime);
	ASSERT_TRUE(first && second);
	EXPECT_EQ(first->Kind, AssetCommandKind_E::SetMeta);
	EXPECT_EQ(first->Items.size(), 2u);
	EXPECT_EQ(first->Edit.FieldPath, "RebuildNonce");
	const std::optional<SGuid> nonce = SGuid::Parse(first->Edit.Value.GetRoot().GetText());
	ASSERT_TRUE(nonce);
	EXPECT_TRUE(nonce->IsValid());
	EXPECT_NE(first->Edit.Value, second->Edit.Value);
	EXPECT_FALSE(world.Make({ kTexture }, Open));
	EXPECT_FALSE(world.Make({ kTexture }, Rename));
}

TEST(BrowserActionsTest, ANameIsRefusedWithItsReason)
{
	FRT_TEST_MEMORY_POOL();
	ActionsWorld_T world;
	const auto refuse = [&] (const char* Name, const char* From = kTexture)
	{
		return RefuseBrowserName(
			world.View(), GetMountPathParent(From), Name, From, world.View().FindFolder(From).has_value());
	};
	EXPECT_EQ(SplitBrowserName(kTexture, false), (BrowserName_D { "Rock2", ".png" }));
	EXPECT_EQ(SplitBrowserName("/Project/A.b.frt", false), (BrowserName_D { "A.b", ".frt" }));
	EXPECT_EQ(SplitBrowserName("/Project/A.b", true), (BrowserName_D { "A.b", "" }));
	EXPECT_EQ(SplitBrowserName("/Project/Readme", false), (BrowserName_D { "Readme", "" }));
	EXPECT_EQ(refuse("Rock2.png"), "");
	EXPECT_EQ(refuse("Stone.png"), "");
	EXPECT_EQ(refuse("ROCK2.png"), "");   // a file's case can change by itself
	EXPECT_EQ(refuse("Rock10.png"), "there is a Rock10.png already");
	EXPECT_EQ(refuse("rock10.PNG"), "there is a rock10.PNG already");
	EXPECT_EQ(refuse(".png"), "it needs a name");
	EXPECT_EQ(refuse("  .png"), "it needs a name");
	EXPECT_EQ(refuse(" A.png"), "a space at an end is not seen");
	EXPECT_EQ(refuse("A .png"), "a space at an end is not seen");
	EXPECT_NE(refuse("a/b.png"), "");
	EXPECT_NE(refuse("a:b.png"), "");
	EXPECT_NE(refuse("con.png"), "");
	EXPECT_NE(refuse(".a.png"), "");
	const FString longName = FString::Format("{:x>180}.png", "");
	EXPECT_EQ(refuse(longName.CStr()), "the path has 191 bytes, and at most 180 are portable");
	EXPECT_EQ(refuse("Data", kFolder), "there is a Data already");
	EXPECT_EQ(refuse("models", kFolder), "rename the folder to another name first, then to this one");
	EXPECT_EQ(refuse("Models", kFolder), "");
	EXPECT_EQ(
		RefuseBrowserName(world.View(), "/Project/Models", "assets.yml", {}, false),
		"that is the name of a folder's rules");
	EXPECT_EQ(FindFreeName(world.View(), "/Project/Images", "Rock2", ".png"), "Rock2_1.png");
	EXPECT_EQ(FindFreeName(world.View(), "/Project/Images", "M_New", ".frt"), "M_New.frt");
	EXPECT_EQ(FindFreeName(world.View(), "/Project", "Models", ""), "Models_1");
	// A table is found by its name, so another folder does not help.
	const FString alias = FindNameAlias(world.View(), world.Find("/Project/Data/Weapons.frt"));
	EXPECT_EQ(alias, "DataTable");
	EXPECT_EQ(FindNameAlias("frt.DataTable", "BrowsingTest.WeaponRow"), "DataTable");
	EXPECT_EQ(FindNameAlias("frt.Material", {}), "");
	EXPECT_EQ(FindNameAlias(world.View(), world.Find(kTexture)), "");
	const auto refuseTable = [&] (const char* Name, FStringView From, FStringView Alias)
	{
		return RefuseBrowserName(world.View(), "/Project/Models", Name, From, false, Alias);
	};
	EXPECT_EQ(refuseTable("weapons.frt", {}, alias), "/Project/Data/Weapons.frt has that name already");
	EXPECT_EQ(refuseTable("Weapons.frt", {}, "InputMap"), "") << "of another kind";
	EXPECT_EQ(refuseTable("Weapons.frt", "/Project/Data/Weapons.frt", alias), "") << "it is the one that has it";
	EXPECT_EQ(FindFreeName(world.View(), "/Project/Models", "Weapons", ".frt", alias), "Weapons_1.frt");
	// Its name ends at the first dot.
	EXPECT_EQ(refuseTable("Weapons.v2.frt", {}, alias), "/Project/Data/Weapons.frt has that name already");
	EXPECT_EQ(refuseTable("Old.Weapons.frt", {}, alias), "");
	EXPECT_EQ(FindFreeName(world.View(), "/Project/Models", "Weapons.v2", ".frt", alias), "Weapons_1.v2.frt");
	SRegistryDelta delta;
	delta.FolderUpserts.push_back({ .MountPath = "/Project/Models.old" });
	world.AddTable(
		delta, "/Project/Models/Shells.frt", test::CScopedTestTypes::Find<test::browsing::AmmoRow_D>(), { "Slug" });
	world.Store.Commit(std::move(delta));
	EXPECT_EQ(FindFreeName(world.View(), "/Project", "Models.old", ""), "Models.old_1")
		<< "a folder's name is all of it";
	EXPECT_FALSE(MakeRenameCommand(world.View(), world.At("/Project/Models/Shells.frt"), "Weapons.frt"));
	EXPECT_TRUE(MakeRenameCommand(world.View(), world.At("/Project/Models/Shells.frt"), "Slugs.frt"));

	const std::optional<SAssetCommand> rename = MakeRenameCommand(world.View(), world.At(kTexture), "Stone.png");
	ASSERT_TRUE(rename);
	EXPECT_EQ(rename->Kind, AssetCommandKind_E::Move);
	EXPECT_EQ(rename->Items[0].Asset, world.IdOf(kTexture));
	EXPECT_EQ(rename->Items[0].To, "/Project/Images/Stone.png");
	EXPECT_EQ(MakeRenameCommand(world.View(), world.At(kFolder), "Things")->Items[0].To, "/Project/Things");
	EXPECT_FALSE(MakeRenameCommand(world.View(), world.At(kTexture), "Rock2.png"));   // the name that it has
	EXPECT_FALSE(MakeRenameCommand(world.View(), world.At(kTexture), "Rock10.png"));
	EXPECT_FALSE(MakeRenameCommand(world.View(), world.At("/Project"), "Game"));
	EXPECT_FALSE(MakeRenameCommand(world.View(), world.At(kSkin), "Skin2"));
}

TEST(BrowserActionsTest, ADragSaysWhatItsReleaseDoes)
{
	FRT_TEST_MEMORY_POOL();
	ActionsWorld_T world;
	EXPECT_EQ(world.Drop({ kTexture }, "/Project/Models"), "Move Rock2.png to /Project/Models");
	ASSERT_TRUE(world.Dropped);
	EXPECT_EQ(world.Dropped->Kind, AssetCommandKind_E::Move);
	EXPECT_EQ(world.Dropped->Items[0].To, "/Project/Models/Rock2.png");
	EXPECT_EQ(world.Drop({ kTexture, kMaterial, kModel }, "/Project"), "Move 3 assets to /Project");
	EXPECT_EQ(
		world.Drop({ kTexture, "/Project/Data" }, "/Project/Models"), "Move 1 folder and 1 asset to /Project/Models");
	EXPECT_EQ(world.Dropped->Items[1].From, "/Project/Data");
	EXPECT_EQ(world.Dropped->Items[1].To, "/Project/Models/Data");
	// What is there stays there and is not counted.
	EXPECT_EQ(world.Drop({ kTexture, kModel }, "/Project/Models"), "Move Rock2.png to /Project/Models");
	EXPECT_EQ(world.Dropped->Items.size(), 1u);
	EXPECT_EQ(world.Drop({ kModel }, "/Project/Models"), "no: already here");
	EXPECT_EQ(world.Drop({ kFolder }, "/Project/Models"), "no: a folder cannot go into itself");
	EXPECT_EQ(world.Drop({ kFolder }, "/Project/Models/Old"), "no: a folder cannot go into itself");
	EXPECT_EQ(world.Drop({ kTexture }, "/Engine"), "no: /Engine is read-only");
	EXPECT_EQ(world.Drop({ kTexture }, ""), "no: choose a folder first");
	EXPECT_EQ(world.Drop({ kRow }, "/Project"), "no: a row stays in its table");
	EXPECT_EQ(world.Drop({ kSkin }, "/Project"), "no: part of Crate.gltf");
	EXPECT_EQ(world.Drop({ "/Project" }, "/Project/Models"), "no: a mount");
	EXPECT_EQ(world.Drop({ kEngineTexture }, "/Project"), "no: it cannot leave /Engine: duplicate it there (Ctrl)");

	EXPECT_EQ(world.Drop({ kTexture }, "/Project/Models", true), "Duplicate Rock2.png to /Project/Models");
	EXPECT_EQ(world.Dropped->Kind, AssetCommandKind_E::Duplicate);
	EXPECT_EQ(world.Dropped->Items[0].To, "/Project/Models/Rock2.png");
	EXPECT_EQ(world.Drop({ kModel }, "/Project/Models", true), "Duplicate Crate.gltf to /Project/Models");
	EXPECT_TRUE(world.Dropped->Items[0].To.IsEmpty());   // the next free name
}

TEST(BrowserActionsTest, APartGoesWhereItsFileGoes)
{
	FRT_TEST_MEMORY_POOL();
	ActionsWorld_T world;
	using enum BrowserAction_E;
	const auto isForFileAlone = [&] (const std::optional<SAssetCommand>& Command, const char* File)
	{
		return Command && Command->Items.size() == 1u && Command->Items[0].Asset == world.IdOf(File);
	};
	for (const auto& [file, part] : { std::pair(kModel, kSkin), std::pair(kTable, kRow) })
	{
		for (const BrowserAction_E action : { Duplicate, Delete })
		{
			EXPECT_EQ(world.Judge({ file, part }, action), "") << part;
			EXPECT_TRUE(isForFileAlone(world.Make({ part, file }, action), file)) << part;
		}
		const FString name(GetMountPathLeaf(file));
		EXPECT_EQ(world.Drop({ part, file }, "/Project"), FString::Format("Move {} to /Project", name));
		EXPECT_TRUE(isForFileAlone(world.Dropped, file)) << part;
		EXPECT_EQ(world.Drop({ file, part }, "/Project", true), FString::Format("Duplicate {} to /Project", name));
		EXPECT_TRUE(isForFileAlone(world.Dropped, file)) << part;
	}
	EXPECT_EQ(world.Drop({ kModel, kSkin, kTexture }, "/Project"), "Move 2 assets to /Project");
	// Beside another file it stays what it is.
	EXPECT_EQ(world.Judge({ kTexture, kSkin }, Delete), "part of Crate.gltf");
	EXPECT_EQ(world.Judge({ kTable, kSkin }, Delete), "part of Crate.gltf");
	EXPECT_EQ(world.Judge({ kModel, kRow }, Delete), "rows are edited in the file for now");
	EXPECT_EQ(world.Drop({ kTexture, kSkin }, "/Project"), "no: part of Crate.gltf");
}

TEST(BrowserActionsTest, ADragBetweenOwnersIsACopyAndEqualNamesDoNotMeet)
{
	FRT_TEST_MEMORY_POOL();
	ActionsWorld_T world;
	// Read-only content can be copied out of it.
	EXPECT_EQ(world.Drop({ kEngineTexture }, "/Project", true), "Duplicate White.png to /Project");
	world.bOwnsEngine = true;
	EXPECT_EQ(world.Drop({ kTexture }, "/Engine"), "no: it cannot leave /Project: duplicate it there (Ctrl)");
	EXPECT_EQ(world.Drop({ kTexture }, "/Engine", true), "Duplicate Rock2.png to /Engine");

	SRegistryDelta delta;
	registry_test::AddTexture(delta, "/Project/Models/Rock2.png");
	world.Store.Commit(std::move(delta));
	EXPECT_EQ(world.Drop({ kTexture }, "/Project/Models"), "no: there is a Rock2.png in /Project/Models already");
	EXPECT_EQ(world.Drop({ kTexture }, "/Project/Models", true), "Duplicate Rock2.png to /Project/Models");
	EXPECT_EQ(world.Dropped->Items[0].To, "/Project/Models/Rock2.png");
	EXPECT_EQ(world.Dropped->Items[0].OnTaken, OnTaken_E::KeepBoth) << "the plan finds a free name";
	EXPECT_EQ(
		world.Drop({ kTexture, "/Project/Models/Rock2.png" }, "/Project"), "no: two of them are called Rock2.png");
	EXPECT_EQ(
		world.Drop({ kTexture, "/Project/Models/Rock2.png" }, "/Project", true), "Duplicate 2 assets to /Project");
	EXPECT_EQ(world.Dropped->Items[0].To, "/Project/Rock2.png");
	EXPECT_EQ(world.Dropped->Items[1].To, "/Project/Rock2.png");
	EXPECT_EQ(world.Dropped->Items[1].OnTaken, OnTaken_E::KeepBoth);
}

TEST(BrowserActionsTest, FilesOfTheDiskAreToldApartByWhereTheyLie)
{
	FRT_TEST_MEMORY_POOL();
	ActionsWorld_T world;
	const std::filesystem::path root = FString(u8"C:/Проєкт").ToPath();
	const std::filesystem::path elsewhere = FString(u8"D:/Завантаження").ToPath();
	const CMountTable mounts = CMountTable::ForPackage(root / "Engine", root / "Content");
	const std::vector<std::filesystem::path> files = {
		elsewhere / FString(u8"Камінь.png").ToPath(),
		elsewhere / FString(u8"Камінь.png.meta").ToPath(),
		elsewhere / FString(u8"Самотній.png.meta").ToPath(),
		elsewhere / "Pack",
		root / "Content" / "Images" / "Rock2.png",
		root / "Content" / "Models",
		root / "Content" / "Notes.txt",
	};
	const DroppedAssets_D dropped = SortDroppedFiles(world.View(), mounts, files);
	EXPECT_EQ(dropped.Outside, (std::vector<std::filesystem::path> { files[0], files[2], files[3] }));
	EXPECT_EQ(dropped.Inside, (std::vector<SelectionEntry_D> { world.At(kTexture), world.At(kFolder) }));
	EXPECT_EQ(dropped.UnknownCount, 1u);

	const SAssetCommand import = MakeImportCommand(dropped.Outside, "/Project/Images");
	EXPECT_EQ(import.Kind, AssetCommandKind_E::Import);
	ASSERT_EQ(import.Items.size(), 3u);
	EXPECT_EQ(import.Items[0].From, FString::FromPath(files[0], EPathStyle::Generic));
	EXPECT_EQ(import.Items[0].To, u8"/Project/Images/Камінь.png");
	EXPECT_EQ(import.Items[2].To, "/Project/Images/Pack");
}

TEST(BrowserActionsTest, ACopiedCppReferenceIsReadBackAsItsAsset)
{
	FRT_TEST_MEMORY_POOL();
	ActionsWorld_T world;
	constexpr const char* kPaths[] = { "/Project/M_Pinned.png", "/Project/A \"quoted\", (б).png" };
	SRegistryDelta delta;
	for (const char* const path : kPaths)
	{
		registry_test::AddTexture(delta, path);
		delta.RecordUpserts.back().Guid = SGuid::NewRandom();   // as its .meta has it
	}
	world.Store.Commit(std::move(delta));
	for (const char* const path : kPaths)
	{
		const SAssetId asset = world.IdOf(path);
		const FString pinned = MakeCppReference(world.View(), asset, false);
		const std::vector<CodeUse_D> uses = ScanCodeUses(FString::Format("Load({});\n", pinned));
		ASSERT_EQ(uses.size(), 1u) << pinned.CStr();
		EXPECT_EQ(uses[0].Form, CodeUseForm_E::GuidAndPath);
		EXPECT_EQ(uses[0].Guid, asset.Guid);
		EXPECT_EQ(uses[0].Path, path);
		const FString plain = MakeCppReference(world.View(), asset, true);
		const std::vector<CodeUse_D> plainUses = ScanCodeUses(FString::Format("Load({});\n", plain));
		ASSERT_EQ(plainUses.size(), 1u) << plain.CStr();
		EXPECT_EQ(plainUses[0].Form, CodeUseForm_E::PathOnly);
		EXPECT_EQ(plainUses[0].Path, path);
	}
	// One that no .meta has given yet is another one tomorrow.
	EXPECT_TRUE(MakeCppReference(world.View(), world.IdOf(kMaterial), false).IsEmpty());
	EXPECT_TRUE(world.Judge({ kMaterial }, BrowserAction_E::CopyCppReference).View().Contains("has no .meta yet"));
	EXPECT_EQ(world.Judge({ kPaths[0] }, BrowserAction_E::CopyCppReference), "");
	EXPECT_EQ(
		MakeCppReference(world.View(), world.IdOf(kMaterial), true), "FRT_ASSET(\"/Project/Models/Old/M_Rust.frt\")");
	EXPECT_TRUE(MakeCppReference(world.View(), world.IdOf(kSkin), true).IsEmpty());
	EXPECT_TRUE(MakeCppReference(world.View(), world.IdOf(kRow), false).IsEmpty());

	const std::vector<SelectionEntry_D> entries = { world.At(kMaterial), world.At(kRow) };
	const FString texts = MakeReferenceTexts(world.View(), entries);
	const auto [first, second, bFound] = texts.View().SplitFirst('\n');
	EXPECT_EQ(FindByReferenceText(world.View(), first), world.Find(kMaterial));
	EXPECT_EQ(FindByReferenceText(world.View(), second), world.Find(kRow));
}

TEST(BrowserActionsTest, OnlyTypesThatAreThereCanBeCreated)
{
	FRT_TEST_MEMORY_POOL();
	FString labels;
	for (const CreateKind_D& kind : GetCreateKinds())
	{
		labels.Append(labels.IsEmpty() ? "" : ", ").Append(kind.Label);
	}
	EXPECT_EQ(labels, "Material, Data asset..., Data table..., Input action, Input action map");
	const reflect::SCoreTypeIds& core = reflect::core_types::Get();
	EXPECT_EQ(GetCreateKinds()[0].DocumentType, GetTypeName(core.Material));
	EXPECT_EQ(GetCreateKinds()[2].DocumentType, GetTypeName(core.DataTable));
	EXPECT_EQ(GetCreateKinds()[3].DocumentType, GetTypeName(core.InputAction));
	EXPECT_EQ(GetCreateKinds()[4].DocumentType, GetTypeName(core.InputActionMap));
	const auto has = [] (bool bRow, FStringView Name)
	{
		const std::vector<FString> names = FindCreatableTypes(bRow);
		return std::ranges::find(names, Name) != names.end();
	};
	EXPECT_FALSE(has(false, "BrowsingTest.Weapon"));
	{
		ActionsWorld_T world;
		EXPECT_TRUE(has(false, "BrowsingTest.Weapon"));
		EXPECT_TRUE(has(true, "BrowsingTest.AmmoRow"));
		EXPECT_FALSE(has(true, "BrowsingTest.Weapon"));
		EXPECT_FALSE(has(false, "BrowsingTest.AmmoRow"));
		EXPECT_FALSE(has(false, "frt.InputAction"));   // it has an entry of its own
	}
	EXPECT_FALSE(has(false, "BrowsingTest.Weapon"));   // its module is gone

	const SAssetCommand table = MakeCreateCommand("/Project/Data/T.frt", "frt.DataTable", "BrowsingTest.AmmoRow");
	EXPECT_EQ(table.Kind, AssetCommandKind_E::Create);
	EXPECT_EQ(table.Items[0].To, "/Project/Data/T.frt");
	EXPECT_EQ(table.Options.DocumentType, "frt.DataTable");
	EXPECT_EQ(table.Options.RowType, "BrowsingTest.AmmoRow");
}
#endif
