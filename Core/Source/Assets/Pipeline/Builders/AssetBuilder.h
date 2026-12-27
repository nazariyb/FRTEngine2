#pragma once

#include <span>
#include <utility>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Targets.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Engine/GameTypes.h"
#include "Hash/StableHash.h"
#include "Reflect/TypeDesc.h"


namespace frt::reflect
{
struct SRegisterContext;
}


/**
 * Builders (AssetManager-Design §7.1-§7.3, §7.13; M6 decisions 2, 3, 15, 36, 55): a builder turns one (sub)asset's
 * recorded inputs into named output values, the DDC values a loader reads as chunks. The build service (C6) runs a
 * builder as a scheduler step on a worker, through an IBuildContext that records every input it reads, and stores the
 * outputs in the DDC (or, ECachePolicy::Transient, only in memory).
 *
 * The contract (§7.3): a builder is a pure function of its resolved settings, recorded inputs and declared target facets;
 * it reaches the world only through IBuildContext (no platform::Read*, std::filesystem, CConfig, paths::, CMemoryPool,
 * TArray, TRefShared, unordered iteration or mutable globals - Tools/Lint/CheckPipeline.py over every file a
 * BuilderVersions.inl row lists); it never creates a typed instance on a worker (decision 15: WriteCookedFromTree reads
 * GetDefaultsTree); it polls IsCancelled and always terminates; a step never spawns tasks and never blocks on another
 * step: GetUpstream answering NotReady makes it return NeedInputs, and the scheduler restarts it (at most 3 times).
 *
 * Module ABI v9 (decision 2). The vtable rule: IBuildContext, which Core implements and the game calls, grows only by
 * appending virtuals, which old modules never call (M9a appends GetIntermediate and GetSubAssetRemap, which the v10 bump
 * pins; M9c appends RunTool, §7.12, with the first external tool, and HasTranslate, within v10: M9c decision 50, and
 * GetSubAssetRenames and GetSubAssetId follow them); IAssetBuilder and IAssetImporter (Pipeline/Importers/
 * AssetImporter.h), which the game implements and Core calls, are frozen at v9, and a new virtual that Core calls needs an
 * ABI bump. Never reorder the virtuals: declaration order is vtable order.
 * SAssetBuilderInfo, SBuildOutputs, SBuildOutputValue, SBlobView, SBuildAssetInfo, SBuildRequest, STargetView, the enums
 * here and the virtuals' signatures are v9 layouts, pinned by Core-Test/Engine/GameModuleAbiTest.cpp (an S0 amendment
 * changes them with their pins). Game builders register through SGameTypeRegistrar::Builders (SBuilderRegistrar,
 * Engine/GameTypes.h); their keys carry their module's CodeStamp for the running configuration (decision 55). A game
 * builder that produces frt.Raw records writes them with WriteRawOutputs.
 */
namespace frt::assets
{
class CKeyWriter;
struct SResolvedSettings;
struct SToolRequest;
struct SToolResult;

enum class EBuildResult : uint8
{
	Ok,
	Failed,       // with a diagnostic Reported; writes nothing to the DDC and keeps the last good output (decision 54)
	NeedInputs,   // GetUpstream answered NotReady: the scheduler builds the needs first and restarts the step (never a
				  // Translate step's, which needs nothing: one returned anyway fails it with BUILD001)
	Cancelled,
};

enum class EInputResult : uint8
{
	Ok,
	Missing,
	NotReady,   // an upstream not built yet: return NeedInputs
	Failed,
};

enum class ECachePolicy : uint8
{
	Store,       // written to the DDC and recorded in BuildState
	Transient,   // built in memory, never written (unsaved documents, VCS001 sources, decisions 25 and 46)
};

// Where a loader sends an output value (M6 loads CPU values only).
enum class EOutputDestination : uint8
{
	Cpu,
	GpuBuffer,
	GpuTexture,
};


// One builder (§7.2). Name and Bucket are stable: they name the DDC bucket and the BuilderVersions.inl row.
struct SAssetBuilderInfo
{
	FStringLiteral Name;                       // "DataAsset", "DataTable", "Raw", "Test.Blob"
	SGuid Version;                             // composite (§7.3): own GUID + sub-feature GUIDs + output-affecting 3rd-party versions
	FStringLiteral Bucket;                     // DDC bucket
	ETargetFacet Facet = ETargetFacet::None;   // the only part of the target in the key and visible to Build (§7.13)
	bool bNeedsRhi = false;                    // nothing is built for a target without an RHI
	bool bDeterministic = true;                // false: local cache only, never shared, skipped by verification
	bool bThreadSafe = true;
	ECachePolicy Cache = ECachePolicy::Store;
};


// An upstream's output value by content: its raw bytes and their hash (the step's recorded input).
struct SBlobView
{
	std::span<const uint8> Bytes;
	hash::SContentHash Hash;
};


// The (sub)asset a step builds, as the build service resolved it.
struct SBuildAssetInfo
{
	SAssetId Id;
	SAssetId64 Id64;
	FStringView MountPath;   // as spelled on disk ("/Project/Data/Rifle.frt")
	EAssetTypeIndex AssetType = EAssetTypeIndex::Invalid;
	reflect::TypeId Type = reflect::InvalidTypeId;      // the record's reflected type
	reflect::TypeId RowType = reflect::InvalidTypeId;   // a table's row type
};


/**
 * One output value. Values are the chunks a loader reads, in this order: Values[0] is the Header chunk (index 0), then
 * the others (SIoChunkId::Index is the position). Names are unique and non-empty ("Header", "Data", "Mip0", ...).
 */
struct SBuildOutputValue
{
	FString Name;
	std::vector<uint8> Bytes;
	EOutputDestination Destination = EOutputDestination::Cpu;
	bool bOptional = false;   // a streamable value (high mips, M13)
};


// A step's outputs (§7.2): named values in chunk order, and AfterBuild registry tags as text (MeanColor, VertexCount;
// none in M6).
struct SBuildOutputs
{
	std::vector<SBuildOutputValue> Values;
	std::vector<std::pair<FString, FString>> Tags;

	// Appends a value and returns its bytes to fill.
	std::vector<uint8>& Add (
		FStringView Name,
		EOutputDestination Destination = EOutputDestination::Cpu,
		bool bOptional = false)
	{
		SBuildOutputValue& value = Values.emplace_back();
		value.Name = Name;
		value.Destination = Destination;
		value.bOptional = bOptional;
		return value.Bytes;
	}

	void AddTag (FStringView Key, FStringView Value) { Tags.emplace_back(FString(Key), FString(Value)); }

	[[nodiscard]] const SBuildOutputValue* Find (FStringView Name) const noexcept
	{
		for (const SBuildOutputValue& value : Values)
		{
			if (value.Name == Name)
			{
				return &value;
			}
		}
		return nullptr;
	}
};


/**
 * A step's only door to the world (§7.2); every call is recorded as an input of the step's key. Called on the step's
 * worker only. Append-only (see the comment above).
 */
class IBuildContext
{
public:
	// Build:Source: the asset's source file, read once.
	virtual std::span<const uint8> ReadSource () = 0;
	// Build:File (a discovered input): another file by mount path. (§7.2's ReadFile: the platform lint reserves the
	// Win32 name in asset code.)
	virtual EInputResult ReadInputFile (FStringView MountPath, std::vector<uint8>& Out) = 0;
	// Build:Upstream: another asset's output value by content (NotReady: return NeedInputs). An importer's Translate step
	// (IAssetImporter::Translate) reads no other step's output: Missing, with BUILD001 reported, and nothing to wait for.
	virtual EInputResult GetUpstream (const SAssetId& Id, FStringView Value, SBlobView& Out) = 0;
	// Build:Config.
	virtual EInputResult GetConfig (FStringView Section, FStringView Key, FString& Out) = 0;
	// Build:Schema (with its DefaultsHash): a reflected type by name (FormerTypeNames followed); InvalidTypeId when
	// unknown. Builders read the type's STypeInfo and GetDefaultsTree through it (decision 15).
	virtual reflect::TypeId GetType (FStringView Name) = 0;
	// Build:Path: a legacy path reference resolved through a registry view and recorded as an input - a mount path (Label
	// its `#label`) or one of §4.4's other name forms (`Alias:Name`, `DataTable:Table#Row`); invalid when none answers.
	// The data builders resolve a document's text-form references through it (data_build::ResolveTextReferences); the
	// Material builder also resolved a legacy material's texture paths through it until M7's piece C7d deleted that input.
	virtual SAssetId ResolvePath (FStringView MountPath, FStringView Label) = 0;
	// An import of the output (an edge and an index into the cooked import table); the index.
	virtual uint32 AddReference (const SAssetId& Id, EDepFlags Kind, FStringView FieldPath) = 0;
	// A read for validation only: no edge, never a key input (§7.3).
	virtual bool PeekForValidation (FStringView MountPath, std::vector<uint8>& Out) = 0;
	// Scratch memory from CAssetHeap (EAssetHeapClass::Scratch), freed after the step.
	virtual void* AllocScratch (size_t Bytes, size_t Align) = 0;
	// The declared facets of the step's target only (§7.13).
	virtual const STargetView& GetTarget () const = 0;
	virtual void Report (const SDiagnostic& Diagnostic) = 0;
	virtual bool IsCancelled () const = 0;
	// The (sub)asset being built.
	virtual const SBuildAssetInfo& GetAsset () const = 0;

	// ---- Appended in M9a (decisions 12 and 16): after every v9 virtual, as the rule above says ----

	/**
	 * Build:Upstream of this asset's own Translate step (M9a decision 12): the value named Value ("Intermediate",
	 * Builders/ModelIntermediate.h) of the Translate step of the record this (sub)asset belongs to, by content, recorded as
	 * an upstream input, so the importer's Translate runs once per source change for every step that reads it. NotReady
	 * while that step is not current (return NeedInputs); Missing, with BUILD001 reported, for a record whose importer has
	 * no Translate step, and for a Translate step itself (it reads only its source and the files it names); Missing with
	 * nothing reported when that Translate step wrote no value named Value - the builder reports the consequence.
	 */
	virtual EInputResult GetIntermediate (FStringView Value, SBlobView& Out) = 0;
	/**
	 * The record's `SubAssets.Remap` target for Label (M9a decision 16): true with Out the target's id when the meta remaps
	 * that label, false when it does not. OutAssetType is the target's asset type as the registry holds it (a sub-asset's:
	 * its type's default asset type), EAssetTypeIndex::Invalid when no record has the target or nothing is remapped - read
	 * from the registry, never by building the target, so the step depends on the target's type alone, not on its content
	 * or on its build succeeding. The answer - the label, the target and its asset type, or none - is recorded as a key
	 * input, so a Remap edit, or a change of the target's type, rebuilds the steps that asked. The Model builder's import
	 * table is the one place Remap is applied.
	 */
	virtual bool GetSubAssetRemap (FStringView Label, SAssetId& Out, EAssetTypeIndex& OutAssetType) = 0;

	// ---- Appended in M9c (decision 50): after every v10 virtual, within v10 - a v10 module never calls them ----

	/**
	 * Runs an external tool for this Translate step (design §7.12; M9c decision 22): Request names the tool and its settings,
	 * and the build service fills its Source, runs it through CExternalTools (Assets/Tools/ExternalTools.h), maps every path
	 * the tool reports to a mount path once, records the reported inputs (a pass-through image's source as a Build:Path
	 * input, every other one through ReadInputFile as a Build:File input) and re-checks the source and the inputs after the
	 * run. Ok with Out filled; Failed with the cause reported (the tool's failure or crash, IMP012 for an input outside every
	 * mount, IMP010 for a tool that cannot start); Missing, with BUILD001 reported, outside a Translate step, for an importer
	 * whose row names no ExternalTool (GetExternalTool), and for a game module's step: tools come from Core's code list.
	 * Blocks the worker for the export's duration (the per-tool admission keeps at most that tool's ProcessLimit workers
	 * here, decision 17).
	 */
	virtual EInputResult RunTool (const SToolRequest& Request, SToolResult& Out) = 0;
	/**
	 * Whether the record this (sub)asset belongs to has a Translate step (M9c decision 11): its importer's row names a
	 * TranslateBuilder (GetTranslateBuilder). Nothing is recorded: the answer is fixed by the record's importer, which decides
	 * the plan. A builder that reads its record's intermediate where there is one (the Texture builder: GetIntermediate
	 * "Image" for a Krita record) and its source where there is none asks it first. True in a Translate step itself.
	 */
	[[nodiscard]] virtual bool HasTranslate () const = 0;

	// ---- Appended after them, within v10 too: a v10 module never calls it ----

	/**
	 * The entries of the `SubAssets.Renamed` section of the record's `.meta`: a label and the older label whose id it keeps
	 * ("row:GoldPile", "row:Gold"); an entry that names no older label is left out. In the order in which applying them one
	 * after the other gives each label the id the registry gives it (OrderSubAssetRenames, Pipeline/Importers/
	 * AssetImporter.h: two labels that changed places take an entry more, whose older label nothing has). From the meta
	 * Analyze reads (a broken or lost one's are its last good copy's), so a builder renames what the registry renames. The
	 * entries alone are recorded as a key input: an edit of anything else in the meta rebuilds no step that asked. Empty
	 * for a record with no meta or no such section, and here for a context that has no metas (a test's).
	 */
	virtual void GetSubAssetRenames (std::vector<std::pair<FString, FString>>& Out) { Out.clear(); }
	/**
	 * The id of the record's sub-asset whose label is Label now ("material:Body"), as the registry holds it: MakeSubId of the
	 * label, or, for one that the record's `.meta` renames (`SubAssets.Renamed`), of the older label whose id it keeps.
	 * Zero when the record has no sub-asset of that label. So a builder names the other sub-assets of its own record by what
	 * its source calls them, and never hashes a label: a label's hash may be the id of another sub-asset, one that kept it
	 * through a rename. Each label asked is a key input of its own, the label and the answer, so a rename rebuilds only the
	 * steps that asked for a label whose id it moves. A context without a registry (a test's) answers MakeSubId.
	 */
	virtual uint64 GetSubAssetId (FStringView Label) { return MakeSubId(Label); }

protected:
	~IBuildContext () = default;
};


class IAssetBuilder
{
public:
	virtual ~IAssetBuilder () = default;
	[[nodiscard]] virtual const SAssetBuilderInfo& GetInfo () const = 0;
	// Writes only the settings that can affect THIS output: baseline-omitted, conditionally irrelevant fields skipped.
	virtual void WriteKeySettings (
		const SResolvedSettings& Settings,
		const STargetView& Target,
		CKeyWriter& Writer) const = 0;
	virtual EBuildResult Build (
		IBuildContext& Context,
		const SResolvedSettings& Settings,
		SBuildOutputs& Out) const = 0;
};


// What an importer's GetBuilds asks for: one builder per (sub)asset. Builder names SAssetBuilderInfo::Name; SubId 0 is the
// main asset.
struct SBuildRequest
{
	FStringView Builder;
	uint64 SubId = 0u;
};


/**
 * Raw's outputs (§7.11, §11.3: Header = the size, Data = the bytes unchanged) for Bytes, appended to Out: the one writer
 * of frt.Raw's format, which the Raw builder uses and a game builder producing frt.Raw records calls (Core-TestGame's
 * Test.Blob), so CRawType reads both alike. Defined by the Raw builder (Pipeline/Builders/RawBuilder.cpp, piece C6). Any
 * thread; a pure function of Bytes.
 */
FRT_CORE_API void WriteRawOutputs (std::span<const uint8> Bytes, SBuildOutputs& Out);

/**
 * The registrar member SGameTypeRegistrar::Builders (SBuilderRegistrar, Engine/GameTypes.h) for the module Context names:
 * its Register adds a game builder to the builder registry, owned by Context.Image and keyed with Context.CodeStamp
 * (decision 55), and CBuilderRegistry::ReleaseModule forgets it at the barrier. CGameModule calls it in dev builds only
 * (the member is null in Release). Context is kept by address until the module's registration returns. Defined in
 * Pipeline/BuilderRegistry.cpp (piece C6).
 */
[[nodiscard]] FRT_CORE_API SBuilderRegistrar MakeBuilderRegistrar (const reflect::SRegisterContext& Context);
SBuilderRegistrar MakeBuilderRegistrar (const reflect::SRegisterContext&& Context) = delete;
}
