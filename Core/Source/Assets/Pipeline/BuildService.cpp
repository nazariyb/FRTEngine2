#include "Assets/Pipeline/BuildServiceImpl.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iterator>
#include <map>
#include <set>
#include <thread>
#include <utility>

#include "Asserts.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetTypes.h"
#include "Assets/BuilderGuard.h"
#include "Assets/ByteStream.h"
#include "Assets/Editing/DocumentSnapshot.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/KeyWriter.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/MountPaths.h"
#include "Assets/OwnerLock.h"
#include "Assets/Pipeline/BuilderRegistry.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Targets.h"
#include "Assets/Tools/ExternalTool.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Tools/ToolLabelIndex.h"
#include "Containers/StringMap.h"
#include "Hash/Compression.h"
#include "Jobs/WorkerPool.h"
#include "Log/Log.h"
#include "Platform/FileSystem.h"
#include "Platform/Module.h"
#include "Platform/Platform.h"
#include "Platform/Timestamp.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
namespace
{
using binary::AppendHash;
using binary::AppendSized;
using binary::AppendText;
using binary::AppendVarint;
using binary::CByteReader;
}


namespace build_service
{
FString ToHex64 (uint64 Value)
{
	return FString::Format("{:016x}", Value);
}

FString MakeStoreKey (SAssetId64 Id)
{
	return FString::Format("A:{}", ToHex64(Id.Value));
}

FString MakeTranslateKey (SAssetId64 RecordId)
{
	return FString::Format("I:{}", ToHex64(RecordId.Value));
}

FString MakeTransientKey (SAssetId64 Id, uint64 Revision)
{
	return FString::Format("T:{}:{}", ToHex64(Id.Value), Revision);
}


namespace
{
std::optional<SAssetId64> ParseId64 (FStringView Hex)
{
	if (Hex.Len() != 16u)
	{
		return std::nullopt;
	}
	uint64 value = 0u;
	for (const char c : Hex)
	{
		const uint64 digit = c >= '0' && c <= '9' ? static_cast<uint64>(c - '0')
			: c >= 'a' && c <= 'f' ? static_cast<uint64>(c - 'a' + 10)
			: 99u;
		if (digit > 15u)
		{
			return std::nullopt;
		}
		value = value << 4u | digit;
	}
	return SAssetId64 { value };
}
}


std::optional<SAssetId64> ParseStoreKey (FStringView Key)
{
	FStringView rest = Key;
	return rest.RemoveFromStart("A:") ? ParseId64(rest) : std::nullopt;
}

std::optional<SAssetId64> ParseTranslateKey (FStringView Key)
{
	FStringView rest = Key;
	return rest.RemoveFromStart("I:") ? ParseId64(rest) : std::nullopt;
}

bool HasStepKey (FStringView Text, uint32 At)
{
	const char* const data = Text.GetData() + At;
	return Text.Len() - At >= kStepKeyLength && (data[0] == 'A' || data[0] == 'I') && data[1] == ':'
		&& std::all_of(
			data + 2, data + kStepKeyLength,
			[] (char Ch) { return (Ch >= '0' && Ch <= '9') || (Ch >= 'a' && Ch <= 'f'); });
}

std::vector<FString> FindStepKeys (FStringView Text)
{
	std::vector<FString> keys;
	for (uint32 at = 0u; at < Text.Len(); ++at)
	{
		if (HasStepKey(Text, at))
		{
			keys.emplace_back(Text.Mid(at, kStepKeyLength));
		}
	}
	return keys;
}

FString DescribeFailedInput (FStringView Key)
{
	return FString::Format("its input '{}' failed", Key);
}

std::optional<SUpstreamInputName> ParseUpstreamInputName (FStringView Name)
{
	SUpstreamInputName parsed;
	FStringView rest = Name;
	parsed.bTranslate = rest.RemoveFromStart("I:");
	const std::optional<SAssetId64> id = ParseId64(rest.ConsumeToken('/'));
	if (!id)
	{
		return std::nullopt;
	}
	parsed.Id = *id;
	parsed.Value = rest;
	return parsed;
}

bool HasAllIdentity (const platform::SFileIdentity& A, const platform::SFileIdentity& B) noexcept
{
	return std::memcmp(A.Bytes, B.Bytes, sizeof(A.Bytes)) == 0;
}

hash::SContentHash HashReadRules (const reflect::CTypeRegistry& Types, const reflect::STypeInfo& Type)
{
	std::vector<uint8> bytes;
	const auto append =
		[&bytes] (FStringView Owner, FStringView Name, std::span<const FStringView> FormerNames, bool bIndexed)
	{
		if (FormerNames.empty() && !bIndexed)
		{
			return;
		}
		AppendText(bytes, Owner);
		AppendText(bytes, Name);
		bytes.push_back(bIndexed ? uint8 { 1u } : uint8 { 0u });
		AppendVarint(bytes, FormerNames.size());
		for (const FStringView former : FormerNames)
		{
			AppendText(bytes, former);
		}
	};
	// Each type once, in an order the descriptors alone decide: TypeIds are this process's.
	std::vector<const reflect::STypeInfo*> visited;
	std::vector<const reflect::STypeInfo*> stack { &Type };
	while (!stack.empty())
	{
		const reflect::STypeInfo* const node = stack.back();
		stack.pop_back();
		if (node == nullptr || std::find(visited.begin(), visited.end(), node) != visited.end())
		{
			continue;
		}
		visited.push_back(node);
		for (const reflect::SEnumEntryInfo& entry : node->EnumEntries)
		{
			append(node->Name, entry.Name, entry.FormerNames, false);
		}
		for (const reflect::SFieldInfo& field : node->Fields)
		{
			if (!reflect::HasAnyFlags(field.Flags, reflect::EFieldFlags::Transient | reflect::EFieldFlags::EditorOnly))
			{
				append(
					node->Name, field.Name, field.FormerNames,
					reflect::HasAnyFlags(field.Flags, reflect::EFieldFlags::RuntimeIndex));
				stack.push_back(Types.Get(field.Type));
			}
		}
		stack.push_back(Types.Get(node->Element));
		stack.push_back(Types.Get(node->Base));
	}
	return bytes.empty() ? hash::SContentHash {} : hash::HashContent(bytes);
}

const reflect::STypeInfo* FindBoundType (FStringView TypeName)
{
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	const reflect::STypeLookup lookup = types.Find(TypeName);
	const reflect::STypeInfo* const info = lookup.Type != reflect::InvalidTypeId ? types.Get(lookup.Type) : nullptr;
	return info != nullptr && info->bBound && info->bFinalized ? info : nullptr;
}
}


namespace
{
// ---------------- Names and keys ----------------


FString MakeCheckKey (SAssetId64 Id)
{
	return FString::Format("D:{}", ToHex64(Id.Value));
}

FString MakeTranslateCheckKey (SAssetId64 RecordId)
{
	return FString::Format("D:I:{}", ToHex64(RecordId.Value));
}

// The record id of a "D:I:<id64>" key; nullopt for any other key.
std::optional<SAssetId64> ParseTranslateCheckKey (FStringView Key)
{
	FStringView rest = Key;
	return rest.RemoveFromStart("D:I:") ? ParseId64(rest) : std::nullopt;
}


FString MakeUpstreamInputName (SAssetId64 Id, bool bTranslate, FStringView Value)
{
	return FString::Format("{}{}/{}", bTranslate ? "I:" : "", ToHex64(Id.Value), Value);
}

// ---------------- External tools (M9c decisions 16-18, 22-24) ----------------

// The admission class of the steps that run the external tool Tool (decision 17: at most its SToolStatus::ProcessLimit at
// once, so at most that many workers are ever blocked in it), and the one class of every builder that is not thread-safe
// (SAssetBuilderInfo::bThreadSafe false: one step at a time).
FString MakeToolAdmissionClass (FStringView Tool)
{
	return FString::Format("tool:{}", Tool);
}

constexpr FStringLiteral SerialAdmissionClass = "serial";


// The identity a key holds and the one a result came from are the same tool (decision 16): its version string, its script's
// hash and its bridge's version - never where the executable was found.
bool IsSameToolIdentity (const SToolIdentity& A, const SToolIdentity& B) noexcept
{
	return A.Version == B.Version && A.ScriptHash == B.ScriptHash && A.BridgeVersion == B.BridgeVersion;
}

// The tool's verdict line (decision 24): "<Name> <Version>", its whole identity string.
FString MakeToolVerdict (FStringView Tool, const SToolIdentity& Identity)
{
	return FString::Format("{} {}", Tool, Identity.Version);
}


// FILETIME ticks (100 ns since 1601-01-01 UTC) of 1970-01-01 UTC: the export script's os.stat counts st_mtime_ns from there.
constexpr int64 UnixEpochFileTime = 116444736000000000ll;

// Whether a read's stamp is the stat the tool reported for the file before it read it (SToolInput: os.stat's st_size,
// st_mtime_ns and st_ino, the low 64 bits of the file id - SFileIdentity's bytes 8 to 15, little-endian).
bool IsReportedStat (const SBuildFileStamp& Stamp, const SToolInput& Input) noexcept
{
	uint64 index = 0u;
	std::memcpy(&index, Stamp.Identity.Bytes + 8u, sizeof(index));
	return Input.bExists && Stamp.Size == Input.Size
		&& Stamp.LastWriteTime == Input.LastWriteTimeNs / 100 + UnixEpochFileTime && index == Input.FileIndex;
}

bool IsSameStat (const platform::SFileStat& A, const platform::SFileStat& B) noexcept
{
	return A.Size == B.Size && A.LastWriteTime == B.LastWriteTime
		&& std::memcmp(A.Identity.Bytes, B.Identity.Bytes, sizeof(A.Identity.Bytes)) == 0;
}

/**
 * The mount path of a path an external tool reported (decision 22's steps 1-3): its listed spelling (platform::
 * GetListedSpelling: normalized, each segment as its parent's listing spells it - an 8.3 alias becomes its long name), then
 * CMountTable::ToMountPath, the one mapper. A mount root spelled otherwise than its directories list it - an 8.3 alias in it,
 * as a project opened through a short path has, or a %TEMP% that is one - holds no listed path, while the tool reports what
 * it found relative to the file it opened in the root's own spelling. So a path no root holds is matched against each root's
 * listed spelling (ListedRoots, listed once, on the first such path) and handed to ToMountPath below the root as the mount
 * table spells it, its segments below the root as listed. nullopt: in no mount (IMP012).
 */
std::optional<FString> MapToolReportedPath (
	const CMountTable& Mounts,
	const std::filesystem::path& Reported,
	std::vector<std::filesystem::path>& ListedRoots)
{
	const std::filesystem::path listed = platform::GetListedSpelling(Reported);
	if (std::optional<FString> mountPath = Mounts.ToMountPath(listed))
	{
		return mountPath;
	}
	const std::span<const SMount> mounts = Mounts.GetMounts();
	if (ListedRoots.size() != mounts.size())
	{
		ListedRoots.clear();
		for (const SMount& mount : mounts)
		{
			ListedRoots.push_back(platform::GetListedSpelling(mount.ContentDir));
		}
	}
	const SMount* best = nullptr;
	FString bestRelative;
	size_t bestLength = 0u;
	for (size_t i = 0u; i < mounts.size(); ++i)
	{
		std::optional<FString> relative = platform::GetRelativePath(listed, ListedRoots[i]);
		if (relative && (best == nullptr || ListedRoots[i].native().size() > bestLength))   // the longest root, as FindContaining
		{
			best = &mounts[i];
			bestRelative = std::move(*relative);
			bestLength = ListedRoots[i].native().size();
		}
	}
	if (best == nullptr)
	{
		return std::nullopt;
	}
	return Mounts.ToMountPath(bestRelative.IsEmpty() ? best->ContentDir : best->ContentDir / bestRelative.ToPath());
}

// A discovered input "Remap" <label> (M9a decision 16): what GetSubAssetRemap answered for the label - the target's id (the zero
// id for none) and its asset type as the registry holds it (Invalid for none, or for a target no record has) - hashed
// together (HashRemapResolution).
constexpr FStringLiteral RemapInputKind = "Remap";
// A discovered input "MetaSection" "SubAssets.Renamed": what GetSubAssetRenames answered - the entries of that section of the
// record's meta, in its order (HashSubAssetRenames; none for a record without one) - and nothing else of the meta.
constexpr FStringLiteral MetaSectionInputKind = "MetaSection";
constexpr FStringLiteral RenamedMetaSection = "SubAssets.Renamed";
// A discovered input "SubAsset" <label>: what GetSubAssetId answered for the label (HashSubAssetId; zero for a label the
// record does not have).
constexpr FStringLiteral kSubAssetInputKind = "SubAsset";

FString DescribeDiagnostic (const SDiagnostic& Diagnostic)
{
	FString line;
	if (Diagnostic.Code != 0u)
	{
		line += FormatDiagnosticCode(Diagnostic.Code);
		line += ' ';
	}
	line += FStringView(GetSeverityName(Diagnostic.Severity));
	if (!Diagnostic.FieldPath.IsEmpty())
	{
		line.AppendFormat(" {}", Diagnostic.FieldPath);
	}
	line.AppendFormat(": {}", Diagnostic.Message);
	return line;
}


/**
 * Whether the step labelled StepLabel keys its record's Translate value ValueName (a Declared value): the values its builder
 * reads, so early cutoff holds per value (§7.4 "keys the Translate values it reads"; M9c decision 25; the cross-piece review's
 * texture-2). Before M9c a Translate step wrote one value; a model's now writes `Intermediate`, one `Image:<x>` per embedded
 * image (decision 46) and, for a tool, `Labels` (decision 27), and keying every step on all of them rebuilt every mesh,
 * material and texture of a model for one repainted image, and every embedded texture for one moved vertex.
 * - An embedded image's Texture step (`image:<x>`) reads `Image:<x>` alone: the translated image names the space it builds
 *   in (TranslatedImage.h), so the intermediate is none of its input.
 * - Every other step - a model's main asset, its meshes and materials, a Krita texture and its variants (`Image`) - reads
 *   every value but the embedded images (`Image:<...>`) and the label table (`Labels`, which no builder reads).
 * The key is made before the builder runs, so this decides by the step. A value a builder reads past it is still checked:
 * GetIntermediate records it as the step's Upstream input, which judges a recorded entry. Both key paths filter alike - the
 * worker's (CStepRunner::ReadDeclared) and the main thread's (DeclaredFromEntry) - in the record's value order.
 */
[[nodiscard]] bool IsDeclaredValue (FStringView StepLabel, FStringView ValueName) noexcept
{
	constexpr FStringView EmbeddedImageLabel = "image:";
	constexpr FStringView ImageValuePrefix = "Image:";   // MakeImageValueName's (TranslatedImage.h): "Image" and the label
	if (StepLabel.StartsWith(EmbeddedImageLabel))
	{
		return ValueName.StartsWith(ImageValuePrefix)
			&& ValueName.RightChop(ImageValuePrefix.Len()) == StepLabel.RightChop(EmbeddedImageLabel.Len());
	}
	return !ValueName.StartsWith(ImageValuePrefix) && ValueName != FStringView(ToolLabelsValueName);
}


// A discovered "Schema" input's hash, as a step's GetType records it and a later run judges it: what the type named TypeName
// gives a build (its cook schema, defaults and layout, and its read rules). Zero while no such type is bound.
hash::SContentHash HashSchemaInput (FStringView TypeName)
{
	const reflect::STypeInfo* const info = FindBoundType(TypeName);
	if (info == nullptr)
	{
		return hash::SContentHash {};
	}
	hash::CContentHasher hasher;
	hasher.Update(std::span<const uint8>(info->Schema.SchemaHashCook.Bytes));
	hasher.Update(std::span<const uint8>(info->Schema.DefaultsHash.Bytes));
	hasher.Update(std::span<const uint8>(info->Schema.LayoutHash.Bytes));
	if (const hash::SContentHash rules = HashReadRules(reflect::CTypeRegistry::Get(), *info); rules.IsValid())
	{
		hasher.Update(std::span<const uint8>(rules.Bytes));
	}
	return hasher.Finalize();
}


// A discovered input "Asset" "<guid>/<sub, 16 hex digits>": GetUpstream found no record for that id. Its hash is that of the
// 64-bit id of the asset that answers to it all the same, through the registry's alias index (a renamed sub-asset's label of
// now, a GUID another asset absorbed), or zero when none does (judged once the registry's initial scan is complete). Current
// while that is the answer, so what it made fail builds again when the asset appears.
constexpr FStringLiteral AbsentAssetInputKind = "Asset";


// What a step's Output holds for a step that needs it (GetUpstream): the bucket and Key of its record, or, for a step
// built in memory only (no record to read), why it was. A Translate step built in memory for its source's CRLF line endings
// hands its values on here (Values), so the steps it feeds build in memory too and still load, as the step of any other
// CRLF source does; no other step built in memory gives another one its output.
struct SUpstreamSummary
{
	struct SValue
	{
		FString Name;
		std::span<const uint8> Bytes;   // of the summary's own bytes, which live as long as the step that was handed them
	};


	FString Bucket;
	hash::SContentHash Key;
	FString InMemory;             // empty: stored in the DDC under Bucket and Key
	std::vector<SValue> Values;   // in the order the step wrote them; none but for the case above
};


enum class StoredRead_E : uint8
{
	Ok,
	NoRecord,   // no record, or the value it names is gone or damaged: a rebuild mends it
	NoValue,    // the record holds no value of that name
};


/**
 * The value Name of the stored output Upstream names, with its bytes: the record's metadata, then that value alone, so a step
 * that reads a texture's header does not read its mips. The bytes are checked against their hash.
 */
StoredRead_E ReadUpstreamValue (
	CDerivedDataCache& Ddc,
	const SUpstreamSummary& Upstream,
	FStringView Name,
	SDdcValue& Out)
{
	// Twice: a record that another process replaces between the two reads keeps its inline values elsewhere.
	for (uint32 attempt = 0u; attempt < 2u; ++attempt)
	{
		const std::optional<SDdcRecord> record = Ddc.GetRecord(Upstream.Bucket, Upstream.Key, EDdcRead::MetadataOnly);
		if (!record)
		{
			return StoredRead_E::NoRecord;
		}
		const SDdcValue* const value = record->FindValue(Name);
		if (value == nullptr)
		{
			return StoredRead_E::NoValue;
		}
		std::optional<std::vector<uint8>> bytes;
		if (!value->bInline)
		{
			bytes = Ddc.ReadValue(value->RawHash, value->RawSize);
		}
		else if (const std::optional<SDdcValueLocation> location =
			Ddc.LocateValue(SDdcRecordView { Upstream.Bucket, Upstream.Key, &*record }, Name))
		{
			bytes = ReadStoredValue(Ddc, *location);
		}
		if (bytes)
		{
			Out = *value;
			Out.Bytes = std::move(*bytes);
			return StoredRead_E::Ok;
		}
		if (!value->bInline)
		{
			break;   // content-addressed: read again, it would be the same file
		}
	}
	return StoredRead_E::NoRecord;
}


std::vector<uint8> EncodeUpstreamSummary (
	FStringView Bucket,
	const hash::SContentHash& Key,
	FStringView InMemory = FStringView(),
	std::span<const SBuildOutputValue> Values = {})
{
	std::vector<uint8> bytes;
	AppendText(bytes, Bucket);
	AppendHash(bytes, Key);
	AppendText(bytes, InMemory);
	AppendVarint(bytes, Values.size());
	for (const SBuildOutputValue& value : Values)
	{
		AppendText(bytes, value.Name);
		AppendSized(bytes, value.Bytes);
	}
	return bytes;
}

bool DecodeUpstreamSummary (std::span<const uint8> Bytes, SUpstreamSummary& Out)
{
	CByteReader reader(Bytes);
	uint64 count = 0u;
	if (!reader.ReadText(Out.Bucket) || !reader.ReadHash(Out.Key) || !reader.ReadText(Out.InMemory)
		|| !reader.ReadVarint(count))
	{
		return false;
	}
	for (uint64 i = 0u; i < count; ++i)
	{
		SUpstreamSummary::SValue value;
		if (!reader.ReadText(value.Name) || !reader.ReadSized(value.Bytes))
		{
			return false;
		}
		Out.Values.push_back(std::move(value));
	}
	return reader.IsAtEnd();
}


// ---------------- The build context ----------------

// Why RunTool's re-check discarded a result (M9c decision 22): the source or an input changed while the tool ran (the
// determinism check's "changed while checked"), or the result came from another identity than the one the step's key holds
// (the check's void).
enum class EToolDiscard : uint8
{
	None,
	Changed,
	Identity,
};


// What RunTool did in a run of a step (its runner reads it after the build).
struct SToolRun
{
	bool bAsked = false;   // a request was sent and answered (Ok or not)
	EToolDiscard Discard = EToolDiscard::None;
	bool bCrashed = false;   // the request ended two processes (decision 18)
	FString CrashWhy;
	bool bAborted = false;                   // a hard cancel ended it, or the gate refused it (Quiesce, decision 18)
	bool bUnavailable = false;               // the tool could not start (IMP010, decision 18): the tool's failure, not the file's
	std::optional<SToolIdentity> Identity;   // the identity of the process that answered
};


// How a run asks its tool (the determinism check, decision 24): its first build asks for the tool's warm-up
// (SToolRequest::bWarmUpIfFresh: a process that has served nothing exports the same source once first, dropped), and its
// second runs in a fresh process.
struct SToolRunOptions
{
	bool bWarmUp = false;
	bool bFreshProcess = false;
};


// Whether a request reached the tool (decision 18): it was sent (Run answered); the hard cancel's gate was closed (Quiesce's
// window ended) or a Run answered Cancelled (an abort); or the step was cancelled before it was sent (a soft cancel).
enum class ESent : uint8
{
	Sent,
	Aborted,
	Cancelled,
};


/**
 * A tool request in flight (decision 18), counted in the service's ToolsInFlight for its scope: Quiesce's window waits for the
 * count, and its hard cancel aborts while it is not 0. Counted before the gate is looked at, as Quiesce closes the gate before
 * it reads the count, so a request either finds the gate closed or is counted while Quiesce aborts.
 */
class CToolsInFlight
{
public:
	explicit CToolsInFlight (std::atomic<uint32>* InCount) noexcept
		: Count(InCount)
	{
		if (Count != nullptr)
		{
			Count->fetch_add(1u, std::memory_order_seq_cst);
		}
	}

	~CToolsInFlight ()
	{
		if (Count != nullptr)
		{
			Count->fetch_sub(1u, std::memory_order_seq_cst);
		}
	}

	CToolsInFlight (const CToolsInFlight&) = delete;
	CToolsInFlight& operator= (const CToolsInFlight&) = delete;

private:
	std::atomic<uint32>* Count;
};


/**
 * What a Build:Path input names, through View, the one resolution ResolvePath records and both currency checks repeat:
 * a mount path (with an optional `#label`) by FindByPath, and the §4.4 name forms a reference text may take instead
 * (`Alias:Name`, `DataTable:Table#Row`) by FindPrimaryText; the record's id, invalid when none answers.
 */
SAssetId ResolvePathText (const CRegistryView& View, FStringView Text)
{
	SAssetData data;
	const std::optional<SRecordId> record = Text.StartsWith('/') ? View.FindByPath(Text) : View.FindPrimaryText(Text);
	return record && View.GetRecord(*record, data) ? data.Id : SAssetId {};
}


/**
 * The target of the record RecordId's `SubAssets.Remap` entry for Label (M9a decision 16), through View: the record's
 * Declared edge at FieldPath "SubAssets.Remap.<Label>" (AssetImporter.cpp's ApplySubAssetOverrides: Hard as well when it
 * replaces the record's own use of a material, Declared alone for any other sub-asset), the first one in the file's edge
 * order; the zero id when the meta remaps no such label. With it, the target's asset type as View holds it (a
 * sub-entry's: its type's default asset type), found as a load and the cook resolve the target - canonically, then through the
 * alias index (a consolidated GUID, a renamed sub-asset's former label) - so the type checked is the one they meet; Invalid
 * when no record has the target or nothing is remapped: the target is never built for it. The one resolution
 * GetSubAssetRemap records and both currency checks repeat.
 */
struct SRemapTarget
{
	SAssetId Target;
	EAssetTypeIndex AssetType = EAssetTypeIndex::Invalid;
};


SRemapTarget FindRemapTarget (const CRegistryView& View, SAssetId64 RecordId, FStringView Label)
{
	const std::optional<SRecordId> record = View.Find(RecordId);
	if (!record)
	{
		return SRemapTarget {};
	}
	const FString fieldPath = FString::Format("SubAssets.Remap.{}", Label);
	SRemapTarget remap;
	bool bFound = false;
	View.ForEachDependency(*record, EDepFlags::Declared, EDepFlags {}, [&] (const SDependencyView& Edge)
	{
		if (!bFound && Edge.FieldPath == fieldPath.View())
		{
			remap.Target = Edge.TargetId;
			bFound = true;
		}
	});
	SAssetData data;
	if (const std::optional<SRecordId> target = remap.Target.IsValid() ? View.Find(remap.Target) : std::nullopt;
		target && View.GetRecord(*target, data))
	{
		remap.AssetType = data.AssetType;
	}
	return remap;
}

/**
 * A Remap input's hash (RemapInputKind): the target's GUID and SubId (little endian), then its asset type's stable name
 * (CAssetTypeRegistry's "frt.Material"; nothing for Invalid). Never the EAssetTypeIndex number, which RegistryTypes.h keeps
 * out of everything persisted: a game module's asset type takes the index after Core's in registration order, so two
 * processes may number it differently, and the hash goes into BuildState.
 */
hash::SContentHash HashRemapResolution (const SRemapTarget& Remap)
{
	std::vector<uint8> bytes(SGuid::Size + 8u);
	std::memcpy(bytes.data(), Remap.Target.Guid.Bytes, SGuid::Size);
	for (uint32 i = 0u; i < 8u; ++i)
	{
		bytes[SGuid::Size + i] = static_cast<uint8>(Remap.Target.SubId >> (8u * i));
	}
	if (Remap.AssetType != EAssetTypeIndex::Invalid)
	{
		const std::span<const uint8> name = CAssetTypeRegistry::Get().Get(Remap.AssetType).Name.AsBytes();
		bytes.insert(bytes.end(), name.begin(), name.end());
	}
	return hash::HashContent(bytes);
}

/**
 * The SubId of the sub-asset of the record RecordId whose label now is Label, byte for byte, through View: its label's own id,
 * or the one it kept when it was renamed (`SubAssets.Renamed`). 0 when the record has no such label. Not a lookup by the
 * label's path, which goes by the id the label hashes to and so finds the sub-asset that had the label once, when renames
 * form a chain or a swap. The one answer that GetSubAssetId records and both currency checks repeat.
 */
uint64 FindSubAssetId (const CRegistryView& View, SAssetId64 RecordId, FStringView Label)
{
	const std::optional<SRecordId> record = View.Find(RecordId);
	if (!record || record->IsSubEntry())
	{
		return 0u;
	}
	const SRegistryTables& tables = GetTables(View);
	const uint32 first = tables.Assets.FirstSub[record->Value];
	const uint32 count = tables.Assets.NumSubs[record->Value];
	for (uint32 sub = first; sub < first + count; ++sub)
	{
		if (tables.Names.Get(tables.SubEntries.Key[sub]) == Label)
		{
			return tables.SubEntries.SubId[sub];
		}
	}
	return 0u;
}

// A SubAsset input's hash (kSubAssetInputKind): the id, little endian.
hash::SContentHash HashSubAssetId (uint64 SubId)
{
	uint8 bytes[8] = {};
	for (uint32 i = 0u; i < 8u; ++i)
	{
		bytes[i] = static_cast<uint8>(SubId >> (8u * i));
	}
	return hash::HashContent(bytes);
}

// The name of the input that GetUpstream records of an Id no record has (AbsentAssetInputKind).
FString MakeAbsentAssetInputName (const SAssetId& Id)
{
	return FString::Format("{}/{}", Id.Guid.ToString(), ToHex64(Id.SubId));
}

/**
 * The asset or sub-asset that a reference to Id leads to: Id's own record, else the one the alias index names for it, as a
 * load, the cook and an edge's target resolve it. The zero id when nothing answers. The one answer that GetUpstream records
 * (AbsentAssetInputKind) and both currency checks repeat.
 */
SAssetId64 FindReferencedAsset (const CRegistryView& View, const SAssetId& Id)
{
	SAssetData data;
	const std::optional<SRecordId> record = View.Find(Id);
	return record && View.GetRecord(*record, data) ? data.Id64 : SAssetId64 {};
}

// An absent asset's input's hash (AbsentAssetInputKind): of the 64-bit id of the asset that answers to it, zero for none.
hash::SContentHash HashReferencedAsset (SAssetId64 Id)
{
	return Id.IsValid() ? HashSubAssetId(Id.Value) : hash::SContentHash {};
}

// Whether what the absent asset's input Input recorded still holds in View.
bool IsAbsentAssetCurrent (const CRegistryView& View, bool bScanComplete, const SDdcInput& Input)
{
	const FStringView name = Input.Name.View();
	const uint32 slash = name.Find('/');
	const std::optional<SGuid> guid =
		slash != FStringView::NotFound ? SGuid::Parse(name.Left(slash)) : std::optional<SGuid>();
	const std::optional<SAssetId64> sub = guid ? ParseId64(name.RightChop(slash + 1u)) : std::nullopt;
	if (!sub)
	{
		return false;
	}
	const SAssetId64 found = FindReferencedAsset(View, SAssetId { *guid, sub->Value });
	return (found.IsValid() || bScanComplete) && HashReferencedAsset(found) == Input.Hash;
}

// The stamp of a file read whole between the stats Before and After (SBuildFileStamp): nullopt unless both are the same, with
// an identity, and the read's Size.
std::optional<SBuildFileStamp> MakeFileStamp (
	FStringView MountPath,
	const std::optional<platform::SFileStat>& Before,
	const std::optional<platform::SFileStat>& After,
	size_t Size)
{
	if (!Before || !After || Before->Size != After->Size || Before->LastWriteTime != After->LastWriteTime
		|| !HasAllIdentity(Before->Identity, After->Identity) || !Before->Identity.IsValid() || Before->Size != Size)
	{
		return std::nullopt;
	}
	return SBuildFileStamp { FString(MountPath), Before->Size, Before->LastWriteTime, Before->Identity };
}

// Out with Stamp in it: one per name, the latest kept, sorted by name - whatever order a build read its files in, so that a
// state hit, which stamps them as it judges its recorded inputs, gives an unchanged entry the same list (and appends nothing).
void NoteFileStamp (std::vector<SBuildFileStamp>& Out, SBuildFileStamp Stamp)
{
	const auto at = std::lower_bound(
		Out.begin(), Out.end(), Stamp.Name,
		[] (const SBuildFileStamp& Existing, const FString& Name) { return Existing.Name.View() < Name.View(); });
	if (at != Out.end() && at->Name == Stamp.Name)
	{
		*at = std::move(Stamp);
		return;
	}
	Out.insert(at, std::move(Stamp));
}

/**
 * Whether Plan's entry records its File inputs' stamps (SBuildStateEntry::FileStamps): a Translate step's, whose companions
 * (a glTF's .bin) the registry holds no hash of, so that the main thread judges them by their stat (M9a decision 12). No
 * other step records them, so every other entry is written as an M8 host writes it.
 */
bool RecordsFileStamps (const SStepPlan& Plan) noexcept
{
	return Plan.Translator != nullptr;
}

// Whether Plan is a step fed by its record's Translate step (M9a decision 12), not that step itself: it keys the Translate
// step's values (SDeclaredValue), so it needs that step before its key is made.
bool IsFedByTranslate (const SStepPlan& Plan) noexcept
{
	return !Plan.TranslateKey.IsEmpty() && Plan.Translator == nullptr;
}


// A file read whole with its stat before and after, for a recorded input: the bytes (nullopt: unreadable) and its stamp.
struct SStampedRead
{
	std::optional<std::vector<uint8>> Bytes;
	std::optional<SBuildFileStamp> Stamp;
};


SStampedRead ReadStamped (FStringView MountPath, const std::filesystem::path& Path)
{
	SStampedRead read;
	const std::optional<platform::SFileStat> before = platform::Stat(Path);
	read.Bytes = platform::ReadFileBytes(Path);
	if (read.Bytes)
	{
		read.Stamp = MakeFileStamp(MountPath, before, platform::Stat(Path), read.Bytes->size());
	}
	return read;
}

/**
 * The meta the registry paired the file at MountPath with, as it read it: the view's METAS copy of the record's GUID, written
 * from this file's meta and holding the bytes its row names (MetaHash). False, Out untouched, for a file with no such meta.
 */
bool ReadPairedMeta (const CRegistryView& View, FStringView MountPath, SMetaParseResult& Out)
{
	const std::optional<SStoredFile> stored = FindStoredFile(View, MountPath);
	const std::optional<SMetaCopyView> copy =
		stored && stored->Record.IsValid() && stored->MetaState == EMetaState::Paired
			? View.FindMetaCopy(stored->Guid)
			: std::nullopt;
	std::vector<uint8> bytes;
	if (!copy || copy->SourcePath != MountPath || copy->Hash != stored->MetaHash
		|| !View.ReadMetaCopyBytes(*copy, bytes))
	{
		return false;
	}
	SMetaParseResult parsed;
	ParseMeta(FStringView(reinterpret_cast<const char*>(bytes.data()), static_cast<uint32>(bytes.size())), parsed);
	if (parsed.State != EMetaParseState::Ok || parsed.Meta.Guid != stored->Guid)
	{
		return false;
	}
	Out = std::move(parsed);
	return true;
}


/**
 * The meta of a step's file as Analyze reads it, on the step's worker: the file's; else - a Broken or lost one - its last good
 * copy's while the record keeps the GUID that meta gave it (§4.6: the registry's conversion takes them from the view's METAS
 * copy, ReadLastGoodMetaOf); else, when the registry knows no problem of it and yet it cannot be read or parsed now (another
 * program holds it, it is being saved or was just deleted), the one the registry read (ReadPairedMeta), never "no meta": that
 * would build with the rules' settings alone and without the renames, and record it as if it were the file's. Read once per
 * plan of the step, when first asked for, so the settings the step is keyed with, the AnalyzeStamp its entry records and the
 * renames its builder applies are all of one meta.
 */
class CRecordMeta
{
public:
	explicit CRecordMeta (const SStepPlan& InPlan) noexcept
		: Plan(InPlan)
	{}

	// Null for a file with no meta.
	const SAssetMeta* Get ()
	{
		if (bRead)
		{
			return Meta;
		}
		bRead = true;
		if (Plan.Mounts != nullptr)
		{
			if (const std::optional<std::filesystem::path> path =
				Plan.Mounts->FromMountPath(GetMetaPath(Plan.FileMountPath)))
			{
				if (const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(*path))
				{
					ParseMeta(
						FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())),
						Parsed);
					if (Parsed.State == EMetaParseState::Ok)
					{
						Meta = &Parsed.Meta;
					}
				}
			}
		}
		if (Meta == nullptr && Plan.View
			&& (ReadLastGoodMetaOf(*Plan.View, Plan.FileMountPath.View(), Parsed)
				|| ReadPairedMeta(*Plan.View, Plan.FileMountPath.View(), Parsed)))
		{
			Meta = &Parsed.Meta;
		}
		return Meta;
	}

private:
	const SStepPlan& Plan;
	SMetaParseResult Parsed;
	const SAssetMeta* Meta = nullptr;
	bool bRead = false;
};


// Whether View knows a meta of the file of the record RecordId at MountPath: one beside it, or the last good copy of one that
// is broken or lost. Without either CRecordMeta finds none, unless one was added after the view.
bool HasMeta (const CRegistryView& View, SAssetId64 RecordId, FStringView MountPath)
{
	if (View.FindMetaOfSource(MountPath))
	{
		return true;
	}
	const std::optional<SRecordId> record = View.Find(RecordId);
	SAssetData data;
	return record && View.GetRecord(*record, data) && View.FindMetaCopy(data.Id.Guid).has_value();
}

// The entries of Meta's SubAssets.Renamed (IBuildContext::GetSubAssetRenames), in the order that the registry applies them in
// (OrderSubAssetRenames): the one reading of the section, which the builder's answer and the currency check of the input it
// recorded share. Meta may be null.
std::vector<std::pair<FString, FString>> FindSubAssetRenames (const SAssetMeta* Meta)
{
	std::vector<std::pair<FString, FString>> renames;
	if (Meta == nullptr || Meta->SubAssets.IsEmpty())
	{
		return renames;
	}
	const reflect::HDataNode renamed = Meta->SubAssets.GetRoot().FindChild("Renamed");
	if (!renamed.IsMap())
	{
		return renames;
	}
	for (const reflect::SDataChild& entry : renamed.GetChildren())
	{
		if (const std::optional<FStringView> older = entry.Value.AsText(); older.has_value() && !older->IsEmpty())
		{
			renames.emplace_back(FString(entry.Key), FString(*older));
		}
	}
	return OrderSubAssetRenames(std::move(renames));
}

// A MetaSection input's hash: the entries' labels, each with its length, in order.
hash::SContentHash HashSubAssetRenames (std::span<const std::pair<FString, FString>> Renames)
{
	std::vector<uint8> bytes;
	for (const auto& [label, older] : Renames)
	{
		AppendText(bytes, label);
		AppendText(bytes, older);
	}
	return hash::HashContent(bytes);
}


/**
 * IBuildContext over one run of a step, on its worker: every input recorded as an SDdcInput (the step's discovered
 * inputs), upstream outputs read from the DDC through the summaries the scheduler hands the restarted step. A step whose
 * key holds no source (SStepPlan::bKeySource false: a step of a record with a Translate step) reads it here, on its first
 * ReadSource, as a recorded File input.
 */
class CBuildContext final : public IBuildContext
{
public:
	CBuildContext (
		const SStepPlan& InPlan,
		const CBuildStepContext& InStep,
		CRecordMeta& InMeta,
		std::span<const uint8> InSource)
		: Plan(InPlan)
		, StepContext(InStep)
		, Meta(InMeta)
		, Source(InSource)
		, bLazySource(!InPlan.bKeySource && !InPlan.TransientDocument)
	{
		Target.Rhi = Plan.KeyParts.TargetRhi;
		Target.Name = Plan.KeyParts.TargetName;
	}

	~CBuildContext () = default;

	virtual std::span<const uint8> ReadSource () override
	{
		if (Plan.ReadSourceHook != nullptr)
		{
			if (void (*hook)(const SBuildStepId&) = Plan.ReadSourceHook->load(std::memory_order_acquire))
			{
				hook(Plan.Step);
			}
		}
		if (bLazySource && !bSourceRead)
		{
			// A source outside the key: read once, recorded as the File input it is.
			bSourceRead = true;
			SStampedRead read =
				Plan.SourcePath.empty() ? SStampedRead {} : ReadStamped(Plan.FileMountPath, Plan.SourcePath);
			if (!read.Bytes)
			{
				Inputs.push_back(SDdcInput { "File", Plan.FileMountPath, hash::SContentHash {}, 0u });
			}
			else
			{
				LazySource = std::move(*read.Bytes);
				Inputs.push_back(
					SDdcInput { "File", Plan.FileMountPath, hash::HashContent(LazySource), LazySource.size() });
				NoteStamp(read.Stamp);
			}
			Source = LazySource;
		}
		return Source;
	}

	virtual EInputResult ReadInputFile (FStringView MountPath, std::vector<uint8>& Out) override
	{
		const std::optional<std::filesystem::path> path =
			Plan.Mounts != nullptr ? Plan.Mounts->FromMountPath(MountPath) : std::nullopt;
		SStampedRead read = path ? ReadStamped(MountPath, *path) : SStampedRead {};
		if (!read.Bytes)
		{
			Inputs.push_back(SDdcInput { "File", FString(MountPath), hash::SContentHash {}, 0u });
			return EInputResult::Missing;
		}
		Inputs.push_back(SDdcInput { "File", FString(MountPath), hash::HashContent(*read.Bytes), read.Bytes->size() });
		NoteStamp(read.Stamp);
		Out = std::move(*read.Bytes);
		return EInputResult::Ok;
	}

	/**
	 * The value named Value of the asset Id's step, by content, from the summary the scheduler hands the restarted step (NotReady
	 * until then: the step needs "A:<id64>"), recorded as the Upstream input "<id64>/<Value>". Missing with BUILD001 for a
	 * Translate step, as GetIntermediate answers it: a Translate step reads only its source and the files it names, never
	 * another step's output, so it registers no need and never returns NeedInputs (CStepRunner::Build fails one that does) -
	 * every Translate run that is not cancelled ends in a commit it hands on before the scheduler hears of it, which the
	 * record's Translate-Retry state rests on (ETranslateRetry).
	 */
	virtual EInputResult GetUpstream (const SAssetId& Id, FStringView Value, SBlobView& Out) override
	{
		SAssetId64 id64 = MakeAssetId64(Id);
		if (Plan.Translator != nullptr)
		{
			Out = SBlobView {};
			SDiagnostic diagnostic;
			diagnostic.Code = Build001;
			diagnostic.Severity = ESeverity::Error;
			diagnostic.Message = FString::Format(
				"the {} step asked for an upstream ({}'s '{}' value): a Translate step reads none", Plan.BuilderName,
				DescribeAsset(id64), Value);
			Report(diagnostic);
			return EInputResult::Missing;
		}
		if (Plan.View && !Plan.View->Find(id64))
		{
			// No record has it: another asset may answer to it, as it does for a load and the cook. Recorded either way - which
			// one does changes with a rename or a consolidation, not with any output - so a failure that this causes ends when
			// the asset appears.
			const SAssetId64 found = FindReferencedAsset(*Plan.View, Id);
			if (found.IsValid() || Plan.bScanComplete)
			{
				Inputs.push_back(
					SDdcInput { AbsentAssetInputKind, MakeAbsentAssetInputName(Id), HashReferencedAsset(found), 0u });
			}
			if (found.IsValid())
			{
				id64 = found;
			}
			else if (Plan.bScanComplete)
			{
				return EInputResult::Missing;
			}
		}
		const FString key = MakeStoreKey(id64);
		const FString inputName = MakeUpstreamInputName(id64, false, Value);
		const std::vector<uint8>* summary = StepContext.FindInput(key);
		if (summary == nullptr)
		{
			if (std::find(Needed.begin(), Needed.end(), key) == Needed.end())
			{
				Needed.push_back(key);
			}
			return EInputResult::NotReady;
		}
		SUpstreamSummary upstream;
		if (!DecodeUpstreamSummary(*summary, upstream))
		{
			bUnreliable = true;
			return EInputResult::Failed;
		}
		if (!upstream.InMemory.IsEmpty())
		{
			// Built in memory only (decision 46): no record holds its outputs, and a stored build must not depend on bytes
			// no DDC has. Failed, saying why; the input never reads as current, so the next build asks again once that is
			// fixed.
			SDiagnostic diagnostic;
			diagnostic.Severity = ESeverity::Error;
			diagnostic.Message = FString::Format(
				"its upstream {} is built in memory only ({}), so no build can read its '{}' value; "
				"fix that and this builds again",
				DescribeAsset(id64), upstream.InMemory, Value);
			Report(diagnostic);
			Inputs.push_back(SDdcInput { "Upstream", inputName, hash::SContentHash {}, 0u });
			return EInputResult::Failed;
		}
		SDdcValue value;
		if (const StoredRead_E read = ReadUpstreamValue(*Plan.Ddc, upstream, Value, value); read != StoredRead_E::Ok)
		{
			if (read == StoredRead_E::NoRecord)
			{
				// The record went (a GC), or a power loss left it or a value unreadable behind the upstream's current
				// BuildState entry (M8 decision 2): no fact about the inputs, so not worth recording. The commit gives the
				// upstream decision 36's rebuild and runs this step's request again (ApplyUpstreamRepairs).
				bUnreliable = true;
				if (Plan.DamagedUpstreams != nullptr)
				{
					Plan.DamagedUpstreams->Add(SDamagedUpstream { id64, upstream.Bucket, upstream.Key });
				}
				Damaged.push_back(SDamagedUpstream { id64, upstream.Bucket, upstream.Key });
				return EInputResult::Failed;
			}
			// The upstream writes no such value: an input no later run finds current, so the next build asks again.
			Inputs.push_back(SDdcInput { "Upstream", inputName, hash::SContentHash {}, 0u });
			return EInputResult::Missing;
		}
		UpstreamBytes.push_back(std::make_unique<std::vector<uint8>>(std::move(value.Bytes)));
		Out.Bytes = *UpstreamBytes.back();
		Out.Hash = value.RawHash;
		Inputs.push_back(SDdcInput { "Upstream", inputName, value.RawHash, value.RawSize });
		return EInputResult::Ok;
	}

	virtual EInputResult GetConfig (FStringView /*Section*/, FStringView /*Key*/, FString& /*Out*/) override
	{
		// No M6 builder reads config; a recorded Config input needs a config snapshot the service does not take yet.
		return EInputResult::Missing;
	}

	virtual reflect::TypeId GetType (FStringView Name) override
	{
		const reflect::STypeLookup lookup = reflect::CTypeRegistry::Get().Find(Name);
		Inputs.push_back(SDdcInput { "Schema", FString(Name), HashSchemaInput(Name), 0u });
		return lookup.Type;
	}

	virtual SAssetId ResolvePath (FStringView MountPath, FStringView Label) override
	{
		const FString path = Label.IsEmpty() ? FString(MountPath) : FString::Format("{}#{}", MountPath, Label);
		const SAssetId id = Plan.View ? ResolvePathText(*Plan.View, path.View()) : SAssetId {};
		Inputs.push_back(SDdcInput { "Path", path, HashPathResolution(id), 0u });
		return id;
	}

	virtual uint32 AddReference (const SAssetId& Id, EDepFlags /*Kind*/, FStringView /*FieldPath*/) override
	{
		References.push_back(Id);
		return static_cast<uint32>(References.size() - 1u);
	}

	virtual bool PeekForValidation (FStringView MountPath, std::vector<uint8>& Out) override
	{
		const std::optional<std::filesystem::path> path =
			Plan.Mounts != nullptr ? Plan.Mounts->FromMountPath(MountPath) : std::nullopt;
		std::optional<std::vector<uint8>> bytes = path ? platform::ReadFileBytes(*path) : std::nullopt;
		if (!bytes)
		{
			return false;
		}
		Out = std::move(*bytes);
		return true;
	}

	virtual void* AllocScratch (size_t Bytes, size_t Align) override
	{
		if (Bytes == 0u || Plan.Heap == nullptr)
		{
			return nullptr;
		}
		uint32 align = 16u;
		while (align < Align && align < CAssetHeap::MaxAlignment)
		{
			align <<= 1u;
		}
		SAssetHeapBlock block = Plan.Heap->Allocate(Bytes, align, SAssetHeapTag { EAssetHeapClass::Scratch });
		void* const data = block.GetData();
		if (data != nullptr)
		{
			Scratch.push_back(std::move(block));
		}
		return data;
	}

	virtual const STargetView& GetTarget () const override { return Target; }

	virtual void Report (const SDiagnostic& Diagnostic) override
	{
		SDiagnostic diagnostic = Diagnostic;
		if (diagnostic.Subject.IsEmpty())
		{
			diagnostic.Subject = Plan.AssetMountPath;
		}
		Diagnostics.push_back(std::move(diagnostic));
	}

	virtual bool IsCancelled () const override { return CBuildStepContext::IsCancelled(); }

	virtual const SBuildAssetInfo& GetAsset () const override { return Plan.Asset; }

	/**
	 * M9a decision 12: the value named Value of the Translate step of the record this (sub)asset belongs to, by content, as
	 * GetUpstream reads an asset's (the step needs "I:<record id64>", whose summary the scheduler hands the restarted step:
	 * since the step keys that step's values, CStepRunner::Execute needs it before the builder runs, so NotReady is only a
	 * fallback), recorded as the Upstream input "I:<record id64>/<Value>". Missing with BUILD001 for a record whose importer
	 * has no Translate step, and for a Translate step itself (its own intermediate is what it writes). Missing with nothing
	 * reported when the Translate step's record holds no value named Value (that step wrote none): recorded as the Upstream
	 * input with no hash, and the calling builder reports the consequence (one cause, one line). The values of a Translate step
	 * built in memory for a CRLF source come with its summary (SUpstreamSummary::Values).
	 */
	virtual EInputResult GetIntermediate (FStringView Value, SBlobView& Out) override
	{
		Out = SBlobView {};
		if (Plan.TranslateKey.IsEmpty() || Plan.Translator != nullptr)
		{
			SDiagnostic diagnostic;
			diagnostic.Code = Build001;
			diagnostic.Severity = ESeverity::Error;
			diagnostic.Message = Plan.Translator != nullptr
				? FString::Format(
					"the {} step asked for an intermediate: a Translate step reads none", Plan.BuilderName)
				: FString::Format("no Translate step for {}: its importer reads no intermediate", Plan.ImporterName);
			Report(diagnostic);
			return EInputResult::Missing;
		}
		const FString inputName = MakeUpstreamInputName(Plan.RecordId, true, Value);
		const std::vector<uint8>* summary = StepContext.FindInput(Plan.TranslateKey);
		if (summary == nullptr)
		{
			if (std::find(Needed.begin(), Needed.end(), Plan.TranslateKey) == Needed.end())
			{
				Needed.push_back(Plan.TranslateKey);
			}
			return EInputResult::NotReady;
		}
		SUpstreamSummary upstream;
		if (!DecodeUpstreamSummary(*summary, upstream))
		{
			bUnreliable = true;
			return EInputResult::Failed;
		}
		if (!upstream.Values.empty())
		{
			for (const SUpstreamSummary::SValue& value : upstream.Values)
			{
				if (value.Name == Value)
				{
					Out.Bytes = value.Bytes;
					Out.Hash = hash::HashContent(value.Bytes);
					Inputs.push_back(SDdcInput { "Upstream", inputName, Out.Hash, value.Bytes.size() });
					return EInputResult::Ok;
				}
			}
			Inputs.push_back(SDdcInput { "Upstream", inputName, hash::SContentHash {}, 0u });
			return EInputResult::Missing;
		}
		if (!upstream.InMemory.IsEmpty())
		{
			SDiagnostic diagnostic;
			diagnostic.Code = Build001;
			diagnostic.Severity = ESeverity::Error;
			diagnostic.Message = FString::Format(
				"its Translate step is built in memory only ({}), so no build can read its '{}' value; "
				"fix that and this builds again",
				upstream.InMemory, Value);
			Report(diagnostic);
			Inputs.push_back(SDdcInput { "Upstream", inputName, hash::SContentHash {}, 0u });
			return EInputResult::Failed;
		}
		SDdcValue value;
		if (const StoredRead_E read = ReadUpstreamValue(*Plan.Ddc, upstream, Value, value); read != StoredRead_E::Ok)
		{
			if (read == StoredRead_E::NoRecord)
			{
				// Gone or damaged behind a current BuildState entry (M8 decision 2): repaired as an asset upstream is.
				bUnreliable = true;
				const SDamagedUpstream damaged { Plan.RecordId, upstream.Bucket, upstream.Key, true };
				if (Plan.DamagedUpstreams != nullptr)
				{
					Plan.DamagedUpstreams->Add(damaged);
				}
				Damaged.push_back(damaged);
				return EInputResult::Failed;
			}
			Inputs.push_back(SDdcInput { "Upstream", inputName, hash::SContentHash {}, 0u });
			return EInputResult::Missing;
		}
		UpstreamBytes.push_back(std::make_unique<std::vector<uint8>>(std::move(value.Bytes)));
		Out.Bytes = *UpstreamBytes.back();
		Out.Hash = value.RawHash;
		Inputs.push_back(SDdcInput { "Upstream", inputName, value.RawHash, value.RawSize });
		return EInputResult::Ok;
	}

	/**
	 * M9a decision 16: the record's `SubAssets.Remap` target for Label (FindRemapTarget, through the plan's registry view),
	 * recorded as the "Remap" input Label: the target's id (the zero id for none) and its asset type's name, together
	 * (HashRemapResolution).
	 */
	virtual bool GetSubAssetRemap (FStringView Label, SAssetId& Out, EAssetTypeIndex& OutAssetType) override
	{
		const SRemapTarget remap = Plan.View ? FindRemapTarget(*Plan.View, Plan.RecordId, Label) : SRemapTarget {};
		Inputs.push_back(SDdcInput { RemapInputKind, FString(Label), HashRemapResolution(remap), 0u });
		Out = remap.Target;
		OutAssetType = remap.AssetType;
		return Out.IsValid();
	}

	/**
	 * M9c decision 22 (§7.3 "External tools run only in Translate", §7.12): runs the step's external tool for its source.
	 * - Refused - Missing, BUILD001 - outside a Translate step, and for a step whose importer names no external tool or
	 *   another one than Request's (GetExternalTool; a game module's importer names none: tools come from Core's code list).
	 *   The first two read neither argument: a game module's builder may hold SToolRequest and SToolResult of another layout
	 *   (the tool types are Core's, and not pinned: M9c decision 50), so its request is refused from the plan alone; only an
	 *   importer that names a tool - one of Core's - has its arguments read.
	 * - Before sending: the source's stat is the one the runner took when it read the source (SourceStat), and every input
	 *   the step's last BuildState entry recorded (its FileStamps) is statted now.
	 * - CExternalTools::Run, with the request's Source filled (absolute), and bFreshProcess and bWarmUpIfFresh as the
	 *   determinism check asks (decision 24: its first build sets bWarmUpIfFresh, so a process that has served nothing
	 *   exports the source once first and drops it - the tool's own warm-up, in the process that answers - and its second
	 *   sets bFreshProcess). Right before the Run (decision 18): no request is sent once Quiesce closed the gate (a hard
	 *   cancel), nor for a step the scheduler cancelled meanwhile (a soft cancel: a queued tool step never reaches the tool).
	 *   The tool's log for the request (a warm-up says so there) is an info diagnostic of the step, each of its warnings a
	 *   warning diagnostic.
	 * - Every path the result reports is mapped once, here: normalized, its listed spelling (platform::GetListedSpelling), then
	 *   CMountTable::ToMountPath - below a mount root spelled with an 8.3 alias, through that root's own listed spelling
	 *   (MapToolReportedPath). One outside every mount is IMP012 (decision 32), with its two fixes, and the step fails.
	 * - Two input kinds: a pass-through image's source is not read here (the Translate's resolver records it as a Build:Path
	 *   input, ResolvePath, as Model.Gltf's slot textures), and neither is a reported input at the same path; every other
	 *   reported input is read through ReadInputFile - a Build:File discovered input with its stamp, a missing one an absent
	 *   input, so creating it rebuilds.
	 * - The re-check: the result is discarded (Failed, nothing reported; the runner plans the step again, and a second
	 *   consecutive discard fails it) when the source's stat after the run differs from SourceStat, when an input's read
	 *   stamp differs from the stat the tool reported (taken before it read the file) or from its pre-send stat, or when
	 *   the result's identity differs from the one the step's key holds (decision 16).
	 * - A crash (both processes, decision 18) fails with the tool's last lines, and the commit enters the step in the
	 *   session's Crashed map; a tool that cannot start fails with IMP010 (DescribeToolUnavailable), which BuildState does
	 *   not keep (the tool's failure, not the file's: Reconfigure or the next start tries again); a hard cancel
	 *   (CExternalTools::AbortRunning) fails with nothing reported, and the run commits nothing.
	 * Ok with Out filled, the mount paths set.
	 */
	virtual EInputResult RunTool (const SToolRequest& Request, SToolResult& Out) override
	{
		if (Plan.Translator == nullptr || Plan.ToolName.IsEmpty())
		{
			SDiagnostic diagnostic;
			diagnostic.Code = Build001;
			diagnostic.Severity = ESeverity::Error;
			diagnostic.Message = Plan.Translator == nullptr
				? FString::Format(
					"the {} step asked to run an external tool: only an importer's Translate step runs one",
					Plan.BuilderName)
				: FString::Format(
					"the {} step asked to run an external tool: its importer {} names no external tool (tools come from Core's "
					"code list)",
					Plan.BuilderName, Plan.ImporterName);
			Report(diagnostic);
			return EInputResult::Missing;
		}
		Out = SToolResult {};
		if (!SStringEqualIgnoreCase()(FStringView(Request.Tool), Plan.ToolName.View()))
		{
			SDiagnostic diagnostic;
			diagnostic.Code = Build001;
			diagnostic.Severity = ESeverity::Error;
			diagnostic.Message = FString::Format(
				"the {} step asked to run the external tool '{}': its importer {} runs '{}'", Plan.BuilderName,
				Request.Tool, Plan.ImporterName, Plan.ToolName);
			Report(diagnostic);
			return EInputResult::Missing;
		}
		if (KeyedTool == nullptr)
		{
			return EInputResult::Failed;   // not keyed with a tool (no tool step runs so)
		}

		// The pre-send stats of the inputs the step's last entry recorded.
		std::map<FString, std::optional<platform::SFileStat>> preSend;
		if (Plan.Previous)
		{
			for (const SBuildFileStamp& stamp : Plan.Previous->FileStamps)
			{
				const std::optional<std::filesystem::path> path =
					Plan.Mounts != nullptr ? Plan.Mounts->FromMountPath(stamp.Name) : std::nullopt;
				preSend[stamp.Name] = path ? platform::Stat(*path) : std::nullopt;
			}
		}

		SToolRequest request = Request;
		request.Source = FString::FromPath(Plan.SourcePath);
		request.bFreshProcess = ToolOptions.bFreshProcess;
		request.bWarmUpIfFresh = ToolOptions.bWarmUp;
		CExternalTools& tools = CExternalTools::Get();
		EBuildResult result = EBuildResult::Failed;
		ESent sent = ESent::Sent;
		{
			// Decision 18's hard cancel: counted in flight while a request may be sent or answered, so Quiesce's window waits for
			// it and its abort reaches it (Quiesce repeats the abort while any is counted: a Run that was not blocked yet when
			// one came is caught by the next); and the gate, with the step's own cancel, looked at right before the Run.
			const CToolsInFlight inFlight(Plan.ToolsInFlight);
			sent = SendTool(tools, request, Out, result);
			Tool.bAsked = sent == ESent::Sent;
		}
		if (sent == ESent::Cancelled)
		{
			return EInputResult::Failed;   // cancelled before it was sent: nothing reported (the run's result is discarded)
		}
		if (!Out.Identity.Version.IsEmpty())
		{
			Tool.Identity = Out.Identity;
		}
		if (!Out.Log.IsEmpty())
		{
			ReportInfo(FString::Format("{} log for {}:\n{}", Plan.ToolName, Plan.FileMountPath, Out.Log));
		}
		if (sent == ESent::Aborted || result == EBuildResult::Cancelled)
		{
			Tool.bAborted = true;   // a hard cancel: nothing reported, nothing committed
			return EInputResult::Failed;
		}
		if (result != EBuildResult::Ok)
		{
			SDiagnostic diagnostic;
			diagnostic.Severity = ESeverity::Error;
			const SToolStatus status = tools.GetStatus(Plan.ToolName);
			if (Out.bCrashed)
			{
				Tool.bCrashed = true;
				Tool.CrashWhy = FString::Format(
					"{} crashed while it exported {}, and so did the fresh process it was retried in: retry it (assets "
					"build --retry, the Loaded assets window's Retry) or change its source; the tool's last lines:\n{}",
					Plan.ToolName, Plan.FileMountPath, Out.Log);
				diagnostic.Message = Tool.CrashWhy;
			}
			else if (!status.bAvailable)
			{
				Tool.bUnavailable = true;
				diagnostic.Code = Imp010;
				diagnostic.Message = DescribeToolUnavailable(status);
			}
			else
			{
				diagnostic.Message = FString::Format(
					"{} could not export {}{}{}", Plan.ToolName, Plan.FileMountPath, Out.Log.IsEmpty() ? "" : ": ",
					Out.Log);
			}
			Report(diagnostic);
			return EInputResult::Failed;
		}
		for (const FString& warning : Out.Warnings)
		{
			SDiagnostic diagnostic;
			diagnostic.Severity = ESeverity::Warning;
			diagnostic.Message = warning;
			Report(diagnostic);
		}

		// Every reported path mapped once (decision 22); one outside every mount is IMP012 (decision 32).
		bool bOutside = false;
		std::vector<std::filesystem::path> listedRoots;   // MapToolReportedPath's, listed on its first miss
		const auto toMountPath = [this, &bOutside, &listedRoots] (FStringView Reported) -> FString
		{
			std::optional<FString> mountPath = Plan.Mounts != nullptr
				? MapToolReportedPath(*Plan.Mounts, Reported.ToPath(), listedRoots)
				: std::nullopt;
			if (!mountPath)
			{
				SDiagnostic diagnostic;
				diagnostic.Code = Imp012;
				diagnostic.Severity = ESeverity::Error;
				diagnostic.File = Reported;
				diagnostic.Message = FString::Format(
					"{} reads {}, which is in no mount: pack it into the .blend (File > External Data > Pack "
					"Resources), or move the file into a mount",
					Plan.FileMountPath, Reported);
				Report(diagnostic);
				bOutside = true;
				return FString();
			}
			return std::move(*mountPath);
		};
		std::vector<FString> passThrough;
		for (SToolPassThrough& image : Out.PassThrough)
		{
			image.MountPath = toMountPath(image.Source.View());
			passThrough.push_back(image.MountPath);
		}
		for (SToolInput& input : Out.Inputs)
		{
			input.MountPath = toMountPath(input.AbsolutePath.View());
		}
		if (bOutside)
		{
			return EInputResult::Failed;
		}

		// The two input kinds, and the re-check against the tool's stats and the pre-send ones.
		bool bChanged = false;
		for (const SToolInput& input : Out.Inputs)
		{
			if (std::find(passThrough.begin(), passThrough.end(), input.MountPath) != passThrough.end())
			{
				continue;   // a pass-through image's source: the Translate's resolver records it by path
			}
			std::vector<uint8> bytes;
			const EInputResult read = ReadInputFile(input.MountPath.View(), bytes);
			const auto stamp = std::find_if(
				FileStamps.begin(), FileStamps.end(),
				[&input] (const SBuildFileStamp& Stamp) { return Stamp.Name == input.MountPath; });
			const auto before = preSend.find(input.MountPath);
			if (read == EInputResult::Ok)
			{
				bChanged = bChanged || stamp == FileStamps.end() || !IsReportedStat(*stamp, input)
					|| (before != preSend.end()
						&& (!before->second || before->second->Size != stamp->Size
							|| before->second->LastWriteTime != stamp->LastWriteTime
							|| !HasAllIdentity(before->second->Identity, stamp->Identity)));
			}
			else
			{
				bChanged = bChanged || input.bExists || (before != preSend.end() && before->second.has_value());
			}
		}
		const std::optional<platform::SFileStat> sourceAfter = platform::Stat(Plan.SourcePath);
		bChanged = bChanged || !SourceStat || !sourceAfter || !IsSameStat(*SourceStat, *sourceAfter);
		if (!IsSameToolIdentity(Out.Identity, *KeyedTool))
		{
			Tool.Discard = EToolDiscard::Identity;
			return EInputResult::Failed;
		}
		if (bChanged)
		{
			Tool.Discard = EToolDiscard::Changed;
			return EInputResult::Failed;
		}
		return EInputResult::Ok;
	}

	// One request to the tool (decision 18): not sent once Quiesce closed the hard cancel's gate, nor while a module barrier
	// holds the tools' requests (Aborted, both: log decision 32), nor for a step the scheduler cancelled (Cancelled: a soft
	// cancel before the request reached the tool); else Run's answer in OutResult.
	ESent SendTool (CExternalTools& Tools, const SToolRequest& Request, SToolResult& Result, EBuildResult& OutResult)
	{
		if ((Plan.ToolsAborted != nullptr && Plan.ToolsAborted->load(std::memory_order_seq_cst))
			|| (Plan.ToolsHeld != nullptr && Plan.ToolsHeld->load(std::memory_order_seq_cst)))
		{
			return ESent::Aborted;
		}
		if (CBuildStepContext::IsCancelled())
		{
			return ESent::Cancelled;
		}
		OutResult = Tools.Run(Request, Result);
		return ESent::Sent;
	}

	// An info diagnostic of the step (the tool's log).
	void ReportInfo (FString Message)
	{
		SDiagnostic diagnostic;
		diagnostic.Severity = ESeverity::Info;
		diagnostic.Message = std::move(Message);
		Report(diagnostic);
	}

	// M9c (decision 22): what RunTool needs of the run, set by the step's runner before the build - the identity the step's
	// key holds, the source's stat when the runner read it (equal before and after the read), how the determinism check
	// asks - and what it did.
	const SToolIdentity* KeyedTool = nullptr;
	std::optional<platform::SFileStat> SourceStat;
	SToolRunOptions ToolOptions;
	SToolRun Tool;

	// The record's row renames (FindSubAssetRenames), recorded as the one "MetaSection" input: only that section, so an edit of
	// anything else in the meta leaves the step current.
	virtual void GetSubAssetRenames (std::vector<std::pair<FString, FString>>& Out) override
	{
		Out = FindSubAssetRenames(Meta.Get());
		Inputs.push_back(SDdcInput { MetaSectionInputKind, RenamedMetaSection, HashSubAssetRenames(Out), 0u });
	}

	// The id that the record's current label Label has, renames included (FindSubAssetId, through the plan's registry view),
	// recorded as the "SubAsset" input Label: a rename rebuilds the steps that asked for a label it moved, and no others.
	virtual uint64 GetSubAssetId (FStringView Label) override
	{
		const uint64 subId = Plan.View ? FindSubAssetId(*Plan.View, Plan.RecordId, Label) : 0u;
		Inputs.push_back(SDdcInput { kSubAssetInputKind, FString(Label), HashSubAssetId(subId), 0u });
		return subId;
	}

	// M9c decision 11: the record has a Translate step - this step is one, or is fed by one (its plan's TranslateKey).
	virtual bool HasTranslate () const override { return Plan.Translator != nullptr || !Plan.TranslateKey.IsEmpty(); }

	// The asset Id names, for a diagnostic: its record's mount path in the plan's registry view, else its id64 in hex.
	FString DescribeAsset (SAssetId64 Id) const
	{
		SAssetData data;
		if (const std::optional<SRecordId> record = Plan.View ? Plan.View->Find(Id) : std::nullopt;
			record && Plan.View->GetRecord(*record, data))
		{
			return FString(data.MountPath);
		}
		return ToHex64(Id.Value);
	}

	// A File input's stamp, kept for a Translate step only (RecordsFileStamps).
	void NoteStamp (std::optional<SBuildFileStamp>& Stamp)
	{
		if (Stamp && RecordsFileStamps(Plan))
		{
			NoteFileStamp(FileStamps, std::move(*Stamp));
		}
	}

	static hash::SContentHash HashPathResolution (const SAssetId& Id) noexcept
	{
		uint8 bytes[SGuid::Size + 8u] = {};
		std::memcpy(bytes, Id.Guid.Bytes, SGuid::Size);
		for (uint32 i = 0u; i < 8u; ++i)
		{
			bytes[SGuid::Size + i] = static_cast<uint8>(Id.SubId >> (8u * i));
		}
		return hash::HashContent(bytes);
	}

	const SStepPlan& Plan;
	const CBuildStepContext& StepContext;
	CRecordMeta& Meta;
	std::span<const uint8> Source;
	const bool bLazySource;   // the source is outside the key: ReadSource reads it as a File input
	bool bSourceRead = false;
	std::vector<uint8> LazySource;
	STargetView Target;
	std::vector<SDdcInput> Inputs;
	std::vector<SBuildFileStamp> FileStamps;   // of the File inputs read whole between two equal stats
	std::vector<FString> Needed;
	std::vector<SAssetId> References;
	std::vector<SDiagnostic> Diagnostics;
	std::vector<SAssetHeapBlock> Scratch;
	std::vector<std::unique_ptr<std::vector<uint8>>> UpstreamBytes;
	bool bUnreliable = false;                // an input could not be read for a reason outside the inputs (a DDC record gone)
	std::vector<SDamagedUpstream> Damaged;   // the stored upstream outputs GetUpstream found unreadable
};


// ---------------- A step on its worker ----------------

/**
 * Whether a recorded discovered input still has its content, judged on a worker (I/O allowed). Meta: the meta the step reads.
 * OutStamps, when given, gets the stamp of a File input found current (SBuildFileStamp: read whole between two equal stats),
 * so a state or DDC hit records what the main thread judges it by next time.
 */
bool IsInputCurrentOnWorker (
	const SStepPlan& Plan,
	const CBuildStepContext& Step,
	CRecordMeta& Meta,
	const SDdcInput& Input,
	std::vector<SBuildFileStamp>* OutStamps = nullptr)
{
	if (Input.Kind == "File")
	{
		const std::optional<std::filesystem::path> path =
			Plan.Mounts != nullptr ? Plan.Mounts->FromMountPath(Input.Name) : std::nullopt;
		SStampedRead read = path ? ReadStamped(Input.Name, *path) : SStampedRead {};
		if (!read.Bytes)
		{
			return !Input.Hash.IsValid() && Input.Size == 0u;   // recorded missing, still missing
		}
		const bool bCurrent = read.Bytes->size() == Input.Size && hash::HashContent(*read.Bytes) == Input.Hash;
		if (bCurrent && OutStamps != nullptr && read.Stamp)
		{
			NoteFileStamp(*OutStamps, std::move(*read.Stamp));
		}
		return bCurrent;
	}
	if (Input.Kind == RemapInputKind)
	{
		return Plan.View
			&& HashRemapResolution(FindRemapTarget(*Plan.View, Plan.RecordId, Input.Name.View())) == Input.Hash;
	}
	if (Input.Kind == MetaSectionInputKind)
	{
		return Input.Name == RenamedMetaSection && HashSubAssetRenames(FindSubAssetRenames(Meta.Get())) == Input.Hash;
	}
	if (Input.Kind == kSubAssetInputKind)
	{
		return Plan.View && HashSubAssetId(FindSubAssetId(*Plan.View, Plan.RecordId, Input.Name.View())) == Input.Hash;
	}
	if (Input.Kind == "Schema")
	{
		return HashSchemaInput(Input.Name) == Input.Hash;
	}
	if (Input.Kind == "Path")
	{
		const SAssetId id = Plan.View ? ResolvePathText(*Plan.View, Input.Name.View()) : SAssetId {};
		return CBuildContext::HashPathResolution(id) == Input.Hash;
	}
	if (Input.Kind == "Upstream")
	{
		// "<id64>/<value>" or "I:<id64>/<value>": current when the restarted step was handed that upstream's output (an asset's
		// step's, or a record's Translate step's) and it holds this content.
		const std::optional<SUpstreamInputName> name = ParseUpstreamInputName(Input.Name);
		const std::vector<uint8>* summary = name ? Step.FindInput(name->GetSchedulerKey()) : nullptr;
		SUpstreamSummary upstream;
		if (summary == nullptr || !DecodeUpstreamSummary(*summary, upstream) || !upstream.InMemory.IsEmpty())
		{
			return false;
		}
		const std::optional<SDdcRecord> record =
			Plan.Ddc->GetRecord(upstream.Bucket, upstream.Key, EDdcRead::MetadataOnly);
		const SDdcValue* const value = record ? record->FindValue(name->Value) : nullptr;
		return value != nullptr && value->RawHash == Input.Hash && value->RawSize == Input.Size;
	}
	if (Input.Kind == AbsentAssetInputKind)
	{
		return Plan.View && IsAbsentAssetCurrent(*Plan.View, Plan.bScanComplete, Input);
	}
	return false;
}

// Whether Key selects a DDC hit for -Ddc:Verify (the shader cache's rule: the Key's first bytes pick the same share, and
// the same steps, on every run).
bool IsSelectedForVerify (const hash::SContentHash& Key, float Percent) noexcept
{
	if (Percent <= 0.0f)
	{
		return false;
	}
	if (Percent >= 100.0f)
	{
		return true;
	}
	const uint32 value = static_cast<uint32>(Key.Bytes[0]) | (static_cast<uint32>(Key.Bytes[1]) << 8u)
		| (static_cast<uint32>(Key.Bytes[2]) << 16u) | (static_cast<uint32>(Key.Bytes[3]) << 24u);
	return static_cast<float>(value % 10000u) < Percent * 100.0f;
}

/**
 * VCS001 (decision 46): a hashed FRT text file - the extensions Assets/Meta/Validation.cpp checks for CRLF - whose bytes
 * hold a CRLF would hash differently in another checkout, so it builds in memory and is never stored.
 */
constexpr FStringLiteral HashedTextExtensions[] = { ".yml", ".frt", ".csv", ".ini", ".frtinputmap", ".frtinputaction" };

bool IsCrLfHashedText (FStringView MountPath, std::span<const uint8> Bytes) noexcept
{
	const bool bHashedText = std::any_of(
		std::begin(HashedTextExtensions), std::end(HashedTextExtensions),
		[MountPath] (FStringLiteral Extension) { return MountPath.EndsWith<ESearchCase::IgnoreCaseAscii>(Extension); });
	if (!bHashedText)
	{
		return false;
	}
	for (size_t i = 0u; i + 1u < Bytes.size(); ++i)
	{
		if (Bytes[i] == static_cast<uint8>('\r') && Bytes[i + 1u] == static_cast<uint8>('\n'))
		{
			return true;
		}
	}
	return false;
}

// Why Outputs cannot be stored (empty when they can): Header first (a builder's: the chunk a loader reads first; a Translate
// step's values are read by name, so any name may come first), names unique and non-empty, sizes within a chunk.
FString CheckOutputs (const SBuildOutputs& Outputs, bool bHeaderFirst)
{
	if (Outputs.Values.empty())
	{
		return FString(bHeaderFirst ? "its first output value is not \"Header\"" : "it wrote no value");
	}
	if (bHeaderFirst && Outputs.Values[0].Name != "Header")
	{
		return FString("its first output value is not \"Header\"");
	}
	for (size_t i = 0u; i < Outputs.Values.size(); ++i)
	{
		const SBuildOutputValue& value = Outputs.Values[i];
		if (value.Name.IsEmpty())
		{
			return FString::Format("output value {} has no name", i);
		}
		if (value.Bytes.size() > ~0u)
		{
			return FString::Format(
				"output value '{}' is {} bytes, more than a chunk holds", value.Name, value.Bytes.size());
		}
		for (size_t j = 0u; j < i; ++j)
		{
			if (Outputs.Values[j].Name == value.Name)
			{
				return FString::Format("output value '{}' is written twice", value.Name);
			}
		}
	}
	return FString();
}


class CStepRunner
{
public:
	CStepRunner (SStepRun& InRun, CBuildStepContext& InStep)
		: Plan(InRun.Plan)
		, Out(InRun.Outcome)
		, Step(InStep)
	{}

	SBuildStepResult Execute ()
	{
		Out = SStepOutcome {};
		if (CBuildStepContext::IsCancelled())
		{
			Out.Entry.Step = Plan.Step;
			return SBuildStepResult::Failure("cancelled");   // dropped before it read or journaled anything
		}
		ResetEntry();

		// 0. A step fed by its record's Translate step keys that step's values (MakeKeyBlob's Declared), so it needs that step
		// before anything else: the scheduler builds it first - one step for every step of the record - and this step's
		// builder never runs only to ask GetIntermediate and restart. Once it is there, a state hit is judged with its summary
		// in hand (a recorded Upstream input of it is current), so a step whose own inputs did not change runs no builder.
		// A determinism check needs the Translate step's own check too (§7.7: Assimp's determinism is proven by
		// --determinism-check): one per record, whose BUILD002 fails every check that needs it.
		std::vector<SDeclaredValue> declared;
		if (IsFedByTranslate(Plan))
		{
			const std::vector<uint8>* const summary = Step.FindInput(Plan.TranslateKey);
			std::vector<FString> needed;
			if (summary == nullptr)
			{
				needed.push_back(Plan.TranslateKey);
			}
			if (FString check = MakeTranslateCheckKey(Plan.RecordId);
				Plan.Kind == EStepKind::Check && Step.FindInput(check) == nullptr)
			{
				needed.push_back(std::move(check));
			}
			if (!needed.empty())
			{
				Out.bRestarted = true;
				return SBuildStepResult::Need(std::move(needed));
			}
			if (std::optional<SBuildStepResult> failed = ReadDeclared(*summary, declared))
			{
				return std::move(*failed);
			}
		}

		// M9c decision 22: a tool step whose result RunTool's re-check discarded is planned again here, on its worker - its
		// source read and hashed again, its key made again (with the tool's identity of now), BuildState and the DDC judged
		// again, the tool asked again - never published; a second consecutive discard fails it. A determinism check whose
		// builds a change or an identity change set apart is checked again the same way, once (decision 24).
		for (uint32 attempt = 0u;; ++attempt)
		{
			SBuildStepResult result = RunKeyed(declared);
			const EToolDiscard discarded = std::exchange(Discarded, EToolDiscard::None);
			if (discarded == EToolDiscard::None)
			{
				return result;
			}
			if (attempt >= 1u)
			{
				Out.bRecordFailure = false;   // not the step's failure: the next plan asks the tool again
				return Fail(
					Plan.Kind == EStepKind::Check
						? FString(
							discarded == EToolDiscard::Identity
								? "the determinism check is void: the tool's identity changed between its two builds, twice; run the check again"
								: "changed while checked: the source or an input changed between the determinism check's two builds, twice; no verdict")
						: FString(
							discarded == EToolDiscard::Identity
								? "the source kept changing while the tool ran: the tool's identity changed between the step's key and its answer, twice"
								: "the source kept changing while the tool ran"));
			}
			RestartOutcome();
		}
	}

	// The keyed part of a run (Execute's steps 1 to 6), once per plan of the step on its worker.
	SBuildStepResult RunKeyed (std::span<const SDeclaredValue> declared)
	{
		// 1. The source: read whole, hashed, and stamped with the registry's stat when the file still has it. A step whose key
		// holds no source (bKeySource: a step of a record with a Translate step) reads it only if its builder asks
		// (CBuildContext::ReadSource, a recorded File input). Its stat when it was read stays for RunTool's re-check (decision
		// 22) and the label index's key (decision 29).
		SourceStat.reset();
		Meta.emplace(Plan);
		std::vector<uint8> source;
		const hash::SContentHash* sourceHash = nullptr;
		if (Plan.TransientDocument)
		{
			FString text;
			SDiagnostic error;
			if (!Plan.TransientDocument->Emit(Plan.RecordType, text, &error))
			{
				return Fail(FString::Format("the unsaved document cannot be written for its build: {}", error.Message));
			}
			source.assign(
				reinterpret_cast<const uint8*>(text.GetData()),
				reinterpret_cast<const uint8*>(text.GetData()) + text.Len());
		}
		else if (!Plan.SourcePath.empty() && Plan.bKeySource)
		{
			const std::optional<platform::SFileStat> before = platform::Stat(Plan.SourcePath);
			FString error;
			std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Plan.SourcePath, &error);
			if (!bytes)
			{
				return Fail(FString::Format("its source {} cannot be read: {}", Plan.FileMountPath, error));
			}
			source = std::move(*bytes);
			const std::optional<platform::SFileStat> after = platform::Stat(Plan.SourcePath);
			Out.Entry.Source.Hash = hash::HashContent(source);
			Out.Entry.Source.Size = source.size();
			const bool bRegistryStat = before && after && before->Size == Plan.FileSize
				&& before->LastWriteTime == Plan.FileTime && HasAllIdentity(before->Identity, Plan.FileIdentity)
				&& after->Size == before->Size && after->LastWriteTime == before->LastWriteTime
				&& HasAllIdentity(after->Identity, before->Identity) && source.size() == before->Size;
			if (bRegistryStat)
			{
				Out.Entry.Source.LastWriteTime = Plan.FileTime;
				Out.Entry.Source.Identity = Plan.FileIdentity;
			}
			if (before && after && IsSameStat(*before, *after) && source.size() == before->Size)
			{
				SourceStat = *before;
			}
			sourceHash = &Out.Entry.Source.Hash;
		}

		// 2. Settings and the key, and the AnalyzeStamp the step is built for (M8 decision 25): for an importer with settings,
		// and for a file with a meta, whose nonce the key holds, the stamp of what is resolved here; otherwise the record's as
		// planned, so an entry never pairs a stamp with settings or a nonce it was not keyed with. A tool step (M9c) also takes the
		// AnalyzeHash its record's Analyze sees (the label index's key, decision 29), and keys its tool's identity (decision
		// 23): the one CExternalTools knows, else - a cold identity cache - the one a process started for its hello says
		// (EnsureIdentity, decision 16; the export reuses that process); a tool that cannot say it fails the step with IMP010.
		SResolvedSettings settings;
		Out.Entry.AnalyzeStamp = Plan.AnalyzeStamp;
		LabelAnalyzeHash.reset();
		std::optional<SGuid> rebuildNonce;
		const bool bTool = IsToolStep();
		if (Plan.bImporterHasSettings || bTool
			|| (Plan.View && HasMeta(*Plan.View, Plan.RecordId, Plan.FileMountPath.View())))
		{
			SResolvedSettings resolved = ResolveSettings(Out.Entry.AnalyzeStamp, bTool ? &LabelAnalyzeHash : nullptr);
			if (Plan.bImporterHasSettings)
			{
				settings = std::move(resolved);
			}
			if (const SAssetMeta* const meta = Meta->Get(); meta != nullptr)
			{
				rebuildNonce = meta->RebuildNonce;
			}
		}
		std::optional<SToolKey> toolKey;
		if (bTool)
		{
			CExternalTools& tools = CExternalTools::Get();
			std::optional<SToolIdentity> identity = tools.GetStatus(Plan.ToolName).Identity;
			if (!identity)
			{
				// A start for the tool's hello is a tool request too (decision 18): counted in flight, so Quiesce's window waits
				// for it and its abort reaches it, and never made once the hard cancel's gate closed or the step was cancelled
				// (RunTool would send nothing after it).
				const CToolsInFlight inFlight(Plan.ToolsInFlight);
				if (!IsToolsGateClosed() && !CBuildStepContext::IsCancelled())
				{
					identity = tools.EnsureIdentity(Plan.ToolName);
				}
				if (IsToolsGateClosed())
				{
					Out.bToolAborted = true;   // a hard cancel: nothing committed
					Out.bRecordFailure = false;
					return SBuildStepResult::Failure("cancelled: a hard cancel ended the external tool's request");
				}
				if (CBuildStepContext::IsCancelled())
				{
					Out.bRecordFailure = false;
					return SBuildStepResult::Failure("cancelled");
				}
			}
			if (!identity)
			{
				Out.bRecordFailure = false;   // the tool's, not the step's: the next plan asks again
				// An available tool that could not say its identity (no scratch directory, its start ended by an abort) has no
				// IMP010 text of its own (T-Result request C5): the host log has the reason (CExternalTools::EnsureIdentity logs it).
				FString why = DescribeToolUnavailable(tools.GetStatus(Plan.ToolName));
				if (why.IsEmpty())
				{
					why = FString::Format(
						"{} could not report its identity (its process did not start; the log says why)",
						Plan.ToolName);
				}
				return Fail(FString::Format("{}: {}", FormatDiagnosticCode(Imp010), why));
			}
			Out.KeyedTool = std::move(identity);
			toolKey = SToolKey { Plan.ToolName.View(), &*Out.KeyedTool };
		}
		SBuilderKeyVersion version;
		FString keyError;
		const std::optional<std::vector<uint8>> keyBlob = MakeKeyBlob(
			Plan.KeyParts, Plan.Builder, settings, sourceHash, source.size(), version, &keyError, std::nullopt,
			declared, toolKey ? &*toolKey : nullptr, rebuildNonce);
		if (!keyBlob)
		{
			return Fail(FString::Format("its key cannot be written: {}", keyError));
		}
		Out.Entry.KeyBlob = *keyBlob;
		Out.Entry.StaticKey = MakeStaticKey(*keyBlob);

		// 3. A step that crashed its process stays refused while its key is unchanged (decision 54).
		if (Plan.bCrashed && (!Plan.CrashedKey || *Plan.CrashedKey == Out.Entry.StaticKey))
		{
			Out.bCrashRefused = true;
			Out.Entry.Status = EBuildStatus::Crashed;
			Out.Entry.Diagnostics.push_back(FString::Format(
				"build step {} crashed its process when it last ran: retry it (the Loaded assets "
				"window's Retry, assets build --retry) or change its source",
				Plan.StepText));
			const SBuildStepResult refused = SBuildStepResult::Failure(Out.Entry.Diagnostics.back());
			if (!Plan.CrashedWhy.IsEmpty())
			{
				Out.Entry.Diagnostics.push_back(Plan.CrashedWhy);   // a tool step's crash this session: the tool's last lines (M9c)
			}
			return refused;
		}

		if (Plan.Kind == EStepKind::Check)
		{
			return RunCheck(source, settings);
		}
		const bool bCrLf = !Plan.TransientDocument && (bFedFromMemory || IsCrLfHashedText(Plan.FileMountPath, source));
		const bool bTransient =
			Plan.Kind == EStepKind::Transient || Plan.BuilderInfo.Cache == ECachePolicy::Transient || bCrLf;
		if (bTransient)
		{
			const FString why = Plan.TransientDocument ? FString("an unsaved edit")
				: Plan.BuilderInfo.Cache == ECachePolicy::Transient
					? FString::Format("the {} builder keeps its outputs in memory", Plan.BuilderName)
				: FString::Format("VCS001: its source {} has CRLF line endings", Plan.FileMountPath);
			return RunTransient(source, settings, why, bCrLf && Plan.Translator != nullptr);
		}

		// 4. BuildState: the recorded entry is still current. A Translate step's File inputs' stamps are taken anew as they are
		// judged (RecordsFileStamps). A tool step's hit is one only while its stored record still gives its Labels value
		// (TakeHitLabels); else it builds again, overwriting what of the record it finds. A Rebuild keeps the hit, here or in the
		// DDC, for step 6 to compare with.
		std::optional<SBuildStateEntry> hit;
		std::vector<SBuildFileStamp> stamps;
		bool bLabelsLost = false;
		if (!Plan.bBypass && Plan.Previous && Plan.Previous->StaticKey == Out.Entry.StaticKey
			&& AreInputsCurrent(Plan.Previous->Inputs, RecordsFileStamps(Plan) ? &stamps : nullptr))
		{
			Out.Entry.FileStamps = std::move(stamps);
			bLabelsLost = Plan.Previous->Status == EBuildStatus::Ok && !Plan.Previous->Locations.empty()
				&& !TakeHitLabels(Plan.Previous->Key, Plan.Previous->ValueNames);
			if (Plan.Previous->Status == EBuildStatus::Ok && !Plan.Previous->Locations.empty() && !bLabelsLost)
			{
				Out.Entry.Key = Plan.Previous->Key;
				Out.Entry.Inputs = Plan.Previous->Inputs;
				Out.Entry.Locations = Plan.Previous->Locations;
				Out.Entry.ValueNames = Plan.Previous->ValueNames;
				Out.Entry.Diagnostics = Plan.Previous->Diagnostics;
				Out.Entry.Status = EBuildStatus::Ok;
				Out.bStateHit = true;
				if (Plan.bRebuild)
				{
					hit = Out.Entry;
				}
				else
				{
					// -Ddc:Verify judges what loads read, and a current entry's locations are DDC values like a Get's: a warm
					// start (or a scripted run over the owner's BuildState) would otherwise verify nothing.
					if (IsSelectedForVerify(Plan.Previous->Key, Plan.VerifyPercent))
					{
						Verify(Plan.Previous->Key, source, settings);
					}
					return Succeed();
				}
			}
			if (Plan.Previous->Status == EBuildStatus::Failed && !Plan.bRetry)
			{
				Out.Entry.Status = EBuildStatus::Failed;
				Out.Entry.Inputs = Plan.Previous->Inputs;
				Out.Entry.Diagnostics = Plan.Previous->Diagnostics;
				Out.bStateHit = true;   // the recorded failure still holds: nothing new to record
				return SBuildStepResult::Failure(
					Out.Entry.Diagnostics.empty() ? FString("it failed") : Out.Entry.Diagnostics.front());
			}
		}

		// 5. The DDC.
		bool bForceTransient = false;
		// What of the record is damaged goes, and nothing else (M8 XF5): another asset with the same inputs has the same key,
		// and its load may be reading the whole files now - DirectStorage's open fails beside a delete's handle, and a deleted
		// file fails its read for good. The Put below (Overwrite) then writes what went and leaves what holds its bytes.
		if (Plan.bDeleteRecord && !Plan.Ddc->DeleteRecordIfDamaged(Plan.DeleteBucket, Plan.DeleteKey))
		{
			// A damaged value file is held, so a Put would not replace it; or all is whole but a handle still refuses the
			// loads' reads of it (write or delete access beside DirectStorage, which shares reading only), so a Put would
			// publish the same files and the next read would fail the same way. This rebuild stays in memory (BuildProvider.h).
			bForceTransient = true;
		}
		if (bForceTransient)
		{
			return RunTransient(
				source, settings,
				"its DDC files are held: a damaged one cannot be replaced, or the loads cannot open them");
		}
		if (!Plan.bBypass && !bLabelsLost && !hit)
		{
			SDdcManifestMatch match;
			// The stamps of every input set the manifest tried, a Translate step's: kept for the matched set's files.
			std::vector<SBuildFileStamp> judged;
			std::vector<SBuildFileStamp>* const judging = RecordsFileStamps(Plan) ? &judged : nullptr;
			const auto isCurrent = [this, judging] (const SDdcInput& Input)
			{
				return IsInputCurrentOnWorker(Plan, Step, *Meta, Input, judging);
			};
			std::optional<SDdcRecord> record =
				Plan.Ddc->Get(Plan.Bucket, Out.Entry.StaticKey, isCurrent, EDdcRead::MetadataOnly, &match);
			if (record)
			{
				std::vector<SDdcValueLocation> locations;
				std::vector<FString> names;
				const bool bLocated = Locate(*record, match.Key, locations, names);
				bLabelsLost = bLocated && !TakeHitLabels(match.Key, names);
				if (bLocated && !bLabelsLost)
				{
					Out.Entry.Key = match.Key;
					Out.Entry.Inputs = std::move(match.Inputs);
					Out.Entry.Locations = std::move(locations);
					Out.Entry.ValueNames = std::move(names);
					Out.Entry.FileStamps.clear();
					for (SBuildFileStamp& stamp : judged)
					{
						const bool bMatched = std::any_of(
							Out.Entry.Inputs.begin(), Out.Entry.Inputs.end(), [&stamp] (const SDdcInput& Input)
						{
							return Input.Kind == "File" && Input.Name == stamp.Name;
						});
						if (bMatched)
						{
							NoteFileStamp(Out.Entry.FileStamps, std::move(stamp));
						}
					}
					Out.Entry.Status = EBuildStatus::Ok;
					Out.bDdcHit = true;
					if (Plan.bRebuild)
					{
						hit = Out.Entry;
					}
					else
					{
						if (IsSelectedForVerify(match.Key, Plan.VerifyPercent))
						{
							Verify(match.Key, source, settings);
						}
						return Succeed();
					}
				}
			}
		}

		// 6. Build, store, locate.
		if (hit)
		{
			Out.Entry.Diagnostics.clear();   // the hit's: this build has its own
		}
		SBuildOutputs outputs;
		std::vector<SDdcInput> inputs;
		std::vector<FString> needed;
		std::vector<SDiagnostic> diagnostics;
		const EBuildResult result = Build(source, settings, outputs, inputs, needed, diagnostics);
		for (const SDiagnostic& diagnostic : diagnostics)
		{
			Out.Entry.Diagnostics.push_back(DescribeDiagnostic(diagnostic));
		}
		// M9c, a tool step's run (decisions 18, 22): a hard cancel commits nothing; a discarded result is planned again
		// (Execute); a crash of both processes fails the step, which the commit enters in the session's Crashed map - a
		// failure no later start keeps (a restart tries once more), so BuildState does not record it.
		if (LastTool.bAborted)
		{
			Out.bToolAborted = true;
			Out.bRecordFailure = false;
			return SBuildStepResult::Failure("cancelled: a hard cancel ended the external tool's request");
		}
		if (LastTool.Discard != EToolDiscard::None)
		{
			Discarded = LastTool.Discard;
			Out.bRecordFailure = false;
			return SBuildStepResult::Failure("the external tool's result was discarded: the step is planned again");
		}
		if (LastTool.bCrashed)
		{
			Out.bToolCrashed = true;
			Out.ToolCrash = LastTool.CrashWhy;
			Out.bRecordFailure = false;
		}
		if (LastTool.bUnavailable)
		{
			// IMP010, a tool that could not start: the tool's failure, never the file's (decision 18), so BuildState does not keep
			// it under the step's key - once the tool starts again (Reconfigure, the next host start) the step exports again.
			Out.bRecordFailure = false;
		}
		switch (result)
		{
			case EBuildResult::Ok: break;
			case EBuildResult::NeedInputs: Out.bRestarted = true; return SBuildStepResult::Need(std::move(needed));
			case EBuildResult::Cancelled: return SBuildStepResult::Failure("cancelled");
			case EBuildResult::Failed:
				// Recorded with what the builder read, so the failure ends when one of those inputs changes (a missing
				// input file or upstream that appears), not only at a Retry or a change of the step's own key.
				Out.Entry.Inputs = CDerivedDataCache::NormalizeInputs(inputs);
				Out.Entry.FileStamps = std::move(BuildFileStamps);
				return Fail(FString::Format("the {} builder failed", Plan.BuilderName));
		}
		if (const FString why = CheckOutputs(outputs, Plan.Translator == nullptr); !why.IsEmpty())
		{
			Out.Entry.Inputs = CDerivedDataCache::NormalizeInputs(inputs);
			Out.Entry.FileStamps = std::move(BuildFileStamps);
			return Fail(FString::Format("the {} builder's outputs cannot be stored: {}", Plan.BuilderName, why));
		}
		if (hit)
		{
			CompareRebuild(*hit, outputs, inputs);
			if (Out.bIdentical && CDerivedDataCache::NormalizeInputs(inputs) == hit->Inputs)
			{
				Out.Entry = std::move(*hit);   // stored already, and current
				return Succeed();
			}
			Out.bStateHit = false;
			Out.bDdcHit = false;
		}

		SDdcRecord record;
		record.Builder = Plan.BuilderName;
		record.Version = version.Version;
		// A tool step of a tool that is not deterministic, or whose identity failed a determinism check on this machine
		// (ToolVerdicts.txt), writes local-only records (M9c decision 24): a shared store never shares them.
		record.bDeterministic = Plan.BuilderInfo.bDeterministic && !version.bLocalOnly && !IsToolLocalOnly();
		for (SBuildOutputValue& value : outputs.Values)
		{
			if (IsToolStep() && value.Name == ToolLabelsValueName)
			{
				FreshLabels = value.Bytes;   // the label index's record, written at commit (decision 29)
			}
			SDdcValue stored;
			stored.Name = value.Name;
			stored.Bytes = std::move(value.Bytes);
			record.Values.push_back(std::move(stored));
		}
		FString putError;
		// Decision 36's rebuild after a failed read writes again every value file that does not read back with its bytes, even
		// one of the expected size: it may be the damaged file the read failed on (M8 decision 2), and a same-size damaged file
		// never matches. One that reads back with them stays for the loads of the same key (M8 XF5). So does a Rebuild, whose
		// stored values may have been unreadable.
		const std::optional<hash::SContentHash> key = Plan.Ddc->Put(
			Plan.Bucket, Out.Entry.StaticKey, inputs, record, &putError,
			Plan.bBypass || Plan.bRebuild || bLabelsLost ? EPutValues::Overwrite : EPutValues::SkipExisting);
		if (!key)
		{
			Out.bRecordFailure = false;   // a full disk or a held file: the next Ensure tries again
			return Fail(FString::Format("its outputs cannot be written to the DDC: {}", putError));
		}
		const std::optional<SDdcRecord> written = Plan.Ddc->GetRecord(Plan.Bucket, *key, EDdcRead::MetadataOnly);
		std::vector<SDdcValueLocation> locations;
		std::vector<FString> names;
		if (!written || !Locate(*written, *key, locations, names))
		{
			Out.bRecordFailure = false;   // a concurrent GC, say: the next Ensure tries again
			return Fail("its record cannot be read back from the DDC to locate its values");
		}
		Out.Entry.Key = *key;
		Out.Entry.Inputs = CDerivedDataCache::NormalizeInputs(inputs);
		Out.Entry.Locations = std::move(locations);
		Out.Entry.ValueNames = std::move(names);
		Out.Entry.FileStamps = std::move(BuildFileStamps);
		Out.Entry.Status = EBuildStatus::Ok;
		return Succeed();
	}

private:
	/**
	 * The values of the record's Translate step this step reads (IsDeclaredValue: texture-2), by output hash, into OutDeclared,
	 * from the summary the scheduler handed this step: its DDC record's metadata, the values in their order (as the main thread
	 * takes them from its BuildState entry, DeclaredFromEntry). Those of a Translate step built in memory for a CRLF source are in
	 * its summary, and this step then builds in memory too (bFedFromMemory). None for one built in memory for another reason:
	 * this step keys without them, and its builder's GetIntermediate says why it cannot read the value. A record gone or
	 * damaged behind the Translate step's current entry (M8 decision 2) is reported as GetIntermediate reports it - the
	 * Translate step is rebuilt with the repair and this step's request runs again - and fails this run: the result returned.
	 */
	std::optional<SBuildStepResult> ReadDeclared (
		std::span<const uint8> Summary,
		std::vector<SDeclaredValue>& OutDeclared)
	{
		SUpstreamSummary upstream;
		if (!DecodeUpstreamSummary(Summary, upstream))
		{
			Out.bRecordFailure = false;
			return Fail("its Translate step's summary does not decode");
		}
		bFedFromMemory = !upstream.Values.empty();
		for (const SUpstreamSummary::SValue& value : upstream.Values)
		{
			if (IsDeclaredValue(Plan.KeyParts.Label.View(), value.Name.View()))
			{
				OutDeclared.push_back(
					SDeclaredValue { value.Name, hash::HashContent(value.Bytes), value.Bytes.size() });
			}
		}
		if (!upstream.InMemory.IsEmpty())
		{
			return std::nullopt;
		}
		const std::optional<SDdcRecord> record =
			Plan.Ddc->GetRecord(upstream.Bucket, upstream.Key, EDdcRead::MetadataOnly);
		if (!record)
		{
			const SDamagedUpstream damaged { Plan.RecordId, upstream.Bucket, upstream.Key, true };
			if (Plan.DamagedUpstreams != nullptr)
			{
				Plan.DamagedUpstreams->Add(damaged);
			}
			Out.DamagedUpstreams.push_back(damaged);
			Out.bRecordFailure = false;
			return Fail("its Translate step's stored intermediate is not readable from the DDC: it is built again");
		}
		for (const SDdcValue& value : record->Values)
		{
			if (IsDeclaredValue(Plan.KeyParts.Label.View(), value.Name.View()))
			{
				OutDeclared.push_back(SDeclaredValue { value.Name, value.RawHash, value.RawSize });
			}
		}
		return std::nullopt;
	}

	/**
	 * The file's settings as Analyze resolves them (the rules, then its meta), and in OutStamp the AnalyzeStamp they give
	 * the record, made as the registry makes it (AssetRegistry.cpp: the importer's AnalyzeVersion and the AnalyzeHash with
	 * the folder's analyze filter hash): equal to the record's stamp when the registry analyzed the file with these
	 * settings, another when the meta or the rules changed since (or change back later), so an entry never pairs a stamp
	 * with settings it was not keyed with. 0 (unknown) when the folder's rules cannot be read or now name another importer.
	 * OutAnalyzeHash, when given, gets the settings' own AnalyzeHash, without the folder's analyze filter hash the stamp folds
	 * in - as the registry hands it to a tool importer's Analyze (SResolvedSettings::AnalyzeHash there): the label index's key
	 * term (M9c decision 29; the cross-piece review's unavailable-1: the labels never depend on the Types filter or Validation,
	 * which act on Analyze's result), which that Analyze computes alike; unset when the stamp is unknown.
	 */
	SResolvedSettings ResolveSettings (uint64& OutStamp, std::optional<uint64>* OutAnalyzeHash = nullptr)
	{
		OutStamp = 0u;
		if (Plan.Rules == nullptr)
		{
			return {};
		}
		std::vector<SDiagnostic> ignored;
		const std::shared_ptr<const SScanScope> scope =
			Plan.Rules->OpenFolderScope(GetMountPathParent(Plan.FileMountPath), ignored);
		if (!scope)
		{
			return {};
		}
		// The meta's Settings beat every rule (§3.5.2): from the meta as Analyze reads it (CRecordMeta: a Broken or lost one's are
		// its last good meta's), never the rules' alone, so the step builds with the settings its record was analyzed with, and a
		// tool step keys the label index as that Analyze reads it (the XF3 review's label lens 4, Codex 3).
		SFileFacts facts;
		facts.Type = Plan.RecordType;
		facts.Meta = Meta->Get();
		SEffectiveFileSettings effective = Plan.Rules->ResolveFile(*scope, Plan.FileMountPath, facts, false);
		if (effective.Importer != nullptr && FStringView(effective.Importer->Name) == Plan.ImporterName.View())
		{
			OutStamp = MakeRecordAnalyzeStamp(
				*effective.Importer, effective.Settings.AnalyzeHash ^ Plan.Rules->GetAnalyzeFilterHash(*scope));
			if (OutAnalyzeHash != nullptr)
			{
				*OutAnalyzeHash = effective.Settings.AnalyzeHash;
			}
		}
		return std::move(effective.Settings);
	}

	// A tool step (M9c): a Translate step whose importer runs an external tool.
	[[nodiscard]] bool IsToolStep () const noexcept { return Plan.Translator != nullptr && !Plan.ToolName.IsEmpty(); }

	// Quiesce closed the hard cancel's gate (decision 18), or a module barrier holds the tools' requests (log decision 32): no
	// tool request is made now.
	[[nodiscard]] bool IsToolsGateClosed () const noexcept
	{
		return (Plan.ToolsAborted != nullptr && Plan.ToolsAborted->load(std::memory_order_seq_cst))
			|| (Plan.ToolsHeld != nullptr && Plan.ToolsHeld->load(std::memory_order_seq_cst));
	}

	/**
	 * Whether the tool step's records stay local-only (decision 24): its tool is not deterministic (the code list's
	 * bDeterministic), or the identity its key holds is listed in ToolVerdicts.txt (a determinism check found it was not).
	 */
	[[nodiscard]] bool IsToolLocalOnly () const
	{
		if (!IsToolStep() || !Out.KeyedTool)
		{
			return false;
		}
		if (!CExternalTools::Get().GetStatus(Plan.ToolName).Info.bDeterministic)
		{
			return true;
		}
		const FString verdict = MakeToolVerdict(Plan.ToolName.View(), *Out.KeyedTool);
		const std::vector<FString> verdicts = Plan.Ddc->ReadToolVerdicts();
		return std::find(verdicts.begin(), verdicts.end(), verdict) != verdicts.end();
	}

	// A tool step that failed a determinism check or -Ddc:Verify with equal stamps and equal identities: its verdict line
	// (decision 24), once per machine, read by every later tool step of that identity (IsToolLocalOnly).
	void AppendToolVerdict (const SToolIdentity& Identity) const
	{
		FString error;
		if (!Plan.Ddc->AppendToolVerdict(MakeToolVerdict(Plan.ToolName.View(), Identity).View(), &error))
		{
			log::Warning(
				log::Assets, "build step {}: its tool's determinism verdict could not be written: {}", Plan.StepText,
				error);
		}
	}

	/**
	 * Whether a hit of a tool step (decision 29) still gives its Labels value - read from its stored record under Key, and kept
	 * for NoteLabels - when its record names one (ValueNames). The commit writes the label index's record from it, and a
	 * LabelsPending record's re-analysis needs that record: a hit without it (a DDC emptied or damaged under a kept BuildState
	 * entry) would tell the hook Ready with no labels to find, and the record would wait for them for good. So such a hit is
	 * none: the step builds again. True for every other step, and for a tool step whose Translate writes no Labels value.
	 */
	[[nodiscard]] bool TakeHitLabels (const hash::SContentHash& Key, std::span<const FString> ValueNames)
	{
		if (!IsToolStep() || Plan.Kind != EStepKind::Store
			|| std::none_of(
				ValueNames.begin(), ValueNames.end(), [] (const FString& Name) { return Name == ToolLabelsValueName; }))
		{
			return true;
		}
		const std::optional<SDdcRecord> record = Plan.Ddc->GetRecord(Plan.Bucket, Key, EDdcRead::Values);
		const SDdcValue* const value = record ? record->FindValue(ToolLabelsValueName) : nullptr;
		if (value == nullptr)
		{
			log::Info(
				log::Assets, "build step {}: its stored Labels value is not readable from the DDC: it is built again",
				Plan.StepText);
			return false;
		}
		FreshLabels = value->Bytes;
		return true;
	}

	/**
	 * A tool step that succeeded (a build, a DDC or BuildState hit) keeps the label index's record for its commit (decision
	 * 29): keyed by the importer's AnalyzeVersion, the Translate row's version, the script hash of the identity its key holds
	 * (the result's: RunTool checked they are one), the AnalyzeHash its record's Analyze sees, the source's mount path (where
	 * the export resolved its relative references: labels-1) and its stat when it was read; holding the step's "Labels" value
	 * (the build's, else its stored record's) and its Build:File inputs' stamps (a pass-through image's source is no
	 * Build:File input). None for a step whose Translate writes no Labels value. A hit's value is the one TakeHitLabels read.
	 */
	void NoteLabels ()
	{
		if (!IsToolStep() || Plan.Kind != EStepKind::Store || !Out.KeyedTool || !LabelAnalyzeHash || !SourceStat)
		{
			return;
		}
		std::optional<std::vector<uint8>> labels = std::exchange(FreshLabels, std::nullopt);
		if (!labels)
		{
			const std::optional<SDdcRecord> record = Plan.Ddc->GetRecord(Plan.Bucket, Out.Entry.Key, EDdcRead::Values);
			const SDdcValue* const value = record ? record->FindValue(ToolLabelsValueName) : nullptr;
			if (value == nullptr)
			{
				return;
			}
			labels = value->Bytes;
		}
		const SImporterDesc* const importer = FindImporter(Plan.ImporterName);
		SBuilderKeyVersion version;
		if (importer == nullptr || !FindTranslateKeyVersion(Plan.BuilderName, version))
		{
			return;
		}
		const hash::SContentHash key = MakeToolLabelKey(
			importer->AnalyzeVersion, version, Out.KeyedTool->ScriptHash, *LabelAnalyzeHash, Plan.FileMountPath.View(),
			SourceStat->Identity, SourceStat->Size, SourceStat->LastWriteTime);
		Out.Labels.emplace(key, SToolLabelRecord { std::move(*labels), Out.Entry.FileStamps });
		Out.LabelSource = SourceStat;
	}

	// The outcome the run starts with: its step, and the last good output, which stays unless this run replaces it.
	void ResetEntry ()
	{
		Out.Entry.Step = Plan.Step;
		if (Plan.Previous)
		{
			Out.Entry.Key = Plan.Previous->Key;
			Out.Entry.Locations = Plan.Previous->Locations;
			Out.Entry.ValueNames = Plan.Previous->ValueNames;
		}
	}

	// A discarded tool run's outcome goes, but the builds and journal lines it made (M9c decision 22).
	void RestartOutcome ()
	{
		const uint32 builds = Out.BuildCount;
		const uint32 journalLines = Out.JournalLines;
		const bool bBuilt = Out.bBuilt;
		Out = SStepOutcome {};
		Out.BuildCount = builds;
		Out.JournalLines = journalLines;
		Out.bBuilt = bBuilt;
		ResetEntry();
		FreshLabels.reset();
	}

	bool AreInputsCurrent (std::span<const SDdcInput> Inputs, std::vector<SBuildFileStamp>* OutStamps)
	{
		for (const SDdcInput& input : Inputs)
		{
			if (!IsInputCurrentOnWorker(Plan, Step, *Meta, input, OutStamps))
			{
				return false;
			}
		}
		return true;
	}

	// Where Record's values lie, in its order; OutNames their names for a Translate step (SBuildStateEntry::ValueNames: a
	// builder's first value is always Header), else none.
	bool Locate (
		const SDdcRecord& Record,
		const hash::SContentHash& Key,
		std::vector<SDdcValueLocation>& OutLocations,
		std::vector<FString>& OutNames) const
	{
		const SDdcRecordView view { Plan.Bucket, Key, &Record };
		for (const SDdcValue& value : Record.Values)
		{
			std::optional<SDdcValueLocation> location = Plan.Ddc->LocateValue(view, value.Name);
			if (!location)
			{
				return false;
			}
			OutLocations.push_back(std::move(*location));
			if (Plan.Translator != nullptr)
			{
				OutNames.push_back(value.Name);
			}
		}
		return !OutLocations.empty();
	}

	/**
	 * One builder run. Every run is journaled (decision 54: B before, E after, owner only) - a stored build, an in-memory
	 * one (VCS001, a Transient builder, a rebuild whose record stayed), a -Ddc:Verify rebuild and both builds of a
	 * determinism check - so a builder that takes the process down is refused at the next start instead of crashing it
	 * again. Only an unsaved document's build is not: its key is the edit's, which no later start builds again.
	 */
	EBuildResult Build (
		std::span<const uint8> Source,
		const SResolvedSettings& Settings,
		SBuildOutputs& Outputs,
		std::vector<SDdcInput>& OutInputs,
		std::vector<FString>& OutNeeded,
		std::vector<SDiagnostic>& OutDiagnostics,
		SToolRunOptions ToolOptions = {})
	{
		CBuildContext context(Plan, Step, *Meta, Source);
		// What RunTool needs of the run (M9c decision 22), and afterwards what it did (LastTool).
		context.KeyedTool = Out.KeyedTool ? &*Out.KeyedTool : nullptr;
		context.SourceStat = SourceStat;
		context.ToolOptions = ToolOptions;
		LastTool = SToolRun {};
		if (CBuildStepContext::IsCancelled())
		{
			return EBuildResult::Cancelled;   // no B line for a build that never starts
		}
		const bool bJournal = Plan.Journal != nullptr && !Plan.TransientDocument;
		if (bJournal)
		{
			FString error;
			if (Plan.Journal->BeginStep(Plan.Step, &error, &Out.Entry.StaticKey))
			{
				++Out.JournalLines;
			}
		}
		++Out.BuildCount;
		Out.bBuilt = true;
		// A Translate step runs its importer's Translate through the same context (M9a decision 12).
		const uint64 start = platform::ReadTimestamp();
		EBuildResult result = Plan.Translator != nullptr
			? Plan.Translator->Translate(context, Settings, Outputs)
			: Plan.Builder->Build(context, Settings, Outputs);
		Out.BuildMilliseconds += platform::TimestampToMilliseconds(platform::ReadTimestamp() - start);
		if (Plan.Translator != nullptr && result == EBuildResult::NeedInputs)
		{
			// A Translate step needs no input (GetUpstream and GetIntermediate refuse it): one that asks for a restart anyway
			// fails here, with BUILD001, instead of naming no input to the scheduler - so its run ends in a commit like every
			// other Translate run that is not cancelled (ETranslateRetry).
			SDiagnostic diagnostic;
			diagnostic.Code = Build001;
			diagnostic.Severity = ESeverity::Error;
			diagnostic.Message =
				FString::Format("the {} step returned NeedInputs: a Translate step needs no input", Plan.BuilderName);
			context.Report(diagnostic);
			result = EBuildResult::Failed;
		}
		if (bJournal)
		{
			const EBuildStatus status = result == EBuildResult::Ok || result == EBuildResult::NeedInputs
				? EBuildStatus::Ok
				: EBuildStatus::Failed;
			FString error;
			if (Plan.Journal->EndStep(Plan.Step, status, &error))
			{
				++Out.JournalLines;
			}
		}
		if (context.bUnreliable)
		{
			Out.bRecordFailure = false;
		}
		Out.DamagedUpstreams.insert(
			Out.DamagedUpstreams.end(), std::make_move_iterator(context.Damaged.begin()),
			std::make_move_iterator(context.Damaged.end()));
		OutInputs = std::move(context.Inputs);
		OutNeeded = std::move(context.Needed);
		OutDiagnostics = std::move(context.Diagnostics);
		BuildFileStamps = std::move(context.FileStamps);
		LastTool = std::move(context.Tool);
		return result;
	}

	// Whether Outputs are Stored's values, byte for byte.
	static bool AreSameValues (const SBuildOutputs& Outputs, const SDdcRecord& Stored)
	{
		return std::equal(
			Outputs.Values.begin(), Outputs.Values.end(), Stored.Values.begin(), Stored.Values.end(),
			[] (const SBuildOutputValue& Fresh, const SDdcValue& Value)
		{
			return Fresh.Name == Value.Name && Fresh.Bytes == Value.Bytes;
		});
	}

	// Two builds of one key gave other values: BUILD002, as a line of Out.Mismatch; Where says which two.
	void NoteMismatch (const hash::SContentHash& Key, FStringView Where)
	{
		Out.bVerifyMismatch = true;
		Out.Mismatch = FString::Format(
			"BUILD002 error: build step {}: the DDC's values (key {}) differ from a fresh build "
			"({}): the {} builder is not deterministic",
			Plan.StepText, Key.ToString(), Where, Plan.BuilderName);
		// A tool step's (M9c decision 24): the rebuild's tool answered with the identity the key holds (RunTool discards any
		// other) for the inputs the stored record was matched with, at the stamps they were judged with (the callers), so the
		// difference is the tool's: its verdict.
		if (IsToolStep() && LastTool.Identity && Out.KeyedTool
			&& IsSameToolIdentity(*LastTool.Identity, *Out.KeyedTool))
		{
			AppendToolVerdict(*LastTool.Identity);
		}
	}

	/**
	 * What a Rebuild made over a current entry, Hit, against what is stored of it. Other values are BUILD002 when the build
	 * read what the stored one had read: over another input, saved while it ran, they are the output's next version. Nothing
	 * is said when the stored values cannot be read, and the new ones then take their place.
	 */
	void CompareRebuild (
		const SBuildStateEntry& Hit,
		const SBuildOutputs& Outputs,
		const std::vector<SDdcInput>& Inputs)
	{
		const std::optional<SDdcRecord> stored = Plan.Ddc->GetRecord(Plan.Bucket, Hit.Key, EDdcRead::Values);
		if (!stored)
		{
			return;
		}
		Out.bIdentical = AreSameValues(Outputs, *stored);
		Out.bVerified = CDerivedDataCache::NormalizeInputs(Inputs) == Hit.Inputs
			&& (!IsToolStep() || BuildFileStamps == Hit.FileStamps);
		if (Out.bVerified && !Out.bIdentical)
		{
			NoteMismatch(Hit.Key, "a rebuild, whose values are stored now");
		}
	}

	// -Ddc:Verify: builds a selected hit again and compares its values with the stored ones (BUILD002 on a difference).
	void Verify (const hash::SContentHash& Key, std::span<const uint8> Source, const SResolvedSettings& Settings)
	{
		const std::optional<SDdcRecord> stored = Plan.Ddc->GetRecord(Plan.Bucket, Key, EDdcRead::Values);
		if (!stored)
		{
			return;
		}
		SBuildOutputs outputs;
		std::vector<SDdcInput> inputs;
		std::vector<FString> needed;
		std::vector<SDiagnostic> diagnostics;
		if (Build(Source, Settings, outputs, inputs, needed, diagnostics) != EBuildResult::Ok)
		{
			return;   // NeedInputs or a failure: nothing to compare (verification judges determinism, not availability)
		}
		// A tool step's rebuild follows the determinism check's rules (M9c decision 24): its source and the identity that
		// answered are the key's (RunTool's re-check), and its inputs' stamps must be the ones the hit was judged with - a file
		// saved since (between the judgement and the tool's stat of it) makes the comparison "changed while verified": nothing
		// is compared, so no BUILD002 and no verdict.
		if (IsToolStep() && BuildFileStamps != Out.Entry.FileStamps)
		{
			log::Info(
				log::Assets, "build step {}: an input changed while -Ddc:Verify rebuilt it: not compared",
				Plan.StepText);
			return;
		}
		Out.bVerified = true;
		if (!AreSameValues(outputs, *stored))
		{
			NoteMismatch(Key, "-Ddc:Verify");
			Out.Entry.Diagnostics.push_back(Out.Mismatch);
		}
	}

	/**
	 * A determinism check (decision 48): two builds with the DDC bypassed, compared. A tool step's (M9c decision 24) checks
	 * across processes: its first build follows an export in the process it runs in (one of another step, or, on a process
	 * that has served nothing, the tool's warm-up export of the same source: SToolRequest::bWarmUpIfFresh), its second runs
	 * in a fresh process, both carry RunTool's re-check, and the two builds' input stamps and identities must
	 * be equal - a change is "changed while checked" and an identity change voids the check (each checked again once, then
	 * failed without BUILD002 and without a verdict: Execute). Only a difference with equal stamps and identities is BUILD002,
	 * and for a tool step its verdict line (ToolVerdicts.txt).
	 */
	SBuildStepResult RunCheck (std::span<const uint8> Source, const SResolvedSettings& Settings)
	{
		const bool bTool = IsToolStep();
		SBuildOutputs first;
		SBuildOutputs second;
		std::vector<SDdcInput> inputs;
		std::vector<FString> needed;
		std::vector<SDiagnostic> diagnostics;
		const EBuildResult a =
			Build(Source, Settings, first, inputs, needed, diagnostics, SToolRunOptions { bTool, false });
		const SToolRun firstTool = LastTool;
		const std::vector<SBuildFileStamp> firstStamps = BuildFileStamps;
		if (std::optional<SBuildStepResult> stopped = StopToolCheck(firstTool))
		{
			return std::move(*stopped);
		}
		if (a == EBuildResult::NeedInputs)
		{
			Out.bRestarted = true;
			return SBuildStepResult::Need(std::move(needed));
		}
		if (a != EBuildResult::Ok)
		{
			for (const SDiagnostic& diagnostic : diagnostics)
			{
				Out.Entry.Diagnostics.push_back(DescribeDiagnostic(diagnostic));
			}
			return Fail(FString::Format("the {} builder failed", Plan.BuilderName));
		}
		const EBuildResult b =
			Build(Source, Settings, second, inputs, needed, diagnostics, SToolRunOptions { false, bTool });
		const SToolRun secondTool = LastTool;
		if (std::optional<SBuildStepResult> stopped = StopToolCheck(secondTool))
		{
			return std::move(*stopped);
		}
		if (b != EBuildResult::Ok)
		{
			// Why, as the first build's failure says it: a tool step's second build runs in a fresh process (decision 24), whose
			// timeout, crash or start failure is RunTool's diagnostic.
			for (const SDiagnostic& diagnostic : diagnostics)
			{
				Out.Entry.Diagnostics.push_back(DescribeDiagnostic(diagnostic));
			}
			return Fail(FString::Format("the {} builder failed its second build", Plan.BuilderName));
		}
		if (bTool)
		{
			if (firstStamps != BuildFileStamps)
			{
				Discarded = EToolDiscard::Changed;
				return SBuildStepResult::Failure("changed while checked: an input changed between the two builds");
			}
			if (!firstTool.Identity || !secondTool.Identity
				|| !IsSameToolIdentity(*firstTool.Identity, *secondTool.Identity))
			{
				Discarded = EToolDiscard::Identity;
				return SBuildStepResult::Failure(
					"the check is void: the tool's identity changed between the two builds");
			}
		}
		bool bSame = first.Values.size() == second.Values.size();
		FString differing;
		for (size_t i = 0u; bSame && i < first.Values.size(); ++i)
		{
			bSame = first.Values[i].Name == second.Values[i].Name && first.Values[i].Bytes == second.Values[i].Bytes;
			if (!bSame)
			{
				differing = first.Values[i].Name;
			}
		}
		if (!bSame)
		{
			Out.bDeterminismMismatch = true;
			if (bTool)
			{
				AppendToolVerdict(*firstTool.Identity);   // equal stamps, equal identities: the tool's verdict (decision 24)
				return Fail(FString::Format(
					"BUILD002: two builds differ (value '{}'): {} {} is not deterministic for it (in two processes, the "
					"first after another export); its outputs stay in the local store from now on",
					differing, Plan.ToolName, firstTool.Identity->Version));
			}
			return Fail(FString::Format(
				"BUILD002: two builds differ (value '{}'): the {} builder is not deterministic", differing,
				Plan.BuilderName));
		}
		Out.Entry.Status = EBuildStatus::Ok;
		Out.bSucceeded = true;
		return SBuildStepResult::Success();
	}

	// A tool check's build that a hard cancel ended (nothing more is built) or whose result RunTool discarded (checked again:
	// Execute); nullopt otherwise.
	std::optional<SBuildStepResult> StopToolCheck (const SToolRun& Tool)
	{
		if (Tool.bAborted)
		{
			Out.bToolAborted = true;
			return SBuildStepResult::Failure("cancelled: a hard cancel ended the external tool's request");
		}
		if (Tool.Discard != EToolDiscard::None)
		{
			Discarded = Tool.Discard;
			return SBuildStepResult::Failure(
				Tool.Discard == EToolDiscard::Identity
					? FString("the check is void: the tool's identity changed")
					: FString("changed while checked"));
		}
		return std::nullopt;
	}

	// An in-memory build (decisions 25, 46). InMemory says why, for a step that needs this one as its upstream. bHandOn (a
	// Translate step of a CRLF source): its values go into the summary (SUpstreamSummary::Values) for the steps it feeds, and
	// into no heap block, since nothing publishes them.
	SBuildStepResult RunTransient (
		std::span<const uint8> Source,
		const SResolvedSettings& Settings,
		FStringView InMemory,
		bool bHandOn = false)
	{
		if (Plan.bRebuild)
		{
			Out.bRecordFailure = false;
			return Fail(FString::Format("nothing of it is stored to compare a rebuild with: {}", InMemory));
		}
		Out.bTransient = true;
		SBuildOutputs outputs;
		std::vector<SDdcInput> inputs;
		std::vector<FString> needed;
		std::vector<SDiagnostic> diagnostics;
		const EBuildResult result = Build(Source, Settings, outputs, inputs, needed, diagnostics);
		for (const SDiagnostic& diagnostic : diagnostics)
		{
			Out.Entry.Diagnostics.push_back(DescribeDiagnostic(diagnostic));
		}
		if (result == EBuildResult::NeedInputs)
		{
			Out.bRestarted = true;
			return SBuildStepResult::Need(std::move(needed));
		}
		if (result == EBuildResult::Cancelled)
		{
			return SBuildStepResult::Failure("cancelled");
		}
		if (result != EBuildResult::Ok)
		{
			return Fail(FString::Format("the {} builder failed", Plan.BuilderName));
		}
		if (const FString why = CheckOutputs(outputs, Plan.Translator == nullptr); !why.IsEmpty())
		{
			return Fail(FString::Format("the {} builder's outputs cannot be published: {}", Plan.BuilderName, why));
		}
		if (bHandOn)
		{
			Out.Entry.Status = EBuildStatus::Ok;
			Out.bSucceeded = true;
			return SBuildStepResult::Success(
				EncodeUpstreamSummary(FStringView(), hash::SContentHash {}, InMemory, outputs.Values));
		}
		CAssetHeap& heap = Plan.Heap != nullptr ? *Plan.Heap : CAssetHeap::Get();
		for (const SBuildOutputValue& value : outputs.Values)
		{
			if (value.Bytes.empty())
			{
				return Fail(
					FString::Format("its value '{}' is empty, which an in-memory build cannot publish", value.Name));
			}
			SAssetHeapBlock block = heap.Allocate(
				value.Bytes.size(), 16u,
				SAssetHeapTag { EAssetHeapClass::Payload, static_cast<uint16>(Plan.Asset.AssetType) });
			if (!block)
			{
				return Fail(
					FString::Format("{} bytes for its value '{}' cannot be had", value.Bytes.size(), value.Name));
			}
			std::memcpy(block.GetData(), value.Bytes.data(), value.Bytes.size());
			Out.Blocks.push_back(std::move(block));
		}
		Out.Entry.Status = EBuildStatus::Ok;
		Out.bSucceeded = true;
		return SBuildStepResult::Success(EncodeUpstreamSummary(FStringView(), hash::SContentHash {}, InMemory));
	}

	SBuildStepResult Succeed ()
	{
		Out.bSucceeded = true;
		NoteLabels();
		return SBuildStepResult::Success(EncodeUpstreamSummary(Plan.Bucket, Out.Entry.Key));
	}

	SBuildStepResult Fail (FString Message)
	{
		Out.Entry.Status = EBuildStatus::Failed;
		Out.Entry.Diagnostics.push_back(FString::Format("error: build step {}: {}", Plan.StepText, Message));
		return SBuildStepResult::Failure(std::move(Message));
	}

	const SStepPlan& Plan;
	SStepOutcome& Out;
	CBuildStepContext& Step;
	std::vector<SBuildFileStamp> BuildFileStamps;   // the last Build's File inputs' stamps (CBuildContext::FileStamps)
	std::optional<CRecordMeta> Meta;                // the file's meta, read at most once per plan of the step (RunKeyed)
	bool bFedFromMemory = false;                    // its Translate step was built in memory and handed its values on (ReadDeclared)
	// M9c (decisions 22-24, 29): what the last Build's RunTool did; the re-check's discard that plans the step again
	// (Execute); the source's stat when this plan's run read it; the AnalyzeHash its record's Analyze sees; and the Labels
	// value of this run's build, for the label index.
	SToolRun LastTool;
	EToolDiscard Discarded = EToolDiscard::None;
	std::optional<platform::SFileStat> SourceStat;
	std::optional<uint64> LabelAnalyzeHash;
	std::optional<std::vector<uint8>> FreshLabels;
};


// One live step callable in the service's count (SImpl::LiveSteps): counted when made, uncounted when destroyed. Move-only,
// as the scheduler's step callables are.
class CStepToken
{
public:
	explicit CStepToken (std::shared_ptr<std::atomic<uint32>> InLive) noexcept
		: Live(std::move(InLive))
	{
		Live->fetch_add(1u, std::memory_order_acq_rel);
	}

	CStepToken (CStepToken&& Other) noexcept
		: Live(std::move(Other.Live))
	{}

	CStepToken (const CStepToken&) = delete;
	CStepToken& operator= (const CStepToken&) = delete;
	CStepToken& operator= (CStepToken&&) = delete;

	~CStepToken ()
	{
		if (Live)
		{
			Live->fetch_sub(1u, std::memory_order_acq_rel);
		}
	}

private:
	std::shared_ptr<std::atomic<uint32>> Live;
};
}


// ---------------- The service ----------------

void CBuildService::SImpl::OnModuleBarrier (platform::EModuleReleasePhase Phase)
{
	if (Phase == platform::EModuleReleasePhase::AfterUnload)
	{
		bToolsHeld.store(false, std::memory_order_seq_cst);
		return;
	}
	bToolsHeld.store(true, std::memory_order_seq_cst);
	AbortToolRequests("the module barrier's abort", [] { std::this_thread::sleep_for(std::chrono::milliseconds(5)); });
}

void CBuildService::SImpl::WaitForLiveSteps ()
{
	auto nextWarning = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (LiveSteps->load(std::memory_order_acquire) != 0u)
	{
		Desc.Pool->PumpCompletions();
		if (Scheduler)
		{
			Scheduler->CancelAll();
			Scheduler->Tick();
		}
		(void)Desc.Pool->WaitForCompletions(0.05);
		if (std::chrono::steady_clock::now() >= nextWarning)
		{
			log::Warning(
				log::Assets,
				"build service: still waiting for {} cancelled build step(s) to return from their builders",
				LiveSteps->load(std::memory_order_acquire));
			nextWarning += std::chrono::seconds(10);
		}
	}
}

bool CBuildService::SImpl::IsLabelExportOfFile (
	const CRegistryView& View,
	SRecordId Owner,
	const SAssetData& OwnerData,
	const SLabelExport& Export)
{
	const std::optional<uint32> fileRow = View.FindFileExact(OwnerData.MountPath.View());
	SFileData file;
	return fileRow && View.GetFile(*fileRow, file) && file.Size == Export.Size && file.MTime == Export.LastWriteTime
		&& HasAllIdentity(file.Identity, Export.Identity)
		&& GetTables(View).Assets.AnalyzeStamp[Owner.Value] == Export.AnalyzeStamp
		&& OwnerData.MountPath.Equals<ESearchCase::IgnoreCase>(Export.FileMountPath);
}

bool CBuildService::SImpl::IsLabelExportCurrent (
	const CRegistryView& View,
	SRecordId Owner,
	const SAssetData& OwnerData,
	const SLabelExport& Export) const
{
	if (!IsLabelExportOfFile(View, Owner, OwnerData, Export))
	{
		return false;
	}
	const CMountTable& mounts = Desc.Registry->GetMounts();
	for (const SBuildFileStamp& stamp : Export.Inputs)
	{
		const std::optional<std::filesystem::path> path = mounts.FromMountPath(stamp.Name);
		const std::optional<platform::SFileStat> now = path ? platform::Stat(*path) : std::nullopt;
		if (!now || now->bDirectory || now->Size != stamp.Size || now->LastWriteTime != stamp.LastWriteTime
			|| !HasAllIdentity(now->Identity, stamp.Identity))
		{
			return false;
		}
	}
	for (const FString& missing : Export.Missing)
	{
		const std::optional<std::filesystem::path> path = mounts.FromMountPath(missing);
		const std::optional<platform::SFileStat> now = path ? platform::Stat(*path) : std::nullopt;
		if (!path || (now && !now->bDirectory))
		{
			return false;
		}
	}
	return true;
}

bool CBuildService::SImpl::AreLabelsNotFound (
	const CRegistryView& View,
	SRecordId Owner,
	const SAssetData& OwnerData) const
{
	const auto exported = LabelExports.find(OwnerData.Id64);
	if (exported == LabelExports.end() || !exported->second.bTold || !Desc.Registry->IsIdle()
		|| (OwnerData.Revision <= exported->second.Revision && TranslateReadyHook))
	{
		return false;
	}
	return IsLabelExportCurrent(View, Owner, OwnerData, exported->second);
}

std::optional<hash::SContentHash> CBuildService::SImpl::FindSourceHash (const SStepPlan& Plan) const
{
	const CRegistryView& view = Desc.Registry->Live();
	if (const std::optional<uint32> fileRow = view.FindFileExact(Plan.FileMountPath))
	{
		SFileData file;
		if (view.GetFile(*fileRow, file) && file.ContentHash.IsValid())
		{
			return file.ContentHash;
		}
	}
	if (Plan.Previous)
	{
		const SBuildSourceStamp& stamp = Plan.Previous->Source;
		if (stamp.Hash.IsValid() && stamp.Size == Plan.FileSize && stamp.LastWriteTime == Plan.FileTime
			&& Plan.FileIdentity.IsValid() && HasAllIdentity(stamp.Identity, Plan.FileIdentity))
		{
			return stamp.Hash;
		}
	}
	return std::nullopt;
}

std::optional<std::span<const uint8>> CBuildService::SImpl::FindRecordedSettings (SStepPlan& Plan)
{
	if (!Plan.bAllAnalyzeRelevant || !Plan.Previous || Plan.Previous->AnalyzeStamp == 0u
		|| Plan.Previous->AnalyzeStamp != Plan.AnalyzeStamp)
	{
		return std::nullopt;
	}
	const std::optional<std::span<const uint8>> settings = FindKeyBlobRecord(Plan.Previous->KeyBlob, "Settings");
	Plan.bRecordKeyBlob = !settings.has_value();
	return settings;
}

bool CBuildService::SImpl::FindRecordedNonce (SStepPlan& Plan, std::optional<SGuid>& OutNonce) const
{
	OutNonce.reset();
	if (Plan.Previous && Plan.Previous->AnalyzeStamp != 0u && Plan.Previous->AnalyzeStamp == Plan.AnalyzeStamp)
	{
		if (!Plan.Previous->KeyBlob.empty())
		{
			OutNonce = FindKeyBlobNonce(Plan.Previous->KeyBlob);
			return true;
		}
		Plan.bRecordKeyBlob = true;
	}
	return !HasMeta(Desc.Registry->Live(), Plan.RecordId, Plan.FileMountPath.View());
}

void CBuildService::SImpl::NoteLostKeyBlob (SStepPlan& Plan) const
{
	std::optional<SGuid> nonce;
	(void)FindRecordedNonce(Plan, nonce);
	if (!Plan.bRecordKeyBlob)
	{
		(void)FindRecordedSettings(Plan);
	}
}

bool CBuildService::SImpl::IsResolutionCurrentOnMainThread (const SStepPlan& Plan, const SDdcInput& Input) const
{
	const CRegistryView& view = Desc.Registry->Live();
	if (Input.Kind == "Schema")
	{
		return HashSchemaInput(Input.Name) == Input.Hash;
	}
	if (Input.Kind == "Path")
	{
		return CBuildContext::HashPathResolution(ResolvePathText(view, Input.Name.View())) == Input.Hash;
	}
	if (Input.Kind == RemapInputKind)
	{
		return HashRemapResolution(FindRemapTarget(view, Plan.RecordId, Input.Name.View())) == Input.Hash;
	}
	if (Input.Kind == MetaSectionInputKind)
	{
		if (Plan.bImporterHasSettings)
		{
			return Plan.Previous && Plan.Previous->AnalyzeStamp != 0u
				&& Plan.Previous->AnalyzeStamp == Plan.AnalyzeStamp;
		}
		return !view.FindMetaOfSource(Plan.FileMountPath) && Input.Hash == HashSubAssetRenames({});
	}
	if (Input.Kind == kSubAssetInputKind)
	{
		return HashSubAssetId(FindSubAssetId(view, Plan.RecordId, Input.Name.View())) == Input.Hash;
	}
	if (Input.Kind == AbsentAssetInputKind)
	{
		// It appeared (or the scan cannot tell yet), or another asset answers to it now: not current.
		return IsAbsentAssetCurrent(view, Desc.Registry->IsInitialScanComplete(), Input);
	}
	return false;
}

bool CBuildService::SImpl::AreInputsCurrentOnMainThread (
	const SStepPlan& Plan,
	const SBuildStateEntry& Entry,
	uint32 Depth,
	std::vector<FString>& OutUpstreams)
{
	const CRegistryView& view = Desc.Registry->Live();
	for (const SDdcInput& input : Entry.Inputs)
	{
		if (input.Kind == "Schema" || input.Kind == "Path" || input.Kind == RemapInputKind
			|| input.Kind == MetaSectionInputKind || input.Kind == kSubAssetInputKind
			|| input.Kind == AbsentAssetInputKind)
		{
			if (!IsResolutionCurrentOnMainThread(Plan, input))
			{
				return false;
			}
		}
		else if (input.Kind == "File")
		{
			const std::optional<uint32> fileRow = view.FindFileExact(input.Name);
			SFileData file;
			if (!fileRow || !view.GetFile(*fileRow, file) || !input.Hash.IsValid() || file.Size != input.Size)
			{
				return false;
			}
			if (file.ContentHash.IsValid())
			{
				if (file.ContentHash != input.Hash)
				{
					return false;
				}
			}
			else
			{
				const auto stamp = std::find_if(
					Entry.FileStamps.begin(), Entry.FileStamps.end(),
					[&input] (const SBuildFileStamp& Stamp) { return Stamp.Name == input.Name; });
				if (stamp == Entry.FileStamps.end() || stamp->Size != input.Size || stamp->LastWriteTime != file.MTime
					|| !file.Identity.IsValid() || !HasAllIdentity(stamp->Identity, file.Identity))
				{
					return false;
				}
			}
		}
		else if (input.Kind == "Upstream")
		{
			if (!input.Hash.IsValid())
			{
				return false;   // the upstream had no such value: the build asks again
			}
			const std::optional<SUpstreamInputName> name = ParseUpstreamInputName(input.Name);
			const SBuildStateEntry* const upstream = name ? JudgeUpstream(*name, Depth + 1u) : nullptr;
			const std::optional<size_t> index =
				upstream != nullptr ? FindValueIndex(*upstream, name->Value, !name->bTranslate) : std::nullopt;
			if (!index || upstream->Locations[*index].RawHash != input.Hash
				|| upstream->Locations[*index].RawSize != input.Size)
			{
				return false;
			}
			OutUpstreams.push_back(name->GetSchedulerKey());
		}
		else
		{
			return false;
		}
	}
	return true;
}

std::optional<size_t> CBuildService::SImpl::FindValueIndex (
	const SBuildStateEntry& Entry,
	FStringView Value,
	bool bBuilderStep)
{
	if (!Entry.ValueNames.empty())
	{
		if (Entry.ValueNames.size() != Entry.Locations.size())
		{
			return std::nullopt;
		}
		for (size_t i = 0u; i < Entry.ValueNames.size(); ++i)
		{
			if (Entry.ValueNames[i] == Value)
			{
				return i;
			}
		}
		return std::nullopt;
	}
	if (bBuilderStep && Value == "Header" && !Entry.Locations.empty())
	{
		return 0u;
	}
	return std::nullopt;
}

bool CBuildService::SImpl::DeclaredFromEntry (
	const SBuildStateEntry& Entry,
	FStringView StepLabel,
	std::vector<SDeclaredValue>& Out)
{
	if (Entry.ValueNames.empty() || Entry.ValueNames.size() != Entry.Locations.size())
	{
		return false;
	}
	for (size_t i = 0u; i < Entry.ValueNames.size(); ++i)
	{
		if (IsDeclaredValue(StepLabel, Entry.ValueNames[i].View()))
		{
			Out.push_back(
				SDeclaredValue { Entry.ValueNames[i], Entry.Locations[i].RawHash, Entry.Locations[i].RawSize });
		}
	}
	return true;
}

bool CBuildService::SImpl::HasVcs001 (FStringView FileMountPath) const
{
	bool bVcs001 = false;
	Desc.Registry->Live().ForEachDiagnosticAt(
		FileMountPath,
		[&bVcs001] (EProblemSource, const SDiagnostic& Diagnostic) { bVcs001 = bVcs001 || Diagnostic.Code == Vcs001; });
	return bVcs001;
}

bool CBuildService::SImpl::IsEntryCurrentOnMainThread (
	SStepPlan& Plan,
	uint32 Depth,
	std::vector<FString>& OutUpstreams)
{
	if (Plan.Kind != EStepKind::Store || Plan.bBypass || !Plan.Previous
		|| (Plan.Previous->Status == EBuildStatus::Ok && IsSelectedForVerify(Plan.Previous->Key, Plan.VerifyPercent)))
	{
		return false;
	}
	const std::optional<hash::SContentHash> key = FindKeyOnMainThread(Plan, Depth, OutUpstreams);
	return key && *key == Plan.Previous->StaticKey
		&& AreInputsCurrentOnMainThread(Plan, *Plan.Previous, Depth, OutUpstreams);
}

std::optional<hash::SContentHash> CBuildService::SImpl::FindKeyOnMainThread (
	SStepPlan& Plan,
	uint32 Depth,
	std::vector<FString>& OutUpstreams)
{
	std::optional<std::span<const uint8>> recordedSettings;
	if (Plan.bImporterHasSettings)
	{
		recordedSettings = FindRecordedSettings(Plan);
		if (!recordedSettings)
		{
			return std::nullopt;
		}
	}
	std::optional<SGuid> rebuildNonce;
	if (!FindRecordedNonce(Plan, rebuildNonce))
	{
		return std::nullopt;
	}
	std::optional<hash::SContentHash> sourceHash;
	if (Plan.bKeySource)
	{
		sourceHash = FindSourceHash(Plan);
		if (!sourceHash)
		{
			return std::nullopt;
		}
	}
	// A step fed by its record's Translate step keys that step's values, which its current entry records (the Upstream
	// rule judges it; not current: this step goes to a worker, which needs the Translate step first).
	std::vector<SDeclaredValue> declared;
	if (IsFedByTranslate(Plan))
	{
		const SBuildStateEntry* const translate =
			JudgeUpstream(SUpstreamInputName { Plan.RecordId, true, FStringView() }, Depth + 1u);
		if (translate == nullptr || !DeclaredFromEntry(*translate, Plan.KeyParts.Label.View(), declared))
		{
			return std::nullopt;
		}
		OutUpstreams.push_back(Plan.TranslateKey);
	}
	// A tool step's key holds its tool's identity (M9c decision 23): the one CExternalTools knows, never a start on the main
	// thread - with none known (a cold identity cache) the fast path declines, and the step's worker asks for it
	// (EnsureIdentity, decision 16).
	std::optional<SToolIdentity> toolIdentity;
	std::optional<SToolKey> toolKey;
	if (Plan.Translator != nullptr && !Plan.ToolName.IsEmpty())
	{
		toolIdentity = CExternalTools::Get().GetStatus(Plan.ToolName).Identity;
		if (!toolIdentity)
		{
			return std::nullopt;
		}
		toolKey = SToolKey { Plan.ToolName.View(), &*toolIdentity };
	}
	SBuilderKeyVersion version;
	const std::optional<std::vector<uint8>> keyBlob = MakeKeyBlob(
		Plan.KeyParts, Plan.Builder, SResolvedSettings {}, sourceHash ? &*sourceHash : nullptr, Plan.FileSize, version,
		nullptr, recordedSettings, declared, toolKey ? &*toolKey : nullptr, rebuildNonce);
	return keyBlob ? std::optional<hash::SContentHash>(MakeStaticKey(*keyBlob)) : std::nullopt;
}

void CBuildService::SImpl::CountStateHits (
	const FString& Key,
	const SBuildStateEntry* Entry,
	std::vector<FString> Upstreams)
{
	SJudgement& self = Judgements[Key];
	self.bInProgress = false;
	self.Entry = Entry;
	self.Upstreams = std::move(Upstreams);
	std::vector<FString> stack { Key };
	while (!stack.empty())
	{
		const FString key = std::move(stack.back());
		stack.pop_back();
		const auto judged = Judgements.find(key);
		if (judged == Judgements.end() || judged->second.Entry == nullptr || judged->second.bCounted)
		{
			continue;
		}
		judged->second.bCounted = true;
		++Counters.StateHits;
		stack.insert(stack.end(), judged->second.Upstreams.begin(), judged->second.Upstreams.end());
	}
}

void CBuildService::SImpl::PrepareJudgements ()
{
	const uint64 registryRevision = Desc.Registry->GetRevision();
	const uint64 builderRevision = CBuilderRegistry::Get().GetRevision();
	if (registryRevision != JudgedRegistryRevision || builderRevision != JudgedBuilderRevision)
	{
		InvalidateJudgements();
		JudgedRegistryRevision = registryRevision;
		JudgedBuilderRevision = builderRevision;
	}
}

const SBuildStateEntry* CBuildService::SImpl::JudgeUpstream (const SUpstreamInputName& Name, uint32 Depth)
{
	// Far deeper than any recorded chain (the scheduler refused cycles when the entries were built): a guard, not a rule.
	constexpr uint32 MaxJudgementDepth = 64u;
	if (Depth > MaxJudgementDepth)
	{
		return nullptr;
	}
	PrepareJudgements();   // the same revisions all the way down: a no-op below the first call
	const FString key = Name.GetSchedulerKey();
	if (const auto judged = Judgements.find(key); judged != Judgements.end())
	{
		// Judged this pump - here, or by Ensure's own fast path, which records a current Ok step - or being judged: a
		// recorded cycle, never current.
		return judged->second.bInProgress ? nullptr : judged->second.Entry;
	}
	Judgements[key].bInProgress = true;
	const SBuildStateEntry* current = nullptr;
	std::vector<FString> upstreams;
	SPlanResult plan = Name.bTranslate ? MakeTranslatePlan(Name.Id) : MakePlan(Name.Id, EStepKind::Store);
	if (plan.Run)
	{
		SStepPlan& p = plan.Run->Plan;
		if (!Name.bTranslate)
		{
			if (const auto state = Assets.find(Name.Id); state != Assets.end() && state->second.bBypass)
			{
				p.bBypass = true;   // its stored output is distrusted: a repair is armed (M8 decision 2)
			}
		}
		const bool bCrashed = p.bCrashed && p.Previous && (!p.CrashedKey || *p.CrashedKey == p.Previous->StaticKey);
		if (!bCrashed && !HasVcs001(p.FileMountPath) && IsEntryCurrentOnMainThread(p, Depth, upstreams)
			&& p.Previous->Status == EBuildStatus::Ok && !p.Previous->Locations.empty())
		{
			if (const auto entry = Entries.find(p.StepText); entry != Entries.end())
			{
				current = &entry->second;
			}
		}
	}
	SJudgement& judgement = Judgements[key];
	judgement.bInProgress = false;
	judgement.Entry = current;
	judgement.Upstreams = current != nullptr ? std::move(upstreams) : std::vector<FString> {};
	return current;
}

std::optional<SBuildStep> CBuildService::SImpl::Resolve (FStringView Key)
{
	// Inside the scheduler (its Request or HandleNeed): CommitUpstreamRuns tells the translate-ready hook nothing here, and
	// EnsureTranslate - MakePlan's escalation of a LabelsPending record (M9c decision 30) - calls nothing of the scheduler
	// (ResolveDepth); both act at the next commit point outside.
	const SResolveScope resolving(ResolveDepth);
	std::shared_ptr<SStepRun> run;
	if (const auto pending = Pending.find(FString(Key)); pending != Pending.end())
	{
		run = std::move(pending->second);
		Pending.erase(pending);
	}
	else if (const std::optional<SAssetId64> id = ParseStoreKey(Key); id && !bQuiesced)
	{
		// An upstream a running step needs: its Store step, planned now (never after Quiesce: no step starts then), from
		// the entry its last run recorded - a finished run of the key this need no longer takes (older than its plan, or
		// failed on what a repair brings back: the scheduler's Stamps and Repairs) may have its commit still queued, which
		// goes into Entries first.
		CommitUpstreamRuns();
		// A LabelsPending record's labels wait for its Translate step (decision 30): asked for at the priority of the step
		// that needs this one, and made at the next commit point outside the resolve (EnsureTranslate defers it).
		SPlanResult plan = MakePlan(*id, EStepKind::Store, Scheduler->GetResolvePriority());
		if (!plan.Run)
		{
			return std::nullopt;
		}
		if (const auto state = Assets.find(*id); state != Assets.end())
		{
			SStepPlan& p = plan.Run->Plan;
			// An armed Retry of the asset rides this run too, and stays armed: only the asset's own commit or fast path
			// answers it (CommitStore, Ensure). Else a run planned only for a step that needs the asset would find the
			// recorded failure the Retry asks to build again, and that step would settle on it.
			p.bRetry = state->second.bRetry;
			// An upstream whose stored output a step found unreadable is planned with its repair here (ApplyUpstreamRepairs),
			// as its own Ensure would: a step that only needs it is resolved without one. The repair stays armed until that
			// run has committed (CommitUpstreamRuns): one that fails on a damaged upstream of its own, or is cancelled, has
			// rebuilt nothing, and the asset's own request may be open on an earlier run of the repair that failed so.
			if (state->second.bBypass)
			{
				p.bBypass = true;
				p.bDeleteRecord = state->second.bDeleteRecord;
				p.DeleteBucket = state->second.DeleteBucket;
				p.DeleteKey = state->second.DeleteKey;
				p.Repair = state->second.Repair;
			}
		}
		run = std::move(plan.Run);
		run->Plan.bCommitAsUpstream = true;   // nothing requested it: its run commits its entry itself (M9a decision 12)
		NoteLostKeyBlob(run->Plan);
	}
	else if (const std::optional<SAssetId64> record = ParseTranslateKey(Key); record && !bQuiesced)
	{
		// A record's Translate step its steps need (GetIntermediate, M9a decision 12), planned now with what its state arms
		// (a repair, which its commit ends; a Retry, which it takes). Never requested: its run commits its entry itself - and
		// the commit of its last run may still be queued, which goes into Entries first, as for a Store step above.
		CommitUpstreamRuns();
		SPlanResult plan = MakeTranslatePlan(*record);
		if (!plan.Run)
		{
			return std::nullopt;
		}
		if (const auto state = Translates.find(*record); state != Translates.end() && plan.Run->Plan.bRetry)
		{
			state->second.Retry = ETranslateRetry::Running;   // taken: carried by every plan until a run commits (ETranslateRetry)
		}
		run = std::move(plan.Run);
		run->Plan.bCommitAsUpstream = true;
		NoteLostKeyBlob(run->Plan);
	}
	else if (const std::optional<SAssetId64> checked = ParseTranslateCheckKey(Key); checked && !bQuiesced)
	{
		// The determinism check of a record's Translate step, which the checks of its steps need: built twice and compared,
		// nothing stored (RunCheck), counted by its upstream commit. It takes nothing its state arms: a check reads no
		// BuildState or DDC entry that a repair or a Retry is about. Once per service (CheckedTranslates): a later need
		// gets the result it ended with, its failure's text kept for the checks that fail on it, and nothing is built.
		if (const auto before = CheckedTranslates.find(*checked); before != CheckedTranslates.end())
		{
			const auto failure = UpstreamFailures.find(FString(Key));
			FString why = failure != UpstreamFailures.end() ? failure->second : FString("its determinism check failed");
			SBuildStep step;
			step.Key = Key;
			step.Run = [bPassed = before->second,
				why = std::move(why)] (CBuildStepContext& /*Context*/) -> SBuildStepResult
			{
				return bPassed ? SBuildStepResult::Success() : SBuildStepResult::Failure(why);
			};
			step.Stamp = Desc.Registry->GetRevision();
			return step;
		}
		SPlanResult plan = MakeTranslatePlan(*checked);
		if (!plan.Run)
		{
			return std::nullopt;
		}
		run = std::move(plan.Run);
		SStepPlan& p = run->Plan;
		p.Kind = EStepKind::Check;
		p.bCrashed = false;
		p.bRetry = false;
		p.bBypass = false;
		p.bDeleteRecord = false;
		p.bCommitAsUpstream = true;
	}
	else
	{
		return std::nullopt;
	}
	run->Plan.SchedulerKey = Key;
	Runs[FString(Key)] = run;
	SBuildStep step;
	step.Key = Key;
	step.Stamp = run->Plan.Stamp;
	step.Admission = MakeAdmission(run->Plan);
	// Counted from here until the callable dies: a run the scheduler cancelled may still be on a worker (popped, not
	// started, or going on until it sees IsCancelled), and the service waits for every one before it goes (its plan
	// points at the service's journal and hook and the registry's rules). A step resolved only as an upstream hands each
	// run that ends - of one that needs inputs, which a Translate step's never does, only their keys - to UpstreamCommits from
	// its worker, before the scheduler hears of it: so its entry is committed before any step that needs it runs again or
	// fails on it.
	// A cancelled one is handed on too, marked, so that the Translate runs it made are counted (its result is not
	// committed).
	step.Run = [run, token = CStepToken(LiveSteps)] (CBuildStepContext& Context) -> SBuildStepResult
	{
		CStepRunner runner(*run, Context);
		SBuildStepResult result = runner.Execute();
		// A step that failed on a stored upstream output it could not read (reported to DamagedUpstreams, for the repair)
		// answers nobody who asks after that, and what fails because it did is told why: the scheduler's Repairs, which
		// CommitStore and EnsureCheck go by. Not a crash refusal, and not a check whose two builds differed (BUILD002).
		result.bRepairable = result.Status == EBuildStepStatus::Failed && !run->Outcome.DamagedUpstreams.empty()
			&& !run->Outcome.bCrashRefused && !run->Outcome.bDeterminismMismatch;
		const SStepPlan& plan = run->Plan;
		if (plan.bCommitAsUpstream && plan.UpstreamCommits != nullptr && result.Status == EBuildStepStatus::NeedInputs)
		{
			SUpstreamCommit waits;
			waits.Run = run;
			waits.Needed = result.NeededSteps;
			plan.UpstreamCommits->Add(std::move(waits));
		}
		else if (plan.bCommitAsUpstream && plan.UpstreamCommits != nullptr)
		{
			const SStepOutcome& out = run->Outcome;
			SUpstreamCommit commit;
			commit.Run = run;
			commit.Entry = out.Entry;
			commit.BuildCount = out.BuildCount;
			commit.JournalLines = out.JournalLines;
			commit.bSucceeded = out.bSucceeded && result.Status == EBuildStepStatus::Succeeded;
			commit.bStateHit = out.bStateHit;
			commit.bTransient = out.bTransient;
			commit.bRestarted = out.bRestarted;
			commit.bRecordFailure = out.bRecordFailure;
			commit.bCrashRefused = out.bCrashRefused;
			commit.bRepairable = result.bRepairable;
			commit.bVerified = out.bVerified;
			commit.bVerifyMismatch = out.bVerifyMismatch;
			commit.Mismatch = out.Mismatch;
			commit.bDeterminismMismatch = out.bDeterminismMismatch;
			commit.bCancelled = CBuildStepContext::IsCancelled();
			commit.Diagnostics = result.Diagnostics;
			commit.bToolCrashed = out.bToolCrashed;
			commit.ToolCrash = out.ToolCrash;
			commit.bToolAborted = out.bToolAborted;
			commit.Labels = out.Labels;
			commit.LabelSource = out.LabelSource;
			plan.UpstreamCommits->Add(std::move(commit));
		}
		return result;
	};
	return step;
}

void CBuildService::SImpl::CommitUpstreamRuns ()
{
	for (SUpstreamCommit& commit : UpstreamCommits.Take())
	{
		SStepRun& run = *commit.Run;
		const SStepPlan& plan = run.Plan;
		if (!commit.Needed.empty())
		{
			WaitingFor[plan.SchedulerKey] = std::move(commit.Needed);
			continue;
		}
		WaitingFor.erase(plan.SchedulerKey);
		const SBuildStateEntry* const previous = plan.Previous ? &*plan.Previous : nullptr;
		if (plan.Translator != nullptr)
		{
			Counters.Translated += commit.BuildCount;
		}
		// M9c decision 18. A hard cancel ended its tool's request: nothing is committed (the journal has its E line). A tool
		// step the scheduler cancelled while its request was in flight (a soft cancel: superseded, no longer needed) went
		// on to its end, and its success commits as any run's: its output is valid for its key, and killing the tool would
		// have cost a restart for nothing. Only a tool step's: any other cancelled run's result stays discarded, as before.
		const bool bToolStep = plan.Translator != nullptr && !plan.ToolName.IsEmpty() && plan.Kind == EStepKind::Store;
		if (commit.bToolAborted || (commit.bCancelled && !(bToolStep && commit.bSucceeded)))
		{
			continue;
		}
		Counters.JournalAppends += commit.JournalLines;
		Counters.VerifyChecks += commit.bVerified ? 1u : 0u;
		if (commit.bVerified && plan.Translator != nullptr)
		{
			VerifiedTranslates.insert(plan.RecordId);
		}
		if (plan.Kind == EStepKind::Check)
		{
			// A Translate step's determinism check ("D:I:"): counted as a requested check is (EnsureCheck), nothing recorded.
			// Its failure - BUILD002, or its builds' - is kept for the checks that needed it, which fail on it and say why.
			++Counters.DeterminismChecks;
			Counters.DeterminismMismatches += commit.bDeterminismMismatch ? 1u : 0u;
			CheckedTranslates[plan.RecordId] = commit.bSucceeded;
			if (commit.bSucceeded)
			{
				UpstreamFailures.erase(plan.SchedulerKey);
			}
			else
			{
				UpstreamFailures[plan.SchedulerKey] = JoinLines(commit.Entry.Diagnostics, commit.Diagnostics);
			}
			continue;
		}
		if (plan.bRebuild && !commit.bSucceeded)
		{
			continue;   // who asked for it is told why (CommitRebuildStep); what is stored, served and refused stays as it was
		}
		// The key the step answers for others: a Rebuild runs beside it, under one of its own.
		const FString key = !plan.bRebuild ? plan.SchedulerKey
			: plan.Translator != nullptr ? MakeTranslateKey(plan.RecordId)
			: MakeStoreKey(plan.Id);
		ForgetLooseFailure(key, commit.bSucceeded);
		// M9c decisions 29 and 30: the commit of a tool's Translate step is the translate-ready hook's (told below). A success
		// writes the label index's record first (decision 29; whoever asked for the step: a load, a build, a cook, the
		// resolver), so the re-analysis the hook asks for finds it; a state hit writes it again (self-healing after a GC).
		// A label index that cannot be written (a full disk, a held file) leaves the re-analysis nothing to find: the commit is
		// then the hook's Failed, and EnsureTranslate's (LabelIndexFailed), with why - so a load waiting for the labels fails
		// with the cause instead of waiting for good - and a Retry, or the next stat, asks again.
		FString labelFailure;
		if (plan.Translator != nullptr && RunsExternalTool(plan))
		{
			if (commit.bSucceeded && commit.Labels)
			{
				FString error;
				if (!WriteToolLabels(*Desc.Ddc, commit.Labels->first, commit.Labels->second, &error))
				{
					labelFailure =
						FString::Format("the label index of {} could not be written: {}", plan.FileMountPath, error);
					log::Warning(log::Assets, "build step {}: {}", plan.StepText, labelFailure);
				}
			}
			if (labelFailure.IsEmpty())
			{
				LabelIndexFailed.erase(plan.RecordId);
			}
			else
			{
				LabelIndexFailed.insert(plan.RecordId);
			}
			if (commit.bSucceeded && commit.Labels && commit.LabelSource && labelFailure.IsEmpty())
			{
				SLabelExport exported {
					commit.LabelSource->Size, commit.LabelSource->LastWriteTime, commit.LabelSource->Identity,
					commit.Entry.AnalyzeStamp, plan.FileMountPath, Desc.Registry->GetRevision(), false,
					commit.Labels->second.Inputs, {}
				};
				for (const SDdcInput& input : commit.Entry.Inputs)
				{
					if (input.Kind == "File" && !input.Hash.IsValid() && input.Size == 0u)
					{
						exported.Missing.push_back(input.Name);   // recorded missing (IsInputCurrentOnWorker's test)
					}
				}
				LabelExports[plan.RecordId] = std::move(exported);
			}
			else
			{
				LabelExports.erase(plan.RecordId);
			}
			TranslateReadyEvents.emplace_back(
				plan.RecordId,
				commit.bSucceeded && labelFailure.IsEmpty() ? EEnsureResult::Ready : EEnsureResult::Failed);
		}
		// Decision 18: a tool step whose request ended two processes is refused for the session, under its key, naming the
		// tool's last lines (its refusal says them again), until a Retry or a key change - the Crashed map's, which the
		// journal fills at start-up with the steps that crashed the process; this one's B line has its E, so the next start
		// tries once more.
		if (commit.bToolCrashed)
		{
			Crashed[plan.StepText] = commit.Entry.StaticKey.IsValid()
				? std::optional<hash::SContentHash>(commit.Entry.StaticKey)
				: std::nullopt;
			CrashedWhy[plan.StepText] = commit.ToolCrash;
			++FailuresRevision;
		}
		if (plan.Translator != nullptr && RunsExternalTool(plan))
		{
			Translates[plan.RecordId].bFailedBeforeSettings =
				!commit.bSucceeded && plan.ToolSettings != ToolSettingsGiven;
		}
		// A Translate run that committed since a plan took the record's Retry: how it ended is what a plan now would find
		// (ETranslateRetry).
		if (plan.Translator != nullptr)
		{
			if (const auto state = Translates.find(plan.RecordId);
				state != Translates.end()
				&& (state->second.Retry == ETranslateRetry::Running
					|| state->second.Retry == ETranslateRetry::Succeeded
					|| state->second.Retry == ETranslateRetry::Failed))
			{
				state->second.Retry = commit.bSucceeded ? ETranslateRetry::Succeeded : ETranslateRetry::Failed;
			}
		}
		if (commit.bVerifyMismatch)
		{
			++Counters.VerifyMismatches;
			log::Error(log::Assets, "{}", commit.Mismatch);
		}
		// The repair it was planned with ends as a requested step's does (EndRepair, CommitStore): it built, or failed for a
		// reason of its own. Not when it failed on a damaged upstream of its own - it built nothing, and the next plan still
		// rebuilds; one that a failed step failed hands no commit on - nor one armed since it was planned (a read of what it
		// handed on failed after all).
		if (plan.bBypass && !commit.bRepairable)
		{
			if (plan.Translator != nullptr)
			{
				if (const auto state = Translates.find(plan.RecordId);
					state != Translates.end() && state->second.Repair == plan.Repair)
				{
					EndRepair(state->second, run);
				}
			}
			else if (const auto state = Assets.find(plan.Id);
				state != Assets.end() && state->second.Repair == plan.Repair)
			{
				EndRepair(state->second, run);
			}
			InvalidateJudgements();   // no judgement of this pump distrusts its entry any more
		}
		if (commit.bCrashRefused)
		{
			++Counters.CrashedRefusals;   // a crashed Translate step refused (a tool's crash this session included), as CommitStore counts
		}
		if (commit.bTransient || commit.bCrashRefused)
		{
			// In memory only (never in BuildState, decision 46), or refused (the journal holds the crash).
			if (!commit.bSucceeded)
			{
				UpstreamFailures[key] = JoinLines(commit.Entry.Diagnostics, commit.Diagnostics);
				if (!commit.bCrashRefused)
				{
					NoteLooseFailure(plan, commit.Entry.Diagnostics);
				}
			}
			continue;
		}
		if (commit.bSucceeded)
		{
			if (labelFailure.IsEmpty())
			{
				UpstreamFailures.erase(key);
			}
			else
			{
				UpstreamFailures[key] = labelFailure;   // what a plan waiting for the labels fails with (MakePlan)
				NoteLooseFailure(plan, std::span<const FString>(&labelFailure, 1u));
			}
			if (!commit.bStateHit || previous == nullptr || !(commit.Entry.Source == previous->Source)
				|| commit.Entry.AnalyzeStamp != previous->AnalyzeStamp || plan.bRecordKeyBlob
				|| commit.Entry.FileStamps != previous->FileStamps)
			{
				AppendState(commit.Entry);
				run.bEntryCommitted = true;
			}
			if (commit.Entry.Status == EBuildStatus::Ok)
			{
				(void)ForgetCrash(plan.StepText);
			}
			continue;
		}
		UpstreamFailures[key] = JoinLines(commit.Entry.Diagnostics, commit.Diagnostics);
		// A builder's failure, recorded as CommitStore records one (decision 54): not a failure the scheduler gave it (its
		// input failed, a cycle), not a DDC write or read-back failure, not a recorded failure found still current.
		const bool bUnchangedRecord = commit.bStateHit && previous != nullptr && commit.Entry.Source == previous->Source
			&& commit.Entry.AnalyzeStamp == previous->AnalyzeStamp && !plan.bRecordKeyBlob
			&& commit.Entry.FileStamps == previous->FileStamps;
		if (commit.Entry.StaticKey.IsValid() && commit.bRecordFailure && !commit.bRestarted && !bUnchangedRecord)
		{
			SBuildStateEntry entry = commit.Entry;
			entry.Status = EBuildStatus::Failed;
			if (entry.Diagnostics.empty())
			{
				entry.Diagnostics = commit.Diagnostics;
			}
			// Beside the newest good output recorded for the step (FindLastGood), taken before this failure is.
			const SBuildStateEntry* const lastGood = FindLastGood(plan);
			entry.Key = lastGood != nullptr ? lastGood->Key : hash::SContentHash {};
			entry.Locations = lastGood != nullptr ? lastGood->Locations : std::vector<SDdcValueLocation> {};
			entry.ValueNames = lastGood != nullptr ? lastGood->ValueNames : std::vector<FString> {};
			AppendState(entry);
			run.bEntryCommitted = true;
		}
		else if (!bUnchangedRecord && !commit.bToolCrashed)
		{
			NoteLooseFailure(plan, commit.Entry.Diagnostics.empty() ? commit.Diagnostics : commit.Entry.Diagnostics);
		}
	}
	if (ResolveDepth == 0u)
	{
		TellTranslateReady();
		MakeDeferredTranslates();
	}
}

bool CBuildService::SImpl::RunsExternalTool (const SStepPlan& Plan)
{
	const SImporterDesc* const importer = FindImporter(Plan.ImporterName);
	return importer != nullptr && !GetExternalTool(*importer).IsEmpty();
}

SBuildAdmission CBuildService::SImpl::MakeAdmission (const SStepPlan& Plan)
{
	if (Plan.Translator != nullptr && !Plan.ToolName.IsEmpty())
	{
		return SBuildAdmission {
			MakeToolAdmissionClass(Plan.ToolName.View()),
			(std::max)(CExternalTools::Get().GetStatus(Plan.ToolName).ProcessLimit, 1u)
		};
	}
	if (Plan.Builder != nullptr && !Plan.BuilderInfo.bThreadSafe)
	{
		return SBuildAdmission { FString(SerialAdmissionClass), 1u };
	}
	return SBuildAdmission {};
}

void CBuildService::SImpl::TellTranslateReady ()
{
	while (!TranslateReadyEvents.empty())
	{
		const std::vector<std::pair<SAssetId64, EEnsureResult>> events = std::exchange(TranslateReadyEvents, {});
		for (const auto& [record, result] : events)
		{
			if (TranslateReadyHook)
			{
				TranslateReadyHook(record, result);
			}
			if (const auto exported = LabelExports.find(record);
				exported != LabelExports.end() && result == EEnsureResult::Ready)
			{
				exported->second.bTold = true;   // the re-analysis a resolver asks is queued now (AreLabelsNotFound)
			}
		}
	}
}

void CBuildService::SImpl::MakeDeferredTranslates ()
{
	while (!DeferredTranslates.empty())
	{
		const std::vector<std::pair<SAssetId64, EBuildPriority>> deferred = std::exchange(DeferredTranslates, {});
		for (const auto& [record, priority] : deferred)
		{
			(void)EnsureTranslate(record, priority);
		}
	}
}

EEnsureResult CBuildService::SImpl::EnsureTranslate (SAssetId64 Record, EBuildPriority Priority)
{
	frt_assert(Desc.Pool->IsOwnerThread());
	CommitUpstreamRuns();
	STranslateRequest& request = TranslateRequests[Record];
	const uint64 registryRevision = Desc.Registry->GetRevision();
	const uint64 builderRevision = CBuilderRegistry::Get().GetRevision();
	const bool bSettled = request.Request == 0u && request.bDecided && request.RegistryRevision == registryRevision
		&& request.BuilderRevision == builderRevision;
	if (ResolveDepth > 0u && !bSettled)
	{
		const auto deferred = std::find_if(
			DeferredTranslates.begin(), DeferredTranslates.end(),
			[Record] (const std::pair<SAssetId64, EBuildPriority>& Asked) { return Asked.first == Record; });
		if (deferred == DeferredTranslates.end())
		{
			DeferredTranslates.emplace_back(Record, Priority);
		}
		else if (Priority < deferred->second)
		{
			deferred->second = Priority;
		}
		return EEnsureResult::Building;
	}
	if (request.Request != 0u)
	{
		request.Priority = (std::min)(request.Priority, Priority);
		Scheduler->Escalate(request.Request, Priority);
		return EEnsureResult::Building;
	}
	if (bSettled)
	{
		return request.bFailed ? EEnsureResult::Failed : EEnsureResult::Ready;
	}
	const auto decide = [&request, registryRevision, builderRevision] (bool bFailed)
	{
		request.bDecided = true;
		request.bFailed = bFailed;
		request.RegistryRevision = registryRevision;
		request.BuilderRevision = builderRevision;
		return bFailed ? EEnsureResult::Failed : EEnsureResult::Ready;
	};
	request.bDecided = false;
	const SPlanResult plan = MakeTranslatePlan(Record);
	if (!plan.Run)
	{
		return plan.bNotYet ? EEnsureResult::Building : decide(true);
	}
	if (bQuiesced)
	{
		return decide(true);
	}
	const uint64 stamp = plan.Run->Plan.Stamp;
	request.Priority = Priority;
	request.Request = Scheduler->Request(
		MakeTranslateKey(Record).View(), Priority, [this, Record, stamp, builderRevision] (const SBuildOutcome& Outcome)
	{
		CommitUpstreamRuns();
		STranslateRequest& done = TranslateRequests[Record];
		done.Request = 0u;
		done.bDecided = Outcome.Outcome != EBuildOutcome::Cancelled;   // cancelled: asked again at the next call
		done.bFailed = Outcome.Outcome != EBuildOutcome::Succeeded || LabelIndexFailed.contains(Record);
		// Decided as of the oldest plan it rests on, as MarkCommitted decides a requested step: the request may have joined
		// a run planned at an older revision (a step's need started it before the source was saved), whose outcome's
		// stamp says so - then the next call plans again.
		done.RegistryRevision = OlderRevision(stamp, Outcome.Stamp);
		done.BuilderRevision = builderRevision;
		if (const auto state = Translates.find(Record);
			done.bFailed && state != Translates.end() && state->second.bFailedBeforeSettings)
		{
			done.bDecided = false;
			(void)Scheduler->DetachFinished(MakeTranslateKey(Record));
		}
		if (std::exchange(done.bAskAgain, false) && !done.bDecided)
		{
			(void)EnsureTranslate(Record, done.Priority);
		}
	}, stamp);
	return EEnsureResult::Building;
}

void CBuildService::SImpl::RetryTranslate (SAssetId64 RecordId, FStringView StepText)
{
	if (ForgetCrash(FString(StepText)) && bLogsOpen)
	{
		FString error;
		if (const std::optional<SBuildStepId> step = SBuildStepId::Parse(StepText);
			step && Journal.Retry(*step, &error))
		{
			++Counters.JournalAppends;
		}
	}
	Translates[RecordId].Retry = ETranslateRetry::Armed;   // whatever it was: a new Retry asks anew
	if (const auto ensured = TranslateRequests.find(RecordId); ensured != TranslateRequests.end())
	{
		ensured->second.bDecided = false;
	}
	// N1's judgement of the last export goes too (the XF3 review's label lens 1 and Codex 5): the next plan of the record
	// asks for its Translate step again instead of failing on what that export left, so a Retry exports it once more.
	LabelExports.erase(RecordId);
}

void CBuildService::SImpl::RetryLabelsPendingTranslate (SAssetId64 Id)
{
	const CRegistryView& view = Desc.Registry->Live();
	const std::optional<SRecordId> record = view.Find(Id);
	SAssetData data;
	if (!record || !view.GetRecord(*record, data) || data.Id.SubId != 0u
		|| !HasAnyFlags(data.Flags, ERecordFlags::LabelsPending))
	{
		return;
	}
	if (const SPlanResult plan = MakeTranslatePlan(Id); plan.Run)
	{
		RetryTranslate(Id, plan.Run->Plan.StepText.View());
		InvalidateJudgements();
	}
}

FString CBuildService::SImpl::JoinLines (std::span<const FString> First, std::span<const FString> Second)
{
	FString why;
	for (const std::span<const FString> lines : { First, Second })
	{
		for (const FString& line : lines)
		{
			if (!why.Contains(line))
			{
				why.AppendFormat("{}{}", why.IsEmpty() ? "" : "\n", line);
			}
		}
	}
	return why;
}

uint64 CBuildService::SImpl::RequestStep (
	const std::shared_ptr<SStepRun>& Run,
	EBuildPriority Priority,
	FBuildCompletion OnComplete,
	std::shared_ptr<SStepRun>* OutRun)
{
	const FString key = Run->Plan.SchedulerKey;
	Pending[key] = Run;
	const uint64 request = Scheduler->Request(key.View(), Priority, std::move(OnComplete), Run->Plan.Stamp);
	const bool bJoined = Pending.erase(key) > 0u;   // the resolver did not take the plan
	if (OutRun != nullptr)
	{
		const auto joined = bJoined ? Runs.find(key) : Runs.end();
		*OutRun = !bJoined ? Run : (joined != Runs.end() ? joined->second : nullptr);
	}
	return request;
}

SSourceFileStamp CBuildService::SImpl::ReadFileStamp (FStringView FileMountPath) const
{
	SSourceFileStamp stamp;
	const CRegistryView& view = Desc.Registry->Live();
	if (const std::optional<uint32> fileRow = view.FindFileExact(FileMountPath))
	{
		SFileData file;
		if (view.GetFile(*fileRow, file))
		{
			stamp.Size = file.Size;
			stamp.MTime = file.MTime;
			stamp.Identity = file.Identity;
		}
	}
	return stamp;
}

SSourceFileStamp CBuildService::SImpl::GetPlanStamp (const SStepPlan& Plan) noexcept
{
	return SSourceFileStamp { Plan.FileSize, Plan.FileTime, Plan.FileIdentity };
}

void CBuildService::SImpl::Publish (SAssetId64 Id, const std::vector<SDdcValueLocation>& Locations)
{
	auto published = Published.find(Id);
	const bool bReplacesUnsaved = Unsaved.contains(Id);
	if (!bReplacesUnsaved && published != Published.end() && published->second == Locations)
	{
		return;
	}
	if (Desc.ChunkSource != nullptr)
	{
		if (!Desc.ChunkSource->Publish(Id, Locations))
		{
			log::Error(log::Assets, "build: the chunk source refused the locations of asset {}", ToHex64(Id.Value));
			return;
		}
		++Counters.Publications;
	}
	if (bReplacesUnsaved)
	{
		Unsaved.erase(Id);
		Changed.insert(Id);   // the unsaved transient dropped for the stored output
	}
	Published[Id] = Locations;
}

void CBuildService::SImpl::AppendState (const SBuildStateEntry& Entry)
{
	InvalidateJudgements();   // they may point at the entry this replaces
	const FString stepText = Entry.Step.ToString();
	Entries[stepText] = Entry;
	++FailuresRevision;   // the failures of its readers are judged by it too
	if (Entry.Status == EBuildStatus::Failed)
	{
		FailedSteps.insert(stepText);
	}
	else
	{
		BuildsMended += FailedSteps.erase(stepText);
	}
	if (bLogsOpen)   // also while Quiesce lets the running steps finish: it closes the logs after them
	{
		FString error;
		if (StateLog.Append(Entry, &error))
		{
			++Counters.StateAppends;
		}
		else
		{
			log::Warning(
				log::Assets, "build step {}: BuildState.log refused its record: {}", Entry.Step.ToString(), error);
		}
	}
}

bool CBuildService::SImpl::ForgetCrash (const FString& StepText)
{
	CrashedWhy.erase(StepText);
	if (Crashed.erase(StepText) == 0u)
	{
		return false;
	}
	++FailuresRevision;
	return true;
}

void CBuildService::SImpl::NoteLooseFailure (const SStepPlan& Plan, std::span<const FString> Lines)
{
	const bool bTranslate = Plan.Translator != nullptr;
	const FString key = bTranslate ? MakeTranslateKey(Plan.RecordId) : MakeStoreKey(Plan.Id);
	NoteFailedInputs(Lines);
	if (!bTranslate && !Plan.TranslateKey.IsEmpty())
	{
		const FString translateFailed = DescribeFailedInput(Plan.TranslateKey);
		if (std::any_of(
			Lines.begin(), Lines.end(), [&] (const FString& Line) { return Line.Contains(translateFailed.View()); }))
		{
			ForgetLooseFailure(key, false);
			return;
		}
	}
	LooseFailure_D failure {
		Plan.StepText, std::vector<FString>(Lines.begin(), Lines.end()), GetPlanStamp(Plan),
		CBuilderRegistry::Get().GetRevision(), CExternalTools::Get().GetGeneration(), {}
	};
	failure.FileMountPath = Plan.FileMountPath;
	MovesCheckedRevision = 0u;   // the file may have moved while the step ran
	for (FString& input : FindStepKeys(JoinLines(Lines, {})))
	{
		if (input != key)
		{
			const uint64 revision = GetRecordRevision(input);
			failure.Inputs.emplace_back(std::move(input), revision);
		}
	}
	NoteIfMoved(key);
	LooseFailures[key] = std::move(failure);
	++FailuresRevision;
}

void CBuildService::SImpl::NoteIfMoved (const FString& Key)
{
	const auto it = LooseFailures.find(Key);
	if (it == LooseFailures.end() || it->second.FileMountPath.IsEmpty())
	{
		return;
	}
	const std::optional<SAssetId64> translated = ParseTranslateKey(Key);
	const std::optional<SAssetId64> id = translated ? translated : ParseStoreKey(Key);
	const CRegistryView& view = Desc.Registry->Live();
	const std::optional<SRecordId> record = id ? view.Find(*id) : std::nullopt;
	SAssetData owner;
	if (record && view.GetRecord(view.GetOwner(*record), owner) && owner.MountPath != it->second.FileMountPath)
	{
		it->second.FileMountPath = owner.MountPath;
		MovedFailures.insert(Key);
	}
}

void CBuildService::SImpl::PlanMovedFailuresAnew ()
{
	const uint64 revision = Desc.Registry->GetRevision();
	if (Desc.Registry->IsMovingAssets())
	{
		return;   // what it reads may not be at its new place yet; asked again at the scan's end
	}
	if (std::exchange(MovesCheckedRevision, revision) != revision)
	{
		for (const auto& [key, failure] : LooseFailures)
		{
			NoteIfMoved(key);
		}
	}
	if (MovedFailures.empty())
	{
		return;
	}
	std::vector<FString> moved(MovedFailures.begin(), MovedFailures.end());
	MovedFailures.clear();
	std::map<FString, std::vector<SAssetId64>> failedOn;   // by step: its own asset, and those that failed as it did
	for (const auto& [id, state] : Assets)
	{
		if (state.Failure.IsEmpty() || state.Status == EAssetStatus::Building)
		{
			continue;
		}
		failedOn[MakeStoreKey(id)].push_back(id);
		for (FString& key : FindStepKeys(state.Failure))
		{
			if (state.Failure.Contains(DescribeFailedInput(key)))
			{
				failedOn[std::move(key)].push_back(id);
			}
		}
	}
	std::set<SAssetId64> asked;
	for (size_t i = 0u; i < moved.size(); ++i)   // grows: what failed on a step that is asked again
	{
		const auto failed = failedOn.extract(moved[i]);   // once
		for (const SAssetId64 id : failed ? failed.mapped() : std::vector<SAssetId64> {})
		{
			if (asked.insert(id).second)
			{
				Assets.at(id).Status = EAssetStatus::Unknown;
				Changed.insert(id);
				moved.push_back(MakeStoreKey(id));
			}
		}
	}
}

void CBuildService::SImpl::NoteFailedInputs (std::span<const FString> Lines)
{
	const FString text = JoinLines(Lines, {});
	for (const FString& key : FindStepKeys(text))
	{
		const auto run = Runs.find(key);
		if (run == Runs.end() || !text.Contains(DescribeFailedInput(key)))
		{
			continue;
		}
		const auto waited = WaitingFor.extract(key);   // once: two steps that need each other end here
		std::vector<FString> why;
		for (const FString& needed : waited ? waited.mapped() : std::vector<FString> {})
		{
			if (HasStepFailed(needed))
			{
				why.push_back(DescribeFailedInput(needed));
			}
		}
		if (!why.empty())
		{
			NoteLooseFailure(run->second->Plan, why);
		}
	}
}

bool CBuildService::SImpl::HasStepFailed (const FString& Key) const
{
	const std::optional<EBuildStepState> state = Scheduler->FindStepState(Key);
	// The scheduler lets go of a step with the last one that needs it.
	return state
		? *state == EBuildStepState::Failed
		: UpstreamFailures.contains(Key) || LooseFailures.contains(Key) || WaitingFor.contains(Key);
}

uint64 CBuildService::SImpl::GetRecordRevision (FStringView Key) const
{
	const std::optional<SAssetId64> asset = ParseStoreKey(Key);
	const std::optional<SAssetId64> id = asset ? asset : ParseTranslateKey(Key);
	const CRegistryView& view = Desc.Registry->Live();
	const std::optional<SRecordId> record = id ? view.Find(*id) : std::nullopt;
	SAssetData data;
	return record && view.GetRecord(view.GetOwner(*record), data) ? data.Revision : 0u;
}

void CBuildService::SImpl::ForgetLooseFailure (const FString& Key, bool bBuilt)
{
	NoteIfMoved(Key);
	const size_t forgotten = LooseFailures.erase(Key);
	FailuresRevision += forgotten;
	BuildsMended += bBuilt ? forgotten : 0u;
}

const SBuildStateEntry* CBuildService::SImpl::FindLastGood (const SStepPlan& Plan) const
{
	if (const auto entry = Entries.find(Plan.StepText);
		entry != Entries.end() && entry->second.Status != EBuildStatus::Crashed && !entry->second.Locations.empty())
	{
		return &entry->second;
	}
	return Plan.Previous ? &*Plan.Previous : nullptr;
}

void CBuildService::SImpl::MarkDecided (SAssetState& State, EAssetStatus Status)
{
	State.Status = Status;
	State.Request = 0u;
	State.RegistryRevision = Desc.Registry->GetRevision();
	State.BuilderRevision = CBuilderRegistry::Get().GetRevision();
}

uint64 CBuildService::SImpl::OlderRevision (uint64 Revision, uint64 Other) noexcept
{
	return Revision == 0u ? Other : (Other == 0u ? Revision : std::min(Revision, Other));
}

void CBuildService::SImpl::MarkCommitted (SAssetState& State, EAssetStatus Status, const SBuildOutcome& Outcome) const
{
	State.Status = Status;
	State.Request = 0u;
	State.RegistryRevision = State.RequestOutputsReplaced == OutputsReplaced
		? OlderRevision(State.RequestRegistryRevision, Outcome.Stamp)
		: 0u;
	State.BuilderRevision = State.RequestBuilderRevision;
}

void CBuildService::SImpl::NoteBuilder (SAssetState& State, const SKeyParts& Parts)
{
	const bool bModule = Parts.Origin == EBuilderOrigin::Module;
	State.ModuleBuilder = bModule ? Parts.Builder : FString();
	State.ModuleVersion = bModule ? Parts.ModuleVersion : SGuid {};
	State.ModuleCodeStamp = bModule ? Parts.CodeStamp : platform::SCodeStamp {};
}

void CBuildService::SImpl::NoteModuleRebuilds ()
{
	const CBuilderRegistry& builders = CBuilderRegistry::Get();
	const uint64 revision = builders.GetRevision();
	if (revision == CheckedBuilderRevision)
	{
		return;
	}
	CheckedBuilderRevision = revision;
	for (auto& [id, state] : Assets)
	{
		if (state.ModuleBuilder.IsEmpty()
			|| (state.Status != EAssetStatus::Ready && state.Status != EAssetStatus::Failed))
		{
			continue;
		}
		const std::optional<SRegisteredBuilder> builder = builders.Find(state.ModuleBuilder);
		if (!builder
			|| (builder->Origin == EBuilderOrigin::Module && builder->CodeStamp == state.ModuleCodeStamp
				&& builder->Builder->GetInfo().Version == state.ModuleVersion))
		{
			continue;
		}
		state.Status = EAssetStatus::Unknown;
		Changed.insert(id);
	}
}

FString CBuildService::SImpl::NameAsset (SAssetId64 Id) const
{
	const CRegistryView& view = Desc.Registry->Live();
	const std::optional<SRecordId> record = view.Find(Id);
	SAssetData data;
	return record && view.GetRecord(*record, data) ? FString(data.MountPath) : ToHex64(Id.Value);
}

std::vector<SAssetId64> CBuildService::SImpl::FindRecordAssets (SAssetId64 RecordId) const
{
	const CRegistryView& view = Desc.Registry->Live();
	std::vector<SAssetId64> assets { RecordId };
	if (const std::optional<SRecordId> record = view.Find(RecordId))
	{
		view.ForEachSubEntry(*record, [&view, &assets] (SRecordId Sub)
		{
			SAssetData sub;
			if (view.GetRecord(Sub, sub))
			{
				assets.push_back(sub.Id64);
			}
		});
	}
	return assets;
}

void CBuildService::SImpl::PlanFailedSiblingsAnew (SAssetId64 RecordId, SAssetId64 Retried)
{
	for (const SAssetId64 id : FindRecordAssets(RecordId))
	{
		const auto state = Assets.find(id);
		if (id != Retried && state != Assets.end() && state->second.Status == EAssetStatus::Failed)
		{
			state->second.Status = EAssetStatus::Unknown;
			Changed.insert(id);
		}
	}
}

bool CBuildService::SImpl::IsRepairUnderway (const FString& Key) const
{
	const auto run = Runs.find(Key);
	return run != Runs.end() && run->second->Plan.bBypass && Scheduler->FindStepState(Key).has_value();
}

void CBuildService::SImpl::ApplyUpstreamRepairs ()
{
	for (SDamagedUpstream& damaged : DamagedUpstreams.Take())
	{
		// An asset's step keeps its repair in its SAssetState, a record's Translate step in its STranslateState (M9a
		// decision 12): the same fields, the same rule.
		const FString key = damaged.bTranslate ? MakeTranslateKey(damaged.Id) : MakeStoreKey(damaged.Id);
		bool* bBypass = nullptr;
		bool* bDeleteRecord = nullptr;
		FString* deleteBucket = nullptr;
		hash::SContentHash* deleteKey = nullptr;
		uint64* repair = nullptr;
		if (damaged.bTranslate)
		{
			STranslateState& state = Translates[damaged.Id];
			bBypass = &state.bBypass;
			bDeleteRecord = &state.bDeleteRecord;
			deleteBucket = &state.DeleteBucket;
			deleteKey = &state.DeleteKey;
			repair = &state.Repair;
		}
		else
		{
			SAssetState& state = Assets[damaged.Id];
			bBypass = &state.bBypass;
			bDeleteRecord = &state.bDeleteRecord;
			deleteBucket = &state.DeleteBucket;
			deleteKey = &state.DeleteKey;
			repair = &state.Repair;
		}
		if ((*bBypass && *deleteKey == damaged.Key) || IsRepairUnderway(key))
		{
			continue;
		}
		StaleUpstreams.insert(key);
		++Counters.Misses;
		*bBypass = true;
		*bDeleteRecord = true;
		*deleteBucket = std::move(damaged.Bucket);
		*deleteKey = damaged.Key;
		*repair = ++RepairsArmed;
		InvalidateJudgements();
		log::Info(
			log::Assets,
			"build: the stored {} of {} is not readable from the DDC: it builds again for the steps that need it",
			damaged.bTranslate ? "intermediate" : "output", NameAsset(damaged.Id));
	}
	DetachStaleUpstreams();
}

void CBuildService::SImpl::DetachStaleUpstreams ()
{
	for (auto it = StaleUpstreams.begin(); it != StaleUpstreams.end();)
	{
		const FString& key = *it;
		bool bArmed = false;
		bool bOwnRequest = false;   // the upstream's own request waits to commit on its step (a Translate step has none)
		if (const std::optional<SAssetId64> record = ParseTranslateKey(key))
		{
			const auto state = Translates.find(*record);
			bArmed = state != Translates.end() && state->second.bBypass;
		}
		else if (const std::optional<SAssetId64> id = ParseStoreKey(key))
		{
			const auto state = Assets.find(*id);
			bArmed = state != Assets.end() && state->second.bBypass;
			bOwnRequest = bArmed && state->second.Status == EAssetStatus::Building;
		}
		bool bDone = !bArmed || !Scheduler->FindStepState(key) || IsRepairUnderway(key);
		if (!bDone && !bOwnRequest)
		{
			bDone = Scheduler->DetachFinished(key);   // false while the step runs: asked again after the next commit round
		}
		it = bDone ? StaleUpstreams.erase(it) : std::next(it);
	}
}

void CBuildService::SImpl::CommitStore (SAssetId64 Id, const SBuildOutcome& Outcome)
{
	// The upstreams this step needed are committed first (their entries before their dependent's, and the failure of a
	// Translate step it failed on known).
	CommitUpstreamRuns();
	SAssetState& state = Assets[Id];
	// The run this request rode (RequestStep): its own plan's, or the step's it joined. Not Runs[key], which a newer step of
	// the key may hold by now.
	const std::shared_ptr<SStepRun> run = std::exchange(state.RequestRun, nullptr);
	state.Request = 0u;
	const uint32 repairRetries = std::exchange(state.RepairRetries, 0u);
	if (Outcome.Outcome == EBuildOutcome::Cancelled || run == nullptr)
	{
		state.Status = EAssetStatus::Unknown;   // the next Ensure asks again
		return;
	}
	SStepOutcome& out = run->Outcome;
	ForgetLooseFailure(MakeStoreKey(Id), Outcome.Outcome == EBuildOutcome::Succeeded && out.bSucceeded);
	++Counters.Steps;
	Counters.Builds += out.BuildCount;
	Counters.Restarts += Outcome.Restarts;
	Counters.JournalAppends += out.JournalLines;
	// Only decision 36's rebuild ends a repair (EndRepair: once it built, or failed for a reason of its own). A step planned
	// without it - one this request joined, or one that ran while ApplyUpstreamRepairs armed it - handed on what the repair
	// distrusts, so the next plan still rebuilds. A Retry is served the same way: by a run planned with it - this request's own, or
	// one it joined that a need of the asset planned while the Retry was armed (Resolve's "A:" branch carries it) - or by a
	// success, as the fast path's Ready is. A failure of a run planned without it - one this request joined that was
	// planned before the Retry came, or its own that ran when the Retry came - leaves the asset for a plan with it (below);
	// so does the repair's run again, which plans with it too.
	// A step fed by its record's Translate step that failed on that step is served only when a plan now would find that
	// failure again: when the latest of the record's Translate runs since one took the Retry failed (ETranslateRetry).
	// Armed (no Translate plan took it: the one it failed on was planned before it), Running (one took it and has not
	// committed) or Succeeded leave the asset for a plan with it, whose need of the Translate step rebuilds, rides the
	// run with the Retry or uses the success. Only a failure that answers it clears it.
	// The same holds for the record's other steps, which carry no Retry of their own: the record's Translate step is
	// retried with any of its steps (M9a decision 12), so one whose request was open when the Retry came and failed on
	// a Translate run that a plan now would not find failed is not settled on that failure either - its Failed answer
	// would hold until the registry or the builders move, as PlanFailedSiblingsAnew's do for the steps already settled
	// when the Retry came. Its next Ensure plans anew; once a Translate run since the take failed, it settles on that.
	const auto translate = IsFedByTranslate(run->Plan) ? Translates.find(run->Plan.RecordId) : Translates.end();
	const FString translateFailed = FString::Format("its input '{}' failed", run->Plan.TranslateKey);
	const auto saysTranslateFailed = [&translateFailed] (const FString& Line)
	{
		return Line.Contains(translateFailed.View());
	};
	const bool bTranslateRetryUnserved = translate != Translates.end()
		&& (translate->second.Retry == ETranslateRetry::Armed || translate->second.Retry == ETranslateRetry::Running
			|| translate->second.Retry == ETranslateRetry::Succeeded || translate->second.bFailedBeforeSettings)
		&& Outcome.Outcome == EBuildOutcome::Failed
		&& std::any_of(Outcome.Diagnostics.begin(), Outcome.Diagnostics.end(), saysTranslateFailed);
	const bool bRetryUnserved = (state.bRetry && !run->Plan.bRetry) || bTranslateRetryUnserved;
	state.StepText = run->Plan.StepText;
	state.Step = run->Plan.Step;
	NoteBuilder(state, run->Plan.KeyParts);
	// An unsaved document's transient build published while this step ran, over a file this step read unchanged: it
	// stays in service, and this step only records what it found.
	const bool bKeepUnsaved = KeepsUnsaved(Id, GetPlanStamp(run->Plan));

	if (Outcome.Outcome == EBuildOutcome::Succeeded && out.bSucceeded)
	{
		EndRepair(state, *run);
		UpstreamFailures.erase(MakeStoreKey(Id));
		if (out.bTransient)
		{
			if (bKeepUnsaved)
			{
				++Counters.TransientBuilds;
				out.Blocks.clear();
			}
			else
			{
				CommitTransientBlocks(Id, out, nullptr);
			}
			state.Failure.Clear();
			state.bRetry = false;
			MarkCommitted(state, EAssetStatus::Ready, Outcome);
			return;
		}
		Counters.DdcHits += out.bDdcHit ? 1u : 0u;
		Counters.WorkerStateHits += out.bStateHit ? 1u : 0u;
		Counters.VerifyChecks += out.bVerified ? 1u : 0u;
		if (out.bVerifyMismatch)
		{
			++Counters.VerifyMismatches;
			log::Error(log::Assets, "{}", out.Mismatch);
		}
		// A worker's BuildState hit records the source's new stamp (its content is unchanged), and the AnalyzeStamp it was
		// built for when the entry had another (an entry from before M8 has none: decision 25), the KeyBlob the entry lost or
		// its File inputs' new stamps (M9a decision 12), so the next start judges it on the main thread again. A run its
		// upstream commit recorded already (a request that joined a `base:` built for another) records nothing more.
		if (!run->bEntryCommitted
			&& (!out.bStateHit || !run->Plan.Previous || !(out.Entry.Source == run->Plan.Previous->Source)
				|| out.Entry.AnalyzeStamp != run->Plan.Previous->AnalyzeStamp || run->Plan.bRecordKeyBlob
				|| out.Entry.FileStamps != run->Plan.Previous->FileStamps))
		{
			AppendState(out.Entry);
		}
		if (out.Entry.Status == EBuildStatus::Ok)
		{
			// It ran to its end: a crash recorded for it is over (the journal's E line said so too).
			(void)ForgetCrash(run->Plan.StepText);
		}
		if (!bKeepUnsaved)
		{
			Publish(Id, out.Entry.Locations);
		}
		state.Failure.Clear();
		state.bRetry = false;
		MarkCommitted(state, EAssetStatus::Ready, Outcome);
		return;
	}

	// Failed: the step, the scheduler (a cycle, an input that failed) or a crash refusal. A stored upstream output that a
	// step found unreadable gets decision 36's rebuild first, and a request that failed because of one runs its step once
	// more, with what it reported unlogged: the upstream is rebuilt and overwritten for it (M8 decision 2), instead of
	// failing every consumer until it loads itself. "Because of one" is what the failure itself says
	// (SBuildOutcome::bRepairable): this step could not read it, or a step this one needs could not, at any depth of a base
	// chain. Neither when the repair was armed (this request may have been made after it, and have joined a step planned
	// before it) nor which commit armed it (an earlier request's may have taken the report first) says anything, and a
	// step that failed for its own reason settles, whatever was repaired meanwhile. The step it failed on answers its key no
	// more, so the run again finds the repair, not that failure.
	ApplyUpstreamRepairs();
	if (Outcome.bRepairable && repairRetries < kMaxUpstreamRepairRetries && !bKeepUnsaved)
	{
		// A repair this run was planned with stays armed: it built nothing, so the run again must still rebuild, not take
		// as current the entry whose stored output a read failed on.
		state.Status = EAssetStatus::Unknown;
		const EEnsureResult again = Ensure(Id, state.RequestPriority, EBuildCheck::None);
		if (again == EEnsureResult::Building)
		{
			state.RepairRetries = repairRetries + 1u;
		}
		return;
	}
	if (bRetryUnserved)
	{
		// A Retry came for the asset, and the step that failed was planned without it - or it failed on a Translate step
		// that a plan now would not find failed again (above; a Retry of another of the record's steps): its recorded
		// failure or crash refusal, found again, is what the Retry asks to build again. The next Ensure plans with the
		// asset's Retry, if it has one (and detaches a finished step of the key, this one or one a need of the asset has
		// planned since - with the Retry, which stays armed; a failed Translate step, never requested, answers its key no
		// longer once the steps that needed it failed on it, so the step's need plans the Translate step anew, with the
		// record's Retry while it is armed or running) instead of answering this failure. So it goes with a failure under
		// the settings that a tool had before ReconfigureTool.
		state.Status = EAssetStatus::Unknown;
		return;
	}
	state.bRetry = false;   // a run planned with it failed: answered
	// O-MC-1's fix A (M9c decision 52): decision 36's rebuild distrusts the stored output a read failed on - its entry's
	// Key, which ReportReadFailure (or a repair of the asset as an upstream) armed the repair with. Taken before EndRepair
	// ends the repair.
	const bool bRepairing = run->Plan.bBypass || state.bBypass;
	const hash::SContentHash distrusted = run->Plan.bBypass ? run->Plan.DeleteKey : state.DeleteKey;
	// A run that failed on a step it needs (bRestarted: the scheduler failed it) or on damage it found (and may not run again
	// for) built nothing, and nothing is recorded for it: the step's entry still names the distrusted output, and is current
	// again once what the step needs is mended. The repair stays armed, so the plan made then builds that output instead of
	// answering Ready with it.
	if (!out.bRestarted && !Outcome.bRepairable)
	{
		EndRepair(state, *run);
	}
	++Counters.Failed;
	FString why;
	for (const FString& line : out.Entry.Diagnostics)
	{
		why.AppendFormat("{}{}", why.IsEmpty() ? "" : "\n", line);
	}
	for (const FString& line : Outcome.Diagnostics)
	{
		if (!why.Contains(line))
		{
			why.AppendFormat("{}{}", why.IsEmpty() ? "" : "\n", line);
		}
	}
	// M9a decision 12: a step whose record's Translate step failed fails with BUILD001 naming that step and saying why (the
	// scheduler's own line names only its key).
	if (const FString& translateKey = run->Plan.TranslateKey;
		!translateKey.IsEmpty() && why.Contains(FString::Format("its input '{}' failed", translateKey).View()))
	{
		SDiagnostic diagnostic;
		diagnostic.Code = Build001;
		diagnostic.Severity = ESeverity::Error;
		const auto failure = UpstreamFailures.find(translateKey);
		diagnostic.Message = FString::Format(
			"its Translate step {} failed{}{}", run->Plan.TranslateStepText,
			failure != UpstreamFailures.end() ? ": " : "",
			failure != UpstreamFailures.end() ? failure->second.View() : FStringView());
		why = FString::Format("{}\n{}", DescribeDiagnostic(diagnostic), why);
	}
	// O-MC-1's fix A, its first change (M9c decision 52): any other step this one needed that failed (the scheduler's "its
	// input 'K' failed", a `base:`'s "A:" step) says why, from the failure it ended with as an upstream - so a load's
	// LOAD001 names the real cause, not only the key.
	for (const auto& [key, failure] : UpstreamFailures)
	{
		if (key != run->Plan.TranslateKey && why.Contains(FString::Format("its input '{}' failed", key).View()))
		{
			why = JoinLines(std::span<const FString>(&why, 1u), std::span<const FString>(&failure, 1u));
		}
	}
	if (why.IsEmpty())
	{
		why = FString::Format("build step {} failed", run->Plan.StepText);
	}
	state.Failure = why;
	// What BuildState keeps: a builder's failure, under the key it failed with and with the inputs it read. Not a crash
	// refusal (the journal holds it), not an in-memory step's (decision 46: never written to BuildState), not a failure
	// the scheduler gave a step whose input failed or that is part of a cycle (the input's own step records its failure;
	// with no inputs recorded here, it would refuse this step after that input is fixed), not a DDC write or read-back
	// failure, and not a recorded failure found still current with the same source stamp and AnalyzeStamp and its KeyBlob
	// (nothing new).
	const bool bSchedulerFailure = out.bRestarted;
	const bool bUnchangedRecord = out.bStateHit && run->Plan.Previous && out.Entry.Source == run->Plan.Previous->Source
		&& out.Entry.AnalyzeStamp == run->Plan.Previous->AnalyzeStamp && !run->Plan.bRecordKeyBlob
		&& out.Entry.FileStamps == run->Plan.Previous->FileStamps;
	// The newest good output recorded for the step (FindLastGood), taken before this failure is recorded: what the failure
	// keeps beside it, and what stays in service.
	// O-MC-1's fix A (M9c decision 52; it narrows decision 54 for this one case): a builder's failure after a read failure on
	// its output keeps no last good output when that output is the one the read failed on - it is neither published again
	// (the loader would read the same location and fail again, "failed to read again after a rebuild") nor recorded beside
	// the failure: the asset ends Failed, naming the real cause.
	const SBuildStateEntry* found = FindLastGood(run->Plan);
	if (found != nullptr && bRepairing && distrusted.IsValid() && found->Key == distrusted)
	{
		found = nullptr;
	}
	const std::optional<SBuildStateEntry> lastGood =
		found != nullptr ? std::optional<SBuildStateEntry>(*found) : std::nullopt;
	if (out.bCrashRefused)
	{
		++Counters.CrashedRefusals;
	}
	else if (out.Entry.StaticKey.IsValid() && out.bRecordFailure && !out.bTransient && !bSchedulerFailure
		&& !bUnchangedRecord && !run->bEntryCommitted)
	{
		// Recorded under the key it failed with, beside the last good output (decision 54).
		SBuildStateEntry entry = out.Entry;
		entry.Status = EBuildStatus::Failed;
		if (entry.Diagnostics.empty())
		{
			entry.Diagnostics.push_back(why);
		}
		for (const FString& line : Outcome.Diagnostics)
		{
			if (std::find(entry.Diagnostics.begin(), entry.Diagnostics.end(), line) == entry.Diagnostics.end())
			{
				entry.Diagnostics.push_back(line);
			}
		}
		if (lastGood)
		{
			entry.Key = lastGood->Key;
			entry.Locations = lastGood->Locations;
			entry.ValueNames = lastGood->ValueNames;
		}
		else
		{
			entry.Key = hash::SContentHash {};
			entry.Locations.clear();
			entry.ValueNames.clear();
		}
		AppendState(entry);
	}
	else if (!bUnchangedRecord && !run->bEntryCommitted)
	{
		const std::vector<FString>& own = out.Entry.Diagnostics;
		NoteLooseFailure(run->Plan, own.empty() || out.bRestarted ? Outcome.Diagnostics : own);
	}
	log::Error(log::Assets, "{}: {}", run->Plan.AssetMountPath, why);
	// A failed step keeps its last good output in service; a crashed one does not (decision 54: Ensure answers Failed,
	// naming the step, until a Retry or a source change), so nothing older is published for it.
	const std::vector<SDdcValueLocation>* published =
		!out.bCrashRefused && lastGood && lastGood->Status != EBuildStatus::Crashed && !lastGood->Locations.empty()
			? &lastGood->Locations
			: nullptr;
	if (bKeepUnsaved && !out.bCrashRefused)
	{
		MarkCommitted(state, EAssetStatus::Ready, Outcome);   // the unsaved transient still serves
	}
	else if (published != nullptr)
	{
		Publish(Id, *published);
		MarkCommitted(state, EAssetStatus::Ready, Outcome);
	}
	else
	{
		MarkCommitted(state, EAssetStatus::Failed, Outcome);
	}
}

FString CBuildService::SImpl::JoinFailure (std::span<const FailurePart_D> Failure)
{
	FString text;
	for (const FailurePart_D& part : Failure)
	{
		for (const FString& line : part.Lines)
		{
			text.AppendFormat("{}{}", text.IsEmpty() ? "" : "\n", line);
		}
	}
	return text;
}

std::vector<CBuildService::SImpl::FailurePart_D> CBuildService::SImpl::DescribeFailure (
	std::span<const FString> StepLines,
	std::span<const FString> SchedulerLines) const
{
	std::vector<FailurePart_D> parts(1u);
	FString why;   // all of it
	const auto add = [&parts, &why] (FStringView Line)
	{
		if (!Line.IsEmpty() && !why.Contains(Line))
		{
			why.AppendFormat("{}{}", why.IsEmpty() ? "" : "\n", Line);
			parts.back().Lines.emplace_back(Line);
		}
	};
	for (const FString& line : StepLines)
	{
		add(line);
	}
	for (const FString& line : SchedulerLines)
	{
		add(line);
	}
	if (why.IsEmpty())
	{
		add("it failed, and no step said why");
	}
	// The failed inputs, each followed once: its own failure when it ran (UpstreamFailures); for one the scheduler failed in
	// turn, which never ran again, the inputs it failed on (NoteFailedInputs), or its record's Translate step.
	std::set<FString> named;
	for (size_t at = 0u; at < parts.size(); ++at)
	{
		const FString text = JoinLines(parts[at].Lines, {});
		for (FString& key : FindStepKeys(text))
		{
			if (!text.Contains(DescribeFailedInput(key)) || !named.insert(key).second)
			{
				continue;
			}
			const auto run = Runs.find(key);
			const FString translate = run != Runs.end() ? run->second->Plan.TranslateKey : FString();
			parts.emplace_back().Step = key;
			if (const auto failure = UpstreamFailures.find(key); failure != UpstreamFailures.end())
			{
				for (const FStringView line : failure->second.View().Lines())
				{
					add(line);
				}
			}
			else if (!translate.IsEmpty() && UpstreamFailures.contains(translate))
			{
				add(DescribeFailedInput(translate));
			}
			else if (const auto loose = LooseFailures.find(key); loose != LooseFailures.end())
			{
				for (const FString& line : loose->second.Lines)
				{
					add(line);
				}
			}
			if (parts.back().Lines.empty())
			{
				parts.pop_back();
			}
		}
	}
	return parts;
}

void CBuildService::SImpl::ForgetFinishedRuns ()
{
	for (auto it = Runs.begin(); it != Runs.end();)
	{
		if (!Scheduler->FindStepState(it->first))
		{
			WaitingFor.erase(it->first);
			it = Runs.erase(it);
		}
		else
		{
			++it;
		}
	}
}

EEnsureResult CBuildService::SImpl::Ensure (SAssetId64 Id, EBuildPriority Priority, EBuildCheck Check)
{
	frt_assert(Desc.Pool->IsOwnerThread());
	if (Check == EBuildCheck::Determinism)
	{
		return EnsureCheck(Id, Priority);
	}
	// What upstream steps ended with goes into Entries before a plan copies its entry from there (M9a decision 12).
	CommitUpstreamRuns();
	SAssetState& state = Assets[Id];
	if (state.Status != EAssetStatus::Building)
	{
		if (const auto unsaved = Unsaved.find(Id); unsaved != Unsaved.end())
		{
			if (ReadFileStamp(unsaved->second.FileMountPath) == unsaved->second.Stamp)
			{
				if (StillDecodes(unsaved->second))
				{
					// An unsaved document's transient build serves until its file changes (decision 25), whatever else the
					// registry committed: no stored output is published over it.
					state.Failure.Clear();
					MarkDecided(state, EAssetStatus::Ready);
					return EEnsureResult::Ready;
				}
				if (HasTransientUnderway(Id))
				{
					// A module reload changed what its blocks' decode checks (StillDecodes, decision 24); the dirty-documents
					// hook builds the edit again (decision 25): asked again until that build lands.
					return EEnsureResult::Building;
				}
			}
			// Its file changed, or it no longer decodes with no build of the edit under way: the stored output replaces it, and
			// DrainChanged says so.
			state.Status = EAssetStatus::Unknown;
		}
	}
	switch (state.Status)
	{
		case EAssetStatus::Building: Scheduler->Escalate(state.Request, Priority); return EEnsureResult::Building;
		case EAssetStatus::Ready:
		case EAssetStatus::Failed:
			if (state.RegistryRevision == Desc.Registry->GetRevision()
				&& state.BuilderRevision == CBuilderRegistry::Get().GetRevision())
			{
				return state.Status == EAssetStatus::Ready ? EEnsureResult::Ready : EEnsureResult::Failed;
			}
			break;
		case EAssetStatus::Unknown: break;
	}

	SPlanResult plan = MakePlan(Id, EStepKind::Store, Priority);
	if (plan.bNotYet)
	{
		// Asked again once the scan knows it (decision 52), or - a LabelsPending record (M9c decision 30) - once its labels
		// arrived (its Translate step, asked for by MakePlan, and its re-analysis).
		return EEnsureResult::Building;
	}
	if (!plan.Run)
	{
		if (!plan.bNoBuild)
		{
			const FString key = MakeStoreKey(Id);
			NoteIfMoved(key);
			LooseFailure_D& failure = LooseFailures[key];
			failure = LooseFailure_D {
				FString(), { plan.Failure }, {}, 0u, 0u, {}, plan.bLabelsNotFound, std::move(failure.FileMountPath)
			};
			++FailuresRevision;
		}
		state.Failure = plan.Failure;
		MarkDecided(state, EAssetStatus::Failed);
		return EEnsureResult::Failed;
	}
	SStepPlan& p = plan.Run->Plan;
	p.bRetry = state.bRetry;
	p.bBypass = state.bBypass;
	p.bDeleteRecord = state.bDeleteRecord;
	p.DeleteBucket = state.DeleteBucket;
	p.DeleteKey = state.DeleteKey;
	p.Repair = state.Repair;
	state.StepText = p.StepText;
	state.Step = p.Step;
	NoteBuilder(state, p.KeyParts);

	// VCS001 (CRLF in a hashed text file) builds in memory and still loads (decision 46).
	if (HasVcs001(p.FileMountPath))
	{
		p.Kind = EStepKind::Transient;
	}

	// 1. The fast path: a current BuildState entry, judged with no I/O (IsEntryCurrentOnMainThread). An entry -Ddc:Verify
	// selects goes to a worker, which rebuilds and compares it (decision 48). An importer with settings takes it only when
	// the record's AnalyzeStamp still says what they are (M8 decision 25: FindRecordedSettings); the key is then made with
	// the settings the entry was keyed with, and every other part of it from now. An Upstream input is judged by the
	// Upstream rule (M9a decision 12), whose judgements this pump's later steps share; a step found current counts as a
	// state hit once per pump, whether it was judged first as another's upstream or here.
	PrepareJudgements();
	std::vector<FString> upstreams;
	if (IsEntryCurrentOnMainThread(p, 0u, upstreams))
	{
		// Its entry says how it stands, and a crash the journal.
		ForgetLooseFailure(MakeStoreKey(Id), p.Previous->Status == EBuildStatus::Ok);
		const bool bCrashedNow = p.bCrashed && (!p.CrashedKey || *p.CrashedKey == p.Previous->StaticKey);
		if (!bCrashedNow && p.Previous->Status == EBuildStatus::Ok && !p.Previous->Locations.empty())
		{
			// The step and the upstream steps its entry rests on, each once per Pump (Previous is a copy of its Entries entry).
			if (const auto entry = Entries.find(p.StepText); entry != Entries.end())
			{
				CountStateHits(MakeStoreKey(Id), &entry->second, std::move(upstreams));
			}
			else
			{
				++Counters.StateHits;
			}
			Publish(Id, p.Previous->Locations);
			state.Failure.Clear();
			state.bRetry = false;
			MarkDecided(state, EAssetStatus::Ready);
			return EEnsureResult::Ready;
		}
		if (!bCrashedNow && p.Previous->Status == EBuildStatus::Failed && !p.bRetry)
		{
			FString why;
			for (const FString& line : p.Previous->Diagnostics)
			{
				why.AppendFormat("{}{}", why.IsEmpty() ? "" : "\n", line);
			}
			state.Failure = why.IsEmpty() ? FString::Format("build step {} failed", p.StepText) : why;
			if (!p.Previous->Locations.empty())
			{
				Publish(Id, p.Previous->Locations);
				MarkDecided(state, EAssetStatus::Ready);
				return EEnsureResult::Ready;
			}
			MarkDecided(state, EAssetStatus::Failed);
			return EEnsureResult::Failed;
		}
	}
	if (bQuiesced)
	{
		state.Failure = FString::Format("{}: the build service has quiesced: no new build step runs", p.AssetMountPath);
		MarkDecided(state, EAssetStatus::Failed);
		return EEnsureResult::Failed;
	}

	// 2. A step. Decision 36's rebuild never joins a finished step of the asset that something still holds (a step that
	// needs it, as its upstream): that step's output is what the rebuild distrusts (M8 decision 2). Nor does a Retry: that
	// step may have been planned before the Retry came, and its recorded failure or crash refusal is what the Retry asks to
	// build again. One planned with it - a need of the asset resolved while its Retry stayed armed (Resolve's "A:" branch
	// carries it) - is let go all the same: this plan then finds a success it recorded current, or builds again past a
	// failure it recorded (one more build for the one Retry). A finished step planned at an older registry revision than
	// this plan, or one that failed on what a repair brings back, whatever its revision, stops answering the key by itself
	// (RequestStep, the scheduler's Stamps and Repairs); a running one is joined, and the commit is decided as of the plan
	// it ran (MarkCommitted).
	p.SchedulerKey = p.Kind == EStepKind::Transient ? MakeTransientKey(Id, 0u) : MakeStoreKey(Id);
	if (p.bBypass || p.bRetry)
	{
		(void)Scheduler->DetachFinished(p.SchedulerKey);
	}
	state.Status = EAssetStatus::Building;
	state.RequestPriority = Priority;
	state.RequestRegistryRevision = p.Stamp;   // what the plan read: its commit decides as of it, or of an older plan it rests on
	state.RequestBuilderRevision = CBuilderRegistry::Get().GetRevision();
	state.RequestOutputsReplaced = OutputsReplaced;
	state.Request = RequestStep(
		plan.Run, Priority, [this, Id] (const SBuildOutcome& Outcome) { CommitStore(Id, Outcome); }, &state.RequestRun);
	return EEnsureResult::Building;
}

EEnsureResult CBuildService::SImpl::EnsureCheck (SAssetId64 Id, EBuildPriority Priority)
{
	SCheckState& check = Checks[Id];
	if (check.Request != 0u && !check.bDone)
	{
		return EEnsureResult::Building;
	}
	if (check.bDone)
	{
		return check.bFailed ? EEnsureResult::Failed : EEnsureResult::Ready;
	}
	if (bQuiesced)
	{
		check.bDone = true;
		check.bFailed = true;
		check.Failure = "the build service has quiesced";
		return EEnsureResult::Failed;
	}
	SPlanResult plan = MakePlan(Id, EStepKind::Check, Priority);
	if (plan.bNotYet)
	{
		return EEnsureResult::Building;
	}
	if (!plan.Run)
	{
		check.bDone = true;
		check.bFailed = true;
		check.Failure = plan.Failure;
		return EEnsureResult::Failed;
	}
	plan.Run->Plan.SchedulerKey = MakeCheckKey(Id);
	plan.Run->Plan.bCrashed = false;
	const FString key = plan.Run->Plan.SchedulerKey;
	check.RequestPriority = Priority;
	check.Request = RequestStep(plan.Run, Priority, [this, Id, key] (const SBuildOutcome& Outcome)
	{
		CommitUpstreamRuns();
		SCheckState& done = Checks[Id];
		const uint32 repairRetries = std::exchange(done.RepairRetries, 0u);
		const auto runIt = Runs.find(key);
		// A cancelled check may still be on its worker (Quiesce cancels them running too), which writes its outcome: not read.
		SStepOutcome* out =
			runIt != Runs.end() && Outcome.Outcome != EBuildOutcome::Cancelled ? &runIt->second->Outcome : nullptr;
		if (out != nullptr)
		{
			Counters.Builds += out->BuildCount;
		}
		// A check reads what its upstreams stored - its record's Translate step's intermediate (ReadDeclared), an asset's
		// output (GetUpstream) - from a step that may be a state hit of BuildState with no record behind it in this DDC (an
		// empty or collected one). Such a stored output gets decision 36's rebuild, and a check that failed because of one -
		// its own read, or that of a step it needs - is requested again, what it reported unlogged, and not counted as a
		// check, as CommitStore runs a Store step's request again (M8 decision 2): its need of the upstream is planned anew,
		// with the repair. Not a check whose two builds differed (BUILD002: its own verdict, never a damaged input's).
		if (Outcome.Outcome == EBuildOutcome::Failed)
		{
			ApplyUpstreamRepairs();
			if (Outcome.bRepairable && repairRetries < kMaxUpstreamRepairRetries)
			{
				done.Request = 0u;
				done.bDone = false;
				done.bFailed = false;
				done.Failure.Clear();
				if (EnsureCheck(Id, done.RequestPriority) == EEnsureResult::Building)
				{
					done.RepairRetries = repairRetries + 1u;   // the same entry: EnsureCheck took it by Id
				}
				return;
			}
		}
		done.bDone = true;
		++Counters.DeterminismChecks;
		done.bFailed = Outcome.Outcome != EBuildOutcome::Succeeded;
		if (out != nullptr && out->bDeterminismMismatch)
		{
			++Counters.DeterminismMismatches;
		}
		if (done.bFailed)
		{
			// The run's own lines, else the scheduler's (an input that failed: the step's last run only needed it).
			for (const FString& line :
				(out != nullptr && !out->Entry.Diagnostics.empty() ? out->Entry.Diagnostics : Outcome.Diagnostics))
			{
				done.Failure.AppendFormat("{}{}", done.Failure.IsEmpty() ? "" : "\n", line);
			}
			// A check of a step fed by its record's Translate step that failed on that step - its value, or its own check -
			// names it and says why (M9a decision 12).
			if (const SStepPlan* const plan = runIt != Runs.end() ? &runIt->second->Plan : nullptr;
				plan != nullptr && IsFedByTranslate(*plan))
			{
				for (const auto& [needed, what] : {
					std::pair { plan->TranslateKey, FStringView("failed") },
					std::pair {
						MakeTranslateCheckKey(plan->RecordId), FStringView("failed its determinism check")
					}
				})
				{
					const auto failure = UpstreamFailures.find(needed);
					if (failure != UpstreamFailures.end()
						&& done.Failure.Contains(FString::Format("its input '{}' failed", needed).View()))
					{
						done.Failure = FString::Format(
							"its Translate step {} {}: {}\n{}", plan->TranslateStepText, what, failure->second,
							done.Failure);
					}
				}
			}
			if (done.Failure.IsEmpty())
			{
				done.Failure =
					Outcome.Outcome == EBuildOutcome::Cancelled ? FString("cancelled") : FString("the check failed");
			}
			log::Error(log::Assets, "determinism check: {}", done.Failure);
		}
	});
	return EEnsureResult::Building;
}

std::optional<std::vector<uint8>> ReadStoredValue (const CDerivedDataCache& Ddc, const SDdcValueLocation& Location)
{
	std::optional<std::vector<uint8>> file;
	if (Ddc.IsOpen())
	{
		file = platform::ReadFileBytes(Ddc.GetRoot() / Location.File.ToPath());
	}
	if (!file || Location.Offset > file->size() || Location.StoredSize > file->size() - Location.Offset)
	{
		return std::nullopt;
	}
	const std::span<const uint8> stored =
		std::span<const uint8>(*file).subspan(static_cast<size_t>(Location.Offset), Location.StoredSize);
	std::optional<std::vector<uint8>> raw;
	if (Location.Codec == EChunkCodec::Zstd)
	{
		raw = compression::DecompressZstd(stored, Location.RawSize);
	}
	else
	{
		raw.emplace(stored.begin(), stored.end());
	}
	if (raw && (raw->size() != Location.RawSize || hash::HashContent(*raw) != Location.RawHash))
	{
		raw.reset();
	}
	return raw;
}

CBuildService::CBuildService (std::unique_ptr<SImpl> InImpl)
	: Impl(std::move(InImpl))
{}

CBuildService::~CBuildService ()
{
	if (Impl)
	{
		frt_assert(Impl->Desc.Pool->IsOwnerThread());
		Impl->TranslateReadyHook = nullptr;   // nobody is told of the last commits: the service is going
		Impl->DeferredTranslates.clear();     // and nothing is requested: the commit round below runs with no scheduler
		// Every open request is cancelled and the scheduler goes, dropping its callbacks unrun and the callables of steps
		// no worker holds. A run a worker holds - popped and about to start, or going on until its next IsCancelled - keeps
		// its callable until the worker lets go of it, and the service waits for every one, however long it takes: its plan
		// points at this service's journal and hook and at the registry's rules. Then the logs close with the members.
		Impl->Scheduler->CancelAll();
		Impl->Scheduler.reset();
		Impl->Pending.clear();
		Impl->Runs.clear();
		Impl->WaitForLiveSteps();
		// What upstream steps ended with is still recorded (an owner's BuildState), as a commit round would have.
		Impl->CommitUpstreamRuns();
	}
}

EEnsureResult CBuildService::Ensure (SAssetId64 Id, ELoadPriority Priority)
{
	return Impl->Ensure(Id, ToBuildPriority(Priority), EBuildCheck::None);
}

EEnsureResult CBuildService::Ensure (SAssetId64 Id, EBuildPriority Priority, EBuildCheck Check)
{
	return Impl->Ensure(Id, Priority, Check);
}

void CBuildService::Escalate (SAssetId64 Id, ELoadPriority Priority)
{
	Escalate(Id, ToBuildPriority(Priority));
}

void CBuildService::Escalate (SAssetId64 Id, EBuildPriority Priority)
{
	const auto state = Impl->Assets.find(Id);
	if (state != Impl->Assets.end() && state->second.Status == SImpl::EAssetStatus::Building)
	{
		Impl->Scheduler->Escalate(state->second.Request, Priority);
	}
	if (const auto transient = Impl->Transients.find(Id);
		transient != Impl->Transients.end() && transient->second.InFlightRequest != 0u)
	{
		Impl->Scheduler->Escalate(transient->second.InFlightRequest, Priority);
	}
}

void CBuildService::Retry (SAssetId64 Id)
{
	++Impl->BuildsMended;
	SImpl::SAssetState& state = Impl->Assets[Id];
	if (state.StepText.IsEmpty())
	{
		// Never ensured in this process: find its step to clear what the logs recorded.
		SImpl::SPlanResult plan = Impl->MakePlan(Id, EStepKind::Store);
		if (!plan.Run)
		{
			// M9c decision 30: a record whose labels wait for its tool's export has no step of its own yet - its Translate step
			// is what ran and failed, and what the Retry asks again. The failure an Ensure settled on for it (that Translate's,
			// through MakePlan) goes too: the next Ensure plans again, and so asks for the Translate step anew.
			Impl->RetryLabelsPendingTranslate(Id);
			state.Failure.Clear();
			if (state.Status != SImpl::EAssetStatus::Building)
			{
				state.Status = SImpl::EAssetStatus::Unknown;
			}
			return;
		}
		state.StepText = plan.Run->Plan.StepText;
		state.Step = plan.Run->Plan.Step;
	}
	if (Impl->ForgetCrash(state.StepText) && Impl->bLogsOpen)
	{
		FString error;
		if (Impl->Journal.Retry(state.Step, &error))
		{
			++Impl->Counters.JournalAppends;
		}
	}
	state.bRetry = true;
	state.Failure.Clear();
	if (state.Status != SImpl::EAssetStatus::Building)
	{
		state.Status = SImpl::EAssetStatus::Unknown;
	}
	// M9a decision 12: the record's Translate step - which no one retries by its own id - is retried with any of its steps: a
	// crash refusal it holds is cleared, and a failure it recorded builds again at its next plan.
	SImpl::SPlanResult plan = Impl->MakePlan(Id, EStepKind::Store);
	if (plan.Run && !plan.Run->Plan.TranslateKey.IsEmpty())
	{
		const SStepPlan& p = plan.Run->Plan;
		Impl->RetryTranslate(p.RecordId, p.TranslateStepText);
		Impl->PlanFailedSiblingsAnew(p.RecordId, Id);
	}
	Impl->InvalidateJudgements();
}

void CBuildService::Tick (EPumpScope /*Scope*/)
{
	frt_assert(Impl->Desc.Pool->IsOwnerThread());
	Impl->Scheduler->Tick();
	Impl->EndCommitRound();
}

void CBuildService::SImpl::EndCommitRound ()
{
	CommitUpstreamRuns();
	DetachStaleUpstreams();
	ForgetFinishedRuns();
	InvalidateJudgements();   // the Upstream rule's judgements last one Pump
	BuildFailedEditsAgain();
#if FRT_WITH_DEV_TOOLS
	BuildDoubtfulFailures();
#endif
}

EEnsureResult CBuildService::ReportReadFailure (SAssetId64 Id)
{
	++Impl->Counters.Misses;
	SImpl::SAssetState& state = Impl->Assets[Id];
	if (state.Status == SImpl::EAssetStatus::Building)
	{
		return EEnsureResult::Building;
	}
	if (const auto unsaved = Impl->Unsaved.find(Id);
		unsaved != Impl->Unsaved.end() && Impl->KeepsUnsaved(Id, Impl->ReadFileStamp(unsaved->second.FileMountPath)))
	{
		return EEnsureResult::Ready;   // the failed read was of an earlier stored output: an unsaved build in memory serves now
	}
	// The files of what was published close once their groups reported (the dispatcher's CloseFile), then what of the record
	// is damaged goes in the rebuild's step (DeleteRecordIfDamaged on its worker; a whole record and whole value files stay
	// for the loads of the same key that read them, M8 XF5). The rebuild trusts no value file on disk (M8 decision 2): DDC
	// files are written without a flush, and BuildState's durable append can name values that a power loss left
	// zero-filled or torn at their full size, behind a record just as damaged - one DeleteRecord cannot parse, so it
	// would delete the record alone and the rebuild's Put would skip the same-size value file and name it again. So every
	// damaged value file a failed read named goes now, by path while the name still holds the file judged, and the
	// rebuild's Put overwrites what does not read back with its bytes (EPutValues::Overwrite). One that reads back whole
	// stays: values are content-addressed, and another key may have put it again since this read failed - deleting it
	// would fail that key's next read (the check reads and hashes each file once, here).
	if (const auto published = Impl->Published.find(Id); published != Impl->Published.end())
	{
		for (const SDdcValueLocation& location : published->second)
		{
			if (Impl->Desc.Dispatcher != nullptr && Impl->Desc.ChunkSource != nullptr)
			{
				if (const std::optional<uint32> file = Impl->Desc.ChunkSource->FindFileIndex(location.File))
				{
					Impl->Desc.Dispatcher->CloseFile(*file);
				}
			}
			// A file still held (without share-delete) stays; the overwrite replaces it, or the rebuild fails visibly.
			(void)Impl->Desc.Ddc->DeleteValueFileIfDamaged(location);
		}
		Impl->Published.erase(published);
		// O-MC-1's fix A (M9c decision 52): what the read failed on is no longer served, whatever the rebuild ends with - a
		// failed rebuild publishes nothing in its place.
		if (Impl->Desc.ChunkSource != nullptr)
		{
			Impl->Desc.ChunkSource->Forget(Id);
		}
	}
	state.bBypass = true;
	state.Repair = ++Impl->RepairsArmed;
	if (const auto entry = Impl->Entries.find(state.StepText);
		entry != Impl->Entries.end() && entry->second.Key.IsValid())
	{
		state.bDeleteRecord = true;
		state.DeleteBucket = entry->second.Step.Builder;
		if (const std::optional<SRegisteredBuilder> builder = CBuilderRegistry::Get().Find(entry->second.Step.Builder))
		{
			state.DeleteBucket = builder->Builder->GetInfo().Bucket;
		}
		state.DeleteKey = entry->second.Key;
	}
	state.Status = SImpl::EAssetStatus::Unknown;
	Impl->InvalidateJudgements();   // its entry is distrusted now: no step judges it current this pump
	return Impl->Ensure(Id, EBuildPriority::Escalated, EBuildCheck::None);
}

bool CBuildService::GetFailure (SAssetId64 Id, FString& Out) const
{
	if (const auto check = Impl->Checks.find(Id);
		check != Impl->Checks.end() && check->second.bDone && check->second.bFailed)
	{
		Out += check->second.Failure;
		return true;
	}
	const auto state = Impl->Assets.find(Id);
	if (state != Impl->Assets.end() && !state->second.Failure.IsEmpty())
	{
		Out += state->second.Failure;
		return true;
	}
	// An id no Ensure has asked for (its builds so far transient only: an unsaved document nothing loads) answers its latest
	// transient build's failure, until a later one publishes. An asset Ensure decided answers its stored step's only, as
	// before: the manager reads GetFailure on Ready as a failed reload (decision 54), which an unsaved edit's build is not.
	if (const auto transient = Impl->Transients.find(Id);
		state == Impl->Assets.end() && transient != Impl->Transients.end() && !transient->second.Failure.empty())
	{
		Out += SImpl::JoinFailure(transient->second.Failure);
		return true;
	}
	return false;
}

double CBuildService::GetNextDeadline () const
{
	// The scheduler keeps no timers: its steps finish through the pool's completions. Except for the end of a run that no
	// completion tells of: a wait that pumps between our Tick and its sleep would sleep past it (WaitsForUnannouncedEnd).
	constexpr double LookAgainSeconds = 0.05;
	return Impl->Scheduler->WaitsForUnannouncedEnd()
		? platform::TimestampToSeconds(platform::ReadTimestamp()) + LookAgainSeconds
		: -1.0;
}

bool CBuildService::IsIdle () const
{
	return Impl->Scheduler->IsIdle();
}

void CBuildService::DrainChanged (TFunctionRef<void(SAssetId64 Id)> Visit)
{
	Impl->NoteModuleRebuilds();
	Impl->PlanMovedFailuresAnew();
	std::set<SAssetId64> changed;
	changed.swap(Impl->Changed);
	for (const SAssetId64 id : changed)
	{
		Visit(id);
	}
}

bool CBuildService::PumpUntil (TFunctionRef<bool()> Done, double TimeoutSeconds)
{
	frt_assert(Impl->Desc.Pool->IsOwnerThread());
	// The scheduler's own wait: it pumps the pool's completions and ticks.
	return Impl->Scheduler->PumpUntil([this, &Done] ()
	{
		Impl->EndCommitRound();
		return Done();
	}, TimeoutSeconds);
}

EEnsureResult CBuildService::EnsureTranslate (SAssetId64 Record, EBuildPriority Priority)
{
	return Impl->EnsureTranslate(Record, Priority);
}

void CBuildService::SetTranslateReadyHook (TUniqueFunction<void(SAssetId64 Record, EEnsureResult Result)> Hook)
{
	frt_assert(Impl->Desc.Pool->IsOwnerThread());
	Impl->TranslateReadyHook = std::move(Hook);
}

bool CBuildService::IsLabelExportStale (SAssetId64 Record) const
{
	frt_assert(Impl->Desc.Pool->IsOwnerThread());
	const auto exported = Impl->LabelExports.find(Record);
	if (exported == Impl->LabelExports.end())
	{
		return false;
	}
	const CRegistryView& view = Impl->Desc.Registry->Live();
	const std::optional<SRecordId> record = view.Find(Record);
	SAssetData data;
	return !record || !view.GetRecord(*record, data)
		|| !Impl->IsLabelExportCurrent(view, *record, data, exported->second);
}

void CBuildService::ForgetLabelExport (SAssetId64 Record)
{
	frt_assert(Impl->Desc.Pool->IsOwnerThread());
	Impl->LabelExports.erase(Record);
}

std::optional<FString> CBuildService::GetTranslateToolVersion (SAssetId64 Record) const
{
	frt_assert(Impl->Desc.Pool->IsOwnerThread());
	const CRegistryView& view = Impl->Desc.Registry->Live();
	const std::optional<SRecordId> record = view.Find(Record);
	SAssetData data;
	if (!record || !view.GetRecord(*record, data) || data.Id.SubId != 0u)
	{
		return std::nullopt;
	}
	const SImporterDesc* const importer = FindImporter(view.GetImporterName(*record));
	const FString translateBuilder = importer != nullptr ? GetTranslateBuilder(*importer) : FString();
	if (importer == nullptr || GetExternalTool(*importer).IsEmpty() || translateBuilder.IsEmpty())
	{
		return std::nullopt;
	}
	const auto entry =
		Impl->Entries.find(SBuildStepId { data.Id.Guid.ToString(), translateBuilder, FString(), FString() }.ToString());
	if (entry == Impl->Entries.end())
	{
		return std::nullopt;
	}
	const std::optional<std::span<const uint8>> tool = FindKeyBlobRecord(entry->second.KeyBlob, "Tool");
	return tool ? FindKeyRecordString(*tool, "Version") : std::nullopt;
}

EEnsureResult CBuildService::EnsureNow (
	SAssetId64 Id,
	EBuildPriority Priority,
	EBuildCheck Check,
	double TimeoutSeconds)
{
	EEnsureResult result = Ensure(Id, Priority, Check);
	if (result != EEnsureResult::Building)
	{
		return result;
	}
	(void)PumpUntil([&] ()
	{
		result = Ensure(Id, Priority, Check);
		return result != EEnsureResult::Building;
	}, TimeoutSeconds);
	return result;
}

void CBuildService::Quiesce ()
{
	frt_assert(Impl->Desc.Pool->IsOwnerThread());
	if (Impl->bQuiesced)
	{
		return;
	}
	// Gate: no step starts from here. Every request whose step no worker has started - queued, waiting for inputs, or handed to the
	// pool and waiting there for a worker - is cancelled, and a requested step on a worker finishes and commits. A step on a worker
	// that nothing but a cancelled request needs (an input it waited for) goes with that request: its run is cancelled where it is
	// and its result dropped, so no builder works to its end for what nobody will use, and the next start runs it again. In one
	// call that admits nothing: a place that one cancel gave back would go to a step that the next one was about to reach.
	Impl->bQuiesced = true;
	std::vector<uint64> requests;
	for (const auto& [id, state] : Impl->Assets)
	{
		if (state.Status == SImpl::EAssetStatus::Building)
		{
			requests.push_back(state.Request);
		}
	}
	for (const auto& [id, transient] : Impl->Transients)
	{
		if (transient.InFlightRequest != 0u)
		{
			requests.push_back(transient.InFlightRequest);
		}
	}
	// EnsureTranslate's requests (M9c decisions 29 and 30) as well, or the wait below would admit the hosts' pending exports one
	// after another.
	for (const auto& [record, translate] : Impl->TranslateRequests)
	{
		if (translate.Request != 0u)
		{
			requests.push_back(translate.Request);
		}
	}
#if FRT_WITH_DEV_TOOLS
	for (const auto& [ticket, rebuild] : Impl->Rebuilds)
	{
		if (rebuild.Request != 0u)
		{
			requests.push_back(rebuild.Request);
		}
	}
#endif
	(void)Impl->Scheduler->CancelUnstarted(requests);
	// A check commits nothing, so nobody waits for one: it is cancelled on its worker too.
	std::vector<uint64> checks;
	for (const auto& [id, check] : Impl->Checks)
	{
		if (check.Request != 0u && !check.bDone)
		{
			checks.push_back(check.Request);
		}
	}
	Impl->Scheduler->CancelAll(checks);
	for (auto& [id, transient] : Impl->Transients)
	{
		transient.PendingDocument.reset();
	}
	// The requested steps on workers finish (they may run a game builder's code) and commit; their logs' lines are the last. The
	// scheduler counts the runs the cancels above let go of as running until they have returned (BuildScheduler.h, Cancellation),
	// so the window waits for them too, though nothing of them is kept - but for a tool step whose request is in flight (M9c
	// decision 18), which goes on to its end and commits.
	const auto deadline = std::chrono::steady_clock::now()
		+ std::chrono::duration_cast<std::chrono::steady_clock::duration>(
			std::chrono::duration<double>(Impl->QuiesceWindowSeconds));
	(void)PumpUntil(
		[this] () { return Impl->Scheduler->GetStats().Running == 0u && Impl->ToolsInFlight.load() == 0u; },
		Impl->QuiesceWindowSeconds);
	while (Impl->ToolsInFlight.load() != 0u && std::chrono::steady_clock::now() < deadline)
	{
		Impl->Desc.Pool->PumpCompletions();
		Impl->Scheduler->Tick();
		Impl->CommitUpstreamRuns();
		(void)Impl->Desc.Pool->WaitForCompletions(0.05);
	}
	// Decision 18's hard cancel, after the window: no tool request is sent from here on, and one still in flight is aborted
	// (CExternalTools::AbortRunning kills the processes serving a request, with no retry): its Run returns Cancelled, RunTool
	// answers Failed with nothing reported, and the run commits nothing - so an export never holds an exit or a module reload
	// for its ToolTimeoutSec, and WaitForLiveSteps below never waits on one. The gate closes first: a request RunTool (or a
	// start for a hello, EnsureIdentity) was about to make is refused, or is counted in flight here. An abort ends only the Runs
	// blocked when it comes, so it is repeated until no request is counted (AbortToolRequests): one counted but not yet blocked
	// in its Run (between RunTool's gate and the bridge) is caught by a later one, however late it gets there.
	Impl->bToolsAborted.store(true);
	if (Impl->ToolsInFlight.load() != 0u)
	{
		log::Warning(
			log::Assets,
			"build service: {} external tool request(s) still running after the {:.0f} s exit window: aborted",
			Impl->ToolsInFlight.load(), Impl->QuiesceWindowSeconds);
		Impl->AbortToolRequests("their abort", [this]
		{
			Impl->Desc.Pool->PumpCompletions();
			Impl->Scheduler->Tick();
			Impl->CommitUpstreamRuns();
			(void)Impl->Desc.Pool->WaitForCompletions(0.05);
		});
	}
	Impl->Scheduler->Tick();
	// Every step that finished is committed; what is still queued (a request made while quiescing) is cancelled.
	Impl->Scheduler->CancelAll();
	Impl->Scheduler->Tick();
	// A step can still be on a worker: one the wait above gave up on. Its builder sees the cancel and returns, and its E line
	// has to reach the journal before the journal closes: a B line left without one is a crash at the next start.
	Impl->WaitForLiveSteps();
	Impl->CommitUpstreamRuns();   // the last upstream steps' entries go in before the log closes
	if (Impl->bLogsOpen)
	{
		FString error;
		if (!Impl->StateLog.Compact(&error))
		{
			log::Warning(log::Assets, "BuildState.log could not be compacted at exit: {}", error);
		}
		Impl->StateLog.Close();
		Impl->Journal.Close();
		Impl->bLogsOpen = false;
	}
}

bool CBuildService::IsQuiesced () const noexcept
{
	return Impl->bQuiesced;
}

std::optional<std::vector<SDdcValueLocation>> CBuildService::GetLocations (SAssetId64 Id) const
{
	const auto published = Impl->Published.find(Id);
	if (published == Impl->Published.end())
	{
		return std::nullopt;
	}
	return published->second;
}

bool CBuildService::HasBuild (SAssetId64 Id)
{
	const SImpl::SPlanResult plan = Impl->MakePlan(Id, EStepKind::Store);
	return !plan.bNoBuild;
}

std::optional<SBuildStepId> CBuildService::FindStep (SAssetId64 Id) const
{
	const auto state = Impl->Assets.find(Id);
	if (state == Impl->Assets.end() || state->second.StepText.IsEmpty())
	{
		return std::nullopt;
	}
	return state->second.Step;
}

std::vector<SBuildStepProblem> CBuildService::GetProblems () const
{
	std::map<FString, SBuildStepProblem> problems;
	for (const auto& [text, entry] : Impl->Entries)
	{
		if (entry.Status != EBuildStatus::Ok)
		{
			problems[text] = SBuildStepProblem { entry.Step, entry.Status, entry.Diagnostics };
		}
	}
	for (const auto& [text, key] : Impl->Crashed)
	{
		if (std::optional<SBuildStepId> step = SBuildStepId::Parse(text))
		{
			problems[text] = SBuildStepProblem {
				std::move(*step),
				EBuildStatus::Crashed,
				{ FString(kCrashedStepWhy) }
			};
		}
	}
	std::vector<SBuildStepProblem> out;
	for (auto& [text, problem] : problems)
	{
		out.push_back(std::move(problem));
	}
	return out;
}

SBuildServiceCounters CBuildService::GetCounters () const
{
	return Impl->Counters;
}

void CBuildService::ResetCounters ()
{
	Impl->Counters = SBuildServiceCounters {};
}

ETarget CBuildService::GetTarget () const noexcept
{
	return Impl->Desc.Target;
}

bool CBuildService::IsWriter () const noexcept
{
	return Impl->Desc.bWriter;
}

CDerivedDataCache& CBuildService::GetDdc () const noexcept
{
	return *Impl->Desc.Ddc;
}

void CBuildService::SetReadSourceHookForTest (void (*Hook)(const SBuildStepId& Step))
{
	Impl->ReadSourceHook.store(Hook, std::memory_order_release);
}

#if FRT_WITH_DEV_TOOLS
void CBuildService::SetQuiesceWindowForTest (double Seconds)
{
	Impl->QuiesceWindowSeconds = Seconds;
}

void CBuildService::SetToolAbortWarningForTest (double Seconds)
{
	Impl->ToolAbortWarningSeconds = Seconds;
}
#endif


namespace
{
// The crash journal under Root as a process that does not own the mount reads it (decision 54). A B line without its E is a
// crash once the process that wrote it is gone. While the mount's owner is alive (its Owner.lock names a running process),
// a step it began since it started may be in its builder still, so only the steps from before its start count: an
// earlier owner's crashes, which its Open kept. No lock, one that cannot be read, or one whose process is gone: every open
// step is a crash.
std::vector<SCrashedBuildStep> ReadCrashedStepsBesideTheOwner (const std::filesystem::path& Root)
{
	FString ownerStart;
	if (const std::optional<std::vector<uint8>> lock = platform::ReadFileBytes(GetOwnerLockPath(Root), nullptr))
	{
		const FStringView text(reinterpret_cast<const char*>(lock->data()), static_cast<uint32>(lock->size()));
		if (const std::optional<SLockOwner> owner = ParseOwnerLock(text);
			owner && platform::IsProcessAlive(owner->ProcessId))
		{
			ownerStart = owner->StartTime;
		}
	}
	return CBuildJournal::ReadCrashedSteps(GetBuildJournalPath(Root), ownerStart.View());
}
}


std::unique_ptr<CBuildService> CreateBuildService (const SBuildServiceDesc& Desc, FString* OutError)
{
	const auto fail = [OutError] (FStringView Why) -> std::unique_ptr<CBuildService>
	{
		if (OutError != nullptr)
		{
			*OutError = Why;
		}
		return nullptr;
	};
	if (Desc.Ddc == nullptr || !Desc.Ddc->IsOpen())
	{
		return fail("the build service needs an open derived-data cache");
	}
	if (Desc.Registry == nullptr)
	{
		return fail("the build service needs the asset registry");
	}
	if (Desc.Pool == nullptr || !Desc.Pool->IsOwnerThread())
	{
		return fail("the build service needs a worker pool, made on its owner thread");
	}
	if (static_cast<uint32>(Desc.Target) >= TargetCount)
	{
		return fail("the build service's target is unknown");
	}

	auto impl = std::make_unique<CBuildService::SImpl>();
	impl->Desc = Desc;
	CBuildService::SImpl* const self = impl.get();
	SBuildSchedulerDesc schedulerDesc;
	schedulerDesc.MaxInFlight = Desc.MaxInFlight;
	schedulerDesc.CommitOrder = Desc.CommitOrder;
	impl->Scheduler = std::make_unique<CBuildScheduler>(
		*Desc.Pool, [self] (FStringView Key) { return self->Resolve(Key); }, schedulerDesc);
	impl->Scheduler->SetModuleBarrierHook([self] (platform::EModuleReleasePhase Phase)
	{
		self->OnModuleBarrier(Phase);
	});

	// BuildState and the crash journal: the owner's are opened for appending, anyone else's read once (decision 36).
	if (!Desc.StateRoot.empty())
	{
		const uint64 start = platform::ReadTimestamp();
		const std::filesystem::path statePath = GetBuildStatePath(Desc.StateRoot);
		const std::filesystem::path journalPath = GetBuildJournalPath(Desc.StateRoot);
		const auto keep = [self] (const SBuildStateEntry& Entry)
		{
			const FString stepText = Entry.Step.ToString();
			self->Entries[stepText] = Entry;
			if (Entry.Status == EBuildStatus::Failed)
			{
				self->FailedSteps.insert(stepText);
			}
		};
		if (Desc.bWriter)
		{
			FString error;
			if (!impl->StateLog.Open(statePath, &error) || !impl->Journal.Open(journalPath, &error))
			{
				return fail(FString::Format(
					"the build state of {} cannot be opened: {}", FString::FromPath(Desc.StateRoot), error).View());
			}
			impl->bLogsOpen = true;
			// With their KeyBlobs, from the read that loads the index: a settings-bearing step's fast path keys with one and
			// reads nothing on the main thread (decision 25).
			impl->StateLog.ForEachStep(keep, EBuildStateRead::WithKeyBlob);
			for (SCrashedBuildStep& crashed : impl->Journal.GetCrashedStepKeys())
			{
				impl->Crashed[crashed.Step.ToString()] = crashed.StaticKey;
			}
		}
		else
		{
			// With their KeyBlobs, from the same read: a settings-bearing step's fast path keys with one (decision 25).
			(void)CBuildStateLog::ReadEntries(statePath, keep, nullptr, EBuildStateRead::WithKeyBlob);
			for (SCrashedBuildStep& crashed : ReadCrashedStepsBesideTheOwner(Desc.StateRoot))
			{
				impl->Crashed[crashed.Step.ToString()] = crashed.StaticKey;
			}
		}
		log::Verbose(
			log::Assets, "build service: {} steps and {} crashed steps of {} read in {:.1f} ms ({})",
			impl->Entries.size(), impl->Crashed.size(), FString::FromPath(Desc.StateRoot),
			platform::TimestampToMilliseconds(platform::ReadTimestamp() - start), Desc.bWriter ? "owner" : "read-only");
	}
	return std::unique_ptr<CBuildService>(new CBuildService(std::move(impl)));
}

bool FindTranslateKeyVersion (FStringView TranslateBuilder, SBuilderKeyVersion& Out, FString* OutError)
{
	// A row of the table: the builders' own lookup, the source guard's local-only rule included (GetBuilderKeyVersion asserts
	// on a name the table lacks, so the row is found first).
	if (FindBuilder(TranslateBuilder) != nullptr)
	{
		Out = GetBuilderKeyVersion(TranslateBuilder);
		return true;
	}
#if FRT_WITH_DEV_TOOLS
	if (FindTranslateRowForTest(TranslateBuilder, Out))
	{
		return true;
	}
#endif
	Out = SBuilderKeyVersion {};
	if (OutError != nullptr)
	{
		*OutError = FString::Format(
			"BUILD003 error: no Assets/BuilderVersions.inl row names the Translate step '{}', so its outputs "
			"cannot be keyed: add the row (FRT.bat assets newguid, check-builders --update)",
			TranslateBuilder);
	}
	return false;
}

std::vector<SBuildStepProblem> ReadBuildStepProblems (const std::filesystem::path& Root)
{
	std::map<FString, SBuildStepProblem> problems;
	(void)CBuildStateLog::ReadEntries(GetBuildStatePath(Root), [&problems] (const SBuildStateEntry& Entry)
	{
		if (Entry.Status != EBuildStatus::Ok)
		{
			problems[Entry.Step.ToString()] = SBuildStepProblem { Entry.Step, Entry.Status, Entry.Diagnostics };
		}
	});
	for (SCrashedBuildStep& crashed : ReadCrashedStepsBesideTheOwner(Root))
	{
		problems[crashed.Step.ToString()] = SBuildStepProblem {
			crashed.Step,
			EBuildStatus::Crashed,
			{ FString(kCrashedStepWhy) }
		};
	}
	std::vector<SBuildStepProblem> out;
	for (auto& [text, problem] : problems)
	{
		out.push_back(std::move(problem));
	}
	return out;
}
}
