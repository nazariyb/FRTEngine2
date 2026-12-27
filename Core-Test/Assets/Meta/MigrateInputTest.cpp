// `migrate documents`, part documents.input (Assets/Meta/MigrateInput.h; AssetManager-Design §14.4, §14.8), in process over
// small projects through a real registry opened as `migrate` opens it (a writer with the recording provider, or for a dry
// run a reader). Invariants:
// - the fly camera's files become the documents of FlyInputFiles.h byte for byte in one op, each file and meta moved (the
//   GUID kept, the old path in FormerPaths), an action whose file says another name reported, an override written where a
//   map's kind is not its action's; a second run writes nothing, a dry run writes nothing and prints the same plan;
// - stopped after any journalled step and rolled forward by the next process, the files are those of a run that was not
//   stopped, and the run after it finds nothing to do; what the documents leave out of the old files was said by then;
// - a document that names a moved map or action gets its new path as the hint, and nothing else of it changes;
// - an action a map names that has no file is made, with the kind of the first map by path and the same GUID in every
//   project of one salt; a map that disagrees gets an override and a line; actions in another order than by name, unknown
//   keys and comments are reported line by line;
// - a map with an empty, repeated or `$` action name, one with a line that cannot be told the meaning of, one whose action
//   is refused, ambiguous or no input action, or has no file and a name no file can have or no scan reads, a file whose `.frt`
//   exists, is another legacy file's too or is left out by the rules, one whose GUID another asset has too, and one with no meta
//   are refused with their line and left as they are, while the others move; an action is made for no refused map, and no
//   operation is left half done; a document past the journal's limit stops the root;
// - an action is made in the folder that is there, however the map spells it, and in one folder when two maps spell a new one
//   in two ways;
// - in a root that records documents.input, a legacy file that arrives later is MIG002, and running the part again moves it,
//   finding its actions where they moved to; one that comes back beside the document it became is MIG002 too, and its message
//   says to delete it, which the part never does;
// - an action whose name has a dot is the file of that name.
// Every tree holds at most fourteen files, in temp directories with non-ASCII names. Dev only: the migration is a dev tool.
#include <gtest/gtest.h>

#include "TestCommon.h"

#if FRT_WITH_DEV_TOOLS
#include <algorithm>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <system_error>
#include <vector>

#include "../../Input/FlyInputFiles.h"
#include "../Rules/RulesTestUtils.h"
#include "Assets/Vcs/RecordingVcsProvider.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRef.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MigrateInput.h"
#include "Assets/Meta/Migrations.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Input/InputActionData.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileMove.h"
#include "Platform/FileSystem.h"
#include "Reflect/ReflectMacros.h"
#include "Text/JsonWriter.h"

using namespace frt;
using namespace frt::assets;
using frt::test::CRecordingVcsProvider;
using frt::test::rules::CRulesTree;


namespace migrateinputtest
{
// A game's data asset that names an input map and an action.
struct SPilot
{
	TSoftAssetRef<input::SInputActionMapData> Map;
	TSoftAssetRef<input::SInputActionData> Fire;
};
}


FRT_DECLARE_TYPE(migrateinputtest::SPilot, "MigrateInputTest.Pilot");

FRT_REFLECT_STRUCT(migrateinputtest::SPilot, meta::DataAsset)
	FRT_FIELD(Map)
	FRT_FIELD(Fire)
FRT_REFLECT_END()


namespace
{
namespace flyinput = frt::test::flyinput;

constexpr FStringLiteral Salt = "Керування";
constexpr FStringLiteral MapGuid = "1b0c2d3e4f5a46b7889900aabbccdd11";
constexpr FStringLiteral OtherMapGuid = "1b0c2d3e4f5a46b7889900aabbccdd12";
constexpr FStringLiteral JumpGuid = "2c0c2d3e4f5a46b7889900aabbccdd13";
constexpr FStringLiteral FireGuid = "2c0c2d3e4f5a46b7889900aabbccdd14";
constexpr FStringLiteral PilotGuid = "3d0c2d3e4f5a46b7889900aabbccdd15";

constexpr FStringLiteral ButtonDocument = "$type: frt.InputAction\n$version: 2\nKind: Button\n";
constexpr FStringLiteral AxisDocument = "$type: frt.InputAction\n$version: 2\nKind: Axis\n";

FString ReadText (const std::filesystem::path& Path)
{
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytesUncached(Path);
	return bytes.has_value()
		? FString(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())))
		: FString();
}


// Every file below Root but its Local/ (the writer's journal, the registry's state): its bytes and modification time.
struct SFileState
{
	FString Bytes;
	std::filesystem::file_time_type Time;

	[[nodiscard]] bool operator== (const SFileState& Other) const = default;
};


std::map<std::filesystem::path, SFileState> SnapshotFiles (const std::filesystem::path& Root)
{
	std::map<std::filesystem::path, SFileState> files;
	std::error_code ec;
	for (const std::filesystem::directory_entry& entry : std::filesystem::recursive_directory_iterator(Root, ec))
	{
		const std::filesystem::path relative = entry.path().lexically_relative(Root);
		if (entry.is_regular_file(ec) && !relative.empty() && *relative.begin() != FStringView("Local").ToPath())
		{
			files[relative] = { ReadText(entry.path()), entry.last_write_time(ec) };
		}
	}
	return files;
}

// The same without the times, for two trees that should hold the same files.
std::map<std::filesystem::path, FString> ReadFiles (const std::filesystem::path& Root)
{
	std::map<std::filesystem::path, FString> files;
	for (const auto& [path, state] : SnapshotFiles(Root))
	{
		files[path] = state.Bytes;
	}
	return files;
}


class CInputProject
{
public:
	explicit CInputProject (FStringView Name)
		: Tree(Name)
	{}

	[[nodiscard]] std::filesystem::path Root () const { return Tree.Tree.ProjectDir(); }

	[[nodiscard]] std::filesystem::path Abs (FStringView Relative) const
	{
		return Tree.Tree.ProjectContent() / Relative.ToPath();
	}

	void Write (FStringView Relative, FStringView Bytes) const { test::rules::WriteFile(Abs(Relative), Bytes); }

	void WriteAsset (FStringView Relative, FStringView Bytes, FStringView Guid) const
	{
		Write(Relative, Bytes);
		Write(FString::Format("{}.meta", Relative), FString::Format("FormatVersion: 1\nGuid: {}\n", Guid));
	}

	void WriteFlyInput () const
	{
		for (const flyinput::SFlyInputFile& action : flyinput::Actions)
		{
			WriteAsset(FString::Format("Input/{}{}", action.Name, action.Extension), action.Text, action.Guid);
		}
		WriteAsset(
			FString::Format("Input/{}{}", flyinput::Map.Name, flyinput::Map.Extension), flyinput::Map.Text,
			flyinput::Map.Guid);
	}

	[[nodiscard]] FString Read (FStringView Relative) const { return ReadText(Abs(Relative)); }

	[[nodiscard]] bool Exists (FStringView Relative) const
	{
		std::error_code ec;
		return std::filesystem::exists(Abs(Relative), ec);
	}

	[[nodiscard]] SAssetMeta ReadMeta (FStringView Relative) const
	{
		SMetaParseResult parsed;
		ParseMeta(Read(FString::Format("{}.meta", Relative)), parsed);
		EXPECT_EQ(parsed.State, EMetaParseState::Ok) << Relative.ToStdString();
		return parsed.Meta;
	}

	CRulesTree Tree;
};


class CCollectedOutput final : public IMigrateOutput
{
public:
	virtual void Print (FStringView Line) override { Lines.emplace_back(Line); }
	virtual void PrintJson (const json::CJsonObject& Object) override { Json.push_back(Object.ToString()); }
	virtual void PrintError (FStringView Line) override { Lines.emplace_back(Line); }

	[[nodiscard]] bool Has (FStringView Text) const
	{
		return std::any_of(Lines.begin(), Lines.end(), [&] (const FString& Line) { return Line.Contains(Text); });
	}

	[[nodiscard]] FString Joined () const
	{
		FString text;
		for (const FString& line : Lines)
		{
			text += line;
			text += '\n';
		}
		return text;
	}

	std::vector<FString> Lines;
	std::vector<FString> Json;
};


jobs::SWorkerPoolDesc MakePoolDesc ()
{
	jobs::SWorkerPoolDesc desc;
	desc.ThreadCount = 2u;
	desc.Name = "Migrate Input Test";
	return desc;
}


// The registry `migrate` opens in AssetTool: a writer that repairs, or for a dry run a reader that writes nothing.
class CMigrateRig
{
public:
	CMigrateRig (const CInputProject& Project, bool bWriter)
		: Pool(MakePoolDesc())
		, Root(Project.Root())
		, bDryRun(!bWriter)
	{
		Lifecycle.Providers = { { ProjectMountId, &Vcs } };
		Lifecycle.ProjectSalt = FString(Salt);
		Lifecycle.bRepairs = bWriter;
		Desc.Mounts = std::make_shared<const CMountTable>(Project.Tree.Resolve());
		Desc.Pool = &Pool;
		Desc.bWriter = bWriter;
		Desc.bLoadSnapshots = false;
		Desc.bSnapshotAtShutDown = false;
		Desc.Lifecycle = &Lifecycle;
		Registry = std::make_unique<CAssetRegistry>(Desc);
		Registry->Start();
		EXPECT_TRUE(Registry->WaitForInitialScan(60.0));
		Vcs.ClearCalls();
	}

	~CMigrateRig () { Registry->ShutDown(); }

	CMigrateRig (const CMigrateRig&) = delete;
	CMigrateRig& operator= (const CMigrateRig&) = delete;

	[[nodiscard]] CAssetWriter* Writer () const
	{
		return Registry->GetRepairs() != nullptr ? Registry->GetRepairs()->GetWriterOf(ProjectMountId) : nullptr;
	}

	[[nodiscard]] SMigrateResult Run ()
	{
		SMigrateContext context;
		context.Root = Root;
		context.RootMountPath = "/Project";
		context.Mounts = Desc.Mounts.get();
		context.OwnMounts = OwnMounts;
		context.Registry = Registry.get();
		context.Provider = &Vcs;
		context.Writer = Writer();
		context.bDryRun = bDryRun;
		context.Output = &Output;
		context.ProjectSalt = Salt;
		return MigrateDocumentsInput(context);
	}

	// The record a mount path resolves to now (through FormerPaths too), as the registry reads the disk after the step.
	[[nodiscard]] std::optional<SAssetData> Resolve (FStringView MountPath) const
	{
		const CRegistryView& view = Registry->Live();
		const std::optional<SRecordId> record = view.FindByPath(MountPath);
		SAssetData data;
		return record.has_value() && view.GetRecord(*record, data) ? std::optional<SAssetData>(data) : std::nullopt;
	}

	[[nodiscard]] std::vector<SDiagnostic> Validate () const
	{
		SValidateOptions options;
		options.Mounts = Desc.Mounts.get();
		options.Scope = { ProjectMountId };
		std::vector<SDiagnostic> problems;
		RunValidation(Registry->Live(), options, problems);
		return problems;
	}

	static constexpr MountId OwnMounts[] = { ProjectMountId };
	jobs::CWorkerPool Pool;
	CRecordingVcsProvider Vcs;
	SLifecycleDesc Lifecycle;
	SAssetRegistryDesc Desc;
	std::unique_ptr<CAssetRegistry> Registry;
	std::filesystem::path Root;
	CCollectedOutput Output;
	bool bDryRun = false;
};


// What a result says, for failure messages.
FString Describe (const SMigrateResult& Result)
{
	FString text =
		FString::Format("changed {}, complete {}, error '{}'", Result.Changed, Result.bComplete, Result.Error);
	for (const FString& refused : Result.Refused)
	{
		text += FString::Format("\n  refused {}", refused);
	}
	for (const SDiagnostic& problem : Result.Problems)
	{
		text += FString::Format(
			"\n  [{}] {}:{} {}", FormatDiagnosticCode(problem.Code), problem.Subject, problem.Line, problem.Message);
	}
	return text;
}

// The problem about Subject that says Text, if any.
const SDiagnostic* FindProblem (const SMigrateResult& Result, FStringView Subject, FStringView Text)
{
	for (const SDiagnostic& problem : Result.Problems)
	{
		if (problem.Subject == Subject && problem.Message.View().Contains(Text))
		{
			return &problem;
		}
	}
	return nullptr;
}

// A project's migration with the writer: what one test's assertions start from.
SMigrateResult Migrate (const CInputProject& Project, CCollectedOutput* OutOutput = nullptr)
{
	CMigrateRig rig(Project, true);
	SMigrateResult result = rig.Run();
	if (OutOutput != nullptr)
	{
		*OutOutput = rig.Output;
	}
	return result;
}

void ExpectFlyDocuments (const CInputProject& Project, FStringView Context = {})
{
	const auto expect = [&] (const flyinput::SFlyInputFile& File)
	{
		const FString legacy = FString::Format("Input/{}{}", File.Name, File.Extension);
		const FString document = FString::Format("Input/{}.frt", File.Name);
		EXPECT_FALSE(Project.Exists(legacy) || Project.Exists(FString::Format("{}.meta", legacy)))
			<< legacy.CStr() << " " << Context.ToStdString();
		EXPECT_EQ(Project.Read(document), FStringView(File.Document)) << Context.ToStdString();
		const SAssetMeta meta = Project.ReadMeta(document);
		EXPECT_EQ(meta.Guid.ToString(), FStringView(File.Guid)) << document.CStr() << " " << Context.ToStdString();
		EXPECT_EQ(meta.FormerPaths, (std::vector<FString> { FString::Format("/Project/{}", legacy) }))
			<< document.CStr() << " " << Context.ToStdString();
	};
	for (const flyinput::SFlyInputFile& action : flyinput::Actions)
	{
		expect(action);
	}
	expect(flyinput::Map);
}
}


TEST(MigrateInputTest, TheFlyCamerasFilesBecomeTheirDocumentsInOneMoveAndASecondRunChangesNothing)
{
	CInputProject project("Вхідні дії");
	project.WriteFlyInput();
	{
		CMigrateRig rig(project, true);
		const SMigrateResult result = rig.Run();
		EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
		EXPECT_EQ(result.Changed, 5u) << Describe(result).CStr();
		EXPECT_TRUE(result.Problems.empty()) << Describe(result).CStr();
		ExpectFlyDocuments(project);

		const FString said = rig.Output.Joined();
		EXPECT_TRUE(rig.Output.Has(
			"renamed   /Project/Input/IA_MoveUp.frtinputaction -> /Project/Input/IA_MoveUp.frt (Button)"))
			<< said.CStr();
		EXPECT_TRUE(rig.Output.Has(
			"renamed   /Project/Input/IAM_Editor.frtinputmap -> /Project/Input/IAM_Editor.frt (4 action(s))"))
			<< said.CStr();
		EXPECT_TRUE(rig.Output.Has(
			"IA_MoveLeft.frtinputaction:4: it says 'IA_MoveRight', but an action is named by its file: 'IA_MoveLeft'"))
			<< said.CStr();
		for (const FStringView moved :
			{ FStringView("IA_MoveForward"), FStringView("IA_MoveLeft"), FStringView("IA_MoveUp") })
		{
			EXPECT_TRUE(rig.Output.Has(FString::Format(
				"'{}' is Axis here and its action /Project/Input/{}.frt is Button: KindOverride: Axis", moved, moved)))
				<< said.CStr();
		}
		EXPECT_FALSE(rig.Output.Has("'IA_EnableMove' is") || rig.Output.Has("the comment") || rig.Output.Has("order "))
			<< said.CStr();
		ASSERT_EQ(rig.Output.Json.size(), 6u) << "what one document omits, and the five files";
		EXPECT_TRUE(
			rig.Output.Json[0].Contains("\"kind\":\"omits\"")
			&& rig.Output.Json[0].Contains("\"lines\":[\"4: it says 'IA_MoveRight'"))
			<< rig.Output.Json[0].CStr();
		EXPECT_TRUE(rig.Output.Json[3].Contains("\"nameIsStem\":false")) << rig.Output.Json[3].CStr();
		EXPECT_TRUE(rig.Output.Json[5].Contains("\"overrides\":[\"IA_MoveForward\",\"IA_MoveLeft\",\"IA_MoveUp\"]"))
			<< rig.Output.Json[5].CStr();

		const auto isMove = [] (const CRecordingVcsProvider::SCall& Call) { return Call.Name == "Move"; };
		const std::vector<CRecordingVcsProvider::SCall> writes = rig.Vcs.GetWriteCalls();
		ASSERT_EQ(std::count_if(writes.begin(), writes.end(), isMove), 1) << "one Move call for every file and meta";
		EXPECT_EQ(std::find_if(writes.begin(), writes.end(), isMove)->Files.size(), 20u)
			<< "from and to of five files and five metas";

		const std::optional<SAssetData> map = rig.Resolve("/Project/Input/IAM_Editor.frtinputmap");
		ASSERT_TRUE(map.has_value()) << "the old spelling resolves through FormerPaths";
		EXPECT_EQ(map->MountPath, "/Project/Input/IAM_Editor.frt");
		EXPECT_EQ(map->AssetType, EAssetTypeIndex::InputActionMap);
		EXPECT_EQ(rig.Registry->Live().FindPrimary("InputMap", "IAM_Editor"), map->Record);
	}
	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());
	CMigrateRig again(project, true);
	const SMigrateResult second = again.Run();
	EXPECT_TRUE(second.bComplete) << Describe(second).CStr();
	EXPECT_EQ(second.Changed, 0u);
	EXPECT_TRUE(again.Output.Lines.empty()) << again.Output.Joined().CStr();
	EXPECT_TRUE(again.Vcs.GetWriteCalls().empty());
	EXPECT_EQ(SnapshotFiles(project.Root()), before) << "a second run writes nothing";
}

// The run that writes prints what the dry run said it would, in the same order.
TEST(MigrateInputTest, ADryRunWritesNothingAndPrintsWhatTheRunThenDoes)
{
	CInputProject project("Пробний запуск");
	project.WriteFlyInput();
	project.WriteAsset(
		"Input/IAM_Пілот.frtinputmap", "version: 1\naction: IA_Jump\ntype: Axis\nbind: Key Space\n", MapGuid);
	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());
	std::vector<FString> planned;
	{
		CMigrateRig rig(project, false);
		const SMigrateResult result = rig.Run();
		EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
		EXPECT_EQ(result.Changed, 7u) << "five files, another map, and an action made for it";
		EXPECT_TRUE(rig.Output.Has(
			"would create /Project/Input/IA_Jump.frt (Axis): /Project/Input/IAM_Пілот.frtinputmap names it, and it had no file"))
			<< rig.Output.Joined().CStr();
		EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
		EXPECT_EQ(SnapshotFiles(project.Root()), before);
		planned = rig.Output.Json;
	}
	CCollectedOutput output;
	const SMigrateResult result = Migrate(project, &output);
	EXPECT_EQ(result.Changed, 7u) << Describe(result).CStr();
	ASSERT_EQ(output.Json.size(), planned.size());
	for (size_t i = 0u; i < planned.size(); ++i)
	{
		EXPECT_EQ(output.Json[i], planned[i].Replace("\"dryRun\":true", "\"dryRun\":false"));
	}
}

// The op's Begin is on disk before its first step: whichever step the process stops after, the next one that takes the
// root's lock finishes it, and the tree is the one a run without a crash leaves.
TEST(MigrateInputTest, StoppedAfterAnyStepTheNextProcessFinishesTheMigration)
{
	const test::CScopedTestTypes types({ test::TypeDescOf<migrateinputtest::SPilot>() }, "Core-Test.MigrateInput");
	ASSERT_TRUE(types.IsRegistered());
	const auto fill = [] (const CInputProject& Project)
	{
		Project.WriteFlyInput();
		// Every kind of step: moves, writes over them, an action made in a folder that is not there, and a refreshed hint.
		Project.WriteAsset(
			"Input/IAM_Пілот.frtinputmap",
			"version: 1\n# лише для пілота\naction: Літак/IA_Jump\nbind: Key Space\naction: IA_MoveUp\nbind: Key E\n",
			MapGuid);
		Project.WriteAsset(
			"Дані/Пілот.frt",
			FString::Format(
				"$type: MigrateInputTest.Pilot\nMap: {{ $asset: {}, path: /Project/Input/IAM_Editor.frtinputmap }}\n",
				FStringView(flyinput::Map.Guid)),
			PilotGuid);
	};
	CInputProject whole("Без збою");
	fill(whole);
	const SMigrateResult done = Migrate(whole);
	ASSERT_TRUE(done.bComplete) << Describe(done).CStr();
	ASSERT_EQ(done.Changed, 8u) << "six files, an action, a hint";
	const std::map<std::filesystem::path, FString> expected = ReadFiles(whole.Root());

	uint32 stops = 0u;
	for (; stops < 64u; ++stops)
	{
		const FString context = FString::Format("stopped after {} step(s)", stops);
		SCOPED_TRACE(context.CStr());
		CInputProject project("Збій");
		fill(project);
		{
			CMigrateRig rig(project, true);
			ASSERT_NE(rig.Writer(), nullptr);
			rig.Writer()->SetStopAfterStepForTest(stops);
			const SMigrateResult stopped = rig.Run();
			if (stopped.bComplete)
			{
				break;   // past the last step
			}
			EXPECT_EQ(stopped.Changed, 0u) << Describe(stopped).CStr();
			EXPECT_EQ(rig.Output.Has("renamed"), false) << "a run that did not finish says nothing it did not do";
			// Nobody can read it any more once the next process has finished the op, and that one does not know it.
			EXPECT_TRUE(
				rig.Output.Has("omits     /Project/Input/IAM_Пілот.frtinputmap:2: the comment '# лише для пілота'"))
				<< rig.Output.Joined().CStr();
			EXPECT_TRUE(rig.Output.Has("IA_MoveLeft.frtinputaction:4: it says 'IA_MoveRight'"))
				<< rig.Output.Joined().CStr();
			EXPECT_TRUE(rig.Output.Has("order     /Project/Input/IAM_Пілот.frtinputmap: "))
				<< rig.Output.Joined().CStr();
			ASSERT_FALSE(rig.Output.Json.empty());
			EXPECT_TRUE(rig.Output.Json.back().Contains("\"lines\":[\"2: the comment '# лише для пілота'\"]"))
				<< rig.Output.Json.back().CStr();
		}
		{
			CMigrateRig next(project, true);
			EXPECT_FALSE(next.Writer()->GetUnfinished().has_value()) << "opening the project rolled the op forward";
			EXPECT_EQ(ReadFiles(project.Root()), expected);
			const SMigrateResult rest = next.Run();
			EXPECT_TRUE(rest.bComplete) << Describe(rest).CStr();
			EXPECT_EQ(rest.Changed, 0u) << "nothing was left to do";
		}
		if (HasFailure())
		{
			return;
		}
	}
	EXPECT_GT(stops, 12u) << "six moved files and their metas alone are more steps than that";
	EXPECT_LT(stops, 64u) << "the loop saw the run complete";
}

TEST(MigrateInputTest, ADocumentThatNamesAMovedMapOrActionGetsItsNewPathAndNothingElseChanges)
{
	const test::CScopedTestTypes types({ test::TypeDescOf<migrateinputtest::SPilot>() }, "Core-Test.MigrateInput");
	ASSERT_TRUE(types.IsRegistered());
	CInputProject project("Підказки шляхів");
	project.WriteFlyInput();
	const FString pilot = FString::Format(
		"$type: MigrateInputTest.Pilot\n"
		"Map: {{ $asset: {}, path: /Project/Input/IAM_Editor.frtinputmap }}\n"
		"Fire: {{ $asset: {}, path: /Project/Input/IA_MoveUp.frtinputaction }}\n",
		FStringView(flyinput::Map.Guid), FStringView(flyinput::Actions[3].Guid));
	project.WriteAsset("Дані/Пілот.frt", pilot, PilotGuid);
	// A map that is a document already names an action that is not one yet.
	const FString map = FString::Format(
		"$type: frt.InputActionMap\n$version: 2\nActions:\n  Up:\n"
		"    Action: {{ $asset: {}, path: /Project/Input/IA_MoveUp.frtinputaction }}\n    Bindings:\n      - Key E\n",
		FStringView(flyinput::Actions[3].Guid));
	project.WriteAsset("Input/IAM_New.frt", map, MapGuid);

	CCollectedOutput output;
	const SMigrateResult result = Migrate(project, &output);
	EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
	EXPECT_EQ(result.Changed, 7u) << Describe(result).CStr();
	EXPECT_EQ(project.Read("Дані/Пілот.frt"), pilot.Replace(".frtinputmap", ".frt").Replace(".frtinputaction", ".frt"));
	EXPECT_EQ(project.Read("Input/IAM_New.frt"), map.Replace(".frtinputaction", ".frt"));
	EXPECT_TRUE(output.Has("refreshed /Project/Дані/Пілот.frt")) << output.Joined().CStr();
	ExpectFlyDocuments(project);
}

// The version 1 runtime took an action's kind from the map alone and never opened the action's file, so a map may name one
// that is not there.
TEST(MigrateInputTest, AnActionWithoutAFileIsMadeWithTheFirstMapsKindAndAMapThatDisagreesOverridesIt)
{
	const auto fill = [] (const CInputProject& Project)
	{
		Project.WriteAsset(
			"Input/IAM_A.frtinputmap",
			"version: 1\naction: Shared\ntype: Axis\nbind: Key W\naction: Own\nbind: Key Q\n", MapGuid);
		Project.WriteAsset(
			"Input/IAM_B.frtinputmap",
			"version: 1\naction: Shared\ntype: Button\nbind: Key E\naction: Меню/Open\nbind: Key M\n", OtherMapGuid);
	};
	CInputProject project("Дії без файлів");
	fill(project);
	CCollectedOutput output;
	const SMigrateResult result = Migrate(project, &output);
	EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
	EXPECT_EQ(result.Changed, 5u) << "two maps and three actions";
	EXPECT_EQ(project.Read("Input/Shared.frt"), AxisDocument) << "IAM_A comes first";
	EXPECT_EQ(project.Read("Input/Own.frt"), ButtonDocument);
	EXPECT_EQ(project.Read("Input/Меню/Open.frt"), ButtonDocument) << "in a folder that was not there";
	const SGuid shared = project.ReadMeta("Input/Shared.frt").Guid;
	const SGuid own = project.ReadMeta("Input/Own.frt").Guid;
	const SGuid open = project.ReadMeta("Input/Меню/Open.frt").Guid;
	EXPECT_TRUE(shared.IsValid() && own.IsValid() && open.IsValid());
	EXPECT_TRUE(shared != own && own != open && shared != open);
	EXPECT_EQ(
		project.Read("Input/IAM_A.frt"),
		FString::Format(
			"$type: frt.InputActionMap\n$version: 2\nActions:\n"
			"  Own:\n    Action: {{ $asset: {}, path: /Project/Input/Own.frt }}\n    Bindings:\n      - Key Q\n"
			"  Shared:\n    Action: {{ $asset: {}, path: /Project/Input/Shared.frt }}\n    Bindings:\n      - Key W\n",
			own.ToString(), shared.ToString()));
	EXPECT_EQ(
		project.Read("Input/IAM_B.frt"),
		FString::Format(
			"$type: frt.InputActionMap\n$version: 2\nActions:\n"
			"  Shared:\n    Action: {{ $asset: {}, path: /Project/Input/Shared.frt }}\n    KindOverride: Button\n    Bindings:\n      - Key E\n"
			"  Меню/Open:\n    Action: {{ $asset: {}, path: /Project/Input/Меню/Open.frt }}\n    Bindings:\n      - Key M\n",
			shared.ToString(), open.ToString()));
	const FString said = output.Joined();
	EXPECT_TRUE(output.Has(
		"/Project/Input/Shared.frt: made Axis as /Project/Input/IAM_A.frtinputmap has it; /Project/Input/IAM_B.frtinputmap has Button"))
		<< said.CStr();
	EXPECT_TRUE(
		output.Has("'Shared' is Button here and its action /Project/Input/Shared.frt is Axis: KindOverride: Button"))
		<< said.CStr();
	EXPECT_TRUE(output.Has("order     /Project/Input/IAM_A.frtinputmap: its actions stood in another order"))
		<< said.CStr();
	EXPECT_FALSE(output.Has("order     /Project/Input/IAM_B.frtinputmap")) << "Shared, then Меню/Open: by name already";

	// Another machine's checkout of the same project makes the same actions.
	CInputProject other("Інший комп'ютер");
	fill(other);
	const SMigrateResult same = Migrate(other);
	EXPECT_TRUE(same.bComplete) << Describe(same).CStr();
	EXPECT_EQ(ReadFiles(other.Root()), ReadFiles(project.Root()));
}

// What the version 1 reader skipped is said, line by line, and leaves the documents: a person's comment, a key the format does
// not have, a binding's option that says nothing. The engine writer's own comment is its header, not a person's.
TEST(MigrateInputTest, CommentsAndLinesThatCountForNothingAreReportedAndLeftOut)
{
	CInputProject project("Коментарі");
	project.WriteAsset(
		"Input/Jump.frtinputaction",
		"version: 1\n# FRT input action\n# стрибок\naction: Jump\nicon: jump.png\ntype: button\n", JumpGuid);
	project.WriteAsset(
		"Input/Map.frtinputmap",
		"version: 1\n# FRT input actions\naction: Jump\n// пробіл\nbind: Key Space scale=2 turbo=1\n"
		"bind: GamepadAxis LeftY scale=nan deadzone=0.25\n",
		MapGuid);
	CCollectedOutput output;
	const SMigrateResult result = Migrate(project, &output);
	EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
	EXPECT_EQ(result.Changed, 2u);
	const FString said = output.Joined();
	EXPECT_TRUE(output.Has("omits     /Project/Input/Jump.frtinputaction:3: the comment '# стрибок'")) << said.CStr();
	EXPECT_TRUE(output.Has("omits     /Project/Input/Jump.frtinputaction:5: 'icon' is no key of this format"))
		<< said.CStr();
	EXPECT_TRUE(output.Has("omits     /Project/Input/Map.frtinputmap:4: the comment '// пробіл'")) << said.CStr();
	EXPECT_TRUE(output.Has(
		"omits     /Project/Input/Map.frtinputmap:5: the binding 'Key Space scale=2 turbo=1': 'turbo' is no option"))
		<< said.CStr();
	EXPECT_TRUE(output.Has(
		"omits     /Project/Input/Map.frtinputmap:6: the binding 'GamepadAxis LeftY scale=nan deadzone=0.25': 'scale=nan' has no value of scale"))
		<< said.CStr();
	EXPECT_EQ(
		std::count_if(
			output.Lines.begin(), output.Lines.end(), [] (const FString& Line) { return Line.Contains("omits"); }),
		5);
	ASSERT_EQ(output.Json.size(), 4u) << "what each of the two documents omits, then the files";
	EXPECT_TRUE(
		output.Json[0].Contains("\"lines\":[\"3: the comment '# стрибок'\",\"5: 'icon' is no key of this format\"]"))
		<< output.Json[0].CStr();
	EXPECT_EQ(project.Read("Input/Jump.frt"), ButtonDocument);
	EXPECT_TRUE(project.Read("Input/Map.frt")
		.Contains("    Bindings:\n      - Key Space scale=2\n      - GamepadAxis LeftY deadzone=0.25\n"))
		<< project.Read("Input/Map.frt").CStr();
}

// A map that cannot be a document as it stands is left as it is with a problem at each line at fault; the files beside it move.
TEST(MigrateInputTest, AMapWithANameNoDocumentCanHoldOrALineNobodyCanReadIsLeftForAPerson)
{
	struct SCase
	{
		FStringLiteral Text;
		uint32 Line = 0u;
		FStringLiteral Message;
	};
	constexpr SCase cases[] = {
		{ "version: 1\naction:\nbind: Key W\n", 2u, "names no action" },
		{ "version: 1\naction:\nbind: Key W\naction:\nbind: Key E\n", 4u, "lines 2 and 4 name no action" },
		{
			"version: 1\naction: Jump\nbind: Key W\naction: Fire\naction: Jump\nbind: Key E\n", 5u,
			"lines 2 and 5 both name the action 'Jump'"
		},
		{ "version: 1\naction: $asset\nbind: Key W\n", 2u, "starts with '$'" },
		{ "version: 1\naction: Jump\ntype: Trigger\n", 3u, "'Trigger' is neither Button nor Axis" },
		{ "version: 1\naction: Jump\nbind: Key Spacebar9\n", 3u, "does not parse" },
		{ "version: 1\ntype: Axis\naction: Jump\n", 2u, "stands before the first action" },
		{ "version: 2\naction: Jump\n", 1u, "is not the one this format has" },
		{ "version: 1\naction: Jump\njust words\n", 3u, "is no 'key: value' line" },
		{ "version: 1\naction: ../../Outside\n", 2u, "names no file below the Input folder" },
		// An action the run would make: its name is a file's, which no volume or not every platform takes.
		{
			"version: 1\naction: Jump?\nbind: Key W\n", 2u,
			"none can be made for it: 'Jump?.frt' is not a portable name: it contains '?'"
		},
		{
			"version: 1\naction: Fire\naction: Aux\n", 3u,
			"'Aux.frt' is not a portable name: it is a reserved device name"
		},
		{ "version: 1\naction: Look./X\n", 2u, "'Look.' is not a portable name: it ends with a dot" },
		{ "version: 1\naction: Jump.frtinputaction/X\n", 2u, "'Jump.frtinputaction' is a file, not a folder" },
		{ "version: 1\naction: Jump.frt/X\n", 2u, "'Jump.frt' is a document's name, not a folder's" },
		// And one no scan would read there, so that the map would name an asset that is none.
		{
			"version: 1\naction: .Debug\ntype: Axis\n", 2u,
			"'/Project/Input/.Debug.frt' would be no asset: a built-in exclude"
		},
		{
			"version: 1\naction: .old/X\n", 2u,
			"'/Project/Input/.old/X.frt' would be no asset: inside an excluded folder"
		},
	};
	for (const SCase& c : cases)
	{
		SCOPED_TRACE(FStringView(c.Text).ToStdString());
		CInputProject project("Відмови мап");
		project.WriteAsset("Input/Jump.frtinputaction", "version: 1\naction: Jump\ntype: Button\n", JumpGuid);
		project.WriteAsset("Input/Bad.frtinputmap", c.Text, MapGuid);
		CMigrateRig rig(project, true);
		const SMigrateResult result = rig.Run();
		EXPECT_FALSE(result.bComplete);
		EXPECT_EQ(result.Refused, (std::vector<FString> { "/Project/Input/Bad.frtinputmap" }))
			<< Describe(result).CStr();
		const SDiagnostic* problem = FindProblem(result, "/Project/Input/Bad.frtinputmap", c.Message);
		ASSERT_NE(problem, nullptr) << Describe(result).CStr();
		EXPECT_EQ(problem->Line, c.Line);
		EXPECT_EQ(problem->Severity, ESeverity::Error);
		EXPECT_EQ(project.Read("Input/Bad.frtinputmap"), FStringView(c.Text)) << "left as it is";
		EXPECT_TRUE(project.Exists("Input/Bad.frtinputmap.meta"));
		EXPECT_FALSE(project.Exists("Input/Bad.frt") || project.Exists("Input/Fire.frt"))
			<< "no action is made for a map that stays";
		EXPECT_EQ(result.Changed, 1u);
		EXPECT_EQ(project.Read("Input/Jump.frt"), ButtonDocument) << "the action beside it moved";
		EXPECT_FALSE(rig.Writer()->GetUnfinished().has_value()) << "no operation is left half done";
	}
}

// The rules decide what is an asset, and they may take the old file and not its document: neither a file moved out of the
// registry nor an action made outside of it would be found by the map that names it.
TEST(MigrateInputTest, ADocumentTheRulesLeaveOutIsNeitherMadeNorMovedTo)
{
	CInputProject project("Правила і дії");
	project.Tree.WriteProjectRules("FormatVersion: 1\nScan:\n  Exclude: [ \"Input/Old/**\", \"Input/Legacy*.frt\" ]\n");
	project.Tree.WriteProjectContent("Input/Raw/Assets.yml", "FormatVersion: 1\nScan:\n  Raw: [ \"*.frt\" ]\n");
	project.WriteAsset("Input/LegacyJump.frtinputaction", "version: 1\ntype: Axis\n", JumpGuid);
	project.WriteAsset(
		"Input/Made.frtinputmap",
		"version: 1\naction: Old/Fire\ntype: Axis\nbind: Key W\naction: LegacyFire\nbind: Key E\n", MapGuid);
	project.WriteAsset("Input/MadeRaw.frtinputmap", "version: 1\naction: Raw/Fire\nbind: Key W\n", OtherMapGuid);
	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());
	const SMigrateResult result = Migrate(project);
	EXPECT_EQ(
		result.Refused,
		(std::vector<FString> {
			"/Project/Input/LegacyJump.frtinputaction", "/Project/Input/Made.frtinputmap",
			"/Project/Input/MadeRaw.frtinputmap"
		}))
		<< Describe(result).CStr();
	EXPECT_NE(
		FindProblem(
			result, "/Project/Input/LegacyJump.frtinputaction",
			"'/Project/Input/LegacyJump.frt' would be no asset: Scan.Exclude"),
		nullptr)
		<< Describe(result).CStr();
	const SDiagnostic* made = FindProblem(
		result, "/Project/Input/Made.frtinputmap",
		"'/Project/Input/Old/Fire.frt' would be no asset: inside an excluded folder");
	ASSERT_NE(made, nullptr) << Describe(result).CStr();
	EXPECT_EQ(made->Line, 2u);
	EXPECT_NE(
		FindProblem(
			result, "/Project/Input/Made.frtinputmap",
			"'/Project/Input/LegacyFire.frt' would be no asset: Scan.Exclude"),
		nullptr)
		<< Describe(result).CStr();
	EXPECT_NE(
		FindProblem(
			result, "/Project/Input/MadeRaw.frtinputmap",
			"'/Project/Input/Raw/Fire.frt' would be no document: the rules give it the importer Raw"),
		nullptr)
		<< Describe(result).CStr();
	EXPECT_EQ(SnapshotFiles(project.Root()), before);
}

// NTFS opens a folder whatever the case of its name, but the registry and every scan key a file by the name the disk has.
TEST(MigrateInputTest, AnActionIsMadeInTheFolderThatIsThereHoweverItsNameIsSpelled)
{
	CInputProject project("Написання тек");
	project.Write("Input/Огляд/Notes.txt", "a folder with something in it");
	project.WriteAsset(
		"Maps/A.frtinputmap", "version: 1\naction: огляд/IA_B\ntype: Axis\nbind: Key W\naction: new/Deep/One\n",
		MapGuid);
	project.WriteAsset("Maps/B.frtinputmap", "version: 1\naction: New/deep/Two\nbind: Key E\n", OtherMapGuid);
	CMigrateRig rig(project, true);
	const SMigrateResult result = rig.Run();
	EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
	EXPECT_EQ(result.Changed, 5u);
	for (const FStringView made : {
		FStringView("/Project/Input/Огляд/IA_B.frt"), FStringView("/Project/Input/new/Deep/One.frt"),
		FStringView("/Project/Input/new/Deep/Two.frt")
	})
	{
		const std::optional<SAssetData> data = rig.Resolve(made);
		ASSERT_TRUE(data.has_value()) << made.ToStdString() << " is not in the live registry";
		EXPECT_EQ(data->MountPath, made);
		const FString map = project.Read("Maps/A.frt") + project.Read("Maps/B.frt");
		EXPECT_TRUE(map.Contains(FString::Format("path: {} }}", made))) << map.CStr();
	}
}

// A link is a folder to every program but the scan, which follows none.
TEST(MigrateInputTest, AnActionIsNotMadeBehindALink)
{
	CInputProject project("Посилання");
	const std::filesystem::path outside = project.Root() / "Elsewhere";
	test::rules::MakeDirectories(outside);
	test::rules::MakeDirectories(project.Abs("Input"));
	if (!test::discovery::MakeJunction(project.Abs("Input/Link"), outside))
	{
		GTEST_SKIP() << "no junction can be made here";
	}
	project.WriteAsset("Input/Map.frtinputmap", "version: 1\naction: Link/Fire\n", MapGuid);
	const SMigrateResult result = Migrate(project);
	EXPECT_NE(FindProblem(result, "/Project/Input/Map.frtinputmap", "'Link' is a link, which no scan follows"), nullptr)
		<< Describe(result).CStr();
	EXPECT_TRUE(std::filesystem::is_empty(outside));
}

// The version 1 runtime found an action by its name and never saw a GUID. A document's reference is a GUID, and one that two
// assets have finds either: the map would be right only until somebody settles the two.
TEST(MigrateInputTest, AFileWhoseGuidAnotherAssetHasIsLeftUntilEachHasItsOwn)
{
	CInputProject project("Спільний GUID");
	project.WriteAsset("Input/IA_MoveLeft.frtinputaction", "version: 1\ntype: Button\n", JumpGuid);
	project.WriteAsset("Input/IA_Strafe.frtinputaction", "version: 1\ntype: Axis\n", JumpGuid);   // copied with its meta
	project.WriteAsset(
		"Input/Both.frtinputmap",
		"version: 1\naction: IA_MoveLeft\nbind: Key A\naction: IA_Strafe\ntype: Axis\nbind: Key D\n", MapGuid);
	// The same for an action that is a document already.
	project.WriteAsset("Input/Fire.frt", ButtonDocument, FireGuid);
	project.WriteAsset("Input/FireCopy.frt", AxisDocument, FireGuid);
	project.WriteAsset(
		"Input/Fires.frtinputmap", "version: 1\naction: FireCopy\ntype: Axis\nbind: Key F\n", OtherMapGuid);
	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());
	const SMigrateResult result = Migrate(project);
	EXPECT_EQ(
		result.Refused,
		(std::vector<FString> {
			"/Project/Input/IA_MoveLeft.frtinputaction", "/Project/Input/IA_Strafe.frtinputaction",
			"/Project/Input/Both.frtinputmap", "/Project/Input/Fires.frtinputmap"
		}))
		<< Describe(result).CStr();
	EXPECT_NE(
		FindProblem(
			result, "/Project/Input/IA_Strafe.frtinputaction",
			"/Project/Input/IA_MoveLeft.frtinputaction has its GUID too (META003)"),
		nullptr)
		<< Describe(result).CStr();
	EXPECT_NE(
		FindProblem(
			result, "/Project/Input/IA_MoveLeft.frtinputaction",
			"/Project/Input/IA_Strafe.frtinputaction has its GUID too (META003)"),
		nullptr)
		<< Describe(result).CStr();
	const SDiagnostic* fires = FindProblem(
		result, "/Project/Input/Fires.frtinputmap",
		"is /Project/Input/FireCopy.frt, and /Project/Input/Fire.frt has its GUID too");
	ASSERT_NE(fires, nullptr) << Describe(result).CStr();
	EXPECT_EQ(fires->Line, 2u);
	EXPECT_EQ(SnapshotFiles(project.Root()), before);

	// What the message asks for.
	project.Write("Input/IA_Strafe.frtinputaction.meta", "FormatVersion: 1\nGuid: 4e0c2d3e4f5a46b7889900aabbccdd31\n");
	project.Write("Input/FireCopy.frt.meta", "FormatVersion: 1\nGuid: 4e0c2d3e4f5a46b7889900aabbccdd32\n");
	const SMigrateResult settled = Migrate(project);
	EXPECT_TRUE(settled.bComplete) << Describe(settled).CStr();
	EXPECT_EQ(settled.Changed, 4u);
	EXPECT_EQ(
		project.Read("Input/Both.frt"),
		FString::Format(
			"$type: frt.InputActionMap\n$version: 2\nActions:\n"
			"  IA_MoveLeft:\n    Action: {{ $asset: {}, path: /Project/Input/IA_MoveLeft.frt }}\n    Bindings:\n      - Key A\n"
			"  IA_Strafe:\n    Action: {{ $asset: 4e0c2d3e4f5a46b7889900aabbccdd31, path: /Project/Input/IA_Strafe.frt }}\n    Bindings:\n      - Key D\n",
			FStringView(JumpGuid)));
	EXPECT_TRUE(project.Read("Input/Fires.frt").Contains("$asset: 4e0c2d3e4f5a46b7889900aabbccdd32"))
		<< project.Read("Input/Fires.frt").CStr();
}

// A volume holds names of 255 units and the trash takes paths up to a limit, and the longest of both that an action needs is
// its meta's. A map that asks for more is refused by itself, and the others of the root migrate.
TEST(MigrateInputTest, AnActionWhoseMetaWouldHaveTooLongANameIsNotMade)
{
	const auto name = [] (size_t Letters) { return FString::Repeat("ї", static_cast<uint32>(Letters)); };
	CInputProject project("Довгі імена");
	// The meta's full path as long as the trash takes one, and one letter longer; then a name that no volume takes.
	const size_t fits =
		platform::GetTrashPathLimit() - project.Abs("Input/x").native().size() + 1u - FStringView(".frt.meta").Len();
	ASSERT_LT(fits, 246u);
	project.WriteAsset("Input/Longest.frtinputmap", FString::Format("version: 1\naction: {}\n", name(fits)), MapGuid);
	project.WriteAsset(
		"Input/TooDeep.frtinputmap", FString::Format("version: 1\naction: {}\n", name(fits + 1u)), OtherMapGuid);
	project.WriteAsset("Input/TooLong.frtinputmap", FString::Format("version: 1\naction: {}\n", name(247u)), JumpGuid);
	CMigrateRig rig(project, true);
	const SMigrateResult result = rig.Run();
	EXPECT_EQ(
		result.Refused,
		(std::vector<FString> { "/Project/Input/TooDeep.frtinputmap", "/Project/Input/TooLong.frtinputmap" }))
		<< Describe(result).CStr();
	const FString limits = FString::Format(
		"would have {} characters, and one that can be deleted to the Recycle Bin has {} at most",
		platform::GetTrashPathLimit() + 1u, platform::GetTrashPathLimit());
	EXPECT_NE(FindProblem(result, "/Project/Input/TooDeep.frtinputmap", limits), nullptr) << Describe(result).CStr();
	EXPECT_NE(FindProblem(result, "/Project/Input/TooLong.frtinputmap", "is too long for a file"), nullptr)
		<< Describe(result).CStr();
	EXPECT_EQ(result.Changed, 2u) << "the other map, and the action whose meta has the longest path there may be";
	EXPECT_EQ(project.Read(FString::Format("Input/{}.frt", name(fits))), ButtonDocument);
	EXPECT_TRUE(project.ReadMeta(FString::Format("Input/{}.frt", name(fits))).Guid.IsValid());
	EXPECT_FALSE(rig.Writer()->GetUnfinished().has_value());
}

// A name with a dot has an extension already, so the version 1 path of the action is no `.frtinputaction` file; the document
// the name means is the one a file of that name becomes all the same, in the run that moves it as in a later one.
TEST(MigrateInputTest, AnActionWithADotInItsNameIsTheFileThatBecomesItsDocument)
{
	CInputProject project("Крапка в імені");
	project.WriteAsset("Input/Move.Forward.frtinputaction", "version: 1\naction: Move.Forward\ntype: Axis\n", JumpGuid);
	project.WriteAsset(
		"Input/Map.frtinputmap",
		"version: 1\naction: Move.Back\ntype: Axis\nbind: Key S\naction: Move.Forward\ntype: Axis\nbind: Key W\n",
		MapGuid);
	const SMigrateResult result = Migrate(project);
	EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
	EXPECT_EQ(result.Changed, 3u) << "the action, the map, and Move.Back, which had no file";
	EXPECT_EQ(project.Read("Input/Move.Forward.frt"), AxisDocument);
	EXPECT_EQ(project.ReadMeta("Input/Move.Forward.frt").Guid.ToString(), FStringView(JumpGuid));
	EXPECT_EQ(project.Read("Input/Move.Back.frt"), AxisDocument);
	EXPECT_EQ(
		project.Read("Input/Map.frt"),
		FString::Format(
			"$type: frt.InputActionMap\n$version: 2\nActions:\n"
			"  Move.Back:\n    Action: {{ $asset: {}, path: /Project/Input/Move.Back.frt }}\n    Bindings:\n      - Key S\n"
			"  Move.Forward:\n    Action: {{ $asset: {}, path: /Project/Input/Move.Forward.frt }}\n    Bindings:\n      - Key W\n",
			project.ReadMeta("Input/Move.Back.frt").Guid.ToString(), FStringView(JumpGuid)));

	// Not when that file stays, and not when it is a map.
	CInputProject other("Крапка й відмова");
	other.WriteAsset("Input/Move.Forward.frtinputaction", "version: 1\ntype: Trigger\n", JumpGuid);
	other.WriteAsset("Input/Map.frtinputmap", "version: 1\naction: Move.Forward\n", MapGuid);
	other.WriteAsset("Input/Other.frtinputmap", "version: 1\naction: Map\n", OtherMapGuid);
	const SMigrateResult refused = Migrate(other);
	EXPECT_EQ(refused.Refused.size(), 3u) << Describe(refused).CStr();
	EXPECT_NE(
		FindProblem(
			refused, "/Project/Input/Map.frtinputmap",
			"is /Project/Input/Move.Forward.frtinputaction, which this run leaves as it is"),
		nullptr)
		<< Describe(refused).CStr();
	EXPECT_NE(
		FindProblem(
			refused, "/Project/Input/Other.frtinputmap",
			"has no file, and /Project/Input/Map.frt, where it would get one, is taken by /Project/Input/Map.frtinputmap"),
		nullptr)
		<< Describe(refused).CStr();
}

// What the registry cannot tell the run is not guessed: two files that differ in case alone where the name leads (a
// case-sensitive folder holds both), and a file there that is no asset.
TEST(MigrateInputTest, AnActionThatIsAmbiguousOrNoAssetIsLeftForAPerson)
{
	CInputProject project("Двозначна дія");
	const bool bCaseSensitive = test::discovery::MakeCaseSensitive(project.Tree.Tree.ProjectContent());
	if (bCaseSensitive)
	{
		project.WriteAsset("Input/Jump.frtinputaction", "version: 1\n", JumpGuid);
		project.WriteAsset("Input/jump.frtinputaction", "version: 1\n", FireGuid);
		project.WriteAsset("Input/Ambiguous.frtinputmap", "version: 1\naction: Jump\n", MapGuid);
	}
	project.Write("Input/Notes.unknown", "no asset");
	project.WriteAsset("Input/NoAsset.frtinputmap", "version: 1\naction: Notes.unknown\n", OtherMapGuid);
	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());
	const SMigrateResult result = Migrate(project);
	EXPECT_EQ(result.Refused.size(), bCaseSensitive ? 4u : 1u) << Describe(result).CStr();
	EXPECT_EQ(
		FindProblem(result, "/Project/Input/Ambiguous.frtinputmap", "line 2: the action 'Jump' is ambiguous: ")
			!= nullptr,
		bCaseSensitive)
		<< Describe(result).CStr();
	EXPECT_NE(
		FindProblem(
			result, "/Project/Input/NoAsset.frtinputmap", "is /Project/Input/Notes.unknown, a file that is no asset"),
		nullptr)
		<< Describe(result).CStr();
	EXPECT_EQ(SnapshotFiles(project.Root()), before);
	if (!bCaseSensitive)
	{
		GTEST_SKIP()
			<< "this volume cannot make a directory case-sensitive (NTFS, and on some Windows versions WSL, is needed): no ambiguous name";
	}
}

// The journal holds a step's bytes, up to a limit: a document past it stops the root before anything is written.
TEST(MigrateInputTest, ADocumentPastTheJournalsLimitStopsTheRootBeforeAnythingIsWritten)
{
	CInputProject project("Завелика мапа");
	project.WriteFlyInput();
	std::vector<uint8> blanks(17u * 1024u * 1024u, uint8(' '));
	FString text("version: 1\naction: IA_MoveUp\nbind: Key Space");
	text += FStringView(reinterpret_cast<const char*>(blanks.data()), static_cast<uint32>(blanks.size()));
	text += "scale=2\n";
	project.WriteAsset("Input/IAM_Large.frtinputmap", text, MapGuid);
	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());
	const SMigrateResult result = Migrate(project);
	EXPECT_FALSE(result.bComplete);
	EXPECT_TRUE(result.Error.View().Contains(
		"/Project/Input/IAM_Large.frt would be past what the operation journal holds in one step; nothing in /Project was written"))
		<< result.Error.CStr();
	EXPECT_TRUE(SnapshotFiles(project.Root()) == before);
}

TEST(MigrateInputTest, AFileWhoseDocumentIsTakenAndWhateverNeedsOneThatStaysAreRefused)
{
	CInputProject project("Зайняті імена");
	// Both an old and a new file of one name.
	project.WriteAsset("Input/Jump.frtinputaction", "version: 1\naction: Jump\ntype: Button\n", JumpGuid);
	project.WriteAsset("Input/Jump.frt", AxisDocument, FireGuid);
	// Two old files of one name.
	project.WriteAsset("Input/Twin.frtinputaction", "version: 1\naction: Twin\n", "4e0c2d3e4f5a46b7889900aabbccdd21");
	project.WriteAsset("Input/Twin.frtinputmap", "version: 1\n", "4e0c2d3e4f5a46b7889900aabbccdd22");
	// A map that names the action which stays, and one whose missing action would take a taken name.
	project.WriteAsset("Input/UsesJump.frtinputmap", "version: 1\naction: Jump\nbind: Key W\n", MapGuid);
	project.WriteAsset("Input/Free.frtinputmap", "version: 1\naction: Taken\nbind: Key W\n", OtherMapGuid);
	project.WriteAsset(
		"Input/Taken.frt", "$type: frt.Material\n$version: 4\nroughness: 0.5\n", "4e0c2d3e4f5a46b7889900aabbccdd23");
	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());

	CMigrateRig rig(project, true);
	const SMigrateResult result = rig.Run();
	EXPECT_FALSE(result.bComplete);
	EXPECT_EQ(result.Changed, 0u);
	std::vector<FString> refused = result.Refused;
	std::sort(refused.begin(), refused.end());
	EXPECT_EQ(
		refused,
		(std::vector<FString> {
			"/Project/Input/Free.frtinputmap", "/Project/Input/Jump.frtinputaction",
			"/Project/Input/Twin.frtinputaction", "/Project/Input/Twin.frtinputmap",
			"/Project/Input/UsesJump.frtinputmap"
		}))
		<< Describe(result).CStr();
	EXPECT_NE(
		FindProblem(
			result, "/Project/Input/Jump.frtinputaction",
			"it would become /Project/Input/Jump.frt, which exists already"),
		nullptr)
		<< Describe(result).CStr();
	EXPECT_NE(
		FindProblem(result, "/Project/Input/Twin.frtinputaction", "and so would /Project/Input/Twin.frtinputmap"),
		nullptr)
		<< Describe(result).CStr();
	EXPECT_NE(
		FindProblem(result, "/Project/Input/Twin.frtinputmap", "and so would /Project/Input/Twin.frtinputaction"),
		nullptr)
		<< Describe(result).CStr();
	EXPECT_NE(
		FindProblem(
			result, "/Project/Input/UsesJump.frtinputmap", "which this run leaves as it is: settle that file first"),
		nullptr)
		<< Describe(result).CStr();
	EXPECT_NE(
		FindProblem(result, "/Project/Input/Free.frtinputmap", "is /Project/Input/Taken.frt, which is no input action"),
		nullptr)
		<< Describe(result).CStr();
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
	EXPECT_EQ(SnapshotFiles(project.Root()), before);

	// The new file counts before it has a meta, too (a writer that repairs would give it one, so this run is a dry one).
	CInputProject late("Без мети поруч");
	late.WriteAsset("Input/Late.frtinputaction", "version: 1\naction: Late\n", JumpGuid);
	late.Write("Input/Late.frt", AxisDocument);
	CMigrateRig dry(late, false);
	const SMigrateResult planned = dry.Run();
	EXPECT_EQ(planned.Refused, (std::vector<FString> { "/Project/Input/Late.frtinputaction" }))
		<< Describe(planned).CStr();
	EXPECT_NE(
		FindProblem(
			planned, "/Project/Input/Late.frtinputaction",
			"it would become /Project/Input/Late.frt, which exists already"),
		nullptr)
		<< Describe(planned).CStr();
}

// `migrate metas` comes first: a file without an identity would get a new one at its new path, and its references none.
TEST(MigrateInputTest, AFileWithoutAMetaIsRefusedNamingTheStepThatGivesIt)
{
	CInputProject project("Без мети");
	project.Write("Input/Jump.frtinputaction", "version: 1\naction: Jump\n");
	CMigrateRig rig(project, false);   // a writer that repairs would make the meta itself
	const SMigrateResult result = rig.Run();
	EXPECT_FALSE(result.bComplete);
	EXPECT_NE(
		FindProblem(result, "/Project/Input/Jump.frtinputaction", "run FRT.bat assets migrate metas first"), nullptr)
		<< Describe(result).CStr();
}

// A branch made before the migration brings a version 1 map into a project that migrated: validate says so, and the part
// runs again over that map alone.
TEST(MigrateInputTest, AMapThatArrivesAfterTheMigrationIsMig002AndFindsItsActionsWhereTheyMoved)
{
	CInputProject project("Пізня мапа");
	project.WriteFlyInput();
	const SMigrateResult first = Migrate(project);
	ASSERT_TRUE(first.bComplete) << Describe(first).CStr();
	project.WriteAsset(
		"Input/IAM_Пізня.frtinputmap",
		"version: 1\naction: IA_MoveUp\ntype: Axis\nbind: Key R\naction: IA_EnableMove\ntype: Button\nbind: Key F\n",
		MapGuid);
	{
		CMigrateRig rig(project, false);
		const auto isMig002 = [] (const SDiagnostic& Problem) { return Problem.Code == Mig002; };
		std::vector<SDiagnostic> problems = rig.Validate();
		EXPECT_EQ(std::count_if(problems.begin(), problems.end(), isMig002), 0) << "the root does not say it migrated";
		FString error;
		ASSERT_TRUE(RecordMigration(project.Root(), "documents.input", nullptr, &error)) << error.CStr();
		problems = rig.Validate();
		ASSERT_EQ(std::count_if(problems.begin(), problems.end(), isMig002), 1)
			<< test::rules::DescribeDiagnostics(problems).CStr();
		const SDiagnostic& late = *std::find_if(problems.begin(), problems.end(), isMig002);
		EXPECT_EQ(late.Subject, "/Project/Input/IAM_Пізня.frtinputmap");
		EXPECT_EQ(late.Severity, ESeverity::Warning);
		EXPECT_TRUE(late.Message.View().Contains("run FRT.bat assets migrate documents")) << late.Message.CStr();
	}
	const SMigrateResult second = Migrate(project);
	EXPECT_TRUE(second.bComplete) << Describe(second).CStr();
	EXPECT_EQ(second.Changed, 1u) << "no action is made: both are there, as documents";
	ExpectFlyDocuments(project, "after the late map");
	EXPECT_EQ(
		project.Read("Input/IAM_Пізня.frt"),
		FString::Format(
			"$type: frt.InputActionMap\n$version: 2\nActions:\n"
			"  IA_EnableMove:\n    Action: {{ $asset: {}, path: /Project/Input/IA_EnableMove.frt }}\n    Bindings:\n      - Key F\n"
			"  IA_MoveUp:\n    Action: {{ $asset: {}, path: /Project/Input/IA_MoveUp.frt }}\n    KindOverride: Axis\n    Bindings:\n      - Key R\n",
			FStringView(flyinput::Actions[0].Guid), FStringView(flyinput::Actions[3].Guid)));
	CMigrateRig rig(project, false);
	const std::vector<SDiagnostic> problems = rig.Validate();
	EXPECT_TRUE(std::none_of(
		problems.begin(), problems.end(), [] (const SDiagnostic& Problem) { return Problem.Code == Mig002; }));
}

// The same branch had changed a file the migration moved: a merge keeps the old one, beside its document and with its GUID.
// The part refuses it, so the message names what to do instead - but only where that document is the one beside it.
TEST(MigrateInputTest, AFileThatComesBackBesideItsDocumentIsMig002SayingToDeleteIt)
{
	CInputProject project("Стара поруч з новою");
	project.WriteFlyInput();
	const SMigrateResult first = Migrate(project);
	ASSERT_TRUE(first.bComplete) << Describe(first).CStr();
	FString error;
	ASSERT_TRUE(RecordMigration(project.Root(), "documents.input", nullptr, &error)) << error.CStr();
	const flyinput::SFlyInputFile& action = flyinput::Actions[3];
	project.WriteAsset(
		FString::Format("Input/{}{}", flyinput::Map.Name, flyinput::Map.Extension), flyinput::Map.Text,
		flyinput::Map.Guid);
	project.WriteAsset(FString::Format("Input/{}{}", action.Name, action.Extension), action.Text, action.Guid);
	// Beside a document that is no input action, and where an action was before it moved to another folder: neither is there twice.
	project.WriteAsset("Input/Taken.frtinputaction", "version: 1\naction: Taken\n", JumpGuid);
	project.WriteAsset("Input/Taken.frt", "$type: frt.Material\n$version: 4\nroughness: 0.5\n", FireGuid);
	project.WriteAsset("Input/Moved.frtinputaction", "version: 1\naction: Moved\n", MapGuid);
	project.Write("Рух/Moved.frt", AxisDocument);
	project.Write(
		"Рух/Moved.frt.meta",
		FString::Format("FormatVersion: 1\nGuid: {}\nFormerPaths:\n  - /Project/Input/Moved.frt\n", OtherMapGuid));

	CMigrateRig rig(project, false);
	std::map<FString, FString> messages;
	for (const SDiagnostic& problem : rig.Validate())
	{
		if (problem.Code == Mig002)
		{
			EXPECT_EQ(problem.Severity, ESeverity::Warning);
			messages.emplace(problem.Subject, problem.Message);
		}
	}
	const auto said = [&messages] (FStringView Path)
	{
		const auto it = messages.find(FString(Path));
		return it != messages.end() ? it->second : FString();
	};
	EXPECT_EQ(messages.size(), 4u);
	EXPECT_EQ(
		said("/Project/Input/IAM_Editor.frtinputmap"),
		"'/Project/Input/IAM_Editor.frtinputmap' is a legacy input file, and "
		"Schemas/Migrations.yml records documents.input: /Project/Input/IAM_Editor.frt beside it took its place, so nothing reads it: carry over "
		"what a branch changed in it, if anything, and delete it with its .meta");
	EXPECT_TRUE(said("/Project/Input/IA_MoveUp.frtinputaction")
		.View()
		.Contains("/Project/Input/IA_MoveUp.frt beside it took its place"))
		<< said("/Project/Input/IA_MoveUp.frtinputaction").CStr();
	for (const FStringView path :
		{ FStringView("/Project/Input/Taken.frtinputaction"), FStringView("/Project/Input/Moved.frtinputaction") })
	{
		EXPECT_TRUE(said(path).View().Contains("run FRT.bat assets migrate documents to make it a .frt"))
			<< said(path).CStr();
	}
}

#else

TEST(MigrateInputTest, IsADevTool)
{
	GTEST_SKIP() << "the input migration is a dev tool (FRT_WITH_DEV_TOOLS)";
}

#endif
