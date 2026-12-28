// Runtime queries (Assets/Catalog/CatalogQuery.h; design §10.6) over hand-built views and the fake catalog, with no registry,
// so in every configuration: what each comparison means, what a name may refer to, what does not compile and the words it is
// refused with, the scopes of several types, the order, and reads of one tag. That the registry's query engine answers the
// same is CatalogQueryFuzzTest's.
#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <limits>
#include <map>
#include <optional>
#include <vector>

#include "Assets/Catalog/CatalogTestTypes.h"
#include "Assets/Catalog/HandCatalogView.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "TestCommon.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/Catalog/CatalogQuery.h"
#include "Assets/PrimaryAssetId.h"
#include "Assets/Registry/AssetQuery.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/QueryValues.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/ScopedTestTypes.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using test::CHandCatalogView;
using test::TestGuid;
using test::TestId;


// A struct that lies in assets and is the type of none: it has the names of two of a relic's keys, one as a number, and one
// key of its own. Nothing of it is cooked.
namespace nested
{
struct SCharm
{
	double Power = 0.0;
	int32 Title = 0;
	int32 Charge = 0;
};
}


FRT_DECLARE_TYPE(nested::SCharm, "CatalogTest.Charm");

FRT_REFLECT_STRUCT(nested::SCharm)
	FRT_FIELD(Power, meta::Searchable)
	FRT_FIELD(Title, meta::Searchable)
	FRT_FIELD(Charge, meta::Searchable)
FRT_REFLECT_END()


namespace
{
using FValues = CHandCatalogView::FValues;

STagValue Int (int64 Value)
{
	return STagValue::FromInt64(Value);
}

STagValue Decimal (double Value)
{
	return STagValue::FromDouble(Value);
}

STagValue Text (FStringView Value)
{
	return STagValue::FromName(Value);
}

constexpr double NaN = std::numeric_limits<double>::quiet_NaN();

using FNames = std::vector<FString>;


/**
 * Three pieces of gear, two helmets, two shields, three relics, a texture with a sub-asset one, two tables with rows whose
 * type cooks them and one whose does not. "Hidden" is a record of the dev catalog that no view has: an asset that does not ship.
 */
class CQueryWorld
{
public:
	CQueryWorld ()
	{
		EXPECT_TRUE(Types.IsRegistered());
		Texture = reflect::core_types::Get().Texture;
		const reflect::TypeId table = reflect::core_types::Get().DataTable;
		AddAsset(
			1u, Types.Gear, "Boots",
			{ { "Armor", { Int(2) } }, { "Weight", { Decimal(1.5) } }, { "Vendor", { Text("Acme") } } });
		AddAsset(
			2u, Types.Gear, "Cloak",
			{ { "Armor", { Int(5) } }, { "Weight", { Decimal(NaN) } }, { "Vendor", { Text("acme") } } });
		AddAsset(3u, Types.Gear, "Gloves", { { "Weight", { Decimal(3.0) } } });
		AddAsset(
			4u, Types.Helmet, "Helm",
			{
				{ "Armor", { Int(5) } },
				{ "Weight", { Decimal(2.0) } },
				{ "Vendor", { Text("ACME") } },
				{ "Element", { CHandCatalogView::Enum(1u) } }
			});
		AddAsset(
			5u, Types.Helmet, "Hood",
			{
				{ "Armor", { Int(9) } },
				{ "Weight", { Decimal(0.5) } },
				{ "Vendor", { Text("Žižka") } },
				{ "Element", { CHandCatalogView::Enum(2u) } }
			});
		AddAsset(6u, Types.Shield, "Buckler", { { "Element", { CHandCatalogView::Enum(0u) } } });
		AddAsset(7u, Types.Shield, "Kite", { { "Element", { CHandCatalogView::Enum(1u) } } });
		AddAsset(
			8u, Types.Relic, "Crown",
			{
				{ "Title", { Text("Old Crown") } },
				{ "Traits", { Text("Gold"), Text("Old") } },
				{ "Power", { Decimal(4.0) } },
				{ "Worth", { Decimal(40.0) } },
				{ "bCursed", { STagValue::FromBool(true) } },
				{ "Holder", { CHandCatalogView::Ref(TestId(4u)) } },
				{ "Element", { CHandCatalogView::Enum(1u) } }
			},
			false, "TheCrown");
		AddAsset(
			9u, Types.Relic, "Idol",
			{
				{ "Title", { Text("Idol") } },
				{ "Traits", { Text("Old"), Text("Stone") } },
				{ "Power", { Decimal(7.0) } },
				{ "Worth", { Decimal(70.0) } },
				{ "bCursed", { STagValue::FromBool(false) } },
				{ "Holder", { CHandCatalogView::Ref(TestId(1u)) } },
				{ "Element", { CHandCatalogView::Enum(0u) } }
			},
			false, "TheIdol");
		AddAsset(
			10u, Types.Relic, "Shard", { { "Title", { Text("idol") } }, { "bCursed", { STagValue::FromBool(false) } } },
			false, "TheShard");
		View.AddType(Texture, { "Width", "$Labels" });
		AddAsset(11u, Texture, "Rock", { { "Width", { Int(1024) } }, { "$Labels", { Text("Stone"), Text("Big") } } });
		AddAsset(12u, Texture, "image:Rock", { { "Width", { Int(64) } }, { "$Labels", { Text("Stone") } } }, true);
		AddAsset(17u, Texture, "Sand", { { "Width", { Int(64) } }, { "$Labels", { Text("Stone") } } });

		AddAsset(20u, table, "Stats", {}, false, "Stats");
		AddAsset(21u, table, "More", {}, false, "More");
		AddAsset(22u, table, "Plain", {}, false, "Plain");
		View.AddTable(TestId(20u), Types.StatRow);
		View.AddTable(TestId(21u), Types.StatRow);
		View.AddTable(TestId(22u), Types.PlainRow);
		View.AddRow(
			TestId(20u), "Orc",
			{ { "Points", { Int(3) } }, { "Ratio", { Decimal(0.5) } }, { "Title", { Text("Orc") } } });
		View.AddRow(
			TestId(20u), "Elf",
			{
				{ "Points", { Int(8) } },
				{ "Ratio", { Decimal(NaN) } },
				{ "Gear", { CHandCatalogView::Ref(TestId(4u)) } }
			});
		View.AddRow(TestId(20u), "Ent", { { "Points", { Int(5) } } }, 77u);   // pinned: its id is not its key's
		View.AddRow(TestId(21u), "Orc", { { "Points", { Int(4) } } });
		View.AddRow(TestId(22u), "Low", { { "Points", { Int(1) } } });

		Catalog.Add(SAssetId { TestGuid(30u), 0u }, GetDefaultAssetType(Types.Gear), Types.Gear, "/Project/Hidden.frt");
		Catalog.AddAlias(TestId(40u), TestId(4u));
		Catalog.AddAlias(TestId(41u), TestId(20u));
		Use();
	}

	void AddAsset (
		uint32 Number,
		reflect::TypeId Type,
		FStringView Name,
		FValues Values,
		bool bSubAsset = false,
		FStringView PrimaryName = {})
	{
		const EAssetTypeIndex assetType = GetDefaultAssetType(Type);
		Catalog.Add(SAssetId { TestGuid(Number), 0u }, assetType, Type, FString::Format("/Project/{}.frt", Name));
		if (!PrimaryName.IsEmpty())
		{
			Catalog.AddPrimary(
				assetType == EAssetTypeIndex::DataTable ? FStringView("DataTable") : FStringView("TestRelic"),
				PrimaryName, TestId(Number));
		}
		View.AddAsset(Type, { TestId(Number), FString(Name), std::move(Values), bSubAsset, FString(PrimaryName) });
		Names[TestId(Number).Value] = FString(Name);
	}

	void Use () { Catalog.SetView(View.Finish()); }

	// The names of the assets a query finds, in its order; the failure's text as one name of its own.
	[[nodiscard]] FNames Run (const SAssetQuery& Query) const
	{
		std::vector<SAssetId64> ids { TestId(99u) };
		SDiagnostic error;
		if (!RunCatalogQuery(*Catalog.GetView(), Catalog, Query, ids, error))
		{
			EXPECT_TRUE(ids.empty()) << "a query that does not compile leaves nothing in Out";
			return {
				FString::Format(
					"{}{}", error.Code != 0u ? FormatDiagnosticCode(error.Code) + ": " : FString(), error.Message)
			};
		}
		FNames names;
		for (const SAssetId64 id : ids)
		{
			names.push_back(Names.at(id.Value));
		}
		return names;
	}

	// The same for rows: "Table.Key", the key found by the row's id.
	[[nodiscard]] FNames RunRows (const SAssetQuery& Query) const
	{
		std::vector<SRowKey> rows { SRowKey { TestId(99u), 1u } };
		SDiagnostic error;
		if (!RunCatalogQuery(*Catalog.GetView(), Catalog, Query, rows, error))
		{
			EXPECT_TRUE(rows.empty());
			return {
				FString::Format(
					"{}{}", error.Code != 0u ? FormatDiagnosticCode(error.Code) + ": " : FString(), error.Message)
			};
		}
		FNames names;
		for (const SRowKey& row : rows)
		{
			const SCatalogTable& table = *FindCatalogRowTable(*Catalog.GetView(), row.Table);
			const uint64 cell = FindCatalogColumn(table, "$Name")->Cells[*FindCatalogRow(table, row.RowId)];
			names.push_back(
				FString::Format("{}.{}", Names.at(row.Table.Value), GetCatalogText(*Catalog.GetView(), cell)));
		}
		return names;
	}

	[[nodiscard]] static SAssetQuery Parse (FStringView Text)
	{
		SDiagnostic error;
		const std::optional<SAssetQuery> query = SAssetQuery::Parse(Text, &error);
		EXPECT_TRUE(query.has_value()) << FString(Text).CStr() << ": " << error.Message.CStr();
		return query.value_or(SAssetQuery {});
	}

	// A text's result by name, for the tests that are not about the order.
	[[nodiscard]] FNames Find (FStringView Text) const { return Sorted(Run(Parse(Text))); }
	[[nodiscard]] FNames FindRows (FStringView Text) const { return Sorted(RunRows(Parse(Text))); }

	[[nodiscard]] static FNames Sorted (FNames Names)
	{
		std::sort(Names.begin(), Names.end());
		return Names;
	}

	test::catalog::CCatalogTestTypes Types;
	reflect::TypeId Texture = reflect::InvalidTypeId;
	test::CFakeCatalog Catalog;
	CHandCatalogView View;
	std::map<uint64, FString> Names;
};


// A catalog that may not be asked for a record: a dev catalog compares from then on what the asset loads from (Find). It counts
// how often it is asked for a persistent id.
class CNoFindCatalog final : public ICatalog
{
public:
	explicit CNoFindCatalog (const test::CFakeCatalog& InCatalog) noexcept
		: Catalog(InCatalog)
	{}

	[[nodiscard]] virtual std::optional<SCatalogEntry> Find (SAssetId64 Id) const override
	{
		ADD_FAILURE() << "a query asked for a record";
		return Catalog.Find(Id);
	}

	[[nodiscard]] virtual SAssetId64 ResolveAlias (SAssetId64 Id) const override { return Catalog.ResolveAlias(Id); }

	virtual void ForEachHardDependency (
		SAssetId64 Id,
		TFunctionRef<void(SAssetId64 Target, bool bRow)> Visit) const override
	{
		Catalog.ForEachHardDependency(Id, Visit);
	}

	[[nodiscard]] virtual std::optional<SAssetId64> ResolvePath (FStringView MountPath) const override
	{
		return Catalog.ResolvePath(MountPath);
	}

	[[nodiscard]] virtual std::optional<SAssetId64> ResolvePrimary (FStringView Alias, FStringView Name) const override
	{
		return Catalog.ResolvePrimary(Alias, Name);
	}

	[[nodiscard]] virtual std::optional<SAssetId64> ResolveRow (SAssetId64 Table, FStringView RowKey) const override
	{
		return Catalog.ResolveRow(Table, RowKey);
	}

	virtual void GetDebugName (SAssetId64 Id, FString& Out) const override { Catalog.GetDebugName(Id, Out); }
	[[nodiscard]] virtual bool IsInitialScanComplete () const override { return Catalog.IsInitialScanComplete(); }

	[[nodiscard]] virtual std::optional<SAssetId> FindAssetId (SAssetId64 Id) const override
	{
		++AssetIdsAsked;
		return Catalog.FindAssetId(Id);
	}

	virtual bool ForEachBundleMember (
		SAssetId64 Id,
		FStringView Bundle,
		TFunctionRef<void(SAssetId64 Member)> Visit) const override
	{
		return Catalog.ForEachBundleMember(Id, Bundle, Visit);
	}

	virtual void ForEachPrimary (
		FStringView Alias,
		TFunctionRef<void(FStringView Name, SAssetId64 Id)> Visit) const override
	{
		Catalog.ForEachPrimary(Alias, Visit);
	}

	[[nodiscard]] virtual bool GetPrimaryId (SAssetId64 Id, SPrimaryAssetId& Out) const override
	{
		return Catalog.GetPrimaryId(Id, Out);
	}

	[[nodiscard]] virtual const SCatalogView* GetView () const override { return Catalog.GetView(); }

	mutable uint32 AssetIdsAsked = 0u;

private:
	const test::CFakeCatalog& Catalog;
};


struct SCase
{
	FStringView Text;
	FNames Expected;
};


void ExpectAll (const CQueryWorld& World, const std::vector<SCase>& Cases, bool bRows = false)
{
	for (const SCase& test : Cases)
	{
		EXPECT_EQ(bRows ? World.FindRows(test.Text) : World.Find(test.Text), test.Expected)
			<< FStringView(test.Text).GetData();
	}
}
}


TEST(CatalogQueryTest, ATypeTermFindsItsTypeAndTheTypesDerivedFromIt)
{
	FRT_TEST_MEMORY_POOL();
	const CQueryWorld world;
	ExpectAll(
		world,
		{
			{ "type:CatalogTest.Gear", { "Boots", "Cloak", "Gloves", "Helm", "Hood" } },
			{ "type=CatalogTest.Gear", { "Boots", "Cloak", "Gloves" } },
			{ "type:Helmet", { "Helm", "Hood" } },
			{ "type:Helmet type:Shield", { "Buckler", "Helm", "Hood", "Kite" } },
			{ "type:CatalogTest.Gear (type:Helmet or Armor=2)", { "Boots", "Helm", "Hood" } },
			{ "type:frt.DataTable", { "More", "Plain", "Stats" } },
		});
	EXPECT_EQ(world.Find("type:Nope"), FNames { "unknown type 'Nope'" });
}

TEST(CatalogQueryTest, ComparisonsAreTheSharedRules)
{
	FRT_TEST_MEMORY_POOL();
	const CQueryWorld world;
	ExpectAll(
		world,
		{
			// Integers, and against a fraction as reals.
			{ "type:CatalogTest.Gear Armor=5", { "Cloak", "Helm" } },
			{ "type:CatalogTest.Gear Armor!=5", { "Boots", "Hood" } },
			{ "type:CatalogTest.Gear Armor>=4.5", { "Cloak", "Helm", "Hood" } },
			{ "type:CatalogTest.Gear Armor=4.5", {} },
			{ "type:CatalogTest.Gear Armor in (2, 9)", { "Boots", "Hood" } },
			// NaN fails every comparison but !=.
			{ "type:CatalogTest.Gear Weight<1000", { "Boots", "Gloves", "Helm", "Hood" } },
			{ "type:CatalogTest.Gear Weight<=1000", { "Boots", "Gloves", "Helm", "Hood" } },
			{ "type:CatalogTest.Gear Weight>=-1000", { "Boots", "Gloves", "Helm", "Hood" } },
			{ "type:CatalogTest.Gear Weight!=1.5", { "Cloak", "Gloves", "Helm", "Hood" } },
			{ "type:CatalogTest.Gear Weight in (1.5, 3)", { "Boots", "Gloves" } },
			// Text by its fold; ':' is a prefix.
			{ "type:CatalogTest.Gear Vendor=ACME", { "Boots", "Cloak", "Helm" } },
			{ "type:CatalogTest.Gear Vendor=ŽIŽKA", { "Hood" } },
			{ "type:CatalogTest.Gear Vendor:ac", { "Boots", "Cloak", "Helm" } },
			{ "type:CatalogTest.Gear Vendor!=acme", { "Hood" } },
			{ "type:Relic Title:old", { "Crown" } },
			{ "type:Relic Title=IDOL", { "Idol", "Shard" } },
			// An enum by its entry's name, the name's fold, a former name, its number.
			{ "type:Helmet Element=Fire", { "Helm" } },
			{ "type:Helmet Element=fire", { "Helm" } },
			{ "type:Helmet Element=Burn", { "Helm" } },
			{ "type:Helmet Element=2", { "Hood" } },
			{ "type:Helmet Element!=Fire", { "Hood" } },
			{ "bCursed=true", { "Crown" } },
			{ "bCursed=false", { "Idol", "Shard" } },
			// A computed key, absent on one relic.
			{ "Worth>=40", { "Crown", "Idol" } },
			{ "Worth<50", { "Crown" } },
			// Several values: any of them; for != none.
			{ "Traits=old", { "Crown", "Idol" } },
			{ "Traits=gold", { "Crown" } },
			{ "Traits!=gold", { "Idol" } },
			{ "Traits:st", { "Idol" } },
			{ "Traits in (Gold, Stone)", { "Crown", "Idol" } },
		});
	const auto run = [&world] (FStringView Type, FStringView Key, ECompare Op)
	{
		return CQueryWorld::Sorted(world.Run(SAssetQuery().OfType(Type).Where(Key, Op)));
	};
	EXPECT_EQ(
		run("CatalogTest.Gear", "Weight", ECompare::Exists), (FNames { "Boots", "Cloak", "Gloves", "Helm", "Hood" }))
		<< "NaN is a value";
	EXPECT_EQ(run("CatalogTest.Gear", "Armor", ECompare::Exists), (FNames { "Boots", "Cloak", "Helm", "Hood" }));
	EXPECT_EQ(run("CatalogTest.Gear", "Armor", ECompare::Missing), FNames { "Gloves" });
	EXPECT_EQ(run("CatalogTest.Relic", "Worth", ECompare::Missing), FNames { "Shard" });
	EXPECT_EQ(run("CatalogTest.Relic", "Traits", ECompare::Missing), FNames { "Shard" });
	EXPECT_EQ(run("CatalogTest.Gear", "Weight", ECompare::Missing), FNames {});
	EXPECT_EQ(
		CQueryWorld::Sorted(
			world.Run(SAssetQuery().OfType("CatalogTest.Gear").Where("Weight", ECompare::Ne, Decimal(NaN)))),
		(FNames { "Boots", "Cloak", "Gloves", "Helm", "Hood" }))
		<< "nothing equals NaN";
	EXPECT_EQ(
		world.Run(SAssetQuery().OfType("CatalogTest.Relic").Where("Title", ECompare::Contains, Text("CROWN"))),
		FNames { "Crown" });
}

// A list past a length is ordered at compile, and each row looks its value up there: the answers are a short list's.
TEST(CatalogQueryTest, ALongInListAnswersAsAShortOne)
{
	FRT_TEST_MEMORY_POOL();
	const CQueryWorld world;
	const auto run = [&world] (FStringView Type, FStringView Key, std::vector<STagValue> Values, auto&& Filler)
	{
		const auto find = [&]
		{
			return CQueryWorld::Sorted(world.Run(SAssetQuery().OfType(Type).WhereIn(Key, Values)));
		};
		const FNames few = find();
		// Descending and on both sides of the values, so that nothing is in order by chance; one value twice.
		Values.push_back(Values.front());
		for (int32 i = 40; i > 0; --i)
		{
			Values.insert(i % 2 == 0 ? Values.begin() : Values.end(), Filler(i));
		}
		EXPECT_EQ(find(), few) << FString(Key).CStr();
		return few;
	};
	const auto numbers = [] (int32 I) { return Int(I % 2 == 0 ? 1000 + I : -1000 - I); };
	EXPECT_EQ(run("CatalogTest.Gear", "Armor", { Int(9), Int(2) }, numbers), (FNames { "Boots", "Hood" }));
	EXPECT_EQ(
		run("CatalogTest.Gear", "Armor", { Decimal(9.0), Int(2), Decimal(4.5) }, numbers), (FNames { "Boots", "Hood" }))
		<< "as reals";
	// Cloak's weight is NaN, and so are half of the list's values.
	const auto reals = [] (int32 I) { return Decimal(I % 2 == 0 ? NaN : -1000.0 + I); };
	EXPECT_EQ(
		run("CatalogTest.Gear", "Weight", { Decimal(3.0), Decimal(NaN), Decimal(0.5) }, reals),
		(FNames { "Gloves", "Hood" }));
	EXPECT_EQ(run("CatalogTest.Gear", "Weight", { Decimal(NaN) }, [] (int32) { return Decimal(NaN); }), FNames {});
	const auto texts = [] (int32 I) { return Text(FString::Format("{}{}", I % 2 == 0 ? "A" : "z", I)); };
	EXPECT_EQ(
		run("CatalogTest.Gear", "Vendor", { Text("ŽIŽKA"), Text("aCME") }, texts),
		(FNames { "Boots", "Cloak", "Helm", "Hood" }))
		<< "folded";
	EXPECT_EQ(run("CatalogTest.Relic", "Traits", { Text("stone"), Text("gold") }, texts), (FNames { "Crown", "Idol" }))
		<< "any of several";
	EXPECT_EQ(
		run("CatalogTest.Helmet", "Element", { CHandCatalogView::Enum(2u) },
			[] (int32 I) { return CHandCatalogView::Enum(100u + static_cast<uint32>(I)); }),
		FNames { "Hood" });
	EXPECT_EQ(
		run("CatalogTest.Relic", "Holder", { CHandCatalogView::Ref(TestId(40u)), CHandCatalogView::Ref(TestId(1u)) },
			[] (int32 I) { return CHandCatalogView::Ref(TestId(1000u + static_cast<uint32>(I))); }),
		(FNames { "Crown", "Idol" }))
		<< "one by its former id";
}

TEST(CatalogQueryTest, ABareKeyLooksAtTheTypesThatHaveIt)
{
	FRT_TEST_MEMORY_POOL();
	const CQueryWorld world;
	ExpectAll(
		world,
		{
			// Helmet's and Relic's enum knows Fire, Shield's does not; Gear has no Element at all.
			{ "Element=Fire", { "Crown", "Helm" } },
			{ "Element=Tower", { "Kite" } },
			// By number every enum has it.
			{ "Element=1", { "Crown", "Helm", "Kite" } },
			// Two keys of different types: no record has both.
			{ "Element=Fire Weight>0", { "Helm" } },
		});
	EXPECT_EQ(
		world.Find("Element=Water"),
		FNames {
			"CatalogTest.Helmet.Element is an enum of CatalogTest.Element (None, Fire, Ice): 'Water' is none of them"
		});
}

// The registry has types that no asset is of, with keys of their own. A query that names no type is not about them.
TEST(CatalogQueryTest, ATypeThatNoAssetIsOfIsOutsideAScopeThatDoesNotNameIt)
{
	FRT_TEST_MEMORY_POOL();
	CQueryWorld world;
	const test::CScopedTestTypes nested({ test::TypeDescOf<nested::SCharm>() }, "Core-Test.CatalogNested");
	ASSERT_TRUE(nested.IsRegistered());
	EXPECT_EQ(world.Find("Power>5"), FNames { "Idol" });
	EXPECT_EQ(world.Run(CQueryWorld::Parse("Power>1 order:Power desc")), (FNames { "Idol", "Crown" }));
	EXPECT_EQ(world.Find("Title=Idol"), (FNames { "Idol", "Shard" })) << "a number there, and no asset's";
	EXPECT_EQ(world.Find("Charge=1"), FNames { "no type has a tag 'Charge'" });
	EXPECT_EQ(world.Find("$Name:c order:Charge"), FNames { "no type has a tag 'Charge' to order by" });
	// Where a term names it the query is about it.
	EXPECT_EQ(
		world.Find("type:Charm Charge=1"),
		FNames { "COOK004: `Charge` is not cooked for `CatalogTest.Charm`: add `meta::CookTag`" });
	EXPECT_EQ(
		world.Find("(type:Charm Power>5 or bCursed=true)"),
		FNames { "COOK004: `Power` is not cooked for `CatalogTest.Charm`: add `meta::CookTag`" });

	// A label needs no type, once every type that assets have lists them.
	for (uint32 t = 0u; t < reflect::CTypeRegistry::Get().GetCount(); ++t)
	{
		const reflect::TypeId type = static_cast<reflect::TypeId>(t);
		if (IsBoundRecordType(type) && GetDefaultAssetType(type) != EAssetTypeIndex::Unknown)
		{
			world.View.AddType(type, { "$Labels" });
		}
	}
	world.Use();
	EXPECT_EQ(world.Find("label:big"), FNames { "Rock" });
}

TEST(CatalogQueryTest, SystemColumnsOfAPackage)
{
	FRT_TEST_MEMORY_POOL();
	const CQueryWorld world;
	ExpectAll(
		world,
		{
			{ "$Name=helm", { "Helm" } },
			{ "$Name:ho", { "Hood" } },
			{ "$Type=CatalogTest.Gear", { "Boots", "Cloak", "Gloves" } },
			{ "$Type!=CatalogTest.Gear type:CatalogTest.Gear", { "Helm", "Hood" } },
			{ "$PrimaryName=thecrown", { "Crown" } },
			{ "type:Relic $PrimaryName!=thecrown", { "Idol", "Shard" } },
			{ "type:Shield $Chunk=0", { "Buckler", "Kite" } },
			{ "type:Shield $Chunk>0", {} },
			{ "type:frt.Texture label:stone", { "Rock", "Sand" } },
			{ "type:frt.Texture label:big", { "Rock" } },
			{ "type:frt.Texture -label:big", { "Sand" } },
			{ "type:frt.Texture $Labels=Stone Width>100", { "Rock" } },
		});
	EXPECT_EQ(
		CQueryWorld::Sorted(
			world.Run(SAssetQuery().OfType("CatalogTest.Gear").Where("$PrimaryName", ECompare::Missing))).size(),
		5u)
		<< "a type without primary names";
}

TEST(CatalogQueryTest, ASubAssetIsFoundByATypeTermForItsTypeOrByAskingForSubAssets)
{
	FRT_TEST_MEMORY_POOL();
	CQueryWorld world;
	const reflect::TypeId mesh = reflect::core_types::Get().Mesh;
	world.View.AddType(world.Texture, { "Width" });
	world.AddAsset(13u, mesh, "mesh:Rock", {}, true);
	world.Use();
	EXPECT_EQ(world.Find("type:frt.Mesh"), FNames { "mesh:Rock" }) << "a type only sub-assets have";
	EXPECT_EQ(world.Find("$Name:mesh"), FNames {}) << "no term names the type";
	EXPECT_EQ(world.Find("(type:frt.Mesh or type:Relic) $Name:mesh"), FNames { "mesh:Rock" })
		<< "the alternative it matches names it";
	EXPECT_EQ(world.Find("(type:frt.Mesh $Name=Nope or $Type=frt.Mesh)"), FNames {}) << "the one it matches does not";
	EXPECT_EQ(world.Find("type:frt.Texture"), (FNames { "Rock", "Sand" })) << "a texture is a file of its own as well";
	EXPECT_EQ(
		CQueryWorld::Sorted(world.Run(SAssetQuery().Scope(ERecordScope::SubAssets))),
		(FNames { "image:Rock", "mesh:Rock" }));
}

TEST(CatalogQueryTest, AReferenceLiteralIsATextFormOfADocument)
{
	FRT_TEST_MEMORY_POOL();
	CQueryWorld world;
	world.AddAsset(
		14u, world.Types.Relic, "Bell", { { "Holder", { CHandCatalogView::Ref(TestId(8u)) } } }, false, "TheBell");
	const SAssetId elf { TestGuid(20u), MakeRowId("Elf") };
	const SAssetId ent { TestGuid(20u), 77u };
	world.AddAsset(
		15u, world.Types.Relic, "Horn", { { "Holder", { CHandCatalogView::Ref(MakeAssetId64(elf)) } } }, false,
		"TheHorn");
	world.AddAsset(
		16u, world.Types.Relic, "Drum", { { "Holder", { CHandCatalogView::Ref(MakeAssetId64(ent)) } } }, false,
		"TheDrum");
	world.Catalog.AddFormerPrimary("TestRelic", "OldCrown", TestId(8u));
	world.Use();
	ExpectAll(
		world,
		{
			{ "Holder=/Project/Helm.frt", { "Crown" } },
			{ "Holder=TestRelic:TheCrown", { "Bell" } },
			{ "Holder=testrelic:thecrown", { "Bell" } },
			{ "Holder=TestRelic:OldCrown", { "Bell" } },
			{ "Holder=DataTable:Stats#Elf", { "Horn" } },
			{ "Holder=DataTable:Stats#Ent", { "Drum" } },
			{ "Holder in (/Project/Helm.frt, /Project/Boots.frt)", { "Crown", "Idol" } },
			{ "Holder!=/Project/Helm.frt", { "Bell", "Drum", "Horn", "Idol" } },
			{
				"Holder=/Project/Nope.frt",
				{ "COOK004: CatalogTest.Relic.Holder:/Project/Nope.frt names no asset that ships" }
			},
		});
	// From code: an id, by whichever name it has. One that is no asset's compares, and nothing holds it.
	const auto byId = [&world] (SAssetId64 Id)
	{
		return world.Run(SAssetQuery().Where("Holder", ECompare::Eq, CHandCatalogView::Ref(Id)));
	};
	EXPECT_EQ(byId(TestId(4u)), FNames { "Crown" });
	EXPECT_EQ(byId(TestId(40u)), FNames { "Crown" }) << "an alias";
	EXPECT_EQ(byId(TestId(98u)), FNames {});
	EXPECT_EQ(world.Run(SAssetQuery().WithId(SAssetId { TestGuid(40u), 0u })), FNames { "Helm" });
	EXPECT_EQ(world.Run(SAssetQuery().WithId(SAssetId { TestGuid(98u), 0u })), FNames {});
	EXPECT_EQ(world.Run(SAssetQuery().WithId(SAssetId { TestGuid(30u), 0u })), FNames {}) << "it does not ship";
}

// A row by its table's path and its key or the key it was renamed from, as `Alias:Name#Row` names it. A catalog answers that text
// with the row's own id, which no view lists as an asset, and a dev catalog answers it for a table that does not ship as well: the
// same words refuse it in both. The catalog here holds one path for each record, so none for a former key; QueryParityTest asks the
// real ones, which have both.
TEST(CatalogQueryTest, ARowsPathNamesTheRowThatShipsInDevAndInAPackage)
{
	FRT_TEST_MEMORY_POOL();
	for (const bool bPackage : { false, true })
	{
		SCOPED_TRACE(bPackage ? "package" : "dev");
		CQueryWorld world;
		const auto rowOf = [] (uint32 Table, uint64 RowId) { return SAssetId { TestGuid(Table), RowId }; };
		const auto addRow = [&world, bPackage] (const SAssetId& Row, FStringView Path)
		{
			if (bPackage)
			{
				world.Catalog.Add(MakeAssetId64(Row), EAssetTypeIndex::Unknown, reflect::InvalidTypeId, Path);
			}
			else
			{
				world.Catalog.Add(Row, EAssetTypeIndex::Unknown, world.Types.StatRow, Path);
			}
		};
		const reflect::TypeId table = reflect::core_types::Get().DataTable;
		const SAssetId elf = rowOf(20u, MakeRowId("Elf"));
		const SAssetId ent = rowOf(20u, 77u);
		const SAssetId hob = rowOf(20u, MakeRowId("Goblin"));   // renamed: it keeps the id of the key it had
		const SAssetId hashed = rowOf(23u, MakeRowId("Elf"));
		world.View.AddRow(TestId(20u), "Hob", {}, hob.SubId);
		world.AddAsset(23u, table, "No#1", {}, false, "Hashed");
		world.View.AddTable(TestId(23u), world.Types.StatRow);
		world.View.AddRow(TestId(23u), "Elf", {});
		addRow(elf, "/Project/Stats.frt#Elf");
		addRow(ent, "/Project/Stats.frt#Ent");
		addRow(hob, "/Project/Stats.frt#Hob");
		addRow(hashed, "/Project/No#1.frt#Elf");
		if (!bPackage)
		{
			world.Catalog.Add(
				SAssetId { TestGuid(31u), 0u }, EAssetTypeIndex::DataTable, table, "/Project/Unshipped.frt");
			world.Catalog.Add(
				rowOf(31u, MakeRowId("Elf")), EAssetTypeIndex::Unknown, world.Types.StatRow,
				"/Project/Unshipped.frt#Elf");
		}
		const auto addHolder = [&world] (uint32 Number, FStringView Name, const SAssetId& Row)
		{
			world.AddAsset(
				Number, world.Types.Relic, Name, { { "Holder", { CHandCatalogView::Ref(MakeAssetId64(Row)) } } }, false,
				FString::Format("The{}", Name));
		};
		addHolder(14u, "Horn", elf);
		addHolder(15u, "Drum", ent);
		addHolder(16u, "Lute", hob);
		addHolder(18u, "Pipe", hashed);
		world.Use();
		ExpectAll(
			world,
			{
				{ "Holder=/Project/Stats.frt#Elf", { "Horn" } },
				{ "Holder=/Project/Stats.frt#Ent", { "Drum" } },
				{ "Holder=/Project/Stats.frt#Hob", { "Lute" } },
				{ "Holder=/Project/Stats.frt#Goblin", { "Lute" } },   // the key it had, as DataTable:Stats#Goblin
				{ "Holder=DataTable:Stats#Goblin", { "Lute" } },
				{ "Holder=/Project/No#1.frt#Elf", { "Pipe" } },
				{ "Holder in (/Project/Stats.frt#Elf, DataTable:Stats#Ent)", { "Drum", "Horn" } },
				{ "Holder!=/Project/Stats.frt#Elf", { "Crown", "Drum", "Idol", "Lute", "Pipe" } },
				{
					"Holder=/Project/Stats.frt#None",
					{ "COOK004: CatalogTest.Relic.Holder:/Project/Stats.frt#None names no row that ships" }
				},
				{
					"Holder=/Project/Unshipped.frt#Elf",
					{ "COOK004: CatalogTest.Relic.Holder:/Project/Unshipped.frt#Elf names no asset that ships" }
				},
				{
					"Holder=/Project/Nope.frt#Elf",
					{ "COOK004: CatalogTest.Relic.Holder:/Project/Nope.frt#Elf names no asset that ships" }
				},
				{
					"Holder=/Project/Helm.frt#Elf",   // no table
					{ "COOK004: CatalogTest.Relic.Holder:/Project/Helm.frt#Elf names no asset that ships" }
				},
			});
		ExpectAll(
			world,
			{
				{ "table:/Project/No#1.frt", { "No#1.Elf" } },
				{
					"table:/Project/Stats.frt#Elf",
					{ "COOK004: table:/Project/Stats.frt#Elf names no table that ships" }
				},
				{ "table:DataTable:Stats#Elf", { "COOK004: table:DataTable:Stats#Elf names no table that ships" } },
			},
			true);
	}
}

// The columns hold the id an asset has now, whatever becomes of the asset. A dev catalog knows the former ids of assets that do
// not ship as well; a package's does not, so an id from code that leads to one stays what it is.
TEST(CatalogQueryTest, AnAliasOfAnAssetThatDoesNotShipFindsNothing)
{
	FRT_TEST_MEMORY_POOL();
	CQueryWorld world;
	world.AddAsset(
		14u, world.Types.Relic, "Bell", { { "Holder", { CHandCatalogView::Ref(TestId(30u)) } } }, false, "TheBell");
	world.Catalog.AddAlias(TestId(42u), TestId(30u));
	world.Use();
	const auto byHolder = [&world] (SAssetId64 Id)
	{
		return world.Run(SAssetQuery().Where("Holder", ECompare::Eq, CHandCatalogView::Ref(Id)));
	};
	EXPECT_EQ(byHolder(TestId(30u)), FNames { "Bell" }) << "its own id is in the package's column";
	EXPECT_EQ(byHolder(TestId(42u)), FNames {}) << "its former one is nowhere in the package";
}

// A row by its own id, by one it had before (an alias), and by the id its key alone would give where it keeps another. A dev
// catalog has a record of each row and knows no alias for the last; a package's has no row records, and an alias for both. Under
// the GUID of a table this one absorbed, an entry of its own for a row decides, as it does for the catalogs' ResolveAlias.
TEST(CatalogQueryTest, ARowIsNamedByEveryIdThatLeadsToItInDevAndInAPackage)
{
	FRT_TEST_MEMORY_POOL();
	for (const bool bPackage : { false, true })
	{
		SCOPED_TRACE(bPackage ? "package" : "dev");
		CQueryWorld world;
		const auto rowOf = [] (uint32 Table, uint64 RowId) { return SAssetId { TestGuid(Table), RowId }; };
		const SAssetId orc = rowOf(20u, MakeRowId("Orc"));
		const SAssetId ent = rowOf(20u, 77u);
		const SAssetId formerOrc = rowOf(20u, MakeRowId("Goblin"));
		const SAssetId entsKey = rowOf(20u, MakeRowId("Ent"));
		world.AddAsset(
			14u, world.Types.Relic, "Bell", { { "Holder", { CHandCatalogView::Ref(MakeAssetId64(orc)) } } }, false,
			"TheBell");
		world.AddAsset(
			15u, world.Types.Relic, "Drum", { { "Holder", { CHandCatalogView::Ref(MakeAssetId64(ent)) } } }, false,
			"TheDrum");
		for (const SAssetId& row : { orc, ent })
		{
			if (bPackage)
			{
				world.Catalog.Add(MakeAssetId64(row), EAssetTypeIndex::Unknown);   // nothing says whose row it is
			}
			else
			{
				world.Catalog.Add(row, EAssetTypeIndex::Unknown, world.Types.StatRow);
			}
		}
		world.Catalog.AddAlias(MakeAssetId64(formerOrc), MakeAssetId64(orc));
		if (bPackage)
		{
			world.Catalog.AddAlias(MakeAssetId64(entsKey), MakeAssetId64(ent));
		}
		// Table 20 absorbed table 41, whose Elf became an Orc and whose row 77 became one of a table that does not ship: a dev
		// catalog alone knows where that leads, and a package's alias goes by the GUID.
		const SAssetId absorbedElf = rowOf(41u, MakeRowId("Elf"));
		const SAssetId absorbedEnt = rowOf(41u, 77u);
		world.Catalog.AddAlias(MakeAssetId64(absorbedElf), MakeAssetId64(orc));
		if (bPackage)
		{
			world.Catalog.AddAlias(MakeAssetId64(absorbedEnt), MakeAssetId64(ent));
		}
		else
		{
			const SAssetId unshipped = rowOf(31u, MakeRowId("Elf"));
			world.Catalog.Add(unshipped, EAssetTypeIndex::Unknown, world.Types.StatRow);
			world.Catalog.AddAlias(MakeAssetId64(absorbedEnt), MakeAssetId64(unshipped));
		}
		world.Use();

		const auto rowsWithId = [&world] (const SAssetId& Id)
		{
			return world.RunRows(SAssetQuery().OfType("CatalogTest.StatRow").WithId(Id));
		};
		EXPECT_EQ(rowsWithId(orc), FNames { "Stats.Orc" });
		EXPECT_EQ(rowsWithId(formerOrc), FNames { "Stats.Orc" });
		EXPECT_EQ(rowsWithId(ent), FNames { "Stats.Ent" });
		EXPECT_EQ(rowsWithId(entsKey), FNames { "Stats.Ent" });
		EXPECT_EQ(rowsWithId(rowOf(41u, orc.SubId)), FNames { "Stats.Orc" }) << "the table by its former id";
		EXPECT_EQ(rowsWithId(absorbedElf), FNames { "Stats.Orc" })
			<< "its own entry, before the row that table 20 has by that id";
		EXPECT_EQ(rowsWithId(rowOf(20u, absorbedElf.SubId)), FNames { "Stats.Elf" })
			<< "the same id under the GUID table 20 has";
		EXPECT_EQ(rowsWithId(absorbedEnt), FNames { "Stats.Ent" })
			<< "an entry that leads to nothing that ships decides nothing";
		EXPECT_EQ(rowsWithId(rowOf(20u, MakeRowId("Troll"))), FNames {});
		EXPECT_EQ(rowsWithId(rowOf(20u, 0u)), FNames {}) << "the table itself";
		EXPECT_EQ(
			world.RunRows(SAssetQuery()
				.OfType("CatalogTest.StatRow")
				.WithId(entsKey)
				.WithId(formerOrc)
				.WithId(rowOf(21u, orc.SubId))
				.WithId(orc)).size(),
			3u)
			<< "each once, of two tables";
		const auto byHolder = [&world] (const SAssetId& Id)
		{
			return world.Run(SAssetQuery().Where("Holder", ECompare::Eq, CHandCatalogView::Ref(MakeAssetId64(Id))));
		};
		EXPECT_EQ(byHolder(orc), FNames { "Bell" });
		EXPECT_EQ(byHolder(formerOrc), FNames { "Bell" });
		EXPECT_EQ(byHolder(absorbedElf), FNames { "Bell" });
		EXPECT_EQ(byHolder(ent), FNames { "Drum" });
		EXPECT_EQ(byHolder(entsKey), FNames { "Drum" });
	}
}

// A save's list of rows from before a rename: the shipped rows are gone through for the first of them and once more, not for each.
TEST(CatalogQueryTest, ManyFormerRowIdsAreFoundWithoutALookAtEveryRowForEach)
{
	FRT_TEST_MEMORY_POOL();
	CQueryWorld world;
	constexpr uint32 Renamed = 100u;
	SAssetQuery query = SAssetQuery().OfType("CatalogTest.StatRow");
	SAssetQuery pinned = query;
	for (uint32 i = 0u; i < Renamed; ++i)
	{
		const FString key = FString::Format("New{:03}", i);
		const uint32 table = i % 2u == 0u ? 20u : 21u;
		world.View.AddRow(TestId(table), key, {});
		const SAssetId former { TestGuid(table), MakeRowId(FString::Format("Old{}", i)) };
		const SAssetId row { TestGuid(table), MakeRowId(key) };
		world.Catalog.Add(row, EAssetTypeIndex::Unknown, world.Types.StatRow);   // a dev catalog has a record of a row
		world.Catalog.AddAlias(MakeAssetId64(former), MakeAssetId64(row));
		query.WithId(former);
		// A row that keeps an id of its own, by the one its key would give.
		const FString pin = FString::Format("Pin{:03}", i);
		world.View.AddRow(TestId(table), pin, {}, 1000u + i);
		pinned.WithId(SAssetId { TestGuid(table), MakeRowId(pin) });
	}
	world.Use();
	const CNoFindCatalog catalog(world.Catalog);
	const auto expectAll = [&] (const SAssetQuery& Query, FStringView Prefix)
	{
		const FNames found = world.RunRows(Query);
		EXPECT_EQ(found.size(), Renamed) << FString(Prefix).CStr();
		EXPECT_TRUE(
			std::all_of(found.begin(), found.end(), [Prefix] (const FString& Name) { return Name.Contains(Prefix); }))
			<< FString(Prefix).CStr();
		std::vector<SRowKey> rows;
		SDiagnostic error;
		catalog.AssetIdsAsked = 0u;
		EXPECT_TRUE(RunCatalogQuery(*catalog.GetView(), catalog, Query, rows, error)) << error.Message.CStr();
		EXPECT_EQ(rows.size(), Renamed);
		EXPECT_LE(catalog.AssetIdsAsked, 2u * 3u)
			<< "a table's id is needed once each time its rows are gone through; there are three tables";
	};
	expectAll(query, ".New");
	expectAll(pinned, ".Pin");
}

TEST(CatalogQueryTest, WhatAPackageLacksDoesNotCompileAndTheMessageSaysWhatToDo)
{
	FRT_TEST_MEMORY_POOL();
	CQueryWorld world;
	ExpectAll(
		world,
		{
			// Keys.
			{
				"type:Relic Secret=1",
				{ "COOK004: `Secret` is not cooked for `CatalogTest.Relic`: add `meta::CookTag`" }
			},
			{
				"type:Relic order:Secret",
				{ "COOK004: `Secret` is not cooked for `CatalogTest.Relic`: add `meta::CookTag`" }
			},
			{
				"Armor=5",
				{ "COOK004: `Armor` is not cooked for `CatalogTest.Shield`: cook it, or narrow the query with `OfType`" }
			},
			{
				"type:Relic type:Shield order:Armor",
				{ "COOK004: `Armor` is not cooked for `CatalogTest.Shield`: cook it, or narrow the query with `OfType`" }
			},
			{
				"type:frt.Texture Height=1",
				{ "COOK004: `Height` is not cooked for `frt.Texture`: list it under `Cook.CookedTags`" }
			},
			{
				"type:Relic label:Old",
				{ "COOK004: `$Labels` is not cooked for `CatalogTest.Relic`: list it under `Cook.CookedTags`" }
			},
			{
				"type:Relic type:frt.Texture -label:Old",
				{ "COOK004: `$Labels` is not cooked for `CatalogTest.Relic`: list it under `Cook.CookedTags`, or narrow the query with `OfType`" }
			},
			// An EditorOnly key can be neither marked nor listed.
			{
				"type:Relic Notes=old",
				{ "COOK004: `Notes` of `CatalogTest.Relic` is EditorOnly: a package does not have it" }
			},
			{
				"type:Relic order:Notes",
				{ "COOK004: `Notes` of `CatalogTest.Relic` is EditorOnly: a package does not have it" }
			},
			{
				"Notes=old",
				{ "COOK004: `Notes` of `CatalogTest.Relic` is EditorOnly, so a package does not have it: narrow the query with `OfType`" }
			},
			// Editor scopes.
			{ "dir:/Project/Data", { "COOK004: `dir:/Project/Data` is an editor scope: a package has no folders" } },
			{ "crown", { "COOK004: the text \"crown\" is an editor scope: a package has no paths to search" } },
			{ "ref:Crown", { "COOK004: `ref:` is an editor scope: a package has no reference graph" } },
			{ "dep:Crown", { "COOK004: `dep:` is an editor scope: a package has no reference graph" } },
			{ "is:unused", { "COOK004: `is:unused` is an editor scope: a package has no registry" } },
			{ "$Folder=/Project", { "COOK004: `$Folder` is an editor scope: a package has no folders" } },
			{ "$Path:/Project", { "COOK004: `$Path` is an editor scope: a package has no paths to compare" } },
			{ "$Size>1", { "COOK004: `$Size` is an editor scope: a package has no source files" } },
			{ "$ImportStatus=Analyzed", { "COOK004: `$ImportStatus` is an editor scope: a package has no imports" } },
			{ "$Problems>0", { "COOK004: `$Problems` is an editor scope: a package has no diagnostics" } },
			{ "$Referencers=0", { "COOK004: `$Referencers` is an editor scope: a package has no reference graph" } },
			{ "$Dependencies=0", { "COOK004: `$Dependencies` is an editor scope: a package has no reference graph" } },
			{ "$CookRule=Auto", { "COOK004: `$CookRule` is an editor scope: a package has no rule files" } },
			{ "$Vcs=modified", { "COOK004: `$Vcs` is an editor scope: a package has no version control" } },
			{ "vcs:modified", { "COOK004: `$Vcs` is an editor scope: a package has no version control" } },
			{ "type:Relic -vcs:clean", { "COOK004: `$Vcs` is an editor scope: a package has no version control" } },
			{ "type:Relic order:$Vcs", { "COOK004: `$Vcs` is an editor scope: a package has no version control" } },
			{ "type:Relic order:$Path", { "COOK004: `$Path` is an editor scope: a package has no paths to compare" } },
			// In an alternative too.
			{
				"type:Relic (bCursed=true or Secret=1)",
				{ "COOK004: `Secret` is not cooked for `CatalogTest.Relic`: add `meta::CookTag`" }
			},
			// References.
			{
				"Holder=Helm",
				{ "COOK004: CatalogTest.Relic.Holder:Helm is a bare name, an editor form: write a mount path or Alias:Name" }
			},
			{
				"Holder=/Project/Hidden.frt",
				{ "COOK004: CatalogTest.Relic.Holder:/Project/Hidden.frt names no asset that ships" }
			},
			{
				"Holder=TestRelic:None",
				{ "COOK004: CatalogTest.Relic.Holder:TestRelic:None names no asset that ships" }
			},
			{
				"Holder=DataTable:Stats#None",
				{ "COOK004: CatalogTest.Relic.Holder:DataTable:Stats#None names no row that ships" }
			},
			// Rows of the other call.
			{
				"rows",
				{ "the query asks for table rows, which `QueryRows` answers: `Query` answers assets and sub-assets" }
			},
			{ "type:StatRow", { "`StatRow` is a row type: `Query` answers assets, `QueryRows` table rows" } },
		});
	// The editor's own messages, for what no executor takes. A former name compiles in none.
	ExpectAll(
		world,
		{
			{ "type:Relic Nope=1", { "no type in scope (CatalogTest.Relic) has a tag 'Nope'" } },
			{
				"type=CatalogTest.Gear Defence=1",
				{ "no type in scope (CatalogTest.Gear) has a tag 'Defence': `Armor` is its name now" }
			},
			{
				"$Nope=1",
				{
					"unknown column $Nope (known: $Type, $Name, $Path, $Folder, $Labels, $Size, $ImportStatus, $Problems, $Referencers, "
					"$Dependencies, $CookRule, $Chunk, $PrimaryName, $Vcs)"
				}
			},
			{ "type:Relic bCursed>true", { "CatalogTest.Relic.bCursed has no order: it takes =, !=, ':' or in" } },
			{ "type:Relic Power=high", { "CatalogTest.Relic.Power compares numbers: 'high' is not one" } },
		});
	world.Catalog.SetPathLookup(false);
	EXPECT_EQ(
		world.Run(CQueryWorld::Parse("Holder=/Project/Helm.frt")),
		FNames {
			"COOK004: CatalogTest.Relic.Holder:/Project/Helm.frt is a path, and the package has no paths (`Cook.PathLookup: false`): write Alias:Name"
		});
	EXPECT_EQ(world.Run(CQueryWorld::Parse("Holder=TestRelic:TheCrown")), FNames {});
	EXPECT_EQ(
		world.Run(SAssetQuery().Scope(ERecordScope::All)),
		FNames { "the query asks for table rows, which `QueryRows` answers: `Query` answers assets and sub-assets" });
}

// What compiles is decided by the executable's types, never by what happens to ship.
TEST(CatalogQueryTest, AnEmptyPackageCompilesTheSameQueries)
{
	FRT_TEST_MEMORY_POOL();
	const test::catalog::CCatalogTestTypes types;
	test::CFakeCatalog catalog;
	CHandCatalogView empty;
	for (const reflect::TypeId type : { types.Gear, types.Helmet, types.Shield, types.Relic, types.StatRow })
	{
		empty.AddType(type);
	}
	std::vector<SAssetId64> ids;
	std::vector<SRowKey> rows;
	SDiagnostic error;
	const SCatalogView& view = empty.Finish();
	EXPECT_TRUE(RunCatalogQuery(view, catalog, CQueryWorld::Parse("type:Relic Worth>1 order:Power"), ids, error))
		<< error.Message.CStr();
	EXPECT_TRUE(ids.empty());
	EXPECT_TRUE(RunCatalogQuery(view, catalog, CQueryWorld::Parse("rows type:StatRow Points>1"), rows, error))
		<< error.Message.CStr();
	EXPECT_FALSE(RunCatalogQuery(view, catalog, CQueryWorld::Parse("type:Relic Secret>1"), ids, error));
	EXPECT_EQ(error.Message, "`Secret` is not cooked for `CatalogTest.Relic`: add `meta::CookTag`");
	EXPECT_EQ(error.Column, 12u) << "the term's place in the text";
	EXPECT_EQ(error.Line, 1u);
	EXPECT_EQ(error.Severity, ESeverity::Error);
}

TEST(CatalogQueryTest, RowsAreFoundByTableTypeAndKey)
{
	FRT_TEST_MEMORY_POOL();
	const CQueryWorld world;
	ExpectAll(
		world,
		{
			{ "rows type:StatRow", { "More.Orc", "Stats.Elf", "Stats.Ent", "Stats.Orc" } },
			{ "type:StatRow table:Stats", { "Stats.Elf", "Stats.Ent", "Stats.Orc" } },
			{ "table:stats", { "Stats.Elf", "Stats.Ent", "Stats.Orc" } },
			{ "table:DataTable:Stats Points>=5", { "Stats.Elf", "Stats.Ent" } },
			{ "table:/Project/More.frt", { "More.Orc" } },
			{ "table:Stats table:More Points<5", { "More.Orc", "Stats.Orc" } },
			{ "table:Stats Ratio<1", { "Stats.Orc" } },
			{ "table:Stats Ratio!=0.5", { "Stats.Elf" } },
			{ "table:Stats Gear=/Project/Helm.frt", { "Stats.Elf" } },
			{ "table:Stats $Name=ent", { "Stats.Ent" } },
			// What a row's type or table does not allow.
			{
				"table:Stats Cost=1", { "COOK004: `Cost` is not cooked for `CatalogTest.StatRow`: add `meta::CookTag`" }
			},
			{ "table:Plain", { "COOK004: rows of `CatalogTest.PlainRow` are not cooked: add `meta::CookRowTags`" } },
			{
				"rows type:PlainRow",
				{ "COOK004: rows of `CatalogTest.PlainRow` are not cooked: add `meta::CookRowTags`" }
			},
			{
				"rows type:PlainRow Points=1",
				{ "COOK004: rows of `CatalogTest.PlainRow` are not cooked: add `meta::CookRowTags`" }
			},
			{ "table:Nope", { "COOK004: table:Nope names no asset that ships" } },
			{ "table:TestRelic:TheCrown", { "COOK004: table:TestRelic:TheCrown names no table that ships" } },
			{ "rows type:Relic", { "`Relic` is no row type: `QueryRows` answers table rows, `Query` assets" } },
		},
		true);
	// Built in code, the query need not say that it is about rows: the call does.
	EXPECT_EQ(
		CQueryWorld::Sorted(
			world.RunRows(SAssetQuery().OfType("CatalogTest.StatRow").Where("Points", ECompare::Le, Int(4)))),
		(FNames { "More.Orc", "Stats.Orc" }));
	EXPECT_EQ(
		world.RunRows(SAssetQuery().RowsOf(SAssetId { TestGuid(41u), 0u }).Where("Points", ECompare::Eq, Int(5))),
		FNames { "Stats.Ent" })
		<< "the table by an alias";
	EXPECT_EQ(
		world.RunRows(SAssetQuery().OfType("CatalogTest.StatRow").WithId(SAssetId { TestGuid(20u), 77u })),
		FNames { "Stats.Ent" });
	EXPECT_EQ(
		world.RunRows(SAssetQuery().Scope(ERecordScope::All)),
		FNames { "QueryRows answers table rows alone: the query asks for other records too" });
	EXPECT_EQ(
		world.Run(SAssetQuery().RowsOf("Stats").Scope(ERecordScope::Assets)),
		FNames { "a table's rows are what `QueryRows` answers: `Query` answers assets and sub-assets" });
}

TEST(CatalogQueryTest, AlternativesAreOrAndMayNest)
{
	FRT_TEST_MEMORY_POOL();
	const CQueryWorld world;
	ExpectAll(
		world,
		{
			{ "Element=Fire or Element=Tower", { "Crown", "Helm", "Kite" } },
			{ "type:CatalogTest.Gear (Armor=2 or Armor=9)", { "Boots", "Hood" } },
			{
				"type:CatalogTest.Gear (Armor=2 or (Weight<3 (Vendor=acme or Vendor=žižKA)))",
				{ "Boots", "Helm", "Hood" }
			},
			{ "type:CatalogTest.Gear (Armor=2 or Armor=9) (Weight<1 or Vendor=nobody)", { "Hood" } },
			{ "(type:Shield or type:Relic bCursed=true) $Name!=Kite", { "Buckler", "Crown" } },
		});
	const auto nest = [] (uint32 Groups)
	{
		SAssetQuery query = SAssetQuery().OfType("CatalogTest.Gear").Where("Armor", ECompare::Eq, Int(2));
		for (uint32 i = 0u; i < Groups; ++i)
		{
			std::vector<SAssetQuery> alternatives;
			alternatives.push_back(std::move(query));
			query = SAssetQuery().AnyOf(std::move(alternatives));
		}
		return query;
	};
	EXPECT_EQ(world.Run(nest(MaxGroupDepth)), FNames { "Boots" });
	EXPECT_EQ(
		world.Run(nest(MaxGroupDepth + 2u)), FNames { FString::Format("groups nested deeper than {}", MaxGroupDepth) });
	EXPECT_EQ(world.Run(nest(200u)), FNames { FString::Format("groups nested deeper than {}", MaxGroupDepth) })
		<< "refused, not walked";
}

TEST(CatalogQueryTest, TheOrderIsTheKeyThenTheIdAndAbsentValuesAreLast)
{
	FRT_TEST_MEMORY_POOL();
	const CQueryWorld world;
	const auto run = [&world] (FStringView Text) { return world.Run(CQueryWorld::Parse(Text)); };
	// By id without a key, and among equals.
	const auto byId = [&world] (std::vector<uint32> Numbers)
	{
		std::sort(Numbers.begin(), Numbers.end(), [] (uint32 A, uint32 B) { return TestId(A) < TestId(B); });
		FNames names;
		for (const uint32 number : Numbers)
		{
			names.push_back(world.Names.at(TestId(number).Value));
		}
		return names;
	};
	const auto join = [] (std::initializer_list<FNames> Parts)
	{
		FNames all;
		for (const FNames& part : Parts)
		{
			all.insert(all.end(), part.begin(), part.end());
		}
		return all;
	};
	EXPECT_EQ(run("type:CatalogTest.Gear"), byId({ 1u, 2u, 3u, 4u, 5u }));
	EXPECT_EQ(
		run("type:CatalogTest.Gear order:Armor"), join({ byId({ 1u }), byId({ 2u, 4u }), byId({ 5u }), byId({ 3u }) }));
	EXPECT_EQ(
		run("type:CatalogTest.Gear order:Armor desc"),
		join({ byId({ 5u }), byId({ 2u, 4u }), byId({ 1u }), byId({ 3u }) }));
	EXPECT_EQ(run("type:CatalogTest.Gear order:Weight"), (FNames { "Hood", "Boots", "Helm", "Gloves", "Cloak" }))
		<< "NaN sorts as absent";
	EXPECT_EQ(run("type:CatalogTest.Gear order:Weight desc"), (FNames { "Gloves", "Helm", "Boots", "Hood", "Cloak" }));
	EXPECT_EQ(run("type:Relic order:Worth desc"), (FNames { "Idol", "Crown", "Shard" })) << "a computed key";
	EXPECT_EQ(run("type:CatalogTest.Gear Vendor=acme order:Vendor"), (FNames { "Helm", "Boots", "Cloak" }))
		<< "one fold: by the bytes, ACME, Acme, acme";
	EXPECT_EQ(run("type:CatalogTest.Gear Vendor=acme order:Vendor desc"), (FNames { "Cloak", "Boots", "Helm" }));
	EXPECT_EQ(run("type:Relic order:Title"), (FNames { "Idol", "Shard", "Crown" }));
	EXPECT_EQ(run("type:Relic order:Traits"), (FNames { "Crown", "Idol", "Shard" })) << "by the first value";
	EXPECT_EQ(run("type:Relic order:Element desc"), (FNames { "Crown", "Idol", "Shard" })) << "an enum by its number";
	EXPECT_EQ(run("type:Relic type:Shield order:$Type"), join({ byId({ 8u, 9u, 10u }), byId({ 6u, 7u }) }))
		<< "by the type's name";
	EXPECT_EQ(run("type:Relic type:Shield order:Power"), join({ { "Crown", "Idol" }, byId({ 6u, 7u, 10u }) }))
		<< "a type without the key comes last";
	EXPECT_EQ(run("type:CatalogTest.Gear order:$Name"), (FNames { "Boots", "Cloak", "Gloves", "Helm", "Hood" }));
	EXPECT_EQ(run("type:CatalogTest.Gear order:$Name limit:2"), (FNames { "Boots", "Cloak" }));
	EXPECT_EQ(
		world.Run(SAssetQuery().OfType("CatalogTest.Gear").OrderBy("$Name").Limit(2u, 1u)),
		(FNames { "Cloak", "Gloves" }));
	EXPECT_EQ(
		world.Run(SAssetQuery().OfType("CatalogTest.Gear").OrderBy("$Name").Limit(0u, 3u)),
		(FNames { "Helm", "Hood" }));
	EXPECT_EQ(world.Run(SAssetQuery().OfType("CatalogTest.Gear").OrderBy("$Name").Limit(5u, 9u)), FNames {});
	EXPECT_EQ(run("type:Relic order:$Nope"), FNames { "unknown column $Nope to order by" });
	EXPECT_EQ(run("type:Relic order:Nope"), FNames { "no type in scope has a tag 'Nope' to order by" });

	// Rows: the key, the table's id, the row's.
	const FString first = TestId(20u) < TestId(21u) ? "Stats" : "More";
	const FNames rows = world.RunRows(CQueryWorld::Parse("rows type:StatRow"));
	ASSERT_EQ(rows.size(), 4u);
	EXPECT_TRUE(rows.front().View().StartsWith(first)) << rows.front().CStr();
	EXPECT_EQ(
		world.RunRows(CQueryWorld::Parse("rows type:StatRow order:Points limit:3")),
		(FNames { "Stats.Orc", "More.Orc", "Stats.Ent" }));
	EXPECT_EQ(world.RunRows(CQueryWorld::Parse("table:Stats order:Ratio desc limit:1")), FNames { "Stats.Orc" });
}

// Two types may have one key, one as a whole number and one as a real. A sort needs an order in which equal keys are equal to
// the same others: past 2^53 a double cannot tell a whole number from the next one.
TEST(CatalogQueryTest, WholeNumbersAndRealsHaveOneExactOrder)
{
	using namespace query_values;
	struct SKey
	{
		uint64 Bits = 0u;
		FStringView Text;
		uint8 Class = OrderAbsent;
	};
	const auto whole = [] (int64 Value) { return SKey { static_cast<uint64>(Value), {}, OrderInt }; };
	const auto real = [] (double Value) { return SKey { std::bit_cast<uint64>(Value), {}, OrderReal }; };
	const auto compare = [] (const SKey& A, const SKey& B)
	{
		return CompareOrderKeys(A, B, true, [] (const SKey&) { return FStringView(); });
	};
	constexpr int64 Exact = int64(1) << 53u;
	constexpr double Big = static_cast<double>(Exact);
	constexpr double Infinity = std::numeric_limits<double>::infinity();
	constexpr int64 Min = (std::numeric_limits<int64>::min)();
	constexpr int64 Max = (std::numeric_limits<int64>::max)();
	// Ascending; the keys of one step are equal.
	const std::vector<std::vector<SKey>> steps {
		{ real(-Infinity) },
		{ real(-1.0e19) },
		{ whole(Min), real(-9223372036854775808.0) },
		{ whole(Min + 1) },
		{ whole(-Exact - 1) },
		{ whole(-Exact), real(-Big) },
		{ whole(-3) },
		{ real(-2.5) },
		{ whole(-2), real(-2.0) },
		{ real(-0.5) },
		{ whole(0), real(0.0), real(-0.0) },
		{ real(0.5) },
		{ whole(2), real(2.0) },
		{ real(2.5) },
		{ whole(3) },
		{ whole(Exact - 1) },
		{ whole(Exact), real(Big) },
		{ whole(Exact + 1) },
		{ whole(Exact + 2), real(Big + 2.0) },
		{ whole(Max) },
		{ real(9223372036854775808.0) },
		{ real(Infinity) }
	};
	for (size_t a = 0u; a < steps.size(); ++a)
	{
		for (size_t b = 0u; b < steps.size(); ++b)
		{
			for (const SKey& left : steps[a])
			{
				for (const SKey& right : steps[b])
				{
					EXPECT_EQ(compare(left, right), (a > b) - (a < b)) << "step " << a << " and step " << b;
				}
			}
		}
	}
}

TEST(CatalogQueryTest, OneTagIsReadAsTheRecordTypeThatDeclaresIt)
{
	FRT_TEST_MEMORY_POOL();
	const CQueryWorld world;
	const SCatalogView& view = *world.Catalog.GetView();
	SDiagnostic error;
	const auto read = [&] (uint32 Number, reflect::TypeId Type, FStringView Key)
	{
		STagValue value = Text("untouched");
		return ReadCatalogTag(view, world.Catalog, TestId(Number), Type, Key, value, error)
			? FormatColumnValue(value)
			: FString("none: ") + value.Text;
	};
	EXPECT_EQ(read(1u, world.Types.Gear, "Armor"), "2");
	EXPECT_EQ(read(4u, world.Types.Gear, "Armor"), "5") << "a helmet is a piece of gear";
	EXPECT_EQ(read(40u, world.Types.Helmet, "Element"), "1") << "through an alias";
	EXPECT_EQ(read(8u, world.Types.Relic, "Title"), "Old Crown") << "as it was written";
	EXPECT_EQ(read(8u, world.Types.Relic, "Worth"), "40") << "a computed key";
	EXPECT_EQ(read(8u, world.Types.Relic, "Traits"), "Gold") << "the first of several";
	EXPECT_EQ(error.Code, 0u);
	for (const auto& [number, type, key] : std::initializer_list<std::tuple<uint32, reflect::TypeId, FStringView>> {
		{ 1u, world.Types.Helmet, "Armor" },      // a base's record is none of the derived type's
		{ 8u, world.Types.Gear, "Armor" },        // another type
		{ 3u, world.Types.Gear, "Armor" },        // absent
		{ 30u, world.Types.Gear, "Armor" },       // it does not ship
		{ 98u, world.Types.Gear, "Armor" }        // no such asset
	})
	{
		EXPECT_EQ(read(number, type, key), "none: untouched") << number;
		EXPECT_EQ(error.Code, 0u) << number;
	}
	EXPECT_EQ(read(8u, world.Types.Relic, "Secret"), "none: untouched");
	EXPECT_EQ(error.Code, Cook004);
	EXPECT_EQ(error.Message, "`Secret` is not cooked for `CatalogTest.Relic`: add `meta::CookTag`");
	EXPECT_EQ(read(98u, world.Types.Shield, "Armor"), "none: untouched") << "whichever asset is asked for";
	EXPECT_EQ(error.Code, Cook004);
}

TEST(CatalogQueryTest, AQueryReadsTheViewAndLoadsNothing)
{
	FRT_TEST_MEMORY_POOL();
	const CQueryWorld world;
	const CNoFindCatalog catalog(world.Catalog);
	const SCatalogView& view = *world.Catalog.GetView();
	SDiagnostic error;
	std::vector<SAssetId64> ids;
	EXPECT_TRUE(RunCatalogQuery(
		view, catalog, CQueryWorld::Parse("Holder in (/Project/Helm.frt, TestRelic:TheCrown)"), ids, error))
		<< error.Message.CStr();
	EXPECT_EQ(ids, std::vector<SAssetId64> { TestId(8u) });
	EXPECT_FALSE(RunCatalogQuery(view, catalog, CQueryWorld::Parse("Holder=/Project/Hidden.frt"), ids, error))
		<< "it does not ship";
	EXPECT_TRUE(RunCatalogQuery(view, catalog, SAssetQuery().WithId(SAssetId { TestGuid(40u), 0u }), ids, error))
		<< error.Message.CStr();
	EXPECT_EQ(ids, std::vector<SAssetId64> { TestId(4u) });
	std::vector<SRowKey> rows;
	EXPECT_TRUE(RunCatalogQuery(view, catalog, CQueryWorld::Parse("table:Stats Gear=/Project/Helm.frt"), rows, error))
		<< error.Message.CStr();
	EXPECT_EQ(rows, (std::vector<SRowKey> { { TestId(20u), MakeRowId("Elf") } }));
	STagValue value;
	EXPECT_TRUE(ReadCatalogTag(view, catalog, TestId(4u), world.Types.Gear, "Armor", value, error))
		<< error.Message.CStr();
	EXPECT_EQ(value.AsInt64(), 5);
}
