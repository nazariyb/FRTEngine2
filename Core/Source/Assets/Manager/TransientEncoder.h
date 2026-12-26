#pragma once

#include <concepts>
#include <type_traits>

#include "CoreTypes.h"
#include "Reflect/Builtins.h"


namespace frt::graphics
{
struct SMaterialData;
}


/**
 * Which C++ types CAssetManager::RegisterTransient takes, and how it makes one of them into the chunk its asset type
 * decodes (AssetManager-Design §8.14, §10.7):
 *
 * - a reflected type the DataAsset builder builds (a game's data assets, the engine's input maps), as the cooked stream its
 *   document would give: Transient and EditorOnly fields are left out, so the slot has their defaults, and a keyed array is
 *   sorted by its key. The slot holds what the hard references name, each a loaded asset of the field's type; a soft
 *   reference keeps the persistent id of its asset and is empty, with a warning, when it names none with a file;
 * - graphics::SMaterial, as MakeTransientMaterialChunk writes it (Assets/Types/MaterialType.h).
 *
 * The concept decides at compile time what a type's declaration shows. That a reflected type is a DataAsset one is in its
 * descriptor, which only its own .cpp sees, so RegisterTransient refuses any other at run time.
 */
namespace frt::assets
{
namespace transient_encoder
{
// Payloads that have a reflected name, for references, but no document of their own that a caller could fill.
template <typename T>
concept CEnginePayload = std::same_as<T, graphics::SMesh> || std::same_as<T, graphics::SRenderModel>
	|| std::same_as<T, graphics::STexture> || std::same_as<T, graphics::SMaterialData>;

// The name is the message a compiler prints for a type that is refused: geometry is registered through SRenderModel::FromMesh.
template <typename T>
concept CReflectedDataAsset_ForGeometryCallSRenderModelFromMesh =
	std::is_class_v<T> && !CEnginePayload<T> && requires { reflect::TTypeTraits<T>::Desc; };
}


template <typename T>
concept CTransientPayload = std::same_as<T, graphics::SMaterial>
	|| transient_encoder::CReflectedDataAsset_ForGeometryCallSRenderModelFromMesh<T>;
}
