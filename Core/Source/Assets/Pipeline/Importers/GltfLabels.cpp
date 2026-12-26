#include "Assets/Pipeline/Importers/GltfLabels.h"

#include <algorithm>
#include <unordered_set>
#include <utility>

#include <cgltf.h>

#include "Assets/AssetId.h"
#include "Assets/Pipeline/Builders/MaterialBuilder.h"
#include "Assets/Pipeline/Builders/MeshBuilder.h"
#include "Assets/Pipeline/Builders/ModelBuilder.h"
#include "Assets/Pipeline/Builders/TextureBuilder.h"
#include "Assets/Pipeline/Importers/ImporterUtils.h"
#include "Reflect/TypeRegistry.h"
#include "Unicode/Unicode.h"


// The labels of a glTF's sub-assets and Assimp's material order (GltfLabels.h; AssetManager-Design §3.2, §4.3; M9a
// decisions 9, 10; piece S0b), and since M9c what a glTF's record declares and builds and what Assimp does with its images
// (decisions 26, 45, 46; piece G). A builder source of the Translate:Model.Gltf row (Assets/BuilderVersions.inl): pure.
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
		const int32 digit = c >= '0' && c <= '9' ? c - '0'
			: c >= 'a' && c <= 'f' ? c - 'a' + 10
			: c >= 'A' && c <= 'F' ? c - 'A' + 10
			: -1;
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


namespace
{
/**
 * Analyze's declarations (DescribeGltfLabels) in its order, through a CLabelSet of the same rules: the reserved labels, every
 * mesh's, every material's (into Materials), then, when Images is given, every image's. The image labels come after the
 * materials', so they never decide a material's.
 */
std::vector<SGltfMaterialLabel> ReplayDeclarations (const cgltf_data& Data, std::vector<SGltfImageLabel>* Images)
{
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
	if (Images != nullptr)
	{
		Images->clear();
		Images->reserve(Data.images_count);
		for (cgltf_size i = 0u; i < Data.images_count; ++i)
		{
			SGltfImageLabel& image = Images->emplace_back();
			image.Label = labels.Next("image", DecodeGltfJsonString(Data.images[i].name, bReplaced), i);
			image.bDeclared = labels.Claim(image.Label, MakeSubId(image.Label)) == nullptr;
		}
	}
	return materials;
}

// Whether the file lists Name in its extensionsUsed (Assimp reads an extension's members only then). Assimp compares the
// names as JSON decoded them, while cgltf keeps each as written, escapes and all, so each is decoded first: a name spelled
// with a `\u` escape is still the extension's.
bool UsesExtension (const cgltf_data& Data, FStringView Name)
{
	for (cgltf_size i = 0u; i < Data.extensions_used_count; ++i)
	{
		bool bReplaced = false;
		if (Data.extensions_used[i] != nullptr
			&& DecodeGltfJsonString(Data.extensions_used[i], bReplaced).View() == Name)
		{
			return true;
		}
	}
	return false;
}

// The image a texture view reads as Assimp's Texture::Read leaves it (its `source`, or its KHR_texture_basisu source when the
// file uses that extension and the texture names one); null when the view names no texture or the texture no image.
const cgltf_image* ImageOfView (const cgltf_texture_view& View, bool bBasisu) noexcept
{
	const cgltf_texture* const texture = View.texture;
	if (texture == nullptr)
	{
		return nullptr;
	}
	if (bBasisu && texture->has_basisu && texture->basisu_image != nullptr)
	{
		return texture->basisu_image;
	}
	return texture->image;
}

// The space each EModelMaterialSlot builds its image in (GetGltfSlotSpace).
constexpr ETranslatedImageSpace SlotSpaces[ModelMaterialSlotCount] = {
	ETranslatedImageSpace::Srgb,     // BaseColor
	ETranslatedImageSpace::Normal,   // Normal
	ETranslatedImageSpace::Linear,   // MetallicRoughness
	ETranslatedImageSpace::Srgb,     // Emissive
	ETranslatedImageSpace::Linear,   // Occlusion
};
static_assert(
	static_cast<uint32>(EModelMaterialSlot::BaseColor) == 0u && static_cast<uint32>(EModelMaterialSlot::Normal) == 1u
		&& static_cast<uint32>(EModelMaterialSlot::MetallicRoughness) == 2u
		&& static_cast<uint32>(EModelMaterialSlot::Emissive) == 3u
		&& static_cast<uint32>(EModelMaterialSlot::Occlusion) == 4u && ModelMaterialSlotCount == 5u,
	"SlotSpaces' order");
}


std::vector<SGltfMaterialLabel> GltfMaterialLabels (const cgltf_data& Data)
{
	return ReplayDeclarations(Data, nullptr);
}

std::vector<SGltfImageLabel> GltfImageLabels (const cgltf_data& Data)
{
	std::vector<SGltfImageLabel> images;
	(void)ReplayDeclarations(Data, &images);
	return images;
}

bool IsGltfImageEmbedded (const cgltf_image& Image)
{
	if (Image.uri == nullptr)
	{
		return Image.buffer_view != nullptr;
	}
	// ParseDataURI: "data:" as written (case-sensitive), then the media type and the ';' parameters up to the first ',', one
	// of them starting with "base64"; the payload follows that ','. Assimp reads the string as JSON decoded it.
	bool bReplaced = false;
	const FString uri = DecodeGltfJsonString(Image.uri, bReplaced);
	const FStringView text = uri.View();
	if (!text.StartsWith("data:"))
	{
		return false;
	}
	const SStringSplit split = text.SplitFirst(',');
	if (!split.bFound)
	{
		return false;
	}
	bool bBase64 = false;
	for (FStringView rest = split.Left.RightChop(5u); !rest.IsEmpty();)
	{
		const SStringSplit parameter = rest.SplitFirst(';');
		bBase64 = bBase64 || parameter.Left.StartsWith("base64");
		rest = parameter.bFound ? parameter.Right : FStringView();
	}
	return bBase64 && split.Right.Len() >= 4u;
}

bool IsGltfImageDecodable (const cgltf_image& Image)
{
	FStringView media;
	bool bReplaced = false;
	FString uri;
	if (Image.uri != nullptr)
	{
		uri = DecodeGltfJsonString(Image.uri, bReplaced);
		if (!uri.View().StartsWith<ESearchCase::IgnoreCaseAscii>("data:"))
		{
			return false;
		}
		const FStringView header = uri.View().RightChop(5u).SplitFirst(',').Left;
		media = header.SplitFirst(';').Left;
	}
	FString mimeType;
	if (Image.uri == nullptr)
	{
		mimeType = DecodeGltfJsonString(Image.mime_type, bReplaced);
		media = mimeType.View();
	}
	return media.Equals<ESearchCase::IgnoreCaseAscii>("image/png")
		|| media.Equals<ESearchCase::IgnoreCaseAscii>("image/jpeg");
}

void GltfMaterialSlotImages (
	const cgltf_data& Data,
	const cgltf_material& Material,
	const cgltf_image* (&Out)[ModelMaterialSlotCount])
{
	const bool bBasisu = UsesExtension(Data, "KHR_texture_basisu");
	const auto image = [bBasisu] (const cgltf_texture_view& View) { return ImageOfView(View, bBasisu); };
	const cgltf_image* baseColor = image(Material.pbr_metallic_roughness.base_color_texture);
	// ImportMaterial sets DIFFUSE from pbrSpecularGlossiness' diffuse texture (when KHR_materials_specular is not on the
	// material), and ConvertMaterial reads BASE_COLOR, which only baseColorTexture sets, before DIFFUSE.
	const bool bSpecular = Material.has_specular && UsesExtension(Data, "KHR_materials_specular");
	if (baseColor == nullptr && !bSpecular && Material.has_pbr_specular_glossiness
		&& UsesExtension(Data, "KHR_materials_pbrSpecularGlossiness"))
	{
		baseColor = image(Material.pbr_specular_glossiness.diffuse_texture);
	}
	Out[static_cast<uint32>(EModelMaterialSlot::BaseColor)] = baseColor;
	Out[static_cast<uint32>(EModelMaterialSlot::Normal)] = image(Material.normal_texture);
	Out[static_cast<uint32>(EModelMaterialSlot::MetallicRoughness)] =
		image(Material.pbr_metallic_roughness.metallic_roughness_texture);
	Out[static_cast<uint32>(EModelMaterialSlot::Emissive)] = image(Material.emissive_texture);
	Out[static_cast<uint32>(EModelMaterialSlot::Occlusion)] = image(Material.occlusion_texture);
}

ETranslatedImageSpace GetGltfSlotSpace (EModelMaterialSlot Slot) noexcept
{
	const uint32 index = static_cast<uint32>(Slot);
	return index < ModelMaterialSlotCount ? SlotSpaces[index] : ETranslatedImageSpace::Srgb;
}

std::vector<SGltfUsedImage> GltfUsedImages (const cgltf_data& Data, std::span<const uint32> Order)
{
	std::vector<SGltfImageLabel> imageLabels;
	const std::vector<SGltfMaterialLabel> materialLabels = ReplayDeclarations(Data, &imageLabels);
	// Per glTF image, the index + 1 of its entry in used (0: not used yet).
	std::vector<uint32> slotOf(Data.images_count, 0u);
	std::vector<SGltfUsedImage> used;
	for (const uint32 gltfIndex : Order)
	{
		if (gltfIndex >= Data.materials_count || !materialLabels[gltfIndex].bDeclared)
		{
			continue;   // a material with no entry has no build (Translate refuses its file)
		}
		const cgltf_image* images[ModelMaterialSlotCount] = {};
		GltfMaterialSlotImages(Data, Data.materials[gltfIndex], images);
		for (uint32 slot = 0u; slot < ModelMaterialSlotCount; ++slot)
		{
			const cgltf_image* const image = images[slot];
			const size_t index = image != nullptr ? static_cast<size_t>(image - Data.images) : Data.images_count;
			if (index >= Data.images_count || !imageLabels[index].bDeclared)
			{
				continue;
			}
			const ETranslatedImageSpace space = SlotSpaces[slot];
			if (slotOf[index] == 0u)
			{
				SGltfUsedImage& first = used.emplace_back();
				first.Image = static_cast<uint32>(index);
				first.Label = imageLabels[index].Label;
				first.Space = space;
				slotOf[index] = static_cast<uint32>(used.size());
			}
			else if (used[slotOf[index] - 1u].Space != space)
			{
				used[slotOf[index] - 1u].bOtherSpace = true;
			}
		}
	}
	std::sort(
		used.begin(), used.end(), [] (const SGltfUsedImage& A, const SGltfUsedImage& B) { return A.Image < B.Image; });
	return used;
}

std::vector<uint32> GltfAssimpEmbeddedImageOrder (const cgltf_data& Data, std::span<const uint32> Order)
{
	const bool bBasisu = UsesExtension(Data, "KHR_texture_basisu");
	std::vector<bool> bTextureRead(Data.textures_count, false);
	std::vector<bool> bImageRetrieved(Data.images_count, false);
	std::vector<uint32> embedded;
	const auto retrieveImage = [&] (const cgltf_image* Image)
	{
		const size_t index = Image != nullptr ? static_cast<size_t>(Image - Data.images) : Data.images_count;
		if (index < Data.images_count && !bImageRetrieved[index])
		{
			bImageRetrieved[index] = true;
			if (IsGltfImageEmbedded(*Image))
			{
				embedded.push_back(static_cast<uint32>(index));
			}
		}
	};
	const auto readView = [&] (const cgltf_texture_view& View)
	{
		const cgltf_texture* const texture = View.texture;
		const size_t index = texture != nullptr ? static_cast<size_t>(texture - Data.textures) : Data.textures_count;
		if (index >= Data.textures_count || bTextureRead[index])
		{
			return;
		}
		bTextureRead[index] = true;
		retrieveImage(texture->image);
		if (bBasisu && texture->has_basisu)
		{
			retrieveImage(texture->basisu_image);
		}
	};
	const bool bSpecularGlossiness = UsesExtension(Data, "KHR_materials_pbrSpecularGlossiness");
	const bool bSpecular = UsesExtension(Data, "KHR_materials_specular");
	const bool bSheen = UsesExtension(Data, "KHR_materials_sheen");
	const bool bClearcoat = UsesExtension(Data, "KHR_materials_clearcoat");
	const bool bTransmission = UsesExtension(Data, "KHR_materials_transmission");
	const bool bVolume = UsesExtension(Data, "KHR_materials_volume");
	const bool bAnisotropy = UsesExtension(Data, "KHR_materials_anisotropy");
	for (const uint32 gltfIndex : Order)
	{
		if (gltfIndex >= Data.materials_count)
		{
			continue;
		}
		const cgltf_material& material = Data.materials[gltfIndex];
		readView(material.pbr_metallic_roughness.base_color_texture);
		readView(material.pbr_metallic_roughness.metallic_roughness_texture);
		readView(material.normal_texture);
		readView(material.occlusion_texture);
		readView(material.emissive_texture);
		if (bSpecularGlossiness && material.has_pbr_specular_glossiness)
		{
			readView(material.pbr_specular_glossiness.diffuse_texture);
			readView(material.pbr_specular_glossiness.specular_glossiness_texture);
		}
		if (bSpecular && material.has_specular)
		{
			readView(material.specular.specular_texture);
			readView(material.specular.specular_color_texture);
		}
		if (bSheen && material.has_sheen)
		{
			readView(material.sheen.sheen_color_texture);
			readView(material.sheen.sheen_roughness_texture);
		}
		if (bClearcoat && material.has_clearcoat)
		{
			readView(material.clearcoat.clearcoat_texture);
			readView(material.clearcoat.clearcoat_roughness_texture);
			readView(material.clearcoat.clearcoat_normal_texture);
		}
		if (bTransmission && material.has_transmission)
		{
			readView(material.transmission.transmission_texture);
		}
		if (bVolume && material.has_volume)
		{
			readView(material.volume.thickness_texture);
		}
		if (bAnisotropy && material.has_anisotropy)
		{
			readView(material.anisotropy.anisotropy_texture);
		}
	}
	return embedded;
}


namespace
{
struct SPrimitiveCounts
{
	const cgltf_accessor* Positions = nullptr;
	int64 Vertices = 0;
	int64 Triangles = 0;
};


// glTF-native counts of one primitive: its POSITION accessor (and that accessor's count), and the triangles its
// mode and index (or vertex) count make. Points and lines make none. Nothing is read from a buffer: the counts
// are the accessors'.
SPrimitiveCounts CountPrimitive (const cgltf_primitive& Primitive) noexcept
{
	SPrimitiveCounts counts;
	for (cgltf_size i = 0u; i < Primitive.attributes_count; ++i)
	{
		const cgltf_attribute& attribute = Primitive.attributes[i];
		if (attribute.type == cgltf_attribute_type_position && attribute.index == 0 && attribute.data != nullptr)
		{
			counts.Positions = attribute.data;
			counts.Vertices = static_cast<int64>(attribute.data->count);
			break;
		}
	}
	const int64 elements =
		Primitive.indices != nullptr ? static_cast<int64>(Primitive.indices->count) : counts.Vertices;
	switch (Primitive.type)
	{
		case cgltf_primitive_type_triangles: counts.Triangles = elements / 3; break;
		case cgltf_primitive_type_triangle_strip:
		case cgltf_primitive_type_triangle_fan: counts.Triangles = elements >= 3 ? elements - 2 : 0; break;
		default: break;
	}
	return counts;
}

// The JSON string Text decoded (DecodeGltfJsonString), with a warning on the file when it read an unpaired surrogate as
// U+FFFD.
FString DecodeJsonString (const char* Text, const SAnalyzeInput& In, FStringView FieldPath, SAnalyzeResult& Out)
{
	bool bReplaced = false;
	FString decoded = DecodeGltfJsonString(Text, bReplaced);
	if (bReplaced)
	{
		SDiagnostic diagnostic = importers::MakeFileDiagnostic(
			In, ESeverity::Warning,
			FString::Format("the string '{}' holds an unpaired UTF-16 surrogate escape: read as U+FFFD", decoded));
		diagnostic.FieldPath = FString(FieldPath);
		Out.Diagnostics.push_back(std::move(diagnostic));
	}
	return decoded;
}

void AddPathEdge (SAnalyzeResult& Out, uint64 FromSub, FString TargetPath, FString FieldPath)
{
	SEdgeDecl& edge = Out.Edges.emplace_back();
	edge.FromSub = FromSub;
	edge.TargetPath = std::move(TargetPath);
	edge.Flags = EDepFlags::Build | EDepFlags::Path | EDepFlags::Declared;
	edge.FieldPath = std::move(FieldPath);
}
}


void DescribeGltfLabels (const cgltf_data& Data, const SGltfLabelResolver& Resolver, SAnalyzeResult& Out)
{
	const SAnalyzeInput& In = Resolver.Input;
	importers::CLabelMaker labels(In, Out);
	// The declaration order - the reserved labels, the meshes', the materials', then the images' - decides which label of
	// a SubId is declared; ReplayDeclarations (GltfMaterialLabels, GltfImageLabels) replays it, so change both together.
	// What Translate builds (decisions 9, 10), first, for every glTF.
	const bool bFlatMesh = labels.AddReserved(FlatMeshLabel, reflect::core_types::Get().Mesh) != nullptr;
	const bool bDefaultMaterial =
		labels.AddReserved(DefaultMaterialLabel, reflect::core_types::Get().Material) != nullptr;

	// Vertices are counted once per distinct POSITION accessor (a vertex buffer drawn by several primitives,
	// or shared by two meshes, is one set of vertices); triangles per primitive, as they are drawn.
	int64 vertices = 0;
	int64 triangles = 0;
	std::unordered_set<const cgltf_accessor*> fileAccessors;
	std::unordered_set<const cgltf_accessor*> meshAccessors;
	for (cgltf_size i = 0u; i < Data.meshes_count; ++i)
	{
		const cgltf_mesh& mesh = Data.meshes[i];
		SPrimitiveCounts meshCounts;
		meshAccessors.clear();
		for (cgltf_size p = 0u; p < mesh.primitives_count; ++p)
		{
			const SPrimitiveCounts counts = CountPrimitive(mesh.primitives[p]);
			if (counts.Positions != nullptr && meshAccessors.insert(counts.Positions).second)
			{
				meshCounts.Vertices += counts.Vertices;
			}
			if (counts.Positions != nullptr && fileAccessors.insert(counts.Positions).second)
			{
				vertices += counts.Vertices;
			}
			meshCounts.Triangles += counts.Triangles;
		}
		triangles += meshCounts.Triangles;
		const FString name = DecodeJsonString(Data.meshes[i].name, In, FString::Format("meshes.{}.name", i), Out);
		if (SSubEntryDecl* sub = labels.Add("mesh", name, i, reflect::core_types::Get().Mesh))
		{
			sub->Tags.push_back({ "VertexCount", STagValue::FromInt64(meshCounts.Vertices) });
			sub->Tags.push_back({ "TriangleCount", STagValue::FromInt64(meshCounts.Triangles) });
		}
	}
	// Assimp imports the glTF materials its retrieval order reaches (decision 10's replay, GltfAssimpMaterialOrder); any
	// other keeps its entry, flagged NoBuild: GetGltfBuilds names no build for it, and a reference to it is COOK001.
	const std::vector<uint32> assimpOrder = GltfAssimpMaterialOrder(Data);
	std::vector<FString> materialLabels(Data.materials_count);   // each glTF material's declared label; empty: none
	for (cgltf_size i = 0u; i < Data.materials_count; ++i)
	{
		const FString name = DecodeJsonString(Data.materials[i].name, In, FString::Format("materials.{}.name", i), Out);
		if (SSubEntryDecl* sub = labels.Add("material", name, i, reflect::core_types::Get().Material))
		{
			materialLabels[i] = sub->Label;
			if (std::find(assimpOrder.begin(), assimpOrder.end(), static_cast<uint32>(i)) == assimpOrder.end())
			{
				sub->Flags |= ERecordFlags::NoBuild;
			}
		}
	}
	const auto addCompanion = [&] (const FString& Target)
	{
		if (std::find(Out.Companions.begin(), Out.Companions.end(), Target) == Out.Companions.end())
		{
			Out.Companions.push_back(Target);
		}
	};
	// An image no available importer claims (.ktx2, .webp, .dds through extensions) has no record of its own: it is the
	// model's companion, like a buffer, rather than an Unclaimed file.
	const auto isUnclaimed = [&Resolver] (const FString& Target) { return !Resolver.IsClaimed(Target.View()); };
	// The spelling the resolver did not pick, a companion too when no importer claims it: whichever spelling holds the file,
	// the cook lists it and the companion watch sees it. A file an importer claims never is, at either spelling (a buffer's
	// picked one goes through isUnclaimed too, an image's is an edge): it is an asset of its own (a texture, or an input map
	// a buffer URI's escape happens to spell, "Controls%2Efrtinputmap"), which a companion is not (§5.2) - the store would
	// class its FILES row Companion, and the cook would list it for the packager to drop. Translate's probe of a claimed
	// image's other spelling is a recorded Build:Path input of its own (its slot resolver); a buffer read from one is a
	// recorded Build:File input.
	const auto addOther = [&] (const SGltfUriPaths& Paths)
	{
		if (Paths.Other && isUnclaimed(*Paths.Other))
		{
			addCompanion(*Paths.Other);
		}
	};
	// Each image's sub-entry (index: its position in Out.SubEntries, which later declarations may move) and whether it is
	// embedded: a `data:` URI or buffer view Assimp holds the bytes of, a PNG or a JPEG, or a file the resolver holds
	// (decision 45).
	std::vector<std::optional<size_t>> imageEntries(Data.images_count);
	std::vector<bool> bImageEmbedded(Data.images_count, false);
	for (cgltf_size i = 0u; i < Data.images_count; ++i)
	{
		const cgltf_image& image = Data.images[i];
		const FString name = DecodeJsonString(image.name, In, FString::Format("images.{}.name", i), Out);
		const SSubEntryDecl* sub = labels.Add("image", name, i, reflect::core_types::Get().Texture);
		if (sub != nullptr)
		{
			imageEntries[i] = static_cast<size_t>(sub - Out.SubEntries.data());
		}
		bImageEmbedded[i] = IsGltfImageEmbedded(image) && IsGltfImageDecodable(image);
		if (image.uri == nullptr || image.buffer_view != nullptr)
		{
			continue;   // embedded in a buffer
		}
		const FString fieldPath = FString::Format("images.{}.uri", i);
		const FString uri = DecodeJsonString(image.uri, In, fieldPath, Out);
		if (uri.View().StartsWith<ESearchCase::IgnoreCaseAscii>("data:"))
		{
			continue;   // embedded bytes, no file
		}
		SGltfUriPaths paths = Resolver.ResolveUri(uri.View(), fieldPath.View(), true, Out);
		if (paths.bEmbedded)
		{
			bImageEmbedded[i] = true;
			continue;
		}
		if (paths.Picked)
		{
			if (isUnclaimed(*paths.Picked))
			{
				addCompanion(*paths.Picked);
			}
			else
			{
				AddPathEdge(Out, sub != nullptr ? sub->SubId : 0u, std::move(*paths.Picked), fieldPath);
			}
		}
		addOther(paths);
	}
	for (cgltf_size i = 0u; i < Data.buffers_count; ++i)
	{
		const cgltf_buffer& buffer = Data.buffers[i];
		if (buffer.uri == nullptr)
		{
			continue;   // a GLB's BIN chunk
		}
		// Both spellings when the URI's escapes decode to another path: Translate reads whichever holds the file (ResolveUri),
		// so the cook lists it with the model (CookedSources.txt, decision 38: a package ships no model source) and the
		// companion watch sees its edits, whichever it is - but a spelling whose file an importer claims, picked or not
		// (addOther): the resolver picks the decoded spelling while no file is at the name as written, so a claimed file there
		// would be a companion or not by the order the files arrived in, and nothing analyzes the model again when the
		// buffer appears (a companion's change only notes its owner). Translate reads such a file as the buffer's bytes when
		// it is the one there (AssimpRecordingIo's Find; a recorded Build:File input), as it did before.
		const FString fieldPath = FString::Format("buffers.{}.uri", i);
		const FString uri = DecodeJsonString(buffer.uri, In, fieldPath, Out);
		if (uri.View().StartsWith<ESearchCase::IgnoreCaseAscii>("data:"))
		{
			continue;   // embedded bytes, no file
		}
		const SGltfUriPaths paths = Resolver.ResolveUri(uri.View(), fieldPath.View(), false, Out);
		if (paths.Picked && isUnclaimed(*paths.Picked))
		{
			addCompanion(*paths.Picked);
		}
		addOther(paths);
	}

	// The embedded images a built material uses (decision 45): flagged Embedded, so GetGltfBuilds names a Texture build for
	// each and the Translate step writes its value `Image:<label>` (TranslateGltf: the same GltfUsedImages). Any other
	// embedded image keeps its entry with no flag and no build.
	for (const SGltfUsedImage& used : GltfUsedImages(Data, assimpOrder))
	{
		if (used.Image < Data.images_count && bImageEmbedded[used.Image] && imageEntries[used.Image]
			&& Out.SubEntries[*imageEntries[used.Image]].Label == used.Label)
		{
			Out.SubEntries[*imageEntries[used.Image]].Flags |= ERecordFlags::Embedded;
		}
	}

	// What the model imports (its Model builder's import table, decision 21), so loading it pins them before its Finalize
	// (the closure walk, §8.5 step 1): mesh:#flat, then each material Assimp imports in Assimp's order (the glTF material's
	// label: one whose label collides has no entry, and Translate refuses the file), then the default it appends. Hard
	// edges from the record to its own sub-entries (an importer declaration, §11.2); a material its meta remaps is the
	// Remap target's instead (ApplySubAssetOverrides), a NoBuild one none (Assimp does not import it, decision 10).
	if (bFlatMesh)
	{
		importers::AddOwnSubAssetEdge(Out, In.FileMountPath, FlatMeshLabel, FString("meshes"));
	}
	for (const uint32 gltfIndex : assimpOrder)
	{
		if (gltfIndex < materialLabels.size() && !materialLabels[gltfIndex].IsEmpty())
		{
			importers::AddOwnSubAssetEdge(
				Out, In.FileMountPath, materialLabels[gltfIndex], FString::Format("materials.{}", gltfIndex));
		}
	}
	if (bDefaultMaterial)
	{
		importers::AddOwnSubAssetEdge(Out, In.FileMountPath, DefaultMaterialLabel, FString("materials"));
	}

	Out.Tags.push_back({ "MeshCount", STagValue::FromInt64(static_cast<int64>(Data.meshes_count)) });
	Out.Tags.push_back({ "MaterialCount", STagValue::FromInt64(static_cast<int64>(Data.materials_count)) });
	Out.Tags.push_back({ "ImageCount", STagValue::FromInt64(static_cast<int64>(Data.images_count)) });
	Out.Tags.push_back({ "VertexCount", STagValue::FromInt64(vertices) });
	Out.Tags.push_back({ "TriangleCount", STagValue::FromInt64(triangles) });
}

void GetGltfBuilds (const SAnalyzeResult& Analysis, std::vector<SBuildRequest>& Out)
{
	Out.push_back(SBuildRequest { ModelBuilderName, 0u });
	for (const SSubEntryDecl& sub : Analysis.SubEntries)
	{
		if (sub.Label.View() == FStringView(FlatMeshLabel))
		{
			Out.push_back(SBuildRequest { MeshBuilderName, sub.SubId });
		}
		else if (sub.Label.View().StartsWith("material:") && !HasAnyFlags(sub.Flags, ERecordFlags::NoBuild))
		{
			Out.push_back(SBuildRequest { MaterialBuilderName, sub.SubId });
		}
		else if (sub.Label.View().StartsWith("image:") && HasAnyFlags(sub.Flags, ERecordFlags::Embedded))
		{
			Out.push_back(SBuildRequest { TextureBuilderName, sub.SubId });
		}
	}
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
	const cgltf_scene* const scene =
		Data.scene != nullptr ? Data.scene : (Data.scenes_count > 0u ? &Data.scenes[0] : nullptr);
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
		SDiagnostic diagnostic = MakeFileDiagnostic(
			In, ESeverity::Error,
			FString::Format(
				"the {} '{}' (index {}) has the sub-asset id {:016x} of '{}': it gets no sub-entry (rename one of them)",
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
