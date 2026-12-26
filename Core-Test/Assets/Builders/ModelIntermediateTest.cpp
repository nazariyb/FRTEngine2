// A model's intermediate (Assets/Pipeline/Builders/ModelIntermediate.h; AssetManager-Design §7.1; M9a decision 13; piece
// S0b; FRMI v2, M9c decision 47, piece G). Invariants:
// - an intermediate round-trips: the settings echo, every vertex and index bit for bit (its vertex bytes are the
//   graphics::SVertex records themselves, the cooked Vertices chunk's bytes), the sections, and per material its label,
//   glTF index, factors and slots' mount paths and labels (the URIs ConvertMaterial read are not stored);
// - FRMI v2 is v1 with one label after each slot's mount path: an intermediate whose labels are all empty is its v1 bytes
//   but for the version word and a zero u32 after each slot's path, and the reader refuses v1 (its entries are keyed by an
//   older Translate:Model.Gltf GUID and never read);
// - a reader refuses each malformed field once, naming it, and keeps nothing half read; the writer refuses what the reader
//   would and writes nothing.
// A dev pipeline codec, but pure and compiled everywhere: every case runs in every configuration.
#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <vector>

#include "Assets/Pipeline/Builders/ModelIntermediate.h"
#include "Assets/Types/CookedContainer.h"

using namespace frt;
using namespace frt::assets;


namespace
{
void Poke (std::vector<uint8>& Bytes, uint64 Offset, uint64 Value, uint32 Size)
{
	for (uint32 i = 0u; i < Size; ++i)
	{
		Bytes[static_cast<size_t>(Offset) + i] = static_cast<uint8>(Value >> (8u * i));
	}
}

// A u32 at Offset.
void PokeVector (std::vector<uint8>& Bytes, uint64 Offset, uint32 Value)
{
	Poke(Bytes, Offset, Value, 4u);
}

std::vector<graphics::SVertex> MakeVertices (uint32 Count)
{
	std::vector<graphics::SVertex> vertices(Count);
	for (uint32 i = 0u; i < Count; ++i)
	{
		const float f = static_cast<float>(i);
		graphics::SVertex& v = vertices[i];
		v.Position = Vector3f(f, -f, f * 0.5f);
		v.Uv = Vector2f(f / 7.0f, 1.0f - f / 3.0f);
		v.Normal = Vector3f(0.0f, 1.0f, -0.0f);
		v.Tangent = Vector3f(1.0f, 0.0f, 0.0f);
		v.Bitangent = Vector3f(0.0f, 0.0f, -1.0f);
		v.Color = DirectX::XMFLOAT4(1.0f, 0.5f, 0.25f, f);
	}
	return vertices;
}

SModelMaterial MakeMaterial (FStringView Label, uint32 GltfIndex)
{
	SModelMaterial material;
	material.Label = FString(Label);
	material.GltfIndex = GltfIndex;
	material.BaseColor[0] = 0.25f;
	material.BaseColor[3] = 0.75f;
	material.Metallic = 1.0f;
	material.Roughness = 0.125f;
	material.Emissive[1] = 2.0f;
	material.EmissiveIntensity = 3.0f;
	material.AlphaMode = EModelAlphaMode::Mask;
	material.AlphaCutoff = 0.3f;
	material.bDoubleSided = true;
	material.SpecularFactor = 0.5f;
	material.Ior = 1.33f;
	material.Transmission = 0.1f;
	material.SlotMountPaths[0] = "/Project/Models/Duck/DuckCM.png";
	material.SlotMountPaths[1] = "/Project/Models/Duck/Duck.glb";   // an embedded image: the model and its entry (FRMI v2)
	material.SlotLabels[1] = "image:Шкірка";
	material.SlotMountPaths[2] = "/Project/Models/Duck/Ä mr.png";
	material.SlotUris[0] = "DuckCM.png";   // ConvertMaterial's: not stored
	material.SlotDecodedUris[2] = "Ä mr.png";
	return material;
}


struct SIntermediate
{
	SModelSettingsEcho Settings;
	std::vector<graphics::SVertex> Vertices = MakeVertices(9u);
	std::vector<uint32> Indices = { 0u, 1u, 2u, 2u, 1u, 3u, 0u, 1u, 2u };
	std::vector<SModelSection> Sections = { { 0u, 6u, 0u, 4u, 1u }, { 6u, 3u, 4u, 5u, 0u } };
	std::vector<SModelMaterial> Materials = {
		MakeMaterial("material:blinn3-fx", 0u), MakeMaterial("material:#default", NoGltfMaterial)
	};

	std::vector<uint8> Write () const
	{
		std::vector<uint8> bytes;
		FString error;
		EXPECT_TRUE(WriteModelIntermediate(Settings, Vertices, Indices, Sections, Materials, bytes, &error))
			<< error.CStr();
		return bytes;
	}
};
}


TEST(ModelIntermediateTest, AnIntermediateRoundTripsEveryStoredFieldBitForBit)
{
	SIntermediate source;
	source.Settings.Tangents = EModelTangents::Import;
	source.Settings.ScaleFactor = 0.01;
	source.Materials[1].AlphaMode = EModelAlphaMode::Blend;
	source.Materials[1].bDoubleSided = false;
	source.Materials[1].SlotMountPaths[2].Clear();
	const std::vector<uint8> bytes = source.Write();
	ASSERT_GE(bytes.size(), ModelIntermediateHeaderBytes);
	EXPECT_EQ(std::memcmp(bytes.data(), "FRMI", 4u), 0);
	EXPECT_EQ(ReadCookedLe(bytes, 4u, 4u), ModelIntermediateVersion);
	// The vertex bytes are the records themselves, at the header's end.
	ASSERT_GE(bytes.size(), ModelIntermediateHeaderBytes + source.Vertices.size() * sizeof(graphics::SVertex));
	EXPECT_EQ(
		std::memcmp(
			bytes.data() + ModelIntermediateHeaderBytes, source.Vertices.data(),
			source.Vertices.size() * sizeof(graphics::SVertex)),
		0);

	SModelIntermediate read;
	FString error;
	ASSERT_TRUE(ReadModelIntermediate(bytes, read, error)) << error.CStr();
	EXPECT_EQ(read.Settings.Hierarchy, EModelHierarchy::Flatten);
	EXPECT_EQ(read.Settings.Tangents, EModelTangents::Import);
	EXPECT_EQ(std::bit_cast<uint64>(read.Settings.ScaleFactor), std::bit_cast<uint64>(0.01));
	EXPECT_EQ(read.VertexCount, 9u);
	EXPECT_EQ(read.IndexCount, 9u);
	EXPECT_EQ(read.VertexBytes.size(), 9u * 72u);
	EXPECT_EQ(std::memcmp(read.VertexBytes.data(), source.Vertices.data(), read.VertexBytes.size()), 0);
	std::vector<graphics::SVertex> vertices;
	read.ReadVertices(vertices);
	ASSERT_EQ(vertices.size(), source.Vertices.size());
	EXPECT_EQ(std::memcmp(vertices.data(), source.Vertices.data(), vertices.size() * sizeof(graphics::SVertex)), 0);
	std::vector<uint32> indices;
	read.ReadIndices(indices);
	EXPECT_EQ(indices, source.Indices);
	EXPECT_EQ(read.Sections, source.Sections);
	ASSERT_EQ(read.Materials.size(), 2u);
	for (size_t i = 0u; i < read.Materials.size(); ++i)
	{
		EXPECT_TRUE(read.Materials[i].IsStoredEqual(source.Materials[i])) << "material " << i;
		for (uint32 slot = 0u; slot < ModelMaterialSlotCount; ++slot)
		{
			EXPECT_TRUE(read.Materials[i].SlotUris[slot].IsEmpty()) << "a URI ConvertMaterial read is not stored";
			EXPECT_TRUE(read.Materials[i].SlotDecodedUris[slot].IsEmpty());
		}
	}
	EXPECT_EQ(read.Materials[1].GltfIndex, NoGltfMaterial);
	EXPECT_EQ(read.Materials[0].SlotMountPaths[2], "/Project/Models/Duck/Ä mr.png");
	EXPECT_EQ(read.Materials[0].SlotMountPaths[1], "/Project/Models/Duck/Duck.glb");
	EXPECT_EQ(read.Materials[0].SlotLabels[1], "image:Шкірка");
	EXPECT_TRUE(read.Materials[0].SlotLabels[0].IsEmpty()) << "a file's main asset";

	// IsStoredEqual compares every stored field: a factor's last bit, a mount path, the label.
	SModelMaterial other = source.Materials[0];
	other.Roughness = std::bit_cast<float>(std::bit_cast<uint32>(other.Roughness) + 1u);
	EXPECT_FALSE(other.IsStoredEqual(source.Materials[0]));
	other = source.Materials[0];
	other.SlotMountPaths[4] = "/Project/x.png";
	EXPECT_FALSE(other.IsStoredEqual(source.Materials[0]));
	other = source.Materials[0];
	other.SlotLabels[1] = "image:Інша";
	EXPECT_FALSE(other.IsStoredEqual(source.Materials[0]));
	other = source.Materials[0];
	other.SlotUris[1] = "unstored.png";
	EXPECT_TRUE(other.IsStoredEqual(source.Materials[0]));

	// No geometry and one material: still an intermediate.
	SIntermediate empty;
	empty.Vertices.clear();
	empty.Indices.clear();
	empty.Sections.clear();
	empty.Materials.erase(empty.Materials.begin());
	ASSERT_TRUE(ReadModelIntermediate(empty.Write(), read, error)) << error.CStr();
	EXPECT_EQ(read.VertexCount, 0u);
	EXPECT_EQ(read.Materials.size(), 1u);
}

TEST(ModelIntermediateTest, AReaderRefusesEachMalformedFieldOnceNamingIt)
{
	const SIntermediate source;
	const std::vector<uint8> good = source.Write();
	const uint64 sections = ModelIntermediateHeaderBytes + 9u * 72u + 9u * 4u;
	const uint64 material0 = sections + 2u * ModelIntermediateSectionBytes;
	const uint64 label0 = material0 + 4u;   // "material:blinn3-fx": 18 bytes, padded to 20
	const uint64 factors0 = label0 + 20u;   // GltfIndex, then the factors
	const uint64 alpha0 = factors0 + 4u + 16u + 8u + 12u + 4u;
	// Slot 1's label (FRMI v2): its length field, found by its text ("image:Шкірка", 18 bytes, padded to 20).
	const FString label = "image:Шкірка";
	const auto found =
		std::search(good.begin(), good.end(), label.View().AsBytes().begin(), label.View().AsBytes().end());
	ASSERT_NE(found, good.end());
	const uint64 labelLength = static_cast<uint64>(found - good.begin()) - 4u;
	const uint64 labelBytes = label.Len();
	ASSERT_EQ(ReadCookedLe(good, labelLength, 4u), labelBytes);
	struct SCase
	{
		const char* Name;
		uint64 Offset;
		uint64 Value;
		uint32 Size;
		const char* Expected;
	};
	const SCase cases[] = {
		{ "magic", 0u, 'X', 1u, "'FRMI'" },
		{ "version", 4u, 3u, 4u, "intermediate version 3, this build reads 2" },
		{ "vertex count (the streams then misalign)", 8u, 10u, 4u, "" },
		{ "index count", 12u, 0x7FFFFFFFu, 4u, "too few for" },
		{ "section count (the materials then misalign)", 16u, 3u, 4u, "" },
		{ "material count", 20u, 3u, 4u, "material 2" },
		{ "hierarchy", 24u, 2u, 1u, "Hierarchy 2" },
		{ "tangents", 25u, 7u, 1u, "Tangents 7" },
		{ "reserved", 26u, 1u, 2u, "reserved bytes" },
		{ "a section's indices", sections + 0u, 7u, 4u, "section 0's indices" },
		{ "a section's vertices", sections + 20u + 12u, 6u, 4u, "section 1's vertices" },
		{ "a section's material", sections + 16u, 2u, 4u, "names material 2 of 2" },
		{ "a label's length", material0, 1000u, 4u, "material 0's label" },
		{ "a label's padding", label0 + 18u, 1u, 1u, "material 0's label" },
		{ "a label", label0, 'X', 1u, "no material: label" },
		{ "an alpha mode", alpha0, 3u, 1u, "alpha mode 3" },
		{ "a double-sided flag", alpha0 + 1u, 2u, 1u, "double-sided flag 2" },
		{ "a material's reserved bytes", alpha0 + 2u, 1u, 2u, "reserved bytes are out of range" },
		{ "a slot's mount path", alpha0 + 4u + 16u + 4u, 'x', 1u, "no mount path" },
		{ "a slot label's length", labelLength, 1000u, 4u, "material 0's slot 1 label does not fit" },
		{ "a slot label's padding", labelLength + 4u + labelBytes, 1u, 1u, "material 0's slot 1 label" },
		{ "a slot label", labelLength + 4u, 'x', 1u, "no image: label of a file" },
	};
	for (const SCase& malformed : cases)
	{
		SCOPED_TRACE(malformed.Name);
		std::vector<uint8> bytes = good;
		Poke(bytes, malformed.Offset, malformed.Value, malformed.Size);
		SModelIntermediate read;
		FString error;
		EXPECT_FALSE(ReadModelIntermediate(bytes, read, error));
		EXPECT_TRUE(error.Contains(malformed.Expected)) << error.CStr();
		EXPECT_FALSE(error.IsEmpty());
		EXPECT_TRUE(read.Materials.empty() && read.Sections.empty() && read.VertexBytes.empty()) << "nothing half read";
	}
	// One byte more than the counts give, and one less.
	for (const int32 delta : { 1, -1 })
	{
		std::vector<uint8> bytes = good;
		if (delta > 0)
		{
			bytes.push_back(0u);
		}
		else
		{
			bytes.pop_back();
		}
		SModelIntermediate read;
		FString error;
		EXPECT_FALSE(ReadModelIntermediate(bytes, read, error)) << delta;
		EXPECT_FALSE(error.IsEmpty());
	}
}

TEST(ModelIntermediateTest, TheWriterRefusesWhatTheReaderWouldAndWritesNothing)
{
	const auto refused = [] (const SIntermediate& Source, const char* Expected)
	{
		std::vector<uint8> bytes { 7u };
		FString error;
		EXPECT_FALSE(WriteModelIntermediate(
			Source.Settings, Source.Vertices, Source.Indices, Source.Sections, Source.Materials, bytes, &error))
			<< Expected;
		EXPECT_TRUE(error.Contains(Expected)) << error.CStr();
		EXPECT_EQ(bytes.size(), 1u) << "nothing appended";
	};
	SIntermediate source;
	source.Sections[1].IndexCount = 4u;
	refused(source, "section 1's indices");
	source = SIntermediate {};
	source.Sections[0].MaterialIndex = 2u;
	refused(source, "names material 2 of 2");
	source = SIntermediate {};
	source.Materials[0].Label = "mesh:#flat";
	refused(source, "no material: label");
	source = SIntermediate {};
	source.Materials[1].SlotMountPaths[3] = "textures/relative.png";
	refused(source, "no mount path");
	source = SIntermediate {};
	source.Settings.Hierarchy = static_cast<EModelHierarchy>(5);
	refused(source, "settings echo");
	source = SIntermediate {};
	source.Materials[0].SlotLabels[3] = "image:Нічия";   // a label of no file
	refused(source, "no image: label of a file");
	source = SIntermediate {};
	source.Materials[0].SlotLabels[0] = "variant:Srgb";   // a label of no embedded image
	refused(source, "no image: label of a file");
}

TEST(ModelIntermediateTest, V2IsV1WithAnEmptyLabelAfterEachSlotAndTheReaderRefusesV1)
{
	// Decision 47: an intermediate with no labels, its v1 form built by hand (the version word 1, no label field), is the v2
	// bytes minus a zero u32 after each slot's mount path; the reader refuses that v1 form by its version.
	SIntermediate source;
	for (SModelMaterial& material : source.Materials)
	{
		for (FString& label : material.SlotLabels)
		{
			label.Clear();
		}
	}
	const std::vector<uint8> v2 = source.Write();
	std::vector<uint8> v1(v2.begin(), v2.begin() + static_cast<ptrdiff_t>(ModelIntermediateHeaderBytes));
	PokeVector(v1, 4u, 1u);
	// Walk v2's materials as the reader does, copying all but each slot's label field.
	uint64 at = ModelIntermediateHeaderBytes + source.Vertices.size() * 72u + source.Indices.size() * 4u
		+ source.Sections.size() * ModelIntermediateSectionBytes;
	v1.insert(
		v1.end(), v2.begin() + static_cast<ptrdiff_t>(ModelIntermediateHeaderBytes),
		v2.begin() + static_cast<ptrdiff_t>(at));
	const auto text = [&] (bool bKeep)
	{
		const uint64 length = ReadCookedLe(v2, at, 4u);
		const uint64 end = at + 4u + length + (4u - length % 4u) % 4u;
		if (bKeep)
		{
			v1.insert(v1.end(), v2.begin() + static_cast<ptrdiff_t>(at), v2.begin() + static_cast<ptrdiff_t>(end));
		}
		else
		{
			EXPECT_EQ(length, 0u) << "an empty label is one zero u32";
		}
		at = end;
	};
	for (size_t m = 0u; m < source.Materials.size(); ++m)
	{
		text(true);                                                     // the material's label
		constexpr uint64 fixed = 4u + 16u + 8u + 12u + 4u + 4u + 16u;   // GltfIndex, the factors, the alpha block
		v1.insert(v1.end(), v2.begin() + static_cast<ptrdiff_t>(at), v2.begin() + static_cast<ptrdiff_t>(at + fixed));
		at += fixed;
		for (uint32 slot = 0u; slot < ModelMaterialSlotCount; ++slot)
		{
			text(true);    // the mount path
			text(false);   // the label
		}
	}
	EXPECT_EQ(at, v2.size());
	EXPECT_EQ(v1.size() + 4u * ModelMaterialSlotCount * source.Materials.size(), v2.size());
	SModelIntermediate read;
	FString error;
	EXPECT_FALSE(ReadModelIntermediate(v1, read, error));
	EXPECT_TRUE(error.Contains("intermediate version 1, this build reads 2")) << error.CStr();
	EXPECT_TRUE(read.Materials.empty());
	// The v2 bytes read as the source.
	ASSERT_TRUE(ReadModelIntermediate(v2, read, error)) << error.CStr();
	ASSERT_EQ(read.Materials.size(), source.Materials.size());
	for (size_t m = 0u; m < source.Materials.size(); ++m)
	{
		EXPECT_TRUE(read.Materials[m].IsStoredEqual(source.Materials[m])) << m;
	}
}
