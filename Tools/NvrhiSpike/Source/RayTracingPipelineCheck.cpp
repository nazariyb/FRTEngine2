// nvrhi releases a ray-tracing pipeline it fails to create (wave W7's checkpoint 0 of the nvrhi port: the FRT: hunk
// "ray-tracing pipeline release" in d3d12-raytracing.cpp; Local/Design/RHI/Port/GpuChecks.md). createRayTracingPipeline
// takes its object with new, and before the hunk each of its six failure returns left it alive: by then the object
// holds a copy of the description, whose binding layouts and shader entries it references, and its global root
// signature, which references the binding layouts again. So a pipeline whose library compiled but whose state object
// failed kept those alive for good: in the engine past nvrhi's device, which the live-object guard reports at exit.
// The failure provoked here: a hit group whose any-hit shader names an export the DXIL library lacks (AnyHitX, beside
// the AnyHit of the spike's RayTracing.hlsl), which CreateStateObject refuses, so nvrhi reports "Failed to create a DXR
// pipeline state object" and returns null. The global layout's reference count (IResource::GetRefCount) must be the
// same after the call as before it; before the hunk it is two higher, the description's copy and the root signature's.
// A control comes first: the library's own any-hit export builds the pipeline, which holds those two references while
// it lives and none once released, so the count is seen to move with exactly the references the failure leaked.
// Each case runs on two nvrhi devices of their own over the spike's D3D12 device and queue, one with the validation
// layer (which forwards both calls unchecked) and one without it, each reporting to a capture of its own, so the
// spike's callback never sees the error the check expects. The debug layer reports the failed CreateStateObject as
// well, as two errors #1194 (CREATE_STATE_OBJECT_ERROR) of that one call: the export AnyHitX the library lacks, and the
// hit group importing it under the name nvrhi gave it (AnyHitX2). A storage filter keeps them from the spike's callback,
// which honours filters, and a callback of this check's own, which ignores them, must see exactly those, as W2's check
// takes the debug layer's #543, #544 and #547.
#include "PatchChecks.h"

#include <windows.h>
#include <wrl/client.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>

#include <nvrhi/d3d12.h>
#include <nvrhi/validation.h>

#include <mutex>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;


namespace spike
{
namespace
{
// What one nvrhi device reports, info aside.
class CNvrhiCapture final : public nvrhi::IMessageCallback
{
public:
	virtual void message (nvrhi::MessageSeverity Severity, const char* Text) override
	{
		if (Severity != nvrhi::MessageSeverity::Info)
		{
			Messages.push_back({ Severity, Text ? Text : "" });
		}
	}


	struct SMessage
	{
		nvrhi::MessageSeverity Severity;
		std::string Text;
	};


	std::vector<SMessage> Messages;
};


struct SDebugMessage
{
	D3D12_MESSAGE_SEVERITY Severity = D3D12_MESSAGE_SEVERITY_MESSAGE;
	D3D12_MESSAGE_ID Id = D3D12_MESSAGE_ID_UNKNOWN;
	std::string Text;
};


// The debug layer's warnings and errors while the check runs. It may call from a thread of its own.
class CDebugCapture
{
public:
	static void __stdcall OnMessage (
		D3D12_MESSAGE_CATEGORY,
		D3D12_MESSAGE_SEVERITY Severity,
		D3D12_MESSAGE_ID Id,
		LPCSTR Description,
		void* Context)
	{
		if (Severity != D3D12_MESSAGE_SEVERITY_CORRUPTION && Severity != D3D12_MESSAGE_SEVERITY_ERROR
			&& Severity != D3D12_MESSAGE_SEVERITY_WARNING)
		{
			return;
		}
		CDebugCapture& capture = *static_cast<CDebugCapture*>(Context);
		std::lock_guard<std::mutex> lock(capture.Mutex);
		capture.Messages.push_back({ Severity, Id, Description ? Description : "" });
	}

	std::vector<SDebugMessage> Take ()
	{
		std::lock_guard<std::mutex> lock(Mutex);
		std::vector<SDebugMessage> taken;
		taken.swap(Messages);
		return taken;
	}

private:
	std::mutex Mutex;
	std::vector<SDebugMessage> Messages;
};


// The nvrhi messages since the last call, joined into OutReported: true when they are exactly the errors Expected, in
// that order, and nothing else.
bool TakeErrors (CNvrhiCapture& Capture, const std::vector<const char*>& Expected, std::string& OutReported)
{
	bool bMatch = Capture.Messages.size() == Expected.size();
	OutReported.clear();
	for (size_t i = 0; i < Capture.Messages.size(); ++i)
	{
		const CNvrhiCapture::SMessage& message = Capture.Messages[i];
		OutReported += (i == 0u ? "" : "; ") + message.Text;
		if (bMatch)
		{
			bMatch = message.Severity == nvrhi::MessageSeverity::Error && message.Text == Expected[i];
		}
	}
	Capture.Messages.clear();
	if (OutReported.empty())
	{
		OutReported = "nothing";
	}
	return bMatch;
}

// Whether the debug layer reported exactly the errors Ids, in that order: nothing when it is off.
bool IsExactly (const std::vector<SDebugMessage>& Messages, const std::vector<D3D12_MESSAGE_ID>& Ids, bool bDebugLayer)
{
	if (!bDebugLayer)
	{
		return Messages.empty();
	}
	if (Messages.size() != Ids.size())
	{
		return false;
	}
	for (size_t i = 0; i < Ids.size(); ++i)
	{
		if (Messages[i].Id != Ids[i] || Messages[i].Severity != D3D12_MESSAGE_SEVERITY_ERROR)
		{
			return false;
		}
	}
	return true;
}

// Whether every message names Text: the debug layer's errors are about the export the check left out.
bool EachNames (const std::vector<SDebugMessage>& Messages, const char* Text)
{
	for (const SDebugMessage& message : Messages)
	{
		if (message.Text.find(Text) == std::string::npos)
		{
			return false;
		}
	}
	return true;
}

// The debug layer's messages since the last call: their ids, severities and the start of their texts.
std::string DescribeDebugMessages (const std::vector<SDebugMessage>& Messages)
{
	if (Messages.empty())
	{
		return "none";
	}
	std::string text;
	for (const SDebugMessage& message : Messages)
	{
		text += (text.empty() ? "" : " | ")
			+ std::string(message.Severity == D3D12_MESSAGE_SEVERITY_WARNING ? "WARNING" : "ERROR") + " #"
			+ std::to_string(int(message.Id)) + ": " + message.Text.substr(0u, 300u);
	}
	return text;
}
}


void TestRayTracingPipelineRelease (nvrhi::IDevice* Device, const std::filesystem::path& ShaderDir, CReport& Report)
{
	ID3D12Device* native = static_cast<ID3D12Device*>(Device->getNativeObject(nvrhi::ObjectTypes::D3D12_Device));
	ID3D12CommandQueue* queue = static_cast<ID3D12CommandQueue*>(
		Device->getNativeQueue(nvrhi::ObjectTypes::D3D12_CommandQueue, nvrhi::CommandQueue::Graphics));
	if (!native || !queue)
	{
		Report.Check(false, "ray-tracing pipeline release: the D3D12 device and queue under the spike's nvrhi device");
		return;
	}

	// The spike's ray-tracing library, as Tests.cpp compiles it without SER: RayGen, Miss, ClosestHit and AnyHit.
	std::vector<uint8_t> library;
	std::string errors;
	if (!CompileShader(
		EBackend::D3D12, ShaderDir, SShaderSource { L"RayTracing.hlsl", L"", L"lib_6_8", { L"FRT_SER=0" } },
		library, errors))
	{
		Report.Check(
			false, "ray-tracing pipeline release: the spike's ray-tracing library compiled: %s", errors.c_str());
		return;
	}

	ComPtr<ID3D12InfoQueue1> infoQueue;
	CDebugCapture debugCapture;
	DWORD cookie = 0u;
	const bool bDebugLayer = SUCCEEDED(native->QueryInterface(IID_PPV_ARGS(&infoQueue)));
	if (bDebugLayer)
	{
		if (FAILED(infoQueue->RegisterMessageCallback(
			&CDebugCapture::OnMessage, D3D12_MESSAGE_CALLBACK_IGNORE_FILTERS, &debugCapture, &cookie)))
		{
			Report.Check(false, "ray-tracing pipeline release: a debug-layer message callback of its own registered");
			return;
		}
		D3D12_MESSAGE_SEVERITY denied[] = {
			D3D12_MESSAGE_SEVERITY_CORRUPTION, D3D12_MESSAGE_SEVERITY_ERROR, D3D12_MESSAGE_SEVERITY_WARNING
		};
		D3D12_INFO_QUEUE_FILTER filter = {};
		filter.DenyList.NumSeverities = UINT(sizeof(denied) / sizeof(denied[0]));
		filter.DenyList.pSeverityList = denied;
		infoQueue->PushStorageFilter(&filter);
	}
	else
	{
		Report.Info("ray-tracing pipeline release: the debug layer is off, so its messages are not checked");
	}

	for (const bool bValidated : { true, false })
	{
		const char* const variant = bValidated ? "with the validation layer" : "without the validation layer";
		CNvrhiCapture capture;
		nvrhi::d3d12::DeviceDesc desc;
		desc.errorCB = &capture;
		desc.pDevice = native;
		desc.pGraphicsCommandQueue = queue;
		// The library indexes the descriptor heap (Common.hlsli), which the root signature allows only with this, as the
		// engine's device has it.
		desc.enableHeapDirectlyIndexed = true;
		desc.enableEnhancedBarriers = false;
		nvrhi::DeviceHandle device = nvrhi::d3d12::createDevice(desc);
		if (device && bValidated)
		{
			device = nvrhi::validation::createValidationLayer(device);
		}
		if (!device || !capture.Messages.empty())
		{
			Report.Check(
				false, "ray-tracing pipeline release (%s): a device of its own created without a message (%zu)",
				variant, capture.Messages.size());
			continue;
		}

		// Tests.cpp's layouts: the engine's global layout (push constants, b1, b2, t0) and a mutable bindless one, both
		// given to every pipeline, as the engine gives CGlobalBindings::GetPipelineLayouts.
		nvrhi::BindingLayoutDesc layoutDesc;
		layoutDesc.setVisibility(nvrhi::ShaderType::All)
			.addItem(nvrhi::BindingLayoutItem::PushConstants(0u, 32u))
			.addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1u))
			.addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(2u))
			.addItem(nvrhi::BindingLayoutItem::RayTracingAccelStruct(0u));
		nvrhi::BindingLayoutHandle globalLayout = device->createBindingLayout(layoutDesc);
		nvrhi::BindlessLayoutDesc bindlessDesc;
		bindlessDesc.setVisibility(nvrhi::ShaderType::All)
			.setFirstSlot(0u)
			.setMaxCapacity(16u)
			.setLayoutType(nvrhi::BindlessLayoutDesc::LayoutType::MutableSrvUavCbv);
		nvrhi::BindingLayoutHandle bindlessLayout = device->createBindlessLayout(bindlessDesc);
		nvrhi::ShaderLibraryHandle shaders = device->createShaderLibrary(library.data(), library.size());
		if (!globalLayout || !bindlessLayout || !shaders || !capture.Messages.empty())
		{
			Report.Check(
				false, "ray-tracing pipeline release (%s): the layouts and the library created without a message (%zu)",
				variant, capture.Messages.size());
			continue;
		}

		// Tests.cpp's pipeline, its hit group's any-hit shader the entry AnyHit names.
		auto describe = [&] (const char* AnyHit)
		{
			nvrhi::rt::PipelineDesc pipelineDesc;
			pipelineDesc.addBindingLayout(globalLayout)
				.addBindingLayout(bindlessLayout)
				.addShader(nvrhi::rt::PipelineShaderDesc().setExportName("RayGen").setShader(
					shaders->getShader("RayGen", nvrhi::ShaderType::RayGeneration)))
				.addShader(nvrhi::rt::PipelineShaderDesc().setExportName("Miss").setShader(
					shaders->getShader("Miss", nvrhi::ShaderType::Miss)))
				.addHitGroup(nvrhi::rt::PipelineHitGroupDesc()
					.setExportName("HitGroup")
					.setClosestHitShader(shaders->getShader("ClosestHit", nvrhi::ShaderType::ClosestHit))
					.setAnyHitShader(shaders->getShader(AnyHit, nvrhi::ShaderType::AnyHit)))
				.setMaxPayloadSize(4u)
				.setMaxAttributeSize(8u)
				.setMaxRecursionDepth(1u);
			return pipelineDesc;
		};
		std::string reported;

		// The control: the library's own exports build the pipeline, which holds two references to each layout while it
		// lives (its description's copy and its root signature's) and none once it is released.
		{
			const nvrhi::rt::PipelineDesc pipelineDesc = describe("AnyHit");
			const unsigned long before = globalLayout->GetRefCount();
			nvrhi::rt::PipelineHandle pipeline = device->createRayTracingPipeline(pipelineDesc);
			const bool bBuilt = pipeline != nullptr;
			const unsigned long alive = globalLayout->GetRefCount();
			pipeline = nullptr;
			const unsigned long released = globalLayout->GetRefCount();
			const bool bQuiet = TakeErrors(capture, {}, reported);
			const std::vector<SDebugMessage> messages = debugCapture.Take();
			Report.Check(
				bBuilt && alive == before + 2u && released == before && bQuiet && messages.empty(),
				"ray-tracing pipeline release (%s): control, the library's own exports build the pipeline, which holds two references to the "
				"global layout while it lives (references: %lu before, %lu while it lives, %lu once released; nvrhi: %s; debug layer: %s)",
				variant, before, alive, released, reported.c_str(), DescribeDebugMessages(messages).c_str());
		}

		// The failure: an any-hit export the library lacks. nvrhi reports CreateStateObject's failure once, and the debug
		// layer reports the export and the hit group's import of it; the call leaves no reference behind.
		{
			const nvrhi::rt::PipelineDesc pipelineDesc = describe("AnyHitX");
			const unsigned long globalBefore = globalLayout->GetRefCount();
			const unsigned long bindlessBefore = bindlessLayout->GetRefCount();
			nvrhi::rt::PipelineHandle pipeline = device->createRayTracingPipeline(pipelineDesc);
			const unsigned long globalAfter = globalLayout->GetRefCount();
			const unsigned long bindlessAfter = bindlessLayout->GetRefCount();
			const bool bReported = TakeErrors(capture, { "Failed to create a DXR pipeline state object" }, reported);
			const std::vector<SDebugMessage> messages = debugCapture.Take();
			Report.Check(
				!pipeline && bReported && EachNames(messages, "\"AnyHitX")
					&& IsExactly(
						messages,
						{ D3D12_MESSAGE_ID_CREATE_STATE_OBJECT_ERROR, D3D12_MESSAGE_ID_CREATE_STATE_OBJECT_ERROR },
						bDebugLayer),
				"ray-tracing pipeline release (%s): a hit group whose any-hit export the library lacks fails createRayTracingPipeline, reported once "
				"(pipeline: %s; nvrhi: %s; debug layer: %s)",
				variant, pipeline ? "created" : "null", reported.c_str(), DescribeDebugMessages(messages).c_str());
			Report.Check(
				globalAfter == globalBefore && bindlessAfter == bindlessBefore,
				"ray-tracing pipeline release (%s): the pipeline that failed holds no reference afterwards (global layout references: %lu before the "
				"call, %lu after; bindless layout: %lu, %lu)",
				variant, globalBefore, globalAfter, bindlessBefore, bindlessAfter);
		}

		shaders = nullptr;
		bindlessLayout = nullptr;
		globalLayout = nullptr;
		device->waitForIdle();
		device = nullptr;
		const std::vector<SDebugMessage> releaseMessages = debugCapture.Take();
		Report.Check(
			capture.Messages.empty() && releaseMessages.empty(),
			"ray-tracing pipeline release (%s): releasing the library, the layouts and the device reports nothing (nvrhi: %zu; debug layer: %s)",
			variant, capture.Messages.size(), DescribeDebugMessages(releaseMessages).c_str());
	}

	if (infoQueue)
	{
		infoQueue->PopStorageFilter();
		infoQueue->UnregisterMessageCallback(cookie);
	}
}
}
