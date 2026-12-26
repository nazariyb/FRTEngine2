#include "EditorDialogs.h"


// No dialog is drawn yet: what is asked is dropped, and nothing asks.
namespace frt::editor
{
void EditorDialogs_T::Open (assets::SAssetCommand Command)
{
	(void)Command;
}

void EditorDialogs_T::PickAssetToOpen () {}

void EditorDialogs_T::Ask (
	EditorDialog_D Dialog,
	std::function<void(const EditorDialog_D& Dialog, uint32 Button)> OnAnswer,
	std::function<void(EditorDialog_D& Dialog)> OnChanged)
{
	(void)Dialog;
	(void)OnAnswer;
	(void)OnChanged;
}

void EditorDialogs_T::Answer (DialogAnswer_D NextAnswer)
{
	(void)NextAnswer;
}

bool EditorDialogs_T::IsOpen () const noexcept
{
	return false;
}

void EditorDialogs_T::Draw (const EditorContext_H& Context)
{
	(void)Context;
}

void EditorDialogs_T::ShutDown () {}
}
