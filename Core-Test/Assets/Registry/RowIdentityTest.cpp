// Row identity and the reference checks of the registry's commit (design §4.3, §4.4, §5.2, §13.4; M5 piece K5): a pinned
// row resolves by its old key (its pin) and by its new key (the alias index), a CSV row renamed through SubAssets.Renamed
// by its new key, each hit through a redirect flagged (REF006, is:redirected) while a row whose id is its key's adds no
// alias; the validators' lookups answer from the view's indices; a reference to a row its table lost is REF002 naming the
// key that appeared in the same change, with the pin fix-it as data, and the pin makes it resolve again; the id ledger's
// retired ids resolve (also after a compaction, and in either commit order; a retired id with two canonical ids resolves
// to the live one, and with two live ones to the last of them; a live redirect wins over them all, in every order of the
// commits, after a compaction and over an adopted image; a pruned alias hands its id to the ledger; a reference by a retired
// id counts for the row its entry names, its notice names the ledger and no pin of that row, and an entry whose row is gone
// leaves its id to the alias of the whole GUID) and a vanished row id it holds is REF002 with no referrer, unless the ledger retires it again; REF003 compares a reference's expected type with
// its target's (derived types accepted, and a base a module reload changed followed), DATA005 with the field's
// AllowedTypes (editor data), and both follow the sub-asset or row that a reference names as it comes, goes, is renamed or gets
// another type; a hard reference cycle is REF004 on each of its records, named by path, until it is broken
// or loses a record; REF009 counts the hard closure of a table whose row type holds a hard reference and of a primary
// asset with a hard row reference; is:redirected lists a record loaded through a redirect. Store-level tests on synthetic
// upserts whose types this file registers (CScopedTestTypes, every configuration), and one through the Document importer.
#include <gtest/gtest.h>

#include <algorithm>
#include <initializer_list>
#include <numeric>
#include <optional>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Query/QueryTestFixture.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRef.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Meta/IdLedger.h"
#include "Assets/Pipeline/DataValidation.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Jobs/WorkerPool.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;


// ---------------- Types of this file ----------------


namespace rowidtest
{
struct SItem
{
	int32 Price = 1;
};


struct SSword : SItem
{
	int32 Edge = 1;
};


struct SAxe : SItem
{
	int32 Heft = 1;
};


struct SAmmoRow
{
	int32 Damage = 5;
};


struct SPerkRow
{
	int32 Level = 1;
};


// A shop's item may be any SItem by type, a sword by AllowedTypes (DATA005).
struct SShop
{
	assets::TSoftAssetRef<SItem> Item;
	assets::TSoftAssetRef<SItem> Gift;
	TArray<assets::TSoftAssetRef<SItem>> Shelf;
};


// A row type that holds a hard reference (REF009), and a primary type with a hard row reference (REF009).
struct SLoadoutRow
{
	assets::TAssetRef<graphics::STexture> Icon;
};


struct SRifle
{
	assets::TRowRef<SAmmoRow> Ammo;
};


// A data asset renamed from RowId.OldCrate: its documents keep the old $type (is:redirected).
struct SCrate
{
	int32 Slots = 4;
};


// Two builds of one type, RowId.Gem: a module reload gives it RowId.Item as its base (the same name, so the same TypeId).
struct SGemV1
{
	int32 Carats = 1;
};


struct SGemV2 : SItem
{
	int32 Carats = 1;
};
}


FRT_DECLARE_TYPE(rowidtest::SItem, "RowId.Item");
FRT_DECLARE_TYPE(rowidtest::SSword, "RowId.Sword");
FRT_DECLARE_TYPE(rowidtest::SAxe, "RowId.Axe");
FRT_DECLARE_TYPE(rowidtest::SAmmoRow, "RowId.AmmoRow");
FRT_DECLARE_TYPE(rowidtest::SPerkRow, "RowId.PerkRow");
FRT_DECLARE_TYPE(rowidtest::SShop, "RowId.Shop");
FRT_DECLARE_TYPE(rowidtest::SLoadoutRow, "RowId.LoadoutRow");
FRT_DECLARE_TYPE(rowidtest::SRifle, "RowId.Rifle");
FRT_DECLARE_TYPE(rowidtest::SCrate, "RowId.Crate");
FRT_DECLARE_TYPE(rowidtest::SGemV1, "RowId.Gem");
FRT_DECLARE_TYPE(rowidtest::SGemV2, "RowId.Gem");

FRT_REFLECT_STRUCT(rowidtest::SItem, meta::DataAsset)
	FRT_FIELD(Price)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(rowidtest::SSword, meta::DataAsset, meta::Base<rowidtest::SItem>())
	FRT_FIELD(Edge)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(rowidtest::SAxe, meta::DataAsset, meta::Base<rowidtest::SItem>())
	FRT_FIELD(Heft)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(rowidtest::SAmmoRow, meta::TableRow)
	FRT_FIELD(Damage)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(rowidtest::SPerkRow, meta::TableRow)
	FRT_FIELD(Level)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(rowidtest::SShop, meta::DataAsset)
	FRT_FIELD(Item, meta::AllowedTypes("RowId.Sword"))
	FRT_FIELD(Gift)
	FRT_FIELD(Shelf, meta::AllowedTypes("RowId.Sword"))
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(rowidtest::SLoadoutRow, meta::TableRow)
	FRT_FIELD(Icon)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(rowidtest::SRifle, meta::Primary("RowRifle"))
	FRT_FIELD(Ammo)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(rowidtest::SCrate, meta::DataAsset, meta::FormerTypeNames("RowId.OldCrate"))
	FRT_FIELD(Slots)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(rowidtest::SGemV1, meta::DataAsset)
	FRT_FIELD(Carats)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(rowidtest::SGemV2, meta::DataAsset, meta::Base<rowidtest::SItem>())
	FRT_FIELD(Carats)
FRT_REFLECT_END()


namespace
{
using registry_test::FindRecord;
using registry_test::GetDiagnostics;


struct SRowIdTypes
{
	test::CScopedTestTypes Types {
		test::TypeDescOf<rowidtest::SItem>(), test::TypeDescOf<rowidtest::SSword>(),
		test::TypeDescOf<rowidtest::SAxe>(), test::TypeDescOf<rowidtest::SAmmoRow>(),
		test::TypeDescOf<rowidtest::SPerkRow>(), test::TypeDescOf<rowidtest::SShop>(),
		test::TypeDescOf<rowidtest::SLoadoutRow>(), test::TypeDescOf<rowidtest::SRifle>()
	};
	reflect::TypeId Item = test::CScopedTestTypes::Find<rowidtest::SItem>();
	reflect::TypeId Sword = test::CScopedTestTypes::Find<rowidtest::SSword>();
	reflect::TypeId Axe = test::CScopedTestTypes::Find<rowidtest::SAxe>();
	reflect::TypeId Ammo = test::CScopedTestTypes::Find<rowidtest::SAmmoRow>();
	reflect::TypeId Perk = test::CScopedTestTypes::Find<rowidtest::SPerkRow>();
	reflect::TypeId Shop = test::CScopedTestTypes::Find<rowidtest::SShop>();
	reflect::TypeId Loadout = test::CScopedTestTypes::Find<rowidtest::SLoadoutRow>();
	reflect::TypeId Rifle = test::CScopedTestTypes::Find<rowidtest::SRifle>();
};


constexpr FStringLiteral AmmoPath = "/Project/Data/Ammo.frt";

SRegistryDelta MakeMounts ()
{
	SRegistryDelta delta;
	delta.Mounts.push_back(SMountUpsert { "Engine", false, EngineMountId });
	delta.Mounts.push_back(SMountUpsert { "Project", false, ProjectMountId });
	return delta;
}


// A row: its key, and its pin when it carries one (else its id is MakeRowId(key)); Renamed: the id of the key it had
// (a CSV row renamed through SubAssets.Renamed: its old key's id, no pin flag).
struct SRow
{
	FStringView Key;
	uint64 Pin = 0u;
	FStringView RenamedFrom;
};


// A table of rows of RowType (a Damage tag for RowId.AmmoRow's), with the aliases its rows imply (AppendRenamedSubAliases,
// as every producer does).
SRecordUpsert MakeTable (FStringView Path, reflect::TypeId RowType, std::initializer_list<SRow> Rows)
{
	SRecordUpsert table = query_test::MakeRecord(Path, reflect::core_types::Get().DataTable, "Document");
	table.Flags = ERecordFlags::Primary;
	for (const SRow& row : Rows)
	{
		SSubEntryDecl sub;
		sub.Label = FString(row.Key);
		sub.SubId = row.Pin != 0u ? row.Pin
			: !row.RenamedFrom.IsEmpty() ? MakeRowId(row.RenamedFrom)
			: MakeRowId(row.Key);
		sub.Type = RowType;
		sub.Flags = row.Pin != 0u ? ERecordFlags::PinnedId : ERecordFlags::None;
		if (RowType == test::CScopedTestTypes::Find<rowidtest::SAmmoRow>())
		{
			sub.Tags = { query_test::Int("Damage", 10) };
		}
		table.SubEntries.push_back(std::move(sub));
	}
	AppendRenamedSubAliases(table.Guid, table.SubEntries, table.Aliases);
	return table;
}

void AddRecord (SRegistryDelta& Delta, SRecordUpsert&& Record)
{
	Delta.FileUpserts.push_back(query_test::MakeFile(Record.FileMountPath, 100u));
	Delta.RecordUpserts.push_back(std::move(Record));
}

SGuid GuidOf (FStringView Path)
{
	return MakeProvisionalGuid(Path);
}

// A typed reference by id, as the gatherer declares one: Declared, Row for a row, Hard unless soft.
SEdgeDecl IdEdge (
	FStringView TargetPath,
	uint64 Sub,
	reflect::TypeId Expected,
	FStringView FieldPath,
	EDepFlags Extra = EDepFlags {})
{
	SEdgeDecl edge;
	edge.Target = SAssetId { GuidOf(TargetPath), Sub };
	edge.TargetPath = FString(TargetPath);
	edge.Flags = EDepFlags::Declared | Extra;
	edge.FieldPath = FString(FieldPath);
	edge.ExpectedType = Expected;
	return edge;
}

SEdgeDecl NameEdge (FStringView Name, reflect::TypeId Expected, FStringView FieldPath = "Ammo")
{
	SEdgeDecl edge;
	edge.TargetName = FString(Name);
	edge.Flags = EDepFlags::Declared | EDepFlags::Row;
	edge.FieldPath = FString(FieldPath);
	edge.ExpectedType = Expected;
	return edge;
}

// A data asset of Type at Path with Edges.
SRecordUpsert MakeAsset (FStringView Path, reflect::TypeId Type, std::vector<SEdgeDecl> Edges = {})
{
	SRecordUpsert record = query_test::MakeRecord(Path, Type, "Document");
	record.Edges = std::move(Edges);
	return record;
}

// The row the record's one dependency through FieldPath resolves to ("<file>#<key>"), its file, or "<unresolved>".
FString ResolvedPath (const CRegistryView& View, FStringView Path, FStringView FieldPath = "Ammo")
{
	FString found("<none>");
	View.ForEachDependency(FindRecord(View, Path), EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
	{
		if (Edge.FieldPath == FieldPath)
		{
			SAssetData data;
			found = HasAnyFlags(Edge.Flags, EDepFlags::Unresolved) || !View.GetRecord(Edge.To, data)
				? FString("<unresolved>")
				: data.MountPath;
		}
	});
	return found;
}

std::vector<SDiagnostic> ProblemsAt (const CRegistryView& View, FStringView Path, uint32 Code)
{
	return GetDiagnostics(View, FindRecord(View, Path), Code);
}

FString Describe (const std::vector<SDiagnostic>& Problems)
{
	FString text;
	for (const SDiagnostic& problem : Problems)
	{
		text += FString::Format(
			"\n  [{}] {} {}: {}", FormatDiagnosticCode(problem.Code), problem.Subject, problem.FieldPath,
			problem.Message);
	}
	return text;
}
}


// ---------------- Pinned rows in the alias index ----------------

TEST(RowIdentityTest, AppendRenamedSubAliasesAddsPinnedAndRenamedRowsAndNothingForARowWhoseIdIsItsKeys)
{
	// A row's label is its key, whose id is MakeRowId(key) ("row:" + key), never MakeSubId(key): a derived row adds no
	// alias; a pinned row and a CSV row renamed through SubAssets.Renamed each add their current key's id; a renamed
	// imported sub-asset still adds its new label's MakeSubId.
	const SGuid guid = GuidOf(AmmoPath);
	std::vector<SSubEntryDecl> subs;
	subs.push_back(SSubEntryDecl { "Pistol9", MakeRowId("Pistol9"), reflect::InvalidTypeId, ERecordFlags::None, {} });
	subs.push_back(
		SSubEntryDecl { "Rifle556", MakeRowId("Rifle"), reflect::InvalidTypeId, ERecordFlags::PinnedId, {} });
	subs.push_back(SSubEntryDecl { "Gold", MakeRowId("GoldPile"), reflect::InvalidTypeId, ERecordFlags::None, {} });
	subs.push_back(
		SSubEntryDecl { "mesh:Torso", MakeSubId("mesh:Body"), reflect::InvalidTypeId, ERecordFlags::None, {} });
	subs.push_back(SSubEntryDecl { "mesh:Arm", MakeSubId("mesh:Arm"), reflect::InvalidTypeId, ERecordFlags::None, {} });
	std::vector<SAssetId> aliases;
	AppendRenamedSubAliases(guid, subs, aliases);
	const std::vector<SAssetId> expected = {
		SAssetId { guid, MakeRowId("Rifle556") },
		SAssetId { guid, MakeRowId("Gold") },
		SAssetId { guid, MakeSubId("mesh:Torso") }
	};
	EXPECT_EQ(aliases, expected);
	EXPECT_EQ(MakeLabelSubId("Rifle556"), MakeRowId("Rifle556"));
	EXPECT_EQ(MakeLabelSubId("mesh:Torso"), MakeSubId("mesh:Torso"));
}

TEST(RowIdentityTest, APinnedRowResolvesByItsOldKeyAndItsNewKeyInEitherCommitOrderAndTheRedirectIsFlagged)
{
	// Rifle was renamed Rifle556 with a pin (its old key's id). Referrers that still say `row: Rifle` hash to the pin and
	// resolve canonically; one written with the new key alone resolves through the alias index (REF006, is:redirected);
	// a name target by the old key follows the pin (REF006), by the new key it is direct. A CSV row renamed through
	// SubAssets.Renamed resolves by its new key the same way. Either commit order gives the same answers.
	const SRowIdTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	for (const bool bTableFirst : { true, false })
	{
		CRegistryStore store;
		store.Commit(MakeMounts());
		SRegistryDelta table;
		AddRecord(
			table,
			MakeTable(
				AmmoPath, types.Ammo,
				{ { "Pistol9" }, { "Rifle556", MakeRowId("Rifle") }, { "Gold", 0u, "GoldPile" } }));
		SRegistryDelta referrers;
		AddRecord(
			referrers,
			MakeAsset(
				"/Project/Old.frt", types.Rifle,
				{ IdEdge(AmmoPath, MakeRowId("Rifle"), types.Ammo, "Ammo", EDepFlags::Row) }));
		AddRecord(
			referrers,
			MakeAsset(
				"/Project/New.frt", types.Rifle,
				{ IdEdge(AmmoPath, MakeRowId("Rifle556"), types.Ammo, "Ammo", EDepFlags::Row) }));
		AddRecord(
			referrers,
			MakeAsset(
				"/Project/Csv.frt", types.Rifle,
				{ IdEdge(AmmoPath, MakeRowId("Gold"), types.Ammo, "Ammo", EDepFlags::Row) }));
		AddRecord(
			referrers,
			MakeAsset("/Project/ByOldName.frt", types.Rifle, { NameEdge("DataTable:Ammo#Rifle", types.Ammo) }));
		AddRecord(
			referrers,
			MakeAsset("/Project/ByNewName.frt", types.Rifle, { NameEdge("DataTable:Ammo#Rifle556", types.Ammo) }));
		store.Commit(bTableFirst ? std::move(table) : std::move(referrers));
		store.Commit(bTableFirst ? std::move(referrers) : std::move(table));
		const CRegistryView& view = store.Live();
		SCOPED_TRACE(bTableFirst ? "table first" : "referrers first");

		EXPECT_EQ(ResolvedPath(view, "/Project/Old.frt"), "/Project/Data/Ammo.frt#Rifle556");
		EXPECT_EQ(ResolvedPath(view, "/Project/New.frt"), "/Project/Data/Ammo.frt#Rifle556");
		EXPECT_EQ(ResolvedPath(view, "/Project/Csv.frt"), "/Project/Data/Ammo.frt#Gold");
		EXPECT_EQ(ResolvedPath(view, "/Project/ByOldName.frt"), "/Project/Data/Ammo.frt#Rifle556");
		EXPECT_EQ(ResolvedPath(view, "/Project/ByNewName.frt"), "/Project/Data/Ammo.frt#Rifle556");

		EXPECT_TRUE(ProblemsAt(view, "/Project/Old.frt", Ref006).empty()) << "the old key's id is the pin: canonical";
		const std::vector<SDiagnostic> pinned = ProblemsAt(view, "/Project/New.frt", Ref006);
		ASSERT_EQ(pinned.size(), 1u);
		EXPECT_EQ(pinned[0].Severity, ESeverity::Info);
		EXPECT_EQ(pinned[0].FieldPath, "Ammo");
		EXPECT_TRUE(pinned[0].Message.View().Contains("$id pin")) << pinned[0].Message.CStr();
		EXPECT_TRUE(pinned[0].Message.View().Contains("Ammo.frt#Rifle556")) << pinned[0].Message.CStr();
		const std::vector<SDiagnostic> renamed = ProblemsAt(view, "/Project/Csv.frt", Ref006);
		ASSERT_EQ(renamed.size(), 1u);
		EXPECT_TRUE(renamed[0].Message.View().Contains("SubAssets.Renamed")) << renamed[0].Message.CStr();
		ASSERT_EQ(ProblemsAt(view, "/Project/ByOldName.frt", Ref006).size(), 1u);
		EXPECT_TRUE(ProblemsAt(view, "/Project/ByNewName.frt", Ref006).empty());
		EXPECT_EQ(
			query_test::Query(view, "is:redirected"),
			query_test::List({ "/Project/ByOldName.frt", "/Project/Csv.frt", "/Project/New.frt" }));
		// A query's row literal follows the pin by the old key as the name targets do.
		const std::vector<FString> byNewKeyRefs = query_test::Query(view, "ref:DataTable:Ammo#Rifle556");
		EXPECT_FALSE(byNewKeyRefs.empty());
		EXPECT_EQ(query_test::Query(view, "ref:DataTable:Ammo#Rifle"), byNewKeyRefs)
			<< "the key before the rename names the pinned row";

		// CRegistryView::Find through the alias index, flagged.
		bool bRedirected = false;
		const std::optional<SRecordId> byNewKey =
			view.Find(SAssetId { GuidOf(AmmoPath), MakeRowId("Rifle556") }, &bRedirected);
		ASSERT_TRUE(byNewKey.has_value());
		EXPECT_TRUE(bRedirected);
		EXPECT_EQ(view.FindRow(FindRecord(view, AmmoPath), FStringView("Rifle556")), byNewKey);
		EXPECT_FALSE(
			view.Find(SAssetId { GuidOf(AmmoPath), MakeRowId("Pistol9") }, &bRedirected).has_value() && bRedirected)
			<< "a derived row is found canonically";
		EXPECT_TRUE(ProblemsAt(view, AmmoPath, Ref002).empty());
	}
}

// The alias index keys a pinned row's alias (an id with a SubId) by GUID and SubId (HashAliasKey), so looking up one id of
// a table with many pinned rows probes for that id alone: the GUID's own key holds only whole-GUID aliases ({B, 0}). Every
// pinned row still resolves by its current key's id, and a consolidated GUID still resolves any id below it.
TEST(RowIdentityTest, APinnedRowsAliasIsKeyedByItsIdSoALookupDoesNotWalkTheTablesOtherPins)
{
	const SRowIdTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	CRegistryStore store;
	store.Commit(MakeMounts());
	constexpr uint32 Pins = 200u;
	std::vector<FString> keys;
	for (uint32 i = 0u; i < Pins; ++i)
	{
		keys.push_back(FString::Format("Renamed_{}", i));
	}
	SRecordUpsert table = MakeTable(AmmoPath, types.Ammo, {});
	for (uint32 i = 0u; i < Pins; ++i)
	{
		table.SubEntries.push_back(SSubEntryDecl {
			keys[i],
			MakeRowId(FString::Format("Old_{}", i).View()),
			types.Ammo,
			ERecordFlags::PinnedId,
			{ query_test::Int("Damage", 10) }
		});
	}
	table.Aliases.clear();
	AppendRenamedSubAliases(table.Guid, table.SubEntries, table.Aliases);
	ASSERT_EQ(table.Aliases.size(), Pins);
	const SGuid consolidated = MakeProvisionalGuid("/Project/Data/ConsolidatedIntoAmmo.frt");
	table.Aliases.push_back(SAssetId { consolidated, 0u });
	SRegistryDelta delta;
	AddRecord(delta, std::move(table));
	store.Commit(std::move(delta));
	const CRegistryView& view = store.Live();
	const SRegistryTables& tables = GetTables(view);

	uint32 underGuid = 0u;
	tables.Indices.Aliases.ForEach(HashGuid(GuidOf(AmmoPath)), [&] (uint32 Index)
	{
		underGuid += tables.AliasEntries[Index].Id.Guid == GuidOf(AmmoPath) ? 1u : 0u;
		return true;
	});
	EXPECT_EQ(underGuid, 0u) << "no pinned row's alias under the GUID's own key";
	for (uint32 i = 0u; i < Pins; ++i)
	{
		bool bRedirected = false;
		const std::optional<SRecordId> found =
			view.Find(SAssetId { GuidOf(AmmoPath), MakeRowId(keys[i].View()) }, &bRedirected);
		ASSERT_TRUE(found.has_value()) << i;
		EXPECT_TRUE(bRedirected) << i;
		EXPECT_EQ(view.FindRow(FindRecord(view, AmmoPath), keys[i].View()), found) << i;
	}
	bool bRedirected = false;
	const std::optional<SRecordId> throughConsolidated =
		view.Find(SAssetId { consolidated, MakeRowId("Old_7") }, &bRedirected);
	ASSERT_TRUE(throughConsolidated.has_value());
	EXPECT_EQ(throughConsolidated, view.FindRow(FindRecord(view, AmmoPath), FStringView("Renamed_7")));
}

TEST(RowIdentityTest, TheValidatorsLookupsAnswerFromTheViewsIndicesThroughPinsAndAliases)
{
	// SValidateLookup over the view (validation::MakeViewLookup): FindPrimary is the Alias:Name index; FindRow finds a row
	// by key, by its old key through the pin, by its RowId and by its current key's id through the alias index; GetTag
	// reads a row's tag found the same way.
	const SRowIdTypes types;
	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta delta;
	AddRecord(delta, MakeTable(AmmoPath, types.Ammo, { { "Pistol9" }, { "Rifle556", MakeRowId("Rifle") } }));
	store.Commit(std::move(delta));
	const CRegistryView& view = store.Live();
	const reflect::SValidateLookup lookup = validation::MakeViewLookup(view);
	const SAssetId64 table = MakeAssetId64(SAssetId { GuidOf(AmmoPath), 0u });

	SAssetId64 found;
	ASSERT_TRUE(lookup.FindPrimary(lookup.Context, "datatable", "AMMO", &found));
	EXPECT_EQ(found, table);
	EXPECT_FALSE(lookup.FindPrimary(lookup.Context, "DataTable", "Missing", &found));
	uint64 row = 0u;
	ASSERT_TRUE(lookup.FindRow(lookup.Context, table, "Pistol9", 0u, &row));
	EXPECT_EQ(row, MakeRowId("Pistol9"));
	ASSERT_TRUE(lookup.FindRow(lookup.Context, table, "Rifle556", 0u, &row));
	EXPECT_EQ(row, MakeRowId("Rifle"));
	ASSERT_TRUE(lookup.FindRow(lookup.Context, table, "Rifle", 0u, &row))
		<< "the key before the rename, through the pin";
	EXPECT_EQ(row, MakeRowId("Rifle"));
	ASSERT_TRUE(lookup.FindRow(lookup.Context, table, FStringView(), MakeRowId("Rifle556"), &row))
		<< "the current key's id: the alias index";
	EXPECT_EQ(row, MakeRowId("Rifle"));
	EXPECT_FALSE(lookup.FindRow(lookup.Context, table, "Shotgun", 0u, &row));
	reflect::SComputedValue value;
	ASSERT_TRUE(lookup.GetTag(lookup.Context, table, MakeRowId("Rifle556"), "Damage", &value));
	EXPECT_EQ(static_cast<int64>(value.Bits), 10);
	EXPECT_FALSE(lookup.GetTag(lookup.Context, table, MakeRowId("Shotgun"), "Damage", &value));
}

// The references the registry resolves through a retired id (REF006) lead a validator's lookup to the same record and entry,
// though all it has of an asset is the 64 bits of its id; and a sub-asset is found by its id, renamed or not, as by the id
// its label has now.
TEST(RowIdentityTest, TheValidatorsLookupsFollowRetiredIdsAndFindASubAssetByItsId)
{
	const SRowIdTypes types;
	constexpr FStringView heroPath = "/Project/Data/Hero.gltf";
	const SGuid consolidated = GuidOf("/Project/Data/OldAmmo.frt");   // a whole GUID the table's meta lists
	const SGuid retired = GuidOf("/Project/Data/OlderAmmo.frt");      // one that only a line of the id ledger knows
	const SGuid retiredHero = GuidOf("/Project/Data/OldHero.gltf");
	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta delta;
	SRecordUpsert table = MakeTable(AmmoPath, types.Ammo, { { "Pistol9" }, { "Rifle556", MakeRowId("Rifle") } });
	table.Aliases.push_back(SAssetId { consolidated, 0u });
	AddRecord(delta, std::move(table));
	SRecordUpsert hero = query_test::MakeRecord(heroPath, reflect::core_types::Get().Model, "Model.Gltf");
	hero.SubEntries = {
		SSubEntryDecl {
			"mesh:Body",
			MakeSubId("mesh:Torso"),
			reflect::core_types::Get().Mesh,
			ERecordFlags::None,
			{ query_test::Int("VertexCount", 7) }
		},
		SSubEntryDecl {
			"mesh:Head",
			MakeSubId("mesh:Head"),
			reflect::core_types::Get().Mesh,
			ERecordFlags::None,
			{ query_test::Int("VertexCount", 9) }
		}
	};
	AppendRenamedSubAliases(hero.Guid, hero.SubEntries, hero.Aliases);
	hero.Aliases.push_back(SAssetId { retiredHero, 0u });
	AddRecord(delta, std::move(hero));
	delta.IdLedgers.push_back(SIdLedgerSet {
		"Project",
		{
			SIdLedgerAlias {
				SAssetId { retired, MakeRowId("Musket") },
				SAssetId { GuidOf(AmmoPath), MakeRowId("Pistol9") }
			},
			SIdLedgerAlias {
				SAssetId { GuidOf(AmmoPath), MakeRowId("Pistol") },
				SAssetId { GuidOf(AmmoPath), MakeRowId("Pistol9") }
			}
		}
	});
	store.Commit(std::move(delta));
	const CRegistryView& view = store.Live();
	const reflect::SValidateLookup lookup = validation::MakeViewLookup(view);
	const auto rowOf = [&] (const SGuid& Table, FStringView Key, uint64 RowId) -> uint64
	{
		uint64 row = 0u;
		return lookup.FindRow(lookup.Context, MakeAssetId64(SAssetId { Table, 0u }), Key, RowId, &row) ? row : 0u;
	};
	const auto tagOf = [&] (const SAssetId& Asset, uint64 RowId, FStringView Key) -> int64
	{
		reflect::SComputedValue value;
		return lookup.GetTag(lookup.Context, MakeAssetId64(Asset), RowId, Key, &value)
			? static_cast<int64>(value.Bits)
			: -1;
	};
	const uint64 rifle = MakeRowId("Rifle");
	const uint64 pistol = MakeRowId("Pistol9");

	EXPECT_EQ(rowOf(consolidated, FStringView(), pistol), pistol);
	EXPECT_EQ(rowOf(consolidated, FStringView(), rifle), rifle);
	EXPECT_EQ(rowOf(consolidated, "Pistol9", 0u), pistol);
	EXPECT_EQ(rowOf(consolidated, FStringView(), MakeRowId("Shotgun")), 0u);
	EXPECT_EQ(rowOf(retired, FStringView(), MakeRowId("Musket")), pistol) << "by the ledger's line of that very id";
	EXPECT_EQ(rowOf(retired, FStringView(), pistol), 0u) << "the ledger says nothing of the GUID's other rows";
	EXPECT_EQ(rowOf(GuidOf("/Project/Data/Never.frt"), FStringView(), pistol), 0u);
	EXPECT_EQ(rowOf(GuidOf(AmmoPath), FStringView(), MakeRowId("Pistol")), pistol)
		<< "a line of the ledger for a row of the table itself";
	EXPECT_EQ(rowOf(GuidOf(AmmoPath), "Pistol", 0u), 0u)
		<< "the ledger keeps ids: a reference by the key alone dangles";
	EXPECT_FALSE(view.FindPrimaryText("DataTable:Ammo#Pistol").has_value()) << "and so says the registry";
	EXPECT_EQ(tagOf(SAssetId { consolidated, 0u }, pistol, "Damage"), 10);
	EXPECT_EQ(tagOf(SAssetId { retired, 0u }, MakeRowId("Musket"), "Damage"), 10);

	const SGuid heroGuid = GuidOf(heroPath);
	EXPECT_EQ(rowOf(heroGuid, FStringView(), MakeSubId("mesh:Head")), MakeSubId("mesh:Head"));
	EXPECT_EQ(rowOf(heroGuid, FStringView(), MakeSubId("mesh:Torso")), MakeSubId("mesh:Torso"))
		<< "the renamed one, by its own id";
	EXPECT_EQ(rowOf(heroGuid, FStringView(), MakeSubId("mesh:Body")), MakeSubId("mesh:Torso"))
		<< "and by the id of its label";
	EXPECT_EQ(rowOf(heroGuid, FStringView(), MakeSubId("mesh:Tail")), 0u);
	EXPECT_EQ(tagOf(SAssetId { heroGuid, MakeSubId("mesh:Head") }, 0u, "VertexCount"), 9);
	EXPECT_EQ(tagOf(SAssetId { heroGuid, MakeSubId("mesh:Body") }, 0u, "VertexCount"), 7)
		<< "a sub-asset's whole id, by its label's";
	EXPECT_EQ(tagOf(SAssetId { retiredHero, MakeSubId("mesh:Head") }, 0u, "VertexCount"), 9)
		<< "under the consolidated GUID";
	EXPECT_EQ(tagOf(SAssetId { retiredHero, MakeSubId("mesh:Torso") }, 0u, "VertexCount"), 7);
	EXPECT_EQ(tagOf(SAssetId { retiredHero, MakeSubId("mesh:Body") }, 0u, "VertexCount"), -1)
		<< "the label is newer than the GUID's end";
	EXPECT_FALSE(view.Find(SAssetId { retiredHero, MakeSubId("mesh:Body") }).has_value())
		<< "and the registry finds nothing by it either";
	EXPECT_EQ(tagOf(SAssetId { retiredHero, MakeSubId("mesh:Tail") }, 0u, "VertexCount"), -1);
}


// ---------------- REF002 ----------------

TEST(RowIdentityTest, AReferenceToARowItsTableLostIsRef002NamingTheKeyThatAppearedAndThePinFixItMakesItResolve)
{
	// A hand rename in a text editor: Rifle becomes Rifle556 without a pin. Its referrers (by id and by name) are REF002,
	// a warning that asks "did Rifle become Rifle556?" and carries the pin fix-it as data (FindRowPinFix); is:broken-ref
	// lists them. A reference to an id the table never had names no candidate. The pin makes every one resolve again.
	const SRowIdTypes types;
	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta delta;
	AddRecord(delta, MakeTable(AmmoPath, types.Ammo, { { "Pistol9" }, { "Rifle" } }));
	AddRecord(
		delta,
		MakeAsset(
			"/Project/ById.frt", types.Rifle,
			{ IdEdge(AmmoPath, MakeRowId("Rifle"), types.Ammo, "Ammo", EDepFlags::Row) }));
	AddRecord(delta, MakeAsset("/Project/ByName.frt", types.Rifle, { NameEdge("DataTable:Ammo#Rifle", types.Ammo) }));
	AddRecord(
		delta,
		MakeAsset(
			"/Project/Ghost.frt", types.Rifle,
			{ IdEdge(AmmoPath, MakeRowId("Ghost"), types.Ammo, "Ammo", EDepFlags::Row) }));
	store.Commit(std::move(delta));
	EXPECT_TRUE(ProblemsAt(store.Live(), "/Project/ById.frt", Ref002).empty());
	EXPECT_EQ(ProblemsAt(store.Live(), "/Project/Ghost.frt", Ref002).size(), 1u) << "a row the table never had";

	SRegistryDelta rename;
	AddRecord(rename, MakeTable(AmmoPath, types.Ammo, { { "Pistol9" }, { "Rifle556" } }));
	store.Commit(std::move(rename));
	const CRegistryView& view = store.Live();
	for (const FStringView path : { FStringView("/Project/ById.frt"), FStringView("/Project/ByName.frt") })
	{
		const std::vector<SDiagnostic> dangling = ProblemsAt(view, path, Ref002);
		ASSERT_EQ(dangling.size(), 1u) << path.ToStdString() << Describe(dangling).CStr();
		EXPECT_EQ(dangling[0].Severity, ESeverity::Warning);
		EXPECT_EQ(dangling[0].FieldPath, "Ammo");
		EXPECT_TRUE(dangling[0].Message.View().Contains("did 'Rifle' become 'Rifle556'?"))
			<< dangling[0].Message.CStr();
		const std::optional<SRowPinFix> fix = FindRowPinFix(view, dangling[0]);
		ASSERT_TRUE(fix.has_value()) << dangling[0].Message.CStr();
		EXPECT_EQ(fix->Table, "/Project/Data/Ammo.frt");
		EXPECT_EQ(fix->Row, "Rifle556");
		EXPECT_EQ(fix->Pin, MakeRowId("Rifle"));
	}
	const std::vector<SDiagnostic> ghost = ProblemsAt(view, "/Project/Ghost.frt", Ref002);
	ASSERT_EQ(ghost.size(), 1u);
	EXPECT_FALSE(ghost[0].Message.View().Contains("did")) << ghost[0].Message.CStr();
	EXPECT_FALSE(FindRowPinFix(view, ghost[0]).has_value());
	EXPECT_EQ(
		query_test::Query(view, "is:broken-ref"),
		query_test::List({ "/Project/ById.frt", "/Project/ByName.frt", "/Project/Ghost.frt" }));
	EXPECT_EQ(view.GetRowReferrerCount(FindRecord(view, AmmoPath), MakeRowId("Rifle")), 1u)
		<< "the vanished id keeps its referrer count";

	// The fix-it: Rifle556 takes Rifle's id as its pin.
	SRegistryDelta pin;
	AddRecord(pin, MakeTable(AmmoPath, types.Ammo, { { "Pistol9" }, { "Rifle556", MakeRowId("Rifle") } }));
	store.Commit(std::move(pin));
	EXPECT_TRUE(ProblemsAt(store.Live(), "/Project/ById.frt", Ref002).empty());
	EXPECT_TRUE(ProblemsAt(store.Live(), "/Project/ByName.frt", Ref002).empty());
	EXPECT_EQ(ResolvedPath(store.Live(), "/Project/ById.frt"), "/Project/Data/Ammo.frt#Rifle556");
	EXPECT_EQ(ResolvedPath(store.Live(), "/Project/ByName.frt"), "/Project/Data/Ammo.frt#Rifle556");
	EXPECT_EQ(query_test::Query(store.Live(), "is:broken-ref"), query_test::List({ "/Project/Ghost.frt" }));
	const std::vector<SDiagnostic> stale = ProblemsAt(store.Live(), "/Project/Ghost.frt", Ref002);
	ASSERT_EQ(stale.size(), 1u);
	EXPECT_FALSE(FindRowPinFix(store.Live(), stale[0]).has_value());
}

TEST(RowIdentityTest, ANameReferenceThatLeadsNowhereIsJudgedAgainAsTheRowsOfItsTableChange)
{
	// "DataTable:Ammo#Ghost" leads nowhere all along, and what is wrong with it changes: no table of that name is no REF002 of
	// a row's, a table without the row is, and the pin that a key which appeared as Ghost went could take is offered while
	// that key is there. A store that adopts the image has the same problems, but for what only this process saw go.
	const SRowIdTypes types;
	CRegistryStore store;
	SRegistryDelta first = MakeMounts();
	AddRecord(first, MakeAsset("/Project/ByName.frt", types.Rifle, { NameEdge("DataTable:Ammo#Ghost", types.Ammo) }));
	store.Commit(std::move(first));
	const auto commitTable = [&] (std::initializer_list<SRow> Rows)
	{
		SRegistryDelta delta;
		AddRecord(delta, MakeTable(AmmoPath, types.Ammo, Rows));
		store.Commit(std::move(delta));
	};
	const auto dangling = [&]
	{
		CRegistryStore adopted;
		adopted.AdoptImage(store.Live().ExportImage({}), 1u);
		const std::vector<SDiagnostic> problems = ProblemsAt(store.Live(), "/Project/ByName.frt", Ref002);
		EXPECT_EQ(problems.size(), ProblemsAt(adopted.Live(), "/Project/ByName.frt", Ref002).size())
			<< Describe(problems).CStr();
		return problems;
	};
	EXPECT_EQ(dangling().size(), 0u) << "no table";
	commitTable({ { "Rifle" } });
	EXPECT_EQ(dangling().size(), 1u) << "a table without the row";
	commitTable({ { "Rifle" }, { "Ghost" } });
	EXPECT_EQ(dangling().size(), 0u);
	commitTable({ { "Rifle" }, { "Spectre" } });
	std::vector<SDiagnostic> problems = dangling();
	ASSERT_EQ(problems.size(), 1u);
	EXPECT_TRUE(FindRowPinFix(store.Live(), problems[0]).has_value()) << problems[0].Message.CStr();
	commitTable({ { "Rifle" } });
	problems = dangling();
	ASSERT_EQ(problems.size(), 1u);
	EXPECT_FALSE(problems[0].Message.View().Contains("Spectre")) << problems[0].Message.CStr();
	SRegistryDelta removal;
	removal.FileRemoves = { FString(AmmoPath) };
	store.Commit(std::move(removal));
	EXPECT_EQ(dangling().size(), 0u) << "no table again";
}

TEST(RowIdentityTest, AReferenceByPathIntoACopyWithItsOriginalsGuidIsCheckedAgainstTheCopysOwnRows)
{
	// A copied table has its original's GUID until it is given its own, so the ids of their rows are the same ones. A path names
	// the copy, and what it finds there is the copy's: its row, the type of its row, and no row once the copy lost it.
	const SRowIdTypes types;
	constexpr FStringLiteral copyPath = "/Project/Data/Copy.frt";   // Ammo.frt is the one that answers for the GUID
	const auto makeCopy = [&] (const SGuid& Guid, reflect::TypeId RowType, std::initializer_list<SRow> Rows)
	{
		SRecordUpsert table = MakeTable(copyPath, RowType, Rows);
		table.Guid = Guid;
		table.Aliases.clear();
		AppendRenamedSubAliases(table.Guid, table.SubEntries, table.Aliases);
		return table;
	};
	const SGuid shared = GuidOf(AmmoPath);
	CRegistryStore store;
	const auto commitCopy = [&] (SRecordUpsert&& Table)
	{
		SRegistryDelta delta;
		AddRecord(delta, std::move(Table));
		store.Commit(std::move(delta));
	};
	const auto problems = [&]
	{
		return FString::Format(
			"{} of REF002, {} of REF003", ProblemsAt(store.Live(), "/Project/ByPath.frt", Ref002).size(),
			ProblemsAt(store.Live(), "/Project/ByPath.frt", Ref003).size());
	};
	SRegistryDelta first = MakeMounts();
	AddRecord(first, MakeTable(AmmoPath, types.Ammo, { { "Gold", 0u, "Tin" } }));
	AddRecord(first, makeCopy(shared, types.Ammo, { { "Gold" }, { "Tin" } }));
	SEdgeDecl edge = registry_test::MakePathEdge("/Project/Data/Copy.frt#Tin");
	edge.Flags = EDepFlags::Declared | EDepFlags::Row;
	edge.FieldPath = "Ammo";
	edge.ExpectedType = types.Ammo;
	AddRecord(first, MakeAsset("/Project/ByPath.frt", types.Rifle, { edge }));
	store.Commit(std::move(first));
	EXPECT_EQ(problems(), "0 of REF002, 0 of REF003") << "the copy has the row";
	commitCopy(makeCopy(shared, types.Perk, { { "Gold" }, { "Tin" } }));
	EXPECT_EQ(problems(), "0 of REF002, 1 of REF003") << "of another type now";
	commitCopy(makeCopy(shared, types.Ammo, { { "Gold" } }));
	EXPECT_EQ(problems(), "1 of REF002, 0 of REF003")
		<< "the original's row Gold has Tin's id, and is none of the copy's";
	commitCopy(makeCopy(shared, types.Ammo, { { "Gold" }, { "Tin" } }));
	commitCopy(makeCopy(GuidOf(copyPath), types.Ammo, { { "Gold" }, { "Tin" } }));
	EXPECT_EQ(problems(), "0 of REF002, 0 of REF003") << "a GUID of its own";
	commitCopy(makeCopy(shared, types.Ammo, { { "Gold" }, { "Tin" } }));
	EXPECT_EQ(problems(), "0 of REF002, 0 of REF003") << "and the original's again";

	// By the GUID it is the original that is asked: the id of its key Gold leads to its row, whatever row of the copy has that id.
	SRegistryDelta byId;
	AddRecord(
		byId,
		MakeAsset(
			"/Project/ById.frt", types.Rifle,
			{ IdEdge(AmmoPath, MakeRowId("Gold"), types.Ammo, "Ammo", EDepFlags::Row) }));
	store.Commit(std::move(byId));
	EXPECT_EQ(ResolvedPath(store.Live(), "/Project/ById.frt"), "/Project/Data/Ammo.frt#Gold");
	const reflect::SValidateLookup lookup = validation::MakeViewLookup(store.Live());
	uint64 row = 0u;
	ASSERT_TRUE(
		lookup.FindRow(lookup.Context, MakeAssetId64(SAssetId { shared, 0u }), FStringView(), MakeRowId("Gold"), &row))
		<< "the validators' answer is the same";
	EXPECT_EQ(row, MakeRowId("Tin"));
}


// ---------------- The id ledger in the alias index ----------------

TEST(RowIdentityTest, ALedgersRetiredIdsResolveInEitherOrderAndAfterACompactionAndAVanishedIdItHoldsIsRef002)
{
	// The ledger (SRegistryDelta::IdLedgers): {B} consolidated into A resolves to A even though A's meta no longer lists
	// B; a row's pin the ledger holds as a Canonical id that vanished (the pin removed by hand) is REF002 on the table with
	// no referrer, naming the row the entry's Retired id names; an empty set drops the ledger again.
	const SRowIdTypes types;
	const SGuid retired = GuidOf("/Project/Gone/B.frt");
	const SAssetId pin { GuidOf(AmmoPath), MakeRowId("Rifle") };
	SIdLedgerSet ledger {
		"Project",
		{
			SIdLedgerAlias { SAssetId { retired, 0u }, SAssetId { GuidOf("/Project/A.frt"), 0u } },
			SIdLedgerAlias { SAssetId { GuidOf(AmmoPath), MakeRowId("Rifle556") }, pin }
		}
	};
	for (const bool bLedgerFirst : { true, false })
	{
		SCOPED_TRACE(bLedgerFirst ? "ledger first" : "records first");
		CRegistryStore store;
		store.Commit(MakeMounts());
		SRegistryDelta ledgerDelta;
		ledgerDelta.IdLedgers.push_back(ledger);
		SRegistryDelta records;
		AddRecord(records, MakeAsset("/Project/A.frt", types.Sword));
		AddRecord(records, MakeTable(AmmoPath, types.Ammo, { { "Rifle556", MakeRowId("Rifle") } }));
		SEdgeDecl toB;
		toB.Target = SAssetId { retired, 0u };
		toB.Flags = EDepFlags::Declared;
		toB.FieldPath = "Gift";
		toB.ExpectedType = types.Item;
		AddRecord(records, MakeAsset("/Project/Shop.frt", types.Shop, { toB }));
		store.Commit(bLedgerFirst ? std::move(ledgerDelta) : std::move(records));
		store.Commit(bLedgerFirst ? std::move(records) : std::move(ledgerDelta));

		const CRegistryView& view = store.Live();
		bool bRedirected = false;
		const std::optional<SRecordId> a = view.Find(SAssetId { retired, 0u }, &bRedirected);
		ASSERT_TRUE(a.has_value());
		EXPECT_TRUE(bRedirected);
		EXPECT_EQ(*a, FindRecord(view, "/Project/A.frt"));
		EXPECT_EQ(ResolvedPath(view, "/Project/Shop.frt", "Gift"), "/Project/A.frt");
		const std::vector<SDiagnostic> notice = ProblemsAt(view, "/Project/Shop.frt", Ref006);
		ASSERT_EQ(notice.size(), 1u);
		EXPECT_TRUE(notice[0].Message.View().Contains("id ledger")) << notice[0].Message.CStr();
		EXPECT_TRUE(ProblemsAt(view, AmmoPath, Ref002).empty()) << "the pin is there";

		// A compaction rebuilds ALIASES from the records: the ledger's entries come back.
		store.CompactTables();
		EXPECT_EQ(store.Live().Find(SAssetId { retired, 0u }), FindRecord(store.Live(), "/Project/A.frt"));
	}

	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta delta;
	delta.IdLedgers.push_back(ledger);
	AddRecord(delta, MakeAsset("/Project/A.frt", types.Sword));
	AddRecord(delta, MakeTable(AmmoPath, types.Ammo, { { "Rifle556", MakeRowId("Rifle") } }));
	store.Commit(std::move(delta));
	// The pin removed by hand: Rifle556's id is its key's now, and the ledger's id names no row (no referrer at all).
	SRegistryDelta unpinned;
	AddRecord(unpinned, MakeTable(AmmoPath, types.Ammo, { { "Rifle556" } }));
	store.Commit(std::move(unpinned));
	const std::vector<SDiagnostic> lost = ProblemsAt(store.Live(), AmmoPath, Ref002);
	ASSERT_EQ(lost.size(), 1u) << Describe(lost).CStr();
	EXPECT_EQ(lost[0].Subject, "/Project/Data/Ammo.frt");
	EXPECT_EQ(lost[0].FieldPath, "Rows");
	EXPECT_TRUE(lost[0].Message.View().Contains("id ledger")) << lost[0].Message.CStr();
	const std::optional<SRowPinFix> fix = FindRowPinFix(store.Live(), lost[0]);
	ASSERT_TRUE(fix.has_value()) << lost[0].Message.CStr();
	EXPECT_EQ(fix->Row, "Rifle556");
	EXPECT_EQ(fix->Pin, MakeRowId("Rifle"));
	// A Pin entry maps the current key's id to the pin, not back: once the pin is gone its id does not resolve through the
	// ledger (the REF002 above, with the pin fix-it, is how it comes back), while a consolidated GUID does.
	EXPECT_FALSE(store.Live().Find(SAssetId { GuidOf(AmmoPath), MakeRowId("Rifle") }).has_value());
	EXPECT_EQ(store.Live().Find(SAssetId { retired, 0u }), FindRecord(store.Live(), "/Project/A.frt"));

	// No ledger: no problem, and the retired GUID resolves no more.
	SRegistryDelta off;
	off.IdLedgers.push_back(SIdLedgerSet { "Project", {} });
	store.Commit(std::move(off));
	EXPECT_TRUE(ProblemsAt(store.Live(), AmmoPath, Ref002).empty());
	EXPECT_FALSE(store.Live().Find(SAssetId { retired, 0u }).has_value());
}

TEST(RowIdentityTest, ALedgersRetiredIdWithTwoCanonicalIdsResolvesToTheLiveOneAndAPrunedAliasHandsItsIdToTheLedger)
{
	// §4.6's chain: B consolidated into A (B -> A), then A into C (C's meta lists A and B: B -> C appended). Whichever of
	// A and C is live, B resolves to it, in either commit order. While C's meta still lists B the ledger adds no second
	// alias index entry; pruning B from the meta hands B's id to the ledger's entry in the same commit.
	const SRowIdTypes types;
	const SGuid b = GuidOf("/Project/Gone/B.frt");
	const SGuid a = GuidOf("/Project/A.frt");
	const SGuid c = GuidOf("/Project/C.frt");
	const SIdLedgerSet ledger {
		"Project",
		{
			SIdLedgerAlias { SAssetId { b, 0u }, SAssetId { a, 0u } },
			SIdLedgerAlias { SAssetId { b, 0u }, SAssetId { c, 0u } },
			SIdLedgerAlias { SAssetId { a, 0u }, SAssetId { c, 0u } }
		}
	};
	for (const FStringView live : { FStringView("/Project/A.frt"), FStringView("/Project/C.frt") })
	{
		for (const bool bLedgerFirst : { true, false })
		{
			SCOPED_TRACE(FString::Format("{} live, {}", live, bLedgerFirst ? "ledger first" : "record first").CStr());
			CRegistryStore store;
			store.Commit(MakeMounts());
			SRegistryDelta ledgerDelta;
			ledgerDelta.IdLedgers.push_back(ledger);
			SRegistryDelta records;
			AddRecord(records, MakeAsset(live, types.Sword));
			store.Commit(bLedgerFirst ? std::move(ledgerDelta) : std::move(records));
			store.Commit(bLedgerFirst ? std::move(records) : std::move(ledgerDelta));
			bool bRedirected = false;
			const std::optional<SRecordId> found = store.Live().Find(SAssetId { b, 0u }, &bRedirected);
			ASSERT_TRUE(found.has_value());
			EXPECT_TRUE(bRedirected);
			EXPECT_EQ(*found, FindRecord(store.Live(), live));
		}
	}

	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta delta;
	delta.IdLedgers.push_back(ledger);
	SRecordUpsert withAliases = MakeAsset("/Project/C.frt", types.Sword);
	withAliases.Aliases = { SAssetId { a, 0u }, SAssetId { b, 0u } };
	AddRecord(delta, std::move(withAliases));
	SEdgeDecl toB;
	toB.Target = SAssetId { b, 0u };
	toB.Flags = EDepFlags::Declared;
	toB.FieldPath = "Gift";
	toB.ExpectedType = types.Item;
	AddRecord(delta, MakeAsset("/Project/Shop.frt", types.Shop, { toB }));
	store.Commit(std::move(delta));
	EXPECT_EQ(ResolvedPath(store.Live(), "/Project/Shop.frt", "Gift"), "/Project/C.frt");
	std::vector<SDiagnostic> notice = ProblemsAt(store.Live(), "/Project/Shop.frt", Ref006);
	ASSERT_EQ(notice.size(), 1u);
	EXPECT_TRUE(notice[0].Message.View().Contains("consolidated GUID"))
		<< notice[0].Message.CStr() << ": the meta's alias resolves it";

	SRegistryDelta pruned;
	pruned.RecordUpserts.push_back(MakeAsset("/Project/C.frt", types.Sword));
	store.Commit(std::move(pruned));
	EXPECT_EQ(ResolvedPath(store.Live(), "/Project/Shop.frt", "Gift"), "/Project/C.frt");
	EXPECT_EQ(store.Live().Find(SAssetId { a, 0u }), FindRecord(store.Live(), "/Project/C.frt"));
	// The reference leads to the same asset as before, by the ledger now. Seen failing with only targets that resolve anew looked at.
	notice = ProblemsAt(store.Live(), "/Project/Shop.frt", Ref006);
	ASSERT_EQ(notice.size(), 1u) << "still a redirect";
	EXPECT_TRUE(notice[0].Message.View().EndsWith("through the id ledger (Schemas/Ids.lock.yml)"))
		<< notice[0].Message.CStr();
}

TEST(RowIdentityTest, ALiveRedirectWinsOverTheLedgersEntriesAndTheirLastThatResolvesWinsInEveryOrderOfTheCommits)
{
	// Two ledgers hold more than one canonical id for a retired one: what a live record's own redirects say wins over them (Sword's
	// meta lists B, the row Coin has Silver's pin), and with none the greatest canonical id that resolves, the later line of a ledger:
	// whatever the order of the commits, after a compaction, and in a store that took the records from an image. The order of the
	// files is the other one each time (Rifle before Sword), so a rule that goes by it gives other answers. The table absorbed
	// another one, M: one entry gives M's Gold to the row Silver, one gives M's Silver to a row that never was, which leaves it to the
	// alias of the whole M; the references by those ids and what the rows count of them follow.
	const SRowIdTypes types;
	const auto guidOf = [] (uint32 Index)
	{
		return SGuid::Parse(FString::Format("5e0f000{}a1b24c3d8e4f5a6b7c8d9e01", Index)).value_or(SGuid {});
	};
	const SGuid table = guidOf(1u);
	const SGuid sword = guidOf(2u);
	const SGuid rifle = guidOf(3u);
	const SGuid lesser = guidOf(4u);
	const SGuid greater = guidOf(5u);
	const SGuid b = guidOf(6u);   // Sword's meta lists it
	const SGuid n = guidOf(7u);   // no meta lists it
	const SGuid m = guidOf(8u);   // the table's former twin, in the ledger alone
	const auto row = [&] (FStringView Key) { return SAssetId { table, MakeRowId(Key) }; };
	const SIdLedgerSet project {
		"Project",
		{
			SIdLedgerAlias { row("Coin"), row("Gold") },
			SIdLedgerAlias { row("Money"), row("Gold") },
			SIdLedgerAlias { SAssetId { b, 0u }, SAssetId { sword, 0u } },
			SIdLedgerAlias { SAssetId { n, 0u }, SAssetId { lesser, 0u } },
			SIdLedgerAlias { SAssetId { m, 0u }, SAssetId { table, 0u } }
		}
	};
	const SIdLedgerSet engine {
		"Engine",
		{
			SIdLedgerAlias { row("Coin"), row("Silver") },
			SIdLedgerAlias { SAssetId { b, 0u }, SAssetId { rifle, 0u } },
			SIdLedgerAlias { SAssetId { n, 0u }, SAssetId { greater, 0u } },
			SIdLedgerAlias { SAssetId { m, MakeRowId("Gold") }, row("Silver") },
			SIdLedgerAlias { SAssetId { m, MakeRowId("Silver") }, row("Lead") }
		}
	};
	const auto ledgerDelta = [] (const SIdLedgerSet& Ledger)
	{
		SRegistryDelta delta;
		delta.IdLedgers.push_back(Ledger);
		return delta;
	};
	const auto makeAsset = [&] (FStringView Path, const SGuid& Guid, std::vector<SAssetId> Aliases = {})
	{
		SRecordUpsert record = MakeAsset(Path, types.Sword);
		record.Guid = Guid;
		record.Aliases = std::move(Aliases);
		return record;
	};
	const auto makeTable = [&] (std::initializer_list<SRow> Rows)
	{
		SRecordUpsert record = MakeTable(AmmoPath, types.Ammo, Rows);
		record.Guid = table;
		record.Aliases.clear();
		AppendRenamedSubAliases(table, record.SubEntries, record.Aliases);
		return record;
	};
	const auto idEdge = [&] (const SGuid& Guid, FStringView Field)
	{
		SEdgeDecl edge;
		edge.Target = SAssetId { Guid, 0u };
		edge.Flags = EDepFlags::Declared;
		edge.FieldPath = FString(Field);
		edge.ExpectedType = types.Item;
		return edge;
	};
	const auto makeRifle = [&] (FStringView Path, const SAssetId& Ammo)
	{
		SEdgeDecl edge = idEdge(Ammo.Guid, "Ammo");
		edge.Target = Ammo;
		edge.Flags = EDepFlags::Declared | EDepFlags::Row;
		edge.ExpectedType = types.Ammo;
		return MakeAsset(Path, types.Rifle, { edge });
	};
	std::vector<SRegistryDelta> deltas(4u);
	AddRecord(deltas[0], makeTable({ { "Money", MakeRowId("Gold") }, { "Coin", MakeRowId("Silver") } }));
	AddRecord(deltas[0], makeAsset("/Project/Rifle.frt", rifle));
	AddRecord(deltas[1], makeAsset("/Project/Sword.frt", sword, { SAssetId { b, 0u } }));
	AddRecord(deltas[2], makeAsset("/Project/Alpha.frt", lesser));
	AddRecord(deltas[3], makeAsset("/Project/Zeta.frt", greater));
	AddRecord(deltas[3], MakeAsset("/Project/Shop.frt", types.Shop, { idEdge(b, "Gift"), idEdge(n, "Item") }));
	AddRecord(deltas[3], makeRifle("/Project/ByGold.frt", SAssetId { m, MakeRowId("Gold") }));
	AddRecord(deltas[3], makeRifle("/Project/BySilver.frt", SAssetId { m, MakeRowId("Silver") }));
	AddRecord(deltas[3], makeRifle("/Project/ByCoin.frt", row("Coin")));
	deltas.push_back(ledgerDelta(project));
	deltas.push_back(ledgerDelta(engine));

	// What an id leads to, by the lookup and, for the two that Shop references, by its edges.
	const auto pathOf = [] (const CRegistryView& View, const SAssetId& Id)
	{
		const std::optional<SRecordId> record = View.Find(Id);
		SAssetData data;
		return record && View.GetRecord(*record, data) ? data.MountPath : FString("<none>");
	};
	const auto describe = [&] (const CRegistryView& View)
	{
		return FString::Format(
			"Coin {}, Money {}, B {} ({}), N {} ({})", pathOf(View, row("Coin")), pathOf(View, row("Money")),
			pathOf(View, SAssetId { b, 0u }), ResolvedPath(View, "/Project/Shop.frt", "Gift"),
			pathOf(View, SAssetId { n, 0u }), ResolvedPath(View, "/Project/Shop.frt", "Item"));
	};
	// What the references to the table's rows lead to, what each row counts of them, and the references that name no row.
	const auto describeRows = [&] (const CRegistryView& View)
	{
		const SRecordId ammo = FindRecord(View, AmmoPath);
		FString text = FString::Format(
			"M's Gold {}, M's Silver {}", pathOf(View, SAssetId { m, MakeRowId("Gold") }),
			pathOf(View, SAssetId { m, MakeRowId("Silver") }));
		for (const FStringView path : {
			FStringView("/Project/ByGold.frt"), FStringView("/Project/BySilver.frt"), FStringView("/Project/ByCoin.frt")
		})
		{
			text.AppendFormat(
				"; {} {}{}", path, ResolvedPath(View, path), ProblemsAt(View, path, Ref002).empty() ? "" : " REF002");
		}
		text.AppendFormat(
			"; Gold {}, Silver {}, Lead {}", View.GetRowReferrerCount(ammo, MakeRowId("Gold")),
			View.GetRowReferrerCount(ammo, MakeRowId("Silver")), View.GetRowReferrerCount(ammo, MakeRowId("Lead")));
		return text;
	};
	const FString expectedRows =
		"M's Gold /Project/Data/Ammo.frt#Coin, M's Silver /Project/Data/Ammo.frt#Coin; /Project/ByGold.frt /Project/Data/Ammo.frt#Coin; "
		"/Project/BySilver.frt /Project/Data/Ammo.frt#Coin; /Project/ByCoin.frt /Project/Data/Ammo.frt#Coin; Gold 0, Silver 3, Lead 0";
	const FString expected =
		"Coin /Project/Data/Ammo.frt#Coin, Money /Project/Data/Ammo.frt#Money, B /Project/Sword.frt (/Project/Sword.frt), "
		"N /Project/Zeta.frt (/Project/Zeta.frt)";
	std::vector<uint32> order(deltas.size());
	std::iota(order.begin(), order.end(), 0u);
	uint32 orders = 0u;
	do
	{
		CRegistryStore store;
		store.Commit(MakeMounts());
		for (const uint32 index : order)
		{
			store.Commit(SRegistryDelta(deltas[index]));
		}
		ASSERT_EQ(describe(store.Live()), expected) << "order " << orders;
		ASSERT_EQ(describeRows(store.Live()), expectedRows) << "order " << orders;
		if (orders % 24u == 0u)
		{
			store.CompactTables();
			ASSERT_EQ(describe(store.Live()), expected) << "order " << orders << ", compacted";
			ASSERT_EQ(describeRows(store.Live()), expectedRows) << "order " << orders << ", compacted";
			// CAssetRegistry's order at a start: the snapshot, then the ledgers' files; and a store that has them already.
			CRegistryStore adopted;
			adopted.AdoptImage(store.Live().ExportImage({}), 1u);
			adopted.Commit(ledgerDelta(orders % 48u == 0u ? project : engine));
			adopted.Commit(ledgerDelta(orders % 48u == 0u ? engine : project));
			ASSERT_EQ(describe(adopted.Live()), expected) << "order " << orders << ", from an image";
			ASSERT_EQ(describeRows(adopted.Live()), expectedRows) << "order " << orders << ", from an image";
			CRegistryStore replayed;
			replayed.Commit(MakeMounts());
			replayed.Commit(ledgerDelta(project));
			replayed.Commit(ledgerDelta(engine));
			replayed.AdoptImage(store.Live().ExportImage({}), 9u);
			ASSERT_EQ(describe(replayed.Live()), expected) << "order " << orders << ", an image over the ledgers";
			ASSERT_EQ(describeRows(replayed.Live()), expectedRows)
				<< "order " << orders << ", an image over the ledgers";
		}
		++orders;
	}
	while (std::next_permutation(order.begin(), order.end()));
	EXPECT_EQ(orders, 720u);

	CRegistryStore store;
	SRegistryDelta all = MakeMounts();
	all.IdLedgers = { project, engine };
	for (const SRegistryDelta& delta : deltas)
	{
		all.FileUpserts.insert(all.FileUpserts.end(), delta.FileUpserts.begin(), delta.FileUpserts.end());
		all.RecordUpserts.insert(all.RecordUpserts.end(), delta.RecordUpserts.begin(), delta.RecordUpserts.end());
	}
	store.Commit(std::move(all));
	EXPECT_EQ(describe(store.Live()), expected) << "one commit";
	EXPECT_EQ(describeRows(store.Live()), expectedRows) << "one commit";

	// What follows moves the ids as records come and go, and the references to them with it.
	const auto commit = [&] (auto&& Fill)
	{
		SRegistryDelta delta;
		Fill(delta);
		store.Commit(std::move(delta));
		return describe(store.Live());
	};
	const auto withB = [] (FStringView Path)
	{
		return FString::Format(
			"Coin /Project/Data/Ammo.frt#Coin, Money /Project/Data/Ammo.frt#Money, B {0} ({0}), "
			"N /Project/Zeta.frt (/Project/Zeta.frt)",
			Path);
	};
	EXPECT_EQ(
		commit([&] (SRegistryDelta& Delta) { AddRecord(Delta, makeAsset("/Project/Sword.frt", sword)); }),
		withB("/Project/Rifle.frt"))
		<< "Sword's meta lists B no more";
	EXPECT_EQ(
		commit([&] (SRegistryDelta& Delta) { Delta.FileRemoves.push_back("/Project/Rifle.frt"); }),
		withB("/Project/Sword.frt"))
		<< "Rifle is gone";
	EXPECT_EQ(
		commit([&] (SRegistryDelta& Delta) { AddRecord(Delta, makeAsset("/Project/Rifle.frt", rifle)); }),
		withB("/Project/Rifle.frt"))
		<< "Rifle is back";
	EXPECT_EQ(commit([&] (SRegistryDelta& Delta)
	{
		AddRecord(Delta, makeAsset("/Project/Sword.frt", sword, { SAssetId { b, 0u } }));
	}), expected) << "Sword's meta lists B again";
	EXPECT_EQ(
		commit([&] (SRegistryDelta& Delta) { Delta.FileRemoves.push_back("/Project/Zeta.frt"); })
			.Replace("/Project/Alpha.frt", "/Project/Zeta.frt"),
		expected);
	EXPECT_EQ(pathOf(store.Live(), SAssetId { n, 0u }), "/Project/Alpha.frt");
	(void)commit([&] (SRegistryDelta& Delta) { AddRecord(Delta, makeAsset("/Project/Zeta.frt", greater)); });
	EXPECT_EQ(describe(store.Live()), expected);
	// A row that is gone takes no id from one that is there: Silver's row first, then Gold's.
	(void)commit([&] (SRegistryDelta& Delta) { AddRecord(Delta, makeTable({ { "Money", MakeRowId("Gold") } })); });
	EXPECT_EQ(pathOf(store.Live(), row("Coin")), "/Project/Data/Ammo.frt#Money") << "the ledger's Coin -> Gold";
	EXPECT_EQ(
		describeRows(store.Live()),
		"M's Gold /Project/Data/Ammo.frt#Money, M's Silver <none>; /Project/ByGold.frt /Project/Data/Ammo.frt#Money; "
		"/Project/BySilver.frt /Project/Data/Ammo.frt REF002; /Project/ByCoin.frt /Project/Data/Ammo.frt#Money; Gold 2, Silver 1, Lead 0")
		<< "Silver's entry leads nowhere";
	(void)commit([&] (SRegistryDelta& Delta) { AddRecord(Delta, makeTable({ { "Tin", MakeRowId("Silver") } })); });
	EXPECT_EQ(pathOf(store.Live(), row("Coin")), "/Project/Data/Ammo.frt#Tin") << "the ledger's Coin -> Silver";
	EXPECT_EQ(pathOf(store.Live(), row("Money")), "<none>");
	(void)commit([&] (SRegistryDelta& Delta)
	{
		AddRecord(Delta, makeTable({ { "Money", MakeRowId("Gold") }, { "Coin", MakeRowId("Silver") } }));
	});
	EXPECT_EQ(describe(store.Live()), expected);
	EXPECT_EQ(describeRows(store.Live()), expectedRows);
	// Without the ledgers the live redirects alone are left.
	(void)commit([&] (SRegistryDelta& Delta)
	{
		Delta.IdLedgers = { SIdLedgerSet { "Project", {} }, SIdLedgerSet { "Engine", {} } };
	});
	EXPECT_EQ(
		describe(store.Live()),
		"Coin /Project/Data/Ammo.frt#Coin, Money /Project/Data/Ammo.frt#Money, B /Project/Sword.frt (/Project/Sword.frt), "
		"N <none> (<unresolved>)");
}

TEST(RowIdentityTest, AReferenceByAnIdTheLedgerGivesToAnotherRowCountsForThatOneAndOnceItIsGoneForTheRowOfItsOwnId)
{
	// The table absorbed another one, whose row Pistol its row Rifle took over: the ledger has the whole GUID and an entry of
	// Pistol's own, while the table has a Pistol too. A reference by the retired Pistol is one to Rifle everywhere: in the lookup
	// by id, at both ends of the edge, in the counts of the rows, a query and the notice. When Rifle is gone the entry leads
	// nowhere and decides nothing: the GUID's own alias gives the row of that id, as in the catalog and in a package. With no
	// such alias the reference is a dangling one to Rifle.
	const SRowIdTypes types;
	const SGuid retired = GuidOf("/Project/Gone/Ammo.frt");
	const auto old = [&] (FStringView Key) { return SAssetId { retired, MakeRowId(Key) }; };
	const auto now = [&] (FStringView Key) { return SAssetId { GuidOf(AmmoPath), MakeRowId(Key) }; };
	const SIdLedgerAlias whole { SAssetId { retired, 0u }, SAssetId { GuidOf(AmmoPath), 0u } };
	const SIdLedgerAlias pistol { old("Pistol"), now("Rifle") };
	CRegistryStore store;
	store.Commit(MakeMounts());
	const auto commitLedger = [&] (std::vector<SIdLedgerAlias> Aliases)
	{
		SRegistryDelta delta;
		delta.IdLedgers.push_back(SIdLedgerSet { "Project", std::move(Aliases) });
		store.Commit(std::move(delta));
	};
	const auto commitTable = [&] (std::initializer_list<SRow> Rows)
	{
		SRegistryDelta delta;
		AddRecord(delta, MakeTable(AmmoPath, types.Ammo, Rows));
		store.Commit(std::move(delta));
	};
	SRegistryDelta records;
	AddRecord(records, MakeTable(AmmoPath, types.Ammo, { { "Pistol" }, { "Rifle" } }));
	const auto addRifle = [&] (FStringView Path, const SAssetId& Ammo)
	{
		SEdgeDecl edge = IdEdge(AmmoPath, Ammo.SubId, types.Ammo, "Ammo", EDepFlags::Row);
		edge.Target = Ammo;
		AddRecord(records, MakeAsset(Path, types.Rifle, { edge }));
	};
	addRifle("/Project/ByOldPistol.frt", old("Pistol"));
	addRifle("/Project/ByOldRifle.frt", old("Rifle"));
	addRifle("/Project/ByPistol.frt", now("Pistol"));
	store.Commit(std::move(records));

	const auto expect =
		[&] (FStringView Oldest, uint32 Pistols, uint32 Rifles, const std::vector<FString>& Broken, const char* When)
	{
		SCOPED_TRACE(When);
		const CRegistryView& view = store.Live();
		EXPECT_EQ(ResolvedPath(view, "/Project/ByOldPistol.frt"), Oldest);
		const SRecordId ammo = FindRecord(view, AmmoPath);
		EXPECT_EQ(view.GetRowReferrerCount(ammo, MakeRowId("Pistol")), Pistols);
		EXPECT_EQ(view.GetRowReferrerCount(ammo, MakeRowId("Rifle")), Rifles);
		EXPECT_EQ(query_test::Query(view, "is:broken-ref"), Broken);
		// The lookup by id, and the row's own list of what references it.
		const std::optional<SRecordId> found = view.Find(old("Pistol"));
		SAssetData data;
		EXPECT_EQ(found && view.GetRecord(*found, data) ? data.MountPath : FString(AmmoPath), Oldest);
		bool bListed = false;
		if (found)
		{
			view.ForEachReferencer(*found, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
			{
				bListed = bListed || Edge.From == FindRecord(view, "/Project/ByOldPistol.frt");
			});
		}
		EXPECT_EQ(bListed, found.has_value());
	};
	commitLedger({ whole });
	expect("/Project/Data/Ammo.frt#Pistol", 2u, 1u, {}, "the GUID's alias alone");
	commitLedger({ whole, pistol });
	expect("/Project/Data/Ammo.frt#Rifle", 1u, 2u, {}, "Pistol's own entry");
	EXPECT_EQ(
		query_test::Query(store.Live(), "ref:/Project/Data/Ammo.frt#Rifle"),
		query_test::List({ "/Project/ByOldPistol.frt", "/Project/ByOldRifle.frt" }));
	EXPECT_EQ(
		query_test::Query(store.Live(), "ref:/Project/Data/Ammo.frt#Pistol"),
		query_test::List({ "/Project/ByPistol.frt" }));
	const std::vector<SDiagnostic> notice = ProblemsAt(store.Live(), "/Project/ByOldPistol.frt", Ref006);
	ASSERT_EQ(notice.size(), 1u);
	EXPECT_TRUE(notice[0].Message.View().Contains("Ammo.frt#Rifle")) << notice[0].Message.CStr();

	// A line for another id changes no record: a ledger read again has nobody analyze anything.
	const auto revisionOf = [&]
	{
		SAssetData data;
		return store.Live().GetRecord(FindRecord(store.Live(), "/Project/ByOldPistol.frt"), data) ? data.Revision : 0u;
	};
	const uint64 revision = revisionOf();
	commitLedger({
		whole,
		pistol,
		SIdLedgerAlias {
			SAssetId { GuidOf("/Project/Gone/Other.frt"), 0u },
			SAssetId { GuidOf("/Project/ByPistol.frt"), 0u }
		}
	});
	EXPECT_EQ(revisionOf(), revision);

	commitTable({ { "Pistol" } });
	expect("/Project/Data/Ammo.frt#Pistol", 2u, 1u, query_test::List({ "/Project/ByOldRifle.frt" }), "Rifle is gone");
	EXPECT_EQ(ProblemsAt(store.Live(), AmmoPath, Ref002).size(), 1u) << "the ledger holds the lost row's id still";
	commitTable({ { "Pistol" }, { "Rifle" } });
	expect("/Project/Data/Ammo.frt#Rifle", 1u, 2u, {}, "Rifle is back");

	commitLedger({ pistol });
	expect(
		"/Project/Data/Ammo.frt#Rifle", 1u, 1u, query_test::List({ "/Project/ByOldRifle.frt" }),
		"no alias of the whole GUID");
	commitTable({ { "Pistol" } });
	expect(
		AmmoPath, 1u, 1u, query_test::List({ "/Project/ByOldPistol.frt", "/Project/ByOldRifle.frt" }),
		"no alias of the whole GUID, and Rifle is gone");
	const std::vector<SDiagnostic> dangling = ProblemsAt(store.Live(), "/Project/ByOldPistol.frt", Ref002);
	ASSERT_EQ(dangling.size(), 1u);
	EXPECT_TRUE(dangling[0].Message.View().Contains("Ammo.frt#Rifle")) << dangling[0].Message.CStr();

	// The alias of the whole GUID may come and go without a word of the ledger's: the table's meta lists the GUID, or the ledger
	// gives it to a table that is not there yet, which has a Pistol of its own.
	const auto commitAbsorbing = [&] (std::vector<SAssetId> Aliases)
	{
		SRegistryDelta delta;
		SRecordUpsert table = MakeTable(AmmoPath, types.Ammo, { { "Pistol" } });
		table.Aliases = std::move(Aliases);
		AddRecord(delta, std::move(table));
		store.Commit(std::move(delta));
	};
	commitAbsorbing({ SAssetId { retired, 0u } });
	expect(
		"/Project/Data/Ammo.frt#Pistol", 2u, 1u, query_test::List({ "/Project/ByOldRifle.frt" }),
		"the meta lists the GUID");
	commitAbsorbing({});
	expect(
		AmmoPath, 1u, 1u, query_test::List({ "/Project/ByOldPistol.frt", "/Project/ByOldRifle.frt" }),
		"the meta lists it no more");
	constexpr FStringLiteral laterPath = "/Project/Data/Later.frt";
	commitLedger({ pistol, SIdLedgerAlias { SAssetId { retired, 0u }, SAssetId { GuidOf(laterPath), 0u } } });
	expect(
		AmmoPath, 1u, 1u, query_test::List({ "/Project/ByOldPistol.frt", "/Project/ByOldRifle.frt" }),
		"a table that is not there yet");
	SRegistryDelta later;
	AddRecord(later, MakeTable(laterPath, types.Ammo, { { "Pistol" } }));
	store.Commit(std::move(later));
	expect("/Project/Data/Later.frt#Pistol", 1u, 0u, query_test::List({ "/Project/ByOldRifle.frt" }), "it is there");
}

TEST(RowIdentityTest, TheNoticeOfARedirectNamesWhatTheReferenceGoesByAndNoPinOfTheRowItLeadsToBesidesThat)
{
	// The row Coin has Silver's pin, which explains the id of its key alone. A line of the ledger that leads to it, for an older key
	// or for a row of a table that this one absorbed, and an alias of that table's whole GUID are causes of their own: the reader
	// is sent to the ledger or to the meta. Nor does the ledger explain a reference by the table's own GUID through its line that
	// this GUID was another table's once.
	const SRowIdTypes types;
	constexpr FStringLiteral otherPath = "/Project/Data/Other.frt";
	const SGuid own = GuidOf(AmmoPath);
	const SGuid inLedger = GuidOf("/Project/Gone/InLedger.frt");
	const SGuid inMeta = GuidOf("/Project/Gone/InMeta.frt");
	CRegistryStore store;
	SRegistryDelta delta = MakeMounts();
	delta.IdLedgers.push_back(SIdLedgerSet {
		"Project",
		{
			SIdLedgerAlias { SAssetId { own, 0u }, SAssetId { GuidOf(otherPath), 0u } },
			SIdLedgerAlias { SAssetId { own, MakeRowId("Money") }, SAssetId { own, MakeRowId("Silver") } },
			SIdLedgerAlias { SAssetId { inLedger, 0u }, SAssetId { own, 0u } },
			SIdLedgerAlias { SAssetId { inLedger, MakeRowId("Gold") }, SAssetId { own, MakeRowId("Silver") } }
		}
	});
	SRecordUpsert table = MakeTable(AmmoPath, types.Ammo, { { "Coin", MakeRowId("Silver") }, { "Tin", 0u, "Lead" } });
	table.Aliases.push_back(SAssetId { inMeta, 0u });
	AddRecord(delta, std::move(table));
	AddRecord(delta, MakeTable(otherPath, types.Ammo, { { "Gold" } }));
	struct SCase
	{
		FStringView Path;
		SAssetId Ammo;
		FStringView Row;
		FStringView Cause;
	};
	const SCase cases[] = {
		{
			"/Project/ByKey.frt",
			SAssetId { own, MakeRowId("Coin") },
			"Coin",
			"the row's $id pin (a renamed row keeps its old id)"
		},
		{
			"/Project/ByCsvKey.frt",
			SAssetId { own, MakeRowId("Tin") },
			"Tin",
			"a renamed sub-asset or row (SubAssets.Renamed)"
		},
		{
			"/Project/ByOlderKey.frt",
			SAssetId { own, MakeRowId("Money") },
			"Coin",
			"the id ledger (Schemas/Ids.lock.yml)"
		},
		{
			"/Project/ByLine.frt",
			SAssetId { inLedger, MakeRowId("Gold") },
			"Coin",
			"the id ledger (Schemas/Ids.lock.yml)"
		},
		{
			"/Project/ByLedgerGuid.frt",
			SAssetId { inLedger, MakeRowId("Silver") },
			"Coin",
			"the id ledger (Schemas/Ids.lock.yml)"
		},
		{
			"/Project/ByMetaGuid.frt", SAssetId { inMeta, MakeRowId("Silver") }, "Coin", "a consolidated GUID (Aliases)"
		},
	};
	for (const SCase& c : cases)
	{
		SEdgeDecl edge = IdEdge(AmmoPath, c.Ammo.SubId, types.Ammo, "Ammo", EDepFlags::Row);
		edge.Target = c.Ammo;
		AddRecord(delta, MakeAsset(c.Path, types.Rifle, { edge }));
	}
	store.Commit(std::move(delta));
	for (const SCase& c : cases)
	{
		SCOPED_TRACE(FString(c.Path).CStr());
		const std::vector<SDiagnostic> notice = ProblemsAt(store.Live(), c.Path, Ref006);
		ASSERT_EQ(notice.size(), 1u);
		const FString end = FString::Format("resolves to '/Project/Data/Ammo.frt#{}' through {}", c.Row, c.Cause);
		EXPECT_TRUE(notice[0].Message.View().EndsWith(end)) << notice[0].Message.CStr();
	}
}

TEST(RowIdentityTest, TheNoticeOfARedirectNamesThePinThatTakesARenamedRowsIdOverInPlaceAndTheReverse)
{
	// The row's id, key and type stay, and so does the alias of its key's id: how it keeps the id is all that changes.
	const SRowIdTypes types;
	CRegistryStore store;
	const auto notice = [&] (SRow Row)
	{
		SRegistryDelta delta;
		AddRecord(delta, MakeTable(AmmoPath, types.Ammo, { Row }));
		store.Commit(std::move(delta));
		const std::vector<SDiagnostic> notices = ProblemsAt(store.Live(), "/Project/ByKey.frt", Ref006);
		return notices.size() == 1u ? notices[0].Message : FString("no notice");
	};
	SRegistryDelta first = MakeMounts();
	AddRecord(
		first,
		MakeAsset(
			"/Project/ByKey.frt", types.Rifle,
			{ IdEdge(AmmoPath, MakeRowId("Rifle556"), types.Ammo, "Ammo", EDepFlags::Row) }));
	store.Commit(std::move(first));
	const SRow renamed { "Rifle556", 0u, "Rifle" };
	const SRow pinned { "Rifle556", MakeRowId("Rifle") };
	EXPECT_TRUE(notice(renamed).View().EndsWith("a renamed sub-asset or row (SubAssets.Renamed)"));
	EXPECT_TRUE(notice(pinned).View().EndsWith("the row's $id pin (a renamed row keeps its old id)"));
	EXPECT_TRUE(notice(renamed).View().EndsWith("a renamed sub-asset or row (SubAssets.Renamed)"));
}

TEST(RowIdentityTest, ALineAddedToTheLedgerChecksNoRecordThatGoesByAnotherLine)
{
	const SRowIdTypes types;
	constexpr uint32 Count = 50u;
	const auto line = [] (uint32 Index)
	{
		return SIdLedgerAlias {
			SAssetId { GuidOf(FString::Format("/Project/Gone/{}.frt", Index)), 0u },
			SAssetId { GuidOf("/Project/A.frt"), 0u }
		};
	};
	CRegistryStore store;
	SRegistryDelta first = MakeMounts();
	SIdLedgerSet ledger { "Project", {} };
	AddRecord(first, MakeAsset("/Project/A.frt", types.Sword));
	for (uint32 i = 0u; i < Count; ++i)
	{
		ledger.Aliases.push_back(line(i));
		SEdgeDecl edge;
		edge.Target = ledger.Aliases.back().Retired;
		edge.Flags = EDepFlags::Declared;
		edge.FieldPath = "Gift";
		edge.ExpectedType = types.Item;
		AddRecord(first, MakeAsset(FString::Format("/Project/Shop_{}.frt", i), types.Shop, { edge }));
	}
	first.IdLedgers.push_back(ledger);
	store.Commit(std::move(first));
	EXPECT_EQ(ProblemsAt(store.Live(), "/Project/Shop_7.frt", Ref006).size(), 1u);

	SRegistryDelta added;
	ledger.Aliases.push_back(line(Count));
	added.IdLedgers.push_back(ledger);
	store.Commit(std::move(added));
	EXPECT_EQ(store.GetLastCommitStats().RecordsChecked, 0u);

	SRegistryDelta taken;   // the line that Shop_7 goes by leads nowhere now
	ledger.Aliases[7].Canonical.Guid = GuidOf("/Project/B.frt");
	taken.IdLedgers.push_back(ledger);
	store.Commit(std::move(taken));
	EXPECT_EQ(store.GetLastCommitStats().RecordsChecked, 1u);
	EXPECT_EQ(ProblemsAt(store.Live(), "/Project/Shop_7.frt", Ref006).size(), 0u);
}

TEST(RowIdentityTest, ALostRowOfTheLedgersIsTheProblemOfTheTableThatAnswersForItsGuidAndALostSubAssetIsNone)
{
	const SRowIdTypes types;
	constexpr FStringLiteral copyPath = "/Project/Data/Aaa.frt";   // before Ammo.frt: it takes the GUID over
	constexpr FStringLiteral heroPath = "/Project/Hero.gltf";
	CRegistryStore store;
	SRegistryDelta first = MakeMounts();
	first.IdLedgers.push_back(SIdLedgerSet {
		"Project",
		{
			SIdLedgerAlias {
				SAssetId { GuidOf(AmmoPath), MakeRowId("Rifle556") },
				SAssetId { GuidOf(AmmoPath), MakeRowId("Rifle") }
			},
			SIdLedgerAlias {
				SAssetId { GuidOf(heroPath), MakeSubId("image:Pine") },
				SAssetId { GuidOf(heroPath), MakeSubId("image:Oak") }
			}
		}
	});
	AddRecord(first, MakeTable(AmmoPath, types.Ammo, { { "Tin" } }));
	AddRecord(first, query_test::MakeRecord(heroPath, reflect::core_types::Get().Model, "Model.Gltf"));
	store.Commit(std::move(first));
	EXPECT_EQ(ProblemsAt(store.Live(), AmmoPath, Ref002).size(), 1u);
	EXPECT_EQ(ProblemsAt(store.Live(), heroPath, Ref002).size(), 0u) << "a sub-asset is no row, and takes no pin";

	SRegistryDelta copied;
	SRecordUpsert copy = MakeTable(copyPath, types.Ammo, { { "Tin" } });
	copy.Guid = GuidOf(AmmoPath);
	AddRecord(copied, std::move(copy));
	store.Commit(std::move(copied));
	EXPECT_EQ(ProblemsAt(store.Live(), AmmoPath, Ref002).size(), 0u);
	EXPECT_EQ(ProblemsAt(store.Live(), copyPath, Ref002).size(), 1u);

	SRegistryDelta removal;
	removal.FileRemoves = { FString(copyPath) };
	store.Commit(std::move(removal));
	EXPECT_EQ(ProblemsAt(store.Live(), AmmoPath, Ref002).size(), 1u);
}

TEST(RowIdentityTest, AnEntryThatLeadsNowhereLeavesNoIdOfAnAssetThatIsThereToTheAliasOfItsGuid)
{
	// The ledger says that A was consolidated into C once, and A is there again: A's own ids are A's, whatever the alias of its
	// GUID says. A reference to a row that A lost, whose entry leads to another row it lost, stays a dangling one of A's.
	const SRowIdTypes types;
	constexpr FStringLiteral otherPath = "/Project/Data/Other.frt";
	const auto rowOf = [] (FStringView Path, FStringView Key) { return SAssetId { GuidOf(Path), MakeRowId(Key) }; };
	CRegistryStore store;
	SRegistryDelta delta = MakeMounts();
	delta.IdLedgers.push_back(SIdLedgerSet {
		"Project",
		{
			SIdLedgerAlias { SAssetId { GuidOf(AmmoPath), 0u }, SAssetId { GuidOf(otherPath), 0u } },
			SIdLedgerAlias { rowOf(AmmoPath, "Pistol"), rowOf(AmmoPath, "Rifle") }
		}
	});
	AddRecord(delta, MakeTable(AmmoPath, types.Ammo, { { "Gold" } }));
	AddRecord(delta, MakeTable(otherPath, types.Ammo, { { "Pistol" } }));
	AddRecord(
		delta,
		MakeAsset(
			"/Project/ByPistol.frt", types.Rifle,
			{ IdEdge(AmmoPath, MakeRowId("Pistol"), types.Ammo, "Ammo", EDepFlags::Row) }));
	store.Commit(std::move(delta));
	EXPECT_FALSE(store.Live().Find(rowOf(AmmoPath, "Pistol")).has_value());
	const std::vector<SDiagnostic> dangling = ProblemsAt(store.Live(), "/Project/ByPistol.frt", Ref002);
	ASSERT_EQ(dangling.size(), 1u);
	EXPECT_TRUE(dangling[0].Message.View().Contains("/Project/Data/Ammo.frt#")) << dangling[0].Message.CStr();
}

TEST(RowIdentityTest, AReferenceByTheIdOfAKeyFollowsTheKeyFromOnePinnedRowToAnother)
{
	// The two rows keep their ids whatever their keys are, so the table's rows are the same ones each time, and the id of the
	// key Money leads to the table all along: what changes is the row it leads to, and with it what the rows count.
	const SRowIdTypes types;
	CRegistryStore store;
	const auto commitTable = [&] (FStringView GoldKey, FStringView SilverKey)
	{
		SRegistryDelta delta;
		AddRecord(
			delta,
			MakeTable(AmmoPath, types.Ammo, { { GoldKey, MakeRowId("Gold") }, { SilverKey, MakeRowId("Silver") } }));
		store.Commit(std::move(delta));
	};
	const auto counts = [&]
	{
		const SRecordId table = FindRecord(store.Live(), AmmoPath);
		return FString::Format(
			"{}, Gold {}, Silver {}", ResolvedPath(store.Live(), "/Project/ByMoney.frt"),
			store.Live().GetRowReferrerCount(table, MakeRowId("Gold")),
			store.Live().GetRowReferrerCount(table, MakeRowId("Silver")));
	};
	SRegistryDelta first = MakeMounts();
	AddRecord(
		first,
		MakeAsset(
			"/Project/ByMoney.frt", types.Rifle,
			{ IdEdge(AmmoPath, MakeRowId("Money"), types.Ammo, "Ammo", EDepFlags::Row) }));
	store.Commit(std::move(first));
	commitTable("Money", "Coin");
	EXPECT_EQ(counts(), "/Project/Data/Ammo.frt#Money, Gold 1, Silver 0");
	commitTable("Coin", "Money");
	EXPECT_EQ(counts(), "/Project/Data/Ammo.frt#Money, Gold 0, Silver 1") << "the rows swapped their keys";

	// With no row of that key the ledger's line gives it to Gold's row; a row that takes the key wins, and gives it back.
	SRegistryDelta ledger;
	ledger.IdLedgers.push_back(SIdLedgerSet {
		"Project",
		{
			SIdLedgerAlias {
				SAssetId { GuidOf(AmmoPath), MakeRowId("Money") },
				SAssetId { GuidOf(AmmoPath), MakeRowId("Gold") }
			}
		}
	});
	store.Commit(std::move(ledger));
	commitTable("Tin", "Coin");
	EXPECT_EQ(counts(), "/Project/Data/Ammo.frt#Tin, Gold 1, Silver 0") << "the ledger's";
	commitTable("Tin", "Money");
	EXPECT_EQ(counts(), "/Project/Data/Ammo.frt#Money, Gold 0, Silver 1") << "a live row's";
	commitTable("Tin", "Coin");
	EXPECT_EQ(counts(), "/Project/Data/Ammo.frt#Tin, Gold 1, Silver 0") << "the ledger's again";
}

TEST(RowIdentityTest, ALedgersCanonicalRowIdThatTheLedgerRetiresAgainIsNoRef002)
{
	// A tool that drops a pin (M11's rename-row --update-references) appends "the pin's id -> the current key's id" beside
	// the old Pin entry: the pin's id resolves to the row through the new entry, and the old entry's vanished Canonical
	// id is no REF002.
	const SRowIdTypes types;
	const SAssetId pin { GuidOf(AmmoPath), MakeRowId("Rifle") };
	const SAssetId current { GuidOf(AmmoPath), MakeRowId("Rifle556") };
	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta delta;
	delta.IdLedgers.push_back(
		SIdLedgerSet { "Project", { SIdLedgerAlias { current, pin }, SIdLedgerAlias { pin, current } } });
	AddRecord(delta, MakeTable(AmmoPath, types.Ammo, { { "Rifle556" } }));
	store.Commit(std::move(delta));
	EXPECT_TRUE(ProblemsAt(store.Live(), AmmoPath, Ref002).empty())
		<< Describe(ProblemsAt(store.Live(), AmmoPath, Ref002)).CStr();
	const std::optional<SRecordId> found = store.Live().Find(pin);
	ASSERT_TRUE(found.has_value());
	EXPECT_EQ(found, store.Live().FindRow(FindRecord(store.Live(), AmmoPath), FStringView("Rifle556")));
}


// ---------------- REF003 and DATA005 ----------------

TEST(RowIdentityTest, Ref003ComparesAReferencesExpectedTypeWithItsTargetsAndAcceptsDerivedTypes)
{
	const SRowIdTypes types;
	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta delta;
	AddRecord(delta, MakeAsset("/Project/Sword.frt", types.Sword));
	AddRecord(delta, MakeAsset("/Project/Item.frt", types.Item));
	registry_test::AddTexture(delta, "/Project/T.png");
	AddRecord(delta, MakeTable(AmmoPath, types.Ammo, { { "Rifle" } }));
	AddRecord(delta, MakeTable("/Project/Data/Perks.frt", types.Perk, { { "Rifle" } }));
	const reflect::TypeId texture = reflect::core_types::Get().Texture;
	AddRecord(
		delta,
		MakeAsset(
			"/Project/Good.frt", types.Shop,
			{
				IdEdge("/Project/Sword.frt", 0u, types.Item, "Gift"), IdEdge("/Project/T.png", 0u, texture, "Icon"),
				IdEdge(AmmoPath, MakeRowId("Rifle"), types.Ammo, "Ammo", EDepFlags::Row)
			}));
	AddRecord(
		delta,
		MakeAsset(
			"/Project/Bad.frt", types.Shop,
			{
				IdEdge("/Project/T.png", 0u, types.Item, "Gift"), IdEdge("/Project/Item.frt", 0u, types.Sword, "Blade"),
				IdEdge("/Project/Data/Perks.frt", MakeRowId("Rifle"), types.Ammo, "Ammo", EDepFlags::Row)
			}));
	store.Commit(std::move(delta));
	const CRegistryView& view = store.Live();
	EXPECT_TRUE(ProblemsAt(view, "/Project/Good.frt", Ref003).empty())
		<< "a sword is an item; the texture and the row are what they should be";
	std::vector<SDiagnostic> bad = ProblemsAt(view, "/Project/Bad.frt", Ref003);
	ASSERT_EQ(bad.size(), 3u) << Describe(bad).CStr();
	std::sort(
		bad.begin(), bad.end(),
		[] (const SDiagnostic& A, const SDiagnostic& B) { return A.FieldPath.View() < B.FieldPath.View(); });
	EXPECT_EQ(bad[0].FieldPath, "Ammo");
	EXPECT_TRUE(bad[0].Message.View().Contains("RowId.AmmoRow")) << bad[0].Message.CStr();
	EXPECT_TRUE(bad[0].Message.View().Contains("RowId.PerkRow")) << bad[0].Message.CStr();
	EXPECT_EQ(bad[1].FieldPath, "Blade") << "an item is no sword: a base where a derived type is expected";
	EXPECT_EQ(bad[2].FieldPath, "Gift");
	EXPECT_EQ(bad[2].Severity, ESeverity::Error);
	EXPECT_TRUE(bad[2].Message.View().Contains("frt.Texture")) << bad[2].Message.CStr();

	// The target retyped in place (the same file and GUID, an item now) clears its referrer's REF003.
	SRegistryDelta retype;
	retype.RecordUpserts.push_back(MakeAsset("/Project/T.png", types.Axe));
	store.Commit(std::move(retype));
	EXPECT_EQ(ProblemsAt(store.Live(), "/Project/Bad.frt", Ref003).size(), 2u)
		<< Describe(ProblemsAt(store.Live(), "/Project/Bad.frt", Ref003)).CStr();
}

TEST(RowIdentityTest, Ref003FollowsATargetTypeWhoseBaseAModuleReloadChangedUnderTheSameTypeId)
{
	// RowId.Gem is no item in its first build: a reference that wants an item is REF003. A reload registers the build
	// whose base is RowId.Item under the same name (the same TypeId, so no record is retyped): the next commit, about
	// anything, clears the referrer's REF003 though neither record changed.
	const SRowIdTypes types;
	std::optional<test::CScopedTestTypes> first;
	first.emplace(
		std::initializer_list<const reflect::STypeDesc*> { test::TypeDescOf<rowidtest::SGemV1>() }, "Core-Test.Gem");
	ASSERT_TRUE(first->IsRegistered());
	const reflect::TypeId gem = test::CScopedTestTypes::Find<rowidtest::SGemV1>();
	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta delta;
	AddRecord(delta, MakeAsset("/Project/Gem.frt", gem));
	AddRecord(
		delta, MakeAsset("/Project/Shop.frt", types.Shop, { IdEdge("/Project/Gem.frt", 0u, types.Item, "Gift") }));
	store.Commit(std::move(delta));
	ASSERT_EQ(ProblemsAt(store.Live(), "/Project/Shop.frt", Ref003).size(), 1u);

	first.reset();
	const test::CScopedTestTypes second { { test::TypeDescOf<rowidtest::SGemV2>() }, "Core-Test.Gem" };
	ASSERT_TRUE(second.IsRegistered());
	ASSERT_EQ(test::CScopedTestTypes::Find<rowidtest::SGemV2>(), gem)
		<< "a reload binds the same name to the same TypeId";
	SRegistryDelta unrelated;
	registry_test::AddTexture(unrelated, "/Project/Unrelated.png");
	store.Commit(std::move(unrelated));
	EXPECT_TRUE(ProblemsAt(store.Live(), "/Project/Shop.frt", Ref003).empty())
		<< Describe(ProblemsAt(store.Live(), "/Project/Shop.frt", Ref003)).CStr();
}

#if FRT_WITH_DEV_TOOLS
// The place that refers takes an item: what may have become of the asset that is gone is one whose type is an item by now.
TEST(RowIdentityTest, Ref001NamesACandidateByTheBaseThatAModuleReloadGaveItsType)
{
	const SRowIdTypes types;
	std::optional<test::CScopedTestTypes> gems;
	gems.emplace(
		std::initializer_list<const reflect::STypeDesc*> { test::TypeDescOf<rowidtest::SGemV1>() }, "Core-Test.Gem");
	ASSERT_TRUE(gems->IsRegistered());
	CRegistryStore store;
	store.Commit(MakeMounts());
	store.CompleteInitialScan();
	SRegistryDelta delta;
	AddRecord(delta, MakeAsset("/Project/New/Gem.frt", test::CScopedTestTypes::Find<rowidtest::SGemV1>()));
	SEdgeDecl gift;
	gift.TargetPath = FString("/Project/Gem.frt");
	gift.ExpectedType = types.Item;
	gift.Flags = EDepFlags::Declared;
	gift.FieldPath = "Gift";
	AddRecord(delta, MakeAsset("/Project/Shop.frt", types.Shop, { std::move(gift) }));
	store.Commit(std::move(delta));
	const auto message = [&store]
	{
		const std::vector<SDiagnostic> found = ProblemsAt(store.Live(), "/Project/Shop.frt", kRef001);
		return found.size() == 1u ? found[0].Message : FString::Format("{} problems", found.size());
	};
	const FString missing = "reference '/Project/Gem.frt' resolves to nothing";
	const FString found = missing + ": did it become '/Project/New/Gem.frt'?";
	EXPECT_EQ(message(), missing);

	const auto reload = [&gems] (const reflect::STypeDesc* Type)
	{
		gems.reset();
		gems.emplace(std::initializer_list<const reflect::STypeDesc*> { Type }, "Core-Test.Gem");
	};
	reload(test::TypeDescOf<rowidtest::SGemV2>());
	(void)store.RefreshAllTypeTables();
	EXPECT_EQ(message(), found) << "a gem is an item now";
	const uint64 revision = store.GetRevision();
	(void)store.RefreshAllTypeTables();
	EXPECT_EQ(store.GetRevision(), revision) << "nothing is left to be said";

	reload(test::TypeDescOf<rowidtest::SGemV1>());
	SRegistryDelta unrelated;
	registry_test::AddTexture(unrelated, "/Project/Unrelated.png");
	store.Commit(std::move(unrelated));
	EXPECT_EQ(message(), missing) << "and by the next commit, whatever it is about";
}
#endif

// The id a label gives is the one its sub-asset has once the file gets it, so a reference by it says the same with the sub-asset
// and without, renamed or of another type: only its record's problems can follow. Seen failing with only targets that resolve anew
// looked at: no REF003 when Oak came, the old label after its rename, and its REF003 left when it went; the reference in
// another case, whose target does change, was right in all but the rename.
TEST(RowIdentityTest, Ref003AndData005FollowTheSubAssetAReferenceNamesAsItComesGoesIsRenamedAndRetyped)
{
	const SRowIdTypes types;
	constexpr FStringLiteral heroPath = "/Project/Hero.gltf";
	CRegistryStore store;
	store.Commit(MakeMounts());
	struct SPart
	{
		FStringView Label;
		reflect::TypeId Type;
		FStringView IdOf;
	};
	const auto commitHero = [&] (std::initializer_list<SPart> Parts)
	{
		SRecordUpsert model = query_test::MakeRecord(heroPath, reflect::core_types::Get().Model, "Model.Gltf");
		for (const SPart& part : Parts)
		{
			model.SubEntries.push_back(SSubEntryDecl {
				FString(part.Label), part.IdOf.IsEmpty() ? 0u : MakeSubId(part.IdOf), part.Type, ERecordFlags::None, {}
			});
		}
		AppendRenamedSubAliases(model.Guid, model.SubEntries, model.Aliases);
		SRegistryDelta delta;
		AddRecord(delta, std::move(model));
		store.Commit(std::move(delta));
	};
	const auto pathEdge = [&] (FStringView Text, FStringView FieldPath)
	{
		SEdgeDecl edge = registry_test::MakePathEdge(Text, EDepFlags::Declared | EDepFlags::Path, FieldPath);
		edge.ExpectedType = types.Item;
		return edge;
	};
	commitHero({ { "mesh:Body", types.Sword } });
	SRegistryDelta delta;
	AddRecord(
		delta,
		MakeAsset(
			"/Project/ById.frt", types.Shop, { IdEdge(heroPath, MakeSubId("material:Oak"), types.Item, "Item") }));
	AddRecord(
		delta, MakeAsset("/Project/ByLabel.frt", types.Shop, { pathEdge("/Project/Hero.gltf#material:Oak", "Gift") }));
	AddRecord(
		delta,
		MakeAsset("/Project/ByOtherCase.frt", types.Shop, { pathEdge("/Project/Hero.gltf#material:oak", "Gift") }));
	store.Commit(std::move(delta));
	const auto problems = [&store]
	{
		const auto read = [] (const CRegistryView& View)
		{
			std::vector<FString> lines;
			for (const FStringView path : {
				FStringView("/Project/ById.frt"), FStringView("/Project/ByLabel.frt"),
				FStringView("/Project/ByOtherCase.frt")
			})
			{
				for (const uint32 code : { Ref003, Data005 })
				{
					for (const SDiagnostic& problem : ProblemsAt(View, path, code))
					{
						lines.push_back(
							FString::Format("{} {}: {}", path, FormatDiagnosticCode(code), problem.Message));
					}
				}
			}
			return lines;
		};
		const std::vector<FString> lines = read(store.Live());
		CRegistryStore adopted;
		adopted.AdoptImage(store.Live().ExportImage({}), store.Live().GetRevision());
		EXPECT_EQ(read(adopted.Live()), lines) << "a start from the snapshot";
		return lines;
	};
	const auto mistyped = [] (FStringView Path, FStringView Label)
	{
		return FString::Format(
			"{} REF003: the reference wants a RowId.Item, and '/Project/Hero.gltf#{}' is a frt.Texture", Path, Label);
	};
	using FLines = std::vector<FString>;
	const reflect::TypeId texture = reflect::core_types::Get().Texture;
	EXPECT_EQ(problems(), FLines {}) << "no such sub-asset: nothing to judge";

	commitHero({ { "mesh:Body", types.Sword }, { "material:Oak", texture } });
	const FLines all = {
		mistyped("/Project/ById.frt", "material:Oak"), mistyped("/Project/ByLabel.frt", "material:Oak"),
		mistyped("/Project/ByOtherCase.frt", "material:Oak")
	};
	EXPECT_EQ(problems(), all) << "it came";
	commitHero({ { "mesh:Body", types.Sword }, { "material:Elm", texture, "material:Oak" } });
	EXPECT_EQ(
		problems(),
		(FLines { mistyped("/Project/ById.frt", "material:Elm"), mistyped("/Project/ByLabel.frt", "material:Elm") }))
		<< "renamed in place: oak is no label in any case now, Oak the one it had";
	commitHero({ { "material:OAK", texture, "material:Oak" } });
	EXPECT_EQ(
		problems(),
		(FLines {
			mistyped("/Project/ById.frt", "material:OAK"), mistyped("/Project/ByLabel.frt", "material:OAK"),
			mistyped("/Project/ByOtherCase.frt", "material:OAK")
		}))
		<< "renamed in a list that lost another";

	commitHero({ { "material:Oak", types.Axe } });
#if FRT_WITH_EDITOR_DATA
	const FLines refused = {
		"/Project/ById.frt DATA005: '/Project/Hero.gltf#material:Oak' is a RowId.Axe, which the field's AllowedTypes (RowId.Sword) does not name"
	};
#else
	const FLines refused;
#endif
	EXPECT_EQ(problems(), refused) << "of a type each reference takes, and one field's list does not";
	commitHero({ { "material:Oak", types.Sword } });
	EXPECT_EQ(problems(), FLines {});
	commitHero({ { "material:Oak", texture } });
	EXPECT_EQ(problems(), all) << "retyped under the same label and id";
	commitHero({ { "mesh:Body", types.Sword } });
	EXPECT_EQ(problems(), FLines {}) << "it went: each reference leads to the file again";
}

// A table whose row type is edited keeps its rows' keys and ids, so a reference to one says the same. Seen failing as the test
// above: neither reference's REF003 came.
TEST(RowIdentityTest, Ref003FollowsTheTypeOfARowThatKeepsItsKey)
{
	const SRowIdTypes types;
	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta delta;
	AddRecord(delta, MakeTable(AmmoPath, types.Ammo, { { "Rifle" } }));
	AddRecord(
		delta,
		MakeAsset(
			"/Project/ById.frt", types.Rifle,
			{ IdEdge(AmmoPath, MakeRowId("Rifle"), types.Ammo, "Ammo", EDepFlags::Row) }));
	AddRecord(delta, MakeAsset("/Project/ByName.frt", types.Rifle, { NameEdge("DataTable:Ammo#Rifle", types.Ammo) }));
	store.Commit(std::move(delta));
	const auto counts = [&store]
	{
		return std::vector<size_t> {
			ProblemsAt(store.Live(), "/Project/ById.frt", Ref003).size(),
			ProblemsAt(store.Live(), "/Project/ByName.frt", Ref003).size()
		};
	};
	EXPECT_EQ(counts(), (std::vector<size_t> { 0u, 0u }));
	for (const bool bPerks : { true, false })
	{
		SRegistryDelta retype;
		AddRecord(retype, MakeTable(AmmoPath, bPerks ? types.Perk : types.Ammo, { { "Rifle" } }));
		store.Commit(std::move(retype));
		EXPECT_EQ(counts(), (std::vector<size_t>(2u, bPerks ? 1u : 0u)))
			<< (bPerks ? "a row of perks now" : "of ammo again");
	}
}

#if FRT_WITH_EDITOR_DATA
TEST(RowIdentityTest, Data005NamesATargetTheFieldsAllowedTypesDoesNotList)
{
	// RowId.Shop's Item is any RowId.Item by type and a RowId.Sword by AllowedTypes: an axe there is DATA005 (an error),
	// a sword is fine, and Gift (no AllowedTypes) takes the axe.
	const SRowIdTypes types;
	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta delta;
	AddRecord(delta, MakeAsset("/Project/Sword.frt", types.Sword));
	AddRecord(delta, MakeAsset("/Project/Axe.frt", types.Axe));
	AddRecord(
		delta,
		MakeAsset(
			"/Project/Good.frt", types.Shop,
			{
				IdEdge("/Project/Sword.frt", 0u, types.Item, "Item"), IdEdge("/Project/Axe.frt", 0u, types.Item, "Gift")
			}));
	AddRecord(delta, MakeAsset("/Project/Bad.frt", types.Shop, { IdEdge("/Project/Axe.frt", 0u, types.Item, "Item") }));
	store.Commit(std::move(delta));
	EXPECT_TRUE(ProblemsAt(store.Live(), "/Project/Good.frt", Data005).empty());
	const std::vector<SDiagnostic> bad = ProblemsAt(store.Live(), "/Project/Bad.frt", Data005);
	ASSERT_EQ(bad.size(), 1u);
	EXPECT_EQ(bad[0].Severity, ESeverity::Error);
	EXPECT_EQ(bad[0].FieldPath, "Item");
	EXPECT_TRUE(bad[0].Message.View().Contains("RowId.Sword")) << bad[0].Message.CStr();
	EXPECT_TRUE(ProblemsAt(store.Live(), "/Project/Bad.frt", Ref003).empty()) << "an axe is an item";

	// An array of references: each element has the field's AllowedTypes, though its path ends in an index.
	SRegistryDelta shelf;
	AddRecord(
		shelf,
		MakeAsset(
			"/Project/Bad.frt", types.Shop,
			{
				IdEdge("/Project/Sword.frt", 0u, types.Item, "Shelf.0"),
				IdEdge("/Project/Axe.frt", 0u, types.Item, "Shelf.1")
			}));
	store.Commit(std::move(shelf));
	const std::vector<SDiagnostic> element = ProblemsAt(store.Live(), "/Project/Bad.frt", Data005);
	ASSERT_EQ(element.size(), 1u);
	EXPECT_EQ(element[0].FieldPath, "Shelf.1");
}
#endif


// ---------------- REF004 and REF009 ----------------

TEST(RowIdentityTest, AHardReferenceCycleIsRef004OnEachOfItsRecordsUntilItIsBrokenAndASoftCycleIsNone)
{
	const SRowIdTypes types;
	CRegistryStore store;
	store.Commit(MakeMounts());
	const auto hard = [&] (FStringView Target) { return IdEdge(Target, 0u, types.Shop, "Gift", EDepFlags::Hard); };
	const auto soft = [&] (FStringView Target) { return IdEdge(Target, 0u, types.Shop, "Gift"); };
	SRegistryDelta delta;
	AddRecord(delta, MakeAsset("/Project/A.frt", types.Shop, { hard("/Project/B.frt") }));
	AddRecord(delta, MakeAsset("/Project/B.frt", types.Shop, { hard("/Project/C.frt") }));
	AddRecord(delta, MakeAsset("/Project/D.frt", types.Shop, { soft("/Project/E.frt") }));
	AddRecord(delta, MakeAsset("/Project/E.frt", types.Shop, { soft("/Project/D.frt") }));
	store.Commit(std::move(delta));
	SRegistryDelta close;
	AddRecord(close, MakeAsset("/Project/C.frt", types.Shop, { hard("/Project/A.frt") }));
	store.Commit(std::move(close));
	for (const FStringView path :
		{ FStringView("/Project/A.frt"), FStringView("/Project/B.frt"), FStringView("/Project/C.frt") })
	{
		const std::vector<SDiagnostic> cycle = ProblemsAt(store.Live(), path, Ref004);
		ASSERT_EQ(cycle.size(), 1u) << path.ToStdString();
		EXPECT_EQ(cycle[0].Severity, ESeverity::Error);
		EXPECT_EQ(cycle[0].FieldPath, "Gift");
		EXPECT_TRUE(cycle[0].Message.View().Contains("/Project/A.frt, /Project/B.frt, /Project/C.frt"))
			<< cycle[0].Message.CStr();
	}
	EXPECT_TRUE(ProblemsAt(store.Live(), "/Project/D.frt", Ref004).empty()) << "a soft cycle is allowed";
	EXPECT_EQ(
		query_test::Query(store.Live(), "is:problem"),
		query_test::List({ "/Project/A.frt", "/Project/B.frt", "/Project/C.frt" }));

	// B's reference made soft breaks the cycle: every record of it loses REF004, not only the one that changed.
	SRegistryDelta soften;
	AddRecord(soften, MakeAsset("/Project/B.frt", types.Shop, { soft("/Project/C.frt") }));
	store.Commit(std::move(soften));
	for (const FStringView path :
		{ FStringView("/Project/A.frt"), FStringView("/Project/B.frt"), FStringView("/Project/C.frt") })
	{
		EXPECT_TRUE(ProblemsAt(store.Live(), path, Ref004).empty()) << path.ToStdString();
	}
	EXPECT_TRUE(query_test::Query(store.Live(), "is:problem").empty());
}

TEST(RowIdentityTest, ACycleNamesItsRecordsByPathAndOneOfItsRecordsRemovedLeavesTheOthersWithoutRef004)
{
	// Z, M and A are made in that order (their ASSETS rows run the other way from their paths): REF004 lists them by
	// path. Then a two-record cycle loses one record in a commit that also adds another (which may take its row): the
	// survivor is no cycle any more, and nothing reads the removed record's path.
	const SRowIdTypes types;
	CRegistryStore store;
	store.Commit(MakeMounts());
	const auto hard = [&] (FStringView Target) { return IdEdge(Target, 0u, types.Shop, "Gift", EDepFlags::Hard); };
	for (const auto& [path, target] : {
		std::pair { "/Project/Z.frt", "/Project/M.frt" },
		std::pair { "/Project/M.frt", "/Project/A.frt" },
		std::pair { "/Project/A.frt", "/Project/Z.frt" }
	})
	{
		SRegistryDelta delta;
		AddRecord(delta, MakeAsset(path, types.Shop, { hard(target) }));
		store.Commit(std::move(delta));
	}
	for (const FStringView path :
		{ FStringView("/Project/A.frt"), FStringView("/Project/M.frt"), FStringView("/Project/Z.frt") })
	{
		const std::vector<SDiagnostic> cycle = ProblemsAt(store.Live(), path, Ref004);
		ASSERT_EQ(cycle.size(), 1u) << path.ToStdString();
		EXPECT_TRUE(cycle[0].Message.View().Contains("/Project/A.frt, /Project/M.frt, /Project/Z.frt"))
			<< cycle[0].Message.CStr();
	}

	SRegistryDelta pair;
	AddRecord(pair, MakeAsset("/Project/P.frt", types.Shop, { hard("/Project/Q.frt") }));
	AddRecord(pair, MakeAsset("/Project/Q.frt", types.Shop, { hard("/Project/P.frt") }));
	store.Commit(std::move(pair));
	ASSERT_EQ(ProblemsAt(store.Live(), "/Project/P.frt", Ref004).size(), 1u);
	SRegistryDelta remove;
	remove.RecordRemoves.push_back("/Project/Q.frt");
	AddRecord(remove, MakeAsset("/Project/R.frt", types.Shop, { hard("/Project/P.frt") }));
	store.Commit(std::move(remove));
	EXPECT_TRUE(ProblemsAt(store.Live(), "/Project/P.frt", Ref004).empty())
		<< Describe(ProblemsAt(store.Live(), "/Project/P.frt", Ref004)).CStr();
	EXPECT_TRUE(ProblemsAt(store.Live(), "/Project/R.frt", Ref004).empty());
	EXPECT_EQ(ProblemsAt(store.Live(), "/Project/A.frt", Ref004).size(), 1u) << "the other cycle stays";
}

TEST(RowIdentityTest, Ref009CountsTheHardClosureOfATableWhoseRowsHoldHardReferencesAndOfAPrimaryWithAHardRowReference)
{
	// RowId.LoadoutRow holds a TAssetRef (a hard reference in a row type) and RowId.Rifle, a primary type, a TRowRef (a
	// hard row reference): both are REF009 warnings with the size of their hard closure, which follows the graph.
	const SRowIdTypes types;
	const reflect::STypeInfo* loadout = reflect::CTypeRegistry::Get().Get(types.Loadout);
	const reflect::STypeInfo* rifle = reflect::CTypeRegistry::Get().Get(types.Rifle);
	ASSERT_TRUE(loadout != nullptr && loadout->bHardRefInRow);
	ASSERT_TRUE(rifle != nullptr && rifle->bHardRowRefInPrimary);
	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta delta;
	registry_test::AddTexture(delta, "/Project/T.png");
	SRecordUpsert table = MakeTable("/Project/Data/Loadouts.frt", types.Loadout, { { "Scout" } });
	table.Edges.push_back(
		IdEdge("/Project/T.png", 0u, reflect::core_types::Get().Texture, "Rows.Scout.Icon", EDepFlags::Hard));
	table.Edges.back().FromSub = MakeRowId("Scout");
	AddRecord(delta, std::move(table));
	AddRecord(delta, MakeTable(AmmoPath, types.Ammo, { { "Rifle" } }));
	AddRecord(
		delta,
		MakeAsset(
			"/Project/Rifle.frt", types.Rifle,
			{ IdEdge(AmmoPath, MakeRowId("Rifle"), types.Ammo, "Ammo", EDepFlags::Hard | EDepFlags::Row) }));
	store.Commit(std::move(delta));
	const std::vector<SDiagnostic> rows = ProblemsAt(store.Live(), "/Project/Data/Loadouts.frt", Ref009);
	ASSERT_EQ(rows.size(), 1u);
	EXPECT_EQ(rows[0].Severity, ESeverity::Warning);
	EXPECT_EQ(rows[0].FieldPath, "Rows.Scout.Icon");
	EXPECT_TRUE(rows[0].Message.View().Contains("(1 assets)")) << rows[0].Message.CStr();
	std::vector<SDiagnostic> primary = ProblemsAt(store.Live(), "/Project/Rifle.frt", Ref009);
	ASSERT_EQ(primary.size(), 1u);
	EXPECT_EQ(primary[0].FieldPath, "Ammo");
	EXPECT_TRUE(primary[0].Message.View().Contains("(1 assets)")) << primary[0].Message.CStr();

	// The closure grows when the ammo table gains a hard reference of its own: the rifle's count follows.
	SRegistryDelta grow;
	SRecordUpsert ammo = MakeTable(AmmoPath, types.Ammo, { { "Rifle" } });
	ammo.Edges.push_back(IdEdge("/Project/T.png", 0u, reflect::core_types::Get().Texture, "Icon", EDepFlags::Hard));
	grow.RecordUpserts.push_back(std::move(ammo));
	store.Commit(std::move(grow));
	primary = ProblemsAt(store.Live(), "/Project/Rifle.frt", Ref009);
	ASSERT_EQ(primary.size(), 1u);
	EXPECT_TRUE(primary[0].Message.View().Contains("(2 assets)")) << primary[0].Message.CStr();
}


// ---------------- Adoption ----------------

TEST(RowIdentityTest, AnAdoptedImageDerivesTheReferenceChecksTheCommitsDid)
{
	// Registry problems are never stored in an image: the bulk adoption derives REF003, REF004, REF009 and the dangling row
	// references again, so a snapshot load and the commits that wrote it give the same problems (the candidate of a
	// REF002 aside: which keys appeared with a lost row is not in the image).
	const SRowIdTypes types;
	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta delta;
	registry_test::AddTexture(delta, "/Project/T.png");
	AddRecord(delta, MakeTable(AmmoPath, types.Ammo, { { "Rifle" } }));
	AddRecord(
		delta,
		MakeAsset("/Project/A.frt", types.Shop, { IdEdge("/Project/B.frt", 0u, types.Shop, "Gift", EDepFlags::Hard) }));
	AddRecord(
		delta,
		MakeAsset(
			"/Project/B.frt", types.Shop,
			{
				IdEdge("/Project/A.frt", 0u, types.Shop, "Gift", EDepFlags::Hard),
				IdEdge("/Project/T.png", 0u, types.Item, "Item")
			}));
	AddRecord(
		delta,
		MakeAsset(
			"/Project/Rifle.frt", types.Rifle,
			{
				IdEdge(AmmoPath, MakeRowId("Rifle"), types.Ammo, "Ammo", EDepFlags::Hard | EDepFlags::Row),
				IdEdge(AmmoPath, MakeRowId("Ghost"), types.Ammo, "Spare", EDepFlags::Row)
			}));
	store.Commit(std::move(delta));
	const auto codes = [] (const CRegistryView& View)
	{
		std::vector<FString> lines;
		View.ForEachProblem([&] (FStringView Subject, EProblemSource Source, const SDiagnostic& Diagnostic)
		{
			if (Source == EProblemSource::Registry)
			{
				lines.push_back(
					FString::Format("{} {} {}", Subject, FormatDiagnosticCode(Diagnostic.Code), Diagnostic.FieldPath));
			}
		});
		std::sort(lines.begin(), lines.end(), [] (const FString& A, const FString& B) { return A.View() < B.View(); });
		return lines;
	};
	const std::vector<FString> committed = codes(store.Live());
	const std::vector<FString> expected = {
		"/Project/A.frt REF004 Gift", "/Project/B.frt REF003 Item", "/Project/B.frt REF004 Gift",
		"/Project/Rifle.frt REF002 Spare", "/Project/Rifle.frt REF009 Ammo"
	};
	EXPECT_EQ(committed, expected);

	CRegistryStore adopted;
	adopted.AdoptImage(store.Live().ExportImage({}), store.Live().GetRevision());
	EXPECT_FALSE(adopted.GetLastCommitStats().bReplayedImage) << "the bulk path";
	EXPECT_EQ(codes(adopted.Live()), committed);

	// The adopted store knows its cycle: breaking it from either side clears both records.
	SRegistryDelta soften;
	AddRecord(soften, MakeAsset("/Project/A.frt", types.Shop, { IdEdge("/Project/B.frt", 0u, types.Shop, "Gift") }));
	adopted.Commit(std::move(soften));
	EXPECT_TRUE(ProblemsAt(adopted.Live(), "/Project/A.frt", Ref004).empty());
	EXPECT_TRUE(ProblemsAt(adopted.Live(), "/Project/B.frt", Ref004).empty());
}


// ---------------- is:redirected ----------------

TEST(RowIdentityTest, IsRedirectedListsARecordLoadedThroughARedirect)
{
	// A record flagged LoadedThroughRedirect (an Analyze through a FormerTypeName, or a snapshot or journal decoded in a
	// process that renamed its type) is listed by is:redirected with no edge of its own redirected.
	{
		CRegistryStore store;
		store.Commit(MakeMounts());
		SRegistryDelta delta;
		registry_test::AddTexture(delta, "/Project/Plain.png");
		registry_test::AddTexture(delta, "/Project/Renamed.png");
		delta.RecordUpserts.back().Flags = ERecordFlags::LoadedThroughRedirect;
		store.Commit(std::move(delta));
		EXPECT_EQ(query_test::Query(store.Live(), "is:redirected"), query_test::List({ "/Project/Renamed.png" }));
	}

	// The Document importer: a document whose $type is a FormerTypeName.
	const test::CScopedTestTypes types { test::TypeDescOf<rowidtest::SCrate>() };
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Перенаправлення");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Crates/Old.frt", "$type: RowId.OldCrate\nSlots: 6\n");
	tree.WriteProjectContent("Crates/New.frt", "$type: RowId.Crate\nSlots: 2\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	CAssetRegistry registry(desc);
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(test::WaitUntil([&]
	{
		pool.PumpCompletions();
		registry.Pump();
		return registry.IsIdle();
	}, std::chrono::seconds(60)));
	EXPECT_EQ(query_test::Query(registry.Live(), "is:redirected"), query_test::List({ "/Project/Crates/Old.frt" }));
	registry.ShutDown();
}
