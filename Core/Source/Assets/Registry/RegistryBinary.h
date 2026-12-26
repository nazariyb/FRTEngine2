#pragma once

#include <algorithm>
#include <cstring>
#include <optional>
#include <span>
#include <vector>

#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/AssetTypes.h"
#include "Assets/ByteStream.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Hash/StableHash.h"
#include "Platform/FileSystem.h"


/**
 * The few encodings the registry snapshot (Snapshot.cpp) and journal (Journal.cpp) share, over
 * assets::binary (ByteStream.h): diagnostics, GUIDs, file identities, signed varints and range-checked
 * enums, and the lookup both use to map a stored type name back to this build's TypeId. Internal to Core/Source/Assets/Registry. Every Read checks what it reads - an enum past its last
 * value fails like a short read - so a damaged file makes a decode fail, never produce a value the store
 * would trip over. std::vector and FString only (both run on workers).
 */
namespace frt::assets
{
/**
 * A record's or sub-entry's flags as a snapshot or a journal stores them (§5.2, M5 decision 11): TagsPending is never
 * persisted, because the main-thread step it waits for lives in memory only, so a load or a replay gathers such a record
 * again: it is stored StaleTags. One rule for both, so a replayed journal and a loaded snapshot agree on what the next
 * start analyzes. The caller strips what else it does not store (a snapshot drops HasProblems).
 */
[[nodiscard]] constexpr ERecordFlags ToPersistedRecordFlags (ERecordFlags Flags) noexcept
{
	return HasAnyFlags(Flags, ERecordFlags::TagsPending)
		? ((Flags & ~ERecordFlags::TagsPending) | ERecordFlags::StaleTags)
		: Flags;
}
}


namespace frt::assets::registry_binary
{
using binary::CByteReader;

// Signed values as zigzag varints (mtimes are 100 ns ticks: small magnitudes stay short either side of 0).
inline void AppendSignedVarint (std::vector<uint8>& Out, int64 Value)
{
	binary::AppendVarint(Out, (static_cast<uint64>(Value) << 1u) ^ static_cast<uint64>(Value >> 63));
}

inline bool ReadSignedVarint (CByteReader& Reader, int64& Out) noexcept
{
	uint64 value = 0u;
	if (!Reader.ReadVarint(value))
	{
		return false;
	}
	Out = static_cast<int64>((value >> 1u) ^ (~(value & 1u) + 1u));
	return true;
}

inline bool ReadU32Varint (CByteReader& Reader, uint32& Out) noexcept
{
	uint64 value = 0u;
	if (!Reader.ReadVarint(value) || value > 0xFFFFFFFFull)
	{
		return false;
	}
	Out = static_cast<uint32>(value);
	return true;
}

inline bool ReadU16Varint (CByteReader& Reader, uint16& Out) noexcept
{
	uint64 value = 0u;
	if (!Reader.ReadVarint(value) || value > 0xFFFFull)
	{
		return false;
	}
	Out = static_cast<uint16>(value);
	return true;
}

inline bool ReadU64 (CByteReader& Reader, uint64& Out) noexcept
{
	return Reader.ReadLittleEndian(Out, 8u);
}

// An index stored as Index + 1, with 0 for ~0u ("none").
inline void AppendOptionalIndex (std::vector<uint8>& Out, uint32 Index)
{
	binary::AppendVarint(Out, Index == ~0u ? 0u : static_cast<uint64>(Index) + 1u);
}

inline bool ReadOptionalIndex (CByteReader& Reader, uint32& Out) noexcept
{
	uint64 value = 0u;
	if (!Reader.ReadVarint(value) || value > 0xFFFFFFFFull)
	{
		return false;
	}
	Out = value == 0u ? ~0u : static_cast<uint32>(value - 1u);
	return true;
}

// An enum stored as one byte, at most Last.
template <typename TEnum>
inline void AppendEnum (std::vector<uint8>& Out, TEnum Value)
{
	Out.push_back(static_cast<uint8>(Value));
}

template <typename TEnum>
inline bool ReadEnum (CByteReader& Reader, TEnum Last, TEnum& Out) noexcept
{
	uint8 value = 0u;
	if (!Reader.ReadU8(value) || value > static_cast<uint8>(Last))
	{
		return false;
	}
	Out = static_cast<TEnum>(value);
	return true;
}

// Flag enums as varints of their bits.
template <typename TEnum>
inline void AppendFlags (std::vector<uint8>& Out, TEnum Value)
{
	binary::AppendVarint(Out, static_cast<uint64>(Value));
}

template <typename TEnum>
inline bool ReadFlags (CByteReader& Reader, TEnum& Out) noexcept
{
	uint64 value = 0u;
	using TUnderlying = std::underlying_type_t<TEnum>;
	if (!Reader.ReadVarint(value) || value > static_cast<uint64>(static_cast<TUnderlying>(~TUnderlying(0))))
	{
		return false;
	}
	Out = static_cast<TEnum>(static_cast<TUnderlying>(value));
	return true;
}

inline void AppendGuid (std::vector<uint8>& Out, const SGuid& Guid)
{
	binary::AppendRaw(Out, std::span<const uint8>(Guid.Bytes, SGuid::Size));
}

inline bool ReadGuid (CByteReader& Reader, SGuid& Out) noexcept
{
	std::span<const uint8> bytes;
	if (!Reader.ReadSpan(SGuid::Size, bytes))
	{
		return false;
	}
	std::memcpy(Out.Bytes, bytes.data(), SGuid::Size);
	return true;
}

inline void AppendIdentity (std::vector<uint8>& Out, const platform::SFileIdentity& Identity)
{
	binary::AppendRaw(Out, std::span<const uint8>(Identity.Bytes, sizeof(Identity.Bytes)));
}

inline bool ReadIdentity (CByteReader& Reader, platform::SFileIdentity& Out) noexcept
{
	std::span<const uint8> bytes;
	if (!Reader.ReadSpan(sizeof(Out.Bytes), bytes))
	{
		return false;
	}
	std::memcpy(Out.Bytes, bytes.data(), sizeof(Out.Bytes));
	return true;
}

inline void AppendDiagnostic (std::vector<uint8>& Out, const SDiagnostic& Diagnostic)
{
	AppendEnum(Out, Diagnostic.Severity);
	binary::AppendVarint(Out, Diagnostic.Code);
	binary::AppendText(Out, Diagnostic.Subject);
	binary::AppendText(Out, Diagnostic.File);
	binary::AppendVarint(Out, Diagnostic.Line);
	binary::AppendVarint(Out, Diagnostic.Column);
	binary::AppendText(Out, Diagnostic.FieldPath);
	binary::AppendText(Out, Diagnostic.Message);
}

inline bool ReadDiagnostic (CByteReader& Reader, SDiagnostic& Out)
{
	return ReadEnum(Reader, ESeverity::Error, Out.Severity) && ReadU32Varint(Reader, Out.Code)
		&& Reader.ReadText(Out.Subject) && Reader.ReadText(Out.File) && ReadU32Varint(Reader, Out.Line)
		&& ReadU32Varint(Reader, Out.Column) && Reader.ReadText(Out.FieldPath) && Reader.ReadText(Out.Message);
}

// A diagnostic list: a count, then the diagnostics. Each takes at least 8 bytes, which bounds the count; they
// are added as they are read, so a forged count allocates nothing it does not also find in the bytes.
inline void AppendDiagnostics (std::vector<uint8>& Out, std::span<const SDiagnostic> Diagnostics)
{
	binary::AppendVarint(Out, Diagnostics.size());
	for (const SDiagnostic& diagnostic : Diagnostics)
	{
		AppendDiagnostic(Out, diagnostic);
	}
}

inline bool ReadDiagnostics (CByteReader& Reader, std::vector<SDiagnostic>& Out)
{
	uint64 count = 0u;
	if (!Reader.ReadVarint(count) || count > Reader.GetRemaining() / 8u)
	{
		return false;
	}
	Out.clear();
	Out.reserve(static_cast<size_t>((std::min)(count, uint64(16u))));
	for (uint64 i = 0u; i < count; ++i)
	{
		if (!ReadDiagnostic(Reader, Out.emplace_back()))
		{
			return false;
		}
	}
	return true;
}

// A count of items of at least MinItemBytes each: false when the bytes left cannot hold that many.
inline bool ReadCount (CByteReader& Reader, uint64 MinItemBytes, uint32& Out) noexcept
{
	uint64 count = 0u;
	if (!Reader.ReadVarint(count) || count > 0xFFFFFFFFull
		|| count > Reader.GetRemaining() / (MinItemBytes == 0u ? 1u : MinItemBytes))
	{
		return false;
	}
	Out = static_cast<uint32>(count);
	return true;
}


/**
 * A list few records have, each with its record's index (Snapshot.cpp AppendSparse): how many records do, then each of
 * them, by increasing index below Records, with its count (not 0) and its entries of at least MinEntryBytes, which
 * ReadEntries(record, count) reads. False: cut short, out of order or out of range, or ReadEntries said so.
 */
template <typename TReadEntries>
bool ReadSparse (CByteReader& Reader, uint32 Records, uint64 MinEntryBytes, TReadEntries&& ReadEntries)
{
	uint32 listed = 0u;
	if (!ReadCount(Reader, 2u + MinEntryBytes, listed))
	{
		return false;
	}
	uint32 next = 0u;   // the lowest index the following record may have
	for (uint32 i = 0u; i < listed; ++i)
	{
		uint32 record = 0u;
		uint32 count = 0u;
		if (!ReadU32Varint(Reader, record) || record < next || record >= Records
			|| !ReadCount(Reader, MinEntryBytes, count) || count == 0u || !ReadEntries(record, count))
		{
			return false;
		}
		next = record + 1u;
	}
	return true;
}


/**
 * The encodings above written through a pointer into a vector grown ahead (snapshot sections run to tens of
 * megabytes: a push_back and a capacity check per byte were most of the encode). Each write makes room for its
 * largest size once; Finish trims the vector to what was written. Byte for byte what the vector helpers write.
 */
class CFastByteWriter
{
public:
	explicit CFastByteWriter (std::vector<uint8>& InOut) noexcept
		: Out(InOut)
		, Used(InOut.size())
	{}

	~CFastByteWriter () { Finish(); }
	CFastByteWriter (const CFastByteWriter&) = delete;
	CFastByteWriter& operator= (const CFastByteWriter&) = delete;

	// Grows the vector for about Bytes more, at once (an estimate; writes grow it further when needed).
	void Reserve (size_t Bytes) { Room(Bytes); }
	[[nodiscard]] size_t GetSize () const noexcept { return Used; }

	void Varint (uint64 Value)
	{
		uint8* at = Room(10u);
		while (Value >= 0x80u)
		{
			*at++ = static_cast<uint8>(Value | 0x80u);
			Value >>= 7u;
		}
		*at++ = static_cast<uint8>(Value);
		Used = static_cast<size_t>(at - Out.data());
	}

	void SignedVarint (int64 Value) { Varint((static_cast<uint64>(Value) << 1u) ^ static_cast<uint64>(Value >> 63)); }
	void OptionalIndex (uint32 Index) { Varint(Index == ~0u ? 0u : static_cast<uint64>(Index) + 1u); }

	void U8 (uint8 Value)
	{
		*Room(1u) = Value;
		++Used;
	}

	template <typename TEnum>
	void Enum (TEnum Value) { U8(static_cast<uint8>(Value)); }

	template <typename TEnum>
	void Flags (TEnum Value) { Varint(static_cast<uint64>(Value)); }

	void LittleEndian (uint64 Value, uint32 ByteCount)
	{
		uint8* at = Room(ByteCount);
		for (uint32 i = 0u; i < ByteCount; ++i)
		{
			at[i] = static_cast<uint8>(Value >> (8u * i));
		}
		Used += ByteCount;
	}

	void Raw (const void* Bytes, size_t Count)
	{
		if (Count > 0u)
		{
			std::memcpy(Room(Count), Bytes, Count);
			Used += Count;
		}
	}

	void Raw (std::span<const uint8> Bytes) { Raw(Bytes.data(), Bytes.size()); }

	void Text (FStringView Text)
	{
		Varint(Text.Len());
		Raw(Text.GetData(), Text.Len());
	}

	void Guid (const SGuid& Guid) { Raw(Guid.Bytes, SGuid::Size); }
	void Identity (const platform::SFileIdentity& Identity) { Raw(Identity.Bytes, sizeof(Identity.Bytes)); }
	void Hash (const hash::SContentHash& Hash) { Raw(Hash.AsBytes()); }

	// The vector, trimmed to what was written, for a helper that appends to it; the writer goes on after it.
	template <typename TAppend>
	void Append (TAppend&& AppendTo)
	{
		Finish();
		AppendTo(Out);
		Used = Out.size();
	}

	void Finish () { Out.resize(Used); }

private:
	uint8* Room (size_t Bytes)
	{
		if (Out.size() - Used < Bytes)
		{
			// Grows the size by what is asked or 64 KiB (resize zero-fills what it adds); the capacity grows
			// geometrically as std::vector's does.
			Out.resize(Used + (std::max)(Bytes, size_t(64u * 1024u)));
		}
		return Out.data() + Used;
	}

	std::vector<uint8>& Out;
	size_t Used = 0u;
};
}
