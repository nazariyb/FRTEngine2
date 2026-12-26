#include "DccFixtures.h"

#include <cstring>


// The DCC writers of DccFixtures.h (M9c piece X, decision 54; the brief's "Fixtures" section).
namespace frt::test
{
namespace
{
using dcc_detail::AppendBe32;
using dcc_detail::AppendLe;

void AppendBe16 (std::vector<uint8>& Out, uint32 Value)
{
	Out.insert(Out.end(), { uint8(Value >> 8u), uint8(Value) });
}

// A PackBits row (Photoshop's RLE): runs of three or more equal bytes as repeats, the rest as literals, at most 128 a run.
void PackBits (std::span<const uint8> Row, std::vector<uint8>& Out)
{
	const auto runAt = [&] (size_t At)
	{
		size_t end = At + 1u;
		while (end < Row.size() && Row[end] == Row[At] && end - At < 128u)
		{
			++end;
		}
		return end - At;
	};
	size_t at = 0u;
	while (at < Row.size())
	{
		const size_t run = runAt(at);
		if (run >= 3u)
		{
			Out.push_back(static_cast<uint8>(257u - run));
			Out.push_back(Row[at]);
			at += run;
			continue;
		}
		size_t end = at;
		while (end < Row.size() && end - at < 128u && (end == at || runAt(end) < 3u))
		{
			++end;
		}
		Out.push_back(static_cast<uint8>(end - at - 1u));
		Out.insert(Out.end(), Row.begin() + static_cast<ptrdiff_t>(at), Row.begin() + static_cast<ptrdiff_t>(end));
		at = end;
	}
}

// A Photoshop Unicode string: its length in code units, then UTF-16BE (ASCII here).
void AppendPsdUnicode (std::vector<uint8>& Out, const char* Text)
{
	const size_t length = std::strlen(Text);
	AppendBe32(Out, static_cast<uint32>(length));
	for (size_t i = 0u; i < length; ++i)
	{
		AppendBe16(Out, static_cast<uint8>(Text[i]));
	}
}

// One image resource block: "8BIM", the id, a Pascal name padded to an even length (empty: two bytes), the size, the data
// padded to even.
void AppendResource (std::vector<uint8>& Out, uint16 Id, std::span<const uint8> Data, const char* Name = "")
{
	Out.insert(Out.end(), { '8', 'B', 'I', 'M' });
	AppendBe16(Out, Id);
	const size_t nameLength = std::strlen(Name);
	Out.push_back(static_cast<uint8>(nameLength));
	Out.insert(Out.end(), Name, Name + nameLength);
	if ((nameLength & 1u) == 0u)
	{
		Out.push_back(0u);   // 1 + length is odd: padded to even
	}
	AppendBe32(Out, static_cast<uint32>(Data.size()));
	Out.insert(Out.end(), Data.begin(), Data.end());
	if ((Data.size() & 1u) != 0u)
	{
		Out.push_back(0u);
	}
}


// Raw deflate's bits, least significant first; Huffman codes go in most significant bit first.
class CBitWriter
{
public:
	void Put (uint32 Value, uint32 Count)
	{
		for (uint32 bit = 0u; bit < Count; ++bit)
		{
			Acc |= ((Value >> bit) & 1u) << Bits;
			if (++Bits == 8u)
			{
				Out.push_back(static_cast<uint8>(Acc));
				Acc = 0u;
				Bits = 0u;
			}
		}
	}

	void PutCode (uint32 Code, uint32 Length)
	{
		for (uint32 bit = Length; bit-- > 0u;)
		{
			Put((Code >> bit) & 1u, 1u);
		}
	}

	std::vector<uint8> Finish ()
	{
		if (Bits > 0u)
		{
			Out.push_back(static_cast<uint8>(Acc));
		}
		return std::move(Out);
	}

private:
	std::vector<uint8> Out;
	uint32 Acc = 0u;
	uint32 Bits = 0u;
};


// The fixed literal/length code of Symbol (RFC 1951 3.2.6).
void PutFixedSymbol (CBitWriter& Writer, uint32 Symbol)
{
	if (Symbol < 144u)
	{
		Writer.PutCode(0x30u + Symbol, 8u);
	}
	else if (Symbol < 256u)
	{
		Writer.PutCode(0x190u + (Symbol - 144u), 9u);
	}
	else if (Symbol < 280u)
	{
		Writer.PutCode(Symbol - 256u, 7u);
	}
	else
	{
		Writer.PutCode(0xC0u + (Symbol - 280u), 8u);
	}
}

constexpr uint32 LengthBase[29] = {
	3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};
constexpr uint32 LengthExtra[29] = {
	0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};

// A copy's length (3 to 258) as its fixed code (symbols 257 to 285) and extra bits.
void PutFixedLength (CBitWriter& Writer, uint32 Length)
{
	uint32 code = 28u;
	while (LengthBase[code] > Length)
	{
		--code;
	}
	PutFixedSymbol(Writer, 257u + code);
	Writer.Put(Length - LengthBase[code], LengthExtra[code]);
}

constexpr uint32 DistanceBase[30] = {
	1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
	8193, 12289, 16385, 24577
};
constexpr uint32 DistanceExtra[30] = {
	0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};

void PutFixedDistance (CBitWriter& Writer, uint32 Distance)
{
	uint32 code = 29u;
	while (DistanceBase[code] > Distance)
	{
		--code;
	}
	Writer.PutCode(code, 5u);
	Writer.Put(Distance - DistanceBase[code], DistanceExtra[code]);
}

std::vector<uint8> EncodeFixedHuffman (std::span<const uint8> Bytes)
{
	// The one pair: the first three bytes that repeat three bytes at most 64 back (length 3: symbol 257, no extra bits).
	size_t pairAt = Bytes.size();
	uint32 pairDistance = 0u;
	for (size_t at = 1u; at + 3u <= Bytes.size() && pairAt == Bytes.size(); ++at)
	{
		for (uint32 distance = 1u; distance <= 64u && distance <= at; ++distance)
		{
			if (std::memcmp(Bytes.data() + at, Bytes.data() + at - distance, 3u) == 0)
			{
				pairAt = at;
				pairDistance = distance;
				break;
			}
		}
	}
	CBitWriter writer;
	writer.Put(1u, 1u);   // BFINAL
	writer.Put(1u, 2u);   // BTYPE 01: fixed Huffman
	for (size_t at = 0u; at < Bytes.size();)
	{
		if (at == pairAt)
		{
			PutFixedSymbol(writer, 257u);
			PutFixedDistance(writer, pairDistance);
			at += 3u;
			continue;
		}
		PutFixedSymbol(writer, Bytes[at]);
		++at;
	}
	PutFixedSymbol(writer, 256u);
	return writer.Finish();
}

std::vector<uint8> EncodeStoredBlocks (std::span<const uint8> Bytes)
{
	std::vector<uint8> out;
	size_t at = 0u;
	do
	{
		const size_t length = (std::min)(Bytes.size() - at, size_t { 65535u });
		out.push_back(at + length == Bytes.size() ? 1u : 0u);
		AppendLe(out, static_cast<uint32>(length), 2u);
		AppendLe(out, static_cast<uint32>(~length & 0xFFFFu), 2u);
		out.insert(
			out.end(), Bytes.begin() + static_cast<ptrdiff_t>(at), Bytes.begin() + static_cast<ptrdiff_t>(at + length));
		at += length;
	}
	while (at < Bytes.size());
	return out;
}

// zlib's and 7-Zip's shape for data that stops compressing: a fixed-Huffman block (not final) of the first
// HuffmanThenStoredSplit bytes, every byte its literal, then stored blocks of up to 65535 bytes - the first one's header bits
// right after the end-of-block code, its LEN at the next byte.
constexpr size_t HuffmanThenStoredSplit = 40000u;

std::vector<uint8> EncodeHuffmanThenStored (std::span<const uint8> Bytes)
{
	const size_t split = (std::min)(Bytes.size(), HuffmanThenStoredSplit);
	CBitWriter writer;
	writer.Put(0u, 1u);   // not final
	writer.Put(1u, 2u);   // BTYPE 01: fixed Huffman
	for (size_t at = 0u; at < split; ++at)
	{
		PutFixedSymbol(writer, Bytes[at]);
	}
	PutFixedSymbol(writer, 256u);
	const std::span<const uint8> rest = Bytes.subspan(split);
	std::vector<uint8> out;
	size_t at = 0u;
	bool bFirst = true;
	do
	{
		const size_t length = (std::min)(rest.size() - at, size_t { 65535u });
		const uint32 final = at + length == rest.size() ? 1u : 0u;
		if (bFirst)
		{
			writer.Put(final, 1u);
			writer.Put(0u, 2u);   // BTYPE 00: stored; the rest of the byte is padding
			out = writer.Finish();
			bFirst = false;
		}
		else
		{
			out.push_back(static_cast<uint8>(final));
		}
		AppendLe(out, static_cast<uint32>(length), 2u);
		AppendLe(out, static_cast<uint32>(~length & 0xFFFFu), 2u);
		out.insert(
			out.end(), rest.begin() + static_cast<ptrdiff_t>(at), rest.begin() + static_cast<ptrdiff_t>(at + length));
		at += length;
	}
	while (at < rest.size());
	return out;
}

std::vector<uint8> TextBytes (const char* Text)
{
	return std::vector<uint8>(
		reinterpret_cast<const uint8*>(Text), reinterpret_cast<const uint8*>(Text) + std::strlen(Text));
}

SZipEntrySpec MakeEntry (const char* Name, std::vector<uint8> Bytes, EZipEncoding Encoding)
{
	SZipEntrySpec entry;
	entry.Name = Name;
	entry.Bytes = std::move(Bytes);
	entry.Encoding = Encoding;
	return entry;
}
}


uint32 PsdSample (const SPsdSpec& Spec, uint32 Channel, uint32 X, uint32 Y) noexcept
{
	const uint32 value = Y < Spec.Height / 4u
		? (Channel * 60u + 40u) & 0xFFu
		: (X * 7u + Y * 13u + Channel * 50u + (X * Y) % 17u) & 0xFFu;
	if (Spec.Depth == 16u)
	{
		return (value << 8u) | ((X + 3u * Y + Channel) & 0xFFu);   // the low byte varies, and `>> 8` drops it
	}
	return value;
}

std::vector<uint8> MakePsd (const SPsdSpec& Spec)
{
	std::vector<uint8> psd = { '8', 'B', 'P', 'S' };
	AppendBe16(psd, Spec.Version);
	psd.insert(psd.end(), 6u, 0u);
	AppendBe16(psd, Spec.Channels);
	AppendBe32(psd, Spec.Height);
	AppendBe32(psd, Spec.Width);
	AppendBe16(psd, Spec.Depth);
	AppendBe16(psd, Spec.ColorMode);

	AppendBe32(psd, Spec.ColorModeDataBytes);
	psd.insert(psd.end(), Spec.ColorModeDataBytes, uint8(0x11));

	std::vector<uint8> resources;
	const uint8 resolution[16] = { 0, 72, 0, 0, 0, 1, 0, 1, 0, 72, 0, 0, 0, 1, 0, 1 };
	AppendResource(resources, 0x03EDu, resolution, Spec.ResolutionName);
	if (Spec.IccBytes > 0u)
	{
		std::vector<uint8> icc(Spec.IccBytes);
		for (size_t i = 0u; i < icc.size(); ++i)
		{
			icc[i] = static_cast<uint8>(i * 31u);
		}
		AppendResource(resources, 0x040Fu, icc);
	}
	if (Spec.RealMergedData.has_value())
	{
		std::vector<uint8> info;
		AppendBe32(info, 1u);
		info.push_back(*Spec.RealMergedData);
		AppendPsdUnicode(info, "Adobe Photoshop");
		AppendPsdUnicode(info, "Adobe Photoshop 2027");
		AppendBe32(info, 1u);
		AppendResource(resources, 0x0421u, info);
	}
	AppendBe32(psd, static_cast<uint32>(resources.size()));
	psd.insert(psd.end(), resources.begin(), resources.end());

	std::vector<uint8> layers;
	if (Spec.LayerCount != 0 || Spec.GlobalMaskBytes > 0u)
	{
		if (Spec.LayerCount != 0 && !Spec.bCountInLr16)
		{
			AppendBe32(layers, 4u);   // the layer info: the count, padded (no layer records: the readers read the count only)
			AppendBe16(layers, static_cast<uint16>(static_cast<int16>(Spec.LayerCount)));
			AppendBe16(layers, 0u);
		}
		else
		{
			AppendBe32(layers, 0u);   // an empty layer info
		}
		AppendBe32(layers, Spec.GlobalMaskBytes);   // the global layer mask info
		layers.insert(layers.end(), Spec.GlobalMaskBytes, uint8(0x44));
		if (Spec.LayerCount != 0 && Spec.bCountInLr16)
		{
			layers.insert(layers.end(), { '8', 'B', 'I', 'M', 'F', 'M', 's', 'k' });   // a block before it, walked past
			AppendBe32(layers, 10u);
			layers.insert(layers.end(), 10u, uint8(0x22));
			layers.insert(layers.end(), { '8', 'B', 'I', 'M', 'L', 'r', '1', '6' });
			AppendBe32(layers, 4u);
			AppendBe16(layers, static_cast<uint16>(static_cast<int16>(Spec.LayerCount)));
			AppendBe16(layers, 0u);
		}
	}
	AppendBe32(psd, static_cast<uint32>(layers.size()));
	psd.insert(psd.end(), layers.begin(), layers.end());

	AppendBe16(psd, Spec.Compression);
	const uint32 sampleBytes = Spec.Depth >= 8u ? Spec.Depth / 8u : 1u;
	const auto row = [&] (uint32 Channel, uint32 Y)
	{
		std::vector<uint8> bytes;
		bytes.reserve(static_cast<size_t>(Spec.Width) * sampleBytes);
		for (uint32 x = 0u; x < Spec.Width; ++x)
		{
			const uint32 sample = PsdSample(Spec, Channel, x, Y);
			for (uint32 b = sampleBytes; b-- > 0u;)
			{
				bytes.push_back(static_cast<uint8>(sample >> (8u * b)));
			}
		}
		return bytes;
	};
	if (Spec.Compression != 1u)
	{
		for (uint32 channel = 0u; channel < Spec.Channels; ++channel)
		{
			for (uint32 y = 0u; y < Spec.Height; ++y)
			{
				const std::vector<uint8> bytes = row(channel, y);
				psd.insert(psd.end(), bytes.begin(), bytes.end());
			}
		}
	}
	else
	{
		std::vector<uint8> counts;
		std::vector<uint8> rows;
		for (uint32 channel = 0u; channel < Spec.Channels; ++channel)
		{
			for (uint32 y = 0u; y < Spec.Height; ++y)
			{
				const size_t before = rows.size();
				PackBits(row(channel, y), rows);
				AppendBe16(counts, static_cast<uint32>(rows.size() - before));
			}
		}
		psd.insert(psd.end(), counts.begin(), counts.end());
		psd.insert(psd.end(), rows.begin(), rows.end());
	}
	return psd;
}

std::vector<uint8> Deflate (std::span<const uint8> Bytes, EZipEncoding Encoding, uint32 LeadingEmptyBlocks)
{
	// Empty stored blocks, not final (`00 0000 FFFF`, a sync flush's), each a whole byte-aligned block before the stream.
	std::vector<uint8> out;
	out.reserve(static_cast<size_t>(LeadingEmptyBlocks) * 5u);
	for (uint32 i = 0u; i < LeadingEmptyBlocks; ++i)
	{
		out.insert(out.end(), { 0x00u, 0x00u, 0x00u, 0xFFu, 0xFFu });
	}
	const std::vector<uint8> stream = Encoding == EZipEncoding::FixedHuffman ? EncodeFixedHuffman(Bytes)
		: Encoding == EZipEncoding::HuffmanThenStored ? EncodeHuffmanThenStored(Bytes)
		: EncodeStoredBlocks(Bytes);
	out.insert(out.end(), stream.begin(), stream.end());
	return out;
}

std::vector<uint8> DeflateFixedBlock (std::span<const SDeflateToken> Tokens, bool bFinal)
{
	CBitWriter writer;
	writer.Put(bFinal ? 1u : 0u, 1u);
	writer.Put(1u, 2u);   // BTYPE 01: fixed Huffman
	for (const SDeflateToken& token : Tokens)
	{
		if (token.Length == 0u)
		{
			PutFixedSymbol(writer, token.Literal);
			continue;
		}
		PutFixedLength(writer, token.Length);
		PutFixedDistance(writer, token.Distance);
	}
	PutFixedSymbol(writer, 256u);
	return writer.Finish();
}

std::vector<uint8> MakeZip (const SZipSpec& Spec)
{
	std::vector<uint8> zip;
	std::vector<uint8> directory;
	for (const SZipEntrySpec& entry : Spec.Entries)
	{
		const std::vector<uint8> data = entry.RawData.has_value() ? *entry.RawData
			: entry.Encoding == EZipEncoding::Stored ? entry.Bytes
			: Deflate(entry.Bytes, entry.Encoding, entry.LeadingEmptyBlocks);
		const uint32 crc = hash::Crc32(entry.Bytes);
		const uint16 method = entry.Method.value_or(entry.Encoding == EZipEncoding::Stored ? 0u : 8u);
		const uint16 flags = static_cast<uint16>(entry.ExtraFlags | (entry.bDataDescriptor ? 0x0008u : 0u));
		const uint64 offset = zip.size();

		// The local header (its sizes and CRC are never read: zero with a descriptor, all ones with the local ZIP64 extra).
		const FString localName = entry.LocalName.value_or(entry.Name);
		AppendLe(zip, 0x04034B50u, 4u);
		AppendLe(zip, entry.bLocalZip64Extra ? 45u : 20u, 2u);
		AppendLe(zip, flags, 2u);
		AppendLe(zip, entry.LocalMethod.value_or(method), 2u);
		AppendLe(zip, 0u, 2u);
		AppendLe(zip, 0x0021u, 2u);
		AppendLe(zip, entry.bDataDescriptor ? 0u : crc, 4u);
		const uint32 localSize = entry.bLocalZip64Extra ? 0xFFFFFFFFu : 0u;
		AppendLe(
			zip, entry.bDataDescriptor ? 0u : (entry.bLocalZip64Extra ? localSize : static_cast<uint32>(data.size())),
			4u);
		AppendLe(
			zip,
			entry.bDataDescriptor ? 0u : (entry.bLocalZip64Extra ? localSize : static_cast<uint32>(entry.Bytes.size())),
			4u);
		AppendLe(zip, localName.Len(), 2u);
		AppendLe(zip, entry.bLocalZip64Extra ? 20u : 0u, 2u);
		zip.insert(zip.end(), localName.begin(), localName.end());
		if (entry.bLocalZip64Extra)
		{
			AppendLe(zip, 0x0001u, 2u);
			AppendLe(zip, 16u, 2u);
			AppendLe(zip, static_cast<uint32>(entry.Bytes.size()), 4u);
			AppendLe(zip, 0u, 4u);
			AppendLe(zip, static_cast<uint32>(data.size()), 4u);
			AppendLe(zip, 0u, 4u);
		}
		zip.insert(zip.end(), data.begin(), data.end());
		if (entry.bDataDescriptor)
		{
			if (entry.bDescriptorSignature)
			{
				AppendLe(zip, 0x08074B50u, 4u);
			}
			AppendLe(zip, crc, 4u);
			const uint32 width = entry.bZip64Descriptor ? 8u : 4u;
			AppendLe(zip, static_cast<uint32>(data.size()), 4u);
			if (width == 8u)
			{
				AppendLe(zip, 0u, 4u);
			}
			AppendLe(zip, static_cast<uint32>(entry.Bytes.size()), 4u);
			if (width == 8u)
			{
				AppendLe(zip, 0u, 4u);
			}
		}

		// The central record: the sizes and CRC every reader trusts.
		const uint64 usize = entry.CentralUncompressedSize.value_or(entry.Bytes.size());
		std::vector<uint8> extra;
		if (entry.bCentralZip64)
		{
			AppendLe(extra, 0x0001u, 2u);
			AppendLe(extra, 24u, 2u);
			const uint64 values[3] = {
				usize, entry.Zip64CompressedSize.value_or(data.size()), entry.Zip64Offset.value_or(offset)
			};
			for (const uint64 value : values)
			{
				AppendLe(extra, static_cast<uint32>(value), 4u);
				AppendLe(extra, static_cast<uint32>(value >> 32u), 4u);
			}
		}
		AppendLe(directory, 0x02014B50u, 4u);
		AppendLe(directory, 0x031Eu, 2u);
		AppendLe(directory, entry.bCentralZip64 ? 45u : 20u, 2u);
		AppendLe(directory, flags, 2u);
		AppendLe(directory, method, 2u);
		AppendLe(directory, 0u, 2u);
		AppendLe(directory, 0x0021u, 2u);
		AppendLe(directory, entry.CentralCrc.value_or(crc), 4u);
		AppendLe(directory, entry.bCentralZip64 ? 0xFFFFFFFFu : static_cast<uint32>(data.size()), 4u);
		AppendLe(directory, entry.bCentralZip64 ? 0xFFFFFFFFu : static_cast<uint32>(usize), 4u);
		AppendLe(directory, entry.Name.Len(), 2u);
		AppendLe(directory, static_cast<uint32>(extra.size()), 2u);
		AppendLe(directory, 0u, 2u);
		AppendLe(directory, 0u, 2u);
		AppendLe(directory, 0u, 2u);
		AppendLe(directory, 0u, 4u);
		AppendLe(directory, entry.bCentralZip64 ? 0xFFFFFFFFu : static_cast<uint32>(offset), 4u);
		directory.insert(directory.end(), entry.Name.begin(), entry.Name.end());
		directory.insert(directory.end(), extra.begin(), extra.end());
	}

	const uint64 directoryOffset = zip.size();
	zip.insert(zip.end(), directory.begin(), directory.end());
	const uint64 count = Spec.Entries.size();
	if (Spec.bZip64End)
	{
		const uint64 zip64End = zip.size();
		AppendLe(zip, 0x06064B50u, 4u);
		AppendLe(zip, 44u + Spec.Zip64ExtensibleBytes, 4u);
		AppendLe(zip, 0u, 4u);
		AppendLe(zip, 45u, 2u);
		AppendLe(zip, 45u, 2u);
		AppendLe(zip, 0u, 4u);
		AppendLe(zip, 0u, 4u);
		for (const uint64 value : { count, count, uint64 { directory.size() }, directoryOffset })
		{
			AppendLe(zip, static_cast<uint32>(value), 4u);
			AppendLe(zip, static_cast<uint32>(value >> 32u), 4u);
		}
		zip.insert(zip.end(), Spec.Zip64ExtensibleBytes, uint8(0xE5));
		AppendLe(zip, 0x07064B50u, 4u);
		AppendLe(zip, 0u, 4u);
		AppendLe(zip, static_cast<uint32>(zip64End), 4u);
		AppendLe(zip, static_cast<uint32>(zip64End >> 32u), 4u);
		AppendLe(zip, 1u, 4u);
	}
	AppendLe(zip, 0x06054B50u, 4u);
	AppendLe(zip, 0u, 2u);
	AppendLe(zip, 0u, 2u);
	AppendLe(zip, Spec.bZip64End ? 0xFFFFu : static_cast<uint32>(count), 2u);
	AppendLe(zip, Spec.bZip64End ? 0xFFFFu : static_cast<uint32>(count), 2u);
	AppendLe(zip, Spec.bZip64End ? 0xFFFFFFFFu : static_cast<uint32>(directory.size()), 4u);
	AppendLe(zip, Spec.bZip64End ? 0xFFFFFFFFu : static_cast<uint32>(directoryOffset), 4u);
	AppendLe(zip, static_cast<uint32>(Spec.Comment.size()), 2u);
	zip.insert(zip.end(), Spec.Comment.begin(), Spec.Comment.end());
	return zip;
}

std::vector<SZipEntrySpec> MakeKraEntries (
	std::optional<std::span<const uint8>> MergedPng,
	EZipEncoding Encoding,
	FStringView Mimetype)
{
	std::vector<SZipEntrySpec> entries;
	if (!Mimetype.IsEmpty())
	{
		const std::span<const uint8> text = Mimetype.AsBytes();
		entries.push_back(MakeEntry("mimetype", std::vector<uint8>(text.begin(), text.end()), EZipEncoding::Stored));
	}
	entries.push_back(MakeEntry(
		"maindoc.xml",
		TextBytes(
			"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<DOC xmlns=\"http://www.calligra.org/DTD/krita\" "
			"syntaxVersion=\"2.0\" kritaVersion=\"5.3.5\"><IMAGE width=\"64\" height=\"64\" mime=\"application/x-kra\" name=\"Unnamed\"/></DOC>\n"),
		EZipEncoding::StoredBlocks));
	entries.push_back(MakeEntry("documentinfo.xml", TextBytes("<document-info/>\n"), EZipEncoding::FixedHuffman));
	entries.push_back(
		MakeEntry("Unnamed/layers/layer1", std::vector<uint8>(300u, uint8(0x5A)), EZipEncoding::StoredBlocks));
	if (MergedPng.has_value())
	{
		entries.push_back(
			MakeEntry("mergedimage.png", std::vector<uint8>(MergedPng->begin(), MergedPng->end()), Encoding));
	}
	const std::vector<uint8> preview = MakeNoiseRgba(4u, 4u, 99u);
	entries.push_back(MakeEntry("preview.png", MakePng(4u, 4u, preview), EZipEncoding::Stored));
	return entries;
}

std::vector<uint8> MakeKra (std::span<const uint8> MergedPng, EZipEncoding Encoding)
{
	SZipSpec spec;
	spec.Entries = MakeKraEntries(MergedPng, Encoding);
	return MakeZip(spec);
}

std::vector<uint8> MakeOra (std::span<const uint8> MergedPng, EZipEncoding Encoding)
{
	SZipSpec spec;
	spec.Entries.push_back(MakeEntry("mimetype", TextBytes("image/openraster"), EZipEncoding::Stored));
	spec.Entries.push_back(MakeEntry(
		"stack.xml",
		TextBytes("<?xml version='1.0' encoding='UTF-8'?>\n<image version=\"0.0.5\" w=\"64\" h=\"64\">"
			"<stack><layer name=\"Layer 1\" src=\"data/layer0.png\"/></stack></image>\n"),
		EZipEncoding::FixedHuffman));
	spec.Entries.push_back(MakeEntry(
		"data/layer0.png", std::vector<uint8>(MergedPng.begin(), MergedPng.end()), EZipEncoding::StoredBlocks));
	spec.Entries.push_back(
		MakeEntry("mergedimage.png", std::vector<uint8>(MergedPng.begin(), MergedPng.end()), Encoding));
	const std::vector<uint8> thumbnail = MakeNoiseRgba(4u, 4u, 98u);
	spec.Entries.push_back(MakeEntry("Thumbnails/thumbnail.png", MakePng(4u, 4u, thumbnail), EZipEncoding::Stored));
	return MakeZip(spec);
}

std::vector<uint8> MakeNoiseRgba (uint32 Width, uint32 Height, uint32 Seed)
{
	std::vector<uint8> texels(static_cast<size_t>(Width) * Height * 4u);
	uint32 state = Seed * 2654435761u + 1u;
	for (uint8& byte : texels)
	{
		state = state * 1664525u + 1013904223u;
		byte = static_cast<uint8>(state >> 24u);
	}
	return texels;
}
}
