#include "Assets/Types/MeshType.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Graphics/Mesh.h"


// frt.Mesh's loader and the installed GpuGeometry pool (MeshType.h; AssetManager-Design §8.5; M9a decisions 23, 25, 33,
// 36). S0b's stub of R9b's file: the install functions are complete (R9a's tests and Core-Test's listener use them from
// stage 0); the type refuses every load until R9b ("arrives with R9b"), and nothing registers it as frt.Mesh's Runtime
// before then (Assets/CoreAssetTypes.cpp).
namespace frt::assets
{
namespace
{
IGeometryPool* InstalledPool = nullptr;

class CMeshTypeStub final : public IAssetType
{
public:
	CMeshTypeStub () noexcept
	{
		Info.Name = MeshTypeName;
		Info.TypeVersion = MeshTypeVersion;
		Info.Runtime = this;
	}

	const SAssetTypeInfo& GetInfo () const override { return Info; }

	EDecodeResult Decode (const SDecodeInput& /*In*/, SDecodeOutput& Out) const override
	{
		Out.ErrorCode = Load001;
		Out.ErrorText = FString("loading frt.Mesh arrives with R9b");
		return EDecodeResult::Failed;
	}

	EFinalizeResult Finalize (SFinalizeContext& Context, SDecodeOutput&& /*In*/, void*& /*InOutPayload*/) const override
	{
		Context.ErrorCode = Load001;
		Context.ErrorText = FString("loading frt.Mesh arrives with R9b");
		return EFinalizeResult::Failed;
	}

	void Unload (void* /*Payload*/, SUnloadContext& /*Context*/) const override {}

	const void* GetPlaceholder (EPlaceholder /*Kind*/, reflect::TypeId /*Type*/, reflect::TypeId /*RowType*/) const override
	{
		// Loading and Failed alike, an empty mesh (decision 36).
		static const graphics::SMesh placeholder {};
		return &placeholder;
	}

	IResidencyPool* GetPool () const override { return InstalledPool; }

private:
	SAssetTypeInfo Info;
};
}


const IAssetType& GetMeshAssetType () noexcept
{
	static const CMeshTypeStub type;
	return type;
}

void SetGeometryPool (IGeometryPool* Pool) noexcept
{
	InstalledPool = Pool;
}

IGeometryPool* GetInstalledGeometryPool () noexcept
{
	return InstalledPool;
}
}
