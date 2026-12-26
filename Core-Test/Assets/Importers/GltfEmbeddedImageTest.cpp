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
// - an unnamed image is `image:#0`, a '#' in its label, and builds the same way from Image:#0 (the cross-piece fix texture-1);
// - an image a Blender export writes is embedded only when it is a PNG or a JPEG (texture-3): Model.Blender's Translate, called
//   directly over a canned export, gives a written KTX2 no value and its slots no texture, with one warning, and its label
//   table flags neither of its images Embedded.
// Two glTF images of one URI (G's R3) are a Blender export's only (Model.Gltf's resolver never answers Embedded), and Blender
// 5.3's exporter writes none with frt_export.py's arguments (see piece M's result), so that shape stays G's direct test
// (GltfTranslateDirectTest.TwoImagesOfOneUriTheResolverHoldsEachGetTheirOwnValueAndLabel). Seen failing: see the case. Dev
// builds only (the build service is a dev tool); every wait bounded.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "Assets/Builders/ModelBuildTestSupport.h"
#include "Assets/DccFixtures.h"

#include "Assets/Pipeline/Builders/ModelIntermediate.h"
#include "Assets/Pipeline/Importers/BlenderTranslate.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Tools/ExternalTool.h"
#include "Assets/Tools/ToolLabelIndex.h"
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
		texels.insert(
			texels.end(),
			{
				static_cast<uint8>(16u * i), static_cast<uint8>(255u - 9u * i), static_cast<uint8>(40u + 7u * i),
				static_cast<uint8>(200u + i)
			});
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
	for (uint32 at = json.View().Find("\"buffer\":0"); at != FStringView::NotFound;
		at = json.View().Find("\"buffer\":0", at + 1u))
	{
		++views;
	}
	const FString name = ImageName.IsEmpty() ? FString() : FString::Format("\"name\":\"{}\",", ImageName);
	json = json.Replace(
		"{\"uri\":\"IMAGE\"}",
		FString::Format("{{{}\"bufferView\":{},\"mimeType\":\"image/png\"}}", name, views).View())
		.Replace(
			FString::Format("{{\"uri\":\"{}\",\"byteLength\":{}}}", desc.BufferUri, streamBytes).View(),
			FString::Format("{{\"byteLength\":{}}}", bin.size()).View())
		.Replace(
			"],\"accessors\":[",
			FString::Format(
				",{{\"buffer\":0,\"byteOffset\":{},\"byteLength\":{}}}],\"accessors\":[", imageOffset, Png.size())
				.View());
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
{};


/**
 * A build context for Model.Blender's Translate step directly (TranslateBlender): RunTool answers with Export, a canned result
 * of Blender's export, and no record answers any path; every report goes into Diagnostics. Nothing else is read.
 */
class CBlenderExportContext final : public IBuildContext
{
public:
	explicit CBlenderExportContext (SToolResult InExport)
		: Export(std::move(InExport))
	{
		Asset.Id = SAssetId { *SGuid::Parse("3b5d7f9a1c2e4f60b8a2c4e6f8a0b2c4"), 0u };
		Asset.Id64 = MakeAssetId64(Asset.Id);
		Asset.MountPath = FStringView("/Project/Кораблі/Ship.blend");
		Target.Rhi = "D3D12";
	}

	virtual std::span<const uint8> ReadSource () override
	{
		++OtherInputs;
		return {};
	}

	virtual EInputResult ReadInputFile (FStringView, std::vector<uint8>&) override
	{
		++OtherInputs;
		return EInputResult::Missing;
	}

	virtual EInputResult GetUpstream (const SAssetId&, FStringView, SBlobView&) override
	{
		++OtherInputs;
		return EInputResult::Missing;
	}

	virtual EInputResult GetConfig (FStringView, FStringView, FString&) override
	{
		++OtherInputs;
		return EInputResult::Missing;
	}

	virtual reflect::TypeId GetType (FStringView) override
	{
		++OtherInputs;
		return reflect::InvalidTypeId;
	}

	virtual SAssetId ResolvePath (FStringView, FStringView) override { return SAssetId {}; }
	virtual uint32 AddReference (const SAssetId&, EDepFlags, FStringView) override { return 0u; }
	virtual bool PeekForValidation (FStringView, std::vector<uint8>&) override { return false; }
	virtual void* AllocScratch (size_t, size_t) override { return nullptr; }
	virtual const STargetView& GetTarget () const override { return Target; }
	virtual void Report (const SDiagnostic& Diagnostic) override { Diagnostics.push_back(Diagnostic); }
	virtual bool IsCancelled () const override { return false; }
	virtual const SBuildAssetInfo& GetAsset () const override { return Asset; }

	virtual EInputResult GetIntermediate (FStringView, SBlobView& Out) override
	{
		++OtherInputs;
		Out = SBlobView {};
		return EInputResult::Missing;
	}

	virtual bool GetSubAssetRemap (FStringView, SAssetId& Out, EAssetTypeIndex& OutAssetType) override
	{
		Out = SAssetId {};
		OutAssetType = EAssetTypeIndex::Invalid;
		return false;
	}

	virtual EInputResult RunTool (const SToolRequest&, SToolResult& Out) override
	{
		++Runs;
		Out = Export;
		return EInputResult::Ok;
	}

	virtual bool HasTranslate () const override { return true; }

	SToolResult Export;
	SBuildAssetInfo Asset;
	STargetView Target;
	std::vector<SDiagnostic> Diagnostics;
	uint32 Runs = 0u;
	uint32 OtherInputs = 0u;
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
	ASSERT_EQ(Build(service, IdOf(FString::Format("{}#material:Body", GlbPath).View()), &failure), EEnsureResult::Ready)
		<< failure.CStr();
	const SAssetId64 imageId = IdOf(FString::Format("{}#image:Albedo", GlbPath).View());
	ASSERT_EQ(Build(service, imageId, &failure), EEnsureResult::Ready) << failure.CStr();
	const std::vector<std::vector<uint8>> values = ValuesOf(service, imageId);
	EndServices();

	// The material's slot names the model's own image; the Translate's values are the intermediate, then Image:Albedo.
	const std::optional<SBuildStateEntry> translate = TranslateEntryOf(GlbPath);
	ASSERT_TRUE(translate.has_value());
	ASSERT_EQ(
		translate->ValueNames, (std::vector<FString> { FString(ModelIntermediateValue), FString("Image:Albedo") }));
	const std::vector<uint8> bytes =
		ReadDdcValue(Ddc.GetRoot(), translate->Locations[0]).value_or(std::vector<uint8>());
	SModelIntermediate intermediate;
	FString error;
	ASSERT_TRUE(ReadModelIntermediate(bytes, intermediate, error)) << error.CStr();
	ASSERT_FALSE(intermediate.Materials.empty());
	EXPECT_EQ(
		intermediate.Materials[0].SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::BaseColor)], FString(GlbPath));
	EXPECT_EQ(
		intermediate.Materials[0].SlotLabels[static_cast<uint32>(EModelMaterialSlot::BaseColor)],
		FString("image:Albedo"));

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
	const std::vector<uint8> bytes =
		ReadDdcValue(Ddc.GetRoot(), translate->Locations[0]).value_or(std::vector<uint8>());
	SModelIntermediate intermediate;
	FString error;
	ASSERT_TRUE(ReadModelIntermediate(bytes, intermediate, error)) << error.CStr();
	ASSERT_FALSE(intermediate.Materials.empty());
	EXPECT_EQ(
		intermediate.Materials[0].SlotLabels[static_cast<uint32>(EModelMaterialSlot::BaseColor)], FString("image:#0"));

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

// An image a Blender export writes is an embedded image only when it is a PNG or a JPEG (M9c's cross-piece fix texture-3), as a
// glTF's own embedded image is: Model.Blender's Translate, called directly over a canned export - materials Hull (Hull.png, a
// PNG), and Sail and Mast, which both use Sail.ktx2 (a KTX2's bytes: a packed .ktx2, which the exporter writes as it is and a
// texture's KHR_texture_basisu names) - writes Image:Hull and no value for Sail.ktx2, whose slots name no texture, with one
// warning for that image whatever its uses; and its label table, which Analyze serves, flags image:Hull Embedded and neither
// image of Sail.ktx2, so no Texture build is named for them. (Seen failing at 290572ee: the step wrote Image:#1 and Image:#2,
// the KTX2's bytes, which a Texture build would fail on, and warned of nothing.)
TEST_F(GltfEmbeddedImageTest, ABlenderExportsWrittenImageThatIsNoPngOrJpegIsNoEmbeddedImageAndWarnsOnce)
{
	constexpr FStringView ShipPath = "/Project/Кораблі/Ship.blend";
	SGltfDesc desc;
	desc.BufferUri = "export.bin";
	desc.Materials.resize(3u);
	desc.Materials[0].Name = "Hull";
	desc.Materials[0].BaseColorUri = "Hull.png";
	desc.Materials[1].Name = "Sail";
	desc.Materials[1].BaseColorUri = "Sail.ktx2";
	desc.Materials[2].Name = "Mast";
	desc.Materials[2].BaseColorUri = "Sail.ktx2";
	for (int32 material = 0; material < 3; ++material)
	{
		desc.Meshes.push_back({ MakeQuad(2.0f * static_cast<float>(material), 1.0f, material) });
	}
	std::vector<uint8> buffer;
	const FString json =
		WriteGltfJson(desc, buffer).Replace("{\"uri\":\"Hull.png\"}", "{\"name\":\"Hull\",\"uri\":\"Hull.png\"}");
	SToolResult exported;
	exported.Files.push_back(SToolFile {
		FString(BlenderExportFileName),
		std::vector<uint8>(json.View().AsBytes().begin(), json.View().AsBytes().end())
	});
	exported.Files.push_back(SToolFile { FString("export.bin"), buffer });
	const std::vector<uint8> hull = test::MakePng(ImageSide, ImageSide, MakeTexels());
	exported.Files.push_back(SToolFile { FString("Hull.png"), hull });
	std::vector<uint8> ktx2 { 0xABu, 'K', 'T', 'X', ' ', '2', '0', 0xBBu, 0x0Du, 0x0Au, 0x1Au, 0x0Au };
	ktx2.resize(96u, uint8 { 0u });
	exported.Files.push_back(SToolFile { FString("Sail.ktx2"), ktx2 });

	CBlenderExportContext context(exported);
	SBuildOutputs outputs;
	ASSERT_EQ(TranslateBlender(context, SResolvedSettings {}, outputs), EBuildResult::Ok);
	EXPECT_EQ(context.Runs, 1u);
	EXPECT_EQ(context.OtherInputs, 0u);
	std::vector<FString> names;
	for (const SBuildOutputValue& value : outputs.Values)
	{
		names.push_back(value.Name);
	}
	EXPECT_EQ(
		names,
		(std::vector<FString> { FString(ModelIntermediateValue), FString("Image:Hull"), FString(ToolLabelsValueName) }))
		<< "no value of the KTX2's bytes";
	ASSERT_EQ(context.Diagnostics.size(), 1u) << "one warning for the image, not one per use";
	EXPECT_EQ(context.Diagnostics[0].Severity, ESeverity::Warning);
	EXPECT_TRUE(
		context.Diagnostics[0].Message.Contains("'Sail.ktx2'")
		&& context.Diagnostics[0].Message.Contains("no PNG or JPEG"))
		<< context.Diagnostics[0].Message.CStr();

	// The slots: Hull names the model's own image:Hull; Sail and Mast (and the default material) name no texture.
	const auto valueOf = [&outputs] (FStringView Name) -> const std::vector<uint8>*
	{
		const auto found = std::find_if(
			outputs.Values.begin(), outputs.Values.end(),
			[Name] (const SBuildOutputValue& Value) { return Value.Name == Name; });
		return found != outputs.Values.end() ? &found->Bytes : nullptr;
	};
	ASSERT_NE(valueOf(ModelIntermediateValue), nullptr);
	SModelIntermediate intermediate;
	FString error;
	ASSERT_TRUE(ReadModelIntermediate(*valueOf(ModelIntermediateValue), intermediate, error)) << error.CStr();
	ASSERT_EQ(intermediate.Materials.size(), 4u) << "Hull, Sail, Mast and Assimp's default";
	constexpr uint32 baseColor = static_cast<uint32>(EModelMaterialSlot::BaseColor);
	for (const SModelMaterial& material : intermediate.Materials)
	{
		const bool bHull = material.Label == FStringView("material:Hull");
		EXPECT_EQ(material.SlotMountPaths[baseColor], bHull ? FString(ShipPath) : FString()) << material.Label.CStr();
		EXPECT_EQ(material.SlotLabels[baseColor], bHull ? FString("image:Hull") : FString()) << material.Label.CStr();
	}

	// The label table: image:Hull Embedded, the two images of Sail.ktx2 not.
	ASSERT_NE(valueOf(ToolLabelsValueName), nullptr);
	SAnalyzeResult labels;
	std::vector<SBlenderLabelInput> inputs;
	ASSERT_TRUE(ReadBlenderLabels(*valueOf(ToolLabelsValueName), ShipPath, labels, inputs, &error)) << error.CStr();
	uint32 images = 0u;
	for (const SSubEntryDecl& sub : labels.SubEntries)
	{
		if (sub.Label.View().StartsWith("image:"))
		{
			++images;
			EXPECT_EQ(HasAnyFlags(sub.Flags, ERecordFlags::Embedded), sub.Label == FStringView("image:Hull"))
				<< sub.Label.CStr();
		}
	}
	EXPECT_EQ(images, 3u);
}
#endif
