// A template cooks the same wherever it lies (V26; AssetManager-Design §11.1-§11.3, §16.2 M6; M6 piece L6): Blank and Demo,
// each copied with the engine's content into a case-sensitive temp directory in the checkout's own layout
// (test::registry::CCheckoutCopy with discovery::MakeCaseSensitive, a per-directory attribute, not a system setting;
// skipped with a message where the volume cannot set it, as RegistryGoldenTest's case-sensitive Demo is), and the same
// template in the checkout, scanned in place by a reader that writes nothing there, are cooked for Win64-D3D12 over one
// temp DDC into the test's temp tree: every chunk file, Content/AssetRegistry.bin and Metadata/CookedSources.txt are
// byte for byte the same, and the second cook builds nothing (no build key depends on where the template lies). Blank's
// documents are of its module's types, registered from its own BlankData.h as its module registers them. From M7 (piece
// I7) the materials are among the cooked assets of both cooks - each listed in CookedSources.txt. From M8 (piece I8,
// decision 29) so are the textures - Demo's every image (as many cooked as the registry holds textures, none excluded),
// each listed in CookedSources.txt so the packager drops it; Blank
// has none - and so no texture has a raw record: raw records are 0 in both templates (M7 gave every texture a material
// imports one), and the cooked registry names no raw mount path. From M9a's piece K9b the Demo cook translates every glTF
// (Assimp, once each, on the build workers) and cooks each model's `material:` sub-assets (36), each listed in
// CookedSources.txt through its file's main asset; from piece I9 (decision 38) it cooks the six models and their
// `mesh:#flat` meshes too - so no model or mesh has a raw record either - and lists each .gltf with its .bin companion, so
// the packager drops both; the first cook translates and imports each glTF exactly once (Builds.Translated, Imports), the
// second neither; and each cooked model's hard dependencies are its Header's imports, its mesh and materials (the G1
// amendment: Demo's six models hold 42), so a package's request of a model pins them before its Finalize. Since C9's
// content commit (2ce29430) Duck's, Skull's and Sponza's metas remap 30 of their materials to the `_mat<N>` documents that
// override them (each a `base:` over the label it replaces): those labels are still cooked (the 36), and in their places
// the models import the documents, 30 imports of cooked material documents.
// The cook drives the dev pipeline: in Release these tests skip, saying so. Each test copies the engine's content (7 MB,
// the fonts the cook converts) and its template's (Demo's is 63 MB), and scans and cooks the template twice. Since M8
// Demo's first cook builds all its 79 textures into the empty temp DDC (decode, mips, zstd: 500.8 MiB raw, 186.3 MiB
// stored, with C8's colour spaces) and both cooks write them (193.0 MiB of chunk files each), so the Demo case writes
// about 0.57 GB besides its 70 MB copy. Measured by piece I8 on C8's metas, with no other build running (not quotable
// figures): Demo 3.4 s in Development and 23.8 s in Debug (M7: 1.2 s and 1.7 s); under the brief's 60 s rule for Debug,
// so it runs in every dev configuration. Under a full foreign load (other worktrees' builds and tests at 100% CPU) the
// Debug case took 63.8 s once. M9a translates the six glTFs and cooks their models, meshes and materials besides: piece
// K9b measured 4.05 s and 26.9 s, piece I9 (models and meshes cooked too, other worktrees building meanwhile) 4.0 s in
// Development and 28.3 s in Debug; Blank 0.26 s and 0.87 s. After C9's content (I9's stage-4 merge, this suite alone while
// other worktrees built): Demo 4.5 s in Development and 35.0 s in Debug, Blank 0.25 s and 1.07 s.
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Registry/TemplateTestUtils.h"
#include "Reflect/ScopedTestTypes.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <vector>

#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Cook/Cooker.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Targets.h"
#include "Assets/Types/MeshTypes.h"
#include "BuildConfig.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "EnginePaths.h"
#include "Hash/Compression.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"

// Blank's types (their descriptors: Core-Test/Templates/BlankDataTest.cpp compiles the template's BlankData.cpp).
#include "../../../Templates/Blank/Source/BlankData.h"

using namespace frt;
using namespace frt::assets;


#if FRT_WITH_DEV_TOOLS
namespace
{
constexpr ETarget CookTarget = ETarget::Win64_D3D12;

FString DescribeProblems (const std::vector<SDiagnostic>& Problems)
{
	FString out;
	for (const SDiagnostic& problem : Problems)
	{
		out += FString::Format("\n  {} {}: {}", FormatDiagnosticCode(problem.Code), problem.Subject, problem.Message);
	}
	return out;
}

/**
 * One cook of the mounts' project, as AssetTool's cook verb makes it, by a process that writes nothing where the content
 * lies: a reader registry (no snapshot, no lock), its initial scan complete, and a build service for CookTarget over Ddc
 * whose BuildState lives in memory (no StateRoot). Output is a temp directory of the test's.
 */
SCookResult CookProject (std::shared_ptr<const CMountTable> Mounts, CDerivedDataCache& Ddc, const std::filesystem::path& Output,
	FString& OutError, uint32* OutTextures = nullptr)
{
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 4u, .Name = "FRT TemplateCookTest" });
	SAssetRegistryDesc registryDesc;
	registryDesc.Mounts = std::move(Mounts);
	registryDesc.Pool = &pool;
	registryDesc.bLoadSnapshots = false;
	CAssetRegistry registry(std::move(registryDesc));
	// Shut down on every way out: a registry still running when it is destroyed asserts.
	struct SShutDownOnExit
	{
		CAssetRegistry& Registry;
		~SShutDownOnExit () { Registry.ShutDown(); }
	} shutDownOnExit { registry };
	registry.Start();
	if (!registry.WaitForInitialScan(120.0) || !test::WaitUntil([&] { pool.PumpCompletions(); registry.Pump(); return registry.IsIdle(); },
		std::chrono::seconds(120)))
	{
		OutError = "the registry's initial scan did not end within 120 s";
		return {};
	}
	if (OutTextures != nullptr)
	{
		// The textures the registry holds that the cook converts (M8 decision 29): every frt.Texture file and its sub-assets of
		// the kind (its `variant:` ones) - not a glTF's `image:` sub-entries, which nothing builds in M9a (decision 14).
		*OutTextures = 0u;
		const std::shared_ptr<const CRegistryView> view = registry.Acquire();
		view->ForEachRecord([&] (SRecordId Record)
		{
			SAssetData file;
			if (!view->GetRecord(Record, file) || file.AssetType != EAssetTypeIndex::Texture)
			{
				return;
			}
			++*OutTextures;
			view->ForEachSubEntry(Record, [&] (SRecordId Sub)
			{
				SAssetData sub;
				if (view->GetRecord(Sub, sub) && sub.AssetType == EAssetTypeIndex::Texture)
				{
					++*OutTextures;
				}
			});
		});
	}

	CDdcChunkSource chunks(Ddc.GetRoot());
	CAssetHeap heap;
	SBuildServiceDesc serviceDesc;
	serviceDesc.Ddc = &Ddc;
	serviceDesc.Registry = &registry;
	serviceDesc.Pool = &pool;
	serviceDesc.ChunkSource = &chunks;
	serviceDesc.Heap = &heap;
	serviceDesc.Target = CookTarget;
	const std::unique_ptr<CBuildService> service = CreateBuildService(serviceDesc, &OutError);
	if (service == nullptr)
	{
		return {};
	}
	SCookDesc cook;
	cook.Registry = &registry;
	cook.Service = service.get();
	cook.OutputDir = Output;
	return RunCook(cook);
}

// Every file below Root as '/'-separated relative paths, sorted by bytes.
std::vector<FString> ListFiles (const std::filesystem::path& Root)
{
	std::vector<FString> files;
	std::error_code ec;
	for (std::filesystem::recursive_directory_iterator it(Root, ec), end; !ec && it != end; it.increment(ec))
	{
		if (it->is_regular_file(ec))
		{
			files.push_back(FString(platform::GetRelativePath(it->path(), Root).value_or(FString())).Replace("\\", "/"));
		}
	}
	std::sort(files.begin(), files.end(), [] (const FString& A, const FString& B) { return A.View() < B.View(); });
	return files;
}

std::vector<uint8> ReadBytes (const std::filesystem::path& Path)
{
	std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path);
	return bytes ? std::move(*bytes) : std::vector<uint8>();
}

// The two cooks' Content/ (every chunk file and AssetRegistry.bin) and Metadata/CookedSources.txt hold the same files with
// the same bytes; the first difference named.
::testing::AssertionResult SameCook (const std::filesystem::path& A, const std::filesystem::path& B)
{
	const std::vector<FString> content = ListFiles(A / "Content");
	const std::vector<FString> other = ListFiles(B / "Content");
	if (content != other)
	{
		return ::testing::AssertionFailure() << "the Content/ file lists differ: " << content.size() << " and " << other.size() << " files";
	}
	if (std::find(content.begin(), content.end(), FString("AssetRegistry.bin")) == content.end())
	{
		return ::testing::AssertionFailure() << "no AssetRegistry.bin in " << FString::FromPath(A / "Content").CStr();
	}
	std::vector<FString> files;
	for (const FString& file : content)
	{
		files.push_back("Content/" + file);
	}
	files.push_back(FString("Metadata/") + FStringView(CookedSourcesFileName));
	for (const FString& file : files)
	{
		const std::vector<uint8> a = ReadBytes(A / file.ToPath());
		const std::vector<uint8> b = ReadBytes(B / file.ToPath());
		if (a.empty() || a != b)
		{
			const auto mismatch = std::mismatch(a.begin(), a.end(), b.begin(), b.end());
			return ::testing::AssertionFailure() << file.CStr() << " differs (" << a.size() << " and " << b.size() << " bytes, first at byte "
				<< (mismatch.first - a.begin()) << ")";
		}
	}
	return ::testing::AssertionSuccess() << files.size() << " files";
}

/**
 * Template copied into a case-sensitive directory and the checkout's own, cooked over one DDC (the copy first: its cook
 * builds) and compared, materials and textures included; bTextured: it has textures, which are cooked (M8; M7 gave them raw
 * records). Skips where the volume cannot make a directory case-sensitive.
 */
void ExpectTheCopyCooksAsTheOriginal (FStringView Template, bool bTextured)
{
	const test::registry::CCheckoutCopy copy(FString::Format("Cook {} Регістр 大小写", Template).View(), Template, true);
	if (!copy.bIsCaseSensitive)
	{
		GTEST_SKIP() << "this volume cannot make a directory case-sensitive (NTFS, and on some Windows versions WSL, is needed)";
	}
	ASSERT_TRUE(copy.MountDiagnostics.empty()) << copy.MountDiagnostics.front().Message.CStr();
	const SMount* project = copy.Mounts->Find("Project");
	ASSERT_NE(project, nullptr);
	ASSERT_TRUE(project->Volume.bCaseSensitive) << "the copy's mount reads as case-sensitive";

	SMountRoots roots;
	roots.EngineDir = paths::GetEngineDir();
	roots.EngineContentDir = paths::GetEngineContentDir();
	roots.EngineConfigDir = paths::GetEngineConfigPath().parent_path();
	roots.ProjectDir = paths::GetEngineDir() / "Templates" / Template.ToPath();
	std::vector<SDiagnostic> mountDiagnostics;
	const auto original = std::make_shared<const CMountTable>(CMountTable::Resolve(roots, &mountDiagnostics));
	ASSERT_TRUE(mountDiagnostics.empty()) << mountDiagnostics.front().Message.CStr();

	CDerivedDataCache ddc;
	ASSERT_TRUE(ddc.Open(copy.Tree.Root / FStringView("Кеш DDC 缓存").ToPath()));
	const std::filesystem::path copyCook = GetCookedDir(copy.Tree.Root / "Кук копії", CookTarget);
	const std::filesystem::path originalCook = GetCookedDir(copy.Tree.Root / "Кук оригіналу", CookTarget);

	FString error;
	uint32 textureRecords = 0u;
	const SCookResult first = CookProject(copy.Mounts, ddc, copyCook, error, &textureRecords);
	ASSERT_TRUE(error.IsEmpty()) << error.CStr();
	ASSERT_TRUE(first.bSucceeded) << "the copy's cook:" << DescribeProblems(first.Problems).CStr();
	const SCookResult second = CookProject(original, ddc, originalCook, error);
	ASSERT_TRUE(error.IsEmpty()) << error.CStr();
	ASSERT_TRUE(second.bSucceeded) << "the checkout's cook:" << DescribeProblems(second.Problems).CStr();
	ddc.Close();

	EXPECT_GT(first.Builds.Builds, 0u) << "the first cook over an empty DDC builds";
	EXPECT_EQ(second.Builds.Builds, 0u) << "the second cook finds every output in the DDC: no build key depends on where the template lies";
	EXPECT_EQ(first.CookId, second.CookId);
	EXPECT_TRUE(SameCook(copyCook, originalCook));

	// M7: the materials are cooked, in both cooks alike, and CookedSources.txt lists each (the packager drops their sources).
	const auto materials = [] (const SCookResult& Result)
	{
		std::vector<FString> paths;
		for (const SCookReportAsset& asset : Result.Report.Assets)
		{
			if (asset.AssetType == "frt.Material")
			{
				paths.push_back(asset.Path);
			}
		}
		return paths;
	};
	const std::vector<FString> cookedMaterials = materials(first);
	EXPECT_FALSE(cookedMaterials.empty()) << FString(Template).CStr() << "'s materials are cooked";
	EXPECT_EQ(cookedMaterials, materials(second));
	// M9a (piece K9b): a model's `material:` sub-assets are cooked too (Model.Gltf names a Material build for each, and a
	// cooked kind's sub-asset with a build is a cook member, M8's generic sub-asset cook): Demo's 36, each glTF's Assimp
	// materials with the appended default; Blank has no model. As a texture's variant is, a sub-asset is listed in
	// CookedSources.txt by its file part, and a file only for its main asset: the .gltf is listed exactly when the cook
	// converts the model itself (from piece I9 it does, so every model material's file is listed).
	uint32 modelMaterials = 0u;
	for (const FString& material : cookedMaterials)
	{
		const bool bSubAsset = material.View().Contains('#');
		const FStringView file = bSubAsset ? material.View().Left(material.View().Find('#')) : material.View();
		const bool bFileCooked = std::any_of(first.Report.Assets.begin(), first.Report.Assets.end(), [&] (const SCookReportAsset& Asset)
		{
			return Asset.Path.View() == file;
		});
		const bool bListed = std::find(first.CookedSources.begin(), first.CookedSources.end(), FString(file)) != first.CookedSources.end();
		EXPECT_EQ(bListed, !bSubAsset || bFileCooked) << material.CStr();
		modelMaterials += bSubAsset ? 1u : 0u;
	}
	EXPECT_EQ(modelMaterials, bTextured ? 36u : 0u) << FString(Template).CStr() << "'s models' imported materials";
	// M9a (piece I9, decision 38): the models are cooked, each with its one built mesh `mesh:#flat`, in both cooks alike, and
	// CookedSources.txt lists each model's .gltf and its .bin companion (each Demo glTF has one buffer, beside it), so the
	// packager ships no model source; the first cook, over the empty DDC, translated and imported each glTF exactly once, the
	// second neither.
	const auto ofType = [] (const SCookResult& Result, FStringView AssetType)
	{
		std::vector<FString> paths;
		for (const SCookReportAsset& asset : Result.Report.Assets)
		{
			if (asset.AssetType == AssetType)
			{
				paths.push_back(asset.Path);
			}
		}
		return paths;
	};
	const std::vector<FString> models = ofType(first, "frt.Model");
	const std::vector<FString> meshes = ofType(first, "frt.Mesh");
	EXPECT_EQ(models, ofType(second, "frt.Model"));
	EXPECT_EQ(meshes, ofType(second, "frt.Mesh"));
	EXPECT_EQ(models.size(), bTextured ? 6u : 0u) << FString(Template).CStr() << "'s models";
	EXPECT_EQ(meshes.size(), models.size()) << "one built mesh per model";
	const auto listed = [&] (FStringView Path)
	{
		return std::find(first.CookedSources.begin(), first.CookedSources.end(), FString(Path)) != first.CookedSources.end();
	};
	uint32 buffers = 0u;
	for (const FString& source : first.CookedSources)
	{
		if (!source.View().EndsWith(".bin"))
		{
			continue;
		}
		++buffers;
		const FStringView folder = source.View().Left(source.View().FindLast('/') + 1u);
		EXPECT_TRUE(std::any_of(models.begin(), models.end(), [&] (const FString& Model) { return Model.View().StartsWith(folder); }))
			<< source.CStr() << " is a cooked model's companion";
	}
	EXPECT_EQ(buffers, models.size()) << FString(Template).CStr() << ": each model's .bin is listed";
	for (const FString& model : models)
	{
		EXPECT_TRUE(listed(model.View())) << model.CStr();
		EXPECT_NE(std::find(meshes.begin(), meshes.end(), FString::Format("{}#mesh:#flat", model)), meshes.end()) << model.CStr();
	}
	EXPECT_EQ(first.Builds.Translated, models.size()) << "each glTF translated once";
	EXPECT_EQ(first.Imports, models.size()) << "and imported by Assimp once";
	EXPECT_EQ(second.Builds.Translated, 0u);
	EXPECT_EQ(second.Imports, 0u);
	// M8: the textures are cooked, in both cooks alike, and CookedSources.txt lists each image (the packager drops it); so no
	// texture has a raw record - none at all in either template (M7: one per texture a material imports, Demo's).
	const auto textures = [] (const SCookResult& Result)
	{
		std::vector<FString> paths;
		for (const SCookReportAsset& asset : Result.Report.Assets)
		{
			if (asset.AssetType == "frt.Texture")
			{
				paths.push_back(asset.Path);
			}
		}
		return paths;
	};
	const std::vector<FString> cookedTextures = textures(first);
	EXPECT_EQ(cookedTextures, textures(second));
	EXPECT_EQ(!cookedTextures.empty(), bTextured) << FString(Template).CStr() << (bTextured ? " has textures" : " has no texture");
	// Every one of them: as many cooked as the registry holds (a lost variant would be missing), and none excluded (by a cook
	// rule, a flag or the target), so not one of Demo's 79 is left out while the others cook.
	EXPECT_EQ(cookedTextures.size(), textureRecords) << FString(Template).CStr() << ": every texture the registry holds is cooked";
	for (const SCookReportExcluded& excluded : first.Report.Excluded)
	{
		EXPECT_NE(excluded.AssetType, FString("frt.Texture")) << excluded.Path.CStr() << " is excluded: " << excluded.Reason.CStr();
	}
	for (const FString& texture : cookedTextures)
	{
		// A variant's path is its image's with "#variant:<Space>"; CookedSources.txt names the image.
		const FStringView file = texture.View().Contains('#') ? texture.View().Left(texture.View().Find('#')) : texture.View();
		EXPECT_NE(std::find(first.CookedSources.begin(), first.CookedSources.end(), FString(file)), first.CookedSources.end()) << texture.CStr();
	}
	EXPECT_EQ(first.RawRecords, 0u) << FString(Template).CStr() << ": every texture, model and mesh is cooked, and nothing cooked imports a "
		"raw-copied kind";
	EXPECT_EQ(second.RawRecords, 0u);
	CCookedRegistry registry;
	SDiagnostic mountError;
	ASSERT_TRUE(registry.Mount(originalCook / "Content", CookTarget, &mountError)) << mountError.Message.CStr();
	uint32 raw = 0u;
	for (uint32 record = 0u; record < registry.GetRecordCount(); ++record)
	{
		const SAssetId64 id { registry.GetIds()[record] };
		const std::optional<FStringView> path = registry.FindRawMountPath(id);
		if (!path)
		{
			continue;
		}
		++raw;
		EXPECT_EQ(registry.ResolvePath(*path), id) << FString(*path).CStr();
	}
	EXPECT_EQ(raw, first.RawRecords) << "the cooked registry's raw records are the cook's";
	// The G1 amendment (orchestrator decision O21): each cooked model's hard dependencies, the closure a package's request
	// walks (§8.5 step 1), are its Header's imports - its mesh:#flat, then its materials in Assimp's order, a zero GUID the
	// model's, each through the cooked aliases - from the Hard edges Model.Gltf's Analyze declares inside its file, which the
	// cook keeps where their target is cooked. Demo's six models hold 42: Cube, Duck, Fox, Lantern and Skull 3 each (the
	// mesh, their one glTF material, Assimp's default), Sponza 27 (its 25 materials); a SubAssets.Remap puts its target in
	// a material's place, one for one. Since C9's content commit (2ce29430) Duck's, Skull's and Sponza's metas remap 30 of
	// those materials (Duck 2, Skull 2, Sponza 26) to the documents that override them, so 30 of the imports name another
	// asset than the model, each a cooked material document (a main asset of the cook's frt.Material ones).
	std::vector<uint64> documents;
	for (const FString& material : cookedMaterials)
	{
		if (!material.View().Contains('#'))
		{
			const std::optional<SAssetId64> document = registry.ResolvePath(material.View());
			ASSERT_TRUE(document.has_value()) << material.CStr();
			documents.push_back(document->Value);
		}
	}
	std::sort(documents.begin(), documents.end());
	uint32 modelEdges = 0u;
	uint32 remapped = 0u;
	for (const FString& model : models)
	{
		const std::optional<SAssetId64> id = registry.ResolvePath(model.View());
		ASSERT_TRUE(id.has_value()) << model.CStr();
		const std::optional<uint32> record = registry.FindRecord(*id);
		ASSERT_TRUE(record.has_value()) << model.CStr();
		const auto [firstChunk, chunkCount] = registry.GetChunkRange(*record);
		ASSERT_GE(chunkCount, 1u) << model.CStr();
		const SCookedChunk& header = registry.GetChunks()[firstChunk];
		const std::vector<uint8> file = ReadBytes(originalCook / "Content" / GetLooseChunkPath(*id).ToPath());
		ASSERT_GE(file.size(), size_t(header.Offset) + header.StoredSize) << model.CStr();
		const std::span<const uint8> stored(file.data() + header.Offset, header.StoredSize);
		const std::optional<std::vector<uint8>> bytes = header.Codec == EChunkCodec::Zstd ? compression::DecompressZstd(stored, header.RawSize)
			: std::optional<std::vector<uint8>>(std::vector<uint8>(stored.begin(), stored.end()));
		SCookedModel cooked;
		FString why;
		ASSERT_TRUE(bytes && ReadCookedModel(*bytes, cooked, why)) << model.CStr() << ": " << why.CStr();
		const SGuid owner = registry.GetAssetId(*record).Guid;
		std::vector<uint64> imports;
		for (const SCookedImport& import : cooked.Imports)
		{
			imports.push_back(registry.ResolveAlias(MakeAssetId64(SAssetId { import.Guid.IsValid() ? import.Guid : owner, import.SubId })).Value);
			if (import.Guid.IsValid() && import.Guid != owner)
			{
				++remapped;
				EXPECT_TRUE(std::binary_search(documents.begin(), documents.end(), imports.back()))
					<< model.CStr() << ": an import of another asset is a cooked material document";
			}
		}
		std::sort(imports.begin(), imports.end());
		imports.erase(std::unique(imports.begin(), imports.end()), imports.end());
		std::vector<uint64> closure;
		registry.ForEachHardDependency(*id, [&] (SAssetId64 Target, bool /*bRow*/) { closure.push_back(Target.Value); });
		std::sort(closure.begin(), closure.end());
		EXPECT_EQ(closure, imports) << model.CStr() << ": its hard dependencies are its imports";
		modelEdges += static_cast<uint32>(closure.size());
	}
	EXPECT_EQ(modelEdges, bTextured ? 42u : 0u) << FString(Template).CStr() << "'s models' hard dependencies";
	EXPECT_EQ(remapped, bTextured ? 30u : 0u) << FString(Template).CStr() << "'s models' imports of the documents their metas remap to";
}
}
#endif


TEST(TemplateCookTest, BlankCopiedIntoACaseSensitiveDirectoryCooksToTheSameLooseChunksAsTheCheckoutsBlank)
{
#if FRT_WITH_DEV_TOOLS
	FRT_TEST_MEMORY_POOL();
	// Its documents' types, under the module name its lock and its game module give them.
	const test::CScopedTestTypes types({ test::TypeDescOf<SBlankSceneData>(), test::TypeDescOf<SBlankShapeRow>() }, "Blank");
	ASSERT_TRUE(types.IsRegistered());
	ExpectTheCopyCooksAsTheOriginal("Blank", false);
#else
	GTEST_SKIP() << "this build has no dev pipeline to cook with";
#endif
}

TEST(TemplateCookTest, DemoCopiedIntoACaseSensitiveDirectoryCooksToTheSameLooseChunksAsTheCheckoutsDemo)
{
#if FRT_WITH_DEV_TOOLS
	ExpectTheCopyCooksAsTheOriginal("Demo", true);
#else
	GTEST_SKIP() << "this build has no dev pipeline to cook with";
#endif
}
