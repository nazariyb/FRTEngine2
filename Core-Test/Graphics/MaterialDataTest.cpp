// frt.Material's reflected type and its present mask (Graphics/Render/MaterialData.h; AssetManager-Design §14.1, §6.2;
// M7 decisions 2, 12, 22). Invariants:
// - SMaterialData's C++ defaults equal SMaterial's member for member, bit for bit, so overlaying a decided leaf that holds
//   its default changes nothing;
// - frt.Material is graphics::SMaterialData: Core's, role DataAsset, version 4, no upgraders and no functions, in the slot
//   of M5's import-facts type (between frt.Mesh and frt.InputActionMap), its fields today's lowercase keys in the legacy
//   writer's order, every group field Instanceable (a layer overrides per leaf), the groups Plain, frt.AlphaMode's names
//   today's words, worker-constructible;
// - leaf i of EMaterialLeaf, MaterialLeafPaths[i] and the member the descriptors put at that path are one leaf;
// - the generic readers read a material document through those names (colours as [r, g, b, a], alpha words, $asset
//   references), and MergeLayers merges two layers' groups leaf by leaf;
// - ComputeMaterialPresentMask sets exactly the bits of the leaf keys present, null and `~` values included, all of a
//   group's bits when the group itself is null or `~`, and nothing for `$`-keys, `base`, unknown keys, a group that is
//   absent, empty or another non-map value, or a document that is not a map;
// - frt.Material's asset type (decision 22) is a document type built by the Material builder, with the material type as its
//   loader, so `$type: frt.Material` routes to it.
#include <gtest/gtest.h>

#include <bit>
#include <cstddef>

#include "Assets/AssetId.h"
#include "Assets/AssetTypes.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Types/MaterialType.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/MaterialData.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::graphics;


namespace
{
reflect::CDataTree Parse (FStringView Text)
{
	reflect::CDataTree tree;
	SDiagnostic error;
	EXPECT_TRUE(reflect::ParseYaml(Text, tree, &error)) << FString(Text).CStr() << ": " << error.Message.CStr();
	return tree;
}

uint64 MaskOf (FStringView Text)
{
	const reflect::CDataTree tree = Parse(Text);
	return ComputeMaterialPresentMask(tree.GetRoot());
}

uint32 BitsOf (float Value)
{
	return std::bit_cast<uint32>(Value);
}

void ExpectSameColor (const SColor& A, const SColor& B, const char* What)
{
	EXPECT_EQ(BitsOf(A.R), BitsOf(B.R)) << What;
	EXPECT_EQ(BitsOf(A.G), BitsOf(B.G)) << What;
	EXPECT_EQ(BitsOf(A.B), BitsOf(B.B)) << What;
	EXPECT_EQ(BitsOf(A.A), BitsOf(B.A)) << What;
}

const reflect::STypeInfo& InfoOf (FStringView Name)
{
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	const reflect::STypeInfo* info = registry.Get(registry.Find(Name).Type);
	EXPECT_NE(info, nullptr) << FString(Name).CStr();
	static const reflect::STypeInfo none {};
	return info != nullptr ? *info : none;
}
}


TEST(MaterialDataTest, TheCppDefaultsEqualSMaterialsMemberForMemberBitForBit)
{
	const SMaterialData data;
	const SMaterial material;
	ExpectSameColor(data.Albedo.Color, material.DiffuseAlbedo, "albedo.color");
	EXPECT_TRUE(data.Albedo.Texture.IsNull());
	EXPECT_EQ(BitsOf(data.Metallic), BitsOf(material.Metallic));
	EXPECT_EQ(BitsOf(data.Roughness), BitsOf(material.Roughness));
	ExpectSameColor(data.Emissive.Color, material.Emissive, "emissive.color");
	EXPECT_EQ(BitsOf(data.Emissive.Intensity), BitsOf(material.EmissiveIntensity));
	EXPECT_TRUE(data.Emissive.Texture.IsNull());
	EXPECT_TRUE(data.MetallicRoughnessTexture.IsNull());
	EXPECT_TRUE(data.Normal.Texture.IsNull());
	EXPECT_EQ(BitsOf(data.Normal.Scale), BitsOf(material.NormalScale));
	EXPECT_TRUE(data.Occlusion.Texture.IsNull());
	EXPECT_EQ(BitsOf(data.Occlusion.Strength), BitsOf(material.OcclusionStrength));
	EXPECT_EQ(data.Alpha.Mode, material.AlphaMode);
	EXPECT_EQ(BitsOf(data.Alpha.Cutoff), BitsOf(material.AlphaCutoff));
	EXPECT_EQ(data.bDoubleSided, material.bDoubleSided);
	EXPECT_EQ(BitsOf(data.Specular.Factor), BitsOf(material.SpecularFactor));
	EXPECT_EQ(BitsOf(data.Specular.Ior), BitsOf(material.Ior));
	EXPECT_EQ(BitsOf(data.Specular.Transmission), BitsOf(material.Transmission));
	// SMaterial's textures start null (since module ABI 10 its texture fields are ids): the same "no texture".
	EXPECT_TRUE(
		material.BaseColorTexture.IsNull() && material.EmissiveTexture.IsNull()
		&& material.MetallicRoughnessTexture.IsNull() && material.NormalTexture.IsNull()
		&& material.OcclusionTexture.IsNull());
}

TEST(MaterialDataTest, FrtMaterialIsADataAssetOfVersionFourInTheImportFactsSlotWithInstanceableGroups)
{
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	const reflect::SCoreTypeIds& ids = reflect::core_types::Get();
	const reflect::STypeLookup found = registry.Find("frt.Material");
	ASSERT_NE(found.Type, reflect::InvalidTypeId);
	EXPECT_FALSE(found.bThroughRedirect);
	EXPECT_EQ(found.Type, ids.Material);
	EXPECT_LT(static_cast<uint32>(ids.Mesh), static_cast<uint32>(ids.Material))
		<< "the import-facts slot: after frt.Mesh";
	EXPECT_LT(static_cast<uint32>(ids.Material), static_cast<uint32>(ids.InputActionMap))
		<< "and before frt.InputActionMap";

	const reflect::STypeInfo& info = *registry.Get(found.Type);
	EXPECT_TRUE(info.bCore && info.bBound && info.bFinalized && !info.bRefused);
	EXPECT_EQ(info.Kind, reflect::EKind::Struct);
	EXPECT_EQ(info.Role, reflect::ETypeRole::DataAsset);
	EXPECT_EQ(info.Version, 4u);
	EXPECT_TRUE(info.UpgradeVersions.empty()) << "legacy versions are the legacy reader's, never an upgrader's";
	EXPECT_TRUE(info.ComputedTags.empty());
	EXPECT_FALSE(info.Schema.CodeStamp.IsValid()) << "a Core type with no functions";
	EXPECT_TRUE(info.bWorkerConstructible) << "Decode builds one on a worker";
	EXPECT_EQ(info.Size, sizeof(SMaterialData));

	struct SExpectedField
	{
		const char* Name;
		const char* Type;
		bool bGroup;
	};
	const SExpectedField expected[] = {
		{ "albedo", "frt.MaterialAlbedo", true },
		{ "metallic", "float", false },
		{ "roughness", "float", false },
		{ "emissive", "frt.MaterialEmissive", true },
		{ "metallicRoughnessTexture", "SoftAssetRef<frt.Texture>", false },
		{ "normal", "frt.MaterialNormal", true },
		{ "occlusion", "frt.MaterialOcclusion", true },
		{ "alpha", "frt.MaterialAlpha", true },
		{ "doubleSided", "bool", false },
		{ "specular", "frt.MaterialSpecular", true },
	};
	ASSERT_EQ(info.Fields.size(), std::size(expected));
	for (size_t i = 0u; i < std::size(expected); ++i)
	{
		const reflect::SFieldInfo& field = info.Fields[i];
		EXPECT_EQ(field.Name, FStringView(expected[i].Name)) << i;
		const reflect::STypeInfo* type = registry.Get(field.Type);
		ASSERT_NE(type, nullptr) << expected[i].Name;
		EXPECT_EQ(type->Name, FStringView(expected[i].Type)) << expected[i].Name;
		EXPECT_EQ(reflect::HasAnyFlags(field.Flags, reflect::EFieldFlags::Instanceable), expected[i].bGroup)
			<< expected[i].Name;
		if (expected[i].bGroup)
		{
			EXPECT_EQ(type->Role, reflect::ETypeRole::Plain) << expected[i].Type;
			EXPECT_TRUE(type->bCore) << expected[i].Type;
		}
	}

	const reflect::STypeInfo& alphaMode = InfoOf("frt.AlphaMode");
	EXPECT_EQ(alphaMode.Kind, reflect::EKind::Enum);
	ASSERT_EQ(alphaMode.EnumEntries.size(), 3u);
	EXPECT_EQ(alphaMode.EnumEntries[0].Name, "opaque");
	EXPECT_EQ(alphaMode.EnumEntries[1].Name, "mask");
	EXPECT_EQ(alphaMode.EnumEntries[2].Name, "blend");

	// The texture fields are references to frt.Texture, gathered as AssetRef tags (decision 2).
	EXPECT_EQ(info.References.size(), MaterialTextureCount);
}

// Role DataAsset makes every field searchable (decision 2: `query "type:frt.Material roughness>0.5"`): a tag per leaf, by
// its path, in field order, textures as AssetRef tags; a colour is a custom value with no tag form, so it has none.
TEST(MaterialDataTest, EveryLeafButTheColoursIsASearchableTagByItsPath)
{
	const reflect::STypeInfo& info = InfoOf("frt.Material");
	struct SExpectedKey
	{
		const char* Name;
		assets::ETagType Type;
	};
	const SExpectedKey expected[] = {
		{ "albedo.texture", assets::ETagType::AssetRef },
		{ "metallic", assets::ETagType::Double },
		{ "roughness", assets::ETagType::Double },
		{ "emissive.intensity", assets::ETagType::Double },
		{ "emissive.texture", assets::ETagType::AssetRef },
		{ "metallicRoughnessTexture", assets::ETagType::AssetRef },
		{ "normal.texture", assets::ETagType::AssetRef },
		{ "normal.scale", assets::ETagType::Double },
		{ "occlusion.texture", assets::ETagType::AssetRef },
		{ "occlusion.strength", assets::ETagType::Double },
		{ "alpha.mode", assets::ETagType::Enum },
		{ "alpha.cutoff", assets::ETagType::Double },
		{ "doubleSided", assets::ETagType::Bool },
		{ "specular.factor", assets::ETagType::Double },
		{ "specular.ior", assets::ETagType::Double },
		{ "specular.transmission", assets::ETagType::Double },
	};
	ASSERT_EQ(info.TagKeys.size(), std::size(expected));
	for (size_t i = 0u; i < std::size(expected); ++i)
	{
		EXPECT_EQ(info.TagKeys[i].Name, FStringView(expected[i].Name)) << i;
		EXPECT_EQ(info.TagKeys[i].Type, expected[i].Type) << expected[i].Name;
	}
}

TEST(MaterialDataTest, EveryLeafPathNamesTheMemberOfItsLeaf)
{
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	const reflect::TypeId material = reflect::core_types::Get().Material;
	const size_t expected[MaterialLeafCount] = {
		offsetof(SMaterialData, Albedo) + offsetof(SMaterialAlbedo, Color),
		offsetof(SMaterialData, Albedo) + offsetof(SMaterialAlbedo, Texture),
		offsetof(SMaterialData, Metallic),
		offsetof(SMaterialData, Roughness),
		offsetof(SMaterialData, Emissive) + offsetof(SMaterialEmissive, Color),
		offsetof(SMaterialData, Emissive) + offsetof(SMaterialEmissive, Intensity),
		offsetof(SMaterialData, Emissive) + offsetof(SMaterialEmissive, Texture),
		offsetof(SMaterialData, MetallicRoughnessTexture),
		offsetof(SMaterialData, Normal) + offsetof(SMaterialNormal, Texture),
		offsetof(SMaterialData, Normal) + offsetof(SMaterialNormal, Scale),
		offsetof(SMaterialData, Occlusion) + offsetof(SMaterialOcclusion, Texture),
		offsetof(SMaterialData, Occlusion) + offsetof(SMaterialOcclusion, Strength),
		offsetof(SMaterialData, Alpha) + offsetof(SMaterialAlpha, Mode),
		offsetof(SMaterialData, Alpha) + offsetof(SMaterialAlpha, Cutoff),
		offsetof(SMaterialData, bDoubleSided),
		offsetof(SMaterialData, Specular) + offsetof(SMaterialSpecular, Factor),
		offsetof(SMaterialData, Specular) + offsetof(SMaterialSpecular, Ior),
		offsetof(SMaterialData, Specular) + offsetof(SMaterialSpecular, Transmission),
	};
	uint32 textures = 0u;
	for (uint32 leaf = 0u; leaf < MaterialLeafCount; ++leaf)
	{
		const FStringView path = MaterialLeafPaths[leaf];
		const uint32 dot = path.Find('.');
		const reflect::SFieldInfo* field =
			reflect::FindSerializedField(registry, material, dot == FStringView::NotFound ? path : path.Left(dot));
		ASSERT_NE(field, nullptr) << FString(path).CStr();
		uint32 offset = field->Offset;
		if (dot != FStringView::NotFound)
		{
			field = reflect::FindSerializedField(registry, field->Type, path.RightChop(dot + 1u));
			ASSERT_NE(field, nullptr) << FString(path).CStr();
			offset += field->Offset;
		}
		EXPECT_EQ(offset, expected[leaf]) << FString(path).CStr();
		EXPECT_EQ(GetMaterialLeafBit(static_cast<EMaterialLeaf>(leaf)), uint64 { 1u } << leaf);
		const bool bTexture = registry.Get(field->Type)->Kind == reflect::EKind::SoftAssetRef;
		if (bTexture)
		{
			ASSERT_LT(textures, MaterialTextureCount);
			EXPECT_EQ(static_cast<uint32>(MaterialTextureLeaves[textures]), leaf) << "texture leaves in leaf order";
			++textures;
		}
	}
	EXPECT_EQ(textures, MaterialTextureCount);
	EXPECT_EQ(MaterialAllLeavesMask, (uint64 { 1u } << 18u) - 1u);
}

TEST(MaterialDataTest, TheGenericReadersReadADocumentThroughTheSerializedNames)
{
	const reflect::TypeId material = reflect::core_types::Get().Material;
	const reflect::CDataTree tree = Parse(
		"$type: frt.Material\n"
		"$version: 4\n"
		"albedo:\n"
		"  color: [0.25, 0.5, 0.75, 1]\n"
		"  texture: { $asset: 0a1b2c3d4e5f40718293a4b5c6d7e8f9, path: /Project/T/A.png }\n"
		"metallic: 0.125\n"
		"roughness: 0.375\n"
		"emissive: { color: [1, 0.5, 0, 1], intensity: 4, texture: ~ }\n"
		"metallicRoughnessTexture: { $asset: 1b2c3d4e5f6041828394a5b6c7d8e9f0 }\n"
		"normal: { texture: { $asset: 2c3d4e5f607142939405a6b7c8d9e0f1 }, scale: 0.5 }\n"
		"occlusion: { strength: 0.25 }\n"
		"alpha: { mode: blend, cutoff: 0.75 }\n"
		"doubleSided: true\n"
		"specular: { factor: 0.5, ior: 1.25, transmission: 0.5 }\n");
	SMaterialData data;
	reflect::SWalkReport report;
	ASSERT_TRUE(reflect::ReadTyped(material, tree.GetRoot(), &data, {}, &report)) << report.Diagnostics.size();
	ExpectSameColor(data.Albedo.Color, SColor(0.25f, 0.5f, 0.75f, 1.0f), "albedo.color");
	EXPECT_EQ(
		data.Albedo.Texture.Id,
		assets::MakeAssetId64(assets::SAssetId { *assets::SGuid::Parse("0a1b2c3d4e5f40718293a4b5c6d7e8f9"), 0u }));
	EXPECT_EQ(BitsOf(data.Metallic), BitsOf(0.125f));
	EXPECT_EQ(BitsOf(data.Roughness), BitsOf(0.375f));
	ExpectSameColor(data.Emissive.Color, SColor(1.0f, 0.5f, 0.0f, 1.0f), "emissive.color");
	EXPECT_EQ(BitsOf(data.Emissive.Intensity), BitsOf(4.0f));
	EXPECT_TRUE(data.Emissive.Texture.IsNull());
	EXPECT_EQ(
		data.MetallicRoughnessTexture.Id,
		assets::MakeAssetId64(assets::SAssetId { *assets::SGuid::Parse("1b2c3d4e5f6041828394a5b6c7d8e9f0"), 0u }));
	EXPECT_EQ(
		data.Normal.Texture.Id,
		assets::MakeAssetId64(assets::SAssetId { *assets::SGuid::Parse("2c3d4e5f607142939405a6b7c8d9e0f1"), 0u }));
	EXPECT_EQ(BitsOf(data.Normal.Scale), BitsOf(0.5f));
	EXPECT_TRUE(data.Occlusion.Texture.IsNull());
	EXPECT_EQ(BitsOf(data.Occlusion.Strength), BitsOf(0.25f));
	EXPECT_EQ(data.Alpha.Mode, EAlphaMode::Blend);
	EXPECT_EQ(BitsOf(data.Alpha.Cutoff), BitsOf(0.75f));
	EXPECT_TRUE(data.bDoubleSided);
	EXPECT_EQ(BitsOf(data.Specular.Factor), BitsOf(0.5f));
	EXPECT_EQ(BitsOf(data.Specular.Ior), BitsOf(1.25f));
	EXPECT_EQ(BitsOf(data.Specular.Transmission), BitsOf(0.5f));

	// Instanceable groups merge per leaf: a base's colour and a document's texture of one group both survive.
	const reflect::CDataTree base = Parse("albedo: { color: [0.5, 0.5, 0.5, 1] }\nroughness: 0.25\n");
	const reflect::CDataTree own = Parse("albedo: { texture: { $asset: 0a1b2c3d4e5f40718293a4b5c6d7e8f9 } }\n");
	const reflect::HDataNode layers[] = { base.GetRoot(), own.GetRoot() };
	const reflect::CDataTree merged = reflect::MergeLayers(material, layers);
	EXPECT_TRUE(merged.Find("albedo.color").IsSequence());
	EXPECT_TRUE(merged.Find("albedo.texture").IsMap());
	EXPECT_EQ(merged.Find("roughness").GetText(), "0.25");
}

TEST(MaterialDataTest, EachLeafKeyAloneSetsOnlyItsBit)
{
	for (uint32 leaf = 0u; leaf < MaterialLeafCount; ++leaf)
	{
		const FStringView path = MaterialLeafPaths[leaf];
		const uint32 dot = path.Find('.');
		const FString text = dot == FStringView::NotFound
			? FString::Format("$type: frt.Material\n{}: 1\n", path)
			: FString::Format("$type: frt.Material\n{}:\n  {}: 1\n", path.Left(dot), path.RightChop(dot + 1u));
		EXPECT_EQ(MaskOf(text.View()), uint64 { 1u } << leaf) << text.CStr();
	}
}

TEST(MaterialDataTest, AllLeafKeysSetEveryBitAndNoLeafKeySetsNone)
{
	EXPECT_EQ(
		MaskOf("$type: frt.Material\n"
			"$version: 4\n"
			"albedo: { color: [1, 1, 1, 1], texture: ~ }\n"
			"metallic: 0\n"
			"roughness: 1\n"
			"emissive: { color: [0, 0, 0, 1], intensity: 0, texture: ~ }\n"
			"metallicRoughnessTexture: ~\n"
			"normal: { texture: ~, scale: 1 }\n"
			"occlusion: { texture: ~, strength: 1 }\n"
			"alpha: { mode: opaque, cutoff: 0.5 }\n"
			"doubleSided: false\n"
			"specular: { factor: 1, ior: 1.5, transmission: 0 }\n"),
		MaterialAllLeavesMask);
	EXPECT_EQ(MaskOf("$type: frt.Material\n$version: 4\n"), 0u);
	// `$`-keys, `base`, unknown keys and the legacy keys the conversion drops decide nothing.
	EXPECT_EQ(
		MaskOf(
			"$type: frt.Material\n$version: 4\n$note: a note\n"
			"base: { $asset: 0a1b2c3d4e5f40718293a4b5c6d7e8f9 }\nname: Duck\nshaders: { vertex: a, pixel: b }\ncull: front\n"
			"albedo: { colour: [1, 1, 1, 1] }\n"),
		0u);
}

TEST(MaterialDataTest, ANullOrATombstoneLeafValueSetsItsBit)
{
	EXPECT_EQ(
		MaskOf("metallicRoughnessTexture: ~\nalbedo: { texture: null }\nroughness: ~\nnormal:\n  scale:\n"),
		GetMaterialLeafBit(EMaterialLeaf::MetallicRoughnessTexture) | GetMaterialLeafBit(EMaterialLeaf::AlbedoTexture)
			| GetMaterialLeafBit(EMaterialLeaf::Roughness) | GetMaterialLeafBit(EMaterialLeaf::NormalScale));
}

TEST(MaterialDataTest, AGroupThatIsNullOrATombstoneDecidesAllItsLeaves)
{
	EXPECT_EQ(
		MaskOf("albedo: ~\n"),
		GetMaterialLeafBit(EMaterialLeaf::AlbedoColor) | GetMaterialLeafBit(EMaterialLeaf::AlbedoTexture));
	EXPECT_EQ(
		MaskOf("specular: null\nnormal:\n"),
		GetMaterialLeafBit(EMaterialLeaf::SpecularFactor) | GetMaterialLeafBit(EMaterialLeaf::SpecularIor)
			| GetMaterialLeafBit(EMaterialLeaf::SpecularTransmission) | GetMaterialLeafBit(EMaterialLeaf::NormalTexture)
			| GetMaterialLeafBit(EMaterialLeaf::NormalScale));
}

TEST(MaterialDataTest, AGroupThatIsEmptyOrAnotherNonMapValueAndADocumentThatIsNotAMapDecideNothing)
{
	EXPECT_EQ(MaskOf("normal: 3\nemissive: []\nocclusion: {}\nalpha: [ mode ]\n"), 0u);
	EXPECT_EQ(MaskOf("- albedo\n- metallic\n"), 0u);
	EXPECT_EQ(ComputeMaterialPresentMask(reflect::HDataNode()), 0u);
}


TEST(MaterialAssetTypeTest, FrtMaterialIsADocumentTypeBuiltByTheMaterialBuilderWithTheMaterialTypeAsItsLoader)
{
	const assets::CAssetTypeRegistry& registry = assets::CAssetTypeRegistry::Get();
	const assets::SAssetTypeEntry& entry = registry.Get(assets::EAssetTypeIndex::Material);
	EXPECT_EQ(entry.Name, "frt.Material");
	EXPECT_EQ(entry.DocumentType, "frt.Material");
	EXPECT_EQ(entry.DocumentBuilder, "Material");
	EXPECT_EQ(entry.Runtime, &assets::GetMaterialAssetType());
	EXPECT_EQ(entry.TypeVersion, MaterialTypeVersion);
	EXPECT_EQ(entry.Role, assets::EAssetRole::Secondary);
	EXPECT_EQ(assets::GetMaterialAssetType().GetInfo().Runtime, &assets::GetMaterialAssetType());
	EXPECT_EQ(assets::GetMaterialAssetType().GetInfo().Name, "frt.Material");

	// `$type: frt.Material` routes to it (the Document importer's FindByDocumentType), never to frt.DataAsset.
	const reflect::TypeId material = reflect::core_types::Get().Material;
	EXPECT_EQ(registry.FindByDocumentType(material), assets::EAssetTypeIndex::Material);
	EXPECT_EQ(assets::GetDefaultAssetType(material), assets::EAssetTypeIndex::Material);
	EXPECT_EQ(assets::GetReflectedTypeOf(assets::EAssetTypeIndex::Material), material);
}
