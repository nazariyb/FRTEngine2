#pragma once

#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Registry/AssetQuery.h"
#include "Containers/String.h"
#include "Containers/StringView.h"


/**
 * What the Content Browser lists: what it asks of the registry where it is, and in which order folders, assets and what is in
 * an asset stand after each other. Without a window. Dev builds only.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
class CRegistryView;


/**
 * Where the browser is and what is searched there. The folder is said beside the search field, in the breadcrumb, and not in
 * it: with nothing in the field the folder alone is listed, its folders first; with anything there, what matches in it and
 * everywhere below.
 */
struct BrowserSearch_D
{
	FString Folder;   // a mount path; empty: above all mounts
	FString Text;     // what stands in the field (AssetQuery.h)
	// Text has folders of its own: inside "or", in brackets, or several. Folder does not count then, and nothing can be made
	// "here".
	bool bSeveralFolders = false;

	// Nothing is searched: the folder's own folders are listed too.
	[[nodiscard]] FRT_CORE_API bool IsPlain () const noexcept;
	[[nodiscard]] bool operator== (const BrowserSearch_D&) const = default;
};


/**
 * The search that Text means in Folder. A `dir:` term of Text that stands by itself is where the browser goes: it leaves the
 * field and becomes the folder. bTyping: only once something stands behind it that is not the beginning of an "or", or
 * "/Project" would be taken out of "/Project/Models" and out of "/Project or dir:/Engine" while that is being typed. A folder
 * that is not in View stays where it is, for the query to say so.
 */
[[nodiscard]] FRT_CORE_API BrowserSearch_D MakeBrowserSearch (
	const CRegistryView& View,
	FStringView Folder,
	FStringView Text,
	bool bTyping = false);
// What every asset that is listed has to match beside the text (CDataView::SetScope). Above all mounts nothing but a search
// lists assets.
[[nodiscard]] FRT_CORE_API SAssetQuery MakeBrowserScope (const BrowserSearch_D& Search);
// The folder of the asset at MountPath, as a found tile has room for it: "Sponza/Old" where the search is in the folder above
// Sponza, nothing for what lies in the folder itself, and all of it where the folder says nothing about the asset.
[[nodiscard]] FRT_CORE_API FString DescribeFolderBelow (const BrowserSearch_D& Search, FStringView MountPath);


// One place of the list.
struct BrowserItem_D
{
	enum class Kind_E : uint8
	{
		Folder,
		Asset,
		Part   // a sub-asset or a row, below its asset
	};

	Kind_E Kind = Kind_E::Asset;
	uint32 Index = 0u;   // of the folder, or of the asset among the rows of the view
	uint32 Part = 0u;    // of the asset's parts

	[[nodiscard]] bool operator== (const BrowserItem_D&) const = default;
};


/**
 * The places of the list: the folders, then the assets, and behind each asset that is opened its parts. The rows of the view
 * are not touched, so it may have any number of them.
 */
class FRT_CORE_API BrowserItems_T
{
public:
	struct Opened_D
	{
		uint32 Row = 0u;
		uint32 PartCount = 0u;

		[[nodiscard]] bool operator== (const Opened_D&) const = default;
	};


	// Opened: in any order, each row once.
	void Set (uint32 InFolderCount, uint32 InRowCount, std::vector<Opened_D> InOpened = {});
	[[nodiscard]] uint32 GetCount () const noexcept;
	[[nodiscard]] uint32 GetFolderCount () const noexcept { return FolderCount; }
	[[nodiscard]] BrowserItem_D Get (uint32 Place) const noexcept;
	[[nodiscard]] uint32 GetPlace (const BrowserItem_D& Item) const noexcept;
	// How many rows of the view have to be there for the places before End.
	[[nodiscard]] uint32 GetRowsBefore (uint32 End) const noexcept;

private:
	struct Block_D
	{
		uint32 Row = 0u;
		uint32 PartCount = 0u;
		uint32 Before = 0u;   // the parts of all the opened rows before this one
	};


	std::vector<Block_D> Blocks;   // by row
	uint32 FolderCount = 0u;
	uint32 RowCount = 0u;
};
}
#endif
