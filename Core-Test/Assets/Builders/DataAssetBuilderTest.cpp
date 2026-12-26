// The DataAsset builder (Assets/Pipeline/Builders/DataAssetBuilder.h; AssetManager-Design §6.4, §7.1, §7.3, §11.3; M6
// decisions 15 and 22; piece H6). Invariants: a document builds into one Header chunk that is §11.3's container byte for
// byte (magic, versions, byte order, the type's XXH3 id, the cook SchemaHash's first 8 bytes, no layout, no bulk) with
// the type's cooked stream as its payload; that payload, loaded by frt.DataAsset's type, equals the document read as a
// typed value (ReadEffective) for every test type, nested structs, keyed arrays, string maps, optionals and every
// reference kind included, references canonical through the context (decision 22); EditorOnly fields never reach the
// payload; the type's upgraders run at build (v1 -> v3); references are imports as authored with a zero GUID for the
// asset itself, each one an AddReference; text-form references resolve through IBuildContext::ResolvePath and an unknown
// one fails the build; a changed C++ default changes the DefaultsHash the build key carries and the payload; a nested
// `$version` inside a struct value builds, is skipped and is no TYPE003 ([G7]); the builder is facet None, carries its
// BuilderVersions.inl row's version and is a Core builder of the registry in dev builds.
#include <gtest/gtest.h>

#include <algorithm>
#include <vector>

#include "TestCommon.h"
#include "Assets/Types/DataTypeDriver.h"
#include "Assets/Types/DataTypesTestTypes.h"
#include "Reflect/WalkerTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/BuilderGuard.h"
#include "Assets/Pipeline/BuilderRegistry.h"
#include "Assets/Pipeline/Builders/DataAssetBuilder.h"
#include "Assets/Types/CookedContainer.h"
#include "Assets/Types/DataAssetType.h"
#include "BuildConfig.h"
#include "Reflect/CookedWriter.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::datatypes;


namespace
{
constexpr FStringLiteral WeaponPath = "/Project/Data/Rifle.frt";

// What a typed value holds for the cook (references as their 64-bit ids, EditorOnly fields left out).
std::vector<uint8> CookFingerprint (reflect::TypeId Type, const void* Value)
{
	struct SIdSink
	{
		static uint32 Import (void* /*User*/, SAssetId64 Target, EDepFlags /*Flags*/)
		{
			return static_cast<uint32>(Target.Value ^ (Target.Value >> 32u));
		}
	};
	std::vector<uint8> bytes;
	EXPECT_TRUE(reflect::cooked::WriteValue(
		reflect::CTypeRegistry::Get(), Type, Value, reflect::cooked::EVariant::Cook,
		reflect::cooked::SReferenceSink { nullptr, &SIdSink::Import }, bytes));
	return bytes;
}

// The document read as a typed value onto a fresh default instance (ReadEffective), as its fingerprint.
std::vector<uint8> TreeFingerprint (reflect::TypeId Type, FStringView Document)
{
	const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(Type);
	std::vector<uint8> storage(info->Size + info->Alignment);
	void* object = storage.data()
		+ (info->Alignment - reinterpret_cast<uintptr_t>(storage.data()) % info->Alignment) % info->Alignment;
	info->Desc->Construct(object);
	const reflect::CDataTree tree = ParseText(Document);
	const reflect::HDataNode layers[] = { tree.GetRoot() };
	reflect::SWalkReport report;
	EXPECT_TRUE(reflect::ReadEffective(Type, layers, object, {}, &report));
	std::vector<uint8> fingerprint = CookFingerprint(Type, object);
	info->Desc->Destruct(object);
	return fingerprint;
}

FString WeaponDocument ()
{
	return FString::Format(
		"$type: H6Test.Weapon\n"
		"$version: 3\n"
		"DisplayName: Rifle\n"
		"Damage: 42.5\n"
		"Recoil: {{ X: 0.25, Y: -1 }}\n"
		"Stats: {{ Health: 80 }}\n"
		"Modes:\n"
		"  Burst: {{ Rate: 900 }}\n"
		"  Auto: {{ Rate: 750 }}\n"
		"Counts: {{ Ammo: 30, Grenades: 2 }}\n"
		"Charge: 4\n"
		"Muzzle: {{ $asset: {0}, path: /Project/Data/Target.frt }}\n"
		"Icon: {{ $asset: {0}, path: /Project/Data/Target.frt }}\n"
		"Ammo: {{ $asset: {1}, row: Heavy, path: /Project/Data/Ammo.frt }}\n"
		"SoftAmmo: {{ $asset: {1}, row: Light, path: /Project/Data/Ammo.frt }}\n"
		"Notes: do-not-ship\n",
		TargetGuid, TableGuid);
}
}


TEST(DataAssetBuilderTest, TheHeaderIsTheCookedContainerAndThePayloadHasGoldenBytes)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	ASSERT_TRUE(types.Scope.IsRegistered());
	CFakeBuildContext context(
		"$type: H6Test.Simple\nValue: 3\nText: hi\n", "/Project/Data/Simple.frt", MakeGuid(SelfGuid), types.Simple);
	const std::optional<std::vector<uint8>> header = BuildHeader(GetDataAssetBuilder(), context);
	ASSERT_TRUE(header.has_value()) << context.Describe().CStr();
	EXPECT_TRUE(context.Diagnostics.empty()) << context.Describe().CStr();
	EXPECT_EQ(context.SourceReads, 1u);

	const reflect::STypeInfo& info = *reflect::CTypeRegistry::Get().Get(types.Simple);
	std::vector<uint8> expected = { 'F', 'R', 'T', 'C', 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	AppendCookedLe(expected, hash::Xxh3_64(FStringView("H6Test.Simple")), 8u);
	AppendCookedLe(expected, ReadCookedLe(std::span<const uint8>(info.Schema.SchemaHashCook.Bytes), 0u, 8u), 8u);
	AppendCookedLe(expected, 0u, 8u);    // LayoutHash
	AppendCookedLe(expected, 0u, 4u);    // BulkCount
	AppendCookedLe(expected, 64u, 4u);   // PayloadOffset: 52 rounded up to 16
	AppendCookedLe(expected, 14u, 4u);   // PayloadSize
	expected.resize(64u, 0u);
	// The payload: Value 3 (i32), Text "hi" (u32 length + bytes), Scale's C++ default 1.0f.
	const uint8 payload[] = { 3, 0, 0, 0, 2, 0, 0, 0, 'h', 'i', 0x00, 0x00, 0x80, 0x3F };
	expected.insert(expected.end(), std::begin(payload), std::end(payload));
	EXPECT_EQ(*header, expected);
}

TEST(DataAssetBuilderTest, ACookedPayloadLoadsAsTheDocumentReadsForEveryTestType)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	walktest::SWalkTypes walk;
	ASSERT_TRUE(types.Scope.IsRegistered());
	ASSERT_TRUE(walk.Types.IsRegistered());
	const FString loadout = FString::Format(
		"$type: WalkTest.Loadout\nDisplayName: Kit\nDamage: 12.5\nPrecise: 0.125\nSmall: -7\nBig: 18446744073709551615\nbAuto: true\n"
		"DamageType: Shock\nModes: [Burst, Auto]\nRecoil: {{ Pitch: 3 }}\nSway: {{ Yaw: 4 }}\nAmmo: [1, 2, 3]\n"
		"FireModes:\n  Single: {{ Rate: 300 }}\n  Auto: {{ Rate: 900, Burst: 3 }}\nCounts: {{ a: 1, b: 2 }}\nCharge: 9\n"
		"Muzzle: {{ $asset: {0}, path: /Project/Data/Target.frt }}\nIcon: {{ $asset: {1}, path: /Project/UI/Icon.frt }}\n"
		"AmmoRow: {{ $asset: {2}, row: Rifle556, path: /Project/Data/Ammo.frt }}\nTint: [0.5, 0.25, 1]\nMagazineSize: 40\n"
		"Notes: editor\nHealth: {{ Current: 50 }}\nParts: {{ Arm: {{ Max: 20 }} }}\n",
		walktest::TargetGuid, walktest::IconGuid, walktest::TableGuid);
	struct SCase
	{
		reflect::TypeId Type;
		FString Document;
	};
	const SCase cases[] = {
		{ types.Simple, FString("$type: H6Test.Simple\nText: Привіт 世界\nScale: -0.5\n") },
		{ types.Target, FString("$type: H6Test.Target\nValue: -12\n") },
		{ types.Weapon, WeaponDocument() },
		{ types.Weapon, FString("$type: H6Test.Weapon\n") },
		{ walk.Loadout, loadout },
	};
	CTypeDriver driver;
	uint32 n = 0u;
	for (const SCase& testCase : cases)
	{
		SCOPED_TRACE(testCase.Document.CStr());
		const SGuid guid = MakeGuid(SelfGuid);
		CFakeBuildContext context(testCase.Document.View(), "/Project/Data/Case.frt", guid, testCase.Type);
		const std::optional<std::vector<uint8>> header = BuildHeader(GetDataAssetBuilder(), context);
		ASSERT_TRUE(header.has_value()) << context.Describe().CStr();
		const std::vector<std::vector<uint8>> chunks { *header };
		const SDriveResult loaded = driver.Load(
			GetDataAssetType(), chunks, SAssetId { guid, ++n }, EAssetTypeIndex::DataAsset, testCase.Type,
			reflect::InvalidTypeId);
		ASSERT_EQ(loaded.Finalize, EFinalizeResult::Done) << loaded.ErrorText.CStr();
		EXPECT_EQ(
			CookFingerprint(testCase.Type, loaded.Payload), TreeFingerprint(testCase.Type, testCase.Document.View()));
	}
}

TEST(DataAssetBuilderTest, EditorOnlyFieldsNeverReachThePayload)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	const FString document = WeaponDocument();
	CFakeBuildContext context(document.View(), WeaponPath, MakeGuid(SelfGuid), types.Weapon);
	const std::optional<std::vector<uint8>> header = BuildHeader(GetDataAssetBuilder(), context);
	ASSERT_TRUE(header.has_value()) << context.Describe().CStr();
	const FStringView secret("do-not-ship");
	EXPECT_EQ(
		std::search(header->begin(), header->end(), secret.GetData(), secret.GetData() + secret.Len()), header->end());

	CTypeDriver driver;
	const std::vector<std::vector<uint8>> chunks { *header };
	const SDriveResult loaded = driver.Load(
		GetDataAssetType(), chunks, context.Asset.Id, EAssetTypeIndex::DataAsset, types.Weapon, reflect::InvalidTypeId);
	ASSERT_EQ(loaded.Finalize, EFinalizeResult::Done) << loaded.ErrorText.CStr();
	const SWeapon& weapon = *static_cast<const SWeapon*>(loaded.Payload);
	EXPECT_TRUE(weapon.Notes.IsEmpty()) << "an EditorOnly field keeps its C++ default at run time";
	EXPECT_EQ(weapon.DisplayName, FStringView("Rifle"));
}

TEST(DataAssetBuilderTest, TheTypesUpgradersRunFromVersionOneToThreeAtBuild)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	CFakeBuildContext context(
		"$type: H6Test.Weapon\n$version: 1\nDmg: 5\n", WeaponPath, MakeGuid(SelfGuid), types.Weapon);
	const std::optional<std::vector<uint8>> header = BuildHeader(GetDataAssetBuilder(), context);
	ASSERT_TRUE(header.has_value()) << context.Describe().CStr();
	CTypeDriver driver;
	const std::vector<std::vector<uint8>> chunks { *header };
	const SDriveResult loaded = driver.Load(
		GetDataAssetType(), chunks, context.Asset.Id, EAssetTypeIndex::DataAsset, types.Weapon, reflect::InvalidTypeId);
	ASSERT_EQ(loaded.Finalize, EFinalizeResult::Done) << loaded.ErrorText.CStr();
	EXPECT_EQ(static_cast<const SWeapon*>(loaded.Payload)->Damage, 10.f)
		<< "v1 Dmg 5 -> v2 DamageBase 5 -> v3 Damage 10";
}

TEST(DataAssetBuilderTest, ReferencesAreImportsAsAuthoredWithAZeroGuidForTheAssetItselfAndLoadCanonical)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	const SGuid self = MakeGuid(SelfGuid);
	const FString document = FString::Format(
		"$type: H6Test.Weapon\nMuzzle: {{ $asset: {0} }}\nIcon: {{ $asset: {1} }}\nAmmo: {{ $asset: {2}, row: Heavy }}\n"
		"SoftAmmo: {{ $asset: {2}, row: Light, id: $00000000000000ab }}\n",
		TargetGuid, SelfGuid, TableGuid);
	CFakeBuildContext context(document.View(), WeaponPath, self, types.Weapon);
	const std::optional<std::vector<uint8>> header = BuildHeader(GetDataAssetBuilder(), context);
	ASSERT_TRUE(header.has_value()) << context.Describe().CStr();
	SCookedDataView view;
	ASSERT_TRUE(ReadCookedDataChunk(*header, view));
	// First use in descriptor order: Muzzle, Icon, then the table both row references share.
	ASSERT_EQ(view.ImportCount, 3u);
	EXPECT_EQ(view.GetImport(0u), (SCookedImport { MakeGuid(TargetGuid), 0u }));
	EXPECT_EQ(view.GetImport(1u), (SCookedImport { SGuid {}, 0u })) << "the asset itself: a zero GUID";
	EXPECT_EQ(view.GetImport(2u), (SCookedImport { MakeGuid(TableGuid), 0u }));
	ASSERT_EQ(context.References.size(), 3u);
	EXPECT_EQ(context.References[0].first, (SAssetId { MakeGuid(TargetGuid), 0u }));
	EXPECT_TRUE(HasAnyFlags(context.References[0].second, EDepFlags::Hard));
	EXPECT_FALSE(HasAnyFlags(context.References[1].second, EDepFlags::Hard)) << "Icon is soft";
	EXPECT_TRUE(HasAnyFlags(context.References[2].second, EDepFlags::Row));

	// Loaded: the target's authored id resolves through an alias to its canonical id (decision 22); the self import is the
	// slot's own id; row ids stay as written.
	CTypeDriver driver;
	const SAssetId64 canonical { 0x00c0ffee12345678ull };
	driver.Aliases.emplace(TargetId().Value, canonical);
	const std::vector<std::vector<uint8>> chunks { *header };
	const SDriveResult loaded = driver.Load(
		GetDataAssetType(), chunks, SAssetId { self, 0u }, EAssetTypeIndex::DataAsset, types.Weapon,
		reflect::InvalidTypeId);
	ASSERT_EQ(loaded.Finalize, EFinalizeResult::Done) << loaded.ErrorText.CStr();
	const SWeapon& weapon = *static_cast<const SWeapon*>(loaded.Payload);
	EXPECT_EQ(weapon.Muzzle.Id, canonical);
	EXPECT_EQ(weapon.Icon.Id, MakeAssetId64(SAssetId { self, 0u }));
	EXPECT_EQ(weapon.Ammo.Table, TableId());
	EXPECT_EQ(weapon.Ammo.RowId, RowIdOf("Heavy"));
	EXPECT_EQ(weapon.SoftAmmo.RowId, 0xabu) << "a pinned row id as written";
}

TEST(DataAssetBuilderTest, TextFormReferencesResolveThroughTheContextAndAnUnknownOneFailsTheBuild)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	{
		CFakeBuildContext context(
			"$type: H6Test.Weapon\nMuzzle: /Project/Data/Target.frt\nAmmo: DataTable:Ammo#Heavy\n", WeaponPath,
			MakeGuid(SelfGuid), types.Weapon);
		context.Paths.emplace_back(FString("/Project/Data/Target.frt"), SAssetId { MakeGuid(TargetGuid), 0u });
		context.Paths.emplace_back(FString("DataTable:Ammo#Heavy"), SAssetId { MakeGuid(TableGuid), RowIdOf("Heavy") });
		const std::optional<std::vector<uint8>> header = BuildHeader(GetDataAssetBuilder(), context);
		ASSERT_TRUE(header.has_value()) << context.Describe().CStr();
		EXPECT_EQ(context.PathsAsked.size(), 2u) << "each text a recorded Build:Path input";
		SCookedDataView view;
		ASSERT_TRUE(ReadCookedDataChunk(*header, view));
		ASSERT_EQ(view.ImportCount, 2u);
		EXPECT_EQ(view.GetImport(0u), (SCookedImport { MakeGuid(TargetGuid), 0u }));
		EXPECT_EQ(view.GetImport(1u), (SCookedImport { MakeGuid(TableGuid), 0u }));
	}
	{
		CFakeBuildContext context(
			"$type: H6Test.Weapon\nMuzzle: /Project/Data/Gone.frt\n", WeaponPath, MakeGuid(SelfGuid), types.Weapon);
		EBuildResult result = EBuildResult::Ok;
		EXPECT_FALSE(BuildHeader(GetDataAssetBuilder(), context, {}, &result).has_value());
		EXPECT_EQ(result, EBuildResult::Failed);
		EXPECT_TRUE(context.HasCode(Data009)) << context.Describe().CStr();
	}
}

TEST(DataAssetBuilderTest, AChangedCppDefaultChangesTheDefaultsHashTheKeyCarriesAndThePayload)
{
	FRT_TEST_MEMORY_POOL();
	const FStringView document("$type: H6Test.Simple\nText: same\n");   // Value left to its C++ default
	std::vector<uint8> seven;
	hash::SContentHash sevenDefaults;
	{
		STypes types;
		CFakeBuildContext context(document, "/Project/Data/Simple.frt", MakeGuid(SelfGuid), types.Simple);
		seven = BuildHeader(GetDataAssetBuilder(), context).value_or(std::vector<uint8> {});
		sevenDefaults = reflect::CTypeRegistry::Get().Get(types.Simple)->Schema.DefaultsHash;
	}
	ASSERT_FALSE(seven.empty());
	test::CScopedTestTypes nine { test::TypeDescOf<SSimpleNine>() };
	ASSERT_TRUE(nine.IsRegistered());
	const reflect::TypeId simple = test::CScopedTestTypes::Find<SSimpleNine>();
	CFakeBuildContext context(document, "/Project/Data/Simple.frt", MakeGuid(SelfGuid), simple);
	const std::optional<std::vector<uint8>> header = BuildHeader(GetDataAssetBuilder(), context);
	ASSERT_TRUE(header.has_value()) << context.Describe().CStr();
	EXPECT_NE(reflect::CTypeRegistry::Get().Get(simple)->Schema.DefaultsHash, sevenDefaults)
		<< "the build service's StaticKey carries DefaultsHash: the key changes";
	SCookedDataView before;
	SCookedDataView after;
	ASSERT_TRUE(ReadCookedDataChunk(seven, before));
	ASSERT_TRUE(ReadCookedDataChunk(*header, after));
	EXPECT_EQ(ReadCookedLe(before.Payload, 0u, 4u), 7u);
	EXPECT_EQ(ReadCookedLe(after.Payload, 0u, 4u), 9u) << "the payload follows the new default";
}

TEST(DataAssetBuilderTest, ANestedVersionKeyInAStructValueBuildsIsSkippedAndIsNoType003)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	CFakeBuildContext nested(
		"$type: H6Test.Weapon\nStats: { $version: 1, Health: 5 }\n", WeaponPath, MakeGuid(SelfGuid), types.Weapon);
	CFakeBuildContext plain(
		"$type: H6Test.Weapon\nStats: { Health: 5 }\n", WeaponPath, MakeGuid(SelfGuid), types.Weapon);
	const std::optional<std::vector<uint8>> withVersion = BuildHeader(GetDataAssetBuilder(), nested);
	const std::optional<std::vector<uint8>> without = BuildHeader(GetDataAssetBuilder(), plain);
	ASSERT_TRUE(withVersion.has_value()) << nested.Describe().CStr();
	ASSERT_TRUE(without.has_value());
	EXPECT_EQ(*withVersion, *without);
	EXPECT_FALSE(nested.HasCode(Type003)) << nested.Describe().CStr();
}

TEST(DataAssetBuilderTest, AWorkerConstructibleTypeIsBuiltOnTheWorkerAndTheOtherInFinalizeOnTheMainThread)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	ASSERT_TRUE(reflect::CTypeRegistry::Get().Get(types.Probe)->bWorkerConstructible);
	ASSERT_FALSE(reflect::CTypeRegistry::Get().Get(types.HeavyProbe)->bWorkerConstructible);
	CTypeDriver driver;
	const uint64 main = HashThisThread();
	uint32 n = 0u;
	const std::pair<reflect::TypeId, FStringView> cases[] = {
		{ types.Probe, FStringView("$type: H6Test.Probe\nValue: 5\n") },
		{ types.HeavyProbe, FStringView("$type: H6Test.HeavyProbe\nValues: [1, 2]\n") },
	};
	for (const auto& [type, text] : cases)
	{
		CFakeBuildContext context(text, "/Project/Data/Probe.frt", MakeGuid(SelfGuid), type);
		const std::optional<std::vector<uint8>> header = BuildHeader(GetDataAssetBuilder(), context);
		ASSERT_TRUE(header.has_value()) << context.Describe().CStr();
		GetProbeThread().store(0u);
		const std::vector<std::vector<uint8>> chunks { *header };
		const SDriveResult loaded = driver.Load(
			GetDataAssetType(), chunks, SAssetId { MakeGuid(SelfGuid), ++n }, EAssetTypeIndex::DataAsset, type,
			reflect::InvalidTypeId);
		ASSERT_EQ(loaded.Finalize, EFinalizeResult::Done) << loaded.ErrorText.CStr();
		const uint64 worker = static_cast<uint64>(std::hash<std::thread::id> {}(driver.DecodeThread));
		ASSERT_NE(worker, main);
		if (type == types.Probe)
		{
			EXPECT_TRUE(loaded.bWorkerPayload);
			EXPECT_TRUE(loaded.bPayloadInFirstBlock) << "the instance's block is Blocks[0], as SDecodeOutput says";
			EXPECT_EQ(loaded.DecodedBlocks, 1u) << "the Header chunk is not kept";
			EXPECT_EQ(GetProbeThread().load(), worker) << "built by Decode, on the worker";
			EXPECT_EQ(static_cast<const SProbe*>(loaded.Payload)->Value, 5);
		}
		else
		{
			EXPECT_FALSE(loaded.bWorkerPayload);
			EXPECT_EQ(GetProbeThread().load(), main) << "TLSF: built in Finalize, on the main thread";
			EXPECT_EQ(static_cast<const SHeavyProbe*>(loaded.Payload)->Values.Count(), 2u);
		}
	}
}

TEST(DataAssetBuilderTest, AnImportIndexOutsideTheTableIsLoad004)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	const FString document = FString::Format("$type: H6Test.Weapon\nMuzzle: {{ $asset: {0} }}\n", TargetGuid);
	CFakeBuildContext context(document.View(), WeaponPath, MakeGuid(SelfGuid), types.Weapon);
	std::optional<std::vector<uint8>> header = BuildHeader(GetDataAssetBuilder(), context);
	ASSERT_TRUE(header.has_value()) << context.Describe().CStr();
	// The stream still names import 0, but the table now has none.
	ASSERT_EQ(ReadCookedLe(*header, 12u, 4u), 1u);
	(*header)[12] = 0u;
	CTypeDriver driver;
	const std::vector<std::vector<uint8>> chunks { *header };
	const SDriveResult loaded = driver.Load(
		GetDataAssetType(), chunks, context.Asset.Id, EAssetTypeIndex::DataAsset, types.Weapon, reflect::InvalidTypeId);
	EXPECT_EQ(loaded.Finalize, EFinalizeResult::Failed);
	EXPECT_EQ(loaded.ErrorCode, Load004) << loaded.ErrorText.CStr();
	EXPECT_EQ(loaded.Payload, nullptr);
}

TEST(DataAssetBuilderTest, ADecoderRefusesAHeaderOfAnotherTypeOrSchema)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	CFakeBuildContext context(
		"$type: H6Test.Simple\nValue: 1\n", "/Project/Data/Simple.frt", MakeGuid(SelfGuid), types.Simple);
	const std::optional<std::vector<uint8>> header = BuildHeader(GetDataAssetBuilder(), context);
	ASSERT_TRUE(header.has_value());
	CTypeDriver driver;
	const std::vector<std::vector<uint8>> chunks { *header };
	const SDriveResult wrongType = driver.Load(
		GetDataAssetType(), chunks, context.Asset.Id, EAssetTypeIndex::DataAsset, types.Target, reflect::InvalidTypeId);
	EXPECT_EQ(wrongType.Decode, EDecodeResult::Failed);
	EXPECT_EQ(wrongType.ErrorCode, Load001);
	std::vector<std::vector<uint8>> changed { *header };
	changed[0][24] ^= 0x01u;   // the SchemaHash
	const SDriveResult wrongSchema = driver.Load(
		GetDataAssetType(), changed, SAssetId { MakeGuid(SelfGuid), 2u }, EAssetTypeIndex::DataAsset, types.Simple,
		reflect::InvalidTypeId);
	EXPECT_EQ(wrongSchema.Decode, EDecodeResult::Failed);
	EXPECT_EQ(wrongSchema.ErrorCode, Load001) << wrongSchema.ErrorText.CStr();
}

TEST(DataAssetBuilderTest, TheBuilderIsFacetNoneCarriesItsRowsVersionAndIsACoreBuilder)
{
	const SAssetBuilderInfo& info = GetDataAssetBuilder().GetInfo();
	EXPECT_EQ(FStringView(info.Name), FStringView(DataAssetBuilderName));
	EXPECT_EQ(info.Facet, ETargetFacet::None);
	EXPECT_EQ(info.Cache, ECachePolicy::Store);
	const SBuilderInfo* const row = FindBuilder(DataAssetBuilderName);
	ASSERT_NE(row, nullptr) << "Assets/BuilderVersions.inl has a DataAsset row";
	EXPECT_EQ(info.Version, row->Version);
#if FRT_WITH_DEV_TOOLS
	const std::optional<SRegisteredBuilder> registered = CBuilderRegistry::Get().Find(DataAssetBuilderName);
	ASSERT_TRUE(registered.has_value());
	EXPECT_EQ(registered->Builder, &GetDataAssetBuilder());
	EXPECT_EQ(registered->Origin, EBuilderOrigin::Core);
#endif
}
