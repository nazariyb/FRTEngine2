#include "Assets/Registry/RegistryView.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <unordered_map>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/BundleNames.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Hash/Compression.h"
#include "Hash/StableHash.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
// ---------------- Table lookups (RegistryTables.h) ----------------

const SRegistryTables& GetTables (const CRegistryView& View) noexcept
{
	return View.Tables;
}

bool HasGatheredFields (reflect::TypeId Type) noexcept
{
	const reflect::STypeInfo* info = IsRecordType(Type) ? reflect::CTypeRegistry::Get().Get(Type) : nullptr;
	return info != nullptr && (!info->TagKeys.empty() || !info->References.empty());
}

FStringView StripRowFieldHead (FStringView Path, bool bRowSource) noexcept
{
	if (!bRowSource)
	{
		return Path;
	}
	constexpr FStringView Rows = "Rows.";
	constexpr FStringView Defaults = "Defaults";
	if (Path.StartsWith(Rows))
	{
		const FStringView rest = Path.RightChop(Rows.Len());
		const uint32 dot = rest.Find('.');
		return dot == FStringView::NotFound ? FStringView() : rest.RightChop(dot + 1u);
	}
	if (Path == Defaults)
	{
		return FStringView();
	}
	if (Path.StartsWith(Defaults) && Path.Len() > Defaults.Len() && Path.GetData()[Defaults.Len()] == '.')
	{
		return Path.RightChop(Defaults.Len() + 1u);
	}
	return Path;
}

FStringView StripRowFieldHead (FStringView Path, bool bRowSource, FStringView RowKey) noexcept
{
	constexpr FStringView Rows = "Rows.";
	if (bRowSource && !RowKey.IsEmpty() && Path.StartsWith(Rows))
	{
		const FStringView rest = Path.RightChop(Rows.Len());
		if (rest == RowKey)
		{
			return FStringView();
		}
		if (rest.StartsWith(RowKey) && rest.GetData()[RowKey.Len()] == '.')
		{
			return rest.RightChop(RowKey.Len() + 1u);
		}
	}
	return StripRowFieldHead(Path, bRowSource);
}


namespace
{
[[nodiscard]] std::vector<FStringView> SplitFieldPath (FStringView Path)
{
	std::vector<FStringView> segments;
	uint32 start = 0u;
	for (uint32 i = 0u; i <= Path.Len(); ++i)
	{
		if (i == Path.Len() || Path.GetData()[i] == '.')
		{
			segments.push_back(Path.Mid(start, i - start));
			start = i + 1u;
		}
	}
	return segments;
}


// One part of the path the gatherer writes for a reference: a field's name, an array's index, or a key (of a keyed array or
// a map), which takes one or more of the path's segments.
struct SFieldPathPart
{
	enum class EKind : uint8
	{
		Field,
		Index,
		Key
	};

	EKind Kind = EKind::Field;
	FStringView Name;
};


// The parts of the paths of a reference of Type; none when its walk cannot be followed (a type it goes through is gone).
[[nodiscard]] std::vector<SFieldPathPart> MakeFieldPathParts (
	const reflect::STypeInfo& Type,
	const reflect::SReferenceInfo& Reference)
{
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	std::vector<SFieldPathPart> parts;
	const reflect::STypeInfo* owner = &Type;
	for (const uint16 step : Reference.FieldPath)
	{
		if (owner == nullptr)
		{
			return {};
		}
		if (step == reflect::FieldPathBaseStep)
		{
			owner = types.Get(owner->Base);
			continue;
		}
		if (step >= owner->Fields.size())
		{
			return {};
		}
		const reflect::SFieldInfo& field = owner->Fields[step];
		parts.push_back(SFieldPathPart { SFieldPathPart::EKind::Field, field.Name });
		// What the containers of the field add, down to the type they hold. meta::Keyed keys the field's own array only.
		bool bFieldLevel = true;
		owner = types.Get(field.Type);
		while (owner != nullptr && reflect::detail::IsContainerKind(owner->Kind))
		{
			if (owner->Kind != reflect::EKind::Optional)
			{
				const bool bKey =
					owner->Kind == reflect::EKind::StringMap || (bFieldLevel && !field.KeyField.IsEmpty());
				parts.push_back(
					SFieldPathPart { bKey ? SFieldPathPart::EKind::Key : SFieldPathPart::EKind::Index, {} });
				bFieldLevel = false;
			}
			owner = types.Get(owner->Element);
		}
	}
	return parts;
}

// The fewest characters of keys with which Parts spell all of Segments; nullopt when they do not.
[[nodiscard]] std::optional<uint32> MatchFieldPathParts (
	std::span<const SFieldPathPart> Parts,
	std::span<const FStringView> Segments)
{
	constexpr uint32 None = ~0u;
	std::vector<uint32> reached(Segments.size() + 1u, None);   // by segments spelled so far: the characters of keys in them
	std::vector<uint32> next;
	reached[0] = 0u;
	for (const SFieldPathPart& part : Parts)
	{
		next.assign(Segments.size() + 1u, None);
		for (size_t begin = 0u; begin < Segments.size(); ++begin)
		{
			if (reached[begin] == None)
			{
				continue;
			}
			const FStringView segment = Segments[begin];
			if (part.Kind == SFieldPathPart::EKind::Key)
			{
				uint32 cost = reached[begin];
				for (size_t end = begin; end < Segments.size(); ++end)
				{
					cost += Segments[end].Len() + 1u;
					next[end + 1u] = std::min(next[end + 1u], cost);
				}
				continue;
			}
			const bool bFits = part.Kind == SFieldPathPart::EKind::Field
				? segment == part.Name
				: !segment.IsEmpty()
					&& std::all_of(
						segment.GetData(), segment.GetData() + segment.Len(),
						[] (char C) { return C >= '0' && C <= '9'; });
			if (bFits)
			{
				next[begin + 1u] = std::min(next[begin + 1u], reached[begin]);
			}
		}
		reached.swap(next);
	}
	return reached.back() != None ? std::optional<uint32>(reached.back()) : std::nullopt;
}
}


const reflect::SReferenceInfo* FindReferenceField (const reflect::STypeInfo& Type, FStringView FieldPath)
{
	if (Type.References.empty() || FieldPath.IsEmpty())
	{
		return nullptr;
	}
	const std::vector<FStringView> segments = SplitFieldPath(FieldPath);
	const reflect::SReferenceInfo* found = nullptr;
	uint32 foundKeys = 0u;
	for (const reflect::SReferenceInfo& reference : Type.References)
	{
		const std::vector<SFieldPathPart> parts = MakeFieldPathParts(Type, reference);
		if (parts.empty() || parts.front().Name != segments.front())
		{
			continue;
		}
		if (const std::optional<uint32> keys = MatchFieldPathParts(parts, segments);
			keys.has_value() && (found == nullptr || *keys < foundKeys))
		{
			found = &reference;
			foundKeys = *keys;
		}
	}
	if (found != nullptr)
	{
		return found;
	}
	// By the field names alone: the most specific one, a segment that is a field of the type being no key of a field above.
	size_t foundFields = 0u;
	for (const reflect::SReferenceInfo& reference : Type.References)
	{
		const std::vector<FStringView> fields = SplitFieldPath(reference.Path);
		uint32 matched = 0u;
		bool bFailed = false;
		for (uint32 i = 0u; i < segments.size() && !bFailed; ++i)
		{
			if (matched < fields.size() && segments[i] == fields[matched])
			{
				++matched;
			}
			else if (matched == 0u)
			{
				bFailed = true;   // a path starts with a field of the type
			}
		}
		// The path ends at the field or, where the field holds references, at one of them (an index or a key).
		if (!bFailed && matched == fields.size() && matched > foundFields
			&& (segments.back() == fields.back() || reference.bMulti))
		{
			found = &reference;
			foundFields = matched;
		}
	}
	return found;
}

reflect::TypeId FindReferenceTarget (reflect::TypeId SourceType, FStringView FieldPath, bool bRowSource)
{
	return FindReferenceTarget(SourceType, FieldPath, bRowSource, {});
}

reflect::TypeId FindReferenceTarget (
	reflect::TypeId SourceType,
	FStringView FieldPath,
	bool bRowSource,
	FStringView RowKey)
{
	const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(SourceType);
	if (info == nullptr || !info->bBound)
	{
		return reflect::InvalidTypeId;
	}
	const reflect::SReferenceInfo* reference =
		FindReferenceField(*info, StripRowFieldHead(FieldPath, bRowSource, RowKey));
	return reference != nullptr && IsRecordType(reference->Target) ? reference->Target : reflect::InvalidTypeId;
}


namespace
{
// What declares an edge's reference field: the record's type, or for an edge from a sub-entry that sub-entry's (none for a
// SubId the record does not declare) with its label, a row's key.
struct SEdgeSource
{
	reflect::TypeId Type = reflect::InvalidTypeId;
	FStringView Label;
};


class CEdgeSourceTypes
{
public:
	explicit CEdgeSourceTypes (const SRecordUpsert& InRecord) noexcept
		: Record(InRecord)
	{}

	[[nodiscard]] SEdgeSource Get (const SEdgeDecl& Edge)
	{
		if (Edge.FromSub == 0u)
		{
			return SEdgeSource { Record.Type, {} };
		}
		if (Subs.empty())
		{
			Subs.reserve(Record.SubEntries.size());
			for (uint32 i = 0u; i < Record.SubEntries.size(); ++i)
			{
				Subs.emplace_back(Record.SubEntries[i].SubId, i);
			}
			std::sort(Subs.begin(), Subs.end());
		}
		const auto found = std::lower_bound(Subs.begin(), Subs.end(), std::pair(Edge.FromSub, 0u));
		if (found == Subs.end() || found->first != Edge.FromSub)
		{
			return {};
		}
		const SSubEntryDecl& sub = Record.SubEntries[found->second];
		return SEdgeSource { sub.Type, sub.Label.View() };
	}

private:
	const SRecordUpsert& Record;
	std::vector<std::pair<uint64, uint32>> Subs;   // (SubId, index in SubEntries), sorted when first needed
};
}


void RestoreExpectedTypes (SRecordUpsert& Record)
{
	CEdgeSourceTypes sources(Record);
	for (SEdgeDecl& edge : Record.Edges)
	{
		if (edge.ExpectedType == reflect::InvalidTypeId && !edge.FieldPath.IsEmpty()
			&& HasAnyFlags(edge.Flags, EDepFlags::Declared))
		{
			const SEdgeSource source = sources.Get(edge);
			edge.ExpectedType = FindReferenceTarget(source.Type, edge.FieldPath, edge.FromSub != 0u, source.Label);
		}
	}
}

void SetBundleDecls (SRecordUpsert& Record)
{
	Record.Bundles.clear();
	if (std::none_of(
		Record.Edges.begin(), Record.Edges.end(), [] (const SEdgeDecl& Edge) { return IsBundleEdge(Edge.Flags); }))
	{
		return;
	}
	CEdgeSourceTypes sources(Record);
	// A table's rows repeat their fields: each (type, field) is looked up once, however many rows there are.
	std::map<std::pair<reflect::TypeId, FStringView>, FString> bundles;
	for (uint32 i = 0u; i < Record.Edges.size(); ++i)
	{
		const SEdgeDecl& edge = Record.Edges[i];
		if (!IsBundleEdge(edge.Flags))
		{
			continue;
		}
		const auto [source, label] = sources.Get(edge);
		const auto [it, bNew] =
			bundles.try_emplace(std::pair(source, StripRowFieldHead(edge.FieldPath, edge.FromSub != 0u, label)));
		if (bNew)
		{
			const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(source);
			const reflect::SReferenceInfo* reference =
				info != nullptr && info->bBound ? FindReferenceField(*info, it->first.second) : nullptr;
			if (reference != nullptr && !reference->Bundle.IsEmpty())
			{
				const std::span<const FString> declared = GetDeclaredBundles(source);
				const auto first = std::find_if(
					declared.begin(), declared.end(),
					[&] (const FString& Name) { return EqualPortable(Name.View(), reference->Bundle); });
				it->second = first != declared.end() ? *first : FString(reference->Bundle);
			}
		}
		if (!it->second.IsEmpty())
		{
			Record.Bundles.push_back(SBundleDecl { it->second, edge.FieldPath, i });
		}
	}
}

const SMountRow* FindMountRow (const SRegistryTables& Tables, FStringView Name) noexcept
{
	if (Tables.Mounts == nullptr)
	{
		return nullptr;
	}
	for (const SMountRow& mount : *Tables.Mounts)
	{
		if (!mount.Name.IsEmpty() && mount.Name == Name)
		{
			return &mount;
		}
	}
	return nullptr;
}

const SMountRow* FindMountRowForPath (const SRegistryTables& Tables, FStringView MountPath) noexcept
{
	FStringView mountName;
	FStringView relative;
	if (!SplitMountPath(MountPath, mountName, relative))
	{
		return nullptr;
	}
	return FindMountRow(Tables, mountName);
}


namespace
{
template <typename TIsLive>
uint32 FindRowExact (
	const SRegistryTables& Tables,
	const CPagedHashIndex& Index,
	const CPagedColumn<uint32>& Paths,
	FStringView MountPath,
	TIsLive&& IsLive) noexcept
{
	const SMountRow* mount = FindMountRowForPath(Tables, MountPath);
	if (mount == nullptr)
	{
		return InvalidRow;
	}
	uint32 found = InvalidRow;
	Index.ForEach(HashMountRule(MountPath, mount->bCaseSensitive), [&] (uint32 Row)
	{
		if (IsLive(Row) && Tables.Paths.Get(Paths[Row]) == MountPath)
		{
			found = Row;
			return false;
		}
		return true;
	});
	return found;
}

template <typename TIsLive>
uint32 FindRowByMountRule (
	const SRegistryTables& Tables,
	const CPagedHashIndex& Index,
	const CPagedColumn<uint32>& Paths,
	FStringView MountPath,
	TIsLive&& IsLive) noexcept
{
	const uint32 exact = FindRowExact(Tables, Index, Paths, MountPath, IsLive);
	if (exact != InvalidRow)
	{
		return exact;
	}
	const SMountRow* mount = FindMountRowForPath(Tables, MountPath);
	if (mount == nullptr)
	{
		return InvalidRow;
	}
	uint32 found = InvalidRow;
	uint32 matches = 0u;
	Index.ForEach(HashMountRule(MountPath, mount->bCaseSensitive), [&] (uint32 Row)
	{
		if (IsLive(Row) && EqualMountRule(Tables.Paths.Get(Paths[Row]), MountPath, mount->bCaseSensitive))
		{
			found = Row;
			++matches;
		}
		return true;
	});
	return matches == 1u ? found : InvalidRow;
}
}


uint32 FindFileRowExact (const SRegistryTables& Tables, FStringView MountPath) noexcept
{
	return FindRowExact(
		Tables, Tables.Indices.FilesByPath, Tables.Files.Path, MountPath,
		[&] (uint32 Row) { return Tables.Files.Folder[Row] != InvalidRow; });
}

uint32 FindFileRow (const SRegistryTables& Tables, FStringView MountPath) noexcept
{
	return FindRowByMountRule(
		Tables, Tables.Indices.FilesByPath, Tables.Files.Path, MountPath,
		[&] (uint32 Row) { return Tables.Files.Folder[Row] != InvalidRow; });
}

uint32 FindFolderRowExact (const SRegistryTables& Tables, FStringView MountPath) noexcept
{
	return FindRowExact(
		Tables, Tables.Indices.FoldersByPath, Tables.Folders.Path, MountPath,
		[&] (uint32 Row) { return Tables.Folders.Mount[Row] != InvalidMountId; });
}

uint32 FindFolderRow (const SRegistryTables& Tables, FStringView MountPath) noexcept
{
	return FindRowByMountRule(
		Tables, Tables.Indices.FoldersByPath, Tables.Folders.Path, MountPath,
		[&] (uint32 Row) { return Tables.Folders.Mount[Row] != InvalidMountId; });
}

uint32 FindFolderRowsPortable (const SRegistryTables& Tables, FStringView MountPath, uint32& OutRow) noexcept
{
	OutRow = InvalidRow;
	uint32 matches = 0u;
	Tables.Indices.FoldersByPortablePath.ForEach(HashPortable(MountPath), [&] (uint32 Row)
	{
		if (Tables.Folders.Mount[Row] != InvalidMountId
			&& EqualPortable(Tables.Paths.Get(Tables.Folders.Path[Row]), MountPath))
		{
			++matches;
			OutRow = OutRow == InvalidRow || Row < OutRow ? Row : OutRow;
		}
		return true;
	});
	return matches;
}


namespace
{
/**
 * The records whose file path folds to Folded, the portable fold of an ASCII text (registry_detail::LowerAscii). A
 * file's folded shadow (FILES FoldedPath, GetFoldedFilePath) is the fold of its path, so it equals Folded exactly when
 * EqualPortable matches the two: a path's fold is ASCII only when every key of it is (U+212A KELVIN SIGN folds to 'k'),
 * and any other key leaves a byte of 0x80 or more in the shadow. The shadow's ref sits in the FILES row, so a candidate
 * costs one dependent load less than going through the path's PATHS id: a cache miss each on a cold lookup, about a
 * fifth of §5.11's path row at 100k assets on a die whose L3 does not hold the tables.
 */
uint32 FindRecordRowsFolded (
	const SRegistryTables& Tables,
	FStringView Folded,
	uint64 PortableHash,
	uint32& OutRow) noexcept
{
	OutRow = InvalidRow;
	uint32 matches = 0u;
	Tables.Indices.RecordsByPortablePath.ForEach(PortableHash, [&] (uint32 Row)
	{
		const uint32 file = Tables.Assets.File[Row];
		if (file != InvalidRow && GetFoldedFilePath(Tables, file) == Folded)
		{
			++matches;
			OutRow = OutRow == InvalidRow || Row < OutRow ? Row : OutRow;
		}
		return true;
	});
	return matches;
}
}


uint32 FindRecordRowsPortable (const SRegistryTables& Tables, FStringView FileMountPath, uint32& OutRow) noexcept
{
	if (FileMountPath.Len() <= registry_detail::FastCaseBytes)
	{
		char folded[registry_detail::FastCaseBytes];
		if ((registry_detail::LowerAscii(FileMountPath, folded) & 0x80u) == 0u)
		{
			// HashPortable of an ASCII text is the hash of these bytes.
			return FindRecordRowsFolded(
				Tables, FStringView(folded, FileMountPath.Len()), hash::HashBytes(folded, FileMountPath.Len()), OutRow);
		}
	}
	return FindRecordRowsPortableHashed(Tables, FileMountPath, HashPortable(FileMountPath), OutRow);
}

uint32 FindRecordRowsPortableHashed (
	const SRegistryTables& Tables,
	FStringView FileMountPath,
	uint64 PortableHash,
	uint32& OutRow) noexcept
{
	if (FileMountPath.Len() <= registry_detail::FastCaseBytes)
	{
		char folded[registry_detail::FastCaseBytes];
		if ((registry_detail::LowerAscii(FileMountPath, folded) & 0x80u) == 0u)
		{
			return FindRecordRowsFolded(Tables, FStringView(folded, FileMountPath.Len()), PortableHash, OutRow);
		}
	}
	OutRow = InvalidRow;
	uint32 matches = 0u;
	Tables.Indices.RecordsByPortablePath.ForEach(PortableHash, [&] (uint32 Row)
	{
		const uint32 file = Tables.Assets.File[Row];
		if (file != InvalidRow && EqualPortable(Tables.Paths.Get(Tables.Files.Path[file]), FileMountPath))
		{
			++matches;
			OutRow = OutRow == InvalidRow || Row < OutRow ? Row : OutRow;
		}
		return true;
	});
	return matches;
}

// Two records with one GUID share their ids: the one of the preferred row (IsPreferredGuidRow) answers.
uint32 FindRecordValueById64 (const SRegistryTables& Tables, uint64 AssetId64) noexcept
{
	uint32 found = InvalidRow;
	uint32 foundOwner = InvalidRow;
	Tables.Indices.RecordsById64.ForEach(MixRegistryKey(AssetId64), [&] (uint32 Value)
	{
		uint32 owner = InvalidRow;
		if ((Value & SubEntryBit) != 0u)
		{
			const uint32 sub = Value & ~SubEntryBit;
			if (Tables.SubEntries.Owner[sub] != InvalidRow && Tables.SubEntries.AssetId64[sub] == AssetId64)
			{
				owner = Tables.SubEntries.Owner[sub];
			}
		}
		else if (Tables.Assets.File[Value] != InvalidRow && Tables.Assets.AssetId64[Value] == AssetId64)
		{
			owner = Value;
		}
		if (owner != InvalidRow && IsPreferredGuidRow(Tables, owner, foundOwner))
		{
			found = Value;
			foundOwner = owner;
		}
		return true;
	});
	return found;
}

uint32 FindSubEntryRow (const SRegistryTables& Tables, uint32 AssetRow, uint64 SubId) noexcept
{
	if (AssetRow >= Tables.Assets.File.Size() || Tables.Assets.File[AssetRow] == InvalidRow || SubId == 0u)
	{
		return InvalidRow;
	}
	// Its own entry, also when a preferred record has the same GUID, and so the same ids (FindRecordValueById64).
	uint32 found = InvalidRow;
	Tables.Indices.RecordsById64.ForEach(
		MixRegistryKey(MakeAssetId64(SAssetId { Tables.Assets.Guid[AssetRow], SubId }).Value), [&] (uint32 Value)
	{
		const uint32 sub = Value & ~SubEntryBit;
		if ((Value & SubEntryBit) != 0u && Tables.SubEntries.Owner[sub] == AssetRow
			&& Tables.SubEntries.SubId[sub] == SubId)
		{
			found = sub;
		}
		return found == InvalidRow;
	});
	return found;
}

uint32 FindSubAssetRow (const SRegistryTables& Tables, uint32 AssetRow, FStringView Label) noexcept
{
	const uint32 count = AssetRow < Tables.Assets.NumSubs.Size() ? Tables.Assets.NumSubs[AssetRow] : 0u;
	if (count == 0u)
	{
		return InvalidRow;
	}
	const uint32 byId = FindSubEntryRow(Tables, AssetRow, MakeSubId(Label));
	if (byId != InvalidRow)
	{
		return byId;
	}
	uint32 folded = InvalidRow;
	uint32 foldedMatches = 0u;
	for (uint32 i = 0u; i < count; ++i)
	{
		const uint32 sub = Tables.Assets.FirstSub[AssetRow] + i;
		const FStringView key = Tables.Names.Get(Tables.SubEntries.Key[sub]);
		if (key == Label)
		{
			return sub;   // a renamed sub-asset: its label, its old label's id
		}
		if (EqualPortable(key, Label))
		{
			folded = sub;
			++foldedMatches;
		}
	}
	return foldedMatches == 1u ? folded : InvalidRow;
}

uint32 FindProblemSubject (const SRegistryTables& Tables, FStringView Subject) noexcept
{
	uint32 found = InvalidRow;
	Tables.Problems.BySubject.ForEach(HashExact(Subject), [&] (uint32 Row)
	{
		if (Tables.Paths.Get(Tables.Problems.Subject[Row]) == Subject)
		{
			found = Row;
			return false;
		}
		return true;
	});
	return found;
}

uint32 FindRecordRowsByFormerPath (
	const SRegistryTables& Tables,
	FStringView FileMountPath,
	uint64 PortableHash,
	uint32& OutRow) noexcept
{
	OutRow = InvalidRow;
	uint32 matches = 0u;
	Tables.Indices.RecordsByFormerPath.ForEach(PortableHash, [&] (uint32 Row)
	{
		const uint32 redirect = Tables.Assets.File[Row] != InvalidRow ? Tables.Assets.Redirect[Row] : InvalidRow;
		if (redirect == InvalidRow)
		{
			return true;
		}
		const SPoolRange range = Tables.Redirects.FormerPaths[redirect];
		for (uint32 i = 0u; i < range.Count; ++i)
		{
			if (EqualPortable(Tables.Paths.Get(Tables.FormerPaths[range.Begin + i]), FileMountPath))
			{
				++matches;
				OutRow = IsPreferredGuidRow(Tables, Row, OutRow) ? Row : OutRow;
				break;
			}
		}
		return true;
	});
	return matches;
}

bool ResolveAlias (const SRegistryTables& Tables, const SAssetId& Id, uint32& OutRow, uint64& OutSub) noexcept
{
	OutRow = InvalidRow;
	OutSub = 0u;
	if (!Id.IsValid())
	{
		return false;
	}
	uint32 exact = InvalidRow;
	uint64 exactSub = 0u;
	uint32 whole = InvalidRow;
	// The id itself (HashAliasKey: by GUID and SubId), then, for an id with a SubId, the whole GUID's aliases ({B, 0}).
	const auto visit = [&] (uint32 Index)
	{
		const SAliasEntry& entry = Tables.AliasEntries[Index];
		if (entry.Record == InvalidRow || Tables.Assets.File[entry.Record] == InvalidRow || entry.Id.Guid != Id.Guid)
		{
			return true;
		}
		if (entry.Id.SubId == Id.SubId && IsPreferredGuidRow(Tables, entry.Record, exact))
		{
			exact = entry.Record;
			exactSub = entry.Id.SubId != 0u ? entry.TargetSub : 0u;
		}
		else if (entry.Id.SubId == 0u && IsPreferredGuidRow(Tables, entry.Record, whole))
		{
			whole = entry.Record;
		}
		return true;
	};
	Tables.Indices.Aliases.ForEach(HashAliasKey(Id), visit);
	if (exact == InvalidRow && Id.SubId != 0u)
	{
		Tables.Indices.Aliases.ForEach(HashGuid(Id.Guid), visit);
	}
	if (exact != InvalidRow)
	{
		OutRow = exact;
		OutSub = exactSub;
		return true;
	}
	if (whole != InvalidRow)
	{
		OutRow = whole;
		OutSub = Id.SubId;
		return true;
	}
	return false;
}

uint64 GetResolvedSub (const SRegistryTables& Tables, const STargetRow& Target) noexcept
{
	if (Target.Kind != ETargetKind::Guid || !Target.bRedirected || Target.State != ETargetState::Resolved
		|| Target.TargetSub == 0u)
	{
		return Target.TargetSub;
	}
	// What the lookup by id gives: the sub-entry an alias of exactly this id names (a renamed sub-asset or row, a line of the id
	// ledger, which may lead to another id under another GUID), or for a consolidated GUID the same one of the record it is now.
	uint32 row = InvalidRow;
	uint64 sub = 0u;
	return ResolveAlias(Tables, SAssetId { Target.Guid, Target.TargetSub }, row, sub) && row == Target.Resolved
		? sub
		: Target.TargetSub;
}

uint32 FindMetaCopyRow (const SRegistryTables& Tables, const SGuid& Guid) noexcept
{
	uint32 found = InvalidRow;
	Tables.Indices.MetaCopiesByGuid.ForEach(HashGuid(Guid), [&] (uint32 Row)
	{
		if (Tables.MetaCopies.Guid[Row] == Guid)
		{
			found = Row;
			return false;
		}
		return true;
	});
	return found;
}


namespace
{
std::atomic<uint64> NextMetaBlockSerial { 1u };

std::shared_ptr<SMetaBlock> NewMetaBlock (uint32 Bytes)
{
	std::shared_ptr<SMetaBlock> block = std::make_shared<SMetaBlock>();
	block->Data.reset(new uint8[Bytes == 0u ? 1u : Bytes]);
	block->Serial = NextMetaBlockSerial.fetch_add(1u, std::memory_order_relaxed);
	return block;
}


// The last block this thread decompressed (ReadMetaBytes), by serial.
struct SMetaBlockCache
{
	uint64 Serial = 0u;
	std::vector<uint8> Raw;
};


thread_local SMetaBlockCache MetaBlockCache;
}


bool ReadMetaBlock (const SMetaBlock& Block, uint32 OpenFill, std::vector<uint8>& Out)
{
	if (!Block.bCompressed)
	{
		Out.assign(Block.Data.get(), Block.Data.get() + (std::min)(OpenFill, Block.RawSize));
		return true;
	}
	std::optional<std::vector<uint8>> raw =
		compression::DecompressZstd(std::span<const uint8>(Block.Data.get(), Block.Size), Block.RawSize);
	if (!raw.has_value())
	{
		Out.clear();
		return false;
	}
	Out = std::move(*raw);
	return true;
}

bool ReadMetaBytes (const SRegistryTables& Tables, const SMetaBytesRef& Ref, std::vector<uint8>& Out)
{
	Out.clear();
	if (Ref.Block >= Tables.MetaBlocks.size())
	{
		return false;
	}
	const SMetaBlock& block = *Tables.MetaBlocks[Ref.Block];
	// Only the last block may be open, and this view knows MetaOpenFill bytes of it.
	const uint32 known =
		block.bCompressed || Ref.Block + 1u < Tables.MetaBlocks.size() ? block.RawSize : Tables.MetaOpenFill;
	if (static_cast<uint64>(Ref.Offset) + Ref.Size > known)
	{
		return false;
	}
	if (!block.bCompressed)
	{
		Out.assign(block.Data.get() + Ref.Offset, block.Data.get() + Ref.Offset + Ref.Size);
		return true;
	}
	SMetaBlockCache& cache = MetaBlockCache;
	if (cache.Serial != block.Serial)
	{
		cache.Serial = 0u;
		if (!ReadMetaBlock(block, 0u, cache.Raw))
		{
			return false;
		}
		cache.Serial = block.Serial;
	}
	Out.assign(cache.Raw.begin() + Ref.Offset, cache.Raw.begin() + Ref.Offset + Ref.Size);
	return true;
}

std::shared_ptr<const SMetaBlock> MakeMetaBlock (std::span<const uint8> Raw)
{
	const std::vector<uint8> frame = compression::CompressZstd(Raw);
	std::shared_ptr<SMetaBlock> block = NewMetaBlock(static_cast<uint32>(frame.size()));
	std::memcpy(block->Data.get(), frame.data(), frame.size());
	block->Size = static_cast<uint32>(frame.size());
	block->RawSize = static_cast<uint32>(Raw.size());
	block->bCompressed = true;
	return block;
}

std::shared_ptr<const SMetaBlock> MakeMetaBlockFromFrame (std::span<const uint8> Frame, uint32 RawSize)
{
	std::shared_ptr<SMetaBlock> block = NewMetaBlock(static_cast<uint32>(Frame.size()));
	if (!Frame.empty())
	{
		std::memcpy(block->Data.get(), Frame.data(), Frame.size());
	}
	block->Size = static_cast<uint32>(Frame.size());
	block->RawSize = RawSize;
	block->bCompressed = true;
	return block;
}

std::shared_ptr<const SMetaBlock> MakeOpenMetaBlock (uint32 Capacity)
{
	std::shared_ptr<SMetaBlock> block = NewMetaBlock(Capacity);
	block->RawSize = Capacity;
	return block;
}

uint32 FindTombstoneRow (const SRegistryTables& Tables, const SGuid& Guid) noexcept
{
	uint32 found = InvalidRow;
	Tables.Indices.TombstonesByGuid.ForEach(HashGuid(Guid), [&] (uint32 Row)
	{
		if (Tables.Tombstones.Guid[Row] == Guid)
		{
			found = Row;
			return false;
		}
		return true;
	});
	return found;
}

bool SplitPrimaryText (FStringView Text, FStringView& OutAlias, FStringView& OutName, FStringView& OutRow) noexcept
{
	const uint32 colon = Text.Find(':');
	if (colon == FStringView::NotFound || colon == 0u)
	{
		return false;
	}
	OutAlias = Text.Left(colon);
	FStringView rest = Text.RightChop(colon + 1u);
	OutRow = FStringView();
	for (uint32 i = rest.Len(); i > 0u; --i)
	{
		if (rest[i - 1u] == '#')
		{
			OutRow = rest.RightChop(i);
			rest = rest.Left(i - 1u);
			if (OutRow.IsEmpty())
			{
				return false;
			}
			break;
		}
	}
	OutName = rest;
	return !OutName.IsEmpty();
}

FStringView GetPrimaryAlias (EAssetTypeIndex AssetType, reflect::TypeId Type) noexcept
{
	const FStringView alias = CAssetTypeRegistry::Get().Get(AssetType).PrimaryAlias;
	if (!alias.IsEmpty())
	{
		return alias;
	}
	const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(Type);
	return info != nullptr && !info->bRefused ? info->PrimaryAlias : FStringView();
}

uint32 FindPrimaryRows (const SRegistryTables& Tables, FStringView Alias, FStringView Name, uint32& OutRow) noexcept
{
	OutRow = InvalidRow;
	uint32 count = 0u;
	uint32 firstEntry = InvalidRow;
	const SPrimaryTable& primaries = Tables.Primaries;
	Tables.Indices.PrimaryByName.ForEach(HashPrimaryKey(Alias, Name), [&] (uint32 Entry)
	{
		const uint32 record = primaries.Record[Entry];
		if (record != InvalidRow && EqualPortable(Tables.Names.Get(primaries.Name[Entry]), Name)
			&& EqualPortable(Tables.Names.Get(primaries.Alias[Entry]), Alias))
		{
			++count;
			if (Entry < firstEntry)
			{
				firstEntry = Entry;
				OutRow = record;
			}
		}
		return true;
	});
	return count;
}

uint32 FindPrimaryEntry (const SRegistryTables& Tables, uint32 AssetRow) noexcept
{
	uint32 found = InvalidRow;
	Tables.Indices.PrimaryByRecord.ForEach(MixRegistryKey(AssetRow), [&] (uint32 Entry)
	{
		if (Tables.Primaries.Record[Entry] == AssetRow)
		{
			found = Entry;
			return false;
		}
		return true;
	});
	return found;
}

SPrimaryNameMatch ResolvePrimaryName (const SRegistryTables& Tables, FStringView Alias, FStringView Name) noexcept
{
	SPrimaryNameMatch match;
	uint32 live = InvalidRow;
	match.LiveCount = FindPrimaryRows(Tables, Alias, Name, live);
	const SFormerNameTable& former = Tables.FormerPrimaries;
	uint32 claimant = InvalidRow;
	if (former.Live != 0u)
	{
		// A record claims a name once at most (one entry per distinct name), so the entries count the records.
		Tables.Indices.FormerNamesByName.ForEach(HashPrimaryKey(Alias, Name), [&] (uint32 Entry)
		{
			const uint32 record = former.Record[Entry];
			if (record != InvalidRow && EqualPortable(Tables.Names.Get(former.Name[Entry]), Name)
				&& EqualPortable(Tables.Names.Get(former.Alias[Entry]), Alias))
			{
				// What a meta says now wins over the ledger, which is history, as it does for the ids (BindLedgerGroup).
				const EFormerNameSource source = former.Source[Entry];
				if (match.FormerCount != 0u && source != match.Source)
				{
					if (source == EFormerNameSource::Ledger)
					{
						return true;
					}
					match.FormerCount = 0u;
				}
				++match.FormerCount;
				claimant = record;
				match.Source = source;
			}
			return true;
		});
	}
	if (match.LiveCount != 0u)
	{
		match.Row = match.LiveCount == 1u ? live : InvalidRow;   // a live name beats every former one, a duplicate too
	}
	else if (match.FormerCount == 1u)
	{
		match.Row = claimant;
		match.bFormer = true;
	}
	return match;
}

uint64 MakeRowId (FStringView Key) noexcept
{
	constexpr uint32 BufferBytes = 256u;
	if (Key.Len() + 4u <= BufferBytes)
	{
		char buffer[BufferBytes];
		std::memcpy(buffer, "row:", 4u);
		std::memcpy(buffer + 4u, Key.GetData(), Key.Len());
		return MakeSubId(FStringView(buffer, Key.Len() + 4u));
	}
	FString text("row:");
	text += Key;
	return MakeSubId(text.View());
}

bool IsUnderivedRow (FStringView Label, uint64 SubId) noexcept
{
	return !Label.IsEmpty() && !Label.Contains(':') && SubId != MakeRowId(Label);
}

uint32 FindTableRow (const SRegistryTables& Tables, uint32 TableRow, FStringView Key) noexcept
{
	if (TableRow >= Tables.Assets.File.Size() || Tables.Assets.File[TableRow] == InvalidRow || Key.IsEmpty()
		|| Key.Contains(':'))
	{
		return InvalidRow;
	}
	const SSubEntryTable& subs = Tables.SubEntries;
	const uint64 rowId = MakeRowId(Key);
	const uint32 derived = FindSubEntryRow(Tables, TableRow, rowId);
	if (derived != InvalidRow && Tables.Names.Get(subs.Key[derived]) == Key)
	{
		return derived;
	}
	// A pinned row (its SubId is its $id) or a renamed one (its old id): the side index of rows whose key is not their id.
	uint32 found = InvalidRow;
	Tables.Indices.UnderivedRowsByKey.ForEach(HashRowKey(TableRow, rowId), [&] (uint32 Sub)
	{
		if (subs.Owner[Sub] == TableRow && Tables.Names.Get(subs.Key[Sub]) == Key)
		{
			found = Sub;
			return false;
		}
		return true;
	});
	return found;
}

SPoolRange GetBundleRows (const SRegistryTables& Tables, uint32 AssetRow) noexcept
{
	const uint32 redirect = Tables.Assets.Redirect[AssetRow];
	const SPoolRange rows = redirect != InvalidRow ? Tables.Redirects.Bundles[redirect] : SPoolRange {};
	return rows.Count != 0u
			&& !GetPrimaryAlias(Tables.Assets.AssetType[AssetRow], Tables.Assets.Type[AssetRow]).IsEmpty()
		? rows
		: SPoolRange {};
}

uint32 FindTableRowRedirected (
	const SRegistryTables& Tables,
	uint32 TableRow,
	FStringView Key,
	bool& bOutRedirected) noexcept
{
	bOutRedirected = false;
	const uint32 exact = FindTableRow(Tables, TableRow, Key);
	if (exact != InvalidRow || TableRow >= Tables.Assets.File.Size() || Tables.Assets.File[TableRow] == InvalidRow
		|| Key.IsEmpty() || Key.Contains(':'))
	{
		return exact;
	}
	const uint32 pinned = FindSubEntryRow(Tables, TableRow, MakeRowId(Key));
	if (pinned == InvalidRow || Tables.Names.Get(Tables.SubEntries.Key[pinned]).Contains(':'))
	{
		return InvalidRow;
	}
	bOutRedirected = true;
	return pinned;
}

uint32 GetRowReferrerCount (const SRegistryTables& Tables, uint32 TableRow, uint64 RowId) noexcept
{
	uint32 count = 0u;
	Tables.Indices.RowReferrersByRow.ForEach(HashRowKey(TableRow, RowId), [&] (uint32 Entry)
	{
		if (Tables.RowReferrers.Table[Entry] == TableRow && Tables.RowReferrers.RowId[Entry] == RowId)
		{
			count = Tables.RowReferrers.Count[Entry];
			return false;
		}
		return true;
	});
	return count;
}

uint32 FindImageFileTarget (const SRegistryTables& Tables, uint32 SubRow) noexcept
{
	const uint32 owner = Tables.SubEntries.Owner[SubRow];
	if (owner == InvalidRow || Tables.Assets.AssetType[owner] != EAssetTypeIndex::Model
		|| !Tables.Names.Get(Tables.SubEntries.Key[SubRow]).StartsWith("image:"))
	{
		return InvalidRow;
	}
	uint32 target = InvalidRow;
	ForEachLiveEdge(Tables, owner, [&] (uint32 Edge)
	{
		const SEdgeRow& edge = GetEdgeRow(Tables, Edge);
		if (target == InvalidRow && GetEdgeSourceSub(Tables, owner, edge) == SubRow
			&& HasAllFlags(edge.Flags, EDepFlags::Build | EDepFlags::Path))
		{
			target = edge.Target;
		}
	});
	return target;
}

bool IsEdgeLive (const SRegistryTables& Tables, uint32 Source, uint32 Edge) noexcept
{
	const SAssetsTable& assets = Tables.Assets;
	if (Source >= assets.File.Size() || assets.File[Source] == InvalidRow)
	{
		return false;
	}
	if ((Edge & OverflowEdgeBit) != 0u)
	{
		const uint32 index = Edge & ~OverflowEdgeBit;
		const SPoolRange range = assets.OverflowEdges[Source];
		return index >= range.Begin && index < range.Begin + range.Count;
	}
	const SPoolRange range = assets.BaseEdges[Source];
	return !assets.BaseEdgesMasked.Test(Source) && Edge >= range.Begin && Edge < range.Begin + range.Count;
}

const SEdgeRow& GetEdgeRow (const SRegistryTables& Tables, uint32 Edge) noexcept
{
	return (Edge & OverflowEdgeBit) != 0u
		? Tables.Graph.OverflowEdges[Edge & ~OverflowEdgeBit]
		: Tables.Graph.BaseEdges[Edge];
}

SRegistryMemoryStats ComputeMemoryStats (const SRegistryTables& Tables)
{
	SRegistryMemoryStats stats;
	const SFilesTable& files = Tables.Files;
	stats.Files = files.Folder.GetResidentBytes() + files.LeafName.GetResidentBytes() + files.Path.GetResidentBytes()
		+ files.FoldedPath.GetResidentBytes() + files.Mount.GetResidentBytes() + files.Size.GetResidentBytes()
		+ files.MTime.GetResidentBytes() + files.Identity.GetResidentBytes() + files.ContentHash.GetResidentBytes()
		+ files.MetaHash.GetResidentBytes() + files.Class.GetResidentBytes() + files.BaseClass.GetResidentBytes()
		+ files.MetaState.GetResidentBytes() + files.Record.GetResidentBytes() + files.PathRank.GetResidentBytes();
	const SFoldersTable& folders = Tables.Folders;
	stats.Folders = folders.Parent.GetResidentBytes() + folders.Name.GetResidentBytes()
		+ folders.PreorderBegin.GetResidentBytes() + folders.PreorderEnd.GetResidentBytes()
		+ folders.RuleFile.GetResidentBytes() + folders.Path.GetResidentBytes() + folders.Mount.GetResidentBytes();
	stats.RuleFiles = Tables.RuleFiles.Mount.GetResidentBytes() + Tables.RuleFiles.Folder.GetResidentBytes()
		+ Tables.RuleFiles.RulesHash.GetResidentBytes();
	const SAssetsTable& assets = Tables.Assets;
	stats.Assets = assets.Guid.GetResidentBytes() + assets.AssetId64.GetResidentBytes() + assets.File.GetResidentBytes()
		+ assets.Type.GetResidentBytes() + assets.AssetType.GetResidentBytes() + assets.Importer.GetResidentBytes()
		+ assets.Flags.GetResidentBytes() + assets.CookRule.GetResidentBytes() + assets.Chunk.GetResidentBytes()
		+ assets.PrimaryName.GetResidentBytes() + assets.Labels.GetResidentBytes() + assets.FirstSub.GetResidentBytes()
		+ assets.NumSubs.GetResidentBytes() + assets.TypeRow.GetResidentBytes() + assets.ImportStatus.GetResidentBytes()
		+ assets.Problems.GetResidentBytes() + assets.AnalyzeStamp.GetResidentBytes() + assets.Name.GetResidentBytes()
		+ assets.ChangedRevision.GetResidentBytes() + assets.Companions.GetResidentBytes()
		+ assets.BaseEdges.GetResidentBytes() + assets.BaseEdgesMasked.GetResidentBytes()
		+ assets.OverflowEdges.GetResidentBytes() + assets.Redirect.GetResidentBytes()
		+ assets.RowType.GetResidentBytes();
	stats.Identity = Tables.AliasEntries.GetResidentBytes() + Tables.FormerPaths.GetResidentBytes()
		+ Tables.FormerNames.GetResidentBytes() + Tables.Bundles.GetResidentBytes()
		+ Tables.Redirects.Aliases.GetResidentBytes() + Tables.Redirects.FormerPaths.GetResidentBytes()
		+ Tables.Redirects.FormerNames.GetResidentBytes() + Tables.Redirects.Bundles.GetResidentBytes()
		+ Tables.MetaCopies.Guid.GetResidentBytes() + Tables.MetaCopies.Hash.GetResidentBytes()
		+ Tables.MetaCopies.Bytes.GetResidentBytes() + Tables.MetaCopies.SourcePath.GetResidentBytes()
		+ Tables.MetaBlocks.capacity() * sizeof(std::shared_ptr<const SMetaBlock>)
		+ Tables.Tombstones.Guid.GetResidentBytes() + Tables.Tombstones.LastPath.GetResidentBytes()
		+ Tables.Tombstones.Hash.GetResidentBytes() + Tables.Tombstones.Identity.GetResidentBytes()
		+ Tables.Tombstones.RemovedFileTime.GetResidentBytes();
	for (const std::shared_ptr<const SMetaBlock>& block : Tables.MetaBlocks)
	{
		stats.Identity += GetMetaBlockResidentBytes(*block);
	}
	const SSubEntryTable& subs = Tables.SubEntries;
	stats.SubEntries = subs.Owner.GetResidentBytes() + subs.SubId.GetResidentBytes() + subs.Key.GetResidentBytes()
		+ subs.Type.GetResidentBytes() + subs.Flags.GetResidentBytes() + subs.TypeRow.GetResidentBytes()
		+ subs.AssetId64.GetResidentBytes() + subs.LabelRank.GetResidentBytes();
	for (const CTypeTable& table : Tables.Types)
	{
		stats.TypeTables += table.Records.GetResidentBytes() + table.Dead.GetResidentBytes();
		for (const STagColumn& column : table.Columns)
		{
			stats.TypeTables += column.Values.GetResidentBytes() + column.PresentBits.GetResidentBytes()
				+ column.MultiRanges.GetResidentBytes() + column.Multi.GetResidentBytes();
		}
	}
	const SGraphTables& graph = Tables.Graph;
	stats.Graph = graph.BaseEdges.GetResidentBytes() + graph.OverflowEdges.GetResidentBytes()
		+ graph.Targets.GetResidentBytes() + graph.BaseReverse.GetResidentBytes()
		+ graph.BaseReverseEdges.GetResidentBytes() + graph.OverflowReverseHead.GetResidentBytes()
		+ graph.OverflowReverseEdges.GetResidentBytes() + graph.TargetsByKey.GetResidentBytes()
		+ graph.TargetsByResolved.GetResidentBytes();
	stats.Names = Tables.Names.GetResidentBytes();
	stats.Strings = Tables.Strings.GetResidentBytes() + Tables.Paths.GetResidentBytes();
	stats.Labels = Tables.Labels.GetResidentBytes() + Tables.Companions.GetResidentBytes();
	stats.Problems = Tables.Problems.Subject.GetResidentBytes() + Tables.Problems.BySubject.GetResidentBytes();
	for (const CPagedColumn<FProblemList>& lists : Tables.Problems.Lists)
	{
		stats.Problems += lists.GetResidentBytes();
		for (uint32 page = 0u; page < lists.GetPageCount(); ++page)
		{
			for (const FProblemList& list : lists.GetPage(page))
			{
				if (list != nullptr)
				{
					stats.Problems += sizeof(std::vector<SDiagnostic>) + list->capacity() * sizeof(SDiagnostic);
				}
			}
		}
	}
	const SRegistryIndices& indices = Tables.Indices;
	stats.Indices = indices.FilesByPath.GetResidentBytes() + indices.FilesByPortablePath.GetResidentBytes()
		+ indices.FoldersByPath.GetResidentBytes() + indices.FoldersByPortablePath.GetResidentBytes()
		+ indices.RecordsByPortablePath.GetResidentBytes() + indices.RecordsByGuid.GetResidentBytes()
		+ indices.RecordsById64.GetResidentBytes() + indices.Aliases.GetResidentBytes()
		+ indices.RecordsByFormerPath.GetResidentBytes() + indices.MetaCopiesByGuid.GetResidentBytes()
		+ indices.TombstonesByGuid.GetResidentBytes() + indices.PrimaryByName.GetResidentBytes()
		+ indices.PrimaryByRecord.GetResidentBytes() + indices.RowReferrersByRow.GetResidentBytes()
		+ indices.UnderivedRowsByKey.GetResidentBytes() + indices.FormerNamesByName.GetResidentBytes()
		+ indices.FormerNamesByRecord.GetResidentBytes() + Tables.FormerPrimaries.Record.GetResidentBytes()
		+ Tables.FormerPrimaries.Alias.GetResidentBytes() + Tables.FormerPrimaries.Name.GetResidentBytes()
		+ Tables.FormerPrimaries.Source.GetResidentBytes() + Tables.Primaries.Record.GetResidentBytes()
		+ Tables.Primaries.Alias.GetResidentBytes() + Tables.Primaries.Name.GetResidentBytes()
		+ Tables.RowReferrers.Table.GetResidentBytes() + Tables.RowReferrers.RowId.GetResidentBytes()
		+ Tables.RowReferrers.Count.GetResidentBytes();
	stats.Total = stats.Files + stats.Folders + stats.RuleFiles + stats.Assets + stats.SubEntries + stats.TypeTables
		+ stats.Graph + stats.Names + stats.Strings + stats.Labels + stats.Problems + stats.Identity + stats.Indices;
	return stats;
}


// ---------------- CRegistryView ----------------


namespace
{
STagValue DecodeTag (const SRegistryTables& Tables, ETagType Type, uint64 Bits)
{
	switch (Type)
	{
		case ETagType::Name: return STagValue::FromName(Tables.Names.Get(static_cast<uint32>(Bits)));
		case ETagType::String: return STagValue::FromString(Tables.Strings.Get(static_cast<uint32>(Bits)));
		default:
		{
			STagValue value;
			value.Type = Type;
			value.Bits = Bits;
			return value;
		}
	}
}

bool MatchesFlags (EDepFlags Flags, EDepFlags Require, EDepFlags Exclude) noexcept
{
	return HasAllFlags(Flags, Require) && !HasAnyFlags(Flags, Exclude);
}
}


CRegistryView::CRegistryView ()
{
	Tables.Mounts = std::make_shared<const std::vector<SMountRow>>();
	Tables.Importers = std::make_shared<const std::vector<FString>>();
}

CRegistryView::CRegistryView (const CRegistryView&) = default;
CRegistryView& CRegistryView::operator= (const CRegistryView&) = default;
CRegistryView::~CRegistryView () = default;

uint64 CRegistryView::GetRevision () const noexcept
{
	return Tables.Revision;
}

bool CRegistryView::IsValid (SRecordId Record) const noexcept
{
	if (!Record.IsValid() || Record.Revision != static_cast<uint32>(Tables.Revision))
	{
		return false;
	}
	if (Record.IsSubEntry())
	{
		const uint32 sub = Record.Value & ~SubEntryBit;
		return sub < Tables.SubEntries.Owner.Size() && Tables.SubEntries.Owner[sub] != InvalidRow;
	}
	return Record.Value < Tables.Assets.File.Size() && Tables.Assets.File[Record.Value] != InvalidRow;
}

bool CRegistryView::IsOfType (SRecordId Record, FStringView TypeName) const noexcept
{
	if (!IsValid(Record))
	{
		return false;
	}
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	const reflect::TypeId wanted = types.Find(TypeName).Type;
	if (wanted == reflect::InvalidTypeId)
	{
		return false;
	}
	reflect::TypeId type =
		Record.IsSubEntry() ? Tables.SubEntries.Type[Record.Value & ~SubEntryBit] : Tables.Assets.Type[Record.Value];
	// The type, then its base chain, bounded against a cycle.
	for (uint32 depth = 0u; type != reflect::InvalidTypeId && depth < reflect::CTypeRegistry::MaxTypes; ++depth)
	{
		if (type == wanted)
		{
			return true;
		}
		const reflect::STypeInfo* info = types.Get(type);
		type = info != nullptr ? info->Base : reflect::InvalidTypeId;
	}
	return false;
}

EExists CRegistryView::Exists (const SAssetId& Id) const
{
	return Find(Id).has_value() ? EExists::Yes : EExists::No;
}

std::optional<SRecordId> CRegistryView::Find (const SAssetId& Id, bool* bOutRedirected) const
{
	if (bOutRedirected != nullptr)
	{
		*bOutRedirected = false;
	}
	if (!Id.IsValid())
	{
		return std::nullopt;
	}
	if (std::optional<SRecordId> canonical = FindCanonical(Id))
	{
		return canonical;
	}
	// The alias index (§5.2): a consolidated GUID, a renamed sub-asset's new label. The entries of an asset that is there are its
	// own (FindReferencedValue): an alias that leads to another one's answers for none it lacks.
	uint32 row = InvalidRow;
	uint64 sub = 0u;
	if (!ResolveAlias(Tables, Id, row, sub))
	{
		return std::nullopt;
	}
	if (const std::optional<SRecordId> holder = FindCanonical(SAssetId { Id.Guid, 0u });
		holder.has_value() && holder->Value != row)
	{
		return std::nullopt;
	}
	if (bOutRedirected != nullptr)
	{
		*bOutRedirected = true;
	}
	if (sub == 0u)
	{
		return MakeRecordId(row);
	}
	const uint32 subRow = FindSubEntryRow(Tables, row, sub);
	return subRow != InvalidRow ? std::optional<SRecordId>(MakeRecordId(SubEntryBit | subRow)) : std::nullopt;
}

std::optional<SRecordId> CRegistryView::FindCanonical (const SAssetId& Id) const
{
	if (Id.SubId == 0u)
	{
		uint32 found = InvalidRow;
		Tables.Indices.RecordsByGuid.ForEach(HashGuid(Id.Guid), [&] (uint32 Row)
		{
			if (Tables.Assets.File[Row] != InvalidRow && Tables.Assets.Guid[Row] == Id.Guid
				&& IsPreferredGuidRow(Tables, Row, found))
			{
				found = Row;
			}
			return true;
		});
		if (found != InvalidRow)
		{
			return MakeRecordId(found);
		}
	}
	else
	{
		const uint32 value = FindRecordValueById64(Tables, MakeAssetId64(Id).Value);
		if (value != InvalidRow && (value & SubEntryBit) != 0u)
		{
			const uint32 sub = value & ~SubEntryBit;
			const uint32 owner = Tables.SubEntries.Owner[sub];
			if (Tables.SubEntries.SubId[sub] == Id.SubId && Tables.Assets.Guid[owner] == Id.Guid)
			{
				return MakeRecordId(value);
			}
		}
	}
	return std::nullopt;
}

std::optional<SRecordId> CRegistryView::Find (SAssetId64 Id) const
{
	if (!Id.IsValid())
	{
		return std::nullopt;
	}
	const uint32 value = FindRecordValueById64(Tables, Id.Value);
	return value != InvalidRow ? std::optional<SRecordId>(MakeRecordId(value)) : std::nullopt;
}

std::optional<SRecordId> CRegistryView::FindByPath (
	FStringView MountPath,
	SDiagnostic* OutError,
	SDiagnostic* OutNotice) const
{
	// The splits, in the order they are tried: the whole text, then before each '#' from the last to the first (one
	// at offset 0 names no file). Found as they are tried: a lookup allocates nothing.
	const auto previousSplit = [&] (uint32 Split)
	{
		for (uint32 i = Split; i > 1u; --i)
		{
			if (MountPath[i - 1u] == '#')
			{
				return i - 1u;
			}
		}
		return InvalidRow;
	};
	const auto notice = [&] (uint32 Row, FStringView FilePart, bool bFormer)
	{
		if (OutNotice == nullptr)
		{
			return;
		}
		const FStringView onDisk = Tables.Paths.Get(Tables.Files.Path[Tables.Assets.File[Row]]);
		if (!bFormer && onDisk == FilePart)
		{
			return;
		}
		*OutNotice = SDiagnostic {};
		OutNotice->Severity = ESeverity::Info;
		OutNotice->Code = Ref006;
		OutNotice->Subject = FString(onDisk);
		OutNotice->Message = bFormer
			? FString::Format("'{}' is a former path of '{}' (FormerPaths)", FilePart, onDisk)
			: FString::Format("'{}' is spelled '{}' on disk", FilePart, onDisk);
	};
	if (OutNotice != nullptr)
	{
		*OutNotice = SDiagnostic {};
	}
	// Every spelling of a current path first, then the records' FormerPaths (a file now at an old path takes it over).
	for (const bool bFormer : { false, true })
	{
		if (bFormer && Tables.Indices.RecordsByFormerPath.GetCount() == 0u)
		{
			break;
		}
		for (uint32 split = MountPath.Len(); split != InvalidRow; split = previousSplit(split))
		{
			const FStringView filePart = MountPath.Left(split);
			uint32 row = InvalidRow;
			const uint32 matches = bFormer
				? FindRecordRowsByFormerPath(Tables, filePart, HashPortable(filePart), row)
				: FindRecordRowsPortable(Tables, filePart, row);
			if (matches == 0u)
			{
				continue;
			}
			if (matches > 1u && !bFormer)
			{
				if (OutError != nullptr)
				{
					*OutError = SDiagnostic {};
					OutError->Severity = ESeverity::Error;
					OutError->Code = Path001;
					OutError->Subject = FString(filePart);
					OutError->Message =
						FString::Format("'{}' matches {} files that differ only in case", filePart, matches);
				}
				return std::nullopt;
			}
			notice(row, filePart, bFormer);
			const std::optional<FStringView> label = split == MountPath.Len()
				? std::optional<FStringView>()
				: std::optional<FStringView>(MountPath.RightChop(split + 1u));
			bool bFormerKey = false;
			const std::optional<SRecordId> record = FindInRecord(row, label, bFormerKey);
			if (bFormerKey && OutNotice != nullptr && OutNotice->Code == 0u)
			{
				const FStringView key = Tables.Names.Get(Tables.SubEntries.Key[record->Value & ~SubEntryBit]);
				OutNotice->Severity = ESeverity::Info;
				OutNotice->Code = Ref006;
				OutNotice->Subject = FString(Tables.Paths.Get(Tables.Files.Path[Tables.Assets.File[row]]));
				OutNotice->Message = FString::Format("'{}' is a former key of the row '{}'", *label, key);
			}
			else if (OutNotice != nullptr && OutNotice->Code == 0u && record && label
				&& IsLabelRespelled(Tables, record->Value & ~SubEntryBit, *label))
			{
				OutNotice->Severity = ESeverity::Info;
				OutNotice->Code = Ref006;
				OutNotice->Subject = FString(Tables.Paths.Get(Tables.Files.Path[Tables.Assets.File[row]]));
				OutNotice->Message = FString::Format(
					"'{}' is spelled '{}' in the file", *label,
					Tables.Names.Get(Tables.SubEntries.Key[record->Value & ~SubEntryBit]));
			}
			return record;
		}
	}
	return std::nullopt;
}

// The record of an ASSETS row (no label), or its sub-entry of that label: a row's key (no ':') byte for byte through
// FindTableRow, else the row that had the key before a rename (FindTableRowRedirected, bOutFormerKey), as "DataTable:T#Row"
// and a package resolve it; an imported sub-asset's label through FindSubAssetRow, as an edge's target does.
std::optional<SRecordId> CRegistryView::FindInRecord (
	uint32 Row,
	std::optional<FStringView> Label,
	bool& bOutFormerKey) const
{
	bOutFormerKey = false;
	if (!Label.has_value())
	{
		return MakeRecordId(Row);
	}
	const FStringView label = *Label;
	if (!label.Contains(':'))
	{
		const uint32 row = FindTableRowRedirected(Tables, Row, label, bOutFormerKey);
		return row != InvalidRow ? std::optional<SRecordId>(MakeRecordId(SubEntryBit | row)) : std::nullopt;
	}
	const uint32 sub = FindSubAssetRow(Tables, Row, label);
	return sub != InvalidRow ? std::optional<SRecordId>(MakeRecordId(SubEntryBit | sub)) : std::nullopt;
}

bool CRegistryView::GetRecord (SRecordId Record, SAssetData& Out) const
{
	if (!IsValid(Record))
	{
		return false;
	}
	const SAssetsTable& assets = Tables.Assets;
	Out = SAssetData {};
	Out.Record = Record;
	if (Record.IsSubEntry())
	{
		const uint32 sub = Record.Value & ~SubEntryBit;
		const SSubEntryTable& subs = Tables.SubEntries;
		const uint32 owner = subs.Owner[sub];
		const FStringView label = Tables.Names.Get(subs.Key[sub]);
		Out.Id = SAssetId { assets.Guid[owner], subs.SubId[sub] };
		Out.Id64 = SAssetId64 { subs.AssetId64[sub] };
		Out.Type = subs.Type[sub];
		Out.AssetType = GetDefaultAssetType(subs.Type[sub]);
		Out.Flags = subs.Flags[sub];
		Out.MountPath = FString(Tables.Paths.Get(Tables.Files.Path[assets.File[owner]]));
		Out.MountPath += '#';
		Out.MountPath += label;
		Out.Name = FString(label);
		Out.Revision = assets.ChangedRevision[owner];
		return true;
	}
	const uint32 row = Record.Value;
	Out.Id = SAssetId { assets.Guid[row], 0u };
	Out.Id64 = SAssetId64 { assets.AssetId64[row] };
	Out.Type = assets.Type[row];
	Out.AssetType = assets.AssetType[row];
	Out.Flags = assets.Flags[row];
	Out.MountPath = FString(Tables.Paths.Get(Tables.Files.Path[assets.File[row]]));
	Out.Name = FString(Tables.Names.Get(assets.Name[row]));
	Out.Revision = assets.ChangedRevision[row];
	return true;
}

std::optional<SRecordId> CRegistryView::FindPrimary (FStringView Alias, FStringView Name) const
{
	return FindPrimary(Alias, Name, nullptr);
}

std::optional<SRecordId> CRegistryView::FindPrimary (FStringView Alias, FStringView Name, SDiagnostic* OutNotice) const
{
	if (OutNotice != nullptr)
	{
		*OutNotice = SDiagnostic {};
	}
	const SPrimaryNameMatch match = ResolvePrimaryName(Tables, Alias, Name);
	if (match.Row == InvalidRow)
	{
		return std::nullopt;
	}
	if (match.bFormer && OutNotice != nullptr)
	{
		OutNotice->Severity = ESeverity::Info;
		OutNotice->Code = Ref006;
		OutNotice->Subject = FString(Tables.Paths.Get(Tables.Files.Path[Tables.Assets.File[match.Row]]));
		OutNotice->Message = FString::Format(
			"'{}:{}' is a former name of '{}:{}' ({})", Alias, Name, Alias,
			Tables.Names.Get(GetPrimaryNameId(Tables, match.Row)), DescribeFormerNameSource(match.Source));
	}
	return MakeRecordId(match.Row);
}

std::optional<SRecordId> CRegistryView::FindPrimaryText (FStringView Text) const
{
	FStringView alias;
	FStringView name;
	FStringView rowKey;
	if (!SplitPrimaryText(Text, alias, name, rowKey))
	{
		return std::nullopt;
	}
	const std::optional<SRecordId> primary = FindPrimary(alias, name);
	return primary && !rowKey.IsEmpty() ? FindRowRedirected(*primary, rowKey) : primary;
}

std::optional<SRecordId> CRegistryView::FindRow (const SAssetId& Table, FStringView RowKey) const
{
	const std::optional<SRecordId> table = Find(SAssetId { Table.Guid, 0u });
	return table ? FindRow(*table, RowKey) : std::nullopt;
}

std::optional<SRecordId> CRegistryView::FindRow (const SAssetId& Table, uint64 RowId) const
{
	const std::optional<SRecordId> table = Find(SAssetId { Table.Guid, 0u });
	return table ? FindRow(*table, RowId) : std::nullopt;
}

std::optional<SRecordId> CRegistryView::FindRow (SRecordId Table, FStringView RowKey) const
{
	if (!IsValid(Table) || Table.IsSubEntry())
	{
		return std::nullopt;
	}
	const uint32 sub = FindTableRow(Tables, Table.Value, RowKey);
	return sub != InvalidRow ? std::optional<SRecordId>(MakeRecordId(SubEntryBit | sub)) : std::nullopt;
}

std::optional<SRecordId> CRegistryView::FindRow (SRecordId Table, uint64 RowId) const
{
	if (!IsValid(Table) || Table.IsSubEntry())
	{
		return std::nullopt;
	}
	const uint32 sub = FindSubEntryRow(Tables, Table.Value, RowId);
	return sub != InvalidRow && !Tables.Names.Get(Tables.SubEntries.Key[sub]).Contains(':')
		? std::optional<SRecordId>(MakeRecordId(SubEntryBit | sub))
		: std::nullopt;
}

std::optional<SRecordId> CRegistryView::FindRowRedirected (
	SRecordId Table,
	FStringView RowKey,
	bool* bOutRedirected) const
{
	bool bRedirected = false;
	const uint32 sub = IsValid(Table) && !Table.IsSubEntry()
		? FindTableRowRedirected(Tables, Table.Value, RowKey, bRedirected)
		: InvalidRow;
	if (bOutRedirected != nullptr)
	{
		*bOutRedirected = bRedirected;
	}
	return sub != InvalidRow ? std::optional<SRecordId>(MakeRecordId(SubEntryBit | sub)) : std::nullopt;
}

reflect::TypeId CRegistryView::GetRowType (SRecordId Table) const noexcept
{
	return IsValid(Table) && !Table.IsSubEntry() ? Tables.Assets.RowType[Table.Value] : reflect::InvalidTypeId;
}

uint32 CRegistryView::GetRowReferrerCount (SRecordId Row) const noexcept
{
	if (!IsValid(Row) || !Row.IsSubEntry())
	{
		return 0u;
	}
	const uint32 sub = Row.Value & ~SubEntryBit;
	return assets::GetRowReferrerCount(Tables, Tables.SubEntries.Owner[sub], Tables.SubEntries.SubId[sub]);
}

uint32 CRegistryView::GetRowReferrerCount (SRecordId Table, uint64 RowId) const noexcept
{
	return IsValid(Table) && !Table.IsSubEntry() ? assets::GetRowReferrerCount(Tables, Table.Value, RowId) : 0u;
}

void CRegistryView::ForEachSubEntry (SRecordId Record, TFunctionRef<void(SRecordId)> Visit) const
{
	if (!IsValid(Record) || Record.IsSubEntry())
	{
		return;
	}
	const uint32 first = Tables.Assets.FirstSub[Record.Value];
	const uint32 count = Tables.Assets.NumSubs[Record.Value];
	for (uint32 i = 0u; i < count; ++i)
	{
		Visit(MakeRecordId(SubEntryBit | (first + i)));
	}
}

SRecordId CRegistryView::GetOwner (SRecordId Record) const noexcept
{
	if (!IsValid(Record))
	{
		return SRecordId {};
	}
	return Record.IsSubEntry() ? MakeRecordId(Tables.SubEntries.Owner[Record.Value & ~SubEntryBit]) : Record;
}


namespace
{
// The type table row of a record: false for an invalid record.
bool GetTypeRow (const SRegistryTables& Tables, SRecordId Record, reflect::TypeId& OutType, uint32& OutRow) noexcept
{
	if (Record.IsSubEntry())
	{
		const uint32 sub = Record.Value & ~SubEntryBit;
		OutType = Tables.SubEntries.Type[sub];
		OutRow = Tables.SubEntries.TypeRow[sub];
	}
	else
	{
		OutType = Tables.Assets.Type[Record.Value];
		OutRow = Tables.Assets.TypeRow[Record.Value];
	}
	return FindTypeTable(Tables, OutType) != nullptr && OutRow != InvalidRow;
}

template <typename TVisit>
void ForEachValueOfKey (const SRegistryTables& Tables, const CTypeTable& Table, uint32 Key, uint32 Row, TVisit&& Visit)
{
	const STagColumn& column = Table.Columns[Key];
	if (!column.PresentBits.Test(Row))
	{
		return;
	}
	const STagKeyDesc& desc = Table.Keys[Key];
	if (HasAnyFlags(desc.Flags, ETagFlags::MultiValue))
	{
		const SPoolRange range = column.MultiRanges[Row];
		for (uint32 i = 0u; i < range.Count; ++i)
		{
			Visit(DecodeTag(Tables, desc.Type, column.Multi[range.Begin + i]));
		}
		return;
	}
	Visit(DecodeTag(Tables, desc.Type, column.Values[Row]));
}
}


bool CRegistryView::GetTag (SRecordId Record, FStringView TagName, STagValue& Out) const
{
	bool bFound = false;
	ForEachTagValue(Record, TagName, [&] (const STagValue& Value)
	{
		if (!bFound)
		{
			Out = Value;
			bFound = true;
		}
	});
	return bFound;
}

void CRegistryView::ForEachTagValue (
	SRecordId Record,
	FStringView TagName,
	TFunctionRef<void(const STagValue&)> Visit) const
{
	reflect::TypeId type = reflect::InvalidTypeId;
	uint32 row = InvalidRow;
	if (!IsValid(Record) || !GetTypeRow(Tables, Record, type, row))
	{
		return;
	}
	const CTypeTable& table = Tables.Types[type];
	for (uint32 key = 0u; key < table.Keys.size(); ++key)
	{
		if (EqualPortable(Tables.Names.Get(table.Keys[key].NameId), TagName))
		{
			ForEachValueOfKey(Tables, table, key, row, Visit);
			return;
		}
	}
}

void CRegistryView::ForEachTag (SRecordId Record, TFunctionRef<void(FStringView Key, const STagValue&)> Visit) const
{
	reflect::TypeId type = reflect::InvalidTypeId;
	uint32 row = InvalidRow;
	if (!IsValid(Record) || !GetTypeRow(Tables, Record, type, row))
	{
		return;
	}
	const CTypeTable& table = Tables.Types[type];
	for (uint32 key = 0u; key < table.Keys.size(); ++key)
	{
		const FStringView name = Tables.Names.Get(table.Keys[key].NameId);
		ForEachValueOfKey(Tables, table, key, row, [&] (const STagValue& Value) { Visit(name, Value); });
	}
}

void CRegistryView::ForEachLabel (SRecordId Record, TFunctionRef<void(FStringView Label, bool bRule)> Visit) const
{
	if (!IsValid(Record) || Record.IsSubEntry())
	{
		return;
	}
	const SPoolRange range = Tables.Assets.Labels[Record.Value];
	for (uint32 i = 0u; i < range.Count; ++i)
	{
		const uint32 label = Tables.Labels[range.Begin + i];
		Visit(Tables.Names.Get(label & ~RuleLabelBit), (label & RuleLabelBit) != 0u);
	}
}

void CRegistryView::ForEachCompanion (SRecordId Record, TFunctionRef<void(FStringView MountPath)> Visit) const
{
	if (!IsValid(Record) || Record.IsSubEntry())
	{
		return;
	}
	const SPoolRange range = Tables.Assets.Companions[Record.Value];
	for (uint32 i = 0u; i < range.Count; ++i)
	{
		Visit(Tables.Paths.Get(Tables.Companions[range.Begin + i]));
	}
}

void CRegistryView::ForEachAlias (SRecordId Record, TFunctionRef<void(const SAssetId& Alias)> Visit) const
{
	if (!IsValid(Record) || Record.IsSubEntry() || Tables.Assets.Redirect[Record.Value] == InvalidRow)
	{
		return;
	}
	const SPoolRange range = Tables.Redirects.Aliases[Tables.Assets.Redirect[Record.Value]];
	for (uint32 i = 0u; i < range.Count; ++i)
	{
		Visit(Tables.AliasEntries[range.Begin + i].Id);
	}
}

void CRegistryView::ForEachFormerPath (SRecordId Record, TFunctionRef<void(FStringView MountPath)> Visit) const
{
	if (!IsValid(Record) || Record.IsSubEntry() || Tables.Assets.Redirect[Record.Value] == InvalidRow)
	{
		return;
	}
	const SPoolRange range = Tables.Redirects.FormerPaths[Tables.Assets.Redirect[Record.Value]];
	for (uint32 i = 0u; i < range.Count; ++i)
	{
		Visit(Tables.Paths.Get(Tables.FormerPaths[range.Begin + i]));
	}
}

void CRegistryView::ForEachRetiredId (TFunctionRef<void(const SAssetId& Id)> Visit) const
{
	for (uint32 i = 0u; i < Tables.AliasEntries.Size(); ++i)
	{
		const SAliasEntry& entry = Tables.AliasEntries[i];
		if (entry.Record == InvalidRow || Tables.Assets.File[entry.Record] == InvalidRow)
		{
			continue;
		}
		bool bLive = false;   // a replaced list leaves its rows behind, out of the index
		Tables.Indices.Aliases.ForEach(HashAliasKey(entry.Id), [&] (uint32 Index)
		{
			bLive = Index == i;
			return !bLive;
		});
		if (bLive)
		{
			Visit(entry.Id);
		}
	}
}

void CRegistryView::ForEachFormerName (
	SRecordId Record,
	TFunctionRef<void(FStringView Name, EFormerNameSource Source, bool bResolves)> Visit) const
{
	const SFormerNameTable& former = Tables.FormerPrimaries;
	if (!IsValid(Record) || Record.IsSubEntry() || former.Live == 0u)
	{
		return;
	}
	// By entry row: the meta's in its order, then the ledger's (UpdateFormerNames adds them so).
	std::vector<uint32> entries;
	Tables.Indices.FormerNamesByRecord.ForEach(MixRegistryKey(Record.Value), [&] (uint32 Entry)
	{
		if (former.Record[Entry] == Record.Value)
		{
			entries.push_back(Entry);
		}
		return true;
	});
	std::sort(entries.begin(), entries.end());
	for (const uint32 entry : entries)
	{
		const FStringView name = Tables.Names.Get(former.Name[entry]);
		const SPrimaryNameMatch match = ResolvePrimaryName(Tables, Tables.Names.Get(former.Alias[entry]), name);
		Visit(name, former.Source[entry], match.bFormer && match.Row == Record.Value);
	}
}

void CRegistryView::ForEachBundleMember (SRecordId Record, TFunctionRef<void(const SBundleMemberView&)> Visit) const
{
	const SPoolRange range =
		IsValid(Record) && !Record.IsSubEntry() ? GetBundleRows(Tables, Record.Value) : SPoolRange {};
	for (uint32 i = 0u; i < range.Count; ++i)
	{
		const SBundleRow& row = Tables.Bundles[range.Begin + i];
		SDependencyView target;
		ReadTarget(Tables.Graph.Targets[row.Target], target);
		SBundleMemberView member;
		member.Bundle = Tables.Names.Get(row.Bundle);
		member.FieldPath = row.Field != InvalidRow ? Tables.Names.Get(row.Field) : FStringView();
		// A sub-asset the file has no more is none of its others: To is the file's main asset then, which no bundle named. A
		// row that went leaves its table, which is what loads for a row.
		const bool bLostSub = target.TargetSub != 0u && target.To.IsValid() && !target.To.IsSubEntry()
			&& Tables.Assets.AssetType[target.To.Value] != EAssetTypeIndex::DataTable;
		member.To = bLostSub ? SRecordId {} : target.To;
		member.TargetId = target.TargetId;
		member.TargetPath = target.TargetPath;
		Visit(member);
	}
}


namespace
{
SMetaCopyView MakeMetaCopyView (const SRegistryTables& Tables, uint32 Row) noexcept
{
	return SMetaCopyView {
		Tables.MetaCopies.Guid[Row], Tables.MetaCopies.Hash[Row], Tables.MetaCopies.Bytes[Row].Size,
		Tables.Paths.Get(Tables.MetaCopies.SourcePath[Row]), Row
	};
}

STombstoneView MakeTombstoneView (const SRegistryTables& Tables, uint32 Row) noexcept
{
	return STombstoneView {
		Tables.Tombstones.Guid[Row], Tables.Paths.Get(Tables.Tombstones.LastPath[Row]), Tables.Tombstones.Hash[Row],
		Tables.Tombstones.Identity[Row], Tables.Tombstones.RemovedFileTime[Row]
	};
}
}


std::optional<SMetaCopyView> CRegistryView::FindMetaCopy (const SGuid& Guid) const noexcept
{
	const uint32 row = Tables.LiveMetaCopies != 0u ? FindMetaCopyRow(Tables, Guid) : InvalidRow;
	return row != InvalidRow ? std::optional<SMetaCopyView>(MakeMetaCopyView(Tables, row)) : std::nullopt;
}

void CRegistryView::ForEachMetaCopy (TFunctionRef<void(const SMetaCopyView&)> Visit) const
{
	for (uint32 row = 0u; row < Tables.MetaCopies.Guid.Size(); ++row)
	{
		if (Tables.MetaCopies.Guid[row].IsValid())
		{
			Visit(MakeMetaCopyView(Tables, row));
		}
	}
}

bool CRegistryView::ReadMetaCopyBytes (const SMetaCopyView& Copy, std::vector<uint8>& Out) const
{
	if (Copy.Row >= Tables.MetaCopies.Guid.Size() || Tables.MetaCopies.Guid[Copy.Row] != Copy.Guid
		|| !ReadMetaBytes(Tables, Tables.MetaCopies.Bytes[Copy.Row], Out)
		|| hash::Xxh3_64(std::span<const uint8>(Out)) != Copy.Hash)
	{
		Out.clear();
		return false;
	}
	return true;
}

std::optional<STombstoneView> CRegistryView::FindTombstone (const SGuid& Guid) const noexcept
{
	const uint32 row = Tables.LiveTombstones != 0u ? FindTombstoneRow(Tables, Guid) : InvalidRow;
	return row != InvalidRow ? std::optional<STombstoneView>(MakeTombstoneView(Tables, row)) : std::nullopt;
}

void CRegistryView::ForEachTombstone (TFunctionRef<void(const STombstoneView&)> Visit) const
{
	for (uint32 row = 0u; row < Tables.Tombstones.Guid.Size(); ++row)
	{
		if (Tables.Tombstones.Guid[row].IsValid())
		{
			Visit(MakeTombstoneView(Tables, row));
		}
	}
}

uint32 CRegistryView::GetMetaCopyCount () const noexcept
{
	return Tables.LiveMetaCopies;
}

uint32 CRegistryView::GetTombstoneCount () const noexcept
{
	return Tables.LiveTombstones;
}

FStringView CRegistryView::GetImporterName (SRecordId Record) const noexcept
{
	const SRecordId owner = GetOwner(Record);
	if (!owner.IsValid())
	{
		return FStringView();
	}
	const uint16 importer = Tables.Assets.Importer[owner.Value];
	return importer < Tables.Importers->size() ? (*Tables.Importers)[importer].View() : FStringView();
}

SDependencyView CRegistryView::MakeDependencyView (uint32 Source, uint32 EdgeRef) const
{
	const SEdgeRow& edge = GetEdgeRow(Tables, EdgeRef);
	const STargetRow& target = Tables.Graph.Targets[edge.Target];
	SDependencyView view;
	const uint32 fromSub = GetEdgeSourceSub(Tables, Source, edge);
	view.FromSub = fromSub != InvalidRow ? Tables.SubEntries.SubId[fromSub] : 0u;
	view.From = MakeRecordId(fromSub != InvalidRow ? (SubEntryBit | fromSub) : Source);
	const bool bSatisfied = target.State == ETargetState::Resolved || target.State == ETargetState::Companion;
	view.Flags = bSatisfied ? edge.Flags : (edge.Flags | EDepFlags::Unresolved);
	view.FieldPath = edge.FieldPath != InvalidRow ? Tables.Names.Get(edge.FieldPath) : FStringView();
	view.ExpectedType = edge.ExpectedType;
	ReadTarget(target, view);
	return view;
}

// The part of a dependency that its target alone gives: what it names, as written and as it resolves now.
void CRegistryView::ReadTarget (const STargetRow& Target, SDependencyView& Out) const
{
	Out.TargetSub = Target.TargetSub;
	Out.TargetPath = Target.Text != InvalidRow ? Tables.Paths.Get(Target.Text) : FStringView();
	Out.bAmbiguous = Target.State == ETargetState::Ambiguous;
	Out.bCompanion = Target.State == ETargetState::Companion;
	Out.bNameTarget = Target.Kind == ETargetKind::Name;
	if (Target.Kind == ETargetKind::Guid)
	{
		Out.TargetId = SAssetId { Target.Guid, Target.TargetSub };
		Out.bGuidTarget = true;
	}
	if (Target.State == ETargetState::Resolved)
	{
		const uint64 resolvedSub = GetResolvedSub(Tables, Target);
		const uint32 toSub = resolvedSub != 0u ? FindSubEntryRow(Tables, Target.Resolved, resolvedSub) : InvalidRow;
		Out.To = MakeRecordId(toSub != InvalidRow ? (SubEntryBit | toSub) : Target.Resolved);
		if (Target.Kind == ETargetKind::Path)
		{
			Out.TargetId = SAssetId { Tables.Assets.Guid[Target.Resolved], resolvedSub };   // a Guid target keeps its id as declared
		}
		Out.TargetSub = resolvedSub;
		Out.bRedirected = Target.bRedirected;
	}
}

void CRegistryView::ForEachDependency (
	SRecordId Record,
	EDepFlags Require,
	EDepFlags Exclude,
	TFunctionRef<void(const SDependencyView&)> Visit) const
{
	if (!IsValid(Record))
	{
		return;
	}
	const bool bSub = Record.IsSubEntry();
	const uint32 row = bSub ? Tables.SubEntries.Owner[Record.Value & ~SubEntryBit] : Record.Value;
	ForEachLiveEdge(Tables, row, [&] (uint32 EdgeRef)
	{
		if (bSub && GetEdgeSourceSub(Tables, row, GetEdgeRow(Tables, EdgeRef)) != (Record.Value & ~SubEntryBit))
		{
			return;
		}
		const SDependencyView view = MakeDependencyView(row, EdgeRef);
		if (MatchesFlags(view.Flags, Require, Exclude))
		{
			Visit(view);
		}
	});
}

void CRegistryView::ForEachReferencer (
	SRecordId Record,
	EDepFlags Require,
	EDepFlags Exclude,
	TFunctionRef<void(const SDependencyView&)> Visit) const
{
	if (!IsValid(Record))
	{
		return;
	}
	const bool bSub = Record.IsSubEntry();
	const uint32 row = bSub ? Tables.SubEntries.Owner[Record.Value & ~SubEntryBit] : Record.Value;
	const uint64 subId = bSub ? Tables.SubEntries.SubId[Record.Value & ~SubEntryBit] : 0u;
	Tables.Graph.TargetsByResolved.ForEach(MixRegistryKey(row), [&] (uint32 TargetRow)
	{
		const STargetRow& target = Tables.Graph.Targets[TargetRow];
		if (target.Resolved != row || (bSub && GetResolvedSub(Tables, target) != subId))
		{
			return true;
		}
		ForEachLiveReverseEdge(Tables, TargetRow, [&] (const SReverseEdge& Entry)
		{
			const SDependencyView view = MakeDependencyView(Entry.Source, Entry.Edge);
			if (MatchesFlags(view.Flags, Require, Exclude))
			{
				Visit(view);
			}
		});
		return true;
	});
}


namespace
{
/**
 * The traversals' unit is a file (an asset record stands for its whole file): its dependencies are every
 * edge of the file, whichever sub-entry declared it, and it is reached by every edge that resolves to it,
 * whichever sub-entry the edge names. Reaching any record of a file reaches all of them. So the closure
 * of R holds T exactly when the referencer closure of T holds R, for asset records and sub-entries alike,
 * and WhyReferenced agrees with both.
 */
bool FollowsEdge (EDepFlags Flags, EDepFlags Follow) noexcept
{
	return Follow == EDepFlags {} || HasAnyFlags(Flags, Follow);
}

// The asset row of a valid record.
uint32 GetOwnerRow (const SRegistryTables& Tables, SRecordId Record) noexcept
{
	return Record.IsSubEntry() ? Tables.SubEntries.Owner[Record.Value & ~SubEntryBit] : Record.Value;
}

// Visit(uint32 SourceRow, uint32 EdgeRef) for every live edge of a file that resolves to AssetRow.
template <typename TVisit>
void ForEachEdgeInto (const SRegistryTables& Tables, uint32 AssetRow, TVisit&& Visit)
{
	Tables.Graph.TargetsByResolved.ForEach(MixRegistryKey(AssetRow), [&] (uint32 TargetRow)
	{
		if (Tables.Graph.Targets[TargetRow].Resolved == AssetRow)
		{
			ForEachLiveReverseEdge(
				Tables, TargetRow, [&] (const SReverseEdge& Entry) { Visit(Entry.Source, Entry.Edge); });
		}
		return true;
	});
}

// Visit(uint32 TargetRow, uint32 EdgeRef) for every live, resolved edge of a file.
template <typename TVisit>
void ForEachEdgeOutOf (const SRegistryTables& Tables, uint32 AssetRow, TVisit&& Visit)
{
	ForEachLiveEdge(Tables, AssetRow, [&] (uint32 EdgeRef)
	{
		const STargetRow& target = Tables.Graph.Targets[GetEdgeRow(Tables, EdgeRef).Target];
		if (target.State == ETargetState::Resolved)
		{
			Visit(target.Resolved, EdgeRef);
		}
	});
}

// Breadth-first over files from the roots' files: Expand(Row, Enter) calls Enter(AssetRow) for every file
// one step from Row. Returns the files in the order they were reached.
template <typename TExpand>
std::vector<uint32> WalkFiles (const SRegistryTables& Tables, std::span<const uint32> RootRows, TExpand&& Expand)
{
	std::vector<uint8> seen(Tables.Assets.File.Size(), 0u);
	std::vector<uint32> rows;
	const auto enter = [&] (uint32 Row)
	{
		if (seen[Row] == 0u)
		{
			seen[Row] = 1u;
			rows.push_back(Row);
		}
	};
	for (const uint32 root : RootRows)
	{
		enter(root);
	}
	for (size_t i = 0u; i < rows.size(); ++i)
	{
		Expand(rows[i], enter);
	}
	return rows;
}
}


std::vector<uint32> CRegistryView::GetRootRows (std::span<const SRecordId> Roots) const
{
	std::vector<uint32> rows;
	for (const SRecordId root : Roots)
	{
		if (IsValid(root))
		{
			rows.push_back(GetOwnerRow(Tables, root));
		}
	}
	return rows;
}

// The roots first (valid ones, once each), then every record of each file in walk order: the asset record,
// then its sub-entries in declared order.
void CRegistryView::ListFiles (
	std::span<const SRecordId> Roots,
	std::span<const uint32> Rows,
	std::vector<SRecordId>& Out) const
{
	Out.clear();
	std::vector<uint32> rootValues;
	for (const SRecordId root : Roots)
	{
		if (IsValid(root) && std::find(rootValues.begin(), rootValues.end(), root.Value) == rootValues.end())
		{
			rootValues.push_back(root.Value);
			Out.push_back(root);
		}
	}
	std::sort(rootValues.begin(), rootValues.end());
	const auto list = [&] (uint32 Value)
	{
		if (!std::binary_search(rootValues.begin(), rootValues.end(), Value))
		{
			Out.push_back(MakeRecordId(Value));
		}
	};
	for (const uint32 row : Rows)
	{
		list(row);
		const uint32 first = Tables.Assets.FirstSub[row];
		for (uint32 i = 0u; i < Tables.Assets.NumSubs[row]; ++i)
		{
			list(SubEntryBit | (first + i));
		}
	}
}

void CRegistryView::GetClosure (std::span<const SRecordId> Roots, EDepFlags Follow, std::vector<SRecordId>& Out) const
{
	const std::vector<uint32> roots = GetRootRows(Roots);
	const std::vector<uint32> rows = WalkFiles(Tables, roots, [&] (uint32 Row, auto&& Enter)
	{
		ForEachEdgeOutOf(Tables, Row, [&] (uint32 Target, uint32 EdgeRef)
		{
			if (FollowsEdge(GetEdgeRow(Tables, EdgeRef).Flags, Follow))
			{
				Enter(Target);
			}
		});
	});
	ListFiles(Roots, rows, Out);
}

void CRegistryView::GetReferencerClosure (
	std::span<const SRecordId> Roots,
	EDepFlags Follow,
	std::vector<SRecordId>& Out) const
{
	const std::vector<uint32> roots = GetRootRows(Roots);
	const std::vector<uint32> rows = WalkFiles(Tables, roots, [&] (uint32 Row, auto&& Enter)
	{
		ForEachEdgeInto(Tables, Row, [&] (uint32 Source, uint32 EdgeRef)
		{
			if (FollowsEdge(GetEdgeRow(Tables, EdgeRef).Flags, Follow))
			{
				Enter(Source);
			}
		});
	});
	ListFiles(Roots, rows, Out);
}

bool CRegistryView::WhyReferenced (SRecordId From, SRecordId To, std::vector<SDependencyView>& OutChain) const
{
	OutChain.clear();
	if (!IsValid(From) || !IsValid(To))
	{
		return false;
	}
	const uint32 start = GetOwnerRow(Tables, From);
	const uint32 goal = GetOwnerRow(Tables, To);
	if (start == goal)
	{
		return true;   // one file: its records reach one another with no edge
	}
	// Only the files reached so far: the file each was reached from and the edge that did it.
	struct SStep
	{
		uint32 Parent = InvalidRow;
		uint32 EdgeRef = InvalidRow;
	};
	std::unordered_map<uint32, SStep> steps;
	steps.emplace(start, SStep {});
	std::vector<uint32> queue { start };
	bool bFound = false;
	for (size_t i = 0u; i < queue.size() && !bFound; ++i)
	{
		const uint32 current = queue[i];
		ForEachEdgeOutOf(Tables, current, [&] (uint32 Target, uint32 EdgeRef)
		{
			if (!bFound && steps.try_emplace(Target, SStep { current, EdgeRef }).second)
			{
				queue.push_back(Target);
				bFound = Target == goal;
			}
		});
	}
	if (!bFound)
	{
		return false;
	}
	for (uint32 row = goal; row != start;)
	{
		const SStep& step = steps.at(row);
		OutChain.push_back(MakeDependencyView(step.Parent, step.EdgeRef));
		row = step.Parent;
	}
	std::reverse(OutChain.begin(), OutChain.end());
	return true;
}

void CRegistryView::ForEachDiagnosticAt (
	FStringView Subject,
	TFunctionRef<void(EProblemSource, const SDiagnostic&)> Visit) const
{
	const uint32 subject = FindProblemSubject(Tables, Subject);
	if (subject == InvalidRow)
	{
		return;
	}
	for (uint32 source = 0u; source < ProblemSourceCount; ++source)
	{
		const FProblemList& list = Tables.Problems.Lists[source][subject];
		if (list == nullptr)
		{
			continue;
		}
		for (const SDiagnostic& diagnostic : *list)
		{
			Visit(static_cast<EProblemSource>(source), diagnostic);
		}
	}
}

void CRegistryView::ForEachDiagnostic (SRecordId Record, TFunctionRef<void(const SDiagnostic&)> Visit) const
{
	if (!IsValid(Record))
	{
		return;
	}
	const auto visitSubject = [&] (FStringView Subject)
	{
		ForEachDiagnosticAt(Subject, [&] (EProblemSource, const SDiagnostic& Diagnostic) { Visit(Diagnostic); });
	};
	const SRecordId owner = GetOwner(Record);
	const FStringView path = Tables.Paths.Get(Tables.Files.Path[Tables.Assets.File[owner.Value]]);
	const auto visitSub = [&] (uint32 Sub)
	{
		FString subject(path);
		subject += '#';
		subject += Tables.Names.Get(Tables.SubEntries.Key[Sub]);
		visitSubject(subject);
	};
	if (Record.IsSubEntry())
	{
		visitSub(Record.Value & ~SubEntryBit);
		return;
	}
	visitSubject(path);
	for (uint32 i = 0u; i < Tables.Assets.NumSubs[owner.Value]; ++i)
	{
		visitSub(Tables.Assets.FirstSub[owner.Value] + i);
	}
}

void CRegistryView::ForEachProblem (
	TFunctionRef<void(FStringView Subject, EProblemSource, const SDiagnostic&)> Visit) const
{
	const uint32 subjects = Tables.Problems.Subject.Size();
	for (uint32 subject = 0u; subject < subjects; ++subject)
	{
		const FStringView text = Tables.Paths.Get(Tables.Problems.Subject[subject]);
		for (uint32 source = 0u; source < ProblemSourceCount; ++source)
		{
			const FProblemList& list = Tables.Problems.Lists[source][subject];
			if (list == nullptr)
			{
				continue;
			}
			for (const SDiagnostic& diagnostic : *list)
			{
				Visit(text, static_cast<EProblemSource>(source), diagnostic);
			}
		}
	}
}

std::vector<SMountInfo> CRegistryView::GetMounts () const
{
	std::vector<SMountInfo> mounts;
	for (const SMountRow& mount : *Tables.Mounts)
	{
		if (!mount.Name.IsEmpty())
		{
			mounts.push_back(SMountInfo { mount.Name.View(), mount.Id, mount.bCaseSensitive, mount.RootFolder });
		}
	}
	return mounts;
}

std::optional<SMountInfo> CRegistryView::FindMount (FStringView Name) const
{
	const SMountRow* mount = FindMountRow(Tables, Name);
	if (mount == nullptr)
	{
		return std::nullopt;
	}
	return SMountInfo { mount->Name.View(), mount->Id, mount->bCaseSensitive, mount->RootFolder };
}

std::optional<uint32> CRegistryView::FindFileExact (FStringView MountPath) const noexcept
{
	const uint32 row = FindFileRowExact(Tables, MountPath);
	return row != InvalidRow ? std::optional<uint32>(row) : std::nullopt;
}

std::optional<uint32> CRegistryView::FindFile (FStringView MountPath) const noexcept
{
	const uint32 row = FindFileRow(Tables, MountPath);
	return row != InvalidRow ? std::optional<uint32>(row) : std::nullopt;
}


namespace
{
// The live file rows equal to MountPath under the portable fold whose class is (bMeta) or is not Meta: the exact
// spelling if one is, else the first in byte order.
[[nodiscard]] uint32 FindPortableFileRow (
	const SRegistryTables& Tables,
	FStringView MountPath,
	bool bMeta,
	TFunctionRef<bool(FStringView)> Accept)
{
	uint32 found = InvalidRow;
	FStringView foundPath;
	bool bExact = false;
	Tables.Indices.FilesByPortablePath.ForEach(HashPortable(MountPath), [&] (uint32 Row)
	{
		if (Tables.Files.Folder[Row] == InvalidRow || (Tables.Files.BaseClass[Row] == EFileClass::Meta) != bMeta)
		{
			return true;
		}
		const FStringView path = Tables.Paths.Get(Tables.Files.Path[Row]);
		if (!EqualPortable(path, MountPath) || !Accept(path))
		{
			return true;
		}
		const bool bThisExact = path == MountPath;
		if (found == InvalidRow || (bThisExact && !bExact)
			|| (bThisExact == bExact && std::ranges::lexicographical_compare(path.AsBytes(), foundPath.AsBytes())))
		{
			found = Row;
			foundPath = path;
			bExact = bThisExact;
		}
		return true;
	});
	return found;
}
}


std::optional<uint32> CRegistryView::FindMetaOfSource (FStringView SourceMountPath) const
{
	const FString metaPath = GetMetaPath(SourceMountPath);
	// A fold-equal meta whose own source spelling is another file is that file's ("rock.png.meta" beside "rock.png" and
	// "Rock.png", in a case-sensitive folder).
	const uint32 row = FindPortableFileRow(Tables, metaPath, true, [&] (FStringView Path)
	{
		const std::optional<FStringView> source = GetMetaSource(Path);
		if (!source.has_value() || *source == SourceMountPath)
		{
			return source.has_value();
		}
		const uint32 owner = FindFileRowExact(Tables, *source);
		return owner == InvalidRow || Tables.Files.BaseClass[owner] == EFileClass::Meta;
	});
	return row != InvalidRow ? std::optional<uint32>(row) : std::nullopt;
}

std::optional<uint32> CRegistryView::FindSourceOfMeta (FStringView MetaMountPath) const
{
	const std::optional<FStringView> source = GetMetaSource(MetaMountPath);
	if (!source.has_value())
	{
		return std::nullopt;
	}
	const uint32 row = FindPortableFileRow(Tables, *source, false, [] (FStringView) { return true; });
	return row != InvalidRow ? std::optional<uint32>(row) : std::nullopt;
}

bool CRegistryView::GetFile (uint32 FileRow, SFileData& Out) const noexcept
{
	const SFilesTable& files = Tables.Files;
	if (FileRow >= files.Folder.Size() || files.Folder[FileRow] == InvalidRow)
	{
		return false;
	}
	Out.MountPath = Tables.Paths.Get(files.Path[FileRow]);
	Out.Mount = files.Mount[FileRow];
	Out.Size = files.Size[FileRow];
	Out.MTime = files.MTime[FileRow];
	Out.Identity = files.Identity[FileRow];
	Out.ContentHash = files.ContentHash[FileRow];
	Out.MetaHash = files.MetaHash[FileRow];
	Out.Class = files.Class[FileRow];
	Out.MetaState = files.MetaState[FileRow];
	Out.Record = files.Record[FileRow] != InvalidRow ? MakeRecordId(files.Record[FileRow]) : SRecordId {};
	Out.Folder = files.Folder[FileRow];
	return true;
}

std::optional<uint32> CRegistryView::FindFolder (FStringView MountPath) const noexcept
{
	const uint32 row = FindFolderRow(Tables, MountPath);
	return row != InvalidRow ? std::optional<uint32>(row) : std::nullopt;
}

bool CRegistryView::GetFolder (uint32 FolderRow, SFolderData& Out) const noexcept
{
	const SFoldersTable& folders = Tables.Folders;
	if (FolderRow >= folders.Mount.Size() || folders.Mount[FolderRow] == InvalidMountId)
	{
		return false;
	}
	Out.MountPath = Tables.Paths.Get(folders.Path[FolderRow]);
	Out.Mount = folders.Mount[FolderRow];
	Out.Parent = folders.Parent[FolderRow];
	Out.PreorderBegin = folders.PreorderBegin[FolderRow];
	Out.PreorderEnd = folders.PreorderEnd[FolderRow];
	Out.RuleFile = folders.RuleFile[FolderRow];
	return true;
}

std::optional<uint32> CRegistryView::FindRuleFile (FStringView MountName, FStringView FolderMountPath) const noexcept
{
	const SMountRow* mount = FindMountRow(Tables, MountName);
	if (mount == nullptr)
	{
		return std::nullopt;
	}
	uint32 row = InvalidRow;
	if (FolderMountPath.IsEmpty())
	{
		row = mount->ConfigRuleFile;
	}
	else
	{
		const uint32 folder = FindFolderRowExact(Tables, FolderMountPath);
		row = folder != InvalidRow && Tables.Folders.Mount[folder] == mount->Id
			? Tables.Folders.RuleFile[folder]
			: InvalidRow;
	}
	return row != InvalidRow ? std::optional<uint32>(row) : std::nullopt;
}

bool CRegistryView::GetRuleFile (uint32 RuleFileRow, SRuleFileData& Out) const noexcept
{
	const SRuleFilesTable& ruleFiles = Tables.RuleFiles;
	if (RuleFileRow >= ruleFiles.Mount.Size() || ruleFiles.Mount[RuleFileRow] == InvalidMountId)
	{
		return false;
	}
	Out.Mount = ruleFiles.Mount[RuleFileRow];
	Out.Folder = ruleFiles.Folder[RuleFileRow];
	Out.FolderMountPath = Out.Folder != InvalidRow ? Tables.Paths.Get(Tables.Folders.Path[Out.Folder]) : FStringView();
	Out.RulesHash = ruleFiles.RulesHash[RuleFileRow];
	return true;
}

void CRegistryView::ForEachFile (TFunctionRef<void(uint32 FileRow)> Visit) const
{
	const uint32 rows = Tables.Files.Folder.Size();
	for (uint32 row = 0u; row < rows; ++row)
	{
		if (Tables.Files.Folder[row] != InvalidRow)
		{
			Visit(row);
		}
	}
}

void CRegistryView::ForEachFileUnder (uint32 FolderRow, TFunctionRef<void(uint32 FileRow)> Visit) const
{
	SFolderData folder;
	if (!GetFolder(FolderRow, folder))
	{
		return;
	}
	const uint32 rows = Tables.Files.Folder.Size();
	for (uint32 row = 0u; row < rows; ++row)
	{
		const uint32 parent = Tables.Files.Folder[row];
		if (parent == InvalidRow || Tables.Files.Mount[row] != folder.Mount)
		{
			continue;
		}
		const uint32 preorder = Tables.Folders.PreorderBegin[parent];
		if (preorder >= folder.PreorderBegin && preorder < folder.PreorderEnd)
		{
			Visit(row);
		}
	}
}

void CRegistryView::ForEachFolder (TFunctionRef<void(uint32 FolderRow)> Visit) const
{
	const uint32 rows = Tables.Folders.Mount.Size();
	for (uint32 row = 0u; row < rows; ++row)
	{
		if (Tables.Folders.Mount[row] != InvalidMountId)
		{
			Visit(row);
		}
	}
}

void CRegistryView::ForEachRuleFile (TFunctionRef<void(uint32 RuleFileRow)> Visit) const
{
	const uint32 rows = Tables.RuleFiles.Mount.Size();
	for (uint32 row = 0u; row < rows; ++row)
	{
		if (Tables.RuleFiles.Mount[row] != InvalidMountId)
		{
			Visit(row);
		}
	}
}

void CRegistryView::ForEachRecord (TFunctionRef<void(SRecordId)> Visit) const
{
	const uint32 rows = Tables.Assets.File.Size();
	for (uint32 row = 0u; row < rows; ++row)
	{
		if (Tables.Assets.File[row] != InvalidRow)
		{
			Visit(MakeRecordId(row));
		}
	}
}

uint32 CRegistryView::GetFileCount () const noexcept
{
	return Tables.LiveFiles - Tables.LiveMetaFiles;
}

uint32 CRegistryView::GetMetaFileCount () const noexcept
{
	return Tables.LiveMetaFiles;
}

uint32 CRegistryView::GetFolderCount () const noexcept
{
	return Tables.LiveFolders;
}

uint32 CRegistryView::GetRecordCount () const noexcept
{
	return Tables.LiveRecords;
}

uint32 CRegistryView::GetSubEntryCount () const noexcept
{
	return Tables.LiveSubEntries;
}

SRegistryMemoryStats CRegistryView::GetMemoryStats () const
{
	return ComputeMemoryStats(Tables);
}
}
