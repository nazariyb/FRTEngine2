#pragma once

#include <atomic>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Hash/StableHash.h"
#include "Reflect/DataTree.h"


/**
 * The binary tree cache (design §5.5 step 1, §17 R11): a parsed `.frt` document's CDataTree in its binary form
 * (CDataTree::Serialize), stored in the DDC's `Intermediate` bucket under the document's content hash. YAML parses at
 * about 8.5 MB/s and the binary form reads many times faster, so a re-gather after a schema or defaults change, a
 * rebuild, the Data Browser's slow columns and the cook read binary trees instead of parsing YAML again.
 *
 * The key is content only, like every DDC key: ComputeKey(StaticKey, the content hash), where StaticKey is the KeyBlob
 * `{ Builder: "frt.tree", ParserVersion, BinaryVersion }`. A parser that would make another tree of the same text bumps
 * CDataTree::ParserVersion, a change of the binary encoding bumps BinaryVersion, and either misses every old entry
 * without deleting it (garbage collection ages it out). One record per tree, no manifest: the lookup needs nothing but
 * the hash. A record that reads but does not decode as one tree (a truncated or foreign value) is a miss and is counted
 * as corrupt; the next Put overwrites it. The DataTable.Csv importer puts a CSV table's mapped tree in the same bucket
 * under MakeCsvTreeKey (Importers/CsvTableImporter.h) instead of a content hash, for the Data Browser's slow cells.
 *
 * CTreeCache is a thin, stateless front over a CDerivedDataCache plus counters: thread-safe whenever the DDC is (worker
 * Analyze jobs share one), and with no DDC (a tool host without one) every TryGet is a miss and every Put does nothing.
 * Trees and records are std containers on the CRT heap, never the engine's memory pool.
 *
 * CTreeLru keeps recently read trees in memory for the Data Browser's slow columns (§12.2): bounded by an estimate of
 * their bytes (64 MiB by default), least recently used first out, shared by pointer so an evicted tree stays alive for
 * the reader that holds it. Thread-safe (one mutex; every call is a few map operations).
 */
namespace frt::assets
{
class CDerivedDataCache;


struct STreeCacheCounters
{
	uint64 Hits = 0u;
	uint64 Misses = 0u;    // corrupt records and lookups without a DDC included
	uint64 Corrupt = 0u;   // records that were there but did not decode as a tree
	uint64 Puts = 0u;      // records written
	uint64 PutFailures = 0u;
};


class FRT_CORE_API CTreeCache
{
public:
	// The DDC bucket of parsed trees, shared with importer translations (§7.2).
	static constexpr FStringLiteral Bucket = "Intermediate";
	// The record's Builder, the static key's Builder field and the name of its one value.
	static constexpr FStringLiteral BuilderName = "frt.tree";
	static constexpr FStringLiteral ValueName = "Tree";

	// Ddc may be null: every lookup misses. ParserVersion is CDataTree's own except in tests of a version bump.
	explicit CTreeCache (CDerivedDataCache* InDdc, uint32 InParserVersion = reflect::CDataTree::ParserVersion) noexcept;

	CTreeCache (const CTreeCache&) = delete;
	CTreeCache& operator= (const CTreeCache&) = delete;

	// The tree of the document whose raw bytes hash to ContentHash, into Out (replaced). False on a miss, Out empty.
	bool TryGet (const hash::SContentHash& ContentHash, reflect::CDataTree& Out);
	// Stores Tree as the tree of ContentHash's document. False (with the reason) when there is no DDC or the write failed;
	// a caller goes on with the tree it has either way.
	bool Put (const hash::SContentHash& ContentHash, const reflect::CDataTree& Tree, FString* OutError = nullptr);

	[[nodiscard]] bool HasStore () const noexcept { return Ddc != nullptr; }
	// The DDC whose Intermediate bucket this cache reads and writes (null: none).
	[[nodiscard]] const CDerivedDataCache* GetStore () const noexcept { return Ddc; }
	[[nodiscard]] STreeCacheCounters GetCounters () const noexcept;
	void ResetCounters () noexcept;

	// The record key of a document's tree under the given versions.
	[[nodiscard]] static hash::SContentHash ComputeKey (
		const hash::SContentHash& ContentHash,
		uint32 ParserVersion = reflect::CDataTree::ParserVersion,
		uint32 BinaryVersion = reflect::CDataTree::BinaryVersion);

private:
	CDerivedDataCache* Ddc = nullptr;
	uint32 ParserVersion = reflect::CDataTree::ParserVersion;
	std::atomic<uint64> Hits = 0u;
	std::atomic<uint64> Misses = 0u;
	std::atomic<uint64> Corrupt = 0u;
	std::atomic<uint64> Puts = 0u;
	std::atomic<uint64> PutFailures = 0u;
};


class FRT_CORE_API CTreeLru
{
public:
	static constexpr uint64 DefaultCapacityBytes = 64ull * 1024u * 1024u;
	static constexpr uint64 EntryOverheadBytes = 64u;

	explicit CTreeLru (uint64 InCapacityBytes = DefaultCapacityBytes) noexcept;
	~CTreeLru ();

	CTreeLru (const CTreeLru&) = delete;
	CTreeLru& operator= (const CTreeLru&) = delete;

	// The tree of ContentHash, now the most recently used; null when it is not held.
	[[nodiscard]] std::shared_ptr<const reflect::CDataTree> Find (const hash::SContentHash& ContentHash);
	/**
	 * Holds Tree as ContentHash's (replacing what was held for it), then drops least recently used trees until the held
	 * bytes fit the capacity. A tree larger than the whole capacity is not held. Bytes 0: EstimateBytes(*Tree). Every
	 * entry costs at least EntryOverheadBytes (its list and index nodes), an empty tree's too, so the byte budget also
	 * bounds how many entries are held.
	 */
	void Put (const hash::SContentHash& ContentHash, std::shared_ptr<const reflect::CDataTree> Tree, uint64 Bytes = 0u);
	void Clear ();

	[[nodiscard]] uint64 GetHeldBytes () const;
	[[nodiscard]] uint32 GetCount () const;
	[[nodiscard]] uint64 GetCapacityBytes () const noexcept { return CapacityBytes; }

	// About what a tree occupies in memory: its nodes, entries, items and text.
	[[nodiscard]] static uint64 EstimateBytes (const reflect::CDataTree& Tree) noexcept;

private:
	struct SEntry
	{
		hash::SContentHash Hash;
		std::shared_ptr<const reflect::CDataTree> Tree;
		uint64 Bytes = 0u;
	};


	using CEntryList = std::list<SEntry>;   // most recently used first

	uint64 CapacityBytes = DefaultCapacityBytes;
	mutable std::mutex Mutex;
	CEntryList Entries;
	std::unordered_map<hash::SContentHash, CEntryList::iterator, hash::SContentHashHasher> Index;
	uint64 HeldBytes = 0u;

	void EvictToFit ();
};
}
