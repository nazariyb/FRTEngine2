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
// - Translate's streams and sections are the direct import's for Duck and Cube (cached vs direct, §17 R3), and the
//   Mesh step's chunks are its kernel output;
// - Duck, Cube and a synthetic glTF translated by 24 calls on 8 threads at once give intermediates byte-identical to one
//   serial call each, each call one counted import (decision 18: one Assimp::Importer per call, no logger);
// - every Demo glTF translates (decision 62: Fox and Lantern included), so none fails Demo's cook;
// - M9c (decisions 26, 45-47; piece G; TranslateGltf, shared with Model.Blender): an embedded image in a slot (a `data:`
//   URI, a buffer view) names the model's own `image:<label>` entry - the model's mount path and the label in FRMI v2 -,
//   probes nothing and warns nothing, and the step writes the image's bytes as the value `Image:<label>` under
//   TranslatedImage.h's header in its first use's colour space (base colour Srgb, normal Normal); a .glb's two images give
//   two values; an image used in two spaces is one warning and builds in its first use's; an embedded image no built
//   material uses (none, or only a NoBuild one) writes no value, and the cook of such a .glb passes; one that is no PNG or
//   JPEG (by its media type) writes none either and warns once, its slots empty as before M9c; each value holds its
//   own image's bytes when Assimp's retrieval order (its material order, a used extension's textures after the core ones)
//   is not the document's; a slot resolver can answer an external image with a mount path (its main asset) or with its
//   bytes (an embedded image: Model.Blender's written images); Demo's six intermediates are v2 with every slot label empty
//   and no image value (critic edit 56; checked where every Demo glTF translates);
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
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#include "Assets/Builders/LegacyModelImportForTest.h"
#include "Assets/Builders/ModelBuildTestSupport.h"
#include "Assets/DccFixtures.h"
#include "Assets/Importers/ImporterTestUtils.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Cook/Cooker.h"
#include "Assets/Pipeline/Builders/MaterialBuilder.h"
#include "Assets/Pipeline/Builders/MeshBuilder.h"
#include "Assets/Pipeline/Builders/ModelIntermediate.h"
#include "Assets/Pipeline/GltfParse.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Pipeline/Importers/AssimpRecordingIo.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Pipeline/Importers/GltfTranslate.h"
#include "Assets/Pipeline/Builders/TranslatedImage.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Types/CookedContainer.h"
#include "Assets/Types/MeshContentsLine.h"
#include "Assets/Types/MeshDerived.h"
#include "Assets/Types/MeshTypes.h"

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
	virtual std::optional<std::span<const uint8>> ReadRoot () override { return std::span<const uint8>(Root); }

	virtual std::optional<std::vector<uint8>> Read (FStringView Name) override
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
	const auto input = std::find_if(
		Entry.Inputs.begin(), Entry.Inputs.end(),
		[&] (const SDdcInput& I) { return I.Kind == Kind && I.Name == Name; });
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
		if (section.MaterialIndex < Intermediate.Materials.size()
			&& Intermediate.Materials[section.MaterialIndex].Label == Label)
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

// ---------------- glTFs with embedded images (M9c decisions 45-47) ----------------


// An image of a synthetic glTF: its bytes and how the glTF holds them.
struct SImageSpec
{
	enum class EForm : uint8
	{
		DataUri,      // a base64 `data:` URI
		BufferView,   // a buffer view of the glTF's buffer, with its mimeType
		File,         // an external file: Uri
	};

	FString Name;   // empty: unnamed
	EForm Form = EForm::DataUri;
	std::vector<uint8> Bytes;                  // DataUri, BufferView
	FString Uri;                               // File
	FString MimeType = FString("image/png");   // DataUri, BufferView
};


// A material: per texture slot (EModelMaterialSlot order) the image its texture reads (-1: none), and a clearcoat texture's
// (KHR_materials_clearcoat, which Assimp reads before the next material's textures).
struct SMaterialSpec
{
	FString Name;
	int32 Slots[ModelMaterialSlotCount] = { -1, -1, -1, -1, -1 };
	int32 Clearcoat = -1;
};


// One texture per image (texture i's source is image i); mesh m is a quad drawn with material Drawn[m] (a material no mesh
// draws Assimp never imports: NoBuild).
struct SEmbeddedGltfSpec
{
	std::vector<SImageSpec> Images;
	std::vector<SMaterialSpec> Materials;
	std::vector<int32> Drawn;
};


FString Base64 (std::span<const uint8> Bytes)
{
	static constexpr char Alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	FString text;
	for (size_t i = 0u; i < Bytes.size(); i += 3u)
	{
		const uint32 b0 = Bytes[i];
		const uint32 b1 = i + 1u < Bytes.size() ? Bytes[i + 1u] : 0u;
		const uint32 b2 = i + 2u < Bytes.size() ? Bytes[i + 2u] : 0u;
		const uint32 triple = (b0 << 16u) | (b1 << 8u) | b2;
		text += Alphabet[(triple >> 18u) & 63u];
		text += Alphabet[(triple >> 12u) & 63u];
		text += i + 1u < Bytes.size() ? Alphabet[(triple >> 6u) & 63u] : '=';
		text += i + 2u < Bytes.size() ? Alphabet[triple & 63u] : '=';
	}
	return text;
}

// A small PNG of one colour (DccFixtures' writer), so every image's bytes differ.
std::vector<uint8> MakeColourPng (uint8 R, uint8 G, uint8 B)
{
	std::vector<uint8> texels;
	for (uint32 i = 0u; i < 4u * 4u; ++i)
	{
		texels.insert(texels.end(), { R, G, B, 255u });
	}
	return test::MakePng(4u, 4u, texels);
}

void AppendLe32 (std::vector<uint8>& Out, uint32 Value)
{
	for (uint32 i = 0u; i < 4u; ++i)
	{
		Out.push_back(static_cast<uint8>(Value >> (8u * i)));
	}
}

/**
 * Spec as a glTF: its JSON, and its buffer's bytes into OutBuffer (the quads' attributes and indices, then each BufferView
 * image's bytes). With bGlb the result is a binary glTF whose BIN chunk is the buffer (OutBuffer then holds it too), else
 * the buffer is "buffer.bin" beside it.
 */
std::vector<uint8> WriteEmbeddedGltf (const SEmbeddedGltfSpec& Spec, bool bGlb, std::vector<uint8>& OutBuffer)
{
	SGltfDesc geometry;
	for (size_t m = 0u; m < Spec.Drawn.size(); ++m)
	{
		geometry.Meshes.push_back({ MakeQuad(2.0f * static_cast<float>(m), 1.0f, Spec.Drawn[m]) });
	}
	// The geometry through the shared writer (its buffer views and accessors), then its JSON taken apart at the members this
	// writer replaces: everything up to "materials" stays, and the buffer views gain the images'.
	const FString base = WriteGltfJson(geometry, OutBuffer);
	const FStringView text = base.View();
	const FStringView head = text.Left(text.Find(",\"buffers\":"));
	const uint32 viewsAt = text.Find("\"bufferViews\":[") + 15u;
	const uint32 viewsEnd = text.Find("],\"accessors\":");
	FString views(text.Mid(viewsAt, viewsEnd - viewsAt));
	const FStringView accessors = text.Mid(viewsEnd + 2u, text.Len() - (viewsEnd + 2u) - 2u);   // "\"accessors\":[...]"
	uint32 viewCount = static_cast<uint32>(std::count(views.View().begin(), views.View().end(), '{'));

	FString images;
	for (size_t i = 0u; i < Spec.Images.size(); ++i)
	{
		const SImageSpec& image = Spec.Images[i];
		images += i > 0u ? ",{" : "{";
		if (!image.Name.IsEmpty())
		{
			images.AppendFormat("\"name\":\"{}\",", image.Name);
		}
		switch (image.Form)
		{
			case SImageSpec::EForm::DataUri:
				images.AppendFormat("\"uri\":\"data:{};base64,{}\"}}", image.MimeType, Base64(image.Bytes));
				break;
			case SImageSpec::EForm::BufferView:
			{
				while (OutBuffer.size() % 4u != 0u)
				{
					OutBuffer.push_back(0u);
				}
				views.AppendFormat(
					",{{\"buffer\":0,\"byteOffset\":{},\"byteLength\":{}}}", OutBuffer.size(), image.Bytes.size());
				OutBuffer.insert(OutBuffer.end(), image.Bytes.begin(), image.Bytes.end());
				images.AppendFormat("\"bufferView\":{},\"mimeType\":\"{}\"}}", viewCount++, image.MimeType);
				break;
			}
			case SImageSpec::EForm::File: images.AppendFormat("\"uri\":\"{}\"}}", image.Uri); break;
		}
	}
	FString textures;
	for (size_t i = 0u; i < Spec.Images.size(); ++i)
	{
		textures.AppendFormat("{}{{\"source\":{}}}", i > 0u ? "," : "", i);
	}
	FString materials;
	bool bClearcoat = false;
	for (size_t m = 0u; m < Spec.Materials.size(); ++m)
	{
		const SMaterialSpec& material = Spec.Materials[m];
		const auto slot = [&] (EModelMaterialSlot Slot) { return material.Slots[static_cast<uint32>(Slot)]; };
		materials += m > 0u ? ",{" : "{";
		materials.AppendFormat("\"name\":\"{}\",\"pbrMetallicRoughness\":{{\"metallicFactor\":0", material.Name);
		if (slot(EModelMaterialSlot::BaseColor) >= 0)
		{
			materials.AppendFormat(",\"baseColorTexture\":{{\"index\":{}}}", slot(EModelMaterialSlot::BaseColor));
		}
		if (slot(EModelMaterialSlot::MetallicRoughness) >= 0)
		{
			materials.AppendFormat(
				",\"metallicRoughnessTexture\":{{\"index\":{}}}", slot(EModelMaterialSlot::MetallicRoughness));
		}
		materials += '}';
		if (slot(EModelMaterialSlot::Normal) >= 0)
		{
			materials.AppendFormat(",\"normalTexture\":{{\"index\":{}}}", slot(EModelMaterialSlot::Normal));
		}
		if (slot(EModelMaterialSlot::Occlusion) >= 0)
		{
			materials.AppendFormat(",\"occlusionTexture\":{{\"index\":{}}}", slot(EModelMaterialSlot::Occlusion));
		}
		if (slot(EModelMaterialSlot::Emissive) >= 0)
		{
			materials.AppendFormat(
				",\"emissiveTexture\":{{\"index\":{}}},\"emissiveFactor\":[1,1,1]", slot(EModelMaterialSlot::Emissive));
		}
		if (material.Clearcoat >= 0)
		{
			materials.AppendFormat(
				",\"extensions\":{{\"KHR_materials_clearcoat\":{{\"clearcoatFactor\":1,\"clearcoatTexture\":{{\"index\":{}}}}}}}",
				material.Clearcoat);
			bClearcoat = true;
		}
		materials += '}';
	}

	FString json(head);
	if (bClearcoat)
	{
		json += ",\"extensionsUsed\":[\"KHR_materials_clearcoat\"]";
	}
	if (!Spec.Materials.empty())
	{
		json.AppendFormat(",\"materials\":[{}]", materials);
	}
	if (!Spec.Images.empty())
	{
		json.AppendFormat(",\"textures\":[{}],\"images\":[{}]", textures, images);
	}
	while (OutBuffer.size() % 4u != 0u)
	{
		OutBuffer.push_back(0u);
	}
	if (bGlb)
	{
		json.AppendFormat(
			",\"buffers\":[{{\"byteLength\":{}}}],\"bufferViews\":[{}],{}}}", OutBuffer.size(), views, accessors);
	}
	else
	{
		json.AppendFormat(
			",\"buffers\":[{{\"uri\":\"buffer.bin\",\"byteLength\":{}}}],\"bufferViews\":[{}],{}}}\n", OutBuffer.size(),
			views, accessors);
	}
	std::vector<uint8> bytes = ToBytes(json.View());
	if (!bGlb)
	{
		return bytes;
	}
	while (bytes.size() % 4u != 0u)
	{
		bytes.push_back(' ');
	}
	std::vector<uint8> glb;
	AppendLe32(glb, GlbMagic);
	AppendLe32(glb, 2u);
	AppendLe32(glb, static_cast<uint32>(GlbHeaderBytes + 2u * GlbChunkHeaderBytes + bytes.size() + OutBuffer.size()));
	AppendLe32(glb, static_cast<uint32>(bytes.size()));
	AppendLe32(glb, GlbJsonChunkType);
	glb.insert(glb.end(), bytes.begin(), bytes.end());
	AppendLe32(glb, static_cast<uint32>(OutBuffer.size()));
	AppendLe32(glb, GlbBinChunkType);
	glb.insert(glb.end(), OutBuffer.begin(), OutBuffer.end());
	return glb;
}

// One value of a step's outputs by name; null when there is none.
const SBuildOutputValue* FindValue (const SBuildOutputs& Outputs, FStringView Name)
{
	return Outputs.Find(Name);
}

std::vector<FString> ValueNames (const SBuildOutputs& Outputs)
{
	std::vector<FString> names;
	for (const SBuildOutputValue& value : Outputs.Values)
	{
		names.push_back(value.Name);
	}
	return names;
}

// Model.Gltf's Translate over Source (a .gltf with Files beside it, or a .glb) at MountPath, directly.
EBuildResult TranslateDirect (CDirectContext& Context, SBuildOutputs& Out)
{
	return FindAssetImporter("Model.Gltf")->Translate(Context, SResolvedSettings {}, Out);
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
		EXPECT_EQ(
			Build(Service, IdOf(FString::Format("{}#{}", ModelPath, FlatMeshLabel).View()), &failure),
			EEnsureResult::Ready)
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
	const std::vector<uint8> source =
		platform::ReadFileBytes(ContentPath("Качка 鸭/Duck.gltf")).value_or(std::vector<uint8>());
	EXPECT_EQ(entry->Source.Hash, hash::HashContent(source));
	EXPECT_EQ(entry->Source.Size, source.size());
	// Assimp opened one other file, the buffer, through the recording I/O: one File input, its content.
	const std::vector<uint8> buffer =
		platform::ReadFileBytes(ContentPath("Качка 鸭/Duck0.bin")).value_or(std::vector<uint8>());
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
		EXPECT_TRUE(input.Kind == FStringView("File") || input.Kind == FStringView("Path"))
			<< input.Kind.CStr() << " " << input.Name.CStr();
	}

	const SIntermediate read = ReadIntermediate(IntermediateOf(DuckPath));
	const SModelIntermediate& intermediate = read.Value;
	EXPECT_EQ(Labels(intermediate), (std::vector<FString> { "material:blinn3-fx", "material:#default" }));
	ASSERT_EQ(intermediate.Materials.size(), 2u);
	EXPECT_EQ(intermediate.Materials[0].GltfIndex, 0u);
	EXPECT_EQ(intermediate.Materials[1].GltfIndex, NoGltfMaterial);
	EXPECT_EQ(
		intermediate.Materials[0].SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::BaseColor)],
		FString("/Project/Качка 鸭/DuckCM.png"));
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
	EXPECT_EQ(
		intermediate.Materials[0].SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::BaseColor)],
		FString("/Project/Цегла/Brick Wall.png"));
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
	WriteMeta(
		"Куб/Cube.gltf", "5d0c6f1e2a3b4c7d8e9f0a1b2c3d4e5f", "SettingsVersion: 1\nSettings:\n  Hierarchy: Preserve\n");
	StartRegistry();
	CBuildService& service = MakeService();
	FString failure;
	EXPECT_EQ(
		Build(service, IdOf(FString::Format("{}#{}", CubePath, FlatMeshLabel).View()), &failure),
		EEnsureResult::Failed);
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
	ASSERT_TRUE(ImportGltfScene(io.GetIoSystem(), "Mem/Model.gltf", SModelSettingsEcho {}, scene, error))
		<< error.CStr();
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
		const std::optional<SRecordId> record =
			Registry->Live().FindByPath(FString::Format("{}#{}", model, label).View());
		ASSERT_TRUE(record.has_value() && Registry->Live().GetRecord(*record, data)) << FString(label).CStr();
		const bool bDescribed = std::any_of(
			intermediate.Materials.begin(), intermediate.Materials.end(),
			[&] (const SModelMaterial& Material) { return Material.Label.View() == label; });
		EXPECT_EQ(HasAnyFlags(data.Flags, ERecordFlags::NoBuild), !bDescribed) << FString(label).CStr();
	}
	FString failure;
	EXPECT_EQ(Build(service, IdOf("/Project/Порядок/Model.gltf#material:B"), &failure), EEnsureResult::Failed);
	EXPECT_TRUE(failure.View().Contains("names no build for it")) << failure.CStr();
	EXPECT_FALSE(failure.View().Contains("BUILD001")) << failure.CStr();
	EXPECT_EQ(Build(service, IdOf("/Project/Порядок/Model.gltf#material:C"), &failure), EEnsureResult::Ready)
		<< failure.CStr();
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
	with.Tangents = {
		0.0f, 1.0f, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f, -1.0f
	};
	SGltfPrimitive without = MakeQuad(2.0f, 1.0f, 1);
	without.Uvs = { 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f };
	desc.Meshes.push_back({ with });
	desc.Meshes.push_back({ without });
	desc.BufferUri = "Generate.bin";
	WriteGltf("Дотичні/Generate.gltf", desc);
	desc.BufferUri = "Import.bin";
	WriteGltf("Дотичні/Import.gltf", desc);
	WriteMeta(
		"Дотичні/Import.gltf", "6e1d7f2a3b4c4d8e9f0a1b2c3d4e5f60",
		"SettingsVersion: 1\nSettings:\n  Tangents: Import\n");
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
			const bool bDefaultFrame = Bits(vertex.Tangent.x) == Bits(1.0f) && Bits(vertex.Tangent.y) == Bits(0.0f)
				&& Bits(vertex.Tangent.z) == Bits(0.0f) && Bits(vertex.Bitangent.x) == Bits(0.0f)
				&& Bits(vertex.Bitangent.y) == Bits(0.0f) && Bits(vertex.Bitangent.z) == Bits(1.0f);
			EXPECT_EQ(bDefaultFrame, bImport)
				<< "vertex " << v << ": Import leaves the kernel's default frame, Generate computes one";
		}
	}
}

TEST_F(GltfTranslateTest, ScaleFactorScalesPositionsBoundsAndAreasButNotNormals)
{
	CopyDuck("Одиниця");
	CopyDuck("Сота");
	WriteMeta(
		"Сота/Duck.gltf", "7f2e8a3b4c5d4e9f8a1b2c3d4e5f6071", "SettingsVersion: 1\nSettings:\n  ScaleFactor: 0.01\n");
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

TEST_F(GltfTranslateTest, TranslateGivesTheDirectImportsStreamsForDuckAndCube)
{
	FRT_TEST_MEMORY_POOL();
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

		const std::filesystem::path file = ContentPath(FStringView(model).RightChop(9u));
		CGltfScene scene;
		FString importError;
		ASSERT_TRUE(ImportModelScene(file, scene, importError)) << importError.CStr();
		SModelStreams direct;
		ASSERT_TRUE(ConvertModel(*scene.Get(), SModelConvertOptions {}, direct, importError)) << importError.CStr();
		ASSERT_EQ(intermediate.VertexCount, direct.Vertices.size());
		ASSERT_EQ(intermediate.IndexCount, direct.Indices.size());
		ASSERT_EQ(intermediate.Sections.size(), direct.Sections.size());
		ASSERT_EQ(intermediate.Materials.size(), scene.Get()->mNumMaterials);
		EXPECT_EQ(
			std::memcmp(intermediate.VertexBytes.data(), direct.Vertices.data(), intermediate.VertexBytes.size()), 0)
			<< "vertex bytes";
		EXPECT_EQ(std::memcmp(intermediate.IndexBytes.data(), direct.Indices.data(), intermediate.IndexBytes.size()), 0)
			<< "index bytes";
		std::vector<graphics::SMeshSection> sections(direct.Sections.size());
		for (size_t s = 0u; s < direct.Sections.size(); ++s)
		{
			const SModelSection& from = direct.Sections[s];
			EXPECT_EQ(intermediate.Sections[s], from) << "section " << s;
			sections[s] = graphics::SMeshSection {
				from.IndexOffset, from.IndexCount, from.VertexOffset, from.VertexCount, from.MaterialIndex
			};
		}

		// The Mesh step's chunks are the kernel's output over the direct streams, line for line.
		SMeshDerived derived;
		ComputeMeshDerived(direct.Vertices, direct.Indices, sections, derived);
		SMeshContents expected;
		expected.Vertices = std::span<const uint8>(
			reinterpret_cast<const uint8*>(direct.Vertices.data()), direct.Vertices.size() * SVertexBytes);
		expected.Indices = std::span<const uint8>(
			reinterpret_cast<const uint8*>(direct.Indices.data()), direct.Indices.size() * sizeof(uint32));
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
		return platform::ReadFileBytes(paths::GetEngineDir() / "Templates" / "Demo" / "Content" / Relative.ToPath())
			.value_or(std::vector<uint8>());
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
	cube.Records = {
		FString("/Project/Models/Cube/Cube_BaseColor.png"), FString("/Project/Models/Cube/Cube_MetallicRoughness.png")
	};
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
		CDirectContext context(
			Model.Source, Model.MountPath.View(), SAssetId { *SGuid::Parse("0123456789abcdef0123456789abcdef"), 0u });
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
		EXPECT_EQ(parallel[i], serial[i % models.size()])
			<< "call " << i << " (" << models[i % models.size()].MountPath.CStr() << "):" << problems[i].CStr();
	}
#endif
}

TEST(GltfTranslateDirectTest, EveryDemoGltfTranslatesSoNoneLeavesDemosCook)
{
	// Decision 62: from K9's merge Demo's cook translates every glTF, so one Translate refuses would fail the cook. All six
	// translate (Fox's skin is dropped by PreTransformVertices), each to an intermediate with Assimp's materials and its
	// default, read in place. M9c decision 47 (critic edit 56): Demo embeds no image, so each intermediate is FRMI v2 - v1's
	// but for the version word and one empty label after each slot's mount path - every label decodes empty, and the step
	// writes no image value (every file under the model's folder a record, so the slots' probes answer).
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the Translate step is a dev tool";
#else
	const IAssetImporter* const importer = FindAssetImporter("Model.Gltf");
	ASSERT_NE(importer, nullptr);
	const std::filesystem::path content = paths::GetEngineDir() / "Templates" / "Demo" / "Content";
	uint32 translated = 0u;
	uint32 slots = 0u;
	for (const auto& entry : std::filesystem::recursive_directory_iterator(content))
	{
		if (!entry.is_regular_file() || entry.path().extension() != ".gltf")
		{
			continue;
		}
		const FString relative =
			FString::FromPath(std::filesystem::relative(entry.path(), content), EPathStyle::Generic);
		const FString mountPath = FString::Format("/Project/{}", relative);
		SCOPED_TRACE(mountPath.CStr());
		const std::vector<uint8> source = platform::ReadFileBytes(entry.path()).value_or(std::vector<uint8>());
		ASSERT_FALSE(source.empty());
		CDirectContext context(
			source, mountPath.View(), SAssetId { *SGuid::Parse("0123456789abcdef0123456789abcdef"), 0u });
		for (const auto& file : std::filesystem::recursive_directory_iterator(entry.path().parent_path()))
		{
			if (!file.is_regular_file())
			{
				continue;
			}
			const FString name = FString::Format(
				"{}/{}", GetMountPathParent(mountPath.View()),
				FString::FromPath(
					std::filesystem::relative(file.path(), entry.path().parent_path()), EPathStyle::Generic));
			if (file.path().extension() == ".bin")
			{
				context.Files[name] = platform::ReadFileBytes(file.path()).value_or(std::vector<uint8>());
			}
			context.Records.push_back(name);
		}
		SBuildOutputs outputs;
		ASSERT_EQ(importer->Translate(context, SResolvedSettings {}, outputs), EBuildResult::Ok)
			<< context.DescribeDiagnostics().CStr();
		ASSERT_EQ(ValueNames(outputs), std::vector<FString> { FString(ModelIntermediateValue) }) << "no image value";
		EXPECT_EQ(ReadCookedLe(outputs.Values[0].Bytes, 4u, 4u), 2u) << "FRMI v2";
		const SIntermediate read = ReadIntermediate(std::move(outputs.Values[0].Bytes));
		const TGltfDataPtr document = ParseGltfJson(source);
		ASSERT_NE(document, nullptr);
		EXPECT_EQ(read.Value.Materials.size(), GltfAssimpMaterialOrder(*document).size() + 1u);
		EXPECT_GT(read.Value.VertexCount, 0u);
		for (const SModelMaterial& material : read.Value.Materials)
		{
			for (uint32 slot = 0u; slot < ModelMaterialSlotCount; ++slot)
			{
				EXPECT_TRUE(material.SlotLabels[slot].IsEmpty()) << material.Label.CStr() << " slot " << slot;
				slots += material.SlotMountPaths[slot].IsEmpty() ? 0u : 1u;
			}
		}
		++translated;
	}
	EXPECT_EQ(translated, 6u) << "Demo's six glTFs (Cube, Duck, Fox, Lantern, Skull, Sponza)";
	EXPECT_GT(slots, 0u) << "Demo's materials name their textures";
	std::printf("[frmi] Demo: %u slots name a texture, every label empty\n", slots);
#endif
}

TEST(GltfTranslateDirectTest, AnEmbeddedImageGivesItsSlotTheModelsImageEntryAndItsValueWithNoWarning)
{
	// M9c decisions 46, 47 (the M9a case AnEmbeddedImageGivesItsSlotNoTextureAndOneWarning inverted): a slot naming an embedded
	// image (a `data:` URI, Assimp's "*0") names the model's own `image:#0` entry - the model's mount path and the label, no
	// probe - and the step writes the image's bytes as the value `Image:#0`, in its first use's space (base colour: Srgb).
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
	constexpr FStringLiteral modelPath = "/Project/Вбудоване/Model.gltf";
	CDirectContext context(source, modelPath, SAssetId { *SGuid::Parse("0123456789abcdef0123456789abcdef"), 0u });
	context.Files["/Project/Вбудоване/buffer.bin"] = buffer;
	SBuildOutputs outputs;
	ASSERT_EQ(TranslateDirect(context, outputs), EBuildResult::Ok) << context.DescribeDiagnostics().CStr();
	EXPECT_TRUE(context.Diagnostics.empty()) << context.DescribeDiagnostics().CStr();
	EXPECT_EQ(ValueNames(outputs), (std::vector<FString> { FString(ModelIntermediateValue), FString("Image:#0") }));
	const SIntermediate read = ReadIntermediate(FindValue(outputs, ModelIntermediateValue)->Bytes);
	ASSERT_EQ(read.Value.Materials.size(), 2u);
	constexpr uint32 baseColor = static_cast<uint32>(EModelMaterialSlot::BaseColor);
	EXPECT_EQ(read.Value.Materials[0].SlotMountPaths[baseColor], FString(modelPath));
	EXPECT_EQ(read.Value.Materials[0].SlotLabels[baseColor], FString("image:#0"));
	const SBuildOutputValue* const image = FindValue(outputs, "Image:#0");
	ASSERT_NE(image, nullptr);
	const std::optional<STranslatedImage> translated = ReadTranslatedImage(image->Bytes);
	ASSERT_TRUE(translated.has_value());
	EXPECT_EQ(translated->Space, ETranslatedImageSpace::Srgb);
	const std::vector<uint8> signature = { 0x89u, 'P', 'N', 'G', '\r', '\n', 0x1Au, '\n' };   // "iVBORw0KGgo=" decoded
	EXPECT_EQ(std::vector<uint8>(translated->Image.begin(), translated->Image.end()), signature);
	for (const auto& [kind, name] : context.Inputs)
	{
		EXPECT_NE(kind, FString("Path")) << "an embedded image is probed nowhere: " << name.CStr();
	}
#endif
}

TEST(GltfTranslateDirectTest, AGlbWithTwoEmbeddedImagesGivesTwoValuesInTheirSlotsSpaces)
{
	// Decision 46: a .glb whose base colour and normal textures are two buffer-view images gives two `Image:<label>` values,
	// each the image's bytes as stored under the header of its slot's space (Srgb, Normal), and each slot names the model's
	// entry of its image; an image no material uses writes no value.
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the Translate step is a dev tool";
#else
	SEmbeddedGltfSpec spec;
	spec.Images = {
		{ "Albedo", SImageSpec::EForm::BufferView, MakeColourPng(200u, 10u, 10u) },
		{ "Unused", SImageSpec::EForm::BufferView, MakeColourPng(10u, 200u, 10u) },
		{ "Normal", SImageSpec::EForm::BufferView, MakeColourPng(128u, 128u, 255u) }
	};
	SMaterialSpec& material = spec.Materials.emplace_back();
	material.Name = "Body";
	material.Slots[static_cast<uint32>(EModelMaterialSlot::BaseColor)] = 0;
	material.Slots[static_cast<uint32>(EModelMaterialSlot::Normal)] = 2;
	spec.Drawn = { 0 };
	std::vector<uint8> buffer;
	const std::vector<uint8> glb = WriteEmbeddedGltf(spec, true, buffer);
	constexpr FStringLiteral modelPath = "/Project/Вбудоване/Model.glb";
	CDirectContext context(glb, modelPath, SAssetId { *SGuid::Parse("0123456789abcdef0123456789abcdef"), 0u });
	SBuildOutputs outputs;
	ASSERT_EQ(TranslateDirect(context, outputs), EBuildResult::Ok) << context.DescribeDiagnostics().CStr();
	EXPECT_TRUE(context.Diagnostics.empty()) << context.DescribeDiagnostics().CStr();
	EXPECT_EQ(
		ValueNames(outputs),
		(std::vector<FString> { FString(ModelIntermediateValue), FString("Image:Albedo"), FString("Image:Normal") }));
	const struct
	{
		const char* Value;
		ETranslatedImageSpace Space;
		uint32 Image;
	} expected[] = {
		{ "Image:Albedo", ETranslatedImageSpace::Srgb, 0u },
		{ "Image:Normal", ETranslatedImageSpace::Normal, 2u }
	};
	for (const auto& want : expected)
	{
		const SBuildOutputValue* const value = FindValue(outputs, want.Value);
		ASSERT_NE(value, nullptr) << want.Value;
		const std::optional<STranslatedImage> translated = ReadTranslatedImage(value->Bytes);
		ASSERT_TRUE(translated.has_value()) << want.Value;
		EXPECT_EQ(translated->Space, want.Space) << want.Value;
		EXPECT_EQ(std::vector<uint8>(translated->Image.begin(), translated->Image.end()), spec.Images[want.Image].Bytes)
			<< want.Value;
	}
	const SIntermediate read = ReadIntermediate(FindValue(outputs, ModelIntermediateValue)->Bytes);
	ASSERT_EQ(read.Value.Materials.size(), 2u);
	const SModelMaterial& body = read.Value.Materials[0];
	EXPECT_EQ(body.Label, FString("material:Body"));
	EXPECT_EQ(body.SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::BaseColor)], FString(modelPath));
	EXPECT_EQ(body.SlotLabels[static_cast<uint32>(EModelMaterialSlot::BaseColor)], FString("image:Albedo"));
	EXPECT_EQ(body.SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::Normal)], FString(modelPath));
	EXPECT_EQ(body.SlotLabels[static_cast<uint32>(EModelMaterialSlot::Normal)], FString("image:Normal"));
	for (const uint32 slot : { 2u, 3u, 4u })
	{
		EXPECT_TRUE(body.SlotMountPaths[slot].IsEmpty() && body.SlotLabels[slot].IsEmpty()) << slot;
	}
	EXPECT_TRUE(context.Inputs.empty()) << "a .glb reads no other file and probes nothing";
#endif
}

TEST(GltfTranslateDirectTest, AnImageUsedInTwoSpacesWarnsOnceAndBuildsInItsFirstUsesSpace)
{
	// Decision 46: an embedded image's space is its first use's, in Assimp's material order then the slot order; a later use in
	// another space is one warning, however many there are. Material A (drawn second, so Assimp's second) uses the image as
	// its normal; B (drawn first) as its base colour and its emissive (both Srgb) and C (drawn third) as its occlusion.
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the Translate step is a dev tool";
#else
	SEmbeddedGltfSpec spec;
	spec.Images = { { "Shared", SImageSpec::EForm::DataUri, MakeColourPng(1u, 2u, 3u) } };
	spec.Materials.resize(3u);
	spec.Materials[0].Name = "A";
	spec.Materials[0].Slots[static_cast<uint32>(EModelMaterialSlot::Normal)] = 0;
	spec.Materials[1].Name = "B";
	spec.Materials[1].Slots[static_cast<uint32>(EModelMaterialSlot::BaseColor)] = 0;
	spec.Materials[1].Slots[static_cast<uint32>(EModelMaterialSlot::Emissive)] = 0;
	spec.Materials[2].Name = "C";
	spec.Materials[2].Slots[static_cast<uint32>(EModelMaterialSlot::Occlusion)] = 0;
	spec.Drawn = { 1, 0, 2 };
	std::vector<uint8> buffer;
	const std::vector<uint8> gltf = WriteEmbeddedGltf(spec, false, buffer);
	CDirectContext context(
		gltf, "/Project/Простір/Model.gltf", SAssetId { *SGuid::Parse("0123456789abcdef0123456789abcdef"), 0u });
	context.Files["/Project/Простір/buffer.bin"] = buffer;
	SBuildOutputs outputs;
	ASSERT_EQ(TranslateDirect(context, outputs), EBuildResult::Ok) << context.DescribeDiagnostics().CStr();
	ASSERT_EQ(context.Diagnostics.size(), 1u) << context.DescribeDiagnostics().CStr();
	EXPECT_EQ(context.Diagnostics[0].Severity, ESeverity::Warning);
	EXPECT_TRUE(context.Diagnostics[0].Message.Contains("image:Shared")) << context.Diagnostics[0].Message.CStr();
	EXPECT_TRUE(context.Diagnostics[0].Message.Contains("Srgb")) << context.Diagnostics[0].Message.CStr();
	const SBuildOutputValue* const value = FindValue(outputs, "Image:Shared");
	ASSERT_NE(value, nullptr);
	const std::optional<STranslatedImage> translated = ReadTranslatedImage(value->Bytes);
	ASSERT_TRUE(translated.has_value());
	EXPECT_EQ(translated->Space, ETranslatedImageSpace::Srgb)
		<< "B, Assimp's first material, uses it as its base colour first";
	const SIntermediate read = ReadIntermediate(FindValue(outputs, ModelIntermediateValue)->Bytes);
	EXPECT_EQ(
		Labels(read.Value), (std::vector<FString> { "material:B", "material:A", "material:C", "material:#default" }));
	for (const SModelMaterial& material : read.Value.Materials)
	{
		for (uint32 slot = 0u; slot < ModelMaterialSlotCount; ++slot)
		{
			EXPECT_TRUE(material.SlotLabels[slot].IsEmpty() || material.SlotLabels[slot] == FString("image:Shared"))
				<< material.Label.CStr();
		}
	}
	EXPECT_EQ(
		read.Value.Materials[1].SlotLabels[static_cast<uint32>(EModelMaterialSlot::Normal)], FString("image:Shared"))
		<< "every slot names the image, whatever its space";
#endif
}

TEST(GltfTranslateDirectTest, AnEmbeddedImageNoBuiltMaterialUsesWritesNoValue)
{
	// Decisions 45, 46: an embedded image that no material uses, one only a material Assimp does not import uses (no mesh
	// draws it: NoBuild), and one a built material uses only through an extension's texture (KHR_materials_clearcoat, which
	// Assimp reads and holds the image of, in no slot the intermediate stores) get no value - Analyze flags none of them, so
	// nothing builds them.
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the Translate step is a dev tool";
#else
	SEmbeddedGltfSpec spec;
	spec.Images = {
		{ "Loose", SImageSpec::EForm::DataUri, MakeColourPng(9u, 9u, 9u) },
		{ "Dropped", SImageSpec::EForm::DataUri, MakeColourPng(7u, 7u, 7u) },
		{ "CoatOnly", SImageSpec::EForm::BufferView, MakeColourPng(5u, 5u, 5u) }
	};
	spec.Materials.resize(2u);
	spec.Materials[0].Name = "Drawn";
	spec.Materials[0].Clearcoat = 2;
	spec.Materials[1].Name = "Undrawn";
	spec.Materials[1].Slots[static_cast<uint32>(EModelMaterialSlot::BaseColor)] = 1;
	spec.Drawn = { 0 };
	std::vector<uint8> buffer;
	const std::vector<uint8> gltf = WriteEmbeddedGltf(spec, false, buffer);
	CDirectContext context(
		gltf, "/Project/Вільне/Model.gltf", SAssetId { *SGuid::Parse("0123456789abcdef0123456789abcdef"), 0u });
	context.Files["/Project/Вільне/buffer.bin"] = buffer;
	SBuildOutputs outputs;
	ASSERT_EQ(TranslateDirect(context, outputs), EBuildResult::Ok) << context.DescribeDiagnostics().CStr();
	EXPECT_TRUE(context.Diagnostics.empty()) << context.DescribeDiagnostics().CStr();
	EXPECT_EQ(ValueNames(outputs), std::vector<FString> { FString(ModelIntermediateValue) });
#endif
}

TEST(GltfTranslateDirectTest, AnEmbeddedImageThatIsNoPngOrJpegGivesNoValueAndOneWarning)
{
	// Decision 46 ("the image's bytes as stored (a PNG or JPEG)"): an embedded image of another media type - a KTX2 of
	// KHR_texture_basisu, a WebP - which a built material uses gets no value (Analyze flags it not Embedded, so no Texture
	// build fails on it): its slots have no texture, as before M9c, with one warning naming it; a PNG beside it builds.
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the Translate step is a dev tool";
#else
	SEmbeddedGltfSpec spec;
	spec.Images = {
		{ "Webp", SImageSpec::EForm::DataUri, MakeColourPng(1u, 1u, 1u), {}, FString("image/webp") },
		{ "Ktx", SImageSpec::EForm::BufferView, MakeColourPng(2u, 2u, 2u), {}, FString("image/ktx2") },
		{ "Png", SImageSpec::EForm::BufferView, MakeColourPng(3u, 3u, 3u), {}, FString("IMAGE/PNG") }
	};
	SMaterialSpec& material = spec.Materials.emplace_back();
	material.Name = "Body";
	material.Slots[static_cast<uint32>(EModelMaterialSlot::BaseColor)] = 0;
	material.Slots[static_cast<uint32>(EModelMaterialSlot::Emissive)] = 0;
	material.Slots[static_cast<uint32>(EModelMaterialSlot::Normal)] = 1;
	material.Slots[static_cast<uint32>(EModelMaterialSlot::Occlusion)] = 2;
	spec.Drawn = { 0 };
	std::vector<uint8> buffer;
	const std::vector<uint8> glb = WriteEmbeddedGltf(spec, true, buffer);
	CDirectContext context(
		glb, "/Project/Тип/Model.glb", SAssetId { *SGuid::Parse("0123456789abcdef0123456789abcdef"), 0u });
	SBuildOutputs outputs;
	ASSERT_EQ(TranslateDirect(context, outputs), EBuildResult::Ok) << context.DescribeDiagnostics().CStr();
	EXPECT_EQ(ValueNames(outputs), (std::vector<FString> { FString(ModelIntermediateValue), FString("Image:Png") }));
	ASSERT_EQ(context.Diagnostics.size(), 2u) << "one warning per image: " << context.DescribeDiagnostics().CStr();
	for (const SDiagnostic& diagnostic : context.Diagnostics)
	{
		EXPECT_EQ(diagnostic.Severity, ESeverity::Warning);
		EXPECT_TRUE(diagnostic.Message.Contains("no PNG or JPEG")) << diagnostic.Message.CStr();
	}
	const SIntermediate read = ReadIntermediate(FindValue(outputs, ModelIntermediateValue)->Bytes);
	const SModelMaterial& body = read.Value.Materials[0];
	for (const EModelMaterialSlot slot :
		{ EModelMaterialSlot::BaseColor, EModelMaterialSlot::Emissive, EModelMaterialSlot::Normal })
	{
		EXPECT_TRUE(
			body.SlotMountPaths[static_cast<uint32>(slot)].IsEmpty()
			&& body.SlotLabels[static_cast<uint32>(slot)].IsEmpty())
			<< static_cast<uint32>(slot);
	}
	EXPECT_EQ(body.SlotLabels[static_cast<uint32>(EModelMaterialSlot::Occlusion)], FString("image:Png"));
	EXPECT_EQ(ReadTranslatedImage(FindValue(outputs, "Image:Png")->Bytes)->Space, ETranslatedImageSpace::Linear)
		<< "occlusion's space";
#endif
}

TEST(GltfTranslateDirectTest, TheEmbeddedImagesFollowAssimpsRetrievalOrderNotTheDocuments)
{
	// Decision 46: Assimp numbers its embedded textures in the order it retrieves their images - its material order, each
	// material's textures in Material::Read's order, a used extension's (KHR_materials_clearcoat) after the core ones - so
	// each value must hold its own image's bytes even when that order is not the document's. Images: 0 "Late" (a base colour
	// of material Last, drawn last), 1 an external file (never Assimp's), 2 "Coat" (a clearcoat texture of material F, drawn
	// first), 3 "First" (F's base colour). Assimp's order is First, Coat, Late.
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the Translate step is a dev tool";
#else
	SEmbeddedGltfSpec spec;
	spec.Images = {
		{ "Late", SImageSpec::EForm::BufferView, MakeColourPng(30u, 0u, 0u) },
		{ "Outside", SImageSpec::EForm::File, {}, FString("outside.png") },
		{ "Coat", SImageSpec::EForm::DataUri, MakeColourPng(0u, 30u, 0u) },
		{ "First", SImageSpec::EForm::BufferView, MakeColourPng(0u, 0u, 30u) }
	};
	spec.Materials.resize(2u);
	spec.Materials[0].Name = "Last";
	spec.Materials[0].Slots[static_cast<uint32>(EModelMaterialSlot::BaseColor)] = 0;
	spec.Materials[0].Slots[static_cast<uint32>(EModelMaterialSlot::MetallicRoughness)] = 1;
	spec.Materials[1].Name = "F";
	spec.Materials[1].Slots[static_cast<uint32>(EModelMaterialSlot::BaseColor)] = 3;
	spec.Materials[1].Clearcoat = 2;
	spec.Drawn = { 1, 0 };
	std::vector<uint8> buffer;
	const std::vector<uint8> glb = WriteEmbeddedGltf(spec, true, buffer);
	const std::optional<SGlbJsonChunk> chunk = ParseGlbHeader(glb, glb.size());
	ASSERT_TRUE(chunk.has_value());
	const TGltfDataPtr document =
		ParseGltfJson(std::span<const uint8>(glb).subspan(static_cast<size_t>(chunk->Offset), chunk->Length));
	ASSERT_NE(document, nullptr);
	const std::vector<uint32> order = GltfAssimpMaterialOrder(*document);
	EXPECT_EQ(order, (std::vector<uint32> { 1u, 0u }));
	EXPECT_EQ(GltfAssimpEmbeddedImageOrder(*document, order), (std::vector<uint32> { 3u, 2u, 0u }));

	CDirectContext context(
		glb, "/Project/Порядок/Model.glb", SAssetId { *SGuid::Parse("0123456789abcdef0123456789abcdef"), 0u });
	context.Records.push_back(FString("/Project/Порядок/outside.png"));
	SBuildOutputs outputs;
	ASSERT_EQ(TranslateDirect(context, outputs), EBuildResult::Ok) << context.DescribeDiagnostics().CStr();
	EXPECT_TRUE(context.Diagnostics.empty()) << context.DescribeDiagnostics().CStr();
	// The clearcoat texture fills no slot the intermediate stores: Coat is used by no slot, so it has no value.
	EXPECT_EQ(
		ValueNames(outputs),
		(std::vector<FString> { FString(ModelIntermediateValue), FString("Image:Late"), FString("Image:First") }));
	for (const auto& [name, image] :
		{ std::pair<const char*, uint32> { "Image:Late", 0u }, std::pair<const char*, uint32> { "Image:First", 3u } })
	{
		const SBuildOutputValue* const value = FindValue(outputs, name);
		ASSERT_NE(value, nullptr) << name;
		const std::optional<STranslatedImage> translated = ReadTranslatedImage(value->Bytes);
		ASSERT_TRUE(translated.has_value()) << name;
		EXPECT_EQ(std::vector<uint8>(translated->Image.begin(), translated->Image.end()), spec.Images[image].Bytes)
			<< name << ": its own image's bytes";
	}
	const SIntermediate read = ReadIntermediate(FindValue(outputs, ModelIntermediateValue)->Bytes);
	ASSERT_EQ(read.Value.Materials.size(), 3u);
	EXPECT_EQ(read.Value.Materials[0].SlotLabels[0], FString("image:First"));
	EXPECT_EQ(read.Value.Materials[1].SlotLabels[0], FString("image:Late"));
	EXPECT_EQ(
		read.Value.Materials[1].SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::MetallicRoughness)],
		FString("/Project/Порядок/outside.png"));
	EXPECT_TRUE(
		read.Value.Materials[1].SlotLabels[static_cast<uint32>(EModelMaterialSlot::MetallicRoughness)].IsEmpty())
		<< "an external file's slot names its main asset";
#endif
}

TEST(GltfTranslateDirectTest, AnExtensionNameSpelledWithAnEscapeIsStillTheExtensionsInTheEmbeddedImageOrder)
{
	// Decision 46 (the G fix pass's review finding): Assimp reads an extension's textures only when extensionsUsed lists it,
	// and compares the names as JSON decoded them; cgltf keeps each name as written. So "KHR_materials_\u0063learcoat" is
	// KHR_materials_clearcoat to Assimp, which then retrieves the clearcoat texture's embedded image before the next
	// material's, and the replay must too, or its order no longer matches Assimp's textures and the Translate fails its count
	// check (seen failing against ad5cb2f1's strcmp: BUILD001, Assimp holding 2 embedded images where the replay gave 1).
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the Translate step is a dev tool";
#else
	SEmbeddedGltfSpec spec;
	spec.Images = {
		{ "Coat", SImageSpec::EForm::DataUri, MakeColourPng(0u, 40u, 0u) },
		{ "First", SImageSpec::EForm::BufferView, MakeColourPng(0u, 0u, 40u) }
	};
	SMaterialSpec& material = spec.Materials.emplace_back();
	material.Name = "F";
	material.Slots[static_cast<uint32>(EModelMaterialSlot::BaseColor)] = 1;
	material.Clearcoat = 0;
	spec.Drawn = { 0 };
	std::vector<uint8> buffer;
	const std::vector<uint8> plain = WriteEmbeddedGltf(spec, false, buffer);
	FString json(FStringView(reinterpret_cast<const char*>(plain.data()), static_cast<uint32>(plain.size())));
	constexpr FStringLiteral Written = "\"extensionsUsed\":[\"KHR_materials_clearcoat\"]";
	ASSERT_TRUE(json.Contains(Written)) << "the premise: the writer lists the extension";
	json = json.Replace(Written, "\"extensionsUsed\":[\"KHR_materials_\\u0063learcoat\"]");
	const std::vector<uint8> gltf = ToBytes(json.View());

	const TGltfDataPtr document = ParseGltfJson(gltf);
	ASSERT_NE(document, nullptr);
	const std::vector<uint32> order = GltfAssimpMaterialOrder(*document);
	EXPECT_EQ(GltfAssimpEmbeddedImageOrder(*document, order), (std::vector<uint32> { 1u, 0u }))
		<< "First, then the clearcoat's Coat";

	CDirectContext context(
		gltf, "/Project/Екранування/Model.gltf", SAssetId { *SGuid::Parse("0123456789abcdef0123456789abcdef"), 0u });
	context.Files["/Project/Екранування/buffer.bin"] = buffer;
	SBuildOutputs outputs;
	ASSERT_EQ(TranslateDirect(context, outputs), EBuildResult::Ok) << context.DescribeDiagnostics().CStr();
	EXPECT_TRUE(context.Diagnostics.empty()) << context.DescribeDiagnostics().CStr();
	EXPECT_EQ(ValueNames(outputs), (std::vector<FString> { FString(ModelIntermediateValue), FString("Image:First") }));
	const std::optional<STranslatedImage> translated = ReadTranslatedImage(FindValue(outputs, "Image:First")->Bytes);
	ASSERT_TRUE(translated.has_value());
	EXPECT_EQ(std::vector<uint8>(translated->Image.begin(), translated->Image.end()), spec.Images[1].Bytes)
		<< "its own image's bytes";
#endif
}

TEST(GltfTranslateDirectTest, ASlotResolverCanAnswerAnExternalImageWithAMountPathOrItsBytes)
{
	// Decision 26: TranslateGltf runs over a file source and a slot resolver its caller gives - Model.Blender's answers each
	// pass-through image with its mapped mount path, and every image the export wrote with its bytes, which then is an
	// embedded image of the model like a `data:` URI: its slot names the model's entry and its value holds the bytes.
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the Translate step is a dev tool";
#else
	SEmbeddedGltfSpec spec;
	spec.Images = {
		{ "Written", SImageSpec::EForm::File, {}, FString("textures/written.png") },
		{ "Passed", SImageSpec::EForm::File, {}, FString("textures/passed%20through.png") }
	};
	SMaterialSpec& material = spec.Materials.emplace_back();
	material.Name = "Body";
	material.Slots[static_cast<uint32>(EModelMaterialSlot::BaseColor)] = 0;
	material.Slots[static_cast<uint32>(EModelMaterialSlot::Normal)] = 1;
	spec.Drawn = { 0 };
	CMemorySource files;
	files.Root = WriteEmbeddedGltf(spec, false, files.Files["Export/buffer.bin"]);
	const std::vector<uint8> written = MakeColourPng(4u, 5u, 6u);

	class CExportResolver final : public IGltfSlotResolver
	{
	public:
		explicit CExportResolver (const std::vector<uint8>& InWritten)
			: Written(InWritten)
		{}
		virtual SGltfSlotImage ResolveImage (FStringView Uri, FStringView DecodedUri) override
		{
			Asked.emplace_back(FString(Uri), FString(DecodedUri));
			SGltfSlotImage image;
			if (Uri == "textures/written.png")
			{
				image.Kind = SGltfSlotImage::EKind::Embedded;
				image.Bytes = Written;
			}
			else if (DecodedUri == "textures/passed through.png")
			{
				image.Kind = SGltfSlotImage::EKind::MountPath;
				image.MountPath = "/Project/Текстури/passed through.png";
			}
			return image;
		}
		const std::vector<uint8>& Written;
		std::vector<std::pair<FString, FString>> Asked;
	} slots(written);

	CDirectContext context(
		{}, "/Project/Сцена/Scene.blend", SAssetId { *SGuid::Parse("0123456789abcdef0123456789abcdef"), 0u });
	SBuildOutputs outputs;
	const SResolvedSettings settings;
	ASSERT_EQ(
		TranslateGltf(
			context, SGltfTranslateInput { settings, files, slots, "Export/Scene.gltf", "/Project/Сцена/Scene.blend" },
			outputs),
		EBuildResult::Ok)
		<< context.DescribeDiagnostics().CStr();
	EXPECT_TRUE(context.Diagnostics.empty()) << context.DescribeDiagnostics().CStr();
	EXPECT_EQ(
		slots.Asked,
		(std::vector<std::pair<FString, FString>> {
			{ FString("textures/written.png"), FString() },
			{ FString("textures/passed%20through.png"), FString("textures/passed through.png") }
		}));
	EXPECT_EQ(
		ValueNames(outputs), (std::vector<FString> { FString(ModelIntermediateValue), FString("Image:Written") }));
	const std::optional<STranslatedImage> translated = ReadTranslatedImage(FindValue(outputs, "Image:Written")->Bytes);
	ASSERT_TRUE(translated.has_value());
	EXPECT_EQ(translated->Space, ETranslatedImageSpace::Srgb);
	EXPECT_EQ(std::vector<uint8>(translated->Image.begin(), translated->Image.end()), written);
	const SIntermediate read = ReadIntermediate(FindValue(outputs, ModelIntermediateValue)->Bytes);
	ASSERT_EQ(read.Value.Materials.size(), 2u);
	const SModelMaterial& body = read.Value.Materials[0];
	EXPECT_EQ(
		body.SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::BaseColor)], FString("/Project/Сцена/Scene.blend"));
	EXPECT_EQ(body.SlotLabels[static_cast<uint32>(EModelMaterialSlot::BaseColor)], FString("image:Written"));
	EXPECT_EQ(
		body.SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::Normal)],
		FString("/Project/Текстури/passed through.png"));
	EXPECT_TRUE(body.SlotLabels[static_cast<uint32>(EModelMaterialSlot::Normal)].IsEmpty());
#endif
}

TEST(GltfTranslateDirectTest, TwoImagesOfOneUriTheResolverHoldsEachGetTheirOwnValueAndLabel)
{
	// Decisions 45, 46 (the G fix pass's review finding): Analyze flags Embedded, and GetGltfBuilds names a Texture build for,
	// every used image the resolver holds, image by image - so two glTF images of one written `uri`, each the base colour of a
	// material of its own, are two flagged entries, and each needs its own value. Assimp reports both slots by that one `uri`,
	// so Translate matches a slot to its image through the glTF (GltfMaterialSlotImages), not to the first image of the `uri`:
	// each slot names its own image's entry, and both values are written. (Seen failing with the match by image turned off, so
	// the first image of the `uri` answered every slot: the second material's slot named image:A; with the pass over the
	// images no slot named turned off too - ad5cb2f1's code - Image:B, whose Texture build Analyze names, was not written
	// either, a BUILD001 in the cook.)
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the Translate step is a dev tool";
#else
	SEmbeddedGltfSpec spec;
	spec.Images = {
		{ "A", SImageSpec::EForm::File, {}, FString("textures/written.png") },
		{ "B", SImageSpec::EForm::File, {}, FString("textures/written.png") }
	};
	spec.Materials.resize(2u);
	spec.Materials[0].Name = "First";
	spec.Materials[0].Slots[static_cast<uint32>(EModelMaterialSlot::BaseColor)] = 0;
	spec.Materials[1].Name = "Second";
	spec.Materials[1].Slots[static_cast<uint32>(EModelMaterialSlot::BaseColor)] = 1;
	spec.Drawn = { 0, 1 };
	CMemorySource files;
	files.Root = WriteEmbeddedGltf(spec, false, files.Files["Export/buffer.bin"]);
	const std::vector<uint8> written = MakeColourPng(7u, 8u, 9u);

	class CExportResolver final : public IGltfSlotResolver
	{
	public:
		explicit CExportResolver (const std::vector<uint8>& InWritten)
			: Written(InWritten)
		{}
		virtual SGltfSlotImage ResolveImage (FStringView Uri, FStringView /*DecodedUri*/) override
		{
			++Asked;
			SGltfSlotImage image;
			if (Uri == "textures/written.png")
			{
				image.Kind = SGltfSlotImage::EKind::Embedded;
				image.Bytes = Written;
			}
			return image;
		}
		const std::vector<uint8>& Written;
		uint32 Asked = 0u;
	} slots(written);

	CDirectContext context(
		{}, "/Project/Сцена/Scene.blend", SAssetId { *SGuid::Parse("0123456789abcdef0123456789abcdef"), 0u });
	SBuildOutputs outputs;
	const SResolvedSettings settings;
	ASSERT_EQ(
		TranslateGltf(
			context, SGltfTranslateInput { settings, files, slots, "Export/Scene.gltf", "/Project/Сцена/Scene.blend" },
			outputs),
		EBuildResult::Ok)
		<< context.DescribeDiagnostics().CStr();
	EXPECT_TRUE(context.Diagnostics.empty()) << context.DescribeDiagnostics().CStr();
	EXPECT_EQ(slots.Asked, 2u) << "once per slot, and no image left unasked";
	EXPECT_EQ(
		ValueNames(outputs),
		(std::vector<FString> { FString(ModelIntermediateValue), FString("Image:A"), FString("Image:B") }));
	for (const char* const name : { "Image:A", "Image:B" })
	{
		const SBuildOutputValue* const value = FindValue(outputs, name);
		ASSERT_NE(value, nullptr) << name;
		const std::optional<STranslatedImage> translated = ReadTranslatedImage(value->Bytes);
		ASSERT_TRUE(translated.has_value()) << name;
		EXPECT_EQ(translated->Space, ETranslatedImageSpace::Srgb) << name;
		EXPECT_EQ(std::vector<uint8>(translated->Image.begin(), translated->Image.end()), written) << name;
	}
	const SIntermediate read = ReadIntermediate(FindValue(outputs, ModelIntermediateValue)->Bytes);
	ASSERT_EQ(read.Value.Materials.size(), 3u);
	for (const auto& [m, label] :
		{ std::pair<uint32, const char*> { 0u, "image:A" }, std::pair<uint32, const char*> { 1u, "image:B" } })
	{
		const SModelMaterial& material = read.Value.Materials[m];
		EXPECT_EQ(
			material.SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::BaseColor)],
			FString("/Project/Сцена/Scene.blend"))
			<< m;
		EXPECT_EQ(material.SlotLabels[static_cast<uint32>(EModelMaterialSlot::BaseColor)], FString(label))
			<< m << ": its own image's entry";
	}
#endif
}


namespace
{
// The intermediate Bytes (FRMI v2) without its slots' label fields, each an empty label's zero u32, and its version word 1:
// what M9a's writer made of the same model; nullopt when a label is not empty or the bytes do not walk.
std::optional<std::vector<uint8>> StripEmptyLabels (const std::vector<uint8>& Bytes)
{
	SModelIntermediate read;
	FString error;
	if (!ReadModelIntermediate(Bytes, read, error))
	{
		return std::nullopt;
	}
	uint64 at = ModelIntermediateHeaderBytes + read.VertexBytes.size() + read.IndexBytes.size()
		+ read.Sections.size() * ModelIntermediateSectionBytes;
	std::vector<uint8> out(Bytes.begin(), Bytes.begin() + static_cast<ptrdiff_t>(at));
	out[4] = 1u;
	const auto text = [&] (bool bKeep)
	{
		const uint64 length = ReadCookedLe(Bytes, at, 4u);
		const uint64 end = at + 4u + length + (4u - length % 4u) % 4u;
		if (bKeep)
		{
			out.insert(
				out.end(), Bytes.begin() + static_cast<ptrdiff_t>(at), Bytes.begin() + static_cast<ptrdiff_t>(end));
		}
		at = end;
		return length;
	};
	for (size_t m = 0u; m < read.Materials.size(); ++m)
	{
		(void)text(true);
		constexpr uint64 fixed = 4u + 16u + 8u + 12u + 4u + 4u + 16u;   // GltfIndex, the factors, the alpha block
		out.insert(
			out.end(), Bytes.begin() + static_cast<ptrdiff_t>(at), Bytes.begin() + static_cast<ptrdiff_t>(at + fixed));
		at += fixed;
		for (uint32 slot = 0u; slot < ModelMaterialSlotCount; ++slot)
		{
			(void)text(true);
			if (text(false) != 0u)
			{
				return std::nullopt;
			}
		}
	}
	return at == Bytes.size() ? std::optional<std::vector<uint8>>(std::move(out)) : std::nullopt;
}

// Every Translate:Model.Gltf entry's intermediate in a project's BuildState and a DDC, by asset GUID.
std::map<FString, std::vector<uint8>> ReadIntermediates (
	const std::filesystem::path& Project,
	const std::filesystem::path& Ddc)
{
	std::map<FString, std::vector<uint8>> out;
	(void)CBuildStateLog::ReadEntries(GetBuildStatePath(Project), [&] (const SBuildStateEntry& Entry)
	{
		if (Entry.Step.Builder == FStringView("Translate:Model.Gltf") && Entry.Status == EBuildStatus::Ok
			&& !Entry.Locations.empty())
		{
			out[Entry.Step.Asset] = ReadDdcValue(Ddc, Entry.Locations[0]).value_or(std::vector<uint8>());
		}
	});
	return out;
}
}


TEST(GltfTranslateDirectTest, DISABLED_TheV2IntermediatesAreTheGateBasesV1OnesButTheLabelFields)
{
	// Decision 47's proof (critic edit 56), run by hand: Demo's six intermediates built by this tree (FRT_TEST_FRMI_V2_PROJECT,
	// a Demo copy, and FRT_TEST_FRMI_V2_DDC) against those the gate base's binaries built (FRT_TEST_FRMI_V1_PROJECT and
	// FRT_TEST_FRMI_V1_DDC, e.g. its AssetTool's `build` of a Demo copy): each v2 intermediate with its four-byte label fields
	// removed and its version word 1 is the v1 one, byte for byte.
	const auto path = [] (const char* Name) { return platform::GetEnvironmentPath(Name); };
	const std::filesystem::path v1Project = path("FRT_TEST_FRMI_V1_PROJECT");
	const std::filesystem::path v2Project = path("FRT_TEST_FRMI_V2_PROJECT");
	ASSERT_FALSE(v1Project.empty() || v2Project.empty())
		<< "set FRT_TEST_FRMI_V1_PROJECT, _V1_DDC, _V2_PROJECT and _V2_DDC";
	const std::map<FString, std::vector<uint8>> v1 = ReadIntermediates(v1Project, path("FRT_TEST_FRMI_V1_DDC"));
	const std::map<FString, std::vector<uint8>> v2 = ReadIntermediates(v2Project, path("FRT_TEST_FRMI_V2_DDC"));
	EXPECT_EQ(v1.size(), 6u);
	EXPECT_EQ(v2.size(), 6u);
	uint32 compared = 0u;
	for (const auto& [guid, bytes] : v2)
	{
		SCOPED_TRACE(guid.CStr());
		const auto old = v1.find(guid);
		ASSERT_NE(old, v1.end());
		ASSERT_GE(bytes.size(), 8u);
		ASSERT_GE(old->second.size(), 8u);
		EXPECT_EQ(ReadCookedLe(bytes, 4u, 4u), 2u);
		EXPECT_EQ(ReadCookedLe(old->second, 4u, 4u), 1u);
		const std::optional<std::vector<uint8>> stripped = StripEmptyLabels(bytes);
		ASSERT_TRUE(stripped.has_value()) << "every label empty";
		EXPECT_TRUE(*stripped == old->second)
			<< "v2 " << bytes.size() << " bytes, stripped " << stripped->size() << ", v1 " << old->second.size();
		std::printf(
			"[frmi] %s v1 %zu bytes, v2 %zu bytes, stripped equal: %s\n", guid.CStr(), old->second.size(), bytes.size(),
			*stripped == old->second ? "yes" : "NO");
		++compared;
	}
	EXPECT_EQ(compared, 6u);
}

TEST_F(GltfTranslateTest, AGlbWithAnUnusedEmbeddedImageAndOneOnlyANoBuildMaterialUsesHasNeitherFlaggedAndItsCookPasses)
{
	// Decision 45 (critic edit 6): a .glb with one embedded image no material uses and one only a material Assimp drops uses
	// (no mesh draws it: NoBuild) - neither is flagged Embedded nor built, so the cook of the model, which cooks every built
	// sub-asset (decision 49) and would fail a build that has no value to read, passes with one Translate.
	SEmbeddedGltfSpec spec;
	spec.Images = {
		{ "Loose", SImageSpec::EForm::BufferView, MakeColourPng(9u, 9u, 9u) },
		{ "Dropped", SImageSpec::EForm::BufferView, MakeColourPng(7u, 7u, 7u) }
	};
	spec.Materials.resize(2u);
	spec.Materials[0].Name = "Drawn";
	spec.Materials[1].Name = "Undrawn";
	spec.Materials[1].Slots[static_cast<uint32>(EModelMaterialSlot::BaseColor)] = 1;
	spec.Drawn = { 0 };
	std::vector<uint8> buffer;
	WriteBytes("Вбудоване/Model.glb", WriteEmbeddedGltf(spec, true, buffer));
	StartRegistry();
	constexpr FStringLiteral model = "/Project/Вбудоване/Model.glb";
	const CRegistryView& view = Registry->Live();
	for (const FStringView label : { FStringView("image:Loose"), FStringView("image:Dropped") })
	{
		SAssetData data;
		const std::optional<SRecordId> record = view.FindByPath(FString::Format("{}#{}", model, label).View());
		ASSERT_TRUE(record.has_value() && view.GetRecord(*record, data)) << FString(label).CStr();
		EXPECT_FALSE(HasAnyFlags(data.Flags, ERecordFlags::Embedded)) << FString(label).CStr();
	}
	CBuildService& service = MakeService();
	EXPECT_FALSE(service.HasBuild(IdOf(FString::Format("{}#image:Loose", model).View())));
	EXPECT_FALSE(service.HasBuild(IdOf(FString::Format("{}#image:Dropped", model).View())));

	SCookDesc desc;
	desc.Registry = Registry.get();
	desc.Service = &service;
	desc.OutputDir = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
	desc.Options.bKeepGoing = true;
	const SCookResult result = RunCook(desc);
	FString problems;
	for (const SDiagnostic& problem : result.Problems)
	{
		problems.AppendFormat("\n  {} {}: {}", problem.Code, problem.Subject, problem.Message);
	}
	EXPECT_TRUE(result.bSucceeded) << problems.CStr();
	EXPECT_EQ(result.Builds.Translated, 1u);
}

TEST_F(GltfTranslateTest, TwoByteIdenticalGlbsInOneFolderAndARenamedOneEachNameTheirOwnEmbeddedImage)
{
	// Decision 47 with the Translate key (the G fix pass's review finding): an embedded image's slot names the model's own
	// mount path, so a Translate step's output follows its file's name, not only its folder - its key holds the source's
	// mount path. Two byte-identical .glb files in one folder (a copy beside its original) each translate, and each
	// intermediate names its own file's image entry; a file renamed in its folder translates again and names its new name.
	// (Seen failing with the key holding the folder alone: one Translate for the two, the copy's entry a DDC hit on the
	// original's intermediate, which names the original's image:Skin, and no Translate for the renamed copy, a state hit on
	// that same intermediate. A renamed file with no byte-identical twin would keep one naming its old name.)
	SEmbeddedGltfSpec spec;
	spec.Images = { { "Skin", SImageSpec::EForm::BufferView, MakeColourPng(11u, 12u, 13u) } };
	SMaterialSpec& material = spec.Materials.emplace_back();
	material.Name = "Body";
	material.Slots[static_cast<uint32>(EModelMaterialSlot::BaseColor)] = 0;
	spec.Drawn = { 0 };
	std::vector<uint8> buffer;
	const std::vector<uint8> glb = WriteEmbeddedGltf(spec, true, buffer);
	WriteBytes("Двійня/Оригінал.glb", glb);
	WriteBytes("Двійня/Копія.glb", glb);
	WriteMeta("Двійня/Копія.glb", "5a4b3c2d1e0f4a1b8c2d3e4f5a6b7c8d");
	StartRegistry();
	const auto expectOwn = [this] (FStringView ModelPath)
	{
		// The Translate step's first value is the intermediate (its second, Image:Skin, the embedded image's).
		const std::optional<SBuildStateEntry> entry = TranslateEntryOf(ModelPath);
		ASSERT_TRUE(entry.has_value() && entry->Locations.size() == 2u) << FString(ModelPath).CStr();
		const std::vector<uint8> bytes =
			ReadDdcValue(Ddc.GetRoot(), entry->Locations[0]).value_or(std::vector<uint8>());
		ASSERT_FALSE(bytes.empty()) << FString(ModelPath).CStr();
		const SIntermediate read = ReadIntermediate(bytes);
		ASSERT_FALSE(read.Value.Materials.empty()) << FString(ModelPath).CStr();
		EXPECT_EQ(
			read.Value.Materials[0].SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::BaseColor)],
			FString(ModelPath))
			<< "its own file";
		EXPECT_EQ(
			read.Value.Materials[0].SlotLabels[static_cast<uint32>(EModelMaterialSlot::BaseColor)],
			FString("image:Skin"));
	};
	{
		CBuildService& service = MakeService();
		for (const FStringView model :
			{ FStringView("/Project/Двійня/Оригінал.glb"), FStringView("/Project/Двійня/Копія.glb") })
		{
			FString failure;
			ASSERT_EQ(
				Build(service, IdOf(FString::Format("{}#material:Body", model).View()), &failure), EEnsureResult::Ready)
				<< failure.CStr();
		}
		EXPECT_EQ(service.GetCounters().Translated, 2u) << "each file translated: each intermediate names its own file";
		EndServices();
	}
	expectOwn("/Project/Двійня/Оригінал.glb");
	expectOwn("/Project/Двійня/Копія.glb");

	// The copy renamed in its folder (its meta with it: the same record).
	std::error_code ec;
	std::filesystem::rename(ContentPath("Двійня/Копія.glb"), ContentPath("Двійня/Перейменована.glb"), ec);
	ASSERT_FALSE(ec) << ec.message();
	std::filesystem::rename(ContentPath("Двійня/Копія.glb.meta"), ContentPath("Двійня/Перейменована.glb.meta"), ec);
	ASSERT_FALSE(ec) << ec.message();
	Rescan({ FStringView("/Project/Двійня/Копія.glb"), FStringView("/Project/Двійня/Перейменована.glb") });
	{
		CBuildService& service = MakeService();
		FString failure;
		ASSERT_EQ(
			Build(service, IdOf("/Project/Двійня/Перейменована.glb#material:Body"), &failure), EEnsureResult::Ready)
			<< failure.CStr();
		EXPECT_EQ(service.GetCounters().Translated, 1u) << "the renamed file translated again";
		EndServices();
	}
	expectOwn("/Project/Двійня/Перейменована.glb");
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
		const bool bWarned = std::any_of(
			analysis.Diagnostics.begin(), analysis.Diagnostics.end(),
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
	CDirectContext context(
		source, modelPath.View(), SAssetId { *SGuid::Parse("0123456789abcdef0123456789abcdef"), 0u });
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
	ASSERT_EQ(FindAssetImporter("Model.Gltf")->Translate(context, SResolvedSettings {}, outputs), EBuildResult::Ok)
		<< context.DescribeDiagnostics().CStr();
	ASSERT_EQ(outputs.Values.size(), 1u);
	std::vector<FString> files;
	std::vector<FString> probes;
	for (const auto& [kind, name] : context.Inputs)
	{
		(kind == FString("File") ? files : probes).push_back(name);
	}
	EXPECT_EQ(files, analysis.Companions) << "the buffer is read where Analyze names it, and nothing else";
	EXPECT_EQ(probes, expectedProbes)
		<< "each slot probed at Analyze's mount path, and nothing for a URI Analyze refuses";
	const SIntermediate read = ReadIntermediate(std::move(outputs.Values[0].Bytes));
	ASSERT_EQ(read.Value.Materials.size(), caseCount + 1u);
	for (size_t i = 0u; i < caseCount; ++i)
	{
		const SModelMaterial& material = read.Value.Materials[i];
		EXPECT_EQ(material.Label, FString::Format("material:M{}", i));
		EXPECT_EQ(
			material.SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::BaseColor)], linked[i].value_or(FString()))
			<< cases[i].Uri;
	}
#endif
}
