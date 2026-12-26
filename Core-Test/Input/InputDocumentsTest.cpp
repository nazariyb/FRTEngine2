// Input actions and input action maps as documents (Input/InputActionData.h; AssetManager-Design §6.2, §14.4), from the text
// to the evaluator. Invariants:
// - frt.InputAction and frt.InputActionMap are Core's data asset types of version 2, each the document type of the asset
//   type of its name, which the DataAsset builder cooks; a map is found by its file's name (InputMap:IAM_Editor);
// - a document has one canonical text: actions by name, an entry's fields in declared order, references with their hints;
//   the fly camera's documents (FlyInputFiles.h) are theirs already;
// - maps are found by their actions' names and assets, actions by their kind;
// - a binding that does not parse is an error at its own line and column (DATA007), an empty one too however it is written; the
//   options of one that count for nothing are one warning there, which validate shows whole; actions written as a list, which no
//   build takes, are DATA009; an entry without an action is DATA001;
// - validate reports every KindOverride (Input.ActionKinds, DATA010), whether it differs from its action's kind or repeats
//   it, also when a run is limited to the path of the action or of the map, and none for a map without one;
// - the build key of an asset whose asset type has a document type of its own holds that type's schema: another field order
//   builds it again;
// - the fly camera's documents go through the registry, the build service and the streamable manager into an evaluator.
// Every tree holds at most ten files, in temp directories with non-ASCII names.
#include <gtest/gtest.h>

#include <algorithm>
#include <optional>
#include <vector>

#include "TestCommon.h"
#include "Assets/Importers/ImporterTestUtils.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Input/FlyInputFiles.h"
#include "Input/InputPipelineFixture.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Types/DataAssetType.h"
#include "Input/InputActionData.h"
#include "Input/InputTypes.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/DocumentIO.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;


namespace inputdocumentstest
{
// One document type in two builds of its module: the second declares its fields the other way round.
struct SOrderA
{
	int32 First = 1;
	int32 Second = 2;
};


struct SOrderB
{
	int32 Second = 2;
	int32 First = 1;
};
}


FRT_DECLARE_TYPE(inputdocumentstest::SOrderA, "InputDocumentsTest.Order");
FRT_DECLARE_TYPE(inputdocumentstest::SOrderB, "InputDocumentsTest.Order");

FRT_REFLECT_STRUCT(inputdocumentstest::SOrderA, meta::DataAsset)
	FRT_FIELD(First)
	FRT_FIELD(Second)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(inputdocumentstest::SOrderB, meta::DataAsset)
	FRT_FIELD(Second)
	FRT_FIELD(First)
FRT_REFLECT_END()


namespace
{
namespace flyinput = frt::test::flyinput;

FString Emit (FStringView Text, reflect::TypeId Type)
{
	reflect::CDataTree tree;
	SDiagnostic error;
	EXPECT_TRUE(reflect::ParseYaml(Text, tree, &error)) << error.Message.CStr();
	FString out;
	EXPECT_TRUE(reflect::EmitDocument(tree, Type, out, &error)) << error.Message.CStr();
	return out;
}
}


TEST(InputDocumentsTest, TheInputTypesAreDataAssetsOfVersionTwoWithAnAssetTypeOfTheirOwnEach)
{
	const reflect::SCoreTypeIds& core = reflect::core_types::Get();
	const CAssetTypeRegistry& assetTypes = CAssetTypeRegistry::Get();
	struct SCase
	{
		reflect::TypeId Type;
		EAssetTypeIndex AssetType;
		const IAssetType* Loader = nullptr;
	};
	for (const SCase& c : {
		SCase { core.InputActionMap, EAssetTypeIndex::InputActionMap, &GetInputActionMapType() },
		SCase { core.InputAction, EAssetTypeIndex::InputAction, &GetInputActionType() }
	})
	{
		const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(c.Type);
		ASSERT_NE(info, nullptr);
		SCOPED_TRACE(info->Name.ToStdString());
		EXPECT_EQ(info->Role, reflect::ETypeRole::DataAsset);
		EXPECT_EQ(info->Version, 2u);
		const SAssetTypeEntry& entry = assetTypes.Get(c.AssetType);
		EXPECT_EQ(entry.Name, info->Name);
		EXPECT_EQ(entry.DocumentType, info->Name);
		EXPECT_EQ(entry.Runtime, c.Loader);
		EXPECT_EQ(assetTypes.FindByDocumentType(c.Type), c.AssetType);
		EXPECT_EQ(GetDefaultAssetType(c.Type), c.AssetType) << "a record of the type is an asset of that kind";
		EXPECT_TRUE(IsDataAssetKind(c.AssetType));
	}
	EXPECT_EQ(assetTypes.Get(EAssetTypeIndex::InputActionMap).PrimaryAlias, "InputMap");
	EXPECT_EQ(assetTypes.Get(EAssetTypeIndex::InputActionMap).Role, EAssetRole::Primary);
	EXPECT_EQ(assetTypes.Get(EAssetTypeIndex::InputAction).Role, EAssetRole::Secondary);
}

TEST(InputDocumentsTest, ADocumentHasOneCanonicalTextWithItsActionsByName)
{
	const reflect::SCoreTypeIds& core = reflect::core_types::Get();
	for (const flyinput::SFlyInputFile& action : flyinput::Actions)
	{
		EXPECT_EQ(Emit(action.Document, core.InputAction), FStringView(action.Document)) << action.Name.CStr();
	}
	EXPECT_EQ(Emit(flyinput::Map.Document, core.InputActionMap), FStringView(flyinput::Map.Document));

	const FString scrambled = Emit(
		"Actions:\n"
		"  Zoom:\n    Bindings:\n      - \"GamepadAxis RightY deadzone=0.2\"\n      - Key E\n    KindOverride: Axis\n"
		"    Action: { path: /Project/Input/Zoom.frt, $asset: 1b0c2d3e4f5a46b7889900aabbccdd01 }\n"
		"  Fire:\n    Bindings: [ MouseButton Left ]\n    Action: { $asset: 1b0c2d3e4f5a46b7889900aabbccdd02 }\n"
		"$version: 2\n$type: frt.InputActionMap\n",
		core.InputActionMap);
	EXPECT_EQ(
		scrambled,
		FStringView(
			"$type: frt.InputActionMap\n$version: 2\nActions:\n"
			"  Fire:\n    Action: { $asset: 1b0c2d3e4f5a46b7889900aabbccdd02 }\n    Bindings:\n      - MouseButton Left\n"
			"  Zoom:\n    Action: { $asset: 1b0c2d3e4f5a46b7889900aabbccdd01, path: /Project/Input/Zoom.frt }\n    KindOverride: Axis\n"
			"    Bindings:\n      - GamepadAxis RightY deadzone=0.2\n      - Key E\n"));
	EXPECT_EQ(Emit(scrambled, core.InputActionMap), scrambled) << "a second pass changes nothing";
}

TEST(InputDocumentsTest, MapsAreFoundByTheirActionsAndActionsByTheirKind)
{
	test::CInputPipeline project("Пошук вводу");
	project.WriteFlyInput();
	project.Write(
		"Input/IA_Zoom.frt", "$type: frt.InputAction\n$version: 2\nKind: Axis\n", "1b0c2d3e4f5a46b7889900aabbccdd01");
	project.Write(
		"Input/IAM_Меню.frt",
		"$type: frt.InputActionMap\n$version: 2\nActions:\n  Open:\n    Action: { $asset: 1b0c2d3e4f5a46b7889900aabbccdd01 }\n    Bindings: [ Key M ]\n",
		"1b0c2d3e4f5a46b7889900aabbccdd02");
	const CRegistryView& view = project.Scan();
	const std::vector<FString> editor { FString("/Project/Input/IAM_Editor.frt") };
	const std::vector<FString> menu { FString("/Project/Input/IAM_Меню.frt") };
	EXPECT_EQ(project.Query("type:InputActionMap Actions.Name=IA_MoveUp"), editor);
	EXPECT_EQ(project.Query("Actions.Name:open"), menu) << "a name, by its beginning, in any case";
	EXPECT_EQ(project.Query("Actions.Action=/Project/Input/IA_Zoom.frt"), menu) << "whatever name the map gives it";
	EXPECT_EQ(project.Query("Kind=Axis"), (std::vector<FString> { FString("/Project/Input/IA_Zoom.frt") }));
	EXPECT_EQ(project.Query("type:InputAction Kind=Button").size(), 4u);
	EXPECT_EQ(project.Query("dep:IAM_Editor").size(), 4u) << "a map needs its actions";

	const std::optional<SRecordId> record = view.FindByPath("/Project/Input/IAM_Editor.frt");
	SAssetData map;
	ASSERT_TRUE(record.has_value() && view.GetRecord(*record, map));
	EXPECT_EQ(map.AssetType, EAssetTypeIndex::InputActionMap);
	EXPECT_EQ(view.FindPrimary("InputMap", "IAM_Editor"), record);
	EXPECT_EQ(map.Type, reflect::core_types::Get().InputActionMap);
}

// The import reads the binding lines with the evaluator's own parser, over the tree, so a problem stands at the line.
TEST(InputDocumentsTest, ABindingThatDoesNotParseIsAnErrorAtItsLineAndAnIgnoredOptionAWarning)
{
	const test::importers::CImporterTree tree("Прив'язки");
	tree.Write(
		"Input/Map.frt",
		"$type: frt.InputActionMap\n$version: 2\nActions:\n"
		"  Fire:\n    Action: { $asset: 1b0c2d3e4f5a46b7889900aabbccdd01 }\n    Bindings:\n      - Key W\n      - Kye W\n      - MouseButton Left turbo=1\n"
		"  UI.Open:\n    Action: { $asset: 1b0c2d3e4f5a46b7889900aabbccdd01 }\n    Bindings: [ Key Enter, \"Key Q scale=fast\", Key ]\n");
	const SAnalyzeResult map = tree.Analyze("Input/Map.frt");
	struct SCase
	{
		FStringLiteral FieldPath;
		ESeverity Severity;
		uint32 Line;
		uint32 Column;
		FStringLiteral Text;
	};
	constexpr SCase cases[] = {
		{ "Actions.Fire.Bindings.1", ESeverity::Error, 8u, 9u, "'Kye' is no input device" },
		{ "Actions.Fire.Bindings.2", ESeverity::Warning, 9u, 9u, "'turbo' is no option of a binding" },
		{ "Actions.UI.Open.Bindings.1", ESeverity::Warning, 12u, 28u, "'scale=fast' has no value of scale" },
		{ "Actions.UI.Open.Bindings.2", ESeverity::Error, 12u, 48u, "the binding names no Key" },
	};
	uint32 found = 0u;
	for (const SDiagnostic& diagnostic : map.Diagnostics)
	{
		found += diagnostic.Code == Data007 ? 1u : 0u;
	}
	EXPECT_EQ(found, std::size(cases)) << test::importers::DescribeDiagnostics(map).CStr();
	for (const SCase& c : cases)
	{
		SCOPED_TRACE(FStringView(c.FieldPath).ToStdString());
		const auto it = std::find_if(map.Diagnostics.begin(), map.Diagnostics.end(), [&] (const SDiagnostic& Diagnostic)
		{
			return Diagnostic.Code == Data007 && Diagnostic.FieldPath == FStringView(c.FieldPath);
		});
		ASSERT_NE(it, map.Diagnostics.end()) << test::importers::DescribeDiagnostics(map).CStr();
		EXPECT_EQ(it->Severity, c.Severity);
		EXPECT_EQ(it->Line, c.Line);
		EXPECT_EQ(it->Column, c.Column);
		EXPECT_TRUE(it->Message.View().Contains(c.Text)) << it->Message.CStr();
	}
}

// The cook writes an entry without text as an empty binding, which the evaluator ignores: the control would do nothing and
// nobody would say so.
TEST(InputDocumentsTest, AnEmptyBindingIsAnErrorHoweverItIsWritten)
{
	const test::importers::CImporterTree tree("Порожні прив'язки");
	tree.Write(
		"Input/Map.frt",
		"$type: frt.InputActionMap\n$version: 2\nActions:\n"
		"  Fire:\n    Action: { $asset: 1b0c2d3e4f5a46b7889900aabbccdd01 }\n    Bindings:\n      - Key W\n      -\n      - ~\n      - \"\"\n");
	const SAnalyzeResult map = tree.Analyze("Input/Map.frt");
	EXPECT_EQ(test::importers::CountDiagnostics(map, ESeverity::Error, Data007), 3u)
		<< test::importers::DescribeDiagnostics(map).CStr();
	// The YAML reader gives a dash with nothing behind it the place of what comes next; the field path counts the entries.
	constexpr uint32 lines[] = { 9u, 9u, 10u };
	for (uint32 i = 0u; i < std::size(lines); ++i)
	{
		const FString fieldPath = FString::Format("Actions.Fire.Bindings.{}", i + 1u);
		SCOPED_TRACE(fieldPath.CStr());
		const auto it = std::find_if(
			map.Diagnostics.begin(), map.Diagnostics.end(),
			[&] (const SDiagnostic& Diagnostic) { return Diagnostic.FieldPath == fieldPath; });
		ASSERT_NE(it, map.Diagnostics.end()) << test::importers::DescribeDiagnostics(map).CStr();
		EXPECT_EQ(it->Severity, ESeverity::Error);
		EXPECT_EQ(it->Line, lines[i]);
		EXPECT_TRUE(it->Message.View().Contains("the binding is empty")) << it->Message.CStr();
	}
}

// The cook takes a keyed array only as a map by its key: without the gatherer's word, such a map would validate clean and then
// not load.
TEST(InputDocumentsTest, ActionsWrittenAsAListAreAnErrorAsNoBuildTakesThem)
{
	test::CInputPipeline project("Дії списком");
	project.Write(
		"Input/Fire.frt", "$type: frt.InputAction\n$version: 2\nKind: Button\n", "1b0c2d3e4f5a46b7889900aabbccdd01");
	project.Write(
		"Input/List.frt",
		"$type: frt.InputActionMap\n$version: 2\nActions:\n"
		"  - { Name: Fire, Action: { $asset: 1b0c2d3e4f5a46b7889900aabbccdd01 }, KindOverride: Axis, Bindings: [ Mouse Left ] }\n",
		"1b0c2d3e4f5a46b7889900aabbccdd02");
	project.Scan();
	const std::vector<SDiagnostic> problems = project.ValidateFor(Data009);
	ASSERT_EQ(problems.size(), 1u) << test::rules::DescribeDiagnostics(problems).CStr();
	EXPECT_EQ(problems[0].Severity, ESeverity::Error);
	EXPECT_EQ(problems[0].Subject, "/Project/Input/List.frt");
	EXPECT_EQ(problems[0].FieldPath, "Actions");
	EXPECT_EQ(problems[0].Line, 4u);
	EXPECT_TRUE(problems[0].Message.View().Contains("expected a map keyed by Name")) << problems[0].Message.CStr();
#if FRT_WITH_DEV_TOOLS
	project.StartService();
	const FString why = project.Build(project.IdOf("/Project/Input/List.frt"));
	EXPECT_TRUE(why.Contains("expected a keyed map, found a sequence")) << why.CStr();
#endif
}

// `validate` shows one problem of a code at a field, so two warnings at one binding would show one after the other.
TEST(InputDocumentsTest, ABindingsIgnoredOptionsAreOneWarningThatNamesThemAll)
{
	test::CInputPipeline project("Зайві параметри");
	project.Write(
		"Input/Fire.frt", "$type: frt.InputAction\n$version: 2\nKind: Button\n", "1b0c2d3e4f5a46b7889900aabbccdd01");
	project.Write(
		"Input/Map.frt",
		"$type: frt.InputActionMap\n$version: 2\nActions:\n  Fire:\n"
		"    Action: { $asset: 1b0c2d3e4f5a46b7889900aabbccdd01 }\n    Bindings: [ Key W turbo=1 foo=2 ]\n",
		"1b0c2d3e4f5a46b7889900aabbccdd02");
	project.Scan();
	const std::vector<SDiagnostic> problems = project.ValidateFor(Data007);
	ASSERT_EQ(problems.size(), 1u) << test::rules::DescribeDiagnostics(problems).CStr();
	EXPECT_EQ(problems[0].Severity, ESeverity::Warning);
	EXPECT_EQ(problems[0].FieldPath, "Actions.Fire.Bindings.0");
	EXPECT_TRUE(problems[0].Message.View().Contains("'turbo'") && problems[0].Message.View().Contains("'foo'"))
		<< problems[0].Message.CStr();
}

TEST(InputDocumentsTest, AnEntryWithoutAnActionIsData001)
{
	const test::importers::CImporterTree tree("Без дії");
	tree.Write(
		"Input/Map.frt",
		"$type: frt.InputActionMap\n$version: 2\nActions:\n  Fire:\n    Bindings: [ Key W ]\n  Jump:\n    Action: ~\n");
	const SAnalyzeResult map = tree.Analyze("Input/Map.frt");
	std::vector<FString> paths;
	for (const SDiagnostic& diagnostic : map.Diagnostics)
	{
		if (diagnostic.Code == Data001)
		{
			EXPECT_EQ(diagnostic.Severity, ESeverity::Error);
			paths.push_back(diagnostic.FieldPath);
		}
	}
	std::sort(paths.begin(), paths.end());
	EXPECT_EQ(paths, (std::vector<FString> { FString("Actions.Fire.Action"), FString("Actions.Jump.Action") }))
		<< test::importers::DescribeDiagnostics(map).CStr();
}

// An override is a choice worth a look: it says that two maps want one action to be two things, or it says nothing.
TEST(InputDocumentsTest, EveryKindOverrideIsAWarningWhetherItDiffersFromItsActionsKindOrRepeatsIt)
{
	test::CInputPipeline project("Перевизначення виду");
	project.Write(
		"Input/Fire.frt", "$type: frt.InputAction\n$version: 2\nKind: Button\n", "1b0c2d3e4f5a46b7889900aabbccdd01");
	project.Write(
		"Input/UI.Zoom.frt", "$type: frt.InputAction\n$version: 2\nKind: Axis\n", "1b0c2d3e4f5a46b7889900aabbccdd02");
	const FStringView actions = "    Action: { $asset: 1b0c2d3e4f5a46b7889900aabbccdd01 }\n";
	project.Write(
		"Input/Overrides.frt",
		FString::Format(
			"$type: frt.InputActionMap\n$version: 2\nActions:\n  Differs:\n{0}    KindOverride: Axis\n"
			"  Plain:\n{0}  UI.Same:\n    Action: {{ $asset: 1b0c2d3e4f5a46b7889900aabbccdd02 }}\n    KindOverride: Axis\n",
			actions),
		"1b0c2d3e4f5a46b7889900aabbccdd03");
	project.Write(
		"Input/Plain.frt", FString::Format("$type: frt.InputActionMap\n$version: 2\nActions:\n  Fire:\n{}", actions),
		"1b0c2d3e4f5a46b7889900aabbccdd04");
	project.Scan();

	const auto expectBoth = [] (const std::vector<SDiagnostic>& Problems)
	{
		ASSERT_EQ(Problems.size(), 2u) << test::rules::DescribeDiagnostics(Problems).CStr();
		for (const SDiagnostic& problem : Problems)
		{
			EXPECT_EQ(problem.Severity, ESeverity::Warning);
			EXPECT_EQ(problem.Subject, "/Project/Input/Overrides.frt");
			EXPECT_TRUE(problem.Message.View().StartsWith("Input.ActionKinds: ")) << problem.Message.CStr();
		}
		const bool bInOrder = Problems[0].FieldPath == "Actions.Differs.KindOverride";
		const SDiagnostic& differs = Problems[bInOrder ? 0u : 1u];
		const SDiagnostic& same = Problems[bInOrder ? 1u : 0u];
		EXPECT_EQ(differs.FieldPath, "Actions.Differs.KindOverride");
		EXPECT_EQ(differs.Line, 6u);
		EXPECT_TRUE(
			differs.Message.View().Contains("'/Project/Input/Fire.frt' is of kind Button: set the action's Kind"))
			<< differs.Message.CStr();
		EXPECT_EQ(same.FieldPath, "Actions.UI.Same.KindOverride");
		EXPECT_EQ(same.Line, 11u);
		EXPECT_TRUE(same.Message.View().Contains("repeats the kind its action '/Project/Input/UI.Zoom.frt' has (Axis)"))
			<< same.Message.CStr();
	};
	expectBoth(project.ValidateKinds());
	expectBoth(project.ValidateKinds(std::vector<FString> { FString("/Project/Input/Overrides.frt") }, true));
	expectBoth(project.ValidateKinds(std::vector<FString> { FString("/Project/Input/Fire.frt") }));
	EXPECT_TRUE(project.ValidateKinds(std::vector<FString> {}).empty()) << "a commit of nothing";
	EXPECT_TRUE(project.ValidateKinds(std::nullopt, true).empty()) << "a quick run over everything reads no document";

	// The action's kind is edited, and the override that made up for it repeats it now.
	project.Tree.WriteProjectContent("Input/Fire.frt", "$type: frt.InputAction\n$version: 2\nKind: Axis\n");
	project.Rescan("/Project/Input/Fire.frt");
	const std::vector<SDiagnostic> after = project.ValidateKinds();
	EXPECT_EQ(
		std::count_if(
			after.begin(), after.end(),
			[] (const SDiagnostic& Problem) { return Problem.Message.View().Contains("repeats"); }),
		2)
		<< test::rules::DescribeDiagnostics(after).CStr();
}

#if FRT_WITH_DEV_TOOLS

// An asset cooked for another field order is unreadable to its loader (the cook SchemaHash), so its key must have the schema.
// It had for frt.DataAsset alone; the input types, and any module's, have an asset type of their own.
TEST(InputDocumentsTest, AnotherFieldOrderBuildsADocumentOfAnAssetTypeOfItsOwnAgain)
{
	FRT_TEST_MEMORY_POOL();
	SAssetTypeInfo info;
	info.Name = "InputDocumentsTest.Order";
	info.DocumentType = "InputDocumentsTest.Order";
	const EAssetTypeIndex assetType = CAssetTypeRegistry::Get().Register(info);
	ASSERT_NE(assetType, EAssetTypeIndex::Invalid) << CAssetTypeRegistry::Get().GetLastErrorText().ToStdString();
	ASSERT_TRUE(IsDataAssetKind(assetType));
	test::CInputPipeline project("Порядок полів");
	project.Write(
		"Дані/Порядок.frt", "$type: InputDocumentsTest.Order\nFirst: 7\nSecond: 9\n",
		"1b0c2d3e4f5a46b7889900aabbccdd01");

	const auto build = [&] (const reflect::STypeDesc* Type) -> uint64
	{
		const test::CScopedTestTypes types({ Type }, "Core-Test.InputDocuments");
		EXPECT_TRUE(types.IsRegistered());
		SAssetData data;
		const CRegistryView& view = project.Scan();
		const std::optional<SRecordId> record = view.FindByPath("/Project/Дані/Порядок.frt");
		EXPECT_TRUE(record.has_value() && view.GetRecord(*record, data));
		EXPECT_EQ(data.AssetType, assetType);
		project.StartService();
		const FString why = project.Build(data.Id64);
		EXPECT_TRUE(why.IsEmpty()) << why.CStr();
		const uint64 builds = project.Service != nullptr ? project.Service->GetCounters().Builds : 0u;
		project.StopService();
		project.Registry->ShutDown();
		project.Registry.reset();
		return builds;
	};
	const reflect::STypeDesc* const a = test::TypeDescOf<inputdocumentstest::SOrderA>();
	const reflect::STypeDesc* const b = test::TypeDescOf<inputdocumentstest::SOrderB>();
	EXPECT_EQ(build(a), 1u);
	EXPECT_EQ(build(a), 0u) << "the same schema: the value built before";
	EXPECT_EQ(build(b), 1u) << "another field order: another value";
	EXPECT_EQ(build(a), 0u) << "the first value is still in the DDC";
}

TEST(InputDocumentsTest, TheFlyCamerasDocumentsReachAnEvaluatorThroughTheRegistryTheBuildServiceAndTheManager)
{
	FRT_TEST_MEMORY_POOL();
	test::CInputPipeline project("Ввід від документа до гри");
	project.WriteFlyInput();
	project.Scan();
	project.StartService();
	ASSERT_NE(project.Service, nullptr);

	CRegistryCatalog catalog(*project.Registry);
	const test::CInputPipeline::SKeyResult key = project.PressKeyThroughMap(
		catalog, *project.Dispatcher, project.Service.get(), "IAM_Editor", input::KeyCode::S, "IA_MoveForward");
	EXPECT_TRUE(key.bLoaded);
	EXPECT_EQ(key.Actions, 4u);
	EXPECT_TRUE(key.State.bPressed);
	EXPECT_EQ(key.State.Value, -1.0f) << "an axis, by the map's override";
}

#endif
