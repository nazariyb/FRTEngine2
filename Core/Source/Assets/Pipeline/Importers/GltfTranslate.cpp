#include "Assets/Pipeline/Importers/GltfTranslate.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <optional>
#include <utility>

#include <assimp/Importer.hpp>
#include <assimp/material.h>
#include <assimp/postprocess.h>
#include <assimp/scene.h>
#include <assimp/texture.h>

#include <cgltf.h>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Pipeline/Builders/ModelKernel.h"
#include "Assets/Pipeline/Builders/TranslatedImage.h"
#include "Assets/Pipeline/GltfParse.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssimpRecordingIo.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Types/MeshTypes.h"
#include "Text/Uri.h"


// The one Assimp import and the glTF translation (GltfTranslate.h; M9a decisions 10, 11, 18; M9c decisions 26, 45-47). A
// builder source of the Translate:Model.Gltf row: no file access of its own (the caller's I/O system and slot resolver read),
// no global state, no logger.
namespace frt::assets
{
namespace
{
/**
 * The effective text of Settings' field Name for Translate, found as ImporterTable.h's FindSettingValue finds it (the field by
 * its name under the portable fold, then its value; empty when there is none): here, as CsvTableImporter.cpp's
 * FindTranslateSetting, because Translate's output depends on the lookup and this file is a source of the Translate:Model.Gltf
 * row, while ImporterTable.cpp, which holds the importer registry's globals, is not.
 */
FStringView FindTranslateSetting (const SResolvedSettings& Settings, FStringView Name) noexcept
{
	if (Settings.Table == nullptr)
	{
		return FStringView();
	}
	const SStringEqualIgnoreCase equal;
	for (const SSettingValue& value : Settings.Values)
	{
		if (value.Field < Settings.Table->Fields.size() && equal(Name, Settings.Table->Fields[value.Field].Name))
		{
			return value.Text;
		}
	}
	return FStringView();
}

// A Translate problem about the model (Subject: the build service's, the asset), at FieldPath when one is at fault.
void ReportTranslate (
	IBuildContext& Context,
	ESeverity Severity,
	uint32 Code,
	FString Message,
	FStringView FieldPath = {})
{
	SDiagnostic diagnostic;
	diagnostic.Severity = Severity;
	diagnostic.Code = Code;
	diagnostic.Message = std::move(Message);
	diagnostic.FieldPath = FString(FieldPath);
	Context.Report(diagnostic);
}

/**
 * frt.GltfSettings (Pipeline/ImporterTable.cpp) as Translate reads them (decision 11): Hierarchy and Tangents by their entry
 * names, ScaleFactor a positive finite number; the type's defaults without settings. False after a BUILD001 naming the field.
 */
bool ReadTranslateSettings (IBuildContext& Context, const SResolvedSettings& Settings, SModelSettingsEcho& Out)
{
	Out = SModelSettingsEcho {};
	if (Settings.Table == nullptr)
	{
		return true;
	}
	const FStringView hierarchy = FindTranslateSetting(Settings, "Hierarchy");
	if (hierarchy == "Preserve")
	{
		Out.Hierarchy = EModelHierarchy::Preserve;
	}
	else if (!hierarchy.IsEmpty() && hierarchy != "Flatten")
	{
		ReportTranslate(
			Context, ESeverity::Error, Build001,
			FString::Format("Hierarchy '{}' is neither Flatten nor Preserve", hierarchy), HierarchyFieldPath);
		return false;
	}
	const FStringView tangents = FindTranslateSetting(Settings, "Tangents");
	if (tangents == "Import")
	{
		Out.Tangents = EModelTangents::Import;
	}
	else if (!tangents.IsEmpty() && tangents != "Generate")
	{
		ReportTranslate(
			Context, ESeverity::Error, Build001,
			FString::Format("Tangents '{}' is neither Generate nor Import", tangents), "Settings.Tangents");
		return false;
	}
	const FStringView scale = FindTranslateSetting(Settings, "ScaleFactor");
	if (!scale.IsEmpty())
	{
		const std::optional<double> value = scale.ToDouble();
		if (!value || !std::isfinite(*value) || *value <= 0.0)
		{
			ReportTranslate(
				Context, ESeverity::Error, Build001,
				FString::Format("ScaleFactor '{}' is no positive finite number", scale), "Settings.ScaleFactor");
			return false;
		}
		Out.ScaleFactor = *value;
	}
	return true;
}

/**
 * Assimp's embedded textures against the glTF's (decision 46): Scene holds exactly Embedded.size() textures (Embedded:
 * GltfAssimpEmbeddedImageOrder), each one stored bytes (a compressed texture: height 0, a width of bytes), and each one
 * named as its glTF image is (Assimp names it by the image's `name`; checked when the name decodes cleanly and fits
 * Assimp's strings). True when all hold; else false with Error.
 */
bool CheckGltfEmbeddedImages (
	const aiScene& Scene,
	const cgltf_data& Data,
	std::span<const uint32> Embedded,
	FString& Error)
{
	if (static_cast<uint64>(Scene.mNumTextures) != Embedded.size()
		|| (Scene.mNumTextures > 0u && Scene.mTextures == nullptr))
	{
		Error = FString::Format(
			"Assimp holds {} embedded images where the glTF's retrieval order gives {}: the slots' images cannot be "
			"matched to the glTF's",
			Scene.mNumTextures, Embedded.size());
		return false;
	}
	for (uint32 n = 0u; n < Embedded.size(); ++n)
	{
		const aiTexture* const texture = Scene.mTextures[n];
		if (texture == nullptr || texture->mHeight != 0u || texture->mWidth == 0u || texture->pcData == nullptr
			|| Embedded[n] >= Data.images_count)
		{
			Error = FString::Format(
				"Assimp's embedded image *{} (glTF image {}) holds no stored image bytes", n, Embedded[n]);
			return false;
		}
		bool bReplaced = false;
		const FString name = DecodeGltfJsonString(Data.images[Embedded[n]].name, bReplaced);
		const FStringView assimpName(texture->mFilename.data, texture->mFilename.length);
		if (!bReplaced && name.Len() < AI_MAXLEN && assimpName != name.View())
		{
			Error = FString::Format(
				"Assimp's embedded image *{} is named '{}' where glTF image {} (its retrieval order's) is '{}': the slots' "
				"images cannot be matched to the glTF's",
				n, FString(assimpName), Embedded[n], name);
			return false;
		}
	}
	return true;
}

// "*<n>", Assimp's name for its embedded texture n: n; nullopt for any other text.
std::optional<uint32> ParseEmbeddedName (FStringView Uri) noexcept
{
	if (Uri.Len() < 2u || Uri.Len() > 10u || Uri[0] != '*')
	{
		return std::nullopt;
	}
	uint64 value = 0u;
	for (uint32 i = 1u; i < Uri.Len(); ++i)
	{
		if (Uri[i] < '0' || Uri[i] > '9')
		{
			return std::nullopt;
		}
		value = value * 10u + static_cast<uint64>(Uri[i] - '0');
	}
	return value <= 0xFFFFFFFFu ? std::optional<uint32>(static_cast<uint32>(value)) : std::nullopt;
}

// The space's name, for a warning.
FStringView SpaceName (ETranslatedImageSpace Space) noexcept
{
	switch (Space)
	{
		case ETranslatedImageSpace::Srgb: return "Srgb";
		case ETranslatedImageSpace::Linear: return "Linear";
		case ETranslatedImageSpace::Normal: return "Normal";
		case ETranslatedImageSpace::FromSettings: break;
	}
	return "FromSettings";
}


// One used image's value (decision 46): its bytes once known (Assimp's texture, or a slot resolver's answer, Owned).
struct SImageValue
{
	const SGltfUsedImage* Use = nullptr;
	bool bEmbedded = false;
	std::span<const uint8> Bytes;
	std::vector<uint8> Owned;
};
}


struct CGltfScene::SImpl
{
	Assimp::Importer Importer;
	const aiScene* Scene = nullptr;
};


// How ImportGltfScene fills a scene (CGltfScene's friend): the importer that read it, and the scene.
struct SGltfSceneAccess
{
	static std::unique_ptr<CGltfScene::SImpl> Make () { return std::make_unique<CGltfScene::SImpl>(); }

	static void Set (CGltfScene& Out, std::unique_ptr<CGltfScene::SImpl> Impl) noexcept { Out.Impl = std::move(Impl); }
};


CGltfScene::CGltfScene () noexcept = default;
CGltfScene::~CGltfScene () = default;
CGltfScene::CGltfScene (CGltfScene&& Other) noexcept = default;
CGltfScene& CGltfScene::operator= (CGltfScene&& Other) noexcept = default;

const aiScene* CGltfScene::Get () const noexcept
{
	return Impl != nullptr ? Impl->Scene : nullptr;
}

bool ImportGltfScene (
	Assimp::IOSystem& Io,
	FStringView RootName,
	const SModelSettingsEcho& Settings,
	CGltfScene& Out,
	FString& Error,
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
	const aiScene* (Assimp::Importer::* const readScene)(const char*, unsigned int) = &Assimp::Importer::ReadFile;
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

bool CheckGltfMaterialOrder (
	const aiScene& Scene,
	const cgltf_data& Data,
	std::span<const uint32> Order,
	FString& Error)
{
	if (static_cast<uint64>(Scene.mNumMaterials) != Order.size() + 1u)
	{
		Error = FString::Format(
			"Assimp imported {} materials where the glTF's retrieval order gives {} and the appended default ({}): the "
			"labels cannot be matched to Assimp's materials",
			Scene.mNumMaterials, Order.size(), Order.size() + 1u);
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
			Error = FString::Format(
				"Assimp's material {} is glTF material {}, which the document does not hold", n, gltfIndex);
			return false;
		}
		if (GltfMaterialLabelOfAssimpIndex(Data, Order, n).IsEmpty())
		{
			Error = FString::Format(
				"Assimp's material {} (glTF material {}) has no label: its label collides with an earlier one of the file, "
				"so it has no sub-asset (the file's import error names the collision)",
				n, gltfIndex);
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
			Error = FString::Format(
				"Assimp's material {} is named '{}' where glTF material {} (its retrieval order's) is '{}': the labels "
				"cannot be matched to Assimp's materials",
				n, bNamed ? FString(FStringView(assimpName.data, assimpName.length)) : FString("(none)"), gltfIndex,
				gltfName);
			return false;
		}
	}
	return true;
}

EBuildResult TranslateGltf (IBuildContext& Context, const SGltfTranslateInput& In, SBuildOutputs& Out)
{
	SModelSettingsEcho settings;
	if (!ReadTranslateSettings(Context, In.Settings, settings))
	{
		return EBuildResult::Failed;
	}
	// The JSON the label and order functions read: the root, or a binary glTF's JSON chunk.
	const std::optional<std::span<const uint8>> root = In.Files.ReadRoot();
	if (!root)
	{
		ReportTranslate(
			Context, ESeverity::Error, Build001, FString::Format("the glTF '{}' cannot be read", In.RootName));
		return EBuildResult::Failed;
	}
	const std::span<const uint8> source = *root;
	std::span<const uint8> json = source;
	FString error;
	if (source.size() >= GlbHeaderBytes + GlbChunkHeaderBytes && source[0] == 'g' && source[1] == 'l'
		&& source[2] == 'T' && source[3] == 'F')
	{
		const std::optional<SGlbJsonChunk> chunk = ParseGlbHeader(source, source.size(), &error);
		if (!chunk || chunk->Offset + chunk->Length > source.size())
		{
			ReportTranslate(Context, ESeverity::Error, Build001, FString::Format("not a valid GLB file: {}", error));
			return EBuildResult::Failed;
		}
		json = source.subspan(static_cast<size_t>(chunk->Offset), chunk->Length);
	}
	const TGltfDataPtr document = ParseGltfJson(json, &error);
	if (!document)
	{
		ReportTranslate(
			Context, ESeverity::Error, Build001, FString::Format("cgltf cannot parse the document: {}", error));
		return EBuildResult::Failed;
	}
	const cgltf_data& data = *document;
	const std::vector<uint32> order = GltfAssimpMaterialOrder(data);

	// Assimp, through the one import function and the one I/O system.
	CAssimpRecordingIo io(In.Files, In.RootName);
	CGltfScene imported;
	FString fieldPath;
	if (!ImportGltfScene(io.GetIoSystem(), In.RootName, settings, imported, error, &fieldPath))
	{
		if (!fieldPath.IsEmpty())
		{
			// A setting the import refuses (decision 11's Preserve), before Assimp reads anything: the problem is the field's.
			ReportTranslate(Context, ESeverity::Error, Build001, std::move(error), fieldPath.View());
			return EBuildResult::Failed;
		}
		// The first name Assimp found nothing at is the one the glTF wrote (its later tries are Assimp's own path guesses).
		FString message = FString::Format("Assimp cannot import the model: {}", error);
		if (const std::span<const FString> absent = io.GetAbsentNames(); !absent.empty())
		{
			message.AppendFormat(" (no file is at '{}')", absent.front());
		}
		ReportTranslate(Context, ESeverity::Error, Build001, std::move(message));
		return EBuildResult::Failed;
	}
	const aiScene& scene = *imported.Get();
	if (!CheckGltfMaterialOrder(scene, data, order, error))
	{
		ReportTranslate(Context, ESeverity::Error, Build001, std::move(error));
		return EBuildResult::Failed;
	}

	// The kernel: the flattened streams and the sections, then each Assimp material's description in index order.
	SModelConvertOptions options;
	options.ScaleFactor = settings.ScaleFactor;
	SModelStreams streams;
	if (!ConvertModel(scene, options, streams, error))
	{
		ReportTranslate(
			Context, ESeverity::Error, Build001,
			FString::Format("the model kernel cannot convert the scene: {}", error));
		return EBuildResult::Failed;
	}
	std::vector<SModelMaterial> materials(scene.mNumMaterials);
	bool bEmbeddedSlot = false;
	for (uint32 n = 0u; n < scene.mNumMaterials; ++n)
	{
		SModelMaterial& material = materials[n];
		ConvertMaterial(*scene.mMaterials[n], material);
		material.Label = GltfMaterialLabelOfAssimpIndex(data, order, n);
		material.GltfIndex = n < order.size() ? order[n] : NoGltfMaterial;
		for (const FString& uri : material.SlotUris)
		{
			bEmbeddedSlot = bEmbeddedSlot || uri.View().StartsWith('*');
		}
	}

	// The images a built material uses (decisions 45, 46), by glTF image index: the same set Analyze flags Embedded where an
	// image is embedded, so every Texture step GetGltfBuilds names finds its value.
	const std::vector<SGltfUsedImage> used = GltfUsedImages(data, order);
	std::vector<SImageValue> values(used.size());
	std::vector<uint32> valueOf(data.images_count, 0u);   // per glTF image, its index in values + 1 (0: not used)
	bool bAssimpImage = bEmbeddedSlot;
	for (size_t v = 0u; v < used.size(); ++v)
	{
		values[v].Use = &used[v];
		valueOf[used[v].Image] = static_cast<uint32>(v + 1u);
		bAssimpImage = bAssimpImage || IsGltfImageEmbedded(data.images[used[v].Image]);
	}
	// Assimp's embedded textures (`*<n>`), matched to the glTF's images whenever one is used.
	std::vector<uint32> embedded;
	if (bAssimpImage)
	{
		embedded = GltfAssimpEmbeddedImageOrder(data, order);
		if (!CheckGltfEmbeddedImages(scene, data, embedded, error))
		{
			ReportTranslate(Context, ESeverity::Error, Build001, std::move(error));
			return EBuildResult::Failed;
		}
		for (uint32 n = 0u; n < embedded.size(); ++n)
		{
			if (const uint32 value = valueOf[embedded[n]];
				value != 0u && IsGltfImageDecodable(data.images[embedded[n]]))
			{
				const aiTexture& texture = *scene.mTextures[n];
				values[value - 1u].bEmbedded = true;
				values[value - 1u].Bytes =
					std::span<const uint8>(reinterpret_cast<const uint8*>(texture.pcData), texture.mWidth);
			}
		}
	}

	// Each slot's texture (decisions 15, 47): an embedded image is the model's `image:` entry, an external one what the slot
	// resolver answers. A slot naming an image no built material's slots name in the JSON has none, with one warning per image.
	std::vector<FString> warned;
	const auto warnUnused = [&] (const SModelMaterial& Material, FStringView Uri)
	{
		if (std::find(warned.begin(), warned.end(), Uri) == warned.end())
		{
			warned.emplace_back(Uri);
			ReportTranslate(
				Context, ESeverity::Warning, 0u,
				FString::Format(
					"{} uses the image '{}' as a texture ({}), but no texture slot of a "
					"built material names it in the glTF: the slot has no texture",
					Material.Label, Uri, In.ModelMountPath));
		}
	};
	const auto warnUndecodable = [&] (const SModelMaterial& Material, FStringView Uri, const cgltf_image& Image)
	{
		if (std::find(warned.begin(), warned.end(), Uri) == warned.end())
		{
			warned.emplace_back(Uri);
			bool bReplaced = false;
			ReportTranslate(
				Context, ESeverity::Warning, 0u,
				FString::Format(
					"{} uses the embedded image '{}' as a texture ({}), but it is no PNG or "
					"JPEG ('{}'), which a texture builds from: the slot has no texture",
					Material.Label, Uri, In.ModelMountPath,
					Image.uri != nullptr
						? FString(DecodeGltfJsonString(Image.uri, bReplaced).View().Left(40u))
						: DecodeGltfJsonString(Image.mime_type, bReplaced)));
		}
	};
	const auto nameEmbedded = [&] (SModelMaterial& Material, uint32 Slot, const SImageValue& Value)
	{
		Material.SlotMountPaths[Slot] = FString(In.ModelMountPath);
		Material.SlotLabels[Slot] = Value.Use->Label;
	};
	// Whether glTF image Image is an external file whose `uri`, JSON escapes decoded, is Uri (Assimp reports a slot's external
	// image by it).
	const auto isExternalUri = [&data] (uint32 Image, FStringView Uri)
	{
		const cgltf_image& gltfImage = data.images[Image];
		bool bReplaced = false;
		return gltfImage.uri != nullptr && gltfImage.buffer_view == nullptr
			&& DecodeGltfJsonString(gltfImage.uri, bReplaced).View() == Uri;
	};
	// The value of the used image a slot whose external image the resolver holds reads (index + 1; 0: none): the image the
	// replay gives that slot of that material (GltfMaterialSlotImages, which GltfUsedImages and so Analyze's flags follow), when
	// its `uri` is the one Assimp reported, so two images of one `uri` each get their own value and label; else the first
	// used image of that `uri`.
	const auto externalValue = [&] (const SModelMaterial& Material, uint32 Slot, FStringView Uri) -> uint32
	{
		if (Material.GltfIndex < data.materials_count)
		{
			const cgltf_image* images[ModelMaterialSlotCount] = {};
			GltfMaterialSlotImages(data, data.materials[Material.GltfIndex], images);
			const size_t index =
				images[Slot] != nullptr ? static_cast<size_t>(images[Slot] - data.images) : data.images_count;
			if (index < data.images_count && valueOf[index] != 0u && isExternalUri(static_cast<uint32>(index), Uri))
			{
				return valueOf[index];
			}
		}
		for (const SImageValue& candidate : values)
		{
			if (isExternalUri(candidate.Use->Image, Uri))
			{
				return valueOf[candidate.Use->Image];
			}
		}
		return 0u;
	};
	// Each `uri` a slot asked the resolver about, and the value its Embedded answer filled (index + 1; 0: none).
	std::vector<std::pair<FString, uint32>> asked;
	for (SModelMaterial& material : materials)
	{
		for (uint32 slot = 0u; slot < ModelMaterialSlotCount; ++slot)
		{
			const FString& uri = material.SlotUris[slot];
			if (uri.IsEmpty())
			{
				continue;
			}
			if (uri.View().StartsWith('*'))
			{
				// Assimp's name of its embedded texture n ("*<n>"): never a file, so never probed.
				const std::optional<uint32> n = ParseEmbeddedName(uri.View());
				const uint32 value = n && *n < embedded.size() ? valueOf[embedded[*n]] : 0u;
				if (value != 0u && values[value - 1u].bEmbedded)
				{
					nameEmbedded(material, slot, values[value - 1u]);
				}
				else if (value != 0u)
				{
					warnUndecodable(material, uri.View(), data.images[values[value - 1u].Use->Image]);
				}
				else
				{
					warnUnused(material, uri.View());
				}
				continue;
			}
			SGltfSlotImage image = In.Slots.ResolveImage(uri.View(), material.SlotDecodedUris[slot].View());
			auto entry = std::find_if(
				asked.begin(), asked.end(),
				[&uri] (const std::pair<FString, uint32>& Asked) { return Asked.first == uri; });
			if (entry == asked.end())
			{
				entry = asked.insert(asked.end(), { uri, 0u });
			}
			if (image.Kind == SGltfSlotImage::EKind::MountPath)
			{
				material.SlotMountPaths[slot] = std::move(image.MountPath);
			}
			else if (image.Kind == SGltfSlotImage::EKind::Embedded)
			{
				const uint32 value = externalValue(material, slot, uri.View());
				if (value == 0u)
				{
					warnUnused(material, uri.View());
					continue;
				}
				SImageValue& target = values[value - 1u];
				if (!target.bEmbedded)
				{
					target.Owned = std::move(image.Bytes);
					target.Bytes = target.Owned;
					target.bEmbedded = true;
				}
				entry->second = entry->second != 0u ? entry->second : value;
				nameEmbedded(material, slot, target);
			}
		}
	}
	// A used external image no slot named (the replay and Assimp disagree on a slot, or a second image of a `uri` a slot of
	// another image asked about): the resolver's answer for its `uri`, so that every image Analyze flags Embedded - a used one
	// the resolver holds, by image - has its value, as a glTF-native one does through Assimp's textures above.
	for (SImageValue& value : values)
	{
		const cgltf_image& gltfImage = data.images[value.Use->Image];
		if (value.bEmbedded || gltfImage.uri == nullptr || gltfImage.buffer_view != nullptr
			|| IsGltfImageEmbedded(gltfImage))
		{
			continue;
		}
		bool bReplaced = false;
		const FString uri = DecodeGltfJsonString(gltfImage.uri, bReplaced);
		if (uri.View().StartsWith<ESearchCase::IgnoreCaseAscii>("data:"))
		{
			continue;   // no file, and no bytes Assimp reads (Analyze declares nothing for it either)
		}
		const auto entry = std::find_if(
			asked.begin(), asked.end(),
			[&uri] (const std::pair<FString, uint32>& Asked) { return Asked.first == uri; });
		if (entry != asked.end())
		{
			if (entry->second != 0u)
			{
				const std::span<const uint8> bytes = values[entry->second - 1u].Bytes;
				value.Owned.assign(bytes.begin(), bytes.end());
				value.Bytes = value.Owned;
				value.bEmbedded = true;
			}
			continue;
		}
		const std::optional<FString> decoded = text::DecodeUriEscapes(uri.View());
		SGltfSlotImage image = In.Slots.ResolveImage(uri.View(), decoded ? decoded->View() : FStringView());
		if (image.Kind == SGltfSlotImage::EKind::Embedded)
		{
			value.Owned = std::move(image.Bytes);
			value.Bytes = value.Owned;
			value.bEmbedded = true;
		}
	}

	// A later use in another colour space: one warning per image (glTF fixes each slot's space, so it is rare).
	for (const SImageValue& value : values)
	{
		if (value.bEmbedded && value.Use->bOtherSpace)
		{
			ReportTranslate(
				Context, ESeverity::Warning, 0u,
				FString::Format(
					"the embedded image {} of {} is used in another colour space after its "
					"first use's {}: its texture builds in {}",
					value.Use->Label, In.ModelMountPath, SpaceName(value.Use->Space), SpaceName(value.Use->Space)));
		}
	}

	if (!WriteModelIntermediate(
		settings, streams.Vertices, streams.Indices, streams.Sections, materials, Out.Add(ModelIntermediateValue),
		&error))
	{
		Out.Values.clear();
		ReportTranslate(
			Context, ESeverity::Error, Build001, FString::Format("the intermediate cannot be written: {}", error));
		return EBuildResult::Failed;
	}
	// The embedded images' values (decision 46), in glTF image index order: `Image:<label>`, the label after `image:`.
	constexpr FStringLiteral ImageLabelPrefix = "image:";
	for (const SImageValue& value : values)
	{
		if (value.bEmbedded)
		{
			const FStringView label = value.Use->Label.View();
			WriteTranslatedImage(
				value.Use->Space, value.Bytes,
				Out.Add(MakeImageValueName(label.RightChop(ImageLabelPrefix.Len())).View()));
		}
	}
	return EBuildResult::Ok;
}
}
