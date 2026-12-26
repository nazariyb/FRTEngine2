#include "Assets/Registry/Journal.h"

#include <algorithm>

#include "Assets/RecordFrames.h"
#include "Assets/AssetTypes.h"
#include "Assets/Registry/RegistryBinary.h"
#include "Assets/Registry/RegistryTables.h"
#include "Reflect/TypeRegistry.h"
#include "Platform/Platform.h"
#include "Platform/Timestamp.h"
#include "Profiler/CpuProfiler.h"


namespace frt::assets
{
namespace
{
using binary::AppendLittleEndian;
using binary::AppendText;
using binary::AppendVarint;
using binary::CByteReader;
using namespace registry_binary;

constexpr uint8 KindCommit = 1u;
// A commit frame's payload: Revision (u64 LE), part index and part count (varints), then its share of the
// encoded delta. Parts leave room for that prefix inside a frame.
constexpr size_t CommitPrefixMaxBytes = 8u + 10u + 10u;
constexpr size_t PartBytes = record_frames::MaxPayloadBytes - CommitPrefixMaxBytes;


// ---------------- Delta encoding ----------------

void AppendTagValue (std::vector<uint8>& Out, const STagValue& Value)
{
	AppendEnum(Out, Value.Type);
	AppendVarint(Out, Value.Aux);
	AppendLittleEndian(Out, Value.Bits, 8u);
	AppendText(Out, Value.Text);
}

bool ReadTagValue (CByteReader& Reader, STagValue& Out)
{
	return ReadEnum(Reader, ETagType::RowRef, Out.Type) && ReadU32Varint(Reader, Out.Aux) && ReadU64(Reader, Out.Bits)
		&& Reader.ReadText(Out.Text);
}

void AppendTags (std::vector<uint8>& Out, const std::vector<STagDecl>& Tags)
{
	AppendVarint(Out, Tags.size());
	for (const STagDecl& tag : Tags)
	{
		AppendText(Out, tag.Key);
		AppendTagValue(Out, tag.Value);
	}
}

bool ReadTags (CByteReader& Reader, std::vector<STagDecl>& Out)
{
	uint32 count = 0u;
	if (!ReadCount(Reader, 11u, count))
	{
		return false;
	}
	Out.resize(count);
	for (STagDecl& tag : Out)
	{
		if (!Reader.ReadText(tag.Key) || !ReadTagValue(Reader, tag.Value))
		{
			return false;
		}
	}
	return true;
}

void AppendTexts (std::vector<uint8>& Out, const std::vector<FString>& Texts)
{
	AppendVarint(Out, Texts.size());
	for (const FString& text : Texts)
	{
		AppendText(Out, text);
	}
}

bool ReadTexts (CByteReader& Reader, std::vector<FString>& Out)
{
	uint32 count = 0u;
	if (!ReadCount(Reader, 1u, count))
	{
		return false;
	}
	Out.resize(count);
	for (FString& text : Out)
	{
		if (!Reader.ReadText(text))
		{
			return false;
		}
	}
	return true;
}

void AppendRuleFile (std::vector<uint8>& Out, const SRuleFileUpsert& RuleFile)
{
	AppendText(Out, RuleFile.MountName);
	AppendText(Out, RuleFile.FolderMountPath);
	AppendLittleEndian(Out, RuleFile.RulesHash, 8u);
}

bool ReadRuleFile (CByteReader& Reader, SRuleFileUpsert& Out)
{
	return Reader.ReadText(Out.MountName) && Reader.ReadText(Out.FolderMountPath) && ReadU64(Reader, Out.RulesHash);
}


/**
 * Types are stored by their stable name, never by TypeId or EAssetTypeIndex (runtime indices another process numbers
 * differently, AssetTypes.h): each delta carries the names its records, sub-entries and edges use - reflected and asset
 * types in one table - in first-use order, each with the TagSchemaHash its tags were gathered under (0 for a name used
 * only as an asset type) and (format 7, decision 9) the (configuration id, CodeStamp) pairs they were gathered under:
 * the writing process's own pair for a type it has (none for a type without functions), none for a pending name or an
 * asset type. They refer to them by index. Decoding resolves each name in its own registry (reflect::CTypeRegistry with
 * FormerTypeNames for a reflected type, CAssetTypeRegistry for an asset type); a type's tags are kept when its
 * TagSchemaHash is the stored one and the stored pairs hold the replaying configuration's stamp now, so a journal of
 * another configuration's process re-gathers its records of types with functions (after a crash: a snapshot carries
 * every configuration's pairs).
 */
class CDeltaTypeNames
{
public:
	explicit CDeltaTypeNames (std::span<const SRecordUpsert> Records)
	{
		for (const SRecordUpsert& record : Records)
		{
			AddReflected(record.Type, record.Pending);
			AddAsset(GetStoredAssetType(record));
			for (const SSubEntryDecl& sub : record.SubEntries)
			{
				AddReflected(sub.Type, sub.Pending);
			}
			for (const SEdgeDecl& edge : record.Edges)
			{
				if (edge.ExpectedType != reflect::InvalidTypeId)
				{
					AddReflected(edge.ExpectedType, SPendingType {});
				}
			}
		}
	}

	// The asset type the store gives the record (SRecordUpsert::AssetType's rule); a type's default once per delta.
	[[nodiscard]] EAssetTypeIndex GetStoredAssetType (const SRecordUpsert& Record) const
	{
		if (Record.AssetType != EAssetTypeIndex::Invalid)
		{
			return Record.AssetType;
		}
		if (!Record.Pending.Name.IsEmpty())
		{
			return EAssetTypeIndex::Unknown;
		}
		for (const auto& [type, assetType] : DefaultAssetTypes)
		{
			if (type == Record.Type)
			{
				return assetType;
			}
		}
		const EAssetTypeIndex assetType = GetDefaultAssetType(Record.Type);
		DefaultAssetTypes.emplace_back(Record.Type, assetType);
		return assetType;
	}

	void Write (std::vector<uint8>& Out) const
	{
		AppendVarint(Out, Entries.size());
		for (const SEntry& entry : Entries)
		{
			AppendText(Out, entry.Name);
			AppendLittleEndian(Out, entry.TagSchemaHash, 8u);
			AppendTypeStamps(Out, entry.Stamps);
		}
	}

	[[nodiscard]] uint64 IndexOfReflected (reflect::TypeId Type, const SPendingType& Pending) const noexcept
	{
		return IndexOfName(Pending.Name.IsEmpty() ? GetName(Type) : Pending.Name.View());
	}

	[[nodiscard]] uint64 IndexOfAsset (EAssetTypeIndex Type) const noexcept
	{
		return IndexOfName(CAssetTypeRegistry::Get().Get(Type).Name);
	}

private:
	struct SEntry
	{
		FString Name;
		uint64 TagSchemaHash = 0u;
		STypeStamps Stamps;        // this process's pair for a reflected type it has (none without functions)
		bool bReflected = false;   // TagSchemaHash is set (the name is used as a reflected type)
	};


	std::vector<SEntry> Entries;
	mutable std::vector<std::pair<reflect::TypeId, EAssetTypeIndex>> DefaultAssetTypes;   // a delta has a few types

	// An unknown or invalid type is stored as frt.Unknown's reflected name.
	[[nodiscard]] static FStringView GetName (reflect::TypeId Type) noexcept
	{
		return IsRecordType(Type) ? GetTypeName(Type) : GetTypeName(reflect::core_types::Get().Unknown);
	}

	[[nodiscard]] uint64 IndexOfName (FStringView Name) const noexcept
	{
		for (size_t i = 0u; i < Entries.size(); ++i)
		{
			if (Entries[i].Name == Name)
			{
				return i;
			}
		}
		return Entries.size();
	}

	void AddReflected (reflect::TypeId Type, const SPendingType& Pending)
	{
		const FStringView name = Pending.Name.IsEmpty() ? GetName(Type) : Pending.Name.View();
		const uint64 index = IndexOfName(name);
		if (index < Entries.size() && Entries[index].bReflected)
		{
			return;   // the hash once per name and delta: a commit of many records of one type hashes its schema once
		}
		const reflect::TypeId stored = IsRecordType(Type) ? Type : reflect::core_types::Get().Unknown;
		const uint64 hash = Pending.Name.IsEmpty() ? ComputeTagSchemaHash(stored) : Pending.TagSchemaHash;
		const STypeStamps stamps =
			Pending.Name.IsEmpty() ? StampForThisConfiguration(STypeStamps {}, stored) : STypeStamps {};
		if (index == Entries.size())
		{
			Entries.push_back(SEntry { FString(name), hash, stamps, true });
		}
		else
		{
			Entries[index].TagSchemaHash = hash;   // a name met first as an asset type
			Entries[index].Stamps = stamps;
			Entries[index].bReflected = true;
		}
	}

	void AddAsset (EAssetTypeIndex Type)
	{
		const FStringView name = CAssetTypeRegistry::Get().Get(Type).Name;
		if (IndexOfName(name) == Entries.size())
		{
			Entries.push_back(SEntry { FString(name), 0u, STypeStamps {}, false });
		}
	}
};


// A delta's type name as this process resolves it: the record type (with whether its TagSchemaHash is this process's)
// and the asset type of that name.
struct SDecodedType
{
	SPendingType Name;                          // as stored
	STypeStamps Stamps;                         // as stored (format 7)
	std::optional<reflect::TypeId> Reflected;   // nullopt: this process lacks it
	// Reflected's TagSchemaHash is the stored one, and the stored pairs hold this configuration's stamp of it now.
	bool bSameSchema = false;
	bool bThroughRedirect = false;   // the stored name is one of Reflected's FormerTypeNames
	EAssetTypeIndex Asset = EAssetTypeIndex::Unknown;
};


using TDecodedTypes = std::vector<SDecodedType>;

/**
 * The decoded types of a replay, by stored name and hash: the type registry does not change while a journal is read, so
 * each name is resolved, and its TagSchemaHash computed, once per replay rather than once per delta.
 */
using TDecodedTypeCache = std::vector<SDecodedType>;

bool ReadTypeNames (CByteReader& Reader, TDecodedTypes& Out, TDecodedTypeCache* Cache)
{
	uint32 count = 0u;
	if (!ReadCount(Reader, 9u, count))
	{
		return false;
	}
	Out.clear();
	for (uint32 i = 0u; i < count; ++i)
	{
		SDecodedType type;
		if (!Reader.ReadText(type.Name.Name) || !ReadU64(Reader, type.Name.TagSchemaHash)
			|| !ReadTypeStamps(Reader, type.Stamps))
		{
			return false;
		}
		if (Cache != nullptr)
		{
			const auto cached = std::find_if(
				Cache->begin(), Cache->end(),
				[&] (const SDecodedType& Cached) { return Cached.Name == type.Name && Cached.Stamps == type.Stamps; });
			if (cached != Cache->end())
			{
				Out.push_back(*cached);
				continue;
			}
		}
		if (const reflect::STypeLookup found = reflect::CTypeRegistry::Get().Find(type.Name.Name);
			IsBoundRecordType(found.Type))
		{
			type.Reflected = found.Type;
			type.bThroughRedirect = found.bThroughRedirect;
			type.bSameSchema = ComputeTagSchemaHash(found.Type) == type.Name.TagSchemaHash
				&& IsTypeStampCurrent(type.Stamps, found.Type);
		}
		type.Asset = CAssetTypeRegistry::Get().FindExact(type.Name.Name).value_or(EAssetTypeIndex::Unknown);
		if (Cache != nullptr)
		{
			Cache->push_back(type);
		}
		Out.push_back(std::move(type));
	}
	return true;
}

bool ReadTypeIndex (CByteReader& Reader, const TDecodedTypes& Types, const SDecodedType*& Out)
{
	uint32 index = 0u;
	if (!ReadU32Varint(Reader, index) || index >= Types.size())
	{
		return false;
	}
	Out = &Types[index];
	return true;
}

/**
 * A record's or sub-entry's reflected type from its decoded name (Snapshot.h's rules for TYPES and TYPETABLES): this
 * process's type with the same TagSchemaHash and this configuration's stamp keeps the tags; with another hash or stamp
 * the tags go and the entry is StaleTags (it is gathered again); a name this process lacks keeps the tags as pending
 * (SPendingType, without pairs: it binds only where the store holds its snapshot table's): the store makes the entry
 * frt.Unknown with Schemaless | StaleTags until its type registers, and tells those flags from the ones the entry was
 * stored with (Flags stays as stored). Returns whether the owner record must be StaleTags (another schema only).
 */
bool ApplyDecodedType (
	const SDecodedType& Type,
	reflect::TypeId& OutType,
	SPendingType& OutPending,
	ERecordFlags& Flags,
	std::vector<STagDecl>& Tags)
{
	if (!Type.Reflected)
	{
		OutType = reflect::InvalidTypeId;
		OutPending = Type.Name;
		return false;
	}
	OutType = *Type.Reflected;
	if (!Type.bSameSchema)
	{
		Tags.clear();
		Flags |= ERecordFlags::StaleTags;
		return true;
	}
	return false;
}

void AppendRecord (std::vector<uint8>& Out, const SRecordUpsert& Record, const CDeltaTypeNames& Types)
{
	AppendText(Out, Record.FileMountPath);
	AppendGuid(Out, Record.Guid);
	AppendVarint(Out, Types.IndexOfReflected(Record.Type, Record.Pending));
	AppendVarint(Out, Types.IndexOfAsset(Types.GetStoredAssetType(Record)));
	AppendText(Out, Record.Importer);
	AppendFlags(Out, ToPersistedRecordFlags(Record.Flags));
	AppendEnum(Out, Record.CookRule);
	AppendVarint(Out, Record.Chunk);
	AppendTexts(Out, Record.RuleLabels);
	AppendTexts(Out, Record.AuthoredLabels);
	AppendText(Out, Record.PrimaryName);
	AppendEnum(Out, Record.ImportStatus);
	AppendLittleEndian(Out, Record.AnalyzeStamp, 8u);
	AppendTags(Out, Record.Tags);
	AppendVarint(Out, Record.SubEntries.size());
	for (const SSubEntryDecl& sub : Record.SubEntries)
	{
		AppendText(Out, sub.Label);
		AppendLittleEndian(Out, sub.SubId, 8u);
		AppendVarint(Out, Types.IndexOfReflected(sub.Type, sub.Pending));
		AppendFlags(Out, ToPersistedRecordFlags(sub.Flags));
		AppendTags(Out, sub.Tags);
	}
	AppendVarint(Out, Record.Edges.size());
	for (const SEdgeDecl& edge : Record.Edges)
	{
		AppendLittleEndian(Out, edge.FromSub, 8u);
		AppendGuid(Out, edge.Target.Guid);
		AppendLittleEndian(Out, edge.Target.SubId, 8u);
		AppendText(Out, edge.TargetPath);
		AppendFlags(Out, edge.Flags);
		AppendText(Out, edge.FieldPath);
		AppendVarint(
			Out,
			edge.ExpectedType != reflect::InvalidTypeId
				? Types.IndexOfReflected(edge.ExpectedType, SPendingType {}) + 1u
				: 0u);
		AppendText(Out, edge.TargetName);
	}
	AppendTexts(Out, Record.Companions);
	AppendVarint(Out, Record.Aliases.size());
	for (const SAssetId& alias : Record.Aliases)
	{
		AppendGuid(Out, alias.Guid);
		AppendLittleEndian(Out, alias.SubId, 8u);
	}
	AppendTexts(Out, Record.FormerPaths);
	AppendTexts(Out, Record.FormerNames);
	// The row type by its name alone (no hash: nothing was gathered under it but the rows, which carry their own type).
	AppendText(
		Out, Record.RowType != reflect::InvalidTypeId ? GetTypeName(Record.RowType) : Record.PendingRowType.View());
	AppendVarint(Out, Record.Bundles.size());
	for (const SBundleDecl& bundle : Record.Bundles)
	{
		AppendText(Out, bundle.Bundle);
		AppendText(Out, bundle.FieldPath);
		AppendVarint(Out, bundle.Edge);
	}
}

// A record's types by ApplyDecodedType; an asset-type name this process lacks is frt.Unknown. A record whose type, or one
// of whose sub-entries' types, was renamed since the delta was written (the stored name is a FormerTypeName) is
// LoadedThroughRedirect, as RegistryImage's decode and an Analyze through the old name flag it: on the record alone,
// never on a sub-entry (the gatherer flags no row).
bool ReadRecord (CByteReader& Reader, const TDecodedTypes& Types, SRecordUpsert& Out)
{
	uint32 subCount = 0u;
	const SDecodedType* type = nullptr;
	const SDecodedType* assetType = nullptr;
	if (!Reader.ReadText(Out.FileMountPath) || !ReadGuid(Reader, Out.Guid) || !ReadTypeIndex(Reader, Types, type)
		|| !ReadTypeIndex(Reader, Types, assetType) || !Reader.ReadText(Out.Importer) || !ReadFlags(Reader, Out.Flags)
		|| !ReadEnum(Reader, ECookRule::DevelopmentOnly, Out.CookRule) || !ReadU16Varint(Reader, Out.Chunk)
		|| !ReadTexts(Reader, Out.RuleLabels) || !ReadTexts(Reader, Out.AuthoredLabels)
		|| !Reader.ReadText(Out.PrimaryName) || !ReadEnum(Reader, EImportStatus::ImporterUnavailable, Out.ImportStatus)
		|| !ReadU64(Reader, Out.AnalyzeStamp) || !ReadTags(Reader, Out.Tags) || !ReadCount(Reader, 12u, subCount))
	{
		return false;
	}
	ApplyDecodedType(*type, Out.Type, Out.Pending, Out.Flags, Out.Tags);
	if (type->bThroughRedirect && type->Reflected)
	{
		Out.Flags |= ERecordFlags::LoadedThroughRedirect;
	}
	Out.AssetType = assetType->Asset;
	Out.SubEntries.resize(subCount);
	for (SSubEntryDecl& sub : Out.SubEntries)
	{
		const SDecodedType* subType = nullptr;
		if (!Reader.ReadText(sub.Label) || !ReadU64(Reader, sub.SubId) || !ReadTypeIndex(Reader, Types, subType)
			|| !ReadFlags(Reader, sub.Flags) || !ReadTags(Reader, sub.Tags))
		{
			return false;
		}
		if (ApplyDecodedType(*subType, sub.Type, sub.Pending, sub.Flags, sub.Tags))
		{
			Out.Flags |= ERecordFlags::StaleTags;
		}
		if (subType->bThroughRedirect && subType->Reflected)
		{
			Out.Flags |= ERecordFlags::LoadedThroughRedirect;   // a renamed row type: the record (not the row) was read through it
		}
	}
	uint32 edgeCount = 0u;
	if (!ReadCount(Reader, 36u, edgeCount))
	{
		return false;
	}
	Out.Edges.resize(edgeCount);
	for (SEdgeDecl& edge : Out.Edges)
	{
		uint32 expected = 0u;
		if (!ReadU64(Reader, edge.FromSub) || !ReadGuid(Reader, edge.Target.Guid) || !ReadU64(Reader, edge.Target.SubId)
			|| !Reader.ReadText(edge.TargetPath) || !ReadFlags(Reader, edge.Flags) || !Reader.ReadText(edge.FieldPath)
			|| !ReadU32Varint(Reader, expected) || expected > Types.size() || !Reader.ReadText(edge.TargetName))
		{
			return false;
		}
		edge.ExpectedType =
			expected != 0u && Types[expected - 1u].Reflected ? *Types[expected - 1u].Reflected : reflect::InvalidTypeId;
	}
	RestoreExpectedTypes(Out);   // an expected type this process cannot name, or stored as none, named by the field again
	uint32 aliasCount = 0u;
	if (!ReadTexts(Reader, Out.Companions) || !ReadCount(Reader, 24u, aliasCount))
	{
		return false;
	}
	Out.Aliases.resize(aliasCount);
	for (SAssetId& alias : Out.Aliases)
	{
		if (!ReadGuid(Reader, alias.Guid) || !ReadU64(Reader, alias.SubId))
		{
			return false;
		}
	}
	FString rowType;
	uint32 bundleCount = 0u;
	if (!ReadTexts(Reader, Out.FormerPaths) || !ReadTexts(Reader, Out.FormerNames) || !Reader.ReadText(rowType)
		|| !ReadCount(Reader, 3u, bundleCount))
	{
		return false;
	}
	if (!rowType.IsEmpty())
	{
		if (const reflect::STypeLookup found = reflect::CTypeRegistry::Get().Find(rowType);
			IsBoundRecordType(found.Type))
		{
			Out.RowType = found.Type;
			Out.Flags |= found.bThroughRedirect ? ERecordFlags::LoadedThroughRedirect : ERecordFlags::None;
		}
		else
		{
			Out.PendingRowType = std::move(rowType);
		}
	}
	Out.Bundles.resize(bundleCount);
	for (SBundleDecl& bundle : Out.Bundles)
	{
		if (!Reader.ReadText(bundle.Bundle) || !Reader.ReadText(bundle.FieldPath) || !ReadU32Varint(Reader, bundle.Edge)
			|| bundle.Edge >= Out.Edges.size() || !IsBundleEdge(Out.Edges[bundle.Edge].Flags))
		{
			return false;
		}
	}
	return true;
}

/**
 * A main-thread step's result (SComputedTagsSet), its own item kind of the delta encoding (journal format 6): the record's
 * path, its type and row type by stable name with the TagSchemaHash and (format 7) the writing process's (configuration
 * id, CodeStamp) pair the tags were computed under (an empty name: no row type), the record's computed tags and each
 * row's (SubId, tags). Decoding resolves the names as the record decode does: an item whose type this process lacks, or
 * has with another TagSchemaHash or another stamp for this configuration, does not apply (OutApplies false) and its
 * record stays StaleTags, as the journal stored its TagsPending; one that applies is bReplayed.
 */
void AppendComputedTypeName (std::vector<uint8>& Out, reflect::TypeId Type)
{
	const bool bType = IsRecordType(Type);
	AppendText(Out, bType ? GetTypeName(Type) : FStringView());
	AppendLittleEndian(Out, bType ? ComputeTagSchemaHash(Type) : 0u, 8u);
	AppendTypeStamps(Out, bType ? StampForThisConfiguration(STypeStamps {}, Type) : STypeStamps {});
}

void AppendComputedTags (std::vector<uint8>& Out, const SComputedTagsSet& Computed)
{
	AppendText(Out, Computed.FileMountPath);
	AppendComputedTypeName(Out, Computed.Type);
	AppendComputedTypeName(Out, Computed.RowType);
	AppendTags(Out, Computed.Tags);
	AppendVarint(Out, Computed.Rows.size());
	for (const SComputedTagRow& row : Computed.Rows)
	{
		AppendLittleEndian(Out, row.SubId, 8u);
		AppendTags(Out, row.Tags);
	}
}

// The TypeId of a stored name with the same TagSchemaHash and this configuration's stamp; InvalidTypeId for an empty
// name. False: it does not resolve so.
bool ResolveComputedTypeName (CByteReader& Reader, reflect::TypeId& OutType, bool& bOutResolves)
{
	FString name;
	uint64 hash = 0u;
	STypeStamps stamps;
	if (!Reader.ReadText(name) || !ReadU64(Reader, hash) || !ReadTypeStamps(Reader, stamps))
	{
		return false;
	}
	OutType = reflect::InvalidTypeId;
	if (name.IsEmpty())
	{
		return true;
	}
	const reflect::STypeLookup found = reflect::CTypeRegistry::Get().Find(name);
	if (IsBoundRecordType(found.Type) && ComputeTagSchemaHash(found.Type) == hash
		&& IsTypeStampCurrent(stamps, found.Type))
	{
		OutType = found.Type;
	}
	else
	{
		bOutResolves = false;
	}
	return true;
}

bool ReadComputedTags (CByteReader& Reader, SComputedTagsSet& Out, bool& bOutApplies)
{
	bOutApplies = true;
	uint32 rowCount = 0u;
	if (!Reader.ReadText(Out.FileMountPath) || !ResolveComputedTypeName(Reader, Out.Type, bOutApplies)
		|| !ResolveComputedTypeName(Reader, Out.RowType, bOutApplies) || !ReadTags(Reader, Out.Tags)
		|| !ReadCount(Reader, 9u, rowCount))
	{
		return false;
	}
	Out.Rows.resize(rowCount);
	for (SComputedTagRow& row : Out.Rows)
	{
		if (!ReadU64(Reader, row.SubId) || !ReadTags(Reader, row.Tags))
		{
			return false;
		}
	}
	bOutApplies = bOutApplies && Out.Type != reflect::InvalidTypeId;
	Out.bReplayed = true;
	return true;
}

void AppendGuids (std::vector<uint8>& Out, const std::vector<SGuid>& Guids)
{
	AppendVarint(Out, Guids.size());
	for (const SGuid& guid : Guids)
	{
		AppendGuid(Out, guid);
	}
}

bool ReadGuids (CByteReader& Reader, std::vector<SGuid>& Out)
{
	uint32 count = 0u;
	if (!ReadCount(Reader, 16u, count))
	{
		return false;
	}
	Out.resize(count);
	for (SGuid& guid : Out)
	{
		if (!ReadGuid(Reader, guid))
		{
			return false;
		}
	}
	return true;
}


// ---------------- Frames ----------------

// The frames of one commit: its encoded delta in parts of at most PartBytes.
void AppendCommitFrames (std::vector<uint8>& Out, std::span<const uint8> Encoded, uint64 Revision)
{
	const size_t partCount = Encoded.empty() ? 1u : (Encoded.size() + PartBytes - 1u) / PartBytes;
	std::vector<uint8> payload;
	for (size_t part = 0u; part < partCount; ++part)
	{
		const size_t begin = part * PartBytes;
		const size_t size = (std::min)(PartBytes, Encoded.size() - begin);
		payload.clear();
		AppendLittleEndian(payload, Revision, 8u);
		AppendVarint(payload, part);
		AppendVarint(payload, partCount);
		binary::AppendRaw(payload, Encoded.subspan(begin, size));
		record_frames::AppendFrame(Out, KindCommit, payload);
	}
}


// One commit as read from its frames.
struct SCommitSpan
{
	uint64 Revision = 0u;
	size_t Begin = 0u;   // file offset of its first frame
	size_t End = 0u;     // past its last frame
	std::vector<uint8> Encoded;
};


/**
 * Walks the whole commits from Offset: calls Visit(SCommitSpan&&) for each, stops at the first frame that
 * fails its check, a frame of another kind, a part out of sequence or a commit cut short. Returns the offset
 * past the last whole commit.
 */
template <typename TVisit>
size_t ForEachCommit (std::span<const uint8> Bytes, size_t Offset, bool bKeepPayload, TVisit&& Visit)
{
	size_t validEnd = Offset;
	SCommitSpan commit;
	uint64 expectedParts = 0u;
	uint64 nextPart = 0u;
	while (Offset < Bytes.size())
	{
		const std::optional<record_frames::SFrame> frame = record_frames::ReadFrame(Bytes, Offset);
		if (!frame || frame->Kind != KindCommit)
		{
			break;
		}
		CByteReader reader(frame->Payload);
		uint64 revision = 0u;
		uint64 part = 0u;
		uint64 parts = 0u;
		if (!ReadU64(reader, revision) || !reader.ReadVarint(part) || !reader.ReadVarint(parts) || parts == 0u
			|| part != nextPart || (part > 0u && (parts != expectedParts || revision != commit.Revision)))
		{
			break;
		}
		if (part == 0u)
		{
			commit = SCommitSpan {};
			commit.Revision = revision;
			commit.Begin = Offset;
			expectedParts = parts;
		}
		if (bKeepPayload)
		{
			const std::span<const uint8> share = frame->Payload.subspan(reader.GetPosition());
			commit.Encoded.insert(commit.Encoded.end(), share.begin(), share.end());
		}
		Offset += frame->Size;
		nextPart = part + 1u;
		if (nextPart == expectedParts)
		{
			commit.End = Offset;
			validEnd = Offset;
			nextPart = 0u;
			Visit(std::move(commit));
		}
	}
	return validEnd;
}

std::vector<uint8> MakeHeader (const SGuid& ProjectId, uint64 Base)
{
	std::vector<uint8> header;
	header.reserve(JournalHeaderBytes);
	binary::AppendRaw(header, JournalMagic);
	AppendLittleEndian(header, JournalFormatVersion, 4u);
	AppendLittleEndian(header, 0u, 4u);
	AppendGuid(header, ProjectId);
	AppendLittleEndian(header, Base, 8u);
	return header;
}
}


void EncodeRegistryDelta (const SRegistryDelta& Delta, std::vector<uint8>& Out)
{
	AppendVarint(Out, Delta.Sequence);
	AppendVarint(Out, Delta.Mounts.size());
	for (const SMountUpsert& mount : Delta.Mounts)
	{
		AppendText(Out, mount.Name);
		Out.push_back(mount.bCaseSensitive ? 1u : 0u);
		AppendVarint(Out, mount.Id);
	}
	AppendTexts(Out, Delta.FolderRemoves);
	AppendTexts(Out, Delta.FileRemoves);
	AppendTexts(Out, Delta.RecordRemoves);
	AppendVarint(Out, Delta.RuleFileRemoves.size());
	for (const SRuleFileUpsert& ruleFile : Delta.RuleFileRemoves)
	{
		AppendRuleFile(Out, ruleFile);
	}
	AppendVarint(Out, Delta.ProblemClears.size());
	for (const SProblemsClear& clear : Delta.ProblemClears)
	{
		AppendText(Out, clear.MountPath);
		AppendEnum(Out, clear.Source);
	}
	AppendVarint(Out, Delta.FolderUpserts.size());
	for (const SFolderUpsert& folder : Delta.FolderUpserts)
	{
		AppendText(Out, folder.MountPath);
	}
	AppendVarint(Out, Delta.FileUpserts.size());
	for (const SFileUpsert& file : Delta.FileUpserts)
	{
		AppendText(Out, file.MountPath);
		AppendVarint(Out, file.Size);
		AppendSignedVarint(Out, file.MTime);
		AppendIdentity(Out, file.Identity);
		Out.push_back(file.ContentHash ? 1u : 0u);
		if (file.ContentHash)
		{
			binary::AppendHash(Out, *file.ContentHash);
		}
		AppendEnum(Out, file.Class);
		Out.push_back(file.Meta ? 1u : 0u);
		if (file.Meta)
		{
			AppendEnum(Out, file.Meta->State);
			AppendLittleEndian(Out, file.Meta->Hash, 8u);
		}
	}
	AppendVarint(Out, Delta.RuleFileUpserts.size());
	for (const SRuleFileUpsert& ruleFile : Delta.RuleFileUpserts)
	{
		AppendRuleFile(Out, ruleFile);
	}
	const CDeltaTypeNames types(Delta.RecordUpserts);
	types.Write(Out);
	AppendVarint(Out, Delta.RecordUpserts.size());
	for (const SRecordUpsert& record : Delta.RecordUpserts)
	{
		AppendRecord(Out, record, types);
	}
	AppendVarint(Out, Delta.Problems.size());
	for (const SProblemsSet& problems : Delta.Problems)
	{
		AppendText(Out, problems.Subject);
		AppendEnum(Out, problems.Source);
		AppendDiagnostics(Out, problems.Diagnostics);
	}
	AppendVarint(Out, Delta.MetaCopies.size());
	for (const SMetaCopy& copy : Delta.MetaCopies)
	{
		AppendGuid(Out, copy.Guid);
		AppendLittleEndian(Out, copy.Hash, 8u);
		binary::AppendSized(Out, copy.Bytes);
		AppendText(Out, copy.SourcePath);
	}
	AppendGuids(Out, Delta.MetaCopyRemoves);
	AppendVarint(Out, Delta.Tombstones.size());
	for (const STombstone& tombstone : Delta.Tombstones)
	{
		AppendGuid(Out, tombstone.Guid);
		AppendText(Out, tombstone.LastPath);
		binary::AppendHash(Out, tombstone.Hash);
		AppendIdentity(Out, tombstone.Identity);
		AppendSignedVarint(Out, tombstone.RemovedFileTime);
	}
	AppendGuids(Out, Delta.TombstoneRemoves);
	AppendVarint(Out, Delta.ComputedTags.size());
	for (const SComputedTagsSet& computed : Delta.ComputedTags)
	{
		AppendComputedTags(Out, computed);
	}
	AppendVarint(Out, Delta.ValidatedAtRevision);
}

std::optional<SRegistryDelta> DecodeRegistryDelta (std::span<const uint8> Bytes, TDecodedTypeCache* Cache);

std::optional<SRegistryDelta> DecodeRegistryDelta (std::span<const uint8> Bytes)
{
	return DecodeRegistryDelta(Bytes, nullptr);
}

std::optional<SRegistryDelta> DecodeRegistryDelta (std::span<const uint8> Bytes, TDecodedTypeCache* Cache)
{
	CByteReader reader(Bytes);
	SRegistryDelta delta;
	uint32 count = 0u;
	if (!reader.ReadVarint(delta.Sequence) || !ReadCount(reader, 3u, count))
	{
		return std::nullopt;
	}
	delta.Mounts.resize(count);
	for (SMountUpsert& mount : delta.Mounts)
	{
		uint8 caseSensitive = 0u;
		if (!reader.ReadText(mount.Name) || !reader.ReadU8(caseSensitive) || caseSensitive > 1u
			|| !ReadU16Varint(reader, mount.Id))
		{
			return std::nullopt;
		}
		mount.bCaseSensitive = caseSensitive != 0u;
	}
	if (!ReadTexts(reader, delta.FolderRemoves) || !ReadTexts(reader, delta.FileRemoves)
		|| !ReadTexts(reader, delta.RecordRemoves) || !ReadCount(reader, 10u, count))
	{
		return std::nullopt;
	}
	delta.RuleFileRemoves.resize(count);
	for (SRuleFileUpsert& ruleFile : delta.RuleFileRemoves)
	{
		if (!ReadRuleFile(reader, ruleFile))
		{
			return std::nullopt;
		}
	}
	if (!ReadCount(reader, 2u, count))
	{
		return std::nullopt;
	}
	delta.ProblemClears.resize(count);
	for (SProblemsClear& clear : delta.ProblemClears)
	{
		if (!reader.ReadText(clear.MountPath) || !ReadEnum(reader, EProblemSource::Lifecycle, clear.Source))
		{
			return std::nullopt;
		}
	}
	if (!ReadCount(reader, 1u, count))
	{
		return std::nullopt;
	}
	delta.FolderUpserts.resize(count);
	for (SFolderUpsert& folder : delta.FolderUpserts)
	{
		if (!reader.ReadText(folder.MountPath))
		{
			return std::nullopt;
		}
	}
	if (!ReadCount(reader, 30u, count))
	{
		return std::nullopt;
	}
	delta.FileUpserts.resize(count);
	for (SFileUpsert& file : delta.FileUpserts)
	{
		uint8 hasHash = 0u;
		if (!reader.ReadText(file.MountPath) || !reader.ReadVarint(file.Size) || !ReadSignedVarint(reader, file.MTime)
			|| !ReadIdentity(reader, file.Identity) || !reader.ReadU8(hasHash) || hasHash > 1u)
		{
			return std::nullopt;
		}
		if (hasHash != 0u)
		{
			hash::SContentHash contentHash;
			if (!reader.ReadHash(contentHash))
			{
				return std::nullopt;
			}
			file.ContentHash = contentHash;
		}
		uint8 hasMeta = 0u;
		if (!ReadEnum(reader, EFileClass::Meta, file.Class) || !reader.ReadU8(hasMeta) || hasMeta > 1u)
		{
			return std::nullopt;
		}
		if (hasMeta != 0u)
		{
			SFileMetaState meta;
			if (!ReadEnum(reader, EMetaState::MissingMeta, meta.State) || !ReadU64(reader, meta.Hash))
			{
				return std::nullopt;
			}
			file.Meta = meta;
		}
	}
	if (!ReadCount(reader, 10u, count))
	{
		return std::nullopt;
	}
	delta.RuleFileUpserts.resize(count);
	for (SRuleFileUpsert& ruleFile : delta.RuleFileUpserts)
	{
		if (!ReadRuleFile(reader, ruleFile))
		{
			return std::nullopt;
		}
	}
	TDecodedTypes types;
	if (!ReadTypeNames(reader, types, Cache) || !ReadCount(reader, 37u, count))
	{
		return std::nullopt;
	}
	delta.RecordUpserts.resize(count);
	for (SRecordUpsert& record : delta.RecordUpserts)
	{
		if (!ReadRecord(reader, types, record))
		{
			return std::nullopt;
		}
	}
	if (!ReadCount(reader, 3u, count))
	{
		return std::nullopt;
	}
	delta.Problems.resize(count);
	for (SProblemsSet& problems : delta.Problems)
	{
		if (!reader.ReadText(problems.Subject) || !ReadEnum(reader, EProblemSource::Lifecycle, problems.Source)
			|| !ReadDiagnostics(reader, problems.Diagnostics))
		{
			return std::nullopt;
		}
	}
	if (!ReadCount(reader, 26u, count))
	{
		return std::nullopt;
	}
	delta.MetaCopies.resize(count);
	for (SMetaCopy& copy : delta.MetaCopies)
	{
		std::span<const uint8> bytes;
		if (!ReadGuid(reader, copy.Guid) || !ReadU64(reader, copy.Hash) || !reader.ReadSized(bytes)
			|| !reader.ReadText(copy.SourcePath))
		{
			return std::nullopt;
		}
		copy.Bytes.assign(bytes.begin(), bytes.end());
	}
	if (!ReadGuids(reader, delta.MetaCopyRemoves) || !ReadCount(reader, 62u, count))
	{
		return std::nullopt;
	}
	delta.Tombstones.resize(count);
	for (STombstone& tombstone : delta.Tombstones)
	{
		if (!ReadGuid(reader, tombstone.Guid) || !reader.ReadText(tombstone.LastPath)
			|| !reader.ReadHash(tombstone.Hash) || !ReadIdentity(reader, tombstone.Identity)
			|| !ReadSignedVarint(reader, tombstone.RemovedFileTime))
		{
			return std::nullopt;
		}
	}
	if (!ReadGuids(reader, delta.TombstoneRemoves) || !ReadCount(reader, 4u, count))
	{
		return std::nullopt;
	}
	delta.ComputedTags.reserve(count);
	for (uint32 i = 0u; i < count; ++i)
	{
		SComputedTagsSet computed;
		bool bApplies = false;
		if (!ReadComputedTags(reader, computed, bApplies))
		{
			return std::nullopt;
		}
		if (bApplies)
		{
			delta.ComputedTags.push_back(std::move(computed));
		}
	}
	if (!reader.ReadVarint(delta.ValidatedAtRevision) || !reader.IsAtEnd())
	{
		return std::nullopt;
	}
	return delta;
}

SRegistryDelta FilterDeltaByMount (const SRegistryDelta& Delta, TFunctionRef<bool(FStringView MountName)> Keep)
{
	SRegistryDelta out;
	out.Sequence = Delta.Sequence;
	out.ValidatedAtRevision = Delta.ValidatedAtRevision;
	const auto keepPath = [&] (FStringView Path) { return Keep(GetMountNameOf(Path)); };
	for (const SMountUpsert& mount : Delta.Mounts)
	{
		if (Keep(mount.Name))
		{
			out.Mounts.push_back(mount);
		}
	}
	const auto copyPaths = [&] (const std::vector<FString>& From, std::vector<FString>& To)
	{
		for (const FString& path : From)
		{
			if (keepPath(path))
			{
				To.push_back(path);
			}
		}
	};
	copyPaths(Delta.FolderRemoves, out.FolderRemoves);
	copyPaths(Delta.FileRemoves, out.FileRemoves);
	copyPaths(Delta.RecordRemoves, out.RecordRemoves);
	for (const SRuleFileUpsert& ruleFile : Delta.RuleFileRemoves)
	{
		if (Keep(ruleFile.MountName))
		{
			out.RuleFileRemoves.push_back(ruleFile);
		}
	}
	for (const SProblemsClear& clear : Delta.ProblemClears)
	{
		if (keepPath(clear.MountPath))
		{
			out.ProblemClears.push_back(clear);
		}
	}
	for (const SFolderUpsert& folder : Delta.FolderUpserts)
	{
		if (keepPath(folder.MountPath))
		{
			out.FolderUpserts.push_back(folder);
		}
	}
	for (const SFileUpsert& file : Delta.FileUpserts)
	{
		if (keepPath(file.MountPath))
		{
			out.FileUpserts.push_back(file);
		}
	}
	for (const SRuleFileUpsert& ruleFile : Delta.RuleFileUpserts)
	{
		if (Keep(ruleFile.MountName))
		{
			out.RuleFileUpserts.push_back(ruleFile);
		}
	}
	for (const SRecordUpsert& record : Delta.RecordUpserts)
	{
		if (keepPath(record.FileMountPath))
		{
			out.RecordUpserts.push_back(record);
		}
	}
	for (const SProblemsSet& problems : Delta.Problems)
	{
		if (keepPath(problems.Subject))
		{
			out.Problems.push_back(problems);
		}
	}
	for (const SMetaCopy& copy : Delta.MetaCopies)
	{
		if (keepPath(copy.SourcePath))
		{
			out.MetaCopies.push_back(copy);
		}
	}
	for (const STombstone& tombstone : Delta.Tombstones)
	{
		if (keepPath(tombstone.LastPath))
		{
			out.Tombstones.push_back(tombstone);
		}
	}
	out.MetaCopyRemoves = Delta.MetaCopyRemoves;
	out.TombstoneRemoves = Delta.TombstoneRemoves;
	for (const SComputedTagsSet& computed : Delta.ComputedTags)
	{
		if (keepPath(computed.FileMountPath))
		{
			out.ComputedTags.push_back(computed);
		}
	}
	return out;
}

SJournalContents ReadJournal (const std::filesystem::path& Path, bool bDecode)
{
	FRT_CPU_SCOPE("Assets.Journal.Read");
	SJournalContents contents;
	std::error_code ec;
	if (!std::filesystem::exists(Path, ec))
	{
		return contents;
	}
	contents.bFound = true;
	FString error;
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path, &error);
	if (!bytes)
	{
		contents.Message = std::move(error);
		return contents;
	}
	contents.FileBytes = bytes->size();
	CByteReader header(*bytes);
	uint64 version = 0u;
	uint64 reserved = 0u;
	if (!header.Expect(JournalMagic) || !header.ReadLittleEndian(version, 4u) || !header.ReadLittleEndian(reserved, 4u)
		|| !ReadGuid(header, contents.ProjectId) || !ReadU64(header, contents.JournalBase))
	{
		contents.Message = "not a registry journal";
		return contents;
	}
	if (version != JournalFormatVersion)
	{
		contents.Message = FString::Format("journal format {} (this build reads {})", version, JournalFormatVersion);
		return contents;
	}
	contents.bHeaderValid = true;
	bool bDecodeFailed = false;
	size_t decodedEnd = JournalHeaderBytes;
	TDecodedTypeCache typeCache;
	/**
	 * Revisions are each process's own, and a journal that the next process goes on with holds the commits of several. Within one
	 * they rise, so where they do not, another's commits begin (run); a view from before those is what that process had loaded,
	 * all the commits before them. They may also rise into another's: a process begins at the base plus what it replayed, below
	 * the last one's end when that one made commits without a frame or with nothing to replay (the mounts of its start), but
	 * above it when another file's snapshot is newer or a type table was refreshed first. There the search over both is right:
	 * the first commit of every start is its mounts', journaled, and no validator gets a view from before it
	 * (CAssetRegistry::OnLoaded), so each view of the later process is newer than every commit of the earlier. A view older than
	 * the last mounts in the run (start) fits no process, and is not named.
	 */
	size_t run = 0u;
	size_t start = 0u;
	const size_t validEnd = ForEachCommit(*bytes, JournalHeaderBytes, bDecode, [&] (SCommitSpan&& Commit)
	{
		if (bDecodeFailed)
		{
			return;
		}
		if (bDecode)
		{
			std::optional<SRegistryDelta> delta = DecodeRegistryDelta(Commit.Encoded, &typeCache);
			if (!delta)
			{
				bDecodeFailed = true;   // deltas build on each other: nothing after this one is replayed
				return;
			}
			// The validators' view against the commit's own revision, in the journal's numbering, which the replaying
			// store does not share: it can make the view again from the commits it replays, by their number.
			const uint64 validated = delta->ValidatedAtRevision;
			const auto first = contents.Revisions.begin();
			const size_t index = contents.Revisions.size();
			run = index != 0u && Commit.Revision <= contents.Revisions.back() ? index : run;
			start = !delta->Mounts.empty() ? index : start;
			const size_t seen = validated != 0u
				? static_cast<size_t>(
					std::upper_bound(first + static_cast<ptrdiff_t>(run), contents.Revisions.end(), validated)
					- first)
				: index;
			contents.ValidatedAfter.push_back(
				validated != 0u && (validated < contents.JournalBase || seen < start)
					? ViewBeforeJournal
					: static_cast<uint32>(seen));
			delta->ValidatedAtRevision =
				validated != 0u && validated + 1u < Commit.Revision ? ValidatedBeforeAnEarlierCommit : 0u;
			contents.Deltas.push_back(std::move(*delta));
		}
		contents.Revisions.push_back(Commit.Revision);
		decodedEnd = Commit.End;
	});
	contents.ValidBytes = bDecodeFailed ? decodedEnd : validEnd;
	contents.bTornTail = contents.ValidBytes < contents.FileBytes;
	if (bDecodeFailed)
	{
		contents.Message = "a commit's delta does not decode; it and everything after it were dropped";
	}
	else if (contents.bTornTail)
	{
		contents.Message = FString::Format(
			"{} bytes after the last whole commit were dropped (a torn tail)",
			contents.FileBytes - contents.ValidBytes);
	}
	return contents;
}


// ---------------- CRegistryJournal ----------------

bool CRegistryJournal::Open (
	const std::filesystem::path& InPath,
	const SGuid& InProjectId,
	std::optional<uint64> ContinueFrom,
	std::vector<FString> InMountNames,
	FString* OutError)
{
	Close();
	Path = InPath;
	ProjectId = InProjectId;
	MountNames = std::move(InMountNames);
	Stats = SJournalStats {};
	++Generation;

	if (ContinueFrom)
	{
		// Decoded, so its valid end is where the load stops too: a commit whose frames pass but whose delta does
		// not decode is cut off with everything after it, or this process's appends would never be replayed.
		const SJournalContents contents = ReadJournal(Path, true);
		if (contents.bHeaderValid && contents.ProjectId == ProjectId && contents.JournalBase == *ContinueFrom)
		{
			JournalBase = *ContinueFrom;
			if (contents.bTornTail)
			{
				// Cut the torn tail off first: a commit appended after garbage would never be read.
				const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path, OutError);
				if (!bytes || bytes->size() < contents.ValidBytes
					|| !platform::WriteFileAtomic(
						Path, std::span<const uint8>(*bytes).first(static_cast<size_t>(contents.ValidBytes)), true,
						OutError))
				{
					return false;
				}
			}
			return File.Open(Path, true, OutError);
		}
	}
	return StartNew(ContinueFrom.value_or(0u), {}, OutError);
}

void CRegistryJournal::Close () noexcept
{
	File.Close();
	std::vector<uint8>().swap(OwnFrames);
	bBroken = false;
	++Generation;
}

bool CRegistryJournal::StartNew (uint64 Base, std::span<const uint8> Frames, FString* OutError)
{
	File.Close();
	std::vector<uint8> bytes = MakeHeader(ProjectId, Base);
	binary::AppendRaw(bytes, Frames);
	// In place and unflushed (WriteFileBytes, not WriteFileAtomic): the journal never survives a power loss
	// anyway (its appends are not flushed either), and a write cut short leaves an empty file, a foreign header
	// or a torn tail - a journal the load ignores or shortens, which costs a rescan, never a wrong load. It keeps
	// Restart, which runs on the owner thread after every full write, free of a flush.
	if (!platform::WriteFileBytes(Path, bytes, true, OutError) || !File.Open(Path, true, OutError))
	{
		File.Close();
		return false;
	}
	JournalBase = Base;
	return true;
}

bool CRegistryJournal::Keeps (FStringView MountName) const noexcept
{
	return MountNames.empty()
		|| std::any_of(
			MountNames.begin(), MountNames.end(), [&] (const FString& Name) { return Name.View() == MountName; });
}

bool CRegistryJournal::Append (const SRegistryDelta& Delta, uint64 Revision, FString* OutError)
{
	FRT_CPU_SCOPE("Assets.Journal.Append");
	const uint64 start = platform::ReadTimestamp();
	if (!File.IsOpen() && !bBroken)
	{
		if (OutError != nullptr)
		{
			*OutError = "the registry journal is not open";
		}
		return false;
	}
	std::vector<uint8> encoded;
	if (MountNames.empty())
	{
		if (Delta.IsEmpty())
		{
			return true;
		}
		EncodeRegistryDelta(Delta, encoded);
	}
	else
	{
		const SRegistryDelta part =
			FilterDeltaByMount(Delta, [this] (FStringView MountName) { return Keeps(MountName); });
		if (part.IsEmpty())
		{
			return true;
		}
		EncodeRegistryDelta(part, encoded);
	}
	std::vector<uint8> frames;
	frames.reserve(encoded.size() + 64u);
	AppendCommitFrames(frames, encoded, Revision);
	// Kept in memory whether or not it reaches the file: Restart writes the next journal from these.
	binary::AppendRaw(OwnFrames, frames);
	if (bBroken)
	{
		if (OutError != nullptr)
		{
			*OutError =
				"the registry journal is broken by an earlier failed append; the commit is kept in memory until the next full write";
		}
		return false;
	}
	bool bWritten = false;
	if (FailAppendAfterBytes < frames.size())
	{
		(void)File.Append(std::span<const uint8>(frames).first(FailAppendAfterBytes), nullptr);
		FailAppendAfterBytes = ~size_t(0);
		if (OutError != nullptr)
		{
			*OutError = "the write was cut short (injected)";
		}
	}
	else
	{
		bWritten = File.Append(frames, OutError);
	}
	if (!bWritten)
	{
		// Part of the frames may be in the file: whatever is appended after them would never be read (the reader
		// stops at the first bad frame), so nothing more is written until a full write starts a new journal.
		File.Close();
		bBroken = true;
		++Stats.FailedAppends;
		return false;
	}
	++Stats.Commits;
	Stats.Bytes += frames.size();
	Stats.LastAppendMs = platform::TimestampToMilliseconds(platform::ReadTimestamp() - start);
	return true;
}

bool CRegistryJournal::Restart (uint64 Base, FString* OutError)
{
	FRT_CPU_SCOPE("Assets.Journal.Restart");
	const uint64 start = platform::ReadTimestamp();
	// This process's commits after the snapshot's view (the worker wrote it while the owner kept committing),
	// from memory: nothing is read back, and a commit that never reached the file (a broken journal) is kept.
	std::vector<uint8> kept;
	ForEachCommit(OwnFrames, 0u, false, [&] (SCommitSpan&& Commit)
	{
		if (Commit.Revision > Base)
		{
			binary::AppendRaw(kept, std::span<const uint8>(OwnFrames).subspan(Commit.Begin, Commit.End - Commit.Begin));
		}
	});
	const uint64 written = platform::ReadTimestamp();
	++Generation;
	if (!StartNew(Base, kept, OutError))
	{
		// The commits stay in memory; the next full write tries again.
		bBroken = true;
		return false;
	}
	OwnFrames = std::move(kept);
	bBroken = false;
	++Stats.Restarts;
	const uint64 end = platform::ReadTimestamp();
	Stats.LastRestartMs = platform::TimestampToMilliseconds(end - start);
	Stats.LastRestartFileMs = platform::TimestampToMilliseconds(end - written);
	Stats.LastRestartWorkerMs = 0.0;
	return true;
}

CJournalRestart CRegistryJournal::BeginRestart (uint64 Base)
{
	const uint64 start = platform::ReadTimestamp();
	CJournalRestart restart;
	restart.Path = Path;
	restart.ProjectId = ProjectId;
	restart.Base = Base;
	restart.Generation = Generation;
	restart.CoveredBytes = OwnFrames.size();
	ForEachCommit(OwnFrames, 0u, false, [&] (SCommitSpan&& Commit)
	{
		if (Commit.Revision > Base)
		{
			binary::AppendRaw(
				restart.Frames, std::span<const uint8>(OwnFrames).subspan(Commit.Begin, Commit.End - Commit.Begin));
		}
	});
	BeginRestartMs = platform::TimestampToMilliseconds(platform::ReadTimestamp() - start);
	return restart;
}

bool CJournalRestart::Prepare (FString* OutError)
{
	FRT_CPU_SCOPE("Assets.Journal.PrepareRestart");
	const uint64 start = platform::ReadTimestamp();
	bPrepared = false;
	std::filesystem::path side = Path;
	side += ".next";
	std::vector<uint8> bytes = MakeHeader(ProjectId, Base);
	binary::AppendRaw(bytes, Frames);
	// Written unflushed beside the journal (StartNew's reasoning), then renamed over it: the owner keeps
	// appending to the journal it has open until FinishRestart, and those appends land in the old file, which
	// the rename (POSIX semantics: the old handle shares delete) leaves to that handle.
	if (!platform::WriteFileBytes(side, bytes, true, OutError) || !platform::ReplaceFileAtomic(side, Path, OutError)
		|| !File.Open(Path, true, OutError))
	{
		File.Close();
		(void)platform::RemoveFile(side);
		PrepareMs = platform::TimestampToMilliseconds(platform::ReadTimestamp() - start);
		return false;
	}
	bPrepared = true;
	PrepareMs = platform::TimestampToMilliseconds(platform::ReadTimestamp() - start);
	return true;
}

bool CRegistryJournal::FinishRestart (CJournalRestart&& Prepared, FString* OutError)
{
	FRT_CPU_SCOPE("Assets.Journal.FinishRestart");
	const uint64 start = platform::ReadTimestamp();
	if (Prepared.Generation != Generation || Prepared.Path != Path)
	{
		if (OutError != nullptr)
		{
			*OutError = "the journal was reopened or restarted since this restart began";
		}
		return false;
	}
	if (!Prepared.bPrepared)
	{
		const double workerMs = Prepared.PrepareMs;
		const bool bRestarted = Restart(Prepared.Base, OutError);
		Stats.LastRestartWorkerMs = workerMs;
		return bRestarted;
	}
	// The commits after the view, from memory; those made since BeginRestart went into the replaced file.
	std::vector<uint8> kept;
	ForEachCommit(OwnFrames, 0u, false, [&] (SCommitSpan&& Commit)
	{
		if (Commit.Revision > Prepared.Base)
		{
			binary::AppendRaw(kept, std::span<const uint8>(OwnFrames).subspan(Commit.Begin, Commit.End - Commit.Begin));
		}
	});
	const std::span<const uint8> later =
		std::span<const uint8>(OwnFrames).subspan((std::min)(Prepared.CoveredBytes, OwnFrames.size()));
	const uint64 fileStart = platform::ReadTimestamp();
	++Generation;
	// A swap, not a move-assign that would close the old handle here: that close frees the replaced, unlinked file, and
	// file-system filters do their work in it, which can take milliseconds of the owner's frame. The caller drops it.
	platform::CAppendFile replaced = std::move(File);
	File = std::move(Prepared.File);
	Prepared.File = std::move(replaced);
	JournalBase = Prepared.Base;
	if (!later.empty() && !File.Append(later, OutError))
	{
		// Part of them may be in the file: as a failed Append, nothing more is written until the next restart.
		File.Close();
		OwnFrames = std::move(kept);
		bBroken = true;
		++Stats.FailedAppends;
		return false;
	}
	const uint64 end = platform::ReadTimestamp();
	OwnFrames = std::move(kept);
	bBroken = false;
	++Stats.Restarts;
	Stats.LastRestartMs = BeginRestartMs + platform::TimestampToMilliseconds(end - start);
	Stats.LastRestartFileMs = platform::TimestampToMilliseconds(end - fileStart);
	Stats.LastRestartWorkerMs = Prepared.PrepareMs;
	return true;
}
}
