#include "Assets/Browsing/ReferenceView.h"

#include <algorithm>
#include <map>
#include <optional>
#include <utility>

#include "Assets/AssetId.h"
#include "Assets/Browsing/AssetTile.h"
#include "Assets/Browsing/NameOrder.h"
#include "Assets/Meta/CodeUseScan.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Registry/RegistryView.h"
#include "Unicode/DisplayText.h"


#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
namespace
{
// A row's label is its key, which has no ':'; every other sub-asset's has one ("mesh:Body").
[[nodiscard]] bool IsRowRecord (const CRegistryView& View, SRecordId Record)
{
	SAssetData data;
	return Record.IsSubEntry() && View.GetRecord(Record, data) && !data.Name.View().Contains(':');
}

[[nodiscard]] ReferenceEdge_E ClassifyEdge (const CRegistryView& View, const SDependencyView& Edge)
{
	return HasAnyFlags(Edge.Flags, EDepFlags::Code) ? ReferenceEdge_E::Code
		: HasAnyFlags(Edge.Flags, EDepFlags::EditorOnly) ? ReferenceEdge_E::EditorOnly
		: HasAnyFlags(Edge.Flags, EDepFlags::Row) || IsRowRecord(View, Edge.From) ? ReferenceEdge_E::Row
		// A reference whose kind is not known is loaded like a hard one.
		: HasAnyFlags(Edge.Flags, EDepFlags::Hard | EDepFlags::Schemaless) ? ReferenceEdge_E::Hard
		: HasAnyFlags(Edge.Flags, EDepFlags::Build) ? ReferenceEdge_E::Build
		: ReferenceEdge_E::Soft;
}

// Adds what Other says of the same two things to Row. The field that comes first in the order of names is the one shown, so
// that the order of the registry's answers does not matter.
void Merge (ReferenceRow_D& Row, const ReferenceRow_D& Other)
{
	Row.bMore = true;
	Row.Edge = std::min(Row.Edge, Other.Edge);
	Row.bMissing = Row.bMissing && Other.bMissing;
	Row.bRedirected = Row.bRedirected || Other.bRedirected;
	if (Row.FieldPath.IsEmpty()
		|| (!Other.FieldPath.IsEmpty() && MakeDisplayKey(Other.FieldPath) < MakeDisplayKey(Row.FieldPath)))
	{
		Row.FieldPath = Other.FieldPath;
	}
}


// A column while it is made: by file, then by the thing of the file.
class ColumnBuilder_T
{
public:
	explicit ColumnBuilder_T (const CRegistryView& InView)
		: View(InView)
	{}

	// Record: the other end of Edge; invalid: the edge leads nowhere, or to a file that is no asset.
	void Add (SRecordId Record, const SDependencyView& Edge)
	{
		ReferenceRow_D row;
		row.Edge = ClassifyEdge(View, Edge);
		row.FieldPath = unicode::ToDisplayText(Edge.FieldPath);
		row.bRedirected = Edge.bRedirected;
		row.bMissing = !Edge.bCompanion && (!Edge.To.IsValid() || (Edge.TargetSub != 0u && !Edge.To.IsSubEntry()));
		FString file;
		SAssetData data;
		if (View.GetRecord(Record, data))
		{
			row.Entry.Asset = data.Id;
			row.Name = unicode::ToDisplayText(data.Name);
			row.Path = unicode::ToDisplayText(data.MountPath);
			row.Type = DescribeAssetType(View, Record);
			SAssetData owner;
			file = View.GetRecord(View.GetOwner(Record), owner) ? owner.MountPath : data.MountPath;
			// The row or the sub-asset is gone while its file is there: a reference by id knows no label of it.
			if (row.bMissing && Record == Edge.To)
			{
				row.Name = Edge.TargetPath.Contains('#')
					? unicode::ToDisplayText(Edge.TargetPath.SplitFirst('#').Right)
					: FString::Format("${:016x}", Edge.TargetSub);
				row.Path = FString::Format("{}#{}", row.Path, row.Name);
			}
		}
		else
		{
			file = !Edge.TargetPath.IsEmpty() ? FString(Edge.TargetPath) : Edge.TargetId.Guid.ToString();
			row.Path = unicode::ToDisplayText(file);
			row.Name = FString(GetMountPathLeaf(row.Path));
		}
		auto& things = Files[file];
		if (const auto [found, bNew] = things.try_emplace(row.Path, row); !bNew)
		{
			Merge(found->second, row);
		}
	}

	[[nodiscard]] std::vector<ReferenceRow_D> Finish ()
	{
		std::vector<ReferenceRow_D> rows;
		rows.reserve(Files.size());
		for (auto& [file, things] : Files)
		{
			rows.push_back(
				things.size() == 1u ? MakeSingle(std::move(things.begin()->second)) : MakeGroup(file, things));
		}
		SortByName(rows);
		return rows;
	}

private:
	static void SortByName (std::vector<ReferenceRow_D>& Rows)
	{
		std::vector<std::pair<FString, uint32>> order;
		order.reserve(Rows.size());
		for (uint32 i = 0u; i < Rows.size(); ++i)
		{
			order.emplace_back(MakeDisplayKey(Rows[i].Name), i);
		}
		std::ranges::sort(order, [&] (const auto& A, const auto& B)
		{
			return A.first != B.first ? A.first < B.first : Rows[A.second].Path < Rows[B.second].Path;
		});
		std::vector<ReferenceRow_D> sorted;
		sorted.reserve(Rows.size());
		for (const auto& [key, index] : order)
		{
			sorted.push_back(std::move(Rows[index]));
		}
		Rows = std::move(sorted);
	}

	[[nodiscard]] ReferenceRow_D MakeSingle (ReferenceRow_D Row) const
	{
		const std::optional<SRecordId> record = Row.Entry.Asset.IsValid() ? View.Find(Row.Entry.Asset) : std::nullopt;
		SAssetData owner;
		if (record.has_value() && (record->IsSubEntry() || Row.bMissing)
			&& View.GetRecord(View.GetOwner(*record), owner))
		{
			Row.Name = FString::Format("{}#{}", unicode::ToDisplayText(owner.Name), Row.Name);
		}
		return Row;
	}

	[[nodiscard]] ReferenceRow_D MakeGroup (const FString& File, std::map<FString, ReferenceRow_D>& Things) const
	{
		ReferenceRow_D group;
		uint32 rowCount = 0u;
		for (auto& [path, thing] : Things)
		{
			rowCount += thing.Edge == ReferenceEdge_E::Row ? 1u : 0u;
			if (group.Children.empty())
			{
				group = thing;
				group.Children.clear();
			}
			else
			{
				Merge(group, thing);
			}
			group.Children.push_back(std::move(thing));
		}
		group.Path = unicode::ToDisplayText(File);
		if (const std::optional<SRecordId> record = View.Find(group.Entry.Asset); record.has_value())
		{
			SAssetData data;
			const SRecordId owner = View.GetOwner(*record);
			(void)View.GetRecord(owner, data);
			group.Entry.Asset = data.Id;
			group.Name = unicode::ToDisplayText(data.Name);
			group.Type = DescribeAssetType(View, owner);
		}
		for (ReferenceRow_D& child : group.Children)
		{
			// The file is there, and has the head of the group; what it does not have any more cannot be selected.
			child.Entry = child.bMissing ? SelectionEntry_D {} : child.Entry;
		}
		SortByName(group.Children);
		// What stands in the place of the field: the entries have theirs.
		group.FieldPath =
			FString::Format("{} {}", group.Children.size(), rowCount == group.Children.size() ? "rows" : "entries");
		group.bMore = false;
		return group;
	}

	const CRegistryView& View;
	std::map<FString, std::map<FString, ReferenceRow_D>> Files;
};


void AddCodeUses (std::vector<ReferenceRow_D>& Rows, std::span<const CodeUse_D> Uses)
{
	std::map<FString, std::vector<ReferenceRow_D>> files;
	for (const CodeUse_D& use : Uses)
	{
		ReferenceRow_D row;
		const FString file = unicode::ToDisplayText(use.File);
		row.Name = FString::Format("{}:{}", GetMountPathLeaf(file), use.Line);
		row.Path = FString::Format("{}:{}:{}", file, use.Line, use.Column);
		row.Edge = ReferenceEdge_E::Code;
		row.CodeFile = use.File;
		row.Line = use.Line;
		row.Column = use.Column;
		files[use.File].push_back(std::move(row));
	}
	for (auto& [file, uses] : files)
	{
		if (uses.size() == 1u)
		{
			Rows.push_back(std::move(uses.front()));
			continue;
		}
		std::ranges::sort(uses, [] (const ReferenceRow_D& A, const ReferenceRow_D& B)
		{
			return A.Line != B.Line ? A.Line < B.Line : A.Column < B.Column;
		});
		ReferenceRow_D group;
		group.Path = unicode::ToDisplayText(file);
		group.Name = FString(GetMountPathLeaf(group.Path));
		group.FieldPath = FString::Format("{} uses", uses.size());
		group.Edge = ReferenceEdge_E::Code;
		group.CodeFile = file;
		group.Line = uses.front().Line;
		group.Column = uses.front().Column;
		group.Children = std::move(uses);
		Rows.push_back(std::move(group));
	}
}

[[nodiscard]] bool IsKindShown (const ReferenceRow_D& Row, const ReferenceFilter_D& Filter)
{
	return Row.Edge == ReferenceEdge_E::Code
		? Filter.bCode
		: Filter.bAssets && (Filter.bEditorOnly || Row.Edge != ReferenceEdge_E::EditorOnly);
}

[[nodiscard]] bool HasText (const ReferenceRow_D& Row, FStringView Text)
{
	const auto holds = [Text] (FStringView Value) { return Value.Contains<ESearchCase::IgnoreCase>(Text); };
	return Text.IsEmpty() || holds(Row.Name) || holds(Row.Path) || holds(Row.Type) || holds(Row.FieldPath)
		|| holds(GetReferenceEdgeText(Row.Edge));
}
}


ReferenceView_D MakeReferenceView (
	const CRegistryView& View,
	const SAssetId& Asset,
	std::span<const CodeUse_D> CodeUses)
{
	ReferenceView_D view;
	const std::optional<SRecordId> middle = View.Find(Asset);
	if (middle.has_value())
	{
		// What a file's own parts refer to among each other matters only to one of them.
		const auto isOwn = [&View, middle] (SRecordId Other)
		{
			return Other == *middle || (!middle->IsSubEntry() && Other.IsValid() && View.GetOwner(Other) == *middle);
		};
		ColumnBuilder_T usedBy(View);
		View.ForEachReferencer(*middle, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
		{
			if (!isOwn(Edge.From))
			{
				usedBy.Add(Edge.From, Edge);
			}
		});
		view.UsedBy = usedBy.Finish();
		ColumnBuilder_T uses(View);
		View.ForEachDependency(*middle, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
		{
			if (!isOwn(Edge.To))
			{
				uses.Add(Edge.To, Edge);
			}
		});
		view.Uses = uses.Finish();
	}
	AddCodeUses(view.UsedBy, CodeUses);
	return view;
}

std::vector<ReferenceLine_H> ListReferenceLines (
	std::span<const ReferenceRow_D> Rows,
	const ReferenceFilter_D& Filter,
	const std::set<FString>& Toggled)
{
	std::vector<ReferenceLine_H> lines;
	for (const ReferenceRow_D& row : Rows)
	{
		const bool bOwnMatch = HasText(row, Filter.Text);
		if (row.Children.empty())
		{
			if (bOwnMatch && IsKindShown(row, Filter))
			{
				lines.push_back({ &row, 0u, false });
			}
			continue;
		}
		std::vector<ReferenceLine_H> children;
		for (const ReferenceRow_D& child : row.Children)
		{
			if (IsKindShown(child, Filter) && (bOwnMatch || HasText(child, Filter.Text)))
			{
				children.push_back({ &child, 1u, false });
			}
		}
		if (children.empty())
		{
			continue;
		}
		const bool bOpenAtFirst = row.Children.size() <= kMaxOpenReferences;
		const bool bOpen = !bOwnMatch || bOpenAtFirst != Toggled.contains(row.Path);
		lines.push_back({ &row, 0u, bOpen });
		if (bOpen)
		{
			lines.insert(lines.end(), children.begin(), children.end());
		}
	}
	return lines;
}

FStringLiteral GetReferenceEdgeText (ReferenceEdge_E Edge) noexcept
{
	switch (Edge)
	{
		case ReferenceEdge_E::Hard: return "hard";
		case ReferenceEdge_E::Soft: return "soft";
		case ReferenceEdge_E::Row: return "row";
		case ReferenceEdge_E::Build: return "build";
		case ReferenceEdge_E::EditorOnly: return "editor only";
		case ReferenceEdge_E::Code: return "code";
	}
	return "";
}
}
#endif
