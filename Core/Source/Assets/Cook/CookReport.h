#pragma once

#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"


/**
 * A cook's report (AssetManager-Design §11.5, §11.7; M6 decisions 32, 34, M8 decisions 29, 30, M9a decision 38; pieces I6,
 * I8, I9):
 * `Local/Cooked/<Target>/Metadata/CookReport.json`, what `assets size` renders and `assets why` reads the instigator chains
 * from. Per cooked asset (a cooked sub-asset, a texture's `variant:`, its own entry, its path "file#label") its id, GUID,
 * mount path, asset type and type, chunk, chunk count, raw and stored sizes and its chunk file's size, its first instigator
 * chain and the rule that set its cook rule; the references to kinds the cook does not convert yet, which the packager
 * copies raw (`raw`, with the asset and field that reference them: input maps and actions from M9a, when models and meshes
 * became cooked; models, meshes and input in M8); the assets the target excludes; totals per asset type and per chunk; the
 * 50 largest assets by stored bytes. From M8 the per-type totals include frt.Texture: its raw bytes are the RGBA8 mip
 * chains in the GPU copy layout (each chunk's footprint total), its stored bytes those after zstd where it saved 5% or
 * more (§11.7's size model). From M9a they include frt.Model (a Header: its import table and material index list) and
 * frt.Mesh (a Header with its section table, then the Vertices, Indices and RtVertices streams, 72, 4 and 28 bytes a
 * record, no RtVertices for a target without an RHI; M9a decision 20), each a sub-asset `file#mesh:#flat` of its model, and
 * a model's `material:` sub-assets count as frt.Material.
 *
 * Deterministic: no time, no absolute path, no machine name; every list in a fixed order (assets and excluded by mount path
 * in byte order, raw references by target then referrer then field, totals by name and number, the largest by stored bytes
 * then mount path), so two cooks of the same inputs write the same bytes. One JSON object, one list element per line.
 * Read back through reflect::ParseJson (Reflect/DataTreeJson.h, the engine's one JSON reader).
 */
namespace frt::assets
{
inline constexpr uint32 CookReportFormat = 1u;
inline constexpr uint32 CookReportLargestCount = 50u;

struct SCookReportAsset
{
	FString Id;              // 16 hex digits
	FString Guid;            // 32 hex digits
	FString Path;            // mount path ("file#label" for a cooked sub-asset)
	FString AssetType;       // frt.Raw, frt.Texture
	FString Type;            // the reflected type
	uint32 Chunk = 0u;       // the chunk it is cooked into (§11.2): 0 in M6 (decision 32), whatever a rule's Chunk: says
	uint32 Chunks = 0u;
	uint64 RawBytes = 0u;
	uint64 StoredBytes = 0u;
	uint64 FileBytes = 0u;   // its chunk file
	FString Instigator;      // the first instigator chain ("AllIncluded", "Always (Config/Assets.yml:4)", ...)
	FString RuleSource;      // where its cook rule came from ("default", "Config/Assets.yml:4 (rule 2)", a meta)
	// M9c decision 41: the external tool's version its Translate step was keyed with (the KeyBlob's Tool record,
	// CBuildService::GetTranslateToolVersion), for a main asset of a tool importer; empty otherwise, and then not written, so a
	// report without a tool-built asset stays byte-identical (no CookReportFormat bump: a reader that does not know the key
	// ignores it).
	FString ToolVersion;
};

struct SCookReportRaw
{
	FString Path;            // the referenced asset, copied raw by the packager
	FString AssetType;
	FString From;            // the cooked asset that references it
	FString Field;
};

struct SCookReportExcluded
{
	FString Path;
	FString AssetType;
	FString Reason;          // "the Texture builder needs an RHI", "Cook: Never (Config/Assets.yml:7)"
};

struct SCookReport
{
	uint32 Format = CookReportFormat;
	FString Target;
	FString CookId;          // 40 hex digits
	bool bDevelopmentContent = false;
	std::vector<SCookReportAsset> Assets;
	std::vector<SCookReportRaw> Raw;
	std::vector<SCookReportExcluded> Excluded;
};

// A totals row (per asset type, or per chunk with Name its number).
struct SCookReportTotal
{
	FString Name;
	uint32 Assets = 0u;
	uint64 RawBytes = 0u;
	uint64 StoredBytes = 0u;
	uint64 FileBytes = 0u;
};

// The report's per-type and per-chunk totals and its largest assets (the order the file lists them in).
[[nodiscard]] FRT_CORE_API std::vector<SCookReportTotal> GetCookReportTypeTotals (const SCookReport& Report);
[[nodiscard]] FRT_CORE_API std::vector<SCookReportTotal> GetCookReportChunkTotals (const SCookReport& Report);
[[nodiscard]] FRT_CORE_API std::vector<const SCookReportAsset*> GetCookReportLargest (const SCookReport& Report, uint32 Count);

// Sorts the report's lists into the file's order (see above); WriteCookReport does it on a copy.
FRT_CORE_API void SortCookReport (SCookReport& Report);
// The bytes of CookReport.json.
[[nodiscard]] FRT_CORE_API FString WriteCookReport (const SCookReport& Report);
// Reads CookReport.json's text back; false, with the reason, when it is not one (or of another format).
FRT_CORE_API bool ReadCookReport (FStringView Text, SCookReport& Out, FString* OutError = nullptr);
}
