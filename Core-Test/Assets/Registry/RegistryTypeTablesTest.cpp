// The registry on reflected types (design §5.2, §5.3, §6.2, §6.7; M5 piece F5): records carry a reflected type and an asset
// type, their tags live in one table per reflected type whose TagSchemaHash decides whether that type is gathered again
// after a module load (a key, a default, an enum's values, and for a type with functions the module's build), snapshots
// and journals store type names and remap them by name in a process that numbers types differently, and the names of a
// module this process lacks keep their records' tags pending until the module registers them. The tests run at store
// level on synthetic upserts whose types are Core-TestGame's (a real game DLL, Debug and Development) or this file's own
// (CScopedTestTypes, every configuration).
#include <gtest/gtest.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <optional>
#include <thread>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Registry/AssetRegistryTestAccess.h"
#include "Assets/Registry/CodeStampTestUtils.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Vcs/GitTestUtils.h"
#include "Reflect/ScopedTestTypes.h"
#include "TestGame/TestGame.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRef.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetTypes.h"
#include "Assets/Registry/Journal.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Registry/Snapshot.h"
#include "Engine/Engine.h"
#include "Engine/GameModule.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Module.h"
#include "Platform/ModuleRelease.h"
#include "Platform/Platform.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::registry_test;


// ---------------- Types of this file (every configuration) ----------------


namespace stamptest
{
struct SStampedWeapon
{
	int32 Damage = 10;
};


struct SPlainGadget
{
	int32 Charges = 3;
};


int64 ComputeTwice (const SStampedWeapon& Weapon)
{
	return static_cast<int64>(Weapon.Damage) * 2;
}

enum class EOrderA : uint8
{
	Red,
	Green
};

enum class EOrderB : uint8
{
	Green,
	Red
};


struct SPaintA
{
	EOrderA Color = EOrderA::Red;
};


struct SPaintB
{
	EOrderB Color = EOrderB::Green;
};


// One type in two builds whose keys come in the other order (a field moved): a table made under one keeps its order.
struct SOrderedA
{
	int32 Damage = 10;
	int32 Speed = 1;
};


struct SOrderedB
{
	int32 Speed = 1;
	int32 Damage = 10;
};


// Three keys, for tables whose records carry only some of them; and a Plain type, whose fields are no keys at all.
struct SKeyed
{
	int32 Alpha = 1;
	int32 Beta = 2;
	int32 Gamma = 3;
};


struct SKeyless
{
	int32 Hidden = 0;
};
}


FRT_DECLARE_TYPE(stamptest::SStampedWeapon, "StampTest.Weapon");
FRT_DECLARE_TYPE(stamptest::SPlainGadget, "StampTest.Gadget");
FRT_REFLECT_STRUCT(stamptest::SStampedWeapon, meta::DataAsset, meta::ComputedTag<&stamptest::ComputeTwice>("Twice"))
	FRT_FIELD(Damage)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(stamptest::SPlainGadget, meta::DataAsset)
	FRT_FIELD(Charges)
FRT_REFLECT_END()

FRT_DECLARE_ENUM_REFLECTION(
	stamptest::EOrderA,
	FRT_ENUM_ENTRY(stamptest::EOrderA, Red),
	FRT_ENUM_ENTRY(stamptest::EOrderA, Green));
FRT_DECLARE_ENUM_REFLECTION(
	stamptest::EOrderB,
	FRT_ENUM_ENTRY(stamptest::EOrderB, Green),
	FRT_ENUM_ENTRY(stamptest::EOrderB, Red));
FRT_DECLARE_TYPE(stamptest::EOrderA, "StampTest.Color");
FRT_DECLARE_TYPE(stamptest::EOrderB, "StampTest.Color");
FRT_DECLARE_TYPE(stamptest::SPaintA, "StampTest.Paint");
FRT_DECLARE_TYPE(stamptest::SPaintB, "StampTest.Paint");
FRT_DECLARE_TYPE(stamptest::SOrderedA, "StampTest.Ordered");
FRT_DECLARE_TYPE(stamptest::SOrderedB, "StampTest.Ordered");
FRT_REFLECT_STRUCT(stamptest::SOrderedA, meta::DataAsset)
	FRT_FIELD(Damage)
	FRT_FIELD(Speed)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(stamptest::SOrderedB, meta::DataAsset)
	FRT_FIELD(Speed)
	FRT_FIELD(Damage)
FRT_REFLECT_END()
FRT_DECLARE_TYPE(stamptest::SKeyed, "StampTest.Keyed");
FRT_DECLARE_TYPE(stamptest::SKeyless, "StampTest.Keyless");
FRT_REFLECT_STRUCT(stamptest::SKeyed, meta::DataAsset)
	FRT_FIELD(Alpha)
	FRT_FIELD(Beta)
	FRT_FIELD(Gamma)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(stamptest::SKeyless)
	FRT_FIELD(Hidden)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(stamptest::SPaintA, meta::DataAsset)
	FRT_FIELD(Color)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(stamptest::SPaintB, meta::DataAsset)
	FRT_FIELD(Color)
FRT_REFLECT_END()


// One data asset type and one row type in two builds: the second renames both, keeping the old names as FormerTypeNames.
namespace renametest
{
struct SCrate
{
	int32 Size = 1;
};


struct SBox
{
	int32 Size = 1;
};


struct SRowOld
{
	int32 Count = 1;
};


struct SRowNew
{
	int32 Count = 1;
};
}


FRT_DECLARE_TYPE(renametest::SCrate, "RenameTest.Crate");
FRT_DECLARE_TYPE(renametest::SBox, "RenameTest.Box");
FRT_DECLARE_TYPE(renametest::SRowOld, "RenameTest.Row");
FRT_DECLARE_TYPE(renametest::SRowNew, "RenameTest.Line");
FRT_REFLECT_STRUCT(renametest::SCrate, meta::DataAsset)
	FRT_FIELD(Size)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(renametest::SBox, meta::DataAsset, meta::FormerTypeNames("RenameTest.Crate"))
	FRT_FIELD(Size)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(renametest::SRowOld, meta::TableRow)
	FRT_FIELD(Count)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(renametest::SRowNew, meta::TableRow, meta::FormerTypeNames("RenameTest.Row"))
	FRT_FIELD(Count)
FRT_REFLECT_END()


// A loadout whose reference wants a weapon, for an expected type a process without the types cannot keep (REF003).
namespace expecttest
{
struct SWeapon
{
	int32 Damage = 1;
};


struct SArmor
{
	int32 Armor = 1;
};


struct SLoadout
{
	assets::TSoftAssetRef<SWeapon> Primary;
};
}


FRT_DECLARE_TYPE(expecttest::SWeapon, "ExpectTest.Weapon");
FRT_DECLARE_TYPE(expecttest::SArmor, "ExpectTest.Armor");
FRT_DECLARE_TYPE(expecttest::SLoadout, "ExpectTest.Loadout");
FRT_REFLECT_STRUCT(expecttest::SWeapon, meta::DataAsset)
	FRT_FIELD(Damage)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(expecttest::SArmor, meta::DataAsset)
	FRT_FIELD(Armor)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(expecttest::SLoadout, meta::DataAsset)
	FRT_FIELD(Primary)
FRT_REFLECT_END()


// The same pair again under names no other test registers, for the in-process rename (a released type renamed from a
// name keeps that name's TypeId, so the pair above, which other tests rename first, would not rebind here).
namespace rebindtest
{
struct SBarrel
{
	int32 Size = 1;
};


struct SCask
{
	int32 Size = 1;
};


struct SRowOld
{
	int32 Count = 1;
};


struct SRowNew
{
	int32 Count = 1;
};
}


FRT_DECLARE_TYPE(rebindtest::SBarrel, "RebindTest.Barrel");
FRT_DECLARE_TYPE(rebindtest::SCask, "RebindTest.Cask");
FRT_DECLARE_TYPE(rebindtest::SRowOld, "RebindTest.Row");
FRT_DECLARE_TYPE(rebindtest::SRowNew, "RebindTest.Line");
FRT_REFLECT_STRUCT(rebindtest::SBarrel, meta::DataAsset)
	FRT_FIELD(Size)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(rebindtest::SCask, meta::DataAsset, meta::FormerTypeNames("RebindTest.Barrel"))
	FRT_FIELD(Size)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(rebindtest::SRowOld, meta::TableRow)
	FRT_FIELD(Count)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(rebindtest::SRowNew, meta::TableRow, meta::FormerTypeNames("RebindTest.Row"))
	FRT_FIELD(Count)
FRT_REFLECT_END()


namespace
{
platform::SCodeStamp MakeStamp (uint8 Seed)
{
	platform::SCodeStamp stamp;
	for (uint32 i = 0u; i < sizeof(stamp.Bytes); ++i)
	{
		stamp.Bytes[i] = static_cast<uint8>(Seed + i);
	}
	return stamp;
}

// /Project alone: what a snapshot of /Project loads back, so dumps compare whole.
SRegistryDelta MakeProjectMountDelta ()
{
	SRegistryDelta delta;
	delta.Mounts.push_back(MakeMount("Project", ProjectMountId));
	return delta;
}

// A record of a data asset type with its file.
void AddDataAsset (SRegistryDelta& Delta, FStringView Path, reflect::TypeId Type, std::vector<STagDecl> Tags = {})
{
	Delta.FileUpserts.push_back(MakeFile(Path));
	SRecordUpsert record = MakeRecord(Path, Type, "Document");
	record.AssetType = EAssetTypeIndex::DataAsset;
	record.Tags = std::move(Tags);
	Delta.RecordUpserts.push_back(std::move(record));
}

// The keys of a type's table in the view, by name.
std::vector<FString> TableKeys (const CRegistryView& View, reflect::TypeId Type)
{
	std::vector<FString> names;
	const SRegistryTables& tables = GetTables(View);
	if (const CTypeTable* table = FindTypeTable(tables, Type); table != nullptr)
	{
		for (const STagKeyDesc& key : table->Keys)
		{
			names.emplace_back(tables.Names.Get(key.NameId));
		}
	}
	return names;
}

std::optional<int64> GetIntTag (const CRegistryView& View, FStringView Path, FStringView Key)
{
	STagValue value;
	return View.GetTag(FindRecord(View, Path), Key, value) ? std::optional<int64>(value.AsInt64()) : std::nullopt;
}

ERecordFlags GetFlags (const CRegistryView& View, FStringView Path)
{
	SAssetData data;
	return View.GetRecord(FindRecord(View, Path), data) ? data.Flags : ERecordFlags {};
}

reflect::TypeId GetType (const CRegistryView& View, FStringView Path)
{
	SAssetData data;
	return View.GetRecord(FindRecord(View, Path), data) ? data.Type : reflect::InvalidTypeId;
}


// A scratch directory of the test's own (a non-ASCII name), removed with the object.
struct SScratchDir
{
	explicit SScratchDir (FStringView Name)
		: Path(
			std::filesystem::temp_directory_path()
			/ FString::Format("FRT {} {}", Name, platform::GetCurrentProcessId()).ToPath())
	{
		std::error_code ec;
		std::filesystem::remove_all(Path, ec);
		std::filesystem::create_directories(Path, ec);
	}

	~SScratchDir ()
	{
		std::error_code ec;
		std::filesystem::remove_all(Path, ec);
	}

	std::filesystem::path Path;
};


// The view's /Project written to File as a snapshot and loaded into Into (LoadSnapshots: bulk adoption, or the replay
// when a type name does not resolve); the load's report in OutReport.
::testing::AssertionResult RoundTrip (
	const CRegistryView& View,
	CRegistryStore& Into,
	const std::filesystem::path& File,
	SSnapshotFileReport* OutReport = nullptr)
{
	const SGuid projectId = *SGuid::Parse("5d2b7e1c9a8f4c3db6e0a1f2c3d4e5f6");
	const MountId mounts[] = { ProjectMountId };
	FString error;
	if (!WriteSnapshot(View, mounts, File, projectId, 0u, &error))
	{
		return ::testing::AssertionFailure() << "write: " << error.CStr();
	}
	const SSnapshotSource sources[] = { SSnapshotSource { File, projectId, false, 0u } };
	const std::vector<SMountUpsert> mountRows = MakeProjectMountDelta().Mounts;
	const SSnapshotLoadResult load = LoadSnapshots(Into, sources, mountRows);
	if (load.Files.size() != 1u || load.Files[0].State != ESnapshotFileState::Loaded)
	{
		return ::testing::AssertionFailure()
			<< "not loaded: " << (load.Files.empty() ? "no report" : load.Files[0].Message.CStr());
	}
	if (OutReport != nullptr)
	{
		*OutReport = load.Files[0];
	}
	return ::testing::AssertionSuccess();
}
}


// ---------------- Asset type and reflected type ----------------

TEST(RegistryTypeTablesTest, ARecordCarriesItsReflectedTypeAndItsAssetTypeAndTheDumpNamesBothOnlyWhenTheyDiffer)
{
	const test::CScopedTestTypes types { test::TypeDescOf<stamptest::SPlainGadget>() };
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId gadget = test::CScopedTestTypes::Find<stamptest::SPlainGadget>();
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	AddTexture(delta, "/Project/Rock.png");
	AddDataAsset(delta, "/Project/Data/Box.frt", gadget, { MakeIntTag("Charges", 5) });
	// No asset type given: the reflected type's default (its own name for a Core type, frt.DataAsset for a data asset).
	SRecordUpsert implicitGadget = MakeRecord("/Project/Data/Crate.frt", gadget, "Document");
	delta.FileUpserts.push_back(MakeFile("/Project/Data/Crate.frt"));
	delta.RecordUpserts.push_back(implicitGadget);
	store.Commit(std::move(delta));

	const CRegistryView& view = store.Live();
	SAssetData rock;
	ASSERT_TRUE(view.GetRecord(FindRecord(view, "/Project/Rock.png"), rock));
	EXPECT_EQ(rock.Type, reflect::core_types::Get().Texture);
	EXPECT_EQ(rock.AssetType, EAssetTypeIndex::Texture);
	SAssetData box;
	ASSERT_TRUE(view.GetRecord(FindRecord(view, "/Project/Data/Box.frt"), box));
	EXPECT_EQ(box.Type, gadget);
	EXPECT_EQ(box.AssetType, EAssetTypeIndex::DataAsset);
	SAssetData crate;
	ASSERT_TRUE(view.GetRecord(FindRecord(view, "/Project/Data/Crate.frt"), crate));
	EXPECT_EQ(crate.AssetType, EAssetTypeIndex::DataAsset);
	EXPECT_EQ(GetIntTag(view, "/Project/Data/Box.frt", "Charges"), 5);
	EXPECT_EQ(TableKeys(view, gadget), (std::vector<FString> { "Charges" }));

	const FString dump = Dump(view);
	EXPECT_TRUE(dump.View().Contains("type=frt.Texture importer=Texture")) << dump.CStr();
	EXPECT_TRUE(dump.View().Contains("type=StampTest.Gadget assetType=frt.DataAsset importer=Document")) << dump.CStr();
	EXPECT_FALSE(dump.View().Contains("assetType=frt.Texture")) << "equal names print once, so every M4 golden stays";
}

TEST(RegistryTypeTablesTest, AnEdgesExpectedTypeAndANameTargetSurviveTheSnapshotAndTheJournal)
{
	const std::filesystem::path dir = std::filesystem::temp_directory_path()
		/ FString::Format("FRT Типи {} {}", platform::GetCurrentProcessId(), "edges").ToPath();
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	CRegistryStore store;
	SRegistryDelta delta = MakeProjectMountDelta();
	AddTexture(delta, "/Project/Rock.png");
	delta.FileUpserts.push_back(MakeFile("/Project/Rock.mat"));
	SRecordUpsert material = MakeRecord("/Project/Rock.mat", reflect::core_types::Get().Material, "Material.Legacy");
	SEdgeDecl typed = MakePathEdge("/Project/Rock.png", EDepFlags::Hard | EDepFlags::Declared, "Albedo");
	typed.ExpectedType = reflect::core_types::Get().Texture;
	material.Edges.push_back(typed);
	SEdgeDecl named;
	named.TargetName = "DataTable:Ammo#Rifle556";
	named.Flags = EDepFlags::Row | EDepFlags::Declared;
	named.FieldPath = "Ammo";
	material.Edges.push_back(named);
	delta.RecordUpserts.push_back(material);

	// The journal's bytes carry both, by name.
	std::vector<uint8> bytes;
	EncodeRegistryDelta(delta, bytes);
	const std::optional<SRegistryDelta> decoded = DecodeRegistryDelta(bytes);
	ASSERT_TRUE(decoded.has_value());
	const SRecordUpsert& again = decoded->RecordUpserts.back();
	ASSERT_EQ(again.Edges.size(), 2u);
	EXPECT_EQ(again.Edges[0].ExpectedType, reflect::core_types::Get().Texture);
	EXPECT_EQ(again.Edges[1].TargetName, "DataTable:Ammo#Rifle556");
	EXPECT_EQ(again.AssetType, EAssetTypeIndex::Material);

	store.Commit(std::move(delta));
	const auto check = [] (const CRegistryView& View)
	{
		const std::vector<SDependencyView> edges = GetDependencies(View, FindRecord(View, "/Project/Rock.mat"));
		ASSERT_EQ(edges.size(), 2u);
		uint32 found = 0u;
		for (const SDependencyView& edge : edges)
		{
			if (edge.bNameTarget)
			{
				EXPECT_EQ(edge.TargetPath, "DataTable:Ammo#Rifle556");
				EXPECT_TRUE(HasAnyFlags(edge.Flags, EDepFlags::Unresolved)) << "names resolve with the query piece";
				++found;
			}
			else
			{
				EXPECT_EQ(edge.ExpectedType, reflect::core_types::Get().Texture);
				EXPECT_FALSE(HasAnyFlags(edge.Flags, EDepFlags::Unresolved));
				++found;
			}
		}
		EXPECT_EQ(found, 2u);
	};
	check(store.Live());

	const std::filesystem::path path = dir / "AssetRegistry.snapshot";
	const SGuid projectId = SGuid::NewRandom();
	const MountId mounts[] = { ProjectMountId };
	FString error;
	ASSERT_TRUE(WriteSnapshot(store.Live(), mounts, path, projectId, 0u, &error)) << error.CStr();
	CRegistryStore loaded;
	const SSnapshotSource sources[] = { SSnapshotSource { path, projectId, false, 0u } };
	const std::vector<SMountUpsert> mountUpserts = MakeMountsDelta().Mounts;
	const SSnapshotLoadResult load = LoadSnapshots(loaded, sources, mountUpserts);
	ASSERT_EQ(load.Files.size(), 1u);
	EXPECT_TRUE(load.Files[0].DroppedSections.empty());
	check(loaded.Live());
	EXPECT_EQ(Dump(loaded.Live()), Dump(store.Live()));
	std::filesystem::remove_all(dir, ec);
}


TEST(RegistryTypeTablesTest, AnEntryWhoseTypeWasRenamedDecodesLoadedThroughRedirectFromTheSnapshotAndTheJournal)
{
	// A snapshot and a journal store type names. Read in a process where the type is renamed (the stored name is one of
	// its FormerTypeNames), the entry keeps its tags and its record decodes LoadedThroughRedirect, as an Analyze through the
	// old name marks it (is:redirected, resave --redirected): the record of a renamed type, and the record owning a
	// sub-entry of a renamed row type, but not that sub-entry (the gatherer flags no row: DocumentImporterTest's
	// ATableReadThroughARenamedRowTypeIsLoadedThroughRedirectOnItsRecordAlone), so a scan and a reload agree. The flag is
	// stored like any other, so it survives later snapshots until the file is saved again.
	const std::filesystem::path dir = std::filesystem::temp_directory_path()
		/ FString::Format("FRT Типи {} {}", platform::GetCurrentProcessId(), "redirect").ToPath();
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	const std::filesystem::path path = dir / "AssetRegistry.snapshot";
	const SGuid projectId = SGuid::NewRandom();
	const MountId mounts[] = { ProjectMountId };
	std::vector<uint8> journal;
	{
		const test::CScopedTestTypes old {
			test::TypeDescOf<renametest::SCrate>(), test::TypeDescOf<renametest::SRowOld>()
		};
		ASSERT_TRUE(old.IsRegistered());
		CRegistryStore store;
		SRegistryDelta delta = MakeProjectMountDelta();
		AddTexture(delta, "/Project/Rock.png");
		delta.FileUpserts.push_back(MakeFile("/Project/Crate.frt"));
		SRecordUpsert crate =
			MakeRecord("/Project/Crate.frt", test::CScopedTestTypes::Find<renametest::SCrate>(), "Document");
		crate.AssetType = EAssetTypeIndex::DataAsset;
		crate.Tags.push_back(MakeIntTag("Size", 4));
		delta.RecordUpserts.push_back(crate);
		delta.FileUpserts.push_back(MakeFile("/Project/Table.frt"));
		SRecordUpsert table = MakeRecord("/Project/Table.frt", reflect::core_types::Get().DataTable, "Document");
		table.AssetType = EAssetTypeIndex::DataTable;
		SSubEntryDecl row;
		row.Label = "row:A";
		row.SubId = MakeSubId("row:A");
		row.Type = test::CScopedTestTypes::Find<renametest::SRowOld>();
		row.Tags.push_back(MakeIntTag("Count", 2));
		table.SubEntries.push_back(row);
		delta.RecordUpserts.push_back(table);
		EncodeRegistryDelta(delta, journal);
		store.Commit(std::move(delta));
		FString error;
		ASSERT_TRUE(WriteSnapshot(store.Live(), mounts, path, projectId, 0u, &error)) << error.CStr();
		EXPECT_FALSE(HasAnyFlags(GetFlags(store.Live(), "/Project/Crate.frt"), ERecordFlags::LoadedThroughRedirect));
	}

	const test::CScopedTestTypes renamed {
		test::TypeDescOf<renametest::SBox>(), test::TypeDescOf<renametest::SRowNew>()
	};
	ASSERT_TRUE(renamed.IsRegistered());
	const reflect::TypeId box = test::CScopedTestTypes::Find<renametest::SBox>();
	const reflect::TypeId line = test::CScopedTestTypes::Find<renametest::SRowNew>();
	constexpr ERecordFlags Redirect = ERecordFlags::LoadedThroughRedirect;

	// The journal's delta.
	const std::optional<SRegistryDelta> decoded = DecodeRegistryDelta(journal);
	ASSERT_TRUE(decoded.has_value());
	const auto upsertOf = [&] (FStringView Path) -> const SRecordUpsert&
	{
		for (const SRecordUpsert& record : decoded->RecordUpserts)
		{
			if (record.FileMountPath == Path)
			{
				return record;
			}
		}
		ADD_FAILURE() << "no record " << FString(Path).CStr();
		return decoded->RecordUpserts.front();
	};
	EXPECT_EQ(upsertOf("/Project/Crate.frt").Type, box);
	EXPECT_TRUE(HasAnyFlags(upsertOf("/Project/Crate.frt").Flags, Redirect));
	EXPECT_FALSE(HasAnyFlags(upsertOf("/Project/Crate.frt").Flags, ERecordFlags::StaleTags))
		<< "the same schema: tags kept";
	ASSERT_EQ(upsertOf("/Project/Table.frt").SubEntries.size(), 1u);
	EXPECT_EQ(upsertOf("/Project/Table.frt").SubEntries[0].Type, line);
	EXPECT_FALSE(HasAnyFlags(upsertOf("/Project/Table.frt").SubEntries[0].Flags, Redirect))
		<< "the row is not flagged, as by an Analyze";
	EXPECT_TRUE(HasAnyFlags(upsertOf("/Project/Table.frt").Flags, Redirect)) << "read through its renamed row type";
	EXPECT_FALSE(HasAnyFlags(upsertOf("/Project/Rock.png").Flags, Redirect));

	// The snapshot, adopted in bulk by an empty store, and replayed (MakeImageDelta): the same flags either way.
	const SSnapshotSource sources[] = { SSnapshotSource { path, projectId, false, 0u } };
	const std::vector<SMountUpsert> mountUpserts = MakeMountsDelta().Mounts;
	CRegistryStore loaded;
	const SSnapshotLoadResult load = LoadSnapshots(loaded, sources, mountUpserts);
	ASSERT_EQ(load.Files.size(), 1u);
	EXPECT_TRUE(load.bAdoptedInBulk);
	EXPECT_EQ(GetType(loaded.Live(), "/Project/Crate.frt"), box);
	EXPECT_TRUE(HasAnyFlags(GetFlags(loaded.Live(), "/Project/Crate.frt"), Redirect));
	EXPECT_EQ(GetIntTag(loaded.Live(), "/Project/Crate.frt", "Size"), 4) << "tags kept, no re-gather";
	EXPECT_TRUE(HasAnyFlags(GetFlags(loaded.Live(), "/Project/Table.frt"), Redirect));
	SAssetData rowData;
	ASSERT_TRUE(loaded.Live().GetRecord(FindRecord(loaded.Live(), "/Project/Table.frt#row:A"), rowData));
	EXPECT_EQ(rowData.Type, line);
	EXPECT_FALSE(HasAnyFlags(rowData.Flags, Redirect)) << "the row is not flagged, as by an Analyze";
	EXPECT_FALSE(HasAnyFlags(GetFlags(loaded.Live(), "/Project/Rock.png"), Redirect));

	SLoadedSnapshots read = ReadSnapshots(sources, mountUpserts);
	const SRegistryDelta replay = MakeImageDelta(std::move(read.Image));
	uint32 checked = 0u;
	for (const SRecordUpsert& record : replay.RecordUpserts)
	{
		const bool bRenamed =
			record.FileMountPath == "/Project/Crate.frt" || record.FileMountPath == "/Project/Table.frt";
		EXPECT_EQ(HasAnyFlags(record.Flags, Redirect), bRenamed) << record.FileMountPath.CStr();
		for (const SSubEntryDecl& sub : record.SubEntries)
		{
			EXPECT_FALSE(HasAnyFlags(sub.Flags, Redirect)) << sub.Label.CStr();
		}
		++checked;
	}
	EXPECT_EQ(checked, 3u);
	std::filesystem::remove_all(dir, ec);
}


/**
 * A type a reload renames in this process (its module registers it under a new name with the old one among its
 * FormerTypeNames, so the same TypeId rebinds) marks its records the way a decode does: the record of the renamed type
 * and the record owning a row of the renamed row type are LoadedThroughRedirect, the row is not, and nothing is
 * re-gathered (the tags stay). The same holds for records a snapshot left pending in a process without the types, bound
 * when the renamed types register (BindPending): the stored names are FormerTypeNames there.
 */
TEST(RegistryTypeTablesTest, ATypeRenamedByAReloadInThisProcessMarksItsRecordsLoadedThroughRedirectAsADecodeDoes)
{
	constexpr ERecordFlags Redirect = ERecordFlags::LoadedThroughRedirect;
	const auto addRecords = [] (SRegistryDelta& Delta, reflect::TypeId Crate, reflect::TypeId Row)
	{
		AddTexture(Delta, "/Project/Rock.png");
		Delta.FileUpserts.push_back(MakeFile("/Project/Crate.frt"));
		SRecordUpsert crate = MakeRecord("/Project/Crate.frt", Crate, "Document");
		crate.AssetType = EAssetTypeIndex::DataAsset;
		crate.Tags.push_back(MakeIntTag("Size", 4));
		Delta.RecordUpserts.push_back(crate);
		Delta.FileUpserts.push_back(MakeFile("/Project/Table.frt"));
		SRecordUpsert table = MakeRecord("/Project/Table.frt", reflect::core_types::Get().DataTable, "Document");
		table.AssetType = EAssetTypeIndex::DataTable;
		table.SubEntries.push_back(
			SSubEntryDecl { "row:A", MakeSubId("row:A"), Row, ERecordFlags::None, { MakeIntTag("Count", 2) } });
		Delta.RecordUpserts.push_back(table);
	};
	const auto rowFlags = [] (const CRegistryView& View)
	{
		SAssetData row;
		return View.GetRecord(FindRecord(View, "/Project/Table.frt#row:A"), row) ? row.Flags : ERecordFlags::None;
	};

	// In memory: the store lives across the release of the old types and the registration of the renamed ones. Under
	// --gtest_repeat the renamed types exist from the first round, so the old names get new TypeIds (open item 8) and
	// nothing is renamed in place: that part runs in the first round only.
	if (test::CScopedTestTypes::Find<rebindtest::SCask>() == reflect::InvalidTypeId)
	{
		CRegistryStore store;
		std::optional<test::CScopedTestTypes> old;
		old.emplace(std::initializer_list<const reflect::STypeDesc*> {
			test::TypeDescOf<rebindtest::SBarrel>(), test::TypeDescOf<rebindtest::SRowOld>()
		});
		ASSERT_TRUE(old->IsRegistered());
		const reflect::TypeId crateType = test::CScopedTestTypes::Find<rebindtest::SBarrel>();
		const reflect::TypeId rowType = test::CScopedTestTypes::Find<rebindtest::SRowOld>();
		SRegistryDelta delta = MakeProjectMountDelta();
		addRecords(delta, crateType, rowType);
		store.Commit(std::move(delta));
		old.reset();
		const test::CScopedTestTypes renamed {
			test::TypeDescOf<rebindtest::SCask>(), test::TypeDescOf<rebindtest::SRowNew>()
		};
		ASSERT_TRUE(renamed.IsRegistered());
		ASSERT_EQ(test::CScopedTestTypes::Find<rebindtest::SCask>(), crateType) << "rebound through FormerTypeNames";
		ASSERT_EQ(test::CScopedTestTypes::Find<rebindtest::SRowNew>(), rowType);
		EXPECT_FALSE(HasAnyFlags(GetFlags(store.Live(), "/Project/Crate.frt"), Redirect));
		const SStoreTypeRefresh refresh = store.RefreshTypeTables({});   // what OnModuleLoaded calls when no schema changed
		EXPECT_TRUE(refresh.Dropped.empty()) << "a rename re-gathers nothing";
		EXPECT_TRUE(HasAnyFlags(GetFlags(store.Live(), "/Project/Crate.frt"), Redirect));
		EXPECT_TRUE(HasAnyFlags(GetFlags(store.Live(), "/Project/Table.frt"), Redirect))
			<< "owns a row of the renamed row type";
		EXPECT_FALSE(HasAnyFlags(rowFlags(store.Live()), Redirect)) << "the row is not flagged, as by an Analyze";
		EXPECT_FALSE(HasAnyFlags(GetFlags(store.Live(), "/Project/Rock.png"), Redirect));
		EXPECT_EQ(GetIntTag(store.Live(), "/Project/Crate.frt", "Size"), 4) << "tags kept";
		const uint64 revision = store.GetRevision();
		(void)store.RefreshTypeTables({});
		EXPECT_EQ(store.GetRevision(), revision) << "once: the tables carry the new names now";
		std::vector<SRecordId> records;
		EXPECT_EQ(store.Live().RunText("is:redirected", records).value_or(0u), 2u);
	}

	// Pending: a snapshot of the old types loaded where no module registered them, then the renamed types registered.
	const std::filesystem::path dir = std::filesystem::temp_directory_path()
		/ FString::Format("FRT Типи {} {}", platform::GetCurrentProcessId(), "rebind").ToPath();
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	const std::filesystem::path path = dir / "AssetRegistry.snapshot";
	const SGuid projectId = SGuid::NewRandom();
	const MountId mounts[] = { ProjectMountId };
	{
		const test::CScopedTestTypes old {
			test::TypeDescOf<rebindtest::SBarrel>(), test::TypeDescOf<rebindtest::SRowOld>()
		};
		ASSERT_TRUE(old.IsRegistered());
		CRegistryStore store;
		SRegistryDelta delta = MakeProjectMountDelta();
		addRecords(
			delta, test::CScopedTestTypes::Find<rebindtest::SBarrel>(),
			test::CScopedTestTypes::Find<rebindtest::SRowOld>());
		store.Commit(std::move(delta));
		FString error;
		ASSERT_TRUE(WriteSnapshot(store.Live(), mounts, path, projectId, 0u, &error)) << error.CStr();
	}
	const SSnapshotSource sources[] = { SSnapshotSource { path, projectId, false, 0u } };
	CRegistryStore loaded;
	(void)LoadSnapshots(loaded, sources, MakeMountsDelta().Mounts);
	EXPECT_GT(loaded.GetPendingCount(), 0u) << "no module registered the types";
	EXPECT_FALSE(HasAnyFlags(GetFlags(loaded.Live(), "/Project/Crate.frt"), Redirect));
	const test::CScopedTestTypes renamed {
		test::TypeDescOf<rebindtest::SCask>(), test::TypeDescOf<rebindtest::SRowNew>()
	};
	ASSERT_TRUE(renamed.IsRegistered());
	const SStoreTypeRefresh refresh = loaded.RefreshAllTypeTables();
	EXPECT_GE(refresh.Bound, 2u);
	EXPECT_EQ(loaded.GetPendingCount(), 0u);
	EXPECT_EQ(GetType(loaded.Live(), "/Project/Crate.frt"), test::CScopedTestTypes::Find<rebindtest::SCask>());
	EXPECT_TRUE(HasAnyFlags(GetFlags(loaded.Live(), "/Project/Crate.frt"), Redirect));
	EXPECT_TRUE(HasAnyFlags(GetFlags(loaded.Live(), "/Project/Table.frt"), Redirect));
	EXPECT_FALSE(HasAnyFlags(rowFlags(loaded.Live()), Redirect));
	EXPECT_FALSE(HasAnyFlags(GetFlags(loaded.Live(), "/Project/Crate.frt"), ERecordFlags::StaleTags))
		<< "bound with its tags";
	EXPECT_EQ(GetIntTag(loaded.Live(), "/Project/Crate.frt", "Size"), 4);
	std::filesystem::remove_all(dir, ec);
}


/**
 * An edge's expected type survives a process that lacks the type (review finding): Loadout.Primary wants a weapon and
 * names an armor (REF003). A snapshot of it is loaded where no module registered the types (the records wait pending, the
 * edge's expected type cannot be named) and written again from there, so that file stores the edge with no expected type.
 * Binding the pending records when the types register restores the expected type from the field and checks the record
 * and its referrers again: REF003 is back with no Analyze. A process that has the types and loads the file written
 * without them restores it at the decode.
 */
TEST(RegistryTypeTablesTest, AnExpectedTypeLostWhereItsTypeWasMissingComesBackWhenTheTypeRegistersAndRef003IsReported)
{
	const std::filesystem::path dir = std::filesystem::temp_directory_path()
		/ FString::Format("FRT Типи {} {}", platform::GetCurrentProcessId(), "expected").ToPath();
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	const std::filesystem::path first = dir / "First.snapshot";
	const std::filesystem::path second = dir / "Second.snapshot";
	const SGuid projectId = SGuid::NewRandom();
	const MountId mounts[] = { ProjectMountId };
	const auto ref003 = [] (const CRegistryView& View)
	{
		return registry_test::GetDiagnostics(View, FindRecord(View, "/Project/Loadout.frt"), Ref003).size();
	};
	const auto load = [&] (CRegistryStore& Store, const std::filesystem::path& Path)
	{
		const SSnapshotSource sources[] = { SSnapshotSource { Path, projectId, false, 0u } };
		(void)LoadSnapshots(Store, sources, MakeMountsDelta().Mounts);
	};
	using TTypes = std::initializer_list<const reflect::STypeDesc*>;
	const TTypes descs {
		test::TypeDescOf<expecttest::SWeapon>(), test::TypeDescOf<expecttest::SArmor>(),
		test::TypeDescOf<expecttest::SLoadout>()
	};
	{
		const test::CScopedTestTypes types(descs);
		ASSERT_TRUE(types.IsRegistered());
		CRegistryStore store;
		SRegistryDelta delta = MakeProjectMountDelta();
		AddDataAsset(
			delta, "/Project/Armor.frt", test::CScopedTestTypes::Find<expecttest::SArmor>(),
			{ MakeIntTag("Armor", 3) });
		AddDataAsset(delta, "/Project/Loadout.frt", test::CScopedTestTypes::Find<expecttest::SLoadout>());
		SEdgeDecl primary;
		primary.TargetPath = "/Project/Armor.frt";
		primary.Flags = EDepFlags::Declared;
		primary.FieldPath = "Primary";
		primary.ExpectedType = test::CScopedTestTypes::Find<expecttest::SWeapon>();   // as the gatherer sets it
		delta.RecordUpserts.back().Edges.push_back(primary);
		store.Commit(std::move(delta));
		ASSERT_EQ(ref003(store.Live()), 1u) << "an armor is no weapon";
		FString error;
		ASSERT_TRUE(WriteSnapshot(store.Live(), mounts, first, projectId, 0u, &error)) << error.CStr();
	}

	CRegistryStore without;
	load(without, first);
	ASSERT_GT(without.GetPendingCount(), 0u) << "no module registered the types";
	EXPECT_EQ(ref003(without.Live()), 0u);
	{
		FString error;
		ASSERT_TRUE(WriteSnapshot(without.Live(), mounts, second, projectId, 0u, &error)) << error.CStr();
	}

	const test::CScopedTestTypes types(descs);
	ASSERT_TRUE(types.IsRegistered());
	const SStoreTypeRefresh refresh = without.RefreshAllTypeTables();
	EXPECT_GE(refresh.Bound, 2u);
	EXPECT_TRUE(refresh.StaleFiles.empty()) << "bound with their tags: nothing to analyze";
	EXPECT_EQ(ref003(without.Live()), 1u) << "the expected type restored at binding, the record checked again";
	bool bExpected = false;
	for (const SDependencyView& dependency :
		registry_test::GetDependencies(without.Live(), FindRecord(without.Live(), "/Project/Loadout.frt")))
	{
		bExpected = bExpected || dependency.ExpectedType == test::CScopedTestTypes::Find<expecttest::SWeapon>();
	}
	EXPECT_TRUE(bExpected);

	CRegistryStore with;
	load(with, second);
	EXPECT_EQ(with.GetPendingCount(), 0u);
	EXPECT_EQ(ref003(with.Live()), 1u)
		<< "the file written without the types: the decode names the expected type again";
	std::filesystem::remove_all(dir, ec);
}


/**
 * A reference in a text form (a mount path, as every CSV reference cell is) has its field's AssetRef tag, which the store
 * derives from the edge and no gatherer writes (review finding). A record committed while its type was missing - a
 * journal replayed by `FRT.bat assets scan` before the game module was built - keeps the gathered tags pending, without
 * that tag. Binding it when the type registers writes the tag, with nothing to analyze; and a snapshot written while it
 * waited, adopted in bulk by a process that has the type, derives it at adoption. Both fail without the fix.
 */
TEST(RegistryTypeTablesTest, ATextFormReferenceGetsItsTagWhenItsPendingRecordBindsAndWhenAnImageOfItIsAdopted)
{
	const std::filesystem::path dir = std::filesystem::temp_directory_path()
		/ FString::Format("FRT Типи {} {}", platform::GetCurrentProcessId(), "reference tag").ToPath();
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	const std::filesystem::path written = dir / "Pending.snapshot";
	const SGuid projectId = SGuid::NewRandom();
	const MountId mounts[] = { ProjectMountId };
	const uint64 weaponId = MakeAssetId64(SAssetId { MakeProvisionalGuid("/Project/Weapon.frt"), 0u }).Value;
	const auto primaryTag = [] (const CRegistryView& View) -> std::optional<uint64>
	{
		STagValue value;
		const SRecordId record = FindRecord(View, "/Project/Loadout.frt");
		return record.IsValid() && View.GetTag(record, "Primary", value)
			? std::optional<uint64>(value.Bits)
			: std::nullopt;
	};
	using TTypes = std::initializer_list<const reflect::STypeDesc*>;
	const TTypes descs {
		test::TypeDescOf<expecttest::SWeapon>(), test::TypeDescOf<expecttest::SArmor>(),
		test::TypeDescOf<expecttest::SLoadout>()
	};
	std::vector<uint8> journaled;
	{
		const test::CScopedTestTypes types(descs);
		ASSERT_TRUE(types.IsRegistered());
		SRegistryDelta delta = MakeProjectMountDelta();
		AddDataAsset(
			delta, "/Project/Weapon.frt", test::CScopedTestTypes::Find<expecttest::SWeapon>(),
			{ MakeIntTag("Damage", 3) });
		AddDataAsset(delta, "/Project/Loadout.frt", test::CScopedTestTypes::Find<expecttest::SLoadout>());
		SEdgeDecl primary = MakePathEdge("/Project/Weapon.frt", EDepFlags::Declared, "Primary");   // a mount path: no tag from the gatherer
		primary.ExpectedType = test::CScopedTestTypes::Find<expecttest::SWeapon>();
		delta.RecordUpserts.back().Edges.push_back(primary);
		EncodeRegistryDelta(delta, journaled);
		CRegistryStore with;
		with.Commit(std::move(delta));
		ASSERT_EQ(primaryTag(with.Live()), weaponId) << "committed with its type, the store derives the tag";
	}

	// The journal replayed where no module registered the types: the records wait pending with the gathered tags.
	std::optional<SRegistryDelta> replayed = DecodeRegistryDelta(journaled);
	ASSERT_TRUE(replayed.has_value());
	CRegistryStore without;
	without.Commit(std::move(*replayed));
	ASSERT_GT(without.GetPendingCount(), 0u);
	EXPECT_EQ(primaryTag(without.Live()), std::nullopt);
	{
		FString error;
		ASSERT_TRUE(WriteSnapshot(without.Live(), mounts, written, projectId, 0u, &error)) << error.CStr();
	}

	const test::CScopedTestTypes types(descs);
	ASSERT_TRUE(types.IsRegistered());
	const SStoreTypeRefresh refresh = without.RefreshAllTypeTables();
	EXPECT_GE(refresh.Bound, 2u);
	EXPECT_TRUE(refresh.StaleFiles.empty()) << "bound with their tags: nothing to analyze";
	EXPECT_EQ(primaryTag(without.Live()), weaponId)
		<< "binding writes the derived tag: " << registry_test::Dump(without.Live()).CStr();

	CRegistryStore adopted;
	const SSnapshotSource sources[] = { SSnapshotSource { written, projectId, false, 0u } };
	const SSnapshotLoadResult load = LoadSnapshots(adopted, sources, MakeProjectMountDelta().Mounts);
	ASSERT_EQ(load.Files.size(), 1u);
	EXPECT_TRUE(load.bAdoptedInBulk);
	EXPECT_EQ(adopted.GetPendingCount(), 0u);
	EXPECT_EQ(primaryTag(adopted.Live()), weaponId)
		<< "the bulk adoption derives it: " << registry_test::Dump(adopted.Live()).CStr();
	std::filesystem::remove_all(dir, ec);
}


// ---------------- TagSchemaHash: what a type's table follows ----------------

TEST(RegistryTypeTablesTest, TheModulesCodeStampReachesOnlyTheTablesOfTypesWithFunctionsAndNoTagSchemaHash)
{
	// Core's types declare no functions (decision 17): their schema records hold no stamp, so a rebuilt Core.dll changes
	// no table and re-gathers nothing.
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	for (uint32 type = 0u; type < registry.GetCount(); ++type)
	{
		const reflect::STypeInfo* info = registry.Get(static_cast<reflect::TypeId>(type));
		if (info != nullptr && info->bCore)
		{
			EXPECT_FALSE(info->bHasFunctions) << FString(info->Name).CStr();
			EXPECT_EQ(info->Schema.CodeStamp, hash::SContentHash {}) << FString(info->Name).CStr();
		}
	}

	// From M6 (decision 9) the stamp is no part of the TagSchemaHash: the table keeps it per configuration instead.
	const code_stamp_test::CScopedCodeStamps configuration(EStampConfiguration::Debug);
	const auto stampOf = [] (uint8 Seed)
	{
		hash::SContentHash stamp;
		std::memcpy(stamp.Bytes, MakeStamp(Seed).Bytes, hash::SContentHash::Size);
		return stamp;
	};
	CRegistryStore store;
	reflect::TypeId weapon = reflect::InvalidTypeId;
	reflect::TypeId gadget = reflect::InvalidTypeId;
	uint64 weaponA = 0u;
	uint64 gadgetA = 0u;
	{
		const test::CScopedTestTypes types {
			{ test::TypeDescOf<stamptest::SStampedWeapon>(), test::TypeDescOf<stamptest::SPlainGadget>() },
			"Core-Test.Stamped",
			MakeStamp(1u)
		};
		ASSERT_TRUE(types.IsRegistered());
		weapon = test::CScopedTestTypes::Find<stamptest::SStampedWeapon>();
		gadget = test::CScopedTestTypes::Find<stamptest::SPlainGadget>();
		weaponA = ComputeTagSchemaHash(weapon);
		gadgetA = ComputeTagSchemaHash(gadget);
		SRegistryDelta delta = MakeMountsDelta();
		AddDataAsset(delta, "/Project/Rifle.frt", weapon, { MakeIntTag("Damage", 10), MakeIntTag("Twice", 20) });
		AddDataAsset(delta, "/Project/Box.frt", gadget, { MakeIntTag("Charges", 3) });
		store.Commit(std::move(delta));
		EXPECT_EQ(GetIntTag(store.Live(), "/Project/Rifle.frt", "Twice"), 20);
		const CTypeTable* weaponTable = FindTypeTable(GetTables(store.Live()), weapon);
		ASSERT_NE(weaponTable, nullptr);
		EXPECT_EQ(weaponTable->Stamps.Get(EStampConfiguration::Debug), stampOf(1u))
			<< "the build its tags were gathered with, here";
		EXPECT_EQ(weaponTable->Stamps.Count(), 1u);
		EXPECT_TRUE(FindTypeTable(GetTables(store.Live()), gadget)->Stamps.IsEmpty()) << "no function, no stamp";
	}

	// The same types from another build of their module: the same TypeIds, a new stamp.
	const test::CScopedTestTypes types {
		{ test::TypeDescOf<stamptest::SStampedWeapon>(), test::TypeDescOf<stamptest::SPlainGadget>() },
		"Core-Test.Stamped",
		MakeStamp(2u)
	};
	ASSERT_TRUE(types.IsRegistered());
	EXPECT_EQ(test::CScopedTestTypes::Find<stamptest::SStampedWeapon>(), weapon);
	EXPECT_EQ(ComputeTagSchemaHash(weapon), weaponA) << "decision 9: the build is no part of the TagSchemaHash";
	EXPECT_EQ(ComputeTagSchemaHash(gadget), gadgetA) << "no function: the build does not matter";
	EXPECT_EQ(GetTypeCodeStamp(weapon), stampOf(2u));
	EXPECT_FALSE(GetTypeCodeStamp(gadget).IsValid());

	const reflect::TypeId both[] = { weapon, gadget };
	const SStoreTypeRefresh refresh = store.RefreshTypeTables(both);
	EXPECT_EQ(refresh.Dropped, (std::vector<reflect::TypeId> { weapon })) << "a computed tag's code may have changed";
	EXPECT_EQ(FindTypeTable(GetTables(store.Live()), weapon)->Stamps.Get(EStampConfiguration::Debug), stampOf(2u));
	EXPECT_EQ(refresh.StaleFiles, (std::vector<FString> { "/Project/Rifle.frt" }));
	EXPECT_EQ(store.GetTypeTableDrops(weapon), 1u);
	EXPECT_EQ(store.GetTypeTableDrops(gadget), 0u);
	const CRegistryView& view = store.Live();
	SAssetData rifle;
	ASSERT_TRUE(view.GetRecord(FindRecord(view, "/Project/Rifle.frt"), rifle));
	EXPECT_TRUE(HasAnyFlags(rifle.Flags, ERecordFlags::StaleTags)) << "its next pass gathers it again";
	EXPECT_FALSE(GetIntTag(view, "/Project/Rifle.frt", "Twice").has_value()) << "absent, never stale";
	EXPECT_EQ(GetIntTag(view, "/Project/Box.frt", "Charges"), 3);

	// Nothing else changed: a second refresh drops nothing and makes no revision.
	const uint64 revision = store.GetRevision();
	EXPECT_TRUE(store.RefreshAllTypeTables().Dropped.empty());
	EXPECT_EQ(store.GetRevision(), revision);
}

// ---------------- Per-configuration CodeStamps (M6 decision 9) ----------------


namespace
{
hash::SContentHash ToHash (const platform::SCodeStamp& Stamp)
{
	hash::SContentHash out;
	std::memcpy(out.Bytes, Stamp.Bytes, hash::SContentHash::Size);
	return out;
}

// The two stamped types under a build of their module (CScopedTestTypes): the previous build released first.
void RegisterStamped (std::optional<test::CScopedTestTypes>& Types, uint8 Seed)
{
	Types.reset();
	Types.emplace(
		std::initializer_list<const reflect::STypeDesc*> {
			test::TypeDescOf<stamptest::SStampedWeapon>(), test::TypeDescOf<stamptest::SPlainGadget>()
		},
		"Core-Test.Stamped", MakeStamp(Seed));
}

SRegistryDelta MakeStampedContent (reflect::TypeId Weapon, reflect::TypeId Gadget)
{
	SRegistryDelta delta = MakeProjectMountDelta();
	AddDataAsset(delta, "/Project/Rifle.frt", Weapon, { MakeIntTag("Damage", 10), MakeIntTag("Twice", 20) });
	AddDataAsset(delta, "/Project/Box.frt", Gadget, { MakeIntTag("Charges", 3) });
	return delta;
}

// LoadSnapshots of one /Project file into Into, as RoundTrip's second half: the report.
SSnapshotFileReport LoadProjectSnapshot (CRegistryStore& Into, const std::filesystem::path& File)
{
	const SGuid projectId = *SGuid::Parse("5d2b7e1c9a8f4c3db6e0a1f2c3d4e5f6");
	const SSnapshotSource sources[] = { SSnapshotSource { File, projectId, false, 0u } };
	const std::vector<SMountUpsert> mountRows = MakeProjectMountDelta().Mounts;
	const SSnapshotLoadResult load = LoadSnapshots(Into, sources, mountRows);
	return load.Files.empty() ? SSnapshotFileReport {} : load.Files[0];
}

bool WriteProjectSnapshot (const CRegistryView& View, const std::filesystem::path& File)
{
	const SGuid projectId = *SGuid::Parse("5d2b7e1c9a8f4c3db6e0a1f2c3d4e5f6");
	const MountId mounts[] = { ProjectMountId };
	return WriteSnapshot(View, mounts, File, projectId, 0u);
}
}


TEST(
	RegistryTypeTablesTest,
	ATableKeepsOneStampPerConfigurationSoSwitchingConfigurationsReGathersOnceAndOnlyItsOwnPairMoves)
{
	// Decision 9 at store level: a table's (configuration id, CodeStamp) pairs. Development, which never gathered the
	// weapon, re-gathers it once and adds its pair; Debug, whose pair is still right, re-gathers nothing; a rebuilt module
	// in Debug moves only Debug's pair, so Development, still at its own build, re-gathers nothing either. The gadget
	// (no function) never re-gathers.
	code_stamp_test::CScopedCodeStamps stamps(EStampConfiguration::Debug);
	std::optional<test::CScopedTestTypes> types;
	RegisterStamped(types, 1u);
	ASSERT_TRUE(types->IsRegistered());
	const reflect::TypeId weapon = test::CScopedTestTypes::Find<stamptest::SStampedWeapon>();
	const reflect::TypeId gadget = test::CScopedTestTypes::Find<stamptest::SPlainGadget>();
	CRegistryStore store;
	store.Commit(MakeStampedContent(weapon, gadget));
	const auto table = [&] (reflect::TypeId Type) { return FindTypeTable(GetTables(store.Live()), Type); };
	ASSERT_NE(table(weapon), nullptr);
	EXPECT_EQ(table(weapon)->Stamps.Get(EStampConfiguration::Debug), ToHash(MakeStamp(1u)));

	stamps.Set(EStampConfiguration::Development);
	SStoreTypeRefresh refresh = store.RefreshAllTypeTables();
	EXPECT_EQ(refresh.Dropped, (std::vector<reflect::TypeId> { weapon })) << "never gathered in Development";
	EXPECT_EQ(refresh.StaleFiles, (std::vector<FString> { "/Project/Rifle.frt" }));
	EXPECT_EQ(table(weapon)->Stamps.Get(EStampConfiguration::Debug), ToHash(MakeStamp(1u))) << "Debug's pair kept";
	EXPECT_EQ(table(weapon)->Stamps.Get(EStampConfiguration::Development), ToHash(MakeStamp(1u)));
	EXPECT_TRUE(table(gadget)->Stamps.IsEmpty());
	store.Commit(MakeStampedContent(weapon, gadget));   // gathered again (its next pass)
	EXPECT_TRUE(store.RefreshAllTypeTables().Dropped.empty()) << "once";

	stamps.Set(EStampConfiguration::Debug);
	uint64 revision = store.GetRevision();
	EXPECT_TRUE(store.RefreshAllTypeTables().Dropped.empty()) << "back in Debug: its pair is still right";
	EXPECT_EQ(store.GetRevision(), revision);

	RegisterStamped(types, 2u);   // the module rebuilt; Debug runs the new build
	ASSERT_TRUE(types->IsRegistered());
	ASSERT_EQ(test::CScopedTestTypes::Find<stamptest::SStampedWeapon>(), weapon);
	refresh = store.RefreshAllTypeTables();
	EXPECT_EQ(refresh.Dropped, (std::vector<reflect::TypeId> { weapon }));
	EXPECT_EQ(table(weapon)->Stamps.Get(EStampConfiguration::Debug), ToHash(MakeStamp(2u)));
	EXPECT_EQ(table(weapon)->Stamps.Get(EStampConfiguration::Development), ToHash(MakeStamp(1u)))
		<< "only the running configuration's pair moves";
	store.Commit(MakeStampedContent(weapon, gadget));

	stamps.Set(EStampConfiguration::Development, ToHash(MakeStamp(1u)));   // Development not rebuilt yet
	revision = store.GetRevision();
	EXPECT_TRUE(store.RefreshAllTypeTables().Dropped.empty());
	EXPECT_EQ(store.GetRevision(), revision);
	EXPECT_EQ(store.GetTypeTableDrops(weapon), 2u);
	EXPECT_EQ(store.GetTypeTableDrops(gadget), 0u);
	EXPECT_EQ(GetIntTag(store.Live(), "/Project/Box.frt", "Charges"), 3);

	// A type that loses its functions there (zero now, a pair recorded) is gathered once more, then has no pair.
	stamps.Set(EStampConfiguration::Development, {}, { { FString("StampTest.Weapon"), hash::SContentHash {} } });
	EXPECT_EQ(store.RefreshAllTypeTables().Dropped, (std::vector<reflect::TypeId> { weapon }));
	EXPECT_EQ(table(weapon)->Stamps.Get(EStampConfiguration::Development), hash::SContentHash {});
	EXPECT_EQ(table(weapon)->Stamps.Get(EStampConfiguration::Debug), ToHash(MakeStamp(2u)));
}

TEST(RegistryTypeTablesTest, ASnapshotCarriesEveryConfigurationsStampsAndALoadDropsOnlyTheTablesNotCurrentHere)
{
	// TYPETABLES layout 5 (decision 9): each table with its pairs. Debug writes; a Development load drops the weapon's table
	// alone (counted in StampDroppedTypeTables), keeps Debug's pair and adds its own; the snapshot that load writes carries
	// both, so Debug and Development each load it whole; another build in Debug drops the weapon again.
	const SScratchDir dir("Штампи конфігурацій");
	code_stamp_test::CScopedCodeStamps stamps(EStampConfiguration::Debug);
	std::optional<test::CScopedTestTypes> types;
	RegisterStamped(types, 1u);
	const reflect::TypeId weapon = test::CScopedTestTypes::Find<stamptest::SStampedWeapon>();
	const reflect::TypeId gadget = test::CScopedTestTypes::Find<stamptest::SPlainGadget>();
	{
		CRegistryStore debug;
		debug.Commit(MakeStampedContent(weapon, gadget));
		ASSERT_TRUE(WriteProjectSnapshot(debug.Live(), dir.Path / "debug.snapshot"));
	}

	stamps.Set(EStampConfiguration::Development);
	CRegistryStore development;
	SSnapshotFileReport report = LoadProjectSnapshot(development, dir.Path / "debug.snapshot");
	ASSERT_EQ(report.State, ESnapshotFileState::Loaded) << report.Message.CStr();
	EXPECT_EQ(report.DroppedTypeTables, (std::vector<FString> { "StampTest.Weapon" }));
	EXPECT_EQ(report.StampDroppedTypeTables, (std::vector<FString> { "StampTest.Weapon" }));
	EXPECT_FALSE(report.bTypeTablesLayoutRefused);
	EXPECT_EQ(report.StaleRecords, 1u);
	EXPECT_TRUE(HasAnyFlags(GetFlags(development.Live(), "/Project/Rifle.frt"), ERecordFlags::StaleTags));
	EXPECT_FALSE(GetIntTag(development.Live(), "/Project/Rifle.frt", "Twice").has_value());
	EXPECT_EQ(GetIntTag(development.Live(), "/Project/Box.frt", "Charges"), 3) << "no function: taken";
	const CTypeTable* table = FindTypeTable(GetTables(development.Live()), weapon);
	ASSERT_NE(table, nullptr);
	EXPECT_EQ(table->Stamps.Get(EStampConfiguration::Debug), ToHash(MakeStamp(1u)))
		<< "the file's pair, though its table was dropped";
	EXPECT_EQ(table->Stamps.Get(EStampConfiguration::Development), ToHash(MakeStamp(1u)));
	development.Commit(MakeStampedContent(weapon, gadget));   // the re-gather
	ASSERT_TRUE(WriteProjectSnapshot(development.Live(), dir.Path / "both.snapshot"));

	for (const EStampConfiguration configuration : { EStampConfiguration::Debug, EStampConfiguration::Development })
	{
		SCOPED_TRACE(static_cast<int>(configuration));
		stamps.Set(configuration);
		CRegistryStore loaded;
		report = LoadProjectSnapshot(loaded, dir.Path / "both.snapshot");
		ASSERT_EQ(report.State, ESnapshotFileState::Loaded) << report.Message.CStr();
		EXPECT_TRUE(report.DroppedTypeTables.empty());
		EXPECT_EQ(report.StaleRecords, 0u);
		EXPECT_EQ(GetIntTag(loaded.Live(), "/Project/Rifle.frt", "Twice"), 20);
		EXPECT_EQ(Dump(loaded.Live()), Dump(development.Live()));
	}

	stamps.Set(EStampConfiguration::Debug, ToHash(MakeStamp(9u)));   // Debug rebuilt the module
	CRegistryStore rebuilt;
	report = LoadProjectSnapshot(rebuilt, dir.Path / "both.snapshot");
	EXPECT_EQ(report.StampDroppedTypeTables, (std::vector<FString> { "StampTest.Weapon" }));
	const CTypeTable* rebuiltTable = FindTypeTable(GetTables(rebuilt.Live()), weapon);
	ASSERT_NE(rebuiltTable, nullptr);
	EXPECT_EQ(rebuiltTable->Stamps.Get(EStampConfiguration::Debug), ToHash(MakeStamp(9u)));
	EXPECT_EQ(rebuiltTable->Stamps.Get(EStampConfiguration::Development), ToHash(MakeStamp(1u)));
}

TEST(RegistryTypeTablesTest, AProcessWithoutATypeWritesItsStampsBackAndThePendingTypeBindsOnlyWhereItsStampIsCurrent)
{
	// A type-less process keeps a table's pairs with its pending type and writes them back (ExportImage): the process with
	// the type, in Debug at the same build, takes the table whole; in Development, where nothing recorded a pair, or at
	// another build, the weapon's pending records are gathered again (no bind).
	const SScratchDir dir("Штампи без типу");
	code_stamp_test::CScopedCodeStamps stamps(EStampConfiguration::Debug);
	std::optional<test::CScopedTestTypes> types;
	RegisterStamped(types, 1u);
	reflect::TypeId weapon = test::CScopedTestTypes::Find<stamptest::SStampedWeapon>();
	{
		CRegistryStore debug;
		debug.Commit(MakeStampedContent(weapon, test::CScopedTestTypes::Find<stamptest::SPlainGadget>()));
		ASSERT_TRUE(WriteProjectSnapshot(debug.Live(), dir.Path / "debug.snapshot"));
	}
	types.reset();   // a process without the module

	CRegistryStore pending;
	ASSERT_EQ(LoadProjectSnapshot(pending, dir.Path / "debug.snapshot").State, ESnapshotFileState::Loaded);
	ASSERT_EQ(pending.GetPendingCount(), 2u);
	ASSERT_TRUE(WriteProjectSnapshot(pending.Live(), dir.Path / "typeless.snapshot"));
	CRegistryStore pendingElsewhere;   // for the bind at another build, below
	ASSERT_EQ(LoadProjectSnapshot(pendingElsewhere, dir.Path / "debug.snapshot").State, ESnapshotFileState::Loaded);

	RegisterStamped(types, 1u);
	weapon = test::CScopedTestTypes::Find<stamptest::SStampedWeapon>();
	{
		CRegistryStore direct;
		const SSnapshotFileReport report = LoadProjectSnapshot(direct, dir.Path / "typeless.snapshot");
		ASSERT_EQ(report.State, ESnapshotFileState::Loaded) << report.Message.CStr();
		EXPECT_TRUE(report.DroppedTypeTables.empty()) << "the type-less process wrote the weapon's pairs back";
		EXPECT_EQ(report.StaleRecords, 0u);
		EXPECT_EQ(GetIntTag(direct.Live(), "/Project/Rifle.frt", "Twice"), 20);
		const CTypeTable* table = FindTypeTable(GetTables(direct.Live()), weapon);
		ASSERT_NE(table, nullptr);
		EXPECT_EQ(table->Stamps.Get(EStampConfiguration::Debug), ToHash(MakeStamp(1u)));
	}
	// The pending entries in the stores themselves: bound with no Analyze here, where the stamp is current.
	SStoreTypeRefresh refresh = pending.RefreshAllTypeTables();
	EXPECT_EQ(refresh.Bound, 2u);
	EXPECT_TRUE(refresh.StaleFiles.empty());
	EXPECT_EQ(GetIntTag(pending.Live(), "/Project/Rifle.frt", "Twice"), 20);

	stamps.Set(EStampConfiguration::Development);
	{
		CRegistryStore development;
		const SSnapshotFileReport report = LoadProjectSnapshot(development, dir.Path / "typeless.snapshot");
		EXPECT_EQ(report.StampDroppedTypeTables, (std::vector<FString> { "StampTest.Weapon" }));
		EXPECT_TRUE(HasAnyFlags(GetFlags(development.Live(), "/Project/Rifle.frt"), ERecordFlags::StaleTags));
	}
	stamps.Set(EStampConfiguration::Debug, ToHash(MakeStamp(5u)));
	refresh = pendingElsewhere.RefreshAllTypeTables();
	EXPECT_EQ(refresh.Bound, 1u) << "the gadget binds; the weapon was gathered with another build";
	EXPECT_EQ(refresh.StaleFiles, (std::vector<FString> { "/Project/Rifle.frt" }));
	EXPECT_FALSE(GetIntTag(pendingElsewhere.Live(), "/Project/Rifle.frt", "Twice").has_value());
}

TEST(RegistryTypeTablesTest, AJournalKeepsTheTagsOfATypeWithFunctionsOnlyForTheConfigurationAndBuildThatGatheredThem)
{
	// Journal format 7 (decision 9): each type name with the writing configuration's stamp. Replayed there at the same
	// build the weapon keeps its tags; in Development, or after a rebuild, they go and the record is gathered again; the
	// gadget (no function) keeps its tags everywhere.
	code_stamp_test::CScopedCodeStamps stamps(EStampConfiguration::Debug);
	std::optional<test::CScopedTestTypes> types;
	RegisterStamped(types, 1u);
	const reflect::TypeId weapon = test::CScopedTestTypes::Find<stamptest::SStampedWeapon>();
	const reflect::TypeId gadget = test::CScopedTestTypes::Find<stamptest::SPlainGadget>();
	std::vector<uint8> bytes;
	EncodeRegistryDelta(MakeStampedContent(weapon, gadget), bytes);

	struct SReplay
	{
		EStampConfiguration Configuration;
		uint8 Build;
		bool bWeaponKeepsTags;
	};
	for (const SReplay replay : {
		SReplay { EStampConfiguration::Debug, 0u, true },
		SReplay { EStampConfiguration::Development, 0u, false },
		SReplay { EStampConfiguration::Debug, 7u, false }
	})
	{
		SCOPED_TRACE(
			FString::Format("configuration {} build {}", static_cast<int>(replay.Configuration), replay.Build).CStr());
		stamps.Set(replay.Configuration, replay.Build != 0u ? ToHash(MakeStamp(replay.Build)) : hash::SContentHash {});
		std::optional<SRegistryDelta> decoded = DecodeRegistryDelta(bytes);
		ASSERT_TRUE(decoded.has_value());
		CRegistryStore store;
		store.Commit(std::move(*decoded));
		EXPECT_EQ(GetIntTag(store.Live(), "/Project/Rifle.frt", "Twice").has_value(), replay.bWeaponKeepsTags);
		EXPECT_EQ(
			HasAnyFlags(GetFlags(store.Live(), "/Project/Rifle.frt"), ERecordFlags::StaleTags),
			!replay.bWeaponKeepsTags);
		EXPECT_EQ(GetIntTag(store.Live(), "/Project/Box.frt", "Charges"), 3);
		EXPECT_FALSE(HasAnyFlags(GetFlags(store.Live(), "/Project/Box.frt"), ERecordFlags::StaleTags));
	}
}

TEST(RegistryTypeTablesTest, ATypeWhoseTableTheEngineAndTheProjectSnapshotBothDropIsGatheredAgainOnce)
{
	// GetTypeReGatherCount counts how many times a type's records were gathered again. A project registry loads the
	// Engine snapshot and its own; when both hold a table of a type that is not current here (frt.InputAction given a
	// stamp by the test, M5 note 21, the Core type of RegistryCodeStampTest) both tables drop - two in the per-file
	// stamp counter - and the one initial scan gathers the records of both mounts again: one re-gather.
	const test::rules::CRulesTree tree("Два знімки");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteEngineContent("Input/IA_Рушій.frtinputaction", "version: 1\naction: IA_Рушій\ntype: Button\n");
	tree.WriteProjectContent("Input/IA_Стрибок.frtinputaction", "version: 1\naction: IA_Стрибок\ntype: Button\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SMountRoots engineRoots;
	engineRoots.EngineDir = tree.Tree.EngineDir();
	engineRoots.EngineContentDir = tree.Tree.EngineContent();
	engineRoots.EngineConfigDir = tree.Tree.EngineConfig();
	const auto engineOnly = std::make_shared<const CMountTable>(CMountTable::Resolve(engineRoots, nullptr));
	const auto project = std::make_shared<const CMountTable>(tree.Resolve());
	// One writer start to idle; Check sees it before its ShutDown writes the snapshot.
	const auto run =
		[&] (EAssetRegistryOwner Owner, const std::shared_ptr<const CMountTable>& Mounts, const auto& Check)
	{
		SAssetRegistryDesc desc;
		desc.Mounts = Mounts;
		desc.Pool = &pool;
		desc.Owner = Owner;
		desc.bWriter = true;
		CAssetRegistry registry(std::move(desc));
		registry.Start();
		ASSERT_TRUE(registry.WaitForInitialScan(60.0));
		ASSERT_TRUE(test::WaitUntil([&]
		{
			pool.PumpCompletions();
			registry.Pump();
			return registry.IsIdle();
		}, std::chrono::seconds(60)));
		Check(registry);
		registry.ShutDown();
	};
	run(EAssetRegistryOwner::Engine, engineOnly,
		[] (const CAssetRegistry& Registry) { EXPECT_EQ(Registry.GetCounters().Analyzed, 1u); });
	run(EAssetRegistryOwner::Project, project, [] (const CAssetRegistry& Registry)
	{
		EXPECT_EQ(Registry.GetCounters().Analyzed, 1u)
			<< "the Engine snapshot was loaded: only the project's file is new";
	});

	const code_stamp_test::CScopedCodeStamps stamps(
		GetStampConfiguration(), {}, { { FString("frt.InputAction"), code_stamp_test::MakeTestStamp(77u) } });
	run(EAssetRegistryOwner::Project, project, [] (const CAssetRegistry& Registry)
	{
		const std::span<const SSnapshotFileReport> reports = Registry.GetSnapshotReports();
		ASSERT_EQ(reports.size(), 2u);
		for (const SSnapshotFileReport& report : reports)
		{
			EXPECT_EQ(report.StampDroppedTypeTables, (std::vector<FString> { "frt.InputAction" }))
				<< FString::FromPath(report.Path).CStr();
		}
		EXPECT_EQ(Registry.GetCounters().TypeTablesStampDropped, 2u);
		EXPECT_EQ(Registry.GetCounters().Analyzed, 2u) << "the records of both mounts gathered again";
		EXPECT_EQ(Registry.GetTypeReGatherCount("frt.InputAction"), 1u);
		EXPECT_EQ(Registry.GetTypeReGatherCount("frt.InputActionMap"), 0u);
	});
}

TEST(RegistryTypeTablesTest, ReorderingAnEnumsValuesGathersItsTypeAgain)
{
	CRegistryStore store;
	reflect::TypeId paint = reflect::InvalidTypeId;
	uint64 before = 0u;
	{
		const test::CScopedTestTypes types { test::TypeDescOf<stamptest::SPaintA>() };
		ASSERT_TRUE(types.IsRegistered());
		paint = test::CScopedTestTypes::Find<stamptest::SPaintA>();
		ASSERT_TRUE(FindTagKey(paint, "Color").has_value());
		EXPECT_EQ(GetTagKeys(paint)[*FindTagKey(paint, "Color")].Type, ETagType::Enum);
		before = ComputeTagSchemaHash(paint);
		SRegistryDelta delta = MakeMountsDelta();
		STagValue green;
		green.Type = ETagType::Enum;
		green.Bits = 1u;   // Green in the first order
		AddDataAsset(delta, "/Project/Wall.frt", paint, { STagDecl { "Color", green } });
		store.Commit(std::move(delta));
	}
	// Enum tags are stored as values (§5.2): new values for the same names make every stored one wrong.
	const test::CScopedTestTypes types { test::TypeDescOf<stamptest::SPaintB>() };
	ASSERT_TRUE(types.IsRegistered());
	EXPECT_EQ(test::CScopedTestTypes::Find<stamptest::SPaintB>(), paint);
	EXPECT_NE(ComputeTagSchemaHash(paint), before);
	const SStoreTypeRefresh refresh = store.RefreshAllTypeTables();
	EXPECT_EQ(refresh.Dropped, (std::vector<reflect::TypeId> { paint }));
	EXPECT_EQ(refresh.StaleFiles, (std::vector<FString> { "/Project/Wall.frt" }));
}

TEST(RegistryTypeTablesTest, AQueryReadsTheColumnsOfTheViewsTableWhateverOrderTheTypesKeysHaveNow)
{
	// A view keeps the table its records were gathered into until the type's table is refreshed (a reload whose refresh
	// has not run, or a view a reader holds from before it). Predicates and the order read that table's columns by the
	// key's name, never by the index the type registry gives the key now.
	CRegistryStore store;
	{
		const test::CScopedTestTypes types { test::TypeDescOf<stamptest::SOrderedA>() };
		ASSERT_TRUE(types.IsRegistered());
		const reflect::TypeId ordered = test::CScopedTestTypes::Find<stamptest::SOrderedA>();
		SRegistryDelta delta = MakeMountsDelta();
		AddDataAsset(delta, "/Project/Strong.frt", ordered, { MakeIntTag("Damage", 12), MakeIntTag("Speed", 2) });
		AddDataAsset(delta, "/Project/Weak.frt", ordered, { MakeIntTag("Damage", 3), MakeIntTag("Speed", 40) });
		store.Commit(std::move(delta));
	}
	const test::CScopedTestTypes types { test::TypeDescOf<stamptest::SOrderedB>() };
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId ordered = test::CScopedTestTypes::Find<stamptest::SOrderedB>();
	ASSERT_EQ(*FindTagKey(ordered, "Damage"), 1u) << "the registry's order moved";
	ASSERT_EQ(TableKeys(store.Live(), ordered), (std::vector<FString> { "Damage", "Speed" }))
		<< "the view's table did not";

	const CRegistryView& view = store.Live();
	const auto pathOf = [&] (SRecordId Record)
	{
		SAssetData data;
		return view.GetRecord(Record, data) ? data.MountPath : FString();
	};
	std::vector<SRecordId> records;
	SDiagnostic error;
	ASSERT_EQ(view.RunText("Damage>=11", records, &error), 1u) << error.Message.CStr();
	EXPECT_EQ(pathOf(records[0]), "/Project/Strong.frt");
	ASSERT_EQ(view.RunText("Speed>=30", records, &error), 1u) << error.Message.CStr();
	EXPECT_EQ(pathOf(records[0]), "/Project/Weak.frt");
	ASSERT_EQ(view.RunText("Damage>0 order:Damage desc", records, &error), 2u) << error.Message.CStr();
	EXPECT_EQ(pathOf(records[0]), "/Project/Strong.frt");
	EXPECT_EQ(pathOf(records[1]), "/Project/Weak.frt");
}

TEST(RegistryTypeTablesTest, TheImportFactsTypesKeepTheM4KeysAndTheirTablesAreMadeWithTheirFirstRecord)
{
	CRegistryStore store;
	EXPECT_EQ(FindTypeTable(GetTables(store.Live()), reflect::core_types::Get().Texture), nullptr)
		<< "an empty store has no tables";
	SRegistryDelta delta = MakeMountsDelta();
	AddTexture(delta, "/Project/Rock.png", 32, 16);
	store.Commit(std::move(delta));
	EXPECT_EQ(
		TableKeys(store.Live(), reflect::core_types::Get().Texture),
		(std::vector<FString> { "Width", "Height", "Channels", "HasAlpha" }));
	EXPECT_EQ(GetIntTag(store.Live(), "/Project/Rock.png", "height"), 16);
	const CTypeTable* table = FindTypeTable(GetTables(store.Live()), reflect::core_types::Get().Texture);
	ASSERT_NE(table, nullptr);
	EXPECT_EQ(table->TagSchemaHash, ComputeTagSchemaHash(reflect::core_types::Get().Texture));
	EXPECT_TRUE(table->bBound);
}


// ---------------- Pending types ----------------

TEST(RegistryTypeTablesTest, RecordsOfATypeThisProcessLacksKeepTheirTagsUntilItRegistersWithTheSameSchema)
{
	// The tags and TagSchemaHash a journal or snapshot of another module carried: kept, frt.Unknown, Schemaless | StaleTags.
	const uint64 schema = [&]
	{
		const test::CScopedTestTypes types { test::TypeDescOf<stamptest::SPlainGadget>() };
		return ComputeTagSchemaHash(test::CScopedTestTypes::Find<stamptest::SPlainGadget>());
	}();
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	delta.FileUpserts.push_back(MakeFile("/Project/Box.frt"));
	SRecordUpsert box = MakeRecord("/Project/Box.frt", reflect::InvalidTypeId, "Document");
	box.Pending = SPendingType { "StampTest.Gadget", schema };
	box.AssetType = EAssetTypeIndex::DataAsset;
	box.Tags.push_back(MakeIntTag("Charges", 7));
	delta.RecordUpserts.push_back(box);
	delta.FileUpserts.push_back(MakeFile("/Project/Old.frt"));
	SRecordUpsert old = MakeRecord("/Project/Old.frt", reflect::InvalidTypeId, "Document");
	old.Pending = SPendingType { "StampTest.Gadget", schema ^ 1u };   // gathered under another schema
	old.Tags.push_back(MakeIntTag("Charges", 1));
	delta.RecordUpserts.push_back(old);
	store.Commit(std::move(delta));

	SAssetData data;
	ASSERT_TRUE(store.Live().GetRecord(FindRecord(store.Live(), "/Project/Box.frt"), data));
	EXPECT_EQ(data.Type, reflect::core_types::Get().Unknown);
	EXPECT_TRUE(HasAllFlags(data.Flags, ERecordFlags::Schemaless | ERecordFlags::StaleTags));
	EXPECT_EQ(store.GetPendingCount(), 2u);
	EXPECT_TRUE(Dump(store.Live()).View().Contains("type=StampTest.Gadget assetType=frt.DataAsset"))
		<< "the dump names what it waits for";
	EXPECT_TRUE(Dump(store.Live()).View().Contains("tag Charges = 7"));
	// Still unknown: nothing binds.
	EXPECT_EQ(store.RefreshAllTypeTables().Bound, 0u);

	const test::CScopedTestTypes types { test::TypeDescOf<stamptest::SPlainGadget>() };
	const reflect::TypeId gadget = test::CScopedTestTypes::Find<stamptest::SPlainGadget>();
	const SStoreTypeRefresh refresh = store.RefreshAllTypeTables();
	EXPECT_EQ(refresh.Bound, 1u);
	EXPECT_EQ(refresh.StaleFiles, (std::vector<FString> { "/Project/Old.frt" })) << "another schema: gathered again";
	EXPECT_EQ(store.GetPendingCount(), 0u);
	ASSERT_TRUE(store.Live().GetRecord(FindRecord(store.Live(), "/Project/Box.frt"), data));
	EXPECT_EQ(data.Type, gadget);
	EXPECT_FALSE(HasAnyFlags(data.Flags, ERecordFlags::Schemaless | ERecordFlags::StaleTags));
	EXPECT_EQ(GetIntTag(store.Live(), "/Project/Box.frt", "Charges"), 7) << "bound with no Analyze";
	ASSERT_TRUE(store.Live().GetRecord(FindRecord(store.Live(), "/Project/Old.frt"), data));
	EXPECT_TRUE(HasAnyFlags(data.Flags, ERecordFlags::StaleTags));
}


TEST(RegistryTypeTablesTest, APendingEntryKeepsTheFlagsItWasStoredWithWhenItsTypeBinds)
{
	// Schemaless | StaleTags are the store's marks of a pending entry; a record a snapshot stored StaleTags (deferred
	// computed tags, a dropped table) keeps its own StaleTags and its AnalyzeStamp, and only an Analyze clears that. So
	// binding takes away only the store's marks: the stored-stale record stays StaleTags and is analyzed again.
	const uint64 schema = [&]
	{
		const test::CScopedTestTypes types { test::TypeDescOf<stamptest::SPlainGadget>() };
		return ComputeTagSchemaHash(test::CScopedTestTypes::Find<stamptest::SPlainGadget>());
	}();
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	const auto addPending = [&] (FStringView Path, ERecordFlags Flags)
	{
		delta.FileUpserts.push_back(MakeFile(Path));
		SRecordUpsert record = MakeRecord(Path, reflect::InvalidTypeId, "Document");
		record.Pending = SPendingType { "StampTest.Gadget", schema };
		record.AssetType = EAssetTypeIndex::DataAsset;
		record.Flags = Flags;
		record.AnalyzeStamp = 77u;
		record.Tags.push_back(MakeIntTag("Charges", 4));
		delta.RecordUpserts.push_back(std::move(record));
	};
	addPending("/Project/Stale.frt", ERecordFlags::StaleTags);
	addPending("/Project/Clean.frt", ERecordFlags {});
	// A record of a known type whose sub-entry waits: StaleTags by the store's mark while it waits.
	delta.FileUpserts.push_back(MakeFile("/Project/Crate.gltf"));
	SRecordUpsert crate = MakeRecord("/Project/Crate.gltf", reflect::core_types::Get().Model, "Gltf");
	SSubEntryDecl part;
	part.Label = "part:Lid";
	part.Pending = SPendingType { "StampTest.Gadget", schema };
	part.Tags.push_back(MakeIntTag("Charges", 9));
	crate.SubEntries.push_back(part);
	delta.RecordUpserts.push_back(std::move(crate));
	store.Commit(std::move(delta));
	for (const FStringView path : { FStringView("/Project/Stale.frt"), FStringView("/Project/Clean.frt") })
	{
		EXPECT_TRUE(HasAllFlags(GetFlags(store.Live(), path), ERecordFlags::Schemaless | ERecordFlags::StaleTags))
			<< FString(path).CStr();
	}
	EXPECT_TRUE(HasAnyFlags(GetFlags(store.Live(), "/Project/Crate.gltf"), ERecordFlags::StaleTags));

	const test::CScopedTestTypes types { test::TypeDescOf<stamptest::SPlainGadget>() };
	const reflect::TypeId gadget = test::CScopedTestTypes::Find<stamptest::SPlainGadget>();
	const SStoreTypeRefresh refresh = store.RefreshAllTypeTables();
	EXPECT_EQ(refresh.Bound, 3u);
	EXPECT_EQ(refresh.StaleFiles, (std::vector<FString> { "/Project/Stale.frt" }))
		<< "stored stale: analyzed like any stale record";
	EXPECT_EQ(GetType(store.Live(), "/Project/Stale.frt"), gadget);
	EXPECT_EQ(
		GetFlags(store.Live(), "/Project/Stale.frt") & (ERecordFlags::Schemaless | ERecordFlags::StaleTags),
		ERecordFlags::StaleTags);
	EXPECT_EQ(GetIntTag(store.Live(), "/Project/Stale.frt", "Charges"), 4) << "its tags kept until it is analyzed";
	EXPECT_FALSE(
		HasAnyFlags(GetFlags(store.Live(), "/Project/Clean.frt"), ERecordFlags::Schemaless | ERecordFlags::StaleTags));
	EXPECT_FALSE(
		HasAnyFlags(GetFlags(store.Live(), "/Project/Crate.gltf"), ERecordFlags::Schemaless | ERecordFlags::StaleTags));
	SAssetData lid;
	ASSERT_TRUE(store.Live().GetRecord(FindRecord(store.Live(), "/Project/Crate.gltf#part:Lid"), lid));
	EXPECT_EQ(lid.Type, gadget);
	EXPECT_FALSE(HasAnyFlags(lid.Flags, ERecordFlags::Schemaless | ERecordFlags::StaleTags));
}

TEST(RegistryTypeTablesTest, AProcessWithoutATypeWritesItsTableBackAsItReadItSoTheTypeBindsWithNoReGather)
{
	// A snapshot written by a process that lacks a type (an editor whose game module failed to load) holds that type's
	// table as the process read it - every key, in column order, with its flags, and the record flags as stored - so the
	// next process that has the type reads the table it would have written: nothing dropped, nothing stale.
	const SScratchDir dir("Таблиця без типу");
	{
		CRegistryStore first;
		const test::CScopedTestTypes types { test::TypeDescOf<stamptest::SKeyed>() };
		const reflect::TypeId keyed = test::CScopedTestTypes::Find<stamptest::SKeyed>();
		SRegistryDelta delta = MakeProjectMountDelta();
		AddDataAsset(delta, "/Project/A.frt", keyed, { MakeIntTag("Beta", 20) });                          // Beta alone, first
		AddDataAsset(delta, "/Project/B.frt", keyed, { MakeIntTag("Alpha", 1), MakeIntTag("Beta", 2) });   // no record has Gamma
		first.Commit(std::move(delta));
		CRegistryStore check;
		ASSERT_TRUE(RoundTrip(first.Live(), check, dir.Path / "one.snapshot"));
	}
	CRegistryStore pending;
	{
		const SGuid projectId = *SGuid::Parse("5d2b7e1c9a8f4c3db6e0a1f2c3d4e5f6");
		const SSnapshotSource sources[] = { SSnapshotSource { dir.Path / "one.snapshot", projectId, false, 0u } };
		const std::vector<SMountUpsert> mountRows = MakeProjectMountDelta().Mounts;
		const SSnapshotLoadResult load = LoadSnapshots(pending, sources, mountRows);
		ASSERT_EQ(load.Files.size(), 1u);
		ASSERT_EQ(load.Files[0].State, ESnapshotFileState::Loaded) << load.Files[0].Message.CStr();
	}
	ASSERT_EQ(pending.GetPendingCount(), 2u) << "this process lacks StampTest.Keyed";
	CRegistryStore written;
	ASSERT_TRUE(RoundTrip(pending.Live(), written, dir.Path / "two.snapshot"));
	EXPECT_EQ(written.GetPendingCount(), 2u);

	// The type registers again: the table the type-less process wrote decodes as the type's own.
	const test::CScopedTestTypes types { test::TypeDescOf<stamptest::SKeyed>() };
	{
		// two.snapshot itself, loaded by the process that has the type.
		CRegistryStore direct;
		const SGuid projectId = *SGuid::Parse("5d2b7e1c9a8f4c3db6e0a1f2c3d4e5f6");
		const SSnapshotSource sources[] = { SSnapshotSource { dir.Path / "two.snapshot", projectId, false, 0u } };
		const std::vector<SMountUpsert> mountRows = MakeProjectMountDelta().Mounts;
		const SSnapshotLoadResult load = LoadSnapshots(direct, sources, mountRows);
		ASSERT_EQ(load.Files.size(), 1u);
		ASSERT_EQ(load.Files[0].State, ESnapshotFileState::Loaded) << load.Files[0].Message.CStr();
		EXPECT_TRUE(load.Files[0].DroppedTypeTables.empty()) << FString(load.Files[0].DroppedTypeTables.front()).CStr();
		EXPECT_EQ(load.Files[0].StaleRecords, 0u);
		EXPECT_EQ(direct.GetPendingCount(), 0u);
		for (const FStringView path : { FStringView("/Project/A.frt"), FStringView("/Project/B.frt") })
		{
			EXPECT_FALSE(HasAnyFlags(GetFlags(direct.Live(), path), ERecordFlags::Schemaless | ERecordFlags::StaleTags))
				<< FString(path).CStr();
		}
		EXPECT_EQ(GetIntTag(direct.Live(), "/Project/A.frt", "Beta"), 20);
		EXPECT_EQ(GetIntTag(direct.Live(), "/Project/B.frt", "Alpha"), 1);
		EXPECT_EQ(
			TableKeys(direct.Live(), test::CScopedTestTypes::Find<stamptest::SKeyed>()),
			(std::vector<FString> { "Alpha", "Beta", "Gamma" }));
	}
}

TEST(RegistryTypeTablesTest, AnEntryOfATypeWithNoKeysBindsWhateverHashItsSnapshotCarried)
{
	// A type with no tag keys gets no TYPETABLES entry, so its records' hash is unknown (0) to a process that lacks it.
	// There is nothing to gather for such a type: its entries bind when it registers, with no Analyze.
	const SScratchDir dir("Тип без ключів");
	{
		const test::CScopedTestTypes types { test::TypeDescOf<stamptest::SKeyless>() };
		const reflect::TypeId keyless = test::CScopedTestTypes::Find<stamptest::SKeyless>();
		ASSERT_TRUE(GetTagKeys(keyless).empty());
		CRegistryStore first;
		SRegistryDelta delta = MakeProjectMountDelta();
		delta.FileUpserts.push_back(MakeFile("/Project/Box.frt"));
		delta.RecordUpserts.push_back(MakeRecord("/Project/Box.frt", keyless, "Document"));
		first.Commit(std::move(delta));
		CRegistryStore check;
		ASSERT_TRUE(RoundTrip(first.Live(), check, dir.Path / "one.snapshot"));
	}
	CRegistryStore pending;
	{
		const SGuid projectId = *SGuid::Parse("5d2b7e1c9a8f4c3db6e0a1f2c3d4e5f6");
		const SSnapshotSource sources[] = { SSnapshotSource { dir.Path / "one.snapshot", projectId, false, 0u } };
		const std::vector<SMountUpsert> mountRows = MakeProjectMountDelta().Mounts;
		ASSERT_EQ(LoadSnapshots(pending, sources, mountRows).Files[0].State, ESnapshotFileState::Loaded);
	}
	ASSERT_EQ(pending.GetPendingCount(), 1u);
	const test::CScopedTestTypes types { test::TypeDescOf<stamptest::SKeyless>() };
	const SStoreTypeRefresh refresh = pending.RefreshAllTypeTables();
	EXPECT_EQ(refresh.Bound, 1u);
	EXPECT_TRUE(refresh.StaleFiles.empty()) << "nothing to gather";
	EXPECT_EQ(GetType(pending.Live(), "/Project/Box.frt"), test::CScopedTestTypes::Find<stamptest::SKeyless>());
	EXPECT_FALSE(
		HasAnyFlags(GetFlags(pending.Live(), "/Project/Box.frt"), ERecordFlags::Schemaless | ERecordFlags::StaleTags));
}

TEST(RegistryTypeTablesTest, ARefreshComparesOnlyTheTypesItIsGivenAndMakesARevisionOnlyWhenSomethingChanged)
{
	// A module load that changed no type (the same build reloaded) refreshes nothing; a pending entry whose type is still
	// unknown changes nothing either, so neither makes a revision (compiled queries and record ids stay valid).
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	delta.FileUpserts.push_back(MakeFile("/Project/Nobody.frt"));
	SRecordUpsert nobody = MakeRecord("/Project/Nobody.frt", reflect::InvalidTypeId, "Document");
	nobody.Pending = SPendingType { "StampTest.NeverRegistered", 1234u };
	nobody.Tags.push_back(MakeIntTag("Charges", 1));
	delta.RecordUpserts.push_back(std::move(nobody));
	reflect::TypeId paint = reflect::InvalidTypeId;
	{
		const test::CScopedTestTypes types { test::TypeDescOf<stamptest::SPaintA>() };
		paint = test::CScopedTestTypes::Find<stamptest::SPaintA>();
		STagValue red;
		red.Type = ETagType::Enum;
		red.Bits = 0u;
		AddDataAsset(delta, "/Project/Wall.frt", paint, { STagDecl { "Color", red } });
		store.Commit(std::move(delta));
	}
	const test::CScopedTestTypes types { test::TypeDescOf<stamptest::SPaintB>() };   // the paint's TagSchemaHash moved
	const uint64 revision = store.GetRevision();
	EXPECT_TRUE(store.RefreshTypeTables({}).Dropped.empty()) << "no type listed: none compared";
	EXPECT_EQ(store.GetRevision(), revision) << "a pending name still unknown binds nothing: no revision";
	EXPECT_EQ(store.GetTypeTableDrops(paint), 0u);
	const reflect::TypeId listed[] = { paint };
	EXPECT_EQ(store.RefreshTypeTables(listed).Dropped, (std::vector<reflect::TypeId> { paint }));
	EXPECT_EQ(store.GetRevision(), revision + 1u);
	EXPECT_TRUE(store.RefreshAllTypeTables().Dropped.empty());
	EXPECT_EQ(store.GetRevision(), revision + 1u);
	EXPECT_EQ(store.GetPendingCount(), 1u);
}

TEST(RegistryTypeTablesTest, BulkAdoptionMakesTablesOnlyForTheTypesItsRecordsHaveAsTheReplayDoes)
{
	// An image names types its records do not have (an asset type's name, an edge's ExpectedType): the adopted store
	// makes no table for those, as a replay of the same image makes none (adoption equals replay).
	const SScratchDir dir("Прийняття");
	const test::CScopedTestTypes types { test::TypeDescOf<stamptest::SPlainGadget>() };
	const reflect::TypeId gadget = test::CScopedTestTypes::Find<stamptest::SPlainGadget>();
	CRegistryStore first;
	SRegistryDelta delta = MakeProjectMountDelta();
	AddDataAsset(delta, "/Project/Box.frt", gadget, { MakeIntTag("Charges", 2) });
	SEdgeDecl icon = MakePathEdge("/Project/Icon.png", EDepFlags::Hard | EDepFlags::Declared, "Icon");
	icon.ExpectedType = reflect::core_types::Get().Texture;
	delta.RecordUpserts.back().Edges.push_back(icon);
	first.Commit(std::move(delta));
	ASSERT_EQ(FindTypeTable(GetTables(first.Live()), reflect::core_types::Get().Texture), nullptr);
	CRegistryStore adopted;
	ASSERT_TRUE(RoundTrip(first.Live(), adopted, dir.Path / "adopted.snapshot"));
	EXPECT_NE(FindTypeTable(GetTables(adopted.Live()), gadget), nullptr);
	EXPECT_EQ(FindTypeTable(GetTables(adopted.Live()), reflect::core_types::Get().Texture), nullptr)
		<< "no texture record, no table";
	EXPECT_EQ(Dump(adopted.Live()), Dump(first.Live()));
}


// ---------------- The registry as a module-release listener ----------------

TEST(RegistryTypeTablesTest, ConstructingAndDestroyingRegistriesLeavesTheListenerListAsItWas)
{
	const test::rules::CRulesTree tree("Слухачі");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	const auto mounts = std::make_shared<const CMountTable>(tree.Resolve());
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 1u });
	const uint32 before = platform::GetModuleReleaseListenerCount();
	for (uint32 i = 0u; i < 200u; ++i)
	{
		SAssetRegistryDesc desc;
		desc.Mounts = mounts;
		desc.Pool = &pool;
		desc.bLoadSnapshots = false;
		CAssetRegistry registry(std::move(desc));
		ASSERT_EQ(platform::GetModuleReleaseListenerCount(), before + 1u) << i;
	}
	EXPECT_EQ(platform::GetModuleReleaseListenerCount(), before);
}

TEST(RegistryTypeTablesTest, ARegistryLeavesARecordOfATypeItLacksUnanalyzedAndBindsItWhenTheTypeRegisters)
{
	// A warm start of a process that lacks a module (a tool run without the built game DLL): the snapshot's records of
	// the module's types wait pending with their tags. Their StaleTags is the store's mark, so the initial scan analyzes
	// none of them (an Analyze without the type would replace the kept tags); the type registering (a module load)
	// binds them, with no Analyze, and publishes a revision.
	const test::rules::CRulesTree tree("Типи, що чекають");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Input/IA_Стрибок.frtinputaction", "version: 1\naction: IA_Jump\ntype: Button\n");
	const FStringView path = "/Project/Input/IA_Стрибок.frtinputaction";
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	const auto makeDesc = [&]
	{
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
		desc.Pool = &pool;
		desc.bWriter = true;
		return desc;
	};
	reflect::TypeId gadget = reflect::InvalidTypeId;
	{
		// A process with the type: the file's record is (as far as this test is concerned) a StampTest.Gadget whose
		// importer and stamp are the file's own, committed as the registry's own and written to its snapshot.
		const test::CScopedTestTypes types { test::TypeDescOf<stamptest::SPlainGadget>() };
		gadget = test::CScopedTestTypes::Find<stamptest::SPlainGadget>();
		CAssetRegistry registry(makeDesc());
		registry.Start();
		ASSERT_TRUE(registry.WaitForInitialScan(60.0));
		const SRecordId record = FindRecord(registry.Live(), path);
		ASSERT_TRUE(record.IsValid());
		SRegistryDelta delta;
		SRecordUpsert upsert = MakeRecordUpsertFromView(registry.Live(), record);
		upsert.Type = gadget;
		upsert.AssetType = EAssetTypeIndex::DataAsset;
		upsert.Tags = { MakeIntTag("Charges", 7) };
		upsert.SubEntries.clear();
		delta.RecordUpserts.push_back(std::move(upsert));
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
		ASSERT_EQ(GetIntTag(registry.Live(), path, "Charges"), 7);
		registry.ShutDown();   // writes the snapshot
	}

	// The type is a released stub now: this process lacks it.
	CAssetRegistry registry(makeDesc());
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(test::WaitUntil([&]
	{
		pool.PumpCompletions();
		registry.Pump();
		return registry.IsIdle();
	}, std::chrono::seconds(30)));
	EXPECT_EQ(registry.GetCounters().Analyzed, 0u) << "the waiting record is not analyzed";
	EXPECT_EQ(SAssetRegistryTestAccess::GetStore(registry).GetPendingCount(), 1u);
	EXPECT_EQ(GetType(registry.Live(), path), reflect::core_types::Get().Unknown);
	EXPECT_TRUE(Dump(registry.Live()).View().Contains("tag Charges = 7")) << Dump(registry.Live()).CStr();

	// The type registers again (a module load): bound with its tags, no Analyze, a published revision.
	const test::CScopedTestTypes types { test::TypeDescOf<stamptest::SPlainGadget>() };
	ASSERT_EQ(test::CScopedTestTypes::Find<stamptest::SPlainGadget>(), gadget);
	const uint16 changed[] = { gadget };
	platform::NotifyModuleLoaded(platform::SModuleLoadInfo { types.GetImage(), changed });
	EXPECT_EQ(registry.GetCounters().PendingBound, 1u);
	EXPECT_EQ(SAssetRegistryTestAccess::GetStore(registry).GetPendingCount(), 0u);
	EXPECT_EQ(GetType(registry.Live(), path), gadget);
	EXPECT_EQ(GetIntTag(registry.Live(), path, "Charges"), 7);
	EXPECT_FALSE(HasAnyFlags(GetFlags(registry.Live(), path), ERecordFlags::Schemaless | ERecordFlags::StaleTags));
	EXPECT_EQ(registry.GetRevision(), registry.Live().GetRevision()) << "the bind is published";
	ASSERT_TRUE(test::WaitUntil([&]
	{
		pool.PumpCompletions();
		registry.Pump();
		return registry.IsIdle();
	}, std::chrono::seconds(30)));
	EXPECT_EQ(registry.GetCounters().Analyzed, 0u);
	registry.ShutDown();
}


// ---------------- The module barrier's pool drain and the registry's own work ----------------


namespace
{
/**
 * A registry over a small project whose start-up work - the initial scan of a cold start, the snapshot load of a warm
 * one - is in flight, or done with its completion waiting, when a module barrier drains the pool, with no other
 * listener in front of the drain. "blocked" holds the pool's only worker so the work is dropped
 * unrun; "ran" lets it finish and drains before its completion is pumped. "reload" announces a module load after the
 * barrier, "unload" does not (the registry resumes at its next Pump). Each run prints whether the initial scan was
 * complete right after the barrier, then the records it ends with, then that ShutDown returned.
 */
int RunRegistryDrainChild (std::span<const FString> /*Arguments*/)
{
	const test::rules::CRulesTree tree("Злив пулу");
	tree.WriteEngineRules(FStringView("FormatVersion: 1\n"));
	tree.WriteProjectRules(FStringView("FormatVersion: 1\n"));
	constexpr uint32 FileCount = 12u;
	for (uint32 i = 0u; i < FileCount; ++i)
	{
		tree.WriteProjectContent(
			FString::Format("Тека {}/IA_{}.frtinputaction", i % 3u, i).View(),
			FString::Format("version: 1\naction: IA_{}\ntype: Button\n", i).View());
	}
	static const uint8 fakeImage[16] = {};
	const platform::SModuleImage image { fakeImage, fakeImage + sizeof(fakeImage) };
	struct SRun
	{
		const char* Name;
		bool bBlocked;
		bool bReload;
	};
	for (const SRun run : {
		SRun { "cold-blocked-reload", true, true },
		SRun { "cold-ran-unload", false, false },
		SRun { "warm-blocked-unload", true, false },
		SRun { "warm-ran-reload", false, true }
	})
	{
		jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = run.bBlocked ? 1u : 2u });
		std::atomic<bool> bBlocking = false;
		if (run.bBlocked)
		{
			pool.Submit(jobs::EWorkPriority::High, jobs::NoCancelGroup, [&bBlocking]
			{
				bBlocking.store(true);
				while (!jobs::CWorkerPool::IsCancelled())
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
			});
			while (!bBlocking.load())
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		}
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
		desc.Pool = &pool;
		desc.bWriter = true;   // the cold runs write the snapshot the warm runs load
		CAssetRegistry registry(std::move(desc));
		registry.Start();
		if (!run.bBlocked)
		{
			// Everything ran; its completions wait for a pump that never comes before the drain.
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			while (std::chrono::steady_clock::now() < deadline)
			{
				const jobs::SWorkerPoolStats stats = pool.GetStats();
				if (stats.Queued == 0u && stats.Running == 0u && stats.CompletionsWaiting > 0u)
				{
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		}
		platform::SModuleReleaseSteps steps;
		steps.DrainPool = [&pool] { pool.CancelAllAndDrain(); };
		platform::RunModuleRelease(image, steps);
		pool.BumpEpoch();   // as CGameModule::Unload does after AfterUnload
		const bool bReadyAfter = registry.GetScanState() == EScanState::Ready;
		if (run.bReload)
		{
			platform::NotifyModuleLoaded(platform::SModuleLoadInfo { image, {} });
		}
		const bool bScanned = registry.WaitForInitialScan(30.0);
		const bool bIdle = test::WaitUntil([&]
		{
			pool.PumpCompletions();
			registry.Pump();
			return registry.IsIdle();
		}, std::chrono::seconds(30));
		uint32 records = 0u;
		registry.Live().ForEachRecord([&] (SRecordId) { ++records; });
		std::printf(
			"%s ready-after-barrier %d scanned %d idle %d records %u\n", run.Name, bReadyAfter ? 1 : 0,
			bScanned ? 1 : 0, bIdle ? 1 : 0, records);
		std::fflush(stdout);
		registry.ShutDown();
		std::printf("%s shut down\n", run.Name);
		std::fflush(stdout);
	}
	return 0;
}

const bool bRegistryDrainChildRegistered = test::RegisterChildMode("registry-drain", &RunRegistryDrainChild);
}


TEST(RegistryTypeTablesTest, AModuleBarrierThatDrainsThePoolLosesNoneOfTheRegistrysScansOrItsSnapshotLoad)
{
	// No gate waits for the registry: it is a module-release listener whose pool work survives a drain (§6.7). A hang
	// would end in the child's kill and this test's failure.
	const std::vector<FString> arguments { FString(test::ChildModeSwitch) + "registry-drain" };
	const test::SProcessResult result =
		test::RunProcess(platform::GetExecutablePath(), arguments, {}, std::chrono::seconds(120));
	ASSERT_EQ(result.ExitCode, 0) << "a registry did not finish after the drain (killed after 120 s): "
		<< result.Output.CStr() << result.Errors.CStr();
	EXPECT_EQ(
		result.Output.Replace("\r\n", "\n"),
		"cold-blocked-reload ready-after-barrier 0 scanned 1 idle 1 records 12\ncold-blocked-reload shut down\n"
		"cold-ran-unload ready-after-barrier 0 scanned 1 idle 1 records 12\ncold-ran-unload shut down\n"
		"warm-blocked-unload ready-after-barrier 0 scanned 1 idle 1 records 12\nwarm-blocked-unload shut down\n"
		"warm-ran-reload ready-after-barrier 0 scanned 1 idle 1 records 12\nwarm-ran-reload shut down\n")
		<< result.Errors.CStr();
}


#if !FRT_MONOLITHIC
// ---------------- Core-TestGame (Debug and Development) ----------------


namespace
{
using namespace frt::test_game;

::testing::AssertionResult IsTestGameBuilt ()
{
	std::error_code ec;
	const std::filesystem::path file = GetModuleFile(GetTestBinariesDir(), ModuleName);
	return std::filesystem::is_regular_file(file, ec)
		? ::testing::AssertionSuccess()
		: (::testing::AssertionFailure() << FString::FromPath(file).CStr()
			<< " is not built: build Core-TestGame (it builds with Core-Test)");
}

reflect::TypeId FindType (FStringView Name)
{
	return reflect::CTypeRegistry::Get().Find(Name).Type;
}


// What CAssetRegistry::OnModuleLoaded does to its store (AssetRegistry.cpp), for a store a test drives on its own.
class CStoreTypeListener final : public platform::IModuleReleaseListener
{
public:
	explicit CStoreTypeListener (CRegistryStore& InStore)
		: Store(InStore)
	{
		bAdded = platform::AddModuleReleaseListener(*this);
	}

	virtual ~CStoreTypeListener () override
	{
		if (bAdded)
		{
			platform::RemoveModuleReleaseListener(*this);
		}
	}

	virtual void OnModuleRelease (
		platform::EModuleReleasePhase /*Phase*/,
		const platform::SModuleImage& /*Image*/) override
	{}

	virtual void OnModuleLoaded (const platform::SModuleLoadInfo& Info) override
	{
		std::vector<reflect::TypeId> changed;
		std::vector<reflect::TypeId> gone;
		for (const uint16 type : Info.ChangedTypes)
		{
			(reflect::CTypeRegistry::Get().IsBound(type) ? changed : gone).push_back(type);
		}
		GoneFiles = Store.MarkTypesStale(gone);
		Last = Store.RefreshTypeTables(changed);
		++Loads;
	}

	CRegistryStore& Store;
	SStoreTypeRefresh Last;
	std::vector<FString> GoneFiles;
	uint32 Loads = 0u;
	bool bAdded = false;
};


/**
 * The typed fixture of Core-TestGame's types: a weapon data asset with three tags and two typed edges (a texture and a
 * name target), an ammo table with two rows, the texture it names. TypeIds come from the registry now, so the same
 * content committed by a process that numbers types differently is the same content by name.
 */
SRegistryDelta MakeTypedContent ()
{
	const reflect::TypeId weapon =
		FindType(WeaponTypeName) != reflect::InvalidTypeId ? FindType(WeaponTypeName) : FindType(BlasterTypeName);
	const reflect::TypeId row = FindType(AmmoRowTypeName);
	SRegistryDelta delta = MakeProjectMountDelta();
	AddTexture(delta, "/Project/Textures/Rifle.png");
	delta.FileUpserts.push_back(MakeFile("/Project/Data/Rifle.frt"));
	SRecordUpsert rifle = MakeRecord("/Project/Data/Rifle.frt", weapon, "Document");
	rifle.AssetType = EAssetTypeIndex::DataAsset;
	rifle.Flags = ERecordFlags::Primary;
	rifle.PrimaryName = "Rifle";
	rifle.Tags.push_back(MakeIntTag("Damage", 10));
	rifle.Tags.push_back(STagDecl { "RoundsPerMinute", STagValue::FromDouble(600.0) });
	STagValue fire;
	fire.Type = ETagType::Enum;
	fire.Bits = 1u;
	rifle.Tags.push_back(STagDecl { "DamageType", fire });
	SEdgeDecl icon = MakePathEdge("/Project/Textures/Rifle.png", EDepFlags::Hard | EDepFlags::Declared, "Icon");
	icon.ExpectedType = reflect::core_types::Get().Texture;
	rifle.Edges.push_back(icon);
	SEdgeDecl ammo;
	ammo.TargetName = "DataTable:Ammo#Rifle556";
	ammo.Flags = EDepFlags::Row | EDepFlags::Declared;
	ammo.FieldPath = "Ammo";
	ammo.ExpectedType = row;
	rifle.Edges.push_back(ammo);
	delta.RecordUpserts.push_back(std::move(rifle));

	delta.FileUpserts.push_back(MakeFile("/Project/Data/Ammo.frt"));
	SRecordUpsert table = MakeRecord("/Project/Data/Ammo.frt", reflect::core_types::Get().DataTable, "Document");
	table.AssetType = EAssetTypeIndex::DataTable;
	for (const auto& [key, damage, caliber] : {
		std::tuple(FStringView("Rifle556"), 12, FStringView("5.56")),
		std::tuple(FStringView("Pistol9"), 8, FStringView("9mm"))
	})
	{
		SSubEntryDecl sub;
		sub.Label = FString(key);
		sub.SubId = MakeSubId(FString("row:") + key);
		sub.Type = row;
		sub.Tags.push_back(MakeIntTag("Damage", damage));
		sub.Tags.push_back(STagDecl { "Speed", STagValue::FromDouble(900.0) });
		sub.Tags.push_back(STagDecl { "Caliber", STagValue::FromName(caliber) });
		table.SubEntries.push_back(std::move(sub));
	}
	delta.RecordUpserts.push_back(std::move(table));
	return delta;
}


// The variant's module loaded through CGameModule with the core release listener (what CEngine registers).
struct SModuleHarness
{
	explicit SModuleHarness (FStringView Variant)
		: Environment("FRT_TEST_GAME_VARIANT", Variant)
		, Pool(jobs::SWorkerPoolDesc { .ThreadCount = 1u })
		, Module(&Pool)
	{
		Module.SetQuiet(true);
	}

	// The variant loaded with every type registered (a refusal says why).
	::testing::AssertionResult Load (FStringView Variant)
	{
		platform::SetEnvironmentValue("FRT_TEST_GAME_VARIANT", Variant);
		if (!Module.Load(ModuleName, GetTestBinariesDir()))
		{
			return ::testing::AssertionFailure() << Module.GetLoadError().CStr();
		}
		if (Module.GetRefusedTypeCount() != 0u)
		{
			return ::testing::AssertionFailure()
				<< Module.GetRefusedTypeCount()
				<< " type(s) refused: " << FString(reflect::CTypeRegistry::Get().GetLastErrorText()).CStr();
		}
		return ::testing::AssertionSuccess();
	}

	test::CScopedEnvironment Environment;
	jobs::CWorkerPool Pool;
	const CCoreModuleReleaseListener Core;
	CGameModule Module;
};


/**
 * The rename step of AReloadReGathersExactlyTheTypesWhoseTagSchemaChanged, in a child process. Once TestGame.Blaster
 * has been registered, a later registration of TestGame.Weapon gets a new TypeId instead of rebinding (the registry's
 * un-renaming gap): loading the renamed variant in the test process would break every later test of the weapon type in
 * that process, and the test itself under --gtest_repeat. Prints what the parent checks.
 */
int RunTypeRenameChild (std::span<const FString> Arguments)
{
	if (!Arguments.empty())
	{
		return 2;
	}
	SModuleHarness harness("base");
	CRegistryStore store;
	CStoreTypeListener listener(store);
	if (!listener.bAdded || !harness.Load("base"))
	{
		return 3;
	}
	store.Commit(MakeTypedContent());
	const reflect::TypeId weapon = FindType(WeaponTypeName);
	const reflect::TypeId row = FindType(AmmoRowTypeName);
	if (!harness.Load("renamed"))
	{
		return 4;
	}
	std::printf(
		"blaster-is-weapon=%d old-name-is-weapon=%d dropped=%u damage=%lld row-drops=%u\n",
		FindType(BlasterTypeName) == weapon ? 1 : 0, FindType(WeaponTypeName) == weapon ? 1 : 0,
		static_cast<unsigned>(listener.Last.Dropped.size()),
		static_cast<long long>(GetIntTag(store.Live(), "/Project/Data/Rifle.frt", "Damage").value_or(-1)),
		static_cast<unsigned>(store.GetTypeTableDrops(row)));
	return 0;
}

const bool bTypeRenameChildRegistered = test::RegisterChildMode("registry-type-rename", &RunTypeRenameChild);
}


TEST(RegistryTypeTablesTest, TheTestGamesReferencesResolveToEveryCoreAssetTypeAndItsCoreStructsStayCores)
{
	ASSERT_TRUE(IsTestGameBuilt());
	SModuleHarness harness("base");
	ASSERT_TRUE(harness.Load("base"));
	EXPECT_EQ(harness.Module.GetRefusedTypeCount(), 0u);
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	const reflect::TypeId weapon = FindType(WeaponTypeName);
	const reflect::TypeId row = FindType(AmmoRowTypeName);
	ASSERT_TRUE(IsRecordType(weapon));
	ASSERT_TRUE(IsRecordType(row));
	const reflect::STypeInfo& info = *registry.Get(weapon);
	EXPECT_EQ(info.Role, reflect::ETypeRole::DataAsset);
	EXPECT_EQ(GetDefaultAssetType(weapon), EAssetTypeIndex::DataAsset);
	EXPECT_EQ(GetDefaultAssetType(row), EAssetTypeIndex::Unknown) << "a row type is no asset";

	// One reference per Core asset type that has a reflected type, each target resolved by name to Core's TypeId.
	const reflect::SCoreTypeIds& core = reflect::core_types::Get();
	const std::pair<FStringView, reflect::TypeId> expected[] = {
		{ "Icon", core.Texture },
		{ "Model", core.Model },
		{ "Mesh", core.Mesh },
		{ "Material", core.Material },
		{ "Raw", core.Raw },
		{ "Unknown", core.Unknown },
		{ "InputMap", core.InputActionMap },
		{ "InputAction", core.InputAction },
		{ "Table", core.DataTable },
		{ "Ammo", row },
		{ "SpareAmmo", row }
	};
	for (const auto& [path, target] : expected)
	{
		const auto found = std::find_if(
			info.References.begin(), info.References.end(),
			[&] (const reflect::SReferenceInfo& Reference) { return Reference.Path == path; });
		ASSERT_NE(found, info.References.end()) << FString(path).CStr();
		EXPECT_EQ(found->Target, target) << FString(path).CStr();
	}
	// Each reference kind once: hard and soft asset references, hard and soft row references.
	const auto kindOf = [&] (FStringView Path)
	{
		const auto found = std::find_if(
			info.References.begin(), info.References.end(),
			[&] (const reflect::SReferenceInfo& Reference) { return Reference.Path == Path; });
		return found != info.References.end() ? found->Kind : reflect::EKind::Bool;
	};
	EXPECT_EQ(kindOf("Icon"), reflect::EKind::AssetRef);
	EXPECT_EQ(kindOf("Model"), reflect::EKind::SoftAssetRef);
	EXPECT_EQ(kindOf("SpareAmmo"), reflect::EKind::RowRef);
	EXPECT_EQ(kindOf("Ammo"), reflect::EKind::SoftRowRef);
	EXPECT_TRUE(info.bHardRowRefInPrimary) << "a hard row reference in a Primary type (REF009's input)";
	const reflect::STypeInfo& gadget = *registry.Get(FindType(GadgetTypeName));
	ASSERT_EQ(gadget.References.size(), 1u);
	EXPECT_EQ(gadget.References[0].Target, weapon) << "a reference to a data asset type of the module";

	// The nested Core value types are Core's entries: the module carries copies of their descriptors, never registers them.
	const reflect::TypeId transform = FindType("frt.Transform");
	const reflect::TypeId color = FindType("frt.Color");
	for (const reflect::SFieldInfo& field : info.Fields)
	{
		if (field.Name == "Muzzle")
		{
			EXPECT_EQ(field.Type, transform);
		}
		if (field.Name == "Tint")
		{
			EXPECT_EQ(field.Type, color);
		}
	}
	EXPECT_TRUE(registry.Get(transform)->bCore);
	EXPECT_TRUE(registry.Get(color)->bCore);
	EXPECT_FALSE(harness.Module.GetImage().Contains(registry.Get(transform)->Desc));

	// Unloaded: the module's types are stubs; Core's custom types, import-facts types and frt.DataTable stay bound with
	// their default instances, and no registry entry points into the module's copy of a builtin descriptor.
	const platform::SModuleImage image = harness.Module.GetImage();
	harness.Module.Unload();
	EXPECT_FALSE(registry.IsBound(weapon));
	for (const reflect::TypeId type : {
		transform, color, core.Unknown, core.Raw, core.Texture, core.Model, core.Mesh, core.Material,
		core.InputActionMap, core.InputAction, core.DataTable
	})
	{
		EXPECT_TRUE(registry.IsBound(type)) << FString(GetTypeName(type)).CStr();
		EXPECT_NE(reflect::CTypeRegistry::Get().GetDefaultInstance(type), nullptr) << FString(GetTypeName(type)).CStr();
	}
	EXPECT_TRUE(registry.VerifyReleased(image));
}

TEST(RegistryTypeTablesTest, AReloadReGathersExactlyTheTypesWhoseTagSchemaChanged)
{
	ASSERT_TRUE(IsTestGameBuilt());
	SModuleHarness harness("base");
	CRegistryStore store;
	CStoreTypeListener listener(store);
	ASSERT_TRUE(listener.bAdded);
	ASSERT_TRUE(harness.Load("base"));
	store.Commit(MakeTypedContent());
	const reflect::TypeId weapon = FindType(WeaponTypeName);
	const reflect::TypeId row = FindType(AmmoRowTypeName);
	const reflect::TypeId gadget = FindType(GadgetTypeName);
	const FString dump = Dump(store.Live());
	ASSERT_EQ(GetIntTag(store.Live(), "/Project/Data/Rifle.frt", "Damage"), 10);

	// The same build again: nothing re-gathered, records byte-identical, a new pool epoch (§6.7, decision 25).
	const uint64 epoch = harness.Pool.GetEpoch();
	ASSERT_TRUE(harness.Load("base"));
	EXPECT_GT(harness.Pool.GetEpoch(), epoch);
	EXPECT_TRUE(listener.Last.Dropped.empty());
	EXPECT_EQ(Dump(store.Live()), dump);

	// Layout only: nothing re-gathered, and the default instance is the new layout's.
	const auto damageOffset = [] (reflect::TypeId Type)
	{
		const reflect::STypeInfo& info = *reflect::CTypeRegistry::Get().Get(Type);
		const auto found = std::find_if(
			info.Fields.begin(), info.Fields.end(),
			[] (const reflect::SFieldInfo& Field) { return Field.Name == "Damage"; });
		return found != info.Fields.end() ? found->Offset : ~0u;
	};
	const uint32 baseOffset = damageOffset(weapon);
	ASSERT_TRUE(harness.Load("layout"));
	ASSERT_TRUE(IsBoundRecordType(weapon));
	EXPECT_TRUE(listener.Last.Dropped.empty());
	const uint32 layoutOffset = damageOffset(weapon);
	EXPECT_NE(layoutOffset, baseOffset);
	const void* defaults = reflect::CTypeRegistry::Get().GetDefaultInstance(weapon);
	ASSERT_NE(defaults, nullptr);
	EXPECT_EQ(*reinterpret_cast<const int32*>(static_cast<const uint8*>(defaults) + layoutOffset), 10);
	EXPECT_EQ(Dump(store.Live()), dump);

	// A searchable field added: only that type's table is dropped, and the new column exists.
	ASSERT_TRUE(harness.Load("field"));
	EXPECT_EQ(listener.Last.Dropped, (std::vector<reflect::TypeId> { weapon }));
	EXPECT_EQ(listener.Last.StaleFiles, (std::vector<FString> { "/Project/Data/Rifle.frt" }));
	const std::vector<FString> keys = TableKeys(store.Live(), weapon);
	EXPECT_NE(std::find(keys.begin(), keys.end(), "Weight"), keys.end());
	EXPECT_EQ(store.GetTypeTableDrops(row), 0u);
	EXPECT_EQ(store.GetTypeTableDrops(gadget), 0u);

	// A default moved: the type's defaults and so its TagSchemaHash change.
	ASSERT_TRUE(harness.Load("default"));
	EXPECT_EQ(listener.Last.Dropped, (std::vector<reflect::TypeId> { weapon }));
	EXPECT_EQ(store.GetTypeTableDrops(weapon), 2u);
	ASSERT_TRUE(harness.Load("base"));
	EXPECT_EQ(store.GetTypeTableDrops(weapon), 3u);
	store.Commit(MakeTypedContent());   // gathered again (what the records' next pass does)
	ASSERT_EQ(GetIntTag(store.Live(), "/Project/Data/Rifle.frt", "Damage"), 10);

	// Renamed: the type rebinds its TypeId through FormerTypeNames; no type name enters the TagSchemaHash, so records and
	// tags stay. In a child process (RunTypeRenameChild says why), from base.
	const test::SProcessResult renamed = test::RunProcess(
		platform::GetExecutablePath(),
		std::vector<FString> { FString(test::ChildModeSwitch) + "registry-type-rename" });
	ASSERT_EQ(renamed.ExitCode, 0) << renamed.Output.CStr() << renamed.Errors.CStr();
	EXPECT_TRUE(
		renamed.Output.View().Contains("blaster-is-weapon=1 old-name-is-weapon=1 dropped=0 damage=10 row-drops=0"))
		<< "the old name finds the renamed type, whose TypeId it rebinds: " << renamed.Output.CStr();

	// Unloaded for good: the module's types are gone, their records keep their tags and become StaleTags.
	harness.Module.Unload();
	EXPECT_TRUE(store.IsTypeTableBound(row)) << "only CAssetRegistry unbinds tables (this test's listener does not)";
}


// A listener added after the registry: whether the registry's store has the type's table bound at ReleaseModule.
class CTableBoundProbe final : public platform::IModuleReleaseListener
{
public:
	CTableBoundProbe (const CRegistryStore& InStore, reflect::TypeId InType)
		: Store(InStore)
		, Type(InType)
	{
		bAdded = platform::AddModuleReleaseListener(*this);
	}

	virtual ~CTableBoundProbe () override
	{
		if (bAdded)
		{
			platform::RemoveModuleReleaseListener(*this);
		}
	}

	virtual void OnModuleRelease (platform::EModuleReleasePhase Phase, const platform::SModuleImage& /*Image*/) override
	{
		if (Phase == platform::EModuleReleasePhase::ReleaseModule)
		{
			bBoundAtReleaseModule = Store.IsTypeTableBound(Type);
		}
	}

	virtual void OnModuleLoaded (const platform::SModuleLoadInfo& /*Info*/) override {}

	const CRegistryStore& Store;
	const reflect::TypeId Type;
	bool bBoundAtReleaseModule = true;
	bool bAdded = false;
};


TEST(RegistryTypeTablesTest, TheRegistryUnbindsRebindsAndReGathersAModulesTypeTablesAcrossItsReloads)
{
	// CAssetRegistry's own handling of a module barrier, on a registry that has not started (its store alone, as the
	// barrier drives it): ReleaseTypes unbinds the image's tables before later listeners release anything; a load that
	// changed a type's TagSchemaHash drops that table (counted, its records StaleTags, the revision published); the same
	// build changes nothing; a load that fails leaves the module's records StaleTags and their tables Unbound.
	ASSERT_TRUE(IsTestGameBuilt());
	SModuleHarness harness("base");
	ASSERT_TRUE(harness.Load("base"));
	const test::rules::CRulesTree tree("Перезавантаження типів");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &harness.Pool;
	desc.bLoadSnapshots = false;
	CAssetRegistry registry(std::move(desc));
	CRegistryStore& store = SAssetRegistryTestAccess::GetStore(registry);
	store.Commit(MakeTypedContent());
	const reflect::TypeId weapon = FindType(WeaponTypeName);
	const reflect::TypeId row = FindType(AmmoRowTypeName);
	const CTableBoundProbe probe(store, weapon);
	ASSERT_TRUE(probe.bAdded);
	ASSERT_TRUE(store.IsTypeTableBound(weapon));

	// base -> field: unbound during the barrier, bound again after it, its table dropped and its record stale.
	ASSERT_TRUE(harness.Load("field"));
	EXPECT_FALSE(probe.bBoundAtReleaseModule) << "unbound at ReleaseTypes, before later listeners release the module";
	EXPECT_TRUE(store.IsTypeTableBound(weapon));
	EXPECT_TRUE(store.IsTypeTableBound(row));
	EXPECT_EQ(registry.GetCounters().TypeTablesDropped, 1u);
	EXPECT_EQ(store.GetTypeTableDrops(weapon), 1u);
	EXPECT_EQ(store.GetTypeTableDrops(row), 0u);
	EXPECT_TRUE(HasAnyFlags(GetFlags(registry.Live(), "/Project/Data/Rifle.frt"), ERecordFlags::StaleTags));
	EXPECT_FALSE(HasAnyFlags(GetFlags(registry.Live(), "/Project/Data/Ammo.frt"), ERecordFlags::StaleTags));
	EXPECT_EQ(registry.GetRevision(), store.GetRevision()) << "published";

	// The same build again: nothing dropped, no revision.
	ASSERT_TRUE(harness.Load("field"));
	EXPECT_EQ(registry.GetCounters().TypeTablesDropped, 1u);
	store.Commit(MakeTypedContent());   // gathered again under base's keys: what Rifle's next pass does
	ASSERT_TRUE(harness.Load("base"));
	EXPECT_EQ(registry.GetCounters().TypeTablesDropped, 2u);
	store.Commit(MakeTypedContent());
	const uint64 revision = store.GetRevision();
	ASSERT_TRUE(harness.Load("base"));
	EXPECT_EQ(store.GetRevision(), revision);
	EXPECT_EQ(registry.GetCounters().TypeTablesDropped, 2u);
	EXPECT_FALSE(HasAnyFlags(GetFlags(registry.Live(), "/Project/Data/Rifle.frt"), ERecordFlags::StaleTags));

	// A load that fails: the module's types are gone, their records StaleTags (gathered schema-free by their next pass)
	// with their tags kept, their tables Unbound.
	ASSERT_FALSE(harness.Module.Load("Core-TestGameThatIsNotBuilt", GetTestBinariesDir()));
	EXPECT_FALSE(store.IsTypeTableBound(weapon));
	EXPECT_FALSE(store.IsTypeTableBound(row));
	EXPECT_TRUE(HasAnyFlags(GetFlags(registry.Live(), "/Project/Data/Rifle.frt"), ERecordFlags::StaleTags));
	EXPECT_TRUE(HasAnyFlags(GetFlags(registry.Live(), "/Project/Data/Ammo.frt"), ERecordFlags::StaleTags))
		<< "its rows' type went";
	EXPECT_EQ(GetIntTag(registry.Live(), "/Project/Data/Rifle.frt", "Damage"), 10);
	EXPECT_EQ(registry.GetRevision(), store.GetRevision());

	// The module back: its tables bound again.
	ASSERT_TRUE(harness.Load("base"));
	EXPECT_TRUE(store.IsTypeTableBound(weapon));
	EXPECT_TRUE(store.IsTypeTableBound(row));
}

/**
 * The snapshot type remap (verification item; critic edits [1], [53]): a snapshot written by a process whose game types
 * have one set of TypeIds, loaded by processes that number them differently or lack the module. Each child prints its
 * TypeIds and writes its dump; "write" commits the fixture under the base variant and writes the snapshot.
 */
int RunTypeRemapChild (std::span<const FString> Arguments)
{
	if (Arguments.size() != 3u)
	{
		return 2;
	}
	const FString variant = Arguments[0];
	const std::filesystem::path dir = Arguments[1].ToPath();
	const bool bWrite = Arguments[2] == "write";
	const std::filesystem::path snapshot = dir / "AssetRegistry.snapshot";
	const SGuid projectId = *SGuid::Parse("0c7e3a4b5d6f47a8b9c0d1e2f3a4b5c6");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 1u });
	const CCoreModuleReleaseListener core;
	CGameModule module(&pool);
	module.SetQuiet(true);
	if (variant != "none")
	{
		platform::SetEnvironmentValue("FRT_TEST_GAME_VARIANT", variant);
		if (!module.Load(ModuleName, GetTestBinariesDir()))
		{
			std::fprintf(stderr, "load: %s\n", module.GetLoadError().CStr());
			return 3;
		}
	}
	const auto writeText = [&] (FStringView Name, const FString& Text)
	{
		return platform::WriteFileBytes(
			dir / Name.ToPath(), std::span<const uint8>(reinterpret_cast<const uint8*>(Text.GetData()), Text.Len()));
	};
	std::printf(
		"weapon=%u row=%u\n", static_cast<unsigned>(FindType(WeaponTypeName)),
		static_cast<unsigned>(FindType(AmmoRowTypeName)));
	CRegistryStore store;
	if (bWrite)
	{
		store.Commit(MakeTypedContent());
		const MountId mounts[] = { ProjectMountId };
		FString error;
		if (!WriteSnapshot(store.Live(), mounts, snapshot, projectId, 0u, &error))
		{
			std::fprintf(stderr, "write: %s\n", error.CStr());
			return 4;
		}
		return writeText("base.txt", Dump(store.Live())) ? 0 : 5;
	}
	const SSnapshotSource sources[] = { SSnapshotSource { snapshot, projectId, false, 0u } };
	const std::vector<SMountUpsert> mounts = MakeMountsDelta().Mounts;
	const SSnapshotLoadResult load = LoadSnapshots(store, sources, mounts);
	if (load.Files.size() != 1u || load.Files[0].State != ESnapshotFileState::Loaded)
	{
		return 6;
	}
	std::printf(
		"dropped=%u stale=%u pending=%u\n", static_cast<unsigned>(load.Files[0].DroppedTypeTables.size()),
		load.Files[0].StaleRecords, store.GetPendingCount());
	if (!writeText(FString::Format("{}.txt", variant).View(), Dump(store.Live())))
	{
		return 7;
	}
	const SStoreTypeRefresh refresh = store.RefreshAllTypeTables();
	std::printf("regathered=%u bound=%u\n", static_cast<unsigned>(refresh.Dropped.size()), refresh.Bound);
	if (variant == "none")
	{
		// The module registers now: what waited binds with no Analyze.
		platform::SetEnvironmentValue("FRT_TEST_GAME_VARIANT", "base");
		if (!module.Load(ModuleName, GetTestBinariesDir()))
		{
			return 8;
		}
		const SStoreTypeRefresh bind = store.RefreshAllTypeTables();
		std::printf(
			"after-module regathered=%u bound=%u pending=%u\n", static_cast<unsigned>(bind.Dropped.size()), bind.Bound,
			store.GetPendingCount());
		if (!writeText("none-bound.txt", Dump(store.Live())))
		{
			return 9;
		}
	}
	return 0;
}

const bool bTypeRemapChildRegistered = test::RegisterChildMode("registry-type-remap", &RunTypeRemapChild);

FString ReadText (const std::filesystem::path& Path)
{
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytesUncached(Path);
	return bytes
		? FString(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())))
		: FString();
}

FString ReplaceAll (FString Text, FStringView From, FStringView To)
{
	FString out;
	FStringView rest = Text.View();
	for (uint32 at = rest.Find(From); at != FStringView::NotFound; at = rest.Find(From))
	{
		out += rest.Left(at);
		out += To;
		rest = rest.RightChop(at + From.Len());
	}
	out += rest;
	return out;
}

TEST(RegistryTypeTablesTest, ASnapshotWrittenUnderOneTypeNumberingLoadsByNameUnderAnother)
{
	ASSERT_TRUE(IsTestGameBuilt());
	const std::filesystem::path dir = std::filesystem::temp_directory_path()
		/ FString::Format("FRT Нумерація типів {}", platform::GetCurrentProcessId()).ToPath();
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	ASSERT_TRUE(std::filesystem::create_directories(dir, ec));
	const auto run = [&] (FStringView Variant, FStringView Role)
	{
		const std::vector<FString> arguments = {
			FString(test::ChildModeSwitch) + "registry-type-remap", FString(Variant), FString::FromPath(dir),
			FString(Role)
		};
		return test::RunProcess(platform::GetExecutablePath(), arguments);
	};

	const test::SProcessResult base = run("base", "write");
	ASSERT_EQ(base.ExitCode, 0) << base.Output.CStr() << base.Errors.CStr();
	const FString baseDump = ReadText(dir / "base.txt");
	ASSERT_TRUE(baseDump.View().Contains("type=TestGame.Weapon assetType=frt.DataAsset")) << baseDump.CStr();

	// Another numbering: the game TypeIds moved (else the test proves nothing), and the load re-gathers nothing.
	const test::SProcessResult insert = run("insert", "read");
	ASSERT_EQ(insert.ExitCode, 0) << insert.Output.CStr() << insert.Errors.CStr();
	const FString firstLine = FString(base.Output.View().SplitFirst('\n').Left);
	ASSERT_NE(FString(insert.Output.View().SplitFirst('\n').Left), firstLine)
		<< "the insert variant did not move the TypeIds: vacuous";
	EXPECT_TRUE(insert.Output.View().Contains("dropped=0 stale=0 pending=0")) << insert.Output.CStr();
	EXPECT_TRUE(insert.Output.View().Contains("regathered=0 bound=0")) << insert.Output.CStr();
	EXPECT_EQ(ReadText(dir / "insert.txt"), baseDump) << "tags, edges and type names equal";

	// Renamed: the records survive through FormerTypeNames, and the one of the renamed type (the weapon; its stored type
	// name is now a FormerTypeName) decodes LoadedThroughRedirect. Nothing else differs.
	const test::SProcessResult renamed = run("renamed", "read");
	ASSERT_EQ(renamed.ExitCode, 0) << renamed.Output.CStr() << renamed.Errors.CStr();
	EXPECT_TRUE(renamed.Output.View().Contains("dropped=0 stale=0 pending=0")) << renamed.Output.CStr();
	const FString renamedDump = ReadText(dir / "renamed.txt");
	EXPECT_TRUE(
		renamedDump.View().Contains("type=TestGame.Blaster assetType=frt.DataAsset importer=Document status=Analyzed "
			"stamp=0000000000000000 cook=Auto chunk=0 flags=Primary|LoadedThroughRedirect"))
		<< renamedDump.CStr();
	EXPECT_EQ(
		ReplaceAll(ReplaceAll(renamedDump, "|LoadedThroughRedirect", ""), "TestGame.Blaster", "TestGame.Weapon"),
		baseDump);

	// No module: the records wait Schemaless | StaleTags with their tags kept; the module registering binds them.
	const test::SProcessResult none = run("none", "read");
	ASSERT_EQ(none.ExitCode, 0) << none.Output.CStr() << none.Errors.CStr();
	EXPECT_TRUE(none.Output.View().Contains("dropped=0 stale=0 pending=3")) << none.Output.CStr();
	const FString waiting = ReadText(dir / "none.txt");
	EXPECT_TRUE(waiting.View().Contains("type=TestGame.Weapon assetType=frt.DataAsset")) << waiting.CStr();
	EXPECT_TRUE(waiting.View().Contains("flags=Primary|StaleTags|Schemaless")) << waiting.CStr();
	EXPECT_TRUE(waiting.View().Contains("tag Damage = 10")) << waiting.CStr();
	EXPECT_TRUE(none.Output.View().Contains("after-module regathered=0 bound=3 pending=0")) << none.Output.CStr();
	EXPECT_EQ(ReadText(dir / "none-bound.txt"), baseDump);
	std::filesystem::remove_all(dir, ec);
}

/**
 * The module barrier and the registry's Analyze work (§6.7, decision 25): results made under the epoch a reload ended are
 * dropped - queued deltas at Discard, completions by the pool - and the passes they belonged to are scanned again once
 * the module is back, so every file ends committed from work of the new epoch, exactly as without the reload.
 */
std::atomic<test_game::SModuleGate*> GAnalyzeGate = nullptr;
std::atomic<BlockInModuleFunction> GBlockInModule = nullptr;
std::atomic<uint32> GBlocked = 0u;

void BlockOnceInModule (FStringView /*MountPath*/)
{
	test_game::SModuleGate* gate = GAnalyzeGate.load();
	const BlockInModuleFunction block = GBlockInModule.load();
	if (gate != nullptr && block != nullptr && GBlocked.fetch_add(1u) == 0u)
	{
		block(gate);
	}
}


// Releases the gate from another thread once the barrier's Gate phase ran (or after 10 s, failing the test).
class CGateReleaser final : public platform::IModuleReleaseListener
{
public:
	explicit CGateReleaser (test_game::SModuleGate& InGate)
		: Gate(InGate)
	{
		bAdded = platform::AddModuleReleaseListener(*this);
		Thread = std::thread([this]
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			while (!bGateSeen.load() && std::chrono::steady_clock::now() < deadline)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			bTimedOut = !bGateSeen.load();
			Gate.Release.store(true);
		});
	}

	virtual ~CGateReleaser () override
	{
		Gate.Release.store(true);
		Thread.join();
		if (bAdded)
		{
			platform::RemoveModuleReleaseListener(*this);
		}
	}

	virtual void OnModuleRelease (platform::EModuleReleasePhase Phase, const platform::SModuleImage& /*Image*/) override
	{
		if (Phase == platform::EModuleReleasePhase::Gate)
		{
			bGateSeen.store(true);
		}
	}

	test_game::SModuleGate& Gate;
	std::thread Thread;
	std::atomic<bool> bGateSeen = false;
	std::atomic<bool> bTimedOut = false;
	bool bAdded = false;
};


TEST(RegistryTypeTablesTest, AReloadDropsTheRegistrysOldEpochWorkAndScansWhatItCutShortAgain)
{
	ASSERT_TRUE(IsTestGameBuilt());
	test::rules::CRulesTree tree("Епоха");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	constexpr uint32 FileCount = 6u;
	for (uint32 i = 0u; i < FileCount; ++i)
	{
		tree.WriteProjectContent(
			FString::Format("Input/IA_Дія{}.frtinputaction", i).View(),
			FString::Format("version: 1\naction: IA_{}\ntype: Button\n", i).View());
	}
	SModuleHarness harness("base");
	ASSERT_TRUE(harness.Load("base"));
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &harness.Pool;
	desc.bLoadSnapshots = false;
	desc.FrameBudgetMs = 0.0;   // one delta a Pump: what the workers produce waits in the queue
	desc.AnalyzeBatchFiles = 1u;
	CAssetRegistry registry(std::move(desc));
	registry.Start();

	// Phase 1: every file analyzed, no result committed yet (completions pumped, the registry's Pump not called once the
	// scan's conversion ran).
	const auto pumpUntil = [&] (auto&& Done, bool bCommit)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
		while (!Done() && std::chrono::steady_clock::now() < deadline)
		{
			harness.Pool.PumpCompletions();
			if (bCommit)
			{
				registry.Pump();
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return Done();
	};
	ASSERT_TRUE(pumpUntil([&]
	{
		return registry.GetScanState() == EScanState::Scanning && registry.GetCounters().Passes == 0u
			&& registry.GetCounters().Committed > 0u;
	}, true));
	ASSERT_TRUE(pumpUntil([&] { return registry.GetCounters().Analyzed >= FileCount; }, false))
		<< registry.GetCounters().Analyzed;

	// Phase 2: the reload drops the queued results (made under the old epoch) and the pass they belonged to.
	ASSERT_TRUE(harness.Load("base"));
	EXPECT_GE(registry.GetCounters().DiscardedDeltas, 1u);

	// Phase 3: the pass is scanned again and every file ends committed, analyzed under the new epoch.
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(pumpUntil([&] { return registry.IsIdle(); }, true));
	uint32 records = 0u;
	registry.Live().ForEachRecord([&] (SRecordId) { ++records; });
	EXPECT_EQ(records, FileCount);
	EXPECT_GE(registry.GetCounters().Analyzed, 2u * FileCount) << "each dropped result analyzed again";

	// A job blocked in the module's code while the barrier runs: the drain waits for it (released after Gate), its
	// completion is discarded with the old epoch, and its file is analyzed once more afterwards.
	test_game::SModuleGate gate;
	GAnalyzeGate = &gate;
	GBlockInModule = reinterpret_cast<BlockInModuleFunction>(harness.Module.FindSymbol(BlockInModuleName));
	ASSERT_NE(GBlockInModule.load(), nullptr);
	GBlocked = 0u;
	registry.SetAnalyzeHookForTest(&BlockOnceInModule);
	tree.WriteProjectContent("Input/IA_Новий.frtinputaction", "version: 1\naction: IA_New\ntype: Button\n");
	const FString paths[] = { "/Project/Input" };
	// Started, but not waited for: the Analyze blocks inside the module.
	const uint64 analyzedBefore = registry.GetCounters().Analyzed;
	(void)registry.ScanPathsSynchronous(paths, 0.0);
	ASSERT_TRUE(test::WaitUntil([&]
	{
		harness.Pool.PumpCompletions();
		registry.Pump();
		return gate.Entered.load();
	}, std::chrono::seconds(20)));
	{
		CGateReleaser releaser(gate);
		GBlockInModule = nullptr;   // the module is about to go: the hook must not call into it again
		ASSERT_TRUE(harness.Load("base"));
		EXPECT_FALSE(releaser.bTimedOut.load());
	}
	EXPECT_EQ(gate.Returned.load(), 1);
	registry.SetAnalyzeHookForTest(nullptr);
	ASSERT_TRUE(pumpUntil([&] { return registry.IsIdle(); }, true));
	EXPECT_TRUE(registry.Live().FindByPath("/Project/Input/IA_Новий.frtinputaction").has_value());
	// Its completion never ran (the drain destroyed it with the old epoch), so the one Analyze counted is the rescan's.
	EXPECT_EQ(registry.GetCounters().Analyzed, analyzedBefore + 1u) << "the blocked job's file analyzed again, once";
	GAnalyzeGate = nullptr;
	registry.ShutDown();
}

// A pass whose files were committed, and whose search for unclaimed ones a reload dropped: nothing looks changed to the scan that
// follows, which has to search all the same.
TEST(RegistryTypeTablesTest, AReloadThatDropsTheSearchForUnclaimedFilesHasItDoneAgain)
{
	ASSERT_TRUE(IsTestGameBuilt());
	test::rules::CRulesTree tree("Нічиє");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Input/IA_Дія.frtinputaction", "version: 1\naction: IA_0\ntype: Button\n");
	SModuleHarness harness("base");
	ASSERT_TRUE(harness.Load("base"));
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &harness.Pool;
	desc.bLoadSnapshots = false;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	const auto pump = [&]
	{
		harness.Pool.PumpCompletions();
		registry.Pump();
	};
	ASSERT_TRUE(test::WaitUntil([&]
	{
		pump();
		return registry.IsIdle();
	}, std::chrono::seconds(60)));
	const auto countUnclaimed = [&]
	{
		uint32 count = 0u;
		registry.Live().ForEachProblem([&] (FStringView, EProblemSource, const SDiagnostic& Diagnostic)
		{
			count += Diagnostic.Code == Rule002 ? 1u : 0u;
		});
		return count;
	};
	EXPECT_EQ(countUnclaimed(), 0u);

	tree.WriteProjectContent("Input/нічиє.bin", "?");
	const FString paths[] = { "/Project/Input" };
	const uint64 committed = registry.GetCounters().Committed;
	(void)registry.ScanPathsSynchronous(paths, 0.0);
	ASSERT_TRUE(test::WaitUntil([&]
	{
		pump();
		return registry.GetCounters().Committed > committed;
	}, std::chrono::seconds(20)));
	EXPECT_EQ(countUnclaimed(), 0u) << "the file is in, and what is said of it is not";
	ASSERT_TRUE(harness.Load("base"));
	ASSERT_TRUE(test::WaitUntil([&]
	{
		pump();
		return registry.IsIdle();
	}, std::chrono::seconds(60)));
	EXPECT_EQ(countUnclaimed(), 1u);
	registry.ShutDown();
}
#else
// Release is monolithic: no game DLL loads, so the tests of Core-TestGame skip, saying why (the store-level tests above run).
TEST(RegistryTypeTablesTest, TheTestGamesReferencesResolveToEveryCoreAssetTypeAndItsCoreStructsStayCores)
{
	GTEST_SKIP() << "Release is monolithic: Core-TestGame exists in Debug and Development only";
}

TEST(RegistryTypeTablesTest, AReloadReGathersExactlyTheTypesWhoseTagSchemaChanged)
{
	GTEST_SKIP() << "Release is monolithic: Core-TestGame exists in Debug and Development only";
}

TEST(RegistryTypeTablesTest, ASnapshotWrittenUnderOneTypeNumberingLoadsByNameUnderAnother)
{
	GTEST_SKIP() << "Release is monolithic: Core-TestGame exists in Debug and Development only";
}

TEST(RegistryTypeTablesTest, AReloadThatDropsTheSearchForUnclaimedFilesHasItDoneAgain)
{
	GTEST_SKIP() << "Release is monolithic: Core-TestGame exists in Debug and Development only";
}

TEST(RegistryTypeTablesTest, AReloadDropsTheRegistrysOldEpochWorkAndScansWhatItCutShortAgain)
{
	GTEST_SKIP() << "Release is monolithic: Core-TestGame exists in Debug and Development only";
}

TEST(RegistryTypeTablesTest, TheRegistryUnbindsRebindsAndReGathersAModulesTypeTablesAcrossItsReloads)
{
	GTEST_SKIP() << "Release is monolithic: Core-TestGame exists in Debug and Development only";
}
#endif
