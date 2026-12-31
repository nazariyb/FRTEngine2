#include "EditorClosing.h"

#include <algorithm>
#include <utility>

#include "Assets/Editing/DataDocument.h"
#include "Assets/Editing/DocumentSet.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Log/Log.h"


namespace frt::editor
{
namespace
{
// The dialog's buttons, from left to right.
enum class Button_E : uint8
{
	Save,
	Discard,
	Cancel,
};


[[nodiscard]] bool HasEnded (assets::AssetCommandState_E State) noexcept
{
	return State != assets::AssetCommandState_E::Queued && State != assets::AssetCommandState_E::Running;
}

// What follows from the ticks as they are.
void WriteNotes (EditorDialog_D& Dialog)
{
	const size_t lost =
		std::ranges::count_if(Dialog.Lines, [] (const assets::PlanChoice_D& Line) { return !Line.bSelected; });
	const size_t refused = std::ranges::count_if(
		Dialog.Lines, [] (const assets::PlanChoice_D& Line) { return Line.bSelected && !Line.Refusal.IsEmpty(); });
	Dialog.Notes.clear();
	if (refused != 0u)
	{
		// Mostly the next try is refused as well: the ways out of it.
		const bool bOne = refused == 1u;
		Dialog.Notes.push_back(FString::Format(
			"{} {} not saved. Untick {} to close without {} changes, or cancel and use Revert in the Inspector.",
			refused, bOne ? "file was" : "files were", bOne ? "it" : "them", bOne ? "its" : "their"));
	}
	if (lost != 0u)
	{
		Dialog.Notes.push_back(FString::Format("Changes in {} {} will be lost.", lost, lost == 1u ? "file" : "files"));
	}
}
}


EditorClosing_T::EditorClosing_T (const assets::CDocumentSet& InDocuments, Ask_T InAsk)
	: Documents(InDocuments)
	, AskUser(std::move(InAsk))
{}

void EditorClosing_T::Request (ClosingKind_E Wanted, bool bAsk)
{
	if (Step != Step_E::None || Wanted == ClosingKind_E::None)
	{
		return;
	}
	Kind = Wanted;
	Step = Step_E::Requested;
	bAskUser = bAsk;
	bCloseNow = false;
	Discarded.clear();
}

std::vector<const assets::CDataDocument*> EditorClosing_T::FindUnsaved () const
{
	std::vector<const assets::CDataDocument*> unsaved;
	for (const assets::CDataDocument* document : Documents.GetDocuments())
	{
		if (document->IsDirty() || Documents.HasPendingEdit(document->GetId()))
		{
			unsaved.push_back(document);
		}
	}
	return unsaved;
}

void EditorClosing_T::GiveUp (const assets::SAssetId& Id)
{
	const assets::CDataDocument* const document = Documents.Find(Id);
	if (document != nullptr)
	{
		const uint64 revision = Documents.HasPendingEdit(Id) ? 0u : document->GetRevision();
		Discarded.push_back({ Id, Documents.GetLastEdit(Id), revision });
	}
}

bool EditorClosing_T::IsGivenUp (const assets::CDataDocument& Document) const
{
	const auto found = std::ranges::find(Discarded, Document.GetId(), &GivenUp_D::Id);
	return found != Discarded.end() && found->LastEdit == Documents.GetLastEdit(found->Id)
		&& (found->Revision == 0u || found->Revision == Document.GetRevision());
}

void EditorClosing_T::Ask (
	std::vector<const assets::CDataDocument*> Unsaved,
	const assets::AssetCommandOutcome_D& LastSave)
{
	EditorDialog_D dialog;
	dialog.Title = "Save changes before closing?";
	dialog.bTicks = true;
	Listed.clear();
	for (const assets::CDataDocument* document : Unsaved)
	{
		Listed.push_back(document->GetId());
		assets::PlanChoice_D& line = dialog.Lines.emplace_back();
		line.Subject = FString(document->GetMountPath());
		line.bSelected = !IsGivenUp(*document);
		const auto problem = std::ranges::find(LastSave.Problems, line.Subject, &SDiagnostic::Subject);
		if (problem != LastSave.Problems.end())
		{
			line.Refusal = problem->Message;
		}
	}
	dialog.Buttons = { { "Save and close" }, { "Discard all and close", {}, true }, { "Cancel" } };
	Step = Step_E::Asking;
	AskUser(
		std::move(dialog), [this] (const EditorDialog_D& Answered, uint32 Button) { TakeAnswer(Answered, Button); },
		&WriteNotes);
}

void EditorClosing_T::TakeAnswer (const EditorDialog_D& Dialog, uint32 Button)
{
	Ticked.clear();
	Discarded.clear();
	switch (static_cast<Button_E>(Button))
	{
		case Button_E::Save:
		{
			for (size_t i = 0u; i < Listed.size(); ++i)
			{
				if (Dialog.Lines[i].bSelected)
				{
					Ticked.push_back(Listed[i]);
				}
				else
				{
					GiveUp(Listed[i]);
				}
			}
			Step = Step_E::Answered;
			return;
		}
		case Button_E::Discard:
		{
			for (const assets::SAssetId& id : Listed)
			{
				GiveUp(id);
			}
			Step = Step_E::Answered;
			return;
		}
		case Button_E::Cancel: break;
	}
	Step = Step_E::None;
	Kind = ClosingKind_E::None;
}

bool EditorClosing_T::AskAboutUnsaved (const assets::AssetCommandOutcome_D& LastSave)
{
	std::vector<const assets::CDataDocument*> unsaved = FindUnsaved();
	const auto isWanted = [this] (const assets::CDataDocument* Document) { return !IsGivenUp(*Document); };
	if (!bAskUser || std::ranges::none_of(unsaved, isWanted))
	{
		return false;
	}
	Ask(std::move(unsaved), LastSave);
	return true;
}

ClosingKind_E EditorClosing_T::Update (assets::AssetCommands_T* Commands)
{
	if (Step == Step_E::Requested)
	{
		if (AskAboutUnsaved({}))
		{
			return ClosingKind_E::None;
		}
		Step = Step_E::Finishing;
	}
	if (Step == Step_E::Answered)
	{
		assets::SAssetCommand save;
		save.Kind = assets::AssetCommandKind_E::Save;
		for (const assets::SAssetId& id : Ticked)
		{
			save.Items.push_back({ .Asset = id });
		}
		// Documents are open only where the commands run.
		SaveTicket = save.Items.empty() || Commands == nullptr ? 0u : Commands->Submit(std::move(save));
		Step = Step_E::Saving;
	}
	if (Step == Step_E::Saving)
	{
		assets::AssetCommandOutcome_D outcome;
		if (SaveTicket != 0u)
		{
			outcome = Commands->GetOutcome(SaveTicket);
			if (!HasEnded(outcome.State))
			{
				return ClosingKind_E::None;
			}
		}
		if (AskAboutUnsaved(outcome))
		{
			return ClosingKind_E::None;
		}
		Step = Step_E::Finishing;
	}
	if (Step != Step_E::Finishing || (!bCloseNow && Commands != nullptr && Commands->CountCommands() != 0u))
	{
		return ClosingKind_E::None;
	}
	const bool bDrops = bCloseNow && Commands != nullptr;
	if (bDrops)
	{
		Commands->DropWaiting();   // in every frame: a command may have come since
	}
	// While the commands were at work the user could go on editing.
	if (AskAboutUnsaved({}))
	{
		return ClosingKind_E::None;
	}
	// The end would wait for that one too, but in a window that does not answer.
	if (bDrops && Commands->IsWriting())
	{
		return ClosingKind_E::None;
	}
	if (!bAskUser)
	{
		for (const assets::CDataDocument* document : FindUnsaved())
		{
			log::Warning("editor", "closing without the unsaved changes in {}", document->GetMountPath());
		}
	}
	Step = Step_E::None;
	return std::exchange(Kind, ClosingKind_E::None);
}

void EditorClosing_T::CloseNow () noexcept
{
	bCloseNow = true;
}
}
