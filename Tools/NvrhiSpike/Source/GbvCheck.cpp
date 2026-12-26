// GPU-based validation's coverage of resource states, for risk R21 of the nvrhi port (Local/Design/RHI/Port/
// GpuChecks.md, W0c part 1). The port leaves the check that a shader accesses a resource in a state that allows
// it to GBV: the debug layer's CPU checks see barriers, not descriptor accesses, and nvrhi's validation tracks no
// states. Two dispatches each write a UAV through a descriptor table right after a barrier in the same command
// list moved the resource from COMMON to COPY_SOURCE, a state that forbids the write. In the same list, so no
// implicit promotion or decay can make the access legal:
// - a texture, which GBV reports;
// - a structured buffer, which GBV does not report.
// Automatic barriers are off, as in the port, so nvrhi adds nothing. A storage filter keeps the messages the
// probes provoke from the spike's callback, which honours filters; a callback of this check's own, which ignores
// them, counts the messages. Runs with FRT_GBV=1 and the debug layer only.
#include "PatchChecks.h"

#include <windows.h>
#include <wrl/client.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>

#include <mutex>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;


namespace spike
{
namespace
{
constexpr uint32_t kTextureSize = 64u;
constexpr uint32_t kBufferCount = 256u;


struct SGbvMessage
{
	D3D12_MESSAGE_SEVERITY Severity = D3D12_MESSAGE_SEVERITY_MESSAGE;
	D3D12_MESSAGE_ID Id = D3D12_MESSAGE_ID_UNKNOWN;
	std::string Text;
};


// Collects the debug layer's warnings and errors while the probes run. The debug layer may call it from a thread
// of its own.
class CGbvCapture
{
public:
	static void __stdcall OnMessage (
		D3D12_MESSAGE_CATEGORY Category,
		D3D12_MESSAGE_SEVERITY Severity,
		D3D12_MESSAGE_ID Id,
		LPCSTR Description,
		void* Context);

	size_t Count ();
	std::vector<SGbvMessage> Take ();

private:
	std::mutex Mutex;
	std::vector<SGbvMessage> Messages;
};


void __stdcall CGbvCapture::OnMessage (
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
	CGbvCapture& capture = *static_cast<CGbvCapture*>(Context);
	std::lock_guard<std::mutex> lock(capture.Mutex);
	capture.Messages.push_back({ Severity, Id, Description ? Description : "" });
}

size_t CGbvCapture::Count ()
{
	std::lock_guard<std::mutex> lock(Mutex);
	return Messages.size();
}

std::vector<SGbvMessage> CGbvCapture::Take ()
{
	std::lock_guard<std::mutex> lock(Mutex);
	std::vector<SGbvMessage> taken;
	taken.swap(Messages);
	return taken;
}

void ExecuteAndWait (nvrhi::IDevice* Device, nvrhi::ICommandList* CommandList)
{
	Device->executeCommandList(CommandList);
	Device->waitForIdle();
	Device->runGarbageCollection();
}

// Runs the probe's list, then an empty one, and gives the debug layer time to report: until the first message
// arrives and a little after it when one is expected, a fixed while otherwise.
std::vector<SGbvMessage> RunProbe (
	nvrhi::IDevice* Device,
	nvrhi::ICommandList* CommandList,
	CGbvCapture& Capture,
	bool bExpectMessages)
{
	ExecuteAndWait(Device, CommandList);
	nvrhi::CommandListHandle empty = Device->createCommandList();
	empty->open();
	empty->close();
	ExecuteAndWait(Device, empty);
	for (uint32_t waited = 0u; bExpectMessages && Capture.Count() == 0u && waited < 3000u; waited += 20u)
	{
		Sleep(20u);
	}
	Sleep(bExpectMessages ? 100u : 500u);
	return Capture.Take();
}

// How many of Messages name Name (GBV names the resource it reports), and the first message, shortened.
uint32_t CountNaming (const std::vector<SGbvMessage>& Messages, const char* Name, std::string& OutFirst)
{
	uint32_t count = 0u;
	for (const SGbvMessage& message : Messages)
	{
		count += message.Text.find(Name) != std::string::npos ? 1u : 0u;
	}
	if (!Messages.empty())
	{
		OutFirst = "#" + std::to_string(int(Messages[0].Id)) + " " + Messages[0].Text.substr(0u, 360u);
	}
	return count;
}


struct SProbePass
{
	nvrhi::BindingLayoutHandle Layout;
	nvrhi::ComputePipelineHandle Pipeline;
};


SProbePass CreateProbePass (
	nvrhi::IDevice* Device,
	const std::filesystem::path& ShaderDir,
	const wchar_t* EntryPoint,
	const nvrhi::BindingLayoutItem& Item,
	std::string& OutErrors)
{
	SProbePass pass;
	std::vector<uint8_t> dxil;
	if (!CompileShader(EBackend::D3D12, ShaderDir, { L"GbvProbe.hlsl", EntryPoint, L"cs_6_6", {} }, dxil, OutErrors))
	{
		return pass;
	}
	char entry[32] = {};
	WideCharToMultiByte(CP_UTF8, 0, EntryPoint, -1, entry, int(sizeof(entry)), nullptr, nullptr);
	nvrhi::ShaderHandle shader = Device->createShader(
		nvrhi::ShaderDesc().setShaderType(nvrhi::ShaderType::Compute).setEntryName(entry), dxil.data(), dxil.size());
	nvrhi::BindingLayoutDesc layoutDesc;
	layoutDesc.setVisibility(nvrhi::ShaderType::Compute).addItem(Item);
	pass.Layout = Device->createBindingLayout(layoutDesc);
	if (shader && pass.Layout)
	{
		nvrhi::ComputePipelineDesc pipelineDesc;
		pipelineDesc.setComputeShader(shader).addBindingLayout(pass.Layout);
		pass.Pipeline = Device->createComputePipeline(pipelineDesc);
	}
	return pass;
}
}


void TestGbvCoverage (nvrhi::IDevice* Device, const std::filesystem::path& ShaderDir, CReport& Report)
{
	char gbv[16] = {};
	if (GetEnvironmentVariableA("FRT_GBV", gbv, sizeof(gbv)) == 0u || gbv[0] != '1')
	{
		Report.Info("GBV coverage (R21): runs with FRT_GBV=1 only");
		return;
	}
	ID3D12Device* native = static_cast<ID3D12Device*>(Device->getNativeObject(nvrhi::ObjectTypes::D3D12_Device));
	ComPtr<ID3D12InfoQueue1> infoQueue;
	if (!native || FAILED(native->QueryInterface(IID_PPV_ARGS(&infoQueue))))
	{
		Report.Info("GBV coverage (R21): needs the debug layer, which is off");
		return;
	}

	std::string errors;
	const SProbePass texturePass =
		CreateProbePass(Device, ShaderDir, L"WriteTexture", nvrhi::BindingLayoutItem::Texture_UAV(0u), errors);
	const SProbePass bufferPass =
		CreateProbePass(Device, ShaderDir, L"WriteBuffer", nvrhi::BindingLayoutItem::StructuredBuffer_UAV(1u), errors);
	nvrhi::TextureDesc textureDesc;
	textureDesc.setWidth(kTextureSize)
		.setHeight(kTextureSize)
		.setFormat(nvrhi::Format::RGBA8_UNORM)
		.setIsUAV(true)
		.setInitialState(nvrhi::ResourceStates::Common)
		.setDebugName("GbvProbeTexture");
	nvrhi::TextureHandle texture = Device->createTexture(textureDesc);
	nvrhi::BufferDesc bufferDesc;
	bufferDesc.byteSize = kBufferCount * sizeof(uint32_t);
	bufferDesc.structStride = sizeof(uint32_t);
	bufferDesc.canHaveUAVs = true;
	bufferDesc.initialState = nvrhi::ResourceStates::Common;
	bufferDesc.debugName = "GbvProbeBuffer";
	nvrhi::BufferHandle buffer = Device->createBuffer(bufferDesc);
	if (!texturePass.Pipeline || !bufferPass.Pipeline || !texture || !buffer)
	{
		Report.Check(false, "GBV coverage (R21): probe pipelines and resources created %s", errors.c_str());
		return;
	}
	nvrhi::BindingSetHandle textureSet = Device->createBindingSet(
		nvrhi::BindingSetDesc().addItem(nvrhi::BindingSetItem::Texture_UAV(0u, texture)), texturePass.Layout);
	nvrhi::BindingSetHandle bufferSet = Device->createBindingSet(
		nvrhi::BindingSetDesc().addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(1u, buffer)), bufferPass.Layout);

	CGbvCapture capture;
	DWORD cookie = 0u;
	if (FAILED(infoQueue->RegisterMessageCallback(
		&CGbvCapture::OnMessage, D3D12_MESSAGE_CALLBACK_IGNORE_FILTERS, &capture, &cookie)))
	{
		Report.Check(false, "GBV coverage (R21): a message callback of its own registered");
		return;
	}
	D3D12_MESSAGE_SEVERITY denied[] = {
		D3D12_MESSAGE_SEVERITY_CORRUPTION, D3D12_MESSAGE_SEVERITY_ERROR, D3D12_MESSAGE_SEVERITY_WARNING
	};
	D3D12_INFO_QUEUE_FILTER filter = {};
	filter.DenyList.NumSeverities = UINT(sizeof(denied) / sizeof(denied[0]));
	filter.DenyList.pSeverityList = denied;
	infoQueue->PushStorageFilter(&filter);

	using EStates = nvrhi::ResourceStates;
	nvrhi::CommandListHandle commandList = Device->createCommandList();
	commandList->open();
	commandList->setEnableAutomaticBarriers(false);
	commandList->beginTrackingTextureState(texture, nvrhi::AllSubresources, EStates::Common);
	commandList->setTextureState(texture, nvrhi::AllSubresources, EStates::CopySource);
	commandList->commitBarriers();
	commandList->setComputeState(nvrhi::ComputeState().setPipeline(texturePass.Pipeline).addBindingSet(textureSet));
	commandList->dispatch(kTextureSize / 8u, kTextureSize / 8u);
	commandList->setTextureState(texture, nvrhi::AllSubresources, EStates::Common);
	commandList->commitBarriers();
	commandList->close();
	const std::vector<SGbvMessage> textureMessages = RunProbe(Device, commandList, capture, true);

	commandList = Device->createCommandList();
	commandList->open();
	commandList->setEnableAutomaticBarriers(false);
	commandList->beginTrackingBufferState(buffer, EStates::Common);
	commandList->setBufferState(buffer, EStates::CopySource);
	commandList->commitBarriers();
	commandList->setComputeState(nvrhi::ComputeState().setPipeline(bufferPass.Pipeline).addBindingSet(bufferSet));
	commandList->dispatch(kBufferCount / 64u);
	commandList->setBufferState(buffer, EStates::Common);
	commandList->commitBarriers();
	commandList->close();
	const std::vector<SGbvMessage> bufferMessages = RunProbe(Device, commandList, capture, false);

	infoQueue->PopStorageFilter();
	infoQueue->UnregisterMessageCallback(cookie);

	std::string firstTexture, firstBuffer;
	const uint32_t textureNamed = CountNaming(textureMessages, "GbvProbeTexture", firstTexture);
	CountNaming(bufferMessages, "GbvProbeBuffer", firstBuffer);
	Report.Info(
		"GBV coverage (R21): the texture probe's first message: %s",
		textureMessages.empty() ? "none" : firstTexture.c_str());
	Report.Check(
		!textureMessages.empty() && textureNamed == textureMessages.size(),
		"GBV coverage (R21): a texture written as a UAV right after a barrier to COPY_SOURCE in the same list is reported by GBV "
		"(%zu messages, %u naming the texture)",
		textureMessages.size(), textureNamed);
	Report.Check(
		bufferMessages.empty(),
		"GBV coverage (R21): a structured buffer written as a UAV right after a barrier to COPY_SOURCE in the same list is not reported: "
		"GBV does not check buffer states (%zu messages%s%s)",
		bufferMessages.size(),
		bufferMessages.empty() ? "" : ", the first: ", bufferMessages.empty() ? "" : firstBuffer.c_str());
}
}
