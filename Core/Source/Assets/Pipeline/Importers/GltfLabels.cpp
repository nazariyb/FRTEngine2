#include "Assets/Pipeline/Importers/GltfLabels.h"

#include <utility>

#include <cgltf.h>

#include "Assets/AssetId.h"
#include "Assets/Pipeline/Importers/ImporterUtils.h"
#include "Unicode/Unicode.h"


// The labels of a glTF's sub-assets and Assimp's material order (GltfLabels.h; AssetManager-Design §3.2, §4.3; M9a
// decisions 9, 10; piece S0b). A builder source of the Translate:Model.Gltf row (Assets/BuilderVersions.inl): pure.
namespace frt::assets
{
namespace
{
// The value of 4 hex digits at Text, or -1 when one of them is not a hex digit.
int32 ParseHex4 (const char* Text) noexcept
{
	int32 value = 0;
	for (uint32 i = 0u; i < 4u; ++i)
	{
		const char c = Text[i];
		const int32 digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
		if (digit < 0)
		{
			return -1;
		}
		value = value * 16 + digit;
	}
	return value;
}

// The glTF index of Material in Data (materials are one array).
uint32 IndexOf (const cgltf_data& Data, const cgltf_material* Material) noexcept
{
	return static_cast<uint32>(Material - Data.materials);
}

/**
 * Assimp's retrieval order (GltfLabels.h), node by node: Retrieve(node) reads its children first, depth first, each node
 * once, then its mesh; a mesh is read once, its primitives' materials in order. Iterative, so a deep hierarchy needs no
 * deep stack; a node already reached (a second parent, or a cycle, which Assimp refuses) is not read again.
 */
class COrderReplay
{
public:
	explicit COrderReplay (const cgltf_data& InData)
		: Data(InData)
		, bNodeReached(InData.nodes_count, false)
		, bMeshRead(InData.meshes_count, false)
		, bMaterialRetrieved(InData.materials_count, false)
	{}

	void RetrieveNode (const cgltf_node* Root)
	{
		if (Root == nullptr || !Reach(Root))
		{
			return;
		}
		struct SFrame
		{
			const cgltf_node* Node;
			cgltf_size NextChild;
		};
		std::vector<SFrame> stack { SFrame { Root, 0u } };
		while (!stack.empty())
		{
			SFrame& top = stack.back();
			if (top.NextChild < top.Node->children_count)
			{
				const cgltf_node* const child = top.Node->children[top.NextChild++];
				if (child != nullptr && Reach(child))
				{
					stack.push_back(SFrame { child, 0u });
				}
				continue;
			}
			const cgltf_mesh* const mesh = top.Node->mesh;
			stack.pop_back();
			ReadMesh(mesh);
		}
	}

	std::vector<uint32> TakeOrder () { return std::move(Order); }

private:
	// Whether Node is reached now for the first time (it is then read).
	bool Reach (const cgltf_node* Node)
	{
		const cgltf_size index = static_cast<cgltf_size>(Node - Data.nodes);
		if (index >= Data.nodes_count || bNodeReached[index])
		{
			return false;
		}
		bNodeReached[index] = true;
		return true;
	}

	void ReadMesh (const cgltf_mesh* Mesh)
	{
		if (Mesh == nullptr)
		{
			return;
		}
		const cgltf_size index = static_cast<cgltf_size>(Mesh - Data.meshes);
		if (index >= Data.meshes_count || bMeshRead[index])
		{
			return;
		}
		bMeshRead[index] = true;
		for (cgltf_size p = 0u; p < Mesh->primitives_count; ++p)
		{
			const cgltf_material* const material = Mesh->primitives[p].material;
			if (material == nullptr)
			{
				continue;
			}
			const uint32 gltfIndex = IndexOf(Data, material);
			if (gltfIndex < Data.materials_count && !bMaterialRetrieved[gltfIndex])
			{
				bMaterialRetrieved[gltfIndex] = true;
				Order.push_back(gltfIndex);
			}
		}
	}

	const cgltf_data& Data;
	std::vector<bool> bNodeReached;
	std::vector<bool> bMeshRead;
	std::vector<bool> bMaterialRetrieved;
	std::vector<uint32> Order;
};
}


FString DecodeGltfJsonString (const char* Raw, bool& bOutReplaced)
{
	bOutReplaced = false;
	FString decoded;
	if (Raw == nullptr)
	{
		return decoded;
	}
	const char* read = Raw;
	char encoded[4];
	while (*read != 0)
	{
		if (*read != '\\')
		{
			decoded += *read++;
			continue;
		}
		const char escape = read[1];
		if (escape == 0)
		{
			break;
		}
		read += 2;
		switch (escape)
		{
		case 'b': decoded += '\b'; break;
		case 'f': decoded += '\f'; break;
		case 'r': decoded += '\r'; break;
		case 'n': decoded += '\n'; break;
		case 't': decoded += '\t'; break;
		case 'u':
		{
			const int32 unit = ParseHex4(read);
			char32_t codePoint = unicode::ReplacementCharacter;
			if (unit < 0)
			{
				bOutReplaced = true;   // jsmn checks escapes; keep what follows as text
			}
			else if (unit >= 0xD800 && unit <= 0xDBFF)
			{
				read += 4;
				const int32 low = read[0] == '\\' && read[1] == 'u' ? ParseHex4(read + 2) : -1;
				if (low >= 0xDC00 && low <= 0xDFFF)
				{
					codePoint = static_cast<char32_t>(0x10000 + ((unit - 0xD800) << 10) + (low - 0xDC00));
					read += 6;
				}
				else
				{
					bOutReplaced = true;
				}
			}
			else
			{
				read += 4;
				if (unit >= 0xDC00 && unit <= 0xDFFF)
				{
					bOutReplaced = true;
				}
				else
				{
					codePoint = static_cast<char32_t>(unit);
				}
			}
			const auto bytes = unicode::EncodeUtf8(codePoint, encoded);
			decoded += FStringView(encoded, static_cast<uint32>(bytes));
			break;
		}
		default: decoded += escape; break;   // '"', '\\', '/'
		}
	}
	return decoded;
}

std::vector<SGltfMaterialLabel> GltfMaterialLabels (const cgltf_data& Data)
{
	// Analyze's declarations (GltfImporter.cpp) in its order, through a CLabelSet of the same rules: the reserved labels, every
	// mesh's, then every material's. Its image labels come after the materials', so they never decide a material's.
	importers::CLabelSet labels;
	for (const FStringLiteral reserved : { FlatMeshLabel, DefaultMaterialLabel })
	{
		const FString label(reserved);
		(void)labels.Claim(label, MakeSubId(label));
	}
	bool bReplaced = false;
	for (cgltf_size i = 0u; i < Data.meshes_count; ++i)
	{
		const FString label = labels.Next("mesh", DecodeGltfJsonString(Data.meshes[i].name, bReplaced), i);
		(void)labels.Claim(label, MakeSubId(label));
	}
	std::vector<SGltfMaterialLabel> materials;
	materials.reserve(Data.materials_count);
	for (cgltf_size i = 0u; i < Data.materials_count; ++i)
	{
		SGltfMaterialLabel& material = materials.emplace_back();
		material.Label = labels.Next("material", DecodeGltfJsonString(Data.materials[i].name, bReplaced), i);
		material.bDeclared = labels.Claim(material.Label, MakeSubId(material.Label)) == nullptr;
	}
	return materials;
}

FString GltfMaterialLabel (const cgltf_data& Data, uint32 GltfIndex)
{
	if (GltfIndex >= Data.materials_count)
	{
		return FString();
	}
	std::vector<SGltfMaterialLabel> labels = GltfMaterialLabels(Data);
	return labels[GltfIndex].bDeclared ? std::move(labels[GltfIndex].Label) : FString();
}

std::vector<uint32> GltfAssimpMaterialOrder (const cgltf_data& Data)
{
	COrderReplay replay(Data);
	// The default scene ("scene", else the first), its root nodes in order.
	const cgltf_scene* const scene = Data.scene != nullptr ? Data.scene : (Data.scenes_count > 0u ? &Data.scenes[0] : nullptr);
	if (scene != nullptr)
	{
		for (cgltf_size i = 0u; i < scene->nodes_count; ++i)
		{
			replay.RetrieveNode(scene->nodes[i]);
		}
	}
	// Then every skin's joints, then every animation channel's target node.
	for (cgltf_size s = 0u; s < Data.skins_count; ++s)
	{
		for (cgltf_size j = 0u; j < Data.skins[s].joints_count; ++j)
		{
			replay.RetrieveNode(Data.skins[s].joints[j]);
		}
	}
	for (cgltf_size a = 0u; a < Data.animations_count; ++a)
	{
		for (cgltf_size c = 0u; c < Data.animations[a].channels_count; ++c)
		{
			replay.RetrieveNode(Data.animations[a].channels[c].target_node);
		}
	}
	return replay.TakeOrder();
}

FString GltfMaterialLabelOfAssimpIndex (const cgltf_data& Data, std::span<const uint32> Order, uint32 AssimpIndex)
{
	if (AssimpIndex < Order.size())
	{
		return GltfMaterialLabel(Data, Order[AssimpIndex]);
	}
	if (AssimpIndex == Order.size())
	{
		return FString(DefaultMaterialLabel);
	}
	return FString();
}
}


namespace frt::assets::importers
{
FString CLabelSet::Next (FStringView Kind, FStringView Name, uint64 Index)
{
	FString label(Kind);
	label += ':';
	if (Name.IsEmpty())
	{
		label.AppendFormat("#{}", Index);
	}
	else
	{
		label += Name;
	}
	const uint32 uses = ++Uses[label];
	if (uses > 1u)
	{
		label.AppendFormat("#{}", uses);
	}
	return label;
}

const FString* CLabelSet::Claim (const FString& Label, uint64 SubId)
{
	const auto [existing, bInserted] = Labels.try_emplace(SubId, Label);
	return bInserted ? nullptr : &existing->second;
}

SSubEntryDecl* CLabelMaker::Add (FStringView Kind, FStringView Name, uint64 Index, reflect::TypeId Type)
{
	return Declare(Labels.Next(Kind, Name, Index), Kind, Index, Type);
}

SSubEntryDecl* CLabelMaker::AddReserved (FStringView Label, reflect::TypeId Type)
{
	// Not counted as a use: an object of the same label is a collision (an error), never its "#2".
	return Declare(FString(Label), "reserved label", 0u, Type);
}

SSubEntryDecl* CLabelMaker::Declare (FString Label, FStringView Kind, uint64 Index, reflect::TypeId Type)
{
	const uint64 subId = MakeSubId(Label);
	if (const FString* const existing = Labels.Claim(Label, subId))
	{
		SDiagnostic diagnostic = MakeFileDiagnostic(In, ESeverity::Error,
			FString::Format("the {} '{}' (index {}) has the sub-asset id {:016x} of '{}': it gets no sub-entry (rename one of them)",
				Kind, Label, Index, subId, *existing));
		diagnostic.Subject = FString::Format("{}#{}", In.FileMountPath, Label);
		Out.Diagnostics.push_back(std::move(diagnostic));
		return nullptr;
	}
	SSubEntryDecl& sub = Out.SubEntries.emplace_back();
	sub.Label = std::move(Label);
	sub.SubId = subId;
	sub.Type = Type;
	return &sub;
}
}
