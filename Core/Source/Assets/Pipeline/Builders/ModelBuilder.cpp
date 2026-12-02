#include "Assets/Pipeline/Builders/ModelBuilder.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"


// The Model builder (ModelBuilder.h; M9a decisions 16, 21). S0b's stub of K9b's file: every build fails with BUILD001 ("arrives
// with K9b"). Nothing registers it before K9b's BuilderVersions.inl row exists.
namespace frt::assets
{
namespace
{
class CModelBuilderStub final : public IAssetBuilder
{
public:
	CModelBuilderStub () noexcept
	{
		Info.Name = ModelBuilderName;
		Info.Bucket = ModelBuilderName;
		Info.Facet = ETargetFacet::None;
	}

	const SAssetBuilderInfo& GetInfo () const override { return Info; }

	void WriteKeySettings (const SResolvedSettings& /*Settings*/, const STargetView& /*Target*/, CKeyWriter& /*Writer*/) const override {}

	EBuildResult Build (IBuildContext& Context, const SResolvedSettings& /*Settings*/, SBuildOutputs& /*Out*/) const override
	{
		SDiagnostic diagnostic;
		diagnostic.Severity = ESeverity::Error;
		diagnostic.Code = Build001;
		diagnostic.Subject = FString(Context.GetAsset().MountPath);
		diagnostic.Message = FString("the Model builder arrives with K9b");
		Context.Report(diagnostic);
		return EBuildResult::Failed;
	}

private:
	SAssetBuilderInfo Info;
};
}


const IAssetBuilder& GetModelBuilder () noexcept
{
	static const CModelBuilderStub builder;
	return builder;
}
}
