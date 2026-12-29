#pragma once

// A project whose files refer to each other in every way there is, and the commands that change what refers to what: a scratch
// tree with pictures, guns, tables and models; its registry with a lifecycle that repairs; what the source code names; the open
// documents; AssetCommands_T over all of it, as in the editor; and a recording provider whose Delete moves into the test's own
// folder. Dev builds only.

#include <gtest/gtest.h>

#include "BuildConfig.h"
#include "TestCommon.h"
#include "TestProcess.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <system_error>
#include <utility>
#include <vector>

#include "../Rules/RulesTestUtils.h"
#include "Assets/Builders/ModelBuildTestSupport.h"
#include "Assets/DccFixtures.h"
#include "Assets/Vcs/RecordingVcsProvider.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRef.h"
#include "Assets/AssetRegistry.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Editing/DataDocument.h"
#include "Assets/Editing/DocumentSet.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Meta/AssetCommandPlanners.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/CodeUses.h"
#include "Assets/Meta/IdLedger.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/ReflectMacros.h"


namespace frt::test::references
{
struct AmmoRow_D
{
	int32 Damage = 5;
	assets::TSoftAssetRef<graphics::STexture> Icon;
	assets::TSoftRowRef<AmmoRow_D> Next;
};


struct Gun_D
{
	assets::TSoftAssetRef<graphics::STexture> Icon;
	assets::TSoftAssetRef<graphics::SMaterial> Look;
	assets::TSoftRowRef<AmmoRow_D> Ammo;
	assets::TSoftAssetRef<Gun_D> Next;
	assets::TAssetRef<Gun_D> Needs;
	TArray<assets::TSoftAssetRef<graphics::STexture>> More;
};
}


// Their descriptions are PlanReferencesTest.cpp's.
FRT_DECLARE_TYPE(frt::test::references::AmmoRow_D, "RefPlan.AmmoRow");
FRT_DECLARE_TYPE(frt::test::references::Gun_D, "RefPlan.Gun");


#if FRT_WITH_DEV_TOOLS
namespace frt::test::references
{
using namespace assets;

inline constexpr FStringLiteral kGuidA = "a0000000000040008000000000000001";
inline constexpr FStringLiteral kGuidB = "b0000000000040008000000000000002";
inline constexpr FStringLiteral kGuidC = "c0000000000040008000000000000003";
inline constexpr FStringLiteral kGuidD = "d0000000000040008000000000000004";
inline constexpr FStringLiteral kGuidE = "e0000000000040008000000000000005";
inline constexpr FStringLiteral kGuidF = "f0000000000040008000000000000006";
inline constexpr FStringLiteral kOldGuid = "0a000000000040008000000000000007";
inline constexpr FStringLiteral kOlderGuid = "0b000000000040008000000000000008";

inline SAssetId IdOf (FStringView Guid, FStringView Label = {})
{
	return SAssetId { SGuid::Parse(Guid).value_or(SGuid {}), Label.IsEmpty() ? 0u : MakeSubId(Label) };
}

inline FString P (FStringView Relative)
{
	return FString::Format("/Project/{}", Relative);
}

inline SAssetCommand MakeCommand (AssetCommandKind_E Kind, std::vector<AssetCommandItem_D> Items)
{
	SAssetCommand command;
	command.Kind = Kind;
	command.Items = std::move(Items);
	return command;
}

inline AssetCommandItem_D MakeItem (
	const SAssetId& Asset,
	const SAssetId& With = {},
	FStringView From = {},
	FStringView To = {})
{
	AssetCommandItem_D item;
	item.Asset = Asset;
	item.With = With;
	item.From = FString(From);
	item.To = FString(To);
	return item;
}

inline SAssetCommand MakeConsolidate (FStringView Gone, FStringView Taker)
{
	return MakeCommand(AssetCommandKind_E::Consolidate, { MakeItem(IdOf(Gone), IdOf(Taker)) });
}

inline SAssetCommand MakeReplace (const SAssetId& Old, const SAssetId& New, bool bSkip = false)
{
	SAssetCommand command = MakeCommand(AssetCommandKind_E::ReplaceReferences, { MakeItem(Old, New) });
	command.Options.bSkipUnwritable = bSkip;
	return command;
}

inline SAssetCommand MakeRefresh (FStringView Scope = "/Project", bool bHintsOnly = false)
{
	SAssetCommand command = MakeCommand(AssetCommandKind_E::RefreshReferences, { MakeItem({}, {}, Scope) });
	command.Options.bHintsOnly = bHintsOnly;
	return command;
}

inline SAssetCommand MakePrune (FStringView Asset, FStringView Alias = {})
{
	return MakeCommand(AssetCommandKind_E::PruneAliases, { MakeItem(IdOf(Asset), {}, Alias) });
}

inline SAssetCommand MakeConfirm (FStringView File, FStringView Old = {}, FStringView New = {})
{
	return MakeCommand(AssetCommandKind_E::ConfirmRename, { MakeItem(IdOf(File), {}, Old, New) });
}

inline FString Join (const std::vector<FString>& Lines)
{
	FString text;
	for (const FString& line : Lines)
	{
		text += text.IsEmpty() ? "" : " | ";
		text += line;
	}
	return text;
}

inline FString DescribeProblems (const std::vector<SDiagnostic>& Problems)
{
	std::vector<FString> lines;
	for (const SDiagnostic& problem : Problems)
	{
		lines.push_back(problem.Message);
	}
	return Join(lines);
}

inline FString DescribeRefusals (const AssetCommandPlan_D& Plan)
{
	return DescribeProblems(Plan.Refusals);
}

// "subject -> proposed [candidates] (refusal)" of each line.
inline FString DescribeChoices (const AssetCommandPlan_D& Plan)
{
	std::vector<FString> lines;
	for (const PlanChoice_D& choice : Plan.Choices)
	{
		FString line = choice.Subject;
		if (!choice.Proposed.IsEmpty())
		{
			line += FString::Format(" -> {}", choice.Proposed);
		}
		if (!choice.Candidates.empty())
		{
			line += FString::Format(" [{}]", Join(choice.Candidates));
		}
		if (!choice.Refusal.IsEmpty())
		{
			line += FString::Format(" ({})", choice.Refusal);
		}
		lines.push_back(std::move(line));
	}
	return Join(lines);
}

// All that a person is told of Plan, and each step.
inline FString DescribePlan (const AssetCommandPlan_D& Plan)
{
	std::vector<FString> steps;
	for (const SAssetOpStep& step : Plan.Op.Steps)
	{
		steps.push_back(FString::Format("{} {}", enum_::ToString(step.Kind), step.Path));
	}
	std::vector<FString> uses;
	for (const AssetUse_D& use : Plan.Uses)
	{
		uses.push_back(FString::Format("{} {}", use.UserPath, use.Where));
	}
	return FString::Format(
		"refused: {}\nchoices: {}\nnotes: {}\nleft: {}\nunsaved: {}\nuses: {}\nsteps: {}\n", DescribeRefusals(Plan),
		DescribeChoices(Plan), Join(Plan.Notes), Join(Plan.LeftBehind), Join(Plan.DirtyDocuments), Join(uses),
		Join(steps));
}

using Files_T = std::map<FString, FString>;   // relative to the project: the bytes

// "changed Art/A.png | gone B.frt | new C.frt"; empty: every file is as it was.
inline FString DescribeChanges (const Files_T& Before, const Files_T& Now)
{
	std::vector<FString> lines;
	for (const auto& [path, bytes] : Before)
	{
		const auto found = Now.find(path);
		if (found == Now.end() || found->second != bytes)
		{
			lines.push_back(FString::Format("{} {}", found == Now.end() ? "gone" : "changed", path));
		}
	}
	for (const auto& [path, bytes] : Now)
	{
		if (!Before.contains(path))
		{
			lines.push_back(FString::Format("new {}", path));
		}
	}
	return Join(lines);
}


class ReferenceWorld_T final : public IDataDocumentHost
{
public:
	explicit ReferenceWorld_T (FStringView Name)
		: Tree(Name)
		, Pool(MakePoolDesc())
	{
		Trash = Tree.Tree.Root / "Кошик";
		test::rules::MakeDirectories(Trash);
		Vcs.SetTrashFolder(Trash);
	}

	~ReferenceWorld_T () { Close(); }

	ReferenceWorld_T (const ReferenceWorld_T&) = delete;
	ReferenceWorld_T& operator= (const ReferenceWorld_T&) = delete;

	// ---- Files ----

	[[nodiscard]] std::filesystem::path Abs (FStringView Relative) const
	{
		return Tree.Tree.ProjectContent() / Relative.ToPath();
	}

	void Write (FStringView Relative, FStringView Text, FStringView Guid = {}, FStringView MetaRest = {}) const
	{
		Tree.WriteProjectContent(Relative, Text);
		if (!Guid.IsEmpty())
		{
			WriteMeta(Relative, Guid, MetaRest);
		}
	}

	void WriteMeta (FStringView Relative, FStringView Guid, FStringView Rest = {}) const
	{
		Tree.WriteProjectContent(GetMetaPath(Relative), FString::Format("FormatVersion: 1\nGuid: {}\n{}", Guid, Rest));
	}

	// A picture of one colour that decodes; Shade makes the bytes differ.
	void WritePng (FStringView Relative, FStringView Guid, uint8 Shade, FStringView MetaRest = {}) const
	{
		std::vector<uint8> texels;
		for (uint32 texel = 0u; texel < 16u; ++texel)
		{
			texels.insert(texels.end(), { Shade, static_cast<uint8>(255u - Shade), 40u, 255u });
		}
		test::rules::MakeDirectories(Abs(Relative).parent_path());
		ASSERT_TRUE(platform::WriteFileBytes(Abs(Relative), test::MakePng(4u, 4u, texels)));
		WriteMeta(Relative, Guid, MetaRest);
	}

	void WriteGun (FStringView Relative, FStringView Guid, FStringView Fields, FStringView MetaRest = {}) const
	{
		Write(Relative, FString::Format("$type: RefPlan.Gun\n{}", Fields), Guid, MetaRest);
	}

	void WriteTable (FStringView Relative, FStringView Guid, FStringView Rows, FStringView MetaRest = {}) const
	{
		Write(
			Relative, FString::Format("$type: frt.DataTable\n$rowType: RefPlan.AmmoRow\nRows:\n{}", Rows), Guid,
			MetaRest);
	}

	void WriteCsv (FStringView Relative, FStringView Guid, FStringView Text, FStringView MetaRest = {}) const
	{
		Write(Relative, Text, Guid, FString::Format("Settings:\n  RowType: RefPlan.AmmoRow\n{}", MetaRest));
	}

	// A source file of the project whose third line says Use, an FRT_ASSET(...).
	void WriteCode (FStringView Name, FStringView Use) const
	{
		test::rules::WriteFile(
			Tree.Tree.ProjectDir() / "Source" / Name.ToPath(),
			FString::Format("#include \"Гра.h\"\n\nconstexpr auto kUsed = {};\n", Use));
	}

	// Text with the files of the project as they are named from its folder.
	[[nodiscard]] FString Shorten (const FString& Text) const
	{
		return Text.Replace(FString::FromPath(Tree.Tree.ProjectDir(), EPathStyle::Generic) + "/", "");
	}

	// A model with a quad for each material; a name may be followed by '=' and the URI of its picture.
	void WriteModel (
		FStringView Relative,
		FStringView Guid,
		std::initializer_list<FStringView> Materials,
		FStringView MetaRest = {}) const
	{
		test::models::SGltfDesc desc;
		desc.BufferUri = FString::Format("{}.bin", GetMountPathLeaf(P(Relative)).Left(4u));
		for (const FStringView entry : Materials)
		{
			const SStringSplit split = entry.SplitFirst('=');
			test::models::SGltfMaterialDesc& material = desc.Materials.emplace_back();
			material.Name = FString(split.Left);
			material.BaseColorUri = FString(split.Right);
			material.BaseColor[0] = 0.1f * static_cast<float>(desc.Materials.size());
			material.Roughness = 0.25f;
			const auto index = static_cast<int32>(desc.Materials.size() - 1u);
			desc.Meshes.push_back({ test::models::MakeQuad(static_cast<float>(index) * 2.0f, 1.0f, index) });
		}
		std::vector<uint8> buffer;
		const FString json = test::models::WriteGltfJson(desc, buffer);
		Write(Relative, json, Guid, MetaRest);
		const FString folder(Relative.Left(Relative.FindLast('/') + 1u));
		ASSERT_TRUE(platform::WriteFileBytes(Abs(folder + desc.BufferUri), buffer));
	}

	[[nodiscard]] FString Read (FStringView Relative) const
	{
		return platform::ReadFileText(Abs(Relative)).value_or(FString("(no file)"));
	}

	[[nodiscard]] SAssetMeta ReadMeta (FStringView Relative) const
	{
		SMetaParseResult parsed;
		ParseMeta(Read(GetMetaPath(Relative)), parsed);
		EXPECT_EQ(parsed.State, EMetaParseState::Ok) << FString(Relative).CStr();
		return std::move(parsed.Meta);
	}

	[[nodiscard]] bool Exists (FStringView Relative) const { return platform::Stat(Abs(Relative)).has_value(); }

	// Every file of the content folder.
	[[nodiscard]] Files_T Capture () const
	{
		Files_T files;
		std::error_code ec;
		for (const auto& entry : std::filesystem::recursive_directory_iterator(Tree.Tree.ProjectContent(), ec))
		{
			if (entry.is_regular_file(ec))
			{
				const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(entry.path());
				files[FString::FromPath(entry.path().lexically_relative(Tree.Tree.ProjectContent()))
					.Replace("\\", "/")] = bytes.has_value()
					? FString(
						FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())))
					: FString("(cannot be read)");
			}
		}
		EXPECT_FALSE(ec) << ec.message();
		return files;
	}

	// DescribeChanges between Before and now.
	[[nodiscard]] FString ChangesSince (const Files_T& Before) const { return DescribeChanges(Before, Capture()); }

	[[nodiscard]] std::filesystem::path GetLedger () const { return GetIdLedgerPath(Tree.Tree.ProjectDir()); }

	// ---- The registry ----

	// bIdLedger: Safety.IdLedger of the project.
	void Open (bool bIdLedger = false)
	{
		Tree.WriteProjectRules(FString::Format(
			"FormatVersion: 1\nSafety:\n  IdLedger: {}\nRules:\n  - {{ Match: \"**/*.csv\", Importer: DataTable.Csv }}\n",
			bIdLedger ? "true" : "false"));
		Lifecycle.Providers = { { ProjectMountId, &Vcs } };
		if (bOwnsEngine)
		{
			Lifecycle.Providers.push_back({ EngineMountId, &Vcs });
		}
		Lifecycle.ProjectSalt = "Reference";
		Lifecycle.bRepairs = true;
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(Tree.Resolve());
		desc.Pool = &Pool;
		desc.bWriter = true;
		desc.bEngineMetasWritable = bOwnsEngine;
		desc.bLoadSnapshots = false;
		desc.bSnapshotAtShutDown = false;
		desc.Lifecycle = &Lifecycle;
		Registry = std::make_unique<CAssetRegistry>(desc);
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
		Now = GetLifecycleNowMs();
		Settle();
		Documents = std::make_unique<CDocumentSet>(this);
		StartCommands();
	}

	// The commands, with a history that begins here. bReadCode: what the source code names is known.
	void StartCommands (bool bReadCode = true)
	{
		Commands.reset();
		Code = std::make_unique<CodeUses_T>(*Registry, Pool);
		if (bReadCode)
		{
			ReadCode();
		}
		AssetCommandsDesc_D desc;
		desc.Registry = Registry.get();
		desc.WorkerPool = &Pool;
		desc.Repairs = &Repairs();
		desc.Documents = Documents.get();
		desc.CodeUses = Code.get();
		Commands = std::make_unique<AssetCommands_T>(desc);
	}

	void ReadCode ()
	{
		EXPECT_TRUE(test::WaitUntil([this]
		{
			Code->Pump();
			return Code->GetSnapshot() != nullptr;
		}));
	}

	void Close ()
	{
		Commands.reset();
		if (Documents != nullptr)
		{
			Documents->ShutDown();
			Documents.reset();
		}
		Code.reset();
		Service.reset();
		Chunks.reset();
		if (Registry != nullptr)
		{
			Registry->ShutDown();
			Registry.reset();
		}
		Ddc.Close();
	}

	void Settle (uint64 AdvanceMs = 0u)
	{
		Now += AdvanceMs;
		ASSERT_TRUE(Repairs().Settle(Now, 30.0));
		if (Code != nullptr && Code->GetSnapshot() != nullptr)
		{
			Code->Pump();   // what the uses lead to now
		}
	}

	// Nothing is left for the lifecycle to mend, however long one waits.
	void ExpectQuiet ()
	{
		const Files_T before = Capture();
		Settle(3'600'000u);
		EXPECT_EQ(ChangesSince(before), "") << "the repairs had something to do";
	}

	void Scan ()
	{
		const FString paths[] = { FString("/Project") };
		ASSERT_TRUE(Registry->ScanPathsSynchronous(paths, 30.0));
		Settle();
	}

	[[nodiscard]] CAssetRepairs& Repairs () { return *Registry->GetRepairs(); }
	[[nodiscard]] const CRegistryView& View () const { return Registry->Live(); }

	// Where an id leads: a mount path, with "#label" for a part; "nothing".
	[[nodiscard]] FString Where (const SAssetId& Id) const { return Where(View().Find(Id)); }
	[[nodiscard]] FString Where (FStringView Path) const { return Where(View().FindByPath(Path)); }

	[[nodiscard]] FString Where (std::optional<SRecordId> Record) const
	{
		SAssetData data;
		SAssetData owner;
		if (!Record.has_value() || !View().GetRecord(*Record, data)
			|| !View().GetRecord(View().GetOwner(*Record), owner))
		{
			return "nothing";
		}
		return Record->IsSubEntry() ? FString::Format("{}#{}", owner.MountPath, data.Name) : owner.MountPath;
	}

	// "Icon: /Project/Art/New.png (hint)" for each reference that the file declares, in the order of the fields.
	[[nodiscard]] FString EdgesOf (FStringView Relative) const
	{
		std::vector<FString> lines;
		const std::optional<SRecordId> record = View().FindByPath(P(Relative));
		if (record.has_value())
		{
			View().ForEachDependency(*record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
			{
				lines.push_back(FString::Format(
					"{}: {}{}", Edge.FieldPath, Where(Edge.To.IsValid() ? std::optional(Edge.To) : std::nullopt),
					Edge.bRedirected ? " (old)" : ""));
			});
		}
		std::ranges::sort(lines);
		return Join(lines);
	}

	// The codes of the file's own problems with a reference, "REF005 REF006".
	[[nodiscard]] FString CodesOf (FStringView Relative) const
	{
		std::vector<FString> codes;
		if (const std::optional<SRecordId> record = View().FindByPath(P(Relative)))
		{
			View().ForEachDiagnostic(
				*record,
				[&codes] (const SDiagnostic& Problem) { codes.push_back(FormatDiagnosticCode(Problem.Code)); });
		}
		std::ranges::sort(codes);
		return Join(codes);
	}

	[[nodiscard]] uint32 CountProblems (uint32 ProblemCode) const
	{
		uint32 count = 0u;
		View().ForEachProblem([&] (FStringView, EProblemSource, const SDiagnostic& Problem)
		{
			count += Problem.Code == ProblemCode ? 1u : 0u;
		});
		return count;
	}

	// ---- Commands ----

	[[nodiscard]] PlanContext_H MakeContext (const CRegistryView& InView, const CAssetWriter& Writer) const
	{
		PlanContext_H context;
		context.View = &InView;
		context.Mounts = Writer.GetMounts();
		context.Rules = &Registry->GetRules();
		context.Writer = &Writer;
		context.CodeUses = Code->GetSnapshot();
		for (const CDataDocument* document : Documents->GetDocuments())
		{
			if (document->IsDirty())
			{
				context.DirtyDocuments.push_back(document->GetMountPath());
			}
		}
		return context;
	}

	static bool RunPlanner (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
	{
		switch (Command.Kind)
		{
			case AssetCommandKind_E::Consolidate: return PlanConsolidate(Context, Command, Out);
			case AssetCommandKind_E::ReplaceReferences: return PlanReplaceReferences(Context, Command, Out);
			case AssetCommandKind_E::RefreshReferences: return PlanRefreshReferences(Context, Command, Out);
			case AssetCommandKind_E::PruneAliases: return PlanPruneAliases(Context, Command, Out);
			case AssetCommandKind_E::ExtractMaterials: return PlanExtractMaterials(Context, Command, Out);
			case AssetCommandKind_E::ConfirmRename: return PlanConfirmRename(Context, Command, Out);
			default: return false;
		}
	}

	// The plan of Command, which the runner makes as the planner does. It writes nothing.
	AssetCommandPlan_D Plan (const SAssetCommand& Command, bool bExpected = true)
	{
		const Files_T before = Capture();
		AssetCommandPlan_D plan;
		const bool bPlanned = RunPlanner(MakeContext(View(), *Repairs().GetWriterOf(ProjectMountId)), Command, plan);
		EXPECT_EQ(bPlanned, bExpected) << DescribeRefusals(plan).CStr() << " / " << DescribeChoices(plan).CStr();
		if (!plan.Refusals.empty())
		{
			EXPECT_FALSE(bPlanned);
		}
		const uint64 ticket = Commands->RequestPlan(Command);
		(void)Commands->WaitFor(ticket);
		const AssetCommandPlan_D* const shown = Commands->GetPlan(ticket);
		EXPECT_NE(shown, nullptr);
		if (!bPlanned)
		{
			plan.Op.Steps.clear();   // whoever is shown the plan sees none
		}
		EXPECT_EQ(shown != nullptr ? DescribePlan(*shown) : FString(), DescribePlan(plan));
		EXPECT_EQ(ChangesSince(before), "") << "a plan writes nothing";
		return plan;
	}

	AssetCommandOutcome_D Run (
		const SAssetCommand& Command,
		std::optional<AssetCommandState_E> Expected = AssetCommandState_E::Applied)
	{
		return End(Commands->Submit(Command), Expected);
	}

	// What became of the ticket.
	AssetCommandOutcome_D End (
		uint64 Ticket,
		std::optional<AssetCommandState_E> Expected = AssetCommandState_E::Applied)
	{
		AssetCommandOutcome_D outcome = Commands->WaitFor(Ticket);
		EXPECT_EQ(outcome.State, Expected.value_or(outcome.State))
			<< outcome.Text.CStr() << " / " << DescribeProblems(outcome.Problems).CStr();
		Settle();
		return outcome;
	}

	// Takes the last command back, does it again and takes it back once more: each time every byte is what it was then.
	void Undo ()
	{
		const Files_T after = Capture();
		(void)End(Commands->Undo());
		const Files_T before = Capture();
		(void)End(Commands->Redo());
		EXPECT_EQ(ChangesSince(after), "") << "done again";
		(void)End(Commands->Undo());
		EXPECT_EQ(ChangesSince(before), "") << "taken back again";
	}

	// ---- Open documents ----

	virtual const CMountTable* GetMounts () override { return &Registry->GetMounts(); }

	virtual SDocumentWriteAccess GetWriteAccess (FStringView) override
	{
		return { Repairs().GetWriterOf(ProjectMountId), {} };
	}

	// Gives a field of the document at Relative a value, and does not save it.
	void Edit (FStringView Relative, FStringView Field, FStringView Value)
	{
		SAssetData data;
		ASSERT_TRUE(View().GetRecord(View().FindByPath(P(Relative)).value_or(SRecordId {}), data));
		SDiagnostic problem;
		ASSERT_NE(Documents->Open(data.Id, data.MountPath, &problem), nullptr) << problem.Message.CStr();
		SAssetCommand command;
		command.Target = data.Id;
		command.Edit.FieldPath = FString(Field);
		ASSERT_TRUE(reflect::ParseYaml(Value, command.Edit.Value));
		(void)End(Commands->Submit(std::move(command)));
		ASSERT_TRUE(Documents->Find(data.Id)->IsDirty());
	}

	// ---- Building ----

	[[nodiscard]] CBuildService& Builds ()
	{
		if (Service == nullptr)
		{
			FString error;
			EXPECT_TRUE(Ddc.Open(Tree.Tree.Root / "DDC", &error)) << error.CStr();
			Chunks = std::make_unique<CDdcChunkSource>(Ddc.GetRoot());
			SBuildServiceDesc desc;
			desc.Ddc = &Ddc;
			desc.Registry = Registry.get();
			desc.Pool = &Pool;
			desc.ChunkSource = Chunks.get();
			desc.Heap = &Heap;
			desc.Target = ETarget::Win64_D3D12;
			Service = CreateBuildService(desc, &error);
			EXPECT_NE(Service, nullptr) << error.CStr();
		}
		return *Service;
	}

	// Builds what is at Path; why it does not, else empty.
	[[nodiscard]] FString Build (FStringView Path)
	{
		SAssetData data;
		const std::optional<SRecordId> record = View().FindByPath(Path);
		if (!record.has_value() || !View().GetRecord(*record, data))
		{
			return "no asset is there";
		}
		const EEnsureResult result = Builds().EnsureNow(data.Id64, EBuildPriority::Escalated, EBuildCheck::None, 60.0);
		FString why;
		(void)Builds().GetFailure(data.Id64, why);
		return result == EEnsureResult::Ready ? FString() : FString::Format("does not build: {}", why);
	}

	// The built bytes of what is at Path, all of its chunks.
	[[nodiscard]] std::vector<std::vector<uint8>> ValuesOf (FStringView Path)
	{
		EXPECT_EQ(Build(Path), "") << FString(Path).CStr();
		SAssetData data;
		std::vector<std::vector<uint8>> values;
		(void)View().GetRecord(View().FindByPath(Path).value_or(SRecordId {}), data);
		for (const SDdcValueLocation& location :
			Builds().GetLocations(data.Id64).value_or(std::vector<SDdcValueLocation> {}))
		{
			values.push_back(test::models::ReadDdcValue(Ddc.GetRoot(), location).value_or(std::vector<uint8> {}));
		}
		return values;
	}

	test::CScopedTestTypes Types {
		test::TypeDescOf<AmmoRow_D>(), test::TypeDescOf<Gun_D>()
	};
	test::rules::CRulesTree Tree;
	std::filesystem::path Trash;
	test::CRecordingVcsProvider Vcs;
	jobs::CWorkerPool Pool;
	SLifecycleDesc Lifecycle;
	CDerivedDataCache Ddc;
	CAssetHeap Heap;
	std::unique_ptr<CAssetRegistry> Registry;
	std::unique_ptr<CDdcChunkSource> Chunks;
	std::unique_ptr<CBuildService> Service;
	std::unique_ptr<CDocumentSet> Documents;
	std::unique_ptr<CodeUses_T> Code;
	std::unique_ptr<AssetCommands_T> Commands;
	uint64 Now = 0u;
	bool bOwnsEngine = false;   // before Open: this process writes the engine's files too

private:
	static jobs::SWorkerPoolDesc MakePoolDesc ()
	{
		jobs::SWorkerPoolDesc desc;
		desc.ThreadCount = 4u;
		desc.Name = "Reference Commands Test";
		return desc;
	}
};


// The refusals of Command, which writes nothing: not as a plan, not when it is run.
inline FString RefusalOf (ReferenceWorld_T& World, const SAssetCommand& Command)
{
	const AssetCommandPlan_D plan = World.Plan(Command, false);
	const Files_T before = World.Capture();
	const AssetCommandOutcome_D outcome = World.Run(Command, AssetCommandState_E::Refused);
	EXPECT_EQ(World.ChangesSince(before), "");
	EXPECT_EQ(DescribeProblems(outcome.Problems), DescribeRefusals(plan));
	return World.Shorten(DescribeRefusals(plan));
}

inline FString RefTo (FStringView Guid, FStringView Path = {}, FStringView Rest = {})
{
	return Path.IsEmpty()
		? FString::Format("{{ $asset: {}{} }}", Guid, Rest)
		: FString::Format("{{ $asset: {}{}, path: {} }}", Guid, Rest, Path);
}

// ---------------- What a project has ----------------

// Two pictures; the first took over another once and was at another path. Four guns, each finding it in another way.
inline void WritePictures (const ReferenceWorld_T& World)
{
	World.WritePng(
		"Арт/Стара.png", kGuidB, 10u,
		FString::Format("Aliases:\n  - {}\nFormerPaths:\n  - /Project/Арт/Давня.png\n", kOldGuid));
	World.WritePng("Арт/Нова.png", kGuidA, 90u);
	World.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Icon: {}\n", RefTo(kGuidB, "/Project/Арт/Стара.png")));
	World.WriteGun("Зброя/Спис.frt", kGuidD, FString::Format("Icon: {}\n", RefTo(kOldGuid)));
	World.WriteGun("Зброя/Меч.frt", kGuidE, "Icon: /Project/Арт/Стара.png\nMore:\n  - /Project/Арт/Давня.png\n");
}

// A model that has two of its materials in files, each based on what it was, and a third file that is based on the second.
inline void WriteExtracted (const ReferenceWorld_T& World)
{
	const auto write = [&World] (FStringView Relative, FStringView Guid, const FString& Base)
	{
		World.Write(Relative, FString::Format("$type: frt.Material\n$version: 4\nbase: {}\n", Base), Guid);
	};
	write("Арт/Дуб.frt", kGuidB, RefTo(kGuidD, "/Project/Арт/Щит.gltf", ", sub: \"material:Дерево\""));
	write("Арт/Сосна.frt", kGuidC, RefTo(kGuidD, "/Project/Арт/Щит.gltf", ", sub: \"material:Залізо\""));
	write("Арт/Ялина.frt", kGuidE, RefTo(kGuidC, "/Project/Арт/Сосна.frt"));
	World.WriteModel(
		"Арт/Щит.gltf", kGuidD, { "Дерево", "Залізо" },
		FString::Format(
			"SubAssets:\n  Remap:\n    \"material:Дерево\": {}\n    \"material:Залізо\": {}\n",
			RefTo(kGuidB, "/Project/Арт/Дуб.frt"), RefTo(kGuidC, "/Project/Арт/Сосна.frt")));
}

// References that say what was: a former GUID, an old path, a row by its former key.
inline void WriteStale (const ReferenceWorld_T& World)
{
	World.WritePng("Арт/Нова.png", kGuidA, 90u, FString::Format("Aliases:\n  - {}\n", kOldGuid));
	World.WriteTable(
		"Дані/Набої.frt", kGuidB,
		FString::Format("  Crossbow: {{ $id: ${:016x} }}\n  Rifle: {{}}\n", MakeRowId("Bow")));
	World.WriteGun(
		"Зброя/Лук.frt", kGuidC,
		FString::Format(
			"Icon: {}\nAmmo: {}\nMore:\n  - {}\n", RefTo(kOldGuid, "/Project/Арт/Стара.png"),
			RefTo(kGuidB, {}, ", row: Bow"), RefTo(kGuidA, "/Project/Арт/Давня.png")));
	World.WriteGun("Окремо/Меч.frt", kGuidD, FString::Format("Icon: {}\n", RefTo(kOldGuid)));
	World.WriteGun("Окремо/Спис.frt", kGuidE, FString::Format("Icon: {}\n", RefTo(kGuidA, "/Project/Арт/Нова.png")));
}

// Whether the ledger leads Old to New.
[[nodiscard]] inline bool HasLine (
	const ReferenceWorld_T& World,
	const SAssetId& Old,
	const SAssetId& New,
	FStringView OldName = {})
{
	SIdLedger ledger;
	SDiagnostic error;
	const std::optional<FString> text = platform::ReadFileText(World.GetLedger());
	EXPECT_TRUE(!text.has_value() || ParseIdLedger(*text, ledger, &error)) << error.Message.CStr();
	return std::ranges::any_of(ledger.Entries, [&] (const SIdLedgerEntry& Entry)
	{
		return Entry.Retired == Old && Entry.RetiredName == OldName && Entry.Canonical == New;
	});
}

inline SAssetCommand MakeExtract (std::initializer_list<FStringView> Labels, FStringView To = {})
{
	SAssetCommand command = MakeCommand(AssetCommandKind_E::ExtractMaterials, {});
	for (const FStringView label : Labels)
	{
		command.Items.push_back(MakeItem(IdOf(kGuidA, label), {}, {}, To));
	}
	return command;
}


// A command of each kind, and what it is about.
struct Case_D
{
	const char* Name;
	const char* Text;   // as the menu names it
	const char* Done;   // and the status line, once it is done
	std::function<void(const ReferenceWorld_T&)> Write;
	SAssetCommand Command;
};


inline std::vector<Case_D> MakeCases ()
{
	std::vector<Case_D> cases;
	cases.push_back({
		"consolidate", "Replace and delete Стара.png", "Replaced and deleted Стара.png.", &WritePictures,
		MakeConsolidate(kGuidB, kGuidA)
	});
	cases.push_back({
		"replace", "Replace the references",
		"Replaced the references. Note: What cannot be changed still refers to it: '/Project/Зброя/Меч.frt'.",
		[] (const ReferenceWorld_T& World)
		{
			WritePictures(World);
			World.WriteGun("Зброя/Лук2.frt", kGuidF, FString::Format("Icon: {}\n", RefTo(kGuidB)));
		}, MakeReplace(IdOf(kGuidB), IdOf(kGuidA), true)
	});
	cases.push_back({
		"refresh", "Refresh the references of Project", "Refreshed the references of Project.", &WriteStale,
		MakeRefresh()
	});
	cases.push_back({
		"prune", "Remove the aliases", "Removed the aliases.", [] (const ReferenceWorld_T& World)
	{
		World.WritePng("Арт/Нова.png", kGuidA, 90u, FString::Format("Aliases:\n  - {}\n", kOldGuid));
	},
		MakePrune(kGuidA)
	});
	cases.push_back({
		"extract", "Extract 2 materials", "Extracted 2 materials.",
		[] (const ReferenceWorld_T& World) { World.WriteModel("Арт/Щит.gltf", kGuidA, { "Дерево", "Залізо" }); },
		MakeExtract({ "material:Дерево", "material:Залізо" })
	});
	cases.push_back({
		"confirm", "Confirm the rename of row:Crossbow to row:Arbalest",
		"Confirmed the rename of row:Crossbow to row:Arbalest.",
		[] (const ReferenceWorld_T& World)
		{
			World.WriteCsv(
				"Дані/Ціни.csv", kGuidA, "Name,Damage\nArbalest,3\n",
				"SubAssets:\n  Renamed:\n    \"row:Crossbow\": \"row:Bow\"\n");
			World.WriteGun("Зброя/Меч.frt", kGuidD, FString::Format("Ammo: {}\n", RefTo(kGuidA, {}, ", row: Crossbow")));
		}, MakeConfirm(kGuidA, "row:Crossbow", "row:Arbalest")
	});
	return cases;
}
}
#endif
