#include "Reflect/TreeWalkers.h"

#include <bit>
#include <charconv>
#include <cmath>
#include <limits>

#include "Reflect/CanonicalEmitter.h"


// The built-in kind conversions (design §6.6 "Change kind"; TypeDesc.h's BuiltinConversions table): what a scalar written
// under one kind reads as under another without an upgrader. A tree knows no kinds, only text, so the source kind is
// what the text says (InferScalarKind); a generic integer converts to any integer width with a range check, and the rest
// goes through IsBuiltinConversion. The strict reads themselves are HDataNode's (DataTree.h): no second number parser.
namespace frt::reflect
{
namespace
{
[[nodiscard]] FStringLiteral KindWord (EKind Kind) noexcept
{
	switch (Kind)
	{
		case EKind::Bool: return "a boolean (true or false)";
		case EKind::Float:
		case EKind::Double: return "a number";
		case EKind::String: return "text";
		default: break;
	}
	constexpr FStringLiteral integer = "an integer";
	constexpr FStringLiteral value = "a value";
	return detail::IsIntegerKind(Kind) ? integer : value;
}

// The conversion table's source kind for what a scalar says.
[[nodiscard]] EKind GetSenseKind (EScalarSense Sense) noexcept
{
	switch (Sense)
	{
		case EScalarSense::Bool: return EKind::Bool;
		case EScalarSense::Integer: return EKind::Int64;
		case EScalarSense::Number: return EKind::Double;
		default: return EKind::String;
	}
}

[[nodiscard]] bool Fail (FString* OutMessage, FString Message)
{
	if (OutMessage != nullptr)
	{
		*OutMessage = std::move(Message);
	}
	return false;
}

[[nodiscard]] FString Quote (FStringView Text)
{
	constexpr uint32 MaxBytes = 40u;
	FString quoted("'");
	quoted += Text.Len() > MaxBytes ? Text.Truncate(MaxBytes) : Text;
	if (Text.Len() > MaxBytes)
	{
		quoted += "...";
	}
	quoted += "'";
	return quoted;
}

// A plain decimal integer above int64's range that uint64 holds (AsInt64 refuses it).
[[nodiscard]] bool ReadLargeUnsigned (FStringView Text, uint64& Out) noexcept
{
	const FStringView digits = Text.StartsWith('+') ? Text.RightChop(1u) : Text;
	if (digits.IsEmpty())
	{
		return false;
	}
	for (const char ch : digits)
	{
		if (ch < '0' || ch > '9')
		{
			return false;
		}
	}
	const std::from_chars_result result = std::from_chars(digits.GetData(), digits.GetData() + digits.Len(), Out);
	return result.ec == std::errc() && result.ptr == digits.GetData() + digits.Len();
}


struct SIntegerRange
{
	int64 Min;
	uint64 Max;
};


[[nodiscard]] SIntegerRange GetIntegerRange (EKind Kind) noexcept
{
	switch (Kind)
	{
		case EKind::Int8:
			return { std::numeric_limits<int8>::min(), static_cast<uint64>(std::numeric_limits<int8>::max()) };
		case EKind::Int16:
			return { std::numeric_limits<int16>::min(), static_cast<uint64>(std::numeric_limits<int16>::max()) };
		case EKind::Int32:
			return { std::numeric_limits<int32>::min(), static_cast<uint64>(std::numeric_limits<int32>::max()) };
		case EKind::Int64:
			return { std::numeric_limits<int64>::min(), static_cast<uint64>(std::numeric_limits<int64>::max()) };
		case EKind::UInt8: return { 0, std::numeric_limits<uint8>::max() };
		case EKind::UInt16: return { 0, std::numeric_limits<uint16>::max() };
		case EKind::UInt32: return { 0, std::numeric_limits<uint32>::max() };
		case EKind::UInt64: return { 0, std::numeric_limits<uint64>::max() };
		default: return { 0, 0u };
	}
}

[[nodiscard]] FStringLiteral IntegerName (EKind Kind) noexcept
{
	switch (Kind)
	{
		case EKind::Int8: return "int8";
		case EKind::Int16: return "int16";
		case EKind::Int32: return "int32";
		case EKind::Int64: return "int64";
		case EKind::UInt8: return "uint8";
		case EKind::UInt16: return "uint16";
		case EKind::UInt32: return "uint32";
		case EKind::UInt64: return "uint64";
		default: return "integer";
	}
}
}


EScalarSense InferScalarKind (HDataNode Node) noexcept
{
	if (!Node.IsValid() || Node.IsNull())
	{
		return EScalarSense::Absent;
	}
	if (!Node.IsScalar())
	{
		return EScalarSense::Collection;
	}
	if (Node.GetScalarStyle() != EScalarStyle::Plain)
	{
		return EScalarSense::Text;
	}
	if (Node.AsBool().has_value())
	{
		return EScalarSense::Bool;
	}
	uint64 large = 0u;
	if (Node.AsInt64().has_value() || ReadLargeUnsigned(Node.GetText(), large))
	{
		return EScalarSense::Integer;
	}
	if (Node.AsDouble().has_value())
	{
		return EScalarSense::Number;
	}
	return EScalarSense::Text;
}

bool ReadScalarAs (HDataNode Node, EKind To, uint64& OutBits, FString* OutMessage)
{
	const bool bInteger = detail::IsIntegerKind(To);
	if (!bInteger && To != EKind::Bool && To != EKind::Float && To != EKind::Double)
	{
		return Fail(OutMessage, FString::Format("a {} value is not a scalar kind", enum_::ToString(To)));
	}
	const EScalarSense sense = InferScalarKind(Node);
	if (sense == EScalarSense::Absent || sense == EScalarSense::Collection)
	{
		constexpr FStringLiteral nothing = "nothing";
		constexpr FStringLiteral map = "a map";
		constexpr FStringLiteral sequence = "a sequence";
		const FStringLiteral found = sense == EScalarSense::Absent ? nothing : (Node.IsMap() ? map : sequence);
		return Fail(OutMessage, FString::Format("expected {}, found {}", KindWord(To), found));
	}
	const EKind from = GetSenseKind(sense);
	const FStringView text = Node.GetText();
	// A source kind the field's kind cannot take without an upgrader (a generic integer converts to every width).
	const bool bIntegerToInteger = from == EKind::Int64 && bInteger;
	if (!bIntegerToInteger && !IsBuiltinConversion(from, To))
	{
		if (from == EKind::String)
		{
			return Fail(OutMessage, FString::Format("expected {}, found the text {}", KindWord(To), Quote(text)));
		}
		return Fail(
			OutMessage,
			FString::Format(
				"expected {}, found {} {} (no built-in conversion from {} to {}: an upgrader "
				"converts it)",
				KindWord(To), KindWord(from), Quote(text), enum_::ToString(from), enum_::ToString(To)));
	}

	if (To == EKind::Bool)
	{
		if (from == EKind::Bool)
		{
			OutBits = *Node.AsBool() ? 1u : 0u;
			return true;
		}
		const std::optional<int64> value = Node.AsInt64();
		if (!value || (*value != 0 && *value != 1))
		{
			return Fail(
				OutMessage, FString::Format("expected a boolean (true or false, or 0 or 1), found {}", Quote(text)));
		}
		OutBits = static_cast<uint64>(*value);
		return true;
	}

	if (bInteger)
	{
		if (from == EKind::Bool)
		{
			OutBits = *Node.AsBool() ? 1u : 0u;
			return true;
		}
		const SIntegerRange range = GetIntegerRange(To);
		if (const std::optional<int64> value = Node.AsInt64())
		{
			if (*value < range.Min || (*value > 0 && static_cast<uint64>(*value) > range.Max))
			{
				return Fail(
					OutMessage,
					FString::Format("the integer {} is outside the range of {}", Quote(text), IntegerName(To)));
			}
			OutBits = static_cast<uint64>(*value);
			return true;
		}
		uint64 large = 0u;
		if (ReadLargeUnsigned(text, large) && large <= range.Max)
		{
			OutBits = large;
			return true;
		}
		return Fail(
			OutMessage, FString::Format("the integer {} is outside the range of {}", Quote(text), IntegerName(To)));
	}

	// Float or double, from an integer or a number.
	SDiagnostic error;
	std::optional<double> value = Node.AsDouble(&error);
	if (!value)
	{
		uint64 large = 0u;
		if (!ReadLargeUnsigned(text, large))
		{
			return Fail(OutMessage, std::move(error.Message));
		}
		value = static_cast<double>(large);
	}
	if (To == EKind::Double)
	{
		OutBits = std::bit_cast<uint64>(*value);
		return true;
	}
	// A float straight from its text, never through double: double rounding could miss the float the shortest text names
	// (DataTreeArchive.cpp's rule, so every reader of a float field agrees).
	float result = static_cast<float>(*value);
	if (std::isfinite(*value))
	{
		const FStringView number = text.StartsWith('+') ? text.RightChop(1u) : text;
		const std::from_chars_result parsed =
			std::from_chars(number.GetData(), number.GetData() + number.Len(), result, std::chars_format::general);
		if (parsed.ec != std::errc() || parsed.ptr != number.GetData() + number.Len())
		{
			return Fail(OutMessage, FString::Format("the number {} is outside the range of a float", Quote(text)));
		}
	}
	OutBits = std::bit_cast<uint32>(result);
	return true;
}

void AppendScalarText (FString& Out, EKind Kind, uint64 Bits)
{
	switch (Kind)
	{
		case EKind::Bool: Out += Bits != 0u ? FStringView("true") : FStringView("false"); return;
		case EKind::Int8: AppendCanonicalNumber(Out, static_cast<int32>(static_cast<int8>(Bits))); return;
		case EKind::Int16: AppendCanonicalNumber(Out, static_cast<int32>(static_cast<int16>(Bits))); return;
		case EKind::Int32: AppendCanonicalNumber(Out, static_cast<int32>(Bits)); return;
		case EKind::Int64: AppendCanonicalNumber(Out, static_cast<int64>(Bits)); return;
		case EKind::UInt8: AppendCanonicalNumber(Out, static_cast<uint32>(static_cast<uint8>(Bits))); return;
		case EKind::UInt16: AppendCanonicalNumber(Out, static_cast<uint32>(static_cast<uint16>(Bits))); return;
		case EKind::UInt32: AppendCanonicalNumber(Out, static_cast<uint32>(Bits)); return;
		case EKind::UInt64: AppendCanonicalNumber(Out, Bits); return;
		case EKind::Float: AppendCanonicalNumber(Out, std::bit_cast<float>(static_cast<uint32>(Bits))); return;
		case EKind::Double: AppendCanonicalNumber(Out, std::bit_cast<double>(Bits)); return;
		default: return;
	}
}
}
