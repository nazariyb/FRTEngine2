// The migrations' material record (Graphics/Render/MaterialFields.h, MaterialApply.h; AssetManager-Design §14.1, §14.8;
// M9a decisions 4, 40, 61; pieces S0d, then R9b). Invariants:
// - SMaterialFields{} is SMaterial{}'s record: ToMaterialFields(SMaterial{}) equals it in every member, so a default the
//   migrations compare over or a recording holds as SMaterial{} is SMaterialFields{} (and records the same text);
// - ToMaterialFields copies the payload's authored factors, name and Flags, floats by their bits, and writes each texture
//   field as the catalog names its id (a null id, or no catalog: the empty string); the shader and raster members keep
//   the record's defaults (the payload has none since module ABI 10);
// - the payload apply is the record's rule over SMaterialFields{}: over every single leaf, all and none, with the asset's
//   ids and with canonical ones, a texture that exists and one that does not, the record of the payload it gives equals
//   the record the fields form gives over the empty default, its texture fields the ids' names.
#include <gtest/gtest.h>

#include <bit>
#include <optional>
#include <vector>

#include "Assets/AssetId.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/Catalog/CatalogView.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/MaterialApply.h"
#include "Graphics/Render/MaterialData.h"
#include "Graphics/Render/MaterialFields.h"
#include "Graphics/Render/MaterialUseReader.h"

using namespace frt;
using namespace frt::graphics;


namespace
{
FString Bits (float Value)
{
	return FString::Format("{:08x}", std::bit_cast<uint32>(Value));
}

FString Bits (const SColor& Color)
{
	return FString::Format("{} {} {} {}", Bits(Color.R), Bits(Color.G), Bits(Color.B), Bits(Color.A));
}

// Every member of the record as one text (floats by their bits): two records are equal exactly when their texts are.
FString Describe (const SMaterialFields& F)
{
	return FString::Format(
		"Name '{}'\nDiffuseAlbedo {}\nBaseColorTexturePath '{}'\nMetallic {}\nRoughness {}\n"
		"MetallicRoughnessTexturePath '{}'\nNormalTexturePath '{}'\nNormalScale {}\nOcclusionTexturePath '{}'\n"
		"OcclusionStrength {}\nEmissive {}\nEmissiveIntensity {}\nEmissiveTexturePath '{}'\nAlphaMode {}\nAlphaCutoff {}\n"
		"bDoubleSided {}\nSpecularFactor {}\nIor {}\nTransmission {}\nFlags {:#x}\nVertexShaderName '{}'\nPixelShaderName '{}'\n"
		"CullMode {}\nDepthFunc {}\nbDepthEnable {}\nbDepthWrite {}\nbAlphaBlend {}\n",
		F.Name, Bits(F.DiffuseAlbedo), F.BaseColorTexturePath, Bits(F.Metallic), Bits(F.Roughness),
		F.MetallicRoughnessTexturePath, F.NormalTexturePath, Bits(F.NormalScale), F.OcclusionTexturePath,
		Bits(F.OcclusionStrength), Bits(F.Emissive), Bits(F.EmissiveIntensity), F.EmissiveTexturePath,
		static_cast<uint32>(F.AlphaMode), Bits(F.AlphaCutoff), F.bDoubleSided, Bits(F.SpecularFactor), Bits(F.Ior),
		Bits(F.Transmission), F.Flags.Flags, F.VertexShaderName, F.PixelShaderName, static_cast<uint32>(F.CullMode),
		static_cast<uint32>(F.DepthFunc), F.bDepthEnable, F.bDepthWrite, F.bAlphaBlend);
}

// The expected record of a payload with every authored field set away from its default.
SMaterialFields MakeRecord ()
{
	SMaterialFields f;
	f.Name = "Цегла";
	f.DiffuseAlbedo = SColor(0.5f, 0.25f, 0.125f, 0.75f);
	f.BaseColorTexturePath = "/Project/Текстури/Base.png";
	f.Metallic = 0.625f;
	f.Roughness = -0.0f;
	f.MetallicRoughnessTexturePath = "/Project/mr.png";
	f.NormalTexturePath = "/Project/n.png";
	f.NormalScale = 0.8f;
	f.OcclusionTexturePath = "/Project/ao.png";
	f.OcclusionStrength = 0.6f;
	f.Emissive = SColor(1.0f, 0.5f, 0.0f, 0.5f);
	f.EmissiveIntensity = 2.5f;
	f.EmissiveTexturePath = "/Project/e.png";
	f.AlphaMode = EAlphaMode::Mask;
	f.AlphaCutoff = 0.33f;
	f.bDoubleSided = true;
	f.SpecularFactor = 0.9f;
	f.Ior = 1.45f;
	f.Transmission = 0.1f;
	f.Flags << (EMaterialFlags::UseBaseColorTexture + true);
	return f;
}

assets::SAssetId64 TextureId (uint64 N)
{
	return assets::SAssetId64 { 0x7000u + N };
}


class CTextureCatalog final : public assets::ICatalog
{
public:
	virtual assets::SAssetId64 ResolveAlias (assets::SAssetId64 Id) const override { return Id; }
	virtual std::optional<assets::SCatalogEntry> Find (assets::SAssetId64) const override { return std::nullopt; }

	virtual void ForEachHardDependency (assets::SAssetId64, TFunctionRef<void(assets::SAssetId64, bool)>) const override
	{}

	virtual std::optional<assets::SAssetId64> ResolvePath (FStringView) const override { return std::nullopt; }

	virtual std::optional<assets::SAssetId64> ResolvePrimary (FStringView, FStringView) const override
	{
		return std::nullopt;
	}

	virtual std::optional<assets::SAssetId64> ResolveRow (assets::SAssetId64, FStringView) const override
	{
		return std::nullopt;
	}

	virtual bool IsInitialScanComplete () const override { return true; }

	virtual void GetDebugName (assets::SAssetId64 Id, FString& Out) const override
	{
		switch (Id.Value)
		{
			case 0x700bu: Out += "/Project/Текстури/Base.png"; break;
			case 0x700cu: Out += "/Project/mr.png"; break;
			case 0x700du: Out += "/Project/n.png"; break;
			case 0x700eu: Out += "/Project/ao.png"; break;
			case 0x700fu: Out += "/Project/e.png"; break;
			default: ADD_FAILURE() << "Unexpected texture id " << Id.Value; break;
		}
	}

	// ToMaterialFields names a texture by its mount path alone: no persistent id is asked for.
	virtual std::optional<assets::SAssetId> FindAssetId (assets::SAssetId64) const override { return std::nullopt; }

	virtual bool ForEachBundleMember (
		assets::SAssetId64,
		FStringView,
		TFunctionRef<void(assets::SAssetId64)>) const override
	{
		return false;
	}

	virtual void ForEachPrimary (FStringView, TFunctionRef<void(FStringView, assets::SAssetId64)>) const override {}
	virtual bool GetPrimaryId (assets::SAssetId64, assets::SPrimaryAssetId&) const override { return false; }

	virtual const assets::SCatalogView* GetView () const override
	{
		static const assets::SCatalogView empty;
		return &empty;
	}
};


// This payload supplies the authored fields of MakeRecord.
SMaterial MakePayload ()
{
	SMaterial m;
	m.Name = "Цегла";
	m.DiffuseAlbedo = SColor(0.5f, 0.25f, 0.125f, 0.75f);
	m.BaseColorTexture.Id = TextureId(11u);
	m.Metallic = 0.625f;
	m.Roughness = -0.0f;
	m.MetallicRoughnessTexture.Id = TextureId(12u);
	m.NormalTexture.Id = TextureId(13u);
	m.NormalScale = 0.8f;
	m.OcclusionTexture.Id = TextureId(14u);
	m.OcclusionStrength = 0.6f;
	m.Emissive = SColor(1.0f, 0.5f, 0.0f, 0.5f);
	m.EmissiveIntensity = 2.5f;
	m.EmissiveTexture.Id = TextureId(15u);
	m.AlphaMode = EAlphaMode::Mask;
	m.AlphaCutoff = 0.33f;
	m.bDoubleSided = true;
	m.SpecularFactor = 0.9f;
	m.Ior = 1.45f;
	m.Transmission = 0.1f;
	m.Flags << (EMaterialFlags::UseBaseColorTexture + true);
	return m;
}

// Every leaf away from its C++ default and from MakePayload's, each texture a distinct id.
SMaterialData MakeData ()
{
	SMaterialData data;
	data.Albedo.Color = SColor(0.25f, 0.5f, 0.75f, 0.875f);
	data.Albedo.Texture.Id = TextureId(1u);
	data.Metallic = 0.375f;
	data.Roughness = 0.125f;
	data.Emissive.Color = SColor(1.0f, 0.25f, 0.25f, 1.0f);
	data.Emissive.Intensity = 3.0f;
	data.Emissive.Texture.Id = TextureId(2u);
	data.MetallicRoughnessTexture.Id = TextureId(3u);
	data.Normal.Texture.Id = TextureId(4u);
	data.Normal.Scale = 0.5f;
	data.Occlusion.Texture.Id = TextureId(5u);
	data.Occlusion.Strength = 0.75f;
	data.Alpha.Mode = EAlphaMode::Blend;
	data.Alpha.Cutoff = 0.25f;
	data.bDoubleSided = false;
	data.Specular.Factor = 0.5f;
	data.Specular.Ior = 1.25f;
	data.Specular.Transmission = 0.375f;
	return data;
}
}


TEST(MaterialFieldsTest, TheDefaultRecordIsTheRecordOfTheDefaultPayload)
{
	EXPECT_EQ(Describe(SMaterialFields {}), Describe(ToMaterialFields(SMaterial {}, nullptr)));
#if FRT_WITH_DEV_TOOLS
	EXPECT_EQ(
		FormatMaterialDefault(SMaterialFields {}), FormatMaterialDefault(ToMaterialFields(SMaterial {}, nullptr)));
	EXPECT_FALSE(DiffMaterialFields(SMaterialFields {}, ToMaterialFields(SMaterial {}, nullptr)).has_value());
#endif
}

TEST(MaterialFieldsTest, ToMaterialFieldsCopiesAuthoredFieldsAndResolvesTextureIds)
{
	const CTextureCatalog catalog;
	SMaterial payload = MakePayload();
	SMaterialFields expected = MakeRecord();
	EXPECT_EQ(Describe(ToMaterialFields(payload, &catalog)), Describe(expected));

	payload.NormalTexture = {};
	expected.NormalTexturePath.Clear();
	EXPECT_EQ(Describe(ToMaterialFields(payload, &catalog)), Describe(expected));

	expected.BaseColorTexturePath.Clear();
	expected.MetallicRoughnessTexturePath.Clear();
	expected.OcclusionTexturePath.Clear();
	expected.EmissiveTexturePath.Clear();
	EXPECT_EQ(Describe(ToMaterialFields(payload, nullptr)), Describe(expected));
}

TEST(MaterialFieldsTest, TheRecordAndPayloadApplyAgreeOverTheEmptyDefault)
{
	const SMaterialData data = MakeData();
	const assets::SAssetId64 canonical[MaterialTextureCount] = {
		TextureId(11u), TextureId(12u), TextureId(13u), TextureId(14u), TextureId(15u)
	};
	std::vector<uint64> masks = { 0u, MaterialAllLeavesMask };
	for (uint32 leaf = 0u; leaf < MaterialLeafCount; ++leaf)
	{
		masks.push_back(uint64 { 1u } << leaf);
	}
	const SMaterialFields empty;
	uint32 compared = 0u;
	for (const uint64 mask : masks)
	{
		for (const bool bCanonical : { false, true })
		{
			for (const bool bExists : { false, true })
			{
				const auto exists = [bExists] (assets::SAssetId64) { return bExists; };
				const std::span<const assets::SAssetId64> ids =
					bCanonical ? std::span<const assets::SAssetId64>(canonical) : std::span<const assets::SAssetId64>();
				SMaterial live = MakePayload();
				ApplyMaterialData(data, mask, exists, ids, empty.Name.View(), live);
				SMaterialFields out = MakeRecord();
				ApplyMaterialData(data, mask, empty, exists, ids, out);
				SMaterialFields projected = ToMaterialFields(live, nullptr);
				EXPECT_FALSE(projected.bAlphaBlend);
				EXPECT_EQ(out.bAlphaBlend, out.AlphaMode == EAlphaMode::Blend);
				projected.bAlphaBlend = out.bAlphaBlend;
				EXPECT_EQ(Describe(out), Describe(projected))
					<< FString::Format("mask {:#x}, canonical ids {}, exists {}", mask, bCanonical, bExists).CStr();
				++compared;
			}
		}
	}
	EXPECT_EQ(compared, (MaterialLeafCount + 2u) * 4u);

	// The record form also accepts a legacy caller default.
	SMaterialFields defaults = MakeRecord();
	defaults.VertexShaderName = "VertexShader";
	defaults.CullMode = ELegacyCullMode::Back;
	SMaterialFields all;
	ApplyMaterialData(data, MaterialAllLeavesMask, defaults, [] (assets::SAssetId64) { return true; }, {}, all);
	EXPECT_EQ(Bits(all.DiffuseAlbedo), Bits(data.Albedo.Color));
	EXPECT_TRUE(all.BaseColorTexturePath.IsEmpty());
	EXPECT_TRUE(all.NormalTexturePath.IsEmpty());
	EXPECT_EQ(Bits(all.Roughness), Bits(data.Roughness));
	EXPECT_EQ(all.AlphaMode, EAlphaMode::Blend);
	EXPECT_TRUE(all.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));
	EXPECT_TRUE(all.bAlphaBlend) << "a blend mode";
	EXPECT_EQ(all.VertexShaderName, "VertexShader");
	EXPECT_EQ(all.CullMode, ELegacyCullMode::Back);
	SMaterialFields none;
	ApplyMaterialData(data, 0u, defaults, [] (assets::SAssetId64) { return false; }, {}, none);
	SMaterialFields expected = defaults;
	expected.Flags << (EMaterialFlags::UseBaseColorTexture + true);   // the default's base colour string
	EXPECT_EQ(Describe(none), Describe(expected));
}
