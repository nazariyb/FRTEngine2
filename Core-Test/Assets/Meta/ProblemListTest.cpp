// The editor's Asset problems panel as Core makes it (Assets/Meta/ProblemList.h, design §12.8, M4's H4; edits [14], [18],
// [33]), through a real registry with a lifecycle of its own: the list is exactly what RunValidation (validate's function)
// returns over every mount, each problem with its asset (a meta's source) and type, grouped by asset in the registry's
// order and filtered by severity, code (a prefix, any case), type and folder (under the fold); the browser's
// query lists the asset, its folder or an orphan's folder, and "Open" names the file the problem names;
// the fix-its are the lifecycle's own actions (create, restore, relink, ...), disabled in a mount this process does not
// write, a META001 on /Engine outside engine-owner mode offers the `assets fix --engine` command, a lost meta the
// provider's restore command, an untracked half its add command (absent without a provider) and an LFS pointer a message;
// a meta swap's old source gets no VCS restore, and each fix-it's label says what its action gives the file.
// In a dev build the panel has more. Every fix-it is a command (SAssetCommand): run, its problem goes, and refused, the
// problem stays with the reason beside it (ProblemFixes_T), until a list that was made after the command says otherwise.
// "Fix all safe" is what `validate --fix` would do. Beside the list, never in it, stand the build's problems, what the last
// cook left out and the operations that did not end; files that wait for one external tool are one group. A program that is
// no Blender, or one that is too old, is refused, and the setting stays.
// The repairs' change counter moves when providers settle, which the revision does not show.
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
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <system_error>
#include <thread>
#include <vector>

#include "../Discovery/DiscoveryTestUtils.h"
#include "../Rules/RulesTestUtils.h"
#include "Assets/Builders/ModelBuildTestSupport.h"
#include "Assets/Meta/AssetWriterTestUtils.h"
#include "Assets/Vcs/RecordingVcsProvider.h"
#include "TestCommon.h"

#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRef.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Assets/Cook/CookReport.h"
#include "Assets/Cook/Cooker.h"
#include "Assets/Discovery/MountScanner.h"
#include "Assets/Editing/DataDocument.h"
#include "Assets/Editing/DocumentSet.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/CodeUses.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/MetaVerbs.h"
#include "Assets/Meta/ProblemList.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Pipeline/GltfParse.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Tools/BlenderTool.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Tools/ToolLocate.h"
#include "Assets/Vcs/VcsStatusTable.h"
#include "Config/Config.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/TypeDesc.h"

#include <Windows.h>

using namespace frt;
using namespace frt::assets;
using frt::test::CRecordingVcsProvider;
using frt::test::rules::CRulesTree;


namespace problemtest
{
struct Loot_D
{
	int32 Gold = 1;
};


struct Chest_D
{
	assets::TSoftRowRef<Loot_D> Loot;
	assets::TSoftAssetRef<Chest_D> Next;
	assets::TSoftAssetRef<Chest_D> Pair;   // it has to name one
	int32 Size = 1;
};


struct Look_D
{
	assets::TSoftAssetRef<Chest_D> Icon;
};


struct Hoard_D
{
	assets::TSoftAssetRef<Chest_D> Icon;
	Look_D Stats;
};


struct Item_D
{
	int32 Price = 1;
};


struct Sword_D : Item_D
{
	int32 Edge = 1;
};


struct Axe_D : Item_D
{
	int32 Heft = 1;
};


struct Belt_D
{
	assets::TSoftAssetRef<Item_D> Any;
	assets::TSoftAssetRef<Item_D> Blade;   // a sword alone
};
}


FRT_DECLARE_TYPE(problemtest::Loot_D, "ProblemTest.Loot");
FRT_DECLARE_TYPE(problemtest::Chest_D, "ProblemTest.Chest");
FRT_DECLARE_TYPE(problemtest::Look_D, "ProblemTest.Look");
FRT_DECLARE_TYPE(problemtest::Hoard_D, "ProblemTest.Hoard");
FRT_DECLARE_TYPE(problemtest::Item_D, "ProblemTest.Item");
FRT_DECLARE_TYPE(problemtest::Sword_D, "ProblemTest.Sword");
FRT_DECLARE_TYPE(problemtest::Axe_D, "ProblemTest.Axe");
FRT_DECLARE_TYPE(problemtest::Belt_D, "ProblemTest.Belt");

FRT_REFLECT_STRUCT(problemtest::Loot_D, meta::TableRow)
	FRT_FIELD(Gold)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(problemtest::Chest_D, meta::Primary("ProblemTestChest"))
	FRT_FIELD(Loot)
	FRT_FIELD(Next)
	FRT_FIELD(Pair, meta::Required)
	FRT_FIELD(Size, meta::FormerNames("OldSize"))
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(problemtest::Look_D)
	FRT_FIELD(Icon)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(problemtest::Hoard_D, meta::TableRow)
	FRT_FIELD(Icon)
	FRT_FIELD(Stats)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(problemtest::Item_D, meta::DataAsset)
	FRT_FIELD(Price)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(problemtest::Sword_D, meta::DataAsset, meta::Base<problemtest::Item_D>())
	FRT_FIELD(Edge)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(problemtest::Axe_D, meta::DataAsset, meta::Base<problemtest::Item_D>())
	FRT_FIELD(Heft)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(problemtest::Belt_D, meta::DataAsset)
	FRT_FIELD(Any)
	FRT_FIELD(Blade, meta::AllowedTypes("ProblemTest.Sword"))
FRT_REFLECT_END()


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

	[[nodiscard]] FString Read (FStringView Relative) const
	{
		return platform::ReadFileText(Abs(Relative)).value_or(FString());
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

// What the lifecycle does for a fix-it of its own.
SLifecycleAction ActionOf (const SProblemFixIt& Fix)
{
	const bool bRepair = Fix.Command.Kind == AssetCommandKind_E::Repair && Fix.Command.Repairs.size() == 1u;
	return bRepair ? Fix.Command.Repairs.front() : SLifecycleAction {};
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

	// Grouped by asset: errors before warnings, and among equals the registry's order (the portable fold, then bytes).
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
	SProblemEntry field = *a;
	field.Problem.FieldPath = "Albedo.Texture";
	field.Problem.File = "Source/BlankGame.cpp";
	for (const FStringView text : { FStringView("albedo"), FStringView("blankgame.CPP"), FStringView("  meta001 ") })
	{
		filter = {};
		filter.Text = FString(text);
		EXPECT_TRUE(filter.Matches(field)) << "the line shows it: " << filter.Text.CStr();
	}
	EXPECT_FALSE(filter.Matches(*root));
	filter = {};
	filter.Folder = "/project/textures/";
	EXPECT_EQ(
		AssetsOf(GroupProblems(entries, filter)), (std::vector<FString> { P("Textures/a.png"), P("Textures/b.png") }))
		<< "a folder under the fold, a trailing slash ignored";
	EXPECT_EQ(GetProblemTypes(entries), std::vector<FString> { a->Type });
}

TEST(ProblemList, OpenNamesTheProblemsFile)
{
	CProblemTree tree("Перейти");
	tree.WritePng("Textures/a.png");
	CRecordingVcsProvider vcs;
	CRig rig(tree, vcs, [] (SLifecycleDesc&, SAssetRegistryDesc& Desc)
	{
		Desc.Lifecycle = nullptr;
		Desc.bWriter = false;
	});
	ASSERT_TRUE(rig.bOpened);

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
	EXPECT_EQ(ActionOf(projectFixes[0]).Kind, ELifecycleAction::CreateMeta);

	// /Engine is not this Project-owner process's (no engine-owner mode): the action is there, disabled, beside the command
	// that fixes it from the engine's own checkout (edit [14]).
	const std::vector<SProblemFixIt> engineFixes = GetProblemFixIts(engine->Problem, rig.Context());
	ASSERT_EQ(engineFixes.size(), 2u);
	EXPECT_EQ(engineFixes[0].Kind, EProblemFixKind::Apply);
	EXPECT_TRUE(engineFixes[0].Disabled.Contains("Edit engine content")) << engineFixes[0].Disabled.CStr();
	SProblemFixContext reader = rig.Context();
	reader.WhyReader = "another editor has this project open";
	EXPECT_EQ(GetProblemFixIts(engine->Problem, reader)[0].Disabled, reader.WhyReader)
		<< "what holds for all comes first";
	EXPECT_EQ(engineFixes[1].Kind, EProblemFixKind::Copy);
	EXPECT_EQ(engineFixes[1].Text, engineCommand);
	// With no lifecycle at all, only the command.
	const SProblemFixContext none { &rig.Registry->GetMounts(), nullptr, nullptr };
	const std::vector<SProblemFixIt> commandOnly = GetProblemFixIts(engine->Problem, none);
	ASSERT_EQ(commandOnly.size(), 1u);
	EXPECT_EQ(commandOnly[0].Text, engineCommand);
	EXPECT_TRUE(GetProblemFixIts(project->Problem, none).empty());

	// Applied here, in a tool host (not live): at once, and the next list no longer has it.
	EXPECT_EQ(ApplyRepairs(*rig.Registry, projectFixes[0].Command.Repairs).Applied, 1u);
	EXPECT_TRUE(tree.Exists("a.png.meta"));
	EXPECT_EQ(Find(rig.List(), Meta001, P("a.png")), nullptr);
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
	EXPECT_EQ(ActionOf(restore[0]).Kind, ELifecycleAction::RestoreMeta);
	EXPECT_EQ(restore[0].Label, "Restore the verified copy");
	EXPECT_EQ(restore[1].Kind, EProblemFixKind::Copy);
	EXPECT_EQ(restore[1].Label, "Restore from Probe");
	EXPECT_EQ(restore[1].Text, "probe restore " + tree.Vcs("a.png.meta")) << "shown and copied, never run";

	const SProblemEntry* untracked = Find(entries, Vcs003, P("c.png"));
	ASSERT_NE(untracked, nullptr) << Describe(entries).CStr();
	const std::vector<SProblemFixIt> add = GetProblemFixIts(untracked->Problem, rig.Context());
	ASSERT_FALSE(add.empty());
	EXPECT_EQ(add.back().Kind, EProblemFixKind::Copy);
	EXPECT_EQ(add.back().Text, "probe add " + tree.Vcs("c.png.meta")) << "the half the VCS does not track";
	const SProblemFixContext noProvider { &rig.Registry->GetMounts(), nullptr, nullptr };
	EXPECT_TRUE(GetProblemFixIts(untracked->Problem, noProvider).empty()) << "no provider (None): no command";

	const SProblemEntry* pointer = Find(entries, Vcs004, P("Big.png"));
	ASSERT_NE(pointer, nullptr) << Describe(entries).CStr();
	const std::vector<SProblemFixIt> note = GetProblemFixIts(pointer->Problem, rig.Context());
	ASSERT_EQ(note.size(), 1u);
	EXPECT_EQ(note[0].Kind, EProblemFixKind::Note);
	EXPECT_TRUE(note[0].Text.Contains("git lfs pull"));

	// The restore, applied, writes the copy back: the problem and its commands go.
	EXPECT_EQ(ApplyRepairs(*rig.Registry, restore[0].Command.Repairs).Applied, 1u);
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
			return Fix.Kind == EProblemFixKind::Apply && Fix.Label == Label && ActionOf(Fix).Kind == Kind;
		});
	};
	EXPECT_TRUE(has("Relink b.png.meta", ELifecycleAction::MoveMeta)) << labels.CStr();
	EXPECT_TRUE(has("Give it a new GUID", ELifecycleAction::CreateMeta)) << labels.CStr();
	EXPECT_TRUE(GetSafeFixes(entries, rig.Context()).empty()) << "both are a person's to choose";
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
	EXPECT_EQ(ActionOf(reGuid[0]).Kind, ELifecycleAction::ReGuid);
	EXPECT_EQ(reGuid[0].Label, "Give the copy a new GUID");
	SProblemFixContext context = rig.Context();
	context.Rules = &rig.Registry->GetRules();
	EXPECT_TRUE(GetSafeFixes({ &*copy, 1u }, context).empty()) << "the project's rules leave a copy to a person";
	EXPECT_TRUE(reGuid[0].Text.Contains(MakeGuid(GuidA).ToString())) << reGuid[0].Text.CStr();

	const SProblemEntry* broken = Find(entries, Meta004, P("c.png"));
	ASSERT_NE(broken, nullptr) << Describe(entries).CStr();
	const std::vector<SProblemFixIt> keep = GetProblemFixIts(broken->Problem, rig.Context());
	ASSERT_EQ(keep.size(), 2u);
	EXPECT_EQ(ActionOf(keep[0]).Kind, ELifecycleAction::KeepAliasB);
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

#if FRT_WITH_DEV_TOOLS
// A model cannot be built without the files that it names beside itself, and its line says which one is gone, by its whole path,
// before anything is built. The build's own line for the same file is not shown as well; what else the build says is. (Fails when
// only the build knows of it.)
TEST(ProblemList, AFileThatAModelNeedsAndThatIsGoneIsAProblemOfTheModel)
{
	CProblemTree tree("Без буфера");
	WriteModelMaterialSource(tree, "Models/Качка/Качка.gltf");
	tree.WriteMeta("Models/Качка/Качка.gltf", MetaText(GuidA));
	tree.WriteProjectContent(
		"Models/Дім.gltf",
		R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":4,"uri":"%D0%94%D1%96%D0%BC%20%D0%B4%D1%80%D1%83%D0%B3%D0%B8%D0%B9.bin"}],)"
		R"("images":[{"uri":"Дах.png"}],"textures":[{"source":0}],)"
		R"("materials":[{"name":"Дах","pbrMetallicRoughness":{"baseColorTexture":{"index":0}}}]})");
	tree.WriteMeta("Models/Дім.gltf", MetaText(GuidB));
	tree.WriteProjectContent("Models/Дім другий.bin", "1234");
	tree.WritePng("Models/Дах.png");
	tree.WriteMeta("Models/Дах.png", MetaText(GuidC));
	CRecordingVcsProvider vcs;
	CRig rig(tree, vcs);
	ASSERT_TRUE(rig.bOpened);
	rig.Settle();
	const std::vector<SProblemEntry> whole = rig.List();
	EXPECT_EQ(Find(whole, kRef001, P("Models/Качка/Качка.gltf")), nullptr) << Describe(whole).CStr();
	EXPECT_EQ(Find(whole, kRef001, P("Models/Дім.gltf")), nullptr) << Describe(whole).CStr();

	std::error_code ec;
	ASSERT_TRUE(std::filesystem::remove(tree.Abs("Models/Качка/Качка.bin"), ec));
	ASSERT_TRUE(std::filesystem::remove(tree.Abs("Models/Дім другий.bin"), ec));
	ASSERT_TRUE(std::filesystem::remove(tree.Abs("Models/Дах.png"), ec));
	ASSERT_TRUE(std::filesystem::remove(tree.Abs("Models/Дах.png.meta"), ec));
	rig.Scan();
	const std::vector<SProblemEntry> entries = rig.List();
	const SProblemEntry* const duck = Find(entries, kRef001, P("Models/Качка/Качка.gltf"));
	ASSERT_NE(duck, nullptr) << Describe(entries).CStr();
	EXPECT_EQ(duck->Problem.Severity, ESeverity::Warning) << "as a reference to nothing is";
	EXPECT_EQ(duck->Problem.Message, "it needs /Project/Models/Качка/Качка.bin, which is not there");
	EXPECT_EQ(duck->Problem.FieldPath, "");
	EXPECT_EQ(duck->Reference.Text, "/Project/Models/Качка/Качка.bin");
	EXPECT_TRUE(duck->Reference.Candidates.empty()) << "nothing else takes the place of a buffer";
	EXPECT_TRUE(GetProblemFixIts(*duck, rig.Context()).empty());
	std::vector<FString> house;
	for (const SProblemEntry& entry : entries)
	{
		if (entry.Problem.Code == kRef001 && entry.Asset == P("Models/Дім.gltf"))
		{
			house.push_back(FString::Format("{}: {}", entry.Problem.FieldPath, entry.Problem.Message));
		}
	}
	std::sort(house.begin(), house.end());
	EXPECT_EQ(
		house,
		(std::vector<FString> {
			": it needs /Project/Models/Дім другий.bin, which is not there",
			"images.0.uri: it needs /Project/Models/Дах.png, which is not there"
		}))
		<< Describe(entries).CStr();

	std::vector<SDiagnostic> failed(3u);
	failed[0].Subject = P("Models/Качка/Качка.gltf#material:Тіло");
	failed[0].Message = "GLTF: could not open referenced file \"Качка.bin\"";
	failed[1].Subject = P("Models/Дім.gltf");
	failed[1].Message =
		"GLTF: could not open referenced file \"%D0%94%D1%96%D0%BC%20%D0%B4%D1%80%D1%83%D0%B3%D0%B8%D0%B9.bin\"";
	failed[2].Subject = P("Models/Качка/Качка.gltf");
	failed[2].Message = "не збирається";
	for (SDiagnostic& problem : failed)
	{
		problem.Severity = ESeverity::Error;
		problem.Code = Build001;
	}
	const std::vector<SProblemEntry> built = ListBuildProblems(rig.Registry->Live(), failed, entries);
	ASSERT_EQ(built.size(), 1u) << Describe(built).CStr();
	EXPECT_EQ(built[0].Problem.Message, "не збирається");
	EXPECT_EQ(ListBuildProblems(rig.Registry->Live(), failed, whole).size(), 3u) << "nothing else says it there";

	SValidateOptions options = MakeProblemListOptions(*rig.Registry, nullptr, nullptr);
	EXPECT_TRUE(options.bScanComplete);
	const auto countMissing = [&]
	{
		std::vector<SDiagnostic> problems;
		RunValidation(*rig.Registry->Acquire(), options, problems);
		return std::ranges::count_if(
			problems, [] (const SDiagnostic& Problem) { return !GetMissingCompanion(Problem).IsEmpty(); });
	};
	EXPECT_EQ(countMissing(), 3);
	options.Paths = { P("Models/Качка/Качка.bin") };
	EXPECT_EQ(countMissing(), 1) << "whoever deletes the file names it, and not the model";
	options.Paths = { P("Models/Дах.png") };
	EXPECT_EQ(countMissing(), 1);
	options.Paths.reset();
	options.bScanComplete = false;
	EXPECT_EQ(countMissing(), 0) << "what is not found yet may be there";

	WriteModelMaterialSource(tree, "Models/Качка/Качка.gltf");
	rig.Scan();
	const std::vector<SProblemEntry> back = rig.List();
	EXPECT_EQ(Find(back, kRef001, P("Models/Качка/Качка.gltf")), nullptr) << Describe(back).CStr();
}

// Blender exports a .blend without a sound or a font that it names and does not find, so a .blend builds without them: they are
// among the files whose changes it is read again for, and nobody has to bring them back. (Fails when every such file is needed.)
TEST(ProblemList, AFileThatABlendNamesAndThatIsGoneIsNoProblem)
{
	const CProblemTree tree("Звук");
	CRegistryStore store;
	SRegistryDelta delta;
	delta.Mounts.push_back(SMountUpsert { "Engine", false, EngineMountId });
	delta.Mounts.push_back(SMountUpsert { "Project", false, ProjectMountId });
	for (const auto& [path, importer] :
		{ std::pair("/Project/Сцена.blend", "Model.Blender"), std::pair("/Project/Сцена.gltf", "Model.Gltf") })
	{
		SFileUpsert file;
		file.MountPath = path;
		file.Size = 100u;
		file.Class = EFileClass::Asset;
		delta.FileUpserts.push_back(std::move(file));
		SRecordUpsert record;
		record.FileMountPath = path;
		record.Guid = MakeProvisionalGuid(path);
		record.Type = reflect::core_types::Get().Model;
		record.Importer = importer;
		record.ImportStatus = EImportStatus::Analyzed;
		record.Companions = { "/Project/Звуки/Дощ.wav" };
		delta.RecordUpserts.push_back(std::move(record));
	}
	store.Commit(std::move(delta));
	std::vector<SDiagnostic> missing;
	FindMissingCompanions(store.Live(), tree.Resolve(), missing);
	ASSERT_EQ(missing.size(), 1u);
	EXPECT_EQ(missing[0].Subject, "/Project/Сцена.gltf");
}

// A document with the lines of both sides of a merge has one row, which says where they are. A build that read it says the same
// without the line, and "Retry build" beside it would be of no use before the merge is done.
TEST(ProblemList, ADocumentInTheMiddleOfAMergeHasOneRow)
{
	CProblemTree tree("Злиття");
	constexpr FStringLiteral kHead = "$type: frt.Material\n$version: 4\n";
	tree.WriteProjectContent(
		"Materials/Мох.frt",
		FString::Format("{}<<<<<<< HEAD\nroughness: 0.25\n=======\nroughness: 0.5\n>>>>>>> гілка\n", kHead));
	tree.WriteMeta("Materials/Мох.frt", MetaText(GuidA));
	tree.WriteProjectContent("Materials/Глина.frt", FString::Format("{}roughness: 0.5\n", kHead));
	tree.WriteMeta("Materials/Глина.frt", MetaText(GuidB));
	CRecordingVcsProvider vcs;
	CRig rig(tree, vcs);
	ASSERT_TRUE(rig.bOpened);
	rig.Settle();
	const std::vector<SProblemEntry> entries = rig.List();
	const auto isOfMoss = [] (const SProblemEntry& Entry) { return Entry.Asset == P("Materials/Мох.frt"); };
	ASSERT_EQ(std::ranges::count_if(entries, isOfMoss), 1) << Describe(entries).CStr();
	const SProblemEntry& row = *std::ranges::find_if(entries, isOfMoss);
	EXPECT_EQ(row.Problem.Message, "has merge conflicts (line 3)");
	EXPECT_EQ(row.Problem.Line, 3u);

	std::vector<SDiagnostic> failed(2u);
	failed[0].Subject = P("Materials/Мох.frt");
	failed[0].Message = "the document has merge conflicts";
	failed[1].Subject = P("Materials/Глина.frt");
	failed[1].Message = "не збирається";
	for (SDiagnostic& problem : failed)
	{
		problem.Severity = ESeverity::Error;
		problem.Code = Build001;
	}
	const std::vector<SProblemEntry> built = ListBuildProblems(rig.Registry->Live(), failed, entries);
	ASSERT_EQ(built.size(), 1u) << Describe(built).CStr();
	EXPECT_EQ(built[0].Asset, P("Materials/Глина.frt"));
	EXPECT_EQ(ListBuildProblems(rig.Registry->Live(), failed, {}).size(), 2u) << "nothing else says it there";
}
#endif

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


#if FRT_WITH_DEV_TOOLS
namespace
{
constexpr FStringLiteral kUnknownGuid = "0d9e8f7a6b5c4d3e2f1a0b9c8d7e6f5a";
constexpr FStringLiteral kGoneMaterial = "66d1a2b3c4d5e6f708192a3b4c5d6e7f";


// Git has a command to add a file; a provider without one takes files from here.
class StagingProvider_T final : public IVcsProvider
{
public:
	virtual bool Detect (const FString& Root) override { return Inner.Detect(Root); }
	virtual bool IsBusy () const override { return Inner.IsBusy(); }
	virtual SVcsResult CheckOut (std::span<const FString> Files) override { return Inner.CheckOut(Files); }

	virtual SVcsResult Add (std::span<const FString> Files) override
	{
		const SVcsResult result = Inner.Add(Files);
		for (const FString& file : Files)
		{
			if (bTakesFiles && result.Error == EVcsError::None)
			{
				Inner.SetStatus(file, SVcsStatus { EVcsState::Added, {} });
			}
		}
		return result;
	}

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
	[[nodiscard]] virtual FStringView GetName () const override { return "Depot"; }
	[[nodiscard]] virtual FString GetRestoreCommand (const FString&) const override { return {}; }
	[[nodiscard]] virtual FString GetAddCommand (const FString&) const override { return {}; }

	CRecordingVcsProvider Inner;
	bool bTakesFiles = false;   // what is added is tracked from then on
};


// A project that is open in the editor, as far as its problems need it: a live lifecycle, the source code's uses, the open
// documents and the commands. A frame is one of the editor's.
class FixWorld_T final : public IDataDocumentHost
{
public:
	FixWorld_T (const CProblemTree& InTree, IVcsProvider& Provider)
		: Rig(InTree, Provider, [] (SLifecycleDesc& Lifecycle, SAssetRegistryDesc&) { Lifecycle.bLive = true; })
		, Uses(std::make_unique<CodeUses_T>(*Rig.Registry, Rig.Pool))
		, Documents(this)
	{
		AssetCommandsDesc_D desc;
		desc.Registry = Rig.Registry.get();
		desc.WorkerPool = &Rig.Pool;
		desc.Repairs = Rig.Registry->GetRepairs();
		desc.Documents = &Documents;
		desc.CodeUses = Uses.get();
		desc.Selection = &Selection;
		desc.OpenFile = [] (const std::filesystem::path&) { return false; };
		Commands = std::make_unique<AssetCommands_T>(desc);
	}

	virtual ~FixWorld_T () override
	{
		Commands.reset();
		Status.reset();
		Uses.reset();
	}

	virtual const CMountTable* GetMounts () override { return &Rig.Registry->GetMounts(); }

	// As the editor's: what waits for the check-out of its file, or for a repair, waits there. Without one it is refused.
	virtual jobs::CWorkerPool* GetWorkerPool () override { return &Rig.Pool; }

	virtual SDocumentWriteAccess GetWriteAccess (FStringView) override
	{
		CAssetRepairs& repairs = *Rig.Registry->GetRepairs();
		return repairs.IsWorking()
			? SDocumentWriteAccess { nullptr, {}, true }
			: SDocumentWriteAccess { repairs.GetWriterOf(ProjectMountId), {} };
	}

	void Frame ()
	{
		(void)Rig.Pool.PumpCompletions();
		Rig.Registry->Pump();
		Uses->Pump();
		if (Status != nullptr)
		{
			Status->Pump(GetLifecycleNowMs());
		}
		Commands->Pump();
		(void)Documents.ApplyPending();
		const uint64 nowMs = GetLifecycleNowMs();
		Fixes.Update(
			*Commands, &Documents, Rig.Registry->Live(), ListUnfinishedOperations(*Rig.Registry->GetRepairs()),
			LinesMs != 0u ? LinesMs : nowMs, nowMs);
	}

	// Frames until bDone says so; false: it never did.
	[[nodiscard]] bool Run (const std::function<bool()>& bDone)
	{
		const uint64 end = GetLifecycleNowMs() + 15000u;
		while (!bDone())
		{
			if (GetLifecycleNowMs() > end)
			{
				// What was asked for and refused never comes, and the next run may not show it.
				for (const ProblemFix_D& fix : Fixes.GetAll())
				{
					ADD_FAILURE() << fix.Label.CStr() << " of " << fix.Subject.CStr() << ": " << fix.Text.CStr();
				}
				return false;
			}
			Frame();
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		return true;
	}

	// The project as its files are now, and what is wrong with it.
	void List ()
	{
		Rig.Scan();
		const uint64 madeMs = GetLifecycleNowMs();
		Entries = ListAssetProblems(
			*Rig.Registry->Acquire(), MakeProblemListOptions(*Rig.Registry, Uses.get(), Status.get()));
		Fixes.TakeList(Entries, madeMs);
	}

	// With what a worker of the panel adds to them, but for the last cook.
	[[nodiscard]] ProblemListInputs_D GetInputs () const
	{
		ProblemListInputs_D inputs = GetProblemListInputs(*Rig.Registry, Uses.get(), Status.get());
		inputs.Migrations = FindMigrationsState(Rig.Registry->GetMounts());
		return inputs;
	}

	// Asks for the status of the files once, and waits for the answer that changed something.
	[[nodiscard]] bool AskForStatus ()
	{
		if (!Run([this] { return Rig.Registry->IsIdle(); }))   // the table would ask again after a registry at work
		{
			return false;
		}
		const uint64 revision = Status->GetRevision();
		Status->Request();
		return Run([&] { return Status->GetRevision() != revision; });
	}

	[[nodiscard]] SProblemFixContext Context () const
	{
		return {
			&Rig.Registry->GetMounts(), Rig.Registry->GetRepairs(), &Rig.Registry->Live(), Uses.get(),
			&Rig.Registry->GetRules()
		};
	}

	// The fix-it with that button; one without a label: there is none.
	[[nodiscard]] SProblemFixIt FindFix (const SProblemEntry& Entry, FStringView Label) const
	{
		for (SProblemFixIt& fix : GetProblemFixIts(Entry, Context()))
		{
			if (fix.Label == Label)
			{
				return std::move(fix);
			}
		}
		return {};
	}

	// Presses it, and lets what it began end.
	void Press (const SProblemEntry& Entry, const SProblemFixIt& Fix)
	{
		const SProblemEntry* const entry = &Entry;
		Fixes.Start(Fix, { &entry, 1u }, *Commands, &Documents, Rig.Registry->Live());
		ASSERT_TRUE(Run([this]
		{
			return std::none_of(Fixes.GetAll().begin(), Fixes.GetAll().end(), [] (const ProblemFix_D& Started)
			{
				return Started.State == ProblemFixState_E::Fixing && Started.DoneMs == 0u;
			});
		}));
	}

	// What a person says in the dialog that Fix opens: of a rename, the first of the new names that are free.
	[[nodiscard]] bool Answer (SProblemFixIt& Fix)
	{
		if (Fix.Command.Kind != AssetCommandKind_E::ConfirmRename)
		{
			return true;
		}
		const uint64 ticket = Commands->RequestPlan(Fix.Command);
		const AssetCommandPlan_D* plan = nullptr;
		if (!Run([&] { return (plan = Commands->GetPlan(ticket)) != nullptr; }) || plan->Choices.empty()
			|| plan->Choices.front().Candidates.empty())
		{
			return false;
		}
		Fix.Command.Items.front().From = plan->Choices.front().Subject;
		Fix.Command.Items.front().To = plan->Choices.front().Candidates.front();
		return true;
	}

	// The history's last entry, back or forth, to its end.
	[[nodiscard]] AssetCommandOutcome_D RunUndo (bool bRedo = false)
	{
		const uint64 ticket = bRedo ? Commands->Redo() : Commands->Undo();
		(void)Run([&]
		{
			const AssetCommandState_E state = Commands->GetOutcome(ticket).State;
			return state != AssetCommandState_E::Queued && state != AssetCommandState_E::Running;
		});
		return Commands->GetOutcome(ticket);
	}

	// Presses it, and nothing more: what it began has yet to run.
	void Begin (const SProblemEntry& Entry, const SProblemFixIt& Fix)
	{
		const SProblemEntry* const entry = &Entry;
		Fixes.Start(Fix, { &entry, 1u }, *Commands, &Documents, Rig.Registry->Live());
	}

	// What the inspector sends for a field that was typed into.
	uint64 Edit (const SAssetId& Target, FStringView Field, FStringView Value)
	{
		SAssetCommand edit;
		edit.Kind = AssetCommandKind_E::Edit;
		edit.Target = Target;
		edit.Edit.FieldPath = FString(Field);
		EXPECT_TRUE(reflect::ParseYaml(Value, edit.Edit.Value));
		return Commands->Submit(std::move(edit));
	}

	// The commands that were asked for have ended.
	[[nodiscard]] bool Settle ()
	{
		return Run([this]
		{
			return std::none_of(Fixes.GetAll().begin(), Fixes.GetAll().end(), [] (const ProblemFix_D& Started)
			{
				return Started.State == ProblemFixState_E::Fixing && Started.DoneMs == 0u;
			});
		}) && Run([this] { return !Documents.HasPending(); });
	}

	CRig Rig;
	std::unique_ptr<CodeUses_T> Uses;
	std::unique_ptr<VcsStatusTable_T> Status;   // null: the provider is asked itself, as in a process without the editor
	CDocumentSet Documents;
	AssetSelection_T Selection;
	std::unique_ptr<AssetCommands_T> Commands;
	ProblemFixes_T Fixes;
	std::vector<SProblemEntry> Entries;
	uint64 LinesMs = 0u;   // when the lines beside the list were made; 0: in each frame
};


FString MaterialText (FStringView Reference)
{
	return FString::Format("$type: frt.Material\n$version: 4\nalbedo:\n  texture: {}\n", Reference);
}

// The problem of that asset in that field; one of code 0: there is none.
SProblemEntry TakeProblem (
	std::span<const SProblemEntry> Entries,
	uint32 Code,
	FStringView Asset,
	FStringView FieldPath)
{
	const auto found = std::find_if(Entries.begin(), Entries.end(), [&] (const SProblemEntry& Entry)
	{
		return Entry.Problem.Code == Code && Entry.Asset == Asset && Entry.Problem.FieldPath == FieldPath;
	});
	return found != Entries.end() ? *found : SProblemEntry {};
}

FString DescribeFixes (std::span<const SProblemFixIt> FixIts)
{
	FString text;
	for (const SProblemFixIt& fix : FixIts)
	{
		text.AppendFormat(
			"[{}] {}{}{}\n", fix.Label, fix.Command.Items.empty() && fix.Command.Repairs.empty() ? "" : "a command of ",
			enum_::ToString(fix.Command.Kind), fix.Disabled.IsEmpty() ? "" : " (not here)");
	}
	return text;
}


// A project in which much is wrong, each thing once.
class BrokenProject_T
{
public:
	BrokenProject_T ()
		: Tree("Зламане")
		, Types({
			test::TypeDescOf<problemtest::Loot_D>(), test::TypeDescOf<problemtest::Chest_D>(),
			test::TypeDescOf<problemtest::Look_D>(), test::TypeDescOf<problemtest::Hoard_D>(),
			test::TypeDescOf<problemtest::Item_D>(), test::TypeDescOf<problemtest::Sword_D>(),
			test::TypeDescOf<problemtest::Axe_D>(), test::TypeDescOf<problemtest::Belt_D>()
		})
	{
		Tree.WriteProjectRules(
			"FormatVersion: 1\nSafety:\n  AutoRepairMetas: false\nRules:\n"
			"  - { Match: \"Data/*.csv\", Importer: DataTable.Csv, Settings: { RowType: ProblemTest.Loot } }\n");
		Tree.WritePng("Textures/Камінь.png");
		Tree.WriteMeta("Textures/Камінь.png", MetaText(GuidA));
		Tree.WritePng("Textures/Нове/Іржа.png", 5u);
		Tree.WriteMeta("Textures/Нове/Іржа.png", MetaText(GuidB));
		Tree.WriteProjectContent("Data/Здобич.csv", "Name,Gold\nBow,9\n");
		Tree.WriteMeta("Data/Здобич.csv", MetaText(GuidC));
	}

	void WriteAsset (FStringView Relative, FStringView Text, FStringView MoreMeta = {})
	{
		SGuid guid = MakeGuid(GuidD);
		guid.Bytes[0] = ++Written;
		Tree.WriteProjectContent(Relative, Text);
		Tree.WriteMeta(Relative, MetaText(guid.ToString()) + MoreMeta);
	}

	CProblemTree Tree;
	test::CScopedTestTypes Types;
	StagingProvider_T Vcs;

private:
	uint8 Written = 0u;
};
}


// Every fix-it is a command of the runner. Refused, it writes nothing, its problem stays, and the reason stands beside it.
// Else its problem is gone from the next list. What the history has of it brings the problem back, and takes it away again.
TEST(ProblemList, EachFixItIsACommandThatTakesItsProblemAwayOrLeavesItWithTheReason)
{
	BrokenProject_T project;
	CProblemTree& tree = project.Tree;
	const FString lost = FString::Format("{{ $asset: {}, path: /Project/Textures/Іржа.png }}", kUnknownGuid);
	project.WriteAsset("Materials/Іржавий.frt", MaterialText(lost));
	project.WriteAsset("Materials/Порожній.frt", MaterialText(lost));
	project.WriteAsset(
		"Materials/Варіант.frt",
		MaterialText(
			FString::Format("{{ $asset: {}, sub: \"variant:Старий\", path: /Project/Textures/Камінь.png }}", GuidA)));
	project.WriteAsset("Materials/Переїзд.frt", MaterialText("/project/TEXTURES/камінь.png"));
	tree.WriteMeta("Textures/Нове/Іржа.png", MetaText(GuidB) + "Aliases:\n  - 77d1a2b3c4d5e6f708192a3b4c5d6e7f\n");
	project.WriteAsset(
		"Materials/Давній.frt",
		MaterialText("{ $asset: 77d1a2b3c4d5e6f708192a3b4c5d6e7f, path: /Project/Textures/Нове/Іржа.png }"));
	project.WriteAsset(
		"Data/Скриня.frt",
		FString::Format(
			"$type: ProblemTest.Chest\nLoot: {{ $asset: {}, row: Axe, path: /Project/Data/Здобич.csv }}\nСтаре: 3\n",
			GuidC),
		"FormerNames:\n  - Скринька\n");
	// Its image is in a file of its own, so the model's entry for it is not built.
	tree.WriteProjectContent(
		"Models/Корабель.gltf",
		"{\"asset\":{\"version\":\"2.0\"},\"images\":[{\"uri\":\"hull.png\",\"name\":\"hull\"}],"
		"\"textures\":[{\"source\":0}],"
		"\"materials\":[{\"pbrMetallicRoughness\":{\"baseColorTexture\":{\"index\":0}}}]}");
	tree.WriteMeta("Models/Корабель.gltf", MetaText("33d1a2b3c4d5e6f708192a3b4c5d6e7f"));
	// Its material has another name in the file by now, and what stands in its place is in another folder.
	test::models::SGltfDesc boat;
	boat.BufferUri = "boat.bin";
	for (const FStringView material : { FStringView("Дуб"), FStringView("Сталь") })
	{
		boat.Materials.emplace_back().Name = material;
		boat.Meshes.push_back({ test::models::MakeQuad(0.0f, 1.0f, static_cast<int32>(boat.Materials.size()) - 1) });
	}
	std::vector<uint8> buffer;
	tree.WriteProjectContent("Models/Човен.gltf", test::models::WriteGltfJson(boat, buffer));
	ASSERT_TRUE(platform::WriteFileBytes(tree.Abs("Models/boat.bin"), buffer));
	tree.WriteMeta(
		"Models/Човен.gltf",
		FString::Format(
			"{}SubAssets:\n  Remap:\n    \"material:Сталь\": {{ $asset: {}, path: /Project/Materials/Старе/Корпус.frt }}\n",
			MetaText("55d1a2b3c4d5e6f708192a3b4c5d6e7f"), kGoneMaterial));
	project.WriteAsset(
		"Materials/Весло.frt",
		"$type: frt.Material\n$version: 4\nbase: { $asset: 55d1a2b3c4d5e6f708192a3b4c5d6e7f, sub: \"material:Дерево\", "
		"path: /Project/Models/Човен.gltf }\n");
	tree.WritePng("Models/hull.png", 9u);
	tree.WriteMeta("Models/hull.png", MetaText("44d1a2b3c4d5e6f708192a3b4c5d6e7f"));
	project.WriteAsset(
		"Materials/Корпус.frt",
		MaterialText(
			"{ $asset: 33d1a2b3c4d5e6f708192a3b4c5d6e7f, sub: \"image:hull\", path: /Project/Models/Корабель.gltf }"));
	tree.WritePng("Textures/Без.png", 6u);
	// Two names to Windows, one to a drive that folds the Kelvin sign with the letter.
	const FString kelvin = "Textures/\u212A-схід.png";
	tree.WritePng(kelvin, 7u);
	tree.WriteMeta(kelvin, MetaText("11d1a2b3c4d5e6f708192a3b4c5d6e7f"));
	tree.WritePng("Textures/k-схід.png", 8u);
	tree.WriteMeta("Textures/k-схід.png", MetaText("22d1a2b3c4d5e6f708192a3b4c5d6e7f"));
	ASSERT_NE(tree.Read(kelvin), tree.Read("Textures/k-схід.png")) << "this drive takes the two names for one";
	ASSERT_TRUE(test::discovery::WriteVerbatimFile(tree.Abs("Textures/aux.png")));
	const std::filesystem::path code = tree.Tree.ProjectDir() / "Source" / "Game.cpp";
	test::rules::WriteFile(code, "auto a = FRT_ASSET(\"/Project/Textures/Камінь.png\");\n");
	project.Vcs.Inner.SetStatus(tree.Vcs("Materials/Варіант.frt"), SVcsStatus { EVcsState::Clean, {} });   // its meta is not tracked
	// Two that were moved, and git has written their old metas again, one of them with a change of somebody else.
	tree.WritePng("Метал/Сталь.png", 21u);
	tree.WriteMeta(
		"Метал/Сталь.png",
		MetaText("99d1a2b3c4d5e6f708192a3b4c5d6e7f") + "FormerPaths:\n  - /Project/Textures/Сталь.png\n");
	tree.WriteMeta("Textures/Сталь.png", MetaText("99d1a2b3c4d5e6f708192a3b4c5d6e7f") + "Labels: [ Їхня ]\n");
	tree.WritePng("Метал/Мідь.png", 22u);
	tree.WriteMeta(
		"Метал/Мідь.png",
		MetaText("88d1a2b3c4d5e6f708192a3b4c5d6e7f") + "FormerPaths:\n  - /Project/Textures/Мідь.png\n");
	tree.WriteMeta("Textures/Мідь.png", MetaText("88d1a2b3c4d5e6f708192a3b4c5d6e7f"));

	project.Vcs.bTakesFiles = true;
	FixWorld_T world(tree, project.Vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	ASSERT_TRUE(world.Run([&]
	{
		return world.Uses->GetSnapshot() != nullptr && !world.Rig.Registry->GetRepairs()->IsWorking();
	}));


	struct Case_D
	{
		uint32 Code;
		FString Asset;
		FString Label;
		AssetCommandKind_E Kind;
		EProblemFixKind Fix = EProblemFixKind::Apply;
	};


	const Case_D cases[] = {
		{ kRef001, P("Materials/Іржавий.frt"), "Use Іржа.png", AssetCommandKind_E::Edit },
		{ kRef001, P("Materials/Порожній.frt"), "Clear", AssetCommandKind_E::Edit },
		{ kRef005, P("Materials/Корпус.frt"), "Use the file", AssetCommandKind_E::Edit },
		{ Type003, P("Data/Скриня.frt"), "Drop the field", AssetCommandKind_E::Edit },
		{
			kRef005, P("Materials/Весло.frt"), "Confirm rename...", AssetCommandKind_E::ConfirmRename,
			EProblemFixKind::Ask
		},
		{
			kRef001, P("Models/Човен.gltf"), "Use Корпус.frt", AssetCommandKind_E::ReplaceReferences,
			EProblemFixKind::Ask
		},
		{ Ref002, P("Data/Скриня.frt"), "Confirm rename...", AssetCommandKind_E::ConfirmRename, EProblemFixKind::Ask },
		{ Ref006, P("Materials/Переїзд.frt"), "Write its id and path", AssetCommandKind_E::Edit },
		{ Ref006, P("Materials/Давній.frt"), "Refresh its references", AssetCommandKind_E::RefreshReferences },
		{ Name003, P("Data/Скриня.frt"), "Drop Скринька", AssetCommandKind_E::PruneAliases },
		{ Path001, P(kelvin), "Rename to \u212A-схід_2.png", AssetCommandKind_E::Move, EProblemFixKind::Ask },
		{ Path002, P("Textures/aux.png"), "Rename to aux_.png", AssetCommandKind_E::Move, EProblemFixKind::Ask },
		{ kRef010, "/Project", "Write its GUID", AssetCommandKind_E::PinCodeUse },
		{ Vcs003, P("Materials/Варіант.frt"), "Check out", AssetCommandKind_E::CheckOut },
		{ Meta001, P("Textures/Без.png"), "Create its meta", AssetCommandKind_E::Repair },
		{ Meta002, P("Textures/Сталь.png"), "Use its settings", AssetCommandKind_E::SetMeta },
		{ Meta002, P("Textures/Мідь.png"), "Delete it", AssetCommandKind_E::Delete },
	};
	{
		// The list is a moment old: git has written the meta again since, and only it has what somebody else put into it.
		const auto findSpare = [&] { return Find(world.Entries, Meta002, P("Textures/Мідь.png")); };
		const auto listUntilSame = [&] (bool bSame)
		{
			return world.Run([&]
			{
				world.List();
				const SProblemEntry* const entry = findSpare();
				return entry != nullptr && entry->Moved.has_value() && entry->Moved->bSameSettings == bSame;
			});
		};
		ASSERT_TRUE(listUntilSame(true)) << Describe(world.Entries).CStr();
		const SProblemEntry entry = *findSpare();
		const SProblemFixIt fix = world.FindFix(entry, "Delete it");
		const FString theirs = MetaText("88d1a2b3c4d5e6f708192a3b4c5d6e7f") + "Labels: [ Свіжа ]\n";
		tree.WriteMeta("Textures/Мідь.png", theirs);
		world.Press(entry, fix);
		world.List();
		EXPECT_EQ(tree.Read("Textures/Мідь.png.meta"), theirs);
		const ProblemFix_D* const refused = world.Fixes.Find(entry.Problem);
		if (refused != nullptr)
		{
			EXPECT_TRUE(refused->Text.Contains("has changed since: look again")) << refused->Text.CStr();
		}
		tree.WriteMeta("Textures/Мідь.png", MetaText("88d1a2b3c4d5e6f708192a3b4c5d6e7f"));
		ASSERT_TRUE(listUntilSame(true)) << Describe(world.Entries).CStr();
	}
	constexpr auto kWrites = std::filesystem::perms::owner_write | std::filesystem::perms::group_write
		| std::filesystem::perms::others_write;
	for (const Case_D& wanted : cases)
	{
		SCOPED_TRACE(FString::Format("{} {} {}", FormatDiagnosticCode(wanted.Code), wanted.Asset, wanted.Label).CStr());
		// The lifecycle proposes a meta only for a file that rests.
		ASSERT_TRUE(world.Run([&]
		{
			world.List();
			return Find(world.Entries, wanted.Code, wanted.Asset) != nullptr;
		})) << Describe(world.Entries).CStr();
		const SProblemEntry entry = *Find(world.Entries, wanted.Code, wanted.Asset);
		SProblemFixIt fix = world.FindFix(entry, wanted.Label);
		ASSERT_EQ(fix.Label, wanted.Label) << DescribeFixes(GetProblemFixIts(entry, world.Context())).CStr();
		EXPECT_EQ(fix.Kind, wanted.Fix);
		EXPECT_EQ(fix.Disabled, "");
		ASSERT_EQ(fix.Command.Kind, wanted.Kind);
		ASSERT_TRUE(world.Answer(fix)) << "nothing to choose";
		const auto isListed = [&] { return Find(world.Entries, wanted.Code, wanted.Asset) != nullptr; };
		const auto listUntil = [&] (bool bListed)
		{
			return world.Run([&]
			{
				world.List();
				return isListed() == bListed && (bListed || world.Fixes.Find(entry.Problem) == nullptr);
			});
		};
		const FString last = world.Commands->DescribeUndo();
		const bool bCode = wanted.Kind == AssetCommandKind_E::PinCodeUse;   // no version control is asked about it
		if (bCode)
		{
			std::filesystem::permissions(code, kWrites, std::filesystem::perm_options::remove);
		}
		for (const FStringView call : { FStringView("CheckOut"), FStringView("Move"), FStringView("Delete") })
		{
			project.Vcs.Inner.Refuse(call, EVcsError::LockedByOther, "Оля має його");
		}
		world.Press(entry, fix);
		for (const FStringView call : { FStringView("CheckOut"), FStringView("Move"), FStringView("Delete") })
		{
			project.Vcs.Inner.Refuse(call, EVcsError::None);
		}
		if (bCode)
		{
			std::filesystem::permissions(code, kWrites, std::filesystem::perm_options::add);
		}
		world.List();
		EXPECT_TRUE(isListed()) << "nothing was written";
		const ProblemFix_D* const refused = world.Fixes.Find(entry.Problem);
		ASSERT_NE(refused, nullptr);
		EXPECT_EQ(refused->State, ProblemFixState_E::Refused);
		EXPECT_TRUE(refused->Text.Contains(bCode ? "read-only" : "Оля має його")) << refused->Text.CStr();
		EXPECT_EQ(world.Commands->DescribeUndo(), last);
		if (wanted.Kind == AssetCommandKind_E::Edit)
		{
			EXPECT_TRUE(world.Documents.Close(fix.Command.Target)) << "it is read-only until it is read again";
		}

		world.Press(entry, fix);
		if (bCode)
		{
			SFileChange change;   // what the editor's file watcher says; here is none
			change.Kind = EFileChange::Rescan;
			world.Uses->OnSourcesChanged({ &change, 1u });
		}
		EXPECT_TRUE(listUntil(false)) << Describe(world.Entries).CStr();
		if (wanted.Kind == AssetCommandKind_E::Repair || wanted.Kind == AssetCommandKind_E::CheckOut || bCode)
		{
			EXPECT_EQ(world.Commands->DescribeUndo(), last) << "nothing of it is in the history";
			continue;
		}
		EXPECT_NE(world.Commands->DescribeUndo(), last);
		for (const bool bBack : { true, false })
		{
			const AssetCommandOutcome_D outcome = world.RunUndo(!bBack);
			ASSERT_EQ(outcome.State, AssetCommandState_E::Applied) << outcome.Text.CStr();
			if (wanted.Kind == AssetCommandKind_E::Edit)
			{
				SAssetCommand save;
				save.Kind = AssetCommandKind_E::Save;
				save.Items.push_back({ fix.Command.Target });
				ASSERT_EQ(
					world.Commands->WaitFor(world.Commands->Submit(std::move(save))).State,
					AssetCommandState_E::Applied);
			}
			EXPECT_TRUE(listUntil(bBack)) << (bBack ? "undone" : "done again") << '\n'
				<< Describe(world.Entries).CStr();
		}
	}
	const SProblemEntry variant = TakeProblem(world.Entries, kRef005, P("Materials/Варіант.frt"), "albedo.texture");
	EXPECT_EQ(world.FindFix(variant, "Confirm rename...").Disabled, "the file's settings make it, not its source");
	EXPECT_TRUE(tree.Read("Materials/Іржавий.frt").Contains(GuidB)) << tree.Read("Materials/Іржавий.frt").CStr();
	EXPECT_FALSE(tree.Read("Materials/Порожній.frt").Contains("$asset")) << tree.Read("Materials/Порожній.frt").CStr();
	EXPECT_TRUE(tree.Read("Materials/Корпус.frt").Contains("44d1a2b3c4d5e6f708192a3b4c5d6e7f"))
		<< tree.Read("Materials/Корпус.frt").CStr();
	const FString steel = tree.Read("Метал/Сталь.png.meta");
	EXPECT_TRUE(steel.Contains("Їхня") && steel.Contains("- /Project/Textures/Сталь.png")) << steel.CStr();
	EXPECT_FALSE(tree.Read("Метал/Мідь.png.meta").Contains("Їхня"));
}

// A copied folder gets its new GUIDs as one. While a program holds one of the originals it has to wait: the list says so of
// each file, a press says it once more, and all of it goes by itself when the program has let go.
TEST(ProblemList, ACopiedFolderThatHasToWaitIsListedWithWhatItWaitsFor)
{
	CProblemTree tree("Копія чекає");
	tree.WritePng("Набір/Камінь.png");
	tree.WriteMeta("Набір/Камінь.png", MetaText(GuidA));
	tree.WriteProjectContent(
		"Набір/Глина.frt", MaterialText(FString::Format("{{ $asset: {}, path: /Project/Набір/Камінь.png }}", GuidA)));
	tree.WriteMeta("Набір/Глина.frt", MetaText(GuidB));
	StagingProvider_T vcs;
	FixWorld_T world(tree, vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	ASSERT_TRUE(world.Run([&] { return !world.Rig.Registry->GetRepairs()->IsWorking(); }));

	const HANDLE held = CreateFileW(
		tree.Abs("Набір/Камінь.png.meta").c_str(), GENERIC_READ, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
		nullptr);
	ASSERT_NE(held, INVALID_HANDLE_VALUE);
	std::error_code ec;
	std::filesystem::copy(tree.Abs("Набір"), tree.Abs("Набір2"), ec);   // not the one that is held
	for (const FStringView name :
		{ FStringView("Камінь.png"), FStringView("Глина.frt"), FStringView("Глина.frt.meta") })
	{
		std::filesystem::copy_file(
			tree.Abs("Набір") / name.ToPath(), tree.Abs("Набір2") / name.ToPath(),
			std::filesystem::copy_options::overwrite_existing, ec);
	}
	tree.WriteMeta("Набір2/Камінь.png", MetaText(GuidA));
	const FString stone = P("Набір2/Камінь.png");
	const FString clay = P("Набір2/Глина.frt");
	const auto isWaiting = [&] (FStringView Asset)
	{
		const SProblemEntry* const entry = Find(world.Entries, Meta003, Asset);
		return entry != nullptr && entry->Problem.Message.Contains("once this is over");
	};
	EXPECT_TRUE(world.Run([&]
	{
		world.List();
		return isWaiting(stone) && isWaiting(clay);
	})) << Describe(world.Entries).CStr();
	const SProblemEntry* const listed = Find(world.Entries, Meta003, stone);
	ASSERT_NE(listed, nullptr);
	const SProblemEntry entry = *listed;
	EXPECT_EQ(entry.Problem.Severity, ESeverity::Error);
	const SProblemFixIt fix = world.FindFix(entry, "Give the copy a new GUID");
	ASSERT_EQ(fix.Command.Kind, AssetCommandKind_E::Repair);
	EXPECT_EQ(fix.Disabled, "");
	world.Press(entry, fix);
	world.List();
	const ProblemFix_D* const pressed = world.Fixes.Find(entry.Problem);
	ASSERT_NE(pressed, nullptr);
	EXPECT_EQ(pressed->State, ProblemFixState_E::Refused);
	EXPECT_TRUE(pressed->Text.Contains("Набір/Камінь.png")) << pressed->Text.CStr();
	EXPECT_TRUE(tree.Read("Набір2/Глина.frt.meta").Contains(GuidB)) << "nothing of the folder without the rest";

	CloseHandle(held);
	EXPECT_TRUE(world.Run([&]
	{
		world.List();
		return Find(world.Entries, Meta003, stone) == nullptr && Find(world.Entries, Meta003, clay) == nullptr
			&& !tree.Read("Набір2/Глина.frt").Contains(GuidA);
	})) << Describe(world.Entries).CStr();
	EXPECT_EQ(world.Fixes.Find(entry.Problem), nullptr);
	EXPECT_FALSE(tree.Read("Набір2/Камінь.png.meta").Contains(GuidA));
	const FString stoneMeta = tree.Read("Набір2/Камінь.png.meta");
	const FString guid(stoneMeta.View().RightChop(stoneMeta.View().Find("Guid: ") + 6u).Left(32u));
	EXPECT_TRUE(tree.Read("Набір2/Глина.frt").Contains(guid)) << "it uses the stone of its own folder now";
	EXPECT_TRUE(tree.Read("Набір/Глина.frt").Contains(GuidA));
}

// An operation that did not end stands in the list until it is run on or given up: no other one of its root runs before.
TEST(ProblemList, AnOperationThatDidNotEndIsOneEntryWithRetryAndAbandon)
{
	for (const FStringView label : { FStringView("Retry"), FStringView("Abandon") })
	{
		SCOPED_TRACE(FString(label).CStr());
		BrokenProject_T project;
		FixWorld_T world(project.Tree, project.Vcs);
		ASSERT_TRUE(world.Rig.bOpened);
		CAssetRepairs& repairs = *world.Rig.Registry->GetRepairs();
		ASSERT_TRUE(world.Run([&] { return !repairs.IsWorking(); }));
		EXPECT_TRUE(ListUnfinishedOperations(repairs).empty());

		const auto moveStep = [&] (FStringView From, FStringView To)
		{
			SAssetOpStep step;
			step.Kind = EAssetOpStep::Move;
			step.Path = P(From);
			step.ToPath = P(To);
			step.Hash = hash::HashContent(project.Tree.Read(From).AsBytes());
			return step;
		};
		AssetOpRequest_D move;
		move.Mount = ProjectMountId;
		move.Make = [&] (const CAssetWriter&, const CRegistryView&, SAssetOp& Out, std::vector<SDiagnostic>&)
		{
			Out.Id = SGuid::NewRandom();
			Out.Verb = "move";
			Out.Steps = {
				moveStep("Textures/Камінь.png", "Textures/Скеля.png"),
				moveStep("Textures/Камінь.png.meta", "Textures/Скеля.png.meta")
			};
			return true;
		};
		std::optional<AssetOpState_E> ended;
		move.OnDone = [&] (const AssetOpOutcome_D& Outcome) { ended = Outcome.State; };
		repairs.GetWriter()->SetStopAfterStepForTest(1u);
		(void)repairs.SubmitOp(std::move(move));
		ASSERT_TRUE(world.Run([&] { return ended.has_value(); }));
		ASSERT_EQ(*ended, AssetOpState_E::Unfinished);

		const std::vector<SProblemEntry> lines = ListUnfinishedOperations(repairs);
		ASSERT_EQ(lines.size(), 1u);
		EXPECT_EQ(lines[0].Origin, ProblemOrigin_E::Operation);
		EXPECT_EQ(lines[0].Asset, "/Project");
		EXPECT_EQ(lines[0].Problem.Severity, ESeverity::Error);
		EXPECT_TRUE(lines[0].Problem.Message.View().StartsWith("A move could not go on. The move of "))
			<< lines[0].Problem.Message.CStr();
		const std::vector<SProblemFixIt> fixIts = GetProblemFixIts(lines[0], world.Context());
		ASSERT_EQ(fixIts.size(), 2u) << DescribeFixes(fixIts).CStr();
		EXPECT_EQ(fixIts[0].Label, "Retry");
		EXPECT_EQ(fixIts[0].Command.Kind, AssetCommandKind_E::RetryOperation);
		EXPECT_EQ(fixIts[1].Label, "Abandon");
		EXPECT_EQ(fixIts[1].Command.Kind, AssetCommandKind_E::AbandonOperation);
		const SProblemFixIt fix = world.FindFix(lines[0], label);
		ASSERT_EQ(fix.Command.Items.size(), 1u);
		EXPECT_EQ(fix.Command.Items[0].From, "/Project");
		world.Press(lines[0], fix);
		ASSERT_TRUE(world.Run([&] { return world.Fixes.Find(lines[0].Problem) == nullptr; }));
		EXPECT_TRUE(repairs.GetUnfinishedOps().empty());
	}
}

// The meta of a copy is written before its file. Those of an operation that waits make one group, and one that has nothing to do
// with it stays as it is.
TEST(ProblemList, TheLoneMetasOfAnOperationThatDidNotEndAreOneGroup)
{
	for (const FStringView label : { FStringView("Retry"), FStringView("Abandon") })
	{
		SCOPED_TRACE(FString(label).CStr());
		BrokenProject_T project;
		FixWorld_T world(project.Tree, project.Vcs);
		ASSERT_TRUE(world.Rig.bOpened);
		CAssetRepairs& repairs = *world.Rig.Registry->GetRepairs();
		ASSERT_TRUE(world.Run([&] { return !repairs.IsWorking(); }));
		AssetOpRequest_D copy;
		copy.Mount = ProjectMountId;
		copy.Make = [&] (const CAssetWriter&, const CRegistryView&, SAssetOp& Out, std::vector<SDiagnostic>&)
		{
			Out = test::meta::MakeOp({
				test::meta::WriteStep(P("Textures/Перша.png.meta"), MetaText("88d1a2b3c4d5e6f708192a3b4c5d6e7f")),
				test::meta::WriteStep(P("Textures/Друга.png.meta"), MetaText("77d1a2b3c4d5e6f708192a3b4c5d6e7f")),
				test::meta::CopyStep(
					P("Textures/Камінь.png"), P("Textures/Перша.png"), project.Tree.Read("Textures/Камінь.png")),
				test::meta::CopyStep(
					P("Textures/Камінь.png"), P("Textures/Друга.png"), project.Tree.Read("Textures/Камінь.png"))
			});
			return true;
		};
		std::optional<AssetOpState_E> ended;
		copy.OnDone = [&] (const AssetOpOutcome_D& Outcome) { ended = Outcome.State; };
		repairs.GetWriter()->SetStopAfterStepForTest(2u);
		(void)repairs.SubmitOp(std::move(copy));
		ASSERT_TRUE(world.Run([&] { return ended.has_value(); }));
		ASSERT_EQ(*ended, AssetOpState_E::Unfinished);
		project.Tree.WriteMeta("Textures/Сталь.png", MetaText("99d1a2b3c4d5e6f708192a3b4c5d6e7f"));

		const auto findLone = [&] (FStringView Relative) { return Find(world.Entries, Meta002, P(Relative)); };
		const auto listUntil = [&] (bool bLeft)
		{
			return world.Run([&]
			{
				world.List();
				return (findLone("Textures/Перша.png") != nullptr) == bLeft
					&& (findLone("Textures/Друга.png") != nullptr) == bLeft
					&& findLone("Textures/Сталь.png") != nullptr;
			});
		};
		ASSERT_TRUE(listUntil(true)) << Describe(world.Entries).CStr();
		const FString cause = "Metas of the unfinished operation: Retry clears them";
		EXPECT_EQ(findLone("Textures/Перша.png")->Cause, cause);
		EXPECT_EQ(findLone("Textures/Друга.png")->Cause, cause);
		EXPECT_EQ(findLone("Textures/Сталь.png")->Cause, "");

		const std::vector<SProblemEntry> lines = ListUnfinishedOperations(repairs);
		ASSERT_EQ(lines.size(), 1u);
		world.Press(lines[0], world.FindFix(lines[0], label));
		ASSERT_TRUE(world.Run([&] { return repairs.GetUnfinishedOps().empty(); }));
		ASSERT_TRUE(listUntil(label == "Abandon")) << Describe(world.Entries).CStr();
		if (label == "Abandon")
		{
			EXPECT_EQ(findLone("Textures/Перша.png")->Cause, "") << "nobody can retry it any more";
		}
	}
}

// What the commands say, beyond their kind: whom they are about, as the runner's plans read it.
TEST(ProblemList, AFixItsCommandNamesWhatItsProblemIsAbout)
{
	BrokenProject_T project;
	CProblemTree& tree = project.Tree;
	project.WriteAsset("Data/Інша.frt", "$type: ProblemTest.Chest\n");
	project.WriteAsset(
		"Data/Скриня.frt",
		FString::Format(
			"$type: ProblemTest.Chest\nLoot: {{ $asset: {0}, row: Axe, path: /Project/Data/Здобич.csv }}\n"
			"Next: {{ $asset: {1}, path: /Project/Data/Стара.frt }}\nPair: {{ $asset: {1}, path: /Project/Data/Стара.frt }}\n"
			"OldSize: 3\nSize: 4\n",
			GuidC, kUnknownGuid));
	test::rules::WriteFile(
		tree.Tree.ProjectDir() / "Source" / "Game.cpp",
		FString::Format(
			"\nauto a = FRT_ASSET(\"/Project/Textures/Камінь.png\");\n"
			"auto b = FRT_ASSET(\"{}\", \"/Project/Textures/Іржа.png\");\n",
			GuidB));
	FixWorld_T world(tree, project.Vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	ASSERT_TRUE(world.Run([&] { return world.Uses->GetSnapshot() != nullptr; }));
	world.List();
	const CRegistryView& view = world.Rig.Registry->Live();
	const SAssetId chest = [&]
	{
		SAssetData data;
		(void)view.GetRecord(view.FindByPath(P("Data/Скриня.frt")).value_or(SRecordId {}), data);
		return data.Id;
	}();

	const SProblemEntry* const row = Find(world.Entries, Ref002, P("Data/Скриня.frt"));
	ASSERT_NE(row, nullptr) << Describe(world.Entries).CStr();
	EXPECT_EQ(row->Reference.File, P("Data/Здобич.csv"));
	EXPECT_EQ(row->Reference.Label, "Axe");
	const SProblemFixIt rename = world.FindFix(*row, "Confirm rename...");
	ASSERT_EQ(rename.Command.Items.size(), 1u);
	EXPECT_EQ(rename.Command.Items[0].Asset, (SAssetId { MakeGuid(GuidC), 0u }))
		<< "the table, whose meta takes the answer";

	for (const SProblemEntry& entry : world.Entries)
	{
		if (entry.Problem.Code != kRef001)
		{
			continue;
		}
		const SProblemFixIt clear = world.FindFix(entry, "Clear");
		EXPECT_EQ(clear.Command.Target, chest);
		EXPECT_EQ(clear.Command.Edit.FieldPath, entry.Problem.FieldPath);
		EXPECT_EQ(clear.Disabled.IsEmpty(), entry.Problem.FieldPath == "Next") << "Pair has to name something";
	}

	const SProblemEntry* const former = Find(world.Entries, Type003, P("Data/Скриня.frt"));
	ASSERT_NE(former, nullptr) << Describe(world.Entries).CStr();
	EXPECT_EQ(former->Field, "OldSize");
	const FString before = tree.Read("Data/Скриня.frt");
	world.Press(SProblemEntry(*former), world.FindFix(*former, "Drop the field"));
	const FString after = tree.Read("Data/Скриня.frt");
	EXPECT_TRUE(before.Contains("OldSize: 3") && before.Contains("Size: 4")) << before.CStr();
	EXPECT_FALSE(after.Contains("OldSize")) << after.CStr();
	EXPECT_TRUE(after.Contains("Size: 4")) << "the field's own value stays: " << after.CStr();
	CDataDocument* const document = world.Documents.Find(chest);
	ASSERT_NE(document, nullptr);
	FString error;
	ASSERT_TRUE(document->Undo(&error)) << error.CStr();
	EXPECT_TRUE(document->GetTree().GetRoot().FindChild("OldSize").IsValid());
	ASSERT_TRUE(document->Redo(&error)) << error.CStr();
	EXPECT_FALSE(document->GetTree().GetRoot().FindChild("OldSize").IsValid());

	const SProblemEntry* const code = Find(world.Entries, kRef010, "/Project");
	ASSERT_NE(code, nullptr) << Describe(world.Entries).CStr();
	const SProblemFixIt pin = world.FindFix(*code, "Write its GUID");
	ASSERT_EQ(pin.Command.Items.size(), 1u);
	EXPECT_EQ(pin.Command.Items[0].Asset, (SAssetId { MakeGuid(GuidA), 0u }));
	EXPECT_TRUE(pin.Command.Items[0].From.EndsWith("/Source/Game.cpp:2:10")) << pin.Command.Items[0].From.CStr();

	// The second one has its GUID: the button is about what it does write.
	const SProblemEntry* const moved = Find(world.Entries, Ref006, "/Project");
	ASSERT_NE(moved, nullptr) << Describe(world.Entries).CStr();
	const SProblemFixIt path = world.FindFix(*moved, "Write its path");
	EXPECT_EQ(path.Label, "Write its path") << DescribeFixes(GetProblemFixIts(*moved, world.Context())).CStr();
	EXPECT_EQ(path.Text, "writes the asset's path of today into Source/Game.cpp: undo it in your code editor");
	EXPECT_EQ(path.Command.Kind, AssetCommandKind_E::PinCodeUse);
	ASSERT_EQ(path.Command.Items.size(), 1u);
	EXPECT_EQ(path.Command.Items[0].Asset, (SAssetId { MakeGuid(GuidB), 0u }));
}

// The label of a sub-asset is in the document alone: the registry knows only the id that was made of it.
TEST(ProblemList, AMissingSubAssetIsNamedAsTheDocumentNamesIt)
{
	BrokenProject_T project;
	project.WriteAsset(
		"Materials/Варіант.frt",
		MaterialText(
			FString::Format("{{ $asset: {}, sub: \"variant:Старий\", path: /Project/Textures/Камінь.png }}", GuidA)));
	FixWorld_T world(project.Tree, project.Vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	world.List();
	const SProblemEntry* const missing = Find(world.Entries, kRef005, P("Materials/Варіант.frt"));
	ASSERT_NE(missing, nullptr) << Describe(world.Entries).CStr();
	EXPECT_EQ(missing->Reference.Label, "variant:Старий");
	EXPECT_EQ(missing->Reference.File, P("Textures/Камінь.png"));
	EXPECT_TRUE(GetProblemText(*missing).Contains("variant:Старий")) << GetProblemText(*missing).CStr();
}

// A document with changes of the user's is not saved behind their back: the fix is in it, and the line says so.
TEST(ProblemList, AFixInADocumentWithUnsavedChangesWaitsForItsSave)
{
	BrokenProject_T project;
	const FString lost = FString::Format("{{ $asset: {}, path: /Project/Textures/Іржа.png }}", kUnknownGuid);
	project.WriteAsset("Materials/Іржавий.frt", MaterialText(lost));
	FixWorld_T world(project.Tree, project.Vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	world.List();
	const SProblemEntry* const found = Find(world.Entries, kRef001, P("Materials/Іржавий.frt"));
	ASSERT_NE(found, nullptr) << Describe(world.Entries).CStr();
	const SProblemEntry entry = *found;

	SAssetCommand roughness;
	roughness.Kind = AssetCommandKind_E::Edit;
	roughness.Target = entry.Id;
	roughness.Edit.FieldPath = "roughness";
	ASSERT_TRUE(reflect::ParseYaml("0.25", roughness.Edit.Value));
	SDiagnostic problem;
	ASSERT_NE(world.Documents.Open(entry.Id, entry.Asset, &problem), nullptr) << problem.Message.CStr();
	const uint64 edit = world.Commands->Submit(std::move(roughness));
	ASSERT_TRUE(world.Run([&] { return world.Commands->GetOutcome(edit).State == AssetCommandState_E::Applied; }));

	const FString before = project.Tree.Read("Materials/Іржавий.frt");
	world.Press(entry, world.FindFix(entry, "Use Іржа.png"));
	world.List();
	EXPECT_EQ(project.Tree.Read("Materials/Іржавий.frt"), before) << "nobody asked to save the roughness";
	const ProblemFix_D* const waiting = world.Fixes.Find(entry.Problem);
	ASSERT_NE(waiting, nullptr);
	EXPECT_EQ(waiting->State, ProblemFixState_E::Unsaved) << waiting->Text.CStr();
	EXPECT_TRUE(waiting->Text.Contains("saved")) << waiting->Text.CStr();

	SAssetCommand save;
	save.Kind = AssetCommandKind_E::Save;
	const uint64 saved = world.Commands->Submit(std::move(save));
	ASSERT_TRUE(world.Run([&] { return world.Commands->GetOutcome(saved).State == AssetCommandState_E::Applied; }));
	world.List();
	EXPECT_EQ(world.Fixes.Find(entry.Problem), nullptr) << "the problem went with the save";
}

// No path names a key that has a dot in it: the path of "albedo.texture" is that of the field texture of albedo.
TEST(ProblemList, AKeyWithADotInItIsNotDroppedInPlaceOfTheFieldThatItsPathNames)
{
	BrokenProject_T project;
	project.WriteAsset(
		"Materials/Крапка.frt",
		FString::Format(
			"{}albedo.texture: 5\n",
			MaterialText(FString::Format("{{ $asset: {}, path: /Project/Textures/Камінь.png }}", GuidA))));
	FixWorld_T world(project.Tree, project.Vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	world.List();
	const SProblemEntry entry = TakeProblem(world.Entries, Type003, P("Materials/Крапка.frt"), "albedo.texture");
	ASSERT_TRUE(entry.Id.IsValid()) << Describe(world.Entries).CStr();
	for (const SProblemFixIt& fix : GetProblemFixIts(entry, world.Context()))
	{
		EXPECT_NE(fix.Kind, EProblemFixKind::Apply) << fix.Label.CStr();
		if (fix.Kind == EProblemFixKind::Apply)
		{
			world.Press(entry, fix);
		}
	}
	const FString text = project.Tree.Read("Materials/Крапка.frt");
	EXPECT_TRUE(text.Contains(GuidA)) << "the texture was never the problem: " << text.CStr();
}

// Between "A" with the field Stats.Icon and "A.Stats" with the field Icon the path of a field alone cannot tell.
TEST(ProblemList, ARowsFieldIsThatOfTheRowThatRefersWhateverTheKeysOfOthers)
{
	BrokenProject_T project;
	project.WriteAsset("Data/Добра.frt", "$type: ProblemTest.Chest\n");
	const FString lost = FString::Format("{{ $asset: {}, path: /Project/Data/Нема.frt }}", kUnknownGuid);
	const FString kept = "04d1a2b3c4d5e6f708192a3b4c5d6e7f";
	project.Tree.WriteProjectContent("Data/Ціла.frt", "$type: ProblemTest.Chest\n");
	project.Tree.WriteMeta("Data/Ціла.frt", MetaText(kept));
	project.WriteAsset(
		"Data/Скарби.frt",
		FString::Format(
			"$type: frt.DataTable\n$rowType: ProblemTest.Hoard\n"
			"Defaults:\n  Давнє: 3\nRows:\n"
			"  A:\n    Stats:\n      Icon: {0}\n      Давнє: 3\n"
			"  A.Stats:\n    Icon: {{ $asset: {1}, path: /Project/Data/Ціла.frt }}\n"
			"  B:\n    Stats:\n      Icon: {0}\n"
			"  B.Stats:\n    Icon: {{ $asset: 05d1a2b3c4d5e6f708192a3b4c5d6e7f, path: /Project/Data/Немає теж.frt }}\n",
			lost, kept));
	FixWorld_T world(project.Tree, project.Vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	world.List();
	const FString path = P("Data/Скарби.frt");
	const CRegistryView& view = world.Rig.Registry->Live();
	const std::optional<SRecordId> table = view.FindByPath(path);
	ASSERT_TRUE(table.has_value());
	SAssetData row;
	ASSERT_TRUE(view.GetRecord(view.FindRow(*table, "A").value_or(SRecordId {}), row));

	const SProblemEntry entry = TakeProblem(world.Entries, kRef001, path, "Rows.A.Stats.Icon");
	ASSERT_TRUE(entry.Id.IsValid()) << Describe(world.Entries).CStr();
	EXPECT_EQ(entry.Source, row.Id);
	EXPECT_EQ(entry.Field, "Stats.Icon");
	world.Press(entry, world.FindFix(entry, "Clear"));
	const FString text = project.Tree.Read("Data/Скарби.frt");
	EXPECT_TRUE(text.Contains(kept)) << "that row's icon was never the problem: " << text.CStr();
	if (const ProblemFix_D* const fix = world.Fixes.Find(entry.Problem); fix != nullptr)
	{
		EXPECT_EQ(fix->State, ProblemFixState_E::Fixing) << fix->Text.CStr();
	}

	// Which row an unknown field is in nobody says, of two broken references under one path neither can be named, and an edit
	// of a table names a row.
	for (const auto& [code, field] : {
		std::pair(Type003, "Rows.A.Stats.Давнє"), std::pair(kRef001, "Rows.B.Stats.Icon"),
		std::pair(Type003, "Defaults.Давнє")
	})
	{
		SCOPED_TRACE(field);
		const SProblemEntry unclear = TakeProblem(world.Entries, code, path, field);
		ASSERT_TRUE(unclear.Id.IsValid()) << Describe(world.Entries).CStr();
		for (const SProblemFixIt& fix : GetProblemFixIts(unclear, world.Context()))
		{
			EXPECT_NE(fix.Kind, EProblemFixKind::Apply) << fix.Label.CStr();
		}
	}
}

// Two buttons pressed one right after the other: the second one finds the document as the first one is about to leave it.
TEST(ProblemList, FixesOfOneDocumentAreEachSavedThoughTheyArePressedAtOnce)
{
	// The second one is pressed as soon as the first one is, or once the first one's change stands in the document and is not saved
	// yet: in the very frame, or in one of the next.
	for (const uint32 later : { 0u, 1u, 2u, 3u })
	{
		SCOPED_TRACE(later);
		BrokenProject_T project;
		const FString lost = FString::Format("{{ $asset: {}, path: /Project/Textures/Нема.png }}", kUnknownGuid);
		const FString other = "{ $asset: 05d1a2b3c4d5e6f708192a3b4c5d6e7f, path: /Project/Textures/Немає теж.png }";
		project.WriteAsset(
			"Materials/Двічі.frt",
			FString::Format("{}normal:\n  texture: {}\nroughness: 0.5\n", MaterialText(lost), other));
		FixWorld_T world(project.Tree, project.Vcs);
		ASSERT_TRUE(world.Rig.bOpened);
		world.List();
		const FString path = P("Materials/Двічі.frt");
		const SProblemEntry albedo = TakeProblem(world.Entries, kRef001, path, "albedo.texture");
		const SProblemEntry normal = TakeProblem(world.Entries, kRef001, path, "normal.texture");
		ASSERT_TRUE(albedo.Id.IsValid() && normal.Id.IsValid()) << Describe(world.Entries).CStr();
		world.Begin(albedo, world.FindFix(albedo, "Clear"));
		if (later != 0u)
		{
			ASSERT_TRUE(world.Run([&]
			{
				const CDataDocument* const document = world.Documents.Find(albedo.Id);
				return document != nullptr && document->IsDirty();
			}));
		}
		for (uint32 frame = 1u; frame < later; ++frame)
		{
			world.Frame();
		}
		world.Begin(normal, world.FindFix(normal, "Clear"));
		ASSERT_TRUE(world.Settle());
		const FString text = project.Tree.Read("Materials/Двічі.frt");
		EXPECT_FALSE(text.Contains("$asset")) << text.CStr();
		EXPECT_TRUE(text.Contains("roughness: 0.5")) << text.CStr();
		EXPECT_FALSE(world.Documents.Find(albedo.Id)->IsDirty());
		world.List();
		EXPECT_TRUE(world.Fixes.GetAll().empty()) << world.Fixes.GetAll().front().Text.CStr();
	}
}

// A document may have no unsaved changes and still be about to: an edit waits for the next frame, or until its file is checked
// out. And one may come right after the fix, before that is saved. Neither goes into the file with the fix.
TEST(ProblemList, AnEditThatIsAskedForAroundAFixIsNotSavedWithIt)
{
	for (const bool bBefore : { true, false })
	{
		SCOPED_TRACE(bBefore ? "before the fix" : "after it");
		BrokenProject_T project;
		const FString lost = FString::Format("{{ $asset: {}, path: /Project/Textures/Нема.png }}", kUnknownGuid);
		project.WriteAsset("Materials/Іржавий.frt", MaterialText(lost));
		FixWorld_T world(project.Tree, project.Vcs);
		ASSERT_TRUE(world.Rig.bOpened);
		world.List();
		const SProblemEntry entry = TakeProblem(world.Entries, kRef001, P("Materials/Іржавий.frt"), "albedo.texture");
		ASSERT_TRUE(entry.Id.IsValid()) << Describe(world.Entries).CStr();
		SDiagnostic problem;
		ASSERT_NE(world.Documents.Open(entry.Id, entry.Asset, &problem), nullptr) << problem.Message.CStr();
		const SProblemFixIt clear = world.FindFix(entry, "Clear");
		if (bBefore)
		{
			(void)world.Edit(entry.Id, "roughness", "0.25");
			world.Begin(entry, clear);
		}
		else
		{
			world.Begin(entry, clear);
			(void)world.Edit(entry.Id, "roughness", "0.25");
		}
		ASSERT_TRUE(world.Settle());
		const FString text = project.Tree.Read("Materials/Іржавий.frt");
		EXPECT_FALSE(text.Contains("roughness")) << "nobody asked to save it: " << text.CStr();
		const CDataDocument& document = *world.Documents.Find(entry.Id);
		EXPECT_TRUE(document.IsDirty());
		EXPECT_FALSE(document.GetTree().GetRoot().Find("albedo.texture.$asset").IsValid()) << "the fix is in it";
		const ProblemFix_D* const fix = world.Fixes.Find(entry.Problem);
		ASSERT_NE(fix, nullptr);
		EXPECT_EQ(fix->State, ProblemFixState_E::Unsaved);
		EXPECT_TRUE(fix->Text.Contains("saved")) << fix->Text.CStr();
	}
}

// The list may be a second old, and the document may have changes that no list sees. A button that was made for the old value
// takes nothing else away.
TEST(ProblemList, AFixOfAFieldThatHasAnotherValueByNowIsRefused)
{
	for (const bool bApplied : { true, false })
	{
		SCOPED_TRACE(bApplied ? "in the document" : "asked for");
		BrokenProject_T project;
		CProblemTree& tree = project.Tree;
		const FString lost = FString::Format("{{ $asset: {}, path: /Project/Textures/Іржа.png }}", kUnknownGuid);
		project.WriteAsset("Materials/Іржавий.frt", MaterialText(lost));
		project.WriteAsset("Materials/Шляхом.frt", MaterialText("/Project/Textures/Іржа.png"));
		project.WriteAsset("Data/Скриня.frt", "$type: ProblemTest.Chest\nСтаре: 3\n");
		FixWorld_T world(tree, project.Vcs);
		ASSERT_TRUE(world.Rig.bOpened);
		world.List();
		const FString good = FString::Format("{{ $asset: {}, path: /Project/Textures/Камінь.png }}", GuidA);
		for (const FStringView path : { FStringView("Materials/Іржавий.frt"), FStringView("Materials/Шляхом.frt") })
		{
			for (const FStringView label : { FStringView("Clear"), FStringView("Use Іржа.png") })
			{
				SCOPED_TRACE(FString::Format("{} {}", path, label).CStr());
				const SProblemEntry entry = TakeProblem(world.Entries, kRef001, P(path), "albedo.texture");
				ASSERT_TRUE(entry.Id.IsValid()) << Describe(world.Entries).CStr();
				const SProblemFixIt fix = world.FindFix(entry, label);
				ASSERT_EQ(fix.Label, label) << DescribeFixes(GetProblemFixIts(entry, world.Context())).CStr();
				SDiagnostic problem;
				ASSERT_NE(world.Documents.Open(entry.Id, entry.Asset, &problem), nullptr) << problem.Message.CStr();
				(void)world.Edit(entry.Id, "albedo.texture", good);
				if (bApplied)
				{
					ASSERT_TRUE(world.Settle());
				}
				world.Press(entry, fix);
				const FString value(
					world.Documents.Find(entry.Id)->GetTree().GetRoot().Find("albedo.texture.$asset").GetText());
				EXPECT_EQ(value, GuidA) << "somebody chose it";
				const ProblemFix_D* const left = world.Fixes.Find(entry.Problem);
				ASSERT_NE(left, nullptr);
				EXPECT_EQ(left->State, ProblemFixState_E::Refused);
				EXPECT_TRUE(left->Text.Contains("another value")) << left->Text.CStr();
			}
		}
	}
}

// A path may name a part of a file that is not there (any more). The reference by the id still says which, or nobody could ever
// confirm what the part is called now.
TEST(ProblemList, APathThatGetsItsIdKeepsTheNameOfThePartThatIsNotThere)
{
	BrokenProject_T project;
	project.Tree.WriteProjectContent(
		"Models/Корабель.gltf",
		"{\"asset\":{\"version\":\"2.0\"},\"images\":[{\"uri\":\"hull.png\",\"name\":\"hull\"}],"
		"\"textures\":[{\"source\":0}],"
		"\"materials\":[{\"pbrMetallicRoughness\":{\"baseColorTexture\":{\"index\":0}}}]}");
	project.Tree.WriteMeta("Models/Корабель.gltf", MetaText("33d1a2b3c4d5e6f708192a3b4c5d6e7f"));
	project.WriteAsset("Materials/Щогла.frt", MaterialText("\"/project/MODELS/корабель.gltf#image:mast\""));
	// A '#' may be of the name of a file, which then names no part.
	project.Tree.WritePng("Textures/Дошка #2.png", 5u);
	project.Tree.WriteMeta("Textures/Дошка #2.png", MetaText("08d1a2b3c4d5e6f708192a3b4c5d6e7f"));
	project.WriteAsset("Materials/Дошка.frt", MaterialText("\"/project/TEXTURES/дошка #2.png\""));
	FixWorld_T world(project.Tree, project.Vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	world.List();


	struct Case_D
	{
		FString Asset;
		FString Field;
		FStringView Written;
		uint32 Left;   // the problem that it has then; 0: none
	};


	for (const Case_D& wanted : {
		Case_D { "Materials/Щогла.frt", "albedo.texture", "sub: \"image:mast\"", kRef005 },
		Case_D { "Materials/Дошка.frt", "albedo.texture", "08d1a2b3c4d5e6f708192a3b4c5d6e7f", 0u }
	})
	{
		SCOPED_TRACE(wanted.Asset.CStr());
		const SProblemEntry entry = TakeProblem(world.Entries, Ref006, P(wanted.Asset), wanted.Field);
		ASSERT_TRUE(entry.Id.IsValid()) << Describe(world.Entries).CStr();
		const SProblemFixIt fix = world.FindFix(entry, "Write its id and path");
		ASSERT_EQ(fix.Label, "Write its id and path");
		world.Press(entry, fix);
		const FString text = project.Tree.Read(wanted.Asset);
		EXPECT_TRUE(text.Contains("$asset: ")) << text.CStr();
		EXPECT_TRUE(text.Contains(wanted.Written)) << text.CStr();
		EXPECT_EQ(text.Contains("sub:"), wanted.Left == kRef005) << text.CStr();
		world.List();
		EXPECT_EQ(Find(world.Entries, Ref006, P(wanted.Asset)), nullptr) << Describe(world.Entries).CStr();
		EXPECT_EQ(Find(world.Entries, kRef005, P(wanted.Asset)) != nullptr, wanted.Left == kRef005)
			<< Describe(world.Entries).CStr();
	}
	const SProblemEntry mast = TakeProblem(world.Entries, kRef005, P("Materials/Щогла.frt"), "albedo.texture");
	EXPECT_EQ(world.FindFix(mast, "Confirm rename...").Label, "Confirm rename...");
}

// A program may hold the file. What the fix did to the open document goes again then: it is as it was, and the button works once
// the file is free.
TEST(ProblemList, AFixWhoseSaveIsRefusedLeavesNothingBehindAndCanBePressedAgain)
{
	BrokenProject_T project;
	CProblemTree& tree = project.Tree;
	project.WriteAsset(
		"Materials/Іржавий.frt",
		MaterialText(FString::Format("{{ $asset: {}, path: /Project/Textures/Іржа.png }}", kUnknownGuid)));
	FixWorld_T world(tree, project.Vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	world.List();
	const SProblemEntry entry = TakeProblem(world.Entries, kRef001, P("Materials/Іржавий.frt"), "albedo.texture");
	ASSERT_TRUE(entry.Id.IsValid()) << Describe(world.Entries).CStr();
	const SProblemFixIt use = world.FindFix(entry, "Use Іржа.png");
	const FString before = tree.Read("Materials/Іржавий.frt");
	const FString last = world.Commands->DescribeUndo();
	{
		const std::ifstream held(tree.Abs("Materials/Іржавий.frt"), std::ios::binary);
		ASSERT_TRUE(held.is_open());
		world.Press(entry, use);
	}
	const ProblemFix_D* const refused = world.Fixes.Find(entry.Problem);
	ASSERT_NE(refused, nullptr);
	EXPECT_EQ(refused->State, ProblemFixState_E::Refused);
	EXPECT_FALSE(refused->Text.IsEmpty());
	EXPECT_EQ(tree.Read("Materials/Іржавий.frt"), before);
	ASSERT_NE(world.Documents.Find(entry.Id), nullptr);
	EXPECT_FALSE(world.Documents.Find(entry.Id)->IsDirty())
		<< "a change that nobody sees, and the next save would write it";
	EXPECT_EQ(world.Commands->DescribeUndo(), last);

	world.Press(entry, use);
	EXPECT_TRUE(tree.Read("Materials/Іржавий.frt").Contains(GuidB)) << tree.Read("Materials/Іржавий.frt").CStr();
	world.List();
	EXPECT_EQ(world.Fixes.Find(entry.Problem), nullptr) << world.Fixes.GetAll().front().Text.CStr();
}

// A person who edits the document in that very moment keeps both changes, and the line says what the document waits for. What it
// has already it does not need again.
TEST(ProblemList, AFixWhoseSaveIsRefusedStaysInADocumentThatIsBeingEdited)
{
	BrokenProject_T project;
	CProblemTree& tree = project.Tree;
	project.WriteAsset(
		"Materials/Іржавий.frt",
		MaterialText(FString::Format("{{ $asset: {}, path: /Project/Textures/Іржа.png }}", kUnknownGuid)));
	project.WriteAsset("Data/Скриня.frt", "$type: ProblemTest.Chest\nСтаре: 3\n");
	FixWorld_T world(tree, project.Vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	world.List();


	struct Case_D
	{
		uint32 Code;
		FString Asset;
		FString Field;
		FStringView Label;
		FStringView Edited;   // the field that the person edits
	};


	for (const Case_D& wanted : {
		Case_D { kRef001, "Materials/Іржавий.frt", "albedo.texture", "Use Іржа.png", "roughness" },
		Case_D { Type003, "Data/Скриня.frt", "Старе", "Drop the field", "Size" }
	})
	{
		SCOPED_TRACE(wanted.Asset.CStr());
		const SProblemEntry entry = TakeProblem(world.Entries, wanted.Code, P(wanted.Asset), wanted.Field);
		ASSERT_TRUE(entry.Id.IsValid()) << Describe(world.Entries).CStr();
		const SProblemFixIt fix = world.FindFix(entry, wanted.Label);
		ASSERT_EQ(fix.Label, wanted.Label);
		const FString before = tree.Read(wanted.Asset);
		const FString leaf(wanted.Asset.View().SplitLast('/').Right);
		{
			const std::ifstream held(tree.Abs(wanted.Asset), std::ios::binary);
			ASSERT_TRUE(held.is_open());
			world.Begin(entry, fix);
			ASSERT_TRUE(world.Run([&]
			{
				const ProblemFix_D* const begun = world.Fixes.Find(entry.Problem);
				return begun == nullptr || begun->SaveTicket != 0u || begun->State != ProblemFixState_E::Fixing;
			}));
			(void)world.Edit(entry.Id, wanted.Edited, "0");
			ASSERT_TRUE(world.Settle());
		}
		EXPECT_EQ(tree.Read(wanted.Asset), before);
		for (const bool bAgain : { false, true })
		{
			SCOPED_TRACE(bAgain ? "pressed again" : "the save was refused");
			if (bAgain)
			{
				world.Press(entry, fix);
			}
			const ProblemFix_D* const left = world.Fixes.Find(entry.Problem);
			ASSERT_NE(left, nullptr);
			EXPECT_EQ(left->State, ProblemFixState_E::Unsaved) << left->Text.CStr();
			EXPECT_TRUE(left->Text.Contains(leaf)) << left->Text.CStr();
			EXPECT_TRUE(left->Text.Contains("saved")) << left->Text.CStr();
			EXPECT_TRUE(world.Documents.Find(entry.Id)->IsDirty());
			EXPECT_EQ(tree.Read(wanted.Asset), before);
		}
		SAssetCommand save;
		save.Kind = AssetCommandKind_E::Save;
		save.Items.push_back({ entry.Id });
		ASSERT_EQ(world.Commands->WaitFor(world.Commands->Submit(std::move(save))).State, AssetCommandState_E::Applied);
		world.List();
		EXPECT_EQ(world.Fixes.Find(entry.Problem), nullptr) << "the problem went with the save";
		EXPECT_EQ(Find(world.Entries, wanted.Code, P(wanted.Asset)), nullptr) << Describe(world.Entries).CStr();
	}
}

// Two files with one id are one document to the editor: a fix of the one never goes into the other, which is open.
TEST(ProblemList, AFixOfAFileIsRefusedWhileAnotherOneWithItsIdIsOpen)
{
	BrokenProject_T project;
	CProblemTree& tree = project.Tree;
	tree.WriteProjectRules("FormatVersion: 1\nSafety:\n  AutoRepairMetas: false\n  AutoResolveDuplicates: false\n");
	const FString lost = FString::Format("{{ $asset: {}, path: /Project/Textures/Нема.png }}", kUnknownGuid);
	const FString other = "{ $asset: 05d1a2b3c4d5e6f708192a3b4c5d6e7f, path: /Project/Textures/Немає теж.png }";
	for (const auto& [path, reference] : { std::pair("Materials/А.frt", lost), std::pair("Materials/Б.frt", other) })
	{
		tree.WriteProjectContent(path, MaterialText(reference));
		tree.WriteMeta(path, MetaText("0ad1a2b3c4d5e6f708192a3b4c5d6e7f"));
	}
	FixWorld_T world(tree, project.Vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	world.List();
	const auto isOfB = [] (const SProblemEntry& Entry)
	{
		return Entry.Problem.Code == kRef001 && Entry.Asset == P("Materials/Б.frt");
	};
	const auto found = std::find_if(world.Entries.begin(), world.Entries.end(), isOfB);
	ASSERT_NE(found, world.Entries.end()) << Describe(world.Entries).CStr();
	const SProblemEntry entry = *found;
	const SProblemFixIt clear = world.FindFix(entry, "Clear");
	ASSERT_EQ(clear.Label, "Clear") << DescribeFixes(GetProblemFixIts(entry, world.Context())).CStr();
	SDiagnostic problem;
	ASSERT_NE(world.Documents.Open(entry.Id, P("Materials/А.frt"), &problem), nullptr) << problem.Message.CStr();
	world.Press(entry, clear);
	EXPECT_EQ(tree.Read("Materials/А.frt"), MaterialText(lost)) << "it has a problem of its own, and nobody pressed it";
	EXPECT_EQ(tree.Read("Materials/Б.frt"), MaterialText(other));
	EXPECT_FALSE(world.Documents.Find(entry.Id)->IsDirty());
	const ProblemFix_D* const refused = world.Fixes.Find(entry.Problem);
	ASSERT_NE(refused, nullptr);
	EXPECT_EQ(refused->State, ProblemFixState_E::Refused);
	EXPECT_TRUE(refused->Text.Contains("А.frt")) << refused->Text.CStr();
}

// The list may be a second old, and the files other ones by now: what was missing is back, or what was offered in its place is gone.
TEST(ProblemList, AFixIsRefusedWhenWhatWasGoneIsBackOrWhatWasOfferedIsGone)
{
	for (const bool bBack : { true, false })
	{
		SCOPED_TRACE(bBack ? "it is back" : "what was offered is gone");
		BrokenProject_T project;
		CProblemTree& tree = project.Tree;
		const FString text =
			MaterialText(FString::Format("{{ $asset: {}, path: /Project/Textures/Іржа.png }}", kUnknownGuid));
		project.WriteAsset("Materials/Іржавий.frt", text);
		FixWorld_T world(tree, project.Vcs);
		ASSERT_TRUE(world.Rig.bOpened);
		world.List();
		const SProblemEntry entry = TakeProblem(world.Entries, kRef001, P("Materials/Іржавий.frt"), "albedo.texture");
		ASSERT_TRUE(entry.Id.IsValid()) << Describe(world.Entries).CStr();
		const SProblemFixIt fix = world.FindFix(entry, bBack ? "Clear" : "Use Іржа.png");
		ASSERT_FALSE(fix.Label.IsEmpty());
		if (bBack)
		{
			tree.WritePng("Textures/Іржа.png", 9u);
			tree.WriteMeta("Textures/Іржа.png", MetaText(kUnknownGuid));
		}
		else
		{
			tree.Remove("Textures/Нове/Іржа.png");
			tree.Remove("Textures/Нове/Іржа.png.meta");
		}
		world.Rig.Scan();
		world.Press(entry, fix);
		EXPECT_EQ(tree.Read("Materials/Іржавий.frt"), text) << tree.Read("Materials/Іржавий.frt").CStr();
		const ProblemFix_D* const refused = world.Fixes.Find(entry.Problem);
		ASSERT_NE(refused, nullptr);
		EXPECT_EQ(refused->State, ProblemFixState_E::Refused);
		EXPECT_TRUE(refused->Text.Contains(bBack ? "no longer" : "is gone")) << refused->Text.CStr();
	}
}

// The code may be built with the field while the list is still of before: its value is somebody's then.
TEST(ProblemList, AFieldThatTheCodeKnowsByNowIsNotDropped)
{
	BrokenProject_T project;
	const FString text = "$type: ProblemTest.Chest\nPrice: 3\n";
	project.WriteAsset("Data/Скриня.frt", text);
	FixWorld_T world(project.Tree, project.Vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	world.List();
	const SProblemEntry entry = TakeProblem(world.Entries, Type003, P("Data/Скриня.frt"), "Price");
	ASSERT_TRUE(entry.Id.IsValid()) << Describe(world.Entries).CStr();
	const SProblemFixIt drop = world.FindFix(entry, "Drop the field");
	ASSERT_EQ(drop.Label, "Drop the field");
	project.Types.Release();
	reflect::STypeDesc later = *test::TypeDescOf<problemtest::Item_D>();   // it has a Price
	later.Name = "ProblemTest.Chest";
	const test::CScopedTestTypes types { &later };
	ASSERT_TRUE(types.IsRegistered());
	world.Press(entry, drop);
	EXPECT_EQ(project.Tree.Read("Data/Скриня.frt"), text);
	const ProblemFix_D* const refused = world.Fixes.Find(entry.Problem);
	ASSERT_NE(refused, nullptr);
	EXPECT_EQ(refused->State, ProblemFixState_E::Refused);
	EXPECT_TRUE(refused->Text.Contains("'Price'")) << refused->Text.CStr();
}

// What the version control system does not take is written all the same, and has to be added by hand: whoever pressed the button
// hears it. The debug window counts what was repaired, whoever asked for it.
TEST(ProblemList, ARepairSaysWhichFileVersionControlDidNotTakeAndIsCounted)
{
	BrokenProject_T project;
	project.Tree.WritePng("Textures/Без.png", 6u);
	project.Tree.WritePng("Textures/Без теж.png", 7u);
	FixWorld_T world(project.Tree, project.Vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	for (const bool bWritten : { true, false })
	{
		SCOPED_TRACE(bWritten ? "written, not added" : "refused");
		const FString path = P(bWritten ? "Textures/Без.png" : "Textures/Без теж.png");
		ASSERT_TRUE(world.Run([&]
		{
			world.List();
			return Find(world.Entries, Meta001, path) != nullptr;
		})) << Describe(world.Entries).CStr();
		const SProblemEntry entry = *Find(world.Entries, Meta001, path);
		const SProblemFixIt create = world.FindFix(entry, "Create its meta");
		ASSERT_EQ(create.Label, "Create its meta");
		const FStringView call = bWritten ? "Add" : "CheckOut";
		const SAssetRegistryCounters before = world.Rig.Registry->GetCounters();
		project.Vcs.Inner.Refuse(call, EVcsError::Offline, "сервера нема");
		const AssetCommandOutcome_D outcome = world.Commands->WaitFor(world.Commands->Submit(create.Command));
		project.Vcs.Inner.Refuse(call, EVcsError::None);
		EXPECT_EQ(outcome.State, bWritten ? AssetCommandState_E::Applied : AssetCommandState_E::Refused)
			<< outcome.Text.CStr();
		const SAssetRegistryCounters after = world.Rig.Registry->GetCounters();
		EXPECT_EQ(after.RepairsApplied - before.RepairsApplied, bWritten ? 1u : 0u);
		EXPECT_EQ(after.RepairsRefused - before.RepairsRefused, bWritten ? 0u : 1u);
		if (bWritten)
		{
			ASSERT_EQ(outcome.Problems.size(), 1u);
			EXPECT_EQ(outcome.Problems[0].Code, Vcs003);
			EXPECT_EQ(outcome.Problems[0].Severity, ESeverity::Warning);
			EXPECT_TRUE(outcome.Problems[0].Message.Contains("сервера нема")) << outcome.Problems[0].Message.CStr();
		}
	}
}

// What a row does not say itself it has from its table's defaults: such a field is changed in the row.
TEST(ProblemList, AFieldThatARowHasFromTheDefaultsIsClearedInTheRow)
{
	BrokenProject_T project;
	project.WriteAsset("Data/Добра.frt", "$type: ProblemTest.Chest\n");
	const FString lost = "06d1a2b3c4d5e6f708192a3b4c5d6e7f";
	project.WriteAsset(
		"Data/Скарби.frt",
		FString::Format(
			"$type: frt.DataTable\n$rowType: ProblemTest.Hoard\n"
			"Defaults:\n  Icon: {{ $asset: {}, path: /Project/Data/Нема.frt }}\nRows:\n  A:\n    Stats: {{}}\n",
			lost));
	FixWorld_T world(project.Tree, project.Vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	world.List();
	const FString path = P("Data/Скарби.frt");
	const SProblemEntry entry = TakeProblem(world.Entries, kRef001, path, "Rows.A.Icon");
	ASSERT_TRUE(entry.Id.IsValid()) << Describe(world.Entries).CStr();
	world.Press(entry, world.FindFix(entry, "Clear"));
	if (const ProblemFix_D* const fix = world.Fixes.Find(entry.Problem); fix != nullptr)
	{
		EXPECT_EQ(fix->State, ProblemFixState_E::Fixing) << fix->Text.CStr();
	}
	world.List();
	EXPECT_FALSE(TakeProblem(world.Entries, kRef001, path, "Rows.A.Icon").Id.IsValid());
	EXPECT_TRUE(project.Tree.Read("Data/Скарби.frt").Contains(lost)) << "the defaults are other rows' too";
}

// A label that is there still was not renamed: what is missing is the image file that it stands for.
TEST(ProblemList, ARenameIsOfferedOnlyWhereTheNameIsGone)
{
	BrokenProject_T project;
	project.Tree.WriteProjectContent(
		"Models/Корабель.gltf",
		"{\"asset\":{\"version\":\"2.0\"},\"images\":[{\"uri\":\"hull.png\",\"name\":\"hull\"}],"
		"\"textures\":[{\"source\":0}],"
		"\"materials\":[{\"pbrMetallicRoughness\":{\"baseColorTexture\":{\"index\":0}}}]}");
	project.Tree.WriteMeta("Models/Корабель.gltf", MetaText("33d1a2b3c4d5e6f708192a3b4c5d6e7f"));
	project.WriteAsset(
		"Materials/Корпус.frt",
		MaterialText(
			"{ $asset: 33d1a2b3c4d5e6f708192a3b4c5d6e7f, sub: \"image:hull\", path: /Project/Models/Корабель.gltf }"));
	project.WriteAsset(
		"Materials/Щогла.frt",
		MaterialText(
			"{ $asset: 33d1a2b3c4d5e6f708192a3b4c5d6e7f, sub: \"image:mast\", path: /Project/Models/Корабель.gltf }"));
	FixWorld_T world(project.Tree, project.Vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	world.List();
	const SProblemEntry hull = TakeProblem(world.Entries, kRef005, P("Materials/Корпус.frt"), "albedo.texture");
	const SProblemEntry mast = TakeProblem(world.Entries, kRef005, P("Materials/Щогла.frt"), "albedo.texture");
	ASSERT_TRUE(hull.Id.IsValid() && mast.Id.IsValid()) << Describe(world.Entries).CStr();
	ASSERT_TRUE(hull.Problem.Message.Contains("is missing")) << hull.Problem.Message.CStr();
	EXPECT_EQ(world.FindFix(hull, "Confirm rename...").Label, "");
	EXPECT_EQ(world.FindFix(mast, "Confirm rename...").Label, "Confirm rename...");
}

// The names of devices are taken up to the first dot, whatever stands behind it.
TEST(ProblemList, TheNameThatIsOfferedInPlaceOfADevicesIsNoDevicesEither)
{
	CProblemTree tree("Пристрої");
	tree.WritePng("Textures/а.png");
	ASSERT_TRUE(test::discovery::WriteVerbatimFile(tree.Abs("Textures/aux.tar.png")));
	ASSERT_TRUE(test::discovery::WriteVerbatimFile(tree.Abs("Textures/con.png")));
	StagingProvider_T vcs;
	FixWorld_T world(tree, vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	world.List();
	for (const auto& [path, name] :
		{ std::pair("Textures/aux.tar.png", "aux_.tar.png"), std::pair("Textures/con.png", "con_.png") })
	{
		SCOPED_TRACE(path);
		const SProblemEntry entry = TakeProblem(world.Entries, Path002, P(path), "");
		ASSERT_FALSE(entry.Asset.IsEmpty()) << Describe(world.Entries).CStr();
		const SProblemFixIt rename = world.FindFix(entry, FString::Format("Rename to {}", name));
		ASSERT_EQ(rename.Command.Items.size(), 1u) << DescribeFixes(GetProblemFixIts(entry, world.Context())).CStr();
		EXPECT_EQ(rename.Command.Items[0].To, P(FString::Format("Textures/{}", name)));
		EXPECT_EQ(GetNonPortableNameReason(name), "");
	}
}

// A row that was deleted, and that no other one took the place of, has no pin and no new name.
TEST(ProblemList, AReferenceToARowThatIsGoneForGoodCanBeCleared)
{
	BrokenProject_T project;
	const FString table = "07d1a2b3c4d5e6f708192a3b4c5d6e7f";
	project.Tree.WriteProjectContent(
		"Data/Скриньки.frt", "$type: frt.DataTable\n$rowType: ProblemTest.Loot\nRows:\n  Лук: { Gold: 9 }\n");
	project.Tree.WriteMeta("Data/Скриньки.frt", MetaText(table));
	project.WriteAsset(
		"Data/Скриня.frt",
		FString::Format(
			"$type: ProblemTest.Chest\nLoot: {{ $asset: {}, row: Меч, path: /Project/Data/Скриньки.frt }}\nSize: 3\n",
			table));
	FixWorld_T world(project.Tree, project.Vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	world.List();
	const SProblemEntry entry = TakeProblem(world.Entries, Ref002, P("Data/Скриня.frt"), "Loot");
	ASSERT_TRUE(entry.Id.IsValid()) << Describe(world.Entries).CStr();
	const SProblemFixIt clear = world.FindFix(entry, "Clear");
	ASSERT_EQ(clear.Label, "Clear") << DescribeFixes(GetProblemFixIts(entry, world.Context())).CStr();
	world.Press(entry, clear);
	const FString text = project.Tree.Read("Data/Скриня.frt");
	EXPECT_FALSE(text.Contains("Меч")) << text.CStr();
	EXPECT_TRUE(text.Contains("Size: 3")) << text.CStr();
}

// What the pickers would not let a person choose is not offered either.
TEST(ProblemList, OnlyWhatTheFieldTakesIsOfferedInPlaceOfWhatIsGone)
{
	BrokenProject_T project;
	project.WriteAsset("Items/Нове/Меч.frt", "$type: ProblemTest.Axe\nHeft: 7\n");   // by its name a sword
	project.WriteAsset(
		"Data/Пояс.frt",
		FString::Format(
			"$type: ProblemTest.Belt\nAny: {{ $asset: {}, path: /Project/Items/Меч.frt }}\n"
			"Blade: {{ $asset: 05d1a2b3c4d5e6f708192a3b4c5d6e7f, path: /Project/Items/Меч.frt }}\n",
			kUnknownGuid));
	FixWorld_T world(project.Tree, project.Vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	world.List();
	const FString path = P("Data/Пояс.frt");
	const SProblemEntry any = TakeProblem(world.Entries, kRef001, path, "Any");
	const SProblemEntry blade = TakeProblem(world.Entries, kRef001, path, "Blade");
	ASSERT_TRUE(any.Id.IsValid() && blade.Id.IsValid()) << Describe(world.Entries).CStr();
	EXPECT_EQ(world.FindFix(any, "Use Меч.frt").Label, "Use Меч.frt");
	EXPECT_EQ(world.FindFix(blade, "Use Меч.frt").Label, "")
		<< DescribeFixes(GetProblemFixIts(blade, world.Context())).CStr();
	EXPECT_EQ(world.FindFix(blade, "Clear").Label, "Clear");
}

// Only a list that was made after the command ended says what it did.
TEST(ProblemList, AFixIsAtWorkUntilAListMadeAfterItsCommandAndSaysSoWhenItDidNothing)
{
	BrokenProject_T project;
	const FString lost = FString::Format("{{ $asset: {}, path: /Project/Textures/Іржа.png }}", kUnknownGuid);
	project.WriteAsset("Materials/Іржавий.frt", MaterialText(lost));
	FixWorld_T world(project.Tree, project.Vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	world.List();
	const SProblemEntry* const found = Find(world.Entries, kRef001, P("Materials/Іржавий.frt"));
	ASSERT_NE(found, nullptr) << Describe(world.Entries).CStr();
	const SProblemEntry entry = *found;
	const SProblemEntry* const pressed = &entry;
	world.Fixes.Start(
		world.FindFix(entry, "Clear"), { &pressed, 1u }, *world.Commands, &world.Documents, world.Rig.Registry->Live());
	ASSERT_NE(world.Fixes.Find(entry.Problem), nullptr);
	EXPECT_EQ(world.Fixes.Find(entry.Problem)->State, ProblemFixState_E::Fixing);
	EXPECT_FALSE(world.Fixes.IsAwaitingList()) << "its command did not even begin";
	SDiagnostic other = entry.Problem;
	other.Message += "!";
	EXPECT_EQ(world.Fixes.Find(other), nullptr) << "two rows that one table lost differ in the text alone";
	world.Fixes.TakeList({}, GetLifecycleNowMs());
	ASSERT_NE(world.Fixes.Find(entry.Problem), nullptr)
		<< "a list without it, while the command waits, is not its doing";

	ASSERT_TRUE(world.Run([&] { return world.Fixes.IsAwaitingList(); }));
	const uint64 done = world.Fixes.Find(entry.Problem)->DoneMs;
	world.Fixes.TakeList({}, done - 1u);
	ASSERT_NE(world.Fixes.Find(entry.Problem), nullptr) << "that list was made before";
	const std::vector<SProblemEntry> still { entry };
	world.Fixes.TakeList(still, done + 1u);
	EXPECT_EQ(world.Fixes.Find(entry.Problem)->State, ProblemFixState_E::Fixing);
	world.Fixes.TakeList(still, done + kFixOutcomeTimeoutMs);
	EXPECT_EQ(world.Fixes.Find(entry.Problem)->State, ProblemFixState_E::NoChange);
	EXPECT_FALSE(world.Fixes.Find(entry.Problem)->Text.IsEmpty());
	EXPECT_FALSE(world.Fixes.IsAwaitingList());
	world.Fixes.TakeList({}, done + kFixOutcomeTimeoutMs + 1u);
	EXPECT_EQ(world.Fixes.Find(entry.Problem), nullptr) << "it went after all";
}

// While files come in there is a commit in every frame, and after each one the build service judges every failed build anew.
TEST(ProblemList, WhatFailsToBuildIsAskedForAFewTimesASecondAndOnlyWhileItShows)
{
	uint32 asked = 0u;
	const auto ask = [&]   // with a commit since the last question: always another list
	{
		++asked;
		return std::make_shared<const std::vector<SDiagnostic>>(1u);
	};
	BuildProblems_T problems;
	uint64 nowMs = 1000000u;
	const auto draw = [&] (uint32 Frames, bool bNeeded)
	{
		asked = 0u;
		uint32 changes = 0u;
		for (uint32 i = 0u; i < Frames; ++i, nowMs += 10u)
		{
			changes += problems.Update(bNeeded, nowMs, ask) ? 1u : 0u;
		}
		return changes;
	};
	EXPECT_EQ(draw(100u, false), 0u);
	EXPECT_EQ(asked, 0u) << "nobody looks";
	EXPECT_EQ(problems.Get(), nullptr);
	EXPECT_EQ(draw(1u, true), 1u) << "who looks is answered at once";
	EXPECT_NE(problems.Get(), nullptr);
	EXPECT_EQ(draw(100u, true), 4u) << "in a second";
	EXPECT_EQ(asked, 4u);
	const BuildProblems_T::List_T last = problems.Get();
	const uint64 lastMs = problems.GetAskedMs();
	EXPECT_EQ(draw(100u, false), 0u);
	EXPECT_EQ(asked, 0u);
	EXPECT_EQ(problems.Get(), last) << "it is only older";
	EXPECT_EQ(problems.GetAskedMs(), lastMs);

	EXPECT_FALSE(problems.Update(true, nowMs, [&] { return last; })) << "the same list";
	EXPECT_EQ(problems.GetAskedMs(), nowMs) << "but it is known to be of now";
	nowMs -= 500000u;
	EXPECT_EQ(draw(1u, true), 1u) << "somebody set the clock back";
}

// Lines that are up to a quarter of a second old say nothing about a command that ended since.
TEST(ProblemList, AFixOfABuildIsAtWorkUntilTheLinesWereAskedForAfterItsCommand)
{
	BrokenProject_T project;
	const FString lost = FString::Format("{{ $asset: {}, path: /Project/Textures/Іржа.png }}", kUnknownGuid);
	project.WriteAsset("Materials/Іржавий.frt", MaterialText(lost));
	FixWorld_T world(project.Tree, project.Vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	world.List();
	const SProblemEntry* const found = Find(world.Entries, kRef001, P("Materials/Іржавий.frt"));
	ASSERT_NE(found, nullptr) << Describe(world.Entries).CStr();
	const SProblemFixIt fix = world.FindFix(*found, "Clear");
	SProblemEntry entry = *found;
	entry.Origin = ProblemOrigin_E::Build;   // a builder says it, not validate
	const SProblemEntry* const pressed = &entry;
	world.LinesMs = GetLifecycleNowMs() - 1u;
	world.Fixes.Start(fix, { &pressed, 1u }, *world.Commands, &world.Documents, world.Rig.Registry->Live());
	EXPECT_FALSE(world.Fixes.IsAwaitingLines()) << "its command did not even begin";
	ASSERT_TRUE(world.Run([&] { return world.Fixes.IsAwaitingLines(); }));
	EXPECT_FALSE(world.Fixes.IsAwaitingList()) << "validate does not list it";
	world.Frame();
	ASSERT_NE(world.Fixes.Find(entry.Problem), nullptr) << "the lines without it are older than its command";
	EXPECT_EQ(world.Fixes.Find(entry.Problem)->State, ProblemFixState_E::Fixing);
	world.LinesMs = world.Fixes.Find(entry.Problem)->DoneMs;
	world.Frame();
	EXPECT_EQ(world.Fixes.Find(entry.Problem), nullptr);
	EXPECT_FALSE(world.Fixes.IsAwaitingLines());
}

// The status of thousands of files takes version control its time, so in the editor one asks for everybody: neither a list,
// nor what its lines offer, nor a fix that was made asks again. (A save that is refused does, for its one file: who has it.)
TEST(ProblemList, BesideTheStatusTableNobodyAsksForTheStatusOfTheFiles)
{
	BrokenProject_T project;
	const FString lost = FString::Format("{{ $asset: {}, path: /Project/Textures/Іржа.png }}", kUnknownGuid);
	project.WriteAsset("Materials/Іржавий.frt", MaterialText(lost));
	const FString half = P("Textures/Камінь.png");
	project.Vcs.Inner.SetStatus(project.Tree.Vcs("Textures/Камінь.png"), SVcsStatus { EVcsState::Clean, {} });
	FixWorld_T world(project.Tree, project.Vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	world.Status = std::make_unique<VcsStatusTable_T>(*world.Rig.Registry, world.Rig.Pool, 0u);
	const auto countQuestions = [&]
	{
		const std::vector<CRecordingVcsProvider::SCall> calls = project.Vcs.Inner.GetCalls();
		return std::count_if(
			calls.begin(), calls.end(),
			[] (const CRecordingVcsProvider::SCall& Call) { return Call.Name == "StatusOf"; });
	};
	world.List();
	EXPECT_EQ(Find(world.Entries, Vcs003, half), nullptr) << "nothing is known yet";
	EXPECT_EQ(countQuestions(), 0);
	ASSERT_TRUE(world.AskForStatus());
	EXPECT_EQ(countQuestions(), 1);

	world.List();
	const SProblemEntry* const untracked = Find(world.Entries, Vcs003, half);
	ASSERT_NE(untracked, nullptr) << Describe(world.Entries).CStr();
	EXPECT_EQ(GetProblemFixIts(*untracked, world.Context()).front().Command.Kind, AssetCommandKind_E::CheckOut);
	for (const SProblemEntry& entry : world.Entries)
	{
		(void)GetProblemFixIts(entry, world.Context());
	}
	const SProblemEntry* const broken = Find(world.Entries, kRef001, P("Materials/Іржавий.frt"));
	ASSERT_NE(broken, nullptr) << Describe(world.Entries).CStr();
	world.Press(SProblemEntry(*broken), world.FindFix(*broken, "Clear"));
	world.List();
	EXPECT_EQ(Find(world.Entries, kRef001, P("Materials/Іржавий.frt")), nullptr) << Describe(world.Entries).CStr();
	EXPECT_NE(Find(world.Entries, Vcs003, half), nullptr);
	EXPECT_EQ(countQuestions(), 1);
}

// A commit made in a terminal changes no file: the status table alone says that the list is old. Without it a half that was
// added by hand would stay in the list until something else changed.
TEST(ProblemList, AnAnswerOfTheStatusTableAloneMakesTheListOld)
{
	BrokenProject_T project;
	const FString half = P("Textures/Камінь.png");
	project.Vcs.Inner.SetStatus(project.Tree.Vcs("Textures/Камінь.png"), SVcsStatus { EVcsState::Clean, {} });
	FixWorld_T world(project.Tree, project.Vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	world.Status = std::make_unique<VcsStatusTable_T>(*world.Rig.Registry, world.Rig.Pool, 0u);
	world.List();
	const ProblemListInputs_D before = world.GetInputs();
	EXPECT_EQ(world.GetInputs(), before);
	ASSERT_TRUE(world.AskForStatus());
	ProblemListInputs_D shown = world.GetInputs();
	EXPECT_NE(shown, before) << "the first answer";
	world.List();
	EXPECT_NE(Find(world.Entries, Vcs003, half), nullptr) << Describe(world.Entries).CStr();

	project.Vcs.Inner.SetStatus(project.Tree.Vcs("Textures/Камінь.png.meta"), SVcsStatus { EVcsState::Clean, {} });
	ASSERT_TRUE(world.AskForStatus());
	const ProblemListInputs_D now = world.GetInputs();
	EXPECT_NE(now, shown);
	shown.VersionControl = now.VersionControl;
	EXPECT_EQ(now, shown) << "nothing else moved";
	world.List();
	EXPECT_EQ(Find(world.Entries, Vcs003, half), nullptr) << Describe(world.Entries).CStr();
}

// A root's record of its migrations says which files should not be there any more. No scan reads it, so that `assets migrate`,
// or a pull that brings its line alone, says by nothing else that the list is old.
TEST(ProblemList, TheRecordOfTheMigrationsAloneMakesTheListOld)
{
	BrokenProject_T project;
	project.WriteAsset("Materials/Камінь.frtmat.yml", "version: 3\nname: Stone\n");
	const FString old = P("Materials/Камінь.frtmat.yml");
	const std::filesystem::path record = project.Tree.Tree.ProjectDir() / "Schemas" / "Migrations.yml";
	test::rules::WriteFile(record, "FormatVersion: 1\nApplied:\n  - metas\n");
	FixWorld_T world(project.Tree, project.Vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	world.List();
	const uint64 before = world.GetInputs().Migrations;
	EXPECT_EQ(world.GetInputs().Migrations, before);
	EXPECT_EQ(Find(world.Entries, Mig002, old), nullptr) << Describe(world.Entries).CStr();

	test::rules::WriteFile(record, "FormatVersion: 1\nApplied:\n  - documents.material\n  - metas\n");
	const uint64 recorded = world.GetInputs().Migrations;
	EXPECT_NE(recorded, before);
	world.List();
	EXPECT_NE(Find(world.Entries, Mig002, old), nullptr) << Describe(world.Entries).CStr();
	EXPECT_EQ(world.GetInputs().Migrations, recorded);

	std::error_code ec;
	ASSERT_TRUE(std::filesystem::remove(record, ec)) << ec.message();
	EXPECT_NE(world.GetInputs().Migrations, recorded);
	world.List();
	EXPECT_EQ(Find(world.Entries, Mig002, old), nullptr) << Describe(world.Entries).CStr();
}

// What the names in a source file lead to nobody knows while it cannot be read: a line of the list, as `validate` has it, and
// the list is old when it comes and when it goes. A code editor that holds the file while it saves makes none.
TEST(ProblemList, ASourceFileIsALineOnceASecondScanCouldNotReadItEither)
{
	BrokenProject_T project;
	const std::filesystem::path code = project.Tree.Tree.ProjectDir() / "Source" / FStringView("Гра.cpp").ToPath();
	test::rules::WriteFile(code, "auto a = FRT_ASSET(\"/Project/Textures/Камінь.png\");\n");
	const HANDLE file =
		::CreateFileW(code.c_str(), GENERIC_READ, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	ASSERT_NE(file, INVALID_HANDLE_VALUE);
	std::unique_ptr<void, decltype(&::CloseHandle)> busy(file, &::CloseHandle);
	FixWorld_T world(project.Tree, project.Vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	const auto countLines = [&world]
	{
		world.List();
		return std::ranges::count_if(world.Entries, [] (const SProblemEntry& Entry)
		{
			return Entry.Problem.File == "Source/Гра.cpp" && Entry.Problem.Message.StartsWith("cannot be read");
		});
	};
	ASSERT_TRUE(world.Run([&] { return world.Uses->GetSnapshot() != nullptr; }));
	ASSERT_EQ(world.Uses->GetUnread().size(), 1u);
	const uint64 first = world.GetInputs().Code;
	EXPECT_EQ(countLines(), 0) << "the next scan may read it";

	ASSERT_TRUE(world.Run([&] { return world.GetInputs().Code != first; })) << "the list stays as it was";
	EXPECT_EQ(countLines(), 1) << Describe(world.Entries).CStr();
	const uint64 known = world.GetInputs().Code;

	busy.reset();
	ASSERT_TRUE(world.Run([&] { return world.GetInputs().Code != known; })) << "the list stays as it was";
	EXPECT_EQ(countLines(), 0) << Describe(world.Entries).CStr();
	EXPECT_NE(Find(world.Entries, kRef010, "/Project"), nullptr) << Describe(world.Entries).CStr();
}

// Without a table the lifecycle says of a meta that it made that nobody added it. A table that comes later knows better.
TEST(ProblemList, OfAMetaThatWasJustMadeTheStatusTableAloneSaysWhetherItIsAdded)
{
	CProblemTree tree("Щойно створений");
	tree.WritePng("Новий.png");
	const FString path = P("Новий.png");
	StagingProvider_T vcs;
	vcs.Inner.SetStatus(tree.Vcs("Новий.png"), SVcsStatus { EVcsState::Clean, {} });
	FixWorld_T world(tree, vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	const auto hasLifecycles = [&]
	{
		bool bFound = false;
		world.Rig.Registry->Live().ForEachProblem([&] (FStringView, EProblemSource Source, const SDiagnostic& Problem)
		{
			bFound |= Source == EProblemSource::Lifecycle && Problem.Code == Vcs003;
		});
		return bFound;
	};
	ASSERT_TRUE(world.Run(hasLifecycles));
	EXPECT_TRUE(tree.Exists("Новий.png.meta"));

	world.Status = std::make_unique<VcsStatusTable_T>(*world.Rig.Registry, world.Rig.Pool, 0u);
	ASSERT_TRUE(world.AskForStatus());
	world.List();
	EXPECT_NE(Find(world.Entries, Vcs003, path), nullptr) << Describe(world.Entries).CStr();
	vcs.Inner.SetStatus(tree.Vcs("Новий.png.meta"), SVcsStatus { EVcsState::Added, {} });
	ASSERT_TRUE(world.AskForStatus());
	world.List();
	EXPECT_EQ(Find(world.Entries, Vcs003, path), nullptr) << Describe(world.Entries).CStr();
	EXPECT_TRUE(world.Run([&] { return !hasLifecycles(); })) << "the lifecycle leaves it to the table now";
}

// The usual way round: the editor's table is there when somebody's new file comes. It gets its meta a moment later, and the
// watcher says nothing of that write, which was expected. The lifecycle does, and asks for no status itself.
TEST(ProblemList, OfAMetaMadeBesideTheStatusTableOnlyTheTableAsks)
{
	CProblemTree tree("Поруч із таблицею");
	tree.WritePng("Старий.png");
	tree.WriteMeta("Старий.png", MetaText(GuidA));
	StagingProvider_T vcs;
	FixWorld_T world(tree, vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	world.Status = std::make_unique<VcsStatusTable_T>(*world.Rig.Registry, world.Rig.Pool, 0u);
	ASSERT_TRUE(world.AskForStatus());

	const FString path = P("Новий.png");
	vcs.Inner.SetStatus(tree.Vcs("Новий.png"), SVcsStatus { EVcsState::Clean, {} });
	tree.WritePng("Новий.png");
	world.Rig.Scan();
	ASSERT_TRUE(world.Run([&]
	{
		const std::shared_ptr<const std::vector<SDiagnostic>> problems = world.Status->GetPairProblems();
		return std::any_of(
			problems->begin(), problems->end(), [&] (const SDiagnostic& Problem) { return Problem.Subject == path; });
	})) << "the table was not told of the new meta";
	EXPECT_TRUE(tree.Exists("Новий.png.meta"));
	world.List();
	EXPECT_NE(Find(world.Entries, Vcs003, path), nullptr) << Describe(world.Entries).CStr();
	world.Rig.Registry->Live().ForEachProblem([&] (FStringView, EProblemSource Source, const SDiagnostic& Problem)
	{
		EXPECT_FALSE(Source == EProblemSource::Lifecycle && Problem.Code == Vcs003) << Problem.Message.CStr();
	});
	for (const CRecordingVcsProvider::SCall& call : vcs.Inner.GetCalls())
	{
		// The table asks about every file, and whoever asks about the new pair alone is somebody else.
		EXPECT_TRUE(
			call.Name != "StatusOf" || std::ranges::find(call.Files, tree.Vcs("Старий.png")) != call.Files.end())
			<< "asked about " << call.Files.size() << " files";
	}
}

TEST(ProblemList, OneCommandForManyProblemsIsFollowedForEachOfThem)
{
	BrokenProject_T project;
	for (uint32 i = 0u; i < 9u; ++i)
	{
		project.WriteAsset(
			FString::Format("Materials/М{}.frt", i),
			MaterialText(FString::Format("{{ $asset: {}, path: /Project/Textures/Нема.png }}", kUnknownGuid)));
	}
	FixWorld_T world(project.Tree, project.Vcs);
	ASSERT_TRUE(world.Rig.bOpened);
	world.List();
	std::vector<const SProblemEntry*> pressed;
	for (const SProblemEntry& entry : world.Entries)
	{
		pressed.push_back(&entry);
	}
	std::reverse(pressed.begin(), pressed.end());
	ASSERT_GE(pressed.size(), 9u);
	SProblemFixIt all;
	all.Label = "Fix all safe";
	all.Command.Kind = AssetCommandKind_E::Repair;   // of nothing: refused
	const auto countAt = [&] (ProblemFixState_E State)
	{
		return std::count_if(pressed.begin(), pressed.end(), [&] (const SProblemEntry* Entry)
		{
			const ProblemFix_D* const fix = world.Fixes.Find(Entry->Problem);
			return fix != nullptr && fix->State == State && fix->Subject == Entry->Problem.Subject
				&& fix->FieldPath == Entry->Problem.FieldPath;
		});
	};
	world.Fixes.Start(all, pressed, *world.Commands, &world.Documents, world.Rig.Registry->Live());
	EXPECT_EQ(countAt(ProblemFixState_E::Fixing), std::ssize(pressed));
	const size_t count = world.Fixes.GetAll().size();
	const uint64 ticket = world.Fixes.GetAll().front().Ticket;
	ASSERT_TRUE(world.Run([&] { return countAt(ProblemFixState_E::Refused) == std::ssize(pressed); }));

	// Pressed again it is the new command's, and the old one's reason is gone.
	world.Fixes.Start(all, pressed, *world.Commands, &world.Documents, world.Rig.Registry->Live());
	EXPECT_EQ(world.Fixes.GetAll().size(), count);
	EXPECT_EQ(countAt(ProblemFixState_E::Fixing), std::ssize(pressed));
	EXPECT_NE(world.Fixes.GetAll().front().Ticket, ticket);
}

// "Fix all safe" is `validate --fix`, action for action.
TEST(ProblemList, FixAllSafeIsWhatValidateFixWouldDo)
{
	CProblemTree tree("Безпечне");
	tree.WriteProjectRules("FormatVersion: 1\nSafety:\n  AutoRepairMetas: false\n");
	tree.WritePng("Без.png");
	tree.WritePng("Іще без.png", 5u);
	tree.WriteMeta("Нема.png", MetaText(GuidB));   // an orphan: a relink is a person's to decide
	CRecordingVcsProvider vcs;
	CRig rig(tree, vcs);
	ASSERT_TRUE(rig.bOpened);
	rig.Settle();
	rig.Settle(1600u);
	rig.Settle(1600u);
	SProblemFixContext context = rig.Context();
	context.Rules = &rig.Registry->GetRules();
	const std::vector<SProblemEntry> entries = rig.List();
	std::vector<const SProblemEntry*> repaired;
	std::vector<SLifecycleAction> safe = GetSafeFixes(entries, context, &repaired);
	std::vector<const SProblemEntry*> alone;
	for (const SProblemEntry& entry : entries)
	{
		if (!GetSafeFixes({ &entry, 1u }, context).empty())
		{
			alone.push_back(&entry);
		}
	}
	EXPECT_EQ(repaired, alone) << "each entry that one of them is for, and no other";
	EXPECT_EQ(repaired.size(), 2u);
	SRepairOptions options;
	options.Kinds.assign(std::begin(SafeFixKinds), std::end(SafeFixKinds));
	options.bDryRun = true;
	const SRepairReport verb = rig.Registry->GetRepairs()->RunNow(options);
	const auto describe = [] (std::span<const SLifecycleAction> Actions)
	{
		std::vector<FString> lines;
		for (const SLifecycleAction& action : Actions)
		{
			lines.push_back(FString::Format("{} {}", enum_::ToString(action.Kind), action.Path));
		}
		std::sort(lines.begin(), lines.end());
		return lines;
	};
	EXPECT_EQ(describe(safe), describe(verb.Planned)) << Describe(entries).CStr();
	EXPECT_EQ(safe.size(), 2u);
}

// One part of a model fails, and is built again: not the model, which has nothing to build.
TEST(ProblemList, TryingAgainBuildsTheVeryPartThatFailed)
{
	CProblemTree tree("Частина");
	WriteModelMaterialSource(tree, "Models/Качка/Качка.gltf");
	tree.WriteMeta("Models/Качка/Качка.gltf", MetaText(GuidA));
	CRecordingVcsProvider vcs;
	CRig rig(tree, vcs);
	ASSERT_TRUE(rig.bOpened);
	rig.Settle();
	const CRegistryView& view = rig.Registry->Live();
	const FString part = P("Models/Качка/Качка.gltf#material:Тіло");
	SAssetData data;
	ASSERT_TRUE(view.GetRecord(view.FindByPath(part).value_or(SRecordId {}), data));
	ASSERT_NE(data.Id.SubId, 0u);
	std::vector<SDiagnostic> failed(3u);
	failed[0].Subject = part;
	failed[1].Subject = P("Models/Качка/Качка.gltf");
	failed[2].Subject = P("Models/Качка/Качка.gltf#material:Нема");
	for (SDiagnostic& problem : failed)
	{
		problem.Severity = ESeverity::Error;
		problem.Code = Build001;
		problem.Message = "не збирається";
	}
	const std::vector<SProblemEntry> lines = ListBuildProblems(view, failed, {});
	ASSERT_EQ(lines.size(), 3u);
	const auto takesAgain = [&] (const SProblemEntry& Line)
	{
		const std::vector<SProblemFixIt> fixIts = GetProblemFixIts(Line, rig.Context());
		return fixIts.size() == 1u && fixIts[0].Command.Kind == AssetCommandKind_E::RetryBuild
			? fixIts[0].Command.Items.front().Asset
			: SAssetId {};
	};
	EXPECT_EQ(takesAgain(lines[0]), data.Id);
	EXPECT_EQ(takesAgain(lines[1]), (SAssetId { MakeGuid(GuidA), 0u }));
	EXPECT_EQ(takesAgain(lines[2]), (SAssetId { MakeGuid(GuidA), 0u }))
		<< "the part is gone: the model says what it has";
}

// What the build, the last cook and the journal say stands beside validate's list, never in it.
TEST(ProblemList, TheLinesBesideTheListAreOfTheBuildAndTheLastCook)
{
	CProblemTree tree("Поруч");
	tree.StopAutoRepairs();
	tree.WritePng("Textures/а.png");
	tree.WriteMeta("Textures/а.png", MetaText(GuidA));
	tree.WritePng("Textures/б.png", 5u);
	CRecordingVcsProvider vcs;
	CRig rig(tree, vcs);
	ASSERT_TRUE(rig.bOpened);
	rig.Settle();
	rig.Settle(1600u);
	const CRegistryView& view = rig.Registry->Live();
	const std::vector<SProblemEntry> entries = rig.List();
	const SProblemEntry* const known = Find(entries, Meta001, P("Textures/б.png"));
	ASSERT_NE(known, nullptr) << Describe(entries).CStr();

	std::vector<SDiagnostic> failed(2u, known->Problem);
	failed[1].Subject = P("Textures/а.png");
	failed[1].Severity = ESeverity::Error;
	failed[1].Code = Build001;
	failed[1].Message = "не збирається";
	const std::vector<SProblemEntry> build = ListBuildProblems(view, failed, entries);
	ASSERT_EQ(build.size(), 1u) << "what validate lists already is not told twice";
	EXPECT_EQ(build[0].Asset, P("Textures/а.png"));
	EXPECT_EQ(build[0].Origin, ProblemOrigin_E::Build);
	EXPECT_EQ(build[0].Id, (SAssetId { MakeGuid(GuidA), 0u }));
	const std::vector<SProblemFixIt> fixIts = GetProblemFixIts(build[0], rig.Context());
	ASSERT_EQ(fixIts.size(), 1u) << DescribeFixes(fixIts).CStr();
	EXPECT_EQ(fixIts[0].Command.Kind, AssetCommandKind_E::RetryBuild);
	EXPECT_EQ(fixIts[0].Label, "Retry build") << "as the Content Browser calls it";
	EXPECT_EQ(fixIts[0].Command.Items.front().Asset, build[0].Id);
	EXPECT_TRUE(ListBuildProblems(view, {}, entries).empty());
	EXPECT_EQ(ListBuildProblems(view, std::vector<SDiagnostic>(2u, failed.back()), entries).size(), 1u)
		<< "one line for one text";

	const std::filesystem::path local = tree.Tree.ProjectDir() / "Local";
	EXPECT_EQ(ReadLastCook(view, local).Time, 0) << "nothing was cooked here";
	EXPECT_EQ(FindLastCookTime(local), 0);
	SCookReport report;
	report.Target = "Win64-D3D12";
	report.CookId = "0123456789abcdef0123456789abcdef01234567";
	report.Excluded = {
		{ P("Textures/а.png"), "frt.Texture", "Cook: Never (Config/Assets.yml:7)" },
		{ P("Textures/Давно нема.png"), "frt.Texture", "Cook: Never (Config/Assets.yml:7)" }
	};
	const std::filesystem::path reports = local / "Cooked" / "Win64-D3D12" / "Metadata";
	test::rules::WriteFile(reports / CookReportFileName.View().ToPath(), WriteCookReport(report));
	const LastCook_D cook = ReadLastCook(view, local);
	EXPECT_EQ(FindLastCookTime(local), cook.Time) << "by which the list knows of a cook that nobody told it of";
	EXPECT_EQ(cook.Target, "Win64-D3D12");
	const int64 now = static_cast<int64>(std::time(nullptr));
	EXPECT_TRUE(cook.Time > now - 600 && cook.Time <= now + 5) << cook.Time << " at " << now;
	ASSERT_EQ(cook.Entries.size(), 1u) << "what is gone is no problem any more";
	EXPECT_EQ(cook.Entries[0].Origin, ProblemOrigin_E::Cook);
	EXPECT_EQ(cook.Entries[0].Problem.Severity, ESeverity::Info);
	EXPECT_TRUE(cook.Entries[0].Cause.Contains("Cook: Never")) << cook.Entries[0].Cause.CStr();
	EXPECT_TRUE(GetProblemFixIts(cook.Entries[0], rig.Context()).empty());

	const std::filesystem::path later =
		local / "Cooked" / "Win64-Vulkan" / "Metadata" / CookReportFileName.View().ToPath();
	test::rules::WriteFile(later, "{");
	std::error_code ec;
	std::filesystem::last_write_time(later, std::filesystem::file_time_type::clock::now() + std::chrono::hours(1), ec);
	ASSERT_FALSE(ec) << ec.message();
	EXPECT_GT(FindLastCookTime(local), cook.Time + 3000);
	EXPECT_EQ(ReadLastCook(view, local).Time, 0) << "a report that nobody can read says nothing";

	// The groups count on from the list into the lines.
	std::vector<SProblemEntry> lines = build;
	lines.push_back(cook.Entries[0]);
	SProblemFilter filter;
	filter.Text = "НЕ ЗБИРАЄТЬСЯ";
	const std::vector<SProblemGroup> groups = GroupProblems(entries, filter, lines);
	ASSERT_EQ(groups.size(), 1u);
	EXPECT_EQ(groups[0].Entries, (std::vector<uint32> { static_cast<uint32>(entries.size()) }));
	filter = {};
	filter.bErrors = false;
	const SValidationCounts counts = CountProblems(entries, filter, lines);
	const SValidationCounts alone = CountProblems(entries, filter);
	EXPECT_EQ(counts.Errors, alone.Errors + 1u) << "a severity that is not shown is counted all the same";
	EXPECT_EQ(counts.Infos, alone.Infos + 1u);
}

// What to look at first stands first; a group's own lines keep the list's order.
TEST(ProblemList, TheGroupsWithAnErrorComeFirstAndAnOperationThatDidNotEndBeforeThem)
{
	std::vector<SProblemEntry> entries;
	const auto add = [&] (FStringView Asset, ESeverity Severity, FStringView Cause = {})
	{
		SProblemEntry& entry = entries.emplace_back();
		entry.Asset = Asset;
		entry.Cause = Cause;
		entry.Problem.Severity = Severity;
		entry.Problem.Subject = Asset;
		entry.Problem.Message = FString::Format("рядок {}", entries.size());
	};
	add("/Engine", ESeverity::Info);
	add(P("а.png"), ESeverity::Info);
	add(P("б.png"), ESeverity::Warning);
	add(P("в.png"), ESeverity::Info);
	add(P("в.png"), ESeverity::Error);   // the worst of its lines counts
	add(P("ґ.png"), ESeverity::Error);
	add(P("д.png"), ESeverity::Warning);
	add(P("е.png"), ESeverity::Warning, "one cause");
	add(P("є.png"), ESeverity::Error, "another cause");
	std::vector<SProblemEntry> lines(1u);
	lines[0].Asset = "/Project";
	lines[0].Origin = ProblemOrigin_E::Operation;
	lines[0].Problem.Severity = ESeverity::Warning;
	const auto namesOf = [&] (const SProblemFilter& Filter)
	{
		std::vector<FString> names;
		for (const SProblemGroup& group : GroupProblems(entries, Filter, lines))
		{
			names.push_back(group.Cause.IsEmpty() ? group.Asset : group.Cause);
		}
		return names;
	};
	EXPECT_EQ(
		namesOf({}),
		(std::vector<FString> {
			"/Project", P("в.png"), P("ґ.png"), "another cause", P("б.png"), P("д.png"), "one cause", "/Engine",
			P("а.png")
		}));
	const std::vector<SProblemGroup> groups = GroupProblems(entries, {}, lines);
	EXPECT_EQ(groups[1].Entries, (std::vector<uint32> { 3u, 4u }));

	// What the filter hides does not lift its group.
	SProblemFilter filter;
	filter.bErrors = false;
	EXPECT_EQ(
		namesOf(filter),
		(std::vector<FString> {
			"/Project", P("б.png"), P("д.png"), "one cause", "/Engine", P("а.png"), P("в.png")
		}));
}

// 137 files that wait for one program are one line to repair.
TEST(ProblemList, FilesThatWaitForOneToolAreOneGroupWithOneButton)
{
	CProblemTree tree("Інструмент");
	for (uint32 i = 0u; i < 137u; ++i)
	{
		const FString path = FString::Format("Models/m{:03}.blend", i);
		tree.WriteProjectContent(path, FString::Format("BLENDER {}", i));
		SGuid guid = MakeGuid(GuidD);
		guid.Bytes[0] = static_cast<uint8>(i);
		tree.WriteMeta(path, MetaText(guid.ToString()));
	}
	tree.WritePng("Textures/а.png");
	tree.WriteMeta("Textures/а.png", MetaText(GuidA));
	CRecordingVcsProvider vcs;
	CRig rig(tree, vcs);
	ASSERT_TRUE(rig.bOpened);
	rig.Settle();
	std::vector<SDiagnostic> problems;
	for (uint32 i = 0u; i < 137u; ++i)
	{
		SDiagnostic& problem = problems.emplace_back();
		problem.Code = Imp010;
		problem.Severity = ESeverity::Error;
		problem.Subject = P(FString::Format("Models/m{:03}.blend", i));
		problem.Message = "Blender not found";
	}
	problems.push_back(problems.back());
	problems.back().Message = "Blender does not start";   // the same file once more
	const std::vector<SProblemEntry> lines = ListBuildProblems(rig.Registry->Live(), problems, {});
	ASSERT_EQ(lines.size(), 138u);
	const std::vector<SProblemGroup> groups = GroupProblems({}, {}, lines);
	ASSERT_EQ(groups.size(), 1u);
	EXPECT_EQ(groups[0].Files, 137u);
	EXPECT_EQ(groups[0].Cause, "Model.Blender is not available");
	EXPECT_EQ(groups[0].Entries.size(), 138u);
	EXPECT_TRUE(groups[0].Asset.IsEmpty());
	const std::vector<SProblemFixIt> fixIts = GetProblemFixIts(lines[0], rig.Context());
	const auto locate = std::find_if(
		fixIts.begin(), fixIts.end(), [] (const SProblemFixIt& Fix) { return Fix.Kind == EProblemFixKind::Locate; });
	ASSERT_NE(locate, fixIts.end()) << DescribeFixes(fixIts).CStr();
	EXPECT_EQ(locate->Label, "Set Blender location...");
	EXPECT_EQ(locate->Tool, "Blender");
}

// What a stronger or a weaker layer says of the program is not the user's own choice, and a save that failed makes it none.
TEST(ProblemList, ABlenderThatCouldNotBeSavedLeavesTheUsersSettingsAsTheyWere)
{
	CProblemTree tree("Не збережено");
	const std::filesystem::path good = tree.Tree.ProjectDir() / "Програми" / "Новий" / "blender.exe";
	constexpr platform::SFileVersion kNew { 5, 2, 0, 0 };
	test::rules::WriteFile(good, "MZ");
	test::rules::WriteFile(GetBlenderExporterFile(good, kNew), "bl_info = {}\n");
	const std::filesystem::path local = tree.Tree.ProjectDir() / "Local";
	const std::filesystem::path ini = local / "UserSettings.ini";
	test::rules::WriteFile(local, "no folder");   // so nothing can be written there
	config::CConfig config;
	(void)config.LoadLayer(config::EConfigLayer::User, ini);
	config.SetOverride("Tools", "BlenderExe", "D:/Of the command line/blender.exe");
	const auto set = [&]
	{
		return SetBlenderLocation(
			good, SToolSettings {}, config, [] (const SToolSettings&) {},
			[&] (const std::filesystem::path&) -> std::optional<platform::SFileVersion> { return kNew; });
	};
	EXPECT_FALSE(set().IsEmpty());
	std::error_code ec;
	std::filesystem::remove(local, ec);
	std::filesystem::create_directories(local, ec);
	config.Set("Window", "Width", 640);
	ASSERT_TRUE(config.Save());
	const FString saved = platform::ReadFileText(ini).value_or(FString());
	EXPECT_TRUE(saved.Contains("Width")) << saved.CStr();
	EXPECT_FALSE(saved.Contains("BlenderExe")) << saved.CStr();
}

// The program is judged before anything is written: one that is too old or no Blender changes nothing.
TEST(ProblemList, ABlenderThatIsTooOldOrNoneIsRefusedAndTheOldSettingStays)
{
	CProblemTree tree("Програма");
	const std::filesystem::path folder = tree.Tree.ProjectDir() / "Програми";
	const auto makeBlender = [&] (FStringView Name, platform::SFileVersion Version, bool bExporter)
	{
		const std::filesystem::path exe = folder / Name.ToPath() / "blender.exe";
		test::rules::WriteFile(exe, "MZ");
		if (bExporter)
		{
			test::rules::WriteFile(GetBlenderExporterFile(exe, Version), "bl_info = {}\n");
		}
		return exe;
	};
	constexpr platform::SFileVersion kOld { 4, 1, 0, 0 };
	constexpr platform::SFileVersion kNew { 5, 2, 0, 0 };
	const std::filesystem::path old = makeBlender("Старий", kOld, true);
	const std::filesystem::path good = makeBlender("Новий", kNew, true);
	const std::filesystem::path bare = makeBlender("Голий", kNew, false);
	const std::filesystem::path other = folder / "notepad.exe";
	test::rules::WriteFile(other, "MZ");
	const auto versionOf = [&] (const std::filesystem::path& Exe) -> std::optional<platform::SFileVersion>
	{
		return FString::FromPath(Exe).Contains("Старий") ? kOld : kNew;
	};
	const std::filesystem::path ini = tree.Tree.ProjectDir() / "Local" / "UserSettings.ini";
	test::rules::WriteFile(ini, "[Tools]\nBlenderExe=C:/Old/blender.exe\n");
	config::CConfig config;
	ASSERT_TRUE(config.LoadLayer(config::EConfigLayer::User, ini));
	SToolSettings settings;
	settings.BlenderExe = "C:/Old/blender.exe";
	settings.TimeoutSec = 77u;
	std::vector<SToolSettings> given;
	const auto set = [&] (const std::filesystem::path& Exe)
	{
		return SetBlenderLocation(
			Exe, settings, config, [&] (const SToolSettings& Settings) { given.push_back(Settings); }, versionOf);
	};
	const std::optional<FString> before = platform::ReadFileText(ini);
	const FString tooOld = set(old);
	EXPECT_TRUE(tooOld.Contains("4.1") && tooOld.Contains("4.2")) << tooOld.CStr();
	EXPECT_FALSE(set(bare).IsEmpty()) << "it has no exporter";
	EXPECT_FALSE(set(other).IsEmpty());
	EXPECT_FALSE(set(folder / "ніде" / "blender.exe").IsEmpty());
	EXPECT_TRUE(given.empty()) << "a refusal reconfigures nothing";
	EXPECT_EQ(platform::ReadFileText(ini), before);
	EXPECT_EQ(config.Get("Tools", "BlenderExe", FStringView()), "C:/Old/blender.exe");

	EXPECT_EQ(set(good), "");
	ASSERT_EQ(given.size(), 1u);
	EXPECT_EQ(given[0].BlenderExe, FString::FromPath(good, EPathStyle::Generic));
	EXPECT_EQ(given[0].TimeoutSec, 77u) << "the other settings stay";
	EXPECT_TRUE(platform::ReadFileText(ini).value_or(FString()).Contains("Новий/blender.exe"));
}
#endif
