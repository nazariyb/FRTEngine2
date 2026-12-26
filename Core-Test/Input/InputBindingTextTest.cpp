// The text of an input binding (Input/InputBindingText.h): one grammar for the evaluator, the import, the migration and the
// version 1 class. Invariants: every device, control name and option reads, in any case, with `_` and `-` ignored; a text
// that names no device or no control is refused with the reason and leaves the output alone; an option that says nothing is
// skipped, taken without it and named; so is a number that is not finite, which the import of a document reports at its line;
// what FormatInputBinding writes reads back bit for bit, for 20,000 random bindings.
#include <gtest/gtest.h>

#include <bit>
#include <cmath>
#include <iterator>
#include <random>

#include "Assets/Importers/ImporterTestUtils.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Input/InputBindingText.h"

using namespace frt;
using namespace frt::input;


namespace
{
void ExpectSame (const SInputBinding& A, const SInputBinding& B, const FString& Text)
{
	EXPECT_EQ(A.Type, B.Type) << Text.CStr();
	EXPECT_EQ(A.Key, B.Key) << Text.CStr();
	EXPECT_EQ(A.MouseButton, B.MouseButton) << Text.CStr();
	EXPECT_EQ(A.GamepadButton, B.GamepadButton) << Text.CStr();
	EXPECT_EQ(A.GamepadAxis, B.GamepadAxis) << Text.CStr();
	EXPECT_EQ(A.GamepadIndex, B.GamepadIndex) << Text.CStr();
	EXPECT_EQ(A.Modifiers.Flags, B.Modifiers.Flags) << Text.CStr();
	EXPECT_EQ(std::bit_cast<uint32>(A.Scale), std::bit_cast<uint32>(B.Scale)) << Text.CStr();
	EXPECT_EQ(std::bit_cast<uint32>(A.Deadzone), std::bit_cast<uint32>(B.Deadzone)) << Text.CStr();
}
}


TEST(InputBindingTextTest, DevicesControlsAndOptionsReadInAnyCase)
{
	SInputBinding binding;
	SInputBindingIssues issues;
	ASSERT_TRUE(ParseInputBinding("Key W", binding, &issues));
	EXPECT_EQ(binding.Type, EInputBindingType::Key);
	EXPECT_EQ(binding.Key, KeyCode::W);
	EXPECT_EQ(binding.Scale, 1.0f);
	EXPECT_EQ(binding.Deadzone, 0.0f);
	EXPECT_TRUE(issues.Error.IsEmpty() && issues.Ignored.empty());

	ASSERT_TRUE(ParseInputBinding("  key\tleft_SHIFT   scale=-0.5  mods=ctrl|ALT ", binding, &issues));
	EXPECT_EQ(binding.Key, KeyCode::LeftShift);
	EXPECT_EQ(binding.Scale, -0.5f);
	EXPECT_TRUE(binding.Modifiers.HasFlag(EInputModifier::Ctrl) && binding.Modifiers.HasFlag(EInputModifier::Alt));
	EXPECT_FALSE(binding.Modifiers.HasFlag(EInputModifier::Shift));
	EXPECT_TRUE(issues.Ignored.empty());

	ASSERT_TRUE(ParseInputBinding("Key 1", binding));
	EXPECT_EQ(binding.Key, KeyCode::Digit1) << "a digit is its row key";
	ASSERT_TRUE(ParseInputBinding("mouse-button right", binding));
	EXPECT_EQ(binding.Type, EInputBindingType::MouseButton);
	EXPECT_EQ(binding.MouseButton, EMouseButton::Right);
	ASSERT_TRUE(ParseInputBinding("GamepadButton dpad_up gamepad=3 modifiers=\"Win\"", binding));
	EXPECT_EQ(binding.GamepadButton, EGamepadButton::DpadUp);
	EXPECT_EQ(binding.GamepadIndex, 3u);
	EXPECT_TRUE(binding.Modifiers.HasFlag(EInputModifier::Super));
	ASSERT_TRUE(ParseInputBinding("GamepadAxis LeftTrigger deadzone=0.2", binding));
	EXPECT_EQ(binding.GamepadAxis, EGamepadAxis::LeftTrigger);
	EXPECT_EQ(binding.Deadzone, 0.2f);
	EXPECT_EQ(binding.GamepadIndex, 0u) << "nothing of the binding before";
}

TEST(InputBindingTextTest, ATextThatNamesNoControlIsRefusedWithTheReasonAndLeavesTheOutputAlone)
{
	struct SCase
	{
		FStringLiteral Text;
		FStringLiteral Reason;
	};
	constexpr SCase cases[] = {
		{ "", "the binding is empty" },
		{ " \t ", "the binding is empty" },
		{ "Keyboard W", "'Keyboard' is no input device" },
		{ "Key", "the binding names no Key" },
		{ "GamepadAxis", "the binding names no GamepadAxis" },
		{ "Key Spacebar9", "'Spacebar9' is no Key" },
		{ "MouseButton W", "'W' is no MouseButton" },
		{ "GamepadAxis A", "'A' is no GamepadAxis" },
	};
	for (const SCase& c : cases)
	{
		SInputBinding binding;
		binding.Key = KeyCode::Q;
		binding.Scale = 7.0f;
		SInputBindingIssues issues;
		issues.Ignored.push_back(FString("from before"));
		EXPECT_FALSE(ParseInputBinding(c.Text, binding, &issues)) << c.Text.CStr();
		EXPECT_TRUE(issues.Error.View().Contains(c.Reason)) << c.Text.CStr() << ": " << issues.Error.CStr();
		EXPECT_TRUE(issues.Ignored.empty());
		EXPECT_EQ(binding.Key, KeyCode::Q);
		EXPECT_EQ(binding.Scale, 7.0f);
		EXPECT_FALSE(ParseInputBinding(c.Text, binding)) << "the same without a report";
	}
}

TEST(InputBindingTextTest, AnOptionThatSaysNothingIsSkippedAndNamed)
{
	SInputBinding binding;
	SInputBindingIssues issues;
	ASSERT_TRUE(
		ParseInputBinding("Key W scale=fast turbo=1 deadzone gamepad=900 mods=Hyper|Shift scale=2", binding, &issues));
	EXPECT_TRUE(issues.Error.IsEmpty());
	constexpr FStringLiteral expected[] = { "'scale=fast'", "'turbo'", "'deadzone'", "'gamepad=900'", "'Hyper'" };
	ASSERT_EQ(issues.Ignored.size(), std::size(expected));
	for (size_t i = 0u; i < std::size(expected); ++i)
	{
		EXPECT_TRUE(issues.Ignored[i].View().Contains(expected[i])) << issues.Ignored[i].CStr();
	}
	EXPECT_EQ(binding.Scale, 2.0f);
	EXPECT_EQ(binding.Deadzone, 0.0f);
	EXPECT_EQ(binding.GamepadIndex, 0u);
	EXPECT_TRUE(binding.Modifiers.HasFlag(EInputModifier::Shift));
}

// "nan" and "inf" are numbers to a parser, but no control can count them: an action's value would never be finite again.
TEST(InputBindingTextTest, ANumberThatIsNotFiniteCountsForNothingAsOneThatDoesNotParse)
{
	for (const FStringView option : { FStringView("scale"), FStringView("deadzone") })
	{
		for (const FStringView value : {
			FStringView("nan"), FStringView("-NaN"), FStringView("nan(ind)"), FStringView("inf"),
			FStringView("-inf"), FStringView("Infinity"), FStringView("1e99"), FStringView("\"inf\"")
		})
		{
			const FString text = FString::Format("GamepadAxis LeftX {0}=0.5 {0}={1} gamepad=2", option, value);
			SCOPED_TRACE(text.CStr());
			SInputBinding binding;
			SInputBindingIssues issues;
			ASSERT_TRUE(ParseInputBinding(text, binding, &issues));
			ASSERT_EQ(issues.Ignored.size(), 1u);
			EXPECT_EQ(issues.Ignored[0], FString::Format("'{0}={1}' has no value of {0} (a number)", option, value));
			EXPECT_EQ(option == "scale" ? binding.Scale : binding.Deadzone, 0.5f) << "the value before stays";
			EXPECT_EQ(option == "scale" ? binding.Deadzone : binding.Scale, option == "scale" ? 0.0f : 1.0f);
			EXPECT_EQ(binding.GamepadIndex, 2u) << "the options after it count";
		}
	}
}

TEST(InputBindingTextTest, ANumberThatIsNotFiniteIsAWarningAtItsLineOfADocument)
{
	const test::importers::CImporterTree tree("Нескінченність");
	tree.Write(
		"Input/Map.frt",
		"$type: frt.InputActionMap\n$version: 2\nActions:\n  Fire:\n"
		"    Action: { $asset: 1b0c2d3e4f5a46b7889900aabbccdd01 }\n    Bindings:\n      - Key W scale=2\n      - Key S scale=nan\n"
		"      - GamepadAxis LeftX deadzone=inf\n");
	const assets::SAnalyzeResult map = tree.Analyze("Input/Map.frt");
	const FString said = test::importers::DescribeDiagnostics(map);
	ASSERT_EQ(map.Diagnostics.size(), 2u) << said.CStr();
	for (uint32 i = 0u; i < 2u; ++i)
	{
		const SDiagnostic& diagnostic = map.Diagnostics[i];
		EXPECT_EQ(diagnostic.Code, assets::Data007) << said.CStr();
		EXPECT_EQ(diagnostic.Severity, ESeverity::Warning) << said.CStr();
		EXPECT_EQ(diagnostic.Line, 8u + i) << said.CStr();
		EXPECT_TRUE(diagnostic.Message.Contains(
			i == 0u
				? "'scale=nan' has no value of scale (a number)"
				: "'deadzone=inf' has no value of deadzone (a number)"))
			<< said.CStr();
	}
}

TEST(InputBindingTextTest, WhatIsWrittenReadsBackBitForBit)
{
	std::mt19937 random(20261223u);
	const auto below = [&random] (uint32 Count) { return static_cast<uint32>(random() % Count); };
	const auto number = [&] ()
	{
		// Any finite float but a negative zero, which no text of a binding holds.
		for (;;)
		{
			const float value = std::bit_cast<float>(static_cast<uint32>(random()));
			if (std::isfinite(value) && value != 0.0f)
			{
				return below(4u) == 0u ? static_cast<float>(static_cast<int32>(below(21u)) - 10) / 4.0f + 0.0f : value;
			}
		}
	};
	constexpr KeyCode keys[] = {
		KeyCode::W, KeyCode::Digit7, KeyCode::Space, KeyCode::LeftCtrl, KeyCode::RightShift, KeyCode::Escape,
		KeyCode::F11
	};
	constexpr EInputModifier modifiers[] = {
		EInputModifier::Shift, EInputModifier::Ctrl, EInputModifier::Alt, EInputModifier::Super,
		EInputModifier::CapsLock, EInputModifier::NumLock
	};
	for (uint32 i = 0u; i < 20000u; ++i)
	{
		SInputBinding binding;
		binding.Type = static_cast<EInputBindingType>(below(4u));
		switch (binding.Type)
		{
			case EInputBindingType::Key: binding.Key = keys[below(static_cast<uint32>(std::size(keys)))]; break;
			case EInputBindingType::MouseButton: binding.MouseButton = static_cast<EMouseButton>(below(3u)); break;
			case EInputBindingType::GamepadButton:
				binding.GamepadButton = static_cast<EGamepadButton>(below(15u));
				break;
			case EInputBindingType::GamepadAxis: binding.GamepadAxis = static_cast<EGamepadAxis>(below(6u)); break;
		}
		binding.Scale = below(3u) == 0u ? 1.0f : number();
		binding.Deadzone = below(2u) == 0u ? 0.0f : std::abs(number());
		binding.GamepadIndex = static_cast<uint8>(below(3u) == 0u ? below(256u) : 0u);
		for (const EInputModifier modifier : modifiers)
		{
			if (below(5u) == 0u)
			{
				binding.Modifiers += modifier;
			}
		}
		const FString text = FormatInputBinding(binding);
		SInputBinding read;
		SInputBindingIssues issues;
		ASSERT_TRUE(ParseInputBinding(text, read, &issues)) << text.CStr() << ": " << issues.Error.CStr();
		EXPECT_TRUE(issues.Ignored.empty()) << text.CStr();
		ExpectSame(binding, read, text);
		if (HasFailure())
		{
			return;
		}
	}
	EXPECT_EQ(FormatInputBinding({}), "Key unknown") << "what is at its default is left out";
}

TEST(InputBindingTextTest, AnActionKindReadsByItsNameInAnyCase)
{
	EInputActionKind kind = EInputActionKind::Button;
	EXPECT_TRUE(ParseInputActionKind("axis", kind));
	EXPECT_EQ(kind, EInputActionKind::Axis);
	EXPECT_FALSE(ParseInputActionKind("Trigger", kind));
	EXPECT_FALSE(ParseInputActionKind("", kind));
	EXPECT_EQ(kind, EInputActionKind::Axis) << "left alone";
	EXPECT_TRUE(ParseInputActionKind("BUTTON", kind));
	EXPECT_EQ(kind, EInputActionKind::Button);
}
