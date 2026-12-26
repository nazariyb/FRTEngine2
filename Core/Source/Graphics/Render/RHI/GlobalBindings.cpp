#include "Graphics/Render/RHI/GlobalBindings.h"

#include <algorithm>
#include <stdexcept>

#include "Graphics/Render/RHI/BindlessTable.h"
#include "Graphics/Render/RHI/Device.h"
#include "Shared/FrameData.h"


namespace frt::graphics::rhi
{
namespace
{
constexpr size_t KindIndex (EPipelineKind Kind)
{
	return static_cast<size_t>(Kind);
}

const char* KindName (EPipelineKind Kind)
{
	return Kind == EPipelineKind::Compute ? "Compute" : "Graphics";
}

// What each b2 holds after open(): bytes no shader reads, as every b2 reader follows a push of its own struct in the
// same list (brief 2.7).
constexpr uint8 kZeroPassConstants[CGlobalBindings::PassConstantBytes] = {};
}


nvrhi::SamplerDesc CGlobalBindings::MakeSamplerDesc (uint32 Register)
{
	using EMode = nvrhi::SamplerAddressMode;
	frt_assert(Register < SamplerCount);
	nvrhi::SamplerDesc desc;
	switch (Register)
	{
		case 0u: desc.setAllFilters(true).setAllAddressModes(EMode::Wrap); break;
		case 1u: desc.setAllFilters(true).setAllAddressModes(EMode::Clamp); break;
		case 2u: desc.setAllFilters(false).setAllAddressModes(EMode::Clamp); break;
		case 3u: desc.setAllFilters(false).setAllAddressModes(EMode::Wrap); break;
		case 4u:
			// Anisotropy above 1 makes nvrhi write D3D12_FILTER_ANISOTROPIC, whatever the filter flags say.
			desc.setMaxAnisotropy(16.0f).setAllAddressModes(EMode::Wrap);
			break;
		default: desc.setAllFilters(true).setAllAddressModes(EMode::Border); break;
	}
	// The static samplers' TRANSPARENT_BLACK on all six, as R1's heap path had it: only s5 addresses its border, but
	// so every descriptor equals the static sampler's, border included.
	desc.setBorderColor(nvrhi::Color(0.0f));
	return desc;
}

nvrhi::BindingLayoutDesc CGlobalBindings::MakeGlobalLayoutDesc ()
{
	nvrhi::BindingLayoutDesc desc;
	desc.setVisibility(nvrhi::ShaderType::All)
		.setRegisterSpace(0u)
		.addItem(nvrhi::BindingLayoutItem::PushConstants(0u, PushConstantBytes))
		.addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1u))
		.addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(2u));
	for (uint32 slot = 0u; slot < SamplerCount; ++slot)
	{
		desc.addItem(nvrhi::BindingLayoutItem::Sampler(slot));
	}
	desc.addItem(nvrhi::BindingLayoutItem::RayTracingAccelStruct(0u));
	return desc;
}

nvrhi::BufferDesc CGlobalBindings::MakeConstantBufferDesc (EConstantBuffer Buffer)
{
	nvrhi::BufferDesc desc;
	desc.isConstantBuffer = true;
	desc.isVolatile = true;
	desc.cpuAccess = nvrhi::CpuAccessMode::None;
	switch (Buffer)
	{
		case EConstantBuffer::Frame:
			desc.byteSize = FrameConstantBytes;
			desc.maxVersions = FrameConstantVersions;
			desc.debugName = "FrameConstants";
			break;
		case EConstantBuffer::ComputePass:
			desc.byteSize = PassConstantBytes;
			desc.maxVersions = PassConstantVersions;
			desc.debugName = "ComputePassConstants";
			break;
		case EConstantBuffer::GraphicsPass:
			desc.byteSize = PassConstantBytes;
			desc.maxVersions = PassConstantVersions;
			desc.debugName = "GraphicsPassConstants";
			break;
	}
	return desc;
}

gpu::SFrameConstants CGlobalBindings::MakeNeutralFrameConstants ()
{
	gpu::SFrameConstants frame = {};
	frame.RayCounterBuffer = frame.BlueNoiseTexture = FRT_INVALID_INDEX;
	return frame;
}

void CGlobalBindings::Init (nvrhi::IDevice* InDevice, const CBindlessTable& Bindless, CLiveNvrhiObjects& InLiveObjects)
{
	frt_assert(InDevice && Bindless.GetLayout());
	Device = InDevice;
	LiveObjects = &InLiveObjects;

	GlobalLayout = Device->createBindingLayout(MakeGlobalLayoutDesc());
	if (!GlobalLayout)
	{
		// nvrhi has logged why, as "[nvrhi] error: ...".
		throw std::runtime_error("nvrhi: the global binding layout could not be created");
	}
	LiveObjects->Add(GlobalLayout.Get(), "binding layout", "Global");
	PipelineLayouts.resize(0);
	PipelineLayouts.push_back(GlobalLayout);
	PipelineLayouts.push_back(Bindless.GetLayout());

	// Objects without slots, so straight from nvrhi (brief 2.1 rule 3): CDevice::CreateBuffer would read the resource a
	// volatile buffer does not have.
	auto createConstantBuffer = [this] (EConstantBuffer Which)
	{
		const nvrhi::BufferDesc desc = MakeConstantBufferDesc(Which);
		nvrhi::BufferHandle buffer = Device->createBuffer(desc);
		if (!buffer)
		{
			throw std::runtime_error("nvrhi: a volatile constant buffer could not be created");
		}
		LiveObjects->Add(
			buffer.Get(), "volatile constant buffer", FStringView(desc.debugName.c_str(), desc.debugName.size()));
		return buffer;
	};
	FrameConstants = createConstantBuffer(EConstantBuffer::Frame);
	PassConstants[KindIndex(EPipelineKind::Compute)] = createConstantBuffer(EConstantBuffer::ComputePass);
	PassConstants[KindIndex(EPipelineKind::Graphics)] = createConstantBuffer(EConstantBuffer::GraphicsPass);

	for (uint32 slot = 0u; slot < SamplerCount; ++slot)
	{
		Samplers[slot] = Device->createSampler(MakeSamplerDesc(slot));
		if (!Samplers[slot])
		{
			throw std::runtime_error("nvrhi: a global sampler could not be created");
		}
		LiveObjects->Add(Samplers[slot].Get(), "sampler", FString::Format("s{}", slot));
	}
	SetsByTlas.clear();
}

void CGlobalBindings::Shutdown (CDevice& InDevice)
{
	for (STlasSets& entry : SetsByTlas)
	{
		for (nvrhi::BindingSetHandle& set : entry.Sets)
		{
			InDevice.DeferRelease(set.Get());
		}
	}
	SetsByTlas.clear();
	for (nvrhi::SamplerHandle& sampler : Samplers)
	{
		InDevice.DeferRelease(sampler.Get());
		sampler = nullptr;
	}
	InDevice.DeferRelease(FrameConstants.Get());
	FrameConstants = nullptr;
	for (nvrhi::BufferHandle& buffer : PassConstants)
	{
		InDevice.DeferRelease(buffer.Get());
		buffer = nullptr;
	}
	PipelineLayouts.resize(0);
	InDevice.DeferRelease(GlobalLayout.Get());
	GlobalLayout = nullptr;
	LiveObjects = nullptr;
	Device = nullptr;
}

nvrhi::IBuffer* CGlobalBindings::GetPassConstants (EPipelineKind Kind) const
{
	return PassConstants[KindIndex(Kind)].Get();
}

nvrhi::IBindingSet* CGlobalBindings::GetGlobalSet (EPipelineKind Kind, nvrhi::rt::IAccelStruct* Tlas)
{
	// A null TLAS would crash nvrhi in Development (d3d12-resource-bindings.cpp:263-264) and be refused by its
	// validation in Debug: both TLAS objects exist from CGpuScene::Initialize to its Shutdown (brief Q5).
	frt_assert(Tlas);
	auto entry = std::find_if(
		SetsByTlas.begin(), SetsByTlas.end(), [Tlas] (const STlasSets& Entry) { return Entry.Tlas == Tlas; });
	if (entry == SetsByTlas.end())
	{
		SetsByTlas.emplace_back().Tlas = Tlas;
		entry = SetsByTlas.end() - 1;
		// One entry per TLAS object, of which the scene has MaxFramesInFlight: more means a TLAS was replaced without
		// ForgetTlas, and the cache would keep its sets, and the TLAS, for as long as the renderer lives.
		frt_assert(SetsByTlas.size() <= MaxFramesInFlight);
	}
	nvrhi::BindingSetHandle& set = entry->Sets[KindIndex(Kind)];
	if (!set)
	{
		// Every item of the layout, the push constants included (validation-device.cpp:1855-1877). ConstantBuffer
		// takes the volatile type for a volatile buffer (nvrhi.h:2344-2360). nvrhi takes 6 sampler descriptors and 1
		// SRV descriptor for the set and copies them into its shader-visible heaps, recording no command
		// (d3d12-resource-bindings.cpp:98, 145, 150, 352); the TLAS is that SRV, at its data buffer's address
		// (:261-271). The set holds its layout, buffers, samplers and TLAS (trackLiveness, the default).
		nvrhi::BindingSetDesc desc;
		desc.addItem(nvrhi::BindingSetItem::PushConstants(0u, PushConstantBytes))
			.addItem(nvrhi::BindingSetItem::ConstantBuffer(1u, FrameConstants))
			.addItem(nvrhi::BindingSetItem::ConstantBuffer(2u, PassConstants[KindIndex(Kind)]));
		for (uint32 slot = 0u; slot < SamplerCount; ++slot)
		{
			desc.addItem(nvrhi::BindingSetItem::Sampler(slot, Samplers[slot]));
		}
		desc.addItem(nvrhi::BindingSetItem::RayTracingAccelStruct(0u, Tlas));
		set = Device->createBindingSet(desc, GlobalLayout);
		if (!set)
		{
			// nvrhi has logged why, as "[nvrhi] error: ...".
			throw std::runtime_error("nvrhi: a global binding set could not be created");
		}
		LiveObjects->Add(set.Get(), "global binding set", KindName(Kind));
	}
	return set.Get();
}

void CGlobalBindings::ForgetTlas (CDevice& InDevice, nvrhi::rt::IAccelStruct* Tlas)
{
	const auto entry = std::find_if(
		SetsByTlas.begin(), SetsByTlas.end(), [Tlas] (const STlasSets& Entry) { return Entry.Tlas == Tlas; });
	if (entry == SetsByTlas.end())
	{
		return;
	}
	for (nvrhi::BindingSetHandle& set : entry->Sets)
	{
		InDevice.DeferRelease(set.Get());
	}
	SetsByTlas.erase(entry);
}

void CGlobalBindings::WriteNeutralConstants (nvrhi::ICommandList* CommandList) const
{
	// No dispatch reads this b1 version, as PrepareScene writes the same struct before the frame's first state set; it
	// is there so that no state set ever finds b1 unwritten.
	const gpu::SFrameConstants frame = MakeNeutralFrameConstants();
	CommandList->writeBuffer(FrameConstants, &frame, sizeof(frame));
	CommandList->writeBuffer(
		PassConstants[KindIndex(EPipelineKind::Compute)], kZeroPassConstants, sizeof(kZeroPassConstants));
	CommandList->writeBuffer(
		PassConstants[KindIndex(EPipelineKind::Graphics)], kZeroPassConstants, sizeof(kZeroPassConstants));
}
}
