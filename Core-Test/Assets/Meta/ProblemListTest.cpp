// The editor's Asset problems panel as Core makes it (Assets/Meta/ProblemList.h, design §12.8, M4's H4; edits [14], [18],
// [33]), through a real registry with a lifecycle of its own: the list is exactly what RunValidation (validate's function)
// returns over every mount, each problem with its asset (a meta's source) and type, grouped by asset in the registry's
// order and filtered by severity, code (a prefix, any case), type and folder (under the fold); "Go to" is a query the
// Assets panel runs to list the asset, its folder or an orphan's folder, and "Open" names the file the problem names;
// the fix-its are the lifecycle's own actions (create, restore, relink, ...), disabled in a mount this process does not
// write, a META001 on /Engine outside engine-owner mode offers the `assets fix --engine` command, a lost meta the
// provider's restore command, an untracked half its add command (absent without a provider) and an LFS pointer a message;
// a fix applied in a live host only queues, and its outcome (fixed, refused with VCS002, no change) comes from a later
// list; the lifecycle says whether a queued fix ran or was refused (GetFixResult), so a retried refusal shows as refused
// and a fix still queued never times out. A meta swap's old source gets no VCS restore, and each fix-it's label says what
// its action gives the file. The repairs' change counter moves when providers settle, which the revision does not show.
// A `.frtmat.yml` left in a root whose Schemas/Migrations.yml records documents.material is MIG002, its message the fix-it
// naming the steps that take it (M7 decision 20): `migrate material-refs`, then `migrate documents`, or `documents` alone
// for one at the legacy header's version 4.
// From M8 (decision 28), in a root whose Schemas/Migrations.yml records texture-colorspaces, a material document's texture
// field naming a texture built in another space than its slot's is MIG002 on the document and that field, its message the
// fix-it (`migrate texture-colorspaces`); a field whose texture or variant is built in its slot's space is none, and a root
// that does not record the step reports none (MIG001 covers it). A texture of another repository root, which this root's
// step never migrates, gets a message naming that root and the variant to list and claim instead of the step.
// From M9a (decision 42), a root recording model-materials reports MIG002 for a leftover `_mat<N>` document when a current
// `.gltf` or `.glb` sibling has a Remap block and a label for N, unless either sibling links it through Remap or the document's base.
// The fixtures use small file sets, with extra documents in the model-material test to cover the Assimp indices, and
// drive the lifecycle with their own clock (Settle), never with sleeps.
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <system_error>
#include <vector>

#include "../Rules/RulesTestUtils.h"
#include "Assets/Vcs/RecordingVcsProvider.h"
#include "TestCommon.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/ProblemList.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Pipeline/GltfParse.h"
#include "Assets/Registry/AssetQuery.h"
#include "Assets/Registry/RegistryView.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"

using namespace frt;
using namespace frt::assets;
using frt::test::CRecordingVcsProvider;
using frt::test::rules::CRulesTree;


namespace
{
constexpr FStringLiteral Salt = "Проблеми";
constexpr FStringLiteral GuidA = "5d1e7a3b9c0f42d68e1a2b3c4d5e6f70";
constexpr FStringLiteral GuidB = "3f2a9c4e7b1d4e0f9a8b6c5d4e3f2a1b";
constexpr FStringLiteral GuidC = "9a8b7c6d5e4f40312a1b0c9d8e7f6a5b";
constexpr FStringLiteral GuidD = "6c2b8d4f1a3e47c59b0d2e4f6a8c0e1d";

SGuid MakeGuid (FStringView Text)
{
	return SGuid::Parse(Text).value_or(SGuid {});
}

// A PNG's header as stb_image's info reads it; Size makes the bytes differ.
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

FString MetaText (FStringView Guid)
{
	return FString::Format("FormatVersion: 1\nGuid: {}\n", Guid);
}

FString P (FStringView Relative)
{
	return FString::Format("/Project/{}", Relative);
}


class CProblemTree : public CRulesTree
{
public:
	explicit CProblemTree (FStringView Name)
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

	void WriteEnginePng (FStringView Relative, uint32 Size = 4u) const
	{
		const std::filesystem::path path = Tree.EngineContent() / Relative.ToPath();
		frt::test::rules::MakeDirectories(path.parent_path());
		ASSERT_TRUE(platform::WriteFileBytes(path, MakePng(Size)));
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
		std::filesystem::rename(Abs(From), Abs(To), ec);
		ASSERT_FALSE(ec) << ec.message();
	}

	[[nodiscard]] bool Exists (FStringView Relative) const
	{
		std::error_code ec;
		return std::filesystem::is_regular_file(Abs(Relative), ec);
	}

	// Automatic repairs off, so each problem stays for its fix-it.
	void StopAutoRepairs () const { WriteProjectRules("FormatVersion: 1\nSafety:\n  AutoRepairMetas: false\n"); }
	[[nodiscard]] FString Vcs (FStringView Relative) const { return FString::FromPath(Abs(Relative).make_preferred()); }
};


// The recording provider with the two commands a person is shown, as Git has them.
class CCommandProvider final : public IVcsProvider
{
public:
	virtual bool Detect (const FString& Root) override { return Inner.Detect(Root); }
	virtual bool IsBusy () const override { return Inner.IsBusy(); }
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
		return Inner.StatusOf(Files, Out);
	}

	virtual SVcsResult GetStaged (std::vector<FString>& Out) override { return Inner.GetStaged(Out); }
	[[nodiscard]] virtual FStringView GetName () const override { return "Probe"; }

	[[nodiscard]] virtual FString GetRestoreCommand (const FString& File) const override
	{
		return "probe restore " + File;
	}

	[[nodiscard]] virtual FString GetAddCommand (const FString& File) const override { return "probe add " + File; }

	CRecordingVcsProvider Inner;
};


jobs::SWorkerPoolDesc MakePoolDesc ()
{
	jobs::SWorkerPoolDesc desc;
	desc.ThreadCount = 2u;
	desc.Name = "Problem List Test";
	return desc;
}


/**
 * A registry with a lifecycle over a tree, as the editor will open one: the provider on /Project, the project salt, a writer
 * that repairs (unless Configure says otherwise), the clock moved only by the test.
 */
class CRig
{
public:
	using FConfigure = std::function<void(SLifecycleDesc&, SAssetRegistryDesc&)>;

	CRig (const CProblemTree& InTree, IVcsProvider& Provider, const FConfigure& Configure = {})
		: Tree(InTree)
		, Pool(MakePoolDesc())
	{
		Lifecycle.Providers = { { ProjectMountId, &Provider } };
		Lifecycle.ProjectSalt = FString(Salt);
		Lifecycle.bRepairs = true;
		Desc.Mounts = std::make_shared<const CMountTable>(Tree.Resolve());
		Desc.Pool = &Pool;
		Desc.bWriter = true;
		Desc.bLoadSnapshots = false;
		Desc.bSnapshotAtShutDown = false;
		Desc.Lifecycle = &Lifecycle;
		if (Configure)
		{
			Configure(Lifecycle, Desc);
		}
		Registry = std::make_unique<CAssetRegistry>(Desc);
		Registry->Start();
		bOpened = Registry->WaitForInitialScan(60.0);
		Now = GetLifecycleNowMs();
	}

	~CRig () { Registry->ShutDown(); }

	void Settle (uint64 AdvanceMs = 0u)
	{
		Now += AdvanceMs;
		ASSERT_TRUE(Registry->GetRepairs()->Settle(Now, 30.0));
	}

	void Scan ()
	{
		const FString paths[] = { FString("/Project") };
		ASSERT_TRUE(Registry->ScanPathsSynchronous(paths, 30.0));
	}

	// What the panel lists: on this thread here, on a worker in the editor.
	[[nodiscard]] std::vector<SProblemEntry> List () const
	{
		return ListAssetProblems(*Registry->Acquire(), MakeProblemListOptions(*Registry, nullptr, nullptr));
	}

	[[nodiscard]] SProblemFixContext Context () const
	{
		return { &Registry->GetMounts(), Registry->GetRepairs(), &Registry->Live() };
	}

	const CProblemTree& Tree;
	jobs::CWorkerPool Pool;
	SLifecycleDesc Lifecycle;
	SAssetRegistryDesc Desc;
	std::unique_ptr<CAssetRegistry> Registry;
	uint64 Now = 0u;
	bool bOpened = false;
};


const SProblemEntry* Find (std::span<const SProblemEntry> Entries, uint32 Code, FStringView Asset)
{
	const auto found = std::find_if(
		Entries.begin(), Entries.end(),
		[&] (const SProblemEntry& Entry) { return Entry.Problem.Code == Code && Entry.Asset == Asset; });
	return found != Entries.end() ? &*found : nullptr;
}

FString Describe (std::span<const SProblemEntry> Entries)
{
	FString text;
	for (const SProblemEntry& entry : Entries)
	{
		text += FString::Format(
			"{} {} [{}] {}\n", FormatDiagnosticCode(entry.Problem.Code), entry.Problem.Subject, entry.Asset,
			entry.Problem.Message);
	}
	return text;
}

std::vector<FString> AssetsOf (std::span<const SProblemGroup> Groups)
{
	std::vector<FString> assets;
	for (const SProblemGroup& group : Groups)
	{
		assets.push_back(group.Asset);
	}
	return assets;
}
}


TEST(ProblemList, TheListIsValidatesWithEachProblemsAssetAndTypeGroupedByAssetAndFiltered)
{
	CProblemTree tree("Список");
	tree.StopAutoRepairs();
	tree.WritePng("Textures/a.png");
	tree.WritePng("Textures/b.png", 5u);
	tree.WriteMeta("Textures/b.png", FString::Format("Guid: {}\nFormatVersion: 1\n", GuidA));   // not canonical: META005
	tree.WritePng("Other/c.png", 6u);
	CRecordingVcsProvider vcs;
	CRig rig(tree, vcs);
	ASSERT_TRUE(rig.bOpened);
	rig.Settle();
	rig.Settle(1600u);

	const std::vector<SProblemEntry> entries = rig.List();
	std::vector<SDiagnostic> validate;
	RunValidation(*rig.Registry->Acquire(), MakeProblemListOptions(*rig.Registry, nullptr, nullptr), validate);
	ASSERT_EQ(entries.size(), validate.size()) << Describe(entries).CStr();
	for (size_t i = 0u; i < entries.size(); ++i)
	{
		EXPECT_EQ(entries[i].Problem, validate[i]) << "validate's list, in its order";
	}

	const SProblemEntry* a = Find(entries, Meta001, P("Textures/a.png"));
	ASSERT_NE(a, nullptr) << Describe(entries).CStr();
	EXPECT_FALSE(a->Type.IsEmpty());
	EXPECT_FALSE(a->bFolder);
	const SProblemEntry* b = Find(entries, Meta005, P("Textures/b.png"));
	ASSERT_NE(b, nullptr) << "a meta's problem goes with its source: " << Describe(entries).CStr();
	EXPECT_EQ(b->Problem.Subject, P("Textures/b.png.meta"));
	EXPECT_EQ(b->Type, a->Type);
	const SProblemEntry* root = Find(entries, Mig001, "/Project");
	ASSERT_NE(root, nullptr) << "no Schemas/Migrations.yml: " << Describe(entries).CStr();
	EXPECT_TRUE(root->bFolder);
	EXPECT_TRUE(root->Type.IsEmpty());
	EXPECT_NE(Find(entries, Mig001, "/Engine"), nullptr) << "every mount: validate and validate --engine together";

	// Grouped by asset, in the registry's order (the portable fold, then bytes), the worst severity first in mind.
	const std::vector<SProblemGroup> all = GroupProblems(entries, SProblemFilter {});
	EXPECT_EQ(
		AssetsOf(all),
		(std::vector<FString> { "/Engine", "/Project", P("Other/c.png"), P("Textures/a.png"), P("Textures/b.png") }));
	const auto group = [&] (FStringView Asset)
	{
		return *std::find_if(all.begin(), all.end(), [&] (const SProblemGroup& G) { return G.Asset == Asset; });
	};
	EXPECT_EQ(group(P("Textures/a.png")).Worst, ESeverity::Error);
	EXPECT_EQ(group(P("Textures/b.png")).Worst, ESeverity::Warning);
	EXPECT_EQ(group(P("Textures/b.png")).Type, a->Type);

	SProblemFilter filter;
	filter.bErrors = false;
	EXPECT_EQ(AssetsOf(GroupProblems(entries, filter)), (std::vector<FString> { P("Textures/b.png") }))
		<< "warnings and infos only";
	filter = {};
	filter.Code = "meta00";
	EXPECT_EQ(
		AssetsOf(GroupProblems(entries, filter)),
		(std::vector<FString> { P("Other/c.png"), P("Textures/a.png"), P("Textures/b.png") }))
		<< "a code's start, in any case";
	filter.Code = "META005";
	EXPECT_EQ(AssetsOf(GroupProblems(entries, filter)), (std::vector<FString> { P("Textures/b.png") }));
	filter = {};
	filter.Code = "MIG";
	EXPECT_EQ(AssetsOf(GroupProblems(entries, filter)), (std::vector<FString> { "/Engine", "/Project" }));
	filter = {};
	filter.Type = a->Type.FoldCase();
	EXPECT_EQ(GroupProblems(entries, filter).size(), 3u) << "a type under the fold; the roots have none";
	filter.Type = "NoSuchType";
	EXPECT_TRUE(GroupProblems(entries, filter).empty());
	filter = {};
	filter.Folder = "/project/textures/";
	EXPECT_EQ(
		AssetsOf(GroupProblems(entries, filter)), (std::vector<FString> { P("Textures/a.png"), P("Textures/b.png") }))
		<< "a folder under the fold, a trailing slash ignored";
	EXPECT_EQ(GetProblemTypes(entries), std::vector<FString> { a->Type });
}

TEST(ProblemList, GoToListsTheAssetItsFolderOrAnOrphansFolderAndOpenNamesTheProblemsFile)
{
	CProblemTree tree("Перейти");
	tree.WritePng("Textures/a.png");
	tree.WritePng("Textures/b.png", 5u);
	CRecordingVcsProvider vcs;
	CRig rig(tree, vcs, [] (SLifecycleDesc&, SAssetRegistryDesc& Desc)
	{
		Desc.Lifecycle = nullptr;
		Desc.bWriter = false;
	});
	ASSERT_TRUE(rig.bOpened);
	const CRegistryView& view = rig.Registry->Live();

	SProblemEntry record;
	record.Asset = P("Textures/a.png");
	record.Type = "Texture";
	EXPECT_EQ(MakeGoToQuery(record), "$Path=\"/Project/Textures/a.png\"");
	std::vector<SRecordId> found;
	EXPECT_EQ(view.RunText(MakeGoToQuery(record), found), std::optional<uint32>(1u));

	SProblemEntry folder;
	folder.Asset = P("Textures");
	folder.bFolder = true;
	EXPECT_EQ(MakeGoToQuery(folder), "dir:\"/Project/Textures\"");
	EXPECT_EQ(view.RunText(MakeGoToQuery(folder), found), std::optional<uint32>(2u));

	SProblemEntry orphan;
	orphan.Asset = P("Textures/Gone.png");
	EXPECT_EQ(MakeGoToQuery(orphan), "dir=\"/Project/Textures\"") << "no record: its folder";
	EXPECT_EQ(view.RunText(MakeGoToQuery(orphan), found), std::optional<uint32>(2u));

	// Quotes and backslashes are escaped as the query reads them back.
	SProblemEntry odd;
	odd.Asset = "/Project/a\"b\\c.png";
	odd.Type = "Texture";
	EXPECT_EQ(MakeGoToQuery(odd), "$Path=\"/Project/a\\\"b\\\\c.png\"");
	SDiagnostic error;
	EXPECT_TRUE(SAssetQuery::Parse(MakeGoToQuery(odd), &error).has_value()) << error.Message.CStr();

	// "Open": the file the problem names, relative to its mount's owner root, else the asset.
	const CMountTable& mounts = rig.Registry->GetMounts();
	SDiagnostic meta001;
	meta001.Subject = P("Textures/a.png");
	meta001.File = "Content/Textures/a.png";
	EXPECT_EQ(
		GetProblemFilePath(meta001, mounts),
		std::optional<std::filesystem::path>((tree.Tree.ProjectContent() / "Textures" / "a.png").lexically_normal()));
	SDiagnostic mig001;
	mig001.Subject = "/Project";
	mig001.File = "Schemas/Migrations.yml";
	EXPECT_EQ(
		GetProblemFilePath(mig001, mounts),
		std::optional<std::filesystem::path>(
			(tree.Tree.ProjectDir() / "Schemas" / "Migrations.yml").lexically_normal()));
	SDiagnostic broken;
	broken.Subject = P("Textures/a.png.meta");
	const std::optional<std::filesystem::path> asset = GetProblemFilePath(broken, mounts);
	ASSERT_TRUE(asset.has_value());
	EXPECT_EQ(asset->lexically_normal(), (tree.Tree.ProjectContent() / "Textures" / "a.png").lexically_normal());
	SDiagnostic nowhere;
	nowhere.Subject = "/Nowhere/x.png";
	EXPECT_FALSE(GetProblemFilePath(nowhere, mounts).has_value());
}

TEST(ProblemList, FixItsAreTheLifecyclesActionsDisabledWhereThisProcessWritesNothingAndEngineFilesOfferFixEngine)
{
	CProblemTree tree("Виправлення");
	tree.StopAutoRepairs();
	tree.WritePng("a.png");
	tree.WriteEnginePng("Fonts/x.png", 9u);
	const FString engineCommand = FString::Format(
		"\"{}\" assets fix --engine", FString::FromPath((tree.Tree.EngineDir() / "FRT.bat").make_preferred()));
	{
		// A reader (a read-only editor, a guest): every action disabled.
		CRecordingVcsProvider vcs;
		CRig rig(tree, vcs, [] (SLifecycleDesc& Lifecycle, SAssetRegistryDesc& Desc)
		{
			Lifecycle.bRepairs = false;
			Desc.bWriter = false;
		});
		ASSERT_TRUE(rig.bOpened);
		rig.Settle();
		rig.Settle(1600u);
		const std::vector<SProblemEntry> entries = rig.List();
		const SProblemEntry* project = Find(entries, Meta001, P("a.png"));
		ASSERT_NE(project, nullptr) << Describe(entries).CStr();
		const std::vector<SProblemFixIt> fixIts = GetProblemFixIts(project->Problem, rig.Context());
		ASSERT_EQ(fixIts.size(), 1u);
		EXPECT_EQ(fixIts[0].Kind, EProblemFixKind::Apply);
		EXPECT_FALSE(fixIts[0].Disabled.IsEmpty()) << "a reader writes nothing";
	}

	CRecordingVcsProvider vcs;
	CRig rig(tree, vcs);
	ASSERT_TRUE(rig.bOpened);
	rig.Settle();
	rig.Settle(1600u);
	const std::vector<SProblemEntry> entries = rig.List();
	const SProblemEntry* project = Find(entries, Meta001, P("a.png"));
	const SProblemEntry* engine = Find(entries, Meta001, "/Engine/Fonts/x.png");
	ASSERT_NE(project, nullptr) << Describe(entries).CStr();
	ASSERT_NE(engine, nullptr) << Describe(entries).CStr();

	const std::vector<SProblemFixIt> projectFixes = GetProblemFixIts(project->Problem, rig.Context());
	ASSERT_EQ(projectFixes.size(), 1u);
	EXPECT_EQ(projectFixes[0].Kind, EProblemFixKind::Apply);
	EXPECT_EQ(projectFixes[0].Label, "Create its meta");
	EXPECT_TRUE(projectFixes[0].Disabled.IsEmpty()) << projectFixes[0].Disabled.CStr();
	EXPECT_EQ(projectFixes[0].Action.Kind, ELifecycleAction::CreateMeta);

	// /Engine is not this Project-owner process's (no engine-owner mode): the action is there, disabled, beside the command
	// that fixes it from the engine's own checkout (edit [14]).
	const std::vector<SProblemFixIt> engineFixes = GetProblemFixIts(engine->Problem, rig.Context());
	ASSERT_EQ(engineFixes.size(), 2u);
	EXPECT_EQ(engineFixes[0].Kind, EProblemFixKind::Apply);
	EXPECT_FALSE(engineFixes[0].Disabled.IsEmpty());
	EXPECT_EQ(engineFixes[1].Kind, EProblemFixKind::Copy);
	EXPECT_EQ(engineFixes[1].Text, engineCommand);
	// With no lifecycle at all, only the command.
	const SProblemFixContext none { &rig.Registry->GetMounts(), nullptr, nullptr };
	const std::vector<SProblemFixIt> commandOnly = GetProblemFixIts(engine->Problem, none);
	ASSERT_EQ(commandOnly.size(), 1u);
	EXPECT_EQ(commandOnly[0].Text, engineCommand);
	EXPECT_TRUE(GetProblemFixIts(project->Problem, none).empty());

	// Applied here, in a tool host (not live): at once, and the next list no longer has it.
	const SRepairReport report = rig.Registry->GetRepairs()->ApplyFix(projectFixes[0].Action);
	EXPECT_EQ(report.Applied, 1u);
	EXPECT_TRUE(tree.Exists("a.png.meta"));
	EXPECT_EQ(Find(rig.List(), Meta001, P("a.png")), nullptr);
}

TEST(ProblemList, AFixAppliedInALiveHostOnlyQueuesAndItsOutcomeComesFromTheLifecycleAndALaterList)
{
	CProblemTree tree("Наживо");
	tree.StopAutoRepairs();
	tree.WritePng("a.png");
	tree.WritePng("b.png", 5u);
	CRecordingVcsProvider vcs;
	CRig rig(tree, vcs, [] (SLifecycleDesc& Lifecycle, SAssetRegistryDesc&) { Lifecycle.bLive = true; });
	ASSERT_TRUE(rig.bOpened);
	rig.Settle();
	rig.Settle(1600u);
	CAssetRepairs& repairs = *rig.Registry->GetRepairs();
	const std::vector<SProblemEntry> before = rig.List();
	const SProblemEntry* a = Find(before, Meta001, P("a.png"));
	const SProblemEntry* b = Find(before, Meta001, P("b.png"));
	ASSERT_NE(a, nullptr) << Describe(before).CStr();
	ASSERT_NE(b, nullptr) << Describe(before).CStr();

	const std::vector<SProblemFixIt> fixA = GetProblemFixIts(a->Problem, rig.Context());
	ASSERT_EQ(fixA.size(), 1u);
	const SRepairReport queued = repairs.ApplyFix(fixA[0].Action);
	EXPECT_EQ(queued.Planned.size(), 1u);
	EXPECT_EQ(queued.Applied + queued.Refused, 0u) << "a live host only queues";
	ASSERT_NE(queued.Ticket, 0u);
	SPendingFix pendingA = MakePendingFix(a->Problem, fixA[0].Label, queued.Ticket);
	EXPECT_EQ(repairs.GetFixResult(queued.Ticket), EFixResult::Queued);
	const uint64 late = rig.Now + 2u * FixOutcomeTimeoutMs;
	EXPECT_EQ(ResolvePendingFix(pendingA, EFixResult::Queued, {}, before, late, late), EFixOutcome::Pending)
		<< "queued however long: it waits for a quiet registry, and has not run";
	EXPECT_EQ(pendingA.DoneMs, 0u);
	rig.Settle();
	EXPECT_TRUE(tree.Exists("a.png.meta"));
	EXPECT_EQ(repairs.GetFixResult(queued.Ticket), EFixResult::Applied);
	// A list made before the op ran says nothing; one made after it without the problem says fixed.
	EXPECT_EQ(
		ResolvePendingFix(pendingA, EFixResult::Applied, {}, before, rig.Now - 1u, rig.Now), EFixOutcome::Pending);
	EXPECT_EQ(pendingA.DoneMs, rig.Now);
	SPendingFix stuck = pendingA;
	EXPECT_EQ(
		ResolvePendingFix(stuck, EFixResult::Applied, {}, before, rig.Now + 1u, rig.Now + 1u), EFixOutcome::Pending);
	EXPECT_EQ(
		ResolvePendingFix(
			stuck, EFixResult::Applied, {}, before, rig.Now + FixOutcomeTimeoutMs, rig.Now + FixOutcomeTimeoutMs),
		EFixOutcome::NoChange)
		<< "applied, and still reported by a list made long after";
	EXPECT_EQ(ResolvePendingFix(pendingA, EFixResult::Applied, {}, rig.List(), rig.Now, rig.Now), EFixOutcome::Fixed);

	// Refused by the VCS: the lifecycle says so, with the refusal's message.
	vcs.Refuse("CheckOut", EVcsError::LockedByOther, "held by a colleague");
	const std::vector<SProblemFixIt> fixB = GetProblemFixIts(b->Problem, rig.Context());
	ASSERT_EQ(fixB.size(), 1u);
	const SRepairReport queuedB = repairs.ApplyFix(fixB[0].Action);
	SPendingFix pendingB = MakePendingFix(b->Problem, fixB[0].Label, queuedB.Ticket);
	rig.Settle();
	EXPECT_FALSE(tree.Exists("b.png.meta"));
	const std::vector<SProblemEntry> after = rig.List();
	FString resultMessage;
	EXPECT_EQ(repairs.GetFixResult(queuedB.Ticket, &resultMessage), EFixResult::Refused);
	FString message;
	EXPECT_EQ(
		ResolvePendingFix(pendingB, EFixResult::Refused, resultMessage, after, rig.Now, rig.Now, &message),
		EFixOutcome::Refused)
		<< Describe(after).CStr();
	EXPECT_FALSE(message.IsEmpty());

	// The refusal's own fix-it is the same action again, to retry: a create, since the file never had a meta.
	const SProblemEntry* refusal = Find(after, Vcs002, P("b.png"));
	ASSERT_NE(refusal, nullptr) << Describe(after).CStr();
	const std::vector<SProblemFixIt> retry = GetProblemFixIts(refusal->Problem, rig.Context());
	ASSERT_EQ(retry.size(), 1u);
	EXPECT_EQ(retry[0].Label, "Retry: Create its meta");
	EXPECT_EQ(retry[0].Action.Kind, ELifecycleAction::CreateMeta);

	// Retried while the VCS still refuses: refused again, though the list alone shows the same VCS002 as before.
	const SDiagnostic refused = refusal->Problem;
	const SRepairReport queuedRetry = repairs.ApplyFix(retry[0].Action);
	SPendingFix pendingRetry = MakePendingFix(refused, retry[0].Label, queuedRetry.Ticket);
	rig.Settle();
	const std::vector<SProblemEntry> again = rig.List();
	EXPECT_NE(Find(again, Vcs002, P("b.png")), nullptr) << Describe(again).CStr();
	EXPECT_EQ(repairs.GetFixResult(queuedRetry.Ticket, &resultMessage), EFixResult::Refused);
	EXPECT_EQ(
		ResolvePendingFix(pendingRetry, EFixResult::Refused, resultMessage, again, rig.Now, rig.Now, &message),
		EFixOutcome::Refused);

	// Let through: applied, and the VCS002 goes.
	vcs.Refuse("CheckOut", EVcsError::None);
	const SProblemEntry* still = Find(again, Vcs002, P("b.png"));
	ASSERT_NE(still, nullptr);
	const std::vector<SProblemFixIt> retryAgain = GetProblemFixIts(still->Problem, rig.Context());
	ASSERT_EQ(retryAgain.size(), 1u);
	const SRepairReport queuedLast = repairs.ApplyFix(retryAgain[0].Action);
	SPendingFix pendingLast = MakePendingFix(still->Problem, retryAgain[0].Label, queuedLast.Ticket);
	rig.Settle();
	EXPECT_TRUE(tree.Exists("b.png.meta"));
	EXPECT_EQ(repairs.GetFixResult(queuedLast.Ticket), EFixResult::Applied);
	EXPECT_EQ(ResolvePendingFix(pendingLast, EFixResult::Applied, {}, rig.List(), rig.Now, rig.Now), EFixOutcome::Fixed)
		<< Describe(rig.List()).CStr();
	EXPECT_EQ(repairs.GetFixResult(queuedLast.Ticket + 1u), EFixResult::Forgotten) << "never queued";
}

TEST(ProblemList, TheProvidersCommandsAreShownForALostMetaAndAnUntrackedHalfAndAnLfsPointerIsAMessage)
{
	CProblemTree tree("Команди");
	tree.StopAutoRepairs();
	tree.WritePng("a.png");
	tree.WriteMeta("a.png", MetaText(GuidA));
	tree.WritePng("c.png", 5u);
	tree.WriteMeta("c.png", MetaText(GuidB));
	tree.WriteProjectContent(
		"Big.png",
		"version https://git-lfs.github.com/spec/v1\noid sha256:4d7a214614ab2935c943f9e0ff69d22eadbb8f32b1258daaa5e2ca24d17e2393\nsize 12345\n");
	CCommandProvider vcs;
	vcs.Inner.SetStatus(tree.Vcs("c.png"), SVcsStatus { EVcsState::Clean, {} });   // the source tracked, its meta not: VCS003
	CRig rig(tree, vcs);
	ASSERT_TRUE(rig.bOpened);
	rig.Settle();
	tree.Remove("a.png.meta");
	rig.Scan();
	rig.Settle();
	rig.Settle(1600u);   // past the removal's grace and the new pointer's creation delay
	const std::vector<SProblemEntry> entries = rig.List();

	const SProblemEntry* lost = Find(entries, Meta008, P("a.png"));
	ASSERT_NE(lost, nullptr) << Describe(entries).CStr();
	const std::vector<SProblemFixIt> restore = GetProblemFixIts(lost->Problem, rig.Context());
	ASSERT_EQ(restore.size(), 2u);
	EXPECT_EQ(restore[0].Kind, EProblemFixKind::Apply);
	EXPECT_EQ(restore[0].Action.Kind, ELifecycleAction::RestoreMeta);
	EXPECT_EQ(restore[0].Label, "Restore the verified copy");
	EXPECT_EQ(restore[1].Kind, EProblemFixKind::Copy);
	EXPECT_EQ(restore[1].Label, "Restore from Probe");
	EXPECT_EQ(restore[1].Text, "probe restore " + tree.Vcs("a.png.meta")) << "shown and copied, never run";

	const SProblemEntry* untracked = Find(entries, Vcs003, P("c.png"));
	ASSERT_NE(untracked, nullptr) << Describe(entries).CStr();
	const std::vector<SProblemFixIt> add = GetProblemFixIts(untracked->Problem, rig.Context());
	ASSERT_EQ(add.size(), 1u);
	EXPECT_EQ(add[0].Kind, EProblemFixKind::Copy);
	EXPECT_EQ(add[0].Text, "probe add " + tree.Vcs("c.png.meta")) << "the half the VCS does not track";
	const SProblemFixContext noProvider { &rig.Registry->GetMounts(), nullptr, nullptr };
	EXPECT_TRUE(GetProblemFixIts(untracked->Problem, noProvider).empty()) << "no provider (None): no command";

	const SProblemEntry* pointer = Find(entries, Vcs004, P("Big.png"));
	ASSERT_NE(pointer, nullptr) << Describe(entries).CStr();
	const std::vector<SProblemFixIt> note = GetProblemFixIts(pointer->Problem, rig.Context());
	ASSERT_EQ(note.size(), 1u);
	EXPECT_EQ(note[0].Kind, EProblemFixKind::Note);
	EXPECT_TRUE(note[0].Text.Contains("git lfs pull"));

	// The restore, applied, writes the copy back: the problem and its commands go.
	EXPECT_EQ(rig.Registry->GetRepairs()->ApplyFix(restore[0].Action).Applied, 1u);
	EXPECT_EQ(tree.Exists("a.png.meta"), true);
	EXPECT_EQ(Find(rig.List(), Meta008, P("a.png")), nullptr);
}

TEST(ProblemList, AMetaSwapsOldSourceOffersRelinkAndANewGuidButNoVcsRestore)
{
	CProblemTree tree("Обмін");
	tree.StopAutoRepairs();
	tree.WritePng("a.png");
	tree.WriteMeta("a.png", MetaText(GuidA));
	CCommandProvider vcs;
	CRig rig(tree, vcs);
	ASSERT_TRUE(rig.bOpened);
	rig.Settle();
	// The meta moved on purpose, to a file that does not exist: GuidA lives on in an orphan meta.
	tree.Rename("a.png.meta", "b.png.meta");
	rig.Scan();
	rig.Settle();
	rig.Settle(1600u);
	rig.Settle(1600u);   // the new GUID's derivation needs the content's hash
	const std::vector<SProblemEntry> entries = rig.List();
	const SProblemEntry* swapped = Find(entries, Meta008, P("a.png"));
	ASSERT_NE(swapped, nullptr) << Describe(entries).CStr();
	const std::vector<SProblemFixIt> fixIts = GetProblemFixIts(swapped->Problem, rig.Context());
	FString labels;
	for (const SProblemFixIt& fix : fixIts)
	{
		labels += fix.Label + "\n";
	}
	const auto has = [&] (FStringView Label, ELifecycleAction Kind)
	{
		return std::any_of(fixIts.begin(), fixIts.end(), [&] (const SProblemFixIt& Fix)
		{
			return Fix.Kind == EProblemFixKind::Apply && Fix.Label == Label && Fix.Action.Kind == Kind;
		});
	};
	EXPECT_TRUE(has("Relink b.png.meta", ELifecycleAction::MoveMeta)) << labels.CStr();
	EXPECT_TRUE(has("Give it a new GUID", ELifecycleAction::CreateMeta)) << labels.CStr();
	EXPECT_TRUE(std::none_of(
		fixIts.begin(), fixIts.end(), [] (const SProblemFixIt& Fix) { return Fix.Kind == EProblemFixKind::Copy; }))
		<< "a restore from the VCS would bring back a second meta with GuidA: " << labels.CStr();
}

TEST(ProblemList, EachFixItsLabelSaysWhatItsActionDoes)
{
	CProblemTree tree("Написи");
	tree.WriteProjectRules("FormatVersion: 1\nSafety:\n  AutoRepairMetas: false\n  AutoResolveDuplicates: false\n");
	tree.WritePng("a.png");
	tree.WriteMeta("a.png", MetaText(GuidA));
	tree.WritePng("b.png", 5u);
	tree.WriteMeta("b.png", MetaText(GuidA));   // a copy: META003
	tree.WritePng("c.png", 6u);
	tree.WriteMeta("c.png", FString::Format("FormatVersion: 1\nGuid: {}\nGuid: {}\n", GuidB, GuidC));   // two GUIDs: META004
	CRecordingVcsProvider vcs;
	CRig rig(tree, vcs);
	ASSERT_TRUE(rig.bOpened);
	rig.Settle();
	rig.Settle(1600u);
	const std::vector<SProblemEntry> entries = rig.List();

	const auto copy = std::find_if(
		entries.begin(), entries.end(), [] (const SProblemEntry& Entry) { return Entry.Problem.Code == Meta003; });
	ASSERT_NE(copy, entries.end()) << Describe(entries).CStr();
	const std::vector<SProblemFixIt> reGuid = GetProblemFixIts(copy->Problem, rig.Context());
	ASSERT_FALSE(reGuid.empty()) << Describe(entries).CStr();
	EXPECT_EQ(reGuid[0].Kind, EProblemFixKind::Apply);
	EXPECT_EQ(reGuid[0].Action.Kind, ELifecycleAction::ReGuid);
	EXPECT_EQ(reGuid[0].Label, "Give the copy a new GUID");
	EXPECT_TRUE(reGuid[0].Text.Contains(MakeGuid(GuidA).ToString())) << reGuid[0].Text.CStr();

	const SProblemEntry* broken = Find(entries, Meta004, P("c.png"));
	ASSERT_NE(broken, nullptr) << Describe(entries).CStr();
	const std::vector<SProblemFixIt> keep = GetProblemFixIts(broken->Problem, rig.Context());
	ASSERT_EQ(keep.size(), 2u);
	EXPECT_EQ(keep[0].Action.Kind, ELifecycleAction::KeepAliasB);
	EXPECT_EQ(keep[0].Label, FString::Format("Keep {{{}}}", MakeGuid(GuidB).ToString()));
	EXPECT_EQ(keep[1].Label, FString::Format("Keep {{{}}}", MakeGuid(GuidC).ToString()));
	EXPECT_TRUE(keep[0].Text.Contains(MakeGuid(GuidC).ToString())) << "the other as its alias: " << keep[0].Text.CStr();
}

TEST(ProblemList, ProvidersSettlingMoveTheRepairsChangesThoughNotTheRevisionAndTheListThenHasValidatesVcs003)
{
	CProblemTree tree("Постачальники");
	tree.StopAutoRepairs();
	tree.WritePng("c.png");
	tree.WriteMeta("c.png", MetaText(GuidB));
	CCommandProvider vcs;
	vcs.Inner.SetStatus(tree.Vcs("c.png"), SVcsStatus { EVcsState::Clean, {} });   // the source tracked, its meta not: VCS003
	// A live host's detection: no provider yet (SetProvider settles each mount later).
	CRig rig(tree, vcs, [] (SLifecycleDesc& Lifecycle, SAssetRegistryDesc&)
	{
		Lifecycle.Providers.clear();
		Lifecycle.bProvidersPending = true;
	});
	ASSERT_TRUE(rig.bOpened);
	rig.Settle();
	CAssetRepairs& repairs = *rig.Registry->GetRepairs();
	EXPECT_EQ(repairs.GetProvider(ProjectMountId), nullptr);
	EXPECT_EQ(Find(rig.List(), Vcs003, P("c.png")), nullptr) << "no VCS is asked before detection settles";

	const uint64 changes = repairs.GetStats().Changes;
	const uint64 revision = rig.Registry->GetRevision();
	for (const SMount& mount : rig.Registry->GetMounts().GetMounts())
	{
		repairs.SetProvider(mount.Id, mount.Id == ProjectMountId ? &vcs : nullptr);
	}
	EXPECT_GT(repairs.GetStats().Changes, changes) << "the panel lists again on this";
	EXPECT_EQ(rig.Registry->GetRevision(), revision) << "which the revision alone would not show";

	// Now the panel's list has what validate lists with the verb's own provider set.
	const std::vector<SProblemEntry> entries = rig.List();
	EXPECT_NE(Find(entries, Vcs003, P("c.png")), nullptr) << Describe(entries).CStr();
	SValidateOptions verb;
	verb.Mounts = &rig.Registry->GetMounts();
	verb.Rules = &rig.Registry->GetRules();
	verb.Providers = { { ProjectMountId, &vcs } };
	std::vector<SDiagnostic> validate;
	RunValidation(*rig.Registry->Acquire(), verb, validate);
	ASSERT_EQ(entries.size(), validate.size()) << Describe(entries).CStr();
	for (size_t i = 0u; i < entries.size(); ++i)
	{
		EXPECT_EQ(entries[i].Problem, validate[i]);
	}
}

// A host that keeps a status table hands validate the pairs it found (SValidateOptions::PairProblems): they are taken for what
// is in scope, under the folder's `Validation:`, and no provider is asked, not even for a pair that the table did not name.
TEST(ProblemList, TheStatusTablesPairsTakeThePlaceOfAskingTheProviders)
{
	CProblemTree tree("Таблиця станів");
	tree.WriteProjectRules("FormatVersion: 1\nSafety:\n  AutoRepairMetas: false\nValidation:\n  VCS003: Error\n");
	tree.WritePng("in/a.png");
	tree.WriteMeta("in/a.png", MetaText(GuidA));
	tree.WritePng("in/b.png", 5u);
	tree.WriteMeta("in/b.png", MetaText(GuidB));
	tree.WritePng("out/c.png", 6u);
	tree.WriteMeta("out/c.png", MetaText(GuidC));
	CCommandProvider vcs;
	// The provider's own answer would name b alone.
	vcs.Inner.SetStatus(tree.Vcs("in/b.png"), SVcsStatus { EVcsState::Clean, {} });
	CRig rig(tree, vcs);
	ASSERT_TRUE(rig.bOpened);
	rig.Settle();

	SValidateOptions options = MakeProblemListOptions(*rig.Registry, nullptr, nullptr);
	ASSERT_EQ(options.PairProblems, nullptr) << "without a table nothing takes the providers' place";
	ASSERT_FALSE(options.Providers.empty());
	std::vector<SDiagnostic> asked;
	RunValidation(*rig.Registry->Acquire(), options, asked);
	EXPECT_EQ(frt::test::rules::CountCode(asked, Vcs003), 1u) << frt::test::rules::DescribeDiagnostics(asked).CStr();

	std::vector<SDiagnostic> pairs(2u);
	for (SDiagnostic& pair : pairs)
	{
		pair.Severity = ESeverity::Warning;
		pair.Code = Vcs003;
		pair.Message = "from the table";
	}
	pairs[0].Subject = P("in/a.png");
	pairs[1].Subject = P("out/c.png");
	options.PairProblems = std::make_shared<const std::vector<SDiagnostic>>(pairs);
	options.Paths = std::vector<FString> { P("in") };
	vcs.Inner.ClearCalls();
	std::vector<SDiagnostic> told;
	RunValidation(*rig.Registry->Acquire(), options, told);
	std::erase_if(told, [] (const SDiagnostic& Problem) { return Problem.Code != Vcs003; });
	ASSERT_EQ(told.size(), 1u) << frt::test::rules::DescribeDiagnostics(told).CStr();
	EXPECT_EQ(told[0].Subject, P("in/a.png"));
	EXPECT_EQ(told[0].Message, "from the table");
	EXPECT_EQ(told[0].Severity, ESeverity::Error) << "the folder's Validation: applies to it as to any other";
	EXPECT_TRUE(vcs.Inner.GetCalls().empty()) << "a provider was asked";

	// A table that found nothing says so: an empty list, not a null one.
	options.PairProblems = std::make_shared<const std::vector<SDiagnostic>>();
	options.Paths.reset();
	told.clear();
	RunValidation(*rig.Registry->Acquire(), options, told);
	EXPECT_EQ(frt::test::rules::CountCode(told, Vcs003), 0u);
	EXPECT_TRUE(vcs.Inner.GetCalls().empty());
}

// MIG002's first reporter (M7 decision 20; Validation.h): in a root whose Schemas/Migrations.yml records documents.material,
// a .frtmat.yml left behind is a warning on that file, File its path, whose message is the fix-it that works for its
// version - `migrate material-refs`, then `migrate documents`, below version 4 (which documents refuses), and `migrate
// documents` alone at the legacy header's version 4 - with --engine on /Engine; a root that has not recorded the part
// reports none, and a .frt material is never one.
TEST(ProblemList, ALegacyMaterialLeftAfterItsMigrationIsMig002NamingTheMigrateStepsThatTakeIt)
{
	CProblemTree tree("Залишок");
	tree.WriteProjectContent("Materials/Камінь.frtmat.yml", "version: 3\nname: Stone\nroughness: 0.5\n");
	tree.WriteMeta("Materials/Камінь.frtmat.yml", MetaText(GuidA));
	tree.WriteProjectContent(
		"Materials/Глина.frtmat.yml", "version: 4\nname: Clay\n$type: frt.Material\n$version: 4\nroughness: 0.75\n");
	tree.WriteMeta("Materials/Глина.frtmat.yml", MetaText(GuidD));
	tree.WriteProjectContent("Materials/Мох.frt", "$type: frt.Material\n$version: 4\nroughness: 0.25\n");
	tree.WriteMeta("Materials/Мох.frt", MetaText(GuidB));
	tree.WriteEngineContent("Materials/Old.frtmat.yml", "version: 3\nname: Old\n");
	tree.WriteEngineContent("Materials/Old.frtmat.yml.meta", MetaText(GuidC));
	const std::filesystem::path projectLedger = tree.Tree.ProjectDir() / "Schemas" / "Migrations.yml";
	const std::filesystem::path engineLedger = tree.Tree.EngineDir() / "Schemas" / "Migrations.yml";
	test::rules::WriteFile(projectLedger, "FormatVersion: 1\nApplied:\n  - metas\n");
	test::rules::WriteFile(engineLedger, "FormatVersion: 1\nApplied:\n  - metas\n");
	CRecordingVcsProvider vcs;
	CRig rig(tree, vcs);
	ASSERT_TRUE(rig.bOpened);
	rig.Settle();
	const std::vector<SProblemEntry> before = rig.List();
	EXPECT_EQ(
		std::count_if(
			before.begin(), before.end(), [] (const SProblemEntry& Entry) { return Entry.Problem.Code == Mig002; }),
		0)
		<< "no root records documents.material yet: " << Describe(before).CStr();

	test::rules::WriteFile(projectLedger, "FormatVersion: 1\nApplied:\n  - documents.material\n  - metas\n");
	const std::vector<SProblemEntry> project = rig.List();
	const SProblemEntry* stray = Find(project, Mig002, P("Materials/Камінь.frtmat.yml"));
	ASSERT_NE(stray, nullptr) << Describe(project).CStr();
	EXPECT_EQ(stray->Problem.Severity, ESeverity::Warning);
	EXPECT_EQ(stray->Problem.Subject, P("Materials/Камінь.frtmat.yml"));
	EXPECT_EQ(stray->Problem.File, "Content/Materials/Камінь.frtmat.yml");
	EXPECT_EQ(
		stray->Problem.Message,
		"'/Project/Materials/Камінь.frtmat.yml' is a legacy material document, and Schemas/Migrations.yml records "
		"documents.material: run FRT.bat assets migrate material-refs, then FRT.bat assets migrate documents, to make it a .frt (documents "
		"refuses one with a .frt beside it)");
	const SProblemEntry* converted = Find(project, Mig002, P("Materials/Глина.frtmat.yml"));
	ASSERT_NE(converted, nullptr) << Describe(project).CStr();
	EXPECT_EQ(
		converted->Problem.Message,
		"'/Project/Materials/Глина.frtmat.yml' is a legacy material document, and Schemas/Migrations.yml "
		"records documents.material: run FRT.bat assets migrate documents to make it a .frt (it refuses one with a .frt beside it)");
	EXPECT_EQ(Find(project, Mig002, P("Materials/Мох.frt")), nullptr) << Describe(project).CStr();
	EXPECT_EQ(Find(project, Mig002, "/Engine/Materials/Old.frtmat.yml"), nullptr)
		<< "the engine's root has not migrated: " << Describe(project).CStr();

	test::rules::WriteFile(engineLedger, "FormatVersion: 1\nApplied:\n  - documents.material\n  - metas\n");
	const std::vector<SProblemEntry> engine = rig.List();
	const SProblemEntry* engineStray = Find(engine, Mig002, "/Engine/Materials/Old.frtmat.yml");
	ASSERT_NE(engineStray, nullptr) << Describe(engine).CStr();
	EXPECT_TRUE(engineStray->Problem.Message.Contains(
		"run FRT.bat assets migrate material-refs --engine, then FRT.bat assets migrate documents "
		"--engine, to make it a .frt"))
		<< engineStray->Problem.Message.CStr();
	EXPECT_EQ(
		std::count_if(
			engine.begin(), engine.end(), [] (const SProblemEntry& Entry) { return Entry.Problem.Code == Mig002; }),
		3);
}

// MIG002's colour-space pattern (M8 decision 28; Validation.h): a normal map (its meta: ColorSpace Normal, Variants Srgb)
// used in a document's albedo slot is MIG002 on that document's albedo.texture once the root records texture-colorspaces,
// with the fix-it in its message; its use in a normal slot and its Srgb variant in an albedo slot are not; before the root
// records the step there is none.
TEST(ProblemList, ATextureUsedInAnotherSpaceThanItsSlotsIsMig002OnceTheRootRecordsTextureColorspaces)
{
	CProblemTree tree("Простір кольору");
	tree.WritePng("Textures/Нормаль.png");
	tree.WriteMeta(
		"Textures/Нормаль.png",
		FString::Format(
			"FormatVersion: 1\nGuid: {}\nSettingsVersion: 1\nSettings:\n  ColorSpace: Normal\n"
			"  Variants: Srgb\n",
			GuidA));
	const auto material = [] (FStringView Body)
	{
		return FString::Format("$type: frt.Material\n$version: 4\n{}", Body);
	};
	tree.WriteProjectContent(
		"Materials/Стіна.frt",
		material(
			FString::Format("albedo:\n  texture: {{ $asset: {}, path: /Project/Textures/Нормаль.png }}\n", GuidA)));
	tree.WriteMeta("Materials/Стіна.frt", MetaText(GuidB));
	tree.WriteProjectContent(
		"Materials/Рельєф.frt",
		material(FString::Format(
			"albedo:\n  texture: {{ $asset: {}, sub: \"variant:Srgb\", path: "
			"/Project/Textures/Нормаль.png }}\nnormal:\n  texture: {{ $asset: {}, path: /Project/Textures/Нормаль.png }}\n",
			GuidA, GuidA)));
	tree.WriteMeta("Materials/Рельєф.frt", MetaText(GuidC));
	const std::filesystem::path ledger = tree.Tree.ProjectDir() / "Schemas" / "Migrations.yml";
	test::rules::WriteFile(
		ledger, "FormatVersion: 1\nApplied:\n  - documents.material\n  - material-refs\n  - metas\n");
	CRecordingVcsProvider vcs;
	CRig rig(tree, vcs);
	ASSERT_TRUE(rig.bOpened);
	rig.Settle();
	const auto count = [] (std::span<const SProblemEntry> Entries)
	{
		return std::count_if(
			Entries.begin(), Entries.end(), [] (const SProblemEntry& Entry) { return Entry.Problem.Code == Mig002; });
	};
	const std::vector<SProblemEntry> before = rig.List();
	EXPECT_EQ(count(before), 0) << "the root does not record texture-colorspaces: " << Describe(before).CStr();

	test::rules::WriteFile(
		ledger,
		"FormatVersion: 1\nApplied:\n  - documents.material\n  - material-refs\n  - metas\n  - texture-colorspaces\n");
	const std::vector<SProblemEntry> migrated = rig.List();
	EXPECT_EQ(count(migrated), 1) << Describe(migrated).CStr();
	const SProblemEntry* wall = Find(migrated, Mig002, P("Materials/Стіна.frt"));
	ASSERT_NE(wall, nullptr) << Describe(migrated).CStr();
	EXPECT_EQ(wall->Problem.Severity, ESeverity::Warning);
	EXPECT_EQ(wall->Problem.FieldPath, "albedo.texture");
	EXPECT_EQ(wall->Problem.File, "Content/Materials/Стіна.frt");
	EXPECT_EQ(wall->Problem.Line, 4u);
	EXPECT_EQ(
		wall->Problem.Message,
		"'/Project/Materials/Стіна.frt': albedo.texture, a Srgb slot, uses '/Project/Textures/Нормаль.png', which is built as "
		"Normal, and Schemas/Migrations.yml records texture-colorspaces: run FRT.bat assets migrate texture-colorspaces to give it the space its uses need");
	EXPECT_EQ(Find(migrated, Mig002, P("Materials/Рельєф.frt")), nullptr)
		<< "the variant in albedo and the main asset in normal: " << Describe(migrated).CStr();
}

// The colour-space pattern across repository roots (Validation.h): an engine texture (no settings: Srgb) in a project
// document's normal slot is MIG002 once the project records texture-colorspaces, and since the project's step never migrates
// another root's texture its message names the engine's root and the variant to list and claim, not that step; the same
// texture in an albedo slot is none, and the field that claims the Normal variant is none.
TEST(ProblemList, ATextureOfAnotherRootUsedInAnotherSpaceIsMig002NamingThatRootAndTheVariantToClaim)
{
	CProblemTree tree("Чужий простір");
	tree.WriteEnginePng("Textures/Шум.png");
	tree.WriteEngineContent("Textures/Шум.png.meta", MetaText(GuidD));
	const auto material = [] (FStringView Body)
	{
		return FString::Format("$type: frt.Material\n$version: 4\n{}", Body);
	};
	const FString engineNoise = FString::Format("{{ $asset: {}, path: /Engine/Textures/Шум.png }}", GuidD);
	tree.WriteProjectContent(
		"Materials/Рельєф.frt", material(FString::Format("normal:\n  texture: {}\n", engineNoise)));
	tree.WriteMeta("Materials/Рельєф.frt", MetaText(GuidB));
	tree.WriteProjectContent("Materials/Фарба.frt", material(FString::Format("albedo:\n  texture: {}\n", engineNoise)));
	tree.WriteMeta("Materials/Фарба.frt", MetaText(GuidC));
	test::rules::WriteFile(
		tree.Tree.ProjectDir() / "Schemas" / "Migrations.yml",
		"FormatVersion: 1\nApplied:\n  - documents.material\n  - material-refs\n  - metas\n  - texture-colorspaces\n");
	CRecordingVcsProvider vcs;
	CRig rig(tree, vcs);
	ASSERT_TRUE(rig.bOpened);
	rig.Settle();
	const auto count = [] (std::span<const SProblemEntry> Entries)
	{
		return std::count_if(
			Entries.begin(), Entries.end(), [] (const SProblemEntry& Entry) { return Entry.Problem.Code == Mig002; });
	};
	const std::vector<SProblemEntry> entries = rig.List();
	EXPECT_EQ(count(entries), 1) << Describe(entries).CStr();
	const SProblemEntry* relief = Find(entries, Mig002, P("Materials/Рельєф.frt"));
	ASSERT_NE(relief, nullptr) << Describe(entries).CStr();
	EXPECT_EQ(relief->Problem.Severity, ESeverity::Warning);
	EXPECT_EQ(relief->Problem.FieldPath, "normal.texture");
	EXPECT_EQ(
		relief->Problem.Message,
		"'/Project/Materials/Рельєф.frt': normal.texture, a Normal slot, uses '/Engine/Textures/Шум.png', which is built as "
		"Srgb, and that texture is of another repository root (/Engine), whose migrate texture-colorspaces counts that root's uses alone: list Normal in "
		"its meta's Settings.Variants and claim it here with sub: \"variant:Normal\", or use a texture of this root");
	EXPECT_FALSE(relief->Problem.Message.Contains("run FRT.bat assets migrate")) << "this root's step cannot settle it";

	tree.WriteProjectContent(
		"Materials/Рельєф.frt",
		material(FString::Format(
			"normal:\n  texture: {{ $asset: {}, sub: \"variant:Normal\", path: "
			"/Engine/Textures/Шум.png }}\n",
			GuidD)));
	const std::vector<SProblemEntry> claimed = rig.List();
	EXPECT_EQ(count(claimed), 0) << "the field claims the Normal variant: " << Describe(claimed).CStr();
}


namespace
{
constexpr FStringLiteral ModelMaterialLedger =
	"FormatVersion: 1\nApplied:\n  - documents.material\n  - material-refs\n  - metas\n  - texture-colorspaces\n";
constexpr FStringLiteral MaterialDocument = "$type: frt.Material\n$version: 4\n";

// Both primitives are reached through the default scene, so Assimp imports both materials before appending its default.
void WriteModelMaterialSource (const CProblemTree& Tree, FStringView Path)
{
	const bool bGlb = Path.EndsWith<ESearchCase::IgnoreCaseAscii>(".glb");
	FString json(R"({
		"asset":{"version":"2.0"},
		"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],
		"meshes":[{"primitives":[{"attributes":{"POSITION":0},"material":0},{"attributes":{"POSITION":0},"material":1}]}],
		"materials":[{"name":"Тіло"},{}],
		"accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]}],
		"bufferViews":[{"buffer":0,"byteLength":36,"target":34962}],
		"buffers":[{)");
	if (!bGlb)
	{
		json += R"("uri":"Качка.bin",)";
	}
	json += R"("byteLength":36}]
	})";
	const uint8 triangle[36] = {
		0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
		0, 0, 128, 63, 0, 0, 0, 0, 0, 0, 0, 0,
		0, 0, 0, 0, 0, 0, 128, 63, 0, 0, 0, 0
	};
	if (!bGlb)
	{
		Tree.WriteProjectContent(Path, json);
		ASSERT_TRUE(
			platform::WriteFileBytes(Tree.Abs(Path).parent_path() / FStringView("Качка.bin").ToPath(), triangle));
		return;
	}

	// A GLB embeds the same triangle in its BIN chunk and pads the JSON chunk to a four-byte boundary.
	const std::span<const uint8> jsonBytes = json.View().AsBytes();
	const uint32 jsonLength = (json.Len() + 3u) & ~3u;
	constexpr uint32 binLength = sizeof(triangle);
	const uint32 totalLength = GlbHeaderBytes + GlbChunkHeaderBytes + jsonLength + GlbChunkHeaderBytes + binLength;
	std::vector<uint8> glb;
	glb.reserve(totalLength);
	const auto appendU32 = [&] (uint32 Value)
	{
		for (uint32 i = 0u; i < 4u; ++i)
		{
			glb.push_back(static_cast<uint8>(Value >> (8u * i)));
		}
	};
	appendU32(GlbMagic);
	appendU32(2u);
	appendU32(totalLength);
	appendU32(jsonLength);
	appendU32(GlbJsonChunkType);
	glb.insert(glb.end(), jsonBytes.begin(), jsonBytes.end());
	glb.insert(glb.end(), jsonLength - json.Len(), ' ');
	appendU32(binLength);
	appendU32(GlbBinChunkType);
	glb.insert(glb.end(), triangle, triangle + binLength);
	ASSERT_TRUE(platform::WriteFileBytes(Tree.Abs(Path), glb));
}

void WriteRemappedDuck (const CProblemTree& Tree)
{
	WriteModelMaterialSource(Tree, "Models/Качка/Качка.gltf");
	Tree.WriteMeta(
		"Models/Качка/Качка.gltf",
		FString::Format(
			"{}SubAssets:\n  Remap:\n    \"material:Тіло\": "
			"{{ $asset: {}, path: /Project/Models/Качка/Качка_mat0.frt }}\n",
			MetaText(GuidA), GuidB));
	Tree.WriteProjectContent("Models/Качка/Качка_mat0.frt", MaterialDocument);
	Tree.WriteMeta("Models/Качка/Качка_mat0.frt", MetaText(GuidB));
}
}


// MIG002's `_mat<N>` pattern (M9a decision 42; Validation.h): beside a model whose meta's SubAssets.Remap names only
// Качка_mat0, the documents named as its material 1 (`material:#1`) and as Assimp's appended default (`material:#default`)
// are MIG002 once the root records model-materials, each message naming its label, the step and the rename; the remapped
// one is not, nor _mat7, which names no material of the model (no label). In a root that does not record the step (behind:
// MIG001 covers it) none is. This fixture needs four material documents and the model with its buffer to cover a remap,
// two labels and an index past the labels.
TEST(ProblemList, ALeftoverModelMaterialDocumentBesideARemappedModelIsMig002OnceTheRootRecordsModelMaterials)
{
	CProblemTree tree("Матеріали качки");
	WriteRemappedDuck(tree);
	tree.WriteProjectContent("Models/Качка/Качка_mat1.frt", MaterialDocument);
	tree.WriteMeta("Models/Качка/Качка_mat1.frt", MetaText(GuidC));
	tree.WriteProjectContent("Models/Качка/Качка_mat2.frt", MaterialDocument);
	tree.WriteMeta("Models/Качка/Качка_mat2.frt", MetaText(GuidD));
	tree.WriteProjectContent("Models/Качка/Качка_mat7.frt", MaterialDocument);
	tree.WriteMeta("Models/Качка/Качка_mat7.frt", MetaText("23a78f12e2cd41eaa48f72b9b8446734"));
	const std::filesystem::path ledger = tree.Tree.ProjectDir() / "Schemas" / "Migrations.yml";
	test::rules::WriteFile(ledger, ModelMaterialLedger);
	CRecordingVcsProvider vcs;
	CRig rig(tree, vcs);
	ASSERT_TRUE(rig.bOpened);
	rig.Settle();
	const auto count = [] (std::span<const SProblemEntry> Entries)
	{
		return std::count_if(
			Entries.begin(), Entries.end(), [] (const SProblemEntry& Entry) { return Entry.Problem.Code == Mig002; });
	};
	const std::vector<SProblemEntry> before = rig.List();
	EXPECT_EQ(count(before), 0) << Describe(before).CStr();

	test::rules::WriteFile(ledger, FString::Format("{}  - model-materials\n", ModelMaterialLedger));
	const std::vector<SProblemEntry> migrated = rig.List();
	EXPECT_EQ(count(migrated), 2) << Describe(migrated).CStr();
	const SProblemEntry* unnamed = Find(migrated, Mig002, P("Models/Качка/Качка_mat1.frt"));
	ASSERT_NE(unnamed, nullptr) << Describe(migrated).CStr();
	EXPECT_EQ(unnamed->Problem.Severity, ESeverity::Warning);
	EXPECT_TRUE(unnamed->Problem.Message.Contains("material:#1"));
	EXPECT_TRUE(unnamed->Problem.Message.Contains("migrate model-materials --material-uses="));
	EXPECT_TRUE(unnamed->Problem.Message.Contains("rename it if it is standalone"));
	const SProblemEntry* appended = Find(migrated, Mig002, P("Models/Качка/Качка_mat2.frt"));
	ASSERT_NE(appended, nullptr) << Describe(migrated).CStr();
	EXPECT_TRUE(appended->Problem.Message.Contains("material:#default"));
	EXPECT_EQ(Find(migrated, Mig002, P("Models/Качка/Качка_mat0.frt")), nullptr);
	EXPECT_EQ(Find(migrated, Mig002, P("Models/Качка/Качка_mat7.frt")), nullptr);
}

// A `_mat<N>` document the Remap block does not name but whose own base: names a material of that model (a migrated
// override that is not the model's Remap target, or one a person wrote) is no MIG002.
TEST(ProblemList, AModelMaterialDocumentWhoseBaseNamesTheModelsMaterialIsNoMig002)
{
	CProblemTree tree("Базовий матеріал");
	WriteRemappedDuck(tree);
	tree.WriteProjectContent(
		"Models/Качка/Качка_mat1.frt",
		FString::Format("{}base: {{ $asset: {}, sub: \"material:#1\" }}\n", MaterialDocument, GuidA));
	tree.WriteMeta("Models/Качка/Качка_mat1.frt", MetaText(GuidC));
	test::rules::WriteFile(
		tree.Tree.ProjectDir() / "Schemas" / "Migrations.yml",
		FString::Format("{}  - model-materials\n", ModelMaterialLedger));
	CRecordingVcsProvider vcs;
	CRig rig(tree, vcs);
	ASSERT_TRUE(rig.bOpened);
	rig.Settle();
	const std::vector<SProblemEntry> entries = rig.List();
	EXPECT_EQ(Find(entries, Mig002, P("Models/Качка/Качка_mat1.frt")), nullptr) << Describe(entries).CStr();
}

// A `_mat<N>` document beside a model whose meta has no Remap block is no MIG002 even where the root records
// model-materials: the migration saw no model use of it, so it is standalone by evidence (Demo's cube_mat0 beside Cube.gltf).
TEST(ProblemList, AModelMaterialDocumentBesideAModelWithNoRemapBlockIsNoMig002)
{
	CProblemTree tree("Окремий матеріал");
	WriteModelMaterialSource(tree, "Models/Куб.gltf");
	tree.WriteMeta("Models/Куб.gltf", MetaText(GuidA));
	tree.WriteProjectContent("Models/Куб_mat0.frt", MaterialDocument);
	tree.WriteMeta("Models/Куб_mat0.frt", MetaText(GuidB));
	test::rules::WriteFile(
		tree.Tree.ProjectDir() / "Schemas" / "Migrations.yml",
		FString::Format("{}  - model-materials\n", ModelMaterialLedger));
	CRecordingVcsProvider vcs;
	CRig rig(tree, vcs);
	ASSERT_TRUE(rig.bOpened);
	rig.Settle();
	const std::vector<SProblemEntry> entries = rig.List();
	EXPECT_EQ(Find(entries, Mig002, P("Models/Куб_mat0.frt")), nullptr) << Describe(entries).CStr();
}

// A remapped .glb beside a `_mat<N>` document can produce MIG002 even when the .gltf beside it has no Remap block.
// Previously the .gltf hit ended the lookup and the document got no warning.
TEST(ProblemList, AGlbSiblingWithARemapBlockReportsMig002WhenTheGltfSiblingHasNoRemapBlock)
{
	CProblemTree tree("Дві моделі качки");
	WriteModelMaterialSource(tree, "Models/Качка.gltf");
	tree.WriteMeta("Models/Качка.gltf", MetaText(GuidA));
	WriteModelMaterialSource(tree, "Models/Качка.glb");
	tree.WriteMeta(
		"Models/Качка.glb",
		FString::Format(
			"{}SubAssets:\n  Remap:\n    \"material:Тіло\": "
			"{{ $asset: {}, path: /Project/Models/Качка_mat0.frt }}\n",
			MetaText(GuidB), GuidD));
	tree.WriteProjectContent("Models/Качка_mat0.frt", MaterialDocument);
	tree.WriteMeta("Models/Качка_mat0.frt", MetaText(GuidD));
	tree.WriteProjectContent("Models/Качка_mat1.frt", MaterialDocument);
	tree.WriteMeta("Models/Качка_mat1.frt", MetaText(GuidC));
	test::rules::WriteFile(
		tree.Tree.ProjectDir() / "Schemas" / "Migrations.yml",
		FString::Format("{}  - model-materials\n", ModelMaterialLedger));
	CRecordingVcsProvider vcs;
	CRig rig(tree, vcs);
	ASSERT_TRUE(rig.bOpened);
	rig.Settle();
	const std::vector<SProblemEntry> entries = rig.List();
	const SProblemEntry* leftover = Find(entries, Mig002, P("Models/Качка_mat1.frt"));
	ASSERT_NE(leftover, nullptr) << Describe(entries).CStr();
	EXPECT_EQ(leftover->Problem.Severity, ESeverity::Warning);
	EXPECT_TRUE(leftover->Problem.Message.Contains("'/Project/Models/Качка.glb' (material:#1)"))
		<< Describe(entries).CStr();
}

// A model's former path cannot make it a sibling of a `_mat<N>` document left behind when the model moved.
// Previously FindByPath followed the former path and validation reported MIG002 for the document.
TEST(ProblemList, AModelMaterialDocumentAtAModelsFormerPathIsNoMig002)
{
	CProblemTree tree("Переміщена качка");
	WriteModelMaterialSource(tree, "Models/New/Качка.gltf");
	tree.WriteMeta(
		"Models/New/Качка.gltf",
		FString::Format(
			"{}SubAssets:\n  Remap:\n    \"material:Тіло\": "
			"{{ $asset: {}, path: /Project/Models/New/Качка_mat0.frt }}\nFormerPaths:\n  - /Project/Models/Old/Качка.gltf\n",
			MetaText(GuidA), GuidB));
	tree.WriteProjectContent("Models/New/Качка_mat0.frt", MaterialDocument);
	tree.WriteMeta("Models/New/Качка_mat0.frt", MetaText(GuidB));
	tree.WriteProjectContent("Models/Old/Качка_mat1.frt", MaterialDocument);
	tree.WriteMeta("Models/Old/Качка_mat1.frt", MetaText(GuidC));
	test::rules::WriteFile(
		tree.Tree.ProjectDir() / "Schemas" / "Migrations.yml",
		FString::Format("{}  - model-materials\n", ModelMaterialLedger));
	CRecordingVcsProvider vcs;
	CRig rig(tree, vcs);
	ASSERT_TRUE(rig.bOpened);
	rig.Settle();
	const auto view = rig.Registry->Acquire();
	const std::optional<SRecordId> moved = view->FindByPath(P("Models/New/Качка.gltf"));
	ASSERT_TRUE(moved.has_value());
	ASSERT_EQ(view->FindByPath(P("Models/Old/Качка.gltf")), moved);
	ASSERT_TRUE(view->FindByPath(P("Models/Old/Качка_mat1.frt")).has_value());
	const std::vector<SProblemEntry> entries = rig.List();
	EXPECT_EQ(Find(entries, Mig002, P("Models/Old/Качка_mat1.frt")), nullptr) << Describe(entries).CStr();
}
