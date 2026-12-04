// The templates' procedural meshes through module ABI 10's transient path (Graphics/Mesh.h MakeMesh, Graphics/Model.h
// SRenderModel::FromMesh; AssetManager-Design §8.14; M9a decisions 3, 19, 34, 47; piece R9b). Invariant, in every
// configuration (Release included): each distinct generator call the templates make (Demo's BuildWorld, Demo's portal quad,
// Blank's shapes; named by MeshContentsLine.h's Format*Call, S1-35), made through its generator (which returns through
// MakeMesh) and registered by FromMesh as a transient frt.Mesh and frt.Model, gives a mesh payload whose mesh-contents line
// (the vertex, index and RT streams, the sections and the derived bounds, areas and centroids, over the payload's own spans)
// is the `transient <call>` line of Core-Test/Assets/Golden/MeshKernel-Demo.txt, the frozen record of what the runtime made
// of those calls before the kernel existed; the calls are exactly the golden's transient lines. FromMesh's model names the
// mesh it registered, with one material (its own default), and is Ready on return. The golden test
// (ModelKernelGoldenTest) proves the generator and the kernel; this test proves that the registration - FromMesh's cooked
// layout, frt.Mesh's Decode and Finalize - keeps every byte. How it was seen to fail: FromMesh's RT stream written from a
// copy one record short (the rt hash and the stream size differ), and the generator list with a call dropped (the call set
// differs from the golden's).
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include "Graphics/ModelTestWorld.h"

#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Types/MeshContentsLine.h"
#include "Assets/Types/MeshTypes.h"
#include "Containers/String.h"
#include "EnginePaths.h"
#include "Graphics/GeometryScript.h"
#include "Graphics/Mesh.h"
#include "Graphics/MeshGeneration.h"
#include "Graphics/Model.h"
#include "Platform/FileSystem.h"

using namespace frt;
using namespace frt::assets;


namespace
{
struct SGeneratorCall
{
	FString Call;
	std::function<graphics::SMesh ()> Make;
};

// The templates' distinct generator calls, in the golden's order (ModelKernelGoldenTest's list, the same values).
std::vector<SGeneratorCall> GetGeneratorCalls ()
{
	using namespace frt::graphics;
	const auto grid = [] (float Width, float Depth, uint32 CellsWide, uint32 CellsDeep)
	{
		return SGeneratorCall { FormatGridCall(Width, Depth, CellsWide, CellsDeep), [=] { return mesh::GenerateGrid(Width, Depth, CellsWide, CellsDeep); } };
	};
	const auto cube = [] (const Vector3f& Extent, uint32 Subdivisions)
	{
		return SGeneratorCall { FormatCubeCall(Extent, Subdivisions), [=] { return mesh::GenerateCube(Extent, Subdivisions); } };
	};
	const auto sphere = [] (float Radius, uint32 Slices, uint32 Stacks)
	{
		return SGeneratorCall { FormatSphereCall(Radius, Slices, Stacks), [=] { return mesh::GenerateSphere(Radius, Slices, Stacks); } };
	};
	const auto quad = [] (float Width, float Depth)
	{
		return SGeneratorCall { FormatQuadCall(Width, Depth), [=] { return mesh::GenerateQuad(Width, Depth); } };
	};
	const auto script = [] (const SGeometryScript& Script)
	{
		return SGeneratorCall { FormatScriptCall(Script), [=] { return mesh::BuildFromScript(Script); } };
	};
	const auto portal = [] (const Vector3f& Edge1, const Vector3f& Edge2, const Vector3f& Normal)
	{
		return SGeneratorCall { FormatPortalQuadCall(Edge1, Edge2, Normal), [=] { return mesh::BuildPortalQuad(Edge1, Edge2, Normal); } };
	};

	// DemoGame::BuildWorld's ceiling script.
	SGeometryScript ceiling;
	ceiling.Ops.Add({ SGeometryScript::EShape::Rect, SGeometryScript::EMergeOp::AddBase, Vector2f(0.f, 0.f), Vector2f(5.1f, 3.f) });
	ceiling.Ops.Add({ SGeometryScript::EShape::Rect, SGeometryScript::EMergeOp::Cut, Vector2f(-1.5f, 0.f), Vector2f(0.5f, 0.8f) });

	std::vector<SGeneratorCall> calls = {
		// Demo's BuildWorld.
		grid(10.f, 10.f, 16u, 16u),
		cube(Vector3f(.65f, 1.8f, .65f), 1u),
		quad(3.f, 3.f),
		cube(Vector3f(1.f), 1u),
		sphere(.3f, 30u, 30u),
		script(ceiling),
		// Demo's portal quad: Portal1's edges and normal.
		portal(Vector3f(0.75f, 0, 0), Vector3f(0, 0.8f, 0), Vector3f(0, 0, -1)),
		// Blank's shapes (its Cube is Demo's unit cube: one call).
		cube(Vector3f(1.f, 1.f, 1.f), 1u),
		grid(12.f, 12.f, 16u, 16u),
		sphere(0.2f, 24u, 24u),
		sphere(0.6f, 32u, 32u),
	};
	std::vector<SGeneratorCall> distinct;
	for (SGeneratorCall& call : calls)
	{
		if (std::none_of(distinct.begin(), distinct.end(), [&] (const SGeneratorCall& Other) { return Other.Call == call.Call; }))
		{
			distinct.push_back(std::move(call));
		}
	}
	return distinct;
}

// MeshKernel-Demo.txt's transient lines: (call, the whole line), in file order.
std::optional<std::vector<std::pair<FString, FString>>> ReadTransientLines ()
{
	const std::optional<std::vector<uint8>> bytes =
		platform::ReadFileBytes(paths::GetEngineDir() / "Core-Test" / "Assets" / "Golden" / "MeshKernel-Demo.txt");
	if (!bytes)
	{
		return std::nullopt;
	}
	const FString text = FString(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size()))).Replace("\r\n", "\n");
	std::vector<std::pair<FString, FString>> lines;
	for (const FStringView line : text.View().Split('\n'))
	{
		if (!line.StartsWith("transient "))
		{
			continue;
		}
		const SStringSplit split = line.RightChop(10u).SplitFirst(' ');
		if (!split)
		{
			continue;
		}
		lines.emplace_back(FString(split.Left), FString(line));
	}
	return lines;
}

std::span<const uint8> AsBytes (const void* Data, size_t Size)
{
	return std::span<const uint8>(static_cast<const uint8*>(Data), Size);
}

// The `transient <call> ...` line of Mesh's payload, over its own spans.
FString TransientLineOf (FStringView Call, const graphics::SMesh& Mesh)
{
	SMeshContents contents;
	contents.Vertices = AsBytes(Mesh.Vertices.Data, uint64 { Mesh.Vertices.size() } * SVertexBytes);
	contents.Indices = AsBytes(Mesh.Indices.Data, uint64 { Mesh.Indices.size() } * sizeof(uint32));
	contents.RtVertices = AsBytes(Mesh.RtVertices.Data, Mesh.RtVertices.size());
	contents.Sections = std::span<const graphics::SMeshSection>(Mesh.Sections.Data, Mesh.Sections.size());
	contents.BoundsMin = Mesh.BoundsMin;
	contents.BoundsMax = Mesh.BoundsMax;
	return FString::Format("transient {} {}", Call, FormatMeshContentsLine(contents));
}
}


TEST(TransientMeshGoldenTest, EveryTemplateGeneratorCallThroughMakeMeshAndFromMeshReproducesItsTransientLine)
{
	FRT_TEST_MEMORY_POOL();
	const std::optional<std::vector<std::pair<FString, FString>>> golden = ReadTransientLines();
	ASSERT_TRUE(golden.has_value()) << "no MeshKernel-Demo.txt under Core-Test/Assets/Golden (K9a's frozen record)";
	const std::vector<SGeneratorCall> calls = GetGeneratorCalls();

	std::vector<FString> goldenCalls;
	for (const auto& [call, line] : *golden)
	{
		goldenCalls.push_back(call);
	}
	std::vector<FString> madeCalls;
	for (const SGeneratorCall& call : calls)
	{
		madeCalls.push_back(call.Call);
	}
	ASSERT_EQ(madeCalls, goldenCalls) << "the generator calls are not exactly the golden's transient lines";

	test::CModelTestWorld world;
	uint32 compared = 0u;
	for (size_t i = 0u; i < calls.size(); ++i)
	{
		const assets::TAssetPtr<graphics::SRenderModel> model = graphics::SRenderModel::FromMesh(calls[i].Make());
		ASSERT_TRUE(model.IsReady()) << calls[i].Call.CStr() << ": FromMesh's model is Ready on return";
		ASSERT_EQ(model->Materials.size(), 1u) << calls[i].Call.CStr() << ": one material, its own default";
		const assets::TAssetPtr<graphics::SMesh> mesh = model->Mesh.Resolve();
		ASSERT_TRUE(mesh.IsReady()) << calls[i].Call.CStr() << ": the model names the transient mesh it registered";
		EXPECT_EQ(mesh->RtVertices.size(), uint64 { mesh->Vertices.size() } * SRtVertexBytes) << calls[i].Call.CStr() << ": one RT record per vertex";
		EXPECT_EQ(TransientLineOf(calls[i].Call, *mesh.Get()).View(), (*golden)[i].second.View())
			<< "MeshKernel-Demo.txt's line for " << calls[i].Call.CStr() << " differs from FromMesh's payload";
		++compared;
	}
	std::printf("[ golden   ] %u transient lines reproduced through MakeMesh and FromMesh\n", compared);
}
