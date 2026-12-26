#pragma once

#include <optional>

#include "Core.h"
#include "CoreTypes.h"
#include "Enum.h"
#include "Assets/AssetRef.h"
#include "Containers/Array.h"
#include "Containers/String.h"
#include "Reflect/ReflectMacros.h"


/**
 * Input actions and input action maps as authored data (AssetManager-Design §6.2, §14.4): the reflected types frt.InputAction
 * and frt.InputActionMap, each the document type of the asset type of its name. A project keeps them as `.frt` files, a map
 * found as InputMap:<file name>:
 *
 *     $type: frt.InputActionMap
 *     $version: 2
 *     Actions:
 *       IA_MoveForward:
 *         Action: { $asset: <guid>, path: /Project/Input/IA_MoveForward.frt }
 *         Bindings: [ "Key W scale=1", "Key S scale=-1" ]
 *
 * An action is a thing a player can do and what kind of value it gives; a map says which controls do it, and under which
 * name the game asks for it. Input/InputMapEvaluator.h turns a map and a device into states, Input/InputBindingText.h is
 * the binding lines' grammar. `$version` starts at 2: version 1 are the line formats `.frtinputaction` and `.frtinputmap`
 * (Assets/Pipeline/Importers/LegacyInputReader.h), which are no documents and which no upgrader reads.
 *
 * The types are registered by Reflect/RegisterCoreTypes.cpp, loaded as every data asset is (Assets/Types/DataAssetType.h),
 * and searched by three keys: an action's Kind, a map's Actions.Name and Actions.Action.
 */
namespace frt::input
{
// Stored by name, so a kind can be added.
enum class EInputActionKind : uint8
{
	Button = 0u,
	Axis
};


struct SInputActionData
{
	EInputActionKind Kind = EInputActionKind::Button;   // authoritative: a map overrides it only with KindOverride
};


struct SInputActionEntry
{
	FString Name;   // the entry's key in the document: what game code asks the evaluator for
	assets::TAssetRef<SInputActionData> Action;
	std::optional<EInputActionKind> KindOverride;   // the action's own kind when absent
	TArray<FString> Bindings;                       // one control a line (ParseInputBinding)
};


struct SInputActionMapData
{
	TArray<SInputActionEntry> Actions;   // in name order, as every keyed array is written
};


// What a player does with one action: this evaluation's answer against the one before.
struct SInputActionState
{
	bool bDown = false;
	bool bPressed = false;
	bool bReleased = false;
	float Value = 0.0f;
};
}


FRT_DECLARE_ENUM_REFLECTION(
	frt::input::EInputActionKind,
	FRT_ENUM_ENTRY(frt::input::EInputActionKind, Button),
	FRT_ENUM_ENTRY(frt::input::EInputActionKind, Axis));

FRT_DECLARE_TYPE(frt::input::EInputActionKind, "frt.InputActionKind");
FRT_DECLARE_TYPE(frt::input::SInputActionData, "frt.InputAction");
FRT_DECLARE_TYPE(frt::input::SInputActionEntry, "frt.InputActionEntry");
FRT_DECLARE_TYPE(frt::input::SInputActionMapData, "frt.InputActionMap");
