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
// - a Remap target that is no frt.Material (a texture, also when named by a GUID it absorbed through its meta's Aliases; a
//   glTF-native mesh: sub-asset, which has no build) is BUILD001 at SubAssets.Remap.<label>, by the asset type the registry
//   holds for it (decision 16);
// - a Remap to a material of the model's own file that Assimp does not import (NoBuild, decision 10) builds the model, which
//   imports it, and is COOK001 at SubAssets.Remap.<label> in the cook, which has nothing of it; unreferenced, it cooks green;
// - the target is never built for that check: a target whose own build fails (a `base:` naming a vanished label), or whose
//   `base:` names the model itself, leaves the model building with the target as written, and a saved edit of the target
//   rebuilds no model; the type is part of the recorded Remap answer, so another type under the target's id rebuilds it;
// - the record alone is the Model builder's: a sub-asset is BUILD001; an intermediate not current yet is NeedInputs.
// Dev builds only (the builder is dev-only); every wait bounded.
#include <gtest/gtest.h>

#include <algorithm>
#include <optional>
#include <span>
#include <vector>

#include "Assets/Builders/ModelBuildTestSupport.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/BuilderGuard.h"
#include "Assets/Cook/Cooker.h"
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
constexpr FStringLiteral RetiredGuid = "6e7f8091a2b347dd9f405162738495a6";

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

FString DescribeProblems (std::span<const SDiagnostic> Problems)
{
	FString text;
	for (const SDiagnostic& problem : Problems)
	{
		text.AppendFormat(
			"\n  [{}] {} {}: {}", FormatDiagnosticCode(problem.Code), problem.Subject, problem.FieldPath,
			problem.Message);
	}
	return text;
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
	const std::vector<SCookedImport> expected {
		Self(FlatMeshLabel), Self("material:B"), Self("material:A"), Self(DefaultMaterialLabel)
	};
	EXPECT_EQ(cooked.Imports, expected)
		<< "the mesh, then Assimp's order (B is drawn first), the appended default last";
	EXPECT_EQ(cooked.MeshImport, 0u);
	EXPECT_EQ(cooked.MaterialImports, (std::vector<uint32> { 1u, 2u, 3u }));
	EXPECT_EQ(cooked.NodeCount, 0u);
	// Every import a sub-asset the registry holds.
	for (const SCookedImport& import : cooked.Imports)
	{
		EXPECT_FALSE(import.Guid.IsValid()) << "a zero GUID: this asset";
	}
	for (const FStringView label : {
		FStringView(FlatMeshLabel), FStringView("material:A"), FStringView("material:B"),
		FStringView(DefaultMaterialLabel)
	})
	{
		EXPECT_TRUE(Registry->Live().FindByPath(FString::Format("{}#{}", ModelPath, label).View()).has_value())
			<< FString(label).CStr();
	}
}

TEST_F(ModelBuilderTest, ARemapTargetReplacesExactlyItsLabelAndARemapEditRebuildsOnlyTheModel)
{
	WriteModel(RemapMeta("material:A", TargetGuid).View());
	WriteMaterialDocument("Цілі/Ціль.frt", TargetGuid, "roughness: 0.25\n");
	WriteMaterialDocument("Цілі/Інша.frt", OtherTargetGuid, "roughness: 0.75\n");
	StartRegistry();
	const std::vector<SAssetId64> others = {
		IdOf(FString::Format("{}#{}", ModelPath, FlatMeshLabel).View()),
		IdOf(FString::Format("{}#material:A", ModelPath).View()),
		IdOf(FString::Format("{}#material:B", ModelPath).View()),
		IdOf(FString::Format("{}#{}", ModelPath, DefaultMaterialLabel).View()), IdOf("/Project/Цілі/Ціль.frt"),
		IdOf("/Project/Цілі/Інша.frt")
	};
	{
		CBuildService& service = MakeService();
		const SCookedModel cooked = BuildModel(service);
		const std::vector<SCookedImport> expected {
			Self(FlatMeshLabel), Self("material:B"), Asset(TargetGuid), Self(DefaultMaterialLabel)
		};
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
	const std::vector<SCookedImport> expected {
		Self(FlatMeshLabel), Self("material:B"), Asset(OtherTargetGuid), Self(DefaultMaterialLabel)
	};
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
	const std::vector<SCookedImport> expected {
		Self(FlatMeshLabel), Self("material:B"), Self("material:A"), Self(DefaultMaterialLabel)
	};
	EXPECT_EQ(cooked.Imports, expected);
	bool bWarned = false;
	Registry->Live().ForEachProblem([&] (FStringView /*Subject*/, EProblemSource, const SDiagnostic& Diagnostic)
	{
		bWarned = bWarned
			|| (Diagnostic.Severity == ESeverity::Warning
				&& Diagnostic.Message.View().Contains(
					"SubAssets.Remap: the file has no sub-asset 'material:Vanished'"));
	});
	EXPECT_TRUE(bWarned) << "the importer's warning (AssetImporter.cpp) names the vanished label";
}

TEST_F(ModelBuilderTest, AHandWrittenRemapToADocumentBasedOnTheImportedMaterialBuildsWithoutACycle)
{
	// Duck_mat1's shape (decision 16): the document's base is the model's imported material, and the model remaps that
	// material to the document. The model imports the document; the document's base is the imported material, not itself.
	WriteModel(RemapMeta("material:A", TargetGuid).View());
	WriteMaterialDocument(
		"Модель/Model_A.frt", TargetGuid,
		FString::Format("base: {{ $asset: {}, sub: \"material:A\" }}\nroughness: 0.25\n", ModelGuid).View());
	StartRegistry();
	CBuildService& service = MakeService();
	const SCookedModel cooked = BuildModel(service);
	const std::vector<SCookedImport> expected {
		Self(FlatMeshLabel), Self("material:B"), Asset(TargetGuid), Self(DefaultMaterialLabel)
	};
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

TEST_F(ModelBuilderTest, ARemapTargetNamedByAGuidATextureAbsorbedIsBuild001ByTheTexturesType)
{
	// The Remap names a GUID the texture's meta lists in its Aliases (a consolidation): the registry answers it through its
	// alias index, as the cook and a load do, so the check meets the texture, not "no record has it".
	WriteModel(RemapMeta("material:A", RetiredGuid).View());
	CopyDemo("Models/Duck/DuckCM.png", "Текстури/Колір.png");
	WriteMeta("Текстури/Колір.png", TextureGuid, FString::Format("Aliases: [ {} ]\n", RetiredGuid).View());
	StartRegistry();
	const SAssetId retired { *SGuid::Parse(RetiredGuid), 0u };
	bool bRedirected = false;
	ASSERT_TRUE(Registry->Live().Find(retired, &bRedirected).has_value() && bRedirected)
		<< "the premise: the GUID answers through the alias index";
	ASSERT_FALSE(Registry->Live().Find(MakeAssetId64(retired)).has_value())
		<< "the premise: no record has it canonically";
	CBuildService& service = MakeService();
	FString failure;
	EXPECT_EQ(Build(service, IdOf(ModelPath), &failure), EEnsureResult::Failed);
	EXPECT_TRUE(failure.View().Contains("BUILD001")) << failure.CStr();
	EXPECT_TRUE(failure.View().Contains("SubAssets.Remap.material:A")) << failure.CStr();
	EXPECT_TRUE(failure.View().Contains("is no frt.Material (the registry holds it as frt.Texture)")) << failure.CStr();
}

TEST_F(ModelBuilderTest, ARemapToASubAssetWithNoBuildIsBuild001AtItsFieldPathByTheRegistrysType)
{
	// mesh:#0 is a glTF-native mesh entry (frt.Mesh), which nothing builds: its type is the registry's to say, not a build's.
	WriteModel(
		FString::Format("SubAssets:\n  Remap:\n    \"material:A\": {{ $asset: {}, sub: \"mesh:#0\" }}\n", ModelGuid)
			.View());
	StartRegistry();
	CBuildService& service = MakeService();
	FString failure;
	EXPECT_EQ(Build(service, IdOf(ModelPath), &failure), EEnsureResult::Failed);
	EXPECT_TRUE(failure.View().Contains("BUILD001")) << failure.CStr();
	EXPECT_TRUE(failure.View().Contains("SubAssets.Remap.material:A")) << failure.CStr();
	EXPECT_TRUE(failure.View().Contains("is no frt.Material (the registry holds it as frt.Mesh)")) << failure.CStr();
}

TEST_F(ModelBuilderTest, ARemapToItsOwnMaterialAssimpDoesNotImportBuildsTheModelAndIsCook001)
{
	// Material C, which no mesh draws: Assimp does not import it, so Analyze flags it NoBuild and nothing builds it (decision
	// 10). Unreferenced, it leaves the cook green. A Remap of material:A to it (`$asset: <the model's own GUID>`) is an
	// frt.Material by the registry's type, so the model builds and imports it; but the cook has nothing of C, and that
	// same-file edge is COOK001 naming why, never a package whose model imports an id its cooked registry lacks.
	SGltfDesc desc = MakeModel();
	desc.Materials.emplace_back().Name = "C";
	WriteGltf("Модель/Model.gltf", desc);
	WriteMeta("Модель/Model.gltf", ModelGuid);
	StartRegistry();
	SAssetData c;
	const std::optional<SRecordId> record =
		Registry->Live().FindByPath(FString::Format("{}#material:C", ModelPath).View());
	ASSERT_TRUE(record && Registry->Live().GetRecord(*record, c) && HasAnyFlags(c.Flags, ERecordFlags::NoBuild))
		<< "the premise: C is flagged NoBuild";
	const auto cook = [&] (FStringView Name)
	{
		SCookDesc cookDesc;
		cookDesc.Registry = Registry.get();
		cookDesc.Service = &MakeService();
		cookDesc.OutputDir = GetCookedDir(Tree->Tree.Root / Name.ToPath(), ETarget::Win64_D3D12);
		cookDesc.Options.bKeepGoing = true;
		return RunCook(cookDesc);
	};
	{
		const SCookResult unreferenced = cook("Кук без Remap");
		EXPECT_TRUE(unreferenced.bSucceeded) << DescribeProblems(unreferenced.Problems).CStr();
		EndServices();
	}

	WriteMeta(
		"Модель/Model.gltf", ModelGuid,
		FString::Format("SubAssets:\n  Remap:\n    \"material:A\": {{ $asset: {}, sub: \"material:C\" }}\n", ModelGuid)
			.View());
	Rescan({ "/Project/Модель" });
	{
		CBuildService& service = MakeService();
		const SCookedModel cooked = BuildModel(service);
		const std::vector<SCookedImport> expected {
			Self(FlatMeshLabel),
			Self("material:B"),
			SCookedImport { *SGuid::Parse(ModelGuid), MakeSubId("material:C") },
			Self(DefaultMaterialLabel)
		};
		EXPECT_EQ(cooked.Imports, expected) << "the model builds: C is an frt.Material";
		EndServices();
	}
	const SCookResult remapped = cook("Кук з Remap");
	EXPECT_FALSE(remapped.bSucceeded);
	const auto cook001 = std::find_if(
		remapped.Problems.begin(), remapped.Problems.end(),
		[] (const SDiagnostic& Problem) { return Problem.Code == Cook001; });
	ASSERT_NE(cook001, remapped.Problems.end()) << DescribeProblems(remapped.Problems).CStr();
	EXPECT_EQ(cook001->Subject, FString::Format("{}#material:A", ModelPath));
	EXPECT_EQ(cook001->FieldPath, "SubAssets.Remap.material:A");
	EXPECT_TRUE(cook001->Message.Contains(
		FString::Format("{}#material:C: material:C is used by no mesh Assimp imports", ModelPath).View()))
		<< cook001->Message.CStr();
}

TEST_F(ModelBuilderTest, ARemapTargetWhoseOwnBuildFailsIsKeptAsWrittenAndTheModelBuilds)
{
	// The document's base names a label the glTF does not have: the document's own BUILD001 (decision 16), never the model's.
	WriteModel(RemapMeta("material:A", TargetGuid).View());
	WriteMaterialDocument(
		"Цілі/Зламана.frt", TargetGuid,
		FString::Format("base: {{ $asset: {}, sub: \"material:Vanished\" }}\nroughness: 0.25\n", ModelGuid).View());
	StartRegistry();
	CBuildService& service = MakeService();
	const SCookedModel cooked = BuildModel(service);
	const std::vector<SCookedImport> expected {
		Self(FlatMeshLabel), Self("material:B"), Asset(TargetGuid), Self(DefaultMaterialLabel)
	};
	EXPECT_EQ(cooked.Imports, expected) << "the target as written: its failure is its load's to report";
	FString failure;
	EXPECT_EQ(Build(service, IdOf("/Project/Цілі/Зламана.frt"), &failure), EEnsureResult::Failed);
	EXPECT_TRUE(failure.View().Contains("BUILD001")) << failure.CStr();
}

TEST_F(ModelBuilderTest, ARemapTargetWhoseBaseIsTheModelItselfClosesNoCycle)
{
	// A mistaken `base:` naming the model (not one of its materials): the document fails on its own (a base that is no
	// material), and the model, which never builds its Remap target, builds.
	WriteModel(RemapMeta("material:A", TargetGuid).View());
	WriteMaterialDocument(
		"Цілі/Петля.frt", TargetGuid, FString::Format("base: {{ $asset: {} }}\nroughness: 0.25\n", ModelGuid).View());
	StartRegistry();
	CBuildService& service = MakeService();
	const SCookedModel cooked = BuildModel(service);
	const std::vector<SCookedImport> expected {
		Self(FlatMeshLabel), Self("material:B"), Asset(TargetGuid), Self(DefaultMaterialLabel)
	};
	EXPECT_EQ(cooked.Imports, expected);
	FString failure;
	EXPECT_EQ(Build(service, IdOf("/Project/Цілі/Петля.frt"), &failure), EEnsureResult::Failed);
	EXPECT_TRUE(failure.View().Contains("BUILD001")) << failure.CStr();
	EXPECT_FALSE(failure.View().Contains("cycle")) << failure.CStr();
}

TEST_F(ModelBuilderTest, ASavedEditOfARemapTargetRebuildsTheTargetAndNoModel)
{
	WriteModel(RemapMeta("material:A", TargetGuid).View());
	WriteMaterialDocument("Цілі/Ціль.frt", TargetGuid, "roughness: 0.25\n");
	StartRegistry();
	{
		CBuildService& service = MakeService();
		(void)BuildModel(service);
		FString failure;
		EXPECT_EQ(Build(service, IdOf("/Project/Цілі/Ціль.frt"), &failure), EEnsureResult::Ready) << failure.CStr();
		EndServices();
	}

	// The target's content changes, its type does not: the model's inputs (its intermediate, the Remap answer) are current.
	WriteContent("Цілі/Ціль.frt", "$type: frt.Material\n$version: 4\nroughness: 0.75\n");
	Rescan({ "/Project/Цілі" });
	CBuildService& service = MakeService();
	const SCookedModel cooked = BuildModel(service);
	EXPECT_EQ(cooked.Imports[2], Asset(TargetGuid));
	EXPECT_EQ(service.GetCounters().Builds, 0u) << "the model is current: it never read the target's content";
	FString failure;
	EXPECT_EQ(Build(service, IdOf("/Project/Цілі/Ціль.frt"), &failure), EEnsureResult::Ready) << failure.CStr();
	EXPECT_EQ(service.GetCounters().Builds, 1u) << "the target alone";
}

TEST_F(ModelBuilderTest, ARemapTargetWhoseTypeChangesUnderTheSameIdRebuildsTheModel)
{
	// The Remap input records the target's asset type with its id: the material document gone and a texture taking its GUID
	// makes the model's step stale, and its rebuild is BUILD001 (beside the last good output, which stays published: M8
	// decision 54's rule for a failed step).
	WriteModel(RemapMeta("material:A", TargetGuid).View());
	WriteMaterialDocument("Цілі/Ціль.frt", TargetGuid, "roughness: 0.25\n");
	StartRegistry();
	{
		CBuildService& service = MakeService();
		(void)BuildModel(service);
		EndServices();
	}

	std::error_code ec;
	std::filesystem::remove(ContentPath("Цілі/Ціль.frt"), ec);
	std::filesystem::remove(ContentPath("Цілі/Ціль.frt.meta"), ec);
	CopyDemo("Models/Duck/DuckCM.png", "Цілі/Ціль.png");
	WriteMeta("Цілі/Ціль.png", TargetGuid);
	Rescan({ "/Project/Цілі" });
	CBuildService& service = MakeService();
	EXPECT_EQ(Build(service, IdOf(ModelPath)), EEnsureResult::Ready) << "the last good output";
	const FString failure = Failure(service, IdOf(ModelPath));
	EXPECT_TRUE(failure.View().Contains("SubAssets.Remap.material:A")) << failure.CStr();
	EXPECT_TRUE(failure.View().Contains("is no frt.Material (the registry holds it as frt.Texture)")) << failure.CStr();
	EXPECT_EQ(service.GetCounters().Builds, 1u) << "the model's step ran again";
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
