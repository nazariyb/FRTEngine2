#include "Assets/Pipeline/Builders/MeshBuilder.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"


// The Mesh builder (MeshBuilder.h; M9a decisions 18, 20). S0b's stub of K9b's file: every build fails with BUILD001 ("arrives
// with K9b"). Nothing registers it before K9b's BuilderVersions.inl row exists.
namespace frt::assets
{
namespace
{
class CMeshBuilderStub final : public IAssetBuilder
{
public:
	CMeshBuilderStub () noexcept
	{
		Info.Name = MeshBuilderName;
		Info.Bucket = MeshBuilderName;
		Info.Facet = ETargetFacet::Rhi;
	}

	const SAssetBuilderInfo& GetInfo () const override { return Info; }

	void WriteKeySettings (const SResolvedSettings& /*Settings*/, const STargetView& /*Target*/, CKeyWriter& /*Writer*/) const override {}

	EBuildResult Build (IBuildContext& Context, const SResolvedSettings& /*Settings*/, SBuildOutputs& /*Out*/) const override
	{
		SDiagnostic diagnostic;
		diagnostic.Severity = ESeverity::Error;
		diagnostic.Code = Build001;
		diagnostic.Subject = FString(Context.GetAsset().MountPath);
		diagnostic.Message = FString("the Mesh builder arrives with K9b");
		Context.Report(diagnostic);
		return EBuildResult::Failed;
	}

private:
	SAssetBuilderInfo Info;
};
}


const IAssetBuilder& GetMeshBuilder () noexcept
{
	static const CMeshBuilderStub builder;
	return builder;
}
}
