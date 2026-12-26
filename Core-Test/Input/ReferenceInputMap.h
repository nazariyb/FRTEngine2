#pragma once

// What a version 1 input map meant, kept for tests: the text form read as the runtime read a `.frtinputmap`, and evaluated as
// it evaluated one each frame, written out once and never edited. CInputMapEvaluator (Input/InputMapEvaluator.h) must give
// the same states for the same bindings, bit for bit, or a migrated project plays differently.

#include <cmath>
#include <vector>

#include "Assets/TextAssetIO.h"
#include "Containers/String.h"
#include "Input/InputActionData.h"
#include "Input/InputBindingText.h"
#include "Input/InputSystem.h"
#include "Input/InputTypes.h"
#include "Math/MathUtility.h"


namespace frt::test
{
class CReferenceInputMap
{
public:
	struct SAction
	{
		FString Name;
		input::EInputActionKind Kind = input::EInputActionKind::Button;
		std::vector<input::SInputBinding> Bindings;
		input::SInputActionState State;
	};


	// `action:` opens an action; the `type:` and `bind:` lines after it are its own; what does not parse is skipped.
	explicit CReferenceInputMap (FStringView Text)
	{
		for (const FStringView line : Text.Lines())
		{
			FStringView key;
			FStringView value;
			if (!assets::text::TryParseKeyValue(line, &key, &value))
			{
				continue;
			}
			if (key == "action")
			{
				Actions.emplace_back().Name = value;
			}
			else if (!Actions.empty() && key == "type")
			{
				(void)input::ParseInputActionKind(value, Actions.back().Kind);
			}
			else if (!Actions.empty() && key == "bind")
			{
				if (input::SInputBinding binding; input::ParseInputBinding(value, binding))
				{
					Actions.back().Bindings.push_back(binding);
				}
			}
		}
	}

	[[nodiscard]] size_t GetActionCount () const { return Actions.size(); }

	[[nodiscard]] const input::SInputActionState* FindActionState (FStringView Name) const
	{
		for (const SAction& action : Actions)
		{
			if (action.Name == Name)
			{
				return &action.State;
			}
		}
		return nullptr;
	}

	void Evaluate (const input::CInputSystem& Input)
	{
		for (SAction& action : Actions)
		{
			const bool wasDown = action.State.bDown;
			float value = 0.0f;
			bool down = false;
			if (action.Kind == input::EInputActionKind::Button)
			{
				// Down while any binding counts, whatever the others count.
				for (const input::SInputBinding& binding : action.Bindings)
				{
					if (GetValue(binding, Input) != 0.0f)
					{
						down = true;
						break;
					}
				}
				value = down ? 1.0f : 0.0f;
			}
			else
			{
				// The sum in the bindings' order, clamped once at the end.
				for (const input::SInputBinding& binding : action.Bindings)
				{
					value += GetValue(binding, Input);
				}
				value = math::Clamp(value, -1.0f, 1.0f);
				down = std::abs(value) > 0.0f;
			}
			action.State.bDown = down;
			action.State.bPressed = !wasDown && down;
			action.State.bReleased = wasDown && !down;
			action.State.Value = value;
		}
	}

private:
	[[nodiscard]] static bool AreModifiersHeld (
		SFlags<input::EInputModifier> Required,
		const input::CInputSystem& Input)
	{
		using input::EInputModifier;
		using input::KeyCode;
		const auto held = [&] (EInputModifier Modifier, KeyCode Left, KeyCode Right)
		{
			return !Required.HasFlag(Modifier) || Input.IsKeyDown(Left) || Input.IsKeyDown(Right);
		};
		return held(EInputModifier::Shift, KeyCode::LeftShift, KeyCode::RightShift)
			&& held(EInputModifier::Ctrl, KeyCode::LeftCtrl, KeyCode::RightCtrl)
			&& held(EInputModifier::Alt, KeyCode::LeftAlt, KeyCode::RightAlt)
			&& held(EInputModifier::Super, KeyCode::LeftMeta, KeyCode::RightMeta)
			&& held(EInputModifier::CapsLock, KeyCode::CapsLock, KeyCode::CapsLock)
			&& held(EInputModifier::NumLock, KeyCode::NumLock, KeyCode::NumLock);
	}

	[[nodiscard]] static float GetValue (const input::SInputBinding& Binding, const input::CInputSystem& Input)
	{
		if (!AreModifiersHeld(Binding.Modifiers, Input))
		{
			return 0.0f;
		}
		switch (Binding.Type)
		{
			case input::EInputBindingType::Key: return Input.IsKeyDown(Binding.Key) ? Binding.Scale : 0.0f;
			case input::EInputBindingType::MouseButton:
				return Input.IsMouseButtonDown(Binding.MouseButton) ? Binding.Scale : 0.0f;
			case input::EInputBindingType::GamepadButton:
				return Input.IsGamepadButtonDown(Binding.GamepadIndex, Binding.GamepadButton) ? Binding.Scale : 0.0f;
			case input::EInputBindingType::GamepadAxis:
			{
				if (!Input.IsGamepadConnected(Binding.GamepadIndex))
				{
					return 0.0f;
				}
				float value = Input.GetGamepadAxis(Binding.GamepadIndex, Binding.GamepadAxis);
				if (std::abs(value) < Binding.Deadzone)   // before the scale
				{
					value = 0.0f;
				}
				return value * Binding.Scale;
			}
			default: return 0.0f;
		}
	}

	std::vector<SAction> Actions;   // in the text's order
};
}
