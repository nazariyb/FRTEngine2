// The Model.Gltf importer's Translate step (Assets/Pipeline/Importers/GltfTranslate.h, AssimpRecordingIo.h; AssetManager-Design
// §7.1, §7.3, §14.3; M9a decisions 10-15, 18, 62; piece K9b), through the real CBuildService over scratch projects (copies of
// Demo's Duck and Cube, and glTFs the tests write; non-ASCII paths, a DDC of the test's own), and directly through a build
// context over bytes for the checks and the threads. Invariants:
// - the step's recorded inputs are the source (in its key), each `.bin` Assimp opened (a File input with its content) and
//   each texture probe (a Path input, answered or not), and nothing else: Assimp reads through the recording I/O alone;
// - a URI that names a file only once its escapes are decoded resolves decoded - the buffer Assimp opens and the texture
//   probe alike - with the as-written forms recorded as absent and unanswered;
// - a missing `.bin` fails the record's steps with one BUILD001 naming it, and the recorded absent input builds them once
//   the file is there;
// - `Hierarchy: Preserve` is BUILD001 at Settings.Hierarchy (decision 11);
// - decision 10's checks: the material count, a material whose label collides (S0 request 7) and a material name that is
//   not its glTF material's each fail on a synthetic glTF (and pass on the real order);
// - the intermediate's materials follow Assimp's retrieval order, not the document's, on a glTF whose references run out of
//   document order; a glTF material Assimp does not import is exactly one Analyze flags NoBuild, and GetBuilds names no build
//   for it (decision 10);
// - `Tangents: Import` keeps a file's tangents (so does Generate: Assimp computes only missing ones) and leaves a mesh
//   without them the kernel's default frame, which Generate computes; `ScaleFactor: 0.01` scales positions and the bounds
//   by it, areas by 1e-4, and leaves normals bit for bit;
// - Translate's streams and sections are SRenderModel::LoadFromFile's for Duck and Cube (cached vs direct, §17 R3), and the
//   Mesh step's chunks are its kernel output;
// - Duck, Cube and a synthetic glTF translated by 24 calls on 8 threads at once give intermediates byte-identical to one
//   serial call each, each call one counted import (decision 18: one Assimp::Importer per call, no logger);
// - every Demo glTF translates (decision 62: Fox and Lantern included), so none fails Demo's cook;
// - an embedded image in a slot gives it no texture, probes nothing and warns once (decision 14);
// - Translate resolves every buffer and image URI to the mount path Analyze resolves it to (Translate's own copy of the
//   relative-path rule, a source of its row, equals ImporterUtils.h's ResolveRelativeReference, which Analyze uses): a
//   separator either way, empty and "." segments, "..", a climb above the mount, an absolute path, a drive, a scheme, an
//   escape only the decoded form resolves - and probes nothing for a URI Analyze refuses.
// Dev builds only (the build service and the builders are dev tools); every wait bounded.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#include "Assets/Builders/ModelBuildTestSupport.h"
#include "Assets/Importers/ImporterTestUtils.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Pipeline/Builders/MaterialBuilder.h"
#include "Assets/Pipeline/Builders/MeshBuilder.h"
#include "Assets/Pipeline/Builders/ModelIntermediate.h"
#include "Assets/Pipeline/GltfParse.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Pipeline/Importers/AssimpRecordingIo.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Pipeline/Importers/GltfTranslate.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Types/MeshContentsLine.h"
#include "Assets/Types/MeshDerived.h"
#include "Assets/Types/MeshTypes.h"
#include "Graphics/Model.h"
#include "Graphics/Render/MaterialLibrary.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::models;


namespace
{
constexpr FStringLiteral DuckPath = "/Project/Качка 鸭/Duck.gltf";
constexpr FStringLiteral CubePath = "/Project/Куб/Cube.gltf";
constexpr FStringLiteral TangentModels[] = { "/Project/Дотичні/Generate.gltf", "/Project/Дотичні/Import.gltf" };

// A glTF's files in memory: the root and other files by the names Assimp opens them with.
class CMemorySource final : public IGltfFileSource
{
public:
	std::optional<std::span<const uint8>> ReadRoot () override { return std::span<const uint8>(Root); }
	std::optional<std::vector<uint8>> Read (FStringView Name) override
	{
		const auto file = Files.find(FString(Name));
		return file != Files.end() ? std::optional<std::vector<uint8>>(file->second) : std::nullopt;
	}

	std::vector<uint8> Root;
	std::map<FString, std::vector<uint8>> Files;
};

std::vector<uint8> ToBytes (FStringView Text)
{
	return std::vector<uint8>(Text.AsBytes().begin(), Text.AsBytes().end());
}

// The two-material glTF of the checks: material B drawn by mesh 0, A by mesh 1 (so Assimp's order is [1, 0]).
SGltfDesc MakeOutOfOrderDesc ()
{
	SGltfDesc desc;
	desc.Materials.resize(2u);
	desc.Materials[0].Name = "A";
	desc.Materials[1].Name = "B";
	desc.Materials[1].BaseColor[0] = 0.25f;
	desc.Meshes.push_back({ MakeQuad(0.0f, 1.0f, 1) });
	desc.Meshes.push_back({ MakeQuad(2.0f, 1.0f, 0) });
	return desc;
}

const SDdcInput* FindInput (const SBuildStateEntry& Entry, FStringView Kind, FStringView Name)
{
	const auto input = std::find_if(Entry.Inputs.begin(), Entry.Inputs.end(), [&] (const SDdcInput& I) { return I.Kind == Kind && I.Name == Name; });
	return input != Entry.Inputs.end() ? &*input : nullptr;
}

std::vector<FString> InputNames (const SBuildStateEntry& Entry, FStringView Kind)
{
	std::vector<FString> names;
	for (const SDdcInput& input : Entry.Inputs)
	{
		if (input.Kind == Kind)
		{
			names.push_back(input.Name);
		}
	}
	return names;
}

// An intermediate as read, and the bytes its views look into (kept together: the views die with the bytes).
struct SIntermediate
{
	std::vector<uint8> Bytes;
	SModelIntermediate Value;
};

SIntermediate ReadIntermediate (std::vector<uint8> Bytes)
{
	SIntermediate out;
	out.Bytes = std::move(Bytes);
	FString error;
	EXPECT_TRUE(ReadModelIntermediate(out.Bytes, out.Value, error)) << error.CStr();
	return out;   // a move keeps the vector's buffer, so the views stay valid
}

std::vector<FString> Labels (const SModelIntermediate& Intermediate)
{
	std::vector<FString> labels;
	for (const SModelMaterial& material : Intermediate.Materials)
	{
		labels.push_back(material.Label);
	}
	return labels;
}

// The section drawn with the material labelled Label; null when none is.
const SModelSection* SectionOf (const SModelIntermediate& Intermediate, FStringView Label)
{
	for (const SModelSection& section : Intermediate.Sections)
	{
		if (section.MaterialIndex < Intermediate.Materials.size() && Intermediate.Materials[section.MaterialIndex].Label == Label)
		{
			return &section;
		}
	}
	return nullptr;
}

// A Build:Path input's hash when the probe answered nothing: the build service hashes the answer's id (GUID, then the SubId
// little endian), the zero id for none.
hash::SContentHash UnansweredProbe ()
{
	return hash::HashContent(std::vector<uint8>(SGuid::Size + 8u, 0u));
}

uint32 Bits (float Value)
{
	return std::bit_cast<uint32>(Value);
}

class GltfTranslateTest : public CModelProjectTest
{
protected:
	void CopyDuck (FStringView Folder = "Качка 鸭")
	{
		CopyDemo("Models/Duck/Duck.gltf", FString::Format("{}/Duck.gltf", Folder).View());
		CopyDemo("Models/Duck/Duck0.bin", FString::Format("{}/Duck0.bin", Folder).View());
		CopyDemo("Models/Duck/DuckCM.png", FString::Format("{}/DuckCM.png", Folder).View());
	}

	void CopyCube ()
	{
		CopyDemo("Models/Cube/Cube.gltf", "Куб/Cube.gltf");
		CopyDemo("Models/Cube/Cube.bin", "Куб/Cube.bin");
		CopyDemo("Models/Cube/Cube_BaseColor.png", "Куб/Cube_BaseColor.png");
		CopyDemo("Models/Cube/Cube_MetallicRoughness.png", "Куб/Cube_MetallicRoughness.png");
	}

	// The model's mesh:#flat built by Service; Ready expected.
	void BuildMesh (CBuildService& Service, FStringView ModelPath)
	{
		FString failure;
		EXPECT_EQ(Build(Service, IdOf(FString::Format("{}#{}", ModelPath, FlatMeshLabel).View()), &failure), EEnsureResult::Ready)
			<< FString(ModelPath).CStr() << ": " << failure.CStr();
	}
};
}


TEST_F(GltfTranslateTest, TheSourceEachBufferAndEachTextureProbeAreItsRecordedInputs)
{
	CopyDuck();
	StartRegistry();
	CBuildService& service = MakeService();
	BuildMesh(service, DuckPath);
	EXPECT_EQ(service.GetCounters().Translated, 1u);
	EndServices();

	const std::optional<SBuildStateEntry> entry = TranslateEntryOf(DuckPath);
	ASSERT_TRUE(entry.has_value());
	EXPECT_EQ(entry->Status, EBuildStatus::Ok);
	EXPECT_EQ(entry->ValueNames, std::vector<FString> { FString(ModelIntermediateValue) });
	// The source: in the step's key, its stamp the file's.
	const std::vector<uint8> source = platform::ReadFileBytes(ContentPath("Качка 鸭/Duck.gltf")).value_or(std::vector<uint8>());
	EXPECT_EQ(entry->Source.Hash, hash::HashContent(source));
	EXPECT_EQ(entry->Source.Size, source.size());
	// Assimp opened one other file, the buffer, through the recording I/O: one File input, its content.
	const std::vector<uint8> buffer = platform::ReadFileBytes(ContentPath("Качка 鸭/Duck0.bin")).value_or(std::vector<uint8>());
	EXPECT_EQ(InputNames(*entry, "File"), std::vector<FString> { FString("/Project/Качка 鸭/Duck0.bin") });
	const SDdcInput* bin = FindInput(*entry, "File", "/Project/Качка 鸭/Duck0.bin");
	ASSERT_NE(bin, nullptr);
	EXPECT_EQ(bin->Hash, hash::HashContent(buffer));
	EXPECT_EQ(bin->Size, buffer.size());
	// The one texture the material names, probed through the registry (decision 15) and answered.
	EXPECT_EQ(InputNames(*entry, "Path"), std::vector<FString> { FString("/Project/Качка 鸭/DuckCM.png") });
	ASSERT_NE(FindInput(*entry, "Path", "/Project/Качка 鸭/DuckCM.png"), nullptr);
	EXPECT_NE(FindInput(*entry, "Path", "/Project/Качка 鸭/DuckCM.png")->Hash, UnansweredProbe());
	for (const SDdcInput& input : entry->Inputs)
	{
		EXPECT_TRUE(input.Kind == FStringView("File") || input.Kind == FStringView("Path")) << input.Kind.CStr() << " " << input.Name.CStr();
	}

	const SIntermediate read = ReadIntermediate(IntermediateOf(DuckPath));
	const SModelIntermediate& intermediate = read.Value;
	EXPECT_EQ(Labels(intermediate), (std::vector<FString> { "material:blinn3-fx", "material:#default" }));
	ASSERT_EQ(intermediate.Materials.size(), 2u);
	EXPECT_EQ(intermediate.Materials[0].GltfIndex, 0u);
	EXPECT_EQ(intermediate.Materials[1].GltfIndex, NoGltfMaterial);
	EXPECT_EQ(intermediate.Materials[0].SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::BaseColor)], FString("/Project/Качка 鸭/DuckCM.png"));
	EXPECT_TRUE(intermediate.Materials[1].SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::BaseColor)].IsEmpty());
}

TEST_F(GltfTranslateTest, AUriThatOnlyExistsDecodedResolvesDecodedForTheBufferAndTheTexture)
{
	SGltfDesc desc;
	desc.BufferUri = "Brick%20Wall.bin";
	desc.Materials.resize(1u);
	desc.Materials[0].Name = "Brick";
	desc.Materials[0].BaseColorUri = "Brick%20Wall.png";
	desc.Meshes.push_back({ MakeQuad(0.0f, 1.0f, 0) });
	WriteGltf("Цегла/Стіна.gltf", desc, "Brick Wall.bin");
	CopyDemo("Models/Duck/DuckCM.png", "Цегла/Brick Wall.png");
	StartRegistry();
	constexpr FStringLiteral wall = "/Project/Цегла/Стіна.gltf";
	CBuildService& service = MakeService();
	BuildMesh(service, wall);
	EndServices();

	const std::optional<SBuildStateEntry> entry = TranslateEntryOf(wall);
	ASSERT_TRUE(entry.has_value());
	// The buffer: as written first (absent, recorded so), then decoded (read).
	const SDdcInput* asWritten = FindInput(*entry, "File", "/Project/Цегла/Brick%20Wall.bin");
	ASSERT_NE(asWritten, nullptr);
	EXPECT_FALSE(asWritten->Hash.IsValid());
	const SDdcInput* decoded = FindInput(*entry, "File", "/Project/Цегла/Brick Wall.bin");
	ASSERT_NE(decoded, nullptr);
	EXPECT_TRUE(decoded->Hash.IsValid());
	// The texture: the as-written path answers nothing, the decoded one a record.
	ASSERT_NE(FindInput(*entry, "Path", "/Project/Цегла/Brick%20Wall.png"), nullptr);
	EXPECT_EQ(FindInput(*entry, "Path", "/Project/Цегла/Brick%20Wall.png")->Hash, UnansweredProbe());
	ASSERT_NE(FindInput(*entry, "Path", "/Project/Цегла/Brick Wall.png"), nullptr);
	EXPECT_NE(FindInput(*entry, "Path", "/Project/Цегла/Brick Wall.png")->Hash, UnansweredProbe());

	const SIntermediate read = ReadIntermediate(IntermediateOf(wall));
	const SModelIntermediate& intermediate = read.Value;
	ASSERT_EQ(intermediate.Materials.size(), 2u);
	EXPECT_EQ(intermediate.Materials[0].SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::BaseColor)], FString("/Project/Цегла/Brick Wall.png"));
}

TEST_F(GltfTranslateTest, AMissingBufferFailsWithBuild001NamingItAndBuildsOnceItIsThere)
{
	SGltfDesc desc;
	desc.BufferUri = "відсутній.bin";
	desc.Meshes.push_back({ MakeQuad(0.0f, 1.0f, -1) });
	std::vector<uint8> buffer;
	WriteContent("Відсутній/Модель.gltf", WriteGltfJson(desc, buffer).View());
	StartRegistry();
	constexpr FStringLiteral model = "/Project/Відсутній/Модель.gltf";
	const SAssetId64 mesh = IdOf(FString::Format("{}#{}", model, FlatMeshLabel).View());
	{
		CBuildService& service = MakeService();
		FString failure;
		EXPECT_EQ(Build(service, mesh, &failure), EEnsureResult::Failed);
		EXPECT_TRUE(failure.View().Contains("BUILD001")) << failure.CStr();
		EXPECT_TRUE(failure.View().Contains("відсутній.bin")) << failure.CStr();
		EXPECT_EQ(service.GetCounters().Translated, 1u);
		EndServices();
	}
	// The absent buffer is a recorded input: once it is there, the record builds.
	WriteBytes("Відсутній/відсутній.bin", buffer);
	Rescan({ "/Project/Відсутній/відсутній.bin" });
	CBuildService& service = MakeService();
	FString failure;
	EXPECT_EQ(Build(service, mesh, &failure), EEnsureResult::Ready) << failure.CStr();
	EXPECT_EQ(service.GetCounters().Translated, 1u);
}

TEST_F(GltfTranslateTest, HierarchyPreserveIsRefusedAtItsField)
{
	CopyCube();
	WriteMeta("Куб/Cube.gltf", "5d0c6f1e2a3b4c7d8e9f0a1b2c3d4e5f", "SettingsVersion: 1\nSettings:\n  Hierarchy: Preserve\n");
	StartRegistry();
	CBuildService& service = MakeService();
	FString failure;
	EXPECT_EQ(Build(service, IdOf(FString::Format("{}#{}", CubePath, FlatMeshLabel).View()), &failure), EEnsureResult::Failed);
	EXPECT_TRUE(failure.View().Contains("BUILD001")) << failure.CStr();
	EXPECT_TRUE(failure.View().Contains(PreserveRefusal)) << failure.CStr();
	EXPECT_TRUE(failure.View().Contains(HierarchyFieldPath)) << failure.CStr();
	EXPECT_EQ(service.GetCounters().Translated, 1u);
	const uint64 imports = GetModelImportsCount();
	// ImportGltfScene refuses it too, before Assimp reads anything (no import counted).
	CMemorySource source;
	CAssimpRecordingIo io(source, "Mem/Cube.gltf");
	CGltfScene scene;
	FString error;
	FString fieldPath;
	SModelSettingsEcho preserve;
	preserve.Hierarchy = EModelHierarchy::Preserve;
	EXPECT_FALSE(ImportGltfScene(io.GetIoSystem(), "Mem/Cube.gltf", preserve, scene, error, &fieldPath));
	EXPECT_EQ(error, FString(PreserveRefusal));
	EXPECT_EQ(fieldPath, FString(HierarchyFieldPath));
	EXPECT_EQ(scene.Get(), nullptr);
	EXPECT_EQ(GetModelImportsCount(), imports);
}

TEST_F(GltfTranslateTest, TheCountTheLabelAndTheNameChecksEachFailOnAMismatch)
{
	// Directly: the checks of decision 10 against the real order, then against orders that are not Assimp's.
	CMemorySource source;
	const FString json = WriteGltfJson(MakeOutOfOrderDesc(), source.Files["Mem/buffer.bin"]);
	source.Root = ToBytes(json.View());
	CAssimpRecordingIo io(source, "Mem/Model.gltf");
	CGltfScene scene;
	FString error;
	ASSERT_TRUE(ImportGltfScene(io.GetIoSystem(), "Mem/Model.gltf", SModelSettingsEcho {}, scene, error)) << error.CStr();
	ASSERT_NE(scene.Get(), nullptr);
	const TGltfDataPtr data = ParseGltfJson(source.Root, &error);
	ASSERT_NE(data, nullptr) << error.CStr();
	const std::vector<uint32> order = GltfAssimpMaterialOrder(*data);
	EXPECT_EQ(order, (std::vector<uint32> { 1u, 0u })) << "B is retrieved first";
	EXPECT_TRUE(CheckGltfMaterialOrder(*scene.Get(), *data, order, error)) << error.CStr();

	const std::vector<uint32> tooFew { 1u };
	EXPECT_FALSE(CheckGltfMaterialOrder(*scene.Get(), *data, tooFew, error));
	EXPECT_TRUE(error.View().Contains("imported 3 materials")) << error.CStr();
	const std::vector<uint32> documentOrder { 0u, 1u };
	EXPECT_FALSE(CheckGltfMaterialOrder(*scene.Get(), *data, documentOrder, error));
	EXPECT_TRUE(error.View().Contains("Assimp's material 0 is named 'B' where glTF material 0")) << error.CStr();

	// A material whose label collides (S0 request 7): "a", "a", "a#2" with only the third drawn - its label is the second's,
	// so it has no sub-asset, and Translate refuses the file (BUILD001), through the real service.
	SGltfDesc collision;
	collision.Materials.resize(3u);
	collision.Materials[0].Name = "a";
	collision.Materials[1].Name = "a";
	collision.Materials[2].Name = "a#2";
	collision.Meshes.push_back({ MakeQuad(0.0f, 1.0f, 2) });
	WriteGltf("Зіткнення/Model.gltf", collision);
	StartRegistry();
	CBuildService& service = MakeService();
	FString failure;
	EXPECT_EQ(Build(service, IdOf("/Project/Зіткнення/Model.gltf#mesh:#flat"), &failure), EEnsureResult::Failed);
	EXPECT_TRUE(failure.View().Contains("BUILD001")) << failure.CStr();
	EXPECT_TRUE(failure.View().Contains("Assimp's material 0 (glTF material 2) has no label")) << failure.CStr();
}

TEST_F(GltfTranslateTest, TheIntermediatesMaterialsFollowAssimpsOrderNotTheDocuments)
{
	// Materials A, B, C; mesh 0 draws C, mesh 1 draws A, nothing draws B: Assimp retrieves [2, 0] and appends its default.
	SGltfDesc desc;
	desc.Materials.resize(3u);
	desc.Materials[0].Name = "A";
	desc.Materials[1].Name = "B";
	desc.Materials[2].Name = "C";
	desc.Materials[2].BaseColor[1] = 0.5f;
	desc.Meshes.push_back({ MakeQuad(0.0f, 1.0f, 2) });
	desc.Meshes.push_back({ MakeQuad(2.0f, 1.0f, 0) });
	WriteGltf("Порядок/Model.gltf", desc);
	StartRegistry();
	constexpr FStringLiteral model = "/Project/Порядок/Model.gltf";
	CBuildService& service = MakeService();
	BuildMesh(service, model);

	const SIntermediate read = ReadIntermediate(IntermediateOf(model));
	const SModelIntermediate& intermediate = read.Value;
	EXPECT_EQ(Labels(intermediate), (std::vector<FString> { "material:C", "material:A", "material:#default" }));
	ASSERT_EQ(intermediate.Materials.size(), 3u);
	EXPECT_EQ(intermediate.Materials[0].GltfIndex, 2u);
	EXPECT_EQ(intermediate.Materials[1].GltfIndex, 0u);
	EXPECT_EQ(intermediate.Materials[2].GltfIndex, NoGltfMaterial);
	EXPECT_EQ(Bits(intermediate.Materials[0].BaseColor[1]), Bits(0.5f)) << "C's factors are under C's label";
	ASSERT_NE(SectionOf(intermediate, "material:C"), nullptr);
	ASSERT_NE(SectionOf(intermediate, "material:A"), nullptr);

	// B keeps its Analyze entry, flagged NoBuild (Analyze's replay of Assimp's order, decision 10): exactly the glTF
	// materials the intermediate does not describe are flagged, and GetBuilds names no build for B (decisions 10, 49: a
	// reference to it is COOK001, never a failing build).
	for (const FStringView label : { FStringView("material:A"), FStringView("material:B"), FStringView("material:C") })
	{
		SAssetData data;
		const std::optional<SRecordId> record = Registry->Live().FindByPath(FString::Format("{}#{}", model, label).View());
		ASSERT_TRUE(record.has_value() && Registry->Live().GetRecord(*record, data)) << FString(label).CStr();
		const bool bDescribed = std::any_of(intermediate.Materials.begin(), intermediate.Materials.end(),
			[&] (const SModelMaterial& Material) { return Material.Label.View() == label; });
		EXPECT_EQ(HasAnyFlags(data.Flags, ERecordFlags::NoBuild), !bDescribed) << FString(label).CStr();
	}
	FString failure;
	EXPECT_EQ(Build(service, IdOf("/Project/Порядок/Model.gltf#material:B"), &failure), EEnsureResult::Failed);
	EXPECT_TRUE(failure.View().Contains("names no build for it")) << failure.CStr();
	EXPECT_FALSE(failure.View().Contains("BUILD001")) << failure.CStr();
	EXPECT_EQ(Build(service, IdOf("/Project/Порядок/Model.gltf#material:C"), &failure), EEnsureResult::Ready) << failure.CStr();
	EXPECT_EQ(service.GetCounters().Translated, 1u) << "one Translate for the record's steps";
}

TEST_F(GltfTranslateTest, TangentsImportKeepsFileTangentsAndLeavesTheRestTheDefaultFrame)
{
	// Mesh 0 has file tangents (along +Y, w -1); mesh 1 has none, and its u runs along +Y, so a computed tangent is not the
	// kernel's default (1, 0, 0). Two materials keep the two apart through PreTransformVertices.
	SGltfDesc desc;
	desc.Materials.resize(2u);
	desc.Materials[0].Name = "WithTangents";
	desc.Materials[1].Name = "WithoutTangents";
	SGltfPrimitive with = MakeQuad(0.0f, 1.0f, 0);
	with.Tangents = { 0.0f, 1.0f, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f, -1.0f };
	SGltfPrimitive without = MakeQuad(2.0f, 1.0f, 1);
	without.Uvs = { 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f };
	desc.Meshes.push_back({ with });
	desc.Meshes.push_back({ without });
	desc.BufferUri = "Generate.bin";
	WriteGltf("Дотичні/Generate.gltf", desc);
	desc.BufferUri = "Import.bin";
	WriteGltf("Дотичні/Import.gltf", desc);
	WriteMeta("Дотичні/Import.gltf", "6e1d7f2a3b4c4d8e9f0a1b2c3d4e5f60", "SettingsVersion: 1\nSettings:\n  Tangents: Import\n");
	StartRegistry();
	CBuildService& service = MakeService();
	BuildMesh(service, "/Project/Дотичні/Generate.gltf");
	BuildMesh(service, "/Project/Дотичні/Import.gltf");

	for (const FStringLiteral path : TangentModels)
	{
		SCOPED_TRACE(path);
		const bool bImport = FStringView(path).Contains("Import");
		const SIntermediate read = ReadIntermediate(IntermediateOf(path));
		const SModelIntermediate& intermediate = read.Value;
		EXPECT_EQ(intermediate.Settings.Tangents, bImport ? EModelTangents::Import : EModelTangents::Generate);
		std::vector<graphics::SVertex> vertices;
		intermediate.ReadVertices(vertices);
		const SModelSection* const kept = SectionOf(intermediate, "material:WithTangents");
		const SModelSection* const filled = SectionOf(intermediate, "material:WithoutTangents");
		ASSERT_NE(kept, nullptr);
		ASSERT_NE(filled, nullptr);
		for (uint32 v = 0u; v < kept->VertexCount; ++v)
		{
			const graphics::SVertex& vertex = vertices[kept->VertexOffset + v];
			EXPECT_EQ(Bits(vertex.Tangent.x), Bits(0.0f));
			EXPECT_EQ(Bits(vertex.Tangent.y), Bits(1.0f));
			EXPECT_EQ(Bits(vertex.Tangent.z), Bits(0.0f));
		}
		for (uint32 v = 0u; v < filled->VertexCount; ++v)
		{
			const graphics::SVertex& vertex = vertices[filled->VertexOffset + v];
			const bool bDefaultFrame = Bits(vertex.Tangent.x) == Bits(1.0f) && Bits(vertex.Tangent.y) == Bits(0.0f) && Bits(vertex.Tangent.z) == Bits(0.0f)
				&& Bits(vertex.Bitangent.x) == Bits(0.0f) && Bits(vertex.Bitangent.y) == Bits(0.0f) && Bits(vertex.Bitangent.z) == Bits(1.0f);
			EXPECT_EQ(bDefaultFrame, bImport) << "vertex " << v << ": Import leaves the kernel's default frame, Generate computes one";
		}
	}
}

TEST_F(GltfTranslateTest, ScaleFactorScalesPositionsBoundsAndAreasButNotNormals)
{
	CopyDuck("Одиниця");
	CopyDuck("Сота");
	WriteMeta("Сота/Duck.gltf", "7f2e8a3b4c5d4e9f8a1b2c3d4e5f6071", "SettingsVersion: 1\nSettings:\n  ScaleFactor: 0.01\n");
	StartRegistry();
	CBuildService& service = MakeService();
	const auto meshOf = [&] (FStringView Folder)
	{
		const SAssetId64 id = IdOf(FString::Format("/Project/{}/Duck.gltf#{}", Folder, FlatMeshLabel).View());
		FString failure;
		EXPECT_EQ(Build(service, id, &failure), EEnsureResult::Ready) << failure.CStr();
		return ValuesOf(service, id);
	};
	const std::vector<std::vector<uint8>> unit = meshOf("Одиниця");
	const std::vector<std::vector<uint8>> scaled = meshOf("Сота");
	ASSERT_EQ(unit.size(), 4u);
	ASSERT_EQ(scaled.size(), 4u);
	EXPECT_EQ(ReadIntermediate(IntermediateOf("/Project/Сота/Duck.gltf")).Value.Settings.ScaleFactor, 0.01);

	SCookedMeshView a;
	SCookedMeshView b;
	FString error;
	ASSERT_TRUE(ReadCookedMesh(unit[0], a, error)) << error.CStr();
	ASSERT_TRUE(ReadCookedMesh(scaled[0], b, error)) << error.CStr();
	ASSERT_EQ(a.VertexCount, b.VertexCount);
	ASSERT_EQ(a.SectionCount, b.SectionCount);
	ASSERT_EQ(unit[1].size(), scaled[1].size());
	const auto vertexAt = [] (const std::vector<uint8>& Bytes, uint32 Index)
	{
		graphics::SVertex vertex;
		std::memcpy(&vertex, Bytes.data() + static_cast<size_t>(Index) * sizeof(graphics::SVertex), sizeof(vertex));
		return vertex;
	};
	const auto scaledBits = [] (float Value) { return Bits(static_cast<float>(static_cast<double>(Value) * 0.01)); };
	for (uint32 v = 0u; v < a.VertexCount; ++v)
	{
		const graphics::SVertex p = vertexAt(unit[1], v);
		const graphics::SVertex q = vertexAt(scaled[1], v);
		ASSERT_EQ(Bits(q.Position.x), scaledBits(p.Position.x)) << "vertex " << v;
		ASSERT_EQ(Bits(q.Position.y), scaledBits(p.Position.y)) << "vertex " << v;
		ASSERT_EQ(Bits(q.Position.z), scaledBits(p.Position.z)) << "vertex " << v;
		ASSERT_EQ(Bits(q.Normal.x), Bits(p.Normal.x)) << "vertex " << v;
		ASSERT_EQ(Bits(q.Normal.y), Bits(p.Normal.y)) << "vertex " << v;
		ASSERT_EQ(Bits(q.Normal.z), Bits(p.Normal.z)) << "vertex " << v;
	}
	EXPECT_EQ(unit[2], scaled[2]) << "the indices";
	for (uint32 axis = 0u; axis < 3u; ++axis)
	{
		EXPECT_NEAR(b.BoundsMin[axis], a.BoundsMin[axis] * 0.01f, std::fabs(a.BoundsMin[axis]) * 1e-6f);
		EXPECT_NEAR(b.BoundsMax[axis], a.BoundsMax[axis] * 0.01f, std::fabs(a.BoundsMax[axis]) * 1e-6f);
	}
	for (uint32 s = 0u; s < a.SectionCount; ++s)
	{
		const graphics::SMeshSection sa = a.GetSection(s);
		const graphics::SMeshSection sb = b.GetSection(s);
		ASSERT_GT(sa.Area, 0.0f);
		EXPECT_NEAR(sb.Area / sa.Area, 1e-4f, 1e-4f * 1e-4f) << "section " << s;
	}
}

TEST_F(GltfTranslateTest, TranslateGivesLoadFromFilesStreamsForDuckAndCube)
{
	FRT_TEST_MEMORY_POOL();   // SRenderModel holds TArrays
	CopyDuck();
	CopyCube();
	StartRegistry();
	CBuildService& service = MakeService();
	for (const FStringLiteral model : { DuckPath, CubePath })
	{
		SCOPED_TRACE(model);
		const SAssetId64 id = IdOf(FString::Format("{}#{}", model, FlatMeshLabel).View());
		FString failure;
		ASSERT_EQ(Build(service, id, &failure), EEnsureResult::Ready) << failure.CStr();
		const SIntermediate read = ReadIntermediate(IntermediateOf(model));
		const SModelIntermediate& intermediate = read.Value;

		// Direct: the runtime's import of the same file (a detached library: its materials are transients).
		graphics::CMaterialLibrary library;
		const graphics::SRenderModel direct = graphics::SRenderModel::LoadFromFile(ContentPath(FStringView(model).RightChop(9u)), {}, library);
		ASSERT_EQ(intermediate.VertexCount, direct.Vertices.Count());
		ASSERT_EQ(intermediate.IndexCount, direct.Indices.Count());
		ASSERT_EQ(intermediate.Sections.size(), direct.Sections.Count());
		ASSERT_EQ(intermediate.Materials.size(), direct.Materials.Count());
		EXPECT_EQ(std::memcmp(intermediate.VertexBytes.data(), direct.Vertices.GetData(), intermediate.VertexBytes.size()), 0) << "vertex bytes";
		EXPECT_EQ(std::memcmp(intermediate.IndexBytes.data(), direct.Indices.GetData(), intermediate.IndexBytes.size()), 0) << "index bytes";
		std::vector<graphics::SMeshSection> sections(direct.Sections.Count());
		for (uint32 s = 0u; s < direct.Sections.Count(); ++s)
		{
			const graphics::SRenderSection& from = direct.Sections[s];
			const SModelSection& cached = intermediate.Sections[s];
			EXPECT_EQ(cached, (SModelSection { from.IndexOffset, from.IndexCount, from.VertexOffset, from.VertexCount, from.MaterialIndex })) << "section " << s;
			sections[s] = graphics::SMeshSection { from.IndexOffset, from.IndexCount, from.VertexOffset, from.VertexCount, from.MaterialIndex };
		}

		// The Mesh step's chunks are the kernel's output over the direct streams, line for line.
		SMeshDerived derived;
		ComputeMeshDerived(std::span<const graphics::SVertex>(direct.Vertices.GetData(), direct.Vertices.Count()),
			std::span<const uint32>(direct.Indices.GetData(), direct.Indices.Count()), sections, derived);
		SMeshContents expected;
		expected.Vertices = std::span<const uint8>(reinterpret_cast<const uint8*>(direct.Vertices.GetData()), static_cast<size_t>(direct.Vertices.Count()) * SVertexBytes);
		expected.Indices = std::span<const uint8>(reinterpret_cast<const uint8*>(direct.Indices.GetData()), static_cast<size_t>(direct.Indices.Count()) * 4u);
		expected.RtVertices = derived.RtVertices;
		expected.Sections = sections;
		expected.BoundsMin = derived.BoundsMin;
		expected.BoundsMax = derived.BoundsMax;
		const std::vector<std::vector<uint8>> values = ValuesOf(service, id);
		ASSERT_EQ(values.size(), 4u);
		SCookedMeshView view;
		FString error;
		ASSERT_TRUE(ReadCookedMesh(values[0], view, error)) << error.CStr();
		std::vector<graphics::SMeshSection> cookedSections(view.SectionCount);
		view.CopySections(cookedSections);
		SMeshContents cooked;
		cooked.Vertices = values[1];
		cooked.Indices = values[2];
		cooked.RtVertices = values[3];
		cooked.Sections = cookedSections;
		cooked.BoundsMin = { view.BoundsMin[0], view.BoundsMin[1], view.BoundsMin[2] };
		cooked.BoundsMax = { view.BoundsMax[0], view.BoundsMax[1], view.BoundsMax[2] };
		EXPECT_EQ(FormatMeshContentsLine(cooked), FormatMeshContentsLine(expected));
	}
}

TEST(GltfTranslateDirectTest, TwentyFourTranslationsOnEightThreadsGiveTheSerialIntermediates)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the Translate step is a dev tool";
#else
	FRT_TEST_MEMORY_POOL();
	struct SModel
	{
		FString MountPath;
		std::vector<uint8> Source;
		std::map<FString, std::vector<uint8>> Files;
		std::vector<FString> Records;
	};
	std::vector<SModel> models;
	const auto demo = [] (FStringView Relative)
	{
		return platform::ReadFileBytes(paths::GetEngineDir() / "Templates" / "Demo" / "Content" / Relative.ToPath()).value_or(std::vector<uint8>());
	};
	SModel& duck = models.emplace_back();
	duck.MountPath = "/Project/Models/Duck/Duck.gltf";
	duck.Source = demo("Models/Duck/Duck.gltf");
	duck.Files["/Project/Models/Duck/Duck0.bin"] = demo("Models/Duck/Duck0.bin");
	duck.Records = { FString("/Project/Models/Duck/DuckCM.png") };
	SModel& cube = models.emplace_back();
	cube.MountPath = "/Project/Models/Cube/Cube.gltf";
	cube.Source = demo("Models/Cube/Cube.gltf");
	cube.Files["/Project/Models/Cube/Cube.bin"] = demo("Models/Cube/Cube.bin");
	cube.Records = { FString("/Project/Models/Cube/Cube_BaseColor.png"), FString("/Project/Models/Cube/Cube_MetallicRoughness.png") };
	SModel& synthetic = models.emplace_back();
	synthetic.MountPath = "/Project/Synthetic/Model.gltf";
	SGltfDesc desc = MakeOutOfOrderDesc();
	desc.Meshes.push_back({ MakeGrid(64u, 0) });
	const FString json = WriteGltfJson(desc, synthetic.Files["/Project/Synthetic/buffer.bin"]);
	synthetic.Source = ToBytes(json.View());
	for (const SModel& model : models)
	{
		ASSERT_FALSE(model.Source.empty()) << model.MountPath.CStr();
	}

	const IAssetImporter* const importer = FindAssetImporter("Model.Gltf");
	ASSERT_NE(importer, nullptr);
	const auto translate = [&] (const SModel& Model, std::vector<uint8>& Out, FString& Problems)
	{
		CDirectContext context(Model.Source, Model.MountPath.View(), SAssetId { *SGuid::Parse("0123456789abcdef0123456789abcdef"), 0u });
		context.Files = Model.Files;
		context.Records = Model.Records;
		SBuildOutputs outputs;
		const EBuildResult result = importer->Translate(context, SResolvedSettings {}, outputs);
		Problems = context.DescribeDiagnostics();
		if (result != EBuildResult::Ok || outputs.Values.size() != 1u)
		{
			Problems.AppendFormat(" (result {})", static_cast<uint32>(result));
			return;
		}
		Out = std::move(outputs.Values[0].Bytes);
	};

	// One serial call each, then 24 at once on 8 threads.
	std::vector<std::vector<uint8>> serial(models.size());
	uint64 imports = GetModelImportsCount();
	for (size_t i = 0u; i < models.size(); ++i)
	{
		FString problems;
		translate(models[i], serial[i], problems);
		ASSERT_FALSE(serial[i].empty()) << models[i].MountPath.CStr() << ":" << problems.CStr();
	}
	EXPECT_EQ(GetModelImportsCount() - imports, models.size()) << "one counted import a call";

	constexpr uint32 calls = 24u;
	std::vector<std::vector<uint8>> parallel(calls);
	std::vector<FString> problems(calls);
	std::atomic<uint32> next { 0u };
	std::atomic<uint32> started { 0u };
	imports = GetModelImportsCount();
	std::vector<std::thread> threads;
	for (uint32 t = 0u; t < 8u; ++t)
	{
		threads.emplace_back([&]
		{
			// Start together (5 s at most), so the imports overlap.
			started.fetch_add(1u);
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (started.load() < 8u && std::chrono::steady_clock::now() < deadline)
			{
				std::this_thread::yield();
			}
			for (uint32 i = next.fetch_add(1u); i < calls; i = next.fetch_add(1u))
			{
				translate(models[i % models.size()], parallel[i], problems[i]);
			}
		});
	}
	for (std::thread& thread : threads)
	{
		thread.join();
	}
	EXPECT_EQ(GetModelImportsCount() - imports, calls);
	for (uint32 i = 0u; i < calls; ++i)
	{
		EXPECT_EQ(parallel[i], serial[i % models.size()]) << "call " << i << " (" << models[i % models.size()].MountPath.CStr() << "):" << problems[i].CStr();
	}
#endif
}

TEST(GltfTranslateDirectTest, EveryDemoGltfTranslatesSoNoneLeavesDemosCook)
{
	// Decision 62: from K9's merge Demo's cook translates every glTF, so one Translate refuses would fail the cook. All six
	// translate (Fox's skin is dropped by PreTransformVertices), each to an intermediate with Assimp's materials and its
	// default, read in place.
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the Translate step is a dev tool";
#else
	const IAssetImporter* const importer = FindAssetImporter("Model.Gltf");
	ASSERT_NE(importer, nullptr);
	const std::filesystem::path content = paths::GetEngineDir() / "Templates" / "Demo" / "Content";
	uint32 translated = 0u;
	for (const auto& entry : std::filesystem::recursive_directory_iterator(content))
	{
		if (!entry.is_regular_file() || entry.path().extension() != ".gltf")
		{
			continue;
		}
		const FString relative = FString::FromPath(std::filesystem::relative(entry.path(), content), EPathStyle::Generic);
		const FString mountPath = FString::Format("/Project/{}", relative);
		SCOPED_TRACE(mountPath.CStr());
		const std::vector<uint8> source = platform::ReadFileBytes(entry.path()).value_or(std::vector<uint8>());
		ASSERT_FALSE(source.empty());
		CDirectContext context(source, mountPath.View(), SAssetId { *SGuid::Parse("0123456789abcdef0123456789abcdef"), 0u });
		for (const auto& file : std::filesystem::directory_iterator(entry.path().parent_path()))
		{
			if (file.is_regular_file() && file.path().extension() == ".bin")
			{
				const FString name = FString::Format("{}/{}", GetMountPathParent(mountPath.View()), FString::FromPath(file.path().filename(), EPathStyle::Generic));
				context.Files[name] = platform::ReadFileBytes(file.path()).value_or(std::vector<uint8>());
			}
		}
		SBuildOutputs outputs;
		ASSERT_EQ(importer->Translate(context, SResolvedSettings {}, outputs), EBuildResult::Ok) << context.DescribeDiagnostics().CStr();
		ASSERT_EQ(outputs.Values.size(), 1u);
		const SIntermediate read = ReadIntermediate(std::move(outputs.Values[0].Bytes));
		const TGltfDataPtr document = ParseGltfJson(source);
		ASSERT_NE(document, nullptr);
		EXPECT_EQ(read.Value.Materials.size(), GltfAssimpMaterialOrder(*document).size() + 1u);
		EXPECT_GT(read.Value.VertexCount, 0u);
		++translated;
	}
	EXPECT_EQ(translated, 6u) << "Demo's six glTFs (Cube, Duck, Fox, Lantern, Skull, Sponza)";
#endif
}

TEST(GltfTranslateDirectTest, AnEmbeddedImageGivesItsSlotNoTextureAndOneWarning)
{
	// Decision 14: embedded images are built from M9c; until then a slot naming one has no texture (as today's runtime, which
	// could not open "*<n>"), and Translate says so once per image of the model, with no code.
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the Translate step is a dev tool";
#else
	SGltfDesc desc;
	desc.Materials.resize(1u);
	desc.Materials[0].Name = "Embedded";
	desc.Materials[0].BaseColorUri = "data:image/png;base64,iVBORw0KGgo=";
	desc.Meshes.push_back({ MakeQuad(0.0f, 1.0f, 0) });
	std::vector<uint8> buffer;
	const FString json = WriteGltfJson(desc, buffer);
	const std::vector<uint8> source = ToBytes(json.View());
	CDirectContext context(source, "/Project/Вбудоване/Model.gltf", SAssetId { *SGuid::Parse("0123456789abcdef0123456789abcdef"), 0u });
	context.Files["/Project/Вбудоване/buffer.bin"] = buffer;
	SBuildOutputs outputs;
	ASSERT_EQ(FindAssetImporter("Model.Gltf")->Translate(context, SResolvedSettings {}, outputs), EBuildResult::Ok) << context.DescribeDiagnostics().CStr();
	ASSERT_EQ(outputs.Values.size(), 1u);
	const SIntermediate read = ReadIntermediate(std::move(outputs.Values[0].Bytes));
	ASSERT_EQ(read.Value.Materials.size(), 2u);
	EXPECT_TRUE(read.Value.Materials[0].SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::BaseColor)].IsEmpty());
	ASSERT_EQ(context.Diagnostics.size(), 1u) << context.DescribeDiagnostics().CStr();
	EXPECT_EQ(context.Diagnostics[0].Severity, ESeverity::Warning);
	EXPECT_EQ(context.Diagnostics[0].Code, 0u);
	EXPECT_TRUE(context.Diagnostics[0].Message.View().Contains("embedded image '*0'")) << context.Diagnostics[0].Message.CStr();
	for (const auto& [kind, name] : context.Inputs)
	{
		EXPECT_NE(kind, FString("Path")) << "an embedded image is probed nowhere: " << name.CStr();
	}
#endif
}

TEST(GltfTranslateDirectTest, TranslateResolvesEveryUriToTheMountPathAnalyzeResolvesItTo)
{
	// Translate's output depends on the relative-path rule - the file each buffer is read from, the mount path each slot's
	// texture is probed at and stored as - so Translate keeps its own copy of it in a source of its row (GltfImporter.cpp's
	// ResolveTranslateUri), while Analyze resolves the same URIs through ImporterUtils.h's ResolveRelativeReference. One image
	// URI per case the rule decides, each the base colour of a material of its own drawn by a mesh of its own (so Assimp
	// imports them in this order), and a buffer URI that climbs and comes back: the two must agree on every one.
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the Translate step is a dev tool";
#else
	struct SCase
	{
		const char* Uri;              // as the JSON writes it (a backslash escaped)
		const char* AsWrittenProbe;   // the as-written form's mount path, probed first, when only the decoded one resolves
	};
	const SCase cases[] = {
		{ "a.png", nullptr },
		{ "Під тека/b.png", nullptr },
		{ "./c.png", nullptr },
		{ "sub/../d.png", nullptr },
		{ "sub\\\\e.png", nullptr },     // JSON "sub\\e.png": a backslash separates
		{ "sub//f.png", nullptr },
		{ "sub/./g.png", nullptr },
		{ "../h.png", nullptr },
		{ "..\\\\i.png", nullptr },
		{ "../../j.png", nullptr },      // above /Project: refused
		{ "/Project/k.png", nullptr },   // absolute: refused
		{ "\\\\l.png", nullptr },        // absolute: refused
		{ "C:/m.png", nullptr },         // a drive: refused
		{ "file:n.png", nullptr },       // a scheme: refused
		{ "%2E%2E/o.png", "/Project/Шлях 路径/%2E%2E/o.png" },
	};
	constexpr size_t caseCount = std::size(cases);
	SGltfDesc desc;
	desc.BufferUri = "sub/../buffer.bin";
	for (size_t i = 0u; i < caseCount; ++i)
	{
		SGltfMaterialDesc& material = desc.Materials.emplace_back();
		material.Name = FString::Format("M{}", i);
		material.BaseColorUri = cases[i].Uri;
		desc.Meshes.push_back({ MakeQuad(2.0f * static_cast<float>(i), 1.0f, static_cast<int32>(i)) });
	}
	std::vector<uint8> buffer;
	const FString json = WriteGltfJson(desc, buffer);
	constexpr FStringLiteral relative = "Шлях 路径/Модель.gltf";
	const test::importers::CImporterTree tree("TranslatePaths");
	tree.Write(relative, json.View());
	tree.WriteBinary("Шлях 路径/buffer.bin", buffer);

	// Analyze: each image's edge target, or a warning at its field and no edge.
	const SAnalyzeResult analysis = tree.Analyze(relative);
	ASSERT_EQ(analysis.Status, EImportStatus::Analyzed) << test::importers::DescribeDiagnostics(analysis).CStr();
	std::vector<std::optional<FString>> linked(caseCount);
	size_t refused = 0u;
	for (size_t i = 0u; i < caseCount; ++i)
	{
		const FString fieldPath = FString::Format("images.{}.uri", i);
		for (const SEdgeDecl& edge : analysis.Edges)
		{
			if (edge.FieldPath == fieldPath)
			{
				linked[i] = edge.TargetPath;
			}
		}
		const bool bWarned = std::any_of(analysis.Diagnostics.begin(), analysis.Diagnostics.end(),
			[&] (const SDiagnostic& Diagnostic) { return Diagnostic.FieldPath == fieldPath; });
		EXPECT_NE(linked[i].has_value(), bWarned) << cases[i].Uri;
		refused += linked[i].has_value() ? 0u : 1u;
	}
	EXPECT_EQ(refused, 5u) << "the climb above the mount, the two absolute paths, the drive and the scheme";
	EXPECT_EQ(linked[3].value_or(FString()), FString("/Project/Шлях 路径/d.png"));
	EXPECT_EQ(linked[4].value_or(FString()), FString("/Project/Шлях 路径/sub/e.png"));
	EXPECT_EQ(linked[8].value_or(FString()), FString("/Project/i.png"));
	EXPECT_EQ(linked[14].value_or(FString()), FString("/Project/o.png"));
	ASSERT_EQ(analysis.Companions, std::vector<FString> { FString("/Project/Шлях 路径/buffer.bin") });

	// Translate over the same bytes: the buffer only at Analyze's companion, a texture record at each mount path Analyze linked.
	const std::vector<uint8> source = ToBytes(json.View());
	const FString modelPath = test::importers::CImporterTree::MountPath(relative);
	CDirectContext context(source, modelPath.View(), SAssetId { *SGuid::Parse("0123456789abcdef0123456789abcdef"), 0u });
	context.Files[analysis.Companions[0]] = buffer;
	std::vector<FString> expectedProbes;
	for (size_t i = 0u; i < caseCount; ++i)
	{
		if (linked[i])
		{
			context.Records.push_back(*linked[i]);
			if (cases[i].AsWrittenProbe != nullptr)
			{
				expectedProbes.emplace_back(cases[i].AsWrittenProbe);
			}
			expectedProbes.push_back(*linked[i]);
		}
	}
	SBuildOutputs outputs;
	ASSERT_EQ(FindAssetImporter("Model.Gltf")->Translate(context, SResolvedSettings {}, outputs), EBuildResult::Ok) << context.DescribeDiagnostics().CStr();
	ASSERT_EQ(outputs.Values.size(), 1u);
	std::vector<FString> files;
	std::vector<FString> probes;
	for (const auto& [kind, name] : context.Inputs)
	{
		(kind == FString("File") ? files : probes).push_back(name);
	}
	EXPECT_EQ(files, analysis.Companions) << "the buffer is read where Analyze names it, and nothing else";
	EXPECT_EQ(probes, expectedProbes) << "each slot probed at Analyze's mount path, and nothing for a URI Analyze refuses";
	const SIntermediate read = ReadIntermediate(std::move(outputs.Values[0].Bytes));
	ASSERT_EQ(read.Value.Materials.size(), caseCount + 1u);
	for (size_t i = 0u; i < caseCount; ++i)
	{
		const SModelMaterial& material = read.Value.Materials[i];
		EXPECT_EQ(material.Label, FString::Format("material:M{}", i));
		EXPECT_EQ(material.SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::BaseColor)], linked[i].value_or(FString())) << cases[i].Uri;
	}
#endif
}
