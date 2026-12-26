// The nvrhi port's GPU checks of wave W0c that need no nvrhi patch (Local/Design/RHI/Port/Port-Brief.md 4.1, W0c
// checks 1 and 3-7), on the D3D12 device RunD3D12 creates, with nvrhi's validation layer and the D3D12 debug layer
// on: PSO equivalence through TranslateGraphicsPipeline, writeTexture against today's footprint upload, the staging
// row pitch, volatile constant buffers, a native island followed by clearState, and the bindless table. Each check
// carries a negative control, run every time, that shows it can fail, and each must leave nvrhi, its validation layer
// and the debug layer without a single error or warning.
// Check 1 and the record programs of checks 5 and 6 translate with the engine's own TranslateGraphicsPipeline, from the
// Core-free RHI/GraphicsPipelineState.h, included below by its path (brief 7.5 item 5): the spike links no Core.
// The line citations of the engine's code in these files are f179a55's (the port's base), where check 1's reference,
// today's PSO code copied verbatim, comes from.
#pragma once

#include "Spike.h"
#include "../../../Core/Source/Graphics/Render/RHI/GraphicsPipelineState.h"

#include <windows.h>
#include <wrl/client.h>
#include <d3d12.h>

#include <nvrhi/d3d12.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>


namespace spike
{
using uint32 = std::uint32_t;

// The engine's graphics program state and its one translation into nvrhi's description.
using frt::graphics::rhi::SGraphicsPipelineState;
using frt::graphics::rhi::TranslateGraphicsPipeline;

// Called by RunD3D12 after its own checks, while Scene (and its TLAS, the t0 of the port's global sets) is alive.
void RunPortChecks (
	ID3D12Device* NativeDevice,
	ID3D12CommandQueue* Queue,
	nvrhi::IDevice* Device,
	const std::filesystem::path& ShaderDir,
	bool bValidation,
	bool bEnhancedBarriers,
	STestScene& Scene,
	CReport& Report);

// ---- Shared by the port checks ------------------------------------------------------------------


// What the checks write into b1 and b2 (PortCommon.hlsli).
struct SPortFrameConstants
{
	float Scale[4];
	uint32 Tags[4];
};


struct SPortPassConstants
{
	float Bias[4];
	uint32 Tags[4];
};


// The slots of SPortBindings' table, each written by one check only.
enum EPortSlot : uint32
{
	PortSlot_PsoTexture = 0u,       // check 1: the texture the shading pass samples
	PortSlot_Records = 1u,          // check 5: what each dispatch and draw read
	PortSlot_IslandTexture = 2u,    // check 6: the texture CsSample samples
	PortSlot_IslandOutputs = 3u,    // check 6: six outputs of the recording with clearState, then six without (3-14)
	PortSlot_IslandRecords = 15u,   // check 6: the graphics island's records with clearState, then without (15-16)
	PortSlot_Count = 17u
};


// The end state's binding contract (Port-Brief.md 2.7) as CGlobalBindings creates it since W6: the global layout (b0
// push constants, b1 and b2 volatile constant buffers, s0-s5, t0), the bindless layout, the six samplers, the three
// volatile constant buffers and one global set per pipeline kind, whose b2 are separate buffers (Q6). The table is the
// checks' own, so its slots start at TableBase in the heap; the shaders get absolute indices (check 7 covers base 0).
struct SPortBindings
{
	static constexpr uint32 PushConstantBytes = 64u;
	static constexpr uint32 FrameConstantBytes = 1024u;
	static constexpr uint32 PassConstantBytes = 4096u;
	static constexpr uint32 TableCapacity = 256u;

	nvrhi::BindingLayoutHandle GlobalLayout;
	nvrhi::BindingLayoutHandle BindlessLayout;
	nvrhi::BindingLayoutVector PipelineLayouts;   // { global, bindless }, as in every pipeline
	nvrhi::SamplerHandle Samplers[6];
	nvrhi::BufferHandle FrameConstants;
	nvrhi::BufferHandle ComputePassConstants;
	nvrhi::BufferHandle GraphicsPassConstants;
	nvrhi::BindingSetHandle ComputeSet;
	nvrhi::BindingSetHandle GraphicsSet;
	nvrhi::DescriptorTableHandle Table;
	uint32 TableBase = 0u;
};


struct SPortContext
{
	ID3D12Device* NativeDevice = nullptr;
	ID3D12CommandQueue* Queue = nullptr;
	nvrhi::IDevice* Device = nullptr;               // nvrhi's validation layer when validation is on
	nvrhi::d3d12::IDevice* D3D12Device = nullptr;   // reached through getNativeObject, never a cast (N14)
	std::filesystem::path ShaderDir;
	bool bValidation = false;
	bool bEnhancedBarriers = false;
	nvrhi::rt::IAccelStruct* SceneTlas = nullptr;
	SPortBindings Bindings;
};


// The six samplers of the global set, field by field as Port-Brief.md 2.7 specifies MakeSamplerDesc.
nvrhi::SamplerDesc MakePortSamplerDesc (uint32 Register);

// The global layout, the bindless layout over Capacity slots, and the global set of one kind: b2 is PassConstants.
nvrhi::BindingLayoutHandle CreatePortGlobalLayout (nvrhi::IDevice* Device);
nvrhi::BindingLayoutHandle CreatePortBindlessLayout (nvrhi::IDevice* Device, uint32 Capacity);
nvrhi::BindingSetHandle CreatePortGlobalSet (
	nvrhi::IDevice* Device,
	const SPortBindings& Bindings,
	nvrhi::IBuffer* PassConstants,
	nvrhi::rt::IAccelStruct* Tlas);

// The engine's global root signature as Pipelines.cpp CreateGlobalRootSignature built it, the compute one until W7 and
// the graphics one until W8 (at 54b58e5): b0 16 root constants, b1 and b2 root CBVs and t0 a root SRV (all
// DATA_STATIC_WHILE_SET_AT_EXECUTE), the static samplers of MakeSampler, the directly indexed CBV/SRV/UAV heap, and for
// graphics the input-assembler flag.
Microsoft::WRL::ComPtr<ID3D12RootSignature> CreateEngineRootSignature (ID3D12Device* Device, bool bInputAssembler);


// Today's SGraphicsPipelineDesc (Pipelines.h:50-64) without the shaders, which come as DXIL.
struct STodayGraphicsDesc
{
	std::vector<D3D12_INPUT_ELEMENT_DESC> InputLayout;   // empty = no IA (fullscreen passes)
	DXGI_FORMAT RenderTargetFormats[8] = {};
	uint32 RenderTargetCount = 1u;
	DXGI_FORMAT DepthFormat = DXGI_FORMAT_UNKNOWN;
	bool bDepthTest = false;
	bool bDepthWrite = false;
	D3D12_COMPARISON_FUNC DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
	D3D12_CULL_MODE CullMode = D3D12_CULL_MODE_NONE;
	bool bAlphaBlend = false;
	D3D12_PRIMITIVE_TOPOLOGY_TYPE Topology = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
};


// Today's graphics PSO, with the description filled as Pipelines.cpp:431-462 fills it (copied verbatim).
Microsoft::WRL::ComPtr<ID3D12PipelineState> CreateTodayGraphicsPipeline (
	ID3D12Device* Device,
	ID3D12RootSignature* RootSignature,
	const STodayGraphicsDesc& g,
	const std::vector<uint8_t>& Vs,
	const std::vector<uint8_t>& Ps);

// A program of the spike's Shaders directory: DXIL bytes, or an nvrhi shader (nullptr after a failed compile, which
// is reported).
bool CompilePortShader (
	const SPortContext& Context,
	const wchar_t* File,
	const wchar_t* EntryPoint,
	const wchar_t* Profile,
	std::vector<uint8_t>& OutBinary,
	CReport& Report);
nvrhi::ShaderHandle CreatePortShader (
	const SPortContext& Context,
	const wchar_t* File,
	const wchar_t* EntryPoint,
	const wchar_t* Profile,
	nvrhi::ShaderType Type,
	CReport& Report);

// Another nvrhi device over the same D3D12 device and queue, for checks that need a heap of their own or a message
// callback of their own; wrapped in the validation layer when the run has it on.
nvrhi::DeviceHandle CreateSideDevice (
	const SPortContext& Context,
	uint32 ShaderResourceViewHeapSize,
	nvrhi::IMessageCallback* Callback);


// A message callback for a side device that provokes one message on purpose: a message containing Expected is counted
// and printed as expected; every other message goes to the run's callback, where an error fails the run.
class CExpectedMessageCallback final : public nvrhi::IMessageCallback
{
public:
	explicit CExpectedMessageCallback (const char* InExpected)
		: Expected(InExpected)
	{}

	virtual void message (nvrhi::MessageSeverity Severity, const char* Text) override;

	const char* Expected = nullptr;
	uint32 Seen = 0u;
	std::string Text;
};


// Today's texture upload (Device.cpp:774-822): the footprints of every mip in one GetCopyableFootprints call, one
// staging allocation at 512-byte alignment, rows copied at the footprint pitch from tight source rows, one
// CopyTextureRegion per mip, recorded natively. The caller has put Destination in COPY_DEST and keeps Staging alive
// until the copy has run.
struct SNativeStaging
{
	Microsoft::WRL::ComPtr<ID3D12Resource> Buffer;   // UPLOAD heap, persistently mapped
	uint8_t* Mapped = nullptr;
	uint64_t Size = 0u;
	uint64_t Cursor = 0u;
};


bool CreateNativeStaging (ID3D12Device* Device, uint64_t Size, SNativeStaging& Out);
uint64_t GetTodayUploadBytes (ID3D12Device* Device, ID3D12Resource* Destination, uint32 MipCount);
bool RecordTodayTextureUpload (
	ID3D12Device* Device,
	ID3D12GraphicsCommandList* CommandList,
	SNativeStaging& Staging,
	ID3D12Resource* Destination,
	const std::vector<std::vector<uint8_t>>& MipData);

uint32 PortRandom (uint32& State);
uint64_t PortAlignUp (uint64_t Value, uint64_t Alignment);
void FillRandom (std::vector<uint8_t>& Bytes, uint32 Seed);

// The checks, in the brief's numbering.
void CheckPsoEquivalence (SPortContext& Context, CReport& Report);      // 1, PortPsoCheck.cpp
void CheckWriteTexture (SPortContext& Context, CReport& Report);        // 3, PortUploadChecks.cpp
void CheckStagingPitch (SPortContext& Context, CReport& Report);        // 4, PortUploadChecks.cpp
void CheckVolatileConstants (SPortContext& Context, CReport& Report);   // 5, PortBindingChecks.cpp
void CheckNativeIsland (SPortContext& Context, CReport& Report);        // 6, PortBindingChecks.cpp
void CheckBindlessTable (SPortContext& Context, CReport& Report);       // 7, PortBindingChecks.cpp
}
