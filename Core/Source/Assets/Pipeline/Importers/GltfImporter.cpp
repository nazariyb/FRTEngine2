#include "Assets/Pipeline/Importers/ImporterUtils.h"

#include <algorithm>
#include <span>
#include <unordered_set>
#include <vector>

#include <cgltf.h>

#include "Assets/Pipeline/GltfParse.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Platform/FileSystem.h"
#include "Reflect/TypeRegistry.h"
#include "Text/Uri.h"


namespace frt::assets::importers
{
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
	const int64 elements = Primitive.indices != nullptr ? static_cast<int64>(Primitive.indices->count) : counts.Vertices;
	switch (Primitive.type)
	{
	case cgltf_primitive_type_triangles:      counts.Triangles = elements / 3; break;
	case cgltf_primitive_type_triangle_strip:
	case cgltf_primitive_type_triangle_fan:   counts.Triangles = elements >= 3 ? elements - 2 : 0; break;
	default:                                  break;
	}
	return counts;
}

// The JSON string Text decoded (GltfLabels.h's DecodeGltfJsonString), with a warning on the file when it read an unpaired
// surrogate as U+FFFD.
FString DecodeJsonString (const char* Text, const SAnalyzeInput& In, FStringView FieldPath, SAnalyzeResult& Out)
{
	bool bReplaced = false;
	FString decoded = DecodeGltfJsonString(Text, bReplaced);
	if (bReplaced)
	{
		SDiagnostic diagnostic = MakeFileDiagnostic(In, ESeverity::Warning,
			FString::Format("the string '{}' holds an unpaired UTF-16 surrogate escape: read as U+FFFD", decoded));
		diagnostic.FieldPath = FString(FieldPath);
		Out.Diagnostics.push_back(std::move(diagnostic));
	}
	return decoded;
}

bool FileExists (const std::filesystem::path& Path)
{
	const std::optional<platform::SFileStat> stat = platform::Stat(Path);
	return stat.has_value() && !stat->bDirectory;
}

/**
 * The mount path a buffer or image URI names, resolved as CAssimpWideIOSystem opens it (Translate reads the same
 * file): the name as written when it names a file beside the model, else its URI escapes decoded when that names
 * one ("Brick%20Wall.png"). When neither exists the decoded form is recorded (a glTF URI is escaped by
 * definition), so the edge waits for the file the exporter meant. `data:` URIs are embedded bytes, no file;
 * anything else that is not a path relative to the model's folder is a warning and no edge.
 */
std::optional<FString> ResolveUri (const SAnalyzeInput& In, FStringView Uri, FStringView FieldPath, SAnalyzeResult& Out)
{
	if (Uri.StartsWith<ESearchCase::IgnoreCaseAscii>("data:"))
	{
		return std::nullopt;
	}
	const auto warn = [&] (FStringView Reference, EReferenceProblem Problem)
	{
		SDiagnostic diagnostic = MakeFileDiagnostic(In, ESeverity::Warning,
			FString::Format("the URI '{}' is not recorded: {}", Reference, DescribeReferenceProblem(Problem)));
		diagnostic.FieldPath = FString(FieldPath);
		Out.Diagnostics.push_back(std::move(diagnostic));
	};

	const std::filesystem::path folder = In.Path.parent_path();
	EReferenceProblem problem = EReferenceProblem::None;
	std::optional<FString> asWritten = ResolveRelativeReference(In.FileMountPath, Uri, &problem);
	if (asWritten && FileExists(folder / Uri.ToPath()))
	{
		return asWritten;
	}
	const std::optional<FString> decoded = text::DecodeUriEscapes(Uri);
	if (!decoded)
	{
		if (!asWritten)
		{
			warn(Uri, problem);
		}
		return asWritten;
	}
	std::optional<FString> decodedPath = ResolveRelativeReference(In.FileMountPath, *decoded, &problem);
	if (!decodedPath)
	{
		if (asWritten)
		{
			return asWritten;
		}
		warn(Uri, problem);
		return std::nullopt;
	}
	return decodedPath;
}

void AddPathEdge (SAnalyzeResult& Out, uint64 FromSub, FString TargetPath, FString FieldPath)
{
	SEdgeDecl& edge = Out.Edges.emplace_back();
	edge.FromSub = FromSub;
	edge.TargetPath = std::move(TargetPath);
	edge.Flags = EDepFlags::Build | EDepFlags::Path | EDepFlags::Declared;
	edge.FieldPath = std::move(FieldPath);
}

/**
 * Model.Gltf (§7.11, Analyze in M3): the JSON only, through vendored cgltf in parse-only mode - a .gltf whole
 * (hashed in the same read), a .glb's JSON chunk alone. First, for every glTF, the two sub-entries of what the
 * Translate step builds (M9a decisions 9, 10; labels from GltfLabels.h): mesh:#flat (frt.Mesh), the one flattened mesh
 * under Hierarchy: Flatten, and material:#default (frt.Material), the default material Assimp appends after the
 * imported ones - declared before the glTF-native entries, so a glTF mesh named "#flat" or material named "#default"
 * gets the collision error, never the reserved label. Then glTF-native facts, never Assimp's post-processed ones
 * (no split meshes): sub-entries mesh: (frt.Mesh, with VertexCount and TriangleCount), material: (frt.Material) and
 * image: (frt.Texture); on the record MeshCount, MaterialCount, ImageCount and the vertex and triangle counts -
 * vertices summed over distinct POSITION accessors, triangles over primitives.
 * An external image URI whose file an importer claims is a Build | Path | Declared edge from the image's sub-entry
 * to that file's Texture record. A file with no record of its own - every buffer, and an image no available
 * importer claims (.ktx2, .webp, .dds) - is a Companion only, never an edge: the store gives a companion FILES row
 * no record (§5.2), so a path edge to it would name nothing, and the record names it through Companions. The
 * `<stem>_mat<N>.frtmat.yml` files beside a model follow Assimp's material index and are not linked here.
 */
class CGltfImporter final : public IAssetImporter
{
public:
	const SImporterDesc& GetInfo () const noexcept override
	{
		static const SImporterDesc* const desc = FindImporter("Model.Gltf");
		return *desc;
	}

	bool Analyze (const SAnalyzeInput& In, const SResolvedSettings& /*Settings*/, SAnalyzeResult& Out) const override
	{
		std::vector<uint8> json;
		FString error;
		if (GetMountPathLeaf(In.FileMountPath).EndsWith<ESearchCase::IgnoreCase>(".glb"))
		{
			std::optional<std::vector<uint8>> chunk = ReadGlbJsonChunk(In.Path, &error);
			if (!chunk)
			{
				Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, FString::Format("cannot read the GLB's JSON chunk: {}", error)));
				return false;
			}
			json = std::move(*chunk);
		}
		else
		{
			// A .gltf is its JSON: capped as a .glb's JSON chunk is (cgltf's token array grows with it).
			std::optional<std::vector<uint8>> bytes = ReadWholeFileHashed(In, Out, MaxGlbJsonChunkBytes);
			if (!bytes)
			{
				return false;
			}
			json = std::move(*bytes);
			// A binary glTF under another extension: take its JSON chunk from what was read.
			if (json.size() >= GlbHeaderBytes && json[0] == 'g' && json[1] == 'l' && json[2] == 'T' && json[3] == 'F')
			{
				const std::optional<SGlbJsonChunk> chunk = ParseGlbHeader(json, json.size(), &error);
				if (!chunk || chunk->Offset + chunk->Length > json.size())
				{
					Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, FString::Format("not a valid GLB file: {}", error)));
					return false;
				}
				json = std::vector<uint8>(json.begin() + static_cast<ptrdiff_t>(chunk->Offset),
					json.begin() + static_cast<ptrdiff_t>(chunk->Offset + chunk->Length));
			}
		}

		const TGltfDataPtr document = ParseGltfJson(json, &error);
		if (!document)
		{
			Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, FString::Format("cgltf cannot parse the document: {}", error)));
			return false;
		}
		cgltf_data& data = *document;
		CLabelMaker labels(In, Out);
		// The declaration order - the reserved labels, the meshes', the materials', then the images' - decides which label of
		// a SubId is declared; GltfMaterialLabels (GltfLabels.cpp) replays it up to the materials', so change both together.
		// What Translate builds (decisions 9, 10), first, for every glTF.
		(void)labels.AddReserved(FlatMeshLabel, reflect::core_types::Get().Mesh);
		(void)labels.AddReserved(DefaultMaterialLabel, reflect::core_types::Get().Material);

		// Vertices are counted once per distinct POSITION accessor (a vertex buffer drawn by several primitives,
		// or shared by two meshes, is one set of vertices); triangles per primitive, as they are drawn.
		int64 vertices = 0;
		int64 triangles = 0;
		std::unordered_set<const cgltf_accessor*> fileAccessors;
		std::unordered_set<const cgltf_accessor*> meshAccessors;
		for (cgltf_size i = 0u; i < data.meshes_count; ++i)
		{
			const cgltf_mesh& mesh = data.meshes[i];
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
			const FString name = DecodeJsonString(data.meshes[i].name, In, FString::Format("meshes.{}.name", i), Out);
			if (SSubEntryDecl* sub = labels.Add("mesh", name, i, reflect::core_types::Get().Mesh))
			{
				sub->Tags.push_back({ "VertexCount", STagValue::FromInt64(meshCounts.Vertices) });
				sub->Tags.push_back({ "TriangleCount", STagValue::FromInt64(meshCounts.Triangles) });
			}
		}
		for (cgltf_size i = 0u; i < data.materials_count; ++i)
		{
			const FString name = DecodeJsonString(data.materials[i].name, In, FString::Format("materials.{}.name", i), Out);
			(void)labels.Add("material", name, i, reflect::core_types::Get().Material);
		}
		const auto addCompanion = [&] (const FString& Target)
		{
			if (std::find(Out.Companions.begin(), Out.Companions.end(), Target) == Out.Companions.end())
			{
				Out.Companions.push_back(Target);
			}
		};
		for (cgltf_size i = 0u; i < data.images_count; ++i)
		{
			cgltf_image& image = data.images[i];
			const FString name = DecodeJsonString(image.name, In, FString::Format("images.{}.name", i), Out);
			const SSubEntryDecl* sub = labels.Add("image", name, i, reflect::core_types::Get().Texture);
			if (image.uri == nullptr || image.buffer_view != nullptr)
			{
				continue;   // embedded in a buffer
			}
			const FString fieldPath = FString::Format("images.{}.uri", i);
			if (std::optional<FString> target = ResolveUri(In, DecodeJsonString(image.uri, In, fieldPath, Out), fieldPath, Out))
			{
				// An image no available importer claims (.ktx2, .webp, .dds through extensions) has no record of
				// its own: it is the model's companion, like a buffer, rather than an Unclaimed file.
				if (FindImporterForFile(GetMountPathLeaf(*target)) == nullptr)
				{
					addCompanion(*target);
				}
				else
				{
					AddPathEdge(Out, sub != nullptr ? sub->SubId : 0u, std::move(*target), fieldPath);
				}
			}
		}
		for (cgltf_size i = 0u; i < data.buffers_count; ++i)
		{
			cgltf_buffer& buffer = data.buffers[i];
			if (buffer.uri == nullptr)
			{
				continue;   // a GLB's BIN chunk
			}
			const FString fieldPath = FString::Format("buffers.{}.uri", i);
			if (std::optional<FString> target = ResolveUri(In, DecodeJsonString(buffer.uri, In, fieldPath, Out), fieldPath, Out))
			{
				addCompanion(*target);
			}
		}

		Out.Tags.push_back({ "MeshCount", STagValue::FromInt64(static_cast<int64>(data.meshes_count)) });
		Out.Tags.push_back({ "MaterialCount", STagValue::FromInt64(static_cast<int64>(data.materials_count)) });
		Out.Tags.push_back({ "ImageCount", STagValue::FromInt64(static_cast<int64>(data.images_count)) });
		Out.Tags.push_back({ "VertexCount", STagValue::FromInt64(vertices) });
		Out.Tags.push_back({ "TriangleCount", STagValue::FromInt64(triangles) });
		return true;
	}
};
}

const IAssetImporter& GetGltfImporter () noexcept
{
	static const CGltfImporter importer;
	return importer;
}
}
