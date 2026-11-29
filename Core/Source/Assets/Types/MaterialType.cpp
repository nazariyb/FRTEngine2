#include "Assets/Types/MaterialType.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Types/DataAssetType.h"


// frt.Material's loader and the material bridge (MaterialType.h). M7 stage 0: the declarations' stub, which piece R7
// replaces. Only frt.Material's registration (GetInfo: decision 22's DocumentType, DocumentBuilder and Runtime) and the
// installed-bridge pointer are complete; the type refuses every decode ("arrives with R7") and the bridge holds nothing.
namespace frt::assets
{
namespace
{
CMaterialBridge* InstalledBridge = nullptr;

class CMaterialType final : public IAssetType
{
public:
	CMaterialType () noexcept
	{
		Info.Name = "frt.Material";
		Info.TypeVersion = graphics::MaterialTypeVersion;
		Info.Runtime = this;
		Info.DocumentType = "frt.Material";
		Info.DocumentBuilder = "Material";
	}

	const SAssetTypeInfo& GetInfo () const override { return Info; }

	EDecodeResult Decode (const SDecodeInput& /*In*/, SDecodeOutput& Out) const override
	{
		Out.ErrorCode = Load001;
		Out.ErrorText = FString("frt.Material does not load through the asset manager yet: arrives with R7");
		return EDecodeResult::Failed;
	}

	EFinalizeResult Finalize (SFinalizeContext& Context, SDecodeOutput&& /*In*/, void*& /*InOutPayload*/) const override
	{
		Context.ErrorCode = Load001;
		Context.ErrorText = FString("frt.Material does not load through the asset manager yet: arrives with R7");
		return EFinalizeResult::Failed;
	}

	void Unload (void* /*Payload*/, SUnloadContext& /*Context*/) const override {}

	const void* GetPlaceholder (EPlaceholder /*Kind*/, reflect::TypeId /*Type*/, reflect::TypeId /*RowType*/) const override
	{
		static const graphics::SMaterial placeholder {};
		return &placeholder;
	}

	IResidencyPool* GetPool () const override { return GetDataTypesPool(); }

private:
	SAssetTypeInfo Info;
};
}


const IAssetType& GetMaterialAssetType () noexcept
{
	static const CMaterialType type;
	return type;
}


// Not implemented until R7: the bridge holds nothing.
struct CMaterialBridge::SImpl
{
};

CMaterialBridge::CMaterialBridge ()
	: Impl(std::make_unique<SImpl>())
{
}

CMaterialBridge::~CMaterialBridge () = default;

memory::TRefShared<graphics::SMaterial> CMaterialBridge::RegisterDefault (SAssetId64 /*Id*/, const graphics::SMaterial& /*Default*/,
	const std::filesystem::path& /*SourcePath*/)
{
	return {};   // not implemented until R7
}

memory::TRefShared<graphics::SMaterial> CMaterialBridge::ApplyAsset (SAssetId64 /*Id*/, const graphics::SMaterialData& /*Data*/,
	uint64 /*PresentMask*/, std::span<const SAssetId64> /*TextureIds*/)
{
	return {};   // not implemented until R7
}

memory::TRefShared<graphics::SMaterial> CMaterialBridge::FindLive (SAssetId64 /*Id*/) const
{
	return {};   // not implemented until R7
}

const SMaterialBridgeEntry* CMaterialBridge::GetEntry (SAssetId64 /*Id*/) const
{
	return nullptr;   // not implemented until R7
}

void CMaterialBridge::ForEachLive (TFunctionRef<void (SAssetId64 Id, const SMaterialBridgeEntry& Entry)> /*Visit*/) const
{
}

void CMaterialBridge::SetRawFilePaths (const IRawFilePaths* /*Paths*/)
{
}

bool CMaterialBridge::IsEmpty () const
{
	return true;
}

void CMaterialBridge::SetUnloadDropsLiveForTest (bool /*bDrop*/) noexcept
{
	// not implemented until R7: the stub's Unload drops nothing, and its bridge holds nothing to drop
}


void SetMaterialBridge (CMaterialBridge* Bridge) noexcept
{
	InstalledBridge = Bridge;
}

CMaterialBridge* GetInstalledMaterialBridge () noexcept
{
	return InstalledBridge;
}
}
