#pragma once

#include <memory>
#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Containers/String.h"
#include "Input/InputActionData.h"
#include "Input/InputTypes.h"


/**
 * An input action map in use (AssetManager-Design §14.4): the map asset and what the player does with each of its actions.
 * Whoever reads the actions owns one - a game, or each local player - and evaluates it once per tick:
 *
 *     CInputMapEvaluator Input { Manager.LoadNow<SInputActionMapData>(FlyMap) };
 *     ...
 *     Input.Evaluate(Device);
 *     if (const SInputActionState* fire = Input.FindActionState("IA_Fire"); fire != nullptr && fire->bPressed) ...
 *
 * - An action of kind Button is down while any of its bindings is, with the value 1 or 0. One of kind Axis has the sum of
 *   its bindings' values, clamped to [-1, 1], and is down while that is not 0. The kind is the action asset's, unless the
 *   map's entry overrides it.
 * - It resolves names, kinds and binding texts once, and again when the content version of the map or of any action it
 *   names changes: an edited or reloaded file takes effect at the next Evaluate. An action that is held through such a
 *   change, or through SetMap to a map that has it too, stays held: neither bPressed nor bReleased is set. That holds over
 *   the frames the new map still loads, unless an Evaluate without a device releases it meanwhile.
 * - An empty handle gives no actions, and so does a map while it loads or once it has failed (LOAD001 said why). An action
 *   that failed to load counts as a Button, its type's default. A binding that does not parse counts for nothing (the
 *   import reported it, DATA007).
 * - Several evaluators may share a map. A map made in code works like one from a file once it is registered, with the actions
 *   it names loaded (CAssetManager::RegisterTransient). Nothing writes a file.
 *
 * Main thread. Not copyable: copy the map (GetMap) into a new one.
 */
namespace frt::input
{
class CInputSystem;


class FRT_CORE_API CInputMapEvaluator final
{
public:
	CInputMapEvaluator ();
	explicit CInputMapEvaluator (assets::TAssetPtr<SInputActionMapData> Map);
	~CInputMapEvaluator ();
	CInputMapEvaluator (CInputMapEvaluator&& Other) noexcept;
	CInputMapEvaluator& operator= (CInputMapEvaluator&& Other) noexcept;
	CInputMapEvaluator (const CInputMapEvaluator&) = delete;
	CInputMapEvaluator& operator= (const CInputMapEvaluator&) = delete;

	// Null: no actions.
	void SetMap (assets::TAssetPtr<SInputActionMapData> Map);
	[[nodiscard]] const assets::TAssetPtr<SInputActionMapData>& GetMap () const noexcept;

	// Once per tick. Null: a player without a device, so every action is released.
	void Evaluate (const CInputSystem* Device, WindowId Window = InvalidWindowId);

	// The state of the last Evaluate, or null for a name the map does not have. States are valid until the next Evaluate or
	// SetMap.
	[[nodiscard]] const SInputActionState* FindActionState (FStringView Name) const;
	// Every action's state, in the map's order: by name.
	[[nodiscard]] std::span<const SInputActionState> GetActionStates () const;

private:
	struct SImpl;
	std::unique_ptr<SImpl> Impl;   // never null, but in an evaluator that was moved from
};
}
