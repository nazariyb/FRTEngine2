// A reference written in a text form - a mount path, `Alias:Name`, `DataTable:T#Row`, and so every reference cell of a
// CSV table - has its field's AssetRef or RowRef tag, as one in the `$asset` map form has (§4.4, decision 7; the Docs'
// promise that a CSV table gathers like an equal .frt table): the store writes the id the edge resolves to into the tag
// when it commits the record and whenever the edge resolves anew (its target comes, moves or goes: absent while
// unresolved). So a query with a reference literal and the typed Where(&Row::Tracer, ...) match a CSV reference column,
// and the Data Browser's reference cell names its target. A key several text-form edges name holds a tag only when they
// all resolve to one id, whatever order the edges come in, so a commit's replay and an image's bulk adoption agree.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Documents/DocumentTestTypes.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetId.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Registry/DataView.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryView.h"
#include "Jobs/WorkerPool.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::registry_test;
using namespace frt::test::documents;


namespace
{
SAssetRegistryDesc MakeDesc (const test::rules::CRulesTree& Tree, jobs::CWorkerPool& Pool)
{
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(Tree.Resolve());
	desc.Pool = &Pool;
	return desc;
}

bool Settle (jobs::CWorkerPool& Pool, CAssetRegistry& Registry)
{
	return test::WaitUntil([&]
	{
		Pool.PumpCompletions();
		Registry.Pump();
		return Registry.IsIdle();
	}, std::chrono::seconds(60));
}

std::optional<uint64> GetBits (const CRegistryView& View, FStringView Path, FStringView Key)
{
	STagValue value;
	const SRecordId record = FindRecord(View, Path);
	return record.IsValid() && View.GetTag(record, Key, value) ? std::optional<uint64>(value.Bits) : std::nullopt;
}

uint64 GetId64 (const CRegistryView& View, FStringView Path)
{
	SAssetData data;
	const SRecordId record = FindRecord(View, Path);
	return record.IsValid() && View.GetRecord(record, data) ? MakeAssetId64(data.Id).Value : 0u;
}

std::vector<FString> Query (const CRegistryView& View, FStringView Text)
{
	std::vector<SRecordId> records;
	SDiagnostic error;
	EXPECT_TRUE(View.RunText(Text, records, &error).has_value()) << Text.ToStdString() << ": " << error.Message.CStr();
	std::vector<FString> paths;
	for (const SRecordId record : records)
	{
		SAssetData data;
		if (View.GetRecord(record, data))
		{
			paths.push_back(data.MountPath);
		}
	}
	std::sort(paths.begin(), paths.end());
	return paths;
}

void Scan (const test::rules::CRulesTree&, jobs::CWorkerPool& Pool, CAssetRegistry& Registry, FStringView Folder)
{
	const FString paths[] = { FString(Folder) };
	ASSERT_TRUE(Registry.ScanPathsSynchronous(paths, 60.0));
	ASSERT_TRUE(Settle(Pool, Registry));
}
}


TEST(ReferenceTagTest, TextFormReferencesOfACsvTableAndADocumentHaveTheTagsTheMapFormWouldGive)
{
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Посилання текстом");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules(
		"FormatVersion: 1\nRules:\n  - { Match: \"Data/*.csv\", Importer: DataTable.Csv, Settings: { RowType: DocTest.AmmoRow } }\n");
	tree.WriteProjectContent(
		"Data/Ammo.csv", "Key,Damage,Caliber,Tracer\nRifle556,10,5.56,/Project/Weapons/Rifle.frt\nPistol9,7,9mm,\n");
	tree.WriteProjectContent(
		"Weapons/Rifle.frt",
		"$type: DocTest.Weapon\nDisplayName: Rifle\nUpgrade: Weapon:Carbine\nAmmo: DataTable:Ammo#Rifle556\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	CAssetRegistry registry(MakeDesc(tree, pool));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));

	{
		const CRegistryView& view = registry.Live();
		const uint64 rifle = GetId64(view, "/Project/Weapons/Rifle.frt");
		ASSERT_NE(rifle, 0u) << Dump(view).CStr();
		// A CSV reference cell (a mount path): the row's Tracer tag is the rifle's id, as `{ $asset: <rifle> }` gives.
		EXPECT_EQ(GetBits(view, "/Project/Data/Ammo.csv#Rifle556", "Tracer"), rifle) << Dump(view).CStr();
		EXPECT_EQ(GetBits(view, "/Project/Data/Ammo.csv#Pistol9", "Tracer"), std::nullopt)
			<< "an empty cell writes no tag";
		EXPECT_EQ(
			Query(view, "rows table:Ammo Tracer=/Project/Weapons/Rifle.frt"),
			std::vector<FString>({ "/Project/Data/Ammo.csv#Rifle556" }));
		// A document's row reference by name: the row's id; a primary reference to a weapon nobody wrote yet: no tag.
		EXPECT_EQ(
			GetBits(view, "/Project/Weapons/Rifle.frt", "Ammo"), GetId64(view, "/Project/Data/Ammo.csv#Rifle556"));
		EXPECT_EQ(
			Query(view, "type:DocTest.Weapon Ammo=DataTable:Ammo#Rifle556"),
			std::vector<FString>({ "/Project/Weapons/Rifle.frt" }));
		EXPECT_EQ(GetBits(view, "/Project/Weapons/Rifle.frt", "Upgrade"), std::nullopt) << "unresolved: absent";

		// The Data Browser's reference cell names the target (it reads the tag).
		CDataView data;
		data.SetQuery("rows table:Ammo");
		ASSERT_TRUE(data.Update(view));
		const std::optional<uint32> tracer = data.FindColumn("Tracer");
		const std::optional<uint32> name = data.FindColumn("$Name");
		ASSERT_TRUE(tracer.has_value() && name.has_value());
		bool bFound = false;
		for (uint32 row = 0u; row < data.GetFetchedCount(); ++row)
		{
			if (data.FormatCell(view, row, *name) == FString("Rifle556"))
			{
				bFound = true;
				EXPECT_TRUE(data.FormatCell(view, row, *tracer).View().Contains("Rifle"))
					<< data.FormatCell(view, row, *tracer).CStr();
				const std::optional<SRecordId> target = data.FindReferenceTarget(view, row, *tracer);
				EXPECT_TRUE(target.has_value() && *target == FindRecord(view, "/Project/Weapons/Rifle.frt"))
					<< "the cell opens the rifle";
			}
		}
		EXPECT_TRUE(bFound);
	}

	// The name's target comes: the referrer's tag follows, with nothing analyzed again; it goes: absent again.
	tree.WriteProjectContent("Weapons/Carbine.frt", "$type: DocTest.Weapon\nDisplayName: Carbine\n");
	Scan(tree, pool, registry, "/Project/Weapons");
	EXPECT_EQ(
		GetBits(registry.Live(), "/Project/Weapons/Rifle.frt", "Upgrade"),
		GetId64(registry.Live(), "/Project/Weapons/Carbine.frt"));
	std::filesystem::remove(tree.Tree.ProjectContent() / "Weapons" / "Carbine.frt");
	Scan(tree, pool, registry, "/Project/Weapons");
	EXPECT_EQ(GetBits(registry.Live(), "/Project/Weapons/Rifle.frt", "Upgrade"), std::nullopt);

	// The CSV cell's target goes: its tag goes.
	std::filesystem::remove(tree.Tree.ProjectContent() / "Weapons" / "Rifle.frt");
	Scan(tree, pool, registry, "/Project/Weapons");
	EXPECT_EQ(GetBits(registry.Live(), "/Project/Data/Ammo.csv#Rifle556", "Tracer"), std::nullopt)
		<< Dump(registry.Live()).CStr();
	registry.ShutDown();
}


/**
 * A text-form reference's tag holds the id of its target, so it follows the target's GUID when that changes in place (a
 * meta written for a file that had a provisional id, a GUID edited by hand): the target's row and every resolution stay
 * as they were, yet the tag must name the new id, or a reference literal (which resolves to the new id) misses the row
 * and the Data Browser's cell names an id no record has.
 */
TEST(ReferenceTagTest, ATagFollowsItsTargetsGuidWhenItChangesInPlace)
{
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId weapon = test::CScopedTestTypes::Find<SWeaponData>();
	const auto addWeapon = [&] (SRegistryDelta& Delta, FStringView Path, const SGuid& Guid)
	{
		Delta.FileUpserts.push_back(MakeFile(Path));
		SRecordUpsert record = MakeRecord(Path, weapon, "Document");
		record.Guid = Guid;
		record.AssetType = EAssetTypeIndex::DataAsset;
		Delta.RecordUpserts.push_back(std::move(record));
	};
	CRegistryStore store;
	SRegistryDelta first = MakeMountsDelta();
	addWeapon(first, "/Project/Weapons/Carbine.frt", MakeProvisionalGuid("/Project/Weapons/Carbine.frt"));   // no meta yet
	addWeapon(first, "/Project/Weapons/Rifle.frt", MakeProvisionalGuid("/Project/Weapons/Rifle.frt"));
	first.RecordUpserts.back().Edges.push_back(
		MakePathEdge("/Project/Weapons/Carbine.frt", EDepFlags::Declared, "Upgrade"));
	store.Commit(std::move(first));
	ASSERT_EQ(
		GetBits(store.Live(), "/Project/Weapons/Rifle.frt", "Upgrade"),
		GetId64(store.Live(), "/Project/Weapons/Carbine.frt"))
		<< Dump(store.Live()).CStr();
	SAssetData rifle;
	ASSERT_TRUE(store.Live().GetRecord(FindRecord(store.Live(), "/Project/Weapons/Rifle.frt"), rifle));
	const uint64 rifleChanged = rifle.Revision;

	// Its meta is written: the same file, the same record, a real GUID.
	const SGuid real = SGuid::NewRandom();
	SRegistryDelta second;
	addWeapon(second, "/Project/Weapons/Carbine.frt", real);
	store.Commit(std::move(second));
	const CRegistryView& view = store.Live();
	const uint64 carbine = MakeAssetId64(SAssetId { real, 0u }).Value;
	ASSERT_EQ(GetId64(view, "/Project/Weapons/Carbine.frt"), carbine);
	EXPECT_EQ(GetBits(view, "/Project/Weapons/Rifle.frt", "Upgrade"), carbine)
		<< "the tag names the new id: " << Dump(view).CStr();
	EXPECT_EQ(
		Query(view, "type:DocTest.Weapon Upgrade=/Project/Weapons/Carbine.frt"),
		std::vector<FString>({ "/Project/Weapons/Rifle.frt" }));
	ASSERT_TRUE(view.GetRecord(FindRecord(view, "/Project/Weapons/Rifle.frt"), rifle));
	EXPECT_GT(rifle.Revision, rifleChanged) << "its tag changed: so did it";
}


/**
 * A key that several text-form edges name - a single-valued field written twice, which no importer of the engine does and a
 * test's delta may - holds a tag only when every one of those edges resolves to the same id; edges resolving to two ids,
 * or one resolved and one not, leave it absent. The answer never depends on the order the edges are stored in: a commit's
 * replay and an image's bulk adoption store them in different orders and must give the same tags (M7: frt.Material's
 * texture fields made legacy materials' Build|Path edges keyed). A model's material sub-entries give one record more keys
 * than the merge keeps on the stack (each sub-entry's type row is a key of its own).
 */
TEST(ReferenceTagTest, AKeySeveralEdgesNameHasATagOnlyWhenAllResolveToOneIdInAnyOrderAndAfterABulkAdoption)
{
	const reflect::TypeId material = reflect::core_types::Get().Material;
	constexpr FStringView A = "/Project/T/A.png";
	constexpr FStringView ASpelledOtherwise = "/Project/t/a.png";   // the same file under the mount's case-insensitive rule
	constexpr FStringView B = "/Project/T/B.png";
	constexpr FStringView C = "/Project/T/C.png";
	constexpr FStringView Missing = "/Project/T/Missing.png";
	struct SEdges
	{
		FStringView Label;
		FStringView Field;
		std::vector<FStringView> Targets;
	};
	// Model sub-entries: 3 materials x 3 texture keys = 9 keys on one record. A record keeps one edge per (sub-entry, target,
	// flags) whatever its field, so no target repeats within a sub-entry.
	const SEdges modelEdges[] = {
		{ "material:M0", "albedo.texture", { A } },
		{ "material:M0", "normal.texture", { B } },
		{ "material:M0", "emissive.texture", { Missing } },
		{ "material:M1", "albedo.texture", { A, ASpelledOtherwise } },
		{ "material:M1", "normal.texture", { B, C } },
		{ "material:M1", "emissive.texture", { Missing } },
		{ "material:M2", "albedo.texture", { C } },
		{ "material:M2", "normal.texture", { A } },
		{ "material:M2", "emissive.texture", { B, Missing } },
	};
	const auto makeDelta = [&] (bool bReversed)
	{
		const auto ordered = [&] (std::vector<FStringView> Targets)
		{
			if (bReversed)
			{
				std::reverse(Targets.begin(), Targets.end());
			}
			return Targets;
		};
		SRegistryDelta delta = MakeMountsDelta();
		AddTexture(delta, A);
		AddTexture(delta, B);
		AddTexture(delta, C);
		const auto addMaterial = [&] (FStringView Path, std::vector<FStringView> Targets)
		{
			delta.FileUpserts.push_back(MakeFile(Path));
			SRecordUpsert record = MakeRecord(Path, material, "Material.Legacy");
			for (const FStringView target : ordered(std::move(Targets)))
			{
				record.Edges.push_back(MakePathEdge(target, EDepFlags::Build | EDepFlags::Path, "albedo.texture"));
			}
			delta.RecordUpserts.push_back(std::move(record));
		};
		addMaterial("/Project/M/One.frtmat.yml", { A });
		addMaterial("/Project/M/Same.frtmat.yml", { A, ASpelledOtherwise });
		addMaterial("/Project/M/Differ.frtmat.yml", { A, B });
		addMaterial("/Project/M/Partly.frtmat.yml", { A, Missing });
		delta.FileUpserts.push_back(MakeFile("/Project/Hero.gltf"));
		SRecordUpsert model = MakeRecord("/Project/Hero.gltf", reflect::core_types::Get().Model, "Model.Gltf");
		for (const FStringView label :
			{ FStringView("material:M0"), FStringView("material:M1"), FStringView("material:M2") })
		{
			model.SubEntries.push_back(SSubEntryDecl { FString(label), 0u, material, ERecordFlags::None, {} });
		}
		std::vector<SEdgeDecl> edges;
		for (const SEdges& entry : modelEdges)
		{
			for (const FStringView target : ordered(entry.Targets))
			{
				SEdgeDecl edge = MakePathEdge(target, EDepFlags::Build | EDepFlags::Path, entry.Field);
				edge.FromSub = MakeSubId(entry.Label);
				edges.push_back(std::move(edge));
			}
		}
		if (bReversed)
		{
			std::reverse(edges.begin(), edges.end());
		}
		model.Edges = std::move(edges);
		delta.RecordUpserts.push_back(std::move(model));
		return delta;
	};

	const auto expectTags = [&] (const CRegistryView& View, FStringView What)
	{
		const uint64 a = GetId64(View, A);
		const uint64 b = GetId64(View, B);
		const uint64 c = GetId64(View, C);
		ASSERT_NE(a, 0u) << What.ToStdString() << ": " << Dump(View).CStr();
		ASSERT_NE(b, 0u) << What.ToStdString();
		ASSERT_NE(c, 0u) << What.ToStdString();
		EXPECT_EQ(GetBits(View, "/Project/M/One.frtmat.yml", "albedo.texture"), a)
			<< What.ToStdString() << ": one edge, its id";
		EXPECT_EQ(GetBits(View, "/Project/M/Same.frtmat.yml", "albedo.texture"), a)
			<< What.ToStdString() << ": two edges, one id";
		EXPECT_EQ(GetDependencies(View, FindRecord(View, "/Project/M/Same.frtmat.yml")).size(), 2u)
			<< What.ToStdString() << ": the two spellings are two edges";
		EXPECT_EQ(GetDependencies(View, FindRecord(View, "/Project/Hero.gltf")).size(), 12u)
			<< What.ToStdString() << ": every edge kept";
		EXPECT_EQ(GetBits(View, "/Project/M/Differ.frtmat.yml", "albedo.texture"), std::nullopt)
			<< What.ToStdString() << ": two ids";
		EXPECT_EQ(GetBits(View, "/Project/M/Partly.frtmat.yml", "albedo.texture"), std::nullopt)
			<< What.ToStdString() << ": one resolved, one not";
		const std::optional<uint64> expected[] = {
			a, b, std::nullopt, a, std::nullopt, std::nullopt, c, a, std::nullopt
		};
		for (uint32 i = 0u; i < std::size(modelEdges); ++i)
		{
			const FString path = FString::Format("/Project/Hero.gltf#{}", modelEdges[i].Label);
			ASSERT_TRUE(FindRecord(View, path).IsValid()) << path.CStr() << ": " << Dump(View).CStr();
			EXPECT_EQ(GetBits(View, path, modelEdges[i].Field), expected[i])
				<< What.ToStdString() << ": " << path.CStr() << " " << modelEdges[i].Field.ToStdString();
		}
	};

	CRegistryStore forward;
	forward.Commit(makeDelta(false));
	expectTags(forward.Live(), "replay, edges in order");
	CRegistryStore reversed;
	reversed.Commit(makeDelta(true));
	expectTags(reversed.Live(), "replay, edges reversed");

	// An image of each, adopted in bulk by an empty store: it derives the tags again from the edges as the image stores them.
	for (CRegistryStore* source : { &forward, &reversed })
	{
		CRegistryStore adopted;
		adopted.AdoptImage(source->Live().ExportImage({}), source->GetRevision());
		EXPECT_FALSE(adopted.GetLastCommitStats().bReplayedImage) << "the bulk path";
		expectTags(
			adopted.Live(),
			source == &forward
				? "bulk adoption of the image, edges in order"
				: "bulk adoption of the image, edges reversed");
		EXPECT_EQ(Dump(adopted.Live()), Dump(source->Live()));
	}
}
