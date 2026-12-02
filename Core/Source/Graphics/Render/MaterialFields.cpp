#include "Graphics/Render/MaterialFields.h"

#include <type_traits>
#include <utility>


// The migrations' record and its conversions (MaterialFields.h; M9a decision 61).
namespace frt::graphics
{
namespace
{
// The legacy reader's enums are SMaterial's v9 ones, value for value, so a record and a payload convert without a table.
static_assert(std::is_same_v<std::underlying_type_t<ELegacyCullMode>, std::underlying_type_t<ECullMode>>);
static_assert(static_cast<uint8>(ELegacyCullMode::None) == static_cast<uint8>(ECullMode::None)
	&& static_cast<uint8>(ELegacyCullMode::Front) == static_cast<uint8>(ECullMode::Front)
	&& static_cast<uint8>(ELegacyCullMode::Back) == static_cast<uint8>(ECullMode::Back));
static_assert(std::is_same_v<std::underlying_type_t<ELegacyCompareFunc>, std::underlying_type_t<ECompareFunc>>);
static_assert(static_cast<uint8>(ELegacyCompareFunc::Never) == static_cast<uint8>(ECompareFunc::Never)
	&& static_cast<uint8>(ELegacyCompareFunc::Less) == static_cast<uint8>(ECompareFunc::Less)
	&& static_cast<uint8>(ELegacyCompareFunc::Equal) == static_cast<uint8>(ECompareFunc::Equal)
	&& static_cast<uint8>(ELegacyCompareFunc::LessEqual) == static_cast<uint8>(ECompareFunc::LessEqual)
	&& static_cast<uint8>(ELegacyCompareFunc::Greater) == static_cast<uint8>(ECompareFunc::Greater)
	&& static_cast<uint8>(ELegacyCompareFunc::NotEqual) == static_cast<uint8>(ECompareFunc::NotEqual)
	&& static_cast<uint8>(ELegacyCompareFunc::GreaterEqual) == static_cast<uint8>(ECompareFunc::GreaterEqual)
	&& static_cast<uint8>(ELegacyCompareFunc::Always) == static_cast<uint8>(ECompareFunc::Always));
}


SMaterialFields ToMaterialFields (const SMaterial& Material)
{
	SMaterialFields fields;
	fields.Name = Material.Name;
	fields.DiffuseAlbedo = Material.DiffuseAlbedo;
	fields.BaseColorTexturePath = Material.BaseColorTexturePath;
	fields.Metallic = Material.Metallic;
	fields.Roughness = Material.Roughness;
	fields.MetallicRoughnessTexturePath = Material.MetallicRoughnessTexturePath;
	fields.NormalTexturePath = Material.NormalTexturePath;
	fields.NormalScale = Material.NormalScale;
	fields.OcclusionTexturePath = Material.OcclusionTexturePath;
	fields.OcclusionStrength = Material.OcclusionStrength;
	fields.Emissive = Material.Emissive;
	fields.EmissiveIntensity = Material.EmissiveIntensity;
	fields.EmissiveTexturePath = Material.EmissiveTexturePath;
	fields.AlphaMode = Material.AlphaMode;
	fields.AlphaCutoff = Material.AlphaCutoff;
	fields.bDoubleSided = Material.bDoubleSided;
	fields.SpecularFactor = Material.SpecularFactor;
	fields.Ior = Material.Ior;
	fields.Transmission = Material.Transmission;
	fields.Flags = Material.Flags;
	fields.VertexShaderName = Material.VertexShaderName;
	fields.PixelShaderName = Material.PixelShaderName;
	fields.CullMode = static_cast<ELegacyCullMode>(Material.CullMode);
	fields.DepthFunc = static_cast<ELegacyCompareFunc>(Material.DepthFunc);
	fields.bDepthEnable = Material.bDepthEnable;
	fields.bDepthWrite = Material.bDepthWrite;
	fields.bAlphaBlend = Material.bAlphaBlend;
	return fields;
}

void SwapMaterialFields (SMaterialFields& Fields, SMaterial& Material) noexcept
{
	using std::swap;
	swap(Fields.Name, Material.Name);
	swap(Fields.DiffuseAlbedo, Material.DiffuseAlbedo);
	swap(Fields.BaseColorTexturePath, Material.BaseColorTexturePath);
	swap(Fields.Metallic, Material.Metallic);
	swap(Fields.Roughness, Material.Roughness);
	swap(Fields.MetallicRoughnessTexturePath, Material.MetallicRoughnessTexturePath);
	swap(Fields.NormalTexturePath, Material.NormalTexturePath);
	swap(Fields.NormalScale, Material.NormalScale);
	swap(Fields.OcclusionTexturePath, Material.OcclusionTexturePath);
	swap(Fields.OcclusionStrength, Material.OcclusionStrength);
	swap(Fields.Emissive, Material.Emissive);
	swap(Fields.EmissiveIntensity, Material.EmissiveIntensity);
	swap(Fields.EmissiveTexturePath, Material.EmissiveTexturePath);
	swap(Fields.AlphaMode, Material.AlphaMode);
	swap(Fields.AlphaCutoff, Material.AlphaCutoff);
	swap(Fields.bDoubleSided, Material.bDoubleSided);
	swap(Fields.SpecularFactor, Material.SpecularFactor);
	swap(Fields.Ior, Material.Ior);
	swap(Fields.Transmission, Material.Transmission);
	swap(Fields.Flags, Material.Flags);
	swap(Fields.VertexShaderName, Material.VertexShaderName);
	swap(Fields.PixelShaderName, Material.PixelShaderName);
	const ELegacyCullMode cullMode = Fields.CullMode;
	Fields.CullMode = static_cast<ELegacyCullMode>(Material.CullMode);
	Material.CullMode = static_cast<ECullMode>(cullMode);
	const ELegacyCompareFunc depthFunc = Fields.DepthFunc;
	Fields.DepthFunc = static_cast<ELegacyCompareFunc>(Material.DepthFunc);
	Material.DepthFunc = static_cast<ECompareFunc>(depthFunc);
	swap(Fields.bDepthEnable, Material.bDepthEnable);
	swap(Fields.bDepthWrite, Material.bDepthWrite);
	swap(Fields.bAlphaBlend, Material.bAlphaBlend);
}

SMaterialFields::operator SMaterial () const
{
	SMaterialFields fields = *this;
	SMaterial material;
	SwapMaterialFields(fields, material);
	return material;
}
}
