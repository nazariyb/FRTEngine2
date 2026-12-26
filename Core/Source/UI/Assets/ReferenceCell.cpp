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
// The field that is typed in, one at a time, and what was wrong with the last text of each (main thread).
struct TypedField_D
{
	ImGuiID Id = 0;
	FString Text;
};


TypedField_D gTyped;
std::unordered_map<ImGuiID, FString> gErrors;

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
	(void)Host;
	ui::TextUnformatted(FormatReference(Cell, &References));
	if (Cell.bReadOnly)
	{
		return false;
	}
	const ImGuiID id = ImGui::GetID("##ref");
	FString scratch;
	FString& buffer = gTyped.Id == id ? gTyped.Text : scratch;
	const bool bEnter = ui::InputTextWithHint(
		"##ref", Cell.bRow ? "DataTable:Name#Row or /Project/...frt#Row" : "/Project/... or Alias:Name", buffer,
		ImGuiInputTextFlags_EnterReturnsTrue);
	if (ImGui::IsItemActivated())
	{
		gTyped.Id = id;
		gTyped.Text = buffer;
	}
	bool bChosen = false;
	if (bEnter)
	{
		FString error;
		bChosen = ReadTyped(References, Cell, buffer.View().TrimStartAndEnd(), Out, error);
		if (bChosen)
		{
			gErrors.erase(id);
		}
		else
		{
			gErrors[id] = error;
		}
		buffer.Clear();
	}
	if (ImGui::IsItemDeactivated() && gTyped.Id == id)
	{
		gTyped.Id = 0;
	}
	if (const auto found = gErrors.find(id); found != gErrors.end())
	{
		ImGui::PushStyleColor(ImGuiCol_Text, kErrorColor);
		ImGui::PushTextWrapPos(0.0f);
		ui::TextUnformatted(found->second);
		ImGui::PopTextWrapPos();
		ImGui::PopStyleColor();
	}
	return bChosen;
}
}
#endif
