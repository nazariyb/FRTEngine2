#include "EditorDialogs.h"

#include <utility>

#include "Platform/Process.h"


// The dialogs of the commands and the picker are not built yet: Open and PickAssetToOpen do nothing, and nothing calls them
// but the key of "Open an asset".
namespace frt::editor
{
void EditorDialogs_T::Open (assets::SAssetCommand Command)
{
	(void)Command;
}

void EditorDialogs_T::PickAssetToOpen () {}

void EditorDialogs_T::Ask (EditorDialog_D Dialog, DialogQueue_T::Answer_T OnAnswer, DialogQueue_T::Change_T OnChanged)
{
	Questions.Ask(std::move(Dialog), std::move(OnAnswer), std::move(OnChanged));
}

void EditorDialogs_T::Answer (DialogAnswer_D NextAnswer)
{
	Questions.Answer(std::move(NextAnswer));
}

void EditorDialogs_T::Draw (const EditorContext_H& Context)
{
	(void)Context;
	Questions.Draw(platform::IsUnattended());
}

void EditorDialogs_T::ShutDown ()
{
	Questions.Clear();
}
}
