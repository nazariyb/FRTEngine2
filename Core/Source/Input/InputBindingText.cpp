#include "Input/InputBindingText.h"

#include <cmath>
#include <optional>
#include <utility>


FRT_DECLARE_ENUM_REFLECTION(
	frt::input::EInputBindingType,
	FRT_ENUM_ENTRY(frt::input::EInputBindingType, Key),
	FRT_ENUM_ENTRY(frt::input::EInputBindingType, MouseButton),
	FRT_ENUM_ENTRY(frt::input::EInputBindingType, GamepadButton),
	FRT_ENUM_ENTRY(frt::input::EInputBindingType, GamepadAxis));

FRT_DECLARE_ENUM_REFLECTION(
	frt::input::EGamepadButton,
	FRT_ENUM_ENTRY(frt::input::EGamepadButton, A),
	FRT_ENUM_ENTRY(frt::input::EGamepadButton, B),
	FRT_ENUM_ENTRY(frt::input::EGamepadButton, X),
	FRT_ENUM_ENTRY(frt::input::EGamepadButton, Y),
	FRT_ENUM_ENTRY(frt::input::EGamepadButton, LeftBumper),
	FRT_ENUM_ENTRY(frt::input::EGamepadButton, RightBumper),
	FRT_ENUM_ENTRY(frt::input::EGamepadButton, Back),
	FRT_ENUM_ENTRY(frt::input::EGamepadButton, Start),
	FRT_ENUM_ENTRY(frt::input::EGamepadButton, Guide),
	FRT_ENUM_ENTRY(frt::input::EGamepadButton, LeftStick),
	FRT_ENUM_ENTRY(frt::input::EGamepadButton, RightStick),
	FRT_ENUM_ENTRY(frt::input::EGamepadButton, DpadUp),
	FRT_ENUM_ENTRY(frt::input::EGamepadButton, DpadDown),
	FRT_ENUM_ENTRY(frt::input::EGamepadButton, DpadLeft),
	FRT_ENUM_ENTRY(frt::input::EGamepadButton, DpadRight));

FRT_DECLARE_ENUM_REFLECTION(
	frt::input::EGamepadAxis,
	FRT_ENUM_ENTRY(frt::input::EGamepadAxis, LeftX),
	FRT_ENUM_ENTRY(frt::input::EGamepadAxis, LeftY),
	FRT_ENUM_ENTRY(frt::input::EGamepadAxis, RightX),
	FRT_ENUM_ENTRY(frt::input::EGamepadAxis, RightY),
	FRT_ENUM_ENTRY(frt::input::EGamepadAxis, LeftTrigger),
	FRT_ENUM_ENTRY(frt::input::EGamepadAxis, RightTrigger));


namespace frt::input
{
namespace
{
// Enum names as people write them: "Left_Shift", "left-shift" and "Left Shift" are LeftShift.
FString NormalizeEnumToken (FStringView Value)
{
	FString normalized(Value);
	normalized.RemoveAll('_');
	normalized.RemoveAll('-');
	normalized.RemoveAll(' ');
	return normalized;
}

template <enum_::ReflectedEnum E>
bool TryParseName (FStringView Value, E& Out)
{
	return enum_::TryParse(NormalizeEnumToken(Value), &Out, true);
}

bool TryParseKey (FStringView Value, KeyCode& Out)
{
	FString normalized = NormalizeEnumToken(Value);
	if (normalized.Len() == 1u && ascii::IsDigit(normalized[0]))
	{
		normalized.InsertAt(0, "Digit");
	}
	return enum_::TryParse(normalized, &Out, true);
}

// A reflected enum's name, or Fallback for a value outside the reflected set.
template <enum_::ReflectedEnum E>
FStringLiteral ToStringOr (E Value, FStringLiteral Fallback)
{
	const FStringLiteral name = enum_::ToString(Value);
	return name.IsEmpty() ? Fallback : name;
}


struct SModifierName
{
	FStringLiteral Name;
	EInputModifier Modifier;
};


// The first name of each modifier is the one FormatInputBinding writes, in its order.
constexpr SModifierName ModifierNames[] = {
	{ "Shift", EInputModifier::Shift },
	{ "Ctrl", EInputModifier::Ctrl },
	{ "Alt", EInputModifier::Alt },
	{ "Super", EInputModifier::Super },
	{ "CapsLock", EInputModifier::CapsLock },
	{ "NumLock", EInputModifier::NumLock },
	{ "Control", EInputModifier::Ctrl },
	{ "Win", EInputModifier::Super },
};
constexpr size_t WrittenModifierNames = 6u;

void Ignore (SInputBindingIssues* Issues, FString Text)
{
	if (Issues != nullptr)
	{
		Issues->Ignored.push_back(std::move(Text));
	}
}

// "Shift|Ctrl": an unknown name counts for nothing.
SFlags<EInputModifier> ParseModifiers (FStringView Value, SInputBindingIssues* Issues)
{
	SFlags<EInputModifier> result = EInputModifier::None;
	for (const FStringView token : Value.Split('|', EStringSplit::Trim))
	{
		bool bKnown = false;
		for (const SModifierName& name : ModifierNames)
		{
			if (token.Equals<ESearchCase::IgnoreCaseAscii>(name.Name))
			{
				result += name.Modifier;
				bKnown = true;
				break;
			}
		}
		if (!bKnown)
		{
			Ignore(
				Issues,
				FString::Format("'{}' is no modifier key (Shift, Ctrl, Alt, Super, CapsLock or NumLock)", token));
		}
	}
	return result;
}

bool Fail (SInputBindingIssues* Issues, FString Text)
{
	if (Issues != nullptr)
	{
		Issues->Error = std::move(Text);
	}
	return false;
}
}


bool ParseInputBinding (FStringView Text, SInputBinding& Out, SInputBindingIssues* Issues)
{
	if (Issues != nullptr)
	{
		*Issues = SInputBindingIssues {};
	}
	const FStringSplitRange tokens = Text.SplitWhitespace();
	auto token = tokens.begin();
	if (token == tokens.end())
	{
		return Fail(Issues, FString("the binding is empty"));
	}
	SInputBinding binding;
	if (!TryParseName(*token, binding.Type))
	{
		return Fail(
			Issues,
			FString::Format("'{}' is no input device (Key, MouseButton, GamepadButton or GamepadAxis)", *token));
	}
	const FStringLiteral device = ToStringOr(binding.Type, "Key");
	if (++token == tokens.end())
	{
		return Fail(Issues, FString::Format("the binding names no {}", device));
	}

	bool bControl = false;
	switch (binding.Type)
	{
		case EInputBindingType::Key: bControl = TryParseKey(*token, binding.Key); break;
		case EInputBindingType::MouseButton: bControl = TryParseName(*token, binding.MouseButton); break;
		case EInputBindingType::GamepadButton: bControl = TryParseName(*token, binding.GamepadButton); break;
		case EInputBindingType::GamepadAxis: bControl = TryParseName(*token, binding.GamepadAxis); break;
		default: break;
	}
	if (!bControl)
	{
		return Fail(Issues, FString::Format("'{}' is no {}", *token, device));
	}

	while (++token != tokens.end())
	{
		const FStringView option = *token;
		const SStringSplit keyValue = option.SplitFirst('=');
		if (!keyValue)
		{
			Ignore(Issues, FString::Format("'{}' is no option (option=value)", option));
			continue;
		}
		const auto matches = [&keyValue] (FStringView Name)
		{
			return keyValue.Left.Equals<ESearchCase::IgnoreCaseAscii>(Name);
		};
		const FStringView value = keyValue.Right.TrimQuotes("\"'");
		const auto take = [&] (auto Parsed, auto& Member)
		{
			if (Parsed.has_value())
			{
				Member = *Parsed;
			}
			else
			{
				Ignore(Issues, FString::Format("'{}' has no value of {} (a number)", option, keyValue.Left));
			}
		};
		// "nan" and "inf" parse as numbers, but no control counts one: the action it is added to would have no number for a value.
		const auto readFinite = [&value]
		{
			const std::optional<float> number = value.ToFloat();
			return number && std::isfinite(*number) ? number : std::nullopt;
		};
		if (matches("scale"))
		{
			take(readFinite(), binding.Scale);
		}
		else if (matches("deadzone"))
		{
			take(readFinite(), binding.Deadzone);
		}
		else if (matches("gamepad"))
		{
			take(value.TryParse<uint8>(), binding.GamepadIndex);
		}
		else if (matches("mods") || matches("modifiers"))
		{
			binding.Modifiers = ParseModifiers(value, Issues);
		}
		else
		{
			Ignore(
				Issues,
				FString::Format("'{}' is no option of a binding (scale, deadzone, gamepad or mods)", keyValue.Left));
		}
	}

	Out = binding;
	return true;
}

FString FormatInputBinding (const SInputBinding& Binding)
{
	FString text;
	text << ToStringOr(Binding.Type, "key") << ' ';
	switch (Binding.Type)
	{
		case EInputBindingType::Key: text << ToStringOr(Binding.Key, "unknown"); break;
		case EInputBindingType::MouseButton: text << ToStringOr(Binding.MouseButton, "left"); break;
		case EInputBindingType::GamepadButton: text << ToStringOr(Binding.GamepadButton, "a"); break;
		case EInputBindingType::GamepadAxis: text << ToStringOr(Binding.GamepadAxis, "leftx"); break;
		default: break;
	}

	// Floats are written shortest-round-trip, so they read back exactly.
	if (Binding.Scale != 1.0f)
	{
		text << " scale=" << Binding.Scale;
	}
	if (Binding.Deadzone > 0.0f)
	{
		text << " deadzone=" << Binding.Deadzone;
	}
	if (Binding.GamepadIndex != 0u)
	{
		text << " gamepad=" << static_cast<uint32>(Binding.GamepadIndex);
	}
	bool bFirst = true;
	for (size_t i = 0u; i < WrittenModifierNames; ++i)
	{
		if (Binding.Modifiers.HasFlag(ModifierNames[i].Modifier))
		{
			text << (bFirst ? " mods=" : "|") << ModifierNames[i].Name;
			bFirst = false;
		}
	}
	return text;
}

bool ParseInputActionKind (FStringView Text, EInputActionKind& Out)
{
	return TryParseName(Text, Out);
}
}
