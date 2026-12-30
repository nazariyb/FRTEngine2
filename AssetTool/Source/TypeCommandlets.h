#pragma once

/**
 * The rules of the reflected types' verbs (TypeCommandlets.cpp) that Core-Test checks without running AssetTool
 * (Core-Test/AssetTool/TypeCommandletsTest.cpp): what the verbs say when a project's game module gave them no types, which
 * of a module's types the type registry refused (a lock written without them would drop their entries), and the TYPE002
 * problems a module's code has by itself, which no lock can fix. Header-only: Core-Test compiles no verb.
 */
#include <algorithm>
#include <filesystem>
#include <optional>
#include <span>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Meta/MetaFile.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Engine/GameModule.h"
#include "Platform/FileSystem.h"
#include "Reflect/SchemaLock.h"
#include "Reflect/TypeRegistry.h"

#include "Commandlet.h"


namespace frt::assettool::type_verbs
{
/**
 * Why a project run has no game types, for the lines that say what was not checked. The project names no module (its
 * GameModule was never loaded, so it has no name: CEngine::GetGameModuleError's text), the module is not built, or it did
 * not load (its load error).
 */
[[nodiscard]] inline FString DescribeMissingGameModule (const CCommandletContext& Context)
{
	if (Context.GameModule == nullptr || Context.GameModule->GetName().IsEmpty())
	{
		return "the project names no game module ([Game] Module)";
	}
	const FString& name = Context.GameModule->GetName();
	if (Context.GameModule->IsMissing() || Context.GameModule->GetLoadError().IsEmpty())
	{
		return FString::Format("the game module {} is not built (FRT.bat build builds it)", name);
	}
	return FString::Format("the game module {} did not load: {}", name, Context.GameModule->GetLoadError());
}

/**
 * The named types of Module (what a schema lock holds: structs, enums, flag enums, custom value types) that the type
 * registry refused, at registration or at FinalizeRegistrations (an unknown reference target, a `base` field, a broken
 * computed tag), and every type refused with one because it uses it. BuildSchemaLock leaves each out, so a lock written now
 * would drop its entry. Sorted by name. Main thread.
 */
[[nodiscard]] inline std::vector<FString> FindRefusedLockTypes (
	const reflect::CTypeRegistry& Registry,
	FStringView Module)
{
	std::vector<FString> names;
	for (uint32 i = 0u, count = Registry.GetCount(); i < count; ++i)
	{
		const reflect::STypeInfo* info = Registry.Get(static_cast<reflect::TypeId>(i));
		if (info == nullptr || !info->bRefused || info->Module != Module || info->Name.IsEmpty()
			|| info->Name.StartsWith('$'))
		{
			continue;
		}
		const reflect::EKind kind = info->Kind;
		if (kind == reflect::EKind::Struct || kind == reflect::EKind::Enum || kind == reflect::EKind::Flags
			|| kind == reflect::EKind::Custom)
		{
			names.emplace_back(info->Name);
		}
	}
	std::sort(names.begin(), names.end());
	return names;
}

/**
 * The TYPE002 problems of a module's live lock by itself (CheckSchemaLock of the lock against itself, where only the
 * checks of the live code can report): a former type name that a live type has as its name, one that two types share, and
 * the same of field names. No lock written can make them hold, so `schema-lock --update` writes nothing while there is one.
 */
[[nodiscard]] inline std::vector<SDiagnostic> CheckLiveLock (const reflect::SSchemaLock& Live, FStringView Subject)
{
	std::vector<SDiagnostic> problems;
	reflect::CheckSchemaLock(Live, Live, Subject, problems);
	return problems;
}

// File's text with every CR dropped, so a working copy git checked out with CRLF compares equal to the LF the writers
// write; nullopt when it cannot be read (missing included).
[[nodiscard]] inline std::optional<FString> ReadWithoutCarriageReturns (const std::filesystem::path& File)
{
	std::optional<FString> text = platform::ReadFileText(File, ETextFileEncoding::Raw);
	if (text.has_value() && text->Contains('\r'))
	{
		*text = text->Replace("\r", "");
	}
	return text;
}

/**
 * Whether `validate` checks the project's schema lock (TYPE002) in this run: always in a run over the whole project; in
 * a limited one (named paths, --staged) only when it is --staged and StagedFiles (absolute paths as the VCS lists them)
 * holds Lock itself, so that a commit of code alone is never refused for a lock its built module may not match yet (the
 * pre-commit hook runs whatever DLL is built), and a run over named paths never checks it.
 */
[[nodiscard]] inline bool IsProjectLockChecked (
	bool bLimited,
	bool bStaged,
	std::span<const FString> StagedFiles,
	const std::filesystem::path& Lock)
{
	if (!bLimited)
	{
		return true;
	}
	const FString lock = FString::FromPath(Lock.lexically_normal().make_preferred()).FoldCase();
	return bStaged && std::any_of(StagedFiles.begin(), StagedFiles.end(), [&] (const FString& File)
	{
		return FString::FromPath(File.ToPath().lexically_normal().make_preferred()).FoldCase() == lock;
	});
}


/**
 * What a module's committed schema lock says against the live code (`schema-lock` without --update, and `validate`'s
 * project lock check): the lock at Root/GetSchemaLockPath(Module) read (CRs dropped) and checked (CheckSchemaLock), a
 * lock of another module, a module with named types and no lock, and - with no lock to check against, when
 * bWithLiveProblems - what the code breaks by itself (CheckLiveLock). Every problem TYPE002 (a lock that does not parse:
 * its parse error, or the line where git left two versions) with Subject and File (relative to Root) set. Without
 * bWithLiveProblems nothing advises to run --update: that is what runs.
 */
struct SCommittedLockCheck
{
	reflect::SSchemaLock Live;
	std::optional<FString> Current;   // the committed file's text; nullopt when there is none
	std::vector<SDiagnostic> Problems;
	bool bReadable = true;      // the committed file parsed (or there is none)
	uint32 ConflictLine = 0u;   // the first line that git left in it in a merge (FindConflictLine); 0: none
};


[[nodiscard]] inline SCommittedLockCheck CheckCommittedLock (
	const reflect::CTypeRegistry& Registry,
	FStringView Module,
	const std::filesystem::path& Root,
	FStringView Subject,
	bool bEngine,
	bool bWithLiveProblems = true)
{
	SCommittedLockCheck out;
	out.Live = reflect::BuildSchemaLock(Registry, Module);
	const FString relative = reflect::GetSchemaLockPath(Module);
	out.Current = ReadWithoutCarriageReturns((Root / relative.ToPath()).make_preferred());
	const uint32 typeCount = static_cast<uint32>(out.Live.Types.size());
	const auto make = [&] (FString Message)
	{
		SDiagnostic problem;
		problem.Severity = ESeverity::Error;
		problem.Code = assets::Type002;
		problem.Subject = FString(Subject);
		problem.Message = std::move(Message);
		return problem;
	};
	if (out.Current.has_value())
	{
		reflect::SSchemaLock locked;
		SDiagnostic error;
		if (!reflect::ParseSchemaLock(*out.Current, locked, &error))
		{
			out.ConflictLine = assets::FindConflictLine(*out.Current);
			if (out.ConflictLine != 0u)
			{
				error = make(assets::DescribeConflict(out.ConflictLine));
				error.Line = out.ConflictLine;
				error.Column = 1u;
			}
			error.Subject = FString(Subject);
			out.Problems.push_back(std::move(error));
			out.bReadable = false;
		}
		else
		{
			if (locked.Module != Module)
			{
				out.Problems.push_back(make(FString::Format(
					"the lock is {}'s, not {}'s{}{}", locked.Module, Module,
					bWithLiveProblems ? ": run FRT.bat assets schema-lock --update" : "",
					bWithLiveProblems && bEngine ? " --engine" : "")));
			}
			reflect::CheckSchemaLock(locked, out.Live, Subject, out.Problems);
		}
	}
	else if (typeCount != 0u && bWithLiveProblems)
	{
		out.Problems.push_back(make(FString::Format(
			"{} registers {} reflected type{} and has no schema lock: FRT.bat assets schema-lock --update{} "
			"writes it",
			Module, typeCount, typeCount == 1u ? "" : "s", bEngine ? " --engine" : "")));
	}
	if (!out.Current.has_value() && bWithLiveProblems)
	{
		std::vector<SDiagnostic> self = CheckLiveLock(out.Live, Subject);
		out.Problems.insert(out.Problems.end(), self.begin(), self.end());
	}
	for (SDiagnostic& problem : out.Problems)
	{
		problem.File = relative;
	}
	return out;
}
}
