#include "Assets/Meta/ReferenceRewriter.h"

#include <algorithm>
#include <map>
#include <numeric>
#include <optional>

#include "Reflect/DataTree.h"
#include "Reflect/DataTreeArchive.h"
#include "Reflect/DataTreeEdit.h"


namespace frt::assets
{
namespace
{
using reflect::CDataTreeEdit;
using reflect::EDataNodeKind;
using reflect::EScalarStyle;

constexpr FStringLiteral kAssetKey = "$asset";
constexpr FStringLiteral kNoteKey = "$note";
constexpr FStringLiteral kPathKey = "path";
// What says which part of the asset is meant, in the canonical form's order (WriteAssetRefNode).
constexpr FStringLiteral kPartKeys[] = { "sub", "row", "id" };


class ReferenceRewriter_T
{
public:
	ReferenceRewriter_T (
		CDataTreeEdit& InTree,
		std::span<const ReferenceChange_D> Changes,
		std::vector<FString>& InLeft)
		: Tree(InTree)
		, Left(InLeft)
	{
		for (const ReferenceChange_D& change : Changes)
		{
			if (!change.From.IsValid())
			{
				continue;   // a null reference is no reference to anything
			}
			AssetChanges_D& changes = ByAsset[change.From.Guid];
			if (!change.bWholeAsset)
			{
				changes.OfReferences.push_back(&change);
			}
			else if (changes.OfAsset == nullptr)
			{
				changes.OfAsset = &change;
			}
		}
	}

	bool Run ()
	{
		if (!Tree.IsEmpty() && !ByAsset.empty())
		{
			Visit(Tree.GetRoot());
		}
		return bChanged;
	}

private:
	struct AssetChanges_D
	{
		std::vector<const ReferenceChange_D*> OfReferences;
		const ReferenceChange_D* OfAsset = nullptr;
	};


	void Visit (uint32 Node)
	{
		const EDataNodeKind kind = Tree.GetKind(Node);
		if (kind != EDataNodeKind::Map && kind != EDataNodeKind::Sequence)
		{
			return;
		}
		if (kind == EDataNodeKind::Map)
		{
			VisitReference(Node);
		}
		for (uint32 i = 0u, count = Tree.GetCount(Node); i < count; ++i)
		{
			if (kind == EDataNodeKind::Map)
			{
				const FStringView key = Tree.GetKey(Node, i);
				if (key == kNoteKey.View())
				{
					continue;
				}
				Path.emplace_back(key);
			}
			else
			{
				Path.push_back(FString::Format("{}", i));
			}
			Visit(Tree.GetValue(Node, i));
			Path.pop_back();
		}
	}

	// Node: a map, a reference or not.
	void VisitReference (uint32 Node)
	{
		const uint32 asset = Tree.FindChild(Node, kAssetKey);
		if (asset == CDataTreeEdit::InvalidNode || Tree.GetKind(asset) != EDataNodeKind::Scalar)
		{
			return;
		}
		const std::optional<SGuid> guid = SGuid::Parse(Tree.GetText(asset));
		const auto found = guid.has_value() ? ByAsset.find(*guid) : ByAsset.end();
		if (found == ByAsset.end())
		{
			return;
		}
		const AssetChanges_D& changes = found->second;
		if (!changes.OfReferences.empty())
		{
			const std::optional<SArchiveRef> written = ReadReference(Node);
			if (!written.has_value() && changes.OfAsset == nullptr)
			{
				Leave();
				return;
			}
			const auto change = std::find_if(
				changes.OfReferences.begin(), changes.OfReferences.end(), [&written] (const ReferenceChange_D* Change)
			{
				return written.has_value() && Change->From == written->Id;
			});
			if (change != changes.OfReferences.end())
			{
				Apply(Node, asset, *guid, **change, &*written);
				return;
			}
		}
		if (changes.OfAsset != nullptr)
		{
			Apply(Node, asset, *guid, *changes.OfAsset, nullptr);
		}
	}

	// The reference at Node; nullopt when it is not well formed.
	[[nodiscard]] std::optional<SArchiveRef> ReadReference (uint32 Node) const
	{
		reflect::CDataTree tree;
		SArchiveRef ref;
		if (!Tree.FinishSubtree(Node, tree) || !reflect::ReadAssetRefNode(tree.GetRoot(), ref))
		{
			return std::nullopt;
		}
		return ref;
	}

	// Written: the reference at Node, which means Change's From; null for a change of the whole asset.
	void Apply (
		uint32 Node,
		uint32 Asset,
		const SGuid& Guid,
		const ReferenceChange_D& Change,
		const SArchiveRef* Written)
	{
		reflect::CDataTreeBuilder builder;
		reflect::CDataTree target;
		if (Change.To.IsNull() || !reflect::WriteAssetRefNode(builder, Change.To) || !builder.Finish(target))
		{
			Leave();
			return;
		}
		if (Change.To.Id.Guid != Guid)
		{
			SetText(Asset, target.GetRoot().FindChild(kAssetKey));
		}
		if (Written != nullptr
			&& (Written->Id.SubId != Change.To.Id.SubId || Written->Sub != Change.To.Sub
				|| Written->Row != Change.To.Row))
		{
			uint32 behind = *Tree.FindKeyIndex(Node, kAssetKey);
			for (const FStringLiteral& key : kPartKeys)
			{
				SetPart(Node, key, target.GetRoot().FindChild(key), behind);
			}
		}
		const reflect::HDataNode hint = target.GetRoot().FindChild(kPathKey);
		if (const uint32 old = Tree.FindChild(Node, kPathKey); hint && old != CDataTreeEdit::InvalidNode)
		{
			if (Tree.GetKind(old) == EDataNodeKind::Scalar)
			{
				SetText(old, hint);
			}
			else if (Tree.GetKind(old) != EDataNodeKind::Null)   // null says that there is none
			{
				Leave();
			}
		}
	}

	// Key of the reference at Node becomes Value, or goes when that is invalid. Behind: the index of the entry that a new
	// one comes behind; then that of Key, if it has one.
	void SetPart (uint32 Node, FStringView Key, reflect::HDataNode Value, uint32& Behind)
	{
		const std::optional<uint32> index = Tree.FindKeyIndex(Node, Key);
		if (!Value)
		{
			if (index.has_value())
			{
				(void)Tree.RemoveAt(Node, *index);
				Behind -= *index < Behind ? 1u : 0u;
				bChanged = true;
			}
			return;
		}
		if (index.has_value())
		{
			const uint32 old = Tree.GetValue(Node, *index);
			if (Tree.GetKind(old) == EDataNodeKind::Scalar)
			{
				SetText(old, Value);
			}
			else
			{
				(void)Tree.SetSubtreeAt(Node, *index, Value);
				bChanged = true;
			}
			Behind = *index;
			return;
		}
		(void)Tree.SetSubtree(Node, Key, Value);
		bChanged = true;
		std::vector<uint32> order(Tree.GetCount(Node));
		std::iota(order.begin(), order.end(), 0u);
		++Behind;
		std::rotate(order.begin() + Behind, order.end() - 1, order.end());
		(void)Tree.SetEntryOrder(Node, order);
	}

	void SetText (uint32 Node, reflect::HDataNode Value)
	{
		if (Tree.GetText(Node) != Value.GetText())
		{
			(void)Tree.SetScalarText(Node, Value.GetText(), Value.GetScalarStyle());
			bChanged = true;
		}
	}

	void Leave ()
	{
		FString path;
		for (const FString& part : Path)
		{
			if (!path.IsEmpty())
			{
				path += '.';
			}
			path += part;
		}
		Left.push_back(std::move(path));
	}

	CDataTreeEdit& Tree;
	std::vector<FString>& Left;
	std::map<SGuid, AssetChanges_D> ByAsset;
	std::vector<FString> Path;   // to the node that is visited
	bool bChanged = false;
};
}


bool RewriteReferences (CDataTreeEdit& Tree, std::span<const ReferenceChange_D> Changes, std::vector<FString>& OutLeft)
{
	return ReferenceRewriter_T(Tree, Changes, OutLeft).Run();
}
}
