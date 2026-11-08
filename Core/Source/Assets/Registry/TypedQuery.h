#pragma once

#include <concepts>

#include "Assets/Registry/AssetQuery.h"
#include "Assets/Registry/RegistryView.h"


/**
 * The typed C++ query API (design §5.7, M5) lives in AssetQuery.h (SAssetQuery::OfType<T>(), Where(&T::Field, Op,
 * Value), typed_query's helpers and its rules) and RegistryView.h (CRegistryView::GetTag(Record, &T::Field, Out)),
 * next to their declarations, so a caller that includes either header can call them. This header keeps what tests use
 * to pin which calls compile.
 */
namespace frt::assets::typed_query
{
// Whether Where(Field, Op, Value) compiles: for static_assert(!CanWhere<...>) in tests. TRecord: as Where's.
template <typename T, typename M, typename V, typename TRecord = void>
concept CanWhere = requires (SAssetQuery Query, M T::* Field, const V& Value)
{
	Query.template Where<TRecord>(Field, ECompare::Eq, Value);
};
}
