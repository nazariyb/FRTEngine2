#include "Reflect/TypeRegistry.h"


// Stage-0 stub (design M5 brief, S0 item 2): every declaration links and answers "nothing registered", so start-up and
// Core-Test can call them before the registry exists. Piece A5 replaces this file.
namespace frt::reflect
{
namespace
{
SCoreTypeIds gCoreTypeIds;

bool RegisterThroughStub (void* /*Context*/, const STypeDesc* /*Type*/)
{
	return false;
}
}

CTypeRegistry& CTypeRegistry::Get ()
{
	static CTypeRegistry instance;
	return instance;
}

CTypeRegistry::CTypeRegistry () noexcept = default;

CTypeRegistry::~CTypeRegistry () = default;

TypeId CTypeRegistry::Register (const STypeDesc& /*Desc*/, const SRegisterContext& /*Context*/)
{
	return InvalidTypeId;
}

void CTypeRegistry::Finalize ()
{
}

STypeLookup CTypeRegistry::Find (FStringView /*Name*/) const noexcept
{
	return {};
}

const STypeInfo* CTypeRegistry::Get (TypeId /*Type*/) const noexcept
{
	return nullptr;
}

bool CTypeRegistry::IsBound (TypeId /*Type*/) const noexcept
{
	return false;
}

uint32 CTypeRegistry::GetCount () const noexcept
{
	return 0u;
}

const void* CTypeRegistry::GetDefaultInstance (TypeId /*Type*/)
{
	return nullptr;
}

void CTypeRegistry::ReleaseModule (const platform::SModuleImage& /*Image*/)
{
}

void CTypeRegistry::VerifyReleased (const platform::SModuleImage& /*Image*/) const
{
}

STypeRegistrar MakeTypeRegistrar (const SRegisterContext& /*Context*/)
{
	return STypeRegistrar { nullptr, &RegisterThroughStub };
}

void FinalizeRegistrations ()
{
	CTypeRegistry::Get().Finalize();
}

const SCoreTypeIds& core_types::Get () noexcept
{
	return gCoreTypeIds;
}
}
