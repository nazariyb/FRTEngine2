#include "Assets/Pipeline/Importers/CsvTableImporter.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <utility>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Gather.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/ImporterUtils.h"
#include "Assets/Pipeline/TreeCache.h"
#include "Assets/Registry/TypeNames.h"
#include "Containers/StringMap.h"
#include "Platform/Platform.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
namespace
{
using reflect::CTypeRegistry;
using reflect::EKind;
using reflect::SFieldInfo;
using reflect::STypeInfo;
using reflect::TypeId;

// How a mapped column's cells are written into the tree.
enum class ECellKind : uint8
{
	Text,     // a string, an enum name, a reference's text form: as the cell holds it
	Number,   // an integer or a float: ReadCsvNumber's spelling for the file's decimal separator
	Bool,     // true or false in any case: lower case
};


/**
 * One node of the column plan: the root, a struct a dotted column steps into (Children), or a column (Column >= 0). Field
 * is the field the node resolved to, and Key that field's current name, whichever spelling the header used (a FormerName
 * flags the record redirected through SCsvMapping::bThroughRedirect), so that two columns naming one field by different
 * spellings meet in one node and the tree spells every field one way.
 */
struct SPlanNode
{
	const SFieldInfo* Field = nullptr;
	FString Key;
	int32 Column = -1;   // into SCsvReadResult::Columns
	ECellKind Kind = ECellKind::Text;
	std::vector<uint32> Children;   // into the plan's nodes
	uint32 Line = 0u;
	uint32 ColumnPos = 0u;
};


// The field Name of Type or of its bases, by name and then by FormerNames (bOutFormer); null if none.
const SFieldInfo* FindField (
	const CTypeRegistry& Registry,
	const STypeInfo& Type,
	FStringView Name,
	bool& bOutFormer) noexcept
{
	for (const STypeInfo* level = &Type; level != nullptr;
		level = level->Base != reflect::InvalidTypeId ? Registry.Get(level->Base) : nullptr)
	{
		for (const SFieldInfo& field : level->Fields)
		{
			if (!reflect::HasAnyFlags(field.Flags, reflect::EFieldFlags::Transient) && field.Name == Name)
			{
				return &field;
			}
		}
		for (const SFieldInfo& field : level->Fields)
		{
			if (!reflect::HasAnyFlags(field.Flags, reflect::EFieldFlags::Transient)
				&& std::find(field.FormerNames.begin(), field.FormerNames.end(), Name) != field.FormerNames.end())
			{
				bOutFormer = true;
				return &field;
			}
		}
	}
	return nullptr;
}

// The type a value of Type holds, optionals unwrapped (an optional cell is a cell that may be empty).
const STypeInfo* Unwrap (const CTypeRegistry& Registry, const STypeInfo* Type) noexcept
{
	while (Type != nullptr && Type->Kind == EKind::Optional)
	{
		Type = Registry.Get(Type->Element);
	}
	return Type;
}

// What a cell cannot hold, in words, for DATA006; empty when a cell can hold a value of Type (then Kind says how).
FString DescribeUnfitKind (const STypeInfo& Type, const SFieldInfo& Field, ECellKind& OutKind)
{
	switch (Type.Kind)
	{
		case EKind::Bool: OutKind = ECellKind::Bool; return FString();
		case EKind::Int8:
		case EKind::Int16:
		case EKind::Int32:
		case EKind::Int64:
		case EKind::UInt8:
		case EKind::UInt16:
		case EKind::UInt32:
		case EKind::UInt64:
		case EKind::Float:
		case EKind::Double: OutKind = ECellKind::Number; return FString();
		case EKind::String:
		case EKind::Enum:
		case EKind::AssetRef:
		case EKind::SoftAssetRef:
		case EKind::RowRef:
		case EKind::SoftRowRef: OutKind = ECellKind::Text; return FString();
		case EKind::Array: return FString(Field.KeyField.IsEmpty() ? "an array" : "a keyed array");
		case EKind::StringMap: return FString("a string map");
		case EKind::Flags: return FString("a set of flags");
		case EKind::Custom: return FString::Format("a {} value", Type.Name);
		default: return FString::Format("a value of kind {}", enum_::ToString(Type.Kind));
	}
}

SDiagnostic MakeColumnDiagnostic (ESeverity Severity, uint32 Code, const reflect::SCsvColumn& Column, FString Message)
{
	SDiagnostic diagnostic;
	diagnostic.Severity = Severity;
	diagnostic.Code = Code;
	diagnostic.Line = Column.Line;
	diagnostic.Column = Column.Column;
	diagnostic.FieldPath = Column.Name;
	diagnostic.Message = std::move(Message);
	return diagnostic;
}

/**
 * Adds Column to the plan (its leaf below the struct nodes of its dotted segments), or reports why it cannot be read
 * (TYPE003, DATA006) and leaves it out.
 */
void PlanColumn (
	const CTypeRegistry& Registry,
	const STypeInfo& RowType,
	const reflect::SCsvColumn& Column,
	int32 ColumnIndex,
	std::vector<SPlanNode>& Nodes,
	std::vector<SDiagnostic>& Out,
	bool& bOutFormer)
{
	const FStringView name = Column.Name.View();
	const STypeInfo* level = &RowType;
	uint32 parent = 0u;
	uint32 start = 0u;
	FString walked;
	bool bAnyFormer = false;   // a segment named its field by a FormerName
	while (true)
	{
		const uint32 dot = name.Find('.', start);
		const bool bLast = dot == FStringView::NotFound;
		const FStringView segment = bLast ? name.RightChop(start) : name.Mid(start, dot - start);
		bool bFormer = false;
		const SFieldInfo* field = segment.IsEmpty() ? nullptr : FindField(Registry, *level, segment, bFormer);
		if (field == nullptr)
		{
			Out.push_back(MakeColumnDiagnostic(
				ESeverity::Warning, Type003, Column,
				walked.IsEmpty()
					? FString::Format(
						"the column '{}' names no field of {}: its cells are not read", name, RowType.Name)
					: FString::Format(
						"the column '{}' names no field of {} ({}): its cells are not read", name, level->Name,
						walked)));
			return;
		}
		bAnyFormer = bAnyFormer || bFormer;
		walked += walked.IsEmpty() ? FString(field->Name) : FString::Format(".{}", field->Name);
		const STypeInfo* type = Unwrap(Registry, Registry.Get(field->Type));
		if (type == nullptr)
		{
			Out.push_back(MakeColumnDiagnostic(
				ESeverity::Warning, Type003, Column,
				FString::Format("the column '{}' names a field of an unknown type: its cells are not read", name)));
			return;
		}
		if (!bLast)
		{
			if (type->Kind != EKind::Struct)
			{
				ECellKind ignored = ECellKind::Text;
				const FString unfit = DescribeUnfitKind(*type, *field, ignored);
				if (unfit.IsEmpty())
				{
					Out.push_back(MakeColumnDiagnostic(
						ESeverity::Warning, Type003, Column,
						FString::Format(
							"the column '{}' steps into {}, which holds no fields: its cells are not read", name,
							walked)));
				}
				else
				{
					Out.push_back(MakeColumnDiagnostic(
						ESeverity::Error, Data006, Column,
						FString::Format(
							"the column '{}' steps into {}, {}, "
							"which a CSV cell cannot hold: write this table as a .frt document",
							name, walked, unfit)));
				}
				return;
			}
			// The struct node of this segment's field, shared by every column below it (by any spelling of the field).
			uint32 child = 0u;
			bool bFound = false;
			for (const uint32 existing : Nodes[parent].Children)
			{
				if (Nodes[existing].Column < 0 && Nodes[existing].Field == field)
				{
					child = existing;
					bFound = true;
					break;
				}
			}
			if (!bFound)
			{
				child = static_cast<uint32>(Nodes.size());
				SPlanNode& node = Nodes.emplace_back();
				node.Field = field;
				node.Key = FString(field->Name);
				node.Line = Column.Line;
				node.ColumnPos = Column.Column;
				Nodes[parent].Children.push_back(child);
			}
			parent = child;
			level = type;
			start = dot + 1u;
			continue;
		}

		ECellKind kind = ECellKind::Text;
		const FString unfit = type->Kind == EKind::Struct ? FString() : DescribeUnfitKind(*type, *field, kind);
		if (type->Kind == EKind::Struct)
		{
			Out.push_back(MakeColumnDiagnostic(
				ESeverity::Error, Data006, Column,
				FString::Format(
					"the column '{}' names {}, a struct, which a CSV "
					"cell cannot hold: give each of its fields a column of its own ('{}.<field>')",
					name, walked, name)));
			return;
		}
		if (!unfit.IsEmpty())
		{
			Out.push_back(MakeColumnDiagnostic(
				ESeverity::Error, Data006, Column,
				FString::Format(
					"the column '{}' names {}, {}, which a CSV cell "
					"cannot hold: write this table as a .frt document",
					name, walked, unfit)));
			return;
		}
		// A second column of one field (the codec already dropped a repeated spelling; this is another one, a FormerName).
		for (const uint32 existing : Nodes[parent].Children)
		{
			if (Nodes[existing].Field == field)
			{
				Out.push_back(MakeColumnDiagnostic(
					ESeverity::Warning, Type003, Column,
					FString::Format(
						"the column '{}' repeats the column of field {}: its cells are not read", name, walked)));
				return;
			}
		}
		bOutFormer = bOutFormer || bAnyFormer;
		const uint32 leaf = static_cast<uint32>(Nodes.size());
		SPlanNode& node = Nodes.emplace_back();
		node.Field = field;
		node.Key = FString(field->Name);
		node.Column = ColumnIndex;
		node.Kind = kind;
		node.Line = Column.Line;
		node.ColumnPos = Column.Column;
		Nodes[parent].Children.push_back(leaf);
		return;
	}
}

// True when a column below Node has a cell in the row (Cells: per column, invalid when absent).
bool HasCells (const std::vector<SPlanNode>& Nodes, uint32 Node, const std::vector<reflect::HDataNode>& Cells) noexcept
{
	const SPlanNode& node = Nodes[Node];
	if (node.Column >= 0)
	{
		return Cells[static_cast<uint32>(node.Column)].IsValid();
	}
	return std::any_of(
		node.Children.begin(), node.Children.end(), [&] (uint32 Child) { return HasCells(Nodes, Child, Cells); });
}

// The first cell below Node, for a struct map's position.
reflect::HDataNode FirstCell (
	const std::vector<SPlanNode>& Nodes,
	uint32 Node,
	const std::vector<reflect::HDataNode>& Cells) noexcept
{
	const SPlanNode& node = Nodes[Node];
	if (node.Column >= 0)
	{
		return Cells[static_cast<uint32>(node.Column)];
	}
	for (const uint32 child : node.Children)
	{
		if (const reflect::HDataNode cell = FirstCell(Nodes, child, Cells); cell.IsValid())
		{
			return cell;
		}
	}
	return reflect::HDataNode();
}

void EmitChildren (
	const std::vector<SPlanNode>& Nodes,
	uint32 Node,
	const std::vector<reflect::HDataNode>& Cells,
	char DecimalSeparator,
	reflect::CDataTreeBuilder& Builder,
	FString& Scratch)
{
	for (const uint32 child : Nodes[Node].Children)
	{
		const SPlanNode& node = Nodes[child];
		if (node.Column < 0)
		{
			if (!HasCells(Nodes, child, Cells))
			{
				continue;
			}
			const reflect::HDataNode first = FirstCell(Nodes, child, Cells);
			Builder.Key(node.Key, first.GetLine(), first.GetColumn());
			Builder.BeginMap(first.GetLine(), first.GetColumn());
			EmitChildren(Nodes, child, Cells, DecimalSeparator, Builder, Scratch);
			Builder.End();
			continue;
		}
		const reflect::HDataNode cell = Cells[static_cast<uint32>(node.Column)];
		if (!cell.IsValid())
		{
			continue;
		}
		const FStringView text = cell.GetText();
		Builder.Key(node.Key, cell.GetLine(), cell.GetColumn());
		if (node.Kind == ECellKind::Number && reflect::ReadCsvNumber(text, DecimalSeparator, Scratch))
		{
			Builder.Scalar(Scratch, reflect::EScalarStyle::Plain, cell.GetLine(), cell.GetColumn());
		}
		else if (node.Kind == ECellKind::Bool
			&& (text.Equals<ESearchCase::IgnoreCaseAscii>("true")
				|| text.Equals<ESearchCase::IgnoreCaseAscii>("false")))
		{
			Builder.Scalar(
				text.Equals<ESearchCase::IgnoreCaseAscii>("true") ? FStringView("true") : FStringView("false"),
				reflect::EScalarStyle::Plain, cell.GetLine(), cell.GetColumn());
		}
		else
		{
			Builder.Scalar(text, cell.GetScalarStyle(), cell.GetLine(), cell.GetColumn());
		}
	}
}

/**
 * Points Diagnostic (a problem of the settings field Field, FieldPath Settings.<Field>) at the file that sets the field,
 * which is what a person edits to fix it: the resolver's provenance when it kept one (`explain` asks for it; a scan's
 * resolution does not), else the file's `.meta` when its Settings hold the field (at the key's line), read only now, on
 * this error path. False when neither says: a rule or the field's default sets it, and Diagnostic keeps naming the CSV.
 * The meta's line is what it was at this Analyze: a meta edit that changes no setting does not analyze the file again,
 * so the stored problem keeps the old line until something else does (CsvTableImporter.h).
 */
bool LocateSetting (
	const SAnalyzeInput& In,
	const SResolvedSettings& Settings,
	FStringView Field,
	SDiagnostic& Diagnostic)
{
	if (Settings.Table != nullptr)
	{
		for (const SSettingValue& value : Settings.Values)
		{
			if (value.Field < Settings.Table->Fields.size()
				&& Settings.Table->Fields[value.Field].Name.Equals<ESearchCase::IgnoreCase>(Field)
				&& !value.Source.File.IsEmpty())
			{
				Diagnostic.File = value.Source.File;
				Diagnostic.Line = value.Source.Line;
				Diagnostic.Column = 0u;
				return true;
			}
		}
	}
	if (In.Path.empty())
	{
		return false;
	}
	std::filesystem::path metaPath = In.Path;
	metaPath += ".meta";
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(metaPath);
	if (!bytes.has_value() || bytes->size() > 0xFFFFFFFFull)
	{
		return false;
	}
	SMetaParseResult meta;
	ParseMeta(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())), meta);
	for (const reflect::SDataChild& child : meta.Meta.Settings.GetRoot().GetChildren())
	{
		if (child.Key.Equals<ESearchCase::IgnoreCase>(Field))
		{
			Diagnostic.File = GetMetaPath(In.SourceFile);
			Diagnostic.Line = child.KeyLine;
			Diagnostic.Column = child.KeyColumn;
			return true;
		}
	}
	return false;
}

// A DATA008 error at the settings field Field (LocateSetting: the meta or rule to fix, not the CSV): the table is not read.
void ReportSetting (
	const SAnalyzeInput& In,
	const SResolvedSettings& Settings,
	SAnalyzeResult& Out,
	FStringView Field,
	FString Message)
{
	SDiagnostic diagnostic = importers::MakeFileDiagnostic(
		In, ESeverity::Error, FString::Format("{}: the table is not read", Message), Data008);
	diagnostic.FieldPath = FString::Format("Settings.{}", Field);
	if (!LocateSetting(In, Settings, Field, diagnostic))
	{
		diagnostic.Message += FString::Format(
			" (not in the file's meta: a rule or the default sets {}; `FRT.bat assets explain {}` says which)", Field,
			In.FileMountPath);
	}
	Out.Diagnostics.push_back(std::move(diagnostic));
}

// One character of a settings field (Delimiter, DecimalSeparator), or nullopt with an error in Out.
std::optional<char> ReadSettingChar (
	const SResolvedSettings& Settings,
	FStringView Field,
	char Default,
	const SAnalyzeInput& In,
	SAnalyzeResult& Out)
{
	if (Settings.Table == nullptr)
	{
		return Default;   // no settings resolved (a test calling Analyze directly): the type's defaults
	}
	const FStringView text = FindSettingValue(Settings, Field);
	if (text.Len() == 1u)
	{
		return text[0];
	}
	ReportSetting(
		In, Settings, Out, Field, FString::Format("the setting {} must be one character, not '{}'", Field, text));
	return std::nullopt;
}

/**
 * The Delimiter and the DecimalSeparator, checked as the codec checks them (ReadCsv refuses the same values) but reported
 * at the setting that is wrong. False with the error in Out.
 */
bool ReadSeparators (
	const SResolvedSettings& Settings,
	const SAnalyzeInput& In,
	SAnalyzeResult& Out,
	char& OutDelimiter,
	char& OutDecimal)
{
	const std::optional<char> delimiter = ReadSettingChar(Settings, "Delimiter", ',', In, Out);
	const std::optional<char> decimal = ReadSettingChar(Settings, "DecimalSeparator", '.', In, Out);
	if (!delimiter.has_value() || !decimal.has_value())
	{
		return false;
	}
	if (*delimiter == '"' || *delimiter == '\r' || *delimiter == '\n' || *delimiter == '\0')
	{
		ReportSetting(
			In, Settings, Out, "Delimiter", FString("the setting Delimiter cannot be a quote or a line break"));
		return false;
	}
	if (*decimal != '.' && *decimal != ',')
	{
		ReportSetting(
			In, Settings, Out, "DecimalSeparator",
			FString::Format("the setting DecimalSeparator is '.' or ',', not '{}'", *decimal));
		return false;
	}
	if (*delimiter == *decimal)
	{
		ReportSetting(
			In, Settings, Out, "Delimiter",
			FString::Format(
				"the settings Delimiter and DecimalSeparator are both '{}' (a file with decimal commas "
				"is delimited by ';')",
				*delimiter));
		return false;
	}
	OutDelimiter = *delimiter;
	OutDecimal = *decimal;
	return true;
}

// True when ReadCsv failed for KeyColumn: a name the header (Csv's columns, read before the failure) does not have.
bool IsKeyColumnMissing (FStringView KeyColumn, const reflect::SCsvReadResult& Csv) noexcept
{
	return !KeyColumn.IsEmpty() && !Csv.Columns.empty()
		&& std::none_of(
			Csv.Columns.begin(), Csv.Columns.end(),
			[KeyColumn] (const reflect::SCsvColumn& Column) { return Column.Name.View() == KeyColumn; });
}


/**
 * `.csv` data tables (CsvTableImporter.h). Settings: frt.CsvTableSettings.
 */
class CCsvTableImporter final : public IAssetImporter
{
public:
	virtual const SImporterDesc& GetInfo () const noexcept override
	{
		static const SImporterDesc* const desc = FindImporter("DataTable.Csv");
		return *desc;
	}

	virtual bool Analyze (
		const SAnalyzeInput& In,
		const SResolvedSettings& Settings,
		SAnalyzeResult& Out) const override
	{
		static const SAnalyzeContext noContext;
		const SAnalyzeContext& context = In.Context != nullptr ? *In.Context : noContext;
		const TypeId table = reflect::core_types::Get().DataTable;
		Out.Type = table;
		Out.AssetType = EAssetTypeIndex::DataTable;
		Out.Flags |= ERecordFlags::Primary;
		Out.PrimaryName = FString(GetAssetStem(GetMountPathLeaf(In.FileMountPath)));

		std::optional<std::vector<uint8>> bytes = importers::ReadWholeFileHashed(In, Out, MaxCsvTableBytes);
		if (!bytes.has_value())
		{
			return false;
		}
		if (!context.Includes(table))
		{
			return true;   // TypeExcluded (the registry flags it): registered, never read further
		}
		char delimiter = ',';
		char decimal = '.';
		if (!ReadSeparators(Settings, In, Out, delimiter, decimal))
		{
			return false;
		}

		// The text: UTF-16 (Excel's "Unicode Text") transcoded with a DATA008 warning, as the codec warns about a UTF-8
		// byte order mark; anything else as stored, so that the codec sees that mark. The bytes go as soon as the text holds
		// them, so a big table is not held twice.
		const bool bUtf16 = bytes->size() >= 2u
			&& (((*bytes)[0] == 0xFFu && (*bytes)[1] == 0xFEu) || ((*bytes)[0] == 0xFEu && (*bytes)[1] == 0xFFu));
		std::optional<FString> text;
		if (bUtf16)
		{
			const size_t before = Out.Diagnostics.size();
			text = importers::DecodeSourceText(std::move(*bytes), In, Out);
			for (size_t i = before; i < Out.Diagnostics.size(); ++i)
			{
				Out.Diagnostics[i].Code = Out.Diagnostics[i].Code != 0u ? Out.Diagnostics[i].Code : Data008;   // bytes that are no text
			}
			if (text.has_value())
			{
				SDiagnostic warning = importers::MakeFileDiagnostic(
					In, ESeverity::Warning,
					"the file is UTF-16 text; FRT's text files are UTF-8 without a byte order mark (save the CSV as UTF-8)",
					Data008);
				warning.Line = 1u;
				warning.Column = 1u;
				Out.Diagnostics.push_back(std::move(warning));
			}
		}
		else if (bytes->size() <= 0xFFFFFFFFull)
		{
			text =
				FString(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())));
		}
		bytes.reset();
		if (!text.has_value())
		{
			return false;
		}
		if (!text->IsValidUtf8())
		{
			Out.Diagnostics.push_back(importers::MakeFileDiagnostic(
				In, ESeverity::Error, "the file is not UTF-8 text (save the CSV as UTF-8): the table is not read",
				Data008));
			return false;
		}

		reflect::SCsvReadOptions options;
		options.Delimiter = delimiter;
		options.DecimalSeparator = decimal;
		options.KeyColumn = FindSettingValue(Settings, "KeyColumn");
		reflect::SCsvReadResult csv;
		const bool bRead = reflect::ReadCsv(text->View(), options, csv);
		text.reset();   // the codec's tree holds its own copy of every cell
		if (!bRead && IsKeyColumnMissing(options.KeyColumn, csv) && !csv.Diagnostics.empty())
		{
			csv.Diagnostics.back().FieldPath = FString("Settings.KeyColumn");   // the codec's failure, at the setting to fix
		}
		const bool bKeyColumnMissing = !bRead && IsKeyColumnMissing(options.KeyColumn, csv) && !csv.Diagnostics.empty();
		const size_t codecDiagnostics = Out.Diagnostics.size() + csv.Diagnostics.size();
		AppendDiagnostics(std::move(csv.Diagnostics), In, Out);
		if (bKeyColumnMissing)
		{
			(void)LocateSetting(In, Settings, "KeyColumn", Out.Diagnostics.back());
		}
		if (!bRead)
		{
			return false;
		}

		// The row type (§3.6: the RowType setting).
		const FStringView rowTypeName = FindSettingValue(Settings, "RowType");
		bool bRedirect = false;
		const STypeInfo* rowType = rowTypeName.IsEmpty() ? nullptr : FindBoundType(rowTypeName, &bRedirect);
		FString problem;
		bool bUnknownName = false;
		if (rowTypeName.IsEmpty())
		{
			problem = FString(
				"the table has no RowType setting (frt.CsvTableSettings): its rows are gathered without their type");
		}
		else if (rowType == nullptr)
		{
			bUnknownName = true;
			problem = FString::Format(
				"the RowType setting names no registered type '{}' (the game module not built or loaded, the type removed or "
				"renamed, a typo)",
				rowTypeName);
		}
		else if (rowType->Role != reflect::ETypeRole::TableRow || rowType->Kind != EKind::Struct)
		{
			problem = FString::Format("the RowType setting: {} is no row type (role TableRow)", rowType->Name);
		}
		if (!problem.IsEmpty())
		{
			SDiagnostic diagnostic = importers::MakeFileDiagnostic(
				In, ESeverity::Error, FString::Format("{}: the data is preserved", problem), Type001);
			diagnostic.FieldPath = FString("Settings.RowType");
			(void)LocateSetting(In, Settings, "RowType", diagnostic);
			Out.Diagnostics.push_back(std::move(diagnostic));
			Out.Flags |= ERecordFlags::Schemaless;
			if (bUnknownName)
			{
				Out.Flags |= ERecordFlags::StaleTags;
			}
			GatherSchemaFree(MakeSchemaFreeTree(csv.Tree), In, Out);
			DropRepeatedRowProblems(codecDiagnostics, Out);
			return true;
		}

		SCsvMapping mapping;
		SDiagnostic error;
		if (!MapCsvColumns(csv, rowType->Id, decimal, mapping, &error))
		{
			Out.Diagnostics.push_back(importers::MakeFileDiagnostic(
				In, ESeverity::Error,
				FString::Format("the table could not be mapped to {}: {}", rowType->Name, error.Message), 0u));
			return false;
		}
		AppendDiagnostics(std::move(mapping.Diagnostics), In, Out);
		bRedirect = bRedirect || mapping.bThroughRedirect;
		GatherFromTree(table, rowType->Id, mapping.Tree, In, Out);
		if (context.TreeCache != nullptr && Out.ContentHash.has_value())
		{
			// For the Data Browser's slow columns (CsvTableImporter.h step 6); a failed write only costs them a "?".
			const uint64 stamp = MakeAnalyzeStamp(GetInfo().AnalyzeVersion, Settings.AnalyzeHash);
			(void)context.TreeCache->Put(
				MakeCsvTreeKey(*Out.ContentHash, stamp, rowType->Schema.SchemaHashDev), mapping.Tree);
		}
		DropRepeatedRowProblems(codecDiagnostics, Out);
		Out.bThroughRedirect = Out.bThroughRedirect || bRedirect;
		if (Out.bComputedTagsDeferred)
		{
			Out.DeferredRowType = rowType->Id;
			Out.DeferredTree = std::make_shared<const reflect::CDataTree>(std::move(mapping.Tree));
		}
		return true;
	}

	// The builder of its table (M7 decision 21: Core's importers name their own builds): DataTable, which reads what the
	// Translate step below wrote - for a record of asset type frt.DataTable, as GetImporterBuilds' Core routing named it.
	virtual void GetBuilds (const SAnalyzeResult& Analysis, std::vector<SBuildRequest>& Out) const override
	{
		if (Analysis.AssetType == EAssetTypeIndex::DataTable)
		{
			Out.push_back(SBuildRequest { DataTableBuilderName, 0u });
		}
	}

	virtual EBuildResult Translate (
		IBuildContext& Context,
		const SResolvedSettings& Settings,
		SBuildOutputs& Out) const override
	{
		if (Context.IsCancelled())
		{
			return EBuildResult::Cancelled;
		}
		reflect::CDataTree table;
		if (!TranslateCsvTable(Context, Settings, table))
		{
			return EBuildResult::Failed;
		}
		// DataTree.cpp, which writes the form, is a source of this step's row and DataTree.h, which numbers it, is not: a new
		// number fails here, in a file that is, so the step gets a new version with it.
		static_assert(
			reflect::CDataTree::BinaryVersion == 1u,
			"the stored intermediate has a new form: Translate:DataTable.Csv needs a new version");
		table.Serialize(Out.Add("Intermediate"));
		return EBuildResult::Ok;
	}

private:
	// The codec's and the mapping's problems, which name neither the file nor its source: In's.
	static void AppendDiagnostics (std::vector<SDiagnostic>&& Diagnostics, const SAnalyzeInput& In, SAnalyzeResult& Out)
	{
		for (SDiagnostic& diagnostic : Diagnostics)
		{
			diagnostic.Subject = In.FileMountPath;
			diagnostic.File = In.SourceFile;
			Out.Diagnostics.push_back(std::move(diagnostic));
		}
	}

	/**
	 * The codec reports a key that differs from an earlier one only in case and keeps both rows; the row-id rule of the
	 * gather reports the same key again (and registers only the first). One problem per row key: the gather's, which says
	 * what became of the row.
	 */
	static void DropRepeatedRowProblems (size_t CodecEnd, SAnalyzeResult& Out)
	{
		FStringSet gathered;   // a set: a big table with a poor key column has about as many problems as rows
		for (size_t i = CodecEnd; i < Out.Diagnostics.size(); ++i)
		{
			if (Out.Diagnostics[i].Code == Row001)
			{
				gathered.insert(Out.Diagnostics[i].FieldPath);
			}
		}
		if (gathered.empty())
		{
			return;
		}
		size_t index = 0u;
		std::erase_if(Out.Diagnostics, [&] (const SDiagnostic& Diagnostic)
		{
			const bool bCodec = index++ < CodecEnd;
			return bCodec && Diagnostic.Code == Row001 && gathered.contains(Diagnostic.FieldPath);
		});
	}

	// The codec's rows under a `$type: frt.DataTable` root, the shape the schema-free scan reads rows from.
	static reflect::CDataTree MakeSchemaFreeTree (const reflect::CDataTree& Rows)
	{
		reflect::CDataTreeBuilder builder;
		builder.BeginMap(1u, 1u);
		builder.Key("$type", 1u, 1u);
		builder.Scalar(reflect::core_types::DataTableName, reflect::EScalarStyle::Plain, 1u, 1u);
		const reflect::HDataNode rows = Rows.GetRoot().FindChild("Rows");
		builder.Key("Rows", rows.GetLine(), rows.GetColumn());
		(void)builder.Subtree(rows);
		builder.End();
		reflect::CDataTree tree;
		(void)builder.Finish(tree);
		return tree;
	}
};
}


namespace
{
// A Translate problem about the step's asset, at FieldPath.
void ReportTranslate (
	IBuildContext& Context,
	ESeverity Severity,
	uint32 Code,
	FString Message,
	FStringView FieldPath = FStringView())
{
	SDiagnostic diagnostic;
	diagnostic.Severity = Severity;
	diagnostic.Code = Code;
	diagnostic.Subject = FString(Context.GetAsset().MountPath);
	diagnostic.FieldPath = FString(FieldPath);
	diagnostic.Message = std::move(Message);
	Context.Report(diagnostic);
}

/**
 * The effective text of Settings' field Name for Translate, found as ImporterTable.h's FindSettingValue finds it (the field
 * by its name under the portable fold, then its value; empty when there is none). Here because Translate's output depends
 * on the lookup and this file is a source of the Translate step's row (Translate:DataTable.Csv, Assets/BuilderVersions.inl),
 * while ImporterTable.cpp, which holds the importer registry's globals, is not.
 */
FStringView FindTranslateSetting (const SResolvedSettings& Settings, FStringView Name) noexcept
{
	if (Settings.Table == nullptr)
	{
		return FStringView();
	}
	const SStringEqualIgnoreCase equal;
	for (const SSettingValue& value : Settings.Values)
	{
		if (value.Field < Settings.Table->Fields.size() && equal(Name, Settings.Table->Fields[value.Field].Name))
		{
			return value.Text;
		}
	}
	return FStringView();
}

// One character of a settings field for Translate (the type's default without settings); nullopt after a DATA008.
std::optional<char> ReadTranslateChar (
	IBuildContext& Context,
	const SResolvedSettings& Settings,
	FStringView Field,
	char Default)
{
	if (Settings.Table == nullptr)
	{
		return Default;
	}
	const FStringView text = FindTranslateSetting(Settings, Field);
	if (text.Len() == 1u)
	{
		return text[0];
	}
	ReportTranslate(
		Context, ESeverity::Error, Data008,
		FString::Format("the setting {} must be one character, not '{}'", Field, text),
		FString::Format("Settings.{}", Field).View());
	return std::nullopt;
}
}


bool TranslateCsvTable (IBuildContext& Context, const SResolvedSettings& Settings, reflect::CDataTree& Out)
{
	Out = reflect::CDataTree();
	const std::span<const uint8> bytes = Context.ReadSource();
	if (bytes.size() > MaxCsvTableBytes)
	{
		ReportTranslate(
			Context, ESeverity::Error, Data008, FString::Format("the table is larger than {} bytes", MaxCsvTableBytes));
		return false;
	}
	// The text as Analyze reads it: UTF-16 transcoded, anything else as stored (the codec warns about a byte order mark).
	FString raw(FStringView(reinterpret_cast<const char*>(bytes.data()), static_cast<uint32>(bytes.size())));
	const bool bUtf16 =
		bytes.size() >= 2u && ((bytes[0] == 0xFFu && bytes[1] == 0xFEu) || (bytes[0] == 0xFEu && bytes[1] == 0xFFu));
	std::optional<FString> text =
		bUtf16 ? platform::DecodeTextFile(std::move(raw)) : std::optional<FString>(std::move(raw));
	if (!text.has_value() || !text->IsValidUtf8())
	{
		ReportTranslate(
			Context, ESeverity::Error, Data008,
			FString("the file is not UTF-8 text (save the CSV as UTF-8): the table is not read"));
		return false;
	}
	const std::optional<char> delimiter = ReadTranslateChar(Context, Settings, "Delimiter", ',');
	const std::optional<char> decimal = ReadTranslateChar(Context, Settings, "DecimalSeparator", '.');
	if (!delimiter.has_value() || !decimal.has_value())
	{
		return false;
	}
	reflect::SCsvReadOptions options;
	options.Delimiter = *delimiter;
	options.DecimalSeparator = *decimal;
	options.KeyColumn = FindTranslateSetting(Settings, "KeyColumn");
	reflect::SCsvReadResult csv;
	const bool bRead = reflect::ReadCsv(text->View(), options, csv);
	text.reset();
	// Every codec problem, ROW001 included: a row the codec does not read (no key, or a key that repeats an earlier row's)
	// is gone from the tree, so no later check could report it, and a case-only twin fails here as the builder would fail
	// it. An error fails the step: a build never writes a table that lost or misread rows.
	bool bErrors = false;
	for (SDiagnostic& diagnostic : csv.Diagnostics)
	{
		bErrors = bErrors || diagnostic.Severity == ESeverity::Error;
		diagnostic.Subject = FString(Context.GetAsset().MountPath);
		Context.Report(diagnostic);
	}
	if (!bRead || bErrors)
	{
		if (!bErrors)
		{
			ReportTranslate(Context, ESeverity::Error, Data008, FString("the CSV cannot be read as a table"));
		}
		return false;
	}

	const FStringView rowTypeName = FindTranslateSetting(Settings, "RowType");
	const TypeId rowTypeId = rowTypeName.IsEmpty() ? reflect::InvalidTypeId : Context.GetType(rowTypeName);
	const STypeInfo* const rowType =
		rowTypeId != reflect::InvalidTypeId ? CTypeRegistry::Get().Get(rowTypeId) : nullptr;
	if (rowType == nullptr || !rowType->bBound || rowType->Role != reflect::ETypeRole::TableRow
		|| rowType->Kind != EKind::Struct)
	{
		ReportTranslate(
			Context, ESeverity::Error, Type001,
			rowTypeName.IsEmpty()
				? FString("the table has no RowType setting (frt.CsvTableSettings)")
				: FString::Format("the RowType setting '{}' names no bound row type (role TableRow)", rowTypeName),
			"Settings.RowType");
		return false;
	}
	SCsvMapping mapping;
	SDiagnostic error;
	if (!MapCsvColumns(csv, rowTypeId, *decimal, mapping, &error))
	{
		ReportTranslate(
			Context, ESeverity::Error, 0u,
			FString::Format("the table could not be mapped to {}: {}", rowType->Name, error.Message));
		return false;
	}
	for (SDiagnostic& diagnostic : mapping.Diagnostics)
	{
		diagnostic.Subject = FString(Context.GetAsset().MountPath);
		Context.Report(diagnostic);
	}

	// The document shape of an equal `.frt` table: $type, $rowType (the type's current name), Rows.
	reflect::CDataTreeBuilder builder;
	const reflect::HDataNode rows = mapping.Tree.GetRoot().FindChild("Rows");
	builder.BeginMap(1u, 1u);
	builder.Key("$type", 1u, 1u);
	builder.Scalar(reflect::core_types::DataTableName, reflect::EScalarStyle::Plain, 1u, 1u);
	builder.Key("$rowType", 1u, 1u);
	builder.Scalar(rowType->Name, reflect::EScalarStyle::Plain, 1u, 1u);
	builder.Key("Rows", rows.GetLine(), rows.GetColumn());
	(void)builder.Subtree(rows);
	builder.End();
	if (!builder.Finish(Out, &error))
	{
		ReportTranslate(
			Context, ESeverity::Error, 0u, FString::Format("the table document could not be built: {}", error.Message));
		return false;
	}
	return true;
}

hash::SContentHash MakeCsvTreeKey (
	const hash::SContentHash& ContentHash,
	uint64 AnalyzeStamp,
	const hash::SContentHash& RowSchemaHash) noexcept
{
	std::array<uint8, sizeof(ContentHash.Bytes) + sizeof(uint64) + sizeof(RowSchemaHash.Bytes)> input {};
	uint8* at = input.data();
	std::memcpy(at, ContentHash.Bytes, sizeof(ContentHash.Bytes));
	at += sizeof(ContentHash.Bytes);
	for (uint32 i = 0u; i < sizeof(uint64); ++i)
	{
		*at++ = static_cast<uint8>(AnalyzeStamp >> (8u * i));   // little-endian
	}
	std::memcpy(at, RowSchemaHash.Bytes, sizeof(RowSchemaHash.Bytes));
	hash::SContentHash key;
	uint32 filled = 0u;
	for (uint64 seed = 0u; filled < sizeof(key.Bytes); ++seed)
	{
		const uint64 part = hash::Xxh3_64(input, seed);
		for (uint32 i = 0u; i < sizeof(uint64) && filled < sizeof(key.Bytes); ++i)
		{
			key.Bytes[filled++] = static_cast<uint8>(part >> (8u * i));
		}
	}
	return key;
}

bool MapCsvColumns (
	const reflect::SCsvReadResult& Csv,
	TypeId RowType,
	char DecimalSeparator,
	SCsvMapping& Out,
	SDiagnostic* OutError)
{
	Out = SCsvMapping {};
	const CTypeRegistry& registry = CTypeRegistry::Get();
	const STypeInfo* rowType = registry.Get(RowType);
	if (rowType == nullptr)
	{
		if (OutError != nullptr)
		{
			OutError->Message = FString("no such row type");
		}
		return false;
	}

	// The plan: node 0 is the row; every readable column a leaf below it, through the struct nodes of its dots.
	std::vector<SPlanNode> nodes(1u);
	for (uint32 i = 0u; i < Csv.Columns.size(); ++i)
	{
		if (i != Csv.KeyColumnIndex && !Csv.Columns[i].Name.IsEmpty())
		{
			PlanColumn(
				registry, *rowType, Csv.Columns[i], static_cast<int32>(i), nodes, Out.Diagnostics,
				Out.bThroughRedirect);
		}
	}
	TStringMap<uint32> columnOf;
	for (uint32 i = 0u; i < Csv.Columns.size(); ++i)
	{
		columnOf.try_emplace(Csv.Columns[i].Name, i);
	}

	reflect::CDataTreeBuilder builder;
	const reflect::HDataNode rows = Csv.Tree.GetRoot().FindChild("Rows");
	builder.BeginMap(1u, 1u);
	builder.Key("Rows", rows.GetLine(), rows.GetColumn());
	builder.BeginMap(rows.GetLine(), rows.GetColumn());
	std::vector<reflect::HDataNode> cells(Csv.Columns.size());
	FString scratch;
	for (const reflect::SDataChild& row : rows.GetChildren())
	{
		std::fill(cells.begin(), cells.end(), reflect::HDataNode());
		for (const reflect::SDataChild& cell : row.Value.GetChildren())
		{
			if (const auto found = columnOf.find(cell.Key); found != columnOf.end())
			{
				cells[found->second] = cell.Value;
			}
		}
		builder.Key(row.Key, row.KeyLine, row.KeyColumn);
		builder.BeginMap(row.Value.GetLine(), row.Value.GetColumn());
		EmitChildren(nodes, 0u, cells, DecimalSeparator, builder, scratch);
		builder.End();
	}
	builder.End();
	builder.End();
	return builder.Finish(Out.Tree, OutError);
}


namespace importers
{
const IAssetImporter& GetCsvTableImporter () noexcept
{
	static const CCsvTableImporter importer;
	return importer;
}
}
}
