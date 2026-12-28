#include "Assets/Meta/AssetRepairs.h"

#include <algorithm>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <utility>

#include "Assets/FileHash.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/DocumentWriters.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/ReferenceRewriter.h"
#include "Assets/Registry/RegistryView.h"
#include "Platform/FileSystem.h"
#include "Reflect/DataTreeEdit.h"
#include "Unicode/DisplayText.h"


/**
 * PlanRepairOp (AssetRepairs.h): the lifecycle's actions as ops of the asset writer. Each plan reads what it needs from the
 * disk and the view and refuses with reasons rather than half-planning, as M4's commands do (AssetCommands.h); the writer
 * then checks out, journals and writes. What a repair writes is always canonical (EmitMeta), except a restore, which puts
 * back the verified bytes as they were (§4.6 "byte for byte").
 */
namespace frt::assets
{
namespace
{
[[nodiscard]] SDiagnostic MakeProblem (const CAssetWriter& Writer, FStringView Subject, FString Message)
{
	SDiagnostic problem;
	problem.Severity = ESeverity::Error;
	problem.Subject = FString(Subject);
	FStringView mountName;
	FStringView relative;
	if (Writer.GetMounts() != nullptr && SplitMountPath(Subject, mountName, relative))
	{
		if (const SMount* mount = Writer.GetMounts()->Find(mountName); mount != nullptr)
		{
			problem.File = mount->GetSourceFile(relative);
		}
	}
	problem.Message = std::move(Message);
	return problem;
}

// The asset a meta path is about (problems name the asset).
[[nodiscard]] FStringView GetAssetOf (FStringView Path) noexcept
{
	return GetMetaSource(Path).value_or(Path);
}

[[nodiscard]] SAssetOp MakeOp (FStringView Verb)
{
	SAssetOp op;
	op.Id = SGuid::NewRandom();
	op.Verb = FString(Verb);
	return op;
}

[[nodiscard]] SAssetOpStep MakeStep (EAssetOpStep Kind, FStringView Path, FStringView ToPath = FStringView())
{
	SAssetOpStep step;
	step.Kind = Kind;
	step.Path = FString(Path);
	step.ToPath = FString(ToPath);
	return step;
}

// A rewrite of a meta the planner read as bytes of PriorHash: the writer writes it only while the file still holds them.
[[nodiscard]] SAssetOpStep MakeRewrite (FStringView Path, FStringView Text, const hash::SContentHash& PriorHash)
{
	SAssetOpStep step = MakeStep(EAssetOpStep::WriteFile, Path);
	step.Bytes.assign(Text.AsBytes().begin(), Text.AsBytes().end());
	step.Prior = EAssetOpPrior::Holds;
	step.PriorHash = PriorHash;
	return step;
}

// The meta at MountPath, read race-free and parsed; nullopt when it cannot be read (gone, or changing while read).
// OutHash: hash::HashContent of the bytes read, what a rewrite of them names as its Prior.
[[nodiscard]] std::optional<SMetaParseResult> ReadMeta (
	const CAssetWriter& Writer,
	FStringView MountPath,
	hash::SContentHash* OutHash = nullptr)
{
	const std::optional<std::filesystem::path> path =
		Writer.GetMounts() != nullptr ? Writer.GetMounts()->FromMountPath(MountPath) : std::nullopt;
	if (!path.has_value())
	{
		return std::nullopt;
	}
	FString bytes;
	const platform::EStableRead read = platform::ReadFileChunksStable(*path, [&bytes] (std::span<const uint8> Chunk)
	{
		bytes += FStringView(reinterpret_cast<const char*>(Chunk.data()), static_cast<uint32>(Chunk.size()));
	});
	if (read != platform::EStableRead::Stable)
	{
		return std::nullopt;
	}
	if (OutHash != nullptr)
	{
		*OutHash = hash::HashContent(bytes.View().AsBytes());
	}
	SMetaParseResult parsed;
	ParseMeta(bytes, parsed);
	return parsed;
}

// Of a broken meta, what its `Guid:` lines say.
[[nodiscard]] bool HoldsGuid (const SMetaParseResult& Parsed, const SGuid& Guid)
{
	return Parsed.State == EMetaParseState::Ok
		? Parsed.Meta.Guid == Guid
		: std::find(Parsed.SalvagedGuids.begin(), Parsed.SalvagedGuids.end(), Guid) != Parsed.SalvagedGuids.end();
}

[[nodiscard]] bool IsInWriter (const CAssetWriter& Writer, FStringView MountPath)
{
	return Writer.FindProvider(MountPath) != nullptr;
}


/**
 * Every ReGuid of one result, as one op (LifecycleTypes.h): each loser's meta rewritten with its new GUID and the map.
 *
 * A loser is a byte copy, and the redirects in its meta (Aliases, FormerPaths, FormerNames) belong to the GUID it gives up:
 * the winner keeps them, as §4.6's Duplicate row gives a copy none. Kept on the loser, two live records would claim one
 * alias and one former path, and every lookup through them would answer whichever path sorts first ("Rock - Copy.png"
 * before "Rock.png"). An alias of one loser that another loser references (a `$asset` of a consolidated GUID B, copied
 * along with B's winner) is mapped to the first loser's new GUID, so a copied folder still references its copies; an
 * alias two losers carry is nobody's in the set and stays unmapped.
 *
 * A loser whose source is a `.frt` document gets the same map applied to the `$asset` of every reference it holds (M5,
 * decision 15; DocumentWriters.h), as a step of the same op, so a copied folder of documents references its copies after
 * the rewrite as its metas do. Only the GUID changes: every other byte of each reference map stays as read (the document
 * is emitted canonically, through EmitDocument). A document written by a newer build (TYPE005) or that cannot be read is
 * left as it is, with a warning, while its meta still takes its new GUID. A CSV table's cells hold no GUID: its dedupe is
 * the meta alone.
 */
bool PlanReGuids (
	const CAssetWriter& Writer,
	std::span<const SLifecycleAction> Actions,
	SAssetOp& OutOp,
	std::vector<SDiagnostic>& OutProblems,
	std::vector<FString>* OutLeftOut)
{
	OutOp = MakeOp("dedupe");
	// DerivedAutoGuids off: each action's Guid is invalid and its Remap's new GUIDs are stand-ins (the derived values),
	// found through each action's own first pair. Mint one random GUID per action and replace every stand-in with it.
	std::map<SGuid, SGuid> standIns;
	std::vector<SGuid> newGuids;
	for (const SLifecycleAction& action : Actions)
	{
		SGuid guid = action.Guid;
		if (!guid.IsValid())
		{
			guid = SGuid::NewRandom();
			if (!action.Remap.empty())
			{
				standIns[action.Remap.front().second] = guid;
			}
		}
		newGuids.push_back(guid);
	}
	const size_t problemsBefore = OutProblems.size();
	struct SLoser
	{
		SAssetMeta Meta;
		hash::SContentHash Read;
		bool bOk = false;
	};
	std::vector<SLoser> losers(Actions.size());
	std::vector<FString> leftOut(Actions.size());   // why a loser stays as it is
	for (size_t i = 0u; i < Actions.size(); ++i)
	{
		const SLifecycleAction& action = Actions[i];
		if (action.Kind != ELifecycleAction::ReGuid || action.Remap.empty() || !IsInWriter(Writer, action.Path))
		{
			leftOut[i] = FString::Format(
				"cannot give '{}' a new GUID: not a duplicate this process writes", ToDisplayText(action.Path));
			continue;
		}
		std::optional<SMetaParseResult> parsed = ReadMeta(Writer, action.Path, &losers[i].Read);
		const SGuid oldGuid = action.Remap.front().first;
		if (!parsed.has_value() || parsed->State != EMetaParseState::Ok || parsed->Meta.Guid != oldGuid)
		{
			leftOut[i] = FString::Format(
				"'{}' no longer holds the duplicate GUID {}: left as it is", ToDisplayText(action.Path),
				oldGuid.ToString());
			continue;
		}
		// The winner's GUID is the record's, which is an old one while its meta cannot be read: two assets that swapped their
		// names look like duplicates then, and this one may be the only file left with the GUID.
		if (!action.Winner.IsEmpty())
		{
			const std::optional<SMetaParseResult> winner = ReadMeta(Writer, action.Winner);
			if (!winner.has_value() || !HoldsGuid(*winner, oldGuid))
			{
				leftOut[i] = FString::Format(
					"'{}' keeps the GUID {}: '{}' {}", ToDisplayText(action.Path), oldGuid.ToString(),
					ToDisplayText(action.Winner),
					winner.has_value() ? FStringView("does not hold it") : FStringView("cannot be read"));
				continue;
			}
		}
		losers[i].Meta = std::move(parsed->Meta);
		losers[i].bOk = true;
	}

	// A loser whose map names one that stays as it is stays too: rewritten alone, its reference would name the original for
	// good, for the next run no longer sees it as a duplicate (LifecycleTypes.h).
	std::map<SGuid, size_t> unused;
	for (size_t i = 0u; i < losers.size(); ++i)
	{
		if (!losers[i].bOk && !Actions[i].Remap.empty())
		{
			unused.emplace(Actions[i].Remap.front().second, i);
		}
	}
	for (bool bAgain = !unused.empty(); bAgain;)
	{
		bAgain = false;
		for (size_t i = 0u; i < losers.size(); ++i)
		{
			if (!losers[i].bOk)
			{
				continue;
			}
			const std::vector<std::pair<SGuid, SGuid>>& remap = Actions[i].Remap;
			const auto other = std::find_if(
				remap.begin() + 1, remap.end(), [&unused] (const auto& Pair) { return unused.contains(Pair.second); });
			if (other == remap.end())
			{
				continue;
			}
			leftOut[i] = FString::Format(
				"'{}' waits for '{}', which was copied with it", ToDisplayText(Actions[i].Path),
				ToDisplayText(Actions[unused.at(other->second)].Path));
			losers[i].bOk = false;
			unused.emplace(remap.front().second, i);
			bAgain = true;
		}
	}

	// Each loser's aliases, by the loser that carries them; one two losers carry is nobody's.
	std::map<SGuid, size_t> aliasOwner;
	std::set<SGuid> sharedAliases;
	for (size_t i = 0u; i < losers.size(); ++i)
	{
		if (!losers[i].bOk)
		{
			continue;
		}
		for (const SGuid& alias : losers[i].Meta.Aliases)
		{
			const auto [found, bNew] = aliasOwner.emplace(alias, i);
			if (!bNew && found->second != i)
			{
				sharedAliases.insert(alias);
			}
		}
	}

	std::vector<SDiagnostic> warnings;   // documents left as they are; added after the errors
	for (size_t i = 0u; i < Actions.size(); ++i)
	{
		if (!losers[i].bOk)
		{
			continue;
		}
		const SLifecycleAction& action = Actions[i];
		// The other losers' pairs (a loser's own first pair is not applied to itself), then the other losers' aliases that
		// are no old GUID of the set.
		std::vector<std::pair<SGuid, SGuid>> map;
		for (const auto& [from, to] : std::span<const std::pair<SGuid, SGuid>>(action.Remap).subspan(1u))
		{
			const auto standIn = standIns.find(to);
			map.emplace_back(from, standIn != standIns.end() ? standIn->second : to);
		}
		for (const auto& [alias, owner] : aliasOwner)
		{
			const bool bInSet = std::any_of(
				action.Remap.begin(), action.Remap.end(), [&alias] (const auto& Pair) { return Pair.first == alias; });
			if (owner != i && !sharedAliases.contains(alias) && !bInSet)
			{
				map.emplace_back(alias, newGuids[owner]);
			}
		}
		SAssetMeta meta = std::move(losers[i].Meta);
		meta.Guid = newGuids[i];
		meta.Aliases.clear();
		meta.FormerPaths.clear();
		meta.FormerNames.clear();
		(void)ApplyGuidRemap(meta, map);
		FString text;
		SDiagnostic error;
		if (!EmitMeta(meta, text, &error))
		{
			leftOut[i] = FString::Format("cannot rewrite '{}': {}", ToDisplayText(action.Path), error.Message);
			continue;
		}
		OutOp.Steps.push_back(MakeRewrite(action.Path, text, losers[i].Read));
		OutOp.PlannedGuids.push_back(newGuids[i]);
		if (const FStringView source = GetAssetOf(action.Path);
			IsDocumentPath(source) && Writer.GetMounts() != nullptr && IsInWriter(Writer, source))
		{
			std::optional<SAssetOpStep> document;
			std::vector<SDiagnostic> refused;
			(void)PlanDocumentGuidRemap(*Writer.GetMounts(), source, map, document, refused);
			for (SDiagnostic& problem : refused)
			{
				// A warning: the meta's re-GUID goes on without it, and a planning error would hold the whole op back.
				problem.Severity = problem.Severity == ESeverity::Error ? ESeverity::Warning : problem.Severity;
				warnings.push_back(std::move(problem));
			}
			if (document.has_value())
			{
				OutOp.Steps.push_back(std::move(*document));
			}
		}
	}
	if (OutLeftOut == nullptr)
	{
		for (size_t i = 0u; i < leftOut.size(); ++i)
		{
			if (!leftOut[i].IsEmpty())
			{
				OutProblems.push_back(MakeProblem(Writer, GetAssetOf(Actions[i].Path), leftOut[i]));
			}
		}
	}
	else
	{
		*OutLeftOut = std::move(leftOut);
	}
	OutProblems.insert(
		OutProblems.end(), std::make_move_iterator(warnings.begin()), std::make_move_iterator(warnings.end()));
	const bool bErrors = std::any_of(
		OutProblems.begin() + static_cast<ptrdiff_t>(problemsBefore), OutProblems.end(),
		[] (const SDiagnostic& Problem) { return Problem.Severity == ESeverity::Error; });
	return !bErrors || !OutOp.Steps.empty();
}

bool PlanRestore (
	const CAssetWriter& Writer,
	const CRegistryView& View,
	const SLifecycleAction& Action,
	SAssetOp& OutOp,
	std::vector<SDiagnostic>& OutProblems)
{
	const std::optional<SMetaCopyView> copy = View.FindMetaCopy(Action.Guid);
	std::vector<uint8> bytes;   // checked against the copy's hash
	if (!copy.has_value() || !View.ReadMetaCopyBytes(*copy, bytes))
	{
		OutProblems.push_back(MakeProblem(
			Writer, Action.Path,
			FString::Format("no verified copy of the meta of '{}' is left to restore", ToDisplayText(Action.Path))));
		return false;
	}
	// The create plan checks what a restore must too: the source is a file, and no meta exists in any spelling.
	SCreateMetaRequest request;
	request.Source = Action.Path;
	request.Meta.Guid = Action.Guid;
	if (!PlanCreateMeta(Writer, request, OutOp, OutProblems))
	{
		return false;
	}
	OutOp.Verb = "restore-meta";
	OutOp.Steps.front().Bytes = std::move(bytes);
	OutOp.Steps.front().Hash = hash::SContentHash {};
	return true;
}

bool PlanKeepAlias (
	const CAssetWriter& Writer,
	const CRegistryView& View,
	const SLifecycleAction& Action,
	SAssetOp& OutOp,
	std::vector<SDiagnostic>& OutProblems)
{
	OutOp = MakeOp("keep-alias");
	if (!Action.Guid.IsValid() || !IsInWriter(Writer, Action.Path))
	{
		OutProblems.push_back(
			MakeProblem(Writer, Action.Path, FString::Format("cannot rewrite '{}' here", ToDisplayText(Action.Path))));
		return false;
	}
	// Only the broken meta this fix-it was offered for is rewritten: one resolved by hand since (or broken another way)
	// keeps what the person made of it.
	hash::SContentHash read;
	const std::optional<SMetaParseResult> current = ReadMeta(Writer, Action.Path, &read);
	const auto salvaged = [&current] (const SGuid& Guid)
	{
		return std::find(current->SalvagedGuids.begin(), current->SalvagedGuids.end(), Guid)
			!= current->SalvagedGuids.end();
	};
	if (!current.has_value() || current->State != EMetaParseState::Broken || !salvaged(Action.Guid)
		|| !std::all_of(Action.Aliases.begin(), Action.Aliases.end(), salvaged))
	{
		OutProblems.push_back(MakeProblem(
			Writer, Action.Path,
			FString::Format(
				"'{}' is no longer the broken meta the fix was offered for: "
				"left as it is",
				ToDisplayText(Action.Path))));
		return false;
	}
	SAssetMeta meta;
	std::vector<uint8> bytes;
	if (const std::optional<SMetaCopyView> copy = View.FindMetaCopy(Action.Guid);
		copy.has_value() && View.ReadMetaCopyBytes(*copy, bytes))
	{
		SMetaParseResult parsed;
		ParseMeta(FStringView(reinterpret_cast<const char*>(bytes.data()), static_cast<uint32>(bytes.size())), parsed);
		if (parsed.State == EMetaParseState::Ok && parsed.Meta.Guid == Action.Guid)
		{
			meta = std::move(parsed.Meta);
		}
	}
	meta.Guid = Action.Guid;
	for (const SGuid& alias : Action.Aliases)
	{
		if (alias != Action.Guid && std::find(meta.Aliases.begin(), meta.Aliases.end(), alias) == meta.Aliases.end())
		{
			meta.Aliases.push_back(alias);
		}
	}
	FString text;
	SDiagnostic error;
	if (!EmitMeta(meta, text, &error))
	{
		OutProblems.push_back(MakeProblem(
			Writer, Action.Path,
			FString::Format("cannot rewrite '{}': {}", ToDisplayText(Action.Path), error.Message)));
		return false;
	}
	OutOp.Steps.push_back(MakeRewrite(Action.Path, text, read));
	OutOp.PlannedGuids.push_back(Action.Guid);
	return true;
}

// Whether the meta that Action takes to another file is still of none, and has the GUID that the file is to get. One that
// cannot be read is the writer's to find.
[[nodiscard]] bool IsStillOrphan (const CAssetWriter& Writer, const SLifecycleAction& Action)
{
	const FStringView source = GetAssetOf(Action.Path);
	const std::optional<std::filesystem::path> file = Writer.GetMounts()->FromMountPath(source);
	if (!source.Equals<ESearchCase::IgnoreCase>(GetAssetOf(Action.ToPath)) && file.has_value()
		&& platform::Stat(*file).has_value())
	{
		return false;
	}
	const std::optional<SMetaParseResult> meta = ReadMeta(Writer, Action.Path);
	return !meta.has_value() || !Action.Guid.IsValid() || HoldsGuid(*meta, Action.Guid);
}

bool PlanMove (
	const CAssetWriter& Writer,
	const SLifecycleAction& Action,
	FStringView Verb,
	SAssetOp& OutOp,
	std::vector<SDiagnostic>& OutProblems)
{
	OutOp = MakeOp(Verb);
	if (Action.Path.IsEmpty() || Action.ToPath.IsEmpty() || !IsInWriter(Writer, Action.Path)
		|| !IsInWriter(Writer, Action.ToPath))
	{
		OutProblems.push_back(MakeProblem(
			Writer, GetAssetOf(Action.ToPath.IsEmpty() ? Action.Path.View() : Action.ToPath.View()),
			FString::Format(
				"cannot move '{}' to '{}' here", ToDisplayText(Action.Path), ToDisplayText(Action.ToPath))));
		return false;
	}
	if (Action.Kind == ELifecycleAction::MoveMeta && !IsStillOrphan(Writer, Action))
	{
		OutProblems.push_back(MakeProblem(
			Writer, GetAssetOf(Action.ToPath),
			FString::Format(
				"'{}' is no longer the orphan meta that the relink was offered for: left as it is",
				ToDisplayText(Action.Path))));
		return false;
	}
	SAssetOpStep& move = OutOp.Steps.emplace_back(MakeStep(EAssetOpStep::Move, Action.Path, Action.ToPath));
	// A meta that is gone by now has no hash: the writer finds that out, as of any file that changed since.
	const CMountTable* const mounts = Writer.GetMounts();
	if (const std::optional<std::filesystem::path> file =
		mounts != nullptr ? mounts->FromMountPath(Action.Path) : std::nullopt)
	{
		move.Hash = HashFileStable(*file).value_or(hash::SContentHash());
	}
	if (Action.Guid.IsValid())
	{
		OutOp.PlannedGuids.push_back(Action.Guid);
	}
	return true;
}
}


bool ApplyGuidRemap (SAssetMeta& Meta, std::span<const std::pair<SGuid, SGuid>> Map)
{
	if (Map.empty())
	{
		return false;
	}
	std::vector<ReferenceChange_D> changes;
	for (const auto& [from, to] : Map)
	{
		changes.push_back(ReferenceChange_D::OfAsset(from, to));
	}
	std::vector<FString> left;   // none: every new GUID is an asset's
	reflect::CDataTreeEdit edit(Meta.SubAssets);
	reflect::CDataTree subAssets;
	if (!RewriteReferences(edit, changes, left) || !edit.Finish(subAssets))
	{
		return false;
	}
	Meta.SubAssets = std::move(subAssets);
	return true;
}

bool PlanRepairOp (
	const CAssetWriter& Writer,
	const CRegistryView& View,
	std::span<const SLifecycleAction> Actions,
	SAssetOp& OutOp,
	std::vector<SDiagnostic>& OutProblems,
	std::vector<FString>* OutLeftOut)
{
	OutOp = SAssetOp {};
	if (Actions.empty())
	{
		return false;
	}
	if (Actions.size() > 1u || Actions.front().Kind == ELifecycleAction::ReGuid)
	{
		return PlanReGuids(Writer, Actions, OutOp, OutProblems, OutLeftOut) && !OutOp.Steps.empty();
	}
	const SLifecycleAction& action = Actions.front();
	switch (action.Kind)
	{
		case ELifecycleAction::CreateMeta:
		{
			SCreateMetaRequest request;
			request.Source = action.Path;
			request.Meta.Guid = action.Guid;
			return PlanCreateMeta(Writer, request, OutOp, OutProblems);
		}
		case ELifecycleAction::RestoreMeta: return PlanRestore(Writer, View, action, OutOp, OutProblems);
		case ELifecycleAction::MoveMeta: return PlanMove(Writer, action, "relink-meta", OutOp, OutProblems);
		case ELifecycleAction::FixMetaCase: return PlanMove(Writer, action, "fix-meta-case", OutOp, OutProblems);
		case ELifecycleAction::KeepAliasB: return PlanKeepAlias(Writer, View, action, OutOp, OutProblems);
		case ELifecycleAction::PinRow:
			return PlanRowPin(Writer, action.Path, action.Row, action.Pin, OutOp, OutProblems);
		case ELifecycleAction::ReGuid: break;
	}
	return false;
}
}
