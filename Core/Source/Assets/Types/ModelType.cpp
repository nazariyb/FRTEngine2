#include "Assets/Types/ModelType.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Types/MeshTypes.h"
#include "Graphics/Model.h"


// frt.Model's loader (ModelType.h; AssetManager-Design §8.5; M9a decisions 2, 21, 36). S0b's stub of R9b's file: the type
// refuses every load until R9b ("arrives with R9b"), and nothing registers it as frt.Model's Runtime before then
// (Assets/CoreAssetTypes.cpp).
namespace frt::assets
{
namespace
{
class CModelTypeStub final : public IAssetType
{
public:
	CModelTypeStub () noexcept
	{
		Info.Name = ModelTypeName;
		Info.TypeVersion = ModelTypeVersion;
		Info.Runtime = this;
	}

	const SAssetTypeInfo& GetInfo () const override { return Info; }

	EDecodeResult Decode (const SDecodeInput& /*In*/, SDecodeOutput& Out) const override
	{
		Out.ErrorCode = Load001;
		Out.ErrorText = FString("loading frt.Model arrives with R9b");
		return EDecodeResult::Failed;
	}

	EFinalizeResult Finalize (SFinalizeContext& Context, SDecodeOutput&& /*In*/, void*& /*InOutPayload*/) const override
	{
		Context.ErrorCode = Load001;
		Context.ErrorText = FString("loading frt.Model arrives with R9b");
		return EFinalizeResult::Failed;
	}

	void Unload (void* /*Payload*/, SUnloadContext& /*Context*/) const override {}

	const void* GetPlaceholder (EPlaceholder /*Kind*/, reflect::TypeId /*Type*/, reflect::TypeId /*RowType*/) const override
	{
		// Loading and Failed alike, a model with no mesh and no material (decision 36).
		static const graphics::SRenderModel placeholder {};
		return &placeholder;
	}

	// CpuData: a model holds no GPU data (its mesh does).
	IResidencyPool* GetPool () const override { return nullptr; }

private:
	SAssetTypeInfo Info;
};
}


const IAssetType& GetModelAssetType () noexcept
{
	static const CModelTypeStub type;
	return type;
}
}
