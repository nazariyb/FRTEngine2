#include "Assets/Types/DataTableType.h"

#include <algorithm>
#include <map>
#include <memory>
#include <new>
#include <vector>

#include "Asserts.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Types/CookedContainer.h"
#include "Assets/Types/DataAssetType.h"
#include "Assets/Types/DataTable.h"
#include "Platform/Timestamp.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"


// frt.DataTable's loader (DataTableType.h).
namespace frt::assets
{
namespace
{
// SDecodeOutput::Values[0]'s bits.
constexpr uint64 DecodedInPlace = 1u << 0u;      // the rows are in the Header chunk (Blocks[0])
constexpr uint64 DecodedRowsBuilt = 1u << 1u;    // every row was constructed and read on the worker (Blocks[1])

// Finalize's state between two Continue steps.
struct SFinalizeState
{
	std::vector<SAssetId64> Imports;
};

EDecodeResult FailDecode (SDecodeOutput& Out, uint32 Code, FString Text)
{
	Out.ErrorCode = Code;
	Out.ErrorText = std::move(Text);
	return EDecodeResult::Failed;
}

// The cooked bytes of row Index of RowCount (rows not in place) behind the offset table at RowsOffset, of a payload
// ReadTablePayloadHeader checked once (Decode): O(1), so no Finalize step re-reads the payload.
std::span<const uint8> GetCookedRow (std::span<const uint8> Payload, uint32 RowsOffset, uint32 RowCount, uint32 Index) noexcept
{
	const uint64 base = RowsOffset + (static_cast<uint64>(RowCount) + 1u) * 4u;
	const uint64 begin = ReadCookedLe(Payload, RowsOffset + static_cast<uint64>(Index) * 4u, 4u);
	const uint64 end = ReadCookedLe(Payload, RowsOffset + (static_cast<uint64>(Index) + 1u) * 4u, 4u);
	return Payload.subspan(static_cast<size_t>(base + begin), static_cast<size_t>(end - begin));
}

bool IsRowTypeHashOf (const reflect::STypeInfo& Row, uint64 Hash) noexcept
{
	return detail::IsCookedTypeIdOf(Row, Hash);
}

// Destroys rows [0, Count) of the row block with the row type's code (when it is bound).
void DestroyRows (reflect::TypeId RowType, uint8* Rows, uint32 Stride, uint32 Count) noexcept
{
	const reflect::STypeInfo* const info = reflect::CTypeRegistry::Get().Get(RowType);
	if (Count == 0u || info == nullptr || !info->bBound || info->Desc == nullptr || info->Desc->Destruct == nullptr)
	{
		return;
	}
	for (uint32 i = 0u; i < Count; ++i)
	{
		info->Desc->Destruct(Rows + static_cast<size_t>(i) * Stride);
	}
}

// The engine-owned empty tables, by row type (main thread).
std::map<reflect::TypeId, std::unique_ptr<CDataTable>>& GetPlaceholders ()
{
	static std::map<reflect::TypeId, std::unique_ptr<CDataTable>> placeholders;
	return placeholders;
}
}


class CDataTableType final : public IAssetType
{
public:
	CDataTableType () noexcept
	{
		Info.Name = "frt.DataTable";
		Info.Role = EAssetRole::Primary;
		Info.PrimaryAlias = "DataTable";
		Info.TypeVersion = DataTableTypeVersion;
		Info.Runtime = this;
		Info.DocumentType = "frt.DataTable";
		Info.DocumentBuilder = "DataTable";
	}

	const SAssetTypeInfo& GetInfo () const override { return Info; }

	EDecodeResult Decode (const SDecodeInput& In, SDecodeOutput& Out) const override
	{
		if (In.Chunks.empty() || !In.Chunks[0].IsValid())
		{
			return FailDecode(Out, Load001, FString("the table has no header chunk"));
		}
		SCookedDataView view;
		STablePayloadHeader table;
		FString error;
		if (!ReadCookedDataChunk(In.Chunks[0].GetBytes(), view, &error) || !ReadTablePayloadHeader(view.Payload, table, &error))
		{
			return FailDecode(Out, Load001, std::move(error));
		}
		if (view.Header.TypeVersion != DataTableTypeVersion || view.Header.TypeId != GetCookedTypeId(reflect::core_types::DataTableName))
		{
			return FailDecode(Out, Load001, FString::Format("the header is not frt.DataTable's of layout version {}", DataTableTypeVersion));
		}
		if (view.Header.SchemaHash != table.SchemaHash || view.Header.LayoutHash != table.LayoutHash)
		{
			return FailDecode(Out, Load001, FString("the header's hashes disagree with the table's"));
		}
		const reflect::STypeInfo* const row = In.RowType != reflect::InvalidTypeId ? reflect::CTypeRegistry::Get().Get(In.RowType) : nullptr;
		if (row == nullptr)
		{
			if (table.RowCount != 0u)
			{
				return FailDecode(Out, Load001, FString("the table's rows have no registered row type"));
			}
		}
		else
		{
			if (row->Kind != reflect::EKind::Struct || !row->bFinalized || !IsRowTypeHashOf(*row, table.RowTypeHash))
			{
				return FailDecode(Out, Load001, FString::Format("the table's rows are not of {}", row->Name));
			}
			if (table.SchemaHash != GetCookedHashPrefix(row->Schema.SchemaHashCook))
			{
				return FailDecode(Out, Load001, FString::Format("the table was cooked for another schema of {} (rebuild it)", row->Name));
			}
		}
		for (uint32 i = 0u; i < table.RowCount + table.PinnedCount; ++i)
		{
			const uint64 at = i < table.RowCount ? table.IdsOffset + static_cast<uint64>(i) * TableIdEntryBytes
				: table.PinnedOffset + static_cast<uint64>(i - table.RowCount) * TableIdEntryBytes;
			if (ReadCookedLe(view.Payload, at + 8u, 4u) >= table.RowCount)
			{
				return FailDecode(Out, Load001, FString("the table's id arrays name a row outside it"));
			}
		}
		Out.Blocks.push_back(In.Chunks[0]);
		Out.Values[1] = view.ImportCount;
		Out.ResidentBytes = In.Chunks[0].GetSize();
		if (table.RowCount == 0u)
		{
			Out.Values[0] = DecodedRowsBuilt;
			return EDecodeResult::Ok;
		}
		CAssetHeap& heap = In.Heap != nullptr ? *In.Heap : CAssetHeap::Get();
		// The rows' block becomes the payload's: counted as a payload (of the slot's asset type and set).
		const SAssetHeapTag rowsTag { EAssetHeapClass::Payload, In.Tag.AssetType, In.Tag.LoadSet };
		if ((table.Flags & TableRowsInPlace) != 0u)
		{
			if (table.LayoutHash != GetCookedHashPrefix(row->Schema.LayoutHash) || table.RowStride != row->Size || table.RowAlignment != row->Alignment)
			{
				return FailDecode(Out, Load001, FString::Format("the table's rows were cooked for another memory layout of {} (rebuild it)", row->Name));
			}
			Out.Values[0] = DecodedInPlace;
			const uint8* const rows = view.Payload.data() + table.RowsOffset;
			if (reinterpret_cast<uintptr_t>(rows) % row->Alignment != 0u)
			{
				// A block aligned below the rows' alignment (the chunk's is the reader's choice): one copy, still no row built.
				SAssetHeapBlock copy = heap.Allocate(static_cast<uint64>(table.RowCount) * row->Size, CookedPayloadAlignment, rowsTag);
				if (!copy.IsValid())
				{
					return FailDecode(Out, Load001, FString::Format("no memory for {} rows of {}", table.RowCount, row->Name));
				}
				std::copy_n(rows, static_cast<size_t>(table.RowCount) * row->Size, static_cast<uint8*>(copy.GetData()));
				Out.ResidentBytes += copy.GetSize();
				Out.Blocks.push_back(std::move(copy));
			}
			return EDecodeResult::Ok;
		}
		SAssetHeapBlock rows = heap.Allocate(static_cast<uint64>(table.RowCount) * row->Size, row->Alignment < 16u ? 16u : row->Alignment, rowsTag);
		if (!rows.IsValid())
		{
			return FailDecode(Out, Load001, FString::Format("no memory for {} rows of {}", table.RowCount, row->Name));
		}
		Out.ResidentBytes += rows.GetSize();
		if (row->bWorkerConstructible && !row->bHasRefs && row->bBound && row->Desc != nullptr && row->Desc->Construct != nullptr)
		{
			uint8* const data = static_cast<uint8*>(rows.GetData());
			for (uint32 i = 0u; i < table.RowCount; ++i)
			{
				void* const object = data + static_cast<size_t>(i) * row->Size;
				row->Desc->Construct(object);
				const std::span<const uint8> bytes = GetCookedRow(view.Payload, table.RowsOffset, table.RowCount, i);
				if (reflect::ReadCooked(row->Id, bytes, object, {}) != bytes.size())
				{
					DestroyRows(row->Id, data, row->Size, i + 1u);
					Out.Blocks.clear();
					return FailDecode(Out, Load004, FString::Format("row {} of the table does not read as {} (an import index outside its table, or "
						"bytes the type cannot take)", i, row->Name));
				}
			}
			Out.Values[0] = DecodedRowsBuilt;
		}
		Out.Blocks.push_back(std::move(rows));
		return EDecodeResult::Ok;
	}

	EFinalizeResult Finalize (SFinalizeContext& Context, SDecodeOutput&& In, void*& InOutPayload) const override
	{
		CDataTable* table = static_cast<CDataTable*>(InOutPayload);
		if (table == nullptr)
		{
			table = MakeTable(Context, In);
			if (table == nullptr)
			{
				return EFinalizeResult::Failed;
			}
			InOutPayload = table;
		}
		if (table->Constructed == table->Count)
		{
			return EFinalizeResult::Done;
		}

		const reflect::STypeInfo* const row = reflect::CTypeRegistry::Get().Get(table->RowType);
		if (row == nullptr || !row->bBound || row->Desc == nullptr || row->Desc->Construct == nullptr)
		{
			return FailTable(Context, table, InOutPayload, Load001, FString::Format("the table's row type {} cannot be constructed",
				row != nullptr ? row->Name : FStringView("(unregistered)")));
		}
		const SFinalizeState& state = *static_cast<const SFinalizeState*>(table->Finalizing);
		uint8* const rows = static_cast<uint8*>(table->RowsBlock.GetData());
		const uint32 stepEnd = Context.bDeterministic ? std::min(table->Count, table->Constructed + TableRowsPerStep) : table->Count;
		uint32 built = 0u;
		while (table->Constructed < stepEnd)
		{
			const uint32 index = table->Constructed;
			void* const object = rows + static_cast<size_t>(index) * table->Stride;
			row->Desc->Construct(object);
			++table->Constructed;
			const std::span<const uint8> bytes = GetCookedRow(table->Payload, table->RowsOffset, table->Count, index);
			if (reflect::ReadCooked(row->Id, bytes, object, state.Imports) != bytes.size())
			{
				return FailTable(Context, table, InOutPayload, Load004, FString::Format("row '{}' of the table does not read as {} (an import index "
					"outside its table of {}, or bytes the type cannot take)", table->GetKey(index), row->Name, state.Imports.size()));
			}
			++built;
			if (!Context.bDeterministic && Context.DeadlineSeconds > 0.0 && built >= TableMinRowsPerStep && built % TableMinRowsPerStep == 0u
				&& platform::TimestampToSeconds(platform::ReadTimestamp()) >= Context.DeadlineSeconds)
			{
				break;
			}
		}
		if (table->Constructed < table->Count)
		{
			return EFinalizeResult::Continue;
		}
		delete static_cast<SFinalizeState*>(table->Finalizing);
		table->Finalizing = nullptr;
		return EFinalizeResult::Done;
	}

	void Unload (void* Payload, SUnloadContext& /*Context*/) const override
	{
		if (Payload != nullptr)
		{
			Destroy(static_cast<CDataTable*>(Payload));
		}
	}

	const void* GetPlaceholder (EPlaceholder /*Kind*/, reflect::TypeId /*Type*/, reflect::TypeId RowType) const override
	{
		std::unique_ptr<CDataTable>& table = GetPlaceholders()[RowType];
		if (table == nullptr)
		{
			table = std::make_unique<CDataTable>(RowType);
		}
		return table.get();
	}

	IResidencyPool* GetPool () const override { return GetDataTypesPool(); }

	uint64 GetReloadCost (const void* Payload) const override
	{
		return Payload != nullptr ? static_cast<const CDataTable*>(Payload)->GetResidentBytes() : 0u;
	}

private:
	// The table object, in a block of its own, over the decode output; null (Context's error set) when it cannot be made.
	static CDataTable* MakeTable (SFinalizeContext& Context, SDecodeOutput& In)
	{
		SCookedDataView view;
		STablePayloadHeader header;
		if (In.Blocks.empty() || !ReadCookedDataChunk(In.Blocks[0].GetBytes(), view) || !ReadTablePayloadHeader(view.Payload, header))
		{
			Context.ErrorCode = Load001;
			Context.ErrorText = FString("the decoded table is gone");
			return nullptr;
		}
		const SAssetHeapTag tag { EAssetHeapClass::Payload, static_cast<uint16>(Context.AssetType), 0u };
		SAssetHeapBlock block = CAssetHeap::Get().Allocate(sizeof(CDataTable), alignof(CDataTable) < 16u ? 16u : alignof(CDataTable), tag);
		if (!block.IsValid())
		{
			Context.ErrorCode = Load001;
			Context.ErrorText = FString("no memory for the table");
			return nullptr;
		}
		CDataTable* const table = new (block.GetData()) CDataTable(Context.RowType);
		table->Self = std::move(block);
		table->HeaderBlock = std::move(In.Blocks[0]);
		table->Payload = view.Payload;
		table->Count = header.RowCount;
		table->RowsOffset = header.RowsOffset;
		table->IdsOffset = header.IdsOffset;
		table->PinnedOffset = header.PinnedOffset;
		table->PinnedCount = header.PinnedCount;
		table->KeysOffset = header.KeysOffset;
		table->IndexOffset = header.IndexOffset;
		table->IndexCount = header.IndexCount;
		const uint64 decoded = In.Values[0];
		if ((decoded & DecodedInPlace) != 0u)
		{
			table->bInPlace = true;
			table->Stride = header.RowStride;
			table->Constructed = table->Count;
			if (In.Blocks.size() > 1u)
			{
				table->RowsBlock = std::move(In.Blocks[1]);   // the aligned copy Decode made
				table->Rows = static_cast<const uint8*>(table->RowsBlock.GetData());
			}
			else
			{
				table->Rows = view.Payload.data() + header.RowsOffset;
			}
			return table;
		}
		const reflect::STypeInfo* const row = reflect::CTypeRegistry::Get().Get(Context.RowType);
		table->Stride = row != nullptr ? row->Size : 0u;
		if (In.Blocks.size() > 1u)
		{
			table->RowsBlock = std::move(In.Blocks[1]);
			table->Rows = static_cast<const uint8*>(table->RowsBlock.GetData());
		}
		if ((decoded & DecodedRowsBuilt) != 0u)
		{
			table->Constructed = table->Count;
			return table;
		}
		auto state = std::make_unique<SFinalizeState>();
		detail::ResolveCookedImports(Context, view, state->Imports);
		table->Finalizing = state.release();
		return table;
	}

	static EFinalizeResult FailTable (SFinalizeContext& Context, CDataTable* Table, void*& InOutPayload, uint32 Code, FString Text)
	{
		Destroy(Table);
		InOutPayload = nullptr;
		Context.ErrorCode = Code;
		Context.ErrorText = std::move(Text);
		return EFinalizeResult::Failed;
	}

	static void Destroy (CDataTable* Table) noexcept
	{
		if (!Table->bInPlace && Table->RowsBlock.IsValid())
		{
			DestroyRows(Table->RowType, static_cast<uint8*>(Table->RowsBlock.GetData()), Table->Stride, Table->Constructed);
		}
		delete static_cast<SFinalizeState*>(Table->Finalizing);
		Table->Finalizing = nullptr;
		SAssetHeapBlock self = std::move(Table->Self);
		Table->~CDataTable();
		self.Reset();
	}

	SAssetTypeInfo Info;
};


const IAssetType& GetDataTableType () noexcept
{
	static const CDataTableType type;
	return type;
}

uint32 ReleaseTablePlaceholders (bool bUnboundOnly)
{
	auto& placeholders = GetPlaceholders();
	uint32 freed = 0u;
	for (auto it = placeholders.begin(); it != placeholders.end();)
	{
		// At the barrier the table of no row type stays with the bound ones: it belongs to no image, so step 5 points no
		// slot away from it (an empty table whose entry names no row type serves it while Loading or Failed).
		const bool bKept = it->first == reflect::InvalidTypeId || reflect::CTypeRegistry::Get().IsBound(it->first);
		if (!bUnboundOnly || !bKept)
		{
			it = placeholders.erase(it);
			++freed;
		}
		else
		{
			++it;
		}
	}
	return freed;
}

uint32 GetTablePlaceholderCount () noexcept
{
	return static_cast<uint32>(GetPlaceholders().size());
}
}
