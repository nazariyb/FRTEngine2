// An embedded glTF image a built material uses builds as a texture (AssetManager-Design §7.1, §11.1; M9c decisions 45-47, piece
// M's end-to-end case of piece G's code): a .glb written here - a quad, its material Body whose base colour is the image Albedo,
// a PNG (DccFixtures' MakePng) in a buffer view of the GLB's BIN chunk - in a scratch project over the real registry and build
// service (CModelProjectTest; its own DDC). Invariants:
// - Analyze flags the image's entry Embedded (a buffer view a built material uses), and the record names a Texture build for
//   it;
// - the Translate's intermediate gives the material's base-colour slot the model's own image:Albedo (FRMI v2: its mount path
//   and that label), and writes the image's bytes as the value Image:Albedo;
// - the texture builds from that value in the colour space of its first use, Srgb (a base colour), and its mip 0 reads back
//   exactly the PNG's pixels;
// - an unnamed image is `image:#0`, a '#' in its label, and builds the same way from Image:#0 (the cross-piece fix texture-1).
// Two glTF images of one URI (G's R3) are a Blender export's only (Model.Gltf's resolver never answers Embedded), and Blender
// 5.3's exporter writes none with frt_export.py's arguments (see piece M's result), so that shape stays G's direct test
// (GltfTranslateDirectTest.TwoImagesOfOneUriTheResolverHoldsEachGetTheirOwnValueAndLabel). Seen failing: see the case. Dev
// builds only (the build service is a dev tool); every wait bounded.
#include <gtest/gtest.h>

#include <cstring>
#include <optional>
#include <span>
#include <vector>

#include "TestCommon.h"
#include "Assets/Builders/ModelBuildTestSupport.h"
#include "Assets/DccFixtures.h"

#include "Assets/Pipeline/Builders/ModelIntermediate.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Types/TextureTypes.h"
#include "BuildConfig.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::models;


#if FRT_WITH_DEV_TOOLS
namespace
{
constexpr FStringView GlbRelative = "Моделі/Вбудоване.glb";
constexpr FStringView GlbPath = "/Project/Моделі/Вбудоване.glb";
constexpr uint32 ImageSide = 4u;

void AppendLe32 (std::vector<uint8>& Out, uint32 Value)
{
	for (uint32 i = 0u; i < 4u; ++i)
	{
		Out.push_back(static_cast<uint8>(Value >> (8u * i)));
	}
}

// A 4x4 image whose every texel differs, RGBA8.
std::vector<uint8> MakeTexels ()
{
	std::vector<uint8> texels;
	for (uint32 i = 0u; i < ImageSide * ImageSide; ++i)
	{
		texels.insert(texels.end(), { static_cast<uint8>(16u * i), static_cast<uint8>(255u - 9u * i), static_cast<uint8>(40u + 7u * i), static_cast<uint8>(200u + i) });
	}
	return texels;
}

/**
 * A .glb of one quad drawn with material Body, whose base colour is the image ImageName (none when empty: its label is then
 * `image:#0`): Png in a buffer view of the BIN chunk, after the quad's streams (WriteGltfJson's), with mimeType image/png. The
 * JSON chunk is WriteGltfJson's with its buffer's uri dropped (a GLB's buffer 0 is its BIN chunk) and the image an embedded one.
 */
std::vector<uint8> MakeGlb (std::span<const uint8> Png, FStringView ImageName = "Albedo")
{
	SGltfDesc desc;
	desc.Materials.resize(1u);
	desc.Materials[0].Name = "Body";
	desc.Materials[0].BaseColorUri = "IMAGE";
	desc.Meshes.push_back({ MakeQuad(0.0f, 1.0f, 0) });
	std::vector<uint8> bin;
	FString json = WriteGltfJson(desc, bin);
	const size_t streamBytes = bin.size();   // the buffer's byteLength WriteGltfJson wrote
	while (bin.size() % 4u != 0u)
	{
		bin.push_back(0u);
	}
	const size_t imageOffset = bin.size();
	bin.insert(bin.end(), Png.begin(), Png.end());
	while (bin.size() % 4u != 0u)
	{
		bin.push_back(0u);
	}
	uint32 views = 0u;   // the image's buffer view comes after the streams' (one "buffer":0 each)
	for (uint32 at = json.View().Find("\"buffer\":0"); at != FStringView::NotFound; at = json.View().Find("\"buffer\":0", at + 1u))
	{
		++views;
	}
	const FString name = ImageName.IsEmpty() ? FString() : FString::Format("\"name\":\"{}\",", ImageName);
	json = json.Replace("{\"uri\":\"IMAGE\"}", FString::Format("{{{}\"bufferView\":{},\"mimeType\":\"image/png\"}}", name, views).View())
		.Replace(FString::Format("{{\"uri\":\"{}\",\"byteLength\":{}}}", desc.BufferUri, streamBytes).View(), FString::Format("{{\"byteLength\":{}}}", bin.size()).View())
		.Replace("],\"accessors\":[", FString::Format(",{{\"buffer\":0,\"byteOffset\":{},\"byteLength\":{}}}],\"accessors\":[", imageOffset, Png.size()).View());
	std::vector<uint8> chunk(json.View().AsBytes().begin(), json.View().AsBytes().end());
	while (chunk.size() % 4u != 0u)
	{
		chunk.push_back(' ');
	}
	std::vector<uint8> glb { 'g', 'l', 'T', 'F' };
	AppendLe32(glb, 2u);
	AppendLe32(glb, static_cast<uint32>(12u + 8u + chunk.size() + 8u + bin.size()));
	AppendLe32(glb, static_cast<uint32>(chunk.size()));
	glb.insert(glb.end(), { 'J', 'S', 'O', 'N' });
	glb.insert(glb.end(), chunk.begin(), chunk.end());
	AppendLe32(glb, static_cast<uint32>(bin.size()));
	glb.insert(glb.end(), { 'B', 'I', 'N', 0u });
	glb.insert(glb.end(), bin.begin(), bin.end());
	return glb;
}

class GltfEmbeddedImageTest : public CModelProjectTest
{
};
}


// The .glb's embedded image: flagged Embedded, the material's slot names it, its value is the PNG's bytes, and its texture
// builds in Srgb with mip 0 exactly the PNG's texels. (Seen failing with every used image's colour space Linear in
// GltfUsedImages: the header's ColorSpace was Linear.)
TEST_F(GltfEmbeddedImageTest, AGlbsEmbeddedImageBuildsAsItsMaterialsTextureWithThePngsTexelsInSrgb)
{
	const std::vector<uint8> texels = MakeTexels();
	const std::vector<uint8> png = test::MakePng(ImageSide, ImageSide, texels);
	WriteBytes(GlbRelative, MakeGlb(png));
	StartRegistry();
	{
		const CRegistryView& view = Registry->Live();
		const std::optional<SRecordId> image = view.FindByPath(FString::Format("{}#image:Albedo", GlbPath).View());
		ASSERT_TRUE(image.has_value());
		SAssetData data;
		ASSERT_TRUE(view.GetRecord(*image, data));
		EXPECT_TRUE(HasAnyFlags(data.Flags, ERecordFlags::Embedded)) << "a buffer view a built material uses";
	}

	CBuildService& service = MakeService();
	FString failure;
	ASSERT_EQ(Build(service, IdOf(FString::Format("{}#material:Body", GlbPath).View()), &failure), EEnsureResult::Ready) << failure.CStr();
	const SAssetId64 imageId = IdOf(FString::Format("{}#image:Albedo", GlbPath).View());
	ASSERT_EQ(Build(service, imageId, &failure), EEnsureResult::Ready) << failure.CStr();
	const std::vector<std::vector<uint8>> values = ValuesOf(service, imageId);
	EndServices();

	// The material's slot names the model's own image; the Translate's values are the intermediate, then Image:Albedo.
	const std::optional<SBuildStateEntry> translate = TranslateEntryOf(GlbPath);
	ASSERT_TRUE(translate.has_value());
	ASSERT_EQ(translate->ValueNames, (std::vector<FString> { FString(ModelIntermediateValue), FString("Image:Albedo") }));
	const std::vector<uint8> bytes = ReadDdcValue(Ddc.GetRoot(), translate->Locations[0]).value_or(std::vector<uint8>());
	SModelIntermediate intermediate;
	FString error;
	ASSERT_TRUE(ReadModelIntermediate(bytes, intermediate, error)) << error.CStr();
	ASSERT_FALSE(intermediate.Materials.empty());
	EXPECT_EQ(intermediate.Materials[0].SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::BaseColor)], FString(GlbPath));
	EXPECT_EQ(intermediate.Materials[0].SlotLabels[static_cast<uint32>(EModelMaterialSlot::BaseColor)], FString("image:Albedo"));

	// The texture: Srgb, the PNG's size, mip 0 its texels.
	ASSERT_FALSE(values.empty());
	SCookedTexture header;
	ASSERT_TRUE(ReadCookedTextureHeader(values[0], header, error)) << error.CStr();
	EXPECT_EQ(header.ColorSpace, ETextureColorSpace::Srgb) << "the colour space of its first use, a base colour";
	EXPECT_EQ(header.Format, ETextureFormat::Rgba8Unorm);
	EXPECT_EQ(header.Width, ImageSide);
	EXPECT_EQ(header.Height, ImageSide);
	STexturePlan plan;
	ASSERT_TRUE(PlanTextureChunks(header.Width, header.Height, header.GetMipCount(), plan));
	ASSERT_EQ(values.size(), plan.Chunks.size() + 1u);
	std::vector<std::span<const uint8>> bulk;
	for (size_t i = 1u; i < values.size(); ++i)
	{
		bulk.emplace_back(values[i]);
	}
	std::vector<uint8> mip0;
	ASSERT_TRUE(ReadTextureMipTight(plan, 0u, bulk, mip0));
	EXPECT_EQ(mip0, texels) << "mip 0 is the PNG's texels, unconverted";
}

// An unnamed image (M9c's cross-piece fix texture-1), common in GLBs other tools write: its label is `image:#0` (GltfLabels.cpp's
// CLabelSet), a '#' in it, and its texture builds through the service all the same, from the value Image:#0, in Srgb, with mip 0
// the PNG's texels. (Seen failing at 290572ee, whose Texture step took '0' for its label: "sub-asset '0' is no variant".)
TEST_F(GltfEmbeddedImageTest, AnUnnamedEmbeddedImageIsImageHash0AndBuildsThroughTheService)
{
	const std::vector<uint8> texels = MakeTexels();
	const std::vector<uint8> png = test::MakePng(ImageSide, ImageSide, texels);
	WriteBytes(GlbRelative, MakeGlb(png, FStringView()));
	StartRegistry();
	const FString imagePath = FString::Format("{}#image:#0", GlbPath);
	{
		const CRegistryView& view = Registry->Live();
		const std::optional<SRecordId> image = view.FindByPath(imagePath.View());
		ASSERT_TRUE(image.has_value());
		SAssetData data;
		ASSERT_TRUE(view.GetRecord(*image, data));
		EXPECT_TRUE(HasAnyFlags(data.Flags, ERecordFlags::Embedded)) << "a buffer view a built material uses";
	}

	CBuildService& service = MakeService();
	FString failure;
	const SAssetId64 imageId = IdOf(imagePath.View());
	ASSERT_EQ(Build(service, imageId, &failure), EEnsureResult::Ready) << failure.CStr();
	const std::vector<std::vector<uint8>> values = ValuesOf(service, imageId);
	EndServices();

	const std::optional<SBuildStateEntry> translate = TranslateEntryOf(GlbPath);
	ASSERT_TRUE(translate.has_value());
	ASSERT_EQ(translate->ValueNames, (std::vector<FString> { FString(ModelIntermediateValue), FString("Image:#0") }));
	const std::vector<uint8> bytes = ReadDdcValue(Ddc.GetRoot(), translate->Locations[0]).value_or(std::vector<uint8>());
	SModelIntermediate intermediate;
	FString error;
	ASSERT_TRUE(ReadModelIntermediate(bytes, intermediate, error)) << error.CStr();
	ASSERT_FALSE(intermediate.Materials.empty());
	EXPECT_EQ(intermediate.Materials[0].SlotLabels[static_cast<uint32>(EModelMaterialSlot::BaseColor)], FString("image:#0"));

	ASSERT_FALSE(values.empty());
	SCookedTexture header;
	ASSERT_TRUE(ReadCookedTextureHeader(values[0], header, error)) << error.CStr();
	EXPECT_EQ(header.ColorSpace, ETextureColorSpace::Srgb) << "the colour space of its first use, a base colour";
	EXPECT_EQ(header.Width, ImageSide);
	EXPECT_EQ(header.Height, ImageSide);
	STexturePlan plan;
	ASSERT_TRUE(PlanTextureChunks(header.Width, header.Height, header.GetMipCount(), plan));
	ASSERT_EQ(values.size(), plan.Chunks.size() + 1u);
	std::vector<std::span<const uint8>> bulk;
	for (size_t i = 1u; i < values.size(); ++i)
	{
		bulk.emplace_back(values[i]);
	}
	std::vector<uint8> mip0;
	ASSERT_TRUE(ReadTextureMipTight(plan, 0u, bulk, mip0));
	EXPECT_EQ(mip0, texels) << "mip 0 is the PNG's texels, unconverted";
}
#endif
