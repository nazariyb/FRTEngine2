// The raw-file resolvers (Assets/Catalog/RawFilePaths.h; AssetManager-Design §14.1; M7 decisions 10, 11): how the material
// bridge turns a decided texture's id into the file CTextureManager loads until M8. Over a registry of a scratch project
// under a non-ASCII path and records committed as the registry's own (CommitForTest). Invariants:
// - the dev resolver (CreateRegistryRawFilePaths) maps a record's id to the absolute path of its file - its mount path
//   through the mount table - for /Project and /Engine alike, and a sub-entry's id to its file's;
// - an id the live view does not hold (unknown, invalid, removed) resolves to an empty path, never to a guess;
// - it reads the live view at each call: a record committed after the resolver was made resolves.
// The cooked resolver's case (CreateCookedRawFilePaths over a loose cook's raw records) is piece I7's. Dev only: Release
// builds have no registry resolver.
#include <gtest/gtest.h>

#include <filesystem>
#include <memory>

#include "Assets/Registry/AssetRegistryTestAccess.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Rules/RulesTestUtils.h"

#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/RawFilePaths.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Jobs/WorkerPool.h"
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
