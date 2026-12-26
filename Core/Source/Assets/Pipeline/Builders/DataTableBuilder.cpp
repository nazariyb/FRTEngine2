#include "Assets/Pipeline/Builders/DataTableBuilder.h"

#include <algorithm>
#include <bit>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "Assets/BuilderGuard.h"
#include "Assets/KeyWriter.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/DataAssetBuilder.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Types/CookedContainer.h"
#include "Reflect/DataTree.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"


// The DataTable builder (DataTableBuilder.h). A builder source (Assets/BuilderVersions.inl, the DataTable row): a pure
// function of what it reads through IBuildContext, so Tools/Lint/CheckPipeline.py passes over it.
namespace frt::assets
{
namespace
{
using data_build::Report;

// The registry's row-key rule (§3.6: [A-Za-z_][A-Za-z0-9_.-]{0,62}), as Pipeline/Importers/ImporterUtils.h's
// IsValidRowKey gives it (an importer-internal function in a file that is no builder source).
bool IsValidRowKey (FStringView Key) noexcept
{
	constexpr uint32 MaxRowKeyLength = 63u;
	if (Key.IsEmpty() || Key.Len() > MaxRowKeyLength || !(ascii::IsAlpha(Key[0]) || Key[0] == '_'))
	{
		return false;
	}
	for (uint32 i = 1u; i < Key.Len(); ++i)
	{
		const char ch = Key[i];
		if (!(ascii::IsAlnum(ch) || ch == '_' || ch == '.' || ch == '-'))
		{
			return false;
		}
	}
	return true;
}

// A `$id` pin, '$' and 16 hex digits (ImporterUtils.h's ParseRowIdPin); nullopt for anything else.
std::optional<uint64> ParseRowIdPin (FStringView Text) noexcept
{
	constexpr uint32 PinTextLength = 17u;
	if (Text.Len() != PinTextLength || Text[0] != '$')
	{
		return std::nullopt;
	}
	const FStringView digits = Text.RightChop(1u);
	for (uint32 i = 0u; i < digits.Len(); ++i)
	{
		if (!ascii::IsHexDigit(digits[i]))
		{
			return std::nullopt;
		}
	}
	return digits.ToUInt64(16u);
}

uint64 MakeRowKeyId (FStringView Key)
{
	FString label("row:");
	label += Key;
	return MakeSubId(label.View());
}

void ReportAt (
	IBuildContext& Context,
	ESeverity Severity,
	uint32 Code,
	FString Message,
	FStringView FieldPath,
	uint32 Line,
	uint32 Column)
{
	SDiagnostic diagnostic;
	diagnostic.Severity = Severity;
	diagnostic.Code = Code;
	diagnostic.Subject = FString(Context.GetAsset().MountPath);
	diagnostic.FieldPath = FString(FieldPath);
	diagnostic.Line = Line;
	diagnostic.Column = Column;
	diagnostic.Message = std::move(Message);
	Context.Report(diagnostic);
}

void PutLe (std::vector<uint8>& Out, size_t At, uint64 Value, uint32 Bytes)
{
	for (uint32 i = 0u; i < Bytes; ++i)
	{
		Out[At + i] = static_cast<uint8>(Value >> (8u * i));
	}
}


struct SFoldedLess
{
	bool operator() (const FString& A, const FString& B) const noexcept
	{
		return A.View().Compare<ESearchCase::IgnoreCase>(B.View()) < 0;
	}
};


struct SRow
{
	FStringView Key;
	reflect::HDataNode Value;   // a map, or invalid (null: every field its default)
	uint64 Id = 0u;
	bool bPinned = false;
};


/**
 * The file's `.meta` SubAssets.Renamed applied to Rows' ids, as the registry applies it to a table's rows
 * (Pipeline/Importers/AssetImporter.cpp, ApplySubAssetOverrides; §3.6, §4.3: a CSV records its row renames there,
 * "row:GoldPile": "row:Gold"), so the cooked table answers the ids the registry and the editor resolve: each entry in
 * order, its key a row's key, or "row:" and the key of a row that has its key's own id; its value the label whose id the
 * row keeps (MakeSubId of it). An entry naming no row, or keeping an id another row has changes nothing (the registry warns
 * about it at Analyze). A renamed row's RowId differs from its key's hash, so it is pinned: the pinned-alias array finds it
 * by key. The entries come through the context (GetSubAssetRenames), which records them alone as an input: an edit of them
 * rebuilds the table, one of anything else in the meta does not.
 */
void ApplyRowRenames (IBuildContext& Context, std::vector<SRow>& Rows)
{
	if (Rows.empty())
	{
		return;
	}
	std::vector<std::pair<FString, FString>> renames;
	Context.GetSubAssetRenames(renames);
	if (renames.empty())
	{
		return;
	}
	std::set<uint64> ids;
	for (const SRow& row : Rows)
	{
		ids.insert(row.Id);
	}
	// A row by its label (its key), or by "row:" and its key when it has its key's own id (the registry's findSub).
	const auto find = [&Rows] (FStringView Label) -> SRow*
	{
		for (SRow& row : Rows)
		{
			if (row.Key == Label)
			{
				return &row;
			}
		}
		FStringView key = Label;
		if (!key.RemoveFromStart("row:"))
		{
			return nullptr;
		}
		const uint64 rowId = MakeSubId(Label);
		for (SRow& row : Rows)
		{
			if (row.Key == key && row.Id == rowId)
			{
				return &row;
			}
		}
		return nullptr;
	};
	for (const auto& [label, oldLabel] : renames)
	{
		SRow* const row = find(label);
		if (row == nullptr)
		{
			continue;
		}
		const uint64 kept = MakeSubId(oldLabel);
		if (kept == row->Id || ids.contains(kept))
		{
			continue;
		}
		ids.erase(row->Id);
		ids.insert(kept);
		row->Id = kept;
		row->bPinned = true;
	}
}


// One leaf of an in-place row: its offset in the row and its width, in cooked order.
struct SPodLeaf
{
	uint32 Offset = 0u;
	uint32 Bytes = 0u;
};


// The width of a POD leaf of Info's kind (its cooked bytes equal its memory), 0 for a kind no in-place row holds.
uint32 GetPodLeafBytes (const reflect::STypeInfo& Info) noexcept
{
	switch (Info.Kind)
	{
		case reflect::EKind::Bool:
		case reflect::EKind::Int8:
		case reflect::EKind::UInt8: return 1u;
		case reflect::EKind::Int16:
		case reflect::EKind::UInt16: return 2u;
		case reflect::EKind::Int32:
		case reflect::EKind::UInt32:
		case reflect::EKind::Float: return 4u;
		case reflect::EKind::Int64:
		case reflect::EKind::UInt64:
		case reflect::EKind::Double: return 8u;
		case reflect::EKind::Enum:
		case reflect::EKind::Flags: return Info.EnumUnderlyingSize;
		default: return 0u;
	}
}

// The leaves of the struct Type at Offset in cooked order (its base's fields, then its own); false when a field is no POD
// leaf or POD struct, transient or EditorOnly.
bool CollectPodLeaves (
	const reflect::CTypeRegistry& Types,
	reflect::TypeId Type,
	uint32 Offset,
	std::vector<SPodLeaf>& Out,
	uint32 Depth)
{
	const reflect::STypeInfo* const info = Types.Get(Type);
	if (info == nullptr || info->Kind != reflect::EKind::Struct || Depth > reflect::MaxWalkDepth)
	{
		return false;
	}
	if (info->Base != reflect::InvalidTypeId && !CollectPodLeaves(Types, info->Base, Offset, Out, Depth + 1u))
	{
		return false;
	}
	for (const reflect::SFieldInfo& field : info->Fields)
	{
		if (reflect::HasAnyFlags(field.Flags, reflect::EFieldFlags::Transient | reflect::EFieldFlags::EditorOnly))
		{
			return false;
		}
		const reflect::STypeInfo* const leaf = Types.Get(field.Type);
		if (leaf == nullptr)
		{
			return false;
		}
		if (leaf->Kind == reflect::EKind::Struct)
		{
			if (!CollectPodLeaves(Types, field.Type, Offset + field.Offset, Out, Depth + 1u))
			{
				return false;
			}
			continue;
		}
		const uint32 bytes = GetPodLeafBytes(*leaf);
		if (bytes == 0u || bytes != field.Size)
		{
			return false;
		}
		Out.push_back(SPodLeaf { Offset + field.Offset, bytes });
	}
	return true;
}

// The in-place leaves of the row type Info, or nothing when its rows are written as cooked streams.
std::optional<std::vector<SPodLeaf>> GetPodLayout (const reflect::CTypeRegistry& Types, const reflect::STypeInfo& Info)
{
	if (!Info.bWorkerConstructible || Info.bHasRefs || Info.Size == 0u || Info.Alignment == 0u
		|| Info.Alignment > CookedPayloadAlignment)
	{
		return std::nullopt;
	}
	std::vector<SPodLeaf> leaves;
	if (!CollectPodLeaves(Types, Info.Id, 0u, leaves, 0u))
	{
		return std::nullopt;
	}
	for (const SPodLeaf& leaf : leaves)
	{
		if (leaf.Offset + leaf.Bytes > Info.Size)
		{
			return std::nullopt;
		}
	}
	return leaves;
}


// A meta::RuntimeIndex field: its number, its field and how its values sort.
struct SIndexField
{
	uint32 Number = 0u;
	const reflect::SFieldInfo* Field = nullptr;
	const reflect::STypeInfo* Leaf = nullptr;
	ETableIndexKind Kind = ETableIndexKind::None;
};


ETableIndexKind GetIndexKind (const reflect::STypeInfo& Leaf) noexcept
{
	switch (Leaf.Kind)
	{
		case reflect::EKind::Int8:
		case reflect::EKind::Int16:
		case reflect::EKind::Int32:
		case reflect::EKind::Int64: return ETableIndexKind::Signed;
		case reflect::EKind::Bool:
		case reflect::EKind::UInt8:
		case reflect::EKind::UInt16:
		case reflect::EKind::UInt32:
		case reflect::EKind::UInt64: return ETableIndexKind::Unsigned;
		case reflect::EKind::Float:
		case reflect::EKind::Double: return ETableIndexKind::Float;
		case reflect::EKind::Enum: return Leaf.bEnumSigned ? ETableIndexKind::Signed : ETableIndexKind::Unsigned;
		case reflect::EKind::String: return ETableIndexKind::String;
		default: return ETableIndexKind::None;
	}
}

// The sort key of Node, an effective value of Field's leaf (Signed, Unsigned, Float): the gathering encodings of a tag.
uint64 ReadIndexKey (const SIndexField& Field, reflect::HDataNode Node)
{
	uint64 bits = 0u;
	const reflect::STypeInfo& leaf = *Field.Leaf;
	if (leaf.Kind == reflect::EKind::Enum)
	{
		const reflect::SEnumEntryInfo* const entry =
			Node.IsScalar() ? reflect::FindEnumEntry(leaf, Node.GetText()) : nullptr;
		bits = entry != nullptr ? static_cast<uint64>(entry->Value) : 0u;
	}
	else if (reflect::ReadScalarAs(Node, leaf.Kind, bits))
	{
		if (leaf.Kind == reflect::EKind::Float || leaf.Kind == reflect::EKind::Double)
		{
			const double value = leaf.Kind == reflect::EKind::Float
				? static_cast<double>(std::bit_cast<float>(static_cast<uint32>(bits)))
				: std::bit_cast<double>(bits);
			bits = value == 0.0 ? 0u
				: value != value ? reflect::cooked::CanonicalDoubleNaN
				: std::bit_cast<uint64>(value);
		}
		else if (Field.Kind == ETableIndexKind::Signed)
		{
			const uint32 width = GetPodLeafBytes(leaf) * 8u;
			if (width < 64u)
			{
				bits &= (1ull << width) - 1u;
				if ((bits >> (width - 1u)) != 0u)
				{
					bits |= ~((1ull << width) - 1u);   // sign-extended, as gathering stores an Int64 tag
				}
			}
		}
	}
	return MakeTableIndexKey(Field.Kind, bits);
}

/**
 * The table document of a CSV: its Translate step's intermediate, the tree TranslateCsvTable made (Importers/
 * CsvTableImporter.h) in its binary form, every node with its cell's line and column. Failed after an error was reported
 * (the build service says why it could not hand the value over; a value the step did not write, or that does not read, is
 * said here), NeedInputs while the step is not current.
 */
EBuildResult ReadTranslatedTable (IBuildContext& Context, reflect::CDataTree& Out)
{
	const auto fail = [&Context] (FString Message)
	{
		ReportAt(Context, ESeverity::Error, Build001, std::move(Message), {}, 0u, 0u);
		return EBuildResult::Failed;
	};
	SBlobView blob;
	switch (Context.GetIntermediate(TableIntermediateValue, blob))
	{
		case EInputResult::Ok: break;
		case EInputResult::NotReady: return EBuildResult::NeedInputs;
		default: return fail(FString("the table's intermediate cannot be read, so the table is not built"));
	}
	SDiagnostic error;
	if (!Out.Deserialize(blob.Bytes, &error))
	{
		return fail(FString::Format("the table's intermediate does not read: {}", error.Message));
	}
	return EBuildResult::Ok;
}


class CDataTableBuilder final : public IAssetBuilder
{
public:
	CDataTableBuilder () noexcept
	{
		Info.Name = DataTableBuilderName;
		Info.Bucket = DataTableBucket;
		const SBuilderInfo* const row = FindBuilder(DataTableBuilderName);
		Info.Version = row != nullptr ? row->Version : SGuid {};
		Info.Facet = ETargetFacet::None;
	}

	virtual const SAssetBuilderInfo& GetInfo () const override { return Info; }

	// None: a CSV's settings (frt.CsvTableSettings) shape its intermediate and key the Translate step that wrote it, and the
	// intermediate's content keys this one; a `.frt` table has none.
	virtual void WriteKeySettings (
		const SResolvedSettings& /*Settings*/,
		const STargetView& /*Target*/,
		CKeyWriter& /*Writer*/) const override
	{}

	virtual EBuildResult Build (
		IBuildContext& Context,
		const SResolvedSettings& /*Settings*/,
		SBuildOutputs& Out) const override
	{
		if (Context.IsCancelled())
		{
			return EBuildResult::Cancelled;
		}
		const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
		const reflect::TypeId tableType = reflect::core_types::Get().DataTable;
		reflect::CDataTree document;
		if (Context.HasTranslate())
		{
			if (const EBuildResult read = ReadTranslatedTable(Context, document); read != EBuildResult::Ok)
			{
				return read;
			}
		}
		else if (!data_build::ReadDocumentTree(Context, tableType, document))
		{
			return EBuildResult::Failed;
		}
		const reflect::HDataNode root = document.GetRoot();
		const reflect::HDataNode typeNode = root.FindChild("$type");
		if (!typeNode.IsScalar() || types.Find(typeNode.GetText()).Type != tableType)
		{
			Report(
				Context, ESeverity::Error, Type001, FString("the document's $type is not frt.DataTable"), "$type",
				typeNode);
			return EBuildResult::Failed;
		}
		const reflect::HDataNode rowTypeNode = root.FindChild("$rowType");
		// The row type, a recorded Schema input (a CSV's Translate step records it as well: its columns map to the type's fields).
		const FStringView rowTypeName =
			rowTypeNode.IsScalar() && !rowTypeNode.IsNull() ? rowTypeNode.GetText() : FStringView();
		const reflect::TypeId rowTypeId = rowTypeName.IsEmpty() ? reflect::InvalidTypeId : Context.GetType(rowTypeName);
		const reflect::STypeInfo* const row = rowTypeId != reflect::InvalidTypeId ? types.Get(rowTypeId) : nullptr;
		if (row == nullptr || row->Kind != reflect::EKind::Struct || row->Role != reflect::ETypeRole::TableRow
			|| !row->bFinalized || row->bRefused)
		{
			Report(
				Context, ESeverity::Error, Type001,
				row == nullptr
					? FString("the table names no registered row type ($rowType)")
					: FString::Format("{} is no row type (role TableRow) this build can cook", row->Name),
				"$rowType", rowTypeNode);
			return EBuildResult::Failed;
		}

		// Text-form references in Defaults: and the rows, resolved first (the tree is copied only when one could be there).
		const reflect::HDataNode rawDefaults = root.FindChild("Defaults");
		const reflect::HDataNode rawRows = root.FindChild("Rows");
		bool bOk = true;
		if (rawDefaults.IsValid() && !rawDefaults.IsNull() && !rawDefaults.IsMap())
		{
			Report(
				Context, ESeverity::Error, Data009, FString::Format("Defaults is a map of {}'s fields", row->Name),
				"Defaults", rawDefaults);
			bOk = false;
		}
		if (rawRows.IsValid() && !rawRows.IsNull() && !rawRows.IsMap())
		{
			Report(Context, ESeverity::Error, Data009, FString("Rows is a map of row keys to rows"), "Rows", rawRows);
			return EBuildResult::Failed;
		}
		std::vector<data_build::STypedNode> typed;
		if (rawDefaults.IsMap())
		{
			typed.push_back(data_build::STypedNode { rowTypeId, rawDefaults });
		}
		for (uint32 i = 0u; i < rawRows.GetCount(); ++i)
		{
			if (rawRows.GetValue(i).IsMap())
			{
				typed.push_back(data_build::STypedNode { rowTypeId, rawRows.GetValue(i) });
			}
		}
		reflect::CDataTree resolved;
		if (!data_build::ResolveTextReferences(Context, document, typed, resolved))
		{
			bOk = false;
		}
		const reflect::HDataNode defaults = resolved.GetRoot().FindChild("Defaults");
		const reflect::HDataNode rowsNode = resolved.GetRoot().FindChild("Rows");

		// The rows, checked as the registry checks them (§3.6, §4.3).
		std::vector<SRow> rows;
		rows.reserve(rowsNode.GetCount());
		std::map<FString, FString, SFoldedLess> folded;
		std::map<uint64, FStringView> ids;
		for (uint32 i = 0u; i < rowsNode.GetCount(); ++i)
		{
			const reflect::SDataChild child = rowsNode.GetChild(i);
			const FString path = FString::Format("Rows.{}", child.Key);
			if (!IsValidRowKey(child.Key))
			{
				ReportAt(
					Context, ESeverity::Error, Row001,
					FString::Format("'{}' is no row key ([A-Za-z_][A-Za-z0-9_.-], at most 63)", child.Key), path.View(),
					child.KeyLine, child.KeyColumn);
				bOk = false;
				continue;
			}
			if (const auto [twin, bNew] = folded.try_emplace(FString(child.Key), FString(child.Key)); !bNew)
			{
				ReportAt(
					Context, ESeverity::Error, Row001,
					FString::Format("the row keys '{}' and '{}' differ only in case", twin->second, child.Key),
					path.View(), child.KeyLine, child.KeyColumn);
				bOk = false;
				continue;
			}
			if (!child.Value.IsMap() && !child.Value.IsNull())
			{
				Report(
					Context, ESeverity::Error, Data009,
					FString::Format("the row '{}' is a map of {}'s fields", child.Key, row->Name), path.View(),
					child.Value);
				bOk = false;
				continue;
			}
			SRow entry {
				child.Key, child.Value.IsMap() ? child.Value : reflect::HDataNode(), MakeRowKeyId(child.Key), false
			};
			const reflect::HDataNode pin = child.Value.IsMap() ? child.Value.FindChild("$id") : reflect::HDataNode();
			if (pin.IsValid() && !pin.IsNull())
			{
				const std::optional<uint64> pinned = pin.IsScalar() ? ParseRowIdPin(pin.GetText()) : std::nullopt;
				if (!pinned)
				{
					Report(
						Context, ESeverity::Error, Row001,
						FString::Format(
							"the row '{}' has a malformed $id pin (expected $ and 16 hex digits)", child.Key),
						FString::Format("{}.$id", path).View(), pin);
					bOk = false;
					continue;
				}
				entry.Id = *pinned != 0u ? *pinned : 1u;
				entry.bPinned = true;
			}
			if (const auto [other, bNew] = ids.try_emplace(entry.Id, child.Key); !bNew)
			{
				ReportAt(
					Context, ESeverity::Error, Row001,
					FString::Format(
						"the rows '{}' and '{}' have the same id {:016x}", other->second, child.Key, entry.Id),
					path.View(), child.KeyLine, child.KeyColumn);
				bOk = false;
				continue;
			}
			rows.push_back(entry);
		}
		if (!bOk)
		{
			return EBuildResult::Failed;
		}
		ApplyRowRenames(Context, rows);
		std::sort(rows.begin(), rows.end(), [] (const SRow& A, const SRow& B) { return A.Key < B.Key; });
		if (Context.IsCancelled())
		{
			return EBuildResult::Cancelled;
		}

		// The rows, cooked through one import table.
		data_build::CImportTable imports(Context, resolved.GetRoot());
		const std::optional<std::vector<SPodLeaf>> pod = GetPodLayout(types, *row);
		const bool bDefaults = defaults.IsMap() && defaults.GetCount() != 0u;
		reflect::SWalkOptions options;
		options.Subject = Context.GetAsset().MountPath;
		std::vector<std::vector<uint8>> cooked(rows.size());
		for (size_t i = 0u; i < rows.size(); ++i)
		{
			reflect::HDataNode layers[2];
			uint32 count = 0u;
			if (bDefaults)
			{
				layers[count++] = defaults;
			}
			if (rows[i].Value.IsValid())
			{
				layers[count++] = rows[i].Value;
			}
			reflect::SWalkReport walk;
			const bool bCooked = reflect::WriteCookedFromTree(
				rowTypeId, std::span<const reflect::HDataNode>(layers, count), imports, cooked[i],
				reflect::cooked::EVariant::Cook, options, &walk);
			for (SDiagnostic& diagnostic : walk.Diagnostics)
			{
				diagnostic.Subject = FString(Context.GetAsset().MountPath);
				diagnostic.FieldPath = diagnostic.FieldPath.IsEmpty()
					? FString::Format("Rows.{}", rows[i].Key)
					: FString::Format("Rows.{}.{}", rows[i].Key, diagnostic.FieldPath);
				Context.Report(diagnostic);
			}
			if (!bCooked || walk.HasErrors())
			{
				if (!walk.HasErrors())
				{
					Report(
						Context, ESeverity::Error, 0u,
						FString::Format("the row '{}' does not cook as {}", rows[i].Key, row->Name));
				}
				bOk = false;
			}
			if (Context.IsCancelled())
			{
				return EBuildResult::Cancelled;
			}
		}
		if (!bOk || imports.HasErrors())
		{
			return EBuildResult::Failed;
		}

		std::vector<uint8> payload;
		if (!WritePayload(Context, *row, rows, cooked, pod, defaults, payload))
		{
			return EBuildResult::Failed;
		}
		const uint64 layout = pod.has_value() ? GetCookedHashPrefix(row->Schema.LayoutHash) : 0u;
		data_build::WriteHeaderChunk(
			DataTableTypeVersion, reflect::core_types::DataTableName, GetCookedHashPrefix(row->Schema.SchemaHashCook),
			layout, imports.GetImports(), payload, Out.Add("Header"));
		return EBuildResult::Ok;
	}

private:
	// The table payload (CookedContainer.h) of the cooked rows; false after an error was reported.
	static bool WritePayload (
		IBuildContext& Context,
		const reflect::STypeInfo& Row,
		const std::vector<SRow>& Rows,
		const std::vector<std::vector<uint8>>& Cooked,
		const std::optional<std::vector<SPodLeaf>>& Pod,
		reflect::HDataNode Defaults,
		std::vector<uint8>& Out)
	{
		const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
		const uint32 count = static_cast<uint32>(Rows.size());
		STablePayloadHeader header;
		header.RowTypeHash = GetCookedTypeId(Row.Name);
		header.SchemaHash = GetCookedHashPrefix(Row.Schema.SchemaHashCook);
		header.RowCount = count;
		Out.assign(TablePayloadHeaderBytes, 0u);

		// (RowId, Index), sorted by RowId; the pinned rows by their key's id.
		std::vector<std::pair<uint64, uint32>> ids;
		std::vector<std::pair<uint64, uint32>> pinned;
		for (uint32 i = 0u; i < count; ++i)
		{
			ids.emplace_back(Rows[i].Id, i);
			if (Rows[i].bPinned)
			{
				pinned.emplace_back(MakeRowKeyId(Rows[i].Key), i);
			}
		}
		std::sort(ids.begin(), ids.end());
		std::sort(pinned.begin(), pinned.end());
		const auto writeIds = [&] (const std::vector<std::pair<uint64, uint32>>& Entries)
		{
			for (const auto& [id, index] : Entries)
			{
				AppendCookedLe(Out, id, 8u);
				AppendCookedLe(Out, index, 4u);
				AppendCookedLe(Out, 0u, 4u);
			}
		};
		PadCooked(Out, CookedPayloadAlignment);
		header.IdsOffset = static_cast<uint32>(Out.size());
		writeIds(ids);
		PadCooked(Out, CookedPayloadAlignment);
		header.PinnedOffset = static_cast<uint32>(Out.size());
		header.PinnedCount = static_cast<uint32>(pinned.size());
		writeIds(pinned);

		// The rows: in place, or cooked streams behind an offset table.
		PadCooked(Out, CookedPayloadAlignment);
		header.RowsOffset = static_cast<uint32>(Out.size());
		if (Pod.has_value())
		{
			header.Flags = TableRowsInPlace;
			header.RowStride = Row.Size;
			header.RowAlignment = Row.Alignment;
			for (uint32 i = 0u; i < count; ++i)
			{
				const size_t at = Out.size();
				Out.resize(at + Row.Size, 0u);
				size_t cursor = 0u;
				for (const SPodLeaf& leaf : *Pod)
				{
					if (cursor + leaf.Bytes > Cooked[i].size())
					{
						break;
					}
					std::copy_n(
						Cooked[i].begin() + static_cast<ptrdiff_t>(cursor), leaf.Bytes,
						Out.begin() + static_cast<ptrdiff_t>(at + leaf.Offset));
					cursor += leaf.Bytes;
				}
				if (cursor != Cooked[i].size())
				{
					Report(
						Context, ESeverity::Error, 0u,
						FString::Format(
							"the row '{}' does not lay out as {} in memory ({} cooked bytes)", Rows[i].Key, Row.Name,
							Cooked[i].size()));
					return false;
				}
			}
		}
		else
		{
			uint64 offset = 0u;
			for (uint32 i = 0u; i <= count; ++i)
			{
				AppendCookedLe(Out, offset, 4u);
				offset += i < count ? Cooked[i].size() : 0u;
			}
			for (const std::vector<uint8>& bytes : Cooked)
			{
				Out.insert(Out.end(), bytes.begin(), bytes.end());
			}
		}

		// The keys.
		PadCooked(Out, CookedPayloadAlignment);
		header.KeysOffset = static_cast<uint32>(Out.size());
		{
			uint64 offset = 0u;
			for (uint32 i = 0u; i <= count; ++i)
			{
				AppendCookedLe(Out, offset, 4u);
				offset += i < count ? Rows[i].Key.Len() : 0u;
			}
			for (const SRow& entry : Rows)
			{
				Out.insert(Out.end(), entry.Key.GetData(), entry.Key.GetData() + entry.Key.Len());
			}
		}

		// The RuntimeIndex fields: each one's sort keys, then its row order.
		std::vector<SIndexField> fields;
		ForEachRuntimeIndexField(types, Row.Id, [&] (const reflect::SFieldInfo& Field, uint32 Number) -> bool
		{
			SIndexField field;
			field.Number = Number;
			field.Field = &Field;
			field.Leaf = types.Get(Field.Type);
			field.Kind = field.Leaf != nullptr ? GetIndexKind(*field.Leaf) : ETableIndexKind::None;
			if (field.Kind == ETableIndexKind::None)
			{
				Report(
					Context, ESeverity::Warning, 0u,
					FString::Format(
						"the RuntimeIndex field '{}' of {} is of a kind the table index does not cover "
						"(a number, bool, enum or string): FindAll finds nothing by it",
						Field.Name, Row.Name),
					Field.Name);
			}
			fields.push_back(field);
			return true;
		});
		PadCooked(Out, CookedPayloadAlignment);
		header.IndexOffset = static_cast<uint32>(Out.size());
		header.IndexCount = static_cast<uint32>(fields.size());
		Out.resize(Out.size() + fields.size() * TableIndexEntryBytes, 0u);
		if (!fields.empty() && count != 0u)
		{
			// Every row's effective value: [C++ defaults, Defaults:, row] merged (§6.5), as the cooked row holds it. A field the
			// merge leaves without a value - a tombstone (`Field: ~` in the row or in Defaults:) removes what every layer
			// below gave, the C++ defaults layer included - has its C++ default, which the cook writes then (TreeWalkers.h's
			// null rule), so its key is taken from the defaults tree too.
			std::vector<reflect::CDataTree> effective(count);
			const reflect::HDataNode cppDefaults = types.GetDefaultsTree(Row.Id);
			const auto effectiveField = [&] (uint32 Index, FStringView Name) -> reflect::HDataNode
			{
				const reflect::HDataNode node = effective[Index].GetRoot().FindChild(Name);
				return node.IsValid() && !node.IsNull() ? node : cppDefaults.FindChild(Name);
			};
			for (uint32 i = 0u; i < count; ++i)
			{
				reflect::HDataNode layers[3];
				uint32 layerCount = 0u;
				layers[layerCount++] = cppDefaults;
				if (Defaults.IsMap())
				{
					layers[layerCount++] = Defaults;
				}
				if (Rows[i].Value.IsValid())
				{
					layers[layerCount++] = Rows[i].Value;
				}
				effective[i] = reflect::MergeLayers(Row.Id, std::span<const reflect::HDataNode>(layers, layerCount));
			}
			for (size_t f = 0u; f < fields.size(); ++f)
			{
				const SIndexField& field = fields[f];
				const size_t entry = header.IndexOffset + f * TableIndexEntryBytes;
				PutLe(Out, entry, field.Number, 4u);
				PutLe(Out, entry + 4u, static_cast<uint32>(field.Kind), 4u);
				if (field.Kind == ETableIndexKind::None)
				{
					continue;
				}
				std::vector<std::pair<uint64, uint32>> keyed;
				if (field.Kind == ETableIndexKind::String)
				{
					// The texts, then each key as (offset, length) into them; sorted by text.
					std::vector<std::pair<FString, uint32>> texts;
					for (uint32 i = 0u; i < count; ++i)
					{
						const reflect::HDataNode node = effectiveField(i, field.Field->Name);
						texts.emplace_back(node.IsScalar() && !node.IsNull() ? FString(node.GetText()) : FString(), i);
					}
					std::sort(texts.begin(), texts.end(), [] (const auto& A, const auto& B)
					{
						return A.first.View() < B.first.View()
							|| (A.first.View() == B.first.View() && A.second < B.second);
					});
					for (const auto& [text, index] : texts)
					{
						keyed.emplace_back(
							static_cast<uint64>(Out.size()) | (static_cast<uint64>(text.Len()) << 32u), index);
						Out.insert(Out.end(), text.GetData(), text.GetData() + text.Len());
					}
				}
				else
				{
					for (uint32 i = 0u; i < count; ++i)
					{
						keyed.emplace_back(ReadIndexKey(field, effectiveField(i, field.Field->Name)), i);
					}
					std::sort(keyed.begin(), keyed.end());
				}
				PadCooked(Out, CookedPayloadAlignment);
				PutLe(Out, entry + 8u, Out.size(), 4u);
				for (const auto& [key, index] : keyed)
				{
					AppendCookedLe(Out, key, 8u);
				}
				PadCooked(Out, CookedPayloadAlignment);
				PutLe(Out, entry + 12u, Out.size(), 4u);
				for (const auto& [key, index] : keyed)
				{
					AppendCookedLe(Out, index, 4u);
				}
			}
		}
		else
		{
			for (size_t f = 0u; f < fields.size(); ++f)
			{
				const size_t entry = header.IndexOffset + f * TableIndexEntryBytes;
				PutLe(Out, entry, fields[f].Number, 4u);
				PutLe(Out, entry + 4u, static_cast<uint32>(ETableIndexKind::None), 4u);
			}
		}
		if (Out.size() > 0xFFFFFFFFull)
		{
			Report(Context, ESeverity::Error, 0u, FString("the table payload is larger than 4 GiB"));
			return false;
		}
		header.LayoutHash = Pod.has_value() ? GetCookedHashPrefix(Row.Schema.LayoutHash) : 0u;
		std::vector<uint8> fixed;
		WriteTablePayloadHeader(header, fixed);
		std::copy(fixed.begin(), fixed.end(), Out.begin());
		return true;
	}

	SAssetBuilderInfo Info;
};
}


const IAssetBuilder& GetDataTableBuilder () noexcept
{
	static const CDataTableBuilder builder;
	return builder;
}
}
