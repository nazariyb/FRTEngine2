#include "Assets/Meta/OpWatch.h"

#include <algorithm>
#include <cstring>
#include <set>
#include <span>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "Assets/FileHash.h"
#include "Assets/Meta/AssetCommandPlanners.h"
#include "Assets/Meta/LifecycleTypes.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/OpSummary.h"
#include "Assets/Meta/OpUndo.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Jobs/WorkerPool.h"
#include "Log/Log.h"
#include "Platform/FileMove.h"
#include "Unicode/DisplayText.h"


namespace frt::assets
{
namespace
{
constexpr uint32 kMostRetries = 2u;
constexpr uint32 kQuietMs = 1000u;   // of rest: git shows nothing for some 30 ms while it lists the files that it will take

[[nodiscard]] uint64 GetClockMs ()
{
	return static_cast<uint64>(
		std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
			.count());
}

[[nodiscard]] std::optional<platform::SFileStat> StatFile (const std::filesystem::path& Path)
{
	std::optional<platform::SFileStat> stat = platform::Stat(Path);
	return stat.has_value() && !stat->bDirectory ? stat : std::nullopt;
}

[[nodiscard]] bool HasFolder (const std::filesystem::path& Path)
{
	const std::optional<platform::SFileStat> stat = platform::Stat(Path);
	return stat.has_value() && stat->bDirectory;
}

/**
 * Whether the file at Path is the one that was seen there as Known. A VCS puts another file in a file's place and never writes
 * into it, so one that has only been written into meanwhile, by whoever works on it, is the same. Another one may be the VCS's
 * or somebody's save (TakeAsSaved).
 */
[[nodiscard]] bool IsStill (const std::filesystem::path& Path, const std::optional<platform::SFileStat>& Known)
{
	const std::optional<platform::SFileStat> now = StatFile(Path);
	if (!now.has_value() || !Known.has_value())
	{
		return !now.has_value() && !Known.has_value();
	}
	return now->Identity.IsValid() && Known->Identity.IsValid()
		? now->Identity == Known->Identity
		: now->Size == Known->Size && now->LastWriteTime == Known->LastWriteTime;
}

[[nodiscard]] bool IsOnVolumeOf (const platform::SFileIdentity& File, const platform::SFileIdentity& Other) noexcept
{
	return File.IsValid() && Other.IsValid() && std::memcmp(File.Bytes, Other.Bytes, sizeof(uint64)) == 0;
}


// Whether the step leaves a file that can get lost.
[[nodiscard]] bool MakesFile (const SAssetOpStep& Step) noexcept
{
	return Step.Kind == EAssetOpStep::Move || Step.Kind == EAssetOpStep::CopyFile
		|| Step.Kind == EAssetOpStep::WriteFile;
}
}


Rest_T::Rest_T (const IVcsProvider& InProvider)
	: Provider(&InProvider)
	, AskedAtMs(GetClockMs())
{}

VcsLook_D Rest_T::Look ()
{
	constexpr uint64 kMostPerLookMs = 50u;
	const uint64 beganMs = GetClockMs();
	const VcsLook_D look = Provider->Look();
	const uint64 tookMs = GetClockMs() - beganMs;
	RestMs += std::min(beganMs - AskedAtMs, kMostPerLookMs);
	AskedAtMs = beganMs;
	bAtOnce = tookMs <= kMostPerLookMs;
	StoodMs += bAtOnce ? 0u : tookMs;
	if (look.Activity == VcsActivity_E::Rewriting)
	{
		Restart();
	}
	bEnough = look.Activity == VcsActivity_E::Quiet && (HasRested() || (bAtOnce && look.QuietMs >= kQuietMs + StoodMs));
	return look;
}

void Rest_T::Restart ()
{
	RestMs = 0u;
	AskedAtMs = GetClockMs();
}

bool Rest_T::HasRested () const noexcept
{
	return RestMs >= kQuietMs;
}


bool HaveSameBytes (const std::filesystem::path& One, const std::filesystem::path& Other)
{
	const std::optional<platform::SFileStat> one = StatFile(One);
	const std::optional<platform::SFileStat> other = StatFile(Other);
	if (!one.has_value() || !other.has_value() || one->Size != other->Size)
	{
		return false;
	}
	if (one->Identity.IsValid() && one->Identity == other->Identity)
	{
		return true;
	}
	const std::optional<hash::SContentHash> hash = HashFileStable(One);
	return hash.has_value() && hash == HashFileStable(Other);
}

bool SaysNoMoreThan (const std::filesystem::path& Kept, const std::filesystem::path& Other)
{
	// Of thousands most have nothing at one of their places.
	const std::optional<FString> other = platform::ReadFileText(Other);
	const std::optional<FString> kept = other.has_value() ? platform::ReadFileText(Kept) : std::nullopt;
	if (!kept.has_value() || HasTextComments(*kept))
	{
		return false;
	}
	SMetaParseResult mine;
	SMetaParseResult its;
	ParseMeta(*kept, mine);
	ParseMeta(*other, its);
	const auto hasAll = [] (const auto& All, const auto& Some)
	{
		return std::ranges::all_of(Some, [&All] (const auto& One) { return std::ranges::contains(All, One); });
	};
	const FString place = FString::FromPath(Other, EPathStyle::Generic);
	std::erase_if(mine.Meta.FormerPaths, [&place] (const FString& Former)
	{
		FStringView mount;
		FStringView relative;
		return SplitMountPath(Former, mount, relative) && place.EndsWith(FString::Format("/Content/{}.meta", relative));
	});
	// Nor does it that the asset was called as its file is.
	const FString name = FString(GetAssetStem(GetMountPathLeaf(GetMetaSource(place).value_or(place)))).FoldCase();
	std::erase_if(mine.Meta.FormerNames, [&name] (const FString& Former) { return Former.FoldCase() == name; });
	return mine.State == EMetaParseState::Ok && its.State == EMetaParseState::Ok && mine.Meta.Guid.IsValid()
		&& mine.Meta.Guid == its.Meta.Guid && HasSameSettings(mine.Meta, its.Meta)
		&& hasAll(its.Meta.FormerPaths, mine.Meta.FormerPaths) && hasAll(its.Meta.FormerNames, mine.Meta.FormerNames)
		&& hasAll(its.Meta.Aliases, mine.Meta.Aliases);
}

bool MakesNewMeta (const SAssetOpStep& Step)
{
	return Step.Kind == EAssetOpStep::WriteFile && Step.Prior == EAssetOpPrior::Absent
		&& GetMetaSource(Step.Path).has_value();
}

std::filesystem::path GetSecondNamePath (const std::filesystem::path& UndoFolder, size_t Step)
{
	return UndoFolder / FString::Format("{}{}", FStringView(kSecondPrefix), Step).ToPath();
}


OpWatch_T::OpWatch_T (
	std::vector<WatchedStep_D> InSteps,
	std::filesystem::path InUndoFolder,
	const std::filesystem::path& Journal,
	const std::atomic<bool>* bInEndsWaits,
	uint32 InLongestWaitMs)
	: Steps(std::move(InSteps))
	, States(Steps.size())
	, Pairs(Steps.size(), kNoStep)
	, Overwriters(Steps.size(), kNoStep)
	, UndoFolder(std::move(InUndoFolder))
	, Since(std::chrono::system_clock::now())
	, bEndsWaits(bInEndsWaits)
	, LongestWaitMs(InLongestWaitMs)
{
	// An earlier run of the operation made the folder at its beginning; one that only writes new files, the journal alone.
	std::optional<platform::SFileStat> made = platform::Stat(UndoFolder);
	made = made.has_value() ? made : platform::Stat(Journal);
	if (made.has_value())
	{
		Since = std::min(
			Since,
			std::chrono::system_clock::time_point(
				std::chrono::milliseconds(FileTimeToLifecycleMs(made->CreationTime))));
	}
	Since -= std::chrono::seconds(2);
	bMetasOnly = std::ranges::all_of(Steps, [] (const WatchedStep_D& Step) { return MakesNewMeta(*Step.Step); });
	for (size_t index = 0u; index < Steps.size(); ++index)
	{
		WatchedStep_D& step = Steps[index];
		if (step.Step->Kind == EAssetOpStep::Move)
		{
			step.bCaseOnly = step.Step->Path.FoldCase() == step.Step->ToPath.FoldCase();
			MovedBy.emplace(step.Step->ToPath, index);
		}
		else if (MakesFile(*step.Step))
		{
			const auto moved =
				MovedBy.find(step.Step->Kind == EAssetOpStep::WriteFile ? step.Step->Path : step.Step->ToPath);
			if (moved != MovedBy.end() && Overwriters[moved->second] == kNoStep)
			{
				Overwriters[moved->second] = index;
			}
		}
		if (step.Provider != nullptr && FindSeen(index) == nullptr)
		{
			Providers.emplace_back(step.Provider);
		}
	}
	for (const auto& [path, index] : MovedBy)
	{
		const std::optional<FStringView> source = GetMetaSource(path);
		const auto asset = source.has_value() ? MovedBy.find(FString(*source)) : MovedBy.end();
		if (asset != MovedBy.end())
		{
			Pairs[index] = asset->second;
			Pairs[asset->second] = index;
		}
	}
	for (Seen_D& seen : Providers)
	{
		if (!bMetasOnly)
		{
			seen.Provider->PrepareLook(ListPlaces(*seen.Provider));
		}
		seen.Stamp = seen.Rest.Look().Stamp;
		seen.bAtRest = seen.Rest.IsEnough();
	}
}

// Of each folder that the operation takes a file from or puts one into, one file: all of them are in the same repository. What a
// copy is made from may be anywhere.
std::vector<FString> OpWatch_T::ListPlaces (const IVcsProvider& Provider) const
{
	std::vector<FString> files;
	std::set<std::filesystem::path> folders;
	for (const WatchedStep_D& step : Steps)
	{
		for (const std::filesystem::path* const file : { &step.From, &step.To })
		{
			if (step.Provider == &Provider && !file->empty()
				&& (file == &step.To || step.Step->Kind != EAssetOpStep::CopyFile)
				&& folders.insert(file->parent_path()).second)
			{
				files.push_back(FString::FromPath(*file));
			}
		}
	}
	return files;
}

bool OpWatch_T::IsEnding () const
{
	return jobs::CWorkerPool::IsCancelled() || (bEndsWaits != nullptr && bEndsWaits->load(std::memory_order_relaxed));
}

OpWatch_T::Seen_D* OpWatch_T::FindSeen (size_t Step)
{
	const auto seen = std::ranges::find(Providers, Steps[Step].Provider, &Seen_D::Provider);
	return seen != Providers.end() ? &*seen : nullptr;
}

const std::filesystem::path& OpWatch_T::GetTarget (size_t Step) const
{
	const EAssetOpStep kind = Steps[Step].Step->Kind;
	return kind == EAssetOpStep::Move || kind == EAssetOpStep::CopyFile ? Steps[Step].To : Steps[Step].From;
}

// Asked with an empty file, so that no file is ever copied.
bool OpWatch_T::CanGiveSecondNames ()
{
	if (!bCanLink.has_value())
	{
		const std::filesystem::path one = UndoFolder / "second";
		const std::filesystem::path other = UndoFolder / "second-name";
		platform::RemoveFile(one);
		platform::RemoveFile(other);
		bool bLinked = false;
		bCanLink = platform::MakeFolder(UndoFolder) && platform::WriteFileBytes(one, {})
			&& platform::LinkOrCopyFile(one, other, nullptr, &bLinked) && bLinked;
		UndoIdentity = platform::GetFileIdentity(one).value_or(platform::SFileIdentity());
		platform::RemoveFile(one);
		platform::RemoveFile(other);
		if (!*bCanLink)
		{
			platform::RemoveEmptyFolder(UndoFolder);
		}
	}
	return *bCanLink;
}

// Of the file that the Move or the CopyFile Step is about, where it is now. One that cannot be had is no reason to stop.
void OpWatch_T::GiveSecondName (size_t Step)
{
	const State_D& state = States[Step];
	const std::optional<platform::SFileStat>& stat = state.bDone ? state.Target : state.Source;
	const Seen_D* const seen = FindSeen(Step);
	const std::filesystem::path name = GetSecondName(Step);
	if (!stat.has_value() || seen == nullptr || seen->Stamp == 0u || !CanGiveSecondNames()
		|| !IsOnVolumeOf(stat->Identity, UndoIdentity))
	{
		return;
	}
	const std::filesystem::path& file = state.bDone ? GetTarget(Step) : Steps[Step].From;
	if (const std::optional<platform::SFileStat> named = platform::Stat(name); named.has_value())
	{
		// It had its name when the other one of its asset moved, and may have been saved into a new file since.
		const std::optional<platform::SFileStat> now = state.bDone ? std::nullopt : StatFile(file);
		if (!now.has_value() || now->Identity == named->Identity)
		{
			return;
		}
		if (!PutSecondNameAside(Step))
		{
			return;
		}
	}
	bool bLinked = false;
	if (!platform::LinkOrCopyFile(file, name, nullptr, &bLinked) || !bLinked)
	{
		platform::RemoveFile(name);
	}
}

void OpWatch_T::NameBeforeItsPlace (size_t Step, const std::filesystem::path& File)
{
	const std::optional<platform::SFileStat> stat = StatFile(File);
	const Seen_D* const seen = FindSeen(Step);
	const std::filesystem::path name = GetSecondName(Step);
	if (!stat.has_value() || seen == nullptr || seen->Stamp == 0u || !CanGiveSecondNames()
		|| !IsOnVolumeOf(stat->Identity, UndoIdentity)
		|| (platform::Stat(name).has_value() && (HaveSameBytes(File, name) || !PutSecondNameAside(Step))))
	{
		return;
	}
	bool bLinked = false;
	if (!platform::LinkOrCopyFile(File, name, nullptr, &bLinked) || !bLinked)
	{
		platform::RemoveFile(name);
	}
}

// Another file has the place of the one with the second name of Step, which may be nowhere else by now.
bool OpWatch_T::PutSecondNameAside (size_t Step) const
{
	const std::filesystem::path name = GetSecondName(Step);
	std::filesystem::path aside;
	uint32 number = 0u;
	do
	{
		aside = name;
		aside += FString::Format(".{}", ++number).ToPath();
	}
	while (platform::Stat(aside).has_value());
	return platform::MoveFileNoReplace(name, aside);
}

FString OpWatch_T::PutBackOfEarlierRun (const std::vector<bool>& Done)
{
	const auto isWrite = [this] (size_t Step)
	{
		return Steps[Step].Step->Kind != EAssetOpStep::Move && MakesFile(*Steps[Step].Step);
	};
	for (size_t index = 0u; index < std::min(Steps.size(), Done.size()); ++index)
	{
		States[index].bNoted = Done[index];
		// Nothing is left of a copy without a second name: if a file had moved there before it, that one comes back.
		if (Done[index] && !bMetasOnly && isWrite(index) && HasLastBytes(index))
		{
			States[index].bDone = true;
			MarkWrittenOver(index);
		}
	}
	const std::vector<size_t> missing = FindMissing();
	FString why = bCutShort ? FString("this process ends")
		: std::ranges::any_of(missing, [this] (size_t Step) { return HasLastBytes(Step); }) ? BringBackAtRest(false)
		: FString();
	// That was for the search. The steps run anew: a file that one moves again is watched until another one writes over it.
	for (size_t index = 0u; index < Steps.size(); ++index)
	{
		State_D& state = States[index];
		state.bDone = state.bDone && !isWrite(index);
		state.bBack = false;
		state.bWrittenOver = false;
		state.bStays = false;
	}
	if (why.IsEmpty() && PutAway.empty() && LongestWaitMs == ~0u)   // a start goes on only where nothing is back as it was
	{
		AddTakenBack();
		why = bCutShort ? FString("this process ends") : FString();
	}
	return why;
}

FString OpWatch_T::PutBackAtEnd (const std::vector<bool>& Done, bool bLookedThen)
{
	if (bMetasOnly)
	{
		return {};
	}
	TakeNotes(Done);
	const std::vector<size_t> missing = FindMissing();
	const bool bPutsAway = std::ranges::any_of(
		Providers, [] (const Seen_D& Seen) { return Seen.Provider->Look().Activity == VcsActivity_E::Rewriting; });
	for (const size_t step : missing)
	{
		States[step].bStays = bLookedThen && !bPutsAway;
	}
	return BringBackAtRest(true);
}

void OpWatch_T::FindLost (const std::vector<bool>& Done, uint32 LongestMs)
{
	AnswerUntilMs = LongestMs != ~0u ? GetClockMs() + LongestMs : AnswerUntilMs;
	TakeNotes(Done);
	Gone = FindMissing();
	if (bCutShort)
	{
		Gone.clear();
		return;
	}
	PutAway = FindPutAway(Gone);
	std::erase_if(Gone, [this] (size_t Step)
	{
		return std::ranges::binary_search(PutAway, Step) || FindPlace(Step) == Place_E::Nowhere;
	});
	AddTakenBack();
	if (!bCutShort)
	{
		std::vector<Untrashed_D> untrashed = FindUntrashed(Done);
		AskForUntrashed(untrashed);
		AskForSources(Done);
	}
}

// Of an earlier run, whose journal says which steps were done; it may have lost that, and then every Move may be done.
void OpWatch_T::TakeNotes (const std::vector<bool>& Done)
{
	for (size_t index = 0u; index < std::min(Steps.size(), Done.size()); ++index)
	{
		const SAssetOpStep& step = *Steps[index].Step;
		State_D& state = States[index];
		state.bDone = Done[index];
		state.bNoted = Done[index];
		state.bBack = step.Kind == EAssetOpStep::Move && !state.bDone;
		if (state.bDone && MakesFile(step))
		{
			MarkWrittenOver(index);
		}
	}
}

// bEnds: whoever goes on with the operation can wait for as long as he likes, but one that ends is not looked at again.
FString OpWatch_T::BringBackAtRest (bool bEnds)
{
	const uint64 beganMs = GetClockMs();
	while (true)
	{
		for (Seen_D& seen : Providers)
		{
			const WatchStop_E stop = WaitForRest(seen, beganMs);
			if (stop == WatchStop_E::No)
			{
				continue;
			}
			if (stop == WatchStop_E::Cancelled)
			{
				bCutShort = true;
				return "this process ends";
			}
			if (!bEnds)
			{
				return DescribeStillChanging(seen.Provider->GetName(), FindLeftLock(seen));
			}
			if (seen.Provider->Look().Activity == VcsActivity_E::Rewriting)
			{
				return FString::Format(
					"{} is still changing files: try again when it is done", seen.Provider->GetName());
			}
		}
		const std::vector<size_t> missing = FindMissing();
		for (const size_t step : missing)
		{
			States[step].bStays = States[step].bStays || !HasLastBytes(step) || (!bEnds && IsLeftToItsSteps(step));
			if (bEnds)
			{
				JoinPair(step);
			}
		}
		const size_t count = BringBack(missing);
		if (bCutShort)
		{
			return "this process ends";
		}
		if (!WhyNotBack.IsEmpty())
		{
			return WhyNotBack;
		}
		// Once more after files that have come, unless nothing was written meanwhile that could take them again.
		if (count == 0u || std::ranges::all_of(Providers, [] (Seen_D& Seen)
			{
				Seen.Rest.Restart();
				(void)Seen.Rest.Look();
				return Seen.Rest.IsEnough();
			}))
		{
			return {};
		}
	}
}

bool OpWatch_T::HasLastBytesAtOldPlace (size_t Step, const platform::SFileStat& From)
{
	std::optional<Compared_D>& known = States[Step].Compared;
	const std::filesystem::path name = GetSecondName(Step);
	const std::optional<platform::SFileStat> named = StatFile(name);
	const auto isAsBefore = [] (const platform::SFileStat& Now, const platform::SFileStat& Then)
	{
		return Now.Identity == Then.Identity && Now.Size == Then.Size && Now.LastWriteTime == Then.LastWriteTime;
	};
	if (known.has_value() && isAsBefore(From, known->From) && named.has_value() == known->Name.has_value()
		&& (!named.has_value() || isAsBefore(*named, *known->Name)))
	{
		return known->bSame;
	}
	// The second name first: the file may have been saved after the operation was planned.
	const hash::SContentHash& planned = Steps[Step].Step->Hash;
	bCompared = true;
	const bool bSame = named.has_value()
		? HaveSameBytes(Steps[Step].From, name)
		: !planned.IsValid() || HashFileStable(Steps[Step].From) == planned;
	known = Compared_D { From, named, bSame };
	return bSame;
}

/**
 * Of a Move that nobody has noted, a file at the old place that is another one than the second name's may be what somebody has
 * saved since. Then it is his, and the older one is no loss. Only one that is as the VCS has it was put there by the VCS.
 * The files may be large: when nobody waits any longer, no other one is read (bCutShort).
 */
void OpWatch_T::MarkReplaced (IVcsProvider& Provider)
{
	std::vector<size_t> asked;
	std::vector<FString> files;
	for (size_t index = 0u; index < Steps.size(); ++index)
	{
		const WatchedStep_D& step = Steps[index];
		State_D& state = States[index];
		if (step.Provider != &Provider || step.Step->Kind != EAssetOpStep::Move)
		{
			continue;
		}
		state.bReplaced = false;
		const std::optional<platform::SFileStat> from =
			state.bWrittenOver || StatFile(step.To).has_value() ? std::nullopt : StatFile(step.From);
		const bool bMoved = state.bDone || state.bNoted;
		if (!from.has_value() || (!bMoved && !StatFile(GetSecondName(index)).has_value()))
		{
			continue;
		}
		if (IsEnding() || GetClockMs() >= AnswerUntilMs)
		{
			bCutShort = true;
			return;
		}
		if (HasLastBytesAtOldPlace(index, *from))
		{
			continue;
		}
		state.bReplaced = bMoved;
		if (!bMoved)
		{
			asked.push_back(index);
			files.push_back(FString::FromPath(step.From));
		}
	}
	std::vector<SVcsStatus> states;
	if (!asked.empty() && Provider.StatusOf(files, states).Error == EVcsError::None)
	{
		for (size_t one = 0u; one < std::min(asked.size(), states.size()); ++one)
		{
			States[asked[one]].bReplaced = states[one].State == EVcsState::Clean;
		}
	}
}

std::vector<size_t> OpWatch_T::FindMissing ()
{
	for (const Seen_D& seen : Providers)
	{
		if (seen.Stamp != 0u)
		{
			MarkReplaced(*seen.Provider);
		}
	}
	Lent.reset();   // others may be missing now
	std::vector<size_t> missing;
	for (size_t index = 0u; index < Steps.size(); ++index)
	{
		const WatchedStep_D& step = Steps[index];
		const bool bMove = step.Step->Kind == EAssetOpStep::Move;
		if (step.Provider == nullptr || States[index].bWrittenOver || !MakesFile(*step.Step)
			|| (!bMove && !States[index].bDone))
		{
			continue;
		}
		if (!StatFile(GetTarget(index)).has_value()
			&& !(bMove && !States[index].bReplaced && StatFile(step.From).has_value()))
		{
			missing.push_back(index);
		}
	}
	return missing;
}

bool OpWatch_T::IsWatched (size_t Step) const
{
	const auto seen = std::ranges::find(Providers, Steps[Step].Provider, &Seen_D::Provider);
	return seen != Providers.end() && seen->Stamp != 0u;
}

// Whether the file of Step can be made again.
bool OpWatch_T::HasLastBytes (size_t Step) const
{
	return IsWatched(Step) && (Steps[Step].Step->Kind == EAssetOpStep::WriteFile || !FindLastName(Step).empty());
}

// Of a file that is gone and was written over one that had moved: whether that one is at its old place as it was. An operation
// that goes on moves it and writes it anew.
bool OpWatch_T::IsLeftToItsSteps (size_t Step)
{
	const size_t moved = Steps[Step].Step->Kind != EAssetOpStep::Move ? FindMoveUnder(Step) : kNoStep;
	const std::optional<platform::SFileStat> from =
		moved != kNoStep ? StatFile(Steps[moved].From) : std::optional<platform::SFileStat>();
	return from.has_value() && HasLastBytesAtOldPlace(moved, *from);
}

/**
 * A meta that has moved is written over at its new place, and a command that has put its asset back at the old one has most often
 * put the meta there too, as it was or in an older state. What was written would only be a meta without an asset: what the file
 * held before the operation stays in the undo folder then. Where the VCS knew the asset alone, the meta has to be beside it
 * again. Beside an asset that is at both places, one with other bytes at the old one is another state: it had changes that are
 * only in what was written. And a meta that the operation has made where none was is nothing without its asset.
 */
OpWatch_T::Place_E OpWatch_T::FindPlace (size_t Step)
{
	const SAssetOpStep& step = *Steps[Step].Step;
	const bool bMove = step.Kind == EAssetOpStep::Move;
	const size_t moved = bMove ? Step : FindMoveUnder(Step);
	if (moved == kNoStep)
	{
		const bool bNewMeta = step.Prior == EAssetOpPrior::Absent
			&& GetMetaSource(step.Kind == EAssetOpStep::CopyFile ? step.ToPath : step.Path).has_value();
		return bNewMeta && !HasItsAsset(Step) ? Place_E::Nowhere : Place_E::New;
	}
	const size_t pair = Pairs[moved];
	if (bMove && (pair == kNoStep || !GetMetaSource(step.ToPath).has_value()))
	{
		return Place_E::New;
	}
	const bool bPairAtOld = pair != kNoStep && StatFile(Steps[pair].From).has_value();
	const bool bPairAtNew = pair != kNoStep
		&& (StatFile(Steps[pair].To).has_value()
			|| (States[pair].bReplaced && !States[pair].bStays && HasLastBytes(pair)));   // it comes there
	const bool bApart = bPairAtOld && !bPairAtNew;
	if (const std::optional<platform::SFileStat> from = StatFile(Steps[moved].From); from.has_value())
	{
		return bApart || (!bMove && (!bPairAtNew || bPairAtOld) && HasLastBytesAtOldPlace(moved, *from))
			? Place_E::Nowhere
			: Place_E::New;
	}
	return bApart ? Place_E::Old : Place_E::New;
}

bool OpWatch_T::HasItsAsset (size_t Step) const
{
	const SAssetOpStep& step = *Steps[Step].Step;
	const FString asset(
		GetMetaSource(step.Kind == EAssetOpStep::CopyFile ? step.ToPath : step.Path).value_or(FStringView()));
	std::filesystem::path file = GetTarget(Step);
	if (StatFile(file.replace_extension()).has_value())
	{
		return true;
	}
	for (size_t index = 0u; index < Steps.size(); ++index)
	{
		const SAssetOpStep& other = *Steps[index].Step;
		const bool bWritten = other.Kind == EAssetOpStep::WriteFile;
		if (other.Kind == EAssetOpStep::Trash && other.Path == asset && std::ranges::binary_search(PutAway, index))
		{
			return true;
		}
		if (MakesFile(other) && (bWritten ? other.Path : other.ToPath) == asset)
		{
			return std::ranges::binary_search(PutAway, index)
				|| ((States[index].bDone || other.Kind == EAssetOpStep::Move) && !States[index].bStays
					&& HasLastBytes(index));
		}
	}
	return false;
}

std::filesystem::path OpWatch_T::FindLastName (size_t Step) const
{
	if (std::filesystem::path name = GetSecondName(Step); StatFile(name).has_value())
	{
		return name;
	}
	if (std::filesystem::path name = FindLentName(Step); !name.empty())
	{
		return name;
	}
	const size_t pair = Pairs[Step];
	if (pair == kNoStep || Overwriters[Step] == kNoStep
		|| (!StatFile(Steps[pair].To).has_value() && !StatFile(Steps[pair].From).has_value()
			&& !StatFile(GetSecondName(pair)).has_value() && FindLentName(pair).empty()))
	{
		return {};
	}
	return FindKeptFile(Steps[Overwriters[Step]].Step->PriorHash);
}

/**
 * A file gets its second name only shortly before it moves. An undo copies from the folder of the operation that it takes back,
 * which had moved the same files: that folder has a name of each. Which one is whose is told by the bytes, and each file goes to
 * one step alone, or two assets with the same bytes would be one file from then on.
 */
std::filesystem::path OpWatch_T::FindLentName (size_t Step) const
{
	if (!Lent.has_value())
	{
		Lent.emplace();
		std::map<hash::SContentHash, std::vector<size_t>> wanted;   // by the bytes, the last step first
		const std::vector<std::filesystem::path> folders = FindKeepers();
		for (size_t index = folders.empty() ? 0u : Steps.size(); index-- > 0u;)
		{
			const SAssetOpStep& step = *Steps[index].Step;
			if (step.Kind == EAssetOpStep::Move && step.Hash.IsValid() && !StatFile(Steps[index].From).has_value()
				&& !StatFile(Steps[index].To).has_value() && !StatFile(GetSecondName(index)).has_value())
			{
				wanted[step.Hash].push_back(index);
			}
		}
		const std::optional<KeptNames_T> names =
			wanted.empty() ? std::nullopt : std::make_optional<KeptNames_T>(UndoFolder.parent_path());
		std::unordered_set<platform::SFileIdentity, KeptNames_T::IdentityHash_T> seen;   // one file may have two names there
		for (size_t at = 0u; at < folders.size() && !wanted.empty(); ++at)
		{
			for (std::filesystem::path& file : names->FindOnlyCopies(folders[at]))
			{
				if (wanted.empty() || bCutShort)
				{
					break;
				}
				const std::optional<platform::SFileIdentity> identity = platform::GetFileIdentity(file);
				if (identity.has_value() && !seen.insert(*identity).second)
				{
					continue;
				}
				// The files may be large, and nobody waits any longer.
				bCutShort = IsEnding() || GetClockMs() >= AnswerUntilMs;
				bCompared = true;
				const std::optional<hash::SContentHash> hash = bCutShort ? std::nullopt : HashFileStable(file);
				const auto found = hash.has_value() ? wanted.find(*hash) : wanted.end();
				if (found == wanted.end())
				{
					continue;
				}
				Lent->emplace(found->second.back(), std::move(file));
				found->second.pop_back();
				if (found->second.empty())
				{
					wanted.erase(found);
				}
			}
		}
	}
	const auto lent = Lent->find(Step);
	return lent != Lent->end() ? lent->second : std::filesystem::path();
}

const std::vector<std::pair<hash::SContentHash, std::filesystem::path>>& OpWatch_T::GetKept () const
{
	if (!Kept.has_value())
	{
		Kept.emplace();
		platform::EnumerateDirectory(UndoFolder, [this] (const platform::SDirectoryEntry& Entry)
		{
			const std::filesystem::path file = UndoFolder / Entry.Name.ToPath();
			const FString place =
				FString::Format("Local/Assets/Undo/{}/{}", FString::FromPath(UndoFolder.filename()), Entry.Name);
			const std::optional<hash::SContentHash> hash = IsKeptFile(place) ? HashFileStable(file) : std::nullopt;
			if (hash.has_value())
			{
				Kept->emplace_back(*hash, file);
			}
		});
	}
	return *Kept;
}

std::filesystem::path OpWatch_T::FindKeptFile (const hash::SContentHash& Hash) const
{
	const auto& kept = GetKept();
	const auto found = std::ranges::find(kept, Hash, &std::pair<hash::SContentHash, std::filesystem::path>::first);
	return Hash.IsValid() && found != kept.end() ? found->second : std::filesystem::path();
}

/**
 * Whoever writes into a file itself, instead of putting a new one in its place, writes into the kept one too: they are one file.
 * It has the number of its step then, unless the writer has put the steps in another order. A kept file that nobody has written
 * into shows that: a step has taken it, and not the one with its number.
 */
size_t OpWatch_T::FindStepOfSaved (const std::filesystem::path& File) const
{
	const auto getTaken = [] (const SAssetOpStep& Step)
	{
		return Step.Kind == EAssetOpStep::Trash ? Step.Hash
			: MakesFile(Step) && Step.Prior == EAssetOpPrior::Holds ? Step.PriorHash
			: hash::SContentHash();
	};
	const auto getNumbered = [&] (const std::filesystem::path& Kept)
	{
		const size_t step = FString::FromPath(Kept.filename()).ToUInt32().value_or(~0u);
		return std::pair(step, step < Steps.size() ? getTaken(*Steps[step].Step) : hash::SContentHash());
	};
	for (const auto& [hash, kept] : GetKept())
	{
		if (getNumbered(kept).second != hash
			&& std::ranges::any_of(Steps, [&] (const WatchedStep_D& Step) { return getTaken(*Step.Step) == hash; }))
		{
			return kNoStep;
		}
	}
	const auto [step, taken] = getNumbered(File);
	return taken.IsValid() ? step : kNoStep;
}

void OpWatch_T::Begin (bool bReplay, const std::vector<bool>& Done)
{
	for (size_t index = 0u; index < Steps.size(); ++index)
	{
		const WatchedStep_D& step = Steps[index];
		State_D& state = States[index];
		if (step.Provider == nullptr)
		{
			continue;
		}
		if (step.Step->Kind == EAssetOpStep::Trash)
		{
			state.Source = StatFile(step.From);
			// It was there when the operation was planned.
			state.bOther = !bReplay && !state.Source.has_value() && IsWatched(index);
			bDisturbed = bDisturbed || state.bOther;
		}
		else if (step.Step->Kind == EAssetOpStep::Move)
		{
			state.Source = StatFile(step.From);
			const std::optional<platform::SFileStat> target = bReplay ? StatFile(step.To) : std::nullopt;
			if (target.has_value() && !(state.Source.has_value() && target->Identity == state.Source->Identity))
			{
				// Moved by the earlier run; or with a new file under its old name, and then the step says what it is.
				state = state.Source.has_value() ? State_D() : State_D { std::nullopt, target, true };
			}
			if (state.bDone)
			{
				GiveSecondName(index);
			}
		}
		else if (bReplay && MakesFile(*step.Step) && index < Done.size() && Done[index])
		{
			// Looked after from now on: a command may take it before the steps come to it.
			if (std::optional<platform::SFileStat> target = StatFile(GetTarget(index)); target.has_value())
			{
				state = State_D { std::nullopt, std::move(target), true };
				MarkWrittenOver(index);
				if (step.Step->Kind == EAssetOpStep::CopyFile)
				{
					GiveSecondName(index);
				}
			}
		}
	}
}

bool OpWatch_T::Before (size_t Step)
{
	if (Stopped != WatchStop_E::No)
	{
		return false;
	}
	Seen_D* const seen = FindSeen(Step);
	if (seen == nullptr)
	{
		return true;
	}
	if (Steps[Step].Step->Kind == EAssetOpStep::Move && !States[Step].bDone)
	{
		// Before the look: the move follows that at once. The other one of the asset first: a process that ends between the two
		// leaves no name of a file whose meta has none.
		if (const size_t pair = Pairs[Step]; pair != kNoStep && !States[pair].bDone)
		{
			GiveSecondName(pair);
		}
		GiveSecondName(Step);
	}
	const VcsLook_D look = seen->Provider->Look();
	if (!(look.Activity == VcsActivity_E::Quiet && look.Stamp == seen->Stamp) && !Settle(*seen, false))
	{
		return false;
	}
	// A `git clean` writes nothing that a look could tell of, and a file that is gone counts as deleted.
	States[Step].bOther = States[Step].bOther
		|| (Steps[Step].Step->Kind == EAssetOpStep::Trash && seen->Stamp != 0u
			&& !IsStill(Steps[Step].From, States[Step].Source));
	bDisturbed = bDisturbed || States[Step].bOther;
	return true;
}

size_t OpWatch_T::FindMoveUnder (size_t Step) const
{
	const SAssetOpStep& step = *Steps[Step].Step;
	const auto moved = MovedBy.find(step.Kind == EAssetOpStep::WriteFile ? step.Path : step.ToPath);
	return moved != MovedBy.end() && moved->second != Step ? moved->second : kNoStep;
}

// Step has made its file: where that is one that a Move has brought, it is no longer the Move's.
void OpWatch_T::MarkWrittenOver (size_t Step)
{
	if (const size_t moved = FindMoveUnder(Step); moved != kNoStep)
	{
		States[moved].bWrittenOver = true;
	}
}

void OpWatch_T::After (size_t Step)
{
	const WatchedStep_D& step = Steps[Step];
	State_D& state = States[Step];
	state.bDone = true;
	state.bOther = state.bOther || (step.Step->Kind == EAssetOpStep::Trash && WasTakenFirst(Step));
	bDisturbed = bDisturbed || state.bOther;
	if (OnStep && !state.bOther)   // else the kept file is still to go: also when this process ends before TrashUntaken
	{
		OnStep(Step, true);
	}
	if (!MakesFile(*step.Step))
	{
		return;
	}
	MarkWrittenOver(Step);
	Seen_D* const seen = FindSeen(Step);
	if (seen == nullptr)
	{
		return;
	}
	std::optional<platform::SFileStat> stat = StatFile(GetTarget(Step));
	// Taken away since: it was there a moment ago.
	state.Target = stat.has_value() ? stat : state.Source.has_value() ? state.Source : platform::SFileStat();
	if (step.Step->Kind == EAssetOpStep::CopyFile)
	{
		GiveSecondName(Step);
	}
	// Git renames a file that it knows in the case only by a command of its own, which writes there too.
	if (const VcsLook_D look = step.bCaseOnly ? seen->Provider->Look() : VcsLook_D();
		step.bCaseOnly && look.Activity == VcsActivity_E::Quiet)
	{
		seen->bAtRest = seen->bAtRest && look.Stamp == seen->Stamp;   // or another command wrote there, and nobody can tell
		seen->Stamp = look.Stamp;
	}
}

void OpWatch_T::AfterBack (size_t Step)
{
	State_D& state = States[Step];
	std::optional<platform::SFileStat> stat = StatFile(Steps[Step].From);
	State_D back;
	// Taken away since: it was there a moment ago.
	back.Source = stat.has_value() ? stat : state.Target.has_value() ? state.Target : platform::SFileStat();
	back.bBack = true;
	state = std::move(back);
	if (OnStep)
	{
		OnStep(Step, false);
	}
}

// A file that went to the Bin has a name there.
bool OpWatch_T::WasTakenFirst (size_t Step)
{
	const std::optional<platform::SFileStat>& source = States[Step].Source;
	if (!IsWatched(Step) || !source.has_value() || !source->Identity.IsValid())
	{
		return false;
	}
	if (!KeptLinks.has_value())
	{
		KeptNames.emplace(UndoFolder.parent_path());
		KeptLinks.emplace();
		for (std::filesystem::path& file : KeptNames_T::FindAll(UndoFolder))
		{
			if (const std::optional<platform::SFileIdentity> identity = platform::GetFileIdentity(file);
				identity.has_value())
			{
				KeptLinks->emplace(*identity, std::move(file));
			}
		}
	}
	const auto kept = KeptLinks->find(source->Identity);
	return kept != KeptLinks->end() && !KeptNames->HasNameElsewhere(kept->second);
}

VcsFailure_E OpWatch_T::OnFailure (size_t Step)
{
	Seen_D* const seen = FindSeen(Step);
	if (seen == nullptr)
	{
		return VcsFailure_E::GoBack;
	}
	const VcsLook_D look = seen->Provider->Look();
	if ((look.Activity == VcsActivity_E::Quiet && look.Stamp == seen->Stamp) || States[Step].Retries == kMostRetries
		|| IsEnding())
	{
		return VcsFailure_E::GoBack;
	}
	// A command held the file or a lock, or has taken the file away. Or it only came by, as a `git status` every second does,
	// and another program holds the file for as long as it likes: so not without end.
	++States[Step].Retries;
	return Settle(*seen, false) ? VcsFailure_E::TryAgain : VcsFailure_E::Stop;
}

bool OpWatch_T::Finish ()
{
	if (Stopped != WatchStop_E::No)
	{
		return false;
	}
	for (Seen_D& seen : Providers)
	{
		const VcsLook_D look = seen.Rest.Look();
		// Git deletes the files of a stash one by one and writes nothing of its own meanwhile.
		if (seen.bAtRest && seen.Rest.WasAtOnce() && look.Activity == VcsActivity_E::Quiet && look.Stamp == seen.Stamp
			&& (seen.Stamp == 0u || !HasChanged(seen, false)))
		{
			continue;
		}
		// Nobody waits for new metas: one that a command takes yet is made again.
		if (bMetasOnly && !HasChanged(seen, false))
		{
			continue;
		}
		if (!Settle(seen, true))
		{
			// Whatever was gone is back, and nothing else is another way than the operation wanted it.
			if (Stopped != WatchStop_E::Changed || !bCameToRest || !PutAway.empty() || !Gone.empty()
				|| HasChanged(seen, true))
			{
				return false;
			}
			Stopped = WatchStop_E::No;
			StoppedBy = nullptr;
		}
	}
	return true;
}

WatchStop_E OpWatch_T::WaitABit (const Seen_D& Seen, uint64 BeganMs)
{
	if (IsEnding())
	{
		return WatchStop_E::Cancelled;
	}
	const uint64 nowMs = GetClockMs();
	if (WaitedMs >= LongestWaitMs || nowMs - BeganMs >= Seen.Provider->GetPatienceMs())
	{
		return WatchStop_E::Waited;
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(5));
	WaitedMs += GetClockMs() - nowMs;
	return WatchStop_E::No;
}

WatchStop_E OpWatch_T::WaitForRest (Seen_D& Seen, uint64 BeganMs)
{
	Seen.Rest.Restart();
	while (true)
	{
		(void)Seen.Rest.Look();
		if (Seen.Rest.IsEnough())
		{
			return WatchStop_E::No;
		}
		if (const WatchStop_E stop = WaitABit(Seen, BeganMs); stop != WatchStop_E::No)
		{
			return stop;
		}
	}
}

FString OpWatch_T::FindLeftLock (const Seen_D& Seen) const
{
	const VcsLook_D look = Seen.Provider->Look();
	const bool bStays = look.Activity == VcsActivity_E::Locked && (LongestWaitMs == ~0u || look.QuietMs >= kQuietMs);
	return bStays ? Seen.Provider->FindLockFile() : FString();
}

/**
 * Waits until the VCS of Seen is at rest, and says whether the files are as they were left. A lock alone is most often a
 * command that looks at the tree, a `git status` of somebody's editor every second or so: the files are looked at as soon as it
 * is gone. After a command that puts files away, when something is another way, and behind the last step (bAtEnd), only
 * Rest_T::IsEnough will do. Behind new metas alone it is as before any step: each is an operation of its own, by the thousand at
 * times, and a second for each would hold up whatever a person does meanwhile.
 */
bool OpWatch_T::Settle (Seen_D& Seen, bool bAtEnd)
{
	const uint64 beganMs = GetClockMs();
	bDisturbed = true;
	Seen.Rest.Restart();
	bool bLong = bAtEnd && !bMetasOnly;
	bool bPutsAway = false;
	while (true)
	{
		const VcsLook_D look = Seen.Rest.Look();
		if (look.Activity == VcsActivity_E::Rewriting)
		{
			bLong = true;
			bPutsAway = true;
		}
		Seen.bAtRest = Seen.bAtRest && look.Activity == VcsActivity_E::Quiet && look.Stamp == Seen.Stamp;
		if (look.Activity != VcsActivity_E::Quiet || (bLong && !Seen.Rest.IsEnough()))
		{
			Stopped = WaitABit(Seen, beganMs);
			if (Stopped == WatchStop_E::No)
			{
				continue;
			}
			// A lock that stays, which may be one that a git which crashed has left.
			const bool bLockStays = Stopped == WatchStop_E::Waited && look.Activity == VcsActivity_E::Locked;
			const bool bChanged = bLockStays && HasChanged(Seen, bPutsAway);
			if (bAtEnd && bLockStays && !bChanged && Seen.Rest.HasRested())
			{
				Stopped = WatchStop_E::No;
				return true;
			}
			StoppedBy = Seen.Provider;
			LockFile = bLockStays ? FindLeftLock(Seen) : FString();
			// Not at a start, which waits for a moment only: its files may be on their way.
			if (bChanged && LongestWaitMs == ~0u)
			{
				Stopped = WatchStop_E::Changed;
				PutBackLost(Seen, beganMs, false);
			}
			return false;
		}
		const uint64 startMs = GetClockMs();
		if (!bLong && startMs < Seen.NextLookMs)
		{
			return true;   // Seen.Stamp stays, so the next file asks again
		}
		if (!HasChanged(Seen, bPutsAway))
		{
			Seen.Stamp = look.Stamp;
			Seen.NextLookMs = startMs + 11u * (GetClockMs() - startMs);
			return true;
		}
		if (bLong)
		{
			break;
		}
		bLong = true;
		Seen.Rest.Restart();
	}
	Stopped = WatchStop_E::Changed;
	StoppedBy = Seen.Provider;
	PutBackLost(Seen, beganMs, true);
	return false;
}

/**
 * Most programs save into a new file that takes the old one's name, and a command that only looks at the tree may run beside
 * them: that is no reason to stop, and the file goes on as it is now, also under its second name. It may have been a command
 * all the same (`git reset --hard`), so the one before keeps a name of its own. False when the file is not there, or when it is
 * a written one that holds again what it held before the op: that was a command.
 */
bool OpWatch_T::TakeAsSaved (size_t Step)
{
	State_D& state = States[Step];
	const SAssetOpStep& step = *Steps[Step].Step;
	const std::filesystem::path& file = state.bDone ? GetTarget(Step) : Steps[Step].From;
	const std::optional<platform::SFileStat> now = StatFile(file);
	if (!now.has_value()
		|| (state.bDone && step.Kind != EAssetOpStep::Move && step.Prior == EAssetOpPrior::Holds
			&& HashFileStable(file) == step.PriorHash))
	{
		return false;
	}
	(state.bDone ? state.Target : state.Source) = now;
	state.bOther = step.Kind == EAssetOpStep::Trash;
	bDisturbed = true;
	if (const std::optional<platform::SFileStat> named = platform::Stat(GetSecondName(Step));
		named.has_value() && named->Identity != now->Identity)
	{
		(void)PutSecondNameAside(Step);
		GiveSecondName(Step);
	}
	return true;
}

bool OpWatch_T::HasChanged (const Seen_D& Seen, bool bPutsAway)
{
	for (size_t index = 0u; index < Steps.size(); ++index)
	{
		const WatchedStep_D& step = Steps[index];
		const State_D& state = States[index];
		if (step.Provider != Seen.Provider)
		{
			continue;
		}
		const EAssetOpStep kind = step.Step->Kind;
		const bool bGoes = kind == EAssetOpStep::Move || kind == EAssetOpStep::Trash;
		if (!state.bDone)
		{
			if (bGoes && state.Source.has_value() && !IsStill(step.From, state.Source)
				&& (bPutsAway || !TakeAsSaved(index)))
			{
				return true;
			}
			continue;
		}
		if (kind == EAssetOpStep::MakeFolder
			? !HasFolder(step.From)
			: MakesFile(*step.Step) && !state.bWrittenOver && state.Target.has_value()
				&& !IsStill(GetTarget(index), state.Target) && (bPutsAway || !TakeAsSaved(index)))
		{
			return true;
		}
		if (bGoes && !step.bCaseOnly && StatFile(step.From).has_value())
		{
			return true;
		}
	}
	return false;
}

bool OpWatch_T::WaitsBesideMoved (size_t Step) const
{
	const State_D& state = States[Step];
	const size_t pair = Pairs[Step];
	return pair != kNoStep && States[pair].bDone && !state.bDone && !state.bBack && state.Source.has_value();
}

void OpWatch_T::JoinPair (size_t Step)
{
	const size_t pair = Pairs[Step];
	if (pair == kNoStep)
	{
		return;
	}
	State_D& state = States[Step];
	const State_D& other = States[pair];
	state.bDone = StatFile(Steps[pair].To).has_value() || (other.bReplaced && !other.bStays && HasLastBytes(pair))
		|| (!StatFile(Steps[pair].From).has_value() && (state.bDone || other.bDone));
	state.bBack = !state.bDone;
}

void OpWatch_T::JoinHalves ()
{
	for (size_t index = 0u; index < Steps.size(); ++index)
	{
		const size_t asset = Pairs[index];
		const WatchedStep_D& meta = Steps[index];
		if (asset == kNoStep || meta.bCaseOnly || !GetMetaSource(meta.Step->ToPath).has_value())
		{
			continue;
		}
		const bool bNew = StatFile(Steps[asset].To).has_value();
		const bool bMetaNew = StatFile(meta.To).has_value();
		if (bNew == StatFile(Steps[asset].From).has_value() || bMetaNew == StatFile(meta.From).has_value()
			|| bNew == bMetaNew)
		{
			continue;
		}
		if (FString error; !platform::MoveFileNoReplace(bNew ? meta.From : meta.To, bNew ? meta.To : meta.From, &error))
		{
			log::Warning(
				log::Assets, "'{}' stands apart from its file, and could not be moved to it: {}",
				unicode::ToDisplayText(bNew ? meta.Step->Path : meta.Step->ToPath), unicode::ToDisplayText(error));
			continue;
		}
		States[index].bDone = bNew;
		States[index].bBack = !bNew;
		if (!std::ranges::contains(PutBack, index))
		{
			PutBack.push_back(index);
			Joined.push_back(index);
		}
	}
	std::ranges::sort(PutBack);
}

/**
 * Asked by names alone: a stash has the whole tree as it was when it was made, with each half where it stood then. Of a half that
 * it does not have, the place where it is now counts.
 */
void OpWatch_T::CountApart ()
{
	for (const Seen_D& seen : Providers)
	{
		std::vector<std::pair<size_t, size_t>> pairs;   // an asset and its meta
		std::vector<VcsMissing_D> files;                // four for each: both places of both
		for (size_t index = 0u; index < Steps.size(); ++index)
		{
			const size_t asset = Pairs[index];
			if (asset == kNoStep || Steps[index].Provider != seen.Provider || !IsWatched(index)
				|| Steps[index].bCaseOnly || !GetMetaSource(Steps[index].Step->ToPath).has_value())
			{
				continue;
			}
			pairs.emplace_back(asset, index);
			for (const size_t half : { asset, index })
			{
				files.push_back({ FString::FromPath(Steps[half].To) });
				files.push_back({ FString::FromPath(Steps[half].From) });
			}
		}
		std::vector<bool> held;
		if (pairs.empty() || AskPutAway(*seen.Provider, files, held).Error != EVcsError::None)
		{
			continue;
		}
		for (size_t at = 0u; at < pairs.size(); ++at)
		{
			const auto isAt = [&] (size_t Half, size_t Place)
			{
				const WatchedStep_D& step = Steps[Half == 0u ? pairs[at].first : pairs[at].second];
				const size_t first = 4u * at + 2u * Half;
				return held[first + Place]
					|| (!held[first + 1u - Place] && StatFile(Place == 0u ? step.To : step.From).has_value());
			};
			const bool bStashed = held[4u * at] || held[4u * at + 1u] || held[4u * at + 2u] || held[4u * at + 3u];
			const bool bTogether = (isAt(0u, 0u) && isAt(1u, 0u)) || (isAt(0u, 1u) && isAt(1u, 1u));
			const bool bBoth = (isAt(0u, 0u) || isAt(0u, 1u)) && (isAt(1u, 0u) || isAt(1u, 1u));
			Apart += bStashed && bBoth && !bTogether ? 1u : 0u;
		}
	}
}

/**
 * Of the files that the operation has moved or made: those that are gone, and are not at their old place either, are asked for
 * at the VCS, and get their place back where it does not have them. Then once more, unless it was quiet for so long that no
 * command can have listed the files before they came. bAtRest: Rest_T::IsEnough, by now.
 */
void OpWatch_T::PutBackLost (Seen_D& Seen, uint64 BeganMs, bool bAtRest)
{
	while (true)
	{
		const uint64 stamp = Seen.Provider->Look().Stamp;
		MarkReplaced(*Seen.Provider);
		Lent.reset();
		std::vector<size_t> lost;
		for (size_t index = 0u; index < Steps.size(); ++index)
		{
			const WatchedStep_D& step = Steps[index];
			const State_D& state = States[index];
			const bool bAtOldPlace = state.bBack || WaitsBesideMoved(index);
			if (step.Provider != Seen.Provider || !(state.bDone || bAtOldPlace) || state.bWrittenOver)
			{
				continue;
			}
			if (bAtOldPlace)
			{
				// It may be in none of the lists of a command that looked at its old place too early and at its new one too late.
				if ((state.bReplaced || !StatFile(step.From).has_value()) && !StatFile(step.To).has_value())
				{
					lost.push_back(index);
				}
				continue;
			}
			if (step.Step->Kind == EAssetOpStep::MakeFolder)
			{
				platform::MakeFolder(step.From);
				continue;
			}
			if (!MakesFile(*step.Step) || !state.Target.has_value() || StatFile(GetTarget(index)).has_value())
			{
				continue;
			}
			// Back at its old place, with what it held: as the VCS has it. With anything else, that is another state of it.
			if (step.Step->Kind == EAssetOpStep::Move && !state.bReplaced && StatFile(step.From).has_value())
			{
				continue;
			}
			lost.push_back(index);
		}
		const size_t count = BringBack(lost);
		if (bCutShort)
		{
			Stopped = WatchStop_E::Cancelled;
			return;
		}
		Seen.Rest.Restart();
		const VcsLook_D look = Seen.Rest.Look();
		bCameToRest = bAtRest && look.Activity != VcsActivity_E::Rewriting
			&& (count == 0u || (look.Stamp == stamp && Seen.Rest.IsEnough()));
		// When it does not come to rest: the operation has stopped already, and whoever goes on with it brings them back.
		if (bCameToRest || WaitForRest(Seen, BeganMs) != WatchStop_E::No)
		{
			bLooked = bCameToRest && Gone.empty() && Providers.size() == 1u;
			return;
		}
		bAtRest = true;
	}
}

SVcsResult OpWatch_T::AskPutAway (
	IVcsProvider& Provider,
	const std::vector<VcsMissing_D>& Files,
	std::vector<bool>& Out)
{
	const auto shouldStop = [this] { return IsEnding() || GetClockMs() >= AnswerUntilMs; };
	SVcsResult result = Provider.FindPutAway(Files, Since, Out, shouldStop);
	bCutShort = bCutShort || (!Files.empty() && shouldStop());
	Out.resize(Files.size(), false);
	return result;
}

bool OpWatch_T::IsPutAway (
	IVcsProvider& Provider,
	const std::filesystem::path& File,
	const std::filesystem::path& LastName)
{
	AnswerUntilMs = LongestWaitMs != ~0u ? GetClockMs() + LongestWaitMs : AnswerUntilMs;
	std::vector<bool> held;
	const SVcsResult asked = AskPutAway(Provider, { { FString::FromPath(File), FString::FromPath(LastName) } }, held);
	return asked.Error == EVcsError::None && held.front();
}

// What the WriteFile Step has written, in a file for the VCS to compare. Never into one that is there: it may be another name of
// somebody's file. Nobody reads it after a crash, so nobody waits for the disk. Empty: it could not be written.
std::filesystem::path OpWatch_T::WriteForQuestion (size_t Step) const
{
	std::filesystem::path name = GetSecondName(Step);
	platform::RemoveFile(name);
	const bool bWritten =
		!platform::Stat(name).has_value() && platform::WriteFileBytes(name, Steps[Step].Step->Bytes, false);
	return bWritten ? name : std::filesystem::path();
}

/**
 * A stash has a file in one of two trees: with what git did not know, or, when it was only told of it (`git add`), with all that
 * it knows. The second one has files as they were before the operation, too. So what the operation has moved, copied or written
 * over another file is looked for in both by its bytes, where those can be had. What it has written where nothing was, or over a
 * file that it had moved there, is looked for by its name alone: whatever the stash has of that name is this file, also when
 * somebody has saved it since.
 */
std::vector<size_t> OpWatch_T::FindPutAway (const std::vector<size_t>& Lost)
{
	std::vector<size_t> putAway;
	std::vector<std::filesystem::path> written;
	const bool bHasFolder = HasFolder(UndoFolder);
	const auto forget = [&]
	{
		for (const std::filesystem::path& file : written)
		{
			platform::RemoveFile(file);
		}
		written.clear();
	};
	for (size_t begin = 0u; begin < Lost.size();)
	{
		IVcsProvider* const provider = Steps[Lost[begin]].Provider;
		size_t end = begin;
		std::vector<VcsMissing_D> files;   // two for each
		for (; end < Lost.size() && Steps[Lost[end]].Provider == provider; ++end)
		{
			const WatchedStep_D& step = Steps[Lost[end]];
			const bool bMove = step.Step->Kind == EAssetOpStep::Move;
			const bool bWritten = step.Step->Kind == EAssetOpStep::WriteFile;
			// Without the undo folder nothing was kept of what it replaced, and none is made for a question: its creation says
			// when the operation began.
			const bool bByBytes = bWritten && bHasFolder && step.Step->Prior != EAssetOpPrior::Absent
				&& FindMoveUnder(Lost[end]) == kNoStep;
			if (bByBytes && (IsEnding() || GetClockMs() >= AnswerUntilMs))
			{
				bCutShort = true;
				forget();
				return {};
			}
			const std::filesystem::path name = bByBytes ? WriteForQuestion(Lost[end])
				: bWritten ? std::filesystem::path()
				: FindLastName(Lost[end]);
			if (bByBytes && !name.empty())
			{
				written.push_back(name);
			}
			VcsMissing_D file { FString::FromPath(GetTarget(Lost[end])), FString::FromPath(name) };
			files.push_back(file);
			if (bMove)
			{
				file.File = FString::FromPath(step.From);
			}
			else if (bByBytes && !name.empty())
			{
				// By its name as well, among what git did not know: it may have been stored before it was written last.
				file.LastName = FString();
				file.bNew = true;
			}
			files.push_back(std::move(file));
		}
		std::vector<bool> held;
		const SVcsResult asked = AskPutAway(*provider, files, held);
		forget();
		if (bCutShort)
		{
			return {};
		}
		if (asked.Error != EVcsError::None)
		{
			// All of them then: one that is there twice is in the way of getting it from the VCS, and one that is nowhere is lost.
			log::Warning(
				log::Assets, "{} does not say which files it has put away: {}", provider->GetName(), asked.Message);
		}
		for (size_t at = begin; at < end; ++at)
		{
			const size_t file = 2u * (at - begin);
			if (held[file] || held[file + 1u])
			{
				putAway.push_back(Lost[at]);
			}
		}
		begin = end;
	}
	return putAway;
}

size_t OpWatch_T::BringBack (const std::vector<size_t>& Lost)
{
	size_t count = 0u;
	PutAway = FindPutAway(Lost);
	Gone.clear();
	WhyNotBack = FString();
	if (bCutShort)
	{
		return 0u;
	}
	// An asset has its place by now when the turn of its meta comes.
	std::vector<size_t> inOrder = Lost;
	std::ranges::stable_partition(inOrder, [this] (size_t Step)
	{
		const SAssetOpStep& step = *Steps[Step].Step;
		return !GetMetaSource(step.ToPath.IsEmpty() ? step.Path : step.ToPath).has_value();
	});
	for (const size_t lost : inOrder)
	{
		const Place_E place = std::ranges::binary_search(PutAway, lost) ? Place_E::Nowhere : FindPlace(lost);
		if (place == Place_E::Nowhere)
		{
			continue;
		}
		size_t step = lost;
		const std::filesystem::path* target = nullptr;
		if (place == Place_E::Old && !States[lost].bStays)
		{
			const size_t moved = Steps[lost].Step->Kind == EAssetOpStep::Move ? lost : FindMoveUnder(lost);
			States[moved].bWrittenOver = false;
			States[moved].bDone = false;
			States[moved].bBack = true;
			// As it was before; else as it was written.
			const bool bAsBefore = moved == lost || !FindLastName(moved).empty();
			step = bAsBefore ? moved : lost;
			target = bAsBefore ? nullptr : &Steps[moved].From;
		}
		if (States[lost].bStays || !GiveBack(step, target))
		{
			Gone.push_back(lost);
			continue;
		}
		++count;
		if (std::ranges::find(PutBack, step) == PutBack.end())
		{
			PutBack.push_back(step);
		}
	}
	std::ranges::sort(PutBack);
	std::ranges::sort(Gone);
	return count;
}

bool OpWatch_T::MayMissFiles () const
{
	if (bLooked)
	{
		return false;
	}
	for (size_t index = 0u; index < Steps.size(); ++index)
	{
		if (States[index].bBack || (States[index].bDone && MakesFile(*Steps[index].Step)))
		{
			return true;
		}
	}
	return false;
}

/**
 * `git stash` puts the committed state of a file that git knows where the operation had changed it, or to where it had moved it
 * from, and has what the operation had made. Nothing is missing then. But whoever does such a step anew stands in the way of
 * `git stash pop`. A stash that was made since the operation began has another state than the committed one under that name: that
 * is the operation's, or a later one.
 */
void OpWatch_T::AddTakenBack ()
{
	std::vector<size_t> found;
	for (const Seen_D& seen : Providers)
	{
		std::vector<size_t> back;
		std::vector<VcsMissing_D> files;
		for (size_t index = 0u; index < Steps.size() && !bCutShort; ++index)
		{
			const SAssetOpStep& step = *Steps[index].Step;
			const State_D& state = States[index];
			if (Steps[index].Provider != seen.Provider || !IsWatched(index) || !(state.bDone || state.bNoted)
				|| state.bWrittenOver || state.bReplaced || !MakesFile(step))
			{
				continue;
			}
			const bool bThere = StatFile(GetTarget(index)).has_value();
			if (step.Kind == EAssetOpStep::Move
				? !bThere && StatFile(Steps[index].From).has_value()
				: bThere && step.Prior == EAssetOpPrior::Holds && FindMoveUnder(index) == kNoStep)
			{
				back.push_back(index);
				files.push_back({ FString::FromPath(GetTarget(index)) });
			}
		}
		if (back.empty())
		{
			continue;
		}
		std::vector<bool> held;
		(void)AskPutAway(*seen.Provider, files, held);   // nothing is lost where it does not say
		for (size_t at = 0u; at < back.size() && !bCutShort; ++at)
		{
			const SAssetOpStep& step = *Steps[back[at]].Step;
			if (held[at] && step.Kind != EAssetOpStep::Move)
			{
				// Most often it is as the operation left it: popped, or never taken.
				bCutShort = IsEnding() || GetClockMs() >= AnswerUntilMs;
				bCompared = true;
				held[at] = !bCutShort && HashFileStable(GetTarget(back[at])) == step.PriorHash;
			}
			if (held[at])
			{
				found.push_back(back[at]);
			}
		}
	}
	if (bCutShort)
	{
		PutAway.clear();
		Gone.clear();
		return;
	}
	PutAway.insert(PutAway.end(), found.begin(), found.end());
	std::ranges::sort(PutAway);
	PutAway.erase(std::ranges::unique(PutAway).begin(), PutAway.end());
}

std::vector<bool> OpWatch_T::FindDone () const
{
	std::vector<bool> done(Steps.size(), false);
	for (size_t index = 0u; index < Steps.size(); ++index)
	{
		done[index] = States[index].bDone && !std::ranges::binary_search(PutAway, index)
			&& (!MakesFile(*Steps[index].Step) || Steps[index].Provider == nullptr
				|| StatFile(GetTarget(index)).has_value())
			&& !(Steps[index].Step->Kind == EAssetOpStep::Trash && StatFile(Steps[index].From).has_value());
	}
	return done;
}

void OpWatch_T::AddTakenSources (std::vector<size_t>& InOutPutAway, std::vector<size_t>& InOutGone)
{
	for (const Seen_D& seen : Providers)
	{
		std::vector<size_t> taken;
		std::vector<VcsMissing_D> files;
		for (size_t index = 0u; index < Steps.size(); ++index)
		{
			if (Steps[index].Provider == seen.Provider && !States[index].bDone && !States[index].bBack
				&& States[index].Source.has_value() && !StatFile(Steps[index].From).has_value()
				&& !std::ranges::contains(PutAway, index) && !std::ranges::contains(Gone, index))
			{
				taken.push_back(index);
				files.push_back({ FString::FromPath(Steps[index].From) });
			}
		}
		std::vector<bool> held;
		(void)AskPutAway(*seen.Provider, files, held);   // that it does not say was told of with those that were moved
		for (size_t at = 0u; at < taken.size(); ++at)
		{
			(held[at] ? InOutPutAway : InOutGone).push_back(taken[at]);
		}
	}
}

/**
 * The files that a deletion has not come to have a name at their place yet, or in the Recycle Bin where the journal lost a note:
 * what is left in the undo folder alone was taken away or replaced. Which step a kept file is of is found by its bytes, since the
 * undo folder is numbered as the operation was planned (OpUndo.h). Of files with the same bytes any may be any other.
 */
std::vector<Untrashed_D> OpWatch_T::FindUntrashed (const std::vector<bool>& Done) const
{
	const auto isLeft = [&] (size_t Step)
	{
		return Steps[Step].Step->Kind == EAssetOpStep::Trash && Steps[Step].Provider != nullptr
			&& !(Step < Done.size() && Done[Step]);
	};
	std::vector<size_t> left;
	for (size_t index = 0u; index < Steps.size(); ++index)
	{
		if (isLeft(index))
		{
			left.push_back(index);
		}
	}
	std::vector<Untrashed_D> files;
	if (left.empty())
	{
		return files;
	}
	for (const std::filesystem::path& name : KeptNames_T(UndoFolder.parent_path()).FindOnlyCopies(UndoFolder))
	{
		const std::optional<hash::SContentHash> hash = HashFileStable(name);
		const auto step = std::ranges::find_if(left, [&] (size_t Step)
		{
			return hash.has_value() && Steps[Step].Step->Hash == *hash && !HaveSameBytes(Steps[Step].From, name);
		});
		if (step != left.end())
		{
			files.push_back({ *step, name, StatFile(Steps[*step].From).has_value() });
			left.erase(step);
		}
	}
	std::ranges::sort(files, {}, &Untrashed_D::Step);
	return files;
}

void OpWatch_T::AskForUntrashed (std::vector<Untrashed_D>& InOutFiles)
{
	std::vector<Untrashed_D> left;
	for (const Seen_D& seen : Providers)
	{
		std::vector<Untrashed_D> asked;
		std::vector<VcsMissing_D> files;
		for (const Untrashed_D& file : InOutFiles)
		{
			if (Steps[file.Step].Provider == seen.Provider)
			{
				asked.push_back(file);
				files.push_back({ FString::FromPath(Steps[file.Step].From), FString::FromPath(file.Name) });
			}
		}
		std::vector<bool> held;
		if (!asked.empty() && !bCutShort)
		{
			(void)AskPutAway(*seen.Provider, files, held);   // that it does not say: the file is somewhere twice then
		}
		for (size_t at = 0u; at < asked.size(); ++at)
		{
			if (at < held.size() && held[at] && !bCutShort)
			{
				PutAway.push_back(asked[at].Step);
			}
			else
			{
				left.push_back(std::move(asked[at]));
			}
		}
	}
	std::ranges::sort(PutAway);
	std::ranges::sort(left, {}, &Untrashed_D::Step);
	InOutFiles = std::move(left);
}

/**
 * The process ended between two halves, or before its first file, and a stash has the rest. Somebody who goes on finds the files
 * gone, or as they were committed at the place that they were to go to, and calls the operation finished; and with the next pop
 * the halves are apart.
 */
void OpWatch_T::AskForSources (const std::vector<bool>& Done)
{
	for (const Seen_D& seen : Providers)
	{
		std::vector<size_t> asked;
		std::vector<VcsMissing_D> files;
		for (size_t index = 0u; index < Steps.size(); ++index)
		{
			if (Steps[index].Provider == seen.Provider && Steps[index].Step->Kind == EAssetOpStep::Move
				&& !Steps[index].bCaseOnly && !(index < Done.size() && Done[index])
				&& !std::ranges::binary_search(PutAway, index) && !StatFile(Steps[index].From).has_value())
			{
				asked.push_back(index);
				files.push_back({ FString::FromPath(Steps[index].From) });
			}
		}
		std::vector<bool> held;
		if (!asked.empty() && !bCutShort)
		{
			(void)AskPutAway(*seen.Provider, files, held);   // nothing is lost where it does not say
		}
		for (size_t at = 0u; at < held.size() && !bCutShort; ++at)
		{
			if (held[at])
			{
				PutAway.push_back(asked[at]);
			}
		}
		std::ranges::sort(PutAway);
	}
}

FString OpWatch_T::PutBackUntrashed (const std::vector<bool>& Done, bool bEnds)
{
	std::vector<Untrashed_D> files = FindUntrashed(Done);
	AnswerUntilMs = LongestWaitMs != ~0u ? GetClockMs() + LongestWaitMs : AnswerUntilMs;
	AskForUntrashed(files);
	if (!bEnds)
	{
		AskForSources(Done);
	}
	if (bCutShort)
	{
		return IsEnding()
			? FString("this process ends")
			: FString("the version control system did not say in time whether it has files of it put away");
	}
	if (!bEnds && !PutAway.empty())
	{
		return {};
	}
	const auto isMeta = [this] (size_t Step) { return GetMetaSource(Steps[Step].Step->Path).has_value(); };
	std::ranges::stable_partition(files, [&isMeta] (const Untrashed_D& File) { return !isMeta(File.Step); });
	std::vector<Untrashed_D> toBin;
	for (Untrashed_D& file : files)
	{
		const std::filesystem::path& place = Steps[file.Step].From;
		if (bEnds && !file.bTaken && isMeta(file.Step) && !HasItsAsset(file.Step))
		{
			toBin.push_back(std::move(file));   // where its asset is: nobody wants a meta alone
			continue;
		}
		FString error;
		if (!file.bTaken && MakeFolderFor(place, &error) && platform::LinkOrCopyFile(file.Name, place, &error))
		{
			if (bEnds)
			{
				PutBack.push_back(file.Step);
			}
			continue;
		}
		if (!file.bTaken)
		{
			log::Warning(
				log::Assets, "'{}' is gone, and could not be put back: {}",
				unicode::ToDisplayText(Steps[file.Step].Step->Path), unicode::ToDisplayText(error));
			file.bTaken = true;
		}
		toBin.push_back(std::move(file));
	}
	TrashKept(toBin);
	bUntrashedBack = bEnds;
	return {};
}

bool OpWatch_T::MakeMeta (size_t Step, const std::filesystem::path& Place, const std::vector<bool>& Done, bool bEnds)
{
	const SAssetOpStep& step = *Steps[Step].Step;
	if (step.Kind == EAssetOpStep::WriteFile && (!bEnds || States[Step].bDone || (Step < Done.size() && Done[Step])))
	{
		return platform::WriteFileNew(Place, step.Bytes);
	}
	const hash::SContentHash& hash = step.Kind == EAssetOpStep::WriteFile ? step.PriorHash : step.Hash;
	std::filesystem::path name = step.Kind == EAssetOpStep::Move || step.Kind == EAssetOpStep::CopyFile
		? FindLastName(Step)
		: std::filesystem::path();
	name = name.empty() && hash.IsValid() ? FindKeptFile(hash) : std::move(name);
	if (name.empty() && step.Kind == EAssetOpStep::CopyFile && IsKeptFile(step.Path))
	{
		const std::filesystem::path kept = step.Path.ToPath();
		name = UndoFolder.parent_path() / kept.parent_path().filename() / kept.filename();
	}
	return !name.empty() && platform::LinkOrCopyFile(name, Place);
}

/**
 * An asset with its meta has one place, or two when it moves. An operation is about thousands of them, and nearly all are whole:
 * the VCS is asked once, about the others.
 */
void OpWatch_T::MatchMetas (const std::vector<bool>& Done, bool bEnds)
{
	struct Place_D
	{
		FString Asset;   // mount path
		std::filesystem::path File;
		size_t Other = kNoStep;
		std::vector<size_t> Metas;   // the steps about the meta that is to be here
		bool bLinks = false;         // more than one move comes here or goes from here
		bool bAsset = false;         // a step is about the asset
		bool bTaken = false;         // a step has taken the asset away
		bool bTarget = false;        // a move of it comes here
		bool bPut = false;           // a step has put the meta here
		bool bMade = false;          // a step has made the asset
		bool bReturned = false;      // a move had taken the asset away, and it is here again
		bool bUnnoted = false;       // a step is to make the meta where none was, and the journal does not have it as done
		bool bOthers = false;        // a file that the operation wanted to make here it has not made: whatever is here is another
	};

	if (bMetasOnly || bCutShort)
	{
		return;
	}
	JoinHalves();
	std::vector<Place_D> places;
	std::vector<const IVcsProvider*> providers;   // beside places
	TStringMapIgnoreCase<size_t> known;
	const auto getPlace = [&] (size_t Step, FStringView Path, const std::filesystem::path& File)
	{
		const std::optional<FStringView> source = GetMetaSource(Path);
		const auto [found, bNew] = known.emplace(source.value_or(Path), places.size());
		if (bNew)
		{
			Place_D& place = places.emplace_back();
			place.Asset = FString(source.value_or(Path));
			place.File = File;
			place.File = source.has_value() ? place.File.replace_extension() : place.File;
			providers.push_back(Steps[Step].Provider);
		}
		if (source.has_value())
		{
			places[found->second].Metas.push_back(Step);
		}
		places[found->second].bAsset = places[found->second].bAsset || !source.has_value();
		return found->second;
	};
	// The log may have a move as done that was taken back since.
	const auto isDone = [&] (size_t Step)
	{
		return States[Step].bDone || (Step < Done.size() && Done[Step] && !States[Step].bBack);
	};
	for (size_t index = 0u; index < Steps.size(); ++index)
	{
		const WatchedStep_D& step = Steps[index];
		const EAssetOpStep kind = step.Step->Kind;
		const bool bMove = kind == EAssetOpStep::Move;
		if (step.Provider == nullptr || step.bCaseOnly
			|| !(
				bMove || kind == EAssetOpStep::Trash || kind == EAssetOpStep::WriteFile
				|| kind == EAssetOpStep::CopyFile))
		{
			continue;
		}
		const bool bDone = isDone(index);
		const bool bMeta =
			GetMetaSource(bMove || kind != EAssetOpStep::CopyFile ? step.Step->Path : step.Step->ToPath).has_value();
		const size_t to =
			bMove || kind == EAssetOpStep::CopyFile ? getPlace(index, step.Step->ToPath, step.To) : kNoStep;
		const size_t from = kind != EAssetOpStep::CopyFile ? getPlace(index, step.Step->Path, step.From) : kNoStep;
		if (bMove)
		{
			places[to].bTarget = true;
			for (const auto& [place, other] : { std::pair(from, to), std::pair(to, from) })
			{
				places[place].bLinks =
					places[place].bLinks || (places[place].Other != kNoStep && places[place].Other != other);
				places[place].Other = other;
			}
		}
		// An undo wants the same asset there, and an older state of it has the same meta.
		if (!bDone && !bMeta && kind != EAssetOpStep::Trash && !bMove && step.Step->Prior == EAssetOpPrior::Absent
			&& !(kind == EAssetOpStep::CopyFile && IsKeptFile(step.Step->Path)))
		{
			places[to != kNoStep ? to : from].bOthers = true;
		}
		// One that is gone nevertheless was trashed, and only the note of that is missing.
		if (!bMeta && ((bDone && bMove) || (kind == EAssetOpStep::Trash && (bDone || bUntrashedBack))))
		{
			places[from].bTaken = true;
		}
		if (bDone && !bMeta && (kind == EAssetOpStep::WriteFile || kind == EAssetOpStep::CopyFile))
		{
			places[to != kNoStep ? to : from].bMade = true;
		}
		if (bDone && bMeta && kind != EAssetOpStep::Trash)
		{
			Place_D& place = places[to != kNoStep ? to : from];
			place.bPut = true;
		}
		if (!bDone && bMeta && step.Step->Prior == EAssetOpPrior::Absent
			&& (kind == EAssetOpStep::WriteFile || kind == EAssetOpStep::CopyFile))
		{
			places[to != kNoStep ? to : from].bUnnoted = bUntrashedBack;
		}
		if (bMove && States[index].bBack)
		{
			(bMeta ? places[from].bPut : places[from].bReturned) = true;
		}
		if (bMeta && std::ranges::contains(PutBack, index))
		{
			places[to != kNoStep && States[index].bDone ? to : from != kNoStep ? from : to].bPut = true;
		}
	}

	struct Work_D
	{
		size_t Place;
		bool bBins;
	};


	const auto getMeta = [] (const std::filesystem::path& File)
	{
		return std::filesystem::path(File) += FStringView(MetaFileSuffix).ToPath();
	};
	const auto isThere = [] (const std::filesystem::path& File) { return platform::Stat(File).has_value(); };
	const auto getGuid = [&] (const Place_D& Place)
	{
		SMetaParseResult parsed;
		ParseMeta(platform::ReadFileText(getMeta(Place.File)).value_or(FString()), parsed);
		return parsed.State == EMetaParseState::Ok ? parsed.Meta.Guid : SGuid();
	};
	// Whether the meta of Place is one that the operation knows, and nobody's who has saved it since.
	const auto isKnownMeta = [&] (const Place_D& Place)
	{
		const std::optional<hash::SContentHash> hash = HashFileStable(getMeta(Place.File));
		return hash.has_value() && std::ranges::any_of(Place.Metas, [&] (size_t Step)
		{
			const SAssetOpStep& step = *Steps[Step].Step;
			return *hash == step.Hash || *hash == step.PriorHash
				|| (step.Kind == EAssetOpStep::WriteFile && *hash == hash::HashContent(step.Bytes));
		});
	};
	const auto isSameAsset = [&] (const Place_D& One, const Place_D& Other)
	{
		const SGuid guid = getGuid(One);
		return guid.IsValid() ? guid == getGuid(Other) : isKnownMeta(One) && isKnownMeta(Other);
	};
	// Who gives up has written nothing: only what it has moved there and back is its to look after.
	const bool bGivesUp = bEnds && !bUntrashedBack;
	std::vector<Work_D> work;
	for (size_t index = 0u; index < places.size(); ++index)
	{
		const Place_D& place = places[index];
		const Place_D* const other = place.Other != kNoStep ? &places[place.Other] : nullptr;
		if (place.bLinks || (other != nullptr && other->bLinks) || place.Metas.empty())
		{
			continue;
		}
		const bool bAsset = isThere(place.File);
		const bool bMeta = StatFile(getMeta(place.File)).has_value();
		if (bAsset == bMeta)
		{
			continue;
		}
		const bool bOtherAsset = other != nullptr && isThere(other->File);
		const bool bOtherMeta = other != nullptr && StatFile(getMeta(other->File)).has_value();
		// A deletion or a move of a meta alone was asked for as such.
		const bool bAlone = other != nullptr && !place.bAsset && !other->bAsset;
		// Files at both places: one of them is the asset, and the other one is somebody's.
		const bool bOwn = !place.bOthers && (!bOtherAsset || (place.bTarget ? other->bTaken : !place.bTaken));
		if (bAsset ? !bOtherMeta && bOwn && (bGivesUp ? place.bReturned : bEnds || place.bAsset || place.bPut)
			: bOtherAsset ? bOtherMeta && isSameAsset(place, *other)
			: !bAlone && (place.bPut || place.bTaken || place.bUnnoted) && isKnownMeta(place))
		{
			work.push_back({ index, bMeta });
		}
	}
	for (const Seen_D& seen : Providers)
	{
		std::vector<Work_D> asked;
		std::vector<VcsMissing_D> files;
		for (const Work_D& one : work)
		{
			if (providers[one.Place] != seen.Provider)
			{
				continue;
			}
			asked.push_back(one);
			const size_t other = places[one.Place].Other;
			for (const size_t place : { one.Place, other != kNoStep ? other : one.Place })
			{
				const std::filesystem::path& file = places[place].File;
				files.push_back({ FString::FromPath(one.bBins ? file : getMeta(file)) });
			}
		}
		std::vector<bool> held;
		if (asked.empty() || AskPutAway(*seen.Provider, files, held).Error != EVcsError::None || bCutShort)
		{
			continue;   // nobody can say where the other half is
		}
		std::vector<FString> toBin;
		std::vector<MatchedMeta_D> binned;
		for (size_t at = 0u; at < asked.size(); ++at)
		{
			const Place_D& place = places[asked[at].Place];
			if (held[2u * at] || held[2u * at + 1u])
			{
				continue;
			}
			const std::filesystem::path meta = getMeta(place.File);
			if (asked[at].bBins)
			{
				toBin.push_back(FString::FromPath(meta));
				binned.push_back({ place.Metas.back(), GetMetaPath(place.Asset), true });
				continue;
			}
			// The last step that has written it knows it as it was to be; then whoever has another name of it.
			for (size_t step = place.Metas.size(); step-- > 0u;)
			{
				// Who gives up makes no new meta for a file that somebody else has put there.
				const SAssetOpStep& one = *Steps[place.Metas[step]].Step;
				const bool bNew = one.Prior == EAssetOpPrior::Absent
					&& (one.Kind == EAssetOpStep::WriteFile || one.Kind == EAssetOpStep::CopyFile);
				if (bEnds && bNew && !place.bMade && !isDone(place.Metas[step]))
				{
					continue;
				}
				if (MakeMeta(place.Metas[step], meta, Done, bEnds))
				{
					Matched.push_back({ place.Metas[step], GetMetaPath(place.Asset), false });
					break;
				}
			}
		}
		if (const SVcsResult result = toBin.empty() ? SVcsResult() : seen.Provider->Delete(toBin);
			result.Error != EVcsError::None)
		{
			log::Warning(log::Assets, "A meta without its file could not go to the Recycle Bin: {}", result.Message);
		}
		for (size_t at = 0u; at < toBin.size(); ++at)
		{
			if (!isThere(toBin[at].ToPath()))
			{
				Matched.push_back(std::move(binned[at]));
			}
		}
	}
	for (const MatchedMeta_D& meta : Matched)
	{
		log::Info(
			log::Assets, "'{}' {}.", unicode::ToDisplayText(meta.Path),
			meta.bBinned ? "is in the Recycle Bin: its file is gone" : "was gone, and is beside its file again");
	}
}

void OpWatch_T::TrashUntaken (std::vector<bool> Left)
{
	Left.resize(Steps.size(), false);
	for (size_t index = 0u; index < Steps.size(); ++index)
	{
		Left[index] =
			Left[index] || (States[index].bDone && !States[index].bOther) || std::ranges::contains(Binned, index);
	}
	std::vector<Untrashed_D> files = FindUntrashed(Left);
	AnswerUntilMs = LongestWaitMs != ~0u ? GetClockMs() + LongestWaitMs : AnswerUntilMs;
	AskForUntrashed(files);
	TrashKept(files);
}

bool OpWatch_T::MakeFolderFor (const std::filesystem::path& File, FString* OutError)
{
	std::vector<std::filesystem::path> missing;
	for (std::filesystem::path folder = File.parent_path();
		!platform::Stat(folder).has_value() && folder.has_relative_path(); folder = folder.parent_path())
	{
		missing.push_back(folder);
	}
	if (!platform::MakeFolder(File.parent_path(), OutError))
	{
		return false;
	}
	MadeFolders.insert(MadeFolders.end(), missing.rbegin(), missing.rend());
	return true;
}

void OpWatch_T::RemoveMadeFolders ()
{
	for (size_t index = MadeFolders.size(); index-- > 0u;)
	{
		(void)platform::RemoveEmptyFolder(MadeFolders[index]);
	}
	MadeFolders.clear();
}

/**
 * Whoever takes such a file out of the Recycle Bin again finds it at its place, or, where that was not free, in
 * Local/Assets/Deleted under the path that it had in the project: not in the undo folder, which goes one day with all that is in
 * it.
 */
void OpWatch_T::TrashKept (std::span<const Untrashed_D> Files)
{
	const std::filesystem::path local = UndoFolder.parent_path().parent_path();   // Local/Assets
	const std::filesystem::path ownerRoot = local.parent_path().parent_path();
	for (const Seen_D& seen : Providers)
	{
		std::vector<Untrashed_D> gone;
		std::vector<FString> places;
		const size_t madeBefore = MadeFolders.size();
		for (const Untrashed_D& file : Files)
		{
			const std::filesystem::path& place = Steps[file.Step].From;
			if (Steps[file.Step].Provider != seen.Provider)
			{
				continue;
			}
			const std::filesystem::path below = place.lexically_relative(ownerRoot);
			std::filesystem::path name = place;
			// One that somebody has taken out of the Bin there stays as it is.
			for (uint32 count = 1u; file.bTaken && (count == 1u || platform::Stat(name).has_value()); ++count)
			{
				const std::filesystem::path root =
					count == 1u ? local / "Deleted" : local / FString::Format("Deleted {}", count).ToPath();
				name = root / (below.empty() || *below.begin() == ".." ? place.filename() : below);
			}
			FString error;
			if (MakeFolderFor(name, &error) && platform::LinkOrCopyFile(file.Name, name, &error))
			{
				gone.push_back(file);
				places.push_back(FString::FromPath(name));
				continue;
			}
			log::Warning(
				log::Assets, "'{}' could not go to the Recycle Bin as it was: {}",
				unicode::ToDisplayText(Steps[file.Step].Step->Path), unicode::ToDisplayText(error));
		}
		const SVcsResult result = places.empty() ? SVcsResult() : seen.Provider->Delete(places);
		if (result.Error != EVcsError::None)
		{
			log::Warning(
				log::Assets, "Files that a deletion had not come to could not go to the Recycle Bin: {}",
				result.Message);
		}
		for (size_t at = 0u; at < gone.size(); ++at)
		{
			if (platform::Stat(places[at].ToPath()).has_value())
			{
				platform::RemoveFile(places[at].ToPath());   // the undo folder has it still
				continue;
			}
			if (gone[at].bTaken)
			{
				Binned.push_back(gone[at].Step);
				continue;
			}
			States[gone[at].Step].bDone = true;
			States[gone[at].Step].bOther = false;
		}
		for (; MadeFolders.size() > madeBefore; MadeFolders.pop_back())
		{
			(void)platform::RemoveEmptyFolder(MadeFolders.back());
		}
	}
	std::ranges::sort(Binned);
}

std::vector<std::filesystem::path> OpWatch_T::FindKeepers () const
{
	std::vector<std::filesystem::path> folders;
	for (const WatchedStep_D& step : Steps)
	{
		if (step.Step->Kind == EAssetOpStep::CopyFile && IsKeptFile(step.Step->Path))
		{
			std::filesystem::path folder = UndoFolder.parent_path() / step.Step->Path.ToPath().parent_path().filename();
			if (folder != UndoFolder && !std::ranges::contains(folders, folder))
			{
				folders.push_back(std::move(folder));
			}
		}
	}
	return folders;
}

/**
 * A step that is done has deleted the file, or replaced it as it was asked to: what it has written is there. Everywhere else the
 * bytes themselves have to be at one of the step's places, or, of a meta, one that says the same. Whether another file there is
 * what somebody has saved since or what a command has put there (`git reset --hard`), nobody can tell, and a folder that stays is
 * no loss.
 */
bool OpWatch_T::IsHandedOn (
	size_t Step,
	const std::filesystem::path& File,
	const hash::SContentHash& Hash,
	const std::vector<bool>& Done,
	std::filesystem::path& OutPlace) const
{
	const WatchedStep_D& step = Steps[Step];
	const bool bMeta = GetMetaSource(step.Step->ToPath.IsEmpty() ? step.Step->Path : step.Step->ToPath).has_value();
	const auto isAt = [&] (const std::filesystem::path& Place)
	{
		const bool bAt = HashFileStable(Place) == Hash || (bMeta && SaysNoMoreThan(File, Place));
		OutPlace = bAt ? Place : std::filesystem::path();
		return bAt;
	};
	const bool bDone = (States[Step].bDone && !States[Step].bOther) || (Step < Done.size() && Done[Step]);
	if (std::ranges::binary_search(PutAway, Step) || std::ranges::contains(Binned, Step))
	{
		return true;
	}
	if (step.Step->Kind == EAssetOpStep::Trash)
	{
		return bDone || isAt(step.From);
	}
	if (isAt(GetTarget(Step)))
	{
		return true;
	}
	if (step.Step->Kind == EAssetOpStep::Move)
	{
		return isAt(step.From);
	}
	// What a copy is made from is where it was, whatever has become of the copy.
	if (step.Step->Kind == EAssetOpStep::CopyFile && !IsKeptFile(step.Step->Path) && isAt(step.From))
	{
		return true;
	}
	const hash::SContentHash written =
		step.Step->Kind == EAssetOpStep::WriteFile ? hash::HashContent(step.Step->Bytes) : step.Step->Hash;
	if (bDone && HashFileStable(GetTarget(Step)) == written)
	{
		return true;
	}
	const size_t moved = FindMoveUnder(Step);
	return moved != kNoStep && (isAt(Steps[moved].From) || std::ranges::binary_search(PutAway, moved));
}

bool OpWatch_T::IsVcsAtWork () const
{
	return std::ranges::any_of(
		Providers, [] (const Seen_D& Seen) { return Seen.Provider->Look().Activity != VcsActivity_E::Quiet; });
}

std::vector<std::pair<std::filesystem::path, std::vector<OnlyCopy_D>>> OpWatch_T::FindOnlyCopies (
	const std::vector<bool>& Done,
	bool bMayGo)
{
	std::unordered_map<hash::SContentHash, std::vector<size_t>, hash::SContentHashHasher> byBytes;
	std::unordered_map<platform::SFileIdentity, size_t, KeptNames_T::IdentityHash_T> byFile;   // of those that are there
	// An undo copies from a folder like these, and what is there is nowhere else by that.
	const auto isPlace = [this] (size_t Step, const std::filesystem::path& Place)
	{
		return !Place.empty() && (&Place != &Steps[Step].From || !IsKeptFile(Steps[Step].Step->Path));
	};
	for (size_t index = 0u; index < Steps.size(); ++index)
	{
		const SAssetOpStep& step = *Steps[index].Step;
		if (step.Kind != EAssetOpStep::WriteFile && step.Hash.IsValid())
		{
			byBytes[step.Hash].push_back(index);
		}
		if ((step.Kind == EAssetOpStep::WriteFile || step.Kind == EAssetOpStep::CopyFile)
			&& step.Prior == EAssetOpPrior::Holds && step.PriorHash != step.Hash)
		{
			byBytes[step.PriorHash].push_back(index);
		}
		for (const std::filesystem::path* const place : { &Steps[index].From, &Steps[index].To })
		{
			if (const std::optional<platform::SFileStat> stat =
				bMayGo && isPlace(index, *place) ? StatFile(*place) : std::optional<platform::SFileStat>();
				stat.has_value() && stat->Identity.IsValid())
			{
				byFile.emplace(stat->Identity, index);
			}
		}
	}

	std::vector<std::filesystem::path> folders { UndoFolder };
	for (std::filesystem::path& keeper : FindKeepers())
	{
		folders.push_back(std::move(keeper));
	}
	const KeptNames_T names(UndoFolder.parent_path());
	std::vector<std::pair<std::filesystem::path, std::vector<OnlyCopy_D>>> found;
	for (const std::filesystem::path& folder : folders)
	{
		std::vector<std::vector<std::filesystem::path>> files;   // one file may have two names there
		std::unordered_map<platform::SFileIdentity, size_t, KeptNames_T::IdentityHash_T> known;
		for (std::filesystem::path& name : bMayGo ? KeptNames_T::FindAll(folder) : names.FindOnlyCopies(folder))
		{
			const std::optional<platform::SFileIdentity> identity = platform::GetFileIdentity(name);
			const auto [file, bNew] =
				identity.has_value() ? known.emplace(*identity, files.size()) : std::pair(known.end(), true);
			(bNew ? files.emplace_back() : files[file->second]).push_back(std::move(name));
		}
		std::vector<OnlyCopy_D>& left = found.emplace_back(folder, std::vector<OnlyCopy_D>()).second;
		std::vector<VcsMissing_D> asked;   // of those in Left that a person would miss, one for each place
		std::vector<size_t> askedFor;      // beside them: which in Left
		for (std::vector<std::filesystem::path>& file : files)
		{
			const std::optional<platform::SFileIdentity> identity =
				bMayGo ? platform::GetFileIdentity(file.front()) : std::nullopt;
			const auto there = identity.has_value() ? byFile.find(*identity) : byFile.end();
			OnlyCopy_D only { file.front(), {}, there != byFile.end() };
			std::vector<size_t> steps;
			if (only.bThere)
			{
				steps.push_back(there->second);
			}
			else
			{
				if (bMayGo && names.HasNameElsewhere(file.front()))
				{
					continue;
				}
				const std::optional<hash::SContentHash> hash = HashFileStable(file.front());
				if (const auto same = hash.has_value() ? byBytes.find(*hash) : byBytes.end(); same != byBytes.end())
				{
					steps = same->second;
				}
				for (size_t name = 0u; name < file.size() && folder == UndoFolder; ++name)
				{
					const FString text = FString::FromPath(file[name].filename());
					const std::optional<uint32> second = text.StartsWith(kSecondPrefix)
						? text.View().RightChop(FStringView(kSecondPrefix).Len()).ToUInt32()
						: std::nullopt;
					if (second.has_value() && *second < Steps.size() && !std::ranges::contains(steps, *second))
					{
						steps.push_back(*second);
					}
				}
				std::filesystem::path place;   // in the tree, of a file that says the same
				bool bHandedOn = false;
				if (const size_t saved = hash.has_value() && steps.empty() && folder == UndoFolder
					? FindStepOfSaved(file.front())
					: kNoStep;
					saved != kNoStep)
				{
					place = HashFileStable(Steps[saved].From) == hash ? Steps[saved].From
						: HashFileStable(Steps[saved].To) == hash ? Steps[saved].To
						: place;
					bHandedOn = !place.empty();
					only.bNewer = !bHandedOn;
					steps.push_back(saved);
				}
				else if (hash.has_value())
				{
					// Of the files in another folder that no step is about nobody has lost anything. One that cannot be read may be any.
					bHandedOn = steps.empty()
						? folder != UndoFolder
						: std::ranges::any_of(
							steps, [&] (size_t Step) { return IsHandedOn(Step, file.front(), *hash, Done, place); });
				}
				const SAssetOpStep* const first = !steps.empty() ? Steps[steps.front()].Step : nullptr;   // which names it below
				only.bCopied = first != nullptr && first->Kind == EAssetOpStep::CopyFile && hash == first->Hash
					&& !IsKeptFile(first->Path);   // else an undo was to bring it back
				// A command may take also another file that says the same.
				only.bThere = bHandedOn && bMayGo && !place.empty();
				if (bHandedOn && !only.bThere)
				{
					continue;
				}
				if (only.bThere)
				{
					only.Places.push_back(std::move(place));
				}
			}
			for (const size_t step : steps)
			{
				for (const std::filesystem::path* const place : { &Steps[step].From, &Steps[step].To })
				{
					if (isPlace(step, *place) && !std::ranges::contains(only.Places, *place))
					{
						only.Places.push_back(*place);
					}
				}
				const SAssetOpStep& one = *Steps[step].Step;
				const bool bNewPlace =
					one.Kind == EAssetOpStep::CopyFile || (one.Kind == EAssetOpStep::Move && IsDone(step));
				only.Path = !only.Path.IsEmpty() ? only.Path : bNewPlace ? one.ToPath : one.Path;
			}
			for (size_t place = 0u; place < only.Places.size() && !only.bThere; ++place)
			{
				asked.push_back({ FString::FromPath(only.Places[place]), FString::FromPath(only.File) });
				askedFor.push_back(left.size());
			}
			left.push_back(std::move(only));
		}
		std::vector<bool> bHeld(left.size(), false);
		for (size_t at = 0u; at < Providers.size() && !asked.empty(); ++at)
		{
			std::vector<bool> held;
			(void)AskPutAway(*Providers[at].Provider, asked, held);   // where it does not say, the folder has them
			for (size_t file = 0u; file < held.size() && !bCutShort; ++file)
			{
				bHeld[askedFor[file]] = bHeld[askedFor[file]] || held[file];
			}
		}
		size_t file = 0u;
		std::erase_if(left, [&] (const OnlyCopy_D&) { return bHeld[file++]; });
	}
	return found;
}

// The file that Step had moved or made, at the place where it wanted it, or where it had gone back to, never over another one:
// where an older state of it has the old place, it gets the new one.
bool OpWatch_T::GiveBack (size_t Step, const std::filesystem::path* Place)
{
	const SAssetOpStep& step = *Steps[Step].Step;
	State_D& state = States[Step];
	const bool bToOldPlace = !state.bReplaced && (state.bBack || WaitsBesideMoved(Step));
	const std::filesystem::path& target = Place != nullptr ? *Place : bToOldPlace ? Steps[Step].From : GetTarget(Step);
	const std::filesystem::path name =
		step.Kind != EAssetOpStep::WriteFile ? FindLastName(Step) : std::filesystem::path();
	platform::MakeFolder(target.parent_path());
	FString error;
	const bool bBack = step.Kind == EAssetOpStep::WriteFile
		? platform::WriteFileNew(target, step.Bytes, &error)
		: platform::LinkOrCopyFile(name, target, &error);
	if (!bBack)
	{
		const FString file =
			unicode::ToDisplayText(step.Kind == EAssetOpStep::WriteFile || bToOldPlace ? step.Path : step.ToPath);
		log::Error(log::Assets, "'{}' is gone, and could not be put back: {}", file, unicode::ToDisplayText(error));
		if (WhyNotBack.IsEmpty())
		{
			WhyNotBack = FString::Format(
				"'{}' is gone, and could not be put back: {}", file,
				unicode::ToDisplayText(error).Replace(unicode::ToDisplayText(FString::FromPath(target)), file));
			if (step.Kind != EAssetOpStep::WriteFile)
			{
				WhyNotBack.AppendFormat(
					". Its content is in Local/Assets/Undo/{}/{}", FString::FromPath(name.parent_path().filename()),
					FString::FromPath(name.filename()));
			}
		}
		return false;
	}
	state.bDone = !bToOldPlace && Place == nullptr;
	state.bBack = state.bBack && bToOldPlace;
	(bToOldPlace ? state.Source : state.Target) = StatFile(target);
	return true;
}
}
