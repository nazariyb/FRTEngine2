#include "Assets/Pipeline/Importers/ImporterUtils.h"

#include "Assets/AssetDiagnosticCodes.h"

#include <unordered_map>

#include "Containers/StringMap.h"
#include "Reflect/DataTree.h"
#include "Reflect/TypeRegistry.h"
#include "Unicode/Ascii.h"


namespace frt::assets
{
namespace
{
using reflect::HDataNode;

constexpr FStringLiteral AssetKey = "$asset";
constexpr FStringLiteral NativeIdKey = "$id";

FString JoinFieldPath (FStringView Parent, FStringView Child)
{
	if (Parent.IsEmpty())
	{
		return FString(Child);
	}
	FString path(Parent);
	path += '.';
	path += Child;
	return path;
}


class CSchemaFreeScan
{
public:
	CSchemaFreeScan (const SAnalyzeInput& InInput, SAnalyzeResult& InResult)
		: In(InInput)
		, Out(InResult)
	{}

	void Run (const reflect::CDataTree& Tree)
	{
		const HDataNode root = Tree.GetRoot();
		if (!root)
		{
			return;
		}
		const HDataNode type = root.FindChild("$type");
		const HDataNode rows = root.FindChild("Rows");
		if (!(type.IsScalar() && type.GetText() == "frt.DataTable" && rows.IsMap()))
		{
			Walk(root, FStringView(), 0u);
			return;
		}

		for (const reflect::SDataChild& child : root.GetChildren())
		{
			if (child.Value != rows)
			{
				Walk(child.Value, child.Key, 0u);
			}
		}
		for (const reflect::SDataChild& row : rows.GetChildren())
		{
			const FString fieldPath = JoinFieldPath("Rows", row.Key);
			Walk(row.Value, fieldPath, AddRow(row, fieldPath));
		}
	}

private:
	void Report (
		ESeverity Severity,
		const HDataNode& Node,
		FStringView FieldPath,
		FString Message,
		uint32 Line = 0u,
		uint32 Column = 0u,
		uint32 Code = 0u)
	{
		SDiagnostic diagnostic = importers::MakeFileDiagnostic(In, Severity, std::move(Message), Code);
		diagnostic.Line = Line != 0u ? Line : Node.GetLine();
		diagnostic.Column = Line != 0u ? Column : Node.GetColumn();
		diagnostic.FieldPath = FString(FieldPath);
		Out.Diagnostics.push_back(std::move(diagnostic));
	}

	// The row's sub-entry; its SubId, or 0 when the row gets none (the references inside it then come from the
	// record).
	uint64 AddRow (const reflect::SDataChild& Row, FStringView FieldPath)
	{
		if (!RowIds.AcceptKey(Row.Key, Row.KeyLine, Row.KeyColumn, FieldPath, In, Out.Diagnostics)
			|| !RowIds.AcceptValue(Row.Key, Row.Value, FieldPath, In, Out.Diagnostics))
		{
			return 0u;
		}
		const std::optional<importers::CTableRowIds::SRowId> rowId = RowIds.AssignId(
			Row.Key, Row.KeyLine, Row.KeyColumn, Row.Value.IsMap() ? Row.Value.FindChild(NativeIdKey) : HDataNode(),
			FieldPath, In, Out.Diagnostics);
		if (!rowId.has_value())
		{
			return 0u;
		}
		const uint64 subId = rowId->SubId;
		const ERecordFlags flags =
			ERecordFlags::Schemaless | (rowId->bPinned ? ERecordFlags::PinnedId : ERecordFlags::None);
		SSubEntryDecl& sub = Out.SubEntries.emplace_back();
		sub.Label = FString(Row.Key);
		sub.SubId = subId;
		sub.Type = reflect::core_types::Get().Unknown;
		sub.Flags = flags;
		return subId;
	}

	void Walk (const HDataNode& Node, FStringView FieldPath, uint64 FromSub)
	{
		if (Node.IsMap())
		{
			if (Node.FindChild(AssetKey))
			{
				AddReference(Node, FieldPath, FromSub);
				return;
			}
			for (const reflect::SDataChild& child : Node.GetChildren())
			{
				Walk(child.Value, JoinFieldPath(FieldPath, child.Key), FromSub);
			}
		}
		else if (Node.IsSequence())
		{
			for (uint32 i = 0u; i < Node.GetCount(); ++i)
			{
				Walk(Node.GetValue(i), JoinFieldPath(FieldPath, FString::Format("{}", i)), FromSub);
			}
		}
	}

	// A text value of the reference map, or nullopt (absent or null). A value that is not a scalar is reported.
	std::optional<FStringView> GetText (const HDataNode& Map, FStringView Key, FStringView FieldPath, bool& bMalformed)
	{
		const HDataNode node = Map.FindChild(Key);
		if (!node || node.IsNull())
		{
			return std::nullopt;
		}
		if (!node.IsScalar())
		{
			Report(
				ESeverity::Warning, node, FieldPath,
				FString::Format("the reference's '{}' is not text: the reference is not recorded", Key));
			bMalformed = true;
			return std::nullopt;
		}
		return node.GetText();
	}

	void AddReference (const HDataNode& Map, FStringView FieldPath, uint64 FromSub)
	{
		bool bMalformed = false;
		const std::optional<FStringView> guidText = GetText(Map, AssetKey, FieldPath, bMalformed);
		if (!guidText)
		{
			return;   // `$asset: null`: no reference (or reported)
		}
		const std::optional<SGuid> guid = SGuid::Parse(*guidText);
		const HDataNode guidNode = Map.FindChild(AssetKey);
		if (!guid || !guid->IsValid())
		{
			Report(
				ESeverity::Warning, guidNode, FieldPath,
				FString::Format("'{}' is not an asset GUID: the reference is not recorded", *guidText));
			return;
		}

		const std::optional<FStringView> sub = GetText(Map, "sub", FieldPath, bMalformed);
		const std::optional<FStringView> row = GetText(Map, "row", FieldPath, bMalformed);
		const std::optional<FStringView> rowId = GetText(Map, "id", FieldPath, bMalformed);
		const std::optional<FStringView> hint = GetText(Map, "path", FieldPath, bMalformed);
		if (bMalformed)
		{
			return;
		}

		SEdgeDecl edge;
		edge.FromSub = FromSub;
		edge.Target.Guid = *guid;
		edge.Flags = EDepFlags::Schemaless;
		edge.FieldPath = FString(FieldPath);
		if (sub && row)
		{
			Report(ESeverity::Warning, Map, FieldPath, "the reference has both 'sub' and 'row': it is not recorded");
			return;
		}
		if (sub)
		{
			std::optional<uint64> subId;
			if (sub->StartsWith('$'))
			{
				subId = importers::ParseRowIdPin(*sub);
			}
			else if (sub->Contains(':'))
			{
				subId = MakeSubId(*sub);
			}
			if (!subId)
			{
				Report(
					ESeverity::Warning, Map.FindChild("sub"), FieldPath,
					FString::Format(
						"the sub-asset '{}' is neither a label (kind:name) nor $ and 16 hex digits: the reference is not recorded",
						*sub));
				return;
			}
			edge.Target.SubId = *subId != 0u ? *subId : 1u;
		}
		else if (row)
		{
			std::optional<uint64> subId;
			if (rowId)
			{
				subId = importers::ParseRowIdPin(*rowId);
				if (!subId)
				{
					Report(
						ESeverity::Warning, Map.FindChild("id"), FieldPath,
						FString::Format(
							"the row id '{}' is not $ and 16 hex digits: the reference is not recorded", *rowId));
					return;
				}
			}
			else
			{
				subId = MakeSubId(FString::Format("row:{}", *row));
			}
			edge.Target.SubId = *subId != 0u ? *subId : 1u;
			edge.Flags |= EDepFlags::Row;
		}
		if (hint)
		{
			if (IsWellFormedMountPath(*hint))
			{
				edge.TargetPath = FString(*hint);
			}
			else
			{
				Report(
					ESeverity::Warning, Map.FindChild("path"), FieldPath,
					FString::Format("the path hint '{}' is not a mount path: it is ignored", *hint));
			}
		}
		Out.Edges.push_back(std::move(edge));
	}

	const SAnalyzeInput& In;
	SAnalyzeResult& Out;
	importers::CTableRowIds RowIds { 0u };
};
}


void GatherSchemaFree (const reflect::CDataTree& Tree, const SAnalyzeInput& In, SAnalyzeResult& Out)
{
	CSchemaFreeScan(In, Out).Run(Tree);
}
}
