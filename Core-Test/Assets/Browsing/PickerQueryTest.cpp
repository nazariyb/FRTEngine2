// What a reference may name (Assets/Browsing/PickerQuery.h). Invariants:
// - a picker lists the assets of the field's type and of those derived from it, of AllowedTypes only these, and the rows of
//   the row type alone; an `image:` entry that only names a file beside its model never;
// - what CanPick takes is what the list has, and its refusal names both types;
// - for a replacement nothing of a derived type and none of those that are replaced;
// - the recent assets and the candidates keep their order, and what is typed narrows them as it narrows the list;
// - what "Copy reference" gives is found again, as is a path.
#include <gtest/gtest.h>

#include <algorithm>

#include "TestCommon.h"

#include "Assets/Browsing/BrowsingTestWorld.h"

#include "Assets/Browsing/PickerQuery.h"
#include "Assets/Registry/DataView.h"
#include "Assets/Vcs/VcsStatusTable.h"

#if FRT_WITH_DEV_TOOLS
using namespace frt;
using namespace frt::assets;
using test::CScopedTestTypes;
using test::browsing::BrowsingWorld_T;


namespace
{
using Names_T = std::vector<FString>;

[[nodiscard]] Names_T NamesOf (const CRegistryView& View, const std::vector<SRecordId>& Records)
{
	Names_T names;
	for (const SRecordId record : Records)
	{
		SAssetData data;
		(void)View.GetRecord(record, data);
		names.emplace_back(data.Name);
	}
	return names;
}

// What the list of a picker has, as the picker asks for it.
[[nodiscard]] Names_T ListOf (const BrowsingWorld_T& World, const PickerRequest_D& Request, FStringView Typed = {})
{
	CDataView list;
	list.SetFixedColumns({ "$Name" });
	list.SetFilter(MakePickerFilter(Request));
	list.SetScope(MakePickerQuery(Request));
	list.SetQuery(FString(Typed));
	list.SetSort("$Name", false);
	(void)list.Update(World.View());
	EXPECT_TRUE(list.GetError().IsEmpty()) << list.GetError().CStr();
	std::vector<SRecordId> records;
	for (uint32 row = 0u; row < list.GetFetchedCount(); ++row)
	{
		records.push_back(list.GetRecord(row));
	}
	return NamesOf(World.View(), records);
}
}


TEST(PickerQueryTest, AFieldGetsItsTypeWhatDerivesFromItAndNothingElse)
{
	FRT_TEST_MEMORY_POOL();
	const BrowsingWorld_T world;
	PickerRequest_D request;
	request.Target = CScopedTestTypes::Find<test::browsing::Item_D>();
	EXPECT_EQ(ListOf(world, request), (Names_T { "Річ", "Шабля" })) << "a Weapon is an Item";
	EXPECT_EQ(DescribePicked(request), "Item");
	request.Target = CScopedTestTypes::Find<test::browsing::Weapon_D>();
	EXPECT_EQ(ListOf(world, request), (Names_T { "Шабля" }));

	request.Target = world.GetCore().Texture;
	EXPECT_EQ(ListOf(world, request), (Names_T { "image:Inside", "Rock2", "Rock10", "Дерево", "Цегла" }))
		<< "the image in the model, and never the entry of one beside it";
	EXPECT_EQ(ListOf(world, request, "ДЕРЕ"), (Names_T { "Дерево" }));
	request.Folder = "/Project/Models";
	EXPECT_EQ(ListOf(world, request), (Names_T { "image:Inside" }));

	const Names_T any = ListOf(world, {});
	EXPECT_EQ(any.size(), 10u) << "every file, and no part of one";
	EXPECT_EQ(DescribePicked({}), "asset");
}

TEST(PickerQueryTest, AReplacementIsOfTheSameTypeAndNoneOfThoseThatGo)
{
	FRT_TEST_MEMORY_POOL();
	const BrowsingWorld_T world;
	PickerRequest_D request;
	request.Target = CScopedTestTypes::Find<test::browsing::Item_D>();
	request.bExact = true;
	EXPECT_EQ(ListOf(world, request), (Names_T { "Річ" }));
	FString refusal;
	EXPECT_FALSE(CanPick(world.View(), request, world.Find("/Project/Data/Шабля.frt"), &refusal));
	EXPECT_EQ(refusal, "wants Item, this is Weapon");
	request.Target = world.GetCore().Texture;
	request.Excluded = { world.IdOf("/Project/Images/Rock2.png"), world.IdOf("/Project/Images/Цегла.png") };
	EXPECT_EQ(ListOf(world, request), (Names_T { "image:Inside", "Rock10", "Дерево" }));
	EXPECT_EQ(NamesOf(world.View(), FindPickable(world.View(), request, request.Excluded)), Names_T {})
		<< "nor a recent one";
}

TEST(PickerQueryTest, AllowedTypesNarrowTheFieldAndTheTitle)
{
	FRT_TEST_MEMORY_POOL();
	const BrowsingWorld_T world;
	PickerRequest_D request;
	request.Target = CScopedTestTypes::Find<test::browsing::Item_D>();
	request.AllowedTypes = { CScopedTestTypes::Find<test::browsing::Weapon_D>() };
	EXPECT_EQ(ListOf(world, request), (Names_T { "Шабля" }));
	EXPECT_EQ(DescribePicked(request), "Weapon");
	request = {};
	request.AllowedTypes = { world.GetCore().Texture, world.GetCore().Material };
	EXPECT_EQ(DescribePicked(request), "Texture or Material");
	EXPECT_TRUE(CanPick(world.View(), request, world.Find("/Project/Models/Old/M_Rust.frt")));
	EXPECT_FALSE(CanPick(world.View(), request, world.Find("/Project/Models/Crate.gltf")));
}

TEST(PickerQueryTest, ARowFieldGetsTheRowsOfItsTypeAlone)
{
	FRT_TEST_MEMORY_POOL();
	const BrowsingWorld_T world;
	PickerRequest_D request;
	request.Target = CScopedTestTypes::Find<test::browsing::WeaponRow_D>();
	request.bRow = true;
	EXPECT_EQ(ListOf(world, request), (Names_T { "Axe", "Rifle", "Rifle556" }));
	EXPECT_EQ(ListOf(world, request, "rifle"), (Names_T { "Rifle", "Rifle556" }));
	EXPECT_EQ(DescribePicked(request), "row of WeaponRow");
	EXPECT_EQ(FindRowColumns(request.Target), (Names_T { "Damage", "Rate" })) << "the notes are not searchable";
	EXPECT_EQ(FindRowColumns(request.Target, 1u), (Names_T { "Damage" }));
	FString refusal;
	EXPECT_FALSE(CanPick(world.View(), request, world.Find("/Project/Data/Ammo.frt#Shell"), &refusal));
	EXPECT_EQ(refusal, "wants row of WeaponRow, this is row of AmmoRow");
	EXPECT_FALSE(CanPick(world.View(), request, world.Find("/Project/Data/Weapons.frt"), &refusal))
		<< "the table itself";
	EXPECT_TRUE(CanPick(world.View(), request, world.Find("/Project/Data/Weapons.frt#Axe")));
}

TEST(PickerQueryTest, ARefusalNamesBothTypes)
{
	FRT_TEST_MEMORY_POOL();
	const BrowsingWorld_T world;
	PickerRequest_D request;
	request.Target = world.GetCore().Texture;
	FString refusal;
	EXPECT_FALSE(CanPick(world.View(), request, world.Find("/Project/Models/Old/M_Rust.frt"), &refusal));
	EXPECT_EQ(refusal, "wants Texture, this is Material");
	EXPECT_TRUE(CanPick(world.View(), request, world.Find("/Project/Models/Crate.gltf#image:Inside")));
	EXPECT_FALSE(CanPick(world.View(), request, world.Find("/Project/Models/Crate.gltf#image:Beside"), &refusal));
	EXPECT_TRUE(refusal.View().Contains("the file")) << refusal.CStr();
	EXPECT_FALSE(CanPick(world.View(), request, SRecordId {}, &refusal));
}

TEST(PickerQueryTest, RecentOnesKeepTheirOrderAndTheirPlaceInASearch)
{
	FRT_TEST_MEMORY_POOL();
	const BrowsingWorld_T world;
	PickerRequest_D request;
	request.Target = world.GetCore().Texture;
	const SAssetId assets[] = {
		world.IdOf("/Project/Images/Rock2.png"), world.IdOf("/Project/Models/Old/M_Rust.frt"),
		world.IdOf("/Project/Images/Rock10.png"), SAssetId { SGuid::NewRandom(), 0u },
		world.IdOf("/Project/Images/Rock2.png"),
	};
	EXPECT_EQ(NamesOf(world.View(), FindPickable(world.View(), request, assets)), (Names_T { "Rock2", "Rock10" }))
		<< "in the order they came, without the material, the one that is gone, and the second mention";
	const std::optional<SAssetQuery> typed = SAssetQuery::Parse("rock2");
	ASSERT_TRUE(typed);
	EXPECT_EQ(NamesOf(world.View(), FindPickable(world.View(), request, assets, *typed)), (Names_T { "Rock2" }));

	// What version control says is no part of the view.
	const std::optional<SAssetQuery> modified = SAssetQuery::Parse("vcs:modified");
	ASSERT_TRUE(modified);
	EXPECT_EQ(NamesOf(world.View(), FindPickable(world.View(), request, assets, *modified)), Names_T {});
	VcsMountStatus_D project;
	project.Files.insert_or_assign(FString("/Project/Images/Rock10.png"), VcsStatus_D { EVcsState::Modified, {} });
	project.Files.insert_or_assign(FString("/Project/Images/Rock2.png"), VcsStatus_D { EVcsState::Clean, {} });
	VcsSnapshot_D known;
	known.Mounts.resize(ProjectMountId + 1u);
	known.Mounts[ProjectMountId] = std::make_shared<const VcsMountStatus_D>(std::move(project));
	const auto status = std::make_shared<const VcsSnapshot_D>(std::move(known));
	EXPECT_EQ(
		NamesOf(world.View(), FindPickable(world.View(), request, assets, *modified, status)), (Names_T { "Rock10" }));
}

TEST(PickerQueryTest, ACopiedReferenceIsFoundAgain)
{
	FRT_TEST_MEMORY_POOL();
	const BrowsingWorld_T world;
	for (const char* const path : {
		"/Project/Images/Цегла.png", "/Project/Models/Crate.gltf#material:Skin", "/Project/Data/Weapons.frt#Rifle"
	})
	{
		const SRecordId record = world.Find(path);
		const FString text = MakeReferenceText(world.View(), record);
		EXPECT_TRUE(text.View().StartsWith("{ $asset: ")) << text.CStr();
		EXPECT_TRUE(text.View().EndsWith(" }")) << text.CStr();
		EXPECT_EQ(FindByReferenceText(world.View(), text), record) << text.CStr();
		EXPECT_EQ(FindByReferenceText(world.View(), FString::Format("  {}\n", path)), record);
	}
	EXPECT_EQ(MakeReferenceText(world.View(), SRecordId {}), "");
	for (const char* const text :
		{ "", "{ }", "{ $asset: null }", "{ broken", "/Project/Немає.png", "просто слова", "12" })
	{
		EXPECT_EQ(FindByReferenceText(world.View(), text), std::nullopt) << text;
	}
}
#endif
