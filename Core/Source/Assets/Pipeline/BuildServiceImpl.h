#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/BuildScheduler.h"
#include "Assets/BuildState.h"
#include "Assets/BuilderGuard.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Pipeline/BuilderRegistry.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Targets.h"
#include "Assets/Tools/ExternalTool.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Tools/ToolLabelIndex.h"
#include "Containers/String.h"
#include "Functional/UniqueFunction.h"
#include "Hash/StableHash.h"
#include "Log/Log.h"
#include "Platform/FileSystem.h"
#include "Platform/ModuleImage.h"
#include "Platform/ModuleRelease.h"
#include "Reflect/TypeRegistry.h"


/**
 * The build service's insides, shared by its translation units and by nothing else:
 * - BuildService.cpp: a step on its worker (the build context, CStepRunner), what the main thread judges, requests and
 *   commits, and CBuildService's own functions;
 * - BuildServicePlan.cpp: what a step's key is made of (MakeKeyBlob) and the plan of an asset's step and of a record's
 *   Translate step (MakePlan, MakeTranslatePlan);
 * - BuildServiceTransient.cpp: the builds of unsaved documents (RunTransient, GetTransientStatus);
 * - BuildServiceEditor.cpp (dev only): what the editor asks for (Rebuild, GetBuildProblems, ReconfigureTool).
 */
namespace frt::assets
{
class CMountTable;
class CRulesEngine;


namespace build_service
{
// ---------------- Names and keys ----------------

FString ToHex64 (uint64 Value);

// The scheduler's step keys: "A:<id64>" builds and stores an asset's step (an upstream need names the same key), "D:<id64>"
// is its determinism check, "R:<ticket>:<key>" a Rebuild of the step <key>, "T:<id64>:<revision>" a transient build,
// "I:<id64>" the Translate step of the record Id64 names (M9a decision 12; needed by the record's steps through
// GetIntermediate, never requested on its own), and "D:I:<id64>" that Translate step's determinism check (needed by the
// determinism checks of the record's steps).
FString MakeStoreKey (SAssetId64 Id);

FString MakeTranslateKey (SAssetId64 RecordId);

FString MakeTransientKey (SAssetId64 Id, uint64 Revision);

// The asset or the record that a MakeStoreKey or a MakeTranslateKey names; nullopt for any other key.
std::optional<SAssetId64> ParseStoreKey (FStringView Key);

std::optional<SAssetId64> ParseTranslateKey (FStringView Key);

// Either of the two keys, in a text for a person.
inline constexpr uint32 kStepKeyLength = 18u;

// Whether one is at the byte At of Text, which may be inside another character.
bool HasStepKey (FStringView Text, uint32 At);

// Those that Text names, in their order.
std::vector<FString> FindStepKeys (FStringView Text);

// The scheduler's line for a step that failed because the step Key did.
FString DescribeFailedInput (FStringView Key);


/**
 * What an "Upstream" input names: "<id64>/<value>", an asset's step's value (GetUpstream), or "I:<id64>/<value>", the value
 * of the Translate step of the record Id names (GetIntermediate, M9a decision 12). Value views the input's name.
 */
struct SUpstreamInputName
{
	SAssetId64 Id;
	bool bTranslate = false;
	FStringView Value;

	[[nodiscard]] FString GetSchedulerKey () const { return bTranslate ? MakeTranslateKey(Id) : MakeStoreKey(Id); }
};


// nullopt for a Name that no "Upstream" input has.
std::optional<SUpstreamInputName> ParseUpstreamInputName (FStringView Name);

// What the lists of problems say of a step that crashed its process.
inline constexpr FStringLiteral kCrashedStepWhy =
	"it crashed its process when it last ran; skipped until it is retried or its source changes";


// What a tool step's KeyBlob holds of its tool (decision 23, MakeKeyBlob): the code list's name and the identity it keys with.
struct SToolKey
{
	FStringView Name;
	const SToolIdentity* Identity = nullptr;
};


// How long a hard cancel of the tool requests (M9c decision 18: Quiesce's, a module barrier's) aborts one that is still
// counted in flight before an error says so; it goes on aborting until none is (CBuildService::SImpl::AbortToolRequests). An
// aborted Run returns at once, so only a request that does not end at its abort is still counted then.
// SetToolAbortWarningForTest.
constexpr double kDefaultToolAbortWarningSeconds = 5.0;

bool HasAllIdentity (const platform::SFileIdentity& A, const platform::SFileIdentity& B) noexcept;


// A source file's row in the registry, as far as a change of it goes (a save through WriteFileAtomic replaces the file:
// another identity and write time). The content hash is left out: the registry may hash a file lazily, later.
struct SSourceFileStamp
{
	uint64 Size = 0u;
	int64 MTime = 0;
	platform::SFileIdentity Identity;

	[[nodiscard]] bool operator== (const SSourceFileStamp& Other) const noexcept
	{
		return Size == Other.Size && MTime == Other.MTime && HasAllIdentity(Identity, Other.Identity);
	}
};


// A type a document's step is keyed by: its name, its schema record and what a build reads of it besides (HashReadRules).
struct SKeySchema
{
	FString Name;
	reflect::SSchemaRecord Record;
	hash::SContentHash ReadRules;
};


// An unsaved document's transient build in service (RunTransient), over its file as the registry had it then, and the
// schema records its blocks were built for (its plan's SKeyParts::Schema).
struct SUnsavedPublication
{
	FString FileMountPath;
	SSourceFileStamp Stamp;
	std::vector<SKeySchema> Schema;
	bool bRowType = false;   // Schema holds a table's row type (rows decoded in place are checked against its LayoutHash)
};


// What a step's key is made of besides its source, captured on the main thread (plain values: the plan travels to a worker).
struct SKeyParts
{
	FString Builder;           // a Translate step's: its TranslateBuilder
	bool bTranslate = false;   // a Translate step (M9a decision 12): keyed by FindTranslateKeyVersion, settings generically
	EBuilderOrigin Origin = EBuilderOrigin::Core;
	SGuid ModuleVersion;              // a module builder's own version
	platform::SCodeStamp CodeStamp;   // a module builder's module (decision 55)
	ETargetFacet Facet = ETargetFacet::None;
	FString TargetRhi;
	FString TargetName;
	FString Label;
	FString Path;                     // a Translate step's: its source's mount path (see MakeKeyBlob)
	SAssetId64 DeclaredRecord;        // the step's record, when its key may have to tell it from another (see MakeKeyBlob)
	bool bSelfRelative = false;       // a document's or a table's: its output tells its own asset from others, so its key always does
	std::vector<SKeySchema> Schema;   // documents: the record's type, a table's row type
};


/**
 * A value of the record's Translate step that a step of the record keys by output hash (§7.4 "Declared": a static
 * upstream, M9a decision 12): its name and its raw hash and size. Taken when the step is keyed - on its worker from the
 * Translate step's DDC record (CStepRunner::ReadDeclared), on the main thread from its current BuildState entry
 * (DeclaredFromEntry) - so it is no part of the plan.
 */
struct SDeclaredValue
{
	FString Name;
	hash::SContentHash Hash;
	uint64 Size = 0u;
};


// ---------------- A step's key ----------------

/**
 * The bytes of the KeyBlob's root field Name when it is a record (a nested Record's encoding: its field count, then its
 * fields), as a view into Blob; nullopt when Blob has no such record or does not parse. The one reader of a KeyBlob's
 * fields outside Assets/KeyWriter.*, which every builder row hashes (M8 decision 47), with FindKeyRecordString below for a
 * field of the record it finds: the fast path takes a recorded entry's "Settings" record with it (decision 25), MakeKeyBlob
 * finds where that record goes, and the cook report reads the "Tool" record's version (M9c decision 41).
 */
std::optional<std::span<const uint8>> FindKeyBlobRecord (std::span<const uint8> Blob, FStringView Name);

// The text of the Str field Name in a record FindKeyBlobRecord gave (its field count, then its fields); nullopt when the
// record has no such field or does not parse (CBuildService::GetTranslateToolVersion's "Version", M9c decision 41).
std::optional<FString> FindKeyRecordString (std::span<const uint8> Record, FStringView Name);

// The rebuild nonce that a KeyBlob holds (MakeKeyBlob's RebuildNonce); nullopt when it holds none.
std::optional<SGuid> FindKeyBlobNonce (std::span<const uint8> Blob);

/**
 * The KeyBlob of a step (BuildService.h): the builder's header (Core: its BuilderVersions.inl row and the source guard; a
 * module's: its own version and its module's CodeStamp as a local-only discriminator; a Translate step: its TranslateBuilder
 * through FindTranslateKeyVersion, M9a decision 12), the declared facet's part of the target, the builder's settings (a
 * Translate step's: WriteResolvedSettings; Builder is null for one), the source, the label and the schema. OutVersion: what
 * Core builders key with (bLocalOnly: never shared). nullopt, with the reason, when the writer refused a field or a
 * Translate step's name has no version (BUILD003).
 *
 * RecordedSettings (M8 decision 25): a recorded KeyBlob's "Settings" record (FindKeyBlobRecord) takes the place of the
 * builder's WriteKeySettings. A record is self-delimiting and canonical (its fields sorted when it was written), so the
 * blob is byte for byte the one WriteKeySettings would give for the settings that record was written from.
 *
 * Declared (M9a decision 12; §7.4 "Declared ... StaticUpstreams"): for a step of a record with a Translate step, which keys
 * no source, the Translate step's values it reads (IsDeclaredValue: the cross-piece review's texture-2) by output hash, as
 * "Declared" { "Translate:<value>": { Hash, Size } }. So the step's StaticKey follows the content it is fed by, and a
 * source edit that leaves those bytes as they were leaves it as it was (early cutoff). The steps of two models differ in
 * it - each its own DDC manifest, not one per builder and label that every model with default settings would share, with
 * only 4 input sets kept, each naming its own record's Translate step as the Upstream input it was judged by - through the
 * intermediate, which names its model; a step that keys no "Intermediate" (an embedded image's Texture step, `image:<x>`,
 * which reads its `Image:<x>` alone; a layered image's steps, whose Translate writes `Image` alone) has its record's id64
 * in the record instead, as "Record" (Parts.DeclaredRecord; the XF3 review's plan lens 1), so the same image in two
 * records - a kit's shared atlas, a library's material composed into each .blend that links it, a copied .kra - keeps a
 * manifest per record rather than evicting the other's input sets from one.
 * A data asset's and a table's step has its record there always (Parts.bSelfRelative), a `.frt` one's alone in it, for two
 * reasons. Its output says which asset it is: an import of the asset itself is written self-relative (CImportTable,
 * Builders/DataAssetBuilder.h), so of a file and its copy, both referring to the first, only the first's holds its own import.
 * And byte-identical CSVs translate to one intermediate, so without it their tables would share one manifest. A record
 * given another GUID builds once more for it: §7.4 keeps an asset's GUID out of the keys that can do without.
 *
 * Path (a Translate step's; S1 amendment, I9's finding B1; M9c's G fix pass): the mount path of its source. What a
 * Translate step reads and probes is named relative to its source's folder (a glTF's buffers and images), and Model.Gltf's
 * intermediate stores the probed textures' mount paths (decisions 13, 15), so its output follows its folder; since M9c
 * (decision 47, FRMI v2) an embedded image's slot names the model's own mount path, so it follows its file's name too.
 * Without the folder two byte-identical sources in two folders shared one StaticKey, and the DDC's manifest, which judges
 * each recorded input by its mount path (the first folder's buffer, unchanged), served the first's intermediate to the
 * second; with the folder alone two byte-identical .glb files in one folder (a copy beside its original) did, and a file
 * renamed in its folder kept the intermediate naming its old name, its materials then naming the other file's embedded
 * images or none. A path in a KeyBlob, against §7.4's "Never in a key: paths", for the reason Label is in one: content of
 * the step, not identity; the companions' content would not do, as the stored mount paths differ between files that are
 * byte-identical. A mount path is the same on every machine and checkout ("/Engine", "/Project" or "/Plugin.<Name>", then
 * the on-disk spelling EnumerateDirectory gives, '/' separated: RegistryTypes.h), never a disk path; a source renamed or
 * moved translates again once.
 *
 * Tool (a Translate step whose importer names an external tool; M9c decision 23): after the settings record, "Tool" { Name,
 * Version, Host, ScriptHash, BridgeVersion } - the code list's name, the identity's version string (decision 16), the host
 * platform (GetTargetDesc(GetCurrentTarget()).Platform: the tool's output is not proven identical across operating systems),
 * the export script's hash and the bridge's constant. So the key moves with the tool's version, its script or the bridge's
 * command line, environment and protocol, and never with the executable's path, the export directory or the process count.
 * Not in the row's GUID: the tool's version changes per machine at run time (§7.3).
 *
 * RebuildNonce: the `RebuildNonce` of the file's meta ("Rebuild every time"), a discriminator of the keys of all the file's
 * steps, its Translate step's too. So a new one builds each of them once more, without a change in what is built, and undoing
 * it finds the output of before. Without one the key has the bytes it always had.
 */
std::optional<std::vector<uint8>> MakeKeyBlob (
	const SKeyParts& Parts,
	const IAssetBuilder* Builder,
	const SResolvedSettings& Settings,
	const hash::SContentHash* SourceHash,
	uint64 SourceSize,
	SBuilderKeyVersion& OutVersion,
	FString* OutError,
	std::optional<std::span<const uint8>> RecordedSettings = std::nullopt,
	std::span<const SDeclaredValue> Declared = {},
	const SToolKey* Tool = nullptr,
	const std::optional<SGuid>& RebuildNonce = std::nullopt);

/**
 * What a build reads of Type that the cook hashes of its schema record leave out, because no cooked stream holds it: the
 * former names of the fields and of the enum entries below it, through which a file written before a rename is read
 * (FindSerializedField, FindEnumEntry), and which fields a table's payload lists by value (meta::RuntimeIndex). So a former
 * name added beside a field that already has its new name builds again what was built, or failed, without it. EditorOnly
 * fields are left out with what only they reach, as the cook SchemaHash leaves them out: a build strips them, and Release
 * compiles them out, so every configuration gives one hash - which the record's GatherHash, though it covers all of this,
 * does not. Zero for a type with none of it, and then no part of a key or an input.
 */
hash::SContentHash HashReadRules (const reflect::CTypeRegistry& Types, const reflect::STypeInfo& Type);

// The bound, finalized type named TypeName; null when there is none.
const reflect::STypeInfo* FindBoundType (FStringView TypeName);

// Whether an unsaved build's blocks still decode with the types of now, as far as the decoders check them: each type bound
// with the cook SchemaHash it was built for (DataAssetType's CheckDataHeader, DataTableType's Decode), and a table's row
// type with its LayoutHash too (POD rows decode in place). False once a module reload changed one of those or left the type
// unbound (decision 24 rebuilds it). A data asset's payload names no layout and no decoder reads the DefaultsHash, so a
// reload that changed only those leaves it in service (decision 25) until the dirty-documents hook's build of the edit lands.
bool StillDecodes (const SUnsavedPublication& Unsaved);


// A stored upstream output a step could not read: the record its summary names is gone or does not parse, or one of its
// value files fails its raw hash (the DDC deleted what was damaged). bTranslate: the Translate step of the record Id (an
// intermediate GetIntermediate read, M9a decision 12), else the step of the asset Id.
struct SDamagedUpstream
{
	SAssetId64 Id;
	FString Bucket;
	hash::SContentHash Key;
	bool bTranslate = false;
};


/**
 * The stored upstream outputs steps found unreadable (M8 decision 2). DDC files are written without a flush, so after a
 * power loss an upstream's BuildState entry can stay current while its record or a value came back zero-filled or torn;
 * the upstream's state hit hands its summary on without reading either, so only the step that reads them finds out.
 * Steps add on their workers; the build service takes them on the owner thread and gives each upstream decision 36's
 * rebuild (CBuildService::SImpl::ApplyUpstreamRepairs).
 */
class CDamagedUpstreams
{
public:
	void Add (SDamagedUpstream Upstream)
	{
		const std::lock_guard lock(Mutex);
		Items.push_back(std::move(Upstream));
	}

	[[nodiscard]] std::vector<SDamagedUpstream> Take ()
	{
		const std::lock_guard lock(Mutex);
		return std::exchange(Items, std::vector<SDamagedUpstream>());
	}

private:
	std::mutex Mutex;
	std::vector<SDamagedUpstream> Items;
};


// ---------------- Plans and outcomes ----------------

enum class EStepKind : uint8
{
	Store,       // built into the DDC and BuildState
	Transient,   // built in memory only
	Check,       // a determinism check: built twice, compared, nothing written
};

class CUpstreamCommits;


// Everything a step needs, captured on the main thread: plain values and pointers to what outlives the service's steps.
struct SStepPlan
{
	EStepKind Kind = EStepKind::Store;
	FString SchedulerKey;
	SBuildStepId Step;
	FString StepText;
	SAssetId64 Id;                      // the (sub)asset; a Translate step's: its record's
	SBuildAssetInfo Asset;              // MountPath views AssetMountPath
	FString AssetMountPath;             // "/Project/Data/X.frt" or "file#label"
	FString FileMountPath;              // the source file
	std::filesystem::path SourcePath;   // absolute; empty for a transient tree
	platform::SFileIdentity FileIdentity;
	uint64 FileSize = 0u;
	int64 FileTime = 0;
	reflect::TypeId RecordType = reflect::InvalidTypeId;
	const IAssetBuilder* Builder = nullptr;   // null for a Translate step
	// M9a (decision 12): a Translate step's importer, whose Translate runs in place of a builder; null for a builder's step.
	const IAssetImporter* Translator = nullptr;
	// M9c (decisions 17, 22-24): the external tool a Translate step's importer runs (GetExternalTool), empty for every other
	// step - a tool step's key holds the tool's identity, it is admitted through the tool's class, and RunTool answers it -
	// and the service's count of tool requests in flight and hard-cancel gate (CBuildService::Quiesce, decision 18), and its
	// hold of tool requests while a module barrier runs (log decision 32).
	FString ToolName;
	std::atomic<uint32>* ToolsInFlight = nullptr;
	std::atomic<bool>* ToolsAborted = nullptr;   // NOLINT(naming): a legacy name, which waits for the rename pass
	std::atomic<bool>* ToolsHeld = nullptr;      // NOLINT(naming): a legacy name, which waits for the rename pass
	SAssetBuilderInfo BuilderInfo;               // a Translate step's: Facet None, Store, deterministic (no name: BuilderName)
	FString BuilderName;                         // the builder's name, or the Translate step's TranslateBuilder
	SKeyParts KeyParts;
	FString Bucket;
	SAssetId64 RecordId;   // the asset record (SubId 0) of the file the (sub)asset belongs to
	// "I:<record id64>": the record's Translate step, which GetIntermediate needs, and its BuildState step's text; both empty
	// when its importer has none.
	FString TranslateKey;
	FString TranslateStepText;
	// The source enters the key (its Source record) and is read before the step runs. False for a step of a record with a
	// Translate step: it is fed by the intermediate (§7.4), whose values it keys instead (MakeKeyBlob's Declared), and reads
	// its source, if at all, as a recorded File input.
	bool bKeySource = true;
	// Resolved only as another step's upstream (M9a decision 12): its run hands its outcome to UpstreamCommits, so the owner
	// commits its BuildState entry as a requested step's.
	bool bCommitAsUpstream = false;
	CUpstreamCommits* UpstreamCommits = nullptr;
	bool bImporterHasSettings = false;
	// M8 decision 25: every setting of the importer is Analyze-relevant (SSettingsSchema::bAllAnalyzeRelevant), so the
	// record's AnalyzeStamp - its value when planned - says whether its resolved settings changed. ImporterName is the
	// record's importer's: the worker stamps the settings it resolves (with that importer's AnalyzeVersion) only when the
	// rules still give the file that importer.
	bool bAllAnalyzeRelevant = false;
	uint64 AnalyzeStamp = 0u;
	FString ImporterName;
	// The entry was built for the record's stamp but its KeyBlob is gone (FindRecordedSettings): a worker's state hit
	// records the entry again with the blob it keyed, so the next start takes the fast path.
	bool bRecordKeyBlob = false;
	const CRulesEngine* Rules = nullptr;
	const CMountTable* Mounts = nullptr;
	std::shared_ptr<const CRegistryView> View;
	// The registry's revision when it was planned (its Live reads and View): its scheduler step's stamp (BuildScheduler.h,
	// Stamps), so no request or need planned at a later revision takes this step's result once it finished, and a commit
	// resting on it is decided as of it (MarkCommitted).
	uint64 Stamp = 0u;
	bool bScanComplete = true;   // the registry's initial scan had ended: an id View lacks is absent, not unknown yet
	CDerivedDataCache* Ddc = nullptr;
	CAssetHeap* Heap = nullptr;
	CBuildJournal* Journal = nullptr;                // the owner's, else null
	CDamagedUpstreams* DamagedUpstreams = nullptr;   // the service's: where GetUpstream reports an unreadable upstream output
	std::optional<SBuildStateEntry> Previous;
	uint64 ToolSettings = 0u;     // a Translate step's: the service's ToolSettingsGiven
	bool bRetry = false;          // a Retry cleared the step: a recorded failure builds again
	bool bRebuild = false;        // a Rebuild's: a current output is no answer, it is what the new build is compared with
	bool bBypass = false;         // decision 36's rebuild: neither BuildState nor the DDC is trusted
	bool bDeleteRecord = false;   // ... and what of the record is damaged goes first (DeleteRecordIfDamaged)
	FString DeleteBucket;
	hash::SContentHash DeleteKey;
	uint64 Repair = 0u;   // ... and which one it is (SAssetState::Repair): its upstream commit ends no later one
	bool bCrashed = false;
	std::optional<hash::SContentHash> CrashedKey;
	FString CrashedWhy;   // a tool step's crash this session (M9c decision 18): what its refusal says again
	float VerifyPercent = 0.0f;
	std::shared_ptr<const DocumentSnapshot_D> TransientDocument;
	uint64 Revision = 0u;
	std::atomic<void (*)(const SBuildStepId&)>* ReadSourceHook = nullptr;
};


// A step's result, written by its run on a worker and read by the commit on the owner thread.
struct SStepOutcome
{
	bool bSucceeded = false;
	bool bCrashRefused = false;
	bool bBuilt = false;
	uint32 BuildCount = 0u;
	bool bStateHit = false;
	bool bDdcHit = false;
	bool bVerified = false;         // -Ddc:Verify, or a Rebuild, compared a fresh build with the stored values ...
	bool bVerifyMismatch = false;   // ... and they differ: BUILD002, in Mismatch
	FString Mismatch;
	bool bIdentical = false;          // a Rebuild's: the new values are the stored ones
	double BuildMilliseconds = 0.0;   // in the builder, or in the importer's Translate
	bool bDeterminismMismatch = false;
	bool bTransient = false;   // built in memory (also a Store step whose record could not be deleted)
	bool bRestarted = false;   // the last run returned NeedInputs (a failure after it is the scheduler's)
	// A failure BuildState may keep under the StaticKey (decision 54): the builder's, judged by its recorded inputs. Not a
	// DDC write or read-back failure, nor an input lost outside the inputs (a record gone): the next Ensure tries again.
	bool bRecordFailure = true;
	uint32 JournalLines = 0u;              // BuildJournal.log lines this run wrote
	SBuildStateEntry Entry;                // StaticKey, KeyBlob, Inputs, Key, Locations, Source, Status, Diagnostics
	std::vector<SAssetHeapBlock> Blocks;   // transient outputs, in chunk order
	// The stored upstream outputs this run found unreadable (GetUpstream; also in the service's CDamagedUpstreams, which any
	// failed commit may take first): its failure is one a repair mends (Resolve's SBuildStepResult::bRepairable), so every
	// request that failed on this step runs again for them (CommitStore, M8 decision 2).
	std::vector<SDamagedUpstream> DamagedUpstreams;
	// M9c, a tool step's (decisions 16, 18, 29): the identity its key holds; its request ended two processes (the session's
	// Crashed entry, with ToolCrash's lines) or a hard cancel ended it (nothing is committed); and, once it succeeded, the
	// label index's record and its key, written when it commits (CommitUpstreamRuns).
	std::optional<SToolIdentity> KeyedTool;
	bool bToolCrashed = false;
	FString ToolCrash;
	bool bToolAborted = false;
	std::optional<std::pair<hash::SContentHash, SToolLabelRecord>> Labels;
	std::optional<platform::SFileStat> LabelSource;   // with Labels: the source's stat their key holds
};


struct SStepRun
{
	SStepPlan Plan;
	SStepOutcome Outcome;
	// Owner thread: its upstream commit appended its BuildState entry, so a request that joined it appends nothing more.
	bool bEntryCommitted = false;
};


// What a run of a step resolved only as another's upstream ended with (M9a decision 12), copied on its worker when it ends
// (a later run of the same step resets SStepRun::Outcome): what its commit on the owner thread needs.
struct SUpstreamCommit
{
	std::shared_ptr<SStepRun> Run;
	std::vector<FString> Needed;   // the run ended only to wait for these steps, and nothing below is set
	SBuildStateEntry Entry;
	uint32 BuildCount = 0u;
	uint32 JournalLines = 0u;
	bool bSucceeded = false;
	bool bStateHit = false;
	bool bTransient = false;
	bool bRestarted = false;
	bool bRecordFailure = true;
	bool bCrashRefused = false;
	bool bRepairable = false;       // it failed on a stored upstream output it could not read (its result's)
	bool bVerified = false;         // -Ddc:Verify, or a Rebuild, rebuilt its hit ...
	bool bVerifyMismatch = false;   // ... and the values differed (BUILD002, in Mismatch)
	FString Mismatch;
	bool bDeterminismMismatch = false;   // a determinism check's two builds differed ("D:I:")
	// The scheduler cancelled it (its run may have gone on to its end: Translate polls no cancel): its result is discarded,
	// as a cancelled request's is (CommitStore), and only the Translate runs it made are counted - but a tool step that ran
	// to its end and succeeded commits (M9c decision 18: its output is valid for its key, and its export cost a tool run).
	bool bCancelled = false;
	std::vector<FString> Diagnostics;   // the run's result's
	// M9c, a tool step's: SStepOutcome's.
	bool bToolCrashed = false;
	FString ToolCrash;
	bool bToolAborted = false;
	std::optional<std::pair<hash::SContentHash, SToolLabelRecord>> Labels;
	std::optional<platform::SFileStat> LabelSource;
};


/**
 * The ended runs of steps resolved only as another's upstream (a Translate step, a `base:`): their workers add them as they
 * end - before the scheduler hears of it, so before any step that needs one runs again or fails on it - and the build
 * service takes them on the owner thread and commits each (CBuildService::SImpl::CommitUpstreamRuns). So does a run that needs
 * inputs, to say which.
 */
class CUpstreamCommits
{
public:
	void Add (SUpstreamCommit Commit)
	{
		const std::lock_guard lock(Mutex);
		Items.push_back(std::move(Commit));
	}

	[[nodiscard]] std::vector<SUpstreamCommit> Take ()
	{
		const std::lock_guard lock(Mutex);
		return std::exchange(Items, std::vector<SUpstreamCommit>());
	}

private:
	std::mutex Mutex;
	std::vector<SUpstreamCommit> Items;
};
}


// Only the service's own files include this header, and all of them speak of what is in build_service.
using namespace build_service;


// ---------------- The service ----------------


struct CBuildService::SImpl
{
	// Where an asset's build stands, for Ensure.
	enum class EAssetStatus : uint8
	{
		Unknown,    // not ensured yet, or its state was dropped (a source change, a retry, a cancelled step)
		Building,   // a step is requested
		Ready,      // published, as of ReadyRevision
		Failed,     // no output to publish, as of ReadyRevision
	};


	struct SAssetState
	{
		EAssetStatus Status = EAssetStatus::Unknown;
		uint64 Request = 0u;   // the scheduler request while Building
		FString StepText;
		SBuildStepId Step;
		uint64 RegistryRevision = 0u;           // the registry's revision Ready or Failed was decided at
		uint64 BuilderRevision = 0u;            // the builder registry's
		uint64 RequestRegistryRevision = 0u;    // the registry's revision its step was planned and requested at (MarkCommitted)
		uint64 RequestBuilderRevision = 0u;     // the builder registry's
		uint64 RequestOutputsReplaced = 0u;     // the service's OutputsReplaced
		std::shared_ptr<SStepRun> RequestRun;   // the run its open request rides (RequestStep): what its commit reads
		// Decision 55: the module builder its latest plan keyed with (empty for a Core builder's), its version and its
		// module's CodeStamp then; NoteModuleRebuilds compares them with the builder registered now.
		FString ModuleBuilder;
		SGuid ModuleVersion;
		platform::SCodeStamp ModuleCodeStamp;
		FString Failure;       // why it failed (also beside a Ready last good output)
		bool bRetry = false;   // a Retry cleared it: the next plan builds a recorded failure again
		// Decision 36's rebuild, armed: every plan of the step is made with it - without trusting BuildState or the DDC - until
		// a run planned with it has committed that built, or failed for a reason of its own (EndRepair: CommitStore,
		// CommitUpstreamRuns). A run that is cancelled, or that built nothing because a step it needs failed or an upstream of its
		// own was damaged, leaves it armed, also when the asset's own request settles on that failure: BuildState's entry still
		// names the output the read failed on. Repair says which one it is (RepairsArmed when it was armed).
		bool bBypass = false;
		bool bDeleteRecord = false;
		FString DeleteBucket;
		hash::SContentHash DeleteKey;
		uint64 Repair = 0u;
		// The request while Building: its priority. One that fails because its step, or a step that one needed at any depth,
		// could not read a stored upstream output runs its step again, at most kMaxUpstreamRepairRetries times in a row (M8
		// decision 2).
		EBuildPriority RequestPriority = EBuildPriority::Visible;
		uint32 RepairRetries = 0u;
	};


	// How often in a row a request runs its step again because of an unreadable upstream output: one per level of a base
	// chain whose values a power loss damaged at once.
	static constexpr uint32 kMaxUpstreamRepairRetries = 3u;


	// What a failed build has to say, one step's part of it: the build's own, or that of a step it failed on.
	struct FailurePart_D
	{
		FString Step;   // by scheduler key; empty: the build's own
		std::vector<FString> Lines;

		[[nodiscard]] bool operator== (const FailurePart_D&) const = default;
	};


	// What a failed build may have failed on besides its own document: once one of these moved, it may build.
	struct Surroundings_D
	{
		uint64 RegistryRevision = 0u;
		uint64 BuilderRevision = 0u;
		uint64 ToolGeneration = 0u;
		uint64 BuildsMended = 0u;

		[[nodiscard]] bool operator== (const Surroundings_D&) const = default;
	};


	struct STransientState
	{
		uint64 InFlightRevision = 0u;   // 0: none in flight
		uint64 InFlightRequest = 0u;
		uint64 PublishedRevision = 0u;
		std::shared_ptr<const DocumentSnapshot_D> PendingDocument;
		uint64 PendingRevision = 0u;
		std::vector<FailurePart_D> Failure;   // the latest build's failure (DescribeFailure), until a later one publishes
		uint64 FailedRevision = 0u;           // the revision Failure is about
		// That revision, to build again (BuildFailedEditsAgain); null once a newer one was given, or it is no edit any more.
		std::shared_ptr<const DocumentSnapshot_D> FailedDocument;
		Surroundings_D Surroundings;   // when the latest build was planned
		uint64 NewestRevision = 0u;    // the newest one given to RunTransient
		FString FileMountPath;         // the document's file, as the latest build was planned over it; empty: not known
		SSourceFileStamp Stamp;
	};


	struct SCheckState
	{
		uint64 Request = 0u;
		bool bDone = false;
		bool bFailed = false;
		FString Failure;
		// The request while it runs: its priority. A check that fails because of an unreadable upstream output is requested
		// again, at most kMaxUpstreamRepairRetries times in a row, as a Store step's request is (EnsureCheck).
		EBuildPriority RequestPriority = EBuildPriority::Visible;
		uint32 RepairRetries = 0u;
	};


	SBuildServiceDesc Desc;
	std::unique_ptr<CBuildScheduler> Scheduler;
	CBuildStateLog StateLog;
	CBuildJournal Journal;
	bool bLogsOpen = false;                                         // the owner's logs are open for appending (until Quiesce closes them)
	bool bQuiesced = false;                                         // the gate: no step starts (Quiesce's first act); finished ones still commit
	std::map<FString, SBuildStateEntry> Entries;                    // by step text: the latest of each step, the log's and this run's
	std::map<FString, std::optional<hash::SContentHash>> Crashed;   // by step text
	std::map<SAssetId64, SAssetState> Assets;
	std::map<SAssetId64, STransientState> Transients;
	std::map<SAssetId64, SCheckState> Checks;
	std::map<FString, std::shared_ptr<SStepRun>> Pending;             // plans made for a key, taken by the resolver
	std::map<FString, std::shared_ptr<SStepRun>> Runs;                // every live step this service made, by key
	std::map<SAssetId64, std::vector<SDdcValueLocation>> Published;   // stored outputs in the chunk source
	std::map<SAssetId64, SUnsavedPublication> Unsaved;                // unsaved documents' transient builds in it
	std::set<SAssetId64> Changed;
	CDamagedUpstreams DamagedUpstreams;   // reported by steps (GetUpstream), taken by ApplyUpstreamRepairs
	uint64 RepairsArmed = 0u;             // decision 36's rebuilds armed so far: the last one's number (SAssetState::Repair)
	uint64 OutputsReplaced = 0u;          // the outputs that a Rebuild gave other bytes so far (ReplaceOutput)
	// Moves when a step that had failed builds, when a Retry asks one again and when an output is replaced - never when a step
	// fails, so what builds again because it moved (BuildFailedEditsAgain) comes to an end.
	uint64 BuildsMended = 0u;
	// Upstreams (scheduler keys, "A:" and "I:") whose repair was armed while a step of theirs planned without it still
	// answered their key: DetachStaleUpstreams.
	std::set<FString> StaleUpstreams;

	/**
	 * Where a Retry of a record's steps stands for the record's Translate step (STranslateState::Retry): None; Armed - a Retry
	 * came (CBuildService::Retry, with any of the record's steps) and no Translate plan took it yet; Running - a Translate
	 * plan took it (Resolve's "I:" branch) and none of the record's Translate runs has committed since; Succeeded or Failed -
	 * how the latest of the record's Translate runs committed since one took it ended (CommitUpstreamRuns; a cancelled one
	 * changes nothing). Every Translate plan carries the Retry while it is Armed or Running. A Translate run needs no input -
	 * GetUpstream and GetIntermediate refuse a Translate step (BUILD001), and CStepRunner::Build fails one that returns
	 * NeedInputs anyway - so every one that is not cancelled hands its commit on before the scheduler sees it final, a failure
	 * included: the scheduler never fails one on its own. That, one unfinished step per key and the drain before every "I:"
	 * plan make every Translate commit after the take come from a run planned with the Retry or after it: so Failed means a
	 * plan now would find that failure again (it answers the Retry of a step that failed on it, and a step of the record
	 * settles on it), while Armed, Running or Succeeded means a plan now would rebuild, ride a run with the Retry or use the
	 * success (it does not, and no step of the record settles on it: CommitStore). A second Retry while Running arms it
	 * again: one more Translate run, conservatively.
	 */
	enum class ETranslateRetry : uint8
	{
		None,
		Armed,
		Running,
		Succeeded,
		Failed,
	};


	// M9a decision 12: what a record's Translate step plans with next (it has no SAssetState: nothing requests it): a repair of
	// its stored intermediate (M8 decision 2) and a Retry of the record's steps.
	struct STranslateState
	{
		bool bBypass = false;   // armed as an asset's is (SAssetState)
		bool bDeleteRecord = false;
		FString DeleteBucket;
		hash::SContentHash DeleteKey;
		uint64 Repair = 0u;
		ETranslateRetry Retry = ETranslateRetry::None;
		// Its latest run failed, and ReconfigureTool came after it was planned: no answer for a plan of now.
		bool bFailedBeforeSettings = false;
	};


	std::map<SAssetId64, STranslateState> Translates;   // by record id
	uint64 ToolSettingsGiven = 0u;                      // the calls of ReconfigureTool
	// The records whose Translate step -Ddc:Verify rebuilt in this service: planned without verification from then on. Each of
	// a record's steps requested on its own resolves the Translate step anew, and its verification (Assimp, for a model) is
	// paid once, not once per step.
	std::set<SAssetId64> VerifiedTranslates;
	// The records whose Translate step's determinism check ("D:I:") ended in this service, and whether it passed: a record's
	// Translate step is checked once per service, as EnsureCheck checks an asset once, however many of its steps are checked
	// one after the other (each needs the check anew once the last one let it go).
	std::map<SAssetId64, bool> CheckedTranslates;
	CUpstreamCommits UpstreamCommits;   // ended runs of steps resolved only as upstreams, taken by CommitUpstreamRuns
	// The latest failure of a step resolved only as an upstream, by scheduler key, until it succeeds: a Translate step's
	// names it in its dependents' failures (BUILD001).
	std::map<FString, FString> UpstreamFailures;


	/**
	 * The main thread's judgements of upstream steps (the Upstream rule, M9a decision 12), by scheduler key, made since the last
	 * Tick or commit and for the registry and builder registry revisions they were made at: memoised per Pump. InProgress marks
	 * a judgement still being made (a recorded cycle: never current); Entry is the current entry (in Entries), null when not
	 * current; Upstreams the keys of the upstream steps found current that it rests on; bCounted: counted as a state hit, which
	 * a step is once a step whose fast path published rests on it (CountStateHits), at most once per Pump.
	 */
	struct SJudgement
	{
		bool bInProgress = false;
		const SBuildStateEntry* Entry = nullptr;
		std::vector<FString> Upstreams;
		bool bCounted = false;
	};


	std::map<FString, SJudgement> Judgements;
	uint64 JudgedRegistryRevision = 0u;
	uint64 JudgedBuilderRevision = 0u;
	uint64 CheckedBuilderRevision = 0u;   // the builder registry's revision NoteModuleRebuilds last looked at
	SBuildServiceCounters Counters;
	std::atomic<void (*)(const SBuildStepId&)> ReadSourceHook { nullptr };


	// M9c decisions 29 and 30: EnsureTranslate's state of a record's Translate step - its open request, else the answer it
	// settled on and the registry and builder registry revisions it was planned at.
	struct STranslateRequest
	{
		uint64 Request = 0u;
		bool bDecided = false;
		bool bFailed = false;
		uint64 RegistryRevision = 0u;
		uint64 BuilderRevision = 0u;
		EBuildPriority Priority = EBuildPriority::Background;   // the most urgent one asked for
		bool bAskAgain = false;                                 // ReconfigureTool took it back: asked again once it is cancelled
	};


	std::map<SAssetId64, STranslateRequest> TranslateRequests;   // by record id
	// The tool records whose last Translate commit could not write the label index (CommitUpstreamRuns): EnsureTranslate settles
	// on Failed for them, as the hook is told (decision 29).
	std::set<SAssetId64> LabelIndexFailed;


	/**
	 * The cross-piece review's N1: per tool record, what its last Translate commit that wrote the label index was made from -
	 * the source's stat its key holds, the AnalyzeStamp the step was built for, and what the export read: the stamps of its
	 * Build:File inputs (the label record's, which Analyze checks) and the File inputs it found missing - with the registry
	 * revision then, and whether the translate-ready hook has been told of it (whose re-analysis a resolver asked at once).
	 * MakePlan's AreLabelsNotFound reads it: such a record still LabelsPending when nothing more will analyze it, the export
	 * still the one of the file and its inputs as they are (IsLabelExportCurrent), has a label miss that persists. Dropped by
	 * a Retry of the record's Translate step, and when the resolver sees the record's labels found (ForgetLabelExport), so a
	 * later pending state is never judged by an export whose labels were found.
	 */
	struct SLabelExport
	{
		uint64 Size = 0u;
		int64 LastWriteTime = 0;
		platform::SFileIdentity Identity;
		uint64 AnalyzeStamp = 0u;
		FString FileMountPath;   // the label index's key names it
		uint64 Revision = 0u;
		bool bTold = false;
		std::vector<SBuildFileStamp> Inputs;
		std::vector<FString> Missing;
	};


	std::map<SAssetId64, SLabelExport> LabelExports;
	// SetTranslateReadyHook's hook, and the commits of tool Translate steps it has not been told of yet: told at the end of
	// CommitUpstreamRuns, never inside the scheduler's resolve (ResolveDepth), where a hook that requests a step would
	// re-enter the scheduler.
	TUniqueFunction<void(SAssetId64 Record, EEnsureResult Result)> TranslateReadyHook;
	std::vector<std::pair<SAssetId64, EEnsureResult>> TranslateReadyEvents;
	// EnsureTranslate's calls made inside the resolve (MakePlan's escalation of a need resolved there), by record with the
	// highest priority asked: made at the next commit point outside it, where calling the scheduler is safe.
	std::vector<std::pair<SAssetId64, EBuildPriority>> DeferredTranslates;
	uint32 ResolveDepth = 0u;   // Resolve frames on the stack (SResolveScope)


	struct SResolveScope
	{
		explicit SResolveScope (uint32& InDepth)
			: Depth(InDepth)
		{
			++Depth;
		}

		~SResolveScope () { --Depth; }
		SResolveScope (const SResolveScope&) = delete;
		SResolveScope& operator= (const SResolveScope&) = delete;
		uint32& Depth;
	};


	// Step callables alive (CStepToken): counted on the owner thread when Resolve makes one, uncounted wherever the
	// scheduler or a worker destroys it, so a run a worker popped but has not started yet is counted too.
	std::shared_ptr<std::atomic<uint32>> LiveSteps = std::make_shared<std::atomic<uint32>>(0u);
	// M9c decision 18: the tool requests RunTool has sent and not had answered yet, and the hard cancel's gate - once Quiesce
	// closes it after its window, no request is sent, and one in flight is aborted (CExternalTools::AbortRunning).
	std::atomic<uint32> ToolsInFlight { 0u };
	std::atomic<bool> bToolsAborted { false };
	// Log decision 32 (R's note to T2 and S): a module barrier holds the tool requests from its Gate until it ends
	// (OnModuleBarrier, through the scheduler's barrier hook), so a step a worker starts between the barrier's AbortRunning
	// and the pool's drain sends nothing, and a request already counted in flight is aborted at the Gate.
	std::atomic<bool> bToolsHeld { false };

	/**
	 * The scheduler's barrier hook (log decision 32): at a module barrier's Gate the tool requests are held - RunTool and the
	 * hello start of a cold identity (EnsureIdentity) look at the hold right before they ask the tool, and refuse as at
	 * Quiesce's hard cancel, so the run commits nothing and runs again in the new epoch - and every request already counted in
	 * flight is aborted until none is (AbortToolRequests); at its AfterUnload the hold ends. So the barrier's own AbortRunning
	 * and the pool's drain meet no export, whenever a worker picks up a tool step. Main thread.
	 */
	void OnModuleBarrier (platform::EModuleReleasePhase Phase);

	/**
	 * Decision 18's hard cancel of the tool requests counted in flight, once their gate is closed (Quiesce's after its window,
	 * a module barrier's at its Gate): CExternalTools::AbortRunning, again after each Pump (Quiesce's pumps commit meanwhile)
	 * until no request is counted. An abort ends only the Runs blocked in the bridge when it comes, so a request counted but not
	 * there yet - between RunTool's look at the gate and the bridge's own abort epoch, however long a stalled worker takes from
	 * one to the other - is caught by a later one; a deadline would let such a request begin its export after the last abort,
	 * and the drain or the wait that follows would wait for it, up to ToolTimeoutSec. An aborted Run returns at once, so this
	 * only lasts for a request that does not end at its abort - which the drain or the wait after it would wait for as long -
	 * and an error says so once ToolAbortWarningSeconds have passed. Main thread.
	 */
	template <typename FPump>   // NOLINT(naming): a legacy name, which waits for the rename pass
	void AbortToolRequests (FStringView What, FPump&& Pump)
	{
		const auto warnAt = std::chrono::steady_clock::now()
			+ std::chrono::duration_cast<std::chrono::steady_clock::duration>(
				std::chrono::duration<double>(ToolAbortWarningSeconds));
		bool bWarned = false;
		while (ToolsInFlight.load(std::memory_order_seq_cst) != 0u)
		{
			CExternalTools::Get().AbortRunning();
			Pump();
			if (const uint32 left = ToolsInFlight.load(std::memory_order_seq_cst);
				left != 0u && !bWarned && std::chrono::steady_clock::now() >= warnAt)
			{
				log::Error(
					log::Assets,
					"build service: {} external tool request(s) still running {:.1f} s after {}; aborting them again until they end",
					left, ToolAbortWarningSeconds, What);
				bWarned = true;
			}
		}
	}

	// AbortToolRequests' error, after this long; SetToolAbortWarningForTest.
	double ToolAbortWarningSeconds = kDefaultToolAbortWarningSeconds;
	// Quiesce's window for the running steps (and the tool requests in flight) to finish and commit; SetQuiesceWindowForTest.
	double QuiesceWindowSeconds = 60.0;
	// A tool step's crash this session (decision 18), by step text beside its Crashed entry: what its refusal says again.
	std::map<FString, FString> CrashedWhy;
	// The crash that is recorded for the step ends: it ran to its end, or a Retry came. Whether there was one.
	bool ForgetCrash (const FString& StepText);

	// ---- Failed builds (GetBuildProblems) ----


	/**
	 * A failure that nothing records, so that the next plan tries again: a step whose input failed, an in-memory step's, a DDC
	 * write that failed, an asset no step can be planned for. BuildState keeps a builder's failure (FailedSteps), the
	 * journal a crash (Crashed). With what tells later that it is not the failure of the build of now: the source file, the
	 * builders and the external tools as they were, and the steps it failed on, each with the revision of its record.
	 */
	struct LooseFailure_D
	{
		FString StepText;   // empty: no step could be planned
		std::vector<FString> Lines;
		SSourceFileStamp Stamp;
		uint64 BuilderRevision = 0u;
		uint64 ToolGeneration = 0u;
		std::vector<std::pair<FString, uint64>> Inputs;   // by scheduler key (GetRecordRevision)
		bool bLabelsNotFound = false;                     // SPlanResult's
		FString FileMountPath;                            // where the record's file was
	};


	std::map<FString, LooseFailure_D> LooseFailures;   // by the scheduler key of the asset's or the Translate step
	// What the latest run of a step that nothing requested waits for, by scheduler key, until it runs to an end: when one of
	// them fails, the scheduler fails the step without another run, and nobody is told but the step that needs it.
	std::map<FString, std::vector<FString>> WaitingFor;
	std::set<FString> FailedSteps;   // the Entries that are Failed, by step text
	uint64 FailuresRevision = 0u;    // moves with every change of what ListBuildProblems reads of the service

	uint64 MovesCheckedRevision = 0u;   // the registry's revision PlanMovedFailuresAnew looked at last; 0: a failure came since
	std::set<FString> MovedFailures;    // the LooseFailures, gone since or not, that PlanMovedFailuresAnew has yet to look at

	/**
	 * A step that nothing records as failed and whose file is at another place now: it may have failed only because the file was
	 * gone from the old one, and a move alone is no change that the catalog lists. The asset, and each that failed on that step,
	 * is planned anew at its next Ensure and listed for the manager (DrainChanged), also one that still serves its last output.
	 */
	void PlanMovedFailuresAnew ();
	/**
	 * Adds the failure of Key's step to MovedFailures if its file is at another place now, once for each move. To be called before
	 * the failure goes: in the middle of a scan that moves assets one of those that failed on the step may have it made again.
	 */
	void NoteIfMoved (const FString& Key);

	// Notes the failure of Plan's step, which nothing records. Not one whose record's Translate step failed: that step's
	// own failure says it, once for all the steps of the record.
	void NoteLooseFailure (const SStepPlan& Plan, std::span<const FString> Lines);
	// Lines are those of a failed step: the steps they say it failed on, each that failed on a step in turn (WaitingFor), are
	// noted with that.
	void NoteFailedInputs (std::span<const FString> Lines);
	// The step Key, which a step that failed needs, ended in a failure.
	[[nodiscard]] bool HasStepFailed (const FString& Key) const;
	// The registry's revision at which the record that Key names last changed; 0 without one.
	[[nodiscard]] uint64 GetRecordRevision (FStringView Key) const;
	// Key's step ended otherwise, or its failure is recorded.
	void ForgetLooseFailure (const FString& Key, bool bBuilt);

#if FRT_WITH_DEV_TOOLS
	// ---- What the editor asks for (BuildServiceEditor.cpp; dev only) ----


	// A Rebuild: the record's Translate step first, where it has one, then the asset's own step.
	struct RebuildRequest_D
	{
		SAssetId64 Id;
		uint64 Request = 0u;                   // the open one of its steps; 0 once it is done, and while it waits for TranslateOf's
		std::shared_ptr<SStepRun> Translate;   // while Request is of the Translate step: that step's run
		bool bTranslateCurrent = false;        // Translate's: the step's recorded entry was current when it was planned
		uint64 TranslateOf = 0u;               // the ticket whose Translate step it waits for, instead of one of its own; 0: none
		bool bTranslated = false;              // its record's Translate step is done, or it has none
		uint32 RepairRetries = 0u;
		double Milliseconds = 0.0;
		RebuildResult_D Result;
		bool bRead = false;   // Result was handed out when it was done
	};


	std::map<uint64, RebuildRequest_D> Rebuilds;   // by ticket: the open ones, and of those that are done GetRebuildResult's
	uint64 RebuildTickets = 0u;

	// Requests the next step of the Rebuild Ticket, beside whatever answers the step's own key. False when none can be, with
	// why, which is empty when none is needed: the record's labels wait for the analysis after its export, which is done.
	bool StartRebuildStep (uint64 Ticket, FString& OutWhy);
	// bShared: Run is another ticket's, whose commit was before this one.
	void CommitRebuildStep (uint64 Ticket, SStepRun& Run, const SBuildOutcome& Outcome, bool bShared);
	// Ends it: Why it failed, or nothing.
	void FinishRebuild (uint64 Ticket, std::span<const FailurePart_D> Why);

	/**
	 * A Rebuild stored another output for Plan's step. Every step with the same key has it too, for they share the stored
	 * record: their entries name where it lies now, and what is served moves there. All of them, and what has read any of them
	 * at any depth, is planned anew (PlanAnew), and no finished step of theirs answers a need any more. A build that runs
	 * meanwhile may have read the old output, so what it ends with is judged again (MarkCommitted).
	 */
	void ReplaceOutput (const SStepPlan& Plan);
	// Adds to Steps, scheduler keys, the steps that read one of them when they were built last, at any depth. A Translate step
	// is read by every step of its record.
	void AddReaders (std::set<FString>& Steps) const;
	// The assets that the step Key builds or, for a Translate step, feeds: each that has settled, or only as Failed, is planned
	// anew at its next Ensure and listed for the manager (DrainChanged).
	void PlanAnew (const FString& Key, bool bFailedOnly);


	// One failed build, while its list is made (ListBuildProblems).
	struct ProblemSource_D
	{
		SAssetId64 Id;
		FString AssetMountPath;
		FString FileMountPath;
		std::vector<FString> Lines;
		std::vector<std::pair<FString, uint64>> Inputs;   // a loose failure's (LooseFailure_D)
		bool bStands = false;
	};


	// What ListBuildProblems made its list from.
	struct ProblemStamp_D
	{
		uint64 RegistryRevision = 0u;
		uint64 BuilderRevision = 0u;
		uint64 ToolGeneration = 0u;
		uint64 FailuresRevision = 0u;
		bool bScanComplete = false;

		[[nodiscard]] bool operator== (const ProblemStamp_D&) const = default;
	};


	std::optional<ProblemStamp_D> ProblemsStamp;
	std::shared_ptr<const std::vector<SDiagnostic>> Problems;
	// The listed failures of steps whose record has another AnalyzeStamp now, by step text: other settings may have mended them,
	// which only a build can tell. Each is asked for once at a stamp (BuildDoubtfulFailures).
	std::map<FString, SAssetId64> DoubtfulFailures;
	std::map<FString, uint64> DoubtsAskedFor;   // the AnalyzeStamp each was asked for at

	std::shared_ptr<const std::vector<SDiagnostic>> ListBuildProblems ();
	// The failures of the steps that BuildState or the journal has as failed, and the loose ones, by scheduler key.
	std::map<FString, ProblemSource_D> FindProblemSources ();
	// Asks for the builds of DoubtfulFailures, behind every other: nobody else asks for an asset that is not loaded, and its
	// failure would be listed for good. At every commit point (EndCommitRound).
	void BuildDoubtfulFailures ();
	// Whether a build of Plan's step now would find the failure that its entry (Plan.Previous) or its crash records, as far as
	// that can be told with no I/O; what cannot be told counts as unchanged.
	bool IsFailureCurrent (SStepPlan& Plan);
	// The file that Plan's step is built from - its record's, for a step fed by a Translate step - is not the one that the
	// step's entry was built from. False without an entry.
	bool HasSourceChanged (const SStepPlan& Plan);
	// Whether what the build of Plan's entry read as Input is there still, as far as the main thread can tell.
	bool IsInputUnchanged (const SStepPlan& Plan, const SDdcInput& Input);
	// Whether the step that Key names builds: true or false when the sources or its entry say, else nullopt.
	std::optional<bool> FindStepVerdict (const std::map<FString, ProblemSource_D>& Sources, const FString& Key);
	// Text with each scheduler key in it as the name of its asset.
	[[nodiscard]] FString NameSteps (FStringView Text) const;
	// Failure as problems, the errors first: each part's are those of the asset that its step builds, the first part's Subject's.
	[[nodiscard]] std::vector<SDiagnostic> ParseFailure (
		std::span<const FailurePart_D> Failure,
		FStringView Subject) const;

	// The record of Id is imported by an importer that runs the external tool Tool.
	[[nodiscard]] bool IsFedByTool (SAssetId64 Id, FStringView Tool) const;
#endif

	[[nodiscard]] CAssetHeap& GetHeap () const { return Desc.Heap != nullptr ? *Desc.Heap : CAssetHeap::Get(); }

	// Pumps the pool's completions until no step callable of the service is alive (no worker holds one), however long that
	// takes, with a warning every 10 s: for after a cancel, when a cancelled builder returns at its next IsCancelled. While
	// the scheduler is there (Quiesce), whatever it was handed meanwhile is cancelled and committed too, so no node of its
	// keeps a callable alive.
	void WaitForLiveSteps ();

	// ---- Plans (main thread) ----


	struct SPlanResult
	{
		std::shared_ptr<SStepRun> Run;
		FString Failure;        // set when no plan can be made (Failed)
		bool bNotYet = false;   // the registry does not know the id yet (its initial scan runs)
		// With Failure: its importer is unavailable or names no build for it, or its builder needs an RHI the service's
		// target has none of (never built for this target).
		bool bNoBuild = false;
		bool bLabelsNotFound = false;   // with Failure: only an escalated plan finds it (AreLabelsNotFound)
	};


	// The part of IsLabelExportCurrent with no I/O: Export was made from the record's file and its settings as they are.
	[[nodiscard]] static bool IsLabelExportOfFile (
		const CRegistryView& View,
		SRecordId Owner,
		const SAssetData& OwnerData,
		const SLabelExport& Export);

	/**
	 * Whether Export (LabelExports' entry of the asset record Owner) is still the export of the file as it is: made for the
	 * file's stat as the registry holds it and the record's AnalyzeStamp, and every input it read unchanged since - each
	 * Build:File input's stamp the disk's stat now (the label index's "verify locally", as the tool importer's Analyze checks
	 * it: an input in no mount is a change) and each input it found missing still no regular file. An input saved or created
	 * since the export makes its labels the old inputs': a re-analysis that missed them is no persistent miss (the XF3 review's
	 * label lens 1: the input's edit raced the re-analysis, or made a labelled record pending again), and an export again
	 * gives them. Stats each input: called only once the cheap tests of a persistent miss hold (AreLabelsNotFound, the
	 * resolver's Exported entry). Main thread.
	 */
	[[nodiscard]] bool IsLabelExportCurrent (
		const CRegistryView& View,
		SRecordId Owner,
		const SAssetData& OwnerData,
		const SLabelExport& Export) const;

	/**
	 * The cross-piece review's N1: whether the LabelsPending record Owner has a label miss that persists - its last Translate
	 * commit wrote the label index for the file and its inputs as they are now (LabelExports, IsLabelExportCurrent), and
	 * nothing will analyze it again: the hook was told of that commit (a resolver asked its re-analysis then), the registry
	 * is idle (every analysis asked is committed) and the record changed since the commit (that re-analysis landed) - or no
	 * hook is installed to ask one (AssetTool's cook and build after their resolution, which analyzed it again already). An
	 * export of another stat, settings or inputs, or one whose re-analysis has not committed yet, is no such miss.
	 */
	[[nodiscard]] bool AreLabelsNotFound (
		const CRegistryView& View,
		SRecordId Owner,
		const SAssetData& OwnerData) const;

	/**
	 * The plan of the (sub)asset Id's step. Escalation (M9c decision 30): the priority of the request the plan is made for -
	 * Ensure's, a determinism check's, the need's the scheduler resolves - with which a LabelsPending record that has no
	 * labels yet (GetRecordBuildPlan's bNotYet: its plan waits, Building) asks for its Translate step (EnsureTranslate: the
	 * export its labels wait for, raised from the hosts' Background to the request's priority, so a blocking load or a first
	 * BuildWorld does not wait behind the warm pass); once that Translate step failed for the record's current revision, the
	 * plan fails with its message (an IMP012, a crash) instead of waiting. nullopt (a judgement, a Retry, HasBuild) asks for
	 * nothing.
	 */
	SPlanResult MakePlan (SAssetId64 Id, EStepKind Kind, std::optional<EBuildPriority> Escalation = std::nullopt);

	/**
	 * The plan of the Translate step of the record RecordId (M9a decision 12; scheduler key "I:<record id64>"): a Store step
	 * that runs the record's importer's Translate, keyed by its TranslateBuilder (FindTranslateKeyVersion), the source and the
	 * resolved settings record, its values in bucket Intermediate, its BuildState step { record GUID, TranslateBuilder }. The
	 * same settings, stamp and fast-path members as the record's builders' steps. No plan (Failure) for an id that is no
	 * asset record, or whose importer is unavailable or has no Translate step.
	 */
	SPlanResult MakeTranslatePlan (SAssetId64 RecordId);

	// The registry's ContentHash of the plan's source, else the recorded entry's when the registry's stat is the one it was
	// hashed at; nullopt when only a read can tell (the step then runs on a worker).
	std::optional<hash::SContentHash> FindSourceHash (const SStepPlan& Plan) const;

	/**
	 * The fast path's settings for a step whose importer has settings (M8 decision 25): the "Settings" record of the KeyBlob
	 * its entry was keyed with, when every setting of the importer is Analyze-relevant and the entry was built for the
	 * record's AnalyzeStamp of now - the stamp covers every resolved setting, so they are the ones the entry was keyed with
	 * (an entry without a stamp, 0, never matches: a step from before M8 goes to a worker once and appends one). The blob is
	 * the entry's own - read with the entries when the service was made (the owner's ForEachStep, a read-only run's
	 * ReadEntries), or keyed by this run's step - so this reads nothing: no I/O on the main thread. nullopt: the step goes
	 * to a worker, which resolves the settings from the rules and the meta. An entry whose stamp matches but whose blob the
	 * log no longer held (a damaged or lost blob record) sets Plan.bRecordKeyBlob, so that worker's state hit records the
	 * entry again with its blob instead of leaving the step on the worker path on every start.
	 */
	static std::optional<std::span<const uint8>> FindRecordedSettings (SStepPlan& Plan);

	/**
	 * The rebuild nonce that Plan's step keys with now, for the fast path, with no I/O: what the KeyBlob of its entry holds
	 * while the entry was built for the record's AnalyzeStamp of now, which covers the meta's nonce; else none for a file
	 * without a meta (HasMeta). False when only a worker can tell, which reads the meta. A lost blob sets Plan.bRecordKeyBlob,
	 * as FindRecordedSettings does.
	 */
	bool FindRecordedNonce (SStepPlan& Plan, std::optional<SGuid>& OutNonce) const;

	// Sets Plan.bRecordKeyBlob for an entry whose KeyBlob is lost, for a step that is planned without the fast path (Resolve).
	void NoteLostKeyBlob (SStepPlan& Plan) const;

	/**
	 * Whether a recorded input that names no file and no upstream is current on the main thread, now: a Schema input by the
	 * types; a Path, Remap, SubAsset or absent-asset input by the registry's resolution, as the build recorded it (the one
	 * resolution ResolvePathText, FindRemapTarget, GetSubAssetId and GetUpstream make); a MetaSection input by the record's
	 * AnalyzeStamp, which covers the meta's whole SubAssets (Rules.cpp) for an importer whose settings the step resolved from
	 * that meta: the stamp the entry was built for is the record's, so are its renames. An importer without settings has only
	 * the plain case: no meta in the registry, no renames recorded. (Another stamp, or a meta beside such a file: the worker
	 * reads it.) False for any other kind.
	 */
	[[nodiscard]] bool IsResolutionCurrentOnMainThread (const SStepPlan& Plan, const SDdcInput& Input) const;

	/**
	 * Whether every input Entry recorded can be judged current with no I/O, and is: Schema, Path, Remap, MetaSection and
	 * absent-asset inputs from the registry and the types; a File input by the registry's hash of it, else - the registry
	 * hashes no file without a record - by the stamp Entry recorded it at while the registry's stat of the file is still that
	 * one; an Upstream input by the Upstream rule (JudgeUpstream, M9a decision 12: its step's own entry current by this rule and
	 * recording the input's hash for the named value). False also when one needs a read: the step runs on a worker then.
	 * Depth: how many upstream judgements down this is (a guard; the memo already ends a recorded cycle). OutUpstreams gets
	 * the scheduler keys of the upstream steps found current.
	 */
	bool AreInputsCurrentOnMainThread (
		const SStepPlan& Plan,
		const SBuildStateEntry& Entry,
		uint32 Depth,
		std::vector<FString>& OutUpstreams);

	// Where Value lies among Entry's Locations: by its recorded ValueNames, else - an entry without them - "Header" is a
	// builder's first value (CheckOutputs); nullopt when neither tells.
	static std::optional<size_t> FindValueIndex (const SBuildStateEntry& Entry, FStringView Value, bool bBuilderStep);

	// The values of a Translate step that the step labelled StepLabel reads (IsDeclaredValue: texture-2), by output hash from
	// the Translate step's BuildState entry, in the order its worker reads them from its DDC record (CStepRunner::ReadDeclared:
	// Locations follow the record's values); false when the entry names none (a step that reads none of them keys none).
	static bool DeclaredFromEntry (
		const SBuildStateEntry& Entry,
		FStringView StepLabel,
		std::vector<SDeclaredValue>& Out);

	// The file has a VCS001 problem (CRLF in a hashed text file): its steps build in memory (decision 46), never from BuildState.
	[[nodiscard]] bool HasVcs001 (FStringView FileMountPath) const;

	/**
	 * The fast path's judgement (decisions 25, 36; M9a decision 12), with no I/O: Plan's recorded entry has the StaticKey Plan
	 * keys with now - recomputed from the recorded settings (FindRecordedSettings, for an importer with settings) and the
	 * source's hash the registry or the entry's stamp gives (a step whose key holds no source needs none), and for a step
	 * fed by its record's Translate step the values that step's current entry records (JudgeUpstream) - and every input
	 * it recorded is current on the main thread. False for a step that does not take the fast path: not a Store step, a
	 * repair's (bypass), one without an entry, and an Ok entry -Ddc:Verify selects (a worker rebuilds and compares it). Its
	 * Status is the caller's to read; a crashed step's refusal too. OutUpstreams: the upstream steps it rests on
	 * (AreInputsCurrentOnMainThread).
	 */
	bool IsEntryCurrentOnMainThread (SStepPlan& Plan, uint32 Depth, std::vector<FString>& OutUpstreams);

	// The StaticKey that Plan's step keys with now (IsEntryCurrentOnMainThread); nullopt when only a worker can tell. For a
	// plan with an entry.
	std::optional<hash::SContentHash> FindKeyOnMainThread (
		SStepPlan& Plan,
		uint32 Depth,
		std::vector<FString>& OutUpstreams);

	/**
	 * A step whose fast path published (Key, its Entry, the Upstreams it rests on) counts as a state hit, and so does every
	 * upstream step it rests on, down the chain, each once per Pump (SJudgement::bCounted): "every step a main-thread state
	 * hit" counts the steps whose entries served the publication, not the upstreams judged for a step that then went to a
	 * worker.
	 */
	void CountStateHits (const FString& Key, const SBuildStateEntry* Entry, std::vector<FString> Upstreams);

	// The judgements of the Upstream rule start again: a Tick (one per Pump), a commit (Entries changed), a repair or a Retry
	// armed, or the registries moved on.
	void InvalidateJudgements () { Judgements.clear(); }

	// The judgements made at other registry or builder registry revisions go.
	void PrepareJudgements ();

	/**
	 * The Upstream rule (M9a decision 12): the entry of the upstream step Name names - an asset's step ("A:") or a record's
	 * Translate step ("I:") - when the main thread finds it current by the fast path's rule (IsEntryCurrentOnMainThread, its
	 * own Upstream inputs judged here in turn) with an Ok status and outputs, no repair armed, no VCS001 and no crash; null
	 * otherwise. Memoised per Pump (Judgements, until InvalidateJudgements): an upstream is judged once however many steps
	 * name it, and a judgement still being made - a recorded cycle - is never current. Each upstream found current counts as a
	 * state hit, once per judgement.
	 */
	const SBuildStateEntry* JudgeUpstream (const SUpstreamInputName& Name, uint32 Depth);

	// ---- Requests ----

	std::optional<SBuildStep> Resolve (FStringView Key);

	/**
	 * Commits the ended runs of steps resolved only as another's upstream (M9a decision 12; CUpstreamCommits), as CommitStore
	 * commits a requested step's: an owner's BuildState entry appended (a build or a refreshed stamp; a builder's failure
	 * under the key it failed with, beside the last good output), a crash it ran to its end cleared, a repair it made ended.
	 * Nothing is published (a dependent reads it through the scheduler) and no step counter moves but Translated (a
	 * Translate step's runs, a cancelled one's too), JournalAppends, StateAppends and -Ddc:Verify's VerifyChecks and
	 * VerifyMismatches (a mismatch logged as CommitStore logs one); a failure is kept, by key, for its dependents' message
	 * (UpstreamFailures). A Translate step's determinism check ("D:I:") records nothing: it counts DeterminismChecks and
	 * DeterminismMismatches, as EnsureCheck does, and its result is kept for the service (CheckedTranslates). A request that
	 * joined such a run (an Ensure of a `base:`) appends nothing more for it (SStepRun::bEntryCommitted). A cancelled run
	 * commits nothing else: its result is discarded, as a cancelled request's is, and the next run of the step records what
	 * it finds. Owner thread: before every commit round's commits and every Ensure, and in Resolve before an upstream is
	 * planned - inside the scheduler's HandleNeed, so it calls nothing of the scheduler.
	 */
	void CommitUpstreamRuns ();

	// Whether Plan's importer names an ExternalTool (GetExternalTool; M9c decision 51).
	[[nodiscard]] static bool RunsExternalTool (const SStepPlan& Plan);

	/**
	 * The admission class of Plan's step (M9c decision 17; CBuildScheduler's Admission): a tool step - a Translate step, or its
	 * determinism check, whose importer runs an external tool - is admitted through its tool's class, at most its process
	 * limit at once (SToolStatus::ProcessLimit: 1 in the editor and every game dev host, [Tools] BlenderProcesses in AssetTool),
	 * so at most that many workers ever block in the tool and its bridge never queues; a builder that is not thread-safe
	 * (SAssetBuilderInfo::bThreadSafe false) through the serial class, one step at a time; any other step through none.
	 */
	[[nodiscard]] static SBuildAdmission MakeAdmission (const SStepPlan& Plan);

	// The translate-ready hook told of the commits CommitUpstreamRuns queued, in their order (a hook whose calls commit more is
	// safe: each round takes what is queued).
	void TellTranslateReady ();

	// The EnsureTranslate calls made inside the resolve, made now (CommitUpstreamRuns outside it), in the order first asked.
	void MakeDeferredTranslates ();

	/**
	 * CBuildService::EnsureTranslate (M9c decisions 29 and 30): the record's Translate step requested by its key, so the
	 * resolver plans it as it plans every need of it (Resolve's "I:" branch: the Translate-only plan, what the record's state
	 * arms, a commit of its own), and its run commits through CommitUpstreamRuns. The answer it settles on is kept for the
	 * revisions it was planned at. Inside the resolve (ResolveDepth: MakePlan's escalation of a need the scheduler resolves)
	 * it calls nothing of the scheduler: it answers what it settled on while that holds, else Building, and the request or
	 * its escalation is made at the next commit point outside (MakeDeferredTranslates).
	 */
	EEnsureResult EnsureTranslate (SAssetId64 Record, EBuildPriority Priority);

	/**
	 * A Retry's part for the record RecordId's Translate step, its BuildState step StepText (M9a decision 12: no one retries it
	 * by its own id): a crash refusal it holds is cleared (the journal's Retry line), a failure it recorded builds again at its
	 * next plan (ETranslateRetry), and the answer EnsureTranslate settled on is asked again (M9c).
	 */
	void RetryTranslate (SAssetId64 RecordId, FStringView StepText);

	/**
	 * The Retry of Id when it has no plan of its own (CBuildService::Retry): a record whose labels wait for its tool's export
	 * (M9c decision 30: LabelsPending, no sub-entries, so GetRecordBuildPlan answers bNotYet - or its Translate's failure)
	 * retries its Translate step, which is what ran. Nothing for any other id.
	 */
	void RetryLabelsPendingTranslate (SAssetId64 Id);

	static FString JoinLines (std::span<const FString> First, std::span<const FString> Second);
	// Every line of Failure, joined by '\n'.
	static FString JoinFailure (std::span<const FailurePart_D> Failure);

	/**
	 * Requests Run's step, stamped with the revision its plan read (§7.9 "Cancellation", the scheduler's Stamps). Its plan is
	 * always offered to the resolver (Pending): the scheduler takes it when it makes a new step for the key - none answers
	 * the key, or the one that did has finished and answers it no longer. That is one finished at an older revision than this
	 * plan (so a request never takes a finished result older than what it planned with, and its Retry and repair flags are
	 * its own), and, whatever its revision, one that failed on what a repair brings back (the scheduler's Repairs: so a
	 * request run again after the repair, by CommitStore or EnsureCheck, gets a step of its own and not that failure, though
	 * another request may still hold it). The plan is dropped when the request joins the step that answers the key: an
	 * unfinished one, or one finished at this plan's revision that did not fail so. OutRun, when given, gets the run the
	 * request rides - its own, or the joined step's - which its commit reads: never Runs[key] at commit time, which a newer
	 * step of the key may hold by then (a need planned later that found this step finished, and older or failed so, resolves
	 * a new one).
	 */
	uint64 RequestStep (
		const std::shared_ptr<SStepRun>& Run,
		EBuildPriority Priority,
		FBuildCompletion OnComplete,
		std::shared_ptr<SStepRun>* OutRun = nullptr);

	// ---- Publications and DrainChanged (BuildProvider.h) ----
	//
	// DrainChanged lists what changed without a catalog change (BuildProvider.h has every case). Of the publications: an
	// unsaved document's transient build published, and that transient dropped for the stored (or a VCS001 in-memory) output
	// once its file changed. A stored output replacing
	// another is a source, settings or input change the manager hears from the catalog and loads itself; an in-memory
	// output of a VCS001 source or a Transient builder answers the manager's own load. Neither is listed.

	// The mount path of Id, or its hex text when the registry has no record of it.
	[[nodiscard]] FString NameAsset (SAssetId64 Id) const;

	// The asset record RecordId and its sub-assets.
	[[nodiscard]] std::vector<SAssetId64> FindRecordAssets (SAssetId64 RecordId) const;

	// The registry's row of a source file, as far as a change of it goes (a save through WriteFileAtomic replaces the file).
	[[nodiscard]] SSourceFileStamp ReadFileStamp (FStringView FileMountPath) const;

	[[nodiscard]] static SSourceFileStamp GetPlanStamp (const SStepPlan& Plan) noexcept;

	// Id's publication is an unsaved document's transient build whose file still has Stamp and whose blocks still decode:
	// it stays in service, over whatever a stored step brings (decision 25: the runtime never reverts to the saved values
	// behind the inspector's back). One a module reload left undecodable (StillDecodes) is replaced by the stored output
	// until the dirty-documents hook's build of the edit lands.
	[[nodiscard]] bool KeepsUnsaved (SAssetId64 Id, const SSourceFileStamp& Stamp) const;

	// A transient build of Id is building or waiting to (RunTransient): it publishes the edit for the schema of now.
	[[nodiscard]] bool HasTransientUnderway (SAssetId64 Id) const;

	void Publish (SAssetId64 Id, const std::vector<SDdcValueLocation>& Locations);

	/**
	 * Records Entry, a run's, as its step's latest (Entries, BuildState.log): a step's latest entry is the one recorded last.
	 * A request that rode a finished step commits only at the next Tick (or, in the deterministic commit order, once every
	 * earlier request has), and meanwhile a step that needs it, planned after a registry commit, may have had the key run
	 * anew and its upstream commit recorded what that newer run found (the scheduler's Stamps): the request's older entry is
	 * then recorded after it and stays the latest until the step is planned again, at the cost of one worker DDC hit, here or
	 * at the next start (§7.5's known limit). Entries are keyed by what their run read, so an older one is never judged
	 * current for newer inputs; a failure keeps the newest good output recorded as its last good one (FindLastGood).
	 */
	void AppendState (const SBuildStateEntry& Entry);

	/**
	 * The last good output a failure of Plan's step keeps beside it (§7.9), taken before that failure is recorded: the step's
	 * latest entry (Entries) when it is no crash's and has locations - the newest good output recorded for the step, a
	 * success's or a failure's last good one - else the entry the run was planned with (Plan.Previous, whatever it holds),
	 * else none. With no other run of the step recorded while this one ran, both are the same entry. They differ when one
	 * was: a request's success that committed after a run of the step was planned anew for a dependent (the scheduler's
	 * Stamps), whose plan never saw it.
	 */
	[[nodiscard]] const SBuildStateEntry* FindLastGood (const SStepPlan& Plan) const;

	void MarkDecided (SAssetState& State, EAssetStatus Status);

	// The older of two registry revisions, 0 being none.
	[[nodiscard]] static uint64 OlderRevision (uint64 Revision, uint64 Other) noexcept;

	/**
	 * A requested step's commit decides as of the oldest plan it rests on, not the revisions now: what the step read is what
	 * the registry said then (§7.9 "Cancellation": a file saved again mid-build is a newer request, and the newer one wins).
	 * That is the request's own plan, or the older plan of a running step it joined (the outcome's stamp, BuildScheduler.h's
	 * Stamps), and the plan of every upstream step its result consumed (a Translate step, a `base:`), which the outcome's
	 * stamp folds in. A registry commit after that plan - the source or a companion saved again, an upstream's file changed -
	 * or a builder registered since the request leaves the decision older than now, so the next Ensure plans again and judges
	 * the entry the step recorded against the registry now: a step that read the earlier bytes builds again, one the commit
	 * did not touch is found current on the main thread - or, with no main-thread fast path (an in-memory step, a Transient
	 * builder's, one -Ddc:Verify selects, one whose recorded settings are gone, or one resting on such an upstream or a
	 * failed one), runs again on a worker, so while commits land faster than it runs its load stays Building (a known
	 * limit, §7.9). Without a commit in between, nothing changes: the next Ensure answers at once. The builder registry
	 * needs no stamp: a barrier's Gate cancels every request and step before builders change, and a first module load only
	 * adds builders no live plan used. When a Rebuild replaced an output since the request, the decision is of no revision:
	 * the step may have read the output of before, so the next Ensure plans again too.
	 */
	void MarkCommitted (SAssetState& State, EAssetStatus Status, const SBuildOutcome& Outcome) const;

	// Decision 55: the module builder a plan keyed with, for NoteModuleRebuilds.
	static void NoteBuilder (SAssetState& State, const SKeyParts& Parts);

	/**
	 * Decision 55 ("rebuild after every module rebuild, never go stale"): once the builder registry moved, every Ready or
	 * Failed asset whose latest plan keyed with a module builder that is registered now under another CodeStamp or version
	 * - its module was rebuilt and loaded again - is planned anew at its next Ensure (Unknown) and listed in Changed, so the
	 * manager reloads a held payload through a shadow and frees an unheld Cached one instead of serving the old builder's
	 * output (nothing else ensures a resident slot again: a game builder's output is usually of a Core type, which no
	 * barrier unbinds). A builder released and not registered again yet (between the barrier and the load) changes nothing
	 * until it is; one registered again under the same stamp and version (a reload of the same image) lists nothing.
	 */
	void NoteModuleRebuilds ();

	/**
	 * After a Retry of a step fed by its record's Translate step (CBuildService::Retry, M9a decision 12): the record's other
	 * steps - its main asset's and its sub-assets', but the retried one - that settled Failed may have failed on that one
	 * Translate step, which the Retry builds again (or uses the success of), and their Failed memo would answer until the
	 * registry or the builders move. Each is planned anew at its next Ensure and listed for the manager (DrainChanged: a held
	 * one loads again, NeedsRetry and RestartInPlace), as NoteModuleRebuilds lists a rebuilt module's steps. None is retried
	 * itself: a failure of its own step, recorded and still current, answers it again from BuildState with no build; one
	 * that failed on the Translate step (not recorded: the scheduler failed it) needs the Translate step anew, planned with
	 * the record's Retry while that is Armed or Running. Only memos are dropped - each answer is judged again now (I1). A
	 * step whose request is still open when the Retry comes is CommitStore's: one that fails on a Translate run a plan now
	 * would not find failed is not settled on it (ETranslateRetry), and its load, still waiting, plans anew.
	 */
	void PlanFailedSiblingsAnew (SAssetId64 RecordId, SAssetId64 Retried);

	// The step under Key ("A:" or "I:") is decision 36's rebuild (planned with the bypass), running or finished and still held.
	[[nodiscard]] bool IsRepairUnderway (const FString& Key) const;

	/**
	 * Gives every stored upstream output a step found unreadable (CDamagedUpstreams) decision 36's rebuild, as
	 * ReportReadFailure does for an asset whose own read failed (M8 decision 2): its next step - its own Ensure's, or the one
	 * Resolve plans for a step that needs it - trusts neither BuildState nor the DDC, deletes what of the record its summary
	 * named is damaged and overwrites every value file it writes that does not read back with its bytes (M8 XF5: whole files
	 * stay for the loads of the same key). An upstream whose repair is armed already, or whose step under its key is
	 * that rebuild, is left to it. One whose own request is open on a step planned without the repair is armed all the same:
	 * that request's commit leaves the repair armed (CommitStore ends it only for a rebuild). A finished step that handed the
	 * damaged output on stops answering the upstream's key once nothing of the upstream's own waits on it
	 * (DetachStaleUpstreams), so the step that needs the upstream next gets the repair, not that output again. Owner thread.
	 */
	void ApplyUpstreamRepairs ();

	/**
	 * The upstreams ApplyUpstreamRepairs armed while a step of theirs planned without the repair - one that handed the
	 * damaged output on - still answered their key: once that step has finished and no request of the upstream's own waits
	 * to commit on it, it stops answering (CBuildScheduler::DetachFinished). The steps that hold it keep its output; the next
	 * step that needs the upstream is resolved anew and gets the repair (Resolve). Done for one once a step planned with its
	 * repair answers its key, the repair ended, or nothing answers its key. Owner thread: after every repair and every commit
	 * round (Tick, PumpUntil).
	 */
	void DetachStaleUpstreams ();

	// Decision 36's rebuild (a run planned with the repair) ends its asset's repair, or its Translate step's (State: SAssetState
	// or STranslateState). For a run that built, or failed for a reason of its own; the callers leave out one that built nothing
	// because of a step it needs (SAssetState::bBypass).
	template <typename TState>
	static void EndRepair (TState& State, const SStepRun& Run)
	{
		if (Run.Plan.bBypass)
		{
			State.bBypass = false;
			State.bDeleteRecord = false;
		}
	}

	// The commit of a Store step's request (owner thread, inside the scheduler's Tick).
	void CommitStore (SAssetId64 Id, const SBuildOutcome& Outcome);

	/**
	 * Publishes an in-memory output's blocks. Unsaved (an unsaved document's build, RunTransient) holds the registry's
	 * stamp of its file: the publication is listed and stays in service over stored outputs until that file changes. Null
	 * (a VCS001 source, a Transient builder, a rebuild whose record is held: the answer to a load) is listed only when it
	 * drops an unsaved one.
	 */
	void CommitTransientBlocks (SAssetId64 Id, SStepOutcome& Out, const SUnsavedPublication* UnsavedPublication);

	void CommitTransient (SAssetId64 Id, uint64 Revision, const FString& Key, const SBuildOutcome& Outcome);

	/**
	 * A failed step's lines (StepLines, its own), then the scheduler's not among them (SchedulerLines: an input that failed, a
	 * cycle), and after them, each a part of its own, the failure each failed input's step ended with (UpstreamFailures, else
	 * LooseFailures), down a chain of inputs that failed on their inputs, each input once and each line once: what a failure
	 * caused by an input knows of it. Its first part is the build's own, and never empty.
	 */
	[[nodiscard]] std::vector<FailurePart_D> DescribeFailure (
		std::span<const FString> StepLines,
		std::span<const FString> SchedulerLines) const;

	void StartTransient (SAssetId64 Id, std::shared_ptr<const DocumentSnapshot_D> Document, uint64 Revision);

	// The transient build of Document, Id at Revision, failed: Failure keeps why, and says it in the log unless the build
	// before failed the same way (an edit of a broken document builds it again at every keystroke).
	void FailTransient (
		SAssetId64 Id,
		std::shared_ptr<const DocumentSnapshot_D> Document,
		uint64 Revision,
		FStringView AssetMountPath,
		std::vector<FailurePart_D> Why);

	/**
	 * "Until the next good build" (GetBuildProblems) for the unsaved edits that failed, which nobody gives again because another
	 * file was mended: each is built once more when its surroundings moved. One whose file changed is no edit any more - it was
	 * saved, or edited elsewhere - so its problem goes, and the stored build is asked for in its place, which nothing else may
	 * ask for. At every commit point (EndCommitRound).
	 */
	void BuildFailedEditsAgain ();
	[[nodiscard]] Surroundings_D GetSurroundings () const;

	// The document's file is the one that Transient's latest build was planned over.
	[[nodiscard]] bool IsTransientFileUnchanged (const STransientState& Transient) const;
	// Transient's file and its stamp, of now.
	void ReadTransientFile (SAssetId64 Id, STransientState& Transient) const;

	// What follows every round of the scheduler's commits (Tick, PumpUntil): the upstreams' own commits, and what they leave to
	// drop or to build again.
	void EndCommitRound ();

	void ForgetFinishedRuns ();

	EEnsureResult Ensure (SAssetId64 Id, EBuildPriority Priority, EBuildCheck Check);

	EEnsureResult EnsureCheck (SAssetId64 Id, EBuildPriority Priority);
};
}
