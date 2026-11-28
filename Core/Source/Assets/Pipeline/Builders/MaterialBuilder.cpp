#include "Assets/Pipeline/Builders/MaterialBuilder.h"

#include "Assets/Pipeline/Builders/AssetBuilder.h"


// The Material builder (MaterialBuilder.h). M7 stage 0: the declaration's stub, which piece B7 replaces; nothing
// registers it yet, and its Build fails (not implemented until B7).
namespace frt::assets
{
namespace
{
class CMaterialBuilder final : public IAssetBuilder
{
public:
	CMaterialBuilder () noexcept
	{
		Info.Name = MaterialBuilderName;
		Info.Bucket = MaterialBucket;
		Info.Facet = ETargetFacet::None;
	}

	const SAssetBuilderInfo& GetInfo () const override { return Info; }

	void WriteKeySettings (const SResolvedSettings& /*Settings*/, const STargetView& /*Target*/, CKeyWriter& /*Writer*/) const override
	{
	}

	EBuildResult Build (IBuildContext& /*Context*/, const SResolvedSettings& /*Settings*/, SBuildOutputs& /*Out*/) const override
	{
		return EBuildResult::Failed;   // not implemented until B7
	}

private:
	SAssetBuilderInfo Info;
};
}


const IAssetBuilder& GetMaterialBuilder () noexcept
{
	static const CMaterialBuilder builder;
	return builder;
}
}
