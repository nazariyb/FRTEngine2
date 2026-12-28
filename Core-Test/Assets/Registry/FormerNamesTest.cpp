// The former names of primary assets (Assets/Registry/RegistryTables.h SFormerNameTable and ResolvePrimaryName, §10.2):
// Alias:Name still finds an asset by a name it had, from its meta's FormerNames or from the id ledger. Invariants:
// - a live name beats every former one; else the one asset whose meta says that it had it; a name two metas claim finds nothing;
//   one step, no chain; names compare under the portable fold, and one equal to the asset's current name claims nothing;
// - who wins is decided over the whole registry, whatever the cook rule of the claimants;
// - a use through a former name is a redirect (REF006), in FindPrimary, in a text reference and in a row reference; a former
//   name that finds nothing or another asset is NAME003 at each asset that lists it;
// - any sequence of commits ends where one commit of the result ends, and so do a snapshot, a journal and an image;
// - the ledger's names count where no meta has the name, while the asset has that alias, and Safety.IdLedger's gap check asks for
//   them;
// - validate says, as information, which former name no reference in the data uses.
#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <optional>
#include <random>
#include <vector>

#include "../Manager/ManagerTestTypes.h"
#include "../Rules/RulesTestUtils.h"
#include "../Snapshot/SnapshotTestUtils.h"
#include "AssetRegistryTestAccess.h"
#include "TestCommon.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/Meta/IdLedger.h"
#include "Assets/Meta/Validation.h"
#include "Assets/PrimaryAssetId.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Jobs/WorkerPool.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::snapshot_test;
using frt::test::manager::CManagerTestTypes;


// Three versions of one type that differ in their primary alias alone, the last with none.
namespace frt::test::former_names
{
template <uint32 Version>
struct TNamed
{
	int32 Value = 1;
};
}


FRT_DECLARE_TYPE(frt::test::former_names::TNamed<1u>, "FormerNamesTest.Named");
FRT_DECLARE_TYPE(frt::test::former_names::TNamed<2u>, "FormerNamesTest.Named");
FRT_DECLARE_TYPE(frt::test::former_names::TNamed<3u>, "FormerNamesTest.Named");

FRT_REFLECT_STRUCT(frt::test::former_names::TNamed<1u>, meta::Primary("AliasOne"))
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::former_names::TNamed<2u>, meta::Primary("AliasTwo"))
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::former_names::TNamed<3u>, meta::DataAsset)
	FRT_FIELD(Value)
FRT_REFLECT_END()


namespace
{
constexpr FStringView WeaponAlias = "TestWeapon";

SRecordUpsert MakeNamed (
	FStringView Path,
	reflect::TypeId Type,
	std::vector<FString> FormerNames = {},
	FStringView GuidLabel = {})
{
	SRecordUpsert record = MakeRecord(Path, Type, "Document");
	record.Guid = MakeTestGuid(GuidLabel.IsEmpty() ? Path : GuidLabel);
	record.FormerNames = std::move(FormerNames);
	return record;
}

void Add (SRegistryDelta& Delta, SRecordUpsert Record)
{
	Delta.FileUpserts.push_back(MakeFile(Record.FileMountPath));
	Delta.RecordUpserts.push_back(std::move(Record));
}

SEdgeDecl MakeNameEdge (FStringView Text, FStringView Field)
{
	SEdgeDecl edge;
	edge.TargetName = FString(Text);
	edge.Flags = EDepFlags::Declared;
	edge.FieldPath = FString(Field);
	return edge;
}

FString PathOf (const CRegistryView& View, std::optional<SRecordId> Record)
{
	SAssetData data;
	return Record.has_value() && View.GetRecord(*Record, data) ? data.MountPath : FString("nothing");
}

// What Alias:Name finds, "former" added when through a former name (FindPrimary's notice says so too).
FString Named (const CRegistryView& View, FStringView Name, FStringView Alias = WeaponAlias)
{
	SDiagnostic notice;
	const std::optional<SRecordId> record = View.FindPrimary(Alias, Name, &notice);
	EXPECT_EQ(record, View.FindPrimary(Alias, Name));
	const SPrimaryNameMatch match = ResolvePrimaryName(GetTables(View), Alias, Name);
	EXPECT_EQ(match.bFormer, notice.Code == Ref006) << FString(Name).CStr();
	return match.bFormer ? FString::Format("{} former", PathOf(View, record)) : PathOf(View, record);
}

std::vector<FString> Name003At (const CRegistryView& View, FStringView Path)
{
	std::vector<FString> messages;
	for (const SDiagnostic& diagnostic : GetDiagnostics(View, FindRecord(View, Path), Name003))
	{
		EXPECT_EQ(diagnostic.Severity, ESeverity::Warning);
		messages.push_back(diagnostic.Message);
	}
	return messages;
}


struct SNamesFixture
{
	CManagerTestTypes Types;
	CRegistryStore Store;

	SNamesFixture () { Store.Commit(MakeMountsDelta()); }

	void Put (
		FStringView Path,
		std::vector<FString> FormerNames = {},
		FStringView GuidLabel = {},
		ECookRule Rule = ECookRule::Auto)
	{
		SRegistryDelta delta;
		SRecordUpsert record = MakeNamed(Path, Types.Weapon, std::move(FormerNames), GuidLabel);
		record.CookRule = Rule;
		Add(delta, std::move(record));
		Store.Commit(std::move(delta));
	}

	void Remove (FStringView Path)
	{
		SRegistryDelta delta;
		delta.FileRemoves = { FString(Path) };
		Store.Commit(std::move(delta));
	}

	[[nodiscard]] const CRegistryView& View () const { return Store.Live(); }
};
}


// ---------------- Who wins ----------------

TEST(FormerNamesTest, AFormerNameFindsItsAssetUntilALiveOneHasTheName)
{
	FRT_TEST_MEMORY_POOL();
	SNamesFixture names;
	ASSERT_TRUE(names.Types.IsRegistered());
	names.Put("/Project/W/Carbine.frt", { "Rifle", "Musket" });
	EXPECT_EQ(Named(names.View(), "Carbine"), "/Project/W/Carbine.frt");
	EXPECT_EQ(Named(names.View(), "Rifle"), "/Project/W/Carbine.frt former");
	EXPECT_EQ(Named(names.View(), "mUSKET"), "/Project/W/Carbine.frt former") << "names compare under the fold";
	EXPECT_EQ(Named(names.View(), "Rifle", "TestCharacter"), "nothing") << "a former name is one of its asset's alias";
	EXPECT_EQ(Named(names.View(), "Rifle", "testweapon"), "/Project/W/Carbine.frt former");
	EXPECT_TRUE(Name003At(names.View(), "/Project/W/Carbine.frt").empty());

	// A new asset takes the name: it is found, and the one that had it before says so.
	names.Put("/Project/W/Rifle.frt");
	EXPECT_EQ(Named(names.View(), "Rifle"), "/Project/W/Rifle.frt") << "a live name beats a former one";
	EXPECT_EQ(Named(names.View(), "Musket"), "/Project/W/Carbine.frt former");
	const std::vector<FString> hidden = Name003At(names.View(), "/Project/W/Carbine.frt");
	ASSERT_EQ(hidden.size(), 1u);
	EXPECT_TRUE(hidden[0].Contains("/Project/W/Rifle.frt")) << hidden[0].CStr();
	EXPECT_TRUE(Name003At(names.View(), "/Project/W/Rifle.frt").empty()) << "the live asset has nothing to change";

	// Deleted, and created again.
	names.Remove("/Project/W/Rifle.frt");
	EXPECT_EQ(Named(names.View(), "Rifle"), "/Project/W/Carbine.frt former");
	EXPECT_TRUE(Name003At(names.View(), "/Project/W/Carbine.frt").empty());
	names.Put("/Project/W/Rifle.frt");
	EXPECT_EQ(Named(names.View(), "Rifle"), "/Project/W/Rifle.frt");
	names.Remove("/Project/W/Carbine.frt");
	names.Remove("/Project/W/Rifle.frt");
	EXPECT_EQ(Named(names.View(), "Rifle"), "nothing");
	EXPECT_EQ(Named(names.View(), "Musket"), "nothing");
	names.Put("/Project/W/Carbine.frt", { "Rifle" });
	EXPECT_EQ(Named(names.View(), "Rifle"), "/Project/W/Carbine.frt former");
	EXPECT_EQ(Named(names.View(), "Musket"), "nothing") << "the meta lists it no more";
}

TEST(FormerNamesTest, ANameTwoAssetsClaimFindsNothingAndIsName003OnBoth)
{
	FRT_TEST_MEMORY_POOL();
	SNamesFixture names;
	ASSERT_TRUE(names.Types.IsRegistered());
	names.Put("/Project/W/Carbine.frt", { "Rifle" });
	names.Put("/Project/W/Sniper.frt", { "RIFLE" });
	EXPECT_EQ(Named(names.View(), "Rifle"), "nothing");
	const std::vector<FString> carbine = Name003At(names.View(), "/Project/W/Carbine.frt");
	const std::vector<FString> sniper = Name003At(names.View(), "/Project/W/Sniper.frt");
	ASSERT_EQ(carbine.size(), 1u);
	ASSERT_EQ(sniper.size(), 1u);
	EXPECT_TRUE(carbine[0].Contains("/Project/W/Sniper.frt") && !carbine[0].Contains("/Project/W/Carbine.frt"))
		<< carbine[0].CStr();
	EXPECT_TRUE(sniper[0].Contains("/Project/W/Carbine.frt")) << sniper[0].CStr();

	// A live asset of the name settles it for both; it goes, and one of them drops the name.
	names.Put("/Project/W/Rifle.frt");
	EXPECT_EQ(Named(names.View(), "Rifle"), "/Project/W/Rifle.frt");
	EXPECT_EQ(Name003At(names.View(), "/Project/W/Sniper.frt").size(), 1u);
	names.Remove("/Project/W/Rifle.frt");
	EXPECT_EQ(Named(names.View(), "Rifle"), "nothing");
	names.Put("/Project/W/Sniper.frt");
	EXPECT_EQ(Named(names.View(), "Rifle"), "/Project/W/Carbine.frt former");
	EXPECT_TRUE(Name003At(names.View(), "/Project/W/Carbine.frt").empty());
	EXPECT_TRUE(Name003At(names.View(), "/Project/W/Sniper.frt").empty());

	// Two live assets of one name (NAME001) hide the claim as one does: a duplicate finds nothing, not the former asset.
	names.Put("/Project/A/Rifle.frt");
	names.Put("/Project/B/Rifle.frt");
	EXPECT_EQ(Named(names.View(), "Rifle"), "nothing");
	EXPECT_EQ(Name003At(names.View(), "/Project/W/Carbine.frt").size(), 1u);
}

TEST(FormerNamesTest, AFormerNameIsOneStepAndOneEqualToTheCurrentNameIsNone)
{
	FRT_TEST_MEMORY_POOL();
	SNamesFixture names;
	ASSERT_TRUE(names.Types.IsRegistered());
	// A was renamed B, then a new asset got the name A... and B's asset was renamed C: "A" is X's former name, "B" is Y's.
	names.Put("/Project/W/B.frt", { "A" }, "x");
	names.Put("/Project/W/C.frt", { "B" }, "y");
	EXPECT_EQ(Named(names.View(), "A"), "/Project/W/B.frt former");
	EXPECT_EQ(Named(names.View(), "B"), "/Project/W/B.frt") << "live, so C's claim is hidden";
	names.Remove("/Project/W/B.frt");
	EXPECT_EQ(Named(names.View(), "A"), "nothing") << "no chain: that C had the name B says nothing about A";
	EXPECT_EQ(Named(names.View(), "B"), "/Project/W/C.frt former");

	names.Put("/Project/W/Rifle.frt", { "rifle", "RIFLE", "Old", "old" });
	EXPECT_EQ(Named(names.View(), "RIFLE"), "/Project/W/Rifle.frt")
		<< "its current name, in whatever case the meta lists it";
	EXPECT_TRUE(Name003At(names.View(), "/Project/W/Rifle.frt").empty());
	std::vector<FString> former;
	names.View().ForEachFormerName(
		FindRecord(names.View(), "/Project/W/Rifle.frt"),
		[&] (FStringView Name, EFormerNameSource Source, bool bResolves)
	{
		former.push_back(FString::Format("{} {} {}", Name, Source == EFormerNameSource::Meta, bResolves));
	});
	EXPECT_EQ(former, std::vector<FString> { "Old true true" });
	EXPECT_EQ(
		GetStoredFormerNames(names.View(), FindRecord(names.View(), "/Project/W/Rifle.frt")),
		(std::vector<FString> { "rifle", "Old" }))
		<< "the current name stays listed (it may change back), each name once";
}

TEST(FormerNamesTest, WhoWinsDoesNotAskWhatShips)
{
	FRT_TEST_MEMORY_POOL();
	SNamesFixture names;
	ASSERT_TRUE(names.Types.IsRegistered());
	for (const ECookRule rule : { ECookRule::Never, ECookRule::EditorOnly })
	{
		SCOPED_TRACE(static_cast<int>(rule));
		names.Put("/Project/W/Carbine.frt", { "Rifle" });
		names.Put("/Project/W/Rifle.frt", {}, {}, rule);
		EXPECT_EQ(Named(names.View(), "Rifle"), "/Project/W/Rifle.frt")
			<< "a live asset that does not ship still has its name";
		names.Remove("/Project/W/Rifle.frt");
		names.Put("/Project/W/Carbine.frt", { "Rifle" }, {}, rule);
		EXPECT_EQ(Named(names.View(), "Rifle"), "/Project/W/Carbine.frt former");
		names.Put("/Project/W/Sniper.frt", { "Rifle" });
		EXPECT_EQ(Named(names.View(), "Rifle"), "nothing") << "a claimant that does not ship still claims";
		names.Remove("/Project/W/Sniper.frt");
	}
}

// ---------------- References ----------------

TEST(FormerNamesTest, ATextReferenceThroughAFormerNameResolvesAsARedirectAndFollowsTheNamesOwner)
{
	FRT_TEST_MEMORY_POOL();
	SNamesFixture names;
	ASSERT_TRUE(names.Types.IsRegistered());
	SRegistryDelta delta;
	SRecordUpsert shop = MakeNamed("/Project/Shop.frt", names.Types.Character);
	shop.Edges = { MakeNameEdge("TestWeapon:Rifle", "Sidearm"), MakeNameEdge("DataTable:Bullets#9mm", "Ammo") };
	Add(delta, std::move(shop));
	SRecordUpsert table = MakeNamed("/Project/Data/Ammo.frt", reflect::core_types::Get().DataTable, { "Bullets" });
	table.RowType = names.Types.AmmoRow;
	table.SubEntries = { SSubEntryDecl { "9mm", MakeRowId("9mm"), names.Types.AmmoRow, ERecordFlags::None, {} } };
	Add(delta, std::move(table));
	names.Store.Commit(std::move(delta));
	const auto resolved = [&]
	{
		std::vector<FString> targets;
		for (const SDependencyView& edge : GetDependencies(names.View(), FindRecord(names.View(), "/Project/Shop.frt")))
		{
			targets.push_back(FString::Format(
				"{} {}{}", edge.FieldPath,
				PathOf(names.View(), edge.To.IsValid() ? std::optional(edge.To) : std::nullopt),
				edge.bRedirected ? " redirected" : ""));
		}
		std::sort(targets.begin(), targets.end());
		return targets;
	};
	const auto notices = [&]
	{
		return GetDiagnostics(names.View(), FindRecord(names.View(), "/Project/Shop.frt"), Ref006).size();
	};
	EXPECT_EQ(resolved(), (std::vector<FString> { "Ammo /Project/Data/Ammo.frt#9mm redirected", "Sidearm nothing" }));
	EXPECT_EQ(notices(), 1u);

	names.Put("/Project/W/Carbine.frt", { "Rifle" });
	EXPECT_EQ(resolved()[1], "Sidearm /Project/W/Carbine.frt redirected");
	EXPECT_EQ(notices(), 2u);
	names.Put("/Project/W/Rifle.frt");
	EXPECT_EQ(resolved()[1], "Sidearm /Project/W/Rifle.frt");
	EXPECT_EQ(notices(), 1u);
	names.Remove("/Project/W/Rifle.frt");
	EXPECT_EQ(resolved()[1], "Sidearm /Project/W/Carbine.frt redirected");
	names.Put("/Project/W/Carbine.frt");
	EXPECT_EQ(resolved()[1], "Sidearm nothing") << "the meta lists the name no more";
	EXPECT_EQ(
		PathOf(names.View(), names.View().FindPrimaryText("DataTable:Bullets#9mm")), "/Project/Data/Ammo.frt#9mm");
}

TEST(FormerNamesTest, TheNoticeOfAFormerNameFollowsTheNameThatItsAssetHasNow)
{
	// Its importer gives the asset another name at the same path, with the same former name in its meta.
	FRT_TEST_MEMORY_POOL();
	SNamesFixture names;
	ASSERT_TRUE(names.Types.IsRegistered());
	SRegistryDelta first;
	SRecordUpsert shop = MakeNamed("/Project/Shop.frt", names.Types.Character);
	shop.Edges = { MakeNameEdge("TestWeapon:Rifle", "Sidearm") };
	Add(first, std::move(shop));
	names.Store.Commit(std::move(first));
	for (const FStringView name : { FStringView("Carbine"), FStringView("Musket"), FStringView("Carbine") })
	{
		SRegistryDelta delta;
		SRecordUpsert weapon = MakeNamed("/Project/W/Long.frt", names.Types.Weapon, { "Rifle" });
		weapon.PrimaryName = FString(name);
		Add(delta, std::move(weapon));
		names.Store.Commit(std::move(delta));
		const std::vector<SDiagnostic> notices =
			GetDiagnostics(names.View(), FindRecord(names.View(), "/Project/Shop.frt"), Ref006);
		ASSERT_EQ(notices.size(), 1u);
		EXPECT_TRUE(notices[0].Message.View().Contains(FString::Format("'TestWeapon:{}'", name)))
			<< notices[0].Message.CStr();
	}
}

// ---------------- Any order, any storage ----------------


namespace
{
// Alias:Name for every name of Names, as ResolvePrimaryName decides it, then the records' problems and the whole dump.
FString DescribeNames (const CRegistryView& View, std::span<const FString> Names)
{
	FString text;
	for (const FStringView alias : { FStringView("TestWeapon"), FStringView("TestCharacter") })
	{
		for (const FString& name : Names)
		{
			const SPrimaryNameMatch match = ResolvePrimaryName(GetTables(View), alias, name);
			text.AppendFormat(
				"{}:{} -> {} live {} former {} {} {}\n", alias, name,
				match.Row != InvalidRow
					? PathOf(View, SRecordId { match.Row, static_cast<uint32>(View.GetRevision()) })
					: FString("nothing"),
				match.LiveCount, match.FormerCount, match.bFormer,
				match.bFormer && match.Source == EFormerNameSource::Ledger);
		}
	}
	return text + Dump(View);
}

// A dump without what only a history has: the folders that removed files left behind, and the StaleTags of a record whose
// validators read a record that changed since (its folder's next pass analyzes it).
FString WithoutHistory (const FString& Text)
{
	FString kept;
	FStringView rest = Text.View();
	while (!rest.IsEmpty())
	{
		const uint32 end = rest.Find('\n');
		const FStringView line = end == FStringView::NotFound ? rest : rest.Left(end + 1u);
		if (!line.StartsWith("  folder "))
		{
			kept += FString(line).Replace("HasProblems|StaleTags", "HasProblems").Replace("flags=StaleTags", "flags=-");
		}
		rest = rest.RightChop(line.Len());
	}
	return kept;
}
}


TEST(FormerNamesTest, AnySequenceOfEditsEndsWhereOneCommitOfTheResultEnds)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	const std::vector<FString> pool {
		"Rifle", "rifle", "Carbine", "Musket", "MUSKET", "Sniper", "Гвинтівка", "ГВИНТІВКА", "Pistol"
	};
	struct SSlot
	{
		bool bExists = false;
		bool bWeapon = true;
		bool bStored = false;   // the producer stores the name; else the file's stem is it
		uint32 Name = 0u;
		std::vector<FString> Former;
		std::vector<FString> References;
		std::vector<uint32> TookOver;   // slots whose asset this one's meta says it was
	};
	std::vector<SSlot> slots(14u);
	std::vector<SIdLedgerName> ledger;
	std::vector<SIdLedgerAlias> ledgerAliases;
	std::mt19937 random(20261223u);
	const auto below = [&] (uint32 Count) { return static_cast<uint32>(random() % Count); };
	const auto pathOf = [&] (uint32 Slot)
	{
		return FString::Format(
			"/Project/S{}/{}.frt", Slot, slots[Slot].bStored ? FString("Stored") : pool[slots[Slot].Name]);
	};
	const auto idOf = [] (uint32 Slot)
	{
		return SAssetId { MakeTestGuid(FString::Format("slot {}", Slot).View()), 0u };
	};
	const auto makeRecord = [&] (uint32 Slot)
	{
		const SSlot& slot = slots[Slot];
		SRecordUpsert record = MakeNamed(
			pathOf(Slot), slot.bWeapon ? types.Weapon : types.Character, slot.Former,
			FString::Format("slot {}", Slot).View());
		record.PrimaryName = slot.bStored ? pool[slot.Name] : FString();
		for (const uint32 other : slot.TookOver)
		{
			record.Aliases.push_back(idOf(other));
		}
		for (const FString& reference : slot.References)
		{
			record.Edges.push_back(MakeNameEdge(reference, FString::Format("Refs[{}]", record.Edges.size())));
		}
		return record;
	};
	CRegistryStore store;
	store.Commit(MakeMountsDelta());
	for (uint32 step = 1u; step <= 500u; ++step)
	{
		SRegistryDelta delta;
		for (uint32 edits = 1u + below(3u); edits != 0u; --edits)
		{
			const uint32 index = below(static_cast<uint32>(slots.size()));
			SSlot& slot = slots[index];
			const FString before = pathOf(index);
			const bool bExisted = slot.bExists;
			slot.bExists = below(5u) != 0u;
			slot.bWeapon = below(4u) != 0u;
			slot.bStored = below(4u) == 0u;
			slot.Name = below(static_cast<uint32>(pool.size()));
			slot.Former.clear();
			for (uint32 i = below(3u); i != 0u; --i)
			{
				slot.Former.push_back(pool[below(static_cast<uint32>(pool.size()))]);
			}
			slot.TookOver.clear();
			if (const uint32 other = below(static_cast<uint32>(slots.size())); other != index && below(3u) == 0u)
			{
				slot.TookOver.push_back(other);
			}
			slot.References.clear();
			if (below(3u) == 0u)
			{
				slot.References.push_back(
					FString::Format("TestWeapon:{}", pool[below(static_cast<uint32>(pool.size()))]));
			}
			if (bExisted && (!slot.bExists || pathOf(index) != before))
			{
				std::erase_if(
					delta.RecordUpserts, [&] (const SRecordUpsert& Record) { return Record.FileMountPath == before; });
				std::erase_if(delta.FileUpserts, [&] (const SFileUpsert& File) { return File.MountPath == before; });
				delta.FileRemoves.push_back(before);
			}
			if (slot.bExists)
			{
				const FString path = pathOf(index);
				std::erase_if(
					delta.RecordUpserts, [&] (const SRecordUpsert& Record) { return Record.FileMountPath == path; });
				std::erase_if(delta.FileUpserts, [&] (const SFileUpsert& File) { return File.MountPath == path; });
				Add(delta, makeRecord(index));
			}
		}
		if (below(20u) == 0u)
		{
			ledger.clear();
			for (uint32 i = below(4u); i != 0u; --i)
			{
				ledger.push_back(SIdLedgerName {
					below(4u) != 0u ? "TestWeapon" : "TestCharacter", pool[below(static_cast<uint32>(pool.size()))],
					MakeTestGuid(FString::Format("slot {}", below(static_cast<uint32>(slots.size()))).View())
				});
			}
			ledgerAliases.clear();
			for (uint32 i = below(6u); i != 0u; --i)
			{
				ledgerAliases.push_back(SIdLedgerAlias {
					idOf(below(static_cast<uint32>(slots.size()))), idOf(below(static_cast<uint32>(slots.size())))
				});
			}
			delta.IdLedgers.push_back(SIdLedgerSet { "Project", ledgerAliases, ledger });
		}
		store.Commit(std::move(delta));
		if (below(40u) == 0u)
		{
			store.CompactTables();
		}
		if (step % 20u != 0u)
		{
			continue;
		}
		SCOPED_TRACE(step);
		SRegistryDelta whole = MakeMountsDelta();
		std::vector<uint32> order;
		for (uint32 i = 0u; i < slots.size(); ++i)
		{
			if (slots[i].bExists)
			{
				order.push_back(i);
			}
		}
		std::shuffle(order.begin(), order.end(), random);
		for (const uint32 index : order)
		{
			Add(whole, makeRecord(index));
		}
		whole.IdLedgers.push_back(SIdLedgerSet { "Project", ledgerAliases, ledger });
		CRegistryStore fresh;
		fresh.Commit(std::move(whole));
		ASSERT_EQ(WithoutHistory(DescribeNames(store.Live(), pool)), WithoutHistory(DescribeNames(fresh.Live(), pool)));

		// The same from an image: the ledger is not in it (its file is read again).
		CRegistryStore adopted;
		adopted.AdoptImage(store.Live().ExportImage({}), 1u);
		SRegistryDelta again;
		again.IdLedgers.push_back(SIdLedgerSet { "Project", ledgerAliases, ledger });
		adopted.Commit(std::move(again));
		ASSERT_EQ(DescribeNames(adopted.Live(), pool), DescribeNames(store.Live(), pool));
	}
}

// A module reload that changes a type's primary alias and nothing else changes no schema, so no record is gathered again
// for it: the records' names, current and former, are filed under the alias the type has now, what named them by the new
// one resolves, and the old one finds nothing. A type that is primary no more leaves the directory, and comes back to it.
TEST(FormerNamesTest, AReloadThatChangesATypesAliasAloneFilesItsRecordsUnderTheNewOne)
{
	FRT_TEST_MEMORY_POOL();
	using frt::test::former_names::TNamed;
	std::optional<test::CScopedTestTypes> types;
	types.emplace(std::initializer_list<const reflect::STypeDesc*> { test::TypeDescOf<TNamed<1u>>() });
	ASSERT_TRUE(types->IsRegistered());
	const reflect::TypeId type = test::CScopedTestTypes::Find<TNamed<1u>>();
	CRegistryStore store;
	store.Commit(MakeMountsDelta());
	SRegistryDelta delta;
	Add(delta, MakeNamed("/Project/K/Blade.frt", type, { "Knife" }));
	Add(delta, MakeRecord("/Project/K/Uses.frt", reflect::core_types::Get().Unknown, "Document"));
	delta.RecordUpserts.back().Edges = { MakeNameEdge("AliasTwo:Knife", "Edge") };
	store.Commit(std::move(delta));
	const auto usesTarget = [&]
	{
		const std::vector<SDependencyView> edges =
			GetDependencies(store.Live(), FindRecord(store.Live(), "/Project/K/Uses.frt"));
		return edges.size() == 1u
			? PathOf(store.Live(), edges[0].To.IsValid() ? std::optional<SRecordId>(edges[0].To) : std::nullopt)
			: FString("?");
	};
	EXPECT_EQ(Named(store.Live(), "Blade", "AliasOne"), "/Project/K/Blade.frt");
	EXPECT_EQ(Named(store.Live(), "Knife", "AliasOne"), "/Project/K/Blade.frt former");
	EXPECT_EQ(usesTarget(), "nothing");

	const auto reload = [&] (const reflect::STypeDesc* Desc)
	{
		types.emplace(std::initializer_list<const reflect::STypeDesc*> { Desc });
		EXPECT_EQ(reflect::CTypeRegistry::Get().Find("FormerNamesTest.Named").Type, type);
		const SStoreTypeRefresh refresh = store.RefreshTypeTables({});   // what OnModuleLoaded calls when no schema changed
		EXPECT_TRUE(refresh.Dropped.empty() && refresh.StaleFiles.empty()) << "nothing is gathered again";
	};
	reload(test::TypeDescOf<TNamed<2u>>());
	EXPECT_EQ(Named(store.Live(), "Blade", "AliasTwo"), "/Project/K/Blade.frt");
	EXPECT_EQ(Named(store.Live(), "Knife", "AliasTwo"), "/Project/K/Blade.frt former");
	EXPECT_EQ(Named(store.Live(), "Blade", "AliasOne"), "nothing");
	EXPECT_EQ(Named(store.Live(), "Knife", "AliasOne"), "nothing");
	EXPECT_EQ(usesTarget(), "/Project/K/Blade.frt");
	const uint64 revision = store.GetRevision();
	reload(test::TypeDescOf<TNamed<2u>>());
	EXPECT_EQ(store.GetRevision(), revision) << "the same alias: no revision";

	reload(test::TypeDescOf<TNamed<3u>>());
	EXPECT_EQ(Named(store.Live(), "Blade", "AliasTwo"), "nothing") << "primary no more";
	EXPECT_EQ(usesTarget(), "nothing");
	reload(test::TypeDescOf<TNamed<1u>>());
	EXPECT_EQ(Named(store.Live(), "Blade", "AliasOne"), "/Project/K/Blade.frt");
	EXPECT_EQ(Named(store.Live(), "Knife", "AliasOne"), "/Project/K/Blade.frt former");
}

TEST_F(SnapshotTest, FormerNamesSurviveASnapshotAJournalAndAnImage)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	SRegistryDelta content = MakeMountsDelta();
	Add(content, MakeNamed("/Project/W/Carbine.frt", types.Weapon, { "Rifle", "Гвинтівка" }));
	Add(content, MakeNamed("/Project/W/Sniper.frt", types.Weapon, { "Musket", "Rifle" }));
	Add(content, MakeNamed("/Project/W/Plain.frt", types.Weapon));
	const std::vector<FString> names { "Carbine", "Rifle", "Musket", "гвинтівка", "Plain" };
	CRegistryStore store;
	store.Commit(SRegistryDelta(content));
	const FString expected = DescribeNames(store.Live(), names);
	EXPECT_TRUE(expected.Contains("TestWeapon:Musket -> /Project/W/Sniper.frt live 0 former 1 true false\n"))
		<< expected.CStr();
	EXPECT_TRUE(expected.Contains("TestWeapon:Rifle -> nothing live 0 former 2 false false\n")) << expected.CStr();
	EXPECT_TRUE(expected.Contains("    formername Musket\n")) << expected.CStr();

	std::vector<uint8> bytes;
	EncodeRegistryDelta(content, bytes);
	std::optional<SRegistryDelta> decoded = DecodeRegistryDelta(bytes);
	ASSERT_TRUE(decoded.has_value());
	CRegistryStore replayed;
	replayed.Commit(std::move(*decoded));
	EXPECT_EQ(DescribeNames(replayed.Live(), names), expected) << "the journal";

	const std::filesystem::path path = Dir / "AssetRegistry.snapshot";
	const SGuid projectId = SGuid::NewRandom();
	ASSERT_TRUE(WriteSnapshot(store.Live(), {}, path, projectId, 0u));
	const SSnapshotSource sources[] = { SSnapshotSource { path, projectId } };
	CRegistryStore loaded;
	ASSERT_TRUE(LoadSnapshots(loaded, sources).AnyLoaded());
	EXPECT_EQ(DescribeNames(loaded.Live(), names), expected) << "the snapshot";

	CRegistryStore byDelta;
	byDelta.Commit(MakeMountsDelta());
	byDelta.AdoptImage(store.Live().ExportImage({}), 3u);
	ASSERT_TRUE(byDelta.GetLastCommitStats().bReplayedImage);
	EXPECT_EQ(DescribeNames(byDelta.Live(), names), expected) << "a replayed image";
}

// ---------------- The id ledger ----------------

TEST(FormerNamesTest, ALedgersNameCountsWhereNoMetaHasItWhileItsAssetHasTheAliasAndIsAskedForByTheGapCheck)
{
	FRT_TEST_MEMORY_POOL();
	SNamesFixture names;
	ASSERT_TRUE(names.Types.IsRegistered());
	names.Put("/Project/W/Carbine.frt", { "Rifle" }, "carbine");
	const auto setLedger = [&] (std::vector<SIdLedgerName> Names)
	{
		SRegistryDelta delta;
		delta.IdLedgers.push_back(SIdLedgerSet { "Project", {}, std::move(Names) });
		names.Store.Commit(std::move(delta));
	};
	setLedger({
		SIdLedgerName { "TestWeapon", "Musket", MakeTestGuid("carbine") },
		SIdLedgerName { "TestWeapon", "Rifle", MakeTestGuid("carbine") },
		SIdLedgerName { "TestCharacter", "Hero", MakeTestGuid("carbine") }
	});
	EXPECT_EQ(Named(names.View(), "Musket"), "/Project/W/Carbine.frt former")
		<< "the meta pruned it, the ledger keeps it";
	EXPECT_EQ(Named(names.View(), "Rifle"), "/Project/W/Carbine.frt former") << "in both: one claim";
	EXPECT_EQ(Named(names.View(), "Hero", "TestCharacter"), "nothing") << "the asset has another alias now";

	// Another asset's meta claims the name the ledger keeps for the carbine: what a meta says now wins over the history.
	names.Put("/Project/W/Sniper.frt", { "Musket" });
	EXPECT_EQ(Named(names.View(), "Musket"), "/Project/W/Sniper.frt former");
	EXPECT_TRUE(Name003At(names.View(), "/Project/W/Sniper.frt").empty());
	EXPECT_TRUE(Name003At(names.View(), "/Project/W/Carbine.frt").empty());
	setLedger({});
	EXPECT_EQ(Named(names.View(), "Musket"), "/Project/W/Sniper.frt former") << "Safety.IdLedger off: the metas alone";
	EXPECT_TRUE(Name003At(names.View(), "/Project/W/Sniper.frt").empty());

	// What a ledger must hold: each former name that finds its asset now. The entries come back as the store takes them.
	const MountId mounts[] = { ProjectMountId };
	const std::vector<SIdLedgerEntry> live = CollectLiveRedirects(names.View(), mounts);
	std::vector<FString> retired;
	for (const SIdLedgerEntry& entry : live)
	{
		EXPECT_EQ(entry.Kind, EIdLedgerKind::FormerName);
		retired.push_back(FormatLedgerRetired(entry));
	}
	EXPECT_EQ(retired, (std::vector<FString> { "TestWeapon:Musket", "TestWeapon:Rifle" }));
	SIdLedger file;
	const std::optional<SDiagnostic> gap = FindIdLedgerGap(names.View(), mounts, file, "/Project", false);
	ASSERT_TRUE(gap.has_value());
	EXPECT_EQ(gap->Code, Meta010);
	EXPECT_TRUE(gap->Message.Contains("lacks 2 of the live aliases, row pins and former names")) << gap->Message.CStr();
	file.Entries = live;
	EXPECT_FALSE(FindIdLedgerGap(names.View(), mounts, file, "/Project", false).has_value());
	EXPECT_EQ(GetLedgerNames(file).size(), 2u);
	setLedger(GetLedgerNames(file));
	SRegistryDelta delta;
	SRecordUpsert shop = MakeNamed("/Project/Shop.frt", names.Types.Character);
	shop.Edges = { MakeNameEdge("TestWeapon:Rifle", "Sidearm") };
	Add(delta, std::move(shop));
	names.Store.Commit(std::move(delta));
	const auto expectNotice = [&] (FStringView Cause)
	{
		const std::vector<SDiagnostic> notices =
			GetDiagnostics(names.View(), FindRecord(names.View(), "/Project/Shop.frt"), Ref006);
		ASSERT_EQ(notices.size(), 1u);
		EXPECT_EQ(
			notices[0].Message,
			FString::Format(
				"reference 'TestWeapon:Rifle' resolves to '/Project/W/Carbine.frt' through a former name of "
				"'TestWeapon:Carbine' ({})",
				Cause));
	};
	expectNotice("its meta's FormerNames");
	names.Put("/Project/W/Carbine.frt", {}, "carbine");
	EXPECT_EQ(Named(names.View(), "Rifle"), "/Project/W/Carbine.frt former");
	// The same asset by the same name, which only the ledger holds now. Seen failing with only targets that resolve anew looked at.
	expectNotice("the id ledger");
}

// Each state is reached by one commit, and compared with a store that takes all of it at once.
TEST(FormerNamesTest, TheMetasAreAskedForANameBeforeTheLedgerAsTheirClaimsComeAndGo)
{
	FRT_TEST_MEMORY_POOL();
	SNamesFixture names;
	ASSERT_TRUE(names.Types.IsRegistered());
	std::map<FString, std::vector<FString>> metas;
	const auto addLedger = [] (SRegistryDelta& Delta)
	{
		Delta.IdLedgers.push_back(SIdLedgerSet {
			"Project", {},
			{
				SIdLedgerName { "TestWeapon", "Musket", MakeTestGuid("/Project/W/Carbine.frt") },
				SIdLedgerName { "TestWeapon", "Flintlock", MakeTestGuid("/Project/W/Carbine.frt") },
				SIdLedgerName { "TestWeapon", "Flintlock", MakeTestGuid("/Project/W/Sniper.frt") }
			}
		});
	};
	const auto addShop = [&] (SRegistryDelta& Delta)
	{
		SRecordUpsert shop = MakeNamed("/Project/Shop.frt", names.Types.Character);
		shop.Edges = { MakeNameEdge("TestWeapon:Musket", "Sidearm") };
		Add(Delta, std::move(shop));
	};
	const auto add = [&] (SRegistryDelta& Delta, const FString& Path)
	{
		Add(Delta, MakeNamed(Path, names.Types.Weapon, metas[Path], Path));
	};
	const auto expect = [&] (FStringView Musket, std::vector<FString> Refused)
	{
		EXPECT_EQ(Named(names.View(), "Musket"), Musket);
		const std::vector<SDependencyView> edges =
			GetDependencies(names.View(), FindRecord(names.View(), "/Project/Shop.frt"));
		ASSERT_EQ(edges.size(), 1u);
		const std::optional<SRecordId> target =
			edges[0].To.IsValid() ? std::optional<SRecordId>(edges[0].To) : std::nullopt;
		EXPECT_EQ(PathOf(names.View(), target), FString(Musket).Replace(" former", ""))
			<< "and a reference by the name";
		std::vector<FString> refused;
		for (const auto& [path, formerNames] : metas)
		{
			for (const FString& message : Name003At(names.View(), path))
			{
				refused.push_back(FString::Format("{}: {}", path, message));
			}
		}
		EXPECT_EQ(refused, Refused);

		CRegistryStore whole;
		SRegistryDelta all = MakeMountsDelta();
		addLedger(all);
		addShop(all);
		for (const auto& [path, formerNames] : metas)
		{
			add(all, path);
		}
		whole.Commit(std::move(all));
		const FString asked[] = { "Musket", "Flintlock", "Carbine" };
		EXPECT_EQ(
			WithoutHistory(DescribeNames(names.View(), asked)), WithoutHistory(DescribeNames(whole.Live(), asked)));
	};
	const auto put = [&] (const FString& Path, std::vector<FString> FormerNames)
	{
		metas[Path] = std::move(FormerNames);
		SRegistryDelta delta;
		add(delta, Path);
		names.Store.Commit(std::move(delta));
	};
	SRegistryDelta first;
	addLedger(first);
	addShop(first);
	names.Store.Commit(std::move(first));
	const FString carbine = "/Project/W/Carbine.frt";
	const FString pistol = "/Project/W/Pistol.frt";
	const FString sniper = "/Project/W/Sniper.frt";
	put(carbine, {});
	put(pistol, {});
	put(sniper, {});
	expect("/Project/W/Carbine.frt former", {});
	EXPECT_EQ(Named(names.View(), "Flintlock"), "nothing") << "the ledger has it of two, and no meta of any";

	put(sniper, { "Musket" });
	expect("/Project/W/Sniper.frt former", {});
	put(pistol, { "Musket" });
	expect(
		"nothing",
		{
			"/Project/W/Pistol.frt: former name 'TestWeapon:Musket' is also a former name of /Project/W/Sniper.frt: it finds none "
			"of them until one drops it",
			"/Project/W/Sniper.frt: former name 'TestWeapon:Musket' is also a former name of /Project/W/Pistol.frt: it finds none "
			"of them until one drops it"
		});
	put(sniper, {});
	expect("/Project/W/Pistol.frt former", {});
	// The same claim, only that now a meta makes it, and then the ledger alone again.
	put(carbine, { "Musket" });
	expect(
		"nothing",
		{
			"/Project/W/Carbine.frt: former name 'TestWeapon:Musket' is also a former name of /Project/W/Pistol.frt: it finds none "
			"of them until one drops it",
			"/Project/W/Pistol.frt: former name 'TestWeapon:Musket' is also a former name of /Project/W/Carbine.frt: it finds none "
			"of them until one drops it"
		});
	put(carbine, {});
	expect("/Project/W/Pistol.frt former", {});
	put(pistol, {});
	expect("/Project/W/Carbine.frt former", {});
}

// The ledger's name of an asset that went into another is that one's, however the ledger or the metas say what became of it, and
// it comes home with the asset.
TEST(FormerNamesTest, ALedgersNameFollowsItsAssetIntoTheOneThatTookItsPlace)
{
	FRT_TEST_MEMORY_POOL();
	const SGuid carbine = MakeTestGuid("/Project/W/Carbine.frt");
	const SGuid sniper = MakeTestGuid("/Project/W/Sniper.frt");
	for (const bool bByMeta : { false, true })
	{
		SCOPED_TRACE(bByMeta ? "the meta says it" : "the ledger says it");
		SNamesFixture names;
		ASSERT_TRUE(names.Types.IsRegistered());
		const auto commit = [&] (std::vector<SIdLedgerAlias> Aliases)
		{
			SRegistryDelta delta;
			delta.IdLedgers.push_back(SIdLedgerSet {
				"Project", std::move(Aliases), { SIdLedgerName { "TestWeapon", "Musket", carbine } }
			});
			names.Store.Commit(std::move(delta));
		};
		const auto putSniper = [&] (bool bTookOver)
		{
			SRegistryDelta delta;
			SRecordUpsert record = MakeNamed("/Project/W/Sniper.frt", names.Types.Weapon);
			if (bTookOver)
			{
				record.Aliases = { SAssetId { carbine, 0u } };
			}
			Add(delta, std::move(record));
			names.Store.Commit(std::move(delta));
		};
		commit({});
		names.Put("/Project/W/Carbine.frt");
		putSniper(false);
		EXPECT_EQ(Named(names.View(), "Musket"), "/Project/W/Carbine.frt former");
		names.Remove("/Project/W/Carbine.frt");
		EXPECT_EQ(Named(names.View(), "Musket"), "nothing");
		if (bByMeta)
		{
			putSniper(true);
		}
		else
		{
			commit({ SIdLedgerAlias { SAssetId { carbine, 0u }, SAssetId { sniper, 0u } } });
		}
		EXPECT_EQ(Named(names.View(), "Musket"), "/Project/W/Sniper.frt former");
		names.Store.CompactTables();
		EXPECT_EQ(Named(names.View(), "Musket"), "/Project/W/Sniper.frt former");
		names.Put("/Project/W/Carbine.frt");
		EXPECT_EQ(Named(names.View(), "Musket"), "/Project/W/Carbine.frt former");
		names.Remove("/Project/W/Carbine.frt");
		EXPECT_EQ(Named(names.View(), "Musket"), "/Project/W/Sniper.frt former");
		if (bByMeta)
		{
			putSniper(false);
		}
		else
		{
			commit({});
		}
		EXPECT_EQ(Named(names.View(), "Musket"), "nothing");
	}
}

// ---------------- The metas, the catalog and validate ----------------

TEST(FormerNamesTest, AMetasFormerNamesReachTheCatalogAndValidateNamesTheUnusedOnes)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Колишні імена");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	const FString guid = MakeTestGuid("carbine").ToString();
	const auto writeMeta = [&] (FStringView FormerNames)
	{
		tree.WriteProjectContent(
			"Weapons/Carbine.frt.meta",
			FString::Format("FormatVersion: 1\nGuid: {}\nImporter: Document\n{}", guid, FormerNames).View());
	};
	tree.WriteProjectContent("Weapons/Carbine.frt", "$type: ManagerTest.Weapon\nDamage: 12\n");
	tree.WriteProjectContent("Heroes/Kira.frt", "$type: ManagerTest.Character\nSidearm: TestWeapon:Rifle\n");
	writeMeta("FormerNames:\n  - Rifle\n  - Musket\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	CAssetRegistry registry(desc);
	registry.Start();
	ASSERT_TRUE(registry.WaitUntilSettled(60.0));
	CRegistryCatalog catalog(registry);
	const SAssetId64 carbine = MakeAssetId64(SAssetId { MakeTestGuid("carbine"), 0u });
	EXPECT_EQ(catalog.ResolvePrimary("TestWeapon", "Carbine"), carbine);
	EXPECT_EQ(catalog.ResolvePrimary("testweapon", "musket"), carbine);
	SPrimaryAssetId id;
	ASSERT_TRUE(catalog.GetPrimaryId(carbine, id));
	EXPECT_EQ(id.Name, "Carbine") << "its current name, never a former one";
	EXPECT_EQ(GetPrimaryAliasName(id.AliasId), "TestWeapon");

	const auto unused = [&] (bool bQuick)
	{
		SValidateOptions options;
		options.Mounts = &registry.GetMounts();
		options.bQuick = bQuick;
		std::vector<SDiagnostic> problems;
		RunValidation(registry.Live(), options, problems);
		std::vector<FString> found;
		for (const SDiagnostic& problem : problems)
		{
			if (problem.Code == Name003)
			{
				EXPECT_EQ(problem.Severity, ESeverity::Info);
				EXPECT_EQ(problem.Subject, "/Project/Weapons/Carbine.frt");
				found.push_back(problem.FieldPath);
			}
		}
		return found;
	};
	EXPECT_EQ(unused(false), std::vector<FString> { "FormerNames[Musket]" })
		<< "Kira names the Rifle; nothing names the Musket";
	EXPECT_TRUE(unused(true).empty()) << "a quick run leaves information out";

	// The meta edited alone: the names follow, and the record is not analyzed again.
	const uint64 analyzed = registry.GetCounters().Analyzed;
	writeMeta("FormerNames:\n  - Blunderbuss\n");
	const FString paths[] = { FString("/Project/Weapons") };
	ASSERT_TRUE(registry.ScanPathsSynchronous(paths, 60.0));
	EXPECT_EQ(registry.GetCounters().Analyzed, analyzed);
	EXPECT_EQ(catalog.ResolvePrimary("TestWeapon", "Musket"), std::nullopt);
	EXPECT_EQ(catalog.ResolvePrimary("TestWeapon", "Blunderbuss"), carbine);
	registry.ShutDown();
}

// ---------------- Lists ----------------

TEST(FormerNamesTest, TheCatalogListsThePrimaryAssetsOfAnAliasByFoldedNameAndNeverByAFormerOne)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Перелік");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	CAssetRegistry registry(desc);
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	SRegistryDelta delta;
	Add(delta, MakeNamed("/Project/W/beta.frt", types.Weapon, { "Aleph" }));
	Add(delta, MakeNamed("/Project/W/Alpha.frt", types.Weapon));
	Add(delta, MakeNamed("/Project/W/Gamma.frt", types.Weapon));
	Add(delta, MakeNamed("/Project/H/Kira.frt", types.Character));
	Add(delta, MakeNamed("/Project/P/Bolt.frt", types.Part));
	SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	const CRegistryCatalog catalog(registry);
	const auto list = [&] (FStringView Alias)
	{
		std::vector<FString> names;
		catalog.ForEachPrimary(Alias, [&] (FStringView Name, SAssetId64 Id)
		{
			names.push_back(FString(Name));
			EXPECT_EQ(catalog.ResolvePrimary(Alias, Name), Id);
			SPrimaryAssetId primary;
			EXPECT_TRUE(catalog.GetPrimaryId(Id, primary));
			EXPECT_EQ(primary.Name.View(), Name);
		});
		return names;
	};
	EXPECT_EQ(list("TestWeapon"), (std::vector<FString> { "Alpha", "beta", "Gamma" }));
	EXPECT_EQ(list("testcharacter"), std::vector<FString> { "Kira" });
	EXPECT_TRUE(list("NoSuchAlias").empty());
	SPrimaryAssetId untouched { 7u, "kept" };
	EXPECT_FALSE(catalog.GetPrimaryId(MakeAssetId64(SAssetId { MakeTestGuid("/Project/P/Bolt.frt"), 0u }), untouched))
		<< "no primary asset";
	EXPECT_EQ(untouched.AliasId, 7u);
	EXPECT_EQ(untouched.Name, "kept");
	registry.ShutDown();
}
