#pragma once

#include <vector>

#include <nvrhi/nvrhi.h>

#include "Core.h"
#include "CoreTypes.h"


namespace frt::gpu
{
struct SFrameConstants;
}


namespace frt::graphics::rhi
{
class CBindlessTable;
class CDevice;
class CLiveNvrhiObjects;

// The kinds of pipeline that bind a global set. Compute and graphics b2 are independent root arguments (brief Q6), so
// each kind has a pass constant buffer of its own; ray tracing binds as compute.
enum class EPipelineKind : uint8
{
	Compute,
	Graphics,
};

// The three volatile constant buffers of the global set.
enum class EConstantBuffer : uint8
{
	Frame,          // b1: gpu::SFrameConstants
	ComputePass,    // compute b2, which ray tracing shares
	GraphicsPass,   // graphics b2
};

/**
 * The global binding contract every program is compiled against (brief 2.7; Common/Bindings.hlsli): b0 as 64 bytes of
 * push constants, b1 the frame constants and b2 the pass constants as nvrhi volatile constant buffers, s0-s5 as six
 * nvrhi samplers, and t0 the scene TLAS, beside the bindless table's layout. Every pipeline lists {global, bindless}.
 * From them nvrhi builds one root signature of five parameters (d3d12-resource-bindings.cpp:416-599, 664-793): [0] 16
 * root constants at b0, [1] and [2] root CBVs at b1 and b2 (DATA_STATIC), [3] a sampler table s0-s5, [4] an SRV table
 * holding t0 (DATA_VOLATILE), visibility ALL, version 1.1, and CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED from the mutable
 * bindless layout, which adds no parameter: 16 + 2 + 2 + 1 + 1 = 22 DWORDs. nvrhi has neither static samplers nor root
 * SRVs, so the samplers are heap descriptors in every set's sampler table, field for field the static samplers they
 * replace (R1), and t0 is one table descriptor at the TLAS's data buffer address.
 *
 * The volatile buffers have no D3D12 resource (d3d12-buffer.cpp:72-76): a writeBuffer copies the bytes into the frame
 * list's upload pool and becomes the version every later state set and dispatch of that list binds; close() forgets
 * the versions. A state set whose buffer the list never wrote logs nvrhi's "[nvrhi] error: Attempted use of a volatile
 * constant buffer ..." and skips the binding (d3d12-resource-bindings.cpp:993-1001), in every configuration, so the
 * renderer calls WriteNeutralConstants right after every open().
 *
 * Every nvrhi object made here joins the backend's live-object guard (brief 4.0 rule 9), and everything dropped goes
 * through CDevice's fence-keyed queue (N8). Sets are created on first use, on the render thread, as pipelines are.
 */
class FRT_CORE_API CGlobalBindings
{
public:
	static constexpr uint32 PushConstantBytes = 64u;         // b0: the renderer's 16 root constants
	static constexpr uint32 FrameConstantBytes = 1024u;      // >= sizeof(gpu::SFrameConstants) = 816
	static constexpr uint32 PassConstantBytes = 4096u;       // >= sizeof(gpu::SRasterConstants) = 2880, the largest b2
	// D3D12 never reads maxVersions; Vulkan needs it, and nvrhi's validation refuses 0 (validation-device.cpp:420-434).
	static constexpr uint32 FrameConstantVersions = 64u;
	static constexpr uint32 PassConstantVersions = 1024u;
	static constexpr uint32 SamplerCount = 6u;

	// The sampler at s<Register>, 0 to 5 (Debug and Development assert it), as the static sampler it replaces
	// (f179a55's Pipelines.cpp MakeSampler, deleted in W8): s0 linear wrap, s1 linear clamp, s2 point clamp, s3 point
	// wrap, s4 anisotropic 16 wrap, s5 linear border; every one with the border (0,0,0,0), which is the static samplers'
	// TRANSPARENT_BLACK (nvrhi's default border is (1,1,1,1), nvrhi.h:1329), so each descriptor nvrhi writes
	// (d3d12-device.cpp:632-667) equals the static sampler field for field. Core-Test pins every field.
	static nvrhi::SamplerDesc MakeSamplerDesc (uint32 Register);
	// The global layout: visibility All, register space 0, and in this order PushConstants(0, 64),
	// VolatileConstantBuffer(1), VolatileConstantBuffer(2), Sampler(0) to Sampler(5), RayTracingAccelStruct(0).
	static nvrhi::BindingLayoutDesc MakeGlobalLayoutDesc ();
	// A volatile constant buffer's description: isConstantBuffer, isVolatile, no CPU access, its size, versions and
	// debug name ("FrameConstants", "ComputePassConstants", "GraphicsPassConstants").
	static nvrhi::BufferDesc MakeConstantBufferDesc (EConstantBuffer Buffer);
	// b1's neutral frame constants: RayCounterBuffer and BlueNoiseTexture FRT_INVALID_INDEX, every other byte zero. Not
	// all zeros, as a RayCounterBuffer of 0 would name bindless slot 0, the ray counters' UAV. WriteNeutralConstants
	// writes them after open(), and PrepareScene binds them for the scene's dispatches, which read no camera data.
	static gpu::SFrameConstants MakeNeutralFrameConstants ();

	CGlobalBindings () = default;
	CGlobalBindings (const CGlobalBindings&) = delete;
	CGlobalBindings& operator= (const CGlobalBindings&) = delete;

	// After the bindless table (CDevice::Init): the global layout, the three buffers and the six samplers, which take no
	// descriptor of nvrhi's heaps. LiveObjects: the backend's guard, which outlives this.
	void Init (nvrhi::IDevice* Device, const CBindlessTable& Bindless, CLiveNvrhiObjects& LiveObjects);
	// Every set, buffer, sampler and the layout go through Device's fence-keyed queue; CDevice::Shutdown calls it first,
	// before it retires the queue (brief 6.1 steps 4 and 5).
	void Shutdown (CDevice& Device);

	// { global, bindless }: what every pipeline is created with.
	const nvrhi::BindingLayoutVector& GetPipelineLayouts () const { return PipelineLayouts; }
	nvrhi::IBuffer* GetFrameConstants () const { return FrameConstants.Get(); }
	nvrhi::IBuffer* GetPassConstants (EPipelineKind Kind) const;
	// The global set of Kind binding Tlas at t0, created on first request: the TLAS objects exist only from
	// CGpuScene::Initialize, and a set takes descriptors of nvrhi's heaps, which only the bindless table may take
	// before. Each cache entry holds the TLAS it is keyed on, so a freed TLAS cannot hand its address to a new one while
	// its entry lives (in Debug the key is the validation layer's wrapper, which the set itself does not hold).
	// Debug and Development assert a TLAS and that at most MaxFramesInFlight TLAS objects have sets.
	nvrhi::IBindingSet* GetGlobalSet (EPipelineKind Kind, nvrhi::rt::IAccelStruct* Tlas);
	// Tlas is being replaced (BuildTlas's doubling): its sets go through Device's fence-keyed queue and its entry goes.
	void ForgetTlas (CDevice& Device, nvrhi::rt::IAccelStruct* Tlas);
	// Right after open(), before any state set: b1 the neutral frame constants (MakeNeutralFrameConstants), which
	// PrepareScene binds too, and each b2 4096 zero bytes, which no shader reads (brief 2.7's audit). The writes record
	// no GPU command.
	void WriteNeutralConstants (nvrhi::ICommandList* CommandList) const;

private:
	struct STlasSets
	{
		nvrhi::rt::AccelStructHandle Tlas;
		nvrhi::BindingSetHandle Sets[2];   // per EPipelineKind
	};

	nvrhi::IDevice* Device = nullptr;
	CLiveNvrhiObjects* LiveObjects = nullptr;
	nvrhi::BindingLayoutHandle GlobalLayout;
	nvrhi::BindingLayoutVector PipelineLayouts;
	nvrhi::BufferHandle FrameConstants;
	nvrhi::BufferHandle PassConstants[2];   // per EPipelineKind
	nvrhi::SamplerHandle Samplers[SamplerCount];
	std::vector<STlasSets> SetsByTlas;
};
}
