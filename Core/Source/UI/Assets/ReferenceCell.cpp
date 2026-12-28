#include "UI/Assets/ReferenceCell.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>

#include "Assets/AssetTypes.h"
#include "Assets/Browsing/AssetTile.h"
#include "Assets/Browsing/PickerQuery.h"
#include "Assets/Registry/ReferenceCandidates.h"
#include "Assets/Registry/RegistryView.h"
#include "Reflect/DataTreeArchive.h"
#include "Reflect/TypeRegistry.h"
#include "UI/Assets/AssetPicker.h"
#include "UI/Assets/AssetStyle.h"
#include "UI/Assets/AssetTileWidget.h"
#include "UI/ImGuiString.h"
#include "Unicode/DisplayText.h"


#if !defined(FRT_HEADLESS)
namespace frt::ui
{
namespace
{
// ---------------- The field for a typed name ----------------


// What a field holds that has not become a reference: it is being typed, or it names nothing.
struct TypedReference_D
{
	FString Object;   // ReferenceCellHost_H::Object
	FString Text;
	FString Before;        // when the typing began: what Esc goes back to
	FString Error;         // why Text names nothing; empty: nobody asked yet
	bool bFocus = false;   // it takes the keyboard when it is drawn next
};


// By the field's id (main thread).
std::unordered_map<ImGuiID, TypedReference_D> gTyped;

void DrawError (FStringView Text)
{
	ImGui::PushStyleColor(ImGuiCol_Text, kErrorColor);
	ImGui::PushTextWrapPos(0.0f);
	ui::TextUnformatted(Text);
	ImGui::PopTextWrapPos();
	ImGui::PopStyleColor();
}

#if FRT_WITH_DEV_TOOLS
[[nodiscard]] assets::PickerRequest_D MakeRequest (const ReferenceCell_D& Cell)
{
	assets::PickerRequest_D request;
	request.Target = Cell.Target;
	request.bRow = Cell.bRow;
	request.bRequired = Cell.bRequired;
	for (const FStringLiteral& name : Cell.AllowedTypes)
	{
		if (const reflect::STypeLookup found = reflect::CTypeRegistry::Get().Find(name);
			found.Type != reflect::InvalidTypeId)
		{
			request.AllowedTypes.push_back(found.Type);
		}
	}
	return request;
}

#endif

constexpr const char* kNeedsValue = "This field needs a value";

// The reference that a person typed; false with the reason otherwise.
bool ReadTyped (
	const IReferenceTextResolver& References,
	[[maybe_unused]] const ReferenceCellHost_H& Host,
	const ReferenceCell_D& Cell,
	FStringView Text,
	assets::SArchiveRef& Out,
	FString& OutError)
{
	Out = {};
	if (Text.IsEmpty() || Text == FStringView("None") || Text == FStringView("~"))
	{
		OutError = Cell.bRequired ? kNeedsValue : "";
		return !Cell.bRequired;
	}
	if (!References.Resolve(Text, Cell.Target, Cell.bRow, Out, OutError))
	{
		return false;
	}
#if FRT_WITH_DEV_TOOLS
	if (Host.View != nullptr)
	{
		const std::optional<assets::SRecordId> record = Host.View->Find(Out.Id);
		if (record && !assets::CanPick(*Host.View, MakeRequest(Cell), *record, &OutError))
		{
			return false;
		}
	}
#endif
	reflect::CDataTreeBuilder builder;
	return reflect::WriteAssetRefNode(builder, Out, &OutError);
}

// The text that waits in the field of that id, but for one of another object.
TypedReference_D* FindTyped (ImGuiID Id, const FString& Object)
{
	const auto typed = gTyped.find(Id);
	if (typed == gTyped.end())
	{
		return nullptr;
	}
	if (typed->second.Object != Object)
	{
		gTyped.erase(typed);
		return nullptr;
	}
	return &typed->second;
}

bool DrawField (
	const IReferenceTextResolver& References,
	const ReferenceCellHost_H& Host,
	const ReferenceCell_D& Cell,
	assets::SArchiveRef& Out)
{
	const ImGuiID id = ImGui::GetID("##ref");
	TypedReference_D* field = FindTyped(id, Host.Object);
	FString text = field != nullptr ? field->Text : FString();
	const FString before = text;
	if (field != nullptr && std::exchange(field->bFocus, false))
	{
		ImGui::SetKeyboardFocusHere();
	}
	const bool bEnter = ui::InputTextWithHint(
		"##ref", Cell.bRow ? "DataTable:Name#Row or /Project/...frt#Row" : "/Project/... or Alias:Name", text,
		ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
	if (ImGui::IsItemActivated())
	{
		field = &gTyped.try_emplace(id, TypedReference_D { Host.Object, {}, {}, {}, false }).first->second;
		field->Before = before;
	}
	if (field == nullptr)
	{
		return false;
	}

	bool bChosen = false;
	field->Text = text;
	if (bEnter || ImGui::IsItemDeactivated())
	{
		const FStringView name = text.View().TrimStartAndEnd();
		// To leave an empty field clears nothing, and to leave it as it was, also by Esc, asks for nothing.
		if (bEnter || (!name.IsEmpty() && text != field->Before))
		{
			field->Error.Clear();
			bChosen = ReadTyped(References, Host, Cell, name, Out, field->Error);
		}
		if ((name.IsEmpty() && !bEnter) || field->Error.IsEmpty())
		{
			gTyped.erase(id);
			return bChosen;
		}
	}
	if (Host.View != nullptr && ImGui::IsItemDeactivated() && ImGui::IsKeyPressed(ImGuiKey_Escape, false))
	{
		gTyped.erase(id);   // the line comes back, as it was
		return false;
	}
	if (!field->Error.IsEmpty())
	{
		DrawError(field->Error);
	}
	return bChosen;
}


#if FRT_WITH_DEV_TOOLS
// ---------------- The line with a picker ----------------


// What the cell whose id it is had to refuse, shown below it for a while.
struct CellRefusal_D
{
	ImGuiID Id = 0u;
	FString Object;
	FString Text;
	double Until = 0.0;   // ImGui::GetTime
};


// The one picker of all cells: it is a popup, of which one is open at a time.
struct CellPicker_D
{
	ImGuiID Id = 0u;   // of the cell it picks for
	FString Object;
	AssetPicker_T Picker;
	int DrawnFrame = 0;
};


constexpr double kRefusalSeconds = 6.0;

// Main thread.
CellRefusal_D gRefusal;
std::unique_ptr<CellPicker_D> gPicker;

void Refuse (ImGuiID Id, const ReferenceCellHost_H& Host, FString Why)
{
	gRefusal = { Id, Host.Object, std::move(Why), ImGui::GetTime() + kRefusalSeconds };
}

void OpenPicker (
	ImGuiID Id,
	const ReferenceCellHost_H& Host,
	const ReferenceCell_D& Cell,
	std::vector<assets::SAssetId> Candidates)
{
	gPicker = std::make_unique<CellPicker_D>();
	gPicker->Id = Id;
	gPicker->Object = Host.Object;
	gPicker->DrawnFrame = ImGui::GetFrameCount();
	AssetPickerSetup_D setup;
	setup.Request = MakeRequest(Cell);
	setup.Candidates = std::move(Candidates);
	setup.bOfferShow = Host.ShowInBrowser != nullptr;
	gPicker->Picker.Open(std::move(setup));
}

// The picker, if it is this cell's: true when it chose Out.
bool DrawPicker (ImGuiID Id, const ReferenceCellHost_H& Host, assets::SArchiveRef& Out)
{
	if (!gPicker)
	{
		return false;
	}
	const int frame = ImGui::GetFrameCount();
	const bool bLeft = frame < gPicker->DrawnFrame || frame > gPicker->DrawnFrame + 1;
	if (bLeft || (gPicker->Id == Id && gPicker->Object != Host.Object))
	{
		gPicker.reset();   // its cell went away, or shows another object now
		return false;
	}
	if (gPicker->Id != Id)
	{
		return false;
	}
	gPicker->DrawnFrame = frame;
	const std::optional<PickedAsset_D> picked =
		gPicker->Picker.Draw({ Host.View, Host.State, Host.FindPicture, Host.bScanning, Host.VcsStatus });
	if (!gPicker->Picker.IsOpen())
	{
		gPicker.reset();
	}
	if (!picked)
	{
		return false;
	}
	if (picked->bShow)
	{
		Host.ShowInBrowser(picked->Asset);
		return false;
	}
	const std::optional<assets::SRecordId> record =
		picked->Asset.IsValid() ? Host.View->Find(picked->Asset) : std::nullopt;
	Out = record ? assets::MakeReference(*Host.View, *record) : assets::SArchiveRef {};
	return record.has_value() || !picked->Asset.IsValid();
}

// What a reference that leads nowhere has to say: the path of its target, as it was.
[[nodiscard]] FString GetPathHint (const assets::SArchiveRef& Ref)
{
	const FString hint = Ref.Path.IsEmpty() ? Ref.Id.Guid.ToString() : Ref.Path;
	return Ref.IsNull() ? FString("None") : Ref.IsRow() ? FString::Format("{}#{}", hint, Ref.Row) : hint;
}

// The picture, the name and the type over the item that was drawn last.
void DrawTarget (
	const ReferenceCellHost_H& Host,
	const ReferenceCell_D& Cell,
	const std::optional<assets::SAssetData>& Target)
{
	const ImGuiStyle& style = ImGui::GetStyle();
	const ImVec2 min = ImGui::GetItemRectMin();
	const ImVec2 max = ImGui::GetItemRectMax();
	const bool bHovered = ImGui::IsItemHovered();
	ImDrawList& draw = *ImGui::GetWindowDrawList();
	draw.AddRectFilled(
		min, max, ImGui::GetColorU32(bHovered && !Cell.bReadOnly ? ImGuiCol_FrameBgHovered : ImGuiCol_FrameBg),
		style.FrameRounding);
	ImGui::SetCursorScreenPos(ImVec2(min.x + style.FramePadding.x, min.y + style.FramePadding.y));
	ImGui::PushClipRect(min, max, true);
	const FString type =
		Target ? assets::DescribeAssetType(*Host.View, Target->Record) : assets::DescribePicked(MakeRequest(Cell));
	if (Target)
	{
		assets::AssetTile_D tile;
		tile.Type = type;
		DrawAssetPicture(
			tile, Host.FindPicture ? Host.FindPicture(Target->Id) : ImTextureID_Invalid, ImGui::GetTextLineHeight());
		ImGui::SameLine();
	}
	const bool bWrong = !Target && (Cell.Ref.IsNull() ? Cell.bRequired : !Host.bScanning);
	const FString text = Target ? FString(Target->Name)
		: !Cell.Ref.IsNull() && Host.bScanning ? FString("...")
		: GetPathHint(Cell.Ref);
	const float right = max.x - style.FramePadding.x;
	const float room = right - ImGui::GetCursorScreenPos().x;
	const float typeWidth = ImGui::CalcTextSize(type.CStr()).x;
	const bool bType = room > typeWidth * 2.0f;
	ImGui::PushStyleColor(
		ImGuiCol_Text, bWrong ? kErrorColor : ImGui::GetStyleColorVec4(Target ? ImGuiCol_Text : ImGuiCol_TextDisabled));
	DrawTextCut(unicode::ToDisplayText(text), bType ? room - typeWidth - style.ItemSpacing.x : room);
	ImGui::PopStyleColor();
	if (bType)
	{
		ImGui::SetCursorScreenPos(ImVec2(right - typeWidth, min.y + style.FramePadding.y));
		ImGui::TextDisabled("%s", type.CStr());
	}
	ImGui::PopClipRect();
	if (bHovered)
	{
		ImGui::SetTooltip(
			"%s%s", unicode::ToDisplayText(Target ? FString(Target->MountPath) : GetPathHint(Cell.Ref)).CStr(),
			Cell.bReadOnly ? "" : "\nClick to pick another one, Ctrl+click to type a path");
	}
}

// A drop on the item that was drawn last, and Ctrl+C and Ctrl+V while it has the keyboard. Whether Out was given.
bool TakeReference (
	ImGuiID Id,
	const ReferenceCellHost_H& Host,
	const ReferenceCell_D& Cell,
	const std::optional<assets::SAssetData>& Target,
	assets::SArchiveRef& Out)
{
	const assets::CRegistryView& view = *Host.View;
	if (ImGui::IsItemFocused())
	{
		if (Target && ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_C))
		{
			ImGui::SetClipboardText(assets::MakeReferenceText(view, Target->Record).CStr());
		}
		if (!Cell.bReadOnly && ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_V))
		{
			const char* const text = ImGui::GetClipboardText();
			const std::optional<assets::SRecordId> record =
				text != nullptr ? assets::FindByReferenceText(view, text) : std::nullopt;
			FString refusal = "What was copied is no reference to an asset here.";
			if (record && assets::CanPick(view, MakeRequest(Cell), *record, &refusal))
			{
				Out = assets::MakeReference(view, *record);
				return true;
			}
			Refuse(Id, Host, std::move(refusal));
		}
	}
	if (Cell.bReadOnly)
	{
		return false;
	}
	std::optional<assets::SRecordId> dropped;
	const bool bDropped = AcceptAssets([&] (const std::vector<assets::SelectionEntry_D>& Dragged)
	{
		AssetDropOffer_D offer;
		if (Dragged.size() != 1u || !Dragged.front().Asset.IsValid())
		{
			offer.Refusal = Dragged.size() > 1u ? "one asset at a time" : "a folder is no asset";
			return offer;
		}
		dropped = view.Find(Dragged.front().Asset);
		assets::SAssetData data;
		if (!dropped || !view.GetRecord(*dropped, data))
		{
			offer.Refusal = "it is not there any more";
		}
		else if (assets::CanPick(view, MakeRequest(Cell), *dropped, &offer.Refusal))
		{
			offer.Text = FString::Format("Use {} here", unicode::ToDisplayText(data.Name));
		}
		return offer;
	});
	if (bDropped && dropped)
	{
		Out = assets::MakeReference(view, *dropped);
		return true;
	}
	return false;
}

bool DrawLine (const ReferenceCellHost_H& Host, const ReferenceCell_D& Cell, assets::SArchiveRef& Out)
{
	const ImGuiID id = ImGui::GetID("##cell");
	const float height = ImGui::GetFrameHeight();
	std::optional<assets::SAssetData> target;
	if (!Cell.Ref.IsNull())
	{
		const std::optional<assets::SRecordId> record = Host.View->Find(Cell.Ref.Id);
		assets::SAssetData data;
		if (record && Host.View->GetRecord(*record, data))
		{
			target = data;
		}
	}
	const bool bArrow = target && Host.ShowTarget;
	// A broken one has buttons with words below it instead of the cross.
	const bool bBroken = !Cell.bReadOnly && !Cell.Ref.IsNull() && !target && !Host.bScanning;
	const bool bCross = !Cell.bReadOnly && !Cell.Ref.IsNull() && !bBroken;
	const float width = ImGui::CalcItemWidth() - height * static_cast<float>((bArrow ? 1 : 0) + (bCross ? 1 : 0));
	bool bChosen = false;
	ImGui::BeginGroup();
	const bool bPressed =
		ImGui::InvisibleButton("##cell", ImVec2(std::max(width, height), height), ImGuiButtonFlags_EnableNav);
	DrawOverItem([&] { DrawTarget(Host, Cell, target); });
	bChosen = TakeReference(id, Host, Cell, target, Out);
	if (bArrow)
	{
		ImGui::SameLine(0.0f, 0.0f);
		if (ImGui::ArrowButton("##go", ImGuiDir_Right))
		{
			Host.ShowTarget(target->Id);
		}
		if (ImGui::IsItemHovered())
		{
			ImGui::SetTooltip("Go to it");
		}
	}
	const auto drawClear = [&] (auto DrawButton)
	{
		ImGui::BeginDisabled(Cell.bRequired);
		if (DrawButton())
		{
			Out = {};
			bChosen = true;
		}
		ImGui::EndDisabled();
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		{
			ImGui::SetTooltip("%s", Cell.bRequired ? kNeedsValue : "Clear");
		}
	};
	if (bCross)
	{
		ImGui::SameLine(0.0f, 0.0f);
		drawClear([&] { return ImGui::Button(kClearText, ImVec2(height, height)); });
	}
	if (bBroken)
	{
		if (ImGui::SmallButton("Locate"))
		{
			std::vector<assets::SAssetId> candidates;
			for (const assets::ReferenceCandidate_D& candidate :
				assets::FindReferenceCandidates(*Host.View, Cell.Ref, Cell.Target))
			{
				candidates.push_back(candidate.Asset);
			}
			OpenPicker(id, Host, Cell, std::move(candidates));
		}
		ImGui::SameLine();
		drawClear([] { return ImGui::SmallButton("Clear"); });
	}
	if (gRefusal.Id == id && gRefusal.Object == Host.Object && gRefusal.Until > ImGui::GetTime())
	{
		DrawError(gRefusal.Text);
	}
	ImGui::EndGroup();
	if (bPressed && !Cell.bReadOnly)
	{
		if (ImGui::GetIO().KeyCtrl)
		{
			gTyped.insert_or_assign(
				ImGui::GetID("##ref"),
				TypedReference_D { Host.Object, target ? FString(target->MountPath) : FString(), {}, {}, true });
		}
		else
		{
			OpenPicker(id, Host, Cell, {});
		}
	}
	return DrawPicker(id, Host, Out) || bChosen;
}
#endif
}


bool DrawReferenceCell (
	const IReferenceTextResolver& References,
	const ReferenceCellHost_H& Host,
	const ReferenceCell_D& Cell,
	assets::SArchiveRef& Out)
{
#if FRT_WITH_DEV_TOOLS
	if (Host.View != nullptr)
	{
		return !Cell.bReadOnly && FindTyped(ImGui::GetID("##ref"), Host.Object) != nullptr
			? DrawField(References, Host, Cell, Out)
			: DrawLine(Host, Cell, Out);
	}
#endif
	ui::TextUnformatted(FormatReference(Cell, &References));
	return !Cell.bReadOnly && DrawField(References, Host, Cell, Out);
}
}
#endif
