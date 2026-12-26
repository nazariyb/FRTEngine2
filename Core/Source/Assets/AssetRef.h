#pragma once

#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/SlotApi.h"
#include "Reflect/TypeDesc.h"


/**
 * The serialized reference kinds of reflected data (design §8.3, §6.3.3): fields of data assets, table rows and nested
 * structs that name another asset or a row by id. Their layout is final from M5 (module ABI v8, pinned by
 * Core-Test/Engine/GameModuleAbiTest.cpp): an asset reference is one SAssetId64 (8 bytes), a row reference the table's
 * SAssetId64 and the row's RowId (16 bytes, an SRowKey). M6 adds the load API (TryGet, Get, GetTable) as member
 * functions only, never a member (no layout change).
 *
 * Hard (TAssetRef, TRowRef): the target loads with its owner. Soft (TSoftAssetRef, TSoftRowRef): never loads implicitly.
 * In text a reference is `{ $asset, sub?, path }` or `{ $asset, row, id?, path }`; the tree-to-typed walker converts it
 * with MakeAssetId64 (§4.4). The target's reflected type name, which registration checks, comes from
 * reflect::TTypeTraits<T>::Name (FRT_DECLARE_TYPE).
 *
 * The load API (M6 decisions 2, 21, 22). Every function is an id lookup and so runs on the main thread only (asserted);
 * any thread may copy, destroy and Get() through a TAssetPtr it holds. All of it is inline over exported functions
 * (Assets/Runtime/SlotApi.h, and FindTableRow below): no inline code touches a slot column. A reference inside a payload
 * holds the canonical SAssetId64 (decision 22), so the slot table's id map finds it directly:
 * - TAssetRef::Get and TRowRef::Get resolve the target through the id map (detail::FindLoaded: Ready, Cached or
 *   Failed); the owner's private ref keeps a hard target resident, so for a Ready owner TAssetRef::Get returns the
 *   target's payload or, when the target failed, its Failed placeholder (§8.9). Null for a null reference, a target
 *   with no loaded slot, or a slot of another type (decision 51's check and LOAD001 line). A failed table's placeholder
 *   is an empty table (decision 23), so TRowRef::Get of a row in it is null; TRowRef::GetTable returns that table.
 * - TSoftAssetRef::TryGet returns a strong handle when the target is resident or soft-cached (detail::FindResident);
 *   never I/O or a build.
 * - TSoftRowRef::Get and GetTable return the row and the handle of a resident (Ready or Cached) table; a soft table is
 *   never loaded by them. Callers of GetTable include Assets/Types/DataTable.h, which defines TDataTable<TRow> and its
 *   handle type check.
 * Raw pointers are valid until the next full Pump (§8.3).
 */
namespace frt::assets
{
// The typed view of a table payload (§8.13; Assets/Types/DataTable.h, H6). Declared here for GetTable's return type.
template <typename TRow>
class TDataTable;


namespace detail
{
/**
 * Main thread: the row of RowId in the table slot Table (as FindResident or FindLoaded found it: a Failed table holds its
 * empty placeholder), or null when there is none - no such row, an invalid slot, a table whose row type is not RowType
 * (Debug asserts; otherwise one LOAD001 line per slot). Never loads. Defined with CDataTable (Assets/Types/DataTable.cpp).
 */
FRT_CORE_API const void* FindTableRow (HAsset Table, reflect::TypeId RowType, uint64 RowId) noexcept;
}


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

	// Main thread: the loaded target's payload or Failed placeholder (see the comment above), or null.
	[[nodiscard]] const T* Get () const noexcept
	{
		const HAsset slot = detail::FindLoaded(Id);
		if (!slot.IsValid()
			|| !detail::IsSlotOfType(slot, detail::TRefTypeIds<T>::GetType(), detail::TRefTypeIds<T>::GetRowType()))
		{
			return nullptr;
		}
		return static_cast<const T*>(detail::GetPayload(slot));
	}

	constexpr bool operator== (const TAssetRef&) const noexcept = default;
};


template <typename T>
struct TSoftAssetRef
{
	SAssetId64 Id;

	[[nodiscard]] constexpr bool IsNull () const noexcept { return !Id.IsValid(); }
	[[nodiscard]] static constexpr auto GetTargetTypeName () noexcept { return reflect::TTypeTraits<T>::Name; }

	// Main thread: a strong handle when the target is resident or soft-cached, else empty. No I/O, no build.
	[[nodiscard]] TAssetPtr<T> TryGet () const noexcept { return TAssetPtr<T>::FromSlot(detail::FindResident(Id)); }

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

	// Main thread: the row in the loaded table, or null when the row or the table is gone (or the table failed).
	[[nodiscard]] const TRow* Get () const noexcept
	{
		const HAsset table = detail::FindLoaded(Table);
		return static_cast<const TRow*>(detail::FindTableRow(table, detail::TRefTypeIds<TRow>::GetType(), RowId));
	}

	// Main thread: the loaded table's strong handle (a failed one's empty placeholder), or empty. Include
	// Assets/Types/DataTable.h to call it.
	[[nodiscard]] TAssetPtr<TDataTable<TRow>> GetTable () const noexcept
	{
		return TAssetPtr<TDataTable<TRow>>::FromSlot(detail::FindLoaded(Table));
	}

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

	// Main thread: the row when its table is resident or soft-cached, else null. Never loads the table.
	[[nodiscard]] const TRow* Get () const noexcept
	{
		const HAsset table = detail::FindResident(Table);
		return static_cast<const TRow*>(detail::FindTableRow(table, detail::TRefTypeIds<TRow>::GetType(), RowId));
	}

	// Main thread: the table's strong handle when resident or soft-cached, else empty. Include Assets/Types/DataTable.h.
	[[nodiscard]] TAssetPtr<TDataTable<TRow>> GetTable () const noexcept
	{
		return TAssetPtr<TDataTable<TRow>>::FromSlot(detail::FindResident(Table));
	}

	constexpr bool operator== (const TSoftRowRef&) const noexcept = default;
};
}
