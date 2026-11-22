#include "Assets/Targets.h"

#include "Asserts.h"


// Stage-0 stub (design M6 brief, S0 item 7): the table is Targets.inl (Targets.h's TargetTable), but nothing looks a
// target up before C6, so every function asserts and answers emptily. Piece C6 replaces this file with the lookups.
namespace frt::assets
{
const STargetDesc& GetTargetDesc (ETarget /*Target*/) noexcept
{
	frt_assert(false);   // GetTargetDesc is not implemented until C6
	static constexpr STargetDesc empty;
	return empty;
}

std::span<const STargetDesc> GetTargets () noexcept
{
	frt_assert(false);   // GetTargets is not implemented until C6
	return {};
}

std::optional<ETarget> FindTarget (FStringView /*Name*/) noexcept
{
	frt_assert(false);   // FindTarget is not implemented until C6
	return std::nullopt;
}

ETarget GetCurrentTarget () noexcept
{
	frt_assert(false);   // GetCurrentTarget is not implemented until C6
	return ETarget::Win64_D3D12;
}

STargetView MakeTargetView (ETarget /*Target*/, ETargetFacet /*Facet*/) noexcept
{
	frt_assert(false);   // MakeTargetView is not implemented until C6
	return {};
}
}
