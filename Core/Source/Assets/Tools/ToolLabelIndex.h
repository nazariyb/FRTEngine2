#pragma once

#include <optional>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/BuildState.h"
#include "Containers/String.h"
#include "Hash/StableHash.h"
#include "Platform/FileSystem.h"


/**
 * The label index (design §7.12 "Analyze is a lookup, not a run"; M9c decisions 28 and 29): what the last export of a
 * tool-backed source (a .blend) said about its sub-assets, kept in the DDC so that Analyze, which never starts the tool,
 * can name them. A local-only DDC record keyed by the source's stat - the tree cache's precedent for a non-content key in
 * the Intermediate bucket (Pipeline/TreeCache.h, MakeCsvTreeKey) - so Analyze never hashes the source; a changed file always
 * misses.
 *
 * - The key (MakeToolLabelKey): the importer's AnalyzeVersion, its Translate row's version, the tool script's hash, the
 *   settings' AnalyzeHash, the source's mount path (case-folded) and its identity, size and last write time. No tool version
 *   (decision 29): labels are a property of the file's content under the settings, nearly never of the tool's version, and a
 *   key without it lets a machine without the tool still name the file's sub-assets; after a tool update the next export
 *   rewrites the record under the same key. The mount path (the cross-piece review's labels-1), as the Translate key's Path
 *   term: the tool resolves the file's relative references (Blender's "//" paths) against its folder and the record holds
 *   the inputs as it resolved them, so a moved or renamed source - the same identity and stat at another path - misses and
 *   is exported again rather than given labels that name inputs beside its old path.
 * - The record: bucket Intermediate, builder "frt.tool-labels", one value "Labels" holding the Labels value of the tool's
 *   Translate step (JSON lines, decision 27) followed by a trailer with the stamps (SBuildFileStamp) of the step's
 *   Build:File inputs, which Analyze checks against the disk ("verify locally"). Written with bDeterministic false: it is
 *   machine-local by construction, since its key holds a file identity.
 * - Writer: the build service, when it commits a Translate step whose importer names an ExternalTool, whoever asked for
 *   the step (decision 29). Reader: the tool importer's Analyze, through SAnalyzeContext::TreeCache->GetStore(); with no
 *   store every lookup misses. Garbage collection may evict a record (BuildState does not name it): the next Analyze misses
 *   and the export's next commit writes it again.
 *
 * The value's layout (little-endian): Labels bytes, then for each stamp u32 NameBytes, the name (UTF-8, its mount path),
 * u64 Size, i64 LastWriteTime, the 24 identity bytes; then u32 StampBytes (the stamps' bytes), u32 StampCount and the 4
 * bytes "FRTL". A value that does not parse so is a miss. Thread-safe as the DDC is (any thread).
 */
namespace frt::assets
{
class CDerivedDataCache;
struct SBuilderKeyVersion;

// The record's builder name (SDdcRecord::Builder) in bucket Intermediate, and its one value's name.
inline constexpr FStringLiteral ToolLabelsBuilderName = "frt.tool-labels";
inline constexpr FStringLiteral ToolLabelsValueName = "Labels";

// What the index holds for one export: the Translate step's Labels value (JSON lines) and its Build:File inputs' stamps.
struct SToolLabelRecord
{
	std::vector<uint8> Labels;
	std::vector<SBuildFileStamp> Inputs;

	[[nodiscard]] bool operator== (const SToolLabelRecord&) const = default;
};

/**
 * The record key of a source's labels: AnalyzeVersion is the importer's, TranslateVersion its Translate row's
 * (FindTranslateKeyVersion: the committed GUID, and a local-only builder's discriminator), ScriptHash the tool script's
 * (SToolIdentity::ScriptHash), AnalyzeHash the resolved settings' own (SResolvedSettings::AnalyzeHash as the rules resolve
 * it, without the folder's analyze filter hash the record's stamp folds in: the Types filter and Validation act on Analyze's
 * result, never on the labels, so an edit of either keeps the key), FileMountPath the
 * source's mount path (written case-folded), and Identity, Size and LastWriteTime the source's stat (platform::SFileStat).
 * Any change of one is another key.
 */
[[nodiscard]] FRT_CORE_API hash::SContentHash MakeToolLabelKey (const SGuid& AnalyzeVersion, const SBuilderKeyVersion& TranslateVersion,
	const hash::SContentHash& ScriptHash, uint64 AnalyzeHash, FStringView FileMountPath, const platform::SFileIdentity& Identity, uint64 Size,
	int64 LastWriteTime);
// The key of an empty FileMountPath: the form before the path term, which no writer or reader of the index uses.
[[nodiscard]] inline hash::SContentHash MakeToolLabelKey (const SGuid& AnalyzeVersion, const SBuilderKeyVersion& TranslateVersion,
	const hash::SContentHash& ScriptHash, uint64 AnalyzeHash, const platform::SFileIdentity& Identity, uint64 Size, int64 LastWriteTime)
{
	return MakeToolLabelKey(AnalyzeVersion, TranslateVersion, ScriptHash, AnalyzeHash, FStringView(), Identity, Size, LastWriteTime);
}

// The record of Key, into Out (replaced); false on a miss - no store (Ddc not open), no record, or one that does not parse.
// A corrupt record file is deleted on the way, as every DDC read deletes one: the cache's own repair.
[[nodiscard]] FRT_CORE_API bool ReadToolLabels (const CDerivedDataCache& Ddc, const hash::SContentHash& Key, SToolLabelRecord& Out);
// Stores Record under Key (bDeterministic false); false, with the reason, when the store is not open or the write failed.
FRT_CORE_API bool WriteToolLabels (CDerivedDataCache& Ddc, const hash::SContentHash& Key, const SToolLabelRecord& Record, FString* OutError = nullptr);

// The value's bytes for Record, and their parse (false for bytes that are not such a value): the codec ReadToolLabels and
// WriteToolLabels use, for tests.
[[nodiscard]] FRT_CORE_API std::vector<uint8> EncodeToolLabelRecord (const SToolLabelRecord& Record);
[[nodiscard]] FRT_CORE_API bool DecodeToolLabelRecord (std::span<const uint8> Bytes, SToolLabelRecord& Out);
}
