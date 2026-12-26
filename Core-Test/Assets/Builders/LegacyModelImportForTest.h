#pragma once

// v9's runtime model import, kept for the tests that compare with its frozen records (M9a piece R9b: module ABI 10 deleted
// the runtime's import, decision 18): ImportModelScene is the one import function over the one I/O system
// (ImportGltfScene over AssimpRecordingIo) with the test's own platform:: file source, and ImportLegacyMaterial the default
// v9's ImportMaterial(N) gave a model's Assimp material N - the model kernel's description (ConvertMaterial), the material's
// Assimp name (else "<stem>_mat<N>"), the shader names, each slot's texture file found next to the model (a percent-encoded
// URI's decoded spelling when only that names a file) relative to it, the emissive fixup only where the texture survives,
// and the flags v9's empty-mask apply derived. MeshKernel-Demo.txt's `default <hash>` lines pin it: their recorder text is
// this function's. Tests only.

#include <filesystem>
#include <optional>
#include <span>
#include <system_error>
#include <vector>

#include <assimp/scene.h>

#include "Assets/Pipeline/Builders/ModelKernel.h"
#include "Assets/Pipeline/Importers/AssimpRecordingIo.h"
#include "Assets/Pipeline/Importers/GltfTranslate.h"
#include "Graphics/Render/MaterialFields.h"
#include "Platform/FileSystem.h"


namespace frt::test::models
{
// Assimp reads the root and its side files through the platform filesystem.
class CModelFileSource final : public assets::IGltfFileSource
{
public:
	explicit CModelFileSource (const std::filesystem::path& InFile)
		: File(InFile)
	{}

	virtual std::optional<std::span<const uint8>> ReadRoot () override
	{
		if (!Root)
		{
			Root = platform::ReadFileBytes(File);
		}
		return Root ? std::optional<std::span<const uint8>>(*Root) : std::nullopt;
	}

	virtual std::optional<std::vector<uint8>> Read (FStringView Name) override
	{
		return platform::ReadFileBytes(Name.ToPath());
	}

private:
	std::filesystem::path File;
	std::optional<std::vector<uint8>> Root;
};


inline bool ImportModelScene (const std::filesystem::path& File, assets::CGltfScene& Out, FString& Error)
{
	const FString name = FString::FromPath(File);
	CModelFileSource files(File);
	assets::CAssimpRecordingIo io(files, name.View());
	return assets::ImportGltfScene(io.GetIoSystem(), name.View(), assets::SModelSettingsEcho {}, Out, Error);
}


namespace legacy_model_import
{
using namespace graphics;

// The v9 import used the decoded URI when only that spelling named an existing file.
inline std::filesystem::path ToTexturePath (
	FStringView Uri,
	FStringView DecodedUri,
	const std::filesystem::path& ModelDir)
{
	if (Uri.IsEmpty())
	{
		return {};
	}
	std::filesystem::path path = Uri.ToPath();
	std::error_code ec;
	if (!DecodedUri.IsEmpty() && !std::filesystem::exists(ModelDir / path, ec))
	{
		std::filesystem::path decodedPath = DecodedUri.ToPath();
		if (std::filesystem::exists(ModelDir / decodedPath, ec))
		{
			return decodedPath;
		}
	}
	return path;
}

// Assimp reports texture URIs as authored (relative to the model). Materials live next to the
// model, so a relative URI already resolves against the material file; absolute ones are made
// relative to keep the asset relocatable. Written with '/', as asset files store paths.
inline FString MakeMaterialRelative (const std::filesystem::path& TexturePath, const std::filesystem::path& MaterialDir)
{
	if (TexturePath.empty() || !TexturePath.is_absolute())
	{
		return FString::FromPath(TexturePath, EPathStyle::Generic);
	}
	std::error_code ec;
	const std::filesystem::path rel = std::filesystem::relative(TexturePath, MaterialDir, ec);
	return FString::FromPath(ec ? TexturePath : rel, EPathStyle::Generic);
}

// A model material's default as the runtime imported it until M9a (ImportMaterial): the model kernel's description
// (ConvertMaterial: the factors, the emissive-texture fixup and each slot's URI), the material's Assimp name (else
// FallbackName), the shader names, and each slot's texture file found next to the model (ToTexturePath) relative to it.
inline SMaterialFields MakeDefaultMaterial (
	const aiMaterial& Material,
	const assets::SModelMaterial& Description,
	FStringView FallbackName,
	const std::filesystem::path& MaterialDir)
{
	static_assert(
		static_cast<uint8>(assets::EModelAlphaMode::Opaque) == static_cast<uint8>(EAlphaMode::Opaque)
		&& static_cast<uint8>(assets::EModelAlphaMode::Mask) == static_cast<uint8>(EAlphaMode::Mask)
		&& static_cast<uint8>(assets::EModelAlphaMode::Blend) == static_cast<uint8>(EAlphaMode::Blend));

	SMaterialFields material;
	aiString aiName;
	material.Name = Material.Get(AI_MATKEY_NAME, aiName) == AI_SUCCESS && aiName.length > 0
		? FStringView(aiName.data, aiName.length)
		: FallbackName;
	material.VertexShaderName = "VertexShader";
	material.PixelShaderName = "PixelShader";

	material.DiffuseAlbedo =
		SColor(Description.BaseColor[0], Description.BaseColor[1], Description.BaseColor[2], Description.BaseColor[3]);
	material.Metallic = Description.Metallic;
	material.Roughness = Description.Roughness;
	material.Emissive = SColor(Description.Emissive[0], Description.Emissive[1], Description.Emissive[2], 1.0f);
	material.EmissiveIntensity = Description.EmissiveIntensity;
	material.AlphaMode = static_cast<EAlphaMode>(Description.AlphaMode);
	material.AlphaCutoff = Description.AlphaCutoff;
	material.bDoubleSided = Description.bDoubleSided;
	material.SpecularFactor = Description.SpecularFactor;
	material.Ior = Description.Ior;
	material.Transmission = Description.Transmission;

	const auto texture = [&] (assets::EModelMaterialSlot Slot)
	{
		const uint32 slot = static_cast<uint32>(Slot);
		return MakeMaterialRelative(
			ToTexturePath(Description.SlotUris[slot].View(), Description.SlotDecodedUris[slot].View(), MaterialDir),
			MaterialDir);
	};
	material.BaseColorTexturePath = texture(assets::EModelMaterialSlot::BaseColor);
	material.NormalTexturePath = texture(assets::EModelMaterialSlot::Normal);
	material.MetallicRoughnessTexturePath = texture(assets::EModelMaterialSlot::MetallicRoughness);
	material.EmissiveTexturePath = texture(assets::EModelMaterialSlot::Emissive);
	material.OcclusionTexturePath = texture(assets::EModelMaterialSlot::Occlusion);

	// The legacy fixup required a surviving texture path. Relativizing a path on another root can clear it.
	if (material.EmissiveTexturePath.IsEmpty()
		&& !Description.SlotUris[static_cast<uint32>(assets::EModelMaterialSlot::Emissive)].IsEmpty())
	{
		aiMaterial withoutTexture;
		aiMaterial::CopyPropertyList(&withoutTexture, &Material);
		withoutTexture.RemoveProperty(AI_MATKEY_TEXTURE(aiTextureType_EMISSIVE, 0));
		assets::SModelMaterial factors;
		assets::ConvertMaterial(withoutTexture, factors);
		material.Emissive = SColor(factors.Emissive[0], factors.Emissive[1], factors.Emissive[2], 1.0f);
		material.EmissiveIntensity = factors.EmissiveIntensity;
	}
	return material;
}
}


// Reproduce v9's no-override material default, including the flags derived by its empty-mask apply.
inline graphics::SMaterialFields ImportLegacyMaterial (
	const aiScene& Scene,
	uint32 Index,
	const std::filesystem::path& File)
{
	const aiMaterial& source = *Scene.mMaterials[Index];
	assets::SModelMaterial description;
	assets::ConvertMaterial(source, description);
	const FString fallback = FString::Format("{}_mat{}", FString::FromPath(File.stem()), Index);
	graphics::SMaterialFields material =
		legacy_model_import::MakeDefaultMaterial(source, description, fallback.View(), File.parent_path());
	material.Flags << (graphics::EMaterialFlags::UseBaseColorTexture + !material.BaseColorTexturePath.IsEmpty());
	material.bAlphaBlend = material.AlphaMode == graphics::EAlphaMode::Blend;
	return material;
}
}
