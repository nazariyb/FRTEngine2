#include "TableEditorPanel.h"


// Not drawn yet.
namespace frt::editor
{
void TableEditorPanel_T::Draw (const EditorContext_H& Context)
{
	(void)Context;
}

void TableEditorPanel_T::Execute (EEditorCommand Command, const EditorContext_H& Context)
{
	(void)Command;
	(void)Context;
}

void TableEditorPanel_T::Open (const assets::SelectionEntry_D& Entry)
{
	(void)Entry;
}

void TableEditorPanel_T::ShutDown () {}
}
