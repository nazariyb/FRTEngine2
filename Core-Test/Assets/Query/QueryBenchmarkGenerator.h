#pragma once

// The §5.11 benchmark generator (G3, converted in M5 by I5): a synthetic project committed through the real registry
// store, so every number is measured on the exact §5.2 schema - FILES, ASSETS, SUBENTRY, the per-type column tables and
// NAMES interning - rather than a thin stand-in.
//
// Tables are real frt.DataTable records (primary, alias DataTable) whose rows are sub-entries of a reflected row type,
// Bench.Row: exactly the five Int64 fields M3's stand-in had (MeshCount, MaterialCount, ImageCount, VertexCount,
// TriangleCount), every field a column, so the M3/M4 figures stay comparable byte for byte. The bench types are
// registered through CBenchTypes (CScopedTestTypes, every configuration, Release included); while they are not
// registered the generator falls back to M3's stand-in (frt.Unknown tables, frt.Model rows), which the tests outside
// this folder that call it without the types still get.
//
// Content, per asset index (records are independent of the chunking: each draws from a hash of its index):
//  - textures (50%): Width/Height in {64 .. 8192}, Channels 3/4, HasAlpha; 0.5% carry an Analyze warning;
//  - legacy materials (20%): fourteen Build|Path texture edges (every 20th material uses texture 0; 1% of the
//    edges name a texture that does not exist), 30% flagged LegacyReferences;
//  - glTF models (10%): two mesh and two material sub-entries, a .bin companion and its edge, a Hard edge from
//    each material sub-entry and eight more from the model to materials;
//  - input actions (4%, three Path edges to other actions) and primary input maps (1%, Actions, four edges);
//  - raw audio files (15%);
//  - tables: Rows / 500 of them (taken from the asset count), 500 rows each, one Schemaless edge per row to a
//    texture (the stand-in's edge, kept so the bytes stay comparable);
//  - data assets (SGeneratorSpec::DataAssets, taken from the asset count, default 0 so no figure moves): Bench.Weapon
//    records, primary (alias BenchWeapon), with every field a column (Damage, Rate, Modes, the computed DPS), a soft
//    texture edge and a name edge to a table row (DataTable:<table>#Row_<n>, so the row referrer index is exercised).
// Paths are /Project/<Category>/<Theme>/S<n>/<Prefix>_<Theme>_<Word>_<k>.<ext>, about 48 files per folder; every
// record carries one or two rule labels.

#include <functional>
#include <memory>
#include <vector>

#include "Assets/AssetRef.h"
#include "Assets/Registry/RegistryStore.h"
#include "Containers/Array.h"
#include "Containers/String.h"
#include "Reflect/ReflectMacros.h"


namespace frt::assets::query_bench
{
// ---- The bench types (registered by CBenchTypes) ----


// The stand-in's row, reflected: five Int64 fields.
struct SBenchRow
{
	int64 MeshCount = 0;
	int64 MaterialCount = 0;
	int64 ImageCount = 0;
	int64 VertexCount = 0;
	int64 TriangleCount = 0;
};


enum class EBenchKind : uint8
{
	Common,
	Rare,
	Epic,
	Legendary
};


// A richer row, measured once and reported (not budgeted): an enum, a name, a float, a row and an asset reference. Next
// names the next rich row of its table, so it is a row reference to this very type (REF003 compares the two, K5).
struct SBenchRichRow
{
	EBenchKind Kind = EBenchKind::Common;
	FString Tier;
	float Weight = 1.f;
	assets::TSoftRowRef<SBenchRichRow> Next;
	assets::TSoftAssetRef<graphics::STexture> Icon;
};


// A data asset whose computed tag and validator need a typed instance it cannot build on a worker (a TArray field:
// not bWorkerConstructible), so its computed columns take the deferred main-thread path (decision 11).
struct SBenchWeapon
{
	float Damage = 10.f;
	float Rate = 600.f;
	TArray<int32> Modes;
	assets::TSoftAssetRef<graphics::STexture> Icon;
	assets::TSoftRowRef<SBenchRow> Ammo;
};


// A row type of the same kind (a TArray field, a computed tag, a validator).
struct SBenchRowDeferred
{
	int64 Damage = 1;
	TArray<int32> Tags;
};


[[nodiscard]] double ComputeBenchDps (const SBenchWeapon& Weapon);
[[nodiscard]] int64 ComputeBenchTagCount (const SBenchRowDeferred& Row);


/**
 * The bench types in the process-wide type registry for a scope (test::CScopedTestTypes): Bench.Row, Bench.RichRow,
 * Bench.Weapon, Bench.RowDeferred. Order: the TypeIds they get in a fresh process follow it; bShifted registers a
 * padding type first, so every bench TypeId differs from the unshifted order's in a process that has not seen them
 * (the snapshot type-remap benchmark; in one process a released name rebinds its old TypeId). Declare it after
 * FRT_TEST_MEMORY_POOL: the TArray types' default instances are made at finalize.
 */
class CBenchTypes
{
public:
	explicit CBenchTypes (bool bShifted = false);
	~CBenchTypes ();
	CBenchTypes (const CBenchTypes&) = delete;
	CBenchTypes& operator= (const CBenchTypes&) = delete;

	[[nodiscard]] bool IsRegistered () const noexcept;

	reflect::TypeId Row = reflect::InvalidTypeId;
	reflect::TypeId RichRow = reflect::InvalidTypeId;
	reflect::TypeId Weapon = reflect::InvalidTypeId;
	reflect::TypeId RowDeferred = reflect::InvalidTypeId;

private:
	struct SImpl;
	std::unique_ptr<SImpl> Impl;
};


// The row type tables take.
enum class EBenchRows : uint8
{
	Row,           // Bench.Row (the budgeted rows)
	RichRow,       // Bench.RichRow (reported once)
	RowDeferred,   // Bench.RowDeferred (a deferred type: the table edit row)
};


struct SGeneratorSpec
{
	uint32 Assets = 10000u;   // asset records, tables and data assets included
	uint32 Rows = 0u;         // table rows (sub-entries), 500 per table
	uint32 DataAssets = 0u;   // Bench.Weapon records (needs CBenchTypes; 0 keeps every M3/M4 figure)
	EBenchRows RowType = EBenchRows::Row;
	uint32 Seed = 20261026u;
	uint32 ChunkWeight = 50000u;   // records + sub-entries per committed delta
	// M4 (edit [63]): every asset record gets a meta - its GUID, its file's meta columns (Paired), a FILES row of class
	// Meta beside it and a METAS copy of the meta's canonical text (EmitMeta: the GUID, the importer, the labels).
	bool bMetas = false;
};


struct SGeneratorReport
{
	uint32 Textures = 0u;
	uint32 Materials = 0u;
	uint32 Models = 0u;
	uint32 Actions = 0u;
	uint32 Maps = 0u;
	uint32 Raws = 0u;
	uint32 Tables = 0u;
	uint32 Rows = 0u;
	uint32 DataAssets = 0u;
	uint32 Metas = 0u;
	uint64 MetaBytes = 0u;   // the copies' bytes, all of them
	uint32 Commits = 0u;
	double CommitMilliseconds = 0.0;   // every Commit, publication included
	double BuildMilliseconds = 0.0;    // generating the deltas
	bool bRealRows = false;            // the rows are of a reflected bench type (CBenchTypes registered), not the stand-in
};


// Commits the generated project into an empty store (mounts included). A store that holds records already
// gets the same records again (re-upserts).
SGeneratorReport Generate (CRegistryStore& Store, const SGeneratorSpec& Spec);


// One generated Bench.Row's values, as the generator draws them.
struct SGeneratedRow
{
	int64 MeshCount = 0;
	int64 MaterialCount = 0;
	int64 ImageCount = 0;
	int64 VertexCount = 0;
	int64 TriangleCount = 0;
};


// How many generated rows of Spec satisfy Predicate, from the generator's draws alone (no store): what a row query's
// Matched must equal.
[[nodiscard]] uint32 CountGeneratedRows (
	const SGeneratorSpec& Spec,
	const std::function<bool(const SGeneratedRow&)>& Predicate);

// Mount paths the benchmarks query by (k: the category-local index).
FString GetTexturePath (uint32 K);
FString GetMaterialPath (uint32 K);
FString GetModelPath (uint32 K);
FString GetTablePath (uint32 K);
FString GetDataAssetPath (uint32 K);
// The stem of table K (its primary name: DataTable:<stem>), and of data asset K (BenchWeapon:<stem>).
FString GetTableName (uint32 K);
FString GetDataAssetName (uint32 K);

// Every row of table K as the generator writes it (Bench.Row's tags, the per-row texture edge): the 5k-row table edit
// re-upserts it. Rows: how many; Seed: the spec's; TextureCount: the report's.
SRecordUpsert MakeTableRecord (
	const CBenchTypes& Types,
	uint32 K,
	uint32 Rows,
	uint32 Seed,
	uint32 TextureCount,
	EBenchRows RowType = EBenchRows::Row);
// Data asset K as the generator writes it, its Damage given (the data-asset edit changes it).
SRecordUpsert MakeDataAssetRecord (
	const CBenchTypes& Types,
	uint32 K,
	double Damage,
	uint32 Seed,
	uint32 TextureCount,
	uint32 Rows);
}


FRT_DECLARE_ENUM_REFLECTION(
	frt::assets::query_bench::EBenchKind,
	FRT_ENUM_ENTRY(frt::assets::query_bench::EBenchKind, Common),
	FRT_ENUM_ENTRY(frt::assets::query_bench::EBenchKind, Rare),
	FRT_ENUM_ENTRY(frt::assets::query_bench::EBenchKind, Epic),
	FRT_ENUM_ENTRY(frt::assets::query_bench::EBenchKind, Legendary));
FRT_DECLARE_TYPE(frt::assets::query_bench::SBenchRow, "Bench.Row");
FRT_DECLARE_TYPE(frt::assets::query_bench::EBenchKind, "Bench.Kind");
FRT_DECLARE_TYPE(frt::assets::query_bench::SBenchRichRow, "Bench.RichRow");
FRT_DECLARE_TYPE(frt::assets::query_bench::SBenchWeapon, "Bench.Weapon");
FRT_DECLARE_TYPE(frt::assets::query_bench::SBenchRowDeferred, "Bench.RowDeferred");
