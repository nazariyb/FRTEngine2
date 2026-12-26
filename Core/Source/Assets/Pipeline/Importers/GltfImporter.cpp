#include "Assets/Pipeline/Importers/ImporterUtils.h"

#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <cgltf.h>

#include "Assets/Pipeline/Builders/ModelIntermediate.h"
#include "Assets/Pipeline/GltfParse.h"
#include "Assets/Pipeline/Importers/AssimpRecordingIo.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Pipeline/Importers/GltfTranslate.h"
#include "Platform/FileSystem.h"
#include "Text/Uri.h"


namespace frt::assets::importers
{
namespace
{
bool FileExists (const std::filesystem::path& Path)
{
	const std::optional<platform::SFileStat> stat = platform::Stat(Path);
	return stat.has_value() && !stat->bDirectory;
}

// Whether Path, the mount path a URI resolved to, is the model's folder or one above it, up to the mount root ("%2E",
// "a/..", "%2E%2E"): a folder by construction, since the model is in it, so no buffer or image Translate could read (the
// store refuses a companion at the mount root, and one naming a folder names no file).
bool IsFolderOfModel (FStringView Path, FStringView ModelMountPath) noexcept
{
	return ModelMountPath.Len() > Path.Len() && ModelMountPath[Path.Len()] == '/' && ModelMountPath.StartsWith(Path);
}

/**
 * The mount paths a buffer or image URI names (DescribeGltfLabels' resolver for Model.Gltf's Analyze). Picked is resolved as
 * AssimpRecordingIo's Find reads a buffer (Translate reads the same file) and as the slot resolver (CGltfSlotResolver)
 * probes an image: the name as written when it names a file beside the model, else its URI escapes decoded when that names
 * one ("Brick%20Wall.png"). When neither exists the decoded form is picked (a glTF URI is escaped by definition), so the
 * edge waits for the file the exporter meant. Other is the spelling not picked, when the URI holds an escape and both
 * spellings are paths relative to the model's folder: Find tries the name as written, then the decoded one, at every
 * Translate, while Analyze runs again only when the glTF or its settings change, so a file that appears or goes at either
 * spelling moves Translate to the other one with no Analyze (M9a's cross-piece review, G1-2). A spelling that resolves to
 * the model's folder or one above it (IsFolderOfModel) is neither: it names no file. A URI neither spelling of which is a
 * path relative to the model's folder that may name a file is a warning and no edge. (`data:` URIs are embedded bytes:
 * DescribeGltfLabels asks nothing for them.)
 */
SGltfUriPaths ResolveUri (const SAnalyzeInput& In, FStringView Uri, FStringView FieldPath, SAnalyzeResult& Out)
{
	SGltfUriPaths paths;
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
		SDiagnostic diagnostic = MakeFileDiagnostic(
			In, ESeverity::Warning,
			FString::Format(
				"the URI '{}' is not recorded: {}", Uri, DescribeReferenceProblem(decoded ? decodedProblem : problem)));
		diagnostic.FieldPath = FString(FieldPath);
		Out.Diagnostics.push_back(std::move(diagnostic));
	}
	return paths;
}

// ---------------- Translate (M9a decisions 10-15, 18; piece K9b; the translation itself is TranslateGltf since M9c) ----------------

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
 * GetMountPathParent, IsWellFormedMountPath and ResolveMountPath), because Translate's output depends on the rule - the file
 * each buffer is read from, the mount path each slot's texture is probed at and the intermediate stores - and this file is a
 * source of the Translate:Model.Gltf row, while those files are not (the row would otherwise move with every edit of the
 * registry's types). GltfTranslateTest holds this copy equal to Analyze's resolution (which is ResolveRelativeReference's) on
 * every case they differ by, so neither changes alone.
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

	virtual std::optional<std::span<const uint8>> ReadRoot () override { return Context.ReadSource(); }

	virtual std::optional<std::vector<uint8>> Read (FStringView Name) override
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
 * A slot's external image as Model.Gltf's intermediate stores it (decision 15): the mount path of the URI as written
 * (relative to the model's folder) when a record answers it (ResolvePath, a recorded Build:Path input), else its URI-decoded
 * form's when one answers that, else none. A glTF's external image is never embedded (TranslateGltf takes its embedded
 * ones, `data:` URIs and buffer views, from Assimp).
 */
class CGltfSlotResolver final : public IGltfSlotResolver
{
public:
	explicit CGltfSlotResolver (IBuildContext& InContext)
		: Context(InContext)
		, ModelPath(InContext.GetAsset().MountPath)
	{}

	virtual SGltfSlotImage ResolveImage (FStringView Uri, FStringView DecodedUri) override
	{
		SGltfSlotImage image;
		for (const FStringView form : { Uri, DecodedUri })
		{
			if (form.IsEmpty())
			{
				continue;
			}
			if (std::optional<FString> path = ResolveTranslateUri(ModelPath.View(), form);
				path && Context.ResolvePath(path->View(), FStringView()).IsValid())
			{
				image.Kind = SGltfSlotImage::EKind::MountPath;
				image.MountPath = std::move(*path);
				return image;
			}
		}
		return image;
	}

private:
	IBuildContext& Context;
	const FString ModelPath;
};


/**
 * Model.Gltf (§7.11, Analyze in M3): the JSON only, through vendored cgltf in parse-only mode - a .gltf whole (hashed in the
 * same read), a .glb's JSON chunk alone - then what the record declares, DescribeGltfLabels (GltfLabels.h; M9c decision 26,
 * shared with Model.Blender): the sub-entries of what Translate builds (mesh:#flat, material:#default), the glTF-native
 * mesh:, material: (NoBuild when Assimp does not import it, M9a decision 10) and image: entries (Embedded when embedded and
 * used by a built material, M9c decision 45), the external images' edges and the companions, the record's edges to its own
 * sub-assets and the facts - over this file's resolver of URIs (ResolveUri, FileExists: the probes beside the analyzed
 * file). An external image URI whose file an importer claims is a Build | Path | Declared edge from the image's sub-entry
 * to that file's Texture record; a file with no record of its own - a buffer, and an image no available importer claims
 * (.ktx2, .webp, .dds) - is a Companion only, never an edge (§5.2), in both spellings of an escaped URI as ResolveUri says.
 * The `<stem>_mat<N>.frtmat.yml` files beside a model follow Assimp's material index and are not linked here.
 *
 * From M9a (piece K9b) the importer also names the record's builds (GetGltfBuilds: Model, Mesh, Material, and since M9c a
 * Texture per Embedded image) and runs its Translate step (TranslateGltf over the source and its slot resolver: Assimp once
 * per source change through ImportGltfScene and the recording I/O, the model kernel, then the intermediate - FRMI v2 - and
 * the embedded images' values its builders read). This file is a source of the Translate:Model.Gltf row
 * (Assets/BuilderVersions.inl): Translate and its helpers above are pure; Analyze's own file probes (FileExists, ResolveUri's
 * folder, the GLB chunk read) are exempt by name in Tools/Lint/CheckPipeline.py - Translate never calls them.
 */
class CGltfImporter final : public IAssetImporter
{
public:
	virtual const SImporterDesc& GetInfo () const noexcept override
	{
		static const SImporterDesc* const desc = FindImporter("Model.Gltf");
		return *desc;
	}

	virtual bool Analyze (
		const SAnalyzeInput& In,
		const SResolvedSettings& /*Settings*/,
		SAnalyzeResult& Out) const override
	{
		std::vector<uint8> json;
		FString error;
		if (GetMountPathLeaf(In.FileMountPath).EndsWith<ESearchCase::IgnoreCase>(".glb"))
		{
			std::optional<std::vector<uint8>> chunk = ReadGlbJsonChunk(In.Path, &error);
			if (!chunk)
			{
				Out.Diagnostics.push_back(MakeFileDiagnostic(
					In, ESeverity::Error, FString::Format("cannot read the GLB's JSON chunk: {}", error)));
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
					Out.Diagnostics.push_back(
						MakeFileDiagnostic(In, ESeverity::Error, FString::Format("not a valid GLB file: {}", error)));
					return false;
				}
				json = std::vector<uint8>(
					json.begin() + static_cast<ptrdiff_t>(chunk->Offset),
					json.begin() + static_cast<ptrdiff_t>(chunk->Offset + chunk->Length));
			}
		}

		const TGltfDataPtr document = ParseGltfJson(json, &error);
		if (!document)
		{
			Out.Diagnostics.push_back(MakeFileDiagnostic(
				In, ESeverity::Error, FString::Format("cgltf cannot parse the document: {}", error)));
			return false;
		}
		// An image no available importer claims (.ktx2, .webp, .dds through extensions) has no record of its own: it is the
		// model's companion, like a buffer, rather than an Unclaimed file.
		const auto resolveUri = [&In] (FStringView Uri, FStringView FieldPath, bool /*bImage*/, SAnalyzeResult& Result)
		{
			return ResolveUri(In, Uri, FieldPath, Result);
		};
		const auto isClaimed = [] (FStringView MountPath)
		{
			return FindImporterForFile(GetMountPathLeaf(MountPath)) != nullptr;
		};
		const SGltfLabelResolver resolver { In, resolveUri, isClaimed };
		DescribeGltfLabels(*document, resolver, Out);
		return true;
	}

	// The builds of a glTF record: GetGltfBuilds (GltfLabels.h), which Model.Blender's importer shares.
	virtual void GetBuilds (const SAnalyzeResult& Analysis, std::vector<SBuildRequest>& Out) const override
	{
		GetGltfBuilds(Analysis, Out);
	}

	/**
	 * The Translate step (M9a decisions 10-15, 18; the build service runs it once per source change for the record's steps,
	 * decision 12): TranslateGltf (GltfTranslate.h; M9c decision 26) over the source and its buffers through the build context
	 * (CTranslateFileSource) and each slot's external image through the registry (CGltfSlotResolver, decision 15), into the
	 * value "Intermediate" and the embedded images' values. Pure but for Assimp's own code (exempt by name, decision 18).
	 */
	virtual EBuildResult Translate (
		IBuildContext& Context,
		const SResolvedSettings& Settings,
		SBuildOutputs& Out) const override
	{
		const FString modelPath(Context.GetAsset().MountPath);
		CTranslateFileSource files(Context);
		CGltfSlotResolver slots(Context);
		return TranslateGltf(
			Context, SGltfTranslateInput { Settings, files, slots, modelPath.View(), modelPath.View() }, Out);
	}
};
}


const IAssetImporter& GetGltfImporter () noexcept
{
	static const CGltfImporter importer;
	return importer;
}
}
