#include "Commandlet.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Meta/CodeUses.h"
#include "Assets/Meta/CodeUseScan.h"
#include "Assets/Pipeline/Rules.h"
#include "Platform/FileSystem.h"
#include "Unicode/DisplayText.h"

#include "RegistryRun.h"


/**
 * What the source code names of the assets: scan-code (design §13.2), and the scan that validate and fix give their checks.
 * The verb takes no writer lock: a source file is no mount's, and one is written whole and only as it was read, so it runs
 * beside an open editor.
 */
namespace frt::assettool
{
namespace
{
using unicode::ToDisplayText;

// The path of an absolute source file as the run's output has it: relative to the repository, where it is in it.
[[nodiscard]] FString DescribeFile (const CCommandletContext& Context, FStringView File)
{
	return platform::GetRelativePath(File.ToPath(), Context.GetMountRoot()).value_or(FString(File));
}

[[nodiscard]] FString DescribePlace (const CCommandletContext& Context, const assets::CodeUse_D& Use)
{
	return FString::Format("{}:{}:{}", DescribeFile(Context, Use.File), Use.Line, Use.Column);
}

// The mount path of what Use names; empty: nothing.
[[nodiscard]] FString GetTargetPath (const assets::CRegistryView& View, const assets::CodeUse_D& Use)
{
	std::optional<assets::SAssetData> target = assets::FindCodeTarget(View, Use);
	return target.has_value() ? std::move(target->MountPath) : FString();
}

/**
 * --fix: the GUID and the path of today into each use that a path alone or a former name leads to its asset, and into no
 * other: one without a problem stays as it is written, an empty hint included. One that names nothing, or an asset that no
 * GUID can name (yet), is listed as left, and keeps no other of its file from being written. How many of those that name a
 * whole asset could not be written.
 */
uint32 FixCode (
	const CCommandletContext& Context,
	const SRegistryRun& Run,
	const assets::CodeScan_D& Scan,
	std::span<const assets::CodeUse_D> Uses,
	bool bDryRun,
	uint32& OutFixed)
{
	const assets::CRegistryView& view = Run.View();
	std::vector<assets::CodePin_D> pins;
	uint32 refused = 0u;
	const std::vector<std::optional<SDiagnostic>> found = assets::CheckCodeUses(view, *Run.Mounts, Uses);
	for (size_t i = 0u; i < Uses.size(); ++i)
	{
		const assets::CodeUse_D& use = Uses[i];
		const std::optional<SDiagnostic>& problem = found[i];
		if (!problem.has_value())
		{
			continue;
		}
		const bool bDead = problem->Code == assets::kRef008;
		const FString why = bDead
			? FString("it names nothing, and what it shall name only a person can say")
			: assets::ExplainNoPin(view, use.Resolved);
		if (why.IsEmpty())
		{
			pins.push_back(assets::CodePin_D { use, Scan.Files.at(use.File).Hash, use.Resolved });
			continue;
		}
		refused += !bDead && use.Resolved.IsMainAsset() ? 1u : 0u;
		Context.Print(FString::Format("  left {}: {}", DescribePlace(Context, use), why));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "left")
			.AddString("file", DescribeFile(Context, use.File))
			.AddUInt("line", use.Line)
			.AddUInt("column", use.Column)
			.AddString("why", why));
	}
	const assets::CodePinResult_D result = assets::PinCodeUses(view, pins, bDryRun);
	for (const assets::CodeUse_D& use : result.Pinned)
	{
		const FString path = GetTargetPath(view, use);
		Context.Print(FString::Format(
			"  {} {}: {} \"{}\"", bDryRun ? "would write" : "wrote", DescribePlace(Context, use),
			use.Resolved.Guid.ToString(), ToDisplayText(path)));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "fix")
			.AddString("file", DescribeFile(Context, use.File))
			.AddUInt("line", use.Line)
			.AddUInt("column", use.Column)
			.AddString("guid", use.Resolved.Guid.ToString())
			.AddString("path", path)
			.AddBool("dryRun", bDryRun));
	}
	for (SDiagnostic problem : result.Refused)
	{
		problem.File = DescribeFile(Context, problem.File);
		problem.Subject = Context.GetMountName();
		PrintProblem(Context, problem);
	}
	if (!result.Notice.IsEmpty())
	{
		Context.Print(result.Notice);
	}
	OutFixed = static_cast<uint32>(result.Pinned.size());
	return refused + static_cast<uint32>(result.Refused.size());
}
}


assets::CodeScan_D ScanRunCode (const SRegistryRun& Run)
{
	return assets::ScanCodeFiles(assets::GetCodeFolders(*Run.Registry));
}

void AddUnreadCode (const CCommandletContext& Context, const assets::CodeScan_D& Scan, std::vector<SDiagnostic>& Out)
{
	for (const FString& file : Scan.Unread)
	{
		SDiagnostic& problem = Out.emplace_back();
		problem.Severity = ESeverity::Warning;
		problem.Subject = Context.GetMountName();
		problem.File = DescribeFile(Context, file);
		problem.Message =
			"cannot be read, so what its FRT_ASSET name was not checked (is it open in another program, or in UTF-16?)";
	}
}

/**
 * scan-code [--fix] [--dry-run]: every use of FRT_ASSET in the project's Source/ (with --engine, in Core/Source/), what it
 * names, and what is wrong with it (CheckCodeUse); --fix writes the right GUID and path into the uses that name an asset by
 * a path alone, a former GUID or a former path. The severities are the rule files' (`Validation:`), as for validate. Exit 1
 * for an error, for a use that names nothing unless the rules make that an info, for one that could not be fixed, for a file
 * that could not be read, and with --ci for any warning.
 */
int32 RunScanCode (CCommandletContext& Context)
{
	const bool bFix = Context.HasOption("fix");
	const bool bDryRun = Context.HasOption("dry-run");
	if (!Context.Arguments.empty())
	{
		return Context.Fail(ExitUsage, "scan-code: takes no argument: it reads every file of the source folder");
	}
	if (bFix && !bDryRun && Context.bReadOnly)
	{
		return Context.Fail(
			ExitUsage,
			"scan-code --fix writes source files: a read-only run (--ci, -Assets:ReadOnly=1) only lists what it would "
			"write, with --dry-run");
	}
	SRegistryRun run;
	if (const int32 result = OpenRegistry(Context, "scan-code", {}, run); result != ExitSuccess)
	{
		return result;
	}
	const assets::CRegistryView& view = run.View();
	assets::CodeScan_D scan = ScanRunCode(run);
	std::vector<assets::CodeUse_D> uses = assets::ResolveCodeUses(scan, view);
	uint32 fixed = 0u;
	uint32 refused = 0u;
	if (bFix)
	{
		refused = FixCode(Context, run, scan, uses, bDryRun, fixed);
		if (fixed > 0u && !bDryRun)
		{
			scan = ScanRunCode(run);
			uses = assets::ResolveCodeUses(scan, view);
		}
	}

	std::vector<SDiagnostic> problems;
	AddUnreadCode(Context, scan, problems);
	const assets::CRulesEngine& rules = run.Registry->GetRules();
	std::vector<SDiagnostic> ofTheRules;   // validate's to report
	const std::shared_ptr<const assets::SScanScope> scope = rules.OpenFolderScope(Context.GetMountName(), ofTheRules);
	bool bBad = refused > 0u || !scan.Unread.empty();
	bool bWarned = false;   // what only --ci does not let pass
	uint32 dead = 0u;
	uint32 byPath = 0u;
	uint32 stale = 0u;
	std::vector<std::optional<SDiagnostic>> found = assets::CheckCodeUses(view, *run.Mounts, uses);
	for (size_t i = 0u; i < uses.size(); ++i)
	{
		const assets::CodeUse_D& use = uses[i];
		std::optional<SDiagnostic>& problem = found[i];
		const uint32 code = problem.has_value() ? problem->Code : 0u;
		dead += code == assets::kRef008 ? 1u : 0u;
		byPath += code == assets::kRef010 ? 1u : 0u;
		stale += code == assets::Ref006 ? 1u : 0u;
		const FString path = GetTargetPath(view, use);
		const bool bGuid = use.Form == assets::CodeUseForm_E::GuidAndPath;
		Context.Print(FString::Format(
			"  {}  {}  {}", DescribePlace(Context, use), bGuid ? "guid" : "path",
			path.IsEmpty() ? FString("(nothing)") : FString(ToDisplayText(path))));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "use")
			.AddString("file", DescribeFile(Context, use.File))
			.AddUInt("line", use.Line)
			.AddUInt("column", use.Column)
			.AddString("form", bGuid ? "guid" : "path")
			.AddString("guid", bGuid ? use.Guid.ToString() : FString())
			.AddString("path", use.Path)
			.AddString("asset", path)
			.AddString("code", code != 0u ? FormatDiagnosticCode(code) : FString()));
		if (problem.has_value())
		{
			if (scope != nullptr)
			{
				rules.ApplyValidation(*scope, *problem);
			}
			bBad |= problem->Severity == ESeverity::Error
				|| (problem->Severity == ESeverity::Warning && code == assets::kRef008);
			bWarned |= problem->Severity == ESeverity::Warning;
			problems.push_back(std::move(*problem));
		}
	}
	if (!problems.empty())
	{
		Context.Print("Problems:");
	}
	for (const SDiagnostic& problem : problems)
	{
		PrintProblem(Context, problem);
	}
	const bool bClean = !bBad && !(Context.bCi && bWarned);
	Context.Print(FString::Format(
		"{} use(s) of FRT_ASSET in {} file(s): {} name(s) nothing, {} by path alone, {} stale{}{}{}", uses.size(),
		scan.Files.size(), dead, byPath, stale, refused > 0u ? FString::Format(", {} not fixed", refused) : FString(),
		scan.Unread.empty() ? FString() : FString::Format(", {} not read", scan.Unread.size()),
		!bClean && !bBad ? ": not clean (--ci allows no warning)" : ""));
	Context.PrintJson(CJsonObject()
		.AddString("kind", "summary")
		.AddString("verb", "scan-code")
		.AddUInt("files", scan.Files.size())
		.AddUInt("uses", uses.size())
		.AddUInt("dead", dead)
		.AddUInt("pathOnly", byPath)
		.AddUInt("stale", stale)
		.AddUInt("fixed", fixed)
		.AddUInt("refused", refused)
		.AddUInt("unread", scan.Unread.size())
		.AddBool("dryRun", bDryRun)
		.AddBool("clean", bClean));
	return bClean ? ExitSuccess : ExitProblems;
}
}
