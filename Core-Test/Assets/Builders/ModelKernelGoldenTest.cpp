// The model kernel's golden (Assets/Pipeline/Builders/ModelKernel.h, Assets/Types/MeshDerived.h; AssetManager-Design §7.7,
// §14.3 "pure kernel first"; M9a decision 19; piece K9a). Invariant: Core-Test/Assets/Golden/MeshKernel-Demo.txt holds what
// the runtime made of the Demo template's meshes before the kernel existed, and today's code reproduces every line:
// - per committed Demo glTF (every file of Demo's own mounts the Model.Gltf importer claims, in mount path order), loaded
//   through SRenderModel::LoadFromFile with a detached material library and no texture override, and its GPU inputs
//   through EnsureModel's CPU part (ComputeModelGpuInputsForTest): "<mount path> vertices <n> indices <m> sections <s>
//   materials <k> " and the mesh-contents line (Assets/Types/MeshContentsLine.h: the vertex, index and RT streams' bytes,
//   the sections and the derived bounds, areas and centroids, each a BLAKE3-160); then per Assimp material "<mount path>
//   material <N> gltf <Order[N]> default <h>", the glTF material Assimp's index N is (GltfAssimpMaterialOrder; "default"
//   for the material Assimp appends) and the XXH3-64 of the default ImportMaterial(N) gives, as the material-use recorder
//   formats it (texture strings relative to the model's folder); or "<mount path> failed <reason>" for a file today's code
//   cannot import (decision 62);
// - per distinct procedural mesh the templates build (Demo's BuildWorld, Demo's portal quad, Blank's shapes), through its
//   generator, SRenderModel::FromMesh and the same seam: "transient <generator call> " and the mesh-contents line.
// The golden is written once, in Development, by this test's update mode (FRT_UPDATE_GOLDENS=1) from today's code, before
// any kernel code exists; its normal mode reads it strictly (header, the shape of every line, mount path order, the models
// exactly Demo's committed glTFs, the materials of each model in index order) and reproduces every line. Release and
// Headless have no seam (dev builds with the renderer only): there the golden is read and the check skips until the kernel,
// which every configuration checks, arrives. The models are read in place, read-only.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <system_error>
#include <vector>

#include "TestCommon.h"

#include "Assets/Discovery/Mounts.h"
#include "Assets/Pipeline/GltfParse.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Types/MeshContentsLine.h"
#include "Assets/Types/MeshTypes.h"
#include "Containers/String.h"
#include "EnginePaths.h"
#include "Graphics/GeometryScript.h"
#include "Graphics/Mesh.h"
#include "Graphics/MeshGeneration.h"
#include "Graphics/Model.h"
#include "Graphics/Render/MaterialLibrary.h"
#include "Graphics/Render/MaterialUseRecorder.h"
#include "Hash/StableHash.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"

#if !defined(FRT_HEADLESS)
#include "Graphics/Render/Scene/GpuScene.h"
#endif

using namespace frt;
using namespace frt::assets;


namespace
{
constexpr FStringLiteral GoldenHeader = "# FRT mesh kernel golden v1";
constexpr FStringLiteral GoldenComment =
	"# Written once, in Development, from the runtime's code before the model kernel existed (M9a decision 19): per Demo glTF\n"
	"# (mount path order) through SRenderModel::LoadFromFile (a detached material library, no texture override) and\n"
	"# EnsureModel's CPU part, then per Assimp material its glTF material (GltfAssimpMaterialOrder; \"default\": the one Assimp\n"
	"# appends) and the XXH3-64 of the material-use recorder's text of the default ImportMaterial gave; per distinct procedural\n"
	"# mesh of the templates (Demo's BuildWorld, Demo's portal quad, Blank's shapes) through its generator and FromMesh. Hashes\n"
	"# are BLAKE3-160 (Assets/Types/MeshContentsLine.h). A frozen record: never written again.";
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
			const std::optional<FString> mountPath = Mounts.ToMountPath(it->path());
			EXPECT_TRUE(mountPath.has_value()) << FString::FromPath(it->path()).CStr() << " has no mount path";
			if (mountPath)
			{
				models.push_back(SModelFile { *mountPath, it->path() });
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
// cube call, Floor, Light, Sphere). A call is named by its generator and its arguments' values, with no space.
std::vector<STransientCall> GetTransientCalls ()
{
	using namespace graphics;
	const auto f = [] (float Value) { return FString::Format("{}", Value); };
	const auto v3 = [&] (const Vector3f& Value) { return FString::Format("({},{},{})", f(Value.x), f(Value.y), f(Value.z)); };
	const auto grid = [&] (float Width, float Depth, uint32 CellsWide, uint32 CellsDeep)
	{
		return STransientCall { FString::Format("GenerateGrid({},{},{},{})", f(Width), f(Depth), CellsWide, CellsDeep),
			[=] { return mesh::GenerateGrid(Width, Depth, CellsWide, CellsDeep); } };
	};
	const auto cube = [&] (const Vector3f& Extent, uint32 Subdivisions)
	{
		return STransientCall { FString::Format("GenerateCube({},{})", v3(Extent), Subdivisions),
			[=] { return mesh::GenerateCube(Extent, Subdivisions); } };
	};
	const auto sphere = [&] (float Radius, uint32 Slices, uint32 Stacks)
	{
		return STransientCall { FString::Format("GenerateSphere({},{},{})", f(Radius), Slices, Stacks),
			[=] { return mesh::GenerateSphere(Radius, Slices, Stacks); } };
	};
	const auto quad = [&] (float Width, float Depth)
	{
		return STransientCall { FString::Format("GenerateQuad({},{})", f(Width), f(Depth)), [=] { return mesh::GenerateQuad(Width, Depth); } };
	};
	const auto script = [&] (const SGeometryScript& Script)
	{
		FString call("BuildFromScript(");
		for (uint32 i = 0u; i < Script.Ops.Count(); ++i)
		{
			const SGeometryScript::SOp& op = Script.Ops[i];
			call.Append(FString::Format("{}Rect:{}:({},{}):({},{})", i == 0u ? "" : ";",
				op.Op == SGeometryScript::EMergeOp::AddBase ? "AddBase" : "Cut", f(op.Center.x), f(op.Center.y), f(op.HalfExtent.x),
				f(op.HalfExtent.y)).View());
		}
		call.AppendChar(')');
		return STransientCall { call, [=] { return mesh::BuildFromScript(Script); } };
	};
	const auto portal = [&] (const Vector3f& Edge1, const Vector3f& Edge2, const Vector3f& Normal)
	{
		return STransientCall { FString::Format("BuildPortalQuad({},{},{})", v3(Edge1), v3(Edge2), v3(Normal)),
			[=] { return mesh::BuildPortalQuad(Edge1, Edge2, Normal); } };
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

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
std::span<const uint8> AsBytes (const void* Data, size_t Size)
{
	return std::span<const uint8>(static_cast<const uint8*>(Data), Size);
}

// A model's (or a transient mesh's) mesh-contents line, its GPU inputs through EnsureModel's CPU part.
FString ContentsThroughTodaysPath (const graphics::SRenderModel& Model)
{
	graphics::SModelGpuInputs inputs;
	graphics::ComputeModelGpuInputsForTest(Model, inputs);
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
		to.Area = inputs.SectionArea[s];
		to.Centroid = inputs.SectionCentroid[s];
		to.BoundsMin = inputs.SectionBoundsMin[s];
		to.BoundsMax = inputs.SectionBoundsMax[s];
	}
	SMeshContents contents;
	contents.Vertices = AsBytes(Model.Vertices.GetData(), static_cast<size_t>(Model.Vertices.Count()) * SVertexBytes);
	contents.Indices = AsBytes(Model.Indices.GetData(), static_cast<size_t>(Model.Indices.Count()) * sizeof(uint32));
	contents.RtVertices = std::span<const uint8>(inputs.RtVertices);
	contents.Sections = sections;
	contents.BoundsMin = inputs.BoundsMin;
	contents.BoundsMax = inputs.BoundsMax;
	return FormatMeshContentsLine(contents);
}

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

// A model's golden lines through today's code: its model line and one line per Assimp material, or its failed line.
std::vector<FString> LinesThroughTodaysPath (const SModelFile& Model)
{
	FString error;
	const std::optional<std::vector<uint32>> order = ReadMaterialOrder(Model.File, error);
	if (!order)
	{
		return { FString::Format("{} failed {}", Model.MountPath, error) };
	}
	// Detached: each material is a transient of its default (ImportMaterial's), read from no file and written to none.
	graphics::CMaterialLibrary library;
	const graphics::SRenderModel model = graphics::SRenderModel::LoadFromFile(Model.File, {}, library);
	if (model.Vertices.IsEmpty() && model.Sections.IsEmpty() && model.Materials.IsEmpty())
	{
		return { FString::Format("{} failed today's import gives an empty model", Model.MountPath) };
	}
	std::vector<FString> lines;
	lines.push_back(FString::Format("{} vertices {} indices {} sections {} materials {} {}", Model.MountPath, model.Vertices.Count(),
		model.Indices.Count(), model.Sections.Count(), model.Materials.Count(), ContentsThroughTodaysPath(model)));
	for (uint32 n = 0u; n < model.Materials.Count(); ++n)
	{
		const FString gltf = n < order->size() ? FString::Format("{}", (*order)[n]) : FString(n == order->size() ? "default" : "none");
		const uint64 hash = hash::Xxh3_64(graphics::FormatMaterialDefault(*model.Materials[n]).View());
		lines.push_back(FString::Format("{} material {} gltf {} default {:016x}", Model.MountPath, n, gltf, hash));
	}
	return lines;
}

FString TransientLineThroughTodaysPath (const STransientCall& Call)
{
	const graphics::SRenderModel model = graphics::SRenderModel::FromMesh(Call.Make());
	return FString::Format("{} {} {}", TransientWord, Call.Call, ContentsThroughTodaysPath(model));
}
#endif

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
	const bool bUpdate = platform::GetEnvironmentValue("FRT_UPDATE_GOLDENS") == std::optional<FString>(FString("1"));
	const auto start = std::chrono::steady_clock::now();

	const CMountTable mounts = ResolveDemoMounts();
	const std::vector<SModelFile> models = FindDemoModels(mounts);
	ASSERT_FALSE(models.empty()) << "no glTF in " << FString::FromPath(paths::GetEngineDir() / "Templates" / "Demo").CStr();
	const std::vector<STransientCall> transients = GetTransientCalls();

	if (bUpdate)
	{
#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS) && FRT_BUILD_DEVELOPMENT
		FString text(GoldenHeader);
		text.AppendChar('\n');
		text.Append(GoldenComment);
		text.AppendChar('\n');
		for (const SModelFile& model : models)
		{
			for (const FString& line : LinesThroughTodaysPath(model))
			{
				text.Append(line.View());
				text.AppendChar('\n');
			}
		}
		for (const STransientCall& call : transients)
		{
			text.Append(TransientLineThroughTodaysPath(call).View());
			text.AppendChar('\n');
		}
		FString error;
		ASSERT_TRUE(platform::WriteFileAtomic(GetGoldenPath(), text.View(), true, &error)) << error.CStr();
		std::printf("[ golden   ] wrote %s: %u models, %u transient meshes\n", FString::FromPath(GetGoldenPath()).CStr(),
			static_cast<uint32>(models.size()), static_cast<uint32>(transients.size()));
#else
		FAIL() << "FRT_UPDATE_GOLDENS=1 writes the golden from today's code in a Development build with the renderer (decision 19: "
			"recorded once, in Development)";
#endif
	}

	const std::optional<FString> goldenText = ReadGoldenText(GetGoldenPath());
	ASSERT_TRUE(goldenText.has_value()) << "no golden at " << FString::FromPath(GetGoldenPath()).CStr() << " (FRT_UPDATE_GOLDENS=1 writes it)";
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
	EXPECT_EQ(goldenModels, committedModels) << "the golden's models are not Demo's committed glTFs (FRT_UPDATE_GOLDENS=1 wrote it)";
	EXPECT_EQ(goldenTransients, calls) << "the golden's transient meshes are not the templates' generator calls";

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
	// Every line, made now through today's code, equals the golden's, in the golden's order.
	std::vector<FString> lines;
	for (const SModelFile& model : models)
	{
		for (FString& line : LinesThroughTodaysPath(model))
		{
			lines.push_back(std::move(line));
		}
	}
	for (const STransientCall& call : transients)
	{
		lines.push_back(TransientLineThroughTodaysPath(call));
	}
	ASSERT_EQ(lines.size(), golden.size()) << "today's code gives " << lines.size() << " lines, the golden holds " << golden.size();
	for (size_t i = 0u; i < lines.size(); ++i)
	{
		EXPECT_EQ(lines[i], golden[i].Text) << "MeshKernel-Demo.txt line " << golden[i].Number << " (" << golden[i].Key.CStr() << ") differs from today's code";
	}
	const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	std::printf("[ golden   ] %u lines of %u models and %u transient meshes reproduced; %.2f s\n", static_cast<uint32>(lines.size()),
		static_cast<uint32>(models.size()), static_cast<uint32>(transients.size()), seconds);
#else
	GTEST_SKIP() << "the golden reads, but today's GPU inputs have no seam outside dev builds with the renderer; the kernel, which "
		"every configuration checks, arrives with the next commit";
#endif
}
