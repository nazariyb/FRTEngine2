#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetTypes.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/RuleTypes.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Engine/GameTypes.h"
#include "Functional/FunctionRef.h"
#include "Hash/StableHash.h"


/**
 * The importers' Analyze step (design §5.5, §7.2, §7.11): per file, the facts the registry records without
 * building anything - the record's type, typed tags, sub-entries (glTF meshes, materials, images; table rows),
 * declared edges (glTF URIs, legacy texture paths, input actions, $asset references, a glTF model's own mesh and materials), companions (glTF buffers and unclaimed images: no edge, no record of their own)
 * and diagnostics. One importer per available row of ImporterTable: Texture, Model.Gltf, Material.Legacy,
 * Input.Legacy, Raw, Document (M5: `.frt` data assets and tables, DocumentImporter.h), DataTable.Csv (M5: CSV tables,
 * CsvTableImporter.h), Texture.Psd and Texture.Krita (M9c: `.psd`, `.kra` and `.ora`, PsdImporter.cpp and KritaImporter.cpp,
 * with the Texture importer's record and settings through Importers/TextureImport.h), and Model.Blender (M9c: `.blend`,
 * BlenderImporter.cpp, a Model.Gltf record whose labels come from its last export: its Analyze never starts Blender).
 *
 * A record's AnalyzeStamp is MakeAnalyzeStamp of the importer's AnalyzeVersion and the settings' AnalyzeHash, which covers
 * the Analyze-relevant settings: DataTable.Csv's four (how the file is read, which row type gathers it), and since M8 and
 * M9a every setting of Texture and of Model.Gltf (so a settings edit reaches the catalog's InputsOf and the build
 * service's fast path takes their steps), so an edit of one re-analyzes the files it applies to.
 *
 * Threading: importers are stateless singletons; Analyze is const and runs on CWorkerPool workers, many at once.
 * Everything here is std containers and FString (the CRT heap), never the engine's memory pool: the legacy readers
 * are ports of the runtime's line readers, not calls into them (those fill TArray-based structs). Nothing reads
 * or writes registry state; the owner thread commits what AppendRecordUpsert puts in a delta.
 *
 * What an importer reads: Texture a header prefix (stb_image's info functions on bytes, never a file name; since M9c a
 * Photoshop file's header sections as Texture.Psd reads them); Texture.Psd its header sections block header by block header
 * and the composite's compression field, in bounded ranges (Builders/PsdKernel.h); Texture.Krita the zip archive's directory
 * and the merged PNG's first decoded bytes (Pipeline/ZipRead.h; the whole entry only for a paletted PNG whose palette lies
 * past them, or a stream they do not decide); both stat the file before their first read and after their last;
 * Model.Blender the file's first bytes (its header, Importers/BlenderHeader.h) between two stats, and the label index's record
 * of its last export with the stats of the inputs it names (Tools/ToolLabelIndex.h);
 * Model.Gltf the JSON only (a .gltf whole, a .glb's JSON chunk alone - never its BIN chunk, never a buffer); the
 * legacy text formats whole. Importers that read the whole file (Material.Legacy, Input.Legacy, .gltf) hash it in
 * the same pass through platform::ReadFileChunksStable and return the hash in SAnalyzeResult::ContentHash, so the
 * registry need not read the file a second time.
 */
namespace frt::platform
{
struct SModuleImage;
}


namespace frt::reflect
{
class CDataTree;
struct SRegisterContext;
struct SValidateLookup;
}


namespace frt::assets
{
struct SAssetMeta;
class CTreeCache;
struct SDocumentTimings;


/**
 * What an Analyze may use beyond the file (M5): the rules engine's Types filter for the file's folder (the Document
 * importer routes a document whose type the filter excludes without parsing it, decision 3), the binary tree cache (§5.5:
 * a re-gather parses nothing), and the read-only registry lookups layer-2 validators make (SValidateContext::Lookup,
 * over the view the Analyze was issued under), and (M9c) the registry's mount table. Every member may be null: every type
 * included, no cache, no lookups, no table.
 * The registry fills one per file (RunAnalyze); it outlives the call. Game code reads the one it is handed and passes it on by
 * pointer (In.Context), never a copy or one of its own: the struct grows by appending within an ABI version (M9c's Mounts,
 * §14.7), so a copy made by code built before an append would hand Core fewer bytes than Core reads.
 */
struct SAnalyzeContext
{
	const void* FilterUser = nullptr;
	bool (*IsTypeIncluded)(const void* User, reflect::TypeId Type) = nullptr;
	CTreeCache* TreeCache = nullptr;
	const reflect::SValidateLookup* Lookup = nullptr;
	SDocumentTimings* Timings = nullptr;   // benchmarks: where the Document importer's Analyze spends its time
	// The registry's mount table (RunAnalyze's; appended, so the members before it keep their offsets), so an Analyze that
	// stats a file of another mount than its own - Model.Blender's check of the inputs a label index entry records (M9c
	// decision 28) - finds it in every host, AssetTool's included, where no process-wide table (paths::SetMountTable) is
	// installed. Immutable, and alive while the registry runs any Analyze, so every worker may read it. Null: none.
	const CMountTable* Mounts = nullptr;

	[[nodiscard]] bool Includes (reflect::TypeId Type) const
	{
		return IsTypeIncluded == nullptr || IsTypeIncluded(FilterUser, Type);
	}
};


/**
 * The file to analyze. FileMountPath is its mount path as spelled on disk ("/Project/Models/Duck/Duck.gltf");
 * Path the absolute path of the same file; SourceFile its path relative to its mount's owner root, '/' separated
 * ("Content/Models/Duck/Duck.gltf", "Core/Content/..."), which diagnostics carry as File (the diagnostics
 * convention: dumps never hold a machine path). FromMount makes all three from a mount and a mount path.
 */
struct SAnalyzeInput
{
	FString FileMountPath;
	std::filesystem::path Path;
	FString SourceFile;
	const SAnalyzeContext* Context = nullptr;   // null: as an SAnalyzeContext with every member null

	// nullopt when FileMountPath is not a well-formed file mount path of Mount.
	[[nodiscard]] FRT_CORE_API static std::optional<SAnalyzeInput> FromMount (
		const SMount& Mount,
		FStringView FileMountPath);
};


/**
 * What Analyze found. AssetType and Type are the record's asset type and reflected type (the importer's main type for
 * the file and that asset type's own reflected type, even when Analyze fails, so `type:Texture` still lists a texture
 * stb cannot read; a data asset: frt.DataAsset and its struct). Tags use exactly the tag keys of the reflected Type
 * (AssetTypes.h GetTagKeys). Sub-entries carry their label, SubId (MakeSubId of the label, or a row's pinned id), type
 * and tags; edges come from the record (FromSub 0) or one of those SubIds. Diagnostics name the file (Subject =
 * FileMountPath, or FileMountPath#label for a sub-entry; File = SAnalyzeInput::SourceFile).
 *
 * ContentHash: set when the importer read the whole file in one stable pass (else nullopt: the registry hashes
 * lazily if it needs to). bSourceChanged: the file changed while it was read (platform::EStableRead::Changed);
 * the result describes no version of the file, so the caller retries after the watcher's settle window rather
 * than committing it (committing it anyway records AnalyzeFailed, which a later change of the file repairs).
 */
struct SAnalyzeResult
{
	reflect::TypeId Type = reflect::InvalidTypeId;          // reflected; Invalid: frt.Unknown
	EAssetTypeIndex AssetType = EAssetTypeIndex::Invalid;   // Invalid: GetDefaultAssetType(Type)
	EImportStatus Status = EImportStatus::NotAnalyzed;
	ERecordFlags Flags = ERecordFlags::None;
	FString PrimaryName;   // set with ERecordFlags::Primary (input maps)
	std::vector<STagDecl> Tags;
	std::vector<SSubEntryDecl> SubEntries;
	std::vector<SEdgeDecl> Edges;
	std::vector<FString> Companions;   // mount paths, no duplicates
	std::vector<SDiagnostic> Diagnostics;
	std::optional<hash::SContentHash> ContentHash;
	bool bSourceChanged = false;
	// M5: the document was read through a FormerTypeName, a field's FormerName or an upgrader (the record is
	// ERecordFlags::LoadedThroughRedirect), and its computed tags wait for the main-thread step after the commit
	// (ERecordFlags::TagsPending: the type is not bWorkerConstructible).
	bool bThroughRedirect = false;
	bool bComputedTagsDeferred = false;
	// With bComputedTagsDeferred (the Document importer): the document's tree as gathered (upgraders applied) and its row
	// type (InvalidTypeId for a data asset), for the registry's main-thread step after the commit.
	std::shared_ptr<const reflect::CDataTree> DeferredTree;
	reflect::TypeId DeferredRowType = reflect::InvalidTypeId;
	// A table's row type once it is accepted, whether or not it has rows (GatherFromTree sets it); a producer that leaves it
	// out gives the record its first row's type. In what was tail padding, so that a game module built against module ABI v9
	// still agrees on the layout.
	reflect::TypeId RowType = reflect::InvalidTypeId;

	void Reset () noexcept { *this = SAnalyzeResult {}; }
};


/**
 * One importer (§7.2). GetInfo is its ImporterTable row. Analyze fills Out (which the caller reset and gave the main
 * type of the file) and returns false when the file cannot be analyzed - unreadable, not the format the importer reads,
 * changed while read - after adding a diagnostic saying why. Use AnalyzeFile rather than calling it directly: it applies
 * the conventions above.
 *
 * M6 (decision 3): GetBuilds names the builder of each (sub)asset Analysis found (the build service asks it, C6); Translate
 * is the importer's own step for formats a builder reads translated (DataTable.Csv returns the mapped tree, H6). Both
 * have defaults - no builds; Translate Failed - so the Analyze-only importers (Texture, Model.Gltf, the legacy material and
 * input ones) compile unchanged until their milestones. Module ABI v9 (decision 2): this vtable is frozen at v9, game
 * importers register through SGameTypeRegistrar::Importers (SImporterRegistrar, Engine/GameTypes.h; MakeImporterRegistrar
 * below), and a new virtual Core calls needs an ABI bump. The virtuals' signatures and order, SAnalyzeContext,
 * SAnalyzeInput, SAnalyzeResult and the types they hold are v9 layouts, pinned by Core-Test/Engine/GameModuleAbiTest.cpp.
 */
class IAssetImporter
{
public:
	virtual ~IAssetImporter () = default;
	[[nodiscard]] virtual const SImporterDesc& GetInfo () const noexcept = 0;
	virtual bool Analyze (const SAnalyzeInput& In, const SResolvedSettings& Settings, SAnalyzeResult& Out) const = 0;

	// The builder per (sub)asset of Analysis (appended to Out). Safe on workers.
	virtual void GetBuilds (const SAnalyzeResult& Analysis, std::vector<SBuildRequest>& Out) const
	{
		(void)Analysis;
		(void)Out;
	}

	// Only importers that declare a Translate step override it (a step like a builder's, through the same context). It reads
	// only its source and the files it names: GetUpstream and GetIntermediate answer it Missing, with BUILD001, so it never
	// returns NeedInputs (one that does fails, with BUILD001).
	virtual EBuildResult Translate (IBuildContext& Context, const SResolvedSettings& Settings, SBuildOutputs& Out) const
	{
		(void)Context;
		(void)Settings;
		(void)Out;
		return EBuildResult::Failed;
	}
};


/**
 * The registrar member SGameTypeRegistrar::Importers (SImporterRegistrar, Engine/GameTypes.h) for the module Context
 * names: its Register appends a game importer after Core's in the importer table (its extensions claimed like a row's),
 * owned by Context.Image. CGameModule calls it in dev builds only (the member is null in Release). Context is kept by
 * address until the module's registration returns. Defined in Pipeline/ImporterTable.cpp (piece C6).
 */
[[nodiscard]] FRT_CORE_API SImporterRegistrar MakeImporterRegistrar (const reflect::SRegisterContext& Context);
SImporterRegistrar MakeImporterRegistrar (const reflect::SRegisterContext&& Context) = delete;
// Forgets every game importer whose object lies in Image (the core release listener's ReleaseModule phase, beside
// CBuilderRegistry::ReleaseModule). Defined in Pipeline/ImporterTable.cpp (piece C6).
FRT_CORE_API void ReleaseGameImporters (const platform::SModuleImage& Image);

// Every importer with an Analyze implementation, in ImporterTable's order (the available rows).
[[nodiscard]] FRT_CORE_API std::span<const IAssetImporter* const> GetAssetImporters () noexcept;
// The implementation of an ImporterTable row; null for a row this build does not implement (bAvailable false).
[[nodiscard]] FRT_CORE_API const IAssetImporter* FindAssetImporter (const SImporterDesc& Importer) noexcept;
// By name under the portable fold; null when unknown or unavailable.
[[nodiscard]] FRT_CORE_API const IAssetImporter* FindAssetImporter (FStringView Name) noexcept;

/**
 * Runs the file's importer (Settings.Importer, as the rules engine resolved it) and fills Out: Status Analyzed or
 * AnalyzeFailed (the record is kept; a failure always carries an error with code 0, or a warning when the
 * runtime still reads the file), or ImporterUnavailable for a row without an implementation; NotAnalyzed when
 * Settings has no importer (an Unclaimed or Excluded file has no record). M9c (decisions 36 and 37): an importer that runs
 * an external tool (GetExternalTool) may set ImporterUnavailable itself - its tool is missing on this machine - and that
 * status is kept, whatever Analyze returned; any other importer's status is set from Analyze's result as above. Diagnostics
 * without a Subject or File get the file's. Returns whether Status is Analyzed, or an external tool's ImporterUnavailable
 * (the file is analyzed as far as this machine can). Safe on workers.
 */
FRT_CORE_API bool AnalyzeFile (const SAnalyzeInput& In, const SEffectiveFileSettings& Settings, SAnalyzeResult& Out);

/**
 * Removes the sub-entries whose type Keep rejects - the rules engine's Types filter after Analyze (§3.5.2: "an
 * excluded sub-asset type is not registered"; Keep = CRulesEngine::IsTypeIncluded with the file's folder scope) -
 * so the result stays consistent: an edge a removed sub-entry declared moves to the record (FromSub 0; the file
 * still reads that reference, so the dependency stays), an edge of the record naming a removed sub-entry by its path
 * (an importer's AddOwnSubAssetEdge) goes, and the diagnostics about a removed sub-entry (Subject
 * FileMountPath#label) go with it. A sub-entry removed by hand would leave edges from a SubId the record does not
 * declare, which the store drops with a contract violation. The caller does this before AppendRecordUpsert.
 */
FRT_CORE_API void RemoveSubEntries (
	SAnalyzeResult& Result,
	FStringView FileMountPath,
	TFunctionRef<bool(reflect::TypeId)> Keep);

/**
 * The entries { label, older label } of one meta's `SubAssets.Renamed`, in an order in which applying them one after the
 * other - the sub-asset of the label takes the older label's id, unless another has it - does what one map does: whoever has
 * the id that an entry wants has given it up before. The registry (ApplySubAssetOverrides) and the DataTable builder
 * (IBuildContext::GetSubAssetRenames) apply this list, so a table's rows have the ids the registry gives them. Entries that
 * have nothing to do with one another stay as they are. Of two that name the same older label the one whose label is first in
 * byte order comes first. In a circle (two names that changed places) one label comes twice: first with an older label that
 * no sub-asset has, to step aside, and last, a row's by its plain key, with its own.
 */
[[nodiscard]] FRT_CORE_API std::vector<std::pair<FString, FString>> OrderSubAssetRenames (
	std::vector<std::pair<FString, FString>> Renames);

/**
 * The file's meta `SubAssets` (§3.2, §4.3) over Analyze's sub-entries, after RemoveSubEntries and before
 * AppendRecordUpsert:
 * - Renamed (new label: old label): the sub-entry of the new label keeps the old label's id (MakeSubId of it), and
 *   the edges it declares move with it; an id that another sub-entry has, and keeps, is a warning and the rename is
 *   skipped. The entries are one map over the file's labels (OrderSubAssetRenames): their order means nothing, and
 *   names that moved on (A is B now, and B is C) or changed places leave each sub-entry its own id. The record's own use
 *   of one (AddOwnSubAssetEdge) whose new label has the id of another then names it by the old label, as a path leads to
 *   the sub-entry with the id of its label. A table row is named "row:<key>" there ("row:GoldPile": "row:Gold", §3.6: a
 *   CSV has no `$id`);
 * - Remap (label: external `$asset` reference): the sub-entry gains an edge to that asset, FieldPath
 *   "SubAssets.Remap.<label>" (an extracted material replacing an imported one is used where the model is). For a
 *   material the record imports - one its importer declared the record's own edge to (AddOwnSubAssetEdge: a model's
 *   import of its material) - the edge is Hard | Declared and the record's own edge goes, so the file's hard
 *   dependencies name the target in its place (M9a decisions 16, 21); for any other sub-asset (a material the record
 *   does not import, a model's mesh, which its Model builder never remaps) the edge is Declared alone and replaces
 *   nothing, so nothing loads the target for it;
 * - Overrides (label: settings): settings of that sub-asset's build; no sub-entry tag of M4 is a setting, so they only
 *   enter the AnalyzeStamp (Rules.h).
 * A label the file has no sub-entry for, and a malformed entry, is a warning (code 0) naming the meta (MetaFile, as
 * provenance names it) with its line: the rest applies. While the record's labels are unknown (bLabelsUnknown: the
 * caller's AreLabelsUnknown, taken before RemoveSubEntries) a label it has no sub-entry for is no warning (M9c, decision
 * 30). Safe on workers.
 */
FRT_CORE_API void ApplySubAssetOverrides (
	SAnalyzeResult& Result,
	const SAnalyzeInput& In,
	const SAssetMeta& Meta,
	FStringView MetaFile,
	bool bLabelsUnknown = false);
/**
 * Whether Analyze left the record's labels unknown (M9c, decision 30): no sub-entry, and LabelsPending (its export not made)
 * or ImporterUnavailable (its tool missing, or no implementation in this build). Taken before RemoveSubEntries, since a Types
 * filter that removes every sub-entry of a result with labels (an unavailable label index hit) makes it look the same.
 */
[[nodiscard]] FRT_CORE_API bool AreLabelsUnknown (const SAnalyzeResult& Result) noexcept;

/**
 * Appends the record of FileMountPath to Delta: an SRecordUpsert (Guid - the meta's; invalid: MakeProvisionalGuid of
 * the path, for a file with no meta yet -, Type, importer name, flags, cook rule, chunk, rule and authored labels from
 * Settings; status, AnalyzeStamp, tags, sub-entries, edges and companions from Result; aliases - the renamed sub-entries'
 * (AppendRenamedSubAliases), then Meta's Aliases - and Meta's FormerPaths, M4), then the file's Analyze problems - an SProblemsClear of the Analyze source at the file (its sub-entries'
 * subjects included), and one SProblemsSet per subject Result's diagnostics name - so problems an earlier Analyze
 * reported do not survive. File rows are the caller's (Result.ContentHash can fill the SFileUpsert). The rvalue
 * form moves Result's vectors instead of copying them. Severities are stored as given: the caller applies a rule
 * file's Validation: overrides to Result.Diagnostics first (CRulesEngine::ApplyValidation with the file's folder
 * scope), as it does for the scan's and RULE002 diagnostics.
 */
FRT_CORE_API void AppendRecordUpsert (
	const SAnalyzeResult& Result,
	const SEffectiveFileSettings& Settings,
	FStringView FileMountPath,
	SRegistryDelta& Delta,
	const SGuid& Guid = SGuid {},
	const SAssetMeta* Meta = nullptr);
FRT_CORE_API void AppendRecordUpsert (
	SAnalyzeResult&& Result,
	const SEffectiveFileSettings& Settings,
	FStringView FileMountPath,
	SRegistryDelta& Delta,
	const SGuid& Guid = SGuid {},
	const SAssetMeta* Meta = nullptr);

/**
 * The schema-free scan of §5.5 step 4 over a parsed document, run on every CDataTree an importer produces (the
 * legacy material and input trees in M3; the Document importer's from M5):
 * - every map with a `$asset` key is a reference (§4.4): `$asset` the GUID, `sub` an importer label (holds ':')
 *   or `$` + 16 hex digits (a native id), `row` a row key with an optional `id` pin (`$` + 16 hex), `path` the
 *   mount-path hint. It becomes an edge to SAssetId{GUID, SubId} with EDepFlags::Schemaless (plus Row for a row),
 *   FieldPath the map's path in the tree ("Icon", "Rows.Rifle556.Tracer"), TargetPath the hint when it is a
 *   well-formed mount path. A `$asset: null` is no reference; a malformed one is a warning and no edge.
 * - a document whose root has `$type: frt.DataTable` and a `Rows:` map gets one sub-entry per row (§3.6, §4.3):
 *   Label the row key, SubId its `$id` pin or MakeSubId("row:" + key), type frt.Unknown, flags Schemaless
 *   (+ PinnedId). Keys that break §3.6's pattern, case-only duplicates and SubId collisions are ROW001 errors and the
 *   row is skipped. References inside a row come from the row (FromSub = its SubId).
 * Appends to Out.Edges, Out.SubEntries and Out.Diagnostics; In names the file in diagnostics.
 */
FRT_CORE_API void GatherSchemaFree (const reflect::CDataTree& Tree, const SAnalyzeInput& In, SAnalyzeResult& Out);
}
