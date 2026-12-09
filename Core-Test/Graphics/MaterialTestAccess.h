#pragma once

#include "Graphics/Render/MaterialLibrary.h"


namespace frt::test
{
/**
 * The fixture CMaterialLibrary::CEngineAccess befriends (Graphics/Render/MaterialLibrary.h; M7 decision 1): tests attach a
 * material library to a stage and detach it (Graphics/Render/MaterialLibraryAttach.h, decision 48) as CEngine does, without
 * an engine. One definition, here, for every test that needs it.
 *   test::CMaterialTestAccess::Engine(Library).Attach(SMaterialLibraryAttach { ... });
 */
class CMaterialTestAccess
{
public:
	[[nodiscard]] static graphics::CMaterialLibrary::CEngineAccess Engine (graphics::CMaterialLibrary& Library) noexcept
	{
		return graphics::CMaterialLibrary::CEngineAccess(Library);
	}
};
}
