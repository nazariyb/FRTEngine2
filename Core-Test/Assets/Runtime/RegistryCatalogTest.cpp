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
//   its importer's settings, its types, its edges and the records they resolve to - a former GUID handed from one record to
//   another in one commit included), never a tag-only edit, a file row alone, a rule file alone or a
//   compaction; after a window the ring cannot list, such an asset is listed only if it changed, any other record always;
// - M7 decision 13's reverse notes (piece B7): a changed record notes every record that reaches it through declared Build
//   edges without Path (a material's `base:`), transitively - C -> B -> A: a change of A notes A, B and C, also when A is
//   removed and added again - and nothing else: an unrelated record is not noted, a Build|Path edge (a legacy texture path)
//   propagates nothing, a cycle ends; and InputsOf folds in its upstreams' InputsOf, so a loaded dependent is listed when
//   its base's inputs change and not for its base's label-only edit - with no depth cap (a head 70 bases above a rewritten
//   base is listed) and each upstream folded once however many paths reach it (a lattice of shared upstreams 24 levels
//   deep, 2^24 paths, is asked about and drained in well under a second).
// - M8 decision 25 (a live registry over a scratch project and its watcher): a rule edit of a texture's ColorSpace gives it
//   another AnalyzeStamp, so the catalog lists it to a loader that asked about it; a label-only rule edit lists nothing.
//   M9a decision 11 (piece S0b): the same for a model, whose Tangents is Analyze-relevant from M9a.
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <optional>
#include <span>
#include <system_error>
#include <vector>

#include "Assets/Registry/AssetRegistryTestAccess.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "TestCommon.h"

#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Meta/IdLedger.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Timestamp.h"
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

// A material document's file and record (Size: its file's, for a rewrite), with a `base:` edge as gathering declares one
// (Build | Declared, FieldPath `base`, by GUID) when Base names one, and labels (a record edit that changes no load).
void UpsertMaterial (
	SRegistryDelta& Delta,
	FStringView Path,
	const std::optional<SGuid>& Base,
	uint64 Size = 100u,
	std::vector<FString> Labels = {})
{
	Delta.FileUpserts.push_back(MakeFile(Path, Size));
	SRecordUpsert record = MakeRecord(Path, reflect::core_types::Get().Material, "Document");
	record.AuthoredLabels = std::move(Labels);
	if (Base)
	{
		SEdgeDecl edge = MakeEdge(SAssetId { *Base, 0u }, EDepFlags::Build);
		edge.FieldPath = FString("base");
		record.Edges.push_back(std::move(edge));
	}
	Delta.RecordUpserts.push_back(std::move(record));
}

// A record with several upstreams (Build | Declared edges without Path, by GUID): no material has two bases, but the fold
// is generic (decision 13: M9a's imported bases and EntityChunk prefabs reuse it), and the catalog reads no field path.
void UpsertWithUpstreams (SRegistryDelta& Delta, FStringView Path, std::span<const SGuid> Upstreams, uint64 Size = 100u)
{
	Delta.FileUpserts.push_back(MakeFile(Path, Size));
	SRecordUpsert record = MakeRecord(Path, reflect::core_types::Get().Material, "Document");
	for (const SGuid& upstream : Upstreams)
	{
		SEdgeDecl edge = MakeEdge(SAssetId { upstream, 0u }, EDepFlags::Build);
		edge.FieldPath = FString::Format("upstreams[{}]", record.Edges.size());
		record.Edges.push_back(std::move(edge));
	}
	Delta.RecordUpserts.push_back(std::move(record));
}


// The base chains of the reverse-notes tests: C -> B -> A, an unrelated D, a legacy material E whose texture T is a
// Build|Path edge, and a cycle F -> G -> F.
struct SBaseChains
{
	SGuid A = MakeProvisionalGuid("/Project/M/A.frt");
	SGuid B = MakeProvisionalGuid("/Project/M/B.frt");
	SGuid C = MakeProvisionalGuid("/Project/M/C.frt");
	SGuid D = MakeProvisionalGuid("/Project/M/D.frt");
	SGuid E = MakeProvisionalGuid("/Project/M/E.frtmat.yml");
	SGuid T = MakeProvisionalGuid("/Project/T/Rock.png");
	SGuid F = MakeProvisionalGuid("/Project/M/F.frt");
	SGuid G = MakeProvisionalGuid("/Project/M/G.frt");

	void Commit (CAssetRegistry& Registry) const
	{
		SRegistryDelta delta;
		UpsertMaterial(delta, "/Project/M/A.frt", std::nullopt);
		UpsertMaterial(delta, "/Project/M/B.frt", A);
		UpsertMaterial(delta, "/Project/M/C.frt", B);
		UpsertMaterial(delta, "/Project/M/D.frt", std::nullopt);
		AddTexture(delta, "/Project/T/Rock.png");
		AddMaterial(delta, "/Project/M/E.frtmat.yml", { "/Project/T/Rock.png" });
		UpsertMaterial(delta, "/Project/M/F.frt", G);
		UpsertMaterial(delta, "/Project/M/G.frt", F);
		SAssetRegistryTestAccess::Commit(Registry, std::move(delta));
	}
};


std::vector<SAssetId64> Ids (std::initializer_list<SGuid> Guids)
{
	std::vector<SAssetId64> ids;
	for (const SGuid& guid : Guids)
	{
		ids.push_back(Id64Of(guid));
	}
	return ids;
}

std::vector<SAssetId64> Sorted (std::vector<SAssetId64> Ids)
{
	std::sort(Ids.begin(), Ids.end(), [] (SAssetId64 X, SAssetId64 Y) { return X.Value < Y.Value; });
	return Ids;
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
	EXPECT_EQ(catalog.ResolveAlias(Id64Of(formerModel, body)), Id64Of(model, body))
		<< "a sub-entry by its asset's former GUID";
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
	EXPECT_EQ(shapes->RowType, types.Mesh) << "the first row's type, which the producer did not name";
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
	EXPECT_EQ(
		catalog.ResolvePrimary("InputMap", "Player"),
		std::optional<SAssetId64>(Id64Of(MakeProvisionalGuid("/Project/I/Player.frtinputmap"))));
	FString name;
	catalog.GetDebugName(tableId, name);
	EXPECT_EQ(name, "DataTable:Shapes");
	name.Clear();
	catalog.GetDebugName(Id64Of(MakeProvisionalGuid("/Project/I/Player.frtinputmap")), name);
	EXPECT_EQ(name, "InputMap:Player") << "a primary asset by its alias, as in a package, not by its type";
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
		delta.FileUpserts.back().Size = 200u;              // an asset Find was asked about)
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

// The retired ids of the id ledger resolve as a package's do, exactly while Safety.IdLedger is on: an asset's former
// GUID, its sub-entries under that GUID, and a former id of one row. What a record names itself (its meta's aliases)
// resolves either way.
TEST(RegistryCatalog, ALedgersRetiredIdResolvesExactlyWhileSafetyIdLedgerIsOn)
{
	FRT_TEST_MEMORY_POOL();
	test::rules::CRulesTree tree("Каталог реєстру");
	tree.WriteEngineRules("FormatVersion: 1\n");
	const SGuid texture = MakeDerivedGuid(SGuid {}, "catalog-test", "ledger texture");
	const SGuid table = MakeDerivedGuid(SGuid {}, "catalog-test", "ledger table");
	const SGuid retiredTexture = MakeDerivedGuid(SGuid {}, "catalog-test", "retired texture");
	const SGuid retiredTable = MakeDerivedGuid(SGuid {}, "catalog-test", "retired table");
	const uint64 row = MakeRowId("Fire");
	const uint64 retiredRow = MakeRowId("Flame");
	std::vector<SIdLedgerEntry> entries(3u);
	entries[0].Retired = SAssetId { retiredTexture, 0u };
	entries[0].Canonical = SAssetId { texture, 0u };
	entries[0].Kind = EIdLedgerKind::Consolidation;
	entries[1].Retired = SAssetId { retiredTable, 0u };
	entries[1].Canonical = SAssetId { table, 0u };
	entries[1].Kind = EIdLedgerKind::Consolidation;
	entries[2].Retired = SAssetId { table, retiredRow };
	entries[2].Canonical = SAssetId { table, row };
	entries[2].Kind = EIdLedgerKind::Pin;
	FString ledger;
	ASSERT_TRUE(EmitIdLedger(entries, ledger));
	std::filesystem::create_directories((tree.Tree.ProjectDir() / IdLedgerFile.ToPath()).parent_path());
	test::rules::WriteFile(tree.Tree.ProjectDir() / IdLedgerFile.ToPath(), ledger.View());
	for (const bool bLedger : { false, true })
	{
		SCOPED_TRACE(bLedger);
		tree.WriteProjectRules(bLedger ? "FormatVersion: 1\nSafety:\n  IdLedger: true\n" : "FormatVersion: 1\n");
		jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
		desc.Pool = &pool;
		CAssetRegistry registry(std::move(desc));
		registry.Start();
		ASSERT_TRUE(registry.WaitForInitialScan(60.0));
		const CRegistryCatalog catalog(registry);
		SRegistryDelta delta;
		delta.FileUpserts.push_back(MakeFile("/Project/T/A.png"));
		SRecordUpsert a = MakeRecord("/Project/T/A.png");
		a.Guid = texture;
		delta.RecordUpserts.push_back(std::move(a));
		delta.FileUpserts.push_back(MakeFile("/Project/D/Shapes.frt"));
		SRecordUpsert shapes = MakeRecord("/Project/D/Shapes.frt", reflect::core_types::Get().DataTable, "Document");
		shapes.Guid = table;
		shapes.SubEntries.push_back(
			SSubEntryDecl { "Fire", row, reflect::core_types::Get().Mesh, ERecordFlags::None, {} });
		delta.RecordUpserts.push_back(std::move(shapes));
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));

		EXPECT_EQ(catalog.ResolveAlias(Id64Of(texture)), Id64Of(texture));
		EXPECT_EQ(catalog.ResolveAlias(Id64Of(retiredTexture)), bLedger ? Id64Of(texture) : SAssetId64 {});
		EXPECT_EQ(catalog.ResolveAlias(Id64Of(retiredTable, row)), bLedger ? Id64Of(table, row) : SAssetId64 {})
			<< "a row by its table's former GUID";
		EXPECT_EQ(catalog.ResolveAlias(Id64Of(table, retiredRow)), bLedger ? Id64Of(table, row) : SAssetId64 {})
			<< "a row's former id";
		registry.ShutDown();
	}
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
	EXPECT_EQ(drain(), std::vector<SAssetId64> {})
		<< "a rule file alone: the records whose settings it changes are analyzed again";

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
	EXPECT_EQ(std::count(afterImage.begin(), afterImage.end(), b), 1)
		<< "never asked about: listed, as it may have changed";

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

// M7 decision 13: a record that changes notes every record reaching it through upstream edges (declared Build edges
// without Path: a material's `base:`), transitively, so DrainChanged names them; none of them is a record the loader asked
// about here, so each is listed as noted. An unrelated record and a Build|Path referrer are not noted, a cycle ends, and
// a removed base's dependents are listed (their edges unresolved now), as are they when the base is added again.
TEST(RegistryCatalog, ABasesChangeNotesItsDependentsTransitivelyAndNothingElse)
{
	test::rules::CRulesTree tree("Каталог основи 基");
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
	const SBaseChains chains;
	chains.Commit(registry);
	const auto drain = [&]
	{
		std::vector<SAssetId64> changed;
		catalog.Tick(EPumpScope::Frame);
		catalog.DrainChanged([&] (SAssetId64 Id) { changed.push_back(Id); });
		return changed;
	};
	(void)drain();

	{
		SRegistryDelta delta;
		UpsertMaterial(delta, "/Project/M/A.frt", std::nullopt, 200u);   // A's source rewritten
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	EXPECT_EQ(drain(), Ids({ chains.A, chains.B, chains.C })) << "A, then what reaches it: B, then C through B";

	{
		SRegistryDelta delta;
		UpsertMaterial(delta, "/Project/M/B.frt", chains.A, 200u);
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	EXPECT_EQ(drain(), Ids({ chains.B, chains.C })) << "a base's dependents, never its own base";

	{
		SRegistryDelta delta;
		UpsertMaterial(delta, "/Project/M/D.frt", std::nullopt, 200u);
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	EXPECT_EQ(drain(), Ids({ chains.D })) << "an unrelated record notes nothing else";

	{
		SRegistryDelta delta;
		AddTexture(delta, "/Project/T/Rock.png");
		delta.FileUpserts.back().Size = 200u;
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	EXPECT_EQ(drain(), Ids({ chains.T })) << "a Build|Path edge (the legacy material's texture) propagates nothing";

	{
		SRegistryDelta delta;
		UpsertMaterial(delta, "/Project/M/F.frt", chains.G, 200u);
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	EXPECT_EQ(Sorted(drain()), Sorted(Ids({ chains.F, chains.G }))) << "a cycle ends";

	{
		SRegistryDelta delta;
		delta.FileRemoves.push_back(FString("/Project/M/A.frt"));
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	// The store reports B modified (its edge lost what it resolved to) beside A's removal; C is reached from B.
	EXPECT_EQ(Sorted(drain()), Sorted(Ids({ chains.A, chains.B, chains.C })))
		<< "a removed base: its dependents still listed";

	{
		SRegistryDelta delta;
		UpsertMaterial(delta, "/Project/M/A.frt", std::nullopt);
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	EXPECT_EQ(Sorted(drain()), Sorted(Ids({ chains.A, chains.B, chains.C })))
		<< "the base added again: B's edge resolves to it";

	registry.Quiesce();
	registry.ShutDown();
}

// M7 decision 13 and decision 37 of M6: InputsOf folds in its upstreams' InputsOf, so for records the loader asked about
// (a loaded C -> B -> A), a rewrite of A lists A, B and C - their inputs changed through the fold - while a label-only
// edit of A (a record change no build reads) is noted down the chain and lists nothing. A Build|Path edge folds nothing:
// a loaded legacy material E is not listed when its texture changes; a loaded cycle's change lists both of it.
TEST(RegistryCatalog, ALoadedDependentIsListedWhenItsBasesInputsChangeAndNotForALabelOnlyEdit)
{
	test::rules::CRulesTree tree("Каталог входи 入");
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
	const SBaseChains chains;
	chains.Commit(registry);
	const auto drain = [&]
	{
		std::vector<SAssetId64> changed;
		catalog.Tick(EPumpScope::Frame);
		catalog.DrainChanged([&] (SAssetId64 Id) { changed.push_back(Id); });
		return changed;
	};
	(void)drain();
	for (const SGuid& loaded : { chains.A, chains.B, chains.C, chains.E, chains.T, chains.F, chains.G })
	{
		ASSERT_TRUE(catalog.Find(Id64Of(loaded)).has_value());
	}

	{
		SRegistryDelta delta;
		UpsertMaterial(delta, "/Project/M/A.frt", std::nullopt, 100u, { FString("Rocks") });   // a label: no build reads it
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	EXPECT_EQ(drain(), std::vector<SAssetId64> {}) << "B and C are noted, but what they load from did not change";

	{
		SRegistryDelta delta;
		UpsertMaterial(delta, "/Project/M/A.frt", std::nullopt, 300u, { FString("Rocks") });
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	EXPECT_EQ(drain(), Ids({ chains.A, chains.B, chains.C }))
		<< "InputsOf(B) and InputsOf(C) fold A's in: both changed";

	{
		SRegistryDelta delta;
		AddTexture(delta, "/Project/T/Rock.png");
		delta.FileUpserts.back().Size = 300u;
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	EXPECT_EQ(drain(), Ids({ chains.T })) << "E's texture is a Build|Path edge: E's inputs fold nothing of it";

	{
		SRegistryDelta delta;
		UpsertMaterial(delta, "/Project/M/G.frt", chains.F, 300u);
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	EXPECT_EQ(Sorted(drain()), Sorted(Ids({ chains.F, chains.G })))
		<< "a loaded cycle: each folds the other, and the walk ends";

	registry.Quiesce();
	registry.ShutDown();
}

// M7 decision 13 has no depth cap: a loaded head 70 bases above a base (M0 -> M1 -> ... -> M70) folds that base's inputs
// in, so a rewrite of M70 lists M0 beside its 69 noted dependents and itself, and a label-only edit of M70 (no build reads
// it) lists all but the loaded head.
TEST(RegistryCatalog, AHeadSeventyBasesAboveARewrittenBaseIsListedAndNotForItsLabelOnlyEdit)
{
	test::rules::CRulesTree tree("Каталог ланцюг 链");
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
	constexpr uint32 Depth = 70u;
	std::vector<FString> paths;
	std::vector<SGuid> guids;
	for (uint32 i = 0u; i <= Depth; ++i)
	{
		paths.push_back(FString::Format("/Project/M/Chain{:02}.frt", i));
		guids.push_back(MakeProvisionalGuid(paths.back().View()));
	}
	{
		SRegistryDelta delta;
		for (uint32 i = 0u; i <= Depth; ++i)
		{
			UpsertMaterial(delta, paths[i].View(), i < Depth ? std::optional<SGuid>(guids[i + 1u]) : std::nullopt);
		}
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	const auto drain = [&]
	{
		std::vector<SAssetId64> changed;
		catalog.Tick(EPumpScope::Frame);
		catalog.DrainChanged([&] (SAssetId64 Id) { changed.push_back(Id); });
		return changed;
	};
	(void)drain();
	const SAssetId64 head = Id64Of(guids[0]);
	ASSERT_TRUE(catalog.Find(head).has_value());

	{
		SRegistryDelta delta;
		UpsertMaterial(delta, paths[Depth].View(), std::nullopt, 200u);
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	std::vector<SAssetId64> changed = drain();
	EXPECT_EQ(changed.size(), Depth + 1u);
	EXPECT_NE(std::find(changed.begin(), changed.end(), head), changed.end())
		<< "M0's InputsOf folds M70's, 70 bases down";

	{
		SRegistryDelta delta;
		UpsertMaterial(delta, paths[Depth].View(), std::nullopt, 200u, { FString("Deep") });
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	changed = drain();
	EXPECT_EQ(changed.size(), Depth) << "every noted record but the loaded head, whose inputs did not change";
	EXPECT_EQ(std::find(changed.begin(), changed.end(), head), changed.end());

	registry.Quiesce();
	registry.ShutDown();
}

// M7 decision 13's fold reads each upstream once, however many paths reach it: a lattice 24 levels deep whose records each
// name both records of the level below (49 records; 2^24 paths from the top to the bottom record) folds the bottom in
// once, so its rewrite lists the loaded top beside the 48 noted records. Asking for the top and draining its change take
// well under a second: a walk per path visits about 2^25 records each time (9.2 s in Development for the walk this fold
// replaced: Find 5.4 s, the drain 3.8 s; 13 ms for the whole test now). The bound is a complexity check with orders of
// magnitude of room, not a timing guard.
TEST(RegistryCatalog, ALatticeOfSharedUpstreamsFoldsEachOnceAndItsBottomsRewriteListsItsTop)
{
	test::rules::CRulesTree tree("Каталог ґратка 格");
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
	constexpr uint32 Levels = 24u;
	const FString bottomPath("/Project/L/Bottom.frt");
	const SGuid bottom = MakeProvisionalGuid(bottomPath.View());
	std::vector<FString> paths;
	std::vector<SGuid> guids;   // level i's two records at 2i and 2i + 1
	for (uint32 i = 0u; i < Levels; ++i)
	{
		for (const char side : { 'a', 'b' })
		{
			paths.push_back(FString::Format("/Project/L/{:02}{}.frt", i, side));
			guids.push_back(MakeProvisionalGuid(paths.back().View()));
		}
	}
	{
		SRegistryDelta delta;
		UpsertWithUpstreams(delta, bottomPath.View(), {});
		for (uint32 i = 0u; i < 2u * Levels; ++i)
		{
			const uint32 level = i / 2u;
			const std::vector<SGuid> below = level + 1u < Levels
				? std::vector<SGuid> { guids[2u * level + 2u], guids[2u * level + 3u] }
				: std::vector<SGuid> { bottom };
			UpsertWithUpstreams(delta, paths[i].View(), below);
		}
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	const auto drain = [&]
	{
		std::vector<SAssetId64> changed;
		catalog.Tick(EPumpScope::Frame);
		catalog.DrainChanged([&] (SAssetId64 Id) { changed.push_back(Id); });
		return changed;
	};
	(void)drain();
	const SAssetId64 top = Id64Of(guids[0]);
	const uint64 findStart = platform::ReadTimestamp();
	ASSERT_TRUE(catalog.Find(top).has_value());
	const double findSeconds = platform::TimestampToSeconds(platform::ReadTimestamp() - findStart);

	{
		SRegistryDelta delta;
		UpsertWithUpstreams(delta, bottomPath.View(), {}, 200u);
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	const uint64 drainStart = platform::ReadTimestamp();
	const std::vector<SAssetId64> changed = drain();
	const double drainSeconds = platform::TimestampToSeconds(platform::ReadTimestamp() - drainStart);
	EXPECT_EQ(changed.size(), 2u * Levels + 1u) << "the bottom and every record above it, each once";
	EXPECT_NE(std::find(changed.begin(), changed.end(), top), changed.end()) << "the top folds the bottom in";
	EXPECT_LT(findSeconds + drainSeconds, 1.0) << "Find " << findSeconds << " s, drain " << drainSeconds << " s";

	registry.Quiesce();
	registry.ShutDown();
}


// M8 decision 25: every field of frt.TextureSettings is Analyze-relevant, so a rule edit of a texture's ColorSpace gives
// it another AnalyzeStamp - the live registry analyzes it again through the watcher - and the catalog lists it to a loader
// that asked about it (what makes a loaded texture reload); a rule edit of its labels alone re-evaluates it without
// another stamp and lists nothing.
TEST(RegistryCatalog, AColorSpaceRuleEditListsATextureTheLoaderAskedAboutAndALabelEditDoesNot)
{
	test::rules::CRulesTree tree("Колірний простір 色彩");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	// A PNG header stb_image's info reads: signature, IHDR (8x4, 8-bit RGBA), IEND (stb never checks the CRCs).
	std::vector<uint8> png = {
		0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0, 0, 0, 13, 'I', 'H', 'D', 'R', 0, 0, 0, 8, 0, 0, 0, 4, 8, 6, 0,
		0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 'I', 'E', 'N', 'D', 0, 0, 0, 0
	};
	const std::filesystem::path file = tree.Tree.ProjectContent() / "T" / "Rock.png";
	std::error_code ec;
	std::filesystem::create_directories(file.parent_path(), ec);
	ASSERT_TRUE(platform::WriteFileBytes(file, png));

	const std::shared_ptr<const CMountTable> mounts = std::make_shared<const CMountTable>(tree.Resolve());
	SFileWatcherSettings settings;
	settings.SettleMs = 50u;
	CFileWatcherService watcher(settings);
	for (const SMount& mount : mounts->GetMounts())
	{
		watcher.AddMount(mount.ContentDir);
		watcher.AddMount(mount.RulesFile.parent_path());
	}
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = mounts;
	desc.Pool = &pool;
	desc.bWriter = true;
	desc.bLoadSnapshots = false;
	desc.Watcher = &watcher;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	CRegistryCatalog catalog(registry);
	const auto drain = [&]
	{
		std::vector<SAssetId64> changed;
		catalog.Tick(EPumpScope::Frame);
		catalog.DrainChanged([&] (SAssetId64 Id) { changed.push_back(Id); });
		return changed;
	};
	(void)drain();
	const std::optional<SAssetId64> rock = catalog.ResolvePath("/Project/T/Rock.png");
	ASSERT_TRUE(rock.has_value());
	ASSERT_TRUE(catalog.Find(*rock).has_value()) << "the loader asks about the texture";

	const uint64 analyzed = registry.GetCounters().Analyzed;
	tree.WriteProjectRules("FormatVersion: 1\nRules:\n  - { Match: \"T/**\", Labels: [ Камінь ] }\n");
	ASSERT_TRUE(registry.Flush(30.0));
	EXPECT_EQ(registry.GetCounters().Analyzed, analyzed) << "a label is no setting: re-evaluated, not analyzed";
	EXPECT_EQ(drain(), std::vector<SAssetId64> {}) << "nothing it loads from changed";

	tree.WriteProjectRules(
		"FormatVersion: 1\nRules:\n  - { Match: \"T/**\", Labels: [ Камінь ], For: Texture, Settings: { ColorSpace: Linear } }\n");
	ASSERT_TRUE(registry.Flush(30.0));
	EXPECT_EQ(registry.GetCounters().Analyzed, analyzed + 1u) << "an Analyze-relevant setting: analyzed again";
	EXPECT_EQ(drain(), std::vector<SAssetId64> { *rock }) << "its AnalyzeStamp moved: listed";

	registry.Quiesce();
	registry.ShutDown();
}

// M9a decision 11: every field of frt.GltfSettings is Analyze-relevant, so a rule edit of a model's Tangents gives it
// another AnalyzeStamp - the live registry analyzes it again through the watcher - and the catalog lists it to a loader
// that asked about it (what lets a loaded model rebuild from a settings edit); a rule edit of its labels alone re-evaluates
// it without another stamp and lists nothing. Until M9a the Tangents edit was neither analyzed nor listed.
TEST(RegistryCatalog, ATangentsRuleEditListsAModelTheLoaderAskedAboutAndALabelEditDoesNot)
{
	test::rules::CRulesTree tree("Дотичні 切线");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	const std::filesystem::path file = tree.Tree.ProjectContent() / "M" / "Ship.gltf";
	std::error_code ec;
	std::filesystem::create_directories(file.parent_path(), ec);
	ASSERT_TRUE(platform::WriteFileBytes(
		file, FStringView(R"({"asset":{"version":"2.0"},"meshes":[{"name":"Hull","primitives":[]}]})").AsBytes()));

	const std::shared_ptr<const CMountTable> mounts = std::make_shared<const CMountTable>(tree.Resolve());
	SFileWatcherSettings settings;
	settings.SettleMs = 50u;
	CFileWatcherService watcher(settings);
	for (const SMount& mount : mounts->GetMounts())
	{
		watcher.AddMount(mount.ContentDir);
		watcher.AddMount(mount.RulesFile.parent_path());
	}
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = mounts;
	desc.Pool = &pool;
	desc.bWriter = true;
	desc.bLoadSnapshots = false;
	desc.Watcher = &watcher;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	CRegistryCatalog catalog(registry);
	const auto drain = [&]
	{
		std::vector<SAssetId64> changed;
		catalog.Tick(EPumpScope::Frame);
		catalog.DrainChanged([&] (SAssetId64 Id) { changed.push_back(Id); });
		return changed;
	};
	(void)drain();
	const std::optional<SAssetId64> ship = catalog.ResolvePath("/Project/M/Ship.gltf");
	ASSERT_TRUE(ship.has_value());
	ASSERT_TRUE(catalog.Find(*ship).has_value()) << "the loader asks about the model";

	const uint64 analyzed = registry.GetCounters().Analyzed;
	tree.WriteProjectRules("FormatVersion: 1\nRules:\n  - { Match: \"M/**\", Labels: [ Корабель ] }\n");
	ASSERT_TRUE(registry.Flush(30.0));
	EXPECT_EQ(registry.GetCounters().Analyzed, analyzed) << "a label is no setting: re-evaluated, not analyzed";
	// Its sub-assets (mesh:#flat, material:#default, mesh:Hull), which the loader never asked about, are listed with any
	// change of their record (decision 37's rule for an id Find was not asked about): only the model is judged here.
	const auto lists = [&] (const std::vector<SAssetId64>& Changed)
	{
		return std::find(Changed.begin(), Changed.end(), *ship) != Changed.end();
	};
	EXPECT_FALSE(lists(drain())) << "nothing it loads from changed";

	tree.WriteProjectRules(
		"FormatVersion: 1\nRules:\n  - { Match: \"M/**\", Labels: [ Корабель ], For: Model.Gltf, Settings: { Tangents: Import } }\n");
	ASSERT_TRUE(registry.Flush(30.0));
	EXPECT_EQ(registry.GetCounters().Analyzed, analyzed + 1u) << "an Analyze-relevant setting: analyzed again";
	EXPECT_TRUE(lists(drain())) << "its AnalyzeStamp moved: listed";

	registry.Quiesce();
	registry.ShutDown();
}

TEST(RegistryCatalog, AFormerGuidHandedToAnotherRecordInOneCommitListsWhatResolvesThroughIt)
{
	// Decision 37: InputsOf hashes each edge as it resolves now. M's Hard edge names a former GUID F that texture A absorbed
	// (an alias); one commit hands F to B (A's meta drops it, B's takes it). The edge keeps its declared id, its flags and its
	// redirect bit; only the record it resolves to moves - and with it what M loads - so a loader that asked about M is told.
	test::rules::CRulesTree tree("Каталог псевдонім 别名");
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
	const SGuid former = MakeDerivedGuid(SGuid {}, "catalog-test", "former texture");
	const SAssetId64 a = Id64Of(MakeProvisionalGuid("/Project/T/A.png"));
	const SAssetId64 b = Id64Of(MakeProvisionalGuid("/Project/T/B.png"));
	const SAssetId64 m = Id64Of(MakeProvisionalGuid("/Project/M/M.frt"));
	const auto commit = [&] (bool bToB)
	{
		SRegistryDelta delta;
		for (const FStringView path : { FStringView("/Project/T/A.png"), FStringView("/Project/T/B.png") })
		{
			AddTexture(delta, path);
			if (bToB == (path == FStringView("/Project/T/B.png")))
			{
				delta.RecordUpserts.back().Aliases = { SAssetId { former, 0u } };
			}
		}
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	};
	{
		commit(false);
		SRegistryDelta delta;
		delta.FileUpserts.push_back(MakeFile("/Project/M/M.frt"));
		SRecordUpsert record = MakeRecord("/Project/M/M.frt", reflect::core_types::Get().Material, "Document");
		SEdgeDecl edge = MakeEdge(SAssetId { former, 0u }, EDepFlags::Hard);
		edge.FieldPath = FString("albedo");
		record.Edges.push_back(std::move(edge));
		delta.RecordUpserts.push_back(std::move(record));
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	const auto drain = [&]
	{
		std::vector<SAssetId64> changed;
		catalog.Tick(EPumpScope::Frame);
		catalog.DrainChanged([&] (SAssetId64 Id) { changed.push_back(Id); });
		return changed;
	};
	(void)drain();
	ASSERT_TRUE(catalog.Find(m).has_value()) << "the loader asks about M";
	const auto closure = [&]
	{
		std::vector<SAssetId64> ids;
		catalog.ForEachHardDependency(m, [&] (SAssetId64 Target, bool /*bRow*/) { ids.push_back(Target); });
		return ids;
	};
	ASSERT_EQ(closure(), std::vector<SAssetId64> { a }) << "the premise: F is A's";

	commit(true);
	ASSERT_EQ(catalog.ResolveAlias(Id64Of(former)), b) << "the premise: one commit handed F to B";
	ASSERT_EQ(closure(), std::vector<SAssetId64> { b });
	const std::vector<SAssetId64> changed = drain();
	EXPECT_EQ(std::count(changed.begin(), changed.end(), m), 1) << "M loads B now";

	commit(true);
	const std::vector<SAssetId64> again = drain();
	EXPECT_EQ(std::count(again.begin(), again.end(), m), 0) << "the same commit again changes nothing M loads";

	registry.Quiesce();
	registry.ShutDown();
}

// The G3 amendment (§7.6's declared companion, §9.1, decision 37's feed): a companion's file row rewritten, gone or there
// again changes no record and runs no Analyze, yet what its owners' builds read changed, so DrainChanged lists every record
// and sub-entry of each owner that names it - two owners of one companion both, the ids the loader asked about and those
// it did not - in a commit of file rows alone and in one that also changed another record (listed by its own rule: a
// label-only edit of an id the loader asked about lists nothing). An owner analyzed again under another companion list is
// followed under the new one; another model's companion lists only its own owner; an image (a window the ring cannot list)
// lists none of them unchanged, and the companions are followed after it as before.
TEST(RegistryCatalog, AChangedCompanionListsEveryRecordOfEachOwnerThatNamesItAloneOrInAMixedCommit)
{
	test::rules::CRulesTree tree("Каталог супутник 伴");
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

	const reflect::SCoreTypeIds& types = reflect::core_types::Get();
	const auto model =
		[&] (FStringView Path, std::initializer_list<FStringView> Labels, std::initializer_list<FStringView> Companions)
	{
		SRecordUpsert record = MakeRecord(Path, types.Model, "Model.Gltf");
		for (const FStringView label : Labels)
		{
			record.SubEntries.push_back(SSubEntryDecl {
				FString(label), 0u, label.StartsWith("mesh:") ? types.Mesh : types.Material, ERecordFlags::None, {}
			});
		}
		for (const FStringView companion : Companions)
		{
			record.Companions.push_back(FString(companion));
		}
		return record;
	};
	const auto bin = [] (FStringView Path, uint64 Size, int64 MTime = 1000)
	{
		SFileUpsert file = MakeFile(Path, Size, EFileClass::Unclaimed);
		file.MTime = MTime;
		return file;
	};
	// A and B share Shared.bin (A spells it otherwise: the portable fold); B has B.bin too; C, elsewhere, has its own.
	{
		SRegistryDelta delta;
		for (const FStringView path :
			{ FStringView("/Project/M/A.gltf"), FStringView("/Project/M/B.gltf"), FStringView("/Project/N/C.gltf") })
		{
			delta.FileUpserts.push_back(MakeFile(path));
		}
		delta.FileUpserts.push_back(bin("/Project/M/Shared.bin", 10u));
		delta.FileUpserts.push_back(bin("/Project/M/B.bin", 10u));
		delta.FileUpserts.push_back(bin("/Project/N/C.bin", 10u));
		delta.RecordUpserts.push_back(
			model("/Project/M/A.gltf", { "mesh:#flat", "material:Body" }, { "/Project/m/shared.BIN" }));
		delta.RecordUpserts.push_back(
			model("/Project/M/B.gltf", { "mesh:#flat" }, { "/Project/M/Shared.bin", "/Project/M/B.bin" }));
		delta.RecordUpserts.push_back(model("/Project/N/C.gltf", { "mesh:#flat" }, { "/Project/N/C.bin" }));
		AddTexture(delta, "/Project/T/Rock.png");
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	const SGuid guidA = MakeProvisionalGuid("/Project/M/A.gltf");
	const SGuid guidB = MakeProvisionalGuid("/Project/M/B.gltf");
	const SGuid guidC = MakeProvisionalGuid("/Project/N/C.gltf");
	const SAssetId64 a = Id64Of(guidA);
	const SAssetId64 aMesh = Id64Of(guidA, MakeSubId("mesh:#flat"));
	const SAssetId64 aBody = Id64Of(guidA, MakeSubId("material:Body"));
	const SAssetId64 b = Id64Of(guidB);
	const SAssetId64 bMesh = Id64Of(guidB, MakeSubId("mesh:#flat"));
	const SAssetId64 c = Id64Of(guidC);
	const SAssetId64 cMesh = Id64Of(guidC, MakeSubId("mesh:#flat"));
	const SAssetId64 rock = Id64Of(MakeProvisionalGuid("/Project/T/Rock.png"));
	const auto drain = [&]
	{
		std::vector<SAssetId64> changed;
		catalog.Tick(EPumpScope::Frame);
		catalog.DrainChanged([&] (SAssetId64 Id) { changed.push_back(Id); });
		return changed;
	};
	const auto commit = [&] (SRegistryDelta&& Delta)
	{
		SAssetRegistryTestAccess::Commit(registry, std::move(Delta));
		const std::vector<SAssetId64> changed = drain();
		for (const SAssetId64 id : changed)
		{
			EXPECT_EQ(std::count(changed.begin(), changed.end(), id), 1) << "each once";
		}
		return Sorted(changed);
	};
	(void)drain();
	// The loader asks about A, A's mesh and material, B's mesh (never B itself), C and its mesh, and Rock.
	for (const SAssetId64 id : { a, aMesh, aBody, bMesh, c, cMesh, rock })
	{
		ASSERT_TRUE(catalog.Find(id).has_value());
	}
	const std::vector<SAssetId64> ownersOfShared = Sorted({ a, aMesh, aBody, b, bMesh });
	const uint64 analyzed = registry.GetCounters().Analyzed;

	// Shared.bin rewritten (another size): both owners, every record and sub-entry - the ids asked about because what they
	// load from changed, B because nobody asked about it - and nothing of C or Rock.
	{
		SRegistryDelta delta;
		delta.FileUpserts.push_back(bin("/Project/M/Shared.bin", 11u));
		EXPECT_EQ(commit(std::move(delta)), ownersOfShared) << "a commit of a companion's file row alone";
	}

	// Rewritten again (the same size, another write time) in a commit that also edits Rock's labels: the record list does not
	// hide the companion, and the label-only edit lists nothing.
	{
		SRegistryDelta delta;
		delta.FileUpserts.push_back(bin("/Project/M/Shared.bin", 11u, 2000));
		AddTexture(delta, "/Project/T/Rock.png");
		delta.RecordUpserts.back().AuthoredLabels = { FString("Каміння") };
		EXPECT_EQ(commit(std::move(delta)), ownersOfShared) << "a commit that changed another record too";
	}

	// B.bin gone, then there again: B alone each time.
	{
		SRegistryDelta delta;
		delta.FileRemoves.push_back("/Project/M/B.bin");
		EXPECT_EQ(commit(std::move(delta)), Sorted({ b, bMesh })) << "gone";
	}
	{
		SRegistryDelta delta;
		delta.FileUpserts.push_back(bin("/Project/M/B.bin", 10u));
		EXPECT_EQ(commit(std::move(delta)), Sorted({ b, bMesh })) << "there again";
	}

	// The same rows again: nothing.
	{
		SRegistryDelta delta;
		delta.FileUpserts.push_back(bin("/Project/M/Shared.bin", 11u, 2000));
		delta.FileUpserts.push_back(bin("/Project/M/B.bin", 10u));
		EXPECT_EQ(commit(std::move(delta)), std::vector<SAssetId64> {});
	}

	// C's own companion: C alone.
	{
		SRegistryDelta delta;
		delta.FileUpserts.push_back(bin("/Project/N/C.bin", 12u));
		EXPECT_EQ(commit(std::move(delta)), Sorted({ c, cMesh }));
	}
	EXPECT_EQ(registry.GetCounters().Analyzed, analyzed) << "no owner was analyzed again";

	// B analyzed again naming B.bin alone (its companion list changed: B's mesh loads from something else), then Shared.bin
	// rewritten: A alone.
	{
		SRegistryDelta delta;
		delta.RecordUpserts.push_back(model("/Project/M/B.gltf", { "mesh:#flat" }, { "/Project/M/B.bin" }));
		EXPECT_EQ(commit(std::move(delta)), Sorted({ b, bMesh }));
	}
	{
		SRegistryDelta delta;
		delta.FileUpserts.push_back(bin("/Project/M/Shared.bin", 13u));
		EXPECT_EQ(commit(std::move(delta)), Sorted({ a, aMesh, aBody })) << "B no longer names it";
	}

	// An image: nothing asked about changed, so none of it is listed; Shared.bin rewritten after it lists A as before.
	{
		CRegistryStore& store = SAssetRegistryTestAccess::GetStore(registry);
		store.AdoptImage(store.Live().ExportImage({}), store.GetRevision() + 1u);
		const std::vector<SAssetId64> afterImage = drain();
		for (const SAssetId64 id : { a, aMesh, aBody, bMesh, c, cMesh, rock })
		{
			EXPECT_EQ(std::count(afterImage.begin(), afterImage.end(), id), 0) << "asked about, unchanged";
		}
		SRegistryDelta delta;
		delta.FileUpserts.push_back(bin("/Project/M/Shared.bin", 14u));
		EXPECT_EQ(commit(std::move(delta)), Sorted({ a, aMesh, aBody }));
	}

	registry.Quiesce();
	registry.ShutDown();
}


namespace
{
// A registry over an empty scratch project, its catalog, and the G3 cases' helpers: a glTF record with labels and declared
// companions, a companion's file row, a commit that drains the catalog (each id once, sorted).
struct SCompanionWorld
{
	explicit SCompanionWorld (FStringView Name)
		: Tree(Name)
	{
		Tree.WriteEngineRules("FormatVersion: 1\n");
		Tree.WriteProjectRules("FormatVersion: 1\n");
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(Tree.Resolve());
		desc.Pool = &Pool;
		Registry.emplace(std::move(desc));
		Registry->Start();
		bStarted = Registry->WaitForInitialScan(60.0);
		Catalog.emplace(*Registry);
	}

	~SCompanionWorld ()
	{
		Catalog.reset();
		Registry->Quiesce();
		Registry->ShutDown();
	}

	[[nodiscard]] static SRecordUpsert Model (
		FStringView Path,
		std::initializer_list<FStringView> Labels,
		std::initializer_list<FStringView> Companions)
	{
		const reflect::SCoreTypeIds& types = reflect::core_types::Get();
		SRecordUpsert record = MakeRecord(Path, types.Model, "Model.Gltf");
		for (const FStringView label : Labels)
		{
			record.SubEntries.push_back(SSubEntryDecl {
				FString(label), 0u, label.StartsWith("mesh:") ? types.Mesh : types.Material, ERecordFlags::None, {}
			});
		}
		for (const FStringView companion : Companions)
		{
			record.Companions.push_back(FString(companion));
		}
		return record;
	}

	[[nodiscard]] static SFileUpsert Bin (FStringView Path, uint64 Size, int64 MTime = 1000)
	{
		SFileUpsert file = MakeFile(Path, Size, EFileClass::Unclaimed);
		file.MTime = MTime;
		return file;
	}

	std::vector<SAssetId64> Drain ()
	{
		std::vector<SAssetId64> changed;
		Catalog->Tick(EPumpScope::Frame);
		Catalog->DrainChanged([&] (SAssetId64 Id) { changed.push_back(Id); });
		for (const SAssetId64 id : changed)
		{
			EXPECT_EQ(std::count(changed.begin(), changed.end(), id), 1) << "each once";
		}
		return Sorted(changed);
	}

	std::vector<SAssetId64> Commit (SRegistryDelta&& Delta)
	{
		SAssetRegistryTestAccess::Commit(*Registry, std::move(Delta));
		return Drain();
	}

	test::rules::CRulesTree Tree;
	jobs::CWorkerPool Pool { jobs::SWorkerPoolDesc { .ThreadCount = 2u } };
	std::optional<CAssetRegistry> Registry;
	std::optional<CRegistryCatalog> Catalog;
	bool bStarted = false;
};


bool Contains (const std::vector<SAssetId64>& Ids, SAssetId64 Id)
{
	return std::find(Ids.begin(), Ids.end(), Id) != Ids.end();
}
}


// The review fix of the G3 amendment (§7.6, §9.1, decision 37, M7 decision 13): a material document held alone whose base:
// (a declared Build edge without Path) is a glTF's imported material builds from that glTF's Translate, which reads its
// buffers, so a companion of the base's file is watched for the document although the loader never asked about the glTF:
// its rewrite lists the document - a Failed document retries once its base's buffer is repaired. When the document's base
// moves to another glTF, that glTF's companion lists it and the first's no longer does. A commit that changes only a
// companion's content hash (its size, write time and identity kept: what the build service's File input compares first)
// lists its followed owner, and the same hash again nothing.
TEST(RegistryCatalog, ACompanionOfAnUpstreamsFileListsTheDocumentHeldAloneAndAHashOnlyCommitListsItsOwner)
{
	SCompanionWorld world("Каталог основа 基");
	ASSERT_TRUE(world.bStarted);
	const SGuid guidD = MakeProvisionalGuid("/Project/M/D.gltf");
	const SGuid guidE = MakeProvisionalGuid("/Project/M/E.gltf");
	const SGuid guidF = MakeProvisionalGuid("/Project/M/F.gltf");
	const SGuid guidDoc = MakeProvisionalGuid("/Project/M/Doc.frt");
	const auto document = [] (SRegistryDelta& Delta, const SGuid& BaseOwner, uint64 Size)
	{
		Delta.FileUpserts.push_back(MakeFile("/Project/M/Doc.frt", Size));
		SRecordUpsert record = MakeRecord("/Project/M/Doc.frt", reflect::core_types::Get().Material, "Document");
		SEdgeDecl edge = MakeEdge(SAssetId { BaseOwner, MakeSubId("material:Body") }, EDepFlags::Build);
		edge.FieldPath = FString("base");
		record.Edges.push_back(std::move(edge));
		Delta.RecordUpserts.push_back(std::move(record));
	};
	{
		SRegistryDelta delta;
		for (const FStringView path :
			{ FStringView("/Project/M/D.gltf"), FStringView("/Project/M/E.gltf"), FStringView("/Project/M/F.gltf") })
		{
			delta.FileUpserts.push_back(MakeFile(path));
		}
		delta.FileUpserts.push_back(SCompanionWorld::Bin("/Project/M/D.bin", 10u));
		delta.FileUpserts.push_back(SCompanionWorld::Bin("/Project/M/E.bin", 10u));
		delta.FileUpserts.push_back(SCompanionWorld::Bin("/Project/M/F.bin", 10u));
		delta.RecordUpserts.push_back(
			SCompanionWorld::Model("/Project/M/D.gltf", { "mesh:#flat", "material:Body" }, { "/Project/M/D.bin" }));
		delta.RecordUpserts.push_back(
			SCompanionWorld::Model("/Project/M/E.gltf", { "mesh:#flat", "material:Body" }, { "/Project/M/E.bin" }));
		delta.RecordUpserts.push_back(
			SCompanionWorld::Model("/Project/M/F.gltf", { "mesh:#flat" }, { "/Project/M/F.bin" }));
		document(delta, guidD, 100u);
		SAssetRegistryTestAccess::Commit(*world.Registry, std::move(delta));
	}
	const SAssetId64 doc = Id64Of(guidDoc);
	const SAssetId64 d = Id64Of(guidD);
	const SAssetId64 dBody = Id64Of(guidD, MakeSubId("material:Body"));
	const SAssetId64 e = Id64Of(guidE);
	const SAssetId64 f = Id64Of(guidF);
	(void)world.Drain();
	// The loader asks about the document alone, and about F (a model whose own companion's hash changes below).
	ASSERT_TRUE(world.Catalog->Find(doc).has_value());
	ASSERT_TRUE(world.Catalog->Find(f).has_value());

	// D.bin rewritten: the document is listed (its InputsOf folds in its base's file, companions included), and D's records
	// are named as any noted record nobody asked about is.
	{
		SRegistryDelta delta;
		delta.FileUpserts.push_back(SCompanionWorld::Bin("/Project/M/D.bin", 11u));
		const std::vector<SAssetId64> changed = world.Commit(std::move(delta));
		EXPECT_TRUE(Contains(changed, doc)) << "the document held alone, whose base's file's buffer changed";
		EXPECT_TRUE(Contains(changed, d) && Contains(changed, dBody));
		EXPECT_FALSE(Contains(changed, f));
	}

	// The document's base moves to E's material: listed (its record changed); then E.bin lists it and D.bin no longer does.
	{
		SRegistryDelta delta;
		document(delta, guidE, 101u);
		EXPECT_TRUE(Contains(world.Commit(std::move(delta)), doc));
	}
	{
		SRegistryDelta delta;
		delta.FileUpserts.push_back(SCompanionWorld::Bin("/Project/M/E.bin", 12u));
		const std::vector<SAssetId64> changed = world.Commit(std::move(delta));
		EXPECT_TRUE(Contains(changed, doc)) << "its new base's file's buffer";
		EXPECT_TRUE(Contains(changed, e));
	}
	{
		SRegistryDelta delta;
		delta.FileUpserts.push_back(SCompanionWorld::Bin("/Project/M/D.bin", 13u));
		EXPECT_FALSE(Contains(world.Commit(std::move(delta)), doc)) << "D is no longer what it loads from";
	}

	// F.bin's content hash alone (size, write time and identity kept): F listed; the same hash again lists nothing.
	{
		SRegistryDelta delta;
		delta.FileUpserts.push_back(SCompanionWorld::Bin("/Project/M/F.bin", 10u));
		hash::SContentHash contentHash;
		contentHash.Bytes[0] = 0x5Au;
		delta.FileUpserts.back().ContentHash = contentHash;
		const std::vector<SAssetId64> changed = world.Commit(std::move(delta));
		EXPECT_TRUE(Contains(changed, f)) << "a hash-only commit of its companion";
		EXPECT_FALSE(Contains(changed, doc));
	}
	{
		SRegistryDelta delta;
		delta.FileUpserts.push_back(SCompanionWorld::Bin("/Project/M/F.bin", 10u));
		hash::SContentHash contentHash;
		contentHash.Bytes[0] = 0x5Au;
		delta.FileUpserts.back().ContentHash = contentHash;
		EXPECT_EQ(world.Commit(std::move(delta)), std::vector<SAssetId64> {});
	}
}

// The review fix of the G3 amendment: an id the loader asked about before its record existed, whose record then appears in
// a window the change ring cannot list (an image adopted after the commit, before the drain), is listed by the full check
// and has its file's companions watched from then on: a rewrite of its buffer lists it.
TEST(RegistryCatalog, AnIdAskedAboutBeforeItsRecordAppearedInAWindowTheRingCannotListHasItsCompanionsWatched)
{
	SCompanionWorld world("Каталог образ 像");
	ASSERT_TRUE(world.bStarted);
	const SGuid guidG = MakeProvisionalGuid("/Project/M/G.gltf");
	const SAssetId64 g = Id64Of(guidG);
	const SAssetId64 gMesh = Id64Of(guidG, MakeSubId("mesh:#flat"));
	(void)world.Drain();
	EXPECT_FALSE(world.Catalog->Find(g).has_value()) << "asked about before it exists";

	{
		SRegistryDelta delta;
		delta.FileUpserts.push_back(MakeFile("/Project/M/G.gltf"));
		delta.FileUpserts.push_back(SCompanionWorld::Bin("/Project/M/G.bin", 10u));
		delta.RecordUpserts.push_back(
			SCompanionWorld::Model("/Project/M/G.gltf", { "mesh:#flat" }, { "/Project/M/G.bin" }));
		SAssetRegistryTestAccess::Commit(*world.Registry, std::move(delta));
		CRegistryStore& store = SAssetRegistryTestAccess::GetStore(*world.Registry);
		store.AdoptImage(store.Live().ExportImage({}), store.GetRevision() + 1u);
		EXPECT_TRUE(Contains(world.Drain(), g)) << "it appeared: the full check lists it";
	}
	{
		SRegistryDelta delta;
		delta.FileUpserts.push_back(SCompanionWorld::Bin("/Project/M/G.bin", 11u));
		EXPECT_EQ(world.Commit(std::move(delta)), Sorted({ g, gMesh })) << "its buffer, watched since the full check";
	}
}

// The review fix of the G3 amendment: a window of which the store's companion history dropped entries (one commit rewrites
// more companions than it holds) compares every followed id - a followed model whose buffer was among them is listed, a
// followed texture that loads from none of them is not - and needs no full check: no record changed, so the records nobody
// asked about (the model that names the many companions) are not named.
TEST(RegistryCatalog, AWindowTheCompanionHistoryCannotListComparesEveryFollowedIdAndNamesNoOtherRecord)
{
	SCompanionWorld world("Каталог переповнення 溢");
	ASSERT_TRUE(world.bStarted);
	constexpr uint32 count = CRegistryStore::ChangeRingCapacity + 10u;
	const auto companion = [] (uint32 I) { return FString::Format("/Project/B{}/c{}.bin", I % 64u, I); };
	{
		SRegistryDelta delta;
		delta.FileUpserts.push_back(MakeFile("/Project/M/A.gltf"));
		delta.FileUpserts.push_back(MakeFile("/Project/M/Big.gltf"));
		delta.FileUpserts.push_back(SCompanionWorld::Bin("/Project/M/A.bin", 10u));
		SRecordUpsert big = SCompanionWorld::Model("/Project/M/Big.gltf", { "mesh:#flat" }, {});
		for (uint32 i = 0u; i < count; ++i)
		{
			delta.FileUpserts.push_back(SCompanionWorld::Bin(companion(i).View(), 10u));
			big.Companions.push_back(companion(i));
		}
		delta.RecordUpserts.push_back(
			SCompanionWorld::Model("/Project/M/A.gltf", { "mesh:#flat" }, { "/Project/M/A.bin" }));
		delta.RecordUpserts.push_back(std::move(big));
		AddTexture(delta, "/Project/T/Rock.png");
		SAssetRegistryTestAccess::Commit(*world.Registry, std::move(delta));
	}
	const SGuid guidA = MakeProvisionalGuid("/Project/M/A.gltf");
	const SAssetId64 a = Id64Of(guidA);
	const SAssetId64 aMesh = Id64Of(guidA, MakeSubId("mesh:#flat"));
	const SAssetId64 rock = Id64Of(MakeProvisionalGuid("/Project/T/Rock.png"));
	(void)world.Drain();
	for (const SAssetId64 id : { a, aMesh, rock })
	{
		ASSERT_TRUE(world.Catalog->Find(id).has_value());
	}

	SRegistryDelta delta;
	for (uint32 i = 0u; i < count; ++i)
	{
		delta.FileUpserts.push_back(SCompanionWorld::Bin(companion(i).View(), 11u));
	}
	delta.FileUpserts.push_back(SCompanionWorld::Bin("/Project/M/A.bin", 11u));
	EXPECT_EQ(world.Commit(std::move(delta)), Sorted({ a, aMesh }))
		<< "A's buffer among more companions than the history holds";
}
