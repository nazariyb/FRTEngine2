#include "Assets/Cook/Cooker.h"

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <unordered_map>
#include <utility>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetTypes.h"
#include "Assets/ByteStream.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Cook/ChunkWriter.h"
#include "Assets/Cook/CookedRegistryWriter.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/IdLedger.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Pipeline/BuilderRegistry.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Pipeline/RecordBuildPlan.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Types/CookedLayout.h"
#include "Assets/Types/MeshTypes.h"
#include "Assets/Validation/DataValidator.h"
#include "Hash/Compression.h"
#include "Log/Log.h"
#include "Platform/BlockingFileReader.h"
#include "Platform/FileMove.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
std::filesystem::path GetCookedDir (const std::filesystem::path& Root, ETarget Target)
{
	return Root / "Local" / "Cooked" / FStringView(GetTargetDesc(Target).Name).ToPath();
}


namespace
{
// What the cook makes of a kind (M6 decision 32, M7 decision 35, M8 decision 29, M9a decision 38): converted, copied raw by the
// packager, or neither. A sub-asset's kind is its own (a texture's `variant:` is an frt.Texture, a model's `mesh:#flat` an
// frt.Mesh and its `material:` entries frt.Material).
enum class ECookKind : uint8
{
	Cooked,
	Raw,
	None,
};

[[nodiscard]] ECookKind GetCookKind (EAssetTypeIndex AssetType) noexcept
{
	switch (AssetType)
	{
		case EAssetTypeIndex::Raw:
		case EAssetTypeIndex::DataAsset:
		case EAssetTypeIndex::DataTable:
		case EAssetTypeIndex::Material:   // M7
		case EAssetTypeIndex::Texture:    // M8
		case EAssetTypeIndex::Model:      // M9a
		case EAssetTypeIndex::Mesh:       // M9a
			return ECookKind::Cooked;
		case EAssetTypeIndex::InputActionMap:   // M10
		case EAssetTypeIndex::InputAction:      // M10
			return ECookKind::Raw;
		default:
			return ECookKind::None;
	}
}

/**
 * The imports of a cooked asset's Header chunk - §11.3's SCookedImport table, what the asset references as authored (a
 * zero GUID: the asset itself) - read back from its chunk file as the package ships it (M7 decision 11), through the
 * container's one generic reader (ReadCookedContainer, Types/CookedLayout.h; M8 decisions 23 and 29), whatever its type: a
 * data container, a material's, frt.Raw's (its bulk table at 52) and a texture's (its bulk table and mip table) alike. A
 * Header that is no cooked container (no 'FRTC' magic: a test builder's) imports nothing; one of another container version
 * or byte order, or whose tables do not fit its chunk, is false with that reader's reason, as is a chunk that cannot be
 * read.
 */
bool ReadHeaderImports (const std::filesystem::path& ChunkFile, const SCookedChunkDesc& Header, std::vector<SAssetId>& Out, FString& OutError)
{
	Out.clear();
	std::vector<uint8> stored(Header.StoredSize);
	platform::CBlockingFileReader reader;
	if (!reader.Open(ChunkFile, &OutError) || (Header.StoredSize > 0u && !reader.ReadExactAt(Header.Offset, stored, &OutError)))
	{
		return false;
	}
	reader.Close();
	std::optional<std::vector<uint8>> inflated;
	if (Header.Codec == EChunkCodec::Zstd)
	{
		inflated = compression::DecompressZstd(stored, Header.RawSize);
		if (!inflated)
		{
			OutError = FString::Format("its Header's {} stored bytes are no zstd frame of {} bytes", Header.StoredSize, Header.RawSize);
			return false;
		}
	}
	const std::span<const uint8> bytes = inflated ? std::span<const uint8>(*inflated) : std::span<const uint8>(stored);
	if (bytes.size() < 4u || bytes[0] != 'F' || bytes[1] != 'R' || bytes[2] != 'T' || bytes[3] != 'C')
	{
		return true;
	}
	SCookedContainerView view;
	FString why;
	if (!ReadCookedContainer(bytes, view, why))
	{
		OutError = FString::Format("its Header is no cooked container this build reads: {}", why);
		return false;
	}
	for (uint32 i = 0u; i < view.ImportCount; ++i)
	{
		const SCookedImport import = view.GetImport(i);
		Out.push_back(SAssetId { import.Guid, import.SubId });
	}
	return true;
}

[[nodiscard]] FStringView GetAssetTypeName (EAssetTypeIndex AssetType) noexcept
{
	return CAssetTypeRegistry::Get().Get(AssetType).Name;
}

/**
 * Why the cook has nothing of Sub, a sub-asset of a cooked kind that is no member of the cook set because nothing builds it
 * (M8 decision 29), as COOK001 says it; Owner is its file's record, View the cook's registry view. A glTF material Assimp does
 * not import (flagged NoBuild by Analyze, M9a decision 10) is said from any file, its own included (step 4). A model's
 * external `image:` entry has no build: its image file has a texture record of its own, which a reference names instead
 * (M9a decision 14; M9c decision 48), so the text names that file - the target of the entry's Build | Path edge, the
 * record it resolves to or the path Analyze wrote. A model's `image:` entry without such an edge is an embedded image no
 * built material uses, or one that is no PNG or JPEG, which no texture builds from whatever uses it (an Embedded one has a
 * build and is cooked, M9c decisions 45, 46), or a file no importer claims (the model's companion): the registry does not
 * tell these apart, so the text names all three. A model's glTF-native `mesh:<name>` entry is built only under `Hierarchy: Preserve`: under Flatten the
 * model's one built mesh is `mesh:#flat` (decision 9). Any other such sub-asset gets the generic reason.
 */
[[nodiscard]] FString DescribeUnbuiltSubAsset (const CRegistryView& View, const SAssetData& Owner, const SAssetData& Sub)
{
	const FStringView label = Sub.Name;
	if (HasAnyFlags(Sub.Flags, ERecordFlags::NoBuild))
	{
		return FString::Format("{} is used by no mesh Assimp imports", label);
	}
	if (Owner.AssetType == EAssetTypeIndex::Model && label.StartsWith("image:"))
	{
		FString file;
		View.ForEachDependency(Sub.Record, EDepFlags::Build | EDepFlags::Path, EDepFlags {}, [&] (const SDependencyView& Edge)
		{
			SAssetData target;
			if (file.IsEmpty())
			{
				file = Edge.To.IsValid() && View.GetRecord(Edge.To, target) ? target.MountPath : FString(Edge.TargetPath);
			}
		});
		if (!file.IsEmpty())
		{
			return FString::Format("reference the image file {} (its texture record)", file);
		}
		return FString::Format("{} has no build: an image embedded in the model that no built material uses or that is no PNG or JPEG, or a "
			"file no importer claims", label);
	}
	if (Owner.AssetType == EAssetTypeIndex::Model && label.StartsWith("mesh:") && label != FStringView(FlatMeshLabel))
	{
		return FString::Format("{} is built only under Hierarchy: Preserve", label);
	}
	return "a sub-asset of a cooked kind that nothing builds, so the cook has nothing of it";
}

[[nodiscard]] bool LessBytes (FStringView A, FStringView B) noexcept
{
	return binary::CompareBytes(A, B) < 0;
}

// A provenance as explain prints it: "Config/Assets.yml:4 (rule 2)", the meta, or "default".
[[nodiscard]] FString FormatSource (const SProvenance* Source)
{
	if (Source == nullptr || Source->File.IsEmpty())
	{
		return "default";
	}
	FString text = Source->File;
	if (Source->Line > 0u)
	{
		text.AppendFormat(":{}", Source->Line);
	}
	if (Source->RuleIndex >= 0)
	{
		text.AppendFormat(" (rule {})", Source->RuleIndex + 1);
	}
	return text;
}

[[nodiscard]] SDiagnostic MakeProblem (uint32 Code, FStringView Subject, FStringView Message, FStringView FieldPath = {})
{
	SDiagnostic diagnostic;
	diagnostic.Severity = ESeverity::Error;
	diagnostic.Code = Code;
	diagnostic.Subject = FString(Subject);
	diagnostic.FieldPath = FString(FieldPath);
	diagnostic.Message = FString(Message);
	return diagnostic;
}

// A file's cook rule for the cook's target: the rule files with that target's Targets: blocks, then its meta (importer
// default < rules < meta, as explain resolves them), with the provenance of the rule. Its Chunk: is not read: cook v0
// cooks everything into chunk 0 (decision 32; chunks are M12's paks).
struct SCookRule
{
	ECookRule Rule = ECookRule::Auto;
	FString Source;
};

class CCookRules
{
public:
	CCookRules (const CMountTable& InMounts, const CRegistryView& InView, ETarget Target)
		: Mounts(InMounts)
		, View(InView)
		, Rules(InMounts, SRulesOptions { FString(GetTargetDesc(Target).Name) })
	{}

	const SCookRule& Get (const SAssetData& Data)
	{
		if (const auto it = Cache.find(Data.MountPath); it != Cache.end())
		{
			return it->second;
		}
		SFileFacts facts;
		facts.Type = Data.Type;
		SMetaParseResult meta;
		if (ReadMeta(Data.MountPath, meta) && meta.State == EMetaParseState::Ok)
		{
			facts.Meta = &meta.Meta;
		}
		const std::shared_ptr<const SScanScope>& scope = GetScope(GetMountPathParent(Data.MountPath));
		SCookRule rule;
		if (scope)
		{
			const SEffectiveFileSettings settings = Rules.ResolveFile(*scope, Data.MountPath, facts, true);
			rule.Rule = settings.CookRule;
			const SProvenance* source = nullptr;
			for (const auto& [field, provenance] : settings.Provenance)
			{
				if (field == "Cook")
				{
					source = &provenance;
				}
			}
			rule.Source = FormatSource(source);
		}
		else
		{
			rule.Source = "default";
		}
		return Cache.emplace(Data.MountPath, std::move(rule)).first->second;
	}

	// A validator result's severity as `validate` gives it (Validation: lists, the deepest rule file first): those of its
	// subject's folder (a row's is its table's), of the project's root for an empty subject, where `validate` shows it.
	void ApplyValidation (SDiagnostic& Result)
	{
		const FStringView subject = Result.Subject.IsEmpty() ? UnheldResultRoot.View() : Result.Subject.View();
		const FStringView parent = GetMountPathParent(subject);
		if (const std::shared_ptr<const SScanScope>& scope = GetScope(parent.IsEmpty() ? subject : parent))
		{
			Rules.ApplyValidation(*scope, Result);
		}
	}

private:
	const std::shared_ptr<const SScanScope>& GetScope (FStringView Folder)
	{
		std::shared_ptr<const SScanScope>& scope = Scopes[FString(Folder)];
		if (!scope)
		{
			std::vector<SDiagnostic> diagnostics;
			scope = Rules.OpenFolderScope(Folder, diagnostics);
		}
		return scope;
	}

	[[nodiscard]] static FString GetUnheldResultRoot (const CMountTable& Mounts)
	{
		const std::span<const SMount> mounts = Mounts.GetMounts();
		const auto project = std::find_if(mounts.begin(), mounts.end(), [] (const SMount& Mount) { return Mount.Kind == EMountKind::Project; });
		return project != mounts.end() ? project->GetRootMountPath() : mounts.empty() ? FString("/Project") : mounts.front().GetRootMountPath();
	}

	bool ReadMeta (FStringView MountPath, SMetaParseResult& Out) const
	{
		const std::optional<uint32> row = View.FindFile(GetMetaPath(MountPath));
		SFileData file;
		if (!row || !View.GetFile(*row, file) || file.Class != EFileClass::Meta)
		{
			return false;
		}
		const std::optional<std::filesystem::path> path = Mounts.FromMountPath(file.MountPath);
		if (!path)
		{
			return false;
		}
		const std::optional<FString> text = platform::ReadFileText(*path, ETextFileEncoding::Raw);
		if (!text)
		{
			return false;
		}
		ParseMeta(text->View(), Out);
		return true;
	}

	const CMountTable& Mounts;
	const CRegistryView& View;
	CRulesEngine Rules;
	FString UnheldResultRoot = GetUnheldResultRoot(Mounts);
	std::unordered_map<FString, std::shared_ptr<const SScanScope>> Scopes;
	std::unordered_map<FString, SCookRule> Cache;
};

// The builds a file record's importer names (GetImporterBuilds over the record as its plan describes it: its type, flags
// and sub-entries; GetRecordBuildPlan, M9c decision 37), with that importer's name; nullopt for an importer this build does
// not have (an unknown name, or a row without an implementation), which decides nothing here: the build service fails a
// main asset of it (BUILD001).
struct SRecordBuilds
{
	FStringView Importer;
	std::vector<SBuildRequest> Builds;
};

std::optional<SRecordBuilds> GetRecordBuilds (const CRegistryView& View, SRecordId Record, const SAssetData& Data)
{
	SRecordBuildPlan plan;
	if (!GetRecordBuildPlan(View, Record, Data, plan))
	{
		return std::nullopt;
	}
	SRecordBuilds out;
	out.Importer = plan.Importer->Name;
	out.Builds = std::move(plan.Builds);
	return out;
}

/**
 * M9c decisions 37 and 41: why the record of a tool importer has no build on this machine (its plan's bNoBuild for an
 * ImporterUnavailable record: the tool is missing, or available again and the record not analyzed again yet), as IMP010's
 * text without its code; nullopt for any other record - one with a plan, or one whose importer has no implementation in this
 * build (its build fails as BUILD001 with that reason, as before M9c).
 */
[[nodiscard]] std::optional<FString> DescribeImporterUnavailable (const CRegistryView& View, SRecordId Record, const SAssetData& Data)
{
	SRecordBuildPlan plan;
	if (GetRecordBuildPlan(View, Record, Data, plan) || !plan.bNoBuild || plan.Importer == nullptr || GetExternalTool(*plan.Importer).IsEmpty())
	{
		return std::nullopt;
	}
	const FString prefix = FString::Format("{}: ", FormatDiagnosticCode(Imp010));
	return plan.Failure.StartsWith(prefix.View()) ? FString(plan.Failure.View().RightChop(prefix.Len())) : std::move(plan.Failure);
}

// The build of SubId (0: the main asset) among Builds: the first request for it, as the build service's plan takes it.
[[nodiscard]] const SBuildRequest* FindBuild (std::span<const SBuildRequest> Builds, uint64 SubId) noexcept
{
	const auto request = std::find_if(Builds.begin(), Builds.end(), [SubId] (const SBuildRequest& Build) { return Build.SubId == SubId; });
	return request != Builds.end() ? &*request : nullptr;
}

// Why the cook leaves out an asset of a kind it converts for want of a build, or nullopt:
// - its importer names no build for it, so it is never built and there is nothing to cook (bTarget false). That is a
//   `.frtmat.yml` (Material.Legacy names none since M7's piece C7d): in a root whose ledger records documents.material
//   such a stray is MIG002, a warning, which fails no cook (M7 decisions 20 and 35), so it is excluded here rather than
//   failed as a build; a cooked asset that references it is COOK001 with this reason. It is the part of
//   CBuildService::HasBuild false that an importer this build has decides, over the same record as its plan describes
//   it. Only a main asset is excluded this way: a sub-asset with no build is no member of the cook set at all (decision 29);
// - §11.1 v1's target exclusion: the builder its importer names needs an RHI and the target has none (bTarget true), the
//   other part of HasBuild false (a texture and its variants for Win64-Headless, M8 decision 29).
struct SBuildExclusion
{
	FString Reason;
	bool bTarget = false;
};

std::optional<SBuildExclusion> FindBuildExclusion (const SRecordBuilds& Builds, const SBuildRequest* Request, ETarget Target)
{
	if (Request == nullptr)
	{
		return SBuildExclusion { FString::Format("its importer {} names no build for it, so it is never built", Builds.Importer), false };
	}
	if (FStringView(GetTargetDesc(Target).Rhi) != "None")
	{
		return std::nullopt;
	}
	const std::optional<SRegisteredBuilder> builder = CBuilderRegistry::Get().Find(Request->Builder);
	if (builder && builder->Builder != nullptr && builder->Builder->GetInfo().bNeedsRhi)
	{
		return SBuildExclusion { FString::Format("the {} builder needs an RHI, and target {} has none", builder->Builder->GetInfo().Name,
			GetTargetDesc(Target).Name), true };
	}
	return std::nullopt;
}

[[nodiscard]] SBuildServiceCounters Subtract (const SBuildServiceCounters& After, const SBuildServiceCounters& Before) noexcept
{
	SBuildServiceCounters out;
	out.Steps = After.Steps - Before.Steps;
	out.Builds = After.Builds - Before.Builds;
	out.StateHits = After.StateHits - Before.StateHits;
	out.WorkerStateHits = After.WorkerStateHits - Before.WorkerStateHits;
	out.DdcHits = After.DdcHits - Before.DdcHits;
	out.Restarts = After.Restarts - Before.Restarts;
	out.Misses = After.Misses - Before.Misses;
	out.TransientBuilds = After.TransientBuilds - Before.TransientBuilds;
	out.Failed = After.Failed - Before.Failed;
	out.CrashedRefusals = After.CrashedRefusals - Before.CrashedRefusals;
	out.VerifyChecks = After.VerifyChecks - Before.VerifyChecks;
	out.VerifyMismatches = After.VerifyMismatches - Before.VerifyMismatches;
	out.DeterminismChecks = After.DeterminismChecks - Before.DeterminismChecks;
	out.DeterminismMismatches = After.DeterminismMismatches - Before.DeterminismMismatches;
	out.StateAppends = After.StateAppends - Before.StateAppends;
	out.JournalAppends = After.JournalAppends - Before.JournalAppends;
	out.Publications = After.Publications - Before.Publications;
	out.Translated = After.Translated - Before.Translated;   // M9a decision 12: the cook summary's translated (decision 38)
	return out;
}

std::filesystem::path WithSuffix (const std::filesystem::path& Path, FStringView Suffix)
{
	std::filesystem::path out = Path;
	out += Suffix.ToPath();
	return out;
}

// Whether anything is at Path. The cook's directories are looked at, moved and deleted through the file layer alone, which
// takes paths of any length: its chunk files pass MAX_PATH from a project root of about 190 characters, where
// std::filesystem (no longPathAware manifest) can no longer delete them.
[[nodiscard]] bool Exists (const std::filesystem::path& Path)
{
	return platform::Stat(Path).has_value();
}

// One cooked asset as the cook carries it.
struct SCookAsset
{
	SRecordId Record;
	SAssetData Data;
	SCookRule Rule;
	FString Instigator;
	std::vector<std::pair<SAssetId64, bool>> HardDependencies;
	EEnsureResult Build = EEnsureResult::Building;
	SChunkFileResult Chunks;
};

// The failures, with --keep-going's rule: keep collecting, or stop at the first.
class CProblems
{
public:
	explicit CProblems (bool bInKeepGoing, std::vector<SDiagnostic>& InOut)
		: bKeepGoing(bInKeepGoing)
		, Out(InOut)
	{}

	void Add (SDiagnostic Problem)
	{
		if (bKeepGoing || Out.empty())
		{
			Out.push_back(std::move(Problem));
		}
	}

	// The cook stops here: a failure without --keep-going.
	[[nodiscard]] bool ShouldStop () const noexcept { return !bKeepGoing && !Out.empty(); }
	[[nodiscard]] bool Any () const noexcept { return !Out.empty(); }

private:
	bool bKeepGoing = false;
	std::vector<SDiagnostic>& Out;
};
}


SCookResult RunCook (const SCookDesc& Desc)
{
	SCookResult result;
	CProblems problems(Desc.Options.bKeepGoing, result.Problems);
	if (Desc.Registry == nullptr || Desc.Service == nullptr || Desc.OutputDir.empty())
	{
		problems.Add(MakeProblem(0u, {}, "the cook needs a registry, a build service and an output directory"));
		return result;
	}
	const SCookOptions& options = Desc.Options;
	CBuildService& service = *Desc.Service;
	const ETarget target = service.GetTarget();
	const FStringView targetName = GetTargetDesc(target).Name;
	const SBuildServiceCounters before = service.GetCounters();
	const uint64 importsBefore = GetModelImportsCount();
	const std::shared_ptr<const CRegistryView> viewHold = Desc.Registry->Acquire();
	const CRegistryView& view = *viewHold;
	const SRegistryTables& tables = GetTables(view);
	CCookRules rules(Desc.Registry->GetMounts(), view, target);
	result.Report.Target = FString(targetName);
	result.Report.bDevelopmentContent = options.bDevelopmentContent;
	const auto finish = [&] () -> SCookResult&&
	{
		result.Builds = Subtract(service.GetCounters(), before);
		result.Imports = GetModelImportsCount() - importsBefore;
		result.bSucceeded = !problems.Any();
		return std::move(result);
	};
	const auto moveDirectory = [&options] (const std::filesystem::path& From, const std::filesystem::path& To, FString* OutError)
	{
		return options.MoveForTest != nullptr ? options.MoveForTest(From, To, OutError) : platform::MoveFileNoReplace(From, To, OutError);
	};

	// 0. A cook that ended between its two moves (step 11: a crash, a restore that failed) left the last good cook only in
	// <Target>.old. It goes back first, so <Target> holds the last good cook whatever this one does.
	const std::filesystem::path old = WithSuffix(Desc.OutputDir, ".old");
	{
		if (!Exists(Desc.OutputDir) && Exists(old))
		{
			FString error;
			if (!moveDirectory(old, Desc.OutputDir, &error))
			{
				problems.Add(MakeProblem(0u, FString::FromPath(old), FString::Format("the last good cook cannot be moved back to {}: {}",
					FString::FromPath(Desc.OutputDir), error)));
				return finish();
			}
		}
	}

	// 1. The cook set: every included record of a kind the cook converts, less the excluded ones (decision 32), and every
	// sub-asset of such a kind that its importer names a build for (M8 decision 29: a texture's `variant:` sub-assets; M9a
	// decision 38: a model's `mesh:#flat` and the `material:` entries Assimp imports), whatever its file's kind; a sub-asset
	// follows its file's cook rule and flags.
	std::vector<SRecordId> records;
	view.ForEachRecord([&records] (SRecordId Record) { records.push_back(Record); });
	std::vector<SCookAsset> assets;
	std::unordered_map<uint64, FString> excluded;   // id -> why it is not cooked (target-excluded ones start "target:")
	// The files whose main asset is target-excluded: the target needs none of them in any form, so CookedSources.txt lists
	// them with the converted ones and the packager copies none of them raw (a Win64-Headless package ships no image,
	// decision 34). A target-excluded sub-asset alone lists no file: its file's main asset decides (step 10).
	std::vector<SRecordId> targetExcludedFiles;
	for (const SRecordId record : records)
	{
		SAssetData file;
		if (!view.GetRecord(record, file))
		{
			continue;
		}
		// Its members the cook may convert: the file's record when its kind is one, then its sub-assets of such a kind.
		std::vector<SAssetData> members;
		if (GetCookKind(file.AssetType) == ECookKind::Cooked)
		{
			members.push_back(file);
		}
		view.ForEachSubEntry(record, [&] (SRecordId Sub)
		{
			SAssetData sub;
			if (view.GetRecord(Sub, sub) && GetCookKind(sub.AssetType) == ECookKind::Cooked)
			{
				members.push_back(std::move(sub));
			}
		});
		if (members.empty())
		{
			continue;
		}
		const std::optional<SRecordBuilds> builds = GetRecordBuilds(view, record, file);
		const SCookRule* fileRule = nullptr;   // read once, for the first member that gets that far
		for (SAssetData& data : members)
		{
			const bool bSub = data.Record.IsSubEntry();
			const SBuildRequest* const request = builds ? FindBuild(builds->Builds, data.Id.SubId) : nullptr;
			if (bSub && request == nullptr)
			{
				continue;   // a sub-asset nothing builds (a glTF's image: and mesh:<name> entries): a reference to it is COOK001 (step 4)
			}
			const auto exclude = [&] (FString Reason, bool bTarget)
			{
				result.Report.Excluded.push_back(SCookReportExcluded { data.MountPath, FString(GetAssetTypeName(data.AssetType)), Reason });
				excluded.emplace(data.Id64.Value, bTarget ? "target:" + Reason : std::move(Reason));
				if (bTarget && !data.Record.IsSubEntry())
				{
					targetExcludedFiles.push_back(record);
				}
			};
			if (HasAnyFlags(data.Flags, ERecordFlags::EditorOnly) || HasAnyFlags(file.Flags, ERecordFlags::EditorOnly))
			{
				exclude("an EditorOnly record", false);
				continue;
			}
			if (HasAnyFlags(data.Flags, ERecordFlags::TypeExcluded) || HasAnyFlags(file.Flags, ERecordFlags::TypeExcluded))
			{
				exclude("its type is excluded (Types.Exclude)", false);
				continue;
			}
			if (fileRule == nullptr)
			{
				fileRule = &rules.Get(file);
			}
			const SCookRule& rule = *fileRule;
			if (rule.Rule == ECookRule::Never || rule.Rule == ECookRule::EditorOnly
				|| (rule.Rule == ECookRule::DevelopmentOnly && !options.bDevelopmentContent))
			{
				exclude(FString::Format("Cook: {} ({}){}", enum_::ToString(rule.Rule), rule.Source,
					rule.Rule == ECookRule::DevelopmentOnly ? "; --development-content cooks it" : ""), false);
				continue;
			}
			if (builds)
			{
				if (std::optional<SBuildExclusion> why = FindBuildExclusion(*builds, request, target))
				{
					exclude(std::move(why->Reason), why->bTarget);
					continue;
				}
			}
			else if (std::optional<FString> why = DescribeImporterUnavailable(view, record, file))
			{
				// M9c decision 41: a cook-set member whose tool is missing on this machine (an ImporterUnavailable record of a
				// tool importer) has no build here, so the cook fails as for BUILD001 - with IMP010, an error for a cook-set member
				// whatever severity the editor shows it at.
				problems.Add(MakeProblem(Imp010, data.MountPath, *why));
				continue;
			}
			SCookAsset& asset = assets.emplace_back();
			asset.Record = data.Record;
			asset.Data = std::move(data);
			asset.Rule = rule;
			asset.Instigator = rule.Rule == ECookRule::Always ? FString::Format("Always ({})", rule.Source)
				: rule.Rule == ECookRule::DevelopmentOnly ? FString("DevelopmentOnly (--development-content)") : FString("AllIncluded");
		}
	}
	std::sort(assets.begin(), assets.end(), [] (const SCookAsset& A, const SCookAsset& B)
	{
		return LessBytes(A.Data.MountPath.View(), B.Data.MountPath.View());
	});

	// 2. COOK002: one id for two records.
	std::unordered_map<uint64, uint32> byId;
	for (uint32 i = 0u; i < assets.size(); ++i)
	{
		const SAssetData& data = assets[i].Data;
		if (const auto [it, bAdded] = byId.emplace(data.Id64.Value, i); !bAdded)
		{
			problems.Add(MakeProblem(Cook002, data.MountPath, FString::Format("{} and {} have one SAssetId64 {:016x}", assets[it->second].Data.MountPath,
				data.MountPath, data.Id64.Value)));
		}
	}

	// 3. The cooked records' error-severity problems: layers 1-2, then the validators (layer 3, DATA010). A sub-asset's are its
	// file's (the registry keeps them on the file's record), each file's once.
	{
		std::unordered_map<uint32, bool> files;
		for (const SCookAsset& asset : assets)
		{
			const SRecordId file = asset.Record.IsSubEntry() ? view.GetOwner(asset.Record) : asset.Record;
			if (!files.emplace(file.Value, true).second)
			{
				continue;
			}
			view.ForEachDiagnostic(file, [&] (const SDiagnostic& Diagnostic)
			{
				if (Diagnostic.Severity == ESeverity::Error)
				{
					problems.Add(Diagnostic);
				}
			});
		}
	}
	// Whichever record carries it: a result about several records is reported on one of them, which may be one the cook
	// leaves out while the others are cooked, and one about an id the registry does not hold on none (an empty Subject).
	// Its folder's Validation: severity first, as `validate` and the registry (layers 1-2) apply theirs.
	(void)RunDataValidators(view, [&] (const SDiagnostic& Diagnostic)
	{
		SDiagnostic problem = Diagnostic;
		rules.ApplyValidation(problem);
		if (problem.Severity == ESeverity::Error)
		{
			problems.Add(std::move(problem));
		}
	});

	// 4. The closure (§11.2): every edge the cook follows must reach a cooked, target-excluded or raw-copied asset. An edge to a
	// sub-asset of a cooked kind needs that sub-asset itself cooked (or target-excluded): one nothing builds is COOK001 with
	// why (DescribeUnbuiltSubAsset: M8 decision 29; M9a decisions 9, 14 and M9c decision 48: a glTF's external image:
	// entries, which name their file, its embedded ones no built material uses or that are no PNG or JPEG, and its
	// glTF-native mesh: entries; M9a
	// decision 10: a glTF material Assimp does not import, from its own file too); a row edge needs its table. A Header's
	// imports that no edge of its asset reaches (a material's through its base:) are step 8's.
	// An edge inside its own file is not judged here (a sibling is cooked with its file; step 8 judges a Header's imports of
	// its own file), but a Hard one whose target is cooked is a hard dependency all the same (the G1 amendment, orchestrator
	// decision O21): a glTF record declares Hard edges to its mesh:#flat, to each material Assimp imports and to
	// material:#default (Model.Gltf's Analyze, AddOwnSubAssetEdge), so HARDDEPS pins what the Model builder imports, as the
	// dev catalog's ForEachHardDependency does (§8.5 step 1). A SubAssets.Remap edge is Hard only where it replaces such a
	// material's own edge (its target is imported in that material's place); a Remap of the mesh or of a material Assimp
	// does not import is Declared alone and pins nothing, in dev and in a package.
	// An asset record's dependencies are every edge of its file (RegistryView.h). One that a sub-entry declares which is a cook
	// member itself - a model's `material:` sub-asset, whose SubAssets.Remap edge it is (M9a decision 16) - is that sub-asset's
	// to judge: the file's main asset still counts it among its hard dependencies (its Header imports the Remap target), but
	// reports nothing of it, so each edge is said once, on the sub-asset that declares it.
	for (SCookAsset& asset : assets)
	{
		const FString& from = asset.Data.MountPath;
		const SRecordId fromFile = asset.Record.IsSubEntry() ? view.GetOwner(asset.Record) : asset.Record;
		view.ForEachDependency(asset.Record, EDepFlags {}, EDepFlags::EditorOnly | EDepFlags::Build, [&] (const SDependencyView& Edge)
		{
			if (Edge.bCompanion)
			{
				return;
			}
			bool bJudgedBySub = false;
			if (!asset.Record.IsSubEntry() && Edge.FromSub != 0u && Edge.From.IsSubEntry())
			{
				SAssetData declaring;
				bJudgedBySub = view.GetRecord(Edge.From, declaring) && byId.contains(declaring.Id64.Value);
			}
			const FStringView field = Edge.FieldPath;
			const auto cook001 = [&] (FStringView Target, FStringView Reason)
			{
				if (!bJudgedBySub)
				{
					problems.Add(MakeProblem(Cook001, from, FString::Format("{} → {}{}{} → {}: {}", asset.Instigator, from, field.IsEmpty() ? "" : ".",
						field, Target, Reason), field));
				}
			};
			if (HasAnyFlags(Edge.Flags, EDepFlags::Unresolved) || !Edge.To.IsValid())
			{
				cook001(Edge.TargetPath, Edge.bAmbiguous ? "names several files (PATH001)" : "resolves to nothing");
				return;
			}
			SAssetData to;
			if (!view.GetRecord(Edge.To, to))
			{
				cook001(Edge.TargetPath, "resolves to nothing");
				return;
			}
			// A glTF material Assimp does not import (NoBuild, M9a decision 10) has no build, so the cook has nothing of it: a
			// reference to it is COOK001 from any file, its own included - the own-file rule below assumes a sibling is cooked
			// with its file, and a SubAssets.Remap naming a sibling material (`$asset: <the model's GUID>`) is such an edge.
			const bool bRow = HasAnyFlags(Edge.Flags, EDepFlags::Row);
			const SRecordId owner = Edge.To.IsSubEntry() ? view.GetOwner(Edge.To) : Edge.To;
			SAssetData ownerData;
			if (!view.GetRecord(owner, ownerData))
			{
				cook001(to.MountPath, "resolves to nothing");
				return;
			}
			if (Edge.To.IsSubEntry() && HasAnyFlags(to.Flags, ERecordFlags::NoBuild))
			{
				cook001(to.MountPath, DescribeUnbuiltSubAsset(view, ownerData, to));
				return;
			}
			if (owner == fromFile)
			{
				// A reference inside its own file, not judged here (above). A Hard (or Schemaless) one to a cooked sibling - a
				// model's import of its mesh:#flat or of a material it builds, a SubAssets.Remap naming a sibling material in
				// an imported one's place - is a hard dependency all the same, so a package's request of the model pins what
				// dev's does. A row edge names its own table; a sibling the cook leaves out adds none (step 8 judges the import).
				if (!bRow && HasAnyFlags(Edge.Flags, EDepFlags::Hard | EDepFlags::Schemaless) && to.Id64 != asset.Data.Id64 && byId.contains(to.Id64.Value))
				{
					asset.HardDependencies.emplace_back(to.Id64, false);
				}
				return;
			}
			// A row edge's dependency is its table; any other edge's is what it names (a model's mesh is a Mesh, a texture's
			// variant a Texture).
			const SAssetData& dependency = bRow ? ownerData : to;
			switch (GetCookKind(dependency.AssetType))
			{
				case ECookKind::Raw:
					if (!bJudgedBySub)
					{
						result.Report.Raw.push_back(SCookReportRaw { to.MountPath, FString(GetAssetTypeName(dependency.AssetType)), from, FString(field) });
					}
					return;
				case ECookKind::None:
					cook001(to.MountPath, FString::Format("{} has no cooked form", GetAssetTypeName(dependency.AssetType)));
					return;
				case ECookKind::Cooked:
					break;
			}
			const bool bSubAsset = Edge.To.IsSubEntry() && !bRow;
			if (byId.contains(dependency.Id64.Value))
			{
				if (HasAnyFlags(Edge.Flags, EDepFlags::Hard | EDepFlags::Schemaless))
				{
					asset.HardDependencies.emplace_back(dependency.Id64, bRow);
				}
				return;
			}
			const auto it = excluded.find(dependency.Id64.Value);
			if (it != excluded.end() && it->second.View().StartsWith("target:"))
			{
				return;   // target-excluded: satisfied (§11.1)
			}
			cook001(to.MountPath, it != excluded.end() ? it->second : bSubAsset ? DescribeUnbuiltSubAsset(view, ownerData, to) : FString("is not cooked"));
		});
		std::sort(asset.HardDependencies.begin(), asset.HardDependencies.end(), [] (const auto& A, const auto& B)
		{
			return A.first.Value != B.first.Value ? A.first.Value < B.first.Value : A.second < B.second;
		});
		asset.HardDependencies.erase(std::unique(asset.HardDependencies.begin(), asset.HardDependencies.end(), [] (const auto& A, const auto& B)
		{
			return A.first == B.first;
		}), asset.HardDependencies.end());
	}

	// 5. PATHS, and COOK002 among the paths the cooked registry keys by hash. A path answers in a package as dev's FindByPath
	// answers it (decision 4): a cooked record's own path goes in unless another live record's path equals it under the fold
	// (PATH001 in dev, where nothing resolves); one of its FormerPaths goes in only where dev resolves it to this record - no
	// live record is at that path now (a file at an old path takes it over) and, of the records that list it, this one's
	// file comes first in CompareFileOrder (FindRecordRowsByFormerPath's pick). So no text goes to two records, and two
	// paths with one hash are two different texts: a real collision, COOK002. A cooked sub-asset (decision 29) gets
	// "<path>#<label>" for each path of its file by the same rules, as dev's FindByPath splits a sub-asset's path at its '#'
	// and resolves the file part first.
	uint64 (*const hashPath) (FStringView) = options.PathHashForTest != nullptr ? options.PathHashForTest : &cooked_registry::HashCookedText;
	std::vector<std::vector<FString>> paths(assets.size());
	// Each PATHS key -> (the index of the record it goes to, the path): a cooked asset's index into assets, a raw record's
	// assets.size() + its index (step 8 adds those).
	std::unordered_map<uint64, std::pair<uint32, FString>> byHash;
	{
		for (uint32 i = 0u; i < assets.size(); ++i)
		{
			const SCookAsset& asset = assets[i];
			const bool bSub = asset.Record.IsSubEntry();
			const SRecordId fileRecord = bSub ? view.GetOwner(asset.Record) : asset.Record;
			SAssetData file;
			const FStringView filePath = !bSub ? asset.Data.MountPath.View() : view.GetRecord(fileRecord, file) ? file.MountPath.View() : FStringView();
			const auto add = [&] (FStringView Path)
			{
				paths[i].push_back(bSub ? FString::Format("{}#{}", Path, asset.Data.Name) : FString(Path));
			};
			uint32 row = InvalidRow;
			if (!filePath.IsEmpty() && FindRecordRowsPortable(tables, filePath, row) <= 1u)
			{
				add(filePath);
			}
			view.ForEachFormerPath(fileRecord, [&] (FStringView Former)
			{
				uint32 owner = InvalidRow;
				if (FindRecordRowsPortable(tables, Former, owner) == 0u
					&& FindRecordRowsByFormerPath(tables, Former, HashPortable(Former), owner) > 0u && owner == fileRecord.Value)
				{
					add(Former);
				}
			});
			for (const FString& path : paths[i])
			{
				const uint64 key = hashPath(path.View());
				const auto [it, bAdded] = byHash.emplace(key, std::pair(i, path));
				if (!bAdded && it->second.first != i)
				{
					problems.Add(MakeProblem(Cook002, asset.Data.MountPath, FString::Format("the paths {} ({}) and {} ({}) have one hash {:016x}",
						it->second.second, assets[it->second.first].Data.MountPath, path, asset.Data.MountPath, key)));
				}
			}
		}
	}
	if (problems.ShouldStop())
	{
		return finish();
	}

	// 6. Builds, side by side on the workers, behind everything interactive.
	for (SCookAsset& asset : assets)
	{
		asset.Build = service.Ensure(asset.Data.Id64, EBuildPriority::Cook);
	}
	(void)service.PumpUntil([&] ()
	{
		bool bDone = true;
		for (SCookAsset& asset : assets)
		{
			if (asset.Build == EEnsureResult::Building)
			{
				asset.Build = service.Ensure(asset.Data.Id64, EBuildPriority::Cook);
				bDone = bDone && asset.Build != EEnsureResult::Building;
			}
		}
		return bDone;
	}, options.BuildWaitSeconds);
	// Each failed step is BUILD001 with the step's failure text: a builder's (its own diagnostics, codes included) or the
	// scheduler's, which ran no builder ("cycle: A:<id> -> ...", "needs 'A:<id>', and there is no build step for it").
	for (SCookAsset& asset : assets)
	{
		FString why;
		if (asset.Build != EEnsureResult::Ready)
		{
			if (!service.GetFailure(asset.Data.Id64, why))
			{
				why = asset.Build == EEnsureResult::Building ? FString("it did not finish") : FString("it failed");
			}
			problems.Add(MakeProblem(Build001, asset.Data.MountPath, FString::Format("its build failed: {}", why)));
		}
		else if (service.GetFailure(asset.Data.Id64, why))
		{
			// Decision 54: a step that fails now keeps its last good output in service (Ensure answers Ready), which no longer
			// matches the source. An editor may load it; a package must not ship it.
			asset.Build = EEnsureResult::Failed;
			problems.Add(MakeProblem(Build001, asset.Data.MountPath, FString::Format("its build failed: {} (the last good output it keeps in "
				"service is not cooked)", why)));
		}
	}
	if (problems.ShouldStop())
	{
		return finish();
	}

	// 7. The chunk files, into <Target>.tmp.
	const std::filesystem::path temp = WithSuffix(Desc.OutputDir, ".tmp");
	const std::filesystem::path contentDir = temp / "Content";
	{
		FString error;
		if (!platform::RemoveTree(temp, &error))
		{
			problems.Add(MakeProblem(0u, FString::FromPath(temp), FString::Format("the previous cook's temporary directory cannot be removed: {}",
				error)));
			return finish();
		}
	}
	// A failed cook deletes its <Target>.tmp. One that stays is said, never passed over: the next cook stops at it above.
	const auto removeTemp = [&temp] ()
	{
		FString error;
		if (!platform::RemoveTree(temp, &error))
		{
			log::Warning(log::Assets, "the failed cook's temporary directory {} stays, and the next cook has to remove it: {}",
				FString::FromPath(temp), error);
		}
	};
	const std::filesystem::path ddcRoot = service.GetDdc().GetRoot();
	for (SCookAsset& asset : assets)
	{
		if (asset.Build != EEnsureResult::Ready)
		{
			continue;
		}
		const std::filesystem::path chunkFile = contentDir / GetLooseChunkPath(asset.Data.Id64).ToPath();
		std::optional<FString> rebuildFailure;   // why the rebuild after a DDC miss failed
		for (uint32 attempt = 0u; attempt < 2u; ++attempt)
		{
			const std::optional<std::vector<SDdcValueLocation>> locations = service.GetLocations(asset.Data.Id64);
			if (!locations)
			{
				FString why;
				(void)service.GetFailure(asset.Data.Id64, why);
				asset.Chunks.Error = FString::Format("its build ran in memory only (a VCS001 CRLF source, a Transient builder), so the DDC holds "
					"nothing to cook{}{}", why.IsEmpty() ? "" : ": ", why);
				break;
			}
			std::vector<SChunkCopy> copies;
			for (uint32 c = 0u; c < locations->size(); ++c)
			{
				const SDdcValueLocation& location = (*locations)[c];
				SChunkCopy& copy = copies.emplace_back();
				copy.File = ddcRoot / location.File.ToPath();
				copy.Offset = location.Offset;
				copy.StoredSize = location.StoredSize;
				copy.RawSize = location.RawSize;
				copy.Codec = location.Codec;
				copy.RawHash = location.RawHash;
				copy.Kind = c == 0u ? EIoChunkKind::Header
					: asset.Data.AssetType == EAssetTypeIndex::Raw && c == 1u ? EIoChunkKind::Raw : EIoChunkKind::Bulk;
			}
			asset.Chunks = WriteLooseChunkFile(chunkFile, copies);
			if (asset.Chunks.bWritten || asset.Chunks.FailedChunk == ~0u || attempt > 0u)
			{
				break;
			}
			// A DDC miss (decision 36): the service deletes the record and rebuilds; the copy is tried once more.
			++result.Retried;
			(void)service.ReportReadFailure(asset.Data.Id64);
			const EEnsureResult rebuilt = service.EnsureNow(asset.Data.Id64, EBuildPriority::Cook, EBuildCheck::None, options.BuildWaitSeconds);
			FString why;
			const bool bFailedNow = service.GetFailure(asset.Data.Id64, why);   // also when Ready: decision 54's kept output
			if (rebuilt != EEnsureResult::Ready || bFailedNow)
			{
				rebuildFailure = why.IsEmpty() ? FString("it failed") : std::move(why);
				asset.Build = EEnsureResult::Failed;
				break;
			}
		}
		if (rebuildFailure)
		{
			// The rebuild is a build step like step 6's, and a failed one is BUILD001 with its failure text wherever it fails
			// (stage-1 orchestrator decision 3); only a copy that fails on its own below is uncoded.
			problems.Add(MakeProblem(Build001, asset.Data.MountPath, FString::Format("its build failed: {} (it was built again because its "
				"DDC value could not be copied: {})", *rebuildFailure, asset.Chunks.Error)));
		}
		else if (!asset.Chunks.bWritten)
		{
			problems.Add(MakeProblem(0u, asset.Data.MountPath, FString::Format("its chunks cannot be copied: {}", asset.Chunks.Error)));
		}
		if (!asset.Chunks.bWritten && problems.ShouldStop())
		{
			break;
		}
	}

	// 8. A cooked asset's Header imports - its SCookedImport table, read through the container's one reader
	// (ReadCookedContainer, M8 decisions 23 and 29), so a material built from a legacy file is covered as one built from a
	// document is and a texture's Header (bulk and mip tables, no import) reads too: one rule, no type check - each by its
	// canonical id (an import names a consolidated GUID through the registry's alias index):
	// - raw records (M7 decision 11): every asset of a kind the packager copies raw that one imports, once. It goes into the
	//   cooked registry with no chunk, its mount path in NAMES and its own PATHS entry (unless another live record's path
	//   equals it under the fold, as for a cooked record), so a package turns the id a data asset holds back into the file it
	//   ships (CCookedRegistry::FindRawMountPath);
	// - an import of a cooked kind (a texture since M8) that no edge of the importer reaches - a material's import of a
	//   texture it inherits through `base:`, over a Build edge to the base alone (MaterialBuilder.cpp: the base's surviving
	//   imports merge into the output's) - is judged as the closure judges an edge (a row: its table): cooked or
	//   target-excluded, else COOK001 on the importer, since a package would hold an import of an id its cooked registry
	//   lacks (M7 shipped such a texture raw, through its raw record). One an edge of the importer reaches is the closure's,
	//   which judges it or leaves it out on purpose (an EditorOnly edge: a meta::NoCook field's reference is imported, and
	//   never required cooked).
	// - an import inside the importer's own file (a zero GUID: a model's imports of its mesh and materials, M9a decision 21),
	//   which the closure does not judge (it only keeps the Hard edges to cooked siblings as hard dependencies, G1), is
	//   judged the same way whether an edge reaches it or not: a sibling is cooked with its file only when it is a member of
	//   the cook set itself (under Types.Exclude [frt.Mesh] a model's mesh is not even registered, nor is the record's edge
	//   to it, and the Model builder still imports it). Only a glTF material Assimp does not import that an edge reaches (a
	//   SubAssets.Remap naming it) is the closure's (step 4's NoBuild rule).
	// An import that names nothing outside its own file adds none: the builder judges those.
	struct SRawRecord
	{
		SAssetData Data;
		std::vector<FString> Paths;
	};
	std::map<uint64, SRawRecord> raw;   // by SAssetId64: id order, so the step is deterministic
	// Raw-kind SAssetId64s that a cooked asset or another raw-kind record has too (COOK002, said once per id).
	std::unordered_map<uint64, bool> collided;
	for (const SCookAsset& asset : assets)
	{
		if (!asset.Chunks.bWritten || asset.Chunks.Chunks.empty())
		{
			continue;
		}
		std::vector<SAssetId> imports;
		FString error;
		if (!ReadHeaderImports(contentDir / GetLooseChunkPath(asset.Data.Id64).ToPath(), asset.Chunks.Chunks[0], imports, error))
		{
			problems.Add(MakeProblem(0u, asset.Data.MountPath, FString::Format("its Header's imports cannot be read: {}", error)));
			continue;
		}
		const SRecordId fromFile = asset.Record.IsSubEntry() ? view.GetOwner(asset.Record) : asset.Record;
		std::vector<uint64> judged;   // the cooked-kind imports judged here, each once
		// What any edge of the asset reaches, EditorOnly and Build ones too (a row edge: its table), by SAssetId64, sorted;
		// gathered at the first import that needs it.
		std::optional<std::vector<uint64>> reached;
		const auto hasEdgeTo = [&] (uint64 Id)
		{
			if (!reached)
			{
				reached.emplace();
				view.ForEachDependency(asset.Record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
				{
					SAssetData to;
					if (!Edge.To.IsValid() || !view.GetRecord(Edge.To, to))
					{
						return;
					}
					SAssetData table;
					const bool bRowEdge = HasAnyFlags(Edge.Flags, EDepFlags::Row) && Edge.To.IsSubEntry() && view.GetRecord(view.GetOwner(Edge.To), table);
					reached->push_back(bRowEdge ? table.Id64.Value : to.Id64.Value);
				});
				std::sort(reached->begin(), reached->end());
			}
			return std::binary_search(reached->begin(), reached->end(), Id);
		};
		for (const SAssetId& import : imports)
		{
			// A zero GUID names the importer's own file (SCookedImport; a model's imports of its mesh and materials, M9a
			// decision 21): the file's GUID is the importer's own.
			const bool bSelf = !import.Guid.IsValid();
			SAssetData data;
			const std::optional<SRecordId> record = view.Find(bSelf ? SAssetId { asset.Data.Id.Guid, import.SubId } : import);
			if (!record || !view.GetRecord(*record, data))
			{
				if (bSelf)
				{
					// A sub-asset of its own file that the registry does not hold (a Types: rule drops the sub-entries of a type it
					// excludes, so a model's mesh goes under Types.Exclude [frt.Mesh] while the Model builder still imports it): no
					// builder judges it, and a package would hold an import of an id its cooked registry lacks.
					SAssetData file;
					problems.Add(MakeProblem(Cook001, asset.Data.MountPath, FString::Format("{} → {} → {}#{:016x}: its Header imports a sub-asset of its "
						"own file that the registry does not hold (a Types: rule excludes its type, or its file declares it no more), so the cook has "
						"nothing of it", asset.Instigator, asset.Data.MountPath, view.GetRecord(fromFile, file) ? file.MountPath : asset.Data.MountPath,
						import.SubId)));
				}
				continue;
			}
			const SRecordId owner = record->IsSubEntry() ? view.GetOwner(*record) : *record;
			SAssetData ownerData;
			const bool bRow = record->IsSubEntry() && view.GetRecord(owner, ownerData) && ownerData.AssetType == EAssetTypeIndex::DataTable;
			const SAssetData& dependency = bRow ? ownerData : data;
			if (GetCookKind(dependency.AssetType) == ECookKind::Cooked)
			{
				const uint64 id = dependency.Id64.Value;
				if (byId.contains(id) || std::find(judged.begin(), judged.end(), id) != judged.end())
				{
					continue;
				}
				// An import an edge of the asset reaches is the closure's (step 4). Inside its own file - which the closure does
				// not judge, a sibling being cooked with its file (a model's own Hard edges reach its built imports since G1) -
				// only a glTF material Assimp does not import is the closure's (a SubAssets.Remap naming it); any other sibling
				// must be cooked itself, or target-excluded, like any import.
				const bool bOwnFile = owner == fromFile;
				if (bOwnFile ? HasAnyFlags(data.Flags, ERecordFlags::NoBuild) && hasEdgeTo(id) : hasEdgeTo(id))
				{
					continue;
				}
				judged.push_back(id);
				const auto it = excluded.find(id);
				if (it != excluded.end() && it->second.View().StartsWith("target:"))
				{
					continue;   // target-excluded: satisfied (§11.1)
				}
				problems.Add(MakeProblem(Cook001, asset.Data.MountPath, FString::Format("{} → {} → {}: {} ({})", asset.Instigator, asset.Data.MountPath,
					data.MountPath, it != excluded.end() ? it->second : data.Record.IsSubEntry() && !bRow ? DescribeUnbuiltSubAsset(view, ownerData, data)
					: FString("is not cooked"), bOwnFile ? FStringView("its Header imports it from its own file, as a model imports its mesh and "
					"materials, and the cook leaves it out") : FStringView("its Header imports it through no reference of its own, as a material imports "
					"what its base: gives it and a model's material the textures of its glTF slots"))));
				continue;
			}
			if (GetCookKind(data.AssetType) != ECookKind::Raw)
			{
				continue;
			}
			if (const auto it = raw.find(data.Id64.Value); it != raw.end())
			{
				// The same asset imported again adds nothing; another one with its SAssetId64 would be dropped here and
				// resolved in a package to the first one's file.
				if (it->second.Data.Id != data.Id && collided.emplace(data.Id64.Value, true).second)
				{
					problems.Add(MakeProblem(Cook002, data.MountPath, FString::Format("{} and {} have one SAssetId64 {:016x}",
						it->second.Data.MountPath, data.MountPath, data.Id64.Value)));
				}
				continue;
			}
			if (const auto it = byId.find(data.Id64.Value); it != byId.end())
			{
				if (collided.emplace(data.Id64.Value, true).second)
				{
					problems.Add(MakeProblem(Cook002, data.MountPath, FString::Format("{} and {} have one SAssetId64 {:016x}",
						assets[it->second].Data.MountPath, data.MountPath, data.Id64.Value)));
				}
				continue;
			}
			// A sub-asset's path ("file#label") is ambiguous when its file's is.
			SAssetData file;
			const FStringView filePath = data.Record.IsSubEntry() && view.GetRecord(view.GetOwner(*record), file) ? file.MountPath.View()
				: data.MountPath.View();
			uint32 row = InvalidRow;
			SRawRecord& entry = raw.emplace(data.Id64.Value, SRawRecord { data, {} }).first->second;
			if (FindRecordRowsPortable(tables, filePath, row) <= 1u)
			{
				entry.Paths.push_back(data.MountPath);
			}
		}
	}
	{
		std::vector<FStringView> rawNames;   // by index - assets.size(), as byHash numbers raw records
		for (const auto& [id, entry] : raw)
		{
			const uint32 index = static_cast<uint32>(assets.size() + rawNames.size());
			rawNames.push_back(entry.Data.MountPath.View());
			for (const FString& path : entry.Paths)
			{
				const uint64 key = hashPath(path.View());
				if (const auto [it, bAdded] = byHash.emplace(key, std::pair(index, path)); !bAdded && it->second.first != index)
				{
					const uint32 owner = it->second.first;
					const FStringView other = owner < assets.size() ? assets[owner].Data.MountPath.View() : rawNames[owner - assets.size()];
					problems.Add(MakeProblem(Cook002, entry.Data.MountPath, FString::Format("the paths {} ({}) and {} ({}) have one hash {:016x}",
						it->second.second, other, path, entry.Data.MountPath, key)));
				}
			}
		}
	}
	result.RawRecords = static_cast<uint32>(raw.size());

	// 9. The cooked registry.
	SCookedRegistryDesc registry;
	registry.Target = target;
	registry.bDebugNames = options.bDebugNames;
	registry.HashPath = options.PathHashForTest;
	{
		std::map<std::pair<ECookedTypeKind, FString>, bool> described;
		const auto describe = [&] (std::optional<SCookedTypeDesc> Type)
		{
			if (Type && described.emplace(std::pair(Type->Kind, Type->Name), true).second)
			{
				registry.Types.push_back(std::move(*Type));
			}
		};
		const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
		for (uint32 i = 0u; i < assets.size(); ++i)
		{
			SCookAsset& asset = assets[i];
			const SAssetData& data = asset.Data;
			SCookedRecordDesc& record = registry.Records.emplace_back();
			record.Id = data.Id;
			record.AssetType = FString(GetAssetTypeName(data.AssetType));
			describe(DescribeCookedAssetType(data.AssetType));
			if (const reflect::STypeInfo* info = data.Type != reflect::InvalidTypeId ? types.Get(data.Type) : nullptr)
			{
				record.Type = FString(info->Name);
				describe(DescribeCookedReflectedType(data.Type));
			}
			if (data.AssetType == EAssetTypeIndex::DataTable)
			{
				// The row type of a table's rows (an empty table names none here: §8.9's empty placeholder needs M10's ROWTABLES).
				view.ForEachSubEntry(asset.Record, [&] (SRecordId Sub)
				{
					SAssetData row;
					if (record.RowType.IsEmpty() && view.GetRecord(Sub, row))
					{
						if (const reflect::STypeInfo* info = row.Type != reflect::InvalidTypeId ? types.Get(row.Type) : nullptr)
						{
							record.RowType = FString(info->Name);
							describe(DescribeCookedReflectedType(row.Type));
						}
					}
				});
			}
			record.Chunk = 0u;   // decision 32: chunk 0
			record.Chunks = asset.Chunks.Chunks;
			record.HardDependencies = asset.HardDependencies;
			record.Paths = paths[i];
			const uint32 row = data.Record.Value;
			if (HasAnyFlags(data.Flags, ERecordFlags::Primary) && !data.Record.IsSubEntry() && tables.Assets.PrimaryName[row] != InvalidRow)
			{
				record.PrimaryAlias = FString(GetPrimaryAlias(data.AssetType, data.Type));
				record.PrimaryName = FString(tables.Names.Get(tables.Assets.PrimaryName[row]));
				record.Flags |= cooked_registry::RecordFlagPrimary;
			}
			if (!record.PrimaryAlias.IsEmpty() && !record.PrimaryName.IsEmpty())
			{
				record.DebugName = FString::Format("{}:{}", record.PrimaryAlias, record.PrimaryName);
			}
			else if (data.AssetType == EAssetTypeIndex::DataAsset && !record.Type.IsEmpty())
			{
				record.DebugName = FString::Format("{}:{}", record.Type, data.Name);
			}
			else
			{
				record.DebugName = data.MountPath;
			}
		}
		// The raw records: no chunk, no dependency, no primary name; their mount path always in NAMES (decision 11).
		for (const auto& [id, entry] : raw)
		{
			const SAssetData& data = entry.Data;
			SCookedRecordDesc& record = registry.Records.emplace_back();
			record.Id = data.Id;
			record.AssetType = FString(GetAssetTypeName(data.AssetType));
			describe(DescribeCookedAssetType(data.AssetType));
			if (std::optional<SCookedTypeDesc> type = DescribeCookedReflectedType(data.Type))
			{
				record.Type = type->Name;
				describe(std::move(type));
			}
			record.Flags = cooked_registry::RecordFlagRaw;
			record.DebugName = data.MountPath;
			record.Paths = entry.Paths;
		}
		// The record an alias's canonical id names: a cooked asset (by its main asset: a table's row aliases; or a cooked
		// sub-asset itself, decision 29) or a raw record.
		const auto ownerOf = [&] (uint64 CanonicalAsset, uint64 Canonical) -> FStringView
		{
			if (const auto it = byId.find(CanonicalAsset); it != byId.end())
			{
				return assets[it->second].Data.MountPath.View();
			}
			if (const auto it = byId.find(Canonical); it != byId.end())
			{
				return assets[it->second].Data.MountPath.View();
			}
			const auto it = raw.find(Canonical);
			return it != raw.end() ? it->second.Data.MountPath.View() : FStringView();
		};
		const auto recordAt = [&] (uint64 Id) -> FStringView
		{
			if (const auto it = byId.find(Id); it != byId.end())
			{
				return assets[it->second].Data.MountPath.View();
			}
			const auto it = raw.find(Id);
			return it != raw.end() ? it->second.Data.MountPath.View() : FStringView();
		};
		// Aliases: the registry's live redirects (consolidated GUIDs, renamed sub-assets and rows, pinned rows) and, where a
		// mount's Safety.IdLedger is on, its ledger's entries, each kept when the asset it names is cooked or is a raw record
		// (a material may import a texture by its former GUID), a whole-GUID one also for each cooked sub-asset of that
		// record (the texture's variants); then the tables' row-key aliases.
		std::vector<MountId> mounts;
		std::vector<std::filesystem::path> ledgerRoots;
		for (const SMount& mount : Desc.Registry->GetMounts().GetMounts())
		{
			mounts.push_back(mount.Id);
			if (Desc.Registry->GetRules().GetSafety(mount.Name).bIdLedger
				&& std::find(ledgerRoots.begin(), ledgerRoots.end(), mount.OwnerRoot) == ledgerRoots.end())
			{
				ledgerRoots.push_back(mount.OwnerRoot);
			}
		}
		std::vector<SIdLedgerEntry> redirects = CollectLiveRedirects(view, mounts);
		for (const std::filesystem::path& root : ledgerRoots)
		{
			SIdLedger ledger;
			if (ReadIdLedger(root, ledger))
			{
				redirects.insert(redirects.end(), ledger.Entries.begin(), ledger.Entries.end());
			}
		}
		std::map<uint64, uint64> aliases;
		for (const SIdLedgerEntry& entry : redirects)
		{
			if (entry.Kind == EIdLedgerKind::FormerName || !entry.Retired.IsValid() || !entry.Canonical.IsValid())
			{
				continue;   // a former primary name is M10's (PRIMARY's FormerNames)
			}
			const uint64 canonicalAsset = MakeAssetId64(SAssetId { entry.Canonical.Guid, 0u }).Value;
			const uint64 alias = MakeAssetId64(entry.Retired).Value;
			const uint64 canonical = MakeAssetId64(entry.Canonical).Value;
			const FStringView owner = ownerOf(canonicalAsset, canonical);
			if (owner.IsEmpty() || alias == canonical)
			{
				continue;
			}
			if (const FStringView taken = recordAt(alias); !taken.IsEmpty())
			{
				problems.Add(MakeProblem(Cook002, owner, FString::Format("the alias {} is the id of {}", FormatLedgerId(entry.Retired), taken)));
				continue;
			}
			if (const auto [it, bAdded] = aliases.emplace(alias, canonical); !bAdded && it->second != canonical)
			{
				problems.Add(MakeProblem(Cook002, owner, FString::Format("the alias {} resolves to {:016x} and {:016x}", FormatLedgerId(entry.Retired),
					it->second, canonical)));
				continue;
			}
			// A whole-GUID alias (a consolidated GUID, §4.6's SAssetId{B,*} -> SAssetId{A,*}) names each cooked sub-asset of
			// its record too, {Retired.Guid, s} -> {Canonical.Guid, s}, as dev's CRegistryCatalog::RebuildAliases expands it:
			// builders keep imports as authored and the package's ResolveAlias is exact on the hash, so without these a
			// material naming a texture's variant (decision 29) through the retired GUID resolves in dev and not in a package.
			if (entry.Retired.SubId != 0u || entry.Canonical.SubId != 0u)
			{
				continue;
			}
			const std::optional<SRecordId> canonicalRecord = view.Find(entry.Canonical);
			if (!canonicalRecord)
			{
				continue;
			}
			view.ForEachSubEntry(*canonicalRecord, [&] (SRecordId Sub)
			{
				SAssetData sub;
				if (!view.GetRecord(Sub, sub) || !byId.contains(sub.Id64.Value))
				{
					return;   // not cooked (a table's row, a glTF's image: or mesh:<name> entry)
				}
				const SAssetId retired { entry.Retired.Guid, sub.Id.SubId };
				const uint64 subAlias = MakeAssetId64(retired).Value;
				if (const FStringView taken = recordAt(subAlias); !taken.IsEmpty())
				{
					problems.Add(MakeProblem(Cook002, owner, FString::Format("the alias {} is the id of {}", FormatLedgerId(retired), taken)));
					return;
				}
				if (const auto [it, bAdded] = aliases.emplace(subAlias, sub.Id64.Value); !bAdded && it->second != sub.Id64.Value)
				{
					problems.Add(MakeProblem(Cook002, owner, FString::Format("the alias {} resolves to {:016x} and {:016x}", FormatLedgerId(retired),
						it->second, sub.Id64.Value)));
				}
			});
		}
		// Each table's row-key aliases, so ResolveRow finds a pinned or renamed row by its key as dev's FindTableRow does
		// (no ROWTABLES until M10); a live alias of the same id is kept.
		for (const SCookAsset& asset : assets)
		{
			if (asset.Data.AssetType != EAssetTypeIndex::DataTable)
			{
				continue;
			}
			std::vector<std::pair<FString, uint64>> rows;
			view.ForEachSubEntry(asset.Record, [&] (SRecordId Sub)
			{
				SAssetData row;
				if (view.GetRecord(Sub, row))
				{
					rows.emplace_back(row.Name, row.Id.SubId);
				}
			});
			std::vector<std::pair<SAssetId64, SAssetId64>> rowAliases;
			AppendRowKeyAliases(asset.Data.Id.Guid, rows, rowAliases);
			for (const auto& [alias, canonical] : rowAliases)
			{
				if (recordAt(alias.Value).IsEmpty())
				{
					aliases.emplace(alias.Value, canonical.Value);
				}
			}
		}
		for (const auto& [alias, canonical] : aliases)
		{
			registry.Aliases.emplace_back(SAssetId64 { alias }, SAssetId64 { canonical });
		}
	}
	std::vector<uint8> registryBytes;
	if (!problems.Any())
	{
		FString error;
		if (!WriteCookedRegistry(registry, registryBytes, &result.CookId, &error))
		{
			problems.Add(MakeProblem(error.View().StartsWith("COOK002") ? Cook002 : 0u, {}, FString::Format("the cooked registry: {}", error)));
		}
		result.RegistryBytes = registryBytes.size();
	}

	// 10. The report and the converted sources.
	result.Report.CookId = result.CookId.IsValid() ? result.CookId.ToString() : FString();
	// A listed file goes with its companions (M9a decision 38): the files its importer reads besides it, which its record names
	// (a glTF's .bin buffers, and an image no importer claims, .ktx2, .webp or .dds), so a package ships no model source. Each
	// one that is a file now: a live companion file by the store's spelling of it, and one a rule keeps out of the registry
	// (Scan.Exclude on a buffer: an Excluded FILES row, or none), which the importer's Translate step still reads from its
	// mount, by its record's spelling when it is on its mount. One the source names that is not there lists nothing (its
	// build failed the cook already, or nothing reads it), so the packager never meets a line naming no file; one that is a
	// record of its own (a Scan.Raw rule's) ships by that record's rule.
	const auto listFile = [&] (SRecordId Record, FStringView MountPath)
	{
		result.CookedSources.emplace_back(MountPath);
		view.ForEachCompanion(Record, [&] (FStringView Companion)
		{
			SFileData companion;
			if (const std::optional<uint32> row = view.FindFile(Companion); row && view.GetFile(*row, companion))
			{
				if (companion.Class == EFileClass::Companion)
				{
					result.CookedSources.emplace_back(companion.MountPath);
					return;
				}
				if (companion.Class != EFileClass::Excluded)
				{
					return;   // a record of its own
				}
			}
			const std::optional<std::filesystem::path> file = Desc.Registry->GetMounts().FromMountPath(Companion);
			const std::optional<platform::SFileStat> stat = file ? platform::Stat(*file) : std::nullopt;
			if (stat && !stat->bDirectory)
			{
				result.CookedSources.emplace_back(Companion);
			}
		});
	};
	for (const SCookAsset& asset : assets)
	{
		const SAssetData& data = asset.Data;
		SCookReportAsset& entry = result.Report.Assets.emplace_back();
		entry.Id = FString::Format("{:016x}", data.Id64.Value);
		entry.Guid = data.Id.Guid.ToString();
		entry.Path = data.MountPath;
		entry.AssetType = FString(GetAssetTypeName(data.AssetType));
		entry.Type = FString(GetTypeName(data.Type));
		entry.Chunk = 0u;
		entry.Chunks = static_cast<uint32>(asset.Chunks.Chunks.size());
		for (const SCookedChunkDesc& chunk : asset.Chunks.Chunks)
		{
			entry.RawBytes += chunk.RawSize;
			entry.StoredBytes += chunk.StoredSize;
		}
		entry.FileBytes = asset.Chunks.bWritten ? asset.Chunks.FileBytes : 0u;
		entry.Instigator = asset.Instigator;
		entry.RuleSource = asset.Rule.Source;
		// M9c decision 41 ([32]): the tool version a main asset of a tool importer (a .blend's model) was translated with, from
		// its Translate step's KeyBlob as BuildState recorded it; nothing for any other asset, so their entries keep their bytes.
		if (!data.Record.IsSubEntry())
		{
			const SImporterDesc* const importer = FindImporter(view.GetImporterName(asset.Record));
			if (importer != nullptr && !GetExternalTool(*importer).IsEmpty())
			{
				entry.ToolVersion = service.GetTranslateToolVersion(data.Id64).value_or(FString());
			}
		}
		result.ChunkFileBytes += entry.FileBytes;
		// The packager drops every file CookedSources.txt names, so a file is listed for its main asset alone: a cooked main
		// asset's file, never one whose main asset is copied raw (or left out, and shipped raw as before) for the sake of a
		// sub-asset cooked from it. A cooked sub-asset's file is listed through its main asset (cooked, or target-excluded).
		if (!data.Record.IsSubEntry())
		{
			listFile(asset.Record, data.MountPath);
		}
	}
	// The files whose main asset is target-excluded (step 1): the target needs them in no form, so the packager copies none
	// of them raw.
	for (const SRecordId record : targetExcludedFiles)
	{
		SAssetData file;
		if (view.GetRecord(record, file))
		{
			listFile(record, file.MountPath);
		}
	}
	SortCookReport(result.Report);
	std::sort(result.CookedSources.begin(), result.CookedSources.end(), [] (const FString& A, const FString& B) { return LessBytes(A.View(), B.View()); });
	result.CookedSources.erase(std::unique(result.CookedSources.begin(), result.CookedSources.end()), result.CookedSources.end());

	if (problems.Any())
	{
		removeTemp();
		return finish();
	}

	// 11. Written, then moved into place: the last good cook stays until this one is whole.
	FString sources;
	for (const FString& source : result.CookedSources)
	{
		sources += source;
		sources += '\n';
	}
	const FString report = WriteCookReport(result.Report);
	FString error;
	const std::filesystem::path metadataDir = temp / "Metadata";
	if (!platform::WriteFileBytes(contentDir / CookedRegistryFileName.ToPath(), registryBytes, true, &error)
		|| !platform::WriteFileBytes(metadataDir / CookReportFileName.ToPath(), report.View().AsBytes(), true, &error)
		|| !platform::WriteFileBytes(metadataDir / CookedSourcesFileName.ToPath(), sources.View().AsBytes(), true, &error))
	{
		problems.Add(MakeProblem(0u, FString::FromPath(temp), FString::Format("the cook cannot be written: {}", error)));
	}
	if (!problems.Any())
	{
		std::error_code ec;
		std::filesystem::create_directories(Desc.OutputDir.parent_path(), ec);
		const bool bHadCook = Exists(Desc.OutputDir);
		// <Target>.old here is a leftover beside the last good cook (step 0 put a lone one back). <Target> cannot be moved there
		// while it stays, so one that will not go stops the cook before anything moves, and the last good cook stays in place.
		FString oldError;
		const bool bOldGone = !bHadCook || platform::RemoveTree(old, &oldError);
		if (!bOldGone)
		{
			problems.Add(MakeProblem(0u, FString::FromPath(old), FString::Format("the cook cannot be moved into place: an earlier cook's {} "
				"cannot be removed: {}", FString::FromPath(old), oldError)));
		}
		bool bMoved = bOldGone && (!bHadCook || moveDirectory(Desc.OutputDir, old, &error));
		if (bMoved && !moveDirectory(temp, Desc.OutputDir, &error))
		{
			bMoved = false;
			// The new cook did not go in: the last good one goes back where it was before anything is deleted.
			if (bHadCook)
			{
				FString restoreError;
				if (!moveDirectory(old, Desc.OutputDir, &restoreError))
				{
					error.AppendFormat("; the previous cook stays in {}, and the next cook moves it back: {}", FString::FromPath(old), restoreError);
				}
			}
		}
		if (!bMoved && bOldGone)
		{
			problems.Add(MakeProblem(0u, FString::FromPath(Desc.OutputDir), FString::Format("the cook cannot be moved into place: {}", error)));
		}
		if (bOldGone && (bMoved || !Exists(old) || Exists(Desc.OutputDir)) && !platform::RemoveTree(old, &oldError))
		{
			log::Warning(log::Assets, "the previous cook {} stays, and the next cook has to remove it before it can move: {}", FString::FromPath(old),
				oldError);
		}
	}
	if (problems.Any())
	{
		removeTemp();
	}
	return finish();
}
}
