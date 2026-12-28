#pragma once

#include <set>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Containers/String.h"
#include "Containers/StringView.h"
#include "Enum.h"


#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
class CRegistryView;
struct CodeUse_D;
struct SAssetId;


// A group that has more entries starts folded.
inline constexpr uint32 kMaxOpenReferences = 20u;


// How one thing refers to another, in one word. Of several between the same two files the first here says it.
enum class ReferenceEdge_E : uint8
{
	Hard,   // it is loaded before the one that refers to it is ready
	Soft,
	Row,          // from a row of a table, or to one
	Build,        // read to import or build the other
	EditorOnly,   // never followed by a cook
	Code          // FRT_ASSET in the source code
};


/**
 * One entry of a column of the reference viewer: a file, with what is known of all its references to the asset in the middle
 * or of the asset's to it. If several things of the file refer to the asset, or the asset refers to several of it, they are
 * its Children. If it is one row or one sub-asset, the entry is that one.
 */
struct ReferenceRow_D
{
	// What a click selects; empty: nothing that can be, as a file of code or what is missing. A single row or sub-asset that is
	// missing has its file, which is there.
	SelectionEntry_D Entry;
	// As they are shown.
	FString Name;   // "M_Floor", "Weapons#Rifle", in a group "Rifle", "Game.cpp:41"
	FString Path;   // the mount path with the label or key, the place in a file of code, or what a missing one was named by
	FString Type;   // "Material"; empty: not known
	ReferenceEdge_E Edge = ReferenceEdge_E::Soft;
	// The first field that refers, by its path. The registry keeps no second one of the same thing to the same target.
	FString FieldPath;
	bool bMore = false;         // it is not the only place where the file refers to the asset, or the asset to the file
	bool bMissing = false;      // the reference leads nowhere
	bool bRedirected = false;   // it leads there through a former id, path, name or key
	// ---- a use in code ----
	FString CodeFile;   // absolute
	uint32 Line = 0u;
	uint32 Column = 0u;
	std::vector<ReferenceRow_D> Children;   // none, or at least two

	[[nodiscard]] bool operator== (const ReferenceRow_D&) const = default;
};


// Both columns, in the order in which people read names; uses in code come last, by file and place.
struct ReferenceView_D
{
	std::vector<ReferenceRow_D> UsedBy;
	std::vector<ReferenceRow_D> Uses;

	[[nodiscard]] bool operator== (const ReferenceView_D&) const = default;
};


/**
 * Who refers to Asset, and what it refers to, each one step far: a circle of references ends at the asset. A whole asset
 * stands for its file, sub-assets and rows included, and what these refer to among each other is left out; a sub-asset or a
 * row in the middle stands for itself. CodeUses: those that lead to Asset (CodeUses_T::FindUsesOf). An asset that View does
 * not have gives two empty columns, but for the uses in code.
 */
[[nodiscard]] FRT_CORE_API ReferenceView_D MakeReferenceView (
	const CRegistryView& View,
	const SAssetId& Asset,
	std::span<const CodeUse_D> CodeUses);


struct ReferenceFilter_D
{
	FString Text;   // plain, in any case, in the name, the path, the type, the field or the word of the edge; empty: any
	bool bAssets = true;
	bool bCode = true;
	bool bEditorOnly = false;   // also what nothing but editor-only references leads to

	[[nodiscard]] bool operator== (const ReferenceFilter_D&) const = default;
};


// A line of a column as it is drawn.
struct ReferenceLine_H
{
	const ReferenceRow_D* Row = nullptr;   // of the ReferenceView_D
	uint32 Depth = 0u;                     // 1: in a group
	bool bOpen = false;                    // of a group: its entries follow

	[[nodiscard]] bool operator== (const ReferenceLine_H&) const = default;
};


/**
 * The lines of a column. Toggled names, by their Path, the groups that the user opened or closed: any other is open unless it
 * has more than kMaxOpenReferences entries. With a text to search for, a group in which something matches is open, and has only
 * the matches; one that matches itself keeps all.
 */
[[nodiscard]] FRT_CORE_API std::vector<ReferenceLine_H> ListReferenceLines (
	std::span<const ReferenceRow_D> Rows,
	const ReferenceFilter_D& Filter,
	const std::set<FString>& Toggled);

// "hard", "editor only".
[[nodiscard]] FRT_CORE_API FStringLiteral GetReferenceEdgeText (ReferenceEdge_E Edge) noexcept;
}


FRT_DECLARE_ENUM_REFLECTION(
	frt::assets::ReferenceEdge_E,
	FRT_ENUM_ENTRY(frt::assets::ReferenceEdge_E, Hard),
	FRT_ENUM_ENTRY(frt::assets::ReferenceEdge_E, Soft),
	FRT_ENUM_ENTRY(frt::assets::ReferenceEdge_E, Row),
	FRT_ENUM_ENTRY(frt::assets::ReferenceEdge_E, Build),
	FRT_ENUM_ENTRY(frt::assets::ReferenceEdge_E, EditorOnly),
	FRT_ENUM_ENTRY(frt::assets::ReferenceEdge_E, Code));
#endif
