#include "Assets/Meta/Migrations.h"

#include <algorithm>
#include <iterator>
#include <optional>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaVerbs.h"
#include "Assets/Meta/MigrateInput.h"
#include "Assets/Meta/MigrateMaterials.h"
#include "Assets/Meta/MigrateModels.h"
#include "Assets/Meta/MigrateTextures.h"
#include "Assets/Meta/OpSummary.h"
#include "Assets/Vcs/VcsFileOps.h"
#include "Assets/Vcs/VcsProvider.h"
#include "Config/Config.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/CanonicalEmitter.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeYaml.h"
#include "Unicode/DisplayText.h"


namespace frt::assets
{
namespace
{
using FMigrateRun = SMigrateResult (*)(const SMigrateContext& Context);

/**
 * The material migrations, the input one, the texture one and the model one are dev only (MigrateMaterials.h, MigrateInput.h,
 * MigrateTextures.h, MigrateModels.h; M7's conventions: FRT_WITH_DEV_TOOLS), while this table is compiled into every build
 * for the hosts' gate (FindMigrationGap reads names and availability alone). A build without dev tools keeps their entries
 * with no function, so it links without them; it has no AssetTool to run them, and a plan there would call the missing
 * function an engine bug (PlanMigrations' InternalError).
 */
#if FRT_WITH_DEV_TOOLS
constexpr FMigrateRun MaterialRefsRun = &MigrateMaterialRefs;
constexpr FMigrateRun DocumentsMaterialRun = &MigrateDocumentsMaterial;
constexpr FMigrateRun DocumentsInputRun = &MigrateDocumentsInput;
constexpr FMigrateRun TextureColorSpacesRun = &MigrateTextureColorSpaces;
constexpr FMigrateRun ModelMaterialsRun = &MigrateModelMaterials;
#else
constexpr FMigrateRun MaterialRefsRun = nullptr;
constexpr FMigrateRun DocumentsMaterialRun = nullptr;
constexpr FMigrateRun DocumentsInputRun = nullptr;
constexpr FMigrateRun TextureColorSpacesRun = nullptr;
constexpr FMigrateRun ModelMaterialsRun = nullptr;
#endif

/**
 * `documents` migrates per kind (M7 decision 19), each part with its function and recorded under its own name. A part
 * counts only while its step is available too.
 */
constexpr SMigrationPart DocumentsParts[] = {
	{ "material", "documents.material", "M7", true, DocumentsMaterialRun },
	{ "input", "documents.input", "M10", true, DocumentsInputRun },
};

/**
 * §14.8's order, which `migrate --all` runs (Migrations.h). Each content migration runs from a build with its step's
 * availability changed but not committed, the content commit lands first, then the one-line commit that makes the step
 * available (M7 decision 19): texture-colorspaces (M8) became available after C8's content commit, model-materials (M9a)
 * after C9's (2ce29430, which recorded it in the engine's and both templates' Schemas/Migrations.yml), and the part
 * documents.input after the commit that turned the templates' input files into documents.
 */
constexpr SMigrationStep Steps[] = {
	{ "metas", "M4", true, {}, &RunMigrateMetasStep },
	{ "material-refs", "M7", true, {}, MaterialRefsRun },
	{ "documents", "M7", true, DocumentsParts },
	{ "texture-colorspaces", "M8", true, {}, TextureColorSpacesRun },
	{ "model-materials", "M9a", true, {}, ModelMaterialsRun },
};

// SetMigrationStepsForTest's table; empty: Steps.
std::span<const SMigrationStep> TestSteps;

std::span<const SMigrationStep> GetCurrentSteps () noexcept
{
	return TestSteps.empty() ? std::span<const SMigrationStep>(Steps) : TestSteps;
}

[[nodiscard]] bool IsRecorded (const SMigrationsFile& File, FStringView Name) noexcept
{
	return std::any_of(
		File.Applied.begin(), File.Applied.end(),
		[&] (const FString& Applied) { return Applied.View().Equals<ESearchCase::IgnoreCaseAscii>(Name); });
}

// Available, and when it migrates per kind, with an available part (Migrations.h: a part counts only while its step is).
[[nodiscard]] bool IsRunnable (const SMigrationStep& Step) noexcept
{
	return Step.bAvailable
		&& (Step.Parts.empty()
			|| std::any_of(
				Step.Parts.begin(), Step.Parts.end(), [] (const SMigrationPart& Part) { return Part.bAvailable; }));
}

// "metas, material-refs" (the runnable steps), for a refusal.
[[nodiscard]] FString DescribeSteps (bool bRunnableOnly)
{
	FString names;
	for (const SMigrationStep& step : GetCurrentSteps())
	{
		if (!bRunnableOnly || IsRunnable(step))
		{
			names += names.IsEmpty() ? "" : ", ";
			names += step.Name;
		}
	}
	return names.IsEmpty() ? FString("none") : names;
}

/**
 * A step's (or a part's) run that may be recorded (Migrations.h, SMigrateResult): complete by its own word, with no file
 * left for a person and no error. A file in Refused keeps it unrecorded whatever bComplete says; Problems never decide.
 */
[[nodiscard]] bool IsComplete (const SMigrateResult& Result) noexcept
{
	return Result.bComplete && Result.Refused.empty() && Result.Error.IsEmpty();
}

// A part's result into its step's: the step is complete while every part is.
void Merge (SMigrateResult& Into, SMigrateResult&& Part)
{
	Into.bComplete = Into.bComplete && IsComplete(Part);
	Into.Changed += Part.Changed;
	Into.Refused.insert(
		Into.Refused.end(), std::make_move_iterator(Part.Refused.begin()), std::make_move_iterator(Part.Refused.end()));
	Into.Problems.insert(
		Into.Problems.end(), std::make_move_iterator(Part.Problems.begin()),
		std::make_move_iterator(Part.Problems.end()));
	if (!Part.Error.IsEmpty())
	{
		Into.Error += Into.Error.IsEmpty() ? "" : "; ";
		Into.Error += Part.Error;
	}
}

/**
 * One function of the table, a step's or a part's (What names it for an error): its run over Context, then, once the run
 * is complete, the record of Recorded, or in a dry run, which records nothing, Recorded added to DryRunRecorded instead,
 * the names the functions after it see as recorded (SMigrateContext::DryRunRecorded); a record that cannot be written
 * leaves it incomplete. Nothing runs while the writer's journal holds an unfinished operation: the host finishes one at its
 * start, so this one could not be finished. Its files are half way (moved and not written, say), and a step that finds
 * nothing left to do among them would be recorded over a root that is not migrated.
 */
SMigrateResult RunAndRecord (
	FStringView What,
	FMigrateRun Run,
	FStringLiteral Recorded,
	const SMigrateContext& Context,
	std::vector<FStringLiteral>& DryRunRecorded)
{
	SMigrateResult result;
	if (Run == nullptr)
	{
		result.Error = FString::Format("{} has no function", What);
		return result;
	}
	if (const std::optional<SOpJournalEntry> unfinished =
		Context.Writer != nullptr ? Context.Writer->GetUnfinished() : std::nullopt;
		unfinished.has_value())
	{
		if (const FString why = Context.Writer->GetWhyItWaits(); !why.IsEmpty())
		{
			result.Error = FString::Format(
				"{} was not run, and nothing else in the root is written until a person has decided: {}", What,
				DescribeWaitingOp(unfinished->Op, why));
			return result;
		}
		result.Error = FString::Format(
			"{} was not run: the operation '{}' is unfinished in {}. The next start tries to finish it and says what it cannot "
			"write; nothing else in the root is written until then",
			What, unfinished->Op.Verb, unicode::ToDisplayText(FString::FromPath(Context.Writer->GetJournalPath())));
		return result;
	}
	SMigrateContext context = Context;
	context.DryRunRecorded = DryRunRecorded;
	result = Run(context);
	if (!IsComplete(result))
	{
		return result;
	}
	if (Context.bDryRun)
	{
		DryRunRecorded.push_back(Recorded);
		return result;
	}
	FString error;
	if (!RecordMigration(Context.Root, Recorded, Context.Provider, &error))
	{
		result.bComplete = false;
		result.Error = FString::Format("{} was not recorded: {}", Recorded, error);
	}
	return result;
}

// Whether Root's file lists Name; an unreadable file lists nothing.
[[nodiscard]] bool IsRecordedIn (const std::filesystem::path& Root, FStringView Name)
{
	SMigrationsFile file;
	return ReadMigrations(Root, file) && IsRecorded(file, Name);
}

/**
 * Step's run: its function, or, for a step that migrates per kind, each available part's in the table's order, each
 * recorded on its own once complete (M7 decision 19), whatever the root records already (a stray a part's MIG002 names is
 * migrated by running the step again - after `material-refs` for a legacy material below version 4, which documents
 * refuses -, decision 20; a part's second run changes nothing else), but for the parts Context.SkipParts names: `--all`
 * runs only what the root does not record. The result is complete while every part that ran is, and says of each part what
 * became of it. A dry run adds to DryRunRecorded what each complete function would have recorded (RunAndRecord).
 */
SMigrateResult RunStep (
	const SMigrationStep& Step,
	const SMigrateContext& Context,
	std::vector<FStringLiteral>& DryRunRecorded)
{
	if (!IsRunnable(Step))
	{
		SMigrateResult result;
		result.Error = FString::Format("the step {} is not available in this engine", Step.Name);
		return result;
	}
	if (Step.Parts.empty())
	{
		return RunAndRecord(FString::Format("the step {}", Step.Name), Step.Run, Step.Name, Context, DryRunRecorded);
	}
	SMigrateResult result;
	result.bComplete = true;
	for (const SMigrationPart& part : Step.Parts)
	{
		if (!part.bAvailable)
		{
			continue;
		}
		SMigratePartResult& outcome = result.Parts.emplace_back();
		outcome.Name = part.Name;
		outcome.Recorded = part.Recorded;
		outcome.bWasRecorded = IsRecordedIn(Context.Root, part.Recorded);
		if (std::any_of(
			Context.SkipParts.begin(), Context.SkipParts.end(),
			[&] (FStringLiteral Name) { return FStringView(Name) == FStringView(part.Recorded); }))
		{
			outcome.bSkipped = true;
			outcome.bComplete = true;
			outcome.bRecorded = outcome.bWasRecorded;
			continue;
		}
		SMigrateResult ran = RunAndRecord(
			FString::Format("the part {}", part.Recorded), part.Run, part.Recorded, Context, DryRunRecorded);
		outcome.bComplete = IsComplete(ran);
		outcome.bRecorded = IsRecordedIn(Context.Root, part.Recorded);
		outcome.Changed = ran.Changed;
		outcome.Refused = static_cast<uint32>(ran.Refused.size());
		Merge(result, std::move(ran));
	}
	return result;
}

// Why a runnable step cannot run (an engine bug): it, or an available part of it, has no function. Empty: it can.
[[nodiscard]] FString DescribeMissingFunction (const SMigrationStep& Step)
{
	if (Step.Parts.empty())
	{
		return Step.Run == nullptr
			? FString::Format("migrate {}: the step is available but has no function (an engine bug)", Step.Name)
			: FString();
	}
	for (const SMigrationPart& part : Step.Parts)
	{
		if (part.bAvailable && part.Run == nullptr)
		{
			return FString::Format(
				"migrate {}: the part {} is available but has no function (an engine bug)", Step.Name, part.Recorded);
		}
	}
	return FString();
}

constexpr FStringLiteral TopLevelKeys[] = { "FormatVersion", "Applied" };
constexpr reflect::SEmitRule TopLevelRule = { .Path = "", .KeyOrder = TopLevelKeys, .bKeyOrderOnly = true };

bool Refuse (SDiagnostic* OutError, FString Message, uint32 Line = 0u, uint32 Column = 0u)
{
	if (OutError != nullptr)
	{
		*OutError = SDiagnostic {};
		OutError->Severity = ESeverity::Error;
		OutError->Code = Mig001;
		OutError->File = FString(MigrationsFile);
		OutError->Line = Line;
		OutError->Column = Column;
		OutError->Message = std::move(Message);
	}
	return false;
}
}


std::span<const SMigrationStep> GetMigrationSteps () noexcept
{
	return GetCurrentSteps();
}

const SMigrationStep* FindMigrationStep (FStringView Name) noexcept
{
	for (const SMigrationStep& step : GetCurrentSteps())
	{
		if (Name.Equals<ESearchCase::IgnoreCaseAscii>(step.Name))
		{
			return &step;
		}
	}
	return nullptr;
}

void SetMigrationStepsForTest (std::span<const SMigrationStep> Table) noexcept
{
	TestSteps = Table;
}

std::filesystem::path GetMigrationsPath (const std::filesystem::path& Root)
{
	return Root / "Schemas" / "Migrations.yml";
}

bool ReadMigrations (const std::filesystem::path& Root, SMigrationsFile& Out, SDiagnostic* OutError)
{
	Out = SMigrationsFile {};
	const std::filesystem::path path = GetMigrationsPath(Root);
	const std::optional<platform::SFileStat> stat = platform::Stat(path);
	if (!stat.has_value())
	{
		return true;
	}
	Out.bExists = true;
	FString error;
	const std::optional<std::vector<uint8>> bytes =
		stat->bDirectory ? std::nullopt : platform::ReadFileBytesUncached(path, &error);
	if (!bytes.has_value())
	{
		return Refuse(
			OutError,
			FString::Format(
				"{} cannot be read: {}", unicode::ToDisplayText(FString::FromPath(path)),
				error.IsEmpty() ? FStringView("a directory") : error.View()));
	}
	const FStringView text(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size()));
	reflect::CDataTree tree;
	SDiagnostic parseError;
	if (!reflect::ParseYaml(text, tree, &parseError))
	{
		if (const uint32 conflict = FindConflictLine(text); conflict != 0u)
		{
			return Refuse(OutError, FString::Format("{} {}", MigrationsFile, DescribeConflict(conflict)), conflict, 1u);
		}
		return Refuse(
			OutError, FString::Format("{} is not YAML: {}", MigrationsFile, parseError.Message), parseError.Line,
			parseError.Column);
	}
	const reflect::HDataNode root = tree.GetRoot();
	if (!root.IsMap())
	{
		return Refuse(OutError, FString::Format("{} holds no map", MigrationsFile));
	}
	const reflect::HDataNode version = root.FindChild("FormatVersion");
	const std::optional<int64> number = version ? version.AsInt64() : std::nullopt;
	if (!number.has_value() || *number < 1)
	{
		return Refuse(
			OutError, FString::Format("{} has no FormatVersion", MigrationsFile), version ? version.GetLine() : 0u);
	}
	if (*number > static_cast<int64>(MigrationsFormatVersion))
	{
		Out.bNewerFormat = true;
		return Refuse(
			OutError,
			FString::Format(
				"{} is FormatVersion {}, newer than this engine's {}: written by a newer engine", MigrationsFile,
				*number, MigrationsFormatVersion),
			version.GetLine());
	}
	const reflect::HDataNode applied = root.FindChild("Applied");
	if (!applied)
	{
		return true;
	}
	if (!applied.IsSequence())
	{
		return Refuse(
			OutError, FString::Format("{}: Applied is not a list of step names", MigrationsFile), applied.GetLine(),
			applied.GetColumn());
	}
	for (const reflect::SDataChild& item : applied.GetChildren())
	{
		const std::optional<FStringView> name = item.Value.IsScalar() ? item.Value.AsText() : std::nullopt;
		if (!name.has_value() || name->IsEmpty())
		{
			return Refuse(
				OutError, FString::Format("{}: Applied holds something that is no step name", MigrationsFile),
				item.Value.GetLine(), item.Value.GetColumn());
		}
		Out.Applied.emplace_back(*name);
	}
	return true;
}

bool EmitMigrations (std::span<const FString> Applied, FString& Out, SDiagnostic* OutError)
{
	std::vector<FString> names(Applied.begin(), Applied.end());
	std::sort(names.begin(), names.end(), [] (const FString& A, const FString& B) { return A.View() < B.View(); });
	names.erase(std::unique(names.begin(), names.end()), names.end());

	reflect::CDataTreeBuilder builder;
	builder.BeginMap(0u, 0u);
	builder.Key("FormatVersion", 0u, 0u);
	FString version;
	version.AppendNumber(MigrationsFormatVersion);
	builder.Scalar(version.View(), reflect::EScalarStyle::Plain, 0u, 0u);
	builder.Key("Applied", 0u, 0u);
	builder.BeginSequence(0u, 0u);
	for (const FString& name : names)
	{
		// Quoted in, so a name that spells a number stays text; the emitter drops quotes nothing needs.
		builder.Scalar(name.View(), reflect::EScalarStyle::DoubleQuoted, 0u, 0u);
	}
	builder.End();
	builder.End();
	reflect::CDataTree tree;
	if (!builder.Finish(tree, OutError))
	{
		return false;
	}
	const reflect::SEmitPolicy policy = { .Rules = std::span(&TopLevelRule, 1u) };
	return reflect::EmitCanonical(tree, policy, Out, OutError);
}

std::vector<FStringLiteral> GetMissingMigrations (const SMigrationsFile& File)
{
	// Recorded names against the available steps' names, a part-split step's being its available parts' (M7 decision 19):
	// a recorded name this engine has no available step for (a newer engine's, or one it marks unavailable) is no gap.
	std::vector<FStringLiteral> missing;
	for (const SMigrationStep& step : GetCurrentSteps())
	{
		for (const FStringLiteral name : GetMigrationRecordedNames(step))
		{
			if (!IsRecorded(File, name))
			{
				missing.push_back(name);
			}
		}
	}
	return missing;
}

std::vector<FStringLiteral> GetMigrationRecordedNames (const SMigrationStep& Step)
{
	std::vector<FStringLiteral> names;
	if (!Step.bAvailable)
	{
		return names;
	}
	if (Step.Parts.empty())
	{
		names.push_back(Step.Name);
		return names;
	}
	for (const SMigrationPart& part : Step.Parts)
	{
		if (part.bAvailable)
		{
			names.push_back(part.Recorded);
		}
	}
	return names;
}

SMigratePlan PlanMigrations (FStringView Step, const std::filesystem::path& Root)
{
	SMigratePlan plan;
	if (!Step.IsEmpty())
	{
		const SMigrationStep* step = FindMigrationStep(Step);
		if (step == nullptr)
		{
			plan.UsageError = FString::Format("migrate: no step '{}' ({})", Step, DescribeSteps(false));
			return plan;
		}
		if (!IsRunnable(*step))
		{
			plan.UsageError = FString::Format(
				"migrate {}: arrives with {}; this engine has {}", step->Name, step->Milestone, DescribeSteps(true));
			return plan;
		}
		plan.Steps.push_back(step);
	}
	SMigrationsFile file;
	SDiagnostic unreadable;
	if (!ReadMigrations(Root, file, &unreadable))
	{
		// No step could record itself there (RecordMigration reads the file first): a newer engine's root would get this
		// engine's content, and a malformed file would leave the content migrated but unrecorded.
		plan.Steps.clear();
		plan.Error = std::move(unreadable.Message);
		return plan;
	}
	if (Step.IsEmpty())
	{
		for (const SMigrationStep& step : GetCurrentSteps())
		{
			if (!IsRunnable(step))
			{
				continue;
			}
			const std::vector<FStringLiteral> names = GetMigrationRecordedNames(step);
			const bool bRecorded =
				std::all_of(names.begin(), names.end(), [&] (FStringLiteral Name) { return IsRecorded(file, Name); });
			(bRecorded ? plan.Recorded : plan.Steps).push_back(&step);
			if (!bRecorded)
			{
				std::copy_if(
					names.begin(), names.end(), std::back_inserter(plan.RecordedParts),
					[&] (FStringLiteral Name) { return IsRecorded(file, Name); });
			}
		}
	}
	for (const SMigrationStep* step : plan.Steps)
	{
		if (FString missing = DescribeMissingFunction(*step); !missing.IsEmpty())
		{
			plan.InternalError = std::move(missing);
			plan.Steps.clear();
			break;
		}
	}
	return plan;
}

bool RunMigrations (
	std::span<const SMigrationStep* const> Planned,
	const SMigrateContext& Context,
	TFunctionRef<void(const SMigrationStep& Step, const SMigrateResult& Result, const SMigrationStep* WaitsFor)> OnStep)
{
	bool bAllComplete = true;
	// A dry run: the first step that would write. Each later step would preview a tree that step has not written (a dry run
	// writes nothing), so it is not run: it would refuse what only the earlier step's run brings about.
	const SMigrationStep* writer = nullptr;
	// A dry run: what the complete steps (and parts) so far would have recorded. A step that would write nothing but its record
	// lets the next one preview, which sees these names as a run's step sees them in the file (SMigrateContext::DryRunRecorded):
	// texture-colorspaces, which refuses a root that does not record material-refs, previews after a material-refs that would
	// convert nothing, as the run records material-refs before it.
	std::vector<FStringLiteral> dryRunRecorded;
	for (const SMigrationStep* step : Planned)
	{
		const std::vector<FStringLiteral> names = GetMigrationRecordedNames(*step);
		// Context.Root's file lists every name of the step (an unreadable file lists none).
		const auto listsAll = [&]
		{
			SMigrationsFile file;
			return ReadMigrations(Context.Root, file) && !names.empty()
				&& std::all_of(
					names.begin(), names.end(), [&] (FStringLiteral Name) { return IsRecorded(file, Name); });
		};
		const bool bWasRecorded = listsAll();
		if (writer != nullptr)
		{
			SMigrateResult waiting;
			waiting.bWasRecorded = bWasRecorded;
			waiting.bRecorded = bWasRecorded;
			OnStep(*step, waiting, writer);
			continue;
		}
		SMigrateResult result = RunStep(*step, Context, dryRunRecorded);
		result.bComplete = IsComplete(result);
		result.bWasRecorded = bWasRecorded;
		result.bRecorded = listsAll();
		bAllComplete = bAllComplete && result.bComplete;
		if (Context.bDryRun && result.Changed > 0u)
		{
			writer = step;
		}
		OnStep(*step, result, nullptr);
	}
	return bAllComplete;
}

bool ParseMaterialUseFiles (
	FStringView Value,
	const std::filesystem::path& Base,
	std::vector<std::filesystem::path>& Out,
	FString& Error)
{
	Out.clear();
	if (Value.IsEmpty())
	{
		Error = "names no file (--material-uses=<file>[,<file>...], each a material-use recording)";
		return false;
	}
	FStringView rest = Value;
	while (true)
	{
		const SStringSplit split = rest.SplitFirst(',');
		const FStringView name = split ? split.Left : rest;
		if (name.IsEmpty())
		{
			Error = FString::Format("'{}' holds an empty file name", Value);
			return false;
		}
		std::filesystem::path path = name.ToPath();
		if (path.is_relative())
		{
			path = Base / path;
		}
		path = path.lexically_normal();
		const std::optional<platform::SFileStat> stat = platform::Stat(path);
		if (!stat.has_value() || stat->bDirectory)
		{
			Error = FString::Format("{} is no file", unicode::ToDisplayText(FString::FromPath(path)));
			return false;
		}
		if (std::find(Out.begin(), Out.end(), path) == Out.end())
		{
			Out.push_back(std::move(path));
		}
		if (!split)
		{
			return true;
		}
		rest = split.Right;
	}
}

bool RecordMigration (const std::filesystem::path& Root, FStringView Step, IVcsProvider* Provider, FString* OutError)
{
	const auto make = [&Root, Step] (FString& OutWhy) -> std::optional<FString>
	{
		SMigrationsFile file;
		SDiagnostic error;
		FString text;
		if (!ReadMigrations(Root, file, &error))
		{
			OutWhy = error.Message;
			return std::nullopt;
		}
		if (std::any_of(
			file.Applied.begin(), file.Applied.end(),
			[Step] (const FString& Name) { return Name.View().Equals<ESearchCase::IgnoreCaseAscii>(Step); }))
		{
			return std::nullopt;
		}
		file.Applied.emplace_back(Step);
		if (!EmitMigrations(file.Applied, text, &error))
		{
			OutWhy = error.Message;
			return std::nullopt;
		}
		return text;
	};
	// Asked once before anything is checked out: the step may be there already.
	FString why;
	const bool bRecorded =
		make(why).has_value() ? AddToSharedFile(GetMigrationsPath(Root), Provider, make, why) : why.IsEmpty();
	if (!bRecorded && OutError != nullptr)
	{
		*OutError = std::move(why);
	}
	return bRecorded;
}

std::optional<SDiagnostic> FindMigrationGap (
	const std::filesystem::path& Root,
	FStringView RootMountPath,
	bool bEngine,
	bool* OutNewerEngine)
{
	SMigrationsFile file;
	SDiagnostic error;
	FString message;
	const FStringView command =
		bEngine ? FStringView("FRT.bat assets migrate --all --engine") : FStringView("FRT.bat assets migrate --all");
	if (OutNewerEngine != nullptr)
	{
		*OutNewerEngine = false;
	}
	const bool bRead = ReadMigrations(Root, file, &error);
	if (!bRead && file.bNewerFormat)
	{
		// Ahead of this engine: nothing here can fix the file, and migrate cannot read it either.
		message = FString::Format(
			"{} needs a newer engine: {}. Open it with that engine; this one writes nothing in it", RootMountPath,
			error.Message);
		if (OutNewerEngine != nullptr)
		{
			*OutNewerEngine = true;
		}
	}
	else if (!bRead)
	{
		message = FString::Format("{}: run {} after fixing it", error.Message, command);
	}
	else if (const std::vector<FStringLiteral> missing = GetMissingMigrations(file); !missing.empty())
	{
		FString steps;
		for (const FStringLiteral step : missing)
		{
			steps += steps.IsEmpty() ? "" : ", ";
			steps += step;
		}
		message = FString::Format(
			"{} is behind this engine: {} {} not list {} (run {})", RootMountPath, MigrationsFile,
			file.bExists ? "does" : "does not exist, so it does", steps, command);
	}
	else
	{
		return std::nullopt;
	}
	SDiagnostic gap;
	gap.Severity = ESeverity::Error;
	gap.Code = Mig001;
	gap.Subject = FString(RootMountPath);
	gap.File = FString(MigrationsFile);
	gap.Line = error.Line;
	gap.Column = error.Column;
	gap.Message = std::move(message);
	return gap;
}

bool IsMigrationGateOn (const config::CConfig& Config)
{
	return Config.Get("Assets", "MigrationGate", MigrationGateDefault);
}
}
