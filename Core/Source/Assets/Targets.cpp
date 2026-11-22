#include "Assets/Targets.h"

#include <iterator>

#include "Asserts.h"


// The lookups over Targets.inl (AssetManager-Design §7.13; M6 piece C6). Compiled into Release: a package checks a cooked
// registry's or pak's target against its own (GetCurrentTarget, FindTarget).
namespace frt::assets
{
static_assert(std::size(TargetTable) == TargetCount, "Targets.h's table and enum disagree");

const STargetDesc& GetTargetDesc (ETarget Target) noexcept
{
	const uint32 index = static_cast<uint32>(Target);
	frt_assert(index < TargetCount);
	return TargetTable[index < TargetCount ? index : 0u];
}

std::span<const STargetDesc> GetTargets () noexcept
{
	return std::span<const STargetDesc>(TargetTable, TargetCount);
}

std::optional<ETarget> FindTarget (FStringView Name) noexcept
{
	for (uint32 i = 0u; i < TargetCount; ++i)
	{
		if (Name == FStringView(TargetTable[i].Name))
		{
			return static_cast<ETarget>(i);
		}
	}
	return std::nullopt;
}

ETarget GetCurrentTarget () noexcept
{
#if defined(FRT_HEADLESS)
	return ETarget::Win64_Headless;
#else
	return ETarget::Win64_D3D12;
#endif
}

STargetView MakeTargetView (ETarget Target, ETargetFacet Facet) noexcept
{
	const STargetDesc& desc = GetTargetDesc(Target);
	STargetView view;
	switch (Facet)
	{
		case ETargetFacet::None:
			break;
		case ETargetFacet::Rhi:
			view.Rhi = desc.Rhi;
			break;
		case ETargetFacet::Platform:
			view.Rhi = desc.Rhi;
			view.Name = desc.Name;
			break;
	}
	return view;
}
}
