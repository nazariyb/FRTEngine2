#include "Input/KeyScopes.h"

#include <algorithm>

#include "Input/InputSystem.h"


#if FRT_WITH_DEV_TOOLS
namespace frt::input
{
bool DoesTextFieldPass (const SInputChord& Chord) noexcept
{
	if (Chord.Key >= KeyCode::F1 && Chord.Key <= KeyCode::F12)
	{
		return true;
	}
	SFlags<EInputModifier> save = EInputModifier::Ctrl;
	SFlags<EInputModifier> saveAll = save;
	saveAll += EInputModifier::Shift;
	return Chord == SInputChord { KeyCode::S, save } || Chord == SInputChord { KeyCode::S, saveAll };
}

std::vector<uint32> FindPressedCommands (
	const CInputSystem& Input,
	std::span<const ScopedChord_D> Bindings,
	const KeyFocus_D& Focus)
{
	std::vector<uint32> commands;
	if (Focus.bTaken)
	{
		return commands;
	}
	for (const ScopedChord_D& binding : Bindings)
	{
		if (!WasChordPressed(Input, binding.Chord) || (Focus.bTextField && !DoesTextFieldPass(binding.Chord)))
		{
			continue;
		}
		const auto isFocused = [&Focus] (const ScopedChord_D& Binding) { return Binding.Scopes.HasFlag(Focus.Scope); };
		if (!isFocused(binding))
		{
			const bool bTaken = std::ranges::any_of(
				Bindings,
				[&] (const ScopedChord_D& Other) { return Other.Chord == binding.Chord && isFocused(Other); });
			if (bTaken || !binding.Scopes.HasFlag(CommandScopeFlags_E::Everywhere))
			{
				continue;
			}
		}
		if (std::ranges::find(commands, binding.Command) == commands.end())
		{
			commands.push_back(binding.Command);
		}
	}
	return commands;
}

std::vector<std::pair<uint32, uint32>> FindChordConflicts (std::span<const ScopedChord_D> Bindings)
{
	std::vector<std::pair<uint32, uint32>> conflicts;
	for (uint32 a = 0u; a < Bindings.size(); ++a)
	{
		for (uint32 b = a + 1u; b < Bindings.size(); ++b)
		{
			if (Bindings[a].Command != Bindings[b].Command && Bindings[a].Chord == Bindings[b].Chord
				&& Bindings[a].Scopes.HasAny(Bindings[b].Scopes))
			{
				conflicts.emplace_back(a, b);
			}
		}
	}
	return conflicts;
}
}
#endif
