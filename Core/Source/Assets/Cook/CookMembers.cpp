#include "Assets/Cook/CookMembers.h"

#include <algorithm>
#include <filesystem>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Cook/CookKinds.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Pipeline/BuilderRegistry.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Pipeline/RecordBuildPlan.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Registry/RegistryTables.h"
#include "Platform/FileSystem.h"


namespace frt::assets
{
namespace
{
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


class CCookRules
{
public:
	CCookRules (const CMountTable& InMounts, ETarget Target)
		: Mounts(InMounts)
		, Rules(InMounts, SRulesOptions { FString(GetTargetDesc(Target).Name) })
	{}

	const SCookRule& Get (const CRegistryView& View, const SAssetData& Data)
	{
		if (const auto it = Cache.find(Data.MountPath); it != Cache.end())
		{
			return it->second;
		}
		return Cache.emplace(Data.MountPath, Resolve(View, Data, true)).first->second;
	}

	// The rule files, then the meta. bProvenance: with its Source.
	[[nodiscard]] SCookRule Resolve (const CRegistryView& View, const SAssetData& Data, bool bProvenance)
	{
		SFileFacts facts;
		facts.Type = Data.Type;
		SMetaParseResult meta;
		if (ReadMeta(View, Data.MountPath, meta) && meta.State == EMetaParseState::Ok)
		{
			facts.Meta = &meta.Meta;
		}
		const std::shared_ptr<const SScanScope>& scope = GetScope(GetMountPathParent(Data.MountPath));
		SCookRule rule;
		if (scope)
		{
			const SEffectiveFileSettings settings = Rules.ResolveFile(*scope, Data.MountPath, facts, bProvenance);
			rule.Rule = settings.CookRule;
			if (!bProvenance)
			{
				return rule;
			}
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
		return rule;
	}

	// Whether the registry's column holds the rule of a file of Data's folder and type for this target too.
	[[nodiscard]] bool IsStored (const SAssetData& Data)
	{
		const std::shared_ptr<const SScanScope>& scope = GetScope(GetMountPathParent(Data.MountPath));
		return scope == nullptr || Rules.IsCookRuleSameForEveryTarget(*scope, Data.Type);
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
		const auto project = std::find_if(
			mounts.begin(), mounts.end(), [] (const SMount& Mount) { return Mount.Kind == EMountKind::Project; });
		return project != mounts.end() ? project->GetRootMountPath()
			: mounts.empty() ? FString("/Project")
			: mounts.front().GetRootMountPath();
	}

	bool ReadMeta (const CRegistryView& View, FStringView MountPath, SMetaParseResult& Out) const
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
[[nodiscard]] std::optional<FString> DescribeImporterUnavailable (
	const CRegistryView& View,
	SRecordId Record,
	const SAssetData& Data)
{
	SRecordBuildPlan plan;
	if (GetRecordBuildPlan(View, Record, Data, plan) || !plan.bNoBuild || plan.Importer == nullptr
		|| GetExternalTool(*plan.Importer).IsEmpty())
	{
		return std::nullopt;
	}
	const FString prefix = FString::Format("{}: ", FormatDiagnosticCode(Imp010));
	return plan.Failure.StartsWith(prefix.View())
		? FString(plan.Failure.View().RightChop(prefix.Len()))
		: std::move(plan.Failure);
}

// The build of SubId (0: the main asset) among Builds: the first request for it, as the build service's plan takes it.
[[nodiscard]] const SBuildRequest* FindBuild (std::span<const SBuildRequest> Builds, uint64 SubId) noexcept
{
	const auto request = std::find_if(
		Builds.begin(), Builds.end(), [SubId] (const SBuildRequest& Build) { return Build.SubId == SubId; });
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


std::optional<SBuildExclusion> FindBuildExclusion (
	const SRecordBuilds& Builds,
	const SBuildRequest* Request,
	ETarget Target)
{
	if (Request == nullptr)
	{
		return SBuildExclusion {
			FString::Format("its importer {} names no build for it, so it is never built", Builds.Importer), false
		};
	}
	if (FStringView(GetTargetDesc(Target).Rhi) != "None")
	{
		return std::nullopt;
	}
	const std::optional<SRegisteredBuilder> builder = CBuilderRegistry::Get().Find(Request->Builder);
	if (builder && builder->Builder != nullptr && builder->Builder->GetInfo().bNeedsRhi)
	{
		return SBuildExclusion {
			FString::Format(
				"the {} builder needs an RHI, and target {} has none", builder->Builder->GetInfo().Name,
				GetTargetDesc(Target).Name),
			true
		};
	}
	return std::nullopt;
}
}


struct CStoredCookRules::SImpl
{
	SImpl (const CRulesEngine& InRegistryRules, ETarget InTarget)
		: RegistryRules(InRegistryRules)
		, Target(InTarget)
		, Rules(InRegistryRules.GetMounts(), InTarget)
	{}

	[[nodiscard]] SCookRule Get (const CRegistryView& View, const SAssetData& Data, bool bAllStored)
	{
		if (bAllStored || Rules.IsStored(Data))
		{
			return SCookRule { GetTables(View).Assets.CookRule[Data.Record.Value], FString() };   // Data is a file's record: its row
		}
		const auto [it, bInserted] = Resolved.try_emplace(Data.Id64.Value);
		const uint64 metaHash = GetMetaHash(View, Data.Record);
		if (bInserted || it->second.Revision != Data.Revision || it->second.MetaHash != metaHash)
		{
			it->second = { Data.Revision, metaHash, Rules.Resolve(View, Data, false).Rule };
			++ResolvedCount;
		}
		return SCookRule { it->second.Rule, FString() };
	}

	// The hash of the meta of File, a file's record, as its FILES row holds it.
	[[nodiscard]] static uint64 GetMetaHash (const CRegistryView& View, SRecordId File)
	{
		const SRegistryTables& tables = GetTables(View);
		return tables.Files.MetaHash[tables.Assets.File[File.Value]];
	}


	struct SResolved
	{
		uint64 Revision = 0u;   // the one that last changed the record
		uint64 MetaHash = 0u;
		ECookRule Rule = ECookRule::Auto;
	};


	const CRulesEngine& RegistryRules;
	ETarget Target;
	CCookRules Rules;                                 // for the target
	std::unordered_map<uint64, SResolved> Resolved;   // by the file's asset id
	uint32 ResolvedCount = 0u;
};


CStoredCookRules::CStoredCookRules (const CRulesEngine& RegistryRules, ETarget Target)
	: Impl(std::make_unique<SImpl>(RegistryRules, Target))
{}

CStoredCookRules::~CStoredCookRules () = default;

uint32 CStoredCookRules::GetResolvedCount () const noexcept
{
	return Impl->ResolvedCount;
}

void CStoredCookRules::TakeEditedMetas (const CRegistryView& View, std::vector<SAssetId64>& Out)
{
	std::erase_if(Impl->Resolved, [&] (const auto& Entry)
	{
		const std::optional<SRecordId> file = View.Find(SAssetId64 { Entry.first });
		if (file && !file->IsSubEntry() && SImpl::GetMetaHash(View, *file) == Entry.second.MetaHash)
		{
			return false;
		}
		Out.push_back(SAssetId64 { Entry.first });
		return true;
	});
}


struct CCookMembers::SImpl
{
	const CRegistryView& View;
	ETarget Target;
	bool bDevelopmentContent = false;
	std::unique_ptr<CCookRules> OwnRules;   // null with Stored
	CStoredCookRules::SImpl* Stored = nullptr;
	bool bAllStored = false;   // no rule file in the registry makes a rule depend on the target

	[[nodiscard]] CCookRules& GetRules () noexcept { return Stored != nullptr ? Stored->Rules : *OwnRules; }

	[[nodiscard]] SCookRule GetRule (const SAssetData& File)
	{
		return Stored != nullptr ? Stored->Get(View, File, bAllStored) : OwnRules->Get(View, File);
	}
};


CCookMembers::CCookMembers (
	const CMountTable& Mounts,
	const CRegistryView& View,
	ETarget Target,
	bool bDevelopmentContent)
	: Impl(new SImpl { View, Target, bDevelopmentContent, std::make_unique<CCookRules>(Mounts, Target) })
{}

CCookMembers::CCookMembers (const CRegistryView& View, CStoredCookRules& Rules, bool bDevelopmentContent)
	: Impl(new SImpl {
		View, Rules.Impl->Target, bDevelopmentContent, nullptr, Rules.Impl.get(),
		Rules.Impl->RegistryRules.IsCookRuleSameForEveryTarget()
	})
{}

CCookMembers::~CCookMembers () = default;

void CCookMembers::ApplyValidation (SDiagnostic& Result)
{
	Impl->GetRules().ApplyValidation(Result);
}

void CCookMembers::VisitFile (SRecordId File, TFunctionRef<void(SCookMember& Member)> Visit)
{
	const CRegistryView& view = Impl->View;
	SAssetData file;
	if (!view.GetRecord(File, file))
	{
		return;
	}
	// Its members the cook may convert: the file's record when its kind is one, then its sub-assets of such a kind.
	std::vector<SAssetData> members;
	if (GetCookKind(file) == ECookKind::Cooked)
	{
		members.push_back(file);
	}
	view.ForEachSubEntry(File, [&] (SRecordId Sub)
	{
		SAssetData sub;
		if (view.GetRecord(Sub, sub) && GetCookKind(sub) == ECookKind::Cooked)
		{
			members.push_back(std::move(sub));
		}
	});
	if (members.empty())
	{
		return;
	}
	const std::optional<SRecordBuilds> builds = GetRecordBuilds(view, File, file);
	std::optional<SCookRule> fileRule;   // read once, for the first member that gets that far
	for (SAssetData& data : members)
	{
		const bool bSub = data.Record.IsSubEntry();
		const SBuildRequest* const request = builds ? FindBuild(builds->Builds, data.Id.SubId) : nullptr;
		if (bSub && request == nullptr)
		{
			continue;   // a sub-asset nothing builds (a glTF's image: and mesh:<name> entries): a reference to it is COOK001 (RunCook, step 4)
		}
		const auto exclude = [&] (FString Reason, bool bTarget)
		{
			SCookMember member;
			member.Membership = bTarget ? ECookMembership::TargetExcluded : ECookMembership::Excluded;
			member.Data = std::move(data);
			member.Reason = std::move(Reason);
			Visit(member);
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
		if (!fileRule)
		{
			fileRule = Impl->GetRule(file);
		}
		const SCookRule& rule = *fileRule;
		if (rule.Rule == ECookRule::Never || rule.Rule == ECookRule::EditorOnly
			|| (rule.Rule == ECookRule::DevelopmentOnly && !Impl->bDevelopmentContent))
		{
			exclude(
				FString::Format(
					"Cook: {} ({}){}", enum_::ToString(rule.Rule), rule.Source,
					rule.Rule == ECookRule::DevelopmentOnly ? "; --development-content cooks it" : ""),
				false);
			continue;
		}
		if (builds)
		{
			if (std::optional<SBuildExclusion> why = FindBuildExclusion(*builds, request, Impl->Target))
			{
				exclude(std::move(why->Reason), why->bTarget);
				continue;
			}
		}
		else if (std::optional<FString> why = DescribeImporterUnavailable(view, File, file))
		{
			// M9c decision 41: a cook-set member whose tool is missing on this machine (an ImporterUnavailable record of a
			// tool importer) has no build here.
			SCookMember member;
			member.Membership = ECookMembership::Unavailable;
			member.Data = std::move(data);
			member.Rule = rule;
			member.Reason = std::move(*why);
			Visit(member);
			continue;
		}
		SCookMember member;
		member.Membership = ECookMembership::Member;
		member.Data = std::move(data);
		member.Rule = rule;
		Visit(member);
	}
}
}
