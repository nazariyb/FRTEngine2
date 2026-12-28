#include "Assets/Browsing/BrowserList.h"

#include <algorithm>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Registry/RegistryView.h"
#include "Unicode/DisplayText.h"


#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
namespace
{
[[nodiscard]] bool NamesFolder (const SAssetQuery& Query) noexcept
{
	return !Query.Folders.empty()
		|| std::ranges::any_of(
			Query.AnyOfGroups,
			[] (const SQueryAnyOf& Group) { return std::ranges::any_of(Group.Alternatives, NamesFolder); });
}

// Takes the one `dir:` term out of Text, which Query and Terms were read from. False: it stays, and nothing was changed.
[[nodiscard]] bool TakeFolder (
	const CRegistryView& View,
	const SAssetQuery& Query,
	std::span<const QueryTermRange_D> Terms,
	FString& Text,
	FString& Folder,
	bool bTyping)
{
	if (Query.Folders.size() != 1u)
	{
		return false;
	}
	const SQueryFolder& asked = Query.Folders.front();
	const auto term = std::ranges::find(Terms, asked.Column - 1u, &QueryTermRange_D::Begin);
	if (term == Terms.end() || term->Parent != kNoQueryTerm)
	{
		return false;
	}
	const FStringView before = Text.View().Left(term->Begin).TrimEnd();
	const FStringView behind = Text.View().RightChop(term->End).TrimStart();
	// It may still get longer, or become the first of several folders.
	constexpr FStringView kOr = "or";
	if (bTyping && behind.Len() <= kOr.Len() && kOr.StartsWith<ESearchCase::IgnoreCase>(behind))
	{
		return false;
	}
	// `dir=` is the folder without those below it, which only an empty field asks for.
	if (!asked.bRecursive && !(before.IsEmpty() && behind.IsEmpty()))
	{
		return false;
	}
	SFolderData folder;
	const std::optional<uint32> row = View.FindFolder(asked.MountPath);
	if (!row || !View.GetFolder(*row, folder))
	{
		return false;
	}
	Text = CutQueryTerm(Text, Terms, static_cast<uint32>(term - Terms.begin()));
	Folder = FString(folder.MountPath);
	return true;
}
}


bool BrowserSearch_D::IsPlain () const noexcept
{
	return Text.View().TrimStartAndEnd().IsEmpty();
}

BrowserSearch_D MakeBrowserSearch (const CRegistryView& View, FStringView Folder, FStringView Text, bool bTyping)
{
	BrowserSearch_D search { FString(Folder), FString(Text) };
	std::vector<QueryTermRange_D> terms;
	const std::optional<SAssetQuery> query = SAssetQuery::Parse(Text, nullptr, terms);
	if (query && !TakeFolder(View, *query, terms, search.Text, search.Folder, bTyping))
	{
		search.bSeveralFolders = NamesFolder(*query);
	}
	return search;
}

SAssetQuery MakeBrowserScope (const BrowserSearch_D& Search)
{
	SAssetQuery scope;
	if (!Search.bSeveralFolders && !Search.Folder.IsEmpty())
	{
		scope.InFolder(Search.Folder, !Search.IsPlain());
	}
	return scope;
}

FString DescribeFolderBelow (const BrowserSearch_D& Search, FStringView MountPath)
{
	const FStringView folder = GetMountPathParent(MountPath.SplitFirst('#').Left);   // a label may have a "/"
	const bool bBelow =
		!Search.bSeveralFolders && !Search.Folder.IsEmpty() && IsMountPathAtOrBelow(folder, Search.Folder);
	if (!bBelow)
	{
		return unicode::ToDisplayText(folder);
	}
	return folder.Len() == Search.Folder.Len()
		? FString()
		: unicode::ToDisplayText(folder.RightChop(Search.Folder.Len() + 1u));
}


void BrowserItems_T::Set (uint32 InFolderCount, uint32 InRowCount, std::vector<Opened_D> InOpened)
{
	FolderCount = InFolderCount;
	RowCount = InRowCount;
	std::ranges::sort(InOpened, {}, &Opened_D::Row);
	Blocks.clear();
	uint32 before = 0u;
	for (const Opened_D& opened : InOpened)
	{
		if (opened.Row < RowCount && opened.PartCount > 0u)
		{
			Blocks.push_back({ opened.Row, opened.PartCount, before });
			before += opened.PartCount;
		}
	}
}

uint32 BrowserItems_T::GetCount () const noexcept
{
	return FolderCount + RowCount + (Blocks.empty() ? 0u : Blocks.back().Before + Blocks.back().PartCount);
}

BrowserItem_D BrowserItems_T::Get (uint32 Place) const noexcept
{
	if (Place < FolderCount)
	{
		return { BrowserItem_D::Kind_E::Folder, Place };
	}
	const uint32 place = Place - FolderCount;
	// The last opened row that stands at or before the place.
	const auto behind =
		std::ranges::upper_bound(Blocks, place, {}, [] (const Block_D& Block) { return Block.Row + Block.Before; });
	if (behind == Blocks.begin())
	{
		return { BrowserItem_D::Kind_E::Asset, place };
	}
	const Block_D& block = *(behind - 1);
	const uint32 offset = place - (block.Row + block.Before);
	return offset == 0u ? BrowserItem_D { BrowserItem_D::Kind_E::Asset, block.Row }
		: offset <= block.PartCount ? BrowserItem_D { BrowserItem_D::Kind_E::Part, block.Row, offset - 1u }
		: BrowserItem_D { BrowserItem_D::Kind_E::Asset, block.Row + offset - block.PartCount };
}

uint32 BrowserItems_T::GetPlace (const BrowserItem_D& Item) const noexcept
{
	if (Item.Kind == BrowserItem_D::Kind_E::Folder)
	{
		return Item.Index;
	}
	const auto at = std::ranges::lower_bound(Blocks, Item.Index, {}, &Block_D::Row);
	const uint32 before = at != Blocks.end() ? at->Before
		: Blocks.empty() ? 0u
		: Blocks.back().Before + Blocks.back().PartCount;
	return FolderCount + Item.Index + before + (Item.Kind == BrowserItem_D::Kind_E::Part ? Item.Part + 1u : 0u);
}

uint32 BrowserItems_T::GetRowsBefore (uint32 End) const noexcept
{
	return End <= FolderCount ? 0u : Get(std::min(End, GetCount()) - 1u).Index + 1u;
}
}
#endif
