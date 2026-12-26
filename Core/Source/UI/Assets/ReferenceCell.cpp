#include "UI/Assets/ReferenceCell.h"

#include <unordered_map>

#include "Reflect/DataTreeArchive.h"
#include "UI/Assets/AssetStyle.h"
#include "UI/ImGuiString.h"


#if !defined(FRT_HEADLESS)
namespace frt::ui
{
namespace
{
// What a field holds that has not become a reference: it is being typed, or it names nothing.
struct TypedReference_D
{
	FString Object;   // ReferenceCellHost_H::Object
	FString Text;
	FString Before;   // when the typing began: what Esc goes back to
	FString Error;    // why Text names nothing; empty: nobody asked yet
};


// By the field's id (main thread).
std::unordered_map<ImGuiID, TypedReference_D> gTyped;

// The reference that a person typed; false with the reason otherwise.
bool ReadTyped (
	const IReferenceTextResolver& References,
	const ReferenceCell_D& Cell,
	FStringView Text,
	assets::SArchiveRef& Out,
	FString& OutError)
{
	Out = {};
	if (Text.IsEmpty() || Text == FStringView("None") || Text == FStringView("~"))
	{
		return true;
	}
	if (!References.Resolve(Text, Cell.Target, Cell.bRow, Out, OutError))
	{
		return false;
	}
	reflect::CDataTreeBuilder builder;
	return reflect::WriteAssetRefNode(builder, Out, &OutError);
}
}


bool DrawReferenceCell (
	const IReferenceTextResolver& References,
	const ReferenceCellHost_H& Host,
	const ReferenceCell_D& Cell,
	assets::SArchiveRef& Out)
{
	ui::TextUnformatted(FormatReference(Cell, &References));
	if (Cell.bReadOnly)
	{
		return false;
	}
	const ImGuiID id = ImGui::GetID("##ref");
	auto typed = gTyped.find(id);
	if (typed != gTyped.end() && typed->second.Object != Host.Object)
	{
		gTyped.erase(typed);
		typed = gTyped.end();
	}
	FString text = typed != gTyped.end() ? typed->second.Text : FString();
	const FString before = text;
	const bool bEnter = ui::InputTextWithHint(
		"##ref", Cell.bRow ? "DataTable:Name#Row or /Project/...frt#Row" : "/Project/... or Alias:Name", text,
		ImGuiInputTextFlags_EnterReturnsTrue);
	if (ImGui::IsItemActivated())
	{
		typed = gTyped.try_emplace(id, TypedReference_D { Host.Object, {}, {}, {} }).first;
		typed->second.Before = before;
	}
	if (typed == gTyped.end())
	{
		return false;
	}

	bool bChosen = false;
	TypedReference_D& field = typed->second;
	field.Text = text;
	if (bEnter || ImGui::IsItemDeactivated())
	{
		const FStringView name = text.View().TrimStartAndEnd();
		// To leave an empty field clears nothing, and to leave it as it was, also by Esc, asks for nothing.
		if (bEnter || (!name.IsEmpty() && text != field.Before))
		{
			field.Error.Clear();
			bChosen = ReadTyped(References, Cell, name, Out, field.Error);
		}
		if (name.IsEmpty() || field.Error.IsEmpty())
		{
			gTyped.erase(typed);
			return bChosen;
		}
	}
	if (!field.Error.IsEmpty())
	{
		ImGui::PushStyleColor(ImGuiCol_Text, kErrorColor);
		ImGui::PushTextWrapPos(0.0f);
		ui::TextUnformatted(field.Error);
		ImGui::PopTextWrapPos();
		ImGui::PopStyleColor();
	}
	return bChosen;
}
}
#endif
