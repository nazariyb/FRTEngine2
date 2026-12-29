#include "Assets/Meta/OpJournal.h"

#include <cstring>
#include <span>
#include <utility>

#include "Assets/ByteStream.h"
#include "Assets/RecordFrames.h"
#include "Platform/FileMove.h"
#include "Platform/Platform.h"
#include "Unicode/DisplayText.h"


namespace frt::assets
{
namespace
{
// Frame kinds. The payload of each starts with a format byte, so a later layout is told apart rather than misread.
// Format 2 gave each step its precondition (SAssetOpStep::Prior), format 3 two kinds more (MakeFolder, RemoveEmptyFolder), a
// Move's and a Trash's Hash and a CopyFile's Prior. A log of an earlier format, which an earlier build may have left
// unfinished, still reads back: a format-1 WriteFile Unchecked, a Move and a Trash without a hash to compare.
constexpr uint8 BeginKind = 'B';
constexpr uint8 StepKind = 'S';
constexpr uint8 EndKind = 'E';
constexpr uint8 kHoldKind = 'H';
constexpr uint8 kDoneKind = 'D';
constexpr uint8 PayloadFormat = 3u;
constexpr uint8 PayloadFormatNoPrior = 1u;
constexpr uint8 kPayloadFormatNoFolders = 2u;

void AppendGuid (std::vector<uint8>& Out, const SGuid& Guid)
{
	binary::AppendRaw(Out, std::span<const uint8>(Guid.Bytes, SGuid::Size));
}

bool ReadGuid (binary::CByteReader& Reader, SGuid& Out) noexcept
{
	std::span<const uint8> bytes;
	if (!Reader.ReadSpan(SGuid::Size, bytes))
	{
		return false;
	}
	std::memcpy(Out.Bytes, bytes.data(), SGuid::Size);
	return true;
}

bool ReadFormat (binary::CByteReader& Reader, uint8* OutFormat = nullptr) noexcept
{
	uint8 format = 0u;
	if (!Reader.ReadU8(format) || format < PayloadFormatNoPrior || format > PayloadFormat)
	{
		return false;
	}
	if (OutFormat != nullptr)
	{
		*OutFormat = format;
	}
	return true;
}

// Begin: format, op id, verb, planned GUIDs, add files, step count.
std::vector<uint8> EncodeBeginPayload (const SOpJournalEntry& Entry)
{
	std::vector<uint8> payload;
	payload.push_back(PayloadFormat);
	AppendGuid(payload, Entry.Op.Id);
	binary::AppendText(payload, Entry.Op.Verb);
	binary::AppendVarint(payload, Entry.Op.PlannedGuids.size());
	for (const SGuid& guid : Entry.Op.PlannedGuids)
	{
		AppendGuid(payload, guid);
	}
	binary::AppendVarint(payload, Entry.AddFiles.size());
	for (const FString& file : Entry.AddFiles)
	{
		binary::AppendText(payload, file);
	}
	binary::AppendVarint(payload, Entry.Op.Steps.size());
	return payload;
}

// Step: format, op id, index, kind, path, to-path, bytes, hash, prior, prior hash.
std::vector<uint8> EncodeStepPayload (const SGuid& OpId, size_t Index, const SAssetOpStep& Step)
{
	std::vector<uint8> payload;
	payload.push_back(PayloadFormat);
	AppendGuid(payload, OpId);
	binary::AppendVarint(payload, Index);
	payload.push_back(static_cast<uint8>(Step.Kind));
	binary::AppendText(payload, Step.Path);
	binary::AppendText(payload, Step.ToPath);
	binary::AppendSized(payload, Step.Bytes);
	binary::AppendHash(payload, Step.Hash);
	payload.push_back(static_cast<uint8>(Step.Prior));
	binary::AppendHash(payload, Step.PriorHash);
	return payload;
}


struct SBeginRecord
{
	SOpJournalEntry Entry;
	uint64 StepCount = 0u;
};


std::optional<SBeginRecord> DecodeBegin (std::span<const uint8> Payload)
{
	binary::CByteReader reader(Payload);
	SBeginRecord record;
	uint64 count = 0u;
	if (!ReadFormat(reader) || !ReadGuid(reader, record.Entry.Op.Id) || !reader.ReadText(record.Entry.Op.Verb)
		|| !reader.ReadVarint(count) || count > reader.GetRemaining() / SGuid::Size)
	{
		return std::nullopt;
	}
	record.Entry.Op.PlannedGuids.resize(static_cast<size_t>(count));
	for (SGuid& guid : record.Entry.Op.PlannedGuids)
	{
		if (!ReadGuid(reader, guid))
		{
			return std::nullopt;
		}
	}
	if (!reader.ReadVarint(count) || count > reader.GetRemaining())
	{
		return std::nullopt;
	}
	record.Entry.AddFiles.resize(static_cast<size_t>(count));
	for (FString& file : record.Entry.AddFiles)
	{
		if (!reader.ReadText(file))
		{
			return std::nullopt;
		}
	}
	if (!reader.ReadVarint(record.StepCount) || !reader.IsAtEnd())
	{
		return std::nullopt;
	}
	return record;
}

std::optional<SAssetOpStep> DecodeStep (std::span<const uint8> Payload, const SGuid& OpId, uint64 Index)
{
	binary::CByteReader reader(Payload);
	SGuid id;
	uint8 format = 0u;
	uint64 index = 0u;
	uint8 kind = 0u;
	SAssetOpStep step;
	std::span<const uint8> bytes;
	const auto isKnownKind = [&format] (uint8 Kind)
	{
		const EAssetOpStep last =
			format <= kPayloadFormatNoFolders ? EAssetOpStep::Trash : EAssetOpStep::RemoveEmptyFolder;
		return Kind <= static_cast<uint8>(last);
	};
	if (!ReadFormat(reader, &format) || !ReadGuid(reader, id) || id != OpId || !reader.ReadVarint(index)
		|| index != Index || !reader.ReadU8(kind) || !isKnownKind(kind) || !reader.ReadText(step.Path)
		|| !reader.ReadText(step.ToPath) || !reader.ReadSized(bytes) || !reader.ReadHash(step.Hash))
	{
		return std::nullopt;
	}
	step.Prior = EAssetOpPrior::Unchecked;
	if (format != PayloadFormatNoPrior)
	{
		uint8 prior = 0u;
		if (!reader.ReadU8(prior) || prior > static_cast<uint8>(EAssetOpPrior::Unchecked)
			|| !reader.ReadHash(step.PriorHash))
		{
			return std::nullopt;
		}
		step.Prior = static_cast<EAssetOpPrior>(prior);
	}
	if (!reader.IsAtEnd())
	{
		return std::nullopt;
	}
	step.Kind = static_cast<EAssetOpStep>(kind);
	step.Bytes.assign(bytes.begin(), bytes.end());
	return step;
}

std::optional<SGuid> DecodeEnd (std::span<const uint8> Payload)
{
	binary::CByteReader reader(Payload);
	SGuid id;
	if (!ReadFormat(reader) || !ReadGuid(reader, id) || !reader.IsAtEnd())
	{
		return std::nullopt;
	}
	return id;
}


// Hold: format, op id, the reason, whether what is missing had been looked for.
struct HoldNote_D
{
	FString Why;
	bool bLooked = false;
};


std::vector<uint8> EncodeHoldPayload (const SGuid& OpId, FStringView Why, bool bLooked)
{
	std::vector<uint8> payload;
	payload.push_back(PayloadFormat);
	AppendGuid(payload, OpId);
	binary::AppendText(payload, Why);
	payload.push_back(bLooked ? 1u : 0u);
	return payload;
}

std::optional<HoldNote_D> DecodeHold (std::span<const uint8> Payload, const SGuid& OpId)
{
	binary::CByteReader reader(Payload);
	SGuid id;
	HoldNote_D note;
	uint8 looked = 0u;
	if (!ReadFormat(reader) || !ReadGuid(reader, id) || id != OpId || !reader.ReadText(note.Why)
		|| !reader.ReadU8(looked) || looked > 1u || !reader.IsAtEnd())
	{
		return std::nullopt;
	}
	note.bLooked = looked != 0u;
	return note;
}


// Note: format, op id, the step's number, whether it is done.
struct StepNote_D
{
	uint64 Step = 0u;
	bool bDone = false;
};


std::vector<uint8> EncodeNotePayload (const SGuid& OpId, const StepNote_D& Note)
{
	std::vector<uint8> payload;
	payload.push_back(PayloadFormat);
	AppendGuid(payload, OpId);
	binary::AppendVarint(payload, Note.Step);
	payload.push_back(Note.bDone ? 1u : 0u);
	return payload;
}

std::optional<StepNote_D> DecodeNote (std::span<const uint8> Payload, const SGuid& OpId)
{
	binary::CByteReader reader(Payload);
	SGuid id;
	StepNote_D note;
	uint8 done = 0u;
	if (!ReadFormat(reader) || !ReadGuid(reader, id) || id != OpId || !reader.ReadVarint(note.Step)
		|| !reader.ReadU8(done) || done > 1u || !reader.IsAtEnd())
	{
		return std::nullopt;
	}
	note.bDone = done != 0u;
	return note;
}

/**
 * The Begin frame and the step frames into Out. False, with Out partial, when a payload is past what a reader takes: such
 * a frame would read back as a torn tail, so the op that Begin reported durable would be dropped.
 */
bool EncodeBeginFrames (const SOpJournalEntry& Entry, std::vector<uint8>& Out, FString* OutError)
{
	const auto append = [&Out, OutError] (uint8 Kind, const std::vector<uint8>& Payload)
	{
		if (Payload.size() > record_frames::MaxPayloadBytes)
		{
			if (OutError != nullptr)
			{
				*OutError = FString::Format(
					"a frame of {} bytes is past the journal's limit of {} bytes", Payload.size(),
					record_frames::MaxPayloadBytes);
			}
			return false;
		}
		record_frames::AppendFrame(Out, Kind, Payload);
		return true;
	};
	if (!append(BeginKind, EncodeBeginPayload(Entry)))
	{
		return false;
	}
	for (size_t index = 0u; index < Entry.Op.Steps.size(); ++index)
	{
		if (!append(StepKind, EncodeStepPayload(Entry.Op.Id, index, Entry.Op.Steps[index])))
		{
			return false;
		}
	}
	return true;
}
}


namespace
{
[[nodiscard]] bool HasWholeFrameAfter (std::span<const uint8> Bytes, size_t Offset)
{
	for (size_t at = record_frames::FindNextMagic(Bytes, Offset); at < Bytes.size();
		at = record_frames::FindNextMagic(Bytes, at))
	{
		if (record_frames::ReadFrame(Bytes, at).has_value())
		{
			return true;
		}
	}
	return false;
}
}


bool FitsOpJournalFrame (const SAssetOpStep& Step) noexcept
{
	// EncodeStepPayload's layout, with every varint at its widest.
	constexpr size_t VarintBytes = 10u;
	const size_t size = 1u + SGuid::Size + VarintBytes + 1u + VarintBytes + Step.Path.View().AsBytes().size()
		+ VarintBytes + Step.ToPath.View().AsBytes().size() + VarintBytes + Step.Bytes.size() + hash::SContentHash::Size
		+ 1u + hash::SContentHash::Size;
	return size <= record_frames::MaxPayloadBytes;
}

bool FitsOpJournal (const SOpJournalEntry& Entry) noexcept
{
	// EncodeBeginPayload's layout, with every varint at its widest.
	constexpr size_t varintBytes = 10u;
	size_t size = 1u + SGuid::Size + varintBytes + Entry.Op.Verb.View().AsBytes().size() + varintBytes
		+ Entry.Op.PlannedGuids.size() * SGuid::Size + varintBytes + varintBytes;
	for (const FString& file : Entry.AddFiles)
	{
		size += varintBytes + file.View().AsBytes().size();
	}
	return size <= record_frames::MaxPayloadBytes;
}

std::vector<uint8> EncodeOpJournalBegin (const SOpJournalEntry& Entry)
{
	std::vector<uint8> bytes;
	(void)EncodeBeginFrames(Entry, bytes, nullptr);
	return bytes;
}

std::vector<uint8> EncodeOpJournalEnd (const SGuid& OpId)
{
	std::vector<uint8> payload;
	payload.push_back(PayloadFormat);
	AppendGuid(payload, OpId);
	std::vector<uint8> bytes;
	record_frames::AppendFrame(bytes, EndKind, payload);
	return bytes;
}

/**
 * Frames in order. An op is a Begin, then exactly its steps by index, then an End with its id. Anything that breaks that
 * shape (a frame that fails its checksum, a step of another op or out of order, an End of another op) ends the reading
 * there: the log is appended by one writer, so a bad frame at its end is the torn tail of a crash, and an op whose
 * steps were not all logged had not started touching the disk. A whole frame of a format this build does not know is no such
 * tail but a newer engine's operation, which only that engine can finish. Nor is a frame that does not read while a later
 * one does: a crash tears off the end. Behind the last step there are only notes, and one that a power cut has taken away
 * is passed over.
 */
bool ReadOpJournal (const std::filesystem::path& File, SOpJournalContents& Out, FString* OutError)
{
	Out = SOpJournalContents();
	std::error_code ec;
	if (!std::filesystem::exists(File, ec))
	{
		return true;
	}
	std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(File, OutError);
	if (!bytes.has_value())
	{
		return false;
	}
	Out.bEmpty = bytes->empty();

	std::optional<SBeginRecord> open;
	size_t offset = 0u;
	while (offset < bytes->size())
	{
		const std::optional<record_frames::SFrame> frame = record_frames::ReadFrame(*bytes, offset);
		const bool bWholeOp = open.has_value() && open->Entry.Op.Steps.size() == open->StepCount;
		if (!frame.has_value() && bWholeOp)
		{
			offset = record_frames::FindNextMagic(*bytes, offset);
			Out.bDroppedTail = true;
			continue;
		}
		if (!frame.has_value() && HasWholeFrameAfter(*bytes, offset))
		{
			Out = SOpJournalContents();
			Out.bEmpty = false;
			Out.bDamaged = true;
			if (OutError != nullptr)
			{
				*OutError = FString::Format(
					"'{}' is damaged: {} in it may be half done, and nobody can finish it. Look at the files that it was "
					"to change, and then abandon it",
					unicode::ToDisplayText(FString::FromPath(File)),
					open.has_value()
						? FString::Format("the operation '{}'", open->Entry.Op.Verb)
						: FString("an operation"));
			}
			return false;
		}
		if (!frame.has_value())
		{
			break;
		}
		if (!frame->Payload.empty() && (frame->Payload[0] == 0u || frame->Payload[0] > PayloadFormat))
		{
			const uint32 format = frame->Payload[0];
			Out = SOpJournalContents();
			Out.bEmpty = false;
			if (OutError != nullptr)
			{
				*OutError = FString::Format(
					"a newer engine wrote '{}' (its format is {}, this engine reads up to {}): "
					"finish the operation there, with the engine that began it",
					unicode::ToDisplayText(FString::FromPath(File)), format, uint32(PayloadFormat));
			}
			return false;
		}
		bool bShaped = false;
		if (frame->Kind == BeginKind)
		{
			open = DecodeBegin(frame->Payload);
			Out.Held.Clear();
			Out.bLooked = false;
			Out.Done.clear();
			bShaped = open.has_value();
		}
		else if (frame->Kind == StepKind && open.has_value() && open->Entry.Op.Steps.size() < open->StepCount)
		{
			std::optional<SAssetOpStep> step =
				DecodeStep(frame->Payload, open->Entry.Op.Id, open->Entry.Op.Steps.size());
			if (step.has_value())
			{
				open->Entry.Op.Steps.push_back(std::move(*step));
				bShaped = true;
			}
		}
		else if (frame->Kind == kHoldKind && bWholeOp)
		{
			std::optional<HoldNote_D> note = DecodeHold(frame->Payload, open->Entry.Op.Id);
			bShaped = note.has_value();
			if (bShaped)
			{
				Out.Held = std::move(note->Why);
				Out.bLooked = note->bLooked;
			}
		}
		else if (frame->Kind == kDoneKind && bWholeOp)
		{
			const std::optional<StepNote_D> note = DecodeNote(frame->Payload, open->Entry.Op.Id);
			bShaped = note.has_value() && note->Step < open->StepCount;
			if (bShaped)
			{
				Out.Done.resize(open->StepCount, false);
				Out.Done[note->Step] = note->bDone;
			}
		}
		else if (frame->Kind == EndKind && open.has_value())
		{
			const std::optional<SGuid> id = DecodeEnd(frame->Payload);
			if (id.has_value() && *id == open->Entry.Op.Id)
			{
				open.reset();
				Out.Held.Clear();
				Out.bLooked = false;
				Out.Done.clear();
				bShaped = true;
			}
		}
		if (!bShaped)
		{
			break;
		}
		offset += frame->Size;
	}

	Out.bDroppedTail = Out.bDroppedTail || offset < bytes->size();
	if (open.has_value())
	{
		if (open->Entry.Op.Steps.size() == open->StepCount)
		{
			Out.Unfinished = std::move(open->Entry);
		}
		else
		{
			Out.bDroppedTail = true;
		}
	}
	return true;
}


COpJournal::COpJournal (std::filesystem::path InFile)
	: File(std::move(InFile))
{}

bool COpJournal::Begin (const SOpJournalEntry& Entry, FString* OutError)
{
	std::vector<uint8> bytes;
	if (!EncodeBeginFrames(Entry, bytes, OutError))
	{
		return false;
	}
	if (!Writer.IsOpen() && !Writer.Open(File, true, OutError))
	{
		return false;
	}
	return Writer.Append(bytes, OutError) && Writer.Flush(OutError);
}

bool COpJournal::AppendNote (std::span<const uint8> Frame, FString* OutError)
{
	return (Writer.IsOpen() || Writer.Open(File, true, OutError)) && Writer.Append(Frame, OutError);
}

bool COpJournal::Note (const SGuid& OpId, size_t Step, bool bDone, FString* OutError)
{
	std::vector<uint8> bytes;
	record_frames::AppendFrame(bytes, kDoneKind, EncodeNotePayload(OpId, { Step, bDone }));
	return AppendNote(bytes, OutError);
}

bool COpJournal::Hold (const SGuid& OpId, FStringView Why, bool bLooked, FString* OutError)
{
	std::vector<uint8> bytes;
	record_frames::AppendFrame(bytes, kHoldKind, EncodeHoldPayload(OpId, Why, bLooked));
	return AppendNote(bytes, OutError) && Writer.Flush(OutError);
}

bool COpJournal::End (const SGuid& OpId, FString* OutError)
{
	return AppendNote(EncodeOpJournalEnd(OpId), OutError) && Writer.Flush(OutError) && Clear(OutError);
}

bool COpJournal::Clear (FString* OutError)
{
	Writer.Close();
	// Once more when whoever has just opened it, a scanner above all, has let go: a rename would wait for him as long.
	return platform::RemoveFile(File)
		|| (platform::CanOpenForDelete(File, OutError) && platform::RemoveFile(File, OutError));
}
}
