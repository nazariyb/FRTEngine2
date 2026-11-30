#include "Assets/Types/TextureType.h"

#include "Assets/AssetDiagnosticCodes.h"


// frt.Texture's loader and the installed GpuTextures pool (TextureType.h; AssetManager-Design §8.5; M8 decisions 4, 19).
// S0b's stub of R8a's file: the install functions are complete; the type refuses every load until R8a ("arrives with
// R8a"), and nothing registers it as frt.Texture's Runtime before then (Assets/CoreAssetTypes.cpp).
namespace frt::assets
{
namespace
{
ITexturePool* InstalledPool = nullptr;

class CTextureTypeStub final : public IAssetType
{
public:
	CTextureTypeStub () noexcept
	{
		Info.Name = TextureTypeName;
		Info.TypeVersion = TextureTypeVersion;
		Info.Runtime = this;
	}

	const SAssetTypeInfo& GetInfo () const override { return Info; }

	EDecodeResult Decode (const SDecodeInput& /*In*/, SDecodeOutput& Out) const override
	{
		Out.ErrorCode = Load001;
		Out.ErrorText = FString("loading frt.Texture arrives with R8a");
		return EDecodeResult::Failed;
	}

	EFinalizeResult Finalize (SFinalizeContext& Context, SDecodeOutput&& /*In*/, void*& /*InOutPayload*/) const override
	{
		Context.ErrorCode = Load001;
		Context.ErrorText = FString("loading frt.Texture arrives with R8a");
		return EFinalizeResult::Failed;
	}

	void Unload (void* /*Payload*/, SUnloadContext& /*Context*/) const override {}

	const void* GetPlaceholder (EPlaceholder /*Kind*/, reflect::TypeId /*Type*/, reflect::TypeId /*RowType*/) const override
	{
		static const graphics::STexture placeholder {};
		return &placeholder;
	}

	IResidencyPool* GetPool () const override { return InstalledPool; }

private:
	SAssetTypeInfo Info;
};
}


const IAssetType& GetTextureAssetType () noexcept
{
	static const CTextureTypeStub type;
	return type;
}

void SetTexturePool (ITexturePool* Pool) noexcept
{
	InstalledPool = Pool;
}

ITexturePool* GetInstalledTexturePool () noexcept
{
	return InstalledPool;
}
}
