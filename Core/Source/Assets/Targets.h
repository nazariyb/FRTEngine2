#pragma once

#include <optional>
#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"


/**
 * Targets and target facets (AssetManager-Design §7.13; M6 piece C6 defines the functions in Assets/Targets.cpp). The
 * table is Assets/Targets.inl. A dev host builds and loads for the target it runs as: GetCurrentTarget() is Win64-D3D12
 * in a D3D12 build and Win64-Headless in a Headless one; `assets build --target=` and `assets cook --target=` name any.
 *
 * Facets. Every builder declares which part of the target its output depends on (SAssetBuilderInfo::Facet,
 * Assets/Pipeline/Builders/AssetBuilder.h). Only that part enters the step's key and reaches the builder: MakeTargetView
 * fills the declared facets and leaves the rest empty, so a facet-None builder cannot depend on the target by accident.
 *
 *   Facet      Key carries                          Builders in M6
 *   None       nothing                              DataAsset, DataTable, Raw, every Translate step
 *   Rhi        the RHI name ("None" headless)       none in M6 (Texture, Shader.Dxil, Mesh later); TestBuilders' control
 *   Platform   the full target name                 none yet
 */
namespace frt::assets
{
enum class ETargetFacet : uint8
{
	None,
	Rhi,
	Platform,
};

#define FRT_TARGET(Enumerator, Name, Platform, Rhi, Flavour) Enumerator,
enum class ETarget : uint8
{
#include "Assets/Targets.inl"
	Count,
};
#undef FRT_TARGET

inline constexpr uint32 TargetCount = static_cast<uint32>(ETarget::Count);


// One row of Targets.inl.
struct STargetDesc
{
	FStringLiteral Name;       // "Win64-D3D12": stable; in files, keys and the pak header
	FStringLiteral Platform;   // "Win64"
	FStringLiteral Rhi;        // "D3D12"; "None" for headless targets
	FStringLiteral Flavour;    // "Client" | "Headless"
};


#define FRT_TARGET(Enumerator, Name, Platform, Rhi, Flavour) STargetDesc { Name, Platform, Rhi, Flavour },
inline constexpr STargetDesc TargetTable[TargetCount] = {
#include "Assets/Targets.inl"
};
#undef FRT_TARGET


// What a build step sees through IBuildContext::GetTarget: its declared facets only.
struct STargetView
{
	FStringView Rhi;    // set for facets Rhi and Platform
	FStringView Name;   // set for facet Platform only
};


// The row of Target (Target < Count).
[[nodiscard]] FRT_CORE_API const STargetDesc& GetTargetDesc (ETarget Target) noexcept;
// Every row, in ETarget order.
[[nodiscard]] FRT_CORE_API std::span<const STargetDesc> GetTargets () noexcept;
// By Name, byte for byte (target names are ASCII and stable); nullopt when unknown.
[[nodiscard]] FRT_CORE_API std::optional<ETarget> FindTarget (FStringView Name) noexcept;
// The target this build loads: Win64-Headless with FRT_HEADLESS, else Win64-D3D12.
[[nodiscard]] FRT_CORE_API ETarget GetCurrentTarget () noexcept;
// Target as a step of Facet sees it (see the comment above).
[[nodiscard]] FRT_CORE_API STargetView MakeTargetView (ETarget Target, ETargetFacet Facet) noexcept;
}
