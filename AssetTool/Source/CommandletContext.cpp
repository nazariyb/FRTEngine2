#include "Commandlet.h"

#include <algorithm>
#include <cstdio>
#include <optional>
#include <span>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Tools/ToolBridge.h"
#include "Config/Config.h"
#include "Platform/Platform.h"
#include "Project/Project.h"
#include "Unicode/DisplayText.h"


namespace frt::assettool
{
namespace
{
// Whole lines in one write each, flushed: a script reading the stream line by line, or a test
// reading both streams of a killed process, sees every line that was printed, never half of one.
void WriteLine (std::FILE* Stream, FStringView Line)
{
	std::fwrite(Line.GetData(), 1u, Line.Len(), Stream);
	std::fputc('\n', Stream);
	std::fflush(Stream);
}


// An option the host reads for every verb (AssetTool.cpp), and whether it is written with a value.
struct SHostOption
{
	FStringLiteral Name;
	bool bTakesValue = false;
};


constexpr SHostOption HostOptions[] = {
	{ "Run", true },
	{ "Project", true },
	{ "json", false },
	{ "ci", false },
	{ "engine", false },
	{ "help", false },
	{ "?", false },
};

// Body is an option without its dashes ("json", "Project=X", "Assets:ReadOnly=1").
bool IsKnownOption (FStringView Body, const SCommandlet* Commandlet)
{
	const SStringSplit nameAndValue = Body.SplitFirst('=');
	const FStringView name = nameAndValue ? nameAndValue.Left : Body;
	if (name.IsEmpty())
	{
		return false;
	}
	// No option's name, section or key holds whitespace: such an argument is text ("-label:Debug Width=5", one
	// quoted query), never a config override.
	for (const char ch : name)
	{
		if (ch == ' ' || ch == '\t')
		{
			return false;
		}
	}
	// -Section:Key=Value, a config override (CConfig::ApplyCommandLineArguments): the first ':' ends
	// the section. Without a value, a section or a key, it would be ignored there.
	if (const SStringSplit sectionAndKey = name.SplitFirst(':'))
	{
		return nameAndValue && !sectionAndKey.Left.IsEmpty() && !sectionAndKey.Right.IsEmpty();
	}
	for (const SHostOption& option : HostOptions)
	{
		if (name.Equals<ESearchCase::IgnoreCaseAscii>(option.Name))
		{
			return nameAndValue.bFound == option.bTakesValue;
		}
	}
	if (Commandlet != nullptr)
	{
		for (const FStringLiteral option : Commandlet->Options)
		{
			if (name.Equals<ESearchCase::IgnoreCaseAscii>(option))
			{
				return true;
			}
		}
	}
	return false;
}

// Argument, one before "--", is text of Commandlet's (a negated query term), not an option: the verb takes text,
// it has one dash, and it is no option of the host or the verb.
bool IsText (const FString& Argument, const SCommandlet* Commandlet)
{
	return Commandlet != nullptr && Commandlet->bTakesText && Argument.StartsWith('-') && !Argument.StartsWith("--")
		&& !IsKnownOption(Argument.View().RightChop(1u), Commandlet);
}

/**
 * Visits the positional arguments in order (GetOptionArguments' rules), with bVerbCandidate false for the text
 * IsText keeps (an argument with a dash before "--" is never a verb).
 */
template <typename TVisit>
void ForEachPositional (std::span<const FString> CommandLine, const SCommandlet* Commandlet, TVisit&& Visit)
{
	const size_t optionCount = GetOptionArguments(CommandLine).size();
	for (size_t i = 0u; i < CommandLine.size(); ++i)
	{
		const FString& argument = CommandLine[i];
		if (i == optionCount || project::HasProjectFileExtension(argument.ToPath()))
		{
			continue;   // the "--" itself, or the project
		}
		if (i < optionCount && argument.StartsWith('-'))
		{
			if (IsText(argument, Commandlet))
			{
				Visit(argument, false);
			}
			continue;
		}
		Visit(argument, true);
	}
}
}


std::span<const FString> GetOptionArguments (std::span<const FString> CommandLine)
{
	for (size_t i = 0u; i < CommandLine.size(); ++i)
	{
		if (CommandLine[i].View() == "--")
		{
			return CommandLine.first(i);
		}
	}
	return CommandLine;
}

std::optional<FString> FindVerb (std::span<const FString> CommandLine)
{
	if (std::optional<FString> run = platform::FindCommandLineValue(GetOptionArguments(CommandLine), "Run"))
	{
		return run;
	}
	std::optional<FString> verb;
	ForEachPositional(CommandLine, nullptr, [&] (const FString& Argument, bool)
	{
		if (!verb.has_value())
		{
			verb = Argument;
		}
	});
	return verb;
}

std::vector<FString> GetPositionalArguments (std::span<const FString> CommandLine, const SCommandlet* Commandlet)
{
	bool bVerbTaken = platform::FindCommandLineValue(GetOptionArguments(CommandLine), "Run").has_value();
	std::vector<FString> arguments;
	ForEachPositional(CommandLine, Commandlet, [&] (const FString& Argument, bool bVerbCandidate)
	{
		if (!bVerbTaken && bVerbCandidate)
		{
			bVerbTaken = true;
			return;
		}
		arguments.push_back(Argument);
	});
	return arguments;
}

std::optional<FString> FindUnknownOption (std::span<const FString> CommandLine, const SCommandlet* Commandlet)
{
	for (const FString& argument : GetOptionArguments(CommandLine))
	{
		if (argument.StartsWith('-') && !IsText(argument, Commandlet)
			&& !IsKnownOption(argument.View().RightChop(argument.StartsWith("--") ? 2u : 1u), Commandlet))
		{
			return argument;
		}
	}
	return std::nullopt;
}


// The run's build service and what it was made with (GetBuildService), destroyed service first; the DDC is the context's.
struct CCommandletContext::SBuildRun
{
	const assets::CAssetRegistry* Registry = nullptr;
	assets::ETarget Target = assets::ETarget::Win64_D3D12;
	std::unique_ptr<assets::CDdcChunkSource> ChunkSource;
	std::unique_ptr<assets::CBuildService> Service;

	~SBuildRun ()
	{
		Service.reset();
		ChunkSource.reset();
	}
};


CCommandletContext::CCommandletContext () = default;

CCommandletContext::~CCommandletContext ()
{
	ReleaseBuildService();
	// M9c (§13.1): the tools stop at exit, once no build service can ask them.
	if (bToolsConfigured)
	{
		assets::CExternalTools::Get().Shutdown();
	}
	Ddc.reset();
}

assets::CDerivedDataCache* CCommandletContext::GetDdc (FString* OutError)
{
	if (Ddc)
	{
		return Ddc.get();
	}
	auto ddc = std::make_unique<assets::CDerivedDataCache>();
	FString error;
	if (!ddc->OpenDefault(Config, &error))
	{
		if (OutError != nullptr)
		{
			*OutError = FString::Format("the derived-data cache cannot be opened: {}", error);
		}
		return nullptr;
	}
	Ddc = std::move(ddc);
	return Ddc.get();
}

void CCommandletContext::ConfigureTools ()
{
	if (bToolsConfigured || Config == nullptr)
	{
		return;
	}
	bToolsConfigured = true;
	assets::SToolSettings tools;
	tools.BlenderExe = Config->Get("Tools", "BlenderExe", FStringView());
	tools.BlenderProcesses = (std::max)(Config->Get("Tools", "BlenderProcesses", tools.BlenderProcesses), 1u);
	tools.IdleExitSec = Config->Get("Tools", "ToolIdleExitSec", tools.IdleExitSec);
	tools.TimeoutSec = Config->Get("Tools", "ToolTimeoutSec", tools.TimeoutSec);
	assets::ValidateToolTimeSettings(tools);
	tools.DdcRoot = assets::CDerivedDataCache::GetDefaultRoot(Config);
	assets::CExternalTools::Get().Configure(tools);
}

CJsonObject& AddToolCounters (CJsonObject& Summary)
{
	const assets::SExternalToolCounters tools = assets::CExternalTools::Get().GetCounters();
	return Summary.AddObject(
		"tools",
		CJsonObject()
			.AddUInt("located", tools.Locates)
			.AddUInt("started", tools.Starts)
			.AddUInt("exports", tools.Exports)
			.AddUInt("retries", tools.Retries)
			.AddUInt("kills", tools.Kills));
}

assets::CBuildService* CCommandletContext::GetBuildService (
	const assets::CAssetRegistry& Registry,
	assets::ETarget Target,
	FString* OutError)
{
	if (BuildRun && BuildRun->Registry == &Registry && BuildRun->Target == Target && BuildRun->Service)
	{
		return BuildRun->Service.get();
	}
	ReleaseBuildService();
	auto run = std::make_unique<SBuildRun>();
	run->Registry = &Registry;
	run->Target = Target;
	FString error;
	assets::CDerivedDataCache* const ddc = GetDdc(&error);
	if (ddc == nullptr)
	{
		if (OutError != nullptr)
		{
			*OutError = std::move(error);
		}
		return nullptr;
	}
	run->ChunkSource = std::make_unique<assets::CDdcChunkSource>(ddc->GetRoot());
	assets::SBuildServiceDesc desc;
	desc.Ddc = ddc;
	desc.Registry = &Registry;
	desc.Pool = WorkerPool;
	desc.ChunkSource = run->ChunkSource.get();
	desc.StateRoot = GetMountRoot();
	// The host took the mount's writer lock exactly when the run is not read-only (a bWritesProject verb).
	desc.bWriter = !bReadOnly && !desc.StateRoot.empty();
	desc.Target = Target;
	desc.VerifyPercent = Config != nullptr ? Config->Get("Ddc", "Verify", 0.0f) : 0.0f;
	run->Service = assets::CreateBuildService(desc, &error);
	if (!run->Service)
	{
		if (OutError != nullptr)
		{
			*OutError = std::move(error);
		}
		return nullptr;
	}
	BuildRun = std::move(run);
	return BuildRun->Service.get();
}

void CCommandletContext::ReleaseBuildService ()
{
	BuildRun.reset();
}

FStringView CCommandletContext::GetMountName () const
{
	if (bEngineOwner)
	{
		return "/Engine";
	}
	return ProjectRoot.empty() ? FStringView() : FStringView("/Project");
}

const std::filesystem::path& CCommandletContext::GetMountRoot () const
{
	return bEngineOwner ? EngineRoot : ProjectRoot;
}

std::optional<FString> CCommandletContext::FindOption (FStringView Name) const
{
	return platform::FindCommandLineValue(GetOptionArguments(CommandLine), Name);
}

bool CCommandletContext::HasOption (FStringView Name) const
{
	return platform::HasCommandLineSwitch(GetOptionArguments(CommandLine), Name);
}

void CCommandletContext::Print (FStringView Line) const
{
	if (!bJson)
	{
		WriteLine(stdout, Line);
	}
}

void CCommandletContext::PrintJson (const CJsonObject& Object) const
{
	if (bJson)
	{
		WriteLine(stdout, Object.ToString());
	}
}

void CCommandletContext::PrintJsonLine (FStringView Line) const
{
	if (bJson)
	{
		WriteLine(stdout, Line);
	}
}

void CCommandletContext::PrintText (FStringView Text) const
{
	if (!bJson)
	{
		std::fwrite(Text.GetData(), 1u, Text.Len(), stdout);
		std::fflush(stdout);
	}
}

void CCommandletContext::PrintError (FStringView Line) const
{
	WriteLine(stderr, Line);
}

void PrintProblem (const CCommandletContext& Context, const SDiagnostic& Problem)
{
	const FString code = Problem.Code != 0u ? FormatDiagnosticCode(Problem.Code) : FString("-");
	FString where;
	if (!Problem.File.IsEmpty())
	{
		where = Problem.Line > 0u
			? FString::Format(" ({}:{})", Problem.File, Problem.Line)
			: FString::Format(" ({})", Problem.File);
	}
	const FString field = Problem.FieldPath.IsEmpty() ? FString() : FString::Format(" {}", Problem.FieldPath);
	Context.Print(FString::Format(
		"  {:<8} {:<8} {}{}{}: {}", code, GetSeverityName(Problem.Severity), unicode::ToDisplayText(Problem.Subject),
		field, where, Problem.Message));
	Context.PrintJson(CJsonObject()
		.AddString("kind", "problem")
		.AddString("code", Problem.Code != 0u ? code.View() : FStringView())
		.AddString("severity", GetSeverityName(Problem.Severity))
		.AddString("subject", Problem.Subject)
		.AddString("file", Problem.File)
		.AddUInt("line", Problem.Line)
		.AddUInt("column", Problem.Column)
		.AddString("field", Problem.FieldPath)
		.AddString("message", Problem.Message));
}

int32 CCommandletContext::Fail (int32 ExitCode, FStringView Message) const
{
	return Fail(ExitCode, Message, CJsonObject());
}

int32 CCommandletContext::Fail (int32 ExitCode, FStringView Message, const CJsonObject& Extra) const
{
	PrintError(Message);
	if (bJson)
	{
		CJsonObject object;
		object.AddString("error", Message).AddInt("exitCode", ExitCode).AddFields(Extra);
		WriteLine(stdout, object.ToString());
	}
	return ExitCode;
}
}
