#include "Assets/Tools/ToolLabelIndex.h"

#include <cstring>

#include "Asserts.h"
#include "Assets/BuilderGuard.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/KeyWriter.h"
#include "Assets/Pipeline/TreeCache.h"


namespace frt::assets
{
namespace
{
// The record's Version: the index has no builder code to version (its versions are in the key), so it is fixed.
constexpr SGuid ToolLabelsRecordVersion =
	SGuid { { 0x3d, 0x8a, 0x51, 0xc6, 0x0e, 0x72, 0x4b, 0x9f, 0xa2, 0x14, 0x6c, 0xe0, 0x95, 0x37, 0xbb, 0x48 } };
// The value layout's own version, in every key: a new layout misses every old record.
constexpr uint64 ToolLabelsFormat = 1u;
constexpr uint8 TrailerMagic[4] = { 'F', 'R', 'T', 'L' };
constexpr size_t IdentityBytes = sizeof(platform::SFileIdentity::Bytes);

void AppendLe (std::vector<uint8>& Out, uint64 Value, uint32 Bytes)
{
	for (uint32 i = 0u; i < Bytes; ++i)
	{
		Out.push_back(static_cast<uint8>(Value >> (8u * i)));
	}
}

[[nodiscard]] uint64 ReadLe (std::span<const uint8> Bytes, size_t At, uint32 Count) noexcept
{
	uint64 value = 0u;
	for (uint32 i = 0u; i < Count; ++i)
	{
		value |= static_cast<uint64>(Bytes[At + i]) << (8u * i);
	}
	return value;
}
}


hash::SContentHash MakeToolLabelKey (
	const SGuid& AnalyzeVersion,
	const SBuilderKeyVersion& TranslateVersion,
	const hash::SContentHash& ScriptHash,
	uint64 AnalyzeHash,
	FStringView FileMountPath,
	const platform::SFileIdentity& Identity,
	uint64 Size,
	int64 LastWriteTime)
{
	CKeyWriter key;
	key.WriteStr("Builder", ToolLabelsBuilderName);
	key.WriteU64("Format", ToolLabelsFormat);
	key.WriteGuid("AnalyzeVersion", AnalyzeVersion);
	key.WriteGuid("TranslateVersion", TranslateVersion.Version);
	if (TranslateVersion.bLocalOnly)
	{
		key.WriteStr("TranslateDiscriminator", TranslateVersion.LocalDiscriminator);
	}
	key.WriteHash160("ScriptHash", ScriptHash);
	key.WriteU64("AnalyzeHash", AnalyzeHash);
	// Where the source's relative references resolve, and so what its inputs are (labels-1): case-folded, so the two spellings
	// of one path on a case-insensitive volume - the writer's plan and the reader's scan - are one key.
	key.WriteStr("Path", FString(FileMountPath).FoldCase());
	key.WriteBytes("Identity", std::span<const uint8>(Identity.Bytes, IdentityBytes));
	key.WriteU64("Size", Size);
	key.WriteI64("LastWriteTime", LastWriteTime);
	const std::optional<std::vector<uint8>> blob = key.Finish();
	frt_assert(blob.has_value());
	return CDerivedDataCache::ComputeKey(MakeStaticKey(*blob), {});
}

std::vector<uint8> EncodeToolLabelRecord (const SToolLabelRecord& Record)
{
	std::vector<uint8> out(Record.Labels.begin(), Record.Labels.end());
	const size_t stampsAt = out.size();
	for (const SBuildFileStamp& stamp : Record.Inputs)
	{
		const std::span<const uint8> name = stamp.Name.View().AsBytes();
		AppendLe(out, name.size(), 4u);
		out.insert(out.end(), name.begin(), name.end());
		AppendLe(out, stamp.Size, 8u);
		AppendLe(out, static_cast<uint64>(stamp.LastWriteTime), 8u);
		out.insert(out.end(), stamp.Identity.Bytes, stamp.Identity.Bytes + IdentityBytes);
	}
	AppendLe(out, out.size() - stampsAt, 4u);
	AppendLe(out, Record.Inputs.size(), 4u);
	out.insert(out.end(), std::begin(TrailerMagic), std::end(TrailerMagic));
	return out;
}

bool DecodeToolLabelRecord (std::span<const uint8> Bytes, SToolLabelRecord& Out)
{
	Out = SToolLabelRecord {};
	constexpr size_t trailer = 4u + 4u + sizeof(TrailerMagic);
	if (Bytes.size() < trailer
		|| std::memcmp(Bytes.data() + Bytes.size() - sizeof(TrailerMagic), TrailerMagic, sizeof(TrailerMagic)) != 0)
	{
		return false;
	}
	const size_t stampBytes = static_cast<size_t>(ReadLe(Bytes, Bytes.size() - trailer, 4u));
	const size_t stampCount = static_cast<size_t>(ReadLe(Bytes, Bytes.size() - trailer + 4u, 4u));
	if (stampBytes > Bytes.size() - trailer)
	{
		return false;
	}
	const size_t stampsAt = Bytes.size() - trailer - stampBytes;
	SToolLabelRecord record;
	record.Labels.assign(Bytes.begin(), Bytes.begin() + static_cast<ptrdiff_t>(stampsAt));
	size_t at = stampsAt;
	const size_t end = stampsAt + stampBytes;
	for (size_t i = 0u; i < stampCount; ++i)
	{
		if (end - at < 4u)
		{
			return false;
		}
		const size_t nameBytes = static_cast<size_t>(ReadLe(Bytes, at, 4u));
		at += 4u;
		if (end - at < nameBytes + 8u + 8u + IdentityBytes)
		{
			return false;
		}
		SBuildFileStamp& stamp = record.Inputs.emplace_back();
		stamp.Name =
			FString(FStringView(reinterpret_cast<const char*>(Bytes.data() + at), static_cast<uint32>(nameBytes)));
		at += nameBytes;
		stamp.Size = ReadLe(Bytes, at, 8u);
		at += 8u;
		stamp.LastWriteTime = static_cast<int64>(ReadLe(Bytes, at, 8u));
		at += 8u;
		std::memcpy(stamp.Identity.Bytes, Bytes.data() + at, IdentityBytes);
		at += IdentityBytes;
	}
	if (at != end)
	{
		return false;
	}
	Out = std::move(record);
	return true;
}

bool ReadToolLabels (const CDerivedDataCache& Ddc, const hash::SContentHash& Key, SToolLabelRecord& Out)
{
	Out = SToolLabelRecord {};
	if (!Ddc.IsOpen())
	{
		return false;
	}
	// GetRecord deletes a corrupt file it meets, the cache's own repair: a lookup changes nothing a reader can see.
	const std::optional<SDdcRecord> record = const_cast<CDerivedDataCache&>(Ddc).GetRecord(CTreeCache::Bucket, Key);
	const SDdcValue* const value = record ? record->FindValue(ToolLabelsValueName) : nullptr;
	if (value == nullptr || record->Builder.View() != ToolLabelsBuilderName)
	{
		return false;
	}
	return DecodeToolLabelRecord(value->Bytes, Out);
}

bool WriteToolLabels (
	CDerivedDataCache& Ddc,
	const hash::SContentHash& Key,
	const SToolLabelRecord& Record,
	FString* OutError)
{
	if (!Ddc.IsOpen())
	{
		if (OutError != nullptr)
		{
			*OutError = FString("no derived-data cache");
		}
		return false;
	}
	SDdcRecord record;
	record.Builder = FString(ToolLabelsBuilderName);
	record.Version = ToolLabelsRecordVersion;
	record.bDeterministic = false;   // machine-local by construction: the key holds a file identity
	SDdcValue& value = record.Values.emplace_back();
	value.Name = FString(ToolLabelsValueName);
	value.Bytes = EncodeToolLabelRecord(Record);
	return Ddc.PutRecord(CTreeCache::Bucket, Key, record, OutError);
}
}
