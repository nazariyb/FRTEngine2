#include "Graphics/Render/MaterialFields.h"

#include "Assets/Catalog/Catalog.h"


// The migrations' record and its conversion from a payload (MaterialFields.h; M9a decision 61).
namespace frt::graphics
{
namespace
{
// A texture field of the record: the mount path of the record Texture names (empty for none, and without a catalog).
FString ToTexturePath (const assets::TSoftAssetRef<STexture>& Texture, const assets::ICatalog* Catalog)
{
	FString path;
	if (Texture.Id.IsValid() && Catalog != nullptr)
	{
		Catalog->GetDebugName(Texture.Id, path);
	}
	return path;
}
}


SMaterialFields ToMaterialFields (const SMaterial& Material, const assets::ICatalog* Catalog)
{
	SMaterialFields fields;
	fields.Name = Material.Name;
	fields.DiffuseAlbedo = Material.DiffuseAlbedo;
	fields.BaseColorTexturePath = ToTexturePath(Material.BaseColorTexture, Catalog);
	fields.Metallic = Material.Metallic;
	fields.Roughness = Material.Roughness;
	fields.MetallicRoughnessTexturePath = ToTexturePath(Material.MetallicRoughnessTexture, Catalog);
	fields.NormalTexturePath = ToTexturePath(Material.NormalTexture, Catalog);
	fields.NormalScale = Material.NormalScale;
	fields.OcclusionTexturePath = ToTexturePath(Material.OcclusionTexture, Catalog);
	fields.OcclusionStrength = Material.OcclusionStrength;
	fields.Emissive = Material.Emissive;
	fields.EmissiveIntensity = Material.EmissiveIntensity;
	fields.EmissiveTexturePath = ToTexturePath(Material.EmissiveTexture, Catalog);
	fields.AlphaMode = Material.AlphaMode;
	fields.AlphaCutoff = Material.AlphaCutoff;
	fields.bDoubleSided = Material.bDoubleSided;
	fields.SpecularFactor = Material.SpecularFactor;
	fields.Ior = Material.Ior;
	fields.Transmission = Material.Transmission;
	fields.Flags = Material.Flags;
	return fields;
}
}
