// The migrations' material record (Graphics/Render/MaterialFields.h, MaterialApply.h; AssetManager-Design §14.1, §14.8;
// M9a decision 61, piece S0d). Invariants:
// - SMaterialFields{} is SMaterial{}'s record: ToMaterialFields(SMaterial{}) equals it in every member, so a default the
//   migrations compare over or a recording holds as SMaterial{} is SMaterialFields{} (and records the same text);
// - ToMaterialFields copies every member of the record from a payload, floats by their bits, and nothing else;
//   SwapMaterialFields exchanges exactly those members, so the record as a payload (v9 only) gives them back and keeps
//   SMaterial{}'s runtime state, and a payload swapped keeps its own;
// - the migrations' apply is the bridge's rule without the live object's state: over every single leaf, all and none, with
//   the asset's ids and with canonical ones, a texture that exists and one that does not, its record equals the record of
//   what the bridge's SMaterial apply gives, but for the name, which the bridge takes from the live file's stem when the
//   default has none and the record leaves as the default's.
#include <gtest/gtest.h>

#include <bit>
#include <chrono>
#include <filesystem>
#include <vector>

#include "Assets/AssetId.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/MaterialApply.h"
#include "Graphics/Render/MaterialData.h"
#include "Graphics/Render/MaterialFields.h"
#include "Graphics/Render/MaterialUseRecorder.h"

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
	return FString::Format("Name '{}'\nDiffuseAlbedo {}\nBaseColorTexturePath '{}'\nMetallic {}\nRoughness {}\n"
		"MetallicRoughnessTexturePath '{}'\nNormalTexturePath '{}'\nNormalScale {}\nOcclusionTexturePath '{}'\n"
		"OcclusionStrength {}\nEmissive {}\nEmissiveIntensity {}\nEmissiveTexturePath '{}'\nAlphaMode {}\nAlphaCutoff {}\n"
		"bDoubleSided {}\nSpecularFactor {}\nIor {}\nTransmission {}\nFlags {:#x}\nVertexShaderName '{}'\nPixelShaderName '{}'\n"
		"CullMode {}\nDepthFunc {}\nbDepthEnable {}\nbDepthWrite {}\nbAlphaBlend {}\n",
		F.Name, Bits(F.DiffuseAlbedo), F.BaseColorTexturePath, Bits(F.Metallic), Bits(F.Roughness), F.MetallicRoughnessTexturePath,
		F.NormalTexturePath, Bits(F.NormalScale), F.OcclusionTexturePath, Bits(F.OcclusionStrength), Bits(F.Emissive),
		Bits(F.EmissiveIntensity), F.EmissiveTexturePath, static_cast<uint32>(F.AlphaMode), Bits(F.AlphaCutoff), F.bDoubleSided,
		Bits(F.SpecularFactor), Bits(F.Ior), Bits(F.Transmission), F.Flags.Flags, F.VertexShaderName, F.PixelShaderName,
		static_cast<uint32>(F.CullMode), static_cast<uint32>(F.DepthFunc), F.bDepthEnable, F.bDepthWrite, F.bAlphaBlend);
}

// A record with every member away from its default (and from the payload's below).
SMaterialFields MakeRecord ()
{
	SMaterialFields f;
	f.Name = "Цегла";
	f.DiffuseAlbedo = SColor(0.5f, 0.25f, 0.125f, 0.75f);
	f.BaseColorTexturePath = "Текстури/Base.png";
	f.Metallic = 0.625f;
	f.Roughness = -0.0f;
	f.MetallicRoughnessTexturePath = "mr.png";
	f.NormalTexturePath = "n.png";
	f.NormalScale = 0.8f;
	f.OcclusionTexturePath = "ao.png";
	f.OcclusionStrength = 0.6f;
	f.Emissive = SColor(1.0f, 0.5f, 0.0f, 0.5f);
	f.EmissiveIntensity = 2.5f;
	f.EmissiveTexturePath = "e.png";
	f.AlphaMode = EAlphaMode::Mask;
	f.AlphaCutoff = 0.33f;
	f.bDoubleSided = true;
	f.SpecularFactor = 0.9f;
	f.Ior = 1.45f;
	f.Transmission = 0.1f;
	f.Flags << (EMaterialFlags::UseBaseColorTexture + true);
	f.VertexShaderName = "VertexShader";
	f.PixelShaderName = "PixelShader";
	f.CullMode = ELegacyCullMode::Back;
	f.DepthFunc = ELegacyCompareFunc::NotEqual;
	f.bDepthEnable = false;
	f.bDepthWrite = false;
	f.bAlphaBlend = true;
	return f;
}

// The payload with MakeRecord's values in the record's members, written member by member, and runtime state of its own.
SMaterial MakePayload ()
{
	SMaterial m;
	m.Name = "Цегла";
	m.DiffuseAlbedo = SColor(0.5f, 0.25f, 0.125f, 0.75f);
	m.BaseColorTexturePath = "Текстури/Base.png";
	m.Metallic = 0.625f;
	m.Roughness = -0.0f;
	m.MetallicRoughnessTexturePath = "mr.png";
	m.NormalTexturePath = "n.png";
	m.NormalScale = 0.8f;
	m.OcclusionTexturePath = "ao.png";
	m.OcclusionStrength = 0.6f;
	m.Emissive = SColor(1.0f, 0.5f, 0.0f, 0.5f);
	m.EmissiveIntensity = 2.5f;
	m.EmissiveTexturePath = "e.png";
	m.AlphaMode = EAlphaMode::Mask;
	m.AlphaCutoff = 0.33f;
	m.bDoubleSided = true;
	m.SpecularFactor = 0.9f;
	m.Ior = 1.45f;
	m.Transmission = 0.1f;
	m.Flags << (EMaterialFlags::UseBaseColorTexture + true);
	m.VertexShaderName = "VertexShader";
	m.PixelShaderName = "PixelShader";
	m.CullMode = ECullMode::Back;
	m.DepthFunc = ECompareFunc::NotEqual;
	m.bDepthEnable = false;
	m.bDepthWrite = false;
	m.bAlphaBlend = true;
	m.SourcePath = std::filesystem::path(FStringView("P:/Проєкт/Materials/Цегла.frtmat.yml").ToPath());
	m.LastWriteTime = std::filesystem::file_time_type(std::chrono::seconds(1234567));
	m.RuntimeIndex = 7u;
	m.Version = 77u;
	return m;
}

assets::SAssetId64 TextureId (uint64 N)
{
	return assets::SAssetId64 { 0x7000u + N };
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
	EXPECT_EQ(Describe(SMaterialFields {}), Describe(ToMaterialFields(SMaterial {})));
#if FRT_WITH_DEV_TOOLS
	EXPECT_EQ(FormatMaterialDefault(SMaterialFields {}), FormatMaterialDefault(SMaterial {}));
	EXPECT_FALSE(DiffMaterialFields(SMaterialFields {}, ToMaterialFields(SMaterial {})).has_value());
#endif
}

TEST(MaterialFieldsTest, ToMaterialFieldsCopiesEveryMemberAndTheSwapExchangesExactlyThose)
{
	const SMaterialFields record = MakeRecord();
	ASSERT_NE(Describe(record), Describe(SMaterialFields {})) << "every member away from its default";
	EXPECT_EQ(Describe(ToMaterialFields(MakePayload())), Describe(record));

	// The record as the payload a caller passes (v9 only): the members back, SMaterial{}'s runtime state.
	const SMaterial asPayload = record;
	EXPECT_EQ(Describe(ToMaterialFields(asPayload)), Describe(record));
	EXPECT_TRUE(asPayload.SourcePath.empty());
	EXPECT_EQ(asPayload.RuntimeIndex, SMaterial {}.RuntimeIndex);
	EXPECT_EQ(asPayload.Version, SMaterial {}.Version);

	// A swap with a payload: each gets the other's members; the payload keeps its own runtime state.
	SMaterial payload = MakePayload();
	SMaterialFields swapped;
	SwapMaterialFields(swapped, payload);
	EXPECT_EQ(Describe(swapped), Describe(record));
	EXPECT_EQ(Describe(ToMaterialFields(payload)), Describe(SMaterialFields {}));
	EXPECT_EQ(payload.SourcePath, MakePayload().SourcePath);
	EXPECT_TRUE(payload.LastWriteTime == MakePayload().LastWriteTime);
	EXPECT_EQ(payload.RuntimeIndex, 7u);
	EXPECT_EQ(payload.Version, 77u);
	SwapMaterialFields(swapped, payload);
	EXPECT_EQ(Describe(ToMaterialFields(payload)), Describe(record));
	EXPECT_EQ(Describe(swapped), Describe(SMaterialFields {}));
}

TEST(MaterialFieldsTest, TheMigrationsApplyIsTheBridgesRuleWithoutTheLiveObjectsState)
{
	const SMaterialData data = MakeData();
	const assets::SAssetId64 canonical[MaterialTextureCount] = { TextureId(11u), TextureId(12u), TextureId(13u), TextureId(14u),
		TextureId(15u) };
	std::vector<uint64> masks = { 0u, MaterialAllLeavesMask };
	for (uint32 leaf = 0u; leaf < MaterialLeafCount; ++leaf)
	{
		masks.push_back(uint64 { 1u } << leaf);
	}
	SMaterial unnamed = MakePayload();
	unnamed.Name.Clear();
	unnamed.bAlphaBlend = false;
	uint32 compared = 0u;
	for (const SMaterial& payload : { MakePayload(), unnamed })
	{
		const SMaterialFields defaults = ToMaterialFields(payload);
		for (const uint64 mask : masks)
		{
			for (const bool bCanonical : { false, true })
			{
				for (const bool bExists : { false, true })
				{
					const auto exists = [bExists] (assets::SAssetId64) { return bExists; };
					const std::span<const assets::SAssetId64> ids = bCanonical ? std::span<const assets::SAssetId64>(canonical)
						: std::span<const assets::SAssetId64>();
					SMaterial live = MakePayload();
					live.Version = 5u;
					ApplyMaterialData(data, mask, payload, exists, ids, live);
					SMaterialFields out = MakeRecord();
					ApplyMaterialData(data, mask, defaults, exists, ids, out);

					SMaterialFields expected = ToMaterialFields(live);
					EXPECT_EQ(expected.Name, payload.Name.IsEmpty() ? FString::FromPath(live.SourcePath.stem()) : payload.Name);
					EXPECT_EQ(out.Name, payload.Name) << "the record's name is the default's";
					expected.Name = out.Name;
					EXPECT_EQ(Describe(out), Describe(expected)) << FString::Format("mask {:#x}, canonical ids {}, exists {}", mask, bCanonical,
						bExists).CStr();
					EXPECT_EQ(live.Version, 6u);
					++compared;
				}
			}
		}
	}
	EXPECT_EQ(compared, 2u * (MaterialLeafCount + 2u) * 4u);

	// Directly: every leaf decided takes the asset's values (decided textures empty), the rest is the default's, and the
	// derived state follows.
	const SMaterialFields defaults = ToMaterialFields(unnamed);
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
