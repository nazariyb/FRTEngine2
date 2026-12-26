#include "Assets/Editing/DocumentSnapshot.h"

#include <utility>

#include "Diagnostics/Diagnostics.h"
#include "Reflect/DocumentIO.h"


namespace frt::assets
{
std::shared_ptr<const DocumentSnapshot_D> DocumentSnapshot_D::FromTree (reflect::CDataTree Tree)
{
	auto snapshot = std::make_shared<DocumentSnapshot_D>();
	snapshot->Tree = std::move(Tree);
	return snapshot;
}

bool DocumentSnapshot_D::Emit (reflect::TypeId Type, FString& Out, SDiagnostic* OutError) const
{
	return reflect::EmitDocument(Tree, Type, Out, OutError);
}
}
