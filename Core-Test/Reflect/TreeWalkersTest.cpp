// The generic walkers between a reflected type's forms (Reflect/TreeWalkers.h, design §6.3.3, §6.5, M5 brief E5): every
// kind survives typed -> tree -> typed; tree -> cooked -> typed equals tree -> typed (the cooked writer takes what the
// tree leaves out from the C++ default in tree form, CTypeRegistry::GetDefaultsTree, as a typed read onto a default
// instance keeps it; WorkerCookTest.cpp runs it on workers) and the cook sink sees
// one import per reference with its edge flags, the flags a gathered edge of the same field has; the one merge rule (C++ default < `Defaults:` < own key, `~` removes an
// inherited key, keyed arrays and string maps per key, plain arrays and non-Instanceable structs whole, Instanceable
// structs and components per sub-field) and its inverse round-trip over a stack of three layers; a FormerName is read
// and sets the redirect bit; a Deprecated field is read and never written; problems name their field path; the
// built-in kind conversions and nothing else.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <bit>

#include "WalkerTestTypes.h"

#include <algorithm>
#include <iterator>

#include "Assets/Pipeline/Gather.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"

using namespace frt;
using namespace frt::reflect;
using namespace walktest;


FRT_REFLECT_STRUCT(walktest::STarget, meta::DataAsset)
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(walktest::SRow, meta::TableRow)
	FRT_FIELD(Damage)
	FRT_FIELD(Penetration)
	FRT_FIELD(Caliber)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(walktest::SRecoil)
	FRT_FIELD(Pitch)
	FRT_FIELD(Yaw)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(walktest::SFireMode, meta::Flow)
	FRT_FIELD(Name)
	FRT_FIELD(Rate)
	FRT_FIELD(Burst)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(walktest::SHealth, meta::Role(ETypeRole::Component))
	FRT_FIELD(Current)
	FRT_FIELD(Max)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(walktest::SLoadout)
	FRT_FIELD(DisplayName)
	FRT_FIELD(Damage)
	FRT_FIELD(Precise)
	FRT_FIELD(Small)
	FRT_FIELD(Big)
	FRT_FIELD(bAuto)
	FRT_FIELD(DamageType)
	FRT_FIELD(Modes)
	FRT_FIELD(Recoil)
	FRT_FIELD(Sway, meta::Instanceable)
	FRT_FIELD(Ammo)
	FRT_FIELD(FireModes, meta::Keyed("Name"))
	FRT_FIELD(Counts)
	FRT_FIELD(Charge)
	FRT_FIELD(Muzzle)
	FRT_FIELD(Icon, meta::Bundle("UI"))
	FRT_FIELD(AmmoRow)
	FRT_FIELD(Tint)
	FRT_FIELD(MagazineSize, meta::FormerNames("ClipSize"))
	FRT_FIELD(Notes, meta::EditorOnly)
	FRT_FIELD(Health)
	FRT_FIELD(Parts)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(walktest::SGear)
	FRT_FIELD(Hard)
	FRT_FIELD(Soft)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(walktest::SKit, meta::TableRow)
	FRT_FIELD(Resist)
	FRT_FIELD(Modes, meta::Keyed("Name"))
	FRT_FIELD(Charge)
	FRT_FIELD(Icon)
	FRT_FIELD(Icons)
	FRT_FIELD(Gear, meta::Bundle("Kit"), meta::EditorOnly)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(walktest::STreeNode, meta::DataAsset)
	FRT_FIELD(Name)
	FRT_FIELD(Weight)
	FRT_FIELD(Tint)
	FRT_FIELD(Children)
FRT_REFLECT_END()

// A keyed array whose C++ default is out of key order, a distinct value per element, reached only through element
// defaults: a new element of Entries (its Shots absent) and a new element of Holders (its Entry absent, the keyed array
// one struct deeper). (Its elements held references until M6 decision 7 refused references in C++ defaults; that
// definition is ReferenceDefaultsTest.cpp's array-element case now.)
namespace walkdefault
{
struct SShot
{
	FString Name;
	int32 Rounds = 0;
};

struct SEntry
{
	TArray<SShot> Shots { SShot { "Single", 1 }, SShot { "Auto", 3 } };
};

struct SHolder
{
	SEntry Entry;
};

struct SPack
{
	TArray<SEntry> Entries;
	TArray<SHolder> Holders;
};
}

FRT_DECLARE_TYPE(walkdefault::SShot, "WalkDefault.Shot");
FRT_DECLARE_TYPE(walkdefault::SEntry, "WalkDefault.Entry");
FRT_DECLARE_TYPE(walkdefault::SHolder, "WalkDefault.Holder");
FRT_DECLARE_TYPE(walkdefault::SPack, "WalkDefault.Pack");

FRT_REFLECT_STRUCT(walkdefault::SShot)
	FRT_FIELD(Name)
	FRT_FIELD(Rounds)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(walkdefault::SEntry)
	FRT_FIELD(Shots, meta::Keyed("Name"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(walkdefault::SHolder)
	FRT_FIELD(Entry)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(walkdefault::SPack, meta::DataAsset)
	FRT_FIELD(Entries)
	FRT_FIELD(Holders)
FRT_REFLECT_END()


namespace
{
// A loadout with a value in every field, none of them the default.
void Fill (SLoadout& L)
{
	L.DisplayName = "Rifle \"Mk2\" 10";
	L.Damage = 0.1f;
	L.Precise = 1e-300;
	L.Small = -128;
	L.Big = 18446744073709551615ull;
	L.bAuto = true;
	L.DamageType = EDamage::Shock;
	L.Modes = BurstAndAuto;
	L.Recoil = { 3.f, 4.f };
	L.Sway = { 5.f, 6.f };
	L.Ammo.Add(7);
	L.Ammo.Add(-8);
	L.FireModes.Add(SFireMode { "Single", 300.f, 0 });
	L.FireModes.Add(SFireMode { "Auto", 900.f, 0 });
	L.Counts[FString("b")] = 2;
	L.Counts[FString("a")] = 1;
	L.Charge = 42;
	L.Muzzle.Id = TargetId();
	L.Icon.Id = TargetId();
	const assets::SRowKey row = RowKeyOf("Rifle556");
	L.AmmoRow.Table = row.Table;
	L.AmmoRow.RowId = row.RowId;
	L.Tint = SColor(0.5f, 0.25f, 1.f, 0.75f);
	L.MagazineSize = 40;
	L.Notes = "designer";
	L.Health = { 50.f, 120.f };
	L.Parts[FString("$00000000000000a1")] = SHealth { 1.f, 2.f };
}

CFakeReferences MakeReferences ()
{
	CFakeReferences references;
	references.AddAsset(TargetRef());
	references.AddAsset(IconRef());
	references.AddRow(RowRef("Rifle556"));
	return references;
}

FString Messages (const SWalkReport& Report)
{
	FString text;
	for (const SDiagnostic& diagnostic : Report.Diagnostics)
	{
		text += diagnostic.FieldPath;
		text += ": ";
		text += diagnostic.Message;
		text += "\n";
	}
	return text;
}

uint32 ForwardToRecorder (void* User, assets::SAssetId64 Target, assets::EDepFlags Flags)
{
	return static_cast<SRecordingSink*>(User)->ImportIndex(Target, Flags);
}

// Tree -> cooked of a kit row over its table's Defaults (empty: none) gives the bytes and the imports (with their edge
// flags) of its effective value written by the typed writer, in both variants; and cooked -> typed reads that value back.
void ExpectCookAgreesWithTheEffectiveValue (TypeId Kit, FStringView Defaults, FStringView Text)
{
	SCOPED_TRACE(::testing::Message() << "defaults: " << FString(Defaults).CStr() << "row: " << FString(Text).CStr());
	const CDataTree defaults = Parse(Defaults.IsEmpty() ? FStringView("{}\n") : Defaults);
	const CDataTree document = Parse(Text);
	const HDataNode layers[] = { defaults.GetRoot(), document.GetRoot() };
	SKit effective;
	SWalkReport report;
	EXPECT_TRUE(ReadEffective(Kit, layers, &effective, {}, &report)) << Messages(report).CStr();
	for (const cooked::EVariant variant : { cooked::EVariant::Dev, cooked::EVariant::Cook })
	{
		SRecordingSink sink;
		std::vector<uint8> bytes;
		EXPECT_TRUE(WriteCookedFromTree(Kit, layers, sink, bytes, variant, {}, &report)) << Messages(report).CStr();
		SRecordingSink typedSink;
		std::vector<uint8> typedBytes;
		EXPECT_TRUE(cooked::WriteValue(CTypeRegistry::Get(), Kit, &effective, variant,
			cooked::SReferenceSink { &typedSink, &ForwardToRecorder }, typedBytes));
		EXPECT_EQ(bytes, typedBytes);
		EXPECT_EQ(sink.Calls, typedSink.Calls);
		if (variant == cooked::EVariant::Dev)
		{
			SKit cooked;
			EXPECT_EQ(ReadCooked(Kit, bytes, &cooked, sink.Imports, variant), bytes.size());
			EXPECT_EQ(Fingerprint(Kit, &cooked), Fingerprint(Kit, &effective));
		}
	}
}

constexpr FStringView FireModesText =
	"FireModes:\n"
	"  Single: { Rate: 300 }\n"
	"  Auto: { Rate: 900, Burst: 3 }\n";
}

TEST(TreeWalkersTest, EveryKindRoundTripsFromTypedToTreeToTyped)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered()) << FString(CTypeRegistry::Get().GetLastErrorText()).CStr();
	const CFakeReferences references = MakeReferences();
	SWalkOptions options;
	options.References = &references;

	SLoadout original;
	Fill(original);
	CDataTree tree;
	SWalkReport report;
	ASSERT_TRUE(WriteTree(types.Loadout, &original, nullptr, tree, options, &report)) << Messages(report).CStr();
	EXPECT_EQ(tree.Find("Damage").GetText(), "0.1");                  // the float's own shortest text, not double noise
	EXPECT_EQ(tree.Find("Big").GetText(), "18446744073709551615");
	EXPECT_EQ(tree.Find("DamageType").GetText(), "Shock");
	EXPECT_EQ(tree.Find("Modes").GetCount(), 2u);
	EXPECT_EQ(tree.Find("Modes.0").GetText(), "Burst");
	EXPECT_EQ(tree.Find("Muzzle.$asset").GetText(), TargetGuid);
	EXPECT_EQ(tree.Find("AmmoRow.row").GetText(), "Rifle556");
	EXPECT_EQ(tree.Find("Counts").GetKey(0), "a");                    // a string map in its keys' byte order
	EXPECT_TRUE(tree.Find("FireModes").IsMap());                     // keyed by Name, sorted, the key not repeated
	EXPECT_EQ(tree.Find("FireModes").GetKey(0), "Auto");
	EXPECT_FALSE(tree.Find("FireModes.Auto.Name").IsValid());

	SLoadout read;
	ASSERT_TRUE(ReadTyped(types.Loadout, tree.GetRoot(), &read, options, &report)) << Messages(report).CStr();
	EXPECT_EQ(read.DisplayName, original.DisplayName);
	EXPECT_EQ(read.Damage, 0.1f);
	EXPECT_EQ(read.Big, original.Big);
	EXPECT_EQ(read.Small, -128);
	EXPECT_EQ(read.Modes, BurstAndAuto);
	EXPECT_EQ(read.Charge, std::optional<int32>(42));
	EXPECT_EQ(read.Muzzle.Id, TargetId());
	EXPECT_EQ(read.AmmoRow.RowId, RowKeyOf("Rifle556").RowId);
	EXPECT_EQ(read.Tint.A, 0.75f);
	EXPECT_EQ(read.Parts.size(), 1u);
	ASSERT_EQ(read.FireModes.Count(), 2u);
	// Read in key order, whatever order the instance had.
	EXPECT_EQ(read.FireModes[0].Name, "Auto");
	std::swap(original.FireModes[0], original.FireModes[1]);
	EXPECT_EQ(Fingerprint(types.Loadout, &read), Fingerprint(types.Loadout, &original));

	// An empty optional and a null reference are null in a full tree (the null rule: their empty value).
	SLoadout empty;
	ASSERT_TRUE(WriteTree(types.Loadout, &empty, nullptr, tree, options));
	EXPECT_TRUE(tree.Find("Charge").IsValid());
	EXPECT_TRUE(tree.Find("Charge").IsNull());
	EXPECT_TRUE(tree.Find("Muzzle").IsNull());
	EXPECT_EQ(tree.Find("Precise").GetText(), "0.5");
}

TEST(TreeWalkersTest, TreeToCookedToTypedEqualsTreeToTypedAndTheSinkSeesOneImportPerReference)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	FString text = FString::Format(
		"DisplayName: Rifle\n"
		"Damage: 2.5\n"
		"Small: 12\n"
		"DamageType: Fire\n"
		"Modes: [Single, Auto]\n"
		"Recoil: {{ Yaw: 9 }}\n"
		"Ammo: [1, 2, 3]\n"
		"Counts: {{ z: 26, a: 1 }}\n"
		"Charge: 5\n"
		"Muzzle: {{ $asset: {}, path: /Project/Data/Target.frt }}\n"
		"Icon: {{ $asset: {}, path: /Project/Data/Target.frt }}\n"
		"AmmoRow: {{ $asset: {}, row: Rifle556, path: /Project/Data/Ammo.frt }}\n"
		"Tint: [1, 0, 0]\n"
		"ClipSize: 12\n"
		"Notes: only in dev\n"
		"Parts: {{ $00000000000000b2: {{ Max: 5 }} }}\n"
		"Unknown: [kept, out]\n", TargetGuid, TargetGuid, TableGuid);
	text += FireModesText;
	const CDataTree tree = Parse(text.View());
	const HDataNode document[] = { tree.GetRoot() };

	SLoadout typed;
	SWalkReport report;
	ASSERT_TRUE(ReadTyped(types.Loadout, tree.GetRoot(), &typed, {}, &report)) << Messages(report).CStr();
	EXPECT_TRUE(report.bThroughRedirect);                            // ClipSize is MagazineSize's former name
	EXPECT_EQ(typed.MagazineSize, 12);
	EXPECT_EQ(typed.Recoil.Pitch, 1.f);                              // the struct's default where the tree says nothing
	EXPECT_EQ(typed.Recoil.Yaw, 9.f);
	EXPECT_EQ(typed.Precise, 0.5);

	for (const cooked::EVariant variant : { cooked::EVariant::Dev, cooked::EVariant::Cook })
	{
		SRecordingSink sink;
		sink.BulkMinCount = 3u;
		std::vector<uint8> bytes;
		ASSERT_TRUE(WriteCookedFromTree(types.Loadout, document, sink, bytes, variant, {}, &report))
			<< Messages(report).CStr();

		// One import per reference, with the typed writer's flags.
		ASSERT_EQ(sink.Calls.size(), 3u);
		EXPECT_EQ(sink.Calls[0].first, TargetId());
		EXPECT_EQ(sink.Calls[0].second, assets::EDepFlags::Hard);
		EXPECT_EQ(sink.Calls[1].second, assets::EDepFlags::Bundle);
		EXPECT_EQ(sink.Calls[2].first, RowKeyOf("Rifle556").Table);
		EXPECT_EQ(sink.Calls[2].second, assets::EDepFlags::Row);
		EXPECT_EQ(sink.BulkBegins, 1u);                               // Ammo's 3 elements, at the threshold
		EXPECT_EQ(sink.BulkEnds, 1u);
		EXPECT_EQ(sink.LastBulkCount, 3u);

		SLoadout cooked;
		const uint32 read = ReadCooked(types.Loadout, bytes, &cooked, sink.Imports, variant);
		EXPECT_EQ(read, bytes.size());
		if (variant == cooked::EVariant::Cook)
		{
			EXPECT_EQ(cooked.Notes, "");                              // stripped from the cook
			cooked.Notes = typed.Notes;
		}
		EXPECT_EQ(Fingerprint(types.Loadout, &cooked), Fingerprint(types.Loadout, &typed));

		// The typed writer gives the same bytes for the typed read.
		std::vector<uint8> typedBytes;
		struct SForward
		{
			static uint32 Import (void* User, assets::SAssetId64 Target, assets::EDepFlags Flags)
			{
				return static_cast<SRecordingSink*>(User)->ImportIndex(Target, Flags);
			}
		};
		SRecordingSink typedSink;
		ASSERT_TRUE(cooked::WriteValue(CTypeRegistry::Get(), types.Loadout, &typed, variant,
			cooked::SReferenceSink { &typedSink, &SForward::Import }, typedBytes));
		EXPECT_EQ(typedBytes, bytes);
		EXPECT_EQ(typedSink.Calls, sink.Calls);
	}

	// Malformed bytes are refused.
	SRecordingSink sink;
	std::vector<uint8> bytes;
	ASSERT_TRUE(WriteCookedFromTree(types.Loadout, document, sink, bytes));
	SLoadout partial;
	EXPECT_EQ(ReadCooked(types.Loadout, std::span<const uint8>(bytes.data(), bytes.size() - 1u), &partial, sink.Imports), 0u);
	EXPECT_EQ(ReadCooked(types.Loadout, bytes, &partial, {}), 0u);    // import indices without an import table
}

TEST(TreeWalkersTest, ATableRowsEffectiveValueIsItsDefaultThenTheTablesDefaultsThenItsOwnKeysAndATombstoneRemovesOne)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	const CDataTree table = Parse(
		"Defaults:\n"
		"  Damage: 20\n"
		"  Penetration: 0.25\n"
		"  Caliber: 556\n"
		"Rows:\n"
		"  Rifle:\n"
		"    Damage: 24\n"
		"  Pistol:\n"
		"    Damage: ~\n"
		"    Caliber: ~\n"
		"  Plain: {}\n");

	const auto effective = [&] (FStringView Row)
	{
		SRow row;
		const HDataNode layers[] = { table.Find("Defaults"), table.Find("Rows").FindChild(Row) };
		SWalkReport report;
		EXPECT_TRUE(ReadEffective(types.Row, layers, &row, {}, &report)) << Messages(report).CStr();
		return row;
	};
	const SRow rifle = effective("Rifle");
	EXPECT_EQ(rifle.Damage, 24);
	EXPECT_EQ(rifle.Penetration, 0.25f);
	EXPECT_EQ(rifle.Caliber, "556");
	const SRow pistol = effective("Pistol");
	EXPECT_EQ(pistol.Damage, 10);                // `~` removed what Defaults gave: the C++ default
	EXPECT_EQ(pistol.Caliber, "");
	EXPECT_EQ(pistol.Penetration, 0.25f);
	const SRow plain = effective("Plain");
	EXPECT_EQ(plain.Damage, 20);

	// The merged tree itself: the tombstoned key is gone.
	const HDataNode layers[] = { table.Find("Defaults"), table.Find("Rows.Pistol") };
	const CDataTree merged = MergeLayers(types.Row, layers);
	EXPECT_FALSE(merged.Find("Damage").IsValid());
	EXPECT_EQ(merged.Find("Penetration").GetText(), "0.25");
}

TEST(TreeWalkersTest, AKeyedArrayAndAStringMapMergePerKey)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	const CDataTree defaults = Parse(
		"FireModes:\n"
		"  Auto: { Rate: 600, Burst: 1 }\n"
		"  Burst: { Rate: 900 }\n"
		"Counts: { a: 1, b: 2 }\n"
		"Ammo: [1, 2]\n");
	const CDataTree own = Parse(
		"FireModes:\n"
		"  Burst: ~\n"
		"  Single: { Rate: 300 }\n"
		"  Auto: { Rate: 700 }\n"
		"Counts: { b: 3, c: 4 }\n"
		"Ammo: [9]\n");
	const HDataNode layers[] = { defaults.GetRoot(), own.GetRoot() };
	SLoadout loadout;
	SWalkReport report;
	ASSERT_TRUE(ReadEffective(types.Loadout, layers, &loadout, {}, &report)) << Messages(report).CStr();
	ASSERT_EQ(loadout.FireModes.Count(), 2u);
	EXPECT_EQ(loadout.FireModes[0].Name, "Auto");
	EXPECT_EQ(loadout.FireModes[0].Rate, 700.f);
	EXPECT_EQ(loadout.FireModes[0].Burst, 0);   // a key's element replaces whole (a plain struct)
	EXPECT_EQ(loadout.FireModes[1].Name, "Single");
	EXPECT_EQ(loadout.Counts.size(), 3u);
	EXPECT_EQ(loadout.Counts[FString("a")], 1);
	EXPECT_EQ(loadout.Counts[FString("b")], 3);
	ASSERT_EQ(loadout.Ammo.Count(), 1u);       // a plain array replaces whole
	EXPECT_EQ(loadout.Ammo[0], 9);
}

TEST(TreeWalkersTest, AnInstanceableStructAndAComponentMergePerSubFieldAndAPlainStructReplacesWhole)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	const CDataTree defaults = Parse(
		"Recoil: { Pitch: 5, Yaw: 6 }\n"
		"Sway: { Pitch: 5, Yaw: 6 }\n"
		"Health: { Current: 80, Max: 90 }\n"
		"Parts: { $00000000000000a1: { Current: 1, Max: 2 } }\n");
	const CDataTree own = Parse(
		"Recoil: { Pitch: 7 }\n"
		"Sway: { Pitch: 7 }\n"
		"Health: { Max: 95 }\n"
		"Parts: { $00000000000000a1: { Max: 3 }, $00000000000000a2: { Current: 4 } }\n");
	const HDataNode layers[] = { defaults.GetRoot(), own.GetRoot() };
	SLoadout loadout;
	ASSERT_TRUE(ReadEffective(types.Loadout, layers, &loadout));
	EXPECT_EQ(loadout.Recoil.Pitch, 7.f);
	EXPECT_EQ(loadout.Recoil.Yaw, 2.f);       // replaced whole: Yaw is the C++ default again, not Defaults' 6
	EXPECT_EQ(loadout.Sway.Pitch, 7.f);
	EXPECT_EQ(loadout.Sway.Yaw, 6.f);         // Instanceable: per sub-field
	EXPECT_EQ(loadout.Health.Current, 80.f);  // a component merges per field
	EXPECT_EQ(loadout.Health.Max, 95.f);
	ASSERT_EQ(loadout.Parts.size(), 2u);      // a map of components: per key, then per field
	EXPECT_EQ(loadout.Parts[FString("$00000000000000a1")].Current, 1.f);
	EXPECT_EQ(loadout.Parts[FString("$00000000000000a1")].Max, 3.f);
	EXPECT_EQ(loadout.Parts[FString("$00000000000000a2")].Current, 4.f);
}

TEST(TreeWalkersTest, TheMergeUnitIsChosenByKindRoleAndFieldInOnePlace)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	const CTypeRegistry& registry = CTypeRegistry::Get();
	EXPECT_EQ(GetMergeUnit(types.Recoil, EFieldFlags::None, false), EMergeUnit::Whole);
	EXPECT_EQ(GetMergeUnit(types.Recoil, EFieldFlags::Instanceable, false), EMergeUnit::PerField);
	EXPECT_EQ(GetMergeUnit(types.Health, EFieldFlags::None, false), EMergeUnit::PerField);   // role Component
	EXPECT_EQ(GetMergeUnit(registry.Find("Array<int32>").Type, EFieldFlags::None, false), EMergeUnit::Whole);
	EXPECT_EQ(GetMergeUnit(registry.Find("Array<WalkTest.FireMode>").Type, EFieldFlags::None, true), EMergeUnit::PerKey);
	EXPECT_EQ(GetMergeUnit(registry.Find("StringMap<int32>").Type, EFieldFlags::None, false), EMergeUnit::PerKey);
	EXPECT_EQ(GetMergeUnit(registry.Find("Optional<int32>").Type, EFieldFlags::None, false), EMergeUnit::Whole);
	EXPECT_EQ(GetMergeUnit(registry.Find("float").Type, EFieldFlags::None, false), EMergeUnit::Whole);
	EXPECT_EQ(GetMergeUnit(registry.Find("SoftAssetRef<WalkTest.Target>").Type, EFieldFlags::None, false), EMergeUnit::Whole);
	EXPECT_EQ(GetMergeUnit(InvalidTypeId, EFieldFlags::None, false), EMergeUnit::Whole);
	EXPECT_TRUE(IsDollarIdKey("$4c1f9e27a05d3b68"));
	EXPECT_FALSE(IsDollarIdKey("$4C1F9E27A05D3B68"));
	EXPECT_FALSE(IsDollarIdKey("$id"));
	EXPECT_FALSE(IsDollarIdKey("4c1f9e27a05d3b68x"));

	// An untyped mapping keyed by $-ids (an unknown key) merges per key; any other unknown value replaces whole.
	const CDataTree lower = Parse("Entities: { $00000000000000a1: { A: 1 }, $00000000000000a2: { B: 2 } }\nOther: { x: 1, y: 2 }\n");
	const CDataTree upper = Parse("Entities: { $00000000000000a2: ~, $00000000000000a3: { C: 3 } }\nOther: { x: 5 }\n");
	const HDataNode layers[] = { lower.GetRoot(), upper.GetRoot() };
	const CDataTree merged = MergeLayers(types.Loadout, layers);
	EXPECT_EQ(merged.Find("Entities").GetCount(), 2u);
	EXPECT_EQ(merged.Find("Entities.$00000000000000a1.A").GetText(), "1");
	EXPECT_EQ(merged.Find("Entities.$00000000000000a3.C").GetText(), "3");
	EXPECT_FALSE(merged.Find("Other.y").IsValid());
}

TEST(TreeWalkersTest, ThreeLayersMergeAndTheInverseDiffRoundTrips)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	CDataTree cppDefaults;
	ASSERT_TRUE(WriteDefaultsTree(types.Loadout, cppDefaults));
	EXPECT_EQ(cppDefaults.Find("Damage").GetText(), "10");
	const CDataTree prefab = Parse(
		"Damage: 12\n"
		"Sway: { Yaw: 8 }\n"
		"Counts: { a: 1, b: 2 }\n"
		"Health: { Max: 150 }\n"
		"Parts: { $00000000000000a1: { Current: 1 } }\n"
		"Entities: { $00000000000000c1: { Name: one } }\n");
	const CDataTree variant = Parse(
		"Damage: 14\n"
		"Counts: { b: ~, c: 3 }\n"
		"Recoil: { Pitch: 4 }\n"
		"ClipSize: 20\n"
		"Entities: { $00000000000000c2: { Name: two } }\n");
	const HDataNode stack[] = { cppDefaults.GetRoot(), prefab.GetRoot(), variant.GetRoot() };
	const CDataTree baseline = MergeLayers(types.Loadout, stack);
	EXPECT_EQ(baseline.Find("Damage").GetText(), "14");
	EXPECT_EQ(baseline.Find("Sway.Yaw").GetText(), "8");
	EXPECT_EQ(baseline.Find("Sway.Pitch").GetText(), "1");
	EXPECT_EQ(baseline.Find("MagazineSize").GetText(), "20");          // a former name lands on the field's name
	EXPECT_FALSE(baseline.Find("ClipSize").IsValid());
	EXPECT_FALSE(baseline.Find("Counts.b").IsValid());
	EXPECT_EQ(baseline.Find("Entities").GetCount(), 2u);

	// An instance edits the effective value; the inverse gives its overrides only, at the merge's granularity.
	CDataTreeEdit edit(baseline);
	const uint32 root = edit.GetRoot();
	(void)edit.SetScalar(root, "Damage", "15");
	(void)edit.SetScalar(edit.FindChild(root, "Sway"), "Pitch", "9");
	(void)edit.Remove(edit.FindChild(root, "Counts"), "a");
	(void)edit.SetScalar(edit.FindChild(root, "Counts"), "d", "4");
	(void)edit.Remove(edit.FindChild(edit.FindChild(root, "Entities"), "$00000000000000c1"), "Name");
	(void)edit.SetScalar(edit.FindChild(edit.FindChild(root, "Entities"), "$00000000000000c2"), "Name", "TWO");
	(void)edit.Remove(root, "Tint");
	const CDataTree edited = edit.Finish();

	const CDataTree overrides = MakeOverrides(types.Loadout, baseline.GetRoot(), edited.GetRoot());
	EXPECT_EQ(overrides.Find("Damage").GetText(), "15");
	EXPECT_EQ(overrides.Find("Sway.Pitch").GetText(), "9");            // Instanceable: just the sub-field
	EXPECT_FALSE(overrides.Find("Sway.Yaw").IsValid());
	EXPECT_TRUE(overrides.Find("Counts.a").IsNull());                  // per key: a tombstone for the removed key
	EXPECT_EQ(overrides.Find("Counts.d").GetText(), "4");
	EXPECT_FALSE(overrides.Find("Counts.c").IsValid());
	EXPECT_TRUE(overrides.Find("Tint").IsNull());
	EXPECT_FALSE(overrides.Find("Recoil").IsValid());                  // unchanged values are not written
	EXPECT_EQ(overrides.Find("Entities.$00000000000000c2").GetKind(), EDataNodeKind::Map);   // untyped: whole per key
	EXPECT_FALSE(overrides.Find("Health").IsValid());

	const HDataNode withOverrides[] = { cppDefaults.GetRoot(), prefab.GetRoot(), variant.GetRoot(), overrides.GetRoot() };
	const CDataTree remerged = MergeLayers(types.Loadout, withOverrides);
	EXPECT_TRUE(SameIgnoringNulls(remerged.GetRoot(), edited.GetRoot()));
	// No edit, no overrides.
	EXPECT_EQ(MakeOverrides(types.Loadout, baseline.GetRoot(), baseline.GetRoot()).GetRoot().GetCount(), 0u);
}

TEST(TreeWalkersTest, WriteTreeAgainstABaselineWritesTheOverridesTheInverseDiffGives)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	const CFakeReferences references = MakeReferences();
	SWalkOptions options;
	options.References = &references;

	SLoadout baseline;
	baseline.Muzzle.Id = TargetId();
	SLoadout object = baseline;
	object.Damage = 11.f;
	object.Sway.Yaw = 3.f;
	object.Counts[FString("k")] = 1;

	CDataTree overrides;
	SWalkReport report;
	ASSERT_TRUE(WriteTree(types.Loadout, &object, &baseline, overrides, options, &report)) << Messages(report).CStr();
	EXPECT_EQ(overrides.GetRoot().GetCount(), 3u);
	EXPECT_EQ(overrides.Find("Damage").GetText(), "11");
	EXPECT_EQ(overrides.Find("Sway.Yaw").GetText(), "3");
	EXPECT_EQ(overrides.Find("Counts.k").GetText(), "1");

	CDataTree full;
	CDataTree baseFull;
	ASSERT_TRUE(WriteTree(types.Loadout, &object, nullptr, full, options));
	ASSERT_TRUE(WriteTree(types.Loadout, &baseline, nullptr, baseFull, options));
	EXPECT_TRUE(IsSameContent(overrides, MakeOverrides(types.Loadout, baseFull.GetRoot(), full.GetRoot())));

	// Without reference text: an unchanged reference costs nothing, a changed one is the error.
	EXPECT_TRUE(WriteTree(types.Loadout, &object, &baseline, overrides));
	object.Muzzle.Id = {};
	baseline.Muzzle.Id = TargetId();
	object.Icon.Id = TargetId();
	SWalkReport missing;
	EXPECT_FALSE(WriteTree(types.Loadout, &object, &baseline, overrides, {}, &missing));
	EXPECT_EQ(missing.Diagnostics.size(), 1u);
	EXPECT_TRUE(overrides.Find("Muzzle").IsNull());                    // a tombstone needs no text
	EXPECT_TRUE(overrides.Find("Icon").IsNull());                      // the unknown one is written as null
}

// A field marked meta::Deprecated is read, never written (TypeDesc.h): the inspector's Save of M6 and every writer of a
// typed value drop its key.
namespace walkdeprecated
{
struct SArmor
{
	int32 Rating = 5;
	int32 OldRating = 1;
};
}

FRT_DECLARE_TYPE(walkdeprecated::SArmor, "WalkTest.Armor");

FRT_REFLECT_STRUCT(walkdeprecated::SArmor, meta::DataAsset)
	FRT_FIELD(Rating)
	FRT_FIELD(OldRating, meta::Deprecated)
FRT_REFLECT_END()

TEST(TreeWalkersTest, ADeprecatedFieldIsReadButNeverWritten)
{
	FRT_TEST_MEMORY_POOL();
	test::CScopedTestTypes types { test::TypeDescOf<walkdeprecated::SArmor>() };
	ASSERT_TRUE(types.IsRegistered());
	const TypeId armor = test::CScopedTestTypes::Find<walkdeprecated::SArmor>();

	// Read: a file that still says it fills the member.
	walkdeprecated::SArmor read;
	SWalkReport report;
	ASSERT_TRUE(ReadTyped(armor, Parse("Rating: 7\nOldRating: 3\n").GetRoot(), &read, {}, &report)) << Messages(report).CStr();
	EXPECT_EQ(read.Rating, 7);
	EXPECT_EQ(read.OldRating, 3);

	// Never written: not by a full WriteTree, not against a baseline, not by the inverse diff.
	CDataTree full;
	ASSERT_TRUE(WriteTree(armor, &read, nullptr, full, {}, &report)) << Messages(report).CStr();
	EXPECT_EQ(full.Find("Rating").GetText(), "7");
	EXPECT_FALSE(full.Find("OldRating").IsValid());
	const walkdeprecated::SArmor baseline;
	CDataTree overrides;
	ASSERT_TRUE(WriteTree(armor, &read, &baseline, overrides, {}, &report)) << Messages(report).CStr();
	EXPECT_EQ(overrides.GetRoot().GetCount(), 1u);
	EXPECT_FALSE(overrides.Find("OldRating").IsValid());
	const CDataTree diff = MakeOverrides(armor, Parse("Rating: 5\nOldRating: 1\n").GetRoot(),
		Parse("Rating: 5\nOldRating: 3\n").GetRoot());
	EXPECT_EQ(diff.GetRoot().GetCount(), 0u) << "a changed deprecated value is no override to write";
	// The usual save: Edited comes from WriteTree, so it lacks the deprecated key the baseline (a parent's effective
	// tree, a table's Defaults) still holds. That is no `~` to write either.
	const CDataTree dropped = MakeOverrides(armor, Parse("Rating: 5\nOldRating: 1\n").GetRoot(), full.GetRoot());
	EXPECT_EQ(dropped.GetRoot().GetCount(), 1u);
	EXPECT_FALSE(dropped.Find("OldRating").IsValid()) << "no tombstone for a deprecated key";
	const CDataTree same = MakeOverrides(armor, Parse("Rating: 5\nOldRating: 1\n").GetRoot(), Parse("Rating: 5\n").GetRoot());
	EXPECT_EQ(same.GetRoot().GetCount(), 0u);
}

// The edge flags of a reference: the registry's edge (gathering) and the cook sink's import (tree -> cooked) follow one
// rule (cooked::GetReferenceDepFlags), so the same field gives the same flags on both paths, Declared aside.
namespace walkedges
{
struct SEdgeKinds
{
	assets::TAssetRef<walktest::STarget> Hard;
	assets::TSoftAssetRef<walktest::STarget> Soft;
	assets::TAssetRef<walktest::STarget> EditorHard;
	assets::TRowRef<walktest::SRow> NoCookRow;
	assets::TSoftAssetRef<walktest::STarget> NoCookBundled;
	assets::TSoftAssetRef<walktest::STarget> BundledSoft;
};
}

FRT_DECLARE_TYPE(walkedges::SEdgeKinds, "WalkTest.EdgeKinds");

FRT_REFLECT_STRUCT(walkedges::SEdgeKinds, meta::DataAsset)
	FRT_FIELD(Hard)
	FRT_FIELD(Soft)
	FRT_FIELD(EditorHard, meta::EditorOnly)
	FRT_FIELD(NoCookRow, meta::NoCook)
	FRT_FIELD(NoCookBundled, meta::NoCook, meta::Bundle("UI"))
	FRT_FIELD(BundledSoft, meta::Bundle("UI"))
FRT_REFLECT_END()

TEST(TreeWalkersTest, AGatheredEdgeHasTheFlagsTheCookSinkSeesForTheSameField)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes walkTypes;
	ASSERT_TRUE(walkTypes.Types.IsRegistered());
	test::CScopedTestTypes types { test::TypeDescOf<walkedges::SEdgeKinds>() };
	ASSERT_TRUE(types.IsRegistered()) << FString(CTypeRegistry::Get().GetLastErrorText()).CStr();
	const TypeId kinds = test::CScopedTestTypes::Find<walkedges::SEdgeKinds>();
	const char* const fields[] = { "Hard", "Soft", "EditorHard", "NoCookRow", "NoCookBundled", "BundledSoft" };
	FString text("$type: WalkTest.EdgeKinds\n");
	for (uint32 i = 0u; i < std::size(fields); ++i)
	{
		const bool bRow = FStringView(fields[i]) == "NoCookRow";
		text += FString::Format("{}: {{ $asset: 0a1b2c3d4e5f40718293a4b5c6d7e8{:02x}{} }}\n", fields[i], i, bRow ? ", row: Rifle556" : "");
	}
	const CDataTree document = Parse(text.View());

	// The cook sink, dev variant (EditorOnly fields included), in descriptor order.
	SRecordingSink sink;
	std::vector<uint8> bytes;
	const HDataNode layers[] = { document.GetRoot() };
	ASSERT_TRUE(WriteCookedFromTree(kinds, layers, sink, bytes, cooked::EVariant::Dev));
	ASSERT_EQ(sink.Calls.size(), std::size(fields));

	// The gathered edges, by field path.
	assets::SAnalyzeInput input;
	input.FileMountPath = FString("/Project/Data/Kinds.frt");
	input.SourceFile = FString("Content/Data/Kinds.frt");
	assets::SAnalyzeResult result;
	assets::GatherFromTree(kinds, InvalidTypeId, document, input, result);
	for (uint32 i = 0u; i < std::size(fields); ++i)
	{
		const auto edge = std::find_if(result.Edges.begin(), result.Edges.end(),
			[&] (const assets::SEdgeDecl& Edge) { return Edge.FieldPath == fields[i]; });
		ASSERT_NE(edge, result.Edges.end()) << fields[i];
		EXPECT_EQ(edge->Flags & ~assets::EDepFlags::Declared, sink.Calls[i].second) << fields[i];
	}
	// The rule itself, as both paths now apply it.
	EXPECT_EQ(sink.Calls[0].second, assets::EDepFlags::Hard);
	EXPECT_EQ(sink.Calls[1].second, assets::EDepFlags {});
	EXPECT_EQ(sink.Calls[2].second, assets::EDepFlags::Hard | assets::EDepFlags::EditorOnly);
	EXPECT_EQ(sink.Calls[3].second, assets::EDepFlags::Hard | assets::EDepFlags::Row | assets::EDepFlags::EditorOnly);
	EXPECT_EQ(sink.Calls[4].second, assets::EDepFlags::EditorOnly | assets::EDepFlags::Bundle);
	EXPECT_EQ(sink.Calls[5].second, assets::EDepFlags::Bundle);
}

TEST(TreeWalkersTest, AFormerNameIsReadSetsTheRedirectBitAndIsRenamedOnTheWorkingCopy)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	SLoadout loadout;
	SWalkReport report;
	ASSERT_TRUE(ReadTyped(types.Loadout, Parse("ClipSize: 44\n").GetRoot(), &loadout, {}, &report));
	EXPECT_EQ(loadout.MagazineSize, 44);
	EXPECT_TRUE(report.bThroughRedirect);

	// The current name wins over a former one beside it.
	SWalkReport both;
	ASSERT_TRUE(ReadTyped(types.Loadout, Parse("ClipSize: 44\nMagazineSize: 12\n").GetRoot(), &loadout, {}, &both));
	EXPECT_EQ(loadout.MagazineSize, 12);
	EXPECT_FALSE(both.bThroughRedirect);

	// The effective value says so too when the FormerName comes through a merge of more than one layer.
	const CDataTree lower = Parse("Damage: 1\n");
	const CDataTree upper = Parse("ClipSize: 45\n");
	const HDataNode layers[] = { lower.GetRoot(), upper.GetRoot() };
	SLoadout effective;
	SWalkReport merged;
	ASSERT_TRUE(ReadEffective(types.Loadout, layers, &effective, {}, &merged)) << Messages(merged).CStr();
	EXPECT_EQ(effective.MagazineSize, 45);
	EXPECT_EQ(effective.Damage, 1.f);
	EXPECT_TRUE(merged.bThroughRedirect);
	SWalkReport current;
	const CDataTree renamed = Parse("MagazineSize: 45\n");
	const HDataNode currentLayers[] = { lower.GetRoot(), renamed.GetRoot() };
	ASSERT_TRUE(ReadEffective(types.Loadout, currentLayers, &effective, {}, &current));
	EXPECT_FALSE(current.bThroughRedirect);

	CDataTreeEdit edit(Parse("ClipSize: 44\nParts: {}\n"));
	EXPECT_TRUE(ApplyFormerNames(types.Loadout, edit, edit.GetRoot()));
	EXPECT_EQ(edit.Finish().Find("MagazineSize").GetText(), "44");
	EXPECT_FALSE(ApplyFormerNames(types.Loadout, edit, edit.GetRoot()));
}

TEST(TreeWalkersTest, AValueItsFieldCannotTakeIsAnErrorNamingItsFieldPathAndTheFieldKeepsItsValue)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	FString text(
		"Damage: lots\n"
		"Small: 300\n"
		"DamageType: Laser\n"
		"Recoil: [1, 2]\n"
		"Counts: { a: 1.5 }\n"
		"Muzzle: { $asset: 1b2c3d4e5f604182a3b4c5d6e7f80912, row: Rifle556 }\n");
	text += "FireModes: { Burst: { Rate: fast, Name: Other } }\n";
	SLoadout loadout;
	SWalkReport report;
	EXPECT_FALSE(ReadTyped(types.Loadout, Parse(text.View()).GetRoot(), &loadout, {}, &report));
	const auto find = [&report] (FStringView Path) -> const SDiagnostic*
	{
		for (const SDiagnostic& diagnostic : report.Diagnostics)
		{
			if (diagnostic.FieldPath == Path)
			{
				return &diagnostic;
			}
		}
		return nullptr;
	};
	ASSERT_NE(find("Damage"), nullptr) << Messages(report).CStr();
	EXPECT_EQ(find("Damage")->Line, 1u);
	EXPECT_EQ(find("Damage")->Column, 9u);
	EXPECT_EQ(loadout.Damage, 10.f);
	ASSERT_NE(find("Small"), nullptr);
	EXPECT_TRUE(find("Small")->Message.View().Contains("outside the range of int8"));
	EXPECT_NE(find("DamageType"), nullptr);
	EXPECT_NE(find("Recoil"), nullptr);
	EXPECT_NE(find("Counts.a"), nullptr);
	EXPECT_NE(find("Muzzle"), nullptr);
	EXPECT_NE(find("FireModes.Burst.Rate"), nullptr) << Messages(report).CStr();
	EXPECT_NE(find("FireModes.Burst.Name"), nullptr);                  // the key field disagrees with the entry's key
	EXPECT_EQ(report.Diagnostics.front().Severity, ESeverity::Error);
}

TEST(TreeWalkersTest, ScalarsConvertByTheBuiltInTableAndNothingElse)
{
	const CDataTree tree = Parse(
		"int: 5\nneg: -7\nbig: 18446744073709551615\nfloat: 2.5\nexp: 1e3\nyes: true\nzero: 0\ntwo: 2\nquoted: '5'\n"
		"word: abc\nmax: 3.4028235e+38\nnil: ~\nmap: {}\n");
	const auto read = [&tree] (FStringView Key, EKind To, uint64& Bits, FString* Message = nullptr)
	{
		return ReadScalarAs(tree.Find(Key), To, Bits, Message);
	};
	uint64 bits = 0u;
	FString message;
	// integer to any width, range-checked
	EXPECT_TRUE(read("int", EKind::Int8, bits));
	EXPECT_EQ(bits, 5u);
	EXPECT_TRUE(read("neg", EKind::Int16, bits));
	EXPECT_EQ(static_cast<int16>(bits), -7);
	EXPECT_FALSE(read("neg", EKind::UInt32, bits, &message));
	EXPECT_TRUE(message.View().Contains("outside the range of uint32"));
	EXPECT_TRUE(read("big", EKind::UInt64, bits));
	EXPECT_EQ(bits, 18446744073709551615ull);
	EXPECT_FALSE(read("big", EKind::Int64, bits));
	// integer to float and double; double to float, straight from the text
	EXPECT_TRUE(read("int", EKind::Float, bits));
	EXPECT_EQ(std::bit_cast<float>(static_cast<uint32>(bits)), 5.f);
	EXPECT_TRUE(read("exp", EKind::Double, bits));
	EXPECT_EQ(std::bit_cast<double>(bits), 1000.0);
	EXPECT_TRUE(read("max", EKind::Float, bits));
	EXPECT_EQ(std::bit_cast<float>(static_cast<uint32>(bits)), 3.4028235e+38f);
	// bool to integer, integer 0/1 to bool
	EXPECT_TRUE(read("yes", EKind::Int32, bits));
	EXPECT_EQ(bits, 1u);
	EXPECT_TRUE(read("zero", EKind::Bool, bits));
	EXPECT_EQ(bits, 0u);
	EXPECT_FALSE(read("two", EKind::Bool, bits));
	// nothing else
	EXPECT_FALSE(read("float", EKind::Int32, bits, &message));
	EXPECT_TRUE(message.View().Contains("upgrader")) << message.CStr();
	EXPECT_FALSE(read("yes", EKind::Float, bits));
	EXPECT_FALSE(read("quoted", EKind::Int32, bits));                  // a quoted '5' is text
	EXPECT_FALSE(read("word", EKind::Double, bits));
	EXPECT_FALSE(read("nil", EKind::Int32, bits));
	EXPECT_FALSE(read("map", EKind::Int32, bits));
	EXPECT_FALSE(read("int", EKind::String, bits));                    // not a scalar kind of this function

	EXPECT_EQ(InferScalarKind(tree.Find("int")), EScalarSense::Integer);
	EXPECT_EQ(InferScalarKind(tree.Find("big")), EScalarSense::Integer);
	EXPECT_EQ(InferScalarKind(tree.Find("exp")), EScalarSense::Number);
	EXPECT_EQ(InferScalarKind(tree.Find("yes")), EScalarSense::Bool);
	EXPECT_EQ(InferScalarKind(tree.Find("quoted")), EScalarSense::Text);
	EXPECT_EQ(InferScalarKind(tree.Find("nil")), EScalarSense::Absent);
	EXPECT_EQ(InferScalarKind(tree.Find("map")), EScalarSense::Collection);

	FString text;
	AppendScalarText(text, EKind::Float, std::bit_cast<uint32>(0.1f));
	EXPECT_EQ(text, "0.1");
	text.Clear();
	AppendScalarText(text, EKind::Int8, static_cast<uint64>(-5));
	EXPECT_EQ(text, "-5");
}

TEST(TreeWalkersTest, AnEnumReadsByNameQuotedOrNotAndAStringTakesAnyScalar)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	SLoadout loadout;
	SWalkReport report;
	ASSERT_TRUE(ReadTyped(types.Loadout, Parse("DamageType: \"Fire\"\nDisplayName: 2024\nModes: []\n").GetRoot(), &loadout, {},
		&report)) << Messages(report).CStr();
	EXPECT_EQ(loadout.DamageType, EDamage::Fire);
	EXPECT_EQ(loadout.DisplayName, "2024");
	EXPECT_EQ(loadout.Modes, EModes::None);
	EXPECT_FALSE(ReadTyped(types.Loadout, Parse("DamageType: 1\n").GetRoot(), &loadout));   // no integer to enum conversion
}

TEST(TreeWalkersTest, AKeyedArrayAndAStringMapMergeWithTheEntriesOfTheirCppDefaultPerKeyOnEveryPath)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered()) << FString(CTypeRegistry::Get().GetLastErrorText()).CStr();
	const auto effective = [&types] (std::initializer_list<HDataNode> Layers)
	{
		SKit kit;
		SWalkReport report;
		EXPECT_TRUE(ReadEffective(types.Kit, std::span<const HDataNode>(Layers.begin(), Layers.size()), &kit, {}, &report))
			<< Messages(report).CStr();
		return kit;
	};

	// A string map: the document's keys join the C++ default's (Fire: 10); a tombstone removes a default entry.
	const CDataTree ice = Parse("Resist: { Ice: 5 }\n");
	SKit kit = effective({ ice.GetRoot() });
	ASSERT_EQ(kit.Resist.size(), 2u);
	EXPECT_EQ(kit.Resist[FString("Fire")], 10);
	EXPECT_EQ(kit.Resist[FString("Ice")], 5);
	const CDataTree noFire = Parse("Resist: { Fire: ~ }\n");
	EXPECT_TRUE(effective({ noFire.GetRoot() }).Resist.empty());

	// A table row: C++ default < Defaults < the row, per key.
	const CDataTree table = Parse("Defaults: { Resist: { Ice: 5 } }\nRows: { A: { Resist: { Shock: 1 } } }\n");
	kit = effective({ table.Find("Defaults"), table.Find("Rows.A") });
	EXPECT_EQ(kit.Resist.size(), 3u);
	EXPECT_EQ(kit.Resist[FString("Shock")], 1);

	// A string map of references merges per key with the entries of a lower layer, the table's Defaults (M6 decision 7: no
	// C++ default holds a reference).
	const FString kitDefaults = KitDefaults();
	const CDataTree defaultsLayer = Parse(kitDefaults.View());
	const FString iconsText = FString::Format("Icons: {{ Ice: {{ $asset: {}, path: /Project/Data/Target.frt }} }}\n", TargetGuid);
	const CDataTree icons = Parse(iconsText.View());
	kit = effective({ defaultsLayer.GetRoot(), icons.GetRoot() });
	ASSERT_EQ(kit.Icons.size(), 2u);
	EXPECT_EQ(kit.Icons[FString("Fire")].Id, IconId());
	EXPECT_EQ(kit.Icons[FString("Ice")].Id, TargetId());

	// A keyed array: the same per key, read in key order.
	const CDataTree modes = Parse("Modes: { Burst: { Rate: 1200 }, Auto: ~ }\n");
	kit = effective({ modes.GetRoot() });
	ASSERT_EQ(kit.Modes.Count(), 2u);
	EXPECT_EQ(kit.Modes[0].Name, "Burst");
	EXPECT_EQ(kit.Modes[0].Rate, 1200.f);
	EXPECT_EQ(kit.Modes[1].Name, "Single");
	EXPECT_EQ(kit.Modes[1].Rate, 300.f);

	// The inverse: an object changed from the default writes only what changed, per key, and reads back as itself.
	const SKit baseline;
	SKit object;
	object.Resist[FString("Ice")] = 5;
	object.Modes = { SFireMode { "Single", 300.f, 0 } };
	CDataTree overrides;
	SWalkReport report;
	ASSERT_TRUE(WriteTree(types.Kit, &object, &baseline, overrides, {}, &report)) << Messages(report).CStr();
	EXPECT_EQ(overrides.Find("Resist.Ice").GetText(), "5");
	EXPECT_FALSE(overrides.Find("Resist.Fire").IsValid());
	EXPECT_TRUE(overrides.Find("Modes.Auto").IsNull());
	EXPECT_FALSE(overrides.Find("Modes.Single").IsValid());
	const SKit read = effective({ overrides.GetRoot() });
	EXPECT_EQ(Fingerprint(types.Kit, &read), Fingerprint(types.Kit, &object));

	// Tree -> cooked merges the same way, and a lower layer's references keep the edge flags of the field holding them
	// (Gear is EditorOnly and Bundle: its hard reference is Hard and EditorOnly, its soft one EditorOnly and Bundle).
	ExpectCookAgreesWithTheEffectiveValue(types.Kit, {}, "{}\n");
	ExpectCookAgreesWithTheEffectiveValue(types.Kit, kitDefaults.View(), "{}\n");
	ExpectCookAgreesWithTheEffectiveValue(types.Kit, kitDefaults.View(), "Resist: { Ice: 5 }\n");
	ExpectCookAgreesWithTheEffectiveValue(types.Kit, kitDefaults.View(), iconsText.View());
	ExpectCookAgreesWithTheEffectiveValue(types.Kit, kitDefaults.View(), "Modes: { Burst: { Rate: 1200 }, Auto: ~ }\n");
	SRecordingSink sink;
	std::vector<uint8> bytes;
	const CDataTree empty = Parse("{}\n");
	const HDataNode emptyLayers[] = { defaultsLayer.GetRoot(), empty.GetRoot() };
	ASSERT_TRUE(WriteCookedFromTree(types.Kit, emptyLayers, sink, bytes, cooked::EVariant::Dev));
	ASSERT_GE(sink.Calls.size(), 2u);
	EXPECT_EQ(sink.Calls[sink.Calls.size() - 2u], std::make_pair(TargetId(), assets::EDepFlags::Hard | assets::EDepFlags::EditorOnly));
	EXPECT_EQ(sink.Calls.back(), std::make_pair(IconId(), assets::EDepFlags::EditorOnly | assets::EDepFlags::Bundle));
}

TEST(TreeWalkersTest, AKeyedArrayTakenFromAnElementsDefaultIsCookedInKeyOrder)
{
	// The typed writer sorts a keyed array by its key wherever it sits; the tree-to-cooked walker writes a default it
	// takes from an element's default (the field absent from the new element) the same way: '[ {} ]' cooks as its
	// effective value does, the keyed default one struct deep or two, and reads back with Auto (3 rounds) first.
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	const test::CScopedTestTypes packTypes { test::TypeDescOf<walkdefault::SPack>() };
	ASSERT_TRUE(packTypes.IsRegistered()) << FString(CTypeRegistry::Get().GetLastErrorText()).CStr();
	const TypeId pack = test::CScopedTestTypes::Find<walkdefault::SPack>();
	for (const FStringView text : { FStringView("Entries: [ {} ]\n"), FStringView("Holders: [ {} ]\n"),
		FStringView("Entries: [ {}, {} ]\nHolders: [ { Entry: {} }, {} ]\n") })
	{
		SCOPED_TRACE(::testing::Message() << "document: " << FString(text).CStr());
		const CDataTree document = Parse(text);
		const HDataNode layers[] = { document.GetRoot() };
		walkdefault::SPack effective;
		SWalkReport report;
		ASSERT_TRUE(ReadEffective(pack, layers, &effective, {}, &report)) << Messages(report).CStr();
		for (const cooked::EVariant variant : { cooked::EVariant::Dev, cooked::EVariant::Cook })
		{
			SRecordingSink sink;
			std::vector<uint8> bytes;
			EXPECT_TRUE(WriteCookedFromTree(pack, layers, sink, bytes, variant, {}, &report)) << Messages(report).CStr();
			SRecordingSink typedSink;
			std::vector<uint8> typedBytes;
			ASSERT_TRUE(cooked::WriteValue(CTypeRegistry::Get(), pack, &effective, variant,
				cooked::SReferenceSink { &typedSink, &ForwardToRecorder }, typedBytes));
			EXPECT_EQ(bytes, typedBytes);
			EXPECT_TRUE(sink.Calls.empty() && typedSink.Calls.empty());
			walkdefault::SPack cooked;
			ASSERT_EQ(ReadCooked(pack, bytes, &cooked, {}, variant), bytes.size());
			const TArray<walkdefault::SShot>& shots = !cooked.Entries.IsEmpty() ? cooked.Entries[0].Shots : cooked.Holders[0].Entry.Shots;
			ASSERT_EQ(shots.Count(), 2u);
			EXPECT_EQ(shots[0].Name, "Auto") << "the key order";
			EXPECT_EQ(shots[0].Rounds, 3);
			EXPECT_EQ(shots[1].Name, "Single");
		}
	}
}

TEST(TreeWalkersTest, ANullEmptiesAnOptionalOrAReferenceAndIsATombstoneEverywhereElseOnEveryPath)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered()) << FString(CTypeRegistry::Get().GetLastErrorText()).CStr();
	FString text("Charge: ~\nIcon: ~\nResist: { Ice: ~, Shock: 2 }\nIcons: { Fire: ~ }\n");
	text += "Modes: { Burst: ~ }\n";
	const CDataTree document = Parse(text.View());
	// The references' lower layer is the table's Defaults (M6 decision 7: no C++ default holds a reference).
	const FString kitDefaults = KitDefaults();
	const CDataTree defaultsLayer = Parse(kitDefaults.View());
	const HDataNode layers[] = { defaultsLayer.GetRoot(), document.GetRoot() };

	// As written onto an instance that holds the references: the optional and the reference are empty, a null entry is no
	// entry (not one of 0 or a default element).
	SKit asWritten;
	asWritten.Icon.Id = TargetId();
	asWritten.Icons[FString("Fire")].Id = IconId();
	SWalkReport report;
	ASSERT_TRUE(ReadTyped(types.Kit, document.GetRoot(), &asWritten, {}, &report)) << Messages(report).CStr();
	EXPECT_FALSE(asWritten.Charge.has_value());
	EXPECT_FALSE(asWritten.Icon.Id.IsValid());
	EXPECT_EQ(asWritten.Resist.size(), 1u);
	EXPECT_EQ(asWritten.Resist.count(FString("Ice")), 0u);
	EXPECT_TRUE(asWritten.Icons.empty());
	EXPECT_EQ(asWritten.Modes.Count(), 0u);

	// The effective value: the same nulls over the C++ defaults and the Defaults layer (an engaged default or a lower
	// layer's reference does not come back).
	SKit effective;
	ASSERT_TRUE(ReadEffective(types.Kit, layers, &effective, {}, &report)) << Messages(report).CStr();
	EXPECT_FALSE(effective.Charge.has_value());
	EXPECT_FALSE(effective.Icon.Id.IsValid());
	EXPECT_EQ(effective.Resist.size(), 2u);   // the default's Fire and the document's Shock
	EXPECT_TRUE(effective.Icons.empty());     // the Defaults layer's Fire removed
	EXPECT_EQ(effective.Modes.Count(), 2u);
	EXPECT_EQ(effective.Gear.Hard.Id, TargetId()) << "what the row leaves alone comes from the Defaults layer";
	// Tree -> cooked -> typed says the same.
	ExpectCookAgreesWithTheEffectiveValue(types.Kit, kitDefaults.View(), text.View());

	// Over a lower layer's value the null is still the empty value, not a way back to the C++ default.
	const CDataTree lower = Parse("Charge: 7\n");
	const CDataTree upper = Parse("Charge: ~\n");
	const HDataNode stack[] = { lower.GetRoot(), upper.GetRoot() };
	const CDataTree merged = MergeLayers(types.Kit, stack);
	EXPECT_TRUE(merged.Find("Charge").IsValid());
	EXPECT_TRUE(merged.Find("Charge").IsNull());
	SKit overLower;
	ASSERT_TRUE(ReadEffective(types.Kit, stack, &overLower));
	EXPECT_FALSE(overLower.Charge.has_value());

	// Typed -> tree -> typed keeps an empty optional and a null reference against an engaged default and a referenced
	// Defaults layer, with or without a baseline (the Defaults layer's effective value, as a row's overrides are written).
	const CFakeReferences references = MakeReferences();
	SWalkOptions options;
	options.References = &references;
	const HDataNode defaultsOnly[] = { defaultsLayer.GetRoot() };
	SKit baseline;
	ASSERT_TRUE(ReadEffective(types.Kit, defaultsOnly, &baseline, {}, &report)) << Messages(report).CStr();
	ASSERT_EQ(baseline.Icon.Id, TargetId());
	SKit cleared = baseline;
	cleared.Charge.reset();
	cleared.Icon.Id = {};
	CDataTree full;
	ASSERT_TRUE(WriteTree(types.Kit, &cleared, nullptr, full, options, &report)) << Messages(report).CStr();
	EXPECT_TRUE(full.Find("Charge").IsValid());
	EXPECT_TRUE(full.Find("Charge").IsNull());
	SKit back;
	ASSERT_TRUE(ReadTyped(types.Kit, full.GetRoot(), &back, options, &report)) << Messages(report).CStr();
	EXPECT_FALSE(back.Charge.has_value());
	EXPECT_FALSE(back.Icon.Id.IsValid());
	CDataTree overrides;
	ASSERT_TRUE(WriteTree(types.Kit, &cleared, &baseline, overrides, {}, &report)) << Messages(report).CStr();
	EXPECT_EQ(overrides.GetRoot().GetCount(), 2u);
	EXPECT_TRUE(overrides.Find("Charge").IsNull());
	EXPECT_TRUE(overrides.Find("Icon").IsNull());
	const HDataNode overrideLayers[] = { defaultsLayer.GetRoot(), overrides.GetRoot() };
	SKit reread;
	ASSERT_TRUE(ReadEffective(types.Kit, overrideLayers, &reread, {}, &report)) << Messages(report).CStr();
	EXPECT_FALSE(reread.Charge.has_value());
	EXPECT_FALSE(reread.Icon.Id.IsValid());
	std::swap(cleared.Modes[0], cleared.Modes[1]);   // a keyed array reads back in key order
	EXPECT_EQ(Fingerprint(types.Kit, &reread), Fingerprint(types.Kit, &cleared));
}

TEST(TreeWalkersTest, ACorruptCookedCountIsRefusedWithoutReservingItsElements)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	const TypeId nodes = CTypeRegistry::Get().Find("Array<WalkTest.TreeNode>").Type;
	ASSERT_NE(nodes, InvalidTypeId);
	// A count as large as the bytes after it (the reader's only cheap bound) of an element far larger than a byte:
	// reserving all of it would ask the 64 MB test pool for more than it holds.
	constexpr uint32 count = 4u * 1024u * 1024u;
	ASSERT_GT(static_cast<uint64>(count) * sizeof(STreeNode), 64ull * 1024ull * 1024ull);
	std::vector<uint8> bytes;
	cooked::WriteCount(bytes, count);
	bytes.resize(bytes.size() + count, uint8 { 0xFFu });   // the first element's name claims 4 GB
	TArray<STreeNode> read;
	EXPECT_EQ(ReadCooked(nodes, bytes, &read, {}), 0u);
}
