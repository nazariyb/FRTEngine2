#include "ContentBrowserPanel.h"


// Not drawn yet.
namespace frt::editor
{
void ContentBrowserPanel_T::Draw (const EditorContext_H& Context)
{
	(void)Context;
}

void ContentBrowserPanel_T::Execute (EEditorCommand Command, const EditorContext_H& Context)
{
	(void)Command;
	(void)Context;
}

void ContentBrowserPanel_T::Show (const assets::SelectionEntry_D& Entry)
{
	(void)Entry;
}

void ContentBrowserPanel_T::ShutDown () {}
}
