#pragma once

#include <memory>
#include <span>

#include "CoreTypes.h"
#include "Containers/String.h"
#include "Reflect/DataTree.h"
#include "Reflect/TypeDesc.h"


/**
 * The defaults tree (M6 decision 15; piece H6 moved it here from TypeRegistry.cpp): the C++ default value of a registered
 * struct as a full tree, which CTypeRegistry::GetDefaultsTree hands to any thread - the asset pipeline's gatherer takes what
 * a document leaves out from it, and WriteCookedFromTree on a builder's worker takes the C++ defaults layer from it.
 *
 * It is what the DataAsset and DataTable builders cook a document over, so this file is one of their sources (their rows
 * in Assets/BuilderVersions.inl list it): a change of how the tree is made is a change of what they write. The registry
 * only stores the tree this makes and hands it out (TypeRegistry.cpp), so the registry's own file stays out of the
 * builders' rows. Internal to Core.
 */
namespace frt::reflect
{
class CTypeRegistry;


namespace detail
{
/**
 * The defaults tree of Type's default value Instance (finalize's temporary instance): WriteDefaultValueTree (every serialized
 * field, meta::Deprecated ones included; every reference null, M6 decision 7). It must say what the instance says: it is
 * refused, null with OutError's reason, when its text cannot hold a value of the instance (an enum value no entry names,
 * flag bits no entry names, a custom value its ops cannot write) or does not cook back to the instance's bytes in either
 * variant - Cook (CookImage: the cook-variant default image's value bytes, without its trailing reference table) and Dev
 * (written here from Instance), which keeps EditorOnly fields. Main thread (finalize).
 */
[[nodiscard]] std::unique_ptr<CDataTree> MakeDefaultsTree (
	CTypeRegistry& Registry,
	TypeId Type,
	const void* Instance,
	std::span<const uint8> CookImage,
	FString& OutError);
}
}
