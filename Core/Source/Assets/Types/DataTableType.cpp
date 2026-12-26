#include "Assets/Types/DataTableType.h"

#include <algorithm>
#include <map>
#include <memory>
#include <new>
#include <utility>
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
std::span<const uint8> GetCookedRow (
	std::span<const uint8> Payload,
	uint32 RowsOffset,
	uint32 RowCount,
	uint32 Index) noexcept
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

	virtual const SAssetTypeInfo& GetInfo () const override { return Info; }

	virtual EDecodeResult Decode (const SDecodeInput& In, SDecodeOutput& Out) const override
	{
		if (In.Chunks.empty() || !In.Chunks[0].IsValid())
		{
			return FailDecode(Out, Load001, FString("the table has no header chunk"));
		}
		SCookedDataView view;
		STablePayloadHeader table;
		FString error;
		if (!ReadCookedDataChunk(In.Chunks[0].GetBytes(), view, &error)
			|| !ReadTablePayloadHeader(view.Payload, table, &error))
		{
			return FailDecode(Out, Load001, std::move(error));
		}
		if (view.Header.TypeVersion != DataTableTypeVersion
			|| view.Header.TypeId != GetCookedTypeId(reflect::core_types::DataTableName))
		{
			return FailDecode(
				Out, Load001,
				FString::Format("the header is not frt.DataTable's of layout version {}", DataTableTypeVersion));
		}
		if (view.Header.SchemaHash != table.SchemaHash || view.Header.LayoutHash != table.LayoutHash)
		{
			return FailDecode(Out, Load001, FString("the header's hashes disagree with the table's"));
		}
		const reflect::STypeInfo* const row =
			In.RowType != reflect::InvalidTypeId ? reflect::CTypeRegistry::Get().Get(In.RowType) : nullptr;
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
				return FailDecode(
					Out, Load001,
					FString::Format("the table was cooked for another schema of {} (rebuild it)", row->Name));
			}
		}
		for (uint32 i = 0u; i < table.RowCount + table.PinnedCount; ++i)
		{
			const uint64 at = i < table.RowCount
				? table.IdsOffset + static_cast<uint64>(i) * TableIdEntryBytes
				: table.PinnedOffset + static_cast<uint64>(i - table.RowCount) * TableIdEntryBytes;
			if (ReadCookedLe(view.Payload, at + 8u, 4u) >= table.RowCount)
			{
				return FailDecode(Out, Load001, FString("the table's id arrays name a row outside it"));
			}
		}
		// The table object, built here for every table (blocks and numbers only, no TLSF), in a block of its own that is
		// Blocks[0] (SDecodeOutput::WorkerPayload): Finalize adopts it, and a discarded decode output passed to Unload destroys
		// the rows built here. Its blocks become the payload's: counted as a payload (of the slot's asset type and set).
		CAssetHeap& heap = In.Heap != nullptr ? *In.Heap : CAssetHeap::Get();
		const SAssetHeapTag payloadTag { EAssetHeapClass::Payload, In.Tag.AssetType, In.Tag.LoadSet };
		SAssetHeapBlock self =
			heap.Allocate(sizeof(CDataTable), alignof(CDataTable) < 16u ? 16u : alignof(CDataTable), payloadTag);
		if (!self.IsValid())
		{
			return FailDecode(Out, Load001, FString("no memory for the table"));
		}
		CDataTable* const result = new (self.GetData()) CDataTable(In.RowType);
		result->HeaderBlock = In.Chunks[0];
		result->Payload = view.Payload;
		result->Count = table.RowCount;
		result->RowsOffset = table.RowsOffset;
		result->IdsOffset = table.IdsOffset;
		result->PinnedOffset = table.PinnedOffset;
		result->PinnedCount = table.PinnedCount;
		result->KeysOffset = table.KeysOffset;
		result->IndexOffset = table.IndexOffset;
		result->IndexCount = table.IndexCount;
		// A failure from here destroys the table (and the rows built so far); its block goes with self.
		const auto fail = [&] (uint32 Code, FString Text)
		{
			Destroy(result);
			return FailDecode(Out, Code, std::move(Text));
		};
		if (table.RowCount != 0u && (table.Flags & TableRowsInPlace) != 0u)
		{
			if (table.LayoutHash != GetCookedHashPrefix(row->Schema.LayoutHash) || table.RowStride != row->Size
				|| table.RowAlignment != row->Alignment)
			{
				return fail(
					Load001,
					FString::Format(
						"the table's rows were cooked for another memory layout of {} (rebuild it)", row->Name));
			}
			result->bInPlace = true;
			result->Stride = table.RowStride;
			result->Constructed = table.RowCount;
			result->Rows = view.Payload.data() + table.RowsOffset;
			if (reinterpret_cast<uintptr_t>(result->Rows) % row->Alignment != 0u)
			{
				// A block aligned below the rows' alignment (the chunk's is the reader's choice): one copy, still no row built.
				SAssetHeapBlock copy =
					heap.Allocate(static_cast<uint64>(table.RowCount) * row->Size, CookedPayloadAlignment, payloadTag);
				if (!copy.IsValid())
				{
					return fail(Load001, FString::Format("no memory for {} rows of {}", table.RowCount, row->Name));
				}
				std::copy_n(
					result->Rows, static_cast<size_t>(table.RowCount) * row->Size, static_cast<uint8*>(copy.GetData()));
				result->RowsBlock = std::move(copy);
				result->Rows = static_cast<const uint8*>(result->RowsBlock.GetData());
			}
		}
		else if (table.RowCount != 0u)
		{
			// One block of RowCount rows; a worker-constructible row type without references is built and read into it here,
			// any other in Finalize (TLSF, or references to resolve, decision 22).
			result->RowsBlock = heap.Allocate(
				static_cast<uint64>(table.RowCount) * row->Size, row->Alignment < 16u ? 16u : row->Alignment,
				payloadTag);
			if (!result->RowsBlock.IsValid())
			{
				return fail(Load001, FString::Format("no memory for {} rows of {}", table.RowCount, row->Name));
			}
			result->Rows = static_cast<const uint8*>(result->RowsBlock.GetData());
			result->Stride = row->Size;
			if (row->bWorkerConstructible && !row->bHasRefs && row->bBound && row->Desc != nullptr
				&& row->Desc->Construct != nullptr)
			{
				uint8* const data = static_cast<uint8*>(result->RowsBlock.GetData());
				for (uint32 i = 0u; i < table.RowCount; ++i)
				{
					void* const object = data + static_cast<size_t>(i) * row->Size;
					row->Desc->Construct(object);
					++result->Constructed;
					const std::span<const uint8> bytes =
						GetCookedRow(view.Payload, table.RowsOffset, table.RowCount, i);
					if (reflect::ReadCooked(row->Id, bytes, object, {}) != bytes.size())
					{
						return fail(
							Load004,
							FString::Format(
								"row {} of the table does not read as {} (an import index outside its table, or "
								"bytes the type cannot take)",
								i, row->Name));
					}
				}
			}
		}
		Out.ResidentBytes = In.Chunks[0].GetSize() + self.GetSize() + result->RowsBlock.GetSize();
		Out.WorkerPayload = result;
		Out.Blocks.push_back(std::move(self));
		return EDecodeResult::Ok;
	}

	virtual EFinalizeResult Finalize (SFinalizeContext& Context, SDecodeOutput&& In, void*& InOutPayload) const override
	{
		CDataTable* table = static_cast<CDataTable*>(InOutPayload);
		if (table == nullptr)
		{
			// The first step adopts the table Decode built: its block (Blocks[0]) now owns itself until Unload.
			if (In.WorkerPayload == nullptr || In.Blocks.empty() || !In.Blocks[0].IsValid())
			{
				Context.ErrorCode = Load001;
				Context.ErrorText = FString("the decoded table is gone");
				return EFinalizeResult::Failed;
			}
			table = static_cast<CDataTable*>(std::exchange(In.WorkerPayload, nullptr));
			table->Self = std::move(In.Blocks[0]);
			InOutPayload = table;
			if (table->Constructed < table->Count)
			{
				// The rows Finalize builds read their references through the import table, resolved once (decision 22).
				SCookedDataView view;
				if (!ReadCookedDataChunk(table->HeaderBlock.GetBytes(), view))
				{
					return FailTable(
						Context, table, InOutPayload, Load001, FString("the decoded table's header does not read"));
				}
				auto state = std::make_unique<SFinalizeState>();
				detail::ResolveCookedImports(Context, view, state->Imports);
				table->Finalizing = state.release();
			}
		}
		if (table->Constructed == table->Count)
		{
			return EFinalizeResult::Done;
		}

		const reflect::STypeInfo* const row = reflect::CTypeRegistry::Get().Get(table->RowType);
		if (row == nullptr || !row->bBound || row->Desc == nullptr || row->Desc->Construct == nullptr)
		{
			return FailTable(
				Context, table, InOutPayload, Load001,
				FString::Format(
					"the table's row type {} cannot be constructed",
					row != nullptr ? row->Name : FStringView("(unregistered)")));
		}
		const SFinalizeState& state = *static_cast<const SFinalizeState*>(table->Finalizing);
		uint8* const rows = static_cast<uint8*>(table->RowsBlock.GetData());
		const uint32 stepEnd =
			Context.bDeterministic ? std::min(table->Count, table->Constructed + TableRowsPerStep) : table->Count;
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
				return FailTable(
					Context, table, InOutPayload, Load004,
					FString::Format(
						"row '{}' of the table does not read as {} (an import index "
						"outside its table of {}, or bytes the type cannot take)",
						table->GetKey(index), row->Name, state.Imports.size()));
			}
			++built;
			if (!Context.bDeterministic && Context.DeadlineSeconds > 0.0 && built >= TableMinRowsPerStep
				&& built % TableMinRowsPerStep == 0u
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

	virtual void Unload (void* Payload, SUnloadContext& /*Context*/) const override
	{
		if (Payload != nullptr)
		{
			Destroy(static_cast<CDataTable*>(Payload));
		}
	}

	virtual const void* GetPlaceholder (
		EPlaceholder /*Kind*/,
		reflect::TypeId /*Type*/,
		reflect::TypeId RowType) const override
	{
		std::unique_ptr<CDataTable>& table = GetPlaceholders()[RowType];
		if (table == nullptr)
		{
			table = std::make_unique<CDataTable>(RowType);
		}
		return table.get();
	}

	virtual IResidencyPool* GetPool () const override { return GetDataTypesPool(); }

	virtual uint64 GetReloadCost (const void* Payload) const override
	{
		return Payload != nullptr ? static_cast<const CDataTable*>(Payload)->GetResidentBytes() : 0u;
	}

private:
	static EFinalizeResult FailTable (
		SFinalizeContext& Context,
		CDataTable* Table,
		void*& InOutPayload,
		uint32 Code,
		FString Text)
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
			DestroyRows(
				Table->RowType, static_cast<uint8*>(Table->RowsBlock.GetData()), Table->Stride, Table->Constructed);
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
