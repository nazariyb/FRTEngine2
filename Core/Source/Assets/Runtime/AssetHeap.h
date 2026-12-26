#pragma once

#include <memory>
#include <span>

#include "Core.h"
#include "CoreTypes.h"


/**
 * CAssetHeap (AssetManager-Design §8.7, §6.2; M6 piece B6): the thread-safe, tagged allocator of I/O destinations, decode
 * outputs and bulk payloads, so that workers never touch TLSF. Blocks are refcounted (an intrusive atomic count) and
 * payloads adopt them without copying: a payload keeps an SAssetHeapBlock, and the block is freed when its last holder
 * lets go, on whatever thread that is.
 *
 * Blocks under LargeBlockBytes come from the CRT heap (aligned); blocks of LargeBlockBytes or more each get their own
 * 4 KiB-aligned range through platform::ReserveVirtual/CommitVirtual and go back to the OS when freed. Counters per class,
 * asset type and load set, and in total, with the peak; dev-only metadata counts under its own class, so budgets match
 * packages. In Debug a freed small block is filled with 0xDD and a freed large range is decommitted at once, so a late
 * reader sees poison or faults. No Win32 call.
 *
 * Every message between threads that carries bytes carries an SAssetHeapBlock (Conventions, "Threads"). The test hooks
 * GetLiveSerial and IsLiveRange let CFakeIoBackend (Core-Test) check, in every configuration, that a destination it
 * writes is still the live block it was handed, not a freed one or a later block at the same address.
 */
namespace frt::assets
{
// What a block is for: the counters a budget or the Loaded assets window reads.
enum class EAssetHeapClass : uint8
{
	Payload,       // adopted by a published payload (bulk arrays, table rows, raw bytes)
	Io,            // an I/O destination, until its group reported
	Decode,        // a decode output on its way to Finalize
	Scratch,       // IBuildContext::AllocScratch, freed after the step
	DevMetadata,   // dev-only state (registry, scheduler): counted apart, so budgets match packages
	Test,
};

inline constexpr uint32 AssetHeapClassCount = 6u;


// What a block counts against: its class, the asset type it belongs to (an EAssetTypeIndex value; 0 is frt.Unknown,
// none) and its load-set tag (0: none).
struct SAssetHeapTag
{
	EAssetHeapClass Class = EAssetHeapClass::Payload;
	uint16 AssetType = 0u;
	uint32 LoadSet = 0u;
};


// Bytes are what callers asked for (the block's size), not the CRT's or the OS's rounding.
struct SAssetHeapCounters
{
	uint64 Bytes = 0u;
	uint64 PeakBytes = 0u;
	uint64 Blocks = 0u;
	uint64 VirtualRanges = 0u;   // blocks of LargeBlockBytes or more, each its own range
};


/**
 * A counted reference to one CAssetHeap block, 8 bytes. Copying adds a reference and destroying drops one: legal on any
 * thread for a block the caller holds. The last reference frees the block, into the heap that allocated it. An empty
 * block (default-constructed, moved from, or a failed Allocate) holds nothing and has no data.
 */
struct FRT_CORE_API SAssetHeapBlock
{
public:
	SAssetHeapBlock () noexcept = default;
	SAssetHeapBlock (const SAssetHeapBlock& Other) noexcept;
	SAssetHeapBlock (SAssetHeapBlock&& Other) noexcept;
	SAssetHeapBlock& operator= (const SAssetHeapBlock& Other) noexcept;
	SAssetHeapBlock& operator= (SAssetHeapBlock&& Other) noexcept;
	~SAssetHeapBlock ();

	// Drops this reference (the last one frees the block) and leaves the handle empty.
	void Reset () noexcept;

	[[nodiscard]] bool IsValid () const noexcept { return Header != nullptr; }
	explicit operator bool () const noexcept { return IsValid(); }

	// The block's first byte (aligned as Allocate was asked) and its size in bytes; null and 0 for an empty block.
	[[nodiscard]] void* GetData () const noexcept;
	[[nodiscard]] uint64 GetSize () const noexcept;

	[[nodiscard]] std::span<uint8> GetBytes () const noexcept
	{
		return std::span<uint8>(static_cast<uint8*>(GetData()), static_cast<size_t>(GetSize()));
	}

	[[nodiscard]] SAssetHeapTag GetTag () const noexcept;
	// The number of references now (tests and diagnostics; it may change at once on another thread).
	[[nodiscard]] uint32 GetRefCount () const noexcept;

	// Same block.
	[[nodiscard]] bool operator== (const SAssetHeapBlock& Other) const noexcept { return Header == Other.Header; }

	struct SHeader;   // CAssetHeap's own (Assets/Runtime/AssetHeap.cpp)

private:
	friend class CAssetHeap;
	SHeader* Header = nullptr;
};


static_assert(sizeof(SAssetHeapBlock) == 8u);


class FRT_CORE_API CAssetHeap
{
public:
	// Blocks of at least this size get their own virtual range (§8.7).
	static constexpr uint64 LargeBlockBytes = 1024u * 1024u;
	// The largest alignment Allocate takes (a page).
	static constexpr uint32 MaxAlignment = 4096u;

	// The process's heap: what the dispatcher, the decoders and the build service allocate from. Tests that count bytes
	// make their own.
	[[nodiscard]] static CAssetHeap& Get ();

	CAssetHeap ();
	// Every block must have been freed (asserted): a block's last release frees into its heap.
	~CAssetHeap ();

	CAssetHeap (const CAssetHeap&) = delete;
	CAssetHeap& operator= (const CAssetHeap&) = delete;

	// Any thread. Bytes > 0; Align a power of two up to MaxAlignment. An empty block when the memory cannot be had.
	[[nodiscard]] SAssetHeapBlock Allocate (uint64 Bytes, uint32 Align, const SAssetHeapTag& Tag);

	// Any thread; each a consistent snapshot of its counters.
	[[nodiscard]] SAssetHeapCounters GetTotal () const noexcept;
	[[nodiscard]] SAssetHeapCounters GetClassCounters (EAssetHeapClass Class) const noexcept;
	[[nodiscard]] SAssetHeapCounters GetAssetTypeCounters (uint16 AssetType) const noexcept;
	[[nodiscard]] SAssetHeapCounters GetLoadSetCounters (uint32 LoadSet) const noexcept;

	/**
	 * Test hooks, in every configuration. GetLiveSerial: the serial of the block of any CAssetHeap that holds
	 * [Address, Address + Bytes) and is allocated and not yet freed; 0 when there is none. Every allocation gets a new
	 * serial (nonzero, never reused in the process), so a caller that recorded a block's serial tells "still that block"
	 * from "freed, and the address handed out again" (CFakeIoBackend records it at Issue and compares it before each
	 * write and report). IsLiveRange: GetLiveSerial(Address, Bytes) != 0. Tracking starts with EnableLiveTracking and
	 * covers the blocks allocated after it (CFakeIoBackend's constructor calls it, before a test allocates); without it,
	 * or for an untracked block, 0 and false. Neither reads the block's memory, so a freed block's address is safe to ask
	 * about.
	 */
	[[nodiscard]] static uint64 GetLiveSerial (const void* Address, uint64 Bytes) noexcept;
	[[nodiscard]] static bool IsLiveRange (const void* Address, uint64 Bytes) noexcept;
	// Turns tracking on for the rest of the process (idempotent; a heap may track always and ignore it).
	static void EnableLiveTracking () noexcept;

private:
	struct SImpl;
	std::unique_ptr<SImpl> Impl;
};
}
