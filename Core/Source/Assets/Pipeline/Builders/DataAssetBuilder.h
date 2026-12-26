#pragma once

#include <map>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Types/CookedContainer.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/DataTree.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeDesc.h"


/**
 * The DataAsset builder (AssetManager-Design §6.4, §7.1, §7.3, §7.11, §11.3; M6 decisions 15, 22, 33; piece H6): a `.frt`
 * data asset document built into one value, its Header chunk with the payload inline (CookedContainer.h). Facet None, so
 * one output serves every target. Bucket "DataAsset".
 *
 * Build, on a worker, never creating a typed instance (decision 15):
 * 1. the document's tree: ReadSource decoded as text files are (a UTF-16 file transcoded) and parsed (ParseYaml, which
 *    counts every parse: GetYamlParseCount); the tree cache is not reachable through IBuildContext, so the step parses
 *    the bytes it recorded as its source - a transient build's are EmitDocument's text of the unsaved tree;
 * 2. the type's upgraders on a CDataTreeEdit (RunUpgraders: `$version` to the type's Version, former names);
 * 3. text-form references (§4.4: a mount path, `Alias:Name`, `DataTable:Table#Row`) resolved through
 *    IBuildContext::ResolvePath, a recorded Build:Path input, into the `{ $asset, ... }` form; every other reference is
 *    the referrer's own text (§7.3);
 * 4. WriteCookedFromTree over [GetDefaultsTree(Type), document] (the C++ defaults layer is the walker's), Cook variant
 *    (EditorOnly fields skipped), with a sink that builds the import table: GUIDs and sub-ids as authored, a zero GUID for
 *    the asset itself, each import also an IBuildContext::AddReference;
 * 5. the Header: TypeVersion DataAssetTypeVersion, TypeId = XXH3_64 of the type's name, SchemaHash = the first 8 bytes
 *    of the cook SchemaHash, LayoutHash 0, no bulk.
 * Its key (the build service's): the source's content hash, the type's cook SchemaHash, DefaultsHash (which covers the
 * version and upgrader versions of every type of its code closure) and LayoutHash, and this builder's version. It has no
 * settings.
 *
 * The functions in data_build are the parts the DataTable builder (DataTableBuilder.h) shares, so both cook one way.
 */
namespace frt::assets
{
class IAssetBuilder;
class IBuildContext;

inline constexpr FStringLiteral DataAssetBucket = "DataAsset";

// The DataAsset builder, a stateless singleton (any thread).
[[nodiscard]] FRT_CORE_API const IAssetBuilder& GetDataAssetBuilder () noexcept;


namespace data_build
{
// A diagnostic about the step's asset (Subject its mount path), reported through Context.
void Report (
	IBuildContext& Context,
	ESeverity Severity,
	uint32 Code,
	FString Message,
	FStringView FieldPath = FStringView(),
	reflect::HDataNode At = reflect::HDataNode());
// Reports a walk's diagnostics (Subject the asset's mount path); true when none is an error.
bool ReportWalk (IBuildContext& Context, const reflect::SWalkReport& Walk);

/**
 * The document's tree: ReadSource as text (platform::DecodeTextFile's rules), parsed, then RunUpgraders for DocumentType
 * (a data asset's type, or frt.DataTable for a table), its diagnostics reported. False after an error was reported: the
 * text is no YAML map, or an upgrader failed.
 */
[[nodiscard]] bool ReadDocumentTree (IBuildContext& Context, reflect::TypeId DocumentType, reflect::CDataTree& Out);


/**
 * Tree with every text-form reference (§4.4) that Type's descriptors place at Node resolved through Context.ResolvePath
 * into the `{ $asset, sub | row + id?, path }` form, copied into Out; Out is Tree's copy unchanged (and the call cheap)
 * when no scalar of Tree could be one. Nodes: the maps of Tree to resolve with their type (a data asset's root; a table's
 * Defaults: and rows), each a value of its type; Tree's other nodes are copied as they are. False after an error was
 * reported: a text that names no asset, a mount path where a row reference is due.
 */
struct STypedNode
{
	reflect::TypeId Type = reflect::InvalidTypeId;
	reflect::HDataNode Node;
};


[[nodiscard]] bool ResolveTextReferences (
	IBuildContext& Context,
	const reflect::CDataTree& Tree,
	std::span<const STypedNode> Nodes,
	reflect::CDataTree& Out);


/**
 * The import table a cooked stream indexes (§11.3 SCookedImport), as tree -> cooked calls ImportIndex: imports in
 * first-use order, each the GUID and sub-id its referrer's text says (a reference's 64-bit id, which the walker hands
 * over, is mapped back through the `$asset` maps of the tree given at construction), a zero GUID for the asset itself.
 * Each new import is also an IBuildContext::AddReference with its flags. An id the tree does not hold (no text gave it)
 * is reported as an error and written as the null import.
 */
class CImportTable final : public reflect::SCookSink
{
public:
	CImportTable (IBuildContext& InContext, reflect::HDataNode Root);

	virtual uint32 ImportIndex (SAssetId64 Target, EDepFlags Flags) override;

	[[nodiscard]] std::span<const SCookedImport> GetImports () const noexcept { return Imports; }
	[[nodiscard]] bool HasErrors () const noexcept { return bErrors; }

private:
	void Collect (reflect::HDataNode Node, uint32 Depth);

	IBuildContext& Context;
	SGuid Self;
	std::map<uint64, SAssetId> Authored;   // 64-bit id -> as authored
	std::map<uint64, uint32> Indices;      // 64-bit id -> import index
	std::vector<SCookedImport> Imports;
	bool bErrors = false;
};


// The Header chunk of a cooked payload of the reflected type Info (CookedContainer.h): appended to Out.
void WriteHeaderChunk (
	uint16 TypeVersion,
	FStringView TypeName,
	uint64 SchemaHash,
	uint64 LayoutHash,
	std::span<const SCookedImport> Imports,
	std::span<const uint8> Payload,
	std::vector<uint8>& Out);
}
}
