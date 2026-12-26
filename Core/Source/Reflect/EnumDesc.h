#pragma once

#include <array>
#include <span>
#include <type_traits>
#include <utility>

#include "Enum.h"
#include "Reflect/Builtins.h"


/**
 * Reflected enums as descriptors (design §6.3.1): the entries come from TEnumTraits<E>::Entries (Enum.h's
 * FRT_DECLARE_ENUM_REFLECTION, the one enum macro), the name from FRT_DECLARE_TYPE(E, "Game.DamageType"). A flag enum
 * (FRT_DECLARE_FLAG_ENUM) is EKind::Flags and is written as a list of names; every other one is EKind::Enum, written by
 * name. Header-inline: every image that uses an enum has its own copy, and the registry keeps the first registrant's
 * entries, copied (§6.1).
 *
 * The names are copies of the traits' FStringLiterals made inside an index_sequence expansion, never literals passed
 * through a forwarding call (C7595 on 14.38), and nothing recurses at compile time. Each entry's FormerNames view the
 * array of its FRT_ENUM_FORMER_NAMES (Enum.h; M6 decision 8), a static of the same header, so the span is a constant.
 */
namespace frt::reflect
{
namespace detail
{
// Entry I's former names: its FRT_ENUM_FORMER_NAMES, keyed by its value, so only the first entry of a value carries them
// (an alias entry of the same value carries none, and no former name is listed twice).
template <typename E, size_t I>
constexpr std::span<const FStringLiteral> GetEnumEntryFormerNames () noexcept
{
	constexpr E value = enum_::TEnumTraits<E>::Entries[I].first;
	for (size_t j = 0u; j < I; ++j)
	{
		if (enum_::TEnumTraits<E>::Entries[j].first == value)
		{
			return {};
		}
	}
	return std::span<const FStringLiteral>(enum_::TEnumFormerNames<E, value>::Names);
}

template <typename E, size_t... I>
constexpr std::array<SEnumEntry, sizeof...(I)> MakeEnumEntries (std::index_sequence<I...>) noexcept
{
	return { SEnumEntry {
		enum_::TEnumTraits<E>::Entries[I].second,
		static_cast<int64>(static_cast<std::underlying_type_t<E>>(enum_::TEnumTraits<E>::Entries[I].first)),
		GetEnumEntryFormerNames<E, I>()
	}... };
}

template <typename E>
inline constexpr auto EnumEntries =
	MakeEnumEntries<E>(std::make_index_sequence<enum_::TEnumTraits<E>::Entries.size()>());

template <typename E>
inline constexpr SEnumDesc EnumTable {
	EnumEntries<E>, static_cast<uint8>(sizeof(E)), std::is_signed_v<std::underlying_type_t<E>>, flags::IsFlagEnum<E>
};

template <typename E>
inline constexpr STypeDesc EnumTypeDesc {
	.Name = TTypeTraits<E>::Name,
	.Kind = flags::IsFlagEnum<E> ? EKind::Flags : EKind::Enum,
	.Size = static_cast<uint32>(sizeof(E)),
	.Alignment = static_cast<uint32>(alignof(E)),
	.Enum = &EnumTable<E>
};
}


template <typename E>
struct TTypeDescOf<E, std::enable_if_t<std::is_enum_v<E>>>
{
	static_assert(
		enum_::TEnumTraits<E>::bIsDefined,
		"a reflected enum needs FRT_DECLARE_ENUM_REFLECTION (its entries) and FRT_DECLARE_TYPE (its name)");
	static_assert(TTypeTraits<E>::bDefined, "a reflected enum needs FRT_DECLARE_TYPE (its stable name)");
	static constexpr const STypeDesc* Value = &detail::EnumTypeDesc<E>;
};
}
