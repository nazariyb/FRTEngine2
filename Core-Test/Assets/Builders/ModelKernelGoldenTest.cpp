// The model kernel's golden (Assets/Pipeline/Builders/ModelKernel.h, Assets/Types/MeshDerived.h; AssetManager-Design §7.7,
// §14.3 "pure kernel first"; M9a decision 19; piece K9a). Invariant: Core-Test/Assets/Golden/MeshKernel-Demo.txt holds what
// the runtime made of the Demo template's meshes before the model kernel existed, and the kernel reproduces every line, in
// every configuration, Release included (packaged Release imports through the kernel until R9b's switch, and MSVC 14.38 has
// miscompiled Release code before):
// - per committed Demo glTF (every file of Demo's own mounts the Model.Gltf importer claims, in mount path order), loaded
//   through SRenderModel::LoadFromFile (Assimp, then ConvertModel, and each material's default from ConvertMaterial) with a
//   detached material library and no texture override, and its derived data through ComputeMeshDerived: "<mount path>
//   vertices <n> indices <m> sections <s> materials <k> " and the mesh-contents line (Assets/Types/MeshContentsLine.h: the
//   vertex, index and RT streams' bytes, the sections and the derived bounds, areas and centroids, each a BLAKE3-160); then
//   per Assimp material "<mount path> material <N> gltf <Order[N]> default <h>", the glTF material Assimp's index N is
//   (GltfAssimpMaterialOrder; "default" for the material Assimp appends) and the XXH3-64 of the default ImportMaterial(N)
//   gave, as the material-use recorder formats it (texture strings relative to the model's folder; the recorder is dev-only,
//   so the test formats that text itself in every configuration - Release checks the 18 fields too - and, where the
//   recorder is built, holds its text equal to the recorder's for every material); or "<mount path> failed <reason>" for a
//   file today's code cannot import (decision 62; none: all six import);
// - per distinct procedural mesh the templates build (Demo's BuildWorld, Demo's portal quad, Blank's shapes), through its
//   generator, SRenderModel::FromMesh and ComputeMeshDerived: "transient <generator call> " and the mesh-contents line;
// - where the GPU scene is built (dev builds with the renderer), the model and transient lines through EnsureModel's CPU part
//   (ComputeModelGpuInputsForTest), so what the GPU scene uploads is the kernel's.
// The golden is a frozen record of the runtime before the kernel, written once, in Development, by this test's update mode at
// K9a's second commit from SRenderModel::LoadFromFile and EnsureModel's CPU part as they were (Debug reproduced every line).
// Since the next commit both are the kernel, so nothing can write the record again without checking the kernel against its own
// output: FRT_UPDATE_GOLDENS=1 fails here and writes nothing, and the lines are still compared. The reader is strict (header,
// the shape of every line, mount path order, the materials of each model in index order, the models exactly Demo's committed
// glTFs, the transients exactly the templates' calls). Each LoadFromFile counts one Assimp import (NoteModelImport). The
// models are read in place, read-only.
// From K9b (decision 18) LoadFromFile imports through the one import function, ImportGltfScene, and the one I/O system; each
// model line is also made by the route that outlives LoadFromFile (R9b deletes it): ImportGltfScene over the test's own
// platform:: file source, ConvertModel and ComputeMeshDerived, one counted import, and it equals the golden's line too.
// TheAssimpMaterialOrderMatchesAssimp holds the golden's "gltf <Order[N]>" to Assimp itself (decision 10): on all six Demo
// glTFs, ImportMaterial(N)'s base colour, metallic and roughness factors and its base-colour, normal and metallic-roughness
// texture URIs are glTF material Order[N]'s (GltfAssimpMaterialOrder over cgltf's parse), read from the JSON by Core's own
// JSON reader (Core-Test does not see cgltf's header); Sponza's 25 materials differ in those facts and its order is not the
// document's, so a wrong order fails.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <optional>
#include <set>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

#include "TestCommon.h"

#include "Assets/Discovery/Mounts.h"
#include "Assets/Pipeline/GltfParse.h"
#include "Assets/Pipeline/Builders/ModelKernel.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssimpRecordingIo.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Pipeline/Importers/GltfTranslate.h"
#include "Assets/Types/MeshContentsLine.h"
#include "Assets/Types/MeshDerived.h"
#include "Assets/Types/MeshTypes.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "EnginePaths.h"
#include "Graphics/GeometryScript.h"
#include "Graphics/Mesh.h"
#include "Graphics/MeshGeneration.h"
#include "Graphics/Model.h"
#include "Enum.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/MaterialFields.h"
#include "Graphics/Render/MaterialLibrary.h"
#include "Graphics/Render/MaterialUseRecorder.h"
#include "Graphics/SColor.h"
#include "Hash/StableHash.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/CanonicalEmitter.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeJson.h"
#include "Text/Uri.h"

#if !defined(FRT_HEADLESS)
#include "Graphics/Render/Scene/GpuScene.h"
#endif

using namespace frt;
using namespace frt::assets;


namespace
{
constexpr FStringLiteral GoldenHeader = "# FRT mesh kernel golden v1";
constexpr FStringLiteral TransientWord = "transient";

// The tokens after a model line's mount path ("vertices <n> indices <m> sections <s> materials <k>", then the mesh-contents
// line), after a material line's ("material <N> gltf <g> default <h>"), and after a transient line's call.
constexpr uint32 ModelTokens = 8u + MeshContentsTokens;
constexpr uint32 MaterialTokens = 6u;

enum class ELineKind : uint8
{
	Model,
	Material,
	Failed,
	Transient,
};

// One golden line's kind, key (a model's mount path, or a transient's call) and text.
struct SGoldenLine
{
	ELineKind Kind = ELineKind::Model;
	FString Key;
	uint32 MaterialIndex = 0u;
	uint32 Number = 0u;   // its line in the file
	FString Text;
};

struct SModelFile
{
	FString MountPath;
	std::filesystem::path File;
};

// A procedural mesh of the templates: its generator call, as the golden names it, and the call itself.
struct STransientCall
{
	FString Call;
	std::function<graphics::SMesh ()> Make;
};

std::filesystem::path GetGoldenPath ()
{
	return paths::GetEngineDir() / "Core-Test" / "Assets" / "Golden" / "MeshKernel-Demo.txt";
}

CMountTable ResolveDemoMounts ()
{
	return CMountTable::Resolve(paths::GetEngineContentDir(), paths::GetEngineConfigPath().parent_path(),
		paths::GetEngineDir() / "Templates" / "Demo", nullptr);
}

// Every file of the Demo template's own mounts the Model.Gltf importer claims, sorted by mount path.
std::vector<SModelFile> FindDemoModels (const CMountTable& Mounts)
{
	std::vector<SModelFile> models;
	for (const SMount& mount : Mounts.GetMounts())
	{
		if (mount.Kind == EMountKind::Engine)
		{
			continue;
		}
		std::error_code ec;
		for (std::filesystem::recursive_directory_iterator it(mount.ContentDir, ec), end; !ec && it != end; it.increment(ec))
		{
			if (!it->is_regular_file(ec))
			{
				continue;
			}
			const FString name = FString::FromPath(it->path().filename());
			const SImporterDesc* importer = FindImporterForFile(name.View());
			if (importer == nullptr || importer->Name != FStringView("Model.Gltf"))
			{
				continue;
			}
			const std::filesystem::path& file = it->path();
			const std::optional<FString> mountPath = Mounts.ToMountPath(file);
			EXPECT_TRUE(mountPath.has_value()) << FString::FromPath(file).CStr() << " has no mount path";
			if (mountPath)
			{
				models.push_back(SModelFile { *mountPath, file });
			}
		}
		EXPECT_FALSE(ec) << FString::FromPath(mount.ContentDir).CStr() << ": " << ec.message();
	}
	std::sort(models.begin(), models.end(), [] (const SModelFile& A, const SModelFile& B) { return A.MountPath < B.MountPath; });
	return models;
}

// The generator calls of the templates' procedural meshes, each distinct call once, in the order the templates first make
// them: Demo's BuildWorld (Templates/Demo/Source/DemoGame.cpp: the floor, the pillar, the mirror, the cube, the sphere and
// light 1, the ceiling), Demo's portal quad (WorldExtraction's BuildPortalQuad with Portal1's edges and normal), then Blank's
// shapes (Templates/Blank/Content/Data/BlankShapes.frt's rows through BlankGame.cpp's GenerateMesh: Cube, which is Demo's
// cube call, Floor, Light, Sphere). A call is named as Core names it for the golden and the smoke alike
// (Assets/Types/MeshContentsLine.h: FormatCubeCall and the others): its generator and its arguments' values, with no space.
std::vector<STransientCall> GetTransientCalls ()
{
	using namespace graphics;
	const auto grid = [] (float Width, float Depth, uint32 CellsWide, uint32 CellsDeep)
	{
		return STransientCall { FormatGridCall(Width, Depth, CellsWide, CellsDeep),
			[=] { return mesh::GenerateGrid(Width, Depth, CellsWide, CellsDeep); } };
	};
	const auto cube = [] (const Vector3f& Extent, uint32 Subdivisions)
	{
		return STransientCall { FormatCubeCall(Extent, Subdivisions), [=] { return mesh::GenerateCube(Extent, Subdivisions); } };
	};
	const auto sphere = [] (float Radius, uint32 Slices, uint32 Stacks)
	{
		return STransientCall { FormatSphereCall(Radius, Slices, Stacks), [=] { return mesh::GenerateSphere(Radius, Slices, Stacks); } };
	};
	const auto quad = [] (float Width, float Depth)
	{
		return STransientCall { FormatQuadCall(Width, Depth), [=] { return mesh::GenerateQuad(Width, Depth); } };
	};
	const auto script = [] (const SGeometryScript& Script)
	{
		return STransientCall { FormatScriptCall(Script), [=] { return mesh::BuildFromScript(Script); } };
	};
	const auto portal = [] (const Vector3f& Edge1, const Vector3f& Edge2, const Vector3f& Normal)
	{
		return STransientCall { FormatPortalQuadCall(Edge1, Edge2, Normal), [=] { return mesh::BuildPortalQuad(Edge1, Edge2, Normal); } };
	};

	// DemoGame::BuildWorld's ceiling script.
	SGeometryScript ceiling;
	ceiling.Ops.Add({ SGeometryScript::EShape::Rect, SGeometryScript::EMergeOp::AddBase, Vector2f(0.f, 0.f), Vector2f(5.1f, 3.f) });
	ceiling.Ops.Add({ SGeometryScript::EShape::Rect, SGeometryScript::EMergeOp::Cut, Vector2f(-1.5f, 0.f), Vector2f(0.5f, 0.8f) });

	std::vector<STransientCall> calls = {
		// Demo's BuildWorld.
		grid(10.f, 10.f, 16u, 16u),
		cube(Vector3f(.65f, 1.8f, .65f), 1u),
		quad(3.f, 3.f),
		cube(Vector3f(1.f), 1u),
		sphere(.3f, 30u, 30u),        // the sphere, and light 1
		script(ceiling),
		// Demo's portal quad: Portal1's edges and normal.
		portal(Vector3f(0.75f, 0, 0), Vector3f(0, 0.8f, 0), Vector3f(0, 0, -1)),
		// Blank's shapes.
		cube(Vector3f(1.f, 1.f, 1.f), 1u),   // Cube
		grid(12.f, 12.f, 16u, 16u),          // Floor
		sphere(0.2f, 24u, 24u),              // Light
		sphere(0.6f, 32u, 32u),              // Sphere
	};
	std::vector<STransientCall> distinct;
	for (STransientCall& call : calls)
	{
		if (std::none_of(distinct.begin(), distinct.end(), [&] (const STransientCall& Other) { return Other.Call == call.Call; }))
		{
			distinct.push_back(std::move(call));
		}
	}
	return distinct;
}

std::span<const uint8> AsBytes (const void* Data, size_t Size)
{
	return std::span<const uint8>(static_cast<const uint8*>(Data), Size);
}

// Model's sections as the kernel's section records (the derived fields still zero).
std::vector<graphics::SMeshSection> ToMeshSections (const graphics::SRenderModel& Model)
{
	std::vector<graphics::SMeshSection> sections(Model.Sections.Count());
	for (uint32 s = 0u; s < Model.Sections.Count(); ++s)
	{
		const graphics::SRenderSection& from = Model.Sections[s];
		graphics::SMeshSection& to = sections[s];
		to.IndexOffset = from.IndexOffset;
		to.IndexCount = from.IndexCount;
		to.VertexOffset = from.VertexOffset;
		to.VertexCount = from.VertexCount;
		to.MaterialIndex = from.MaterialIndex;
	}
	return sections;
}

FString FormatContents (const graphics::SRenderModel& Model, std::span<const uint8> RtVertices, std::span<const graphics::SMeshSection> Sections,
	const DirectX::XMFLOAT3& BoundsMin, const DirectX::XMFLOAT3& BoundsMax)
{
	SMeshContents contents;
	contents.Vertices = AsBytes(Model.Vertices.GetData(), static_cast<size_t>(Model.Vertices.Count()) * SVertexBytes);
	contents.Indices = AsBytes(Model.Indices.GetData(), static_cast<size_t>(Model.Indices.Count()) * sizeof(uint32));
	contents.RtVertices = RtVertices;
	contents.Sections = Sections;
	contents.BoundsMin = BoundsMin;
	contents.BoundsMax = BoundsMax;
	return FormatMeshContentsLine(contents);
}

// A model's (or a transient mesh's) mesh-contents line, its derived data through the kernel (ComputeMeshDerived).
FString ContentsThroughKernel (const graphics::SRenderModel& Model)
{
	std::vector<graphics::SMeshSection> sections = ToMeshSections(Model);
	SMeshDerived derived;
	ComputeMeshDerived(std::span<const graphics::SVertex>(Model.Vertices.GetData(), Model.Vertices.Count()),
		std::span<const uint32>(Model.Indices.GetData(), Model.Indices.Count()), sections, derived);
	return FormatContents(Model, derived.RtVertices, sections, derived.BoundsMin, derived.BoundsMax);
}

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
// The same line through EnsureModel's CPU part (ComputeModelGpuInputsForTest), which the GPU scene uploads from.
FString ContentsThroughGpuScene (const graphics::SRenderModel& Model)
{
	graphics::SModelGpuInputs inputs;
	graphics::ComputeModelGpuInputsForTest(Model, inputs);
	std::vector<graphics::SMeshSection> sections = ToMeshSections(Model);
	for (uint32 s = 0u; s < Model.Sections.Count(); ++s)
	{
		sections[s].Area = inputs.SectionArea[s];
		sections[s].Centroid = inputs.SectionCentroid[s];
		sections[s].BoundsMin = inputs.SectionBoundsMin[s];
		sections[s].BoundsMax = inputs.SectionBoundsMax[s];
	}
	return FormatContents(Model, inputs.RtVertices, sections, inputs.BoundsMin, inputs.BoundsMax);
}
#endif

// Assimp's material order of a glTF, through cgltf (GltfAssimpMaterialOrder); nullopt with Error when it does not parse.
std::optional<std::vector<uint32>> ReadMaterialOrder (const std::filesystem::path& File, FString& Error)
{
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(File, &Error);
	if (!bytes)
	{
		return std::nullopt;
	}
	const TGltfDataPtr data = ParseGltfJson(*bytes, &Error);
	if (!data)
	{
		return std::nullopt;
	}
	return GltfAssimpMaterialOrder(*data);
}

// ---- The material-use recorder's text of a default, in every configuration ----
// graphics::FormatMaterialDefault (Graphics/Render/MaterialUseRecorder.cpp: MakeDefaultTree and DefaultFlowRules) written
// again: the 18 authored fields as one canonical flow map, numbers by AppendCanonicalNumber, texture strings double-quoted.
// The recorder is dev-only, and the golden's "default <h>" is checked in Release too (decision 19: packaged Release imported
// its materials through Release-compiled code), so the hash is taken over this text; where the recorder is built,
// LinesThroughKernel holds this text equal to the recorder's for every material, so the copy cannot drift from what the
// golden hashed.

void AddDefaultNumber (reflect::CDataTreeBuilder& Builder, float Value)
{
	FString text;
	reflect::AppendCanonicalNumber(text, Value);
	Builder.Scalar(text.View(), reflect::EScalarStyle::Plain, 0u, 0u);
}

void AddDefaultText (reflect::CDataTreeBuilder& Builder, FStringView Text)
{
	Builder.Scalar(Text, reflect::EScalarStyle::DoubleQuoted, 0u, 0u);
}

void AddDefaultColor (reflect::CDataTreeBuilder& Builder, const SColor& Color)
{
	Builder.BeginSequence(0u, 0u, reflect::ECollectionStyle::Flow);
	AddDefaultNumber(Builder, Color.R);
	AddDefaultNumber(Builder, Color.G);
	AddDefaultNumber(Builder, Color.B);
	AddDefaultNumber(Builder, Color.A);
	Builder.End();
}

FString FormatRecordedDefault (const graphics::SMaterialFields& M)
{
	reflect::CDataTreeBuilder builder;
	builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Flow);
	builder.Key("albedo", 0u, 0u);
	builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Flow);
	builder.Key("color", 0u, 0u);
	AddDefaultColor(builder, M.DiffuseAlbedo);
	builder.Key("texture", 0u, 0u);
	AddDefaultText(builder, M.BaseColorTexturePath.View());
	builder.End();
	builder.Key("metallic", 0u, 0u);
	AddDefaultNumber(builder, M.Metallic);
	builder.Key("roughness", 0u, 0u);
	AddDefaultNumber(builder, M.Roughness);
	builder.Key("emissive", 0u, 0u);
	builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Flow);
	builder.Key("color", 0u, 0u);
	AddDefaultColor(builder, M.Emissive);
	builder.Key("intensity", 0u, 0u);
	AddDefaultNumber(builder, M.EmissiveIntensity);
	builder.Key("texture", 0u, 0u);
	AddDefaultText(builder, M.EmissiveTexturePath.View());
	builder.End();
	builder.Key("metallicRoughnessTexture", 0u, 0u);
	AddDefaultText(builder, M.MetallicRoughnessTexturePath.View());
	builder.Key("normal", 0u, 0u);
	builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Flow);
	builder.Key("texture", 0u, 0u);
	AddDefaultText(builder, M.NormalTexturePath.View());
	builder.Key("scale", 0u, 0u);
	AddDefaultNumber(builder, M.NormalScale);
	builder.End();
	builder.Key("occlusion", 0u, 0u);
	builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Flow);
	builder.Key("texture", 0u, 0u);
	AddDefaultText(builder, M.OcclusionTexturePath.View());
	builder.Key("strength", 0u, 0u);
	AddDefaultNumber(builder, M.OcclusionStrength);
	builder.End();
	builder.Key("alpha", 0u, 0u);
	builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Flow);
	builder.Key("mode", 0u, 0u);
	builder.Scalar(enum_::ToString(M.AlphaMode), reflect::EScalarStyle::Plain, 0u, 0u);
	builder.Key("cutoff", 0u, 0u);
	AddDefaultNumber(builder, M.AlphaCutoff);
	builder.End();
	builder.Key("doubleSided", 0u, 0u);
	builder.Scalar(M.bDoubleSided ? FStringView("true") : FStringView("false"), reflect::EScalarStyle::Plain, 0u, 0u);
	builder.Key("specular", 0u, 0u);
	builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Flow);
	builder.Key("factor", 0u, 0u);
	AddDefaultNumber(builder, M.SpecularFactor);
	builder.Key("ior", 0u, 0u);
	AddDefaultNumber(builder, M.Ior);
	builder.Key("transmission", 0u, 0u);
	AddDefaultNumber(builder, M.Transmission);
	builder.End();
	builder.End();

	reflect::CDataTree tree;
	if (!builder.Finish(tree))
	{
		return FString();
	}
	static constexpr reflect::SEmitRule FlowRules[] = { { .Path = "", .bFlow = true } };
	reflect::SEmitPolicy policy;
	policy.Rules = FlowRules;
	FString text;
	if (!reflect::EmitCanonical(tree, policy, text))
	{
		return FString();
	}
	(void)text.RemoveFromEnd("\n");
	return text;
}

/**
 * A glTF's files read by path through platform:: (the test's file source for the one recording I/O system, as LoadFromFile's
 * until R9b): the root by its path, every other name Assimp opens as a file path.
 */
class CGoldenFileSource final : public IGltfFileSource
{
public:
	explicit CGoldenFileSource (const std::filesystem::path& InFile)
		: File(InFile)
	{}

	std::optional<std::span<const uint8>> ReadRoot () override
	{
		if (!Root)
		{
			Root = platform::ReadFileBytes(File);
		}
		return Root ? std::optional<std::span<const uint8>>(*Root) : std::nullopt;
	}

	std::optional<std::vector<uint8>> Read (FStringView Name) override
	{
		return platform::ReadFileBytes(Name.ToPath());
	}

private:
	std::filesystem::path File;
	std::optional<std::vector<uint8>> Root;
};

// A model's line through the route that outlives LoadFromFile: ImportGltfScene over the test's file source (the settings'
// defaults), ConvertModel and ComputeMeshDerived; OutImports: the imports it counted.
FString ModelLineThroughImport (const SModelFile& Model, uint64& OutImports)
{
	const uint64 importsBefore = GetModelImportsCount();
	const FString name = FString::FromPath(Model.File);
	CGoldenFileSource files(Model.File);
	CAssimpRecordingIo io(files, name.View());
	CGltfScene scene;
	FString error;
	const bool bImported = ImportGltfScene(io.GetIoSystem(), name.View(), SModelSettingsEcho {}, scene, error);
	OutImports = GetModelImportsCount() - importsBefore;
	if (!bImported)
	{
		return FString::Format("{} failed {}", Model.MountPath, error);
	}
	// Decision 10's checks hold on the file (Translate's), so Assimp's material count is the retrieval order's plus its default.
	const std::optional<std::span<const uint8>> root = files.ReadRoot();
	const TGltfDataPtr document = root ? ParseGltfJson(*root, &error) : TGltfDataPtr();
	if (!document)
	{
		return FString::Format("{} failed {}", Model.MountPath, error);
	}
	const std::vector<uint32> order = GltfAssimpMaterialOrder(*document);
	if (!CheckGltfMaterialOrder(*scene.Get(), *document, order, error))
	{
		return FString::Format("{} failed {}", Model.MountPath, error);
	}
	SModelStreams streams;
	if (!ConvertModel(*scene.Get(), SModelConvertOptions {}, streams, error))
	{
		return FString::Format("{} failed {}", Model.MountPath, error);
	}
	std::vector<graphics::SMeshSection> sections(streams.Sections.size());
	for (size_t s = 0u; s < streams.Sections.size(); ++s)
	{
		const SModelSection& from = streams.Sections[s];
		sections[s] = graphics::SMeshSection { from.IndexOffset, from.IndexCount, from.VertexOffset, from.VertexCount, from.MaterialIndex };
	}
	SMeshDerived derived;
	ComputeMeshDerived(streams.Vertices, streams.Indices, sections, derived);
	SMeshContents contents;
	contents.Vertices = AsBytes(streams.Vertices.data(), streams.Vertices.size() * SVertexBytes);
	contents.Indices = AsBytes(streams.Indices.data(), streams.Indices.size() * sizeof(uint32));
	contents.RtVertices = derived.RtVertices;
	contents.Sections = sections;
	contents.BoundsMin = derived.BoundsMin;
	contents.BoundsMax = derived.BoundsMax;
	return FString::Format("{} vertices {} indices {} sections {} materials {} {}", Model.MountPath, streams.Vertices.size(), streams.Indices.size(),
		streams.Sections.size(), order.size() + 1u, FormatMeshContentsLine(contents));
}

// What one model's lines are made of now: its golden lines (the model line and one line per Assimp material, or its failed
// line), and, in dev builds with the renderer, its model line through the GPU scene's seam as well.
struct SModelLines
{
	std::vector<FString> Lines;
	FString ModelLineThroughGpuScene;
	uint64 Imports = 0u;   // the Assimp imports LoadFromFile counted (NoteModelImport)
};

// A model's golden lines through the kernel: LoadFromFile (Assimp, then ConvertModel, and each material's default from
// ConvertMaterial and the runtime's texture probe), then ComputeMeshDerived. A material line's default hash is over the
// recorder's text (FormatRecordedDefault; the recorder's own where it is built, which must be the same text).
SModelLines LinesThroughKernel (const SModelFile& Model)
{
	SModelLines out;
	FString error;
	const std::optional<std::vector<uint32>> order = ReadMaterialOrder(Model.File, error);
	if (!order)
	{
		out.Lines.push_back(FString::Format("{} failed {}", Model.MountPath, error));
		return out;
	}
	// Detached: each material is a transient of its default (ImportMaterial's), read from no file and written to none.
	graphics::CMaterialLibrary library;
	const uint64 importsBefore = GetModelImportsCount();
	const graphics::SRenderModel model = graphics::SRenderModel::LoadFromFile(Model.File, {}, library);
	out.Imports = GetModelImportsCount() - importsBefore;
	if (model.Vertices.IsEmpty() && model.Sections.IsEmpty() && model.Materials.IsEmpty())
	{
		out.Lines.push_back(FString::Format("{} failed today's import gives an empty model", Model.MountPath));
		return out;
	}
	const FString counts = FString::Format("{} vertices {} indices {} sections {} materials {}", Model.MountPath, model.Vertices.Count(),
		model.Indices.Count(), model.Sections.Count(), model.Materials.Count());
	out.Lines.push_back(FString::Format("{} {}", counts, ContentsThroughKernel(model)));
#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
	out.ModelLineThroughGpuScene = FString::Format("{} {}", counts, ContentsThroughGpuScene(model));
#endif
	for (uint32 n = 0u; n < model.Materials.Count(); ++n)
	{
		const FString gltf = n < order->size() ? FString::Format("{}", (*order)[n]) : FString(n == order->size() ? "default" : "none");
		const FString text = FormatRecordedDefault(graphics::ToMaterialFields(*model.Materials[n]));
		EXPECT_FALSE(text.IsEmpty()) << Model.MountPath.CStr() << " material " << n << ": the default's text was refused";
#if FRT_WITH_DEV_TOOLS
		EXPECT_EQ(text, graphics::FormatMaterialDefault(*model.Materials[n])) << Model.MountPath.CStr() << " material " << n
			<< ": the test's copy of the recorder's text (FormatRecordedDefault) differs from the recorder's own";
#endif
		out.Lines.push_back(FString::Format("{} material {} gltf {} default {:016x}", Model.MountPath, n, gltf, hash::Xxh3_64(text.View())));
	}
	return out;
}

// A transient mesh's golden line through its generator, FromMesh and the kernel; and through the GPU scene's seam where
// there is one (dev builds with the renderer; empty elsewhere).
std::pair<FString, FString> TransientLinesThroughKernel (const STransientCall& Call)
{
	const graphics::SRenderModel model = graphics::SRenderModel::FromMesh(Call.Make());
	std::pair<FString, FString> lines;
	lines.first = FString::Format("{} {} {}", TransientWord, Call.Call, ContentsThroughKernel(model));
#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
	lines.second = FString::Format("{} {} {}", TransientWord, Call.Call, ContentsThroughGpuScene(model));
#endif
	return lines;
}

bool IsHash (FStringView Token)
{
	return hash::SContentHash::Parse(Token).has_value();
}

// Whether Tokens[First..] is a mesh-contents line's tokens.
bool IsContents (const std::vector<FStringView>& Tokens, size_t First)
{
	constexpr FStringLiteral words[] = { "vb", "ib", "rt", "sec", "stats" };
	if (Tokens.size() != First + MeshContentsTokens)
	{
		return false;
	}
	for (size_t i = 0u; i < std::size(words); ++i)
	{
		if (Tokens[First + 2u * i] != words[i].View() || !IsHash(Tokens[First + 2u * i + 1u]))
		{
			return false;
		}
	}
	return true;
}

// Reads the golden: its header, comment lines, then the model, material, failed and transient lines, each parsed to its key
// and checked for its shape; models in mount path order, each one's materials after its model line in index order. False
// with Error naming the first bad line.
bool ReadGolden (FStringView Text, std::vector<SGoldenLine>& Out, FString& Error)
{
	Out.clear();
	uint32 number = 0u;
	FString lastModel;
	uint32 nextMaterial = 0u;
	bool bTransients = false;
	for (const FStringView line : Text.Lines())
	{
		++number;
		if (number == 1u)
		{
			if (line != GoldenHeader.View())
			{
				Error = FString::Format("line 1 is not \"{}\"", GoldenHeader);
				return false;
			}
			continue;
		}
		if (line.IsEmpty() || line.StartsWith('#'))
		{
			continue;
		}
		std::vector<FStringView> tokens;
		for (const FStringView token : line.Split(' '))
		{
			tokens.push_back(token);
		}
		SGoldenLine golden;
		golden.Number = number;
		golden.Text = FString(line);
		const auto keyBefore = [&] (size_t Token) { return FString(line.Left(static_cast<uint32>(tokens[Token].GetData() - line.GetData()) - 1u)); };
		if (tokens.size() == 2u + MeshContentsTokens && tokens[0] == TransientWord.View() && IsContents(tokens, 2u))
		{
			golden.Kind = ELineKind::Transient;
			golden.Key = FString(tokens[1]);
			bTransients = true;
			if (std::any_of(Out.begin(), Out.end(), [&] (const SGoldenLine& Other) { return Other.Kind == ELineKind::Transient && Other.Key == golden.Key; }))
			{
				Error = FString::Format("line {}: a second line for transient {}", number, golden.Key);
				return false;
			}
			Out.push_back(std::move(golden));
			continue;
		}
		if (bTransients)
		{
			Error = FString::Format("line {} is no transient line, after the transient lines: {}", number, line);
			return false;
		}
		if (tokens.size() > ModelTokens && IsContents(tokens, tokens.size() - MeshContentsTokens))
		{
			const size_t first = tokens.size() - ModelTokens;
			const bool bShape = tokens[first] == FStringView("vertices") && tokens[first + 1u].ToUInt32().has_value()
				&& tokens[first + 2u] == FStringView("indices") && tokens[first + 3u].ToUInt32().has_value()
				&& tokens[first + 4u] == FStringView("sections") && tokens[first + 5u].ToUInt32().has_value()
				&& tokens[first + 6u] == FStringView("materials") && tokens[first + 7u].ToUInt32().has_value();
			if (bShape)
			{
				golden.Kind = ELineKind::Model;
				golden.Key = keyBefore(first);
				if (!lastModel.IsEmpty() && !(lastModel < golden.Key))
				{
					Error = FString::Format("line {}: {} is not after {} (mount path order)", number, golden.Key, lastModel);
					return false;
				}
				lastModel = golden.Key;
				nextMaterial = 0u;
				Out.push_back(std::move(golden));
				continue;
			}
		}
		if (tokens.size() > MaterialTokens)
		{
			const size_t first = tokens.size() - MaterialTokens;
			const std::optional<uint32> index = tokens[first + 1u].ToUInt32();
			const bool bShape = tokens[first] == FStringView("material") && index.has_value() && tokens[first + 2u] == FStringView("gltf")
				&& (tokens[first + 3u].ToUInt32().has_value() || tokens[first + 3u] == FStringView("default"))
				&& tokens[first + 4u] == FStringView("default") && tokens[first + 5u].Len() == 16u && tokens[first + 5u].ToUInt64(16u).has_value();
			if (bShape)
			{
				golden.Kind = ELineKind::Material;
				golden.Key = keyBefore(first);
				golden.MaterialIndex = *index;
				if (golden.Key != lastModel || *index != nextMaterial)
				{
					Error = FString::Format("line {}: material {} of {} is not the next material of the model line before it ({} #{})", number,
						*index, golden.Key, lastModel, nextMaterial);
					return false;
				}
				++nextMaterial;
				Out.push_back(std::move(golden));
				continue;
			}
		}
		const uint32 failed = line.Find(" failed ");
		if (failed != FStringView::NotFound)
		{
			golden.Kind = ELineKind::Failed;
			golden.Key = FString(line.Left(failed));
			if (!lastModel.IsEmpty() && !(lastModel < golden.Key))
			{
				Error = FString::Format("line {}: {} is not after {} (mount path order)", number, golden.Key, lastModel);
				return false;
			}
			lastModel = golden.Key;
			nextMaterial = 0u;
			Out.push_back(std::move(golden));
			continue;
		}
		Error = FString::Format("line {} is no model, material, failed or transient line: {}", number, line);
		return false;
	}
	if (number == 0u)
	{
		Error = FString("the golden is empty");
		return false;
	}
	return true;
}

std::optional<FString> ReadGoldenText (const std::filesystem::path& File)
{
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(File);
	if (!bytes)
	{
		return std::nullopt;
	}
	const FStringView text(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size()));
	return FString(text).Replace("\r\n", "\n");
}
}


TEST(ModelKernelGoldenTest, EveryDemoModelAndTemplateTransientMeshReproducesItsGoldenLines)
{
	FRT_TEST_MEMORY_POOL();
	const auto start = std::chrono::steady_clock::now();

	// Update mode has nothing to write with: the record's writer was the runtime's code before the kernel, and today's
	// runtime is the kernel this test checks. The lines are compared all the same.
	const bool bUpdate = platform::GetEnvironmentValue("FRT_UPDATE_GOLDENS") == std::optional<FString>(FString("1"));
	EXPECT_FALSE(bUpdate) << "MeshKernel-Demo.txt is a frozen record of the runtime's model import and GPU inputs before the model "
		"kernel existed, written once by K9a's second commit; that code is the kernel now, so FRT_UPDATE_GOLDENS=1 would record the "
		"kernel against itself: nothing is written, and the file is checked as it is";

	const CMountTable mounts = ResolveDemoMounts();
	const std::vector<SModelFile> models = FindDemoModels(mounts);
	ASSERT_FALSE(models.empty()) << "no glTF in " << FString::FromPath(paths::GetEngineDir() / "Templates" / "Demo").CStr();
	const std::vector<STransientCall> transients = GetTransientCalls();

	const std::optional<FString> goldenText = ReadGoldenText(GetGoldenPath());
	ASSERT_TRUE(goldenText.has_value()) << "no golden at " << FString::FromPath(GetGoldenPath()).CStr() << " (a frozen record, committed by K9a)";
	std::vector<SGoldenLine> golden;
	FString error;
	ASSERT_TRUE(ReadGolden(goldenText->View(), golden, error)) << error.CStr();

	// The golden's models are exactly Demo's committed glTFs, and its transients exactly the templates' distinct calls.
	std::vector<FString> goldenModels;
	std::vector<FString> goldenTransients;
	for (const SGoldenLine& line : golden)
	{
		if (line.Kind == ELineKind::Model || line.Kind == ELineKind::Failed)
		{
			goldenModels.push_back(line.Key);
		}
		else if (line.Kind == ELineKind::Transient)
		{
			goldenTransients.push_back(line.Key);
		}
	}
	std::vector<FString> committedModels;
	for (const SModelFile& model : models)
	{
		committedModels.push_back(model.MountPath);
	}
	std::vector<FString> calls;
	for (const STransientCall& call : transients)
	{
		calls.push_back(call.Call);
	}
	EXPECT_EQ(goldenModels, committedModels) << "the golden's models are not Demo's committed glTFs: a removed model's lines go, and "
		"a new model's lines are the kernel's (printed below), each in a commit that says so";
	EXPECT_EQ(goldenTransients, calls) << "the golden's transient meshes are not the templates' generator calls";

	// Every line, made now through the kernel, equals the golden's, in the golden's order (every configuration, every model
	// and transient: well under the brief's 20 s in Debug). Where the GPU scene is built (dev builds with the renderer), the
	// model and transient lines through EnsureModel's CPU part equal them too, so what the GPU scene uploads is the kernel's.
	std::vector<FString> lines;
	std::vector<FString> gpuSceneLines;
	for (const SModelFile& model : models)
	{
		SModelLines made = LinesThroughKernel(model);
		EXPECT_EQ(made.Imports, 1u) << model.MountPath.CStr() << ": LoadFromFile counts its one Assimp import (NoteModelImport)";
		uint64 directImports = 0u;
		const FString direct = ModelLineThroughImport(model, directImports);
		EXPECT_EQ(directImports, 1u) << model.MountPath.CStr() << ": ImportGltfScene counts its one Assimp import";
		EXPECT_EQ(direct, made.Lines.empty() ? FString() : made.Lines.front()) << model.MountPath.CStr()
			<< ": ImportGltfScene, ConvertModel and ComputeMeshDerived give another model line than LoadFromFile";
		gpuSceneLines.push_back(std::move(made.ModelLineThroughGpuScene));
		for (FString& line : made.Lines)
		{
			lines.push_back(std::move(line));
		}
	}
	for (const STransientCall& call : transients)
	{
		std::pair<FString, FString> made = TransientLinesThroughKernel(call);
		lines.push_back(std::move(made.first));
		gpuSceneLines.push_back(std::move(made.second));
	}
	ASSERT_EQ(lines.size(), golden.size()) << "the kernel gives " << lines.size() << " lines, the golden holds " << golden.size();
	uint32 compared = 0u;
	for (size_t i = 0u; i < lines.size(); ++i)
	{
		EXPECT_EQ(lines[i].View(), golden[i].Text.View()) << "MeshKernel-Demo.txt line " << golden[i].Number << " ("
			<< golden[i].Key.CStr() << ") differs from the kernel's";
		++compared;
	}
#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
	size_t next = 0u;
	for (const SGoldenLine& line : golden)
	{
		if (line.Kind == ELineKind::Material)
		{
			continue;
		}
		ASSERT_LT(next, gpuSceneLines.size());
		if (line.Kind == ELineKind::Failed)
		{
			++next;   // no model, so no GPU inputs
			continue;
		}
		EXPECT_EQ(gpuSceneLines[next], line.Text) << "MeshKernel-Demo.txt line " << line.Number << " (" << line.Key.CStr()
			<< ") differs from what the GPU scene's EnsureModel computes";
		++next;
	}
	EXPECT_EQ(next, gpuSceneLines.size());
#endif
	const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	std::printf("[ golden   ] %u lines of %u models and %u transient meshes reproduced in full; %.2f s\n", compared,
		static_cast<uint32>(models.size()), static_cast<uint32>(transients.size()), seconds);
}

namespace
{
// What a glTF material says of the fields ImportMaterial reads first (decision 10's check): its base colour factor, metallic
// and roughness factors (glTF's defaults when absent) and the URIs of its base colour, normal and metallic-roughness
// textures (empty: none), read from the document's JSON by Core's own JSON reader, apart from cgltf, whose parse gives the
// order under test.
struct SGltfMaterialFacts
{
	float BaseColor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	float Metallic = 1.0f;
	float Roughness = 1.0f;
	FString BaseColorUri;
	FString NormalUri;
	FString MetallicRoughnessUri;

	[[nodiscard]] FString Fingerprint () const
	{
		return FString::Format("{} {} {} {} {} {} | {} | {} | {}", BaseColor[0], BaseColor[1], BaseColor[2], BaseColor[3], Metallic, Roughness,
			BaseColorUri, NormalUri, MetallicRoughnessUri);
	}
};

// The image URI a texture info ({ "index": <texture> }) names through textures[index].source; empty without one.
FString TextureUri (const reflect::HDataNode& Root, const reflect::HDataNode& TextureInfo)
{
	const std::optional<int64> texture = TextureInfo.FindChild("index").AsInt64();
	if (!texture)
	{
		return {};
	}
	const std::optional<int64> image = Root.FindChild("textures").GetValue(static_cast<uint32>(*texture)).FindChild("source").AsInt64();
	if (!image)
	{
		return {};
	}
	const std::optional<FStringView> uri = Root.FindChild("images").GetValue(static_cast<uint32>(*image)).FindChild("uri").AsText();
	return uri ? FString(*uri) : FString();
}

std::vector<SGltfMaterialFacts> ReadGltfMaterialFacts (const std::filesystem::path& File, FString& Error)
{
	std::vector<SGltfMaterialFacts> facts;
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(File, &Error);
	if (!bytes)
	{
		return facts;
	}
	reflect::CDataTree tree;
	SDiagnostic diagnostic;
	if (!reflect::ParseJson(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())), tree, &diagnostic))
	{
		Error = FString::Format("{}:{}: {}", diagnostic.Line, diagnostic.Column, diagnostic.Message);
		return facts;
	}
	const reflect::HDataNode root = tree.GetRoot();
	const reflect::HDataNode materials = root.FindChild("materials");
	for (uint32 i = 0u; i < materials.GetCount(); ++i)
	{
		const reflect::HDataNode material = materials.GetValue(i);
		const reflect::HDataNode pbr = material.FindChild("pbrMetallicRoughness");
		SGltfMaterialFacts& fact = facts.emplace_back();
		const reflect::HDataNode factor = pbr.FindChild("baseColorFactor");
		for (uint32 c = 0u; c < 4u && c < factor.GetCount(); ++c)
		{
			fact.BaseColor[c] = static_cast<float>(factor.GetValue(c).AsDouble().value_or(1.0));
		}
		fact.Metallic = static_cast<float>(pbr.FindChild("metallicFactor").AsDouble().value_or(1.0));
		fact.Roughness = static_cast<float>(pbr.FindChild("roughnessFactor").AsDouble().value_or(1.0));
		fact.BaseColorUri = TextureUri(root, pbr.FindChild("baseColorTexture"));
		fact.NormalUri = TextureUri(root, material.FindChild("normalTexture"));
		fact.MetallicRoughnessUri = TextureUri(root, pbr.FindChild("metallicRoughnessTexture"));
	}
	return facts;
}

// Whether a material's texture string (relative to the model's folder) is the glTF's URI: as written, or decoded when only
// the decoded form names a file next to the model (the runtime's probe).
bool IsTextureOfUri (const FString& TexturePath, const FString& Uri)
{
	if (TexturePath == Uri)
	{
		return true;
	}
	const std::optional<FString> decoded = text::DecodeUriEscapes(Uri.View());
	return decoded.has_value() && TexturePath == *decoded;
}
}


TEST(ModelKernelGoldenTest, TheAssimpMaterialOrderMatchesAssimp)
{
	FRT_TEST_MEMORY_POOL();
	const CMountTable mounts = ResolveDemoMounts();
	const std::vector<SModelFile> models = FindDemoModels(mounts);
	ASSERT_EQ(models.size(), 6u) << "the six committed Demo glTFs";

	for (const SModelFile& model : models)
	{
		SCOPED_TRACE(model.MountPath.CStr());
		FString error;
		const std::optional<std::vector<uint32>> order = ReadMaterialOrder(model.File, error);
		ASSERT_TRUE(order.has_value()) << error.CStr();
		const std::vector<SGltfMaterialFacts> facts = ReadGltfMaterialFacts(model.File, error);
		ASSERT_FALSE(facts.empty()) << error.CStr();

		graphics::CMaterialLibrary library;
		const graphics::SRenderModel loaded = graphics::SRenderModel::LoadFromFile(model.File, {}, library);
		ASSERT_EQ(loaded.Materials.Count(), order->size() + 1u) << "Assimp imports the materials its retrieval reaches, then its default";

		// Assimp's material N is glTF material Order[N]: ImportMaterial(N)'s factors and texture URIs are that material's.
		for (uint32 n = 0u; n < order->size(); ++n)
		{
			ASSERT_LT((*order)[n], facts.size());
			const SGltfMaterialFacts& expected = facts[(*order)[n]];
			const graphics::SMaterial& material = *loaded.Materials[n];
			const FString what = FString::Format("Assimp material {} as glTF material {}", n, (*order)[n]);
			EXPECT_FLOAT_EQ(material.DiffuseAlbedo.R, expected.BaseColor[0]) << what.CStr();
			EXPECT_FLOAT_EQ(material.DiffuseAlbedo.G, expected.BaseColor[1]) << what.CStr();
			EXPECT_FLOAT_EQ(material.DiffuseAlbedo.B, expected.BaseColor[2]) << what.CStr();
			EXPECT_FLOAT_EQ(material.DiffuseAlbedo.A, expected.BaseColor[3]) << what.CStr();
			EXPECT_FLOAT_EQ(material.Metallic, expected.Metallic) << what.CStr();
			EXPECT_FLOAT_EQ(material.Roughness, expected.Roughness) << what.CStr();
			EXPECT_TRUE(IsTextureOfUri(material.BaseColorTexturePath, expected.BaseColorUri)) << what.CStr() << ": base colour '"
				<< material.BaseColorTexturePath.CStr() << "', the glTF's '" << expected.BaseColorUri.CStr() << "'";
			EXPECT_TRUE(IsTextureOfUri(material.NormalTexturePath, expected.NormalUri)) << what.CStr() << ": normal '"
				<< material.NormalTexturePath.CStr() << "', the glTF's '" << expected.NormalUri.CStr() << "'";
			EXPECT_TRUE(IsTextureOfUri(material.MetallicRoughnessTexturePath, expected.MetallicRoughnessUri)) << what.CStr()
				<< ": metallic-roughness '" << material.MetallicRoughnessTexturePath.CStr() << "', the glTF's '"
				<< expected.MetallicRoughnessUri.CStr() << "'";
		}

		// Sponza's order is not the document's, and its materials are told apart by these facts alone, so an order that
		// differs from Assimp's (the document's, say) fails above.
		if (model.MountPath.View().EndsWith("/Sponza.gltf"))
		{
			std::set<FString> fingerprints;
			for (const SGltfMaterialFacts& fact : facts)
			{
				fingerprints.insert(fact.Fingerprint());
			}
			EXPECT_EQ(facts.size(), 25u);
			EXPECT_EQ(fingerprints.size(), facts.size()) << "Sponza's 25 materials must differ in the facts compared, or the check is blind";
			std::vector<uint32> identity(order->size());
			for (uint32 n = 0u; n < identity.size(); ++n)
			{
				identity[n] = n;
			}
			EXPECT_NE(*order, identity) << "Sponza's Assimp order is not its document order (decision 10)";
		}
	}
}