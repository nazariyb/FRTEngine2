#include "Assets/Types/MeshContentsLine.h"

#include <bit>

#include "Graphics/GeometryScript.h"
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
		static_cast<uint8>((Value >> 16u) & 0xFFu), static_cast<uint8>((Value >> 24u) & 0xFFu)
	};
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

// A generator call's argument (FormatCubeCall and the others): a float in its shortest round-trip text, a vector "(x,y,z)".
FString CallArgument (float Value)
{
	return FString::Format("{}", Value);
}

FString CallArgument (const Vector3f& Value)
{
	return FString::Format("({},{},{})", CallArgument(Value.x), CallArgument(Value.y), CallArgument(Value.z));
}

FStringView ShapeName (graphics::SGeometryScript::EShape Shape)
{
	switch (Shape)
	{
		case graphics::SGeometryScript::EShape::Rect: return "Rect";
	}
	return "Unknown";
}

FStringView MergeOpName (graphics::SGeometryScript::EMergeOp Op)
{
	switch (Op)
	{
		case graphics::SGeometryScript::EMergeOp::AddBase: return "AddBase";
		case graphics::SGeometryScript::EMergeOp::Cut: return "Cut";
	}
	return "Unknown";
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

FString FormatCubeCall (const Vector3f& Extent, uint32 SubdivisionsCount)
{
	return FString::Format("GenerateCube({},{})", CallArgument(Extent), SubdivisionsCount);
}

FString FormatSphereCall (float Radius, uint32 SliceCount, uint32 StackCount)
{
	return FString::Format("GenerateSphere({},{},{})", CallArgument(Radius), SliceCount, StackCount);
}

FString FormatGridCall (float Width, float Depth, uint32 CellCountWidth, uint32 CellCountDepth)
{
	return FString::Format(
		"GenerateGrid({},{},{},{})", CallArgument(Width), CallArgument(Depth), CellCountWidth, CellCountDepth);
}

FString FormatQuadCall (float Width, float Depth)
{
	return FString::Format("GenerateQuad({},{})", CallArgument(Width), CallArgument(Depth));
}

FString FormatScriptCall (const graphics::SGeometryScript& Script)
{
	FString call("BuildFromScript(");
	for (uint32 i = 0u; i < Script.Ops.Count(); ++i)
	{
		const graphics::SGeometryScript::SOp& op = Script.Ops[i];
		call.Append(FString::Format(
			"{}{}:{}:({},{}):({},{})", i == 0u ? "" : ";", ShapeName(op.Shape), MergeOpName(op.Op),
			CallArgument(op.Center.x), CallArgument(op.Center.y), CallArgument(op.HalfExtent.x),
			CallArgument(op.HalfExtent.y)).View());
	}
	call.AppendChar(')');
	return call;
}

FString FormatPortalQuadCall (const Vector3f& Edge1, const Vector3f& Edge2, const Vector3f& Normal)
{
	return FString::Format("BuildPortalQuad({},{},{})", CallArgument(Edge1), CallArgument(Edge2), CallArgument(Normal));
}
}
