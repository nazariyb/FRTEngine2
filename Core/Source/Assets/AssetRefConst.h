#pragma once

#include <cstddef>

#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Containers/String.h"


/**
 * Naming an asset from C++ (AssetManager-Design §4.4, §8.12, §10.7; M6 decision 5): FRT_ASSET, the one way code names an
 * asset, in two forms, both an SAssetRefConst, a constexpr { SGuid Guid; FStringLiteral Path; } (32 bytes, module ABI
 * v9):
 *
 *   constexpr SAssetRefConst Sponza = FRT_ASSET("3f2a9c4e7b1d4e0f9a8b6c5d4e3f2a1b", "/Project/Models/Sponza/Sponza.gltf");
 *   constexpr SAssetRefConst DebugBox = FRT_ASSET("/Project/Debug/Box.gltf");
 *
 * - FRT_ASSET("<guid>", "<path>") is rename-safe: it resolves by GUID, to MakeAssetId64({ Guid, 0 }) with no lookup
 *   (GetIdOf), and the path is a hint dev builds check once (a stale hint logs one [assets] line; REF006 and
 *   REF010 are the source scanner's, Meta/CodeUses.h). The Content Browser's "Copy C++ reference (with GUID)" writes
 *   this form.
 * - FRT_ASSET("<path>") leaves the GUID zero and resolves by path: one lookup in the path index (the registry in dev,
 *   cooked PATHS in a package), FormerPaths included, never a file-system search. It breaks when the file is renamed
 *   outside the editor; quick debugging only.
 *
 * Both parse at compile time: the GUID is exactly 32 hex digits (either case; no dashes or braces, unlike SGuid::Parse),
 * and a path is a mount path - it starts with '/' (the two-argument form also takes an empty path). A malformed literal
 * does not compile. The constant compiles at namespace scope, as a function argument and in an initializer_list
 * (CLoadSet::Preload({ FRT_ASSET(...), ... })) in every configuration (Core-Test/Assets/Runtime/AssetRefConstTest.cpp),
 * and its value is usable in constant expressions (static_assert(FRT_ASSET(...).Guid.Bytes[0] == ...)).
 *
 * FRT_ASSET's literals must be string literals (or constexpr char arrays): a constant names static text, and a game
 * module's constant dangles once the module unloads, like any literal of it.
 */
namespace frt::assets
{
struct SAssetRefConst
{
	SGuid Guid;            // zero: the path-only form
	FStringLiteral Path;   // the mount path: a hint with a GUID, the key without one

	[[nodiscard]] constexpr bool HasGuid () const noexcept { return Guid.IsValid(); }
	[[nodiscard]] constexpr bool IsNull () const noexcept { return !Guid.IsValid() && Path.IsEmpty(); }
};


static_assert(sizeof(SAssetRefConst) == 32u);

/**
 * The 64-bit id of a GUID constant: MakeAssetId64({ Ref.Guid, 0 }), no lookup. Invalid for the path-only form, which
 * resolves through a catalog (CAssetManager::Resolve).
 */
[[nodiscard]] inline SAssetId64 GetIdOf (const SAssetRefConst& Ref) noexcept
{
	return Ref.HasGuid() ? MakeAssetId64(SAssetId { Ref.Guid, 0u }) : SAssetId64 {};
}


namespace detail
{
// Not constexpr: reaching one during constant evaluation is FRT_ASSET's compile error.
inline void AssetGuidIsNot32HexDigits () noexcept {}
inline void AssetPathIsNotAMountPath () noexcept {}

[[nodiscard]] consteval uint8 ParseAssetGuidNibble (char Digit) noexcept
{
	if (Digit >= '0' && Digit <= '9')
	{
		return static_cast<uint8>(Digit - '0');
	}
	if (Digit >= 'a' && Digit <= 'f')
	{
		return static_cast<uint8>(Digit - 'a' + 10);
	}
	if (Digit >= 'A' && Digit <= 'F')
	{
		return static_cast<uint8>(Digit - 'A' + 10);
	}
	AssetGuidIsNot32HexDigits();
	return 0u;
}

template <size_t N>
[[nodiscard]] consteval SGuid ParseAssetGuid (const char (&Text)[N]) noexcept
{
	if constexpr (N != SGuid::TextLength + 1u)
	{
		AssetGuidIsNot32HexDigits();
		return SGuid {};
	}
	else
	{
		SGuid guid;
		for (uint32 i = 0u; i < SGuid::Size; ++i)
		{
			guid.Bytes[i] = static_cast<uint8>(
				(ParseAssetGuidNibble(Text[2u * i]) << 4u) | ParseAssetGuidNibble(Text[2u * i + 1u]));
		}
		return guid;
	}
}

template <size_t N>
consteval void CheckAssetPath (const char (&Path)[N], bool bAllowEmpty) noexcept
{
	if (N <= 1u ? !bAllowEmpty : Path[0] != '/')
	{
		AssetPathIsNotAMountPath();
	}
}

// FRT_ASSET("<guid>", "<path>").
template <size_t G, size_t P>
[[nodiscard]] consteval SAssetRefConst MakeAssetRefConst (const char (&Guid)[G], const char (&Path)[P]) noexcept
{
	CheckAssetPath(Path, true);
	return SAssetRefConst { ParseAssetGuid(Guid), FStringLiteral(Path) };
}

// FRT_ASSET("<path>").
template <size_t P>
[[nodiscard]] consteval SAssetRefConst MakeAssetRefConst (const char (&Path)[P]) noexcept
{
	CheckAssetPath(Path, false);
	return SAssetRefConst { SGuid {}, FStringLiteral(Path) };
}
}
}


/**
 * Both forms (see the comment above): FRT_ASSET("<guid>", "<path>") or FRT_ASSET("<path>").
 *
 * The parse is consteval, forced through a constexpr local inside a lambda, so a malformed literal fails to compile in
 * every context while the macro's value is an ordinary constexpr call: MSVC 14.38 rejects a bare immediate invocation
 * inside a braced list that becomes an initializer_list (C7595, as for FStringLiteral, Containers/StringView.h), which is
 * where CLoadSet::Preload takes constants (decision 5's fallback, proven by AssetRefConstTest).
 */
#define FRT_ASSET(...)\
	([] () noexcept\
	{\
		constexpr ::frt::assets::SAssetRefConst FrtAssetRefConst = ::frt::assets::detail::MakeAssetRefConst(__VA_ARGS__);\
		return FrtAssetRefConst;\
	} ())
