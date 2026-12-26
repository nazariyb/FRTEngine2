#include "Assets/BuildState.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <unordered_set>
#include <utility>

#include "Assets/ByteStream.h"
#include "Assets/KeyWriter.h"
#include "Assets/RecordFrames.h"
#include "Log/Log.h"
#include "Platform/Timestamp.h"
#include "Profiler/CpuProfiler.h"


namespace frt::assets
{
namespace
{
using binary::AppendHash;
using binary::AppendLittleEndian;
using binary::AppendRaw;
using binary::AppendText;
using binary::AppendVarint;
using binary::CByteReader;

using record_frames::AppendFrame;
using record_frames::FindNextMagic;
using record_frames::MaxPayloadBytes;
using record_frames::ReadFrame;
using record_frames::SFrame;

// The last character is the format version (BuildState.h): 2 since M6 (locations and the source stamp), 3 since M8 (the
// AnalyzeStamp, decision 25).
constexpr uint8 LogHeader[8] = { 'F', 'R', 'T', 'B', 'S', 'L', 'G', '3' };
constexpr size_t LogVersionIndex = 7u;
constexpr uint8 CurrentVersion = LogHeader[LogVersionIndex];
// The former version this revision still reads (BuildState.h): an M6 or M7 host's log.
constexpr uint8 Version2 = '2';

constexpr uint8 KindStep = 1u;
constexpr uint8 KindKeyBlob = 2u;


// ---------------- Records ----------------

// Records are framed by Assets/RecordFrames.h (AppendFrame, ReadFrame).

// The step's four fields as a step record starts: what the index hashes.
void AppendStepKey (std::vector<uint8>& Out, const SBuildStepId& Step)
{
	AppendText(Out, Step.Asset);
	AppendText(Out, Step.Builder);
	AppendText(Out, Step.Label);
	AppendText(Out, Step.Target);
}

std::vector<uint8> EncodeStepKey (const SBuildStepId& Step)
{
	std::vector<uint8> bytes;
	AppendStepKey(bytes, Step);
	return bytes;
}

// Byte order of the four fields, field by field: the order ForEachStep and Compact use.
bool IsStepBefore (const SBuildStepId& A, const SBuildStepId& B) noexcept
{
	for (const auto& [x, y] : {
		std::pair<FStringView, FStringView>(A.Asset, B.Asset),
		std::pair<FStringView, FStringView>(A.Builder, B.Builder),
		std::pair<FStringView, FStringView>(A.Label, B.Label), std::pair<FStringView, FStringView>(A.Target, B.Target)
	})
	{
		if (const int32 order = binary::CompareBytes(x, y); order != 0)
		{
			return order < 0;
		}
	}
	return false;
}

// Entry as a step payload, with Diagnostics in place of Entry.Diagnostics (FitDiagnostics' choice).
std::vector<uint8> EncodeStepPayload (
	const SBuildStateEntry& Entry,
	const hash::SContentHash& StaticKey,
	std::span<const FString> Diagnostics)
{
	std::vector<uint8> payload;
	AppendStepKey(payload, Entry.Step);
	AppendHash(payload, StaticKey);
	AppendHash(payload, Entry.Key);
	payload.push_back(static_cast<uint8>(Entry.Status));
	AppendVarint(payload, Entry.Inputs.size());
	for (const SDdcInput& input : Entry.Inputs)
	{
		AppendText(payload, input.Kind);
		AppendText(payload, input.Name);
		AppendHash(payload, input.Hash);
		AppendVarint(payload, input.Size);
	}
	AppendVarint(payload, Diagnostics.size());
	for (const FString& line : Diagnostics)
	{
		AppendText(payload, line);
	}
	AppendVarint(payload, Entry.Locations.size());
	for (const SDdcValueLocation& location : Entry.Locations)
	{
		AppendText(payload, location.File);
		AppendVarint(payload, location.Offset);
		AppendVarint(payload, location.StoredSize);
		AppendVarint(payload, location.RawSize);
		payload.push_back(static_cast<uint8>(location.Codec));
		AppendHash(payload, location.RawHash);
	}
	AppendHash(payload, Entry.Source.Hash);
	AppendVarint(payload, Entry.Source.Size);
	AppendLittleEndian(payload, static_cast<uint64>(Entry.Source.LastWriteTime), 8u);
	AppendRaw(payload, Entry.Source.Identity.Bytes);
	AppendLittleEndian(payload, Entry.AnalyzeStamp, 8u);
	// M9a (decision 12): optional, and absent when both are empty, so every other record ends at AnalyzeStamp as before.
	if (!Entry.ValueNames.empty() || !Entry.FileStamps.empty())
	{
		AppendVarint(payload, Entry.ValueNames.size());
		for (const FString& name : Entry.ValueNames)
		{
			AppendText(payload, name);
		}
		AppendVarint(payload, Entry.FileStamps.size());
		for (const SBuildFileStamp& stamp : Entry.FileStamps)
		{
			AppendText(payload, stamp.Name);
			AppendVarint(payload, stamp.Size);
			AppendLittleEndian(payload, static_cast<uint64>(stamp.LastWriteTime), 8u);
			AppendRaw(payload, stamp.Identity.Bytes);
		}
	}
	return payload;
}

// M9a's optional lists after AnalyzeStamp (BuildState.h), into Entry; false, both left empty, when they do not parse.
bool ReadValueNamesAndFileStamps (CByteReader& Reader, SBuildStateEntry& Entry)
{
	uint64 nameCount = 0u;
	if (!Reader.ReadVarint(nameCount) || nameCount > Reader.GetRemaining())
	{
		return false;
	}
	std::vector<FString> names(static_cast<size_t>(nameCount));
	for (FString& name : names)
	{
		if (!Reader.ReadText(name))
		{
			return false;
		}
	}
	// Each stamp takes at least 34 bytes (an empty name, a one-byte size, the time, the identity).
	uint64 stampCount = 0u;
	if (!Reader.ReadVarint(stampCount) || stampCount > Reader.GetRemaining() / 34u)
	{
		return false;
	}
	std::vector<SBuildFileStamp> stamps(static_cast<size_t>(stampCount));
	for (SBuildFileStamp& stamp : stamps)
	{
		uint64 lastWriteTime = 0u;
		std::span<const uint8> identity;
		if (!Reader.ReadText(stamp.Name) || !Reader.ReadVarint(stamp.Size)
			|| !Reader.ReadLittleEndian(lastWriteTime, 8u) || !Reader.ReadSpan(sizeof(stamp.Identity.Bytes), identity))
		{
			return false;
		}
		stamp.LastWriteTime = static_cast<int64>(lastWriteTime);
		std::memcpy(stamp.Identity.Bytes, identity.data(), sizeof(stamp.Identity.Bytes));
	}
	Entry.ValueNames = std::move(names);
	Entry.FileStamps = std::move(stamps);
	return true;
}

/**
 * A step record is a record like any other: a reader takes a payload past MaxPayloadBytes for garbage,
 * so one that large would be written, indexed and then lost as a miss. Diagnostics are the only field
 * that grows without bound (a builder's log, a validator's findings), so they give way: the first lines
 * that fit are kept whole, then one line says how many were left out. BaseBytes is the payload without
 * diagnostics and without their count.
 */
std::vector<FString> FitDiagnostics (std::span<const FString> Lines, size_t BaseBytes)
{
	// Room for the count (at most 10 bytes) and the closing line (well under 128).
	constexpr size_t Reserve = 10u + 128u;
	std::vector<FString> kept;
	if (BaseBytes + Reserve > MaxPayloadBytes)
	{
		return kept;
	}
	const size_t budget = MaxPayloadBytes - BaseBytes - Reserve;
	size_t used = 0u;
	size_t count = 0u;
	for (; count < Lines.size(); ++count)
	{
		const size_t cost = static_cast<size_t>(binary::GetVarintSize(Lines[count].Len())) + Lines[count].Len();
		if (cost > budget - used)
		{
			break;
		}
		used += cost;
	}
	kept.assign(Lines.begin(), Lines.begin() + static_cast<ptrdiff_t>(count));
	kept.push_back(FString::Format(
		"... {} more diagnostic lines left out: a build state record holds at most {} MiB", Lines.size() - count,
		MaxPayloadBytes / (1024u * 1024u)));
	return kept;
}

// The step fields at the start of a step payload, as the index hashes them; nullopt if malformed.
std::optional<std::span<const uint8>> ReadStepKey (std::span<const uint8> Payload)
{
	CByteReader reader(Payload);
	std::span<const uint8> field;
	for (uint32 i = 0u; i < 4u; ++i)
	{
		if (!reader.ReadSized(field))
		{
			return std::nullopt;
		}
	}
	return Payload.first(reader.GetPosition());
}

// A step payload of a log of format Version (CurrentVersion or Version2); nullopt if malformed.
std::optional<SBuildStateEntry> DecodeStepPayload (std::span<const uint8> Payload, uint8 Version)
{
	CByteReader reader(Payload);
	SBuildStateEntry entry;
	uint8 status = 0u;
	uint64 inputCount = 0u;
	if (!reader.ReadText(entry.Step.Asset) || !reader.ReadText(entry.Step.Builder) || !reader.ReadText(entry.Step.Label)
		|| !reader.ReadText(entry.Step.Target) || !reader.ReadHash(entry.StaticKey) || !reader.ReadHash(entry.Key)
		|| !reader.ReadU8(status) || status > static_cast<uint8>(EBuildStatus::Crashed)
		|| !reader.ReadVarint(inputCount) || inputCount > reader.GetRemaining() / 23u)
	{
		return std::nullopt;
	}
	entry.Status = static_cast<EBuildStatus>(status);
	entry.Inputs.resize(static_cast<size_t>(inputCount));
	for (SDdcInput& input : entry.Inputs)
	{
		if (!reader.ReadText(input.Kind) || !reader.ReadText(input.Name) || !reader.ReadHash(input.Hash)
			|| !reader.ReadVarint(input.Size))
		{
			return std::nullopt;
		}
	}
	uint64 diagnosticCount = 0u;
	if (!reader.ReadVarint(diagnosticCount) || diagnosticCount > reader.GetRemaining())
	{
		return std::nullopt;
	}
	entry.Diagnostics.resize(static_cast<size_t>(diagnosticCount));
	for (FString& line : entry.Diagnostics)
	{
		if (!reader.ReadText(line))
		{
			return std::nullopt;
		}
	}
	// Each location takes at least 25 bytes (an empty file name, four one-byte fields, the hash).
	uint64 locationCount = 0u;
	if (!reader.ReadVarint(locationCount) || locationCount > reader.GetRemaining() / 25u)
	{
		return std::nullopt;
	}
	entry.Locations.resize(static_cast<size_t>(locationCount));
	for (SDdcValueLocation& location : entry.Locations)
	{
		uint64 storedSize = 0u;
		uint64 rawSize = 0u;
		uint8 codec = 0u;
		if (!reader.ReadText(location.File) || !reader.ReadVarint(location.Offset) || !reader.ReadVarint(storedSize)
			|| !reader.ReadVarint(rawSize) || !reader.ReadU8(codec) || !reader.ReadHash(location.RawHash)
			|| storedSize > ~0u || rawSize > ~0u || codec > static_cast<uint8>(EChunkCodec::Zstd))
		{
			return std::nullopt;
		}
		location.StoredSize = static_cast<uint32>(storedSize);
		location.RawSize = static_cast<uint32>(rawSize);
		location.Codec = static_cast<EChunkCodec>(codec);
	}
	uint64 lastWriteTime = 0u;
	std::span<const uint8> identity;
	if (!reader.ReadHash(entry.Source.Hash) || !reader.ReadVarint(entry.Source.Size)
		|| !reader.ReadLittleEndian(lastWriteTime, 8u)
		|| !reader.ReadSpan(sizeof(entry.Source.Identity.Bytes), identity))
	{
		return std::nullopt;
	}
	entry.Source.LastWriteTime = static_cast<int64>(lastWriteTime);
	std::memcpy(entry.Source.Identity.Bytes, identity.data(), sizeof(entry.Source.Identity.Bytes));
	if (Version == Version2)
	{
		// Version 2 ends at the source stamp, exactly as its own readers took it; its AnalyzeStamp is unknown (0).
		return reader.IsAtEnd() ? std::optional<SBuildStateEntry>(std::move(entry)) : std::nullopt;
	}
	if (!reader.ReadLittleEndian(entry.AnalyzeStamp, 8u))
	{
		return std::nullopt;
	}
	// M9a's optional lists (absent: both empty). Lists that do not parse read as absent: they only let the main thread judge
	// more, and a step judged on a worker records them again.
	if (!reader.IsAtEnd())
	{
		(void)ReadValueNamesAndFileStamps(reader, entry);
	}
	// Whatever follows is a later revision's field (BuildState.h): skipped, the record's checksum covered it.
	return entry;
}

// A KeyBlob record's blob, if its StaticKey is the blob's.
std::optional<std::vector<uint8>> DecodeKeyBlobPayload (
	std::span<const uint8> Payload,
	hash::SContentHash* OutStaticKey = nullptr)
{
	CByteReader reader(Payload);
	hash::SContentHash staticKey;
	if (!reader.ReadHash(staticKey))
	{
		return std::nullopt;
	}
	const std::span<const uint8> blob = Payload.subspan(reader.GetPosition());
	if (MakeStaticKey(blob) != staticKey)
	{
		return std::nullopt;
	}
	if (OutStaticKey != nullptr)
	{
		*OutStaticKey = staticKey;
	}
	return std::vector<uint8>(blob.begin(), blob.end());
}

bool IsHeaderValid (std::span<const uint8> Bytes) noexcept
{
	return Bytes.size() >= sizeof(LogHeader) && std::memcmp(Bytes.data(), LogHeader, sizeof(LogHeader)) == 0;
}

// A build state log of another format version (the header up to its last character).
bool IsOtherVersion (std::span<const uint8> Bytes) noexcept
{
	return Bytes.size() >= sizeof(LogHeader) && std::memcmp(Bytes.data(), LogHeader, LogVersionIndex) == 0
		&& Bytes[LogVersionIndex] != LogHeader[LogVersionIndex];
}

// The format version of a log this revision reads (CurrentVersion or Version2, the header's last character); nullopt for
// any other bytes.
std::optional<uint8> ReadLogVersion (std::span<const uint8> Bytes) noexcept
{
	if (Bytes.size() < sizeof(LogHeader) || std::memcmp(Bytes.data(), LogHeader, LogVersionIndex) != 0)
	{
		return std::nullopt;
	}
	const uint8 version = Bytes[LogVersionIndex];
	return version == CurrentVersion || version == Version2 ? std::optional<uint8>(version) : std::nullopt;
}


// ---------------- The step's text form ----------------

bool IsEscaped (char Ch) noexcept
{
	const uint8 byte = static_cast<uint8>(Ch);
	return Ch == '%' || Ch == '|' || byte <= 0x20u || byte == 0x7Fu;
}

void AppendEscaped (FString& Out, FStringView Field)
{
	for (const char ch : Field)
	{
		if (IsEscaped(ch))
		{
			Out.AppendFormat("%{:02X}", static_cast<uint8>(ch));
		}
		else
		{
			Out += ch;
		}
	}
}

std::optional<FString> Unescape (FStringView Field)
{
	FString out;
	for (uint32 i = 0u; i < Field.Len(); ++i)
	{
		const char ch = Field[i];
		if (ch != '%')
		{
			if (IsEscaped(ch))
			{
				return std::nullopt;
			}
			out += ch;
			continue;
		}
		uint8 byte = 0u;
		if (i + 2u >= Field.Len() || !Field.Mid(i + 1u, 2u).DecodeHex(std::span<uint8>(&byte, 1u)))
		{
			return std::nullopt;
		}
		out += static_cast<char>(byte);
		i += 2u;
	}
	return out;
}

// UTC now as 2026-10-24T12:34:56Z.
FString FormatUtcNow ()
{
	const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
	const auto day = std::chrono::floor<std::chrono::days>(now);
	const std::chrono::year_month_day date { day };
	const std::chrono::hh_mm_ss<std::chrono::seconds> time { now - day };
	return FString::Format(
		"{:04}-{:02}-{:02}T{:02}:{:02}:{:02}Z", static_cast<int32>(date.year()), static_cast<uint32>(date.month()),
		static_cast<uint32>(date.day()), time.hours().count(), time.minutes().count(), time.seconds().count());
}
}


std::filesystem::path GetBuildStatePath (const std::filesystem::path& MountRoot)
{
	return GetMountAssetsLocalDir(MountRoot) / BuildStateFileName.ToPath();
}

std::filesystem::path GetBuildJournalPath (const std::filesystem::path& MountRoot)
{
	return GetMountAssetsLocalDir(MountRoot) / BuildJournalFileName.ToPath();
}

FStringLiteral GetBuildStatusName (EBuildStatus Status) noexcept
{
	switch (Status)
	{
		case EBuildStatus::Ok: return "Ok";
		case EBuildStatus::Failed: return "Failed";
		case EBuildStatus::Crashed: return "Crashed";
	}
	return "";
}

std::optional<EBuildStatus> ParseBuildStatus (FStringView Name) noexcept
{
	for (const EBuildStatus status : { EBuildStatus::Ok, EBuildStatus::Failed, EBuildStatus::Crashed })
	{
		if (Name == GetBuildStatusName(status))
		{
			return status;
		}
	}
	return std::nullopt;
}


// ---------------- SBuildStepId ----------------

FString SBuildStepId::ToString () const
{
	FString text;
	AppendEscaped(text, Asset);
	text += '|';
	AppendEscaped(text, Builder);
	text += '|';
	AppendEscaped(text, Label);
	text += '|';
	AppendEscaped(text, Target);
	return text;
}

std::optional<SBuildStepId> SBuildStepId::Parse (FStringView Text)
{
	FStringView fields[4];
	FStringView rest = Text;
	for (uint32 i = 0u; i < 3u; ++i)
	{
		const uint32 bar = rest.Find('|');
		if (bar == FStringView::NotFound)
		{
			return std::nullopt;
		}
		fields[i] = rest.Left(bar);
		rest = rest.RightChop(bar + 1u);
	}
	if (rest.Contains('|'))
	{
		return std::nullopt;
	}
	fields[3] = rest;

	std::optional<FString> asset = Unescape(fields[0]);
	std::optional<FString> builder = Unescape(fields[1]);
	std::optional<FString> label = Unescape(fields[2]);
	std::optional<FString> target = Unescape(fields[3]);
	if (!asset || !builder || !label || !target)
	{
		return std::nullopt;
	}
	return SBuildStepId { std::move(*asset), std::move(*builder), std::move(*label), std::move(*target) };
}


// ---------------- CBuildStateLog ----------------

CBuildStateLog::SStepHash CBuildStateLog::HashStep (std::span<const uint8> StepKey) noexcept
{
	// Two independent XXH3 seeds make 128 bits ("FRTSTEP1", "FRTSTEP2" read as le64).
	return SStepHash { hash::Xxh3_64(StepKey, 0x3150455453545246ull), hash::Xxh3_64(StepKey, 0x3250455453545246ull) };
}

CBuildStateLog::~CBuildStateLog ()
{
	Close();
}

bool CBuildStateLog::Open (const std::filesystem::path& File, FString* OutError)
{
	const std::lock_guard lock(Mutex);
	Writer.Close();
	Reader.Close();
	Steps.clear();
	KeyBlobs.clear();
	bIndexLoaded = false;
	Stats = SBuildStateLogStats();
	Path = File;

	// A missing, empty or foreign file starts anew with the header: the log is rebuildable. A version-2 log (an M6 or M7
	// host's) is rewritten in this version with its records kept (BuildState.h).
	std::vector<uint8> header(sizeof(LogHeader));
	platform::CBlockingFileReader probe;
	const bool bValid = probe.Open(File) && probe.GetSize() >= sizeof(LogHeader) && probe.ReadExactAt(0u, header)
		&& IsHeaderValid(header);
	probe.Close();
	if (!bValid)
	{
		std::optional<std::vector<uint8>> kept;
		if (IsOtherVersion(header) && header[LogVersionIndex] == Version2)
		{
			if (const std::optional<std::vector<uint8>> old = platform::ReadFileBytes(File);
				old && ReadLogVersion(*old) == Version2)
			{
				CBuildStateLog index;
				index.IndexBytes(*old);
				uint32 steps = 0u;
				kept = index.CompactBytes(*old, Version2, &steps);
				log::Info(
					log::Assets,
					"'{}' is a build state log of format version 2: rewriting its {} steps in version {}, their AnalyzeStamp "
					"unknown",
					FString::FromPath(File), steps,
					FStringView(reinterpret_cast<const char*>(&LogHeader[LogVersionIndex]), 1u));
			}
		}
		if (kept)
		{
			if (!platform::WriteFileAtomic(File, *kept, true, OutError))
			{
				Path.clear();
				return false;
			}
		}
		else
		{
			if (IsOtherVersion(header))
			{
				// Rebuildable state of another engine revision (version 1 before M6): nothing to warn about.
				log::Info(
					log::Assets, "'{}' is a build state log of format version {}: starting it anew in version {}",
					FString::FromPath(File), FStringView(reinterpret_cast<const char*>(&header[LogVersionIndex]), 1u),
					FStringView(reinterpret_cast<const char*>(&LogHeader[LogVersionIndex]), 1u));
			}
			else if (std::optional<platform::SFileStat> stat = platform::Stat(File); stat && stat->Size > 0u)
			{
				log::Warning(
					log::Assets, "'{}' is not a build state log of this format: starting it anew",
					FString::FromPath(File));
			}
			if (!platform::WriteFileAtomic(File, LogHeader, true, OutError))
			{
				Path.clear();
				return false;
			}
		}
	}
	if (!OpenHandlesLocked(OutError))
	{
		Path.clear();
		return false;
	}
	return true;
}

bool CBuildStateLog::OpenHandlesLocked (FString* OutError)
{
	if (!Writer.Open(Path, true, OutError) || !Reader.Open(Path, OutError))
	{
		Writer.Close();
		Reader.Close();
		return false;
	}
	return true;
}

void CBuildStateLog::Close ()
{
	const std::lock_guard lock(Mutex);
	Writer.Close();
	Reader.Close();
	Steps.clear();
	KeyBlobs.clear();
	bIndexLoaded = false;
	Path.clear();
}

bool CBuildStateLog::IsOpen () const
{
	const std::lock_guard lock(Mutex);
	return Writer.IsOpen();
}

std::filesystem::path CBuildStateLog::GetPath () const
{
	const std::lock_guard lock(Mutex);
	return Path;
}

bool CBuildStateLog::LoadIndex (FString* OutError)
{
	const std::lock_guard lock(Mutex);
	return LoadIndexLocked(OutError);
}

bool CBuildStateLog::LoadIndexLocked (FString* OutError, std::vector<uint8>* OutBytes)
{
	if (bIndexLoaded && OutBytes == nullptr)
	{
		return true;
	}
	if (!Writer.IsOpen())
	{
		if (OutError != nullptr)
		{
			*OutError = "The build state log is not open";
		}
		return false;
	}
	if (bIndexLoaded)
	{
		// The index is current (every append went through it): only the bytes are asked for.
		std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path, OutError);
		if (!bytes)
		{
			return false;
		}
		*OutBytes = std::move(*bytes);
		return true;
	}
	FRT_CPU_SCOPE("Assets.BuildState.LoadIndex");
	const uint64 start = platform::ReadTimestamp();
	std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path, OutError);
	if (!bytes)
	{
		return false;
	}
	IndexBytes(*bytes);
	bIndexLoaded = true;
	Stats.IndexLoadMs = platform::TimestampToMilliseconds(platform::ReadTimestamp() - start);
	if (OutBytes != nullptr)
	{
		*OutBytes = std::move(*bytes);
	}
	return true;
}

void CBuildStateLog::IndexBytes (std::span<const uint8> Bytes)
{
	Steps.clear();
	KeyBlobs.clear();
	const double indexLoadMs = Stats.IndexLoadMs;
	Stats = SBuildStateLogStats();
	Stats.IndexLoadMs = indexLoadMs;
	FileSize = Bytes.size();

	// Records run to some 150 bytes: room for all of them up front, so the map never rehashes.
	Steps.reserve(Bytes.size() / 128u);
	size_t offset = ReadLogVersion(Bytes) ? sizeof(LogHeader) : 0u;
	while (offset < Bytes.size())
	{
		const std::optional<SFrame> frame = ReadFrame(Bytes, offset);
		if (!frame)
		{
			// Torn or corrupt: skip to the next magic number (a later record may follow a torn one).
			const size_t next = FindNextMagic(Bytes, offset);
			++Stats.BadRanges;
			offset = next;
			continue;
		}
		const SLocation location { offset, static_cast<uint32>(frame->Size) };
		if (frame->Kind == KindStep)
		{
			if (const std::optional<std::span<const uint8>> stepKey = ReadStepKey(frame->Payload))
			{
				Steps.insert_or_assign(HashStep(*stepKey), location);
				++Stats.Records;
			}
		}
		else if (frame->Kind == KindKeyBlob)
		{
			CByteReader reader(frame->Payload);
			hash::SContentHash staticKey;
			if (reader.ReadHash(staticKey))
			{
				KeyBlobs.try_emplace(staticKey, location);
				++Stats.Records;
			}
		}
		offset += frame->Size;
	}
}

std::optional<std::vector<uint8>> CBuildStateLog::ReadRecordLocked (const SLocation& Location, uint8 ExpectedKind)
{
	std::vector<uint8> bytes(Location.Size);
	if (!Reader.IsOpen() || !Reader.ReadExactAt(Location.Offset, bytes))
	{
		return std::nullopt;
	}
	const std::optional<SFrame> frame = ReadFrame(bytes, 0u);
	if (!frame || frame->Kind != ExpectedKind || frame->Size != bytes.size())
	{
		return std::nullopt;
	}
	return std::vector<uint8>(frame->Payload.begin(), frame->Payload.end());
}

bool CBuildStateLog::Append (const SBuildStateEntry& Entry, FString* OutError)
{
	const std::lock_guard lock(Mutex);
	if (!LoadIndexLocked(OutError))
	{
		return false;
	}

	const auto fail = [OutError] (FString Message)
	{
		if (OutError != nullptr)
		{
			*OutError = std::move(Message);
		}
		return false;
	};

	// Every record within MaxPayloadBytes, which is what readers accept (and what its u32 size holds).
	if (hash::SContentHash::Size + Entry.KeyBlob.size() > MaxPayloadBytes)
	{
		return fail(FString::Format(
			"The KeyBlob of build step {} is {} bytes; a build state record holds at most {}", Entry.Step.ToString(),
			Entry.KeyBlob.size(), MaxPayloadBytes));
	}
	const hash::SContentHash staticKey = Entry.KeyBlob.empty() ? Entry.StaticKey : MakeStaticKey(Entry.KeyBlob);
	std::vector<uint8> stepPayload = EncodeStepPayload(Entry, staticKey, Entry.Diagnostics);
	if (stepPayload.size() > MaxPayloadBytes)
	{
		const size_t baseBytes = EncodeStepPayload(Entry, staticKey, {}).size() - 1u;   // less the count of zero lines
		const std::vector<FString> diagnostics = FitDiagnostics(Entry.Diagnostics, baseBytes);
		stepPayload = EncodeStepPayload(Entry, staticKey, diagnostics);
		if (stepPayload.size() > MaxPayloadBytes)
		{
			return fail(FString::Format(
				"Build step {} has {} discovered inputs, more than a build state record of at most {} bytes holds",
				Entry.Step.ToString(), Entry.Inputs.size(), MaxPayloadBytes));
		}
		const size_t keptLines = diagnostics.empty() ? 0u : diagnostics.size() - 1u;   // less the closing line
		log::Warning(
			log::Assets, "build step {}: {} of its {} diagnostic lines did not fit its build state record",
			Entry.Step.ToString(), Entry.Diagnostics.size() - keptLines, Entry.Diagnostics.size());
	}

	std::vector<uint8> bytes;
	std::optional<SLocation> blobLocation;
	if (!Entry.KeyBlob.empty() && !KeyBlobs.contains(staticKey))
	{
		std::vector<uint8> payload;
		AppendHash(payload, staticKey);
		AppendRaw(payload, Entry.KeyBlob);
		AppendFrame(bytes, KindKeyBlob, payload);
		blobLocation = SLocation { FileSize, static_cast<uint32>(bytes.size()) };
	}
	const size_t stepStart = bytes.size();
	AppendFrame(bytes, KindStep, stepPayload);

	// One write: a crash tears at most the end of it, which the reader skips.
	if (!Writer.Append(bytes, OutError))
	{
		// Whatever part landed is garbage the reader skips; carry on after it.
		FileSize = Writer.GetSize().value_or(FileSize);
		return false;
	}
	if (blobLocation)
	{
		KeyBlobs.insert_or_assign(staticKey, *blobLocation);
		++Stats.Records;
	}
	Steps.insert_or_assign(
		HashStep(EncodeStepKey(Entry.Step)),
		SLocation { FileSize + stepStart, static_cast<uint32>(bytes.size() - stepStart) });
	++Stats.Records;
	FileSize += bytes.size();
	return true;
}

std::optional<SBuildStateEntry> CBuildStateLog::FindLocked (const SBuildStepId& Step, EBuildStateRead Read)
{
	const auto found = Steps.find(HashStep(EncodeStepKey(Step)));
	if (found == Steps.end())
	{
		return std::nullopt;
	}
	const std::optional<std::vector<uint8>> payload = ReadRecordLocked(found->second, KindStep);
	std::optional<SBuildStateEntry> entry = payload ? DecodeStepPayload(*payload, CurrentVersion) : std::nullopt;
	if (!entry)
	{
		// Changed underneath since the index was built (it never should): a miss from now on.
		Steps.erase(found);
		return std::nullopt;
	}
	if (entry->Step != Step)
	{
		return std::nullopt;   // another step with the same 128-bit hash: a miss, never its record
	}
	if (Read == EBuildStateRead::WithKeyBlob)
	{
		if (const auto blob = KeyBlobs.find(entry->StaticKey); blob != KeyBlobs.end())
		{
			if (const std::optional<std::vector<uint8>> blobPayload = ReadRecordLocked(blob->second, KindKeyBlob))
			{
				entry->KeyBlob = DecodeKeyBlobPayload(*blobPayload).value_or(std::vector<uint8>());
			}
		}
	}
	return entry;
}

std::optional<SBuildStateEntry> CBuildStateLog::Find (const SBuildStepId& Step, EBuildStateRead Read)
{
	const std::lock_guard lock(Mutex);
	if (!LoadIndexLocked(nullptr))
	{
		return std::nullopt;
	}
	return FindLocked(Step, Read);
}

std::optional<std::vector<uint8>> CBuildStateLog::FindKeyBlob (const hash::SContentHash& StaticKey)
{
	const std::lock_guard lock(Mutex);
	if (!LoadIndexLocked(nullptr))
	{
		return std::nullopt;
	}
	const auto found = KeyBlobs.find(StaticKey);
	if (found == KeyBlobs.end())
	{
		return std::nullopt;
	}
	const std::optional<std::vector<uint8>> payload = ReadRecordLocked(found->second, KindKeyBlob);
	return payload ? DecodeKeyBlobPayload(*payload) : std::nullopt;
}

std::vector<SBuildStateEntry> CBuildStateLog::DecodeLatestSteps (
	std::span<const uint8> Bytes,
	uint8 Version,
	EBuildStateRead Read) const
{
	std::vector<SBuildStateEntry> entries;
	entries.reserve(Steps.size());
	for (const auto& [stepHash, location] : Steps)
	{
		const std::optional<SFrame> frame =
			location.Offset + location.Size <= Bytes.size() ? ReadFrame(Bytes, location.Offset) : std::nullopt;
		std::optional<SBuildStateEntry> entry =
			frame && frame->Kind == KindStep ? DecodeStepPayload(frame->Payload, Version) : std::nullopt;
		if (!entry)
		{
			continue;
		}
		if (Read == EBuildStateRead::WithKeyBlob)
		{
			// The blob from the same bytes, as FindLocked reads it from the file; none when the log no longer holds it.
			if (const auto blob = KeyBlobs.find(entry->StaticKey);
				blob != KeyBlobs.end() && blob->second.Offset + blob->second.Size <= Bytes.size())
			{
				const std::optional<SFrame> blobFrame = ReadFrame(Bytes, blob->second.Offset);
				if (blobFrame && blobFrame->Kind == KindKeyBlob)
				{
					entry->KeyBlob = DecodeKeyBlobPayload(blobFrame->Payload).value_or(std::vector<uint8>());
				}
			}
		}
		entries.push_back(std::move(*entry));
	}
	std::sort(
		entries.begin(), entries.end(),
		[] (const SBuildStateEntry& A, const SBuildStateEntry& B) { return IsStepBefore(A.Step, B.Step); });
	return entries;
}

void CBuildStateLog::ForEachStep (TFunctionRef<void(const SBuildStateEntry&)> Visit, EBuildStateRead Read)
{
	std::vector<SBuildStateEntry> steps;
	{
		const std::lock_guard lock(Mutex);
		// One read of the file serves the index (on the first use), every latest record and the blobs those name: no read
		// per record.
		std::vector<uint8> bytes;
		if (!LoadIndexLocked(nullptr, &bytes))
		{
			return;
		}
		steps = DecodeLatestSteps(bytes, CurrentVersion, Read);
	}
	// Outside the lock: the visitor may call back into the log.
	for (const SBuildStateEntry& entry : steps)
	{
		Visit(entry);
	}
}

std::vector<hash::SContentHash> CBuildStateLog::CollectKeys ()
{
	std::vector<hash::SContentHash> keys;
	ForEachStep([&keys] (const SBuildStateEntry& Entry) { keys.push_back(Entry.Key); });
	std::sort(keys.begin(), keys.end());
	keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
	return keys;
}

std::optional<std::vector<hash::SContentHash>> CBuildStateLog::ReadKeys (
	const std::filesystem::path& File,
	FString* OutError)
{
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(File, OutError);
	if (!bytes)
	{
		return std::nullopt;
	}
	// This version's log or a version-2 one (an M6 or M7 host's, BuildState.h): its values stay pinned.
	const std::optional<uint8> version = ReadLogVersion(*bytes);
	if (!version)
	{
		if (OutError != nullptr)
		{
			*OutError = "not a build state log of this format";
		}
		return std::nullopt;
	}
	// An index of the bytes in memory, as LoadIndex builds one: the latest record of each step. The log
	// object opens no file.
	CBuildStateLog index;
	index.IndexBytes(*bytes);
	std::vector<hash::SContentHash> keys;
	keys.reserve(index.Steps.size());
	for (const auto& [stepHash, location] : index.Steps)
	{
		const std::optional<SFrame> frame = ReadFrame(*bytes, location.Offset);
		if (frame && frame->Kind == KindStep)
		{
			if (const std::optional<SBuildStateEntry> entry = DecodeStepPayload(frame->Payload, *version))
			{
				keys.push_back(entry->Key);
			}
		}
	}
	std::sort(keys.begin(), keys.end());
	keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
	return keys;
}

bool CBuildStateLog::ReadEntries (
	const std::filesystem::path& File,
	TFunctionRef<void(const SBuildStateEntry&)> Visit,
	FString* OutError,
	EBuildStateRead Read)
{
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(File, OutError);
	if (!bytes)
	{
		return false;
	}
	// This version's log or a version-2 one (BuildState.h), whose entries have no AnalyzeStamp.
	const std::optional<uint8> version = ReadLogVersion(*bytes);
	if (!version)
	{
		if (OutError != nullptr)
		{
			*OutError = "not a build state log of this format";
		}
		return false;
	}
	CBuildStateLog index;
	index.IndexBytes(*bytes);
	for (const SBuildStateEntry& entry : index.DecodeLatestSteps(*bytes, *version, Read))
	{
		Visit(entry);
	}
	return true;
}

std::vector<uint8> CBuildStateLog::CompactBytes (std::span<const uint8> Old, uint8 Version, uint32* OutSteps) const
{
	// Steps in byte order of their fields (decoded from the copy in memory: one read, not one per
	// step); each KeyBlob just before the first step that names it.
	std::vector<std::pair<SBuildStateEntry, SLocation>> steps;
	steps.reserve(Steps.size());
	for (const auto& [stepHash, location] : Steps)
	{
		const std::optional<SFrame> frame =
			location.Offset + location.Size <= Old.size() ? ReadFrame(Old, location.Offset) : std::nullopt;
		if (frame && frame->Kind == KindStep)
		{
			if (std::optional<SBuildStateEntry> entry = DecodeStepPayload(frame->Payload, Version))
			{
				steps.emplace_back(std::move(*entry), location);
			}
		}
	}
	std::sort(
		steps.begin(), steps.end(),
		[] (const auto& A, const auto& B) { return IsStepBefore(A.first.Step, B.first.Step); });

	std::vector<uint8> bytes(LogHeader, LogHeader + sizeof(LogHeader));
	std::unordered_set<hash::SContentHash, hash::SContentHashHasher> written;
	uint32 stepCount = 0u;
	for (const auto& [entry, location] : steps)
	{
		// This version's record whole, with whatever a later revision appended to it (BuildState.h); a version-2 record in
		// this version's encoding, its AnalyzeStamp 0.
		std::vector<uint8> payload;
		if (Version != CurrentVersion)
		{
			payload = EncodeStepPayload(entry, entry.StaticKey, entry.Diagnostics);
			if (payload.size() > MaxPayloadBytes)
			{
				continue;   // 8 bytes more than a record holds: the step is judged again, as a step without a record
			}
		}
		if (const auto blob = KeyBlobs.find(entry.StaticKey);
			blob != KeyBlobs.end() && written.insert(entry.StaticKey).second)
		{
			const SLocation& blobLocation = blob->second;
			if (blobLocation.Offset + blobLocation.Size <= Old.size() && ReadFrame(Old, blobLocation.Offset))
			{
				AppendRaw(bytes, Old.subspan(static_cast<size_t>(blobLocation.Offset), blobLocation.Size));
			}
		}
		if (Version == CurrentVersion)
		{
			AppendRaw(bytes, Old.subspan(static_cast<size_t>(location.Offset), location.Size));
		}
		else
		{
			AppendFrame(bytes, KindStep, payload);
		}
		++stepCount;
	}
	if (OutSteps != nullptr)
	{
		*OutSteps = stepCount;
	}
	return bytes;
}

bool CBuildStateLog::Compact (FString* OutError)
{
	FRT_CPU_SCOPE("Assets.BuildState.Compact");
	const std::lock_guard lock(Mutex);
	if (!LoadIndexLocked(OutError))
	{
		return false;
	}
	const std::optional<std::vector<uint8>> old = platform::ReadFileBytes(Path, OutError);
	if (!old)
	{
		return false;
	}
	const std::vector<uint8> bytes = CompactBytes(*old, CurrentVersion);

	Writer.Close();
	Reader.Close();
	const bool bWritten = platform::WriteFileAtomic(Path, bytes, true, OutError);
	// Reopen either way: after a failure the old log is still there, intact.
	if (!OpenHandlesLocked(bWritten ? OutError : nullptr))
	{
		bIndexLoaded = false;
		return false;
	}
	if (!bWritten)
	{
		return false;
	}
	IndexBytes(bytes);
	return true;
}

SBuildStateLogStats CBuildStateLog::GetStats ()
{
	const std::lock_guard lock(Mutex);
	LoadIndexLocked(nullptr);
	SBuildStateLogStats stats = Stats;
	stats.FileBytes = FileSize;
	stats.Steps = static_cast<uint32>(Steps.size());
	stats.KeyBlobs = static_cast<uint32>(KeyBlobs.size());

	// Live: the header, every step's latest record and the blobs those name (read to know which).
	uint64 live = sizeof(LogHeader);
	std::unordered_set<hash::SContentHash, hash::SContentHashHasher> named;
	for (const auto& [key, location] : Steps)
	{
		live += location.Size;
		if (const std::optional<std::vector<uint8>> payload = ReadRecordLocked(location, KindStep))
		{
			CByteReader reader(*payload);
			std::span<const uint8> field;
			hash::SContentHash staticKey;
			if (reader.ReadSized(field) && reader.ReadSized(field) && reader.ReadSized(field) && reader.ReadSized(field)
				&& reader.ReadHash(staticKey) && KeyBlobs.contains(staticKey) && named.insert(staticKey).second)
			{
				live += KeyBlobs.at(staticKey).Size;
			}
		}
	}
	stats.DeadBytes = stats.FileBytes > live ? stats.FileBytes - live : 0u;
	return stats;
}


// ---------------- CBuildJournal ----------------

CBuildJournal::~CBuildJournal ()
{
	Close();
}


namespace
{
// A journal's B lines without a later E, by step text (sorted): its text form and its B line. A last line without its
// line break is torn: ignored.
std::vector<std::pair<FString, FString>> ReadOpenSteps (const std::filesystem::path& File)
{
	std::vector<std::pair<FString, FString>> open;
	if (const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(File, nullptr))
	{
		FStringView text(reinterpret_cast<const char*>(bytes->data()), bytes->size());
		while (!text.IsEmpty())
		{
			const uint32 end = text.Find('\n');
			if (end == FStringView::NotFound)
			{
				break;
			}
			const FStringView line = text.Left(end).TrimEnd();
			text = text.RightChop(end + 1u);

			FStringView rest = line;
			const FStringView kind = rest.ConsumeToken(' ');
			const FStringView step = rest.ConsumeToken(' ');
			if (step.IsEmpty() || !SBuildStepId::Parse(step))
			{
				continue;
			}
			const auto found =
				std::find_if(open.begin(), open.end(), [&step] (const auto& Entry) { return Entry.first == step; });
			if (kind == "B")
			{
				if (found == open.end())
				{
					open.emplace_back(FString(step), FString(line));
				}
				else
				{
					found->second = line;
				}
			}
			else if (kind == "E" && found != open.end())
			{
				open.erase(found);
			}
		}
	}
	std::sort(open.begin(), open.end(), [] (const auto& A, const auto& B) { return A.first < B.first; });
	return open;
}

// The StaticKey of a B line ("B <step> <time> <statickey>"); nullopt for a line without one.
std::optional<hash::SContentHash> ParseBeginKey (FStringView Line)
{
	FStringView rest = Line;
	(void)rest.ConsumeToken(' ');   // B
	(void)rest.ConsumeToken(' ');   // the step
	(void)rest.ConsumeToken(' ');   // the time
	const FStringView key = rest.ConsumeToken(' ');
	return key.IsEmpty() ? std::nullopt : hash::SContentHash::Parse(key);
}

// The time of a B line as FormatUtcNow writes it ("2026-10-24T12:34:56Z"); empty for a line without one in that form.
FStringView ParseBeginTime (FStringView Line)
{
	FStringView rest = Line;
	(void)rest.ConsumeToken(' ');   // B
	(void)rest.ConsumeToken(' ');   // the step
	const FStringView time = rest.ConsumeToken(' ');
	const bool bShaped = time.Len() == 20u && time[4] == '-' && time[7] == '-' && time[10] == 'T' && time[13] == ':'
		&& time[16] == ':' && time[19] == 'Z';
	return bShaped ? time : FStringView();
}
}


std::vector<SCrashedBuildStep> CBuildJournal::ReadCrashedSteps (
	const std::filesystem::path& File,
	FStringView BegunBefore)
{
	std::vector<SCrashedBuildStep> crashed;
	for (const auto& [step, line] : ReadOpenSteps(File))
	{
		// Times of one fixed form compare as text, in time order.
		const FStringView began = ParseBeginTime(line.View());
		if (!BegunBefore.IsEmpty() && !began.IsEmpty() && began >= BegunBefore)
		{
			continue;
		}
		if (std::optional<SBuildStepId> id = SBuildStepId::Parse(step))
		{
			crashed.push_back(SCrashedBuildStep { std::move(*id), ParseBeginKey(line) });
		}
	}
	return crashed;
}

bool CBuildJournal::Open (const std::filesystem::path& File, FString* OutError)
{
	const std::lock_guard lock(Mutex);
	Writer.Close();
	Crashed.clear();
	CrashedKeys.clear();
	Path = File;

	const std::vector<std::pair<FString, FString>> open = ReadOpenSteps(File);
	FString kept;
	for (const auto& [step, line] : open)
	{
		Crashed.push_back(step);
		CrashedKeys.push_back(ParseBeginKey(line));
		kept += line;
		kept += '\n';
	}
	if (!platform::WriteFileAtomic(File, kept.AsBytes(), true, OutError) || !Writer.Open(File, true, OutError))
	{
		Writer.Close();
		Path.clear();
		return false;
	}
	for (const FString& step : Crashed)
	{
		log::Warning(log::Assets, "build step {} crashed its process last time: skipped until it is retried", step);
	}
	return true;
}

void CBuildJournal::Close ()
{
	const std::lock_guard lock(Mutex);
	Writer.Close();
	Crashed.clear();
	CrashedKeys.clear();
	Path.clear();
}

bool CBuildJournal::IsOpen () const
{
	const std::lock_guard lock(Mutex);
	return Writer.IsOpen();
}

std::vector<SBuildStepId> CBuildJournal::GetCrashedSteps () const
{
	const std::lock_guard lock(Mutex);
	std::vector<SBuildStepId> steps;
	for (const FString& text : Crashed)
	{
		if (std::optional<SBuildStepId> step = SBuildStepId::Parse(text))
		{
			steps.push_back(std::move(*step));
		}
	}
	return steps;
}

std::vector<SCrashedBuildStep> CBuildJournal::GetCrashedStepKeys () const
{
	const std::lock_guard lock(Mutex);
	std::vector<SCrashedBuildStep> steps;
	for (size_t i = 0u; i < Crashed.size(); ++i)
	{
		if (std::optional<SBuildStepId> step = SBuildStepId::Parse(Crashed[i]))
		{
			steps.push_back(SCrashedBuildStep { std::move(*step), CrashedKeys[i] });
		}
	}
	return steps;
}

bool CBuildJournal::IsCrashed (const SBuildStepId& Step) const
{
	const FString text = Step.ToString();
	const std::lock_guard lock(Mutex);
	return std::binary_search(Crashed.begin(), Crashed.end(), text);
}

bool CBuildJournal::AppendLineLocked (FStringView Line, FString* OutError)
{
	if (!Writer.IsOpen())
	{
		if (OutError != nullptr)
		{
			*OutError = "The build journal is not open";
		}
		return false;
	}
	return Writer.Append(Line.AsBytes(), OutError);
}

void CBuildJournal::ClearCrashedLocked (const FString& StepText)
{
	const auto found = std::lower_bound(Crashed.begin(), Crashed.end(), StepText);
	if (found != Crashed.end() && *found == StepText)
	{
		CrashedKeys.erase(CrashedKeys.begin() + (found - Crashed.begin()));
		Crashed.erase(found);
	}
}

bool CBuildJournal::BeginStep (const SBuildStepId& Step, FString* OutError, const hash::SContentHash* StaticKey)
{
	const FString line = StaticKey != nullptr
		? FString::Format("B {} {} {}\n", Step.ToString(), FormatUtcNow(), StaticKey->ToString())
		: FString::Format("B {} {}\n", Step.ToString(), FormatUtcNow());
	const std::lock_guard lock(Mutex);
	return AppendLineLocked(line, OutError);
}

bool CBuildJournal::EndStep (const SBuildStepId& Step, EBuildStatus Result, FString* OutError)
{
	const FString text = Step.ToString();
	const FString line = FString::Format("E {} {}\n", text, GetBuildStatusName(Result));
	const std::lock_guard lock(Mutex);
	ClearCrashedLocked(text);
	return AppendLineLocked(line, OutError);
}

bool CBuildJournal::Retry (const SBuildStepId& Step, FString* OutError)
{
	const FString text = Step.ToString();
	const FString line = FString::Format("E {} Retry\n", text);
	const std::lock_guard lock(Mutex);
	ClearCrashedLocked(text);
	return AppendLineLocked(line, OutError);
}
}
