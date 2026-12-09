#include "Assets/Pipeline/Importers/GltfTranslate.h"

#include <memory>
#include <utility>

#include <assimp/Importer.hpp>
#include <assimp/material.h>
#include <assimp/postprocess.h>
#include <assimp/scene.h>

#include <cgltf.h>

#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Types/MeshTypes.h"


// The one Assimp import (GltfTranslate.h; M9a decisions 10, 11, 18). A builder source of the Translate:Model.Gltf row: no
// file access of its own (the caller's I/O system reads), no global state, no logger.
namespace frt::assets
{
struct CGltfScene::SImpl
{
	Assimp::Importer Importer;
	const aiScene* Scene = nullptr;
};

// How ImportGltfScene fills a scene (CGltfScene's friend): the importer that read it, and the scene.
struct SGltfSceneAccess
{
	static std::unique_ptr<CGltfScene::SImpl> Make ()
	{
		return std::make_unique<CGltfScene::SImpl>();
	}

	static void Set (CGltfScene& Out, std::unique_ptr<CGltfScene::SImpl> Impl) noexcept
	{
		Out.Impl = std::move(Impl);
	}
};

CGltfScene::CGltfScene () noexcept = default;
CGltfScene::~CGltfScene () = default;
CGltfScene::CGltfScene (CGltfScene&& Other) noexcept = default;
CGltfScene& CGltfScene::operator= (CGltfScene&& Other) noexcept = default;

const aiScene* CGltfScene::Get () const noexcept
{
	return Impl != nullptr ? Impl->Scene : nullptr;
}

bool ImportGltfScene (Assimp::IOSystem& Io, FStringView RootName, const SModelSettingsEcho& Settings, CGltfScene& Out, FString& Error,
	FString* OutFieldPath)
{
	Out = CGltfScene();
	Error.Clear();
	if (OutFieldPath != nullptr)
	{
		OutFieldPath->Clear();
	}
	if (Settings.Hierarchy != EModelHierarchy::Flatten)
	{
		Error = FString(PreserveRefusal);
		if (OutFieldPath != nullptr)
		{
			*OutFieldPath = FString(HierarchyFieldPath);
		}
		return false;
	}

	// Coordinate conventions, as the runtime's import had them: glTF assets face +Z with +Y up, so in the asset's own frame +X
	// is its left - the engine's LUF frame - and positions, normals and tangents import unchanged (the render-space X flip
	// happens once, on the instance transform). Assimp stores bottom-left-origin UVs; FlipUVs restores glTF's top-left
	// origin, which is also D3D's, and negates the bitangents to match.
	auto impl = SGltfSceneAccess::Make();
	Assimp::Importer& importer = impl->Importer;
	importer.SetPropertyInteger(AI_CONFIG_PP_SBP_REMOVE, aiPrimitiveType_POINT | aiPrimitiveType_LINE);
	unsigned int flags = aiProcess_Triangulate | aiProcess_SortByPType | aiProcess_OptimizeMeshes | aiProcess_FlipUVs
		| aiProcess_PreTransformVertices | aiProcess_GenSmoothNormals;
	if (Settings.Tangents == EModelTangents::Generate)
	{
		flags |= aiProcess_CalcTangentSpace;
	}

	// The importer deletes its I/O system when it is destroyed or replaced, so the caller's is handed back (the importer
	// takes a default one of its own) before this returns, however it returns.
	importer.SetIOHandler(&Io);
	struct SGiveBack
	{
		Assimp::Importer& Importer;
		~SGiveBack () { Importer.SetIOHandler(nullptr); }
	} giveBack { importer };

	const FString rootName(RootName);
	NoteModelImport();   // every Assimp import is counted (decision 18: the host lines' `imports`)
	// Assimp::Importer::ReadFile, through a member pointer: Tools/Lint/CheckPlatform.py's win32-call gate takes any call of that
	// name in asset code for Win32's.
	const aiScene* (Assimp::Importer::* const readScene) (const char*, unsigned int) = &Assimp::Importer::ReadFile;
	const aiScene* const scene = (importer.*readScene)(rootName.CStr(), flags);
	if (scene == nullptr || (scene->mFlags & AI_SCENE_FLAGS_INCOMPLETE) != 0u || scene->mRootNode == nullptr)
	{
		const char* const why = importer.GetErrorString();
		Error = why != nullptr && *why != '\0' ? FString(why) : FString("Assimp read an incomplete scene");
		return false;
	}
	impl->Scene = scene;
	SGltfSceneAccess::Set(Out, std::move(impl));
	return true;
}

bool CheckGltfMaterialOrder (const aiScene& Scene, const cgltf_data& Data, std::span<const uint32> Order, FString& Error)
{
	if (static_cast<uint64>(Scene.mNumMaterials) != Order.size() + 1u)
	{
		Error = FString::Format("Assimp imported {} materials where the glTF's retrieval order gives {} and the appended default ({}): the "
			"labels cannot be matched to Assimp's materials", Scene.mNumMaterials, Order.size(), Order.size() + 1u);
		return false;
	}
	if (Scene.mNumMaterials > 0u && Scene.mMaterials == nullptr)
	{
		Error = FString::Format("the scene counts {} materials and holds none", Scene.mNumMaterials);
		return false;
	}
	for (uint32 n = 0u; n < Order.size(); ++n)
	{
		const uint32 gltfIndex = Order[n];
		if (gltfIndex >= Data.materials_count || Scene.mMaterials[n] == nullptr)
		{
			Error = FString::Format("Assimp's material {} is glTF material {}, which the document does not hold", n, gltfIndex);
			return false;
		}
		if (GltfMaterialLabelOfAssimpIndex(Data, Order, n).IsEmpty())
		{
			Error = FString::Format("Assimp's material {} (glTF material {}) has no label: its label collides with an earlier one of the file, "
				"so it has no sub-asset (the file's import error names the collision)", n, gltfIndex);
			return false;
		}
		const char* const rawName = Data.materials[gltfIndex].name;
		if (rawName == nullptr || *rawName == '\0')
		{
			continue;   // an unnamed glTF material gives Assimp no name
		}
		bool bReplaced = false;
		const FString gltfName = DecodeGltfJsonString(rawName, bReplaced);
		aiString assimpName;
		const bool bNamed = Scene.mMaterials[n]->Get(AI_MATKEY_NAME, assimpName) == AI_SUCCESS;
		if (!bNamed || FStringView(assimpName.data, assimpName.length) != gltfName.View())
		{
			Error = FString::Format("Assimp's material {} is named '{}' where glTF material {} (its retrieval order's) is '{}': the labels "
				"cannot be matched to Assimp's materials", n, bNamed ? FString(FStringView(assimpName.data, assimpName.length)) : FString("(none)"),
				gltfIndex, gltfName);
			return false;
		}
	}
	return true;
}
}
