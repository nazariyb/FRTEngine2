// The registry store's rows of the §5.11 budget table: a one-edit commit's main-thread time, GUID / AssetId64 /
// path lookups, transitive referencers, a substring search over names and the resident memory of the store (its
// view's tables, the writer's state and a full change ring), and commits that add files (the file order is kept
// by rank: a new file takes a rank in its neighbours' gap, and a gap used up renumbers every file). How a row is
// judged: ../BenchmarkBudget.h.
//
// Two fixtures. TheStoreMeetsItsBudgetsAt10kAssets uses this test's own small generator (textures, materials,
// models with sub-entries, input files) with §5.3's density of about 4.5 edges per asset and rule labels on every
// record. The scale tests run G3's §5.11 generator (Query/QueryBenchmarkGenerator.h, the exact §5.2 schema): 10k
// assets without rows in Core-Test (the 10k memory cell is "no rows", as the load row says), and on demand
// (--gtest_also_run_disabled_tests) 100k, 100k + 500k rows (every row field a column) and 1M + 5M rows, whose
// memory §5.11 reports without a budget. (No M3 type has a String key, so there are no STRINGS values.)
//
// M5 (I5): the generator's rows are real Bench.Row rows of frt.DataTable records (CBenchTypes), the lookups add
// FindPrimary and FindRow (§5.11: 0.5 us, like a path lookup), and the data edits are measured at store level: a data
// asset's re-analyzed record committed (every row field a column; Bench.Weapon, a deferred type) and a 5k-row table of a
// deferred row type re-analyzed with one row changed. The deferred computed-tag slice that follows such a commit on the
// main thread is the asset registry's (H5): MeasureDeferredEdits drives the same edits through a CAssetRegistry's frames
// (commit + slice per Pump, settle time and frame count, every computed tag checked after settle).
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <random>

#include "../Query/QueryBenchmarkGenerator.h"
#include "../Rules/RulesTestUtils.h"
#include "AssetRegistryTestAccess.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Jobs/WorkerPool.h"
#include "Reflect/DataTreeYaml.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryTables.h"
#include "../BenchmarkBudget.h"
#include "TestCommon.h"
#include "Assets/Registry/QueryEngine.h"
#include "Platform/Platform.h"
#include "Platform/Timestamp.h"
#include "Reflect/TypeRegistry.h"
#include "RegistryTestFixture.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::bench;
using namespace frt::assets::registry_test;


namespace
{
constexpr uint32 TextureCount = 6000u;
constexpr uint32 MaterialCount = 2000u;
constexpr uint32 ModelCount = 1000u;
constexpr uint32 OtherCount = 1000u;

FString TexturePath (uint32 I)
{
	return FString::Format("/Project/Textures/Set{}/T_Rock_{}.png", I % 50u, I);
}

FString MaterialPath (uint32 I)
{
	return FString::Format("/Project/Materials/Set{}/M_Rock_{}.frtmat.yml", I % 20u, I);
}

FString ModelPath (uint32 I)
{
	return FString::Format("/Project/Models/Set{}/SM_Rock_{}.gltf", I % 20u, I);
}

FString ActionPath (uint32 I)
{
	return FString::Format("/Project/Data/Set{}/D_{}.frtinputaction", I % 10u, I);
}

// Two rule labels per record, as a mount file's Labels rules would give them.
std::vector<FString> MakeLabels (FStringView Kind, uint32 Set)
{
	return { FString(Kind), FString::Format("Set{}", Set) };
}

// 10k assets, 45k edges: textures; materials with twelve texture edges (texture 0 is used by every 20th
// material); models with three sub-entries, a .bin companion and edges to it and fourteen materials;
// input actions with six edges to other actions.
SRegistryDelta MakeFixture ()
{
	SRegistryDelta delta = MakeMountsDelta();
	for (uint32 i = 0u; i < TextureCount; ++i)
	{
		AddTexture(delta, TexturePath(i), 1024, 1024);
		delta.RecordUpserts.back().RuleLabels = MakeLabels("Texture", i % 50u);
	}
	for (uint32 i = 0u; i < MaterialCount; ++i)
	{
		delta.FileUpserts.push_back(MakeFile(MaterialPath(i)));
		SRecordUpsert material = MakeRecord(MaterialPath(i), reflect::core_types::Get().Material, "Material.Legacy");
		material.RuleLabels = MakeLabels("Material", i % 20u);
		for (uint32 k = 0u; k < 12u; ++k)
		{
			const uint32 texture = k == 0u && i % 20u == 0u ? 0u : (i * 12u + k + 1u) % TextureCount;
			material.Edges.push_back(MakePathEdge(
				TexturePath(texture), EDepFlags::Build | EDepFlags::Path, FString::Format("slots[{}].texture", k)));
		}
		delta.RecordUpserts.push_back(std::move(material));
	}
	for (uint32 i = 0u; i < ModelCount; ++i)
	{
		const FString path = ModelPath(i);
		const FString bin = FString::Format("/Project/Models/Set{}/SM_Rock_{}.bin", i % 20u, i);
		delta.FileUpserts.push_back(MakeFile(path, 5000u));
		delta.FileUpserts.push_back(MakeFile(bin, 50000u, EFileClass::Unclaimed));
		SRecordUpsert model = MakeRecord(path, reflect::core_types::Get().Model, "Model.Gltf");
		model.RuleLabels = MakeLabels("Model", i % 20u);
		model.Tags = { MakeIntTag("MeshCount", 2), MakeIntTag("VertexCount", 4000) };
		model.SubEntries.push_back(SSubEntryDecl {
			"mesh:LOD0", 0u, reflect::core_types::Get().Mesh, ERecordFlags::None, { MakeIntTag("VertexCount", 3000) }
		});
		model.SubEntries.push_back(SSubEntryDecl {
			"mesh:LOD1", 0u, reflect::core_types::Get().Mesh, ERecordFlags::None, { MakeIntTag("VertexCount", 1000) }
		});
		model.SubEntries.push_back(
			SSubEntryDecl { "material:Rock", 0u, reflect::core_types::Get().Material, ERecordFlags::None, {} });
		model.Edges.push_back(
			MakePathEdge(bin, EDepFlags::Build | EDepFlags::Path | EDepFlags::Declared, "buffers[0].uri"));
		for (uint32 k = 0u; k < 14u; ++k)
		{
			model.Edges.push_back(MakePathEdge(
				MaterialPath((i * 14u + k) % MaterialCount), EDepFlags::Hard, FString::Format("materials[{}]", k)));
		}
		model.Companions = { bin };
		delta.RecordUpserts.push_back(std::move(model));
	}
	for (uint32 i = 0u; i < OtherCount; ++i)
	{
		const FString path = ActionPath(i);
		delta.FileUpserts.push_back(MakeFile(path, 200u));
		SRecordUpsert action = MakeRecord(path, reflect::core_types::Get().InputAction, "Input.Legacy");
		action.RuleLabels = MakeLabels("Input", i % 10u);
		STagValue kind;
		kind.Type = ETagType::Enum;
		kind.Bits = i % 2u;   // Button or Axis
		action.Tags = { STagDecl { "Kind", kind } };
		for (uint32 k = 1u; k <= 6u; ++k)
		{
			action.Edges.push_back(MakePathEdge(ActionPath((i + k * 37u) % OtherCount), EDepFlags::Path));
		}
		delta.RecordUpserts.push_back(std::move(action));
	}
	return delta;
}

void Check (
	const char* Name,
	double Measured,
	const SBudget& Budget,
	const char* Unit,
	const char* Note = "",
	bool bJudge = true)
{
	CheckBudget("[registry]", Name, Measured, Budget, Unit, Note, bJudge);
}

// The best of five timed loops over Count items, in nanoseconds per item; every item must be found.
template <typename TBody>
double TimeLookups (uint32 Count, TBody&& Body)
{
	double best = 1e30;
	for (uint32 round = 0u; round < 5u; ++round)
	{
		const uint64 begin = platform::ReadTimestamp();
		uint32 found = 0u;
		for (uint32 i = 0u; i < Count; ++i)
		{
			found += Body(i) ? 1u : 0u;
		}
		const double ns = platform::TimestampToMilliseconds(platform::ReadTimestamp() - begin) * 1e6 / Count;
		EXPECT_EQ(found, Count);
		best = (std::min)(best, ns);
	}
	return best;
}

void PrintMemory (const SRegistryMemoryStats& Memory)
{
	std::printf(
		"[registry] resident: files %.2f, folders %.2f, rule files %.2f, assets %.2f, sub-entries %.2f, type tables %.2f, "
		"graph %.2f, names %.2f, strings %.2f, labels %.2f, problems %.2f, identity %.2f, indices %.2f, writer %.2f, change ring %.2f MB\n",
		Memory.Files / 1048576.0, Memory.Folders / 1048576.0, Memory.RuleFiles / 1048576.0, Memory.Assets / 1048576.0,
		Memory.SubEntries / 1048576.0, Memory.TypeTables / 1048576.0, Memory.Graph / 1048576.0,
		Memory.Names / 1048576.0, Memory.Strings / 1048576.0, Memory.Labels / 1048576.0, Memory.Problems / 1048576.0,
		Memory.Identity / 1048576.0, Memory.Indices / 1048576.0, Memory.Writer / 1048576.0,
		Memory.ChangeRing / 1048576.0);
}


// The rows of one scale.
struct SScaleBudgets
{
	SBudget OneEditCommit { 2.0 };
	SBudget NewFileCommit { 2.0 };    // a commit that adds one file (§5.11's one-edit row: a new asset)
	SBudget RenumberCommit { 2.0 };   // the slowest of a burst of new files into one gap (one renumbers every file)
	SBudget GuidLookup { 50.0 };
	SBudget AssetId64Lookup { 50.0 };
	SBudget PathLookup { 0.5 };
	SBudget ResidentMemory;
	bool bJudge = true;    // false: printed only (1M + 5M rows, which §5.11 does not budget)
	bool bMetas = false;   // every asset with a meta (M4, edit [63]): the 100k columns
};


/**
 * Commits that add files, main-thread time: a new texture in an existing folder (median of 51, each into another
 * folder), then a burst of 64 new files into one gap between two neighbours - each takes a rank in the gap the
 * previous one left, so every dozen or so the gap is used up and every file is renumbered (the slowest of the burst,
 * and its median, printed).
 */
void MeasureNewFileCommits (CRegistryStore& Store, const SScaleBudgets& Budgets)
{
	std::vector<double> adds;
	for (uint32 i = 0u; i < 51u; ++i)
	{
		SRegistryDelta add;
		FString path = query_bench::GetTexturePath(i * 97u);
		path = FString::Format("{}_New{}.png", path.View().Left(path.Len() - 4u), i);
		AddTexture(add, path, 256, 256);
		Store.Commit(std::move(add));
		adds.push_back(Store.GetLastCommitStats().Milliseconds);
	}
	std::sort(adds.begin(), adds.end());
	Check(
		"NewFileCommitMs", adds[adds.size() / 2u], Budgets.NewFileCommit, "ms",
		"(median of 51 commits adding a texture)", Budgets.bJudge);

	std::vector<double> burst;
	const FString anchor = query_bench::GetTexturePath(3u);
	const FStringView stem = anchor.View().Left(anchor.Len() - 4u);
	for (uint32 i = 0u; i < 64u; ++i)
	{
		SRegistryDelta add;
		AddTexture(add, FString::Format("{}_{:03}.png", stem, i), 256, 256);   // after the previous one, before the next old file
		Store.Commit(std::move(add));
		burst.push_back(Store.GetLastCommitStats().Milliseconds);
	}
	const double slowest = *std::max_element(burst.begin(), burst.end());
	std::sort(burst.begin(), burst.end());
	const double median = burst[burst.size() / 2u];
	const FString note = FString::Format("(64 commits into one gap; median {:.3f} ms)", median);
	Check("NewFileBurstSlowestMs", slowest, Budgets.RenumberCommit, "ms", note.CStr(), Budgets.bJudge);
}

/**
 * The store's rows at one scale of G3's generator: the generated project committed, the graph compacted (as after a
 * snapshot load), then a one-edit commit (a material re-analyzed with other textures, the median of 51; journal
 * appends are H3's), GUID / AssetId64 / path lookups over every asset record in a shuffled order (and AssetId64 over
 * a fifth of the sub-entries, printed), and the resident memory (§5.11: the view's tables, the writer's state and
 * the change ring).
 */
void MeasureStoreAtScale (uint32 Assets, uint32 Rows, const SScaleBudgets& Budgets)
{
	FRT_TEST_MEMORY_POOL();
	const query_bench::CBenchTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CRegistryStore store;
	query_bench::SGeneratorSpec spec;
	spec.Assets = Assets;
	spec.Rows = Rows;
	spec.bMetas = Budgets.bMetas;
	const query_bench::SGeneratorReport report = query_bench::Generate(store, spec);
	store.CompactGraph();
	std::printf(
		"[registry] generated %u assets, %u rows: %u records, %u sub-entries, %u files, %u edges; %u commits %.0f ms\n",
		Assets, Rows, store.Live().GetRecordCount(), store.Live().GetSubEntryCount(), store.Live().GetFileCount(),
		GetTables(store.Live()).Graph.LiveEdges, report.Commits, report.CommitMilliseconds);
	ASSERT_EQ(store.Live().GetRecordCount(), Assets);
	if (Budgets.bMetas)
	{
		std::printf(
			"[registry] metas: %u (%.0f B each on average, %.2f MB of bytes); %u meta copies kept\n", report.Metas,
			report.Metas > 0u ? static_cast<double>(report.MetaBytes) / report.Metas : 0.0,
			report.MetaBytes / 1048576.0, store.Live().GetMetaCopyCount());
		EXPECT_EQ(store.Live().GetMetaCopyCount(), Assets);
	}

	// One edit: a material re-analyzed with a changed texture list. Median of 51 commits.
	std::vector<double> commits;
	const FString material = query_bench::GetMaterialPath(7u);
	for (uint32 i = 0u; i < 51u; ++i)
	{
		SRegistryDelta edit;
		const FString textures[] = {
			query_bench::GetTexturePath(i), query_bench::GetTexturePath(i + 1u), query_bench::GetTexturePath(i + 2u)
		};
		AddMaterial(edit, material, { textures[0].View(), textures[1].View(), textures[2].View() });
		store.Commit(std::move(edit));
		commits.push_back(store.GetLastCommitStats().Milliseconds);
	}
	std::sort(commits.begin(), commits.end());
	Check(
		"OneEditCommitMs", commits[commits.size() / 2u], Budgets.OneEditCommit, "ms", "(median of 51)", Budgets.bJudge);
	MeasureNewFileCommits(store, Budgets);

	const std::shared_ptr<const CRegistryView> view = store.Acquire();
	const SRegistryTables& tables = GetTables(*view);
	std::vector<SAssetId> ids;
	std::vector<SAssetId64> ids64;
	std::vector<FString> paths;
	view->ForEachRecord([&] (SRecordId Record)
	{
		SAssetData data;
		view->GetRecord(Record, data);
		ids.push_back(data.Id);
		ids64.push_back(data.Id64);
		paths.push_back(data.MountPath);
	});
	std::vector<SAssetId64> subIds64;
	for (uint32 sub = 0u; sub < tables.SubEntries.Owner.Size(); sub += 5u)
	{
		if (tables.SubEntries.Owner[sub] != InvalidRow)
		{
			subIds64.push_back(SAssetId64 { tables.SubEntries.AssetId64[sub] });
		}
	}
	std::mt19937 random(42u);
	std::shuffle(ids.begin(), ids.end(), random);
	std::shuffle(ids64.begin(), ids64.end(), random);
	std::shuffle(paths.begin(), paths.end(), random);
	std::shuffle(subIds64.begin(), subIds64.end(), random);
	const uint32 count = static_cast<uint32>(ids.size());
	Check(
		"GuidLookupNs", TimeLookups(count, [&] (uint32 I) { return view->Find(ids[I]).has_value(); }),
		Budgets.GuidLookup, "ns", "", Budgets.bJudge);
	Check(
		"AssetId64LookupNs", TimeLookups(count, [&] (uint32 I) { return view->Find(ids64[I]).has_value(); }),
		Budgets.AssetId64Lookup, "ns", "", Budgets.bJudge);
	if (!subIds64.empty())
	{
		Check(
			"SubEntryId64LookupNs",
			TimeLookups(
				static_cast<uint32>(subIds64.size()), [&] (uint32 I) { return view->Find(subIds64[I]).has_value(); }),
			SBudget {}, "ns");
	}
	Check(
		"PathLookupUs", TimeLookups(count, [&] (uint32 I) { return view->FindByPath(paths[I]).has_value(); }) / 1000.0,
		Budgets.PathLookup, "us", "", Budgets.bJudge);

	const SRegistryMemoryStats memory = store.GetMemoryStats();
	PrintMemory(memory);
	if (Rows > 0u)
	{
		std::printf(
			"[registry] rows of Bench.Row (reflected, every field a column): %.1f bytes a row in type tables and sub-entries\n",
			static_cast<double>(memory.TypeTables + memory.SubEntries) / Rows);
	}
	Check(
		"ResidentMemoryMB", memory.Total / 1048576.0, Budgets.ResidentMemory, "MB",
		Budgets.bMetas
			? "(the generated store, a meta per asset; the loaded one: SnapshotBenchmarkTest)"
			: "(the generated store; the loaded one: SnapshotBenchmarkTest)");
	if (!Budgets.bMetas)
	{
		return;
	}
	// The metas' share (edit [63]: §5.11's row was measured without them) and what the bulk adoption pays for them
	// (each copy upserted, hashed and verified again, an index insert each): the adoption with them and with METAS
	// left out of the image, one thread, best of 3.
	Check(
		"IdentityMemoryMB", memory.Identity / 1048576.0, SBudget {}, "MB",
		"(METAS bytes and columns, aliases, former paths, tombstones; their indices are in 'indices')");
	const auto timeAdopt = [&] (bool bWithMetas)
	{
		double best = 1e30;
		for (uint32 round = 0u; round < 3u; ++round)
		{
			SRegistryImage image = view->ExportImage({});
			if (!bWithMetas)
			{
				image.Metas.clear();
			}
			CRegistryStore adopted;
			adopted.AdoptImage(std::move(image), view->GetRevision());
			best = (std::min)(best, adopted.GetLastCommitStats().Milliseconds);
		}
		return best;
	};
	const double withMetas = timeAdopt(true);
	const double withoutMetas = timeAdopt(false);
	Check(
		"AdoptWithMetasMs", withMetas, SBudget {}, "ms",
		FString::Format(
			"(one thread, best of 3; {:.2f} ms with METAS left out of the image: the copies cost {:.2f} ms)",
			withoutMetas, withMetas - withoutMetas).CStr());
}
}


TEST(RegistryBenchmarkTest, TheStoreMeetsItsBudgetsAt10kAssets)
{
	CRegistryStore store;
	uint64 start = platform::ReadTimestamp();
	store.Commit(MakeFixture());
	const double buildMs = platform::TimestampToMilliseconds(platform::ReadTimestamp() - start);
	const CRegistryView& live = store.Live();
	ASSERT_EQ(live.GetRecordCount(), TextureCount + MaterialCount + ModelCount + OtherCount);
	std::printf(
		"[registry] fixture: %u records, %u sub-entries, %u files, %u folders, %u edges, committed in %.1f ms\n",
		live.GetRecordCount(), live.GetSubEntryCount(), live.GetFileCount(), live.GetFolderCount(),
		GetTables(live).Graph.LiveEdges, buildMs);
	store.CompactGraph();

	// Full re-evaluations (a mount rules edit re-upserts every record) until the change ring has wrapped:
	// unchanged records reuse their rows, lists and edges, so nothing piles up; F3 compacts when due.
	const uint32 rounds = FRT_BUILD_DEBUG ? 1u : 6u;
	double reupsertMs = 0.0;
	for (uint32 round = 0u; round < rounds; ++round)
	{
		store.Commit(MakeFixture());
		reupsertMs = (std::max)(reupsertMs, store.GetLastCommitStats().Milliseconds);
		if (store.NeedsCompaction())
		{
			store.Compact();
		}
	}
	std::printf(
		"[registry] %u full re-upserts, the slowest %.1f ms; change ring %s\n", rounds, reupsertMs,
		store.ForEachChangeSince(0u, [] (const SRecordChange&) {}) ? "not full" : "full");

	// One edit: a material re-analyzed with a changed texture. Median of 51 commits.
	std::vector<double> commits;
	for (uint32 i = 0u; i < 51u; ++i)
	{
		SRegistryDelta edit;
		AddMaterial(edit, MaterialPath(7u), { TexturePath(i), TexturePath(i + 1u), TexturePath(i + 2u) });
		store.Commit(std::move(edit));
		commits.push_back(store.GetLastCommitStats().Milliseconds);
	}
	std::sort(commits.begin(), commits.end());
	Check("OneEditCommitMs", commits[commits.size() / 2u], SBudget { 2.0, -1.0, 0.1, 0.1 }, "ms", "(median of 51)");

	const std::shared_ptr<const CRegistryView> view = store.Acquire();
	std::vector<SAssetId> ids;
	std::vector<SAssetId64> ids64;
	std::vector<FString> paths;
	view->ForEachRecord([&] (SRecordId Record)
	{
		SAssetData data;
		view->GetRecord(Record, data);
		ids.push_back(data.Id);
		ids64.push_back(data.Id64);
		paths.push_back(data.MountPath);
	});
	std::mt19937 random(42u);
	std::shuffle(ids.begin(), ids.end(), random);
	std::shuffle(ids64.begin(), ids64.end(), random);
	std::shuffle(paths.begin(), paths.end(), random);

	const uint32 count = static_cast<uint32>(ids.size());
	// The AssetId64 and path guards: see TheLookupsMeetTheirBudgetsWithTheIndicesAtTheirFullest.
	Check(
		"GuidLookupNs", TimeLookups(count, [&] (uint32 I) { return view->Find(ids[I]).has_value(); }),
		SBudget { 50.0, -1.0, 55.0, 60.0 }, "ns");
	Check(
		"AssetId64LookupNs", TimeLookups(count, [&] (uint32 I) { return view->Find(ids64[I]).has_value(); }),
		SBudget { 50.0, -1.0, 43.0, 63.0 }, "ns");
	Check(
		"PathLookupUs", TimeLookups(count, [&] (uint32 I) { return view->FindByPath(paths[I]).has_value(); }) / 1000.0,
		SBudget { 0.5, -1.0, 0.8, 0.8 }, "us");

	// Transitive referencers of the most used texture: its materials, and the models that use those.
	const SRecordId texture = view->FindByPath(TexturePath(0u)).value_or(SRecordId {});
	std::vector<SRecordId> referencers;
	double referencersMs = 1e30;
	for (uint32 round = 0u; round < 5u; ++round)
	{
		const SRecordId roots[] = { texture };
		const uint64 begin = platform::ReadTimestamp();
		view->GetReferencerClosure(roots, EDepFlags {}, referencers);
		referencersMs = (std::min)(referencersMs, platform::TimestampToMilliseconds(platform::ReadTimestamp() - begin));
	}
	EXPECT_GT(referencers.size(), 100u);
	std::printf("[registry] transitive referencers of a shared texture: %zu records\n", referencers.size());
	// Release's guard (0.035 ms from the i7 before) holds what this PC measured on 2026-11-10: 0.011 ms in a whole Core-Test
	// run as a rule, but 0.040 once, and up to 0.022 alone (BenchmarkBudget.h). Development's 0.07 had the margin.
	Check("TransitiveReferencersMs", referencersMs, SBudget { 0.3, -1.0, 0.051, 0.07 }, "ms");

	// A substring over every record's name, through the folded shadows of NAMES (what a query's Text does).
	const SRegistryTables& tables = GetTables(*view);
	double substringMs = 1e30;
	uint32 hits = 0u;
	for (uint32 round = 0u; round < 5u; ++round)
	{
		const uint64 begin = platform::ReadTimestamp();
		hits = 0u;
		const uint32 rows = tables.Assets.File.Size();
		for (uint32 row = 0u; row < rows; ++row)
		{
			if (tables.Assets.File[row] != InvalidRow
				&& tables.Names.GetFolded(tables.Assets.Name[row]).Contains("rock_12"))
			{
				++hits;
			}
		}
		substringMs = (std::min)(substringMs, platform::TimestampToMilliseconds(platform::ReadTimestamp() - begin));
	}
	EXPECT_GT(hits, 0u);
	// Release: 0.056 ms as a rule, up to 0.113 alone unpinned or on CCD1 (2026-11-10), so 0.23 ms (0.17 before);
	// Development's 0.26 holds.
	Check(
		"NameSubstringMs", substringMs, SBudget { 0.2, -1.0, 0.23, 0.26 }, "ms",
		"(a bare loop over the folded names; the engine's: QueryBenchmarkTest)");

	const SRegistryMemoryStats memory = store.GetMemoryStats();
	PrintMemory(memory);
	EXPECT_EQ(memory.Total, ComputeMemoryStats(GetTables(store.Live())).Total + memory.Writer + memory.ChangeRing);
	Check("ResidentMemoryMB", memory.Total / 1048576.0, SBudget { 15.0, -1.0, 13.0, 13.0 }, "MB", "(change ring full)");

	// For the snapshot work (H3 owns its budgets): exporting the tables and rebuilding a store from them.
	start = platform::ReadTimestamp();
	SRegistryImage image = view->ExportImage({});
	const double exportMs = platform::TimestampToMilliseconds(platform::ReadTimestamp() - start);
	CRegistryStore adopted;
	adopted.AdoptImage(std::move(image), view->GetRevision());
	std::printf(
		"[registry] image: export %.2f ms, adopt (every index rebuilt, targets resolved, CSR built) %.2f ms\n",
		exportMs, adopted.GetLastCommitStats().Milliseconds);
	EXPECT_EQ(adopted.Live().GetRecordCount(), view->GetRecordCount());
}


namespace
{
/**
 * GUID, AssetId64 and path lookups with the indices near their fullest: a lookup that visits every entry of its key
 * (Find(SAssetId), the FILES path index) walks to the end of its probe cluster, whose length grows steeply with the
 * load, so one benchmark size can hide the worst case. 8150 (131k) assets put the GUID index at its maximum, 1/2
 * (RecordsByGuid), and AssetId64 at 0.70 of its 3/4; 12250 (196.5k) put the GUID index at 0.37, where the 3/4
 * maximum it had before held 0.75. Each size is a fresh generated store (no rows). Measured (Release, i7-13700K,
 * affinity 0xFFFFFC): GUID 23.4 ns at 8150 and 20.8 ns at 12250 (28.9 ns there at 3/4), AssetId64 8.6-9.8 ns,
 * path 0.15-0.16 us.
 */
void MeasureLookupsAtFullLoad (
	std::initializer_list<uint32> AssetCounts,
	const SBudget& Guid,
	const SBudget& Id64,
	const SBudget& Path)
{
	for (const uint32 assets : AssetCounts)
	{
		CRegistryStore store;
		query_bench::SGeneratorSpec spec;
		spec.Assets = assets;
		query_bench::Generate(store, spec);
		const std::shared_ptr<const CRegistryView> view = store.Acquire();
		const SRegistryIndices& indices = GetTables(*view).Indices;
		const auto load = [] (const CPagedHashIndex& Index)
		{
			return Index.GetCapacity() == 0u ? 0.0 : static_cast<double>(Index.GetCount()) / Index.GetCapacity();
		};
		std::printf(
			"[registry] %u assets: index loads GUID %.2f (max %u/8), AssetId64 %.2f, FILES path %.2f\n", assets,
			load(indices.RecordsByGuid), indices.RecordsByGuid.GetMaxLoadEighths(), load(indices.RecordsById64),
			load(indices.FilesByPath));
		std::vector<SAssetId> ids;
		std::vector<SAssetId64> ids64;
		std::vector<FString> paths;
		view->ForEachRecord([&] (SRecordId Record)
		{
			SAssetData data;
			view->GetRecord(Record, data);
			ids.push_back(data.Id);
			ids64.push_back(data.Id64);
			paths.push_back(data.MountPath);
		});
		std::mt19937 random(42u);
		std::shuffle(ids.begin(), ids.end(), random);
		std::shuffle(ids64.begin(), ids64.end(), random);
		std::shuffle(paths.begin(), paths.end(), random);
		const uint32 count = static_cast<uint32>(ids.size());
		Check(
			FString::Format("GuidLookupNs@{}", assets).CStr(),
			TimeLookups(count, [&] (uint32 I) { return view->Find(ids[I]).has_value(); }), Guid, "ns");
		Check(
			FString::Format("AssetId64LookupNs@{}", assets).CStr(),
			TimeLookups(count, [&] (uint32 I) { return view->Find(ids64[I]).has_value(); }), Id64, "ns");
		Check(
			FString::Format("PathLookupUs@{}", assets).CStr(),
			TimeLookups(count, [&] (uint32 I) { return view->FindByPath(paths[I]).has_value(); }) / 1000.0, Path, "us");
	}
}
}


namespace
{
/**
 * FindPrimary and FindRow (§5.11: 0.5 us each, decision 18): a generated store with tables (Assets and Rows), every
 * primary looked up by Alias:Name (the tables' DataTable:<stem> and the input maps' InputMap:<name>) and every row by its
 * table and key, then by RowId, in a shuffled order; the alias and name are given in another case for a fifth of the
 * primaries (the portable fold). Then table 0 grows to 5,000 rows, every other one pinned (`$id`: its RowId is no key's),
 * and its pinned rows and keys it lacks are looked up by key: two probes each, no scan of the table (UnderivedRowsByKey).
 */
void MeasurePrimaryAndRowLookups (uint32 Assets, uint32 Rows, const SBudget& Primary, const SBudget& Row)
{
	FRT_TEST_MEMORY_POOL();
	const query_bench::CBenchTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CRegistryStore store;
	query_bench::SGeneratorSpec spec;
	spec.Assets = Assets;
	spec.Rows = Rows;
	const query_bench::SGeneratorReport report = query_bench::Generate(store, spec);
	ASSERT_TRUE(report.bRealRows);
	const std::shared_ptr<const CRegistryView> view = store.Acquire();
	const SRegistryTables& tables = GetTables(*view);
	struct SName
	{
		FString Alias;
		FString Name;
	};
	std::vector<SName> primaries;
	for (uint32 entry = 0u; entry < tables.Primaries.Record.Size(); ++entry)
	{
		if (tables.Primaries.Record[entry] == InvalidRow)
		{
			continue;
		}
		SName name {
			FString(tables.Names.Get(tables.Primaries.Alias[entry])),
			FString(tables.Names.Get(tables.Primaries.Name[entry]))
		};
		if (entry % 5u == 0u)
		{
			name.Alias = name.Alias.FoldCase();
			name.Name = name.Name.FoldCase();
		}
		primaries.push_back(std::move(name));
	}
	ASSERT_EQ(primaries.size(), report.Tables + report.Maps);
	struct SRowKeyText
	{
		SRecordId Table;
		FString Key;
		uint64 RowId = 0u;
	};
	std::vector<SRowKeyText> rows;
	for (uint32 k = 0u; k < report.Tables; ++k)
	{
		const std::optional<SRecordId> table = view->FindPrimary("DataTable", query_bench::GetTableName(k));
		ASSERT_TRUE(table.has_value());
		view->ForEachSubEntry(*table, [&] (SRecordId Sub)
		{
			SAssetData data;
			view->GetRecord(Sub, data);
			rows.push_back(SRowKeyText { *table, data.Name, data.Id.SubId });
		});
	}
	ASSERT_EQ(rows.size(), Rows);
	std::mt19937 random(42u);
	std::shuffle(primaries.begin(), primaries.end(), random);
	std::shuffle(rows.begin(), rows.end(), random);
	const FString at = FString::Format("@{}+{}", Assets, Rows);
	Check(
		FString::Format("FindPrimaryUs{}", at).CStr(),
		TimeLookups(
			static_cast<uint32>(primaries.size()),
			[&] (uint32 I) { return view->FindPrimary(primaries[I].Alias, primaries[I].Name).has_value(); }) / 1000.0,
		Primary, "us", FString::Format("({} primaries, a fifth in another case)", primaries.size()).CStr());
	Check(
		FString::Format("FindRowUs{}", at).CStr(),
		TimeLookups(
			static_cast<uint32>(rows.size()),
			[&] (uint32 I) { return view->FindRow(rows[I].Table, rows[I].Key.View()).has_value(); }) / 1000.0,
		Row, "us", FString::Format("(by key, {} rows of {} tables)", rows.size(), report.Tables).CStr());
	Check(
		FString::Format("FindRowByIdUs{}", at).CStr(),
		TimeLookups(
			static_cast<uint32>(rows.size()),
			[&] (uint32 I) { return view->FindRow(rows[I].Table, rows[I].RowId).has_value(); }) / 1000.0,
		Row, "us", "(by RowId)");

	// Pinned rows and missing keys in a 5k-row table.
	constexpr uint32 BigRows = 5000u;
	SAssetData table;
	ASSERT_TRUE(view->GetRecord(FindRecord(*view, query_bench::GetTablePath(0u)), table));
	SRecordUpsert grown = query_bench::MakeTableRecord(types, 0u, BigRows, spec.Seed, report.Textures);
	grown.Guid = table.Id.Guid;
	std::vector<std::pair<uint64, uint64>> pins;
	for (uint32 i = 0u; i < BigRows; i += 2u)
	{
		SSubEntryDecl& sub = grown.SubEntries[i];
		const uint64 pin = (sub.SubId * 0x9E3779B97F4A7C15ull) | 1u;
		pins.emplace_back(sub.SubId, pin);
		sub.SubId = pin;
		sub.Flags |= ERecordFlags::PinnedId;
	}
	std::sort(pins.begin(), pins.end());
	for (SEdgeDecl& edge : grown.Edges)
	{
		const auto pin = std::lower_bound(pins.begin(), pins.end(), std::pair(edge.FromSub, uint64(0u)));
		if (pin != pins.end() && pin->first == edge.FromSub)
		{
			edge.FromSub = pin->second;
		}
	}
	SRegistryDelta grow;
	grow.RecordUpserts.push_back(std::move(grown));
	store.Commit(std::move(grow));
	const std::shared_ptr<const CRegistryView> big = store.Acquire();
	const SRecordId bigTable = FindRecord(*big, query_bench::GetTablePath(0u));
	std::vector<FString> pinnedKeys;
	std::vector<FString> missingKeys;
	for (uint32 i = 0u; i < BigRows; i += 2u)
	{
		pinnedKeys.push_back(FString::Format("Row_{}", i));
		missingKeys.push_back(FString::Format("Row_{}x", i));
	}
	std::shuffle(pinnedKeys.begin(), pinnedKeys.end(), random);
	uint32 found = 0u;
	for (const FString& key : pinnedKeys)
	{
		found += big->FindRow(bigTable, key.View()).has_value() ? 1u : 0u;
	}
	ASSERT_EQ(found, pinnedKeys.size()) << "every pinned row by its key";
	Check(
		FString::Format("FindPinnedRowUs{}", at).CStr(),
		TimeLookups(
			static_cast<uint32>(pinnedKeys.size()),
			[&] (uint32 I) { return big->FindRow(bigTable, pinnedKeys[I].View()).has_value(); }) / 1000.0,
		Row, "us", FString::Format("(by key, {} pinned rows of a {}-row table)", pinnedKeys.size(), BigRows).CStr());
	Check(
		FString::Format("FindMissingRowUs{}", at).CStr(),
		TimeLookups(
			static_cast<uint32>(missingKeys.size()),
			[&] (uint32 I) { return !big->FindRow(bigTable, missingKeys[I].View()).has_value(); }) / 1000.0,
		Row, "us", FString::Format("(a key the {}-row table lacks)", BigRows).CStr());
}
}


// The lookups' guards, here and in the two 10k store tests, follow BenchmarkBudget.h's rule (2026-11-10, 9950X3D, RAM at
// 3600): about twice the upper end of what a lookup takes unpinned, as verify runs Core-Test - such a process mostly lands
// on CCD1, whose L3 the desktop's programs share - alone or inside the whole suite. AssetId64 depends on the process, not
// the die: alone 24.7-35.6 ns at 8150 in Development and 18.2-26.5 in Release, 19.0-31.0 and 14.0-21.2 ns at 10k; whole
// Development runs read up to 37.7 ns at 8150 and 30.2 at 10k, over M3's guards from the i7 (36 / 24 and 30 / 20 ns). Its
// guards: 72 / 54 ns here, 63 / 43 at 10k. The path lookup depends on the die: about 0.1 us on CCD0 in either build, but up
// to 0.42 us at 12250 and 0.39 at 10k unpinned or on CCD1, 0.41 at 10k in a whole run and 0.52 at 12250 under load; one
// guard serves both builds, 0.85 us here and 0.8 at 10k. Smaller slowdowns are the nightly's relative check's.
TEST(RegistryBenchmarkTest, TheLookupsMeetTheirBudgetsWithTheIndicesAtTheirFullest)
{
	MeasureLookupsAtFullLoad(
		{ FixtureSize(8150u), FixtureSize(12250u) }, SBudget { 50.0, -1.0, 60.0, 75.0 },
		SBudget { 50.0, -1.0, 54.0, 72.0 }, SBudget { 0.5, -1.0, 0.85, 0.85 });
	MeasurePrimaryAndRowLookups(
		FixtureSize(10000u), FixtureSize(50000u), SBudget { 0.5, -1.0, 0.3, 0.45 }, SBudget { 0.5, -1.0, 0.3, 0.45 });
}

TEST(RegistryBenchmarkTest, DISABLED_TheLookupsAt100kScaleWithTheIndicesAtTheirFullest)
{
	MeasurePrimaryAndRowLookups(100000u, 500000u, SBudget { 0.5, -1.0, 0.5, 1.0 }, SBudget { 0.5, -1.0, 0.5, 1.0 });
	// 196.5k assets is twice the 100k column: the lookups' cache misses there go to memory (GUID 65 ns, path 0.66 us
	// measured on the i7-13700K, both over 5.11's figures, printed as MISSED); the guards hold what was measured. On the
	// 9950X3D (RAM at 3600, alone) the path lookup depends on the die: 0.19-0.35 us on the V-Cache one, whose L3 holds
	// the tables, 0.46-0.61 us on the other, where an unpinned process runs; 0.36-0.39 us there since FindByPath compares
	// the files' folded shadows (one dependent load less) and allocates nothing. GUID 24-30 ns on either.
	MeasureLookupsAtFullLoad(
		{ 131000u, 196500u }, SBudget { 50.0, -1.0, 90.0, 180.0 }, SBudget { 50.0, -1.0, 40.0, 60.0 },
		SBudget { 0.5, -1.0, 0.9, 1.8 });
}

TEST(RegistryBenchmarkTest, TheStoreMeetsItsBudgetsAt10kGeneratedAssets)
{
	SScaleBudgets budgets;
	budgets.OneEditCommit = SBudget { 2.0, -1.0, 0.1, 0.1 };
	budgets.NewFileCommit = SBudget { 2.0, -1.0, 0.75, 0.75 };
	// Release's burst of new files took up to 1.31 ms alone unpinned or on CCD1 (2026-11-10), so 2.7 ms (2 before).
	budgets.RenumberCommit = SBudget { 2.0, -1.0, 2.7, 2.0 };
	budgets.GuidLookup = SBudget { 50.0, -1.0, 55.0, 60.0 };
	// The AssetId64 and path guards: see TheLookupsMeetTheirBudgetsWithTheIndicesAtTheirFullest.
	budgets.AssetId64Lookup = SBudget { 50.0, -1.0, 43.0, 63.0 };
	budgets.PathLookup = SBudget { 0.5, -1.0, 0.8, 0.8 };
	budgets.ResidentMemory = SBudget { 15.0, -1.0, 13.0, 13.0 };
	MeasureStoreAtScale(FixtureSize(10000u), 0u, budgets);
}

// The generator's metas (SGeneratorSpec::bMetas, the 100k columns'): every asset record takes the meta's GUID, its file
// row says Paired, the meta has a FILES row of its own (never counted) and a METAS copy that survives an adoption.
TEST(RegistryBenchmarkTest, TheGeneratorsMetasGiveEveryAssetItsGuidAndACopy)
{
	CRegistryStore store;
	query_bench::SGeneratorSpec spec;
	spec.Assets = 1000u;
	spec.bMetas = true;
	const query_bench::SGeneratorReport report = query_bench::Generate(store, spec);
	const CRegistryView& view = store.Live();
	EXPECT_EQ(report.Metas, spec.Assets);
	EXPECT_EQ(view.GetMetaCopyCount(), spec.Assets);
	uint32 paired = 0u;
	view.ForEachRecord([&] (SRecordId Record)
	{
		SAssetData data;
		view.GetRecord(Record, data);
		const std::optional<SMetaCopyView> copy = view.FindMetaCopy(data.Id.Guid);
		const std::optional<SStoredFile> file = FindStoredFile(view, data.MountPath);
		paired += copy.has_value() && copy->SourcePath == data.MountPath.View()
				&& data.Id.Guid != MakeProvisionalGuid(data.MountPath) && file.has_value()
				&& file->MetaState == EMetaState::Paired && file->MetaHash == copy->Hash
			? 1u
			: 0u;
	});
	EXPECT_EQ(paired, spec.Assets);
	CRegistryStore adopted;
	adopted.AdoptImage(view.ExportImage({}), view.GetRevision());
	EXPECT_EQ(adopted.Live().GetMetaCopyCount(), spec.Assets);
	EXPECT_EQ(adopted.Live().GetFileCount(), view.GetFileCount());
}

// AssetId64LookupNs at 100k (2026-11-08, Release, alone, median of 5 per placement, BASE b601924 / M5 025fd18): this
// test 24.8 / 24.4 ns unpinned, 25.8 / 25.2 ns on the V-Cache CCD (affinity 0xFFFF), 24.8 / 24.4 ns on the other
// (0xFFFF0000); with 500k rows 26.0 / 25.2, 27.1 / 26.1, 25.4 / 24.7 ns; at 131000 in the lookups test 29.4 / 28.8,
// 30.2 / 30.0, 29.1 / 29.3 ns. Unlike the path lookup (2-2.5x faster on the V-Cache CCD) it does not depend on the die,
// and M5 did not move it; the nightly measured under 20 ns on BASE on 2026-11-07. The 20 / 30 ns guards miss on BASE and
// M5 alike (§5.11's 50 ns holds). The Release guards are 32 ns here and 40 ns at 131000 since the cross-piece fixes,
// above those figures with headroom; §5.11's 50 ns is what FRT_PERF_STRICT judges.
TEST(RegistryBenchmarkTest, DISABLED_TheStoreAt100kAssets)
{
	SScaleBudgets budgets;
	budgets.OneEditCommit = SBudget { 2.0, -1.0, 0.2, 0.5 };
	budgets.NewFileCommit = SBudget { 2.0, -1.0, 1.0, 2.0 };
	budgets.RenumberCommit = SBudget { 2.0, -1.0, 2.0, 4.0 };
	budgets.GuidLookup = SBudget { 50.0, -1.0, 40.0, 80.0 };
	budgets.AssetId64Lookup = SBudget { 50.0, -1.0, 32.0, 40.0 };
	budgets.PathLookup = SBudget { 0.5, -1.0, 0.5, 1.0 };
	budgets.bMetas = true;
	MeasureStoreAtScale(100000u, 0u, budgets);
}

TEST(RegistryBenchmarkTest, DISABLED_TheStoreAt100kAssetsAnd500kRows)
{
	SScaleBudgets budgets;
	budgets.OneEditCommit = SBudget { 2.0, -1.0, 0.2, 0.5 };
	budgets.NewFileCommit = SBudget { 2.0, -1.0, 1.0, 2.0 };
	budgets.RenumberCommit = SBudget { 2.0, -1.0, 2.0, 4.0 };
	budgets.GuidLookup = SBudget { 50.0, -1.0, 40.0, 80.0 };
	budgets.AssetId64Lookup = SBudget { 50.0, -1.0, 32.0, 40.0 };
	budgets.PathLookup = SBudget { 0.5, -1.0, 0.5, 1.0 };
	// A meta per asset (edit [63]) costs about 25 MB here: 172.0 MB against 147.3 MB without them (alone, 9950X3D):
	// the metas' FILES rows 10.3, their path refs 1.1, METAS 6.0 (columns 4.1, compressed blocks 1.9), their path and
	// GUID indices 6.0, the writer's lists 1.3. At M4 it was 51 MB (197.3 MB; §5.11 revised to 210 MB): a meta's row
	// now shares its source's path bytes and takes no name, and METAS keeps its copies compressed. §5.11: 180 MB since.
	// M7 made frt.Material a reflected DataAsset whose 16 searchable keys are columns of its type table: type tables
	// 25.3 -> 30.8 MB, 172.5 MB before and 178.0 after, so the guard is 179 MB (175 before).
	budgets.ResidentMemory = SBudget { 180.0, -1.0, 179.0, 179.0 };
	budgets.bMetas = true;
	MeasureStoreAtScale(100000u, 500000u, budgets);
}


namespace
{
// 100 records with ten name references each into table 0's 5,000 rows (a tenth of them to rows it lacks): what a 5k-row
// table edit must not re-resolve.
SRegistryDelta MakeTableReferrers ()
{
	SRegistryDelta referrers;
	for (uint32 r = 0u; r < 100u; ++r)
	{
		const FString path = FString::Format("/Project/Bench/Referrers/Ref_{}.frt", r);
		referrers.FileUpserts.push_back(MakeFile(path));
		SRecordUpsert record = MakeRecord(path);
		for (uint32 e = 0u; e < 10u; ++e)
		{
			SEdgeDecl edge;
			edge.TargetName = e == 9u
				? FString::Format("DataTable:{}#Gone_{}", query_bench::GetTableName(0u), r)
				: FString::Format("DataTable:{}#Row_{}", query_bench::GetTableName(0u), (r * 10u + e) * 5u % 5000u);
			edge.Flags = EDepFlags::Row | EDepFlags::Declared;
			edge.FieldPath = FString::Format("Ammo.{}", e);
			record.Edges.push_back(std::move(edge));
		}
		referrers.RecordUpserts.push_back(std::move(record));
	}
	return referrers;
}

/**
 * The data edits of §5.11 at store level: the generated project with data assets (1% of the assets, Bench.Weapon: every
 * field a column, a computed tag) and a 5k-row table of the deferred row type Bench.RowDeferred. A data asset's
 * re-analyzed record committed with another Damage (the median of 51; its computed DPS comes with it, as the deferred
 * step's follow-up delta brings it), then the 5k-row table re-analyzed with one row changed (median of 11): the commit a
 * frame pays. 1,000 name references point into that table (100 records, a tenth of them to rows it lacks): a value-only
 * re-analysis re-resolves none of them and collects no row references (SRegistryCommitStats, asserted). Every computed
 * column is complete after each commit. The deferred slice (H5) is measured through the registry: MeasureDeferredEdits.
 */
void MeasureDataEdits (
	uint32 Assets,
	uint32 Rows,
	bool bMetas,
	const SBudget& AssetEdit,
	const SBudget& TableEdit,
	bool bJudge)
{
	FRT_TEST_MEMORY_POOL();
	const query_bench::CBenchTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CRegistryStore store;
	query_bench::SGeneratorSpec spec;
	spec.Assets = Assets;
	spec.Rows = Rows;
	spec.DataAssets = Assets / 100u;
	spec.bMetas = bMetas;
	const query_bench::SGeneratorReport report = query_bench::Generate(store, spec);
	store.CompactGraph();
	ASSERT_TRUE(report.bRealRows);

	// A data asset edit.
	const FString weaponPath = query_bench::GetDataAssetPath(7u);
	SAssetData weapon;
	ASSERT_TRUE(store.Live().GetRecord(FindRecord(store.Live(), weaponPath), weapon));
	std::vector<double> commits;
	for (uint32 i = 0u; i < 51u; ++i)
	{
		SRegistryDelta edit;
		SRecordUpsert record =
			query_bench::MakeDataAssetRecord(types, 7u, 10.0 + i, spec.Seed, report.Textures, report.Rows);
		record.Guid = weapon.Id.Guid;
		edit.RecordUpserts.push_back(std::move(record));
		store.Commit(std::move(edit));
		commits.push_back(store.GetLastCommitStats().Milliseconds);
		EXPECT_EQ(store.GetLastCommitStats().TargetsResolved, 0u) << "a value edit names nothing new";
		EXPECT_EQ(store.GetLastCommitStats().RowReferenceRecords, 0u);
	}
	std::sort(commits.begin(), commits.end());
	Check(
		"DataAssetEditCommitMs", commits[commits.size() / 2u], AssetEdit, "ms",
		FString::Format(
			"(median of 51; {} data assets, every field a column; the deferred slice: the registry's)",
			report.DataAssets).CStr(),
		bJudge);
	std::vector<SRecordId> records;
	EXPECT_EQ(store.Live().RunText("type:Bench.Weapon DPS>0", records).value_or(0u), report.DataAssets)
		<< "every computed column complete";

	// A 5k-row table of the deferred row type (table 0 grown to 5000 rows), then re-analyzed with one row changed.
	const FString tablePath = query_bench::GetTablePath(0u);
	SAssetData table;
	ASSERT_TRUE(store.Live().GetRecord(FindRecord(store.Live(), tablePath), table));
	const auto makeTable = [&] (int64 ChangedDamage)
	{
		SRecordUpsert record = query_bench::MakeTableRecord(
			types, 0u, 5000u, spec.Seed, report.Textures, query_bench::EBenchRows::RowDeferred);
		record.Guid = table.Id.Guid;
		record.SubEntries[1234].Tags[0].Value = STagValue::FromInt64(ChangedDamage);
		return record;
	};
	{
		SRegistryDelta grow;
		grow.RecordUpserts.push_back(makeTable(0));
		store.Commit(std::move(grow));
		Check(
			"TableGrowTo5kRowsCommitMs", store.GetLastCommitStats().Milliseconds, SBudget {}, "ms",
			"(table 0 from 500 rows of Bench.Row to 5000 of Bench.RowDeferred)", false);
	}
	store.Commit(MakeTableReferrers());
	std::vector<double> tableCommits;
	for (uint32 i = 0u; i < 11u; ++i)
	{
		SRegistryDelta edit;
		edit.RecordUpserts.push_back(makeTable(10000000 + i));
		store.Commit(std::move(edit));
		tableCommits.push_back(store.GetLastCommitStats().Milliseconds);
		EXPECT_EQ(store.GetLastCommitStats().TargetsResolved, 0u)
			<< "1,000 name targets point into the table: none looks again";
		EXPECT_EQ(store.GetLastCommitStats().RowReferenceRecords, 0u) << "no record's edges walked";
	}
	std::sort(tableCommits.begin(), tableCommits.end());
	Check(
		"FiveThousandRowTableEditCommitMs", tableCommits[tableCommits.size() / 2u], TableEdit, "ms",
		"(median of 11 commits of the 5k-row table, one row changed; frames 1, settle: the registry's deferred step)",
		bJudge);
	EXPECT_EQ(
		store.Live()
			.RunText(FString::Format("rows table:{} TagCount=2", query_bench::GetTableName(0u)).View(), records)
			.value_or(0u),
		5000u)
		<< "every computed column complete";
	EXPECT_EQ(
		store.Live()
			.RunText(FString::Format("rows table:{} Damage=10000010", query_bench::GetTableName(0u)).View(), records)
			.value_or(0u),
		1u);
	EXPECT_EQ(store.Live().RunText("is:broken-ref dir:/Project/Bench/Referrers", records).value_or(0u), 100u)
		<< "the references to rows it lacks";
	EXPECT_GE(store.Live().GetRowReferrerCount(FindRecord(store.Live(), tablePath), MakeRowId("Row_5")), 1u)
		<< "Ref_0 names it (a data asset may too)";
}
}


// The 5k-row table's edit commit takes 1.1-3.6 ms alone unpinned or on CCD1 in Release (2026-11-10, 9950X3D): its guard is
// about twice the upper end, 7.2 ms (4 ms before; BenchmarkBudget.h). Development's 8 ms holds.
TEST(RegistryBenchmarkTest, TheDataEditsMeetTheirBudgetsAt10kAssetsAnd50kRows)
{
	MeasureDataEdits(
		FixtureSize(10000u), FixtureSize(50000u), false, SBudget { 2.0, -1.0, 0.2, 0.3 },
		SBudget { 2.0, -1.0, 7.2, 8.0 }, true);
}

TEST(RegistryBenchmarkTest, DISABLED_TheDataEditsAt100kAssetsAnd500kRows)
{
	// The 5k-row table edit's guard is the 10k test's: its cost is the table's, not the project's (measured 2.0-3.0 ms in
	// Release at 10k while other builds ran; the §5.11 figure 2 ms is judged under FRT_PERF_STRICT).
	MeasureDataEdits(100000u, 500000u, true, SBudget { 2.0, -1.0, 0.5, 1.0 }, SBudget { 2.0, -1.0, 4.0, 8.0 }, true);
}


namespace
{
// What pumping the registry frame by frame until it is idle took: each Pump (with the worker completions before it) is a
// frame, as CEngine::BeginFrame calls it.
struct SSettle
{
	double FirstFrameMs = 0.0;   // the frame that committed the edit (and ran a slice with what its budget left)
	double MaxFrameMs = 0.0;
	uint32 MaxFrame = 0u;   // which frame it was (0: the first)
	uint32 Frames = 0u;
	double SettleMs = 0.0;     // the frames back to back, from the first Pump to idle (the test's own checks excluded)
	uint64 Compactions = 0u;   // store compactions the frames ran (Pump compacts when idle and due)
};


template <typename TAfterFirst>
SSettle PumpUntilSettled (jobs::CWorkerPool& Pool, CAssetRegistry& Registry, TAfterFirst&& AfterFirstFrame)
{
	SSettle settle;
	const uint64 compactions = Registry.GetCounters().Compactions;
	const uint64 start = platform::ReadTimestamp();
	uint64 checks = 0u;   // AfterFirstFrame's time: the test's, not the registry's
	for (;;)
	{
		const uint64 frame = platform::ReadTimestamp();
		Pool.PumpCompletions();
		Registry.Pump();
		const double ms = platform::TimestampToMilliseconds(platform::ReadTimestamp() - frame);
		if (settle.Frames == 0u)
		{
			settle.FirstFrameMs = ms;
			const uint64 check = platform::ReadTimestamp();
			AfterFirstFrame();
			checks = platform::ReadTimestamp() - check;
		}
		if (ms > settle.MaxFrameMs)
		{
			settle.MaxFrameMs = ms;
			settle.MaxFrame = settle.Frames;
		}
		++settle.Frames;
		if (Registry.IsIdle() || settle.Frames >= 100000u)
		{
			break;
		}
	}
	settle.SettleMs = platform::TimestampToMilliseconds(platform::ReadTimestamp() - start - checks);
	settle.Compactions = Registry.GetCounters().Compactions - compactions;
	EXPECT_TRUE(Registry.IsIdle());
	return settle;
}

double GetMedian (std::vector<double> Values)
{
	std::sort(Values.begin(), Values.end());
	return Values[Values.size() / 2u];
}

// Record without its computed tags (Keys), flagged TagsPending with its rows: what Analyze commits for a type no worker
// may construct (decision 11).
void MakePending (SRecordUpsert& Record, FStringView Key)
{
	Record.Flags |= ERecordFlags::TagsPending;
	std::erase_if(Record.Tags, [Key] (const STagDecl& Tag) { return Tag.Key.View() == Key; });
	for (SSubEntryDecl& sub : Record.SubEntries)
	{
		sub.Flags |= ERecordFlags::TagsPending;
		std::erase_if(sub.Tags, [Key] (const STagDecl& Tag) { return Tag.Key.View() == Key; });
	}
}

// A generated Bench.RowDeferred table's rows with i % 4 Tags elements each (row i) and their computed TagCount to match:
// the generator gives every row two, so a computed tag on the wrong row would look right.
void SetDistinctTagCounts (SRecordUpsert& Record)
{
	for (uint32 i = 0u; i < Record.SubEntries.size(); ++i)
	{
		std::vector<STagDecl>& tags = Record.SubEntries[i].Tags;
		std::erase_if(tags, [] (const STagDecl& Tag) { return Tag.Key == "Tags" || Tag.Key == "TagCount"; });   // Damage stays first
		for (uint32 k = 0u; k < i % 4u; ++k)
		{
			tags.push_back(STagDecl { FString("Tags"), STagValue::FromInt64(static_cast<int64>(i + k)) });
		}
		tags.push_back(STagDecl { FString("TagCount"), STagValue::FromInt64(static_cast<int64>(i % 4u)) });
	}
}

// The document a generated Bench.Weapon record was gathered from (the fields its computed tag and validator read).
std::shared_ptr<const reflect::CDataTree> MakeWeaponTree (
	const SRecordUpsert& Record,
	query_bench::SBenchWeapon& OutWeapon)
{
	std::vector<int64> modes;
	for (const STagDecl& tag : Record.Tags)
	{
		if (tag.Key == "Damage")
		{
			OutWeapon.Damage = static_cast<float>(tag.Value.AsDouble());
		}
		else if (tag.Key == "Rate")
		{
			OutWeapon.Rate = static_cast<float>(tag.Value.AsDouble());
		}
		else if (tag.Key == "Modes")
		{
			modes.push_back(tag.Value.AsInt64());
		}
	}
	FString text =
		FString::Format("$type: Bench.Weapon\nDamage: {}\nRate: {}\nModes: [", OutWeapon.Damage, OutWeapon.Rate);
	for (size_t i = 0u; i < modes.size(); ++i)
	{
		text.AppendFormat("{}{}", i == 0u ? "" : ", ", modes[i]);
	}
	text += "]\n";
	auto tree = std::make_shared<reflect::CDataTree>();
	EXPECT_TRUE(reflect::ParseYaml(text.View(), *tree));
	return tree;
}

// The document of a generated Bench.RowDeferred table (each row's Damage and Tags, as its tags hold them), its rows in
// the record's order.
std::shared_ptr<const reflect::CDataTree> MakeDeferredTableTree (const SRecordUpsert& Record)
{
	FString text("$type: frt.DataTable\n$rowType: Bench.RowDeferred\nRows:\n");
	for (const SSubEntryDecl& sub : Record.SubEntries)
	{
		text.AppendFormat("  {}:\n", sub.Label);
		for (const STagDecl& tag : sub.Tags)
		{
			if (tag.Key == "Damage")
			{
				text.AppendFormat("    Damage: {}\n", tag.Value.AsInt64());
			}
		}
		const char* separator = "";
		text += "    Tags: [";
		for (const STagDecl& tag : sub.Tags)
		{
			if (tag.Key == "Tags")
			{
				text.AppendFormat("{}{}", separator, tag.Value.AsInt64());
				separator = ", ";
			}
		}
		text += "]\n";
	}
	auto tree = std::make_shared<reflect::CDataTree>();
	EXPECT_TRUE(reflect::ParseYaml(text.View(), *tree));
	return tree;
}

/**
 * §5.11's data edits through the asset registry's frames (decision 11): the generated project in a registry's store, then
 * a data asset of the deferred type Bench.Weapon re-analyzed with another Damage, committed TagsPending without its
 * computed DPS, and its main-thread step (a temporary instance, the computed tag, the validator, the follow-up commit)
 * run by the registry's idle tick; Pump is called frame by frame until the registry is idle. A frame's main-thread time
 * is the commit and the deferred slice together (Pump runs both within FrameBudgetMs): judged per edit as its slowest
 * frame, the median of 51 edits. Then the 5k-row table of Bench.RowDeferred (table 0, with the 1,000 name references
 * into it) re-analyzed with one row changed: its first frame commits it TagsPending (no TagCount column until the step
 * publishes, never a stale one), the step computes 5,000 rows a slice at a time and publishes them in one follow-up
 * commit; its frames, judged like the table edit's commit, and its settle time judged by a guard, the first frame and
 * the frame count reported (median of 11). After
 * each settle every computed tag is there and correct (each row its own: the rows hold 0-3 Tags elements) and nothing is
 * TagsPending. The records go to the registry's store as Analyze results would (SAssetRegistryTestAccess::QueueAnalyzed):
 * no file is read, so the frames hold only the main thread's part. About 0.7 s in Release and 3.4 s in Debug (a 10k +
 * 50k-row project, 62 edits, 11 5k-row documents parsed; Debug a fifth of the project and 3 table edits): the gate's
 * 10k column.
 */
void MeasureDeferredEdits (
	uint32 Assets,
	uint32 Rows,
	bool bMetas,
	const SBudget& AssetFrame,
	const SBudget& TableFrame,
	const SBudget& TableSettle,
	bool bJudge)
{
	FRT_TEST_MEMORY_POOL();
	const query_bench::CBenchTypes types;
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Відкладений крок");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	CAssetRegistry registry(desc);
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));

	CRegistryStore& store = SAssetRegistryTestAccess::GetStore(registry);
	query_bench::SGeneratorSpec spec;
	spec.Assets = Assets;
	spec.Rows = Rows;
	spec.DataAssets = Assets / 100u;
	spec.bMetas = bMetas;
	const query_bench::SGeneratorReport report = query_bench::Generate(store, spec);
	store.CompactGraph();
	ASSERT_TRUE(report.bRealRows);
	ASSERT_TRUE(registry.IsIdle());
	const auto count = [&] (FStringView Query)
	{
		std::vector<SRecordId> records;
		return registry.Live().RunText(Query, records).value_or(~0u);
	};
	const auto flagsOf = [&] (SRecordId Record)
	{
		SAssetData data;
		return registry.Live().GetRecord(Record, data) ? data.Flags : ERecordFlags::None;
	};

	// Data asset edits.
	const FString weaponPath = query_bench::GetDataAssetPath(7u);
	SAssetData weapon;
	ASSERT_TRUE(registry.Live().GetRecord(FindRecord(registry.Live(), weaponPath), weapon));
	std::vector<double> assetFrames;
	std::vector<double> assetSettles;
	std::vector<double> assetFrameCounts;
	double assetWorst = 0.0;
	uint64 assetCompactions = 0u;
	for (uint32 i = 0u; i < 51u; ++i)
	{
		SRegistryDelta edit;
		SRecordUpsert record =
			query_bench::MakeDataAssetRecord(types, 7u, 20.0 + i, spec.Seed, report.Textures, report.Rows);
		record.Guid = weapon.Id.Guid;
		query_bench::SBenchWeapon expected;
		std::shared_ptr<const reflect::CDataTree> document = MakeWeaponTree(record, expected);
		MakePending(record, "DPS");
		edit.RecordUpserts.push_back(std::move(record));
		SAssetRegistryTestAccess::QueueAnalyzed(
			registry, std::move(edit), weaponPath, types.Weapon, reflect::InvalidTypeId, std::move(document));
		const SSettle settle = PumpUntilSettled(pool, registry, [] {});
		assetFrames.push_back(settle.MaxFrameMs);
		assetSettles.push_back(settle.SettleMs);
		assetFrameCounts.push_back(settle.Frames);
		assetWorst = (std::max)(assetWorst, settle.MaxFrameMs);
		assetCompactions += settle.Compactions;
		const SRecordId record7 = FindRecord(registry.Live(), weaponPath);
		STagValue dps;
		ASSERT_TRUE(registry.Live().GetTag(record7, "DPS", dps)) << "the computed tag after settle, edit " << i;
		EXPECT_DOUBLE_EQ(dps.AsDouble(), query_bench::ComputeBenchDps(expected)) << i;
		EXPECT_FALSE(HasAnyFlags(flagsOf(record7), ERecordFlags::TagsPending)) << i;
	}
	EXPECT_EQ(count("type:Bench.Weapon DPS>0"), report.DataAssets) << "every computed column complete";
	EXPECT_EQ(count(FString::Format("type:Bench.Weapon Damage={}", 20 + 50).View()), 1u);
	Check(
		"DataAssetEditFrameMs", GetMedian(assetFrames), AssetFrame, "ms",
		FString::Format(
			"(commit + deferred slice, the slowest frame of each edit, median of 51; worst {:.3f} ms; settle {:.3f} ms in {} frames; {} data assets; {} compactions)",
			assetWorst, GetMedian(assetSettles), GetMedian(assetFrameCounts), report.DataAssets, assetCompactions)
			.CStr(),
		bJudge);

	// The 5k-row table of Bench.RowDeferred.
	const FString tablePath = query_bench::GetTablePath(0u);
	SAssetData table;
	ASSERT_TRUE(registry.Live().GetRecord(FindRecord(registry.Live(), tablePath), table));
	const auto makeTable = [&] (int64 ChangedDamage)
	{
		SRecordUpsert record = query_bench::MakeTableRecord(
			types, 0u, 5000u, spec.Seed, report.Textures, query_bench::EBenchRows::RowDeferred);
		record.Guid = table.Id.Guid;
		record.SubEntries[1234].Tags[0].Value = STagValue::FromInt64(ChangedDamage);
		SetDistinctTagCounts(record);
		return record;
	};
	std::vector<FString> rowKeys;
	{
		SRegistryDelta grow;
		grow.RecordUpserts.push_back(makeTable(0));
		for (const SSubEntryDecl& sub : grow.RecordUpserts.back().SubEntries)
		{
			rowKeys.push_back(sub.Label);
		}
		SAssetRegistryTestAccess::Commit(registry, std::move(grow));
		SAssetRegistryTestAccess::Commit(registry, MakeTableReferrers());
	}
	const auto tableRecordOf = [&] { return FindRecord(registry.Live(), tablePath); };
	// Each row's TagCount (row i: i % 4), so a computed value published on the wrong row fails too: the rows that lack
	// it or hold another.
	const auto countWrongTagCounts = [&]
	{
		const CRegistryView& view = registry.Live();
		const SRecordId tableRecord = tableRecordOf();
		uint32 wrong = 0u;
		for (uint32 r = 0u; r < rowKeys.size(); ++r)
		{
			const std::optional<SRecordId> row = view.FindRow(tableRecord, rowKeys[r].View());
			STagValue value;
			wrong += !row.has_value() || !view.GetTag(*row, "TagCount", value)
					|| value.AsInt64() != static_cast<int64>(r % 4u)
				? 1u
				: 0u;
		}
		return wrong;
	};
	const FString tagCountQuery = FString::Format("rows table:{} TagCount>=0", query_bench::GetTableName(0u));
	ASSERT_EQ(count(tagCountQuery.View()), 5000u);
	ASSERT_EQ(countWrongTagCounts(), 0u);
	std::vector<double> tableFrames;
	std::vector<double> firstFrames;
	std::vector<double> tableSettles;
	std::vector<double> tableFrameCounts;
	double tableWorst = 0.0;
	uint32 worstFrame = 0u;
	uint64 tableCompactions = 0u;
	const uint32 tableEdits = FRT_BUILD_DEBUG ? 3u : 11u;
	for (uint32 i = 0u; i < tableEdits; ++i)
	{
		SRegistryDelta edit;
		SRecordUpsert record = makeTable(10000000 + i);
		std::shared_ptr<const reflect::CDataTree> document = MakeDeferredTableTree(record);
		MakePending(record, "TagCount");
		edit.RecordUpserts.push_back(std::move(record));
		SAssetRegistryTestAccess::QueueAnalyzed(
			registry, std::move(edit), tablePath, reflect::core_types::Get().DataTable, types.RowDeferred,
			std::move(document));
		uint32 pendingAfterFirst = ~0u;
		bool bTablePendingAfterFirst = false;
		const SSettle settle = PumpUntilSettled(pool, registry, [&]
		{
			pendingAfterFirst = count(tagCountQuery.View());
			bTablePendingAfterFirst = HasAnyFlags(flagsOf(tableRecordOf()), ERecordFlags::TagsPending);
		});
		EXPECT_TRUE(bTablePendingAfterFirst) << "committed TagsPending in the first frame, edit " << i;
		EXPECT_EQ(pendingAfterFirst, 0u) << "no TagCount until the step publishes (never a stale value), edit " << i;
		EXPECT_GE(settle.Frames, 2u);
		tableFrames.push_back(settle.MaxFrameMs);
		firstFrames.push_back(settle.FirstFrameMs);
		tableSettles.push_back(settle.SettleMs);
		tableFrameCounts.push_back(settle.Frames);
		tableCompactions += settle.Compactions;
		if (settle.MaxFrameMs > tableWorst)
		{
			tableWorst = settle.MaxFrameMs;
			worstFrame = settle.MaxFrame;
		}
		EXPECT_EQ(count(tagCountQuery.View()), 5000u) << "every computed tag after settle, edit " << i;
		EXPECT_EQ(countWrongTagCounts(), 0u) << "each row's own computed tag after settle, edit " << i;
		EXPECT_EQ(
			count(FString::Format("rows table:{} Damage={}", query_bench::GetTableName(0u), 10000000 + i).View()), 1u)
			<< i;
		EXPECT_FALSE(HasAnyFlags(flagsOf(tableRecordOf()), ERecordFlags::TagsPending)) << i;
		uint32 pendingRows = 0u;
		registry.Live().ForEachSubEntry(
			tableRecordOf(),
			[&] (SRecordId Sub) { pendingRows += HasAnyFlags(flagsOf(Sub), ERecordFlags::TagsPending) ? 1u : 0u; });
		EXPECT_EQ(pendingRows, 0u) << i;
	}
	EXPECT_EQ(count("is:broken-ref dir:/Project/Bench/Referrers"), 100u) << "the references to rows it lacks";
	Check(
		"FiveThousandRowTableEditFrameMs", GetMedian(tableFrames), TableFrame, "ms",
		FString::Format(
			"(commit or deferred slice + follow-up commit, the slowest frame of each edit, median of {}; worst {:.3f} ms in frame {}; "
			"first frame {:.3f} ms; settle {:.2f} ms in {} frames; {} compactions)",
			tableEdits, tableWorst, worstFrame + 1u, GetMedian(firstFrames), GetMedian(tableSettles),
			GetMedian(tableFrameCounts), tableCompactions).CStr(),
		bJudge);
	// The frame above sits at the slice deadline by construction (FrameBudgetMs less the margin), so a slower deferred
	// step adds frames rather than moving it: the settle time (the sum of the edit's frames) shows it, judged by its
	// guard; the first frame and the frame count are reported.
	Check(
		"FiveThousandRowTableSettleMs", GetMedian(tableSettles), TableSettle, "ms",
		FString::Format("(from the commit to the computed column published, every frame, median of {})", tableEdits)
			.CStr(),
		bJudge);
	Check(
		"FiveThousandRowTableFirstFrameMs", GetMedian(firstFrames), SBudget {}, "ms", "(the commit's frame, median)",
		false);
	Check(
		"FiveThousandRowTableFrames", GetMedian(tableFrameCounts), SBudget {}, "frames",
		"(frames until settled, median)", false);
	registry.ShutDown();
}
}


// Both meet §5.11's 2 ms per frame. The 5k-row table's first frame commits it TagsPending (its rows re-upserted in place:
// 0.8-1.3 ms, the edges compared by one hash; the step's start 0.2 ms) and its slice takes what the frame budget leaves
// (FrameBudgetMs less a 0.35 ms margin), so that frame is about 1.65 ms by design; the other slices take 1.0 ms and the
// follow-up writes the computed column in place (SComputedTagsSet, 0.5-0.8 ms with the last rows) in a slice whose rows
// leave room for it. Measured (Release, affinity 0xFFFF, median of 5 processes, the cross-piece fixes, interleaved with
// 9701bf8 while other builds ran): 1.82 ms at 10k (3.84 before), settle 7.3 ms; at 100k + 500k 1.66 ms quiet (first
// frames 1.65, worst 1.95), settle 7.1 ms in 7 frames. The guards are twice the figures alone (BenchmarkBudget.h);
// FRT_PERF_STRICT judges 2 ms. The settle time has no §5.11 figure: its Release guard is twice what it measures alone
// (CCD0: 7.2 ms at 10k, 5.9-6.9 ms at 100k + 500k; 11.3-11.5 ms before the STORE fix); Development measured 9.4-13.4 ms
// alone and beside a build, and its 30 ms guard is more than twice that, as a row in the whole suite unpinned needs.
// Development's frame guard is likewise twice what the frame measures alone unpinned, where Windows mostly puts it on
// CCD1: 4.1-4.7 ms there against 2.3 ms on CCD0 (2026-11-09), so 9 ms; the nightly's relative check judges the change.
// Release's frame runs in the same two modes unpinned or on CCD1, 2.1-2.8 or 3.6-5.0 ms alone, and read 4.19 ms in a whole
// Core-Test run, which failed its 4 ms guard. Since 2026-11-10 both builds' guards are about twice the upper end of those
// runs (BenchmarkBudget.h): the frame up to 5.1 ms alone in Development and 5.0 in Release, so 11 and 10 ms; Release's
// settle up to 12.4 ms, so 24 ms.
TEST(RegistryBenchmarkTest, TheDeferredDataEditsFrameByFrameAt10kAssetsAnd50kRows)
{
	MeasureDeferredEdits(
		FixtureSize(10000u), FixtureSize(50000u), false, SBudget { 2.0, -1.0, 0.15, 0.25 },
		SBudget { 2.0, -1.0, 10.0, 11.0 }, SBudget { -1.0, -1.0, 24.0, 30.0 }, true);
}

TEST(RegistryBenchmarkTest, DISABLED_TheDeferredDataEditsAt100kAssetsAnd500kRows)
{
	MeasureDeferredEdits(
		100000u, 500000u, true, SBudget { 2.0, -1.0, 0.3, 0.6 }, SBudget { 2.0, -1.0, 4.0, 4.0 },
		SBudget { -1.0, -1.0, 15.0, 30.0 }, true);
}

// What REF001 costs a commit (dev builds also look for what each reference may have meant), where every texture has a name and
// bytes of its own, where all are called albedo.png, each in its folder, as many projects have it, and where all have the same
// bytes (a placeholder): as many documents come whose texture is not there as there are textures elsewhere, then one more texture,
// then all that were missing at once (a checkout); then those go and come in commits of the size that a scan makes. Whatever walks
// all files that are alike, or all references that wait for one, for each of the others or in every commit shows in the latter two.
TEST(RegistryBenchmarkTest, MissingReferencesCostAsMuchWhereEveryFileHasTheSameName)
{
	// What is alike: nothing, the names, the bytes.
	constexpr uint32 kNone = 0u;
	constexpr uint32 kName = 1u;
	constexpr uint32 kBytes = 2u;
	constexpr uint32 kKinds = 3u;
	constexpr uint32 kSteps = 5u;
	constexpr uint32 kFilesInACommit = 16u;
	const uint32 count = FixtureSize(10000u);
	const hash::SContentHash white = hash::HashContent(FStringView("білий").AsBytes());
	const auto pathOf = [] (uint32 Alike, const char* Root, uint32 I)
	{
		return Alike == kName
			? FString::Format("/Project/{}/Set{}/M_{}/albedo.png", Root, I % 50u, I)
			: FString::Format("/Project/{}/Set{}/M_{}/T_Rock_{}.png", Root, I % 50u, I, I);
	};
	const auto add = [&] (SRegistryDelta& Delta, uint32 Alike, const char* Root, uint32 I)
	{
		AddTexture(Delta, pathOf(Alike, Root, I));
		if (Alike == kBytes)
		{
			Delta.FileUpserts.back().ContentHash = white;
		}
	};
	const auto remember = [&] (SRegistryDelta& Delta, uint32 Alike, uint32 I)
	{
		if (Alike == kBytes)
		{
			const FString path = pathOf(Alike, "Gone", I);
			Delta.Tombstones.push_back(STombstone { MakeProvisionalGuid(path), path, white, {}, 1 });
		}
	};
	double best[kKinds][kSteps];
	for (auto& row : best)
	{
		std::fill(std::begin(row), std::end(row), 1e30);
	}
	for (uint32 round = 0u; round < (FRT_BUILD_DEBUG ? 1u : 3u); ++round)
	{
		for (uint32 alike = kNone; alike < kKinds; ++alike)
		{
			CRegistryStore store;
			SRegistryDelta there = MakeMountsDelta();
			for (uint32 i = 0u; i < count; ++i)
			{
				add(there, alike, "There", i);
				remember(there, alike, i);
			}
			store.Commit(std::move(there));
			store.CompleteInitialScan();

			std::vector<SRegistryDelta> steps[kSteps];
			steps[0].resize(1u);
			steps[1].resize(1u);
			steps[2].resize(1u);
			steps[3].resize((count + kFilesInACommit - 1u) / kFilesInACommit);
			steps[4].resize(steps[3].size());
			for (uint32 i = 0u; i < count; ++i)
			{
				const FString path = FString::Format("/Project/Documents/Set{}/D_{}.frt", i % 50u, i);
				steps[0][0].FileUpserts.push_back(MakeFile(path));
				SRecordUpsert document = MakeRecord(path, reflect::core_types::Get().Material, "Document");
				document.Edges.push_back(MakePathEdge(pathOf(alike, "Gone", i), EDepFlags::Declared, "albedo"));
				steps[0][0].RecordUpserts.push_back(std::move(document));
				add(steps[2][0], alike, "Gone", i);
				steps[3][i / kFilesInACommit].FileRemoves.push_back(pathOf(alike, "Gone", i));
				remember(steps[3][i / kFilesInACommit], alike, i);
				add(steps[4][i / kFilesInACommit], alike, "Gone", i);
			}
			add(steps[1][0], alike, "Another", 0u);
			for (uint32 i = 0u; i < kSteps; ++i)
			{
				double milliseconds = 0.0;
				for (SRegistryDelta& delta : steps[i])
				{
					store.Commit(std::move(delta));
					milliseconds += store.GetLastCommitStats().Milliseconds;
				}
				best[alike][i] = (std::min)(best[alike][i], milliseconds);
				uint32 missing = 0u;
				store.Live().ForEachDiagnostic(
					FindRecord(store.Live(), "/Project/Documents/Set7/D_7.frt"),
					[&] (const SDiagnostic& Problem) { missing += Problem.Code == kRef001 ? 1u : 0u; });
				ASSERT_EQ(missing, i == 2u || i == 4u ? 0u : 1u) << "step " << i;
			}
		}
	}
	const char* const kNames[kKinds][kSteps] = {
		{
			"MissingOwnNamesMs", "OneFileMoreOwnNamesMs", "AllBackOwnNamesMs", "GoInCommitsOwnNamesMs",
			"BackInCommitsOwnNamesMs"
		},
		{
			"MissingOneNameMs", "OneFileMoreOneNameMs", "AllBackOneNameMs", "GoInCommitsOneNameMs",
			"BackInCommitsOneNameMs"
		},
		{
			"MissingSameBytesMs", "OneFileMoreSameBytesMs", "AllBackSameBytesMs", "GoInCommitsSameBytesMs",
			"BackInCommitsSameBytesMs"
		}
	};
	for (uint32 alike = kNone; alike < kKinds; ++alike)
	{
		for (uint32 i = 0u; i < kSteps; ++i)
		{
			Check(kNames[alike][i], best[alike][i], SBudget {}, "ms");
		}
	}
	if (IsPerfJudged() && !FRT_BUILD_DEBUG)
	{
		// About as much; with a walk over what is alike for each, 5 to 15 times as much at this size, and in commits hundreds of times.
		for (const uint32 alike : { kName, kBytes })
		{
			SCOPED_TRACE(alike);
			EXPECT_LT(best[alike][0], best[kNone][0] * 3.0);
			EXPECT_LT(best[alike][1], best[kNone][0] * 0.3);
			EXPECT_LT(best[alike][2], best[kNone][2] * 3.0);
			EXPECT_LT(best[alike][3], best[kNone][3] * 3.0);
			EXPECT_LT(best[alike][4], best[kNone][4] * 3.0);
		}
	}
}

TEST(RegistryBenchmarkTest, DISABLED_TheStoreAt1MAssetsAnd5MRows)
{
	SScaleBudgets budgets;
	budgets.bJudge = false;
	MeasureStoreAtScale(1000000u, 5000000u, budgets);
}
