#pragma once

#include <optional>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Meta/MetaTypes.h"
#include "Containers/String.h"
#include "Hash/StableHash.h"


/**
 * The `.meta` file's bytes <-> SAssetMeta (design §3.2). A pure function of bytes in both directions: no file is touched
 * here, because the callers differ in how they must read and write. The registry reads on a worker with
 * platform::ReadFileChunksStable (Changed means retry, as Analyze does), and only the asset writer ever writes.
 *
 * ParseMeta takes the file's **raw bytes**, never what a text reader made of them: ReadFileText converts UTF-16 and strips
 * a BOM, which would hide exactly what META005 and VCS001 are about, and would hash different bytes than the file holds.
 *
 * What it reports, with Subject and File left for the caller to fill (like ParseYaml; Line and Column count in the file):
 * - **META004** (error), with State Broken: the bytes are not valid UTF-8, a merge conflict's markers, two `Guid:` lines at
 *   the top level, a YAML error, or a required or known key that does not hold what §3.2 says. A file this build cannot
 *   read in full is never rewritten: rewriting would drop whatever it failed to understand. So a wrong type in a single
 *   optional key breaks the meta instead of dropping the key. SalvagedGuids holds what each top-level `Guid:` line says, by
 *   a scan of the lines that needs no parser, so identity survives (the lifecycle's "keep A, alias B").
 * - **VCS001** (error) when the bytes hold a CRLF, whatever else they hold.
 * - **META005** (warning) with State Ok and bCanonical false: the file reads, and the next write would change its bytes.
 * - An unknown key: a warning with Code 0 (§13.4 names none) and FieldPath set; the key stays in UnknownKeys and is written
 *   back after the known ones. `$note`, which §3.7 tells authors to annotate with, is kept the same way and not reported.
 *   A FormatVersion newer than this build's (SupportedMetaFormatVersion) is a warning too, and bNewerFormat: the file is
 *   read for its identity and kept as it is. It raises no META005, since its canonical form is its own format's, and
 *   EmitMeta refuses it, so no writer of this build (resave, a dedupe, keep-alias, a move's FormerPaths) rewrites it.
 * Callers keep what their context raises: gathering takes META004 and VCS001, `validate` adds META005 (§13.4 "Runs").
 *
 * EmitMeta writes the §3.2 layout through the canonical emitter (Reflect/CanonicalEmitter.h): the fixed top-level order
 * of MetaTopLevelKeys, then unknown keys in file order (`$`-keys too, so FormatVersion is always first); sorted, unique
 * labels; a GUID as 32 lowercase hex, however it was spelled when read; `SettingsVersion` only with `Settings`. Settings, Targets and SubAssets keep their keys in the
 * order read, in canonical style: their declared order arrives with reflection (M5), when something first writes them.
 * An absent key stays absent, since a present key is an override (§3.2). Re-emitting a canonical file reproduces its
 * bytes: bCanonical is that comparison.
 *
 * A key that holds nothing (`Labels:`, `Cook: ~`) reads as absent and goes on the next write, as an empty `Labels: []` does.
 *
 * Safe on a worker.
 */
namespace frt::assets
{
// The meta layout this build reads in full and writes. A newer one is read, never written (bNewerFormat).
inline constexpr uint32 SupportedMetaFormatVersion = 1u;

/**
 * The first line of Text that git wrote into it when a merge found two versions of a place, from 1; 0: there is none. Who tells
 * of a file that does not parse asks this first: each of the two sides may be right, and what the parser says is about neither.
 */
[[nodiscard]] FRT_CORE_API uint32 FindConflictLine (FStringView Text) noexcept;
// "has merge conflicts (line 12)"
[[nodiscard]] FRT_CORE_API FString DescribeConflict (uint32 Line);

// Whether A and B say the same but for who the asset is and where it was, which a move of it writes: the Guid, Aliases,
// FormerPaths and FormerNames.
[[nodiscard]] FRT_CORE_API bool HasSameSettings (const SAssetMeta& A, const SAssetMeta& B);
// Makes Meta say what From says, but for those same keys, which stay Meta's own.
FRT_CORE_API void TakeSettings (SAssetMeta& Meta, SAssetMeta From);
// What META002 says of a meta whose file Source is gone while Asset has its GUID (a rename that is not committed, and git wrote
// the meta of the old place again). bSameSettings: HasSameSettings of the two; nullopt: nobody has compared them.
[[nodiscard]] FRT_CORE_API FString DescribeMovedOrphan (
	FStringView Source,
	FStringView Asset,
	std::optional<bool> bSameSettings);

// Replaces Out with what Bytes hold. Never fails as a call: a bad file is State Broken and says why.
FRT_CORE_API void ParseMeta (FStringView Bytes, SMetaParseResult& Out);

/**
 * Meta's canonical bytes into Out (replacing it). False with Out empty, and the reason in OutError, when it cannot be
 * written: an invalid Guid, Alias or RebuildNonce, a FormatVersion of 0 or past SupportedMetaFormatVersion, a Settings, Targets or SubAssets that is not a
 * map, an unknown key that repeats a known one, or anything the emitter refuses (invalid UTF-8).
 */
[[nodiscard]] FRT_CORE_API bool EmitMeta (const SAssetMeta& Meta, FString& Out, SDiagnostic* OutError = nullptr);

// FILES' MetaHash and the check of a METAS copy: of the file's raw bytes, so that a hand-edited meta's copy verifies and
// restores byte for byte (§4.6). The caller stores 0 for no file at all.
[[nodiscard]] inline uint64 HashMetaBytes (FStringView Bytes) noexcept
{
	return hash::Xxh3_64(Bytes);
}
}
