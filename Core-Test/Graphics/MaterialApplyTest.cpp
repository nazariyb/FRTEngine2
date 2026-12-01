// The apply rule and the field compare (Graphics/Render/MaterialApply.h; AssetManager-Design §14.1; M7 decisions 4, 10,
// 12, 36; M8 decision 11). Invariants:
// - ApplyMaterialData recomputes from scratch: every authored field the mask does not decide is the default's (whatever the
//   live object held: a key deleted from a file falls back to the caller's default), every decided leaf is the asset's -
//   each bit alone, all bits, none - and a decided texture field is empty (since M8 its texture is the id, which the GPU
//   scene claims from the bridge entry), a null reference included, which overrides a default texture;
// - the runtime-only fields come from the default (the shader names, the raster fields, RuntimeIndex, Name - else the
//   stem of the live object's SourcePath), the derived state is recomputed (UseBaseColorTexture exactly when the base
//   colour field names a texture that resolves: a decided id - TextureIds' canonical id when given, else the reference's -
//   for which TextureExists answers true, the only id it is asked about, or an undecided non-empty default string;
//   bAlphaBlend = Default.bAlphaBlend || AlphaMode == Blend), SourcePath and LastWriteTime are the live object's own, and
//   Version is the live object's previous one plus 1, never a default's: two applies with the same default give n + 1,
//   then n + 2;
// - DiffMaterialFields (dev only) sees each of decision 36's fields, naming it, and none of the fields it leaves out.
#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <filesystem>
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

// A caller default unlike both the data and SMaterial{}: an imported material with textures relative to its file.
SMaterial MakeDefault ()
{
	SMaterial material;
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
	material.RuntimeIndex = 7u;
	material.Version = 77u;
	material.CullMode = ECullMode::Front;
	material.DepthFunc = ECompareFunc::GreaterEqual;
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

// One authored field of SMaterial as comparable text (floats by bits), by leaf.
FString LeafValue (const SMaterial& Material, EMaterialLeaf Leaf)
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

// What the asset's own leaf holds, as SMaterial's field would after the apply (a decided texture: empty, M8 decision 11).
FString AssetValue (const SMaterialData& Data, EMaterialLeaf Leaf)
{
	SMaterial expected;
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

// The live object a façade registration would have made: the default's values, its own file, an earlier version.
SMaterial MakeLive (uint32 Version)
{
	SMaterial live = MakeDefault();
	live.SourcePath = std::filesystem::path(FStringView("P:/Проєкт/Materials/Duck_mat0.frtmat.yml").ToPath());
	live.LastWriteTime = std::filesystem::file_time_type(std::chrono::seconds(1234567));
	live.Version = Version;
	return live;
}

// The apply with a TextureExists that knows every id but those in Missing, recording each id it is asked about.
void Apply (const SMaterialData& Data, uint64 Mask, const SMaterial& Default, SMaterial& Live,
	std::span<const assets::SAssetId64> TextureIds = {}, std::vector<assets::SAssetId64>* Asked = nullptr,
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
	const SMaterial defaults = MakeDefault();
	for (uint32 decided = 0u; decided < MaterialLeafCount; ++decided)
	{
		SMaterial live = MakeLive(5u);
		Apply(data, uint64 { 1u } << decided, defaults, live);
		for (uint32 leaf = 0u; leaf < MaterialLeafCount; ++leaf)
		{
			const EMaterialLeaf which = static_cast<EMaterialLeaf>(leaf);
			const FString expected = leaf == decided ? AssetValue(data, which) : LeafValue(defaults, which);
			EXPECT_EQ(LeafValue(live, which), expected) << "decided " << FString(MaterialLeafPaths[decided]).CStr() << ", leaf "
				<< FString(MaterialLeafPaths[leaf]).CStr();
		}
		EXPECT_EQ(live.Version, 6u);
	}
}

TEST(MaterialApplyTest, AllBitsTakeEveryLeafFromTheAssetAndNoBitsEveryFieldFromTheDefault)
{
	const SMaterialData data = MakeData();
	const SMaterial defaults = MakeDefault();
	SMaterial all = MakeLive(1u);
	Apply(data, MaterialAllLeavesMask, defaults, all);
	SMaterial none = MakeLive(1u);
	none.Roughness = 0.0f;                  // a value of the live object's from an earlier file: it falls back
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

TEST(MaterialApplyTest, TheRuntimeOnlyFieldsComeFromTheDefaultAndTheLiveObjectKeepsItsFileAndCountsItsOwnVersion)
{
	const SMaterialData data = MakeData();
	const SMaterial defaults = MakeDefault();
	SMaterial live = MakeLive(5u);
	live.Name = "stale";
	live.VertexShaderName = "Stale.hlsl";
	live.RuntimeIndex = 99u;
	live.CullMode = ECullMode::Back;
	const std::filesystem::path sourcePath = live.SourcePath;
	const std::filesystem::file_time_type writeTime = live.LastWriteTime;

	Apply(data, MaterialAllLeavesMask, defaults, live);
	EXPECT_EQ(live.Name, "blinn3-fx");
	EXPECT_EQ(live.VertexShaderName, "Vertex.hlsl");
	EXPECT_EQ(live.PixelShaderName, "Pixel.hlsl");
	EXPECT_EQ(live.RuntimeIndex, 7u);
	EXPECT_EQ(live.CullMode, ECullMode::Front);
	EXPECT_EQ(live.DepthFunc, ECompareFunc::GreaterEqual);
	EXPECT_FALSE(live.bDepthEnable);
	EXPECT_FALSE(live.bDepthWrite);
	EXPECT_TRUE(live.SourcePath == sourcePath);
	EXPECT_TRUE(live.LastWriteTime == writeTime);
	EXPECT_EQ(live.Version, 6u) << "the live object's own 5 + 1, not the default's 77";

	// The same default again: one more.
	Apply(data, MaterialAllLeavesMask, defaults, live);
	EXPECT_EQ(live.Version, 7u);
	EXPECT_TRUE(live.SourcePath == sourcePath);

	// A default without a name: the stem of the live object's file, as the legacy library names a material.
	SMaterial unnamed = MakeDefault();
	unnamed.Name.Clear();
	SMaterial stem = MakeLive(1u);
	Apply(data, 0u, unnamed, stem);
	EXPECT_EQ(stem.Name, FString::FromPath(sourcePath.stem()));
	EXPECT_EQ(stem.Name, "Duck_mat0.frtmat");
	EXPECT_EQ(stem.Version, 2u);
}

TEST(MaterialApplyTest, ANullTextureOverridesTheDefaultsTextureAndTheDerivedStateFollows)
{
	SMaterialData data = MakeData();
	data.Albedo.Texture = {};
	data.Normal.Texture = {};
	const SMaterial defaults = MakeDefault();
	ASSERT_FALSE(defaults.BaseColorTexturePath.IsEmpty());
	SMaterial live = MakeLive(1u);
	std::vector<assets::SAssetId64> asked;
	Apply(data, GetMaterialLeafBit(EMaterialLeaf::AlbedoTexture) | GetMaterialLeafBit(EMaterialLeaf::NormalTexture), defaults, live, {}, &asked);
	EXPECT_TRUE(live.BaseColorTexturePath.IsEmpty());
	EXPECT_TRUE(live.NormalTexturePath.IsEmpty());
	EXPECT_FALSE(live.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture)) << "no base colour texture left";
	EXPECT_EQ(live.EmissiveTexturePath, "Duck_e.png") << "an undecided texture keeps the default's string, relative to the file";
	EXPECT_TRUE(asked.empty()) << "a null reference asks for no record";

	// bAlphaBlend: the default's, or a blend mode.
	SMaterialData blend = MakeData();
	blend.Alpha.Mode = EAlphaMode::Blend;
	SMaterial blended = MakeLive(1u);
	Apply(blend, GetMaterialLeafBit(EMaterialLeaf::AlphaMode), defaults, blended);
	EXPECT_TRUE(blended.bAlphaBlend);
	SMaterial masked = MakeLive(1u);
	masked.bAlphaBlend = true;   // the live object's earlier state does not survive
	Apply(data, GetMaterialLeafBit(EMaterialLeaf::AlphaMode), defaults, masked);
	EXPECT_EQ(masked.AlphaMode, EAlphaMode::Mask);
	EXPECT_FALSE(masked.bAlphaBlend);
	SMaterial blendingDefault = MakeDefault();
	blendingDefault.bAlphaBlend = true;
	SMaterial kept = MakeLive(1u);
	Apply(data, GetMaterialLeafBit(EMaterialLeaf::AlphaMode), blendingDefault, kept);
	EXPECT_TRUE(kept.bAlphaBlend) << "the default's bAlphaBlend stands";

	// The base colour texture alone sets the flag; the default had none.
	SMaterial plain;
	plain.BaseColorTexturePath.Clear();
	SMaterial textured = MakeLive(1u);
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
	const SMaterial defaults = MakeDefault();
	const assets::SAssetId64 canonical[MaterialTextureCount] = { TextureId(11u), TextureId(12u), TextureId(13u), TextureId(14u),
		TextureId(15u) };
	SMaterial live = MakeLive(1u);
	std::vector<assets::SAssetId64> asked;
	Apply(data, MaterialAllLeavesMask, defaults, live, canonical, &asked);
	EXPECT_EQ(live.BaseColorTexturePath, "");
	EXPECT_EQ(live.EmissiveTexturePath, "");
	EXPECT_EQ(live.MetallicRoughnessTexturePath, "");
	EXPECT_EQ(live.NormalTexturePath, "");
	EXPECT_EQ(live.OcclusionTexturePath, "");
	EXPECT_TRUE(live.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));
	EXPECT_EQ(asked, std::vector<assets::SAssetId64> { TextureId(11u) }) << "the base colour's canonical id, nothing else";

	// The same with the canonical base colour id unknown: no texture resolves, so no flag (the factors render).
	SMaterial missing = MakeLive(1u);
	const assets::SAssetId64 unknown[] = { TextureId(11u) };
	Apply(data, MaterialAllLeavesMask, defaults, missing, canonical, nullptr, unknown);
	EXPECT_EQ(missing.BaseColorTexturePath, "");
	EXPECT_FALSE(missing.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture)) << "a decided id with no record";

	// Undecided: the default's non-empty string sets it, and no id is asked about.
	SMaterial undecided = MakeLive(1u);
	std::vector<assets::SAssetId64> none;
	Apply(data, GetMaterialLeafBit(EMaterialLeaf::NormalTexture), defaults, undecided, {}, &none, unknown);
	EXPECT_TRUE(undecided.NormalTexturePath.IsEmpty());
	EXPECT_EQ(undecided.BaseColorTexturePath, "DuckCM.png");
	EXPECT_TRUE(undecided.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));
	EXPECT_TRUE(none.empty());
}


#if FRT_WITH_DEV_TOOLS
namespace
{
// Decision 36's compared fields, each with a change that makes it differ.
struct SFieldChange
{
	const char* Name;
	std::function<void (SMaterial&)> Change;
};

std::vector<SFieldChange> ComparedChanges ()
{
	return {
		{ "DiffuseAlbedo", [] (SMaterial& M) { M.DiffuseAlbedo.A = std::bit_cast<float>(std::bit_cast<uint32>(M.DiffuseAlbedo.A) + 1u); } },
		{ "BaseColorTexturePath", [] (SMaterial& M) { M.BaseColorTexturePath = "/Project/Other.png"; } },
		{ "Metallic", [] (SMaterial& M) { M.Metallic = 0.5f; } },
		{ "Roughness", [] (SMaterial& M) { M.Roughness = -0.0f; } },
		{ "Emissive", [] (SMaterial& M) { M.Emissive.G = 0.5f; } },
		{ "EmissiveIntensity", [] (SMaterial& M) { M.EmissiveIntensity = 2.0f; } },
		{ "EmissiveTexturePath", [] (SMaterial& M) { M.EmissiveTexturePath = "e.png"; } },
		{ "MetallicRoughnessTexturePath", [] (SMaterial& M) { M.MetallicRoughnessTexturePath = "mr.png"; } },
		{ "NormalTexturePath", [] (SMaterial& M) { M.NormalTexturePath = "n.png"; } },
		{ "NormalScale", [] (SMaterial& M) { M.NormalScale = 0.5f; } },
		{ "OcclusionTexturePath", [] (SMaterial& M) { M.OcclusionTexturePath = "ao.png"; } },
		{ "OcclusionStrength", [] (SMaterial& M) { M.OcclusionStrength = 0.5f; } },
		{ "AlphaMode", [] (SMaterial& M) { M.AlphaMode = EAlphaMode::Blend; } },
		{ "AlphaCutoff", [] (SMaterial& M) { M.AlphaCutoff = 0.25f; } },
		{ "bDoubleSided", [] (SMaterial& M) { M.bDoubleSided = true; } },
		{ "SpecularFactor", [] (SMaterial& M) { M.SpecularFactor = 0.5f; } },
		{ "Ior", [] (SMaterial& M) { M.Ior = 1.33f; } },
		{ "Transmission", [] (SMaterial& M) { M.Transmission = 0.5f; } },
		{ "Flags", [] (SMaterial& M) { M.Flags << (EMaterialFlags::UseBaseColorTexture + true); } },
	};
}
}
#endif

TEST(MaterialApplyTest, DiffMaterialFieldsSeesEachComparedFieldAndNoneOfTheOthers)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "DiffMaterialFields is dev only";
#else
	const SMaterial base;
	EXPECT_FALSE(DiffMaterialFields(base, base).has_value());
	EXPECT_FALSE(DiffMaterialFields(MakeDefault(), MakeDefault()).has_value());

	const std::vector<SFieldChange> compared = ComparedChanges();
	ASSERT_EQ(compared.size(), 19u) << "the 18 authored fields and Flags";
	for (const SFieldChange& change : compared)
	{
		SMaterial other = base;
		change.Change(other);
		const std::optional<FString> diff = DiffMaterialFields(base, other);
		ASSERT_TRUE(diff.has_value()) << change.Name;
		EXPECT_TRUE(diff->View().StartsWith(FString::Format("{}: ", change.Name).View())) << diff->CStr();
		EXPECT_EQ(DiffMaterialFields(other, base).has_value(), true) << change.Name;
	}

	// Not compared: Name, bAlphaBlend, the dropped legacy keys' members and runtime state.
	SMaterial other = base;
	other.Name = "another name";
	other.bAlphaBlend = true;
	other.VertexShaderName = "v.hlsl";
	other.PixelShaderName = "p.hlsl";
	other.CullMode = ECullMode::Front;
	other.DepthFunc = ECompareFunc::Always;
	other.bDepthEnable = false;
	other.bDepthWrite = false;
	other.SourcePath = std::filesystem::path(FStringView("P:/Somewhere/Else.frt").ToPath());
	other.LastWriteTime = std::filesystem::file_time_type(std::chrono::seconds(42));
	other.RuntimeIndex = 9u;
	other.Version = 1234u;
	EXPECT_FALSE(DiffMaterialFields(base, other).has_value()) << DiffMaterialFields(base, other).value_or(FString()).CStr();

	// The first differing field in decision 36's order, with both values; a float by its bits (-0 is not 0).
	SMaterial two = base;
	two.Ior = 2.0f;
	two.Roughness = -1.0f;
	const std::optional<FString> first = DiffMaterialFields(base, two);
	ASSERT_TRUE(first.has_value());
	EXPECT_TRUE(first->View().StartsWith("Roughness: A 1 (3f800000), B -1 (bf800000)")) << first->CStr();
	SMaterial zero = base;
	zero.Metallic = -0.0f;
	ASSERT_TRUE(DiffMaterialFields(base, zero).has_value());
	EXPECT_TRUE(DiffMaterialFields(base, zero)->View().Contains("80000000")) << DiffMaterialFields(base, zero)->CStr();
#endif
}
