// Queries and lookups on reflected types (design §5.2, §5.6-§5.8, §10.2; M5 piece I5): the primary directory answers
// FindPrimary per alias under the portable fold and refuses a duplicate name (NAME001, neither resolves); FindRow finds a
// table's row by key or RowId; name targets ("Weapon:Rifle", "DataTable:Ammo#Rifle556") resolve through both and follow
// every commit that adds, removes or changes the names and rows they name; each table row counts its referrers; the text
// queries compare enums by name, resolve `type:` per decision 28 (reflected first with derived types, then asset types,
// short names unique across both) and take the three ref: forms; the typed API names fields by member pointer. Store-level
// tests on synthetic upserts whose types this file registers (CScopedTestTypes, every configuration).
#include <gtest/gtest.h>

#include <vector>

#include "TestCommon.h"
#include "Assets/Query/QueryTestFixture.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRef.h"
#include "Assets/AssetTypes.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Registry/TypedQuery.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;


// ---------------- Types of this file ----------------

namespace lookuptest
{
enum class EDamage : uint8 { Kinetic, Fire, Shock };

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

struct SGadgetA { int32 Charges = 1; };
struct SNever { int32 Count = 0; };   // declared, never registered
struct SGadgetB { int32 Charges = 2; };
}

FRT_DECLARE_ENUM_REFLECTION(lookuptest::EDamage,
	FRT_ENUM_ENTRY(lookuptest::EDamage, Kinetic),
	FRT_ENUM_ENTRY(lookuptest::EDamage, Fire),
	FRT_ENUM_ENTRY(lookuptest::EDamage, Shock));
FRT_DECLARE_TYPE(lookuptest::EDamage, "Lookup.Damage");
FRT_DECLARE_TYPE(lookuptest::SItem, "Lookup.Item");
FRT_DECLARE_TYPE(lookuptest::SWeapon, "Lookup.Weapon");
FRT_DECLARE_TYPE(lookuptest::SSword, "Lookup.Sword");
FRT_DECLARE_TYPE(lookuptest::SAmmoRow, "Lookup.AmmoRow");
FRT_DECLARE_TYPE(lookuptest::SGadgetA, "LookupA.Gadget");
FRT_DECLARE_TYPE(lookuptest::SGadgetB, "LookupB.Gadget");
FRT_DECLARE_TYPE(lookuptest::SNever, "Lookup.Never");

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
FRT_REFLECT_STRUCT(lookuptest::SSword, meta::DataAsset, meta::Base<lookuptest::SItem>())
	FRT_FIELD(Edge)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(lookuptest::SAmmoRow, meta::TableRow)
	FRT_FIELD(Damage)
	FRT_FIELD(Kind)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(lookuptest::SGadgetA, meta::DataAsset)
	FRT_FIELD(Charges)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(lookuptest::SGadgetB, meta::DataAsset)
	FRT_FIELD(Charges)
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
	test::CScopedTestTypes Types { test::TypeDescOf<SItem>(), test::TypeDescOf<SWeapon>(), test::TypeDescOf<SSword>(),
		test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<lookuptest::SGadgetA>(), test::TypeDescOf<lookuptest::SGadgetB>() };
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

SRecordUpsert MakeWeapon (const SLookupTypes& Types, FStringView Path, double Damage, int64 Rounds, EDamage Kind, double Range = 50.0)
{
	SRecordUpsert record = query_test::MakeRecord(Path, Types.Weapon, "Document");
	record.Flags = ERecordFlags::Primary;
	record.Tags = { query_test::Int("Price", 100), STagDecl { "Damage", STagValue::FromDouble(Damage) }, query_test::Int("Rounds", Rounds),
		STagDecl { "DamageType", EnumValue(Kind) }, STagDecl { "Caliber", STagValue::FromString("5.56") },
		STagDecl { "Range", STagValue::FromDouble(Range) } };
	return record;
}

void AddWeapon (SRegistryDelta& Delta, const SLookupTypes& Types, FStringView Path, double Damage, int64 Rounds, EDamage Kind, double Range = 50.0)
{
	Delta.FileUpserts.push_back(query_test::MakeFile(Path, 100u));
	Delta.RecordUpserts.push_back(MakeWeapon(Types, Path, Damage, Rounds, Kind, Range));
}

// A table of Lookup.AmmoRow rows; a key in Pinned gets the pin as its RowId (its `$id`).
SRecordUpsert MakeTable (const SLookupTypes& Types, FStringView Path, std::initializer_list<FStringView> Keys, FStringView Pinned = FStringView(),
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
		row.Tags = { query_test::Int("Damage", damage), STagDecl { "Kind", EnumValue(damage > 10 ? EDamage::Fire : EDamage::Kinetic) } };
		damage += 2;
		table.SubEntries.push_back(std::move(row));
	}
	return table;
}

void AddTable (SRegistryDelta& Delta, const SLookupTypes& Types, FStringView Path, std::initializer_list<FStringView> Keys,
	FStringView Pinned = FStringView(), uint64 Pin = 0u)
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

TEST(QueryLookupTest, FindPrimaryFindsAnAliasAndNameUnderThePortableFoldAndFindRowFindsARowByKeyOrId)
{
	const SLookupTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	CRegistryStore store;
	store.Commit(MakeMounts());
	SRegistryDelta delta;
	AddWeapon(delta, types, "/Project/Data/Weapons/Rifle.frt", 20.0, 30, EDamage::Fire);
	AddTable(delta, types, "/Project/Data/Ammo.frt", { "Rifle556", "Pistol9mm", "Slug12" }, "Slug12", 0x0123456789abcdefull);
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

	// Rows: by key (byte for byte, else the one under the fold), by RowId, a pinned row by its key too.
	const SRecordId table = FindRecord(view, "/Project/Data/Ammo.frt");
	EXPECT_EQ(PathOf(view, view.FindRow(table, FStringView("Rifle556"))), "/Project/Data/Ammo.frt#Rifle556");
	EXPECT_EQ(PathOf(view, view.FindRow(table, FStringView("rifle556"))), "/Project/Data/Ammo.frt#Rifle556");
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
	EXPECT_FALSE(view.FindRow(FindRecord(view, "/Project/Data/Weapons/Rifle.frt"), FStringView("Rifle556")).has_value());
}

TEST(QueryLookupTest, AnInputMapIsFoundByItsAliasAndThePrimaryNameItsImporterGaveIt)
{
	CRegistryStore store;
	query_test::CommitFixture(store);
	const CRegistryView& view = store.Live();
	EXPECT_EQ(PathOf(view, view.FindPrimary("InputMap", "IMC_Default")), "/Project/Input/IMC_Default.frtinputmap");
	EXPECT_EQ(PathOf(view, view.FindPrimary("inputmap", "imc_default")), "/Project/Input/IMC_Default.frtinputmap");
	EXPECT_FALSE(view.FindPrimary("InputMap", "IA_Jump").has_value()) << "actions are not primary";
	EXPECT_FALSE(view.FindPrimary("DataTable", "DT_Ammo").has_value()) << "a schema-free frt.Unknown record has no alias";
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
		const std::optional<SDependencyView> self = FindDependency(view, FindRecord(view, "/Project/Data/A/Rifle.frt"), "Weapon:Rifle");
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
	const std::optional<SDependencyView> self = FindDependency(view, FindRecord(view, "/Project/Data/A/Rifle.frt"), "Weapon:Rifle");
	ASSERT_TRUE(self.has_value());
	EXPECT_FALSE(HasAnyFlags(self->Flags, EDepFlags::Unresolved));
	EXPECT_EQ(PathOf(view, self->To), "/Project/Data/A/Rifle.frt");
	EXPECT_TRUE(Query(view, "is:problem type:Lookup.Weapon").empty());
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
	weapon.RecordUpserts.back().Edges.push_back(NameEdge("DataTable:Ammo#Rifle556", EDepFlags::Row | EDepFlags::Declared));
	store.Commit(std::move(weapon));
	const auto rifleAmmo = [&] { return FindDependency(store.Live(), FindRecord(store.Live(), "/Project/Data/Rifle.frt"), "DataTable:Ammo#Rifle556"); };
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
	EXPECT_EQ(store.Live().GetRowReferrerCount(FindRecord(store.Live(), "/Project/Data/Ammo.frt"), MakeRowId("Rifle556")), 0u);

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
	EXPECT_EQ(view.GetRowReferrerCount(*view.FindRow(FindRecord(view, "/Project/Data/Moved/Ammo.frt"), FStringView("Rifle556"))), 1u);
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
	delta.RecordUpserts.back().Edges = { rowEdge("Rifle556", EDepFlags::Hard), rowEdge("Rifle556", EDepFlags {}), NameEdge("DataTable:Ammo#Pistol9mm") };
	// Pistol: one edge.
	AddWeapon(delta, types, "/Project/Data/Pistol.frt", 8.0, 12, EDamage::Kinetic);
	delta.RecordUpserts.back().Edges = { rowEdge("Rifle556", EDepFlags {}) };
	// A loadout table whose two rows each reference Rifle556: two referrers (sub-entries count apiece).
	SRecordUpsert loadouts = MakeTable(types, "/Project/Data/Loadouts.frt", { "Sniper", "Scout" });
	loadouts.Edges = { rowEdge("Rifle556", EDepFlags {}, MakeRowId("Sniper")), rowEdge("Rifle556", EDepFlags {}, MakeRowId("Scout")) };
	delta.FileUpserts.push_back(query_test::MakeFile("/Project/Data/Loadouts.frt", 300u));
	delta.RecordUpserts.push_back(std::move(loadouts));
	// A plain soft reference to the table file itself names no row.
	AddWeapon(delta, types, "/Project/Data/Knife.frt", 3.0, 0, EDamage::Kinetic);
	delta.RecordUpserts.back().Edges = { registry_test::MakePathEdge("/Project/Data/Ammo.frt", EDepFlags::Declared) };
	store.Commit(std::move(delta));

	const auto counts = [] (const CRegistryView& View)
	{
		const SRecordId table = FindRecord(View, "/Project/Data/Ammo.frt");
		return std::pair(View.GetRowReferrerCount(*View.FindRow(table, FStringView("Rifle556"))),
			View.GetRowReferrerCount(*View.FindRow(table, FStringView("Pistol9mm"))));
	};
	EXPECT_EQ(counts(store.Live()), std::pair(4u, 1u));
	EXPECT_EQ(store.Live().GetRowReferrerCount(FindRecord(store.Live(), "/Project/Data/Ammo.frt")), 0u) << "a table record is no row";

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
	store.Commit(std::move(delta));
	CRegistryStore fresh;
	fresh.AdoptImage(store.Live().ExportImage({}), store.GetRevision());
	const CRegistryView& view = fresh.Live();
	EXPECT_FALSE(view.FindPrimary("Weapon", "Rifle").has_value());
	EXPECT_EQ(GetDiagnostics(view, FindRecord(view, "/Project/Data/A/Rifle.frt"), Name001).size(), 1u);
	EXPECT_EQ(GetDiagnostics(view, FindRecord(view, "/Project/Data/B/Rifle.frt"), Name001).size(), 1u);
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
	delta.RecordUpserts.back().Edges.push_back(NameEdge("DataTable:Ammo#Rifle556", EDepFlags::Row | EDepFlags::Declared));
	delta.RecordUpserts.back().Edges.push_back(NameEdge("Weapon:Rifle", EDepFlags::Declared));
	delta.FileUpserts.push_back(query_test::MakeFile("/Project/Data/Swords/Katana.frt", 90u));
	SRecordUpsert sword = query_test::MakeRecord("/Project/Data/Swords/Katana.frt", Types.Sword, "Document");
	sword.Tags = { query_test::Int("Price", 500), STagDecl { "Edge", STagValue::FromDouble(9.5) } };
	delta.RecordUpserts.push_back(std::move(sword));
	delta.FileUpserts.push_back(query_test::MakeFile("/Project/Data/Coin.frt", 10u));
	SRecordUpsert item = query_test::MakeRecord("/Project/Data/Coin.frt", Types.Item, "Document");
	item.Tags = { query_test::Int("Price", 1) };
	delta.RecordUpserts.push_back(std::move(item));
	AddTable(delta, Types, "/Project/Data/Ammo.frt", { "Rifle556", "Pistol9mm", "Slug12" });
	for (const auto& [path, type] : { std::pair(FStringView("/Project/Data/Gadgets/Drone.frt"), test::CScopedTestTypes::Find<lookuptest::SGadgetA>()),
		std::pair(FStringView("/Project/Data/Gadgets/Mine.frt"), test::CScopedTestTypes::Find<lookuptest::SGadgetB>()) })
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
	EXPECT_EQ(Query(view, "rows Kind=Fire"), List({ "/Project/Data/Ammo.frt#Pistol9mm", "/Project/Data/Ammo.frt#Slug12" }));

	const SRecordId rifle = FindRecord(view, "/Project/Data/Weapons/Rifle.frt");
	EXPECT_EQ(FormatColumnValues(view, rifle, "DamageType"), "Fire");
	EXPECT_EQ(FormatColumnValues(view, rifle, "damagetype"), "Fire");
#if FRT_WITH_EDITOR_DATA
	EXPECT_EQ(FormatColumnValues(view, FindRecord(view, "/Project/Data/Weapons/Pistol.frt"), "Range"), "25.5 m") << "a field's unit is editor data";
#else
	EXPECT_EQ(FormatColumnValues(view, FindRecord(view, "/Project/Data/Weapons/Pistol.frt"), "Range"), "25.5");
#endif
	EXPECT_EQ(FormatColumnValues(view, rifle, "Rounds"), "30");
}

TEST(QueryLookupTest, TypeTermsResolveReflectedTypesWithTheirDerivedTypesThenAssetTypesAndShortNamesAcrossBoth)
{
	const SLookupTypes types;
	CRegistryStore store;
	CommitTyped(store, types);
	const CRegistryView& view = store.Live();

	// A reflected type with its derived types, or exactly.
	const std::vector<FString> items = List({ "/Project/Data/Coin.frt", "/Project/Data/Swords/Katana.frt", "/Project/Data/Weapons/Flamer.frt",
		"/Project/Data/Weapons/Pistol.frt", "/Project/Data/Weapons/Rifle.frt" });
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
	EXPECT_EQ(Query(view, "type:DataTable"), List({ "/Project/Data/Ammo.frt" })) << "frt.DataTable: one name in both registries";

	// A short name two types share: an error at the term listing both.
	const SDiagnostic error = QueryError(view, "label:x type:Gadget");
	EXPECT_EQ(error.Column, 9u);
	EXPECT_TRUE(error.Message.View().Contains("LookupA.Gadget, LookupB.Gadget")) << error.Message.CStr();
	EXPECT_EQ(Query(view, "type:LookupA.Gadget"), List({ "/Project/Data/Gadgets/Drone.frt" }));
	EXPECT_EQ(QueryError(view, "$Type=Gadget").Column, 1u);
}

TEST(QueryLookupTest, RowsTablesAndTheThreeReferenceFormsOfRefAndDep)
{
	const SLookupTypes types;
	CRegistryStore store;
	CommitTyped(store, types);
	const CRegistryView& view = store.Live();
	const std::vector<FString> rows = List({ "/Project/Data/Ammo.frt#Pistol9mm", "/Project/Data/Ammo.frt#Rifle556", "/Project/Data/Ammo.frt#Slug12" });
	EXPECT_EQ(Query(view, "rows table:Ammo"), rows) << "table:Ammo is DataTable:Ammo";
	EXPECT_EQ(Query(view, "table:DataTable:Ammo"), rows);
	EXPECT_EQ(Query(view, "rows type:Lookup.AmmoRow"), rows);
	EXPECT_EQ(Query(view, "rows type:Lookup.AmmoRow Damage>=12 order:Damage desc"), List({ "/Project/Data/Ammo.frt#Slug12", "/Project/Data/Ammo.frt#Pistol9mm" }));
	EXPECT_EQ(Query(view, "rows $Name=Rifle556"), List({ "/Project/Data/Ammo.frt#Rifle556", "/Project/Data/DT_Ammo.frt#Rifle556" }))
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
	EXPECT_EQ(Query(view, SAssetQuery().Scope(ERecordScope::All).ReferencedBy("Weapon:Flamer")),
		List({ "/Project/Data/Ammo.frt", "/Project/Data/Ammo.frt#Rifle556", "/Project/Data/Weapons/Rifle.frt" })) << "the row and its file";
	EXPECT_EQ(Query(view, "ref:mesh:Rock"), List({ "/Project/Materials/M_Hero.frtmat.yml" })) << "a label with a ':' that names no primary";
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
static_assert(typed_query::CanWhere<SWeapon, assets::TSoftAssetRef<graphics::STexture>, assets::TSoftAssetRef<graphics::STexture>>);
static_assert(!typed_query::CanWhere<SWeapon, float, FString>, "text never compares with a number");
static_assert(!typed_query::CanWhere<SWeapon, float, bool>);
static_assert(!typed_query::CanWhere<SWeapon, EDamage, int>, "an enum compares with its own enum only");
static_assert(!typed_query::CanWhere<SWeapon, EDamage, lookuptest::EDamage*>);
static_assert(!typed_query::CanWhere<SWeapon, FString, int>);
static_assert(!typed_query::CanWhere<SWeapon, assets::TSoftAssetRef<graphics::STexture>, SAssetId64>);
static_assert(!typed_query::CanWhere<SAmmoRow, assets::TRowRef<SAmmoRow>, assets::TRowRef<SAmmoRow>>, "a row reference has no 64-bit tag form");

TEST(QueryLookupTest, TheTypedApiNamesAFieldByItsMemberPointerScopesToItsTypeAndReadsItsTag)
{
	const SLookupTypes types;
	CRegistryStore store;
	CommitTyped(store, types);
	const CRegistryView& view = store.Live();
	const std::vector<FString> weapons = List({ "/Project/Data/Weapons/Flamer.frt", "/Project/Data/Weapons/Pistol.frt", "/Project/Data/Weapons/Rifle.frt" });
	EXPECT_EQ(Query(view, SAssetQuery().OfType<SWeapon>()), weapons);
	EXPECT_EQ(Query(view, SAssetQuery().Where(&SWeapon::Damage, ECompare::Ge, 20.f)),
		List({ "/Project/Data/Weapons/Flamer.frt", "/Project/Data/Weapons/Rifle.frt" }));
	EXPECT_EQ(Query(view, SAssetQuery().Where(&SWeapon::Damage, ECompare::Ge, 20)).size(), 2u);
	EXPECT_EQ(Query(view, SAssetQuery().Where(&SWeapon::Rounds, ECompare::Gt, 12).Where(&SWeapon::DamageType, ECompare::Eq, EDamage::Fire)),
		List({ "/Project/Data/Weapons/Flamer.frt", "/Project/Data/Weapons/Rifle.frt" }));
	EXPECT_EQ(Query(view, SAssetQuery().Where(&SWeapon::Price, ECompare::Eq, 100)), weapons) << "a base's field, by the derived type's pointer";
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
