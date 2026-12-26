#include "Assets/Types/DataTable.h"

#include <algorithm>
#include <bit>

#include "Asserts.h"
#include "Assets/AssetId.h"
#include "Assets/Types/CookedContainer.h"
#include "Reflect/TypeRegistry.h"


// CDataTable (DataTable.h) and the table row lookup behind TRowRef::Get (Assets/AssetRef.h).
namespace frt::assets
{
namespace
{
const reflect::STypeInfo& GetEmptyTypeInfo () noexcept
{
	static const reflect::STypeInfo empty {};
	return empty;
}
}


CDataTable::CDataTable (reflect::TypeId InRowType) noexcept
	: RowType(InRowType)
{}

CDataTable::~CDataTable () = default;

const reflect::STypeInfo& CDataTable::GetRowType () const noexcept
{
	const reflect::STypeInfo* const info =
		RowType != reflect::InvalidTypeId ? reflect::CTypeRegistry::Get().Get(RowType) : nullptr;
	return info != nullptr ? *info : GetEmptyTypeInfo();
}

reflect::TypeId CDataTable::GetRowTypeId () const noexcept
{
	return RowType;
}

uint32 CDataTable::GetCount () const noexcept
{
	return Count;
}

const void* CDataTable::GetRow (uint32 Index) const noexcept
{
	return Index < Count && Rows != nullptr ? Rows + static_cast<size_t>(Index) * Stride : nullptr;
}

const void* CDataTable::FindById (uint64 RowId) const noexcept
{
	uint32 low = 0u;
	uint32 high = Count;
	while (low < high)
	{
		const uint32 middle = low + (high - low) / 2u;
		const uint64 id = ReadCookedLe(Payload, IdsOffset + static_cast<uint64>(middle) * TableIdEntryBytes, 8u);
		if (id < RowId)
		{
			low = middle + 1u;
		}
		else
		{
			high = middle;
		}
	}
	if (low < Count && ReadCookedLe(Payload, IdsOffset + static_cast<uint64>(low) * TableIdEntryBytes, 8u) == RowId)
	{
		return GetRow(static_cast<uint32>(
			ReadCookedLe(Payload, IdsOffset + static_cast<uint64>(low) * TableIdEntryBytes + 8u, 4u)));
	}
	return nullptr;
}

const void* CDataTable::FindByKey (FStringView Key) const noexcept
{
	if (Count == 0u || Key.IsEmpty())
	{
		return nullptr;
	}
	FString label("row:");
	label += Key;
	const uint64 hash = MakeSubId(label.View());
	// A pinned row's RowId is its pin: its key's hash then names it only through the pinned-alias array. A row found by
	// the hash is checked against its key, because a pin may equal another key's hash.
	const void* const hashed = FindById(hash);
	if (hashed != nullptr)
	{
		const uint32 index = static_cast<uint32>((static_cast<const uint8*>(hashed) - Rows) / Stride);
		if (GetKey(index) == Key)
		{
			return hashed;
		}
	}
	// A row with this very key wins; then the row that had it before its rename, whose pin is this key's hash.
	const void* const pinned = FindPinned(hash, Key);
	return pinned != nullptr ? pinned : hashed;
}

const void* CDataTable::FindByRowRef (uint64 RowId) const noexcept
{
	if (const void* const row = FindById(RowId))
	{
		return row;   // the id wins (a pin, or an unpinned row's key hash)
	}
	return FindPinned(RowId, FStringView());
}

const void* CDataTable::FindPinned (uint64 KeyHash, FStringView Key) const noexcept
{
	uint32 low = 0u;
	uint32 high = PinnedCount;
	while (low < high)
	{
		const uint32 middle = low + (high - low) / 2u;
		if (ReadCookedLe(Payload, PinnedOffset + static_cast<uint64>(middle) * TableIdEntryBytes, 8u) < KeyHash)
		{
			low = middle + 1u;
		}
		else
		{
			high = middle;
		}
	}
	for (; low < PinnedCount
		&& ReadCookedLe(Payload, PinnedOffset + static_cast<uint64>(low) * TableIdEntryBytes, 8u) == KeyHash;
		++low)
	{
		const uint32 index = static_cast<uint32>(
			ReadCookedLe(Payload, PinnedOffset + static_cast<uint64>(low) * TableIdEntryBytes + 8u, 4u));
		if (Key.IsEmpty() || GetKey(index) == Key)
		{
			return GetRow(index);
		}
	}
	return nullptr;
}

FStringView CDataTable::GetKey (uint32 Index) const noexcept
{
	if (Index >= Count)
	{
		return FStringView();
	}
	const uint64 base = KeysOffset + (static_cast<uint64>(Count) + 1u) * 4u;
	const uint64 begin = ReadCookedLe(Payload, KeysOffset + static_cast<uint64>(Index) * 4u, 4u);
	const uint64 end = ReadCookedLe(Payload, KeysOffset + (static_cast<uint64>(Index) + 1u) * 4u, 4u);
	return FStringView(reinterpret_cast<const char*>(Payload.data() + base + begin), static_cast<uint32>(end - begin));
}

std::span<const uint32> CDataTable::FindAll (uint32 RuntimeIndex, const STagValue& Value) const noexcept
{
	if (Count == 0u || RuntimeIndex >= IndexCount)
	{
		return {};
	}
	const uint64 entry = IndexOffset + static_cast<uint64>(RuntimeIndex) * TableIndexEntryBytes;
	const ETableIndexKind kind = static_cast<ETableIndexKind>(ReadCookedLe(Payload, entry + 4u, 4u));
	const uint64 keys = ReadCookedLe(Payload, entry + 8u, 4u);
	const uint64 order = ReadCookedLe(Payload, entry + 12u, 4u);
	const auto keyAt = [&] (uint32 Index) { return ReadCookedLe(Payload, keys + static_cast<uint64>(Index) * 8u, 8u); };

	// The value as the field's sort key, or its text; a value of another kind finds nothing.
	uint64 wanted = 0u;
	FStringView text;
	switch (kind)
	{
		case ETableIndexKind::Signed:
		case ETableIndexKind::Unsigned:
			if (Value.Type != ETagType::Int64 && Value.Type != ETagType::Enum && Value.Type != ETagType::Bool)
			{
				return {};
			}
			wanted = MakeTableIndexKey(kind, Value.Bits);
			break;
		case ETableIndexKind::Float:
		{
			double number = 0.0;
			if (Value.Type == ETagType::Double)
			{
				number = std::bit_cast<double>(Value.Bits);
			}
			else if (Value.Type == ETagType::Int64)
			{
				number = static_cast<double>(static_cast<int64>(Value.Bits));
			}
			else
			{
				return {};
			}
			wanted = MakeTableIndexKey(kind, number == 0.0 ? 0u : std::bit_cast<uint64>(number));
			break;
		}
		case ETableIndexKind::String:
			if (Value.Type != ETagType::String && Value.Type != ETagType::Name)
			{
				return {};
			}
			text = Value.Text.View();
			break;
		default: return {};
	}
	const auto compare = [&] (uint32 Index) -> int32
	{
		const uint64 key = keyAt(Index);
		if (kind == ETableIndexKind::String)
		{
			const FStringView at(
				reinterpret_cast<const char*>(Payload.data() + (key & 0xFFFFFFFFull)), static_cast<uint32>(key >> 32u));
			const auto ordering = at <=> text;
			return ordering < 0 ? -1 : ordering > 0 ? 1 : 0;
		}
		return key < wanted ? -1 : key > wanted ? 1 : 0;
	};
	uint32 low = 0u;
	uint32 high = Count;
	while (low < high)
	{
		const uint32 middle = low + (high - low) / 2u;
		if (compare(middle) < 0)
		{
			low = middle + 1u;
		}
		else
		{
			high = middle;
		}
	}
	uint32 end = low;
	uint32 top = Count;
	while (end < top)
	{
		const uint32 middle = end + (top - end) / 2u;
		if (compare(middle) <= 0)
		{
			end = middle + 1u;
		}
		else
		{
			top = middle;
		}
	}
	if (end == low)
	{
		return {};
	}
	return std::span<const uint32>(reinterpret_cast<const uint32*>(Payload.data() + order) + low, end - low);
}

const void* CDataTable::GetRowData () const noexcept
{
	return Count != 0u ? Rows : nullptr;
}

uint32 CDataTable::GetRowStride () const noexcept
{
	return Stride;
}

int32 CDataTable::FindRuntimeIndex (uint32 Offset, uint32 Size) const noexcept
{
	int32 found = -1;
	ForEachRuntimeIndexField(
		reflect::CTypeRegistry::Get(), RowType, [&] (const reflect::SFieldInfo& Field, uint32 Number) -> bool
	{
		if (Field.Offset == Offset && Field.Size == Size)
		{
			found = static_cast<int32>(Number);
			return false;
		}
		return true;
	});
	return found;
}

uint64 CDataTable::GetResidentBytes () const noexcept
{
	return HeaderBlock.GetSize() + RowsBlock.GetSize() + Self.GetSize();
}


namespace detail
{
const void* FindTableRow (HAsset Table, reflect::TypeId RowType, uint64 RowId) noexcept
{
	if (!Table.IsValid() || !IsSlotOfType(Table, reflect::core_types::Get().DataTable, RowType))
	{
		return nullptr;
	}
	const CDataTable* const table = static_cast<const CDataTable*>(GetPayload(Table));
	return table != nullptr ? table->FindByRowRef(RowId) : nullptr;
}
}
}
