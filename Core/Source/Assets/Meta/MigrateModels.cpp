#include "Assets/Meta/MigrateModels.h"


/**
 * `migrate model-materials` (MigrateModels.h; AssetManager-Design §14.3, §14.8; M9a decision 39; piece T9). Dev only, as
 * the other material migrations are: the migrate table names it only where FRT_WITH_DEV_TOOLS is on (Migrations.cpp), and
 * it runs over the material-use reader, the migrations' compare (CMaterialMigrationCompare, MaterialMigrationCompare.h,
 * over DiffMaterialFields) and the build service, all dev tools. Every material it reads is the migrations' record,
 * SMaterialFields (M9a decision 61), never the payload SMaterial.
 *
 * Per root it plans before it writes anything:
 * 1. the root's refusals: the ledger without material-refs and documents.material; a `_mat<N>` document beside a model,
 *    not migrated yet, with no recordings in a root that does not record model-materials;
 * 2. ownership: the recordings' uses by document (GUID, or the requested path's document for a `-` use), each document
 *    owned by one model call site, standalone, or mixed; the `_mat<N>` documents beside the root's models that no use names;
 * 3. per owned document: its model's labels (GltfLabels over the glTF's JSON) and meta, its own bytes and `base:`, the
 *    model's Remap entry for its label; what is migrated already is skipped, the rest is planned or refused;
 * 4. the builds (a build service of the step's own, over this process's DDC and no BuildState, CStepBuilds): each model
 *    material a planned document's override or a `-` call site needs (EnsureNow, its Header decoded as the material type
 *    decodes one, a Header that does not read back rebuilt once as a load's miss), then a transient Material build of each
 *    planned document's bytes (or, for a document whose base: is in place and whose Remap entry is not, of its bytes as
 *    they are), read back the same way, those a repair left failed built again; a build that gives no material refuses
 *    its document with the build's failure; every recorded call site compared, any difference aborting the root; a
 *    document with comments is never written: once it compares equal its planned bytes are printed for a merge by hand;
 * 5. one op of the root's writer (documents, then metas), the files scanned again, and only then each file's line and JSON
 *    object printed; a dry run (no writer) prints them after step 4 and writes nothing.
 */
#if FRT_WITH_DEV_TOOLS

#include <algorithm>
#include <array>
#include <bit>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include "Enum.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Editing/DocumentSnapshot.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/DocumentWriters.h"
#include "Assets/Meta/MaterialMigrationCompare.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/MigrateTextures.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/GltfParse.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Pipeline/Importers/LegacyMaterialTree.h"
#include "Assets/RecordFrames.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Types/CookedContainer.h"
#include "Assets/Types/TextureTypes.h"
#include "Graphics/Render/MaterialApply.h"
#include "Graphics/Render/MaterialData.h"
#include "Graphics/Render/MaterialFields.h"
#include "Graphics/Render/MaterialUseReader.h"
#include "Hash/Compression.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/CanonicalEmitter.h"
#include "Reflect/DataTreeArchive.h"
#include "Reflect/DataTreeEdit.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/DocumentIO.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"
#include "Text/JsonWriter.h"
#include "Unicode/DisplayText.h"


namespace frt::assets
{
namespace
{
using graphics::EMaterialLeaf;
using graphics::SMaterialData;
using graphics::SMaterialFields;
using graphics::SMaterialUse;
using reflect::CDataTree;
using reflect::CDataTreeEdit;
using reflect::HDataNode;
using unicode::ToDisplayText;

constexpr FStringLiteral Step = "model-materials";
constexpr FStringLiteral ModelImporter = "Model.Gltf";
constexpr FStringLiteral BaseKey = "base";
constexpr FStringLiteral RemapKey = "Remap";
constexpr FStringLiteral DocumentExtension = ".frt";
constexpr FStringLiteral LegacyMaterialExtension = ".frtmat.yml";
constexpr FStringLiteral MaterialMarker = "_mat";
// What the root's ledger must record first (decision 39: the legacy materials are migrated before the model materials).
constexpr FStringLiteral RequiredSteps[] = { "material-refs", "documents.material" };
// The bound on the step's builds per root (decision 57's rule: every wait bounded): Translate of a large glTF in Debug and
// a few dozen materials take seconds; ten minutes means a build is stuck.
constexpr double BuildTimeoutSeconds = 600.0;
// The step's build service's workers: enough for a root's materials, without a second machine-wide pool.
constexpr uint32 MaxBuildThreads = 8u;
// The passes that build again the transient builds a repair left failed (Compare): the build service's own bound on a
// request's runs after repairs (BuildServiceImpl.h, kMaxUpstreamRepairRetries), one level of a base chain each.
constexpr uint32 MaxRepairPasses = 3u;

// The forced-mismatch seam (SetModelMaterialsRecordedMetallicForTest): the document whose recorded defaults read with
// another metallic factor, and that factor.
FString MetallicSeamPath;
float MetallicSeamValue = 0.0f;

[[nodiscard]] reflect::TypeId GetMaterialType () noexcept
{
	return reflect::CTypeRegistry::Get().Find(reflect::TTypeTraits<SMaterialData>::Name).Type;
}

// A problem about Subject (a mount path), its File relative to the owner root when Mounts knows the mount.
[[nodiscard]] SDiagnostic MakeProblem (
	const CMountTable& Mounts,
	ESeverity Severity,
	uint32 Code,
	FStringView Subject,
	FString Message)
{
	SDiagnostic problem;
	problem.Severity = Severity;
	problem.Code = Code;
	problem.Subject = FString(Subject);
	problem.Message = std::move(Message);
	FStringView mountName;
	FStringView relative;
	if (SplitMountPath(Subject, mountName, relative))
	{
		if (const SMount* mount = Mounts.Find(mountName); mount != nullptr)
		{
			problem.File = mount->GetSourceFile(relative);
		}
	}
	return problem;
}

// A file's bytes from one unchanged version of it; nullopt when it cannot be read or changed meanwhile.
[[nodiscard]] std::optional<FString> ReadStableBytes (const std::filesystem::path& Path)
{
	FString bytes;
	const platform::EStableRead read = platform::ReadFileChunksStable(Path, [&bytes] (std::span<const uint8> Chunk)
	{
		bytes += FStringView(reinterpret_cast<const char*>(Chunk.data()), static_cast<uint32>(Chunk.size()));
	});
	return read == platform::EStableRead::Stable ? std::optional<FString>(std::move(bytes)) : std::nullopt;
}

[[nodiscard]] SAssetOpStep MakeWrite (FStringView MountPath, FStringView Text, const hash::SContentHash& Prior)
{
	SAssetOpStep step;
	step.Kind = EAssetOpStep::WriteFile;
	step.Path = FString(MountPath);
	step.Bytes.assign(Text.AsBytes().begin(), Text.AsBytes().end());
	step.Hash = hash::HashContent(Text.AsBytes());
	step.Prior = EAssetOpPrior::Holds;
	step.PriorHash = Prior;
	return step;
}

// Why Step cannot be one step of the root's op (FitsOpJournalFrame): the writer refuses a whole op that holds it.
[[nodiscard]] FString DescribeTooLarge (FStringView MountPath, const SAssetOpStep& Write)
{
	return FString::Format(
		"{} would be {} MiB written, past the {} MiB the operation journal holds in one step", ToDisplayText(MountPath),
		(Write.Bytes.size() + (1u << 20u) - 1u) >> 20u, record_frames::MaxPayloadBytes >> 20u);
}

/**
 * The pre-M9a runtime's name for a model's material: `<stem>_mat<N>.frt`, N decimal with no leading zero (as
 * std::to_string spelled it). OutStem and OutIndex; false for any other name.
 */
[[nodiscard]] bool ParseModelMaterialLeaf (FStringView Leaf, FStringView& OutStem, uint32& OutIndex) noexcept
{
	if (Leaf.Len() <= DocumentExtension.Len() || !Leaf.EndsWith<ESearchCase::IgnoreCase>(DocumentExtension))
	{
		return false;
	}
	const FStringView name = Leaf.Left(Leaf.Len() - DocumentExtension.Len());
	const uint32 marker = name.FindLast(MaterialMarker);
	if (marker == FStringView::NotFound || marker == 0u)
	{
		return false;
	}
	const FStringView digits = name.RightChop(marker + MaterialMarker.Len());
	if (digits.IsEmpty() || digits.Len() > 9u || (digits.Len() > 1u && digits[0] == '0'))
	{
		return false;
	}
	uint32 index = 0u;
	for (const char ch : digits)
	{
		if (ch < '0' || ch > '9')
		{
			return false;
		}
		index = index * 10u + static_cast<uint32>(ch - '0');
	}
	OutStem = name.Left(marker);
	OutIndex = index;
	return true;
}

// "/Project/M/X_mat1.frtmat.yml" -> "/Project/M/X_mat1.frt": the document `migrate documents` made of a requested legacy path.
[[nodiscard]] std::optional<FString> GetDocumentSpelling (FStringView MountPath)
{
	if (MountPath.Len() <= LegacyMaterialExtension.Len()
		|| !MountPath.EndsWith<ESearchCase::IgnoreCase>(LegacyMaterialExtension))
	{
		return std::nullopt;
	}
	FString path(MountPath.Left(MountPath.Len() - LegacyMaterialExtension.Len()));
	path += FStringView(DocumentExtension);
	return path;
}

// How a call site is named in the output: "model:<model>#<N>" (format v1's caller), or "standalone".
[[nodiscard]] FString DescribeCaller (const SMaterialUse& Use)
{
	return Use.IsStandalone() ? FString("standalone") : FString::Format("model:{}#{}", Use.ModelPath, Use.AssimpIndex);
}

// A reference's value as one tree (WriteAssetRefNode's flow map), for CDataTreeEdit::SetSubtree.
bool MakeReferenceTree (const SArchiveRef& Reference, CDataTree& Out, FString& Error)
{
	reflect::CDataTreeBuilder builder;
	if (!reflect::WriteAssetRefNode(builder, Reference, &Error))
	{
		return false;
	}
	SDiagnostic error;
	if (!builder.Finish(Out, &error))
	{
		Error = error.Message;
		return false;
	}
	return true;
}

/**
 * A reference as the canonical writer spells it as a value (`{ $asset: <guid>, sub: "<label>", path: <mount path> }`, a path
 * that needs quotes in flow quoted), so that `<key path>: <this>` pasted into a document reads back as the same reference.
 * False when the reference cannot be written.
 */
[[nodiscard]] bool FormatReference (const SArchiveRef& Reference, FString& Out)
{
	constexpr FStringLiteral Key = "v";
	CDataTree value;
	FString error;
	if (!MakeReferenceTree(Reference, value, error))
	{
		return false;
	}
	CDataTreeEdit edit;
	const uint32 root = edit.ResetToMap();
	CDataTree document;
	FString text;
	if (edit.SetSubtree(root, Key, value.GetRoot()) == CDataTreeEdit::InvalidNode || !edit.Finish(document)
		|| !reflect::EmitCanonical(document, reflect::SEmitPolicy {}, text))
	{
		return false;
	}
	const FString prefix = FString::Format("{}: ", Key);
	FStringView line = text.View();
	if (!line.StartsWith(prefix.View()) || !line.EndsWith('\n'))
	{
		return false;
	}
	line = line.Mid(prefix.Len(), line.Len() - prefix.Len() - 1u);
	if (line.Contains('\n'))
	{
		return false;
	}
	Out = FString(line);
	return true;
}

// How a person reads a texture reference in a report line: its mount path, and the sub-asset's label after a '#'.
[[nodiscard]] FString DescribeReference (const SArchiveRef& Reference)
{
	return Reference.Sub.IsEmpty() ? FString(Reference.Path) : FString::Format("{}#{}", Reference.Path, Reference.Sub);
}


/**
 * The fields DiffMaterialFields names (SMaterialFields' members, SMaterial's v9 names), in its order, each with the
 * material leaf a document decides it by: its key path is MaterialLeafPaths of that leaf. Flags (the derived
 * UseBaseColorTexture) follows the base colour texture, so a person settles it at albedo.texture.
 */
struct SComparedField
{
	FStringLiteral Member;
	EMaterialLeaf Leaf;
};


constexpr SComparedField ComparedFields[] = {
	{ "DiffuseAlbedo", EMaterialLeaf::AlbedoColor },
	{ "BaseColorTexturePath", EMaterialLeaf::AlbedoTexture },
	{ "Metallic", EMaterialLeaf::Metallic },
	{ "Roughness", EMaterialLeaf::Roughness },
	{ "Emissive", EMaterialLeaf::EmissiveColor },
	{ "EmissiveIntensity", EMaterialLeaf::EmissiveIntensity },
	{ "EmissiveTexturePath", EMaterialLeaf::EmissiveTexture },
	{ "MetallicRoughnessTexturePath", EMaterialLeaf::MetallicRoughnessTexture },
	{ "NormalTexturePath", EMaterialLeaf::NormalTexture },
	{ "NormalScale", EMaterialLeaf::NormalScale },
	{ "OcclusionTexturePath", EMaterialLeaf::OcclusionTexture },
	{ "OcclusionStrength", EMaterialLeaf::OcclusionStrength },
	{ "AlphaMode", EMaterialLeaf::AlphaMode },
	{ "AlphaCutoff", EMaterialLeaf::AlphaCutoff },
	{ "bDoubleSided", EMaterialLeaf::DoubleSided },
	{ "SpecularFactor", EMaterialLeaf::SpecularFactor },
	{ "Ior", EMaterialLeaf::SpecularIor },
	{ "Transmission", EMaterialLeaf::SpecularTransmission },
	{ "Flags", EMaterialLeaf::AlbedoTexture },
};
constexpr uint32 FlagsField = static_cast<uint32>(std::size(ComparedFields)) - 1u;

// The field DiffMaterialFields' message names ("Roughness: A ..."), or nullopt for a message this table does not know.
[[nodiscard]] std::optional<uint32> FindComparedField (FStringView Difference) noexcept
{
	const SStringSplit split = Difference.SplitFirst(':');
	for (uint32 i = 0u; i < std::size(ComparedFields); ++i)
	{
		if (split && split.Left == FStringView(ComparedFields[i].Member))
		{
			return i;
		}
	}
	return std::nullopt;
}

// Field's value of From copied into To, so that the next DiffMaterialFields names the next differing field.
void CopyComparedField (uint32 Field, const SMaterialFields& From, SMaterialFields& To)
{
	if (Field == FlagsField)
	{
		To.Flags = From.Flags;
		return;
	}
	switch (ComparedFields[Field].Leaf)
	{
		case EMaterialLeaf::AlbedoColor: To.DiffuseAlbedo = From.DiffuseAlbedo; break;
		case EMaterialLeaf::AlbedoTexture: To.BaseColorTexturePath = From.BaseColorTexturePath; break;
		case EMaterialLeaf::Metallic: To.Metallic = From.Metallic; break;
		case EMaterialLeaf::Roughness: To.Roughness = From.Roughness; break;
		case EMaterialLeaf::EmissiveColor: To.Emissive = From.Emissive; break;
		case EMaterialLeaf::EmissiveIntensity: To.EmissiveIntensity = From.EmissiveIntensity; break;
		case EMaterialLeaf::EmissiveTexture: To.EmissiveTexturePath = From.EmissiveTexturePath; break;
		case EMaterialLeaf::MetallicRoughnessTexture:
			To.MetallicRoughnessTexturePath = From.MetallicRoughnessTexturePath;
			break;
		case EMaterialLeaf::NormalTexture: To.NormalTexturePath = From.NormalTexturePath; break;
		case EMaterialLeaf::NormalScale: To.NormalScale = From.NormalScale; break;
		case EMaterialLeaf::OcclusionTexture: To.OcclusionTexturePath = From.OcclusionTexturePath; break;
		case EMaterialLeaf::OcclusionStrength: To.OcclusionStrength = From.OcclusionStrength; break;
		case EMaterialLeaf::AlphaMode: To.AlphaMode = From.AlphaMode; break;
		case EMaterialLeaf::AlphaCutoff: To.AlphaCutoff = From.AlphaCutoff; break;
		case EMaterialLeaf::DoubleSided: To.bDoubleSided = From.bDoubleSided; break;
		case EMaterialLeaf::SpecularFactor: To.SpecularFactor = From.SpecularFactor; break;
		case EMaterialLeaf::SpecularIor: To.Ior = From.Ior; break;
		case EMaterialLeaf::SpecularTransmission: To.Transmission = From.Transmission; break;
	}
}

// A colour channel as the document form reads it back bit for bit: the shortest text of its exact value as a double (B9's
// rule for colours, S1-30: SColor reads a double).
[[nodiscard]] FString FormatChannel (float Value)
{
	return FString::Format("{}", static_cast<double>(Value));
}

// A build's failure (GetFailure: its lines joined by '\n') on one line, for a refusal's message.
[[nodiscard]] FString OneLine (FStringView Text)
{
	FString out;
	uint32 begin = 0u;
	while (begin < Text.Len())
	{
		uint32 end = Text.Find('\n', begin);
		if (end == FStringView::NotFound)
		{
			end = Text.Len();
		}
		const FStringView line = Text.Mid(begin, end - begin).TrimStartAndEnd();
		if (!line.IsEmpty())
		{
			out.AppendFormat("{}{}", out.IsEmpty() ? "" : "; ", line);
		}
		begin = end + 1u;
	}
	return out;
}


// A built material's Header, decoded as the material asset type decodes one: its present mask and its data, each texture
// reference the id its import names (a zero GUID is the material itself, Self).
struct SBuiltMaterial
{
	uint64 Mask = 0u;
	SMaterialData Data;
};


[[nodiscard]] std::optional<SBuiltMaterial> DecodeBuiltMaterial (std::span<const uint8> Header, const SGuid& Self)
{
	SCookedDataView view;
	if (!ReadCookedDataChunk(Header, view)
		|| view.Header.TypeId != GetCookedTypeId(reflect::TTypeTraits<SMaterialData>::Name) || view.Payload.size() < 8u)
	{
		return std::nullopt;
	}
	SBuiltMaterial out;
	out.Mask = ReadCookedLe(view.Payload, 0u, 8u);
	std::vector<SAssetId64> ids;
	ids.reserve(view.ImportCount);
	for (uint32 i = 0u; i < view.ImportCount; ++i)
	{
		const SCookedImport import = view.GetImport(i);
		ids.push_back(MakeAssetId64(SAssetId { import.Guid.IsValid() ? import.Guid : Self, import.SubId }));
	}
	const std::span<const uint8> stream = view.Payload.subspan(8u);
	if (reflect::ReadCooked(GetMaterialType(), stream, &out.Data, ids) != stream.size())
	{
		return std::nullopt;
	}
	return out;
}


/**
 * The step's own build service over the run's registry (decision 39: the planned documents are built through the real
 * pipeline): the machine's DDC (CDerivedDataCache::OpenDefault: FRT_DDC_DIR, else the per-user store), a chunk source to
 * read what it publishes, a small worker pool, and no BuildState (StateRoot empty: every entry lives in memory). Made at
 * the first build the root needs, so a run with nothing to compare touches neither the DDC nor the logs.
 *
 * Why no BuildState, not even read: the root's BuildState.log and BuildJournal.log belong to its owner and to the DDC that
 * owner built with, and the build service trusts a current entry without reading the DDC (BuildService.h: the fast path
 * publishes its locations with no I/O; the repair is a load's failed read, ReportReadFailure, or a step that finds an
 * upstream's record gone). The DDC opened here is this process's, which another FRT_DDC_DIR, a collected store or a
 * gate's private DDC makes another one. Read with it, an entry naming values this DDC lacks made a model's material
 * "Ready" with a Header no file holds, and a transient build failed on its base's stale step with nothing to say why;
 * and a crash the journal records would refuse a step here. So the step judges from the sources and this DDC alone: a
 * warm DDC still answers every step (a DDC hit costs its inputs' hashes on a worker, not a build), a cold or collected
 * one builds, and Local/ is neither read nor written (the read-only rule; decision 39's 0 state appends).
 */
class CStepBuilds
{
public:
	bool Open (const SMigrateContext& Context, FString& Error)
	{
		if (!Ddc.OpenDefault(nullptr, &Error))
		{
			Error = FString::Format("the derived-data cache cannot be opened: {}", Error);
			return false;
		}
		jobs::SWorkerPoolDesc poolDesc;
		poolDesc.ThreadCount = (std::min)(MaxBuildThreads, jobs::CWorkerPool::GetDefaultThreadCount());
		poolDesc.Name = "FRT Migrate Models";
		Pool = std::make_unique<jobs::CWorkerPool>(poolDesc);
		Chunks = std::make_unique<CDdcChunkSource>(Ddc.GetRoot());
		SBuildServiceDesc desc;
		desc.Ddc = &Ddc;
		desc.Registry = Context.Registry;
		desc.Pool = Pool.get();
		desc.ChunkSource = Chunks.get();
		desc.Heap = &Heap;
		desc.StateRoot.clear();   // no BuildState (see the class comment)
		desc.bWriter = false;
		Service = CreateBuildService(desc, &Error);
		return Service != nullptr;
	}

	~CStepBuilds ()
	{
		Service.reset();
		Chunks.reset();
		Pool.reset();
	}

	// Id's Header as published: a transient build's block, or a stored value read from its DDC file (zstd inflated, its raw
	// hash checked); nullopt when nothing is published or it does not read, with OutWhy saying which.
	[[nodiscard]] std::optional<std::vector<uint8>> ReadHeader (SAssetId64 Id, FString* OutWhy = nullptr) const
	{
		const auto fail = [OutWhy] (FString Why)
		{
			if (OutWhy != nullptr)
			{
				*OutWhy = std::move(Why);
			}
			return std::nullopt;
		};
		SIoChunkLocation location;
		if (!Chunks->Resolve(SIoChunkId::Make(Id, 0u, EIoChunkKind::Header), location))
		{
			return fail("nothing is published for it");
		}
		if (location.IsMemory())
		{
			const std::span<const uint8> bytes = location.Memory.GetBytes();
			return std::vector<uint8>(bytes.begin(), bytes.end());
		}
		FString path;
		if (!Chunks->OpenFile(location.FileIndex, path))
		{
			return fail("the DDC file it is published in has no path");
		}
		const std::optional<std::vector<uint8>> file = platform::ReadFileBytesUncached(path.ToPath());
		if (!file.has_value())
		{
			return fail(FString::Format("its DDC file {} cannot be read", path));
		}
		if (location.Offset + location.StoredSize > file->size())
		{
			return fail(FString::Format("its DDC file {} is shorter than its published location", path));
		}
		std::vector<uint8> stored(
			file->begin() + static_cast<ptrdiff_t>(location.Offset),
			file->begin() + static_cast<ptrdiff_t>(location.Offset + location.StoredSize));
		if (location.Codec == EChunkCodec::Zstd)
		{
			std::optional<std::vector<uint8>> raw = compression::DecompressZstd(stored, location.RawSize);
			if (!raw.has_value())
			{
				return fail(FString::Format("its bytes in DDC file {} do not decompress", path));
			}
			stored = std::move(*raw);
		}
		if (stored.size() != location.RawSize || hash::HashContent(stored) != location.RawHash)
		{
			return fail(FString::Format("its bytes in DDC file {} do not match their hash", path));
		}
		return stored;
	}

	CDerivedDataCache Ddc;
	CAssetHeap Heap;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	std::unique_ptr<CDdcChunkSource> Chunks;
	std::unique_ptr<CBuildService> Service;
};


// A model's imported material as the step built it (GetImported): built and decoded, or why not.
struct SImportedMaterial
{
	SAssetId64 Id;
	std::optional<SBuiltMaterial> Built;
	FString Failure;   // empty when Built holds it
};


// One Model.Gltf record of the root, read once when an owned document needs it.
struct SModelEntry
{
	FString MountPath;
	SGuid Guid;
	SRecordId Record;
	std::vector<uint32> Beside;   // Documents of the `<stem>_mat<N>.frt` pattern beside it
	bool bLoaded = false;
	FString Refusal;               // why its documents cannot be migrated; empty: they can
	std::vector<FString> Labels;   // by Assimp index, the appended default last; empty: undeclared
	// Its meta, as read.
	FString MetaPath;
	FString MetaBytes;
	hash::SContentHash MetaHash;
	SAssetMeta Meta;
	std::vector<std::pair<FString, SGuid>> Remap;   // its SubAssets.Remap entries: label and target GUID (invalid: none)
	bool bHasComments = false;
	// The plan: the documents whose Remap entries this run writes, in Assimp index order.
	std::vector<uint32> NewEntries;
	FString NewMetaText;
	std::map<uint32, SImportedMaterial> Imported;   // Assimp index -> its built material
};


// One recorded use that names no document now (GUID `-`, or a GUID no record holds, with no document at its path).
struct SLostCallSite
{
	const SMaterialUse* Use = nullptr;
	uint32 Model = ~0u;
};


// One frt.Material document of the root that recordings or the `_mat<N>` pattern name.
struct SDocumentEntry
{
	FString MountPath;
	SGuid Guid;
	SAssetId64 Id;
	std::filesystem::path File;
	std::vector<const SMaterialUse*> Uses;   // the distinct recorded uses that name it
	uint32 Model = ~0u;                      // Models index of the model that owns it
	uint32 Index = 0u;                       // that model's Assimp index
	FString Label;
	SDocumentRead Read;
	bool bDocumentDone = false;    // its base: names the label already, by label
	bool bRemapDone = false;       // the model's Remap names it already
	bool bHoldsComments = false;   // its planned bytes are printed for a merge by hand, once they compare equal
	// The plan.
	std::optional<SArchiveRef> Override;   // albedo.texture added: the recorded override's texture, as its slot claims it
	FString NewText;
	CDataTree NewTree;
	std::optional<SBuiltMaterial> Built;   // the planned bytes' transient build
	uint32 Compared = 0u;                  // call sites compared equal
	bool bRefused = false;
};


class CModelMigration
{
public:
	explicit CModelMigration (const SMigrateContext& InContext)
		: Context(InContext)
		, Comparer(InContext)
	{}

	// ---- 1. Opening and the root's refusals ----

	// False, with Out.Error, when the step cannot run at all (no registry, frt.Material not registered, recordings that
	// do not read).
	bool Open ()
	{
		if (Context.Registry == nullptr || Context.Mounts == nullptr)
		{
			Out.Error = FString::Format("migrate {} runs over a registry, and this run has none", Step);
			return false;
		}
		if (GetMaterialType() == reflect::InvalidTypeId)
		{
			Out.Error = FString::Format(
				"migrate {}: {} is not registered in this build", Step, reflect::TTypeTraits<SMaterialData>::Name);
			return false;
		}
		for (const std::filesystem::path& file : Context.MaterialUseFiles)
		{
			const std::optional<FString> text = platform::ReadFileText(file);
			std::vector<SMaterialUse> uses;
			FString error;
			if (!text.has_value() || !graphics::ReadMaterialUses(text->View(), uses, error))
			{
				Out.Error = FString::Format(
					"migrate {}: --material-uses: {}: {}", Step, FString::FromPath(file, EPathStyle::Generic),
					text.has_value() ? error.View() : FStringView("cannot be read"));
				return false;
			}
			for (SMaterialUse& use : uses)
			{
				// The same use recorded by two runs is one call site.
				const bool bSeen = std::any_of(
					Uses.begin(), Uses.end(), [&] (const std::unique_ptr<SMaterialUse>& Other)
				{
					return Other->DefaultHash == use.DefaultHash && Other->Guid == use.Guid
						&& Other->MaterialPath == use.MaterialPath && Other->ModelPath == use.ModelPath
						&& Other->AssimpIndex == use.AssimpIndex;
				});
				if (!bSeen)
				{
					Uses.push_back(std::make_unique<SMaterialUse>(std::move(use)));
				}
			}
		}
		return true;
	}

	[[nodiscard]] const CRegistryView& View () const { return Context.Registry->Live(); }

	[[nodiscard]] bool IsOwnMountPath (FStringView MountPath) const noexcept
	{
		const SMount* mount = Context.Mounts->Find(GetMountNameOf(MountPath));
		return mount != nullptr
			&& std::find(Context.OwnMounts.begin(), Context.OwnMounts.end(), mount->Id) != Context.OwnMounts.end();
	}

	[[nodiscard]] FStringView EngineSwitch () const noexcept
	{
		return Context.bEngine ? FStringView(" --engine") : FStringView();
	}

	// Recorded in the ledger, or in a dry run by an earlier step that would record it (SMigrateContext::DryRunRecorded).
	[[nodiscard]] bool IsRecorded (const SMigrationsFile& File, FStringView Name) const
	{
		const auto same = [&] (FStringView Other) { return Other.Equals<ESearchCase::IgnoreCaseAscii>(Name); };
		return std::any_of(
			File.Applied.begin(), File.Applied.end(), [&] (const FString& Applied) { return same(Applied.View()); })
			|| (Context.bDryRun
				&& std::any_of(
					Context.DryRunRecorded.begin(), Context.DryRunRecorded.end(),
					[&] (FStringLiteral Recorded) { return same(Recorded); }));
	}

	// False, with Out.Error, while the root's legacy materials are not migrated (decision 39: legacy first).
	bool CheckRoot ()
	{
		SDiagnostic error;
		if (!ReadMigrations(Context.Root, Ledger, &error))
		{
			Out.Error = FString::Format("migrate {}: {} cannot be read: {}", Step, MigrationsFile, error.Message);
			return false;
		}
		FString missing;
		for (const FStringLiteral required : RequiredSteps)
		{
			if (!IsRecorded(Ledger, required))
			{
				missing += missing.IsEmpty() ? "" : " and ";
				missing += required;
			}
		}
		if (!missing.IsEmpty())
		{
			Out.Error = FString::Format(
				"migrate {}: {} does not record {}: run FRT.bat assets migrate --all{} first (the legacy materials become "
				".frt documents before models take them as overrides); nothing in {} was written",
				Step, MigrationsFile, missing, EngineSwitch(), Context.RootMountPath);
			return false;
		}
		return true;
	}

	// ---- 2. The models, the `_mat<N>` documents beside them, and ownership ----

	// A frt.Material `.frt` document of the root's mounts (a record copied out), or nullopt.
	[[nodiscard]] std::optional<SAssetData> FindDocument (const SRecordId& Record) const
	{
		SAssetData data;
		if (!View().GetRecord(View().GetOwner(Record), data) || !IsDocumentPath(data.MountPath)
			|| !IsOwnMountPath(data.MountPath)
			|| (data.AssetType != EAssetTypeIndex::Material
				&& !View().IsOfType(data.Record, reflect::TTypeTraits<SMaterialData>::Name)))
		{
			return std::nullopt;
		}
		return data;
	}

	// The root's Model.Gltf records, in path order, each with the `<stem>_mat<N>.frt` documents beside it.
	void FindModels ()
	{
		std::vector<SAssetData> documents;
		View().ForEachFile([&] (uint32 Row)
		{
			SFileData file;
			if (!View().GetFile(Row, file) || file.Class != EFileClass::Asset || !file.Record.IsValid()
				|| !IsOwnMountPath(file.MountPath))
			{
				return;
			}
			if (View().GetImporterName(file.Record).Equals<ESearchCase::IgnoreCaseAscii>(FStringView(ModelImporter)))
			{
				SAssetData data;
				if (View().GetRecord(file.Record, data))
				{
					SModelEntry& model = Models.emplace_back();
					model.MountPath = data.MountPath;
					model.Guid = data.Id.Guid;
					model.Record = data.Record;
				}
			}
			else if (const std::optional<SAssetData> document = FindDocument(file.Record); document.has_value())
			{
				FStringView stem;
				uint32 index = 0u;
				if (ParseModelMaterialLeaf(GetMountPathLeaf(document->MountPath), stem, index))
				{
					documents.push_back(*document);
				}
			}
		});
		std::sort(Models.begin(), Models.end(), [] (const SModelEntry& A, const SModelEntry& B)
		{
			return LessPortableThenBytes(A.MountPath, B.MountPath);
		});
		std::sort(
			documents.begin(), documents.end(),
			[] (const SAssetData& A, const SAssetData& B) { return LessPortableThenBytes(A.MountPath, B.MountPath); });
		for (const SAssetData& document : documents)
		{
			FStringView stem;
			uint32 index = 0u;
			(void)ParseModelMaterialLeaf(GetMountPathLeaf(document.MountPath), stem, index);
			// The pre-M9a runtime named `<stem>_mat<N>` after the model file's stem, whether `<stem>.gltf` or `<stem>.glb`: a document
			// beside both is beside each.
			const FString prefix = FString::Format("{}/{}.", GetMountPathParent(document.MountPath), stem);
			uint32 added = ~0u;
			for (uint32 model = 0u; model < Models.size(); ++model)
			{
				const FStringView path = Models[model].MountPath.View();
				const FStringView extension = path.StartsWith<ESearchCase::IgnoreCase>(prefix.View())
					? path.RightChop(prefix.Len())
					: FStringView();
				if (extension.Equals<ESearchCase::IgnoreCaseAscii>(FStringView("gltf"))
					|| extension.Equals<ESearchCase::IgnoreCaseAscii>(FStringView("glb")))
				{
					added = added == ~0u ? AddDocument(document) : added;
					Models[model].Beside.push_back(added);
				}
			}
		}
	}

	// Documents' index of the document Data (added once).
	uint32 AddDocument (const SAssetData& Data)
	{
		for (uint32 i = 0u; i < Documents.size(); ++i)
		{
			if (Documents[i].Guid == Data.Id.Guid)
			{
				return i;
			}
		}
		SDocumentEntry& entry = Documents.emplace_back();
		entry.MountPath = Data.MountPath;
		entry.Guid = Data.Id.Guid;
		entry.Id = Data.Id64;
		entry.File = Context.Mounts->FromMountPath(Data.MountPath).value_or(std::filesystem::path());
		return static_cast<uint32>(Documents.size() - 1u);
	}

	/**
	 * Whether the document is the migrated override of the model at Models index Model, as a run of this step leaves it: both
	 * links in place, its `base:` naming one of the model's materials by label and the model meta's Remap entry for that
	 * label naming the document. Either alone is half a migration (an interrupted or hand-made edit): until both are there
	 * the model's material N is not the document, and only recordings can say what it must hold. Read from disk.
	 */
	[[nodiscard]] bool IsMigratedOverride (const SDocumentEntry& Document, uint32 Model)
	{
		const SModelEntry& model = LoadModel(Model);
		SDocumentRead read;
		if (!model.Refusal.IsEmpty() || !ReadDocumentForWrite(*Context.Mounts, Document.MountPath, read))
		{
			return false;
		}
		SArchiveRef base;
		const HDataNode node = read.Tree.GetRoot().FindChild(BaseKey);
		if (!node.IsValid() || !reflect::ReadAssetRefNode(node, base) || base.Id.Guid != model.Guid
			|| base.Sub.IsEmpty())
		{
			return false;
		}
		return std::any_of(model.Remap.begin(), model.Remap.end(), [&] (const std::pair<FString, SGuid>& Entry)
		{
			return Entry.first == base.Sub && Entry.second == Document.Guid;
		});
	}

	/**
	 * Decision 39's refusal without recordings: a `_mat<N>` document beside a model, not migrated yet (IsMigratedOverride
	 * of no model beside it), says nothing of who used it, and no v10 runtime asks for it any more. Once the root records
	 * the step, such a document is standalone by evidence (the run that recorded it saw no model use of it, decision 42),
	 * so a later run without recordings leaves it.
	 */
	bool CheckRecordings ()
	{
		if (!Context.MaterialUseFiles.empty() || IsRecorded(Ledger, Step))
		{
			return true;
		}
		std::vector<FString> waiting;
		std::set<uint32> seen;
		for (const SModelEntry& besideModel : Models)
		{
			for (const uint32 document : besideModel.Beside)
			{
				if (!seen.insert(document).second)
				{
					continue;
				}
				bool bMigrated = false;
				for (uint32 model = 0u; model < Models.size() && !bMigrated; ++model)
				{
					const std::vector<uint32>& beside = Models[model].Beside;
					bMigrated = std::find(beside.begin(), beside.end(), document) != beside.end()
						&& IsMigratedOverride(Documents[document], model);
				}
				if (!bMigrated)
				{
					waiting.push_back(Documents[document].MountPath);
				}
			}
		}
		if (waiting.empty())
		{
			return true;
		}
		std::sort(
			waiting.begin(), waiting.end(),
			[] (const FString& A, const FString& B) { return LessPortableThenBytes(A, B); });
		const FString remedy = FString(
			"record the uses with the engine this project ran on before M9a (M7 or M8: the recorder exists since M7, "
			"main's M6 has none), its unedited version-9 game module and -Assets:RecordMaterialUses=<file> (read-only is fine), then pass "
			"--material-uses=<file>; a project made from the Demo template whose BuildWorld loads Demo's models as Demo does may pass this "
			"engine's Core-Test/Assets/Golden/MaterialUses-Demo.txt instead");
		for (const FString& path : waiting)
		{
			RefuseWith(
				path,
				MakeProblem(
					*Context.Mounts, ESeverity::Error, 0u, path,
					FString::Format(
						"{} is named as a material of the model beside "
						"it, and only recorded uses say whether that model used it: {}",
						ToDisplayText(path), remedy)));
		}
		Out.Error = FString::Format(
			"migrate {}: {} document(s) of the <stem>_mat<N>.frt pattern lie beside glTF models and no --material-uses names "
			"a recording, while after M9a no runtime asks for them by name: {}; nothing in {} was written",
			Step, waiting.size(), remedy, Context.RootMountPath);
		return false;
	}

	// The model of the root whose record is at MountPath (its file's, or a former path's), or ~0u.
	[[nodiscard]] uint32 FindModel (FStringView MountPath) const
	{
		const std::optional<SRecordId> record = View().FindByPath(MountPath);
		if (!record.has_value())
		{
			return ~0u;
		}
		const SRecordId owner = View().GetOwner(*record);
		for (uint32 i = 0u; i < Models.size(); ++i)
		{
			if (Models[i].Record == owner)
			{
				return i;
			}
		}
		return ~0u;
	}

	/**
	 * The record a recorded use names: its GUID's, else for a lost GUID (`-`, or one no record holds now) its requested
	 * path's, or its `.frt` spelling's (REF006's rule: `migrate documents` renamed X_mat1.frtmat.yml to X_mat1.frt). nullopt:
	 * none, a lost call site. The caller keeps only a frt.Material document of the root's mounts (FindDocument).
	 */
	[[nodiscard]] std::optional<SRecordId> FindUsedRecord (const SMaterialUse& Use) const
	{
		if (Use.Guid.IsValid())
		{
			if (const std::optional<SRecordId> record = View().Find(SAssetId { Use.Guid, 0u }); record.has_value())
			{
				return record;
			}
		}
		for (const std::optional<FString>& path :
			{ std::optional<FString>(Use.MaterialPath), GetDocumentSpelling(Use.MaterialPath) })
		{
			if (path.has_value())
			{
				if (const std::optional<SRecordId> record = View().FindByPath(*path); record.has_value())
				{
					return record;
				}
			}
		}
		return std::nullopt;
	}

	/**
	 * Ownership (decision 39), from the recordings alone: each use counts for the document it names; a document migrates
	 * when every use of it is a model call of one model and one index, is left when every use is standalone, and is refused
	 * when its uses mix. A model call that names no document now is a lost call site, checked once its model's material is
	 * built (CheckLostCallSites).
	 */
	void Own ()
	{
		std::map<SGuid, uint32> documentOf;
		for (const std::unique_ptr<SMaterialUse>& use : Uses)
		{
			const std::optional<SRecordId> record = FindUsedRecord(*use);
			if (!record.has_value())
			{
				if (!use->IsStandalone())
				{
					const uint32 model = FindModel(use->ModelPath);
					if (model != ~0u)
					{
						LostCallSites.push_back({ use.get(), model });
					}
				}
				continue;
			}
			const std::optional<SAssetData> document = FindDocument(*record);
			if (!document.has_value())
			{
				continue;   // a use of another root's material, or of a record that is no material document: not this root's to migrate
			}
			Documents[AddDocument(*document)].Uses.push_back(use.get());
		}
		for (uint32 index = 0u; index < Documents.size(); ++index)
		{
			SDocumentEntry& document = Documents[index];
			if (document.Uses.empty())
			{
				continue;
			}
			const SMaterialUse& first = *document.Uses.front();
			const bool bStandalone = std::all_of(
				document.Uses.begin(), document.Uses.end(),
				[] (const SMaterialUse* Use) { return Use->IsStandalone(); });
			const bool bOneSite = !first.IsStandalone()
				&& std::all_of(document.Uses.begin(), document.Uses.end(), [&] (const SMaterialUse* Use)
			{
				return !Use->IsStandalone() && Use->ModelPath == first.ModelPath
					&& Use->AssimpIndex == first.AssimpIndex;
			});
			if (bStandalone)
			{
				Standalone.push_back(index);
				continue;
			}
			if (!bOneSite)
			{
				FString callers;
				std::set<FString> seen;
				for (const SMaterialUse* use : document.Uses)
				{
					if (seen.insert(DescribeCaller(*use)).second)
					{
						callers += callers.IsEmpty() ? "" : ", ";
						callers += DescribeCaller(*use);
					}
				}
				Refuse(
					document,
					FString::Format(
						"{} is used by more than one call site ({}): one document cannot be one model material's override "
						"and keep its other uses' values; split it by hand (a copy per use), then run migrate {} again",
						ToDisplayText(document.MountPath), callers, Step));
				++Mixed;
				continue;
			}
			document.Model = FindModel(first.ModelPath);
			document.Index = first.AssimpIndex;
			if (document.Model == ~0u)
			{
				Refuse(
					document,
					FString::Format(
						"{} was used by {}, which is no glTF model of {} now: settle it by hand",
						ToDisplayText(document.MountPath), DescribeCaller(first), Context.RootMountPath));
				continue;
			}
			Owned.push_back(index);
		}
	}

	// ---- 3. The plan per owned document ----

	// The model read once: its labels (GltfLabels over its JSON) and its meta. A model that cannot be read refuses its
	// documents (Refusal).
	SModelEntry& LoadModel (uint32 Index)
	{
		SModelEntry& model = Models[Index];
		if (model.bLoaded)
		{
			return model;
		}
		model.bLoaded = true;
		const std::optional<std::filesystem::path> file = Context.Mounts->FromMountPath(model.MountPath);
		std::optional<std::vector<uint8>> json;
		FString error;
		if (file.has_value() && GetMountPathLeaf(model.MountPath).EndsWith<ESearchCase::IgnoreCaseAscii>(".glb"))
		{
			json = ReadGlbJsonChunk(*file, &error);
		}
		else if (file.has_value())
		{
			if (const std::optional<FString> bytes = ReadStableBytes(*file); bytes.has_value())
			{
				json.emplace(bytes->View().AsBytes().begin(), bytes->View().AsBytes().end());
			}
		}
		const TGltfDataPtr data = json.has_value() ? ParseGltfJson(*json, &error) : TGltfDataPtr();
		if (!data)
		{
			model.Refusal = FString::Format(
				"its glTF {} does not read ({}), so its materials have no labels", ToDisplayText(model.MountPath),
				error.IsEmpty() ? FStringView("gone or changing while read") : error.View());
			return model;
		}
		const std::vector<uint32> order = GltfAssimpMaterialOrder(*data);
		for (uint32 n = 0u; n <= order.size(); ++n)
		{
			model.Labels.push_back(GltfMaterialLabelOfAssimpIndex(*data, order, n));
		}

		const std::optional<SStoredFile> stored = FindStoredFile(View(), model.MountPath);
		if (!stored.has_value() || stored->MetaState != EMetaState::Paired)
		{
			model.Refusal = FString::Format(
				"{} has no meta, so its SubAssets.Remap has nowhere to go: run FRT.bat assets migrate metas{} (or "
				"FRT.bat assets new-meta {}) first",
				ToDisplayText(model.MountPath), EngineSwitch(), ToDisplayText(model.MountPath));
			return model;
		}
		model.MetaPath = GetMetaPath(model.MountPath);
		if (const std::optional<uint32> row = View().FindMetaOfSource(model.MountPath); row.has_value())
		{
			SFileData metaFile;
			if (View().GetFile(*row, metaFile))
			{
				model.MetaPath = FString(metaFile.MountPath);
			}
		}
		const std::optional<std::filesystem::path> metaFile = Context.Mounts->FromMountPath(model.MetaPath);
		std::optional<FString> bytes = metaFile.has_value() ? ReadStableBytes(*metaFile) : std::nullopt;
		SMetaParseResult parsed;
		if (bytes.has_value())
		{
			ParseMeta(*bytes, parsed);
		}
		if (!bytes.has_value() || parsed.State != EMetaParseState::Ok || parsed.bNewerFormat)
		{
			model.Refusal = FString::Format(
				"{}'s meta {}: its SubAssets.Remap cannot be written", ToDisplayText(model.MountPath),
				!bytes.has_value() ? FStringView("cannot be read")
					: parsed.bNewerFormat ? FStringView("is a newer engine's")
					: FStringView("is broken (META004)"));
			return model;
		}
		model.MetaHash = hash::HashContent(bytes->View().AsBytes());
		model.bHasComments = HasLegacyMaterialComments(*bytes);
		model.MetaBytes = std::move(*bytes);
		model.Meta = std::move(parsed.Meta);
		const HDataNode subAssets = model.Meta.SubAssets.GetRoot();
		const HDataNode remap = subAssets.IsMap() ? subAssets.FindChild(RemapKey) : HDataNode();
		if (remap.IsValid() && !remap.IsMap() && !remap.IsNull())
		{
			model.Refusal = FString::Format(
				"{}'s meta holds a SubAssets.Remap that is no map: settle it by hand", ToDisplayText(model.MountPath));
			return model;
		}
		if (remap.IsMap())
		{
			for (const reflect::SDataChild& entry : remap.GetChildren())
			{
				SArchiveRef target;
				model.Remap.emplace_back(
					FString(entry.Key), reflect::ReadAssetRefNode(entry.Value, target) ? target.Id.Guid : SGuid());
			}
		}
		return model;
	}

	/**
	 * Each owned document: its label, its bytes, its `base:` and its model's Remap entry decide whether it is migrated, to
	 * plan (its tree written once the builds below have decided the override) or refused. A document whose `base:` already
	 * names its label and whose Remap entry already names it is skipped: nothing to compare, nothing to write.
	 */
	void Plan ()
	{
		std::sort(
			Owned.begin(), Owned.end(),
			[&] (uint32 A, uint32 B) { return LessPortableThenBytes(Documents[A].MountPath, Documents[B].MountPath); });
		std::map<std::pair<uint32, FString>, std::vector<uint32>> claims;   // (model, label) -> the documents that claim it
		for (const uint32 index : Owned)
		{
			SDocumentEntry& document = Documents[index];
			SModelEntry& model = LoadModel(document.Model);
			if (!model.Refusal.IsEmpty())
			{
				Refuse(
					document,
					FString::Format(
						"{} is the override of {}'s material {}, and {}", ToDisplayText(document.MountPath),
						ToDisplayText(model.MountPath), document.Index, model.Refusal));
				continue;
			}
			// The document's GUID goes into the model's Remap, so it must be the one its meta holds: without a paired meta the
			// registry's GUID is provisional, and the meta's creation or repair would replace it, leaving the Remap naming nothing.
			if (const std::optional<SStoredFile> stored = FindStoredFile(View(), document.MountPath);
				!stored.has_value() || stored->MetaState != EMetaState::Paired)
			{
				Refuse(
					document,
					FString::Format(
						"{} has no meta, or one that does not read, so its GUID is provisional and the model's SubAssets.Remap "
						"would name a GUID the meta's repair replaces: run FRT.bat assets migrate metas{} (or repair its meta), then run migrate {} again",
						ToDisplayText(document.MountPath), EngineSwitch(), Step));
				continue;
			}
			if (document.Index >= model.Labels.size() || model.Labels[document.Index].IsEmpty())
			{
				Refuse(
					document,
					FString::Format(
						"{} was used as {}'s material {}, which has no label: {} (GltfLabels give an undeclared, "
						"colliding glTF material none, and Translate refuses its model): rename the glTF's material, or settle the document by hand",
						ToDisplayText(document.MountPath), ToDisplayText(model.MountPath), document.Index,
						document.Index >= model.Labels.size()
							? FString::Format(
								"the glTF has {} material(s) with Assimp's appended default", model.Labels.size())
							: FString("it is undeclared")));
				continue;
			}
			document.Label = model.Labels[document.Index];
			claims[{ document.Model, document.Label }].push_back(index);

			SDiagnostic problem;
			if (!ReadDocumentForWrite(*Context.Mounts, document.MountPath, document.Read, &problem))
			{
				problem.Severity = ESeverity::Error;
				problem.Message += ": it cannot be migrated";
				Refuse(document, std::move(problem));
				continue;
			}
			if (document.Read.Type != GetMaterialType())
			{
				Refuse(
					document,
					FString::Format(
						"{} is no {} document its importer routes (its $type): settle it by hand",
						ToDisplayText(document.MountPath), reflect::TTypeTraits<SMaterialData>::Name));
				continue;
			}
			if (IsNewerDocument(document.Read.Type, document.Read.Tree.GetRoot()))
			{
				Refuse(
					document,
					MakeProblem(
						*Context.Mounts, ESeverity::Error, Type005, document.MountPath,
						FString::Format(
							"{} was written by a newer build (TYPE005): it cannot be migrated here",
							ToDisplayText(document.MountPath))));
				continue;
			}

			const HDataNode base = document.Read.Tree.GetRoot().FindChild(BaseKey);
			if (base.IsValid() && !base.IsNull())
			{
				SArchiveRef reference;
				if (!reflect::ReadAssetRefNode(base, reference) || reference.Id.Guid != model.Guid
					|| reference.Id.SubId != MakeSubId(document.Label))
				{
					Refuse(
						document,
						FString::Format(
							"{} holds a base: of its own, which would be replaced by {}#{}: settle it by hand",
							ToDisplayText(document.MountPath), ToDisplayText(model.MountPath), document.Label));
					continue;
				}
				// By label only: a native id (`sub: $<hex>`) names the same material, but the Material builder refuses that spelling
				// (BUILD001, S1-31), so such a document is planned again and its base: written by label.
				document.bDocumentDone = !reference.Sub.IsEmpty();
			}
			bool bConflict = false;
			for (const auto& [label, target] : model.Remap)
			{
				if (label == document.Label)
				{
					document.bRemapDone = target == document.Guid;
					bConflict = bConflict || target != document.Guid;
				}
				else if (target == document.Guid)
				{
					bConflict = true;
				}
			}
			if (bConflict)
			{
				Refuse(
					document,
					FString::Format(
						"{}'s SubAssets.Remap names another document for {}, or {} for another label: settle the two by hand",
						ToDisplayText(model.MountPath), document.Label, ToDisplayText(document.MountPath)));
				continue;
			}
			if (document.bDocumentDone && document.bRemapDone)
			{
				++AlreadyMigrated;
				continue;
			}
			Planned.push_back(index);
		}
		// Two documents for one material of one model: neither can be its override.
		for (const auto& [claim, documents] : claims)
		{
			if (documents.size() < 2u)
			{
				continue;
			}
			for (const uint32 index : documents)
			{
				Refuse(
					Documents[index],
					FString::Format(
						"{} and {} other document(s) were each used as {}'s {}: settle them by hand",
						ToDisplayText(Documents[index].MountPath), documents.size() - 1u,
						ToDisplayText(Models[claim.first].MountPath), claim.second));
			}
		}
		std::erase_if(Planned, [&] (uint32 Index) { return Documents[Index].bRefused; });
	}

	// ---- 4. The builds and the comparison ----

	bool OpenBuilds ()
	{
		if (Builds)
		{
			return true;
		}
		Builds = std::make_unique<CStepBuilds>();
		FString error;
		if (!Builds->Open(Context, error))
		{
			Out.Error = FString::Format(
				"migrate {}: its build service cannot be made: {}; nothing in {} was written", Step, error,
				Context.RootMountPath);
			return false;
		}
		return true;
	}

	// The model's imported material at Assimp index Index, built (once) and decoded; nullopt, with Why, when it does not build:
	// "<model>#<label> does not build (<why>)", the why never empty.
	const std::optional<SBuiltMaterial>& GetImported (uint32 Model, uint32 Index, FString& Why)
	{
		SModelEntry& model = Models[Model];
		auto [found, bAdded] = model.Imported.try_emplace(Index);
		SImportedMaterial& imported = found->second;
		if (bAdded)
		{
			imported.Id = MakeAssetId64(SAssetId { model.Guid, MakeSubId(model.Labels[Index]) });
			imported.Failure = BuildStored(imported.Id, model.Guid, imported.Built);
		}
		if (!imported.Built.has_value())
		{
			Why = FString::Format(
				"{}#{} does not build ({})", ToDisplayText(model.MountPath), model.Labels[Index], imported.Failure);
		}
		return imported.Built;
	}

	/**
	 * Id built as a stored step (EnsureNow) and its Header read back and decoded into OutBuilt. Empty when it was; otherwise why
	 * not, on one line: the build's failure (GetFailure), a build that did not finish, or a Header that does not read or
	 * decode. A published Header that does not read back is decision 36's miss, as a load reports it: ReportReadFailure has
	 * the build service rebuild it (its repair trusts neither the entry nor the DDC files it named), and it is read once more.
	 */
	FString BuildStored (SAssetId64 Id, const SGuid& Self, std::optional<SBuiltMaterial>& OutBuilt)
	{
		FString unreadable;
		for (uint32 attempt = 0u; attempt < 2u; ++attempt)
		{
			if (attempt > 0u)
			{
				(void)Builds->Service->ReportReadFailure(Id);   // the rebuild, waited for below
			}
			const EEnsureResult result =
				Builds->Service->EnsureNow(Id, EBuildPriority::Escalated, EBuildCheck::None, BuildTimeoutSeconds);
			if (result == EEnsureResult::Building)
			{
				return FString::Format("its build did not finish within {} s", BuildTimeoutSeconds);
			}
			// A failed build answers Failed, or Ready while it keeps an earlier output in service (decision 54): that output is
			// not what the sources build now, so either way the failure is the answer.
			FString failure;
			if (Builds->Service->GetFailure(Id, failure) || result == EEnsureResult::Failed)
			{
				return OneLine(failure).IsEmpty()
					? FString("its build failed, and the build service names no reason")
					: OneLine(failure);
			}
			if (const std::optional<std::vector<uint8>> header = Builds->ReadHeader(Id, &unreadable);
				header.has_value())
			{
				OutBuilt = DecodeBuiltMaterial(*header, Self);
				return OutBuilt.has_value() ? FString() : FString("its built Header does not decode as a material");
			}
		}
		return FString::Format("its built Header is not readable from the DDC, rebuilt or not: {}", unreadable);
	}

	// What a document's transient build builds: its planned bytes, or for one whose base: is in place, its bytes as they are.
	[[nodiscard]] static std::shared_ptr<const DocumentSnapshot_D> TakeBuiltSnapshot (const SDocumentEntry& Document)
	{
		return DocumentSnapshot_D::FromTree(Document.bDocumentDone ? Document.Read.Tree : Document.NewTree);
	}

	// The transient builds requested so far, waited for; false, with Out.Error, when they did not finish in time.
	bool PumpBuilds ()
	{
		if (Builds->Service->PumpUntil([this] { return Builds->Service->IsIdle(); }, BuildTimeoutSeconds))
		{
			return true;
		}
		Out.Error = FString::Format(
			"migrate {}: the planned documents' builds did not finish within {} s; nothing in {} was written", Step,
			BuildTimeoutSeconds, Context.RootMountPath);
		return false;
	}

	/**
	 * Why a document's transient build gave no material, on one line (Unreadable: what ReadHeader said, or that its Header
	 * does not decode). A Header that is there but does not decode is the reason itself. Otherwise its base first - the model
	 * material it names, built as the step builds one: when that does not build, its failure is the cause, which a transient
	 * build that failed on it may not carry (the scheduler fails it for "its input failed", and a base step the scheduler
	 * failed in turn records no failure of its own) - then the transient build's own failure, where the build service answers
	 * GetFailure for one; else its base builds, so its own bytes failed, which the transient build's [assets] warning says.
	 */
	FString DescribeTransientFailure (const SDocumentEntry& Document, FStringView Unreadable)
	{
		if (Builds->ReadHeader(Document.Id).has_value())
		{
			return FString(Unreadable);
		}
		FString why;
		if (!GetImported(Document.Model, Document.Index, why).has_value())
		{
			return why;
		}
		FString failure;
		if (Builds->Service->GetFailure(Document.Id, failure) && !OneLine(failure).IsEmpty())
		{
			return OneLine(failure);
		}
		return FString::Format(
			"{}; its base {}#{} builds, so its own bytes failed: the transient build's [assets] warning says why",
			Unreadable, ToDisplayText(Models[Document.Model].MountPath), Models[Document.Model].Labels[Document.Index]);
	}

	// The file a use's default strings are relative to: its requested path's (decision 10 of M7: the default's relative
	// strings anchored against the requested path's folder), else Fallback.
	[[nodiscard]] std::filesystem::path GetDefaultsFile (
		const SMaterialUse& Use,
		const std::filesystem::path& Fallback) const
	{
		return Context.Mounts->FromMountPath(Use.MaterialPath).value_or(Fallback);
	}

	// A use's recorded default as the migrations' record (MakeRecordedDefault), with the forced-mismatch seam applied.
	[[nodiscard]] SMaterialFields GetRecordedDefault (const SMaterialUse& Use, FStringView DocumentPath) const
	{
		SMaterialFields fields = graphics::MakeRecordedDefault(Use);
		if (!MetallicSeamPath.IsEmpty() && MetallicSeamPath.View() == DocumentPath)
		{
			fields.Metallic = MetallicSeamValue;
		}
		return fields;
	}

	/**
	 * A texture's mount path as a reference: its record's GUID (paired meta) and the registry's spelling; nullopt for none.
	 * With Space (a texture slot's), the reference claims what the pre-M9a runtime claimed for a default string in that slot
	 * (GpuScene's ResolveDefault, M8 decision 26): the texture's `variant:<Space>` sub-asset when it has one, else the main
	 * asset. So a recorded override written as albedo.texture claims the same texture bytes as before, and its slot's space
	 * (MIG002's colour-space pattern), even where the file's main asset is built in another space.
	 */
	[[nodiscard]] std::optional<SArchiveRef> FindTextureReference (
		FStringView MountPath,
		std::optional<ETextureColorSpace> Space = std::nullopt) const
	{
		const std::optional<SRecordId> record = View().FindByPath(MountPath);
		SAssetData data;
		if (!record.has_value() || !View().GetRecord(View().GetOwner(*record), data)
			|| data.AssetType != EAssetTypeIndex::Texture)
		{
			return std::nullopt;
		}
		const std::optional<SStoredFile> stored = FindStoredFile(View(), data.MountPath);
		if (!stored.has_value() || stored->MetaState != EMetaState::Paired || !data.Id.Guid.IsValid())
		{
			return std::nullopt;
		}
		if (Space.has_value())
		{
			const FStringView label = TextureVariantLabel(*Space);
			const std::optional<SRecordId> variant = View().FindByPath(FString::Format("{}#{}", data.MountPath, label));
			if (variant.has_value() && variant->IsSubEntry() && View().GetOwner(*variant) == View().GetOwner(*record))
			{
				return SArchiveRef::MakeSub(data.Id.Guid, label, data.MountPath);
			}
		}
		return SArchiveRef::MakeAsset(data.Id.Guid, data.MountPath);
	}

	// The space the GPU scene claims a texture leaf's texture in (MaterialTextureSlots); nullopt for occlusion, which has no
	// slot and so claims the main asset.
	[[nodiscard]] static std::optional<ETextureColorSpace> GetSlotSpace (EMaterialLeaf Leaf) noexcept
	{
		for (const SMaterialTextureSlot& slot : MaterialTextureSlots)
		{
			if (slot.Leaf == Leaf)
			{
				return slot.Space;
			}
		}
		return std::nullopt;
	}

	[[nodiscard]] SArchiveRef MakeMaterialReference (const SDocumentEntry& Document) const
	{
		const SModelEntry& model = Models[Document.Model];
		return SArchiveRef::MakeSub(model.Guid, Document.Label, model.MountPath);
	}

	[[nodiscard]] static SArchiveRef MakeFileReference (const SDocumentEntry& Document)
	{
		return SArchiveRef::MakeAsset(Document.Guid, Document.MountPath);
	}

	/**
	 * Document's planned tree: its own, plus `base:` naming its model's label and, when the document decides no base-colour
	 * texture and its base has none, `albedo.texture` naming the texture the recorded defaults' override names (the first
	 * call site's with one; a call site whose override differs then compares different). Emitted through EmitDocument,
	 * read back as NewTree: what the transient build and the write take. False, the document refused, when it cannot be.
	 */
	bool PlanDocument (SDocumentEntry& Document)
	{
		const SModelEntry& model = Models[Document.Model];
		const uint64 ownMask = graphics::ComputeMaterialPresentMask(Document.Read.Tree.GetRoot());
		if ((ownMask & graphics::GetMaterialLeafBit(EMaterialLeaf::AlbedoTexture)) == 0u)
		{
			FString why;
			const std::optional<SBuiltMaterial>& imported = GetImported(Document.Model, Document.Index, why);
			if (!imported.has_value())
			{
				Refuse(
					Document,
					FString::Format(
						"{} is the override of {}: {}", ToDisplayText(Document.MountPath), model.Labels[Document.Index],
						why));
				return false;
			}
			const bool bBaseTexture =
				(imported->Mask & graphics::GetMaterialLeafBit(EMaterialLeaf::AlbedoTexture)) != 0u
				&& imported->Data.Albedo.Texture.Id.IsValid();
			for (const SMaterialUse* use : Document.Uses)
			{
				if (bBaseTexture)
				{
					break;
				}
				SMaterialFields recorded = GetRecordedDefault(*use, Document.MountPath);
				Comparer.CompareTextures(recorded, GetDefaultsFile(*use, Document.File));
				if (recorded.BaseColorTexturePath.IsEmpty())
				{
					continue;
				}
				Document.Override =
					FindTextureReference(recorded.BaseColorTexturePath, GetSlotSpace(EMaterialLeaf::AlbedoTexture));
				if (!Document.Override.has_value())
				{
					Refuse(
						Document,
						FString::Format(
							"{}: the default recorded for {} names the base colour texture {}, which is no texture with a meta "
							"here, so the override cannot be written as albedo.texture: settle it by hand",
							ToDisplayText(Document.MountPath), DescribeCaller(*use),
							ToDisplayText(recorded.BaseColorTexturePath)));
					return false;
				}
				break;
			}
		}

		CDataTreeEdit edit(Document.Read.Tree);
		const uint32 root = edit.GetRoot();
		FString error;
		if (!ExtractMaterial(
			MakeMaterialReference(Document), Document.Label, MakeFileReference(Document), &edit, nullptr, error))
		{
			Refuse(
				Document,
				FString::Format("{}: its base: cannot be written ({})", ToDisplayText(Document.MountPath), error));
			return false;
		}
		if (Document.Override.has_value())
		{
			uint32 albedo = edit.FindChild(root, "albedo");
			if (!edit.IsValid(albedo) || edit.GetKind(albedo) != reflect::EDataNodeKind::Map)
			{
				albedo = edit.SetMap(root, "albedo");
			}
			CDataTree textureTree;
			if (!MakeReferenceTree(*Document.Override, textureTree, error)
				|| edit.SetSubtree(albedo, "texture", textureTree.GetRoot()) == CDataTreeEdit::InvalidNode)
			{
				Refuse(
					Document,
					FString::Format(
						"{}: its albedo.texture cannot be written ({})", ToDisplayText(Document.MountPath), error));
				return false;
			}
		}
		CDataTree planned;
		SDiagnostic emitError;
		if (!edit.Finish(planned, &emitError)
			|| !reflect::EmitDocument(planned, GetMaterialType(), Document.NewText, &emitError)
			|| !reflect::ParseYaml(Document.NewText, Document.NewTree, &emitError))
		{
			Refuse(
				Document,
				FString::Format(
					"{} cannot be written canonically: {}", ToDisplayText(Document.MountPath), emitError.Message));
			return false;
		}
		if (const SAssetOpStep step = MakeWrite(Document.MountPath, Document.NewText, Document.Read.Hash);
			!FitsOpJournalFrame(step))
		{
			Refuse(Document, DescribeTooLarge(Document.MountPath, step) + ": settle it by hand");
			return false;
		}
		// The canonical writer cannot keep a comment, so this document is never written: its planned bytes are built and
		// compared like any, and printed for a person to merge once they compare equal (PrintCommentedPlans; decision 39).
		Document.bHoldsComments = HasLegacyMaterialComments(Document.Read.Bytes);
		return true;
	}

	// Each compared document that holds comments: its planned bytes printed for a merge by hand, and the document refused.
	// After the merge, the next run finds its base: and builds and compares it as it is before writing its Remap entry.
	void PrintCommentedPlans (std::span<const uint32> Compared)
	{
		for (const uint32 index : Compared)
		{
			SDocumentEntry& document = Documents[index];
			if (!document.bHoldsComments || document.bRefused)
			{
				continue;
			}
			Print(FString::Format(
				"  planned  {} (it holds comments, which the canonical writer drops: merge these bytes by hand, then run migrate {} "
				"again):",
				ToDisplayText(document.MountPath), Step));
			for (const FStringView line : document.NewText.View().Lines())
			{
				Print(FString::Format("    {}", line));
			}
			Refuse(
				document,
				FString::Format(
					"{} holds comments, which the canonical writer cannot keep: merge the planned bytes printed above by hand",
					ToDisplayText(document.MountPath)));
		}
	}

	// Tree without its root's `base:`: the document's own keys, which the pre-M9a runtime read over each caller's default
	// (old(N) has no base to follow). False when the tree cannot be copied.
	[[nodiscard]] static bool WithoutBase (const CDataTree& Tree, CDataTree& Out)
	{
		CDataTreeEdit edit(Tree);
		(void)edit.Remove(edit.GetRoot(), BaseKey);
		return edit.Finish(Out);
	}

	/**
	 * A recorded model call site that names no document now (GUID `-`): the pre-M9a runtime gave it its default, which held
	 * the texture override; v10 gives it the imported material. Where the two differ the override would vanish with no
	 * document to hold it, so the call site is refused by name (decision 39), naming the empty document to create.
	 */
	bool CheckLostCallSites ()
	{
		for (const SLostCallSite& site : LostCallSites)
		{
			SModelEntry& model = LoadModel(site.Model);
			const SMaterialUse& use = *site.Use;
			const FString wanted = GetDocumentSpelling(use.MaterialPath).value_or(FString(use.MaterialPath));
			if (!model.Refusal.IsEmpty())
			{
				// A model this step cannot settle (no meta, a broken or newer one, a glTF that does not read): the call site
				// cannot be compared, and a v10 runtime may still load the model once that is repaired, so it is refused (the
				// step stays unrecorded) rather than passed over.
				RefuseWith(
					wanted,
					MakeProblem(
						*Context.Mounts, ESeverity::Error, 0u, wanted,
						FString::Format(
							"{} asks for {}, which is no file, "
							"and its model's material cannot be compared with its recorded default: {}",
							DescribeCaller(use), ToDisplayText(wanted), model.Refusal)));
				continue;
			}
			if (use.AssimpIndex >= model.Labels.size() || model.Labels[use.AssimpIndex].IsEmpty())
			{
				continue;   // no imported material to compare with: no v10 load of this call site either (its model fails Translate)
			}
			if (!OpenBuilds())
			{
				return false;
			}
			FString why;
			const std::optional<SBuiltMaterial>& imported = GetImported(site.Model, use.AssimpIndex, why);
			if (!imported.has_value())
			{
				RefuseWith(
					wanted,
					MakeProblem(
						*Context.Mounts, ESeverity::Error, 0u, wanted,
						FString::Format(
							"{} asks for {}, which is no file, and "
							"its model's material cannot be compared: {}",
							DescribeCaller(use), ToDisplayText(wanted), why)));
				continue;
			}
			// The call received its default as a material with nothing decided (the library's transient), so the recorded
			// default goes through the migrations' apply with an empty mask: that derives what the recording leaves out (the
			// base colour flag of a default naming a texture) and writes its strings as mount paths, as the import's read does.
			const std::filesystem::path file = GetDefaultsFile(use, std::filesystem::path());
			SMaterialFields recorded;
			Comparer.ReadMaterialData(SMaterialData(), 0u, file, GetRecordedDefault(use, wanted), recorded);
			SMaterialFields importFields;
			Comparer.ReadMaterialData(imported->Data, imported->Mask, file, SMaterialFields(), importFields);
			const std::optional<FString> difference = graphics::DiffMaterialFields(recorded, importFields);
			if (!difference.has_value())
			{
				continue;   // the default it was given is the imported material: v10 gives it the same
			}
			const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(GetMaterialType());
			RefuseWith(
				wanted,
				MakeProblem(
					*Context.Mounts, ESeverity::Error, 0u, wanted,
					FString::Format(
						"{} asked for {}, which is no file, "
						"and its recorded default (default {:016x}) differs from {}'s material {} ({}: {}), so v10 would drop what its caller set: create "
						"{}, a material document with no field set (a file holding only `$type: {}` and `$version: {}`, given a meta by FRT.bat assets "
						"new-meta {}), then run migrate {} again: the next run owns it and writes the override",
						DescribeCaller(use), ToDisplayText(use.MaterialPath), use.DefaultHash,
						ToDisplayText(model.MountPath), model.Labels[use.AssimpIndex], ToDisplayText(wanted),
						*difference, ToDisplayText(wanted), reflect::TTypeTraits<SMaterialData>::Name,
						info != nullptr ? info->Version : 1u, ToDisplayText(wanted), Step)));
		}
		return true;
	}

	// Field of Fields as the document form writes it (decision 39: `<key path>: <old value>` written into the document
	// makes the next run take it). A texture is the reference its slot claims (FindTextureReference with the slot's space),
	// in the canonical writer's text, so a printed value pastes as it is.
	[[nodiscard]] FString FormatField (uint32 Field, const SMaterialFields& Fields) const
	{
		const auto texture = [&] (const FString& MountPath)
		{
			if (MountPath.IsEmpty())
			{
				return FString("null");
			}
			const std::optional<SArchiveRef> reference =
				FindTextureReference(MountPath, GetSlotSpace(ComparedFields[Field].Leaf));
			FString text;
			return reference.has_value() && FormatReference(*reference, text)
				? text
				: FString::Format("'{}' (no texture with a meta)", MountPath);
		};
		const auto colour = [] (const SColor& Value)
		{
			return FString::Format(
				"[ {}, {}, {}, {} ]", FormatChannel(Value.R), FormatChannel(Value.G), FormatChannel(Value.B),
				FormatChannel(Value.A));
		};
		if (Field == FlagsField)
		{
			return FString::Format(
				"a base colour texture {}",
				Fields.Flags.HasFlag(graphics::EMaterialFlags::UseBaseColorTexture) ? "in use" : "not in use");
		}
		switch (ComparedFields[Field].Leaf)
		{
			case EMaterialLeaf::AlbedoColor: return colour(Fields.DiffuseAlbedo);
			case EMaterialLeaf::AlbedoTexture: return texture(Fields.BaseColorTexturePath);
			case EMaterialLeaf::Metallic: return FString::Format("{}", Fields.Metallic);
			case EMaterialLeaf::Roughness: return FString::Format("{}", Fields.Roughness);
			case EMaterialLeaf::EmissiveColor: return colour(Fields.Emissive);
			case EMaterialLeaf::EmissiveIntensity: return FString::Format("{}", Fields.EmissiveIntensity);
			case EMaterialLeaf::EmissiveTexture: return texture(Fields.EmissiveTexturePath);
			case EMaterialLeaf::MetallicRoughnessTexture: return texture(Fields.MetallicRoughnessTexturePath);
			case EMaterialLeaf::NormalTexture: return texture(Fields.NormalTexturePath);
			case EMaterialLeaf::NormalScale: return FString::Format("{}", Fields.NormalScale);
			case EMaterialLeaf::OcclusionTexture: return texture(Fields.OcclusionTexturePath);
			case EMaterialLeaf::OcclusionStrength: return FString::Format("{}", Fields.OcclusionStrength);
			case EMaterialLeaf::AlphaMode: return FString(enum_::ToString(Fields.AlphaMode));
			case EMaterialLeaf::AlphaCutoff: return FString::Format("{}", Fields.AlphaCutoff);
			case EMaterialLeaf::DoubleSided: return FString(Fields.bDoubleSided ? "true" : "false");
			case EMaterialLeaf::SpecularFactor: return FString::Format("{}", Fields.SpecularFactor);
			case EMaterialLeaf::SpecularIor: return FString::Format("{}", Fields.Ior);
			case EMaterialLeaf::SpecularTransmission: return FString::Format("{}", Fields.Transmission);
		}
		return FString();
	}

	/**
	 * Old against new for one call site: every field DiffMaterialFields finds, one at a time (each found field's old value
	 * copied into the new record before the next compare), each printed as decision 39's line. The count of differing fields.
	 */
	uint32 ReportDifferences (
		const SDocumentEntry& Document,
		const SMaterialUse& Use,
		const SMaterialFields& Old,
		SMaterialFields New)
	{
		uint32 differences = 0u;
		while (const std::optional<FString> difference = graphics::DiffMaterialFields(Old, New))
		{
			const std::optional<uint32> field = FindComparedField(*difference);
			const SModelEntry& model = Models[Document.Model];
			const FString head = FString::Format(
				"migrate {}: {} ({} {}, call site {}, default {:016x})", Step, Document.MountPath, model.MountPath,
				Document.Label, DescribeCaller(Use), Use.DefaultHash);
			if (!field.has_value())
			{
				Print(FString::Format("{}: {}", head, *difference));   // a field this table does not know: as DiffMaterialFields says it
				++differences;
				break;
			}
			const FStringView key = graphics::MaterialLeafPaths[static_cast<uint32>(ComparedFields[*field].Leaf)];
			const FString was = FormatField(*field, Old);
			const FString would = FormatField(*field, New);
			Print(FString::Format("{}: {} was {} and would be {}", head, key, was, would));
			PrintJson(json::CJsonObject()
				.AddString("kind", "difference")
				.AddString("step", Step)
				.AddString("path", Document.MountPath)
				.AddString("model", model.MountPath)
				.AddString("label", Document.Label)
				.AddString("callSite", DescribeCaller(Use))
				.AddString("default", FString::Format("{:016x}", Use.DefaultHash))
				.AddString("key", key)
				.AddString("was", was)
				.AddString("wouldBe", would));
			++differences;
			CopyComparedField(*field, Old, New);
		}
		return differences;
	}

	/**
	 * Step 4: the planned documents built through the build service and compared, per recorded call site, with what each
	 * call received before M9a. False when the root cannot go on: the service could not be made, or a comparison differs
	 * (Out.Error: nothing is written, every difference printed).
	 */
	bool Compare ()
	{
		if (!Uses.empty() || !Planned.empty())
		{
			PrintScope();
		}
		if (!CheckLostCallSites())
		{
			return false;
		}
		std::vector<uint32> building;
		uint64 repairs = 0u;   // the build service's repairs (Misses) before this pass's transient builds
		for (const uint32 index : Planned)
		{
			SDocumentEntry& document = Documents[index];
			if (!OpenBuilds())
			{
				return false;
			}
			if (building.empty())
			{
				repairs = Builds->Service->GetCounters().Misses;
			}
			if (document.bDocumentDone)
			{
				// Its base: names its label already (a person merged the printed plan of a document with comments, or one was
				// written without its Remap entry), so only the Remap entry is to write - and that entry makes the document
				// the model's material N. So it is built as it is and compared like a planned document; its bytes stay.
				Builds->Service->RunTransient(document.Id, TakeBuiltSnapshot(document), 1u);
				building.push_back(index);
				continue;
			}
			if (!PlanDocument(document) && !Out.Error.IsEmpty())
			{
				return false;
			}
			if (!document.bRefused)
			{
				Builds->Service->RunTransient(document.Id, TakeBuiltSnapshot(document), 1u);
				building.push_back(index);
			}
		}
		if (!building.empty() && !PumpBuilds())
		{
			return false;
		}
		// A transient build that failed on an upstream output its DDC could not read (a value a crash left zero-filled, a record
		// gone behind its manifest: M8 decision 2) armed that upstream's repair, which the build service gives the next build of
		// the edit (CommitTransient: the failed one does not run again) - here, the step's own. So, as the service runs a
		// requested step once more after a repair (CommitStore), the documents that published nothing build again while a pass
		// armed one, as many passes as the service allows a request (a base chain repairs one level per pass).
		for (uint32 pass = 1u;
			pass <= MaxRepairPasses && !building.empty() && Builds->Service->GetCounters().Misses != repairs; ++pass)
		{
			repairs = Builds->Service->GetCounters().Misses;
			bool bAgain = false;
			for (const uint32 index : building)
			{
				SDocumentEntry& document = Documents[index];
				if (!Builds->ReadHeader(document.Id).has_value())
				{
					Builds->Service->RunTransient(document.Id, TakeBuiltSnapshot(document), 1u + pass);
					bAgain = true;
				}
			}
			if (!bAgain)
			{
				break;
			}
			if (!PumpBuilds())
			{
				return false;
			}
		}
		uint32 differences = 0u;
		uint32 sites = 0u;
		for (const uint32 index : building)
		{
			SDocumentEntry& document = Documents[index];
			FString unreadable;
			if (const std::optional<std::vector<uint8>> header = Builds->ReadHeader(document.Id, &unreadable);
				header.has_value())
			{
				document.Built = DecodeBuiltMaterial(*header, document.Guid);
				if (!document.Built.has_value())
				{
					unreadable = "its built Header does not decode as a material";
				}
			}
			if (!document.Built.has_value())
			{
				Refuse(
					document,
					FString::Format(
						"{}: its planned document does not build ({}): settle it by hand",
						ToDisplayText(document.MountPath), DescribeTransientFailure(document, unreadable)));
				continue;
			}
			CDataTree own;
			if (!WithoutBase(document.Read.Tree, own))
			{
				Refuse(
					document,
					FString::Format(
						"{}: its own keys cannot be read apart from its base:, so the two reads cannot be compared: settle it "
						"by hand",
						ToDisplayText(document.MountPath)));
				continue;
			}
			uint32 documentDifferences = 0u;
			for (const SMaterialUse* use : document.Uses)
			{
				const std::filesystem::path file = GetDefaultsFile(*use, document.File);
				const SMaterialFields recorded = GetRecordedDefault(*use, document.MountPath);
				SMaterialFields before;
				SDiagnostic failure;
				if (!Comparer.ReadDocument(own.GetRoot(), document.MountPath, file, recorded, before, failure))
				{
					SDiagnostic problem = MakeProblem(
						*Context.Mounts, ESeverity::Error, 0u, document.MountPath,
						FString::Format(
							"{}: {} does not read the document as written ({}), so the two reads cannot be compared: settle it by hand",
							ToDisplayText(document.MountPath), reflect::TTypeTraits<SMaterialData>::Name,
							failure.Message));
					problem.FieldPath = failure.FieldPath;
					problem.Line = failure.Line;
					problem.Column = failure.Column;
					Refuse(document, std::move(problem));
					break;
				}
				SMaterialFields after;
				Comparer.ReadMaterialData(document.Built->Data, document.Built->Mask, file, recorded, after);
				const uint32 found = ReportDifferences(document, *use, before, after);
				documentDifferences += found;
				++sites;
				document.Compared += found == 0u ? 1u : 0u;
			}
			differences += documentDifferences;
		}
		if (differences > 0u)
		{
			Print(
				"  to keep an old value, write it into that document (<key path>: <old value>, as printed) and run again; to take the imported value, "
				"edit the model's material in its source");
			Out.Error = FString::Format(
				"{} field(s) of the planned documents compare different over the {} call site(s) compared (printed above); "
				"nothing in {} was written (to keep an old value, write it into that document as printed and run migrate {}{} again; to take the "
				"imported value, edit the model's material in its source)",
				differences, sites, Context.RootMountPath, Step, EngineSwitch());
			Out.Changed = 0u;
			return false;
		}
		PrintCommentedPlans(building);
		return true;
	}

	// ---- 5. The writes and the report ----

	// Each model's meta with the Remap entries this run adds (in Assimp index order), emitted through EmitMeta.
	bool PlanMetas ()
	{
		for (const uint32 index : Planned)
		{
			const SDocumentEntry& document = Documents[index];
			if (!document.bRefused && !document.bRemapDone)
			{
				Models[document.Model].NewEntries.push_back(index);
			}
		}
		for (SModelEntry& model : Models)
		{
			if (model.NewEntries.empty())
			{
				continue;
			}
			std::sort(
				model.NewEntries.begin(), model.NewEntries.end(),
				[&] (uint32 A, uint32 B) { return Documents[A].Index < Documents[B].Index; });
			CDataTreeEdit edit = EditSubAssets(model.Meta);
			FString error;
			for (const uint32 index : model.NewEntries)
			{
				const SDocumentEntry& document = Documents[index];
				if (!ExtractMaterial(
					MakeMaterialReference(document), document.Label, MakeFileReference(document), nullptr, &edit,
					error))
				{
					break;
				}
			}
			SAssetMeta meta = model.Meta;
			SDiagnostic emitError;
			if (!error.IsEmpty() || !edit.Finish(meta.SubAssets, &emitError)
				|| !EmitMeta(meta, model.NewMetaText, &emitError))
			{
				return AbortMeta(model, error.IsEmpty() ? emitError.Message : error);
			}
			if (model.bHasComments)
			{
				Print(FString::Format(
					"  planned  {} (it holds comments, which the canonical writer drops: merge these bytes by hand, then run migrate {} "
					"again):",
					ToDisplayText(model.MetaPath), Step));
				for (const FStringView line : model.NewMetaText.View().Lines())
				{
					Print(FString::Format("    {}", line));
				}
				return AbortMeta(
					model,
					FString(
						"it holds comments, which the canonical writer cannot keep: merge the planned bytes printed above by hand"));
			}
			if (const SAssetOpStep step = MakeWrite(model.MetaPath, model.NewMetaText, model.MetaHash);
				!FitsOpJournalFrame(step))
			{
				return AbortMeta(model, DescribeTooLarge(model.MetaPath, step));
			}
		}
		return true;
	}

	/**
	 * A model meta that cannot take its Remap entries: its documents are refused and its meta named, and the step goes on for
	 * the other models (a document is written only together with its Remap entry, so neither goes alone).
	 */
	bool AbortMeta (SModelEntry& Model, FString Why)
	{
		RefuseWith(
			Model.MetaPath,
			MakeProblem(
				*Context.Mounts, ESeverity::Error, 0u, Model.MetaPath,
				FString::Format(
					"{}: its SubAssets.Remap "
					"cannot be written ({}): settle it by hand",
					ToDisplayText(Model.MetaPath), Why)));
		for (const uint32 index : Model.NewEntries)
		{
			Documents[index].bRefused = true;
			Refuse(Documents[index].MountPath);
		}
		Model.NewEntries.clear();
		Model.NewMetaText.Clear();
		return true;
	}

	/**
	 * Step 5: one op of the root's writer, the documents then the metas, each with the bytes it read as its precondition,
	 * then everything written scanned again; a dry run writes nothing. The report lines are printed only after the op.
	 */
	bool Write ()
	{
		std::erase_if(Planned, [&] (uint32 Index) { return Documents[Index].bRefused; });
		if (!PlanMetas())
		{
			return false;
		}
		std::erase_if(Planned, [&] (uint32 Index) { return Documents[Index].bRefused; });
		SAssetOp op;
		op.Id = SGuid::NewRandom();
		op.Verb = FString::Format("migrate {}", Step);
		std::vector<FString> paths;
		for (const uint32 index : Planned)
		{
			const SDocumentEntry& document = Documents[index];
			if (!document.bDocumentDone)
			{
				op.Steps.push_back(MakeWrite(document.MountPath, document.NewText, document.Read.Hash));
				paths.push_back(document.MountPath);
			}
		}
		for (const SModelEntry& model : Models)
		{
			if (!model.NewEntries.empty())
			{
				op.Steps.push_back(MakeWrite(model.MetaPath, model.NewMetaText, model.MetaHash));
				paths.push_back(model.MetaPath);
			}
		}
		if (op.Steps.empty() || Context.bDryRun)
		{
			Out.Changed = static_cast<uint32>(op.Steps.size());
			return true;
		}
		if (Context.Writer == nullptr)
		{
			Out.Error = FString::Format(
				"migrate {}: no writer for {} (a read-only run cannot migrate)", Step, Context.RootMountPath);
			return false;
		}
		SAssetCommandResult result = RunAssetOp(*Context.Writer, std::move(op));
		Out.Problems.insert(Out.Problems.end(), result.Problems.begin(), result.Problems.end());
		if (!result.IsOk())
		{
			for (const FString& path : paths)
			{
				Refuse(path);
			}
		}
		if (result.IsOk() || result.Report.bChangedDisk)
		{
			(void)Context.Registry->ScanPathsSynchronous(paths);
		}
		if (!result.IsOk())
		{
			return false;
		}
		Out.Changed = static_cast<uint32>(paths.size());
		return true;
	}

	// What the run found and did (or, dry, would do), once it is true.
	void Report ()
	{
		const FStringView verb = Context.bDryRun ? FStringView("would write") : FStringView("wrote");
		for (const uint32 index : Planned)
		{
			const SDocumentEntry& document = Documents[index];
			const SModelEntry& model = Models[document.Model];
			if (document.bDocumentDone)
			{
				continue;
			}
			const FString overridden =
				document.Override.has_value() ? DescribeReference(*document.Override) : FString();
			Print(FString::Format(
				"  {}  {} (base: {}#{}{}; compared equal over {} call site(s))", verb,
				ToDisplayText(document.MountPath), ToDisplayText(model.MountPath), document.Label,
				overridden.IsEmpty()
					? FString()
					: FString::Format("; albedo.texture: {}, the recorded override", ToDisplayText(overridden)),
				document.Compared));
			PrintJson(json::CJsonObject()
				.AddString("kind", "document")
				.AddString("step", Step)
				.AddString("path", document.MountPath)
				.AddString("guid", document.Guid.ToString())
				.AddString("model", model.MountPath)
				.AddString("label", document.Label)
				.AddUInt("assimpIndex", document.Index)
				.AddString("override", overridden)
				.AddUInt("compared", document.Compared)
				.AddBool("dryRun", Context.bDryRun));
		}
		for (const SModelEntry& model : Models)
		{
			if (model.NewEntries.empty())
			{
				continue;
			}
			FString entries;
			std::vector<FString> labels;
			for (const uint32 index : model.NewEntries)
			{
				entries += entries.IsEmpty() ? "" : ", ";
				entries +=
					FString::Format("{} -> {}", Documents[index].Label, GetMountPathLeaf(Documents[index].MountPath));
				labels.push_back(Documents[index].Label);
			}
			Print(FString::Format("  {}  {} (SubAssets.Remap: {})", verb, ToDisplayText(model.MetaPath), entries));
			PrintJson(json::CJsonObject()
				.AddString("kind", "meta")
				.AddString("step", Step)
				.AddString("path", model.MetaPath)
				.AddString("model", model.MountPath)
				.AddStringArray("labels", labels)
				.AddBool("dryRun", Context.bDryRun));
		}
		for (const uint32 index : Standalone)
		{
			Print(FString::Format("  left  {} (standalone uses only)", ToDisplayText(Documents[index].MountPath)));
			PrintJson(json::CJsonObject()
				.AddString("kind", "standalone")
				.AddString("step", Step)
				.AddString("path", Documents[index].MountPath));
		}
		std::set<uint32> printed;
		for (const SModelEntry& model : Models)
		{
			for (const uint32 index : model.Beside)
			{
				if (Documents[index].Uses.empty() && !Documents[index].bRefused && printed.insert(index).second)
				{
					Print(FString::Format(
						"  left  {} (beside {}: no recorded use names it)", ToDisplayText(Documents[index].MountPath),
						ToDisplayText(model.MountPath)));
				}
			}
		}
		uint32 documents = 0u;
		uint32 metas = 0u;
		for (const uint32 index : Planned)
		{
			documents += Documents[index].bDocumentDone ? 0u : 1u;
		}
		for (const SModelEntry& model : Models)
		{
			metas += model.NewEntries.empty() ? 0u : 1u;
		}
		Print(FString::Format(
			"  {} owned document(s): {} document(s) and {} model meta(s) {}, {} migrated already; {} standalone, {} mixed",
			Owned.size(), documents, metas, Context.bDryRun ? FStringView("to write") : FStringView("written"),
			AlreadyMigrated, Standalone.size(), Mixed));
		if (Builds)
		{
			const SBuildServiceCounters counters = Builds->Service->GetCounters();
			Print(FString::Format(
				"  built through the step's build service: {} Translate run(s), {} build(s), {} transient, {} BuildState append(s)",
				counters.Translated, counters.Builds, counters.TransientBuilds, counters.StateAppends));
		}
	}

	// The comparison's scope, before the first comparison of the root.
	void PrintScope () const
	{
		Print(FString::Format(
			"  ownership from the {} use(s) recorded in {} file(s) (--material-uses): {} document(s) owned by a model call site, "
			"{} standalone, {} mixed",
			Uses.size(), Context.MaterialUseFiles.size(), Owned.size(), Standalone.size(), Mixed));
	}

	void Print (FStringView Line) const
	{
		if (Context.Output != nullptr)
		{
			Context.Output->Print(Line);
		}
	}

	void PrintJson (const json::CJsonObject& Object) const
	{
		if (Context.Output != nullptr)
		{
			Context.Output->PrintJson(Object);
		}
	}

	void Refuse (FStringView MountPath)
	{
		if (std::find(Out.Refused.begin(), Out.Refused.end(), MountPath) == Out.Refused.end())
		{
			Out.Refused.emplace_back(MountPath);
		}
	}

	void RefuseWith (FStringView MountPath, SDiagnostic Problem)
	{
		Out.Problems.push_back(std::move(Problem));
		Refuse(MountPath);
	}

	void Refuse (SDocumentEntry& Document, FString Message)
	{
		Refuse(Document, MakeProblem(*Context.Mounts, ESeverity::Error, 0u, Document.MountPath, std::move(Message)));
	}

	void Refuse (SDocumentEntry& Document, SDiagnostic Problem)
	{
		Document.bRefused = true;
		RefuseWith(Document.MountPath, std::move(Problem));
	}

	SMigrateResult Finish ()
	{
		Out.bComplete = Out.Refused.empty() && Out.Error.IsEmpty();
		if (!Out.Error.IsEmpty())
		{
			Out.Changed = 0u;
		}
		return std::move(Out);
	}

	const SMigrateContext& Context;
	CMaterialMigrationCompare Comparer;
	SMigrateResult Out;
	SMigrationsFile Ledger;
	std::vector<std::unique_ptr<SMaterialUse>> Uses;   // distinct, in the recordings' order; stable addresses
	std::vector<SModelEntry> Models;
	std::vector<SDocumentEntry> Documents;
	std::vector<uint32> Owned;        // Documents owned by one model call site
	std::vector<uint32> Standalone;   // ... used only standalone: left
	std::vector<uint32> Planned;      // ... owned, not migrated yet, not refused
	std::vector<SLostCallSite> LostCallSites;
	uint32 Mixed = 0u;
	uint32 AlreadyMigrated = 0u;
	std::unique_ptr<CStepBuilds> Builds;
};
}


CDataTreeEdit EditSubAssets (const SAssetMeta& Meta)
{
	CDataTreeEdit edit;
	if (Meta.SubAssets.IsEmpty() || !Meta.SubAssets.GetRoot().IsMap())
	{
		(void)edit.ResetToMap();
	}
	else
	{
		edit.Reset(Meta.SubAssets);
	}
	return edit;
}

bool ExtractMaterial (
	const SArchiveRef& Material,
	FStringView Label,
	const SArchiveRef& File,
	CDataTreeEdit* Document,
	CDataTreeEdit* SubAssets,
	FString& OutError)
{
	if (Document != nullptr)
	{
		CDataTree base;
		if (!MakeReferenceTree(Material, base, OutError))
		{
			return false;
		}
		if (Document->SetSubtree(Document->GetRoot(), BaseKey, base.GetRoot()) == CDataTreeEdit::InvalidNode)
		{
			OutError = "the document takes no `base:`";
			return false;
		}
	}
	if (SubAssets != nullptr)
	{
		const uint32 root = SubAssets->GetRoot();
		uint32 remap = SubAssets->FindChild(root, RemapKey);
		if (!SubAssets->IsValid(remap) || SubAssets->IsNull(remap))
		{
			remap = SubAssets->SetMap(root, RemapKey);
		}
		else if (SubAssets->GetKind(remap) != reflect::EDataNodeKind::Map)
		{
			OutError = "the model's meta has something else than a map in `SubAssets.Remap`";
			return false;
		}
		CDataTree file;
		if (!MakeReferenceTree(File, file, OutError))
		{
			return false;
		}
		if (SubAssets->SetSubtree(remap, Label, file.GetRoot()) == CDataTreeEdit::InvalidNode)
		{
			OutError = "the model's meta takes no line of `SubAssets.Remap`";
			return false;
		}
	}
	return true;
}

SMigrateResult MigrateModelMaterials (const SMigrateContext& Context)
{
	CModelMigration migration(Context);
	if (!migration.Open() || !migration.CheckRoot())
	{
		return migration.Finish();
	}
	migration.FindModels();
	if (!migration.CheckRecordings())
	{
		return migration.Finish();
	}
	migration.Own();
	migration.Plan();
	if (!migration.Compare() || !migration.Write())
	{
		return migration.Finish();
	}
	migration.Report();
	return migration.Finish();
}

void SetModelMaterialsRecordedMetallicForTest (FStringView MaterialMountPath, float Metallic)
{
	MetallicSeamPath = FString(MaterialMountPath);
	MetallicSeamValue = Metallic;
}
}

#endif
