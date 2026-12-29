#pragma once

#include <memory>
#include <optional>
#include <vector>

#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/CodeUses.h"
#include "Assets/Registry/RegistryTypes.h"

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
// The asset that has Guid today, for a verb that does something to it. nullopt, with the usage error reported: nothing has it, or
// another asset took it over, and that one was not meant.
[[nodiscard]] std::optional<assets::SAssetData> FindByGuid (
	const CCommandletContext& Context,
	FStringView Verb,
	const SRegistryRun& Run,
	const assets::SGuid& Guid,
	int32& OutExit);
// MountPath lies in what this run writes. False, with the usage error reported.
[[nodiscard]] bool IsOwn (
	const CCommandletContext& Context,
	FStringView Verb,
	const SRegistryRun& Run,
	FStringView MountPath,
	int32& OutExit);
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
// What Outcome says in one line, without the note behind it, which was printed with the plan or by PrintProblems.
[[nodiscard]] FString GetTextWithoutNote (const assets::AssetCommandOutcome_D& Outcome);
// The last line of --json. Note: what somebody should know whatever the command did; empty: nothing. LeftOut: how many of the
// things that it was given it did without.
void PrintSummary (
	const CCommandletContext& Context,
	FStringView Verb,
	size_t Files,
	bool bDone,
	FStringView Text,
	FStringView Note = {},
	size_t LeftOut = 0u);
}
