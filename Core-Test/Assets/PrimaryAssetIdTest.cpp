// SPrimaryAssetId ("Weapon:AssaultRifle") and the process-wide alias table: parse and text, folded equality, that
// registration of asset types and reflected types interns their aliases, that an index is never reused nor a name moved, and
// lock-free readers beside a writer.
#include <atomic>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "Assets/AssetTypes.h"
#include "Assets/Manager/ManagerTestTypes.h"
#include "Assets/PrimaryAssetId.h"
#include "Reflect/TypeRegistry.h"
#include "TestCommon.h"


namespace frt::assets
{
namespace
{
FString ToText (const SPrimaryAssetId& Id)
{
	FString text;
	Id.AppendText(text);
	return text;
}

TEST(PrimaryAssetIdTest, ParseReadsAnAliasAndANameAndTextRoundTrips)
{
	const uint32 alias = InternPrimaryAlias("PrimaryIdTest.Weapon");
	const std::optional<SPrimaryAssetId> id = SPrimaryAssetId::Parse("PrimaryIdTest.Weapon:AssaultRifle");
	ASSERT_TRUE(id.has_value());
	EXPECT_EQ(id->AliasId, alias);
	EXPECT_EQ(id->Name, "AssaultRifle");
	EXPECT_TRUE(id->IsValid());
	EXPECT_EQ(ToText(*id), "PrimaryIdTest.Weapon:AssaultRifle");

	// The alias in another case is the same alias, shown as it was registered; the name keeps its own case.
	const std::optional<SPrimaryAssetId> folded = SPrimaryAssetId::Parse("primaryidtest.WEAPON:assaultRIFLE");
	ASSERT_TRUE(folded.has_value());
	EXPECT_EQ(ToText(*folded), "PrimaryIdTest.Weapon:assaultRIFLE");
	EXPECT_EQ(*folded, *id);

	// Only the first ':' ends the alias, and a '#' is a character of the name like any other.
	const std::optional<SPrimaryAssetId> odd = SPrimaryAssetId::Parse("PrimaryIdTest.Weapon:Rifle#2:b");
	ASSERT_TRUE(odd.has_value());
	EXPECT_EQ(odd->Name, "Rifle#2:b");
	EXPECT_EQ(SPrimaryAssetId::Parse(ToText(*odd).View()), odd);
}

TEST(PrimaryAssetIdTest, ParseRefusesWhatNamesNoPrimaryAsset)
{
	(void)InternPrimaryAlias("PrimaryIdTest.Weapon");
	for (const char* text : {
		"", ":", "PrimaryIdTest.Weapon", "PrimaryIdTest.Weapon:", ":Rifle", "PrimaryIdTest.NoSuchAlias:Rifle",
		"/Project/Weapons/Rifle.frt"
	})
	{
		EXPECT_FALSE(SPrimaryAssetId::Parse(text).has_value()) << text;
	}
}

TEST(PrimaryAssetIdTest, EqualityFoldsTheNameAndComparesTheAlias)
{
	const uint32 weapon = InternPrimaryAlias("PrimaryIdTest.Weapon");
	const uint32 armor = InternPrimaryAlias("PrimaryIdTest.Armor");
	ASSERT_NE(weapon, armor);
	EXPECT_EQ((SPrimaryAssetId { weapon, "Rifle" }), (SPrimaryAssetId { weapon, "rifle" }));
	EXPECT_EQ((SPrimaryAssetId { weapon, "ГВИНТІВКА" }), (SPrimaryAssetId { weapon, "гвинтівка" }))
		<< "the portable fold, not ASCII's";
	EXPECT_NE((SPrimaryAssetId { weapon, "Rifle" }), (SPrimaryAssetId { armor, "Rifle" }));
	EXPECT_NE((SPrimaryAssetId { weapon, "Rifle" }), (SPrimaryAssetId { weapon, "Rifle2" }));
}

TEST(PrimaryAssetIdTest, AnIdThatIsNotValidHasNoText)
{
	const uint32 alias = InternPrimaryAlias("PrimaryIdTest.Weapon");
	EXPECT_FALSE(SPrimaryAssetId {}.IsValid());
	EXPECT_FALSE((SPrimaryAssetId { alias, FString() }).IsValid());
	EXPECT_FALSE((SPrimaryAssetId { ~0u, "Rifle" }).IsValid());
	EXPECT_EQ(ToText(SPrimaryAssetId { ~0u, "Rifle" }), "");
	EXPECT_EQ(ToText(SPrimaryAssetId { alias, FString() }), "");
}

TEST(PrimaryAssetIdTest, AnAliasIsInternedOnceUnderTheFold)
{
	const uint32 first = InternPrimaryAlias("PrimaryIdTest.Once");
	EXPECT_NE(first, ~0u);
	EXPECT_EQ(InternPrimaryAlias("primaryidtest.ONCE"), first);
	EXPECT_EQ(GetPrimaryAliasName(first), "PrimaryIdTest.Once") << "the first spelling stays";
	EXPECT_EQ(FindPrimaryAlias("PRIMARYIDTEST.once"), std::optional<uint32>(first));
	EXPECT_EQ(FindPrimaryAlias("PrimaryIdTest.Never"), std::nullopt);
	EXPECT_EQ(InternPrimaryAlias(""), ~0u);
	EXPECT_EQ(FindPrimaryAlias(""), std::nullopt);
	EXPECT_TRUE(GetPrimaryAliasName(~0u).IsEmpty());
}

TEST(PrimaryAssetIdTest, RegistrationInternsTheAliasesOfAssetTypesAndReflectedTypes)
{
	// Core's asset types: tables and input maps.
	EXPECT_TRUE(FindPrimaryAlias("DataTable").has_value());
	EXPECT_TRUE(FindPrimaryAlias("InputMap").has_value());

	FRT_TEST_MEMORY_POOL();
	std::optional<SPrimaryAssetId> kept;
	{
		const test::manager::CManagerTestTypes types;
		ASSERT_TRUE(types.IsRegistered());
		kept = SPrimaryAssetId::Parse("TestWeapon:Rifle");
		ASSERT_TRUE(kept.has_value());
		EXPECT_TRUE(SPrimaryAssetId::Parse("TestCharacter:Scout").has_value());
		EXPECT_FALSE(FindPrimaryAlias("ManagerTest.Part").has_value()) << "a type that is not primary has no alias";
	}
	// The types are released, as a game module's are at a reload: the alias keeps its index, and the reload finds it.
	EXPECT_EQ(ToText(*kept), "TestWeapon:Rifle");
	const test::manager::CManagerTestTypes types;
	EXPECT_EQ(FindPrimaryAlias("TestWeapon"), std::optional<uint32>(kept->AliasId));

	// An asset type of a table of its own: the alias table is the process's.
	CAssetTypeRegistry registry;
	SAssetTypeInfo info;
	info.Name = "PrimaryIdTest.Level";
	info.Role = EAssetRole::Primary;
	info.PrimaryAlias = "PrimaryIdTest.LevelAlias";
	ASSERT_NE(registry.Register(info), EAssetTypeIndex::Invalid);
	EXPECT_TRUE(FindPrimaryAlias("PrimaryIdTest.LevelAlias").has_value());
}

// Aliases are added past the table's first chunks while other threads read: every index a reader finds keeps its name, and
// the names' addresses do not move.
TEST(PrimaryAssetIdTest, ReadersNeedNoLockWhileAliasesAreAdded)
{
	const uint32 first = InternPrimaryAlias("PrimaryIdTest.Grow0");
	const char* const address = GetPrimaryAliasName(first).GetData();
	std::atomic<bool> bStop { false };
	std::atomic<uint32> wrong { 0u };
	std::vector<std::thread> readers;
	for (uint32 r = 0u; r < 3u; ++r)
	{
		readers.emplace_back([&] ()
		{
			while (!bStop.load(std::memory_order_acquire))
			{
				for (uint32 i = 0u; i < 300u; ++i)
				{
					const FString name = FString::Format("PrimaryIdTest.Grow{}", i);
					if (const std::optional<uint32> found = FindPrimaryAlias(name.View());
						found && GetPrimaryAliasName(*found) != name)
					{
						wrong.fetch_add(1u);
					}
				}
			}
		});
	}
	std::vector<uint32> ids;
	for (uint32 i = 0u; i < 300u; ++i)
	{
		ids.push_back(InternPrimaryAlias(FString::Format("PrimaryIdTest.Grow{}", i).View()));
	}
	bStop.store(true, std::memory_order_release);
	for (std::thread& reader : readers)
	{
		reader.join();
	}
	EXPECT_EQ(wrong.load(), 0u);
	EXPECT_EQ(GetPrimaryAliasName(first).GetData(), address);
	for (uint32 i = 0u; i < 300u; ++i)
	{
		EXPECT_EQ(GetPrimaryAliasName(ids[i]), FString::Format("PrimaryIdTest.Grow{}", i));
	}
}
}
}
