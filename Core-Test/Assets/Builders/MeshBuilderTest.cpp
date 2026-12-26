// The Mesh builder (Assets/Pipeline/Builders/MeshBuilder.h; AssetManager-Design §7.11, §7.13, §11.3; M9a decisions 9, 18, 20,
// 48; piece K9b), through the real CBuildService over a scratch project with a copy of Demo's Duck (a DDC of the test's own),
// and directly over an intermediate. Invariants:
// - a model's mesh:#flat cooks into the Header, then Vertices (Cpu), Indices (Cpu) and RtVertices (GpuBuffer), in that chunk
//   order: the Header is a container ReadCookedContainer accepts (frt.Mesh's TypeId and MeshTypeVersion, no import, the bulk
//   table naming exactly those three chunks with their sizes and destinations) and ReadCookedMesh accepts (Vertex72, Rt28,
//   the RT stream flag); each value is its bulk entry's size;
// - a target without an RHI (Win64-Headless) gets the CPU section alone: no RtVertices, RtLayout None, no flag - the step
//   builds there (facet Rhi, not bNeedsRhi);
// - the chunks are today's bytes: Duck's mesh-contents line (vb, ib, rt from the chunks, sec and stats read back through
//   ReadCookedMesh) is MeshKernel-Demo.txt's Duck line, in Debug and Development alike (so the two configurations' values
//   are byte-identical);
// - the key holds the Mesh row's version GUID and the intermediate by hash (decision 12's Declared), not the source: a file
//   added beside the model rebuilds nothing, an edit of the glTF that changes the intermediate builds the step again, and
//   one that leaves the intermediate's bytes alone (JSON whitespace) translates again and builds nothing else;
// - `--determinism-check` (EBuildCheck::Determinism) and -Ddc:Verify=100 report no BUILD002 for the Mesh step or its
//   Translate step;
// - a sub-asset other than mesh:#flat, and an intermediate that does not read, are BUILD001; an intermediate not current
//   yet is NeedInputs.
// Dev builds only (the builder is dev-only); every wait bounded.
#include <gtest/gtest.h>

#include <algorithm>
#include <optional>
#include <span>
#include <vector>

#include "Assets/Builders/ModelBuildTestSupport.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/BuilderGuard.h"
#include "Assets/Pipeline/Builders/MeshBuilder.h"
#include "Assets/Pipeline/Builders/ModelIntermediate.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Types/CookedLayout.h"
#include "Assets/Types/MeshContentsLine.h"
#include "Assets/Types/MeshTypes.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::models;


namespace
{
constexpr FStringLiteral ModelPath = "/Project/Качка/Duck.gltf";
constexpr FStringLiteral MeshPath = "/Project/Качка/Duck.gltf#mesh:#flat";

// The mesh-contents part ("vb <h> ib <h> rt <h> sec <h> stats <h>") of the golden's line for Model; empty when it has none.
FString GoldenContents (FStringView Model)
{
	const std::optional<std::vector<uint8>> bytes =
		platform::ReadFileBytes(paths::GetEngineDir() / "Core-Test" / "Assets" / "Golden" / "MeshKernel-Demo.txt");
	if (!bytes)
	{
		return {};
	}
	const FString text =
		FString(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())))
			.Replace("\r\n", "\n");
	const FString prefix = FString::Format("{} vertices ", Model);
	for (FStringView rest = text.View(); !rest.IsEmpty();)
	{
		const FStringView line = rest.ConsumeToken('\n');
		if (line.StartsWith(prefix.View()))
		{
			const uint32 vb = line.Find(" vb ");
			return vb != FStringView::NotFound ? FString(line.RightChop(vb + 1u)) : FString();
		}
	}
	return {};
}

bool Contains (std::span<const uint8> Bytes, std::span<const uint8> Needle)
{
	return std::search(Bytes.begin(), Bytes.end(), Needle.begin(), Needle.end()) != Bytes.end();
}


class MeshBuilderTest : public CModelProjectTest
{
protected:
	void CopyDuck ()
	{
		CopyDemo("Models/Duck/Duck.gltf", "Качка/Duck.gltf");
		CopyDemo("Models/Duck/Duck0.bin", "Качка/Duck0.bin");
		CopyDemo("Models/Duck/DuckCM.png", "Качка/DuckCM.png");
	}

	std::optional<SBuildStateEntry> MeshEntry () const
	{
		for (SBuildStateEntry& entry : ReadEntries())
		{
			if (entry.Step.Builder == FStringView(MeshBuilderName))
			{
				return std::move(entry);
			}
		}
		return std::nullopt;
	}
};
}


TEST_F(MeshBuilderTest, TheContainerHoldsTheHeaderThenTheThreeStreamsWithTheirSizesAndDestinations)
{
	CopyDuck();
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 mesh = IdOf(MeshPath);
	FString failure;
	ASSERT_EQ(Build(service, mesh, &failure), EEnsureResult::Ready) << failure.CStr();
	const std::vector<std::vector<uint8>> values = ValuesOf(service, mesh);
	ASSERT_EQ(values.size(), 4u) << "Header, Vertices, Indices, RtVertices";

	SCookedContainerView container;
	FString error;
	ASSERT_TRUE(ReadCookedContainer(values[0], container, error)) << error.CStr();
	EXPECT_EQ(container.TypeId, GetMeshTypeId());
	EXPECT_EQ(container.TypeVersion, MeshTypeVersion);
	EXPECT_EQ(container.ImportCount, 0u);
	EXPECT_EQ(container.SchemaHash, 0u);
	EXPECT_EQ(container.LayoutHash, 0u);
	SCookedMeshView view;
	ASSERT_TRUE(ReadCookedMesh(values[0], view, error)) << error.CStr();
	EXPECT_EQ(view.VertexLayout, EVertexLayout::Vertex72);
	EXPECT_EQ(view.RtLayout, ERtVertexLayout::Rt28);
	EXPECT_EQ(view.Flags, MeshFlagHasRtStream);
	EXPECT_GT(view.VertexCount, 0u);
	ASSERT_EQ(container.BulkCount, 3u);
	const SCookedBulkEntry expected[] = {
		{ 1u, CookedBulkKindBulk, CookedDestinationCpu, 0u, static_cast<uint64>(view.VertexCount) * SVertexBytes },
		{ 2u, CookedBulkKindBulk, CookedDestinationCpu, 0u, static_cast<uint64>(view.IndexCount) * 4u },
		{
			3u, CookedBulkKindBulk, CookedDestinationGpuBuffer, 0u,
			static_cast<uint64>(view.VertexCount) * SRtVertexBytes
		},
	};
	for (uint32 i = 0u; i < 3u; ++i)
	{
		EXPECT_EQ(container.GetBulk(i), expected[i]) << "bulk entry " << i;
		EXPECT_EQ(values[i + 1u].size(), expected[i].RawSize) << "value " << i + 1u << " is its entry's size";
	}

	// The builder's own outputs, directly: the value names and destinations the build service stores.
	CDirectContext context({}, MeshPath, SAssetId { SGuid {}, MakeSubId(FlatMeshLabel) });
	context.Intermediate = IntermediateOf(ModelPath);
	ASSERT_FALSE(context.Intermediate.empty());
	SBuildOutputs outputs;
	ASSERT_EQ(GetMeshBuilder().Build(context, SResolvedSettings {}, outputs), EBuildResult::Ok)
		<< context.DescribeDiagnostics().CStr();
	ASSERT_EQ(outputs.Values.size(), 4u);
	const FStringView names[] = { "Header", MeshVerticesValue, MeshIndicesValue, MeshRtVerticesValue };
	const EOutputDestination destinations[] = {
		EOutputDestination::Cpu, EOutputDestination::Cpu, EOutputDestination::Cpu, EOutputDestination::GpuBuffer
	};
	for (uint32 i = 0u; i < 4u; ++i)
	{
		EXPECT_EQ(outputs.Values[i].Name, names[i]);
		EXPECT_EQ(outputs.Values[i].Destination, destinations[i]) << outputs.Values[i].Name.CStr();
		EXPECT_FALSE(outputs.Values[i].bOptional);
		EXPECT_EQ(outputs.Values[i].Bytes, values[i]) << "the stored value is the builder's";
	}
}

TEST_F(MeshBuilderTest, ATargetWithoutAnRhiGetsTheCpuSectionAlone)
{
	CopyDuck();
	StartRegistry();
	CBuildService& service = MakeService(ETarget::Win64_Headless);
	const SAssetId64 mesh = IdOf(MeshPath);
	EXPECT_TRUE(service.HasBuild(mesh)) << "facet Rhi, but not bNeedsRhi: built for every target";
	FString failure;
	ASSERT_EQ(Build(service, mesh, &failure), EEnsureResult::Ready) << failure.CStr();
	const std::vector<std::vector<uint8>> values = ValuesOf(service, mesh);
	ASSERT_EQ(values.size(), 3u) << "Header, Vertices, Indices";
	SCookedMeshView view;
	FString error;
	ASSERT_TRUE(ReadCookedMesh(values[0], view, error)) << error.CStr();
	EXPECT_EQ(view.RtLayout, ERtVertexLayout::None);
	EXPECT_EQ(view.Flags, 0u);
	EXPECT_FALSE(view.HasRtStream());
	EXPECT_EQ(view.GetBulkCount(), 2u);
	// The CPU section is the D3D12 target's, byte for byte.
	CBuildService& d3d12 = MakeService(ETarget::Win64_D3D12);
	ASSERT_EQ(Build(d3d12, mesh, &failure), EEnsureResult::Ready) << failure.CStr();
	const std::vector<std::vector<uint8>> full = ValuesOf(d3d12, mesh);
	ASSERT_EQ(full.size(), 4u);
	EXPECT_EQ(values[1], full[1]);
	EXPECT_EQ(values[2], full[2]);
	SCookedMeshView fullView;
	ASSERT_TRUE(ReadCookedMesh(full[0], fullView, error)) << error.CStr();
	EXPECT_EQ(
		std::vector<uint8>(view.SectionBytes.begin(), view.SectionBytes.end()),
		std::vector<uint8>(fullView.SectionBytes.begin(), fullView.SectionBytes.end()));
}

TEST_F(MeshBuilderTest, DucksChunksAreItsKernelGoldenLine)
{
	CopyDuck();
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 mesh = IdOf(MeshPath);
	FString failure;
	ASSERT_EQ(Build(service, mesh, &failure), EEnsureResult::Ready) << failure.CStr();
	const FString golden = GoldenContents("/Project/Models/Duck/Duck.gltf");
	ASSERT_FALSE(golden.IsEmpty()) << "MeshKernel-Demo.txt has no Duck line";
	EXPECT_EQ(MeshContentsOf(ValuesOf(service, mesh)), golden)
		<< "the cooked mesh's bytes are not the golden's (today's)";
}

TEST_F(MeshBuilderTest, TheKeyFollowsTheBuilderVersionAndTheIntermediateNotAnUnrelatedFile)
{
	CopyDuck();
	StartRegistry();
	const SAssetId64 mesh = IdOf(MeshPath);
	{
		CBuildService& service = MakeService();
		FString failure;
		ASSERT_EQ(Build(service, mesh, &failure), EEnsureResult::Ready) << failure.CStr();
		EXPECT_EQ(service.GetCounters().Builds, 1u);
		EXPECT_EQ(service.GetCounters().Translated, 1u);
		EndServices();
	}
	const std::optional<SBuildStateEntry> entry = MeshEntry();
	ASSERT_TRUE(entry.has_value());
	const SBuilderInfo* const row = FindBuilder(MeshBuilderName);
	ASSERT_NE(row, nullptr) << "the Mesh row";
	EXPECT_TRUE(Contains(entry->KeyBlob, std::span<const uint8>(row->Version.Bytes, SGuid::Size)))
		<< "the key holds the Mesh row's GUID";
	const std::vector<uint8> intermediate = IntermediateOf(ModelPath);
	const hash::SContentHash intermediateHash = hash::HashContent(intermediate);
	EXPECT_TRUE(Contains(entry->KeyBlob, std::span<const uint8>(intermediateHash.Bytes, hash::SContentHash::Size)))
		<< "the key holds the intermediate's hash";
	const std::vector<uint8> source =
		platform::ReadFileBytes(ContentPath("Качка/Duck.gltf")).value_or(std::vector<uint8>());
	const hash::SContentHash sourceHash = hash::HashContent(source);
	EXPECT_FALSE(Contains(entry->KeyBlob, std::span<const uint8>(sourceHash.Bytes, hash::SContentHash::Size)))
		<< "the key holds no source";

	// A file added beside the model: nothing builds, nothing translates.
	WriteContent("Качка/Нотатки.txt", "an unrelated file");
	Rescan({ "/Project/Качка/Нотатки.txt" });
	{
		CBuildService& service = MakeService();
		FString failure;
		ASSERT_EQ(Build(service, mesh, &failure), EEnsureResult::Ready) << failure.CStr();
		EXPECT_EQ(service.GetCounters().Builds, 0u);
		EXPECT_EQ(service.GetCounters().Translated, 0u);
		EndServices();
	}

	// JSON whitespace: the source changes, the intermediate does not: Translate runs, the Mesh step does not (early cutoff).
	FString text(FStringView(reinterpret_cast<const char*>(source.data()), static_cast<uint32>(source.size())));
	text.Append("\n\n");
	WriteContent("Качка/Duck.gltf", text.View());
	Rescan({ ModelPath });
	{
		CBuildService& service = MakeService();
		FString failure;
		ASSERT_EQ(Build(service, mesh, &failure), EEnsureResult::Ready) << failure.CStr();
		EXPECT_EQ(service.GetCounters().Translated, 1u);
		EXPECT_EQ(service.GetCounters().Builds, 0u) << "the intermediate's bytes did not change";
		EndServices();
	}
	EXPECT_EQ(IntermediateOf(ModelPath), intermediate);

	// A material factor: the intermediate changes (the mesh's streams do not), so the step builds again.
	FString edited = text.Replace("\"metallicFactor\": 0.0", "\"metallicFactor\": 0.25");
	ASSERT_NE(edited, text) << "Duck.gltf states its metallic factor";
	WriteContent("Качка/Duck.gltf", edited.View());
	Rescan({ ModelPath });
	{
		CBuildService& service = MakeService();
		FString failure;
		ASSERT_EQ(Build(service, mesh, &failure), EEnsureResult::Ready) << failure.CStr();
		EXPECT_EQ(service.GetCounters().Translated, 1u);
		EXPECT_EQ(service.GetCounters().Builds, 1u) << "a new intermediate is a new key";
		EndServices();
	}
	EXPECT_NE(IntermediateOf(ModelPath), intermediate);
}

TEST_F(MeshBuilderTest, ADeterminismCheckAndDdcVerifyReportNoMismatch)
{
	CopyDuck();
	StartRegistry();
	const SAssetId64 mesh = IdOf(MeshPath);
	{
		CBuildService& service = MakeService();
		FString failure;
		EXPECT_EQ(Build(service, mesh, &failure, EBuildCheck::Determinism), EEnsureResult::Ready) << failure.CStr();
		const SBuildServiceCounters counters = service.GetCounters();
		EXPECT_GE(counters.DeterminismChecks, 2u) << "the Mesh step and its Translate step";
		EXPECT_EQ(counters.DeterminismMismatches, 0u);
		EXPECT_EQ(counters.Translated, 3u)
			<< "the Translate step (the checked step's input) once, and its own check twice";
		ASSERT_EQ(Build(service, mesh, &failure), EEnsureResult::Ready) << failure.CStr();
		EndServices();
	}
	// A start without BuildState over the warm DDC: every step a DDC hit, each rebuilt and compared.
	std::error_code ec;
	std::filesystem::remove(GetBuildStatePath(ProjectDir()), ec);
	CBuildService& verify = MakeService(ETarget::Win64_D3D12, 100.0f);
	FString failure;
	ASSERT_EQ(Build(verify, mesh, &failure), EEnsureResult::Ready) << failure.CStr();
	const SBuildServiceCounters counters = verify.GetCounters();
	EXPECT_GE(counters.VerifyChecks, 1u);
	EXPECT_EQ(counters.VerifyMismatches, 0u);
}

TEST(MeshBuilderDirectTest, AnotherSubAssetOrABadIntermediateIsBuild001AndOneNotCurrentYetIsNeedInputs)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the Mesh builder is dev-only";
#else
	const IAssetBuilder& builder = GetMeshBuilder();
	EXPECT_EQ(builder.GetInfo().Name, MeshBuilderName);
	EXPECT_EQ(builder.GetInfo().Bucket, MeshBuilderName);
	EXPECT_EQ(builder.GetInfo().Facet, ETargetFacet::Rhi);
	EXPECT_FALSE(builder.GetInfo().bNeedsRhi);
	EXPECT_TRUE(builder.GetInfo().bDeterministic);
	EXPECT_TRUE(builder.GetInfo().bThreadSafe);
	EXPECT_EQ(builder.GetInfo().Cache, ECachePolicy::Store);
	ASSERT_NE(FindBuilder(MeshBuilderName), nullptr);
	EXPECT_EQ(builder.GetInfo().Version, FindBuilder(MeshBuilderName)->Version);

	{
		CDirectContext context({}, "/Project/M.gltf#mesh:#flat", SAssetId { SGuid {}, MakeSubId(FlatMeshLabel) });
		SBuildOutputs outputs;
		EXPECT_EQ(builder.Build(context, SResolvedSettings {}, outputs), EBuildResult::NeedInputs)
			<< "no intermediate yet";
		EXPECT_TRUE(outputs.Values.empty());
		EXPECT_TRUE(context.Diagnostics.empty());
	}
	{
		CDirectContext context({}, "/Project/M.gltf#mesh:Other", SAssetId { SGuid {}, MakeSubId("mesh:Other") });
		SBuildOutputs outputs;
		EXPECT_EQ(builder.Build(context, SResolvedSettings {}, outputs), EBuildResult::Failed);
		ASSERT_EQ(context.Diagnostics.size(), 1u);
		EXPECT_EQ(context.Diagnostics[0].Code, Build001);
	}
	{
		CDirectContext context({}, "/Project/M.gltf#mesh:#flat", SAssetId { SGuid {}, MakeSubId(FlatMeshLabel) });
		context.Intermediate = { 'F', 'R', 'M', 'X' };
		SBuildOutputs outputs;
		EXPECT_EQ(builder.Build(context, SResolvedSettings {}, outputs), EBuildResult::Failed);
		ASSERT_EQ(context.Diagnostics.size(), 1u);
		EXPECT_EQ(context.Diagnostics[0].Code, Build001);
		EXPECT_TRUE(outputs.Values.empty());
	}
#endif
}
