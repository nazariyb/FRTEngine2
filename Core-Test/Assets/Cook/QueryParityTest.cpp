// A package answers what the editor answered (design §10.6, Assets/Catalog/CookedRegistry.h): a scratch project of 300 assets
// and 40 tables is cooked and its AssetRegistry.bin mounted, and the mounted catalog is asked what the project's registry was
// asked. For a target with an RHI, for one without, and for a package that keeps no paths:
// - the mounted view is the one the registry's records make, array for array (CatalogViewCompare.h);
// - 5,000 random queries over assets and rows give the same ids in the same order, or the same COOK004, a row named by its table's
//   path among them;
// - every cooked key of every asset has the same value (what CAssetManager::GetTag reads);
// - every bundle has the same members, every primary asset the same name, found by it, by any case of it and by the names it
//   had before, and every row the same id, by its key, by the key it had before and by one no row has;
// - a row by an id it had under the GUID of a table that was consolidated away is the one that ICatalog::ResolveAlias says, also
//   where the ledger gives the id to a row that is gone, and where that table had itself taken over another.
// The project has what may set the two apart: rules that leave assets out for each target or for one, bundle members that do not
// ship (textures without an RHI, references the cook does not follow), references by a GUID that was consolidated away, an asset's
// and a table's, the GUID of an asset that does not ship among another's former ones, names two assets had, names another asset has
// now, names that the id ledger keeps of an asset, and of one while the meta of another has them, renamed rows, rows that swapped
// their keys, rows of a table that was consolidated away which the id ledger gives to a row other than the one of their id, empty
// tables and tables whose rows ship as ids alone.
// Two cooks of it, each from its own empty DDC and its own scan, write the same bytes.
//
// A query's seed is its index plus BaseSeed, so a failure is repeated by its number.
#include "BuildConfig.h"

#if FRT_WITH_DEV_TOOLS
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Assets/Cook/CatalogViewCompare.h"
#include "Assets/Manager/ManagerTestTypes.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Runtime/BoundedWaits.h"
#include "TestCommon.h"
#include "TestProcess.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/CatalogQuery.h"
#include "Assets/Catalog/CatalogViewBuilder.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/Cook/Cooker.h"
#include "Assets/Cook/CookMembers.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Meta/IdLedger.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/PrimaryAssetId.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Targets.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"

using namespace frt;
using namespace frt::assets;


namespace query_parity
{
// Has bundle members that a cook leaves out: a texture, for a target with no RHI, and a draft, which no cook follows. And a key
// that names a row.
struct SOutfit
{
	TSoftAssetRef<graphics::STexture> Pattern;
	TSoftAssetRef<test::manager::SPart> Buckle;
	TSoftAssetRef<test::manager::SPart> Draft;
	TSoftRowRef<test::manager::SAmmoRow> Rounds;
};
}


FRT_DECLARE_TYPE(query_parity::SOutfit, "ParityTest.Outfit");

FRT_REFLECT_STRUCT(query_parity::SOutfit, meta::Primary("TestOutfit"))
	FRT_FIELD(Pattern, meta::Bundle("UI"))
	FRT_FIELD(Buckle, meta::Bundle("UI"))
	FRT_FIELD(Draft, meta::Bundle("World"), meta::NoCook)
	FRT_FIELD(Rounds, meta::CookTag)
FRT_REFLECT_END()


namespace
{
constexpr uint64 BaseSeed = 20261224u;
constexpr uint32 PartCount = 110u;
constexpr uint32 WeaponCount = 100u;
constexpr uint32 CharacterCount = 50u;
constexpr uint32 OutfitCount = 20u;
constexpr uint32 TextureCount = 20u;
constexpr uint32 TableCount = 40u;
constexpr uint32 RowsPerTable = 24u;
static_assert(PartCount + WeaponCount + CharacterCount + OutfitCount + TextureCount == 300u);

using FRandom = std::mt19937_64;

[[nodiscard]] uint32 Pick (FRandom& Random, uint32 Count)
{
	return static_cast<uint32>(Random() % Count);
}

[[nodiscard]] bool Chance (FRandom& Random, uint32 Percent)
{
	return Pick(Random, 100u) < Percent;
}

template <typename T, size_t N>
[[nodiscard]] const T& PickOne (FRandom& Random, const T (&Values)[N])
{
	return Values[Pick(Random, static_cast<uint32>(N))];
}

// Few distinct values of each kind, so that comparisons meet equal ones.
constexpr int32 Ints[] = { -3, -1, 0, 1, 2, 3, 5, 7, 42 };
constexpr FStringLiteral Reals[] = { "0.5", "1.5", "-2.25", "0", "7", "1000" };
constexpr FStringLiteral Texts[] = {
	"Acme", "ACME", "acme tools", "Straße", "STRASSE", "Стріла", "СТРІЛА", "Old", "old", "7", "a b"
};

// What the rules make of a file: folders name them, and every kind has files in each.
[[nodiscard]] FStringView FolderOf (uint32 I)
{
	return I % 17u == 3u ? "Never"
		: I % 19u == 5u ? "Editor"
		: I % 23u == 7u ? "Gpu"
		: I % 29u == 11u ? "Headless"
		: I % 5u == 0u ? "Boss"
		: "Kept";
}

[[nodiscard]] bool ShipsEverywhere (uint32 I)
{
	return FolderOf(I) == "Kept" || FolderOf(I) == "Boss";
}

// One of Count assets for the asset Owner to name: any for one that never ships, else one that always does, or the cook of the
// owner fails (COOK001).
[[nodiscard]] uint32 PickTarget (FRandom& Random, uint32 Count, uint32 Owner)
{
	uint32 target = Pick(Random, Count);
	while (!ShipsEverywhere(target) && FolderOf(Owner) != "Never" && FolderOf(Owner) != "Editor")
	{
		target = Pick(Random, Count);
	}
	return target;
}

// The case of the names changes, so that finding one takes the fold.
[[nodiscard]] FString PartPath (uint32 I)
{
	return FString::Format("/Project/{}/{}_{:03}.frt", FolderOf(I), I % 4u == 0u ? "part" : "Part", I);
}

[[nodiscard]] FString WeaponName (uint32 I)
{
	return FString::Format("{}_{:03}", I % 3u == 0u ? "Гвинтівка" : I % 3u == 1u ? "rifle" : "Rifle", I);
}

[[nodiscard]] FString WeaponPath (uint32 I)
{
	return FString::Format("/Project/{}/{}.frt", FolderOf(I), WeaponName(I));
}

[[nodiscard]] FString CharacterPath (uint32 I)
{
	return FString::Format("/Project/{}/Hero_{:03}.frt", FolderOf(I), I);
}

[[nodiscard]] FString OutfitPath (uint32 I)
{
	return FString::Format("/Project/{}/Outfit_{:03}.frt", FolderOf(I), I);
}

[[nodiscard]] FString TexturePath (uint32 I)
{
	return FString::Format("/Project/{}/Tile_{:03}.tga", FolderOf(I), I);
}

[[nodiscard]] FString TablePath (uint32 I)
{
	return FString::Format("/Project/{}/Table_{:02}.frt", FolderOf(I), I);
}

[[nodiscard]] bool HasTaggedRows (uint32 Table)
{
	return Table % 4u != 3u;
}

[[nodiscard]] bool IsEmptyTable (uint32 Table)
{
	return Table % 10u == 9u || Table == 12u;
}

// Tables that another was consolidated into: its GUID and its rows' ids under it name theirs.
[[nodiscard]] bool HasFormerGuid (uint32 Table)
{
	return Table % 3u == 1u;
}

// The tables whose rows the outfits name, both of which have a former GUID.
constexpr uint32 RowTables[] = { 1u, 4u };
// A part that does not ship, whose GUID a part that ships lists among its former ones: the id is still the first one's.
constexpr uint32 HiddenPart = 3u;
constexpr uint32 HeirPart = 6u;

[[nodiscard]] FString RowKey (uint32 Row)
{
	return FString::Format("{}_{:02}", Row % 5u == 0u ? "row" : "Row", Row);
}

// Under the former GUID of a table, the id of the first of these rows is by the ledger the second one's: both have the ids of
// their keys.
constexpr uint32 MergedRow = 9u;
constexpr uint32 MergedIntoRow = 10u;
// And this one's by a row that is gone, so that the table's own row of that id answers, as for every other.
constexpr uint32 kDeadRow = 12u;

// The row that has this one's old key: rows 4 and 6 of a table swapped theirs.
[[nodiscard]] uint32 SwappedRow (uint32 Row)
{
	return Row == 4u ? 6u : 4u;
}

[[nodiscard]] SGuid GuidOf (FStringView MountPath)
{
	return MakeDerivedGuid(SGuid {}, "query-parity", MountPath);
}

[[nodiscard]] SAssetId64 IdOf (FStringView MountPath)
{
	return MakeAssetId64(SAssetId { GuidOf(MountPath), 0u });
}

// The GUID of an asset that was consolidated into this one.
[[nodiscard]] SGuid FormerGuidOf (FStringView MountPath)
{
	return MakeDerivedGuid(SGuid {}, "query-parity-former", MountPath);
}

constexpr FStringLiteral ProjectRules =
	"FormatVersion: 1\n"
	"Safety: { IdLedger: true }\n"
	"Rules:\n"
	"  - { Match: \"/Project/Never/**\", Cook: Never }\n"
	"  - { Match: \"/Project/Editor/**\", Cook: EditorOnly }\n"
	"  - { Match: \"/Project/Gpu/**\", Targets: { Win64-Headless: { Cook: Never } } }\n"
	"  - { Match: \"/Project/Headless/**\", Cook: Never, Targets: { Win64-Headless: { Cook: Always } } }\n"
	"  - { Match: \"/Project/Boss/**\", Labels: [ Boss, Süß ] }\n"
	"Cook:\n"
	"  CookedTags: { ManagerTest.Weapon: [ $Labels ], ManagerTest.Character: [ $Labels ], ManagerTest.AmmoRow: [ $Labels ], frt.Texture: [ Width, $Labels ] }\n";


// The GUID of an asset that was consolidated into the one that this one absorbed: by the ledger alone.
[[nodiscard]] SGuid OlderGuidOf (FStringView MountPath)
{
	return MakeDerivedGuid(SGuid {}, "query-parity-older", MountPath);
}


// The arena a weapon's arrays take their memory from, which its computed tag reads: older than the types.
class CPrimaryMemoryPool
{
public:
	CPrimaryMemoryPool () { Pool.MakeThisPrimaryInstance(); }

private:
	memory::CMemoryPool Pool { 64ull * 1024ull * 1024ull };
};


class QueryParityTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		ASSERT_TRUE(Types.IsRegistered() && Outfit.IsRegistered());
		// Named after the test's line: a cook's chunk files lie some 80 characters below the tree.
		Tree = std::make_unique<test::rules::CRulesTree>(
			FString::Format("Рівність 平等 {}", ::testing::UnitTest::GetInstance()->current_test_info()->line())
				.View());
		Tree->WriteEngineRules("FormatVersion: 1\n");
		Pool = std::make_unique<jobs::CWorkerPool>(jobs::SWorkerPoolDesc { .ThreadCount = 4u });
	}

	virtual void TearDown () override
	{
		StopRegistry();
		Pool.reset();
		Tree.reset();
	}

	void StopRegistry ()
	{
		if (Registry)
		{
			Registry->ShutDown();
			Registry.reset();
		}
	}

	void StartRegistry ()
	{
		StopRegistry();
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(Tree->Resolve());
		desc.Pool = Pool.get();
		Registry = std::make_unique<CAssetRegistry>(std::move(desc));
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
		ASSERT_TRUE(test::WaitUntil([this]
		{
			Pool->PumpCompletions();
			Registry->Pump();
			return Registry->IsIdle();
		}, std::chrono::seconds(60)));
	}

	void WriteFile (const FString& MountPath, FStringView Text, SAssetMeta Meta = {}) const
	{
		const FStringView relative = MountPath.View().RightChop(FStringView("/Project/").Len());
		Tree->WriteProjectContent(relative, Text);
		Meta.Guid = GuidOf(MountPath);
		FString metaText;
		ASSERT_TRUE(EmitMeta(Meta, metaText));
		Tree->WriteProjectContent(FString::Format("{}.meta", relative).View(), metaText.View());
	}

	void WriteProject (bool bPathLookup) const
	{
		Tree->WriteProjectRules(FString(ProjectRules) + (bPathLookup ? "" : "  PathLookup: false\n"));
		FRandom random(BaseSeed);
		// By its path, by its GUID, or by the GUID it had before.
		const auto refToPart = [&random] (uint32 Part)
		{
			const FString path = PartPath(Part);
			const uint32 kind = Pick(random, 3u);
			return kind == 0u
				? path
				: FString::Format(
					"{{ $asset: {}, path: {} }}",
					(kind == 1u && Part % 6u == 0u ? FormerGuidOf(path) : GuidOf(path)).ToString(), path);
		};
		const auto tableGuid = [&random] (uint32 Table)
		{
			const FString path = TablePath(Table);
			return HasFormerGuid(Table) && Chance(random, 50u) ? FormerGuidOf(path) : GuidOf(path);
		};
		for (uint32 i = 0u; i < PartCount; ++i)
		{
			SAssetMeta meta;
			if (i % 6u == 0u)
			{
				meta.Aliases.push_back(FormerGuidOf(PartPath(i)));
			}
			if (i == HeirPart)
			{
				meta.Aliases.push_back(GuidOf(PartPath(HiddenPart)));
			}
			WriteFile(PartPath(i), FString::Format("$type: ManagerTest.Part\nWeight: {}\n", i), std::move(meta));
		}
		for (uint32 i = 0u; i < WeaponCount; ++i)
		{
			FString text = FString::Format(
				"$type: ManagerTest.Weapon\nbSilenced: {}\nDamage: {}\nSpread: {}\nFireMode: {}\nRange: {}\nPrice: {}\n",
				Chance(random, 30u), PickOne(random, Ints), PickOne(random, Reals),
				PickOne(random, { FStringView("Single"), FStringView("Burst"), FStringView("Auto") }),
				PickOne(random, Reals), i);
			text += Chance(random, 80u) ? FString::Format("DisplayName: \"{}\"\n", PickOne(random, Texts)) : FString();
			text += Chance(random, 80u) ? FString::Format("Maker: \"{}\"\n", PickOne(random, Texts)) : FString();
			text += Chance(random, 70u)
				? FString::Format("Traits: [ \"{}\", \"{}\" ]\n", PickOne(random, Texts), PickOne(random, Texts))
				: FString();
			text += Chance(random, 50u)
				? FString(
					PickOne(random, { FStringView("Slots: [ Scope ]\n"), FStringView("Slots: [ Grip, Barrel ]\n") }))
				: FString();
			const auto part = [&] { return refToPart(PickTarget(random, PartCount, i)); };
			text += Chance(random, 80u) ? FString::Format("Frame: {}\n", part()) : FString();
			text += Chance(random, 80u) ? FString::Format("Icon: {}\n", part()) : FString();
			text += Chance(random, 60u) ? FString::Format("Mesh: {}\n", part()) : FString();
			text += Chance(random, 60u)
				? FString::Format(
					"Skin:\n  Decal: {}\n  Reticle: {}\n  Stickers: [ {}, {} ]\n", part(), part(), part(), part())
				: FString();
			text += Chance(random, 50u)
				? FString::Format("Owner: {}\n", CharacterPath(PickTarget(random, CharacterCount, i)))
				: FString();
			if (const uint32 table = PickTarget(random, TableCount, i); HasTaggedRows(table) && !IsEmptyTable(table))
			{
				text += FString::Format(
					"Ammo: {{ $asset: {}, row: {} }}\n", tableGuid(table).ToString(),
					RowKey(Pick(random, RowsPerTable)));
			}
			SAssetMeta meta;
			if (i % 4u == 0u)
			{
				// A name of its own, one that every such weapon had, and one that another weapon - of any folder - has now.
				meta.FormerNames = {
					FString::Format("Мушкет_{:03}", i), "Shared", WeaponName((i * 7u + 1u) % WeaponCount)
				};
			}
			if (i % 9u == 1u)
			{
				meta.Labels = { "Rare" };
			}
			WriteFile(WeaponPath(i), text, std::move(meta));
		}
		for (uint32 i = 0u; i < CharacterCount; ++i)
		{
			FString text = FString::Format("$type: ManagerTest.Character\nLevel: {}\n", PickOne(random, Ints));
			text += Chance(random, 80u)
				? FString::Format("Portrait: {}\n", refToPart(PickTarget(random, PartCount, i)))
				: FString();
			text += Chance(random, 80u)
				? FString::Format("Sidearm: {}\n", WeaponPath(PickTarget(random, WeaponCount, i)))
				: FString();
			text += Chance(random, 40u)
				? FString::Format("Lines: {}\n", refToPart(PickTarget(random, PartCount, i)))
				: FString();
			SAssetMeta meta;
			if (i % 7u == 0u)
			{
				meta.FormerNames = { FString::Format("Villain_{:03}", i) };
			}
			WriteFile(CharacterPath(i), text, std::move(meta));
		}
		for (uint32 i = 0u; i < OutfitCount; ++i)
		{
			WriteFile(
				OutfitPath(i),
				FString::Format(
					"$type: ParityTest.Outfit\nPattern: {}\nBuckle: {}\nDraft: {}\nRounds: {{ $asset: {}, row: {} }}\n",
					TexturePath(PickTarget(random, TextureCount, i)), refToPart(PickTarget(random, PartCount, i)),
					refToPart(Pick(random, PartCount)), tableGuid(RowTables[i % 2u]).ToString(), RowKey(i % 10u)));
		}
		for (uint32 i = 0u; i < TextureCount; ++i)
		{
			// An uncompressed 32-bit TGA, 1 to 8 texels wide.
			const uint32 width = 1u + i % 8u;
			std::vector<char> bytes = {
				0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, static_cast<char>(width), 0, 1, 0, 32, 0x28
			};
			bytes.resize(bytes.size() + width * 4u, static_cast<char>(i));
			WriteFile(TexturePath(i), FStringView(bytes.data(), static_cast<uint32>(bytes.size())));
		}
		std::vector<SIdLedgerEntry> ledger;
		for (uint32 i = 0u; i < WeaponCount; i += 8u)
		{
			// A name that no meta has, and one that the meta of another weapon has.
			for (FString name : { FString::Format("Кремінь_{:03}", i), FString::Format("Мушкет_{:03}", i) })
			{
				SIdLedgerEntry& entry = ledger.emplace_back();
				entry.Kind = EIdLedgerKind::FormerName;
				entry.RetiredName = FString::Format("TestWeapon:{}", name);
				entry.Canonical = SAssetId { GuidOf(WeaponPath(i + 1u)), 0u };
			}
		}
		for (uint32 t = 0u; t < TableCount; ++t)
		{
			if (HasFormerGuid(t) && !IsEmptyTable(t))
			{
				SIdLedgerEntry& entry = ledger.emplace_back();
				entry.Retired = SAssetId { FormerGuidOf(TablePath(t)), MakeRowId(RowKey(MergedRow)) };
				entry.Canonical = SAssetId { GuidOf(TablePath(t)), MakeRowId(RowKey(MergedIntoRow)) };
				SIdLedgerEntry& dead = ledger.emplace_back();
				dead.Retired = SAssetId { FormerGuidOf(TablePath(t)), MakeRowId(RowKey(kDeadRow)) };
				dead.Canonical = SAssetId { GuidOf(TablePath(t)), MakeRowId("Nobody") };
				SIdLedgerEntry& older = ledger.emplace_back();
				older.Retired = SAssetId { OlderGuidOf(TablePath(t)), 0u };
				older.Canonical = SAssetId { FormerGuidOf(TablePath(t)), 0u };
			}
			FString text = FString::Format(
				"$type: frt.DataTable\n$rowType: ManagerTest.{}\nRows:{}\n", HasTaggedRows(t) ? "AmmoRow" : "LootRow",
				IsEmptyTable(t) ? " { }" : "");
			for (uint32 r = 0u; r < RowsPerTable && !IsEmptyTable(t); ++r)
			{
				// Every seventh was renamed, and keeps the id of its old key; every ninth has an id of its own.
				const FString pin = r == 4u || r == 6u
						? FString::Format("$id: ${:016x}, ", MakeRowId(RowKey(SwappedRow(r))))
					: r % 7u == 1u ? FString::Format("$id: ${:016x}, ", MakeRowId(FString::Format("Old_{:02}", r)))
					: r % 9u == 2u ? FString::Format("$id: ${:016x}, ", 0x100u + r)
					: FString();
				text += HasTaggedRows(t)
					? FString::Format(
						"  {}: {{ {}Damage: {}, Caliber: \"{}\" }}\n", RowKey(r), pin, PickOne(random, Ints),
						PickOne(random, Texts))
					: FString::Format("  {}: {{ {}Chance: {} }}\n", RowKey(r), pin, PickOne(random, Reals));
			}
			SAssetMeta meta;
			if (t % 5u == 0u)
			{
				meta.FormerNames = { FString::Format("Набої_{:02}", t) };
			}
			if (HasFormerGuid(t))
			{
				meta.Aliases.push_back(FormerGuidOf(TablePath(t)));
			}
			WriteFile(TablePath(t), text, std::move(meta));
		}
		FString ledgerText;
		ASSERT_TRUE(EmitIdLedger(ledger, ledgerText));
		test::rules::WriteFile(GetIdLedgerPath(Tree->Tree.ProjectDir()), ledgerText);
	}

	// Cooks for Target into Output, from an empty DDC named after it.
	void Cook (ETarget Target, const std::filesystem::path& Output)
	{
		CDerivedDataCache ddc;
		FString error;
		ASSERT_TRUE(ddc.Open(
			Tree->Tree.Root / FString::Format("Ddc {}", FString::FromPath(Output.filename())).ToPath(), &error))
			<< error.CStr();
		CDdcChunkSource chunks(ddc.GetRoot());
		SBuildServiceDesc service;
		service.Ddc = &ddc;
		service.Registry = Registry.get();
		service.Pool = Pool.get();
		service.ChunkSource = &chunks;
		service.Heap = &Heap;
		service.Target = Target;
		std::unique_ptr<CBuildService> builds = CreateBuildService(service, &error);
		ASSERT_NE(builds, nullptr) << error.CStr();
		SCookDesc desc;
		desc.Registry = Registry.get();
		desc.Service = builds.get();
		desc.OutputDir = Output;
		desc.Options.bKeepGoing = true;
		desc.Options.BuildWaitSeconds = 60.0;
		const SCookResult result = RunCook(desc);
		builds.reset();
		ddc.Close();
		ASSERT_TRUE(result.bSucceeded) << test::rules::DescribeDiagnostics(result.Problems).CStr();
		EXPECT_GT(result.Builds.Builds, 200u) << "the DDC was empty";
	}

	void CheckParity (ETarget Target, bool bPathLookup, uint32 Queries);

	CPrimaryMemoryPool MemoryPool;
	test::manager::CManagerTestTypes Types;
	test::CScopedTestTypes Outfit {
		std::initializer_list<const reflect::STypeDesc*> { test::TypeDescOf<query_parity::SOutfit>() },
		"Core-Test.QueryParity"
	};
	std::unique_ptr<test::rules::CRulesTree> Tree;
	CAssetHeap Heap;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	std::unique_ptr<CAssetRegistry> Registry;
};


// ---- Random queries ----


struct SKey
{
	FStringLiteral Name;
	ETagType Type = ETagType::None;
};


constexpr SKey WeaponKeys[] = {
	{ "bSilenced", ETagType::Bool },
	{ "Damage", ETagType::Int64 },
	{ "Spread", ETagType::Double },
	{ "FireMode", ETagType::Enum },
	{ "Range", ETagType::Double },
	{ "DisplayName", ETagType::String },
	{ "Maker", ETagType::Name },
	{ "Traits", ETagType::Name },
	{ "Slots", ETagType::Enum },
	{ "Frame", ETagType::AssetRef },
	{ "DPS", ETagType::Double },
	{ "$PrimaryName", ETagType::Name },
	{ "$Name", ETagType::Name },
	{ "$Labels", ETagType::Name }
};
constexpr SKey CharacterKeys[] = {
	{ "Level", ETagType::Int64 },
	{ "$PrimaryName", ETagType::Name },
	{ "$Name", ETagType::Name },
	{ "$Labels", ETagType::Name },
	{ "$Type", ETagType::None }
};
constexpr SKey TextureKeys[] = {
	{ "Width", ETagType::Int64 },
	{ "$Name", ETagType::Name },
	{ "$Labels", ETagType::Name }
};
constexpr SKey OutfitKeys[] = { { "Rounds", ETagType::RowRef }, { "$PrimaryName", ETagType::Name } };
constexpr SKey RowKeys[] = {
	{ "Damage", ETagType::Int64 },
	{ "Caliber", ETagType::Name },
	{ "$Name", ETagType::Name },
	{ "$Labels", ETagType::Name }
};
// Everything, keys that no package has among them.
constexpr SKey AnyKeys[] = {
	{ "Damage", ETagType::Int64 },
	{ "Level", ETagType::Int64 },
	{ "Width", ETagType::Int64 },
	{ "Height", ETagType::Int64 },
	{ "Price", ETagType::Int64 },
	{ "Rating", ETagType::Int64 },
	{ "Weight", ETagType::Int64 },
	{ "Nope", ETagType::Int64 },
	{ "$Name", ETagType::Name },
	{ "$PrimaryName", ETagType::Name },
	{ "$Labels", ETagType::Name },
	{ "$Type", ETagType::None },
	{ "Chance", ETagType::Double }
};


struct STheme
{
	std::span<const SKey> Keys;
	std::span<const FStringLiteral> Types;
};


constexpr FStringLiteral WeaponTypes[] = { "ManagerTest.Weapon", "Weapon" };
constexpr FStringLiteral CharacterTypes[] = { "ManagerTest.Character", "Character" };
constexpr FStringLiteral OutfitTypes[] = { "ParityTest.Outfit", "Outfit" };
constexpr FStringLiteral TextureTypes[] = { "frt.Texture", "Texture" };
constexpr FStringLiteral AnyTypes[] = {
	"ManagerTest.Weapon", "ManagerTest.Character", "ManagerTest.Part", "frt.Texture", "frt.DataTable", "frt.DataAsset",
	"frt.Mesh"
};
constexpr FStringLiteral RowTypes[] = { "ManagerTest.AmmoRow", "AmmoRow" };
constexpr STheme Themes[] = {
	{ WeaponKeys, WeaponTypes },
	{ CharacterKeys, CharacterTypes },
	{ OutfitKeys, OutfitTypes },
	{ TextureKeys, TextureTypes },
	{ AnyKeys, AnyTypes }
};

// A name of an asset or a row in one of the forms a query takes, of something that ships or not, by its name now or before.
[[nodiscard]] FString MakeReference (FRandom& Random)
{
	const uint32 table = Pick(Random, TableCount);
	const uint32 row = Pick(Random, RowsPerTable + 2u);   // two that no table has
	switch (Pick(Random, 10u))
	{
		case 0u: return PartPath(Pick(Random, PartCount));
		case 1u: return PartPath(Pick(Random, 12u));
		case 2u: return FString::Format("TestWeapon:{}", WeaponName(Pick(Random, WeaponCount)));
		case 3u: return FString::Format("TestWeapon:Мушкет_{:03}", Pick(Random, WeaponCount / 4u) * 4u);
		case 4u: return FString::Format("DataTable:Table_{:02}#{}", table, RowKey(row));
		case 5u: return FString::Format("DataTable:Table_{:02}#Old_{:02}", table, row);
		case 6u: return FString("TestWeapon:Shared");
		case 7u: return FString::Format("{}#{}", TablePath(table), RowKey(row));
		case 8u: return FString::Format("{}#Old_{:02}", TablePath(table), row);
		default: return FString::Format("Hero_{:03}", Pick(Random, CharacterCount));
	}
}

[[nodiscard]] STagValue MakeValue (FRandom& Random, const SKey& Key)
{
	const auto literal = [] (FStringView Text) { return STagValue::FromLiteral(Text, false); };
	switch (Key.Type)
	{
		case ETagType::Int64:
		case ETagType::Double:
			return Chance(Random, 50u) ? STagValue::FromInt64(PickOne(Random, Ints)) : literal(PickOne(Random, Reals));
		case ETagType::Bool: return STagValue::FromBool(Chance(Random, 50u));
		case ETagType::Enum:
			return literal(PickOne(
				Random,
				{
					FStringView("Burst"), FStringView("auto"), FStringView("Scope"), FStringView("Grip"),
					FStringView("Barrel"), FStringView("2")
				}));
		case ETagType::AssetRef:
		{
			if (Chance(Random, 60u))
			{
				return literal(MakeReference(Random));
			}
			const FString part = PartPath(Pick(Random, PartCount));
			STagValue value;
			value.Type = ETagType::AssetRef;
			value.Bits = MakeAssetId64(SAssetId { Chance(Random, 50u) ? GuidOf(part) : FormerGuidOf(part), 0u }).Value;
			return value;
		}
		case ETagType::RowRef:
		{
			// By its text or by an id: of the row's key, of the key it had before, or the one it has.
			const uint32 table = PickOne(Random, RowTables);
			const uint32 row = Pick(Random, 10u);
			const FString key = Chance(Random, 75u) ? RowKey(row) : FString::Format("Old_{:02}", row);
			if (Chance(Random, 50u))
			{
				return literal(
					Chance(Random, 50u)
						? FString::Format("DataTable:Table_{:02}#{}", table, key)
						: FString::Format("{}#{}", TablePath(table), key));
			}
			STagValue value;
			value.Type = ETagType::RowRef;
			value.Bits = MakeAssetId64(SAssetId {
				Chance(Random, 60u) ? GuidOf(TablePath(table)) : FormerGuidOf(TablePath(table)),
				row % 9u == 2u && Chance(Random, 50u) ? 0x100u + row : MakeRowId(key)
			}).Value;
			return value;
		}
		case ETagType::None: return literal(PickOne(Random, AnyTypes));   // $Type
		default:
			if (Key.Name == FStringView("$Labels"))
			{
				return literal(PickOne(
					Random, { FStringView("boss"), FStringView("SÜSS"), FStringView("Rare"), FStringView("none") }));
			}
			if (Key.Name == FStringView("$Name") || Key.Name == FStringView("$PrimaryName"))
			{
				return literal(PickOne(
					Random,
					{
						FStringView("RIFLE_001"), FStringView("гвинтівка"), FStringView("rifle_"),
						FStringView("Hero_01"), FStringView("part_0"), FStringView("row_1"), FStringView("Row_04"),
						FStringView("Tile"), FStringView("Мушкет_004")
					}));
			}
			return STagValue::FromString(PickOne(Random, Texts));
	}
}

[[nodiscard]] SAssetQuery MakeNode (FRandom& Random, bool bRows, const STheme& Theme, uint32 Depth)
{
	SAssetQuery query;
	if (Chance(Random, Depth == 0u ? 85u : 25u))
	{
		(void)query.OfType(Theme.Types[Pick(Random, static_cast<uint32>(Theme.Types.size()))]);
	}
	for (uint32 i = Pick(Random, 3u); i > 0u; --i)
	{
		const SKey& key = Theme.Keys[Pick(Random, static_cast<uint32>(Theme.Keys.size()))];
		constexpr ECompare Ops[] = {
			ECompare::Eq, ECompare::Ne, ECompare::Lt, ECompare::Le, ECompare::Gt, ECompare::Ge
		};
		constexpr ECompare EqualityOps[] = { ECompare::Eq, ECompare::Ne, ECompare::Match };
		const bool bNumber = key.Type == ETagType::Int64 || key.Type == ETagType::Double;
		const bool bText = key.Type == ETagType::Name || key.Type == ETagType::String;
		const uint32 kind = Pick(Random, 100u);
		if (kind < 12u && key.Name != FStringView("$Type"))
		{
			(void)query.Where(key.Name, Chance(Random, 50u) ? ECompare::Exists : ECompare::Missing);
		}
		else if (kind < 25u)
		{
			(void)query.WhereIn(key.Name, std::vector<STagValue> { MakeValue(Random, key), MakeValue(Random, key) });
		}
		else if (bText && kind < 50u)
		{
			(void)query.Where(
				key.Name, Chance(Random, 50u) ? ECompare::Prefix : ECompare::Contains, MakeValue(Random, key));
		}
		else
		{
			(void)query.Where(
				key.Name, bNumber || bText ? PickOne(Random, Ops) : PickOne(Random, EqualityOps),
				MakeValue(Random, key));
		}
	}
	if (Chance(Random, 8u))
	{
		(void)(Chance(Random, 50u) ? query.WithLabel("BOSS") : query.WithoutLabel("rare"));
	}
	if (Chance(Random, 6u))
	{
		for (uint32 i = 0u; i < 4u; ++i)
		{
			const FString path = bRows ? TablePath(Pick(Random, TableCount))
				: Chance(Random, 50u) ? WeaponPath(Pick(Random, WeaponCount))
				: PartPath(Pick(Random, 12u));
			const uint32 row = Pick(Random, RowsPerTable);
			(void)query.WithId(SAssetId {
				Chance(Random, 30u) ? FormerGuidOf(path) : GuidOf(path),
				bRows ? MakeRowId(Chance(Random, 70u) ? RowKey(row) : FString::Format("Old_{:02}", row)) : 0u
			});
		}
	}
	if (bRows && Chance(Random, 40u))
	{
		const uint32 table = Pick(Random, TableCount);
		switch (Pick(Random, 6u))
		{
			case 5u: (void)query.RowsOf(FString::Format("{}#{}", TablePath(table), RowKey(3u))); break;   // a row is no table
			case 0u: (void)query.RowsOf(SAssetId { GuidOf(TablePath(table)), 0u }); break;
			case 1u: (void)query.RowsOf(TablePath(table)); break;
			case 2u: (void)query.RowsOf(FString::Format("table_{:02}", table)); break;
			case 3u: (void)query.RowsOf(FString::Format("DataTable:Набої_{:02}", table)); break;
			default: (void)query.RowsOf(FString::Format("DataTable:Table_{:02}", table)); break;
		}
	}
	if (!bRows && Chance(Random, 2u))
	{
		(void)query.InFolder("/Project/Kept");   // an editor scope
	}
	if (Depth < 2u && Chance(Random, 20u))
	{
		(void)query.AnyOf(std::vector<SAssetQuery> {
			MakeNode(Random, bRows, Theme, Depth + 1u), MakeNode(Random, bRows, Theme, Depth + 1u)
		});
	}
	return query;
}

[[nodiscard]] SAssetQuery MakeQuery (uint64 Seed)
{
	FRandom random(Seed);
	const bool bRows = Chance(random, 30u);
	const STheme theme = bRows ? STheme { RowKeys, RowTypes } : PickOne(random, Themes);
	SAssetQuery query = MakeNode(random, bRows, theme, 0u);
	query.Records = bRows ? ERecordScope::Rows : Chance(random, 5u) ? ERecordScope::SubAssets : ERecordScope::Assets;
	if (Chance(random, 60u))
	{
		(void)query.OrderBy(theme.Keys[Pick(random, static_cast<uint32>(theme.Keys.size()))].Name, Chance(random, 50u));
	}
	if (Chance(random, 30u))
	{
		(void)query.Limit(Pick(random, 40u), Chance(random, 50u) ? Pick(random, 20u) : 0u);
	}
	return query;
}


// ---- The comparison ----


struct SAnswer
{
	bool bCompiled = false;
	std::vector<uint64> Ids;
	uint32 Code = 0u;
	FString Message;

	bool operator== (const SAnswer& Other) const = default;
};


[[nodiscard]] SAnswer Ask (const SCatalogView& View, const ICatalog& Catalog, const SAssetQuery& Query)
{
	SAnswer answer;
	SDiagnostic error;
	if (Query.Records == ERecordScope::Rows)
	{
		std::vector<SRowKey> rows;
		answer.bCompiled = RunCatalogQuery(View, Catalog, Query, rows, error);
		for (const SRowKey& row : rows)
		{
			answer.Ids.push_back(row.Table.Value);
			answer.Ids.push_back(row.RowId);
		}
	}
	else
	{
		std::vector<SAssetId64> ids;
		answer.bCompiled = RunCatalogQuery(View, Catalog, Query, ids, error);
		for (const SAssetId64 id : ids)
		{
			answer.Ids.push_back(id.Value);
		}
	}
	answer.Code = answer.bCompiled ? 0u : error.Code;
	answer.Message = answer.bCompiled ? FString() : error.Message;
	return answer;
}

using FMembers = std::pair<bool, std::vector<uint64>>;

[[nodiscard]] FMembers MembersOf (const ICatalog& Catalog, SAssetId64 Owner, FStringView Bundle)
{
	FMembers members;
	members.first =
		Catalog.ForEachBundleMember(Owner, Bundle, [&members] (SAssetId64 Id) { members.second.push_back(Id.Value); });
	return members;
}

using FNames = std::vector<std::pair<FString, uint64>>;

[[nodiscard]] FNames NamesOf (const ICatalog& Catalog, FStringView Alias)
{
	FNames names;
	Catalog.ForEachPrimary(
		Alias, [&names] (FStringView Name, SAssetId64 Id) { names.emplace_back(FString(Name), Id.Value); });
	return names;
}

void QueryParityTest::CheckParity (ETarget Target, bool bPathLookup, uint32 Queries)
{
	WriteProject(bPathLookup);
	StartRegistry();
	ASSERT_FALSE(HasFatalFailure());
	const std::filesystem::path output = GetCookedDir(Tree->Tree.ProjectDir(), Target);
	Cook(Target, output);
	ASSERT_FALSE(HasFatalFailure());
	CCookedRegistry package;
	SDiagnostic mountError;
	ASSERT_TRUE(package.Mount(output / "Content", Target, &mountError)) << mountError.Message.CStr();
	EXPECT_EQ(package.HasPathLookup(), bPathLookup);

	const CRegistryCatalog dev(*Registry);
	const CRegistryView& records = Registry->Live();
	CStoredCookRules rules(Registry->GetRules(), Target);
	CCookMembers cookMembers(records, rules, false);
	SCatalogViewData built;
	BuildCatalogView(records, cookMembers, MakeCookedKeys(Registry->GetRules().GetCookedTags()), built);
	ASSERT_TRUE(built.Errors.empty());
	EXPECT_TRUE(test::IsSameView(built.View, *package.GetView()));
	std::unordered_set<uint64> shipped;
	for (const SCatalogTable& table : built.View.Types)
	{
		shipped.insert(table.Ids.begin(), table.Ids.end());
	}
	ASSERT_GT(shipped.size(), 250u);
	ASSERT_LT(shipped.size(), 330u) << "the rules leave some out";
	// The editor shows its own target's answers. For another target its names lead to every record, so what does not ship there
	// is taken out here.
	const bool bOwnTarget = Target == GetCurrentTarget();
	const SCatalogView& view = bOwnTarget ? *dev.GetView() : built.View;
	const auto ifShipped = [&shipped] (std::optional<SAssetId64> Id)
	{
		return Id && shipped.contains(Id->Value) ? Id : std::nullopt;
	};

	uint32 answered = 0u;
	uint32 refused = 0u;
	uint32 failures = 0u;
	for (uint32 q = 0u; q < Queries && failures < 5u; ++q)
	{
		const SAssetQuery query = MakeQuery(BaseSeed + q);
		const SAnswer expected = Ask(view, dev, query);
		const SAnswer actual = Ask(*package.GetView(), package, query);
		answered += expected.bCompiled && !expected.Ids.empty() ? 1u : 0u;
		refused += expected.Code == Cook004 ? 1u : 0u;
		if (!(expected == actual))
		{
			++failures;
			const auto describe = [&dev] (const SAnswer& Answer)
			{
				FString text =
					FString::Format("{}{} ids:", Answer.bCompiled ? "" : Answer.Message + ", ", Answer.Ids.size());
				for (size_t i = 0u; i < std::min<size_t>(Answer.Ids.size(), 12u); ++i)
				{
					text += ' ';
					dev.GetDebugName(SAssetId64 { Answer.Ids[i] }, text);
				}
				return text;
			};
			ADD_FAILURE() << "query " << q << ": `" << query.Describe().CStr()
				<< "`\nin dev: " << describe(expected).CStr()
				<< "\nin the package: " << describe(actual).CStr();
		}
	}
	// What a query's results and the log call an asset.
	for (const uint64 id : shipped)
	{
		FString inDev;
		FString inPackage;
		dev.GetDebugName(SAssetId64 { id }, inDev);
		package.GetDebugName(SAssetId64 { id }, inPackage);
		ASSERT_EQ(inDev, inPackage);
	}
	EXPECT_GT(answered, Queries / 4u) << "the queries find something";
	EXPECT_GT(refused, Queries / 50u);

	// Every key of every type, read of every asset, of what does not ship too.
	uint32 values = 0u;
	std::vector<SAssetId64> primaries;
	records.ForEachRecord([&] (SRecordId Record)
	{
		SAssetData data;
		ASSERT_TRUE(records.GetRecord(Record, data));
		SPrimaryAssetId devName;
		SPrimaryAssetId packageName;
		const bool bPrimary = dev.GetPrimaryId(data.Id64, devName);
		if (bPrimary)
		{
			primaries.push_back(data.Id64);
		}
		EXPECT_EQ(package.GetPrimaryId(data.Id64, packageName), bPrimary && shipped.contains(data.Id64.Value))
			<< FString(data.MountPath).CStr();
		EXPECT_TRUE(!shipped.contains(data.Id64.Value) || (packageName == devName && packageName.Name == devName.Name))
			<< FString(data.MountPath).CStr();
		for (const auto& [type, keys] : std::initializer_list<std::pair<reflect::TypeId, std::span<const SKey>>> {
			{ Types.Weapon, WeaponKeys },
			{ Types.Character, CharacterKeys },
			{ test::CScopedTestTypes::Find<query_parity::SOutfit>(), OutfitKeys },
			{ reflect::core_types::Get().Texture, TextureKeys }
		})
		{
			for (const SKey& key : keys)
			{
				const reflect::TypeId recordType = type;
				const auto read =
					[&] (const SCatalogView& View, const ICatalog& Catalog, STagValue& Out, SDiagnostic& Error)
				{
					return ReadCatalogTag(View, Catalog, data.Id64, recordType, key.Name, Out, Error);
				};
				STagValue devValue;
				STagValue packageValue;
				SDiagnostic devError;
				SDiagnostic packageError;
				const bool bHas = read(view, dev, devValue, devError);
				values += bHas ? 1u : 0u;
				EXPECT_EQ(read(*package.GetView(), package, packageValue, packageError), bHas)
					<< key.Name.GetData() << " of " << FString(data.MountPath).CStr();
				EXPECT_TRUE(
					packageValue.Type == devValue.Type && packageValue.Bits == devValue.Bits
					&& packageValue.Text == devValue.Text)
					<< key.Name.GetData() << " of " << FString(data.MountPath).CStr();
				EXPECT_EQ(packageError.Message, devError.Message);
			}
		}
	});
	EXPECT_GT(values, 800u);

	// Bundles: what the editor lists for its own target; for another, the members it lists and the ones it says it leaves out,
	// without what does not ship there.
	uint32 memberCount = 0u;
	uint32 omittedCount = 0u;
	for (const SAssetId64 owner : primaries)
	{
		for (const FStringView bundle :
			{ FStringView("UI"), FStringView("world"), FStringView("Voice"), FStringView("Nope") })
		{
			FMembers expected = MembersOf(dev, owner, bundle);
			std::vector<uint64> omitted;
			dev.ForEachOmittedBundleMember(owner, bundle, [&omitted] (SAssetId64 Id) { omitted.push_back(Id.Value); });
			omittedCount += static_cast<uint32>(omitted.size());
			if (!bOwnTarget)
			{
				expected.second.insert(expected.second.end(), omitted.begin(), omitted.end());
				std::erase_if(expected.second, [&shipped] (uint64 Id) { return !shipped.contains(Id); });
				std::sort(expected.second.begin(), expected.second.end());
			}
			memberCount += static_cast<uint32>(expected.second.size());
			EXPECT_EQ(MembersOf(package, owner, bundle), shipped.contains(owner.Value) ? expected : FMembers())
				<< FString(bundle).CStr();
		}
	}
	EXPECT_GT(memberCount, 200u);
	EXPECT_GT(omittedCount, 4u);

	// Primary names. The list of another target is made from the records.
	for (const FStringView alias : {
		FStringView("TestWeapon"), FStringView("testcharacter"), FStringView("TestOutfit"), FStringView("DataTable"),
		FStringView("Nope")
	})
	{
		FNames expected = bOwnTarget ? NamesOf(dev, alias) : FNames();
		for (const SAssetId64 id : primaries)
		{
			SPrimaryAssetId name;
			if (!bOwnTarget && shipped.contains(id.Value) && dev.GetPrimaryId(id, name)
				&& FindPrimaryAlias(alias) == name.AliasId)
			{
				expected.emplace_back(name.Name, id.Value);
			}
		}
		if (!bOwnTarget)
		{
			std::sort(expected.begin(), expected.end(), [] (const auto& A, const auto& B)
			{
				const FString a = A.first.FoldCase();
				const FString b = B.first.FoldCase();
				return a != b ? a < b : A.second < B.second;
			});
		}
		EXPECT_EQ(NamesOf(package, alias), expected) << FString(alias).CStr();
		EXPECT_EQ(expected.empty(), alias == "Nope");
	}
	std::set<std::pair<FString, FString>> asked = {
		{ "TestWeapon", "Shared" },
		{ "TestWeapon", "Nope" },
		{ "DataTable", "" },
		{ "Nope", "Table_01" }
	};
	uint32 formerNames = 0u;
	uint32 ledgerNames = 0u;
	uint32 beatenNames = 0u;
	for (const SAssetId64 id : primaries)
	{
		SPrimaryAssetId name;
		ASSERT_TRUE(dev.GetPrimaryId(id, name));
		const FString alias(GetPrimaryAliasName(name.AliasId));
		asked.emplace(alias, name.Name);
		asked.emplace(alias.FoldCase(), name.Name.FoldCase());
		records.ForEachFormerName(*records.Find(id), [&] (FStringView Name, EFormerNameSource Source, bool bResolves)
		{
			asked.emplace(alias, FString(Name));
			++formerNames;
			ledgerNames += Source == EFormerNameSource::Ledger && bResolves ? 1u : 0u;
			beatenNames += Source == EFormerNameSource::Ledger && !bResolves ? 1u : 0u;
		});
	}
	EXPECT_GT(formerNames, 80u);
	EXPECT_GT(ledgerNames, 5u);
	EXPECT_GT(beatenNames, 5u) << "another weapon's meta has the name";
	uint32 foundNames = 0u;
	for (const auto& [alias, name] : asked)
	{
		const std::optional<SAssetId64> expected = ifShipped(dev.ResolvePrimary(alias, name));
		foundNames += expected ? 1u : 0u;
		EXPECT_EQ(package.ResolvePrimary(alias, name), expected) << alias.CStr() << ":" << name.CStr();
	}
	EXPECT_GT(foundNames, 200u);

	// Rows by their keys, their former keys and keys no row has; and the parts and the tables by the GUIDs of what was consolidated
	// into them.
	uint32 formerRows = 0u;
	uint32 olderRows = 0u;
	uint32 mergedRows = 0u;
	uint32 deadRows = 0u;
	for (uint32 t = 0u; t < TableCount; ++t)
	{
		const SAssetId64 table = IdOf(TablePath(t));
		for (uint32 r = 0u; r < RowsPerTable + 1u; ++r)
		{
			for (const FString& key : { RowKey(r), FString::Format("Old_{:02}", r), RowKey(r).FoldCase() })
			{
				const std::optional<SAssetId64> row = dev.ResolveRow(table, key);
				EXPECT_EQ(package.ResolveRow(table, key), shipped.contains(table.Value) ? row : std::nullopt)
					<< t << " " << key.CStr();
				EXPECT_EQ(
					row.has_value(),
					!IsEmptyTable(t) && r < RowsPerTable
						&& (key == RowKey(r) || (key.StartsWith("Old") && r % 7u == 1u)))
					<< t << " " << key.CStr();
				if (row)
				{
					// Also of the two rows that swapped their keys, where each one's id is the one the other's key gives.
					const SAssetId64 inPackage = package.ResolveAlias(*row);
					EXPECT_TRUE(!inPackage.IsValid() || inPackage == *row)
						<< "the id of row " << key.CStr() << " of table " << t << " leads to another row";
				}
				const FString path = FString::Format("{}#{}", TablePath(t), key);
				if (bPathLookup)
				{
					EXPECT_EQ(
						package.ResolvePath(path), shipped.contains(table.Value) ? dev.ResolvePath(path) : std::nullopt)
						<< path.CStr();
				}
			}
			for (const uint64 sub : {
				MakeRowId(RowKey(r)),
				MakeRowId(FString::Format("Old_{:02}", r)),
				static_cast<uint64>(0x100u + r),
				uint64 { 0u }
			})
			{
				const SAssetId64 former = MakeAssetId64(SAssetId { FormerGuidOf(TablePath(t)), sub });
				const SAssetId64 expected = shipped.contains(table.Value) ? dev.ResolveAlias(former) : SAssetId64 {};
				// The asset before that one, which the ledger names as a whole alone: its rows went into that one's, and with them on.
				const SAssetId64 older = MakeAssetId64(SAssetId { OlderGuidOf(TablePath(t)), sub });
				const SAssetId64 expectedOlder =
					shipped.contains(table.Value) ? dev.ResolveAlias(older) : SAssetId64 {};
				olderRows += expectedOlder.IsValid() ? 1u : 0u;
				if (!IsEmptyTable(t))
				{
					EXPECT_EQ(expectedOlder, expected) << "row " << r << " (" << sub << ") of table " << t;
				}
				if (r == MergedRow && sub == MakeRowId(RowKey(MergedRow)) && expected.IsValid())
				{
					++mergedRows;
					EXPECT_EQ(
						expected, MakeAssetId64(SAssetId { GuidOf(TablePath(t)), MakeRowId(RowKey(MergedIntoRow)) }))
						<< TablePath(t).CStr();
				}
				EXPECT_EQ(package.ResolveAlias(older), expectedOlder)
					<< "row " << r << " (" << sub << ") of what became the table that became " << TablePath(t).CStr();
				if (r == kDeadRow && sub == MakeRowId(RowKey(kDeadRow)) && expected.IsValid())
				{
					++deadRows;
					EXPECT_EQ(expected, MakeAssetId64(SAssetId { GuidOf(TablePath(t)), sub })) << TablePath(t).CStr();
				}
				formerRows += expected.IsValid() && sub != 0u ? 1u : 0u;
				EXPECT_EQ(package.ResolveAlias(former), expected)
					<< "row " << r << " (" << sub << ") of the table that became " << TablePath(t).CStr();
				if (sub == 0u || !HasTaggedRows(t))
				{
					continue;
				}
				// The rows that a query finds by the id: none, or the one that it leads to, one of the same table.
				const SAssetQuery byId = SAssetQuery()
					.OfType("ManagerTest.AmmoRow")
					.WithId(SAssetId { FormerGuidOf(TablePath(t)), sub })
					.Scope(ERecordScope::Rows);
				const std::vector<uint64> found = Ask(view, dev, byId).Ids;
				EXPECT_EQ(Ask(*package.GetView(), package, byId).Ids, found)
					<< "row " << r << " (" << sub << ") of " << TablePath(t).CStr();
				ASSERT_EQ(found.size(), expected.IsValid() ? 2u : 0u)
					<< "row " << r << " (" << sub << ") of " << TablePath(t).CStr();
				if (!found.empty())
				{
					EXPECT_EQ(found[0], table.Value);
					EXPECT_EQ(MakeAssetId64(SAssetId { GuidOf(TablePath(t)), found[1] }), expected)
						<< "row " << r << " (" << sub << ") of " << TablePath(t).CStr();
				}
			}
		}
	}
	EXPECT_GT(formerRows, 100u);
	EXPECT_GT(olderRows, 100u);
	EXPECT_GT(mergedRows, 0u);
	EXPECT_GT(deadRows, 5u);
	// A row by its table's path is the row by its table's name: the same answer, and the same words where there is none.
	uint32 namedRows = 0u;
	for (const uint32 t : { RowTables[0], RowTables[1], 3u, 9u, 12u, 22u })
	{
		for (uint32 r = 0u; r < RowsPerTable + 1u; ++r)
		{
			for (const FString& key : { RowKey(r), FString::Format("Old_{:02}", r) })
			{
				const auto ask = [&key] (const SCatalogView& View, const ICatalog& Catalog, const FString& Table)
				{
					SAnswer answer = Ask(View, Catalog,
						SAssetQuery()
							.OfType("ParityTest.Outfit")
							.Where(
								"Rounds", ECompare::Eq,
								STagValue::FromLiteral(FString::Format("{}#{}", Table, key), false)));
					answer.Message = answer.Message.Replace(Table, "T");
					return answer;
				};
				const FString path = TablePath(t);
				const SAnswer byPath = ask(view, dev, path);
				namedRows += static_cast<uint32>(byPath.Ids.size());
				EXPECT_TRUE(ask(*package.GetView(), package, path) == byPath)
					<< path.CStr() << "#" << key.CStr() << ": " << byPath.Message.CStr();
				if (bPathLookup)
				{
					const FString name = FString::Format("DataTable:Table_{:02}", t);
					EXPECT_TRUE(ask(view, dev, name) == byPath)
						<< path.CStr() << "#" << key.CStr() << ": " << byPath.Message.CStr();
				}
				else
				{
					EXPECT_EQ(byPath.Code, Cook004);
				}
			}
		}
	}
	EXPECT_EQ(namedRows > 0u, bPathLookup);
	for (uint32 i = 0u; i < PartCount; ++i)
	{
		for (const SGuid& guid : { GuidOf(PartPath(i)), FormerGuidOf(PartPath(i)) })
		{
			const SAssetId64 id = MakeAssetId64(SAssetId { guid, 0u });
			EXPECT_EQ(package.ResolveAlias(id), ifShipped(dev.ResolveAlias(id)).value_or(SAssetId64 {}))
				<< PartPath(i).CStr();
		}
	}
	EXPECT_FALSE(shipped.contains(IdOf(PartPath(HiddenPart)).Value));
	EXPECT_TRUE(shipped.contains(IdOf(PartPath(HeirPart)).Value));
}
}


TEST_F(QueryParityTest, APackageWithARendererAnswersAsTheEditor)
{
	CheckParity(ETarget::Win64_D3D12, true, 5000u);
}

TEST_F(QueryParityTest, AHeadlessPackageAnswersAsTheEditor)
{
	CheckParity(ETarget::Win64_Headless, true, 5000u);
}

TEST_F(QueryParityTest, APackageWithoutPathsRefusesTheQueriesTheEditorRefuses)
{
	CheckParity(GetCurrentTarget(), false, 1000u);
}

TEST_F(QueryParityTest, TwoCooksEachFromItsOwnScanAndEmptyDdcWriteTheSameRegistry)
{
	WriteProject(true);
	std::vector<uint8> registries[2];
	for (const uint32 cook : { 0u, 1u })
	{
		StartRegistry();
		ASSERT_FALSE(HasFatalFailure());
		const std::filesystem::path output = Tree->Tree.Root / FString::Format("Cook {}", cook).ToPath();
		Cook(ETarget::Win64_Headless, output);
		ASSERT_FALSE(HasFatalFailure());
		registries[cook] = platform::ReadFileBytes(output / "Content" / CookedRegistryFileName.ToPath())
			.value_or(std::vector<uint8>());
	}
	ASSERT_FALSE(registries[0].empty());
	EXPECT_EQ(registries[0], registries[1]);
}
#endif
