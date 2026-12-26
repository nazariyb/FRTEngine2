#pragma once

#include <charconv>
#include <cmath>
#include <optional>
#include <span>
#include <system_error>
#include <vector>

#include "Assets/AssetId.h"
#include "Graphics/SColor.h"
#include "Math/Math.h"
#include "Math/Transform.h"
#include "Reflect/Builtins.h"
#include "Reflect/CanonicalEmitter.h"
#include "Reflect/CookedWriter.h"
#include "Reflect/DataTree.h"


/**
 * The custom value types (design §6.3.1, §6.3.3): SColor ("frt.Color"), Vector2f ("frt.Vector2f"), Vector3f
 * ("frt.Vector3f"), math::STransform ("frt.Transform") and SGuid ("frt.Guid"), each with its own text, cooked and tag
 * form in an SCustomOps. Never over an archive: text reads through HDataNode and writes through CDataTreeBuilder (both
 * exported, accessor-only: module ABI v8), cooked through bytes with the shared encoders of Reflect/CookedWriter.h.
 *
 * Header-inline, so every image has its own copy (the address of a dllimport function is not a constant expression);
 * Core registers these descriptors (RegisterCoreTypes), and a game's copies resolve to Core's entries by name (M5
 * decision 13), so only Core's ops ever run.
 *
 * Text forms (flow style, numbers in their shortest round-trip text, AppendCanonicalNumber):
 * - SColor: [r, g, b, a] (a read as 1 when only three numbers are given);
 * - Vector2f, Vector3f: [x, y] and [x, y, z];
 * - STransform: { Translation: [x, y, z], Rotation: [x, y, z], Scale: [x, y, z] }, an absent key keeps its default;
 * - SGuid: 32 lowercase hex digits (double-quoted when they would read as a number), as SGuid::ToString writes them.
 * Tags: SGuid's is its text (String); the others have none.
 *
 * Vector4f and Quaternion, which §6.3.1 lists, have no C++ type in the engine yet: they join this file with their types.
 */
namespace frt::reflect
{
namespace detail
{
inline bool FailCustomRead (FString* OutMessage, FStringView Message)
{
	if (OutMessage != nullptr)
	{
		*OutMessage = FString(Message);
	}
	return false;
}

// A flow sequence of MinCount to Count plain numbers into Out (the rest left as they are). A finite number is read as a
// float straight from its decimal text, as a float field's reader does (Reflect/KindConversion.cpp): through a double
// first, the shortest text of a few floats rounds twice and lands one ulp off (0x15ae43fd, "7.038531e-26", reads back
// as 0x15ae43fe). What from_chars does not take whole (.inf, .nan, a value out of a float's range) is narrowed from
// AsDouble's double.
inline bool ReadFloatSequence (
	HDataNode Node,
	float* Out,
	uint32 MinCount,
	uint32 Count,
	FString* OutMessage,
	FStringView Message)
{
	if (!Node.IsSequence() || Node.GetCount() < MinCount || Node.GetCount() > Count)
	{
		return FailCustomRead(OutMessage, Message);
	}
	for (uint32 i = 0u; i < Node.GetCount(); ++i)
	{
		const HDataNode item = Node.GetValue(i);
		const std::optional<double> value = item.AsDouble();
		if (!value.has_value())
		{
			return FailCustomRead(OutMessage, Message);
		}
		float result = static_cast<float>(*value);
		if (std::isfinite(*value))
		{
			const FStringView text = item.GetText();
			const FStringView number = text.StartsWith('+') ? text.RightChop(1u) : text;
			float parsed = 0.f;
			const std::from_chars_result read =
				std::from_chars(number.GetData(), number.GetData() + number.Len(), parsed, std::chars_format::general);
			if (read.ec == std::errc() && read.ptr == number.GetData() + number.Len())
			{
				result = parsed;
			}
		}
		Out[i] = result;
	}
	return true;
}

inline bool WriteFloatSequence (const float* Values, uint32 Count, CDataTreeBuilder& Out)
{
	bool bOk = Out.BeginSequence(0u, 0u, ECollectionStyle::Flow);
	for (uint32 i = 0u; i < Count && bOk; ++i)
	{
		FString text;
		AppendCanonicalNumber(text, Values[i]);
		bOk = Out.Scalar(text.View(), EScalarStyle::Plain, 0u, 0u);
	}
	return bOk && Out.End();
}

inline void WriteFloats (const float* Values, uint32 Count, std::vector<uint8>& Out)
{
	for (uint32 i = 0u; i < Count; ++i)
	{
		cooked::WriteFloat(Out, Values[i]);
	}
}

inline uint32 ReadFloats (std::span<const uint8> Bytes, float* Out, uint32 Count)
{
	for (uint32 i = 0u; i < Count; ++i)
	{
		if (!cooked::ReadFloat(Bytes, 4u * i, Out[i]))
		{
			return 0u;
		}
	}
	return 4u * Count;
}


// ---- SColor ----


struct SColorOps
{
	static bool ReadTree (HDataNode Node, void* Value, FString* OutMessage)
	{
		float channels[4] = { 1.f, 1.f, 1.f, 1.f };
		if (!ReadFloatSequence(
			Node, channels, 3u, 4u, OutMessage, "a color is a sequence of 3 or 4 numbers: [r, g, b, a]"))
		{
			return false;
		}
		*static_cast<SColor*>(Value) = SColor(channels[0], channels[1], channels[2], channels[3]);
		return true;
	}

	static bool WriteTree (const void* Value, CDataTreeBuilder& Out)
	{
		const SColor& color = *static_cast<const SColor*>(Value);
		const float channels[4] = { color.R, color.G, color.B, color.A };
		return WriteFloatSequence(channels, 4u, Out);
	}

	static uint32 ReadCooked (std::span<const uint8> Bytes, void* Value)
	{
		float channels[4];
		const uint32 read = ReadFloats(Bytes, channels, 4u);
		if (read != 0u)
		{
			*static_cast<SColor*>(Value) = SColor(channels[0], channels[1], channels[2], channels[3]);
		}
		return read;
	}

	static void WriteCooked (const void* Value, std::vector<uint8>& Out)
	{
		const SColor& color = *static_cast<const SColor*>(Value);
		const float channels[4] = { color.R, color.G, color.B, color.A };
		WriteFloats(channels, 4u, Out);
	}

	static bool Equals (const void* A, const void* B)
	{
		const SColor& a = *static_cast<const SColor*>(A);
		const SColor& b = *static_cast<const SColor*>(B);
		return a.R == b.R && a.G == b.G && a.B == b.B && a.A == b.A;
	}

	static constexpr SCustomOps Ops { &ReadTree, &WriteTree, &ReadCooked, &WriteCooked, &Equals, nullptr, nullptr };
};


// ---- Vector2f, Vector3f ----


template <typename TVector, uint32 Count>
struct TVectorOps
{
	static float* Components (void* Value) { return &static_cast<TVector*>(Value)->x; }
	static const float* Components (const void* Value) { return &static_cast<const TVector*>(Value)->x; }

	static bool ReadTree (HDataNode Node, void* Value, FString* OutMessage)
	{
		float components[Count];
		const FStringView message = Count == 2u
			? FStringView("a 2D vector is a sequence of 2 numbers: [x, y]")
			: FStringView("a 3D vector is a sequence of 3 numbers: [x, y, z]");
		if (!ReadFloatSequence(Node, components, Count, Count, OutMessage, message))
		{
			return false;
		}
		float* out = Components(Value);
		for (uint32 i = 0u; i < Count; ++i)
		{
			out[i] = components[i];
		}
		return true;
	}

	static bool WriteTree (const void* Value, CDataTreeBuilder& Out)
	{
		return WriteFloatSequence(Components(Value), Count, Out);
	}

	static uint32 ReadCooked (std::span<const uint8> Bytes, void* Value)
	{
		float components[Count];
		const uint32 read = ReadFloats(Bytes, components, Count);
		if (read != 0u)
		{
			float* out = Components(Value);
			for (uint32 i = 0u; i < Count; ++i)
			{
				out[i] = components[i];
			}
		}
		return read;
	}

	static void WriteCooked (const void* Value, std::vector<uint8>& Out) { WriteFloats(Components(Value), Count, Out); }

	static bool Equals (const void* A, const void* B)
	{
		const float* a = Components(A);
		const float* b = Components(B);
		for (uint32 i = 0u; i < Count; ++i)
		{
			if (a[i] != b[i])
			{
				return false;
			}
		}
		return true;
	}

	static constexpr SCustomOps Ops { &ReadTree, &WriteTree, &ReadCooked, &WriteCooked, &Equals, nullptr, nullptr };
};


using SVector2fOps = TVectorOps<Vector2f, 2u>;
using SVector3fOps = TVectorOps<Vector3f, 3u>;

static_assert(
	sizeof(Vector2f) == 2u * sizeof(float) && sizeof(Vector3f) == 3u * sizeof(float),
	"the vector ops read the components as a float array");


// ---- math::STransform ----


struct STransformOps
{
	static bool ReadVector (HDataNode Map, FStringView Key, Vector3f& Out, FString* OutMessage)
	{
		const HDataNode node = Map.FindChild(Key);
		if (!node.IsValid())
		{
			return true;
		}
		float components[3];
		if (!ReadFloatSequence(
			node, components, 3u, 3u, OutMessage,
			"a transform is { Translation: [x, y, z], Rotation: [x, y, z], Scale: [x, y, z] }"))
		{
			return false;
		}
		Out = Vector3f(components[0], components[1], components[2]);
		return true;
	}

	static bool ReadTree (HDataNode Node, void* Value, FString* OutMessage)
	{
		if (!Node.IsMap())
		{
			return FailCustomRead(
				OutMessage, "a transform is { Translation: [x, y, z], Rotation: [x, y, z], Scale: [x, y, z] }");
		}
		math::STransform& transform = *static_cast<math::STransform*>(Value);
		Vector3f translation = transform.GetTranslation();
		Vector3f rotation = transform.GetRotation();
		Vector3f scale = transform.GetScale();
		if (!ReadVector(Node, "Translation", translation, OutMessage)
			|| !ReadVector(Node, "Rotation", rotation, OutMessage) || !ReadVector(Node, "Scale", scale, OutMessage))
		{
			return false;
		}
		transform.SetTranslation(translation);
		transform.SetRotation(rotation);
		transform.SetScale(scale);
		return true;
	}

	static bool WriteTree (const void* Value, CDataTreeBuilder& Out)
	{
		const math::STransform& transform = *static_cast<const math::STransform*>(Value);
		return Out.BeginMap(0u, 0u, ECollectionStyle::Flow) && Out.Key("Translation", 0u, 0u)
			&& WriteFloatSequence(&transform.GetTranslation().x, 3u, Out) && Out.Key("Rotation", 0u, 0u)
			&& WriteFloatSequence(&transform.GetRotation().x, 3u, Out) && Out.Key("Scale", 0u, 0u)
			&& WriteFloatSequence(&transform.GetScale().x, 3u, Out) && Out.End();
	}

	static uint32 ReadCooked (std::span<const uint8> Bytes, void* Value)
	{
		float components[9];
		const uint32 read = ReadFloats(Bytes, components, 9u);
		if (read != 0u)
		{
			math::STransform& transform = *static_cast<math::STransform*>(Value);
			transform.SetTranslation(Vector3f(components[0], components[1], components[2]));
			transform.SetRotation(Vector3f(components[3], components[4], components[5]));
			transform.SetScale(Vector3f(components[6], components[7], components[8]));
		}
		return read;
	}

	static void WriteCooked (const void* Value, std::vector<uint8>& Out)
	{
		const math::STransform& transform = *static_cast<const math::STransform*>(Value);
		WriteFloats(&transform.GetTranslation().x, 3u, Out);
		WriteFloats(&transform.GetRotation().x, 3u, Out);
		WriteFloats(&transform.GetScale().x, 3u, Out);
	}

	static bool Equals (const void* A, const void* B)
	{
		const math::STransform& a = *static_cast<const math::STransform*>(A);
		const math::STransform& b = *static_cast<const math::STransform*>(B);
		return TVectorOps<Vector3f, 3u>::Equals(&a.GetTranslation(), &b.GetTranslation())
			&& TVectorOps<Vector3f, 3u>::Equals(&a.GetRotation(), &b.GetRotation())
			&& TVectorOps<Vector3f, 3u>::Equals(&a.GetScale(), &b.GetScale());
	}

	static constexpr SCustomOps Ops { &ReadTree, &WriteTree, &ReadCooked, &WriteCooked, &Equals, nullptr, nullptr };
};


// ---- SGuid ----


struct SGuidOps
{
	static bool ReadTree (HDataNode Node, void* Value, FString* OutMessage)
	{
		const std::optional<FStringView> text = Node.AsText();
		const std::optional<assets::SGuid> guid = text.has_value() ? assets::SGuid::Parse(*text) : std::nullopt;
		if (!guid.has_value())
		{
			return FailCustomRead(OutMessage, "a GUID is 32 hex digits");
		}
		*static_cast<assets::SGuid*>(Value) = *guid;
		return true;
	}

	static bool WriteTree (const void* Value, CDataTreeBuilder& Out)
	{
		const assets::SGuid& guid = *static_cast<const assets::SGuid*>(Value);
		const FString text = guid.ToString();
		return Out.Scalar(
			text.View(), guid.HasNumericText() ? EScalarStyle::DoubleQuoted : EScalarStyle::Plain, 0u, 0u);
	}

	static uint32 ReadCooked (std::span<const uint8> Bytes, void* Value)
	{
		if (Bytes.size() < assets::SGuid::Size)
		{
			return 0u;
		}
		std::memcpy(static_cast<assets::SGuid*>(Value)->Bytes, Bytes.data(), assets::SGuid::Size);
		return assets::SGuid::Size;
	}

	static void WriteCooked (const void* Value, std::vector<uint8>& Out)
	{
		cooked::WriteBytes(Out, static_cast<const assets::SGuid*>(Value)->Bytes, assets::SGuid::Size);
	}

	static bool Equals (const void* A, const void* B)
	{
		return std::memcmp(
			static_cast<const assets::SGuid*>(A)->Bytes, static_cast<const assets::SGuid*>(B)->Bytes,
			assets::SGuid::Size) == 0;
	}

	static bool GetTag (const void* Value, SComputedValue& Out)
	{
		Out.Text = static_cast<const assets::SGuid*>(Value)->ToString();
		return true;
	}

	static constexpr SCustomOps Ops {
		&ReadTree, &WriteTree, &ReadCooked, &WriteCooked, &Equals, &StringTypeDesc, &GetTag
	};
};


template <typename T>
inline constexpr STypeDesc CustomTypeDesc {};

#define FRT_DETAIL_CUSTOM_TYPE_DESC(CppType, StableName, OpsType)\
	template <>\
	inline constexpr STypeDesc CustomTypeDesc<CppType> { .Name = StableName, .Kind = EKind::Custom,\
		.Size = static_cast<uint32>(sizeof(CppType)), .Alignment = static_cast<uint32>(alignof(CppType)),\
		.Construct = &TObjectFunctions<CppType>::Construct, .Destruct = &TObjectFunctions<CppType>::Destruct,\
		.Copy = &TObjectFunctions<CppType>::Copy, .Custom = &OpsType::Ops };

FRT_DETAIL_CUSTOM_TYPE_DESC(SColor, "frt.Color", SColorOps)
FRT_DETAIL_CUSTOM_TYPE_DESC(Vector2f, "frt.Vector2f", SVector2fOps)
FRT_DETAIL_CUSTOM_TYPE_DESC(Vector3f, "frt.Vector3f", SVector3fOps)
FRT_DETAIL_CUSTOM_TYPE_DESC(math::STransform, "frt.Transform", STransformOps)
FRT_DETAIL_CUSTOM_TYPE_DESC(assets::SGuid, "frt.Guid", SGuidOps)

#undef FRT_DETAIL_CUSTOM_TYPE_DESC

template <typename T>
inline constexpr bool IsCustomValueType = false;
template <> inline constexpr bool IsCustomValueType<SColor> = true;
template <> inline constexpr bool IsCustomValueType<Vector2f> = true;
template <> inline constexpr bool IsCustomValueType<Vector3f> = true;
template <> inline constexpr bool IsCustomValueType<math::STransform> = true;
template <> inline constexpr bool IsCustomValueType<assets::SGuid> = true;
}


template <typename T>
struct TTypeDescOf<T, std::enable_if_t<detail::IsCustomValueType<T>>>
{
	static constexpr const STypeDesc* Value = &detail::CustomTypeDesc<T>;
};


// Every custom value type Core registers, in registration order. Vector4f and Quaternion, which M5 decision 9 listed,
// stay out until those C++ types exist in the engine (M5 cross-piece review; design §6.3.2 on disk).
inline constexpr const STypeDesc* CustomValueTypeDescs[] = {
	&detail::CustomTypeDesc<SColor>,
	&detail::CustomTypeDesc<Vector2f>,
	&detail::CustomTypeDesc<Vector3f>,
	&detail::CustomTypeDesc<math::STransform>,
	&detail::CustomTypeDesc<assets::SGuid>,
};
}
