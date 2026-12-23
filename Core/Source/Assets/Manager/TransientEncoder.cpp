#include "Assets/Manager/TransientEncoder.h"

#include "Assets/Manager/AssetManager.h"
#include "Log/Log.h"


// CAssetManager::RegisterTransient's untyped half (AssetManager.h). The encoders of TransientEncoder.h are not built yet.
namespace frt::assets
{
CStreamableHandle CAssetManager::RegisterTransientPayload (FStringView TypeName, void* /*Payload*/, const SDerivedIdentity& Identity,
	std::source_location Where)
{
	log::Error(log::Assets, "RegisterTransient of a {} ({}) from {}:{}: not built yet, nothing is registered", TypeName, Identity.Generator,
		Where.file_name(), Where.line());
	return {};
}
}
