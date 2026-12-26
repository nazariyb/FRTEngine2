// The apply rule and the field compare (Graphics/Render/MaterialApply.h; AssetManager-Design §14.1; M7 decisions 4, 10,
// 12, 36; M8 decision 11; M9a decisions 4, 61; pieces R7a, S0d, R9b). Invariants:
// - the fields form (the migrations' and V1's record) recomputes from scratch: every authored field the mask does not
//   decide is the default's (a key deleted from a file falls back to the caller's default), every decided leaf is the
//   asset's - each bit alone, all bits, none - and a decided texture field is empty (since M8 its texture is the id), a
//   null reference included, which overrides a default texture; the name, the shader names and the raster fields are the
//   default's; the derived state is recomputed (UseBaseColorTexture exactly when the base colour field names a texture
//   that resolves: a decided id - TextureIds' canonical id when given, else the reference's - for which TextureExists
//   answers true, the only id it is asked about, or an undecided non-empty default string; bAlphaBlend =
//   Default.bAlphaBlend || AlphaMode == Blend);
// - the payload form (the material asset type's Finalize, decision 4) replaces its output whole, over SMaterial{}'s values:
//   the name it is given, each decided texture its id (canonical when given), an undecided one null, and the base colour
//   flag the same question - so applying it twice gives the same payload;
// - DiffMaterialFields (dev only) sees each of decision 36's fields, naming it, and none of the fields it leaves out.
#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <functional>
#include <optional>
#include <vector>

#include "Assets/AssetId.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/MaterialApply.h"
#include "Graphics/Render/MaterialData.h"

using namespace frt;
using namespace frt::graphics;


namespace
{
assets::SAssetId64 TextureId (uint64 N)
{
	return assets::SAssetId64 { 0x7000u + N };
}

// Every leaf away from its C++ default, each texture a distinct id.
SMaterialData MakeData ()
{
	SMaterialData data;
	data.Albedo.Color = SColor(0.25f, 0.5f, 0.75f, 0.875f);
	data.Albedo.Texture.Id = TextureId(1u);
	data.Metallic = 0.625f;
	data.Roughness = 0.125f;
	data.Emissive.Color = SColor(1.0f, 0.5f, 0.25f, 1.0f);
	data.Emissive.Intensity = 3.0f;
	data.Emissive.Texture.Id = TextureId(2u);
	data.MetallicRoughnessTexture.Id = TextureId(3u);
	data.Normal.Texture.Id = TextureId(4u);
	data.Normal.Scale = 0.5f;
	data.Occlusion.Texture.Id = TextureId(5u);
	data.Occlusion.Strength = 0.75f;
	data.Alpha.Mode = EAlphaMode::Mask;
	data.Alpha.Cutoff = 0.25f;
	data.bDoubleSided = true;
	data.Specular.Factor = 0.5f;
	data.Specular.Ior = 1.25f;
	data.Specular.Transmission = 0.375f;
	return data;
}

// A caller default unlike both the data and SMaterialFields{}: an imported material with textures relative to its file.
SMaterialFields MakeDefault ()
{
	SMaterialFields material;
	material.Name = "blinn3-fx";
	material.VertexShaderName = "Vertex.hlsl";
	material.PixelShaderName = "Pixel.hlsl";
	material.DiffuseAlbedo = SColor(0.1f, 0.2f, 0.3f, 1.0f);
	material.BaseColorTexturePath = "DuckCM.png";
	material.Metallic = 0.3f;
	material.Roughness = 0.7f;
	material.MetallicRoughnessTexturePath = "Duck_mr.png";
	material.NormalTexturePath = "Duck_n.png";
	material.NormalScale = 2.0f;
	material.OcclusionTexturePath = "Duck_ao.png";
	material.OcclusionStrength = 0.9f;
	material.Emissive = SColor(0.0f, 0.1f, 0.0f, 1.0f);
	material.EmissiveIntensity = 0.5f;
	material.EmissiveTexturePath = "Duck_e.png";
	material.AlphaMode = EAlphaMode::Opaque;
	material.AlphaCutoff = 0.4f;
	material.bDoubleSided = false;
	material.SpecularFactor = 0.8f;
	material.Ior = 1.4f;
	material.Transmission = 0.1f;
	material.CullMode = ELegacyCullMode::Front;
	material.DepthFunc = ELegacyCompareFunc::GreaterEqual;
	material.bDepthEnable = false;
	material.bDepthWrite = false;
	material.bAlphaBlend = false;
	return material;
}

FString Bits (float Value)
{
	return FString::Format("{:08x}", std::bit_cast<uint32>(Value));
}

FString Bits (const SColor& Color)
{
	return FString::Format("{} {} {} {}", Bits(Color.R), Bits(Color.G), Bits(Color.B), Bits(Color.A));
}

// One authored field of SMaterialFields as comparable text (floats by bits), by leaf.
FString LeafValue (const SMaterialFields& Material, EMaterialLeaf Leaf)
{
	switch (Leaf)
	{
		case EMaterialLeaf::AlbedoColor: return Bits(Material.DiffuseAlbedo);
		case EMaterialLeaf::AlbedoTexture: return Material.BaseColorTexturePath;
		case EMaterialLeaf::Metallic: return Bits(Material.Metallic);
		case EMaterialLeaf::Roughness: return Bits(Material.Roughness);
		case EMaterialLeaf::EmissiveColor: return Bits(Material.Emissive);
		case EMaterialLeaf::EmissiveIntensity: return Bits(Material.EmissiveIntensity);
		case EMaterialLeaf::EmissiveTexture: return Material.EmissiveTexturePath;
		case EMaterialLeaf::MetallicRoughnessTexture: return Material.MetallicRoughnessTexturePath;
		case EMaterialLeaf::NormalTexture: return Material.NormalTexturePath;
		case EMaterialLeaf::NormalScale: return Bits(Material.NormalScale);
		case EMaterialLeaf::OcclusionTexture: return Material.OcclusionTexturePath;
		case EMaterialLeaf::OcclusionStrength: return Bits(Material.OcclusionStrength);
		case EMaterialLeaf::AlphaMode: return FString::Format("{}", static_cast<uint32>(Material.AlphaMode));
		case EMaterialLeaf::AlphaCutoff: return Bits(Material.AlphaCutoff);
		case EMaterialLeaf::DoubleSided: return Material.bDoubleSided ? FString("true") : FString("false");
		case EMaterialLeaf::SpecularFactor: return Bits(Material.SpecularFactor);
		case EMaterialLeaf::SpecularIor: return Bits(Material.Ior);
		case EMaterialLeaf::SpecularTransmission: return Bits(Material.Transmission);
	}
	return {};
}

// What the asset's own leaf holds, as SMaterialFields's field would after the apply (a decided texture: empty, M8 decision 11).
FString AssetValue (const SMaterialData& Data, EMaterialLeaf Leaf)
{
	SMaterialFields expected;
	expected.DiffuseAlbedo = Data.Albedo.Color;
	expected.BaseColorTexturePath = FString();
	expected.Metallic = Data.Metallic;
	expected.Roughness = Data.Roughness;
	expected.Emissive = Data.Emissive.Color;
	expected.EmissiveIntensity = Data.Emissive.Intensity;
	expected.EmissiveTexturePath = FString();
	expected.MetallicRoughnessTexturePath = FString();
	expected.NormalTexturePath = FString();
	expected.NormalScale = Data.Normal.Scale;
	expected.OcclusionTexturePath = FString();
	expected.OcclusionStrength = Data.Occlusion.Strength;
	expected.AlphaMode = Data.Alpha.Mode;
	expected.AlphaCutoff = Data.Alpha.Cutoff;
	expected.bDoubleSided = Data.bDoubleSided;
	expected.SpecularFactor = Data.Specular.Factor;
	expected.Ior = Data.Specular.Ior;
	expected.Transmission = Data.Specular.Transmission;
	return LeafValue(expected, Leaf);
}

// The apply with a TextureExists that knows every id but those in Missing, recording each id it is asked about.
void Apply (
	const SMaterialData& Data,
	uint64 Mask,
	const SMaterialFields& Default,
	SMaterialFields& Live,
	std::span<const assets::SAssetId64> TextureIds = {},
	std::vector<assets::SAssetId64>* Asked = nullptr,
	std::span<const assets::SAssetId64> Missing = {})
{
	ApplyMaterialData(Data, Mask, Default, [&] (assets::SAssetId64 Id)
	{
		if (Asked != nullptr)
		{
			Asked->push_back(Id);
		}
		return std::find(Missing.begin(), Missing.end(), Id) == Missing.end();
	}, TextureIds, Live);
}
}


TEST(MaterialApplyTest, EachLeafDecidedAloneTakesTheAssetsValueAndEveryOtherFieldTheDefaults)
{
	const SMaterialData data = MakeData();
	const SMaterialFields defaults = MakeDefault();
	for (uint32 decided = 0u; decided < MaterialLeafCount; ++decided)
	{
		SMaterialFields live = MakeDefault();
		Apply(data, uint64 { 1u } << decided, defaults, live);
		for (uint32 leaf = 0u; leaf < MaterialLeafCount; ++leaf)
		{
			const EMaterialLeaf which = static_cast<EMaterialLeaf>(leaf);
			const FString expected = leaf == decided ? AssetValue(data, which) : LeafValue(defaults, which);
			EXPECT_EQ(LeafValue(live, which), expected) << "decided " << FString(MaterialLeafPaths[decided]).CStr()
				<< ", leaf " << FString(MaterialLeafPaths[leaf]).CStr();
		}
	}
}

TEST(MaterialApplyTest, AllBitsTakeEveryLeafFromTheAssetAndNoBitsEveryFieldFromTheDefault)
{
	const SMaterialData data = MakeData();
	const SMaterialFields defaults = MakeDefault();
	SMaterialFields all = MakeDefault();
	Apply(data, MaterialAllLeavesMask, defaults, all);
	SMaterialFields none = MakeDefault();
	none.Roughness = 0.0f;   // a value of the live object's from an earlier file. It falls back to the default.
	none.BaseColorTexturePath = "Old.png";
	Apply(data, 0u, defaults, none);
	for (uint32 leaf = 0u; leaf < MaterialLeafCount; ++leaf)
	{
		const EMaterialLeaf which = static_cast<EMaterialLeaf>(leaf);
		EXPECT_EQ(LeafValue(all, which), AssetValue(data, which)) << FString(MaterialLeafPaths[leaf]).CStr();
		EXPECT_EQ(LeafValue(none, which), LeafValue(defaults, which)) << FString(MaterialLeafPaths[leaf]).CStr();
	}
	EXPECT_TRUE(all.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));
	EXPECT_TRUE(none.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture)) << "the default's base colour texture";
}

TEST(MaterialApplyTest, TheLegacyRecordKeepsTheDefaultsNameShaderAndRasterFields)
{
	const SMaterialFields defaults = MakeDefault();
	SMaterialFields live;
	live.Name = "stale";
	live.VertexShaderName = "Stale.hlsl";
	live.CullMode = ELegacyCullMode::Back;
	Apply(MakeData(), MaterialAllLeavesMask, defaults, live);
	EXPECT_EQ(live.Name, "blinn3-fx");
	EXPECT_EQ(live.VertexShaderName, "Vertex.hlsl");
	EXPECT_EQ(live.PixelShaderName, "Pixel.hlsl");
	EXPECT_EQ(live.CullMode, ELegacyCullMode::Front);
	EXPECT_EQ(live.DepthFunc, ELegacyCompareFunc::GreaterEqual);
	EXPECT_FALSE(live.bDepthEnable);
	EXPECT_FALSE(live.bDepthWrite);
}

TEST(MaterialApplyTest, PayloadApplyReplacesTheOutputAndUsesTheSuppliedName)
{
	const SMaterialData data = MakeData();
	const auto exists = [] (assets::SAssetId64) { return true; };
	SMaterial live;
	ApplyMaterialData(data, MaterialAllLeavesMask, exists, {}, "old name", live);
	ASSERT_EQ(live.BaseColorTexture.Id, data.Albedo.Texture.Id);
	ASSERT_TRUE(live.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));

	const uint64 mask = GetMaterialLeafBit(EMaterialLeaf::Metallic);
	ApplyMaterialData(data, mask, exists, {}, "new name", live);
	const auto check = [&]
	{
		EXPECT_EQ(live.Name, "new name");
		const SMaterialFields fields = ToMaterialFields(live, nullptr);
		const SMaterialFields defaults;
		for (uint32 leaf = 0u; leaf < MaterialLeafCount; ++leaf)
		{
			const EMaterialLeaf which = static_cast<EMaterialLeaf>(leaf);
			EXPECT_EQ(
				LeafValue(fields, which),
				which == EMaterialLeaf::Metallic ? AssetValue(data, which) : LeafValue(defaults, which));
		}
		EXPECT_EQ(live.Flags.Flags, defaults.Flags.Flags);
		EXPECT_TRUE(live.BaseColorTexture.IsNull());
		EXPECT_TRUE(live.EmissiveTexture.IsNull());
		EXPECT_TRUE(live.MetallicRoughnessTexture.IsNull());
		EXPECT_TRUE(live.NormalTexture.IsNull());
		EXPECT_TRUE(live.OcclusionTexture.IsNull());
	};
	check();
	ApplyMaterialData(data, mask, exists, {}, "new name", live);
	check();
}

TEST(MaterialApplyTest, ANullTextureOverridesTheDefaultsTextureAndTheDerivedStateFollows)
{
	SMaterialData data = MakeData();
	data.Albedo.Texture = {};
	data.Normal.Texture = {};
	const SMaterialFields defaults = MakeDefault();
	ASSERT_FALSE(defaults.BaseColorTexturePath.IsEmpty());
	SMaterialFields live = MakeDefault();
	std::vector<assets::SAssetId64> asked;
	Apply(
		data, GetMaterialLeafBit(EMaterialLeaf::AlbedoTexture) | GetMaterialLeafBit(EMaterialLeaf::NormalTexture),
		defaults, live, {}, &asked);
	EXPECT_TRUE(live.BaseColorTexturePath.IsEmpty());
	EXPECT_TRUE(live.NormalTexturePath.IsEmpty());
	EXPECT_FALSE(live.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture)) << "no base colour texture left";
	EXPECT_EQ(live.EmissiveTexturePath, "Duck_e.png")
		<< "an undecided texture keeps the default's string, relative to the file";
	EXPECT_TRUE(asked.empty()) << "a null reference asks for no record";

	// bAlphaBlend: the default's, or a blend mode.
	SMaterialData blend = MakeData();
	blend.Alpha.Mode = EAlphaMode::Blend;
	SMaterialFields blended = MakeDefault();
	Apply(blend, GetMaterialLeafBit(EMaterialLeaf::AlphaMode), defaults, blended);
	EXPECT_TRUE(blended.bAlphaBlend);
	SMaterialFields masked = MakeDefault();
	masked.bAlphaBlend = true;   // the live object's earlier state does not survive.
	Apply(data, GetMaterialLeafBit(EMaterialLeaf::AlphaMode), defaults, masked);
	EXPECT_EQ(masked.AlphaMode, EAlphaMode::Mask);
	EXPECT_FALSE(masked.bAlphaBlend);
	SMaterialFields blendingDefault = MakeDefault();
	blendingDefault.bAlphaBlend = true;
	SMaterialFields kept = MakeDefault();
	Apply(data, GetMaterialLeafBit(EMaterialLeaf::AlphaMode), blendingDefault, kept);
	EXPECT_TRUE(kept.bAlphaBlend) << "the default's bAlphaBlend stands";

	// The base colour texture alone sets the flag; the default had none.
	SMaterialFields plain;
	plain.BaseColorTexturePath.Clear();
	SMaterialFields textured = MakeDefault();
	Apply(MakeData(), GetMaterialLeafBit(EMaterialLeaf::AlbedoTexture), plain, textured);
	EXPECT_EQ(textured.BaseColorTexturePath, "") << "a decided texture is its id, its string empty";
	EXPECT_TRUE(textured.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));
}

// M8 decision 11: a decided texture field is empty whatever its id, and TextureExists - asked about the base colour's id
// alone, the canonical one when TextureIds holds them - decides the flag exactly as the pre-M8 file did (non-empty exactly
// when the id had a record); an undecided non-empty default string sets it without asking.
TEST(MaterialApplyTest, DecidedTexturesAreEmptyAndTheBaseColorFlagAsksWhetherTheCanonicalIdHasARecord)
{
	const SMaterialData data = MakeData();
	const SMaterialFields defaults = MakeDefault();
	const assets::SAssetId64 canonical[MaterialTextureCount] = {
		TextureId(11u), TextureId(12u), TextureId(13u), TextureId(14u), TextureId(15u)
	};
	SMaterialFields live = MakeDefault();
	std::vector<assets::SAssetId64> asked;
	Apply(data, MaterialAllLeavesMask, defaults, live, canonical, &asked);
	EXPECT_EQ(live.BaseColorTexturePath, "");
	EXPECT_EQ(live.EmissiveTexturePath, "");
	EXPECT_EQ(live.MetallicRoughnessTexturePath, "");
	EXPECT_EQ(live.NormalTexturePath, "");
	EXPECT_EQ(live.OcclusionTexturePath, "");
	EXPECT_TRUE(live.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));
	EXPECT_EQ(asked, std::vector<assets::SAssetId64> { TextureId(11u) })
		<< "the base colour's canonical id, nothing else";

	// The same with the canonical base colour id unknown: no texture resolves, so no flag (the factors render).
	SMaterialFields missing = MakeDefault();
	const assets::SAssetId64 unknown[] = { TextureId(11u) };
	Apply(data, MaterialAllLeavesMask, defaults, missing, canonical, nullptr, unknown);
	EXPECT_EQ(missing.BaseColorTexturePath, "");
	EXPECT_FALSE(missing.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture)) << "a decided id with no record";

	// Undecided: the default's non-empty string sets it, and no id is asked about.
	SMaterialFields undecided = MakeDefault();
	std::vector<assets::SAssetId64> none;
	Apply(data, GetMaterialLeafBit(EMaterialLeaf::NormalTexture), defaults, undecided, {}, &none, unknown);
	EXPECT_TRUE(undecided.NormalTexturePath.IsEmpty());
	EXPECT_EQ(undecided.BaseColorTexturePath, "DuckCM.png");
	EXPECT_TRUE(undecided.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));
	EXPECT_TRUE(none.empty());

	SMaterial payload;
	asked.clear();
	ApplyMaterialData(data, MaterialAllLeavesMask, [&] (assets::SAssetId64 Id)
	{
		asked.push_back(Id);
		return true;
	}, canonical, "payload", payload);
	EXPECT_EQ(payload.BaseColorTexture.Id, canonical[0]);
	EXPECT_EQ(payload.EmissiveTexture.Id, canonical[1]);
	EXPECT_EQ(payload.MetallicRoughnessTexture.Id, canonical[2]);
	EXPECT_EQ(payload.NormalTexture.Id, canonical[3]);
	EXPECT_EQ(payload.OcclusionTexture.Id, canonical[4]);
	EXPECT_TRUE(payload.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));
	EXPECT_EQ(asked, std::vector<assets::SAssetId64> { canonical[0] });

	ApplyMaterialData(
		data, MaterialAllLeavesMask, [&] (assets::SAssetId64 Id) { return Id != canonical[0]; }, canonical, "payload",
		payload);
	EXPECT_EQ(payload.BaseColorTexture.Id, canonical[0]);
	EXPECT_FALSE(payload.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));
}


#if FRT_WITH_DEV_TOOLS
namespace
{
// Decision 36's compared fields, each with a change that makes it differ.
struct SFieldChange
{
	const char* Name;
	std::function<void(SMaterialFields&)> Change;
};


std::vector<SFieldChange> ComparedChanges ()
{
	return {
		{
			"DiffuseAlbedo",
			[] (SMaterialFields& M)
			{
				M.DiffuseAlbedo.A = std::bit_cast<float>(std::bit_cast<uint32>(M.DiffuseAlbedo.A) + 1u);
			}
		},
		{ "BaseColorTexturePath", [] (SMaterialFields& M) { M.BaseColorTexturePath = "/Project/Other.png"; } },
		{ "Metallic", [] (SMaterialFields& M) { M.Metallic = 0.5f; } },
		{ "Roughness", [] (SMaterialFields& M) { M.Roughness = -0.0f; } },
		{ "Emissive", [] (SMaterialFields& M) { M.Emissive.G = 0.5f; } },
		{ "EmissiveIntensity", [] (SMaterialFields& M) { M.EmissiveIntensity = 2.0f; } },
		{ "EmissiveTexturePath", [] (SMaterialFields& M) { M.EmissiveTexturePath = "e.png"; } },
		{ "MetallicRoughnessTexturePath", [] (SMaterialFields& M) { M.MetallicRoughnessTexturePath = "mr.png"; } },
		{ "NormalTexturePath", [] (SMaterialFields& M) { M.NormalTexturePath = "n.png"; } },
		{ "NormalScale", [] (SMaterialFields& M) { M.NormalScale = 0.5f; } },
		{ "OcclusionTexturePath", [] (SMaterialFields& M) { M.OcclusionTexturePath = "ao.png"; } },
		{ "OcclusionStrength", [] (SMaterialFields& M) { M.OcclusionStrength = 0.5f; } },
		{ "AlphaMode", [] (SMaterialFields& M) { M.AlphaMode = EAlphaMode::Blend; } },
		{ "AlphaCutoff", [] (SMaterialFields& M) { M.AlphaCutoff = 0.25f; } },
		{ "bDoubleSided", [] (SMaterialFields& M) { M.bDoubleSided = true; } },
		{ "SpecularFactor", [] (SMaterialFields& M) { M.SpecularFactor = 0.5f; } },
		{ "Ior", [] (SMaterialFields& M) { M.Ior = 1.33f; } },
		{ "Transmission", [] (SMaterialFields& M) { M.Transmission = 0.5f; } },
		{ "Flags", [] (SMaterialFields& M) { M.Flags << (EMaterialFlags::UseBaseColorTexture + true); } },
	};
}
}
#endif

TEST(MaterialApplyTest, DiffMaterialFieldsSeesEachComparedFieldAndNoneOfTheOthers)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "DiffMaterialFields is dev only";
#else
	const SMaterialFields base;
	EXPECT_FALSE(DiffMaterialFields(base, base).has_value());
	EXPECT_FALSE(DiffMaterialFields(MakeDefault(), MakeDefault()).has_value());

	const std::vector<SFieldChange> compared = ComparedChanges();
	ASSERT_EQ(compared.size(), 19u) << "the 18 authored fields and Flags";
	for (const SFieldChange& change : compared)
	{
		SMaterialFields other = base;
		change.Change(other);
		const std::optional<FString> diff = DiffMaterialFields(base, other);
		ASSERT_TRUE(diff.has_value()) << change.Name;
		EXPECT_TRUE(diff->View().StartsWith(FString::Format("{}: ", change.Name).View())) << diff->CStr();
		EXPECT_EQ(DiffMaterialFields(other, base).has_value(), true) << change.Name;
	}

	// Not compared: Name, bAlphaBlend, the dropped legacy keys' members.
	SMaterialFields other = base;
	other.Name = "another name";
	other.bAlphaBlend = true;
	other.VertexShaderName = "v.hlsl";
	other.PixelShaderName = "p.hlsl";
	other.CullMode = ELegacyCullMode::Front;
	other.DepthFunc = ELegacyCompareFunc::Always;
	other.bDepthEnable = false;
	other.bDepthWrite = false;
	EXPECT_FALSE(DiffMaterialFields(base, other).has_value())
		<< DiffMaterialFields(base, other).value_or(FString()).CStr();

	// The first differing field in decision 36's order, with both values; a float by its bits (-0 is not 0).
	SMaterialFields two = base;
	two.Ior = 2.0f;
	two.Roughness = -1.0f;
	const std::optional<FString> first = DiffMaterialFields(base, two);
	ASSERT_TRUE(first.has_value());
	EXPECT_TRUE(first->View().StartsWith("Roughness: A 1 (3f800000), B -1 (bf800000)")) << first->CStr();
	SMaterialFields zero = base;
	zero.Metallic = -0.0f;
	ASSERT_TRUE(DiffMaterialFields(base, zero).has_value());
	EXPECT_TRUE(DiffMaterialFields(base, zero)->View().Contains("80000000")) << DiffMaterialFields(base, zero)->CStr();
#endif
}
