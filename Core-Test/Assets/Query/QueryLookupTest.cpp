// Queries and lookups on reflected types (design §5.2, §5.6-§5.8, §10.2; M5 piece I5): the primary directory answers
// FindPrimary per alias under the portable fold and refuses a duplicate name (NAME001, neither resolves); FindRow finds a
// table's row by its exact key (row keys are case-sensitive, §3.6; a pinned or renamed row too, after a relabel, a
// compaction and an adoption) or RowId, and never an imported sub-asset; name targets ("Weapon:Rifle",
// "DataTable:Ammo#Rifle556") resolve through both and follow every commit that adds, removes or changes the names and
// rows they name - a type binding late included - while a value-only re-analysis of a table re-resolves none of them;
// each table row counts its referrers; the text queries compare enums by name (each type by its own enum), resolve
// `type:` per decision 28 (reflected first with derived types, then asset types, short names unique across both) and
// take the three ref: forms; the typed API names fields by member pointer and answers only for its record type. Mostly
// store-level tests on synthetic upserts whose types this file registers (CScopedTestTypes, every configuration); the
// Demo template's input map goes through its real importer.
#include <gtest/gtest.h>

#include <optional>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "Assets/Importers/ImporterTestUtils.h"
#include "Assets/Query/QueryTestFixture.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRef.h"
#include "Assets/AssetTypes.h"
#include "Assets/Meta/DocumentWriters.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Registry/TypedQuery.h"
#include "Assets/Registry/TypeNames.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;


// ---------------- Types of this file ----------------


namespace lookuptest
{
enum class EDamage : uint8
{
	Kinetic,
	Fire,
	Shock
};


struct SItem
{
	int32 Price = 10;
};


struct SWeapon : SItem
{
	float Damage = 10.f;
	int32 Rounds = 30;
	EDamage DamageType = EDamage::Kinetic;
	FString Caliber;
	float Range = 50.f;
	assets::TSoftAssetRef<graphics::STexture> Icon;
};


struct SSword : SItem
{
	float Edge = 1.f;
};


struct SAmmoRow
{
	int32 Damage = 5;
	EDamage Kind = EDamage::Kinetic;
};


// A row type whose Kind is another enum than SAmmoRow's: an enum name compares within each type's own enum.
enum class EGrade : uint8
{
	Common,
	Epic
};


struct SPerkRow
{
	EGrade Kind = EGrade::Common;
};


struct SGadgetA
{
	int32 Charges = 1;
};


// Declared, never registered.
struct SNever
{
	int32 Count = 0;
};


struct SGadgetB
{
	int32 Charges = 2;
};


// A type and a live type renamed from its name, registered at once (each its own TypeId), the first one then released:
// its stub keeps the name the live type lists as a former one.
struct SStubSword
{
	int32 Edge = 1;
};


struct SBlade
{
	int32 Edge = 2;
};
}


FRT_DECLARE_ENUM_REFLECTION(
	lookuptest::EDamage,
	FRT_ENUM_ENTRY(lookuptest::EDamage, Kinetic),
	FRT_ENUM_ENTRY(lookuptest::EDamage, Fire),
	FRT_ENUM_ENTRY(lookuptest::EDamage, Shock));
FRT_DECLARE_TYPE(lookuptest::EDamage, "Lookup.Damage");
FRT_DECLARE_ENUM_REFLECTION(
	lookuptest::EGrade,
	FRT_ENUM_ENTRY(lookuptest::EGrade, Common),
	FRT_ENUM_ENTRY(lookuptest::EGrade, Epic));
FRT_DECLARE_TYPE(lookuptest::EGrade, "Lookup.Grade");
FRT_DECLARE_TYPE(lookuptest::SPerkRow, "Lookup.PerkRow");
FRT_DECLARE_TYPE(lookuptest::SItem, "Lookup.Item");
FRT_DECLARE_TYPE(lookuptest::SWeapon, "Lookup.Weapon");
FRT_DECLARE_TYPE(lookuptest::SSword, "Lookup.Sword");
FRT_DECLARE_TYPE(lookuptest::SAmmoRow, "Lookup.AmmoRow");
FRT_DECLARE_TYPE(lookuptest::SGadgetA, "LookupA.Gadget");
FRT_DECLARE_TYPE(lookuptest::SGadgetB, "LookupB.Gadget");
FRT_DECLARE_TYPE(lookuptest::SNever, "Lookup.Never");
FRT_DECLARE_TYPE(lookuptest::SStubSword, "LookupStub.Sword");
FRT_DECLARE_TYPE(lookuptest::SBlade, "LookupStub.Blade");

FRT_REFLECT_STRUCT(lookuptest::SItem, meta::DataAsset)
	FRT_FIELD(Price)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(lookuptest::SWeapon, meta::Primary("Weapon"), meta::Base<lookuptest::SItem>())
	FRT_FIELD(Damage)
	FRT_FIELD(Rounds)
	FRT_FIELD(DamageType)
	FRT_FIELD(Caliber)
	FRT_FIELD(Range, meta::Unit("m"))
	FRT_FIELD(Icon)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(
	lookuptest::SSword, meta::DataAsset, meta::Base<lookuptest::SItem>(), meta::FormerTypeNames("Lookup.OldSword"))
	FRT_FIELD(Edge)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(lookuptest::SAmmoRow, meta::TableRow)
	FRT_FIELD(Damage)
	FRT_FIELD(Kind)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(lookuptest::SPerkRow, meta::TableRow)
	FRT_FIELD(Kind)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(lookuptest::SGadgetA, meta::DataAsset)
	FRT_FIELD(Charges)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(lookuptest::SGadgetB, meta::DataAsset)
	FRT_FIELD(Charges)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(lookuptest::SStubSword, meta::DataAsset)
	FRT_FIELD(Edge)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(lookuptest::SBlade, meta::DataAsset, meta::FormerTypeNames("LookupStub.Sword"))
	FRT_FIELD(Edge)
FRT_REFLECT_END()


namespace
{
using lookuptest::EDamage;
using lookuptest::SAmmoRow;
using lookuptest::SItem;
using lookuptest::SSword;
using lookuptest::SWeapon;

using query_test::List;
using query_test::Query;
using query_test::QueryError;
using registry_test::FindRecord;
using registry_test::GetDiagnostics;


// The file's types for one test.
struct SLookupTypes
{
	test::CScopedTestTypes Types {
		test::TypeDescOf<SItem>(), test::TypeDescOf<SWeapon>(), test::TypeDescOf<SSword>(),
		test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<lookuptest::SGadgetA>(), test::TypeDescOf<lookuptest::SGadgetB>()
	};
	reflect::TypeId Item = test::CScopedTestTypes::Find<SItem>();
	reflect::TypeId Weapon = test::CScopedTestTypes::Find<SWeapon>();
	reflect::TypeId Sword = test::CScopedTestTypes::Find<SSword>();
	reflect::TypeId Row = test::CScopedTestTypes::Find<SAmmoRow>();
};


STagValue EnumValue (EDamage Value)
{
	STagValue value;
	value.Type = ETagType::Enum;
	value.Bits = static_cast<uint64>(Value);
	return value;
}

SRegistryDelta MakeMounts ()
{
	SRegistryDelta delta;
	delta.Mounts.push_back(SMountUpsert { "Engine", false, EngineMountId });
	delta.Mounts.push_back(SMountUpsert { "Project", false, ProjectMountId });
	return delta;
}

SRecordUpsert MakeWeapon (
	const SLookupTypes& Types,
	FStringView Path,
	double Damage,
	int64 Rounds,
	EDamage Kind,
	double Range = 50.0)
{
	SRecordUpsert record = query_test::MakeRecord(Path, Types.Weapon, "Document");
	record.Flags = ERecordFlags::Primary;
	record.Tags = {
		query_test::Int("Price", 100),
		STagDecl { "Damage", STagValue::FromDouble(Damage) },
		query_test::Int("Rounds", Rounds),
		STagDecl { "DamageType", EnumValue(Kind) },
		STagDecl { "Caliber", STagValue::FromString("5.56") },
		STagDecl { "Range", STagValue::FromDouble(Range) }
	};
	return record;
}

void AddWeapon (
	SRegistryDelta& Delta,
	const SLookupTypes& Types,
	FStringView Path,
	double Damage,
	int64 Rounds,
	EDamage Kind,
	double Range = 50.0)
{
	Delta.FileUpserts.push_back(query_test::MakeFile(Path, 100u));
	Delta.RecordUpserts.push_back(MakeWeapon(Types, Path, Damage, Rounds, Kind, Range));
}

// A table of Lookup.AmmoRow rows; a key in Pinned gets the pin as its RowId (its `$id`).
SRecordUpsert MakeTable (
	const SLookupTypes& Types,
	FStringView Path,
	std::initializer_list<FStringView> Keys,
	FStringView Pinned = FStringView(),
	uint64 Pin = 0u)
{
	SRecordUpsert table = query_test::MakeRecord(Path, reflect::core_types::Get().DataTable, "Document");
	table.Flags = ERecordFlags::Primary;
	int64 damage = 10;
	for (const FStringView key : Keys)
	{
		SSubEntryDecl row;
		row.Label = FString(key);
		row.SubId = key == Pinned ? Pin : MakeRowId(key);
		row.Type = Types.Row;
		row.Flags = key == Pinned ? ERecordFlags::PinnedId : ERecordFlags::None;
		row.Tags = {
			query_test::Int("Damage", damage),
			STagDecl { "Kind", EnumValue(damage > 10 ? EDamage::Fire : EDamage::Kinetic) }
		};
		damage += 2;
		table.SubEntries.push_back(std::move(row));
	}
	return table;
}

void AddTable (
	SRegistryDelta& Delta,
	const SLookupTypes& Types,
	FStringView Path,
	std::initializer_list<FStringView> Keys,
	FStringView Pinned = FStringView(),
	uint64 Pin = 0u)
{
	Delta.FileUpserts.push_back(query_test::MakeFile(Path, 300u));
	Delta.RecordUpserts.push_back(MakeTable(Types, Path, Keys, Pinned, Pin));
}

SEdgeDecl NameEdge (FStringView Name, EDepFlags Flags = EDepFlags::Declared, uint64 FromSub = 0u)
{
	SEdgeDecl edge;
	edge.TargetName = FString(Name);
	edge.Flags = Flags;
	edge.FromSub = FromSub;
	edge.FieldPath = "Ammo";
	return edge;
}

// The record a dependency of Record resolves to through the edge whose target text is Text (invalid when unresolved).
std::optional<SDependencyView> FindDependency (const CRegistryView& View, SRecordId Record, FStringView Text)
{
	std::optional<SDependencyView> found;
	View.ForEachDependency(Record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
	{
		if (Edge.TargetPath == Text)
		{
			found = Edge;
		}
	});
	return found;
}

FString PathOf (const CRegistryView& View, std::optional<SRecordId> Record)
{
	SAssetData data;
	return Record && View.GetRecord(*Record, data) ? data.MountPath : FString("<none>");
}
}


// ---------------- FindPrimary and FindRow ----------------

TEST(QueryLookupTest, FindPrimaryFindsAnAliasAndNameUnderThePortableFoldAndFindRowFindsARowByItsExactKeyOrId)
{
	const SLookupTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta delta;
	AddWeapon(delta, types, "/Project/Data/Weapons/Rifle.frt", 20.0, 30, EDamage::Fire);
	AddTable(
		delta, types, "/Project/Data/Ammo.frt", { "Rifle556", "Pistol9mm", "Slug12" }, "Slug12", 0x0123456789abcdefull);
	store.Commit(std::move(delta));
	const CRegistryView& view = store.Live();

	// Data assets take their reflected type's alias, tables their asset type's; the name is the stem, any case.
	EXPECT_EQ(PathOf(view, view.FindPrimary("Weapon", "Rifle")), "/Project/Data/Weapons/Rifle.frt");
	EXPECT_EQ(PathOf(view, view.FindPrimary("weapon", "RIFLE")), "/Project/Data/Weapons/Rifle.frt");
	EXPECT_EQ(PathOf(view, view.FindPrimary("DataTable", "Ammo")), "/Project/Data/Ammo.frt");
	EXPECT_EQ(PathOf(view, view.FindPrimaryText("DataTable:ammo")), "/Project/Data/Ammo.frt");
	EXPECT_FALSE(view.FindPrimary("Weapon", "Ammo").has_value()) << "an alias of its own per type";
	EXPECT_FALSE(view.FindPrimary("Weapon", "Pistol").has_value());
	EXPECT_FALSE(view.FindPrimary("Texture", "Rifle").has_value());

	// Rows: by key, byte for byte (row keys are case-sensitive, §3.6), by RowId, a pinned row by its key too.
	const SRecordId table = FindRecord(view, "/Project/Data/Ammo.frt");
	EXPECT_EQ(PathOf(view, view.FindRow(table, FStringView("Rifle556"))), "/Project/Data/Ammo.frt#Rifle556");
	EXPECT_FALSE(view.FindRow(table, FStringView("rifle556")).has_value()) << "another case is another key";
	EXPECT_EQ(PathOf(view, view.FindRow(table, FStringView("Slug12"))), "/Project/Data/Ammo.frt#Slug12");
	EXPECT_EQ(PathOf(view, view.FindRow(table, MakeRowId("Pistol9mm"))), "/Project/Data/Ammo.frt#Pistol9mm");
	EXPECT_EQ(PathOf(view, view.FindRow(table, uint64(0x0123456789abcdefull))), "/Project/Data/Ammo.frt#Slug12");
	EXPECT_FALSE(view.FindRow(table, MakeRowId("Slug12")).has_value()) << "a pinned row's id is its pin";
	EXPECT_FALSE(view.FindRow(table, FStringView("Shotgun")).has_value());
	SAssetData data;
	ASSERT_TRUE(view.GetRecord(table, data));
	EXPECT_EQ(PathOf(view, view.FindRow(data.Id, FStringView("Pistol9mm"))), "/Project/Data/Ammo.frt#Pistol9mm");
	EXPECT_EQ(PathOf(view, view.FindPrimaryText("DataTable:Ammo#Slug12")), "/Project/Data/Ammo.frt#Slug12");
	EXPECT_FALSE(view.FindPrimaryText("DataTable:Ammo#").has_value());
	EXPECT_FALSE(view.FindPrimaryText("Ammo").has_value());
	EXPECT_FALSE(
		view.FindRow(FindRecord(view, "/Project/Data/Weapons/Rifle.frt"), FStringView("Rifle556")).has_value());
}

// A row named by path ("/…/Ammo.frt#Key", an edge's or a query's) follows the rule FindRow and "DataTable:T#Row" follow:
// its key byte for byte through FindTableRow, a pinned row by its key too (no walk over the table), another case another
// key. An imported sub-asset's label keeps its fold fallback.
TEST(QueryLookupTest, ARowNamedByPathResolvesByItsExactKeyAsByItsDataTableName)
{
	const SLookupTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta delta;
	AddTable(
		delta, types, "/Project/Data/Ammo.frt", { "Rifle556", "Pistol9mm", "Slug12" }, "Slug12", 0x0123456789abcdefull);
	AddWeapon(delta, types, "/Project/Data/Weapons/Rifle.frt", 20.0, 30, EDamage::Fire);
	for (const FStringView target : {
		FStringView("/Project/Data/Ammo.frt#Rifle556"), FStringView("/Project/Data/Ammo.frt#Slug12"),
		FStringView("/Project/Data/Ammo.frt#rifle556")
	})
	{
		SEdgeDecl edge = registry_test::MakePathEdge(target, EDepFlags::Declared | EDepFlags::Row, "Ammo");
		delta.RecordUpserts.back().Edges.push_back(std::move(edge));
	}
	delta.FileUpserts.push_back(query_test::MakeFile("/Project/Data/Rock.gltf", 300u));
	SRecordUpsert model =
		query_test::MakeRecord("/Project/Data/Rock.gltf", reflect::core_types::Get().Model, "Model.Gltf");
	model.SubEntries.push_back(
		SSubEntryDecl { "mesh:Body", 0u, reflect::core_types::Get().Mesh, ERecordFlags::None, {} });
	delta.RecordUpserts.push_back(std::move(model));
	store.Commit(std::move(delta));
	const CRegistryView& view = store.Live();

	for (const FStringView key :
		{ FStringView("Rifle556"), FStringView("Slug12"), FStringView("rifle556"), FStringView("SLUG12") })
	{
		SCOPED_TRACE(FString(key).CStr());
		const std::optional<SRecordId> byPath =
			view.FindByPath(FString::Format("/Project/Data/Ammo.frt#{}", key).View());
		const std::optional<SRecordId> byName = view.FindPrimaryText(FString::Format("DataTable:Ammo#{}", key).View());
		EXPECT_EQ(byPath.has_value(), byName.has_value());
		EXPECT_EQ(PathOf(view, byPath), PathOf(view, byName));
	}
	EXPECT_EQ(PathOf(view, view.FindByPath("/Project/Data/Ammo.frt#Slug12")), "/Project/Data/Ammo.frt#Slug12")
		<< "a pinned row by its key";
	EXPECT_FALSE(view.FindByPath("/Project/Data/Ammo.frt#rifle556").has_value()) << "another case is another key";
	EXPECT_EQ(PathOf(view, view.FindByPath("/Project/Data/Rock.gltf#MESH:body")), "/Project/Data/Rock.gltf#mesh:Body")
		<< "an imported sub-asset's label keeps the fold";

	// The edges by path: the pinned row resolves to its pin, the other case to no row (a dangling row reference).
	const SRecordId rifle = FindRecord(view, "/Project/Data/Weapons/Rifle.frt");
	const std::optional<SDependencyView> exact = FindDependency(view, rifle, "/Project/Data/Ammo.frt#Rifle556");
	const std::optional<SDependencyView> pinned = FindDependency(view, rifle, "/Project/Data/Ammo.frt#Slug12");
	const std::optional<SDependencyView> otherCase = FindDependency(view, rifle, "/Project/Data/Ammo.frt#rifle556");
	ASSERT_TRUE(exact.has_value() && pinned.has_value() && otherCase.has_value());
	EXPECT_EQ(exact->TargetId.SubId, MakeRowId("Rifle556"));
	EXPECT_EQ(pinned->TargetId.SubId, 0x0123456789abcdefull) << "the pin, found by the row's key";
	EXPECT_NE(otherCase->TargetId.SubId, MakeRowId("Rifle556"));
	EXPECT_EQ(query_test::Query(view, "is:broken-ref"), query_test::List({ "/Project/Data/Weapons/Rifle.frt" }))
		<< "the row it lacks";
}

TEST(QueryLookupTest, FindRowNeverAnswersWithAnImportedSubAssetByKeyOrByRowId)
{
	// A label holding ':' is an imported sub-asset's (mesh:Rock), never a row's: FindRow by key, by RowId and a name
	// target "Alias:Name#mesh:Rock" all refuse it, one rule on every path.
	const SLookupTypes types;
	CRegistryStore store;
	query_test::CommitFixture(store);
	SRegistryDelta delta;
	SRecordUpsert table = MakeTable(types, "/Project/Data/Ammo.frt", { "Rifle556" });
	table.SubEntries.push_back(
		SSubEntryDecl { "mesh:Body", 0u, reflect::core_types::Get().Mesh, ERecordFlags::None, {} });
	delta.FileUpserts.push_back(query_test::MakeFile("/Project/Data/Ammo.frt", 300u));
	delta.RecordUpserts.push_back(std::move(table));
	AddWeapon(delta, types, "/Project/Data/Rifle.frt", 20.0, 30, EDamage::Fire);
	delta.RecordUpserts.back().Edges.push_back(
		NameEdge("DataTable:Ammo#mesh:Body", EDepFlags::Row | EDepFlags::Declared));
	store.Commit(std::move(delta));
	const CRegistryView& view = store.Live();
	const SRecordId ammo = FindRecord(view, "/Project/Data/Ammo.frt");
	EXPECT_TRUE(view.FindByPath("/Project/Data/Ammo.frt#mesh:Body").has_value()) << "the sub-asset exists";
	EXPECT_FALSE(view.FindRow(ammo, FStringView("mesh:Body")).has_value());
	EXPECT_FALSE(view.FindRow(ammo, MakeSubId("mesh:Body")).has_value());
	EXPECT_FALSE(view.FindRow(FindRecord(view, "/Project/Models/SM_Rock.gltf"), FStringView("mesh:Rock")).has_value());
	const std::optional<SDependencyView> body =
		FindDependency(view, FindRecord(view, "/Project/Data/Rifle.frt"), "DataTable:Ammo#mesh:Body");
	ASSERT_TRUE(body.has_value());
	EXPECT_TRUE(HasAnyFlags(body->Flags, EDepFlags::Unresolved)) << "no row of that key";
	EXPECT_EQ(view.GetRowReferrerCount(ammo, MakeSubId("mesh:Body")), 0u) << "a sub-asset counts no row referrers";
	EXPECT_EQ(PathOf(view, view.FindRow(ammo, FStringView("Rifle556"))), "/Project/Data/Ammo.frt#Rifle556");
}

TEST(QueryLookupTest, ARowWhoseKeyIsNotItsIdIsFoundByKeyAfterARelabelACompactionAndAnAdoption)
{
	// A pinned row ($id) and a CSV row renamed through the meta (its old key's id, no pin flag) are found by their keys
	// through the side index of rows whose key is not their RowId; the index follows a relabel in place, a compaction of
	// the record tables (SUBENTRY renumbered) and an adoption of the store's image.
	const SLookupTypes types;
	CRegistryStore store;
	store.Commit(MakeMounts());
	bool bFirst = true;
	const auto commitTable = [&] (FStringView PinnedKey, FStringView RenamedKey)
	{
		SRegistryDelta delta;
		SRecordUpsert table = MakeTable(
			types, "/Project/Data/Ammo.frt", { "Rifle556", PinnedKey, RenamedKey }, PinnedKey, 0x0123456789abcdefull);
		table.SubEntries[2].SubId = MakeRowId("GoldPile");   // `SubAssets.Renamed: { "row:GoldPile": "row:<key>" }`
		if (bFirst)
		{
			delta.FileUpserts.push_back(query_test::MakeFile("/Project/Data/Ammo.frt", 300u));
			bFirst = false;
		}
		delta.RecordUpserts.push_back(std::move(table));
		store.Commit(std::move(delta));
	};
	const auto rowOf = [] (const CRegistryView& View, FStringView Key)
	{
		return PathOf(View, View.FindRow(FindRecord(View, "/Project/Data/Ammo.frt"), Key));
	};
	commitTable("Slug12", "Gold");
	EXPECT_EQ(rowOf(store.Live(), "Slug12"), "/Project/Data/Ammo.frt#Slug12");
	EXPECT_EQ(rowOf(store.Live(), "Gold"), "/Project/Data/Ammo.frt#Gold");
	EXPECT_EQ(rowOf(store.Live(), "GoldPile"), "<none>") << "the old key is no key";

	// Relabelled in place (the same SubIds): the new keys are found, the old ones are not.
	commitTable("Slug12b", "Gold2");
	EXPECT_EQ(rowOf(store.Live(), "Slug12b"), "/Project/Data/Ammo.frt#Slug12b");
	EXPECT_EQ(rowOf(store.Live(), "Gold2"), "/Project/Data/Ammo.frt#Gold2");
	EXPECT_EQ(rowOf(store.Live(), "Slug12"), "<none>");
	EXPECT_EQ(rowOf(store.Live(), "Gold"), "<none>");

	// The record tables compacted (garbage first: a table re-upserted with another structure leaves its old rows).
	SRegistryDelta other;
	AddTable(other, types, "/Project/Data/Spare.frt", { "A", "B" }, "B", 0x0000000000000042ull);
	store.Commit(std::move(other));
	SRegistryDelta restructured;
	restructured.RecordUpserts.push_back(
		MakeTable(types, "/Project/Data/Spare.frt", { "B", "C" }, "B", 0x0000000000000042ull));
	store.Commit(std::move(restructured));
	store.CompactTables();
	EXPECT_TRUE(store.GetLastCommitStats().bCompactedTables);
	EXPECT_EQ(rowOf(store.Live(), "Slug12b"), "/Project/Data/Ammo.frt#Slug12b");
	EXPECT_EQ(rowOf(store.Live(), "Gold2"), "/Project/Data/Ammo.frt#Gold2");
	EXPECT_EQ(
		PathOf(
			store.Live(), store.Live().FindRow(FindRecord(store.Live(), "/Project/Data/Spare.frt"), FStringView("B"))),
		"/Project/Data/Spare.frt#B");
	EXPECT_EQ(
		PathOf(
			store.Live(), store.Live().FindRow(FindRecord(store.Live(), "/Project/Data/Spare.frt"), FStringView("A"))),
		"<none>");

	// Adopted by a fresh store (the bulk path).
	CRegistryStore fresh;
	fresh.AdoptImage(store.Live().ExportImage({}), store.GetRevision());
	EXPECT_FALSE(fresh.GetLastCommitStats().bReplayedImage);
	EXPECT_EQ(rowOf(fresh.Live(), "Slug12b"), "/Project/Data/Ammo.frt#Slug12b");
	EXPECT_EQ(rowOf(fresh.Live(), "Gold2"), "/Project/Data/Ammo.frt#Gold2");
	EXPECT_EQ(rowOf(fresh.Live(), "Rifle556"), "/Project/Data/Ammo.frt#Rifle556");
}

TEST(QueryLookupTest, TheDemosInputMapIsFoundAsInputMapIAM_EditorThroughItsRealImporter)
{
	// The Demo template's own file (read in place) through the Document importer the registry service runs: its reflected
	// type gives the alias InputMap and makes it primary, its stem the PrimaryName.
	const CMountTable mounts = frt::test::importers::ResolveDemoMounts();
	SRegistryDelta delta = MakeMounts();
	for (const FStringView path :
		{ FStringView("/Project/Input/IAM_Editor.frt"), FStringView("/Project/Input/IA_MoveUp.frt") })
	{
		delta.FileUpserts.push_back(query_test::MakeFile(path, 100u));
		SAnalyzeResult result = frt::test::importers::AnalyzeAt(mounts, path);
		ASSERT_EQ(result.Status, EImportStatus::Analyzed) << path.ToStdString();
		AppendRecordUpsert(
			std::move(result), frt::test::importers::MakeSettings(FindImporterForFile(GetMountPathLeaf(path))), path,
			delta);
	}
	CRegistryStore store;
	store.Commit(std::move(delta));
	const CRegistryView& view = store.Live();
	EXPECT_EQ(PathOf(view, view.FindPrimary("InputMap", "IAM_Editor")), "/Project/Input/IAM_Editor.frt");
	EXPECT_EQ(PathOf(view, view.FindPrimaryText("inputmap:iam_editor")), "/Project/Input/IAM_Editor.frt");
	EXPECT_FALSE(view.FindPrimary("InputMap", "IA_MoveUp").has_value()) << "an action is not primary";
	EXPECT_EQ(Query(view, "is:primary"), List({ "/Project/Input/IAM_Editor.frt" }));
}

TEST(QueryLookupTest, APrimaryNameTheProducerGaveWinsOverTheStem)
{
	const SLookupTypes types;
	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta delta;
	AddWeapon(delta, types, "/Project/Data/W_Rifle.frt", 20.0, 30, EDamage::Fire);
	delta.RecordUpserts.back().PrimaryName = "Rifle";
	AddWeapon(delta, types, "/Project/Data/Pistol.frt", 8.0, 12, EDamage::Kinetic);
	delta.RecordUpserts.back().Edges.push_back(NameEdge("Weapon:Rifle", EDepFlags::Declared));
	store.Commit(std::move(delta));
	const CRegistryView& view = store.Live();
	EXPECT_EQ(PathOf(view, view.FindPrimary("Weapon", "Rifle")), "/Project/Data/W_Rifle.frt");
	EXPECT_FALSE(view.FindPrimary("Weapon", "W_Rifle").has_value())
		<< "the stem is the name only when the producer gave none";
	EXPECT_EQ(PathOf(view, view.FindPrimary("Weapon", "Pistol")), "/Project/Data/Pistol.frt");
	const std::optional<SDependencyView> rifle =
		FindDependency(view, FindRecord(view, "/Project/Data/Pistol.frt"), "Weapon:Rifle");
	ASSERT_TRUE(rifle.has_value());
	EXPECT_EQ(PathOf(view, rifle->To), "/Project/Data/W_Rifle.frt");

	// The producer takes the name back: the stem it falls back to names nothing the target knows.
	SRegistryDelta renamed;
	renamed.RecordUpserts.push_back(MakeWeapon(types, "/Project/Data/W_Rifle.frt", 20.0, 30, EDamage::Fire));
	store.Commit(std::move(renamed));
	EXPECT_EQ(PathOf(store.Live(), store.Live().FindPrimary("Weapon", "W_Rifle")), "/Project/Data/W_Rifle.frt");
	EXPECT_TRUE(HasAnyFlags(
		FindDependency(store.Live(), FindRecord(store.Live(), "/Project/Data/Pistol.frt"), "Weapon:Rifle")->Flags,
		EDepFlags::Unresolved));
}

TEST(QueryLookupTest, AnInputMapIsFoundByItsAliasAndThePrimaryNameItsImporterGaveIt)
{
	CRegistryStore store;
	query_test::CommitFixture(store);
	const CRegistryView& view = store.Live();
	EXPECT_EQ(PathOf(view, view.FindPrimary("InputMap", "IMC_Default")), "/Project/Input/IMC_Default.frtinputmap");
	EXPECT_EQ(PathOf(view, view.FindPrimary("inputmap", "imc_default")), "/Project/Input/IMC_Default.frtinputmap");
	EXPECT_FALSE(view.FindPrimary("InputMap", "IA_Jump").has_value()) << "actions are not primary";
	EXPECT_FALSE(view.FindPrimary("DataTable", "DT_Ammo").has_value())
		<< "a schema-free frt.Unknown record has no alias";
}

TEST(QueryLookupTest, TwoAssetsWithOneAliasAndNameAreBothNAME001AndNeitherResolvesUntilOneGoes)
{
	const SLookupTypes types;
	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta first;
	AddWeapon(first, types, "/Project/Data/A/Rifle.frt", 20.0, 30, EDamage::Fire);
	first.RecordUpserts.back().Edges.push_back(NameEdge("Weapon:Rifle", EDepFlags::Declared));
	first.RecordUpserts.back().Edges.back().FieldPath = "Upgrade";
	store.Commit(std::move(first));
	EXPECT_TRUE(store.Live().FindPrimary("Weapon", "Rifle").has_value());

	// A second Rifle in another folder, spelled in another case: a duplicate under the fold.
	SRegistryDelta second;
	AddWeapon(second, types, "/Project/Data/B/rifle.frt", 25.0, 10, EDamage::Shock);
	store.Commit(std::move(second));
	{
		const CRegistryView& view = store.Live();
		EXPECT_FALSE(view.FindPrimary("Weapon", "Rifle").has_value());
		const std::vector<SDiagnostic> a = GetDiagnostics(view, FindRecord(view, "/Project/Data/A/Rifle.frt"), Name001);
		const std::vector<SDiagnostic> b = GetDiagnostics(view, FindRecord(view, "/Project/Data/B/rifle.frt"), Name001);
		ASSERT_EQ(a.size(), 1u);
		ASSERT_EQ(b.size(), 1u);
		EXPECT_EQ(a[0].Severity, ESeverity::Error);
		EXPECT_TRUE(a[0].Message.View().Contains("/Project/Data/B/rifle.frt")) << a[0].Message.CStr();
		EXPECT_TRUE(b[0].Message.View().Contains("/Project/Data/A/Rifle.frt")) << b[0].Message.CStr();
		SAssetData data;
		ASSERT_TRUE(view.GetRecord(FindRecord(view, "/Project/Data/A/Rifle.frt"), data));
		EXPECT_TRUE(HasAnyFlags(data.Flags, ERecordFlags::HasProblems));
		const std::optional<SDependencyView> self =
			FindDependency(view, FindRecord(view, "/Project/Data/A/Rifle.frt"), "Weapon:Rifle");
		ASSERT_TRUE(self.has_value());
		EXPECT_TRUE(HasAnyFlags(self->Flags, EDepFlags::Unresolved)) << "a duplicate name resolves nowhere";
		EXPECT_EQ(Query(view, "is:problem type:Lookup.Weapon").size(), 2u);
		EXPECT_TRUE(QueryError(view, "ref:Weapon:Rifle").Message.View().Contains("NAME001"));
	}

	// One goes: the other resolves again and loses its NAME001; the name target follows.
	SRegistryDelta remove;
	remove.RecordRemoves.push_back("/Project/Data/B/rifle.frt");
	remove.FileRemoves.push_back("/Project/Data/B/rifle.frt");
	store.Commit(std::move(remove));
	const CRegistryView& view = store.Live();
	EXPECT_EQ(PathOf(view, view.FindPrimary("Weapon", "Rifle")), "/Project/Data/A/Rifle.frt");
	EXPECT_TRUE(GetDiagnostics(view, FindRecord(view, "/Project/Data/A/Rifle.frt"), Name001).empty());
	const std::optional<SDependencyView> self =
		FindDependency(view, FindRecord(view, "/Project/Data/A/Rifle.frt"), "Weapon:Rifle");
	ASSERT_TRUE(self.has_value());
	EXPECT_FALSE(HasAnyFlags(self->Flags, EDepFlags::Unresolved));
	EXPECT_EQ(PathOf(view, self->To), "/Project/Data/A/Rifle.frt");
	EXPECT_TRUE(Query(view, "is:problem type:Lookup.Weapon").empty());
}

TEST(QueryLookupTest, AReferenceByANameThatSeveralAssetsHaveSaysHowManyAndWhichProblemTellsMore)
{
	const SLookupTypes types;
	CRegistryStore store;
	store.Commit(MakeMounts());
	store.CompleteInitialScan();
	const auto messages = [&store]
	{
		std::vector<FString> lines;
		const CRegistryView& view = store.Live();
		for (const SDiagnostic& problem : GetDiagnostics(view, FindRecord(view, "/Project/Data/Flamer.frt"), kRef001))
		{
			lines.push_back(problem.Message);
		}
		return lines;
	};
	SRegistryDelta delta;
	AddWeapon(delta, types, "/Project/Data/A/Rifle.frt", 20.0, 30, EDamage::Fire);
	AddTable(delta, types, "/Project/Data/A/Ammo.frt", { "Rifle" });
	AddWeapon(delta, types, "/Project/Data/Flamer.frt", 30.0, 100, EDamage::Fire);
	delta.RecordUpserts.back().Edges = {
		NameEdge("Weapon:rifle"), NameEdge("DataTable:Ammo#Rifle"), NameEdge("Weapon:Musket")
	};
	store.Commit(std::move(delta));
	EXPECT_EQ(messages(), (std::vector<FString> { "reference 'Weapon:Musket' resolves to nothing" }));

	SRegistryDelta twins;
	AddWeapon(twins, types, "/Project/Data/B/Rifle.frt", 25.0, 10, EDamage::Shock);
	twins.RecordUpserts.back().FormerNames = { FString("Musket") };
	AddTable(twins, types, "/Project/Data/B/Ammo.frt", { "Rifle" });
	AddWeapon(twins, types, "/Project/Data/Carbine.frt", 25.0, 10, EDamage::Shock);
	twins.RecordUpserts.back().FormerNames = { FString("Musket") };
	store.Commit(std::move(twins));
	EXPECT_EQ(
		messages(),
		(std::vector<FString> {
			"reference 'Weapon:rifle' resolves to nothing: 2 assets are named 'Weapon:rifle' (NAME001)",
			"reference 'DataTable:Ammo#Rifle' resolves to nothing: 2 assets are named 'DataTable:Ammo' (NAME001)",
			"reference 'Weapon:Musket' resolves to nothing: 2 assets had the name 'Weapon:Musket' before (NAME003)"
		}));

	SRegistryDelta third;
	AddWeapon(third, types, "/Project/Data/C/Rifle.frt", 25.0, 10, EDamage::Shock);
	third.FileRemoves = { FString("/Project/Data/B/Ammo.frt"), FString("/Project/Data/Carbine.frt") };
	store.Commit(std::move(third));
	EXPECT_EQ(
		messages(),
		(std::vector<FString> {
			"reference 'Weapon:rifle' resolves to nothing: 3 assets are named 'Weapon:rifle' (NAME001)"
		}));

	SRegistryDelta none;
	none.FileRemoves = {
		FString("/Project/Data/A/Rifle.frt"), FString("/Project/Data/B/Rifle.frt"), FString("/Project/Data/C/Rifle.frt")
	};
	store.Commit(std::move(none));
	EXPECT_EQ(
		messages(),
		(std::vector<FString> {
			"reference 'Weapon:rifle' resolves to nothing", "reference 'Weapon:Musket' resolves to nothing"
		}));
}


// A model whose buffer is not there is as broken as one whose picture is not. (Fails when only references count.)
TEST(QueryLookupTest, AModelWithoutTheFileThatItNeedsIsABrokenReference)
{
	CRegistryStore store;
	SRegistryDelta delta = MakeMounts();
	const auto addModel =
		[&delta] (FStringView Path, std::vector<FString> Companions, FStringView Importer = "Model.Gltf")
	{
		delta.FileUpserts.push_back(query_test::MakeFile(Path, 100u));
		SRecordUpsert model = query_test::MakeRecord(Path, reflect::core_types::Get().Model, Importer);
		model.Companions = std::move(Companions);
		delta.RecordUpserts.push_back(std::move(model));
	};
	addModel("/Project/Качка.gltf", { "/Project/Качка.bin" });
	addModel("/Project/Дім.gltf", { "/Project/Дім.bin", "/Project/%D0%94%D1%96%D0%BC.bin" });
	addModel("/Project/Куб.gltf", {});
	addModel("/Project/Сцена.blend", { "/Project/Дощ.wav" }, "Model.Blender");   // exported without the sound as well
	store.Commit(std::move(delta));
	EXPECT_EQ(Query(store.Live(), "is:broken-ref"), List({ "/Project/Дім.gltf", "/Project/Качка.gltf" }));

	SRegistryDelta files;
	files.FileUpserts.push_back(query_test::MakeFile("/Project/%D0%94%D1%96%D0%BC.bin", 4u));
	store.Commit(std::move(files));
	EXPECT_EQ(Query(store.Live(), "is:broken-ref"), List({ "/Project/Качка.gltf" })) << "either spelling is the file";
	SRegistryDelta last;
	last.FileUpserts.push_back(query_test::MakeFile("/Project/Качка.bin", 4u));
	store.Commit(std::move(last));
	EXPECT_TRUE(Query(store.Live(), "is:broken-ref").empty());
}


// ---------------- Name targets and referrer counts ----------------

TEST(QueryLookupTest, ANameTargetResolvesWhenItsTableAndRowAppearAndFollowsTheRowAwayAndBack)
{
	const SLookupTypes types;
	CRegistryStore store;
	store.Commit(MakeMounts());

	// The weapon first: its row target waits, Unresolved (is:broken-ref).
	SRegistryDelta weapon;
	AddWeapon(weapon, types, "/Project/Data/Rifle.frt", 20.0, 30, EDamage::Fire);
	weapon.RecordUpserts.back().Edges.push_back(
		NameEdge("DataTable:Ammo#Rifle556", EDepFlags::Row | EDepFlags::Declared));
	store.Commit(std::move(weapon));
	const auto rifleAmmo = [&]
	{
		return FindDependency(
			store.Live(), FindRecord(store.Live(), "/Project/Data/Rifle.frt"), "DataTable:Ammo#Rifle556");
	};
	ASSERT_TRUE(rifleAmmo().has_value());
	EXPECT_TRUE(HasAnyFlags(rifleAmmo()->Flags, EDepFlags::Unresolved));
	EXPECT_TRUE(rifleAmmo()->bNameTarget);
	EXPECT_EQ(Query(store.Live(), "is:broken-ref"), List({ "/Project/Data/Rifle.frt" }));

	// The table comes: the target resolves to the row; the row counts one referrer.
	SRegistryDelta table;
	AddTable(table, types, "/Project/Data/Ammo.frt", { "Rifle556", "Pistol9mm" });
	store.Commit(std::move(table));
	ASSERT_FALSE(HasAnyFlags(rifleAmmo()->Flags, EDepFlags::Unresolved));
	EXPECT_EQ(PathOf(store.Live(), rifleAmmo()->To), "/Project/Data/Ammo.frt#Rifle556");
	EXPECT_TRUE(Query(store.Live(), "is:broken-ref").empty());
	const auto referrers = [&] (FStringView Key)
	{
		const CRegistryView& view = store.Live();
		const std::optional<SRecordId> row = view.FindRow(FindRecord(view, "/Project/Data/Ammo.frt"), Key);
		return row ? view.GetRowReferrerCount(*row) : ~0u;
	};
	EXPECT_EQ(referrers("Rifle556"), 1u);
	EXPECT_EQ(referrers("Pistol9mm"), 0u);
	EXPECT_EQ(Query(store.Live(), "ref:DataTable:Ammo#Rifle556"), List({ "/Project/Data/Rifle.frt" }));

	// The row goes (the table re-analyzed without it): Unresolved again, its count 0 under its RowId.
	SRegistryDelta without;
	without.RecordUpserts.push_back(MakeTable(types, "/Project/Data/Ammo.frt", { "Pistol9mm" }));
	store.Commit(std::move(without));
	EXPECT_TRUE(HasAnyFlags(rifleAmmo()->Flags, EDepFlags::Unresolved));
	EXPECT_EQ(
		store.Live().GetRowReferrerCount(FindRecord(store.Live(), "/Project/Data/Ammo.frt"), MakeRowId("Rifle556")),
		0u);

	// Back: resolved, counted.
	SRegistryDelta back;
	back.RecordUpserts.push_back(MakeTable(types, "/Project/Data/Ammo.frt", { "Rifle556", "Pistol9mm" }));
	store.Commit(std::move(back));
	EXPECT_FALSE(HasAnyFlags(rifleAmmo()->Flags, EDepFlags::Unresolved));
	EXPECT_EQ(referrers("Rifle556"), 1u);

	// The table goes: Unresolved; a table of that name elsewhere takes the target over.
	SRegistryDelta move;
	move.RecordRemoves.push_back("/Project/Data/Ammo.frt");
	move.FileRemoves.push_back("/Project/Data/Ammo.frt");
	AddTable(move, types, "/Project/Data/Moved/Ammo.frt", { "Rifle556" });
	store.Commit(std::move(move));
	EXPECT_FALSE(HasAnyFlags(rifleAmmo()->Flags, EDepFlags::Unresolved));
	EXPECT_EQ(PathOf(store.Live(), rifleAmmo()->To), "/Project/Data/Moved/Ammo.frt#Rifle556");
	const CRegistryView& view = store.Live();
	EXPECT_EQ(
		view.GetRowReferrerCount(
			*view.FindRow(FindRecord(view, "/Project/Data/Moved/Ammo.frt"), FStringView("Rifle556"))),
		1u);
}

TEST(QueryLookupTest, EachRecordOrRowThatReferencesATableRowCountsOnceAndTheCountsSurviveASnapshotLoad)
{
	const SLookupTypes types;
	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta delta;
	AddTable(delta, types, "/Project/Data/Ammo.frt", { "Rifle556", "Pistol9mm" });
	const SAssetId ammo { MakeProvisionalGuid("/Project/Data/Ammo.frt"), 0u };
	const auto rowEdge = [&] (FStringView Key, EDepFlags Flags, uint64 FromSub = 0u)
	{
		SEdgeDecl edge;
		edge.Target = SAssetId { ammo.Guid, MakeRowId(Key) };
		edge.TargetPath = "/Project/Data/Ammo.frt";
		edge.Flags = Flags | EDepFlags::Row | EDepFlags::Declared;
		edge.FromSub = FromSub;
		return edge;
	};
	// Rifle: a hard and a soft edge to one row (one referrer), and a name edge to the other row.
	AddWeapon(delta, types, "/Project/Data/Rifle.frt", 20.0, 30, EDamage::Fire);
	delta.RecordUpserts.back().Edges = {
		rowEdge("Rifle556", EDepFlags::Hard), rowEdge("Rifle556", EDepFlags {}), NameEdge("DataTable:Ammo#Pistol9mm")
	};
	// Pistol: one edge.
	AddWeapon(delta, types, "/Project/Data/Pistol.frt", 8.0, 12, EDamage::Kinetic);
	delta.RecordUpserts.back().Edges = { rowEdge("Rifle556", EDepFlags {}) };
	// A loadout table whose two rows each reference Rifle556: two referrers (sub-entries count apiece).
	SRecordUpsert loadouts = MakeTable(types, "/Project/Data/Loadouts.frt", { "Sniper", "Scout" });
	loadouts.Edges = {
		rowEdge("Rifle556", EDepFlags {}, MakeRowId("Sniper")), rowEdge("Rifle556", EDepFlags {}, MakeRowId("Scout"))
	};
	delta.FileUpserts.push_back(query_test::MakeFile("/Project/Data/Loadouts.frt", 300u));
	delta.RecordUpserts.push_back(std::move(loadouts));
	// A plain soft reference to the table file itself names no row.
	AddWeapon(delta, types, "/Project/Data/Knife.frt", 3.0, 0, EDamage::Kinetic);
	delta.RecordUpserts.back().Edges = { registry_test::MakePathEdge("/Project/Data/Ammo.frt", EDepFlags::Declared) };
	store.Commit(std::move(delta));

	const auto counts = [] (const CRegistryView& View)
	{
		const SRecordId table = FindRecord(View, "/Project/Data/Ammo.frt");
		return std::pair(
			View.GetRowReferrerCount(*View.FindRow(table, FStringView("Rifle556"))),
			View.GetRowReferrerCount(*View.FindRow(table, FStringView("Pistol9mm"))));
	};
	EXPECT_EQ(counts(store.Live()), std::pair(4u, 1u));
	EXPECT_EQ(store.Live().GetRowReferrerCount(FindRecord(store.Live(), "/Project/Data/Ammo.frt")), 0u)
		<< "a table record is no row";

	// A referrer re-analyzed with fewer edges, another removed.
	SRegistryDelta edit;
	edit.RecordUpserts.push_back(MakeWeapon(types, "/Project/Data/Rifle.frt", 20.0, 30, EDamage::Fire));
	edit.RecordRemoves.push_back("/Project/Data/Pistol.frt");
	store.Commit(std::move(edit));
	EXPECT_EQ(counts(store.Live()), std::pair(2u, 0u));

	// An image of the store adopted by a fresh one (the bulk path) and replayed into a non-empty one count the same.
	CRegistryStore fresh;
	fresh.AdoptImage(store.Live().ExportImage({}), store.GetRevision());
	EXPECT_FALSE(fresh.GetLastCommitStats().bReplayedImage);
	EXPECT_EQ(counts(fresh.Live()), std::pair(2u, 0u));
	EXPECT_EQ(PathOf(fresh.Live(), fresh.Live().FindPrimary("DataTable", "Loadouts")), "/Project/Data/Loadouts.frt");
	CRegistryStore replayed;
	replayed.Commit(MakeMounts());
	replayed.AdoptImage(store.Live().ExportImage({}), store.GetRevision());
	EXPECT_TRUE(replayed.GetLastCommitStats().bReplayedImage);
	EXPECT_EQ(counts(replayed.Live()), std::pair(2u, 0u));
	EXPECT_EQ(registry_test::Dump(fresh.Live()), registry_test::Dump(replayed.Live()));
}

TEST(QueryLookupTest, ADuplicateNameInAnAdoptedImageIsNAME001ThereToo)
{
	const SLookupTypes types;
	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta delta;
	AddWeapon(delta, types, "/Project/Data/A/Rifle.frt", 20.0, 30, EDamage::Fire);
	AddWeapon(delta, types, "/Project/Data/B/Rifle.frt", 25.0, 10, EDamage::Shock);
	AddWeapon(delta, types, "/Project/Data/Flamer.frt", 30.0, 100, EDamage::Fire);
	delta.RecordUpserts.back().Edges.push_back(NameEdge("Weapon:Rifle", EDepFlags::Declared));
	store.Commit(std::move(delta));
	CRegistryStore fresh;
	fresh.AdoptImage(store.Live().ExportImage({}), store.GetRevision());
	EXPECT_FALSE(fresh.GetLastCommitStats().bReplayedImage);
	{
		const CRegistryView& view = fresh.Live();
		EXPECT_FALSE(view.FindPrimary("Weapon", "Rifle").has_value());
		EXPECT_EQ(GetDiagnostics(view, FindRecord(view, "/Project/Data/A/Rifle.frt"), Name001).size(), 1u);
		EXPECT_EQ(GetDiagnostics(view, FindRecord(view, "/Project/Data/B/Rifle.frt"), Name001).size(), 1u);
		EXPECT_TRUE(HasAnyFlags(
			FindDependency(view, FindRecord(view, "/Project/Data/Flamer.frt"), "Weapon:Rifle")->Flags,
			EDepFlags::Unresolved));
	}

	// One of the adopted pair goes: the other resolves, loses its NAME001, and the name target follows.
	SRegistryDelta remove;
	remove.RecordRemoves.push_back("/Project/Data/B/Rifle.frt");
	remove.FileRemoves.push_back("/Project/Data/B/Rifle.frt");
	fresh.Commit(std::move(remove));
	const CRegistryView& view = fresh.Live();
	EXPECT_EQ(PathOf(view, view.FindPrimary("Weapon", "Rifle")), "/Project/Data/A/Rifle.frt");
	EXPECT_TRUE(GetDiagnostics(view, FindRecord(view, "/Project/Data/A/Rifle.frt"), Name001).empty());
	const std::optional<SDependencyView> rifle =
		FindDependency(view, FindRecord(view, "/Project/Data/Flamer.frt"), "Weapon:Rifle");
	ASSERT_TRUE(rifle.has_value());
	EXPECT_FALSE(HasAnyFlags(rifle->Flags, EDepFlags::Unresolved));
	EXPECT_EQ(PathOf(view, rifle->To), "/Project/Data/A/Rifle.frt");
}

TEST(QueryLookupTest, APrimaryNameThatAppearsWhenItsTypeBindsResolvesItsNameTargetsAndReportsNAME001)
{
	// Weapons whose type this process lacks (a journal or snapshot of another module's records): pending, frt.Unknown,
	// no alias, so no primary name; their name targets wait Unresolved. The type registers and the store binds them
	// (RefreshAllTypeTables): the primary names appear in that type commit, the name targets resolve, and two weapons
	// with one name are NAME001 there and then.
	const uint64 schema = [&]
	{
		const SLookupTypes types;
		return ComputeTagSchemaHash(types.Weapon);
	}();
	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta delta;
	const auto addPending = [&] (FStringView Path, std::vector<SEdgeDecl> Edges)
	{
		delta.FileUpserts.push_back(query_test::MakeFile(Path, 100u));
		SRecordUpsert record = query_test::MakeRecord(Path, reflect::InvalidTypeId, "Document");
		record.Pending = SPendingType { "Lookup.Weapon", schema };
		record.AssetType = EAssetTypeIndex::DataAsset;
		record.Tags = { query_test::Int("Price", 100), STagDecl { "Damage", STagValue::FromDouble(10.0) } };
		record.Edges = std::move(Edges);
		delta.RecordUpserts.push_back(std::move(record));
	};
	addPending("/Project/Data/Rifle.frt", {});
	addPending("/Project/Data/A/Pistol.frt", {});
	addPending("/Project/Data/B/Pistol.frt", {});
	addPending(
		"/Project/Data/Flamer.frt",
		{ NameEdge("Weapon:Rifle", EDepFlags::Declared), NameEdge("Weapon:Pistol", EDepFlags::Declared) });
	store.Commit(std::move(delta));
	const auto dependency = [&] (FStringView Text)
	{
		return FindDependency(store.Live(), FindRecord(store.Live(), "/Project/Data/Flamer.frt"), Text);
	};
	EXPECT_EQ(store.GetPendingCount(), 4u);
	EXPECT_FALSE(store.Live().FindPrimary("Weapon", "Rifle").has_value());
	ASSERT_TRUE(dependency("Weapon:Rifle").has_value());
	EXPECT_TRUE(HasAnyFlags(dependency("Weapon:Rifle")->Flags, EDepFlags::Unresolved));
	EXPECT_TRUE(GetDiagnostics(store.Live(), FindRecord(store.Live(), "/Project/Data/A/Pistol.frt"), Name001).empty());

	const SLookupTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	EXPECT_EQ(store.RefreshAllTypeTables().Bound, 4u);
	EXPECT_GE(store.GetLastCommitStats().TargetsResolved, 2u) << "the type commit re-resolved the names that appeared";
	const CRegistryView& view = store.Live();
	EXPECT_EQ(PathOf(view, view.FindPrimary("Weapon", "Rifle")), "/Project/Data/Rifle.frt");
	ASSERT_FALSE(HasAnyFlags(dependency("Weapon:Rifle")->Flags, EDepFlags::Unresolved));
	EXPECT_EQ(PathOf(view, dependency("Weapon:Rifle")->To), "/Project/Data/Rifle.frt");
	EXPECT_FALSE(view.FindPrimary("Weapon", "Pistol").has_value());
	EXPECT_TRUE(HasAnyFlags(dependency("Weapon:Pistol")->Flags, EDepFlags::Unresolved))
		<< "a duplicate resolves nowhere";
	EXPECT_EQ(GetDiagnostics(view, FindRecord(view, "/Project/Data/A/Pistol.frt"), Name001).size(), 1u);
	EXPECT_EQ(GetDiagnostics(view, FindRecord(view, "/Project/Data/B/Pistol.frt"), Name001).size(), 1u);
	EXPECT_EQ(Query(view, "ref:Weapon:Rifle"), List({ "/Project/Data/Flamer.frt" }));
}

// The game's module is missing or does not build: which assets have its names cannot be known, and no reference by one is wrong.
TEST(QueryLookupTest, AReferenceByANameOfAMissingModuleIsReportedOnceItsTypesAreThere)
{
	const uint64 schema = [&]
	{
		const SLookupTypes types;
		return ComputeTagSchemaHash(types.Weapon);
	}();
	for (const bool bScanFirst : { true, false })
	{
		SCOPED_TRACE(bScanFirst);
		CRegistryStore store;
		store.Commit(MakeMounts());
		if (bScanFirst)
		{
			store.CompleteInitialScan();
		}
		SRegistryDelta delta;
		delta.FileUpserts.push_back(query_test::MakeFile("/Project/Data/Flamer.frt", 100u));
		SRecordUpsert flamer = query_test::MakeRecord("/Project/Data/Flamer.frt", reflect::InvalidTypeId, "Document");
		flamer.Pending = SPendingType { "Lookup.Weapon", schema };
		flamer.AssetType = EAssetTypeIndex::DataAsset;
		flamer.Edges = { NameEdge("Weapon:Rifle"), NameEdge("DataTable:Nothing"), NameEdge("Weapn:Flamer") };
		delta.RecordUpserts.push_back(std::move(flamer));
		store.Commit(std::move(delta));
		if (!bScanFirst)
		{
			store.CompleteInitialScan();
		}
		const auto messages = [&store]
		{
			std::vector<FString> lines;
			const CRegistryView& view = store.Live();
			for (const SDiagnostic& problem :
				GetDiagnostics(view, FindRecord(view, "/Project/Data/Flamer.frt"), kRef001))
			{
				lines.push_back(problem.Message);
			}
			return lines;
		};
		EXPECT_EQ(messages(), (std::vector<FString> { "reference 'DataTable:Nothing' resolves to nothing" }))
			<< "the alias of a type that is there";

		const SLookupTypes types;
		ASSERT_TRUE(types.Types.IsRegistered());
		EXPECT_EQ(store.RefreshAllTypeTables().Bound, 1u);
		EXPECT_EQ(
			messages(),
			(std::vector<FString> {
				"reference 'Weapon:Rifle' resolves to nothing", "reference 'DataTable:Nothing' resolves to nothing",
				"reference 'Weapn:Flamer' resolves to nothing"
			}));
	}
}

TEST(QueryLookupTest, AValueOnlyReAnalysisOfATableReResolvesNoNameTargetAndCollectsNoRowReferences)
{
	// A table that name targets point into, re-analyzed with one row's value changed (the 5k-row table edit's shape):
	// its primary name and row keys are the same, so the commit re-resolves none of the targets and walks no record's
	// edges for row references (SRegistryCommitStats); the counts stay. A renamed row makes both happen again.
	const SLookupTypes types;
	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta delta;
	AddTable(delta, types, "/Project/Data/Ammo.frt", { "Rifle556", "Pistol9mm", "Slug12" });
	AddWeapon(delta, types, "/Project/Data/Rifle.frt", 20.0, 30, EDamage::Fire);
	delta.RecordUpserts.back().Edges = { NameEdge("DataTable:Ammo#Rifle556", EDepFlags::Row | EDepFlags::Declared) };
	AddWeapon(delta, types, "/Project/Data/Pistol.frt", 8.0, 12, EDamage::Kinetic);
	delta.RecordUpserts.back().Edges = { NameEdge("DataTable:Ammo#Pistol9mm", EDepFlags::Row | EDepFlags::Declared) };
	AddWeapon(delta, types, "/Project/Data/Shotgun.frt", 40.0, 8, EDamage::Kinetic);
	delta.RecordUpserts.back().Edges = { NameEdge("DataTable:Ammo#Shell12", EDepFlags::Row | EDepFlags::Declared) };   // dangling
	store.Commit(std::move(delta));
	const auto referrers = [&] (FStringView Key)
	{
		const CRegistryView& view = store.Live();
		return view.GetRowReferrerCount(FindRecord(view, "/Project/Data/Ammo.frt"), MakeRowId(Key));
	};
	EXPECT_EQ(referrers("Rifle556"), 1u);
	EXPECT_EQ(referrers("Pistol9mm"), 1u);

	SRegistryDelta edit;
	SRecordUpsert table = MakeTable(types, "/Project/Data/Ammo.frt", { "Rifle556", "Pistol9mm", "Slug12" });
	table.SubEntries[1].Tags[0] = query_test::Int("Damage", 99);
	edit.RecordUpserts.push_back(std::move(table));
	store.Commit(std::move(edit));
	EXPECT_EQ(store.GetLastCommitStats().TargetsResolved, 0u);
	EXPECT_EQ(store.GetLastCommitStats().RowReferenceRecords, 0u);
	EXPECT_EQ(Query(store.Live(), "rows table:Ammo Damage=99"), List({ "/Project/Data/Ammo.frt#Pistol9mm" }));
	EXPECT_EQ(referrers("Rifle556"), 1u);
	EXPECT_EQ(referrers("Pistol9mm"), 1u);
	EXPECT_EQ(Query(store.Live(), "is:broken-ref"), List({ "/Project/Data/Shotgun.frt" }));

	// A weapon's value edited: no target of its own changes either.
	SRegistryDelta weapon;
	weapon.RecordUpserts.push_back(MakeWeapon(types, "/Project/Data/Rifle.frt", 21.0, 30, EDamage::Fire));
	weapon.RecordUpserts.back().Edges = { NameEdge("DataTable:Ammo#Rifle556", EDepFlags::Row | EDepFlags::Declared) };
	store.Commit(std::move(weapon));
	EXPECT_EQ(store.GetLastCommitStats().TargetsResolved, 0u);
	EXPECT_EQ(store.GetLastCommitStats().RowReferenceRecords, 0u);

	// A row renamed (Shell12 appears, Pistol9mm goes): the table's targets look again and follow.
	SRegistryDelta renamed;
	renamed.RecordUpserts.push_back(MakeTable(types, "/Project/Data/Ammo.frt", { "Rifle556", "Shell12", "Slug12" }));
	store.Commit(std::move(renamed));
	EXPECT_EQ(store.GetLastCommitStats().TargetsResolved, 3u);
	EXPECT_EQ(referrers("Pistol9mm"), 0u);
	EXPECT_EQ(referrers("Shell12"), 1u);
	EXPECT_EQ(Query(store.Live(), "is:broken-ref"), List({ "/Project/Data/Pistol.frt" }));
}


// ---------------- Text queries ----------------


namespace
{
// The fixture plus the file's typed records: three weapons, a sword, an item, a table of three rows, two gadgets.
void CommitTyped (CRegistryStore& Store, const SLookupTypes& Types)
{
	query_test::CommitFixture(Store);
	SRegistryDelta delta;
	AddWeapon(delta, Types, "/Project/Data/Weapons/Rifle.frt", 20.0, 30, EDamage::Fire);
	AddWeapon(delta, Types, "/Project/Data/Weapons/Pistol.frt", 8.0, 12, EDamage::Kinetic, 25.5);
	AddWeapon(delta, Types, "/Project/Data/Weapons/Flamer.frt", 30.0, 100, EDamage::Fire);
	delta.RecordUpserts.back().Edges.push_back(
		NameEdge("DataTable:Ammo#Rifle556", EDepFlags::Row | EDepFlags::Declared));
	delta.RecordUpserts.back().Edges.push_back(NameEdge("Weapon:Rifle", EDepFlags::Declared));
	delta.FileUpserts.push_back(query_test::MakeFile("/Project/Data/Swords/Katana.frt", 90u));
	SRecordUpsert sword = query_test::MakeRecord("/Project/Data/Swords/Katana.frt", Types.Sword, "Document");
	sword.Tags = { query_test::Int("Price", 100), STagDecl { "Edge", STagValue::FromDouble(9.5) } };   // a weapon's price
	delta.RecordUpserts.push_back(std::move(sword));
	delta.FileUpserts.push_back(query_test::MakeFile("/Project/Data/Coin.frt", 10u));
	SRecordUpsert item = query_test::MakeRecord("/Project/Data/Coin.frt", Types.Item, "Document");
	item.Tags = { query_test::Int("Price", 1) };
	delta.RecordUpserts.push_back(std::move(item));
	AddTable(delta, Types, "/Project/Data/Ammo.frt", { "Rifle556", "Pistol9mm", "Slug12" });
	for (const auto& [path, type] : {
		std::pair(FStringView("/Project/Data/Gadgets/Drone.frt"), test::CScopedTestTypes::Find<lookuptest::SGadgetA>()),
		std::pair(FStringView("/Project/Data/Gadgets/Mine.frt"), test::CScopedTestTypes::Find<lookuptest::SGadgetB>())
	})
	{
		delta.FileUpserts.push_back(query_test::MakeFile(path, 20u));
		SRecordUpsert gadget = query_test::MakeRecord(path, type, "Document");
		gadget.Tags = { query_test::Int("Charges", 3) };
		delta.RecordUpserts.push_back(std::move(gadget));
	}
	Store.Commit(std::move(delta));
}
}


TEST(QueryLookupTest, EnumTagsCompareByTheirEntriesNamesAndShowThemInResultColumns)
{
	const SLookupTypes types;
	CRegistryStore store;
	CommitTyped(store, types);
	const CRegistryView& view = store.Live();
	const std::vector<FString> fire = List({ "/Project/Data/Weapons/Flamer.frt", "/Project/Data/Weapons/Rifle.frt" });
	EXPECT_EQ(Query(view, "DamageType=Fire"), fire);
	EXPECT_EQ(Query(view, "DamageType:fire"), fire) << "under the portable fold";
	EXPECT_EQ(Query(view, "DamageType!=Fire"), List({ "/Project/Data/Weapons/Pistol.frt" }));
	EXPECT_EQ(Query(view, "DamageType in (Kinetic, Shock)"), List({ "/Project/Data/Weapons/Pistol.frt" }));
	EXPECT_EQ(Query(view, "DamageType=1"), fire) << "numbers still compare";
	const SDiagnostic error = QueryError(view, "Damage>0 DamageType=Plasma");
	EXPECT_EQ(error.Column, 10u);
	EXPECT_TRUE(error.Message.View().Contains("Kinetic, Fire, Shock")) << error.Message.CStr();
	EXPECT_EQ(
		Query(view, "rows Kind=Fire"), List({ "/Project/Data/Ammo.frt#Pistol9mm", "/Project/Data/Ammo.frt#Slug12" }));

	const SRecordId rifle = FindRecord(view, "/Project/Data/Weapons/Rifle.frt");
	EXPECT_EQ(FormatColumnValues(view, rifle, "DamageType"), "Fire");
	EXPECT_EQ(FormatColumnValues(view, rifle, "damagetype"), "Fire");
#if FRT_WITH_EDITOR_DATA
	EXPECT_EQ(FormatColumnValues(view, FindRecord(view, "/Project/Data/Weapons/Pistol.frt"), "Range"), "25.5 m")
		<< "a field's unit is editor data";
#else
	EXPECT_EQ(FormatColumnValues(view, FindRecord(view, "/Project/Data/Weapons/Pistol.frt"), "Range"), "25.5");
#endif
	EXPECT_EQ(FormatColumnValues(view, rifle, "Rounds"), "30");
}

TEST(QueryLookupTest, AnEnumNameComparesWithinEachTypesOwnEnumWhenTwoTypesShareTheKey)
{
	// Lookup.AmmoRow.Kind (Kinetic, Fire, Shock) and Lookup.PerkRow.Kind (Common, Epic), both with rows: a name one
	// enum lacks drops that type instead of failing the query; only a name no type has fails, naming the first enum.
	const SLookupTypes types;
	const test::CScopedTestTypes perks { test::TypeDescOf<lookuptest::SPerkRow>() };
	ASSERT_TRUE(perks.IsRegistered());
	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta delta;
	AddTable(delta, types, "/Project/Data/Ammo.frt", { "Rifle556", "Pistol9mm" });
	delta.FileUpserts.push_back(query_test::MakeFile("/Project/Data/Perks.frt", 100u));
	SRecordUpsert perkTable =
		query_test::MakeRecord("/Project/Data/Perks.frt", reflect::core_types::Get().DataTable, "Document");
	for (const auto& [key, grade] : { std::pair(FStringView("Sprint"), 0u), std::pair(FStringView("Cloak"), 1u) })
	{
		STagValue kind;
		kind.Type = ETagType::Enum;
		kind.Bits = grade;
		perkTable.SubEntries.push_back(SSubEntryDecl {
			FString(key),
			MakeRowId(key),
			test::CScopedTestTypes::Find<lookuptest::SPerkRow>(),
			ERecordFlags::None,
			{ STagDecl { "Kind", kind } }
		});
	}
	delta.RecordUpserts.push_back(std::move(perkTable));
	store.Commit(std::move(delta));
	const CRegistryView& view = store.Live();
	EXPECT_EQ(Query(view, "rows Kind=Epic"), List({ "/Project/Data/Perks.frt#Cloak" }));
	EXPECT_EQ(Query(view, "rows Kind=Fire"), List({ "/Project/Data/Ammo.frt#Pistol9mm" }));
	EXPECT_EQ(
		Query(view, "rows Kind in (Common, Epic)"),
		List({ "/Project/Data/Perks.frt#Cloak", "/Project/Data/Perks.frt#Sprint" }));
	EXPECT_EQ(Query(view, "rows Kind=1"), List({ "/Project/Data/Ammo.frt#Pistol9mm", "/Project/Data/Perks.frt#Cloak" }))
		<< "numbers compare in both";
	const SDiagnostic error = QueryError(view, "rows Kind=Plasma");
	EXPECT_EQ(error.Column, 6u);
	EXPECT_TRUE(error.Message.View().Contains("frt.InputAction.Kind is an enum of frt.InputActionKind (Button, Axis)"))
		<< "Core's type comes first: " << error.Message.CStr();
}

TEST(QueryLookupTest, TypeTermsResolveReflectedTypesWithTheirDerivedTypesThenAssetTypesAndShortNamesAcrossBoth)
{
	const SLookupTypes types;
	CRegistryStore store;
	CommitTyped(store, types);
	const CRegistryView& view = store.Live();

	// A reflected type with its derived types, or exactly.
	const std::vector<FString> items = List({
		"/Project/Data/Coin.frt", "/Project/Data/Swords/Katana.frt", "/Project/Data/Weapons/Flamer.frt",
		"/Project/Data/Weapons/Pistol.frt", "/Project/Data/Weapons/Rifle.frt"
	});
	EXPECT_EQ(Query(view, "type:Lookup.Item"), items);
	EXPECT_EQ(Query(view, "type:Item"), items) << "a unique short name";
	EXPECT_EQ(Query(view, "type=Lookup.Item"), List({ "/Project/Data/Coin.frt" }));
	EXPECT_EQ(Query(view, "type:Lookup.Item Price>=100").size(), 4u) << "a base field is a key of every derived type";
	EXPECT_EQ(Query(view, SAssetQuery().OfType("Lookup.Item", false)), List({ "/Project/Data/Coin.frt" }));

	// An asset type: every data asset (frt.DataAsset is no reflected type), not the table.
	std::vector<FString> dataAssets = items;
	dataAssets.insert(dataAssets.begin() + 1, FString("/Project/Data/Gadgets/Drone.frt"));
	dataAssets.insert(dataAssets.begin() + 2, FString("/Project/Data/Gadgets/Mine.frt"));
	EXPECT_EQ(Query(view, "type:frt.DataAsset"), dataAssets);
	EXPECT_EQ(Query(view, "type:DataAsset"), dataAssets);
	EXPECT_EQ(Query(view, "t:dataasset"), dataAssets);
	EXPECT_EQ(Query(view, "$Type=frt.DataAsset"), dataAssets);
	const std::vector<FString> textures = Query(view, "type:Texture");
	ASSERT_FALSE(textures.empty());
	for (const FString& texture : textures)
	{
		EXPECT_TRUE(texture.View().EndsWith(".png")) << texture.CStr() << ": M3's meaning, texture files";
	}
	EXPECT_EQ(Query(view, "type:DataAsset or type:Texture").size(), dataAssets.size() + textures.size());
	EXPECT_EQ(Query(view, "type:DataTable"), List({ "/Project/Data/Ammo.frt" }))
		<< "frt.DataTable: one name in both registries";

	// A short name two types share: an error at the term listing both.
	const SDiagnostic error = QueryError(view, "label:x type:Gadget");
	EXPECT_EQ(error.Column, 9u);
	EXPECT_TRUE(error.Message.View().Contains("LookupA.Gadget, LookupB.Gadget")) << error.Message.CStr();
	EXPECT_EQ(Query(view, "type:LookupA.Gadget"), List({ "/Project/Data/Gadgets/Drone.frt" }));
	EXPECT_EQ(QueryError(view, "$Type=Gadget").Column, 1u);
}

// One resolver for a type name a person types (Registry/TypeNames' ResolveTypeName): the query's `type:` and `resave
// --type` (ResolveDocumentTypeName) name the same type for the same text - the dotted name in any case (the tools review
// found `type:game.weapon` answering where `resave --type=game.weapon` failed), a former name in any case, a unique short
// name in any case - and refuse the same texts, an ambiguous short name with the same candidates. Each keeps its scope:
// the query also names asset types (frt.DataAsset) and resave also every bound struct.
TEST(QueryLookupTest, TypeTermsAndResaveTypeResolveTheSameNamesThroughOneResolver)
{
	const SLookupTypes types;
	CRegistryStore store;
	CommitTyped(store, types);
	const CRegistryView& view = store.Live();
	const std::vector<FString> weapons = List(
		{ "/Project/Data/Weapons/Flamer.frt", "/Project/Data/Weapons/Pistol.frt", "/Project/Data/Weapons/Rifle.frt" });
	const std::vector<FString> swords = List({ "/Project/Data/Swords/Katana.frt" });

	struct SCase
	{
		FStringView Text;
		reflect::TypeId Type;
		const std::vector<FString>* Records;
	};
	const SCase cases[] = {
		{ "Lookup.Weapon", types.Weapon, &weapons },
		{ "lookup.weapon", types.Weapon, &weapons },
		{ "LOOKUP.WEAPON", types.Weapon, &weapons },
		{ "Weapon", types.Weapon, &weapons },
		{ "weapon", types.Weapon, &weapons },
		{ "Lookup.OldSword", types.Sword, &swords },
		{ "lookup.oldsword", types.Sword, &swords },
		{ "sword", types.Sword, &swords },
	};
	for (const SCase& test : cases)
	{
		FString error;
		EXPECT_EQ(ResolveDocumentTypeName(test.Text, error), test.Type) << test.Text.GetData() << ": " << error.CStr();
		EXPECT_EQ(Query(view, FString::Format("type={}", test.Text).View()), *test.Records) << test.Text.GetData();
		EXPECT_EQ(Query(view, FString::Format("t:{}", test.Text).View()), *test.Records) << test.Text.GetData();
	}
	bool bRedirect = false;
	EXPECT_EQ(
		ResolveTypeName("lookup.oldsword", [] (const reflect::STypeInfo&) { return true; }).bThroughRedirect, true);
	EXPECT_EQ(
		FindTypeByName("Lookup.OLDSWORD", [] (const reflect::STypeInfo&) { return true; }, &bRedirect), types.Sword);
	EXPECT_TRUE(bRedirect);

	// The same refusals: an unknown name, and an ambiguous short name with the same candidates in both messages.
	for (const FStringView unknown : { FStringView("Lookup.Nope"), FStringView("Nope"), FStringView("Lookup.Never") })
	{
		FString error;
		EXPECT_EQ(ResolveDocumentTypeName(unknown, error), reflect::InvalidTypeId) << unknown.GetData();
		EXPECT_TRUE(
			QueryError(view, FString::Format("type:{}", unknown).View()).Message.View().Contains("unknown type"))
			<< unknown.GetData();
	}
	FString ambiguous;
	EXPECT_EQ(ResolveDocumentTypeName("gadget", ambiguous), reflect::InvalidTypeId);
	EXPECT_TRUE(ambiguous.View().Contains("LookupA.Gadget, LookupB.Gadget")) << ambiguous.CStr();
	EXPECT_TRUE(QueryError(view, "type:gadget").Message.View().Contains("LookupA.Gadget, LookupB.Gadget"));

	// The scopes: an asset type is the query's only, and frt.Texture is one name in both registries, the reflected type.
	FString error;
	EXPECT_EQ(ResolveDocumentTypeName("frt.DataAsset", error), reflect::InvalidTypeId) << "no reflected type";
	EXPECT_FALSE(Query(view, "type:frt.DataAsset").empty());
	const std::optional<EAssetTypeIndex> dataAsset = CAssetTypeRegistry::Get().FindExact("frt.DataAsset");
	ASSERT_TRUE(dataAsset.has_value());
	STypeNameScope withAssets;
	withAssets.bAssetTypes = true;
	const auto anyType = [] (const reflect::STypeInfo&) { return true; };
	EXPECT_EQ(ResolveTypeName("dataasset", anyType, withAssets).AssetType, *dataAsset);
	const STypeNameResolution texture = ResolveTypeName("texture", anyType, withAssets);
	EXPECT_EQ(texture.Type, reflect::core_types::Get().Texture);
	EXPECT_EQ(texture.AssetType, EAssetTypeIndex::Invalid);
	EXPECT_TRUE(texture.Candidates.empty());
}

// The one resolver keeps CTypeRegistry::Find's order where the query admits released stubs: a stub left by an older
// registration of a name never hides the live type renamed from that name. LookupStub.Blade (FormerTypeNames
// LookupStub.Sword) registers while LookupStub.Sword is still bound, so each has its own TypeId; LookupStub.Sword's
// module is then released, and the view still has the stub's table. `type:LookupStub.Sword` names the live
// LookupStub.Blade, as `resave --type` (ResolveDocumentTypeName) and a document's `$type` (FindBoundType) do.
TEST(QueryLookupTest, AReleasedStubNeverHidesTheLiveTypeRenamedFromItsName)
{
	std::optional<test::CScopedTestTypes> old;
	old.emplace(
		std::initializer_list<const reflect::STypeDesc*> { test::TypeDescOf<lookuptest::SStubSword>() },
		"Core-Test.OldSword");
	ASSERT_TRUE(old->IsRegistered());
	const test::CScopedTestTypes renamed { { test::TypeDescOf<lookuptest::SBlade>() }, "Core-Test.Blade" };
	ASSERT_TRUE(renamed.IsRegistered());
	const reflect::TypeId sword = test::CScopedTestTypes::Find<lookuptest::SStubSword>();
	const reflect::TypeId blade = test::CScopedTestTypes::Find<lookuptest::SBlade>();
	ASSERT_NE(sword, reflect::InvalidTypeId);
	ASSERT_NE(blade, reflect::InvalidTypeId);
	ASSERT_NE(sword, blade) << "both names live at once: each its own TypeId";

	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta delta;
	const std::pair<FStringView, reflect::TypeId> records[] = {
		{ "/Project/Data/Stub/OldSword.frt", sword },
		{ "/Project/Data/Stub/Blade.frt", blade }
	};
	for (const auto& [path, type] : records)
	{
		delta.FileUpserts.push_back(query_test::MakeFile(path, 100u));
		SRecordUpsert record = query_test::MakeRecord(path, type, "Document");
		record.Tags = { query_test::Int("Edge", 1) };
		delta.RecordUpserts.push_back(std::move(record));
	}
	store.Commit(std::move(delta));
	const CRegistryView& view = store.Live();
	const std::vector<FString> oldSword = List({ "/Project/Data/Stub/OldSword.frt" });
	const std::vector<FString> blades = List({ "/Project/Data/Stub/Blade.frt" });
	EXPECT_EQ(Query(view, "type=LookupStub.Sword"), oldSword) << "while bound, the exact name wins";

	old.reset();
	const reflect::STypeInfo* stub = reflect::CTypeRegistry::Get().Get(sword);
	ASSERT_NE(stub, nullptr);
	ASSERT_FALSE(stub->bBound) << "a released stub";
	STypeNameScope stubs;
	stubs.bReleasedStubs = true;
	ASSERT_EQ(
		ResolveTypeName("LookupStub.Sword", [] (const reflect::STypeInfo& Info) { return !Info.bBound; }, stubs).Type,
		sword)
		<< "the stub is visible to the resolver when nothing bound has its name";

	for (const FStringView text : { FStringView("LookupStub.Sword"), FStringView("lookupstub.SWORD") })
	{
		FString error;
		EXPECT_EQ(ResolveDocumentTypeName(text, error), blade) << text.GetData() << ": " << error.CStr();
		EXPECT_EQ(Query(view, FString::Format("type={}", text).View()), blades) << text.GetData();
		EXPECT_EQ(Query(view, FString::Format("t:{}", text).View()), blades) << text.GetData();
		const STypeNameResolution found = ResolveTypeName(text, [] (const reflect::STypeInfo&) { return true; }, stubs);
		EXPECT_EQ(found.Type, blade) << text.GetData();
		EXPECT_TRUE(found.bThroughRedirect) << text.GetData();
	}
	const reflect::STypeInfo* bound = FindBoundType("LookupStub.Sword");
	ASSERT_NE(bound, nullptr);
	EXPECT_EQ(bound->Id, blade);
	EXPECT_EQ(Query(view, "type=LookupStub.Blade"), blades);
}

// A type term takes the types derived from its own, but not a released module's: such a stub is still in the type registry
// with its base, and a view without records of it has nothing to look in. The message of an unknown key lists the scope.
TEST(QueryLookupTest, ATypeTermLeavesOutADerivedTypeOfAReleasedModule)
{
	const test::CScopedTestTypes items { { test::TypeDescOf<lookuptest::SItem>() }, "Core-Test.Items" };
	ASSERT_TRUE(items.IsRegistered());
	std::optional<test::CScopedTestTypes> swords;
	swords.emplace(
		std::initializer_list<const reflect::STypeDesc*> { test::TypeDescOf<lookuptest::SSword>() },
		"Core-Test.Swords");
	ASSERT_TRUE(swords->IsRegistered());
	CRegistryStore store;
	store.Commit(MakeMounts());
	const CRegistryView& view = store.Live();
	const FString loaded = QueryError(view, "type:Lookup.Item Nope=1").Message;
	EXPECT_TRUE(loaded.Contains("Lookup.Item")) << loaded.CStr();
	EXPECT_TRUE(loaded.Contains("Lookup.Sword")) << loaded.CStr();

	const reflect::TypeId sword = test::CScopedTestTypes::Find<lookuptest::SSword>();
	swords.reset();
	const reflect::STypeInfo* stub = reflect::CTypeRegistry::Get().Get(sword);
	ASSERT_NE(stub, nullptr);
	ASSERT_FALSE(stub->bBound);
	ASSERT_EQ(stub->Base, test::CScopedTestTypes::Find<lookuptest::SItem>()) << "the stub still derives from it";
	EXPECT_EQ(QueryError(view, "type:Lookup.Item Nope=1").Message, "no type in scope (Lookup.Item) has a tag 'Nope'");
}

// A released module's type whose records the view still has stays in the answers: its short name finds it, a type term over
// its base takes it, and beside a loaded type with the same short name it makes that name ambiguous (without the stub the
// loaded type alone would answer, and the released one's records would be missing with no word about it).
TEST(QueryLookupTest, AReleasedTypeWithRecordsKeepsItsShortNameAndItsPlaceUnderItsBase)
{
	const test::CScopedTestTypes loaded {
		{ test::TypeDescOf<SItem>(), test::TypeDescOf<lookuptest::SGadgetB>() }, "Core-Test.Loaded"
	};
	ASSERT_TRUE(loaded.IsRegistered());
	std::optional<test::CScopedTestTypes> released;
	released.emplace(
		std::initializer_list<const reflect::STypeDesc*> {
			test::TypeDescOf<SSword>(), test::TypeDescOf<lookuptest::SGadgetA>()
		},
		"Core-Test.Released");
	ASSERT_TRUE(released->IsRegistered());
	const reflect::TypeId sword = test::CScopedTestTypes::Find<SSword>();
	const reflect::TypeId gadget = test::CScopedTestTypes::Find<lookuptest::SGadgetA>();

	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta delta;
	const std::pair<FStringView, reflect::TypeId> records[] = {
		{ "/Project/Data/Swords/Katana.frt", sword },
		{ "/Project/Data/Lamp.frt", gadget }
	};
	for (const auto& [path, type] : records)
	{
		delta.FileUpserts.push_back(query_test::MakeFile(path, 100u));
		delta.RecordUpserts.push_back(query_test::MakeRecord(path, type, "Document"));
		delta.RecordUpserts.back().Tags = { query_test::Int(type == sword ? "Price" : "Charges", 1) };
	}
	store.Commit(std::move(delta));
	const CRegistryView& view = store.Live();
	const auto check = [&] (const char* When)
	{
		SCOPED_TRACE(When);
		const std::vector<FString> swords = List({ "/Project/Data/Swords/Katana.frt" });
		EXPECT_EQ(Query(view, "t:sword"), swords);
		EXPECT_EQ(Query(view, "type=Sword"), swords);
		EXPECT_EQ(Query(view, "type:Lookup.Item"), swords);
		const FString several = QueryError(view, "type:gadget").Message;
		EXPECT_TRUE(several.Contains("LookupA.Gadget, LookupB.Gadget")) << several.CStr();
	};
	check("while its module is loaded");

	released.reset();
	for (const reflect::TypeId type : { sword, gadget })
	{
		const reflect::STypeInfo* stub = reflect::CTypeRegistry::Get().Get(type);
		ASSERT_NE(stub, nullptr);
		ASSERT_FALSE(stub->bBound);
	}
	check("after its module's release");
}

TEST(QueryLookupTest, RowsTablesAndTheThreeReferenceFormsOfRefAndDep)
{
	const SLookupTypes types;
	CRegistryStore store;
	CommitTyped(store, types);
	const CRegistryView& view = store.Live();
	const std::vector<FString> rows = List(
		{ "/Project/Data/Ammo.frt#Pistol9mm", "/Project/Data/Ammo.frt#Rifle556", "/Project/Data/Ammo.frt#Slug12" });
	EXPECT_EQ(Query(view, "rows table:Ammo"), rows) << "table:Ammo is DataTable:Ammo";
	EXPECT_EQ(Query(view, "table:DataTable:Ammo"), rows);
	EXPECT_EQ(Query(view, "rows type:Lookup.AmmoRow"), rows);
	EXPECT_EQ(
		Query(view, "rows type:Lookup.AmmoRow Damage>=12 order:Damage desc"),
		List({ "/Project/Data/Ammo.frt#Slug12", "/Project/Data/Ammo.frt#Pistol9mm" }));
	EXPECT_EQ(
		Query(view, "rows $Name=Rifle556"),
		List({ "/Project/Data/Ammo.frt#Rifle556", "/Project/Data/DT_Ammo.frt#Rifle556" }))
		<< "a row's $Name is its key";
	EXPECT_EQ(Query(view, "rows table:DT_Ammo").size(), 2u) << "a schema-free table is still found by its $Name";

	// ref: by mount path, by primary id, by row; dep: likewise.
	EXPECT_EQ(Query(view, "ref:/Project/Data/Weapons/Rifle.frt"), List({ "/Project/Data/Weapons/Flamer.frt" }));
	EXPECT_EQ(Query(view, "ref:Weapon:Rifle"), List({ "/Project/Data/Weapons/Flamer.frt" }));
	EXPECT_EQ(Query(view, "ref:weapon:rifle"), List({ "/Project/Data/Weapons/Flamer.frt" }));
	EXPECT_EQ(Query(view, "ref:DataTable:Ammo#Rifle556"), List({ "/Project/Data/Weapons/Flamer.frt" }));
	EXPECT_TRUE(Query(view, "ref:DataTable:Ammo#Slug12").empty());
	EXPECT_EQ(Query(view, "ref:~DataTable:Ammo"), List({ "/Project/Data/Weapons/Flamer.frt" }));
	EXPECT_EQ(Query(view, "dep:Weapon:Flamer"), List({ "/Project/Data/Ammo.frt", "/Project/Data/Weapons/Rifle.frt" }));
	EXPECT_EQ(
		Query(view, SAssetQuery().Scope(ERecordScope::All).ReferencedBy("Weapon:Flamer")),
		List({ "/Project/Data/Ammo.frt", "/Project/Data/Ammo.frt#Rifle556", "/Project/Data/Weapons/Rifle.frt" }))
		<< "the row and its file";
	EXPECT_EQ(Query(view, "ref:mesh:Rock"), List({ "/Project/Materials/M_Hero.frtmat.yml" }))
		<< "a label with a ':' that names no primary";
	EXPECT_TRUE(QueryError(view, "ref:DataTable:Ammo#Shotgun").Message.View().Contains("no row 'Shotgun'"));
	EXPECT_TRUE(QueryError(view, "ref:Weapon:Bow").Message.View().Contains("names no record"));
	EXPECT_EQ(QueryError(view, "rows table:Ammo#Rifle556").Column, 6u);

	// The result columns of rows.
	std::vector<SRecordId> records;
	ASSERT_TRUE(view.RunText("rows table:Ammo", records).has_value());
	std::vector<FString> keys;
	CollectColumnKeys(view, records, keys);
	EXPECT_EQ(keys, List({ "Damage", "Kind" }));
}


// ---------------- The typed API ----------------

static_assert(typed_query::CanWhere<SWeapon, float, float>);
static_assert(typed_query::CanWhere<SWeapon, float, int>, "a number compares with a number");
static_assert(typed_query::CanWhere<SWeapon, int32, double>);
static_assert(typed_query::CanWhere<SWeapon, EDamage, EDamage>);
static_assert(typed_query::CanWhere<SWeapon, FString, FStringView>);
static_assert(typed_query::CanWhere<SWeapon, FString, const char*>);
static_assert(typed_query::CanWhere<
	SWeapon,
	assets::TSoftAssetRef<graphics::STexture>,
	assets::TSoftAssetRef<graphics::STexture>>);
static_assert(!typed_query::CanWhere<SWeapon, float, FString>, "text never compares with a number");
static_assert(!typed_query::CanWhere<SWeapon, float, bool>);
static_assert(!typed_query::CanWhere<SWeapon, EDamage, int>, "an enum compares with its own enum only");
static_assert(!typed_query::CanWhere<SWeapon, EDamage, lookuptest::EDamage*>);
static_assert(!typed_query::CanWhere<SWeapon, FString, int>);
static_assert(!typed_query::CanWhere<SWeapon, assets::TSoftAssetRef<graphics::STexture>, SAssetId64>);
static_assert(
	!typed_query::CanWhere<SAmmoRow, assets::TRowRef<SAmmoRow>, assets::TRowRef<SAmmoRow>>,
	"a row reference has no 64-bit tag form");
static_assert(typed_query::CanWhere<SItem, int32, int, SWeapon>, "a base's field read through a derived record type");
static_assert(
	!typed_query::CanWhere<SItem, int32, int, SAmmoRow>,
	"the record type must derive from the member's class");

TEST(QueryLookupTest, TheTypedApiNamesAFieldByItsMemberPointerScopesToItsTypeAndReadsItsTag)
{
	const SLookupTypes types;
	CRegistryStore store;
	CommitTyped(store, types);
	const CRegistryView& view = store.Live();
	const std::vector<FString> weapons = List(
		{ "/Project/Data/Weapons/Flamer.frt", "/Project/Data/Weapons/Pistol.frt", "/Project/Data/Weapons/Rifle.frt" });
	EXPECT_EQ(Query(view, SAssetQuery().OfType<SWeapon>()), weapons);
	EXPECT_EQ(
		Query(view, SAssetQuery().Where(&SWeapon::Damage, ECompare::Ge, 20.f)),
		List({ "/Project/Data/Weapons/Flamer.frt", "/Project/Data/Weapons/Rifle.frt" }));
	EXPECT_EQ(Query(view, SAssetQuery().Where(&SWeapon::Damage, ECompare::Ge, 20)).size(), 2u);
	EXPECT_EQ(
		Query(
			view,
			SAssetQuery()
				.Where(&SWeapon::Rounds, ECompare::Gt, 12)
				.Where(&SWeapon::DamageType, ECompare::Eq, EDamage::Fire)),
		List({ "/Project/Data/Weapons/Flamer.frt", "/Project/Data/Weapons/Rifle.frt" }));
	// A base's field: &SWeapon::Price is an `int32 SItem::*`, so the record type is named to scope to the weapons.
	EXPECT_EQ(Query(view, SAssetQuery().Where<SWeapon>(&SWeapon::Price, ECompare::Eq, 100)), weapons);
	EXPECT_EQ(Query(view, SAssetQuery().Where<SWeapon>(&SWeapon::Price, ECompare::Exists)), weapons);
	EXPECT_EQ(
		Query(view, SAssetQuery().Where(&SWeapon::Price, ECompare::Eq, 100)),
		List({
			"/Project/Data/Swords/Katana.frt", "/Project/Data/Weapons/Flamer.frt", "/Project/Data/Weapons/Pistol.frt",
			"/Project/Data/Weapons/Rifle.frt"
		}))
		<< "without it, the member's class SItem: the sword too";
	EXPECT_EQ(Query(view, SAssetQuery().Where(&SWeapon::Caliber, ECompare::Eq, "5.56")), weapons);
	EXPECT_EQ(Query(view, SAssetQuery().Where(&SWeapon::Icon, ECompare::Missing)), weapons);
	EXPECT_EQ(Query(view, SAssetQuery().Where(&SItem::Price, ECompare::Lt, 10)), List({ "/Project/Data/Coin.frt" }));

	// The built query answers as the text one does.
	SAssetQuery built;
	built.Where(&SWeapon::Damage, ECompare::Ge, 20.f);
	EXPECT_EQ(Query(view, built), Query(view, "type:Lookup.Weapon Damage>=20"));
	ASSERT_EQ(built.Types.size(), 1u);
	EXPECT_EQ(built.Types[0].Name, "Lookup.Weapon");
	ASSERT_EQ(built.Predicates.size(), 1u);
	EXPECT_EQ(built.Predicates[0].Key, "Damage");

	const SRecordId pistol = FindRecord(view, "/Project/Data/Weapons/Pistol.frt");
	float damage = 0.f;
	int32 rounds = 0;
	EDamage kind = EDamage::Shock;
	FString caliber;
	EXPECT_TRUE(view.GetTag(pistol, &SWeapon::Damage, damage));
	EXPECT_TRUE(view.GetTag(pistol, &SWeapon::Rounds, rounds));
	EXPECT_TRUE(view.GetTag(pistol, &SWeapon::DamageType, kind));
	EXPECT_TRUE(view.GetTag(pistol, &SWeapon::Caliber, caliber));
	EXPECT_EQ(damage, 8.f);
	EXPECT_EQ(rounds, 12);
	EXPECT_EQ(kind, EDamage::Kinetic);
	EXPECT_EQ(caliber, "5.56");
	assets::TSoftAssetRef<graphics::STexture> icon;
	EXPECT_FALSE(view.GetTag(pistol, &SWeapon::Icon, icon)) << "no value";
	int32 price = 0;
	EXPECT_TRUE(view.GetTag(pistol, &SWeapon::Price, price));
	EXPECT_EQ(price, 100);

	// Only a record of the record type (or one derived from it) answers: a row with a Damage of its own is no weapon.
	const SRecordId row = *view.FindRow(FindRecord(view, "/Project/Data/Ammo.frt"), FStringView("Rifle556"));
	int32 rowDamage = 0;
	EXPECT_TRUE(view.GetTag(row, &SAmmoRow::Damage, rowDamage));
	EXPECT_EQ(rowDamage, 10);
	damage = -1.f;
	EXPECT_FALSE(view.GetTag(row, &SWeapon::Damage, damage)) << "Lookup.AmmoRow's Damage is not Lookup.Weapon's";
	EXPECT_EQ(damage, -1.f);
	const SRecordId katana = FindRecord(view, "/Project/Data/Swords/Katana.frt");
	price = 0;
	EXPECT_FALSE(view.GetTag<SWeapon>(katana, &SWeapon::Price, price)) << "a sword is no weapon";
	EXPECT_TRUE(view.GetTag(katana, &SItem::Price, price));
	EXPECT_EQ(price, 100);
}

TEST(QueryLookupTest, AFieldOfATypeTheRegistryDoesNotKnowFailsTheCompileNamingTheType)
{
	CRegistryStore store;
	query_test::CommitFixture(store);
	SAssetQuery query;
	query.Where(&lookuptest::SNever::Count, ECompare::Eq, 1);
	EXPECT_EQ(query.Predicates[0].Key, "<Lookup.Never: no reflected field at offset 0>");
	SCompiledQuery compiled;
	SDiagnostic error;
	EXPECT_FALSE(store.Live().Compile(query, compiled, &error));
	EXPECT_TRUE(error.Message.View().Contains("Lookup.Never")) << error.Message.CStr();
}
