#pragma once

#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Input/InputActionData.h"
#include "Input/InputTypes.h"


/**
 * The text of an input binding: one control of a device and how it counts, as an input map writes it (a line of
 * SInputActionEntry::Bindings, and a `bind:` line of a version 1 `.frtinputmap`):
 *
 *     <device> <control> [option=value ...]
 *
 *     Key W scale=-1
 *     MouseButton Right
 *     Key S mods=Ctrl|Shift
 *     GamepadAxis LeftX deadzone=0.2 gamepad=1
 *
 * Device: Key, MouseButton, GamepadButton or GamepadAxis (EInputBindingType). Control: a KeyCode, EMouseButton,
 * EGamepadButton or EGamepadAxis name; a digit is its row key (`Key 1` is Digit1). Options: `scale`, what the control
 * counts when it is held, or what an axis is multiplied by (1); `deadzone`, below which an axis counts nothing, before the
 * scale (0); `gamepad`, its index (0); `mods` or `modifiers`, the modifier keys that must be held too. Names ignore A-Z
 * case, `_` and `-`. One grammar for every reader: the evaluator, the import, the migration of the old files.
 */
namespace frt::input
{
enum class EInputBindingType : uint8
{
	Key = 0u,
	MouseButton,
	GamepadButton,
	GamepadAxis
};


struct SInputBinding
{
	EInputBindingType Type = EInputBindingType::Key;
	KeyCode Key = KeyCode::Unknown;
	EMouseButton MouseButton = EMouseButton::Left;
	EGamepadButton GamepadButton = EGamepadButton::A;
	EGamepadAxis GamepadAxis = EGamepadAxis::LeftX;
	uint8 GamepadIndex = 0u;
	SFlags<EInputModifier> Modifiers = EInputModifier::None;
	float Scale = 1.0f;
	float Deadzone = 0.0f;
};


// What a parse has to say about a binding's text.
struct SInputBindingIssues
{
	FString Error;                  // why the text is no binding; empty when it is one
	std::vector<FString> Ignored;   // each option that counts for nothing, as a sentence without its full stop
};


/**
 * Text as a binding. False, leaving Out alone, when it names no device or no control of it. An option that says nothing (an
 * unknown name or modifier, a value that does not parse, a scale or dead zone that is not finite, no `=`) is skipped and the
 * binding taken without it: Issues, when given, names each one.
 */
[[nodiscard]] FRT_CORE_API bool ParseInputBinding (
	FStringView Text,
	SInputBinding& Out,
	SInputBindingIssues* Issues = nullptr);

// Binding as ParseInputBinding reads it back bit for bit: options that hold their default are left out.
[[nodiscard]] FRT_CORE_API FString FormatInputBinding (const SInputBinding& Binding);

// An action kind's name (case, `_`, `-` and spaces ignored). False, leaving Out alone, for anything else.
[[nodiscard]] FRT_CORE_API bool ParseInputActionKind (FStringView Text, EInputActionKind& Out);
}
