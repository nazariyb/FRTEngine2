#pragma once

#include <concepts>
#include <type_traits>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetRef.h"
#include "Assets/Registry/AssetQuery.h"
#include "Assets/Registry/RegistryView.h"
#include "Containers/String.h"
#include "Reflect/Builtins.h"


/**
 * The typed C++ query API (design §5.7, M5): SAssetQuery::OfType<T>(), SAssetQuery::Where(&T::Field, Op, Value) and
 * CRegistryView::GetTag(Record, &T::Field, Out), declared in AssetQuery.h and RegistryView.h and defined here.
 *
 * A member pointer names a reflected field by its offset in T: the type registry's copy of T (TTypeTraits<T>::Name,
 * FRT_DECLARE_TYPE) - or of a base, which sits at offset 0 - holds a field of that offset and of M's size, and the field's
 * serialized name is the tag key a query compares (a searchable field of a data asset or a table row is a column by
 * default, §5.2). So `Where(&SWeaponData::Damage, ECompare::Ge, 20.f)` is `type:Game.WeaponData Damage>=20` with the
 * key spelled by the compiler: a renamed member breaks the build. A value that cannot compare with the field does not
 * compile (typed_query::CTagComparable; the tests pin it with static_assert(!CanWhere<...>)). A field the registry
 * does not know (T unregistered, a transient member) gives a key no type has, so the query's compile fails and says
 * which field it was. Main thread or any thread, like the type registry's reads after registration.
 */
namespace frt::assets::typed_query
{
// The serialized name of T's field at Offset whose size is Size (searching T, then its base chain); empty when none.
[[nodiscard]] FRT_CORE_API FStringView FindFieldKey (FStringView TypeName, uint32 Offset, uint32 Size) noexcept;

// The member's byte offset in T (no object is read or constructed).
template <typename T, typename M>
[[nodiscard]] uint32 GetMemberOffset (M T::* Field) noexcept
{
	alignas(T) unsigned char storage[sizeof(T)];
	const T* object = reinterpret_cast<const T*>(storage);
	return static_cast<uint32>(reinterpret_cast<const unsigned char*>(&(object->*Field)) - storage);
}

// The tag key of a reflected field, or a key no type has that names the field (so a compile says which one failed).
template <typename T, typename M>
[[nodiscard]] FString GetFieldKey (M T::* Field)
{
	static_assert(reflect::TTypeTraits<T>::bDefined, "not a reflected type: declare it with FRT_DECLARE_TYPE");
	const uint32 offset = GetMemberOffset(Field);
	const FStringView key = FindFieldKey(reflect::TTypeTraits<T>::Name, offset, static_cast<uint32>(sizeof(M)));
	return !key.IsEmpty() ? FString(key) : FString::Format("<{}: no reflected field at offset {}>", FStringView(reflect::TTypeTraits<T>::Name), offset);
}

// A value as the tag value a query compiles against a field of type M (the encodings gathering stores, §6.3.3).
template <typename M, typename V>
[[nodiscard]] STagValue MakeTagValue (const V& Value)
{
	if constexpr (std::same_as<M, bool>)
	{
		return STagValue::FromBool(Value);
	}
	else if constexpr (CTagNumber<M>)
	{
		if constexpr (std::is_floating_point_v<V> || std::is_floating_point_v<M>)
		{
			return STagValue::FromDouble(static_cast<double>(Value));
		}
		else
		{
			return STagValue::FromInt64(static_cast<int64>(Value));
		}
	}
	else if constexpr (std::is_enum_v<M>)
	{
		// Signed enums sign-extend and unsigned ones zero-extend, as the registry reads a default (TypeRegistry.cpp).
		using TUnderlying = std::underlying_type_t<M>;
		STagValue value;
		value.Type = ETagType::Enum;
		value.Bits = std::is_signed_v<TUnderlying> ? static_cast<uint64>(static_cast<int64>(static_cast<TUnderlying>(Value)))
			: static_cast<uint64>(static_cast<TUnderlying>(Value));
		return value;
	}
	else if constexpr (std::same_as<M, FString>)
	{
		if constexpr (std::is_array_v<V> || std::is_pointer_v<V>)
		{
			return STagValue::FromString(FStringView(static_cast<const char*>(Value)));   // a literal: up to its terminator
		}
		else
		{
			return STagValue::FromString(FStringView(Value));
		}
	}
	else
	{
		STagValue value;
		value.Type = ETagType::AssetRef;
		value.Bits = Value.Id.Value;
		return value;
	}
}

// Whether the query names T in a type term of its own (Where adds one when it does not).
template <typename T>
[[nodiscard]] bool NamesType (const SAssetQuery& Query) noexcept
{
	const FStringView name = reflect::TTypeTraits<T>::Name;
	for (const SQueryType& term : Query.Types)
	{
		if (term.Name.View() == name)
		{
			return true;
		}
	}
	return false;
}

// Whether Where(Field, Op, Value) compiles: for static_assert(!CanWhere<...>) in tests.
template <typename T, typename M, typename V>
concept CanWhere = requires (SAssetQuery Query, M T::* Field, const V& Value)
{
	Query.Where(Field, ECompare::Eq, Value);
};
}


namespace frt::assets
{
template <typename T>
SAssetQuery& SAssetQuery::OfType (bool bIncludeDerived)
{
	static_assert(reflect::TTypeTraits<T>::bDefined, "not a reflected type: declare it with FRT_DECLARE_TYPE");
	return OfType(FStringView(reflect::TTypeTraits<T>::Name), bIncludeDerived);
}

template <typename T, typename M, typename V>
	requires typed_query::CTagComparable<M, V>
SAssetQuery& SAssetQuery::Where (M T::* Field, ECompare Op, const V& Value)
{
	if (!typed_query::NamesType<T>(*this))
	{
		OfType<T>();
	}
	const FString key = typed_query::GetFieldKey(Field);
	return Where(key.View(), Op, typed_query::MakeTagValue<M>(Value));
}

template <typename T, typename M>
	requires typed_query::CTagReadable<M>
SAssetQuery& SAssetQuery::Where (M T::* Field, ECompare Op)
{
	if (!typed_query::NamesType<T>(*this))
	{
		OfType<T>();
	}
	const FString key = typed_query::GetFieldKey(Field);
	return Where(key.View(), Op);
}

template <typename T, typename M>
	requires typed_query::CTagReadable<M>
bool CRegistryView::GetTag (SRecordId Record, M T::* Field, M& Out) const
{
	const FString key = typed_query::GetFieldKey(Field);
	STagValue value;
	if (!GetTag(Record, key.View(), value))
	{
		return false;
	}
	if constexpr (std::same_as<M, bool>)
	{
		if (value.Type != ETagType::Bool)
		{
			return false;
		}
		Out = value.AsBool();
	}
	else if constexpr (typed_query::CTagNumber<M>)
	{
		if (value.Type == ETagType::Int64)
		{
			Out = static_cast<M>(value.AsInt64());
		}
		else if (value.Type == ETagType::Double)
		{
			Out = static_cast<M>(value.AsDouble());
		}
		else
		{
			return false;
		}
	}
	else if constexpr (std::is_enum_v<M>)
	{
		if (value.Type != ETagType::Enum)
		{
			return false;
		}
		Out = static_cast<M>(static_cast<std::underlying_type_t<M>>(value.Bits));
	}
	else if constexpr (std::same_as<M, FString>)
	{
		if (value.Type != ETagType::Name && value.Type != ETagType::String)
		{
			return false;
		}
		Out = value.Text;
	}
	else
	{
		if (value.Type != ETagType::AssetRef)
		{
			return false;
		}
		Out.Id = SAssetId64 { value.Bits };
	}
	return true;
}
}
