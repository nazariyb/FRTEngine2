// Queries for the uses of an asset that others were consolidated into (design §5.8): a document keeps the GUID it was written
// with, so a reference column, an edge and a value from code may each hold another id of one asset or row - its own, one that
// its meta or the id ledger says leads to it, a row's id of now or of before a rename. A reference value, ref: and dep: find
// the uses under every one of them, and nothing that leads elsewhere.
#include <gtest/gtest.h>

#include <algorithm>
#include <vector>

#include "Assets/Documents/DocumentTestTypes.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetId.h"
#include "Assets/Registry/AssetQuery.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryView.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::registry_test;
using namespace frt::test::documents;


namespace
{
constexpr FStringLiteral kCarbine = "/Project/W/Carbine.frt";
constexpr FStringLiteral kPistol = "/Project/W/Pistol.frt";
constexpr FStringLiteral kAmmo = "/Project/D/Ammo.frt";

[[nodiscard]] SGuid Guid (FStringView Name)
{
	return MakeProvisionalGuid(FString::Format("consolidated {}", Name));
}

[[nodiscard]] SAssetId RowOf (FStringView Table, FStringView Row)
{
	return SAssetId { Guid(Table), MakeSubId(FString::Format("row:{}", Row)) };
}

[[nodiscard]] STagValue Reference (ETagType Type, const SAssetId& Id)
{
	STagValue value;
	value.Type = Type;
	value.Bits = MakeAssetId64(Id).Value;
	return value;
}


class ConsolidatedIdQueryTest_T : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		ASSERT_TRUE(Types.IsRegistered());
		SRegistryDelta delta = MakeMountsDelta();
		// Two assets were consolidated into the carbine; the pistol is another one.
		AddWeapon(delta, kCarbine, "carbine").Aliases = {
			SAssetId { Guid("old"), 0u },
			SAssetId { Guid("older"), 0u }
		};
		AddWeapon(delta, kPistol, "pistol");
		// A table was consolidated into this one, and its row Buck is called Slug now and keeps its id.
		delta.FileUpserts.push_back(MakeFile(kAmmo));
		SRecordUpsert& table =
			delta.RecordUpserts.emplace_back(MakeRecord(kAmmo, reflect::core_types::Get().DataTable, "Document"));
		table.Guid = Guid("ammo");
		table.AssetType = EAssetTypeIndex::DataTable;
		const reflect::TypeId row = test::CScopedTestTypes::Find<SAmmoRow>();
		table.SubEntries.push_back(
			SSubEntryDecl { "Rifle", RowOf("ammo", "Rifle").SubId, row, ERecordFlags::None, {} });
		table.SubEntries.push_back(SSubEntryDecl { "Slug", RowOf("ammo", "Buck").SubId, row, ERecordFlags::None, {} });
		table.Aliases = { RowOf("ammo", "Slug"), SAssetId { Guid("shells"), 0u } };

		AddUser(delta, "A", SAssetId { Guid("carbine"), 0u }, RowOf("ammo", "Rifle"));
		AddUser(delta, "B", SAssetId { Guid("old"), 0u }, RowOf("shells", "Rifle"));
		AddUser(delta, "C", SAssetId { Guid("older"), 0u }, RowOf("ammo", "Slug"));
		AddUser(delta, "D", SAssetId { Guid("pistol"), 0u }, RowOf("shells", "Buck"));
		AddUser(delta, "E", SAssetId { Guid("ledger"), 0u }, RowOf("ammo", "Buck"));
		SIdLedgerSet& ledger = delta.IdLedgers.emplace_back();
		ledger.Root = "Project";
		ledger.Aliases = { SIdLedgerAlias { SAssetId { Guid("ledger"), 0u }, SAssetId { Guid("carbine"), 0u } } };
		Store.Commit(std::move(delta));
	}

	static SRecordUpsert& AddWeapon (SRegistryDelta& Delta, FStringView Path, FStringView Name)
	{
		Delta.FileUpserts.push_back(MakeFile(Path));
		SRecordUpsert& record =
			Delta.RecordUpserts.emplace_back(MakeRecord(Path, test::CScopedTestTypes::Find<SWeaponData>(), "Document"));
		record.Guid = Guid(Name);
		record.AssetType = EAssetTypeIndex::DataAsset;
		return record;
	}

	// A weapon whose document names both by `$asset`, so the store keeps the ids as they are written.
	static void AddUser (SRegistryDelta& Delta, FStringView Name, const SAssetId& Upgrade, const SAssetId& Ammo)
	{
		SRecordUpsert& record = AddWeapon(Delta, FString::Format("/Project/Users/{}.frt", Name), Name);
		record.Tags = {
			STagDecl { "Upgrade", Reference(ETagType::AssetRef, Upgrade) },
			STagDecl { "Ammo", Reference(ETagType::RowRef, Ammo) }
		};
		for (const SAssetId& id : { Upgrade, Ammo })
		{
			SEdgeDecl& edge = record.Edges.emplace_back();
			edge.Target = id;
			edge.Flags = EDepFlags::Declared;
		}
	}

	// The matching users by name, others by path: "ABE".
	[[nodiscard]] FString Run (const SAssetQuery& Query) const
	{
		SCompiledQuery compiled;
		SDiagnostic error;
		EXPECT_TRUE(Store.Live().Compile(Query, compiled, &error))
			<< Query.Describe().CStr() << ": " << error.Message.CStr();
		std::vector<SRecordId> records;
		Store.Live().Run(compiled, records);
		std::vector<FString> names;
		for (const SRecordId record : records)
		{
			SAssetData data;
			EXPECT_TRUE(Store.Live().GetRecord(record, data));
			const FStringView path = data.MountPath.View();
			names.emplace_back(path.StartsWith("/Project/Users/") ? path.Mid(15u, 1u) : path);
		}
		std::sort(names.begin(), names.end());
		FString all;
		for (const FString& name : names)
		{
			all += name;
		}
		return all;
	}

	[[nodiscard]] FString Run (FStringView Text) const
	{
		SDiagnostic error;
		const std::optional<SAssetQuery> query = SAssetQuery::Parse(Text, &error);
		EXPECT_TRUE(query.has_value()) << FString(Text).CStr() << ": " << error.Message.CStr();
		return query.has_value() ? Run(*query) : FString();
	}

	test::CScopedTestTypes Types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	CRegistryStore Store;
};
}


TEST_F(ConsolidatedIdQueryTest_T, AReferenceValueFindsItsUsesUnderEveryIdThatLeadsThere)
{
	EXPECT_EQ(Run("Upgrade=/Project/W/Carbine.frt"), "ABCE");
	EXPECT_EQ(Run("Upgrade:/Project/W/Carbine.frt"), "ABCE");
	EXPECT_EQ(Run("Upgrade=Carbine"), "ABCE");
	EXPECT_EQ(Run("Upgrade!=/Project/W/Carbine.frt"), "D") << "what leads there is not something else";
	EXPECT_EQ(Run("Upgrade in (/Project/W/Carbine.frt)"), "ABCE");
	EXPECT_EQ(Run("Upgrade in (/Project/W/Pistol.frt, /Project/W/Carbine.frt)"), "ABCDE");
	EXPECT_EQ(Run("Upgrade=/Project/W/Pistol.frt"), "D");

	// A row: by its table's GUID of now or a consolidated one, and by the id its key has now or the one it kept.
	EXPECT_EQ(Run("Ammo=/Project/D/Ammo.frt#Rifle"), "AB");
	EXPECT_EQ(Run("Ammo=/Project/D/Ammo.frt#Slug"), "CDE");
	EXPECT_EQ(Run("Ammo!=/Project/D/Ammo.frt#Rifle"), "CDE");
}

TEST_F(ConsolidatedIdQueryTest_T, AnIdFromCodeStandsForWhatItLeadsTo)
{
	for (const FStringView name :
		{ FStringView("carbine"), FStringView("old"), FStringView("older"), FStringView("ledger") })
	{
		const STagValue value = Reference(ETagType::AssetRef, SAssetId { Guid(name), 0u });
		EXPECT_EQ(Run(SAssetQuery().Where("Upgrade", ECompare::Eq, value)), "ABCE") << FString(name).CStr();
	}
	const auto byRow = [this] (const SAssetId& Id)
	{
		return Run(SAssetQuery().Where("Ammo", ECompare::Eq, Reference(ETagType::RowRef, Id)));
	};
	EXPECT_EQ(byRow(RowOf("ammo", "Rifle")), "AB");
	EXPECT_EQ(byRow(RowOf("shells", "Rifle")), "AB");
	EXPECT_EQ(byRow(RowOf("ammo", "Buck")), "CDE");
	EXPECT_EQ(byRow(RowOf("ammo", "Slug")), "CDE");
	EXPECT_EQ(byRow(RowOf("shells", "Buck")), "CDE");
	// One that leads nowhere is compared as it is.
	EXPECT_EQ(
		Run(SAssetQuery().Where("Upgrade", ECompare::Eq, Reference(ETagType::AssetRef, { Guid("nobody"), 0u }))), "");
	EXPECT_EQ(byRow(RowOf("nobody", "Rifle")), "");
}

// The consolidated table's Buck became this one's Rifle, which the ledger says in an entry of its own, while this table has a
// row with Buck's id too. That entry decides, not the GUID's: a document that names the retired Buck uses Rifle.
TEST_F(ConsolidatedIdQueryTest_T, ARetiredRowWithAnEntryOfItsOwnStandsForTheRowThatTookItOver)
{
	SRegistryDelta delta;
	SIdLedgerSet& ledger = delta.IdLedgers.emplace_back();
	ledger.Root = "Project";
	ledger.Aliases = {
		SIdLedgerAlias { SAssetId { Guid("ledger"), 0u }, SAssetId { Guid("carbine"), 0u } },
		SIdLedgerAlias { RowOf("shells", "Buck"), RowOf("ammo", "Rifle") }
	};
	Store.Commit(std::move(delta));
	const auto byRow = [this] (const SAssetId& Id)
	{
		return Run(SAssetQuery().Where("Ammo", ECompare::Eq, Reference(ETagType::RowRef, Id)));
	};
	EXPECT_EQ(byRow(RowOf("shells", "Buck")), "ABD");
	EXPECT_EQ(byRow(RowOf("ammo", "Rifle")), "ABD");
	EXPECT_EQ(byRow(RowOf("shells", "Rifle")), "ABD");
	EXPECT_EQ(byRow(RowOf("ammo", "Buck")), "CE");
	EXPECT_EQ(Run("Ammo=/Project/D/Ammo.frt#Rifle"), "ABD");
	EXPECT_EQ(Run("Ammo=/Project/D/Ammo.frt#Slug"), "CE");
	EXPECT_EQ(Run("ref:/Project/D/Ammo.frt#Rifle"), "ABD") << "as the edges say";

	// A third table was made into that one before, so its Buck went the same way, though no line of the ledger names it.
	SRegistryDelta more;
	AddUser(more, "F", SAssetId { Guid("pistol"), 0u }, RowOf("crates", "Buck"));
	AddUser(more, "G", SAssetId { Guid("pistol"), 0u }, RowOf("crates", "Rifle"));
	SIdLedgerSet& longer = more.IdLedgers.emplace_back();
	longer.Root = "Project";
	longer.Aliases = {
		SIdLedgerAlias { SAssetId { Guid("ledger"), 0u }, SAssetId { Guid("carbine"), 0u } },
		SIdLedgerAlias { RowOf("shells", "Buck"), RowOf("ammo", "Rifle") },
		SIdLedgerAlias { SAssetId { Guid("crates"), 0u }, SAssetId { Guid("shells"), 0u } }
	};
	Store.Commit(std::move(more));
	EXPECT_EQ(byRow(RowOf("crates", "Buck")), "ABDFG");
	EXPECT_EQ(byRow(RowOf("crates", "Rifle")), "ABDFG");
	EXPECT_EQ(byRow(RowOf("ammo", "Buck")), "CE");
	EXPECT_EQ(Run("Ammo=/Project/D/Ammo.frt#Rifle"), "ABDFG");
	EXPECT_EQ(Run("ref:/Project/D/Ammo.frt#Rifle"), "ABDFG");
}

TEST_F(ConsolidatedIdQueryTest_T, RefAndDepFollowEveryIdThatLeadsThere)
{
	EXPECT_EQ(Run("ref:/Project/W/Carbine.frt"), "ABCE");
	EXPECT_EQ(Run("ref:~/Project/W/Carbine.frt"), "ABCE");
	EXPECT_EQ(Run("ref:/Project/W/Pistol.frt"), "D");
	EXPECT_EQ(Run("ref:/Project/D/Ammo.frt"), "ABCDE");
	EXPECT_EQ(Run("ref:/Project/D/Ammo.frt#Rifle"), "AB");
	EXPECT_EQ(Run("ref:/Project/D/Ammo.frt#Slug"), "CDE");
	EXPECT_EQ(Run("dep:/Project/Users/B.frt"), "/Project/D/Ammo.frt/Project/W/Carbine.frt");
	EXPECT_EQ(Run("dep:/Project/Users/E.frt"), "/Project/D/Ammo.frt/Project/W/Carbine.frt");
	EXPECT_EQ(Run("rows dep:/Project/Users/B.frt"), "/Project/D/Ammo.frt#Rifle");
	for (const FStringView name : { FStringView("carbine"), FStringView("old"), FStringView("ledger") })
	{
		EXPECT_EQ(Run(SAssetQuery().References(SAssetId { Guid(name), 0u })), "ABCE") << FString(name).CStr();
	}
	EXPECT_EQ(Run(SAssetQuery().References(RowOf("shells", "Rifle"))), "AB");
}

// A GUID that a record of its own takes back leads there again, and no more to the one it was consolidated into.
TEST_F(ConsolidatedIdQueryTest_T, AnIdThatARecordHoldsItselfLeadsToThatRecordAlone)
{
	SRegistryDelta delta;
	AddWeapon(delta, "/Project/W/Old.frt", "old");
	Store.Commit(std::move(delta));
	EXPECT_EQ(Run("Upgrade=/Project/W/Carbine.frt"), "ACE");
	EXPECT_EQ(Run("Upgrade=/Project/W/Old.frt"), "B");
	EXPECT_EQ(Run("ref:/Project/W/Old.frt"), "B");
}
