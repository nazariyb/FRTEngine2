#include "Assets/Pipeline/TreeCache.h"

#include <algorithm>
#include <optional>
#include <vector>

#include "Assets/DerivedDataCache.h"
#include "Assets/KeyWriter.h"
#include "Asserts.h"
#include "Diagnostics/Diagnostics.h"


namespace frt::assets
{
namespace
{
// The record's Version: a tree record has no builder code to version (the versions are in the key), so it is fixed.
constexpr SGuid TreeRecordVersion =
	SGuid { { 0x6a, 0x3e, 0x1f, 0x02, 0x5c, 0x7b, 0x4d, 0x19, 0x9e, 0x28, 0xa4, 0xb6, 0x0d, 0x71, 0xc3, 0xf5 } };

[[nodiscard]] hash::SContentHash ComputeStaticKey (uint32 ParserVersion, uint32 BinaryVersion)
{
	CKeyWriter key;
	key.WriteStr("Builder", CTreeCache::BuilderName);
	key.WriteU64("ParserVersion", ParserVersion);
	key.WriteU64("BinaryVersion", BinaryVersion);
	const std::optional<std::vector<uint8>> blob = key.Finish();
	frt_assert(blob.has_value());
	return MakeStaticKey(*blob);
}

// The child walk behind EstimateBytes. Depth is bounded by the builder's limit on every tree.
[[nodiscard]] uint64 EstimateNodeBytes (const reflect::HDataNode& Node) noexcept
{
	// SNode is 24 bytes; a map entry 20 plus its slot in SortedEntries; a sequence item 4.
	uint64 bytes = 24u + Node.GetText().Len();
	const uint32 count = Node.GetCount();
	const bool bMap = Node.IsMap();
	for (uint32 i = 0u; i < count; ++i)
	{
		bytes += bMap ? 24u + Node.GetKey(i).Len() : 4u;
		bytes += EstimateNodeBytes(Node.GetValue(i));
	}
	return bytes;
}
}


CTreeCache::CTreeCache (CDerivedDataCache* InDdc, uint32 InParserVersion) noexcept
	: Ddc(InDdc)
	, ParserVersion(InParserVersion)
{}

hash::SContentHash CTreeCache::ComputeKey (
	const hash::SContentHash& ContentHash,
	uint32 ParserVersion,
	uint32 BinaryVersion)
{
	const SDdcInput input = {
		.Kind = FString("Content"),
		.Name = FString("Document"),
		.Hash = ContentHash,
		.Size = 0u
	};
	return CDerivedDataCache::ComputeKey(ComputeStaticKey(ParserVersion, BinaryVersion), std::span(&input, 1u));
}

bool CTreeCache::TryGet (const hash::SContentHash& ContentHash, reflect::CDataTree& Out)
{
	Out = reflect::CDataTree();
	if (Ddc == nullptr)
	{
		Misses.fetch_add(1u, std::memory_order_relaxed);
		return false;
	}
	const std::optional<SDdcRecord> record = Ddc->GetRecord(Bucket, ComputeKey(ContentHash, ParserVersion));
	if (!record)
	{
		Misses.fetch_add(1u, std::memory_order_relaxed);
		return false;
	}
	const SDdcValue* const value = record->FindValue(ValueName);
	if (value == nullptr || record->Builder.View() != BuilderName || !Out.Deserialize(value->Bytes))
	{
		Out = reflect::CDataTree();
		Corrupt.fetch_add(1u, std::memory_order_relaxed);
		Misses.fetch_add(1u, std::memory_order_relaxed);
		return false;
	}
	Hits.fetch_add(1u, std::memory_order_relaxed);
	return true;
}

bool CTreeCache::Put (const hash::SContentHash& ContentHash, const reflect::CDataTree& Tree, FString* OutError)
{
	if (Ddc == nullptr)
	{
		if (OutError != nullptr)
		{
			*OutError = FString("no derived-data cache");
		}
		return false;
	}
	SDdcRecord record;
	record.Builder = FString(BuilderName);
	record.Version = TreeRecordVersion;
	SDdcValue& value = record.Values.emplace_back();
	value.Name = FString(ValueName);
	Tree.Serialize(value.Bytes);
	if (!Ddc->PutRecord(Bucket, ComputeKey(ContentHash, ParserVersion), record, OutError))
	{
		PutFailures.fetch_add(1u, std::memory_order_relaxed);
		return false;
	}
	Puts.fetch_add(1u, std::memory_order_relaxed);
	return true;
}

STreeCacheCounters CTreeCache::GetCounters () const noexcept
{
	return {
		.Hits = Hits.load(std::memory_order_relaxed),
		.Misses = Misses.load(std::memory_order_relaxed),
		.Corrupt = Corrupt.load(std::memory_order_relaxed),
		.Puts = Puts.load(std::memory_order_relaxed),
		.PutFailures = PutFailures.load(std::memory_order_relaxed),
	};
}

void CTreeCache::ResetCounters () noexcept
{
	Hits.store(0u, std::memory_order_relaxed);
	Misses.store(0u, std::memory_order_relaxed);
	Corrupt.store(0u, std::memory_order_relaxed);
	Puts.store(0u, std::memory_order_relaxed);
	PutFailures.store(0u, std::memory_order_relaxed);
}


CTreeLru::CTreeLru (uint64 InCapacityBytes) noexcept
	: CapacityBytes(InCapacityBytes)
{}

CTreeLru::~CTreeLru () = default;

std::shared_ptr<const reflect::CDataTree> CTreeLru::Find (const hash::SContentHash& ContentHash)
{
	const std::scoped_lock lock(Mutex);
	const auto found = Index.find(ContentHash);
	if (found == Index.end())
	{
		return nullptr;
	}
	Entries.splice(Entries.begin(), Entries, found->second);
	return found->second->Tree;
}

void CTreeLru::Put (const hash::SContentHash& ContentHash, std::shared_ptr<const reflect::CDataTree> Tree, uint64 Bytes)
{
	if (Tree == nullptr)
	{
		return;
	}
	const uint64 bytes = std::max(Bytes != 0u ? Bytes : EstimateBytes(*Tree), EntryOverheadBytes);
	const std::scoped_lock lock(Mutex);
	const auto found = Index.find(ContentHash);
	if (found != Index.end())
	{
		HeldBytes -= found->second->Bytes;
		Entries.erase(found->second);
		Index.erase(found);
	}
	if (bytes > CapacityBytes)
	{
		return;
	}
	Entries.push_front({ ContentHash, std::move(Tree), bytes });
	Index.emplace(ContentHash, Entries.begin());
	HeldBytes += bytes;
	EvictToFit();
}

void CTreeLru::Clear ()
{
	const std::scoped_lock lock(Mutex);
	Entries.clear();
	Index.clear();
	HeldBytes = 0u;
}

uint64 CTreeLru::GetHeldBytes () const
{
	const std::scoped_lock lock(Mutex);
	return HeldBytes;
}

uint32 CTreeLru::GetCount () const
{
	const std::scoped_lock lock(Mutex);
	return static_cast<uint32>(Entries.size());
}

uint64 CTreeLru::EstimateBytes (const reflect::CDataTree& Tree) noexcept
{
	return Tree.IsEmpty() ? 0u : EstimateNodeBytes(Tree.GetRoot());
}

void CTreeLru::EvictToFit ()
{
	while (HeldBytes > CapacityBytes && !Entries.empty())
	{
		const SEntry& last = Entries.back();
		HeldBytes -= last.Bytes;
		Index.erase(last.Hash);
		Entries.pop_back();
	}
}
}
