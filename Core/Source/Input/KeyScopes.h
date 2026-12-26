#pragma once

#include <span>
#include <utility>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Enum.h"
#include "Input/InputChord.h"


#if FRT_WITH_DEV_TOOLS
namespace frt::input
{
class CInputSystem;


// Where in the editor a command applies: which panel must have the focus for its keys to reach it.
enum class CommandScopeFlags_E : uint8
{
	None = 0,
	Everywhere = 1 << 0,   // whatever has the focus, nothing included
	Viewport = 1 << 1,     // the Scene view and the Game view
	Browser = 1 << 2,      // the Content Browser
	Tables = 1 << 3,       // the table editor and the Data Browser
	Inspector = 1 << 4,
	Lists = 1 << 5,   // lists that lead to an asset and change none: the problems, the references
};
FRT_DECLARE_FLAG_ENUM(CommandScopeFlags_E)

[[nodiscard]] constexpr CommandScopeFlags_E operator| (CommandScopeFlags_E A, CommandScopeFlags_E B) noexcept
{
	return static_cast<CommandScopeFlags_E>(static_cast<uint8>(A) | static_cast<uint8>(B));
}


// One key binding: the chord, the command that it runs and where that command applies.
struct ScopedChord_D
{
	SInputChord Chord;
	uint32 Command = 0u;   // the caller's number for it
	SFlags<CommandScopeFlags_E> Scopes = CommandScopeFlags_E::Everywhere;
};


// Who has the keyboard in a frame.
struct KeyFocus_D
{
	CommandScopeFlags_E Scope = CommandScopeFlags_E::None;   // that of the panel with the focus; None: it has no keys of its own
	bool bTaken = false;                                     // a drag, an open popup, menu, picker or dialog has all keys
	bool bTextField = false;                                 // something is being typed
};


// Whether a text field in which something is being typed lets the chord through: Ctrl+S, Ctrl+Shift+S and the function keys,
// with whatever modifiers. All other keys are the field's: Ctrl+Z undoes what was typed.
[[nodiscard]] FRT_CORE_API bool DoesTextFieldPass (const SInputChord& Chord) noexcept;

/**
 * The commands whose keys were pressed this frame, in the order of their bindings, none twice. Of two commands with one chord
 * the one runs whose scope has the focus; without such a one, the one that applies everywhere.
 */
[[nodiscard]] FRT_CORE_API std::vector<uint32> FindPressedCommands (
	const CInputSystem& Input,
	std::span<const ScopedChord_D> Bindings,
	const KeyFocus_D& Focus);

// The pairs of bindings, by their places, that give one chord to two commands within one scope: both would run. One that
// applies everywhere and one that applies in a panel are no such pair.
[[nodiscard]] FRT_CORE_API std::vector<std::pair<uint32, uint32>> FindChordConflicts (
	std::span<const ScopedChord_D> Bindings);
}
#endif
