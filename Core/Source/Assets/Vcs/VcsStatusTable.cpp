#include "Assets/Vcs/VcsStatusTable.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <iterator>
#include <span>
#include <utility>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Discovery/BuiltinExcludes.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Registry/RegistryView.h"
#include "Jobs/WorkerPool.h"
#include "Log/Log.h"
#include "Platform/Timestamp.h"


namespace frt::assets
{
namespace
{
// In the order of EVcsState.
constexpr FStringLiteral kVcsStateNames[] = {
	"untracked", "clean", "modified", "added", "deleted", "conflicted", "openedbyother", "locked", "outofdate"
};
static_assert(std::size(kVcsStateNames) == kVcsStateCount);
static_assert(static_cast<uint32>(EVcsState::OutOfDate) + 1u == kVcsStateCount);

#if FRT_WITH_DEV_TOOLS
// How often a provider is asked whether it is still rewriting the tree: it looks at files for that, on the main thread.
constexpr uint32 kRewritingPollMs = 100u;
// A question that a provider refused is put again by itself after two settle times, then four, up to 2^kMaxRetryDoublings: 96 s
// with the usual 1500 ms. The shortest settle time that counts for that keeps a setting of 0 from asking in every frame.
constexpr uint32 kMaxRetryDoublings = 6u;
constexpr uint32 kMinRetryMs = 500u;
#endif
}


FStringLiteral GetVcsStateName (EVcsState State) noexcept
{
	const uint32 index = static_cast<uint32>(State);
	frt_assert(index < kVcsStateCount);
	return kVcsStateNames[index < kVcsStateCount ? index : 0u];
}

std::optional<EVcsState> FindVcsState (FStringView Name) noexcept
{
	for (uint32 i = 0u; i < kVcsStateCount; ++i)
	{
		if (Name.Equals<ESearchCase::IgnoreCaseAscii>(kVcsStateNames[i]))
		{
			return static_cast<EVcsState>(i);
		}
	}
	return std::nullopt;
}

const VcsStatus_D* VcsSnapshot_D::Find (MountId Mount, FStringView MountPath) const
{
	if (!IsKnown(Mount))
	{
		return nullptr;
	}
	const TStringMap<VcsStatus_D>& files = Mounts[Mount]->Files;
	const auto found = files.find(MountPath);
	return found != files.end() ? &found->second : nullptr;
}

const VcsStatus_D* VcsSnapshot_D::FindAsset (MountId Mount, FStringView SourcePath) const
{
	if (!IsKnown(Mount))
	{
		return nullptr;
	}
	const TStringMap<VcsStatus_D>& byMeta = Mounts[Mount]->ByMeta;
	const auto found = byMeta.find(SourcePath);
	return found != byMeta.end() ? &found->second : Find(Mount, SourcePath);
}

std::optional<SDiagnostic> CheckPairTracking (
	const CMountTable& Mounts,
	FStringView Source,
	FStringView Meta,
	const SVcsStatus& SourceStatus,
	const SVcsStatus& MetaStatus,
	TFunctionRef<FString(bool bMeta)> GetAddCommand)
{
	const bool bSource = SourceStatus.State != EVcsState::Untracked;
	const bool bMeta = MetaStatus.State != EVcsState::Untracked;
	if (bSource == bMeta)
	{
		return std::nullopt;
	}
	const FString command = GetAddCommand(bSource);
	const FString hint = command.IsEmpty() ? FString() : FString::Format(" ({})", command);
	SDiagnostic problem;
	problem.Severity = ESeverity::Warning;
	problem.Code = Vcs003;
	problem.Subject = FString(Source);
	problem.Message = bSource
		? FString::Format(
			"generated locally: commit it. '{}' is tracked and its meta is not{}", ToDisplayText(Source), hint)
		: FString::Format("'{}' is not tracked and its meta is: add it{}", ToDisplayText(Source), hint);
	// File names the half that is not tracked, the one to add (the problems panel's fix-it).
	const FStringView untracked = bSource ? Meta : Source;
	FStringView mountName;
	FStringView relative;
	if (SplitMountPath(untracked, mountName, relative))
	{
		if (const SMount* mount = Mounts.Find(mountName); mount != nullptr)
		{
			problem.File = mount->GetSourceFile(relative);
		}
	}
	return problem;
}


#if FRT_WITH_DEV_TOOLS
namespace
{
// A question on its way. The worker writes Answer, Failure, EndedAt and bRan; bFinished is set when its work is gone, run or
// dropped (a module barrier's drain), by the guard that the work holds. bRan: there is an answer or a refusal, and not only
// an end.
struct VcsQuestion_T
{
	const CMountTable* Mounts = nullptr;
	const SMount* Mount = nullptr;
	IVcsProvider* Provider = nullptr;
	std::shared_ptr<const CRegistryView> View;
	std::shared_ptr<const VcsMountStatus_D> Before;
	std::vector<std::shared_ptr<const VcsMountStatus_D>> Retired;   // to be destroyed by the worker

	std::shared_ptr<const VcsMountStatus_D> Answer;   // Before itself when nothing changed; null when the provider could not say
	FString Failure;
	double Milliseconds = 0.0;
	VcsMoment_T EndedAt;
	std::atomic<bool> bRan = false;
	std::atomic<bool> bFinished = false;
	bool bOvertaken = false;   // main thread: something was requested since it was put
};


struct VcsQuestionGuard_T
{
	explicit VcsQuestionGuard_T (std::shared_ptr<VcsQuestion_T> InQuestion)
		: Question(std::move(InQuestion))
	{}

	VcsQuestionGuard_T (VcsQuestionGuard_T&& Other) noexcept = default;
	VcsQuestionGuard_T& operator= (VcsQuestionGuard_T&&) = delete;

	~VcsQuestionGuard_T ()
	{
		if (Question != nullptr)
		{
			Question->bFinished.store(true, std::memory_order_release);
		}
	}

	std::shared_ptr<VcsQuestion_T> Question;
};


// What one question asks about, by mount path and as the provider takes it.
class VcsFileList_T
{
public:
	VcsFileList_T (const CMountTable& InMounts, const SMount& InMount)
		: Mounts(InMounts)
		, Mount(InMount)
	{}

	void Add (FString MountPath)
	{
		if (std::optional<std::filesystem::path> file = Mounts.FromMountPath(MountPath))
		{
			Paths.push_back(std::move(MountPath));
			Files.push_back(FString::FromPath(*file));
		}
	}

	[[nodiscard]] bool IsInMount (FStringView MountPath) const
	{
		FStringView mountName;
		FStringView relative;
		return SplitMountPath(MountPath, mountName, relative) && Mounts.Find(mountName) == &Mount;
	}

	const CMountTable& Mounts;
	const SMount& Mount;
	std::vector<FString> Paths;
	std::vector<FString> Files;
};


// The sources that have a meta of their own, as validation pairs them (CValidation::Run).
[[nodiscard]] bool HasPair (const SFileData& File) noexcept
{
	return File.Class != EFileClass::Meta && GetsMeta(File.Class)
		&& (File.MetaState == EMetaState::Paired || File.MetaState == EMetaState::Broken);
}

// How much a half's state says about the asset: what somebody else does or a merge left behind before what the person did
// himself, and that before what he lacks. A meta that is not tracked is VCS003's to say.
[[nodiscard]] uint32 GetWeight (EVcsState State, bool bMeta) noexcept
{
	switch (State)
	{
		case EVcsState::Conflicted: return 5u;
		case EVcsState::LockedByOther: return 4u;
		case EVcsState::OpenedByOther: return 3u;
		case EVcsState::Modified:
		case EVcsState::Added:
		case EVcsState::Deleted: return 2u;
		case EVcsState::Untracked: return bMeta ? 0u : 2u;
		case EVcsState::OutOfDate: return 1u;
		case EVcsState::Clean: return 0u;
	}
	return 0u;
}

void Answer (VcsQuestion_T& Question)
{
	Question.Retired.clear();
	const CRegistryView& view = *Question.View;
	const SMount& mount = *Question.Mount;
	VcsFileList_T list(*Question.Mounts, mount);
	std::vector<std::pair<FString, FString>> pairs;
	view.ForEachFile([&] (uint32 Row)
	{
		SFileData file;
		if (!view.GetFile(Row, file) || file.Mount != mount.Id)
		{
			return;
		}
		list.Add(FString(file.MountPath));
		if (HasPair(file))
		{
			SFileData meta;
			const std::optional<uint32> row = view.FindMetaOfSource(file.MountPath);
			pairs.emplace_back(
				file.MountPath,
				row.has_value() && view.GetFile(*row, meta) ? FString(meta.MountPath) : GetMetaPath(file.MountPath));
		}
	});
	view.ForEachRuleFile([&] (uint32 Row)
	{
		SRuleFileData rules;
		if (view.GetRuleFile(Row, rules) && rules.Mount == mount.Id && !rules.FolderMountPath.IsEmpty())
		{
			list.Add(FString::Format("{}/{}", rules.FolderMountPath, RuleFileName));
		}
	});
	const size_t there = list.Paths.size();
	view.ForEachTombstone([&] (const STombstoneView& Tombstone)
	{
		if (!list.IsInMount(Tombstone.LastPath))
		{
			return;
		}
		for (const FString& path : { FString(Tombstone.LastPath), GetMetaPath(Tombstone.LastPath) })
		{
			if (!view.FindFile(path).has_value())
			{
				list.Add(path);
			}
		}
	});

	std::vector<SVcsStatus> status;
	const SVcsResult result = Question.Provider->StatusOf(list.Files, status);
	if (result.Error != EVcsError::None || status.size() != list.Files.size())
	{
		Question.Failure = result.Message.IsEmpty() ? FString("no answer") : result.Message;
		return;
	}
	VcsMountStatus_D answer;
	for (size_t i = 0u; i < list.Paths.size(); ++i)
	{
		// Version control never had, or has let go of, most of what is gone: nothing is left to say about it.
		if (i < there || (status[i].State != EVcsState::Untracked && status[i].State != EVcsState::Clean))
		{
			answer.Files.insert_or_assign(
				std::move(list.Paths[i]), VcsStatus_D { status[i].State, std::move(status[i].Owner) });
		}
	}
	for (const auto& [source, meta] : pairs)
	{
		const auto sourceStatus = answer.Files.find(source);
		const auto metaStatus = answer.Files.find(meta);
		if (sourceStatus == answer.Files.end() || metaStatus == answer.Files.end())
		{
			continue;
		}
		if (const uint32 weight = GetWeight(metaStatus->second.State, true);
			weight > GetWeight(sourceStatus->second.State, false))
		{
			// A meta that was added or deleted changes the asset, which is there and was before.
			VcsStatus_D byMeta = metaStatus->second;
			byMeta.State = weight == GetWeight(EVcsState::Modified, true) ? EVcsState::Modified : byMeta.State;
			answer.ByMeta.insert_or_assign(source, std::move(byMeta));
		}
		const auto addCommand = [&] (bool bMeta)
		{
			const std::optional<std::filesystem::path> file = Question.Mounts->FromMountPath(bMeta ? meta : source);
			return file.has_value() ? Question.Provider->GetAddCommand(FString::FromPath(*file)) : FString();
		};
		if (std::optional<SDiagnostic> problem = CheckPairTracking(
			*Question.Mounts, source, meta, SVcsStatus { sourceStatus->second.State, {} },
			SVcsStatus { metaStatus->second.State, {} }, addCommand))
		{
			answer.PairProblems.push_back(std::move(*problem));
		}
	}
	const bool bSame = Question.Before != nullptr && Question.Before->Files == answer.Files
		&& Question.Before->ByMeta == answer.ByMeta && Question.Before->PairProblems == answer.PairProblems;
	Question.Answer = bSame ? Question.Before : std::make_shared<const VcsMountStatus_D>(std::move(answer));
}
}


struct VcsStatusTable_T::Impl_T
{
	struct MountState_T
	{
		IVcsProvider* Provider = nullptr;   // null: none, or not found yet
		std::shared_ptr<VcsQuestion_T> Question;
		bool bWanted = false;           // what is known may be old
		bool bWantedOnceIdle = false;   // asked while the registry was still busy with what changed
		bool bDropped = false;          // the last answer was
		std::optional<uint64> WantedSinceMs;
		std::optional<uint64> AskedAtMs;
		std::optional<uint64> RewritingAtMs;   // when the provider was last seen rewriting the tree
		std::optional<uint64> RefusedAtMs;     // when it last refused, until a request
		uint32 Refusals = 0u;                  // in a row
		double Milliseconds = 0.0;
		FString Failure;   // the last one, said once
	};


	// None says of every file that it is untracked, which is no status.
	[[nodiscard]] IVcsProvider* FindProvider (MountId Mount) const
	{
		const CAssetRepairs* repairs = Registry.GetRepairs();
		IVcsProvider* const provider = repairs != nullptr ? repairs->GetProvider(Mount) : nullptr;
		return provider != nullptr && provider->GetName() != "None" ? provider : nullptr;
	}

	// WaitMs have passed since; a clock that was set back counts as passed.
	[[nodiscard]] static bool HasPassed (const std::optional<uint64>& SinceMs, uint64 NowMs, uint64 WaitMs) noexcept
	{
		return !SinceMs.has_value() || NowMs < *SinceMs || NowMs - *SinceMs >= WaitMs;
	}

	// How long a refused question waits when nobody requests it.
	[[nodiscard]] uint64 GetRetryMs (const MountState_T& State) const noexcept
	{
		return uint64 { (std::max)(SettleMs, kMinRetryMs) } << (std::min)(State.Refusals, kMaxRetryDoublings);
	}

	// A checkout or a step of a rebase is under way. Not IsBusy: an open merge is that for hours, and writes nothing.
	// nullopt: it is not known yet, and asked again with the next pump.
	[[nodiscard]] static std::optional<bool> IsRewritingTree (
		MountState_T& State,
		uint64 NowMs,
		VcsMoment_T NotBefore = {})
	{
		if (!HasPassed(State.RewritingAtMs, NowMs, kRewritingPollMs))
		{
			return true;
		}
		State.RewritingAtMs.reset();
		const std::optional<bool> rewriting = State.Provider->PeekRewritingTree(NotBefore);
		if (rewriting.value_or(false))
		{
			State.RewritingAtMs = NowMs;
		}
		return rewriting;
	}

	// Another provider knows nothing yet: what the one before said goes, and so does the answer it still owes (Take).
	void SetProvider (MountId Mount, IVcsProvider* Provider)
	{
		MountState_T& state = States[Mount];
		if (Provider == state.Provider)
		{
			return;
		}
		state.Provider = Provider;
		state.bWanted = Provider != nullptr;
		state.bWantedOnceIdle = false;
		state.bDropped = false;
		state.WantedSinceMs.reset();
		state.AskedAtMs.reset();
		state.RewritingAtMs.reset();
		state.RefusedAtMs.reset();
		state.Refusals = 0u;
		state.Failure.Clear();
		if (Snapshot->Mounts[Mount] != nullptr)
		{
			Set(Mount, nullptr);
		}
	}

	void Ask (const SMount& Mount, MountState_T& State, uint64 NowMs, bool bIdle)
	{
		State.Question = std::make_shared<VcsQuestion_T>();
		VcsQuestion_T& question = *State.Question;
		question.Mounts = &Registry.GetMounts();
		question.Mount = &Mount;
		question.Provider = State.Provider;
		question.View = Registry.Acquire();
		question.Before = Snapshot->Mounts[Mount.Id];
		question.Retired = std::move(Retired);
		Retired.clear();
		State.bWanted = false;
		State.bWantedOnceIdle = !bIdle;
		State.WantedSinceMs.reset();
		State.AskedAtMs = NowMs;
		State.RefusedAtMs.reset();
		Pool.Submit(jobs::EWorkPriority::Normal, CancelGroup, [guard = VcsQuestionGuard_T(State.Question)] ()
		{
			VcsQuestion_T& question = *guard.Question;
			const uint64 start = platform::ReadTimestamp();
			Answer(question);
			question.Milliseconds = platform::TimestampToMilliseconds(platform::ReadTimestamp() - start);
			question.EndedAt = VcsMoment_T::clock::now();
			// A drain that began meanwhile spoils no answer; what failed then may have been ended by it.
			question.bRan.store(
				question.Answer != nullptr || !jobs::CWorkerPool::IsCancelled(), std::memory_order_release);
		});
	}

	void Take (const SMount& Mount, MountState_T& State, uint64 NowMs)
	{
		if (State.Question == nullptr || !State.Question->bFinished.load(std::memory_order_acquire))
		{
			return;
		}
		const std::shared_ptr<VcsQuestion_T> question = State.Question;
		if (!question->bRan.load(std::memory_order_acquire) || question->Provider != State.Provider)
		{
			State.Question.reset();
			State.bWanted = State.Provider != nullptr;   // dropped by a drain, or another provider's
			return;
		}
		// It may be of a tree half written, and nobody says so when no file here changed. None is asked until that is over,
		// and none is taken until it is known. What was seen before the question ended was seen for the question itself (Pump).
		const std::optional<bool> rewriting = IsRewritingTree(State, NowMs, question->EndedAt);
		if (!rewriting.has_value())
		{
			return;
		}
		const bool bRewriting = *rewriting;
		State.Question.reset();
		State.Milliseconds = question->Milliseconds;
		State.bWanted = State.bWanted || bRewriting;
		if (bRewriting || (question->bOvertaken && !State.bDropped))
		{
			State.bDropped = true;
			Retired.push_back(std::move(question->Answer));
			return;
		}
		State.bDropped = false;
		if (question->Answer == nullptr)
		{
			if (State.Failure != question->Failure)
			{
				log::Warning(
					log::Assets, "Version control does not say the status of the files of {}: {}",
					Mount.GetRootMountPath(), question->Failure);
				State.Failure = question->Failure;
			}
			// What was known is still the best there is. It may be a passing one, and nobody requests anything when it is over.
			++State.Refusals;
			State.RefusedAtMs = NowMs;
			State.bWanted = true;
			return;
		}
		State.Refusals = 0u;
		State.Failure.Clear();
		if (question->Answer != Snapshot->Mounts[Mount.Id])
		{
			Set(Mount.Id, std::move(question->Answer));
		}
	}

	void Set (MountId Mount, std::shared_ptr<const VcsMountStatus_D> Status)
	{
		VcsSnapshot_D next = *Snapshot;
		Retired.push_back(std::exchange(next.Mounts[Mount], std::move(Status)));
		std::vector<SDiagnostic> problems;
		for (const std::shared_ptr<const VcsMountStatus_D>& known : next.Mounts)
		{
			if (known != nullptr)
			{
				problems.insert(problems.end(), known->PairProblems.begin(), known->PairProblems.end());
			}
		}
		if (problems != *PairProblems)
		{
			PairProblems = std::make_shared<const std::vector<SDiagnostic>>(std::move(problems));
		}
		Snapshot = std::make_shared<const VcsSnapshot_D>(std::move(next));
		++Revision;
	}

	void CheckOwner () const { frt_assert(bQuiesced || Pool.IsOwnerThread()); }

	CAssetRegistry& Registry;
	jobs::CWorkerPool& Pool;
	uint32 SettleMs = 0u;
	uint64 CancelGroup = 0u;
	std::vector<MountState_T> States;                               // by MountId
	std::vector<std::shared_ptr<const VcsMountStatus_D>> Retired;   // thousands of paths each, so the next question's worker destroys them
	std::shared_ptr<const VcsSnapshot_D> Snapshot;
	std::shared_ptr<const std::vector<SDiagnostic>> PairProblems = std::make_shared<const std::vector<SDiagnostic>>();
	uint64 Revision = 0u;
	bool bQuiesced = false;   // from then on neither Registry nor Pool is touched
};


VcsStatusTable_T::VcsStatusTable_T (CAssetRegistry& InRegistry, jobs::CWorkerPool& InPool, uint32 InSettleMs)
	: Impl(new Impl_T { InRegistry, InPool, InSettleMs, InPool.CreateCancelGroup() })
{
	frt_assert(InPool.IsOwnerThread());
	const size_t mounts = InRegistry.GetMounts().GetMounts().size();
	Impl->States.resize(mounts);
	VcsSnapshot_D nothing;
	nothing.Mounts.resize(mounts);
	Impl->Snapshot = std::make_shared<const VcsSnapshot_D>(std::move(nothing));
	if (CAssetRepairs* const repairs = InRegistry.GetRepairs())
	{
		repairs->SetStatusTable([this] { Request(); });
	}
}

VcsStatusTable_T::~VcsStatusTable_T ()
{
	Quiesce();
}

void VcsStatusTable_T::Request ()
{
	Impl->CheckOwner();
	for (Impl_T::MountState_T& state : Impl->States)
	{
		state.bWanted = state.Provider != nullptr;
		state.RefusedAtMs.reset();
		if (state.Question != nullptr)
		{
			state.Question->bOvertaken = true;
		}
	}
}

void VcsStatusTable_T::Pump (uint64 NowMs)
{
	Impl_T& s = *Impl;
	s.CheckOwner();
	if (s.bQuiesced || s.Registry.IsQuiesced())
	{
		return;
	}
	const std::span<const SMount> mounts = s.Registry.GetMounts().GetMounts();
	for (const SMount& mount : mounts)
	{
		s.SetProvider(mount.Id, s.FindProvider(mount.Id));
		s.Take(mount, s.States[mount.Id], NowMs);
	}
	if (!s.Registry.IsInitialScanComplete())
	{
		return;   // most files are not in the view yet
	}
	for (const SMount& mount : mounts)
	{
		Impl_T::MountState_T& state = s.States[mount.Id];
		if (state.Provider == nullptr || state.Question != nullptr || !(state.bWanted || state.bWantedOnceIdle))
		{
			continue;
		}
		if (state.bWanted && !state.WantedSinceMs.has_value())
		{
			state.WantedSinceMs = NowMs;
		}
		const bool bIdle = s.Registry.IsIdle();
		if (s.HasPassed(state.AskedAtMs, NowMs, s.SettleMs)
			&& s.HasPassed(state.RefusedAtMs, NowMs, s.GetRetryMs(state))
			&& (bIdle || (state.bWanted && s.HasPassed(state.WantedSinceMs, NowMs, s.SettleMs)))
			&& !s.IsRewritingTree(state, NowMs).value_or(true))
		{
			s.Ask(mount, state, NowMs, bIdle);
		}
	}
}

void VcsStatusTable_T::Quiesce ()
{
	Impl_T& s = *Impl;
	if (s.bQuiesced)
	{
		return;
	}
	s.CheckOwner();
	s.bQuiesced = true;
	if (CAssetRepairs* const repairs = s.Registry.GetRepairs())
	{
		repairs->SetStatusTable({});
	}
	(void)s.Pool.Cancel(s.CancelGroup);
	// What no worker has begun is dropped already (its guard says finished); a question that a provider is at is waited for.
	(void)s.Pool.PumpUntil([&s]
	{
		return std::all_of(s.States.begin(), s.States.end(), [] (const Impl_T::MountState_T& State)
		{
			return State.Question == nullptr || State.Question->bFinished.load(std::memory_order_acquire);
		});
	});
	for (Impl_T::MountState_T& state : s.States)
	{
		state.Question.reset();
	}
}

uint64 VcsStatusTable_T::GetRevision () const
{
	Impl->CheckOwner();
	return Impl->Revision;
}

std::optional<VcsStatus_D> VcsStatusTable_T::Find (FStringView MountPath) const
{
	Impl->CheckOwner();
	for (const std::shared_ptr<const VcsMountStatus_D>& known : Impl->Snapshot->Mounts)
	{
		if (known != nullptr)
		{
			if (const auto found = known->Files.find(MountPath); found != known->Files.end())
			{
				return found->second;
			}
		}
	}
	return std::nullopt;
}

std::optional<VcsStatus_D> VcsStatusTable_T::FindAsset (FStringView SourcePath) const
{
	Impl->CheckOwner();
	const VcsSnapshot_D& known = *Impl->Snapshot;
	for (size_t mount = 0u; mount < known.Mounts.size(); ++mount)
	{
		if (const VcsStatus_D* status = known.FindAsset(static_cast<MountId>(mount), SourcePath))
		{
			return *status;
		}
	}
	return std::nullopt;
}

void VcsStatusTable_T::ForEach (TFunctionRef<void(FStringView MountPath, const VcsStatus_D& Status)> Visit) const
{
	Impl->CheckOwner();
	for (const std::shared_ptr<const VcsMountStatus_D>& known : Impl->Snapshot->Mounts)
	{
		if (known != nullptr)
		{
			for (const auto& [path, status] : known->Files)
			{
				Visit(path, status);
			}
		}
	}
}

std::shared_ptr<const VcsSnapshot_D> VcsStatusTable_T::GetSnapshot () const
{
	Impl->CheckOwner();
	return Impl->Snapshot;
}

std::shared_ptr<const std::vector<SDiagnostic>> VcsStatusTable_T::GetPairProblems () const
{
	Impl->CheckOwner();
	return Impl->PairProblems;
}

double VcsStatusTable_T::GetMilliseconds () const
{
	Impl->CheckOwner();
	double most = 0.0;
	for (const Impl_T::MountState_T& state : Impl->States)
	{
		most = std::max(most, state.Milliseconds);
	}
	return most;
}
#endif
}
