// What runtime queries see in dev is what a package has (Assets/Catalog/DevCatalogView.h, Assets/Cook/CookMembers.h; design
// §10.6), over real registries of scratch projects:
// - the ids in the view are the ids of the registry that a real cook writes, for a target with an RHI and one without, with
//   every reason to leave an asset out in the project: Cook: Never, EditorOnly and DevelopmentOnly, a Targets: block either
//   way, Types.Exclude, a kind the cook does not convert, a texture for a target with no RHI, a primary type's Cook:. IsShipped
//   says the same record by record;
// - an asset whose importer's tool is missing here is in the view, since the package needs it: the cook fails on it (IMP010);
// - the view is made at the first question after a commit, and only the touched types' tables; an edited rule file makes all
//   of it, and a rule that depends on the target is resolved once per change of its record;
// - a bundle's owner is listed as changed once other members of it ship;
// - whether a query may name an asset by its path is what the project's rule file says (Cook.PathLookup);
// - `validate` reports a primary asset outside its type's directories (RULE003).
#include "BuildConfig.h"

#if FRT_WITH_DEV_TOOLS
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <vector>

#include "Assets/Catalog/CatalogTestTypes.h"
#include "Assets/Registry/ToolRecordTestSupport.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Runtime/BoundedWaits.h"
#include "TestCommon.h"
#include "TestProcess.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/CatalogQuery.h"
#include "Assets/Catalog/CatalogViewBuilder.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Catalog/DevCatalogView.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/Cook/Cooker.h"
#include "Assets/Cook/CookMembers.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Targets.h"
#include "Jobs/WorkerPool.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/ScopedTestTypes.h"

using namespace frt;
using namespace frt::assets;


// Types of a module that comes late: a row type before and after it got meta::CookRowTags, and an asset with a cooked key.
namespace late
{
struct SPlainRow
{
	int32 Points = 0;
};

struct STaggedRow
{
	int32 Points = 0;
};

struct SBanner
{
	int32 Height = 0;
};

// A primary asset that names a relic in a bundle.
struct SHero
{
	TSoftAssetRef<test::catalog::SRelic> Icon;
};
}

FRT_DECLARE_TYPE(late::SPlainRow, "CatalogTest.LateRow");
FRT_DECLARE_TYPE(late::STaggedRow, "CatalogTest.LateRow");
FRT_DECLARE_TYPE(late::SBanner, "CatalogTest.LateBanner");
FRT_DECLARE_TYPE(late::SHero, "CatalogTest.LateHero");

FRT_REFLECT_STRUCT(late::SPlainRow, meta::TableRow)
	FRT_FIELD(Points)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(late::STaggedRow, meta::TableRow, meta::CookRowTags)
	FRT_FIELD(Points)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(late::SBanner, meta::DataAsset)
	FRT_FIELD(Height, meta::CookTag)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(late::SHero, meta::Primary("TestLateHero"))
	FRT_FIELD(Icon, meta::Bundle("UI"))
FRT_REFLECT_END()


namespace
{
constexpr FStringLiteral MemberRules =
	"FormatVersion: 1\n"
	"Scan:\n"
	"  Raw: [ \"/Project/Bin/*.bin\" ]\n"
	"Rules:\n"
	"  - { Match: \"/Project/Never/**\", Cook: Never }\n"
	"  - { Match: \"/Project/Editor/**\", Cook: EditorOnly }\n"
	"  - { Match: \"/Project/Dev/**\", Cook: DevelopmentOnly }\n"
	"  - { Match: \"/Project/OnlyHeadless/**\", Cook: Never, Targets: { Win64-Headless: { Cook: Always } } }\n"
	"  - { Match: \"/Project/NoHeadless/**\", Targets: { Win64-Headless: { Cook: Never } } }\n"
	"  - { Match: \"/Project/Relics/Kept.frt\", Cook: Always }\n"
	"PrimaryAssetTypes:\n"
	"  - { Type: CatalogTest.Relic, Directories: [ \"/Project/Relics/**\" ], Cook: Never }\n";

// A project tree and what a cook of it needs.
class DevCatalogViewTest : public ::testing::Test
{
protected:
	void SetUp () override
	{
		ASSERT_TRUE(Types.IsRegistered());
		// Named after the test's line: a cook's chunk files lie some 80 characters below the tree.
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Tree = std::make_unique<test::rules::CRulesTree>(FString::Format("Вигляд 视图 {}", test->line()).View());
		Tree->WriteEngineRules("FormatVersion: 1\n");
		Tree->WriteProjectRules("FormatVersion: 1\n");
		FString error;
		ASSERT_TRUE(Ddc.Open(Tree->Tree.Root / "Ddc", &error)) << error.CStr();
		Pool = std::make_unique<jobs::CWorkerPool>(jobs::SWorkerPoolDesc { .ThreadCount = 4u });
	}

	void TearDown () override
	{
		if (Registry)
		{
			Registry->ShutDown();
			Registry.reset();
		}
		Watcher.reset();
		Pool.reset();
		Ddc.Close();
		Tree.reset();
	}

	// A file below /Project and its meta, with a GUID of its path.
	void Write (FStringView Relative, FStringView Text) const
	{
		Tree->WriteProjectContent(Relative, Text);
		SAssetMeta meta;
		meta.Guid = MakeDerivedGuid(SGuid {}, "dev-catalog-view", Relative);
		FString metaText;
		ASSERT_TRUE(EmitMeta(meta, metaText));
		Tree->WriteProjectContent(FString::Format("{}.meta", Relative).View(), metaText.View());
	}

	// bWatch: as the project's writer with a file watcher over the tree, which is how an edited Config/Assets.yml reaches a
	// running registry (Flush waits for the watcher in a writer alone).
	void StartRegistry (bool bWatch = false)
	{
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(Tree->Resolve());
		if (bWatch)
		{
			SFileWatcherSettings settings;
			settings.SettleMs = 50u;
			Watcher = std::make_unique<CFileWatcherService>(settings);
			for (const SMount& mount : desc.Mounts->GetMounts())
			{
				Watcher->AddMount(mount.ContentDir);
				Watcher->AddMount(mount.RulesFile.parent_path());
			}
			desc.Watcher = Watcher.get();
			desc.bWriter = true;
		}
		desc.Pool = Pool.get();
		Registry = std::make_unique<CAssetRegistry>(std::move(desc));
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
		ASSERT_TRUE(Settle());
	}

	[[nodiscard]] bool Settle () const
	{
		return test::WaitUntil([this] { Pool->PumpCompletions(); Registry->Pump(); return Registry->IsIdle(); }, std::chrono::seconds(60));
	}

	void Rescan (std::initializer_list<FStringView> MountPaths) const
	{
		ASSERT_TRUE(Registry->ScanPathsSynchronous(std::vector<FString>(MountPaths.begin(), MountPaths.end()), 60.0));
		ASSERT_TRUE(Settle());
	}

	SCookResult Cook (ETarget Target, const std::filesystem::path& Output)
	{
		CDdcChunkSource chunks(Ddc.GetRoot());
		SBuildServiceDesc service;
		service.Ddc = &Ddc;
		service.Registry = Registry.get();
		service.Pool = Pool.get();
		service.ChunkSource = &chunks;
		service.Heap = &Heap;
		service.Target = Target;
		FString error;
		const std::unique_ptr<CBuildService> builds = CreateBuildService(service, &error);
		EXPECT_NE(builds, nullptr) << error.CStr();
		SCookDesc desc;
		desc.Registry = Registry.get();
		desc.Service = builds.get();
		desc.OutputDir = Output;
		desc.Options.bKeepGoing = true;
		desc.Options.BuildWaitSeconds = 60.0;
		return RunCook(desc);
	}

	// The mount paths of the assets with these ids, sorted: what a failure prints.
	[[nodiscard]] std::vector<FString> PathsOf (std::span<const uint64> Ids) const
	{
		std::vector<FString> paths;
		for (const uint64 id : Ids)
		{
			SAssetData data;
			const std::optional<SRecordId> record = Registry->Live().Find(SAssetId64 { id });
			paths.push_back(record && Registry->Live().GetRecord(*record, data) ? FString(data.MountPath) : FString::Format("no record {:016x}", id));
		}
		std::sort(paths.begin(), paths.end());
		return paths;
	}

	[[nodiscard]] static std::vector<uint64> IdsOf (const SCatalogView& View)
	{
		std::vector<uint64> ids;
		for (const SCatalogTable& table : View.Types)
		{
			ids.insert(ids.end(), table.Ids.begin(), table.Ids.end());
		}
		return ids;
	}

	// The view of this registry as Target's package would have it.
	void BuildFor (ETarget Target, SCatalogViewData& Out) const
	{
		CStoredCookRules rules(Registry->GetRules(), Target);
		CCookMembers members(Registry->Live(), rules, false);
		BuildCatalogView(Registry->Live(), members, MakeCookedKeys(Registry->GetRules().GetCookedTags()), Out);
	}

	test::catalog::CCatalogTestTypes Types;
	std::unique_ptr<test::rules::CRulesTree> Tree;
	CDerivedDataCache Ddc;
	CAssetHeap Heap;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	std::unique_ptr<CFileWatcherService> Watcher;   // outlives the registry, which subscribes to it
	std::unique_ptr<CAssetRegistry> Registry;
};

[[nodiscard]] FString DescribeProblems (const SCookResult& Result) { return test::rules::DescribeDiagnostics(Result.Problems); }
}


TEST_F(DevCatalogViewTest, TheViewHasTheAssetsThatACookShips)
{
	Tree->WriteProjectRules(MemberRules);
	constexpr FStringLiteral gear = "$type: CatalogTest.Gear\nArmor: 3\n";
	for (const FStringView folder : { FStringView("Kept"), FStringView("Never"), FStringView("Editor"), FStringView("Dev"), FStringView("OnlyHeadless"),
		FStringView("NoHeadless") })
	{
		Write(FString::Format("{}/{}Gear.frt", folder, folder), gear);
	}
	Tree->WriteProjectContent("Excluded/Assets.yml", "FormatVersion: 1\nTypes:\n  Exclude: [ CatalogTest.Shield ]\n");
	Write("Excluded/Shield.frt", "$type: CatalogTest.Shield\n");
	Write("Kept/Shield.frt", "$type: CatalogTest.Shield\n");
	Write("Relics/Crown.frt", "$type: CatalogTest.Relic\nTitle: Crown\n");
	Write("Relics/Kept.frt", "$type: CatalogTest.Relic\nTitle: Kept\n");
	Write("Kept/Relic.frt", "$type: CatalogTest.Relic\nTitle: Elsewhere\n");
	Write("Tables/Stats.frt", "$type: frt.DataTable\n$rowType: CatalogTest.StatRow\nRows:\n  Orc: { Points: 3 }\n  Elf: { Points: 4 }\n");
	Write("Input/IA_Jump.frtinputaction", "version: 1\naction: IA_Jump\ntype: Button\n");
	Write("Bin/Blob.bin", "bytes");
	// A 1x1 uncompressed 32-bit TGA.
	constexpr char tile[] = { 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 1, 0, 32, 0x28, 1, 2, 3, 127 };
	Write("Textures/Tile.tga", FStringView(tile, sizeof(tile)));
	StartRegistry();

	const CDevCatalogView dev(*Registry);
	for (const ETarget target : { ETarget::Win64_D3D12, ETarget::Win64_Headless })
	{
		SCOPED_TRACE(FString(GetTargetDesc(target).Name).CStr());
		const std::filesystem::path output = GetCookedDir(Tree->Tree.ProjectDir(), target);
		const SCookResult cook = Cook(target, output);
		ASSERT_TRUE(cook.bSucceeded) << DescribeProblems(cook).CStr();
		CCookedRegistry cooked;
		SDiagnostic error;
		ASSERT_TRUE(cooked.Mount(output / "Content", target, &error)) << error.Message.CStr();
		std::vector<uint64> shipped;
		for (const uint64 id : cooked.GetIds())
		{
			const std::optional<uint32> record = cooked.FindRecord(SAssetId64 { id });
			if (record && (cooked.GetRecordFlags(*record) & cooked_registry::RecordFlagRaw) == 0u)
			{
				shipped.push_back(id);   // not the raw copy of a kind the cook does not convert
			}
		}
		SCatalogViewData view;
		BuildFor(target, view);
		EXPECT_TRUE(view.Errors.empty());
		EXPECT_EQ(PathsOf(IdsOf(view.View)), PathsOf(shipped));
		EXPECT_GE(shipped.size(), 6u);
		const std::vector<FString> paths = PathsOf(shipped);
		const auto ships = [&paths] (FStringView Path) { return std::find(paths.begin(), paths.end(), Path) != paths.end(); };
		const bool bHeadless = target == ETarget::Win64_Headless;
		EXPECT_EQ(ships("/Project/OnlyHeadless/OnlyHeadlessGear.frt"), bHeadless);
		EXPECT_EQ(ships("/Project/NoHeadless/NoHeadlessGear.frt"), !bHeadless);
		EXPECT_EQ(ships("/Project/Textures/Tile.tga"), !bHeadless) << "a target with no RHI has no textures";
		EXPECT_FALSE(ships("/Project/Relics/Crown.frt")) << "its type's Cook: Never";
		EXPECT_TRUE(ships("/Project/Relics/Kept.frt")) << "a rule of the file is stronger than its type's";
		EXPECT_TRUE(ships("/Project/Kept/Relic.frt")) << "outside the entry's Directories";

		if (target == GetCurrentTarget())
		{
			EXPECT_EQ(PathsOf(IdsOf(*dev.GetView())), paths);
			Registry->Live().ForEachRecord([&] (SRecordId Record)
			{
				SAssetData data;
				ASSERT_TRUE(Registry->Live().GetRecord(Record, data));
				EXPECT_EQ(dev.IsShipped(Record), ships(data.MountPath)) << FString(data.MountPath).CStr();
				Registry->Live().ForEachSubEntry(Record, [&] (SRecordId Row) { EXPECT_EQ(dev.IsShipped(Row), ships(data.MountPath)) << "a row: its table"; });
			});
		}
	}
}

TEST_F(DevCatalogViewTest, AnAssetWhoseToolIsMissingIsInTheViewAndFailsTheCook)
{
	using namespace test::tool_records;
	CScopedToolRecords tool;
	ASSERT_TRUE(tool.IsRegistered());
	ToolRecordsState().bMainBuild = true;
	tool.Tool.SetMissing(FString());
	CExternalTools::Get().SetToolForTest(&tool.Tool);
	Write("Boats/Boat.rtool", "label hull\n");
	Write("Kept/Gear.frt", "$type: CatalogTest.Gear\n");
	StartRegistry();
	const std::optional<SRecordId> boat = Registry->Live().FindByPath("/Project/Boats/Boat.rtool");
	ASSERT_TRUE(boat);

	const CDevCatalogView dev(*Registry);
	EXPECT_TRUE(dev.IsShipped(*boat)) << "a package without it would be another game: the machine lacks the tool, not the project the asset";
	EXPECT_EQ(PathsOf(IdsOf(*dev.GetView())), (std::vector<FString> { "/Project/Boats/Boat.rtool", "/Project/Kept/Gear.frt" }));
	const SCookResult cook = Cook(GetCurrentTarget(), GetCookedDir(Tree->Tree.ProjectDir(), GetCurrentTarget()));
	EXPECT_FALSE(cook.bSucceeded);
	EXPECT_EQ(test::rules::CountCode(cook.Problems, Imp010), 1u) << DescribeProblems(cook).CStr();
	// The registry goes before the scoped importer it calls.
	Registry->ShutDown();
	Registry.reset();
}

TEST_F(DevCatalogViewTest, ACommitThatTouchesOneTypeMakesOneTableAndARuleFileMakesAll)
{
	Tree->WriteProjectRules("FormatVersion: 1\nRules:\n  - { Match: \"/Project/Ruled/**\", Targets: { Win64-D3D12: { Cook: Never }, Win64-Headless: { Cook: Never } } }\n");
	Write("Gear/A.frt", "$type: CatalogTest.Gear\nArmor: 1\n");
	Write("Ruled/B.frt", "$type: CatalogTest.Gear\nArmor: 2\n");
	Write("Relics/Crown.frt", "$type: CatalogTest.Relic\nTitle: Crown\n");
	StartRegistry(true);
	const CDevCatalogView dev(*Registry);
	EXPECT_EQ(dev.GetCounters().WholeBuilds, 0u) << "nothing before it is asked for";
	EXPECT_EQ(PathsOf(IdsOf(*dev.GetView())), (std::vector<FString> { "/Project/Gear/A.frt", "/Project/Relics/Crown.frt" })) << "the block counts";
	const SDevCatalogViewCounters first = dev.GetCounters();
	EXPECT_EQ(first.WholeBuilds, 1u);
	EXPECT_EQ(first.RulesResolved, 3u) << "the block may change any file's rule here";
	(void)dev.GetView();
	EXPECT_EQ(dev.GetCounters().TypeTables, first.TypeTables) << "no commit, nothing made";

	Write("Gear/A.frt", "$type: CatalogTest.Gear\nArmor: 7\n");
	Rescan({ "/Project/Gear/A.frt" });
	const SCatalogView& view = *dev.GetView();
	const SCatalogTable& gear = *FindCatalogTypeTable(view, Types.Gear);
	ASSERT_EQ(gear.Ids.size(), 1u);
	EXPECT_EQ(FindCatalogColumn(gear, "Armor")->Cells[0], 7u);
	const SDevCatalogViewCounters second = dev.GetCounters();
	EXPECT_EQ(second.WholeBuilds, 1u);
	EXPECT_EQ(second.TypeTables - first.TypeTables, 1u) << "Gear's alone";
	EXPECT_EQ(second.RulesResolved - first.RulesResolved, 1u) << "the changed record's alone";

	Tree->WriteProjectRules("FormatVersion: 1\nCook:\n  CookedTags: { CatalogTest.Gear: [ $Labels ] }\n");
	ASSERT_TRUE(Registry->Flush(60.0));
	ASSERT_EQ(Registry->GetRules().GetCookedTags().size(), 1u);
	EXPECT_EQ(PathsOf(IdsOf(*dev.GetView())), (std::vector<FString> { "/Project/Gear/A.frt", "/Project/Relics/Crown.frt", "/Project/Ruled/B.frt" }));
	EXPECT_EQ(dev.GetCounters().WholeBuilds, 2u);
	EXPECT_NE(FindCatalogColumn(*FindCatalogTypeTable(*dev.GetView(), Types.Gear), "$Labels"), nullptr) << "a key the rule file lists now";
	EXPECT_EQ(dev.GetCounters().RulesResolved, 0u) << "no rule depends on the target any more";
}

// Where a rule depends on the target the registry's column is not asked, and an edit of a meta's Cook: that leaves the column
// as it was changes no record: the file's row alone says that its meta is another.
TEST_F(DevCatalogViewTest, AMetaEditedAloneCountsWhereTheRuleDependsOnTheTarget)
{
	Tree->WriteProjectRules("FormatVersion: 1\nRules:\n"
		"  - { Match: \"/Project/Ruled/**\", Cook: Always, Targets: { Win64-D3D12: { Cook: Never }, Win64-Headless: { Cook: Never } } }\n");
	Write("Gear/A.frt", "$type: CatalogTest.Gear\n");
	Write("Ruled/B.frt", "$type: CatalogTest.Gear\n");
	Write("Relics/Crown.frt", "$type: CatalogTest.Relic\n");
	StartRegistry();
	const CDevCatalogView dev(*Registry);
	const std::vector<FString> without { "/Project/Gear/A.frt", "/Project/Relics/Crown.frt" };
	const std::vector<FString> with { "/Project/Gear/A.frt", "/Project/Relics/Crown.frt", "/Project/Ruled/B.frt" };
	EXPECT_EQ(PathsOf(IdsOf(*dev.GetView())), without);

	const auto writeCook = [this] (std::optional<ECookRule> Cook)
	{
		SAssetMeta meta;
		meta.Guid = MakeDerivedGuid(SGuid {}, "dev-catalog-view", "Ruled/B.frt");
		meta.Cook = Cook;
		FString text;
		ASSERT_TRUE(EmitMeta(meta, text));
		Tree->WriteProjectContent("Ruled/B.frt.meta", text.View());
		Rescan({ "/Project/Ruled" });
	};
	const SDevCatalogViewCounters before = dev.GetCounters();
	writeCook(ECookRule::Always);
	EXPECT_EQ(PathsOf(IdsOf(*dev.GetView())), with) << "the meta is stronger than the rule and its block";
	const SDevCatalogViewCounters after = dev.GetCounters();
	EXPECT_EQ(after.WholeBuilds, before.WholeBuilds);
	EXPECT_EQ(after.TypeTables - before.TypeTables, 1u) << "Gear's alone";
	EXPECT_EQ(after.RulesResolved - before.RulesResolved, 1u) << "its file's alone";
	writeCook(std::nullopt);
	EXPECT_EQ(PathsOf(IdsOf(*dev.GetView())), without) << "the block counts again";
	Write("Gear/A.frt", "$type: CatalogTest.Gear\nArmor: 3\n");
	Rescan({ "/Project/Gear" });
	const SDevCatalogViewCounters settled = dev.GetCounters();
	EXPECT_EQ(PathsOf(IdsOf(*dev.GetView())), without);
	EXPECT_EQ(dev.GetCounters().RulesResolved - settled.RulesResolved, 1u) << "a meta that was followed is not asked about again";
}

// What a bundle lists changes with its members' Cook: alone, and the manager reads a bundle again only when its owner is listed.
TEST_F(DevCatalogViewTest, AMemberThatStopsShippingListsTheOwnerOfTheBundle)
{
	const test::CScopedTestTypes hero({ test::TypeDescOf<late::SHero>() }, "Core-Test.LateHero");
	ASSERT_TRUE(hero.IsRegistered());
	Write("Relics/Crown.frt", "$type: CatalogTest.Relic\n");
	Write("Hero.frt", "$type: CatalogTest.LateHero\nIcon: /Project/Relics/Crown.frt\n");
	Write("Other.frt", "$type: CatalogTest.LateHero\n");
	StartRegistry();
	CRegistryCatalog catalog(*Registry);
	const auto idOf = [] (FStringView Relative) { return MakeAssetId64(SAssetId { MakeDerivedGuid(SGuid {}, "dev-catalog-view", Relative), 0u }); };
	const auto members = [&]
	{
		std::vector<SAssetId64> ids;
		EXPECT_TRUE(catalog.ForEachBundleMember(idOf("Hero.frt"), "UI", [&] (SAssetId64 Id) { ids.push_back(Id); }));
		return ids;
	};
	const auto drain = [&]
	{
		std::vector<SAssetId64> ids;
		catalog.DrainChanged([&] (SAssetId64 Id) { ids.push_back(Id); });
		return ids;
	};
	const auto writeCook = [&] (std::optional<ECookRule> Cook)
	{
		SAssetMeta meta;
		meta.Guid = MakeDerivedGuid(SGuid {}, "dev-catalog-view", "Relics/Crown.frt");
		meta.Cook = Cook;
		FString text;
		ASSERT_TRUE(EmitMeta(meta, text));
		Tree->WriteProjectContent("Relics/Crown.frt.meta", text.View());
		Rescan({ "/Project/Relics" });
	};
	const auto lists = [] (const std::vector<SAssetId64>& Ids, SAssetId64 Id) { return std::count(Ids.begin(), Ids.end(), Id); };
	const SAssetId64 owner = idOf("Hero.frt");
	ASSERT_TRUE(catalog.Find(owner).has_value());
	EXPECT_EQ(members(), std::vector<SAssetId64> { idOf("Relics/Crown.frt") });
	(void)drain();
	EXPECT_TRUE(drain().empty());

	writeCook(ECookRule::Never);
	EXPECT_EQ(lists(drain(), owner), 1);
	EXPECT_TRUE(members().empty());
	EXPECT_EQ(lists(drain(), owner), 0) << "once";
	writeCook(std::nullopt);
	const std::vector<SAssetId64> changed = drain();
	EXPECT_EQ(lists(changed, owner), 1);
	EXPECT_EQ(lists(changed, idOf("Other.frt")), 0) << "no bundle of it was asked for";
	EXPECT_EQ(members(), std::vector<SAssetId64> { idOf("Relics/Crown.frt") });
	// A commit that changes no member's shipping.
	Write("Relics/Orb.frt", "$type: CatalogTest.Relic\n");
	Rescan({ "/Project/Relics" });
	EXPECT_EQ(lists(drain(), owner), 0);
}

// A module that comes, or comes back changed, need not change the registry: no record is of its new type yet, and an attribute
// that ships what the records hold already makes nothing stale.
TEST_F(DevCatalogViewTest, ATypeThatRegistersWithNoCommitCounts)
{
	Write("Tables/Late.frt", "$type: frt.DataTable\n$rowType: CatalogTest.LateRow\nRows:\n  Orc: { Points: 3 }\n  Elf: { Points: 4 }\n");
	std::optional<test::CScopedTestTypes> plain(std::in_place, std::initializer_list<const reflect::STypeDesc*> { test::TypeDescOf<late::SPlainRow>() },
		"Core-Test.LateRow");
	ASSERT_TRUE(plain->IsRegistered());
	StartRegistry();
	const CDevCatalogView dev(*Registry);
	const SAssetId64 table = MakeAssetId64(SAssetId { MakeDerivedGuid(SGuid {}, "dev-catalog-view", "Tables/Late.frt"), 0u });
	ASSERT_NE(FindCatalogRowTable(*dev.GetView(), table), nullptr);
	EXPECT_FALSE(FindCatalogRowTable(*dev.GetView(), table)->bRowColumns);
	const uint64 revision = Registry->GetRevision();
	const uint64 viewRevision = dev.GetView()->Revision;

	// The row type again, with meta::CookRowTags.
	plain.reset();
	const test::CScopedTestTypes tagged({ test::TypeDescOf<late::STaggedRow>() }, "Core-Test.LateRow");
	ASSERT_TRUE(tagged.IsRegistered());
	ASSERT_EQ(Registry->GetRevision(), revision) << "nothing was committed";
	const SCatalogTable* rows = FindCatalogRowTable(*dev.GetView(), table);
	ASSERT_NE(rows, nullptr);
	EXPECT_TRUE(rows->bRowColumns);
	EXPECT_EQ(rows->Columns.size(), 1u) << "$Name";
	EXPECT_NE(dev.GetView()->Revision, viewRevision) << "the view says that its content changed, though the registry's did not";

	// A type with a cooked key that nothing is of.
	const uint32 wholeBuilds = dev.GetCounters().WholeBuilds;
	const test::CScopedTestTypes asset({ test::TypeDescOf<late::SBanner>() }, "Core-Test.LateAsset");
	ASSERT_TRUE(asset.IsRegistered());
	const SCatalogTable* banners = FindCatalogTypeTable(*dev.GetView(), test::CScopedTestTypes::Find<late::SBanner>());
	ASSERT_NE(banners, nullptr) << "a query on it finds nothing, and is no error";
	EXPECT_NE(FindCatalogColumn(*banners, "Height"), nullptr);
	EXPECT_EQ(Registry->GetRevision(), revision);
	EXPECT_EQ(dev.GetCounters().WholeBuilds, wholeBuilds + 1u);
	(void)dev.GetView();
	EXPECT_EQ(dev.GetCounters().WholeBuilds, wholeBuilds + 1u) << "once";
}

TEST_F(DevCatalogViewTest, TheCatalogKnowsFromTheRuleFileThatThePackageHasNoPaths)
{
	Tree->WriteProjectRules("FormatVersion: 1\nCook:\n  PathLookup: false\n");
	StartRegistry();
	EXPECT_FALSE(CRegistryCatalog(*Registry).HasPathLookup());
}

TEST_F(DevCatalogViewTest, ValidateReportsAPrimaryAssetOutsideItsTypesDirectories)
{
	Tree->WriteProjectRules("FormatVersion: 1\nPrimaryAssetTypes:\n  - { Type: CatalogTest.Relic, Directories: [ \"/Project/Relics/**\", \"/Project/Old/**\" ] }\n");
	Write("Relics/Crown.frt", "$type: CatalogTest.Relic\n");
	Write("Old/Shard.frt", "$type: CatalogTest.Relic\n");
	Write("Stray/Idol.frt", "$type: CatalogTest.Relic\n");
	Write("Stray/Boots.frt", "$type: CatalogTest.Gear\n");
	StartRegistry();
	SValidateOptions options;
	options.Mounts = &Registry->GetMounts();
	options.Rules = &Registry->GetRules();
	std::vector<SDiagnostic> problems;
	RunValidation(Registry->Live(), options, problems);
	std::erase_if(problems, [] (const SDiagnostic& Problem) { return Problem.Code != Rule003; });
	ASSERT_EQ(problems.size(), 1u) << test::rules::DescribeDiagnostics(problems).CStr();
	EXPECT_EQ(problems[0].Subject, "/Project/Stray/Idol.frt");
	EXPECT_EQ(problems[0].Severity, ESeverity::Warning);
	EXPECT_EQ(problems[0].Message, "a CatalogTest.Relic is expected in \"/Project/Relics/**\", \"/Project/Old/**\" (PrimaryAssetTypes, Config/Assets.yml:3): "
		"move the file there, or add its folder to Directories");
	// It ships like any other: the directories are a hint without a Cook:.
	const CDevCatalogView dev(*Registry);
	EXPECT_TRUE(dev.IsShipped(*Registry->Live().FindByPath("/Project/Stray/Idol.frt")));
}
#endif
