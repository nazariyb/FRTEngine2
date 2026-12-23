#include "Input/InputMapEvaluator.h"

#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

#include "Assets/Runtime/SlotApi.h"
#include "Input/InputBindingText.h"
#include "Input/InputSystem.h"
#include "Math/MathUtility.h"


namespace frt::input
{
namespace
{
bool IsEitherKeyDown (const CInputSystem& Device, WindowId Window, KeyCode Left, KeyCode Right)
{
	return Device.IsKeyDown(Left, Window) || Device.IsKeyDown(Right, Window);
}

bool AreModifiersDown (SFlags<EInputModifier> Required, const CInputSystem& Device, WindowId Window)
{
	return (!Required.HasFlag(EInputModifier::Shift) || IsEitherKeyDown(Device, Window, KeyCode::LeftShift, KeyCode::RightShift))
		&& (!Required.HasFlag(EInputModifier::Ctrl) || IsEitherKeyDown(Device, Window, KeyCode::LeftCtrl, KeyCode::RightCtrl))
		&& (!Required.HasFlag(EInputModifier::Alt) || IsEitherKeyDown(Device, Window, KeyCode::LeftAlt, KeyCode::RightAlt))
		&& (!Required.HasFlag(EInputModifier::Super) || IsEitherKeyDown(Device, Window, KeyCode::LeftMeta, KeyCode::RightMeta))
		&& (!Required.HasFlag(EInputModifier::CapsLock) || Device.IsKeyDown(KeyCode::CapsLock, Window))
		&& (!Required.HasFlag(EInputModifier::NumLock) || Device.IsKeyDown(KeyCode::NumLock, Window));
}

float EvaluateBinding (const SInputBinding& Binding, const CInputSystem& Device, WindowId Window)
{
	if (!AreModifiersDown(Binding.Modifiers, Device, Window))
	{
		return 0.0f;
	}
	bool bDown = false;
	switch (Binding.Type)
	{
		case EInputBindingType::Key: bDown = Device.IsKeyDown(Binding.Key, Window);
			break;
		case EInputBindingType::MouseButton: bDown = Device.IsMouseButtonDown(Binding.MouseButton, Window);
			break;
		case EInputBindingType::GamepadButton: bDown = Device.IsGamepadButtonDown(Binding.GamepadIndex, Binding.GamepadButton, Window);
			break;
		case EInputBindingType::GamepadAxis:
		{
			if (!Device.IsGamepadConnected(Binding.GamepadIndex, Window))
			{
				return 0.0f;
			}
			// The dead zone is of the stick, before the scale.
			const float value = Device.GetGamepadAxis(Binding.GamepadIndex, Binding.GamepadAxis, Window);
			return (std::abs(value) < Binding.Deadzone ? 0.0f : value) * Binding.Scale;
		}
		default: break;
	}
	return bDown ? Binding.Scale : 0.0f;
}
}


struct CInputMapEvaluator::SImpl
{
	struct SAction
	{
		FString Name;
		EInputActionKind Kind = EInputActionKind::Button;
		std::vector<SInputBinding> Bindings;
	};
	// What an action asset looked like when the map was resolved: its slot (none while nothing loaded it) and its version.
	struct SActionVersion
	{
		assets::SAssetId64 Id;
		assets::HAsset Slot;
		uint32 Version = 0u;
	};

	assets::TAssetPtr<SInputActionMapData> Map;
	bool bResolved = false;
	bool bMapReady = false;
	bool bMapFailed = false;
	uint32 MapVersion = 0u;
	std::vector<SActionVersion> Versions;   // of the actions the map names, in its order
	std::vector<SAction> Actions;           // by name
	std::vector<SInputActionState> States;  // Actions' states
	// The names that were down when the map went away, for as long as the next one has not loaded.
	std::vector<FString> Held;

	[[nodiscard]] static SActionVersion ReadVersion (assets::SAssetId64 Id)
	{
		const assets::HAsset slot = assets::detail::FindLoaded(Id);
		return SActionVersion { Id, slot, assets::detail::GetContentVersion(slot) };
	}

	[[nodiscard]] bool IsCurrent () const
	{
		if (!bResolved || !Map.IsValid())
		{
			return bResolved;
		}
		return bMapReady == Map.IsReady() && bMapFailed == Map.HasFailed() && MapVersion == Map.GetContentVersion()
			&& std::all_of(Versions.begin(), Versions.end(), [] (const SActionVersion& Known)
			{
				const SActionVersion now = ReadVersion(Known.Id);
				return now.Slot == Known.Slot && now.Version == Known.Version;
			});
	}

	[[nodiscard]] std::vector<SAction>::const_iterator Find (FStringView Name) const
	{
		const auto found = std::lower_bound(Actions.begin(), Actions.end(), Name,
			[] (const SAction& Action, FStringView Wanted) { return Action.Name.View() < Wanted; });
		return found != Actions.end() && found->Name.View() == Name ? found : Actions.end();
	}

	void Resolve ()
	{
		for (size_t i = 0u; i < Actions.size(); ++i)
		{
			const bool bKnown = std::find(Held.begin(), Held.end(), Actions[i].Name) != Held.end();
			if (States[i].bDown && !bKnown)
			{
				Held.push_back(Actions[i].Name);
			}
		}
		Actions.clear();
		States.clear();
		Versions.clear();
		bResolved = true;
		bMapReady = Map.IsReady();
		bMapFailed = Map.HasFailed();
		MapVersion = Map.GetContentVersion();

		const SInputActionMapData* const data = bMapReady ? Map.Get() : nullptr;
		if (data != nullptr)
		{
			Actions.reserve(data->Actions.Count());
			Versions.reserve(data->Actions.Count());
			for (const SInputActionEntry& entry : data->Actions)
			{
				Versions.push_back(ReadVersion(entry.Action.Id));
				const SInputActionData* const action = entry.Action.Get();
				SAction& resolved = Actions.emplace_back();
				resolved.Name = entry.Name;
				resolved.Kind = entry.KindOverride.value_or(action != nullptr ? action->Kind : EInputActionKind::Button);
				resolved.Bindings.reserve(entry.Bindings.Count());
				for (const FString& text : entry.Bindings)
				{
					SInputBinding binding;
					if (ParseInputBinding(text, binding))
					{
						resolved.Bindings.push_back(binding);
					}
				}
			}
			// A document's entries come sorted; a map built in memory may have any order.
			std::stable_sort(Actions.begin(), Actions.end(), [] (const SAction& A, const SAction& B) { return A.Name.View() < B.Name.View(); });
			States.resize(Actions.size());
			for (size_t i = 0u; i < Actions.size(); ++i)
			{
				States[i].bDown = std::find(Held.begin(), Held.end(), Actions[i].Name) != Held.end();
			}
		}
		if (data != nullptr || !Map.IsValid() || bMapFailed)
		{
			Held.clear();   // the map that decides is here: what it does not hold is over
		}
	}
};


CInputMapEvaluator::CInputMapEvaluator ()
	: Impl(std::make_unique<SImpl>())
{}

CInputMapEvaluator::CInputMapEvaluator (assets::TAssetPtr<SInputActionMapData> Map)
	: CInputMapEvaluator()
{
	SetMap(std::move(Map));
}

CInputMapEvaluator::~CInputMapEvaluator () = default;
CInputMapEvaluator::CInputMapEvaluator (CInputMapEvaluator&& Other) noexcept = default;
CInputMapEvaluator& CInputMapEvaluator::operator= (CInputMapEvaluator&& Other) noexcept = default;

void CInputMapEvaluator::SetMap (assets::TAssetPtr<SInputActionMapData> Map)
{
	if (Impl->bResolved && Impl->Map == Map)
	{
		return;
	}
	Impl->Map = std::move(Map);
	Impl->Resolve();
}

const assets::TAssetPtr<SInputActionMapData>& CInputMapEvaluator::GetMap () const noexcept
{
	return Impl->Map;
}

void CInputMapEvaluator::Evaluate (const CInputSystem* Device, WindowId Window)
{
	if (!Impl->IsCurrent())
	{
		Impl->Resolve();
	}
	if (Device == nullptr)
	{
		Impl->Held.clear();   // released with the rest, though the map that has them still loads
	}
	for (size_t i = 0u; i < Impl->Actions.size(); ++i)
	{
		const SImpl::SAction& action = Impl->Actions[i];
		SInputActionState& state = Impl->States[i];
		const bool bWasDown = state.bDown;
		state.bDown = false;
		state.Value = 0.0f;
		if (Device != nullptr && action.Kind == EInputActionKind::Button)
		{
			state.bDown = std::any_of(action.Bindings.begin(), action.Bindings.end(),
				[&] (const SInputBinding& Binding) { return EvaluateBinding(Binding, *Device, Window) != 0.0f; });
			state.Value = state.bDown ? 1.0f : 0.0f;
		}
		else if (Device != nullptr && action.Kind == EInputActionKind::Axis)
		{
			float sum = 0.0f;
			for (const SInputBinding& binding : action.Bindings)
			{
				sum += EvaluateBinding(binding, *Device, Window);
			}
			state.Value = math::Clamp(sum, -1.0f, 1.0f);
			state.bDown = std::abs(state.Value) > 0.0f;
		}
		state.bPressed = !bWasDown && state.bDown;
		state.bReleased = bWasDown && !state.bDown;
	}
}

const SInputActionState* CInputMapEvaluator::FindActionState (FStringView Name) const
{
	const auto found = Impl->Find(Name);
	return found != Impl->Actions.end() ? &Impl->States[static_cast<size_t>(found - Impl->Actions.begin())] : nullptr;
}

std::span<const SInputActionState> CInputMapEvaluator::GetActionStates () const
{
	return Impl->States;
}
}
