#include "Model.h"

#include <stdlib.h>
#include <atomic>
#include <filesystem>
#include <optional>
#include <utility>
#include <assimp/Importer.hpp>
#include <assimp/postprocess.h>
#include <assimp/scene.h>
#include <assimp/GltfMaterial.h>
#include <assimp/material.h>

#include <cstdio>
#include <cstring>

#include "Mesh.h"
#include "Assets/Pipeline/Builders/ModelKernel.h"
#include "Assets/Types/MeshTypes.h"
#include "Containers/String.h"
#include "Graphics/AssimpWideIO.h"
#include "Memory/Memory.h"

#include "Render/MaterialLibrary.h"
#include "Render/MaterialUseRecorder.h"


namespace frt::graphics
{
namespace
{
// Assimp reports a URI as written (glTF), so an escaped name ("Brick%20Wall.png") is decoded when
// only the decoded form names a file next to the model - as CAssimpWideIOSystem opens the model's
// buffers. Embedded textures ("*N") have no escapes. Uri and DecodedUri are the model kernel's
// (ConvertMaterial: the URI as written, and its escapes decoded, empty when it has none); empty Uri:
// no texture. The probe of the runtime import until R9b (M9a decision 15: Translate's is the registry's).
std::filesystem::path ToTexturePath (FStringView Uri, FStringView DecodedUri, const std::filesystem::path& ModelDir)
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
FString MakeMaterialRelative (const std::filesystem::path& TexturePath, const std::filesystem::path& MaterialDir)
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
SMaterial MakeDefaultMaterial (const aiMaterial& Material, const assets::SModelMaterial& Description, FStringView FallbackName,
	const std::filesystem::path& MaterialDir)
{
	static_assert(static_cast<uint8>(assets::EModelAlphaMode::Opaque) == static_cast<uint8>(EAlphaMode::Opaque)
		&& static_cast<uint8>(assets::EModelAlphaMode::Mask) == static_cast<uint8>(EAlphaMode::Mask)
		&& static_cast<uint8>(assets::EModelAlphaMode::Blend) == static_cast<uint8>(EAlphaMode::Blend));

	SMaterial m;
	aiString aiName;
	m.Name = Material.Get(AI_MATKEY_NAME, aiName) == AI_SUCCESS && aiName.length > 0 ? FStringView(aiName.data, aiName.length) : FallbackName;
	m.VertexShaderName = "VertexShader";
	m.PixelShaderName = "PixelShader";

	m.DiffuseAlbedo = SColor(Description.BaseColor[0], Description.BaseColor[1], Description.BaseColor[2], Description.BaseColor[3]);
	m.Metallic = Description.Metallic;
	m.Roughness = Description.Roughness;
	m.Emissive = SColor(Description.Emissive[0], Description.Emissive[1], Description.Emissive[2], 1.0f);
	m.EmissiveIntensity = Description.EmissiveIntensity;
	m.AlphaMode = static_cast<EAlphaMode>(Description.AlphaMode);
	m.AlphaCutoff = Description.AlphaCutoff;
	m.bDoubleSided = Description.bDoubleSided;
	m.SpecularFactor = Description.SpecularFactor;
	m.Ior = Description.Ior;
	m.Transmission = Description.Transmission;

	const auto texture = [&] (assets::EModelMaterialSlot Slot)
	{
		const uint32 slot = static_cast<uint32>(Slot);
		return MakeMaterialRelative(ToTexturePath(Description.SlotUris[slot].View(), Description.SlotDecodedUris[slot].View(), MaterialDir),
			MaterialDir);
	};
	m.BaseColorTexturePath = texture(assets::EModelMaterialSlot::BaseColor);
	m.NormalTexturePath = texture(assets::EModelMaterialSlot::Normal);
	m.MetallicRoughnessTexturePath = texture(assets::EModelMaterialSlot::MetallicRoughness);
	m.EmissiveTexturePath = texture(assets::EModelMaterialSlot::Emissive);
	m.OcclusionTexturePath = texture(assets::EModelMaterialSlot::Occlusion);

	// The kernel applies the emissive-texture fixup when the material names an emissive texture (the URI as written: it
	// probes nothing); ImportMaterial applied it when the texture path found above was not empty. They differ only where
	// MakeMaterialRelative empties a URI - an absolute path on another root than the model's, which std::filesystem::relative
	// makes an empty path with no error - and there ImportMaterial had neither the texture nor the fixup: so has this, with
	// the factors the kernel reads from the material without its emissive texture. Until R9b deletes this import.
	if (m.EmissiveTexturePath.IsEmpty() && !Description.SlotUris[static_cast<uint32>(assets::EModelMaterialSlot::Emissive)].IsEmpty())
	{
		aiMaterial withoutTexture;
		aiMaterial::CopyPropertyList(&withoutTexture, &Material);
		withoutTexture.RemoveProperty(AI_MATKEY_TEXTURE(aiTextureType_EMISSIVE, 0));
		assets::SModelMaterial factors;
		assets::ConvertMaterial(withoutTexture, factors);
		m.Emissive = SColor(factors.Emissive[0], factors.Emissive[1], factors.Emissive[2], 1.0f);
		m.EmissiveIntensity = factors.EmissiveIntensity;
	}
	return m;
}
}

SRenderModel SRenderModel::LoadFromFile (const std::filesystem::path& File, const std::filesystem::path& TextureOverride, CMaterialLibrary& MaterialLibrary)
{
	// Coordinate conventions. glTF assets face +Z with +Y up, so in the asset's own frame +X is
	// its left: that is exactly the engine's LUF frame, and positions, normals and tangents
	// import unchanged (an X flip here mirrors every model). The render-space conversion
	// (negate world X) happens once, on the instance transform.
	//
	// UVs: assimp stores bottom-left-origin UVs; FlipUVs restores glTF's top-left origin, which
	// is also D3D's, and negates the bitangents to match.
	Assimp::Importer importer;
	// Opens the model and its side files (buffers) by their UTF-16 names, which Assimp's own
	// handler cannot do for every name Windows allows (AssimpWideIO.h). The importer owns it.
	importer.SetIOHandler(new CAssimpWideIOSystem());
	importer.SetPropertyInteger(AI_CONFIG_PP_SBP_REMOVE, aiPrimitiveType_POINT | aiPrimitiveType_LINE);
	const FString fileName = FString::FromPath(File);
	// Every Assimp import is counted (M9a decision 18: the host lines' `imports`).
	assets::NoteModelImport();
	const aiScene* scene = importer.ReadFile(
		fileName.CStr(),
		aiProcess_Triangulate |
		aiProcess_SortByPType |
		aiProcess_OptimizeMeshes |
		aiProcess_FlipUVs |
		aiProcess_PreTransformVertices |
		aiProcess_GenSmoothNormals |
		aiProcess_CalcTangentSpace);
	if (!scene || scene->mFlags & AI_SCENE_FLAGS_INCOMPLETE || !scene->mRootNode)
	{
		std::fprintf(stderr, "[model] failed to import %s: %s\n", fileName.CStr(), importer.GetErrorString());
		frt_assert(false);
		return {};
	}

	// The flattened streams and the sections, through the model kernel (M9a decision 18), as Translate makes them.
	assets::SModelStreams streams;
	FString convertError;
	if (!assets::ConvertModel(*scene, assets::SModelConvertOptions {}, streams, convertError))
	{
		std::fprintf(stderr, "[model] failed to import %s: %s\n", fileName.CStr(), convertError.CStr());
		frt_assert(false);
		return {};
	}

	SRenderModel result;
	result.SourcePath = File;

	const std::filesystem::path materialDir = File.parent_path();
	const FString materialBaseName = FString::FromPath(File.stem());


	result.Materials = TArray<memory::TRefShared<SMaterial>>(scene->mNumMaterials);
	for (uint32 materialIndex = 0; materialIndex < scene->mNumMaterials; ++materialIndex)
	{
		const aiMaterial* material = scene->mMaterials[materialIndex];
		frt_assert(material);

		const FString materialName = FString::Format("{}_mat{}", materialBaseName, materialIndex);
		assets::SModelMaterial description;
		assets::ConvertMaterial(*material, description);
		SMaterial defaultMaterial = MakeDefaultMaterial(*material, description, materialName, materialDir);

		// Optional override used by the demo for models whose glTF lacks a base colour texture.
		if (!TextureOverride.empty() && defaultMaterial.BaseColorTexturePath.IsEmpty())
		{
			std::error_code ec;
			const std::filesystem::path abs = std::filesystem::absolute(TextureOverride, ec);
			defaultMaterial.BaseColorTexturePath = MakeMaterialRelative(abs, std::filesystem::absolute(materialDir, ec));
		}

		const std::filesystem::path materialPath = materialDir / (materialName + ".frtmat.yml").ToPath();
		// A model's call, not game code's (M7 decision 9): the material-use recorder names this model and index.
		const SMaterialCallerScope caller(File, materialIndex);
		result.Materials.Add(MaterialLibrary.LoadOrCreateMaterial(materialPath, defaultMaterial));
	}

	// Sections: one per aiMesh with triangles and normals, section-local indices into one shared vertex/index buffer, as the
	// kernel made them (SourceMesh, the importer's own bookkeeping, is not kept: nothing reads it).
	result.Sections = TArray<SRenderSection>(scene->mNumMeshes);
	for (const assets::SModelSection& from : streams.Sections)
	{
		SRenderSection& section = result.Sections.Add();
		section.MaterialIndex = from.MaterialIndex;
		section.IndexOffset = from.IndexOffset;
		section.VertexOffset = from.VertexOffset;
		section.IndexCount = from.IndexCount;
		section.VertexCount = from.VertexCount;
	}

	result.Vertices.SetSizeUninitialized(static_cast<uint32>(streams.Vertices.size()));
	result.Indices.SetSizeUninitialized(static_cast<uint32>(streams.Indices.size()));
	if (!streams.Vertices.empty())
	{
		std::memcpy(result.Vertices.GetData(), streams.Vertices.data(), streams.Vertices.size() * sizeof(SVertex));
	}
	if (!streams.Indices.empty())
	{
		std::memcpy(result.Indices.GetData(), streams.Indices.data(), streams.Indices.size() * sizeof(uint32));
	}

	return result;
}

namespace
{
std::atomic<uint64> NextModelIdentity { 1u };
}

SRenderModel::SIdentity::SIdentity ()
	: Value(NextModelIdentity.fetch_add(1u, std::memory_order_relaxed))
{
}

SRenderModel::SIdentity::SIdentity (const SIdentity&)
	: SIdentity()
{
}

SRenderModel::SIdentity& SRenderModel::SIdentity::operator= (const SIdentity&)
{
	Value = NextModelIdentity.fetch_add(1u, std::memory_order_relaxed);
	return *this;
}

SRenderModel SRenderModel::FromMesh (SMesh&& Mesh, memory::TRefShared<SMaterial> Material)
{
	SRenderModel result;
	result.Vertices = std::move(Mesh.Vertices);
	result.Indices = std::move(Mesh.Indices);

	if (Material)
	{
		result.Materials.Add(Material);
	}
	else
	{
		memory::TRefShared<SMaterial> material = memory::NewShared<SMaterial>();
		material->VertexShaderName = "VertexShader";
		material->PixelShaderName = "PixelShader";
		result.Materials.Add(material);
	}

	SRenderSection& section = result.Sections.Add();
	section.IndexOffset = 0u;
	section.VertexOffset = 0u;
	section.IndexCount = result.Indices.Count();
	section.VertexCount = result.Vertices.Count();
	section.MaterialIndex = 0u;

	// TODO: map Mesh.Texture to a texture slot when materials land.
	return result;
}
}
