#include "Assets/Types/MeshContentsLine.h"

#include <bit>

#include "Hash/StableHash.h"


// The one text form of a mesh's contents (MeshContentsLine.h; M9a decision 19).
namespace frt::assets
{
namespace
{
void AppendUInt32 (hash::CContentHasher& Hasher, uint32 Value)
{
	const uint8 bytes[4] = {
		static_cast<uint8>(Value & 0xFFu), static_cast<uint8>((Value >> 8u) & 0xFFu),
		static_cast<uint8>((Value >> 16u) & 0xFFu), static_cast<uint8>((Value >> 24u) & 0xFFu) };
	Hasher.Update(std::span<const uint8>(bytes));
}

void AppendFloat (hash::CContentHasher& Hasher, float Value)
{
	AppendUInt32(Hasher, std::bit_cast<uint32>(Value));
}

void AppendFloat3 (hash::CContentHasher& Hasher, const DirectX::XMFLOAT3& Value)
{
	AppendFloat(Hasher, Value.x);
	AppendFloat(Hasher, Value.y);
	AppendFloat(Hasher, Value.z);
}

void AppendWord (FString& Line, FStringView Word, const hash::SContentHash& Hash)
{
	if (!Line.IsEmpty())
	{
		Line.AppendChar(' ');
	}
	Line.Append(Word);
	Line.AppendChar(' ');
	Hash.AppendText(Line);
}
}

FString FormatMeshContentsLine (const SMeshContents& Contents)
{
	hash::CContentHasher sections;
	for (const graphics::SMeshSection& section : Contents.Sections)
	{
		AppendUInt32(sections, section.IndexOffset);
		AppendUInt32(sections, section.IndexCount);
		AppendUInt32(sections, section.VertexOffset);
		AppendUInt32(sections, section.VertexCount);
		AppendUInt32(sections, section.MaterialIndex);
	}

	hash::CContentHasher stats;
	AppendFloat3(stats, Contents.BoundsMin);
	AppendFloat3(stats, Contents.BoundsMax);
	for (const graphics::SMeshSection& section : Contents.Sections)
	{
		AppendFloat(stats, section.Area);
		AppendFloat3(stats, section.Centroid);
		AppendFloat3(stats, section.BoundsMin);
		AppendFloat3(stats, section.BoundsMax);
	}

	FString line;
	AppendWord(line, "vb", hash::HashContent(Contents.Vertices));
	AppendWord(line, "ib", hash::HashContent(Contents.Indices));
	AppendWord(line, "rt", hash::HashContent(Contents.RtVertices));
	AppendWord(line, "sec", sections.Finalize());
	AppendWord(line, "stats", stats.Finalize());
	return line;
}
}
