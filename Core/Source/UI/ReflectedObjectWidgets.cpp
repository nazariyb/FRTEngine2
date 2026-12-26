#include "UI/ReflectedObjectWidgets.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "Assets/Meta/AssetCommands.h"
#include "Reflect/DataTreeArchive.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"


namespace frt::ui
{
namespace
{
constexpr uint32 MaxPreviewBytes = 200u;

void AppendPreview (FString& Out, reflect::HDataNode Node, uint32 Depth)
{
	if (Out.Len() > MaxPreviewBytes || !Node.IsValid())
	{
		return;
	}
	if (Node.IsNull())
	{
		Out += '~';
		return;
	}
	if (Node.IsScalar() || Node.IsRaw())
	{
		Out += Node.GetText();
		return;
	}
	if (Depth >= reflect::MaxWalkDepth)
	{
		Out += "...";
		return;
	}
	const bool bMap = Node.IsMap();
	Out += bMap ? "{ " : "[ ";
	for (uint32 i = 0u; i < Node.GetCount() && Out.Len() <= MaxPreviewBytes; ++i)
	{
		if (i != 0u)
		{
			Out += ", ";
		}
		if (bMap)
		{
			Out += Node.GetKey(i);
			Out += ": ";
		}
		AppendPreview(Out, Node.GetValue(i), Depth + 1u);
	}
	Out += bMap ? " }" : " ]";
}
}


FString FormatReflectedValue (reflect::HDataNode Value)
{
	FString text;
	AppendPreview(text, Value, 0u);
	if (text.Len() > MaxPreviewBytes)
	{
		text = FString(text.View().Left(MaxPreviewBytes));
		text += "...";
	}
	return text;
}


FString FormatReference (const ReferenceCell_D& Cell, const IReferenceTextResolver* References)
{
	const reflect::STypeInfo* const target = reflect::CTypeRegistry::Get().Get(Cell.Target);
	const FString type = FString::Format(
		"({}{})", target != nullptr ? FStringView(target->Name) : FStringView("?"), Cell.bRow ? " row" : "");
	if (Cell.Ref.IsNull())
	{
		return FString::Format("None {}", type);
	}
	FString where = References != nullptr ? References->Describe(Cell.Ref) : FString();
	if (where.IsEmpty())
	{
		where = Cell.Ref.Path.IsEmpty() ? Cell.Ref.Id.Guid.ToString() : Cell.Ref.Path;
		if (Cell.Ref.IsRow())
		{
			where += FString::Format("#{}", Cell.Ref.Row);
		}
	}
	return FString::Format("{} {}", where, type);
}
}


#if !defined(FRT_HEADLESS)

#include "imgui.h"

#include "UI/ImGuiString.h"


namespace frt::ui
{
namespace
{
using reflect::CDataTree;
using reflect::CDataTreeBuilder;
using reflect::EKind;
using reflect::EReflectedEditOp;
using reflect::HDataNode;
using reflect::SFieldInfo;
using reflect::SReflectedEdit;
using reflect::SReflectedField;
using reflect::STypeInfo;
using reflect::TypeId;

const ImVec4 ProblemColor(1.0f, 0.45f, 0.35f, 1.0f);
const ImVec4 WarningColor(1.0f, 0.8f, 0.2f, 1.0f);
const ImVec4 MarkerColor(0.45f, 0.75f, 1.0f, 1.0f);
constexpr float InheritedAlpha = 0.55f;
constexpr FStringLiteral NoteKey = "$note";


/**
 * The one item being edited (ImGui has one active item at a time): the value a drag, slider or text box shows while it is
 * held, committed as one edit when it is released after a change. Main thread.
 */
struct SActiveEdit
{
	ImGuiID Id = 0;
	double Numbers[9] = {};   // a scalar's value (as double, or the bits of an integer), a vector's, a transform's
	uint64 Bits = 0u;
	FString Text;
};


SActiveEdit GActive;

// Per-widget state that outlives a frame: a container's key being typed.
std::unordered_map<ImGuiID, FString> GKeyBuffers;

[[nodiscard]] const reflect::CTypeRegistry& Types () noexcept
{
	return reflect::CTypeRegistry::Get();
}

[[nodiscard]] TypeId SkipOptionals (TypeId Type) noexcept
{
	for (uint32 depth = 0u; depth < reflect::MaxWalkDepth; ++depth)
	{
		const STypeInfo* info = Types().Get(Type);
		if (info == nullptr || info->Kind != EKind::Optional)
		{
			break;
		}
		Type = info->Element;
	}
	return Type;
}

[[nodiscard]] bool IsReference (EKind Kind) noexcept
{
	return reflect::IsReferenceKind(Kind);
}

[[nodiscard]] bool IsComposite (EKind Kind) noexcept
{
	return Kind == EKind::Struct || Kind == EKind::Array || Kind == EKind::StringMap;
}

[[nodiscard]] bool IsLimit (double Value) noexcept
{
	return Value == Value;   // NoLimit is NaN
}

[[nodiscard]] FString JoinPath (FStringView Path, FStringView Segment)
{
	return Path.IsEmpty() ? FString(Segment) : FString::Format("{}.{}", Path, Segment);
}

[[nodiscard]] CDataTree ScalarTree (FStringView Text, reflect::EScalarStyle Style = reflect::EScalarStyle::Plain)
{
	CDataTree out;
	CDataTreeBuilder builder;
	(void)builder.Scalar(Text, Style, 0u, 0u);
	(void)builder.Finish(out);
	return out;
}

[[nodiscard]] CDataTree NullTree ()
{
	CDataTree out;
	CDataTreeBuilder builder;
	(void)builder.Null(0u, 0u);
	(void)builder.Finish(out);
	return out;
}

[[nodiscard]] CDataTree NameSequenceTree (std::span<const FStringView> Names)
{
	CDataTree out;
	CDataTreeBuilder builder;
	(void)builder.BeginSequence(0u, 0u, reflect::ECollectionStyle::Flow);
	for (const FStringView name : Names)
	{
		(void)builder.Scalar(name, reflect::EScalarStyle::Plain, 0u, 0u);
	}
	(void)builder.End();
	(void)builder.Finish(out);
	return out;
}

void AppendFloatText (FString& Out, double Value)
{
	const float single = static_cast<float>(Value);
	uint32 bits = 0u;
	std::memcpy(&bits, &single, sizeof(bits));
	reflect::AppendScalarText(Out, EKind::Float, bits);
}

void NumberSequence (CDataTreeBuilder& Builder, const double* Values, uint32 Count)
{
	(void)Builder.BeginSequence(0u, 0u, reflect::ECollectionStyle::Flow);
	for (uint32 i = 0u; i < Count; ++i)
	{
		FString text;
		AppendFloatText(text, Values[i]);
		(void)Builder.Scalar(text, reflect::EScalarStyle::Plain, 0u, 0u);
	}
	(void)Builder.End();
}

[[nodiscard]] CDataTree NumberSequenceTree (const double* Values, uint32 Count)
{
	CDataTree out;
	CDataTreeBuilder builder;
	NumberSequence(builder, Values, Count);
	(void)builder.Finish(out);
	return out;
}

// A sequence of numbers (a vector, a colour) into Out; the missing ones keep what Out holds.
void ReadNumbers (HDataNode Node, double* Out, uint32 Count)
{
	for (uint32 i = 0u; i < Count && i < Node.GetCount(); ++i)
	{
		if (const std::optional<double> value = Node.GetValue(i).AsDouble())
		{
			Out[i] = *value;
		}
	}
}

[[nodiscard]] const reflect::SFieldMeta* FindFieldMeta (TypeId StructType, const SFieldInfo* Field) noexcept
{
#if FRT_WITH_EDITOR_DATA
	for (uint32 depth = 0u; depth < reflect::MaxWalkDepth; ++depth)
	{
		const STypeInfo* info = Types().Get(StructType);
		if (info == nullptr)
		{
			return nullptr;
		}
		if (!info->Fields.empty() && Field >= info->Fields.data() && Field < info->Fields.data() + info->Fields.size())
		{
			const size_t index = static_cast<size_t>(Field - info->Fields.data());
			return info->bBound && info->Desc != nullptr && index < info->Desc->Fields.size()
				? info->Desc->Fields[index].Meta
				: nullptr;
		}
		StructType = info->Base;
	}
#else
	(void)StructType;
	(void)Field;
#endif
	return nullptr;
}

#if FRT_WITH_DEV_TOOLS
// Of a list or a map its count and what is in it, "2: Burst, Single"; a struct as it is written.
[[nodiscard]] FString SummarizeComposite (HDataNode Value, EKind Kind)
{
	if (Kind == EKind::Struct || !(Value.IsMap() || Value.IsSequence()))
	{
		return FormatReflectedValue(Value);
	}
	FString text = FString::Format("{}", Value.GetCount());
	for (uint32 i = 0u; i < Value.GetCount(); ++i)
	{
		if (text.Len() > MaxPreviewBytes)
		{
			text += ", ...";
			break;
		}
		text += i == 0u ? ": " : ", ";
		text += Value.IsMap() ? FString(Value.GetKey(i)) : FormatReflectedValue(Value.GetValue(i));
	}
	return text;
}
#endif

[[nodiscard]] ImGuiDataType ToImGuiType (EKind Kind) noexcept
{
	switch (Kind)
	{
		case EKind::Int8: return ImGuiDataType_S8;
		case EKind::Int16: return ImGuiDataType_S16;
		case EKind::Int32: return ImGuiDataType_S32;
		case EKind::Int64: return ImGuiDataType_S64;
		case EKind::UInt8: return ImGuiDataType_U8;
		case EKind::UInt16: return ImGuiDataType_U16;
		case EKind::UInt32: return ImGuiDataType_U32;
		case EKind::UInt64: return ImGuiDataType_U64;
		case EKind::Float: return ImGuiDataType_Float;
		default: return ImGuiDataType_Double;
	}
}


// What a field row shows about the field: its label, metadata, and where it lives.
struct SRow
{
	FString Label;
	FString Path;
	TypeId Type = reflect::InvalidTypeId;   // the value's type (an optional's own)
	HDataNode Value;                        // effective
	bool bPresent = false;
	bool bKeyField = false;
	const reflect::SFieldMeta* Meta = nullptr;

	// A container's entry: what its row's buttons do.
	enum class EEntry : uint8
	{
		None,
		ListItem,
		KeyedEntry
	} Entry = EEntry::None;

	uint32 Index = 0u;
	uint32 Count = 0u;
};


class CDrawer
{
public:
	CDrawer (reflect::IReflectedAccess& InAccess, const SReflectedObjectOptions& InOptions)
		: Access(InAccess)
		, Options(InOptions)
		, bReadOnly(InAccess.IsReadOnly())
	{}

	void Draw ()
	{
		const STypeInfo* root = Types().Get(Access.GetType());
		if (root == nullptr || !root->bBound)
		{
			ImGui::TextDisabled("Its type is not loaded.");
			return;
		}
		DrawLooseProblems();
		DrawNote();
		constexpr ImGuiTableFlags flags =
			ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg;
		if (ImGui::BeginTable("##reflected", 2, flags))
		{
			ImGui::TableSetupColumn("Field", ImGuiTableColumnFlags_WidthStretch, 0.4f);
			ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 0.6f);
			DrawStructFields("", Access.GetType(), 0u);
			ImGui::EndTable();
		}
	}

#if FRT_WITH_DEV_TOOLS
	// Whether it is being edited.
	bool DrawAlone (const ValueCell_D& Cell)
	{
		const reflect::SReflectedPath resolved = reflect::ResolveReflectedPath(Types(), Access.GetType(), Cell.Path);
		const STypeInfo* const info = resolved.bValid ? Types().Get(SkipOptionals(resolved.Type)) : nullptr;
		if (info == nullptr)
		{
			ImGui::TextDisabled("?");
			return false;
		}
		SRow row;
		row.Path = FString(Cell.Path);
		row.Type = resolved.Type;
		row.Value = Access.Read(Cell.Path);
		row.bPresent = Access.IsPresent(Cell.Path);
		if (resolved.Field != nullptr)
		{
			row.Meta = FindField(Cell.Path).Meta;
		}
		if (!row.bPresent)
		{
			ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * InheritedAlpha);
		}
		ImGui::BeginGroup();
		if (IsComposite(info->Kind))
		{
			ui::TextUnformatted(SummarizeComposite(row.Value, info->Kind));
		}
		else
		{
			DrawEditor(row, *info, Cell.bFocus);
		}
		ImGui::EndGroup();
		if (!row.bPresent)
		{
			ImGui::PopStyleVar();
		}
		return ImGui::IsItemActive();
	}
#endif

private:
	// A field of a struct, and the path that names it.
	struct Field_D
	{
		const SFieldInfo* Info = nullptr;
		const reflect::SFieldMeta* Meta = nullptr;
		FStringView Path;
	};


	// The field that the value at Path belongs to: an entry of a list or a map belongs to the list's or the map's.
	[[nodiscard]] Field_D FindField (FStringView Path) const
	{
		while (!Path.IsEmpty())
		{
			const uint32 dot = Path.FindLast('.');
			const FStringView outer = dot == FStringView::NotFound ? FStringView() : Path.Left(dot);
			const reflect::SReflectedPath resolved = reflect::ResolveReflectedPath(Types(), Access.GetType(), Path);
			if (resolved.Field != nullptr)
			{
				const reflect::SReflectedPath parent = reflect::ResolveReflectedPath(Types(), Access.GetType(), outer);
				return { resolved.Field, FindFieldMeta(SkipOptionals(parent.Type), resolved.Field), Path };
			}
			Path = outer;
		}
		return {};
	}

	// Problems whose FieldPath names no field: above the fields.
	void DrawLooseProblems ()
	{
		for (const SDiagnostic& problem : Options.Problems)
		{
			const FStringView path = StripPrefix(problem.FieldPath);
			if (!path.IsEmpty() && reflect::ResolveReflectedPath(Types(), Access.GetType(), path).bValid)
			{
				continue;
			}
			DrawProblem(problem);
		}
	}

	[[nodiscard]] FStringView StripPrefix (FStringView FieldPath) const noexcept
	{
		if (!Options.ProblemPathPrefix.IsEmpty() && FieldPath.StartsWith(Options.ProblemPathPrefix))
		{
			return FieldPath.RightChop(Options.ProblemPathPrefix.Len());
		}
		return Options.ProblemPathPrefix.IsEmpty() ? FieldPath : FStringView();
	}

	static void DrawProblem (const SDiagnostic& Problem)
	{
		ImGui::PushStyleColor(ImGuiCol_Text, Problem.Severity == ESeverity::Error ? ProblemColor : WarningColor);
		ImGui::PushTextWrapPos(0.0f);
		const FString code =
			Problem.Code != 0u ? FString::Format("{}: ", FormatDiagnosticCode(Problem.Code)) : FString();
		ImGui::TextUnformatted(FString::Format("{}{}", code, Problem.Message).CStr());
		ImGui::PopTextWrapPos();
		ImGui::PopStyleColor();
	}

	void DrawFieldProblems (FStringView Path)
	{
		for (const SDiagnostic& problem : Options.Problems)
		{
			if (!problem.FieldPath.IsEmpty() && StripPrefix(problem.FieldPath) == Path)
			{
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(1);
				DrawProblem(problem);
			}
		}
	}

	void DrawNote ()
	{
		if (!Options.bShowNote)
		{
			return;
		}
		const HDataNode note = Access.Read(NoteKey);
		if (!note.IsValid() && bReadOnly)
		{
			return;
		}
		ImGui::PushID("$note");
		const ImGuiID id = ImGui::GetID("##note");
		FString scratch = note.IsScalar() ? FString(note.GetText()) : FString();
		FString& buffer = GActive.Id == id ? GActive.Text : scratch;
		ImGui::BeginDisabled(bReadOnly);
		ImGui::SetNextItemWidth(-FLT_MIN);
		(void)ui::InputTextMultiline("##note", buffer, ImVec2(-FLT_MIN, ImGui::GetTextLineHeight() * 2.5f));
		ImGui::EndDisabled();
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		{
			ImGui::SetTooltip("$note: a comment the document keeps (no game code reads it)");
		}
		if (ImGui::IsItemActivated())
		{
			GActive.Id = id;
			GActive.Text = buffer;
		}
		if (ImGui::IsItemDeactivatedAfterEdit())
		{
			const FString text = GActive.Id == id ? GActive.Text : buffer;
			if (text.IsEmpty())
			{
				if (note.IsValid())
				{
					Request(EReflectedEditOp::Reset, NoteKey, {});
				}
			}
			else
			{
				Request(EReflectedEditOp::Set, NoteKey, ScalarTree(text, reflect::EScalarStyle::DoubleQuoted));
			}
		}
		if (ImGui::IsItemDeactivated() && GActive.Id == id)
		{
			GActive.Id = 0;
		}
		ImGui::PopID();
	}

	void Request (EReflectedEditOp Op, FStringView Path, CDataTree Value, uint32 ToIndex = 0u)
	{
		SReflectedEdit edit;
		edit.Op = Op;
		edit.FieldPath = FString(Path);
		edit.Value = std::move(Value);
		edit.ToIndex = ToIndex;
		(void)Access.RequestEdit(edit);
	}

	// The fields of the struct value at Path, a category's fields under its header.
	void DrawStructFields (FStringView Path, TypeId StructType, uint32 Depth)
	{
		std::vector<SReflectedField> fields;
		(void)Access.ForEachField(Path, [&] (const SReflectedField& Field) { fields.push_back(Field); });
		std::vector<FStringView> categories;
		for (const SReflectedField& field : fields)
		{
			const reflect::SFieldMeta* meta = FindFieldMeta(StructType, field.Field);
			const FStringView category = CategoryOf(meta);
			if (category.IsEmpty())
			{
				DrawField(field, meta, Depth);
			}
			else if (std::find(categories.begin(), categories.end(), category) == categories.end())
			{
				categories.push_back(category);
			}
		}
		for (const FStringView category : categories)
		{
			ImGui::TableNextRow();
			ImGui::TableSetColumnIndex(0);
			const FString label(category);
			ImGui::PushID(label.CStr());
			const bool bOpen = ImGui::TreeNodeEx(
				"##category",
				ImGuiTreeNodeFlags_SpanAllColumns | ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_Framed, "%s",
				label.CStr());
			if (bOpen)
			{
				for (const SReflectedField& field : fields)
				{
					const reflect::SFieldMeta* meta = FindFieldMeta(StructType, field.Field);
					if (CategoryOf(meta) == category)
					{
						DrawField(field, meta, Depth);
					}
				}
				ImGui::TreePop();
			}
			ImGui::PopID();
		}
	}

	[[nodiscard]] static FStringView CategoryOf (const reflect::SFieldMeta* Meta) noexcept
	{
#if FRT_WITH_EDITOR_DATA
		return Meta != nullptr ? FStringView(Meta->Category) : FStringView();
#else
		(void)Meta;
		return {};
#endif
	}

	void DrawField (const SReflectedField& Field, const reflect::SFieldMeta* Meta, uint32 Depth)
	{
		SRow row;
		row.Path = Field.Path;
		row.Type = Field.Field->Type;
		row.Value = Field.Value;
		row.bPresent = Field.bPresent;
		row.bKeyField = Field.bKeyField;
		row.Meta = Meta;
		row.Label = FString(Field.Field->Name);
#if FRT_WITH_EDITOR_DATA
		if (Meta != nullptr && !FStringView(Meta->DisplayName).IsEmpty())
		{
			row.Label = FString(FStringView(Meta->DisplayName));
		}
		if (Meta != nullptr && !FStringView(Meta->Unit).IsEmpty())
		{
			row.Label += FString::Format(" ({})", FStringView(Meta->Unit));
		}
#endif
		DrawRow(row, Depth);
	}

	void DrawLabel (const SRow& Row)
	{
		// The override marker: a dot and a bold label where the source holds the key itself.
		if (Row.bPresent)
		{
			ImGui::PushStyleColor(ImGuiCol_Text, MarkerColor);
			ImGui::Bullet();
			ImGui::PopStyleColor();
			ImGui::SameLine(0.0f, 2.0f);
			const ImVec2 at = ImGui::GetCursorScreenPos();
			ImGui::TextUnformatted(Row.Label.CStr());
			ImGui::GetWindowDrawList()->AddText(
				ImVec2(at.x + 1.0f, at.y), ImGui::GetColorU32(ImGuiCol_Text), Row.Label.CStr());
		}
		else
		{
			ImGui::TextDisabled("%s", Row.Label.CStr());
		}
		if (ImGui::IsItemHovered())
		{
			FString tip = Row.Path;
#if FRT_WITH_EDITOR_DATA
			if (Row.Meta != nullptr && !FStringView(Row.Meta->Tooltip).IsEmpty())
			{
				tip = FString::Format("{}\n{}", FStringView(Row.Meta->Tooltip), Row.Path);
			}
#endif
			tip += Row.bPresent ? "\nset here" : "\ninherited (a table's Defaults:, the C++ default)";
			ImGui::SetTooltip("%s", tip.CStr());
		}
		if (!bReadOnly && Row.bPresent && Row.Entry == SRow::EEntry::None && ImGui::BeginPopupContextItem("##label"))
		{
			if (ImGui::MenuItem("Reset"))
			{
				Request(EReflectedEditOp::Reset, Row.Path, {});
			}
			ImGui::EndPopup();
		}
	}

	// One row (and, for a composite, its children's rows under its tree node).
	void DrawRow (const SRow& Row, uint32 Depth)
	{
		const STypeInfo* outer = Types().Get(Row.Type);
		const TypeId valueType = SkipOptionals(Row.Type);
		const STypeInfo* info = Types().Get(valueType);
		if (outer == nullptr || info == nullptr)
		{
			return;
		}
		const bool bOptional = outer->Kind == EKind::Optional;
		const bool bEngaged = !bOptional || (Row.Value.IsValid() && !Row.Value.IsNull());
		const bool bComposite = IsComposite(info->Kind) && bEngaged && !Row.bKeyField;

		ImGui::PushID(Row.Path.CStr());
		ImGui::TableNextRow();
		ImGui::TableSetColumnIndex(0);
		bool bOpen = false;
		if (bComposite)
		{
			bOpen = ImGui::TreeNodeEx(
				"##node",
				ImGuiTreeNodeFlags_SpanFullWidth | (Options.bDefaultOpen ? ImGuiTreeNodeFlags_DefaultOpen : 0));
			ImGui::SameLine();
		}
		else
		{
			ImGui::Indent(ImGui::GetTreeNodeToLabelSpacing());
		}
		DrawLabel(Row);
		if (!bComposite)
		{
			ImGui::Unindent(ImGui::GetTreeNodeToLabelSpacing());
		}

		ImGui::TableSetColumnIndex(1);
		const bool bDim = !Row.bPresent && Row.Entry == SRow::EEntry::None;
		if (bDim)
		{
			ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * InheritedAlpha);
		}
		const float buttons = EntryButtonsWidth(Row)
			+ (Row.bPresent && !bReadOnly && Row.Entry == SRow::EEntry::None ? ResetWidth() : 0.0f);
		ImGui::PushItemWidth(buttons > 0.0f ? -buttons : -FLT_MIN);
		if (Row.bKeyField)
		{
			const FStringView key = Row.Path.View().Contains('.')
				? FStringView(Row.Path.View()).RightChop(Row.Path.View().FindLast('.') + 1u)
				: Row.Path.View();
			ImGui::TextDisabled("%s (the entry's key)", FString(key).CStr());
		}
		else
		{
			DrawEditor(Row, *info, false);
		}
		ImGui::PopItemWidth();
		DrawEntryButtons(Row);
		if (Row.bPresent && !bReadOnly && Row.Entry == SRow::EEntry::None)
		{
			ImGui::SameLine();
			if (ImGui::SmallButton("Reset"))
			{
				Request(EReflectedEditOp::Reset, Row.Path, {});
			}
			if (ImGui::IsItemHovered())
			{
				ImGui::SetTooltip("Delete the value set here: it inherits again");
			}
		}
		if (bDim)
		{
			ImGui::PopStyleVar();
		}
		DrawFieldProblems(Row.Path);

		if (bOpen)
		{
			DrawChildren(Row, *info, Depth + 1u);
			ImGui::TreePop();
		}
		ImGui::PopID();
	}

	// What is in the value column: the tick that gives an optional its value, then the value. Info: the value's own type.
	// bFocus: the value's widget takes the keyboard.
	void DrawEditor (const SRow& Row, const STypeInfo& Info, bool bFocus)
	{
		const STypeInfo* const outer = Types().Get(Row.Type);
		if (outer != nullptr && outer->Kind == EKind::Optional)
		{
			bool bSet = Row.Value.IsValid() && !Row.Value.IsNull();
			const bool bEngaged = bSet;
			ImGui::BeginDisabled(bReadOnly);
			if (ImGui::Checkbox("##set", &bSet))
			{
				Request(EReflectedEditOp::Set, Row.Path, bSet ? assets::MakeDefaultEditValue(Info.Id) : NullTree());
			}
			ImGui::EndDisabled();
			if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
			{
				ImGui::SetTooltip(bEngaged ? "set: clear to leave it empty" : "empty: check to give it a value");
			}
			ImGui::SameLine();
			if (!bEngaged)
			{
				ImGui::TextDisabled("(empty)");
				return;
			}
		}
		if (bFocus)
		{
			ImGui::SetKeyboardFocusHere();
		}
		DrawValue(Row, Info);
	}

	[[nodiscard]] float EntryButtonsWidth (const SRow& Row) const
	{
		if (bReadOnly || Row.Entry == SRow::EEntry::None)
		{
			return 0.0f;
		}
		const float button = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.x;
		return Row.Entry == SRow::EEntry::ListItem ? 3.0f * button : button;
	}

	[[nodiscard]] static float ResetWidth ()
	{
		return ImGui::CalcTextSize("Reset").x + ImGui::GetStyle().FramePadding.x * 2.0f
			+ ImGui::GetStyle().ItemSpacing.x;
	}

	void DrawEntryButtons (const SRow& Row)
	{
		if (bReadOnly || Row.Entry == SRow::EEntry::None)
		{
			return;
		}
		const FStringView container = Row.Path.View().Left(
			Row.Path.View().FindLast('.') == FStringView::NotFound ? 0u : Row.Path.View().FindLast('.'));
		if (Row.Entry == SRow::EEntry::ListItem)
		{
			ImGui::SameLine();
			ImGui::BeginDisabled(Row.Index == 0u);
			if (ImGui::ArrowButton("##up", ImGuiDir_Up))
			{
				Request(EReflectedEditOp::MoveItem, Row.Path, {}, Row.Index - 1u);
			}
			ImGui::EndDisabled();
			ImGui::SameLine();
			ImGui::BeginDisabled(Row.Index + 1u >= Row.Count);
			if (ImGui::ArrowButton("##down", ImGuiDir_Down))
			{
				Request(EReflectedEditOp::MoveItem, Row.Path, {}, Row.Index + 1u);
			}
			ImGui::EndDisabled();
		}
		ImGui::SameLine();
		if (ImGui::Button("x", ImVec2(ImGui::GetFrameHeight(), 0.0f)))
		{
			Request(EReflectedEditOp::RemoveKey, Row.Path, {});
		}
		if (ImGui::IsItemHovered())
		{
			ImGui::SetTooltip("Remove from %s", FString(container).CStr());
		}
	}

	// The children of a composite: a struct's fields, a list's items, a keyed list's or map's entries.
	void DrawChildren (const SRow& Row, const STypeInfo& Info, uint32 Depth)
	{
		if (Info.Kind == EKind::Struct)
		{
			DrawStructFields(Row.Path, Info.Id, Depth);
			return;
		}
		const bool bKeyed = Info.Kind == EKind::StringMap || IsKeyedArray(Row.Path);
		const HDataNode value = Row.Value;
		const uint32 count = value.GetCount();
		for (uint32 i = 0u; i < count; ++i)
		{
			SRow child;
			const FString segment = bKeyed && value.IsMap() ? FString(value.GetKey(i)) : FString::Format("{}", i);
			child.Path = JoinPath(Row.Path, segment);
			child.Label = bKeyed ? segment : FString::Format("[{}]", i);
			child.Type = Info.Element;
			child.Value = value.GetValue(i);
			child.bPresent = Access.IsPresent(child.Path);
			child.Entry = bKeyed ? SRow::EEntry::KeyedEntry : SRow::EEntry::ListItem;
			child.Index = i;
			child.Count = count;
			DrawRow(child, Depth);
		}
	}

	[[nodiscard]] bool IsKeyedArray (FStringView Path) const
	{
		const reflect::SReflectedPath resolved = reflect::ResolveReflectedPath(Types(), Access.GetType(), Path);
		return resolved.Field != nullptr && !resolved.Field->KeyField.IsEmpty();
	}

	// The value column of a row whose value is engaged.
	void DrawValue (const SRow& Row, const STypeInfo& Info)
	{
		switch (Info.Kind)
		{
			case EKind::Bool:
			{
				bool value = Row.Value.AsBool().value_or(false);
				ImGui::BeginDisabled(bReadOnly);
				if (ImGui::Checkbox("##value", &value))
				{
					Request(EReflectedEditOp::Set, Row.Path, ScalarTree(value ? "true" : "false"));
				}
				ImGui::EndDisabled();
				return;
			}
			case EKind::Int8:
			case EKind::Int16:
			case EKind::Int32:
			case EKind::Int64:
			case EKind::UInt8:
			case EKind::UInt16:
			case EKind::UInt32:
			case EKind::UInt64:
			case EKind::Float:
			case EKind::Double: DrawNumber(Row, Info.Kind); return;
			case EKind::String: DrawText(Row, Row.Meta != nullptr && IsMultiline(Row.Meta)); return;
			case EKind::Enum: DrawEnum(Row, Info); return;
			case EKind::Flags: DrawFlags(Row, Info); return;
			case EKind::Custom: DrawCustom(Row, Info); return;
			case EKind::Struct: ImGui::TextDisabled("%s", FString(Info.Name).CStr()); return;
			case EKind::Array:
			case EKind::StringMap: DrawContainerHeader(Row, Info); return;
			default:
				if (IsReference(Info.Kind))
				{
					DrawReference(Row, Info);
					return;
				}
				ui::TextUnformatted(FormatReflectedValue(Row.Value));
				return;
		}
	}

	[[nodiscard]] static bool IsMultiline (const reflect::SFieldMeta* Meta) noexcept
	{
#if FRT_WITH_EDITOR_DATA
		return Meta->Ui == reflect::EUiHint::Multiline;
#else
		(void)Meta;
		return false;
#endif
	}

	void DrawNumber (const SRow& Row, EKind Kind)
	{
		uint64 bits = 0u;
		(void)reflect::ReadScalarAs(Row.Value, Kind, bits);
		const ImGuiID id = ImGui::GetID("##value");
		const bool bMine = GActive.Id == id;
		if (bMine)
		{
			bits = GActive.Bits;
		}
		double min = reflect::NoLimit;
		double max = reflect::NoLimit;
		double uiMin = reflect::NoLimit;
		double uiMax = reflect::NoLimit;
		double step = 0.0;
#if FRT_WITH_EDITOR_DATA
		if (Row.Meta != nullptr)
		{
			min = Row.Meta->Min;
			max = Row.Meta->Max;
			uiMin = Row.Meta->UiMin;
			uiMax = Row.Meta->UiMax;
			step = Row.Meta->Step;
		}
#endif
		const ImGuiDataType type = ToImGuiType(Kind);
		const bool bFloat = Kind == EKind::Float || Kind == EKind::Double;
		// Every type's bounds in its own representation (the drag's p_min / p_max point at values of its type).
		uint64 lo = 0u;
		uint64 hi = 0u;
		const auto store = [Kind] (double Value, uint64& Out)
		{
			switch (Kind)
			{
				case EKind::Float:
				{
					const float v = static_cast<float>(Value);
					std::memcpy(&Out, &v, sizeof(v));
					break;
				}
				case EKind::Double: std::memcpy(&Out, &Value, sizeof(Value)); break;
				case EKind::UInt8:
				case EKind::UInt16:
				case EKind::UInt32:
				case EKind::UInt64: Out = static_cast<uint64>(Value); break;
				default:
				{
					const int64 v = static_cast<int64>(Value);
					std::memcpy(&Out, &v, sizeof(v));
					break;
				}
			}
		};
		// Integer widths below 64 read their low bytes: ImGui reads p_data as the type it is told.
		const bool bSlider = IsLimit(uiMin) && IsLimit(uiMax);
		bool bChanged = false;
		ImGui::BeginDisabled(bReadOnly);
		if (bSlider)
		{
			store(uiMin, lo);
			store(uiMax, hi);
			bChanged = ImGui::SliderScalar("##value", type, &bits, &lo, &hi, bFloat ? "%.6g" : nullptr);
		}
		else
		{
			const bool bClamp = IsLimit(min) && IsLimit(max);
			if (bClamp)
			{
				store(min, lo);
				store(max, hi);
			}
			const float speed = step > 0.0 ? static_cast<float>(step) : bFloat ? 0.01f : 0.25f;
			bChanged = ImGui::DragScalar(
				"##value", type, &bits, speed, bClamp ? &lo : nullptr, bClamp ? &hi : nullptr,
				bFloat ? "%.6g" : nullptr, bClamp ? ImGuiSliderFlags_AlwaysClamp : 0);
		}
		ImGui::EndDisabled();
		if (bChanged || (ImGui::IsItemActive() && !bMine))
		{
			GActive.Id = id;
			GActive.Bits = bits;
		}
		if (ImGui::IsItemDeactivatedAfterEdit())
		{
			FString text;
			uint64 canonical = bits;
			if (Kind != EKind::Float && Kind != EKind::Double)
			{
				// Sign- or zero-extend the width ImGui wrote into the 64 bits the canonical text reads.
				const uint32 size = Kind == EKind::Int8 || Kind == EKind::UInt8 ? 1u
					: Kind == EKind::Int16 || Kind == EKind::UInt16 ? 2u
					: Kind == EKind::Int32 || Kind == EKind::UInt32 ? 4u
					: 8u;
				const bool bSigned =
					Kind == EKind::Int8 || Kind == EKind::Int16 || Kind == EKind::Int32 || Kind == EKind::Int64;
				if (size < 8u)
				{
					const uint64 mask = (1ull << (size * 8u)) - 1ull;
					canonical = bits & mask;
					if (bSigned && (canonical >> (size * 8u - 1u)) != 0u)
					{
						canonical |= ~mask;
					}
				}
			}
			else if (Kind == EKind::Float)
			{
				canonical = bits & 0xFFFFFFFFull;
			}
			reflect::AppendScalarText(text, Kind, canonical);
			Request(EReflectedEditOp::Set, Row.Path, ScalarTree(text));
		}
		if (ImGui::IsItemDeactivated() && GActive.Id == id)
		{
			GActive.Id = 0;
		}
	}

	void DrawText (const SRow& Row, bool bMultiline)
	{
		const ImGuiID id = ImGui::GetID("##value");
		FString scratch = Row.Value.IsScalar() ? FString(Row.Value.GetText()) : FString();
		FString& buffer = GActive.Id == id ? GActive.Text : scratch;
		ImGui::BeginDisabled(bReadOnly);
		if (bMultiline)
		{
			(void)ui::InputTextMultiline("##value", buffer, ImVec2(-FLT_MIN, ImGui::GetTextLineHeight() * 4.0f));
		}
		else
		{
			(void)ui::InputText("##value", buffer);
		}
		ImGui::EndDisabled();
		if (ImGui::IsItemActivated())
		{
			GActive.Id = id;
			GActive.Text = buffer;
		}
		if (ImGui::IsItemDeactivatedAfterEdit())
		{
			Request(
				EReflectedEditOp::Set, Row.Path,
				ScalarTree(GActive.Id == id ? GActive.Text : buffer, reflect::EScalarStyle::DoubleQuoted));
		}
		if (ImGui::IsItemDeactivated() && GActive.Id == id)
		{
			GActive.Id = 0;
		}
	}

	void DrawEnum (const SRow& Row, const STypeInfo& Info)
	{
		const FStringView text = Row.Value.IsScalar() ? Row.Value.GetText() : FStringView();
		const reflect::SEnumEntryInfo* current = reflect::FindEnumEntry(Info, text);
		const FString preview = current != nullptr ? FString(current->Name) : FString(text);
		ImGui::BeginDisabled(bReadOnly);
		if (ImGui::BeginCombo("##value", preview.CStr()))
		{
			for (const reflect::SEnumEntryInfo& entry : Info.EnumEntries)
			{
				const FString name(entry.Name);
				if (ImGui::Selectable(name.CStr(), &entry == current) && &entry != current)
				{
					Request(EReflectedEditOp::Set, Row.Path, ScalarTree(entry.Name));
				}
			}
			ImGui::EndCombo();
		}
		ImGui::EndDisabled();
	}

	void DrawFlags (const SRow& Row, const STypeInfo& Info)
	{
		std::vector<const reflect::SEnumEntryInfo*> set;
		for (uint32 i = 0u; i < Row.Value.GetCount(); ++i)
		{
			if (const reflect::SEnumEntryInfo* entry = reflect::FindEnumEntry(Info, Row.Value.GetValue(i).GetText()))
			{
				set.push_back(entry);
			}
		}
		FString preview;
		for (const reflect::SEnumEntryInfo* entry : set)
		{
			preview += preview.IsEmpty() ? "" : ", ";
			preview += entry->Name;
		}
		ImGui::BeginDisabled(bReadOnly);
		if (ImGui::BeginCombo("##value", preview.IsEmpty() ? "(none)" : preview.CStr()))
		{
			for (const reflect::SEnumEntryInfo& entry : Info.EnumEntries)
			{
				if (entry.Value == 0)
				{
					continue;
				}
				bool bSet = std::find(set.begin(), set.end(), &entry) != set.end();
				const FString name(entry.Name);
				if (ImGui::Checkbox(name.CStr(), &bSet))
				{
					std::vector<FStringView> names;
					for (const reflect::SEnumEntryInfo& each : Info.EnumEntries)
					{
						const bool bWas = std::find(set.begin(), set.end(), &each) != set.end();
						if (&each == &entry ? bSet : bWas)
						{
							names.push_back(each.Name);
						}
					}
					Request(EReflectedEditOp::Set, Row.Path, NameSequenceTree(names));
				}
			}
			ImGui::EndCombo();
		}
		ImGui::EndDisabled();
	}

	// A drag of up to four numbers (a vector), one edit when released.
	bool DragNumbers (const char* Label, double* Values, uint32 Count, ImGuiID Id, bool& bOutCommit)
	{
		float shown[4] = {};
		const bool bMine = GActive.Id == Id;
		for (uint32 i = 0u; i < Count; ++i)
		{
			shown[i] = static_cast<float>(bMine ? GActive.Numbers[i] : Values[i]);
		}
		const bool bChanged = ImGui::DragScalarN(
			Label, ImGuiDataType_Float, shown, static_cast<int>(Count), 0.01f, nullptr, nullptr, "%.6g");
		if (bChanged || (ImGui::IsItemActive() && !bMine))
		{
			GActive.Id = Id;
			for (uint32 i = 0u; i < Count; ++i)
			{
				GActive.Numbers[i] = shown[i];
			}
		}
		bOutCommit = ImGui::IsItemDeactivatedAfterEdit();
		if (bOutCommit)
		{
			for (uint32 i = 0u; i < Count; ++i)
			{
				Values[i] = shown[i];
			}
		}
		if (ImGui::IsItemDeactivated() && GActive.Id == Id)
		{
			GActive.Id = 0;
		}
		return bChanged;
	}

	void DrawCustom (const SRow& Row, const STypeInfo& Info)
	{
		ImGui::BeginDisabled(bReadOnly);
		if (Info.Name == "frt.Color")
		{
			double rgba[4] = { 0.0, 0.0, 0.0, 1.0 };
			ReadNumbers(Row.Value, rgba, 4u);
			const ImGuiID id = ImGui::GetID("##value");
			const bool bMine = GActive.Id == id;
			float shown[4] = {};
			for (uint32 i = 0u; i < 4u; ++i)
			{
				shown[i] = static_cast<float>(bMine ? GActive.Numbers[i] : rgba[i]);
			}
			const bool bChanged =
				ImGui::ColorEdit4("##value", shown, ImGuiColorEditFlags_Float | ImGuiColorEditFlags_AlphaBar);
			if (bChanged || (ImGui::IsItemActive() && !bMine))
			{
				GActive.Id = id;
				for (uint32 i = 0u; i < 4u; ++i)
				{
					GActive.Numbers[i] = shown[i];
				}
			}
			if (ImGui::IsItemDeactivatedAfterEdit() || (bChanged && !ImGui::IsItemActive()))
			{
				const double values[4] = { shown[0], shown[1], shown[2], shown[3] };
				Request(EReflectedEditOp::Set, Row.Path, NumberSequenceTree(values, 4u));
				GActive.Id = 0;
			}
			if (ImGui::IsItemDeactivated() && GActive.Id == id)
			{
				GActive.Id = 0;
			}
		}
		else if (Info.Name == "frt.Vector2f" || Info.Name == "frt.Vector3f")
		{
			const uint32 count = Info.Name == "frt.Vector2f" ? 2u : 3u;
			double values[3] = {};
			ReadNumbers(Row.Value, values, count);
			bool bCommit = false;
			(void)DragNumbers("##value", values, count, ImGui::GetID("##value"), bCommit);
			if (bCommit)
			{
				Request(EReflectedEditOp::Set, Row.Path, NumberSequenceTree(values, count));
			}
		}
		else if (Info.Name == "frt.Transform")
		{
			static constexpr FStringLiteral Keys[3] = { "Translation", "Rotation", "Scale" };
			double parts[3][3] = { { 0.0, 0.0, 0.0 }, { 0.0, 0.0, 0.0 }, { 1.0, 1.0, 1.0 } };
			for (uint32 k = 0u; k < 3u; ++k)
			{
				ReadNumbers(Row.Value.FindChild(Keys[k]), parts[k], 3u);
			}
			bool bAny = false;
			for (uint32 k = 0u; k < 3u; ++k)
			{
				ImGui::PushID(static_cast<int>(k));
				bool bCommit = false;
				const FString label = FString::Format("{}", Keys[k]);
				ImGui::TextDisabled("%s", label.CStr());
				ImGui::SameLine();
				(void)DragNumbers("##part", parts[k], 3u, ImGui::GetID("##part"), bCommit);
				bAny = bAny || bCommit;
				ImGui::PopID();
			}
			if (bAny)
			{
				CDataTree out;
				CDataTreeBuilder builder;
				(void)builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Flow);
				for (uint32 k = 0u; k < 3u; ++k)
				{
					(void)builder.Key(Keys[k], 0u, 0u);
					NumberSequence(builder, parts[k], 3u);
				}
				(void)builder.End();
				(void)builder.Finish(out);
				Request(EReflectedEditOp::Set, Row.Path, std::move(out));
			}
		}
		else if (Info.Name == "frt.Guid")
		{
			DrawText(Row, false);
		}
		else
		{
			ui::TextUnformatted(FormatReflectedValue(Row.Value));
		}
		ImGui::EndDisabled();
	}

	void DrawContainerHeader (const SRow& Row, const STypeInfo& Info)
	{
		const uint32 count = Row.Value.GetCount();
		const bool bKeyed = Info.Kind == EKind::StringMap || IsKeyedArray(Row.Path);
		ImGui::TextDisabled(
			bKeyed ? "%u entr%s" : "%u item%s", count, bKeyed ? (count == 1u ? "y" : "ies") : (count == 1u ? "" : "s"));
		if (bReadOnly)
		{
			return;
		}
		ImGui::SameLine();
		if (!bKeyed)
		{
			if (ImGui::SmallButton("+"))
			{
				Request(EReflectedEditOp::AddKey, JoinPath(Row.Path, FString::Format("{}", count)), {});
			}
			if (ImGui::IsItemHovered())
			{
				ImGui::SetTooltip("Add an item at the end");
			}
			return;
		}
		const ImGuiID id = ImGui::GetID("##key");
		FString& key = GKeyBuffers[id];
		const float add =
			ImGui::CalcTextSize("+").x + ImGui::GetStyle().FramePadding.x * 2.0f + ImGui::GetStyle().ItemSpacing.x;
		ImGui::SetNextItemWidth((std::max)(60.0f, ImGui::GetContentRegionAvail().x - add));
		const bool bEnter = ui::InputTextWithHint("##key", "new key", key, ImGuiInputTextFlags_EnterReturnsTrue);
		// The key's checks: not empty, no '.', not a `$`-key, not there already.
		FString problem;
		if (key.View().Contains('.'))
		{
			problem = "a key holds no '.'";
		}
		else if (key.View().StartsWith('$') && !reflect::IsDollarIdKey(key.View()))
		{
			problem = "a `$` key is the document's";
		}
		else if (!key.IsEmpty() && Row.Value.FindChild(key.View()).IsValid())
		{
			problem = "there is an entry of that key";
		}
		ImGui::SameLine();
		ImGui::BeginDisabled(key.IsEmpty() || !problem.IsEmpty());
		if (ImGui::SmallButton("+") || (bEnter && !key.IsEmpty() && problem.IsEmpty()))
		{
			Request(EReflectedEditOp::AddKey, JoinPath(Row.Path, key), {});
			key.Clear();
		}
		ImGui::EndDisabled();
		if (!problem.IsEmpty())
		{
			ImGui::PushStyleColor(ImGuiCol_Text, ProblemColor);
			ImGui::TextUnformatted(problem.CStr());
			ImGui::PopStyleColor();
		}
	}

	void DrawReference (const SRow& Row, const STypeInfo& Info)
	{
		ReferenceCell_D cell;
		cell.Target = Info.Target;
		cell.bRow = Info.Kind == EKind::RowRef || Info.Kind == EKind::SoftRowRef;
		cell.bReadOnly = bReadOnly;
		const Field_D field = FindField(Row.Path);
#if FRT_WITH_EDITOR_DATA
		if (field.Meta != nullptr)
		{
			cell.AllowedTypes = field.Meta->AllowedTypes;
		}
#endif
		// Of a list it says that there is an entry, not what each of them names.
		cell.bRequired = field.Info != nullptr && field.Path == FStringView(Row.Path)
			&& reflect::HasAnyFlags(field.Info->Flags, reflect::EFieldFlags::Required);
		if (!Row.Value.IsValid() || !reflect::ReadAssetRefNode(Row.Value, cell.Ref))
		{
			cell.Ref = {};
		}
		if (Options.References == nullptr)
		{
			ui::TextUnformatted(FormatReference(cell, nullptr));
			return;
		}
		assets::SArchiveRef chosen;
		if (!Options.References->DrawCell(cell, chosen))
		{
			return;
		}
		CDataTree value;
		CDataTreeBuilder builder;
		if (reflect::WriteAssetRefNode(builder, chosen) && builder.Finish(value))
		{
			Request(EReflectedEditOp::Set, Row.Path, std::move(value));
		}
	}

	reflect::IReflectedAccess& Access;
	const SReflectedObjectOptions& Options;
	bool bReadOnly = true;
};
}


#if FRT_WITH_DEV_TOOLS
bool DrawReflectedValue (
	reflect::IReflectedAccess& Access,
	const ValueCell_D& Cell,
	const SReflectedObjectOptions& Options)
{
	return CDrawer(Access, Options).DrawAlone(Cell);
}
#endif

void DrawReflectedObject (reflect::IReflectedAccess& Access, const SReflectedObjectOptions& Options)
{
	CDrawer(Access, Options).Draw();
}
}

#endif
