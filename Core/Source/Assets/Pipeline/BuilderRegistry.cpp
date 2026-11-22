#include "Assets/Pipeline/BuilderRegistry.h"

#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Log/Log.h"
#include "Reflect/TypeRegistry.h"


// Stage-0 stub (design M6 brief, S0 item 8): a registry that holds nothing - a game builder's registration is refused
// with one Verbose line (never fatal: CGameModule counts it; Verbose, so the many test loads of Core-TestGame print
// nothing), and a release has nothing to forget. Piece C6 replaces this file with the builder registry.
namespace frt::assets
{
namespace
{
bool RefuseGameBuilder (void* Context, const IAssetBuilder* Builder)
{
	const reflect::SRegisterContext& context = *static_cast<const reflect::SRegisterContext*>(Context);
	log::Verbose(log::Assets, "{}: game builder '{}' refused: the builder registry takes game builders from M6 piece C6",
		context.ModuleName, Builder != nullptr ? FStringView(Builder->GetInfo().Name) : FStringView());
	return false;
}
}

CBuilderRegistry& CBuilderRegistry::Get ()
{
	static CBuilderRegistry registry;
	return registry;
}

void CBuilderRegistry::ReleaseModule (const platform::SModuleImage& /*Image*/)
{
}

SBuilderRegistrar MakeBuilderRegistrar (const reflect::SRegisterContext& Context)
{
	return SBuilderRegistrar { const_cast<reflect::SRegisterContext*>(&Context), &RefuseGameBuilder };
}
}
