#pragma once

#include <bit>
#include <span>
#include <type_traits>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetRef.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Containers/String.h"
#include "Reflect/TypeDesc.h"


namespace frt::reflect
{
struct STypeInfo;
}


/**
 * Data tables at run time (AssetManager-Design §8.13; M6 piece H6): CDataTable, the untyped payload of frt.DataTable, and
 * TDataTable<TRow>, its zero-cost typed view.
 *
 * A loaded table's rows are one contiguous TRow[] (key order, stride sizeof(TRow)) inside a CAssetHeap block the payload
 * owns: POD rows whose LayoutHash matches point into the decoded Header chunk (load in place); other rows were
 * constructed once, on a worker for a bWorkerConstructible row type, else in Finalize on the main thread (CDataTableType,
 * Assets/Types/DataTableType.h). Its lookups read the cooked arrays the DataTable builder wrote (CookedContainer.h): the
 * sorted (RowId, Index) array (FindById: a binary search), the pinned-alias array (FindByKey's and FindByRowRef's second
 * look), the key
 * strings (always kept in M6, decision 33) and the meta::RuntimeIndex arrays (FindAll: an equal_range).
 *
 * The out-of-line rule (decision 2): every CDataTable member is exported and out of line, so TDataTable's inline code
 * compiles no layout of CDataTable into a game module, and M8-M12 may change it without an ABI bump. A table payload is
 * shared and const: game code sees `const TDataTable<TRow>*` through TAssetPtr<TDataTable<TRow>>, which checks the
 * table's row type when the handle is made (decision 51, detail::TRefTypeIds below). Pointers into a table are valid
 * while a handle (or the owner's private ref) holds it, until the next full Pump (§8.3).
 *
 * Any thread holding the table may read it. An empty CDataTable of a row type is the Loading and Failed placeholder of
 * every table of that row type (decision 23): it has no rows, so every lookup answers null or empty.
 */
namespace frt::assets
{
class CDataTableType;


class FRT_CORE_API CDataTable
{
public:
	// An empty table of RowType (decision 23's placeholder; InvalidTypeId: of no row type).
	explicit CDataTable (reflect::TypeId RowType = reflect::InvalidTypeId) noexcept;
	~CDataTable ();
	CDataTable (const CDataTable&) = delete;
	CDataTable& operator= (const CDataTable&) = delete;

	// The row type, as the type registry keeps it (its STypeInfo survives module reloads, unlike a descriptor, §6.4); a
	// table of no row type answers an empty STypeInfo.
	[[nodiscard]] const reflect::STypeInfo& GetRowType () const noexcept;
	[[nodiscard]] reflect::TypeId GetRowTypeId () const noexcept;
	[[nodiscard]] uint32 GetCount () const noexcept;
	// The row at Index in key order; null outside [0, GetCount()).
	[[nodiscard]] const void* GetRow (uint32 Index) const noexcept;
	// Binary search over the sorted (RowId, Index) array; null when no row has RowId.
	[[nodiscard]] const void* FindById (uint64 RowId) const noexcept;
	// The row of Key, byte for byte: the row its hash, MakeSubId("row:" + Key) (§4.3), names when that row has the key, else
	// the pinned-alias array's (a row whose `$id` pin is its RowId). When no row has the key, the row whose RowId is the
	// key's hash: a renamed row's pin keeps the id of its former key, so the former key still finds it. The catalogs' rule
	// too (ICatalog::ResolveRow, FindTableRowRedirected).
	[[nodiscard]] const void* FindByKey (FStringView Key) const noexcept;
	/**
	 * A row reference's row (TRowRef::Get; §4.4's resolution order, "row through id if present, else XXH3 of the key, then
	 * pins"): FindById, then the pinned-alias array, so a reference that names a pinned row by its key alone (its RowId the
	 * key's hash, no `id`) still finds it. Null when neither has RowId.
	 */
	[[nodiscard]] const void* FindByRowRef (uint64 RowId) const noexcept;
	// The key of the row at Index (always kept in M6, decision 33); empty outside the table.
	[[nodiscard]] FStringView GetKey (uint32 Index) const noexcept;
	/**
	 * The rows whose meta::RuntimeIndex field number RuntimeIndex (its place among the row type's RuntimeIndex fields, base
	 * fields first) equals Value, as row indices in ascending order: an equal_range over the field's sorted array. Value
	 * is as gathering encodes a tag (an integer as Int64, a float as Double, an enum as Enum, Bool, a string as String or
	 * Name); empty for another kind, an unknown index or a field kind the index does not cover.
	 */
	[[nodiscard]] std::span<const uint32> FindAll (uint32 RuntimeIndex, const STagValue& Value) const noexcept;

	// For TDataTable: the first row (rows are contiguous) and the distance between two rows in bytes.
	[[nodiscard]] const void* GetRowData () const noexcept;
	[[nodiscard]] uint32 GetRowStride () const noexcept;
	// For TDataTable::FindAll: the RuntimeIndex number of the row type's field at Offset of Size bytes; -1 when that field
	// is no RuntimeIndex field.
	[[nodiscard]] int32 FindRuntimeIndex (uint32 Offset, uint32 Size) const noexcept;
	// The bytes the table holds in CAssetHeap blocks (the CpuData pool's charge, its reload cost).
	[[nodiscard]] uint64 GetResidentBytes () const noexcept;

private:
	friend class CDataTableType;

	// The row the pinned-alias array names under KeyHash (a key's MakeSubId("row:" + key)): the first whose key is Key, or
	// the first at all when Key is empty; null when none.
	[[nodiscard]] const void* FindPinned (uint64 KeyHash, FStringView Key) const noexcept;

	reflect::TypeId RowType = reflect::InvalidTypeId;
	uint32 Count = 0u;
	uint32 Stride = 0u;
	uint32 Constructed = 0u;   // rows built so far (Finalize's progress); Count once published
	bool bInPlace = false;     // the rows point into the Header chunk: nothing to destroy
	const uint8* Rows = nullptr;
	std::span<const uint8> Payload;   // the table payload inside HeaderBlock
	uint32 RowsOffset = 0u;           // the cooked rows' offset table (rows not in place: what Finalize builds rows from)
	uint32 IdsOffset = 0u;
	uint32 PinnedOffset = 0u;
	uint32 PinnedCount = 0u;
	uint32 KeysOffset = 0u;
	uint32 IndexOffset = 0u;
	uint32 IndexCount = 0u;
	SAssetHeapBlock HeaderBlock;   // the decoded Header chunk: the arrays, the keys, in-place rows
	SAssetHeapBlock RowsBlock;     // constructed rows
	SAssetHeapBlock Self;          // the block this object lives in (a loaded table; empty for a placeholder)
	void* Finalizing = nullptr;    // CDataTableType's state while Finalize continues
};


template <typename TRow>
class TDataTable final : public CDataTable
{
public:
	// Never constructed: the view of a CDataTable payload whose row type is TRow (TAssetPtr checked it).
	TDataTable () = delete;
	TDataTable (const TDataTable&) = delete;

	[[nodiscard]] const TRow* Find (FStringView Key) const noexcept { return static_cast<const TRow*>(FindByKey(Key)); }
	[[nodiscard]] const TRow* Find (uint64 RowId) const noexcept { return static_cast<const TRow*>(FindById(RowId)); }

	// Contiguous, key order, stride sizeof(TRow).
	[[nodiscard]] std::span<const TRow> GetRows () const noexcept
	{
		return std::span<const TRow>(static_cast<const TRow*>(GetRowData()), GetCount());
	}

	[[nodiscard]] const TRow* GetRow (uint32 Index) const noexcept
	{
		return static_cast<const TRow*>(CDataTable::GetRow(Index));
	}

	// The rows whose meta::RuntimeIndex field Field equals Value (row indices, ascending); empty when Field is no
	// RuntimeIndex field (§8.13: `LootTable->FindAll(&SLootRow::Biome, EBiome::Desert)`).
	template <typename M>
	[[nodiscard]] std::span<const uint32> FindAll (M TRow::* Field, const M& Value) const noexcept
	{
		alignas(TRow) unsigned char storage[sizeof(TRow)];
		const TRow* object = reinterpret_cast<const TRow*>(storage);
		const uint32 offset = static_cast<uint32>(reinterpret_cast<const unsigned char*>(&(object->*Field)) - storage);
		const int32 index = FindRuntimeIndex(offset, static_cast<uint32>(sizeof(M)));
		return index >= 0
			? CDataTable::FindAll(static_cast<uint32>(index), MakeValue(Value))
			: std::span<const uint32>();
	}

private:
	template <typename M>
	[[nodiscard]] static STagValue MakeValue (const M& Value)
	{
		STagValue value;
		if constexpr (std::is_same_v<M, bool>)
		{
			value.Type = ETagType::Bool;
			value.Bits = Value ? 1u : 0u;
		}
		else if constexpr (std::is_enum_v<M>)
		{
			using TUnderlying = std::underlying_type_t<M>;
			value.Type = ETagType::Enum;
			value.Bits = std::is_signed_v<TUnderlying>
				? static_cast<uint64>(static_cast<int64>(static_cast<TUnderlying>(Value)))
				: static_cast<uint64>(static_cast<TUnderlying>(Value));
		}
		else if constexpr (std::is_floating_point_v<M>)
		{
			const double number = static_cast<double>(Value);
			value.Type = ETagType::Double;
			value.Bits = std::bit_cast<uint64>(number);
		}
		else if constexpr (std::is_integral_v<M>)
		{
			value.Type = ETagType::Int64;
			value.Bits = static_cast<uint64>(Value);
		}
		else if constexpr (std::is_same_v<M, FString>)
		{
			value.Type = ETagType::String;
			value.Text = Value;
		}
		else
		{
			static_assert(
				std::is_same_v<M, bool>,
				"TDataTable::FindAll: a RuntimeIndex field is a number, an enum, bool or FString");
		}
		return value;
	}
};


namespace detail
{
// A table view checks frt.DataTable and its row type (decision 51), exactly: rows are stored by their own type.
template <typename TRow>
struct TRefTypeIds<TDataTable<TRow>>
{
	[[nodiscard]] static reflect::TypeId GetType () noexcept { return FindRefTypeId("frt.DataTable"); }

	[[nodiscard]] static reflect::TypeId GetRowType () noexcept
	{
		return FindRefTypeId(reflect::TTypeTraits<TRow>::Name);
	}
};
}
}


// A table view names frt.DataTable as a reference target and a handle type (TAssetRef<TDataTable<TRow>>).
template <typename TRow>
struct frt::reflect::TTypeTraits<frt::assets::TDataTable<TRow>>
{
	using ReflectedType = frt::assets::TDataTable<TRow>;
	static constexpr bool bDefined = true;
	static constexpr ::frt::FStringLiteral Name = ::frt::FStringLiteral("frt.DataTable");
};
