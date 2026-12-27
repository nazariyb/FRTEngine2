#include "Assets/Pipeline/Builders/ModelBuilder.h"

#include <utility>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "Assets/BuilderGuard.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/ModelIntermediate.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Types/MeshTypes.h"


/**
 * The Model builder (ModelBuilder.h; AssetManager-Design §7.11, §11.3; M9a decisions 10, 16, 21, 48; piece K9b). A builder
 * source (Assets/BuilderVersions.inl, the Model row, with MeshTypes, the intermediate's codec, the cooked layouts and the
 * asset ids): a pure function of what it reads through IBuildContext, so Tools/Lint/CheckPipeline.py passes over it.
 *
 * Build, on a worker, for a `Model.Gltf` record's main asset:
 * 1. the intermediate: GetIntermediate("Intermediate") (NotReady returns NeedInputs), read with ReadModelIntermediate - its
 *    materials' labels, in Assimp index order (the appended default last);
 * 2. the import table (decision 21): import 0 the mesh `{zero GUID, the id of "mesh:#flat"}` (a zero GUID names this asset,
 *    §4.5), then one per Assimp material: `{zero GUID, the id of its label}` - the id the registry gives the record's entry
 *    of that label, which a renamed one keeps from an older label (IBuildContext::GetSubAssetId, a recorded key input per
 *    label) - or the target the record's `SubAssets.Remap` names for that label (GetSubAssetRemap, a recorded key input:
 *    the one place Remap is applied, decision 16). A Remap target must be a frt.Material: GetSubAssetRemap answers its
 *    asset type from the registry (recorded with the target), and one of another type is BUILD001 at
 *    `SubAssets.Remap.<label>`; a target no record has is kept as written (the usual reference problem, which loads and the
 *    cook report). The target is never built for this: its content, its build's success (a document whose own build fails,
 *    one built in memory only) and its `base:` are its own, so an edit of it rebuilds no model and no model step waits on it
 *    or can close a cycle through it. The builder asks only for the labels the intermediate has, so a Remap key naming a
 *    vanished label changes nothing (the importer's Analyze warns about it);
 * 3. the Header (WriteCookedModel): the container with that import table and the payload indexing it - MeshImport 0, the
 *    materials' imports in index order, NodeCount 0 (no node table under `Hierarchy: Flatten`).
 * Each import is also an AddReference (Hard). Settings: none keyed (they are the Translate step's).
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

// A Remap target's asset type, for BUILD001's message: a Core asset type's stable name, else a game module's.
FStringView DescribeAssetType (EAssetTypeIndex Type) noexcept
{
	switch (Type)
	{
		case EAssetTypeIndex::Unknown: return "frt.Unknown";
		case EAssetTypeIndex::Raw: return "frt.Raw";
		case EAssetTypeIndex::Texture: return "frt.Texture";
		case EAssetTypeIndex::Model: return "frt.Model";
		case EAssetTypeIndex::Mesh: return "frt.Mesh";
		case EAssetTypeIndex::Material: return "frt.Material";
		case EAssetTypeIndex::InputActionMap: return "frt.InputActionMap";
		case EAssetTypeIndex::InputAction: return "frt.InputAction";
		case EAssetTypeIndex::DataAsset: return "frt.DataAsset";
		case EAssetTypeIndex::DataTable: return "frt.DataTable";
		default: return "a game module's asset type";
	}
}

// The import of the record's own sub-asset with this label. One the registry has no entry of (its type excluded by a rule)
// is imported by its label's id: nothing answers it, as a reference that leads nowhere.
SCookedImport ImportOwn (IBuildContext& Context, FStringView Label)
{
	const uint64 subId = Context.GetSubAssetId(Label);
	return SCookedImport { SGuid {}, subId != 0u ? subId : MakeSubId(Label) };
}

void Report (IBuildContext& Context, uint32 Code, FString Message, FStringView FieldPath = {})
{
	SDiagnostic diagnostic;
	diagnostic.Severity = ESeverity::Error;
	diagnostic.Code = Code;
	diagnostic.Message = std::move(Message);
	diagnostic.FieldPath = FString(FieldPath);
	Context.Report(diagnostic);
}


class CModelBuilder final : public IAssetBuilder
{
public:
	CModelBuilder () noexcept
	{
		Info.Name = ModelBuilderName;
		Info.Bucket = ModelBuilderName;
		// The row's GUID: the version every Model key carries (WriteBuilderKeyHeader reads the same row).
		const SBuilderInfo* const row = FindBuilder(ModelBuilderName);
		Info.Version = row != nullptr ? row->Version : SGuid {};
		Info.Facet = ETargetFacet::None;
		Info.bNeedsRhi = false;
		Info.bDeterministic = true;
		Info.bThreadSafe = true;
		Info.Cache = ECachePolicy::Store;
	}

	virtual const SAssetBuilderInfo& GetInfo () const override { return Info; }

	// Nothing: the Translate step owns every setting (its intermediate is this step's input), and Remap is a recorded input.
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
		const SBuildAssetInfo& asset = Context.GetAsset();
		if (asset.Id.SubId != 0u)
		{
			Report(
				Context, Build001,
				FString::Format("the Model builder builds a model record, not its sub-asset {}", asset.MountPath));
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
				diagnostic.Message = FString("the model's intermediate cannot be read, so the model is not built");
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

		// 2. The import table: the mesh, then each material or its Remap target.
		SCookedModel model;
		model.Imports.push_back(ImportOwn(Context, MeshLabel));
		model.MeshImport = 0u;
		bool bFailed = false;
		for (const SModelMaterial& material : intermediate.Materials)
		{
			SCookedImport import;
			SAssetId target;
			EAssetTypeIndex targetType = EAssetTypeIndex::Invalid;
			if (Context.GetSubAssetRemap(material.Label.View(), target, targetType))
			{
				// The target's type as the registry holds it, never its build: a target that fails to build, or is built in
				// memory only, is that material's problem, which its load reports, and never the model's.
				if (targetType != EAssetTypeIndex::Material && targetType != EAssetTypeIndex::Invalid)
				{
					Report(
						Context, Build001,
						FString::Format(
							"the Remap target of {} is no frt.Material (the registry holds it as {})", material.Label,
							DescribeAssetType(targetType)),
						FString::Format("SubAssets.Remap.{}", material.Label).View());
					bFailed = true;
				}
				// Invalid: no record has it - the usual reference problem; kept as written. Its Remap edge stays unresolved: the
				// cook reports it (COOK001, "resolves to nothing") and `assets query is:broken-ref` finds the material, while no
				// build, validation or load reports it - a load keeps a null handle for the material, and the model draws the
				// default material in its place (ModelType.cpp's Finalize).
				import = SCookedImport { target.Guid, target.SubId };
			}
			else
			{
				import = ImportOwn(Context, material.Label.View());
			}
			model.MaterialImports.push_back(static_cast<uint32>(model.Imports.size()));
			model.Imports.push_back(import);
		}
		if (bFailed)
		{
			return EBuildResult::Failed;
		}

		// 3. The Header.
		std::vector<uint8> header;
		if (!WriteCookedModel(model, header, &error))
		{
			Report(Context, Build001, FString::Format("the cooked model cannot be written: {}", error));
			return EBuildResult::Failed;
		}
		for (const SCookedImport& import : model.Imports)
		{
			(void)Context.AddReference(
				SAssetId { import.Guid.IsValid() ? import.Guid : asset.Id.Guid, import.SubId }, EDepFlags::Hard,
				FStringView());
		}
		Out.Add("Header") = std::move(header);
		return EBuildResult::Ok;
	}

private:
	SAssetBuilderInfo Info;
};
}


const IAssetBuilder& GetModelBuilder () noexcept
{
	static const CModelBuilder builder;
	return builder;
}
}
