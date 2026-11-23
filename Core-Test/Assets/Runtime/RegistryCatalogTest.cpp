// CRegistryCatalog (Assets/Catalog/RegistryCatalog.h; M6 decisions 4, 22, 37, 52; piece G6): the dev registry's live view
// read as the loader's ICatalog. Over a registry of an empty scratch project (non-ASCII path) and records committed as the
// registry's own (CommitForTest): a texture that absorbed a GUID, a model with a sub-entry that absorbed another, a table
// with rows, an input map with a primary name. Invariants:
// - every id the catalog returns is canonical: a canonical id resolves to itself, an absorbed GUID to the record, a
//   sub-entry of a consolidated asset addressed by its former GUID to the sub-entry; an unknown id is invalid;
// - Find gives the asset type, reflected type and, for a table, its first row's type; ForEachHardDependency yields the
//   resolved Hard edges' targets once each, a Row edge as its table, and never an EditorOnly or Build edge;
// - paths (with "#label"), primary names and table rows resolve; debug names name data as people do and files by path;
// - the scan state is the registry's, and complete for good once the registry is quiesced; Tick(Frame) pumps the registry
//   and DrainChanged then lists each changed record once; an idle registry has no deadline;
// - decision 37: for an asset Find was asked about, DrainChanged lists only a change of what it loads from (its source,
//   its importer's settings, its types, its edges), never a tag-only edit, a file row alone, a rule file alone or a
//   compaction; after a window the ring cannot list, such an asset is listed only if it changed, any other record always.
#include <gtest/gtest.h>

#include <algorithm>
#include <vector>

#include "Assets/Registry/AssetRegistryTestAccess.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Rules/RulesTestUtils.h"

#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Jobs/WorkerPool.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::registry_test;


namespace
{
SAssetId64 Id64Of (const SGuid& Guid, uint64 SubId = 0u)
{
	return MakeAssetId64(SAssetId { Guid, SubId });
}

SEdgeDecl MakeEdge (const SAssetId& Target, EDepFlags Flags)
{
	SEdgeDecl edge;
	edge.Target = Target;
	edge.Flags = Flags | EDepFlags::Declared;
	return edge;
}
}


TEST(RegistryCatalog, AnswersTheLoadersQuestionsCanonicallyFromTheLiveView)
{
	test::rules::CRulesTree tree("Каталог 目录");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	CRegistryCatalog catalog(registry);
	EXPECT_TRUE(catalog.IsInitialScanComplete());

	const reflect::SCoreTypeIds& types = reflect::core_types::Get();
	const SGuid texture = MakeProvisionalGuid("/Project/T/A.png");
	const SGuid absorbed = MakeDerivedGuid(SGuid {}, "catalog-test", "absorbed");
	const SGuid model = MakeProvisionalGuid("/Project/M/Hero.gltf");
	const SGuid formerModel = MakeDerivedGuid(SGuid {}, "catalog-test", "former model");
	const SGuid table = MakeProvisionalGuid("/Project/D/Shapes.frt");
	const SGuid editorOnly = MakeProvisionalGuid("/Project/T/Editor.png");
	const SGuid built = MakeProvisionalGuid("/Project/T/Built.png");
	const uint64 body = MakeSubId("mesh:Body");
	const uint64 fire = MakeRowId("Fire");
	{
		SRegistryDelta delta;
		AddTexture(delta, "/Project/T/Editor.png");
		AddTexture(delta, "/Project/T/Built.png");
		delta.FileUpserts.push_back(MakeFile("/Project/T/A.png"));
		SRecordUpsert a = MakeRecord("/Project/T/A.png");
		a.Aliases = { SAssetId { absorbed, 0u } };
		delta.RecordUpserts.push_back(std::move(a));

		delta.FileUpserts.push_back(MakeFile("/Project/D/Shapes.frt"));
		SRecordUpsert shapes = MakeRecord("/Project/D/Shapes.frt", types.DataTable, "Document");
		shapes.AssetType = EAssetTypeIndex::DataTable;
		shapes.SubEntries.push_back(SSubEntryDecl { "Fire", fire, types.Mesh, ERecordFlags::None, {} });   // a row: a label without ':'
		shapes.SubEntries.push_back(SSubEntryDecl { "Ice", MakeRowId("Ice"), types.Mesh, ERecordFlags::None, {} });
		delta.RecordUpserts.push_back(std::move(shapes));

		delta.FileUpserts.push_back(MakeFile("/Project/M/Hero.gltf"));
		SRecordUpsert hero = MakeRecord("/Project/M/Hero.gltf", types.Model, "Model.Gltf");
		hero.SubEntries.push_back(SSubEntryDecl { "mesh:Body", 0u, types.Mesh, ERecordFlags::None, {} });
		hero.Aliases = { SAssetId { formerModel, 0u } };
		hero.Edges = {
			MakeEdge(SAssetId { absorbed, 0u }, EDepFlags::Hard),                  // through the alias: the texture
			MakeEdge(SAssetId { table, fire }, EDepFlags::Hard | EDepFlags::Row),  // a row: its table
			MakeEdge(SAssetId { texture, 0u }, EDepFlags::Hard),                   // the texture again: once
			MakeEdge(SAssetId { editorOnly, 0u }, EDepFlags::Hard | EDepFlags::EditorOnly),
			MakeEdge(SAssetId { built, 0u }, EDepFlags::Build),
			MakeEdge(SAssetId { MakeDerivedGuid(SGuid {}, "catalog-test", "nowhere"), 0u }, EDepFlags::Hard),   // unresolved
		};
		delta.RecordUpserts.push_back(std::move(hero));

		delta.FileUpserts.push_back(MakeFile("/Project/I/Player.frtinputmap"));
		SRecordUpsert map = MakeRecord("/Project/I/Player.frtinputmap", types.InputActionMap, "Input.Legacy");
		map.Flags = ERecordFlags::Primary;
		map.PrimaryName = "Player";
		delta.RecordUpserts.push_back(std::move(map));
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}

	// Ids.
	const SAssetId64 textureId = Id64Of(texture);
	const SAssetId64 tableId = Id64Of(table);
	const SAssetId64 modelId = Id64Of(model);
	EXPECT_EQ(catalog.ResolveAlias(textureId), textureId);
	EXPECT_EQ(catalog.ResolveAlias(Id64Of(absorbed)), textureId) << "an absorbed GUID";
	EXPECT_EQ(catalog.ResolveAlias(Id64Of(formerModel, body)), Id64Of(model, body)) << "a sub-entry by its asset's former GUID";
	EXPECT_EQ(catalog.ResolveAlias(Id64Of(model, body)), Id64Of(model, body));
	EXPECT_FALSE(catalog.ResolveAlias(Id64Of(MakeDerivedGuid(SGuid {}, "catalog-test", "nowhere"))).IsValid());

	// Records.
	const std::optional<SCatalogEntry> a = catalog.Find(textureId);
	ASSERT_TRUE(a.has_value());
	EXPECT_EQ(a->AssetType, EAssetTypeIndex::Texture);
	EXPECT_EQ(a->Type, types.Texture);
	EXPECT_EQ(a->RowType, reflect::InvalidTypeId);
	const std::optional<SCatalogEntry> shapes = catalog.Find(tableId);
	ASSERT_TRUE(shapes.has_value());
	EXPECT_EQ(shapes->AssetType, EAssetTypeIndex::DataTable);
	EXPECT_EQ(shapes->RowType, types.Mesh) << "the first row's type";
	EXPECT_FALSE(catalog.Find(Id64Of(absorbed)).has_value()) << "Find takes canonical ids only";

	// Hard edges.
	std::vector<std::pair<SAssetId64, bool>> deps;
	catalog.ForEachHardDependency(modelId, [&] (SAssetId64 Target, bool bRow) { deps.emplace_back(Target, bRow); });
	const std::vector<std::pair<SAssetId64, bool>> expected { { textureId, false }, { tableId, true } };
	EXPECT_EQ(deps, expected) << "resolved Hard edges once each, a row as its table, no EditorOnly or Build edge";

	// Text.
	EXPECT_EQ(catalog.ResolvePath("/Project/T/A.png"), std::optional<SAssetId64>(textureId));
	EXPECT_EQ(catalog.ResolvePath("/project/t/a.PNG"), std::optional<SAssetId64>(textureId)) << "the portable fold";
	EXPECT_EQ(catalog.ResolvePath("/Project/M/Hero.gltf#mesh:Body"), std::optional<SAssetId64>(Id64Of(model, body)));
	EXPECT_FALSE(catalog.ResolvePath("/Project/T/None.png").has_value());
	EXPECT_EQ(catalog.ResolveRow(tableId, "Fire"), std::optional<SAssetId64>(Id64Of(table, fire)));
	EXPECT_FALSE(catalog.ResolveRow(tableId, "Wind").has_value());
	EXPECT_EQ(catalog.ResolvePrimary("InputMap", "Player"), std::optional<SAssetId64>(Id64Of(MakeProvisionalGuid("/Project/I/Player.frtinputmap"))));
	FString name;
	catalog.GetDebugName(tableId, name);
	EXPECT_EQ(name, "DataTable:Shapes");
	name.Clear();
	catalog.GetDebugName(textureId, name);
	EXPECT_EQ(name, "/Project/T/A.png");
	name.Clear();
	catalog.GetDebugName(SAssetId64 { 0x1234u }, name);
	EXPECT_EQ(name, "0000000000001234");

	// Changes and commits.
	std::vector<SAssetId64> changed;
	catalog.Tick(EPumpScope::Frame);
	catalog.DrainChanged([&] (SAssetId64 Id) { changed.push_back(Id); });
	changed.clear();
	{
		SRegistryDelta delta;
		AddTexture(delta, "/Project/T/A.png", 128, 128);   // modified: its source rewritten (a tag-only edit lists nothing for
		delta.FileUpserts.back().Size = 200u;               // an asset Find was asked about)
		delta.RecordUpserts.back().Aliases = { SAssetId { absorbed, 0u } };
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	catalog.Tick(EPumpScope::Frame);
	catalog.DrainChanged([&] (SAssetId64 Id) { changed.push_back(Id); });
	EXPECT_EQ(changed, std::vector<SAssetId64> { textureId });
	changed.clear();
	catalog.Tick(EPumpScope::Wait);
	catalog.DrainChanged([&] (SAssetId64 Id) { changed.push_back(Id); });
	EXPECT_TRUE(changed.empty()) << "each change once";
	EXPECT_LT(catalog.GetNextDeadline(), 0.0) << "an idle registry has nothing due";

	registry.Quiesce();
	EXPECT_TRUE(catalog.IsInitialScanComplete());
	registry.ShutDown();
}

// Decision 37 and ICatalog::DrainChanged: for an asset the loader asked about (Find), only a change of what it loads from -
// its source file's row, its importer's settings (the AnalyzeStamp), its types, its edges - is listed. A commit that
// changes no record (a file row alone, a rule file alone: the registry's bRefreshAll over an empty window), a tag-only
// edit and a table compaction list nothing; its source rewritten, and its record analyzed again with other settings, list
// it once; an id the catalog did not know that then appears is listed. After a window the ring cannot list (an image
// adopted) an asset the loader asked about that did not change is not listed, and one it never asked about is (a slot the
// catalog cannot know of may hold it).
TEST(RegistryCatalog, OnlyAChangeOfWhatAnAssetLoadsFromIsListedForAnAssetTheLoaderAskedAbout)
{
	test::rules::CRulesTree tree("Каталог зміни 变更");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	CRegistryCatalog catalog(registry);
	{
		SRegistryDelta delta;
		AddTexture(delta, "/Project/T/A.png");
		AddTexture(delta, "/Project/T/B.png");
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	const SAssetId64 a = Id64Of(MakeProvisionalGuid("/Project/T/A.png"));
	const SAssetId64 b = Id64Of(MakeProvisionalGuid("/Project/T/B.png"));
	const SAssetId64 late = Id64Of(MakeProvisionalGuid("/Project/T/Late.png"));
	const auto drain = [&]
	{
		std::vector<SAssetId64> changed;
		catalog.Tick(EPumpScope::Frame);
		catalog.DrainChanged([&] (SAssetId64 Id) { changed.push_back(Id); });
		return changed;
	};
	(void)drain();
	ASSERT_TRUE(catalog.Find(a).has_value()) << "the loader asks about A (a slot of A is made now); never about B";
	EXPECT_FALSE(catalog.Find(late).has_value()) << "nor yet about Late";

	{
		SRegistryDelta delta;
		delta.FileUpserts.push_back(MakeFile("/Project/T/ReadMe.txt", 10u, EFileClass::Unclaimed));
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	EXPECT_EQ(drain(), std::vector<SAssetId64> {}) << "a file row alone: no record changed";

	{
		SRegistryDelta delta;
		AddTexture(delta, "/Project/T/A.png", 128, 128);   // the same file row, other tags
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	EXPECT_EQ(drain(), std::vector<SAssetId64> {}) << "a tag-only edit";

	SAssetRegistryTestAccess::GetStore(registry).CompactTables();
	EXPECT_EQ(drain(), std::vector<SAssetId64> {}) << "a compaction renumbers rows and changes no record";

	{
		SRegistryDelta delta;
		AddTexture(delta, "/Project/T/A.png", 128, 128);
		delta.FileUpserts.back().Size = 200u;   // its source rewritten
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	EXPECT_EQ(drain(), std::vector<SAssetId64> { a }) << "its source changed";

	{
		SRegistryDelta delta;
		delta.RuleFileUpserts.push_back(SRuleFileUpsert { "Project", "", 0x5eedu });   // the project's Config/Assets.yml
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	EXPECT_EQ(drain(), std::vector<SAssetId64> {}) << "a rule file alone: the records whose settings it changes are analyzed again";

	{
		SRegistryDelta delta;
		AddTexture(delta, "/Project/T/A.png", 128, 128);
		delta.FileUpserts.back().Size = 200u;
		delta.RecordUpserts.back().AnalyzeStamp = 0x5eedu;   // analyzed again with other settings (a rule file's, its meta's)
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	EXPECT_EQ(drain(), std::vector<SAssetId64> { a }) << "its importer's settings changed";

	{
		SRegistryDelta delta;
		AddTexture(delta, "/Project/T/Late.png");
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	EXPECT_EQ(drain(), std::vector<SAssetId64> { late }) << "an id the catalog did not know appeared";

	CRegistryStore& store = SAssetRegistryTestAccess::GetStore(registry);
	store.AdoptImage(store.Live().ExportImage({}), store.GetRevision() + 1u);
	const std::vector<SAssetId64> afterImage = drain();
	EXPECT_EQ(std::count(afterImage.begin(), afterImage.end(), a), 0) << "asked about, unchanged";
	EXPECT_EQ(std::count(afterImage.begin(), afterImage.end(), late), 0) << "asked about, unchanged";
	EXPECT_EQ(std::count(afterImage.begin(), afterImage.end(), b), 1) << "never asked about: listed, as it may have changed";

	registry.Quiesce();
	registry.ShutDown();
}

// Decision 52 across Quiesce: an initial scan Quiesce cut short never completes (E6), and the catalog reports the scan
// complete then, so a request waiting for it resolves - or fails as unknown - instead of waiting for good.
TEST(RegistryCatalog, AQuiescedRegistrysScanCountsAsCompleteForTheLoader)
{
	test::rules::CRulesTree tree("Каталог тиша 静");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	for (uint32 i = 0u; i < 50u; ++i)
	{
		tree.WriteProjectContent(FString::Format("Bin/F{}.txt", i).View(), "x");
	}
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 1u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	CAssetRegistry registry(std::move(desc));
	CRegistryCatalog catalog(registry);
	EXPECT_FALSE(catalog.IsInitialScanComplete()) << "before Start";
	registry.Start();
	registry.Quiesce();
	EXPECT_TRUE(registry.IsQuiesced());
	EXPECT_TRUE(catalog.IsInitialScanComplete()) << "complete or cut short: either way it will not move again";
	registry.ShutDown();
}
