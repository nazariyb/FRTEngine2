// Who gets a key (Input/KeyScopes.h, decided once for the whole editor), and the editor's bindings over it (EditorInput.h). Invariants:
// - of two commands with one chord the one of the focused panel runs, and without such a one the one that applies everywhere;
// - an open popup or dialog, and a drag, leave no key to any command; a value under the mouse is one, marking a text is none;
// - a text field keeps every key but Ctrl+S, Ctrl+Shift+S and the function keys;
// - one chord twice is a problem within one scope, and none in two;
// - the shipped bindings have no such problem, and a file that a user wrote before the scopes were there works unchanged.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include "Input/InputSystem.h"
#include "Input/KeyScopes.h"
#include "Input/PlatformInput.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
#include <filesystem>
#include <system_error>

#include "Assets/Discovery/DiscoveryTestUtils.h"
#include "EditorInput.h"
#include "EnginePaths.h"
#include "Platform/FileSystem.h"
#include "Platform/Process.h"
#include "UI/ImGuiTestUtils.h"
#endif


#if FRT_WITH_DEV_TOOLS
using namespace frt;
using namespace frt::input;


namespace
{
constexpr WindowId kWindow = 43u;
constexpr uint32 kRename = 1u;
constexpr uint32 kToggleMode = 2u;
constexpr uint32 kDelete = 3u;
constexpr uint32 kSave = 4u;
constexpr uint32 kUndo = 5u;

SInputChord MakeChord (FStringView Text)
{
	SInputChord chord;
	EXPECT_TRUE(ParseInputChord(Text, chord)) << Text;
	return chord;
}


// The keyboard in the frame in which Chord was pressed.
class PressedKeys_T
{
public:
	explicit PressedKeys_T (FStringView Text)
	{
		const SInputChord chord = MakeChord(Text);
		Input.SetDefaultWindow(kWindow);
		if (chord.Modifiers.HasFlag(EInputModifier::Ctrl))
		{
			Send(KeyCode::LeftCtrl);
		}
		if (chord.Modifiers.HasFlag(EInputModifier::Shift))
		{
			Send(KeyCode::LeftShift);
		}
		Send(chord.Key);
		Input.Update(0.016f);
	}

	CInputSystem Input;

private:
	static void Send (KeyCode Key)
	{
		SKeyboardEventData data;
		data.Header.Window = kWindow;
		data.Key = Key;
		data.Action = EInputAction::Pressed;
		CPlatformInputQueue::Enqueue(data);
	}
};


using Commands_T = std::vector<uint32>;

const std::vector<ScopedChord_D>& GetBindings ()
{
	static const std::vector<ScopedChord_D> kBindings = {
		{ MakeChord("F2"), kRename, CommandScopeFlags_E::Browser | CommandScopeFlags_E::Tables },
		{ MakeChord("F2"), kToggleMode, CommandScopeFlags_E::Viewport },
		{ MakeChord("Delete"), kDelete, CommandScopeFlags_E::Browser },
		{ MakeChord("Ctrl+S"), kSave, CommandScopeFlags_E::Everywhere },
		{ MakeChord("Ctrl+Z"), kUndo, CommandScopeFlags_E::Everywhere },
	};
	return kBindings;
}

Commands_T Press (FStringView Chord, const KeyFocus_D& Focus)
{
	const PressedKeys_T keys(Chord);
	return FindPressedCommands(keys.Input, GetBindings(), Focus);
}
}


TEST(KeyScopesTest, OfTwoCommandsWithOneChordTheOneOfTheFocusedPanelRuns)
{
	EXPECT_EQ(Press("F2", { CommandScopeFlags_E::Browser }), Commands_T { kRename });
	EXPECT_EQ(Press("F2", { CommandScopeFlags_E::Tables }), Commands_T { kRename });
	EXPECT_EQ(Press("F2", { CommandScopeFlags_E::Viewport }), Commands_T { kToggleMode });
	EXPECT_EQ(Press("F2", { CommandScopeFlags_E::Inspector }), Commands_T {});
	EXPECT_EQ(Press("F2", {}), Commands_T {}) << "a panel without keys of its own";
	EXPECT_EQ(Press("Ctrl+Z", { CommandScopeFlags_E::Browser }), Commands_T { kUndo });
	EXPECT_EQ(Press("Ctrl+Z", {}), Commands_T { kUndo });
	EXPECT_EQ(Press("Ctrl+F2", { CommandScopeFlags_E::Browser }), Commands_T {}) << "exactly the chord's modifiers";
}

TEST(KeyScopesTest, TheFocusedPanelsCommandHidesTheOneThatAppliesEverywhere)
{
	const std::vector<ScopedChord_D> bindings = {
		{ MakeChord("Ctrl+Z"), kUndo, CommandScopeFlags_E::Everywhere },
		{ MakeChord("Ctrl+Z"), kRename, CommandScopeFlags_E::Tables },
	};
	const PressedKeys_T keys("Ctrl+Z");
	EXPECT_EQ(FindPressedCommands(keys.Input, bindings, { CommandScopeFlags_E::Tables }), Commands_T { kRename });
	EXPECT_EQ(FindPressedCommands(keys.Input, bindings, { CommandScopeFlags_E::Browser }), Commands_T { kUndo });
}

TEST(KeyScopesTest, AnOpenDialogLeavesNoKeyToAnyCommand)
{
	EXPECT_EQ(Press("Delete", { CommandScopeFlags_E::Browser }), Commands_T { kDelete });
	EXPECT_EQ(Press("Delete", { CommandScopeFlags_E::Browser, true }), Commands_T {});
	EXPECT_EQ(Press("Ctrl+S", { CommandScopeFlags_E::Browser, true }), Commands_T {});
}

TEST(KeyScopesTest, ATextFieldPassesTheSavesAndTheFunctionKeysAndNothingElse)
{
	const KeyFocus_D typing { CommandScopeFlags_E::Browser, false, true };
	EXPECT_EQ(Press("Ctrl+S", typing), Commands_T { kSave });
	EXPECT_EQ(Press("Ctrl+Z", typing), Commands_T {}) << "it undoes what was typed";
	EXPECT_EQ(Press("Delete", typing), Commands_T {});
	EXPECT_EQ(Press("F2", typing), Commands_T { kRename });
	EXPECT_TRUE(DoesTextFieldPass(MakeChord("Ctrl+Shift+S")));
	EXPECT_TRUE(DoesTextFieldPass(MakeChord("F12")));
	EXPECT_TRUE(DoesTextFieldPass(MakeChord("Shift+F5")));
	EXPECT_FALSE(DoesTextFieldPass(MakeChord("S")));
	EXPECT_FALSE(DoesTextFieldPass(MakeChord("Ctrl+Alt+S")));
	EXPECT_FALSE(DoesTextFieldPass(MakeChord("Escape")));
}

TEST(KeyScopesTest, OneChordTwiceIsAConflictWithinOneScopeOnly)
{
	using Conflicts_T = std::vector<std::pair<uint32, uint32>>;
	EXPECT_EQ(FindChordConflicts(GetBindings()), Conflicts_T {});
	const std::vector<ScopedChord_D> bindings = {
		{ MakeChord("F2"), kRename, CommandScopeFlags_E::Browser | CommandScopeFlags_E::Tables },
		{ MakeChord("F2"), kToggleMode, CommandScopeFlags_E::Everywhere },
		{ MakeChord("F2"), kDelete, CommandScopeFlags_E::Tables | CommandScopeFlags_E::Lists },
		{ MakeChord("F2"), kRename, CommandScopeFlags_E::Browser },
	};
	EXPECT_EQ(FindChordConflicts(bindings), (Conflicts_T { { 0u, 2u } })) << "the same command twice is none";
}

#if !defined(FRT_HEADLESS)
using editor::CEditorInput;
using editor::EEditorCommand;


namespace
{
// The shipped bindings with a user's file over them.
class EditorKeys_T : public testing::Test
{
protected:
	virtual void SetUp () override
	{
		Root = std::filesystem::temp_directory_path()
			/ FString::Format("FRT Клавіші {}", platform::GetCurrentProcessId()).ToPath();
		test::discovery::RemoveTree(Root);
		std::error_code ec;
		std::filesystem::create_directories(Root, ec);
	}

	virtual void TearDown () override { test::discovery::RemoveTree(Root); }

	void Load (FStringView UserText)
	{
		const std::filesystem::path user = Root / "EditorInput.ini";
		if (!UserText.IsEmpty())
		{
			ASSERT_TRUE(platform::WriteFileText(user, UserText));
		}
		Keys.Load(paths::GetEngineDir() / "Editor" / "Config" / "EditorInput.ini", user, nullptr);
	}

	[[nodiscard]] std::vector<EEditorCommand> Press (FStringView Chord, CommandScopeFlags_E Scope) const
	{
		const PressedKeys_T keys(Chord);
		return Keys.FindPressedCommands(keys.Input, { Scope });
	}

	std::filesystem::path Root;
	CEditorInput Keys;
};


using EditorCommands_T = std::vector<EEditorCommand>;
}


TEST_F(EditorKeys_T, TheShippedFileBindsEveryCommandWithoutAProblem)
{
	Load({});
	ASSERT_TRUE(Keys.HasDefaults());
	EXPECT_EQ(Keys.GetProblems(), std::vector<FString> {});
	using enum CommandScopeFlags_E;
	EXPECT_EQ(Press("F2", Viewport), EditorCommands_T { EEditorCommand::ToggleRenderMode });
	EXPECT_EQ(Press("F2", Browser), EditorCommands_T { EEditorCommand::Rename });
	EXPECT_EQ(Press("F2", Tables), EditorCommands_T { EEditorCommand::Rename });
	EXPECT_EQ(Press("F2", Lists), EditorCommands_T {}) << "what a list of problems shows is not renamed there";
	EXPECT_EQ(Press("Shift+Space", Viewport), EditorCommands_T { EEditorCommand::ToggleMaximize });
	EXPECT_EQ(Press("Shift+Space", Browser), EditorCommands_T {});
	EXPECT_EQ(Press("Insert", Tables), EditorCommands_T { EEditorCommand::AddRow });
	for (const CommandScopeFlags_E scope : { None, Viewport, Browser, Tables, Inspector, Lists })
	{
		SCOPED_TRACE(static_cast<uint32>(scope));
		EXPECT_EQ(Press("Ctrl+P", scope), EditorCommands_T { EEditorCommand::TogglePlay });
		EXPECT_EQ(Press("Ctrl+Z", scope), EditorCommands_T { EEditorCommand::Undo });
		EXPECT_EQ(Press("Ctrl+Y", scope), EditorCommands_T { EEditorCommand::Redo });
		EXPECT_EQ(Press("Ctrl+Shift+Z", scope), EditorCommands_T { EEditorCommand::Redo });
		EXPECT_EQ(Press("Ctrl+S", scope), EditorCommands_T { EEditorCommand::Save });
		EXPECT_EQ(Press("Ctrl+Shift+S", scope), EditorCommands_T { EEditorCommand::SaveAll });
		EXPECT_EQ(Press("Ctrl+T", scope), EditorCommands_T { EEditorCommand::OpenAsset });
		EXPECT_EQ(Press("F11", scope), EditorCommands_T { EEditorCommand::ToggleFullscreen });
		EXPECT_EQ(Press("Escape", scope), EditorCommands_T { EEditorCommand::ExitFullscreen });
	}
}

TEST(EditorInputTest, AValueThatIsDraggedIsHeldAndATextThatIsMarkedIsNot)
{
	test::ImGuiFrames_T frames;
	int value = 5;
	char text[32] = "Меч";
	ImVec2 valueAt;
	ImVec2 textAt;
	const auto draw = [&]
	{
		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
		ImGui::SetNextWindowSize(ImVec2(400.0f, 300.0f));
		ImGui::Begin("Поля");
		const auto drawn = []
		{
			const ImVec2 min = ImGui::GetItemRectMin();
			return ImVec2(min.x + 20.0f, min.y + 5.0f);
		};
		ImGui::DragInt("##value", &value);
		valueAt = drawn();
		ImGui::InputText("##text", text, sizeof(text));
		textAt = drawn();
		ImGui::End();
	};
	const auto drag = [&] (const ImVec2& From)
	{
		ImGuiIO& io = ImGui::GetIO();
		io.AddMousePosEvent(From.x, From.y);
		frames.Run(draw, 2u);
		io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
		frames.Run(draw, 2u);
		io.AddMousePosEvent(From.x + 30.0f, From.y);
		frames.Run(draw, 2u);
	};
	const auto release = [&]
	{
		ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, false);
		frames.Run(draw, 2u);
	};
	frames.Run(draw, 2u);
	EXPECT_FALSE(editor::IsItemHeld());
	drag(valueAt);
	EXPECT_NE(value, 5);
	EXPECT_TRUE(editor::IsItemHeld());
	release();
	EXPECT_FALSE(editor::IsItemHeld());

	drag(textAt);
	EXPECT_TRUE(ImGui::GetIO().WantTextInput);
	EXPECT_FALSE(editor::IsItemHeld()) << "Ctrl+S saves from a text field, whatever the mouse does in it";
	release();

	// The mouse is down over nothing that takes it.
	drag(ImVec2(900.0f, 700.0f));
	EXPECT_FALSE(editor::IsItemHeld());
	release();
}

TEST_F(EditorKeys_T, AUsersFileFromBeforeTheScopesWorksUnchanged)
{
	// What such a file could name: all of the commands there were, in the one section there is.
	Load(
		"[Commands]\nPlay=F5\nStop=Shift+F5\nTogglePlay=\nTogglePause=Ctrl+Shift+P\nStep=F10\nToggleMaximize=F3\n"
		"ToggleFullscreen=F11\nExitFullscreen=Escape\nToggleRenderMode=F4\nResetLayout=Ctrl+R\nExit=Ctrl+Q\n");
	EXPECT_EQ(Keys.GetProblems(), std::vector<FString> {});
	using enum CommandScopeFlags_E;
	EXPECT_EQ(Press("F5", Browser), EditorCommands_T { EEditorCommand::Play });
	EXPECT_EQ(Press("Ctrl+P", Viewport), EditorCommands_T {}) << "unbound by the user";
	EXPECT_EQ(Press("F3", Viewport), EditorCommands_T { EEditorCommand::ToggleMaximize });
	EXPECT_EQ(Press("F4", Viewport), EditorCommands_T { EEditorCommand::ToggleRenderMode });
	EXPECT_EQ(Press("F2", Viewport), EditorCommands_T {});
	EXPECT_EQ(Press("Ctrl+Q", Inspector), EditorCommands_T { EEditorCommand::Exit });
	EXPECT_EQ(Press("Ctrl+S", Inspector), EditorCommands_T { EEditorCommand::Save })
		<< "what it does not name is shipped";
}

TEST_F(EditorKeys_T, AUsersChordThatIsTakenIsReportedWhereItIsTaken)
{
	// F2 renames in the browser and switches the viewports: only the second one is taken for a viewport's command.
	Load("[Commands]\nToggleMaximize=F2\nStep=Ctrl+D\n");
	ASSERT_EQ(Keys.GetProblems().size(), 1u);
	EXPECT_EQ(Keys.GetProblems().front(), "F2 is bound to both ToggleMaximize and ToggleRenderMode");
	EXPECT_EQ(Press("Ctrl+D", CommandScopeFlags_E::Viewport), EditorCommands_T { EEditorCommand::Step });
	EXPECT_EQ(Press("Ctrl+D", CommandScopeFlags_E::Browser), EditorCommands_T { EEditorCommand::Duplicate });
}
#endif
#endif
