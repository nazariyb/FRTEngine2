// The owner runtime of the meta lifecycle (Assets/Meta/AssetRepairs.h, design §4.6-§4.8, §12.9, M4's F4), end to end on
// small trees through a real registry: a new file gets its derived meta once its delay is over and not before, through
// the provider (asset and meta in one call), and a second round changes nothing; a slow checkout (busy, then the meta a
// little later) never mints a meta; a folder copy re-GUIDs the copies as one op with their references remapped to each
// other, a material document's `base:` included (M7); an Explorer move pairs the orphan meta by FileId; a delete then restore of a pair, and a lost meta restored byte
// for byte from METAS, keep the identity; each default-on switch off reduces exactly its repair to a problem with a fix-it
// (and the fix-it, applied, repairs it), WaitForVcs off ignores a busy provider; a meta beside an excluded copy is no
// duplicate; nothing is written while the watcher holds a burst, and a live fix-it is applied while the provider is busy;
// a Safety switch turned back on repairs what it stopped; a refused CheckOut stays a proposal with VCS002 until an event
// on the path or its folder; a cold start tracks only the arrivals that decide something; a meta created beside a
// tracked source is VCS003 (asked in one StatusOf per round) until the source goes; a read-only
// process, a mount it does not own and a pending provider detection write nothing, and a provider detected while a run
// is in flight is the one the repairs then use; RunNow has no delays, honours its Kinds (reporting what they leave out)
// and dry run, says whether each planned repair was applied, refused or not run, and keeps the other mounts' fix-its;
// "keep A, alias B" never overwrites a meta resolved since; an unfinished operation is rolled forward before the first scan (and by TakeOwnership); problems carry their file and the
// rule files' Validation: severities; CRLF in a meta is VCS001 and an LFS pointer VCS004. F4b: a second writer is refused
// naming the owner, unless Safety.GuestProcesses makes it a read-only guest that writes nothing and names the owner in its
// META001; a read-only run never asks for the lock; engine-owner mode is a project inside the engine checkout or
// EngineWritable, and in it a file added under a scratch engine's Core/Content gets its meta through a writer of the engine
// root, whose own journal is rolled forward first, while no Engine.snapshot or journal of /Engine is written. Each test holds at most fourteen
// files and drives the lifecycle with its own clock (Settle), never with sleeps: four tests go through the file watcher
// with small delays. The dedupe op's crash points are rolled forward in-process, and one real child is killed. F1: a
// meta that lands between a repair's plan and its write, or after a crash and before the roll-forward, is kept; a dedupe
// set left half written keeps its full remap when the next run plans the rest narrower. F4: a dedupe loser gives its
// Aliases and FormerPaths up to the winner, and a copied referrer of an alias references the copy. F5: a file whose content
// cannot be read is named with META001 and stops no other file's meta. F20: on a case-sensitive mount the lifecycle pairs a
// meta with its source as the scan does, so a meta in another case gets its case fixed, never a restore beside it. F21: a
// refused dedupe shows VCS002 on every loser, and its fix-it, or an event on any one loser, retries the whole set. F23: a
// read-only source is META001 with no meta, and its fix-it ends in VCS002 keeping the attribute; a read-only meta in
// another case is reported, not renamed. F30: repairs hold for VcsSettleMs after a busy provider goes quiet, and the
// watcher's hold asks the providers' IsRewritingTree only while the repairs exist (ShutDown or destruction clears it).
// F2: a rebase conflict between two Guid: lines keeps the record's GUID and its copy, so "keep B, alias A" restores the
// settings. F19: a new file's Broken meta that salvaged no GUID, once deleted, leaves a new file that gets its derived
// meta, never META008 or a fix-it carrying the file's provisional id. The queue of operations: ops run in the order
// submitted, each planned over a view that holds what the one before it did, and none waits for a quiet registry; one that
// went stale is planned again as often as it asked for, an undo never; the VCS rewriting the tree, a document's owner or a
// missing writer refuses one before anything is written; one left unfinished is told of again when a retry, the next op or
// an abandoning ends it, with an undo that covers both runs; an undo that would bring back an identity which lives elsewhere
// is refused. What was kept for undos goes at the start and at the end, but not what an unfinished operation needs, never
// by a guest or a read-only process, and not under a newer engine's journal.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <system_error>
#include <thread>
#include <vector>

#include "../Rules/RulesTestUtils.h"
#include "Assets/Vcs/GitTestUtils.h"
#include "Assets/Vcs/RecordingVcsProvider.h"
#include "AssetWriterTestUtils.h"
#include "TestCommon.h"
#include "TestProcess.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/BuilderGuard.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/MetaVerbs.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/Meta/OpUndo.h"
#include "Assets/MountPaths.h"
#include "Assets/RecordFrames.h"
#include "Assets/OwnerLock.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Vcs/GitVcsProvider.h"
#include "Assets/Vcs/VcsProviderSet.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"

#include <Windows.h>

using namespace frt;
using namespace frt::assets;
using frt::test::CRecordingVcsProvider;
using frt::test::rules::CRulesTree;


namespace
{
constexpr FStringLiteral Salt = "Ремонт";
constexpr FStringLiteral GuidA = "5d1e7a3b9c0f42d68e1a2b3c4d5e6f70";
constexpr FStringLiteral GuidB = "3f2a9c4e7b1d4e0f9a8b6c5d4e3f2a1b";

SGuid MakeGuid (FStringView Text)
{
	return SGuid::Parse(Text).value_or(SGuid {});
}

// A PNG's header as stb_image's info reads it (RegistryMetaTest's); Size makes the bytes differ.
std::vector<uint8> MakePng (uint32 Size)
{
	std::vector<uint8> png = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
	const auto u32 = [&] (uint32 Value)
	{
		png.insert(png.end(), { uint8(Value >> 24u), uint8(Value >> 16u), uint8(Value >> 8u), uint8(Value) });
	};
	u32(13u);
	png.insert(png.end(), { 'I', 'H', 'D', 'R' });
	u32(Size);
	u32(Size);
	png.insert(png.end(), { 8u, 6u, 0u, 0u, 0u });
	u32(0u);
	for (const char* type : { "IDAT", "IEND" })
	{
		u32(0u);
		png.insert(png.end(), type, type + 4);
		u32(0u);
	}
	return png;
}

FString MetaText (FStringView Guid, FStringView Rest = {})
{
	return FString::Format("FormatVersion: 1\nGuid: {}\n{}", Guid, Rest);
}

// "/Project/<Relative>".
FString P (FStringView Relative)
{
	return FString::Format("/Project/{}", Relative);
}


class CRepairTree : public CRulesTree
{
public:
	explicit CRepairTree (FStringView Name)
		: CRulesTree(Name)
	{}

	[[nodiscard]] std::filesystem::path Abs (FStringView Relative) const
	{
		return Tree.ProjectContent() / Relative.ToPath();
	}

	void WritePng (FStringView Relative, uint32 Size = 4u) const
	{
		frt::test::rules::MakeDirectories(Abs(Relative).parent_path());
		ASSERT_TRUE(platform::WriteFileBytes(Abs(Relative), MakePng(Size)));
	}

	void WriteMeta (FStringView Relative, FStringView Text) const { WriteProjectContent(GetMetaPath(Relative), Text); }

	void Remove (FStringView Relative) const
	{
		std::error_code ec;
		std::filesystem::remove(Abs(Relative), ec);
	}

	void Rename (FStringView From, FStringView To) const
	{
		std::error_code ec;
		std::filesystem::create_directories(Abs(To).parent_path(), ec);
		std::filesystem::rename(Abs(From), Abs(To), ec);
		ASSERT_FALSE(ec) << ec.message();
	}

	[[nodiscard]] bool Exists (FStringView Relative) const
	{
		std::error_code ec;
		return std::filesystem::is_regular_file(Abs(Relative), ec);
	}

	[[nodiscard]] FString Read (FStringView Relative) const
	{
		const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Abs(Relative));
		return bytes.has_value()
			? FString(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())))
			: FString();
	}

	[[nodiscard]] std::optional<SAssetMeta> ReadMeta (FStringView Relative) const
	{
		if (!Exists(GetMetaPath(Relative)))
		{
			return std::nullopt;
		}
		SMetaParseResult parsed;
		ParseMeta(Read(GetMetaPath(Relative)), parsed);
		return parsed.State == EMetaParseState::Ok ? std::optional<SAssetMeta>(std::move(parsed.Meta)) : std::nullopt;
	}

	[[nodiscard]] SGuid MetaGuid (FStringView Relative) const
	{
		const std::optional<SAssetMeta> meta = ReadMeta(Relative);
		return meta.has_value() ? meta->Guid : SGuid {};
	}

	[[nodiscard]] std::shared_ptr<const CMountTable> Mounts () const
	{
		return std::make_shared<const CMountTable>(Resolve());
	}

	[[nodiscard]] FString Vcs (FStringView Relative) const { return FString::FromPath(Abs(Relative).make_preferred()); }
};


jobs::SWorkerPoolDesc MakePoolDesc ()
{
	jobs::SWorkerPoolDesc desc;
	desc.ThreadCount = 2u;
	desc.Name = "Asset Repairs Test";
	return desc;
}


/**
 * A registry with a lifecycle over a tree: the recording provider on /Project, the default delays, the project salt, a
 * writer that repairs. Configure changes the desc before the registry opens; the clock starts at the wall clock (so the
 * registry's own tombstone times compare) and moves only when a test says so.
 */
class CRig
{
public:
	using FConfigure = std::function<void(SLifecycleDesc&, SAssetRegistryDesc&)>;

	explicit CRig (const CRepairTree& InTree, const FConfigure& Configure = {})
		: Tree(InTree)
		, Pool(MakePoolDesc())
	{
		Lifecycle.Providers = { { ProjectMountId, &Vcs } };
		Lifecycle.ProjectSalt = FString(Salt);
		Lifecycle.bRepairs = true;
		Desc.Mounts = Tree.Mounts();
		Desc.Pool = &Pool;
		Desc.bWriter = true;
		Desc.bLoadSnapshots = false;
		Desc.bSnapshotAtShutDown = false;
		Desc.Lifecycle = &Lifecycle;
		if (Configure)
		{
			Configure(Lifecycle, Desc);
		}
	}

	~CRig ()
	{
		if (Registry != nullptr)
		{
			Registry->ShutDown();
		}
	}

	void Open ()
	{
		Registry = std::make_unique<CAssetRegistry>(Desc);
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
		Now = GetLifecycleNowMs();
	}

	// Moves the clock by AdvanceMs and lets the lifecycle do all that is due then.
	void Settle (uint64 AdvanceMs = 0u)
	{
		Now += AdvanceMs;
		ASSERT_TRUE(Repairs().Settle(Now, 30.0));
	}

	void Scan (FStringView MountPath = "/Project")
	{
		const FString paths[] = { FString(MountPath) };
		ASSERT_TRUE(Registry->ScanPathsSynchronous(paths, 30.0));
	}

	[[nodiscard]] CAssetRepairs& Repairs () { return *Registry->GetRepairs(); }
	[[nodiscard]] const CRegistryView& View () const { return Registry->Live(); }

	[[nodiscard]] SGuid GuidAt (FStringView MountPath) const
	{
		const std::optional<SStoredFile> stored = FindStoredFile(View(), MountPath);
		return stored.has_value() ? stored->Guid : SGuid {};
	}

	[[nodiscard]] EMetaState StateOf (FStringView MountPath) const
	{
		const std::optional<SStoredFile> stored = FindStoredFile(View(), MountPath);
		return stored.has_value() ? stored->MetaState : EMetaState::PendingMeta;
	}

	[[nodiscard]] std::vector<SDiagnostic> Problems (uint32 Code = 0u) const
	{
		std::vector<SDiagnostic> found;
		View().ForEachProblem([&] (FStringView, EProblemSource Source, const SDiagnostic& Diagnostic)
		{
			if (Source == EProblemSource::Lifecycle && (Code == 0u || Diagnostic.Code == Code))
			{
				found.push_back(Diagnostic);
			}
		});
		return found;
	}

	[[nodiscard]] FString DescribeProblems () const
	{
		FString text;
		for (const SDiagnostic& problem : Problems())
		{
			text +=
				FString::Format("{} {}: {}\n", FormatDiagnosticCode(problem.Code), problem.Subject, problem.Message);
		}
		return text;
	}

	const CRepairTree& Tree;
	jobs::CWorkerPool Pool;
	CRecordingVcsProvider Vcs;
	SLifecycleDesc Lifecycle;
	SAssetRegistryDesc Desc;
	std::unique_ptr<CAssetRegistry> Registry;
	uint64 Now = 0u;
};


SGuid DerivedGuid (FStringView MountPath, uint32 PngSize = 4u)
{
	const std::vector<uint8> png = MakePng(PngSize);
	return MakeCreateMetaGuid(Salt, MountPath, hash::HashContent(png));
}

void WriteSafety (const CRepairTree& Tree, FStringView Switch)
{
	Tree.WriteProjectRules(FString::Format("FormatVersion: 1\nSafety:\n  {}: false\n", Switch));
}
}


// ---------------- New files ----------------

TEST(AssetRepairs, ANewFileGetsItsDerivedMetaOnceItsDelayIsOverThroughTheProviderAndASecondRoundChangesNothing)
{
	CRepairTree tree("Новий файл");
	tree.WritePng("Textures/Камінь.png");
	CRig rig(tree);
	rig.Open();
	const FString path = P("Textures/Камінь.png");

	rig.Settle();
	EXPECT_FALSE(tree.Exists("Textures/Камінь.png.meta")) << "the VCS may deliver it yet";
	EXPECT_EQ(rig.StateOf(path), EMetaState::PendingMeta);
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());

	rig.Settle(1600u);
	const SGuid expected = DerivedGuid(path);
	EXPECT_EQ(tree.MetaGuid("Textures/Камінь.png"), expected);
	EXPECT_EQ(rig.GuidAt(path), expected);
	EXPECT_EQ(rig.StateOf(path), EMetaState::Paired);
	const std::vector<CRecordingVcsProvider::SCall> writes = rig.Vcs.GetWriteCalls();
	ASSERT_EQ(writes.size(), 2u);
	const std::vector<FString> pair = { tree.Vcs("Textures/Камінь.png.meta"), tree.Vcs("Textures/Камінь.png") };
	EXPECT_EQ(writes[0].Name, "CheckOut");
	EXPECT_EQ(writes[0].Files, pair);
	EXPECT_EQ(writes[1].Name, "Add");
	EXPECT_EQ(writes[1].Files, pair);
	EXPECT_EQ(rig.Registry->GetCounters().RepairsApplied, 1u);
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();

	// Level-triggered: the echo's scan sees the bytes it holds and proposes nothing.
	rig.Settle(5000u);
	EXPECT_EQ(rig.Vcs.GetWriteCalls().size(), 2u);
	EXPECT_EQ(rig.Registry->GetCounters().RepairsApplied, 1u);
}

TEST(AssetRepairs, ASlowCheckoutNeverMintsAMetaWhileTheProviderIsBusyOrTheMetaIsStillOnItsWay)
{
	CRepairTree tree("Повільно");
	CRig rig(tree);
	rig.Open();
	rig.Settle();

	// Busy: the source arrives, and well past its delay nothing is written.
	rig.Vcs.SetBusy(true);
	tree.WritePng("Textures/a.png");
	rig.Scan();
	rig.Settle();
	rig.Settle(3000u);
	EXPECT_FALSE(tree.Exists("Textures/a.png.meta"));
	// The VCS writes the meta, then goes quiet; the settle window still holds.
	tree.WriteMeta("Textures/a.png", MetaText(GuidA));
	rig.Scan();
	rig.Settle(200u);
	rig.Vcs.SetBusy(false);
	rig.Settle(200u);
	rig.Settle(3000u);
	EXPECT_EQ(tree.MetaGuid("Textures/a.png"), MakeGuid(GuidA));

	// Not busy: a meta that arrives inside the creation delay is the one that stays.
	tree.WritePng("Textures/b.png", 5u);
	rig.Scan();
	rig.Settle();
	rig.Settle(1000u);
	EXPECT_FALSE(tree.Exists("Textures/b.png.meta"));
	tree.WriteMeta("Textures/b.png", MetaText(GuidB));
	rig.Scan();
	rig.Settle(3000u);
	EXPECT_EQ(tree.MetaGuid("Textures/b.png"), MakeGuid(GuidB));
	EXPECT_EQ(rig.GuidAt(P("Textures/b.png")), MakeGuid(GuidB));
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty()) << "no CreateMeta at any step";
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
}

// WaitForVcs is IsBusy and then VcsSettleMs of quiet (§4.7): a VCS writes the last files of a checkout just after it
// stops saying busy, so a metaless file is given its meta only once the window after the last busy poll is over.
TEST(AssetRepairs, AfterABusyProviderGoesQuietRepairsStillHoldForVcsSettleMs)
{
	CRepairTree tree("Тиша після");
	CRig rig(tree, [] (SLifecycleDesc& Lifecycle, SAssetRegistryDesc&) { Lifecycle.Settings.VcsSettleMs = 1500u; });
	rig.Open();
	rig.Settle();
	rig.Vcs.SetBusy(true);
	tree.WritePng("c.png");
	rig.Scan();
	rig.Settle();
	rig.Settle(3000u);
	EXPECT_FALSE(tree.Exists("c.png.meta")) << "busy";
	rig.Vcs.SetBusy(false);
	rig.Settle(150u);
	EXPECT_FALSE(tree.Exists("c.png.meta")) << "not busy any more, but 150 ms after the last busy poll";
	rig.Settle(1000u);
	EXPECT_FALSE(tree.Exists("c.png.meta")) << "1150 ms: still inside VcsSettleMs";
	rig.Settle(600u);
	EXPECT_EQ(tree.MetaGuid("c.png"), DerivedGuid(P("c.png"))) << "1750 ms: the window is over";
	EXPECT_EQ(rig.Registry->GetCounters().RepairsApplied, 1u);
}

// The watcher's own hold (edit [56]) is the providers' IsRewritingTree, through the query the repairs install; it is gone
// once they shut down (it captures them; a registry is never destroyed before its ShutDown, which ends its repairs), and
// never installed with WaitForVcs off.
TEST(AssetRepairs, TheWatchersHoldAsksWhetherAProviderRewritesTheTreeOnlyWhileTheRepairsExist)
{
	CRepairTree tree("Запит сторожа");
	SFileWatcherSettings settings;
	settings.SettleMs = 300u;   // past VcsPollMs: a new file is still pending when the query is next asked
	settings.VcsSettleMs = 50u;
	const auto run = [&] (bool bWaitForVcs)
	{
		CFileWatcherService watcher(settings);
		CRig rig(tree, [&] (SLifecycleDesc& Lifecycle, SAssetRegistryDesc& Desc)
		{
			Lifecycle.Settings.bWaitForVcs = bWaitForVcs;
			Desc.Watcher = &watcher;
		});
		for (const SMount& mount : rig.Desc.Mounts->GetMounts())
		{
			watcher.AddMount(mount.ContentDir);
		}
		rig.Open();
		const auto pump = [&]
		{
			watcher.Pump();
			rig.Pool.PumpCompletions();
			if (rig.Registry != nullptr)
			{
				rig.Registry->Pump();
			}
		};
		rig.Vcs.SetBusy(true, true);
		const FString name = FString::Format("{}.png", bWaitForVcs ? "wait" : "nowait");
		tree.WritePng(name);
		if (!bWaitForVcs)
		{
			EXPECT_TRUE(test::WaitUntil([&]
			{
				pump();
				return FindStoredFile(rig.View(), P(name)).has_value();
			})) << "with WaitForVcs off the watcher does not hold for a rewriting VCS";
			EXPECT_FALSE(watcher.GetStats().bHolding);
			rig.Registry->ShutDown();
			rig.Registry.reset();
			return;
		}
		ASSERT_TRUE(test::WaitUntil([&]
		{
			pump();
			return watcher.GetStats().bHolding;
		})) << "held while the provider rewrites the tree";
		rig.Vcs.SetBusy(false, false);
		ASSERT_TRUE(test::WaitUntil([&]
		{
			pump();
			return !watcher.GetStats().bHolding;
		})) << "and no longer once it does not";
		ASSERT_TRUE(test::WaitUntil([&]
		{
			pump();
			return FindStoredFile(rig.View(), P(name)).has_value();
		}));

		rig.Vcs.SetBusy(true, true);
		tree.WritePng(FString::Format("again-{}", name), 5u);
		ASSERT_TRUE(test::WaitUntil([&]
		{
			pump();
			return watcher.GetStats().bHolding;
		}));
		rig.Registry->ShutDown();
		EXPECT_TRUE(test::WaitUntil([&]
		{
			watcher.Pump();
			return !watcher.GetStats().bHolding;
		})) << "the provider still rewrites, but nothing asks it any more";
		rig.Registry.reset();
	};
	run(true);
	run(false);
}

// Only the VCS of a mount the repair writes holds it (edit [56]): /Engine, read-only to a project's writer, may sit in
// another checkout that is mid-rebase (busy for as long as the rebase is open, §12.9), and its project's new file
// still gets its meta.
TEST(AssetRepairs, ABusyProviderOfAMountThisProcessDoesNotRepairHoldsNothing)
{
	CRepairTree tree("Чужий рушій");
	tree.WritePng("a.png");
	CRecordingVcsProvider engineVcs;
	CRig rig(tree, [&engineVcs] (SLifecycleDesc& Lifecycle, SAssetRegistryDesc&)
	{
		Lifecycle.Providers.emplace_back(EngineMountId, &engineVcs);
	});
	rig.Open();
	engineVcs.SetBusy(true);
	rig.Settle();
	rig.Settle(1600u);
	EXPECT_EQ(tree.MetaGuid("a.png"), DerivedGuid(P("a.png")))
		<< "the busy provider is /Engine's, which this process does not write";
	EXPECT_TRUE(engineVcs.GetWriteCalls().empty());
}

TEST(AssetRepairs, WaitForVcsOffIgnoresABusyProvider)
{
	CRepairTree tree("Без очікування");
	tree.WritePng("a.png");
	CRig rig(tree, [] (SLifecycleDesc& Lifecycle, SAssetRegistryDesc&) { Lifecycle.Settings.bWaitForVcs = false; });
	rig.Open();
	rig.Vcs.SetBusy(true);
	rig.Settle();
	rig.Settle(1600u);
	EXPECT_EQ(tree.MetaGuid("a.png"), DerivedGuid(P("a.png")))
		<< "with WaitForVcs off, repairs wait only for their own delays";
}

// ---------------- Copies, moves, deletes ----------------


namespace
{
// Pack/Rock.png's meta remaps its material to Pack/Skin.png (SubAssets.Remap), as an extracted material would be.
void WritePack (const CRepairTree& Tree)
{
	Tree.WritePng("Pack/Rock.png", 4u);
	Tree.WriteMeta(
		"Pack/Rock.png",
		MetaText(GuidA, FString::Format("SubAssets:\n  Remap:\n    \"material:Skin\": {{ $asset: {} }}\n", GuidB)));
	Tree.WritePng("Pack/Skin.png", 5u);
	Tree.WriteMeta("Pack/Skin.png", MetaText(GuidB));
}

void CopyPack (const CRepairTree& Tree)
{
	std::error_code ec;
	std::filesystem::copy(Tree.Abs("Pack"), Tree.Abs("Pack2"), std::filesystem::copy_options::recursive, ec);
	ASSERT_FALSE(ec) << ec.message();
}

[[nodiscard]] FString RemapTarget (const SAssetMeta& Meta)
{
	return FString(Meta.SubAssets.GetRoot().Find("Remap").FindChild("material:Skin").FindChild("$asset").GetText());
}
}


TEST(AssetRepairs, AFolderCopyReGuidsTheCopiesInOneOpAndTheCopyReferencesOnlyTheCopy)
{
	CRepairTree tree("Копія теки");
	WritePack(tree);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	CopyPack(tree);
	rig.Scan("/Project/Pack2");
	rig.Settle();
	EXPECT_EQ(tree.MetaGuid("Pack2/Rock.png"), MakeGuid(GuidA)) << "not before the batch has settled";
	rig.Settle(1600u);

	// The originals win (the smallest folded path: nothing is committed under the recording provider).
	EXPECT_EQ(tree.MetaGuid("Pack/Rock.png"), MakeGuid(GuidA));
	EXPECT_EQ(tree.MetaGuid("Pack/Skin.png"), MakeGuid(GuidB));
	const SGuid rock = MakeDedupeGuid(Salt, MakeGuid(GuidA), P("Pack2/Rock.png"));
	const SGuid skin = MakeDedupeGuid(Salt, MakeGuid(GuidB), P("Pack2/Skin.png"));
	const std::optional<SAssetMeta> copied = tree.ReadMeta("Pack2/Rock.png");
	ASSERT_TRUE(copied.has_value());
	EXPECT_EQ(copied->Guid, rock);
	EXPECT_EQ(RemapTarget(*copied), skin.ToString()) << "the copy references the copy";
	EXPECT_EQ(RemapTarget(*tree.ReadMeta("Pack/Rock.png")), FString(GuidB)) << "the original keeps its reference";
	EXPECT_EQ(tree.MetaGuid("Pack2/Skin.png"), skin);
	EXPECT_EQ(rig.GuidAt(P("Pack2/Rock.png")), rock);
	EXPECT_EQ(rig.GuidAt(P("Pack/Rock.png")), MakeGuid(GuidA));

	// One op: one CheckOut of both losers' pairs, nothing moved or deleted.
	const std::vector<CRecordingVcsProvider::SCall> writes = rig.Vcs.GetWriteCalls();
	ASSERT_EQ(writes.size(), 1u);
	EXPECT_EQ(writes[0].Name, "CheckOut");
	EXPECT_EQ(writes[0].Files.size(), 4u);
	EXPECT_EQ(rig.Registry->GetCounters().RepairsApplied, 2u);
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
	EXPECT_FALSE(rig.View().FindTombstone(MakeGuid(GuidA)).has_value()) << "a live GUID gets no tombstone";
}

// The same while an original is away for a moment as the copies would get their GUIDs: a program saves it, or git writes it anew.
TEST(AssetRepairs, AFolderCopyWaitsForAnOriginalThatIsGoneForAMoment)
{
	CRepairTree tree("Копія під час збереження");
	WritePack(tree);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	CopyPack(tree);
	rig.Scan("/Project/Pack2");
	rig.Settle();
	const std::optional<std::vector<uint8>> skinBytes = platform::ReadFileBytes(tree.Abs("Pack/Skin.png"));
	ASSERT_TRUE(skinBytes.has_value());
	tree.Remove("Pack/Skin.png");
	rig.Scan();
	rig.Settle(1600u);
	EXPECT_EQ(tree.MetaGuid("Pack2/Rock.png"), MakeGuid(GuidA)) << "it would go on naming the original";
	ASSERT_TRUE(platform::WriteFileBytes(tree.Abs("Pack/Skin.png"), *skinBytes));
	rig.Scan();
	rig.Settle(100u);
	rig.Settle(1600u);
	const SGuid skin = MakeDedupeGuid(Salt, MakeGuid(GuidB), P("Pack2/Skin.png"));
	EXPECT_EQ(tree.MetaGuid("Pack/Skin.png"), MakeGuid(GuidB));
	EXPECT_EQ(tree.MetaGuid("Pack2/Skin.png"), skin);
	EXPECT_EQ(tree.MetaGuid("Pack2/Rock.png"), MakeDedupeGuid(Salt, MakeGuid(GuidA), P("Pack2/Rock.png")));
	EXPECT_EQ(RemapTarget(*tree.ReadMeta("Pack2/Rock.png")), skin.ToString()) << "the copy references the copy";
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
}

// A material's `base:` is a reference like any other (M7 decision 14), so a folder copy's dedupe remaps it with the copies'
// map: the copied child's base names the copied base, the original child keeps the original, and only that GUID changes
// (the hint stays as read: `fix-hints` refreshes it).
TEST(AssetRepairs, AFolderCopysDedupeRemapsAMaterialsBaseToTheCopiedBase)
{
	CRepairTree tree("Копія основи");
	tree.WriteProjectContent("Mats/Base.frt", "$type: frt.Material\n$version: 4\nroughness: 0.5\n");
	tree.WriteMeta("Mats/Base.frt", MetaText(GuidA));
	const FString child = FString::Format(
		"$type: frt.Material\n$version: 4\nbase: {{ $asset: {}, path: /Project/Mats/Base.frt }}\nmetallic: 1\n", GuidA);
	tree.WriteProjectContent("Mats/Child.frt", child);
	tree.WriteMeta("Mats/Child.frt", MetaText(GuidB));
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	std::error_code ec;
	std::filesystem::copy(tree.Abs("Mats"), tree.Abs("Mats2"), std::filesystem::copy_options::recursive, ec);
	ASSERT_FALSE(ec) << ec.message();
	rig.Scan("/Project/Mats2");
	rig.Settle();
	rig.Settle(1600u);

	const SGuid base = MakeDedupeGuid(Salt, MakeGuid(GuidA), P("Mats2/Base.frt"));
	const SGuid copiedChild = MakeDedupeGuid(Salt, MakeGuid(GuidB), P("Mats2/Child.frt"));
	EXPECT_EQ(tree.MetaGuid("Mats/Base.frt"), MakeGuid(GuidA));
	EXPECT_EQ(tree.MetaGuid("Mats2/Base.frt"), base);
	EXPECT_EQ(tree.MetaGuid("Mats2/Child.frt"), copiedChild);
	EXPECT_EQ(tree.Read("Mats2/Child.frt"), child.Replace(GuidA, base.ToString()))
		<< "the copy's base names the copied base";
	EXPECT_EQ(tree.Read("Mats/Child.frt"), child) << "the original keeps its base";
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
}

// The redirects belong to the GUID the winner keeps: a copy that sorts first ("Pack - Copy" before "Pack") must not take
// them, or every lookup through the alias or the old path would answer the copy. A copied referrer of the alias (Skin's
// Remap names C, an alias of Rock) references the copy of Rock.
TEST(AssetRepairs, ADedupeLoserGivesItsAliasesAndFormerPathsToTheWinner)
{
	CRepairTree tree("Перенаправлення");
	constexpr FStringLiteral GuidC = "9a0b1c2d3e4f40518293a4b5c6d7e8f9";
	tree.WritePng("Pack/Rock.png", 4u);
	tree.WriteMeta(
		"Pack/Rock.png",
		MetaText(GuidA, FString::Format("Aliases: [ {} ]\nFormerPaths: [ /Project/Old/Rock.png ]\n", GuidC)));
	tree.WritePng("Pack/Skin.png", 5u);
	tree.WriteMeta(
		"Pack/Skin.png",
		MetaText(GuidB, FString::Format("SubAssets:\n  Remap:\n    \"material:Skin\": {{ $asset: {} }}\n", GuidC)));
	CRig rig(tree);
	rig.Open();
	const FString committed[] = { tree.Vcs("Pack/Rock.png.meta"), tree.Vcs("Pack/Skin.png.meta") };
	rig.Vcs.SetCommitted(committed);
	rig.Settle();
	std::error_code ec;
	std::filesystem::copy(tree.Abs("Pack"), tree.Abs("Pack - Copy"), std::filesystem::copy_options::recursive, ec);
	ASSERT_FALSE(ec) << ec.message();
	rig.Scan("/Project/Pack - Copy");
	rig.Settle();
	rig.Settle(1600u);
	rig.Settle(100u);

	EXPECT_EQ(tree.MetaGuid("Pack/Rock.png"), MakeGuid(GuidA)) << "the committed original wins";
	const std::optional<SAssetMeta> copy = tree.ReadMeta("Pack - Copy/Rock.png");
	ASSERT_TRUE(copy.has_value());
	const SGuid rockCopy = MakeDedupeGuid(Salt, MakeGuid(GuidA), P("Pack - Copy/Rock.png"));
	EXPECT_EQ(copy->Guid, rockCopy);
	EXPECT_TRUE(copy->Aliases.empty());
	EXPECT_TRUE(copy->FormerPaths.empty());
	EXPECT_TRUE(copy->FormerNames.empty());
	EXPECT_EQ(tree.ReadMeta("Pack/Rock.png")->Aliases, std::vector<SGuid> { MakeGuid(GuidC) })
		<< "the winner keeps them";
	EXPECT_EQ(RemapTarget(*tree.ReadMeta("Pack - Copy/Skin.png")), rockCopy.ToString())
		<< "the copied referrer references the copy";
	EXPECT_EQ(RemapTarget(*tree.ReadMeta("Pack/Skin.png")), FString(GuidC));

	const std::optional<SRecordId> original = rig.View().FindByPath(P("Pack/Rock.png"));
	ASSERT_TRUE(original.has_value());
	EXPECT_EQ(rig.View().Find(SAssetId { MakeGuid(GuidC), 0u }), original) << "the alias answers the original";
	EXPECT_EQ(rig.View().FindByPath("/Project/Old/Rock.png"), original) << "the former path answers the original";
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
}

TEST(AssetRepairs, AnExplorerMovePairsTheOrphanMetaByFileIdAndMovesIt)
{
	CRepairTree tree("Переміщення");
	tree.WritePng("Textures/a.png");
	const FString metaText = MetaText(GuidA, "Labels:\n  - Rock\n");
	tree.WriteMeta("Textures/a.png", metaText);
	CRig rig(tree);
	rig.Open();
	rig.Settle();

	tree.Rename("Textures/a.png", "Moved/a.png");
	rig.Scan();
	rig.Settle();
	EXPECT_TRUE(rig.Problems(Meta002).empty()) << "the new file still in its delay holds the orphan's report";
	rig.Settle(1600u);
	EXPECT_FALSE(tree.Exists("Textures/a.png.meta"));
	EXPECT_EQ(tree.Read("Moved/a.png.meta"), metaText) << "moved, not rewritten";
	EXPECT_EQ(rig.GuidAt(P("Moved/a.png")), MakeGuid(GuidA));
	EXPECT_FALSE(rig.View().FindTombstone(MakeGuid(GuidA)).has_value());
	const std::vector<CRecordingVcsProvider::SCall> writes = rig.Vcs.GetWriteCalls();
	ASSERT_EQ(writes.size(), 1u);
	EXPECT_EQ(writes[0].Name, "Move");
	EXPECT_EQ(
		writes[0].Files, (std::vector<FString> { tree.Vcs("Textures/a.png.meta"), tree.Vcs("Moved/a.png.meta") }));
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
}

TEST(AssetRepairs, ADeleteThenRestoreOfAPairKeepsItsIdentityAndClearsItsTombstone)
{
	CRepairTree tree("Видалити й повернути");
	tree.WritePng("a.png");
	tree.WriteMeta("a.png", MetaText(GuidA));
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	const std::filesystem::path bin = tree.Tree.Root / "Кошик";
	std::error_code ec;
	std::filesystem::create_directories(bin, ec);
	std::filesystem::rename(tree.Abs("a.png"), bin / "a.png", ec);
	std::filesystem::rename(tree.Abs("a.png.meta"), bin / "a.png.meta", ec);
	rig.Scan();
	rig.Settle();
	EXPECT_TRUE(rig.View().FindTombstone(MakeGuid(GuidA)).has_value());
	rig.Settle(3000u);

	std::filesystem::rename(bin / "a.png", tree.Abs("a.png"), ec);
	std::filesystem::rename(bin / "a.png.meta", tree.Abs("a.png.meta"), ec);
	rig.Scan();
	rig.Settle();
	rig.Settle(3000u);
	EXPECT_EQ(rig.GuidAt(P("a.png")), MakeGuid(GuidA));
	EXPECT_EQ(rig.StateOf(P("a.png")), EMetaState::Paired);
	EXPECT_FALSE(rig.View().FindTombstone(MakeGuid(GuidA)).has_value());
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
}

TEST(AssetRepairs, ALostMetaIsRestoredByteForByteFromItsVerifiedCopyAfterTheGrace)
{
	CRepairTree tree("Втрачений");
	tree.WritePng("a.png");
	const FString metaText = MetaText(GuidA, "Labels:\n  - Камінь\n");
	tree.WriteMeta("a.png", metaText);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	tree.Remove("a.png.meta");
	rig.Scan();
	rig.Settle();
	EXPECT_FALSE(tree.Exists("a.png.meta")) << "a VCS sync may put it back";
	rig.Settle(1100u);
	EXPECT_EQ(tree.Read("a.png.meta"), metaText);
	EXPECT_EQ(rig.GuidAt(P("a.png")), MakeGuid(GuidA));
	EXPECT_EQ(rig.StateOf(P("a.png")), EMetaState::Paired);
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
}

// ---------------- Each default-on switch off, end to end ----------------

TEST(AssetRepairs, AutoRepairMetasOffStopsANewFileAtMeta001WithAFixItThatCreatesTheMeta)
{
	CRepairTree tree("Без ремонту");
	WriteSafety(tree, "AutoRepairMetas");
	tree.WritePng("Textures/a.png");
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	rig.Settle(1600u);
	EXPECT_FALSE(tree.Exists("Textures/a.png.meta"));
	const std::vector<SDiagnostic> meta001 = rig.Problems(Meta001);
	ASSERT_EQ(meta001.size(), 1u) << rig.DescribeProblems().CStr();
	EXPECT_EQ(meta001[0].Severity, ESeverity::Error);
	EXPECT_EQ(meta001[0].Subject, P("Textures/a.png"));
	EXPECT_EQ(meta001[0].File, "Content/Textures/a.png");
	const std::vector<SLifecycleAction> fixIts = rig.Repairs().GetFixIts(meta001[0]);
	ASSERT_EQ(fixIts.size(), 1u);
	EXPECT_EQ(fixIts[0].Kind, ELifecycleAction::CreateMeta);

	const SRepairReport report = ApplyRepairs(*rig.Registry, { &fixIts[0], 1u });
	EXPECT_EQ(report.Applied, 1u);
	EXPECT_EQ(tree.MetaGuid("Textures/a.png"), DerivedGuid(P("Textures/a.png")));
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
}

// The problems panel asks for each of its lines, and the lifecycle may offer as many repairs as there are lines: thousands
// after a pull. Counted, for a time would say nothing here: each repair is read once for all the answers and once for its own.
TEST(AssetRepairs, TheFixItsOfManyProblemsAreFoundWithoutReadingAllOfThemForEach)
{
	CRepairTree tree("Багато");
	WriteSafety(tree, "AutoRepairMetas");
	constexpr uint32 kFiles = 40u;
	for (uint32 i = 0u; i < kFiles; ++i)
	{
		tree.WritePng(FString::Format("Ґанок {}.png", i), 10u + i);
	}
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	rig.Settle(1600u);
	const std::vector<SDiagnostic> problems = rig.Problems(Meta001);
	ASSERT_EQ(problems.size(), kFiles) << rig.DescribeProblems().CStr();
	for (const SDiagnostic& problem : problems)
	{
		const std::vector<SLifecycleAction> fixIts = rig.Repairs().GetFixIts(problem);
		ASSERT_EQ(fixIts.size(), 1u);
		EXPECT_EQ(fixIts[0].Path, problem.Subject);
		SDiagnostic other = problem;
		other.Subject = GetMetaPath(problem.Subject).FoldCase();
		EXPECT_EQ(rig.Repairs().GetFixIts(other).size(), 1u) << "its meta, in another spelling";
	}
	EXPECT_LE(rig.Repairs().GetStats().ActionsRead, 3u * kFiles);

	// The next run offers others, and each is found among them.
	tree.Remove(problems[0].Subject.View().RightChop(FStringView("/Project/").Len()));
	rig.Scan();
	rig.Settle(1600u);
	EXPECT_TRUE(rig.Repairs().GetFixIts(problems[0]).empty());
	EXPECT_EQ(rig.Repairs().GetFixIts(problems[1]).size(), 1u);
}

TEST(AssetRepairs, DerivedAutoGuidsOffMintsRandomGuidsAndStillRemapsACopiedFolderToItsCopies)
{
	CRepairTree tree("Випадкові");
	WriteSafety(tree, "DerivedAutoGuids");
	tree.WritePng("New.png", 7u);
	WritePack(tree);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	CopyPack(tree);
	rig.Scan("/Project/Pack2");
	rig.Settle();
	rig.Settle(1600u);

	const SGuid created = tree.MetaGuid("New.png");
	EXPECT_TRUE(created.IsValid());
	EXPECT_NE(created, DerivedGuid(P("New.png"), 7u));
	const std::optional<SAssetMeta> rock = tree.ReadMeta("Pack2/Rock.png");
	ASSERT_TRUE(rock.has_value());
	const SGuid skin = tree.MetaGuid("Pack2/Skin.png");
	EXPECT_NE(rock->Guid, MakeGuid(GuidA));
	EXPECT_NE(rock->Guid, MakeDedupeGuid(Salt, MakeGuid(GuidA), P("Pack2/Rock.png")));
	EXPECT_NE(skin, MakeGuid(GuidB));
	EXPECT_NE(skin, MakeDedupeGuid(Salt, MakeGuid(GuidB), P("Pack2/Skin.png")));
	EXPECT_EQ(RemapTarget(*rock), skin.ToString()) << "the stand-in replaced by the GUID minted for Skin";
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
}

TEST(AssetRepairs, AutoResolveDuplicatesOffReportsMeta003WithReGuidFixItsAppliedAsASet)
{
	CRepairTree tree("Без дедуплікації");
	WriteSafety(tree, "AutoResolveDuplicates");
	WritePack(tree);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	CopyPack(tree);
	rig.Scan("/Project/Pack2");
	rig.Settle();
	rig.Settle(1600u);
	EXPECT_EQ(tree.MetaGuid("Pack2/Rock.png"), MakeGuid(GuidA));
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
	const std::vector<SDiagnostic> meta003 = rig.Problems(Meta003);
	ASSERT_EQ(meta003.size(), 2u) << rig.DescribeProblems().CStr();
	const auto rockProblem = std::find_if(
		meta003.begin(), meta003.end(),
		[] (const SDiagnostic& Problem) { return Problem.Subject == P("Pack2/Rock.png"); });
	ASSERT_NE(rockProblem, meta003.end());
	const std::vector<SLifecycleAction> fixIts = rig.Repairs().GetFixIts(*rockProblem);
	ASSERT_EQ(fixIts.size(), 1u);
	EXPECT_EQ(fixIts[0].Kind, ELifecycleAction::ReGuid);

	const SRepairReport report = ApplyRepairs(*rig.Registry, { &fixIts[0], 1u });
	EXPECT_EQ(report.Applied, 2u) << "both losers, so the copy's reference follows";
	const std::optional<SAssetMeta> rock = tree.ReadMeta("Pack2/Rock.png");
	ASSERT_TRUE(rock.has_value());
	EXPECT_EQ(rock->Guid, MakeDedupeGuid(Salt, MakeGuid(GuidA), P("Pack2/Rock.png")));
	EXPECT_EQ(RemapTarget(*rock), tree.MetaGuid("Pack2/Skin.png").ToString());
	EXPECT_TRUE(rig.Problems(Meta003).empty()) << rig.DescribeProblems().CStr();
}

TEST(AssetRepairs, OrphanPairingOffKeepsAMovedFileInMissingMetaWithARelinkFixItAndNeverMintsAnIdentity)
{
	CRepairTree tree("Без пар");
	WriteSafety(tree, "OrphanPairing");
	tree.WritePng("Textures/a.png");
	tree.WriteMeta("Textures/a.png", MetaText(GuidA));
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	tree.Rename("Textures/a.png", "Moved/a.png");
	rig.Scan();
	rig.Settle();
	rig.Settle(1600u);
	rig.Settle(10000u);
	EXPECT_FALSE(tree.Exists("Moved/a.png.meta"));
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
	EXPECT_EQ(rig.StateOf(P("Moved/a.png")), EMetaState::MissingMeta);
	const std::vector<SDiagnostic> meta008 = rig.Problems(Meta008);
	ASSERT_EQ(meta008.size(), 1u) << rig.DescribeProblems().CStr();
	const std::vector<SLifecycleAction> fixIts = rig.Repairs().GetFixIts(meta008[0]);
	ASSERT_FALSE(fixIts.empty());
	EXPECT_EQ(fixIts[0].Kind, ELifecycleAction::MoveMeta);
	EXPECT_EQ(fixIts[0].Path, P("Textures/a.png.meta"));

	EXPECT_EQ(ApplyRepairs(*rig.Registry, { &fixIts[0], 1u }).Applied, 1u);
	EXPECT_EQ(tree.MetaGuid("Moved/a.png"), MakeGuid(GuidA));
	EXPECT_EQ(rig.GuidAt(P("Moved/a.png")), MakeGuid(GuidA));
	EXPECT_TRUE(rig.Problems(Meta008).empty()) << rig.DescribeProblems().CStr();
}

// What a person presses may have been offered a while ago: the file that the meta was of may be back, or the meta another one's.
TEST(AssetRepairs, AnOfferedRelinkIsRefusedOnceTheMetaIsNoOrphanOrAnotherOne)
{
	for (const bool bBack : { true, false })
	{
		SCOPED_TRACE(bBack ? "its file is back" : "it has another GUID");
		CRepairTree tree("Запізнілий зв'язок");
		WriteSafety(tree, "OrphanPairing");
		tree.WritePng("Textures/a.png");
		tree.WriteMeta("Textures/a.png", MetaText(GuidA));
		CRig rig(tree);
		rig.Open();
		rig.Settle();
		tree.Rename("Textures/a.png", "Moved/a.png");
		rig.Scan();
		rig.Settle();
		rig.Settle(1600u);
		rig.Settle(10000u);
		const std::vector<SDiagnostic> meta008 = rig.Problems(Meta008);
		ASSERT_EQ(meta008.size(), 1u) << rig.DescribeProblems().CStr();
		const std::vector<SLifecycleAction> fixIts = rig.Repairs().GetFixIts(meta008[0]);
		ASSERT_FALSE(fixIts.empty());
		ASSERT_EQ(fixIts[0].Kind, ELifecycleAction::MoveMeta);
		if (bBack)
		{
			tree.WritePng("Textures/a.png");
		}
		else
		{
			tree.WriteMeta("Textures/a.png", MetaText(GuidB));
		}

		const FString meta = tree.Read("Textures/a.png.meta");
		const SRepairReport report = ApplyRepairs(*rig.Registry, { &fixIts[0], 1u });
		EXPECT_EQ(report.Applied, 0u);
		EXPECT_TRUE(std::any_of(report.Problems.begin(), report.Problems.end(), [] (const SDiagnostic& Problem)
		{
			return Problem.Message.Contains("left as it is");
		})) << test::rules::DescribeDiagnostics(report.Problems).CStr();
		EXPECT_FALSE(tree.Exists("Moved/a.png.meta"));
		EXPECT_EQ(tree.Read("Textures/a.png.meta"), meta);
	}
}

TEST(AssetRepairs, AMetaBesideAnExcludedCopyIsNoDuplicateAndTheAssetKeepsItsGuid)
{
	CRepairTree tree("Виключена копія");
	tree.WritePng("B/Rock.png");
	tree.WriteMeta("B/Rock.png", MetaText(GuidA));
	// A copy of the pair where a rule excludes textures, at a path that sorts first: not an asset, so never the winner.
	tree.WritePng("A/Rock.png");
	tree.WriteMeta("A/Rock.png", MetaText(GuidA));
	tree.WriteProjectContent("A/Assets.yml", "FormatVersion: 1\nScan: { Exclude: [ \"*.png\" ] }\n");
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	rig.Settle(1600u);
	ASSERT_FALSE(rig.View().FindFileExact(P("A/Rock.png")).has_value()) << "excluded: no FILES row";
	ASSERT_TRUE(rig.View().FindFileExact(P("A/Rock.png.meta")).has_value());
	EXPECT_EQ(tree.MetaGuid("B/Rock.png"), MakeGuid(GuidA));
	EXPECT_EQ(rig.GuidAt(P("B/Rock.png")), MakeGuid(GuidA));
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
}

TEST(AssetRepairs, NoMetaIsCreatedWhileTheWatcherHoldsABurst)
{
	CRepairTree tree("Сплеск");
	SFileWatcherSettings settings;
	settings.SettleMs = 200u;
	settings.BurstEvents = 8u;
	settings.VcsSettleMs = 60000u;   // held for the rest of the test
	CFileWatcherService watcher(settings);
	CRig rig(tree, [&] (SLifecycleDesc&, SAssetRegistryDesc& Desc) { Desc.Watcher = &watcher; });
	for (const SMount& mount : rig.Desc.Mounts->GetMounts())
	{
		watcher.AddMount(mount.ContentDir);
		watcher.AddMount(mount.RulesFile.parent_path());
	}
	rig.Open();
	rig.Settle();
	const auto pump = [&]
	{
		watcher.Pump();
		rig.Pool.PumpCompletions();
		rig.Registry->Pump();
	};

	// a.png arrives on its own; then a sync's burst starts, which the watcher holds (its meta may be in it).
	tree.WritePng("a.png");
	ASSERT_TRUE(test::WaitUntil([&]
	{
		pump();
		return FindStoredFile(rig.View(), P("a.png")).has_value();
	}));
	rig.Settle();
	for (uint32 i = 0u; i < 12u; ++i)
	{
		tree.WritePng(FString::Format("Sync/{}.png", i), 10u + i);
	}
	ASSERT_TRUE(test::WaitUntil([&]
	{
		watcher.Pump();
		return watcher.GetStats().bHolding;
	}));
	rig.Settle(3000u);
	EXPECT_FALSE(tree.Exists("a.png.meta")) << "the tree the watcher holds back is not the final one";
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
	rig.Registry->ShutDown();
	rig.Registry.reset();
}

TEST(AssetRepairs, AFixItAppliedInALiveHostWhileTheProviderIsBusyIsStillApplied)
{
	CRepairTree tree("Виправлення наживо");
	WriteSafety(tree, "AutoRepairMetas");
	tree.WritePng("a.png");
	CRig rig(tree, [] (SLifecycleDesc& Lifecycle, SAssetRegistryDesc&) { Lifecycle.bLive = true; });
	rig.Open();
	rig.Settle();
	rig.Settle(1600u);
	const std::vector<SDiagnostic> meta001 = rig.Problems(Meta001);
	ASSERT_EQ(meta001.size(), 1u) << rig.DescribeProblems().CStr();
	const std::vector<SLifecycleAction> fixIts = rig.Repairs().GetFixIts(meta001[0]);
	ASSERT_EQ(fixIts.size(), 1u);

	// A person's fix is a command: the hold of automatic repairs does not apply to it.
	rig.Vcs.SetBusy(true);
	EXPECT_EQ(ApplyRepairs(*rig.Registry, { &fixIts[0], 1u }).Applied, 1u);
	EXPECT_EQ(tree.MetaGuid("a.png"), DerivedGuid(P("a.png")));
	rig.Vcs.SetBusy(false);
}

// A mount's Safety switch is no input of any file's row (unlike a folder's Validation:, which analyzes its files again),
// so its re-evaluation commits no row: the lifecycle must run because the rules changed.
TEST(AssetRepairs, ASafetySwitchTurnedBackOnRepairsWhatItHadStoppedThoughNoFileChanged)
{
	CRepairTree tree("Нові правила");
	WriteSafety(tree, "AutoRepairMetas");
	tree.WritePng("Textures/a.png");
	SFileWatcherSettings settings;
	settings.SettleMs = 20u;
	settings.VcsSettleMs = 30u;
	CFileWatcherService watcher(settings);
	CRig rig(tree, [&] (SLifecycleDesc&, SAssetRegistryDesc& Desc) { Desc.Watcher = &watcher; });
	for (const SMount& mount : rig.Desc.Mounts->GetMounts())
	{
		watcher.AddMount(mount.ContentDir);
		watcher.AddMount(mount.RulesFile.parent_path());
	}
	rig.Open();
	rig.Settle();
	rig.Settle(1600u);
	ASSERT_EQ(rig.Problems(Meta001).size(), 1u) << rig.DescribeProblems().CStr();

	// The rules reload and their rescan (one call) are done once the switch reads on and the registry is idle.
	tree.WriteProjectRules("FormatVersion: 1\n");
	ASSERT_TRUE(test::WaitUntil([&]
	{
		watcher.Pump();
		rig.Pool.PumpCompletions();
		rig.Registry->Pump();
		return rig.Registry->GetRules().GetSafety("Project").bAutoRepairMetas && rig.Registry->IsIdle();
	}));
	rig.Settle();
	EXPECT_EQ(tree.MetaGuid("Textures/a.png"), DerivedGuid(P("Textures/a.png")));
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
	rig.Registry->ShutDown();
	rig.Registry.reset();
}

// ---------------- Refusals and the VCS ----------------

TEST(AssetRepairs, ARefusedCheckOutStaysAProposalWithVcs002UntilAnEventOnThePath)
{
	CRepairTree tree("Відмова");
	tree.WritePng("a.png");
	CRig rig(tree);
	rig.Open();
	rig.Vcs.Refuse("CheckOut", EVcsError::LockedByOther, "held by a colleague");
	rig.Settle();
	rig.Settle(1600u);
	EXPECT_FALSE(tree.Exists("a.png.meta"));
	const std::vector<SDiagnostic> vcs002 = rig.Problems(Vcs002);
	ASSERT_EQ(vcs002.size(), 1u) << rig.DescribeProblems().CStr();
	EXPECT_EQ(vcs002[0].Subject, P("a.png"));
	EXPECT_EQ(rig.Registry->GetCounters().RepairsRefused, 1u);
	ASSERT_EQ(rig.Repairs().GetFixIts(vcs002[0]).size(), 1u);

	// Not retried on its own: a read-only file cannot spin.
	const size_t calls = rig.Vcs.GetCalls().size();
	rig.Settle(5000u);
	rig.Settle(5000u);
	EXPECT_EQ(rig.Vcs.GetCalls().size(), calls);

	// An event on the path proposes it again.
	rig.Vcs.Refuse("CheckOut", EVcsError::None);
	tree.WritePng("a.png", 6u);
	rig.Scan();
	rig.Settle();
	rig.Settle(1600u);
	EXPECT_EQ(tree.MetaGuid("a.png"), DerivedGuid(P("a.png"), 6u));
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
}


namespace
{
// A copied pack whose dedupe the VCS refused, with DerivedAutoGuids off: the losers' maps hold stand-ins only the whole set
// replaces.
void RefuseThePackCopysDedupe (CRepairTree& Tree, CRig& Rig)
{
	Rig.Vcs.Refuse("CheckOut", EVcsError::LockedByOther, "held by a colleague");
	CopyPack(Tree);
	Rig.Scan("/Project/Pack2");
	Rig.Settle();
	Rig.Settle(1600u);
	Rig.Vcs.Refuse("CheckOut", EVcsError::None);
}

void ExpectPackRemappedToItsCopies (const CRepairTree& Tree, FStringView Context)
{
	const std::optional<SAssetMeta> rock = Tree.ReadMeta("Pack2/Rock.png");
	ASSERT_TRUE(rock.has_value()) << FString(Context).CStr();
	const SGuid skin = Tree.MetaGuid("Pack2/Skin.png");
	EXPECT_NE(rock->Guid, MakeGuid(GuidA)) << FString(Context).CStr();
	EXPECT_NE(skin, MakeGuid(GuidB)) << FString(Context).CStr();
	EXPECT_EQ(RemapTarget(*rock), skin.ToString())
		<< FString(Context).CStr() << ": the GUID Skin's meta holds, never a stand-in";
}
}


TEST(AssetRepairs, ARefusedDedupeShowsVcs002OnEveryLoserAndItsFixItRetriesTheWholeSet)
{
	CRepairTree tree("Відмова набору");
	WriteSafety(tree, "DerivedAutoGuids");
	WritePack(tree);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	RefuseThePackCopysDedupe(tree, rig);
	EXPECT_EQ(tree.MetaGuid("Pack2/Rock.png"), MakeGuid(GuidA));
	const std::vector<SDiagnostic> vcs002 = rig.Problems(Vcs002);
	ASSERT_EQ(vcs002.size(), 2u) << rig.DescribeProblems().CStr();
	for (const FStringView subject : { "Pack2/Rock.png", "Pack2/Skin.png" })
	{
		const auto found = std::find_if(
			vcs002.begin(), vcs002.end(), [&] (const SDiagnostic& Problem) { return Problem.Subject == P(subject); });
		ASSERT_NE(found, vcs002.end()) << FString(subject).CStr();
		EXPECT_FALSE(found->File.IsEmpty());
		EXPECT_FALSE(rig.Repairs().GetFixIts(*found).empty()) << FString(subject).CStr();
	}

	const auto skinProblem = std::find_if(
		vcs002.begin(), vcs002.end(),
		[] (const SDiagnostic& Problem) { return Problem.Subject == P("Pack2/Skin.png"); });
	const std::vector<SLifecycleAction> fixIts = rig.Repairs().GetFixIts(*skinProblem);
	ASSERT_EQ(fixIts.size(), 1u);
	const uint64 applied = rig.Registry->GetCounters().RepairsApplied;
	const SRepairReport fixed = ApplyRepairs(*rig.Registry, fixIts);
	EXPECT_EQ(fixed.Applied, 2u) << "both losers, as one op";
	EXPECT_EQ(rig.Registry->GetCounters().RepairsApplied, applied + 2u);
	ExpectPackRemappedToItsCopies(tree, "fixed");
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
}

// An event on one loser ends the refusal of its whole set: proposed alone, it would be re-GUIDed with a map naming a
// stand-in for the other loser that no meta will ever hold.
TEST(AssetRepairs, AnEventOnOneLoserOfARefusedDedupeProposesTheWholeSetAgain)
{
	CRepairTree tree("Подія набору");
	WriteSafety(tree, "DerivedAutoGuids");
	WritePack(tree);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	RefuseThePackCopysDedupe(tree, rig);
	ASSERT_EQ(rig.Problems(Vcs002).size(), 2u) << rig.DescribeProblems().CStr();

	tree.WritePng("Pack2/Rock.png", 4u);   // an event on Rock's copy only
	rig.Scan("/Project/Pack2");
	rig.Settle();
	rig.Settle(1600u);
	ExpectPackRemappedToItsCopies(tree, "after the event");
	EXPECT_TRUE(rig.Problems(Vcs002).empty()) << rig.DescribeProblems().CStr();
}


namespace
{
void SetReadOnly (const std::filesystem::path& File, bool bReadOnly)
{
	const std::filesystem::perms write = std::filesystem::perms::owner_write | std::filesystem::perms::group_write
		| std::filesystem::perms::others_write;
	std::filesystem::permissions(
		File, write, bReadOnly ? std::filesystem::perm_options::remove : std::filesystem::perm_options::add);
}
}


TEST(AssetRepairs, AReadOnlySourceGetsMeta001AndNoMetaAndItsFixItEndsInVcs002KeepingTheAttribute)
{
	CRepairTree tree("Лише читання");
	tree.WritePng("a.png");
	SetReadOnly(tree.Abs("a.png"), true);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	rig.Settle(1600u);
	(void)rig.Repairs().RunNow(SRepairOptions {});
	EXPECT_FALSE(tree.Exists("a.png.meta"));
	const std::vector<SDiagnostic> meta001 = rig.Problems(Meta001);
	ASSERT_EQ(meta001.size(), 1u) << rig.DescribeProblems().CStr();
	EXPECT_TRUE(meta001[0].Message.Contains("read-only")) << meta001[0].Message.CStr();

	const std::vector<SLifecycleAction> fixIts = rig.Repairs().GetFixIts(meta001[0]);
	ASSERT_EQ(fixIts.size(), 1u);
	const SRepairReport report = ApplyRepairs(*rig.Registry, fixIts);
	EXPECT_EQ(report.Refused, 1u);
	EXPECT_TRUE(std::any_of(
		report.Problems.begin(), report.Problems.end(),
		[] (const SDiagnostic& Problem) { return Problem.Code == Vcs002; }));
	EXPECT_FALSE(tree.Exists("a.png.meta")) << "the providers refuse a read-only file, and so does the recording one";
	EXPECT_TRUE(platform::Stat(tree.Abs("a.png"))->bReadOnly);
	SetReadOnly(tree.Abs("a.png"), false);
}

TEST(AssetRepairs, AReadOnlyMetaInAnotherCaseIsReportedAndNotRenamed)
{
	CRepairTree tree("Регістр лише читання");
	tree.WritePng("a.png");
	tree.WriteProjectContent("a.PNG.meta", MetaText(GuidA));
	SetReadOnly(tree.Abs("a.PNG.meta"), true);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	rig.Settle(1100u);
	bool bOld = false;
	platform::EnumerateDirectory(
		tree.Tree.ProjectContent(),
		[&] (const platform::SDirectoryEntry& Entry) { bOld = bOld || Entry.Name == FStringView("a.PNG.meta"); });
	EXPECT_TRUE(bOld) << "a read-only meta is not renamed";
	EXPECT_EQ(rig.Problems(Meta006).size(), 1u) << rig.DescribeProblems().CStr();
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
	SetReadOnly(tree.Abs("a.PNG.meta"), false);
}

// RunNow's report says what became of each planned action (GetRepairOutcome), so that `fix` never prints a refused repair
// as made: a dry run's plan was not run, a refused CheckOut's action was refused (and nothing written), and the same
// action, proposed again after an event on its path, was applied.
TEST(AssetRepairs, RunNowsReportSaysWhetherEachPlannedRepairWasAppliedRefusedOrNotRun)
{
	CRepairTree tree("Підсумок");
	tree.WritePng("a.png");
	CRig rig(tree);
	rig.Open();
	SRepairOptions dryRun;
	dryRun.bDryRun = true;
	const SRepairReport planned = rig.Repairs().RunNow(dryRun);
	ASSERT_EQ(planned.Planned.size(), 1u);
	EXPECT_EQ(GetRepairOutcome(planned, planned.Planned[0]), ERepairOutcome::NotRun);

	rig.Vcs.Refuse("CheckOut", EVcsError::LockedByOther, "held by a colleague");
	const SRepairReport refused = rig.Repairs().RunNow(SRepairOptions {});
	ASSERT_EQ(refused.Planned.size(), 1u);
	EXPECT_EQ(refused.Applied, 0u);
	EXPECT_EQ(refused.Refused, 1u);
	EXPECT_EQ(GetRepairOutcome(refused, refused.Planned[0]), ERepairOutcome::Refused);
	EXPECT_EQ(DescribeRefusal(refused, refused.Planned[0]), "VCS002");
	EXPECT_FALSE(tree.Exists("a.png.meta"));

	rig.Vcs.Refuse("CheckOut", EVcsError::None);
	tree.WritePng("a.png", 6u);
	rig.Scan();
	const SRepairReport applied = rig.Repairs().RunNow(SRepairOptions {});
	ASSERT_EQ(applied.Planned.size(), 1u);
	EXPECT_EQ(applied.Applied, 1u);
	EXPECT_EQ(GetRepairOutcome(applied, applied.Planned[0]), ERepairOutcome::Applied);
	EXPECT_EQ(tree.MetaGuid("a.png"), DerivedGuid(P("a.png"), 6u));
}

// A repair the writer gives back stale (the meta arrived between its plan and its write) was neither applied nor
// refused: RunNow plans again from what is there, and the report says it was not run.
TEST(AssetRepairs, RunNowsReportSaysARepairGivenBackStaleWasNotRun)
{
	CRepairTree tree("Застарілий підсумок");
	tree.WritePng("a.png");
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	rig.Repairs().GetWriter()->SetBeforeRunForTest([&] (const SAssetOp&) { tree.WriteMeta("a.png", MetaText(GuidA)); });
	const SRepairReport report = rig.Repairs().RunNow(SRepairOptions {});
	ASSERT_EQ(report.Planned.size(), 1u);
	EXPECT_EQ(report.Applied, 0u);
	EXPECT_EQ(report.Refused, 0u);
	EXPECT_EQ(GetRepairOutcome(report, report.Planned[0]), ERepairOutcome::NotRun);
	EXPECT_EQ(tree.MetaGuid("a.png"), MakeGuid(GuidA));
}

// The same race a step later: the meta lands while the create's CheckOut waits (a sync during a p4 edit), after the
// writer's first check. The writer leaves it and the op fails stale, so the repair is not applied, not counted, and the
// meta it did not write is never VCS003 ("generated locally") though it is untracked beside a tracked source.
TEST(AssetRepairs, ARepairLeftStaleWhileItRanIsNeitherAppliedNorTakenForItsOwnMeta)
{
	CRepairTree tree("Під час ремонту");
	tree.WritePng("a.png");
	CRig rig(tree);
	rig.Vcs.SetStatus(tree.Vcs("a.png"), SVcsStatus { EVcsState::Clean, {} });
	rig.Open();
	rig.Settle();
	rig.Vcs.SetDuringNextCheckOut([&] { tree.WriteMeta("a.png", MetaText(GuidA)); });
	const SRepairReport report = rig.Repairs().RunNow(SRepairOptions {});
	ASSERT_EQ(report.Planned.size(), 1u);
	EXPECT_EQ(report.Applied, 0u);
	EXPECT_EQ(report.Refused, 0u);
	EXPECT_EQ(GetRepairOutcome(report, report.Planned[0]), ERepairOutcome::NotRun);
	EXPECT_EQ(tree.MetaGuid("a.png"), MakeGuid(GuidA));
	EXPECT_EQ(rig.Registry->GetCounters().RepairsApplied, 0u);
	EXPECT_TRUE(rig.Problems(Vcs003).empty()) << rig.DescribeProblems().CStr();
	rig.Settle(1600u);
	EXPECT_EQ(rig.GuidAt(P("a.png")), MakeGuid(GuidA));
	EXPECT_EQ(rig.Registry->GetCounters().RepairsApplied, 0u);
	EXPECT_TRUE(rig.Problems(Vcs003).empty()) << rig.DescribeProblems().CStr();
}

TEST(AssetRepairs, ARefusalGoesWithTheFolderItWasIn)
{
	CRepairTree tree("Відмова в теці");
	tree.WritePng("Sub/a.png");
	CRig rig(tree);
	rig.Open();
	rig.Vcs.Refuse("CheckOut", EVcsError::LockedByOther, "held by a colleague");
	rig.Settle();
	rig.Settle(1600u);
	ASSERT_EQ(rig.Problems(Vcs002).size(), 1u) << rig.DescribeProblems().CStr();
	std::error_code ec;
	std::filesystem::remove_all(tree.Abs("Sub"), ec);
	ASSERT_FALSE(ec) << ec.message();
	rig.Scan();
	rig.Settle();
	EXPECT_TRUE(rig.Problems(Vcs002).empty()) << rig.DescribeProblems().CStr();
	EXPECT_TRUE(rig.Repairs().GetFixIts(SDiagnostic { .Code = Vcs002, .Subject = P("Sub/a.png") }).empty());
}

TEST(AssetRepairs, AColdStartTracksTheArrivalOfFilesWithoutAMetaOnly)
{
	CRepairTree tree("Холодний старт");
	tree.WritePng("a.png");
	tree.WriteMeta("a.png", MetaText(GuidA));
	tree.WritePng("b.png", 5u);
	tree.WriteMeta("b.png", MetaText(GuidB));
	tree.WritePng("New.png", 6u);
	tree.WritePng("Z/a.png");
	tree.WriteMeta("Z/a.png", MetaText(GuidA));
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	// New.png, and the two pairs of the duplicate group; b.png's settled pair gains nothing from an arrival time.
	EXPECT_EQ(rig.Repairs().GetStats().TrackedEvents, 5u);
	EXPECT_FALSE(tree.Exists("New.png.meta"));
	EXPECT_EQ(tree.MetaGuid("Z/a.png"), MakeGuid(GuidA)) << "a duplicate group waits for its batch's delay";
	rig.Settle(1600u);
	EXPECT_EQ(tree.MetaGuid("New.png"), DerivedGuid(P("New.png"), 6u));
	EXPECT_EQ(tree.MetaGuid("Z/a.png"), MakeDedupeGuid(Salt, MakeGuid(GuidA), P("Z/a.png")));
	EXPECT_EQ(tree.MetaGuid("a.png"), MakeGuid(GuidA));
}

TEST(AssetRepairs, AMetaCreatedBesideATrackedSourceThatTheVcsDoesNotTrackIsVcs003)
{
	CRepairTree tree("Не в VCS");
	tree.WritePng("a.png");
	CRig rig(tree);
	rig.Vcs.SetStatus(tree.Vcs("a.png"), SVcsStatus { EVcsState::Clean, {} });
	rig.Open();
	rig.Settle();
	rig.Settle(1600u);
	ASSERT_TRUE(tree.Exists("a.png.meta"));
	const std::vector<SDiagnostic> vcs003 = rig.Problems(Vcs003);
	ASSERT_EQ(vcs003.size(), 1u) << rig.DescribeProblems().CStr();
	EXPECT_EQ(vcs003[0].Severity, ESeverity::Warning);
	EXPECT_EQ(vcs003[0].Subject, P("a.png"));
	EXPECT_EQ(vcs003[0].File, "Content/a.png.meta") << "File names the half to add, as validate's VCS003 does";
	EXPECT_TRUE(vcs003[0].Message.Contains("commit it"));
	rig.Settle(5000u);
	EXPECT_EQ(rig.Problems(Vcs003).size(), 1u) << "kept while the pair stands";

	tree.Remove("a.png");
	tree.Remove("a.png.meta");
	rig.Scan();
	rig.Settle();
	EXPECT_TRUE(rig.Problems(Vcs003).empty()) << rig.DescribeProblems().CStr();
}

TEST(AssetRepairs, TheMetasOfOneRoundAreAskedForTheirStatusInOneCall)
{
	CRepairTree tree("Один запит");
	tree.WritePng("a.png");
	tree.WritePng("b.png", 5u);
	tree.WritePng("c.png", 6u);
	CRig rig(tree);
	rig.Open();
	SRepairOptions createOnly;
	createOnly.Kinds = { ELifecycleAction::CreateMeta };
	EXPECT_EQ(rig.Repairs().RunNow(createOnly).Applied, 3u);
	uint32 statusCalls = 0u;
	for (const CRecordingVcsProvider::SCall& call : rig.Vcs.GetCalls())
	{
		if (call.Name == "StatusOf")
		{
			++statusCalls;
			EXPECT_EQ(call.Files.size(), 6u) << "every created pair";
		}
	}
	EXPECT_EQ(statusCalls, 1u) << "a whole-tree status per meta would be a git status per file";
}

TEST(AssetRepairs, APendingProviderDetectionHoldsEveryRepairUntilTheLastMountIsSettled)
{
	CRepairTree tree("Виявлення");
	tree.WritePng("a.png");
	CRig rig(tree, [] (SLifecycleDesc& Lifecycle, SAssetRegistryDesc&)
	{
		Lifecycle.Providers.clear();
		Lifecycle.bProvidersPending = true;
	});
	rig.Open();
	rig.Settle();
	rig.Settle(3000u);
	EXPECT_FALSE(tree.Exists("a.png.meta")) << "a duplicate or a create before detection would go by the wrong facts";
	EXPECT_EQ(rig.Repairs().GetProvider(ProjectMountId), nullptr);

	// What a live host's detection gives: None for a folder outside any repository, through a worker.
	CVcsProviderSet providers;
	bool bDetected = false;
	const MountId ids[] = { ProjectMountId };
	providers.DetectAsync(rig.Pool, *rig.Desc.Mounts, ids, "None", [&] (MountId Mount, IVcsProvider* Provider)
	{
		EXPECT_EQ(Mount, ProjectMountId);
		ASSERT_NE(Provider, nullptr);
		EXPECT_EQ(Provider->GetName(), "None");
		bDetected = true;
	});
	ASSERT_TRUE(rig.Pool.PumpUntil([&] { return bDetected; }, 30.0));
	rig.Repairs().SetProvider(EngineMountId, nullptr);
	rig.Settle(100u);
	EXPECT_FALSE(tree.Exists("a.png.meta")) << "one mount is still pending";

	// The last mount settles while a held run is in flight (a live host's start-up race): the repairs that follow still
	// go through the provider it names.
	tree.WritePng("b.png", 5u);
	rig.Scan();
	rig.Now += 100u;
	rig.Repairs().Tick(rig.Now);
	ASSERT_TRUE(rig.Repairs().IsWorking());
	rig.Repairs().SetProvider(ProjectMountId, &rig.Vcs);
	rig.Settle();
	EXPECT_EQ(tree.MetaGuid("a.png"), DerivedGuid(P("a.png")));
	EXPECT_EQ(rig.Repairs().GetProvider(ProjectMountId), &rig.Vcs);
	EXPECT_EQ(providers.Find(ProjectMountId)->GetName(), "None");
	const std::vector<CRecordingVcsProvider::SCall> writes = rig.Vcs.GetWriteCalls();
	ASSERT_EQ(writes.size(), 2u) << "the create went through the detected provider";
	EXPECT_EQ(writes[0].Name, "CheckOut");
	EXPECT_EQ(writes[0].Files, (std::vector<FString> { tree.Vcs("a.png.meta"), tree.Vcs("a.png") }));
	EXPECT_EQ(writes[1].Name, "Add");
}

TEST(AssetRepairs, AnotherProviderForAMountThatHasOneIsTheOneThatWritesFromThenOn)
{
	CRepairTree tree("Інший постачальник");
	tree.WritePng("a.png");
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	rig.Settle(1600u);
	ASSERT_TRUE(tree.Exists("a.png.meta"));
	const size_t calls = rig.Vcs.GetWriteCalls().size();
	ASSERT_NE(calls, 0u) << "the first one wrote the first meta";

	CRecordingVcsProvider other;
	rig.Repairs().SetProvider(ProjectMountId, &other);
	EXPECT_TRUE(rig.Repairs().AreProvidersSettled());
	EXPECT_EQ(rig.Repairs().GetProvider(ProjectMountId), &other);
	tree.WritePng("b.png", 5u);
	rig.Scan();
	rig.Settle();
	rig.Settle(1600u);
	EXPECT_TRUE(tree.Exists("b.png.meta"));
	EXPECT_EQ(rig.Vcs.GetWriteCalls().size(), calls) << "the first one has nothing more to do";
	EXPECT_FALSE(other.GetWriteCalls().empty()) << "the second meta was written through the other one";

	// While a run is under way: it ends with the one it began with, and the next goes through the new one.
	const size_t otherCalls = other.GetWriteCalls().size();
	tree.WritePng("c.png", 6u);
	rig.Scan();
	rig.Now += 100u;
	rig.Repairs().Tick(rig.Now);
	rig.Repairs().SetProvider(ProjectMountId, &rig.Vcs);
	rig.Settle();
	rig.Settle(1600u);
	EXPECT_TRUE(tree.Exists("c.png.meta"));
	EXPECT_EQ(other.GetWriteCalls().size() + rig.Vcs.GetWriteCalls().size(), otherCalls + calls + 2u)
		<< "a check-out and an add, by one of the two";
	EXPECT_TRUE(rig.Repairs().AreProvidersSettled());
	rig.Repairs().SetProvider(ProjectMountId, &rig.Vcs);   // the same one: nothing changes
	EXPECT_TRUE(rig.Repairs().AreProvidersSettled());
}

// ---------------- Who writes ----------------

TEST(AssetRepairs, AReadOnlyRunAndAMountTheWriterDoesNotOwnReportMeta001AndWriteNothing)
{
	CRepairTree tree("Лише читання");
	tree.WritePng("a.png");
	const std::filesystem::path engineFont = tree.Tree.EngineContent() / "Fonts" / "x.png";
	frt::test::rules::MakeDirectories(engineFont.parent_path());
	ASSERT_TRUE(platform::WriteFileBytes(engineFont, MakePng(9u)));
	{
		CRig rig(tree, [] (SLifecycleDesc& Lifecycle, SAssetRegistryDesc&) { Lifecycle.bRepairs = false; });
		rig.Open();
		rig.Settle();
		rig.Settle(1600u);
		EXPECT_FALSE(tree.Exists("a.png.meta"));
		EXPECT_EQ(rig.Problems(Meta001).size(), 2u) << rig.DescribeProblems().CStr();
		EXPECT_EQ(rig.Repairs().GetWriter(), nullptr);
		EXPECT_TRUE(rig.Vcs.GetCalls().empty());
	}
	{
		CRig rig(tree);
		rig.Open();
		rig.Settle();
		rig.Settle(1600u);
		EXPECT_TRUE(tree.Exists("a.png.meta")) << "the project's own file is repaired";
		std::error_code ec;
		EXPECT_FALSE(std::filesystem::exists(GetMetaPath(FString::FromPath(engineFont)).ToPath(), ec))
			<< "/Engine is not this writer's";
		const std::vector<SDiagnostic> meta001 = rig.Problems(Meta001);
		ASSERT_EQ(meta001.size(), 1u) << rig.DescribeProblems().CStr();
		EXPECT_EQ(meta001[0].Subject, "/Engine/Fonts/x.png");
		ASSERT_EQ(rig.Repairs().GetFixIts(meta001[0]).size(), 1u);
		(void)rig.Repairs().RunNow(SRepairOptions {});
		EXPECT_EQ(rig.Problems(Meta001).size(), 1u) << "a run of the owned mounts leaves the others' problems";
		EXPECT_EQ(rig.Repairs().GetFixIts(meta001[0]).size(), 1u) << "and their fix-its";
	}
}

TEST(AssetRepairs, RunNowHasNoDelaysAndHonoursItsKindsAndItsDryRun)
{
	CRepairTree tree("Зараз");
	tree.WritePng("a.png");
	tree.WritePng("b.png", 5u);
	tree.WriteMeta("b.png", MetaText(GuidB));
	CRig rig(tree);
	rig.Open();
	tree.Remove("b.png.meta");
	rig.Scan();

	SRepairOptions dryRun;
	dryRun.bDryRun = true;
	const SRepairReport planned = rig.Repairs().RunNow(dryRun);
	EXPECT_EQ(planned.Planned.size(), 2u);
	EXPECT_EQ(planned.Applied, 0u);
	EXPECT_FALSE(tree.Exists("a.png.meta"));
	EXPECT_FALSE(tree.Exists("b.png.meta"));

	SRepairOptions createOnly;
	createOnly.Kinds = { ELifecycleAction::CreateMeta };
	const SRepairReport created = rig.Repairs().RunNow(createOnly);
	EXPECT_EQ(created.Applied, 1u);
	EXPECT_EQ(tree.MetaGuid("a.png"), DerivedGuid(P("a.png")));
	EXPECT_FALSE(tree.Exists("b.png.meta")) << "a restore is not a CreateMeta";
	const auto lost = std::find_if(
		created.Problems.begin(), created.Problems.end(),
		[] (const SDiagnostic& Problem) { return Problem.Code == Meta008 && Problem.Subject == P("b.png"); });
	EXPECT_NE(lost, created.Problems.end()) << "a repair the run's Kinds leave out is reported, not dropped";
	ASSERT_EQ(rig.Problems(Meta008).size(), 1u) << rig.DescribeProblems().CStr();
	const std::vector<SLifecycleAction> restore = rig.Repairs().GetFixIts(rig.Problems(Meta008)[0]);
	ASSERT_EQ(restore.size(), 1u);
	EXPECT_EQ(restore[0].Kind, ELifecycleAction::RestoreMeta);

	const SRepairReport all = rig.Repairs().RunNow(SRepairOptions {});
	EXPECT_EQ(all.Applied, 1u);
	EXPECT_EQ(tree.MetaGuid("b.png"), MakeGuid(GuidB));
	EXPECT_TRUE(all.Problems.empty());
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
}

// A file a program holds open without share-read: its hash never arrives in this run. Before F5 every new file of the
// mount stayed metaless with no word of why; now only that file waits, and its META001 says why.
TEST(AssetRepairs, OneFileWhoseContentCannotBeReadIsNamedAndStopsNoOtherFilesMeta)
{
	CRepairTree tree("Не читається");
	tree.WritePng("a.png");
	tree.WritePng("b.png", 5u);
	CRig rig(tree);
	rig.Open();
	const HANDLE holder = CreateFileW(
		tree.Abs("b.png").c_str(), GENERIC_READ, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	ASSERT_NE(holder, INVALID_HANDLE_VALUE);
	const SRepairReport report = rig.Repairs().RunNow(SRepairOptions {});
	CloseHandle(holder);

	EXPECT_EQ(tree.MetaGuid("a.png"), DerivedGuid(P("a.png")));
	EXPECT_FALSE(tree.Exists("b.png.meta"));
	const auto unreadable = std::find_if(report.Problems.begin(), report.Problems.end(), [] (const SDiagnostic& Problem)
	{
		return Problem.Code == Meta001 && Problem.Subject == P("b.png") && Problem.Message.Contains("cannot be read");
	});
	EXPECT_NE(unreadable, report.Problems.end()) << rig.DescribeProblems().CStr();

	// Readable again, the next run gives it its meta.
	(void)rig.Repairs().RunNow(SRepairOptions {});
	EXPECT_EQ(tree.MetaGuid("b.png"), DerivedGuid(P("b.png"), 5u));
}

TEST(AssetRepairs, AnEngineOwnerRunRepairsEngineFilesWithTheEngineSalt)
{
	CRepairTree tree("Власник рушія");
	const std::filesystem::path font = tree.Tree.EngineContent() / "Fonts" / "x.png";
	frt::test::rules::MakeDirectories(font.parent_path());
	ASSERT_TRUE(platform::WriteFileBytes(font, MakePng(9u)));
	CRig rig(tree, [&tree] (SLifecycleDesc&, SAssetRegistryDesc& Desc)
	{
		SMountRoots roots;
		roots.EngineDir = tree.Tree.EngineDir();
		roots.EngineContentDir = tree.Tree.EngineContent();
		roots.EngineConfigDir = tree.Tree.EngineConfig();
		Desc.Mounts = std::make_shared<const CMountTable>(CMountTable::Resolve(roots, nullptr));
		Desc.Owner = EAssetRegistryOwner::Engine;
	});
	rig.Lifecycle.Providers = { { EngineMountId, &rig.Vcs } };
	rig.Open();
	rig.Settle();
	rig.Settle(1600u);
	const std::optional<std::vector<uint8>> bytes =
		platform::ReadFileBytes(GetMetaPath(FString::FromPath(font)).ToPath());
	ASSERT_TRUE(bytes.has_value());
	SMetaParseResult parsed;
	ParseMeta(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())), parsed);
	EXPECT_EQ(
		parsed.Meta.Guid, MakeCreateMetaGuid(EngineAssetSalt, "/Engine/Fonts/x.png", hash::HashContent(MakePng(9u))));
	EXPECT_EQ(rig.GuidAt("/Engine/Fonts/x.png"), parsed.Meta.Guid);
}

TEST(AssetRepairs, AMetaSpelledInAnotherCaseIsRenamedToItsSourcesCaseAfterTheGrace)
{
	CRepairTree tree("Регістр");
	tree.WritePng("a.png");
	tree.WriteProjectContent("a.PNG.meta", MetaText(GuidA));
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty()) << "a hand rename's second half is not raced";
	rig.Settle(1100u);
	bool bExact = false;
	platform::EnumerateDirectory(
		tree.Tree.ProjectContent(),
		[&] (const platform::SDirectoryEntry& Entry) { bExact = bExact || Entry.Name == FStringView("a.png.meta"); });
	EXPECT_TRUE(bExact);
	EXPECT_EQ(tree.MetaGuid("a.png"), MakeGuid(GuidA));
	const std::vector<CRecordingVcsProvider::SCall> writes = rig.Vcs.GetWriteCalls();
	ASSERT_EQ(writes.size(), 1u);
	EXPECT_EQ(writes[0].Name, "Move");
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
}

// The scan pairs "Rock.png.META" with "Rock.png" under the portable fold on every mount; the lifecycle must see the same
// pair on a case-sensitive one, or it takes the meta for lost (MissingMeta, a restore PlanCreateMeta then refuses) and
// never offers the case fix.
TEST(AssetRepairs, ACaseSensitiveMountsMetaInAnotherCaseIsPairedAsTheScanPairsItAndGetsItsCaseFixed)
{
	CRepairTree tree("Чутливий регістр");
	if (!test::discovery::MakeCaseSensitive(tree.Tree.ProjectContent()))
	{
		GTEST_SKIP() << "cannot make a directory case-sensitive here";
	}
	tree.WritePng("Rock.png");
	tree.WriteProjectContent("Rock.png.META", MetaText(GuidA));
	CRig rig(tree);
	rig.Open();
	ASSERT_TRUE(rig.Desc.Mounts->Find("Project")->Volume.bCaseSensitive);
	EXPECT_EQ(rig.GuidAt(P("Rock.png")), MakeGuid(GuidA)) << "the scan paired them";
	rig.Settle();
	EXPECT_EQ(rig.StateOf(P("Rock.png")), EMetaState::Paired);
	rig.Settle(1100u);
	rig.Settle(100u);
	bool bExact = false;
	bool bOther = false;
	platform::EnumerateDirectory(tree.Tree.ProjectContent(), [&] (const platform::SDirectoryEntry& Entry)
	{
		bExact = bExact || Entry.Name == FStringView("Rock.png.meta");
		bOther = bOther || Entry.Name == FStringView("Rock.png.META");
	});
	EXPECT_TRUE(bExact) << "renamed to its source's case";
	EXPECT_FALSE(bOther) << "never a second meta beside it";
	EXPECT_EQ(rig.GuidAt(P("Rock.png")), MakeGuid(GuidA));
	EXPECT_EQ(rig.StateOf(P("Rock.png")), EMetaState::Paired);
	EXPECT_TRUE(rig.Problems(Meta008).empty()) << rig.DescribeProblems().CStr();
}

TEST(AssetRepairs, ABrokenMetaWithTwoGuidsOffersKeepAAliasBAndTheFixRewritesItCanonically)
{
	CRepairTree tree("Конфлікт");
	tree.WritePng("a.png");
	tree.WriteMeta("a.png", FString::Format("FormatVersion: 1\nGuid: {}\nGuid: {}\n", GuidA, GuidB));
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	EXPECT_EQ(rig.StateOf(P("a.png")), EMetaState::Broken);
	const std::vector<SDiagnostic> meta004 = rig.Problems(Meta004);
	ASSERT_EQ(meta004.size(), 1u) << rig.DescribeProblems().CStr();
	EXPECT_EQ(meta004[0].Subject, P("a.png.meta"));
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty()) << "a broken meta is never overwritten automatically";
	const std::vector<SLifecycleAction> fixIts = rig.Repairs().GetFixIts(meta004[0]);
	ASSERT_EQ(fixIts.size(), 2u);
	EXPECT_EQ(fixIts[0].Guid, MakeGuid(GuidA)) << "the record's GUID first";

	EXPECT_EQ(ApplyRepairs(*rig.Registry, { &fixIts[0], 1u }).Applied, 1u);
	const std::optional<SAssetMeta> meta = tree.ReadMeta("a.png");
	ASSERT_TRUE(meta.has_value());
	EXPECT_EQ(meta->Guid, MakeGuid(GuidA));
	EXPECT_EQ(meta->Aliases, std::vector<SGuid> { MakeGuid(GuidB) });
	EXPECT_EQ(rig.StateOf(P("a.png")), EMetaState::Paired);
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
}

// The line of the conflict comes from the file, for the meta of an asset and for one whose file is gone. (Fails when either is
// said not to parse.)
TEST(AssetRepairs, AMetaInTheMiddleOfAMergeIsReportedWithTheLineOfTheConflict)
{
	CRepairTree tree("Злиття");
	const auto conflicted = [] (FStringView Guid)
	{
		return FString::Format(
			"FormatVersion: 1\nGuid: {}\nLabels:\n<<<<<<< HEAD\n  - Наша\n=======\n  - Їхня\n>>>>>>> гілка\n", Guid);
	};
	tree.WritePng("a.png");
	tree.WriteMeta("a.png", conflicted(GuidA));
	tree.WriteMeta("Сирота.png", conflicted(GuidB));
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	const std::vector<SDiagnostic> problems = rig.Problems(Meta004);
	ASSERT_EQ(problems.size(), 2u) << rig.DescribeProblems().CStr();
	for (const SDiagnostic& problem : problems)
	{
		EXPECT_EQ(
			problem.Message, "has merge conflicts (line 4). A broken meta is never overwritten: resolve them by hand")
			<< problem.Subject.CStr();
	}
}

// F2: a rebase writes upstream's Guid: line first. The record keeps its own GUID (the second), so its METAS copy stays,
// "keep B, alias A" comes first, and the fix rewrites the meta from that copy, settings included.
TEST(AssetRepairs, ARebaseConflictKeepsTheRecordsGuidFirstAndItsFixRestoresTheSettingsFromItsCopy)
{
	CRepairTree tree("Перебазування");
	tree.WritePng("a.png");
	tree.WriteMeta("a.png", MetaText(GuidB, "Labels:\n  - Камінь\n"));
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	ASSERT_EQ(rig.StateOf(P("a.png")), EMetaState::Paired);

	tree.WriteMeta(
		"a.png",
		FString::Format("FormatVersion: 1\n<<<<<<< HEAD\nGuid: {}\n=======\nGuid: {}\n>>>>>>> local\n", GuidA, GuidB));
	rig.Scan();
	rig.Settle();
	EXPECT_EQ(rig.StateOf(P("a.png")), EMetaState::Broken);
	EXPECT_EQ(rig.GuidAt(P("a.png")), MakeGuid(GuidB));
	EXPECT_TRUE(rig.View().FindMetaCopy(MakeGuid(GuidB)).has_value());
	EXPECT_FALSE(rig.View().FindTombstone(MakeGuid(GuidB)).has_value());
	const std::vector<SDiagnostic> meta004 = rig.Problems(Meta004);
	ASSERT_EQ(meta004.size(), 1u) << rig.DescribeProblems().CStr();
	const std::vector<SLifecycleAction> fixIts = rig.Repairs().GetFixIts(meta004[0]);
	ASSERT_EQ(fixIts.size(), 2u);
	EXPECT_EQ(fixIts[0].Guid, MakeGuid(GuidB)) << "the record's GUID first";

	EXPECT_EQ(ApplyRepairs(*rig.Registry, { &fixIts[0], 1u }).Applied, 1u);
	const std::optional<SAssetMeta> meta = tree.ReadMeta("a.png");
	ASSERT_TRUE(meta.has_value());
	EXPECT_EQ(meta->Guid, MakeGuid(GuidB));
	EXPECT_EQ(meta->Aliases, std::vector<SGuid> { MakeGuid(GuidA) });
	EXPECT_EQ(meta->Labels, std::vector<FString> { "Камінь" }) << "the settings come back from the copy";
	EXPECT_EQ(rig.StateOf(P("a.png")), EMetaState::Paired);
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
}

// F19: a new file whose first meta is Broken with no Guid: line to salvage keeps a provisional id, which is no
// identity. Once the broken meta is deleted the file is new again and gets its derived meta, never META008 with a
// "create from registry" fix-it that would write its path-derived id into a meta.
TEST(AssetRepairs, ADeletedBrokenMetaThatSalvagedNoGuidLeavesANewFileNeverALostIdentity)
{
	CRepairTree tree("Без ідентичності");
	tree.WritePng("Textures/Трава.png");
	tree.WriteMeta("Textures/Трава.png", "FormatVersion: 1\nSettings: [\n");
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	const FString path = P("Textures/Трава.png");
	const SGuid provisional = MakeProvisionalGuid(path);
	ASSERT_EQ(rig.StateOf(path), EMetaState::Broken);
	ASSERT_EQ(rig.GuidAt(path), provisional);
	EXPECT_EQ(rig.Problems(Meta004).size(), 1u) << rig.DescribeProblems().CStr();

	tree.Remove("Textures/Трава.png.meta");
	rig.Scan();
	for (const uint64 advance : { 0u, 1100u })
	{
		rig.Settle(advance);
		EXPECT_TRUE(rig.Problems(Meta008).empty()) << rig.DescribeProblems().CStr();
		for (const SDiagnostic& problem : rig.Problems())
		{
			for (const SLifecycleAction& fixIt : rig.Repairs().GetFixIts(problem))
			{
				EXPECT_NE(fixIt.Guid, provisional) << rig.DescribeProblems().CStr();
			}
		}
	}
	rig.Settle(1600u);
	EXPECT_EQ(tree.MetaGuid("Textures/Трава.png"), DerivedGuid(path));
	EXPECT_EQ(rig.StateOf(path), EMetaState::Paired);
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
	EXPECT_EQ(rig.View().GetTombstoneCount(), 0u) << "a provisional id is never tombstoned";
}

TEST(AssetRepairs, KeepAliasBNeverOverwritesAMetaResolvedByHandAfterTheFixItWasOffered)
{
	CRepairTree tree("Розв'язано вручну");
	tree.WritePng("a.png");
	tree.WriteMeta("a.png", FString::Format("FormatVersion: 1\nGuid: {}\nGuid: {}\n", GuidA, GuidB));
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	const std::vector<SDiagnostic> meta004 = rig.Problems(Meta004);
	ASSERT_EQ(meta004.size(), 1u) << rig.DescribeProblems().CStr();
	const std::vector<SLifecycleAction> fixIts = rig.Repairs().GetFixIts(meta004[0]);
	ASSERT_EQ(fixIts.size(), 2u);

	// The person resolves the conflict by hand before the fix runs (no scan in between).
	const FString resolved = MetaText(GuidA, "Labels:\n  - Вручну\n");
	tree.WriteMeta("a.png", resolved);
	const SRepairReport report = ApplyRepairs(*rig.Registry, { &fixIts[0], 1u });
	EXPECT_EQ(report.Applied, 0u);
	EXPECT_EQ(tree.Read("a.png.meta"), resolved) << "only the broken meta the fix-it was offered for is rewritten";
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
}

// ---------------- Start-up ----------------


namespace
{
// An op of the create-meta command stopped after its journal's Begin, as a crash there leaves it.
SGuid LeaveUnfinishedCreate (const CRepairTree& Tree, FStringView Relative)
{
	const CMountTable mounts = Tree.Resolve();
	SAssetWriterDesc desc;
	desc.Mounts = &mounts;
	desc.OwnerRoot = Tree.Tree.ProjectDir();
	desc.bHoldsLock = true;
	CAssetWriter writer(std::move(desc));
	writer.SetStopAfterStepForTest(0u);
	SCreateMetaRequest request;
	request.Source = P(Relative);
	request.Meta.Guid = SGuid::NewRandom();
	(void)CreateMeta(writer, request);
	EXPECT_TRUE(writer.GetUnfinished().has_value());
	return request.Meta.Guid;
}
}


TEST(AssetRepairs, AnUnfinishedOperationIsRolledForwardBeforeTheFirstScanCommits)
{
	CRepairTree tree("Відкат уперед");
	tree.WritePng("a.png");
	const SGuid guid = LeaveUnfinishedCreate(tree, "a.png");
	EXPECT_FALSE(tree.Exists("a.png.meta"));
	CRig rig(tree);
	rig.Open();
	EXPECT_EQ(tree.MetaGuid("a.png"), guid);
	EXPECT_EQ(rig.GuidAt(P("a.png")), guid) << "the initial scan saw the finished pair";
	EXPECT_EQ(rig.StateOf(P("a.png")), EMetaState::Paired);
	EXPECT_FALSE(rig.Repairs().GetWriter()->GetUnfinished().has_value());
}

TEST(AssetRepairs, TakeOwnershipTakesTheLockThenRollsAnUnfinishedOperationForward)
{
	CRepairTree tree("Власність");
	tree.WritePng("a.png");
	const SGuid guid = LeaveUnfinishedCreate(tree, "a.png");
	const CMountTable mounts = tree.Resolve();
	CRecordingVcsProvider vcs;
	const std::pair<MountId, IVcsProvider*> providers[] = { { ProjectMountId, &vcs } };
	SOwnership ownership = TakeOwnership(tree.Tree.ProjectDir(), mounts, providers);
	ASSERT_TRUE(ownership.Lock.has_value()) << ownership.Error.CStr();
	EXPECT_TRUE(ownership.bRolledForward);
	EXPECT_FALSE(ownership.bUnfinished);
	EXPECT_EQ(tree.MetaGuid("a.png"), guid);
	EXPECT_FALSE(vcs.GetWriteCalls().empty()) << "the roll-forward goes through the provider";

	const SOwnership second = TakeOwnership(tree.Tree.ProjectDir(), mounts, providers);
	EXPECT_FALSE(second.Lock.has_value());
	EXPECT_FALSE(second.Owner.IsEmpty()) << "a second writer is told who owns the root";
}

// The roll-forward's providers are detected (git spawned once per mount, in a host) only once the claim holds the lock of a
// root whose journal holds an unfinished operation (edit [55]): never for a refused second writer or a guest, which leave
// the operation to its owner, and never over a finished journal.
TEST(AssetRepairs, ARollForwardDetectsItsProvidersOnlyOnceTheLockIsHeldAndAnOperationIsDue)
{
	CRepairTree tree("Виявлення");
	tree.WritePng("a.png");
	const SGuid guid = LeaveUnfinishedCreate(tree, "a.png");
	const CMountTable mounts = tree.Resolve();
	CRecordingVcsProvider vcs;
	const std::pair<MountId, IVcsProvider*> providers[] = { { ProjectMountId, &vcs } };
	uint32 detections = 0u;

	SAssetOwnershipRequest request;
	request.Root = tree.Tree.ProjectDir();
	request.RulesFile = tree.ProjectRules();
	SAssetOwnership owner = ClaimAssetOwnership(request);   // the lock alone: another process, in effect
	ASSERT_EQ(owner.Role, EOwnerRole::Writer) << owner.Root.Error.CStr();

	request.Mounts = &mounts;
	request.DetectProviders = [&] () -> std::span<const std::pair<MountId, IVcsProvider*>>
	{
		++detections;
		return providers;
	};
	const SAssetOwnership refused = ClaimAssetOwnership(request);
	EXPECT_EQ(refused.Role, EOwnerRole::Refused);
	EXPECT_TRUE(refused.Root.bUnfinished);
	EXPECT_EQ(detections, 0u) << "a refused second writer detects no provider";

	tree.WriteProjectRules("FormatVersion: 1\nSafety:\n  GuestProcesses: true\n");
	const SAssetOwnership guest = ClaimAssetOwnership(request);
	EXPECT_EQ(guest.Role, EOwnerRole::Guest);
	EXPECT_EQ(detections, 0u) << "a guest detects no provider";
	EXPECT_FALSE(tree.Exists("a.png.meta"));

	owner.Root.Lock.reset();
	SAssetOwnership writer = ClaimAssetOwnership(request);
	ASSERT_EQ(writer.Role, EOwnerRole::Writer) << writer.Root.Error.CStr();
	EXPECT_EQ(detections, 1u) << "the owner of a due roll-forward detects its providers once";
	EXPECT_TRUE(writer.Root.bRolledForward) << writer.Root.Error.CStr();
	EXPECT_EQ(tree.MetaGuid("a.png"), guid);
	EXPECT_FALSE(vcs.GetWriteCalls().empty()) << "through the detected provider";

	writer.Root.Lock.reset();
	EXPECT_EQ(ClaimAssetOwnership(request).Role, EOwnerRole::Writer);
	EXPECT_EQ(detections, 1u) << "a finished journal needs no provider";
}

// ---------------- Second processes and engine-owner mode ----------------


namespace
{
// A scratch engine checkout with a project inside it, as Templates/* lie in the engine (§4.7): <root>/Core/Content and
// <root>/Core/Config for /Engine, <root>/Templates/<Project> for /Project. Nothing of the real checkout is copied.
struct SScratchEngine
{
	explicit SScratchEngine (const CRepairTree& Tree, FStringView Project = "Гра")
		: Root(Tree.Tree.Root / FStringView("Рушій 引擎").ToPath())
		, ProjectDir(Root / "Templates" / Project.ToPath())
	{
		for (const std::filesystem::path& dir :
			{ Content(), Root / "Core" / "Config", ProjectDir / "Content", ProjectDir / "Config" })
		{
			frt::test::rules::MakeDirectories(dir);
		}
	}

	[[nodiscard]] std::filesystem::path Content () const { return Root / "Core" / "Content"; }
	[[nodiscard]] std::filesystem::path Font (FStringView Name) const { return Content() / "Fonts" / Name.ToPath(); }

	void WriteFont (FStringView Name, uint32 Size) const
	{
		frt::test::rules::MakeDirectories(Font(Name).parent_path());
		ASSERT_TRUE(platform::WriteFileBytes(Font(Name), MakePng(Size)));
	}

	[[nodiscard]] std::shared_ptr<const CMountTable> Mounts () const
	{
		SMountRoots roots;
		roots.EngineDir = Root;
		roots.EngineContentDir = Content();
		roots.EngineConfigDir = Root / "Core" / "Config";
		roots.ProjectDir = ProjectDir;
		return std::make_shared<const CMountTable>(CMountTable::Resolve(roots, nullptr));
	}

	[[nodiscard]] SAssetOwnershipRequest Request () const
	{
		SAssetOwnershipRequest request;
		request.Root = ProjectDir;
		request.RulesFile = ProjectDir / "Config" / "Assets.yml";
		if (IsEngineOwnerMode(Root, ProjectDir, false))
		{
			request.EngineRoot = Root;
		}
		return request;
	}

	std::filesystem::path Root;
	std::filesystem::path ProjectDir;
};


[[nodiscard]] FString ReadBytes (const std::filesystem::path& Path)
{
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path);
	return bytes.has_value()
		? FString(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())))
		: FString();
}

[[nodiscard]] SGuid ReadMetaGuidAt (const std::filesystem::path& Source)
{
	SMetaParseResult parsed;
	ParseMeta(ReadBytes(GetMetaPath(FString::FromPath(Source)).ToPath()), parsed);
	return parsed.State == EMetaParseState::Ok ? parsed.Meta.Guid : SGuid {};
}
}


// §5.9: one writer per mount. A second process that wants to write is refused and told who owns the root (the M3
// deviation, an editor that stayed open writing nothing, is over); a read-only run never asks for the lock; once the
// owner lets go the next writer takes it.
TEST(AssetRepairs, ASecondWriterIsRefusedNamingTheOwnerAndAReadOnlyRunNeverAsksForTheLock)
{
	CRepairTree tree("Другий процес");
	SAssetOwnershipRequest request;
	request.Root = tree.Tree.ProjectDir();
	request.RulesFile = tree.ProjectRules();
	SAssetOwnership first = ClaimAssetOwnership(request);
	ASSERT_EQ(first.Role, EOwnerRole::Writer) << first.Root.Error.CStr();
	ASSERT_TRUE(first.Root.Lock.has_value());

	const SAssetOwnership second = ClaimAssetOwnership(request);
	EXPECT_EQ(second.Role, EOwnerRole::Refused);
	EXPECT_FALSE(second.Root.Lock.has_value());
	EXPECT_EQ(second.Root.Owner, GetThisProcessAsOwner().Describe());

	request.bReadOnly = true;
	const SAssetOwnership readOnly = ClaimAssetOwnership(request);
	EXPECT_EQ(readOnly.Role, EOwnerRole::ReadOnly);
	EXPECT_FALSE(readOnly.Root.Lock.has_value());
	EXPECT_TRUE(readOnly.Root.Owner.IsEmpty()) << "it never asked";

	first.Root.Lock.reset();
	request.bReadOnly = false;
	EXPECT_EQ(ClaimAssetOwnership(request).Role, EOwnerRole::Writer);
}

// Safety.GuestProcesses (opt-in, §4.8, §5.9): the second process runs as a read-only guest instead of exiting. It rolls no
// unfinished operation forward (it reports one), writes no meta, snapshot or journal, and its META001 names the owner,
// who creates the meta.
TEST(AssetRepairs, SafetyGuestProcessesMakesASecondProcessAReadOnlyGuestThatWritesNothingAndNamesTheOwner)
{
	CRepairTree tree("Гість");
	tree.WriteProjectRules("FormatVersion: 1\nSafety:\n  GuestProcesses: true\n");
	tree.WritePng("a.png");
	tree.WritePng("b.png", 5u);
	(void)LeaveUnfinishedCreate(tree, "b.png");
	const CMountTable mounts = tree.Resolve();

	SAssetOwnershipRequest request;
	request.Root = tree.Tree.ProjectDir();
	request.RulesFile = tree.ProjectRules();
	const SAssetOwnership owner = ClaimAssetOwnership(request);   // the lock alone: the owner rolls forward when it likes
	ASSERT_EQ(owner.Role, EOwnerRole::Writer) << owner.Root.Error.CStr();
	EXPECT_TRUE(owner.Root.bUnfinished);

	request.Mounts = &mounts;
	const SAssetOwnership guest = ClaimAssetOwnership(request);
	ASSERT_EQ(guest.Role, EOwnerRole::Guest);
	EXPECT_FALSE(guest.Root.Lock.has_value());
	EXPECT_EQ(guest.Root.Owner, GetThisProcessAsOwner().Describe());
	EXPECT_TRUE(guest.Root.bUnfinished) << "reported";
	EXPECT_FALSE(guest.Root.bRolledForward);
	EXPECT_FALSE(tree.Exists("b.png.meta")) << "a guest finishes nobody's operation";

	{
		CRig rig(tree, [&guest] (SLifecycleDesc& Lifecycle, SAssetRegistryDesc& Desc)
		{
			Lifecycle.bRepairs = false;
			Lifecycle.Owner = guest.Root.Owner;
			Desc.bWriter = false;
			Desc.bSnapshotAtShutDown = true;
		});
		rig.Open();
		rig.Settle();
		rig.Settle(1600u);
		EXPECT_FALSE(tree.Exists("a.png.meta"));
		EXPECT_EQ(rig.Repairs().GetWriter(), nullptr);
		EXPECT_TRUE(rig.Vcs.GetCalls().empty());
		const std::vector<SDiagnostic> meta001 = rig.Problems(Meta001);
		ASSERT_EQ(meta001.size(), 2u) << rig.DescribeProblems().CStr();
		for (const SDiagnostic& problem : meta001)
		{
			EXPECT_TRUE(problem.Message.Contains(guest.Root.Owner + " owns /Project: it creates the meta"))
				<< problem.Message.CStr();
		}
	}
	std::error_code ec;
	EXPECT_FALSE(std::filesystem::exists(GetRegistrySnapshotPath(tree.Tree.ProjectDir()), ec))
		<< "a guest writes no snapshot";
	EXPECT_FALSE(tree.Exists("a.png.meta"));
}

// §4.7: /Engine is owner-writable for a project inside the engine checkout (Templates/*) or with
// -Assets:EngineWritable=1, and read-only for an engine an external project uses.
TEST(AssetRepairs, EngineOwnerModeIsAProjectInsideTheEngineCheckoutOrEngineWritableAndNeverAnExternalProjectByItself)
{
	CRepairTree tree("Режим рушія");
	const std::filesystem::path engine = tree.Tree.Root / "Engine";
	EXPECT_TRUE(IsEngineOwnerMode(engine, engine / "Templates" / "Demo", false));
	EXPECT_FALSE(IsEngineOwnerMode(engine, tree.Tree.Root / "Game", false));
	EXPECT_FALSE(IsEngineOwnerMode(engine, tree.Tree.Root / "Engine2" / "Game", false))
		<< "a sibling whose name starts alike";
	EXPECT_FALSE(IsEngineOwnerMode(engine, engine.parent_path(), false))
		<< "an engine inside the project (a submodule)";
	EXPECT_TRUE(IsEngineOwnerMode(engine, tree.Tree.Root / "Game", true));
	EXPECT_FALSE(IsEngineOwnerMode(engine, std::filesystem::path(), true))
		<< "no project: an --engine run, which owns /Engine itself";

	// The host claims the engine's lock only for a registry whose lifecycle repairs: without one, bEngineMetasWritable does
	// nothing and the lock would only keep --engine runs out while the editor is open.
	SLifecycleDesc reportOnly;
	SLifecycleDesc repairs;
	repairs.bRepairs = true;
	EXPECT_FALSE(ClaimsEngineOwnership(true, nullptr)) << "no lifecycle";
	EXPECT_FALSE(ClaimsEngineOwnership(true, &reportOnly));
	EXPECT_TRUE(ClaimsEngineOwnership(true, &repairs));
	EXPECT_FALSE(ClaimsEngineOwnership(false, &repairs)) << "an external project's engine";
}

// The M4 row's proof: a file added under a scratch engine's Core/Content gets its meta in engine-owner mode, through the
// provider and a writer of the engine root, whose own OpJournal.log is rolled forward at start-up. The editor writes no
// Engine.snapshot and no journal of /Engine: only --engine runs do. A second in-engine editor of another project gets
// its own project's lock but not the engine's (best-effort: /Engine stays read-only for it, naming the holder).
TEST(AssetRepairs, AFileAddedUnderAScratchEnginesCoreContentGetsAMetaInEngineOwnerModeWithoutAnEngineSnapshot)
{
	CRepairTree tree("Власник рушія з проєкту");
	const SScratchEngine engine(tree);
	engine.WriteFont("z.png", 7u);
	const std::shared_ptr<const CMountTable> mounts = engine.Mounts();
	SGuid unfinished;
	{
		SAssetWriterDesc desc;
		desc.Mounts = mounts.get();
		desc.OwnerRoot = engine.Root;
		desc.bHoldsLock = true;
		CAssetWriter writer(std::move(desc));
		writer.SetStopAfterStepForTest(0u);
		SCreateMetaRequest create;
		create.Source = "/Engine/Fonts/z.png";
		create.Meta.Guid = SGuid::NewRandom();
		unfinished = create.Meta.Guid;
		(void)CreateMeta(writer, create);
		ASSERT_TRUE(writer.GetUnfinished().has_value());
	}

	SAssetOwnership ownership = ClaimAssetOwnership(engine.Request());
	ASSERT_EQ(ownership.Role, EOwnerRole::Writer) << ownership.Root.Error.CStr();
	ASSERT_TRUE(ownership.OwnsEngine()) << ownership.Engine.Error.CStr();
	EXPECT_TRUE(ownership.Engine.bUnfinished) << "left for the lifecycle's start";

	// Another in-engine project's editor beside it: its own project, a read-only /Engine.
	const SScratchEngine other(tree, "Інша");
	const SAssetOwnership second = ClaimAssetOwnership(other.Request());
	EXPECT_EQ(second.Role, EOwnerRole::Writer) << "only the project's own lock makes a second writer exit";
	EXPECT_FALSE(second.OwnsEngine());
	EXPECT_EQ(second.Engine.Owner, GetThisProcessAsOwner().Describe());

	CRig rig(tree, [&] (SLifecycleDesc&, SAssetRegistryDesc& Desc)
	{
		Desc.Mounts = mounts;
		Desc.bEngineMetasWritable = ownership.OwnsEngine();
		Desc.bSnapshotAtShutDown = true;
	});
	rig.Lifecycle.Providers = { { EngineMountId, &rig.Vcs }, { ProjectMountId, &rig.Vcs } };
	rig.Open();
	EXPECT_EQ(ReadMetaGuidAt(engine.Font("z.png")), unfinished) << "the engine root's journal is rolled forward too";
	CAssetWriter* engineWriter = rig.Repairs().GetWriterOf(EngineMountId);
	ASSERT_NE(engineWriter, nullptr);
	EXPECT_EQ(engineWriter->GetJournalPath(), GetOpJournalPath(engine.Root));
	EXPECT_FALSE(engineWriter->GetUnfinished().has_value());
	ASSERT_NE(rig.Repairs().GetWriterOf(ProjectMountId), nullptr);
	EXPECT_EQ(rig.Repairs().GetWriterOf(ProjectMountId)->GetJournalPath(), GetOpJournalPath(engine.ProjectDir));
	rig.Settle();

	engine.WriteFont("x.png", 9u);
	rig.Scan("/Engine");
	rig.Settle();
	EXPECT_FALSE(std::filesystem::exists(GetMetaPath(FString::FromPath(engine.Font("x.png"))).ToPath()))
		<< "its delay first";
	rig.Settle(1600u);
	const SGuid expected = MakeCreateMetaGuid(EngineAssetSalt, "/Engine/Fonts/x.png", hash::HashContent(MakePng(9u)));
	EXPECT_EQ(ReadMetaGuidAt(engine.Font("x.png")), expected);
	EXPECT_EQ(rig.GuidAt("/Engine/Fonts/x.png"), expected);
	EXPECT_EQ(rig.StateOf("/Engine/Fonts/x.png"), EMetaState::Paired);
	const std::vector<CRecordingVcsProvider::SCall> writes = rig.Vcs.GetWriteCalls();
	ASSERT_FALSE(writes.empty());
	EXPECT_TRUE(writes.back().Files.front().Contains("x.png")) << "through the provider";
	EXPECT_TRUE(rig.Problems(Meta001).empty()) << rig.DescribeProblems().CStr();

	rig.Registry->ShutDown();
	rig.Registry.reset();
	std::error_code ec;
	EXPECT_TRUE(std::filesystem::exists(GetRegistrySnapshotPath(engine.ProjectDir), ec))
		<< "the project's own snapshot";
	EXPECT_FALSE(std::filesystem::exists(GetEngineSnapshotPath(engine.Root), ec));
	EXPECT_TRUE(
		!std::filesystem::exists(GetEngineSnapshotPath(engine.Root).parent_path(), ec)
		|| std::filesystem::is_empty(GetEngineSnapshotPath(engine.Root).parent_path(), ec))
		<< "no journal of /Engine either";
}


namespace
{
// A create-meta op of Source (a mount path under Root's mounts) stopped after its journal's Begin, in Root's OpJournal.log.
void LeaveUnfinishedCreateAt (const CMountTable& Mounts, const std::filesystem::path& Root, FStringView Source)
{
	SAssetWriterDesc desc;
	desc.Mounts = &Mounts;
	desc.OwnerRoot = Root;
	desc.bHoldsLock = true;
	CAssetWriter writer(std::move(desc));
	writer.SetStopAfterStepForTest(0u);
	SCreateMetaRequest create;
	create.Source = Source;
	create.Meta.Guid = SGuid::NewRandom();
	(void)CreateMeta(writer, create);
	EXPECT_TRUE(writer.GetUnfinished().has_value()) << FString::FromPath(Root).CStr();
}
}


// Edit [15]: at start-up a host reports every root whose journal holds an unfinished operation, whatever its role. A writer
// that took the lock alone (no Mounts: nothing rolled forward yet) says the lifecycle finishes it, unless its registry runs
// one that repairs; a guest, a refused writer or a reader names who finishes it; engine-owner mode's engine root counts too.
TEST(AssetRepairs, EveryRootWithAnUnfinishedOperationIsReportedAtStartUpWhateverTheRole)
{
	CRepairTree tree("Незавершене");
	const SScratchEngine engine(tree);
	engine.WriteFont("z.png", 7u);
	frt::test::rules::MakeDirectories(engine.ProjectDir / "Content");
	ASSERT_TRUE(platform::WriteFileBytes(engine.ProjectDir / "Content" / "a.png", MakePng(3u)));
	const std::shared_ptr<const CMountTable> mounts = engine.Mounts();
	LeaveUnfinishedCreateAt(*mounts, engine.Root, "/Engine/Fonts/z.png");
	LeaveUnfinishedCreateAt(*mounts, engine.ProjectDir, "/Project/a.png");
	const FString projectJournal = FString::FromPath(GetOpJournalPath(engine.ProjectDir));
	const FString engineJournal = FString::FromPath(GetOpJournalPath(engine.Root));
	const FString self = GetThisProcessAsOwner().Describe();

	SAssetOwnershipRequest request = engine.Request();
	ASSERT_FALSE(request.EngineRoot.empty());
	SAssetOwnership owner = ClaimAssetOwnership(request);
	ASSERT_EQ(owner.Role, EOwnerRole::Writer) << owner.Root.Error.CStr();
	ASSERT_TRUE(owner.OwnsEngine()) << owner.Engine.Error.CStr();
	const std::vector<FString> lines = DescribeUnfinishedOperations(request, owner, false);
	ASSERT_EQ(lines.size(), 2u);
	EXPECT_TRUE(lines[0].Contains(projectJournal)) << lines[0].CStr();
	EXPECT_TRUE(lines[0].Contains("finished when the lifecycle starts")) << lines[0].CStr();
	EXPECT_TRUE(lines[1].Contains(engineJournal)) << lines[1].CStr();
	EXPECT_TRUE(lines[1].Contains("finished when the lifecycle starts")) << lines[1].CStr();
	EXPECT_TRUE(DescribeUnfinishedOperations(request, owner, true).empty())
		<< "a repairing lifecycle finishes both at its Start";

	// A second writer of the same project is refused: its report names the owner, and it never asked for the engine.
	const SAssetOwnership refused = ClaimAssetOwnership(request);
	ASSERT_EQ(refused.Role, EOwnerRole::Refused);
	const std::vector<FString> refusedLines = DescribeUnfinishedOperations(request, refused, true);
	ASSERT_EQ(refusedLines.size(), 1u);
	EXPECT_TRUE(refusedLines[0].Contains(projectJournal)) << refusedLines[0].CStr();
	EXPECT_TRUE(refusedLines[0].Contains(self + " finishes it")) << refusedLines[0].CStr();

	ASSERT_TRUE(platform::WriteFileText(request.RulesFile, "FormatVersion: 1\nSafety:\n  GuestProcesses: true\n"));
	const SAssetOwnership guest = ClaimAssetOwnership(request);
	ASSERT_EQ(guest.Role, EOwnerRole::Guest);
	const std::vector<FString> guestLines = DescribeUnfinishedOperations(request, guest, false);
	ASSERT_EQ(guestLines.size(), 1u);
	EXPECT_TRUE(guestLines[0].Contains(self + " finishes it")) << guestLines[0].CStr();

	SAssetOwnershipRequest reader = request;
	reader.bReadOnly = true;
	const std::vector<FString> readerLines = DescribeUnfinishedOperations(reader, ClaimAssetOwnership(reader), false);
	ASSERT_EQ(readerLines.size(), 1u);
	EXPECT_TRUE(readerLines[0].Contains("its owner finishes it")) << readerLines[0].CStr();

	// Another in-engine project's writer: nothing waits in its own journal, the engine's waits for the engine's owner.
	const SScratchEngine other(tree, "Інша");
	const SAssetOwnershipRequest otherRequest = other.Request();
	const SAssetOwnership second = ClaimAssetOwnership(otherRequest);
	ASSERT_EQ(second.Role, EOwnerRole::Writer) << second.Root.Error.CStr();
	ASSERT_FALSE(second.OwnsEngine());
	const std::vector<FString> secondLines = DescribeUnfinishedOperations(otherRequest, second, true);
	ASSERT_EQ(secondLines.size(), 1u);
	EXPECT_TRUE(secondLines[0].Contains(engineJournal)) << secondLines[0].CStr();
	EXPECT_TRUE(secondLines[0].Contains(self + " finishes it")) << secondLines[0].CStr();
}

// Once somebody has put its files back, the owner goes on with it no more than anybody else does: a reader says who decides.
TEST(AssetRepairs, OfAnOperationThatWaitsForAPersonNobodySaysThatItsOwnerFinishesIt)
{
	CRepairTree tree("Чекає на людину");
	const SScratchEngine engine(tree);
	const std::filesystem::path content = engine.ProjectDir / "Content";
	ASSERT_TRUE(platform::WriteFileText(content / "a.txt", "a"));
	ASSERT_TRUE(platform::WriteFileText(content / "b.txt", "b"));
	const std::shared_ptr<const CMountTable> mounts = engine.Mounts();
	{
		SAssetWriterDesc desc;
		desc.Mounts = mounts.get();
		desc.OwnerRoot = engine.ProjectDir;
		desc.bHoldsLock = true;
		CAssetWriter writer(std::move(desc));
		writer.SetStopAfterStepForTest(1u);
		EXPECT_NE(
			writer.Run(frt::test::meta::MakeOp({
				frt::test::meta::FileStep(EAssetOpStep::Move, "/Project/a.txt", "a", "/Project/c.txt"),
				frt::test::meta::FileStep(EAssetOpStep::Move, "/Project/b.txt", "b", "/Project/d.txt")
			})).Error,
			EVcsError::None);
	}
	SAssetOwnershipRequest request = engine.Request();
	request.Mounts = mounts.get();
	request.bReadOnly = true;
	std::vector<FString> lines = DescribeUnfinishedOperations(request, ClaimAssetOwnership(request), false);
	ASSERT_EQ(lines.size(), 1u);
	EXPECT_TRUE(lines[0].Contains("its owner finishes it")) << lines[0].CStr();

	std::error_code ec;
	std::filesystem::rename(content / "c.txt", content / "a.txt", ec);
	ASSERT_FALSE(ec);
	lines = DescribeUnfinishedOperations(request, ClaimAssetOwnership(request), false);
	ASSERT_EQ(lines.size(), 1u);
	EXPECT_FALSE(lines[0].Contains("finishes it")) << lines[0].CStr();
	EXPECT_TRUE(
		lines[0].Contains("is not finished: the files that it had moved are back at their old place. \"Retry\""))
		<< lines[0].CStr();
}

// Edits [6], [64]: a host hands Safety.BuilderSourceGuard of the rule file that governs its process to the builder guard at
// start-up; a missing file gives the default, on.
TEST(AssetRepairs, AHostAppliesSafetyBuilderSourceGuardOfItsRuleFile)
{
	CRepairTree tree("Охорона будівників");
	struct SRestore
	{
		~SRestore () { SetBuilderSourceGuardEnabled(true); }
	} restore;
	ASSERT_TRUE(IsBuilderSourceGuardEnabled());
	tree.WriteProjectRules("FormatVersion: 1\nSafety:\n  BuilderSourceGuard: false\n");
	EXPECT_FALSE(ApplySafetyOfRuleFile(tree.ProjectRules()).bBuilderSourceGuard);
	EXPECT_FALSE(IsBuilderSourceGuardEnabled());
	EXPECT_TRUE(ApplySafetyOfRuleFile(tree.ProjectRules().parent_path() / "Missing.yml").bBuilderSourceGuard);
	EXPECT_TRUE(IsBuilderSourceGuardEnabled());
}

// ---------------- What gets reported ----------------

TEST(AssetRepairs, ProblemsCarryTheirFileAndTheRuleFilesValidationSeverity)
{
	CRepairTree tree("Перевірка");
	tree.WriteProjectRules("FormatVersion: 1\nSafety:\n  AutoRepairMetas: false\nValidation: { META001: Warning }\n");
	tree.WritePng("Textures/a.png");
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	rig.Settle(1600u);
	const std::vector<SDiagnostic> meta001 = rig.Problems(Meta001);
	ASSERT_EQ(meta001.size(), 1u) << rig.DescribeProblems().CStr();
	EXPECT_EQ(meta001[0].Severity, ESeverity::Warning);
	EXPECT_EQ(meta001[0].File, "Content/Textures/a.png");
}

TEST(AssetRepairs, CrLfInAMetaIsVcs001AndAGitLfsPointerIsVcs004WithoutAMeta)
{
	CRepairTree tree("Байти");
	tree.WritePng("a.png");
	tree.WriteMeta("a.png", "FormatVersion: 1\r\nGuid: 5d1e7a3b9c0f42d68e1a2b3c4d5e6f70\r\n");
	tree.WriteProjectContent(
		"Big.png",
		"version https://git-lfs.github.com/spec/v1\noid sha256:4d7a214614ab2935c943f9e0ff69d22eadbb8f32b1258daaa5e2ca24d17e2393\nsize 12345\n");
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	rig.Settle(1600u);
	const std::vector<SDiagnostic> vcs001 = rig.Problems(Vcs001);
	ASSERT_EQ(vcs001.size(), 1u) << rig.DescribeProblems().CStr();
	EXPECT_EQ(vcs001[0].Subject, P("a.png.meta"));
	EXPECT_EQ(vcs001[0].File, "Content/a.png.meta");

	EXPECT_FALSE(tree.Exists("Big.png.meta")) << "a pointer is never hashed into a GUID";
	const std::vector<SDiagnostic> vcs004 = rig.Problems(Vcs004);
	ASSERT_EQ(vcs004.size(), 1u) << rig.DescribeProblems().CStr();
	EXPECT_EQ(vcs004[0].Subject, P("Big.png"));

	// The meta normalised: VCS001 goes.
	tree.WriteMeta("a.png", MetaText(GuidA));
	rig.Scan();
	rig.Settle(100u);
	EXPECT_TRUE(rig.Problems(Vcs001).empty()) << rig.DescribeProblems().CStr();
}

// ---------------- The dedupe op's crash points ----------------


namespace
{
// The ReGuid repairs a copied pack makes, as RunLifecycle proposes them (planned through a dry run).
std::vector<SLifecycleAction> PlanPackCopy (CRig& Rig)
{
	SRepairOptions options;
	options.bDryRun = true;
	options.Kinds = { ELifecycleAction::ReGuid };
	return Rig.Repairs().RunNow(options).Planned;
}

void ExpectPackDeduped (const CRepairTree& Tree, FStringView Context)
{
	const std::optional<SAssetMeta> rock = Tree.ReadMeta("Pack2/Rock.png");
	ASSERT_TRUE(rock.has_value()) << FString(Context).CStr();
	EXPECT_EQ(rock->Guid, MakeDedupeGuid(Salt, MakeGuid(GuidA), P("Pack2/Rock.png"))) << FString(Context).CStr();
	EXPECT_EQ(RemapTarget(*rock), MakeDedupeGuid(Salt, MakeGuid(GuidB), P("Pack2/Skin.png")).ToString())
		<< FString(Context).CStr();
	EXPECT_EQ(Tree.MetaGuid("Pack2/Skin.png"), MakeDedupeGuid(Salt, MakeGuid(GuidB), P("Pack2/Skin.png")))
		<< FString(Context).CStr();
}

// "<engine dir> <engine content> <engine config> <project dir> <stop after> then <meta path> <old> <new> per loser": runs
// the dedupe op of those losers (each mapping every other old GUID to its new one) through a writer that stops after that
// many steps, says so, and waits there to be killed.
int RunDedupeKill (std::span<const FString> Arguments)
{
	if (Arguments.size() < 8u || (Arguments.size() - 5u) % 3u != 0u)
	{
		return 2;
	}
	const CMountTable mounts = test::meta::ResolveMounts(
		Arguments[0].ToPath(), Arguments[1].ToPath(), Arguments[2].ToPath(), Arguments[3].ToPath());
	CRecordingVcsProvider vcs;
	SAssetWriterDesc desc;
	desc.Mounts = &mounts;
	desc.OwnerRoot = Arguments[3].ToPath();
	desc.Providers = { { ProjectMountId, &vcs } };
	desc.bHoldsLock = true;
	CAssetWriter writer(std::move(desc));
	std::vector<SLifecycleAction> actions;
	for (size_t i = 5u; i + 2u < Arguments.size(); i += 3u)
	{
		SLifecycleAction action;
		action.Kind = ELifecycleAction::ReGuid;
		action.Path = Arguments[i];
		action.Guid = SGuid::Parse(Arguments[i + 2u]).value_or(SGuid {});
		action.Remap.emplace_back(SGuid::Parse(Arguments[i + 1u]).value_or(SGuid {}), action.Guid);
		actions.push_back(std::move(action));
	}
	for (SLifecycleAction& action : actions)
	{
		for (const SLifecycleAction& other : actions)
		{
			if (&other != &action)
			{
				action.Remap.push_back(other.Remap.front());
			}
		}
	}
	CRegistryStore store;
	SAssetOp op;
	std::vector<SDiagnostic> problems;
	if (!PlanRepairOp(writer, store.Live(), actions, op, problems))
	{
		return 4;
	}
	writer.SetStopAfterStepForTest(Arguments[4].ToUInt32().value_or(0u), []
	{
		std::fputs("stopped\n", stdout);
		std::fflush(stdout);
		for (;;)
		{
			std::this_thread::sleep_for(std::chrono::seconds(1));
		}
	});
	(void)writer.Run(op);
	std::fputs("returned\n", stdout);
	return 3;
}

const bool bDedupeKillRegistered = test::RegisterChildMode("repair-dedupe-kill", &RunDedupeKill);
}


// A duplicate gets a new GUID only while the meta that is to keep the old one holds it. While that one cannot be read, its
// record's GUID may be an old one: of two assets that swapped their names, the other would lose the last copy of its GUID.
// What was copied together waits together, or a reference between the copies would name the original for good.
TEST(AssetRepairs, ADuplicateKeepsItsGuidUntilTheOneThatKeepsItIsSeenToHaveIt)
{
	CRepairTree tree("Переможець");
	WritePack(tree);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	CopyPack(tree);
	rig.Scan("/Project/Pack2");
	const std::vector<SLifecycleAction> actions = PlanPackCopy(rig);
	ASSERT_EQ(actions.size(), 2u);
	const auto countSteps = [&] (std::vector<SDiagnostic>& OutProblems)
	{
		SAssetOp op;
		OutProblems.clear();
		(void)PlanRepairOp(*rig.Repairs().GetWriter(), rig.View(), actions, op, OutProblems);
		return op.Steps.size();
	};
	std::vector<SDiagnostic> problems;
	EXPECT_EQ(countSteps(problems), 2u);
	EXPECT_TRUE(problems.empty());

	for (const SLifecycleAction& action : actions)
	{
		ASSERT_TRUE(action.Winner.StartsWith(FStringView("/Project/Pack/"))) << action.Winner.CStr();
		const FString winner = action.Winner.RightChop(FStringView("/Project/").Len());
		const FString text = tree.Read(winner);
		const FString guid = action.Remap.front().first.ToString();
		const FString other = text.Replace(guid.View(), FStringView("0f1e2d3c4b5a69788796a5b4c3d2e1f0"));
		ASSERT_NE(other, text);
		tree.WriteProjectContent(winner, other);
		EXPECT_EQ(countSteps(problems), 0u) << "it has another GUID";
		EXPECT_EQ(problems.size(), 2u);
		tree.WriteProjectContent(winner, other + "Guid: 1f1e2d3c4b5a69788796a5b4c3d2e1f0\n");
		EXPECT_EQ(countSteps(problems), 0u) << "it is broken and names others";
		tree.WriteProjectContent(winner, text + "Guid: 1f1e2d3c4b5a69788796a5b4c3d2e1f0\n");
		EXPECT_EQ(countSteps(problems), 2u) << "it is broken and names this one";
		std::error_code ec;
		std::filesystem::remove(tree.Abs(winner), ec);
		EXPECT_EQ(countSteps(problems), 0u) << "it cannot be read";
		EXPECT_EQ(problems.size(), 2u);
		tree.WriteProjectContent(winner, text);
	}
}

// No event tells that a file is free again, so the lifecycle asks by itself; meanwhile both copies show their problem.
TEST(AssetRepairs, ACopiedPackWaitsWhileAnOriginalMetaIsHeldAndIsThenDedupedAsOne)
{
	CRepairTree tree("Зайнята мета");
	WritePack(tree);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	CopyPack(tree);
	rig.Scan("/Project/Pack2");
	const HANDLE holder = CreateFileW(
		tree.Abs("Pack/Skin.png.meta").c_str(), GENERIC_READ, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
		nullptr);
	ASSERT_NE(holder, INVALID_HANDLE_VALUE);
	rig.Settle();
	rig.Settle(1600u);
	const std::vector<SDiagnostic> held = rig.Problems(Meta003);
	EXPECT_EQ(held.size(), 2u) << rig.DescribeProblems().CStr();
	for (const SDiagnostic& problem : held)
	{
		EXPECT_EQ(rig.Repairs().GetFixIts(problem).size(), 1u) << problem.Subject.CStr();
	}
	EXPECT_EQ(tree.MetaGuid("Pack2/Rock.png"), MakeGuid(GuidA));
	EXPECT_EQ(tree.MetaGuid("Pack2/Skin.png"), MakeGuid(GuidB));
	EXPECT_EQ(rig.Registry->GetCounters().RepairsApplied, 0u);

	CloseHandle(holder);
	rig.Settle(100u);
	EXPECT_EQ(rig.Registry->GetCounters().RepairsApplied, 0u) << "it asks again after a while";
	rig.Settle(2000u);
	ExpectPackDeduped(tree, "free again");
	EXPECT_EQ(rig.Registry->GetCounters().RepairsApplied, 2u);
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
}

// Files go on arriving, and each of them starts a run that leaves the same copies out again. The wait for the holder does not
// grow with that: the copies are repaired soon after he lets go, which nothing tells.
TEST(AssetRepairs, OtherChangesDoNotPutOffTheRepairOfAHeldPack)
{
	CRepairTree tree("Зайнята мета і зміни");
	WritePack(tree);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	CopyPack(tree);
	rig.Scan("/Project/Pack2");
	const HANDLE holder = CreateFileW(
		tree.Abs("Pack/Skin.png.meta").c_str(), GENERIC_READ, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
		nullptr);
	ASSERT_NE(holder, INVALID_HANDLE_VALUE);
	rig.Settle();
	rig.Settle(1600u);
	ASSERT_EQ(rig.Problems(Meta003).size(), 2u) << rig.DescribeProblems().CStr();
	for (uint32 index = 0u; index < 3u; ++index)
	{
		const FString folder = FString::Format("Інше{}", index);
		tree.WritePng(FString::Format("{}/Нова.png", folder), 5u + index);
		tree.WriteMeta(FString::Format("{}/Нова.png", folder), MetaText(FString::Format("{:032x}", 0x700u + index)));
		rig.Scan(FString::Format("/Project/{}", folder));
		rig.Settle(10u);
	}
	EXPECT_EQ(rig.Registry->GetCounters().RepairsApplied, 0u);

	CloseHandle(holder);
	rig.Settle(2000u);
	ExpectPackDeduped(tree, "free again");
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
}

// The wait was not in vain when one of the holders had let go, so it stays as long as it was for the others.
TEST(AssetRepairs, TheWaitForAHeldPackGrowsOnlyWhileTheSameCopiesAreLeftOut)
{
	constexpr FStringLiteral kGuidLeaf = "6b7c8d9e0f1a42b3844c5d6e7f8091a2";
	CRepairTree tree("Дві зайняті мети");
	WritePack(tree);
	tree.WritePng("Лист.png", 6u);
	tree.WriteMeta("Лист.png", MetaText(kGuidLeaf));
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	CopyPack(tree);
	std::error_code ec;
	std::filesystem::copy_file(tree.Abs("Лист.png"), tree.Abs("Лист2.png"), ec);
	std::filesystem::copy_file(tree.Abs("Лист.png.meta"), tree.Abs("Лист2.png.meta"), ec);
	ASSERT_FALSE(ec) << ec.message();
	rig.Scan();
	const auto hold = [&tree] (FStringView Path)
	{
		return CreateFileW(
			tree.Abs(Path).c_str(), GENERIC_READ, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	};
	const HANDLE leaf = hold("Лист.png.meta");
	const HANDLE skin = hold("Pack/Skin.png.meta");
	ASSERT_TRUE(leaf != INVALID_HANDLE_VALUE && skin != INVALID_HANDLE_VALUE);
	rig.Settle();
	rig.Settle(1600u);
	for (const uint64 wait : { 1000u, 2000u, 4000u })
	{
		rig.Settle(wait);
	}
	EXPECT_EQ(rig.Problems(Meta003).size(), 3u) << rig.DescribeProblems().CStr();

	CloseHandle(leaf);
	rig.Settle(7900u);
	EXPECT_EQ(tree.MetaGuid("Лист2.png"), MakeGuid(kGuidLeaf)) << "it waits eight seconds by now";
	rig.Settle(100u);
	EXPECT_NE(tree.MetaGuid("Лист2.png"), MakeGuid(kGuidLeaf));
	EXPECT_EQ(rig.Problems(Meta003).size(), 2u) << rig.DescribeProblems().CStr();

	CloseHandle(skin);
	rig.Settle(8000u);
	ExpectPackDeduped(tree, "after eight seconds more");
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
}

TEST(AssetRepairs, EveryCrashPointOfTheDedupeOpRollsForwardToBothLosersAndOneRealKillDoesToo)
{
	CRepairTree tree("Збій дедуплікації");
	WritePack(tree);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	CopyPack(tree);
	rig.Scan("/Project/Pack2");
	const std::vector<SLifecycleAction> actions = PlanPackCopy(rig);
	ASSERT_EQ(actions.size(), 2u);
	const FString rockMeta = tree.Read("Pack2/Rock.png.meta");
	const FString skinMeta = tree.Read("Pack2/Skin.png.meta");
	CAssetWriter& writer = *rig.Repairs().GetWriter();

	// In-process, each crash point: stopped after k steps with the journal's Begin on disk, then rolled forward.
	for (uint32 stop = 0u; stop <= 2u; ++stop)
	{
		tree.WriteProjectContent("Pack2/Rock.png.meta", rockMeta);
		tree.WriteProjectContent("Pack2/Skin.png.meta", skinMeta);
		SAssetOp op;
		std::vector<SDiagnostic> problems;
		ASSERT_TRUE(PlanRepairOp(writer, rig.View(), actions, op, problems));
		ASSERT_EQ(op.Steps.size(), 2u);
		EXPECT_EQ(op.PlannedGuids.size(), 2u);
		writer.SetStopAfterStepForTest(stop);
		(void)writer.Run(op);
		writer.SetStopAfterStepForTest(~0u);
		const FString context = FString::Format("stopped after {}", stop);
		ASSERT_TRUE(writer.GetUnfinished().has_value()) << context.CStr();
		EXPECT_EQ(writer.GetUnfinished()->Op.PlannedGuids, op.PlannedGuids) << "no planned identity is lost";
		FString error;
		ASSERT_TRUE(writer.RollForward(&error)) << error.CStr();
		ExpectPackDeduped(tree, context);
	}

	// One real kill, mid-op: after the first loser's write.
	tree.WriteProjectContent("Pack2/Rock.png.meta", rockMeta);
	tree.WriteProjectContent("Pack2/Skin.png.meta", skinMeta);
	std::vector<FString> arguments = {
		FString(test::ChildModeSwitch) + "repair-dedupe-kill", FString::FromPath(tree.Tree.EngineDir()),
		FString::FromPath(tree.Tree.EngineContent()), FString::FromPath(tree.Tree.EngineConfig()),
		FString::FromPath(tree.Tree.ProjectDir()), "1"
	};
	for (const SLifecycleAction& action : actions)
	{
		arguments.push_back(action.Path);
		arguments.push_back(action.Remap.front().first.ToString());
		arguments.push_back(action.Guid.ToString());
	}
	test::CTestProcess child;
	FString error;
	ASSERT_TRUE(child.Start(platform::GetExecutablePath(), arguments, false, {}, &error)) << error.CStr();
	ASSERT_TRUE(test::WaitUntil([&child] { return child.ReadOutput().Contains("stopped") || !child.IsRunning(); }))
		<< child.ReadErrors().CStr();
	ASSERT_TRUE(child.ReadOutput().Contains("stopped")) << child.ReadOutput().CStr() << child.ReadErrors().CStr();
	child.Kill();
	child.Wait();
	ASSERT_TRUE(writer.GetUnfinished().has_value()) << "the killed process left its op in the journal";
	ASSERT_TRUE(writer.RollForward(&error)) << error.CStr();
	ExpectPackDeduped(tree, "killed after one step");
}

// ---------------- Plans that go stale (F1) ----------------

// A slow sync delivers the committed meta after its source, inside the window between a create's plan and its write: the
// committed GUID stays, nothing is refused, and the next run pairs it.
TEST(AssetRepairs, AMetaThatArrivesBetweenARepairsPlanAndItsWriteIsKept)
{
	CRepairTree tree("Запізнілий мета");
	tree.WritePng("a.png");
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	bool bHooked = false;
	rig.Repairs().GetWriter()->SetBeforeRunForTest([&] (const SAssetOp& Op)
	{
		bHooked = Op.Verb == FStringView("create-meta");
		tree.WriteMeta("a.png", MetaText(GuidA));
	});
	rig.Settle(1600u);
	EXPECT_TRUE(bHooked) << "the create was planned and run";
	EXPECT_EQ(tree.MetaGuid("a.png"), MakeGuid(GuidA)) << "the delivered meta is never replaced by a derived one";
	rig.Settle(100u);
	EXPECT_EQ(rig.GuidAt(P("a.png")), MakeGuid(GuidA));
	EXPECT_EQ(rig.StateOf(P("a.png")), EMetaState::Paired);
	EXPECT_EQ(rig.Registry->GetCounters().RepairsRefused, 0u);
	EXPECT_EQ(rig.Registry->GetCounters().RepairsApplied, 0u);
	EXPECT_TRUE(rig.Problems().empty()) << rig.DescribeProblems().CStr();
	for (const CRecordingVcsProvider::SCall& call : rig.Vcs.GetWriteCalls())
	{
		EXPECT_NE(call.Name, "Add");
	}
}

// The editor died between a create's Begin and its write; a pull then brought the meta it was about to create. Start's
// roll-forward keeps the pulled meta.
TEST(AssetRepairs, AStartUpRollForwardKeepsAMetaPulledAfterTheCrash)
{
	CRepairTree tree("Підтягнутий мета");
	tree.WritePng("a.png");
	(void)LeaveUnfinishedCreate(tree, "a.png");
	tree.WriteMeta("a.png", MetaText(GuidA));
	CRig rig(tree);
	rig.Open();
	EXPECT_EQ(tree.MetaGuid("a.png"), MakeGuid(GuidA));
	EXPECT_EQ(rig.GuidAt(P("a.png")), MakeGuid(GuidA));
	EXPECT_FALSE(rig.Repairs().GetWriter()->GetUnfinished().has_value()) << "the op is finished";
}


namespace
{
// Two copies that reference each other, so either loser of their dedupe holds a reference to the other.
void WriteTwins (const CRepairTree& Tree)
{
	Tree.WritePng("Twins/Rock.png", 4u);
	Tree.WriteMeta(
		"Twins/Rock.png",
		MetaText(GuidA, FString::Format("SubAssets:\n  Remap:\n    \"material:Other\": {{ $asset: {} }}\n", GuidB)));
	Tree.WritePng("Twins/Skin.png", 5u);
	Tree.WriteMeta(
		"Twins/Skin.png",
		MetaText(GuidB, FString::Format("SubAssets:\n  Remap:\n    \"material:Other\": {{ $asset: {} }}\n", GuidA)));
}

[[nodiscard]] FString OtherTarget (const CRepairTree& Tree, FStringView Relative)
{
	const std::optional<SAssetMeta> meta = Tree.ReadMeta(Relative);
	return meta.has_value()
		? FString(meta->SubAssets.GetRoot().Find("Remap").FindChild("material:Other").FindChild("$asset").GetText())
		: FString();
}
}


// A dedupe op over two losers is left in the journal after its first write (a sharing violation on the second, say). The
// next run sees only the second loser as a duplicate and plans it alone, with a narrower map; the writer finishes the first
// op instead of running that plan over it, so the second loser keeps its reference to the first one's copy.
TEST(AssetRepairs, ADedupeSetLeftHalfWrittenKeepsItsFullRemapWhenTheRestIsPlannedNarrower)
{
	CRepairTree tree("Половина набору");
	WriteTwins(tree);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	std::error_code ec;
	std::filesystem::copy(tree.Abs("Twins"), tree.Abs("Twins2"), std::filesystem::copy_options::recursive, ec);
	ASSERT_FALSE(ec) << ec.message();
	rig.Scan("/Project/Twins2");
	rig.Settle();
	rig.Repairs().GetWriter()->SetStopAfterStepForTest(1u);
	rig.Settle(1600u);
	rig.Settle(1600u);
	rig.Settle(1600u);

	const SGuid rock = MakeDedupeGuid(Salt, MakeGuid(GuidA), P("Twins2/Rock.png"));
	const SGuid skin = MakeDedupeGuid(Salt, MakeGuid(GuidB), P("Twins2/Skin.png"));
	EXPECT_EQ(tree.MetaGuid("Twins2/Rock.png"), rock);
	EXPECT_EQ(tree.MetaGuid("Twins2/Skin.png"), skin);
	EXPECT_EQ(OtherTarget(tree, "Twins2/Rock.png"), skin.ToString()) << "each copy references the other's copy";
	EXPECT_EQ(OtherTarget(tree, "Twins2/Skin.png"), rock.ToString()) << "each copy references the other's copy";
	EXPECT_EQ(OtherTarget(tree, "Twins/Rock.png"), FString(GuidB));
	EXPECT_FALSE(rig.Repairs().GetWriter()->GetUnfinished().has_value());
}

// The report of RunNow on such an op: refused, both losers alike, while somebody holds the second one's meta, for the next run
// has to finish it; applied when a later round of the same run did.
TEST(AssetRepairs, RunNowsReportSaysThatARepairStoppedHalfwayOrWasFinishedInALaterRound)
{
	for (const bool bHeld : { true, false })
	{
		SCOPED_TRACE(bHeld ? "held" : "let go");
		CRepairTree tree("Спинений набір");
		WriteTwins(tree);
		CRig rig(tree);
		rig.Open();
		rig.Settle();
		std::error_code ec;
		std::filesystem::copy(tree.Abs("Twins"), tree.Abs("Twins2"), std::filesystem::copy_options::recursive, ec);
		ASSERT_FALSE(ec) << ec.message();
		rig.Scan("/Project/Twins2");
		HANDLE holder = INVALID_HANDLE_VALUE;
		rig.Repairs().GetWriter()->SetStopAfterStepForTest(1u, [&]
		{
			if (bHeld)
			{
				holder = CreateFileW(
					tree.Abs("Twins2/Skin.png.meta").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
					FILE_ATTRIBUTE_NORMAL, nullptr);
				EXPECT_NE(holder, INVALID_HANDLE_VALUE);
			}
		});
		const SRepairReport report = rig.Repairs().RunNow(SRepairOptions {});
		if (bHeld)
		{
			CloseHandle(holder);
		}
		EXPECT_NE(tree.MetaGuid("Twins2/Rock.png"), MakeGuid(GuidA)) << "it is written";
		EXPECT_EQ(tree.MetaGuid("Twins2/Skin.png") == MakeGuid(GuidB), bHeld);
		EXPECT_EQ(rig.Repairs().GetWriter()->GetUnfinished().has_value(), bHeld);
		EXPECT_GE(report.Planned.size(), 2u);
		for (const SLifecycleAction& action : report.Planned)
		{
			EXPECT_EQ(GetRepairOutcome(report, action), bHeld ? ERepairOutcome::Refused : ERepairOutcome::Applied)
				<< action.Path.CStr();
			EXPECT_TRUE(!bHeld || DescribeRefusal(report, action).Contains("halfway")) << action.Path.CStr();
		}
		EXPECT_EQ(report.Applied, bHeld ? 0u : 2u);
		EXPECT_EQ(report.Refused, bHeld ? 2u : 0u);
		const auto whys = std::count_if(
			report.Problems.begin(), report.Problems.end(),
			[] (const SDiagnostic& Problem) { return Problem.Severity == ESeverity::Error && Problem.Code == 0u; });
		EXPECT_EQ(whys, bHeld ? 1 : 0) << "once: the refusal of what was planned again says it";
	}
}

// A copied material that references what was copied with it is written last, after both metas. When that write fails, no GUID is a
// duplicate any more and no later round has anything to refuse: the report itself has to say why the operation stopped, as an
// error, or a run that left the copy on the original's base would end as a clean one.
TEST(AssetRepairs, RunNowsReportSaysWhyARepairStoppedHalfwayWhenNothingIsLeftToPlan)
{
	CRepairTree tree("Незаписаний матеріал");
	tree.WriteProjectContent("Mats/Base.frt", "$type: frt.Material\n$version: 4\nroughness: 0.5\n");
	tree.WriteMeta("Mats/Base.frt", MetaText(GuidA));
	const FString child = FString::Format(
		"$type: frt.Material\n$version: 4\nbase: {{ $asset: {}, path: /Project/Mats/Base.frt }}\nmetallic: 1\n", GuidA);
	tree.WriteProjectContent("Mats/Child.frt", child);
	tree.WriteMeta("Mats/Child.frt", MetaText(GuidB));
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	std::error_code ec;
	std::filesystem::copy(tree.Abs("Mats"), tree.Abs("Mats2"), std::filesystem::copy_options::recursive, ec);
	ASSERT_FALSE(ec) << ec.message();
	rig.Scan("/Project/Mats2");
	rig.Repairs().GetWriter()->SetStopAfterStepForTest(2u);
	const SRepairReport report = rig.Repairs().RunNow(SRepairOptions {});

	EXPECT_NE(tree.MetaGuid("Mats2/Base.frt"), MakeGuid(GuidA));
	EXPECT_NE(tree.MetaGuid("Mats2/Child.frt"), MakeGuid(GuidB));
	EXPECT_EQ(tree.Read("Mats2/Child.frt"), child) << "the write that failed";
	EXPECT_TRUE(rig.Problems(Meta003).empty()) << rig.DescribeProblems().CStr();
	ASSERT_EQ(report.Planned.size(), 2u);
	for (const SLifecycleAction& action : report.Planned)
	{
		EXPECT_EQ(GetRepairOutcome(report, action), ERepairOutcome::Refused) << action.Path.CStr();
		EXPECT_TRUE(DescribeRefusal(report, action).Contains("halfway")) << action.Path.CStr();
	}
	const auto why = std::find_if(
		report.Problems.begin(), report.Problems.end(),
		[] (const SDiagnostic& Problem) { return Problem.Message.Contains("stopped by a test"); });
	ASSERT_NE(why, report.Problems.end()) << "nothing says why";
	EXPECT_EQ(why->Severity, ESeverity::Error);
	EXPECT_EQ(why->Code, 0u);
	EXPECT_TRUE(why->Message.Contains("a part of it is done")) << why->Message.CStr();

	// What the report promises: the next one finishes it.
	FString error;
	ASSERT_TRUE(rig.Repairs().GetWriter()->RollForward(&error)) << error.CStr();
	EXPECT_EQ(tree.Read("Mats2/Child.frt"), child.Replace(GuidA, tree.MetaGuid("Mats2/Base.frt").ToString()));
}

// ---------------- Through the file watcher ----------------

TEST(AssetRepairs, ALiveRegistryCreatesAMetaForAFileTheWatcherReportsWithItsOwnClock)
{
	CRepairTree tree("Наживо");
	SFileWatcherSettings settings;
	settings.SettleMs = 20u;
	settings.VcsSettleMs = 30u;
	CFileWatcherService watcher(settings);
	CRig rig(tree, [&] (SLifecycleDesc& Lifecycle, SAssetRegistryDesc& Desc)
	{
		Lifecycle.bLive = true;
		Lifecycle.Settings.MetaCreationDelayMs = 40u;
		Lifecycle.Settings.RemoveGraceMs = 20u;
		Lifecycle.Settings.VcsSettleMs = 30u;
		Desc.Watcher = &watcher;
	});
	for (const SMount& mount : rig.Desc.Mounts->GetMounts())
	{
		watcher.AddMount(mount.ContentDir);
		watcher.AddMount(mount.RulesFile.parent_path());
	}
	rig.Open();
	tree.WritePng("Textures/a.png");
	const bool bCreated = test::WaitUntil([&]
	{
		watcher.Pump();
		rig.Pool.PumpCompletions();
		rig.Registry->Pump();
		return tree.Exists("Textures/a.png.meta") && rig.StateOf(P("Textures/a.png")) == EMetaState::Paired;
	});
	ASSERT_TRUE(bCreated) << rig.DescribeProblems().CStr();
	EXPECT_EQ(tree.MetaGuid("Textures/a.png"), DerivedGuid(P("Textures/a.png")));
	EXPECT_EQ(rig.GuidAt(P("Textures/a.png")), DerivedGuid(P("Textures/a.png")));
	rig.Registry->ShutDown();
	rig.Registry.reset();
}

// ---------------- The queue of operations ----------------


namespace
{
hash::SContentHash HashOfFile (const CRepairTree& Tree, FStringView MountPath)
{
	return hash::HashContent(Tree.Read(MountPath.RightChop(FStringView("/Project/").Len())).AsBytes());
}

SAssetOpStep MakeFileStep (const CRepairTree& Tree, EAssetOpStep Kind, FStringView From, FStringView To = FStringView())
{
	SAssetOpStep step;
	step.Kind = Kind;
	step.Path = FString(From);
	step.ToPath = FString(To);
	step.Hash = HashOfFile(Tree, From);
	return step;
}

SAssetOp MakeQueueOp (FStringView Verb, std::vector<SAssetOpStep> Steps)
{
	SAssetOp op;
	op.Id = SGuid::NewRandom();
	op.Verb = FString(Verb);
	op.Steps = std::move(Steps);
	return op;
}

// A file and its meta, moved together.
SAssetOp MakePairMove (const CRepairTree& Tree, FStringView From, FStringView To)
{
	return MakeQueueOp(
		"move",
		{
			MakeFileStep(Tree, EAssetOpStep::Move, From, To),
			MakeFileStep(Tree, EAssetOpStep::Move, GetMetaPath(From), GetMetaPath(To))
		});
}

SAssetOp MakePairTrash (const CRepairTree& Tree, FStringView Path)
{
	return MakeQueueOp(
		"delete",
		{ MakeFileStep(Tree, EAssetOpStep::Trash, Path), MakeFileStep(Tree, EAssetOpStep::Trash, GetMetaPath(Path)) });
}

void WritePair (const CRepairTree& Tree, FStringView Relative, FStringView Guid, uint32 Size = 4u)
{
	Tree.WritePng(Relative, Size);
	Tree.WriteMeta(Relative, MetaText(Guid));
}


// What OnDone told, in the order of the telling.
struct Told_T
{
	std::vector<AssetOpOutcome_D> Outcomes;

	[[nodiscard]] std::function<void(const AssetOpOutcome_D&)> Listen ()
	{
		return [this] (const AssetOpOutcome_D& Outcome) { Outcomes.push_back(Outcome); };
	}

	[[nodiscard]] FString Describe () const
	{
		FString text;
		for (const AssetOpOutcome_D& outcome : Outcomes)
		{
			text += FString::Format("{}: state {}", outcome.Ticket, static_cast<uint32>(outcome.State));
			for (const SDiagnostic& problem : outcome.Problems)
			{
				text += FString::Format("; {}", problem.Message);
			}
			text += "\n";
		}
		return text;
	}
};


using OpMaker_T = std::function<SAssetOp(const CRegistryView&)>;

AssetOpRequest_D MakeRequest (Told_T& Told, OpMaker_T Make, uint32 MaxReplans = 0u)
{
	AssetOpRequest_D request;
	request.Mount = ProjectMountId;
	request.Make = [make = std::move(Make)] (
		const CAssetWriter&,
		const CRegistryView& View,
		SAssetOp& OutOp,
		std::vector<SDiagnostic>&)
	{
		OutOp = make(View);
		return true;
	};
	request.OnDone = Told.Listen();
	request.MaxReplans = MaxReplans;
	return request;
}

AssetOpRequest_D MakeUndoRequest (Told_T& Told, const AssetOpOutcome_D& Undone)
{
	EXPECT_EQ(Undone.Inverses.size(), 1u) << Undone.WhyNoInverse.CStr();
	AssetOpRequest_D request;
	request.Mount = ProjectMountId;
	request.Op = !Undone.Inverses.empty() ? Undone.Inverses.front() : SAssetOp();
	request.OnDone = Told.Listen();
	return request;
}

[[nodiscard]] FString GetLastProblem (const AssetOpOutcome_D& Outcome)
{
	return Outcome.Problems.empty() ? FString("no problem") : Outcome.Problems.back().Message;
}

[[nodiscard]] bool IsFolder (const std::filesystem::path& Path)
{
	const std::optional<platform::SFileStat> stat = platform::Stat(Path);
	return stat.has_value() && stat->bDirectory;
}
}


TEST(AssetRepairs, QueuedOpsRunInTheOrderSubmittedEachPlannedOverWhatTheLastOneLeft)
{
	CRepairTree tree("Черга");
	WritePair(tree, "a.png", GuidA);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	const FString png = tree.Read("a.png");
	Told_T told;
	std::vector<bool> seen;   // the plan's view holds what the op before it left
	const auto guidAt = [] (const CRegistryView& View, FStringView Path)
	{
		const std::optional<SStoredFile> stored = FindStoredFile(View, Path);
		return stored.has_value() ? stored->Guid : SGuid {};
	};
	CAssetRepairs& repairs = rig.Repairs();
	EXPECT_TRUE(repairs.AreProvidersSettled());
	const uint64 first = repairs.SubmitOp(MakeRequest(told, [&] (const CRegistryView& View)
	{
		seen.push_back(guidAt(View, "/Project/a.png") == MakeGuid(GuidA));
		return MakePairMove(tree, "/Project/a.png", "/Project/b.png");
	}));
	const uint64 second = repairs.SubmitOp(MakeRequest(told, [&] (const CRegistryView& View)
	{
		seen.push_back(
			guidAt(View, "/Project/b.png") == MakeGuid(GuidA) && !FindStoredFile(View, "/Project/a.png").has_value());
		return MakePairMove(tree, "/Project/b.png", "/Project/c.png");
	}));
	const uint64 third = repairs.SubmitOp(MakeRequest(told, [&] (const CRegistryView& View)
	{
		seen.push_back(guidAt(View, "/Project/c.png") == MakeGuid(GuidA));
		return MakePairTrash(tree, "/Project/c.png");
	}));
	EXPECT_LT(first, second);
	EXPECT_LT(second, third);
	EXPECT_EQ(repairs.CountOps(), 3u);
	EXPECT_TRUE(told.Outcomes.empty()) << "nothing is told inside SubmitOp";
	ASSERT_TRUE(repairs.WaitForOps(30.0)) << told.Describe().CStr();
	EXPECT_EQ(repairs.CountOps(), 0u);
	EXPECT_EQ(seen, (std::vector<bool> { true, true, true }));
	ASSERT_EQ(told.Outcomes.size(), 3u);
	for (const AssetOpOutcome_D& outcome : told.Outcomes)
	{
		EXPECT_EQ(outcome.State, AssetOpState_E::Applied) << told.Describe().CStr();
		EXPECT_EQ(outcome.Replans, 0u);
		EXPECT_EQ(outcome.Inverses.size(), 1u) << outcome.WhyNoInverse.CStr();
	}
	EXPECT_EQ(told.Outcomes[0].Ticket, first);
	EXPECT_EQ(told.Outcomes[2].Ticket, third);
	EXPECT_FALSE(tree.Exists("c.png"));

	// Undone, the last first, and then done again: an undo's inverse is the redo.
	Told_T undone;
	for (size_t index = 3u; index-- > 0u;)
	{
		(void)repairs.SubmitOp(MakeUndoRequest(undone, told.Outcomes[index]));
	}
	ASSERT_TRUE(repairs.WaitForOps(30.0));
	ASSERT_EQ(undone.Outcomes.size(), 3u);
	EXPECT_EQ(undone.Outcomes[2].State, AssetOpState_E::Applied) << undone.Describe().CStr();
	EXPECT_EQ(tree.Read("a.png"), png);
	EXPECT_EQ(tree.MetaGuid("a.png"), MakeGuid(GuidA));
	Told_T redone;
	for (size_t index = 3u; index-- > 0u;)
	{
		(void)repairs.SubmitOp(MakeUndoRequest(redone, undone.Outcomes[index]));
	}
	ASSERT_TRUE(repairs.WaitForOps(30.0));
	EXPECT_EQ(redone.Outcomes.back().State, AssetOpState_E::Applied) << redone.Describe().CStr();
	EXPECT_FALSE(tree.Exists("a.png"));
	EXPECT_FALSE(tree.Exists("c.png"));
}

// A person's command does not wait until the registry has read everything: 500 new files are on their way, and one more
// cannot be read at all, because another program holds it.
TEST(AssetRepairs, ACommandDoesNotWaitForAnIdleRegistry)
{
	CRepairTree tree("Не чекає");
	WritePair(tree, "Тека/a.png", GuidA);
	CRig rig(tree, [] (SLifecycleDesc&, SAssetRegistryDesc& Desc)
	{
		Desc.RetryDelayMs = 60000u;   // the held file is asked for again long after this test
	});
	rig.Open();
	rig.Settle();
	for (uint32 index = 0u; index < 500u; ++index)
	{
		tree.WritePng(FString::Format("Нові/{}.png", index), 4u + index);
	}
	tree.WritePng("Нові/held.png");
	const HANDLE holder = CreateFileW(
		tree.Abs("Нові/held.png").c_str(), GENERIC_READ, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	ASSERT_NE(holder, INVALID_HANDLE_VALUE);
	const FString paths[] = { FString("/Project/Нові") };
	EXPECT_FALSE(rig.Registry->ScanPathsSynchronous(paths, 0.0)) << "asked for, and not waited for";

	Told_T told;
	bool bIdleWhenDone = true;
	AssetOpRequest_D request = MakeRequest(
		told, [&] (const CRegistryView&) { return MakePairMove(tree, "/Project/Тека/a.png", "/Project/Тека/b.png"); });
	request.OnDone = [&, tell = told.Listen()] (const AssetOpOutcome_D& Outcome)
	{
		bIdleWhenDone = rig.Registry->IsIdle();
		tell(Outcome);
	};
	(void)rig.Repairs().SubmitOp(std::move(request));
	EXPECT_TRUE(rig.Repairs().WaitForOps(20.0));
	ASSERT_EQ(told.Outcomes.size(), 1u);
	EXPECT_EQ(told.Outcomes[0].State, AssetOpState_E::Applied) << told.Describe().CStr();
	EXPECT_FALSE(bIdleWhenDone);
	EXPECT_EQ(tree.MetaGuid("Тека/b.png"), MakeGuid(GuidA));

	// The next one waits for what this one touched, but not for ever: that scan stands behind the one of the held file.
	(void)rig.Repairs().SubmitOp(MakeRequest(
		told, [&] (const CRegistryView&) { return MakePairMove(tree, "/Project/Тека/b.png", "/Project/Тека/c.png"); }));
	EXPECT_TRUE(rig.Repairs().WaitForOps(20.0));
	ASSERT_EQ(told.Outcomes.size(), 2u);
	EXPECT_EQ(told.Outcomes[1].State, AssetOpState_E::Applied) << told.Describe().CStr();
	EXPECT_FALSE(rig.Registry->IsIdle());
	EXPECT_EQ(tree.MetaGuid("Тека/c.png"), MakeGuid(GuidA));
	CloseHandle(holder);
}

TEST(AssetRepairs, AStaleOpIsPlannedAgainAsOftenAsItAskedForAndAnUndoNever)
{
	CRepairTree tree("Знову план");
	WritePair(tree, "a.png", GuidA);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	uint32 plans = 0u;
	const auto rewrite = [&] (const CRegistryView&)
	{
		++plans;
		SAssetOpStep step;
		step.Kind = EAssetOpStep::WriteFile;
		step.Path = "/Project/a.png.meta";
		const FString text = tree.Read("a.png.meta") + "Labels: [наша]\n";
		step.Bytes.assign(text.AsBytes().begin(), text.AsBytes().end());
		step.Prior = EAssetOpPrior::Holds;
		step.PriorHash = HashOfFile(tree, "/Project/a.png.meta");
		return MakeQueueOp("set-meta", { step });
	};
	uint32 changes = 0u;
	std::function<void(const SAssetOp&)> change = [&] (const SAssetOp&)
	{
		tree.WriteMeta("a.png", MetaText(GuidA, FString::Format("# {}\n", ++changes)));
	};
	Told_T told;
	rig.Repairs().GetWriter()->SetBeforeRunForTest(change);
	(void)rig.Repairs().SubmitOp(MakeRequest(told, rewrite, 2u));
	ASSERT_TRUE(rig.Repairs().WaitForOps(30.0));
	ASSERT_EQ(told.Outcomes.size(), 1u);
	EXPECT_EQ(told.Outcomes[0].State, AssetOpState_E::Applied) << told.Describe().CStr();
	EXPECT_EQ(told.Outcomes[0].Replans, 1u);
	EXPECT_EQ(plans, 2u);
	EXPECT_TRUE(tree.Read("a.png.meta").Contains("# 1\nLabels: [наша]")) << tree.Read("a.png.meta").CStr();

	// Somebody writes the file before each run: three plans, and then it is given up.
	plans = 0u;
	std::function<SAssetOp(const CRegistryView&)> chased = [&] (const CRegistryView& View)
	{
		SAssetOp op = rewrite(View);
		change(op);
		return op;
	};
	(void)rig.Repairs().SubmitOp(MakeRequest(told, chased, 2u));
	ASSERT_TRUE(rig.Repairs().WaitForOps(30.0));
	ASSERT_EQ(told.Outcomes.size(), 2u);
	EXPECT_EQ(told.Outcomes[1].State, AssetOpState_E::NotApplied) << told.Describe().CStr();
	EXPECT_EQ(told.Outcomes[1].Replans, 2u);
	EXPECT_TRUE(told.Outcomes[1].Inverses.empty());
	EXPECT_EQ(plans, 3u);
	EXPECT_FALSE(tree.Read("a.png.meta").Contains("наша"));

	// The undo of the first write finds the file saved since: once, and nothing is written.
	const FString saved = tree.Read("a.png.meta");
	(void)rig.Repairs().SubmitOp(MakeUndoRequest(told, told.Outcomes[0]));
	ASSERT_TRUE(rig.Repairs().WaitForOps(30.0));
	ASSERT_EQ(told.Outcomes.size(), 3u);
	EXPECT_EQ(told.Outcomes[2].State, AssetOpState_E::NotApplied);
	EXPECT_EQ(told.Outcomes[2].Report.Changed, std::vector<FString> { "/Project/a.png.meta" });
	EXPECT_EQ(tree.Read("a.png.meta"), saved);
	// Both are over, so neither is told as if somebody would try again; both say which file it was, and what became of it.
	for (const size_t index : { size_t(1u), size_t(2u) })
	{
		// What the file held before the first write is in the folder of that one alone, and the undo would have brought it back.
		ASSERT_EQ(told.Outcomes[index].Problems.size(), index) << told.Describe().CStr();
		const FString& message = told.Outcomes[index].Problems[0].Message;
		EXPECT_FALSE(message.Contains("planned again")) << message.CStr();
		EXPECT_TRUE(message.Contains("'/Project/a.png.meta'")) << message.CStr();
		EXPECT_TRUE(message.Contains("it changed, or is gone")) << message.CStr();
		EXPECT_TRUE(message.EndsWith("nothing was written")) << message.CStr();
	}
	EXPECT_TRUE(told.Outcomes[2].Problems[1].Message.StartsWith(
		"'/Project/a.png.meta' as it was before is nowhere but in 'Local/Assets/Undo/"))
		<< told.Describe().CStr();
}

// Each of the refusals comes before anything is written or asked of the VCS.
TEST(AssetRepairs, AnOpIsRefusedWhileTheVcsRewritesTheTreeByItsOwnerAndWhereNothingIsWritten)
{
	CRepairTree tree("Відмови");
	WritePair(tree, "a.png", GuidA);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	Told_T told;
	const OpMaker_T move = [&] (const CRegistryView&)
	{
		return MakePairMove(tree, "/Project/a.png", "/Project/b.png");
	};
	rig.Vcs.SetBusy(true, true);
	const FString sentence = "Recording is changing the files right now: try again when it is done";
	EXPECT_EQ(rig.Repairs().GetRewriteRefusal(ProjectMountId), sentence);
	(void)rig.Repairs().SubmitOp(MakeRequest(told, move));
	ASSERT_TRUE(rig.Repairs().WaitForOps(30.0));
	ASSERT_EQ(told.Outcomes.size(), 1u);
	EXPECT_EQ(told.Outcomes[0].State, AssetOpState_E::Refused);
	EXPECT_EQ(told.Outcomes[0].Problems.size(), 1u);
	EXPECT_EQ(GetLastProblem(told.Outcomes[0]), sentence);
	EXPECT_EQ(told.Outcomes[0].HeldMount, ProjectMountId);

	AssetOpRequest_D edited = MakeRequest(told, move);
	edited.OnStart = [] (const SAssetOp& Op, std::vector<SDiagnostic>& OutProblems)
	{
		EXPECT_EQ(Op.Steps.size(), 2u);
		SDiagnostic problem;
		problem.Message = "the document was edited since";
		OutProblems.push_back(std::move(problem));
		return false;
	};
	rig.Vcs.SetBusy(true, false);   // a merge that is not committed: its tree holds still
	EXPECT_EQ(rig.Repairs().GetRewriteRefusal(ProjectMountId), FString());
	(void)rig.Repairs().SubmitOp(std::move(edited));
	AssetOpRequest_D engine = MakeRequest(told, move);
	engine.Mount = EngineMountId;
	(void)rig.Repairs().SubmitOp(std::move(engine));
	ASSERT_TRUE(rig.Repairs().WaitForOps(30.0));
	ASSERT_EQ(told.Outcomes.size(), 3u);
	EXPECT_EQ(told.Outcomes[1].State, AssetOpState_E::Refused);
	EXPECT_EQ(GetLastProblem(told.Outcomes[1]), "the document was edited since");
	EXPECT_EQ(told.Outcomes[1].HeldMount, InvalidMountId);
	EXPECT_EQ(told.Outcomes[2].State, AssetOpState_E::Refused);
	EXPECT_EQ(GetLastProblem(told.Outcomes[2]), "this process does not write /Engine");
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
	EXPECT_TRUE(tree.Exists("a.png"));

	(void)rig.Repairs().SubmitOp(MakeRequest(told, move));
	ASSERT_TRUE(rig.Repairs().WaitForOps(30.0));
	EXPECT_EQ(told.Outcomes.back().State, AssetOpState_E::Applied) << told.Describe().CStr();

	// Dropped before it starts: nobody is told, and nothing is done.
	(void)rig.Repairs().SubmitOp(MakeRequest(
		told, [&] (const CRegistryView&) { return MakePairMove(tree, "/Project/b.png", "/Project/a.png"); }));
	rig.Repairs().PumpOps();
	rig.Repairs().DropOps();
	ASSERT_TRUE(rig.Repairs().WaitForOps(30.0));
	EXPECT_EQ(told.Outcomes.size(), 4u);
	EXPECT_TRUE(tree.Exists("b.png"));
}

// While nobody knows whether the VCS rewrites the tree, nothing is written and nobody is refused; no frame waits to learn it.
// (Fails where not known counts for a rewrite, and where it counts for none.)
TEST(AssetRepairs, UntilItIsKnownWhatTheVcsDoesNothingIsWrittenAndNothingRefused)
{
	CRepairTree tree("Невідомо");
	WritePair(tree, "a.png", GuidA);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	CAssetRepairs& repairs = rig.Repairs();
	const auto frames = [&] (const std::function<bool()>& Done)
	{
		return test::WaitUntil([&]
		{
			rig.Pool.PumpCompletions();
			rig.Registry->Pump();
			repairs.Tick(rig.Now += 5u);
			return Done();
		});
	};
	const auto pass = [&]
	{
		uint32 count = 0u;
		return frames([&] { return ++count > 60u; });
	};

	// ---- A repair ----

	rig.Vcs.SetUnknown(true);
	tree.WritePng("Нова.png", 5u);
	rig.Scan();
	const uint32 waited = rig.Vcs.CountWaitingAsks();
	ASSERT_TRUE(pass());
	rig.Now += 5000u;   // its delay is over
	ASSERT_TRUE(pass());
	EXPECT_FALSE(tree.Exists("Нова.png.meta"));
	// It is known when the repair is planned, and not any more when its writes would start: they wait, and are not planned
	// again and again.
	rig.Vcs.SetUnknown(false);
	const uint64 runs = repairs.GetStats().Runs;
	ASSERT_TRUE(frames([&] { return repairs.GetStats().Runs != runs || repairs.IsWorking(); }));
	rig.Vcs.SetUnknown(true);
	ASSERT_TRUE(pass());
	EXPECT_FALSE(tree.Exists("Нова.png.meta"));
	EXPECT_LE(repairs.GetStats().Runs, runs + 1u);
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
	rig.Vcs.SetUnknown(false);
	EXPECT_TRUE(frames([&] { return tree.Exists("Нова.png.meta") && !repairs.IsWorking(); }));
	ASSERT_TRUE(pass());

	// ---- A person's operation, which only a real rewrite refuses ----

	Told_T told;
	const OpMaker_T move = [&] (const CRegistryView&)
	{
		return MakePairMove(tree, "/Project/a.png", "/Project/b.png");
	};
	rig.Vcs.ClearCalls();
	rig.Vcs.SetUnknown(true);
	EXPECT_FALSE(repairs.GetRewriteRefusal(ProjectMountId).has_value());
	(void)repairs.SubmitOp(MakeRequest(told, move));
	ASSERT_TRUE(pass());
	EXPECT_TRUE(told.Outcomes.empty()) << told.Describe().CStr();
	EXPECT_EQ(repairs.CountOps(), 1u);
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
	rig.Vcs.SetBusy(true, true);
	rig.Vcs.SetUnknown(false);
	ASSERT_TRUE(frames([&] { return !told.Outcomes.empty(); }));
	EXPECT_EQ(told.Outcomes[0].State, AssetOpState_E::Refused);
	EXPECT_EQ(told.Outcomes[0].HeldMount, ProjectMountId);

	rig.Vcs.SetBusy(false, false);
	rig.Vcs.SetUnknown(true);
	repairs.GetWriter()->SetStopAfterStepForTest(1u);
	(void)repairs.SubmitOp(MakeRequest(told, move));
	ASSERT_TRUE(pass());
	EXPECT_EQ(told.Outcomes.size(), 1u);
	rig.Vcs.SetUnknown(false);
	ASSERT_TRUE(frames([&] { return told.Outcomes.size() == 2u; }));
	EXPECT_EQ(told.Outcomes[1].State, AssetOpState_E::Unfinished) << told.Describe().CStr();

	// ---- The rest of one that stopped halfway ----

	const std::vector<UnfinishedOp_D> lines = repairs.GetUnfinishedOps();
	ASSERT_EQ(lines.size(), 1u);
	Told_T retried;
	rig.Vcs.SetUnknown(true);
	(void)repairs.SubmitRetry(lines[0].Mount, lines[0].Id, retried.Listen());
	ASSERT_TRUE(pass());
	EXPECT_TRUE(retried.Outcomes.empty()) << retried.Describe().CStr();
	rig.Vcs.SetUnknown(false);
	ASSERT_TRUE(frames([&] { return !retried.Outcomes.empty(); }));
	EXPECT_EQ(retried.Outcomes[0].State, AssetOpState_E::Applied) << retried.Describe().CStr();
	EXPECT_TRUE(tree.Exists("b.png.meta"));
	EXPECT_EQ(rig.Vcs.CountWaitingAsks(), waited);

	// ---- One that is dropped while it waits ----

	told.Outcomes.clear();
	rig.Vcs.SetUnknown(true);
	(void)repairs.SubmitOp(MakeRequest(
		told, [&] (const CRegistryView&) { return MakePairMove(tree, "/Project/b.png", "/Project/c.png"); }));
	ASSERT_TRUE(pass());
	repairs.DropOps();
	rig.Vcs.SetUnknown(false);
	(void)repairs.SubmitOp(MakeRequest(
		told, [&] (const CRegistryView&) { return MakePairMove(tree, "/Project/b.png", "/Project/d.png"); }));
	ASSERT_TRUE(frames([&] { return !told.Outcomes.empty(); }));
	EXPECT_EQ(told.Outcomes[0].State, AssetOpState_E::Applied) << told.Describe().CStr();
	EXPECT_TRUE(tree.Exists("d.png"));
	EXPECT_FALSE(tree.Exists("c.png"));

	// ---- A verb asks once and goes on: it waits for the answer itself ----

	rig.Vcs.SetUnknown(true);
	const uint32 asked = rig.Vcs.CountWaitingAsks();
	tree.WritePng("Ще.png", 7u);
	rig.Scan();
	(void)repairs.SubmitOp(MakeRequest(
		told, [&] (const CRegistryView&) { return MakePairMove(tree, "/Project/d.png", "/Project/e.png"); }));
	rig.Settle();
	rig.Settle(5000u);   // the delay of a new file's meta is over
	EXPECT_TRUE(tree.Exists("Ще.png.meta"));
	EXPECT_TRUE(tree.Exists("e.png")) << told.Describe().CStr();
	EXPECT_GT(rig.Vcs.CountWaitingAsks(), asked);
}

// An operation of hundreds of files, its undo and the metas of new files are no checkout: nobody waits until they are over.
// (Fails where the watcher knows only of the bytes that are written.)
TEST(AssetRepairs, OperationsAndRepairsOnManyFilesHoldNothingBack)
{
	constexpr uint32 kFiles = 90u;   // three changes and more each, and 256 are a checkout
	CRepairTree tree("Багато");
	const auto pathOf = [] (FStringView Folder, uint32 File)
	{
		return FString::Format("/Project/{}/{}.png", Folder, File);
	};
	for (uint32 file = 0u; file < kFiles; ++file)
	{
		WritePair(tree, FString::Format("Стара/{}.png", file), SGuid::NewRandom().ToString());
	}
	SFileWatcherSettings settings;
	settings.VcsSettleMs = 300u;
	CFileWatcherService watcher(settings);
	CRig rig(tree, [&] (SLifecycleDesc& Lifecycle, SAssetRegistryDesc& Desc)
	{
		Lifecycle.bLive = true;
		Lifecycle.Settings.MetaCreationDelayMs = 100u;
		Desc.Watcher = &watcher;
	});
	std::error_code ec;
	std::filesystem::create_directories(tree.Tree.Root / "Кошик", ec);
	rig.Vcs.SetTrashFolder(tree.Tree.Root / "Кошик");
	for (const SMount& mount : rig.Desc.Mounts->GetMounts())
	{
		watcher.AddMount(mount.ContentDir);
	}
	rig.Open();
	rig.Settle();
	const auto frames = [&] (const std::function<bool()>& Done)
	{
		return test::WaitUntil([&]
		{
			watcher.Pump();
			rig.Pool.PumpCompletions();
			rig.Registry->Pump();
			return Done();
		}, std::chrono::seconds(60));
	};
	Told_T told;
	const auto run = [&] (AssetOpRequest_D Request)
	{
		const uint64 events = watcher.GetStats().Events;
		const size_t count = told.Outcomes.size() + 1u;
		(void)rig.Repairs().SubmitOp(std::move(Request));
		EXPECT_TRUE(
			frames([&] { return told.Outcomes.size() == count && watcher.IsIdle() && rig.Registry->IsIdle(); }));
		EXPECT_EQ(told.Outcomes.back().State, AssetOpState_E::Applied) << told.Describe().CStr();
		EXPECT_GT(watcher.GetStats().Events, events + settings.BurstEvents);
		EXPECT_EQ(watcher.GetStats().Bursts, 0u);
	};
	const auto forEachFile =
		[&] (std::vector<SAssetOpStep>& Steps, const std::function<SAssetOpStep(const FString&)>& Make)
	{
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			const FString path = pathOf("Нова", file);
			Steps.push_back(Make(path));
			Steps.push_back(Make(GetMetaPath(path)));
		}
	};

	run(MakeRequest(told, [&] (const CRegistryView&)
	{
		std::vector<SAssetOpStep> steps = { MakeFileStep(tree, EAssetOpStep::MakeFolder, "/Project/Нова") };
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			const FString from = pathOf("Стара", file);
			const FString to = pathOf("Нова", file);
			steps.push_back(MakeFileStep(tree, EAssetOpStep::Move, from, to));
			steps.push_back(MakeFileStep(tree, EAssetOpStep::Move, GetMetaPath(from), GetMetaPath(to)));
		}
		steps.push_back(MakeFileStep(tree, EAssetOpStep::RemoveEmptyFolder, "/Project/Стара"));
		return MakeQueueOp("move", std::move(steps));
	}));
	const AssetOpOutcome_D moved = told.Outcomes.back();
	run(MakeUndoRequest(told, moved));
	run(MakeUndoRequest(told, AssetOpOutcome_D(told.Outcomes.back())));
	run(MakeRequest(told, [&] (const CRegistryView&)
	{
		std::vector<SAssetOpStep> steps;
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			const FString from = pathOf("Нова", file);
			const FString to = FString::Format("/Project/Нова/{} копія.png", file);
			steps.push_back(MakeFileStep(tree, EAssetOpStep::CopyFile, from, to));
			SAssetOpStep& meta = steps.emplace_back();
			meta.Kind = EAssetOpStep::WriteFile;
			meta.Path = GetMetaPath(to);
			const FString text = MetaText(SGuid::NewRandom().ToString());
			meta.Bytes.assign(text.AsBytes().begin(), text.AsBytes().end());
			meta.Prior = EAssetOpPrior::Absent;
		}
		return MakeQueueOp("duplicate", std::move(steps));
	}));
	// One that stopped halfway, and whose files the watcher expects no more by the time that a retry, or the next operation,
	// writes the rest.
	for (const bool bRetry : { true, false })
	{
		const size_t count = told.Outcomes.size();
		const FStringView folder = bRetry ? "Далі" : "Згодом";
		rig.Repairs().GetWriter()->SetStopAfterStepForTest(1u);
		(void)rig.Repairs().SubmitOp(MakeRequest(told, [&] (const CRegistryView&)
		{
			std::vector<SAssetOpStep> steps = {
				MakeFileStep(tree, EAssetOpStep::MakeFolder, FString::Format("/Project/{}", folder))
			};
			for (uint32 file = 0u; file < settings.BurstEvents + 50u; ++file)
			{
				SAssetOpStep& step = steps.emplace_back();
				step.Kind = EAssetOpStep::WriteFile;
				step.Path = FString::Format("/Project/{}/{}.txt", folder, file);
				step.Bytes.assign(5u + file, uint8 { 'x' });
				step.Prior = EAssetOpPrior::Absent;
			}
			return MakeQueueOp("write", std::move(steps));
		}));
		ASSERT_TRUE(frames([&] { return told.Outcomes.size() == count + 1u; }));
		const AssetOpOutcome_D stopped = told.Outcomes.back();
		ASSERT_EQ(stopped.State, AssetOpState_E::Unfinished) << told.Describe().CStr();
		ForEachExpectedWrite(stopped.Op, [&] (FStringView MountPath, const hash::SContentHash& Hash, uint64 Size)
		{
			watcher.ExpectWrite(rig.Desc.Mounts->FromMountPath(MountPath).value(), Hash, Size, 0u);
		});
		const uint64 events = watcher.GetStats().Events;
		if (bRetry)
		{
			(void)rig.Repairs().SubmitRetry(ProjectMountId, stopped.Op.Id, told.Listen());
		}
		else
		{
			(void)rig.Repairs().SubmitOp(MakeRequest(told, [&] (const CRegistryView&)
			{
				return MakeQueueOp("folder", { MakeFileStep(tree, EAssetOpStep::MakeFolder, "/Project/Наступна") });
			}));
		}
		EXPECT_TRUE(frames([&]
		{
			return told.Outcomes.size() == count + 3u && watcher.IsIdle() && rig.Registry->IsIdle();
		})) << told.Describe().CStr();
		EXPECT_EQ(told.Outcomes.back().State, AssetOpState_E::Applied) << told.Describe().CStr();
		EXPECT_GT(watcher.GetStats().Events, events + settings.BurstEvents);
		EXPECT_EQ(watcher.GetStats().Bursts, 0u) << (bRetry ? "retried" : "finished by the next one");
	}
	run(MakeRequest(told, [&] (const CRegistryView&)
	{
		std::vector<SAssetOpStep> steps;
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			for (const FString& path : { pathOf("Нова", file), FString::Format("/Project/Нова/{} копія.png", file) })
			{
				steps.push_back(MakeFileStep(tree, EAssetOpStep::Trash, path));
				steps.push_back(MakeFileStep(tree, EAssetOpStep::Trash, GetMetaPath(path)));
			}
		}
		return MakeQueueOp("delete", std::move(steps));
	}));

	// Another program's files are a checkout, once. The metas that they get are none.
	for (uint32 file = 0u; file < 3u * kFiles; ++file)
	{
		tree.WritePng(FString::Format("Чужі/{}.png", file), 5u + file);
	}
	EXPECT_TRUE(frames([&]
	{
		return rig.Registry->GetCounters().RepairsApplied >= 3u * kFiles && watcher.IsIdle() && rig.Registry->IsIdle();
	})) << rig.Registry->GetCounters().RepairsApplied;
	EXPECT_EQ(watcher.GetStats().Bursts, 1u);
	rig.Registry->ShutDown();
	rig.Registry.reset();
}

// The same with the real git, whose folder is on a drive that answers nothing for a second: the frames go on.
TEST(AssetRepairs, NoFrameWaitsForTheFolderOfGitAndACommandGoesOnOnceItAnswers)
{
	const std::filesystem::path program = platform::FindOnPath("git");
	if (program.empty())
	{
		GTEST_SKIP() << "no git.exe on PATH";
	}
	CRepairTree tree("Повільний диск");
	WritePair(tree, "a.png", GuidA);
	ASSERT_EQ(test::RunGit(program, tree.Tree.ProjectDir(), { "init", "-q" }).ExitCode, 0);
	CGitVcsProvider git;
	ASSERT_TRUE(git.Detect(FString::FromPath(tree.Tree.ProjectContent())));
	SFileWatcherSettings settings;
	settings.SettleMs = 20u;
	CFileWatcherService watcher(settings);
	CRig rig(tree, [&] (SLifecycleDesc& Lifecycle, SAssetRegistryDesc& Desc)
	{
		Lifecycle.Providers = { { ProjectMountId, &git } };
		Lifecycle.bLive = true;
		Desc.Watcher = &watcher;
	});
	for (const SMount& mount : rig.Desc.Mounts->GetMounts())
	{
		watcher.AddMount(mount.ContentDir);
	}
	rig.Open();
	rig.Settle();

	uint32 count = 0u;
	const auto frames = [&] (const std::function<bool()>& Done, std::chrono::milliseconds Limit)
	{
		return test::WaitUntil([&]
		{
			watcher.Pump();
			rig.Pool.PumpCompletions();
			rig.Registry->Pump();
			++count;
			return Done();
		}, Limit);
	};
	std::atomic<bool> bHeld = true;
	std::atomic<bool> bLooking = false;
	git.SetBeforePeekForTest([&]
	{
		bLooking = true;
		(void)test::WaitUntil([&] { return !bHeld.load(); });
	});
	ASSERT_TRUE(test::WaitUntil([&] { return !git.PeekRewritingTree().has_value() && bLooking; }))
		<< "what a look before this one saw is old";
	Told_T told;
	tree.WritePng("Нова.png", 5u);
	(void)rig.Repairs().SubmitOp(MakeRequest(
		told, [&] (const CRegistryView&) { return MakePairMove(tree, "/Project/a.png", "/Project/b.png"); }));
	(void)frames([] { return false; }, std::chrono::seconds(1));
	EXPECT_GT(count, 10u) << "frames in that second";
	EXPECT_TRUE(told.Outcomes.empty()) << told.Describe().CStr();
	EXPECT_FALSE(FindStoredFile(rig.View(), P("Нова.png")).has_value()) << "nobody is told of a tree half written";
	bHeld = false;
	EXPECT_TRUE(frames([&] { return !told.Outcomes.empty(); }, std::chrono::seconds(20)));
	ASSERT_EQ(told.Outcomes.size(), 1u);
	EXPECT_EQ(told.Outcomes[0].State, AssetOpState_E::Applied) << told.Describe().CStr();
	EXPECT_TRUE(frames(
		[&] { return tree.Exists("Нова.png.meta") && watcher.IsIdle() && rig.Registry->IsIdle(); },
		std::chrono::seconds(20)));

	const std::filesystem::path lock = git.GetGitDir() / "index.lock";
	ASSERT_TRUE(platform::WriteFileText(lock, ""));
	// Until the frames know of it: what they learned right before is good for a moment.
	EXPECT_TRUE(frames([&] { return git.PeekRewritingTree() == true; }, std::chrono::seconds(20)));
	(void)rig.Repairs().SubmitOp(MakeRequest(
		told, [&] (const CRegistryView&) { return MakePairMove(tree, "/Project/b.png", "/Project/a.png"); }));
	EXPECT_TRUE(frames([&] { return told.Outcomes.size() == 2u; }, std::chrono::seconds(20)));
	ASSERT_EQ(told.Outcomes.size(), 2u);
	EXPECT_EQ(told.Outcomes[1].State, AssetOpState_E::Refused);
	EXPECT_EQ(GetLastProblem(told.Outcomes[1]), "Git is changing the files right now: try again when it is done");
	EXPECT_TRUE(tree.Exists("b.png"));
	std::filesystem::remove(lock);
	git.SetBeforePeekForTest({});
	rig.Registry->ShutDown();
	rig.Registry.reset();
}

// A merge that stops at a conflict while the metas of new files are being planned leaves no lock, and what a frame saw of git
// before the plan is still young when the writes would start. They wait until the merge is over. (Fails where the writes go by
// that older answer.)
TEST(AssetRepairs, NoMetaIsWrittenIntoAMergeThatBeganWhileItWasPlanned)
{
	const std::filesystem::path program = platform::FindOnPath("git");
	if (program.empty())
	{
		GTEST_SKIP() << "no git.exe on PATH";
	}
	CRepairTree tree("Злиття");
	WritePair(tree, "a.png", GuidA);
	ASSERT_EQ(test::RunGit(program, tree.Tree.ProjectDir(), { "init", "-q" }).ExitCode, 0);
	CGitVcsProvider git;
	ASSERT_TRUE(git.Detect(FString::FromPath(tree.Tree.ProjectContent())));
	CRig rig(
		tree,
		[&] (SLifecycleDesc& Lifecycle, SAssetRegistryDesc&) { Lifecycle.Providers = { { ProjectMountId, &git } }; });
	rig.Open();
	rig.Settle();
	CAssetRepairs& repairs = rig.Repairs();
	const auto frame = [&]
	{
		rig.Pool.PumpCompletions();
		rig.Registry->Pump();
		repairs.Tick(rig.Now += 5u);
	};
	const auto pass = [&] (std::chrono::milliseconds Time)
	{
		const auto until = std::chrono::steady_clock::now() + Time;
		return test::WaitUntil([&]
		{
			frame();
			return std::chrono::steady_clock::now() >= until && !repairs.IsWorking();
		});
	};

	tree.WritePng("Нова.png", 5u);
	rig.Scan();
	ASSERT_TRUE(pass(std::chrono::milliseconds(50)));
	ASSERT_FALSE(tree.Exists("Нова.png.meta")) << "its delay is not over";
	rig.Now += 5000u;
	ASSERT_TRUE(test::WaitUntil([&]
	{
		frame();
		return repairs.IsWorking();
	}));
	const std::filesystem::path merge = git.GetGitDir() / "MERGE_HEAD";
	ASSERT_TRUE(platform::WriteFileText(merge, ""));
	ASSERT_TRUE(pass(std::chrono::milliseconds(600)));
	EXPECT_FALSE(tree.Exists("Нова.png.meta"));
	std::filesystem::remove(merge);
	EXPECT_TRUE(test::WaitUntil([&]
	{
		frame();
		return tree.Exists("Нова.png.meta") && !repairs.IsWorking();
	}));
	rig.Registry->ShutDown();
	rig.Registry.reset();
}

// An op that stopped halfway is told of at once, and once more when it has ended, whoever ended it: a retry, the next op
// that finds it in the journal, or a person who gives it up.
TEST(AssetRepairs, AnOpLeftUnfinishedIsToldOfAgainWhenItEnds)
{
	enum class End_E : uint8
	{
		Retry,
		NextOp,
		Abandon
	};


	for (const End_E end : { End_E::Retry, End_E::NextOp, End_E::Abandon })
	{
		SCOPED_TRACE(static_cast<uint32>(end));
		CRepairTree tree("Недороблене");
		WritePair(tree, "a.png", GuidA);
		WritePair(tree, "z.png", GuidB, 5u);
		CRig rig(tree);
		rig.Open();
		rig.Settle();
		CAssetRepairs& repairs = rig.Repairs();
		const FString before = tree.Read("a.png");
		Told_T told;
		repairs.GetWriter()->SetStopAfterStepForTest(1u);
		const uint64 stuck = repairs.SubmitOp(MakeRequest(
			told, [&] (const CRegistryView&) { return MakePairMove(tree, "/Project/a.png", "/Project/b.png"); }));
		ASSERT_TRUE(repairs.WaitForOps(30.0));
		ASSERT_EQ(told.Outcomes.size(), 1u);
		EXPECT_EQ(told.Outcomes[0].State, AssetOpState_E::Unfinished) << told.Describe().CStr();
		EXPECT_TRUE(told.Outcomes[0].Inverses.empty());
		std::vector<UnfinishedOp_D> lines = repairs.GetUnfinishedOps();
		ASSERT_EQ(lines.size(), 1u);
		EXPECT_EQ(lines[0].Root, "/Project");
		EXPECT_EQ(lines[0].Verb, "move");
		EXPECT_EQ(lines[0].Id, told.Outcomes[0].Op.Id);
		EXPECT_EQ(lines[0].Ticket, stuck);
		EXPECT_FALSE(lines[0].Why.IsEmpty());

		Told_T refused;
		rig.Vcs.SetBusy(true, true);
		(void)repairs.SubmitRetry(lines[0].Mount, lines[0].Id, refused.Listen());
		ASSERT_TRUE(repairs.WaitForOps(30.0));
		ASSERT_EQ(refused.Outcomes.size(), 1u);
		EXPECT_EQ(refused.Outcomes[0].State, AssetOpState_E::Refused) << "git is writing there";
		EXPECT_EQ(told.Outcomes.size(), 1u);
		EXPECT_EQ(repairs.GetUnfinishedOps().size(), 1u);
		rig.Vcs.SetBusy(false, false);

		const uint64 changes = repairs.GetStats().Changes;
		uint64 other = 0u;
		switch (end)
		{
			case End_E::Retry: other = repairs.SubmitRetry(lines[0].Mount, lines[0].Id, told.Listen()); break;
			case End_E::Abandon: other = repairs.SubmitAbandon(lines[0].Mount, lines[0].Id, told.Listen()); break;
			case End_E::NextOp:
				other = repairs.SubmitOp(MakeRequest(
					told,
					[&] (const CRegistryView&) { return MakePairMove(tree, "/Project/z.png", "/Project/y.png"); }));
				break;
		}
		ASSERT_TRUE(repairs.WaitForOps(30.0));
		ASSERT_EQ(told.Outcomes.size(), 3u) << told.Describe().CStr();
		EXPECT_EQ(told.Outcomes[1].Ticket, stuck) << "the op's own end is told first";
		EXPECT_EQ(told.Outcomes[2].Ticket, other);
		EXPECT_TRUE(repairs.GetUnfinishedOps().empty());
		EXPECT_GT(repairs.GetStats().Changes, changes) << "the problems panel lists again";
		EXPECT_TRUE(rig.Registry->WaitUntilSettled(30.0));
		EXPECT_TRUE(rig.GuidAt("/Project/b.png").IsValid()) << "the registry has read its files again, unasked";
		if (end == End_E::Abandon)
		{
			EXPECT_EQ(told.Outcomes[1].State, AssetOpState_E::Abandoned);
			EXPECT_EQ(told.Outcomes[2].State, AssetOpState_E::Abandoned);
			EXPECT_TRUE(told.Outcomes[2].Problems.empty()) << told.Describe().CStr();
			EXPECT_FALSE(tree.Exists("a.png.meta"));
			EXPECT_EQ(tree.MetaGuid("b.png"), MakeGuid(GuidA)) << "beside its asset, which had moved";
			(void)repairs.SubmitRetry(ProjectMountId, lines[0].Id, told.Listen());
			ASSERT_TRUE(repairs.WaitForOps(30.0));
			EXPECT_EQ(told.Outcomes.back().State, AssetOpState_E::Refused) << "nothing is unfinished any more";
			continue;
		}
		EXPECT_EQ(told.Outcomes[1].State, AssetOpState_E::Applied) << told.Describe().CStr();
		EXPECT_EQ(told.Outcomes[2].State, AssetOpState_E::Applied) << told.Describe().CStr();
		EXPECT_EQ(told.Outcomes[2].Replans, 0u) << "it was not looked at while the other was finished";
		EXPECT_EQ(tree.MetaGuid("b.png"), MakeGuid(GuidA));
		EXPECT_EQ(tree.Exists("y.png"), end == End_E::NextOp);

		// One undo for what both runs did.
		ASSERT_EQ(told.Outcomes[1].Inverses.size(), 1u) << told.Outcomes[1].WhyNoInverse.CStr();
		(void)repairs.SubmitOp(MakeUndoRequest(told, told.Outcomes[1]));
		ASSERT_TRUE(repairs.WaitForOps(30.0));
		EXPECT_EQ(told.Outcomes.back().State, AssetOpState_E::Applied) << told.Describe().CStr();
		EXPECT_EQ(tree.Read("a.png"), before);
		EXPECT_EQ(tree.MetaGuid("a.png"), MakeGuid(GuidA));
		EXPECT_FALSE(tree.Exists("b.png.meta"));
	}
}

// What somebody changed while the op stood unfinished is left as it is when the op ends, and that is said to whoever waits for
// it: which file, and why.
TEST(AssetRepairs, AFileLeftAsItIsByAnOpThatEndsLaterIsNamed)
{
	for (const bool bRetry : { true, false })
	{
		SCOPED_TRACE(bRetry);
		CRepairTree tree("Залишене");
		WritePair(tree, "a.png", GuidA);
		WritePair(tree, "z.png", GuidB, 5u);
		CRig rig(tree);
		rig.Open();
		rig.Settle();
		CAssetRepairs& repairs = rig.Repairs();
		Told_T told;
		repairs.GetWriter()->SetStopAfterStepForTest(2u);
		(void)repairs.SubmitOp(MakeRequest(told, [&] (const CRegistryView&)
		{
			SAssetOp op = MakePairMove(tree, "/Project/a.png", "/Project/b.png");
			SAssetOpStep step = MakeFileStep(tree, EAssetOpStep::WriteFile, "/Project/z.png.meta");
			step.Prior = EAssetOpPrior::Holds;
			step.PriorHash = step.Hash;
			const FString text = MetaText(GuidB, "Labels: [наша]\n");
			step.Bytes.assign(text.AsBytes().begin(), text.AsBytes().end());
			op.Steps.push_back(std::move(step));
			return op;
		}));
		ASSERT_TRUE(repairs.WaitForOps(30.0));
		ASSERT_EQ(told.Outcomes.size(), 1u);
		ASSERT_EQ(told.Outcomes[0].State, AssetOpState_E::Unfinished) << told.Describe().CStr();
		const FString theirs = MetaText(GuidB, "Labels: [їхня]\n");
		tree.WriteMeta("z.png", theirs);
		if (bRetry)
		{
			(void)repairs.SubmitRetry(ProjectMountId, told.Outcomes[0].Op.Id, told.Listen());
		}
		else
		{
			(void)repairs.SubmitOp(MakeRequest(
				told, [&] (const CRegistryView&) { return MakePairMove(tree, "/Project/b.png", "/Project/c.png"); }));
		}
		ASSERT_TRUE(repairs.WaitForOps(30.0));
		ASSERT_EQ(told.Outcomes.size(), 3u) << told.Describe().CStr();
		EXPECT_EQ(tree.Read("z.png.meta"), theirs);
		EXPECT_EQ(told.Outcomes[1].State, AssetOpState_E::Applied);
		for (const size_t index : { size_t(1u), size_t(2u) })
		{
			const std::vector<SDiagnostic>& problems = told.Outcomes[index].Problems;
			if (index == 2u && !bRetry)
			{
				EXPECT_TRUE(problems.empty()) << "the op after it left nothing out: " << told.Describe().CStr();
				continue;
			}
			ASSERT_EQ(problems.size(), 1u) << told.Describe().CStr();
			EXPECT_EQ(problems[0].Severity, ESeverity::Warning);
			EXPECT_EQ(problems[0].Subject, "/Project/z.png");
			EXPECT_TRUE(problems[0].File.EndsWith("z.png.meta")) << problems[0].File.CStr();
			EXPECT_TRUE(problems[0].Message.Contains("'/Project/z.png.meta'")) << problems[0].Message.CStr();
			EXPECT_TRUE(problems[0].Message.Contains("it changed")) << problems[0].Message.CStr();
		}
	}
}

// A copy that is left out leaves nothing of itself, and where its meta cannot be taken away that is said too.
TEST(AssetRepairs, AMetaThatStaysThoughItsCopyDidNotComeIsNamed)
{
	CRepairTree tree("Зайва мета");
	WritePair(tree, "a.png", GuidA);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	CAssetRepairs& repairs = rig.Repairs();
	const FString meta = MetaText(GuidB);
	Told_T told;
	repairs.GetWriter()->SetStopAfterStepForTest(1u);
	(void)repairs.SubmitOp(MakeRequest(told, [&] (const CRegistryView&)
	{
		SAssetOpStep write;
		write.Kind = EAssetOpStep::WriteFile;
		write.Path = "/Project/b.png.meta";
		write.Bytes.assign(meta.AsBytes().begin(), meta.AsBytes().end());
		return MakeQueueOp(
			"copy", { write, MakeFileStep(tree, EAssetOpStep::CopyFile, "/Project/a.png", "/Project/b.png") });
	}));
	ASSERT_TRUE(repairs.WaitForOps(30.0));
	ASSERT_EQ(told.Outcomes.size(), 1u);
	ASSERT_EQ(told.Outcomes[0].State, AssetOpState_E::Unfinished) << told.Describe().CStr();
	ASSERT_EQ(tree.Read("b.png.meta"), meta);
	tree.WritePng("b.png", 7u);
	rig.Vcs.Refuse("Delete", EVcsError::Failed, "the trash is full");
	(void)repairs.SubmitRetry(ProjectMountId, told.Outcomes[0].Op.Id, told.Listen());
	ASSERT_TRUE(repairs.WaitForOps(30.0));
	ASSERT_EQ(told.Outcomes.size(), 3u);
	EXPECT_EQ(told.Outcomes[1].State, AssetOpState_E::Applied);
	const std::vector<SDiagnostic>& problems = told.Outcomes[1].Problems;
	ASSERT_EQ(problems.size(), 2u) << told.Describe().CStr();
	EXPECT_TRUE(problems[0].Message.Contains("'/Project/b.png' was left as it is")) << problems[0].Message.CStr();
	EXPECT_TRUE(problems[1].Message.Contains("'/Project/b.png.meta'")) << problems[1].Message.CStr();
	EXPECT_TRUE(problems[1].Message.Contains("the trash is full")) << problems[1].Message.CStr();
	EXPECT_EQ(tree.Read("b.png.meta"), meta);
}

// A person gives up the operation that he saw. By the time it is his turn that one may be finished and another one stand there,
// of which he knows nothing.
TEST(AssetRepairs, ARetryAndAnAbandoningAreOfTheOperationThatTheyName)
{
	CRepairTree tree("Не та дія");
	WritePair(tree, "a.png", GuidA);
	WritePair(tree, "z.png", GuidB, 5u);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	CAssetRepairs& repairs = rig.Repairs();
	Told_T told;
	repairs.GetWriter()->SetStopAfterStepForTest(1u);
	(void)repairs.SubmitOp(MakeRequest(
		told, [&] (const CRegistryView&) { return MakePairMove(tree, "/Project/a.png", "/Project/b.png"); }));
	ASSERT_TRUE(repairs.WaitForOps(30.0));
	ASSERT_EQ(repairs.GetUnfinishedOps().size(), 1u);
	const UnfinishedOp_D seen = repairs.GetUnfinishedOps().front();

	// The next one finishes it, and then stops halfway itself.
	AssetOpRequest_D next = MakeRequest(
		told, [&] (const CRegistryView&) { return MakePairMove(tree, "/Project/z.png", "/Project/y.png"); });
	uint32 starts = 0u;
	next.OnStart = [&] (const SAssetOp&, std::vector<SDiagnostic>&)
	{
		if (++starts == 2u)
		{
			repairs.GetWriter()->SetStopAfterStepForTest(1u);
		}
		return true;
	};
	(void)repairs.SubmitOp(std::move(next));
	(void)repairs.SubmitAbandon(seen.Mount, seen.Id, told.Listen());
	(void)repairs.SubmitRetry(seen.Mount, seen.Id, told.Listen());
	ASSERT_TRUE(repairs.WaitForOps(30.0));
	ASSERT_EQ(told.Outcomes.size(), 5u) << told.Describe().CStr();
	EXPECT_EQ(told.Outcomes[1].State, AssetOpState_E::Applied) << told.Describe().CStr();
	EXPECT_EQ(told.Outcomes[2].State, AssetOpState_E::Unfinished) << told.Describe().CStr();
	for (const size_t index : { size_t(3u), size_t(4u) })
	{
		EXPECT_EQ(told.Outcomes[index].State, AssetOpState_E::Refused) << told.Describe().CStr();
		EXPECT_TRUE(GetLastProblem(told.Outcomes[index]).Contains("that operation is over")) << told.Describe().CStr();
	}
	const std::vector<UnfinishedOp_D> lines = repairs.GetUnfinishedOps();
	ASSERT_EQ(lines.size(), 1u);
	EXPECT_EQ(lines[0].Id, told.Outcomes[2].Op.Id);
	EXPECT_NE(lines[0].Id, seen.Id);
	EXPECT_TRUE(tree.Exists("z.png.meta")) << "nothing is done to it";

	(void)repairs.SubmitRetry(lines[0].Mount, lines[0].Id, told.Listen());
	ASSERT_TRUE(repairs.WaitForOps(30.0));
	EXPECT_EQ(told.Outcomes.back().State, AssetOpState_E::Applied) << told.Describe().CStr();
	EXPECT_EQ(tree.MetaGuid("y.png"), MakeGuid(GuidB));
}

// The entry of an undo that stopped halfway stays in the history, so a person asks for it again: it is finished then, not
// begun anew, and what it kept for its redo is still what was there before it.
TEST(AssetRepairs, AnUndoAskedForAgainWhileItIsUnfinishedKeepsItsRedo)
{
	CRepairTree tree("Скасувати ще раз");
	WritePair(tree, "a.png", GuidA);
	WritePair(tree, "z.png", GuidB, 5u);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	CAssetRepairs& repairs = rig.Repairs();
	const FString laterA = MetaText(GuidA, "Labels: [пізніша]\n");
	const FString laterZ = MetaText(GuidB, "Labels: [пізніша]\n");
	Told_T told;
	(void)repairs.SubmitOp(MakeRequest(told, [&] (const CRegistryView&)
	{
		std::vector<SAssetOpStep> steps;
		for (const auto& [path, text] : {
			std::pair(FStringView("/Project/a.png.meta"), laterA.View()),
			std::pair(FStringView("/Project/z.png.meta"), laterZ.View())
		})
		{
			SAssetOpStep step = MakeFileStep(tree, EAssetOpStep::WriteFile, path);
			step.Prior = EAssetOpPrior::Holds;
			step.PriorHash = step.Hash;
			step.Bytes.assign(text.AsBytes().begin(), text.AsBytes().end());
			steps.push_back(std::move(step));
		}
		return MakeQueueOp("set-meta", std::move(steps));
	}));
	ASSERT_TRUE(repairs.WaitForOps(30.0));
	ASSERT_EQ(told.Outcomes.size(), 1u);
	ASSERT_EQ(told.Outcomes[0].State, AssetOpState_E::Applied) << told.Describe().CStr();
	repairs.GetWriter()->SetStopAfterStepForTest(1u);
	Told_T undone;
	const uint64 first = repairs.SubmitOp(MakeUndoRequest(undone, told.Outcomes[0]));
	ASSERT_TRUE(repairs.WaitForOps(30.0));
	ASSERT_EQ(undone.Outcomes.size(), 1u);
	ASSERT_EQ(undone.Outcomes[0].State, AssetOpState_E::Unfinished) << undone.Describe().CStr();
	(void)repairs.SubmitOp(MakeUndoRequest(undone, told.Outcomes[0]));
	ASSERT_TRUE(repairs.WaitForOps(30.0));
	EXPECT_EQ(tree.Read("a.png.meta"), MetaText(GuidA));
	EXPECT_EQ(tree.Read("z.png.meta"), MetaText(GuidB));
	EXPECT_TRUE(repairs.GetUnfinishedOps().empty());

	ASSERT_GE(undone.Outcomes.size(), 2u);
	EXPECT_EQ(undone.Outcomes[1].Ticket, first) << "whose undo it is is told first: " << undone.Describe().CStr();
	EXPECT_EQ(undone.Outcomes[1].State, AssetOpState_E::Applied) << undone.Describe().CStr();
	ASSERT_EQ(undone.Outcomes[1].Inverses.size(), 1u) << undone.Outcomes[1].WhyNoInverse.CStr();
	Told_T redone;
	(void)repairs.SubmitOp(MakeUndoRequest(redone, undone.Outcomes[1]));
	ASSERT_TRUE(repairs.WaitForOps(30.0));
	EXPECT_EQ(redone.Outcomes[0].State, AssetOpState_E::Applied) << redone.Describe().CStr();
	EXPECT_EQ(tree.Read("a.png.meta"), laterA);
	EXPECT_EQ(tree.Read("z.png.meta"), laterZ);
}

// A crash came before a copied asset's meta, and somebody put one there: that one is kept, and the copy joins it. The two get
// an identity that the operation did not plan, which is said.
TEST(AssetRepairs, ACopyThatJoinsSomebodyElsesMetaIsNamed)
{
	CRepairTree tree("Чужа ідентичність");
	WritePair(tree, "a.png", GuidA);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	CAssetRepairs& repairs = rig.Repairs();
	Told_T told;
	repairs.GetWriter()->SetStopAfterStepForTest(0u);
	(void)repairs.SubmitOp(MakeRequest(told, [&] (const CRegistryView&)
	{
		const FString meta = MetaText("7a2f9c4e7b1d4e0f9a8b6c5d4e3f2a77");
		SAssetOpStep write;
		write.Kind = EAssetOpStep::WriteFile;
		write.Path = "/Project/b.png.meta";
		write.Bytes.assign(meta.AsBytes().begin(), meta.AsBytes().end());
		return MakeQueueOp(
			"copy", { write, MakeFileStep(tree, EAssetOpStep::CopyFile, "/Project/a.png", "/Project/b.png") });
	}));
	ASSERT_TRUE(repairs.WaitForOps(30.0));
	ASSERT_EQ(told.Outcomes.size(), 1u);
	ASSERT_EQ(told.Outcomes[0].State, AssetOpState_E::Unfinished) << told.Describe().CStr();
	tree.WriteMeta("b.png", MetaText(GuidB));
	(void)repairs.SubmitRetry(ProjectMountId, told.Outcomes[0].Op.Id, told.Listen());
	ASSERT_TRUE(repairs.WaitForOps(30.0));
	EXPECT_EQ(tree.MetaGuid("b.png"), MakeGuid(GuidB));
	EXPECT_EQ(tree.Read("b.png"), tree.Read("a.png"));
	ASSERT_EQ(told.Outcomes.size(), 3u);
	ASSERT_EQ(told.Outcomes[1].Problems.size(), 1u) << told.Describe().CStr();
	const FString& message = told.Outcomes[1].Problems[0].Message;
	EXPECT_TRUE(message.Contains("'/Project/b.png.meta'")) << message.CStr();
	EXPECT_TRUE(message.Contains("'/Project/b.png' takes its identity")) << message.CStr();
}

// The files are written and stay, so the op is done and can be undone; that nobody added them is a warning with the
// provider's own words, for the op that ran and for the one that a retry finished.
TEST(AssetRepairs, AnOpWhoseFilesTheVcsDidNotTakeIsAppliedAndSaysSo)
{
	CRepairTree tree("Не додано");
	CRig rig(tree);
	rig.Vcs.Refuse("Add", EVcsError::Failed, "the server is away");
	rig.Open();
	rig.Settle();
	CAssetRepairs& repairs = rig.Repairs();
	const auto create = [] (FStringView Path)
	{
		return [path = FString(Path)] (const CRegistryView&)
		{
			SAssetOpStep step;
			step.Kind = EAssetOpStep::WriteFile;
			step.Path = path;
			step.Bytes = { uint8('t') };
			return MakeQueueOp("create", { step });
		};
	};
	Told_T told;
	(void)repairs.SubmitOp(MakeRequest(told, create("/Project/a.txt")));
	ASSERT_TRUE(repairs.WaitForOps(30.0));
	repairs.GetWriter()->SetStopAfterStepForTest(1u);
	(void)repairs.SubmitOp(MakeRequest(told, create("/Project/b.txt")));
	ASSERT_TRUE(repairs.WaitForOps(30.0));
	ASSERT_EQ(told.Outcomes.size(), 2u) << told.Describe().CStr();
	(void)repairs.SubmitRetry(ProjectMountId, told.Outcomes[1].Op.Id, told.Listen());
	ASSERT_TRUE(repairs.WaitForOps(30.0));
	ASSERT_EQ(told.Outcomes.size(), 4u) << told.Describe().CStr();
	EXPECT_EQ(told.Outcomes[1].State, AssetOpState_E::Unfinished);
	EXPECT_EQ(told.Outcomes[2].Ticket, told.Outcomes[1].Ticket);
	for (const size_t index : { size_t(0u), size_t(2u) })
	{
		const AssetOpOutcome_D& outcome = told.Outcomes[index];
		EXPECT_EQ(outcome.State, AssetOpState_E::Applied);
		EXPECT_EQ(outcome.Inverses.size(), 1u) << outcome.WhyNoInverse.CStr();
		ASSERT_EQ(outcome.Problems.size(), 1u);
		EXPECT_EQ(outcome.Problems[0].Code, Vcs003);
		EXPECT_EQ(outcome.Problems[0].Severity, ESeverity::Warning);
		EXPECT_EQ(outcome.Problems[0].Subject, index == 0u ? "/Project/a.txt" : "/Project/b.txt");
		EXPECT_TRUE(outcome.Problems[0].Message.Contains("the server is away")) << outcome.Problems[0].Message.CStr();
	}
	EXPECT_TRUE(tree.Exists("a.txt") && tree.Exists("b.txt"));
}

// Whoever runs the operation says it in the same words: one of the files, and how many more there are.
TEST(AssetRepairs, AllFilesThatTheVcsDidNotTakeAreCounted)
{
	CRepairTree tree("Не додано три");
	CRig rig(tree);
	rig.Vcs.Refuse("Add", EVcsError::Failed, "the server is away");
	rig.Open();
	rig.Settle();
	CAssetRepairs& repairs = rig.Repairs();
	const auto make = [] (FStringView Name, uint32 Count)
	{
		std::vector<SAssetOpStep> steps;
		for (uint32 index = 0u; index < Count; ++index)
		{
			SAssetOpStep& step = steps.emplace_back();
			step.Kind = EAssetOpStep::WriteFile;
			step.Path = FString::Format("/Project/{}{}.txt", Name, index);
			step.Bytes = { uint8('t') };
		}
		return MakeQueueOp("create", std::move(steps));
	};
	const auto say = [] (FStringView Path)
	{
		return FString::Format(
			"'create' is done, but the version control system did not take '{}: the server is away", Path);
	};
	Told_T told;
	(void)repairs.SubmitOp(MakeRequest(told, [&make] (const CRegistryView&) { return make("Черга", 3u); }));
	ASSERT_TRUE(repairs.WaitForOps(30.0));
	ASSERT_EQ(told.Outcomes.size(), 1u) << told.Describe().CStr();
	EXPECT_EQ(told.Outcomes[0].State, AssetOpState_E::Applied);
	ASSERT_EQ(told.Outcomes[0].Problems.size(), 1u);
	EXPECT_EQ(told.Outcomes[0].Problems[0].Message, say("/Project/Черга0.txt' and 2 more"));
	EXPECT_EQ(told.Outcomes[0].Problems[0].Subject, "/Project/Черга0.txt");

	for (const uint32 count : { 1u, 3u })
	{
		const FString name = FString::Format("Прямо{}-", count);
		const SAssetCommandResult result = RunAssetOp(*repairs.GetWriter(), make(name, count));
		EXPECT_TRUE(result.IsOk()) << result.Vcs.Message.CStr();
		ASSERT_EQ(result.Problems.size(), 1u);
		EXPECT_EQ(result.Problems[0].Code, Vcs003);
		EXPECT_EQ(
			result.Problems[0].Message,
			say(FString::Format("/Project/{}0.txt'{}", name, count == 1u ? "" : " and 2 more")));
	}
}

// Somebody brought the deleted asset back himself, under another name: an undo of the delete would make two of one identity.
TEST(AssetRepairs, AnUndoThatWouldBringBackAnIdentityThatLivesElsewhereIsRefused)
{
	CRepairTree tree("Повернення");
	WritePair(tree, "a.png", GuidA);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	Told_T told;
	(void)rig.Repairs().SubmitOp(
		MakeRequest(told, [&] (const CRegistryView&) { return MakePairTrash(tree, "/Project/a.png"); }));
	ASSERT_TRUE(rig.Repairs().WaitForOps(30.0));
	ASSERT_EQ(told.Outcomes.back().Inverses.size(), 1u);
	WritePair(tree, "врятоване.png", GuidA);
	rig.Scan();
	(void)rig.Repairs().SubmitOp(MakeUndoRequest(told, told.Outcomes[0]));
	ASSERT_TRUE(rig.Repairs().WaitForOps(30.0));
	EXPECT_EQ(told.Outcomes[1].State, AssetOpState_E::Refused);
	ASSERT_FALSE(told.Outcomes[1].Problems.empty());
	EXPECT_TRUE(told.Outcomes[1].Problems[0].Message.Contains("/Project/врятоване.png"))
		<< told.Outcomes[1].Problems[0].Message.CStr();
	EXPECT_FALSE(tree.Exists("a.png"));

	// It is gone again, and the undo is free to run.
	tree.Remove("врятоване.png");
	tree.Remove("врятоване.png.meta");
	rig.Scan();
	(void)rig.Repairs().SubmitOp(MakeUndoRequest(told, told.Outcomes[0]));
	ASSERT_TRUE(rig.Repairs().WaitForOps(30.0));
	EXPECT_EQ(told.Outcomes[2].State, AssetOpState_E::Applied) << told.Describe().CStr();
	EXPECT_EQ(tree.MetaGuid("a.png"), MakeGuid(GuidA));
}

TEST(AssetRepairs, AnOpThatRunsSaysHowFarItIsAndOneThatWaitsForTheScanDoesNot)
{
	CRepairTree tree("Поступ");
	WritePair(tree, "a.png", GuidA);
	CRig rig(tree);
	rig.Registry = std::make_unique<CAssetRegistry>(rig.Desc);
	rig.Registry->Start();
	Told_T told;
	const uint64 ticket = rig.Repairs().SubmitOp(MakeRequest(
		told, [&] (const CRegistryView&) { return MakePairMove(tree, "/Project/a.png", "/Project/b.png"); }));
	rig.Repairs().PumpOps();
	EXPECT_FALSE(rig.Repairs().IsWorking()) << "the initial scan is not complete";
	EXPECT_EQ(rig.Repairs().GetRunningOp().Ticket, 0u);
	std::atomic<bool> bGo = false;
	rig.Repairs().GetWriter()->SetBeforeRunForTest([&bGo] (const SAssetOp&)
	{
		while (!bGo)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	});
	EXPECT_FALSE(rig.Repairs().WaitForOps(0.5)) << "it runs, and is held";
	const RunningOp_D running = rig.Repairs().GetRunningOp();
	EXPECT_EQ(running.Ticket, ticket);
	EXPECT_EQ(running.Steps, 2u);
	EXPECT_EQ(running.StepsDone, 0u);
	rig.Repairs().DropOps();   // not one that writes
	bGo = true;
	ASSERT_TRUE(rig.Repairs().WaitForOps(30.0));
	ASSERT_EQ(told.Outcomes.size(), 1u);
	EXPECT_EQ(told.Outcomes[0].State, AssetOpState_E::Applied) << told.Describe().CStr();
}


// ---------------- What is kept for undos ----------------


namespace
{
std::filesystem::path MakeKept (const CRepairTree& Tree, const SGuid& Id, FStringView Text = "kept")
{
	const std::filesystem::path folder = GetUndoFolder(Tree.Tree.ProjectDir(), Id);
	EXPECT_TRUE(platform::MakeFolder(folder));
	EXPECT_TRUE(platform::WriteFileText(folder / "0", Text));
	return folder;
}

// The journal of an op that nothing can finish: its provider refuses, and nothing of it was written.
SGuid LeaveUnfinishedTrash (const CRepairTree& Tree, FStringView MountPath)
{
	SOpJournalEntry entry;
	entry.Op = MakePairTrash(Tree, MountPath);
	COpJournal journal(GetOpJournalPath(Tree.Tree.ProjectDir()));
	FString error;
	EXPECT_TRUE(journal.Begin(entry, &error)) << error.CStr();
	return entry.Op.Id;
}
}


TEST(AssetRepairs, AStartAndAnEndForgetWhatIsKeptForUndosButNotWhatAnUnfinishedOperationNeeds)
{
	CRepairTree tree("Збережене");
	WritePair(tree, "a.png", GuidA);
	const std::filesystem::path old = MakeKept(tree, SGuid::NewRandom());
	const SGuid unfinished = LeaveUnfinishedTrash(tree, "/Project/a.png");
	const std::filesystem::path needed =
		MakeKept(tree, unfinished, platform::ReadFileText(tree.Tree.ProjectContent() / "a.png").value_or(FString()));
	std::filesystem::path kept;
	{
		CRig rig(tree);
		rig.Vcs.Refuse("Delete", EVcsError::LockedByOther, "locked by Оля");
		rig.Open();
		EXPECT_FALSE(IsFolder(old));
		EXPECT_TRUE(IsFolder(needed)) << "the start could not finish the operation";
		const std::vector<UnfinishedOp_D> lines = rig.Repairs().GetUnfinishedOps();
		ASSERT_EQ(lines.size(), 1u);
		EXPECT_EQ(lines[0].Id, unfinished);
		EXPECT_EQ(lines[0].Ticket, 0u);
		EXPECT_TRUE(lines[0].Why.Contains("locked by Оля")) << lines[0].Why.CStr();
		rig.Registry->ShutDown();
		rig.Registry.reset();
		EXPECT_TRUE(IsFolder(needed)) << "nor does the end take it";
	}
	{
		CRig rig(tree);
		rig.Open();
		EXPECT_FALSE(tree.Exists("a.png")) << "finished by this start";
		EXPECT_TRUE(rig.Repairs().GetUnfinishedOps().empty());
		EXPECT_FALSE(IsFolder(needed));

		WritePair(tree, "b.png", GuidB);
		rig.Scan();
		Told_T told;
		(void)rig.Repairs().SubmitOp(
			MakeRequest(told, [&] (const CRegistryView&) { return MakePairTrash(tree, "/Project/b.png"); }));
		ASSERT_TRUE(rig.Repairs().WaitForOps(30.0));
		kept = GetUndoFolder(tree.Tree.ProjectDir(), told.Outcomes[0].Op.Id);
		EXPECT_TRUE(IsFolder(kept));
		AssetOpRequest_D save = MakeRequest(told, [&] (const CRegistryView&)
		{
			SAssetOpStep step;
			step.Kind = EAssetOpStep::WriteFile;
			step.Path = "/Project/c.txt";
			step.Bytes = { uint8('c') };
			step.Prior = EAssetOpPrior::Absent;
			return MakeQueueOp("save", { step });
		});
		save.bKeepForUndo = false;
		(void)rig.Repairs().SubmitOp(std::move(save));
		ASSERT_TRUE(rig.Repairs().WaitForOps(30.0));
		EXPECT_EQ(told.Outcomes[1].State, AssetOpState_E::Applied) << told.Describe().CStr();
		EXPECT_TRUE(told.Outcomes[1].Inverses.empty());
		rig.Registry->ShutDown();
		rig.Registry.reset();
		EXPECT_FALSE(IsFolder(kept)) << "the history ends with the process";
	}
}

TEST(AssetRepairs, AGuestAndAReadOnlyProcessForgetNothingThatIsKept)
{
	CRepairTree tree("Чуже збережене");
	const std::filesystem::path kept = MakeKept(tree, SGuid::NewRandom());
	for (const bool bGuest : { true, false })
	{
		CRig rig(tree, [bGuest] (SLifecycleDesc& Lifecycle, SAssetRegistryDesc& Desc)
		{
			Lifecycle.bRepairs = false;
			Lifecycle.Owner = bGuest ? FString("Оля") : FString();
			Desc.bWriter = false;
		});
		rig.Open();
		Told_T told;
		(void)rig.Repairs().SubmitOp(MakeRequest(told, [] (const CRegistryView&) { return SAssetOp(); }));
		ASSERT_TRUE(rig.Repairs().WaitForOps(30.0));
		ASSERT_EQ(told.Outcomes.size(), 1u);
		EXPECT_EQ(told.Outcomes[0].State, AssetOpState_E::Refused);
		EXPECT_EQ(
			GetLastProblem(told.Outcomes[0]),
			bGuest ? "Оля owns /Project: this process does not write there" : "this process does not write /Project");
		rig.Registry->ShutDown();
		rig.Registry.reset();
		EXPECT_TRUE(IsFolder(kept));
	}
}

// The line of an unfinished operation says why that one cannot be finished, also after another one was refused for it, and
// says it once.
TEST(AssetRepairs, AnUnfinishedOperationKeepsItsOwnReason)
{
	CRepairTree tree("Причина");
	WritePair(tree, "a.png", GuidA);
	WritePair(tree, "z.png", GuidB, 5u);
	const SGuid unfinished = LeaveUnfinishedTrash(tree, "/Project/a.png");
	CRig rig(tree);
	rig.Vcs.Refuse("Delete", EVcsError::LockedByOther, "locked by Оля");
	rig.Open();
	CAssetRepairs& repairs = rig.Repairs();
	const auto checkLine = [&]
	{
		const std::vector<UnfinishedOp_D> lines = repairs.GetUnfinishedOps();
		ASSERT_EQ(lines.size(), 1u);
		EXPECT_EQ(lines[0].Id, unfinished);
		EXPECT_EQ(lines[0].Verb, "delete");
		EXPECT_EQ(
			lines[0].Why,
			"A deletion could not go on. The deletion of /Project/a.png (2 files) is not finished: locked by Оля. \"Retry\" "
			"goes on with what is there now, \"Abandon\" ends it where it stands and puts back files that got lost on the "
			"way");
	};
	checkLine();
	Told_T told;
	(void)repairs.SubmitOp(MakeRequest(
		told, [&] (const CRegistryView&) { return MakePairMove(tree, "/Project/z.png", "/Project/y.png"); }));
	ASSERT_TRUE(repairs.WaitForOps(30.0));
	ASSERT_EQ(told.Outcomes.size(), 1u);
	EXPECT_EQ(told.Outcomes[0].State, AssetOpState_E::Refused);
	const FString refused = GetLastProblem(told.Outcomes[0]);
	EXPECT_TRUE(
		refused.View().StartsWith("the deletion of /Project/a.png (2 files) has to be finished or abandoned first")
		&& refused.Contains("locked by Оля"))
		<< refused.CStr();
	checkLine();
	(void)repairs.SubmitRetry(ProjectMountId, unfinished, told.Listen());
	ASSERT_TRUE(repairs.WaitForOps(30.0));
	EXPECT_EQ(told.Outcomes.back().State, AssetOpState_E::Unfinished);
	EXPECT_EQ(GetLastProblem(told.Outcomes.back()), "'delete' could not be finished: locked by Оля");
	checkLine();
}

// A newer engine left an operation unfinished in a journal that this one cannot read: it says so at the start, and touches
// neither the log nor what that operation may need.
TEST(AssetRepairs, ANewerEnginesJournalIsAnUnfinishedOperationThatThisEngineLeavesAlone)
{
	CRepairTree tree("Новіший рушій");
	const std::filesystem::path kept = MakeKept(tree, SGuid::NewRandom());
	const std::filesystem::path journal = GetOpJournalPath(tree.Tree.ProjectDir());
	std::vector<uint8> payload(40u, uint8(1u));
	payload.front() = 200u;
	std::vector<uint8> bytes;
	record_frames::AppendFrame(bytes, 'B', payload);
	ASSERT_TRUE(platform::WriteFileBytes(journal, bytes));

	EXPECT_TRUE(HasUnfinishedOperation(tree.Tree.ProjectDir()));
	const CMountTable mounts = tree.Resolve();
	{
		const SOwnership ownership =
			TakeOwnership(tree.Tree.ProjectDir(), mounts, std::span<const std::pair<MountId, IVcsProvider*>>());
		EXPECT_TRUE(ownership.Lock.has_value());
		EXPECT_TRUE(ownership.bUnfinished);
		EXPECT_FALSE(ownership.bRolledForward);
		EXPECT_TRUE(ownership.Error.Contains("newer engine")) << ownership.Error.CStr();
	}
	CRig rig(tree);
	rig.Open();
	const std::vector<UnfinishedOp_D> lines = rig.Repairs().GetUnfinishedOps();
	ASSERT_EQ(lines.size(), 1u);
	EXPECT_FALSE(lines[0].Id.IsValid());
	EXPECT_TRUE(lines[0].Why.Contains("newer engine")) << lines[0].Why.CStr();
	EXPECT_TRUE(lines[0].Why.Contains("OpJournal.log")) << "a person has to find it: " << lines[0].Why.CStr();
	Told_T told;
	(void)rig.Repairs().SubmitAbandon(lines[0].Mount, lines[0].Id, told.Listen());
	ASSERT_TRUE(rig.Repairs().WaitForOps(30.0));
	EXPECT_EQ(told.Outcomes[0].State, AssetOpState_E::Refused);
	rig.Registry->ShutDown();
	rig.Registry.reset();
	EXPECT_TRUE(IsFolder(kept));
	EXPECT_EQ(platform::ReadFileBytes(journal), bytes);
}

// Nobody can finish an operation of which a part cannot be read, and nobody may take it for finished: it is told, it keeps
// others from starting, and what it kept stays, until a person gives it up.
TEST(AssetRepairs, ADamagedJournalWaitsUntilSomebodyGivesTheOperationUp)
{
	CRepairTree tree("Пошкоджений журнал");
	WritePair(tree, "a.png", GuidA);
	const std::filesystem::path kept = MakeKept(tree, SGuid::NewRandom());
	SOpJournalEntry entry;
	entry.Op = MakePairTrash(tree, "/Project/a.png");
	std::vector<uint8> bytes = EncodeOpJournalBegin(entry);
	const std::optional<record_frames::SFrame> begin = record_frames::ReadFrame(bytes, 0u);
	ASSERT_TRUE(begin.has_value());
	bytes[begin->Size + record_frames::FrameHeaderBytes + 3u] ^= 0x20u;   // the first step; the second is whole
	const std::filesystem::path journal = GetOpJournalPath(tree.Tree.ProjectDir());
	ASSERT_TRUE(platform::MakeFolder(journal.parent_path()));
	ASSERT_TRUE(platform::WriteFileBytes(journal, bytes));

	CRig rig(tree);
	rig.Open();
	rig.Settle();
	CAssetRepairs& repairs = rig.Repairs();
	const std::vector<UnfinishedOp_D> lines = repairs.GetUnfinishedOps();
	ASSERT_EQ(lines.size(), 1u);
	EXPECT_TRUE(lines[0].Why.Contains("damaged")) << lines[0].Why.CStr();
	EXPECT_TRUE(lines[0].Why.Contains("OpJournal.log")) << lines[0].Why.CStr();
	Told_T told;
	const OpMaker_T move = [&] (const CRegistryView&)
	{
		return MakePairMove(tree, "/Project/a.png", "/Project/b.png");
	};
	(void)repairs.SubmitOp(MakeRequest(told, move));
	(void)repairs.SubmitRetry(ProjectMountId, lines[0].Id, told.Listen());
	ASSERT_TRUE(repairs.WaitForOps(30.0));
	ASSERT_EQ(told.Outcomes.size(), 2u);
	EXPECT_EQ(told.Outcomes[0].State, AssetOpState_E::Refused) << told.Describe().CStr();
	EXPECT_EQ(told.Outcomes[1].State, AssetOpState_E::Refused) << told.Describe().CStr();
	EXPECT_TRUE(IsFolder(kept)) << "nobody knows whose files the operation needs";
	EXPECT_EQ(platform::ReadFileBytes(journal), bytes);

	(void)repairs.SubmitAbandon(ProjectMountId, lines[0].Id, told.Listen());
	(void)repairs.SubmitOp(MakeRequest(told, move));
	ASSERT_TRUE(repairs.WaitForOps(30.0));
	ASSERT_EQ(told.Outcomes.size(), 4u);
	EXPECT_EQ(told.Outcomes[2].State, AssetOpState_E::Abandoned) << told.Describe().CStr();
	ASSERT_EQ(told.Outcomes[2].Problems.size(), 1u) << told.Describe().CStr();
	EXPECT_EQ(told.Outcomes[2].Problems[0].Severity, ESeverity::Warning);
	EXPECT_TRUE(told.Outcomes[2].Problems[0].Message.Contains("damaged")) << told.Describe().CStr();
	EXPECT_EQ(told.Outcomes[3].State, AssetOpState_E::Applied) << told.Describe().CStr();
	EXPECT_TRUE(repairs.GetUnfinishedOps().empty());
	EXPECT_TRUE(tree.Exists("b.png"));
}

// Since Before each asset of Guids went from one path to another, and its id led to it at every revision: it was found at the
// new one before it was gone from the old one, or in the same commit.
void ExpectNoGap (const CAssetRegistry& Registry, uint64 Before, std::span<const FString> Guids)
{
	std::map<SGuid, std::set<uint64>> removed;
	std::map<SGuid, std::set<uint64>> added;
	ASSERT_TRUE(Registry.ForEachChangeSince(Before, [&] (const SRecordChange& Change)
	{
		if (Change.Kind == ERecordChange::Removed || Change.Kind == ERecordChange::Added)
		{
			(Change.Kind == ERecordChange::Removed ? removed : added)[Change.Id.Guid].insert(Change.Revision);
		}
	}));
	for (const FString& text : Guids)
	{
		const SGuid guid = MakeGuid(text);
		ASSERT_EQ(added[guid].size(), 1u) << text.CStr();
		ASSERT_EQ(removed[guid].size(), 1u) << text.CStr();
		EXPECT_LE(*added[guid].begin(), *removed[guid].begin())
			<< text.CStr() << ": gone in one commit and back in a later one";
	}
}

std::atomic<bool> gbHoldAnalyze { false };
std::atomic<bool> gbAnalyzeHeld { false };

void HoldAnalyze (FStringView MountPath)
{
	if (MountPath.Contains(FStringView("Повільний")))
	{
		gbAnalyzeHeld.store(true);
		for (uint32 i = 0u; gbHoldAnalyze.load() && i < 30'000u; ++i)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	}
}

/**
 * An operation that moves many files asks for the folders they went to first: no asset is gone from the registry meanwhile. Also
 * where a scan of one of the old folders waits already, as a file was saved there.
 */
TEST(AssetRepairs, AnOpThatMovesManyFilesLeavesNoRevisionWithoutThem)
{
	constexpr uint32 kFolders = 20u;
	for (const bool bWaiting : { false, true })
	{
		SCOPED_TRACE(bWaiting);
		CRepairTree tree("Багато файлів");
		const auto pathOf = [] (const char* Root, uint32 I) { return FString::Format("{}/Набір {}/a.png", Root, I); };
		std::vector<FString> guids;
		for (uint32 i = 0u; i < kFolders; ++i)
		{
			guids.push_back(FString::Format("5d1e7a3b9c0f42d68e1a2b3c4d5e{}", 1000u + i));
			WritePair(tree, pathOf("А", i), guids[i]);
		}
		CRig rig(tree);
		rig.Open();
		rig.Settle();
		const uint64 before = rig.Registry->GetRevision();
		if (bWaiting)
		{
			WritePair(tree, "В/Повільний.png", GuidA);
			gbHoldAnalyze.store(true);
			gbAnalyzeHeld.store(false);
			rig.Registry->SetAnalyzeHookForTest(&HoldAnalyze);
			const FString folders[] = { "/Project/В", "/Project/А/Набір 0" };
			(void)rig.Registry->ScanPathsSynchronous(folders, 0.0);
			for (uint32 i = 0u; !gbAnalyzeHeld.load() && i < 3000u; ++i)
			{
				(void)rig.Registry->WaitUntilSettled(0.01);
			}
			ASSERT_TRUE(gbAnalyzeHeld.load());
		}
		Told_T told;
		(void)rig.Repairs().SubmitOp(MakeRequest(told, [&] (const CRegistryView&)
		{
			std::vector<SAssetOpStep> steps;
			for (uint32 i = 0u; i < kFolders; ++i)
			{
				SAssetOp pair = MakePairMove(tree, "/Project/" + pathOf("А", i), "/Project/" + pathOf("Б", i));
				std::move(pair.Steps.begin(), pair.Steps.end(), std::back_inserter(steps));
			}
			return MakeQueueOp("move", std::move(steps));
		}));
		EXPECT_TRUE(rig.Repairs().WaitForOps(30.0));
		gbHoldAnalyze.store(false);
		ASSERT_EQ(told.Outcomes.size(), 1u);
		ASSERT_EQ(told.Outcomes[0].State, AssetOpState_E::Applied) << told.Describe().CStr();
		rig.Settle();
		rig.Registry->SetAnalyzeHookForTest(nullptr);
		for (uint32 i = 0u; i < kFolders; ++i)
		{
			EXPECT_EQ(rig.GuidAt("/Project/" + pathOf("Б", i)), MakeGuid(guids[i])) << i;
		}
		ExpectNoGap(*rig.Registry, before, guids);
	}
}

/**
 * What the file watcher tells of an operation that still writes: a scan of a folder that a part of the files left. It waits for
 * the operation, which asks for the folders where they went, and those come first.
 */
TEST(AssetRepairs, AScanWaitsForTheOpThatMovesFilesOutOfItsFolder)
{
	CRepairTree tree("Під час переміщення");
	WritePair(tree, "А/a.png", GuidA);
	WritePair(tree, "А/b.png", GuidB, 5u);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	const uint64 before = rig.Registry->GetRevision();
	std::atomic<bool> bMoved = false;
	std::atomic<bool> bGo = false;
	rig.Vcs.SetAfterNextMove([&bMoved, &bGo]
	{
		bMoved = true;
		for (uint32 i = 0u; !bGo && i < 30'000u; ++i)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	});
	Told_T told;
	(void)rig.Repairs().SubmitOp(MakeRequest(told, [&] (const CRegistryView&)
	{
		SAssetOp first = MakePairMove(tree, "/Project/А/a.png", "/Project/Б/a.png");
		SAssetOp second = MakePairMove(tree, "/Project/А/b.png", "/Project/Б/b.png");
		std::move(second.Steps.begin(), second.Steps.end(), std::back_inserter(first.Steps));
		return MakeQueueOp("move", std::move(first.Steps));
	}));
	ASSERT_TRUE(test::WaitUntil([&]
	{
		(void)rig.Repairs().WaitForOps(0.01);
		return bMoved.load();
	}));
	const FString left[] = { "/Project/А" };
	EXPECT_FALSE(rig.Registry->ScanPathsSynchronous(left, 0.5)) << "the operation still writes";
	EXPECT_EQ(rig.GuidAt("/Project/А/a.png"), MakeGuid(GuidA));
	EXPECT_EQ(rig.GuidAt("/Project/А/b.png"), MakeGuid(GuidB));
	bGo = true;
	ASSERT_TRUE(rig.Repairs().WaitForOps(30.0));
	ASSERT_EQ(told.Outcomes.size(), 1u);
	ASSERT_EQ(told.Outcomes[0].State, AssetOpState_E::Applied) << told.Describe().CStr();
	rig.Settle();
	EXPECT_EQ(rig.GuidAt("/Project/Б/a.png"), MakeGuid(GuidA));
	EXPECT_EQ(rig.GuidAt("/Project/Б/b.png"), MakeGuid(GuidB));
	const std::vector<FString> guids = { GuidA, GuidB };
	ExpectNoGap(*rig.Registry, before, guids);
}

// The same of an operation that stopped halfway, when the next one finishes it first.
TEST(AssetRepairs, AnOpThatFinishesAnotherLeavesNoRevisionWithoutItsFiles)
{
	constexpr FStringLiteral kGuidC = "9a0b1c2d3e4f40518293a4b5c6d7e8f9";
	CRepairTree tree("Доробка");
	WritePair(tree, "А/a.png", GuidA);
	WritePair(tree, "А/b.png", GuidB, 5u);
	WritePair(tree, "В/c.png", kGuidC, 6u);
	CRig rig(tree);
	rig.Open();
	rig.Settle();
	CAssetRepairs& repairs = rig.Repairs();
	const uint64 before = rig.Registry->GetRevision();
	Told_T told;
	repairs.GetWriter()->SetStopAfterStepForTest(2u);
	(void)repairs.SubmitOp(MakeRequest(told, [&] (const CRegistryView&)
	{
		SAssetOp first = MakePairMove(tree, "/Project/А/a.png", "/Project/Б/a.png");
		SAssetOp second = MakePairMove(tree, "/Project/А/b.png", "/Project/Б/b.png");
		std::move(second.Steps.begin(), second.Steps.end(), std::back_inserter(first.Steps));
		return MakeQueueOp("move", std::move(first.Steps));
	}));
	ASSERT_TRUE(repairs.WaitForOps(30.0));
	ASSERT_EQ(told.Outcomes.size(), 1u);
	ASSERT_EQ(told.Outcomes[0].State, AssetOpState_E::Unfinished) << told.Describe().CStr();
	ASSERT_TRUE(rig.Registry->WaitUntilSettled(30.0));
	EXPECT_EQ(rig.GuidAt("/Project/Б/a.png"), MakeGuid(GuidA));
	ASSERT_EQ(rig.GuidAt("/Project/А/b.png"), MakeGuid(GuidB)) << "the premise: it did not go yet";

	(void)repairs.SubmitOp(MakeRequest(
		told, [&] (const CRegistryView&) { return MakePairMove(tree, "/Project/В/c.png", "/Project/В/d.png"); }));
	ASSERT_TRUE(repairs.WaitForOps(30.0));
	ASSERT_TRUE(rig.Registry->WaitUntilSettled(30.0));
	EXPECT_TRUE(repairs.GetUnfinishedOps().empty());
	EXPECT_EQ(rig.GuidAt("/Project/Б/b.png"), MakeGuid(GuidB));
	EXPECT_EQ(rig.GuidAt("/Project/В/d.png"), MakeGuid(kGuidC));
	const std::vector<FString> guids = { GuidA, GuidB };
	ExpectNoGap(*rig.Registry, before, guids);
}

// New files by the hundred, one operation each, and a lock of git that stays: that is waited for once, and not by each of them.
TEST(AssetRepairs, GitThatIsAtWorkStopsTheRestOfTheRepairsAndNotEachOfThem)
{
	for (const bool bNow : { false, true })
	{
		SCOPED_TRACE(bNow ? "of a verb" : "by themselves");
		CRepairTree tree(bNow ? "Замок команди" : "Замок");
		CRig rig(tree);
		rig.Open();
		rig.Settle();
		const auto count = [&tree]
		{
			uint32 metas = 0u;
			for (uint32 file = 0u; file < 5u; ++file)
			{
				metas += tree.Exists(FString::Format("{}.png.meta", file)) ? 1u : 0u;
			}
			return metas;
		};
		for (uint32 file = 0u; file < 5u; ++file)
		{
			tree.WritePng(FString::Format("{}.png", file), file + 4u);
		}
		rig.Vcs.SetPatienceMs(1000u);
		rig.Vcs.SetLook({ VcsActivity_E::Quiet, 1u, 60000u });
		std::atomic<bool> bLocked = false;
		rig.Vcs.SetDuringLook([&]
		{
			if (count() == 1u && !bLocked.exchange(true))
			{
				rig.Vcs.SetBusy(true, true);
				rig.Vcs.SetLook({ VcsActivity_E::Locked, 2u, 0u });
			}
		});
		rig.Scan();
		const auto began = std::chrono::steady_clock::now();
		if (bNow)
		{
			const SRepairReport report = rig.Repairs().RunNow(SRepairOptions {});
			EXPECT_EQ(report.Applied, 1u);
			EXPECT_EQ(report.Refused, 0u);
			EXPECT_TRUE(std::ranges::any_of(report.Problems, [] (const SDiagnostic& Problem)
			{
				return Problem.Severity == ESeverity::Error
					&& Problem.Message.Contains("Recording is changing files, and has not come to an end");
			}));
		}
		else
		{
			rig.Settle();
			rig.Settle(1600u);
		}
#if FRT_BUILD_DEBUG
		constexpr std::chrono::milliseconds kLimit { 3500 };
#else
		constexpr std::chrono::milliseconds kLimit { 1900 };
#endif
		EXPECT_LT(std::chrono::steady_clock::now() - began, kLimit) << "one patience, of five";
		EXPECT_TRUE(bLocked);
		EXPECT_EQ(count(), 1u);
		EXPECT_FALSE(rig.Repairs().GetWriter()->GetUnfinished().has_value());
		rig.Vcs.SetDuringLook(nullptr);
		rig.Vcs.SetBusy(false, false);
		rig.Vcs.SetLook({ VcsActivity_E::Quiet, 3u, 60000u });
		if (!bNow)
		{
			EXPECT_TRUE(rig.Problems(Vcs002).empty()) << rig.DescribeProblems().CStr();
		}
		rig.Settle(60'000u);
		EXPECT_EQ(count(), 5u) << "without anybody's word: " << rig.DescribeProblems().CStr();
	}
}

// The closing beside a repair that waits for git.
TEST(AssetRepairs, ARepairThatWaitsForGitEndsWithTheRegistry)
{
	CRepairTree tree("Кінець ремонту");
	CRig rig(tree, [] (SLifecycleDesc& Lifecycle, SAssetRegistryDesc&) { Lifecycle.bLive = true; });
	rig.Open();
	rig.Settle();
	tree.WritePng("a.png", 5u);
	std::atomic<bool> bWaits = false;
	rig.Vcs.SetLook({ VcsActivity_E::Locked, 2u, 0u });
	rig.Vcs.SetDuringLook([&] { bWaits = true; });
	rig.Scan();
	EXPECT_TRUE(test::WaitUntil([&]
	{
		rig.Pool.PumpCompletions();
		rig.Registry->Pump();
		return bWaits.load();
	}, std::chrono::seconds(30)));
	const auto began = std::chrono::steady_clock::now();
	rig.Registry->ShutDown();
	EXPECT_LT(std::chrono::steady_clock::now() - began, std::chrono::seconds(FRT_BUILD_DEBUG ? 4 : 1));
	rig.Registry.reset();
	EXPECT_FALSE(tree.Exists("a.png.meta"));
}
