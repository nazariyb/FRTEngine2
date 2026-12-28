#include "Assets/Cook/Cooker.h"

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetTypes.h"
#include "Assets/ByteStream.h"
#include "Assets/Catalog/CatalogViewBuilder.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Cook/ChunkWriter.h"
#include "Assets/Cook/CookKinds.h"
#include "Assets/Cook/CookMembers.h"
#include "Assets/Cook/CookedRegistryWriter.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/CodeUses.h"
#include "Assets/Meta/IdLedger.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Pipeline/Importers/LegacyInputReader.h"
#include "Assets/Registry/ReferenceCandidates.h"
#include "Assets/Registry/RegistryRecords.h"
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
/**
 * The imports of a cooked asset's Header chunk - §11.3's SCookedImport table, what the asset references as authored (a
 * zero GUID: the asset itself) - read back from its chunk file as the package ships it (M7 decision 11), through the
 * container's one generic reader (ReadCookedContainer, Types/CookedLayout.h; M8 decisions 23 and 29), whatever its type: a
 * data container, a material's, frt.Raw's (its bulk table at 52) and a texture's (its bulk table and mip table) alike. A
 * Header that is no cooked container (no 'FRTC' magic: a test builder's) imports nothing; one of another container version
 * or byte order, or whose tables do not fit its chunk, is false with that reader's reason, as is a chunk that cannot be
 * read.
 */
bool ReadHeaderImports (
	const std::filesystem::path& ChunkFile,
	const SCookedChunkDesc& Header,
	std::vector<SAssetId>& Out,
	FString& OutError)
{
	Out.clear();
	std::vector<uint8> stored(Header.StoredSize);
	platform::CBlockingFileReader reader;
	if (!reader.Open(ChunkFile, &OutError)
		|| (Header.StoredSize > 0u && !reader.ReadExactAt(Header.Offset, stored, &OutError)))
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
			OutError = FString::Format(
				"its Header's {} stored bytes are no zstd frame of {} bytes", Header.StoredSize, Header.RawSize);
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
[[nodiscard]] FString DescribeUnbuiltSubAsset (
	const CRegistryView& View,
	const SAssetData& Owner,
	const SAssetData& Sub)
{
	const FStringView label = Sub.Name;
	if (HasAnyFlags(Sub.Flags, ERecordFlags::NoBuild))
	{
		return FString::Format("{} is used by no mesh Assimp imports", label);
	}
	if (Owner.AssetType == EAssetTypeIndex::Model && label.StartsWith("image:"))
	{
		FString file;
		View.ForEachDependency(
			Sub.Record, EDepFlags::Build | EDepFlags::Path, EDepFlags {}, [&] (const SDependencyView& Edge)
		{
			SAssetData target;
			if (file.IsEmpty())
			{
				file =
					Edge.To.IsValid() && View.GetRecord(Edge.To, target) ? target.MountPath : FString(Edge.TargetPath);
			}
		});
		if (!file.IsEmpty())
		{
			return FString::Format("reference the image file {} (its texture record)", file);
		}
		return FString::Format(
			"{} has no build: an image embedded in the model that no built material uses or that is no PNG or JPEG, or a "
			"file no importer claims",
			label);
	}
	if (Owner.AssetType == EAssetTypeIndex::Model && label.StartsWith("mesh:") && label != FStringView(FlatMeshLabel))
	{
		return FString::Format("{} is built only under Hierarchy: Preserve", label);
	}
	return "a sub-asset of a cooked kind that nothing builds, so the cook has nothing of it";
}

// The labels that sub-assets of File, a file's record, had before, whose ids they keep: SubAssets.Renamed of its meta, as the
// registry read it (the view's copy, never the disk). None when the view holds no copy that reads.
[[nodiscard]] std::vector<FString> ReadFormerLabels (const CRegistryView& View, SRecordId File)
{
	std::vector<FString> labels;
	const std::optional<SMetaCopyView> copy = View.FindMetaCopy(GetTables(View).Assets.Guid[File.Value]);
	std::vector<uint8> bytes;
	if (!copy || !View.ReadMetaCopyBytes(*copy, bytes))
	{
		return labels;
	}
	SMetaParseResult meta;
	ParseMeta(FStringView(reinterpret_cast<const char*>(bytes.data()), static_cast<uint32>(bytes.size())), meta);
	if (meta.State != EMetaParseState::Ok || meta.Meta.SubAssets.IsEmpty())
	{
		return labels;
	}
	const reflect::HDataNode renamed = meta.Meta.SubAssets.GetRoot().FindChild("Renamed");
	if (renamed.IsMap())
	{
		for (const reflect::SDataChild& entry : renamed.GetChildren())
		{
			if (const std::optional<FStringView> former = entry.Value.AsText())
			{
				labels.emplace_back(*former);
			}
		}
	}
	return labels;
}

[[nodiscard]] bool LessBytes (FStringView A, FStringView B) noexcept
{
	return binary::CompareBytes(A, B) < 0;
}

[[nodiscard]] SDiagnostic MakeProblem (
	uint32 Code,
	FStringView Subject,
	FStringView Message,
	FStringView FieldPath = {})
{
	SDiagnostic diagnostic;
	diagnostic.Severity = ESeverity::Error;
	diagnostic.Code = Code;
	diagnostic.Subject = FString(Subject);
	diagnostic.FieldPath = FString(FieldPath);
	diagnostic.Message = FString(Message);
	return diagnostic;
}

[[nodiscard]] SBuildServiceCounters Subtract (
	const SBuildServiceCounters& After,
	const SBuildServiceCounters& Before) noexcept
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


/**
 * What a package's ForEachBundleMember answers of a primary asset: the direct members of its bundles that the cook has, by
 * the ids it has them under, a row as its table. IsCooked says which those are. A member left out is said, once: the author
 * may have meant it to ship.
 */
[[nodiscard]] std::vector<SCookedBundleDesc> CollectBundles (
	const CRegistryView& View,
	const SAssetData& Asset,
	TFunctionRef<bool(uint64 Id)> IsCooked)
{
	std::vector<SCookedBundleDesc> bundles;
	std::vector<std::tuple<FStringView, uint64, FStringView>> said;   // the bundle, the id, and the path where there is no id
	View.ForEachBundleMember(Asset.Record, [&] (const SBundleMemberView& Member)
	{
		auto bundle = std::find_if(
			bundles.begin(), bundles.end(),
			[&Member] (const SCookedBundleDesc& Bundle) { return EqualPortable(Bundle.Name, Member.Bundle); });
		if (bundle == bundles.end())
		{
			bundle = bundles.insert(bundles.end(), SCookedBundleDesc { FString(Member.Bundle), {} });
		}
		SAssetData target;
		if (Member.To.IsValid())
		{
			const SRecordId owner = View.GetOwner(Member.To);
			const bool bRow = GetTables(View).Assets.AssetType[owner.Value] == EAssetTypeIndex::DataTable;
			(void)View.GetRecord(bRow ? owner : Member.To, target);
		}
		const uint64 id = Member.To.IsValid() ? target.Id64.Value : MakeAssetId64(Member.TargetId).Value;
		if (Member.To.IsValid() && IsCooked(id))
		{
			bundle->Members.push_back(SAssetId64 { id });
		}
		else if (const std::tuple line(
				Member.Bundle, id, Member.TargetId.IsValid() ? FStringView() : Member.TargetPath);
			std::find(said.begin(), said.end(), line) == said.end())
		{
			said.push_back(line);
			if (Member.To.IsValid())
			{
				log::Info(
					log::Assets, "the cook of {}: bundle {} leaves out {}, which the cook does not ship",
					Asset.MountPath, Member.Bundle, target.MountPath);
			}
			else
			{
				log::Warning(
					log::Assets, "the cook of {}: bundle {} leaves out {}, which names no asset", Asset.MountPath,
					Member.Bundle,
					Member.TargetPath.IsEmpty() ? FormatLedgerId(Member.TargetId) : FString(Member.TargetPath));
			}
		}
	});
	return bundles;
}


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
	CCookMembers members(Desc.Registry->GetMounts(), view, target, options.bDevelopmentContent);
	result.Report.Target = FString(targetName);
	result.Report.bDevelopmentContent = options.bDevelopmentContent;
	const auto finish = [&] () -> SCookResult&&
	{
		result.Builds = Subtract(service.GetCounters(), before);
		result.Imports = GetModelImportsCount() - importsBefore;
		result.bSucceeded = !problems.Any();
		return std::move(result);
	};
	const auto moveDirectory =
		[&options] (const std::filesystem::path& From, const std::filesystem::path& To, FString* OutError)
	{
		return options.MoveForTest != nullptr
			? options.MoveForTest(From, To, OutError)
			: platform::MoveFolderNoReplace(From, To, OutError);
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
				problems.Add(MakeProblem(
					0u, FString::FromPath(old),
					FString::Format(
						"the last good cook cannot be moved back to {}: {}", FString::FromPath(Desc.OutputDir),
						error)));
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
	// The files the target needs in no form though nothing is cooked from their main asset: CookedSources.txt lists them with
	// the converted ones, so the packager copies none of them raw. Those whose main asset is target-excluded (a Win64-Headless
	// package ships no image, decision 34; a target-excluded sub-asset alone lists no file: its file's main asset decides,
	// step 10), and the version 1 input files a project still has beside the documents they became.
	std::vector<SRecordId> unshippedFiles;
	for (const SRecordId record : records)
	{
		members.VisitFile(record, [&] (SCookMember& Member)
		{
			SAssetData& data = Member.Data;
			switch (Member.Membership)
			{
				case ECookMembership::Excluded:
				case ECookMembership::TargetExcluded:
				{
					const bool bTarget = Member.Membership == ECookMembership::TargetExcluded;
					result.Report.Excluded.push_back(SCookReportExcluded {
						data.MountPath, FString(GetAssetTypeName(data.AssetType)), Member.Reason
					});
					excluded.emplace(data.Id64.Value, bTarget ? "target:" + Member.Reason : std::move(Member.Reason));
					if (!data.Record.IsSubEntry()
						&& (bTarget || importers::IsLegacyInputMapPath(data.MountPath)
							|| importers::IsLegacyInputActionPath(data.MountPath)))
					{
						unshippedFiles.push_back(record);
					}
					return;
				}
				case ECookMembership::Unavailable:
					// The cook fails as for BUILD001 - with IMP010, an error for a cook-set member whatever severity the editor
					// shows it at.
					problems.Add(MakeProblem(Imp010, data.MountPath, Member.Reason));
					return;
				case ECookMembership::Member:
				{
					const SCookRule& rule = Member.Rule;
					SCookAsset& asset = assets.emplace_back();
					asset.Record = data.Record;
					asset.Data = std::move(data);
					asset.Rule = rule;
					asset.Instigator = rule.Rule == ECookRule::Always ? FString::Format("Always ({})", rule.Source)
						: rule.Rule == ECookRule::DevelopmentOnly ? FString("DevelopmentOnly (--development-content)")
						: FString("AllIncluded");
					return;
				}
			}
		});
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
			problems.Add(MakeProblem(
				Cook002, data.MountPath,
				FString::Format(
					"{} and {} have one SAssetId64 {:016x}", assets[it->second].Data.MountPath, data.MountPath,
					data.Id64.Value)));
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
		members.ApplyValidation(problem);
		if (problem.Severity == ESeverity::Error)
		{
			problems.Add(std::move(problem));
		}
	});

	// 4. The closure (§11.2): every edge the cook follows must reach a cooked or target-excluded asset. An edge to a sub-asset
	// of a cooked kind needs that sub-asset itself cooked (or target-excluded): one nothing builds is COOK001 with why
	// (DescribeUnbuiltSubAsset: M8 decision 29; M9a decisions 9, 14 and M9c decision 48: a glTF's external image:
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
		view.ForEachDependency(
			asset.Record, EDepFlags {}, EDepFlags::EditorOnly | EDepFlags::Build, [&] (const SDependencyView& Edge)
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
					problems.Add(MakeProblem(
						Cook001, from,
						FString::Format(
							"{} → {}{}{} → {}: {}", asset.Instigator, from, field.IsEmpty() ? "" : ".", field, Target,
							Reason),
						field));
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
				if (!bRow && HasAnyFlags(Edge.Flags, EDepFlags::Hard | EDepFlags::Schemaless)
					&& to.Id64 != asset.Data.Id64 && byId.contains(to.Id64.Value))
				{
					asset.HardDependencies.emplace_back(to.Id64, false);
				}
				return;
			}
			// A row edge's dependency is its table; any other edge's is what it names (a model's mesh is a Mesh, a texture's
			// variant a Texture).
			const SAssetData& dependency = bRow ? ownerData : to;
			if (GetCookKind(dependency) != ECookKind::Cooked)
			{
				cook001(to.MountPath, FString::Format("{} has no cooked form", GetAssetTypeName(dependency.AssetType)));
				return;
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
			cook001(
				to.MountPath,
				it != excluded.end() ? it->second
					: bSubAsset ? DescribeUnbuiltSubAsset(view, ownerData, to)
					: FString("is not cooked"));
		});
		std::sort(asset.HardDependencies.begin(), asset.HardDependencies.end(), [] (const auto& A, const auto& B)
		{
			return A.first.Value != B.first.Value ? A.first.Value < B.first.Value : A.second < B.second;
		});
		asset.HardDependencies.erase(
			std::unique(
				asset.HardDependencies.begin(), asset.HardDependencies.end(),
				[] (const auto& A, const auto& B) { return A.first == B.first; }),
			asset.HardDependencies.end());
	}

	// 5. PATHS, and COOK002 among the paths the cooked registry keys by hash. A path answers in a package as dev's FindByPath
	// answers it (decision 4): a cooked record's own path goes in unless another live record's path equals it under the fold
	// (PATH001 in dev, where nothing resolves); one of its FormerPaths goes in only where dev resolves it to this record - no
	// live record is at that path now (a file at an old path takes it over) and, of the records that list it, this one's
	// file comes first in CompareFileOrder (FindRecordRowsByFormerPath's pick). A cooked sub-asset (decision 29) gets
	// "<path>#<label>" for each path of its file by the same rules, as dev's FindByPath splits a sub-asset's path at its '#'
	// and resolves the file part first. The package takes such a text to the record of the id that its label gives before it
	// reads the entry (CCookedRegistry::ResolvePath), as dev does; so the entry is there for another spelling of the label and
	// for a renamed sub-asset's label now. It stays out where a text equal to the label under the fold is another sub-asset's of
	// the file in dev, as the entry would lead that text to the wrong one: the label of one, shipped or not, or the label that one
	// had before which does not ship (of one that ships, the package has the record of that label's id). With the entry goes what
	// it alone answers: a renamed sub-asset's label now, and other spellings that dev finds by the fold. The log names the labels.
	// So no text goes to two records, and two paths with one hash are two different texts: a real collision, COOK002.
	// A package without path lookup (Cook.PathLookup: false) has none.
	const bool bPathLookup = Desc.Registry->GetRules().IsPathLookupCooked();
	uint64 (*const hashPath)(FStringView) =
		options.PathHashForTest != nullptr ? options.PathHashForTest : &cooked_registry::HashCookedText;
	std::vector<std::vector<FString>> paths(bPathLookup ? assets.size() : 0u);
	// Each PATHS key -> (the index into assets of the record it goes to, the path).
	std::unordered_map<uint64, std::pair<uint32, FString>> byHash;
	{
		// Of a file with sub-assets, how many labels are equal under the fold (by HashPortable): those they have and, of the ones
		// that do not ship, those they had before.
		std::unordered_map<uint32, std::unordered_map<uint64, uint32>> labels;
		const auto hasTwin = [&] (const SCookAsset& Sub, SRecordId File)
		{
			const auto [it, bAdded] = labels.try_emplace(File.Value);
			if (bAdded)
			{
				std::unordered_set<uint64> renamed;   // the ids of the renamed ones that do not ship
				view.ForEachSubEntry(File, [&] (SRecordId Entry)
				{
					const uint32 row = Entry.Value & ~SubEntryBit;
					const FStringView label = tables.Names.Get(tables.SubEntries.Key[row]);
					++it->second[HashPortable(label)];
					if (tables.SubEntries.SubId[row] != MakeSubId(label)
						&& !byId.contains(tables.SubEntries.AssetId64[row]))
					{
						renamed.insert(tables.SubEntries.SubId[row]);
					}
				});
				for (const FString& former : renamed.empty() ? std::vector<FString>() : ReadFormerLabels(view, File))
				{
					it->second[HashPortable(former)] += renamed.contains(MakeSubId(former)) ? 1u : 0u;
				}
			}
			return it->second[HashPortable(Sub.Data.Name)] > 1u;
		};
		// By file: the labels without an entry, those of renamed sub-assets apart.
		std::map<FString, std::pair<FString, FString>> twins;
		for (uint32 i = 0u; i < paths.size(); ++i)
		{
			const SCookAsset& asset = assets[i];
			const bool bSub = asset.Record.IsSubEntry();
			const SRecordId fileRecord = bSub ? view.GetOwner(asset.Record) : asset.Record;
			SAssetData file;
			const FStringView filePath = !bSub ? asset.Data.MountPath.View()
				: view.GetRecord(fileRecord, file) ? file.MountPath.View()
				: FStringView();
			if (bSub && hasTwin(asset, fileRecord))
			{
				auto& [written, renamed] = twins[FString(filePath)];
				FString& list = asset.Data.Id.SubId == MakeSubId(asset.Data.Name) ? written : renamed;
				list.AppendFormat("{}{}", list.IsEmpty() ? "" : ", ", asset.Data.Name);
				continue;
			}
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
					&& FindRecordRowsByFormerPath(tables, Former, HashPortable(Former), owner) > 0u
					&& owner == fileRecord.Value)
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
					problems.Add(MakeProblem(
						Cook002, asset.Data.MountPath,
						FString::Format(
							"the paths {} ({}) and {} ({}) have one hash {:016x}", it->second.second,
							assets[it->second.first].Data.MountPath, path, asset.Data.MountPath, key)));
				}
			}
		}
		for (const auto& [file, lists] : twins)
		{
			const auto& [written, renamed] = lists;
			FString found = written.IsEmpty() ? FString() : FString::Format("{} only as written", written);
			if (!renamed.IsEmpty())
			{
				found.AppendFormat(
					"{}the renamed {} only by the label each had before", found.IsEmpty() ? "" : ", and ", renamed);
			}
			log::Info(
				log::Assets,
				"the cook of {}: the package resolves {}, as other sub-assets of the file have or had these labels too, but for the "
				"case",
				file, found);
		}
	}
	// What runtime queries read of the cook set (TYPETABLES, ROWTABLES), of the same view and the same members. Before any
	// build: a record whose computed tags are not known yet fails the cook, as its package would answer queries wrongly.
	SCatalogViewData queries;
	BuildCatalogView(view, members, MakeCookedKeys(Desc.Registry->GetRules().GetCookedTags()), queries);
	for (const SCatalogViewData::SError& error : queries.Errors)
	{
		problems.Add(error.Diagnostic);
	}
#if FRT_WITH_DEV_TOOLS
	// What the source code names, before any build too: a constant that the package cannot resolve.
	const CodeScan_D code = ScanCodeFiles(GetCodeFolders(*Desc.Registry));
	for (const FString& file : code.Unread)
	{
		SDiagnostic problem = MakeProblem(
			0u, {},
			"cannot be read, so nobody knows what its FRT_ASSET name (is it open in another program, or in UTF-16?)");
		problem.File = file;
		problems.Add(std::move(problem));
	}
	ReferenceCandidateLists_T lists;
	ReferenceCandidateFinder_T finder(view, lists);
	for (const CodeUse_D& use : ResolveCodeUses(code, view))
	{
		std::optional<SDiagnostic> problem = CheckCodeUse(view, Desc.Registry->GetMounts(), use, finder);
		if (problem.has_value() && (problem->Code == kRef008 || (problem->Code == kRef010 && !bPathLookup)))
		{
			problem->Severity = ESeverity::Error;
			if (problem->Code == kRef010)
			{
				problem->Message +=
					"; this package cannot resolve it at all, as it has no paths (Cook.PathLookup: false)";
			}
			problems.Add(std::move(*problem));
		}
	}
#endif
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
			problems.Add(MakeProblem(
				Build001, asset.Data.MountPath,
				FString::Format(
					"its build failed: {} (the last good output it keeps in "
					"service is not cooked)",
					why)));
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
			problems.Add(MakeProblem(
				0u, FString::FromPath(temp),
				FString::Format("the previous cook's temporary directory cannot be removed: {}", error)));
			return finish();
		}
	}
	// A failed cook deletes its <Target>.tmp. One that stays is said, never passed over: the next cook stops at it above.
	const auto removeTemp = [&temp] ()
	{
		FString error;
		if (!platform::RemoveTree(temp, &error))
		{
			log::Warning(
				log::Assets, "the failed cook's temporary directory {} stays, and the next cook has to remove it: {}",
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
				asset.Chunks.Error = FString::Format(
					"its build ran in memory only (a VCS001 CRLF source, a Transient builder), so the DDC holds "
					"nothing to cook{}{}",
					why.IsEmpty() ? "" : ": ", why);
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
					: asset.Data.AssetType == EAssetTypeIndex::Raw && c == 1u ? EIoChunkKind::Raw
					: EIoChunkKind::Bulk;
			}
			asset.Chunks = WriteLooseChunkFile(chunkFile, copies);
			if (asset.Chunks.bWritten || asset.Chunks.FailedChunk == ~0u || attempt > 0u)
			{
				break;
			}
			// A DDC miss (decision 36): the service deletes the record and rebuilds; the copy is tried once more.
			++result.Retried;
			(void)service.ReportReadFailure(asset.Data.Id64);
			const EEnsureResult rebuilt =
				service.EnsureNow(asset.Data.Id64, EBuildPriority::Cook, EBuildCheck::None, options.BuildWaitSeconds);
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
			problems.Add(MakeProblem(
				Build001, asset.Data.MountPath,
				FString::Format(
					"its build failed: {} (it was built again because its "
					"DDC value could not be copied: {})",
					*rebuildFailure, asset.Chunks.Error)));
		}
		else if (!asset.Chunks.bWritten)
		{
			problems.Add(MakeProblem(
				0u, asset.Data.MountPath, FString::Format("its chunks cannot be copied: {}", asset.Chunks.Error)));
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
	// - an import of a cooked kind (a texture since M8) that no edge of the importer reaches - a material's import of a
	//   texture it inherits through `base:`, over a Build edge to the base alone (MaterialBuilder.cpp: the base's surviving
	//   imports merge into the output's) - is judged as the closure judges an edge (a row: its table): cooked or
	//   target-excluded, else COOK001 on the importer, since a package would hold an import of an id its cooked registry
	//   lacks. One an edge of the importer reaches is the closure's, which judges it or leaves it out on purpose (an
	//   EditorOnly edge: a meta::NoCook field's reference is imported, and never required cooked).
	// - an import inside the importer's own file (a zero GUID: a model's imports of its mesh and materials, M9a decision 21),
	//   which the closure does not judge (it only keeps the Hard edges to cooked siblings as hard dependencies, G1), is
	//   judged the same way whether an edge reaches it or not: a sibling is cooked with its file only when it is a member of
	//   the cook set itself (under Types.Exclude [frt.Mesh] a model's mesh is not even registered, nor is the record's edge
	//   to it, and the Model builder still imports it). Only a glTF material Assimp does not import that an edge reaches (a
	//   SubAssets.Remap naming it) is the closure's (step 4's NoBuild rule).
	// An import that names nothing outside its own file adds none: the builder judges those.
	for (const SCookAsset& asset : assets)
	{
		if (!asset.Chunks.bWritten || asset.Chunks.Chunks.empty())
		{
			continue;
		}
		std::vector<SAssetId> imports;
		FString error;
		if (!ReadHeaderImports(
			contentDir / GetLooseChunkPath(asset.Data.Id64).ToPath(), asset.Chunks.Chunks[0], imports, error))
		{
			problems.Add(MakeProblem(
				0u, asset.Data.MountPath, FString::Format("its Header's imports cannot be read: {}", error)));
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
					const bool bRowEdge = HasAnyFlags(Edge.Flags, EDepFlags::Row) && Edge.To.IsSubEntry()
						&& view.GetRecord(view.GetOwner(Edge.To), table);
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
			const std::optional<SRecordId> record =
				view.Find(bSelf ? SAssetId { asset.Data.Id.Guid, import.SubId } : import);
			if (!record || !view.GetRecord(*record, data))
			{
				if (bSelf)
				{
					// A sub-asset of its own file that the registry does not hold (a Types: rule drops the sub-entries of a type it
					// excludes, so a model's mesh goes under Types.Exclude [frt.Mesh] while the Model builder still imports it): no
					// builder judges it, and a package would hold an import of an id its cooked registry lacks.
					SAssetData file;
					problems.Add(MakeProblem(
						Cook001, asset.Data.MountPath,
						FString::Format(
							"{} → {} → {}#{:016x}: its Header imports a sub-asset of its "
							"own file that the registry does not hold (a Types: rule excludes its type, or its file declares it no more), so the cook has "
							"nothing of it",
							asset.Instigator, asset.Data.MountPath,
							view.GetRecord(fromFile, file) ? file.MountPath : asset.Data.MountPath, import.SubId)));
				}
				continue;
			}
			const SRecordId owner = record->IsSubEntry() ? view.GetOwner(*record) : *record;
			SAssetData ownerData;
			const bool bRow = record->IsSubEntry() && view.GetRecord(owner, ownerData)
				&& ownerData.AssetType == EAssetTypeIndex::DataTable;
			const SAssetData& dependency = bRow ? ownerData : data;
			if (GetCookKind(dependency) != ECookKind::Cooked)
			{
				continue;
			}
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
			problems.Add(MakeProblem(
				Cook001, asset.Data.MountPath,
				FString::Format(
					"{} → {} → {}: {} ({})", asset.Instigator, asset.Data.MountPath, data.MountPath,
					it != excluded.end() ? it->second
						: data.Record.IsSubEntry() && !bRow ? DescribeUnbuiltSubAsset(view, ownerData, data)
						: FString("is not cooked"),
					bOwnFile
						? FStringView("its Header imports it from its own file, as a model imports its mesh and "
							"materials, and the cook leaves it out")
						: FStringView(
							"its Header imports it through no reference of its own, as a material imports "
							"what its base: gives it and a model's material the textures of its glTF slots"))));
		}
	}

	// 9. The cooked registry.
	SCookedRegistryDesc registry;
	registry.Target = target;
	registry.bDebugNames = options.bDebugNames;
	registry.bPathLookup = bPathLookup;
	registry.HashPath = options.PathHashForTest;
	registry.View = &queries.View;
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
				// The one the table declares: an empty table has it too, for its placeholders and its typed handle.
				const reflect::TypeId rowType = view.GetRowType(asset.Record);
				record.RowType = FString(GetTypeName(rowType));
				describe(DescribeCookedReflectedType(rowType));
			}
			record.Chunk = 0u;   // decision 32: chunk 0
			record.Chunks = asset.Chunks.Chunks;
			record.HardDependencies = asset.HardDependencies;
			if (bPathLookup)
			{
				record.Paths = paths[i];
			}
			if (const FStringView name = GetPrimaryName(view, asset.Record); !name.IsEmpty())
			{
				record.PrimaryAlias = FString(GetPrimaryAlias(data.AssetType, data.Type));
				record.PrimaryName = FString(name);
				record.Flags |= cooked_registry::RecordFlagPrimary;
				// Those that lead to it in dev, by the registry's one rule over every record, shipped or not. The ledger's are
				// among them.
				view.ForEachFormerName(
					asset.Record, [&record] (FStringView Name, EFormerNameSource /*Source*/, bool bResolves)
				{
					if (bResolves)
					{
						record.FormerNames.emplace_back(Name);
					}
				});
				record.Bundles = CollectBundles(view, data, [&byId] (uint64 Id) { return byId.contains(Id); });
				record.DebugName = FString::Format("{}:{}", record.PrimaryAlias, record.PrimaryName);
			}
			else if (IsDataAssetKind(data.AssetType) && !record.Type.IsEmpty())
			{
				record.DebugName = FString::Format("{}:{}", record.Type, data.Name);
			}
			else
			{
				record.DebugName = data.MountPath;
			}
		}
		const auto recordAt = [&] (uint64 Id) -> FStringView
		{
			const auto it = byId.find(Id);
			return it != byId.end() ? assets[it->second].Data.MountPath.View() : FStringView();
		};
		// The path of the cooked record that an alias's canonical id names: the asset, the sub-asset (decision 29) or, for a row,
		// its table. Empty when that does not ship, though the file's main asset may (an embedded image that nothing draws).
		const auto ownerOf = [&] (const SAssetId& Canonical) -> FStringView
		{
			if (const auto it = byId.find(MakeAssetId64(SAssetId { Canonical.Guid, 0u }).Value);
				it != byId.end() && assets[it->second].Data.AssetType == EAssetTypeIndex::DataTable)
			{
				return assets[it->second].Data.MountPath.View();
			}
			return recordAt(MakeAssetId64(Canonical).Value);
		};
		// COOK002 among the live redirects (consolidated GUIDs, renamed sub-assets and rows, pinned rows): two metas that list one id
		// for two cooked assets, or a meta that lists the id of a cooked one. The id ledger's entries are no part of it: they are
		// history, which nobody can take back, so whatever they hold must stop no cook.
		std::vector<MountId> mounts;
		for (const SMount& mount : Desc.Registry->GetMounts().GetMounts())
		{
			mounts.push_back(mount.Id);
		}
		std::unordered_map<uint64, uint64> live;
		for (const SIdLedgerEntry& entry : CollectLiveRedirects(view, mounts))
		{
			if (entry.Kind == EIdLedgerKind::FormerName)
			{
				continue;   // a former name is no id: PRIMARY has those of the records above
			}
			const uint64 alias = MakeAssetId64(entry.Retired).Value;
			const uint64 canonical = MakeAssetId64(entry.Canonical).Value;
			const FStringView owner = ownerOf(entry.Canonical);
			if (owner.IsEmpty() || alias == canonical)
			{
				continue;
			}
			if (const auto it = byId.find(alias); it != byId.end())
			{
				// A sub-asset may have the id that the label of another one of its file gives: X was renamed Y and kept its id, and
				// then Old was renamed X and kept its own. The id of X's label is Y's, in dev as in the package.
				if (const SAssetData& taken = assets[it->second].Data;
					taken.Id != entry.Retired || entry.Retired.Guid != entry.Canonical.Guid)
				{
					problems.Add(MakeProblem(
						Cook002, owner,
						FString::Format(
							"the alias {} is the id of {}", FormatLedgerId(entry.Retired), taken.MountPath)));
				}
				continue;
			}
			if (view.Find(SAssetId64 { alias }))
			{
				continue;   // something that is no record of the package has this id now (below)
			}
			if (const auto [it, bAdded] = live.emplace(alias, canonical); !bAdded && it->second != canonical)
			{
				problems.Add(MakeProblem(
					Cook002, owner,
					FString::Format(
						"the alias {} resolves to {:016x} and {:016x}", FormatLedgerId(entry.Retired), it->second,
						canonical)));
			}
		}
		// ALIASES: every id that something retired - the live redirects and, while Safety.IdLedger is on, the ledger's entries, where a
		// live one wins and of the ledger's own the last that finds a record (RegistryStore.cpp, BindLedgerGroup) - with what dev's
		// lookup finds for it, as CRegistryCatalog::RebuildAliases takes them. It goes in when the asset or sub-asset it leads to is
		// cooked (a material may import a texture by its former GUID). One that leads to what does not ship leads nowhere in a
		// package, never to another asset; one whose row or sub-asset is gone leads nowhere, unless an expansion below gives the id.
		std::map<uint64, uint64> aliases;
		std::unordered_set<uint64> answered;   // the ids that dev finds something for through an alias of exactly that id
		std::vector<std::pair<SGuid, SRecordId>> whole;
		view.ForEachRetiredId([&] (const SAssetId& Retired)
		{
			const SAssetId64 alias = MakeAssetId64(Retired);
			if (view.Find(alias))
			{
				// Something has this id now, and in dev the id is its own: a row, though the key of another gives it (two that
				// swapped their keys), an asset that is there again, or one that does not ship, which a package must not answer
				// with another one.
				return;
			}
			const std::optional<SRecordId> record = view.Find(Retired);
			SAssetData target;
			if (!record || !view.GetRecord(*record, target) || !answered.insert(alias.Value).second)
			{
				return;
			}
			if (!ownerOf(target.Id).IsEmpty())
			{
				aliases.emplace(alias.Value, target.Id64.Value);
			}
			if (Retired.SubId == 0u && !record->IsSubEntry())
			{
				whole.emplace_back(Retired.Guid, *record);
			}
		});
		// A whole-GUID alias (a consolidated GUID, §4.6's SAssetId{B,*} -> SAssetId{A,*}) names each cooked sub-asset and each
		// row of its cooked table too, {Retired.Guid, s} -> {Canonical.Guid, s}, after every alias that names {Retired.Guid, s}
		// itself, which wins: as dev's CRegistryCatalog::RebuildAliases expands it. Builders keep imports as authored, and
		// saves the row ids they were given, and the package's ResolveAlias is exact on the hash: without these a material
		// naming a texture's variant (decision 29) through the retired GUID resolves in dev and not in a package, and so does
		// a query for the assets that name a row.
		for (const auto& [retiredGuid, record] : whole)
		{
			SAssetData canonical;
			const bool bTable = view.GetRecord(record, canonical) && canonical.AssetType == EAssetTypeIndex::DataTable
				&& byId.contains(canonical.Id64.Value);
			view.ForEachSubEntry(record, [&] (SRecordId Sub)
			{
				SAssetData sub;
				if (!view.GetRecord(Sub, sub) || (!bTable && !byId.contains(sub.Id64.Value)))
				{
					return;   // not cooked (a glTF's image: or mesh:<name> entry)
				}
				const SAssetId retired { retiredGuid, sub.Id.SubId };
				const uint64 subAlias = MakeAssetId64(retired).Value;
				if (const FStringView taken = recordAt(subAlias); !taken.IsEmpty())
				{
					problems.Add(MakeProblem(
						Cook002, canonical.MountPath,
						FString::Format("the alias {} is the id of {}", FormatLedgerId(retired), taken)));
					return;
				}
				if (!answered.contains(subAlias))
				{
					aliases.emplace(subAlias, sub.Id64.Value);
				}
			});
		}
		// Each table's row-key aliases, so an id made from a pinned or renamed row's key finds the row as in dev; a live alias
		// of the same id is kept.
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
			problems.Add(MakeProblem(
				error.View().StartsWith("COOK002") ? Cook002 : 0u, {},
				FString::Format("the cooked registry: {}", error)));
		}
		else
		{
			// Mounted as the package will be: what its start would refuse is this cook's failure.
			SCookedMountOptions asPackage;
			asPackage.Target = target;
			CCookedRegistry written;
			SDiagnostic refused;
			if (!written.MountMemory(registryBytes, asPackage, CookedRegistryFileName, &refused))
			{
				problems.Add(std::move(refused));
			}
			for (const CCookedRegistry::SSectionInfo& section : written.GetSections())
			{
				result.Report.RegistrySections.push_back(SCookReportRegistrySection {
					FString(cooked_registry::GetSectionName(section.Section)), section.Count, section.Size
				});
			}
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
		// asset's file, never one whose main asset is left out (and shipped raw) for the sake of a sub-asset cooked from it. A
		// cooked sub-asset's file is listed through its main asset (cooked, or target-excluded).
		if (!data.Record.IsSubEntry())
		{
			listFile(asset.Record, data.MountPath);
		}
	}
	for (const SRecordId record : unshippedFiles)   // step 1's: the packager copies none of them raw
	{
		SAssetData file;
		if (view.GetRecord(record, file))
		{
			listFile(record, file.MountPath);
		}
	}
	SortCookReport(result.Report);
	std::sort(
		result.CookedSources.begin(), result.CookedSources.end(),
		[] (const FString& A, const FString& B) { return LessBytes(A.View(), B.View()); });
	result.CookedSources.erase(
		std::unique(result.CookedSources.begin(), result.CookedSources.end()), result.CookedSources.end());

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
		|| !platform::WriteFileBytes(
			metadataDir / CookedSourcesFileName.ToPath(), sources.View().AsBytes(), true, &error))
	{
		problems.Add(
			MakeProblem(0u, FString::FromPath(temp), FString::Format("the cook cannot be written: {}", error)));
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
			problems.Add(MakeProblem(
				0u, FString::FromPath(old),
				FString::Format(
					"the cook cannot be moved into place: an earlier cook's {} "
					"cannot be removed: {}",
					FString::FromPath(old), oldError)));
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
					error.AppendFormat(
						"; the previous cook stays in {}, and the next cook moves it back: {}", FString::FromPath(old),
						restoreError);
				}
			}
		}
		if (!bMoved && bOldGone)
		{
			problems.Add(MakeProblem(
				0u, FString::FromPath(Desc.OutputDir),
				FString::Format("the cook cannot be moved into place: {}", error)));
		}
		if (bOldGone && (bMoved || !Exists(old) || Exists(Desc.OutputDir)) && !platform::RemoveTree(old, &oldError))
		{
			log::Warning(
				log::Assets, "the previous cook {} stays, and the next cook has to remove it before it can move: {}",
				FString::FromPath(old), oldError);
		}
	}
	if (problems.Any())
	{
		removeTemp();
	}
	return finish();
}
}
