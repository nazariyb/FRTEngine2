// The Model builder (Assets/Pipeline/Builders/ModelBuilder.h; AssetManager-Design §7.11, §11.3, §12.6; M9a decisions 10, 16,
// 21, 48; piece K9b), through the real CBuildService over a scratch project (glTFs the tests write, material documents,
// metas with SubAssets.Remap; a DDC of the test's own), and directly. Invariants:
// - the cooked model is a Header only (frt.Model's TypeId and ModelTypeVersion, no bulk chunk) whose import table is the
//   mesh `{zero GUID, SubId("mesh:#flat")}`, then one import per Assimp material in Assimp's order (not the document's), each
//   `{zero GUID, SubId(label)}`, the appended default last; the payload indexes them (MeshImport 0, MaterialImports 1..n,
//   NodeCount 0);
// - a `SubAssets.Remap` target replaces exactly its label's import (the target's id), every other import unchanged;
// - a Remap edit rebuilds only the model: its mesh, its materials and its Translate step stay current;
// - a Remap key naming a label the glTF does not have changes nothing in the output, and the importer's Analyze warning
//   names it (SubAssets.Remap: the file has no sub-asset ...);
// - a hand-written Remap whose target document has the model's own imported material as its `base:` builds (no cycle): the
//   model's import is the document, the document's base the imported material;
// - a Remap target that is no frt.Material (a texture) is BUILD001 at SubAssets.Remap.<label>;
// - the record alone is the Model builder's: a sub-asset is BUILD001; an intermediate not current yet is NeedInputs.
// Dev builds only (the builder is dev-only); every wait bounded.
#include <gtest/gtest.h>

#include <optional>
#include <span>
#include <vector>

#include "Assets/Builders/ModelBuildTestSupport.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/BuilderGuard.h"
#include "Assets/Pipeline/Builders/ModelBuilder.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Types/CookedLayout.h"
#include "Assets/Types/MeshTypes.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::models;


namespace
{
constexpr FStringLiteral ModelPath = "/Project/Модель/Model.gltf";
constexpr FStringLiteral ModelGuid = "2a3b4c5d6e7f48a99b0c1d2e3f405162";
constexpr FStringLiteral TargetGuid = "3b4c5d6e7f8049aa8c1d2e3f40516273";
constexpr FStringLiteral OtherTargetGuid = "4c5d6e7f809145bb9d2e3f4051627384";
constexpr FStringLiteral TextureGuid = "5d6e7f8091a246cc8e3f405162738495";

// Materials A and B, B drawn first: Assimp's order is [B, A], then its default.
SGltfDesc MakeModel ()
{
	SGltfDesc desc;
	desc.Materials.resize(2u);
	desc.Materials[0].Name = "A";
	desc.Materials[1].Name = "B";
	desc.Meshes.push_back({ MakeQuad(0.0f, 1.0f, 1) });
	desc.Meshes.push_back({ MakeQuad(2.0f, 1.0f, 0) });
	return desc;
}

SCookedImport Self (FStringView Label)
{
	return SCookedImport { SGuid {}, MakeSubId(Label) };
}

SCookedImport Asset (FStringView Guid)
{
	return SCookedImport { *SGuid::Parse(Guid), 0u };
}

SCookedModel ReadModel (const std::vector<std::vector<uint8>>& Values)
{
	SCookedModel model;
	FString error;
	EXPECT_EQ(Values.size(), 1u) << "a Header only";
	EXPECT_TRUE(!Values.empty() && ReadCookedModel(Values[0], model, error)) << error.CStr();
	return model;
}

class ModelBuilderTest : public CModelProjectTest
{
protected:
	void WriteModel (FStringView MetaRest = {})
	{
		WriteGltf("Модель/Model.gltf", MakeModel());
		WriteMeta("Модель/Model.gltf", ModelGuid, MetaRest);
	}

	void WriteMaterialDocument (FStringView Relative, FStringView Guid, FStringView Body)
	{
		WriteContent(Relative, FString::Format("$type: frt.Material\n$version: 4\n{}", Body).View());
		WriteMeta(Relative, Guid);
	}

	static FString RemapMeta (FStringView Label, FStringView Target)
	{
		return FString::Format("SubAssets:\n  Remap:\n    \"{}\": {{ $asset: {} }}\n", Label, Target);
	}

	SCookedModel BuildModel (CBuildService& Service)
	{
		const SAssetId64 model = IdOf(ModelPath);
		FString failure;
		EXPECT_EQ(Build(Service, model, &failure), EEnsureResult::Ready) << failure.CStr();
		return ReadModel(ValuesOf(Service, model));
	}
};
}


TEST_F(ModelBuilderTest, TheImportsAreTheMeshThenEachMaterialInAssimpsOrderWithZeroGuids)
{
	WriteModel();
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 model = IdOf(ModelPath);
	FString failure;
	ASSERT_EQ(Build(service, model, &failure), EEnsureResult::Ready) << failure.CStr();
	const std::vector<std::vector<uint8>> values = ValuesOf(service, model);
	ASSERT_EQ(values.size(), 1u) << "a Header only";
	SCookedContainerView container;
	FString error;
	ASSERT_TRUE(ReadCookedContainer(values[0], container, error)) << error.CStr();
	EXPECT_EQ(container.TypeId, GetModelTypeId());
	EXPECT_EQ(container.TypeVersion, ModelTypeVersion);
	EXPECT_EQ(container.BulkCount, 0u);

	const SCookedModel cooked = ReadModel(values);
	const std::vector<SCookedImport> expected { Self(FlatMeshLabel), Self("material:B"), Self("material:A"), Self(DefaultMaterialLabel) };
	EXPECT_EQ(cooked.Imports, expected) << "the mesh, then Assimp's order (B is drawn first), the appended default last";
	EXPECT_EQ(cooked.MeshImport, 0u);
	EXPECT_EQ(cooked.MaterialImports, (std::vector<uint32> { 1u, 2u, 3u }));
	EXPECT_EQ(cooked.NodeCount, 0u);
	// Every import a sub-asset the registry holds.
	for (const SCookedImport& import : cooked.Imports)
	{
		EXPECT_FALSE(import.Guid.IsValid()) << "a zero GUID: this asset";
	}
	for (const FStringView label : { FStringView(FlatMeshLabel), FStringView("material:A"), FStringView("material:B"), FStringView(DefaultMaterialLabel) })
	{
		EXPECT_TRUE(Registry->Live().FindByPath(FString::Format("{}#{}", ModelPath, label).View()).has_value()) << FString(label).CStr();
	}
}

TEST_F(ModelBuilderTest, ARemapTargetReplacesExactlyItsLabelAndARemapEditRebuildsOnlyTheModel)
{
	WriteModel(RemapMeta("material:A", TargetGuid).View());
	WriteMaterialDocument("Цілі/Ціль.frt", TargetGuid, "roughness: 0.25\n");
	WriteMaterialDocument("Цілі/Інша.frt", OtherTargetGuid, "roughness: 0.75\n");
	StartRegistry();
	const std::vector<SAssetId64> others = { IdOf(FString::Format("{}#{}", ModelPath, FlatMeshLabel).View()),
		IdOf(FString::Format("{}#material:A", ModelPath).View()), IdOf(FString::Format("{}#material:B", ModelPath).View()),
		IdOf(FString::Format("{}#{}", ModelPath, DefaultMaterialLabel).View()), IdOf("/Project/Цілі/Ціль.frt"), IdOf("/Project/Цілі/Інша.frt") };
	{
		CBuildService& service = MakeService();
		const SCookedModel cooked = BuildModel(service);
		const std::vector<SCookedImport> expected { Self(FlatMeshLabel), Self("material:B"), Asset(TargetGuid), Self(DefaultMaterialLabel) };
		EXPECT_EQ(cooked.Imports, expected) << "the Remap target in A's place, nothing else changed";
		FString failure;
		for (const SAssetId64 id : others)
		{
			EXPECT_EQ(Build(service, id, &failure), EEnsureResult::Ready) << failure.CStr();
		}
		EndServices();
	}

	// The Remap edited to the other document: the record re-analyzes, and only the model builds again.
	WriteMeta("Модель/Model.gltf", ModelGuid, RemapMeta("material:A", OtherTargetGuid).View());
	Rescan({ "/Project/Модель" });
	CBuildService& service = MakeService();
	const SCookedModel cooked = BuildModel(service);
	const std::vector<SCookedImport> expected { Self(FlatMeshLabel), Self("material:B"), Asset(OtherTargetGuid), Self(DefaultMaterialLabel) };
	EXPECT_EQ(cooked.Imports, expected);
	FString failure;
	for (const SAssetId64 id : others)
	{
		EXPECT_EQ(Build(service, id, &failure), EEnsureResult::Ready) << failure.CStr();
	}
	EXPECT_EQ(service.GetCounters().Builds, 1u) << "the model alone";
	EXPECT_EQ(service.GetCounters().Translated, 0u);
}

TEST_F(ModelBuilderTest, ARemapKeyForAVanishedLabelChangesNothingAndTheAnalyzeWarningNamesIt)
{
	WriteModel(RemapMeta("material:Vanished", TargetGuid).View());
	WriteMaterialDocument("Цілі/Ціль.frt", TargetGuid, "roughness: 0.25\n");
	StartRegistry();
	CBuildService& service = MakeService();
	const SCookedModel cooked = BuildModel(service);
	const std::vector<SCookedImport> expected { Self(FlatMeshLabel), Self("material:B"), Self("material:A"), Self(DefaultMaterialLabel) };
	EXPECT_EQ(cooked.Imports, expected);
	bool bWarned = false;
	Registry->Live().ForEachProblem([&] (FStringView /*Subject*/, EProblemSource, const SDiagnostic& Diagnostic)
	{
		bWarned = bWarned || (Diagnostic.Severity == ESeverity::Warning
			&& Diagnostic.Message.View().Contains("SubAssets.Remap: the file has no sub-asset 'material:Vanished'"));
	});
	EXPECT_TRUE(bWarned) << "the importer's warning (AssetImporter.cpp) names the vanished label";
}

TEST_F(ModelBuilderTest, AHandWrittenRemapToADocumentBasedOnTheImportedMaterialBuildsWithoutACycle)
{
	// Duck_mat1's shape (decision 16): the document's base is the model's imported material, and the model remaps that
	// material to the document. The model imports the document; the document's base is the imported material, not itself.
	WriteModel(RemapMeta("material:A", TargetGuid).View());
	WriteMaterialDocument("Модель/Model_A.frt", TargetGuid,
		FString::Format("base: {{ $asset: {}, sub: \"material:A\" }}\nroughness: 0.25\n", ModelGuid).View());
	StartRegistry();
	CBuildService& service = MakeService();
	const SCookedModel cooked = BuildModel(service);
	const std::vector<SCookedImport> expected { Self(FlatMeshLabel), Self("material:B"), Asset(TargetGuid), Self(DefaultMaterialLabel) };
	EXPECT_EQ(cooked.Imports, expected);
	FString failure;
	EXPECT_EQ(Build(service, IdOf("/Project/Модель/Model_A.frt"), &failure), EEnsureResult::Ready) << failure.CStr();
	EXPECT_EQ(service.GetCounters().Translated, 1u);
}

TEST_F(ModelBuilderTest, ARemapTargetThatIsNoMaterialIsBuild001AtItsFieldPath)
{
	WriteModel(RemapMeta("material:A", TextureGuid).View());
	CopyDemo("Models/Duck/DuckCM.png", "Текстури/Колір.png");
	WriteMeta("Текстури/Колір.png", TextureGuid);
	StartRegistry();
	CBuildService& service = MakeService();
	FString failure;
	EXPECT_EQ(Build(service, IdOf(ModelPath), &failure), EEnsureResult::Failed);
	EXPECT_TRUE(failure.View().Contains("BUILD001")) << failure.CStr();
	EXPECT_TRUE(failure.View().Contains("SubAssets.Remap.material:A")) << failure.CStr();
	EXPECT_TRUE(failure.View().Contains("is no frt.Material")) << failure.CStr();
}

TEST(ModelBuilderDirectTest, ASubAssetIsBuild001AndAnIntermediateNotCurrentYetIsNeedInputs)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the Model builder is dev-only";
#else
	const IAssetBuilder& builder = GetModelBuilder();
	EXPECT_EQ(builder.GetInfo().Name, ModelBuilderName);
	EXPECT_EQ(builder.GetInfo().Bucket, ModelBuilderName);
	EXPECT_EQ(builder.GetInfo().Facet, ETargetFacet::None);
	EXPECT_FALSE(builder.GetInfo().bNeedsRhi);
	EXPECT_EQ(builder.GetInfo().Cache, ECachePolicy::Store);
	ASSERT_NE(FindBuilder(ModelBuilderName), nullptr);
	EXPECT_EQ(builder.GetInfo().Version, FindBuilder(ModelBuilderName)->Version);
	{
		CDirectContext context({}, "/Project/M.gltf", SAssetId { SGuid {}, 0u });
		SBuildOutputs outputs;
		EXPECT_EQ(builder.Build(context, SResolvedSettings {}, outputs), EBuildResult::NeedInputs);
		EXPECT_TRUE(context.Diagnostics.empty());
	}
	{
		CDirectContext context({}, "/Project/M.gltf#mesh:#flat", SAssetId { SGuid {}, MakeSubId(FlatMeshLabel) });
		SBuildOutputs outputs;
		EXPECT_EQ(builder.Build(context, SResolvedSettings {}, outputs), EBuildResult::Failed);
		ASSERT_EQ(context.Diagnostics.size(), 1u);
		EXPECT_EQ(context.Diagnostics[0].Code, Build001);
	}
#endif
}
