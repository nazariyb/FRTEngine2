// The two columns of the reference viewer (Assets/Browsing/ReferenceView.h). Invariants:
// - each file that refers to the asset, or that it refers to, is one entry, whatever the number of its references;
// - several rows or sub-assets of a file are a group of entries, and a single one is an entry of its own;
// - the uses in code stand after the assets, those of a file in the order of their places;
// - a circle of references is shown one step far in both directions, and nothing is counted twice;
// - what a reference names and nothing has is shown as missing;
// - a filter shows an entry exactly if its kind is ticked and its text matches, inside a group too.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include "Assets/Browsing/BrowsingTestWorld.h"

#include "Assets/Browsing/ReferenceView.h"
#include "Assets/Meta/CodeUseScan.h"

#if FRT_WITH_DEV_TOOLS
using namespace frt;
using namespace frt::assets;
using test::browsing::BrowsingWorld_T;


namespace
{
constexpr FStringLiteral kBrick = "/Project/Images/Цегла.png";
constexpr FStringLiteral kWeapons = "/Project/Data/Weapons.frt";

using enum EDepFlags;


struct ReferenceWorld_T : BrowsingWorld_T
{
	struct Edge_D
	{
		FString Target;
		EDepFlags Flags = Hard | Declared;
		FString FieldPath;
		FString FromRow;   // empty: the file itself
		SAssetId Id {};    // valid: the reference is by id, and Target is its hint
	};


	// The file at Path, as it is, with these references alone.
	void SetEdges (FStringView Path, const std::vector<Edge_D>& Edges)
	{
		SRegistryDelta delta;
		SAssetData data;
		ASSERT_TRUE(View().GetRecord(Find(Path), data));
		SRecordUpsert& record = Add(delta, Path, data.Type, "Document");
		record.Guid = data.Id.Guid;
		record.RowType = View().GetRowType(Find(Path));
		View().ForEachSubEntry(Find(Path), [&] (SRecordId Sub)
		{
			SAssetData row;
			ASSERT_TRUE(View().GetRecord(Sub, row));
			record.SubEntries.push_back({ row.Name, row.Id.SubId, row.Type, row.Flags });
		});
		for (const Edge_D& edge : Edges)
		{
			SEdgeDecl decl = registry_test::MakePathEdge(edge.Target, edge.Flags, edge.FieldPath);
			decl.FromSub = edge.FromRow.IsEmpty() ? 0u : MakeRowId(edge.FromRow);
			decl.Target = edge.Id;
			record.Edges.push_back(std::move(decl));
		}
		Store.Commit(std::move(delta));
	}

	[[nodiscard]] ReferenceView_D MakeView (FStringView Path, std::span<const CodeUse_D> Uses = {}) const
	{
		return MakeReferenceView(View(), IdOf(Path), Uses);
	}
};


[[nodiscard]] CodeUse_D MakeUse (FStringView File, uint32 Line, uint32 Column)
{
	CodeUse_D use;
	use.File = FString(File);
	use.Line = Line;
	use.Column = Column;
	return use;
}

// "M_Rust hard Base", an entry of a group behind "  ", "+" for one with more places, "!" for one that is missing.
[[nodiscard]] FString Describe (std::span<const ReferenceLine_H> Lines)
{
	FString text;
	for (const ReferenceLine_H& line : Lines)
	{
		text.AppendFormat(
			"{}{}{}{} {} {}{}\n", line.Depth > 0u ? "  " : "",
			line.Row->Children.empty() ? "" : line.bOpen ? "v " : "> ", line.Row->Name, line.Row->bMissing ? "!" : "",
			GetReferenceEdgeText(line.Row->Edge), line.Row->FieldPath, line.Row->bMore ? "+" : "");
	}
	return text;
}

[[nodiscard]] FString Describe (const std::vector<ReferenceRow_D>& Rows, const ReferenceFilter_D& Filter = {})
{
	return Describe(ListReferenceLines(Rows, Filter, {}));
}
}


TEST(ReferenceViewTest, EachFileIsOneEntryWithItsEdgeAndField)
{
	FRT_TEST_MEMORY_POOL();
	ReferenceWorld_T world;
	world.SetEdges(
		"/Project/Data/Шабля.frt",
		{ { FString(kBrick), Hard | Declared, "Icon" }, { "/Project/Images/Rock10.png", Declared, "Glow" } });
	world.SetEdges("/Project/Data/Річ.frt", { { FString(kBrick), Declared, "Preview" } });
	const ReferenceView_D brick = world.MakeView(kBrick);
	EXPECT_EQ(
		Describe(brick.UsedBy),
		"M_Rust build albedo.texture\n"
		"Річ soft Preview\n"
		"Шабля hard Icon\n");
	EXPECT_TRUE(brick.Uses.empty());
	EXPECT_EQ(brick.UsedBy.back().Entry, world.EntryOf("/Project/Data/Шабля.frt"));
	EXPECT_EQ(brick.UsedBy.back().Path, "/Project/Data/Шабля.frt");
	EXPECT_EQ(brick.UsedBy.front().Type, "Material");

	const ReferenceView_D sabre = world.MakeView("/Project/Data/Шабля.frt");
	EXPECT_TRUE(sabre.UsedBy.empty());
	EXPECT_EQ(
		Describe(sabre.Uses),
		"Rock10 soft Glow\n"
		"Цегла hard Icon\n");
	EXPECT_EQ(sabre.Uses.back().Entry, world.EntryOf(kBrick));
}

TEST(ReferenceViewTest, SeveralRowsOfATableAreOneGroupAndASingleOneIsItself)
{
	FRT_TEST_MEMORY_POOL();
	ReferenceWorld_T world;
	world.SetEdges(
		kWeapons,
		{
			{ FString(kBrick), Hard | Declared, "Rows.Rifle.Icon", "Rifle" },
			{ FString(kBrick), Hard | Declared, "Rows.Axe.Icon", "Axe" },
			{ FString(kBrick), Hard | Declared, "Rows.Rifle556.Icon", "Rifle556" },
			{ "/Project/Images/Rock2.png", Hard | Declared, "Rows.Axe.Icon", "Axe" }
		});
	const ReferenceView_D brick = world.MakeView(kBrick);
	EXPECT_EQ(
		Describe(brick.UsedBy),
		"M_Rust build albedo.texture\n"
		"v Weapons row 3 rows\n"
		"  Axe row Rows.Axe.Icon\n"
		"  Rifle row Rows.Rifle.Icon\n"
		"  Rifle556 row Rows.Rifle556.Icon\n");
	const ReferenceRow_D& group = brick.UsedBy.back();
	EXPECT_EQ(group.Entry, world.EntryOf(kWeapons));
	EXPECT_EQ(group.Children.front().Entry, world.EntryOf("/Project/Data/Weapons.frt#Axe"));
	EXPECT_EQ(group.Children.front().Path, "/Project/Data/Weapons.frt#Axe");

	const ReferenceView_D rock = world.MakeView("/Project/Images/Rock2.png");
	EXPECT_EQ(Describe(rock.UsedBy), "Weapons#Axe row Rows.Axe.Icon\n");
	EXPECT_EQ(rock.UsedBy.front().Entry, world.EntryOf("/Project/Data/Weapons.frt#Axe"));

	// The table uses the image in three rows: one entry, which says so. A row in the middle has its own alone.
	EXPECT_EQ(
		Describe(world.MakeView(kWeapons).Uses),
		"Rock2 row Rows.Axe.Icon\n"
		"Цегла row Rows.Axe.Icon+\n");
	EXPECT_EQ(Describe(world.MakeView("/Project/Data/Weapons.frt#Rifle").Uses), "Цегла row Rows.Rifle.Icon\n");
}

TEST(ReferenceViewTest, SeveralSubAssetsOfOneFileAreAGroupOfWhatIsUsed)
{
	FRT_TEST_MEMORY_POOL();
	ReferenceWorld_T world;
	world.SetEdges(
		"/Project/Data/Шабля.frt",
		{
			{ "/Project/Models/Crate.gltf#mesh:Body/LOD0", Hard | Declared, "Mesh" },
			{ "/Project/Models/Crate.gltf#material:Skin", Declared, "Material" },
			{ "/Project/Models/Crate.gltf#material:Skin", Hard | Declared, "Spare" }
		});
	EXPECT_EQ(
		Describe(world.MakeView("/Project/Data/Шабля.frt").Uses),
		"v Crate hard 2 entries\n"
		"  material:Skin hard Material+\n"
		"  mesh:Body/LOD0 hard Mesh\n");
	// The whole model stands for all of it, a sub-asset for itself.
	EXPECT_EQ(Describe(world.MakeView("/Project/Models/Crate.gltf").UsedBy), "Шабля hard Material+\n");
	EXPECT_EQ(Describe(world.MakeView("/Project/Models/Crate.gltf#mesh:Body/LOD0").UsedBy), "Шабля hard Mesh\n");
}

TEST(ReferenceViewTest, ACircleEndsAtTheAssetInTheMiddle)
{
	FRT_TEST_MEMORY_POOL();
	ReferenceWorld_T world;
	world.SetEdges("/Project/Data/Річ.frt", { { "/Project/Data/Шабля.frt", Declared, "Next" } });
	world.SetEdges(
		"/Project/Data/Шабля.frt",
		{ { "/Project/Data/Річ.frt", Declared, "Next" }, { "/Project/Data/Шабля.frt", Declared, "Self" } });
	const ReferenceView_D view = world.MakeView("/Project/Data/Шабля.frt");
	EXPECT_EQ(Describe(view.UsedBy), "Річ soft Next\n");
	EXPECT_EQ(Describe(view.Uses), "Річ soft Next\n");

	// Rows of one table that name each other: nothing of the table's, but one of the row's.
	world.SetEdges(
		kWeapons,
		{
			{ "/Project/Data/Weapons.frt#Axe", Row | Declared, "Rows.Rifle.Next", "Rifle" },
			{ "/Project/Data/Weapons.frt#Rifle", Row | Declared, "Rows.Axe.Next", "Axe" }
		});
	const ReferenceView_D table = world.MakeView(kWeapons);
	EXPECT_TRUE(table.UsedBy.empty()) << Describe(table.UsedBy).CStr();
	EXPECT_TRUE(table.Uses.empty()) << Describe(table.Uses).CStr();
	const ReferenceView_D axe = world.MakeView("/Project/Data/Weapons.frt#Axe");
	EXPECT_EQ(Describe(axe.UsedBy), "Weapons#Rifle row Rows.Rifle.Next\n");
	EXPECT_EQ(Describe(axe.Uses), "Weapons#Rifle row Rows.Axe.Next\n");
}

TEST(ReferenceViewTest, UsesInCodeStandLastAndThoseOfOneFileTogether)
{
	FRT_TEST_MEMORY_POOL();
	ReferenceWorld_T world;
	const std::vector<CodeUse_D> uses {
		MakeUse("P:/Game/Source/World.cpp", 41u, 7u), MakeUse("P:/Game/Source/World.cpp", 9u, 3u),
		MakeUse("P:/Game/Source/Ammo.cpp", 12u, 5u), MakeUse("P:/Game/Source/World.cpp", 41u, 2u)
	};
	const ReferenceView_D view = world.MakeView(kBrick, uses);
	EXPECT_EQ(
		Describe(view.UsedBy),
		"M_Rust build albedo.texture\n"
		"Ammo.cpp:12 code \n"
		"v World.cpp code 3 uses\n"
		"  World.cpp:9 code \n"
		"  World.cpp:41 code \n"
		"  World.cpp:41 code \n");
	const ReferenceRow_D& last = view.UsedBy.back().Children.back();
	EXPECT_EQ(last.CodeFile, "P:/Game/Source/World.cpp");
	EXPECT_EQ(last.Line, 41u);
	EXPECT_EQ(last.Column, 7u);
	EXPECT_EQ(last.Entry, SelectionEntry_D {});

	// An asset that is gone keeps them: they say who still names it.
	const ReferenceView_D gone = MakeReferenceView(world.View(), SAssetId { SGuid::NewRandom(), 0u }, uses);
	EXPECT_EQ(gone.UsedBy.size(), 2u);
	EXPECT_TRUE(gone.Uses.empty());
}

TEST(ReferenceViewTest, WhatNothingHasIsMissing)
{
	FRT_TEST_MEMORY_POOL();
	ReferenceWorld_T world;
	world.SetEdges(
		"/Project/Data/Шабля.frt",
		{
			{ "/Project/Images/Gone.png", Declared, "Icon" },
			{ "/Project/Data/Weapons.frt#Bow", Row | Declared, "Weapon" },
			{ FString(kBrick), Declared, "Glow" }
		});
	const ReferenceView_D view = world.MakeView("/Project/Data/Шабля.frt");
	EXPECT_EQ(
		Describe(view.Uses),
		"Gone.png! soft Icon\n"
		"Weapons#Bow! row Weapon\n"
		"Цегла soft Glow\n");
	EXPECT_EQ(view.Uses[0].Entry, SelectionEntry_D {});
	EXPECT_EQ(view.Uses[0].Path, "/Project/Images/Gone.png");
	EXPECT_EQ(view.Uses[1].Entry, world.EntryOf(kWeapons)) << "the table is there";
	EXPECT_EQ(view.Uses[1].Path, "/Project/Data/Weapons.frt#Bow");

	// By id, two rows that are gone are two entries of the table, each with its own id.
	const SGuid weapons = world.IdOf(kWeapons).Guid;
	world.SetEdges(
		"/Project/Data/Шабля.frt",
		{
			{ FString(kWeapons), Row | Declared, "First", {}, { weapons, 0x1234u } },
			{ FString(kWeapons), Row | Declared, "Second", {}, { weapons, 0xabcdu } },
			{ FString(kWeapons), Row | Declared, "Third", {}, { weapons, MakeRowId("Axe") } }
		});
	const ReferenceView_D gone = world.MakeView("/Project/Data/Шабля.frt");
	EXPECT_EQ(
		Describe(gone.Uses),
		"v Weapons row 3 rows\n"
		"  $000000000000abcd! row Second\n"
		"  $0000000000001234! row First\n"
		"  Axe row Third\n");
	const ReferenceRow_D& table = gone.Uses.front();
	EXPECT_EQ(table.Entry, world.EntryOf(kWeapons));
	EXPECT_EQ(table.Children[0].Entry, SelectionEntry_D {}) << "a click on it would select the table's line too";
	EXPECT_EQ(table.Children[1].Entry, SelectionEntry_D {});
	EXPECT_EQ(table.Children[2].Entry, world.EntryOf("/Project/Data/Weapons.frt#Axe"));
}

TEST(ReferenceViewTest, AFilterShowsWhatItsTicksAndItsTextSay)
{
	FRT_TEST_MEMORY_POOL();
	ReferenceWorld_T world;
	world.SetEdges("/Project/Data/Річ.frt", { { FString(kBrick), EditorOnly | Declared, "Note" } });
	world.SetEdges(
		kWeapons,
		{
			{ FString(kBrick), Hard | Declared, "Rows.Rifle.Icon", "Rifle" },
			{ FString(kBrick), EditorOnly | Declared, "Rows.Axe.Note", "Axe" }
		});
	const std::vector<CodeUse_D> uses { MakeUse("P:/Game/Source/World.cpp", 41u, 7u) };
	const ReferenceView_D view = world.MakeView(kBrick, uses);
	EXPECT_EQ(
		Describe(view.UsedBy),
		"M_Rust build albedo.texture\n"
		"v Weapons row 2 entries\n"
		"  Rifle row Rows.Rifle.Icon\n"
		"World.cpp:41 code \n");
	EXPECT_EQ(
		Describe(view.UsedBy, { .bEditorOnly = true }),
		"M_Rust build albedo.texture\n"
		"v Weapons row 2 entries\n"
		"  Axe editor only Rows.Axe.Note\n"
		"  Rifle row Rows.Rifle.Icon\n"
		"Річ editor only Note\n"
		"World.cpp:41 code \n");
	EXPECT_EQ(Describe(view.UsedBy, { .bAssets = false }), "World.cpp:41 code \n");
	EXPECT_EQ(
		Describe(view.UsedBy, { .Text = "RIFLE", .bCode = false }),
		"v Weapons row 2 entries\n"
		"  Rifle row Rows.Rifle.Icon\n");
	EXPECT_EQ(Describe(view.UsedBy, { .Text = "річ", .bEditorOnly = true }), "Річ editor only Note\n");
	EXPECT_EQ(Describe(view.UsedBy, { .Text = "no such" }), "");
}

TEST(ReferenceViewTest, AGroupOfMoreThanTwentyStartsFolded)
{
	FRT_TEST_MEMORY_POOL();
	ReferenceWorld_T world;
	const auto lines = [&] (uint32 Rows, const std::set<FString>& Toggled, FStringView Text = {})
	{
		SRegistryDelta delta;
		SRecordUpsert& table =
			BrowsingWorld_T::Add(delta, "/Project/Data/Many.frt", BrowsingWorld_T::GetCore().DataTable, "DataTable");
		for (uint32 i = 0u; i < Rows; ++i)
		{
			const FString key = FString::Format("Row{}", i);
			table.SubEntries.push_back({ key, MakeRowId(key), BrowsingWorld_T::GetCore().Unknown, ERecordFlags::None });
			SEdgeDecl edge = registry_test::MakePathEdge(kBrick, Hard | Declared, FString::Format("Rows.{}.Icon", key));
			edge.FromSub = MakeRowId(key);
			table.Edges.push_back(std::move(edge));
		}
		world.Store.Commit(std::move(delta));
		const ReferenceView_D view = world.MakeView(kBrick);
		return ListReferenceLines(view.UsedBy, { .Text = FString(Text) }, Toggled).size();
	};
	const std::set<FString> toggled { "/Project/Data/Many.frt" };
	EXPECT_EQ(lines(kMaxOpenReferences, {}), 2u + kMaxOpenReferences);
	EXPECT_EQ(lines(kMaxOpenReferences, toggled), 2u) << "closed by hand";
	EXPECT_EQ(lines(kMaxOpenReferences + 1u, {}), 2u) << "M_Rust, and the group alone";
	EXPECT_EQ(lines(kMaxOpenReferences + 1u, toggled), 3u + kMaxOpenReferences) << "opened by hand";
	EXPECT_EQ(lines(kMaxOpenReferences + 1u, {}, "row20"), 2u) << "a search opens it: the group and its match";
}
#endif
