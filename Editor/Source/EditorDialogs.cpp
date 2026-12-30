#include "EditorDialogs.h"

#include <cstdio>
#include <optional>
#include <utility>

#include "imgui.h"

#include "Assets/AssetRegistry.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Assets/Browsing/PickerQuery.h"
#include "Assets/Editing/DocumentSet.h"
#include "Assets/Registry/RegistryView.h"
#include "Engine/Engine.h"
#include "Platform/Process.h"

#include "CommandLine.h"
#include "EditorContext.h"
#include "EditorPanels.h"


namespace frt::editor
{
namespace
{
// Moves with every change of an open document that the command names.
[[nodiscard]] uint64 GetDocumentStamp (const assets::CDocumentSet& Documents, const assets::SAssetCommand& Command)
{
	uint64 stamp = 0u;
	for (const assets::AssetCommandItem_D& item : Command.Items)
	{
		if (const assets::CDataDocument* const document = Documents.Find({ item.Asset.Guid, 0u }))
		{
			// No two states of any documents have the same revision.
			stamp = stamp * 31u + document->GetRevision() * 2u + (document->IsDirty() ? 1u : 0u);
		}
	}
	return stamp;
}
}


void EditorDialogs_T::Open (assets::SAssetCommand Command)
{
	Commands.Open(std::move(Command));
}

void EditorDialogs_T::PickAssetToOpen ()
{
	ui::AssetPickerSetup_D setup;
	setup.Title = "Open an asset";
	setup.bOfferNone = false;
	setup.bCentered = true;
	setup.bOpens = true;
	AssetToOpen.Open(std::move(setup));
}

void EditorDialogs_T::Ask (EditorDialog_D Dialog, DialogQueue_T::Answer_T OnAnswer, DialogQueue_T::Change_T OnChanged)
{
	(void)Questions.Ask(std::move(Dialog), std::move(OnAnswer), std::move(OnChanged));
}

void EditorDialogs_T::Answer (DialogAnswer_D NextAnswer)
{
	Questions.Answer(std::move(NextAnswer));
}

void EditorDialogs_T::DrawAssetToOpen (
	const EditorContext_H& Context,
	const ui::AssetPickerHost_H& PickerHost,
	bool bUnattended)
{
	// A dialog that came meanwhile goes first.
	if (!AssetToOpen.IsOpen() || Questions.IsOpen())
	{
		return;
	}
	std::optional<ui::PickedAsset_D> picked = AssetToOpen.Draw(PickerHost);
	if (bUnattended && AssetToOpen.IsOpen())
	{
		const std::optional<DialogAnswer_D> answer = Questions.TakeAnswer();
		if (answer && answer->Picked)
		{
			picked = ui::PickedAsset_D { *answer->Picked, answer->Button == FStringView("Show in browser") };
		}
		else
		{
			std::printf("[editor] nobody picks the asset to open: cancelled\n");
		}
		AssetToOpen.Close();
	}
	if (picked && picked->Asset.IsValid())
	{
		if (picked->bShow)
		{
			Context.Panels.ShowInBrowser({ picked->Asset, {} });
		}
		else
		{
			Context.Panels.OpenAsset({ picked->Asset, {} });
		}
	}
}

void EditorDialogs_T::Draw (const EditorContext_H& Context)
{
	const bool bUnattended = !bAttended && platform::IsUnattended();
	CommandDialogsHost_H host;
	host.Seconds = ImGui::GetTime();
	if (assets::AssetCommands_T* const commands = Context.Commands)
	{
		host.RequestPlan = [commands] (assets::SAssetCommand Command)
		{
			return commands->RequestPlan(std::move(Command));
		};
		host.GetPlan = [commands] (uint64 Ticket) { return commands->GetPlan(Ticket); };
		host.GetState = [commands] (uint64 Ticket) { return commands->GetOutcome(Ticket).State; };
		host.Submit = [commands] (assets::SAssetCommand Command) { (void)commands->Submit(std::move(Command)); };
		host.GetDocumentStamp = [&documents = Context.Documents] (const assets::SAssetCommand& Command)
		{
			return GetDocumentStamp(documents, Command);
		};
		host.View = Context.View.get();
	}
	Commands.Update(host, Questions);
	Context.Line.SetPreparing(Commands.GetPreparing());
	if (FString cancelled = Commands.TakeCancelled(); !cancelled.IsEmpty())
	{
		Context.Line.SetCancelled(std::move(cancelled));
	}
	ui::AssetPickerHost_H pickerHost;
	pickerHost.View = Context.View.get();
	pickerHost.State = &Context.State;
	pickerHost.FindPicture = [&panels = Context.Panels] (const assets::SAssetId& Asset)
	{
		return panels.Thumbnails.Find(Asset);
	};
	const assets::CAssetRegistry* const registry = Context.Engine.GetAssetRegistry();
	pickerHost.bScanning = registry != nullptr && !registry->IsInitialScanComplete();
	pickerHost.VcsStatus = Context.VcsStatus;
	Questions.Draw(bUnattended, pickerHost);
	DrawAssetToOpen(Context, pickerHost, bUnattended);
}

void EditorDialogs_T::ShutDown ()
{
	Commands.Clear();
	Questions.Clear();
	AssetToOpen.Close();
}
}
