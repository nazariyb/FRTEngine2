#pragma once

#include <filesystem>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Tools/ExternalTool.h"
#include "Assets/Tools/ToolBridge.h"
#include "Assets/Tools/ToolLocate.h"
#include "Containers/String.h"
#include "Platform/Process.h"


/**
 * Blender, the code list's one tool (design §7.12; M9c decisions 15, 16, 19-21 and 23): Blender's facts alone, and the
 * IExternalTool that CExternalTools runs it through. Everything a process of it does is the tool-independent bridge's
 * (CToolBridge, Assets/Tools/ToolBridge.h); this file gives that bridge
 * - where Blender installs (GetBlenderInstallLayout: Program Files' "Blender Foundation/Blender <version>/blender.exe" and
 *   Steam's steamapps/common/Blender/blender.exe, 4.2 the oldest accepted) and its glTF exporter's file (the identity
 *   cache's second stat, GetBlenderExporterFile);
 * - its command line and environment (decision 19): blender --background --factory-startup --disable-autoexec
 *   --offline-mode --python-use-system-env --python-exit-code 1 --python <engine>/Tools/Blender/frt_export.py -- --pipe
 *   <pipe>; this process's environment without BLENDER_*, OCIO*, PYTHON* and TMPDIR, then PYTHONHASHSEED=0,
 *   PYTHONNOUSERSITE=1 and BLENDER_USER_RESOURCES=<process directory>/user, TEMP and TMP at <process directory>/temp;
 * - how a hello becomes its identity: "<version_string> <build_hash[:12]> io_scene_gltf2 <exporter_version>", and which
 *   hello is refused (exporter arguments missing, Blender older than 4.2, hash randomization on);
 * - and its BridgeVersion (decision 23), which stands for all of the above in every Blender step's key.
 *
 * Locate (decision 15) only stats and reads small files: the setting or the candidates, their version resources,
 * libraryfolders.vdf, the identity cache and the export script (its hash, known whatever the answer: decision 29's label
 * key holds it). A process's hello this session is the identity's truth, ahead of the identity cache (decision 16).
 */
namespace frt::assets
{
// Blender's install layout (decision 15).
[[nodiscard]] FRT_CORE_API const SToolInstallLayout& GetBlenderInstallLayout ();
// <exe dir>/<major.minor>/scripts/addons_core/io_scene_gltf2/__init__.py: the exporter whose size and time are the identity
// cache's second stat (decision 16).
[[nodiscard]] FRT_CORE_API std::filesystem::path GetBlenderExporterFile (
	const std::filesystem::path& Exe,
	const platform::SFileVersion& Version);
// <engine>/Tools/Blender/frt_export.py.
[[nodiscard]] FRT_CORE_API std::filesystem::path GetBlenderExportScript ();
// Decision 23's constant (see BlenderTool.cpp for what it covers).
[[nodiscard]] FRT_CORE_API SGuid GetBlenderBridgeVersion () noexcept;
// Blender's facts for a CToolBridge.
[[nodiscard]] FRT_CORE_API SToolBridgeDesc MakeBlenderBridgeDesc ();
/**
 * What a Blender process of Launch starts as, and what the bridge sends it, as text (ToolProtocolTest's golden; decision
 * 23): its BridgeVersion, its command line, the environment rules, the temporary directory, and an export message of a
 * request with every setting the script takes. A change of any line needs a new BridgeVersion.
 */
[[nodiscard]] FRT_CORE_API FString DescribeBlenderLaunch (const SToolLaunch& Launch);


// What CExternalTools gives Blender's locate: the host's settings (decision 14) and, in tests, the locator's seam.
struct SBlenderLocateConfig
{
	FString ExplicitExe;                                                              // [Tools] BlenderExe: used as given
	std::optional<SToolSearchRoots> Roots;                                            // nullopt: the platform's Program Files and Steam folders
	std::filesystem::path ExeOverride;                                                // tests: Blender is this executable, whatever else says
	std::vector<FString> PrependArguments;                                            // tests: before Blender's own arguments
	std::vector<std::pair<std::filesystem::path, platform::SFileVersion>> Versions;   // tests: instead of a version resource
	uint32 Processes = 1u;
	uint32 IdleExitSec = 300u;
	uint32 TimeoutSec = 600u;
	std::filesystem::path DdcRoot;
};


class FRT_CORE_API CBlenderTool final : public IExternalTool
{
public:
	CBlenderTool ();
	virtual ~CBlenderTool () override;

	// The next locate reads Config; a Retry makes it try to start again after a start failure ("Reconfigure ... tries
	// again", decision 18). Owner thread.
	void SetLocateConfig (SBlenderLocateConfig Config, bool bRetryStart);

	[[nodiscard]] virtual const SExternalToolInfo& GetInfo () const override;
	virtual bool Locate (SToolIdentity& Out, FString& OutReason) override;
	virtual bool EnsureIdentity (SToolIdentity& Out, FString& OutReason) override;
	virtual EBuildResult Run (const SToolRequest& Request, SToolResult& Out) override;
	virtual void Abort () override;
	virtual void Shutdown () override;

	[[nodiscard]] CToolBridge& GetBridge () noexcept { return Bridge; }

private:
	mutable std::mutex Mutex;
	SBlenderLocateConfig LocateConfig;
	CToolBridge Bridge;
};
}
