#include "Assets/Pipeline/Builders/ModelIntermediate.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <iterator>

#include "Assets/Types/CookedContainer.h"


// A model's intermediate (ModelIntermediate.h; AssetManager-Design §7.1; M9a decision 13; piece S0b; FRMI v2, M9c decision
// 47, piece G). A builder source of the Translate:Model.Gltf, Mesh, Model and Material rows (Assets/BuilderVersions.inl): pure
// functions of their arguments.
namespace frt::assets
{
static_assert(sizeof(graphics::SVertex) == 72u, "the intermediate's vertex record is graphics::SVertex, 18 floats");


namespace
{
constexpr uint8 Magic[4] = { 'F', 'R', 'M', 'I' };
constexpr FStringLiteral MaterialLabelPrefix = "material:";
constexpr FStringLiteral ImageLabelPrefix = "image:";
// The floats of one graphics::SVertex in field order: position, uv, normal, tangent, bitangent, colour.
constexpr uint32 VertexFloats = 18u;

bool Fail (FString& Error, FString Message)
{
	Error = std::move(Message);
	return false;
}

void AppendFloat (std::vector<uint8>& Out, float Value)
{
	AppendCookedLe(Out, std::bit_cast<uint32>(Value), 4u);
}

void AppendText (std::vector<uint8>& Out, FStringView Text)
{
	AppendCookedLe(Out, Text.Len(), 4u);
	Out.insert(
		Out.end(), reinterpret_cast<const uint8*>(Text.GetData()),
		reinterpret_cast<const uint8*>(Text.GetData()) + Text.Len());
	PadCooked(Out, 4u);
}

// The floats of Vertex in the intermediate's order.
void GetVertexFloats (const graphics::SVertex& Vertex, float (&Out)[VertexFloats]) noexcept
{
	const float values[VertexFloats] = {
		Vertex.Position.x, Vertex.Position.y, Vertex.Position.z, Vertex.Uv.x, Vertex.Uv.y, Vertex.Normal.x,
		Vertex.Normal.y, Vertex.Normal.z, Vertex.Tangent.x, Vertex.Tangent.y, Vertex.Tangent.z, Vertex.Bitangent.x,
		Vertex.Bitangent.y, Vertex.Bitangent.z, Vertex.Color.x, Vertex.Color.y, Vertex.Color.z, Vertex.Color.w
	};
	std::copy(std::begin(values), std::end(values), std::begin(Out));
}

[[nodiscard]] bool IsMaterialLabel (FStringView Label) noexcept
{
	return Label.StartsWith(MaterialLabelPrefix) && Label.Len() > MaterialLabelPrefix.Len();
}

// A stored slot's text: empty (no texture) or a mount path, which starts with '/'.
[[nodiscard]] bool IsMountPathOrEmpty (FStringView Path) noexcept
{
	return Path.IsEmpty() || Path[0] == '/';
}

// A stored slot's label: empty (the file's main asset), or an `image:` label of a slot that names a file (decision 47).
[[nodiscard]] bool IsSlotLabel (FStringView Label, FStringView Path) noexcept
{
	return Label.IsEmpty()
		|| (!Path.IsEmpty() && Label.StartsWith(ImageLabelPrefix) && Label.Len() > ImageLabelPrefix.Len());
}

// Why the materials or sections cannot be stored or read, or empty.
FString CheckContent (
	uint32 VertexCount,
	uint32 IndexCount,
	std::span<const SModelSection> Sections,
	std::span<const SModelMaterial> Materials)
{
	for (size_t i = 0u; i < Sections.size(); ++i)
	{
		const SModelSection& section = Sections[i];
		if (section.IndexOffset > IndexCount || section.IndexCount > IndexCount - section.IndexOffset)
		{
			return FString::Format(
				"section {}'s indices [{}, +{}) lie outside the {} indices", i, section.IndexOffset, section.IndexCount,
				IndexCount);
		}
		if (section.VertexOffset > VertexCount || section.VertexCount > VertexCount - section.VertexOffset)
		{
			return FString::Format(
				"section {}'s vertices [{}, +{}) lie outside the {} vertices", i, section.VertexOffset,
				section.VertexCount, VertexCount);
		}
		if (section.MaterialIndex >= Materials.size())
		{
			return FString::Format("section {} names material {} of {}", i, section.MaterialIndex, Materials.size());
		}
	}
	for (size_t i = 0u; i < Materials.size(); ++i)
	{
		const SModelMaterial& material = Materials[i];
		if (!IsMaterialLabel(material.Label))
		{
			return FString::Format("material {}'s label '{}' is no material: label", i, material.Label);
		}
		if (static_cast<uint8>(material.AlphaMode) > static_cast<uint8>(EModelAlphaMode::Blend))
		{
			return FString::Format("material {}'s alpha mode {} is none", i, static_cast<uint32>(material.AlphaMode));
		}
		for (uint32 slot = 0u; slot < ModelMaterialSlotCount; ++slot)
		{
			if (!IsMountPathOrEmpty(material.SlotMountPaths[slot]))
			{
				return FString::Format(
					"material {}'s slot {} names '{}', no mount path", i, slot, material.SlotMountPaths[slot]);
			}
			if (!IsSlotLabel(material.SlotLabels[slot], material.SlotMountPaths[slot]))
			{
				return FString::Format(
					"material {}'s slot {} names the label '{}' of '{}', no image: label of a file", i, slot,
					material.SlotLabels[slot], material.SlotMountPaths[slot]);
			}
		}
	}
	return FString();
}


// A cursor over the value: every read checks its range and fails the cursor once.
class CReader
{
public:
	explicit CReader (std::span<const uint8> InBytes) noexcept
		: Bytes(InBytes)
	{}

	[[nodiscard]] bool Has (uint64 Count) const noexcept { return bOk && Count <= Bytes.size() - At; }

	uint64 Read (uint32 Size) noexcept
	{
		if (!Has(Size))
		{
			bOk = false;
			return 0u;
		}
		const uint64 value = ReadCookedLe(Bytes, At, Size);
		At += Size;
		return value;
	}

	float ReadFloat () noexcept { return std::bit_cast<float>(static_cast<uint32>(Read(4u))); }

	std::span<const uint8> Take (uint64 Count) noexcept
	{
		if (!Has(Count))
		{
			bOk = false;
			return {};
		}
		const std::span<const uint8> span = Bytes.subspan(static_cast<size_t>(At), static_cast<size_t>(Count));
		At += Count;
		return span;
	}

	// A length-prefixed text and its zero padding to 4; false (the cursor failed) when it does not fit or the padding is
	// not zero.
	bool ReadText (FString& Out) noexcept
	{
		const uint64 length = Read(4u);
		const std::span<const uint8> text = Take(length);
		const uint64 padding = (4u - length % 4u) % 4u;
		const std::span<const uint8> pad = Take(padding);
		if (!bOk || std::any_of(pad.begin(), pad.end(), [] (uint8 Byte) { return Byte != 0u; }))
		{
			bOk = false;
			return false;
		}
		Out = FString(FStringView(reinterpret_cast<const char*>(text.data()), static_cast<uint32>(text.size())));
		return true;
	}

	[[nodiscard]] bool IsOk () const noexcept { return bOk; }
	[[nodiscard]] uint64 GetAt () const noexcept { return At; }
	[[nodiscard]] bool IsAtEnd () const noexcept { return bOk && At == Bytes.size(); }

private:
	std::span<const uint8> Bytes;
	uint64 At = 0u;
	bool bOk = true;
};
}


bool SModelMaterial::IsStoredEqual (const SModelMaterial& Other) const noexcept
{
	const auto bits = [] (float Value) { return std::bit_cast<uint32>(Value); };
	for (uint32 i = 0u; i < 4u; ++i)
	{
		if (bits(BaseColor[i]) != bits(Other.BaseColor[i]))
		{
			return false;
		}
	}
	for (uint32 i = 0u; i < 3u; ++i)
	{
		if (bits(Emissive[i]) != bits(Other.Emissive[i]))
		{
			return false;
		}
	}
	for (uint32 slot = 0u; slot < ModelMaterialSlotCount; ++slot)
	{
		if (SlotMountPaths[slot] != Other.SlotMountPaths[slot] || SlotLabels[slot] != Other.SlotLabels[slot])
		{
			return false;
		}
	}
	return Label == Other.Label && GltfIndex == Other.GltfIndex && bits(Metallic) == bits(Other.Metallic)
		&& bits(Roughness) == bits(Other.Roughness) && bits(EmissiveIntensity) == bits(Other.EmissiveIntensity)
		&& AlphaMode == Other.AlphaMode && bits(AlphaCutoff) == bits(Other.AlphaCutoff)
		&& bDoubleSided == Other.bDoubleSided && bits(SpecularFactor) == bits(Other.SpecularFactor)
		&& bits(Ior) == bits(Other.Ior) && bits(Transmission) == bits(Other.Transmission);
}

void SModelIntermediate::ReadVertices (std::vector<graphics::SVertex>& Out) const
{
	Out.resize(VertexCount);
	for (uint32 v = 0u;
		v < VertexCount && (static_cast<uint64>(v) + 1u) * sizeof(graphics::SVertex) <= VertexBytes.size(); ++v)
	{
		float values[VertexFloats];
		for (uint32 f = 0u; f < VertexFloats; ++f)
		{
			values[f] = std::bit_cast<float>(static_cast<uint32>(
				ReadCookedLe(VertexBytes, static_cast<uint64>(v) * sizeof(graphics::SVertex) + 4u * f, 4u)));
		}
		graphics::SVertex& vertex = Out[v];
		vertex.Position = Vector3f(values[0], values[1], values[2]);
		vertex.Uv = Vector2f(values[3], values[4]);
		vertex.Normal = Vector3f(values[5], values[6], values[7]);
		vertex.Tangent = Vector3f(values[8], values[9], values[10]);
		vertex.Bitangent = Vector3f(values[11], values[12], values[13]);
		vertex.Color = DirectX::XMFLOAT4(values[14], values[15], values[16], values[17]);
	}
}

void SModelIntermediate::ReadIndices (std::vector<uint32>& Out) const
{
	Out.resize(IndexCount);
	for (uint32 i = 0u; i < IndexCount && (static_cast<uint64>(i) + 1u) * 4u <= IndexBytes.size(); ++i)
	{
		Out[i] = static_cast<uint32>(ReadCookedLe(IndexBytes, static_cast<uint64>(i) * 4u, 4u));
	}
}

bool WriteModelIntermediate (
	const SModelSettingsEcho& Settings,
	std::span<const graphics::SVertex> Vertices,
	std::span<const uint32> Indices,
	std::span<const SModelSection> Sections,
	std::span<const SModelMaterial> Materials,
	std::vector<uint8>& Out,
	FString* OutError)
{
	const auto fail = [OutError] (FString Message)
	{
		if (OutError != nullptr)
		{
			*OutError = std::move(Message);
		}
		return false;
	};
	if (Vertices.size() > 0xFFFFFFFFu || Indices.size() > 0xFFFFFFFFu || Sections.size() > 0xFFFFFFFFu
		|| Materials.size() > 0xFFFFFFFFu)
	{
		return fail(FString("a count does not fit 32 bits"));
	}
	if (Settings.Hierarchy > EModelHierarchy::Preserve || Settings.Tangents > EModelTangents::Import)
	{
		return fail(FString("the settings echo holds a value no setting has"));
	}
	if (const FString problem = CheckContent(
			static_cast<uint32>(Vertices.size()), static_cast<uint32>(Indices.size()), Sections, Materials);
		!problem.IsEmpty())
	{
		return fail(problem);
	}
	std::vector<uint8> value;
	value.reserve(
		ModelIntermediateHeaderBytes + Vertices.size() * sizeof(graphics::SVertex) + Indices.size() * 4u
		+ Sections.size() * ModelIntermediateSectionBytes + Materials.size() * 256u);
	value.insert(value.end(), std::begin(Magic), std::end(Magic));
	AppendCookedLe(value, ModelIntermediateVersion, 4u);
	AppendCookedLe(value, Vertices.size(), 4u);
	AppendCookedLe(value, Indices.size(), 4u);
	AppendCookedLe(value, Sections.size(), 4u);
	AppendCookedLe(value, Materials.size(), 4u);
	AppendCookedLe(value, static_cast<uint8>(Settings.Hierarchy), 1u);
	AppendCookedLe(value, static_cast<uint8>(Settings.Tangents), 1u);
	AppendCookedLe(value, 0u, 2u);
	AppendCookedLe(value, 0u, 4u);
	AppendCookedLe(value, std::bit_cast<uint64>(Settings.ScaleFactor), 8u);
	for (const graphics::SVertex& vertex : Vertices)
	{
		float values[VertexFloats];
		GetVertexFloats(vertex, values);
		for (const float component : values)
		{
			AppendFloat(value, component);
		}
	}
	for (const uint32 index : Indices)
	{
		AppendCookedLe(value, index, 4u);
	}
	for (const SModelSection& section : Sections)
	{
		AppendCookedLe(value, section.IndexOffset, 4u);
		AppendCookedLe(value, section.IndexCount, 4u);
		AppendCookedLe(value, section.VertexOffset, 4u);
		AppendCookedLe(value, section.VertexCount, 4u);
		AppendCookedLe(value, section.MaterialIndex, 4u);
	}
	for (const SModelMaterial& material : Materials)
	{
		AppendText(value, material.Label);
		AppendCookedLe(value, material.GltfIndex, 4u);
		for (const float component : material.BaseColor)
		{
			AppendFloat(value, component);
		}
		AppendFloat(value, material.Metallic);
		AppendFloat(value, material.Roughness);
		for (const float component : material.Emissive)
		{
			AppendFloat(value, component);
		}
		AppendFloat(value, material.EmissiveIntensity);
		AppendCookedLe(value, static_cast<uint8>(material.AlphaMode), 1u);
		AppendCookedLe(value, material.bDoubleSided ? 1u : 0u, 1u);
		AppendCookedLe(value, 0u, 2u);
		AppendFloat(value, material.AlphaCutoff);
		AppendFloat(value, material.SpecularFactor);
		AppendFloat(value, material.Ior);
		AppendFloat(value, material.Transmission);
		for (uint32 slot = 0u; slot < ModelMaterialSlotCount; ++slot)
		{
			AppendText(value, material.SlotMountPaths[slot]);
			AppendText(value, material.SlotLabels[slot]);
		}
	}
	Out.insert(Out.end(), value.begin(), value.end());
	return true;
}

bool ReadModelIntermediate (std::span<const uint8> Value, SModelIntermediate& Out, FString& Error)
{
	Out = SModelIntermediate {};
	if (Value.size() < ModelIntermediateHeaderBytes)
	{
		return Fail(
			Error,
			FString::Format(
				"the intermediate has {} bytes, fewer than its {}-byte header", Value.size(),
				ModelIntermediateHeaderBytes));
	}
	if (std::memcmp(Value.data(), Magic, sizeof(Magic)) != 0)
	{
		return Fail(Error, FString("the intermediate does not start with 'FRMI'"));
	}
	CReader reader(Value);
	(void)reader.Take(sizeof(Magic));
	const uint64 version = reader.Read(4u);
	if (version != ModelIntermediateVersion)
	{
		return Fail(
			Error, FString::Format("intermediate version {}, this build reads {}", version, ModelIntermediateVersion));
	}
	SModelIntermediate intermediate;
	intermediate.VertexCount = static_cast<uint32>(reader.Read(4u));
	intermediate.IndexCount = static_cast<uint32>(reader.Read(4u));
	const uint32 sectionCount = static_cast<uint32>(reader.Read(4u));
	const uint32 materialCount = static_cast<uint32>(reader.Read(4u));
	const uint64 hierarchy = reader.Read(1u);
	const uint64 tangents = reader.Read(1u);
	if (hierarchy > static_cast<uint8>(EModelHierarchy::Preserve)
		|| tangents > static_cast<uint8>(EModelTangents::Import))
	{
		return Fail(
			Error,
			FString::Format(
				"the settings echo's Hierarchy {} or Tangents {} is no setting's value", hierarchy, tangents));
	}
	if (reader.Read(2u) != 0u || reader.Read(4u) != 0u)
	{
		return Fail(Error, FString("the intermediate header's reserved bytes are not zero"));
	}
	intermediate.Settings.Hierarchy = static_cast<EModelHierarchy>(hierarchy);
	intermediate.Settings.Tangents = static_cast<EModelTangents>(tangents);
	intermediate.Settings.ScaleFactor = std::bit_cast<double>(reader.Read(8u));

	const uint64 vertexBytes = static_cast<uint64>(intermediate.VertexCount) * sizeof(graphics::SVertex);
	const uint64 indexBytes = static_cast<uint64>(intermediate.IndexCount) * 4u;
	const uint64 sectionBytes = static_cast<uint64>(sectionCount) * ModelIntermediateSectionBytes;
	if (!reader.Has(vertexBytes) || !reader.Has(vertexBytes + indexBytes)
		|| !reader.Has(vertexBytes + indexBytes + sectionBytes))
	{
		return Fail(
			Error,
			FString::Format(
				"the intermediate has {} bytes, too few for {} vertices, {} indices and {} sections", Value.size(),
				intermediate.VertexCount, intermediate.IndexCount, sectionCount));
	}
	intermediate.VertexBytes = reader.Take(vertexBytes);
	intermediate.IndexBytes = reader.Take(indexBytes);
	intermediate.Sections.resize(sectionCount);
	for (SModelSection& section : intermediate.Sections)
	{
		section.IndexOffset = static_cast<uint32>(reader.Read(4u));
		section.IndexCount = static_cast<uint32>(reader.Read(4u));
		section.VertexOffset = static_cast<uint32>(reader.Read(4u));
		section.VertexCount = static_cast<uint32>(reader.Read(4u));
		section.MaterialIndex = static_cast<uint32>(reader.Read(4u));
	}
	intermediate.Materials.reserve(materialCount < 4096u ? materialCount : 4096u);
	for (uint32 m = 0u; m < materialCount; ++m)
	{
		SModelMaterial& material = intermediate.Materials.emplace_back();
		if (!reader.ReadText(material.Label))
		{
			return Fail(
				Error,
				FString::Format("material {}'s label does not fit the intermediate or its padding is not zero", m));
		}
		material.GltfIndex = static_cast<uint32>(reader.Read(4u));
		for (float& component : material.BaseColor)
		{
			component = reader.ReadFloat();
		}
		material.Metallic = reader.ReadFloat();
		material.Roughness = reader.ReadFloat();
		for (float& component : material.Emissive)
		{
			component = reader.ReadFloat();
		}
		material.EmissiveIntensity = reader.ReadFloat();
		const uint64 alphaMode = reader.Read(1u);
		const uint64 doubleSided = reader.Read(1u);
		const uint64 reserved = reader.Read(2u);
		if (alphaMode > static_cast<uint8>(EModelAlphaMode::Blend) || doubleSided > 1u || reserved != 0u)
		{
			return Fail(
				Error,
				FString::Format(
					"material {}'s alpha mode {}, double-sided flag {} or reserved bytes are out of range", m,
					alphaMode, doubleSided));
		}
		material.AlphaMode = static_cast<EModelAlphaMode>(alphaMode);
		material.bDoubleSided = doubleSided != 0u;
		material.AlphaCutoff = reader.ReadFloat();
		material.SpecularFactor = reader.ReadFloat();
		material.Ior = reader.ReadFloat();
		material.Transmission = reader.ReadFloat();
		for (uint32 slot = 0u; slot < ModelMaterialSlotCount; ++slot)
		{
			if (!reader.ReadText(material.SlotMountPaths[slot]))
			{
				return Fail(
					Error,
					FString::Format(
						"material {}'s slot {} does not fit the intermediate or its padding is not zero", m, slot));
			}
			if (!reader.ReadText(material.SlotLabels[slot]))
			{
				return Fail(
					Error,
					FString::Format(
						"material {}'s slot {} label does not fit the intermediate or its padding is not zero", m,
						slot));
			}
		}
		if (!reader.IsOk())
		{
			return Fail(Error, FString::Format("material {} does not fit the intermediate", m));
		}
	}
	if (!reader.IsAtEnd())
	{
		return Fail(
			Error,
			FString::Format("the intermediate has {} bytes, not the {} its counts give", Value.size(), reader.GetAt()));
	}
	if (const FString problem = CheckContent(
			intermediate.VertexCount, intermediate.IndexCount, intermediate.Sections, intermediate.Materials);
		!problem.IsEmpty())
	{
		return Fail(Error, problem);
	}
	Out = std::move(intermediate);
	return true;
}
}
