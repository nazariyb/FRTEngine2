#pragma once

#include <memory>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Reflect/DataTree.h"
#include "Reflect/TypeDesc.h"


namespace frt
{
struct SDiagnostic;
}


namespace frt::assets
{
/**
 * An open document as it was at one revision, unchanged ever after, so that a worker may read it while the document is edited
 * (CDataDocument::TakeSnapshot): what the build of an unsaved edit reads (IBuildProvider::RunTransient) and the plan of a row
 * command. It says nothing of how it holds the document.
 */
class FRT_CORE_API DocumentSnapshot_D
{
public:
	[[nodiscard]] static std::shared_ptr<const DocumentSnapshot_D> FromTree (reflect::CDataTree Tree);

	// The document of type Type as the canonical bytes that a save would write (reflect::EmitDocument). False, with Out empty
	// and OutError filled when it is given, when it cannot be written. Any thread.
	bool Emit (reflect::TypeId Type, FString& Out, SDiagnostic* OutError) const;

private:
	reflect::CDataTree Tree;
};
}
