#pragma once

#include <filesystem>
#include <optional>
#include <unordered_map>
#include <vector>

#include "CoreTypes.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Containers/String.h"
#include "Containers/StringMap.h"
#include "Diagnostics/Diagnostics.h"
#include "Hash/StableHash.h"
#include "Platform/FileSystem.h"
#include "Reflect/DataTree.h"


/**
 * What the importers of Assets/Pipeline/Importers share and nothing outside them uses: the singletons, the one
 * whole-file read that hashes in the same pass, diagnostics that name the file, and the resolution of a path a
 * source spells relative to its own folder. Internal to Core (not exported).
 */
namespace frt::assets::importers
{
// The singletons, in ImporterTable's order of the available rows.
[[nodiscard]] const IAssetImporter& GetTextureImporter () noexcept;
[[nodiscard]] const IAssetImporter& GetGltfImporter () noexcept;
[[nodiscard]] const IAssetImporter& GetLegacyMaterialImporter () noexcept;
[[nodiscard]] const IAssetImporter& GetLegacyInputImporter () noexcept;
[[nodiscard]] const IAssetImporter& GetRawImporter () noexcept;
// M9c's (decisions 9, 5 and 25): defined by the pieces that implement them (X: Texture.Psd and Texture.Krita; M:
// Model.Blender), and listed in GetAssetImporters as their rows become available.
[[nodiscard]] const IAssetImporter& GetPsdImporter () noexcept;
[[nodiscard]] const IAssetImporter& GetKritaImporter () noexcept;
[[nodiscard]] const IAssetImporter& GetBlenderImporter () noexcept;

// A diagnostic about In's file (Subject its mount path, File its source file), code 0 unless given.
[[nodiscard]] SDiagnostic MakeFileDiagnostic (
	const SAnalyzeInput& In,
	ESeverity Severity,
	FString Message,
	uint32 Code = 0u);

// The most a legacy text source (.frtmat.yml, .frtinputmap, .frtinputaction) is read whole for: real ones are a
// few KiB; anything bigger is misnamed, and up to 16 workers buffering it at once must not exhaust memory.
inline constexpr uint64 MaxSourceTextBytes = 16ull * 1024u * 1024u;

/**
 * The whole file in one stable pass (platform::ReadFileChunksStable), hashed with BLAKE3-160 as it is read
 * (the registry's content hash, the same as HashFileStable gives). A file larger than MaxBytes is not read: a
 * code-0 error says so (Analyze fails, the record stays). On anything but Stable, adds the error to Out (code 0),
 * sets Out.bSourceChanged for Changed, and returns nullopt.
 */
[[nodiscard]] std::optional<std::vector<uint8>> ReadWholeFileHashed (
	const SAnalyzeInput& In,
	SAnalyzeResult& Out,
	uint64 MaxBytes);

// The text of a file read with ReadWholeFileHashed, decoded as platform::ReadFileText's Detect decodes it (a BOM
// stripped, UTF-16 transcoded); nullopt (with an error in Out) for UTF-16 with an odd byte count.
[[nodiscard]] std::optional<FString> DecodeSourceText (
	std::vector<uint8>&& Bytes,
	const SAnalyzeInput& In,
	SAnalyzeResult& Out);

// Why a reference a source holds cannot become an edge, or nothing (empty) when it can.
enum class EReferenceProblem : uint8
{
	None,
	NotRelative,   // a URI scheme, a drive, a stream name (any ':'), or a leading '/' or '\'
	LeavesMount,   // a ".." climbs above the mount root
};

/**
 * The mount path that Reference, as written in the file at FileMountPath, names relative to the file's folder
 * (ResolveMountPath, '\' a separator too, ".." collapsed). Only folder-relative references resolve: the runtime
 * reads an absolute or drive path as a machine path, which no mount path names, and a URI scheme names no file.
 */
[[nodiscard]] std::optional<FString> ResolveRelativeReference (
	FStringView FileMountPath,
	FStringView Reference,
	EReferenceProblem* OutProblem = nullptr);
// The same against a folder (a mount root included) instead of a file's folder.
[[nodiscard]] std::optional<FString> ResolveFolderReference (
	FStringView FolderMountPath,
	FStringView Reference,
	EReferenceProblem* OutProblem = nullptr);

// "a reference that is not relative to the file's folder" and so on, for diagnostics.
[[nodiscard]] FStringLiteral DescribeReferenceProblem (EReferenceProblem Problem) noexcept;

/**
 * An importer's declaration that its record uses one of the file's own sub-assets (a model its mesh:#flat and the
 * materials it builds: its import table, M9a decision 21): a Hard | Declared edge from the record (FromSub 0) to the path
 * "<FileMountPath>#<Label>", FieldPath where the source names it. The store resolves the path to the sub-entry of that
 * label (a renamed one too: it keeps its old label's id), by path rather than by GUID, so neither a meta's GUID edit (a
 * re-evaluation without Analyze) nor a copy sharing the GUID can turn it to another record. The dev catalog follows it
 * (ForEachHardDependency: a Hard edge without Build), so a load of the record pins those sub-assets before its Finalize,
 * as the closure walk does for any hard dependency (§8.5 step 1); the cook's closure check reports no COOK001 for an edge
 * inside one file (Cooker.cpp step 4). ApplySubAssetOverrides drops one to a material the meta remaps (the record uses
 * the target, which the sub-entry's own Remap edge names, Hard then; a Remap of a sub-asset no such edge names, or of
 * one that is no material, leaves the edges as they are and pins nothing) and RemoveSubEntries one whose sub-entry the
 * Types filter removed.
 */
void AddOwnSubAssetEdge (SAnalyzeResult& Out, FStringView FileMountPath, FStringView Label, FString FieldPath);
// Whether Edge names the sub-entry Label of the file at FileMountPath by its path (AddOwnSubAssetEdge's target; the file
// part under the case fold the store finds a path by).
[[nodiscard]] bool NamesOwnSubAsset (const SEdgeDecl& Edge, FStringView FileMountPath, FStringView Label) noexcept;

// §3.6: a row key is [A-Za-z_][A-Za-z0-9_.-]{0,62}.
[[nodiscard]] bool IsValidRowKey (FStringView Key) noexcept;
// A `$id` pin's text, "$3f9c0a7e5d21b864" ('$' and 16 hex digits) -> the id; nullopt for anything else.
[[nodiscard]] std::optional<uint64> ParseRowIdPin (FStringView Text) noexcept;


/**
 * The rows of one table registered by key (§3.6, §4.3): the one rule the typed gatherer and the schema-free scan share,
 * so that a table keeps its RowIds whether its row type is registered or not (a table gathered schema-free while its
 * module is missing, then typed after a module load, keeps its SubIds). In order: the key pattern (IsValidRowKey), no key
 * twice under the portable fold (a case-only twin), the `$id` pin (PinnedId; a pin of 0 is 1) else MakeSubId("row:" +
 * key), no id twice (two pins, or a key whose hash is another row's pin). Each refusal is a ROW001 error in Out about
 * FieldPath ("Rows.<key>"; a malformed pin's at "Rows.<key>.$id", at the pin), and that row is not registered. A row's
 * value is a map of its fields or null (every default); anything else is a DATA009 error at the value, and that row is
 * not registered either (AcceptValue, between the key's checks and its id).
 */
class CTableRowIds
{
public:
	struct SRowId
	{
		uint64 SubId = 0u;
		bool bPinned = false;
	};


	explicit CTableRowIds (size_t Rows);

	// The key's checks: false after a ROW001 (the row is not registered).
	bool AcceptKey (
		FStringView Key,
		uint32 KeyLine,
		uint32 KeyColumn,
		FStringView FieldPath,
		const SAnalyzeInput& In,
		std::vector<SDiagnostic>& Out);
	// The row's value: false after a DATA009 (neither a map nor null: the row is not registered).
	bool AcceptValue (
		FStringView Key,
		reflect::HDataNode Value,
		FStringView FieldPath,
		const SAnalyzeInput& In,
		std::vector<SDiagnostic>& Out);
	// The row's id from its `$id` pin node (invalid or null: none) and its key; nullopt after a ROW001.
	std::optional<SRowId> AssignId (
		FStringView Key,
		uint32 KeyLine,
		uint32 KeyColumn,
		reflect::HDataNode Pin,
		FStringView FieldPath,
		const SAnalyzeInput& In,
		std::vector<SDiagnostic>& Out);

private:
	TStringMapIgnoreCase<FString> Keys;        // folded key -> the key as first written
	std::unordered_map<uint64, FString> Ids;   // id -> the key that has it
};
}
