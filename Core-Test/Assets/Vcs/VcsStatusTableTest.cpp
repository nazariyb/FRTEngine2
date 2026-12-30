// The table of version control states beside the registry (design §12.9): over a scratch project with non-ASCII paths it asks
// each mount's provider about every file at once, metas, rule files and lately deleted files included, on a worker, at most once
// per settle time; no frame ever waits for a provider, an answer that a newer request has overtaken is dropped (one, not every
// one, so that steady saving does not keep the letters out), and a refusal leaves what was known. From the same answer come
// the pairs of which version control has one half (VCS003), as validate finds them when it asks itself. With real git, in
// repositories that the test makes in its own folder: every state git has, a project whose engine is a submodule, and no
// index.lock from any question. Dev builds only.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <vector>

#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Vcs/GitTestUtils.h"
#include "Assets/Vcs/RecordingVcsProvider.h"
#include "Log/LogCapture.h"
#include "TestCommon.h"
#include "TestProcess.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/MetaTypes.h"
#include "Assets/Meta/ProblemList.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Vcs/GitVcsProvider.h"
#include "Assets/Vcs/NoneVcsProvider.h"
#include "Assets/Vcs/VcsProviderSet.h"
#include "Assets/Vcs/VcsStatusTable.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"

using namespace frt;
using namespace frt::assets;


#if FRT_WITH_DEV_TOOLS
namespace
{
constexpr uint32 kSettleMs = 1000u;


// The recording provider, whose StatusOf can be made to take its time: it stands until the test lets it go, or for ten seconds,
// so that a frame that waits for it fails the test and does not hang it.
class SlowProvider_T final : public IVcsProvider
{
public:
	virtual bool Detect (const FString& Root) override { return Inner.Detect(Root); }
	virtual bool IsBusy () const override { return Inner.IsBusy(); }

	virtual bool IsRewritingTree () const override
	{
		++Looks;
		return Inner.IsRewritingTree();
	}

	[[nodiscard]] virtual std::optional<bool> PeekRewritingTree (VcsMoment_T NotBefore = {}) const override
	{
		++Looks;
		return Locks != nullptr ? Locks->PeekRewritingTree(NotBefore) : Inner.PeekRewritingTree();
	}

	virtual SVcsResult CheckOut (std::span<const FString> Files) override { return Inner.CheckOut(Files); }
	virtual SVcsResult Add (std::span<const FString> Files) override { return Inner.Add(Files); }
	virtual SVcsResult Move (std::span<const SVcsMove> Moves) override { return Inner.Move(Moves); }
	virtual SVcsResult Delete (std::span<const FString> Files) override { return Inner.Delete(Files); }

	virtual SVcsResult GetCommittedFacts (std::span<const FString> Files, std::vector<bool>& Out) override
	{
		return Inner.GetCommittedFacts(Files, Out);
	}

	virtual SVcsResult StatusOf (std::span<const FString> Files, std::vector<SVcsStatus>& Out) override
	{
		SVcsResult result = Inner.StatusOf(Files, Out);
		if (std::this_thread::get_id() == Main)
		{
			++OnMain;
		}
		std::unique_lock lock(Mutex);
		++Begun;
		if (bShort && !Out.empty())
		{
			Out.pop_back();
		}
		if (!Changed.wait_for(lock, std::chrono::seconds(10), [this] { return !bHeld; }))
		{
			bTimedOut = true;
		}
		return result;
	}

	virtual SVcsResult GetStaged (std::vector<FString>& Out) override { return Inner.GetStaged(Out); }
	[[nodiscard]] virtual FStringView GetName () const override { return "Slow"; }
	[[nodiscard]] virtual FString GetAddCommand (const FString& File) const override { return "slow add " + File; }

	void Hold (bool bInHeld)
	{
		{
			const std::lock_guard lock(Mutex);
			bHeld = bInHeld;
		}
		Changed.notify_all();
	}

	// How many questions have come.
	[[nodiscard]] uint32 GetBegun () const
	{
		const std::lock_guard lock(Mutex);
		return Begun;
	}

	[[nodiscard]] std::vector<FString> GetLastFiles () const
	{
		const std::vector<test::CRecordingVcsProvider::SCall> calls = Inner.GetCalls();
		return !calls.empty() ? calls.back().Files : std::vector<FString>();
	}

	test::CRecordingVcsProvider Inner;
	const IVcsProvider* Locks = nullptr;   // says in place of Inner whether the tree is being rewritten
	std::thread::id Main = std::this_thread::get_id();
	std::atomic<uint32> OnMain = 0u;
	mutable std::atomic<uint32> Looks = 0u;   // how often it was asked whether the tree is being rewritten
	std::atomic<bool> bTimedOut = false;
	std::atomic<bool> bShort = false;   // answers for one file less

private:
	mutable std::mutex Mutex;
	std::condition_variable Changed;
	bool bHeld = false;
	uint32 Begun = 0u;
};


class VcsStatusTableTest_T : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		Tree = std::make_unique<test::rules::CRulesTree>("Стани файлів");
		Tree->WriteEngineRules("FormatVersion: 1\nScan:\n  Raw: [ \"/Engine/**/*.bin\" ]\n");
		Tree->WriteProjectRules("FormatVersion: 1\nScan:\n  Raw: [ \"/Project/**/*.bin\" ]\n");
		Pool = std::make_unique<jobs::CWorkerPool>(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	}

	virtual void TearDown () override
	{
		Project.Hold(false);
		Table.reset();
		if (Registry != nullptr)
		{
			Registry->ShutDown();
			Registry.reset();
		}
		Watcher.reset();
		Pool.reset();
		Tree.reset();
	}

	void WriteAsset (FStringView Relative, FStringView Text = "x") const
	{
		SAssetMeta meta;
		meta.Guid = MakeProvisionalGuid(FString::Format("states {}", Relative));
		FString text;
		ASSERT_TRUE(EmitMeta(meta, text));
		Tree->WriteProjectContent(Relative, Text);
		Tree->WriteProjectContent(GetMetaPath(Relative), text);
	}

	void Remove (FStringView Relative) const
	{
		std::error_code ec;
		ASSERT_TRUE(std::filesystem::remove(Tree->Tree.ProjectContent() / Relative.ToPath(), ec)) << ec.message();
	}


	struct Options_D
	{
		std::vector<std::pair<MountId, IVcsProvider*>> Providers;
		bool bWatched = false;
		bool bPending = false;   // the providers come later (CAssetRepairs::SetProvider)
	};


	void Start (Options_D Options) { Start(std::make_shared<const CMountTable>(Tree->Resolve()), std::move(Options)); }

	void Start (std::shared_ptr<const CMountTable> Mounts, Options_D Options)
	{
		Lifecycle.Providers = std::move(Options.Providers);
		Lifecycle.ProjectSalt = "vcs status table test";
		Lifecycle.bProvidersPending = Options.bPending;
		SAssetRegistryDesc desc;
		desc.Mounts = std::move(Mounts);
		desc.Pool = Pool.get();
		desc.bLoadSnapshots = false;
		desc.bSnapshotAtShutDown = false;
		desc.Lifecycle = &Lifecycle;
		if (Options.bWatched)
		{
			SFileWatcherSettings settings;
			settings.SettleMs = 50u;
			Watcher = std::make_unique<CFileWatcherService>(settings);
			for (const SMount& mount : desc.Mounts->GetMounts())
			{
				Watcher->AddMount(mount.ContentDir);
			}
			desc.Watcher = Watcher.get();
		}
		Registry = std::make_unique<CAssetRegistry>(std::move(desc));
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
		ASSERT_TRUE(FramesUntil([this] { return Registry->IsIdle(); }));
		Table = std::make_unique<VcsStatusTable_T>(*Registry, *Pool, kSettleMs);
	}

	void Frame () const
	{
		if (Watcher != nullptr)
		{
			Watcher->Pump();
		}
		Pool->PumpCompletions();
		Registry->Pump();
		if (Table != nullptr)
		{
			Table->Pump(NowMs);
		}
	}

	template <typename TDone>
	[[nodiscard]] bool FramesUntil (TDone&& Done) const
	{
		return test::WaitUntil([&]
		{
			Frame();
			return Done();
		}, std::chrono::seconds(60));
	}

	// The next answer that changes something.
	[[nodiscard]] bool Answered () const
	{
		const uint64 revision = Table->GetRevision();
		return FramesUntil([&] { return Table->GetRevision() != revision; });
	}

	// Frames for a while in which nothing may happen.
	void Idle () const
	{
		for (uint32 i = 0u; i < 20u; ++i)
		{
			Frame();
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
	}

	// Until the questions under way are over and the table has taken what came.
	void WaitForAnswers () const
	{
		ASSERT_TRUE(FramesUntil([this] { return Pool->IsIdle(); }));
		Idle();
	}

	[[nodiscard]] FString Disk (FStringView MountPath) const
	{
		const std::optional<std::filesystem::path> file = Registry->GetMounts().FromMountPath(MountPath);
		return file.has_value() ? FString::FromPath(*file) : FString();
	}

	void Set (FStringView MountPath, EVcsState State, FStringView Owner = {})
	{
		Project.Inner.SetStatus(Disk(MountPath), SVcsStatus { State, FString(Owner) });
	}

	[[nodiscard]] FString StateOf (FStringView MountPath) const
	{
		const std::optional<VcsStatus_D> status = Table->Find(MountPath);
		return status.has_value() ? FString(GetVcsStateName(status->State)) : FString("-");
	}

	[[nodiscard]] FString AssetStateOf (FStringView SourcePath) const
	{
		const std::optional<VcsStatus_D> status = Table->FindAsset(SourcePath);
		return status.has_value() ? FString(GetVcsStateName(status->State)) : FString("-");
	}

	std::unique_ptr<test::rules::CRulesTree> Tree;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	std::unique_ptr<CFileWatcherService> Watcher;
	SlowProvider_T Project;
	SlowProvider_T Other;
	CNoneVcsProvider None;
	SLifecycleDesc Lifecycle;
	std::unique_ptr<CAssetRegistry> Registry;
	std::unique_ptr<VcsStatusTable_T> Table;
	uint64 NowMs = 50000u;
};


constexpr FStringLiteral kRock = "/Project/Дані/Камінь.bin";
constexpr FStringLiteral kSand = "/Project/Дані/Пісок.bin";
}


// ---------------- What is asked and told ----------------

TEST_F(VcsStatusTableTest_T, EachStateIsToldOfItsFileAlone)
{
	const struct
	{
		FStringView Name;
		EVcsState State;
	} files[] = {
		{ "Дані/0.bin", EVcsState::Untracked },
		{ "Дані/1.bin", EVcsState::Clean },
		{ "Дані/2.bin", EVcsState::Modified },
		{ "Дані/3.bin", EVcsState::Added },
		{ "Дані/4.bin", EVcsState::Deleted },
		{ "Дані/5.bin", EVcsState::Conflicted },
		{ "Дані/6.bin", EVcsState::OpenedByOther },
		{ "Дані/7.bin", EVcsState::LockedByOther },
		{ "Дані/8.bin", EVcsState::OutOfDate },
	};
	ASSERT_EQ(std::size(files), kVcsStateCount);
	for (const auto& file : files)
	{
		WriteAsset(file.Name);
	}
	Tree->WriteProjectContent("Дані/Assets.yml", "FormatVersion: 1\n");
	Tree->WriteEngineContent("Шрифт.bin");
	Start({ .Providers = { { ProjectMountId, &Project } } });
	for (const auto& file : files)
	{
		const FString path = FString::Format("/Project/{}", file.Name);
		Set(path, file.State, file.State == EVcsState::LockedByOther ? "olena" : "");
		Set(GetMetaPath(path), EVcsState::Clean);
	}
	Set("/Project/Дані/Assets.yml", EVcsState::Modified);

	EXPECT_EQ(Table->GetRevision(), 0u);
	EXPECT_EQ(StateOf("/Project/Дані/2.bin"), "-") << "nothing is known before the first answer";
	ASSERT_NE(Table->GetSnapshot(), nullptr);
	EXPECT_FALSE(Table->GetSnapshot()->IsKnown(ProjectMountId));
	ASSERT_TRUE(Answered()) << "the first question needs no request";
	EXPECT_EQ(Table->GetRevision(), 1u);
	for (const auto& file : files)
	{
		const FString path = FString::Format("/Project/{}", file.Name);
		EXPECT_EQ(StateOf(path), GetVcsStateName(file.State)) << path.CStr();
		EXPECT_EQ(StateOf(GetMetaPath(path)), "clean") << "a meta has a state of its own";
	}
	EXPECT_EQ(Table->Find("/Project/Дані/7.bin")->Owner, "olena");
	EXPECT_EQ(StateOf("/Project/Дані/Assets.yml"), "modified") << "a folder's rule file";
	EXPECT_EQ(StateOf("/Project/Дані/Нема.bin"), "-");
	EXPECT_EQ(StateOf("/Engine/Шрифт.bin"), "-") << "a mount without a provider";
	EXPECT_EQ(Project.GetBegun(), 1u) << "all files in one question";

	uint32 visited = 0u;
	Table->ForEach([&] (FStringView MountPath, const VcsStatus_D& Status)
	{
		++visited;
		EXPECT_EQ(Table->Find(MountPath), std::optional(Status));
	});
	EXPECT_EQ(visited, 2u * kVcsStateCount + 1u);
	for (const FString& file : Project.GetLastFiles())
	{
		EXPECT_FALSE(file.Contains("Config")) << file.CStr() << ": it has no mount path to be shown at";
	}

	// The snapshot is what a query reads, on any thread.
	const std::shared_ptr<const VcsSnapshot_D> snapshot = Table->GetSnapshot();
	EXPECT_TRUE(snapshot->IsKnown(ProjectMountId));
	EXPECT_FALSE(snapshot->IsKnown(EngineMountId));
	const std::optional<SAssetQuery> query = SAssetQuery::Parse("vcs:locked");
	SCompiledQuery compiled;
	ASSERT_TRUE(query.has_value() && CompileQuery(Registry->Live(), *query, snapshot, compiled));
	std::vector<SRecordId> records;
	EXPECT_EQ(Registry->Live().Run(compiled, records), 1u);
	EXPECT_EQ(Table->GetSnapshot(), snapshot) << "the same one until something changes";
	EXPECT_GT(Table->GetMilliseconds(), 0.0);
}

// Seen failing without the tombstones' paths: nothing would ever be deleted, since the view has no row of what is gone.
// An import setting or a label changes the meta alone, and that is a change of the asset.
TEST_F(VcsStatusTableTest_T, AnAssetHasTheStateOfItsSourceAndItsMetaTogether)
{
	const struct
	{
		EVcsState Source;
		EVcsState Meta;
		EVcsState Asset;
	} pairs[] = {
		{ EVcsState::Clean, EVcsState::Clean, EVcsState::Clean },
		{ EVcsState::Clean, EVcsState::Modified, EVcsState::Modified },
		{ EVcsState::Clean, EVcsState::Added, EVcsState::Modified },
		{ EVcsState::Clean, EVcsState::Conflicted, EVcsState::Conflicted },
		{ EVcsState::Clean, EVcsState::LockedByOther, EVcsState::LockedByOther },
		{ EVcsState::Clean, EVcsState::OutOfDate, EVcsState::OutOfDate },
		{ EVcsState::Clean, EVcsState::Untracked, EVcsState::Clean },   // VCS003 says it
		{ EVcsState::Modified, EVcsState::Clean, EVcsState::Modified },
		{ EVcsState::Modified, EVcsState::Conflicted, EVcsState::Conflicted },
		{ EVcsState::Modified, EVcsState::OpenedByOther, EVcsState::OpenedByOther },
		{ EVcsState::Modified, EVcsState::OutOfDate, EVcsState::Modified },
		{ EVcsState::Added, EVcsState::Modified, EVcsState::Added },
		{ EVcsState::Untracked, EVcsState::Untracked, EVcsState::Untracked },
		{ EVcsState::Untracked, EVcsState::Modified, EVcsState::Untracked },
		{ EVcsState::OutOfDate, EVcsState::Modified, EVcsState::Modified },
		{ EVcsState::Conflicted, EVcsState::LockedByOther, EVcsState::Conflicted },
		{ EVcsState::OpenedByOther, EVcsState::LockedByOther, EVcsState::LockedByOther },
	};
	for (size_t i = 0u; i < std::size(pairs); ++i)
	{
		WriteAsset(FString::Format("Дані/{}.bin", i));
	}
	Start({ .Providers = { { ProjectMountId, &Project } } });
	for (size_t i = 0u; i < std::size(pairs); ++i)
	{
		Set(FString::Format("/Project/Дані/{}.bin", i), pairs[i].Source, "source");
		Set(FString::Format("/Project/Дані/{}.bin.meta", i), pairs[i].Meta, "meta");
	}
	EXPECT_EQ(AssetStateOf("/Project/Дані/0.bin"), "-") << "no answer yet";
	ASSERT_TRUE(Answered());
	for (size_t i = 0u; i < std::size(pairs); ++i)
	{
		const FString source = FString::Format("/Project/Дані/{}.bin", i);
		const std::optional<VcsStatus_D> asset = Table->FindAsset(source);
		ASSERT_TRUE(asset.has_value()) << i;
		EXPECT_EQ(GetVcsStateName(asset->State), GetVcsStateName(pairs[i].Asset)) << i;
		EXPECT_EQ(StateOf(source), GetVcsStateName(pairs[i].Source)) << i << ": of the file alone";
		EXPECT_EQ(StateOf(source + ".meta"), GetVcsStateName(pairs[i].Meta)) << i;
	}
	EXPECT_EQ(Table->FindAsset("/Project/Дані/4.bin")->Owner, "meta") << "whose lock it is";
	EXPECT_EQ(Table->FindAsset("/Project/Дані/15.bin")->Owner, "source");
	EXPECT_EQ(AssetStateOf("/Project/Дані/4.bin.meta"), "locked") << "a meta is no source: its own";
	EXPECT_EQ(AssetStateOf("/Project/Дані/99.bin"), "-");

	// The meta is committed: another answer, though no source has another state.
	Set("/Project/Дані/1.bin.meta", EVcsState::Clean);
	NowMs += kSettleMs;
	Table->Request();
	ASSERT_TRUE(Answered());
	EXPECT_EQ(AssetStateOf("/Project/Дані/1.bin"), "clean");
}

TEST_F(VcsStatusTableTest_T, ADeletedFileIsToldWhileVersionControlStillHasIt)
{
	WriteAsset("Дані/Камінь.bin");
	WriteAsset("Дані/Пісок.bin", "y");
	WriteAsset("Дані/Глина.bin", "z");
	Start({ .Providers = { { ProjectMountId, &Project } }, .bWatched = true });
	Set(kRock, EVcsState::Clean);
	Set(GetMetaPath(kRock), EVcsState::Clean);
	ASSERT_TRUE(Answered());
	EXPECT_EQ(StateOf(kRock), "clean");

	Set(kRock, EVcsState::Deleted);
	Set(GetMetaPath(kRock), EVcsState::Deleted);
	for (const FStringView gone : { FStringView("Дані/Камінь.bin"), FStringView("Дані/Пісок.bin") })
	{
		Remove(gone);
		Remove(GetMetaPath(gone));
	}
	ASSERT_TRUE(FramesUntil([this]
	{
		return !Registry->Live().FindFile(kRock).has_value() && !Registry->Live().FindFile(kSand).has_value()
			&& Registry->IsIdle();
	}));
	NowMs += kSettleMs;
	Table->Request();
	ASSERT_TRUE(Answered());
	EXPECT_EQ(StateOf(kRock), "deleted");
	EXPECT_EQ(StateOf(GetMetaPath(kRock)), "deleted");
	EXPECT_EQ(StateOf(kSand), "-") << "it was never tracked: nothing is left of it";
	EXPECT_EQ(StateOf("/Project/Дані/Глина.bin"), "untracked");
}

TEST_F(VcsStatusTableTest_T, AMountUnderNoneIsNotAskedAndAProviderThatComesLaterIsAtOnce)
{
	WriteAsset("Дані/Камінь.bin");
	Tree->WriteEngineContent("Шрифт.bin");
	Start({ .bPending = true });
	Idle();
	EXPECT_EQ(Table->GetRevision(), 0u);
	ASSERT_NE(Table->GetPairProblems(), nullptr) << "a host with a table asks no provider himself";
	EXPECT_TRUE(Table->GetPairProblems()->empty());

	Registry->GetRepairs()->SetProvider(EngineMountId, &None);
	Set(kRock, EVcsState::Modified);
	Registry->GetRepairs()->SetProvider(ProjectMountId, &Project);
	ASSERT_TRUE(Answered());
	EXPECT_EQ(StateOf(kRock), "modified");
	EXPECT_EQ(StateOf("/Engine/Шрифт.bin"), "-") << "None says untracked of everything, which is no status";
	EXPECT_FALSE(Table->GetSnapshot()->IsKnown(EngineMountId));

	// Another provider knows nothing of what this one said, and is asked at once; so is None, which leaves nothing.
	Other.Inner.SetStatus(Disk(kRock), SVcsStatus { EVcsState::OutOfDate, {} });
	Project.Hold(true);
	NowMs += kSettleMs;
	Table->Request();
	ASSERT_TRUE(FramesUntil([this] { return Project.GetBegun() == 2u; }));
	Registry->GetRepairs()->SetProvider(ProjectMountId, &Other);
	Frame();
	EXPECT_EQ(StateOf(kRock), "-");
	Project.Hold(false);
	ASSERT_TRUE(Answered());
	EXPECT_EQ(StateOf(kRock), "outofdate") << "not what the provider before still said";
	Registry->GetRepairs()->SetProvider(ProjectMountId, &None);
	Frame();
	EXPECT_EQ(StateOf(kRock), "-");
	EXPECT_TRUE(Table->GetPairProblems()->empty());
}


// ---------------- When it asks ----------------

TEST_F(VcsStatusTableTest_T, AStormOfBatchesAsksOncePerSettleTime)
{
	WriteAsset("Дані/Камінь.bin");
	Start({ .Providers = { { ProjectMountId, &Project } } });
	ASSERT_TRUE(Answered());
	ASSERT_EQ(Project.GetBegun(), 1u);
	const uint64 first = NowMs;

	// A batch every 10 ms, for three settle times and a half.
	uint32 state = 0u;
	for (; NowMs < first + 7u * kSettleMs / 2u; NowMs += 10u)
	{
		Set(kRock, ++state % 2u == 0u ? EVcsState::Modified : EVcsState::Clean);
		Table->Request();
		Frame();
		const uint32 allowed = 1u + static_cast<uint32>((NowMs - first) / kSettleMs);
		ASSERT_LE(Project.GetBegun(), allowed) << (NowMs - first) << " ms after the first question";
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	// The last one is asked too, once, and then there is quiet.
	NowMs += kSettleMs;
	const uint32 before = Project.GetBegun();
	EXPECT_GE(before, 2u);
	ASSERT_TRUE(FramesUntil([&] { return Project.GetBegun() == before + 1u; }));
	for (uint32 i = 0u; i < 5u; ++i)
	{
		NowMs += kSettleMs;
		Idle();
	}
	EXPECT_EQ(Project.GetBegun(), before + 1u) << "nobody asked for more";
}

TEST_F(VcsStatusTableTest_T, AnAnswerThatComesAfterANewerRequestIsDroppedButNeverTwoInARow)
{
	WriteAsset("Дані/Камінь.bin");
	Start({ .Providers = { { ProjectMountId, &Project } } });
	Set(kRock, EVcsState::Clean);
	Project.Hold(true);
	Table->Request();
	ASSERT_TRUE(FramesUntil([this] { return Project.GetBegun() == 1u; }));

	// It changes while the provider is at the question.
	Set(kRock, EVcsState::Modified);
	Table->Request();
	Project.Hold(false);
	NowMs += kSettleMs / 2u;
	Idle();
	EXPECT_EQ(Table->GetRevision(), 0u) << "the old answer was taken: " << StateOf(kRock).CStr();
	Project.Hold(true);
	NowMs += kSettleMs;
	ASSERT_TRUE(FramesUntil([this] { return Project.GetBegun() == 2u; })) << "and is asked for again";

	// Overtaken again: this one counts, or files that change all the time would keep every answer out.
	Set(kRock, EVcsState::Conflicted);
	Table->Request();
	Project.Hold(false);
	ASSERT_TRUE(Answered());
	EXPECT_EQ(StateOf(kRock), "modified");
	NowMs += kSettleMs;
	ASSERT_TRUE(Answered());
	EXPECT_EQ(StateOf(kRock), "conflicted");
}

TEST_F(VcsStatusTableTest_T, NoFrameWaitsForASlowProvider)
{
	WriteAsset("Дані/Камінь.bin");
	Start({ .Providers = { { ProjectMountId, &Project } } });
	Project.Hold(true);
	ASSERT_TRUE(FramesUntil([this] { return Project.GetBegun() == 1u; }));
	for (uint32 i = 0u; i < 200u; ++i)
	{
		NowMs += kSettleMs;
		Table->Request();
		Table->Pump(NowMs);
		ASSERT_FALSE(Project.bTimedOut) << "the frame waited until the provider gave up";
		ASSERT_EQ(StateOf(kRock), "-");
	}
	EXPECT_EQ(Project.GetBegun(), 1u) << "one question at a time";
	Project.Hold(false);
	ASSERT_TRUE(Answered());
	EXPECT_EQ(StateOf(kRock), "untracked");
	EXPECT_EQ(Project.OnMain, 0u) << "a question runs on a worker";
}

// The batch hook fires before the registry has looked at the files, so a question at that moment would not name a new one.
TEST_F(VcsStatusTableTest_T, ANewFileIsAskedAboutOnceTheRegistryHasSeenIt)
{
	WriteAsset("Дані/Камінь.bin");
	Start({ .Providers = { { ProjectMountId, &Project } }, .bWatched = true });
	Registry->SetBatchHooks({}, [this] { Table->Request(); });
	ASSERT_TRUE(Answered());
	NowMs += kSettleMs;
	Set(kSand, EVcsState::Added);
	WriteAsset("Дані/Пісок.bin", "y");
	ASSERT_TRUE(FramesUntil([this]
	{
		NowMs += 1u;
		return StateOf(kSand) == "added";
	}));

	// While it stays busy the table asks after the settle time all the same, and once more when it is done.
	NowMs += kSettleMs;
	Idle();
	const uint32 before = Project.GetBegun();
	Tree->WriteProjectContent("Дані/Глина.bin", "z");
	ASSERT_TRUE(Registry->RequestAnalyze(kRock));
	ASSERT_FALSE(Registry->IsIdle());
	Set("/Project/Дані/Глина.bin", EVcsState::Modified);
	Table->Request();
	Table->Pump(NowMs);
	std::this_thread::sleep_for(std::chrono::milliseconds(20));
	EXPECT_EQ(Project.GetBegun(), before) << "it waits for the registry";
	NowMs += kSettleMs;
	Table->Pump(NowMs);
	ASSERT_TRUE(test::WaitUntil([&] { return Project.GetBegun() == before + 1u; }, std::chrono::seconds(30)));
	ASSERT_FALSE(Registry->IsIdle());
	EXPECT_EQ(StateOf("/Project/Дані/Глина.bin"), "-");
	NowMs += kSettleMs;
	ASSERT_TRUE(FramesUntil([this] { return StateOf("/Project/Дані/Глина.bin") == "modified"; }));
	Registry->SetBatchHooks({}, {});
}

TEST_F(VcsStatusTableTest_T, ARefusalLeavesWhatWasKnownAndIsSaidOnce)
{
	WriteAsset("Дані/Камінь.bin");
	Start({ .Providers = { { ProjectMountId, &Project } } });
	Set(kRock, EVcsState::Modified);
	ASSERT_TRUE(Answered());
	const test::CLogCapture capture;
	const auto ask = [this]
	{
		const uint32 begun = Project.GetBegun();
		NowMs += kSettleMs;
		Table->Request();
		EXPECT_TRUE(FramesUntil([&] { return Project.GetBegun() == begun + 1u; }));
		Idle();
	};
	Set(kRock, EVcsState::Clean);
	Project.Inner.Refuse("StatusOf", EVcsError::Failed, "the server does not answer");
	ask();
	ask();
	EXPECT_EQ(StateOf(kRock), "modified");
	uint32 said = 0u;
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		said += entry.Text.Contains("/Project: the server does not answer") ? 1u : 0u;
	}
	EXPECT_EQ(said, 1u);

	// An answer that does not fit the question is none either.
	Project.Inner.Refuse("StatusOf", EVcsError::None);
	Project.bShort = true;
	ask();
	EXPECT_EQ(StateOf(kRock), "modified");
	Project.bShort = false;
	ask();
	EXPECT_EQ(StateOf(kRock), "clean");
}

// The module barrier (CGameModule) drops what waits in the pool and waits for what runs. A question that was dropped is put
// again, without a word and without the wait that follows a refusal, and one that ran to its end is an answer.
TEST_F(VcsStatusTableTest_T, AQuestionThatADrainOfThePoolDropsIsPutAgain)
{
	WriteAsset("Дані/Камінь.bin");
	Tree->WriteEngineContent("Шрифт.bin");
	Start({ .Providers = { { EngineMountId, &Other }, { ProjectMountId, &Project } } });
	Set(kRock, EVcsState::Modified);
	Other.Inner.SetStatus(Disk("/Engine/Шрифт.bin"), SVcsStatus { EVcsState::Added, {} });
	const test::CLogCapture capture;
	// One worker is taken and the engine's question has the other, so the project's waits.
	std::atomic<bool> bLetGo = false;
	std::atomic<bool> bTaken = false;
	Pool->Submit(jobs::EWorkPriority::High, jobs::NoCancelGroup, [&]
	{
		bTaken = true;
		while (!bLetGo)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	});
	ASSERT_TRUE(test::WaitUntil([&] { return bTaken.load(); }, std::chrono::seconds(30)));
	Other.Hold(true);
	Table->Pump(NowMs);
	ASSERT_TRUE(test::WaitUntil([this] { return Other.GetBegun() == 1u; }, std::chrono::seconds(30)));
	ASSERT_EQ(Project.GetBegun(), 0u);
	std::thread later([&]
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		bLetGo = true;
		Other.Hold(false);
	});
	Pool->CancelAllAndDrain();
	later.join();
	EXPECT_EQ(Project.GetBegun(), 0u) << "it was dropped";
	Frame();
	EXPECT_EQ(StateOf("/Engine/Шрифт.bin"), "added") << "the whole answer was there";
	EXPECT_EQ(StateOf(kRock), "-");
	NowMs += kSettleMs;
	ASSERT_TRUE(test::WaitUntil([this]
	{
		Frame();
		return StateOf(kRock) == "modified";
	}, std::chrono::seconds(10)));
	EXPECT_EQ(Other.GetBegun(), 1u);
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		EXPECT_FALSE(entry.Text.Contains("Version control")) << entry.Text.CStr();
	}
}

TEST_F(VcsStatusTableTest_T, ARefusedQuestionIsPutAgainByItselfAfterLongerAndLongerWaits)
{
	WriteAsset("Дані/Камінь.bin");
	Start({ .Providers = { { ProjectMountId, &Project } } });
	Set(kRock, EVcsState::Modified);
	Project.Inner.Refuse("StatusOf", EVcsError::Offline, "the server does not answer");
	ASSERT_TRUE(FramesUntil([this] { return Project.GetBegun() == 1u; }));
	WaitForAnswers();
	uint32 begun = 1u;
	for (const uint32 wait : { 2u, 4u, 8u, 16u, 32u, 64u, 64u })
	{
		NowMs += wait * kSettleMs - 1u;
		Idle();
		ASSERT_EQ(Project.GetBegun(), begun) << "before " << wait << " settle times";
		NowMs += 1u;
		++begun;
		ASSERT_TRUE(test::WaitUntil([&]
		{
			Frame();
			return Project.GetBegun() == begun;
		}, std::chrono::seconds(10))) << "after " << wait << " settle times";
		WaitForAnswers();
	}

	// A request says that something changed: it is asked at once, and an answer ends the waiting.
	Project.Inner.Refuse("StatusOf", EVcsError::None);
	NowMs += kSettleMs;
	Idle();
	EXPECT_EQ(Project.GetBegun(), begun);
	Table->Request();
	ASSERT_TRUE(Answered());
	EXPECT_EQ(StateOf(kRock), "modified");
	NowMs += 100u * kSettleMs;
	Idle();
	EXPECT_EQ(Project.GetBegun(), begun + 1u);
	Project.Inner.Refuse("StatusOf", EVcsError::Offline, "the server does not answer");
	Table->Request();
	ASSERT_TRUE(FramesUntil([&] { return Project.GetBegun() == begun + 2u; }));
	WaitForAnswers();
	Project.Inner.Refuse("StatusOf", EVcsError::None);
	Set(kRock, EVcsState::Clean);
	NowMs += 2u * kSettleMs;
	ASSERT_TRUE(Answered()) << "the waits begin anew";
	EXPECT_EQ(StateOf(kRock), "clean");
}

// A checkout leaves one half of its files old for a while, and its end tells nobody when no file of the content changed.
TEST_F(VcsStatusTableTest_T, NoQuestionIsPutAndNoAnswerTakenWhileTheTreeIsBeingRewritten)
{
	WriteAsset("Дані/Камінь.bin");
	Start({ .Providers = { { ProjectMountId, &Project } } });
	Set(kRock, EVcsState::Clean);
	ASSERT_TRUE(Answered());
	NowMs += kSettleMs;
	Project.Inner.SetBusy(true, true);
	Set(kRock, EVcsState::Modified);
	Table->Request();
	Project.Looks = 0u;
	for (uint32 i = 0u; i < 100u; ++i)
	{
		NowMs += 10u;
		Frame();
	}
	EXPECT_EQ(Project.GetBegun(), 1u);
	EXPECT_GE(Project.Looks, 5u);
	EXPECT_LE(Project.Looks, 11u) << "it looks at files for that, so not in every frame";
	EXPECT_EQ(StateOf(kRock), "clean");

	// An open merge keeps the provider busy for hours and writes nothing.
	Project.Inner.SetBusy(true, false);
	NowMs += 100u;
	ASSERT_TRUE(Answered()) << "it ended: asked without another request";
	EXPECT_EQ(StateOf(kRock), "modified");
	EXPECT_EQ(Project.GetBegun(), 2u);

	// One that begins while the provider is at the question spoils the answer.
	Project.Hold(true);
	Set(kRock, EVcsState::Conflicted);
	NowMs += kSettleMs;
	Table->Request();
	ASSERT_TRUE(FramesUntil([this] { return Project.GetBegun() == 3u; }));
	Project.Inner.SetBusy(true, true);
	Project.Hold(false);
	NowMs += kSettleMs;
	WaitForAnswers();
	EXPECT_EQ(StateOf(kRock), "modified");
	Set(kRock, EVcsState::Added);
	Project.Inner.SetBusy(false);
	NowMs += 100u;
	ASSERT_TRUE(Answered());
	EXPECT_EQ(StateOf(kRock), "added");
	EXPECT_EQ(Project.GetBegun(), 4u);

	// Nor is it taken because the one before was dropped too, for a newer request.
	Project.Hold(true);
	NowMs += kSettleMs;
	Table->Request();
	ASSERT_TRUE(FramesUntil([this] { return Project.GetBegun() == 5u; }));
	Table->Request();
	Project.Hold(false);
	WaitForAnswers();
	Project.Hold(true);
	Set(kRock, EVcsState::Conflicted);
	NowMs += kSettleMs;
	ASSERT_TRUE(FramesUntil([this] { return Project.GetBegun() == 6u; }));
	Project.Inner.SetBusy(true, true);
	Project.Hold(false);
	WaitForAnswers();
	EXPECT_EQ(StateOf(kRock), "added");
}

// An answer that is there waits for the other one, whether git rewrites the tree, and is not asked for twice. (Fails where not
// known counts for a rewrite, which drops the answer, and where it counts for none.)
TEST_F(VcsStatusTableTest_T, AnAnswerIsKeptUntilItIsKnownThatNobodyRewritesTheTree)
{
	WriteAsset("Дані/Камінь.bin");
	Start({ .Providers = { { ProjectMountId, &Project } } });
	Set(kRock, EVcsState::Clean);
	ASSERT_TRUE(Answered());
	const uint32 waited = Project.Inner.CountWaitingAsks();

	Project.Inner.SetUnknown(true);
	Set(kRock, EVcsState::Modified);
	NowMs += kSettleMs;
	Table->Request();
	Idle();
	EXPECT_EQ(Project.GetBegun(), 1u) << "none is asked before it is known";
	Project.Inner.SetUnknown(false);
	Project.Hold(true);
	ASSERT_TRUE(FramesUntil([this] { return Project.GetBegun() == 2u; }));
	Project.Inner.SetUnknown(true);
	Project.Hold(false);
	NowMs += kSettleMs;
	WaitForAnswers();
	EXPECT_EQ(StateOf(kRock), "clean") << "nor is any taken";
	Project.Inner.SetUnknown(false);
	ASSERT_TRUE(Answered());
	EXPECT_EQ(StateOf(kRock), "modified");
	EXPECT_EQ(Project.GetBegun(), 2u);
	EXPECT_EQ(Project.Inner.CountWaitingAsks(), waited) << "no frame waits for the drive";
}

TEST_F(VcsStatusTableTest_T, QuiesceWaitsForTheQuestionUnderWayAndEndsTheAsking)
{
	WriteAsset("Дані/Камінь.bin");
	Start({ .Providers = { { ProjectMountId, &Project } } });
	Set(kRock, EVcsState::Modified);
	ASSERT_TRUE(Answered());
	Project.Hold(true);
	NowMs += kSettleMs;
	Table->Request();
	ASSERT_TRUE(FramesUntil([this] { return Project.GetBegun() == 2u; }));
	std::atomic<bool> bLetGo = false;
	std::thread later([&]
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		bLetGo = true;
		Project.Hold(false);
	});
	Table->Quiesce();
	EXPECT_TRUE(bLetGo) << "the provider was still being asked";
	later.join();
	Table->Quiesce();
	NowMs += kSettleMs;
	Table->Request();
	Idle();
	EXPECT_EQ(Project.GetBegun(), 2u);
	EXPECT_EQ(StateOf(kRock), "modified") << "what is known stays readable";
}


// ---------------- Pairs ----------------

TEST_F(VcsStatusTableTest_T, APairOfWhichOneHalfIsTrackedIsFoundAsValidateFindsIt)
{
	WriteAsset("Дані/Камінь.bin");
	WriteAsset("Дані/Пісок.bin");
	WriteAsset("Дані/Обидва.bin");
	WriteAsset("Дані/Жоден.bin");
	Start({ .Providers = { { ProjectMountId, &Project } } });
	Set(kRock, EVcsState::Modified);
	Set(GetMetaPath(kSand), EVcsState::Added);
	Set("/Project/Дані/Обидва.bin", EVcsState::Clean);
	Set("/Project/Дані/Обидва.bin.meta", EVcsState::Clean);
	ASSERT_TRUE(Answered());
	std::vector<SDiagnostic> problems = *Table->GetPairProblems();
	std::sort(
		problems.begin(), problems.end(),
		[] (const SDiagnostic& A, const SDiagnostic& B) { return A.Subject < B.Subject; });
	ASSERT_EQ(problems.size(), 2u) << test::rules::DescribeDiagnostics(problems).CStr();
	EXPECT_EQ(problems[0].Subject, kRock);
	EXPECT_EQ(problems[0].Code, Vcs003);
	EXPECT_EQ(problems[0].Severity, ESeverity::Warning);
	EXPECT_EQ(
		problems[0].Message,
		FString::Format(
			"generated locally: commit it. '{}' is tracked and its meta is not (slow add {})", kRock,
			Disk(GetMetaPath(kRock))));
	EXPECT_TRUE(problems[0].File.EndsWith(".meta")) << "the half to add";
	EXPECT_EQ(problems[1].Subject, kSand);
	EXPECT_EQ(
		problems[1].Message,
		FString::Format("'{}' is not tracked and its meta is: add it (slow add {})", kSand, Disk(kSand)));

	// Validate says the same when it asks the provider, and with the table it asks nobody.
	const auto validate = [this] (const VcsStatusTable_T* StatusTable)
	{
		std::vector<SDiagnostic> all;
		RunValidation(*Registry->Acquire(), MakeProblemListOptions(*Registry, nullptr, StatusTable), all);
		std::erase_if(all, [] (const SDiagnostic& Problem) { return Problem.Code != Vcs003; });
		return all;
	};
	const std::vector<SDiagnostic> asked = validate(nullptr);
	EXPECT_EQ(asked, problems) << test::rules::DescribeDiagnostics(asked).CStr();
	const uint32 begun = Project.GetBegun();
	EXPECT_EQ(validate(Table.get()), asked);
	EXPECT_EQ(Project.GetBegun(), begun);

	// The meta is added: the table's next answer has one less.
	Set(GetMetaPath(kRock), EVcsState::Added);
	NowMs += kSettleMs;
	Table->Request();
	ASSERT_TRUE(Answered());
	EXPECT_EQ(Table->GetPairProblems()->size(), 1u);
}

// Before the first answer the table names no pair, and that is an answer too: validate must not ask the provider in its place.
TEST_F(VcsStatusTableTest_T, BeforeTheFirstAnswerNoPairIsNamedAndNobodyElseAsks)
{
	WriteAsset("Дані/Камінь.bin");
	Start({ .Providers = { { ProjectMountId, &Project } } });
	Set(kRock, EVcsState::Modified);
	ASSERT_NE(Table->GetPairProblems(), nullptr);
	std::vector<SDiagnostic> all;
	RunValidation(*Registry->Acquire(), MakeProblemListOptions(*Registry, nullptr, Table.get()), all);
	EXPECT_EQ(test::rules::CountCode(all, Vcs003), 0u);
	EXPECT_EQ(Project.GetBegun(), 0u);
}


// ---------------- Real git ----------------


namespace
{
class VcsStatusTableGitTest_T : public VcsStatusTableTest_T
{
protected:
	virtual void SetUp () override
	{
		VcsStatusTableTest_T::SetUp();
		Git = platform::FindOnPath("git");
		if (Git.empty())
		{
			GTEST_SKIP() << "no git.exe on PATH";
		}
		Root = Tree->Tree.ProjectDir().parent_path() / FStringView("Сховище 仓库").ToPath();
		Game = Root / FStringView("Гра").ToPath();
		test::rules::MakeDirectories(Game / "Content");
	}

	virtual void TearDown () override
	{
		VcsStatusTableTest_T::TearDown();
		if (!Root.empty())
		{
			std::error_code ec;
			// Git marks its objects read-only, and remove_all cannot delete those on Windows otherwise.
			for (const std::filesystem::directory_entry& entry :
				std::filesystem::recursive_directory_iterator(Root, ec))
			{
				std::error_code ignored;
				std::filesystem::permissions(
					entry.path(), std::filesystem::perms::owner_write, std::filesystem::perm_options::add, ignored);
			}
			std::filesystem::remove_all(Root, ec);
		}
	}

	void RunGit (const std::filesystem::path& Repository, std::vector<FString> Arguments) const
	{
		const test::SProcessResult result = test::RunGit(Git, Repository, std::move(Arguments));
		ASSERT_EQ(result.ExitCode, 0) << result.Errors.CStr();
	}

	// A source of the project's content and its meta, written into the repository.
	void WriteGame (FStringView Relative, FStringView Text = "x\n") const
	{
		SAssetMeta meta;
		meta.Guid = MakeProvisionalGuid(FString::Format("git states {}", Relative));
		FString text;
		ASSERT_TRUE(EmitMeta(meta, text));
		const std::filesystem::path content = Game / "Content";
		test::rules::WriteFile(content / Relative.ToPath(), Text);
		test::rules::WriteFile(content / GetMetaPath(Relative).ToPath(), text);
	}

	void Open ()
	{
		SMountRoots roots;
		roots.EngineDir = Game / "Engine";
		roots.EngineContentDir = Game / "Engine" / "Content";
		roots.EngineConfigDir = Game / "Engine" / "Config";
		roots.ProjectDir = Game;
		const auto mounts = std::make_shared<const CMountTable>(CMountTable::Resolve(roots, nullptr));
		Start(mounts, { .bWatched = true, .bPending = true });
		Providers.DetectAsync(
			*Pool, *mounts, {}, "Auto",
			[this] (MountId Mount, IVcsProvider* Provider) { Registry->GetRepairs()->SetProvider(Mount, Provider); });
		Registry->SetBatchHooks({}, [this] { Table->Request(); });
		ASSERT_TRUE(FramesUntil([this]
		{
			NowMs += 1u;
			return Table->GetSnapshot()->IsKnown(ProjectMountId) && Table->GetSnapshot()->IsKnown(EngineMountId);
		}));
	}

	// An engine of its own repository, which the game has as a submodule, with one clean font.
	void MakeRepositories ()
	{
		const std::filesystem::path engine = Root / FStringView("Рушій").ToPath();
		test::rules::WriteFile(
			engine / "Config" / "Assets.yml", "FormatVersion: 1\nScan:\n  Raw: [ \"/Engine/**/*.bin\" ]\n");
		test::rules::WriteFile(engine / "Content" / FStringView("Шрифт.bin").ToPath(), "font\n");
		test::rules::WriteFile(engine / "Content" / FStringView("Іконка.bin").ToPath(), "icon\n");
		RunGit(engine, { "init", "-q" });
		RunGit(engine, { "add", "--all" });
		RunGit(engine, { "commit", "-q", "-m", "Engine" });
		test::rules::WriteFile(
			Game / "Config" / "Assets.yml", "FormatVersion: 1\nScan:\n  Raw: [ \"/Project/**/*.bin\" ]\n");
		RunGit(Game, { "init", "-q" });
		RunGit(
			Game,
			{ "-c", "protocol.file.allow=always", "submodule", "add", "-q", FString::FromPath(engine), "Engine" });
	}

	void Commit () const
	{
		RunGit(Game, { "add", "--all" });
		RunGit(Game, { "commit", "-q", "-m", "Game" });
	}

	std::filesystem::path Git;
	std::filesystem::path Root;
	std::filesystem::path Game;
	CVcsProviderSet Providers;
};
}


TEST_F(VcsStatusTableGitTest_T, EveryStateGitHasInAProjectWithItsEngineAsASubmodule)
{
	MakeRepositories();
	for (const FStringView name : {
		FStringView("Дані/Чистий.bin"), FStringView("Дані/Змінений.bin"), FStringView("Дані/Конфлікт.bin"),
		FStringView("Дані/Видалений.bin")
	})
	{
		WriteGame(name, name);
	}
	Commit();
	// The three stages that a merge conflict leaves in the index.
	RunGit(Game, { "checkout", "-q", "-b", "other" });
	test::rules::WriteFile(Game / "Content" / FStringView("Дані/Конфлікт.bin").ToPath(), "theirs\n");
	RunGit(Game, { "commit", "-q", "-a", "-m", "Theirs" });
	RunGit(Game, { "checkout", "-q", "-" });
	test::rules::WriteFile(Game / "Content" / FStringView("Дані/Конфлікт.bin").ToPath(), "ours\n");
	RunGit(Game, { "commit", "-q", "-a", "-m", "Ours" });
	ASSERT_NE(test::RunGit(Git, Game, { "merge", "-q", "other" }).ExitCode, 0) << "a conflict is wanted";

	WriteGame("Дані/Доданий.bin", "added\n");
	RunGit(Game, { "add", "--", FString("Content/Дані/Доданий.bin"), FString("Content/Дані/Доданий.bin.meta") });
	WriteGame("Дані/Новий.bin", "new\n");
	WriteGame("Дані/Половина.bin", "half\n");
	RunGit(Game, { "add", "--", FString("Content/Дані/Половина.bin") });
	test::rules::WriteFile(Game / "Content" / FStringView("Дані/Змінений.bin").ToPath(), "changed\n");
	test::rules::WriteFile(Game / "Engine" / "Content" / FStringView("Іконка.bin").ToPath(), "drawn anew\n");
	Open();
	if (HasFatalFailure())
	{
		return;
	}

	EXPECT_EQ(StateOf("/Project/Дані/Чистий.bin"), "clean");
	EXPECT_EQ(StateOf("/Project/Дані/Чистий.bin.meta"), "clean");
	EXPECT_EQ(StateOf("/Project/Дані/Змінений.bin"), "modified");
	EXPECT_EQ(StateOf("/Project/Дані/Змінений.bin.meta"), "clean");
	EXPECT_EQ(StateOf("/Project/Дані/Конфлікт.bin"), "conflicted");
	EXPECT_EQ(StateOf("/Project/Дані/Доданий.bin"), "added");
	EXPECT_EQ(StateOf("/Project/Дані/Новий.bin"), "untracked");
	// The engine's files are the submodule's, whose repository answers for them.
	EXPECT_EQ(StateOf("/Engine/Шрифт.bin"), "clean");
	EXPECT_EQ(StateOf("/Engine/Іконка.bin"), "modified");
	// The pair of which git has one half.
	ASSERT_EQ(Table->GetPairProblems()->size(), 1u)
		<< test::rules::DescribeDiagnostics(*Table->GetPairProblems()).CStr();
	EXPECT_EQ(Table->GetPairProblems()->front().Subject, "/Project/Дані/Половина.bin");
	EXPECT_TRUE(Table->GetPairProblems()->front().Message.Contains("git add"))
		<< Table->GetPairProblems()->front().Message.CStr();

	// Gone from the disk and not from git.
	std::filesystem::remove(Game / "Content" / FStringView("Дані/Видалений.bin").ToPath());
	std::filesystem::remove(Game / "Content" / FStringView("Дані/Видалений.bin.meta").ToPath());
	EXPECT_TRUE(FramesUntil([this]
	{
		NowMs += 10u;
		return StateOf("/Project/Дані/Видалений.bin") == "deleted";
	}));
	EXPECT_EQ(StateOf("/Project/Дані/Видалений.bin.meta"), "deleted");
	Registry->SetBatchHooks({}, {});
}

// A command of git that begins while the question is under way: what was seen before the question is no answer to what has
// happened since, however young it is. (Fails with a peek that gives the second asker what the first one got.)
TEST_F(VcsStatusTableGitTest_T, AnAnswerIsNotTakenWhenGitBeganToRewriteTheTreeWhileItCame)
{
	WriteAsset("Дані/Камінь.bin");
	ASSERT_NO_FATAL_FAILURE(RunGit(Game, { "init", "-q" }));
	CGitVcsProvider git;
	ASSERT_TRUE(git.Detect(FString::FromPath(Game / "Content")));
	Project.Locks = &git;
	Start({ .Providers = { { ProjectMountId, &Project } } });
	Set(kRock, EVcsState::Clean);
	ASSERT_TRUE(Answered());

	Set(kRock, EVcsState::Modified);
	NowMs += kSettleMs;
	Table->Request();
	Project.Hold(true);
	ASSERT_TRUE(FramesUntil([this] { return Project.GetBegun() == 2u; }));
	const std::filesystem::path lock = git.GetGitDir() / "index.lock";
	ASSERT_TRUE(platform::WriteFileText(lock, ""));
	Project.Hold(false);
	WaitForAnswers();
	EXPECT_EQ(StateOf(kRock), "clean") << "it is of a tree half written";
	std::filesystem::remove(lock);
	EXPECT_TRUE(FramesUntil([this]
	{
		NowMs += 10u;
		return StateOf(kRock) == "modified";
	}));
	EXPECT_EQ(Project.GetBegun(), 3u) << "it was asked for once more";
	Table.reset();
	Registry->ShutDown();
	Project.Locks = nullptr;
}

// git status refreshes the index by default and takes index.lock for it, which would make a person's own git command fail and
// the provider call itself busy. A thread looks for the lock all the time while the table asks again and again about files
// whose times in the index are old, which is what makes git want to refresh it.
TEST_F(VcsStatusTableGitTest_T, NoQuestionTakesTheIndexLock)
{
	MakeRepositories();
	for (uint32 i = 0u; i < 20u; ++i)
	{
		WriteGame(FString::Format("Дані/{}.bin", i), FString::Format("{}\n", i));
	}
	Commit();
	Open();
	if (HasFatalFailure())
	{
		return;
	}
	const std::filesystem::path index = Game / ".git" / "index";
	const std::optional<std::vector<uint8>> before = platform::ReadFileBytes(index);
	ASSERT_TRUE(before.has_value());
	std::atomic<bool> bStop = false;
	std::atomic<bool> bLocked = false;
	std::thread watch([&]
	{
		while (!bStop)
		{
			std::error_code ec;
			if (std::filesystem::exists(Game / ".git" / "index.lock", ec))
			{
				bLocked = true;
			}
		}
	});
	for (uint32 round = 0u; round < 5u; ++round)
	{
		// The same bytes with another time, so the index is out of date and every file is clean all the same.
		for (uint32 i = 0u; i < 20u; ++i)
		{
			std::error_code ec;
			std::filesystem::last_write_time(
				Game / "Content" / FString::Format("Дані/{}.bin", i).ToPath(),
				std::filesystem::file_time_type::clock::now() - std::chrono::hours(round + 1u), ec);
		}
		test::rules::WriteFile(
			Game / "Content" / FStringView("Дані/0.bin").ToPath(), round % 2u == 0u ? "changed\n" : "0\n");
		const FStringView expected = round % 2u == 0u ? FStringView("modified") : FStringView("clean");
		EXPECT_TRUE(FramesUntil([&]
		{
			NowMs += 10u;
			return StateOf("/Project/Дані/0.bin") == expected;
		}));
	}
	bStop = true;
	watch.join();
	EXPECT_FALSE(bLocked);
	EXPECT_EQ(platform::ReadFileBytes(index), before) << "a question wrote the index";
	Registry->SetBatchHooks({}, {});
}
#endif
