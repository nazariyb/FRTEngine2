#include "Assets/Meta/MigrateMaterials.h"


/**
 * The material migrations (MigrateMaterials.h; AssetManager-Design §14.1, §14.8; M7 decisions 15-18, 36; piece D7). Dev only:
 * the migrate table names neither function in a build without FRT_WITH_DEV_TOOLS (Migrations.cpp), and both run over the
 * dev-only compare (DiffMaterialFields), the material-use reader and the registry's record lookup.
 *
 * Each step, per repository root (the run's own mounts), plans before it writes anything:
 * 1. the root's legacy materials: every `.frtmat.yml` asset of its mounts in the registry, in path order, with the GUID of
 *    its meta;
 * 2. per file, its bytes from one unchanged version (the write's precondition), its refusals - comments, a texture path
 *    that resolves to nothing, a partial colour without recordings (material-refs), a body below v4 or a `.frt` already
 *    at the new path (documents), a rewrite past the op journal's step limit (FitsOpJournalFrame: the writer would refuse
 *    the root's whole op; a referrer's hint refresh that large is left out with a warning instead) - and the two reads it
 *    compares over SMaterial{} and every default the `--material-uses` recordings record for its GUID, through
 *    ApplyMaterialData (the bridge's apply, decision 4) and DiffMaterialFields (decision 36's fields; texture fields as the
 *    mount paths of the files they open);
 * 3. any difference aborts the root with nothing written (SMigrateResult::Error); a read that fails leaves nothing to compare
 *    and refuses that file alone (frt.Material's typed read refuses a value the conversion keeps as written, such as a
 *    quoted number or a boolean word other than true or false, which LegacyMaterialReader reads its own way); every refused
 *    file goes in Refused with a problem saying why, and the others are written as one journalled op of the root's writer
 *    (RunAssetOp: material-refs WriteFiles; documents the Moves of PlanMoveAssets, which append the old path to each meta's
 *    FormerPaths, then the `.frt` WriteFiles and the hint refreshes), so a refusal by the VCS (VCS002) writes nothing and
 *    leaves every planned file in Refused;
 * 4. what was written is scanned again, so the next step and the ledger's record see it, and only then is each file's line
 *    and JSON object printed ("converted", "renamed", "refreshed", and what was completed, dropped or named): an aborted
 *    root or a refused op prints none, so no output claims a write that did not happen.
 * A dry run (no writer) does steps 1-2 and prints the plan; nothing is written. The record in Schemas/Migrations.yml is the
 * dispatcher's (MetaVerbs.h, RunMigrations): a step is complete when nothing is refused and nothing went wrong, and a root
 * with no legacy material is complete with nothing changed.
 *
 * The two reads of material-refs: LegacyMaterialReader's (today's runtime read, the file's texture strings resolved against
 * its directory) and ConvertLegacyMaterialTree's v4 tree (the registry's path index as resolver) read as the Material
 * builder and the bridge read a document - ReadEffective onto SMaterialData, the present mask of its keys - with the
 * decided textures as the files their records name. documents compares the Material.Legacy read of the old bytes (the same
 * conversion) with the Document read of the new ones (the canonical `.frt` parsed and read the same way).
 */
#if FRT_WITH_DEV_TOOLS

#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/DocumentWriters.h"
#include "Assets/Meta/LegacyMaterialReader.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/Pipeline/Importers/LegacyMaterialTree.h"
#include "Assets/RecordFrames.h"
#include "Assets/Pipeline/Importers/LegacyTextReader.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/TextAssetIO.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/MaterialApply.h"
#include "Graphics/Render/MaterialData.h"
#include "Graphics/Render/MaterialUseRecorder.h"
#include "Hash/StableHash.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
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
using graphics::SMaterial;
using graphics::SMaterialData;
using reflect::CDataTree;
using reflect::CDataTreeEdit;
using reflect::HDataNode;
using unicode::ToDisplayText;

constexpr FStringLiteral LegacyMaterialExtension = ".frtmat.yml";
constexpr FStringLiteral DocumentExtension = ".frt";
constexpr FStringLiteral MaterialRefsStep = "material-refs";
constexpr FStringLiteral DocumentsStep = "documents";
constexpr FStringLiteral AssetKey = "$asset";
constexpr FStringLiteral PathKey = "path";
constexpr FStringLiteral BaseKey = "base";
// The version material-refs leaves (decision 16): the legacy header `version: 4` over the canonical body.
constexpr int32 HeaderVersion = 4;

[[nodiscard]] bool IsLegacyMaterialPath (FStringView MountPath) noexcept
{
	const FStringView leaf = GetMountPathLeaf(MountPath);
	return leaf.Len() > LegacyMaterialExtension.Len() && leaf.EndsWith<ESearchCase::IgnoreCase>(LegacyMaterialExtension);
}

// "/Project/A/X.frtmat.yml" -> "X": the material's name as the `.frt` it becomes gives it (its stem).
[[nodiscard]] FStringView GetLegacyStem (FStringView MountPath) noexcept
{
	const FStringView leaf = GetMountPathLeaf(MountPath);
	return leaf.Left(leaf.Len() - LegacyMaterialExtension.Len());
}

// "/Project/A/X.frtmat.yml" -> "/Project/A/X.frt".
[[nodiscard]] FString GetDocumentPath (FStringView MountPath)
{
	FString path(MountPath.Left(MountPath.Len() - LegacyMaterialExtension.Len()));
	path += FStringView(DocumentExtension);
	return path;
}

[[nodiscard]] reflect::TypeId GetMaterialType () noexcept
{
	return reflect::CTypeRegistry::Get().Find(reflect::TTypeTraits<SMaterialData>::Name).Type;
}

// A problem about Subject (a mount path), its File relative to the owner root when Mounts knows the mount.
[[nodiscard]] SDiagnostic MakeProblem (const CMountTable& Mounts, ESeverity Severity, uint32 Code, FStringView Subject, FString Message)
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

// Why Step cannot be one step of the root's op (FitsOpJournalFrame): the writer refuses a whole op that holds it, so such a
// write is never planned (DocumentWriters.h), in DocumentWriters' words.
[[nodiscard]] FString DescribeTooLarge (FStringView MountPath, const SAssetOpStep& Step)
{
	return FString::Format("{} would be {} MiB written, past the {} MiB the operation journal holds in one step", ToDisplayText(MountPath),
		(Step.Bytes.size() + (1u << 20u) - 1u) >> 20u, record_frames::MaxPayloadBytes >> 20u);
}

// One legacy material of the root, as planned.
struct SLegacyMaterial
{
	FString MountPath;                 // "/Project/Models/Duck/Duck_mat0.frtmat.yml"
	std::filesystem::path File;        // its absolute path
	SGuid Guid;                        // its meta's; invalid while it has none
	SRecordId Record;
	FString Bytes;                     // as read, the precondition of its write
	hash::SContentHash Hash;
	FString Text;                      // Bytes decoded
	int32 Version = 0;
	SLegacyMaterialRead Read;          // the conversion (resolver form)
	FString NewText;                   // what is written
	FString NewPath;                   // documents: X.frt
};

/**
 * How the two reads of one material compared over its defaults (CMaterialMigration::Compare). A difference aborts the root;
 * a read that fails leaves nothing to compare, so only that file is refused (its field and why), and the others go on.
 */
struct SComparison
{
	uint32 Compared = 0u;                 // the defaults both reads agreed over
	std::optional<FString> Difference;    // what differs, naming the default
	std::optional<SDiagnostic> Failed;    // the read that failed: its field, line and message
	bool bOldReadFailed = false;          // ... and it was the old one
};

// A failed read as a person reads it: "<field>: <why>", or the message alone.
[[nodiscard]] FString DescribeReadFailure (const SDiagnostic& Failure)
{
	return Failure.FieldPath.IsEmpty() ? Failure.Message : FString::Format("{}: {}", Failure.FieldPath, Failure.Message);
}

/**
 * What both steps share over one root: the registry's live view (its records also name the decided textures' files), the
 * recorded defaults by GUID and what the step reports.
 */
class CMaterialMigration
{
public:
	CMaterialMigration (const SMigrateContext& InContext, FStringLiteral InStep)
		: Context(InContext)
		, Step(InStep)
	{
	}

	// False, with Out.Error, when the step cannot run at all (no registry, recordings that do not read).
	bool Open ()
	{
		if (Context.Registry == nullptr || Context.Mounts == nullptr)
		{
			Out.Error = FString::Format("migrate {} runs over a registry, and this run has none", Step);
			return false;
		}
		if (GetMaterialType() == reflect::InvalidTypeId)
		{
			Out.Error = FString::Format("migrate {}: {} is not registered in this build", Step, reflect::TTypeTraits<SMaterialData>::Name);
			return false;
		}
		for (const std::filesystem::path& file : Context.MaterialUseFiles)
		{
			const std::optional<FString> text = platform::ReadFileText(file);
			std::vector<graphics::SMaterialUse> uses;
			FString error;
			if (!text.has_value() || !graphics::ReadMaterialUses(text->View(), uses, error))
			{
				Out.Error = FString::Format("migrate {}: --material-uses: {}: {}", Step, FString::FromPath(file, EPathStyle::Generic),
					text.has_value() ? error.View() : FStringView("cannot be read"));
				return false;
			}
			UseCount += static_cast<uint32>(uses.size());
			for (graphics::SMaterialUse& use : uses)
			{
				if (!use.Guid.IsValid())
				{
					continue;   // a requested path that resolved to nothing: no material of a root
				}
				std::vector<graphics::SMaterialUse>& ofGuid = Uses[use.Guid];
				if (std::none_of(ofGuid.begin(), ofGuid.end(), [&] (const graphics::SMaterialUse& U) { return U.DefaultHash == use.DefaultHash; }))
				{
					ofGuid.push_back(std::move(use));
				}
			}
		}
		return true;
	}

	[[nodiscard]] const CRegistryView& View () const { return Context.Registry->Live(); }
	[[nodiscard]] bool HasRecordings () const noexcept { return !Context.MaterialUseFiles.empty(); }

	// Every `.frtmat.yml` asset of the run's own mounts, in path order.
	[[nodiscard]] std::vector<SLegacyMaterial> FindLegacyMaterials () const
	{
		std::vector<SLegacyMaterial> found;
		const CRegistryView& view = View();
		view.ForEachFile([&] (uint32 Row)
		{
			SFileData file;
			if (!view.GetFile(Row, file) || file.Class != EFileClass::Asset || !IsLegacyMaterialPath(file.MountPath) || !IsOwnMount(file.Mount))
			{
				return;
			}
			SLegacyMaterial& material = found.emplace_back();
			material.MountPath = FString(file.MountPath);
			material.File = Context.Mounts->FromMountPath(file.MountPath).value_or(std::filesystem::path());
			if (const std::optional<SStoredFile> stored = FindStoredFile(view, file.MountPath); stored.has_value())
			{
				material.Record = stored->Record;
				if (stored->MetaState == EMetaState::Paired)
				{
					material.Guid = stored->Guid;
				}
			}
		});
		std::sort(found.begin(), found.end(), [] (const SLegacyMaterial& A, const SLegacyMaterial& B)
		{
			return LessPortableThenBytes(A.MountPath, B.MountPath);
		});
		return found;
	}

	[[nodiscard]] bool IsOwnMount (MountId Mount) const noexcept
	{
		return std::find(Context.OwnMounts.begin(), Context.OwnMounts.end(), Mount) != Context.OwnMounts.end();
	}

	[[nodiscard]] bool IsInOwnMounts (FStringView MountPath) const noexcept
	{
		const SMount* mount = Context.Mounts->Find(GetMountNameOf(MountPath));
		return mount != nullptr && IsOwnMount(mount->Id);
	}

	// The registry's path index as the conversion's resolver: the GUID of the record a texture's mount path names (its
	// former paths included, as the builder's ResolvePath resolves them), once its meta is paired.
	[[nodiscard]] std::optional<SGuid> ResolveTexture (FStringView MountPath) const
	{
		const CRegistryView& view = View();
		const std::optional<SRecordId> record = view.FindByPath(MountPath);
		SAssetData data;
		if (!record.has_value() || !view.GetRecord(view.GetOwner(*record), data))
		{
			return std::nullopt;
		}
		const std::optional<SStoredFile> stored = FindStoredFile(view, data.MountPath);
		if (!stored.has_value() || stored->MetaState != EMetaState::Paired || !data.Id.Guid.IsValid())
		{
			return std::nullopt;
		}
		return data.Id.Guid;
	}

	// Reads Material's bytes once (they are the precondition of its write) and decodes them; false, refused, otherwise.
	bool ReadBytes (SLegacyMaterial& Material)
	{
		std::optional<FString> bytes = Material.File.empty() ? std::nullopt : ReadStableBytes(Material.File);
		std::optional<FString> text = bytes.has_value() ? platform::DecodeTextFile(*bytes) : std::nullopt;
		if (!text.has_value() || !text->IsValidUtf8())
		{
			Refuse(Material.MountPath, FString::Format("{} cannot be read as text (gone, changing while read, or not UTF-8)",
				ToDisplayText(Material.MountPath)));
			return false;
		}
		Material.Hash = hash::HashContent(bytes->View().AsBytes());
		Material.Bytes = std::move(*bytes);
		Material.Text = std::move(*text);
		Material.Version = text::GetTextAssetVersionFromText(Material.Text);
		return true;
	}

	/**
	 * The conversion of Material's text into Material.Read, with the registry as resolver; refused (false) when the text is
	 * no legacy material FRT reads, the conversion refuses it, or a texture path resolves to nothing (each printed for a
	 * person: the field, its path as written and where).
	 */
	bool Convert (SLegacyMaterial& Material)
	{
		CDataTree legacy;
		if (Material.Version == 1)
		{
			legacy = importers::ReadKeyValueTree(Material.Text);
		}
		else
		{
			SDiagnostic error;
			if (!reflect::ParseYaml(Material.Text, legacy, &error))
			{
				SDiagnostic problem = MakeProblem(*Context.Mounts, ESeverity::Error, 0u, Material.MountPath, FString::Format(
					"{} is not YAML FRT reads: {}", ToDisplayText(Material.MountPath), error.Message));
				problem.Line = error.Line;
				problem.Column = error.Column;
				RefuseWith(Material.MountPath, std::move(problem));
				return false;
			}
		}
		Material.Read = ConvertLegacyMaterialTree(legacy, Material.MountPath, [this] (FStringView MountPath) { return ResolveTexture(MountPath); });
		Material.Read.bHasComments = HasLegacyMaterialComments(Material.Text);
		if (Material.Read.Error.has_value())
		{
			SDiagnostic problem = MakeProblem(*Context.Mounts, ESeverity::Error, 0u, Material.MountPath, FString::Format(
				"{} cannot be converted: {}", ToDisplayText(Material.MountPath), Material.Read.Error->Message));
			problem.FieldPath = Material.Read.Error->FieldPath;
			problem.Line = Material.Read.Error->Line;
			problem.Column = Material.Read.Error->Column;
			RefuseWith(Material.MountPath, std::move(problem));
			return false;
		}
		if (!Material.Read.LegacyRefs.empty())
		{
			for (const SLegacyTextureRef& reference : Material.Read.LegacyRefs)
			{
				SDiagnostic problem = MakeProblem(*Context.Mounts, ESeverity::Error, 0u, Material.MountPath, reference.MountPath.IsEmpty()
					? FString::Format("{}: {} names '{}', which is no file under a mount: give it a texture of the project", ToDisplayText(Material.MountPath),
						reference.FieldPath, reference.Text)
					: FString::Format("{}: {} names '{}' ({}), which resolves to no asset with a meta: add the texture or fix the path",
						ToDisplayText(Material.MountPath), reference.FieldPath, reference.Text, reference.MountPath));
				problem.FieldPath = reference.FieldPath;
				problem.Line = reference.Line;
				problem.Column = reference.Column;
				Out.Problems.push_back(std::move(problem));
			}
			Refuse(Material.MountPath);
			return false;
		}
		return true;
	}

	/**
	 * The read the Material builder and the bridge make of a v4 tree, over Default, as the façade would hand it out:
	 * ReadEffective onto SMaterialData, its present mask, ApplyMaterialData (a decided texture field empty since M8 decision
	 * 11, the base colour flag set when its id has a record), every default string as a mount path (CompareTextures), then
	 * each decided texture field as the mount path of the file its record names (DecidedTextureMountPath): what decision 36
	 * of M7 compares, the textures "as resolved files written as mount paths". False with Error (the walk's first error: its
	 * field, line and message) when the tree does not read as frt.Material.
	 */
	bool ReadDocument (HDataNode Root, const SLegacyMaterial& Material, const SMaterial& Default, SMaterial& Live, SDiagnostic& Error) const
	{
		SMaterialData data;
		reflect::SWalkOptions options;
		options.Subject = Material.MountPath;
		reflect::SWalkReport report;
		const HDataNode layers[] = { Root };
		if (!reflect::ReadEffective(GetMaterialType(), layers, &data, options, &report) || report.HasErrors())
		{
			const auto first = std::find_if(report.Diagnostics.begin(), report.Diagnostics.end(),
				[] (const SDiagnostic& Diagnostic) { return Diagnostic.Severity == ESeverity::Error; });
			if (first != report.Diagnostics.end())
			{
				Error = *first;
			}
			else
			{
				Error = SDiagnostic();
				Error.Message = FString::Format("it does not read as {}", reflect::TTypeTraits<SMaterialData>::Name);
			}
			return false;
		}
		Live = SMaterial();
		Live.SourcePath = Material.File;
		const uint64 mask = graphics::ComputeMaterialPresentMask(Root);
		graphics::ApplyMaterialData(data, mask, Default, [this] (SAssetId64 Id) { return View().Find(Id).has_value(); }, {}, Live);
		CompareTextures(Live);
		FString* const fields[graphics::MaterialTextureCount] = { &Live.BaseColorTexturePath, &Live.EmissiveTexturePath,
			&Live.MetallicRoughnessTexturePath, &Live.NormalTexturePath, &Live.OcclusionTexturePath };
		const std::array<SAssetId64, graphics::MaterialTextureCount> ids = graphics::GetMaterialTextureIds(data);
		for (uint32 i = 0u; i < graphics::MaterialTextureCount; ++i)
		{
			if ((mask & graphics::GetMaterialLeafBit(graphics::MaterialTextureLeaves[i])) != 0u)
			{
				*fields[i] = DecidedTextureMountPath(ids[i]);
			}
		}
		return true;
	}

	/**
	 * A decided texture as the file its record names, written as a mount path: the record of Id in the live view (a
	 * sub-entry's: its file's, as raw-copied kinds copy files), its mount path as the registry spells it; empty for a null
	 * reference or an id the view does not hold - what the runtime's decided file was before M8 (decision 11), after
	 * CompareTextures.
	 */
	[[nodiscard]] FString DecidedTextureMountPath (SAssetId64 Id) const
	{
		if (!Id.IsValid())
		{
			return FString();
		}
		const CRegistryView& view = View();
		const std::optional<SRecordId> record = view.Find(Id);
		SAssetData data;
		return record.has_value() && view.GetRecord(view.GetOwner(*record), data) ? data.MountPath : FString();
	}

	/**
	 * Material's texture fields as the files the runtime opens, written as mount paths: ResolveTexturePath (a relative
	 * string against SourcePath's directory), then the mount table; a file in another case than the registry spells it
	 * takes the registry's spelling (the same file on a case-insensitive mount), never a former path's target (the legacy
	 * runtime opened the path it was given). A file outside every mount stays its absolute generic path.
	 */
	void CompareTextures (SMaterial& Material) const
	{
		FString* const fields[] = { &Material.BaseColorTexturePath, &Material.EmissiveTexturePath, &Material.MetallicRoughnessTexturePath,
			&Material.NormalTexturePath, &Material.OcclusionTexturePath };
		const CRegistryView& view = View();
		for (FString* field : fields)
		{
			if (field->IsEmpty())
			{
				continue;
			}
			const std::filesystem::path file = Material.ResolveTexturePath(field->View());
			const std::optional<FString> mountPath = Context.Mounts->ToMountPath(file);
			if (!mountPath.has_value())
			{
				*field = FString::FromPath(file, EPathStyle::Generic);
				continue;
			}
			*field = *mountPath;
			SAssetData data;
			if (const std::optional<SRecordId> record = view.FindByPath(*mountPath); record.has_value()
				&& view.GetRecord(view.GetOwner(*record), data) && data.MountPath.FoldCase() == mountPath->FoldCase())
			{
				*field = data.MountPath;
			}
		}
	}

	// SMaterial{} and every distinct default the recordings record for Guid, with how a person names each.
	[[nodiscard]] std::vector<std::pair<SMaterial, FString>> GetDefaults (const SGuid& Guid) const
	{
		std::vector<std::pair<SMaterial, FString>> defaults;
		defaults.emplace_back(SMaterial(), FString("SMaterial{}"));
		if (const auto found = Uses.find(Guid); found != Uses.end())
		{
			for (const graphics::SMaterialUse& use : found->second)
			{
				defaults.emplace_back(graphics::MakeRecordedDefault(use), FString::Format("the default recorded for {} {} ({:016x})", use.MaterialPath,
					use.IsStandalone() ? FString("standalone") : FString::Format("model:{}#{}", use.ModelPath, use.AssimpIndex), use.DefaultHash));
			}
		}
		return defaults;
	}

	/**
	 * Both reads of Material over each of its defaults, compared with DiffMaterialFields: Compared counts the defaults they
	 * agree over, Difference names the first that differs (and what), and Failed holds a read that fails, which leaves
	 * nothing to compare (neither read depends on the default for that, so the first default tells).
	 */
	template <typename FOld, typename FNew>
	[[nodiscard]] SComparison Compare (const SLegacyMaterial& Material, FOld&& ReadOld, FNew&& ReadNew) const
	{
		SComparison out;
		for (const auto& [defaultMaterial, label] : GetDefaults(Material.Guid))
		{
			SMaterial before;
			SMaterial after;
			SDiagnostic error;
			if (!ReadOld(defaultMaterial, before, error))
			{
				out.Failed = std::move(error);
				out.bOldReadFailed = true;
				return out;
			}
			if (!ReadNew(defaultMaterial, after, error))
			{
				out.Failed = std::move(error);
				return out;
			}
			if (const std::optional<FString> difference = graphics::DiffMaterialFields(before, after); difference.has_value())
			{
				out.Difference = FString::Format("over {}: {}", label, *difference);
				return out;
			}
			++out.Compared;
		}
		return out;
	}

	/**
	 * Refuses Material because one of its reads fails (Failure): the two reads cannot be compared, so the file is left as it
	 * is for a person, with the field and line at fault, while the root's other files go on. Old: the reference read failed
	 * (LegacyMaterialReader's, or documents' Material.Legacy read of the body); else frt.Material's typed read refused a
	 * value the conversion keeps as written (a quoted number, a boolean word other than true or false).
	 */
	void RefuseUnread (const SLegacyMaterial& Material, const SDiagnostic& Failure, bool bOld)
	{
		SDiagnostic problem = MakeProblem(*Context.Mounts, ESeverity::Error, 0u, Material.MountPath, bOld
			? FString::Format("{}: the legacy read fails ({}), so the two reads cannot be compared: settle it by hand, then run migrate {} again",
				ToDisplayText(Material.MountPath), DescribeReadFailure(Failure), Step)
			: FString::Format("{}: {}: {} does not read the value as written, so the two reads cannot be compared: write it as the "
				"document form takes it by hand, then run migrate {} again", ToDisplayText(Material.MountPath), DescribeReadFailure(Failure),
				reflect::TTypeTraits<SMaterialData>::Name, Step));
		problem.FieldPath = Failure.FieldPath;
		problem.Line = Failure.Line;
		problem.Column = Failure.Column;
		RefuseWith(Material.MountPath, std::move(problem));
	}

	// The comparison's scope, printed once per step that has a material to compare.
	void PrintScope () const
	{
		if (HasRecordings())
		{
			Print(FString::Format("  comparing over SMaterial{{}} and the {} use(s) recorded in {} file(s) (--material-uses)", UseCount,
				Context.MaterialUseFiles.size()));
		}
		else
		{
			Print(FString::Format("  comparing over SMaterial{{}} alone (no --material-uses: {})", Step == MaterialRefsStep
				? FStringView("a partial colour is refused, since its missing component came from a caller's default no recording names")
				: FStringView("no recorded default")));
		}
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

	/**
	 * A line (Report) or JSON object (ReportJson) about one planned file, kept until what it says is true: PrintReports
	 * prints them, in order, once a dry run has planned the root or once the root's op is written. A root aborted, or whose
	 * op the writer or the VCS refused, prints none of them: its Error, Refused and problems say what happened instead, so
	 * neither a person nor a `--json` reader counts a conversion or a rename that was not written.
	 */
	void Report (FString Line)
	{
		Reports.push_back({ std::move(Line), std::nullopt });
	}

	void ReportJson (json::CJsonObject Object)
	{
		Reports.push_back({ FString(), std::move(Object) });
	}

	void PrintReports ()
	{
		for (const SReport& report : Reports)
		{
			if (report.Json.has_value())
			{
				PrintJson(*report.Json);
			}
			else
			{
				Print(report.Line);
			}
		}
		Reports.clear();
	}

	void Refuse (FStringView MountPath)
	{
		if (std::find(Out.Refused.begin(), Out.Refused.end(), MountPath) == Out.Refused.end())
		{
			Out.Refused.emplace_back(MountPath);
		}
	}

	void Refuse (FStringView MountPath, FString Message)
	{
		RefuseWith(MountPath, MakeProblem(*Context.Mounts, ESeverity::Error, 0u, MountPath, std::move(Message)));
	}

	void RefuseWith (FStringView MountPath, SDiagnostic Problem)
	{
		Out.Problems.push_back(std::move(Problem));
		Refuse(MountPath);
	}

	// A difference: the root is aborted before anything is written.
	SMigrateResult Abort (const SLegacyMaterial& Material, FStringView Difference)
	{
		Out.Error = FString::Format("{}: the two reads differ {}; nothing in {} was written (settle it by hand, then run migrate {} again)",
			ToDisplayText(Material.MountPath), Difference, Context.RootMountPath, Step);
		Out.bComplete = false;
		Out.Changed = 0u;
		return std::move(Out);
	}

	/**
	 * Runs Op through the root's writer and scans Touched again. False when the writer or the VCS refused it (VCS002, or a
	 * plan gone stale): its problems are reported, and every one of Planned is refused (nothing of a refused op is written,
	 * and what a stale run left is for the next run to plan again).
	 */
	bool RunOp (SAssetOp Op, std::span<const FString> Planned, std::span<const FString> Touched)
	{
		if (Context.Writer == nullptr)
		{
			Out.Error = FString::Format("migrate {}: no writer for {} (a read-only run cannot migrate)", Step, Context.RootMountPath);
			return false;
		}
		SAssetCommandResult result = RunAssetOp(*Context.Writer, std::move(Op));
		Out.Problems.insert(Out.Problems.end(), result.Problems.begin(), result.Problems.end());
		if (!result.IsOk())
		{
			for (const FString& path : Planned)
			{
				Refuse(path);
			}
		}
		if (!Touched.empty() && (result.IsOk() || result.Report.bChangedDisk))
		{
			(void)Context.Registry->ScanPathsSynchronous(Touched);
		}
		return result.IsOk();
	}

	SMigrateResult Finish ()
	{
		Out.bComplete = Out.Refused.empty() && Out.Error.IsEmpty();
		return std::move(Out);
	}

	struct SReport
	{
		FString Line;
		std::optional<json::CJsonObject> Json;
	};

	const SMigrateContext& Context;
	FStringLiteral Step;
	SMigrateResult Out;
	std::map<SGuid, std::vector<graphics::SMaterialUse>> Uses;
	uint32 UseCount = 0u;
	std::vector<SReport> Reports;   // Report's and ReportJson's, until PrintReports
};

/**
 * Every `$asset` reference in Tree whose GUID is a renamed material and that carries a `path` hint gets the material's new
 * mount path there (a reference without a hint keeps none: a hint is optional). True when anything changed.
 */
bool RefreshMaterialHints (CDataTreeEdit& Tree, const std::map<SGuid, FString>& Renamed)
{
	if (Renamed.empty() || Tree.IsEmpty())
	{
		return false;
	}
	bool bChanged = false;
	std::vector<uint32> stack { Tree.GetRoot() };
	while (!stack.empty())
	{
		const uint32 node = stack.back();
		stack.pop_back();
		const reflect::EDataNodeKind kind = Tree.GetKind(node);
		if (kind != reflect::EDataNodeKind::Map && kind != reflect::EDataNodeKind::Sequence)
		{
			continue;
		}
		if (kind == reflect::EDataNodeKind::Map)
		{
			const uint32 asset = Tree.FindChild(node, AssetKey);
			const uint32 hint = Tree.FindChild(node, PathKey);
			if (asset != 0u && hint != 0u && Tree.GetKind(asset) == reflect::EDataNodeKind::Scalar
				&& Tree.GetKind(hint) == reflect::EDataNodeKind::Scalar)
			{
				const std::optional<SGuid> guid = SGuid::Parse(Tree.GetText(asset));
				const auto found = guid.has_value() ? Renamed.find(*guid) : Renamed.end();
				if (found != Renamed.end())
				{
					if (Tree.GetText(hint) != found->second.View())
					{
						(void)Tree.SetScalarText(hint, found->second, reflect::EScalarStyle::Plain);
						bChanged = true;
					}
					continue;
				}
			}
		}
		for (uint32 i = 0u, count = Tree.GetCount(node); i < count; ++i)
		{
			stack.push_back(Tree.GetValue(node, i));
		}
	}
	return bChanged;
}

// Tree as canonical `.frt` bytes of frt.Material.
bool EmitMaterial (const CDataTree& Tree, FString& Out, FString& Error)
{
	SDiagnostic error;
	if (!reflect::EmitDocument(Tree, GetMaterialType(), Out, &error))
	{
		Error = error.Message;
		return false;
	}
	return true;
}

/**
 * Decision 16's file: the legacy header (`version: 4`, then `name:` when the file had a name) and the canonical v4 body,
 * EmitDocument's whole output, its own `$type` and `$version` included, so the file `migrate documents` writes is this body
 * as it is. The header is emitted canonically (a name that would read as another type or holds `:` is quoted).
 */
bool MakeHeaderedText (const SLegacyMaterialRead& Read, FString& Out, FString& Error)
{
	FString body;
	if (!EmitMaterial(Read.Tree, body, Error))
	{
		return false;
	}
	reflect::CDataTreeBuilder builder;
	builder.BeginMap(0u, 0u);
	builder.Key("version", 0u, 0u);
	FString version;
	reflect::AppendCanonicalNumber(version, static_cast<int32>(HeaderVersion));
	builder.Scalar(version, reflect::EScalarStyle::Plain, 0u, 0u);
	if (!Read.Name.IsEmpty())
	{
		builder.Key("name", 0u, 0u);
		builder.Scalar(Read.Name, reflect::EScalarStyle::DoubleQuoted, 0u, 0u);
	}
	builder.End();
	CDataTree header;
	SDiagnostic error;
	FString headerText;
	if (!builder.Finish(header, &error) || !reflect::EmitCanonical(header, reflect::SEmitPolicy {}, headerText, &error))
	{
		Error = FString::Format("its name cannot be written: {}", error.Message);
		return false;
	}
	Out = std::move(headerText);
	Out += body;
	return true;
}
}


SMigrateResult MigrateMaterialRefs (const SMigrateContext& Context)
{
	CMaterialMigration migration(Context, MaterialRefsStep);
	if (!migration.Open())
	{
		return std::move(migration.Out);
	}
	std::vector<SLegacyMaterial> materials = migration.FindLegacyMaterials();
	std::vector<SLegacyMaterial*> planned;
	bool bScopePrinted = false;
	for (SLegacyMaterial& material : materials)
	{
		if (!migration.ReadBytes(material) || material.Version == HeaderVersion)
		{
			continue;   // refused, or converted already
		}
		if (material.Version < 1 || material.Version > 3)
		{
			migration.Refuse(material.MountPath, FString::Format("{} has no legacy reader (its version is {}; 1, 2 and 3 have one)",
				ToDisplayText(material.MountPath), material.Version));
			continue;
		}
		if (!material.Guid.IsValid())
		{
			migration.Refuse(material.MountPath, FString::Format("{} has no meta yet: run FRT.bat assets migrate metas first", ToDisplayText(material.MountPath)));
			continue;
		}
		if (HasLegacyMaterialComments(material.Text))
		{
			migration.Refuse(material.MountPath, FString::Format("{} holds comments, which the canonical body cannot keep: merge it by hand",
				ToDisplayText(material.MountPath)));
			continue;
		}
		if (!migration.Convert(material))
		{
			continue;
		}
		if (material.Read.Tree.GetRoot().FindChild(BaseKey).IsValid())
		{
			migration.Refuse(material.MountPath, FString::Format("{} holds a base: key, which no legacy version has: settle it by hand",
				ToDisplayText(material.MountPath)));
			continue;
		}
		if (!migration.HasRecordings() && !material.Read.CompletedColours.empty())
		{
			for (const FString& field : material.Read.CompletedColours)
			{
				SDiagnostic problem = MakeProblem(*Context.Mounts, ESeverity::Error, 0u, material.MountPath, FString::Format(
					"{}: {} lacks a component, which today comes from the caller's default: complete it by hand, or give the "
					"recordings of its uses (--material-uses)", ToDisplayText(material.MountPath), field));
				problem.FieldPath = field;
				migration.Out.Problems.push_back(std::move(problem));
			}
			migration.Refuse(material.MountPath);
			continue;
		}
		if (!bScopePrinted)
		{
			migration.PrintScope();
			bScopePrinted = true;
		}

		// The comparison, over every default: any difference aborts the root before anything is written; a read that fails
		// refuses this file alone.
		const HDataNode root = material.Read.Tree.GetRoot();
		const SComparison comparison = migration.Compare(material,
			[&] (const SMaterial& Default, SMaterial& Before, SDiagnostic& Error)
			{
				if (!ReadLegacyMaterialText(material.Text, material.File, Default, Before, Error.Message))
				{
					return false;
				}
				migration.CompareTextures(Before);
				return true;
			},
			[&] (const SMaterial& Default, SMaterial& After, SDiagnostic& Error)
			{
				return migration.ReadDocument(root, material, Default, After, Error);
			});
		if (comparison.Failed.has_value())
		{
			migration.RefuseUnread(material, *comparison.Failed, comparison.bOldReadFailed);
			continue;
		}
		if (comparison.Difference.has_value())
		{
			return migration.Abort(material, *comparison.Difference);
		}
		const uint32 compared = comparison.Compared;

		FString error;
		if (!MakeHeaderedText(material.Read, material.NewText, error))
		{
			migration.Refuse(material.MountPath, FString::Format("{} cannot be written canonically: {}", ToDisplayText(material.MountPath), error));
			continue;
		}
		if (const SAssetOpStep step = MakeWrite(material.MountPath, material.NewText, material.Hash); !FitsOpJournalFrame(step))
		{
			migration.Refuse(material.MountPath, DescribeTooLarge(material.MountPath, step) + ": settle it by hand");
			continue;
		}
		planned.push_back(&material);
		// Printed once the root's op is written (or the dry run's plan is complete): Report.
		migration.Report(FString::Format("  {}  {} (v{} -> v{}, {} name, compared equal over {} default(s))", Context.bDryRun ? "would convert" : "converted",
			ToDisplayText(material.MountPath), material.Version, HeaderVersion, material.Read.Name.IsEmpty() ? "no" : "its", compared));
		for (const FString& field : material.Read.CompletedColours)
		{
			migration.Report(FString::Format("  completed  {}: {} (a missing component takes the field's default, as every recorded use does)",
				ToDisplayText(material.MountPath), field));
		}
		if (material.Read.bBlendEnabled)
		{
			migration.Report(FString::Format("  dropped    {}: blend.enable was true (nothing reads it: blending follows alpha.mode)", ToDisplayText(material.MountPath)));
		}
		migration.ReportJson(json::CJsonObject().AddString("kind", "material").AddString("step", MaterialRefsStep).AddString("path", material.MountPath)
			.AddString("guid", material.Guid.ToString()).AddInt("from", material.Version).AddUInt("compared", compared)
			.AddStringArray("completedColours", material.Read.CompletedColours).AddBool("blendEnabled", material.Read.bBlendEnabled)
			.AddBool("dryRun", Context.bDryRun));
	}

	if (!planned.empty() && !Context.bDryRun)
	{
		SAssetOp op;
		op.Id = SGuid::NewRandom();
		op.Verb = FString("migrate material-refs");
		std::vector<FString> paths;
		for (const SLegacyMaterial* material : planned)
		{
			op.Steps.push_back(MakeWrite(material->MountPath, material->NewText, material->Hash));
			paths.push_back(material->MountPath);
		}
		if (!migration.RunOp(std::move(op), paths, paths))
		{
			return migration.Finish();
		}
	}
	migration.PrintReports();
	migration.Out.Changed = static_cast<uint32>(planned.size());
	return migration.Finish();
}

SMigrateResult MigrateDocumentsMaterial (const SMigrateContext& Context)
{
	CMaterialMigration migration(Context, DocumentsStep);
	if (!migration.Open())
	{
		return std::move(migration.Out);
	}
	const CRegistryView& view = migration.View();
	std::vector<SLegacyMaterial> materials = migration.FindLegacyMaterials();
	std::vector<SLegacyMaterial*> planned;
	for (SLegacyMaterial& material : materials)
	{
		if (!migration.ReadBytes(material))
		{
			continue;
		}
		material.NewPath = GetDocumentPath(material.MountPath);
		if (material.Version != HeaderVersion)
		{
			migration.Refuse(material.MountPath, FString::Format("{} is version {}: run FRT.bat assets migrate material-refs first (documents "
				"renames only what it left at version {})", ToDisplayText(material.MountPath), material.Version, HeaderVersion));
			continue;
		}
		if (!material.Guid.IsValid())
		{
			migration.Refuse(material.MountPath, FString::Format("{} has no meta: run FRT.bat assets migrate metas first", ToDisplayText(material.MountPath)));
			continue;
		}
		if (HasLegacyMaterialComments(material.Text))
		{
			migration.Refuse(material.MountPath, FString::Format("{} holds comments, which the canonical .frt cannot keep: merge it by hand",
				ToDisplayText(material.MountPath)));
			continue;
		}
		const std::optional<std::filesystem::path> target = Context.Mounts->FromMountPath(material.NewPath);
		const std::optional<std::filesystem::path> targetMeta = Context.Mounts->FromMountPath(GetMetaPath(material.NewPath));
		std::error_code ec;
		if (!target.has_value() || !targetMeta.has_value() || std::filesystem::exists(*target, ec) || std::filesystem::exists(*targetMeta, ec))
		{
			migration.Refuse(material.MountPath, FString::Format("{} would become {}, which exists already (or its meta does): settle the two by hand",
				ToDisplayText(material.MountPath), ToDisplayText(material.NewPath)));
			continue;
		}
		if (!migration.Convert(material))
		{
			continue;
		}
		// The Material.Legacy read of the body, which the compare below starts from: a value frt.Material does not read
		// refuses this file here, before any other material's hints name its new path (that read takes no default to fail).
		{
			SMaterial live;
			SDiagnostic failure;
			if (!migration.ReadDocument(material.Read.Tree.GetRoot(), material, SMaterial(), live, failure))
			{
				migration.RefuseUnread(material, failure, false);
				continue;
			}
		}
		// The `.frt` as its own hints leave it: one the journal cannot hold in a step is refused here too (the refresh below
		// can change only hint text).
		FString text;
		FString error;
		if (!EmitMaterial(material.Read.Tree, text, error))
		{
			migration.Refuse(material.MountPath, FString::Format("{} cannot be written canonically: {}", ToDisplayText(material.MountPath), error));
			continue;
		}
		if (const SAssetOpStep step = MakeWrite(material.NewPath, text, material.Hash); !FitsOpJournalFrame(step))
		{
			migration.Refuse(material.MountPath, DescribeTooLarge(material.NewPath, step) + ": settle it by hand");
			continue;
		}
		planned.push_back(&material);
	}

	// Each renamed material's GUID and new path: the hints of the references to it name the new path.
	std::map<SGuid, FString> renamed;
	for (const SLegacyMaterial* material : planned)
	{
		renamed.emplace(material->Guid, material->NewPath);
	}
	if (!planned.empty())
	{
		migration.PrintScope();
	}
	for (SLegacyMaterial* material : planned)
	{
		CDataTreeEdit edit(material->Read.Tree);
		(void)RefreshMaterialHints(edit, renamed);
		CDataTree tree;
		SDiagnostic editError;
		FString error;
		if (!edit.Finish(tree, &editError) || !EmitMaterial(tree, material->NewText, error))
		{
			return migration.Abort(*material, FString::Format("(its .frt cannot be written: {}{})", editError.Message, error));
		}
		if (const SAssetOpStep step = MakeWrite(material->NewPath, material->NewText, material->Hash); !FitsOpJournalFrame(step))
		{
			return migration.Abort(*material, FString::Format("(its .frt cannot be written once its hints name the renamed materials: {})",
				DescribeTooLarge(material->NewPath, step)));
		}
		// The Material.Legacy read of the old bytes, the Document read of the new ones.
		CDataTree document;
		SDiagnostic parseError;
		if (!reflect::ParseYaml(material->NewText, document, &parseError))
		{
			return migration.Abort(*material, FString::Format("(its .frt does not parse back: {})", parseError.Message));
		}
		const HDataNode legacyRoot = material->Read.Tree.GetRoot();
		const HDataNode documentRoot = document.GetRoot();
		const SComparison comparison = migration.Compare(*material,
			[&] (const SMaterial& Default, SMaterial& Before, SDiagnostic& Error) { return migration.ReadDocument(legacyRoot, *material, Default, Before, Error); },
			[&] (const SMaterial& Default, SMaterial& After, SDiagnostic& Error) { return migration.ReadDocument(documentRoot, *material, Default, After, Error); });
		if (comparison.Failed.has_value())
		{
			// The planning loop read the body already, so this is the emitted `.frt` read back: the conversion's own fault.
			return migration.Abort(*material, FString::Format("(the {} read failed: {})", comparison.bOldReadFailed ? "Material.Legacy" : "Document",
				DescribeReadFailure(*comparison.Failed)));
		}
		if (comparison.Difference.has_value())
		{
			return migration.Abort(*material, *comparison.Difference);
		}
		const uint32 compared = comparison.Compared;
		// Printed once the root's op is written (or the dry run's plan is complete): Report.
		migration.Report(FString::Format("  {}  {} -> {} (compared equal over {} default(s))", Context.bDryRun ? "would rename" : "renamed",
			ToDisplayText(material->MountPath), ToDisplayText(material->NewPath), compared));
		const FStringView stem = GetLegacyStem(material->MountPath);
		if (!material->Read.Name.IsEmpty() && material->Read.Name.View() != stem)
		{
			migration.Report(FString::Format("  name       {}: its name: '{}' is not its stem '{}' (dropped: nothing reads it, and the .frt is named by its "
				"stem)", ToDisplayText(material->MountPath), material->Read.Name, stem));
		}
		migration.ReportJson(json::CJsonObject().AddString("kind", "material").AddString("step", "documents.material").AddString("path", material->MountPath)
			.AddString("to", material->NewPath).AddString("guid", material->Guid.ToString()).AddUInt("compared", compared)
			.AddString("name", material->Read.Name).AddBool("nameIsStem", material->Read.Name.IsEmpty() || material->Read.Name.View() == stem)
			.AddBool("dryRun", Context.bDryRun));
	}

	// The documents of the root that reference a renamed material: their hints refreshed (the step's own pass, decision 18).
	struct SHintRewrite
	{
		FString MountPath;
		SAssetOpStep Step;
	};
	std::vector<SHintRewrite> hints;
	{
		std::vector<FString> referrers;
		for (const SLegacyMaterial* material : planned)
		{
			if (!material->Record.IsValid())
			{
				continue;
			}
			view.ForEachReferencer(material->Record, EDepFlags {}, EDepFlags::Path, [&] (const SDependencyView& Edge)
			{
				SAssetData data;
				if (!Edge.bGuidTarget || !view.GetRecord(view.GetOwner(Edge.From), data) || !IsDocumentPath(data.MountPath) || !migration.IsInOwnMounts(data.MountPath)
					|| std::find(referrers.begin(), referrers.end(), data.MountPath) != referrers.end())
				{
					return;
				}
				referrers.push_back(data.MountPath);
			});
		}
		std::sort(referrers.begin(), referrers.end(), [] (const FString& A, const FString& B) { return LessPortableThenBytes(A, B); });
		for (const FString& referrer : referrers)
		{
			SDocumentRead document;
			SDiagnostic problem;
			if (!ReadDocumentForWrite(*Context.Mounts, referrer, document, &problem))
			{
				problem.Severity = ESeverity::Warning;
				problem.Message += ": its hints to the renamed materials keep their old paths (the GUIDs still resolve)";
				migration.Out.Problems.push_back(std::move(problem));
				continue;
			}
			if (IsNewerDocument(document.Type, document.Tree.GetRoot()))
			{
				migration.Out.Problems.push_back(MakeProblem(*Context.Mounts, ESeverity::Warning, Type005, referrer, FString::Format(
					"{} was written by a newer build: its hints to the renamed materials keep their old paths", ToDisplayText(referrer))));
				continue;
			}
			CDataTreeEdit edit(document.Tree);
			if (!RefreshMaterialHints(edit, renamed))
			{
				continue;
			}
			CDataTree tree;
			SDiagnostic error;
			FString text;
			if (!edit.Finish(tree, &error) || !reflect::EmitDocument(tree, document.Route.Type, text, &error))
			{
				migration.Out.Problems.push_back(MakeProblem(*Context.Mounts, ESeverity::Warning, 0u, referrer, FString::Format(
					"{} cannot be rewritten ({}): its hints to the renamed materials keep their old paths", ToDisplayText(referrer), error.Message)));
				continue;
			}
			SAssetOpStep step = MakeWrite(referrer, text, document.Hash);
			if (!FitsOpJournalFrame(step))
			{
				// In the op it would make the writer refuse every material's Move too, on every run (DocumentWriters.h).
				migration.Out.Problems.push_back(MakeProblem(*Context.Mounts, ESeverity::Warning, 0u, referrer, DescribeTooLarge(referrer, step)
					+ ": its hints to the renamed materials keep their old paths (the GUIDs still resolve)"));
				continue;
			}
			hints.push_back({ referrer, std::move(step) });
			migration.Report(FString::Format("  {}  {} (references to renamed materials name their new paths)", Context.bDryRun ? "would refresh" : "refreshed",
				ToDisplayText(referrer)));
			migration.ReportJson(json::CJsonObject().AddString("kind", "hints").AddString("step", "documents.material").AddString("path", referrer)
				.AddBool("dryRun", Context.bDryRun));
		}
	}

	if (!planned.empty() && !Context.bDryRun)
	{
		if (Context.Writer == nullptr)
		{
			migration.Out.Error = FString::Format("migrate {}: no writer for {} (a read-only run cannot migrate)", DocumentsStep, Context.RootMountPath);
			return migration.Finish();
		}
		std::vector<SAssetMove> moves;
		std::vector<FString> paths;
		std::vector<FString> touched;
		for (const SLegacyMaterial* material : planned)
		{
			SAssetMove& move = moves.emplace_back();
			move.From = material->MountPath;
			move.To = material->NewPath;
			paths.push_back(material->MountPath);
			touched.push_back(material->MountPath);
			touched.push_back(material->NewPath);
			touched.push_back(GetMetaPath(material->MountPath));
			touched.push_back(GetMetaPath(material->NewPath));
		}
		SAssetOp op;
		std::vector<SDiagnostic> problems;
		const bool bPlanned = PlanMoveAssets(*Context.Writer, moves, op, problems);
		migration.Out.Problems.insert(migration.Out.Problems.end(), problems.begin(), problems.end());
		if (!bPlanned)
		{
			for (const FString& path : paths)
			{
				migration.Refuse(path);
			}
			return migration.Finish();
		}
		op.Verb = FString("migrate documents");
		// The canonical `.frt` where each Move puts it: the precondition is the bytes the legacy file held before the Move.
		for (const SLegacyMaterial* material : planned)
		{
			op.Steps.push_back(MakeWrite(material->NewPath, material->NewText, material->Hash));
		}
		for (SHintRewrite& hint : hints)
		{
			op.Steps.push_back(std::move(hint.Step));
			touched.push_back(hint.MountPath);
		}
		if (!migration.RunOp(std::move(op), paths, touched))
		{
			return migration.Finish();
		}
	}
	migration.PrintReports();
	migration.Out.Changed = static_cast<uint32>(planned.size() + (planned.empty() ? 0u : hints.size()));
	return migration.Finish();
}
}

#endif
