#pragma once

#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Reflect/TypeDesc.h"


/**
 * The serialized reference kinds of reflected data (design §8.3, §6.3.3): fields of data assets, table rows and nested
 * structs that name another asset or a row by id. Their layout is final from M5 (module ABI v8, pinned by
 * Core-Test/Engine/GameModuleAbiTest.cpp): an asset reference is one SAssetId64 (8 bytes), a row reference the table's
 * SAssetId64 and the row's RowId (16 bytes, an SRowKey). M6 adds the load API (TryGet, Get, GetTable) as member
 * functions only, never a member.
 *
 * Hard (TAssetRef, TRowRef): the target loads with its owner. Soft (TSoftAssetRef, TSoftRowRef): never loads implicitly.
 * In text a reference is `{ $asset, sub?, path }` or `{ $asset, row, id?, path }`; the tree-to-typed walker converts it
 * with MakeAssetId64 (§4.4). The target's reflected type name, which registration checks, comes from
 * reflect::TTypeTraits<T>::Name (FRT_DECLARE_TYPE).
 */
namespace frt::assets
{
// A row of a table, for saves and network messages: the table's 64-bit id and the row's stable RowId (§4.3).
struct SRowKey
{
	SAssetId64 Table;
	uint64 RowId = 0u;

	[[nodiscard]] constexpr bool IsNull () const noexcept { return !Table.IsValid(); }

	constexpr bool operator== (const SRowKey&) const noexcept = default;
};

template <typename T>
struct TAssetRef
{
	SAssetId64 Id;

	[[nodiscard]] constexpr bool IsNull () const noexcept { return !Id.IsValid(); }
	[[nodiscard]] static constexpr auto GetTargetTypeName () noexcept { return reflect::TTypeTraits<T>::Name; }

	constexpr bool operator== (const TAssetRef&) const noexcept = default;
};

template <typename T>
struct TSoftAssetRef
{
	SAssetId64 Id;

	[[nodiscard]] constexpr bool IsNull () const noexcept { return !Id.IsValid(); }
	[[nodiscard]] static constexpr auto GetTargetTypeName () noexcept { return reflect::TTypeTraits<T>::Name; }

	constexpr bool operator== (const TSoftAssetRef&) const noexcept = default;
};

template <typename TRow>
struct TRowRef
{
	SAssetId64 Table;
	uint64 RowId = 0u;

	[[nodiscard]] constexpr bool IsNull () const noexcept { return !Table.IsValid(); }
	[[nodiscard]] constexpr SRowKey GetKey () const noexcept { return SRowKey { Table, RowId }; }
	[[nodiscard]] static constexpr auto GetTargetTypeName () noexcept { return reflect::TTypeTraits<TRow>::Name; }

	constexpr bool operator== (const TRowRef&) const noexcept = default;
};

template <typename TRow>
struct TSoftRowRef
{
	SAssetId64 Table;
	uint64 RowId = 0u;

	[[nodiscard]] constexpr bool IsNull () const noexcept { return !Table.IsValid(); }
	[[nodiscard]] constexpr SRowKey GetKey () const noexcept { return SRowKey { Table, RowId }; }
	[[nodiscard]] static constexpr auto GetTargetTypeName () noexcept { return reflect::TTypeTraits<TRow>::Name; }

	constexpr bool operator== (const TSoftRowRef&) const noexcept = default;
};
}
