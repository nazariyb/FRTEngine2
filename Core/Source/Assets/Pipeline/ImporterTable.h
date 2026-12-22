#pragma once

#include <optional>
#include <span>
#include <vector>

#include "BuildConfig.h"
#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"

namespace frt::reflect
{
struct STypeInfo;
struct SRegisterContext;
}


/**
 * The importers the asset system knows (design §3.5.2-§3.5.3 "extension claims live in code", §7.2, §7.11):
 * their names, the extensions they claim, the version of their Analyze step, their main type and their
 * settings type. Data only - the Analyze code lives with each importer - and one immutable static table, so
 * the rules engine (validating `Importer:`, `For:` and preset names), discovery and the importers' workers read
 * it without a lock.
 *
 * Every importer of the v1 design is named, available or not. Naming an unavailable one in a rule file is
 * not RULE001; its files are Unclaimed because FindImporterForFile skips it.
 *
 * Settings (§7.5; M5 decision 8): one reflected type of role ImporterSettings per settings struct (frt.TextureSettings,
 * frt.GltfSettings, frt.CsvTableSettings, frt.BlenderSettings: RegisterImporterSettingsTypes, the last of Core's types),
 * named by each row's SettingsType. Texture.Psd and Texture.Krita share Texture's type; Model.Blender's frt.BlenderSettings
 * derives from Model.Gltf's frt.GltfSettings (M9c decision 31: its base's three fields first, at their indices, then its
 * own four; §3.5.2 "settings are typed by importer"). The rules engine, the meta's Settings and `explain` read a type
 * through GetSettings: its fields - a base's first, each type's in declaration order - with their C++ defaults as
 * rule-file text, read from the type registry (there is no second table of settings). A field marked EFieldFlags::AnalyzeRelevant (meta::AnalyzeRelevant) enters the AnalyzeHash, so an
 * edit of it re-analyzes the file: the four fields of frt.CsvTableSettings are, since M8 every field of
 * frt.TextureSettings (decision 25: its Analyze declares the `Variants` sub-assets, and a settings edit must reach the
 * catalog's InputsOf so a loaded texture reloads), and since M9a every field of frt.GltfSettings (decision 11: a
 * settings edit reaches InputsOf, and the build service's main-thread fast path takes a model's steps).
 */
namespace frt::assets
{
/**
 * One field of an importer's settings type, as the rules engine reads and writes it: a view of the reflected field
 * (CTypeRegistry's copy: Name and EnumValues point into registry storage, which lives as long as the process). Kind says
 * how its text is read and written (Enum, Int64 for any integer but UInt64, Double for float and double, Bool, String);
 * Default is the C++ default as rule-file text (FormatSettingDefault: "Srgb", "0", "1", ""); EnumValues are an Enum
 * field's entry names in declaration order; bAnalyzeRelevant is the field's EFieldFlags::AnalyzeRelevant. EnumType is an
 * Enum field's reflected enum (InvalidTypeId for every other kind), through which the rules engine also reads its entries'
 * former names (reflect::FindEnumEntry; M6 decision 8); it sits in the padding after bAnalyzeRelevant, so no offset of the
 * v9 layout moved (an S0 amendment of piece X6).
 */
struct SSettingsField
{
	FStringView Name;
	ETagType Kind = ETagType::None;
	FString Default;
	std::span<const FStringView> EnumValues;
	bool bAnalyzeRelevant = false;
	reflect::TypeId EnumType = reflect::InvalidTypeId;
};

/**
 * An importer's settings type as GetSettings derives it from the type registry. Name is the first importer of the table
 * that uses it ("Texture", "Model.Gltf", "DataTable.Csv"): rule-file messages, presets and `explain` print it. TypeName
 * is the reflected type's name and Type its id (what a typed settings instance is built from, M6 Translate). One schema
 * per type, so two importers with the same type share the same pointer. bAllAnalyzeRelevant: every field is
 * AnalyzeRelevant, so the record's AnalyzeStamp covers every resolved setting and an unchanged stamp means unchanged
 * settings - what lets the build service's main-thread fast path take a settings-bearing importer's step (M8 decision 25);
 * computed by GetSettings' schema build. It sits in the padding after Type, so no offset of the v9 layout moved (an S0
 * declaration of M8 piece S0b).
 */
struct SSettingsSchema
{
	FStringView Name;
	FStringView TypeName;
	reflect::TypeId Type = reflect::InvalidTypeId;
	bool bAllAnalyzeRelevant = false;
	std::span<const SSettingsField> Fields;
};

/**
 * One importer. Extensions start with '.' and may have several dots (".frtmat.yml"). AnalyzeVersion is a
 * constant made with `FRT.bat assets newguid`, never a build stamp: a new GUID re-analyzes every file the
 * importer claims, on every machine. SettingsType names the reflected settings type; empty for an importer without
 * settings.
 */
struct SImporterDesc
{
	FStringLiteral Name;
	std::span<const FStringLiteral> Extensions;
	SGuid AnalyzeVersion;
	EAssetTypeIndex MainType;                       // the main record's asset type (its reflected type: GetReflectedTypeOf)
	FStringLiteral SettingsType;
	bool bAvailable;

	// The importer's settings type read from the type registry (one schema per type, built by
	// RegisterImporterSettingsTypes; a lock-free read on any thread); null for an importer without settings, or before
	// RegisterCoreTypes ran.
	[[nodiscard]] FRT_CORE_API const SSettingsSchema* GetSettings () const noexcept;

	// The main record's type for a file this importer reads: MainType, except where one extension decides
	// otherwise (Input.Legacy: .frtinputmap is an frt.InputActionMap, .frtinputaction an frt.InputAction).
	// The file name's extension is matched like FindImporterForFile does.
	[[nodiscard]] FRT_CORE_API EAssetTypeIndex GetMainType (FStringView FileName) const noexcept;
};

// Every importer, available ones first, in a fixed order.
[[nodiscard]] FRT_CORE_API std::span<const SImporterDesc> GetImporters () noexcept;

/**
 * A Core importer row's columns beyond SImporterDesc, whose layout is module ABI (v9) and stays as it is (M9a decision 12):
 * Importer is the row's name; TranslateBuilder names the Assets/BuilderVersions.inl row whose version keys the importer's
 * cached Translate step (DDC bucket Intermediate, read by builders through IBuildContext::GetIntermediate), or is empty for
 * an importer whose builders read no intermediate. Only Core rows have one (not module ABI): `Model.Gltf` from M9a;
 * DataTable.Csv keeps its in-process Translate call until M10's DataTable bump moves it onto the step. ExternalTool (M9c
 * decision 51) names the external tool of the code list (Assets/Tools/ExternalTools.h) the importer's Translate runs through
 * IBuildContext::RunTool ("Blender" for Model.Blender), or is empty; readers ask GetExternalTool, never the column.
 */
struct SImporterTableRow
{
	FStringLiteral Importer;
	FStringLiteral TranslateBuilder;
	FStringLiteral ExternalTool;
};

// The Core row of the importer named Importer (portable fold), unavailable ones included; null for a game importer's name
// and an unknown one. Any thread.
[[nodiscard]] FRT_CORE_API const SImporterTableRow* FindImporterTableRow (FStringView Importer) noexcept;

/**
 * The builder name of Importer's Translate step: its Core row's TranslateBuilder, else the test seam's for the importer
 * that seam names (SetTranslateRowForTest); empty when it has none. Any thread.
 */
[[nodiscard]] FRT_CORE_API FString GetTranslateBuilder (const SImporterDesc& Importer);

/**
 * The external tool Importer's Translate runs (M9c decision 51): its Core row's ExternalTool, else the tool the test seam
 * names for the importer that seam names (SetTranslateRowForTest's ExternalTool); empty when it runs none. The one reader of
 * the column: the per-tool admission and the Tool key record (the build service), the record stamp (MakeRecordAnalyzeStamp),
 * the plan (GetRecordBuildPlan) and the tool importers ask it. The view is of static storage, or of the seam's, which a
 * seam change retires and never frees, so a reader on any thread keeps it valid. Any thread.
 */
[[nodiscard]] FRT_CORE_API FStringView GetExternalTool (const SImporterDesc& Importer);

#if FRT_WITH_DEV_TOOLS
struct SBuilderKeyVersion;

/**
 * Tests (M9a decision 12; P9's before K9b's Translate:Model.Gltf row exists): the importer named Importer - a Core row or a
 * test's game importer - gets a Translate step through TranslateBuilder, keyed with Version as if TranslateBuilder were a
 * row of Assets/BuilderVersions.inl (the step's version lookup asks FindTranslateRowForTest for a name the table lacks, and
 * refuses one neither answers with BUILD003), and, when ExternalTool is not empty, that external tool (GetExternalTool; M9c
 * decision 51) as if its row named it. An empty Importer withdraws the seam. One seam at a time; main thread, while nothing
 * builds (a replaced seam is retired, never freed: a registry or build worker still reading it reads what it was). Dev only.
 * CScopedTranslateRowForTest withdraws it at the end of its scope.
 */
FRT_CORE_API void SetTranslateRowForTest (FStringView Importer, FStringView TranslateBuilder, const SBuilderKeyVersion& Version,
	FStringView ExternalTool = {});
// The version the seam gives TranslateBuilder (exact, case-sensitive: names are key content); false when no seam names it.
[[nodiscard]] FRT_CORE_API bool FindTranslateRowForTest (FStringView TranslateBuilder, SBuilderKeyVersion& Out);

// SetTranslateRowForTest for a scope: its destructor withdraws the seam.
class FRT_CORE_API CScopedTranslateRowForTest
{
public:
	CScopedTranslateRowForTest (FStringView Importer, FStringView TranslateBuilder, const SBuilderKeyVersion& Version,
		FStringView ExternalTool = {})
	{
		SetTranslateRowForTest(Importer, TranslateBuilder, Version, ExternalTool);
	}
	~CScopedTranslateRowForTest ();

	CScopedTranslateRowForTest (const CScopedTranslateRowForTest&) = delete;
	CScopedTranslateRowForTest& operator= (const CScopedTranslateRowForTest&) = delete;
};
#endif

// By name under the portable fold ("Texture", "model.gltf"); unavailable importers included. Null if unknown.
[[nodiscard]] FRT_CORE_API const SImporterDesc* FindImporter (FStringView Name) noexcept;

// The available importer that claims the file's extension: the longest claimed extension the name ends with,
// under the portable fold (".frtmat.yml" before a shorter claim), with at least one character before it
// (a dot-name such as ".png" claims nothing). Null when no available importer claims it. FileName may be
// a bare name or a path; only its end is read.
[[nodiscard]] FRT_CORE_API const SImporterDesc* FindImporterForFile (FStringView FileName) noexcept;

// The stem of a file name (§10.2; M5 decision 21), the record's $Name and a primary asset's name: the name up to its
// first dot ("Wood.frtmat.yml" -> "Wood", "Ammo.table.csv" -> "Ammo", "Rock.Albedo.png" -> "Rock"). Leading dots belong
// to the name (".gitkeep" stays ".gitkeep", ".hidden.png" is ".hidden"). Views LeafName.
[[nodiscard]] FRT_CORE_API FStringView GetAssetStem (FStringView LeafName) noexcept;

// The index of the settings field named Name in Schema (portable fold), or -1.
[[nodiscard]] FRT_CORE_API int32 FindSettingsField (const SSettingsSchema& Schema, FStringView Name) noexcept;

// Registers the importers' settings types (frt.TextureSettings, frt.GltfSettings, frt.CsvTableSettings and their enums, then
// frt.BlenderSettings, M9c) as Core types and builds their schemas (GetSettings). reflect::RegisterCoreTypes calls it last,
// after every other Core type, so no earlier TypeId moves. A settings type the rules engine cannot read is fatal, in every
// build, and so is a derived one whose schema does not start with its base's fields at their indices (M9c decision 31).
// Main thread; idempotent.
FRT_CORE_API void RegisterImporterSettingsTypes ();

// Tests (piece X6): GetSettings also answers, for an importer whose SettingsType names it, the schema of the registered
// ImporterSettings struct TypeName (a test's own type, built as Core's are and fatal for one the rules engine cannot read),
// named ImporterName (empty: TypeName) as Core's schemas are named by their first importer; an empty TypeName withdraws
// it. Main thread, while nothing resolves settings; withdraw it before the type is released.
FRT_CORE_API void SetSettingsTypeForTest (FStringView TypeName, FStringView ImporterName = FStringView());

// A settings field's value at Address (a field of Type) as rule-file text, written as the rules engine normalises a
// value: an enum's entry name, a whole number, a float's or a double's shortest round-trip spelling (FString::FromNumber of
// the field's own type), true or false, the string itself. nullopt for a kind no setting can have: UInt64 (a rule's
// whole number is an int64), a container, a struct, a reference, a custom value, or an enum value no entry names.
[[nodiscard]] FRT_CORE_API std::optional<FString> FormatSettingDefault (const reflect::STypeInfo& Type, const void* Address);


// Where an effective value came from (design §3.5.2 "Provenance"): File per the diagnostics convention (the
// rule file relative to its mount's owner root, '/' separated: "Config/Assets.yml",
// "Content/Environment/Foliage/Assets.yml"), its 1-based Line, and the index of the `Rules:` entry that set
// it (-1 = not from a `Rules:` entry: an importer default, a preset definition, a Scan list). An empty File
// is the importer's default.
struct SProvenance { FString File; uint32 Line = 0; int32 RuleIndex = -1; };

// One field's effective value: Field indexes the schema's Fields, Text is its value as rule-file text.
struct SSettingValue { uint16 Field = 0; FString Text; SProvenance Source; };

/**
 * A file's resolved importer settings: every field of Table present, defaults included, in field order.
 * AnalyzeHash covers the Analyze-relevant fields only - XXH3 of their name/value pairs in field order - so it
 * is 0 for a type without such fields.
 */
struct SResolvedSettings { const SSettingsSchema* Table = nullptr; std::vector<SSettingValue> Values; uint64 AnalyzeHash = 0; };

// The effective text of the field named Name (portable fold); empty when Settings has no such field.
[[nodiscard]] FRT_CORE_API FStringView FindSettingValue (const SResolvedSettings& Settings, FStringView Name) noexcept;

/**
 * A record's AnalyzeStamp (§5.2 ASSETS): XXH3_64 (seed 0) over the 16 bytes of AnalyzeVersion followed by
 * AnalyzeHash in little-endian, and then, when ToolTerm is not 0, ToolTerm in little-endian (M9c decision 38). A file is
 * re-analyzed when its stamp changes: a new importer version, a changed Analyze-relevant setting, or a change of its tool's
 * availability (or of why it is unavailable). ToolTerm 0 gives the stamp without a tool term exactly, as every importer
 * without an external tool has it.
 */
[[nodiscard]] FRT_CORE_API uint64 MakeAnalyzeStamp (const SGuid& AnalyzeVersion, uint64 AnalyzeHash, uint64 ToolTerm = 0u) noexcept;

/**
 * The one AnalyzeStamp of a record of Importer whose resolved settings hash to AnalyzeHash (M9c decision 38): the upsert's
 * (AppendRecordUpsert), the registry's re-analyze decision and the build service's resolved stamp, which feeds BuildState's
 * comparisons, all compute it here. Its ToolTerm is the availability of Importer's external tool (GetExternalTool,
 * CExternalTools::GetStatus), never its version: 1 available; unavailable, 2 for the plain "not found" (an empty Reason) and
 * 2 plus half a hash of the Reason otherwise (the cross-piece review's unavailable-2: IMP010's text follows the reason), so a
 * scan re-analyzes a tool-backed file when the tool appears or goes, or is missing for another reason, and no other file; 0
 * for an importer without one. Any thread.
 */
[[nodiscard]] FRT_CORE_API uint64 MakeRecordAnalyzeStamp (const SImporterDesc& Importer, uint64 AnalyzeHash);


/**
 * Game importers (M6 decision 2; piece C6): a module's IAssetImporters, registered through SGameTypeRegistrar::Importers
 * (MakeImporterRegistrar, Pipeline/Importers/AssetImporter.h) and appended after Core's rows. FindImporter and
 * FindImporterForFile see them - by name after every Core row, and by extension like a row appended to the table (a longer
 * claim wins; Core's wins a tie) - and the core release listener forgets them at their module's barrier
 * (ReleaseGameImporters). Fixed storage, read without a lock on any thread; registrations and releases run on the main
 * thread while no worker analyzes (before a host's registry starts, or after a barrier drained the pool). A game
 * importer's SImporterDesc is its own (GetInfo) and lives with its module: hold none across a barrier.
 */
class IAssetImporter;
struct SAnalyzeResult;
struct SBuildRequest;

// §7.11's builder names, which Core's importers name in GetBuilds and their builders register as.
inline constexpr FStringLiteral DataAssetBuilderName = "DataAsset";
inline constexpr FStringLiteral DataTableBuilderName = "DataTable";

// A module's importer, owned by Context.Image. Refused (false, a Warning naming the module) for an empty name, a zero
// AnalyzeVersion, an extension without a leading '.', a name another importer has, or a full table. Main thread.
FRT_CORE_API bool RegisterGameImporter (const IAssetImporter& Importer, const reflect::SRegisterContext& Context);
// Removes Importer (tests); false when it is not registered. Main thread.
FRT_CORE_API bool UnregisterGameImporter (const IAssetImporter& Importer);
// The game importer whose GetInfo() is Desc; null for Core's rows and unknown descs. Any thread.
[[nodiscard]] FRT_CORE_API const IAssetImporter* FindGameImporter (const SImporterDesc& Desc) noexcept;
[[nodiscard]] FRT_CORE_API uint32 GetGameImporterCount () noexcept;
// The implementation behind Desc: a game importer's, else Core's (FindAssetImporter); null for an unavailable row.
[[nodiscard]] FRT_CORE_API const IAssetImporter* FindImporterImplementation (const SImporterDesc& Desc) noexcept;

/**
 * The builds of a record (§7.2): Importer's GetBuilds over Analysis (the build service reconstructs it from the record:
 * type, asset type, status, sub-entries). Every importer names its own, Core's and a game module's alike (M7 decision 21),
 * and one that names none has none: Raw -> Raw; Document -> the routed asset type's DocumentBuilder (DataAsset, DataTable,
 * Material); DataTable.Csv -> DataTable; Material.Legacy none since M7's piece C7d (Analyze only, M7 decision 15);
 * Texture -> Texture for the asset and for each variant:<Space> sub-asset (M8 decisions 22, 26); Model.Gltf none until
 * M9a's piece K9b, then Model for the asset, Mesh for its mesh:#flat and Material for each material: entry Assimp imports
 * (M9a decisions 9, 10, 17; none for image:, a glTF-native mesh: or a material Assimp does not import); Input.Legacy none
 * until M10. Appends to Out. Any thread.
 */
FRT_CORE_API void GetImporterBuilds (const SImporterDesc& Importer, const SAnalyzeResult& Analysis, std::vector<SBuildRequest>& Out);
}
