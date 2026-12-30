// What a tile says of an asset (Assets/Browsing/AssetTile.h). Invariants:
// - every badge comes from what it stands for, alone, and all of them together stand in the order of their importance;
// - a badge's tooltip has the message and what can be done about it, and problems are an error when one of them is;
// - a sub-asset and a row have the signs of their file, a folder the number of assets below it;
// - the letters of version control are those of the design, a clean file has none, and an asset whose meta alone was changed has
//   one.
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "TestProcess.h"

#include "Assets/Browsing/BrowsingTestWorld.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Vcs/RecordingVcsProvider.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Browsing/AssetTile.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Vcs/VcsStatusTable.h"
#include "Jobs/WorkerPool.h"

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

// Of the two things that can be wrong with a .meta the badge says which, and why: "No .meta" is untrue of one that is there with
// the lines of both sides of a merge.
TEST(AssetTileTest, AMetaThatCannotBeReadIsNotSaidToBeMissing)
{
	FRT_TEST_MEMORY_POOL();
	BadgeWorld_T world;
	const AssetTile_D missing = world.MakeTile({ .Meta = EMetaState::MissingMeta });
	ASSERT_EQ(missing.Badges.size(), 1u);
	EXPECT_TRUE(missing.Badges[0].Tooltip.Contains("No .meta")) << missing.Badges[0].Tooltip.CStr();

	const AssetTile_D broken = world.MakeTile({ .Meta = EMetaState::Broken });
	ASSERT_EQ(broken.Badges.size(), 1u);
	EXPECT_EQ(broken.Badges[0].Tooltip, "Its .meta cannot be read") << "before anything says why";
	SRegistryDelta delta;
	SProblemsSet problems;
	problems.Subject = GetMetaPath(kPath);
	problems.Diagnostics = {
		MakeProblem(
			ESeverity::Error, "has merge conflicts (line 3). A broken meta is never overwritten: resolve them by hand")
	};
	problems.Diagnostics[0].Code = Meta004;
	problems.Diagnostics[0].Subject = problems.Subject;
	delta.Problems.push_back(std::move(problems));
	world.Store.Commit(std::move(delta));
	const AssetTile_D merged = world.MakeTile({ .Meta = EMetaState::Broken });
	const auto badge = std::ranges::find(merged.Badges, AssetBadge_E::MetaMissing, &AssetTileBadge_D::Badge);
	ASSERT_NE(badge, merged.Badges.end());
	EXPECT_EQ(
		badge->Tooltip,
		"Its .meta cannot be read: has merge conflicts (line 3). A broken meta is never overwritten: resolve them by hand");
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
	EXPECT_EQ(warned.Badges.front().Severity, ESeverity::Warning);
	const FStringView tooltip = warned.Badges.front().Tooltip;
	EXPECT_TRUE(tooltip.Contains("1 problem\n")) << FString(tooltip).CStr();
	EXPECT_TRUE(tooltip.Contains("REF001 нічого не знайдено")) << FString(tooltip).CStr();
	EXPECT_TRUE(tooltip.Contains("Fix: знайти файл")) << FString(tooltip).CStr();
	const AssetTile_D wrong = world.MakeTile({
		.Problems = { MakeProblem(ESeverity::Warning, "одне"), MakeProblem(ESeverity::Error, "друге") }
	});
	ASSERT_EQ(BadgesOf(wrong), (Badges_T { AssetBadge_E::Problems }));
	EXPECT_EQ(wrong.Badges.front().Severity, ESeverity::Error);
	EXPECT_TRUE(wrong.Badges.front().Tooltip.View().StartsWith("2 problems"));
	EXPECT_EQ(wrong.Badges.front().Problem, "REF001 друге") << "the worst of them, which is not the first";
	const AssetTile_D told = world.MakeTile({
		.Problems = { MakeProblem(ESeverity::Info, "старе ім'я"), MakeProblem(ESeverity::Info, "старий шлях") }
	});
	ASSERT_EQ(BadgesOf(told), (Badges_T { AssetBadge_E::Problems }));
	EXPECT_EQ(told.Badges.front().Severity, ESeverity::Info) << "nothing is wrong with it";
	EXPECT_EQ(told.Badges.front().Problem, "REF001 старе ім'я");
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

// An import setting or a label is in the meta alone, and the tile says that the asset was changed, as $Vcs does.
TEST(AssetTileTest, ItsLetterIsTheStateOfTheSourceAndTheMetaTogether)
{
	FRT_TEST_MEMORY_POOL();
	const test::rules::CRulesTree tree("Літера плитки");
	tree.WriteProjectRules("FormatVersion: 1\nScan:\n  Raw: [ \"/Project/**/*.bin\" ]\n");
	SAssetMeta meta;
	meta.Guid = MakeProvisionalGuid("the letter of a tile");
	FString text;
	ASSERT_TRUE(EmitMeta(meta, text));
	tree.WriteProjectContent("Камінь.bin", "x");
	tree.WriteProjectContent("Камінь.bin.meta", text);
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 1u });
	test::CRecordingVcsProvider provider;
	SLifecycleDesc lifecycle;
	lifecycle.Providers = { { ProjectMountId, &provider } };
	lifecycle.ProjectSalt = "the letter of a tile";
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	desc.bLoadSnapshots = false;
	desc.bSnapshotAtShutDown = false;
	desc.Lifecycle = &lifecycle;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	const auto status = [&] (FStringView Relative, EVcsState State, FStringView Owner)
	{
		provider.SetStatus(
			FString::FromPath(tree.Tree.ProjectContent() / Relative.ToPath()), SVcsStatus { State, FString(Owner) });
	};
	status("Камінь.bin", EVcsState::Clean, {});
	status("Камінь.bin.meta", EVcsState::LockedByOther, "Олена");
	VcsStatusTable_T table(registry, pool, 0u);
	uint64 now = 1000u;
	ASSERT_TRUE(test::WaitUntil([&]
	{
		pool.PumpCompletions();
		registry.Pump();
		table.Pump(++now);
		return table.GetRevision() != 0u;
	}, std::chrono::seconds(30)));
	const std::shared_ptr<const CRegistryView> view = registry.Acquire();
	const std::optional<SRecordId> record = view->FindByPath("/Project/Камінь.bin");
	ASSERT_TRUE(record.has_value());
	AssetTileSources_H sources;
	sources.VcsStatus = &table;
	const AssetTile_D tile = MakeAssetTile(*view, *record, sources);
	EXPECT_EQ(tile.Vcs, EVcsState::LockedByOther);
	EXPECT_EQ(tile.VcsOwner, "Олена");
	table.Quiesce();
	registry.ShutDown();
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
	EXPECT_EQ(DescribeVcs("Git", Untracked, {}), "Git: not in version control");
	EXPECT_EQ(DescribeVcs("Git", LockedByOther, "Олена"), "Git: locked by Олена");
	EXPECT_EQ(DescribeVcs("", Modified, {}), "Modified");
	EXPECT_EQ(DescribeVcs("Git", Clean, {}), "");
}
#endif
