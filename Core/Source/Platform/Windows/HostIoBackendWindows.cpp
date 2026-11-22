#include "Platform/IoBackend.h"

#include "Platform/BlockingIoBackend.h"


namespace frt::platform
{
/**
 * The game and editor hosts' I/O backend (AssetManager-Design §8.6, §8.15; M6 decisions 13, 17). CAssetStage creates one
 * per process from the [Assets] keys (SIoBackendDesc).
 *
 * On M6's integration branch, until piece D6b merges CDirectStorageIoBackend, this returns the synchronous
 * CBlockingIoBackend, so a host's main thread reads synchronously there and Desc changes nothing (decision 17). That
 * body never reaches main: verify's host steps require "backend=DirectStorage" once D6b is in (O6b), and D6b replaces
 * exactly this function's body (and declares its backend's factory here, so no DirectStorage type leaves its file).
 */
std::unique_ptr<IIoBackend> CreateHostIoBackend (const SIoBackendDesc& /*Desc*/)
{
	return std::make_unique<CBlockingIoBackend>();
}
}
