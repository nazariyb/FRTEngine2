#include "Assets/Pipeline/Importers/ImporterUtils.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <span>
#include <unordered_set>
#include <utility>
#include <vector>

#include <assimp/scene.h>

#include <cgltf.h>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Pipeline/Builders/MaterialBuilder.h"
#include "Assets/Pipeline/Builders/MeshBuilder.h"
#include "Assets/Pipeline/Builders/ModelBuilder.h"
#include "Assets/Pipeline/Builders/ModelIntermediate.h"
#include "Assets/Pipeline/Builders/ModelKernel.h"
#include "Assets/Pipeline/GltfParse.h"
#include "Assets/Pipeline/Importers/AssimpRecordingIo.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Pipeline/Importers/GltfTranslate.h"
#include "Platform/FileSystem.h"
#include "Reflect/TypeRegistry.h"
#include "Text/Uri.h"


namespace frt::assets::importers
{
namespace
{
struct SPrimitiveCounts
{
	const cgltf_accessor* Positions = nullptr;
	int64 Vertices = 0;
	int64 Triangles = 0;
};

// glTF-native counts of one primitive: its POSITION accessor (and that accessor's count), and the triangles its
// mode and index (or vertex) count make. Points and lines make none. Nothing is read from a buffer: the counts
// are the accessors'.
SPrimitiveCounts CountPrimitive (const cgltf_primitive& Primitive) noexcept
{
	SPrimitiveCounts counts;
	for (cgltf_size i = 0u; i < Primitive.attributes_count; ++i)
	{
		const cgltf_attribute& attribute = Primitive.attributes[i];
		if (attribute.type == cgltf_attribute_type_position && attribute.index == 0 && attribute.data != nullptr)
		{
			counts.Positions = attribute.data;
			counts.Vertices = static_cast<int64>(attribute.data->count);
			break;
		}
	}
	const int64 elements = Primitive.indices != nullptr ? static_cast<int64>(Primitive.indices->count) : counts.Vertices;
	switch (Primitive.type)
	{
	case cgltf_primitive_type_triangles:      counts.Triangles = elements / 3; break;
	case cgltf_primitive_type_triangle_strip:
	case cgltf_primitive_type_triangle_fan:   counts.Triangles = elements >= 3 ? elements - 2 : 0; break;
	default:                                  break;
	}
	return counts;
}

// The JSON string Text decoded (GltfLabels.h's DecodeGltfJsonString), with a warning on the file when it read an unpaired
// surrogate as U+FFFD.
FString DecodeJsonString (const char* Text, const SAnalyzeInput& In, FStringView FieldPath, SAnalyzeResult& Out)
{
	bool bReplaced = false;
	FString decoded = DecodeGltfJsonString(Text, bReplaced);
	if (bReplaced)
	{
		SDiagnostic diagnostic = MakeFileDiagnostic(In, ESeverity::Warning,
			FString::Format("the string '{}' holds an unpaired UTF-16 surrogate escape: read as U+FFFD", decoded));
		diagnostic.FieldPath = FString(FieldPath);
		Out.Diagnostics.push_back(std::move(diagnostic));
	}
	return decoded;
}

bool FileExists (const std::filesystem::path& Path)
{
	const std::optional<platform::SFileStat> stat = platform::Stat(Path);
	return stat.has_value() && !stat->bDirectory;
}

// The mount paths a buffer or image URI names (ResolveUri): the spelling Analyze picks, and the other one, if any.
struct SUriPaths
{
	std::optional<FString> Picked;
	std::optional<FString> Other;
};

// Whether Path, the mount path a URI resolved to, is the model's folder or one above it, up to the mount root ("%2E",
// "a/..", "%2E%2E"): a folder by construction, since the model is in it, so no buffer or image Translate could read (the
// store refuses a companion at the mount root, and one naming a folder names no file).
bool IsFolderOfModel (FStringView Path, FStringView ModelMountPath) noexcept
{
	return ModelMountPath.Len() > Path.Len() && ModelMountPath[Path.Len()] == '/' && ModelMountPath.StartsWith(Path);
}

/**
 * The mount paths a buffer or image URI names. Picked is resolved as AssimpRecordingIo's Find reads a buffer (Translate reads
 * the same file) and as ResolveSlotTexture probes an image: the name as written when it names a file beside the model, else
 * its URI escapes decoded when that names one ("Brick%20Wall.png"). When neither exists the decoded form is picked (a glTF URI
 * is escaped by definition), so the edge waits for the file the exporter meant. Other is the spelling not picked, when the URI
 * holds an escape and both spellings are paths relative to the model's folder: Find tries the name as written, then the
 * decoded one, at every Translate, while Analyze runs again only when the glTF or its settings change, so a file that appears
 * or goes at either spelling moves Translate to the other one with no Analyze (M9a's cross-piece review, G1-2). A spelling
 * that resolves to the model's folder or one above it (IsFolderOfModel) is neither: it names no file. `data:` URIs are
 * embedded bytes, no file; a URI neither spelling of which is a path relative to the model's folder that may name a file is a
 * warning and no edge.
 */
SUriPaths ResolveUri (const SAnalyzeInput& In, FStringView Uri, FStringView FieldPath, SAnalyzeResult& Out)
{
	SUriPaths paths;
	if (Uri.StartsWith<ESearchCase::IgnoreCaseAscii>("data:"))
	{
		return paths;
	}
	const std::filesystem::path folder = In.Path.parent_path();
	const auto resolve = [&In] (FStringView Reference, EReferenceProblem& OutProblem) -> std::optional<FString>
	{
		std::optional<FString> path = ResolveRelativeReference(In.FileMountPath, Reference, &OutProblem);
		return path && IsFolderOfModel(path->View(), In.FileMountPath) ? std::nullopt : path;   // a folder: "it names no file"
	};
	EReferenceProblem problem = EReferenceProblem::None;
	std::optional<FString> asWritten = resolve(Uri, problem);
	const std::optional<FString> decoded = text::DecodeUriEscapes(Uri);
	EReferenceProblem decodedProblem = EReferenceProblem::None;
	std::optional<FString> decodedPath = decoded ? resolve(*decoded, decodedProblem) : std::nullopt;
	if (asWritten && FileExists(folder / Uri.ToPath()))
	{
		paths.Picked = std::move(asWritten);
		paths.Other = std::move(decodedPath);
	}
	else if (decodedPath)
	{
		paths.Picked = std::move(decodedPath);
		paths.Other = std::move(asWritten);
	}
	else if (asWritten)
	{
		paths.Picked = std::move(asWritten);
	}
	else
	{
		// Neither spelling is a path relative to the model's folder that may name a file: the decoded form's problem when there
		// is one.
		SDiagnostic diagnostic = MakeFileDiagnostic(In, ESeverity::Warning, FString::Format("the URI '{}' is not recorded: {}", Uri,
			DescribeReferenceProblem(decoded ? decodedProblem : problem)));
		diagnostic.FieldPath = FString(FieldPath);
		Out.Diagnostics.push_back(std::move(diagnostic));
	}
	return paths;
}

void AddPathEdge (SAnalyzeResult& Out, uint64 FromSub, FString TargetPath, FString FieldPath)
{
	SEdgeDecl& edge = Out.Edges.emplace_back();
	edge.FromSub = FromSub;
	edge.TargetPath = std::move(TargetPath);
	edge.Flags = EDepFlags::Build | EDepFlags::Path | EDepFlags::Declared;
	edge.FieldPath = std::move(FieldPath);
}

// ---------------- Translate (M9a decisions 10-15, 18; piece K9b) ----------------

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

/**
 * The model's folder ("/Project/A/b.gltf" -> "/Project/A"; "" when ModelMountPath has none): RegistryTypes.h's
 * GetMountPathParent, spelled here for Translate (see ResolveTranslateUri).
 */
FStringView GetTranslateFolder (FStringView ModelMountPath) noexcept
{
	if (ModelMountPath.Len() < 2u)
	{
		return FStringView();
	}
	const SStringSplit split = ModelMountPath.RightChop(1u).SplitLast('/');
	return split.bFound ? ModelMountPath.Left(1u + split.Left.Len()) : FStringView();
}

/**
 * The mount path Uri - a buffer's or an image's, as the glTF at ModelMountPath writes it, its escapes already decoded or not -
 * names relative to the model's folder: '/' and '\' separate, empty and "." segments are dropped, ".." removes the previous
 * segment but never the mount root. Nullopt for an empty Uri, one led by '/' or '\' or holding ':' (an absolute path, a drive,
 * a URI scheme: no mount path names it), a ".." above the mount root, or a model folder that is no well-formed mount path.
 *
 * Translate's own copy of ImporterUtils.h's ResolveRelativeReference (AssetImporter.cpp, over RegistryTypes.h's
 * GetMountPathParent, IsWellFormedMountPath and ResolveMountPath), for the reason FindTranslateSetting below is one: Translate's
 * output depends on the rule - the file each buffer is read from, the mount path each slot's texture is probed at and the
 * intermediate stores - and this file is a source of the Translate:Model.Gltf row, while those files are not (the row would
 * otherwise move with every edit of the registry's types). GltfTranslateTest holds this copy equal to Analyze's resolution
 * (which is ResolveRelativeReference's) on every case they differ by, so neither changes alone.
 */
std::optional<FString> ResolveTranslateUri (FStringView ModelMountPath, FStringView Uri)
{
	if (Uri.IsEmpty() || Uri[0] == '/' || Uri[0] == '\\' || Uri.Contains(':'))
	{
		return std::nullopt;
	}
	const FStringView folder = GetTranslateFolder(ModelMountPath);
	if (folder.Len() < 2u || folder[0] != '/')
	{
		return std::nullopt;
	}
	for (FStringView rest = folder.RightChop(1u);;)
	{
		const SStringSplit split = rest.SplitFirst('/');
		if (split.Left.IsEmpty() || split.Left == "." || split.Left == "..")
		{
			return std::nullopt;
		}
		if (!split.bFound)
		{
			break;
		}
		rest = split.Right;
	}

	FString path;
	path.Reserve(folder.Len() + 1u + Uri.Len());
	path += folder;
	const uint32 rootLength = 1u + folder.RightChop(1u).SplitFirst('/').Left.Len();   // "/<MountName>": ".." never removes it
	const auto isSeparator = [] (char Ch) { return Ch == '/' || Ch == '\\'; };
	uint32 position = 0u;
	while (position < Uri.Len())
	{
		const uint32 start = position;
		while (position < Uri.Len() && !isSeparator(Uri[position]))
		{
			++position;
		}
		const FStringView segment = Uri.Mid(start, position - start);
		++position;   // past the separator (or the end)
		if (segment.IsEmpty() || segment == ".")
		{
			continue;
		}
		if (segment == "..")
		{
			if (path.Len() == rootLength)
			{
				return std::nullopt;
			}
			path.LeftInline(GetTranslateFolder(path.View()).Len());
			continue;
		}
		path += '/';
		path += segment;
	}
	return path;
}

// A Translate problem about the model (Subject: the build service's, the asset), at FieldPath when one is at fault.
void ReportTranslate (IBuildContext& Context, ESeverity Severity, uint32 Code, FString Message, FStringView FieldPath = {})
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
		ReportTranslate(Context, ESeverity::Error, Build001, FString::Format("Hierarchy '{}' is neither Flatten nor Preserve", hierarchy),
			HierarchyFieldPath);
		return false;
	}
	const FStringView tangents = FindTranslateSetting(Settings, "Tangents");
	if (tangents == "Import")
	{
		Out.Tangents = EModelTangents::Import;
	}
	else if (!tangents.IsEmpty() && tangents != "Generate")
	{
		ReportTranslate(Context, ESeverity::Error, Build001, FString::Format("Tangents '{}' is neither Generate nor Import", tangents),
			"Settings.Tangents");
		return false;
	}
	const FStringView scale = FindTranslateSetting(Settings, "ScaleFactor");
	if (!scale.IsEmpty())
	{
		const std::optional<double> value = scale.ToDouble();
		if (!value || !std::isfinite(*value) || *value <= 0.0)
		{
			ReportTranslate(Context, ESeverity::Error, Build001, FString::Format("ScaleFactor '{}' is no positive finite number", scale),
				"Settings.ScaleFactor");
			return false;
		}
		Out.ScaleFactor = *value;
	}
	return true;
}

/**
 * The glTF's files through the build context (decision 18): the root is the source (ReadSource); every other name Assimp
 * opens is the root's folder followed by a URI, which resolves against the model's mount path (ResolveTranslateUri:
 * ".." collapsed, never above the mount) and is read as a recorded Build:File input (ReadInputFile) - an absent file a
 * recorded absent input. A name that is no path relative to the model's folder names no file of a mount: nothing is read
 * or recorded for it.
 */
class CTranslateFileSource final : public IGltfFileSource
{
public:
	explicit CTranslateFileSource (IBuildContext& InContext)
		: Context(InContext)
		, ModelPath(InContext.GetAsset().MountPath)
		, FolderLength(GetTranslateFolder(InContext.GetAsset().MountPath).Len() + 1u)
	{}

	std::optional<std::span<const uint8>> ReadRoot () override
	{
		return Context.ReadSource();
	}

	std::optional<std::vector<uint8>> Read (FStringView Name) override
	{
		if (Name.Len() <= FolderLength || Name.Left(FolderLength) != ModelPath.View().Left(FolderLength))
		{
			return std::nullopt;
		}
		const std::optional<FString> path = ResolveTranslateUri(ModelPath.View(), Name.RightChop(FolderLength));
		std::vector<uint8> bytes;
		if (!path || Context.ReadInputFile(path->View(), bytes) != EInputResult::Ok)
		{
			return std::nullopt;
		}
		return bytes;
	}

private:
	IBuildContext& Context;
	const FString ModelPath;
	const uint32 FolderLength;   // the model's folder with its '/'
};

/**
 * A slot's texture as the intermediate stores it (decision 15): the mount path of the URI as written (relative to the model's
 * folder) when a record answers it (ResolvePath, a recorded Build:Path input), else its URI-decoded form's when one answers
 * that, else none. An embedded image ("*<n>", Assimp's name for a data: URI or a buffer view) has no file until M9c
 * (decision 14): no texture, and one warning per image of the model (Warned).
 */
FString ResolveSlotTexture (IBuildContext& Context, FStringView ModelPath, const SModelMaterial& Material, uint32 Slot,
	std::vector<FString>& Warned)
{
	const FString& uri = Material.SlotUris[Slot];
	if (uri.IsEmpty())
	{
		return FString();
	}
	if (uri.View().StartsWith('*'))
	{
		if (std::find(Warned.begin(), Warned.end(), uri) == Warned.end())
		{
			Warned.push_back(uri);
			ReportTranslate(Context, ESeverity::Warning, 0u, FString::Format("{} uses the embedded image '{}' as a texture ({}): embedded images "
				"are built from M9c, so the slot has no texture", Material.Label, uri, ModelPath));
		}
		return FString();
	}
	for (const FString* form : { &uri, &Material.SlotDecodedUris[Slot] })
	{
		if (form->IsEmpty())
		{
			continue;
		}
		if (std::optional<FString> path = ResolveTranslateUri(ModelPath, form->View()); path && Context.ResolvePath(path->View(), FStringView()).IsValid())
		{
			return std::move(*path);
		}
	}
	return FString();
}

/**
 * Model.Gltf (§7.11, Analyze in M3): the JSON only, through vendored cgltf in parse-only mode - a .gltf whole
 * (hashed in the same read), a .glb's JSON chunk alone. First, for every glTF, the two sub-entries of what the
 * Translate step builds (M9a decisions 9, 10; labels from GltfLabels.h): mesh:#flat (frt.Mesh), the one flattened mesh
 * under Hierarchy: Flatten, and material:#default (frt.Material), the default material Assimp appends after the
 * imported ones - declared before the glTF-native entries, so a glTF mesh named "#flat" or material named "#default"
 * gets the collision error, never the reserved label. Then glTF-native facts, never Assimp's post-processed ones
 * (no split meshes): sub-entries mesh: (frt.Mesh, with VertexCount and TriangleCount), material: (frt.Material; flagged
 * NoBuild when Assimp's retrieval order does not reach it, so Assimp does not import it, decision 10) and image:
 * (frt.Texture); on the record MeshCount, MaterialCount, ImageCount and the vertex and triangle counts -
 * vertices summed over distinct POSITION accessors, triangles over primitives.
 * An external image URI whose file an importer claims is a Build | Path | Declared edge from the image's sub-entry
 * to that file's Texture record. A file with no record of its own - a buffer, and an image no available
 * importer claims (.ktx2, .webp, .dds) - is a Companion only, never an edge: the store gives a companion FILES row
 * no record (§5.2), so a path edge to it would name nothing, and the record names it through Companions. When a URI's
 * escapes decode to another path, such a companion is declared in both spellings (ResolveUri: Translate reads whichever
 * holds the file). A spelling whose file an importer claims, picked or not, is never a companion (an asset of its own,
 * whose FILES row a companion would class Companion and the cook would list for the packager to drop; a buffer URI that
 * names one is no companion and no edge), and a claimed image's edge names the spelling ResolveUri picks. The
 * `<stem>_mat<N>.frtmat.yml` files beside a model follow Assimp's material index and are not linked here.
 * Last, what the model imports (M9a decision 21; the G1 amendment): Hard | Declared edges from the record to its own
 * mesh:#flat, to each material Assimp imports, in Assimp's order, and to material:#default (ImporterUtils.h's
 * AddOwnSubAssetEdge), so the dev catalog's closure of the model is its Model builder's import table and a load pins its
 * mesh and materials before its Finalize; a meta's SubAssets.Remap replaces a material's edge by the target's.
 *
 * From M9a (piece K9b) the importer also names the record's builds (GetBuilds: Model, Mesh, Material) and runs its Translate
 * step: Assimp once per source change through ImportGltfScene and the recording I/O (GltfTranslate.h, AssimpRecordingIo.h),
 * then the model kernel, into the intermediate (Builders/ModelIntermediate.h) its builders read. This file is a source of the
 * Translate:Model.Gltf row (Assets/BuilderVersions.inl): Translate and its helpers above are pure; Analyze's own file probes
 * (FileExists, ResolveUri's folder, the GLB chunk read) are exempt by name in Tools/Lint/CheckPipeline.py - Translate never
 * calls them.
 */
class CGltfImporter final : public IAssetImporter
{
public:
	const SImporterDesc& GetInfo () const noexcept override
	{
		static const SImporterDesc* const desc = FindImporter("Model.Gltf");
		return *desc;
	}

	bool Analyze (const SAnalyzeInput& In, const SResolvedSettings& /*Settings*/, SAnalyzeResult& Out) const override
	{
		std::vector<uint8> json;
		FString error;
		if (GetMountPathLeaf(In.FileMountPath).EndsWith<ESearchCase::IgnoreCase>(".glb"))
		{
			std::optional<std::vector<uint8>> chunk = ReadGlbJsonChunk(In.Path, &error);
			if (!chunk)
			{
				Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, FString::Format("cannot read the GLB's JSON chunk: {}", error)));
				return false;
			}
			json = std::move(*chunk);
		}
		else
		{
			// A .gltf is its JSON: capped as a .glb's JSON chunk is (cgltf's token array grows with it).
			std::optional<std::vector<uint8>> bytes = ReadWholeFileHashed(In, Out, MaxGlbJsonChunkBytes);
			if (!bytes)
			{
				return false;
			}
			json = std::move(*bytes);
			// A binary glTF under another extension: take its JSON chunk from what was read.
			if (json.size() >= GlbHeaderBytes && json[0] == 'g' && json[1] == 'l' && json[2] == 'T' && json[3] == 'F')
			{
				const std::optional<SGlbJsonChunk> chunk = ParseGlbHeader(json, json.size(), &error);
				if (!chunk || chunk->Offset + chunk->Length > json.size())
				{
					Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, FString::Format("not a valid GLB file: {}", error)));
					return false;
				}
				json = std::vector<uint8>(json.begin() + static_cast<ptrdiff_t>(chunk->Offset),
					json.begin() + static_cast<ptrdiff_t>(chunk->Offset + chunk->Length));
			}
		}

		const TGltfDataPtr document = ParseGltfJson(json, &error);
		if (!document)
		{
			Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, FString::Format("cgltf cannot parse the document: {}", error)));
			return false;
		}
		cgltf_data& data = *document;
		CLabelMaker labels(In, Out);
		// The declaration order - the reserved labels, the meshes', the materials', then the images' - decides which label of
		// a SubId is declared; GltfMaterialLabels (GltfLabels.cpp) replays it up to the materials', so change both together.
		// What Translate builds (decisions 9, 10), first, for every glTF.
		const bool bFlatMesh = labels.AddReserved(FlatMeshLabel, reflect::core_types::Get().Mesh) != nullptr;
		const bool bDefaultMaterial = labels.AddReserved(DefaultMaterialLabel, reflect::core_types::Get().Material) != nullptr;

		// Vertices are counted once per distinct POSITION accessor (a vertex buffer drawn by several primitives,
		// or shared by two meshes, is one set of vertices); triangles per primitive, as they are drawn.
		int64 vertices = 0;
		int64 triangles = 0;
		std::unordered_set<const cgltf_accessor*> fileAccessors;
		std::unordered_set<const cgltf_accessor*> meshAccessors;
		for (cgltf_size i = 0u; i < data.meshes_count; ++i)
		{
			const cgltf_mesh& mesh = data.meshes[i];
			SPrimitiveCounts meshCounts;
			meshAccessors.clear();
			for (cgltf_size p = 0u; p < mesh.primitives_count; ++p)
			{
				const SPrimitiveCounts counts = CountPrimitive(mesh.primitives[p]);
				if (counts.Positions != nullptr && meshAccessors.insert(counts.Positions).second)
				{
					meshCounts.Vertices += counts.Vertices;
				}
				if (counts.Positions != nullptr && fileAccessors.insert(counts.Positions).second)
				{
					vertices += counts.Vertices;
				}
				meshCounts.Triangles += counts.Triangles;
			}
			triangles += meshCounts.Triangles;
			const FString name = DecodeJsonString(data.meshes[i].name, In, FString::Format("meshes.{}.name", i), Out);
			if (SSubEntryDecl* sub = labels.Add("mesh", name, i, reflect::core_types::Get().Mesh))
			{
				sub->Tags.push_back({ "VertexCount", STagValue::FromInt64(meshCounts.Vertices) });
				sub->Tags.push_back({ "TriangleCount", STagValue::FromInt64(meshCounts.Triangles) });
			}
		}
		// Assimp imports the glTF materials its retrieval order reaches (decision 10's replay, GltfAssimpMaterialOrder); any
		// other keeps its entry, flagged NoBuild: GetBuilds names no build for it, and a reference to it is COOK001.
		const std::vector<uint32> assimpOrder = GltfAssimpMaterialOrder(data);
		std::vector<FString> materialLabels(data.materials_count);   // each glTF material's declared label; empty: none
		for (cgltf_size i = 0u; i < data.materials_count; ++i)
		{
			const FString name = DecodeJsonString(data.materials[i].name, In, FString::Format("materials.{}.name", i), Out);
			if (SSubEntryDecl* sub = labels.Add("material", name, i, reflect::core_types::Get().Material))
			{
				materialLabels[i] = sub->Label;
				if (std::find(assimpOrder.begin(), assimpOrder.end(), static_cast<uint32>(i)) == assimpOrder.end())
				{
					sub->Flags |= ERecordFlags::NoBuild;
				}
			}
		}
		const auto addCompanion = [&] (const FString& Target)
		{
			if (std::find(Out.Companions.begin(), Out.Companions.end(), Target) == Out.Companions.end())
			{
				Out.Companions.push_back(Target);
			}
		};
		// An image no available importer claims (.ktx2, .webp, .dds through extensions) has no record of its own: it is the
		// model's companion, like a buffer, rather than an Unclaimed file.
		const auto isUnclaimed = [] (const FString& Target) { return FindImporterForFile(GetMountPathLeaf(Target)) == nullptr; };
		// The spelling ResolveUri did not pick, a companion too when no importer claims it: whichever spelling holds the file,
		// the cook lists it and the companion watch sees it. A file an importer claims never is, at either spelling (a buffer's
		// picked one goes through isUnclaimed too, an image's is an edge): it is an asset of its own (a texture, or an input map
		// a buffer URI's escape happens to spell, "Controls%2Efrtinputmap"), which a companion is not (§5.2) - the store would
		// class its FILES row Companion, and the cook would list it for the packager to drop. Translate's probe of a claimed
		// image's other spelling is a recorded Build:Path input of its own (ResolveSlotTexture); a buffer read from one is a
		// recorded Build:File input.
		const auto addOther = [&] (const SUriPaths& Paths)
		{
			if (Paths.Other && isUnclaimed(*Paths.Other))
			{
				addCompanion(*Paths.Other);
			}
		};
		for (cgltf_size i = 0u; i < data.images_count; ++i)
		{
			cgltf_image& image = data.images[i];
			const FString name = DecodeJsonString(image.name, In, FString::Format("images.{}.name", i), Out);
			const SSubEntryDecl* sub = labels.Add("image", name, i, reflect::core_types::Get().Texture);
			if (image.uri == nullptr || image.buffer_view != nullptr)
			{
				continue;   // embedded in a buffer
			}
			const FString fieldPath = FString::Format("images.{}.uri", i);
			SUriPaths paths = ResolveUri(In, DecodeJsonString(image.uri, In, fieldPath, Out), fieldPath, Out);
			if (paths.Picked)
			{
				if (isUnclaimed(*paths.Picked))
				{
					addCompanion(*paths.Picked);
				}
				else
				{
					AddPathEdge(Out, sub != nullptr ? sub->SubId : 0u, std::move(*paths.Picked), fieldPath);
				}
			}
			addOther(paths);
		}
		for (cgltf_size i = 0u; i < data.buffers_count; ++i)
		{
			cgltf_buffer& buffer = data.buffers[i];
			if (buffer.uri == nullptr)
			{
				continue;   // a GLB's BIN chunk
			}
			// Both spellings when the URI's escapes decode to another path: Translate reads whichever holds the file (ResolveUri),
			// so the cook lists it with the model (CookedSources.txt, decision 38: a package ships no model source) and the
			// companion watch sees its edits, whichever it is - but a spelling whose file an importer claims, picked or not
			// (addOther): ResolveUri picks the decoded spelling while no file is at the name as written, so a claimed file there
			// would be a companion or not by the order the files arrived in, and nothing analyzes the model again when the
			// buffer appears (a companion's change only notes its owner). Translate reads such a file as the buffer's bytes when
			// it is the one there (AssimpRecordingIo's Find; a recorded Build:File input), as it did before.
			const FString fieldPath = FString::Format("buffers.{}.uri", i);
			const SUriPaths paths = ResolveUri(In, DecodeJsonString(buffer.uri, In, fieldPath, Out), fieldPath, Out);
			if (paths.Picked && isUnclaimed(*paths.Picked))
			{
				addCompanion(*paths.Picked);
			}
			addOther(paths);
		}

		// What the model imports (its Model builder's import table, decision 21), so loading it pins them before its Finalize
		// (the closure walk, §8.5 step 1): mesh:#flat, then each material Assimp imports in Assimp's order (the glTF material's
		// label: one whose label collides has no entry, and Translate refuses the file), then the default it appends. Hard
		// edges from the record to its own sub-entries (an importer declaration, §11.2); a material its meta remaps is the
		// Remap target's instead (ApplySubAssetOverrides), a NoBuild one none (Assimp does not import it, decision 10).
		if (bFlatMesh)
		{
			AddOwnSubAssetEdge(Out, In.FileMountPath, FlatMeshLabel, FString("meshes"));
		}
		for (const uint32 gltfIndex : assimpOrder)
		{
			if (gltfIndex < materialLabels.size() && !materialLabels[gltfIndex].IsEmpty())
			{
				AddOwnSubAssetEdge(Out, In.FileMountPath, materialLabels[gltfIndex], FString::Format("materials.{}", gltfIndex));
			}
		}
		if (bDefaultMaterial)
		{
			AddOwnSubAssetEdge(Out, In.FileMountPath, DefaultMaterialLabel, FString("materials"));
		}

		Out.Tags.push_back({ "MeshCount", STagValue::FromInt64(static_cast<int64>(data.meshes_count)) });
		Out.Tags.push_back({ "MaterialCount", STagValue::FromInt64(static_cast<int64>(data.materials_count)) });
		Out.Tags.push_back({ "ImageCount", STagValue::FromInt64(static_cast<int64>(data.images_count)) });
		Out.Tags.push_back({ "VertexCount", STagValue::FromInt64(vertices) });
		Out.Tags.push_back({ "TriangleCount", STagValue::FromInt64(triangles) });
		return true;
	}

	/**
	 * The builds of a glTF record (M9a decisions 9, 10, 17): Model for the record, Mesh for its `mesh:#flat`, Material for
	 * `material:#default` and for every glTF `material:` entry Assimp imports; none for `image:` entries (M9c), glTF-native
	 * `mesh:` ones (`Hierarchy: Preserve`) and a glTF material Assimp does not import, which Analyze flags NoBuild. Analysis is
	 * the record as the registry holds it (labels, ids, types, flags): the flag is how the record says which.
	 */
	void GetBuilds (const SAnalyzeResult& Analysis, std::vector<SBuildRequest>& Out) const override
	{
		Out.push_back(SBuildRequest { ModelBuilderName, 0u });
		for (const SSubEntryDecl& sub : Analysis.SubEntries)
		{
			if (sub.Label.View() == FStringView(FlatMeshLabel))
			{
				Out.push_back(SBuildRequest { MeshBuilderName, sub.SubId });
			}
			else if (sub.Label.View().StartsWith("material:") && !HasAnyFlags(sub.Flags, ERecordFlags::NoBuild))
			{
				Out.push_back(SBuildRequest { MaterialBuilderName, sub.SubId });
			}
		}
	}

	/**
	 * The Translate step (M9a decisions 10-15, 18; the build service runs it once per source change for the record's steps,
	 * decision 12): the settings (ImportGltfScene refuses Preserve, at Settings.Hierarchy), the glTF's JSON through cgltf (the label and order
	 * functions' input), Assimp through ImportGltfScene over the recording I/O (the source, each `.bin` a recorded File input),
	 * decision 10's count, label and name checks, the model kernel's ConvertModel (ScaleFactor) and ConvertMaterial, each
	 * slot's texture through the registry (decision 15), then WriteModelIntermediate into the value "Intermediate". Every
	 * failure is one BUILD001 naming what failed. Pure but for Assimp's own code (exempt by name, decision 18).
	 */
	EBuildResult Translate (IBuildContext& Context, const SResolvedSettings& Settings, SBuildOutputs& Out) const override
	{
		const FString modelPath(Context.GetAsset().MountPath);
		SModelSettingsEcho settings;
		if (!ReadTranslateSettings(Context, Settings, settings))
		{
			return EBuildResult::Failed;
		}
		// The JSON the label and order functions read: the source, or a binary glTF's JSON chunk.
		const std::span<const uint8> source = Context.ReadSource();
		std::span<const uint8> json = source;
		FString error;
		if (source.size() >= GlbHeaderBytes + GlbChunkHeaderBytes && source[0] == 'g' && source[1] == 'l' && source[2] == 'T' && source[3] == 'F')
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
			ReportTranslate(Context, ESeverity::Error, Build001, FString::Format("cgltf cannot parse the document: {}", error));
			return EBuildResult::Failed;
		}
		const std::vector<uint32> order = GltfAssimpMaterialOrder(*document);

		// Assimp, through the one import function and the one I/O system.
		CTranslateFileSource files(Context);
		CAssimpRecordingIo io(files, modelPath.View());
		CGltfScene imported;
		FString fieldPath;
		if (!ImportGltfScene(io.GetIoSystem(), modelPath.View(), settings, imported, error, &fieldPath))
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
		if (!CheckGltfMaterialOrder(scene, *document, order, error))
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
			ReportTranslate(Context, ESeverity::Error, Build001, FString::Format("the model kernel cannot convert the scene: {}", error));
			return EBuildResult::Failed;
		}
		std::vector<SModelMaterial> materials(scene.mNumMaterials);
		std::vector<FString> warned;
		for (uint32 n = 0u; n < scene.mNumMaterials; ++n)
		{
			SModelMaterial& material = materials[n];
			ConvertMaterial(*scene.mMaterials[n], material);
			material.Label = GltfMaterialLabelOfAssimpIndex(*document, order, n);
			material.GltfIndex = n < order.size() ? order[n] : NoGltfMaterial;
			for (uint32 slot = 0u; slot < ModelMaterialSlotCount; ++slot)
			{
				material.SlotMountPaths[slot] = ResolveSlotTexture(Context, modelPath.View(), material, slot, warned);
			}
		}

		if (!WriteModelIntermediate(settings, streams.Vertices, streams.Indices, streams.Sections, materials, Out.Add(ModelIntermediateValue),
			&error))
		{
			Out.Values.clear();
			ReportTranslate(Context, ESeverity::Error, Build001, FString::Format("the intermediate cannot be written: {}", error));
			return EBuildResult::Failed;
		}
		return EBuildResult::Ok;
	}
};
}

const IAssetImporter& GetGltfImporter () noexcept
{
	static const CGltfImporter importer;
	return importer;
}
}
