// What a tile says of an asset (Assets/Browsing/AssetTile.h). Invariants:
// - every badge comes from what it stands for, alone, and all of them together stand in the order of their importance;
// - a badge's tooltip has the message and what can be done about it, and problems are an error when one of them is;
// - a sub-asset and a row have the signs of their file, a folder the number of assets below it;
// - the letters of version control are those of the design, and a clean file has none.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include "Assets/Browsing/BrowsingTestWorld.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Browsing/AssetTile.h"

#if FRT_WITH_DEV_TOOLS
using namespace frt;
using namespace frt::assets;
using test::browsing::BrowsingWorld_T;


namespace
{
using Badges_T = std::vector<AssetBadge_E>;

[[nodiscard]] Badges_T BadgesOf (const AssetTile_D& Tile)
{
	Badges_T badges;
	for (const AssetTileBadge_D& badge : Tile.Badges)
	{
		badges.push_back(badge.Badge);
	}
	return badges;
}

constexpr FStringLiteral kPath = "/Project/Images/Цегла.png";


// The image at kPath, with one thing wrong or under way after another.
struct BadgeWorld_T : BrowsingWorld_T
{
	struct Facts_D
	{
		EImportStatus Import = EImportStatus::Analyzed;
		EMetaState Meta = EMetaState::Paired;
		ERecordFlags Flags = ERecordFlags::None;
		std::vector<SDiagnostic> Problems;
	};


	AssetTile_D MakeTile (const Facts_D& Facts, const AssetTileSources_H& Sources = {})
	{
		SRegistryDelta delta;
		SFileUpsert file = registry_test::MakeFile(kPath);
		file.Meta = SFileMetaState {};
		file.Meta->State = Facts.Meta;
		delta.FileUpserts.push_back(std::move(file));
		SRecordUpsert record = registry_test::MakeRecord(kPath);
		record.ImportStatus = Facts.Import;
		record.Flags = Facts.Flags;
		delta.RecordUpserts.push_back(std::move(record));
		SProblemsSet problems;
		problems.Subject = FString(kPath);
		problems.Diagnostics = Facts.Problems;
		delta.Problems.push_back(std::move(problems));
		Store.Commit(std::move(delta));
		return MakeAssetTile(View(), Find(kPath), Sources);
	}
};


[[nodiscard]] SDiagnostic MakeProblem (ESeverity Severity, FStringView Message)
{
	SDiagnostic problem;
	problem.Severity = Severity;
	problem.Code = kRef001;
	problem.Subject = FString(kPath);
	problem.Message = FString(Message);
	return problem;
}
}


TEST(AssetTileTest, EveryBadgeComesFromItsOwnFact)
{
	FRT_TEST_MEMORY_POOL();
	BadgeWorld_T world;
	using enum AssetBadge_E;
	const AssetTile_D plain = world.MakeTile({});
	EXPECT_TRUE(plain.Badges.empty()) << BadgesOf(plain).size();
	EXPECT_EQ(plain.Name, "Цегла");
	EXPECT_EQ(plain.Folder, "/Project/Images");
	EXPECT_EQ(plain.Path, kPath);
	EXPECT_EQ(plain.Type, "Texture");
	EXPECT_FALSE(plain.bExpandable);
	EXPECT_EQ(plain.Entry, world.EntryOf(kPath));

	EXPECT_EQ(BadgesOf(world.MakeTile({ .Import = EImportStatus::AnalyzeFailed })), (Badges_T { Failed }));
	EXPECT_EQ(
		BadgesOf(world.MakeTile({ .Import = EImportStatus::ImporterUnavailable })), (Badges_T { ImporterUnavailable }));
	EXPECT_EQ(BadgesOf(world.MakeTile({ .Meta = EMetaState::MissingMeta })), (Badges_T { MetaMissing }));
	EXPECT_EQ(BadgesOf(world.MakeTile({ .Meta = EMetaState::Broken })), (Badges_T { MetaMissing }));
	EXPECT_EQ(BadgesOf(world.MakeTile({ .Meta = EMetaState::PendingMeta })), (Badges_T { MetaPending }));
	EXPECT_EQ(BadgesOf(world.MakeTile({ .Flags = ERecordFlags::LoadedThroughRedirect })), (Badges_T { Redirected }));
	EXPECT_EQ(BadgesOf(world.MakeTile({ .Flags = ERecordFlags::Unsaved })), (Badges_T { Unsaved }));

	AssetTileSources_H sources;
	sources.IsUnsaved = [] (const SAssetId&) { return true; };
	EXPECT_EQ(BadgesOf(world.MakeTile({}, sources)), (Badges_T { Unsaved })) << "of an open document";
	AssetBuild_D build { EBuildStatus::Failed, false, "no such mip" };
	sources = {};
	sources.FindBuild = [&build] (const SAssetId&) { return build; };
	const AssetTile_D failed = world.MakeTile({}, sources);
	EXPECT_EQ(BadgesOf(failed), (Badges_T { Failed }));
	EXPECT_TRUE(failed.Badges.front().Tooltip.View().Contains("no such mip")) << failed.Badges.front().Tooltip.CStr();
	build = { EBuildStatus::Crashed, false, {} };
	EXPECT_EQ(BadgesOf(world.MakeTile({}, sources)), (Badges_T { Crashed }));
	build = { EBuildStatus::Ok, true, {} };
	EXPECT_EQ(BadgesOf(world.MakeTile({}, sources)), (Badges_T { Building }));
}

TEST(AssetTileTest, ProblemsAreAnErrorWhenOneOfThemIsAndSayWhatHelps)
{
	FRT_TEST_MEMORY_POOL();
	BadgeWorld_T world;
	AssetTileSources_H sources;
	sources.DescribeFixes = [] (const SDiagnostic&) { return FString("Fix: знайти файл"); };
	const AssetTile_D warned =
		world.MakeTile({ .Problems = { MakeProblem(ESeverity::Warning, "нічого не знайдено") } }, sources);
	ASSERT_EQ(BadgesOf(warned), (Badges_T { AssetBadge_E::Problems }));
	EXPECT_FALSE(warned.Badges.front().bError);
	const FStringView tooltip = warned.Badges.front().Tooltip;
	EXPECT_TRUE(tooltip.Contains("1 problem\n")) << FString(tooltip).CStr();
	EXPECT_TRUE(tooltip.Contains("REF001 нічого не знайдено")) << FString(tooltip).CStr();
	EXPECT_TRUE(tooltip.Contains("Fix: знайти файл")) << FString(tooltip).CStr();
	const AssetTile_D wrong = world.MakeTile({
		.Problems = { MakeProblem(ESeverity::Warning, "одне"), MakeProblem(ESeverity::Error, "друге") }
	});
	ASSERT_EQ(BadgesOf(wrong), (Badges_T { AssetBadge_E::Problems }));
	EXPECT_TRUE(wrong.Badges.front().bError);
	EXPECT_TRUE(wrong.Badges.front().Tooltip.View().StartsWith("2 problems"));
}

TEST(AssetTileTest, AllBadgesTogetherStandInTheOrderOfTheirImportance)
{
	FRT_TEST_MEMORY_POOL();
	BadgeWorld_T world;
	using enum AssetBadge_E;
	AssetTileSources_H sources;
	sources.FindBuild = [] (const SAssetId&) { return AssetBuild_D { EBuildStatus::Crashed, true, {} }; };
	BadgeWorld_T::Facts_D facts;
	facts.Import = EImportStatus::AnalyzeFailed;
	facts.Meta = EMetaState::MissingMeta;
	facts.Flags = ERecordFlags::Unsaved | ERecordFlags::LoadedThroughRedirect;
	facts.Problems = { MakeProblem(ESeverity::Error, "біда") };
	EXPECT_EQ(
		BadgesOf(world.MakeTile(facts, sources)),
		(Badges_T { Failed, Crashed, MetaMissing, Problems, Building, Redirected, Unsaved }));
	facts.Import = EImportStatus::ImporterUnavailable;
	facts.Meta = EMetaState::PendingMeta;
	EXPECT_EQ(
		BadgesOf(world.MakeTile(facts, sources)),
		(Badges_T { Crashed, ImporterUnavailable, Problems, Building, MetaPending, Redirected, Unsaved }));
}

TEST(AssetTileTest, PartsHaveTheirFilesFolderAndFoldersCountWhatIsBelow)
{
	FRT_TEST_MEMORY_POOL();
	BrowsingWorld_T world;
	const AssetTile_D crate = MakeAssetTile(world.View(), world.Find("/Project/Models/Crate.gltf"));
	EXPECT_TRUE(crate.bExpandable);
	EXPECT_EQ(crate.Type, "Model");
	const AssetTile_D skin = MakeAssetTile(world.View(), world.Find("/Project/Models/Crate.gltf#material:Skin"));
	EXPECT_EQ(skin.Name, "material:Skin");
	EXPECT_EQ(skin.Folder, "/Project/Models");
	EXPECT_EQ(skin.Type, "Material");
	EXPECT_FALSE(skin.bExpandable);
	EXPECT_EQ(MakeAssetTile(world.View(), world.Find("/Project/Models/Crate.gltf#mesh:Body/LOD0")).Folder, skin.Folder)
		<< "the slash is the name's own";
	EXPECT_EQ(MakeAssetTile(world.View(), world.Find("/Project/Data/Weapons.frt")).Type, "DataTable<WeaponRow>");
	EXPECT_EQ(MakeAssetTile(world.View(), world.Find("/Project/Data/Weapons.frt#Axe")).Type, "WeaponRow");
	EXPECT_EQ(MakeAssetTile(world.View(), SRecordId {}).Entry, SelectionEntry_D {}) << "what is gone has no entry";

	const AssetTile_D models = MakeFolderTile(world.View(), "/Project/Models");
	EXPECT_TRUE(models.bFolder);
	EXPECT_EQ(models.Name, "Models");
	EXPECT_EQ(models.Folder, "/Project");
	EXPECT_EQ(models.AssetCount, 2u) << "the material in Models/Old too";
	EXPECT_EQ(models.Entry, (SelectionEntry_D { {}, "/Project/Models" }));
	EXPECT_EQ(MakeFolderTile(world.View(), "/Project").Name, "/Project") << "a mount shows its slash";
	EXPECT_EQ(MakeFolderTile(world.View(), "/Project/Немає").Entry, SelectionEntry_D {});
}

TEST(AssetTileTest, TheLettersOfVersionControl)
{
	using enum EVcsState;
	const std::pair<EVcsState, char> letters[] = {
		{ Modified, 'M' }, { Added, 'A' }, { Deleted, 'D' }, { Untracked, '?' }, { Conflicted, '!' },
		{ OpenedByOther, 'E' }, { LockedByOther, 'L' }, { OutOfDate, 'B' }, { Clean, '\0' },
	};
	for (const auto& [state, letter] : letters)
	{
		EXPECT_EQ(GetVcsLetter(state), letter);
		EXPECT_EQ(DescribeVcs(state, {}).IsEmpty(), state == Clean) << letter;
	}
	EXPECT_EQ(DescribeVcs(LockedByOther, "Олена"), "Locked by Олена");
	EXPECT_EQ(DescribeVcs(OpenedByOther, {}), "Open by somebody else");
}
#endif
