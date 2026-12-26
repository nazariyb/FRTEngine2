// README.md's "ABI version 11" note, compiled and run as it is written: the source edits it asks of a version 10 game, in a
// game that has all of them (the frozen Demo, Core-Test/FrozenTemplates/v10, held its models and materials by reference in
// version 10, so of the edits for those it needs the call that takes the handle alone). A source that names materials and no
// model has other includes to add: MigrationNoteV11MaterialTest.cpp. Invariants:
// - the edits compile with the includes the note names, above every other include of this file (the precompiled header holds
//   the standard library and the string types only): what a signature or an include of the note gets wrong does not build;
// - and the note does name each include the two files add, so one that a file needs can't be put there alone;
// - played as a host plays a game - BuildWorld and BeginPlay each in a loading phase - it holds a Ready model, a Ready
//   material and a material made in code, and its map's actions and the copied ReadFlyCameraInput follow the device, with no
//   synchronous load and no LOAD00x line; a Tick without a device releases what was held;
// - over a project without the map: BeginPlay logs one LOAD001, the game holds no map, Tick runs, and nothing under Content/
//   is written, where version 10 made the file;
// - over a map that does not load when Play starts: the game plays on without its actions, and has them within the frames
//   that load the repaired file, with no new Play;
// - over a model and a material that do not build when the world is built, with one LOAD001 for each asset that failed: the
//   entities, and those of the copy the editor plays, show both within the frames that load the repaired files;
// - over a model and a material the project lacks: one LOAD001 each, empty handles, the default material.

// What a version 10 game that flies a camera and loads a model by path includes already.
#include "Entity.h"
#include "GameInstance.h"
#include "WorldScene.h"
#include "Graphics/FlyCamera.h"
#include "Graphics/MeshGeneration.h"
#include "Graphics/Model.h"
// The note's.
#include "Input/InputSystem.h"
#include "Input/InputActionData.h"
#include "Input/InputMapEvaluator.h"
#include "Assets/AssetRefConst.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Manager/LoadSet.h"


namespace
{
using namespace frt;

// FRT_ASSET("<guid from its .meta>", "<its mount path>") for each file version 10 named by path.
constexpr assets::SAssetRefConst Map = FRT_ASSET("7e8d9bb3b8b7450b958b27b53d5f659c", "/Project/Input/IAM_Editor.frt");
constexpr assets::SAssetRefConst Duck = FRT_ASSET("38cc1301eff24814951eedafd5800f8d", "/Project/Models/Duck/Duck.gltf");
constexpr assets::SAssetRefConst Paint = FRT_ASSET("5f0c1d2e3b4a49688796a5b4c3d2e1f0", "/Project/Paint.frt");

// Edit 1's copy from Templates/Demo/Source, where version 10 had graphics::ReadFlyCameraInput read the map itself.
float AxisValue (const input::CInputMapEvaluator& Input, FStringView Name)
{
	const input::SInputActionState* state = Input.FindActionState(Name);
	return state != nullptr ? state->Value : 0.0f;
}

graphics::SFlyCameraInput ReadFlyCameraInput (
	const input::CInputMapEvaluator& Input,
	const input::CInputSystem& Device,
	const Vector2f& LookDelta)
{
	graphics::SFlyCameraInput out;
	const input::SInputActionState* enableMove = Input.FindActionState("IA_EnableMove");
	out.bActive = enableMove != nullptr && enableMove->bDown;
	if (!out.bActive)
	{
		return out;
	}
	out.LookDelta = LookDelta;
	out.Move = Vector3f::ForwardVector * AxisValue(Input, "IA_MoveForward")
		+ Vector3f::LeftVector * AxisValue(Input, "IA_MoveLeft")
		+ Vector3f::UpVector * AxisValue(Input, "IA_MoveUp");
	out.Wheel = Device.GetMouseWheelDelta();
	return out;
}


class CNoteGame final : public GameInstance
{
public:
	virtual void BuildWorld (const SGameContext& Context) override
	{
		// Edit 2, was: Model = graphics::SRenderModel::LoadFromFile(content / "Models/Duck/Duck.gltf", Context.Materials);
		// Edit 3, was: Material = Context.Materials.LoadOrCreateMaterial(content / "Paint.frt", {});
		Context.WorldAssets.Preload({ Duck, Paint });
		Context.WorldAssets.WaitUntilComplete();
		Model = Context.Assets.LoadNow<graphics::SRenderModel>(Duck);
		Material = Context.Assets.LoadNow<graphics::SMaterial>(Paint);
		Context.World.SpawnEntity("Duck")->RenderModel->Model = Model;
		Context.World.SpawnEntity("Cube")->RenderModel->Model =
			graphics::SRenderModel::FromMesh(graphics::mesh::GenerateCube(Vector3f(1.0f), 1u), Material);
		// Edit 3, a material with no file, was: Glow = Context.Materials.LoadOrCreateMaterial("", glow);
		graphics::SMaterial glow;
		glow.EmissiveIntensity = GlowIntensity;
		Glow = Context.Assets.RegisterTransient<graphics::SMaterial>(
			std::move(glow), { "NoteGame.Glow", static_cast<uint64>(GlowIntensity) });
	}

	virtual void BeginPlay (const SGameContext& Context) override
	{
		// Edit 1, was: Actions = Context.InputActions.LoadOrCreateActionMap(content / "Input/IAM_Editor.frtinputmap");
		Context.WorldAssets.Preload({ Map });
		Context.WorldAssets.WaitUntilComplete();
		Input = input::CInputMapEvaluator(Context.Assets.LoadNow<input::SInputActionMapData>(Map));
	}

	virtual void Tick (const SGameContext&, const SGameFrame& Frame) override
	{
		++Ticks;
		Input.Evaluate(Frame.Input.Device);
		// Was: Actions->ActionMap.FindActionState(...), and OnActionEvent for the two counts.
		if (const input::SInputActionState* const forward = Input.FindActionState("IA_MoveForward"))
		{
			Forward = forward->Value;
			Presses += forward->bPressed ? 1u : 0u;
			Releases += forward->bReleased ? 1u : 0u;
		}
		// Was: graphics::ReadFlyCameraInput(Actions->ActionMap, *Frame.Input.Device, Frame.Input.LookDelta).
		Fly = Frame.Input.Device != nullptr
			? ReadFlyCameraInput(Input, *Frame.Input.Device, Frame.Input.LookDelta)
			: graphics::SFlyCameraInput {};
	}

	static constexpr float GlowIntensity = 4.0f;
	assets::TAssetPtr<graphics::SRenderModel> Model;
	assets::TAssetPtr<graphics::SMaterial> Material;
	assets::TAssetPtr<graphics::SMaterial> Glow;
	input::CInputMapEvaluator Input;
	graphics::SFlyCameraInput Fly;
	float Forward = 0.0f;
	uint32 Presses = 0u;
	uint32 Releases = 0u;
	uint32 Ticks = 0u;
};
}


// ---------------- The note's text and the host ----------------

#include <gtest/gtest.h>

#include "BuildConfig.h"

#if FRT_WITH_DEV_TOOLS
#include <filesystem>
#include <optional>
#include <system_error>
#include <vector>

#include "TestCommon.h"
#include "Graphics/MaterialStageWorld.h"
#include "Input/FlyInputFiles.h"
#include "Log/LogCapture.h"

#include "EnginePaths.h"
#include "Input/PlatformInput.h"
#include "Platform/Platform.h"


namespace
{
using test::material_stage::CMaterialStage;

constexpr input::WindowId NoteWindow = 43u;

void SendW (bool bDown)
{
	input::SKeyboardEventData data;
	data.Header.Window = NoteWindow;
	data.Key = input::KeyCode::W;
	data.Action = bDown ? input::EInputAction::Pressed : input::EInputAction::Released;
	input::CPlatformInputQueue::Enqueue(data);
}

void SendRightButton (bool bDown)
{
	input::SMouseButtonEventData data;
	data.Header.Window = NoteWindow;
	data.Button = input::EMouseButton::Right;
	data.Action = bDown ? input::EInputAction::Pressed : input::EInputAction::Released;
	input::CPlatformInputQueue::Enqueue(data);
}

uint32 CountLines (const test::CLogCapture& Capture, FStringView Text)
{
	uint32 count = 0u;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		count += entry.Line.Contains(Text) ? 1u : 0u;
	}
	return count;
}

// Every file and folder below Dir: its path, its size and its write time.
std::vector<FString> List (const std::filesystem::path& Dir)
{
	std::vector<FString> out;
	for (const std::filesystem::directory_entry& entry : std::filesystem::recursive_directory_iterator(Dir))
	{
		out.push_back(FString::Format(
			"{} {} {}", FString::FromPath(entry.path().lexically_relative(Dir)),
			entry.is_regular_file() ? entry.file_size() : 0u, entry.last_write_time().time_since_epoch().count()));
	}
	std::ranges::sort(out);
	return out;
}

// World's project: the Demo template's Duck folder, a material with a roughness of its own and, with bMap, the fly camera's
// input map with its actions, as `migrate documents` writes them.
bool WriteProject (CMaterialStage& World, bool bMap)
{
	std::error_code ec;
	const std::filesystem::path duck = World.Content("Models/Duck");
	std::filesystem::create_directories(duck, ec);
	std::filesystem::copy(
		paths::GetEngineDir() / "Templates" / "Demo" / "Content" / "Models" / "Duck", duck,
		std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing, ec);
	bool bWritten = !ec
		&& test::material_stage::WriteAsset(
			World.Content("Paint.frt"), test::material_stage::MaterialDocument("roughness: 0.25\n"),
			"5f0c1d2e3b4a49688796a5b4c3d2e1f0");
	if (bMap)
	{
		const auto write = [&World] (const test::flyinput::SFlyInputFile& File)
		{
			return test::material_stage::WriteAsset(
				World.Content(FString::Format("Input/{}.frt", File.Name).View()), File.Document, File.Guid);
		};
		for (const test::flyinput::SFlyInputFile& action : test::flyinput::Actions)
		{
			bWritten = write(action) && bWritten;
		}
		bWritten = write(test::flyinput::Map) && bWritten;
	}
	return bWritten;
}

// Call inside a loading phase of World's manager, as a host calls BuildWorld and BeginPlay; whether the phase ended.
template <typename TCall>
bool InPhase (CMaterialStage& World, FStringView Name, TCall&& Call)
{
	assets::SLoadingPhaseScope phase = World.Manager().BeginLoadingPhase(Name);
	Call();
	return phase.End(120.0);
}
}


// The includes below the line "// The note's." of the two files that compile the note's edits, each by its name in README.md's
// note. Seen failing with README's text from before it named Input/InputSystem.h and Graphics/Render/Material.h.
TEST(MigrationNoteV11Test, TheNoteNamesEveryIncludeItsEditsNeed)
{
	const std::filesystem::path engine = paths::GetEngineDir();
	const std::optional<FString> readme = platform::ReadFileText(engine / "README.md");
	ASSERT_TRUE(readme.has_value());
	const FStringView note =
		readme->View().SplitFirst("**Migration from 10.**").Right.SplitFirst("A module built for 10 is refused").Left;
	ASSERT_FALSE(note.IsEmpty()) << "README.md has no migration note from 10";
	for (const FStringView file :
		{ FStringView("MigrationNoteV11Test.cpp"), FStringView("MigrationNoteV11MaterialTest.cpp") })
	{
		const std::optional<FString> source = platform::ReadFileText(engine / "Core-Test" / "Engine" / file.ToPath());
		ASSERT_TRUE(source.has_value()) << FString(file).CStr();
		uint32 count = 0u;
		FStringView rest = source->View().SplitFirst("\n// The note's.").Right.SplitFirst('\n').Right;
		while (rest.StartsWith("#include \""))
		{
			const FStringView header = rest.SplitFirst('"').Right.SplitFirst('"').Left;
			EXPECT_TRUE(note.Contains(FString::Format("`{}`", header)))
				<< FString(file).CStr() << " needs " << FString(header).CStr();
			rest = rest.SplitFirst('\n').Right;
			++count;
		}
		EXPECT_GE(count, 4u) << FString(file).CStr() << ": its list of the note's includes was not found";
	}
}

// The calls that take the map, a model and a material, in the note and in this file's game, word for word but for the constant's
// name: the tests below are about those. The games that show the edits make the same calls, each with its own constants, and
// so does the game of MigrationNoteV11MaterialTest.cpp for its material.
TEST(MigrationNoteV11Test, TheNoteTakesTheMapTheModelsAndTheMaterialsAsTheGameOfThisFileDoes)
{
	const std::filesystem::path engine = paths::GetEngineDir();
	const std::optional<FString> readme = platform::ReadFileText(engine / "README.md");
	const std::optional<FString> source =
		platform::ReadFileText(engine / "Core-Test" / "Engine" / "MigrationNoteV11Test.cpp");
	const std::optional<FString> materialSource =
		platform::ReadFileText(engine / "Core-Test" / "Engine" / "MigrationNoteV11MaterialTest.cpp");
	ASSERT_TRUE(readme.has_value() && source.has_value() && materialSource.has_value());
	const FStringView note =
		readme->View().SplitFirst("**Migration from 10.**").Right.SplitFirst("A module built for 10 is refused").Left;
	// What follows Before in this file up to the constant: "Context.Assets.<call><<type>>(".
	const auto callAfter = [&source] (FStringView Before)
	{
		return FString::Format("{}(", source->View().SplitFirst(Before).Right.SplitFirst('(').Left);
	};
	const FString map = callAfter("\t\tInput = input::CInputMapEvaluator(");
	const FString model = callAfter("\t\tModel = ");
	const FString material = callAfter("\t\tMaterial = ");
	ASSERT_TRUE(map.EndsWith("<input::SInputActionMapData>(")) << map.CStr();
	ASSERT_TRUE(model.EndsWith("<graphics::SRenderModel>(")) << model.CStr();
	ASSERT_TRUE(material.EndsWith("<graphics::SMaterial>(")) << material.CStr();
	EXPECT_TRUE(note.Contains(FString::Format("`{}Map)`", map))) << map.CStr() << " is not in the note";
	EXPECT_TRUE(note.Contains(FString::Format("`{}Ref)`", model))) << model.CStr() << " is not in the note";
	EXPECT_TRUE(note.Contains(FString::Format("`{}Ref)`", material))) << material.CStr() << " is not in the note";
	EXPECT_TRUE(materialSource->View().Contains(FString::Format("\t\tMaterial = {}", material)))
		<< "MigrationNoteV11MaterialTest.cpp takes its material in another way";
	for (const FStringView file : {
		FStringView("Templates/Demo/Source/DemoGame.cpp"),
		FStringView("Core-Test/FrozenTemplates/v10/Demo/Source/DemoGame.cpp")
	})
	{
		const std::optional<FString> game = platform::ReadFileText(engine / file.ToPath());
		ASSERT_TRUE(game.has_value()) << FString(file).CStr();
		EXPECT_TRUE(game->View().Contains(FString::Format("CInputMapEvaluator({}", map)))
			<< FString(file).CStr() << " takes its map in another way than the note";
		// Both have `using namespace frt::graphics`.
		for (const FString& call : { model, material })
		{
			EXPECT_TRUE(game->View().Contains(call.Replace("graphics::", "")))
				<< FString(file).CStr() << " does not call " << call.CStr();
		}
		EXPECT_FALSE(game->View().Contains("TryGet<"))
			<< FString(file).CStr() << " takes an asset in another way than the note";
	}
}

TEST(MigrationNoteV11Test, TheThreeSourceEditsLoadPlayAndReleaseAsTheNoteSays)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage stage("Нотатка 迁移");
	ASSERT_TRUE(WriteProject(stage, true));
	ASSERT_TRUE(stage.Start().IsEmpty());
	const uint64 syncBefore = stage.Manager().GetStats().SyncLoadsInGameplay;
	test::CLogCapture capture;
	{
		CWorldScene world;
		ASSERT_TRUE(world.Initialize());
		const SGameContext context {
			world, stage.Assets(), stage.WorldAssets, stage.Stage->GetModuleAssets(), stage.Config
		};
		CNoteGame game;
		ASSERT_TRUE(InPhase(stage, "BuildWorld", [&] { game.BuildWorld(context); }));
		ASSERT_TRUE(InPhase(stage, "BeginPlay", [&] { game.BeginPlay(context); }));

		ASSERT_TRUE(game.Model.IsReady());
		EXPECT_EQ(game.Model->Materials.size(), 2u) << "the Duck's";
		ASSERT_TRUE(game.Material.IsReady());
		EXPECT_FLOAT_EQ(game.Material->Roughness, 0.25f) << "the file's value, not a default";
		ASSERT_TRUE(game.Glow.IsReady());
		EXPECT_FLOAT_EQ(game.Glow->EmissiveIntensity, CNoteGame::GlowIntensity);
		ASSERT_TRUE(game.Input.GetMap().IsReady());
		EXPECT_EQ(game.Input.GetActionStates().size(), std::size(test::flyinput::Actions));

		input::CInputSystem device;
		device.Clear();   // what another test queued
		device.SetDefaultWindow(NoteWindow);
		const auto tick = [&] (const input::CInputSystem* Device)
		{
			device.Update(1.0f / 60.0f);
			SGameFrame frame;
			frame.Input.Device = Device;
			game.Tick(context, frame);
		};
		tick(&device);
		EXPECT_EQ(game.Forward, 0.0f);
		SendW(true);
		tick(&device);
		EXPECT_EQ(game.Forward, 1.0f);
		tick(&device);
		EXPECT_EQ(game.Presses, 1u) << "held: pressed once";
		EXPECT_EQ(game.Releases, 0u);
		tick(nullptr);
		EXPECT_EQ(game.Forward, 0.0f) << "a Tick without a device releases every held action";
		EXPECT_EQ(game.Releases, 1u);
		tick(&device);
		EXPECT_EQ(game.Forward, 1.0f) << "the device is back, W still held";
		EXPECT_FALSE(game.Fly.bActive) << "the camera flies while the right button is held";
		SendRightButton(true);
		tick(&device);
		EXPECT_TRUE(game.Fly.bActive);
		EXPECT_EQ(game.Fly.Move.x, Vector3f::ForwardVector.x) << "W alone";
		EXPECT_EQ(game.Fly.Move.y, Vector3f::ForwardVector.y);
		EXPECT_EQ(game.Fly.Move.z, Vector3f::ForwardVector.z);
		SendRightButton(false);
		SendW(false);
		tick(&device);
		EXPECT_EQ(game.Forward, 0.0f);
		EXPECT_EQ(game.Presses, 2u);
		EXPECT_EQ(game.Releases, 2u);
		device.Clear();
	}
	EXPECT_EQ(stage.Manager().GetStats().SyncLoadsInGameplay, syncBefore) << "the phases waited, not the game";
	EXPECT_EQ(CountLines(capture, "LOAD00"), 0u);
	stage.Stop();
}

TEST(MigrationNoteV11Test, AMapTheProjectLacksIsOneLoad001AndNoFileAndTheGamePlaysOn)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage stage("Нотатка 迁移 без мапи");
	ASSERT_TRUE(WriteProject(stage, false));
	ASSERT_TRUE(stage.Start().IsEmpty());
	ASSERT_TRUE(stage.WaitIdle());   // what the start itself still writes is no work of BeginPlay's
	const std::vector<FString> before = List(stage.Content(""));
	ASSERT_FALSE(before.empty());
	{
		CWorldScene world;
		ASSERT_TRUE(world.Initialize());
		const SGameContext context {
			world, stage.Assets(), stage.WorldAssets, stage.Stage->GetModuleAssets(), stage.Config
		};
		CNoteGame game;
		test::CLogCapture capture;
		ASSERT_TRUE(InPhase(stage, "BeginPlay", [&] { game.BeginPlay(context); }));
		EXPECT_FALSE(game.Input.GetMap().IsValid())
			<< "an id that is unknown has no type, so LoadNow gave an empty pointer";
		input::CInputSystem device;
		device.Clear();
		device.SetDefaultWindow(NoteWindow);
		SendW(true);
		for (uint32 i = 0u; i < 3u; ++i)
		{
			device.Update(1.0f / 60.0f);
			SGameFrame frame;
			frame.Input.Device = i < 2u ? &device : nullptr;
			game.Tick(context, frame);
			stage.Frame();
		}
		device.Clear();
		EXPECT_EQ(game.Ticks, 3u);
		EXPECT_EQ(game.Forward, 0.0f);
		EXPECT_TRUE(game.Input.GetActionStates().empty());
		EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
		EXPECT_EQ(CountLines(capture, "LOAD00"), 1u) << "and no other";
	}
	EXPECT_TRUE(stage.WaitIdle());
	EXPECT_EQ(List(stage.Content("")), before) << "BeginPlay wrote below Content/";
	stage.Stop();
}

// Seen failing with TryGet in BeginPlay, which gives an empty pointer for a map that did not load: nothing then follows the
// file.
TEST(MigrationNoteV11Test, AMapWithABrokenLineWorksOnceItIsRepairedWithoutANewPlay)
{
	FRT_TEST_MEMORY_POOL();
	const FStringView good = test::flyinput::Map.Document;
	struct SCase
	{
		FString Name;
		FString Document;
	};
	const SCase cases[] = {
		{
			FString("a list that is never closed"),
			FString(good).Replace("      - Key W scale=1\n", "      - [ Key W scale=1\n")
		},
		{
			FString("a reference that is none"),
			FString(good).Replace("$asset: 69260ebe9b61454a892f65cea0e6bcc5", "$asset: forward")
		},
	};
	for (const SCase& c : cases)
	{
		SCOPED_TRACE(c.Name.CStr());
		CMaterialStage stage("Нотатка 迁移 зламана мапа");
		ASSERT_TRUE(WriteProject(stage, true));
		const std::filesystem::path file = stage.Content("Input/IAM_Editor.frt");
		ASSERT_NE(c.Document, good);
		ASSERT_TRUE(platform::WriteFileText(file, c.Document));
		ASSERT_TRUE(stage.Start({ .bWatcher = true }).IsEmpty());
		const uint64 syncBefore = stage.Manager().GetStats().SyncLoadsInGameplay;
		{
			CWorldScene world;
			ASSERT_TRUE(world.Initialize());
			const SGameContext context {
				world, stage.Assets(), stage.WorldAssets, stage.Stage->GetModuleAssets(), stage.Config
			};
			CNoteGame game;
			ASSERT_TRUE(InPhase(stage, "BeginPlay", [&] { game.BeginPlay(context); }));
			input::CInputSystem device;
			device.Clear();
			device.SetDefaultWindow(NoteWindow);
			SendW(true);
			const auto tick = [&]
			{
				device.Update(1.0f / 60.0f);
				SGameFrame frame;
				frame.Input.Device = &device;
				game.Tick(context, frame);
			};
			for (uint32 i = 0u; i < 3u; ++i)
			{
				tick();
				stage.Frame();
			}
			EXPECT_TRUE(game.Input.GetActionStates().empty());
			EXPECT_EQ(game.Forward, 0.0f);

			ASSERT_TRUE(platform::WriteFileText(file, good));
			EXPECT_TRUE(stage.FramesUntil([&]
			{
				stage.Watcher->Pump();   // as the engine's loop does each frame
				tick();
				return !game.Input.GetActionStates().empty();
			}));
			EXPECT_EQ(game.Input.GetActionStates().size(), std::size(test::flyinput::Actions));
			EXPECT_EQ(game.Forward, 1.0f) << "W is held";
			device.Clear();
		}
		EXPECT_EQ(stage.Manager().GetStats().SyncLoadsInGameplay, syncBefore) << "BeginPlay is a loading phase";
		stage.Stop();
	}
}

// Seen failing with TryGet in BuildWorld, which gives an empty handle for an asset that did not load: the manager loads both
// again once they are repaired, and nothing in the world shows it - the Duck's entity has no model, the cube the default
// material (roughness 1).
TEST(MigrationNoteV11Test, AModelAndAMaterialThatDoNotBuildAreInTheWorldOnceTheyAreRepairedWithoutANewPlay)
{
	FRT_TEST_MEMORY_POOL();
	const std::optional<FString> goodDuck = platform::ReadFileText(
		paths::GetEngineDir() / "Templates" / "Demo" / "Content" / "Models" / "Duck" / "Duck.gltf");
	ASSERT_TRUE(goodDuck.has_value());
	const FString goodPaint = test::material_stage::MaterialDocument("roughness: 0.25\n");
	struct SCase
	{
		FString Name;
		FString Duck;                  // Duck.gltf's text
		FString Paint;                 // Paint.frt's
		std::vector<FString> Failed;   // the subjects that fail, one LOAD001 line each, in any order
		// What the model holds and cannot build either. A load of it that still runs when the model fails stops without a line, as
		// nothing else wants it: one line or none, by the order in which the builds end.
		std::vector<FString> FailedOrStopped;
	};
	const SCase cases[] = {
		{
			FString("documents cut short"),
			FString("{ \"asset\": "),
			test::material_stage::MaterialDocument("roughness: [ 0.25\n"),
			{ "/Project/Models/Duck/Duck.gltf", "/Project/Paint.frt" },
			{}
		},
		// The model's record keeps its sub-assets here, so its mesh and its materials' documents are loaded with it.
		{
			FString("a buffer that is not there and a text for a number"),
			goodDuck->Replace("Duck0.bin", "Duck9.bin"),
			test::material_stage::MaterialDocument("roughness: rough\n"),
			{ "/Project/Models/Duck/Duck.gltf", "/Project/Paint.frt" },
			{
				"/Project/Models/Duck/Duck.gltf#mesh:#flat", "/Project/Models/Duck/Duck_mat0.frt",
				"/Project/Models/Duck/Duck_mat1.frt"
			}
		},
	};
	for (const SCase& c : cases)
	{
		SCOPED_TRACE(c.Name.CStr());
		CMaterialStage stage("Нотатка 迁移 зламана модель");
		ASSERT_TRUE(WriteProject(stage, false));
		const std::filesystem::path duckFile = stage.Content("Models/Duck/Duck.gltf");
		const std::filesystem::path paintFile = stage.Content("Paint.frt");
		ASSERT_NE(c.Duck, *goodDuck);
		ASSERT_TRUE(platform::WriteFileText(duckFile, c.Duck) && platform::WriteFileText(paintFile, c.Paint));
		ASSERT_TRUE(stage.Start({ .bWatcher = true }).IsEmpty());
		const assets::SStreamingStats before = stage.Manager().GetStats();
		const auto frame = [&stage]
		{
			stage.Watcher->Pump();   // as the engine's loop does each frame
			stage.Frame();
		};
		{
			CWorldScene world;
			ASSERT_TRUE(world.Initialize());
			const SGameContext context {
				world, stage.Assets(), stage.WorldAssets, stage.Stage->GetModuleAssets(), stage.Config
			};
			CNoteGame game;
			test::CLogCapture capture;
			ASSERT_TRUE(InPhase(stage, "BuildWorld", [&] { game.BuildWorld(context); }));
			const std::unique_ptr<CWorldScene> played = world.Clone();   // what the editor plays

			// Until then the model draws nothing (extraction asks for a Ready one), and the cube wears the material's placeholder.
			const auto model = [] (
				const CWorldScene& World,
				uint32 Entity) -> const assets::TAssetPtr<graphics::SRenderModel>&
			{
				return World.GetEntities()[Entity]->RenderModel->Model;
			};
			EXPECT_TRUE(game.Model.HasFailed());
			EXPECT_TRUE(game.Material.HasFailed());
			for (const CWorldScene* const scene : { &world, played.get() })
			{
				ASSERT_EQ(scene->GetEntities().Count(), 2u);
				EXPECT_FALSE(model(*scene, 0u).IsReady());
				ASSERT_TRUE(model(*scene, 1u).IsReady()) << "a model of a mesh made in code waits for no material";
				ASSERT_EQ(model(*scene, 1u)->Materials.size(), 1u);
				EXPECT_EQ(model(*scene, 1u)->Materials[0].Handle, game.Material.GetSlot());
			}
			ASSERT_TRUE(stage.WaitIdle());
			for (uint32 i = 0u; i < 5u; ++i)
			{
				frame();
			}
			// Each failure is one line, and one load that failed: the call that takes the handle adds neither.
			for (const FString& subject : c.Failed)
			{
				EXPECT_EQ(CountLines(capture, FString::Format("{}: its build failed", subject).View()), 1u)
					<< subject.CStr();
			}
			size_t failures = c.Failed.size();
			for (const FString& subject : c.FailedOrStopped)
			{
				const size_t lines = CountLines(capture, FString::Format("{}: its build failed", subject).View());
				EXPECT_LE(lines, 1u) << subject.CStr();
				failures += lines;
			}
			EXPECT_EQ(CountLines(capture, "LOAD00"), failures);
			EXPECT_EQ(stage.Manager().GetStats().FailedTotal, before.FailedTotal + failures);

			ASSERT_TRUE(platform::WriteFileText(duckFile, *goodDuck) && platform::WriteFileText(paintFile, goodPaint));
			EXPECT_TRUE(stage.FramesUntil([&]
			{
				stage.Watcher->Pump();
				return stage.Assets().TryGet<graphics::SRenderModel>(Duck).IsReady()
					&& stage.Assets().TryGet<graphics::SMaterial>(Paint).IsReady();
			})) << "the manager has loaded both again";
			for (const CWorldScene* const scene : { &world, played.get() })
			{
				ASSERT_TRUE(model(*scene, 0u).IsReady()) << "the entity's model came with the repaired file";
				EXPECT_EQ(model(*scene, 0u)->Materials.size(), 2u) << "the Duck's";
				EXPECT_TRUE(model(*scene, 0u)->Mesh.Resolve().IsReady());
				const assets::TAssetPtr<graphics::SMaterial> paint = model(*scene, 1u)->Materials[0].Resolve();
				ASSERT_TRUE(paint.IsReady());
				EXPECT_FLOAT_EQ(paint->Roughness, 0.25f) << "the cube wears the repaired file's value";
			}
			EXPECT_EQ(CountLines(capture, "LOAD00"), failures) << "the repair fails nothing";
		}
		EXPECT_EQ(stage.Manager().GetStats().SyncLoadsInGameplay, before.SyncLoadsInGameplay)
			<< "BuildWorld is a loading phase";
		stage.Stop();
	}
}

TEST(MigrationNoteV11Test, AModelAndAMaterialTheProjectLacksAreOneLoad001EachAndEmptyHandles)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage stage("Нотатка 迁移 без моделі");
	ASSERT_TRUE(stage.Start().IsEmpty());
	const assets::SStreamingStats before = stage.Manager().GetStats();
	{
		CWorldScene world;
		ASSERT_TRUE(world.Initialize());
		const SGameContext context {
			world, stage.Assets(), stage.WorldAssets, stage.Stage->GetModuleAssets(), stage.Config
		};
		CNoteGame game;
		test::CLogCapture capture;
		ASSERT_TRUE(InPhase(stage, "BuildWorld", [&] { game.BuildWorld(context); }));
		stage.Frame();
		EXPECT_FALSE(game.Model.IsValid()) << "an id that is unknown has no type, so LoadNow gave an empty handle";
		EXPECT_FALSE(game.Material.IsValid());
		ASSERT_EQ(world.GetEntities().Count(), 2u);
		EXPECT_FALSE(world.GetEntities()[0u]->RenderModel->Model.IsValid());
		const assets::TAssetPtr<graphics::SRenderModel>& cube = world.GetEntities()[1u]->RenderModel->Model;
		ASSERT_TRUE(cube.IsReady());
		ASSERT_EQ(cube->Materials.size(), 1u);
		const assets::TAssetPtr<graphics::SMaterial> material = cube->Materials[0].Resolve();
		ASSERT_TRUE(material.IsReady());
		EXPECT_FLOAT_EQ(material->Roughness, graphics::SMaterial {}.Roughness) << "FromMesh's default material";
		EXPECT_EQ(CountLines(capture, "LOAD001"), 2u) << "one for each";
		EXPECT_EQ(CountLines(capture, "LOAD00"), 2u) << "and no other";
	}
	const assets::SStreamingStats after = stage.Manager().GetStats();
	EXPECT_EQ(after.FailedTotal, before.FailedTotal + 2u);
	EXPECT_EQ(after.SyncLoadsInGameplay, before.SyncLoadsInGameplay);
	stage.Stop();
}
#endif
