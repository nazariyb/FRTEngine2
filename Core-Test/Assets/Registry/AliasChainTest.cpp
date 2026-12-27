// Ids that lead to an asset which was itself consolidated away (AssetManager-Design §5.2; RegistryStore.cpp's FollowId), by the
// lines of the id ledger and the Aliases of a meta, in the view, in the catalog and in the ids a package's alias table takes:
// - such an id follows on to the asset that is there, a sub-asset's keeping its own part of the id, in every order of the commits
//   and after a snapshot;
// - at most 32 steps, and a circle leads to nothing, until an asset with one of its ids is there;
// - an id of an asset that is there is that asset's: it never takes another's row for one that it lacks.
// RegistryRandomEditsTest compares the same with a model over random orders of edits.
#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "Assets/Registry/RegistryTestFixture.h"

#include "Assets/AssetDiagnosticCodes.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::registry_test;


namespace
{
SGuid GuidOf (FStringView Name)
{
	return MakeDerivedGuid(SGuid {}, "alias-chain", Name);
}

SAssetId IdOf (FStringView Name, FStringView Label = {})
{
	return SAssetId { GuidOf(Name), Label.IsEmpty() ? 0u : MakeSubId(Label) };
}

// "/Project/<Name>.gltf" with these materials, whose meta says that it took the assets of Taken over.
void AddModel (
	SRegistryDelta& Delta,
	FStringView Name,
	std::initializer_list<FStringView> Labels,
	std::initializer_list<FStringView> Taken = {})
{
	const FString path = FString::Format("/Project/{}.gltf", Name);
	Delta.FileUpserts.push_back(MakeFile(path));
	SRecordUpsert model = MakeRecord(path, reflect::core_types::Get().Model, "Model.Gltf");
	model.Guid = GuidOf(Name);
	for (const FStringView label : Labels)
	{
		model.SubEntries.push_back(
			SSubEntryDecl { FString(label), 0u, reflect::core_types::Get().Material, ERecordFlags::None, {} });
	}
	for (const FStringView taken : Taken)
	{
		model.Aliases.push_back(IdOf(taken));
	}
	Delta.RecordUpserts.push_back(std::move(model));
}

void SetLedger (SRegistryDelta& Delta, std::vector<SIdLedgerAlias> Lines)
{
	Delta.IdLedgers.push_back(SIdLedgerSet { "Project", std::move(Lines) });
}

// Where the id leads: the path of the record, "-" for nothing.
FString Lead (const CRegistryView& View, const SAssetId& Id)
{
	SAssetData data;
	const std::optional<SRecordId> record = View.Find(Id);
	return record && View.GetRecord(*record, data) ? data.MountPath : FString("-");
}
}


TEST(AliasChainTest, AnIdThatLeadsToAConsolidatedAssetFollowsOnInEveryOrder)
{
	// Boat was made into Ship by a ledger's line, Ship into Vessel by Vessel's meta; Raft into Boat, by another line.
	const auto build = [] (uint32 Part, SRegistryDelta& Delta)
	{
		if (Part == 0u)
		{
			SetLedger(Delta, { { IdOf("Boat"), IdOf("Ship") }, { IdOf("Raft"), IdOf("Boat") } });
		}
		else if (Part == 1u)
		{
			AddModel(Delta, "Vessel", { "material:Hull" }, { "Ship" });
		}
		else
		{
			Delta.FileUpserts.push_back(MakeFile("/Project/user.frt"));
			SRecordUpsert user = MakeRecord("/Project/user.frt", reflect::core_types::Get().Material, "Document");
			for (const SAssetId& target :
				{ IdOf("Raft"), IdOf("Boat", "material:Hull"), IdOf("Raft", "material:Mast") })
			{
				SEdgeDecl edge;
				edge.Target = target;
				edge.Flags = EDepFlags::Declared;
				user.Edges.push_back(std::move(edge));
			}
			Delta.RecordUpserts.push_back(std::move(user));
		}
	};
	const auto check = [] (const CRegistryView& View)
	{
		for (const char* name : { "Ship", "Boat", "Raft" })
		{
			SCOPED_TRACE(name);
			bool bRedirected = false;
			EXPECT_TRUE(View.Find(IdOf(name), &bRedirected).has_value());
			EXPECT_TRUE(bRedirected);
			EXPECT_EQ(Lead(View, IdOf(name)), "/Project/Vessel.gltf");
			EXPECT_EQ(Lead(View, IdOf(name, "material:Hull")), "/Project/Vessel.gltf#material:Hull");
			EXPECT_EQ(Lead(View, IdOf(name, "material:Mast")), "-");
		}
		const std::vector<SDependencyView> edges = GetDependencies(View, FindRecord(View, "/Project/user.frt"));
		ASSERT_EQ(edges.size(), 3u);
		EXPECT_EQ(edges[0].To, FindRecord(View, "/Project/Vessel.gltf"));
		EXPECT_EQ(edges[1].To, FindRecord(View, "/Project/Vessel.gltf#material:Hull"));
		EXPECT_EQ(edges[2].To, FindRecord(View, "/Project/Vessel.gltf")) << "the asset of the lost part";
		// What a catalog and a package's alias table take (ForEachRetiredId).
		std::map<SAssetId, FString> retired;
		View.ForEachRetiredId([&] (const SAssetId& Id) { retired.emplace(Id, Lead(View, Id)); });
		for (const char* name : { "Ship", "Boat", "Raft" })
		{
			ASSERT_TRUE(retired.contains(IdOf(name))) << name;
			EXPECT_EQ(retired[IdOf(name)], "/Project/Vessel.gltf");
		}
	};
	std::vector<uint32> order { 0u, 1u, 2u };
	do
	{
		SCOPED_TRACE(::testing::Message() << "order " << order[0] << order[1] << order[2]);
		CRegistryStore store;
		store.Commit(MakeMountsDelta());
		store.CompleteInitialScan();
		for (const uint32 part : order)
		{
			SRegistryDelta delta;
			build(part, delta);
			store.Commit(std::move(delta));
		}
		check(store.Live());
		store.CompactTables();
		check(store.Live());
		const std::vector<SDiagnostic> lost =
			GetDiagnostics(store.Live(), FindRecord(store.Live(), "/Project/user.frt"), kRef005);
		EXPECT_EQ(lost.size(), 1u) << "only the part that Vessel lacks";
	}
	while (std::next_permutation(order.begin(), order.end()));
}

// Boat was made into Ship, Ship into Vessel, and Ship's Hull into Vessel's Keel: Boat's Hull is Ship's Hull, and so the Keel. The
// part changes hands at each asset on the way, by what the ledger or a meta says of that asset, though Vessel has a Hull too.
TEST(AliasChainTest, APartFollowsWhatBecameOfItAtEachAssetOnTheWay)
{
	const SAssetId ids[] {
		IdOf("Boat", "material:Hull"), IdOf("Raft", "material:Hull"), IdOf("Ship", "material:Hull"),
		IdOf("Buoy", "material:Side")
	};
	for (const bool bByMeta : { false, true })
	{
		for (const bool bHasHull : { false, true })
		{
			for (const bool bLedgerFirst : { false, true })
			{
				SCOPED_TRACE(
					::testing::Message() << "meta " << bByMeta << ", hull " << bHasHull << ", ledger " << bLedgerFirst);
				CRegistryStore store;
				store.Commit(MakeMountsDelta());
				SRegistryDelta ledger;
				std::vector<SIdLedgerAlias> lines {
					{ IdOf("Raft"), IdOf("Boat") },
					{ IdOf("Boat"), IdOf("Ship") },
					{ IdOf("Ship", "material:Hull"), IdOf("Vessel", "material:Keel") },
					{ IdOf("Buoy", "material:Side"), IdOf("Boat", "material:Hull") }
				};
				if (!bByMeta)
				{
					lines.push_back({ IdOf("Ship"), IdOf("Vessel") });
				}
				SetLedger(ledger, std::move(lines));
				SRegistryDelta vessel;
				std::vector<FStringView> labels { "material:Keel", "material:Mast" };
				if (bHasHull)
				{
					labels.push_back("material:Hull");
				}
				AddModel(vessel, "Vessel", {}, {});
				vessel.RecordUpserts.back().SubEntries.clear();
				for (const FStringView label : labels)
				{
					vessel.RecordUpserts.back().SubEntries.push_back(SSubEntryDecl {
						FString(label), 0u, reflect::core_types::Get().Material, ERecordFlags::None, {}
					});
				}
				if (bByMeta)
				{
					vessel.RecordUpserts.back().Aliases.push_back(IdOf("Ship"));
				}
				SRegistryDelta user;
				user.FileUpserts.push_back(MakeFile("/Project/user.frt"));
				SRecordUpsert record = MakeRecord("/Project/user.frt", reflect::core_types::Get().Material, "Document");
				for (const SAssetId& id : ids)
				{
					SEdgeDecl edge;
					edge.Target = id;
					edge.Flags = EDepFlags::Declared;
					record.Edges.push_back(std::move(edge));
				}
				user.RecordUpserts.push_back(std::move(record));
				store.Commit(std::move(user));
				store.Commit(std::move(bLedgerFirst ? ledger : vessel));
				store.Commit(std::move(bLedgerFirst ? vessel : ledger));
				const auto check = [&]
				{
					const CRegistryView& view = store.Live();
					std::map<SAssetId, FString> retired;
					view.ForEachRetiredId([&] (const SAssetId& Id) { retired.emplace(Id, Lead(view, Id)); });
					for (const SAssetId& id : ids)
					{
						EXPECT_EQ(Lead(view, id), "/Project/Vessel.gltf#material:Keel");
						ASSERT_TRUE(retired.contains(id)) << "the catalog and a package take it";
						EXPECT_EQ(retired[id], "/Project/Vessel.gltf#material:Keel");
					}
					for (const SDependencyView& edge : GetDependencies(view, FindRecord(view, "/Project/user.frt")))
					{
						EXPECT_EQ(edge.To, FindRecord(view, "/Project/Vessel.gltf#material:Keel"));
					}
					EXPECT_EQ(Lead(view, IdOf("Raft", "material:Mast")), "/Project/Vessel.gltf#material:Mast");
					EXPECT_EQ(Lead(view, IdOf("Raft")), "/Project/Vessel.gltf");
				};
				check();
				store.CompactTables();
				check();

				// Ship is there again: its parts are its own, and Boat's Hull is Ship's.
				SRegistryDelta ship;
				AddModel(ship, "Ship", { "material:Hull" });
				store.Commit(std::move(ship));
				EXPECT_EQ(Lead(store.Live(), IdOf("Raft", "material:Hull")), "/Project/Ship.gltf#material:Hull");
				SRegistryDelta gone;
				gone.FileRemoves = { FString("/Project/Ship.gltf") };
				store.Commit(std::move(gone));
				check();
			}
		}
	}
}

TEST(AliasChainTest, ThirtyTwoStepsAreFollowedAndNoMore)
{
	for (const uint32 steps : { 31u, 32u, 33u })
	{
		SCOPED_TRACE(steps);
		CRegistryStore store;
		SRegistryDelta delta = MakeMountsDelta();
		std::vector<SIdLedgerAlias> lines;
		for (uint32 i = 0u; i < steps; ++i)
		{
			lines.push_back({
				IdOf(FString::Format("Old{}", i)),
				IdOf(i + 1u < steps ? FString::Format("Old{}", i + 1u) : FString("Ship"))
			});
		}
		// A line that leads to nothing in an asset that is there: the part's id goes where its asset as a whole went, as far.
		lines.push_back({ IdOf("Old0", "material:Hull"), IdOf("Buoy", "material:Gone") });
		SetLedger(delta, std::move(lines));
		AddModel(delta, "Ship", { "material:Hull" });
		AddModel(delta, "Buoy", {});
		store.Commit(std::move(delta));
		EXPECT_EQ(Lead(store.Live(), IdOf("Old0")), steps <= 32u ? "/Project/Ship.gltf" : "-");
		EXPECT_EQ(
			Lead(store.Live(), IdOf("Old0", "material:Hull")), steps <= 32u ? "/Project/Ship.gltf#material:Hull" : "-");
		EXPECT_EQ(Lead(store.Live(), IdOf("Old1")), "/Project/Ship.gltf");
		EXPECT_EQ(Lead(store.Live(), IdOf("Old1", "material:Hull")), "/Project/Ship.gltf#material:Hull");
	}
}

// Thirteen levels of two assets that are gone, each made into both of the next: 8192 ways to nothing, and the line that leads on
// is tried after them all.
TEST(AliasChainTest, ManyWaysToNothingDoNotHideTheOneThatLeadsOn)
{
	constexpr uint32 kLevels = 13u;
	const auto lost = [] (uint32 Level, uint32 Which) { return IdOf(FString::Format("Lost{}-{}", Level, Which)); };
	std::vector<SIdLedgerAlias> lines { { IdOf("Raft"), lost(0u, 0u) } };
	for (uint32 level = 0u; level < kLevels; ++level)
	{
		for (const uint32 from : { 0u, 1u })
		{
			for (const uint32 to : { 0u, 1u })
			{
				lines.push_back({ lost(level, from), lost(level + 1u, to) });
			}
		}
	}
	// The lines of one id are tried in the order of the ids they lead to.
	FString last;
	for (uint32 i = 0u; last.IsEmpty() || !(lost(0u, 0u) < IdOf(last)); ++i)
	{
		last = FString::Format("Boat{}", i);
	}
	lines.push_back({ IdOf("Raft"), IdOf(last) });
	lines.push_back({ IdOf(last), IdOf("Ship") });
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	SetLedger(delta, std::move(lines));
	AddModel(delta, "Ship", { "material:Hull" });
	store.Commit(std::move(delta));
	EXPECT_EQ(Lead(store.Live(), IdOf("Raft")), "/Project/Ship.gltf");
	EXPECT_EQ(Lead(store.Live(), IdOf("Raft", "material:Hull")), "/Project/Ship.gltf#material:Hull");
	EXPECT_EQ(Lead(store.Live(), lost(0u, 0u)), "-");
}

TEST(AliasChainTest, ACircleLeadsToNothingUntilOneOfItsAssetsIsThere)
{
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	SetLedger(
		delta,
		{
			{ IdOf("A"), IdOf("B") },
			{ IdOf("B"), IdOf("C") },
			{ IdOf("C"), IdOf("A") },
			{ IdOf("Self"), IdOf("Self") }
		});
	store.Commit(std::move(delta));
	const auto leads = [&store]
	{
		return std::vector<FString> {
			Lead(store.Live(), IdOf("A")), Lead(store.Live(), IdOf("B")), Lead(store.Live(), IdOf("C")),
			Lead(store.Live(), IdOf("Self"))
		};
	};
	EXPECT_EQ(leads(), (std::vector<FString> { "-", "-", "-", "-" }));
	SRegistryDelta there;
	AddModel(there, "C", {});
	store.Commit(std::move(there));
	EXPECT_EQ(leads(), (std::vector<FString> { "/Project/C.gltf", "/Project/C.gltf", "/Project/C.gltf", "-" }));
	SRegistryDelta gone;
	gone.FileRemoves = { FString("/Project/C.gltf") };
	store.Commit(std::move(gone));
	EXPECT_EQ(leads(), (std::vector<FString> { "-", "-", "-", "-" }));
}

// A ledger's line gave a part of Boat to Ship; Boat itself is there again, without that part. The id is Boat's: `Find` says that it
// has no such part, as the reference by it does.
TEST(AliasChainTest, AnIdOfAnAssetThatIsThereNeverTakesTheRowOfAnother)
{
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	SetLedger(delta, { { IdOf("Boat", "material:Hull"), IdOf("Ship", "material:Hull") } });
	AddModel(delta, "Ship", { "material:Hull" });
	store.Commit(std::move(delta));
	EXPECT_EQ(Lead(store.Live(), IdOf("Boat", "material:Hull")), "/Project/Ship.gltf#material:Hull");

	SRegistryDelta back;
	AddModel(back, "Boat", { "material:Mast" });
	store.Commit(std::move(back));
	EXPECT_EQ(Lead(store.Live(), IdOf("Boat", "material:Hull")), "-");
	EXPECT_EQ(Lead(store.Live(), IdOf("Boat", "material:Mast")), "/Project/Boat.gltf#material:Mast");

	// Its own renamed part still answers for its new label's id.
	SRegistryDelta renamed;
	AddModel(renamed, "Boat", {});
	SRecordUpsert& boat = renamed.RecordUpserts.back();
	boat.SubEntries.push_back(SSubEntryDecl {
		FString("material:Hull"), MakeSubId("material:Mast"), reflect::core_types::Get().Material, ERecordFlags::None,
		{}
	});
	AppendRenamedSubAliases(boat.Guid, boat.SubEntries, boat.Aliases);
	store.Commit(std::move(renamed));
	EXPECT_EQ(Lead(store.Live(), IdOf("Boat", "material:Hull")), "/Project/Boat.gltf#material:Hull");
}
