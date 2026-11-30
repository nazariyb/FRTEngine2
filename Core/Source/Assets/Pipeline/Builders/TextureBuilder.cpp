#include "Assets/Pipeline/Builders/TextureBuilder.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"


// The Texture builder (TextureBuilder.h; M8 decision 22). S0b's stub of K8's file: every build fails with BUILD001 ("arrives
// with K8"). Nothing registers it before K8's BuilderVersions.inl row exists.
namespace frt::assets
{
namespace
{
class CTextureBuilderStub final : public IAssetBuilder
{
public:
	CTextureBuilderStub () noexcept
	{
		Info.Name = TextureBuilderName;
		Info.Bucket = TextureBuilderName;
		Info.Facet = ETargetFacet::Rhi;
		Info.bNeedsRhi = true;
	}

	const SAssetBuilderInfo& GetInfo () const override { return Info; }

	void WriteKeySettings (const SResolvedSettings& /*Settings*/, const STargetView& /*Target*/, CKeyWriter& /*Writer*/) const override {}

	EBuildResult Build (IBuildContext& Context, const SResolvedSettings& /*Settings*/, SBuildOutputs& /*Out*/) const override
	{
		SDiagnostic diagnostic;
		diagnostic.Severity = ESeverity::Error;
		diagnostic.Code = Build001;
		diagnostic.Subject = FString(Context.GetAsset().MountPath);
		diagnostic.Message = FString("the Texture builder arrives with K8");
		Context.Report(diagnostic);
		return EBuildResult::Failed;
	}

private:
	SAssetBuilderInfo Info;
};
}


const IAssetBuilder& GetTextureBuilder () noexcept
{
	static const CTextureBuilderStub builder;
	return builder;
}
}
