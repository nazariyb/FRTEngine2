#include "Input/InputActions.h"

#include <cmath>
#include <fstream>
#include <optional>

#include "Assets/TextAssetIO.h"
#include "Containers/String.h"
#include "Input/InputSystem.h"
#include "Math/MathUtility.h"
#include "Platform/Platform.h"


namespace frt::input
{
namespace
{
	static constexpr int32 InputActionsFileVersion = 1;
	static constexpr int32 InputActionDefinitionVersion = 1;

	FStringLiteral ActionKindToString (EInputActionKind Kind)
	{
		static constexpr FStringLiteral Fallback = "button";
		const FStringLiteral name = enum_::ToString(Kind);
		return name.IsEmpty() ? Fallback : name;
	}
}


bool CInputActionMap::LoadFromFile (const std::filesystem::path& Path)
{
	Clear();

	const std::optional<FString> text = platform::ReadFileText(Path);
	if (!text)
	{
		return false;
	}

	SInputAction* currentAction = nullptr;

	for (const FStringView line : text->Lines())
	{
		FStringView key;
		FStringView value;
		if (!assets::text::TryParseKeyValue(line, &key, &value))
		{
			continue;
		}

		if (key == "version")
		{
			continue;
		}

		if (key == "action")
		{
			SInputAction& action = Actions.Add();
			action.Name = value;
			action.Kind = EInputActionKind::Button;
			currentAction = &action;
			continue;
		}

		if (!currentAction)
		{
			continue;
		}

		if (key == "type")
		{
			EInputActionKind kind = currentAction->Kind;
			if (ParseInputActionKind(value, kind))
			{
				currentAction->Kind = kind;
			}
			continue;
		}

		if (key == "bind")
		{
			SInputBinding binding;
			if (ParseInputBinding(value, binding))
			{
				currentAction->Bindings.Add(binding);
			}
		}
	}

	States.SetSize(Actions.Count());
	RebuildIndex();
	return true;
}

bool CInputActionMap::SaveToFile (const std::filesystem::path& Path) const
{
	std::error_code ec;
	std::filesystem::create_directories(Path.parent_path(), ec);

	std::ofstream stream(Path);
	if (!stream.is_open())
	{
		return false;
	}

	return SaveToStream(stream);
}

bool CInputActionMap::SaveToStream (std::ostream& Stream) const
{
	Stream << "version: " << InputActionsFileVersion << "\n";
	Stream << "# FRT input actions\n\n";

	for (const SInputAction& action : Actions)
	{
		Stream << "action: " << action.Name << "\n";
		Stream << "type: " << ActionKindToString(action.Kind) << "\n";
		for (const SInputBinding& binding : action.Bindings)
		{
			Stream << "bind: " << FormatInputBinding(binding) << "\n";
		}
		Stream << "\n";
	}

	return Stream.good();
}

bool LoadInputActionDefinition (const std::filesystem::path& Path, SInputActionDefinition* OutAction)
{
	if (!OutAction)
	{
		return false;
	}

	const std::optional<FString> text = platform::ReadFileText(Path);
	if (!text)
	{
		return false;
	}

	SInputActionDefinition action;
	action.Name = FString::FromPath(Path.stem());

	for (const FStringView line : text->Lines())
	{
		FStringView key;
		FStringView value;
		if (!assets::text::TryParseKeyValue(line, &key, &value))
		{
			continue;
		}

		if (key == "version")
		{
			continue;
		}

		if (key == "action")
		{
			action.Name = value;
			continue;
		}

		if (key == "type")
		{
			EInputActionKind kind = action.Kind;
			if (ParseInputActionKind(value, kind))
			{
				action.Kind = kind;
			}
			continue;
		}
	}

	*OutAction = action;
	return true;
}

bool SaveInputActionDefinition (const std::filesystem::path& Path, const SInputActionDefinition& Action)
{
	std::error_code ec;
	if (Path.has_parent_path())
	{
		std::filesystem::create_directories(Path.parent_path(), ec);
	}

	std::ofstream stream(Path);
	if (!stream.is_open())
	{
		return false;
	}

	return SaveInputActionDefinitionToStream(stream, Action);
}

bool SaveInputActionDefinitionToStream (std::ostream& Stream, const SInputActionDefinition& Action)
{
	const FStringView name = Action.Name.IsEmpty() ? "Unnamed" : Action.Name.View();
	Stream << "version: " << InputActionDefinitionVersion << "\n";
	Stream << "# FRT input action\n\n";
	Stream << "action: " << name << "\n";
	Stream << "type: " << ActionKindToString(Action.Kind) << "\n";
	return Stream.good();
}

void CInputActionMap::Clear ()
{
	Actions.Clear();
	States.Clear();
	ActionIndex.clear();
}

void CInputActionMap::Evaluate (const CInputSystem& Input, WindowId Window)
{
	if (States.Count() != Actions.Count())
	{
		States.SetSize(Actions.Count());
	}

	for (uint32 index = 0; index < Actions.Count(); ++index)
	{
		const SInputAction& action = Actions[index];
		SInputActionState& state = States[index];

		const bool wasDown = state.bDown;
		const float previousValue = state.Value;
		float value = 0.0f;
		bool down = false;

		if (action.Kind == EInputActionKind::Button)
		{
			for (const SInputBinding& binding : action.Bindings)
			{
				const float bindingValue = EvaluateBindingValue(binding, Input, Window);
				if (bindingValue != 0.0f)
				{
					down = true;
					break;
				}
			}

			value = down ? 1.0f : 0.0f;
		}
		else if (action.Kind == EInputActionKind::Axis)
		{
			for (const SInputBinding& binding : action.Bindings)
			{
				value += EvaluateBindingValue(binding, Input, Window);
			}

			value = math::Clamp(value, -1.0f, 1.0f);
			down = std::abs(value) > 0.0f;
		}

		state.bDown = down;
		state.bPressed = (!wasDown && down);
		state.bReleased = (wasDown && !down);
		state.Value = value;

		if (state.bPressed)
		{
			OnActionEvent.Broadcast(SInputActionEventData{
				.Name = action.Name,
				.Kind = action.Kind,
				.Type = EInputActionEventType::Pressed,
				.Value = state.Value,
				.bDown = state.bDown
			});
		}

		if (state.bReleased)
		{
			OnActionEvent.Broadcast(SInputActionEventData{
				.Name = action.Name,
				.Kind = action.Kind,
				.Type = EInputActionEventType::Released,
				.Value = state.Value,
				.bDown = state.bDown
			});
		}

		if (state.bDown && wasDown)
		{
			OnActionEvent.Broadcast(SInputActionEventData{
				.Name = action.Name,
				.Kind = action.Kind,
				.Type = EInputActionEventType::Held,
				.Value = state.Value,
				.bDown = state.bDown
			});
		}

		if (action.Kind == EInputActionKind::Axis && previousValue != state.Value)
		{
			OnActionEvent.Broadcast(SInputActionEventData{
				.Name = action.Name,
				.Kind = action.Kind,
				.Type = EInputActionEventType::ValueChanged,
				.Value = state.Value,
				.bDown = state.bDown
			});
		}
	}
}

const SInputAction* CInputActionMap::FindAction (FStringView Name) const
{
	auto it = ActionIndex.find(Name);
	if (it == ActionIndex.end())
	{
		return nullptr;
	}

	return &Actions[it->second];
}

SInputAction* CInputActionMap::FindAction (FStringView Name)
{
	return const_cast<SInputAction*>(static_cast<const CInputActionMap&>(*this).FindAction(Name));
}

const SInputActionState* CInputActionMap::FindActionState (FStringView Name) const
{
	auto it = ActionIndex.find(Name);
	if (it == ActionIndex.end())
	{
		return nullptr;
	}

	return &States[it->second];
}

SInputActionState* CInputActionMap::FindActionState (FStringView Name)
{
	return const_cast<SInputActionState*>(static_cast<const CInputActionMap&>(*this).FindActionState(Name));
}

void CInputActionMap::ApplyActionKind (FStringView Name, EInputActionKind Kind)
{
	SInputAction* action = FindAction(Name);
	if (!action)
	{
		return;
	}

	action->Kind = Kind;
}

void CInputActionMap::RebuildIndex ()
{
	ActionIndex.clear();
	ActionIndex.reserve(Actions.Count());
	for (uint32 index = 0; index < Actions.Count(); ++index)
	{
		ActionIndex.emplace(Actions[index].Name, index);
	}
}

bool CInputActionMap::AreModifiersActive (
	SFlags<EInputModifier> Required,
	const CInputSystem& Input,
	WindowId Window) const
{
	if (Required.HasFlag(EInputModifier::Shift))
	{
		if (!Input.IsKeyDown(KeyCode::LeftShift, Window) && !Input.IsKeyDown(KeyCode::RightShift, Window))
		{
			return false;
		}
	}
	if (Required.HasFlag(EInputModifier::Ctrl))
	{
		if (!Input.IsKeyDown(KeyCode::LeftCtrl, Window) && !Input.IsKeyDown(KeyCode::RightCtrl, Window))
		{
			return false;
		}
	}
	if (Required.HasFlag(EInputModifier::Alt))
	{
		if (!Input.IsKeyDown(KeyCode::LeftAlt, Window) && !Input.IsKeyDown(KeyCode::RightAlt, Window))
		{
			return false;
		}
	}
	if (Required.HasFlag(EInputModifier::Super))
	{
		if (!Input.IsKeyDown(KeyCode::LeftMeta, Window) && !Input.IsKeyDown(KeyCode::RightMeta, Window))
		{
			return false;
		}
	}
	if (Required.HasFlag(EInputModifier::CapsLock))
	{
		if (!Input.IsKeyDown(KeyCode::CapsLock, Window))
		{
			return false;
		}
	}
	if (Required.HasFlag(EInputModifier::NumLock))
	{
		if (!Input.IsKeyDown(KeyCode::NumLock, Window))
		{
			return false;
		}
	}

	return true;
}

float CInputActionMap::EvaluateBindingValue (
	const SInputBinding& Binding,
	const CInputSystem& Input,
	WindowId Window) const
{
	if (!AreModifiersActive(Binding.Modifiers, Input, Window))
	{
		return 0.0f;
	}

	switch (Binding.Type)
	{
		case EInputBindingType::Key: return Input.IsKeyDown(Binding.Key, Window) ? Binding.Scale : 0.0f;
		case EInputBindingType::MouseButton: return Input.IsMouseButtonDown(Binding.MouseButton, Window)
														? Binding.Scale
														: 0.0f;
		case EInputBindingType::GamepadButton: return Input.IsGamepadButtonDown(
														Binding.GamepadIndex, Binding.GamepadButton, Window)
														? Binding.Scale
														: 0.0f;
		case EInputBindingType::GamepadAxis:
		{
			if (!Input.IsGamepadConnected(Binding.GamepadIndex, Window))
			{
				return 0.0f;
			}

			float value = Input.GetGamepadAxis(Binding.GamepadIndex, Binding.GamepadAxis, Window);
			if (std::abs(value) < Binding.Deadzone)
			{
				value = 0.0f;
			}
			return value * Binding.Scale;
		}
		default: break;
	}

	return 0.0f;
}
}
