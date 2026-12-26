#pragma once

#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/MountPaths.h"
#include "Containers/String.h"
#include "Functional/FunctionRef.h"
#include "Hash/StableHash.h"
#include "Platform/BlockingFileReader.h"
#include "Platform/FileSystem.h"


/**
 * Per-project build state (design §3.3, §7.4 "BuildState storage", §7.9): what the last build of
 * every step was, so that a warm start verifies steps locally - recompute the StaticKey, compare the
 * recorded inputs' hashes - without touching the derived-data cache, and so that a step that crashed
 * its process is not run again blindly.
 *
 * Both files live in the project's Local/Assets/ and belong to the process that owns the project
 * (Owner.lock, §5.9): one writer, so neither needs a lock across processes. Both can be deleted at
 * any time: losing BuildState.log costs key recomputation and DDC lookups, never a rebuild; losing
 * BuildJournal.log forgets which steps crashed.
 */
namespace frt::assets
{
inline constexpr FStringLiteral BuildStateFileName = "BuildState.log";
inline constexpr FStringLiteral BuildJournalFileName = "BuildJournal.log";

// <MountRoot>/Local/Assets/BuildState.log and <MountRoot>/Local/Assets/BuildJournal.log
// (GetMountAssetsLocalDir).
[[nodiscard]] FRT_CORE_API std::filesystem::path GetBuildStatePath (const std::filesystem::path& MountRoot);
[[nodiscard]] FRT_CORE_API std::filesystem::path GetBuildJournalPath (const std::filesystem::path& MountRoot);


// How a step's last build ended. Crashed: it took its process down (the journal saw it begin and
// never end); it is skipped with an error until the user retries or its source changes.
enum class EBuildStatus : uint8
{
	Ok = 0,
	Failed = 1,
	Crashed = 2,
};

// "Ok", "Failed", "Crashed".
[[nodiscard]] FRT_CORE_API FStringLiteral GetBuildStatusName (EBuildStatus Status) noexcept;
[[nodiscard]] FRT_CORE_API std::optional<EBuildStatus> ParseBuildStatus (FStringView Name) noexcept;


/**
 * Which step: one per asset, builder, sub-asset label and value of the builder's Target key field
 * (§7.13) - one for a data asset whatever the target, one per RHI for a texture. Asset is the asset's
 * id as text; Label is empty for the main asset, Target empty for builders without a target facet.
 *
 * Text form (the journal's <step> token): the four fields joined by '|', each with '%', '|', spaces,
 * control characters and DEL written as %XX (uppercase hex) - one token without spaces.
 */
struct SBuildStepId
{
	FString Asset;
	FString Builder;
	FString Label;
	FString Target;

	[[nodiscard]] FRT_CORE_API FString ToString () const;
	// The text form back; nullopt unless it has exactly four fields and valid escapes.
	[[nodiscard]] FRT_CORE_API static std::optional<SBuildStepId> Parse (FStringView Text);

	[[nodiscard]] bool operator== (const SBuildStepId&) const = default;
};


/**
 * The source file a step's StaticKey was computed from, as the registry stats it (M6): its content hash and size (the
 * key's Source record) and the stat it was hashed at. The registry hashes lazily (§5.4), so a warm start that finds the
 * file's size, write time and identity unchanged takes Hash from here and recomputes the StaticKey on the main thread
 * with no I/O (decision 36). All zero: the step read no source.
 */
struct SBuildSourceStamp
{
	hash::SContentHash Hash;
	uint64 Size = 0u;
	int64 LastWriteTime = 0;
	platform::SFileIdentity Identity;

	[[nodiscard]] bool operator== (const SBuildSourceStamp& Other) const noexcept
	{
		return Hash == Other.Hash && Size == Other.Size && LastWriteTime == Other.LastWriteTime
			&& std::memcmp(Identity.Bytes, Other.Identity.Bytes, sizeof(Identity.Bytes)) == 0;
	}
};


/**
 * The stat a File input (IBuildContext::ReadInputFile, M9a decision 12) was hashed at: its size, write time and identity,
 * taken before and after the read and equal both times. The registry hashes lazily and never a file that has no record
 * (a glTF's .bin), so the main thread judges such an input unchanged while the registry's stat of the file is still this one,
 * as it judges the source by SBuildSourceStamp.
 */
struct SBuildFileStamp
{
	FString Name;   // the input's mount path (SDdcInput::Name)
	uint64 Size = 0u;
	int64 LastWriteTime = 0;
	platform::SFileIdentity Identity;

	[[nodiscard]] bool operator== (const SBuildFileStamp& Other) const noexcept
	{
		return Name == Other.Name && Size == Other.Size && LastWriteTime == Other.LastWriteTime
			&& std::memcmp(Identity.Bytes, Other.Identity.Bytes, sizeof(Identity.Bytes)) == 0;
	}
};


/**
 * A step's last build. KeyBlob is the canonical KeyBlob it was keyed by (Assets/KeyWriter.h): kept so a rebuild can say
 * which field changed (§7.4 "Rebuild reasons"); StaticKey = MakeStaticKey(KeyBlob). Inputs are its discovered inputs,
 * Key its DDC key (CDerivedDataCache::ComputeKey). Diagnostics are the step's problems as text lines until structured
 * diagnostics are stored per step.
 *
 * M6 (decision 36): Locations are where the Key's values lie in the DDC, in chunk order (Values[0] the Header), which the
 * build service publishes into the stage's CDdcChunkSource without parsing a record; Source is the stamp of the source
 * the StaticKey was computed from. A Failed step (decision 54) records the StaticKey it failed under with the last good
 * Key and Locations (none when it never built), so the last good output stays in service and an unchanged StaticKey is
 * not built again until a Retry.
 *
 * M8 (decision 25): AnalyzeStamp is the record's AnalyzeStamp (ImporterTable.h MakeAnalyzeStamp) the step was built for,
 * 0 when unknown. For an importer whose settings are all Analyze-relevant (SSettingsSchema::bAllAnalyzeRelevant) it is the
 * stamp of the settings the step resolved and keyed, so a record whose stamp still equals it has those settings: the
 * build service's fast path then recomputes the StaticKey with this KeyBlob's Settings record instead of reading the
 * file's meta and rules on a worker.
 *
 * M9a (decision 12), both optional (empty: unknown, as in an entry an earlier host wrote): ValueNames are the names of the
 * values Locations name, in their order - recorded for a Translate step, whose values have no fixed first name (a builder's
 * first value is always "Header") - so the main thread finds the output hash an Upstream input recorded by its value's name;
 * FileStamps are the stats its File inputs were hashed at (SBuildFileStamp), sorted by name, recorded for a Translate step
 * only (its companions: every other step's record ends at AnalyzeStamp, as an M8 host writes it).
 */
struct SBuildStateEntry
{
	SBuildStepId Step;
	hash::SContentHash StaticKey;
	std::vector<uint8> KeyBlob;
	std::vector<SDdcInput> Inputs;
	hash::SContentHash Key;
	EBuildStatus Status = EBuildStatus::Ok;
	std::vector<FString> Diagnostics;
	std::vector<SDdcValueLocation> Locations;
	SBuildSourceStamp Source;
	uint64 AnalyzeStamp = 0u;
	std::vector<FString> ValueNames;
	std::vector<SBuildFileStamp> FileStamps;
};


// Whether Find reads the step's KeyBlob too (a second record): only a rebuild-reason report needs it. ForEachStep and
// ReadEntries take it from the read they make anyway (the build service's settings fast path, M8 decision 25).
enum class EBuildStateRead : uint8
{
	WithoutKeyBlob,
	WithKeyBlob,
};


struct SBuildStateLogStats
{
	uint64 FileBytes = 0u;
	uint32 Steps = 0u;          // distinct steps with a valid record
	uint32 KeyBlobs = 0u;       // distinct KeyBlobs
	uint32 Records = 0u;        // valid records in the file, superseded ones included
	uint32 BadRanges = 0u;      // torn or corrupt stretches the index load skipped
	uint64 DeadBytes = 0u;      // what Compact would drop: superseded records, unused blobs, bad ranges
	double IndexLoadMs = 0.0;   // the last index load
};


/**
 * Local/Assets/BuildState.log: an append-only log of the latest build of each step.
 *
 * Every record is framed and checksummed:
 *
 *   File   = "FRTBSLG3", Record*
 *   Record = FE 42 53 A7 (magic), u32 PayloadSize, u8 Kind, Payload, u64 XXH3_64 of (PayloadSize, Kind, Payload)
 *   Kind 1 (step)    = Str Asset, Str Builder, Str Label, Str Target, Hash StaticKey, Hash Key, u8 Status,
 *                      varint InputCount, (Str Kind, Str Name, Hash, varint Size) * InputCount,
 *                      varint DiagnosticCount, Str * DiagnosticCount,
 *                      varint LocationCount, (Str File, varint Offset, varint StoredSize, varint RawSize, u8 Codec,
 *                      Hash RawHash) * LocationCount,
 *                      Hash SourceHash, varint SourceSize, u64 SourceLastWriteTime, 24 bytes SourceIdentity,
 *                      u64 AnalyzeStamp,
 *                      then (M9a, decision 12; written only when either list is not empty, so every other record ends at
 *                      AnalyzeStamp as before) varint ValueNameCount, Str * ValueNameCount,
 *                      varint FileStampCount, (Str Name, varint Size, u64 LastWriteTime, 24 bytes Identity) * FileStampCount,
 *                      then whatever a later revision appends (skipped)
 *   Kind 2 (KeyBlob) = Hash StaticKey, the KeyBlob's bytes (the rest of the payload)
 *
 * The header's last character is the format version: 2 (M6, decision 36) added the locations and the source stamp, 3 (M8,
 * decision 25) the AnalyzeStamp, which needed a version of its own because a version-2 reader refuses any byte after the
 * source stamp (an M6 or M7 host starts a version-3 log anew, and its ddc gc keeps none of the values one names). A
 * version-2 log is still read - its step records end at the source stamp and read with AnalyzeStamp 0 (unknown) - so
 * ReadKeys (ddc gc's pins), ReadEntries (read-only runs, the failed-step listings) and Open see an M6 or M7 host's log;
 * Open rewrites it in version 3 with every step's latest record kept, so the first start of a version-3 host sends only
 * the steps whose fast path needs the stamp (an importer whose settings are all Analyze-relevant) to a worker once. A log
 * of another version is started anew, like any foreign file (no host appended to BuildState.log before M6). From version
 * 3 a step record may grow at its end: a reader takes the fields it knows and skips the rest, so a field appended after
 * AnalyzeStamp needs no version of its own - provided it is optional. A host that does not know the field writes the
 * step's record without it whenever it records that step again (a worker's state hit that refreshes a stamp, a rebuild,
 * a failure), so the revision that adds it reads a record without it as the field's default, never as damage. Compact
 * keeps the field: it copies each latest record whole. M9a's ValueNames and FileStamps are the first such fields: an M8 host
 * reads past them, and a record whose lists do not parse reads with both empty. A field a later revision appends goes after
 * them, and a record that has it then writes the two lists too, empty or not.
 *
 * (integers little-endian, varint unsigned LEB128, Str = varint length + UTF-8, Hash = 20 bytes).
 * KeyBlobs are stored once per distinct blob - most steps share builder, version and settings blocks
 * - and a step record names its blob by StaticKey, which is the blob's BLAKE3 derivation: the side
 * table is the index of blob records by StaticKey.
 *
 * The index (a 128-bit hash of the step -> offset of its latest record, StaticKey -> offset of its
 * blob) is built lazily, on the first Find or Append, from one sequential read of the log that
 * checks every record: Find reads its records on demand, ForEachStep decodes every latest record from that read (or one
 * of its own). A record that fails its checksum, a torn tail, or garbage
 * of any kind is skipped by searching for the next magic number, so a bad record is a miss - the
 * step's previous record, or nothing - never a hit. Budgets (§7.4), measured by Core-Test in
 * optimized builds: index load <= 50 ms at 100k records, Append <= 20 us.
 *
 * Compact rewrites the log atomically with only each step's latest record and the blobs they name
 * (on exit or idle). Thread-safe (one mutex); std containers only.
 */
class FRT_CORE_API CBuildStateLog
{
public:
	CBuildStateLog () = default;
	~CBuildStateLog ();

	CBuildStateLog (const CBuildStateLog&) = delete;
	CBuildStateLog& operator= (const CBuildStateLog&) = delete;

	// Opens or creates the log at File (and its directory). A log of format version 2 is rewritten in
	// this version with every step's latest record kept, each with AnalyzeStamp 0; any other file that is
	// not a build state log of this format is started anew: it is rebuildable. The index is not loaded yet.
	bool Open (const std::filesystem::path& File, FString* OutError = nullptr);
	void Close ();
	[[nodiscard]] bool IsOpen () const;
	[[nodiscard]] std::filesystem::path GetPath () const;

	// Appends Entry as the step's latest record (and its KeyBlob, if this blob is new to the log),
	// in one write. With a KeyBlob, the recorded StaticKey is MakeStaticKey(KeyBlob); without one,
	// Entry.StaticKey as given. A record holds at most 16 MiB, the most a reader accepts: diagnostics
	// beyond that are cut (the first lines kept whole, then one line saying how many were left out);
	// a KeyBlob or discovered inputs beyond it are refused (false, nothing written).
	bool Append (const SBuildStateEntry& Entry, FString* OutError = nullptr);

	// The step's latest valid record; nullopt when there is none (a miss).
	[[nodiscard]] std::optional<SBuildStateEntry> Find (
		const SBuildStepId& Step,
		EBuildStateRead Read = EBuildStateRead::WithoutKeyBlob);
	// A KeyBlob by its StaticKey, if the log holds it.
	[[nodiscard]] std::optional<std::vector<uint8>> FindKeyBlob (const hash::SContentHash& StaticKey);

	// Every step's latest record, in byte order of the step's fields, decoded from one read of the file. WithKeyBlob also
	// gives each entry the KeyBlob it names from that read (none when the log no longer holds it): the owner's build
	// service keeps them, so its fast path keys a settings-bearing step with no read of the log (M8 decision 25).
	void ForEachStep (
		TFunctionRef<void(const SBuildStateEntry&)> Visit,
		EBuildStateRead Read = EBuildStateRead::WithoutKeyBlob);
	// The DDC keys of every step's latest record: what garbage collection must not evict (§7.4).
	[[nodiscard]] std::vector<hash::SContentHash> CollectKeys ();
	// CollectKeys of the log at File, read once and never opened for writing: for another mount's log,
	// which its owner process may be appending to (ddc gc keeps what every known project's log names,
	// a version-2 log's too). A file that is missing or not a log of this format or version 2 is left
	// as it is - nullopt, OutError saying why - where Open would start it anew.
	[[nodiscard]] static std::optional<std::vector<hash::SContentHash>> ReadKeys (
		const std::filesystem::path& File,
		FString* OutError = nullptr);
	// Every step's latest record of the log at File, in byte order of the step's fields, read once and never opened for
	// writing: a read-only or guest run's view of the owner's log (M6). WithKeyBlob also gives each entry the KeyBlob it
	// names, from the same read (the build service's fast path keys a settings-bearing step with it, M8 decision 25); an
	// entry whose blob the log no longer holds gets none. A version-2 log's entries have AnalyzeStamp 0. False, OutError
	// saying why, for a file that is missing or not a log of this format or version 2 (nothing visited).
	static bool ReadEntries (
		const std::filesystem::path& File,
		TFunctionRef<void(const SBuildStateEntry&)> Visit,
		FString* OutError = nullptr,
		EBuildStateRead Read = EBuildStateRead::WithoutKeyBlob);

	// Rewrites the log with only the latest record of each step and the KeyBlobs those name.
	bool Compact (FString* OutError = nullptr);

	// Builds the index now instead of on first use; false if the log cannot be read.
	bool LoadIndex (FString* OutError = nullptr);
	[[nodiscard]] SBuildStateLogStats GetStats ();

private:
	struct SLocation
	{
		uint64 Offset = 0u;   // of the record's magic
		uint32 Size = 0u;     // the whole record, framing included
	};


	// 128 bits of XXH3 of the step's fields as a record encodes them (four length-prefixed strings):
	// no allocation per step, so 100k of them index in a few milliseconds. A record found by it is
	// compared field by field with the step asked for, so even a collision is a miss, never a hit.
	struct SStepHash
	{
		uint64 Low = 0u;
		uint64 High = 0u;

		[[nodiscard]] bool operator== (const SStepHash&) const = default;
	};


	struct SStepHashHasher
	{
		size_t operator() (const SStepHash& Hash) const noexcept { return static_cast<size_t>(Hash.Low); }
	};


	mutable std::mutex Mutex;
	std::filesystem::path Path;
	platform::CAppendFile Writer;
	platform::CBlockingFileReader Reader;
	bool bIndexLoaded = false;
	uint64 FileSize = 0u;                                              // where the next record lands (this process is the only writer)
	std::unordered_map<SStepHash, SLocation, SStepHashHasher> Steps;   // step -> its latest record
	std::unordered_map<hash::SContentHash, SLocation, hash::SContentHashHasher> KeyBlobs;
	SBuildStateLogStats Stats;

	[[nodiscard]] static SStepHash HashStep (std::span<const uint8> StepKey) noexcept;
	// Loads the index unless it is loaded; OutBytes, when given, gets the whole file from the same read (or a read of its
	// own when the index was loaded already).
	bool LoadIndexLocked (FString* OutError, std::vector<uint8>* OutBytes = nullptr);
	// Indexes the records of Bytes (the whole file).
	void IndexBytes (std::span<const uint8> Bytes);
	// The payload of the record at Location, re-checked; nullopt if it no longer checks out.
	std::optional<std::vector<uint8>> ReadRecordLocked (const SLocation& Location, uint8 ExpectedKind);
	std::optional<SBuildStateEntry> FindLocked (const SBuildStepId& Step, EBuildStateRead Read);
	// Every step's latest record the index names in Bytes (the whole file, of format Version), decoded, with its KeyBlob
	// when Read asks for it, in byte order of the step's fields.
	[[nodiscard]] std::vector<SBuildStateEntry> DecodeLatestSteps (
		std::span<const uint8> Bytes,
		uint8 Version,
		EBuildStateRead Read) const;
	// A log of this version holding only the latest record of each step the index names in Old (the whole file, of format
	// Version: this one, or 2 for Open's rewrite) and the KeyBlobs those name, in byte order of the step's fields, each
	// blob just before the first step naming it; OutSteps: how many steps it holds.
	[[nodiscard]] std::vector<uint8> CompactBytes (
		std::span<const uint8> Old,
		uint8 Version,
		uint32* OutSteps = nullptr) const;
	bool OpenHandlesLocked (FString* OutError);
};


/**
 * Local/Assets/BuildJournal.log, the crash journal (§7.9): "B <step> <time> [<statickey>]" is appended
 * before a step runs and "E <step> <result>" after it, so a step that takes the process down leaves a B
 * without an E. Open reports every such step as crashed and keeps it so - across restarts too - until
 * EndStep or Retry clears it: a crashing importer cannot crash-loop the editor.
 *
 * Lines are text: <step> is SBuildStepId's text form, <time> UTC as 2026-10-24T12:34:56Z, <statickey>
 * (M6, decision 54) the 40 hex digits of the StaticKey the step ran under - the build service refuses a
 * crashed step only while its StaticKey is unchanged, so a source change builds it again -, <result> a
 * status name or "Retry". A last line without its line break (torn by the crash) is ignored. Open
 * rewrites the file with only the still-open B lines, so it never grows past the steps in flight.
 * Appends reach the OS before the step runs, so they survive the process dying (not a power loss,
 * which the journal does not need to survive). Thread-safe: steps begin and end on worker threads.
 * Only the Owner.lock owner opens it; a read-only run reads the crashed steps with ReadCrashedSteps,
 * which writes nothing, and keeps its own pairs in memory (the build service). While the owner is alive,
 * a B line it wrote since it started has no E yet because its builder is still running, not because it
 * crashed: such a reader leaves those out (ReadCrashedSteps' BegunBefore).
 */
// A step the journal saw begin and never end, with the StaticKey it began under (nullopt: a B line without one).
struct SCrashedBuildStep
{
	SBuildStepId Step;
	std::optional<hash::SContentHash> StaticKey;
};


class FRT_CORE_API CBuildJournal
{
public:
	CBuildJournal () = default;
	~CBuildJournal ();

	CBuildJournal (const CBuildJournal&) = delete;
	CBuildJournal& operator= (const CBuildJournal&) = delete;

	// Reads the journal (creating it if missing), finds the crashed steps and rewrites it with only
	// their B lines.
	bool Open (const std::filesystem::path& File, FString* OutError = nullptr);
	void Close ();
	[[nodiscard]] bool IsOpen () const;

	// The steps that began and never ended, in byte order of their text form.
	[[nodiscard]] std::vector<SBuildStepId> GetCrashedSteps () const;
	// The same with the StaticKey each began under.
	[[nodiscard]] std::vector<SCrashedBuildStep> GetCrashedStepKeys () const;
	[[nodiscard]] bool IsCrashed (const SBuildStepId& Step) const;
	// The crashed steps of the journal at File, read without rewriting it or opening it for writing (a read-only run),
	// in byte order of their text form; empty for a missing file. With BegunBefore, a UTC time as the B lines write it
	// ("2026-10-24T12:34:56Z"), only the steps whose B line is older: one that began at or after it may still be running in
	// a writer that is alive (the build service passes its Owner.lock holder's start). A B line without a time is older.
	[[nodiscard]] static std::vector<SCrashedBuildStep> ReadCrashedSteps (
		const std::filesystem::path& File,
		FStringView BegunBefore = {});

	// StaticKey, when given, is written into the B line (see the class comment).
	bool BeginStep (
		const SBuildStepId& Step,
		FString* OutError = nullptr,
		const hash::SContentHash* StaticKey = nullptr);
	// Clears the step's crashed state too (it ran to its end).
	bool EndStep (const SBuildStepId& Step, EBuildStatus Result, FString* OutError = nullptr);
	// The user's Retry: the step is no longer crashed.
	bool Retry (const SBuildStepId& Step, FString* OutError = nullptr);

private:
	mutable std::mutex Mutex;
	std::filesystem::path Path;
	platform::CAppendFile Writer;
	std::vector<FString> Crashed;                                 // text forms, sorted
	std::vector<std::optional<hash::SContentHash>> CrashedKeys;   // Crashed's StaticKeys, in its order

	bool AppendLineLocked (FStringView Line, FString* OutError);
	void ClearCrashedLocked (const FString& StepText);
};
}
