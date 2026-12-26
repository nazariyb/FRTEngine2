#pragma once

#include <bit>
#include <cstring>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/StringView.h"
#include "Reflect/TypeDesc.h"


/**
 * The cooked encoding of reflected values (design §6.3.3, §7.1): unversioned, in descriptor order, never raw memory.
 * One set of per-kind encoders, used by everything that writes the format: the typed walker below (the default value
 * image DefaultsHash covers), the custom value types' WriteCooked (Reflect/CustomOps.h), and E5's tree-to-cooked walker
 * (Reflect/TreeWalkers.h), so the encodings cannot drift apart.
 *
 * | kind | bytes |
 * |---|---|
 * | bool | u8 0/1 |
 * | integers, enums, flags | fixed width (the enum's underlying width), little endian |
 * | float, double | f32/f64 little endian; -0.0 written as +0.0, every NaN as the one quiet NaN |
 * | FString | u32 byte length + UTF-8 |
 * | struct | its base's fields, then its fields in descriptor order (Transient never, EditorOnly not in the cook variant) |
 * | TArray | u32 count + elements, in order (a meta::Keyed array sorted by its key field, byte order) |
 * | TStringMap | u32 count + (key string, value) in key byte order |
 * | std::optional | u8 present + value |
 * | asset reference | u32 import index (NullImportIndex = null) |
 * | row reference | u32 import index of the table + u64 RowId |
 * | custom | its SCustomOps::WriteCooked |
 *
 * Canonical floats: padding never enters (fields are written one by one), and neither does the sign of a zero or a
 * NaN's payload, so equal values always give equal bytes and DefaultsHash follows the values, not the memory.
 *
 * The primitive encoders are inline: a custom op in any image calls them. The walker is Core's.
 */
namespace frt::reflect
{
class CTypeRegistry;
struct STypeInfo;
}


namespace frt::reflect::cooked
{
inline constexpr uint32 NullImportIndex = ~0u;

// ---- A reference's edge flags: one rule for the typed writer, the tree-to-cooked walker and gathering ----

// The flags a reference inherits from a field above it (FieldFlags: the field's, or with SReferenceInfo the field's and
// its enclosing fields' EditorOnly and NoCook): EditorOnly under an EditorOnly or NoCook field (the cook does not follow
// it), Bundle under a field with meta::Bundle (bBundle).
[[nodiscard]] inline assets::EDepFlags GetFieldDepFlags (
	assets::EDepFlags Inherited,
	EFieldFlags FieldFlags,
	bool bBundle) noexcept
{
	assets::EDepFlags flags = Inherited;
	if (HasAnyFlags(FieldFlags, EFieldFlags::EditorOnly | EFieldFlags::NoCook))
	{
		flags |= assets::EDepFlags::EditorOnly;
	}
	if (bBundle)
	{
		flags |= assets::EDepFlags::Bundle;
	}
	return flags;
}

// A reference of Kind with the flags its fields gave it: Row for a row reference; a hard one (TAssetRef, TRowRef) is
// Hard and drops Bundle (a bundle is a soft reference's, decision 19). Hard is the reference kind's, whatever the fields
// above it: under an EditorOnly or NoCook field the reference is Hard and EditorOnly, in the cooked imports and in the
// registry's edges alike. The editor loads it with its referrer (the dev variant holds EditorOnly fields); EditorOnly
// says that the cook neither follows nor packages it, which is the flag a builder checks.
[[nodiscard]] inline assets::EDepFlags GetReferenceDepFlags (EKind Kind, assets::EDepFlags Inherited) noexcept
{
	assets::EDepFlags flags = Inherited;
	if (Kind == EKind::RowRef || Kind == EKind::SoftRowRef)
	{
		flags |= assets::EDepFlags::Row;
	}
	if (Kind == EKind::AssetRef || Kind == EKind::RowRef)
	{
		flags &= ~assets::EDepFlags::Bundle;
		flags |= assets::EDepFlags::Hard;
	}
	return flags;
}

// The bytes of every float the format writes, after canonicalization.
inline constexpr uint32 CanonicalFloatNaN = 0x7FC00000u;
inline constexpr uint64 CanonicalDoubleNaN = 0x7FF8000000000000ull;

inline void WriteBytes (std::vector<uint8>& Out, const void* Bytes, size_t Count)
{
	const uint8* bytes = static_cast<const uint8*>(Bytes);
	Out.insert(Out.end(), bytes, bytes + Count);
}

// The low Bytes bytes of Bits, little endian (1, 2, 4 or 8).
inline void WriteInteger (std::vector<uint8>& Out, uint64 Bits, uint32 Bytes)
{
	for (uint32 i = 0u; i < Bytes; ++i)
	{
		Out.push_back(static_cast<uint8>(Bits >> (8u * i)));
	}
}

inline void WriteBool (std::vector<uint8>& Out, bool bValue)
{
	Out.push_back(bValue ? 1u : 0u);
}

[[nodiscard]] inline uint32 CanonicalFloatBits (float Value) noexcept
{
	if (Value != Value)
	{
		return CanonicalFloatNaN;
	}
	return Value == 0.0f ? 0u : std::bit_cast<uint32>(Value);
}

[[nodiscard]] inline uint64 CanonicalDoubleBits (double Value) noexcept
{
	if (Value != Value)
	{
		return CanonicalDoubleNaN;
	}
	return Value == 0.0 ? 0u : std::bit_cast<uint64>(Value);
}

inline void WriteFloat (std::vector<uint8>& Out, float Value)
{
	WriteInteger(Out, CanonicalFloatBits(Value), 4u);
}

inline void WriteDouble (std::vector<uint8>& Out, double Value)
{
	WriteInteger(Out, CanonicalDoubleBits(Value), 8u);
}

inline void WriteCount (std::vector<uint8>& Out, uint32 Count)
{
	WriteInteger(Out, Count, 4u);
}

inline void WriteString (std::vector<uint8>& Out, FStringView Text)
{
	WriteCount(Out, Text.Len());
	WriteBytes(Out, Text.GetData(), Text.Len());
}

inline void WritePresent (std::vector<uint8>& Out, bool bPresent)
{
	Out.push_back(bPresent ? 1u : 0u);
}

inline void WriteImportIndex (std::vector<uint8>& Out, uint32 Index)
{
	WriteInteger(Out, Index, 4u);
}

inline void WriteRowId (std::vector<uint8>& Out, uint64 RowId)
{
	WriteInteger(Out, RowId, 8u);
}

// Readers of the same encodings, for custom ops' ReadCooked: false (Value unchanged) when Bytes is too short.
[[nodiscard]] inline bool ReadInteger (std::span<const uint8> Bytes, uint32 Offset, uint32 Count, uint64& Out) noexcept
{
	if (Offset > Bytes.size() || Bytes.size() - Offset < Count)
	{
		return false;
	}
	uint64 value = 0u;
	for (uint32 i = 0u; i < Count; ++i)
	{
		value |= static_cast<uint64>(Bytes[Offset + i]) << (8u * i);
	}
	Out = value;
	return true;
}

[[nodiscard]] inline bool ReadFloat (std::span<const uint8> Bytes, uint32 Offset, float& Out) noexcept
{
	uint64 bits = 0u;
	if (!ReadInteger(Bytes, Offset, 4u, bits))
	{
		return false;
	}
	Out = std::bit_cast<float>(static_cast<uint32>(bits));
	return true;
}


/**
 * Where the typed walker sends a reference: the import index the cooked stream stores for Target (M6's builder keeps an
 * import table; the default value image numbers them in first-seen order). Flags (cooked::GetReferenceDepFlags): Hard
 * for TAssetRef and TRowRef whatever the fields above them, Row for a row reference, plus EditorOnly under an EditorOnly
 * or NoCook field, which the cook neither follows nor packages (an import flagged EditorOnly is never loaded by a cooked
 * runtime, even when Hard), Bundle for a soft reference inside a field with meta::Bundle (a hard one is in no bundle,
 * decision 19).
 */
struct SReferenceSink
{
	void* User = nullptr;
	uint32 (*ImportIndex)(void* User, assets::SAssetId64 Target, assets::EDepFlags Flags) = nullptr;
};


// Dev keeps EditorOnly fields; Cook strips them (the cook SchemaHash, §6.3.1).
enum class EVariant : uint8
{
	Dev,
	Cook
};

/**
 * Appends the cooked bytes of the value of registered type Type at Value. Reads only the registry's STypeInfo and the
 * bound descriptors' container and custom ops. False when a type on the way is unbound or has no ops (nothing is
 * appended for it then; Out holds what came before). A null Sink.ImportIndex writes every non-null reference as index 0.
 * KeyField: the meta::Keyed key of the field Value is held in, when Type is that field's array (a field's own KeyField
 * reaches its value this way; a top-level value has none): its elements go out in GetElementsInCookedOrder's order.
 */
FRT_CORE_API bool WriteValue (
	const CTypeRegistry& Registry,
	TypeId Type,
	const void* Value,
	EVariant Variant,
	const SReferenceSink& Sink,
	std::vector<uint8>& Out,
	FStringView KeyField = {});

/**
 * The elements of the array Array at Value in the order WriteValue writes them, into Out (replaced): a plain array's in
 * the instance's order; a meta::Keyed array's (KeyField not empty) sorted by the key field's bytes, stable, the key
 * searched up the element's base chain (a single non-virtual base sits at offset 0). Every walker that visits a typed
 * array as cooked (the tree-to-cooked walker's reference visit) goes through it. False when Array has no container ops
 * or the element has no string field named KeyField (registration refuses that).
 */
FRT_CORE_API bool GetElementsInCookedOrder (
	const CTypeRegistry& Registry,
	const STypeInfo& Array,
	const void* Value,
	FStringView KeyField,
	std::vector<const void*>& Out);
}
