#include "Assets/Pipeline/Builders/MeshBuilder.h"

#include <span>
#include <utility>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "Assets/BuilderGuard.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/ModelIntermediate.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Types/MeshDerived.h"
#include "Assets/Types/MeshTypes.h"


/**
 * The Mesh builder (MeshBuilder.h; AssetManager-Design §7.11, §11.3; M9a decisions 9, 18, 20, 48; piece K9b). A builder source
 * (Assets/BuilderVersions.inl, the Mesh row, with MeshDerived, MeshTypes, the intermediate's codec and the cooked layouts): a
 * pure function of what it reads through IBuildContext, so Tools/Lint/CheckPipeline.py passes over it.
 *
 * Build, on a worker, for a model's `mesh:#flat` sub-asset (the importer's GetBuilds names this builder for it alone):
 * 1. the intermediate: GetIntermediate("Intermediate") - the Upstream value of the record's own Translate step, by content
 *    (NotReady returns NeedInputs) - read with ReadModelIntermediate (BUILD001 when it does not read);
 * 2. ComputeMeshDerived over its streams and sections (Assets/Types/MeshDerived.h: the RT records, the bounds, each
 *    section's area, centroid and bounds - what the GPU scene computed at upload before M9a, decision 19's golden);
 * 3. the cooked mesh (decision 20): the Header (WriteCookedMesh: the container, its bulk table, the payload with the bounds
 *    and the sections), then `Vertices` (Cpu: the intermediate's vertex bytes, which are graphics::SVertex records already),
 *    `Indices` (Cpu) and, for a target with an RHI, `RtVertices` (GpuBuffer). A target without one (Win64-Headless) gets the
 *    CPU section alone: no RT stream, RtLayout None (§7.13: facet Rhi, but not bNeedsRhi).
 * Settings: none keyed (ScaleFactor and Tangents are the Translate step's, decision 11). A build whose intermediate the
 * build service cannot hand over fails with the service's BUILD001 (its own error, the consequence, has no code).
 */
namespace frt::assets
{
namespace
{
// The label of the one flattened mesh (decision 9), spelled here so that this builder's output depends on its own sources
// (the row's globs) and tied to the importer's label at compile time.
constexpr FStringLiteral MeshLabel = "mesh:#flat";
static_assert(
	FStringView(MeshLabel) == FStringView(FlatMeshLabel),
	"the Mesh and Model builders' label is GltfLabels.h's FlatMeshLabel");

void Report (IBuildContext& Context, uint32 Code, FString Message)
{
	SDiagnostic diagnostic;
	diagnostic.Severity = ESeverity::Error;
	diagnostic.Code = Code;
	diagnostic.Message = std::move(Message);
	Context.Report(diagnostic);
}


class CMeshBuilder final : public IAssetBuilder
{
public:
	CMeshBuilder () noexcept
	{
		Info.Name = MeshBuilderName;
		Info.Bucket = MeshBuilderName;
		// The row's GUID: the version every Mesh key carries (WriteBuilderKeyHeader reads the same row).
		const SBuilderInfo* const row = FindBuilder(MeshBuilderName);
		Info.Version = row != nullptr ? row->Version : SGuid {};
		Info.Facet = ETargetFacet::Rhi;
		Info.bNeedsRhi = false;
		Info.bDeterministic = true;
		Info.bThreadSafe = true;
		Info.Cache = ECachePolicy::Store;
	}

	virtual const SAssetBuilderInfo& GetInfo () const override { return Info; }

	// Nothing: the Translate step owns every setting that shapes a mesh (its intermediate is this step's input).
	virtual void WriteKeySettings (
		const SResolvedSettings& /*Settings*/,
		const STargetView& /*Target*/,
		CKeyWriter& /*Writer*/) const override
	{}

	virtual EBuildResult Build (
		IBuildContext& Context,
		const SResolvedSettings& /*Settings*/,
		SBuildOutputs& Out) const override
	{
		if (Context.GetAsset().Id.SubId != MakeSubId(MeshLabel))
		{
			Report(
				Context, Build001,
				FString::Format(
					"the Mesh builder builds a model's {} alone, not {}", MeshLabel, Context.GetAsset().MountPath));
			return EBuildResult::Failed;
		}

		// 1. The intermediate.
		SBlobView blob;
		switch (Context.GetIntermediate(ModelIntermediateValue, blob))
		{
			case EInputResult::Ok: break;
			case EInputResult::NotReady: return EBuildResult::NeedInputs;
			case EInputResult::Missing:
			case EInputResult::Failed:
			default:
			{
				SDiagnostic diagnostic;
				diagnostic.Severity = ESeverity::Error;
				diagnostic.Message = FString("the model's intermediate cannot be read, so its mesh is not built");
				Context.Report(diagnostic);
				return EBuildResult::Failed;
			}
		}
		SModelIntermediate intermediate;
		FString error;
		if (!ReadModelIntermediate(blob.Bytes, intermediate, error))
		{
			Report(Context, Build001, FString::Format("the model's intermediate does not read: {}", error));
			return EBuildResult::Failed;
		}

		// 2. The derived data, through the one function the runtime's transient meshes use too.
		std::vector<graphics::SVertex> vertices;
		std::vector<uint32> indices;
		intermediate.ReadVertices(vertices);
		intermediate.ReadIndices(indices);
		SCookedMesh mesh;
		mesh.VertexCount = intermediate.VertexCount;
		mesh.IndexCount = intermediate.IndexCount;
		mesh.Sections.resize(intermediate.Sections.size());
		for (size_t i = 0u; i < intermediate.Sections.size(); ++i)
		{
			const SModelSection& from = intermediate.Sections[i];
			graphics::SMeshSection& section = mesh.Sections[i];
			section.IndexOffset = from.IndexOffset;
			section.IndexCount = from.IndexCount;
			section.VertexOffset = from.VertexOffset;
			section.VertexCount = from.VertexCount;
			section.MaterialIndex = from.MaterialIndex;
		}
		SMeshDerived derived;
		ComputeMeshDerived(vertices, indices, mesh.Sections, derived);

		// 3. The cooked mesh: the RT stream only for a target with an RHI.
		const bool bRtStream = !Context.GetTarget().Rhi.IsEmpty() && Context.GetTarget().Rhi != "None";
		mesh.VertexLayout = EVertexLayout::Vertex72;
		mesh.RtLayout = bRtStream ? ERtVertexLayout::Rt28 : ERtVertexLayout::None;
		mesh.Flags = bRtStream ? MeshFlagHasRtStream : 0u;
		mesh.BoundsMin[0] = derived.BoundsMin.x;
		mesh.BoundsMin[1] = derived.BoundsMin.y;
		mesh.BoundsMin[2] = derived.BoundsMin.z;
		mesh.BoundsMax[0] = derived.BoundsMax.x;
		mesh.BoundsMax[1] = derived.BoundsMax.y;
		mesh.BoundsMax[2] = derived.BoundsMax.z;
		std::vector<uint8> header;
		if (!WriteCookedMesh(mesh, header, &error))
		{
			Report(Context, Build001, FString::Format("the cooked mesh cannot be written: {}", error));
			return EBuildResult::Failed;
		}
		Out.Add("Header") = std::move(header);
		Out.Add(MeshVerticesValue).assign(intermediate.VertexBytes.begin(), intermediate.VertexBytes.end());
		Out.Add(MeshIndicesValue).assign(intermediate.IndexBytes.begin(), intermediate.IndexBytes.end());
		if (bRtStream)
		{
			Out.Add(MeshRtVerticesValue, EOutputDestination::GpuBuffer) = std::move(derived.RtVertices);
		}
		return EBuildResult::Ok;
	}

private:
	SAssetBuilderInfo Info;
};
}


const IAssetBuilder& GetMeshBuilder () noexcept
{
	static const CMeshBuilder builder;
	return builder;
}
}
