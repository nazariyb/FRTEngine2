#include "Assets/Registry/RegistryView.h"

#include <algorithm>
#include <cstring>
#include <unordered_map>

#include "Assets/AssetTypes.h"
#include "Assets/Registry/RegistryBinary.h"
#include "Containers/StringMap.h"
#include "Reflect/TypeRegistry.h"


/**
 * Images (RegistryTables.h): a view's tables as plain vectors for snapshots, and the delta that turns an
 * image back into store contents. The image keeps what the source declared (target paths as written, base
 * file classes, producer flags), never what the store derives (resolution, Companion, HasProblems), so a
 * loaded image re-derives it all against whatever else is loaded.
 */
namespace frt::assets
{
namespace
{
/**
 * An image table of texts filled in first-use order, deduplicated by text, from texts the store addresses by id:
 * a dense table per id space answers every use after the first without hashing, and only the first use of an id
 * hashes its text (two ids of one space may spell the same text - PATHS is not interned - and two spaces share
 * the table). The image is the one a text-keyed map would build, so snapshots keep their bytes.
 */
class CImageTexts
{
public:
	explicit CImageTexts (std::vector<FString>& InTable)
		: Table(InTable)
	{}

	// Space: a dense table over one id space, grown on demand; Id: the text's id there.
	uint32 Add (std::vector<uint32>& Space, uint32 Id, FStringView Text)
	{
		if (Id >= Space.size())
		{
			Space.resize((std::max)(static_cast<size_t>(Id) + 1u, Space.size() * 2u), ~0u);
		}
		uint32& slot = Space[Id];
		if (slot == ~0u)
		{
			slot = AddText(Text);
		}
		return slot;
	}

	// Like Add, for an id space whose ids never share a text (NAMES is interned): no text hashing at all. The table
	// must take texts from this space only.
	uint32 AddDistinct (std::vector<uint32>& Space, uint32 Id, FStringView Text)
	{
		if (Id >= Space.size())
		{
			Space.resize((std::max)(static_cast<size_t>(Id) + 1u, Space.size() * 2u), ~0u);
		}
		uint32& slot = Space[Id];
		if (slot == ~0u)
		{
			slot = static_cast<uint32>(Table.size());
			Table.push_back(FString(Text));
		}
		return slot;
	}

	// A text with no id (a type or importer name).
	uint32 AddText (FStringView Text)
	{
		const uint64 hash = HashExact(Text);
		uint32 found = ~0u;
		Index.ForEach(hash, [&] (uint32 Entry)
		{
			if (Table[Entry].View() == Text)
			{
				found = Entry;
				return false;
			}
			return true;
		});
		if (found == ~0u)
		{
			found = static_cast<uint32>(Table.size());
			Table.push_back(FString(Text));
			Index.Insert(hash, found, 0u);
		}
		return found;
	}

private:
	std::vector<FString>& Table;
	CPagedHashIndex Index;
};
}


/**
 * The image of the given mounts, read straight from the tables (row by row, column by column) rather than through
 * the record accessors, with every text added to the image's tables through CImageTexts. The order of first uses -
 * folders in pre-order, files, rule files, then each record's row type, primary name, labels, tags, sub-entries, edges,
 * companions, former paths and names and bundle members, then problems - fixes the image's indices, as before.
 */
SRegistryImage CRegistryView::ExportImage (std::span<const MountId> Mounts) const
{
	const SRegistryTables& tables = Tables;
	SRegistryImage image;
	CImageTexts names(image.Names);
	CImageTexts strings(image.Strings);
	CImageTexts typeNames(image.TypeNames);
	CImageTexts importerNames(image.ImporterNames);
	std::vector<uint32> nameIds;       // NAMES id -> image name
	std::vector<uint32> pathIds;       // PATHS id -> image string
	std::vector<uint32> textIds;       // STRINGS id -> image string
	std::vector<uint32> typeIds;       // TypeId -> image type name
	std::vector<uint32> importerIds;   // importer index -> image importer name
	const auto nameOf = [&] (uint32 NameId) { return names.AddDistinct(nameIds, NameId, tables.Names.Get(NameId)); };
	const auto pathOf = [&] (uint32 PathId) { return strings.Add(pathIds, PathId, tables.Paths.Get(PathId)); };
	const auto typeOf = [&] (reflect::TypeId Type)
	{
		return static_cast<uint16>(typeNames.Add(typeIds, Type, GetTypeName(Type)));
	};
	std::vector<uint32> assetTypeIds;   // EAssetTypeIndex -> image type name
	const auto assetTypeOf = [&] (EAssetTypeIndex Type)
	{
		return static_cast<uint16>(
			typeNames.Add(assetTypeIds, static_cast<uint32>(Type), CAssetTypeRegistry::Get().Get(Type).Name));
	};
	// A pending entry's type (SPendingTypeTags): its name, and its schema beside it - the keys as the snapshot it came
	// from had them, verbatim (so a process with the type reads the table it would have written), else as its tags
	// show them (a journal's: no key list).
	const auto pendingTypeOf = [&] (const SPendingTypeTags::SEntry& Entry) -> uint16
	{
		const SPendingType& pending = tables.Pending->Types[Entry.Type];
		const uint32 index = typeNames.AddText(pending.Name);
		if (image.TypeSchemas.size() <= index)
		{
			image.TypeSchemas.resize(index + 1u);
		}
		SImageTypeSchema& schema = image.TypeSchemas[index];
		if (!schema.bPending)
		{
			schema.TagSchemaHash = pending.TagSchemaHash;
			schema.bPending = true;
			schema.Stamps =
				Entry.Type < tables.Pending->Stamps.size() ? tables.Pending->Stamps[Entry.Type] : STypeStamps {};
			if (pending.Keys != nullptr)
			{
				schema.Keys = *pending.Keys;
			}
		}
		if (pending.Keys != nullptr)
		{
			return static_cast<uint16>(index);
		}
		for (const STagDecl& tag : Entry.Tags)
		{
			const auto known = std::find_if(
				schema.Keys.begin(), schema.Keys.end(), [&] (const SImageTagKey& Key) { return Key.Name == tag.Key; });
			if (known == schema.Keys.end())
			{
				schema.Keys.push_back(SImageTagKey { tag.Key, tag.Value.Type, ETagFlags::None });
			}
		}
		return static_cast<uint16>(index);
	};
	// A pending entry's tags, as exportTags writes a type row's.
	const auto exportPendingTags = [&] (const SPendingTypeTags::SEntry& Entry) -> SPoolRange
	{
		SPoolRange range { static_cast<uint32>(image.Tags.size()), 0u };
		for (const STagDecl& decl : Entry.Tags)
		{
			SImageTag tag;
			tag.Key = names.AddText(decl.Key);
			tag.Type = decl.Value.Type;
			tag.Bits = decl.Value.Bits;
			if (decl.Value.Type == ETagType::Name)
			{
				tag.Text = names.AddText(decl.Value.Text);
				tag.Bits = 0u;
			}
			else if (decl.Value.Type == ETagType::String)
			{
				tag.Text = strings.AddText(decl.Value.Text);
				tag.Bits = 0u;
			}
			image.Tags.push_back(tag);
		}
		range.Count = static_cast<uint32>(image.Tags.size()) - range.Begin;
		return range;
	};
	// TagsPending is never persisted (ToPersistedRecordFlags, the journal's rule too), and HasProblems is derived at load.
	const auto persistedFlags = [] (ERecordFlags Flags)
	{
		return ToPersistedRecordFlags(Flags & ~ERecordFlags::HasProblems);
	};

	std::vector<int32> mountIndex(tables.Mounts->size(), -1);
	for (const SMountRow& mount : *tables.Mounts)
	{
		const bool bWanted = Mounts.empty() || std::find(Mounts.begin(), Mounts.end(), mount.Id) != Mounts.end();
		if (mount.Name.IsEmpty() || !bWanted)
		{
			continue;
		}
		mountIndex[mount.Id] = static_cast<int32>(image.Mounts.size());
		image.Mounts.push_back(SImageMount { mount.Name, mount.Id, mount.bCaseSensitive });
	}
	const auto isExported = [&] (MountId Mount) { return Mount < mountIndex.size() && mountIndex[Mount] >= 0; };

	// Folders in pre-order (parents first), mount by mount.
	const uint32 folderRows = tables.Folders.Mount.Size();
	std::vector<uint32> folders;
	for (uint32 row = 0u; row < folderRows; ++row)
	{
		if (tables.Folders.Mount[row] != InvalidMountId && isExported(tables.Folders.Mount[row]))
		{
			folders.push_back(row);
		}
	}
	std::sort(folders.begin(), folders.end(), [&] (uint32 A, uint32 B)
	{
		const MountId mountA = tables.Folders.Mount[A];
		const MountId mountB = tables.Folders.Mount[B];
		return mountA != mountB ? mountA < mountB : tables.Folders.PreorderBegin[A] < tables.Folders.PreorderBegin[B];
	});
	std::vector<uint32> folderIndex(folderRows, ~0u);
	image.Folders.reserve(folders.size());
	for (const uint32 row : folders)
	{
		SImageFolder folder;
		folder.Mount = static_cast<uint16>(mountIndex[tables.Folders.Mount[row]]);
		const uint32 parent = tables.Folders.Parent[row];
		folder.Parent = parent != InvalidRow ? folderIndex[parent] : ~0u;
		folder.Name = nameOf(tables.Folders.Name[row]);
		folderIndex[row] = static_cast<uint32>(image.Folders.size());
		image.Folders.push_back(folder);
	}

	// Files in their path order (PathRank), so a loading store finds them ranked already.
	const SFilesTable& files = tables.Files;
	const uint32 fileRows = files.Folder.Size();
	std::vector<uint32> fileIndex(fileRows, ~0u);
	std::vector<std::pair<uint32, uint32>> rankedFiles;   // (PathRank, row)
	rankedFiles.reserve(tables.LiveFiles);
	for (uint32 row = 0u; row < fileRows; ++row)
	{
		if (files.Folder[row] != InvalidRow && isExported(files.Mount[row]))
		{
			rankedFiles.emplace_back(files.PathRank[row], row);
		}
	}
	{
		std::vector<std::pair<uint32, uint32>> scratch;
		RadixSortByKey(
			rankedFiles, scratch,
			[] (const std::pair<uint32, uint32>& File) { return static_cast<uint64>(File.first); });
	}
	// A meta whose path is its exported source's + ".meta" names the source (SImageFile::MetaSource), which path order
	// puts before it (a path sorts before the paths it is a prefix of, folded too). The store links a meta to the row
	// whose bytes it shares; any other meta of that form (stored before its source, or sharing the bytes of a removed
	// row whose path a new row took) is found by its path, once.
	const auto findMetaSource = [&] (uint32 Row) -> uint32
	{
		uint32 source = GetSharedMetaSource(tables, Row);
		if ((source == InvalidRow || files.Folder[source] == InvalidRow) && files.BaseClass[Row] == EFileClass::Meta)
		{
			const FStringView path = tables.Paths.Get(files.Path[Row]);
			if (path.EndsWith(FStringView(SharedMetaTail)) && path.Len() > SharedMetaTail.Len())
			{
				source = FindFileRowExact(tables, path.LeftChop(SharedMetaTail.Len()));
			}
		}
		return source != InvalidRow && files.Folder[source] != InvalidRow && files.BaseClass[source] != EFileClass::Meta
				&& fileIndex[source] != ~0u
			? fileIndex[source]
			: ~0u;
	};
	image.Files.reserve(rankedFiles.size());
	for (const auto& [rank, row] : rankedFiles)
	{
		SImageFile file;
		file.Folder = folderIndex[files.Folder[row]];
		file.MetaSource = findMetaSource(row);
		if (file.MetaSource == ~0u)
		{
			const uint32 leaf = files.LeafName[row];
			if ((leaf & SharedMetaLeafBit) == 0u)
			{
				file.LeafName = nameOf(leaf);
			}
			else
			{
				// Its source is gone: the name it never interned (NAMES may hold the text too; the image's names may repeat).
				file.LeafName = static_cast<uint32>(image.Names.size());
				image.Names.push_back(FString(GetFileLeafName(tables, row)));
			}
		}
		file.Size = files.Size[row];
		file.MTime = files.MTime[row];
		file.Identity = files.Identity[row];
		file.ContentHash = files.ContentHash[row];
		file.MetaHash = files.MetaHash[row];
		file.Class = files.BaseClass[row];
		file.MetaState = files.MetaState[row];
		fileIndex[row] = static_cast<uint32>(image.Files.size());
		image.Files.push_back(file);
	}

	const uint32 ruleFileRows = tables.RuleFiles.Mount.Size();
	for (uint32 row = 0u; row < ruleFileRows; ++row)
	{
		const MountId mount = tables.RuleFiles.Mount[row];
		if (mount == InvalidMountId || !isExported(mount))
		{
			continue;
		}
		const uint32 folder = tables.RuleFiles.Folder[row];
		image.RuleFiles.push_back(SImageRuleFile {
			static_cast<uint16>(mountIndex[mount]), folder != InvalidRow ? folderIndex[folder] : ~0u,
			tables.RuleFiles.RulesHash[row]
		});
	}

	// A type row's present values, key by key in the type's key order (a MultiValue key's list in order).
	const auto exportTags = [&] (reflect::TypeId Type, uint32 TypeRow) -> SPoolRange
	{
		SPoolRange range { static_cast<uint32>(image.Tags.size()), 0u };
		const CTypeTable* found = FindTypeTable(tables, Type);
		if (found == nullptr || TypeRow == InvalidRow)
		{
			return range;
		}
		const CTypeTable& table = *found;
		for (uint32 key = 0u; key < table.Keys.size(); ++key)
		{
			const STagColumn& column = table.Columns[key];
			if (!column.PresentBits.Test(TypeRow))
			{
				continue;
			}
			const STagKeyDesc& desc = table.Keys[key];
			const uint32 keyName = nameOf(desc.NameId);
			const auto add = [&] (uint64 Bits)
			{
				SImageTag tag;
				tag.Key = keyName;
				tag.Type = desc.Type;
				tag.Bits = Bits;
				if (desc.Type == ETagType::Name)
				{
					tag.Text = nameOf(static_cast<uint32>(Bits));
					tag.Bits = 0u;
				}
				else if (desc.Type == ETagType::String)
				{
					tag.Text =
						strings.Add(textIds, static_cast<uint32>(Bits), tables.Strings.Get(static_cast<uint32>(Bits)));
					tag.Bits = 0u;
				}
				image.Tags.push_back(tag);
			};
			if (HasAnyFlags(desc.Flags, ETagFlags::MultiValue))
			{
				const SPoolRange values = column.MultiRanges[TypeRow];
				for (uint32 i = 0u; i < values.Count; ++i)
				{
					add(column.Multi[values.Begin + i]);
				}
			}
			else
			{
				add(column.Values[TypeRow]);
			}
		}
		range.Count = static_cast<uint32>(image.Tags.size()) - range.Begin;
		return range;
	};

	const SAssetsTable& assets = tables.Assets;
	const SSubEntryTable& subs = tables.SubEntries;
	const uint32 assetRows = assets.File.Size();
	image.Records.reserve(tables.LiveRecords);
	image.SubEntries.reserve(tables.LiveSubEntries);
	image.Edges.reserve(tables.Graph.LiveEdges);
	image.Labels.reserve(tables.Labels.Size());
	image.Companions.reserve(tables.Companions.Size());
	image.Names.reserve(tables.Names.Size());
	size_t tagRows = 0u;
	for (const CTypeTable& table : tables.Types)
	{
		tagRows += static_cast<size_t>(table.LiveRows) * table.Keys.size();
	}
	image.Tags.reserve(tagRows);
	for (uint32 row = 0u; row < assetRows; ++row)
	{
		const uint32 fileRow = assets.File[row];
		if (fileRow == InvalidRow || !isExported(files.Mount[fileRow]))
		{
			continue;
		}
		SImageRecord record;
		record.File = fileIndex[fileRow];
		record.Guid = assets.Guid[row];
		const SPendingTypeTags::SEntry* pending = FindPendingTags(tables, assets.AssetId64[row]);
		record.Type = pending != nullptr ? pendingTypeOf(*pending) : typeOf(assets.Type[row]);
		record.AssetType = assetTypeOf(assets.AssetType[row]);
		if (const FStringView pendingRowType = FindPendingRowType(tables, assets.AssetId64[row]);
			!pendingRowType.IsEmpty())
		{
			record.RowType = static_cast<uint16>(typeNames.AddText(pendingRowType));
		}
		else if (assets.RowType[row] != reflect::InvalidTypeId)
		{
			record.RowType = typeOf(assets.RowType[row]);
		}
		const uint16 importer = assets.Importer[row];
		record.Importer = importer < tables.Importers->size() && !(*tables.Importers)[importer].IsEmpty()
			? static_cast<uint16>(importerNames.Add(importerIds, importer, (*tables.Importers)[importer]))
			: uint16(0xFFFFu);
		// The flags the record was stored with: the store's own marks of a pending type are not persisted (it adds them again).
		record.Flags =
			persistedFlags(assets.Flags[row] & ~GetPendingAddedFlags(tables.Pending.get(), assets.AssetId64[row]));
		record.CookRule = assets.CookRule[row];
		record.Chunk = assets.Chunk[row];
		record.PrimaryName = assets.PrimaryName[row] != InvalidRow ? nameOf(assets.PrimaryName[row]) : ~0u;
		record.ImportStatus = assets.ImportStatus[row];
		record.AnalyzeStamp = assets.AnalyzeStamp[row];

		record.Labels.Begin = static_cast<uint32>(image.Labels.size());
		const SPoolRange labels = assets.Labels[row];
		for (uint32 i = 0u; i < labels.Count; ++i)
		{
			const uint32 label = tables.Labels[labels.Begin + i];
			image.Labels.push_back(nameOf(label & ~RuleLabelBit) | (label & RuleLabelBit));
		}
		record.Labels.Count = labels.Count;

		record.Tags =
			pending != nullptr ? exportPendingTags(*pending) : exportTags(assets.Type[row], assets.TypeRow[row]);

		record.SubEntries.Begin = static_cast<uint32>(image.SubEntries.size());
		const uint32 firstSub = assets.FirstSub[row];
		for (uint32 i = 0u; i < assets.NumSubs[row]; ++i)
		{
			const uint32 sub = firstSub + i;
			SImageSubEntry entry;
			entry.Label = nameOf(subs.Key[sub]);
			entry.SubId = subs.SubId[sub];
			const SPendingTypeTags::SEntry* subPending = FindPendingTags(tables, subs.AssetId64[sub]);
			entry.Type = subPending != nullptr ? pendingTypeOf(*subPending) : typeOf(subs.Type[sub]);
			entry.Flags =
				persistedFlags(subs.Flags[sub] & ~GetPendingAddedFlags(tables.Pending.get(), subs.AssetId64[sub]));
			entry.Tags =
				subPending != nullptr ? exportPendingTags(*subPending) : exportTags(subs.Type[sub], subs.TypeRow[sub]);
			image.SubEntries.push_back(entry);
		}
		record.SubEntries.Count = assets.NumSubs[row];

		record.Edges.Begin = static_cast<uint32>(image.Edges.size());
		ForEachLiveEdge(tables, row, [&] (uint32 EdgeRef)
		{
			const SEdgeRow& edgeRow = GetEdgeRow(tables, EdgeRef);
			const STargetRow& target = tables.Graph.Targets[edgeRow.Target];
			SImageEdge edge;
			edge.FromSub = GetEdgeFromSubId(tables, row, edgeRow);
			edge.Flags = edgeRow.Flags;
			edge.FieldPath = edgeRow.FieldPath != InvalidRow ? nameOf(edgeRow.FieldPath) : ~0u;
			edge.ExpectedType =
				edgeRow.ExpectedType != reflect::InvalidTypeId ? typeOf(edgeRow.ExpectedType) : uint16(0xFFFFu);
			if (target.Kind == ETargetKind::Path || target.Kind == ETargetKind::Name)
			{
				edge.TargetPath = pathOf(target.Text);
				edge.bNameTarget = target.Kind == ETargetKind::Name;
			}
			else if (target.State == ETargetState::Resolved && !isExported(files.Mount[assets.File[target.Resolved]]))
			{
				// Leaves the image's mounts: by the target's mount path, re-resolved wherever it is loaded.
				FString path(tables.Paths.Get(files.Path[assets.File[target.Resolved]]));
				const uint64 resolvedSub = GetResolvedSub(tables, target);
				const uint32 sub =
					resolvedSub != 0u ? FindSubEntryRow(tables, target.Resolved, resolvedSub) : InvalidRow;
				if (sub != InvalidRow)
				{
					path += '#';
					path += tables.Names.Get(subs.Key[sub]);
				}
				if (resolvedSub == 0u || sub != InvalidRow)
				{
					edge.TargetPath = strings.AddText(path);
				}
				else
				{
					edge.Target = SAssetId { target.Guid, target.TargetSub };
				}
			}
			else
			{
				edge.Target = SAssetId { target.Guid, target.TargetSub };
				edge.TargetPath = target.Text != InvalidRow ? pathOf(target.Text) : ~0u;
			}
			image.Edges.push_back(edge);
		});
		record.Edges.Count = static_cast<uint32>(image.Edges.size()) - record.Edges.Begin;

		record.Companions.Begin = static_cast<uint32>(image.Companions.size());
		const SPoolRange companions = assets.Companions[row];
		for (uint32 i = 0u; i < companions.Count; ++i)
		{
			image.Companions.push_back(pathOf(tables.Companions[companions.Begin + i]));
		}
		record.Companions.Count = companions.Count;

		record.Aliases.Begin = static_cast<uint32>(image.Aliases.size());
		record.FormerPaths.Begin = static_cast<uint32>(image.FormerPaths.size());
		if (const uint32 redirect = assets.Redirect[row]; redirect != InvalidRow)
		{
			const SPoolRange aliases = tables.Redirects.Aliases[redirect];
			for (uint32 i = 0u; i < aliases.Count; ++i)
			{
				image.Aliases.push_back(tables.AliasEntries[aliases.Begin + i].Id);
			}
			const SPoolRange former = tables.Redirects.FormerPaths[redirect];
			for (uint32 i = 0u; i < former.Count; ++i)
			{
				image.FormerPaths.push_back(pathOf(tables.FormerPaths[former.Begin + i]));
			}
			record.Aliases.Count = aliases.Count;
			record.FormerPaths.Count = former.Count;
			const SPoolRange formerNames = tables.Redirects.FormerNames[redirect];
			record.FormerNames = SPoolRange { static_cast<uint32>(image.FormerNames.size()), formerNames.Count };
			for (uint32 i = 0u; i < formerNames.Count; ++i)
			{
				image.FormerNames.push_back(nameOf(tables.FormerNames[formerNames.Begin + i]));
			}
			// A member names its target by an edge of the record: the first one there that a bundle holds (each has at least
			// one, written with it; a plain reference to the same target may come before it).
			const SPoolRange bundles = tables.Redirects.Bundles[redirect];
			record.Bundles = SPoolRange { static_cast<uint32>(image.Bundles.size()), 0u };
			if (bundles.Count != 0u)
			{
				std::unordered_map<uint32, uint32> edgeByTarget;
				uint32 edgeIndex = 0u;
				ForEachLiveEdge(tables, row, [&] (uint32 EdgeRef)
				{
					const SEdgeRow& edge = GetEdgeRow(tables, EdgeRef);
					if (IsBundleEdge(edge.Flags))
					{
						edgeByTarget.try_emplace(edge.Target, edgeIndex);
					}
					++edgeIndex;
				});
				for (uint32 i = 0u; i < bundles.Count; ++i)
				{
					const SBundleRow& member = tables.Bundles[bundles.Begin + i];
					if (const auto found = edgeByTarget.find(member.Target); found != edgeByTarget.end())
					{
						image.Bundles.push_back(SImageBundle {
							nameOf(member.Bundle), member.Field != InvalidRow ? nameOf(member.Field) : ~0u,
							found->second
						});
					}
				}
				record.Bundles.Count = static_cast<uint32>(image.Bundles.size()) - record.Bundles.Begin;
			}
		}

		image.Records.push_back(record);
	}

	const uint32 subjects = tables.Problems.Subject.Size();
	for (uint32 subject = 0u; subject < subjects; ++subject)
	{
		const FStringView text = tables.Paths.Get(tables.Problems.Subject[subject]);
		bool bExported = false;
		if (const FStringView mountName = GetMountNameOf(text); !mountName.IsEmpty())
		{
			const SMountRow* mount = FindMountRow(tables, mountName);
			bExported = mount != nullptr && isExported(mount->Id);
		}
		if (!bExported)
		{
			continue;
		}
		for (uint32 source = 0u; source < ProblemSourceCount; ++source)
		{
			if (source == static_cast<uint32>(EProblemSource::Registry))
			{
				continue;   // the store derives these again
			}
			const FProblemList& list = tables.Problems.Lists[source][subject];
			if (list != nullptr && !list->empty())
			{
				image.Problems.push_back(SImageProblems {
					pathOf(tables.Problems.Subject[subject]), static_cast<EProblemSource>(source), *list
				});
			}
		}
	}

	// METAS and TOMBSTONES of the exported mounts (by the source's, the removed file's path), by GUID: the order a
	// store's history leaves its rows in never reaches a file.
	const auto isPathExported = [&] (FStringView Path)
	{
		const SMountRow* mount = FindMountRowForPath(tables, Path);
		return mount != nullptr && isExported(mount->Id);
	};
	const auto byGuid = [] (const SGuid& A, const SGuid& B)
	{
		return std::memcmp(A.Bytes, B.Bytes, sizeof(A.Bytes)) < 0;
	};
	std::vector<uint32> rows;
	for (uint32 row = 0u; row < tables.MetaCopies.Guid.Size(); ++row)
	{
		if (tables.MetaCopies.Guid[row].IsValid()
			&& isPathExported(tables.Paths.Get(tables.MetaCopies.SourcePath[row])))
		{
			rows.push_back(row);
		}
	}
	std::sort(
		rows.begin(), rows.end(),
		[&] (uint32 A, uint32 B) { return byGuid(tables.MetaCopies.Guid[A], tables.MetaCopies.Guid[B]); });
	// A copy names its source by the file's index when the file is exported with the copy's PATHS id (the store gives
	// a copy its file's), and its block by the image's index of it; the open block's copies carry their bytes.
	std::vector<uint32> fileOfPath;
	if (!rows.empty())
	{
		fileOfPath.assign(tables.Paths.Size(), ~0u);
		for (uint32 row = 0u; row < fileRows; ++row)
		{
			if (fileIndex[row] != ~0u)
			{
				fileOfPath[files.Path[row]] = fileIndex[row];
			}
		}
	}
	std::vector<uint32> blockIndex(tables.MetaBlocks.size(), ~0u);
	image.Metas.reserve(rows.size());
	for (const uint32 row : rows)
	{
		SImageMetaCopy& copy = image.Metas.emplace_back();
		copy.Guid = tables.MetaCopies.Guid[row];
		copy.Hash = tables.MetaCopies.Hash[row];
		const uint32 sourcePath = tables.MetaCopies.SourcePath[row];
		copy.SourceFile = fileOfPath[sourcePath];
		if (copy.SourceFile == ~0u)
		{
			copy.SourcePath = pathOf(sourcePath);
		}
		const SMetaBytesRef& ref = tables.MetaCopies.Bytes[row];
		if (ref.Block < tables.MetaBlocks.size() && tables.MetaBlocks[ref.Block]->bCompressed)
		{
			if (blockIndex[ref.Block] == ~0u)
			{
				blockIndex[ref.Block] = static_cast<uint32>(image.MetaBlocks.size());
				image.MetaBlocks.push_back(tables.MetaBlocks[ref.Block]);
			}
			copy.Block = blockIndex[ref.Block];
			copy.Offset = ref.Offset;
			copy.Size = ref.Size;
		}
		else
		{
			ReadMetaBytes(tables, ref, copy.Bytes);
			copy.Size = static_cast<uint32>(copy.Bytes.size());
		}
	}
	rows.clear();
	for (uint32 row = 0u; row < tables.Tombstones.Guid.Size(); ++row)
	{
		if (tables.Tombstones.Guid[row].IsValid() && isPathExported(tables.Paths.Get(tables.Tombstones.LastPath[row])))
		{
			rows.push_back(row);
		}
	}
	std::sort(
		rows.begin(), rows.end(),
		[&] (uint32 A, uint32 B) { return byGuid(tables.Tombstones.Guid[A], tables.Tombstones.Guid[B]); });
	image.Tombstones.reserve(rows.size());
	for (const uint32 row : rows)
	{
		image.Tombstones.push_back(SImageTombstone {
			tables.Tombstones.Guid[row], pathOf(tables.Tombstones.LastPath[row]), tables.Tombstones.Hash[row],
			tables.Tombstones.Identity[row], tables.Tombstones.RemovedFileTime[row]
		});
	}
	// Each exported type's table's (configuration id, CodeStamp) pairs (decision 9), which TYPETABLES writes beside its
	// TagSchemaHash: the store's, never this process's stamps now, so a table not yet compared after a reload is written as
	// what it is. A pending type's are its own (pendingTypeOf).
	for (uint32 type = 0u; type < typeIds.size() && type < tables.Types.size(); ++type)
	{
		const CTypeTable& table = tables.Types[type];
		if (typeIds[type] == ~0u || table.Type != type || table.Stamps.IsEmpty())
		{
			continue;
		}
		const uint32 index = typeIds[type];
		if (image.TypeSchemas.size() <= index)
		{
			image.TypeSchemas.resize(static_cast<size_t>(index) + 1u);
		}
		if (!image.TypeSchemas[index].bPending)
		{
			image.TypeSchemas[index].Stamps = table.Stamps;
		}
	}
	return image;
}

SRegistryDelta MakeImageDelta (SRegistryImage&& Image)
{
	SRegistryDelta delta;
	const auto name = [&] (uint32 Index) -> FStringView
	{
		return Index < Image.Names.size() ? Image.Names[Index].View() : FStringView();
	};
	const auto text = [&] (uint32 Index) -> FStringView
	{
		return Index < Image.Strings.size() ? Image.Strings[Index].View() : FStringView();
	};

	for (const SImageMount& mount : Image.Mounts)
	{
		delta.Mounts.push_back(SMountUpsert { mount.Name, mount.bCaseSensitive, mount.Id });
	}

	// Folder paths (a parent may come after its child in a hand-made image: resolve on demand). Iterative, so a
	// deep or hostile image cannot exhaust the stack: up the parent chain to a folder already resolved (or a
	// mount root), then down. A cycle or an out-of-range parent leaves the folders below it without a path.
	std::vector<FString> folderPaths(Image.Folders.size());
	std::vector<uint8> state(Image.Folders.size(), 0u);   // 0 unknown, 1 in progress, 2 done
	std::vector<uint32> chain;
	const auto folderPath = [&] (uint32 Index) -> FStringView
	{
		chain.clear();
		FStringView base;
		for (uint32 current = Index;;)
		{
			if (current >= Image.Folders.size() || state[current] == 1u)
			{
				break;
			}
			if (state[current] == 2u)
			{
				base = folderPaths[current];
				break;
			}
			state[current] = 1u;
			chain.push_back(current);
			if (Image.Folders[current].Parent == ~0u)
			{
				break;
			}
			current = Image.Folders[current].Parent;
		}
		for (auto it = chain.rbegin(); it != chain.rend(); ++it)
		{
			const SImageFolder& folder = Image.Folders[*it];
			if (folder.Parent == ~0u)
			{
				folderPaths[*it] = JoinMountPath(name(folder.Name), FStringView());
			}
			else
			{
				folderPaths[*it] = base.IsEmpty() ? FString() : MakeChildMountPath(base, name(folder.Name));
			}
			state[*it] = 2u;
			base = folderPaths[*it];
		}
		return Index < Image.Folders.size() && state[Index] == 2u ? folderPaths[Index].View() : FStringView();
	};
	for (uint32 i = 0u; i < Image.Folders.size(); ++i)
	{
		const FStringView path = folderPath(i);
		if (!path.IsEmpty() && Image.Folders[i].Parent != ~0u)
		{
			delta.FolderUpserts.push_back(SFolderUpsert { FString(path) });
		}
	}

	std::vector<FString> filePaths(Image.Files.size());
	for (uint32 i = 0u; i < Image.Files.size(); ++i)
	{
		const SImageFile& file = Image.Files[i];
		const FStringView folder = folderPath(file.Folder);
		if (folder.IsEmpty())
		{
			continue;
		}
		if (file.MetaSource != ~0u)
		{
			if (file.MetaSource >= i || filePaths[file.MetaSource].IsEmpty()
				|| Image.Files[file.MetaSource].Folder != file.Folder)
			{
				continue;   // not an earlier file of its folder: dropped, like any item with a bad index
			}
			filePaths[i] = filePaths[file.MetaSource];
			filePaths[i] += FStringView(SharedMetaTail);
		}
		else
		{
			filePaths[i] = MakeChildMountPath(folder, name(file.LeafName));
		}
		SFileUpsert upsert;
		upsert.MountPath = filePaths[i];
		upsert.Size = file.Size;
		upsert.MTime = file.MTime;
		upsert.Identity = file.Identity;
		upsert.ContentHash = file.ContentHash;
		upsert.Class = file.Class;
		upsert.Meta = SFileMetaState { file.MetaState, file.MetaHash };
		delta.FileUpserts.push_back(std::move(upsert));
	}

	for (const SImageRuleFile& ruleFile : Image.RuleFiles)
	{
		if (ruleFile.Mount >= Image.Mounts.size())
		{
			continue;
		}
		SRuleFileUpsert upsert;
		upsert.MountName = Image.Mounts[ruleFile.Mount].Name;
		upsert.FolderMountPath = ruleFile.Folder != ~0u ? FString(folderPath(ruleFile.Folder)) : FString();
		upsert.RulesHash = ruleFile.RulesHash;
		if (ruleFile.Folder == ~0u || !upsert.FolderMountPath.IsEmpty())
		{
			delta.RuleFileUpserts.push_back(std::move(upsert));
		}
	}

	const SImageTypes types = ResolveImageTypes(Image);
	const auto findType = [&] (uint16 Index) -> std::optional<reflect::TypeId>
	{
		if (Index >= types.Reflected.size() || types.Reflected[Index] < 0)
		{
			return std::nullopt;
		}
		return static_cast<reflect::TypeId>(types.Reflected[Index]);
	};
	// A type renamed since the image was written (its stored name is a FormerTypeName): the record of that type, or owning a
	// sub-entry of it, is LoadedThroughRedirect; a sub-entry never is (the gatherer flags no row either).
	const auto redirectOf = [&] (uint16 Index) -> ERecordFlags
	{
		return Index < types.ThroughRedirect.size() && types.ThroughRedirect[Index] != 0u
			? ERecordFlags::LoadedThroughRedirect
			: ERecordFlags::None;
	};
	// A reflected name this process lacks: the record keeps its tags as pending, with the hash they were gathered under
	// and the table's keys (one list per type, shared by its entries).
	std::vector<std::shared_ptr<const std::vector<SImageTagKey>>> pendingKeys(Image.TypeNames.size());
	const auto pendingOf = [&] (uint16 Index) -> SPendingType
	{
		if (Index >= Image.TypeNames.size())
		{
			return SPendingType {};
		}
		SPendingType pending { Image.TypeNames[Index], 0u, nullptr };
		if (Index < Image.TypeSchemas.size())
		{
			const SImageTypeSchema& schema = Image.TypeSchemas[Index];
			pending.TagSchemaHash = schema.TagSchemaHash;
			if (schema.bPending)
			{
				if (pendingKeys[Index] == nullptr)
				{
					pendingKeys[Index] = std::make_shared<const std::vector<SImageTagKey>>(schema.Keys);
				}
				pending.Keys = pendingKeys[Index];
			}
		}
		return pending;
	};
	const auto makeTags = [&] (SPoolRange Range, std::vector<STagDecl>& Out)
	{
		for (uint32 i = Range.Begin; i < Range.Begin + Range.Count && i < Image.Tags.size(); ++i)
		{
			const SImageTag& tag = Image.Tags[i];
			STagDecl decl;
			decl.Key = FString(name(tag.Key));
			if (tag.Type == ETagType::Name)
			{
				decl.Value = STagValue::FromName(name(tag.Text));
			}
			else if (tag.Type == ETagType::String)
			{
				decl.Value = STagValue::FromString(text(tag.Text));
			}
			else
			{
				decl.Value.Type = tag.Type;
				decl.Value.Bits = tag.Bits;
			}
			Out.push_back(std::move(decl));
		}
	};

	for (const SImageRecord& image : Image.Records)
	{
		if (image.File >= filePaths.size() || filePaths[image.File].IsEmpty())
		{
			continue;
		}
		SRecordUpsert record;
		record.FileMountPath = filePaths[image.File];
		record.Guid = image.Guid;
		record.Flags = (image.Flags & ~ERecordFlags::HasProblems) | redirectOf(image.Type);
		const std::optional<reflect::TypeId> type = findType(image.Type);
		record.Type = type.value_or(reflect::InvalidTypeId);
		record.AssetType =
			image.AssetType < types.Asset.size() ? types.Asset[image.AssetType] : EAssetTypeIndex::Unknown;
		if (!type)
		{
			record.Pending = pendingOf(image.Type);   // the store adds Schemaless | StaleTags, and knows they are its own
		}
		if (image.RowType < Image.TypeNames.size())
		{
			const std::optional<reflect::TypeId> rowType = findType(image.RowType);
			record.RowType = rowType.value_or(reflect::InvalidTypeId);
			record.PendingRowType = rowType ? FString() : Image.TypeNames[image.RowType];
			record.Flags |= redirectOf(image.RowType);
		}
		record.Importer = image.Importer < Image.ImporterNames.size() ? Image.ImporterNames[image.Importer] : FString();
		record.CookRule = image.CookRule;
		record.Chunk = image.Chunk;
		record.PrimaryName = image.PrimaryName != ~0u ? FString(name(image.PrimaryName)) : FString();
		record.ImportStatus = image.ImportStatus;
		record.AnalyzeStamp = image.AnalyzeStamp;
		for (uint32 i = image.Labels.Begin; i < image.Labels.Begin + image.Labels.Count && i < Image.Labels.size(); ++i)
		{
			std::vector<FString>& labels =
				(Image.Labels[i] & RuleLabelBit) != 0u ? record.RuleLabels : record.AuthoredLabels;
			labels.push_back(FString(name(Image.Labels[i] & ~RuleLabelBit)));
		}
		makeTags(image.Tags, record.Tags);
		for (uint32 i = image.SubEntries.Begin;
			i < image.SubEntries.Begin + image.SubEntries.Count && i < Image.SubEntries.size(); ++i)
		{
			const SImageSubEntry& sub = Image.SubEntries[i];
			SSubEntryDecl decl;
			decl.Label = FString(name(sub.Label));
			decl.SubId = sub.SubId;
			decl.Flags = sub.Flags;
			record.Flags |= redirectOf(sub.Type);   // a renamed row type: the record (not the row) was read through it, as Analyze says
			const std::optional<reflect::TypeId> subType = findType(sub.Type);
			decl.Type = subType.value_or(reflect::InvalidTypeId);
			makeTags(sub.Tags, decl.Tags);
			if (!subType)
			{
				decl.Pending = pendingOf(sub.Type);
			}
			record.SubEntries.push_back(std::move(decl));
		}
		for (uint32 i = image.Edges.Begin; i < image.Edges.Begin + image.Edges.Count && i < Image.Edges.size(); ++i)
		{
			const SImageEdge& edge = Image.Edges[i];
			SEdgeDecl decl;
			decl.FromSub = edge.FromSub;
			decl.Target = edge.Target;
			(edge.bNameTarget ? decl.TargetName : decl.TargetPath) =
				edge.TargetPath != ~0u ? FString(text(edge.TargetPath)) : FString();
			decl.Flags = edge.Flags;
			decl.FieldPath = edge.FieldPath != ~0u ? FString(name(edge.FieldPath)) : FString();
			const std::optional<reflect::TypeId> expected =
				edge.ExpectedType != 0xFFFFu ? findType(edge.ExpectedType) : std::nullopt;
			decl.ExpectedType = expected.value_or(reflect::InvalidTypeId);
			record.Edges.push_back(std::move(decl));
		}
		RestoreExpectedTypes(record);   // an expected type stored as none where it was missing, named by the field again
		for (uint32 i = image.Companions.Begin;
			i < image.Companions.Begin + image.Companions.Count && i < Image.Companions.size(); ++i)
		{
			record.Companions.push_back(FString(text(Image.Companions[i])));
		}
		for (uint32 i = image.Aliases.Begin; i < image.Aliases.Begin + image.Aliases.Count && i < Image.Aliases.size();
			++i)
		{
			record.Aliases.push_back(Image.Aliases[i]);
		}
		for (uint32 i = image.FormerPaths.Begin;
			i < image.FormerPaths.Begin + image.FormerPaths.Count && i < Image.FormerPaths.size(); ++i)
		{
			record.FormerPaths.push_back(FString(text(Image.FormerPaths[i])));
		}
		for (uint32 i = image.FormerNames.Begin;
			i < image.FormerNames.Begin + image.FormerNames.Count && i < Image.FormerNames.size(); ++i)
		{
			record.FormerNames.push_back(FString(name(Image.FormerNames[i])));
		}
		for (uint32 i = image.Bundles.Begin; i < image.Bundles.Begin + image.Bundles.Count && i < Image.Bundles.size();
			++i)
		{
			const SImageBundle& bundle = Image.Bundles[i];
			record.Bundles.push_back(
				SBundleDecl { FString(name(bundle.Bundle)), FString(name(bundle.FieldPath)), bundle.Edge });
		}
		delta.RecordUpserts.push_back(std::move(record));
	}

	for (SImageProblems& problems : Image.Problems)
	{
		if (problems.Subject < Image.Strings.size())
		{
			delta.Problems.push_back(
				SProblemsSet { Image.Strings[problems.Subject], problems.Source, std::move(problems.Diagnostics) });
		}
	}
	// A copy in a block is read out of it (each block decompressed once, when first needed); a ref outside its block
	// drops the copy, a source file outside the image's files leaves it no path (the store refuses it).
	std::vector<std::vector<uint8>> blockBytes(Image.MetaBlocks.size());
	std::vector<uint8> blockState(Image.MetaBlocks.size(), 0u);   // 0 not read, 1 read, 2 failed
	for (SImageMetaCopy& copy : Image.Metas)
	{
		FString sourcePath = copy.SourceFile != ~0u
			? (copy.SourceFile < filePaths.size() ? filePaths[copy.SourceFile] : FString())
			: FString(text(copy.SourcePath));
		if (copy.Block != ~0u)
		{
			if (copy.Block >= Image.MetaBlocks.size())
			{
				continue;
			}
			if (blockState[copy.Block] == 0u)
			{
				blockState[copy.Block] =
					ReadMetaBlock(*Image.MetaBlocks[copy.Block], 0u, blockBytes[copy.Block]) ? 1u : 2u;
			}
			const std::vector<uint8>& raw = blockBytes[copy.Block];
			if (blockState[copy.Block] != 1u || static_cast<uint64>(copy.Offset) + copy.Size > raw.size())
			{
				continue;
			}
			copy.Bytes.assign(raw.begin() + copy.Offset, raw.begin() + copy.Offset + copy.Size);
		}
		delta.MetaCopies.push_back(SMetaCopy { copy.Guid, copy.Hash, std::move(copy.Bytes), std::move(sourcePath) });   // the store refuses a bad path
	}
	for (const SImageTombstone& tombstone : Image.Tombstones)
	{
		delta.Tombstones.push_back(STombstone {
			tombstone.Guid, FString(text(tombstone.LastPath)), tombstone.Hash, tombstone.Identity,
			tombstone.RemovedFileTime
		});
	}
	return delta;
}

SImageTypes ResolveImageTypes (const SRegistryImage& Image)
{
	SImageTypes out;
	out.Reflected.assign(Image.TypeNames.size(), -1);
	out.ThroughRedirect.assign(Image.TypeNames.size(), 0u);
	out.Asset.assign(Image.TypeNames.size(), EAssetTypeIndex::Unknown);
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	const CAssetTypeRegistry& assetTypes = CAssetTypeRegistry::Get();
	for (uint32 i = 0u; i < Image.TypeNames.size(); ++i)
	{
		const FStringView name = Image.TypeNames[i];
		const bool bPending = i < Image.TypeSchemas.size() && Image.TypeSchemas[i].bPending;
		if (const reflect::STypeLookup found = types.Find(name); !bPending && IsBoundRecordType(found.Type))
		{
			out.Reflected[i] = found.Type;
			out.ThroughRedirect[i] = found.bThroughRedirect ? 1u : 0u;
		}
		out.Asset[i] = assetTypes.FindExact(name).value_or(EAssetTypeIndex::Unknown);
	}
	return out;
}
}
