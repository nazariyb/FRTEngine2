#pragma once

#include <memory>
#include <vector>

#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/CodeUses.h"

#include "Commandlet.h"
#include "RegistryRun.h"


namespace frt::assettool
{
/**
 * What the verbs that run an asset command have in common (AssetCommandlets.cpp, ReferenceCommandlets.cpp): the runner over the
 * registry of the run, and what it knows of the source code. It goes before the run does.
 */
struct CommandRun_T
{
	std::unique_ptr<assets::CodeUses_T> CodeUses;
	std::unique_ptr<assets::AssetCommands_T> Commands;
	std::vector<FString> Told;   // by the plan that was printed: the outcome says it again
};


// The registry of a verb that writes; a read-only run is refused. ExitSuccess, or the exit code to end with (reported).
int32 OpenRegistryToWrite (CCommandletContext& Context, FStringView Verb, SRegistryRun& Out);
// The runner, once the source code was read as far as it can be. ExitSuccess, or the exit code to end with (reported).
int32 OpenCommands (CCommandletContext& Context, FStringView Verb, SRegistryRun& Run, CommandRun_T& Out);
// Makes the plan of Command, whose notes and files left behind the caller prints: Told. Null: Outcome says why.
[[nodiscard]] const assets::AssetCommandPlan_D* MakePlan (
	CommandRun_T& Run,
	const assets::SAssetCommand& Command,
	assets::AssetCommandOutcome_D& OutOutcome);
// The problems of Outcome that the plan has not told.
void PrintProblems (
	const CCommandletContext& Context,
	const CommandRun_T& Run,
	const assets::AssetCommandOutcome_D& Outcome);
// The last line of --json.
void PrintSummary (const CCommandletContext& Context, FStringView Verb, size_t Files, bool bDone, FStringView Text);
}
