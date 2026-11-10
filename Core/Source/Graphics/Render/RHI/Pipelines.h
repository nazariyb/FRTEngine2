#pragma once

#include <filesystem>
#include <span>
#include <utility>
#include <vector>

#include <nvrhi/nvrhi.h>

#include "Containers/StringMap.h"
#include "Functional/MulticastDelegate.h"
#include "Graphics/Render/RHI/ShaderCache.h"
#include "Graphics/Render/RHI/ShaderCompiler.h"


namespace frt::assets
{
class CFileWatcherService;
struct SFileChange;
}


namespace frt::graphics::rhi
{
class CDevice;
class CLiveNvrhiObjects;

/**
 * The engine's global graphics root signature, which only native code still uses (interim until W8, brief 4.13): the
 * native graphics PSOs and CRenderContext's native graphics adapter, for the graphics islands, take it:
 *   param 0  b0  root constants (RootConstantCount DWORDs)  - small per-draw values
 *   param 1  b1  root CBV, frame constants                   - FrameData.h's SFrameConstants
 *   param 2  b2  root CBV, pass constants                    - per pass: the graphics volatile pass constant buffer
 *   param 3  t0  root SRV, scene TLAS
 *   s0..s5       static samplers (Common/Bindings.hlsli)
 * Compute and ray-tracing programs are nvrhi pipelines on the global binding contract instead (RHI/GlobalBindings.h),
 * which reaches the same registers. All other resources are reached through ResourceDescriptorHeap[] with indices
 * carried in the constants, so a pass never builds descriptor tables.
 */
enum ERootParameter : uint32
{
	RootParam_Constants = 0,
	RootParam_FrameConstants = 1,
	RootParam_PassConstants = 2,
	RootParam_SceneTlas = 3,
	RootParam_Count
};

inline constexpr uint32 RootConstantCount = 16u;

using HPipeline = uint32;
inline constexpr uint32 InvalidPipelineHandle = 0xFFFFFFFFu;

struct SGraphicsPipelineDesc
{
	SShaderCompileDesc VertexShader;
	SShaderCompileDesc PixelShader;
	std::vector<D3D12_INPUT_ELEMENT_DESC> InputLayout;   // empty = no IA (fullscreen passes)
	DXGI_FORMAT RenderTargetFormats[8] = {};
	uint32 RenderTargetCount = 1u;
	DXGI_FORMAT DepthFormat = DXGI_FORMAT_UNKNOWN;
	bool bDepthTest = false;
	bool bDepthWrite = false;
	D3D12_COMPARISON_FUNC DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL; // reversed Z
	D3D12_CULL_MODE CullMode = D3D12_CULL_MODE_NONE;
	bool bAlphaBlend = false;
	D3D12_PRIMITIVE_TOPOLOGY_TYPE Topology = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
};

// A ray-tracing program (brief 4.8): one DXIL library that exports RayGen, Miss, ClosestHit and AnyHit, made into a
// pipeline of ray generation, miss and one triangle hit group of closest hit and any hit, none with local arguments,
// on the global binding contract. The sizes bound what the library's shaders pass: the payload, the hit attributes
// (a triangle's barycentrics) and how deep a TraceRay may nest.
struct SRayTracingPipelineDesc
{
	SShaderCompileDesc Library;
	uint32 MaxPayloadBytes = 32u;
	uint32 MaxAttributeBytes = 8u;
	uint32 MaxRecursionDepth = 1u;
};

// The one translation of a ray-tracing program into nvrhi's description, every field set (brief 4.8): the shaders
// RayGen and Miss under those export names, and the hit group HitGroup of ClosestHit and AnyHit, each an entry of
// Library taken with its shader type (D3D12 ignores the type, Vulkan will not), without an intersection shader or a
// local binding layout, not procedural; Layouts as the global binding layouts (CGlobalBindings::GetPipelineLayouts);
// Desc's three sizes, where nvrhi's default payload is 0; hlslExtensionsUAV -1, as there is no NVAPI, and neither
// opacity micromaps nor clusters. It needs no device: Core-Test checks it with a fake library, as nvrhi's validation
// layer forwards the description unchecked.
FRT_CORE_API nvrhi::rt::PipelineDesc MakeRayTracingPipelineDesc (const SRayTracingPipelineDesc& Desc,
	nvrhi::IShaderLibrary& Library, const nvrhi::BindingLayoutVector& Layouts);

/**
 * Every compiled program - compute, graphics, ray tracing - by kind and name, with hot
 * reload in dev builds: a program records the files its build read (the source and every include
 * opened), and when the file watcher reports one of them changed - its write time differs from the
 * one the build saw - the program is marked, and RebuildChangedPrograms builds exactly the marked
 * ones again (the renderer calls it once per frame, before the scene is drawn). The watcher watches
 * the shader root, and the directory of any file a build read from outside it.
 */
class FRT_CORE_API CPipelineLibrary
{
public:
	// Programs are compiled through Shaders (the shader cache: DXIL from the DDC when it has it).
	// LiveObjects: the backend's live-object guard (CDevice keeps its own private), which every compute and ray-tracing
	// pipeline and every shader table joins and which outlives Shutdown. Watcher: the file watcher hot reload listens to
	// (Assets/FileWatcherService.h), which must outlive Shutdown; null watches nothing, and nothing is rebuilt (Release
	// builds).
	void Init (CDevice& Device, CLiveNvrhiObjects& LiveObjects, CShaderCache& Shaders,
		assets::CFileWatcherService* Watcher = nullptr);
	// Releases every program, the compute and ray-tracing pipelines and the shader tables through the device's
	// fence-keyed queue (N8), and ends the watcher's subscriptions.
	void Shutdown ();
	CPipelineLibrary () = default;
	// Ends the watcher's subscriptions, should Shutdown not have run.
	~CPipelineLibrary ();
	// Pinned: its watcher subscriptions call back into it.
	CPipelineLibrary (const CPipelineLibrary&) = delete;
	CPipelineLibrary& operator= (const CPipelineLibrary&) = delete;

	// Interim until W8 (brief 4.13): the engine graphics root signature, for the graphics PSOs and the graphics adapter.
	ID3D12RootSignature* GetGraphicsRootSignature () const { return GraphicsRootSignature.Get(); }

	// Programs are identified by kind + name. Creating one that already exists returns the
	// existing handle (debug builds assert the description matches), so every instance of a
	// pass - one per render view - shares one compiled program and one hot-reload watch.
	// A compute program is an nvrhi compute pipeline over the global binding contract
	// (CGlobalBindings::GetPipelineLayouts); a graphics program is still a native PSO (until W8). A ray-tracing
	// program compiles its library here, as the others compile their shaders, and GetShaderTable makes its nvrhi
	// pipeline and shader table from it.
	HPipeline CreateCompute (FStringView Name, const SShaderCompileDesc& Shader);
	HPipeline CreateGraphics (FStringView Name, const SGraphicsPipelineDesc& Desc);
	HPipeline CreateRayTracing (FStringView Name, const SRayTracingPipelineDesc& Desc);
	// Whether the program has a usable object, of any kind: its nvrhi pipeline for a compute program, its PSO for a
	// graphics one, its shader table for a ray-tracing one. So whether any build of it succeeded, as a failed rebuild
	// keeps the old object (hot reload). It builds nothing: a ray-tracing program has a table only once GetShaderTable
	// built one. False for an invalid handle.
	bool IsReady (HPipeline Handle) const;
	// The compute program's nvrhi pipeline: null for an invalid handle or before a build succeeded. Debug and
	// Development assert that a valid handle names a compute program.
	nvrhi::IComputePipeline* GetCompute (HPipeline Handle) const;
	// The graphics program's PSO (interim until W8): null for an invalid handle or before a build succeeded. Graphics
	// handles only: Debug and Development assert the kind, so a compute readiness test left on Get() stops the first
	// frame instead of skipping its pass.
	ID3D12PipelineState* Get (HPipeline Handle) const;
	// The ray-tracing program's shader table, over its nvrhi pipeline: null for an invalid handle and before a build
	// succeeded. When the library compiled at a version no build was attempted at (its first, or a hot reload's), the
	// attempt is recorded first and then the pipeline is built: createShaderLibrary over the DXIL,
	// createRayTracingPipeline over MakeRayTracingPipelineDesc, and an uncached table of RayGen, Miss and HitGroup, a
	// record each. A failure keeps the previous pipeline and table and logs once, as it is retried only at the next
	// version of the library. Uncached, the table has no buffer of its own: nvrhi writes it into the command list's
	// upload pool at its first setRayTracingState there. Building records nothing on a command list, so it may run
	// anywhere on the render thread, where pipelines are created and released. Debug and Development assert that a
	// valid handle names a ray-tracing program.
	nvrhi::rt::IShaderTable* GetShaderTable (HPipeline Handle);

	// Recompiles every program the file watcher reported a changed source or include of. Successful
	// rebuilds replace the old object (old one is released after the GPU is done with it);
	// failures keep the previous object and print the compiler log. True when one was rebuilt.
	bool RebuildChangedPrograms ();
	void SetHotReloadEnabled (bool bEnabled) { bHotReload = bEnabled; }

	// Every compile error since the last successful reload, for the UI.
	const std::vector<FString>& GetErrors () const { return Errors; }
	// Programs rebuilt successfully by hot reload since Init.
	uint64 GetHotReloadCount () const { return HotReloads; }
	// Every file a program's build read, once, with the number of programs that read it; sorted by
	// path. For tools and tests (the editor's smoke test edits one in a copy of the shaders).
	std::vector<std::pair<std::filesystem::path, uint32>> GetWatchedFiles () const;

	CShaderCache& GetShaderCache () { return *Shaders; }

private:
	enum class EKind : uint8 { Compute, Graphics, RayTracing };
	static_assert(static_cast<size_t>(EKind::RayTracing) == 2u, "ProgramIndex holds one map per kind");

	struct SWatchedFile
	{
		std::filesystem::path Path;
		std::filesystem::file_time_type WriteTime;
	};

	struct SProgram
	{
		FString Name;
		EKind Kind = EKind::Compute;
		SShaderCompileDesc Shader;           // compute
		SGraphicsPipelineDesc Graphics;       // graphics
		SRayTracingPipelineDesc RayTracing;   // ray tracing
		nvrhi::ComputePipelineHandle ComputePipeline;   // compute: the shader lives in its description
		ComPtr<ID3D12PipelineState> Pso;                 // graphics (until W8)
		SShaderBinary Library;                           // ray tracing: the DXIL of the last library that compiled
		uint32 Version = 0u;
		// Ray tracing: the library version GetShaderTable last attempted a build at (0: none yet), and what the last
		// build that succeeded made, the table holding its pipeline.
		uint32 BuiltVersion = 0u;
		nvrhi::rt::PipelineHandle RayTracingPipeline;
		nvrhi::rt::ShaderTableHandle ShaderTable;
		std::vector<SWatchedFile> Watched;
		// The watcher reported a file of Watched changed: RebuildChangedPrograms builds it again.
		bool bChanged = false;
	};

	uint32 FindOrAdd (EKind Kind, FStringView Name, SProgram&& Program);
	bool Build (SProgram& Program);
	// GetShaderTable's build: the nvrhi pipeline and its table from the program's library.
	bool BuildRayTracingPipeline (SProgram& Program);
	void Watch (SProgram& Program, const std::vector<std::filesystem::path>& Dependencies);
	// Subscribes Directory to the watcher, unless a watched directory holds it already.
	void WatchDirectory (const std::filesystem::path& Directory);
	void Unwatch ();
	void OnFilesChanged (std::span<const assets::SFileChange> Changes);

	CDevice* Device = nullptr;
	CLiveNvrhiObjects* LiveObjects = nullptr;
	CShaderCache* Shaders = nullptr;
	ComPtr<ID3D12RootSignature> GraphicsRootSignature;
	std::vector<SProgram> Programs;
	TStringMap<uint32> ProgramIndex[3];   // per EKind: name -> Programs index
	std::vector<FString> Errors;
	bool bHotReload = true;
	bool bAnyChanged = false;
	uint64 HotReloads = 0u;
	assets::CFileWatcherService* FileWatcher = nullptr;
	std::vector<std::pair<std::filesystem::path, SDelegateHandle>> WatchedDirectories;
};
}
