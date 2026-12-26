// Reflected access (Reflect/ReflectedAccess.h; design §12, §12.3; M6 decisions 44 and 45, [G6], [G7]; piece F6): a typed
// instance read through CTypedInstanceAccess shows its fields in descriptor order (a base's first, transient members left
// out), and every value it shows is what ReadTyped reads back into the same type, at any depth (nested structs, keyed
// arrays by key with the key field marked, plain arrays by index, string maps, components); presence is "differs from
// the C++ default"; it is read-only (RequestEdit refuses and changes nothing); field paths resolve by the walkers' rules,
// a former name naming its field for every read (own keys still under one are present), and a `$`-key or an unknown name
// names nothing; SReflectedEdit is the copyable, comparable record the undo stack keeps; an accessor is neither copied
// nor moved (its nodes point into its own trees).
#include <gtest/gtest.h>

#include <algorithm>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "WalkerTestTypes.h"

#include "Reflect/DataTreeEdit.h"
#include "Reflect/ReflectedAccess.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::reflect;
using namespace walktest;


namespace reflaccess
{
// Former names below the root: a nested struct's field and the field holding the struct are both renamed.
struct SPace
{
	int32 Speed = 1;   // formerly Pace
};


struct SRenamed
{
	SPace Stats;   // formerly Numbers
	TStringMap<SPace> ByMode;
};
}


FRT_DECLARE_TYPE(reflaccess::SPace, "ReflectedAccess.Pace");
FRT_DECLARE_TYPE(reflaccess::SRenamed, "ReflectedAccess.Renamed");

FRT_REFLECT_STRUCT(reflaccess::SPace)
	FRT_FIELD(Speed, meta::FormerNames("Pace"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(reflaccess::SRenamed, meta::DataAsset)
	FRT_FIELD(Stats, meta::FormerNames("Numbers"))
	FRT_FIELD(ByMode)
FRT_REFLECT_END()


namespace
{
// J6's shape: an accessor over a source's own keys and their merged value, holding both trees.
class CLayersOver final : public CTreeLayersAccess
{
public:
	CLayersOver (TypeId InType, CDataTree InOwn, CDataTree InEffective)
		: CTreeLayersAccess(InType, {})
		, OwnTree(std::move(InOwn))
		, EffectiveTree(std::move(InEffective))
	{
		SetTrees(OwnTree.GetRoot(), EffectiveTree.GetRoot());
	}

private:
	CDataTree OwnTree;
	CDataTree EffectiveTree;
};


std::vector<FString> FieldPaths (const IReflectedAccess& Access, FStringView Path)
{
	std::vector<FString> paths;
	EXPECT_TRUE(Access.ForEachField(Path, [&paths] (const SReflectedField& Field) { paths.push_back(Field.Path); }));
	return paths;
}

// A loadout with a value in every field, none of them the default.
void FillLoadout (SLoadout& L)
{
	L.DisplayName = "Rifle \"Mk2\"";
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
	L.FireModes.Add(SFireMode { "Auto", 900.f, 3 });
	L.Counts[FString("b")] = 2;
	L.Counts[FString("a")] = 1;
	L.Charge = 42;
	L.Muzzle.Id = TargetId();
	L.Icon.Id = IconId();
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

std::vector<FString> FieldNames (const IReflectedAccess& Access, FStringView Path)
{
	std::vector<FString> names;
	EXPECT_TRUE(
		Access.ForEachField(Path, [&names] (const SReflectedField& Field) { names.emplace_back(Field.Field->Name); }));
	return names;
}
}


TEST(
	ReflectedAccessTest,
	ATypedInstanceShowsItsFieldsInDescriptorOrderAndEveryValueReadsBackThroughReadTypedAsTheInstance)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	const CFakeReferences references = MakeReferences();
	SWalkOptions options;
	options.References = &references;
	SLoadout loadout;
	FillLoadout(loadout);
	const CTypedInstanceAccess access(types.Loadout, &loadout, options);
	EXPECT_EQ(access.GetType(), types.Loadout);
	EXPECT_TRUE(access.GetReport().Diagnostics.empty());

	// Descriptor order, not member order (TreeWalkersTest.cpp's FRT_REFLECT_STRUCT of WalkTest.Loadout).
	const std::vector<FString> expected = {
		"DisplayName", "Damage", "Precise", "Small", "Big", "bAuto", "DamageType", "Modes", "Recoil", "Sway", "Ammo",
		"FireModes", "Counts", "Charge", "Muzzle", "Icon", "AmmoRow", "Tint", "MagazineSize", "Notes", "Health", "Parts"
	};
	EXPECT_EQ(FieldNames(access, ""), expected);

	// The values, put back together field by field, read back through ReadTyped as the instance; every one differs from its
	// C++ default, so every one is present.
	CDataTreeEdit assembled;
	const uint32 root = assembled.ResetToMap();
	ASSERT_TRUE(access.ForEachField("", [&] (const SReflectedField& Field)
	{
		EXPECT_TRUE(Field.Value.IsValid()) << Field.Path.CStr();
		EXPECT_TRUE(Field.bPresent) << Field.Path.CStr();
		EXPECT_FALSE(Field.bKeyField);
		EXPECT_EQ(Field.Path, Field.Field->Name);
		(void)assembled.SetSubtree(root, Field.Field->Name, Field.Value);
	}));
	const CDataTree tree = assembled.Finish();
	SLoadout readBack;
	SWalkReport report;
	ASSERT_TRUE(ReadTyped(types.Loadout, tree.GetRoot(), &readBack, options, &report));
	EXPECT_EQ(Fingerprint(types.Loadout, &readBack), Fingerprint(types.Loadout, &loadout));

	// Nested values by path, each what ReadTyped reads into its field's type.
	SRecoil recoil;
	ASSERT_TRUE(ReadTyped(types.Recoil, access.Read("Recoil"), &recoil));
	EXPECT_EQ(recoil.Pitch, 3.f);
	EXPECT_EQ(recoil.Yaw, 4.f);
	EXPECT_EQ(access.Read("Recoil.Yaw").GetText(), "4");
	EXPECT_EQ(access.Read("FireModes.Auto.Burst").GetText(), "3") << "a keyed array's element by its key";
	EXPECT_EQ(access.Read("Ammo.1").GetText(), "-8") << "a plain array's by its index";
	EXPECT_EQ(access.Read("Counts.b").GetText(), "2");
	EXPECT_EQ(access.Read("Parts.$00000000000000a1.Max").GetText(), "2") << "a string map's `$`-id key is an entry";
	EXPECT_EQ(access.Read("Charge").GetText(), "42") << "an optional is its value";
	EXPECT_EQ(access.Read("Icon").FindChild("$asset").GetText(), FStringView(IconGuid));

	// A struct below the root: its fields, a keyed element's key field marked and given no node.
	EXPECT_EQ(FieldNames(access, "Recoil"), (std::vector<FString> { "Pitch", "Yaw" }));
	std::vector<std::pair<FString, bool>> modeFields;
	ASSERT_TRUE(access.ForEachField("FireModes.Auto", [&] (const SReflectedField& Field)
	{
		modeFields.emplace_back(Field.Path, Field.bKeyField);
		EXPECT_EQ(Field.Value.IsValid(), !Field.bKeyField) << Field.Path.CStr();
	}));
	EXPECT_EQ(
		modeFields,
		(std::vector<std::pair<FString, bool>> {
			{ "FireModes.Auto.Name", true },
			{ "FireModes.Auto.Rate", false },
			{ "FireModes.Auto.Burst", false }
		}));
	EXPECT_EQ(FieldNames(access, "Parts.$00000000000000a1"), (std::vector<FString> { "Current", "Max" }));
	EXPECT_FALSE(access.ForEachField("Ammo", [] (const SReflectedField&) { ADD_FAILURE(); })) << "no struct";
	EXPECT_FALSE(access.ForEachField("FireModes.Burst", [] (const SReflectedField&) { ADD_FAILURE(); }))
		<< "no such entry";
}

TEST(ReflectedAccessTest, PresenceIsWhatDiffersFromTheCppDefaultAndATypedInstanceIsReadOnly)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	const SLoadout defaults;
	const CTypedInstanceAccess untouched(types.Loadout, &defaults);
	ASSERT_TRUE(untouched.ForEachField(
		"", [] (const SReflectedField& Field) { EXPECT_FALSE(Field.bPresent) << Field.Path.CStr(); }));

	// A plain struct overrides whole (its every sub-field is the override, as a document writes it), an Instanceable one
	// per sub-field (§6.5's granularity, MakeOverrides).
	SLoadout changed;
	changed.Damage = 25.f;
	changed.Recoil.Pitch = 9.f;
	changed.Sway.Yaw = 8.f;
	CTypedInstanceAccess access(types.Loadout, &changed);
	std::vector<FString> present;
	ASSERT_TRUE(access.ForEachField("", [&present] (const SReflectedField& Field)
	{
		if (Field.bPresent)
		{
			present.push_back(Field.Path);
		}
	}));
	EXPECT_EQ(present, (std::vector<FString> { "Damage", "Recoil", "Sway" }));
	EXPECT_TRUE(access.IsPresent("Recoil.Pitch"));
	EXPECT_TRUE(access.IsPresent("Recoil.Yaw")) << "a plain struct is one value";
	EXPECT_TRUE(access.IsPresent("Sway.Yaw"));
	EXPECT_FALSE(access.IsPresent("Sway.Pitch")) << "an Instanceable struct's sub-fields are overrides of their own";
	EXPECT_FALSE(access.IsPresent("")) << "the root is no key";

	// Read-only: every op is refused and nothing changes.
	EXPECT_TRUE(access.IsReadOnly());
	SReflectedEdit edit;
	edit.Op = EReflectedEditOp::Set;
	edit.FieldPath = FString("Damage");
	CDataTreeEdit value;
	(void)value.ResetToMap();
	edit.Value = value.Finish();
	for (const EReflectedEditOp op : {
		EReflectedEditOp::Set, EReflectedEditOp::Reset, EReflectedEditOp::AddKey, EReflectedEditOp::RemoveKey,
		EReflectedEditOp::MoveItem
	})
	{
		edit.Op = op;
		EXPECT_FALSE(access.RequestEdit(edit));
	}
	EXPECT_EQ(access.Read("Damage").GetText(), "25");

	// The record the undo stack keeps: copies compare equal, a changed field does not.
	const SReflectedEdit copy = edit;
	EXPECT_EQ(copy, edit);
	SReflectedEdit moved = copy;
	moved.ToIndex = 2u;
	EXPECT_FALSE(moved == edit);
}

TEST(ReflectedAccessTest, AFormerNameNamesItsFieldForEveryReadAndAnOwnKeyStillSayingOneIsPresent)
{
	// A path that resolves names a value: a former name at any depth reads, tests presence and enumerates as the current
	// name does; ForEachField and CanonicalReflectedPath spell current names; own keys that still say a former name (a
	// document not resaved since the rename) are present, the current name winning when both stand there.
	FRT_TEST_MEMORY_POOL();
	SWalkTypes walkTypes;
	const test::CScopedTestTypes types { test::TypeDescOf<reflaccess::SRenamed>() };
	ASSERT_TRUE(walkTypes.Types.IsRegistered() && types.IsRegistered());
	const CTypeRegistry& registry = CTypeRegistry::Get();
	const TypeId renamed = test::CScopedTestTypes::Find<reflaccess::SRenamed>();

	SLoadout loadout;
	loadout.MagazineSize = 40;
	const CTypedInstanceAccess loadoutAccess(walkTypes.Loadout, &loadout);
	EXPECT_EQ(loadoutAccess.Read("ClipSize").GetText(), "40");
	EXPECT_TRUE(loadoutAccess.IsPresent("ClipSize"));

	reflaccess::SRenamed value;
	value.Stats.Speed = 5;
	value.ByMode[FString("Pace")] = reflaccess::SPace { 3 };
	const CTypedInstanceAccess access(renamed, &value);
	EXPECT_EQ(access.Read("Numbers.Pace").GetText(), "5");
	EXPECT_EQ(access.Read("Stats.Pace").GetText(), "5");
	EXPECT_EQ(access.Read("Numbers.Speed").GetText(), "5");
	EXPECT_EQ(access.Read("ByMode.Pace.Pace").GetText(), "3")
		<< "an entry's key is its own, a former name below it is the field's";
	EXPECT_TRUE(access.IsPresent("Numbers.Pace"));
	EXPECT_FALSE(access.Read("Numbers.Nope").IsValid());
	EXPECT_EQ(FieldPaths(access, "Numbers"), (std::vector<FString> { "Stats.Speed" }));
	EXPECT_EQ(FieldPaths(access, "ByMode.Pace"), (std::vector<FString> { "ByMode.Pace.Speed" }));

	FString canonical("stale");
	EXPECT_TRUE(CanonicalReflectedPath(registry, renamed, "Numbers.Pace", canonical));
	EXPECT_EQ(canonical, "Stats.Speed");
	EXPECT_TRUE(CanonicalReflectedPath(registry, renamed, "ByMode.Pace.Pace", canonical));
	EXPECT_EQ(canonical, "ByMode.Pace.Speed");
	EXPECT_TRUE(CanonicalReflectedPath(registry, renamed, "", canonical));
	EXPECT_TRUE(canonical.IsEmpty());
	EXPECT_FALSE(CanonicalReflectedPath(registry, renamed, "Numbers.Nope", canonical));
	EXPECT_TRUE(canonical.IsEmpty());

	// Own keys under former names, the effective value merged by MergeLayers (which renames them on the way).
	const FStringView ownText = "Numbers: { Pace: 7 }\nByMode: { fast: { Pace: 9 } }\n";
	const CDataTree own = Parse(ownText);
	const HDataNode ownLayer[] = { own.GetRoot() };
	CLayersOver document(renamed, Parse(ownText), MergeLayers(renamed, ownLayer));
	EXPECT_EQ(document.Read("Stats.Speed").GetText(), "7");
	EXPECT_EQ(document.Read("Numbers.Pace").GetText(), "7");
	EXPECT_TRUE(document.IsPresent("Stats"));
	EXPECT_TRUE(document.IsPresent("Stats.Speed"));
	EXPECT_TRUE(document.IsPresent("ByMode.fast.Speed"));
	std::vector<std::pair<FString, bool>> shown;
	ASSERT_TRUE(document.ForEachField(
		"", [&shown] (const SReflectedField& Field) { shown.emplace_back(Field.Path, Field.bPresent); }));
	EXPECT_EQ(shown, (std::vector<std::pair<FString, bool>> { { "Stats", true }, { "ByMode", true } }));
	ASSERT_TRUE(document.ForEachField("Numbers", [] (const SReflectedField& Field)
	{
		EXPECT_EQ(Field.Path, "Stats.Speed");
		EXPECT_TRUE(Field.bPresent);
		EXPECT_EQ(Field.Value.GetText(), "7");
	}));

	// Both names in one map: the current name's key is the one, through either name.
	CLayersOver both(renamed, Parse("Stats: { Speed: 2, Pace: 8 }\n"), Parse("Stats: { Speed: 2, Pace: 8 }\n"));
	EXPECT_TRUE(both.IsPresent("Stats.Pace"));
	EXPECT_FALSE(both.IsPresent("Stats.Nope"));
	ASSERT_TRUE(
		both.ForEachField("Stats", [] (const SReflectedField& Field) { EXPECT_EQ(Field.Value.GetText(), "2"); }));
	EXPECT_EQ(both.Read("Stats.Pace").GetText(), "2");
	EXPECT_EQ(both.Read("Stats.Speed").GetText(), "2");
}

TEST(ReflectedAccessTest, AnAccessorIsNeitherCopiedNorMovedAndOneEmplacedInPlaceReadsItsOwnTrees)
{
	// An accessor's nodes point into the trees it holds: a copy or a move would read the source's trees after the source is
	// gone, so neither compiles, and the Loaded assets window's pattern (one accessor per selection, emplaced in place over
	// the last) reads the new instance's values with the old instance and accessor gone.
	static_assert(
		!std::is_copy_constructible_v<CTypedInstanceAccess> && !std::is_move_constructible_v<CTypedInstanceAccess>);
	static_assert(!std::is_copy_assignable_v<CTypedInstanceAccess> && !std::is_move_assignable_v<CTypedInstanceAccess>);
	static_assert(!std::is_copy_constructible_v<CTreeLayersAccess> && !std::is_move_constructible_v<CTreeLayersAccess>);
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	std::optional<CTypedInstanceAccess> selected;
	{
		SLoadout first;
		first.Damage = 25.f;
		selected.emplace(types.Loadout, &first);
		EXPECT_EQ(selected->Read("Damage").GetText(), "25");
	}
	EXPECT_EQ(selected->Read("Damage").GetText(), "25") << "the instance need not outlive the accessor";
	{
		SLoadout second;
		second.Damage = 50.f;
		second.Recoil.Pitch = 9.f;
		selected.emplace(types.Loadout, &second);
	}
	EXPECT_EQ(selected->Read("Damage").GetText(), "50");
	EXPECT_EQ(selected->Read("Recoil.Pitch").GetText(), "9");
	EXPECT_TRUE(selected->IsPresent("Recoil"));
}

TEST(ReflectedAccessTest, FieldPathsResolveByTheWalkersRulesAndADollarKeyOrAnUnknownNameNamesNothing)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	const CTypeRegistry& registry = CTypeRegistry::Get();
	const TypeId fireMode = registry.Find("WalkTest.FireMode").Type;

	const SReflectedPath keyed = ResolveReflectedPath(registry, types.Loadout, "FireModes.Burst");
	EXPECT_TRUE(keyed.bValid);
	EXPECT_EQ(keyed.Type, fireMode);
	EXPECT_EQ(keyed.KeyField, "Name");
	EXPECT_EQ(keyed.Field, nullptr) << "an entry, no field";
	const SReflectedPath rate = ResolveReflectedPath(registry, types.Loadout, "FireModes.Burst.Rate");
	ASSERT_TRUE(rate.bValid && rate.Field != nullptr);
	EXPECT_EQ(rate.Field->Name, "Rate");
	const SReflectedPath former = ResolveReflectedPath(registry, types.Loadout, "ClipSize");
	ASSERT_TRUE(former.bValid && former.Field != nullptr);
	EXPECT_EQ(former.Field->Name, "MagazineSize") << "a former name is accepted";
	EXPECT_TRUE(ResolveReflectedPath(registry, types.Loadout, "Counts.any key").bValid);
	EXPECT_TRUE(ResolveReflectedPath(registry, types.Loadout, "Charge").bValid);
	EXPECT_TRUE(ResolveReflectedPath(registry, types.Loadout, "Ammo.12").bValid);
	EXPECT_FALSE(ResolveReflectedPath(registry, types.Loadout, "Ammo.first").bValid) << "a plain array takes an index";
	EXPECT_FALSE(ResolveReflectedPath(registry, types.Loadout, "Nope").bValid);
	EXPECT_FALSE(ResolveReflectedPath(registry, types.Loadout, "Damage.Inner").bValid) << "a scalar has no fields";
	// [G7]: a `$`-key of a struct's map is the document's, never a field, at any depth.
	EXPECT_FALSE(ResolveReflectedPath(registry, types.Loadout, "$version").bValid);
	EXPECT_FALSE(ResolveReflectedPath(registry, types.Loadout, "Recoil.$version").bValid);
	EXPECT_FALSE(ResolveReflectedPath(registry, types.Loadout, "FireModes.Burst.$id").bValid);

	SLoadout loadout;
	const CTypedInstanceAccess access(types.Loadout, &loadout);
	EXPECT_FALSE(access.Read("$version").IsValid());
	EXPECT_FALSE(access.Read("Recoil.$version").IsValid());
	EXPECT_FALSE(access.Read("Nope").IsValid());
	EXPECT_TRUE(access.Read("").IsMap());
	std::vector<FString> names = FieldNames(access, "");
	EXPECT_TRUE(
		std::none_of(names.begin(), names.end(), [] (const FString& Name) { return Name.View().StartsWith('$'); }));
}
