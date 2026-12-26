#pragma once

#include <filesystem>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Platform/ModuleImage.h"


/**
 * Loading and freeing code modules (DLLs on Windows), and the facts about a module and a build's output file that the
 * game module's loader and its hot reload need (Engine/GameModule.h, design §6.1, §6.7). The one home of LoadLibrary,
 * GetProcAddress and FreeLibrary above the Windows implementation, so Engine/ includes no OS header (§8.15,
 * Tools/Lint/CheckPlatform.py).
 *
 * A module handle is opaque: on Windows the HMODULE, the image's base address, which GetModuleImage (ModuleImage.h)
 * takes as well. Main thread or any thread: the OS loader serializes these itself.
 */
namespace frt::platform
{
// What LoadModule reports when it fails: the OS error code (0 when there is none) and its text.
struct SModuleLoadError
{
	uint32 Code = 0u;
	FString Message;
};


/**
 * Loads the module at Path and returns its handle, or null (with the reason in *OutError). Its own imports resolve from
 * its directory first, then the application's (Windows: LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
 * LOAD_LIBRARY_SEARCH_DEFAULT_DIRS): a game module lives in its project, the engine's DLLs beside the host. Every
 * successful call takes a reference that UnloadModule drops.
 */
[[nodiscard]] FRT_CORE_API void* LoadModule (const std::filesystem::path& Path, SModuleLoadError* OutError = nullptr);

// The address of the exported symbol Name (an extern "C" function or variable), or null when the module exports none.
[[nodiscard]] FRT_CORE_API void* FindModuleSymbol (void* Module, const char* Name) noexcept;

// FindModuleSymbol as a function pointer of type F.
template <typename F>
[[nodiscard]] F FindModuleFunction (void* Module, const char* Name) noexcept
{
	return reinterpret_cast<F>(FindModuleSymbol(Module, Name));
}

// Drops the reference LoadModule took; the image is unmapped when it was the last one (its DLL_PROCESS_DETACH and
// static destructors run in this call). False when Module is no loaded module.
FRT_CORE_API bool UnloadModule (void* Module) noexcept;

// This process has the module whose file is Path mapped (any reference). What a test asserts after an unload: the
// image is really gone, not only one reference to it.
[[nodiscard]] FRT_CORE_API bool IsModuleLoaded (const std::filesystem::path& Path) noexcept;

// The handle of the executable's own image (Windows: the HINSTANCE every window class names).
[[nodiscard]] FRT_CORE_API void* GetExecutableModule () noexcept;

/**
 * Which build of the loaded module whose image is Image this is (SCodeStamp, ModuleImage.h): for a DLL the PDB GUID and
 * age of its CodeView debug record (the PE debug directory's RSDS entry), equal for every copy of one build and new for
 * every link; for the executable the PE TimeDateStamp. All zeros when the image carries neither (no debug record, or
 * an empty Image). Read from the mapped headers: call it while the module is loaded.
 */
[[nodiscard]] FRT_CORE_API SCodeStamp GetModuleBuildStamp (const SModuleImage& Image) noexcept;

// False while another process - the linker writing a DLL or its PDB - has the file open for writing (it cannot be
// opened without sharing); true once nobody has, and for a missing file.
[[nodiscard]] FRT_CORE_API bool IsFileWriteFinished (const std::filesystem::path& Path) noexcept;

// The process with this OS id still runs (one this process may not query counts as running: it exists). False for 0.
[[nodiscard]] FRT_CORE_API bool IsProcessAlive (uint32 ProcessId) noexcept;
}
