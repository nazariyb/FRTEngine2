// The raw-file resolvers (Assets/Catalog/RawFilePaths.h; AssetManager-Design §14.1; M7 decisions 10, 11): how the material
// bridge turns a decided texture's id into the file CTextureManager loads until M8. Over a registry of a scratch project
// under a non-ASCII path and records committed as the registry's own (CommitForTest). Invariants:
// - the dev resolver (CreateRegistryRawFilePaths) maps a record's id to the absolute path of its file - its mount path
//   through the mount table - for /Project and /Engine alike, and a sub-entry's id to its file's;
// - an id the live view does not hold (unknown, invalid, removed) resolves to an empty path, never to a guess;
// - it reads the live view at each call: a record committed after the resolver was made resolves.
// The cooked resolver (CreateCookedRawFilePaths, piece I7), over a cooked registry with raw records (M7 decision 11)
// written into a package-shaped temp directory and mounted from it, with the package's mount table (/Project ->
// <package>/Content, /Engine -> <package>/Engine/Content, as CMountTable::ForPackage lays it out):
// - a raw record's id maps to <package>/Content/... or <package>/Engine/Content/... through its mount path, a sub-asset's
//   to its file's, also where its label or its file name holds '#' (glTF's "image:#0", "image:Sky#2"): the split whose
//   label is the record's SubId; a sub-asset renamed through SubAssets.Renamed (its old label's id) maps to the longest
//   file part the package ships, or to nothing when it ships none; an alias of a raw record's id (a former GUID a material
//   still holds) maps as the record's own;
// - a cooked record's id, an unknown id and the invalid id map to an empty path.
// The registry resolver is dev only (its case skips in Release); the cooked one runs in every configuration.
#include <gtest/gtest.h>

#include <filesystem>
#include <memory>

#include "Assets/Registry/AssetRegistryTestAccess.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Rules/RulesTestUtils.h"

#include "Assets/AssetRegistry.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Catalog/RawFilePaths.h"
#include "Assets/Cook/CookedRegistryWriter.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::registry_test;


#if FRT_WITH_DEV_TOOLS
namespace
{
SAssetId64 Id64Of (FStringView MountPath, uint64 SubId = 0u)
{
	return MakeAssetId64(SAssetId { MakeProvisionalGuid(MountPath), SubId });
}
}
#endif


TEST(RawFilePaths, TheRegistryResolverMapsARecordsIdToItsFileThroughTheMountTable)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the registry resolver is dev only";
#else
	test::rules::CRulesTree tree("Сирі файли 原始文件");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	const std::shared_ptr<const CMountTable> mounts = std::make_shared<const CMountTable>(tree.Resolve());
	SAssetRegistryDesc desc;
	desc.Mounts = mounts;
	desc.Pool = &pool;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));

	const FStringView rock = "/Project/Textures/Камінь Rock.png";
	const FStringView noise = "/Engine/Textures/Noise.png";
	const FStringView hero = "/Project/Models/Hero.gltf";
	const uint64 body = MakeSubId("mesh:Body");
	{
		SRegistryDelta delta;
		AddTexture(delta, rock);
		AddTexture(delta, noise);
		delta.FileUpserts.push_back(MakeFile(hero));
		SRecordUpsert model = MakeRecord(hero, reflect::core_types::Get().Model, "Model.Gltf");
		model.SubEntries.push_back(SSubEntryDecl { "mesh:Body", body, reflect::core_types::Get().Mesh, ERecordFlags::None, {} });
		delta.RecordUpserts.push_back(std::move(model));
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}

	const std::unique_ptr<IRawFilePaths> paths = CreateRegistryRawFilePaths(registry, *mounts);
	ASSERT_NE(paths, nullptr);
	const std::filesystem::path projectContent = tree.Tree.ProjectContent();
	const std::filesystem::path engineContent = tree.Tree.EngineContent();
	EXPECT_EQ(FString::FromPath(paths->Resolve(Id64Of(rock)).lexically_normal()),
		FString::FromPath((projectContent / FStringView("Textures/Камінь Rock.png").ToPath()).lexically_normal()));
	EXPECT_EQ(FString::FromPath(paths->Resolve(Id64Of(noise)).lexically_normal()),
		FString::FromPath((engineContent / "Textures" / "Noise.png").lexically_normal()));
	EXPECT_EQ(FString::FromPath(paths->Resolve(Id64Of(hero, body)).lexically_normal()),
		FString::FromPath((projectContent / "Models" / "Hero.gltf").lexically_normal())) << "a sub-entry's file is its owner's";

	// Nothing the live view holds: empty.
	EXPECT_TRUE(paths->Resolve(Id64Of("/Project/Textures/Missing.png")).empty());
	EXPECT_TRUE(paths->Resolve(SAssetId64 {}).empty());
	EXPECT_TRUE(paths->Resolve(Id64Of(hero, MakeSubId("mesh:Gone"))).empty());

	// The live view at each call: a record committed now resolves through the same resolver; a removed one stops.
	const FStringView late = "/Project/Textures/Late.png";
	{
		SRegistryDelta delta;
		AddTexture(delta, late);
		delta.FileRemoves.push_back(FString(noise));
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	EXPECT_EQ(FString::FromPath(paths->Resolve(Id64Of(late)).lexically_normal()),
		FString::FromPath((projectContent / "Textures" / "Late.png").lexically_normal()));
	EXPECT_TRUE(paths->Resolve(Id64Of(noise)).empty());
	registry.ShutDown();
#endif
}


namespace
{
// A package-shaped directory below TEMP (Content/, Engine/Content/, Engine/Config/), removed however the test ends.
class CScopedPackage
{
public:
	CScopedPackage ()
		: Dir(std::filesystem::temp_directory_path() / FString::Format("FRT Пакунок 包 {}", platform::GetCurrentProcessId()).ToPath())
	{
		(void)platform::RemoveTree(Dir);
		std::error_code ec;
		for (const std::filesystem::path& sub : { Dir / "Content", Dir / "Engine" / "Content", Dir / "Engine" / "Config" })
		{
			std::filesystem::create_directories(sub, ec);
		}
	}

	~CScopedPackage () { (void)platform::RemoveTree(Dir); }

	CScopedPackage (const CScopedPackage&) = delete;
	CScopedPackage& operator= (const CScopedPackage&) = delete;

	std::filesystem::path Dir;
};

SGuid CookedGuidOf (const char* Text)
{
	return SGuid::Parse(Text).value_or(SGuid {});
}
}


TEST(RawFilePaths, TheCookedResolverMapsARawRecordToItsFileInThePackageThroughThePackageMountTable)
{
	const SAssetId rock { CookedGuidOf("1a2b3c4d5e6f4a7b8c9d0e1f2a3b4c5d"), 0u };
	const SAssetId noise { CookedGuidOf("2b3c4d5e6f7a4b8c9d0e1f2a3b4c5d6e"), 0u };
	const SAssetId body { CookedGuidOf("3c4d5e6f7a8b4c9d8e1f2a3b4c5d6e7f"), MakeSubId("mesh:Body") };
	const SAssetId font { CookedGuidOf("4d5e6f7a8b9c4d0e9f2a3b4c5d6e7f8a"), 0u };
	const SAssetId64 formerRock = MakeAssetId64(SAssetId { CookedGuidOf("5e6f7a8b9c0d4e1f8a3b4c5d6e7f8a9b"), 0u });
	constexpr FStringLiteral rockPath = "/Project/Textures/Камінь Rock.png";
	constexpr FStringLiteral noisePath = "/Engine/Textures/Шум.png";
	constexpr FStringLiteral heroPath = "/Project/Models/Герой.gltf";

	// The cook's description: three raw records, one cooked frt.Raw record, and an alias of the texture.
	SCookedRegistryDesc desc;
	desc.Target = GetCurrentTarget();
	desc.bDebugNames = false;
	for (const EAssetTypeIndex type : { EAssetTypeIndex::Texture, EAssetTypeIndex::Mesh, EAssetTypeIndex::Raw })
	{
		desc.Types.push_back(*DescribeCookedAssetType(type));
		if (const std::optional<SCookedTypeDesc> reflected = DescribeCookedReflectedType(GetReflectedTypeOf(type)))
		{
			desc.Types.push_back(*reflected);
		}
	}
	const auto add = [&] (SAssetId Id, EAssetTypeIndex Type, FString MountPath, bool bRaw) -> SCookedRecordDesc&
	{
		SCookedRecordDesc& record = desc.Records.emplace_back();
		record.Id = Id;
		record.AssetType = FString(CAssetTypeRegistry::Get().Get(Type).Name);
		const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(GetReflectedTypeOf(Type));
		record.Type = info != nullptr ? FString(info->Name) : FString();
		record.Flags = bRaw ? cooked_registry::RecordFlagRaw : uint16 { 0u };
		record.DebugName = MountPath;
		record.Paths = { std::move(MountPath) };
		return record;
	};
	add(rock, EAssetTypeIndex::Texture, FString(rockPath), true);
	add(noise, EAssetTypeIndex::Texture, FString(noisePath), true);
	add(body, EAssetTypeIndex::Mesh, FString::Format("{}#mesh:Body", heroPath), true);
	SCookedRecordDesc& cooked = add(font, EAssetTypeIndex::Raw, FString("/Engine/Fonts/Шрифт.ttf"), false);
	cooked.Chunks.push_back(SCookedChunkDesc { EIoChunkKind::Header, EChunkCodec::None, 0u, 6u, 6u, hash::HashContent(FStringView("header").AsBytes()) });
	desc.Aliases.emplace_back(formerRock, MakeAssetId64(rock));
	std::vector<uint8> bytes;
	FString error;
	ASSERT_TRUE(WriteCookedRegistry(desc, bytes, nullptr, &error)) << error.CStr();

	const CScopedPackage package;
	ASSERT_TRUE(platform::WriteFileBytes(package.Dir / "Content" / CookedRegistryFileName.ToPath(), bytes));
	CCookedRegistry registry;
	SDiagnostic mountError;
	ASSERT_TRUE(registry.Mount(package.Dir / "Content", GetCurrentTarget(), &mountError)) << mountError.Message.CStr();
	// The package's mounts, as CMountTable::ForPackage lays them out: /Engine at <package>/Engine/Content, /Project at
	// <package>/Content.
	SMountRoots roots;
	roots.EngineDir = package.Dir / "Engine";
	roots.EngineContentDir = package.Dir / "Engine" / "Content";
	roots.EngineConfigDir = package.Dir / "Engine" / "Config";
	roots.ProjectDir = package.Dir;
	std::vector<SDiagnostic> diagnostics;
	const CMountTable mounts = CMountTable::Resolve(roots, &diagnostics);
	ASSERT_TRUE(diagnostics.empty()) << diagnostics.front().Message.CStr();

	const std::unique_ptr<IRawFilePaths> paths = CreateCookedRawFilePaths(registry, mounts);
	ASSERT_NE(paths, nullptr);
	const auto normal = [] (const std::filesystem::path& Path) { return FString::FromPath(Path.lexically_normal()); };
	EXPECT_EQ(normal(paths->Resolve(MakeAssetId64(rock))), normal(package.Dir / "Content" / FStringView("Textures/Камінь Rock.png").ToPath()));
	EXPECT_EQ(normal(paths->Resolve(MakeAssetId64(noise))), normal(package.Dir / "Engine" / "Content" / FStringView("Textures/Шум.png").ToPath()));
	EXPECT_EQ(normal(paths->Resolve(MakeAssetId64(body))), normal(package.Dir / "Content" / FStringView("Models/Герой.gltf").ToPath()))
		<< "a sub-asset's file is its owner's";
	EXPECT_EQ(normal(paths->Resolve(formerRock)), normal(package.Dir / "Content" / FStringView("Textures/Камінь Rock.png").ToPath()))
		<< "an alias resolves as its record";

	// No raw record: empty, never a guess.
	EXPECT_TRUE(paths->Resolve(MakeAssetId64(font)).empty()) << "a cooked record ships no file of its own";
	EXPECT_TRUE(paths->Resolve(MakeAssetId64(SAssetId { CookedGuidOf("6f7a8b9c0d1e4f2a9b4c5d6e7f8a9b0c"), 0u })).empty());
	EXPECT_TRUE(paths->Resolve(SAssetId64 {}).empty());
}

// GltfImporter's labels hold '#' ("image:#0" for an image without a name, "image:Sky#2" for the second "image:Sky"), and so
// may a file name: the cooked resolver cuts a sub-asset's "<file>#<label>" where the label is the record's (its SubId is
// MakeSubId of the label), as dev's resolver maps the record to its owner's file; a renamed sub-asset (SubAssets.Renamed
// keeps the old label's id) takes the longest file part the package ships, and none when the package ships none of them.
TEST(RawFilePaths, TheCookedResolverCutsASubAssetsNameWhereItsLabelGivesItsSubIdThoughLabelAndFileNameHoldHashes)
{
	const SGuid hero = CookedGuidOf("7a8b9c0d1e2f4a3b8c5d6e7f8a9b0c1d");
	const SGuid scene = CookedGuidOf("8b9c0d1e2f3a4b4c9d6e7f8a9b0c1d2e");
	const SGuid gone = CookedGuidOf("9c0d1e2f3a4b4c5d8e7f8a9b0c1d2e3f");
	const SAssetId unnamed { hero, MakeSubId("image:#0") };
	const SAssetId second { scene, MakeSubId("image:Sky#2") };
	const SAssetId renamed { hero, MakeSubId("image:Старе") };
	const SAssetId renamedGone { gone, MakeSubId("image:Old") };
	constexpr FStringLiteral heroPath = "/Project/Models/Герой.gltf";
	constexpr FStringLiteral scenePath = "/Project/Models/Сцена #2.gltf";

	SCookedRegistryDesc desc;
	desc.Target = GetCurrentTarget();
	desc.bDebugNames = false;
	desc.Types.push_back(*DescribeCookedAssetType(EAssetTypeIndex::Texture));
	if (const std::optional<SCookedTypeDesc> reflected = DescribeCookedReflectedType(GetReflectedTypeOf(EAssetTypeIndex::Texture)))
	{
		desc.Types.push_back(*reflected);
	}
	const reflect::STypeInfo* const textureType = reflect::CTypeRegistry::Get().Get(GetReflectedTypeOf(EAssetTypeIndex::Texture));
	const auto add = [&] (SAssetId Id, FString MountPath)
	{
		SCookedRecordDesc& record = desc.Records.emplace_back();
		record.Id = Id;
		record.AssetType = FString(CAssetTypeRegistry::Get().Get(EAssetTypeIndex::Texture).Name);
		record.Type = textureType != nullptr ? FString(textureType->Name) : FString();
		record.Flags = cooked_registry::RecordFlagRaw;
		record.DebugName = MountPath;
		record.Paths = { std::move(MountPath) };
	};
	add(unnamed, FString::Format("{}#image:#0", heroPath));
	add(second, FString::Format("{}#image:Sky#2", scenePath));
	add(renamed, FString::Format("{}#image:Нове#3", heroPath));
	add(renamedGone, FString("/Project/Models/Немає.gltf#image:New#2"));
	std::vector<uint8> bytes;
	FString error;
	ASSERT_TRUE(WriteCookedRegistry(desc, bytes, nullptr, &error)) << error.CStr();

	const CScopedPackage package;
	ASSERT_TRUE(platform::WriteFileBytes(package.Dir / "Content" / CookedRegistryFileName.ToPath(), bytes));
	// The model the package ships raw, which the renamed sub-asset's file part must find.
	ASSERT_TRUE(platform::WriteFileBytes(package.Dir / "Content" / FStringView("Models/Герой.gltf").ToPath(), FStringView("{}").AsBytes()));
	CCookedRegistry registry;
	SDiagnostic mountError;
	ASSERT_TRUE(registry.Mount(package.Dir / "Content", GetCurrentTarget(), &mountError)) << mountError.Message.CStr();
	SMountRoots roots;
	roots.EngineDir = package.Dir / "Engine";
	roots.EngineContentDir = package.Dir / "Engine" / "Content";
	roots.EngineConfigDir = package.Dir / "Engine" / "Config";
	roots.ProjectDir = package.Dir;
	std::vector<SDiagnostic> diagnostics;
	const CMountTable mounts = CMountTable::Resolve(roots, &diagnostics);
	ASSERT_TRUE(diagnostics.empty()) << diagnostics.front().Message.CStr();

	const std::unique_ptr<IRawFilePaths> paths = CreateCookedRawFilePaths(registry, mounts);
	ASSERT_NE(paths, nullptr);
	const auto normal = [] (const std::filesystem::path& Path) { return FString::FromPath(Path.lexically_normal()); };
	const FString heroFile = normal(package.Dir / "Content" / FStringView("Models/Герой.gltf").ToPath());
	EXPECT_EQ(normal(paths->Resolve(MakeAssetId64(unnamed))), heroFile) << "\"image:#0\" is the label, not \"0\"";
	EXPECT_EQ(normal(paths->Resolve(MakeAssetId64(second))), normal(package.Dir / "Content" / FStringView("Models/Сцена #2.gltf").ToPath()))
		<< "the label \"image:Sky#2\" of a file whose name holds '#'";
	EXPECT_EQ(normal(paths->Resolve(MakeAssetId64(renamed))), heroFile) << "renamed: the longest file part the package ships";
	EXPECT_TRUE(paths->Resolve(MakeAssetId64(renamedGone)).empty()) << "renamed, and no file part ships: nothing, never a guess";
}
