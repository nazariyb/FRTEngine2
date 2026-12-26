#include "Graphics/Render/RHI/D3D12/D3D12Backend.h"

#include <algorithm>
#include <cstdio>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <vector>

#include <nvrhi/d3d12.h>
#include <nvrhi/validation.h>

#include "BuildConfig.h"
#include "Exception.h"
#include "Window.h"
#include "Containers/String.h"
#include "Graphics/Render/RenderCommonTypes.h"
#include "Log/Log.h"
#include "Math/MathUtility.h"
#include "Platform/IoBackend.h"
#include "Platform/Platform.h"


namespace frt::graphics::rhi
{
namespace
{
// The one place the engine names a D3D12 object (ID3D12Object::SetName, as UTF-16): the device, the queue and the
// frame's list, which nvrhi leaves unnamed.
void SetDebugName (ID3D12Object* Object, FStringView Name)
{
	if (Object && !Name.IsEmpty())
	{
		Object->SetName(ToWide(Name).CStr());
	}
}

// Adapters in high-performance order, requiring DXR tier 1.1 (inline ray queries). WARP is
// skipped: it reports ray tracing but is useless for it.
ComPtr<IDXGIAdapter1> PickAdapter (IDXGIFactory6* Factory)
{
	ComPtr<IDXGIAdapter1> fallback;
	for (UINT index = 0;; ++index)
	{
		ComPtr<IDXGIAdapter1> adapter;
		if (Factory->EnumAdapterByGpuPreference(index, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter))
			== DXGI_ERROR_NOT_FOUND)
		{
			break;
		}
		DXGI_ADAPTER_DESC1 desc = {};
		adapter->GetDesc1(&desc);
		if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
		{
			continue;
		}
		ComPtr<ID3D12Device> probe;
		if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&probe))))
		{
			continue;
		}
		if (!fallback)
		{
			fallback = adapter;
		}
		D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5 = {};
		if (SUCCEEDED(probe->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5)))
			&& options5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1)
		{
			return adapter;
		}
	}
	return fallback;
}

// The modes Output lists in Format, in DXGI's order.
std::vector<DXGI_MODE_DESC> GetOutputDisplayModes (IDXGIOutput* Output, DXGI_FORMAT Format)
{
	uint32 count = 0;
	uint32 flags = 0;

	THROW_IF_FAILED(Output->GetDisplayModeList(Format, flags, &count, nullptr));

	std::vector<DXGI_MODE_DESC> modes;
	modes.resize(count);
	THROW_IF_FAILED(Output->GetDisplayModeList(Format, flags, &count, modes.data()));
	return modes;
}

// Fills Options from the outputs attached to Adapter, and reports how many there were. Leaves Options empty when the
// adapter drives no display.
uint8 CollectAdapterOutputs (IDXGIAdapter1* Adapter, SDisplayOptions& Options)
{
	ComPtr<IDXGIOutput> output;

	auto& resolutions = Options.Resolutions;
	auto& refreshRates = Options.RefreshRates;

	Options.OutputsNum = 0;
	while (Adapter->EnumOutputs(Options.OutputsNum, output.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND)
	{
		++Options.OutputsNum;

		DXGI_OUTPUT_DESC outputDesc;
		output->GetDesc(&outputDesc);
		Options.OutputsNames.emplace_back(FString::FromWide(outputDesc.DeviceName));
		const RECT& rect = outputDesc.DesktopCoordinates;
		Options.OutputsRects.push_back({ rect.left, rect.top, rect.right, rect.bottom });

		auto& resolutionsNum = Options.ResolutionOptionNums.emplace_back(0u);
		const size_t outputFirstResolution = resolutions.size();

		for (const DXGI_MODE_DESC& mode : GetOutputDisplayModes(output.Get(), DXGI_FORMAT_R8G8B8A8_UNORM))
		{
			const SResolution resolution { mode.Width, mode.Height };

			// Rebuilt each iteration: the emplace_back below can reallocate.
			const auto thisOutputResolutions = std::span(resolutions).subspan(outputFirstResolution);

			if (!std::ranges::contains(thisOutputResolutions, resolution))
			{
				++resolutionsNum;
				resolutions.emplace_back(resolution);
				Options.RefreshRateOptionNums.emplace_back(0u);
			}

			// Relies on GetDisplayModeList grouping every mode of one resolution together, which it does - it sorts
			// by width, then height, then refresh rate.
			Options.RefreshRateOptionNums.back()++;
			refreshRates.emplace_back(
				math::EncodeTwoIntoOne<uint32, uint64>(mode.RefreshRate.Numerator, mode.RefreshRate.Denominator));
		}
	}

	return Options.OutputsNum;
}

rhi::SDeviceCaps QueryCaps (ID3D12Device5* Device)
{
	rhi::SDeviceCaps caps;
	for (const D3D_SHADER_MODEL model :
		{ D3D_SHADER_MODEL_6_9, D3D_SHADER_MODEL_6_8, D3D_SHADER_MODEL_6_7, D3D_SHADER_MODEL_6_6 })
	{
		D3D12_FEATURE_DATA_SHADER_MODEL sm = { model };
		if (SUCCEEDED(Device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))))
		{
			caps.HighestShaderModel = sm.HighestShaderModel;
			break;
		}
	}
	D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
	if (SUCCEEDED(Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))))
	{
		caps.ResourceBindingTier = options.ResourceBindingTier;
		caps.bTypedUavLoadAdditionalFormats = options.TypedUAVLoadAdditionalFormats;
	}
	D3D12_FEATURE_DATA_D3D12_OPTIONS1 options1 = {};
	if (SUCCEEDED(Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &options1, sizeof(options1))))
	{
		caps.WaveLaneCountMin = options1.WaveLaneCountMin;
		caps.WaveLaneCountMax = options1.WaveLaneCountMax;
	}
	D3D12_FEATURE_DATA_D3D12_OPTIONS4 options4 = {};
	if (SUCCEEDED(Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS4, &options4, sizeof(options4))))
	{
		caps.bNative16BitOps = options4.Native16BitShaderOpsSupported;
	}
	D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5 = {};
	if (SUCCEEDED(Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5))))
	{
		caps.RaytracingTier = options5.RaytracingTier;
	}
	D3D12_FEATURE_DATA_D3D12_OPTIONS9 options9 = {};
	if (SUCCEEDED(Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9, &options9, sizeof(options9))))
	{
		caps.bInt64Atomics = options9.AtomicInt64OnTypedResourceSupported;
	}
	// The radiance cache's key inserts: 64-bit compare-exchanges on a bindless buffer.
	D3D12_FEATURE_DATA_D3D12_OPTIONS11 options11 = {};
	if (SUCCEEDED(Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS11, &options11, sizeof(options11))))
	{
		caps.bInt64AtomicsOnHeapResources = options11.AtomicInt64OnDescriptorHeapResourceSupported;
	}
	D3D12_FEATURE_DATA_D3D12_OPTIONS12 options12 = {};
	if (SUCCEEDED(Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options12, sizeof(options12))))
	{
		caps.bEnhancedBarriers = options12.EnhancedBarriersSupported;
	}
	caps.bOpacityMicromaps = caps.RaytracingTier >= D3D12_RAYTRACING_TIER_1_2;
	caps.bShaderExecutionReordering =
		caps.HighestShaderModel >= D3D_SHADER_MODEL_6_9 && caps.RaytracingTier >= D3D12_RAYTRACING_TIER_1_2;
	D3D12_FEATURE_DATA_D3D12_OPTIONS22 options22 = {};
	if (SUCCEEDED(Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS22, &options22, sizeof(options22))))
	{
		caps.bSerActuallyReorders = options22.ShaderExecutionReorderingActuallyReorders;
	}
	return caps;
}

void ReportDeviceRemoved (ID3D12Device5* Device)
{
	const HRESULT reason = Device->GetDeviceRemovedReason();
	std::fprintf(stderr, "[renderer] DEVICE REMOVED: 0x%08lx\n", reason);
	ComPtr<ID3D12DeviceRemovedExtendedData1> dred;
	if (SUCCEEDED(Device->QueryInterface(IID_PPV_ARGS(&dred))))
	{
		D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 breadcrumbs = {};
		if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput1(&breadcrumbs)))
		{
			for (const D3D12_AUTO_BREADCRUMB_NODE1* node = breadcrumbs.pHeadAutoBreadcrumbNode; node;
				node = node->pNext)
			{
				const uint32 completed = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0u;
				if (completed < node->BreadcrumbCount)
				{
					// No name pointer at all for a list that was never named.
					const FString listName = FString::FromWide(node->pCommandListDebugNameW);
					std::fprintf(
						stderr, "  [dred] list '%s' stopped at op %u / %u\n",
						listName.IsEmpty() ? "?" : listName.CStr(), completed, node->BreadcrumbCount);
				}
			}
		}
		D3D12_DRED_PAGE_FAULT_OUTPUT1 pageFault = {};
		if (SUCCEEDED(dred->GetPageFaultAllocationOutput1(&pageFault)) && pageFault.PageFaultVA)
		{
			std::fprintf(
				stderr, "  [dred] page fault at VA 0x%llx\n", static_cast<unsigned long long>(pageFault.PageFaultVA));
		}
	}
	std::fflush(stderr);
}

#if FRT_BUILD_DEBUG
// Debug only: a back buffer's wrap describes the resource it wraps, as nvrhi keeps the description as given and reads
// nothing back (d3d12-texture.cpp createHandleForNativeTexture): its dimension, width, height, format, mips, array
// size and sample count are the resource's. A wrong extent shows in every capture of the back buffer, but a wrong
// format nowhere, until a framebuffer disagrees with its pipeline. A difference logs "[rhi] error: ..." and asserts.
void CheckBackBufferWrap (ID3D12Resource* Resource, const nvrhi::TextureDesc& Desc)
{
	frt_assert(Resource);
	if (!Resource)
	{
		return;
	}
	// A typed colour format: convertFormat gives its view format, which is then the resource's own format too.
	frt_assert(!Desc.isTypeless && !nvrhi::getFormatInfo(Desc.format).hasDepth);
	D3D12_RESOURCE_DIMENSION dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	uint64 depthOrArraySize = Desc.arraySize;
	switch (Desc.dimension)
	{
		case nvrhi::TextureDimension::Texture1D:
		case nvrhi::TextureDimension::Texture1DArray: dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D; break;
		case nvrhi::TextureDimension::Texture3D:
			dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
			depthOrArraySize = Desc.depth;
			break;
		default: break;
	}
	const D3D12_RESOURCE_DESC actual = Resource->GetDesc();
	FString differences;
	const auto compare = [&differences] (const char* Field, uint64 Value, uint64 Described)
	{
		if (Value != Described)
		{
			differences += FString::Format(" {} {} where the description says {};", Field, Value, Described);
		}
	};
	compare("Dimension", static_cast<uint64>(actual.Dimension), static_cast<uint64>(dimension));
	compare("Width", actual.Width, Desc.width);
	compare("Height", actual.Height, Desc.height);
	compare("DepthOrArraySize", actual.DepthOrArraySize, depthOrArraySize);
	compare("MipLevels", actual.MipLevels, Desc.mipLevels);
	compare(
		"Format", static_cast<uint64>(actual.Format), static_cast<uint64>(nvrhi::d3d12::convertFormat(Desc.format)));
	compare("SampleCount", actual.SampleDesc.Count, Desc.sampleCount);
	if (!differences.IsEmpty())
	{
		log::Error(
			"rhi", "error: the texture '{}' nvrhi wraps is not the one its description describes:{}",
			FStringView(Desc.debugName.c_str(), Desc.debugName.size()), differences);
		frt_assert(false);
	}
}
#endif
}


/**
 * The D3D12 debug layer's messages, routed to the log while the layer is on (N3). CORRUPTION, ERROR
 * and WARNING become "[rhi] D3D12 <SEVERITY> #<id>: <text>" the first time a message (its severity,
 * ID and text) is seen, and are counted after that; Unregister logs "[rhi] D3D12 <SEVERITY> #<id>
 * x<count>: <text>" once per distinct message. Nothing is filtered out by ID - an ID the base already
 * emits must not hide a new instance of it - and PortGate judges the lines against the
 * expected-message record (Messages.ini). The info queue calls back on whichever thread made the call
 * that raised a message, so the table is locked, and the callback never throws.
 *
 * Two info lines frame the routing, so a log shows it was on from the device's creation to its
 * release: a run without them was not checked, however clean it looks. Their words stay clear of
 * what PortGate's message check matches (error, warning, fatal).
 */
class CD3D12Backend::CDebugLayerMessages
{
public:
	// Registers the callback with Device's info queue, then routes what the layer stored before it
	// existed (device creation); false, with a line saying so, when it cannot register.
	bool Register (ID3D12Device5* Device, DWORD& OutCookie)
	{
		ComPtr<ID3D12InfoQueue1> queue;
		HRESULT hr = Device->QueryInterface(IID_PPV_ARGS(&queue));
		if (SUCCEEDED(hr))
		{
			// Every message reaches the callback whatever storage filter is set, a machine-wide mute
			// (d3dconfig, the DirectX control panel) included: the gate must not depend on the machine.
			hr = queue->RegisterMessageCallback(&OnMessage, D3D12_MESSAGE_CALLBACK_IGNORE_FILTERS, this, &OutCookie);
		}
		if (FAILED(hr))
		{
			log::Warning(
				"rhi", "warning: the D3D12 debug layer is on, but its messages cannot be routed to the log (0x{:08x})",
				static_cast<uint32>(hr));
			return false;
		}
		RouteStored(queue.Get());
		log::Info("rhi", "D3D12 debug layer on: its messages are routed to the log");
		return true;
	}

	// No message arrives after this; then the summary, one line per distinct message, and the line
	// that closes the routing. False when the callback could not be unregistered: the info queue may
	// then still call it, so the caller must never free this object.
	bool Unregister (ID3D12Device5* Device, DWORD Cookie)
	{
		ComPtr<ID3D12InfoQueue1> queue;
		HRESULT hr = Device ? Device->QueryInterface(IID_PPV_ARGS(&queue)) : E_POINTER;
		if (SUCCEEDED(hr))
		{
			hr = queue->UnregisterMessageCallback(Cookie);
		}
		const std::scoped_lock lock(Mutex);
		uint64 total = 0u;
		for (const SMessage& message : Messages)
		{
			log::Write("rhi", message.Level, FString::Format("{} x{}: {}", message.Head, message.Count, message.Text));
			total += message.Count;
		}
		if (FAILED(hr))
		{
			log::Warning(
				"rhi",
				"warning: the D3D12 debug layer's message callback cannot be unregistered (0x{:08x}): its table "
				"is kept",
				static_cast<uint32>(hr));
			return false;
		}
		log::Info("rhi", "D3D12 debug layer routing ended: {} distinct messages, {} in all", Messages.size(), total);
		return true;
	}

private:
	struct SMessage
	{
		log::ELevel Level = log::ELevel::Warning;
		FString Head;   // "D3D12 <SEVERITY> #<id>"
		FString Text;
		uint64 Count = 0u;
	};


	static void CALLBACK OnMessage (
		D3D12_MESSAGE_CATEGORY,
		D3D12_MESSAGE_SEVERITY Severity,
		D3D12_MESSAGE_ID Id,
		LPCSTR Description,
		void* Context) noexcept
	{
		const char* severity = nullptr;
		log::ELevel level = log::ELevel::Error;
		switch (Severity)
		{
			case D3D12_MESSAGE_SEVERITY_CORRUPTION: severity = "CORRUPTION"; break;
			case D3D12_MESSAGE_SEVERITY_ERROR: severity = "ERROR"; break;
			case D3D12_MESSAGE_SEVERITY_WARNING:
				severity = "WARNING";
				level = log::ELevel::Warning;
				break;
			default: return;   // INFO and MESSAGE are not routed
		}
		if (Context == nullptr)
		{
			return;
		}
		try
		{
			static_cast<CDebugLayerMessages*>(Context)->Add(
				level, severity, static_cast<int32>(Id), Description ? Description : "");
		}
		catch (...)
		{
			// Nothing may unwind into the runtime: a message that cannot be recorded is dropped.
		}
	}

	// The messages the queue stored before the callback was registered (D3D12CreateDevice raises them
	// with nobody listening), through the callback's own path. Called once, right after registering
	// and before any other call on the device, so nothing stored here also reaches the callback. An
	// empty retrieval filter lets every stored message through.
	void RouteStored (ID3D12InfoQueue1* Queue)
	{
		if (FAILED(Queue->PushEmptyRetrievalFilter()))
		{
			log::Warning("rhi", "warning: the D3D12 messages stored before the routing began cannot be read");
			return;
		}
		const UINT64 count = Queue->GetNumStoredMessagesAllowedByRetrievalFilter();
		std::vector<uint64> storage;   // 8-byte words: a D3D12_MESSAGE holds pointers
		for (UINT64 index = 0u; index < count; ++index)
		{
			SIZE_T bytes = 0u;
			if (FAILED(Queue->GetMessage(index, nullptr, &bytes)) || bytes < sizeof(D3D12_MESSAGE))
			{
				continue;
			}
			storage.assign((bytes + sizeof(uint64) - 1u) / sizeof(uint64), 0u);
			D3D12_MESSAGE* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
			if (SUCCEEDED(Queue->GetMessage(index, message, &bytes)))
			{
				OnMessage(message->Category, message->Severity, message->ID, message->pDescription, this);
			}
		}
		Queue->PopRetrievalFilter();
	}

	void Add (log::ELevel Level, const char* Severity, int32 Id, const char* Description)
	{
		// One line per message: a line break inside the text would end the line PortGate reads.
		FString text(Description);
		for (char& c : text)
		{
			if (c == '\r' || c == '\n')
			{
				c = ' ';
			}
		}
		text = std::move(text).TrimEnd();
		FString head = FString::Format("D3D12 {} #{}", Severity, Id);
		FString line = FString::Format("{}: {}", head, text);
		bool bFirst = false;
		{
			const std::scoped_lock lock(Mutex);
			const auto [it, bInserted] = Index.try_emplace(line, static_cast<uint32>(Messages.size()));
			if (bInserted)
			{
				Messages.push_back({ Level, std::move(head), std::move(text), 1u });
			}
			else
			{
				++Messages[it->second].Count;
			}
			bFirst = bInserted;
		}
		if (bFirst)
		{
			log::Write("rhi", Level, line);
		}
	}

	std::mutex Mutex;
	std::vector<SMessage> Messages;              // in the order first seen
	std::unordered_map<FString, uint32> Index;   // the first line of each message -> Messages
};


std::unique_ptr<IGpuBackend> IGpuBackend::CreateD3D12 (const SBackendDesc& Desc)
{
	return std::make_unique<CD3D12Backend>(Desc);
}

// The device, the queue and the fence, nvrhi's device over them, then the caps and the adapter's name,
// then the swap chain for the window: it gets its buffers at the renderer's first Resize.
CD3D12Backend::CD3D12Backend (const SBackendDesc& Desc)
	: Window(Desc.Window)
{
	CreateDevice();
	CreateNvrhiDevice();
	QueryDeviceFacts();
	CreateSwapChain(false);
}

#if FRT_WITH_DEV_TOOLS
// GpuTestSupport's: no window, so no swap chain; no debug layer (the header says why).
CD3D12Backend::CD3D12Backend (SWarpForTests)
{
	CreateDevice(true);
	CreateNvrhiDevice();
	QueryDeviceFacts();
}
#endif

void CD3D12Backend::QueryDeviceFacts ()
{
	// The device the asset system's I/O backend gets (asset-manager M6 decision 10) is the one nvrhi reports, through the
	// validation layer's wrapper as well: a DirectStorage queue and nvrhi's resources share one device.
	frt_assert(GetNativeDeviceForIo() == GetDevice()->getNativeObject(nvrhi::ObjectTypes::D3D12_Device).pointer);
	Caps = QueryCaps(Device.Get());
	DXGI_ADAPTER_DESC1 desc = {};
	Adapter->GetDesc1(&desc);
	AdapterName = FString::FromWide(desc.Description);
}

// Brief 6.1 step 7. The renderer has released every nvrhi object it made, its frame list included,
// and nothing has been submitted since its last flush.
CD3D12Backend::~CD3D12Backend ()
{
	// The back buffers' framebuffers and wraps, at once, then nvrhi's garbage collection.
	ReleaseBackBuffers();
	if (NvrhiDevice)
	{
		// No nvrhi object may outlive the device (IGpuBackend). The live-object guard checks it for every object
		// CDevice and the backend created: one still alive here would use the device's state when it is destroyed.
		// Logged in every configuration, so every gate fails on it.
		[[maybe_unused]] const uint32 liveObjects = LiveObjects.ReportAndRelease();
		frt_assert(liveObjects == 0u);
		// The device's own count sees only command lists: nvrhi's D3D12 objects hold no reference to their
		// device, and of the validation layer's wrappers only command lists hold one to the device's wrapper.
		// So it catches a command list that outlives the device while the validation layer is on.
		NvrhiDevice->AddRef();
		[[maybe_unused]] const unsigned long references = NvrhiDevice->Release();
		frt_assert(references == 1u);
		SrvHeap = {};
		SamplerHeap = {};
		// Waits until the GPU is idle.
		NvrhiDevice = nullptr;
	}
	if (FenceEvent)
	{
		CloseHandle(FenceEvent);
	}
	// Last, once nothing more can raise a message (nvrhi's device is gone too), and before the device
	// goes (N3).
	if (DebugLayerMessages)
	{
		if (!DebugLayerMessages->Unregister(Device.Get(), DebugLayerCookie))
		{
			// Still registered: the queue may call it while the device is released, so it is never freed.
			(void)DebugLayerMessages.release();
		}
		DebugLayerMessages.reset();
	}
}

void CD3D12Backend::CreateDevice (bool bWarp)
{
#if FRT_WITH_DEV_TOOLS
	// FRT_D3D_DEBUG=0/1 in the environment overrides the build's default (BuildConfig.h); an empty
	// value does not. Never for GpuTestSupport's WARP backend (SWarpForTests).
	const std::optional<FString> gpuDebug = platform::GetEnvironmentValue("FRT_D3D_DEBUG");
	bGpuDebug =
		!bWarp && (gpuDebug && !gpuDebug->IsEmpty() ? gpuDebug->StartsWith('1') : FRT_GPU_DEBUG_BY_DEFAULT != 0);
	if (bGpuDebug)
	{
		ComPtr<ID3D12Debug1> debug;
		if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
		{
			debug->EnableDebugLayer();
			if (const std::optional<FString> gbv = platform::GetEnvironmentValue("FRT_GBV");
				gbv && gbv->StartsWith('1'))
			{
				debug->SetEnableGPUBasedValidation(TRUE);
			}
		}
		ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> dred;
		if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dred))))
		{
			dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
			dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
		}
	}
	const UINT factoryFlags = bGpuDebug ? DXGI_CREATE_FACTORY_DEBUG : 0u;

	// PIX takes GPU captures only of a process that has its capturer in it before the device is made.
	// Whoever starts the engine for that names the library in HART_PIX_CAPTURER (Hart does, for its "run
	// under PIX": HartProject.py run --under pix); PIX's window then attaches to the process like to any
	// other. A process PIX launched itself has the library already.
	if (const std::filesystem::path capturer = platform::GetEnvironmentPath("HART_PIX_CAPTURER");
		!capturer.empty() && !GetModuleHandleW(ToWide("WinPixGpuCapturer.dll").CStr()))
	{
		if (LoadLibraryW(capturer.c_str()))
		{
			log::Info("rhi", "PIX capturer loaded: attach from PIX to take a GPU capture");
		}
		else
		{
			log::Warning(
				"rhi", "warning: the PIX capturer {} cannot be loaded (error {}): no GPU captures from PIX",
				FString::FromPath(capturer), GetLastError());
		}
	}
#else
	const UINT factoryFlags = 0u;
#endif

	THROW_IF_FAILED(CreateDXGIFactory2(factoryFlags, IID_PPV_ARGS(&Factory)));
	if (bWarp)
	{
		THROW_IF_FAILED(Factory->EnumWarpAdapter(IID_PPV_ARGS(&Adapter)));
	}
	else
	{
		Adapter = PickAdapter(Factory.Get());
	}
	frt_assert(Adapter);

	HRESULT hr = D3D12CreateDevice(Adapter.Get(), D3D_FEATURE_LEVEL_12_2, IID_PPV_ARGS(&Device));
	if (FAILED(hr))
	{
		THROW_IF_FAILED(D3D12CreateDevice(Adapter.Get(), D3D_FEATURE_LEVEL_12_1, IID_PPV_ARGS(&Device)));
	}
#if FRT_WITH_DEV_TOOLS
	// Before any other call on the device: every message the layer raises from here on reaches the log.
	if (bGpuDebug)
	{
		DebugLayerMessages = std::make_unique<CDebugLayerMessages>();
		if (!DebugLayerMessages->Register(Device.Get(), DebugLayerCookie))
		{
			DebugLayerMessages.reset();
		}
	}
#endif
	rhi::SetDebugName(Device.Get(), "FRT Device");

	BOOL allowTearing = FALSE;
	if (SUCCEEDED(
		Factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing))))
	{
		bTearingSupported = allowTearing == TRUE;
	}

	D3D12_COMMAND_QUEUE_DESC queueDesc = {};
	queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	THROW_IF_FAILED(Device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&CommandQueue)));
	rhi::SetDebugName(CommandQueue.Get(), "FRT Direct Queue");

	THROW_IF_FAILED(Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence)));
	FenceEvent = CreateEventEx(nullptr, nullptr, 0, EVENT_ALL_ACCESS);
}

// The device CreateDevice made and CreateNvrhiDevice gave nvrhi::d3d12::createDevice, as ID3D12Device, the interface
// DirectStorage's queue description takes: a static_cast of the void* back to ID3D12Device* is exact.
void* CD3D12Backend::GetNativeDeviceForIo () const
{
	ID3D12Device* const device = Device.Get();
	return device;
}

// The ID3D12Resource nvrhi created the texture over, as DirectStorage's destination takes it (asset-manager M8 decision 6).
// nvrhi's validation layer wraps no texture, so the object is nvrhi's own.
void* CD3D12Backend::GetNativeTextureForIo (nvrhi::ITexture& Texture) const
{
	return Texture.getNativeObject(nvrhi::ObjectTypes::D3D12_Resource).pointer;
}

// The ID3D12Resource nvrhi created the buffer over (or placed it as), as DirectStorage's buffer destination takes it
// (asset-manager M9a decision 27). nvrhi's validation layer wraps no buffer, so the object is nvrhi's own.
void* CD3D12Backend::GetNativeBufferForIo (nvrhi::IBuffer& Buffer) const
{
	return Buffer.getNativeObject(nvrhi::ObjectTypes::D3D12_Resource).pointer;
}

// The direct queue waits on the GPU for the I/O backend's fence (asset-manager M8 decision 6); the CPU never blocks here.
void CD3D12Backend::QueueWaitExternal (const platform::SNativeFence& External)
{
	frt_assert(External.Fence != nullptr);
	THROW_IF_FAILED(CommandQueue->Wait(static_cast<ID3D12Fence*>(External.Fence), External.Value));
}

SDisplayOptions CD3D12Backend::GetDisplayOptions () const
{
	SDisplayOptions options;

	if (CollectAdapterOutputs(Adapter.Get(), options) > 0)
	{
		return options;
	}

	// A hybrid-graphics laptop wires the panel to the integrated GPU, so the discrete adapter the device runs on owns
	// no DXGI outputs at all. Presenting still works - the driver does the cross-adapter copy - but mode enumeration
	// has to come from whichever adapter actually drives a display, otherwise OutputsNum stays 0 and every OutputIndex
	// lookup in SDisplayOptions asserts. Factory is the adapter's parent: PickAdapter enumerated the adapter there.
	ComPtr<IDXGIAdapter1> adapter;
	for (uint32 index = 0; Factory->EnumAdapters1(index, adapter.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND;
		++index)
	{
		if (CollectAdapterOutputs(adapter.Get(), options) > 0)
		{
			return options;
		}
	}

	return options;
}

// nvrhi's device over the device and the queue CreateDevice made (brief 4.2 checkpoint 2). While the
// debug layer is on, nvrhi's validation layer wraps it, unless FRT_NVRHI_VALIDATION=0 turns that off
// for triage (Q24). Then nvrhi's shader-visible heaps are recorded for Present's check.
void CD3D12Backend::CreateNvrhiDevice ()
{
	// The library that was loaded must be the one these headers describe: outside Release nvrhi is a
	// DLL of its own.
	if (!nvrhi::verifyHeaderVersion())
	{
		log::Error("rhi", "error: the nvrhi library is not the version of its headers ({})", nvrhi::c_HeaderVersion);
		throw std::runtime_error("nvrhi: the library is not the version of its headers");
	}

	nvrhi::d3d12::DeviceDesc desc;
	desc.errorCB = &NvrhiMessages;
	desc.pDevice = Device.Get();
	desc.pGraphicsCommandQueue = CommandQueue.Get();
	// One shader-visible heap for the engine's slots and nvrhi's own views, large enough never to
	// grow (Q2). Timer queries for the profiler's 256 scopes per frame in each of the 2 frames in
	// flight (W9): one nvrhi timer query holds both of a scope's timestamps. The other heaps keep
	// nvrhi's sizes.
	desc.shaderResourceViewHeapSize = 131072u;
	desc.maxTimerQueries = 512u;
	// The shaders index ResourceDescriptorHeap directly. nvrhi drops the root signature flag without
	// a word when the device cannot (it needs resource binding tier 3 and SM 6.6), so the support is
	// checked below, in every configuration.
	desc.enableHeapDirectlyIndexed = true;
	// Legacy barriers, as the renderer has always recorded them (Q1).
	desc.enableEnhancedBarriers = false;
	NvrhiDevice = nvrhi::d3d12::createDevice(desc);
	if (!NvrhiDevice)
	{
		throw std::runtime_error("nvrhi: the device could not be created");
	}
	if (!NvrhiDevice->queryFeatureSupport(nvrhi::Feature::HeapDirectlyIndexed))
	{
		log::Error(
			"rhi",
			"error: the device cannot index its descriptor heap directly (resource binding tier 3 and SM 6.6), "
			"which every shader does");
		throw std::runtime_error("nvrhi: the device cannot index its descriptor heap directly");
	}

#if FRT_WITH_DEV_TOOLS
	if (bGpuDebug)
	{
		// The validation layer checks on the CPU only (R41). FRT_NVRHI_VALIDATION=0 turns it off for
		// triage and any other integer keeps it on; either way the switch was honoured, which its line
		// says (N4). Any other value is ignored with a warning and the layer stays on, so a run that set
		// it fails the gate instead of passing as a triage run without validation.
		bool bValidation = true;
		if (const std::optional<FString> validation = platform::GetEnvironmentValue("FRT_NVRHI_VALIDATION");
			validation && !validation->IsEmpty())
		{
			if (const std::optional<int64> value = validation->TrimStartAndEnd().TryParse<int64>())
			{
				bValidation = *value != 0;
				log::Warning("rhi", "warning: switch FRT_NVRHI_VALIDATION={} active", *validation);
			}
			else
			{
				log::Warning(
					"rhi",
					"warning: FRT_NVRHI_VALIDATION={} is not an integer: it is ignored, and the nvrhi validation "
					"layer stays on",
					*validation);
			}
		}
		if (bValidation)
		{
			NvrhiDevice = nvrhi::validation::createValidationLayer(NvrhiDevice);
			log::Info("rhi", "nvrhi validation layer on");
		}
	}
#endif

	// Through the D3D12 device under the validation layer's wrapper, never a cast of it (N14).
	nvrhi::d3d12::IDevice* d3d12Device = NvrhiDevice->getNativeObject(nvrhi::ObjectTypes::Nvrhi_D3D12_Device);
	const auto record = [] (nvrhi::d3d12::IDescriptorHeap* Heap, SShaderVisibleHeap& Out)
	{
		Out.Heap = Heap->getShaderVisibleHeap();
		Out.GpuStart = Out.Heap->GetGPUDescriptorHandleForHeapStart();
		Out.NumDescriptors = Out.Heap->GetDesc().NumDescriptors;
	};
	record(d3d12Device->getDescriptorHeap(nvrhi::d3d12::DescriptorHeapType::ShaderResourceView), SrvHeap);
	record(d3d12Device->getDescriptorHeap(nvrhi::d3d12::DescriptorHeapType::Sampler), SamplerHeap);
	frt_assert(
		SrvHeap.NumDescriptors == desc.shaderResourceViewHeapSize
		&& SamplerHeap.NumDescriptors == desc.samplerHeapSize);
}

void CD3D12Backend::CreateSwapChain (bool bFullscreen)
{
	ReleaseBackBuffers();
	SwapChain.Reset();

	const Vector2f size = Window->GetWindowSize();
	DXGI_SWAP_CHAIN_DESC1 desc = {};
	desc.Width = static_cast<UINT>(size.x);
	desc.Height = static_cast<UINT>(size.y);
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	desc.BufferCount = SwapChainBufferCount;
	desc.Scaling = DXGI_SCALING_NONE;
	desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	desc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
	desc.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH | (bTearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u);

	DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen = {};
	fullscreen.RefreshRate = DisplayRefreshRate;
	fullscreen.Windowed = !bFullscreen;

	ComPtr<IDXGISwapChain1> swapChain1;
	THROW_IF_FAILED(Factory->CreateSwapChainForHwnd(
		CommandQueue.Get(), Window->GetHandle(), &desc, &fullscreen, nullptr, &swapChain1));
	THROW_IF_FAILED(swapChain1.As(&SwapChain));
	// Alt+Enter is handled by the engine's display settings.
	Factory->MakeWindowAssociation(Window->GetHandle(), DXGI_MWA_NO_ALT_ENTER);
}

bool CD3D12Backend::ResizeSwapChain (bool bNewFullscreenState, SRefreshRate RefreshRate)
{
	DisplayRefreshRate = { RefreshRate.Numerator, RefreshRate.Denominator };

	// In every branch, before the swap chain is resized, recreated or dropped: the caller has flushed once, and a
	// release keyed to the next fence value would leave the framebuffers and wraps holding the buffers (N8's exception).
	ReleaseBackBuffers();

	BOOL bWasFullscreenRaw = FALSE;
	if (SwapChain)
	{
		SwapChain->GetFullscreenState(&bWasFullscreenRaw, nullptr);
	}
	const bool bWasFullscreen = bWasFullscreenRaw != FALSE;
	if (SwapChain && bWasFullscreen && !bNewFullscreenState)
	{
		SwapChain->SetFullscreenState(FALSE, nullptr);
	}

	bool bSizeChanged = false;
	const Vector2f size = Window->GetWindowSize();
	if (size.x > 0.0f && size.y > 0.0f)
	{
		if (!SwapChain || bWasFullscreen != bNewFullscreenState)
		{
			CreateSwapChain(bNewFullscreenState);
		}
		else
		{
			THROW_IF_FAILED(SwapChain->ResizeBuffers(
				SwapChainBufferCount, static_cast<UINT>(size.x), static_cast<UINT>(size.y), DXGI_FORMAT_R8G8B8A8_UNORM,
				DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH
					| (bTearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u)));
		}
		if (bWasFullscreen && bNewFullscreenState)
		{
			DXGI_MODE_DESC mode = {};
			mode.Width = static_cast<UINT>(size.x);
			mode.Height = static_cast<UINT>(size.y);
			mode.RefreshRate = DisplayRefreshRate;
			mode.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			SwapChain->ResizeTarget(&mode);
		}

		DXGI_SWAP_CHAIN_DESC1 desc = {};
		THROW_IF_FAILED(SwapChain->GetDesc1(&desc));
		bSizeChanged = desc.Width != BackBufferWidth || desc.Height != BackBufferHeight;
		BackBufferWidth = desc.Width;
		BackBufferHeight = desc.Height;
		WrapBackBuffers();
		bFrameBuffersReady = true;
	}
	else if (SwapChain)
	{
		// No client area (minimised in exclusive fullscreen, or a window 0 pixels high or wide): drop the swap chain
		// until a real size comes back.
		SwapChain->SetFullscreenState(FALSE, nullptr);
		SwapChain.Reset();
	}
	return bSizeChanged;
}

void CD3D12Backend::ReleaseBackBuffers ()
{
	bFrameBuffersReady = false;
	for (nvrhi::FramebufferHandle& framebuffer : BackBufferFramebuffers)
	{
		framebuffer = nullptr;
	}
	for (SGpuTexture& backBuffer : BackBuffers)
	{
		backBuffer = {};
	}
	if (NvrhiDevice)
	{
		// A frame list's finished submission holds each wrap the frame's barriers replayed into its tracker (W3:
		// setTextureState keeps a reference until the submission is retired), and each framebuffer a graphics state set
		// bound or wrap a clear cleared (d3d12-graphics.cpp:353; d3d12-texture.cpp:1094), until this collection; the
		// caller's flush has waited for the GPU. Then the guard holds the last reference to each framebuffer and wrap,
		// and its sweep releases them: a framebuffer, then the wrap it held. A framebuffer kept past here would hold its
		// buffer, and ResizeBuffers would fail.
		NvrhiDevice->runGarbageCollection();
		LiveObjects.Sweep();
	}
}

void CD3D12Backend::WrapBackBuffers ()
{
	// nvrhi keeps the description as given and reads nothing back from the resource (d3d12-texture.cpp
	// createHandleForNativeTexture), and a TextureDesc defaults to 1x1, while framebuffer sizes, the scissor nvrhi
	// clamps and staging copies all come from the description: so it describes the real buffer, sized from the swap
	// chain's GetDesc1, again at every resize.
	nvrhi::TextureDesc desc;
	desc.width = BackBufferWidth;
	desc.height = BackBufferHeight;
	desc.format = nvrhi::Format::RGBA8_UNORM;
	desc.dimension = nvrhi::TextureDimension::Texture2D;
	desc.mipLevels = 1u;
	desc.arraySize = 1u;
	desc.isRenderTarget = true;
	desc.initialState = nvrhi::ResourceStates::Present;
	desc.keepInitialState = false;
	desc.debugName = "BackBuffer";
	for (uint32 i = 0; i < SwapChainBufferCount; ++i)
	{
		ComPtr<ID3D12Resource> resource;
		THROW_IF_FAILED(SwapChain->GetBuffer(i, IID_PPV_ARGS(&resource)));
		SGpuTexture& backBuffer = BackBuffers[i];
		backBuffer.Texture =
			NvrhiDevice->createHandleForNativeTexture(nvrhi::ObjectTypes::D3D12_Resource, resource.Get(), desc);
		if (!backBuffer.Texture)
		{
			throw std::runtime_error("nvrhi: a back buffer could not be wrapped");
		}
		LiveObjects.Add(backBuffer.Texture.Get(), "texture", "BackBuffer");
#if FRT_BUILD_DEBUG
		CheckBackBufferWrap(resource.Get(), desc);
#endif
		// The wrap holds the resource (d3d12-texture.cpp:533). Its format is the description's, RGBA8_UNORM, which the
		// check above holds to the resource's in Debug.
		backBuffer.Format = desc.format;
		backBuffer.Width = desc.width;
		backBuffer.Height = desc.height;
		// The engine state starts where a buffer the swap chain hands out is: D3D12's PRESENT, the description's initial
		// state, which is COMMON. CDevice::GetCreationState names it Common, as the frame's last transition does, so
		// that one D3D12 state has one engine value.
		backBuffer.State = CDevice::GetCreationState(desc);
		// What draws into the buffer, the final pass of a view that targets it: nvrhi makes the framebuffer's RTV
		// (d3d12-graphics.cpp:218-269), at the wrap's size, and holds the wrap. The validation layer wants the wrap's
		// isRenderTarget (validation-device.cpp:720-727).
		BackBufferFramebuffers[i] =
			NvrhiDevice->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(backBuffer.Texture));
		if (!BackBufferFramebuffers[i])
		{
			throw std::runtime_error("nvrhi: a back buffer's framebuffer could not be created");
		}
		LiveObjects.Add(BackBufferFramebuffers[i].Get(), "framebuffer", "BackBuffer");
	}
}

uint32 CD3D12Backend::GetCurrentBackBufferIndex () const
{
	return SwapChain->GetCurrentBackBufferIndex();
}

SGpuTexture& CD3D12Backend::GetBackBuffer (uint32 Index)
{
	frt_assert(Index < SwapChainBufferCount && bFrameBuffersReady);
	return BackBuffers[Index];
}

nvrhi::IFramebuffer* CD3D12Backend::GetBackBufferFramebuffer (uint32 Index) const
{
	frt_assert(Index < SwapChainBufferCount);
	frt_assert(HasBackBuffers());
	return BackBufferFramebuffers[Index].Get();
}

void CD3D12Backend::CheckShaderVisibleHeaps ()
{
	// Through the D3D12 device under the validation layer's wrapper, never a cast of it (N14).
	nvrhi::d3d12::IDevice* d3d12Device = NvrhiDevice->getNativeObject(nvrhi::ObjectTypes::Nvrhi_D3D12_Device);
	FString changes;
	const auto compare =
		[&changes] (nvrhi::d3d12::IDescriptorHeap* Heap, const SShaderVisibleHeap& Recorded, const char* Name)
	{
		ID3D12DescriptorHeap* const heap = Heap ? Heap->getShaderVisibleHeap() : nullptr;
		const uint64 gpuStart = heap ? heap->GetGPUDescriptorHandleForHeapStart().ptr : 0u;
		const uint32 count = heap ? heap->GetDesc().NumDescriptors : 0u;
		if (heap != Recorded.Heap.Get() || gpuStart != Recorded.GpuStart.ptr || count != Recorded.NumDescriptors)
		{
			changes += FString::Format(
				" the {} heap is {} descriptors from GPU handle 0x{:x}{}, where it was {} from 0x{:x};", Name, count,
				gpuStart, heap != Recorded.Heap.Get() ? " on another heap" : "", Recorded.NumDescriptors,
				static_cast<uint64>(Recorded.GpuStart.ptr));
		}
	};
	compare(
		d3d12Device->getDescriptorHeap(nvrhi::d3d12::DescriptorHeapType::ShaderResourceView), SrvHeap, "CBV/SRV/UAV");
	compare(d3d12Device->getDescriptorHeap(nvrhi::d3d12::DescriptorHeapType::Sampler), SamplerHeap, "sampler");
	if (!changes.IsEmpty())
	{
		// A Grow released the shader-visible heap that the command lists in flight bind, and moved every GPU handle
		// into its new one (d3d12-descriptor-heap.cpp:85-119).
		if (!bHeapChangeReported)
		{
			bHeapChangeReported = true;
			log::Error(
				"rhi", "error: nvrhi's shader-visible heaps are not those of device creation (a heap grew):{}",
				changes);
		}
		frt_assert(false);
	}
}

bool CD3D12Backend::Present (bool bVSync)
{
	CheckShaderVisibleHeaps();
	BOOL bFullscreen = FALSE;
	SwapChain->GetFullscreenState(&bFullscreen, nullptr);
	const bool bTear = !bVSync && bTearingSupported && !bFullscreen;
	const HRESULT hr = SwapChain->Present(bVSync ? 1u : 0u, bTear ? DXGI_PRESENT_ALLOW_TEARING : 0u);
	if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
	{
		ReportDeviceRemoved(Device.Get());
		THROW_IF_FAILED(hr);
	}
	return true;
}

void CD3D12Backend::OnCommandListOpened (nvrhi::ICommandList& CommandList)
{
	// nvrhi pools its D3D12 lists and creates them without a name. The wrapper of the validation layer
	// forwards getNativeObject.
	ID3D12GraphicsCommandList* list = CommandList.getNativeObject(nvrhi::ObjectTypes::D3D12_GraphicsCommandList);
	rhi::SetDebugName(list, "FRT Frame");
}

void CD3D12Backend::Signal (uint64 Value)
{
	CommandQueue->Signal(Fence.Get(), Value);
}

void CD3D12Backend::WaitForValue (uint64 Value)
{
	if (Value == 0u || Fence->GetCompletedValue() >= Value)
	{
		return;
	}
	THROW_IF_FAILED(Fence->SetEventOnCompletion(Value, FenceEvent));
	WaitForSingleObject(FenceEvent, INFINITE);
}

uint64 CD3D12Backend::GetCompletedValue () const
{
	return Fence->GetCompletedValue();
}
}
