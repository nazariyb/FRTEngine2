#include "Platform/IoBackend.h"

#include <filesystem>
#include <utility>

#include "Log/Log.h"
#include "Platform/Platform.h"


namespace frt::platform
{
// CDirectStorageIoBackend's factory (Platform/Windows/DirectStorageIoBackend.cpp, which has no header, so that no
// DirectStorage type leaves it): a backend over RuntimeDirectory/dstorage.dll, or null with the reason - the file or
// an entry point missing, the configuration or a queue refused - in OutError. DirectStorageIoBackendTest declares it
// too, for a runtime directory of its own.
FRT_CORE_API std::unique_ptr<IIoBackend> CreateDirectStorageIoBackend (
	const SIoBackendDesc& Desc,
	const std::filesystem::path& RuntimeDirectory,
	FString* OutError);

/**
 * The game and editor hosts' I/O backend (AssetManager-Design §8.6, §8.15; M6 decisions 10, 17, 18):
 * CDirectStorageIoBackend over the dstorage.dll and dstoragecore.dll the prebuild step copies beside the executable.
 * Beside it, not in a subdirectory: dstorage.dll looks for DStorageCore.dll in System32 and then in the executable's
 * directory only (DirectStorageIoBackendTest's layout proof). CAssetStage creates one per process from the [Assets]
 * keys (SIoBackendDesc). There is no fallback (§18 D13): a missing runtime file or entry point returns null with the
 * message naming it, logged here and given to the host, which shows it and stops. AssetTool and the cooker use
 * CreateBlockingIoBackend and never load DirectStorage.
 */
std::unique_ptr<IIoBackend> CreateHostIoBackend (const SIoBackendDesc& Desc, FString* OutError)
{
	FString error;
	std::unique_ptr<IIoBackend> backend = CreateDirectStorageIoBackend(Desc, GetExecutablePath().parent_path(), &error);
	if (backend == nullptr)
	{
		log::Error("platform", "{}", error);
		if (OutError != nullptr)
		{
			*OutError = std::move(error);
		}
	}
	return backend;
}
}
