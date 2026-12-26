#pragma once

#include <initializer_list>

#include "Containers/String.h"
#include "Platform/ModuleRelease.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"


namespace frt::test
{
/**
 * Test types in the process-wide type registry for the length of a scope (M5 brief, "Types in Core-Test"): registers the
 * listed descriptors (and their same-image closure) through MakeTypeRegistrar, under a fake module image of its own and
 * the given module name and code stamp, and finalizes. On destruction (or Release) it runs the module-release barrier
 * for that image (platform::RunModuleRelease), with itself as the type registry's listener for the ReleaseModule and
 * Verify phases, so every type it registered becomes a released stub and the registry is back to the Core set: a later
 * registration of the same names rebinds the same TypeIds.
 *
 * Declare it after FRT_TEST_MEMORY_POOL when the types' default instances are used: they are destroyed at the release.
 * The benchmark types are registered this way in every configuration; Core-TestGame's are not (it exists in Debug and
 * Development only). Capacity and refusal tests use a local CTypeRegistry instead.
 *
 *     test::CScopedTestTypes types { test::TypeDescOf<SWeapon>() };
 *     ASSERT_TRUE(types.IsRegistered());
 *     const reflect::TypeId weapon = test::CScopedTestTypes::Find<SWeapon>();
 */
template <typename T>
[[nodiscard]] constexpr const reflect::STypeDesc* TypeDescOf () noexcept
{
	return reflect::TTypeDescOf<T>::Value;
}


class CScopedTestTypes final : private platform::IModuleReleaseListener
{
public:
	explicit CScopedTestTypes (
		std::initializer_list<const reflect::STypeDesc*> Types,
		FStringView ModuleName = "Core-Test.Types",
		const platform::SCodeStamp& CodeStamp = {})
		: Name(ModuleName)
	{
		Context.Image = platform::SModuleImage { ImageBytes, ImageBytes + sizeof(ImageBytes) };
		Context.CodeStamp = CodeStamp;
		Context.ModuleName = Name.View();
		bListening = platform::AddModuleReleaseListener(*this);
		const reflect::STypeRegistrar registrar = reflect::MakeTypeRegistrar(Context);
		bRegistered = bListening;
		for (const reflect::STypeDesc* type : Types)
		{
			const bool bType = registrar.Register(registrar.Context, type);
			bRegistered = bRegistered && bType;
		}
		reflect::FinalizeRegistrations();
	}

	virtual ~CScopedTestTypes () override
	{
		Release();
		if (bListening)
		{
			platform::RemoveModuleReleaseListener(*this);
		}
	}

	CScopedTestTypes (const CScopedTestTypes&) = delete;
	CScopedTestTypes& operator= (const CScopedTestTypes&) = delete;

	// Every listed type was registered (and the release listener added).
	[[nodiscard]] bool IsRegistered () const noexcept { return bRegistered; }
	[[nodiscard]] const platform::SModuleImage& GetImage () const noexcept { return Context.Image; }
	[[nodiscard]] const reflect::SRegisterContext& GetContext () const noexcept { return Context; }

	// The barrier for this scope's image, once; the destructor calls it.
	void Release ()
	{
		if (!bReleased)
		{
			bReleased = true;
			platform::RunModuleRelease(Context.Image, platform::SModuleReleaseSteps {});
		}
	}

	// The TypeId the process-wide registry has for T's name (InvalidTypeId when none).
	template <typename T>
	[[nodiscard]] static reflect::TypeId Find () noexcept
	{
		return reflect::CTypeRegistry::Get().Find(reflect::TTypeTraits<T>::Name).Type;
	}

private:
	virtual void OnModuleRelease (platform::EModuleReleasePhase Phase, const platform::SModuleImage& Image) override
	{
		if (Image.Begin != Context.Image.Begin || Image.End != Context.Image.End)
		{
			return;
		}
		if (Phase == platform::EModuleReleasePhase::ReleaseModule)
		{
			reflect::CTypeRegistry::Get().ReleaseModule(Image);
		}
		else if (Phase == platform::EModuleReleasePhase::Verify)
		{
			(void)reflect::CTypeRegistry::Get().VerifyReleased(Image);
		}
	}

	uint8 ImageBytes[16] = {};
	FString Name;
	reflect::SRegisterContext Context;
	bool bListening = false;
	bool bRegistered = false;
	bool bReleased = false;
};
}
