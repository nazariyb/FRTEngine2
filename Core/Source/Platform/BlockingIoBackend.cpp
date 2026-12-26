#include "Platform/BlockingIoBackend.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Asserts.h"
#include "Log/Log.h"
#include "Platform/BlockingFileReader.h"


namespace frt::platform
{
namespace
{
constexpr FStringLiteral LogCategory = "platform";

// Why the backend will never do one read, before any I/O; empty when it can. Each is a refusal (SIoGroupStatus::bRefused,
// M8 decision 17): the same read is refused every time, so the loader fails it at once instead of rebuilding.
FStringView FindRefusal (const SIoRead& Read) noexcept
{
	if (Read.NativeResource != nullptr)
	{
		return "a GPU destination, texture or buffer alike (the blocking backend reads into CPU memory only: tools and the "
			"cooker never write GPU memory)";
	}
	if (Read.SourceMemory != nullptr)
	{
		return "a memory source (only DirectStorage's memory-source queues take one, to write GPU resources)";
	}
	if (Read.Codec != EIoCodec::None)
	{
		return "the GDeflate codec (refused until M12's paks; the decoder decompresses zstd)";
	}
	if (Read.RawSize != Read.Size)
	{
		return "a raw size that differs from the stored size without a codec";
	}
	if (Read.Memory == nullptr && Read.Size != 0u)
	{
		return "a read with no destination";
	}
	return {};
}

// Reader.Open(Path), tried again while another handle refuses it for now (IoOpenRetryBudgetMs, IoBackend.h; M8 XF5): the
// reader shares everything, so only a holder that shares no reading, a byte-range lock or a pending delete - RemoveFile's
// handle still open, which answers access denied - refuses it, each for one call. A missing file, a directory and every
// other failure fail at once; a refusal past the budget fails with its own reason.
bool OpenRetryingWhileRefused (CBlockingFileReader& Reader, const std::filesystem::path& Path, FString* OutError)
{
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(IoOpenRetryBudgetMs);
	std::chrono::milliseconds sleep { 1 };
	while (true)
	{
		if (Reader.Open(Path, OutError))
		{
			return true;
		}
		const EFileFailure failure = Reader.GetLastFailure();
		const auto now = std::chrono::steady_clock::now();
		if ((failure != EFileFailure::InUse && failure != EFileFailure::Denied) || now >= deadline)
		{
			return false;
		}
		std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(sleep, deadline - now));
		sleep = std::min(sleep * 2, std::chrono::milliseconds(IoOpenRetryMaxSleepMs));
	}
}
}


struct CBlockingIoBackend::SImpl
{
	// The open readers by handle value, from OpenFile to CloseFile. A reader is used by one Issue at a time (see the
	// class comment), so it is read outside the lock: the table only maps a handle to its reader.
	mutable std::mutex FilesMutex;
	std::unordered_map<uint64, std::unique_ptr<CBlockingFileReader>> Files;
	uint64 NextFile = 1u;

	std::atomic<uint64> NextBatch { 1u };

	std::atomic<uint64> FilesOpened { 0u };
	std::atomic<uint64> OpenFailures { 0u };
	std::atomic<uint64> BatchesIssued { 0u };
	std::atomic<uint64> ReadsIssued { 0u };
	std::atomic<uint64> BytesRead { 0u };
	std::atomic<uint64> GroupsFailed { 0u };
	std::atomic<uint64> CancelCalls { 0u };

	[[nodiscard]] CBlockingFileReader* FindReader (HIoFile File) const
	{
		const std::lock_guard lock(FilesMutex);
		const auto it = Files.find(File.Value);
		return it != Files.end() ? it->second.get() : nullptr;
	}
};


CBlockingIoBackend::CBlockingIoBackend ()
	: Impl(std::make_unique<SImpl>())
{}

CBlockingIoBackend::~CBlockingIoBackend ()
{
	// The readers close themselves; a well-behaved owner closed them all already.
	const std::lock_guard lock(Impl->FilesMutex);
	Impl->Files.clear();
}

FStringView CBlockingIoBackend::GetName () const noexcept
{
	return "Blocking";
}

HIoFile CBlockingIoBackend::OpenFile (FStringView Path, FString* OutError)
{
	auto reader = std::make_unique<CBlockingFileReader>();
	if (Path.IsEmpty() || !OpenRetryingWhileRefused(*reader, FString(Path).ToPath(), OutError))
	{
		if (Path.IsEmpty() && OutError != nullptr)
		{
			*OutError = "no path to open";
		}
		Impl->OpenFailures.fetch_add(1u, std::memory_order_relaxed);
		return {};
	}
	HIoFile file;
	{
		const std::lock_guard lock(Impl->FilesMutex);
		file.Value = Impl->NextFile++;
		Impl->Files.emplace(file.Value, std::move(reader));
	}
	Impl->FilesOpened.fetch_add(1u, std::memory_order_relaxed);
	return file;
}

void CBlockingIoBackend::CloseFile (HIoFile File)
{
	std::unique_ptr<CBlockingFileReader> reader;
	{
		const std::lock_guard lock(Impl->FilesMutex);
		const auto it = Impl->Files.find(File.Value);
		frt_assert(it != Impl->Files.end());   // a handle this backend gave, closed once
		if (it == Impl->Files.end())
		{
			return;
		}
		reader = std::move(it->second);
		Impl->Files.erase(it);
	}
	// The OS handle closes here, outside the lock.
	reader.reset();
}

void CBlockingIoBackend::AttachGpuDevice (void* /*NativeDevice*/)
{
	// CPU destinations need no device; GPU destinations are refused.
}

HIoBatch CBlockingIoBackend::Issue (
	std::span<const SIoRead> Reads,
	std::span<const uint32> GroupEnds,
	EIoPriority /*Priority*/,
	IIoCompletionSink& Sink)
{
	const HIoBatch batch { Impl->NextBatch.fetch_add(1u, std::memory_order_relaxed) };
	Impl->BatchesIssued.fetch_add(1u, std::memory_order_relaxed);
	Impl->ReadsIssued.fetch_add(Reads.size(), std::memory_order_relaxed);

	std::vector<SIoGroupStatus> statuses;
	statuses.reserve(GroupEnds.size());
	uint64 bytesRead = 0u;
	uint32 begin = 0u;
	for (uint32 group = 0u; group < GroupEnds.size(); ++group)
	{
		// Strictly ascending ends, the last at Reads.size() (IIoBackend::Issue); a malformed end is clamped, so a
		// group never reads past the batch.
		frt_assert(GroupEnds[group] > begin && GroupEnds[group] <= Reads.size());
		const uint32 end = GroupEnds[group] < begin
			? begin
			: (GroupEnds[group] > Reads.size() ? static_cast<uint32>(Reads.size()) : GroupEnds[group]);

		SIoGroupStatus& status = statuses.emplace_back();
		status.Group = group;
		uint64 groupBytes = 0u;
		for (uint32 index = begin; index < end && !status.bFailed; ++index)
		{
			const SIoRead& read = Reads[index];
			FString error;
			if (const FStringView refusal = FindRefusal(read); !refusal.IsEmpty())
			{
				error = FString::Format("refused {}", refusal);
				status.bRefused = true;
			}
			else if (read.Size != 0u)
			{
				CBlockingFileReader* reader = Impl->FindReader(read.File);
				if (reader == nullptr)
				{
					error = FString::Format("no open file with handle {}", read.File.Value);
				}
				else if (FString readError; !reader->ReadExactAt(
					read.Offset, std::span<uint8>(static_cast<uint8*>(read.Memory), read.Size), &readError))
				{
					error = FString::Format("{} bytes at offset {}: {}", read.Size, read.Offset, readError);
				}
				else
				{
					groupBytes += read.Size;
				}
			}
			if (!error.IsEmpty())
			{
				status.bFailed = true;
				status.FirstFailure = index;
				log::Warning(
					LogCategory, "blocking I/O: read {} of group {} (batch {}) failed: {}", index, group, batch.Value,
					error);
			}
		}
		if (status.bFailed)
		{
			Impl->GroupsFailed.fetch_add(1u, std::memory_order_relaxed);
		}
		else
		{
			bytesRead += groupBytes;
		}
		begin = end;
	}
	frt_assert(begin == Reads.size());   // the last group ends at the last read
	Impl->BytesRead.fetch_add(bytesRead, std::memory_order_relaxed);

	// Every group, before Issue returns (decision 16): the only difference from the asynchronous backend.
	if (!statuses.empty())
	{
		Sink.OnGroupsComplete(batch, statuses);
	}
	return batch;
}

void CBlockingIoBackend::Cancel (uint64 /*TagMask*/, uint64 /*TagValue*/)
{
	// Every read finished before its Issue returned: nothing is in flight to stop.
	Impl->CancelCalls.fetch_add(1u, std::memory_order_relaxed);
}

bool CBlockingIoBackend::GetGpuFence (HIoBatch /*Batch*/, SNativeFence& /*Out*/) const
{
	return false;
}

SIoBackendStats CBlockingIoBackend::GetStats () const
{
	SIoBackendStats stats;
	stats.FilesOpened = Impl->FilesOpened.load(std::memory_order_relaxed);
	stats.OpenFailures = Impl->OpenFailures.load(std::memory_order_relaxed);
	stats.BatchesIssued = Impl->BatchesIssued.load(std::memory_order_relaxed);
	stats.ReadsIssued = Impl->ReadsIssued.load(std::memory_order_relaxed);
	stats.BytesRead = Impl->BytesRead.load(std::memory_order_relaxed);
	stats.GroupsFailed = Impl->GroupsFailed.load(std::memory_order_relaxed);
	stats.CancelCalls = Impl->CancelCalls.load(std::memory_order_relaxed);
	{
		const std::lock_guard lock(Impl->FilesMutex);
		stats.FilesOpen = Impl->Files.size();
	}
	return stats;
}


std::unique_ptr<IIoBackend> CreateBlockingIoBackend ()
{
	return std::make_unique<CBlockingIoBackend>();
}
}
