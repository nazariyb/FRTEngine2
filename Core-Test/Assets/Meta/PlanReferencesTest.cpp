// The commands that change what refers to what (Assets/Meta/PlanReferences.cpp, design §4.6, §12.6): consolidate, replace
// references, refresh references, prune aliases, extract materials, confirm a rename; each planned over a real registry's view and
// run through the queue of CAssetRepairs, as the runner does it. Invariants:
// - a plan writes nothing, and a refusal comes before the first write and names what is in the way;
// - nothing goes before the source code has been read, since it may name what would go;
// - after a consolidation whatever found the asset that went finds the other one, by every GUID, path and name it had, its rows
//   and sub-assets too, and also when that one is consolidated in its turn; no referrer is written;
// - a replaced reference leads to the new asset in every file that could be written, and those that cannot be are named;
// - a refresh changes no file that says nothing old, none of this repository's own, and a second one changes nothing;
// - an alias goes only while nothing says it, and nothing that cannot be read may say it; with Safety.IdLedger on, the ledger has
//   it before the meta loses it, META010 stays silent, and no undo takes a line out of the ledger;
// - an extracted material is what the model's own was, bit for bit, and a second extraction changes nothing;
// - a confirmed rename heals REF005 and a key of a CSV table (REF006), and what the meta says of the part goes along;
// - every one of them ends whole after a stop at any of its steps, a file that somebody saved after the plan is not trashed, and
//   an undo gives back every byte: of one, and of any row of them (Random, seeded; FRT_RANDOM_REFERENCES sets the rounds).
#include <gtest/gtest.h>

#include "BuildConfig.h"
#include "TestCommon.h"
#include "TestProcess.h"

#if FRT_WITH_DEV_TOOLS
#include <algorithm>
#include <atomic>
#include <fcntl.h>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <io.h>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <share.h>
#include <sys/stat.h>
#include <system_error>
#include <utility>
#include <vector>

#include "../../../Templates/Blank/Source/BlankData.h"
#include "../Rules/RulesTestUtils.h"
#include "Assets/Builders/ModelBuildTestSupport.h"
#include "Assets/DccFixtures.h"
#include "Assets/Vcs/RecordingVcsProvider.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRef.h"
#include "Assets/AssetRegistry.h"
#include "Assets/DerivedDataCache.h"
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
#include "EnginePaths.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/ReflectMacros.h"

using namespace frt;
using namespace frt::assets;


namespace frt::test::plan_references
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


FRT_DECLARE_TYPE(frt::test::plan_references::AmmoRow_D, "RefPlan.AmmoRow");
FRT_DECLARE_TYPE(frt::test::plan_references::Gun_D, "RefPlan.Gun");

FRT_REFLECT_STRUCT(frt::test::plan_references::AmmoRow_D, meta::TableRow)
	FRT_FIELD(Damage)
	FRT_FIELD(Icon)
	FRT_FIELD(Next)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::plan_references::Gun_D, meta::Primary("PlanGun"))
	FRT_FIELD(Icon)
	FRT_FIELD(Look)
	FRT_FIELD(Ammo)
	FRT_FIELD(Next)
	FRT_FIELD(Needs)
	FRT_FIELD(More)
FRT_REFLECT_END()


namespace frt::assets
{
// The making of an operation that takes a redirect away calls it (PlanReferences.cpp).
FRT_CORE_API bool KeepRetiredIds (
	const PlanContext_H& Context,
	const SAssetCommand& Command,
	std::vector<SDiagnostic>& OutProblems);
}


namespace
{
constexpr FStringLiteral kGuidA = "a0000000000040008000000000000001";
constexpr FStringLiteral kGuidB = "b0000000000040008000000000000002";
constexpr FStringLiteral kGuidC = "c0000000000040008000000000000003";
constexpr FStringLiteral kGuidD = "d0000000000040008000000000000004";
constexpr FStringLiteral kGuidE = "e0000000000040008000000000000005";
constexpr FStringLiteral kGuidF = "f0000000000040008000000000000006";
constexpr FStringLiteral kOldGuid = "0a000000000040008000000000000007";
constexpr FStringLiteral kOlderGuid = "0b000000000040008000000000000008";

SAssetId IdOf (FStringView Guid, FStringView Label = {})
{
	return SAssetId { SGuid::Parse(Guid).value_or(SGuid {}), Label.IsEmpty() ? 0u : MakeSubId(Label) };
}

FString P (FStringView Relative)
{
	return FString::Format("/Project/{}", Relative);
}

SAssetCommand MakeCommand (AssetCommandKind_E Kind, std::vector<AssetCommandItem_D> Items)
{
	SAssetCommand command;
	command.Kind = Kind;
	command.Items = std::move(Items);
	return command;
}

AssetCommandItem_D MakeItem (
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

SAssetCommand MakeConsolidate (FStringView Gone, FStringView Taker)
{
	return MakeCommand(AssetCommandKind_E::Consolidate, { MakeItem(IdOf(Gone), IdOf(Taker)) });
}

SAssetCommand MakeReplace (const SAssetId& Old, const SAssetId& New, bool bSkip = false)
{
	SAssetCommand command = MakeCommand(AssetCommandKind_E::ReplaceReferences, { MakeItem(Old, New) });
	command.Options.bSkipUnwritable = bSkip;
	return command;
}

SAssetCommand MakeRefresh (FStringView Scope = "/Project", bool bHintsOnly = false)
{
	SAssetCommand command = MakeCommand(AssetCommandKind_E::RefreshReferences, { MakeItem({}, {}, Scope) });
	command.Options.bHintsOnly = bHintsOnly;
	return command;
}

SAssetCommand MakePrune (FStringView Asset, FStringView Alias = {})
{
	return MakeCommand(AssetCommandKind_E::PruneAliases, { MakeItem(IdOf(Asset), {}, Alias) });
}

SAssetCommand MakeConfirm (FStringView File, FStringView Old = {}, FStringView New = {})
{
	return MakeCommand(AssetCommandKind_E::ConfirmRename, { MakeItem(IdOf(File), {}, Old, New) });
}

FString Join (const std::vector<FString>& Lines)
{
	FString text;
	for (const FString& line : Lines)
	{
		text += text.IsEmpty() ? "" : " | ";
		text += line;
	}
	return text;
}

FString DescribeRefusals (const AssetCommandPlan_D& Plan)
{
	std::vector<FString> lines;
	for (const SDiagnostic& problem : Plan.Refusals)
	{
		lines.push_back(problem.Message);
	}
	return Join(lines);
}

// "subject -> proposed [candidates] (refusal)" of each line.
FString DescribeChoices (const AssetCommandPlan_D& Plan)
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

using Files_T = std::map<FString, FString>;   // relative to the project: the bytes


class ReferenceWorld_T
{
public:
	explicit ReferenceWorld_T (FStringView Name)
		: Tree(Name)
		, Pool(MakePoolDesc())
		, CodeUses(std::make_shared<const std::vector<CodeUse_D>>())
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

	// "changed Art/A.png | gone B.frt | new C.frt"; empty: every file is as it was.
	[[nodiscard]] FString ChangesSince (const Files_T& Before) const
	{
		const Files_T now = Capture();
		std::vector<FString> lines;
		for (const auto& [path, bytes] : Before)
		{
			const auto found = now.find(path);
			if (found == now.end() || found->second != bytes)
			{
				lines.push_back(FString::Format("{} {}", found == now.end() ? "gone" : "changed", path));
			}
		}
		for (const auto& [path, bytes] : now)
		{
			if (!Before.contains(path))
			{
				lines.push_back(FString::Format("new {}", path));
			}
		}
		return Join(lines);
	}

	[[nodiscard]] std::filesystem::path GetLedger () const { return GetIdLedgerPath(Tree.Tree.ProjectDir()); }

	// ---- The registry ----

	// bIdLedger: Safety.IdLedger of the project.
	void Open (bool bIdLedger = false)
	{
		Tree.WriteProjectRules(FString::Format(
			"FormatVersion: 1\nSafety:\n  IdLedger: {}\nRules:\n  - {{ Match: \"**/*.csv\", Importer: DataTable.Csv }}\n",
			bIdLedger ? "true" : "false"));
		Lifecycle.Providers = { { ProjectMountId, &Vcs } };
		Lifecycle.ProjectSalt = "Reference";
		Lifecycle.bRepairs = true;
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(Tree.Resolve());
		desc.Pool = &Pool;
		desc.bWriter = true;
		desc.bLoadSnapshots = false;
		desc.bSnapshotAtShutDown = false;
		desc.Lifecycle = &Lifecycle;
		Registry = std::make_unique<CAssetRegistry>(desc);
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
		Now = GetLifecycleNowMs();
		Settle();
	}

	void Close ()
	{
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

	[[nodiscard]] uint32 CountProblems (uint32 Code) const
	{
		uint32 count = 0u;
		View().ForEachProblem([&] (FStringView, EProblemSource, const SDiagnostic& Problem)
		{
			count += Problem.Code == Code ? 1u : 0u;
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
		context.CodeUses = CodeUses;
		context.DirtyDocuments = DirtyDocuments;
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

	// The plan as a dialog shows it. It writes nothing.
	AssetCommandPlan_D Plan (const SAssetCommand& Command, bool bExpected = true)
	{
		const Files_T before = Capture();
		AssetCommandPlan_D plan;
		const bool bPlanned = RunPlanner(MakeContext(View(), *Repairs().GetWriterOf(ProjectMountId)), Command, plan);
		EXPECT_EQ(bPlanned, bExpected) << DescribeRefusals(plan).CStr() << " / " << DescribeChoices(plan).CStr();
		EXPECT_EQ(ChangesSince(before), "") << "a plan writes nothing";
		if (!plan.Refusals.empty())
		{
			EXPECT_FALSE(bPlanned);
		}
		return plan;
	}

	// The command as the runner runs it: planned again on the worker that is to run it.
	AssetOpOutcome_D Run (
		const SAssetCommand& Command,
		std::optional<AssetOpState_E> Expected = AssetOpState_E::Applied)
	{
		AssetOpRequest_D request;
		request.Make = [this, &Command] (
			const CAssetWriter& Writer,
			const CRegistryView& InView,
			SAssetOp& OutOp,
			std::vector<SDiagnostic>& OutProblems)
		{
			const PlanContext_H context = MakeContext(InView, Writer);
			AssetCommandPlan_D plan;
			if (!RunPlanner(context, Command, plan)
				|| (Command.Kind == AssetCommandKind_E::PruneAliases
					&& !KeepRetiredIds(context, Command, plan.Refusals)))
			{
				OutProblems = std::move(plan.Refusals);
				return false;
			}
			OutOp = std::move(plan.Op);
			HashSteps(OutOp);
			return true;
		};
		return RunRequest(std::move(request), Expected);
	}

	AssetOpOutcome_D Undo (
		const AssetOpOutcome_D& Done,
		std::optional<AssetOpState_E> Expected = AssetOpState_E::Applied)
	{
		EXPECT_EQ(Done.Inverses.size(), 1u) << Done.WhyNoInverse.CStr();
		AssetOpRequest_D request;
		request.Op = !Done.Inverses.empty() ? Done.Inverses.front() : SAssetOp();
		return RunRequest(std::move(request), Expected);
	}

	AssetOpOutcome_D RunRequest (AssetOpRequest_D Request, std::optional<AssetOpState_E> Expected)
	{
		// One that is left unfinished is told of again when it is finished, long after this call.
		const auto told = std::make_shared<std::vector<AssetOpOutcome_D>>();
		Told = told;
		Request.Mount = ProjectMountId;
		Request.OnDone = [told] (const AssetOpOutcome_D& Outcome) { told->push_back(Outcome); };
		Repairs().SubmitOp(std::move(Request));
		EXPECT_TRUE(Repairs().WaitForOps(60.0));
		EXPECT_EQ(told->size(), 1u);
		FString problems;
		const AssetOpOutcome_D outcome = !told->empty() ? told->front() : AssetOpOutcome_D();
		for (const SDiagnostic& problem : outcome.Problems)
		{
			problems += FString::Format("{}\n", problem.Message);
		}
		EXPECT_EQ(outcome.State, Expected.value_or(outcome.State)) << problems.CStr();
		Settle();
		return outcome;
	}

	// The hash of each file that goes, where the plan did not know it: what the runner does before it hands an op over.
	void HashSteps (SAssetOp& Op) const
	{
		for (SAssetOpStep& step : Op.Steps)
		{
			if (step.Kind == EAssetOpStep::Trash && !step.Hash.IsValid())
			{
				++Hashed;
				const std::optional<std::vector<uint8>> bytes =
					platform::ReadFileBytes(Abs(step.Path.View().RightChop(FStringView("/Project/").Len())));
				step.Hash = bytes.has_value() ? hash::HashContent(*bytes) : hash::SContentHash {};
			}
		}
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
		test::TypeDescOf<test::plan_references::AmmoRow_D>(), test::TypeDescOf<test::plan_references::Gun_D>()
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
	std::shared_ptr<const std::vector<CodeUse_D>> CodeUses;
	std::vector<FString> DirtyDocuments;                   // open in an editor and not saved
	std::shared_ptr<std::vector<AssetOpOutcome_D>> Told;   // of the last request
	uint64 Now = 0u;
	mutable std::atomic<uint32> Hashed = 0u;   // files that no plan had the hash of

private:
	static jobs::SWorkerPoolDesc MakePoolDesc ()
	{
		jobs::SWorkerPoolDesc desc;
		desc.ThreadCount = 4u;
		desc.Name = "Reference Commands Test";
		return desc;
	}
};


// A use of FRT_ASSET in the project's code that leads to Target.
CodeUse_D MakeCodeUse (const SAssetId& Target, FStringView Path, uint32 Line = 41u)
{
	CodeUse_D use;
	use.File = "P:/Game/Source/Гра.cpp";
	use.Line = Line;
	use.Column = 7u;
	use.Form = CodeUseForm_E::GuidAndPath;
	use.Guid = Target.Guid;
	use.Path = FString(Path);
	use.Resolved = Target;
	return use;
}

// The refusals of Command, which writes nothing: not as a plan, not when it is run.
FString RefusalOf (ReferenceWorld_T& World, const SAssetCommand& Command)
{
	const AssetCommandPlan_D plan = World.Plan(Command, false);
	const Files_T before = World.Capture();
	(void)World.Run(Command, AssetOpState_E::Refused);
	EXPECT_EQ(World.ChangesSince(before), "");
	return DescribeRefusals(plan);
}

FString RefTo (FStringView Guid, FStringView Path = {}, FStringView Rest = {})
{
	return Path.IsEmpty()
		? FString::Format("{{ $asset: {}{} }}", Guid, Rest)
		: FString::Format("{{ $asset: {}{}, path: {} }}", Guid, Rest, Path);
}


// ---------------- Consolidate ----------------

// Two pictures; the first took over another once and was at another path. Four guns, each finding it in another way.
void WritePictures (const ReferenceWorld_T& World)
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
void WriteExtracted (const ReferenceWorld_T& World)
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
}


TEST(ConsolidateTest, WhateverFoundTheAssetThatGoesFindsTheOtherAndNoReferrerIsWritten)
{
	ReferenceWorld_T world("Заміна");
	WritePictures(world);
	world.Open();
	const Files_T before = world.Capture();
	const SAssetCommand command = MakeConsolidate(kGuidB, kGuidA);

	const AssetCommandPlan_D plan = world.Plan(command);
	ASSERT_EQ(plan.Uses.size(), 4u);
	EXPECT_EQ(plan.Uses[0].UserPath, "/Project/Зброя/Лук.frt");
	EXPECT_EQ(plan.Uses[0].Kind, AssetUseKind_E::Reference);
	EXPECT_EQ(plan.Uses[0].Where, "Icon");
	EXPECT_EQ(plan.Uses[1].Kind, AssetUseKind_E::Path) << "the sword says a path";
	EXPECT_TRUE(plan.Choices.empty());
	EXPECT_TRUE(plan.LeftBehind.empty()) << Join(plan.LeftBehind).CStr();

	const AssetOpOutcome_D done = world.Run(command);
	for (const FStringView guid : { FStringView(kGuidB), FStringView(kOldGuid), FStringView(kGuidA) })
	{
		EXPECT_EQ(world.Where(IdOf(guid)), "/Project/Арт/Нова.png") << FString(guid).CStr();
	}
	EXPECT_EQ(world.Where("/Project/Арт/Стара.png"), "/Project/Арт/Нова.png");
	EXPECT_EQ(world.Where("/Project/Арт/Давня.png"), "/Project/Арт/Нова.png");
	EXPECT_EQ(world.EdgesOf("Зброя/Спис.frt"), "Icon: /Project/Арт/Нова.png (old)");
	EXPECT_EQ(
		world.EdgesOf("Зброя/Меч.frt"), "Icon: /Project/Арт/Нова.png (old) | More.0: /Project/Арт/Нова.png (old)");

	const Files_T after = world.Capture();
	EXPECT_FALSE(world.Exists("Арт/Стара.png"));
	EXPECT_FALSE(world.Exists("Арт/Стара.png.meta"));
	for (const auto& [path, bytes] : before)
	{
		if (path.Contains(".frt"))
		{
			EXPECT_EQ(after.at(path), bytes) << path.CStr() << ": no referrer is written";
		}
	}
	(void)world.Undo(done);
	EXPECT_EQ(world.ChangesSince(before), "");
	EXPECT_EQ(world.Where(IdOf(kOldGuid)), "/Project/Арт/Стара.png");
}

// B into A, then A into C: B's rows are C's. Fails when only the GUID of the one that goes is handed on, not its Aliases.
TEST(ConsolidateTest, AChainHandsOnEveryIdOfTheFirstWithItsRowsAndPaths)
{
	ReferenceWorld_T world("Ланцюг");
	world.WriteTable("Дані/Перша.frt", kGuidB, "  Rifle: { Damage: 1 }\n  Bow: { Damage: 2 }\n");
	world.WriteTable("Дані/Друга.frt", kGuidA, "  Rifle: { Damage: 3 }\n  Bow: { Damage: 4 }\n");
	world.WriteTable("Дані/Третя.frt", kGuidC, "  Rifle: { Damage: 5 }\n  Bow: { Damage: 6 }\n");
	world.WriteGun("Зброя/Лук.frt", kGuidD, FString::Format("Ammo: {}\n", RefTo(kGuidB, {}, ", row: Bow")));
	world.WriteGun("Зброя/Меч.frt", kGuidE, "Ammo: \"DataTable:Перша#Rifle\"\n");
	world.Open();
	const Files_T before = world.Capture();

	for (const SAssetOpStep& step : world.Plan(MakeConsolidate(kGuidB, kGuidA)).Op.Steps)
	{
		const std::optional<std::vector<uint8>> bytes =
			platform::ReadFileBytes(world.Abs(step.Path.View().RightChop(FStringView("/Project/").Len())));
		ASSERT_TRUE(bytes.has_value());
		EXPECT_EQ(step.Kind == EAssetOpStep::Trash ? step.Hash : step.PriorHash, hash::HashContent(*bytes))
			<< step.Path.CStr() << ": the step says which file it means";
	}
	const AssetOpOutcome_D first = world.Run(MakeConsolidate(kGuidB, kGuidA));
	const AssetOpOutcome_D second = world.Run(MakeConsolidate(kGuidA, kGuidC));
	EXPECT_EQ(world.Where(IdOf(kGuidB)), "/Project/Дані/Третя.frt");
	EXPECT_EQ(world.Where(IdOf(kGuidB, "row:Bow")), "/Project/Дані/Третя.frt#Bow");
	EXPECT_EQ(world.Where(IdOf(kGuidA, "row:Rifle")), "/Project/Дані/Третя.frt#Rifle");
	EXPECT_EQ(world.Where("/Project/Дані/Перша.frt#Rifle"), "/Project/Дані/Третя.frt#Rifle");
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Ammo: /Project/Дані/Третя.frt#Bow (old)");
	EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Ammo: /Project/Дані/Третя.frt#Rifle (old)");

	const SAssetMeta meta = world.ReadMeta("Дані/Третя.frt");
	EXPECT_EQ(meta.Aliases.size(), 2u);
	EXPECT_EQ(meta.FormerPaths.size(), 2u);
	EXPECT_EQ(meta.FormerNames.size(), 2u);
	(void)world.Undo(second);
	(void)world.Undo(first);
	EXPECT_EQ(world.ChangesSince(before), "");
}

TEST(ConsolidateTest, TheNameOfAPrimaryAssetFindsTheOneThatTookItsPlace)
{
	ReferenceWorld_T world("Назва");
	world.WriteGun("Зброя/Лук.frt", kGuidB, {}, "FormerNames:\n  - Дуга\n  - Спис\n");
	world.WriteGun("Зброя/Арбалет.frt", kGuidA, {});
	world.WriteGun("Зброя/Спис.frt", kGuidC, {});
	world.WriteGun("Зброя/Меч.frt", kGuidD, "Next: \"PlanGun:Лук\"\n");
	world.Open();
	const auto named = [&world] (FStringView Name) { return world.Where(world.View().FindPrimary("PlanGun", Name)); };
	ASSERT_EQ(named("Дуга"), "/Project/Зброя/Лук.frt");

	const AssetCommandPlan_D plan = world.Plan(MakeConsolidate(kGuidB, kGuidA));
	EXPECT_EQ(
		Join(plan.Notes),
		"The name 'PlanGun:Спис' is that of '/Project/Зброя/Спис.frt' now: it finds that asset, not "
		"'/Project/Зброя/Арбалет.frt' (NAME003).");
	(void)world.Run(MakeConsolidate(kGuidB, kGuidA));
	EXPECT_EQ(named("Лук"), "/Project/Зброя/Арбалет.frt");
	EXPECT_EQ(named("Дуга"), "/Project/Зброя/Арбалет.frt");
	EXPECT_EQ(named("Спис"), "/Project/Зброя/Спис.frt");
	EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Next: /Project/Зброя/Арбалет.frt (old)");
}

// The picture was renamed once, and the model still names its first file. Fails when FormerPaths are not handed on.
TEST(ConsolidateTest, AModelThatNamesAnOldFileOfTheOneThatWentStillBuilds)
{
	ReferenceWorld_T world("Модель");
	world.WritePng("Арт/Дошка.png", kGuidB, 10u, "FormerPaths:\n  - /Project/Арт/plank.png\n");
	world.WritePng("Арт/Нова.png", kGuidA, 90u);
	world.WriteModel("Арт/Щит.gltf", kGuidC, { "Дерево=plank.png" });
	world.Open();
	ASSERT_EQ(world.Build("/Project/Арт/Щит.gltf#material:Дерево"), "");

	(void)world.Run(MakeConsolidate(kGuidB, kGuidA));
	EXPECT_EQ(world.Where("/Project/Арт/plank.png"), "/Project/Арт/Нова.png");
	EXPECT_EQ(world.Build("/Project/Арт/Щит.gltf"), "");
	EXPECT_EQ(world.Build("/Project/Арт/Щит.gltf#material:Дерево"), "");
}

TEST(ConsolidateTest, SeveralAssetsGoIntoOneAtOnceAndWhatTheyAreReadWithStays)
{
	ReferenceWorld_T world("Кілька");
	world.WriteModel("Арт/Один.gltf", kGuidB, { "Дуб" });
	world.WriteModel("Арт/Другий.gltf", kGuidC, { "Дуб" });
	world.WriteModel("Арт/Новий.gltf", kGuidA, { "Дуб" });
	world.WriteGun(
		"Зброя/Лук.frt", kGuidD, FString::Format("Look: {}\n", RefTo(kGuidB, {}, ", sub: \"material:Дуб\"")));
	world.WriteGun(
		"Зброя/Меч.frt", kGuidE, FString::Format("Look: {}\n", RefTo(kGuidC, {}, ", sub: \"material:Дуб\"")));
	world.Open();
	const Files_T before = world.Capture();
	const SAssetCommand command = MakeCommand(
		AssetCommandKind_E::Consolidate,
		{ MakeItem(IdOf(kGuidB), IdOf(kGuidA)), MakeItem(IdOf(kGuidC), IdOf(kGuidA)) });
	EXPECT_EQ(Join(world.Plan(command).LeftBehind), "/Project/Арт/Др.bin | /Project/Арт/Од.bin");
	const AssetOpOutcome_D done = world.Run(command);
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Look: /Project/Арт/Новий.gltf#material:Дуб (old)");
	EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Look: /Project/Арт/Новий.gltf#material:Дуб (old)");
	EXPECT_TRUE(world.Exists("Арт/Од.bin"));
	(void)world.Undo(done);
	EXPECT_EQ(world.ChangesSince(before), "");
}

TEST(ConsolidateTest, WhatTheOtherHasNoCounterpartForRefusesItAndADifferentLabelDoesNot)
{
	ReferenceWorld_T world("Рядки");
	world.WriteTable(
		"Дані/Набої.frt", kGuidB, "  A: {}\n  B: {}\n  C: {}\n  D: {}\n  E: {}\n  F: {}\n  G: {}\n  Unused: {}\n");
	// `A` is called Alpha here, and has A's id.
	world.WriteTable("Дані/Інші.frt", kGuidA, FString::Format("  Alpha: {{ $id: ${:016x} }}\n", MakeRowId("A")));
	for (const FStringView row : { "A", "B", "C", "D", "E", "F", "G" })
	{
		world.WriteGun(
			FString::Format("Зброя/{}.frt", row), SGuid::NewRandom().ToString(),
			FString::Format("Ammo: {}\n", RefTo(kGuidB, {}, FString::Format(", row: {}", row))));
	}
	world.Open();
	EXPECT_EQ(
		RefusalOf(world, MakeConsolidate(kGuidB, kGuidA)),
		"'/Project/Дані/Інші.frt' has nothing for 'B' ('/Project/Зброя/B.frt' refers to it), 'C' ('/Project/Зброя/C.frt' "
		"refers to it), 'D' ('/Project/Зброя/D.frt' refers to it), 'E' ('/Project/Зброя/E.frt' refers to it), 'F' "
		"('/Project/Зброя/F.frt' refers to it) and 1 more");

	for (const FStringView row : { "B", "C", "D", "E", "F", "G" })
	{
		std::error_code ec;
		std::filesystem::remove(world.Abs(FString::Format("Зброя/{}.frt", row)), ec);
		std::filesystem::remove(world.Abs(FString::Format("Зброя/{}.frt.meta", row)), ec);
	}
	world.Scan();
	(void)world.Run(MakeConsolidate(kGuidB, kGuidA));
	EXPECT_EQ(world.EdgesOf("Зброя/A.frt"), "Ammo: /Project/Дані/Інші.frt#Alpha (old)");
}

// The gun that needs the missing row goes by the same command, so nobody is left who would not find it.
TEST(ConsolidateTest, WhatTheAssetsThatGoSayOfEachOtherIsNoReason)
{
	ReferenceWorld_T world("Разом");
	world.WriteTable("Дані/Набої.frt", kGuidB, "  Bow: {}\n");
	world.WriteTable("Дані/Інші.frt", kGuidA, "  Rifle: {}\n");
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Ammo: {}\n", RefTo(kGuidB, {}, ", row: Bow")));
	world.WriteGun("Зброя/Меч.frt", kGuidD, {});
	world.Open();
	EXPECT_EQ(
		RefusalOf(world, MakeConsolidate(kGuidB, kGuidA)),
		"'/Project/Дані/Інші.frt' has nothing for 'Bow' ('/Project/Зброя/Лук.frt' refers to it)");
	const Files_T before = world.Capture();
	const AssetOpOutcome_D done = world.Run(MakeCommand(
		AssetCommandKind_E::Consolidate,
		{ MakeItem(IdOf(kGuidB), IdOf(kGuidA)), MakeItem(IdOf(kGuidC), IdOf(kGuidD)) }));
	EXPECT_FALSE(world.Exists("Зброя/Лук.frt"));
	(void)world.Undo(done);
	EXPECT_EQ(world.ChangesSince(before), "");
}

TEST(ConsolidateTest, ACodeUseOfARowThatTheOtherLacksRefusesIt)
{
	ReferenceWorld_T world("Код");
	world.WriteTable("Дані/Набої.frt", kGuidB, "  Bow: {}\n");
	world.WriteTable("Дані/Інші.frt", kGuidA, "  Rifle: {}\n");
	world.Open();
	world.CodeUses = std::make_shared<const std::vector<CodeUse_D>>(
		std::vector { MakeCodeUse(IdOf(kGuidB, "row:Bow"), "/Project/Дані/Набої.frt#Bow") });
	EXPECT_EQ(
		RefusalOf(world, MakeConsolidate(kGuidB, kGuidA)),
		"'/Project/Дані/Інші.frt' has nothing for 'Bow' ('P:/Game/Source/Гра.cpp:41' refers to it)");
}

TEST(ConsolidateTest, ABrokenOrNewerMetaOfEitherRefusesItBeforeTheFirstWrite)
{
	for (const FStringView which : { "Арт/Стара.png", "Арт/Нова.png" })
	{
		for (const bool bNewer : { false, true })
		{
			SCOPED_TRACE(FString::Format("{} {}", which, bNewer ? "newer" : "broken").CStr());
			ReferenceWorld_T world("Зламана");
			WritePictures(world);
			world.Open();
			// Behind the registry's back: the plan reads what is there, not what was scanned.
			const FString meta = GetMetaPath(which);
			const FString text = world.Read(meta);
			world.Tree.WriteProjectContent(
				meta, bNewer ? text.Replace("FormatVersion: 1", "FormatVersion: 99") : text + "<<<<<<< HEAD\n");
			const FString refusal = RefusalOf(world, MakeConsolidate(kGuidB, kGuidA));
			EXPECT_TRUE(refusal.Contains(meta)) << refusal.CStr();
			EXPECT_TRUE(refusal.Contains(bNewer ? "a newer engine wrote it" : "is broken")) << refusal.CStr();
		}
	}
}

TEST(ConsolidateTest, OnlyAnAssetOfTheSameTypeThatDoesNotNeedTheOtherCanTakeItsPlace)
{
	ReferenceWorld_T world("Типи");
	WritePictures(world);
	world.WriteGun("Зброя/Пара.frt", kGuidF, FString::Format("Needs: {}\n", RefTo(kGuidC)));
	world.Tree.WriteEngineContent("Рушій.png", world.Read("Арт/Нова.png"));
	world.Tree.WriteEngineContent("Рушій.png.meta", FString::Format("FormatVersion: 1\nGuid: {}\n", kOlderGuid));
	world.Open();
	EXPECT_EQ(
		RefusalOf(world, MakeConsolidate(kGuidB, kGuidC)),
		"'/Project/Арт/Стара.png' is a Texture, and '/Project/Зброя/Лук.frt' a Gun: only an asset of the same type can take "
		"its place");
	EXPECT_EQ(
		RefusalOf(world, MakeConsolidate(kGuidC, kGuidF)),
		"'/Project/Зброя/Пара.frt' needs '/Project/Зброя/Лук.frt' itself: it would refer to itself in its place");
	EXPECT_EQ(RefusalOf(world, MakeConsolidate(kGuidB, kGuidB)), "'/Project/Арт/Стара.png' cannot take its own place");
	EXPECT_EQ(
		RefusalOf(world, MakeConsolidate(kGuidB, kOlderGuid)),
		"These files are in engine and project: do it in two steps");
	EXPECT_EQ(
		RefusalOf(world, MakeCommand(AssetCommandKind_E::Consolidate, { MakeItem(IdOf(kGuidB)) })),
		"choose what takes the place of '/Project/Арт/Стара.png'");
	const auto refusalOfTwo = [&world] (FStringView Gone, FStringView Taker, FStringView OtherGone, FStringView Other)
	{
		return RefusalOf(
			world,
			MakeCommand(
				AssetCommandKind_E::Consolidate,
				{ MakeItem(IdOf(Gone), IdOf(Taker)), MakeItem(IdOf(OtherGone), IdOf(Other)) }));
	};
	EXPECT_EQ(
		refusalOfTwo(kGuidC, kGuidD, kGuidC, kGuidE), "two assets cannot take the place of '/Project/Зброя/Лук.frt'");
	EXPECT_EQ(
		refusalOfTwo(kGuidC, kGuidD, kGuidD, kGuidE),
		"'/Project/Зброя/Спис.frt' is to go itself: it cannot take the place of '/Project/Зброя/Лук.frt'");
}

// The GUID is handed on, and the id of the row stays what the referrer says: another row of that name is not what it finds.
TEST(ConsolidateTest, ARowOfThatNameWithAnotherIdIsNoCounterpart)
{
	ReferenceWorld_T world("Той самий ключ");
	world.WriteTable("Дані/Набої.frt", kGuidB, "  Bow: {}\n");
	world.WriteTable("Дані/Інші.frt", kGuidA, FString::Format("  Bow: {{ $id: ${:016x} }}\n", 77u));
	world.WriteTable("Дані/Треті.frt", kGuidE, "  Bow: {}\n");
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Ammo: {}\n", RefTo(kGuidB, {}, ", row: Bow")));
	world.WriteGun("Зброя/Меч.frt", kGuidD, "Ammo: \"DataTable:Набої#Bow\"\n");
	world.Open();
	EXPECT_EQ(
		RefusalOf(world, MakeConsolidate(kGuidB, kGuidA)),
		"'/Project/Дані/Інші.frt' has nothing for 'Bow', which has another id there ('/Project/Зброя/Лук.frt' refers to it)");
	(void)world.Run(MakeConsolidate(kGuidB, kGuidE));
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Ammo: /Project/Дані/Треті.frt#Bow (old)");
	EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Ammo: /Project/Дані/Треті.frt#Bow (old)");
}

// Each is based on a material of the model, whose meta has the model use both. The model is read for the base, and its meta is not.
TEST(ConsolidateTest, TwoMaterialsOfOneModelDoNotNeedEachOther)
{
	ReferenceWorld_T world("Два матеріали");
	WriteExtracted(world);
	world.Open();
	EXPECT_EQ(
		RefusalOf(world, MakeConsolidate(kGuidC, kGuidE)),
		"'/Project/Арт/Ялина.frt' needs '/Project/Арт/Сосна.frt' itself: it would refer to itself in its place")
		<< "this one is based on the other";
	const AssetOpOutcome_D done = world.Run(MakeConsolidate(kGuidB, kGuidC));
	EXPECT_EQ(
		world.EdgesOf("Арт/Щит.gltf"),
		"SubAssets.Remap.material:Дерево: /Project/Арт/Сосна.frt (old) | SubAssets.Remap.material:Залізо: "
		"/Project/Арт/Сосна.frt | materials: /Project/Арт/Щит.gltf#material:#default | meshes: /Project/Арт/Щит.gltf#mesh:#flat");
	EXPECT_EQ(world.Build("/Project/Арт/Щит.gltf"), "");
	EXPECT_EQ(world.Build("/Project/Арт/Сосна.frt"), "");
	(void)world.Undo(done);
}

// One command, and only both of its replacements together make a circle.
TEST(ConsolidateTest, TwoThatWouldNeedEachOtherAfterwardsAreRefused)
{
	ReferenceWorld_T world("Коло");
	world.WriteGun("Зброя/Лук.frt", kGuidB, {});
	world.WriteGun("Зброя/Меч.frt", kGuidC, {});
	world.WriteGun("Зброя/Арбалет.frt", kGuidA, FString::Format("Needs: {}\n", RefTo(kGuidC)));
	world.WriteGun("Зброя/Шабля.frt", kGuidD, FString::Format("Needs: {}\n", RefTo(kGuidB)));
	world.Open();
	(void)world.Plan(MakeConsolidate(kGuidB, kGuidA));
	(void)world.Plan(MakeConsolidate(kGuidC, kGuidD));
	EXPECT_EQ(
		RefusalOf(
			world,
			MakeCommand(
				AssetCommandKind_E::Consolidate,
				{ MakeItem(IdOf(kGuidB), IdOf(kGuidA)), MakeItem(IdOf(kGuidC), IdOf(kGuidD)) })),
		"'/Project/Зброя/Арбалет.frt' needs '/Project/Зброя/Лук.frt' itself: it would refer to itself in its place | "
		"'/Project/Зброя/Шабля.frt' needs '/Project/Зброя/Меч.frt' itself: it would refer to itself in its place");
}

// Somebody gave the file another GUID, and the registry has not seen it: the one that referrers say would be handed to nobody.
TEST(ConsolidateTest, AMetaWithAnotherGuidThanTheRegistryKnowsRefusesIt)
{
	for (const FStringView which : { "Арт/Стара.png", "Арт/Нова.png" })
	{
		SCOPED_TRACE(FString(which).CStr());
		ReferenceWorld_T world("Чужий GUID");
		WritePictures(world);
		world.Open();
		world.WriteMeta(which, kGuidF);
		EXPECT_EQ(
			RefusalOf(world, MakeConsolidate(kGuidB, kGuidA)),
			FString::Format(
				"'/Project/{0}' cannot be replaced: '/Project/{0}.meta' has another GUID than the asset: it was changed, or "
				"two files have one GUID",
				which));
	}
}

TEST(ConsolidateTest, BeforeTheCodeHasBeenReadNothingGoes)
{
	ReferenceWorld_T world("Код не читано");
	WritePictures(world);
	world.Open();
	world.CodeUses = nullptr;
	EXPECT_EQ(
		RefusalOf(world, MakeConsolidate(kGuidB, kGuidA)),
		"the source code has not been read yet: it may still name what would go");
}

TEST(ConsolidateTest, AFileThatSomebodySavesAfterThePlanIsNotTrashed)
{
	ReferenceWorld_T world("Збережено");
	WritePictures(world);
	world.Open();
	for (const FStringView saved : { "Арт/Стара.png", "Арт/Стара.png.meta", "Арт/Нова.png.meta" })
	{
		SCOPED_TRACE(FString(saved).CStr());
		AssetCommandPlan_D plan = world.Plan(MakeConsolidate(kGuidB, kGuidA));
		world.HashSteps(plan.Op);
		const FString old = world.Capture().at(FString(saved));
		world.Tree.WriteProjectContent(saved, old + "\n");
		const Files_T before = world.Capture();
		AssetOpRequest_D request;
		request.Make = [&plan] (const CAssetWriter&, const CRegistryView&, SAssetOp& OutOp, std::vector<SDiagnostic>&)
		{
			OutOp = plan.Op;
			return true;
		};
		(void)world.RunRequest(std::move(request), AssetOpState_E::NotApplied);
		EXPECT_EQ(world.ChangesSince(before), "");
		world.Tree.WriteProjectContent(saved, old);
		world.Scan();
	}
}


// ---------------- Replace references ----------------

TEST(ReplaceReferencesTest, EveryReferrerGetsTheNewOneAndTheOldOneStaysAsItIs)
{
	ReferenceWorld_T world("Посилання");
	world.WritePng("Арт/Стара.png", kGuidB, 10u, FString::Format("Aliases:\n  - {}\n", kOldGuid));
	world.WritePng("Арт/Нова.png", kGuidA, 90u);
	world.WriteGun(
		"Зброя/Лук.frt", kGuidC,
		FString::Format(
			"Icon: {}\nMore:\n  - {}\n  - {}\n", RefTo(kGuidB, "/Project/Арт/Стара.png"), RefTo(kOldGuid),
			RefTo(kGuidA)));
	world.WriteTable("Дані/Набої.frt", kGuidD, FString::Format("  Bow: {{ Icon: {} }}\n", RefTo(kGuidB)));
	world.Open();
	const Files_T before = world.Capture();

	const AssetOpOutcome_D done = world.Run(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)));
	EXPECT_EQ(
		world.Read("Зброя/Лук.frt"),
		FString::Format(
			"$type: RefPlan.Gun\nIcon: {}\nMore:\n  - {}\n  - {}\n", RefTo(kGuidA, "/Project/Арт/Нова.png"),
			RefTo(kGuidA), RefTo(kGuidA)))
		<< "every one of the three, though the registry knows one place, and the hint goes along";
	EXPECT_FALSE(world.Read("Дані/Набої.frt").Contains(kGuidB));
	EXPECT_EQ(world.Read("Арт/Стара.png.meta"), before.at("Арт/Стара.png.meta"));
	EXPECT_TRUE(world.Exists("Арт/Стара.png"));
	const AssetCommandPlan_D again = world.Plan(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)));
	EXPECT_TRUE(again.Choices.empty() && again.Notes.empty()) << "who shows the plan says that there is nobody";
	(void)world.Undo(done);
	EXPECT_EQ(world.ChangesSince(before), "");
}

// The referrers that no command can write are lines that say why, and nothing is written until somebody leaves them out.
TEST(ReplaceReferencesTest, ATableAModelAndTheCodeAreNamedBeforeTheFirstWriteAndTheRestCanBeDoneWithoutThem)
{
	ReferenceWorld_T world("Решта");
	world.WritePng("Арт/Стара.png", kGuidB, 10u);
	world.WritePng("Арт/Нова.png", kGuidA, 90u);
	world.WriteCsv("Дані/Ціни.csv", kGuidC, "Name,Damage,Icon\nBow,3,/Project/Арт/Стара.png\n");
	world.WriteModel("Арт/Щит.gltf", kGuidD, { "Дерево=%D0%A1%D1%82%D0%B0%D1%80%D0%B0.png" });
	world.WriteGun("Зброя/Лук.frt", kGuidE, FString::Format("# мій лук\nIcon: {}\n", RefTo(kGuidB)));
	world.WriteGun("Зброя/Меч.frt", kGuidF, "Icon: /Project/Арт/Стара.png\n");
	world.Open();
	world.CodeUses = std::make_shared<const std::vector<CodeUse_D>>(
		std::vector { MakeCodeUse(IdOf(kGuidB), "/Project/Арт/Стара.png") });
	const Files_T before = world.Capture();

	const AssetCommandPlan_D plan = world.Plan(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)), false);
	EXPECT_TRUE(plan.Refusals.empty()) << "it can be done without them";
	EXPECT_EQ(
		DescribeChoices(plan),
		"/Project/Арт/Щит.gltf (the model names it by its path: change it in the tool that wrote the model) | "
		"/Project/Дані/Ціни.csv:2 (a cell of the table names it: change it there) | "
		"/Project/Зброя/Лук.frt | "
		"/Project/Зброя/Меч.frt (it names it by its path, not by a reference: pick it there) | "
		"P:/Game/Source/Гра.cpp:41 (the source code names it: change it there)");
	EXPECT_EQ(
		Join(plan.Notes),
		"The # comments go in '/Project/Зброя/Лук.frt': a file that the engine writes keeps none, only what stands under "
		"$note.")
		<< "whoever is asked about the rest hears what else is lost";
	(void)world.Run(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)), AssetOpState_E::Refused);
	EXPECT_EQ(world.ChangesSince(before), "");

	(void)world.Run(MakeReplace(IdOf(kGuidB), IdOf(kGuidA), true));
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Icon: /Project/Арт/Нова.png");
	EXPECT_EQ(world.ChangesSince(before), "changed Зброя/Лук.frt") << "and nothing else is written";
}

// How the dialog asks: every line first, then the ones that somebody ticked.
TEST(ReplaceReferencesTest, BeforeAnythingIsChosenTheLinesAreThereAndOnlyTheTickedOnesAreWritten)
{
	ReferenceWorld_T world("Рядок");
	WritePictures(world);
	world.WriteGun("Зброя/Лук2.frt", kGuidF, FString::Format("Icon: {}\n", RefTo(kGuidB)));
	world.Open();
	const AssetCommandPlan_D open = world.Plan(MakeReplace(IdOf(kGuidB), {}), false);
	EXPECT_TRUE(open.Refusals.empty());
	ASSERT_EQ(open.Choices.size(), 4u) << DescribeChoices(open).CStr();
	EXPECT_EQ(open.Choices[2].Uses, 2u) << "the sword has two";

	SAssetCommand one = MakeReplace(IdOf(kGuidB), IdOf(kGuidA));
	one.Items.front().From = "/Project/Зброя/Лук2.frt";
	(void)world.Run(one);
	EXPECT_EQ(world.EdgesOf("Зброя/Лук2.frt"), "Icon: /Project/Арт/Нова.png");
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Icon: /Project/Арт/Стара.png");
}

// A cell is changed by hand, so its line is said; a command may name the whole table or the one line.
TEST(ReplaceReferencesTest, EachLineOfATableThatNamesItIsALineOfThePlan)
{
	ReferenceWorld_T world("Рядки таблиці");
	world.WritePng("Арт/Стара.png", kGuidB, 10u);
	world.WritePng("Арт/Нова.png", kGuidA, 90u);
	world.WriteCsv(
		"Дані/Ціни.csv", kGuidC,
		"Damage;Icon;Key;Note\n1;/Project/Арт/Стара.png;Bow.One\n2;;Rifle\n3;/Project/Арт/Стара.png;Longbow;\"two\nlines\"\n"
		"4;/Project/Арт/Стара.png;Spear\n5;;Axe\n6;;Pike\n7;;Mace\n8;/Project/Арт/Стара.png;Whip\n",
		"  Delimiter: \";\"\n  KeyColumn: Key\n");
	world.Open();
	const AssetCommandPlan_D plan = world.Plan(MakeReplace(IdOf(kGuidB), {}), false);
	std::vector<FString> subjects;
	for (const PlanChoice_D& choice : plan.Choices)
	{
		subjects.push_back(choice.Subject);
		EXPECT_EQ(choice.Uses, 1u) << choice.Subject.CStr();
	}
	EXPECT_EQ(
		Join(subjects),
		"/Project/Дані/Ціни.csv:2 | /Project/Дані/Ціни.csv:4 | /Project/Дані/Ціни.csv:6 | /Project/Дані/Ціни.csv:10");
	SAssetCommand command = MakeReplace(IdOf(kGuidB), {});
	command.Items.front().From = "/Project/Дані/Ціни.csv";
	EXPECT_EQ(world.Plan(command, false).Choices.size(), 4u);
	command.Items.front().From = "/Project/Дані/Ціни.csv:6";
	EXPECT_EQ(world.Plan(command, false).Choices.size(), 1u);
}

// What is open and not saved would be lost under the write, also when some lines can only be left out.
TEST(ReplaceReferencesTest, AnUnsavedReferrerIsToBeSavedFirst)
{
	ReferenceWorld_T world("Не збережено");
	WritePictures(world);
	world.Open();
	world.DirtyDocuments = { "/Project/Зброя/Спис.frt", "/Project/Зброя/Меч.frt" };
	const AssetCommandPlan_D plan = world.Plan(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)), false);
	EXPECT_EQ(Join(plan.DirtyDocuments), "/Project/Зброя/Спис.frt") << "the sword is not written";
	EXPECT_TRUE(world.Plan(MakeReplace(IdOf(kGuidB), {}), false).DirtyDocuments.empty()) << "nothing is chosen yet";
}

TEST(ReplaceReferencesTest, OneMaterialOfAModelTakesThePlaceOfAnother)
{
	ReferenceWorld_T world("Заміна в моделі");
	WriteExtracted(world);
	world.Open();
	EXPECT_EQ(
		DescribeChoices(world.Plan(MakeReplace(IdOf(kGuidC), IdOf(kGuidE)), false)),
		"/Project/Арт/Щит.gltf | /Project/Арт/Ялина.frt (it is what takes the place, and cannot refer to itself)");
	(void)world.Run(MakeReplace(IdOf(kGuidB), IdOf(kGuidC)));
	EXPECT_TRUE(world.Read("Арт/Щит.gltf.meta")
		.Contains(FString::Format("\"material:Дерево\": {}\n", RefTo(kGuidC, "/Project/Арт/Сосна.frt"))))
		<< world.Read("Арт/Щит.gltf.meta").CStr();
	EXPECT_EQ(world.Build("/Project/Арт/Щит.gltf"), "");
}

TEST(ReplaceReferencesTest, AReferenceToNothingCanBeGivenSomethingAndIsToldWhatItMayHaveMeant)
{
	ReferenceWorld_T world("Ніщо");
	world.WritePng("Арт/Нова.png", kGuidA, 90u);
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Icon: {}\n", RefTo(kGuidB, "/Project/Старе/Нова.png")));
	world.Open();
	ASSERT_EQ(world.CodesOf("Зброя/Лук.frt"), "REF001");
	const AssetCommandPlan_D open = world.Plan(MakeReplace(IdOf(kGuidB), {}), false);
	EXPECT_EQ(DescribeChoices(open), "/Project/Зброя/Лук.frt");
	EXPECT_EQ(Join(open.Notes), "It may be '/Project/Арт/Нова.png': its file has the same name.");

	const AssetOpOutcome_D done = world.Run(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)));
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Icon: /Project/Арт/Нова.png");
	EXPECT_EQ(world.CodesOf("Зброя/Лук.frt"), "");
	(void)world.Undo(done);
	EXPECT_EQ(world.CodesOf("Зброя/Лук.frt"), "REF001");
}

TEST(ReplaceReferencesTest, ARowOrAPartIsReplacedAloneAndAWholeAssetWithItsParts)
{
	ReferenceWorld_T world("Частини");
	world.WriteTable("Дані/Набої.frt", kGuidB, "  Bow: {}\n  Rifle: {}\n");
	world.WriteTable("Дані/Інші.frt", kGuidA, FString::Format("  Bow: {{}}\n  Gun: {{ $id: ${:016x} }}\n", 77u));
	world.WriteModel("Арт/Щит.gltf", kGuidD, { "Дерево", "Залізо" });
	world.WriteGun(
		"Зброя/Лук.frt", kGuidC,
		FString::Format(
			"Ammo: {}\nLook: {}\n", RefTo(kGuidB, {}, ", row: Rifle"),
			RefTo(kGuidD, {}, ", sub: \"material:Дерево\"")));
	world.WriteGun("Зброя/Меч.frt", kGuidE, FString::Format("Ammo: {}\n", RefTo(kGuidB, {}, ", row: Bow")));
	world.Open();

	const AssetCommandPlan_D whole = world.Plan(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)), false);
	EXPECT_EQ(
		DescribeChoices(whole),
		"/Project/Зброя/Лук.frt ('/Project/Дані/Інші.frt' has no 'Rifle') | /Project/Зброя/Меч.frt");

	const SAssetId gun { IdOf(kGuidA).Guid, 77u };
	(void)world.Run(MakeReplace(IdOf(kGuidB, "row:Rifle"), gun));
	EXPECT_TRUE(world.Read("Зброя/Лук.frt").Contains("row: Gun, id: $000000000000004d"))
		<< world.Read("Зброя/Лук.frt").CStr();
	(void)world.Run(MakeReplace(IdOf(kGuidD, "material:Дерево"), IdOf(kGuidD, "material:Залізо")));
	EXPECT_EQ(
		world.EdgesOf("Зброя/Лук.frt"),
		"Ammo: /Project/Дані/Інші.frt#Gun | Look: /Project/Арт/Щит.gltf#material:Залізо");
	(void)world.Run(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)));
	EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Ammo: /Project/Дані/Інші.frt#Bow");
}

// The rows of its own table say it too, and lose it otherwise when it goes.
TEST(ReplaceReferencesTest, ARowThatItsOwnTableNamesIsReplacedThereToo)
{
	ReferenceWorld_T world("Своя таблиця");
	const FString toOld = RefTo(kGuidB, {}, ", row: Bow");
	world.WriteTable(
		"Дані/Набої.frt", kGuidB,
		FString::Format("  Bow: {{}}\n  Rifle: {{ Next: {} }}\n  Gun: {{}}\n  Sling: {{ Next: {} }}\n", toOld, toOld));
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Ammo: {}\n", toOld));
	world.Open();
	(void)world.Run(MakeReplace(IdOf(kGuidB, "row:Bow"), IdOf(kGuidB, "row:Gun")));
	EXPECT_EQ(
		world.EdgesOf("Дані/Набої.frt"),
		"Rows.Rifle.Next: /Project/Дані/Набої.frt#Gun | Rows.Sling.Next: /Project/Дані/Набої.frt#Gun");
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Ammo: /Project/Дані/Набої.frt#Gun");
	EXPECT_EQ(
		DescribeChoices(world.Plan(MakeReplace(IdOf(kGuidB, "row:Gun"), IdOf(kGuidB, "row:Rifle")), false)),
		"/Project/Дані/Набої.frt (it is what takes the place, and cannot refer to itself) | /Project/Зброя/Лук.frt");
}

// A model says in its meta which file its material is: that is a referrer like any other, and the model is not written.
TEST(ReplaceReferencesTest, AModelsMetaIsRewrittenAndNotTheModel)
{
	ReferenceWorld_T world("Мета");
	world.Write("Арт/Дуб.frt", "$type: frt.Material\n$version: 4\n", kGuidB);
	world.Write("Арт/Сосна.frt", "$type: frt.Material\n$version: 4\n", kGuidA);
	world.WriteModel(
		"Арт/Щит.gltf", kGuidD, { "Дерево" },
		FString::Format("SubAssets:\n  Remap:\n    \"material:Дерево\": {}\n", RefTo(kGuidB, "/Project/Арт/Дуб.frt")));
	world.Open();
	const Files_T before = world.Capture();
	const AssetOpOutcome_D done = world.Run(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)));
	EXPECT_EQ(world.ChangesSince(before), "changed Арт/Щит.gltf.meta");
	EXPECT_TRUE(world.Read("Арт/Щит.gltf.meta")
		.Contains(FString::Format("\"material:Дерево\": {}\n", RefTo(kGuidA, "/Project/Арт/Сосна.frt"))))
		<< world.Read("Арт/Щит.gltf.meta").CStr();
	(void)world.Undo(done);
	EXPECT_EQ(world.ChangesSince(before), "");
}

TEST(ReplaceReferencesTest, WhatWouldNotFitOrWouldNeedItselfIsNamedAtItsReferrer)
{
	ReferenceWorld_T world("Не те");
	WritePictures(world);
	world.WriteGun("Зброя/Пара.frt", kGuidF, FString::Format("Needs: {}\nNext: {}\n", RefTo(kGuidC), RefTo(kGuidC)));
	world.WriteGun("Зброя/Ціль.frt", kOlderGuid, FString::Format("Needs: {}\n", RefTo(kGuidF)));
	world.Open();
	const AssetCommandPlan_D type = world.Plan(MakeReplace(IdOf(kGuidB), IdOf(kGuidF)), false);
	ASSERT_FALSE(type.Choices.empty());
	EXPECT_EQ(type.Choices.front().Refusal, "it wants a Texture, and '/Project/Зброя/Пара.frt' is a Gun");
	EXPECT_EQ(
		DescribeChoices(world.Plan(MakeReplace(IdOf(kGuidC), IdOf(kOlderGuid)), false)),
		"/Project/Зброя/Пара.frt ('/Project/Зброя/Ціль.frt' needs it: the two would need each other)");
	EXPECT_EQ(
		DescribeChoices(world.Plan(MakeReplace(IdOf(kGuidC), IdOf(kGuidF)), false)),
		"/Project/Зброя/Пара.frt (it is what takes the place, and cannot refer to itself)");
	EXPECT_EQ(
		RefusalOf(world, MakeReplace(IdOf(kGuidB), IdOf(kGuidB))),
		"'/Project/Арт/Стара.png' cannot take its own place");
}


// ---------------- Refresh references ----------------


namespace
{
// References that say what was: a former GUID, an old path, a row by its former key.
void WriteStale (const ReferenceWorld_T& World)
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
}


TEST(RefreshReferencesTest, WhatSaysAFormerGuidPathOrKeySaysTodaysAndASecondRunChangesNothing)
{
	ReferenceWorld_T world("Свіжі");
	WriteStale(world);
	world.Open();
	const Files_T before = world.Capture();
	const AssetOpOutcome_D done = world.Run(MakeRefresh());
	EXPECT_EQ(
		world.Read("Зброя/Лук.frt"),
		FString::Format(
			"$type: RefPlan.Gun\nIcon: {}\nAmmo: {}\nMore:\n  - {}\n", RefTo(kGuidA, "/Project/Арт/Нова.png"),
			RefTo(kGuidB, {}, FString::Format(", row: Crossbow, id: ${:016x}", MakeRowId("Bow"))),
			RefTo(kGuidA, "/Project/Арт/Нова.png")));
	EXPECT_EQ(world.Read("Окремо/Меч.frt"), FString::Format("$type: RefPlan.Gun\nIcon: {}\n", RefTo(kGuidA)));
	EXPECT_EQ(world.CountProblems(Ref006), 0u);
	const Files_T after = world.Capture();
	uint32 changed = 0u;
	for (const auto& [path, bytes] : before)
	{
		changed += after.at(path) != bytes ? 1u : 0u;
	}
	EXPECT_EQ(changed, 2u);

	EXPECT_TRUE(world.Plan(MakeRefresh()).Op.Steps.empty()) << "a second run changes nothing";
	(void)world.Undo(done);
	EXPECT_EQ(world.ChangesSince(before), "");
}

// The registry keeps one hint of each GUID, that of the file it read first. Fails when that one is taken for every file's.
TEST(RefreshReferencesTest, EachFileIsReadForItsOwnHint)
{
	for (const bool bHintsOnly : { false, true })
	{
		SCOPED_TRACE(bHintsOnly);
		ReferenceWorld_T world("Підказки");
		world.WritePng("Арт/Нова.png", kGuidA, 90u);
		const FStringView hints[] = { "", "/Project/Арт/Нова.png", "/Project/Арт/Давня.png", "/Project/Арт/Стара.png" };
		const FStringView guids[] = { kGuidB, kGuidC, kGuidD, kGuidE };
		for (uint32 gun = 0u; gun < 4u; ++gun)
		{
			world.WriteGun(
				FString::Format("Зброя/{}.frt", gun), guids[gun],
				FString::Format("Icon: {}\n", RefTo(kGuidA, hints[gun])));
			world.WriteGun(
				FString::Format("Зброя/{}.frt", 7u - gun), SGuid::NewRandom().ToString(),
				FString::Format("Icon: {}\n", RefTo(kGuidA, hints[gun])));
		}
		world.Open();
		SAssetCommand command = MakeRefresh();
		command.Options.bHintsOnly = bHintsOnly;
		EXPECT_EQ(world.Plan(command).Op.Steps.size(), 4u);
		(void)world.Run(command);
		for (uint32 gun = 0u; gun < 8u; ++gun)
		{
			const FStringView hint = hints[std::min(gun, 7u - gun)];
			EXPECT_EQ(
				world.Read(FString::Format("Зброя/{}.frt", gun)),
				FString::Format(
					"$type: RefPlan.Gun\nIcon: {}\n", RefTo(kGuidA, hint.IsEmpty() ? hint : "/Project/Арт/Нова.png")));
		}
		EXPECT_TRUE(world.Plan(command).Op.Steps.empty());
	}
}

TEST(RefreshReferencesTest, TheHintsAloneLeaveEveryGuidAndKeyAsItIs)
{
	ReferenceWorld_T world("Підказки");
	WriteStale(world);
	world.Open();
	(void)world.Run(MakeRefresh("/Project", true));
	EXPECT_EQ(
		world.Read("Зброя/Лук.frt"),
		FString::Format(
			"$type: RefPlan.Gun\nIcon: {}\nAmmo: {}\nMore:\n  - {}\n", RefTo(kOldGuid, "/Project/Арт/Нова.png"),
			RefTo(kGuidB, {}, ", row: Bow"), RefTo(kGuidA, "/Project/Арт/Нова.png")));
	EXPECT_TRUE(world.Read("Окремо/Меч.frt").Contains(kOldGuid));
}

// A folder's refresh is about what its files refer to; an asset's also about whoever refers to it.
TEST(RefreshReferencesTest, OnlyTheFilesOfTheCommandAndWhatRefersToThemAreLookedAt)
{
	ReferenceWorld_T world("Обсяг");
	WriteStale(world);
	world.WriteGun("Окремо/Текст.frt", kGuidF, "Icon: /Project/Арт/Інша.png\n");
	world.WriteMeta(
		"Арт/Нова.png", kGuidA,
		FString::Format("Aliases:\n  - {}\nFormerPaths:\n  - /Project/Арт/Інша.png\n", kOldGuid));
	world.Open();
	const auto files = [&world] (const SAssetCommand& Command)
	{
		std::vector<FString> paths;
		for (const SAssetOpStep& step : world.Plan(Command).Op.Steps)
		{
			paths.push_back(step.Path);
		}
		return Join(paths);
	};
	EXPECT_EQ(files(MakeRefresh("/Project/Окремо")), "/Project/Окремо/Меч.frt");
	EXPECT_EQ(files(MakeRefresh("/Project/Дані/Набої.frt")), "/Project/Зброя/Лук.frt");
	EXPECT_EQ(
		files(MakeCommand(AssetCommandKind_E::RefreshReferences, { MakeItem(IdOf(kGuidA)) })),
		"/Project/Зброя/Лук.frt | /Project/Окремо/Меч.frt");
	EXPECT_EQ(
		Join(world.Plan(MakeRefresh("/Project/Окремо")).Notes),
		"By an old path or name, which only whoever wrote it can change: '/Project/Окремо/Текст.frt'.");
	EXPECT_EQ(RefusalOf(world, MakeRefresh("/Project/Немає")), "'/Project/Немає' is not there any more");
}

TEST(RefreshReferencesTest, AFileOfANewerEngineAndOneWithCommentsAreNamed)
{
	ReferenceWorld_T world("Коментар");
	WriteStale(world);
	world.Open();
	world.Tree.WriteProjectContent(
		"Окремо/Меч.frt", FString::Format("$type: RefPlan.Gun\n# чому\nIcon: {}\n", RefTo(kOldGuid)));
	world.Tree.WriteProjectContent(
		"Зброя/Лук.frt", FString::Format("$type: RefPlan.Gun\n$version: 9\nIcon: {}\n", RefTo(kOldGuid)));
	const AssetCommandPlan_D plan = world.Plan(MakeRefresh());
	ASSERT_EQ(plan.Op.Steps.size(), 1u);
	const FString notes = Join(plan.Notes);
	EXPECT_TRUE(notes.Contains("'/Project/Зброя/Лук.frt' stays as it is: a newer engine wrote it")) << notes.CStr();
	EXPECT_TRUE(notes.Contains("The # comments go in '/Project/Окремо/Меч.frt'")) << notes.CStr();
}

TEST(RefreshReferencesTest, AFileThatNoOperationCanHoldIsNamedAndTheOthersArePlanned)
{
	ReferenceWorld_T world("Завеликий");
	WriteStale(world);
	FString note;
	for (uint32 part = 0u; part < 1u << 20u; ++part)
	{
		note += "0123456789abcdef";
	}
	world.WriteGun(
		"Зброя/Великий.frt", SGuid::NewRandom().ToString(),
		FString::Format("$note: {}\nIcon: {}\n", note, RefTo(kOldGuid)));
	world.Open();
	const AssetCommandPlan_D plan = world.Plan(MakeRefresh());
	EXPECT_EQ(plan.Op.Steps.size(), 2u);
	EXPECT_TRUE(Join(plan.Notes).Contains("'/Project/Зброя/Великий.frt' is too large for an operation"))
		<< Join(plan.Notes).CStr();
}


// The engine's content and both templates', where they lie: planned, never written.
TEST(RefreshReferencesTest, NothingInThisRepositorySaysAnOldNamePathOrGuid)
{
	const test::CScopedTestTypes types(
		{ test::TypeDescOf<SBlankSceneData>(), test::TypeDescOf<SBlankShapeRow>() }, "Blank");
	for (const FStringView name : { "Demo", "Blank" })
	{
		SCOPED_TRACE(FString(name).CStr());
		SMountRoots roots;
		roots.EngineDir = paths::GetEngineDir();
		roots.EngineContentDir = roots.EngineDir / "Core" / "Content";
		roots.EngineConfigDir = roots.EngineDir / "Core" / "Config";
		roots.ProjectDir = roots.EngineDir / "Templates" / name.ToPath();
		jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 4u, .Name = "Repository References" });
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(CMountTable::Resolve(roots, nullptr));
		desc.Pool = &pool;
		desc.bLoadSnapshots = false;
		CAssetRegistry registry(desc);
		registry.Start();
		ASSERT_TRUE(registry.WaitForInitialScan(120.0));
		uint32 references = 0u;
		registry.Live().ForEachRecord([&] (SRecordId Record)
		{
			registry.Live().ForEachDependency(
				Record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView&) { ++references; });
		});
		EXPECT_GT(references, name == "Demo" ? 100u : 2u);
		for (const SMount& mount : desc.Mounts->GetMounts())
		{
			const CAssetWriter writer(SAssetWriterDesc { desc.Mounts.get(), mount.OwnerRoot });
			PlanContext_H context;
			context.View = &registry.Live();
			context.Mounts = desc.Mounts.get();
			context.Rules = &registry.GetRules();
			context.Writer = &writer;
			AssetCommandPlan_D plan;
			EXPECT_TRUE(PlanRefreshReferences(context, MakeRefresh(FString::Format("/{}", mount.Name)), plan))
				<< DescribeRefusals(plan).CStr();
			EXPECT_TRUE(plan.Op.Steps.empty()) << (plan.Op.Steps.empty() ? "" : plan.Op.Steps.front().Path.CStr());
			EXPECT_EQ(Join(plan.Notes), "") << mount.Name.CStr();
		}
		registry.ShutDown();
	}
}


// ---------------- Prune aliases ----------------

TEST(PruneAliasesTest, OnlyWhatNothingSaysAnyMoreGoes)
{
	ReferenceWorld_T world("Старі");
	world.WritePng(
		"Арт/Нова.png", kGuidA, 90u,
		FString::Format("Aliases:\n  - {}\n  - {}\n  - {}\n  - {}\n", kGuidB, kGuidC, kOldGuid, kOlderGuid));
	world.WriteGun("Зброя/Лук.frt", kGuidD, FString::Format("Icon: {}\n", RefTo(kGuidB)));
	// Nobody can read this one: it may mean the asset all the same, however it writes the GUID.
	world.Write(
		"Зброя/Зламаний.frt", "$type: RefPlan.Gun\nIcon: { $asset: 0A000000-0000-4000-8000-000000000007\n  : [\n",
		kGuidE);
	world.Open();
	world.CodeUses = std::make_shared<const std::vector<CodeUse_D>>(
		std::vector { MakeCodeUse(IdOf(kGuidC), "/Project/Арт/Нова.png") });
	const Files_T before = world.Capture();

	const AssetCommandPlan_D plan = world.Plan(MakePrune(kGuidA));
	EXPECT_EQ(plan.Notes.size(), 3u) << Join(plan.Notes).CStr();
	const AssetOpOutcome_D done = world.Run(MakePrune(kGuidA));
	const std::vector<SGuid> left = world.ReadMeta("Арт/Нова.png").Aliases;
	EXPECT_EQ(left, (std::vector { IdOf(kGuidB).Guid, IdOf(kGuidC).Guid, IdOf(kOldGuid).Guid }));
	EXPECT_EQ(world.Where(IdOf(kOlderGuid)), "nothing");
	EXPECT_EQ(
		RefusalOf(world, MakePrune(kGuidA, kGuidB)),
		"b0000000000040008000000000000002 is still needed: '/Project/Зброя/Лук.frt' has it");
	EXPECT_FALSE(platform::Stat(world.GetLedger()).has_value()) << "the switch is off";
	(void)world.Undo(done);
	EXPECT_EQ(world.ChangesSince(before), "");

	world.CodeUses = nullptr;
	EXPECT_EQ(
		RefusalOf(world, MakePrune(kGuidA)), "the source code has not been read yet: it may still name what would go");
}


// Another program holds a file that the registry could not read either: it may say the GUID, so the GUID stays.
TEST(PruneAliasesTest, AFileThatNobodyCanReadNowMaySayTheOldGuid)
{
	ReferenceWorld_T world("Зайнятий");
	world.WritePng("Арт/Нова.png", kGuidA, 90u, FString::Format("Aliases:\n  - {}\n", kOldGuid));
	world.Write("Зброя/Зламаний.frt", "$type: RefPlan.Gun\nIcon: [\n", kGuidE);
	world.Open();
	const SAssetCommand all = MakePrune(kGuidA);
	EXPECT_EQ(world.Plan(all).Op.Steps.size(), 1u) << "it does not say it";
	const Files_T before = world.Capture();
	{
		int held = -1;
		const std::filesystem::path broken = world.Abs("Зброя/Зламаний.frt");
		ASSERT_TRUE(test::WaitUntil([&]
		{
			return _wsopen_s(&held, broken.c_str(), _O_RDONLY | _O_BINARY, _SH_DENYRW, _S_IREAD) == 0;
		})) << "somebody else has it open";
		AssetCommandPlan_D plan;
		const PlanContext_H context = world.MakeContext(world.View(), *world.Repairs().GetWriterOf(ProjectMountId));
		EXPECT_TRUE(ReferenceWorld_T::RunPlanner(context, all, plan));
		EXPECT_TRUE(plan.Op.Steps.empty());
		EXPECT_EQ(
			Join(plan.Notes),
			"0a000000000040008000000000000007 stays in '/Project/Арт/Нова.png.meta': '/Project/Зброя/Зламаний.frt' cannot be "
			"read, and may have it.");
		AssetCommandPlan_D one;
		EXPECT_FALSE(ReferenceWorld_T::RunPlanner(context, MakePrune(kGuidA, kOldGuid), one));
		EXPECT_EQ(
			DescribeRefusals(one),
			"0a000000000040008000000000000007 may still be needed: '/Project/Зброя/Зламаний.frt' cannot be read");
		_close(held);
	}
	EXPECT_EQ(world.ChangesSince(before), "");
}

// NAME003: several assets had the name, or another one has it now. The fix takes it out of the meta of one of them.
TEST(PruneAliasesTest, AFormerNameGoesUnlessSomebodyFindsTheAssetByIt)
{
	ReferenceWorld_T world("Колишня назва");
	world.WriteGun("Зброя/Лук.frt", kGuidA, {}, "FormerNames:\n  - Дуга\n  - Меч\n  - Самостріл\n");
	world.WriteGun("Зброя/Спис.frt", kGuidB, {}, "FormerNames:\n  - Дуга\n");
	world.WriteGun("Зброя/Меч.frt", kGuidC, "Next: \"PlanGun:Дуга\"\n");
	world.WriteGun("Зброя/Сокира.frt", kGuidD, "Next: \"PlanGun:Самостріл\"\nNeeds: \"PlanGun:Меч\"\n");
	world.Open();
	ASSERT_EQ(world.Where(world.View().FindPrimary("PlanGun", "Дуга")), "nothing");
	const Files_T before = world.Capture();
	const AssetOpOutcome_D first = world.Run(MakePrune(kGuidA, "Дуга"));
	EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Next: /Project/Зброя/Спис.frt (old)") << "one is left, and it is found";
	const AssetOpOutcome_D second = world.Run(MakePrune(kGuidA, "Меч"));
	EXPECT_EQ(Join(world.ReadMeta("Зброя/Лук.frt").FormerNames), "Самостріл");
	EXPECT_EQ(
		RefusalOf(world, MakePrune(kGuidA, "Самостріл")),
		"'Самостріл' is still needed: '/Project/Зброя/Сокира.frt' finds '/Project/Зброя/Лук.frt' by it");
	EXPECT_EQ(
		RefusalOf(world, MakePrune(kGuidA, "Лук")), "'Лук' is no alias and no former name of '/Project/Зброя/Лук.frt'");
	(void)world.Undo(second);
	(void)world.Undo(first);
	EXPECT_EQ(world.ChangesSince(before), "");
}

// An edit that is not saved may say the old GUID, and only its file is looked at.
TEST(PruneAliasesTest, WhatIsNotSavedIsToBeSavedFirst)
{
	ReferenceWorld_T world("Правка");
	world.WritePng("Арт/Нова.png", kGuidA, 90u, FString::Format("Aliases:\n  - {}\n", kOldGuid));
	world.WriteGun("Зброя/Лук.frt", kGuidD, {});
	world.Open();
	world.DirtyDocuments = { "/Project/Зброя/Лук.frt" };
	EXPECT_EQ(Join(world.Plan(MakePrune(kGuidA)).DirtyDocuments), "/Project/Зброя/Лук.frt");
	world.WriteMeta("Арт/Нова.png", kGuidA);
	EXPECT_TRUE(world.Plan(MakePrune(kGuidA)).DirtyDocuments.empty()) << "nothing goes";
}

// The operation is planned right after the save, and the registry may not have read the file yet.
TEST(PruneAliasesTest, WhatWasSavedAMomentAgoIsReadAgain)
{
	ReferenceWorld_T world("Збережене");
	world.WritePng("Арт/Нова.png", kGuidA, 90u, FString::Format("Aliases:\n  - {}\n", kOldGuid));
	world.WriteGun("Зброя/Лук.frt", kGuidD, {});
	world.Open();
	EXPECT_EQ(world.Plan(MakePrune(kGuidA)).Op.Steps.size(), 1u) << "nobody says it";
	world.WriteGun("Зброя/Лук.frt", kGuidD, FString::Format("Icon: {}\n", RefTo(kOldGuid)));
	const AssetCommandPlan_D plan = world.Plan(MakePrune(kGuidA));
	EXPECT_TRUE(plan.Op.Steps.empty());
	EXPECT_EQ(
		Join(plan.Notes),
		"0a000000000040008000000000000007 stays in '/Project/Арт/Нова.png.meta': '/Project/Зброя/Лук.frt' still has it.");
}


// ---------------- With the id ledger ----------------


namespace
{
// Whether the ledger leads Old to New.
[[nodiscard]] bool HasLine (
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
}


TEST(IdLedgerCommandsTest, EachCommandLeavesItsLineAndNoUndoTakesItAway)
{
	ReferenceWorld_T world("Книга");
	WritePictures(world);
	world.WriteCsv("Дані/Ціни.csv", kGuidF, "Name,Damage\nCrossbow,3\n");
	world.WriteGun("Зброя/Ціна.frt", kOlderGuid, FString::Format("Ammo: {}\n", RefTo(kGuidF, {}, ", row: Bow")));
	world.Open(true);
	world.Settle(60000u);
	const Files_T before = world.Capture();

	const AssetOpOutcome_D consolidated = world.Run(MakeConsolidate(kGuidB, kGuidA));
	world.Settle(60000u);
	EXPECT_TRUE(HasLine(world, IdOf(kGuidB), IdOf(kGuidA)));
	EXPECT_EQ(world.CountProblems(Meta010), 0u);

	const AssetOpOutcome_D named = world.Run(MakeConsolidate(kGuidC, kGuidD));
	world.Settle(60000u);
	EXPECT_TRUE(HasLine(world, IdOf(kGuidC), IdOf(kGuidD)));
	EXPECT_TRUE(HasLine(world, {}, IdOf(kGuidD), "PlanGun:Лук")) << "a name is an id of a primary asset";
	EXPECT_EQ(world.CountProblems(Meta010), 0u);

	const AssetOpOutcome_D confirmed = world.Run(MakeConfirm(kGuidF, "row:Bow", "row:Crossbow"));
	world.Settle(60000u);
	EXPECT_TRUE(HasLine(world, IdOf(kGuidF, "row:Crossbow"), IdOf(kGuidF, "row:Bow")));
	EXPECT_EQ(world.CountProblems(Meta010), 0u);

	(void)world.Undo(confirmed);
	(void)world.Undo(named);
	(void)world.Undo(consolidated);
	world.Settle(60000u);
	EXPECT_EQ(world.ChangesSince(before), "");
	EXPECT_TRUE(HasLine(world, IdOf(kGuidB), IdOf(kGuidA))) << "an undo takes nothing out of the ledger";
	EXPECT_TRUE(HasLine(world, {}, IdOf(kGuidD), "PlanGun:Лук"));
	EXPECT_TRUE(HasLine(world, IdOf(kGuidF, "row:Crossbow"), IdOf(kGuidF, "row:Bow")));
	EXPECT_EQ(world.CountProblems(Meta010), 0u);
}

// The meta loses the GUID only after the ledger has it: with the ledger behind, in the way, and written.
TEST(IdLedgerCommandsTest, APrunedAliasIsInTheLedgerFirstAndWithoutItNothingIsPruned)
{
	ReferenceWorld_T world("Книга2");
	world.WritePng("Арт/Нова.png", kGuidA, 90u, FString::Format("Aliases:\n  - {}\n", kOldGuid));
	test::rules::WriteFile(world.GetLedger(), "FormatVersion: 99\nEntries: []\n");   // a newer engine's
	world.Open(true);
	const Files_T before = world.Capture();
	const AssetOpOutcome_D refused = world.Run(MakePrune(kGuidA), AssetOpState_E::Refused);
	ASSERT_EQ(refused.Problems.size(), 1u);
	EXPECT_TRUE(
		refused.Problems.front().Message.StartsWith("the id ledger was not written, and an old id would be lost"))
		<< refused.Problems.front().Message.CStr();
	EXPECT_EQ(world.ChangesSince(before), "");

	std::error_code ec;
	std::filesystem::remove(world.GetLedger(), ec);
	EXPECT_EQ(
		Join(world.Plan(MakePrune(kGuidA)).Notes),
		"The id ledger gets what it lacks first, so that the old ids still lead to these assets.");
	EXPECT_FALSE(platform::Stat(world.GetLedger()).has_value()) << "a plan writes no ledger either";
	const AssetOpOutcome_D done = world.Run(MakePrune(kGuidA));
	EXPECT_TRUE(HasLine(world, IdOf(kOldGuid), IdOf(kGuidA)));
	EXPECT_TRUE(world.ReadMeta("Арт/Нова.png").Aliases.empty());
	(void)world.Undo(done);
	EXPECT_TRUE(HasLine(world, IdOf(kOldGuid), IdOf(kGuidA)));
	EXPECT_EQ(world.ChangesSince(before), "");
}


// A name that the ledger alone keeps is the asset's as well, and the ledger's line does not follow it to another asset.
TEST(IdLedgerCommandsTest, AFormerNameThatOnlyTheLedgerKeepsIsHandedOn)
{
	ReferenceWorld_T world("Книга3");
	world.WriteGun("Зброя/Лук.frt", kGuidB, {});
	world.WriteGun("Зброя/Арбалет.frt", kGuidA, {});
	test::rules::WriteFile(
		world.GetLedger(),
		FString::Format(
			"FormatVersion: 1\nEntries:\n  - {{ Retired: \"PlanGun:Дуга\", Canonical: {}, Kind: FormerName }}\n",
			kGuidB));
	world.Open(true);
	const auto named = [&world] (FStringView Name) { return world.Where(world.View().FindPrimary("PlanGun", Name)); };
	ASSERT_EQ(named("Дуга"), "/Project/Зброя/Лук.frt");
	(void)world.Run(MakeConsolidate(kGuidB, kGuidA));
	EXPECT_EQ(named("Дуга"), "/Project/Зброя/Арбалет.frt");
	EXPECT_EQ(named("Лук"), "/Project/Зброя/Арбалет.frt");
}

// The ledger says that the row Pistol of a table that is gone is the row Rifle here, where there is a Pistol as well: whoever
// writes the reference anew writes Rifle.
TEST(IdLedgerCommandsTest, ARowThatTheLedgerLeadsToAnotherOneIsWrittenAsThatOne)
{
	ReferenceWorld_T world("Книга4");
	world.WriteTable("Дані/Набої.frt", kGuidA, "  Pistol: {}\n  Rifle: {}\n");
	world.WriteTable("Дані/Інші.frt", kGuidB, "  Pistol: {}\n  Rifle: {}\n");
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Ammo: {}\n", RefTo(kOldGuid, {}, ", row: Pistol")));
	const auto idOf = [] (FStringView Guid, FStringView Row)
	{
		return FString::Format("{}#{:016x}", Guid, MakeRowId(Row));
	};
	test::rules::WriteFile(
		world.GetLedger(),
		FString::Format(
			"FormatVersion: 1\nEntries:\n  - {{ Retired: {}, Canonical: {}, Kind: Consolidation }}\n"
			"  - {{ Retired: \"{}\", Canonical: \"{}\", Kind: Alias }}\n",
			kOldGuid, kGuidA, idOf(kOldGuid, "Pistol"), idOf(kGuidA, "Rifle")));
	world.Open(true);
	ASSERT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Ammo: /Project/Дані/Набої.frt#Rifle (old)");
	const AssetOpOutcome_D refreshed = world.Run(MakeRefresh());
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Ammo: /Project/Дані/Набої.frt#Rifle")
		<< world.Read("Зброя/Лук.frt").CStr();
	(void)world.Undo(refreshed);
	(void)world.Run(MakeReplace(IdOf(kGuidA), IdOf(kGuidB)));
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Ammo: /Project/Дані/Інші.frt#Rifle")
		<< world.Read("Зброя/Лук.frt").CStr();
}


// ---------------- Extract materials ----------------


namespace
{
SAssetCommand MakeExtract (std::initializer_list<FStringView> Labels, FStringView To = {})
{
	SAssetCommand command = MakeCommand(AssetCommandKind_E::ExtractMaterials, {});
	for (const FStringView label : Labels)
	{
		command.Items.push_back(MakeItem(IdOf(kGuidA, label), {}, {}, To));
	}
	return command;
}
}


TEST(ExtractMaterialsTest, AnExtractedMaterialIsWhatTheModelsOwnWasAndASecondExtractionChangesNothing)
{
	ReferenceWorld_T world("Матеріали");
	world.WritePng("Арт/wood.png", kGuidB, 10u);
	world.WriteModel("Арт/Щит.gltf", kGuidA, { "Дерево=wood.png", "Залізо" });
	world.WriteGun(
		"Зброя/Лук.frt", kGuidC, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Дерево\"")));
	world.Open();
	const Files_T before = world.Capture();
	const std::vector<std::vector<uint8>> own = world.ValuesOf("/Project/Арт/Щит.gltf#material:Дерево");
	ASSERT_FALSE(own.empty());

	const AssetCommandPlan_D plan = world.Plan(MakeExtract({ "material:Дерево", "material:Залізо" }));
	EXPECT_EQ(
		DescribeChoices(plan),
		"material:Дерево -> /Project/Арт/Щит_Дерево.frt | material:Залізо -> /Project/Арт/Щит_Залізо.frt");
	const AssetOpOutcome_D done = world.Run(MakeExtract({ "material:Дерево" }));
	EXPECT_EQ(
		world.Read("Арт/Щит_Дерево.frt"),
		FString::Format(
			"$type: frt.Material\n$version: 4\nbase: {}\n",
			RefTo(kGuidA, "/Project/Арт/Щит.gltf", ", sub: \"material:Дерево\"")));
	const FString guid = world.ReadMeta("Арт/Щит_Дерево.frt").Guid.ToString();
	EXPECT_TRUE(world.Read("Арт/Щит.gltf.meta")
		.Contains(FString::Format("\"material:Дерево\": {}", RefTo(guid, "/Project/Арт/Щит_Дерево.frt"))))
		<< world.Read("Арт/Щит.gltf.meta").CStr();
	EXPECT_EQ(world.ValuesOf("/Project/Арт/Щит_Дерево.frt"), own) << "the picture does not change";
	EXPECT_EQ(world.Build("/Project/Арт/Щит.gltf"), "");

	const AssetCommandPlan_D again = world.Plan(MakeExtract({ "material:Дерево" }));
	EXPECT_EQ(DescribeChoices(again), "material:Дерево -> /Project/Арт/Щит_Дерево.frt (it has a file already)");
	EXPECT_TRUE(again.Op.Steps.empty());
	(void)world.Undo(done);
	EXPECT_EQ(world.ChangesSince(before), "");
}

TEST(ExtractMaterialsTest, ANewFileTakesNoNameThatIsTakenAndNoPlaceBehindALink)
{
	ReferenceWorld_T world("Імена");
	world.WriteModel("Арт/Щит.gltf", kGuidA, { "a/b", "a:b", "" });
	world.Write("Арт/Щит_a_b.frt", "$type: frt.Material\n$version: 4\n", kGuidB);
	test::rules::MakeDirectories(world.Tree.Tree.Root / "Деінде");
	ASSERT_TRUE(test::discovery::MakeJunction(world.Abs("Лінк"), world.Tree.Tree.Root / "Деінде"));
	world.Open();
	EXPECT_EQ(
		DescribeChoices(world.Plan(MakeExtract({ "material:a/b", "material:a:b", "material:#2" }))),
		"material:a/b -> /Project/Арт/Щит_a_b_1.frt | material:a:b -> /Project/Арт/Щит_a_b_2.frt | "
		"material:#2 -> /Project/Арт/Щит_2.frt");
	const auto refusal = [&world] (FStringView To) { return RefusalOf(world, MakeExtract({ "material:a/b" }, To)); };
	EXPECT_EQ(
		refusal("/Project/Лінк/Новий.frt"),
		"'/Project/Лінк/Новий.frt' cannot be the material's file: '/Project/Лінк' is a link to another place");
	EXPECT_EQ(
		refusal("/Project/Немає/Новий.frt"),
		"'/Project/Немає/Новий.frt' cannot be the material's file: '/Project/Немає' is no folder");
	EXPECT_EQ(
		refusal("/Project/Арт/Щит_a_b.frt"),
		"'/Project/Арт/Щит_a_b.frt' cannot be the material's file: it is there already");
	EXPECT_EQ(
		refusal("/Project/Арт/Новий.txt"),
		"'/Project/Арт/Новий.txt' cannot be the material's file: it is no path of a document that this command writes");
	EXPECT_TRUE(refusal("/Project/Арт/con.frt").Contains("is not a portable name"));
}


// A file that no scan takes would be made and never be there, and the model would lose its material.
TEST(ExtractMaterialsTest, AFileThatTheRulesLeaveOutIsNotMade)
{
	ReferenceWorld_T world("Правила");
	world.WriteModel("Арт/Щит.gltf", kGuidA, { "Дерево" });
	world.Tree.WriteProjectContent("Арт/Assets.yml", "FormatVersion: 1\nScan:\n  Exclude: [ \"*.frt\" ]\n");
	world.Tree.WriteProjectContent("Без/Assets.yml", "FormatVersion: 1\nTypes:\n  Exclude: [ frt.Material ]\n");
	world.Tree.WriteProjectContent("Тихо/Assets.yml", "FormatVersion: 1\nScan:\n  Quiet: [ \"*.frt\" ]\n");
	test::rules::MakeDirectories(world.Abs("Добре"));
	world.Open();
	const FString own = RefusalOf(world, MakeExtract({ "material:Дерево" }));
	EXPECT_TRUE(own.StartsWith("'/Project/Арт/Щит_Дерево.frt' cannot be the material's file: the rules leave it out: "))
		<< own.CStr();
	EXPECT_TRUE(own.Contains("Арт/Assets.yml")) << own.CStr();
	EXPECT_EQ(
		RefusalOf(world, MakeExtract({ "material:Дерево" }, "/Project/Без/Новий.frt")),
		"'/Project/Без/Новий.frt' cannot be the material's file: the rules leave out every Material there");
	(void)world.Run(MakeExtract({ "material:Дерево" }, "/Project/Добре/Новий.frt"));
	EXPECT_EQ(world.Build("/Project/Добре/Новий.frt"), "");
}

// Somebody wrote `Remap` as a list: what they meant by it is not for the command to throw away.
TEST(ExtractMaterialsTest, ARemapThatIsNoMapIsLeftToAPerson)
{
	ReferenceWorld_T world("Не мапа");
	world.WriteModel("Арт/Щит.gltf", kGuidA, { "Дерево" }, "SubAssets:\n  Remap:\n    - \"material:Дерево\"\n");
	world.Open();
	EXPECT_EQ(
		RefusalOf(world, MakeExtract({ "material:Дерево" })),
		"no material of '/Project/Арт/Щит.gltf' can be extracted: 'SubAssets.Remap' in its meta is no map: mend it by hand");
}


// ---------------- Confirm rename ----------------

TEST(ConfirmRenameTest, ARenamedMaterialOfAModelIsFoundAgain)
{
	ReferenceWorld_T world("Перейменовано");
	world.WriteModel("Арт/Щит.gltf", kGuidA, { "Дуб", "Залізо" });
	world.WriteGun(
		"Зброя/Лук.frt", kGuidC, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Дерево\"")));
	world.WriteGun(
		"Зброя/Меч.frt", kGuidD, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Залізо\"")));
	world.Open();
	ASSERT_EQ(world.CodesOf("Зброя/Лук.frt"), "REF005");
	const Files_T before = world.Capture();

	const AssetCommandPlan_D open = world.Plan(MakeConfirm(kGuidA), false);
	EXPECT_TRUE(open.Refusals.empty());
	EXPECT_EQ(DescribeChoices(open), "material:Дерево -> material:Дуб [material:Дуб]")
		<< "the iron one is in use, so it is none of the new ones";
	const AssetOpOutcome_D done = world.Run(MakeConfirm(kGuidA, "material:Дерево", "material:Дуб"));
	EXPECT_EQ(world.CodesOf("Зброя/Лук.frt"), "");
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Look: /Project/Арт/Щит.gltf#material:Дуб");
	EXPECT_EQ(
		RefusalOf(world, MakeConfirm(kGuidA)), "nothing refers to a part of '/Project/Арт/Щит.gltf' that is gone");
	(void)world.Undo(done);
	EXPECT_EQ(world.ChangesSince(before), "");
	EXPECT_EQ(world.CodesOf("Зброя/Лук.frt"), "REF005");
}

// "material:#0" is a material that has no name in the source, and may get one, or lose it. What the settings make does not.
TEST(ConfirmRenameTest, APartWithoutANameIsLikeAnyOther)
{
	const auto write = [] (const ReferenceWorld_T& World, FStringView Old, FStringView New)
	{
		World.WriteModel("Арт/Щит.gltf", kGuidA, { New });
		World.WritePng("Арт/Стара.png", kGuidB, 10u);
		World.WriteGun(
			"Зброя/Лук.frt", kGuidC,
			FString::Format(
				"Look: {}\nIcon: {}\n", RefTo(kGuidA, {}, FString::Format(", sub: \"{}\"", Old)),
				RefTo(kGuidB, {}, ", sub: \"variant:Мала\"")));
	};
	{
		ReferenceWorld_T world("Отримав назву");
		write(world, "material:#0", "Дуб");
		world.Open();
		EXPECT_EQ(
			DescribeChoices(world.Plan(MakeConfirm(kGuidA), false)), "material:#0 -> material:Дуб [material:Дуб]");
		(void)world.Run(MakeConfirm(kGuidA, "material:#0", "material:Дуб"));
		EXPECT_TRUE(world.EdgesOf("Зброя/Лук.frt").Contains("Look: /Project/Арт/Щит.gltf#material:Дуб"));
		EXPECT_EQ(
			DescribeChoices(world.Plan(MakeConfirm(kGuidB), false)),
			"variant:Мала (the file's settings make it, not its source)");
	}
	ReferenceWorld_T world("Втратив назву");
	write(world, "material:Дуб", "");
	world.Open();
	EXPECT_EQ(DescribeChoices(world.Plan(MakeConfirm(kGuidA), false)), "material:Дуб -> material:#0 [material:#0]");
	(void)world.Run(MakeConfirm(kGuidA, "material:Дуб", "material:#0"));
	EXPECT_TRUE(world.EdgesOf("Зброя/Лук.frt").Contains("Look: /Project/Арт/Щит.gltf#material:#0"));
}

// The meta names a part by the label that it has now: the file that is used for it, and its settings.
TEST(ConfirmRenameTest, WhatTheMetaSaysOfThePartIsSaidOfItsNewName)
{
	for (const bool bSecond : { false, true })
	{
		SCOPED_TRACE(bSecond ? "renamed before" : "the first time");
		const FStringView last = bSecond ? "material:Бук" : "material:Дерево";
		ReferenceWorld_T world("Рядки мети");
		world.Write(
			"Арт/Файл.frt",
			FString::Format(
				"$type: frt.Material\n$version: 4\nbase: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Дерево\"")),
			kGuidB);
		world.WriteModel(
			"Арт/Щит.gltf", kGuidA, { "Дуб", "Залізо" },
			FString::Format(
				"SubAssets:\n{}  Remap:\n    \"{}\": {}\n    \"material:Залізо\": {}\n  Overrides:\n    \"{}\": {{ MaxSize: 64 "
				"}}\n",
				bSecond ? "  Renamed:\n    \"material:Бук\": \"material:Дерево\"\n" : "", last, RefTo(kGuidB),
				RefTo(kGuidB), last));
		world.Open();
		const Files_T before = world.Capture();
		const AssetOpOutcome_D done = world.Run(MakeConfirm(kGuidA, last, "material:Дуб"));
		const FString meta = world.Read("Арт/Щит.gltf.meta");
		EXPECT_TRUE(meta.Contains(FString::Format("\"material:Дуб\": {}\n", RefTo(kGuidB)))) << meta.CStr();
		EXPECT_TRUE(meta.Contains("  Overrides:\n    \"material:Дуб\":\n      MaxSize: 64\n")) << meta.CStr();
		EXPECT_FALSE(meta.Contains("Бук")) << meta.CStr();
		EXPECT_LT(meta.View().Find("Дуб\": { $asset"), meta.View().Find("Залізо\": { $asset")) << "it keeps its place";
		EXPECT_TRUE(world.EdgesOf("Арт/Щит.gltf").Contains("SubAssets.Remap.material:Дуб: /Project/Арт/Файл.frt"))
			<< world.EdgesOf("Арт/Щит.gltf").CStr();
		EXPECT_EQ(world.Build("/Project/Арт/Щит.gltf"), "");
		(void)world.Undo(done);
		EXPECT_EQ(world.ChangesSince(before), "");
	}
}

TEST(ConfirmRenameTest, ALineOfARowKeepsItsForm)
{
	ReferenceWorld_T world("Рядок рядка");
	world.WriteCsv(
		"Дані/Ціни.csv", kGuidA, "Name,Damage\nCrossbow,3\n", "SubAssets:\n  Overrides:\n    Bow: { Note: 1 }\n");
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Ammo: {}\n", RefTo(kGuidA, {}, ", row: Bow")));
	world.Open();
	(void)world.Run(MakeConfirm(kGuidA, "row:Bow", "row:Crossbow"));
	const FString meta = world.Read("Дані/Ціни.csv.meta");
	EXPECT_TRUE(meta.Contains("  Overrides:\n    Crossbow:\n      Note: 1\n")) << meta.CStr();
	EXPECT_TRUE(meta.Contains("\"row:Crossbow\": \"row:Bow\"")) << meta.CStr();
}

// Somebody has given the new name a line already: that one is the newer word, and the old one is told of.
TEST(ConfirmRenameTest, ALineThatTheNewNameHasAlreadyStays)
{
	ReferenceWorld_T world("Два рядки");
	world.Write("Арт/Файл.frt", "$type: frt.Material\n$version: 4\n", kGuidB);
	world.Write("Арт/Другий.frt", "$type: frt.Material\n$version: 4\n", kGuidD);
	world.WriteModel(
		"Арт/Щит.gltf", kGuidA, { "Дуб" },
		FString::Format(
			"SubAssets:\n  Remap:\n    \"material:Дерево\": {}\n    \"material:Дуб\": {}\n", RefTo(kGuidB),
			RefTo(kGuidD)));
	world.WriteGun(
		"Зброя/Лук.frt", kGuidC, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Дерево\"")));
	world.Open();
	EXPECT_EQ(
		Join(world.Plan(MakeConfirm(kGuidA, "material:Дерево", "material:Дуб")).Notes),
		"'SubAssets.Remap' in the meta has a line for 'material:Дуб' already: the one for 'material:Дерево' stays as it is, "
		"and does nothing.");
	(void)world.Run(MakeConfirm(kGuidA, "material:Дерево", "material:Дуб"));
	EXPECT_TRUE(world.EdgesOf("Арт/Щит.gltf").Contains("SubAssets.Remap.material:Дуб: /Project/Арт/Другий.frt"));
}

// Oak became beech, which was confirmed, and is oak again: it has its own id, and nothing is left to say.
TEST(ConfirmRenameTest, ARenameThatIsTakenBackLeavesNoLine)
{
	ReferenceWorld_T world("Назад");
	world.WriteModel(
		"Арт/Щит.gltf", kGuidA, { "Дуб", "Клен" }, "SubAssets:\n  Renamed:\n    \"material:Бук\": \"material:Дуб\"\n");
	world.WriteGun(
		"Зброя/Лук.frt", kGuidC, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Дуб\"")));
	world.WriteGun(
		"Зброя/Меч.frt", kGuidD, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Бук\"")));
	world.Open();
	EXPECT_EQ(DescribeChoices(world.Plan(MakeConfirm(kGuidA), false)), "material:Бук -> material:Дуб [material:Дуб]")
		<< "its first name is in use, and by that it is known";
	EXPECT_EQ(
		RefusalOf(world, MakeConfirm(kGuidA, "material:Бук", "material:Клен")),
		"'material:Дуб' is what 'material:Бук' was first, and is in the file again: it can only be that")
		<< "two parts cannot have one id";
	(void)world.Run(MakeConfirm(kGuidA, "material:Бук", "material:Дуб"));
	EXPECT_FALSE(world.Read("Арт/Щит.gltf.meta").Contains("Renamed")) << world.Read("Арт/Щит.gltf.meta").CStr();
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Look: /Project/Арт/Щит.gltf#material:Дуб");
	EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Look: /Project/Арт/Щит.gltf#material:Дуб");
}

TEST(ConfirmRenameTest, ARenamedThatIsNoMapIsLeftToAPerson)
{
	ReferenceWorld_T world("Не мапа2");
	world.WriteModel("Арт/Щит.gltf", kGuidA, { "Дуб" }, "SubAssets:\n  Renamed: \"material:Дуб was Дерево\"\n");
	world.WriteGun(
		"Зброя/Лук.frt", kGuidC, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Дерево\"")));
	world.Open();
	EXPECT_EQ(
		RefusalOf(world, MakeConfirm(kGuidA, "material:Дерево", "material:Дуб")),
		"no rename in '/Project/Арт/Щит.gltf' can be confirmed: 'SubAssets.Renamed' in its meta is no map: mend it by hand");
}

TEST(ConfirmRenameTest, WhereTwoMayBeMeantAPersonSaysWhich)
{
	ReferenceWorld_T world("Два");
	world.WriteModel("Арт/Щит.gltf", kGuidA, { "Дуб", "Сталь" });
	world.WriteGun(
		"Зброя/Лук.frt", kGuidC, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Дерево\"")));
	world.WriteGun(
		"Зброя/Меч.frt", kGuidD, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Залізо\"")));
	world.Open();
	EXPECT_EQ(
		DescribeChoices(world.Plan(MakeConfirm(kGuidA), false)),
		"material:Дерево [material:Дуб | material:Сталь] | material:Залізо [material:Дуб | material:Сталь]");
	(void)world.Run(MakeConfirm(kGuidA), AssetOpState_E::Refused);
	{
		ReferenceWorld_T one("Один новий");
		one.WriteModel("Арт/Щит.gltf", kGuidA, { "Дуб" });
		one.WriteGun(
			"Зброя/Лук.frt", kGuidC, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Дерево\"")));
		one.WriteGun(
			"Зброя/Меч.frt", kGuidD, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Залізо\"")));
		one.Open();
		EXPECT_EQ(
			DescribeChoices(one.Plan(MakeConfirm(kGuidA), false)),
			"material:Дерево [material:Дуб] | material:Залізо [material:Дуб]")
			<< "one new label cannot be both of the old ones";
	}

	const auto refusal = [&world] (std::vector<std::pair<FStringView, FStringView>> Pairs)
	{
		SAssetCommand command = MakeCommand(AssetCommandKind_E::ConfirmRename, {});
		for (const auto& [old, label] : Pairs)
		{
			command.Items.push_back(MakeItem(IdOf(kGuidA), {}, old, label));
		}
		return RefusalOf(world, command);
	};
	EXPECT_EQ(
		refusal({ { "material:Дерево", "material:Дуб" }, { "material:Залізо", "material:Дуб" } }),
		"'material:Дуб' cannot be the new name of two parts");
	EXPECT_EQ(refusal({ { "material:Дерево", "material:Скло" } }), "'/Project/Арт/Щит.gltf' has no 'material:Скло'");
	EXPECT_EQ(
		refusal({ { "material:Дуб", "material:Сталь" } }),
		"'/Project/Арт/Щит.gltf' still has 'material:Дуб': nothing was renamed");
	EXPECT_EQ(refusal({ { "material:Дерево", "mesh:0" } }), "'/Project/Арт/Щит.gltf' has no 'mesh:0'");
}

TEST(ConfirmRenameTest, AKeyThatWasRenamedInACsvTableResolvesWithRef006)
{
	ReferenceWorld_T world("Ключ");
	world.WriteCsv("Дані/Ціни.csv", kGuidA, "Name,Damage\nCrossbow,3\nRifle,4\n");
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Ammo: {}\n", RefTo(kGuidA, {}, ", row: Bow")));
	world.WriteGun("Зброя/Меч.frt", kGuidD, "Ammo: \"DataTable:Ціни#Bow\"\n");
	world.WriteGun("Зброя/Спис.frt", kGuidE, FString::Format("Ammo: {}\n", RefTo(kGuidA, {}, ", row: Rifle")));
	world.Open();
	ASSERT_EQ(world.CodesOf("Зброя/Лук.frt"), "REF002");
	const AssetCommandPlan_D open = world.Plan(MakeConfirm(kGuidA), false);
	EXPECT_EQ(DescribeChoices(open), "row:Bow -> row:Crossbow [row:Crossbow]");
	ASSERT_EQ(open.Choices.size(), 1u);
	EXPECT_EQ(open.Choices.front().Uses, 2u) << "the one by name as well";

	// A person says a key, and need not know what the meta calls it.
	(void)world.Run(MakeConfirm(kGuidA, "Bow", "Crossbow"));
	EXPECT_TRUE(world.Read("Дані/Ціни.csv.meta").Contains("\"row:Crossbow\": \"row:Bow\""))
		<< world.Read("Дані/Ціни.csv.meta").CStr();
	EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Ammo: /Project/Дані/Ціни.csv#Crossbow (old)");
	EXPECT_EQ(world.CodesOf("Зброя/Меч.frt"), "REF006");
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Ammo: /Project/Дані/Ціни.csv#Crossbow");
}

TEST(ConfirmRenameTest, BeforeTheCodeHasBeenReadItIsSaid)
{
	ReferenceWorld_T world("Код не читано2");
	world.WriteCsv("Дані/Ціни.csv", kGuidA, "Name,Damage\nCrossbow,3\n");
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Ammo: {}\n", RefTo(kGuidA, {}, ", row: Bow")));
	world.Open();
	world.CodeUses = nullptr;
	const AssetCommandPlan_D plan = world.Plan(MakeConfirm(kGuidA), false);
	EXPECT_EQ(DescribeChoices(plan), "row:Bow -> row:Crossbow [row:Crossbow]");
	EXPECT_EQ(Join(plan.Notes), "The source code has not been read yet: what it names is not listed.");
}

// Bow became Crossbow, which was confirmed, and now Crossbow is Arbalest. Whoever says either is to find it.
TEST(ConfirmRenameTest, ASecondRenameKeepsTheFirstIdAndWhoeverSaysTheNameBetweenSaysTheNewOne)
{
	ReferenceWorld_T world("Двічі");
	world.WriteCsv(
		"Дані/Ціни.csv", kGuidA, "Name,Damage\nArbalest,3\n",
		"# ціни\nSubAssets:\n  Renamed:\n    \"row:Crossbow\": \"row:Bow\"\n");
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("# лук\nAmmo: {}\n", RefTo(kGuidA, {}, ", row: Bow")));
	world.WriteGun("Зброя/Меч.frt", kGuidD, FString::Format("# меч\nAmmo: {}\n", RefTo(kGuidA, {}, ", row: Crossbow")));
	world.WriteGun("Зброя/Спис.frt", kGuidE, "Ammo: \"DataTable:Ціни#Crossbow\"\n");
	world.Open();
	const Files_T before = world.Capture();
	const AssetCommandPlan_D open = world.Plan(MakeConfirm(kGuidA), false);
	EXPECT_EQ(DescribeChoices(open), "row:Crossbow -> row:Arbalest [row:Arbalest]");
	EXPECT_EQ(
		Join(open.Notes),
		"These say a name that the part had in between, and have to be changed by hand: '/Project/Зброя/Спис.frt'. | "
		"The # comments go in '/Project/Дані/Ціни.csv.meta', '/Project/Зброя/Меч.frt': a file that the engine writes keeps "
		"none, only what stands under $note.")
		<< "a dialog asks with this plan, and nobody sees the next one";
	const AssetCommandPlan_D plan = world.Plan(MakeConfirm(kGuidA, "row:Crossbow", "row:Arbalest"));
	EXPECT_EQ(Join(plan.Notes), Join(open.Notes));

	const AssetOpOutcome_D done = world.Run(MakeConfirm(kGuidA, "row:Crossbow", "row:Arbalest"));
	const FString meta = world.Read("Дані/Ціни.csv.meta");
	EXPECT_TRUE(meta.Contains("\"row:Arbalest\": \"row:Bow\"")) << meta.CStr();
	EXPECT_FALSE(meta.Contains("Crossbow")) << meta.CStr();
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Ammo: /Project/Дані/Ціни.csv#Arbalest");
	EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Ammo: /Project/Дані/Ціни.csv#Arbalest");
	(void)world.Undo(done);
	EXPECT_EQ(world.ChangesSince(before), "");
}


TEST(ConfirmRenameTest, ASecondRenameOfAMaterialDoesTheSame)
{
	ReferenceWorld_T world("Двічі модель");
	world.WriteModel(
		"Арт/Щит.gltf", kGuidA, { "Сосна" }, "SubAssets:\n  Renamed:\n    \"material:Дуб\": \"material:Дерево\"\n");
	world.WriteGun(
		"Зброя/Лук.frt", kGuidC, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Дерево\"")));
	world.WriteGun(
		"Зброя/Меч.frt", kGuidD, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Дуб\"")));
	world.Open();
	EXPECT_EQ(
		DescribeChoices(world.Plan(MakeConfirm(kGuidA), false)), "material:Дуб -> material:Сосна [material:Сосна]");
	(void)world.Run(MakeConfirm(kGuidA, "material:Дуб", "material:Сосна"));
	EXPECT_TRUE(world.Read("Арт/Щит.gltf.meta").Contains("\"material:Сосна\": \"material:Дерево\""));
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Look: /Project/Арт/Щит.gltf#material:Сосна");
	EXPECT_TRUE(world.EdgesOf("Зброя/Меч.frt").StartsWith("Look: /Project/Арт/Щит.gltf#material:Сосна"))
		<< world.EdgesOf("Зброя/Меч.frt").CStr();
}


// ---------------- A stop at any step ----------------


namespace
{
struct Case_D
{
	const char* Name;
	std::function<void(const ReferenceWorld_T&)> Write;
	SAssetCommand Command;
};


std::vector<Case_D> MakeCases ()
{
	std::vector<Case_D> cases;
	cases.push_back({ "consolidate", &WritePictures, MakeConsolidate(kGuidB, kGuidA) });
	cases.push_back({
		"replace",
		[] (const ReferenceWorld_T& World)
		{
			WritePictures(World);
			World.WriteGun("Зброя/Лук2.frt", kGuidF, FString::Format("Icon: {}\n", RefTo(kGuidB)));
		}, MakeReplace(IdOf(kGuidB), IdOf(kGuidA), true)
	});
	cases.push_back({ "refresh", &WriteStale, MakeRefresh() });
	cases.push_back({
		"prune", [] (const ReferenceWorld_T& World)
	{
		World.WritePng("Арт/Нова.png", kGuidA, 90u, FString::Format("Aliases:\n  - {}\n", kOldGuid));
	},
		MakePrune(kGuidA)
	});
	cases.push_back({
		"extract",
		[] (const ReferenceWorld_T& World) { World.WriteModel("Арт/Щит.gltf", kGuidA, { "Дерево", "Залізо" }); },
		MakeExtract({ "material:Дерево", "material:Залізо" })
	});
	cases.push_back({
		"confirm",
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

// Every step of the operation is done: what it writes is there, what it trashes is not.
void ExpectDone (const ReferenceWorld_T& World, const SAssetOp& Op)
{
	for (const SAssetOpStep& step : Op.Steps)
	{
		const FStringView relative = step.Path.View().RightChop(FStringView("/Project/").Len());
		if (step.Kind == EAssetOpStep::Trash)
		{
			EXPECT_FALSE(World.Exists(relative)) << step.Path.CStr();
			continue;
		}
		ASSERT_EQ(step.Kind, EAssetOpStep::WriteFile);
		EXPECT_EQ(platform::ReadFileBytes(World.Abs(relative)), step.Bytes) << step.Path.CStr();
	}
}
}


TEST(ReferenceCommandsTest, AStopAtAnyStepEndsWholeAndIsUndoneWhole)
{
	for (const Case_D& test : MakeCases())
	{
		size_t steps = 1u;
		for (uint32 stop = 0u; stop <= steps; ++stop)
		{
			SCOPED_TRACE(FString::Format("{} stopped after step {}", test.Name, stop).CStr());
			ReferenceWorld_T world(FString::Format("Стоп {} {}", test.Name, stop));
			test.Write(world);
			world.Open();
			const Files_T before = world.Capture();
			CAssetWriter& writer = *world.Repairs().GetWriterOf(ProjectMountId);
			writer.SetStopAfterStepForTest(stop);
			const AssetOpOutcome_D stopped = world.Run(test.Command, AssetOpState_E::Unfinished);
			steps = stopped.Op.Steps.size();
			ASSERT_GT(steps, 0u);
			writer.SetStopAfterStepForTest(~0u);

			AssetOpOutcome_D retried;
			world.Repairs().SubmitRetry(
				ProjectMountId, stopped.Op.Id, [&retried] (const AssetOpOutcome_D& Outcome) { retried = Outcome; });
			ASSERT_TRUE(world.Repairs().WaitForOps(60.0));
			world.Settle();
			ASSERT_EQ(retried.State, AssetOpState_E::Applied);
			ASSERT_EQ(world.Told->size(), 2u) << "whoever began it is told of its end";
			const AssetOpOutcome_D done = world.Told->back();
			ExpectDone(world, stopped.Op);
			(void)world.Undo(done);
			EXPECT_EQ(world.ChangesSince(before), "");
		}
	}
}


// ---------------- Any row of commands ----------------


namespace
{
// How many rounds: a few in every run, more by the environment.
[[nodiscard]] uint32 GetRounds ()
{
	const std::optional<FString> text = platform::GetEnvironmentValue("FRT_RANDOM_REFERENCES");
	return text.has_value() ? text->TryParse<uint32>().value_or(1u) : 12u;
}


/**
 * Pictures, guns that refer to them, and what each reference has to find, whatever is done to them: a consolidation leads all of
 * one picture's references to another, a replacement too, and nothing else changes where one leads.
 */
class Model_T
{
public:
	explicit Model_T (uint32 Seed)
		: Random(Seed)
	{}

	[[nodiscard]] uint32 Roll (size_t Count) { return static_cast<uint32>(Random() % static_cast<uint32>(Count)); }

	[[nodiscard]] static FString MakeGuid (char Kind, size_t Index)
	{
		return FString::Format("{}{:07x}000040008000000000000000", Kind, Index + 1u);
	}

	void Write (const ReferenceWorld_T& World)
	{
		for (size_t index = 0u; index < 6u; ++index)
		{
			const FString guid = MakeGuid('a', index);
			World.WritePng(FString::Format("Арт/П{}.png", index), guid, static_cast<uint8>(index * 20u));
			Pictures.push_back(guid);
		}
		for (size_t index = 0u; index < 5u; ++index)
		{
			FString fields = FString::Format(
				"Look: {}\nAmmo: {}\nMore:\n",
				RefTo(kGuidC, {}, FString::Format(", sub: \"material:М{}\"", index % kPartCount)),
				RefTo(kGuidD, {}, FString::Format(", row: Old{}", index % kPartCount)));
			std::vector<FString>& wanted = Guns.emplace_back();
			for (uint32 entry = 0u; entry < 3u; ++entry)
			{
				const size_t picture = Roll(Pictures.size());
				const bool bHint = Roll(2u) == 0u;
				fields += FString::Format(
					"  - {}\n",
					RefTo(Pictures[picture], bHint ? FString::Format("/Project/Арт/П{}.png", picture) : FString()));
				wanted.push_back(Pictures[picture]);
			}
			World.WriteGun(FString::Format("Зброя/З{}.frt", index), MakeGuid('b', index), fields);
		}
		World.WriteModel("Арт/Модель.gltf", kGuidC, { "М0", "М1", "М2" });
		World.WriteCsv("Дані/Ряд.csv", kGuidD, "Name,Damage\nNew0,1\nNew1,2\nNew2,3\n");
	}

	// A command, and what it does to the wanted ends of the references.
	[[nodiscard]] SAssetCommand MakeStepCommand ()
	{
		const uint32 kind = Roll(8u);
		const uint32 part = Roll(kPartCount);
		if (kind == 6u)
		{
			Extracted.insert(part);
			return MakeCommand(
				AssetCommandKind_E::ExtractMaterials,
				{ MakeItem(IdOf(kGuidC, FString::Format("material:М{}", part))) });
		}
		if (kind == 7u && Confirmed.insert(part).second)
		{
			return MakeConfirm(kGuidD, FString::Format("row:Old{}", part), FString::Format("row:New{}", part));
		}
		const size_t one = Roll(Pictures.size());
		const size_t other = (one + 1u + Roll(Pictures.size() - 1u)) % Pictures.size();
		if (kind < 4u && Pictures.size() > 2u)
		{
			const FString gone = Pictures[one];
			const FString taker = Pictures[other];
			for (std::vector<FString>& gun : Guns)
			{
				std::ranges::replace(gun, gone, taker);
			}
			if (kind < 2u)
			{
				Pictures.erase(Pictures.begin() + static_cast<ptrdiff_t>(one));
				return MakeConsolidate(gone, taker);
			}
			return MakeReplace(IdOf(gone), IdOf(taker));
		}
		return kind == 4u ? MakePrune(Pictures[one]) : MakeRefresh("/Project", Roll(2u) == 0u);
	}

	void ExpectHolds (const ReferenceWorld_T& World) const
	{
		for (size_t index = 0u; index < Guns.size(); ++index)
		{
			// The text itself, since the registry knows one place of several that lead to the same.
			const FString text = World.Read(FString::Format("Зброя/З{}.frt", index));
			std::vector<FString> found;
			for (const FStringView part : text.Split("$asset: "))
			{
				if (const std::optional<SGuid> guid = SGuid::Parse(part.Left(32u)))
				{
					found.push_back(World.Where(SAssetId { *guid, 0u }));
				}
			}
			std::vector<FString> wanted { "/Project/Арт/Модель.gltf", "/Project/Дані/Ряд.csv" };
			for (const FString& picture : Guns[index])
			{
				wanted.push_back(World.Where(IdOf(picture)));
			}
			ASSERT_EQ(Join(found), Join(wanted)) << "gun " << index;
			ASSERT_FALSE(Join(wanted).Contains("nothing"));
		}
		ASSERT_EQ(World.CountProblems(kRef001), 0u);
		for (uint32 part = 0u; part < kPartCount; ++part)
		{
			const FString material = FString::Format("material:М{}", part);
			ASSERT_EQ(World.Where(IdOf(kGuidC, material)), FString::Format("/Project/Арт/Модель.gltf#{}", material));
			ASSERT_EQ(World.Exists(FString::Format("Арт/Модель_М{}.frt", part)), Extracted.contains(part));
			ASSERT_EQ(
				World.Where(IdOf(kGuidD, FString::Format("row:Old{}", part))),
				Confirmed.contains(part) ? FString::Format("/Project/Дані/Ряд.csv#New{}", part) : FString("nothing"));
		}
	}

	static constexpr uint32 kPartCount = 3u;   // the model's materials, and the table's rows

	std::mt19937 Random;
	std::set<uint32> Extracted;
	std::set<uint32> Confirmed;
	std::vector<FString> Pictures;            // that are there
	std::vector<std::vector<FString>> Guns;   // the picture that each of a gun's references has to find
};
}


TEST(ReferenceCommandsTest, AnyRowOfCommandsLeadsEveryReferenceWhereItShouldAndIsUndoneWhole)
{
	uint32 stopped = 0u;
	for (uint32 seed = 1u; seed <= GetRounds(); ++seed)
	{
		SCOPED_TRACE(FString::Format("seed {}", seed).CStr());
		Model_T model(seed);
		ReferenceWorld_T world(FString::Format("Випадок {}", seed));
		model.Write(world);
		world.Open();
		model.ExpectHolds(world);
		std::vector<Files_T> states { world.Capture() };
		std::vector<AssetOpOutcome_D> done;
		for (uint32 step = 0u; step < 8u; ++step)
		{
			SCOPED_TRACE(FString::Format("step {}", step).CStr());
			const SAssetCommand command = model.MakeStepCommand();
			// Now and then the PC goes off in the middle, and what was begun is finished afterwards.
			CAssetWriter& writer = *world.Repairs().GetWriterOf(ProjectMountId);
			writer.SetStopAfterStepForTest(model.Roll(3u) == 0u ? model.Roll(4u) : ~0u);
			AssetOpOutcome_D outcome = world.Run(command, std::nullopt);
			writer.SetStopAfterStepForTest(~0u);
			if (outcome.State == AssetOpState_E::Unfinished)
			{
				world.Repairs().SubmitRetry(ProjectMountId, outcome.Op.Id, {});
				ASSERT_TRUE(world.Repairs().WaitForOps(60.0));
				world.Settle();
				outcome = world.Told->back();
				++stopped;
			}
			ASSERT_EQ(outcome.State, AssetOpState_E::Applied)
				<< static_cast<uint32>(command.Kind) << " "
				<< (outcome.Problems.empty() ? "" : outcome.Problems.front().Message.CStr());
			model.ExpectHolds(world);
			if (HasFatalFailure())
			{
				return;
			}
			if (!outcome.Op.Steps.empty())
			{
				done.push_back(std::move(outcome));
				states.push_back(world.Capture());
			}
		}
		while (!done.empty())
		{
			states.pop_back();
			(void)world.Undo(done.back());
			done.pop_back();
			ASSERT_EQ(world.ChangesSince(states.back()), "");
		}
	}
	EXPECT_GT(stopped, 0u);
}
#endif
