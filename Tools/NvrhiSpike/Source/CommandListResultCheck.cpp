// nvrhi reports what its command lists' D3D12 calls return (wave W2's checkpoint 0 of the nvrhi port: the FRT: hunk
// "command list HRESULTs" in d3d12-commandlist.cpp; Local/Design/RHI/Port/GpuChecks.md). Before it, open() dropped
// the HRESULTs of the allocator's and the list's Reset, close() the one of Close, and createInternalCommandList
// those of CreateCommandAllocator and CreateCommandList. Two of those failures can be provoked on purpose without
// removing the device:
// - close(): the D3D12 list is closed natively inside the recording, so nvrhi's Close finds it closed (E_FAIL);
// - open(): a pooled list whose submission completed is reset natively, so when nvrhi's next open() takes it from
//   the pool it is recording: the allocator's Reset fails (a list that uses it is recording), and so does the
//   list's (it is not closed). The list is the one nvrhi pooled, which the check asserts.
// The two creates fail only for lack of memory or on a removed device, and nvrhi gives them valid arguments of its
// own, so nothing here provokes them on the device the spike shares: they are reviewed by reading.
// Each case runs on two nvrhi devices of their own over the spike's D3D12 device and queue, one with the validation
// layer and one without it, each reporting to a capture of its own, so the spike's callback never sees the errors
// the check expects. The native calls are valid; the debug layer reports nvrhi's failed calls too (#543 and #544 for
// the resets, #547 for the Close): a storage filter keeps those messages from the spike's callback, which honours
// filters, and a callback of this check's own, which ignores them, must see exactly those, so every message the check
// provokes is one it expects. A call that succeeds is reported by nothing, and the lists whose calls failed are never
// executed.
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


// The nvrhi errors since the last call, each "<call> call failed, HRESULT = 0x80004005" (E_FAIL) for the calls
// expected, in that order, and nothing else.
bool TakeFailedCalls (CNvrhiCapture& Capture, const std::vector<const char*>& Calls, std::string& OutReported)
{
	bool bMatch = Capture.Messages.size() == Calls.size();
	OutReported.clear();
	for (size_t i = 0; i < Capture.Messages.size(); ++i)
	{
		const CNvrhiCapture::SMessage& message = Capture.Messages[i];
		OutReported += (i == 0u ? "" : "; ") + message.Text;
		if (bMatch)
		{
			const std::string expected = std::string(Calls[i]) + " call failed, HRESULT = 0x80004005";
			bMatch = message.Severity == nvrhi::MessageSeverity::Error && message.Text == expected;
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
			+ std::to_string(int(message.Id)) + ": " + message.Text.substr(0u, 200u);
	}
	return text;
}
}


void TestCommandListResults (nvrhi::IDevice* Device, CReport& Report)
{
	ID3D12Device* native = static_cast<ID3D12Device*>(Device->getNativeObject(nvrhi::ObjectTypes::D3D12_Device));
	ID3D12CommandQueue* queue = static_cast<ID3D12CommandQueue*>(
		Device->getNativeQueue(nvrhi::ObjectTypes::D3D12_CommandQueue, nvrhi::CommandQueue::Graphics));
	if (!native || !queue)
	{
		Report.Check(false, "command list HRESULTs: the D3D12 device and queue under the spike's nvrhi device");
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
			Report.Check(false, "command list HRESULTs: a debug-layer message callback of its own registered");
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
		Report.Info("command list HRESULTs: the debug layer is off, so its messages are not checked");
	}

	for (const bool bValidated : { true, false })
	{
		const char* const variant = bValidated ? "with the validation layer" : "without the validation layer";
		CNvrhiCapture capture;
		nvrhi::d3d12::DeviceDesc desc;
		desc.errorCB = &capture;
		desc.pDevice = native;
		desc.pGraphicsCommandQueue = queue;
		desc.enableEnhancedBarriers = false;
		nvrhi::DeviceHandle device = nvrhi::d3d12::createDevice(desc);
		if (device && bValidated)
		{
			device = nvrhi::validation::createValidationLayer(device);
		}
		if (!device || !capture.Messages.empty())
		{
			Report.Check(
				false, "command list HRESULTs (%s): a device of its own created without a message (%zu)", variant,
				capture.Messages.size());
			continue;
		}
		std::string reported;

		// A cycle with nothing wrong reports nothing, and leaves its D3D12 list and allocator in nvrhi's pool.
		nvrhi::CommandListHandle commandList = device->createCommandList();
		commandList->open();
		ComPtr<ID3D12GraphicsCommandList> pooledList = static_cast<ID3D12GraphicsCommandList*>(
			commandList->getNativeObject(nvrhi::ObjectTypes::D3D12_GraphicsCommandList));
		ComPtr<ID3D12CommandAllocator> pooledAllocator = static_cast<ID3D12CommandAllocator*>(
			commandList->getNativeObject(nvrhi::ObjectTypes::D3D12_CommandAllocator));
		commandList->close();
		device->executeCommandList(commandList);
		device->waitForIdle();
		device->runGarbageCollection();
		const bool bCycleQuiet = TakeFailedCalls(capture, {}, reported);
		const std::vector<SDebugMessage> cycleMessages = debugCapture.Take();
		Report.Check(
			pooledList && pooledAllocator && bCycleQuiet && cycleMessages.empty(),
			"command list HRESULTs (%s): open, close and execute with nothing wrong report nothing (nvrhi: %s; debug layer: %s)",
			variant, reported.c_str(), DescribeDebugMessages(cycleMessages).c_str());
		if (!pooledList || !pooledAllocator)
		{
			continue;
		}

		// open(): the pooled list, reset natively (a valid Reset: the list is closed and its submission complete), is
		// recording when nvrhi takes it from the pool again. The debug layer reports both of nvrhi's resets: the
		// allocator's (#543) and the list's (#544).
		const HRESULT nativeReset = pooledList->Reset(pooledAllocator.Get(), nullptr);
		const std::vector<SDebugMessage> nativeResetMessages = debugCapture.Take();
		commandList->open();
		const bool bPooled = static_cast<ID3D12GraphicsCommandList*>(
			commandList->getNativeObject(nvrhi::ObjectTypes::D3D12_GraphicsCommandList)) == pooledList.Get();
		const bool bOpenReported =
			TakeFailedCalls(capture, { "ID3D12CommandAllocator::Reset", "ID3D12GraphicsCommandList::Reset" }, reported);
		const std::vector<SDebugMessage> openMessages = debugCapture.Take();
		Report.Check(
			SUCCEEDED(nativeReset) && nativeResetMessages.empty() && bPooled && bOpenReported
				&& IsExactly(
					openMessages,
					{ D3D12_MESSAGE_ID_COMMAND_ALLOCATOR_CANNOT_RESET, D3D12_MESSAGE_ID_COMMAND_LIST_OPEN },
					bDebugLayer),
			"command list HRESULTs (%s): open() reports the failed Reset of the pooled allocator and of the list, recording since a native "
			"Reset (the pooled list taken: %s; nvrhi: %s; debug layer: %s)",
			variant, bPooled ? "yes" : "no", reported.c_str(), DescribeDebugMessages(openMessages).c_str());
		// Its Close then succeeds, as the list was recording, and reports nothing: a call that succeeds is not reported.
		commandList->close();
		const bool bCloseAfterOpenQuiet = TakeFailedCalls(capture, {}, reported);
		const std::vector<SDebugMessage> closeAfterOpenMessages = debugCapture.Take();
		Report.Check(
			bCloseAfterOpenQuiet && closeAfterOpenMessages.empty(),
			"command list HRESULTs (%s): close() after that open() succeeds and reports nothing (nvrhi: %s; debug layer: %s)",
			variant, reported.c_str(), DescribeDebugMessages(closeAfterOpenMessages).c_str());
		commandList = nullptr;
		pooledList.Reset();
		pooledAllocator.Reset();

		// close(): the list closed natively inside the recording (a valid Close), so nvrhi's Close finds it closed, which
		// the debug layer reports as well (#547).
		commandList = device->createCommandList();
		commandList->open();
		ID3D12GraphicsCommandList* active = static_cast<ID3D12GraphicsCommandList*>(
			commandList->getNativeObject(nvrhi::ObjectTypes::D3D12_GraphicsCommandList));
		const HRESULT nativeClose = active ? active->Close() : E_POINTER;
		const std::vector<SDebugMessage> nativeCloseMessages = debugCapture.Take();
		commandList->close();
		const bool bCloseReported = TakeFailedCalls(capture, { "ID3D12GraphicsCommandList::Close" }, reported);
		const std::vector<SDebugMessage> closeMessages = debugCapture.Take();
		Report.Check(
			SUCCEEDED(nativeClose) && nativeCloseMessages.empty() && bCloseReported
				&& IsExactly(closeMessages, { D3D12_MESSAGE_ID_COMMAND_LIST_CLOSED }, bDebugLayer),
			"command list HRESULTs (%s): close() reports the failed Close of a list closed natively inside the recording (nvrhi: %s; debug layer: %s)",
			variant, reported.c_str(), DescribeDebugMessages(closeMessages).c_str());
		commandList = nullptr;

		device->waitForIdle();
		device = nullptr;
		const std::vector<SDebugMessage> releaseMessages = debugCapture.Take();
		Report.Check(
			capture.Messages.empty() && releaseMessages.empty(),
			"command list HRESULTs (%s): releasing the lists whose calls failed, never executed, and the device reports nothing (nvrhi: %zu; debug layer: %s)",
			variant, capture.Messages.size(), DescribeDebugMessages(releaseMessages).c_str());
	}

	if (infoQueue)
	{
		infoQueue->PopStorageFilter();
		infoQueue->UnregisterMessageCallback(cookie);
	}
}
}
