#pragma once

#include <array>
#include <chrono>
#include <filesystem>
#include <vector>

#include "CoreTypes.h"
#include "Enum.h"
#include "Config/IniFile.h"
#include "Containers/String.h"
#include "Functional/MulticastDelegate.h"
#include "Input/InputChord.h"
#include "Input/KeyScopes.h"

#include "EditorCommands.h"


namespace frt::assets
{
class CFileWatcherService;
}


namespace frt::input
{
class CInputSystem;
}


namespace frt::editor
{
// Keys that move a viewport camera while held (Unreal's FViewportNavigationCommands).
enum class EViewportKey : uint8
{
	Forward,
	Backward,
	Left,
	Right,
	WorldUp,   // along the world's up axis
	WorldDown,
	LocalUp,   // along the camera's up axis
	LocalDown,
	FovZoomOut,   // widen the field of view while held; it springs back after
	FovZoomIn,
	Count
};

// When a viewport key moves the camera (Unreal's FlightCameraControlType WASD_RMBOnly, and its
// arrow / numpad keys that need no mouse button).
enum class EViewportKeySet : uint8
{
	Flight,     // while a mouse button navigates the viewport
	Keyboard,   // whenever the viewport has keyboard focus
	Count
};


// How the Scene camera responds - the part of Unreal's ULevelEditorViewportSettings that applies.
struct SViewportCameraSettings
{
	float Speed = 1.0f;                 // camera speed at start-up (Unreal's default 1)
	float MouseSensitivity = 0.2f;      // degrees per mouse count: look, LMB turn, orbit
	float WheelDollyDistance = 0.96f;   // metres per wheel notch, whatever the speed
	bool bInvertMouseLookY = false;
	bool bInvertOrbitY = false;
	bool bInvertMiddleMousePan = false;
	bool bInvertRightMouseDollyY = false;
};


/**
 * The editor's input: which key chords run which command, which keys move the viewport camera,
 * and how the camera responds. Plain bindings, read from two files with the same layout:
 *   - Editor/Config/EditorInput.ini       the shipped defaults (tracked), every binding listed;
 *   - <engine>/Local/Editor/EditorInput.ini  the user's overrides (untracked; the engine
 *                                         checkout's Local/, never a project's), key by key - a
 *                                         key present there wins, an empty value unbinds.
 * Both are re-read when either changes on disk - the engine's file watcher reports it (one
 * subscription per file, on its directory, which need not exist yet) - so a binding can be tried
 * while the editor runs. Problems - unknown names, chords that do not parse - are logged and
 * listed, and never stop the editor: a bad entry is simply skipped.
 *
 * The files say which keys a command has, the code where it applies (GetCommandScopes): one chord may
 * run a command of the browser and another one of the viewports, and only two within one scope are a
 * problem.
 *
 * Mouse navigation is fixed, as in Unreal; only its settings are configurable.
 */
class CEditorInput
{
public:
	CEditorInput () = default;
	// Ends the watcher subscriptions.
	~CEditorInput ();
	// Pinned: its watcher subscriptions call back into it.
	CEditorInput (const CEditorInput&) = delete;
	CEditorInput& operator= (const CEditorInput&) = delete;

	// Reads both files, and subscribes to Watcher (the engine's, which must outlive this object; null
	// re-reads nothing) for changes of either.
	void Load (
		const std::filesystem::path& DefaultsPath,
		const std::filesystem::path& UserPath,
		assets::CFileWatcherService* Watcher);
	// Re-reads both files if the watcher reported either changed since the last read (or a read
	// could not open one: then again every 250 ms until it can). True when it read them.
	bool ReloadIfChanged ();

	// ---- commands ----
	// Those whose chords were pressed this frame, with exactly their modifiers, and reach them (input::FindPressedCommands).
	[[nodiscard]] std::vector<EEditorCommand> FindPressedCommands (
		const input::CInputSystem& Input,
		const input::KeyFocus_D& Focus) const;
	const std::vector<input::SInputChord>& GetChords (EEditorCommand Command) const;
	// The first chord, as menus show it ("Ctrl+P"); empty when the command is unbound.
	const FString& GetShortcutText (EEditorCommand Command) const;

	// ---- viewport camera ----
	// A key bound to Key in Set is held. Modifiers are not part of navigation keys.
	bool IsKeyDown (EViewportKeySet Set, EViewportKey Key, const input::CInputSystem& Input) const;
	const SViewportCameraSettings& GetCameraSettings () const { return Camera; }

	// ---- state ----
	bool HasDefaults () const { return bHasDefaults; }
	// What was wrong with the files at the last read; empty when all is well.
	const std::vector<FString>& GetProblems () const { return Problems; }
	// Bumped by every read, initial or reload.
	uint32 GetGeneration () const { return Generation; }
	const std::filesystem::path& GetUserPath () const { return User.Path; }

private:
	struct SLayer
	{
		std::filesystem::path Path;
		config::CIniFile File;
		bool bExists = false;
		// The file exists but could not be read (its writer holds it, say): tried again.
		bool bUnreadable = false;
	};


	void Read ();
	void Validate ();
	const FString* Find (FStringView Section, FStringView Key) const;
	std::vector<input::SInputChord> ReadChords (FStringView Section, FStringView Key, bool bKeysOnly);
	void Report (FString Problem);

	void Unwatch ();

	SLayer Defaults;
	SLayer User;
	assets::CFileWatcherService* FileWatcher = nullptr;
	SDelegateHandle WatchHandles[2];
	// The watcher reported a change of either file since the last read.
	bool bChanged = false;
	std::chrono::steady_clock::time_point LastRead = {};

	std::array<std::vector<input::SInputChord>, static_cast<size_t>(EEditorCommand::Count)> CommandChords;
	std::array<FString, static_cast<size_t>(EEditorCommand::Count)> ShortcutTexts;
	std::vector<input::ScopedChord_D> Bindings;   // all of CommandChords, with the commands' scopes
	std::array<
		std::array<std::vector<input::KeyCode>, static_cast<size_t>(EViewportKey::Count)>,
		static_cast<size_t>(EViewportKeySet::Count)> ViewportKeys;
	SViewportCameraSettings Camera;

	bool bHasDefaults = false;
	std::vector<FString> Problems;
	uint32 Generation = 0u;
};


// Whether the mouse holds something of ImGui: a value that is dragged, a slider, a panel's edge. No key is a command then,
// least of all an Undo of the value that is being dragged. Not a text field, which has a rule of its own for keys.
[[nodiscard]] bool IsItemHeld ();
}


FRT_DECLARE_ENUM_REFLECTION(
	frt::editor::EViewportKey,
	FRT_ENUM_ENTRY(frt::editor::EViewportKey, Forward),
	FRT_ENUM_ENTRY(frt::editor::EViewportKey, Backward),
	FRT_ENUM_ENTRY(frt::editor::EViewportKey, Left),
	FRT_ENUM_ENTRY(frt::editor::EViewportKey, Right),
	FRT_ENUM_ENTRY(frt::editor::EViewportKey, WorldUp),
	FRT_ENUM_ENTRY(frt::editor::EViewportKey, WorldDown),
	FRT_ENUM_ENTRY(frt::editor::EViewportKey, LocalUp),
	FRT_ENUM_ENTRY(frt::editor::EViewportKey, LocalDown),
	FRT_ENUM_ENTRY(frt::editor::EViewportKey, FovZoomOut),
	FRT_ENUM_ENTRY(frt::editor::EViewportKey, FovZoomIn));
