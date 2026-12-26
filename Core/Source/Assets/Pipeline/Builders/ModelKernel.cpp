#include "Assets/Pipeline/Builders/ModelKernel.h"

#include <initializer_list>
#include <optional>
#include <utility>

#include <assimp/GltfMaterial.h>
#include <assimp/material.h>
#include <assimp/scene.h>

#include "Text/Uri.h"


// The model kernel (ModelKernel.h; M9a decisions 11, 18, 19): SRenderModel::LoadFromFile's conversion of an imported scene
// and ImportMaterial's reading of a material (Graphics/Model.cpp until M9a), lifted unchanged - the same reads in the same
// order on the same types - so Translate and the golden (MeshKernel-Demo.txt) produce the bytes the runtime made. Pure: the
// scene and the material are read, nothing else; no file is probed (the caller chooses the texture files, decision 15).
namespace frt::assets
{
namespace
{
using graphics::SVertex;

// The first texture of the slot's types that the material names, as Assimp reports it (glTF: the URI as written); empty
// for none. Assimp's glTF importer reports the packed metallic-roughness texture as its own type since Assimp 6, as
// UNKNOWN before, and also as METALNESS and DIFFUSE_ROUGHNESS: the candidates are tried in this order.
FString FindTextureUri (
	const aiMaterial& Material,
	std::initializer_list<std::pair<aiTextureType, unsigned int>> Candidates)
{
	for (const auto& [type, index] : Candidates)
	{
		if (Material.GetTextureCount(type) <= index)
		{
			continue;
		}
		aiString name;
		if (Material.GetTexture(type, index, &name) == AI_SUCCESS && name.length > 0)
		{
			return FString(FStringView(name.data, name.length));
		}
	}
	return {};
}
}


bool ConvertModel (const aiScene& Scene, const SModelConvertOptions& Options, SModelStreams& Out, FString& Error)
{
	Out = SModelStreams {};
	if (Scene.mNumMeshes > 0u && Scene.mMeshes == nullptr)
	{
		Error = FString::Format("the scene counts {} meshes and holds none", Scene.mNumMeshes);
		return false;
	}
	for (uint32 i = 0; i < Scene.mNumMeshes; ++i)
	{
		if (Scene.mMeshes[i] == nullptr)
		{
			Error = FString::Format("mesh {} of {} is missing", i, Scene.mNumMeshes);
			return false;
		}
	}

	// Sections: one per aiMesh with triangles and normals, section-local indices into one shared vertex and index stream.
	uint32 indexNum = 0u;
	uint32 vertexNum = 0u;
	std::vector<uint32> sourceMeshes;
	for (uint32 i = 0; i < Scene.mNumMeshes; ++i)
	{
		const aiMesh* srcMesh = Scene.mMeshes[i];
		if (!(srcMesh->mPrimitiveTypes & aiPrimitiveType_TRIANGLE) || !srcMesh->mNormals)
		{
			continue;
		}
		SModelSection& section = Out.Sections.emplace_back();
		section.MaterialIndex = srcMesh->mMaterialIndex;
		section.IndexOffset = indexNum;
		section.VertexOffset = vertexNum;
		section.IndexCount = srcMesh->mNumFaces * 3u;
		section.VertexCount = srcMesh->mNumVertices;
		sourceMeshes.push_back(i);
		indexNum += section.IndexCount;
		vertexNum += section.VertexCount;
	}

	Out.Vertices.resize(vertexNum);
	Out.Indices.resize(indexNum);

	// ScaleFactor (decision 11) scales positions only, after PreTransformVertices; 1 leaves every bit as Assimp gave it.
	const bool bScale = Options.ScaleFactor != 1.0;
	const auto scale = [&] (float Value)
	{
		return bScale ? static_cast<float>(static_cast<double>(Value) * Options.ScaleFactor) : Value;
	};

	for (size_t s = 0; s < Out.Sections.size(); ++s)
	{
		const SModelSection& section = Out.Sections[s];
		const aiMesh* srcMesh = Scene.mMeshes[sourceMeshes[s]];

		for (uint32 v = 0; v < section.VertexCount; ++v)
		{
			SVertex& vertex = Out.Vertices[section.VertexOffset + v];
			const aiVector3D& p = srcMesh->mVertices[v];
			const aiVector3D& n = srcMesh->mNormals[v];
			vertex.Position = Vector3f(scale(p.x), scale(p.y), scale(p.z));
			vertex.Normal = Vector3f(n.x, n.y, n.z);

			Vector3f tangent = Vector3f(1.0f, 0.0f, 0.0f);
			Vector3f bitangent = Vector3f(0.0f, 0.0f, 1.0f);
			if (srcMesh->mTangents && srcMesh->mBitangents)
			{
				const aiVector3D& t = srcMesh->mTangents[v];
				const aiVector3D& b = srcMesh->mBitangents[v];
				tangent = Vector3f(t.x, t.y, t.z);
				// After FlipUVs assimp's bitangent points along +v of the top-left UV space,
				// while glTF (OpenGL-convention) normal maps encode +Y toward -v. The shader
				// rebuilds the bitangent as cross(N, T) * sign, so store the glTF one: -b.
				bitangent = Vector3f(-b.x, -b.y, -b.z);
			}
			vertex.Tangent = tangent;
			vertex.Bitangent = bitangent;

			if (srcMesh->mTextureCoords[0])
			{
				vertex.Uv.x = srcMesh->mTextureCoords[0][v].x;
				vertex.Uv.y = srcMesh->mTextureCoords[0][v].y;
			}
			else
			{
				vertex.Uv = Vector2f(0.0f, 0.0f);
			}

			if (srcMesh->mColors[0])
			{
				const aiColor4D& c = srcMesh->mColors[0][v];
				vertex.Color = DirectX::XMFLOAT4(c.r, c.g, c.b, c.a);
			}
			else
			{
				vertex.Color = DirectX::XMFLOAT4(1.0f, 1.0f, 1.0f, 1.0f);
			}
		}

		for (uint32 f = 0; f < srcMesh->mNumFaces; ++f)
		{
			const aiFace& face = srcMesh->mFaces[f];
			uint32* indices = &Out.Indices[section.IndexOffset + f * 3u];
			if (face.mNumIndices == 3u)
			{
				// A face naming a vertex past its mesh is refused, not copied: the index would reach the GPU's index buffer and
				// the BLAS, and ComputeMeshDerived reads the vertices it names. Assimp's glTF importer already drops such faces
				// (glTF2Importer.cpp's SetFaceAndAdvance3), so no valid model's output changes.
				for (uint32 i = 0u; i < 3u; ++i)
				{
					if (face.mIndices[i] >= srcMesh->mNumVertices)
					{
						const FString name(FStringView(srcMesh->mName.data, srcMesh->mName.length));
						Error = FString::Format(
							"mesh {}{}: face {} names vertex {}, past its {} vertices", sourceMeshes[s],
							name.IsEmpty() ? FString() : FString::Format(" '{}'", name), f, face.mIndices[i],
							srcMesh->mNumVertices);
						Out = SModelStreams {};
						return false;
					}
				}
				indices[0] = face.mIndices[0];
				indices[1] = face.mIndices[1];
				indices[2] = face.mIndices[2];
			}
			else
			{
				indices[0] = indices[1] = indices[2] = 0u;   // degenerate, invisible
			}
		}
	}
	return true;
}

void ConvertMaterial (const aiMaterial& Material, SModelMaterial& Out)
{
	FString label = std::move(Out.Label);
	const uint32 gltfIndex = Out.GltfIndex;
	Out = SModelMaterial {};
	Out.Label = std::move(label);
	Out.GltfIndex = gltfIndex;

	aiColor4D baseColor(1.0f, 1.0f, 1.0f, 1.0f);
	if (Material.Get(AI_MATKEY_BASE_COLOR, baseColor) == AI_SUCCESS
		|| Material.Get(AI_MATKEY_COLOR_DIFFUSE, baseColor) == AI_SUCCESS)
	{
		Out.BaseColor[0] = baseColor.r;
		Out.BaseColor[1] = baseColor.g;
		Out.BaseColor[2] = baseColor.b;
		Out.BaseColor[3] = baseColor.a;
	}

	// glTF defaults are metallic 1, roughness 1 (the factors multiply the texture). Formats
	// without PBR keys get a dielectric.
	float metallic = 0.0f;
	Out.Metallic = Material.Get(AI_MATKEY_METALLIC_FACTOR, metallic) == AI_SUCCESS ? metallic : 0.0f;
	float roughness = 1.0f;
	if (Material.Get(AI_MATKEY_ROUGHNESS_FACTOR, roughness) == AI_SUCCESS)
	{
		Out.Roughness = roughness;
	}

	aiColor3D emissive(0.0f, 0.0f, 0.0f);
	if (Material.Get(AI_MATKEY_COLOR_EMISSIVE, emissive) == AI_SUCCESS)
	{
		Out.Emissive[0] = emissive.r;
		Out.Emissive[1] = emissive.g;
		Out.Emissive[2] = emissive.b;
		const bool bAnyEmission = emissive.r > 0.0f || emissive.g > 0.0f || emissive.b > 0.0f;
		float strength = 1.0f;
		Material.Get(AI_MATKEY_EMISSIVE_INTENSITY, strength);
		Out.EmissiveIntensity = bAnyEmission ? strength : 0.0f;
	}

	aiString alphaMode;
	if (Material.Get(AI_MATKEY_GLTF_ALPHAMODE, alphaMode) == AI_SUCCESS)
	{
		const FStringView mode(alphaMode.data, alphaMode.length);
		Out.AlphaMode = mode == "MASK"
			? EModelAlphaMode::Mask
			: (mode == "BLEND" ? EModelAlphaMode::Blend : EModelAlphaMode::Opaque);
	}
	Material.Get(AI_MATKEY_GLTF_ALPHACUTOFF, Out.AlphaCutoff);

	int twoSided = 0;
	if (Material.Get(AI_MATKEY_TWOSIDED, twoSided) == AI_SUCCESS)
	{
		Out.bDoubleSided = twoSided != 0;
	}

	float specularFactor = 1.0f;
	if (Material.Get(AI_MATKEY_SPECULAR_FACTOR, specularFactor) == AI_SUCCESS)
	{
		Out.SpecularFactor = specularFactor;
	}
	Material.Get(AI_MATKEY_REFRACTI, Out.Ior);
	Material.Get(AI_MATKEY_TRANSMISSION_FACTOR, Out.Transmission);

	// Each slot's texture as Assimp reports it, and its URI escapes decoded (only a caller's probe tells which names a file).
	const auto slot =
		[&] (EModelMaterialSlot Slot, std::initializer_list<std::pair<aiTextureType, unsigned int>> Candidates)
	{
		const uint32 index = static_cast<uint32>(Slot);
		Out.SlotUris[index] = FindTextureUri(Material, Candidates);
		if (std::optional<FString> decoded = text::DecodeUriEscapes(Out.SlotUris[index].View()))
		{
			Out.SlotDecodedUris[index] = std::move(*decoded);
		}
	};
	slot(EModelMaterialSlot::BaseColor, { { aiTextureType_BASE_COLOR, 0u }, { aiTextureType_DIFFUSE, 0u } });
	slot(EModelMaterialSlot::Normal, { { aiTextureType_NORMALS, 0u } });
	slot(
		EModelMaterialSlot::MetallicRoughness,
		{
			{ aiTextureType_GLTF_METALLIC_ROUGHNESS, 0u },
			{ aiTextureType_UNKNOWN, 0u },
			{ aiTextureType_METALNESS, 0u },
			{ aiTextureType_DIFFUSE_ROUGHNESS, 0u }
		});
	slot(EModelMaterialSlot::Emissive, { { aiTextureType_EMISSIVE, 0u } });
	slot(EModelMaterialSlot::Occlusion, { { aiTextureType_LIGHTMAP, 0u }, { aiTextureType_AMBIENT_OCCLUSION, 0u } });

	// An emissive texture with a zero factor would be invisible; exporters that only set the
	// texture mean "emit what the texture says".
	if (!Out.SlotUris[static_cast<uint32>(EModelMaterialSlot::Emissive)].IsEmpty() && Out.EmissiveIntensity <= 0.0f)
	{
		Out.Emissive[0] = 1.0f;
		Out.Emissive[1] = 1.0f;
		Out.Emissive[2] = 1.0f;
		Out.EmissiveIntensity = 1.0f;
	}
}
}
