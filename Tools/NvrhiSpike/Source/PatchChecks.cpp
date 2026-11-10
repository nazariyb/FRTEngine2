// The GPU checks of nvrhi's FRT: patches (ThirdParty/nvrhi/VERSION.txt lists them), from wave 0 of the
// nvrhi port (lane W0c; the results are in Local/Design/RHI/Port/GpuChecks.md):
// - the barrier observer sees exactly the legacy barriers nvrhi records, and is never called for enhanced
//   barriers;
// - setPermanentBufferState marks its transition permanent, so close() no longer moves the buffer home;
// - debug names reach D3D12 as UTF-16 converted from UTF-8, not widened byte by byte;
// - BLAS compaction without RTXMU, against the engine's native build, and the misuses it refuses
//   (CompactionCheck.cpp);
// - with FRT_GBV=1, which wrong resource states GPU-based validation reports (GbvCheck.cpp, risk R21).
// Later waves added the checks of their patches: the command list HRESULTs (CommandListResultCheck.cpp, W2) and the
// release of a ray-tracing pipeline nvrhi fails to create (RayTracingPipelineCheck.cpp, W7).
// They run in the D3D12 legacy-barrier pass: the port keeps enhanced barriers off (decision Q1), and the
// observer sees legacy barriers only. The enhanced pass only checks that the observer stays silent there.
#include "PatchChecks.h"

#include <windows.h>
#include <d3d12.h>

#include <nvrhi/d3d12.h>
#include <nvrhi/validation.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace spike
{
namespace
{
// The private data ID3D12Object::SetName writes: WKPDID_D3DDebugObjectNameW of d3dcommon.h, which only
// dxguid.lib defines.
constexpr GUID kDebugObjectNameW = { 0x4cca5fd8, 0x921f, 0x42c8, { 0x85, 0x66, 0x70, 0xca, 0xf2, 0xa9, 0xb7, 0x41 } };

// A debug name outside ASCII, as UTF-8 bytes: Cyrillic, Latin-1, a symbol of the basic plane and an emoji
// beyond it. Then the UTF-16 that SetName must receive for it, as code units: without /utf-8, MSVC turns a
// \u escape in a wide literal into its UTF-8 bytes read in the ANSI code page.
constexpr const char* kUtf8Name = "\xD0\xA2\xD0\xB5\xD1\x81\xD1\x82 \xC3\xBC\xC3\xA9 \xE2\x9C\x93 \xF0\x9F\x98\x80";
constexpr wchar_t kUtf16Name[] = { 0x0422, 0x0435, 0x0441, 0x0442, 0x0020, 0x00FC, 0x00E9, 0x0020, 0x2713, 0x0020, 0xD83D, 0xDE00, 0 };

constexpr D3D12_RESOURCE_STATES kShaderResourceStates = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

// ---- The barrier observer ---------------------------------------------------------------------

// One barrier as the observer saw it, reduced to the fields a legacy transition or UAV barrier uses.
struct SObservedBarrier
{
	D3D12_RESOURCE_BARRIER_TYPE Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	D3D12_RESOURCE_BARRIER_FLAGS Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
	ID3D12Resource* Resource = nullptr;
	UINT Subresource = 0u;
	D3D12_RESOURCE_STATES Before = D3D12_RESOURCE_STATE_COMMON;
	D3D12_RESOURCE_STATES After = D3D12_RESOURCE_STATE_COMMON;

	bool operator== (const SObservedBarrier& Other) const = default;
};

SObservedBarrier Transition (ID3D12Resource* Resource, D3D12_RESOURCE_STATES Before, D3D12_RESOURCE_STATES After)
{
	SObservedBarrier barrier;
	barrier.Resource = Resource;
	barrier.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	barrier.Before = Before;
	barrier.After = After;
	return barrier;
}

SObservedBarrier Uav (ID3D12Resource* Resource)
{
	SObservedBarrier barrier;
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	barrier.Resource = Resource;
	return barrier;
}

// One ResourceBarrier call.
struct SBarrierCall
{
	std::vector<SObservedBarrier> Barriers;

	bool operator== (const SBarrierCall& Other) const = default;
};

// nvrhi::d3d12::DeviceDesc::barrierObserver's context: keeps every call made while it is armed.
class CBarrierRecorder
{
public:
	static void Observe (void* Context, const D3D12_RESOURCE_BARRIER* Barriers, uint32_t Count);

	bool bArmed = false;
	uint32_t CallsWhileDisarmed = 0u;
	std::vector<SBarrierCall> Calls;
};

void CBarrierRecorder::Observe (void* Context, const D3D12_RESOURCE_BARRIER* Barriers, uint32_t Count)
{
	CBarrierRecorder& recorder = *static_cast<CBarrierRecorder*>(Context);
	if (!recorder.bArmed)
	{
		++recorder.CallsWhileDisarmed;
		return;
	}
	SBarrierCall& call = recorder.Calls.emplace_back();
	for (uint32_t i = 0u; i < Count; ++i)
	{
		const D3D12_RESOURCE_BARRIER& barrier = Barriers[i];
		SObservedBarrier observed;
		observed.Type = barrier.Type;
		observed.Flags = barrier.Flags;
		switch (barrier.Type)
		{
		case D3D12_RESOURCE_BARRIER_TYPE_TRANSITION:
			observed.Resource = barrier.Transition.pResource;
			observed.Subresource = barrier.Transition.Subresource;
			observed.Before = barrier.Transition.StateBefore;
			observed.After = barrier.Transition.StateAfter;
			break;
		case D3D12_RESOURCE_BARRIER_TYPE_UAV:
			observed.Resource = barrier.UAV.pResource;
			break;
		default:   // aliasing: nvrhi records none
			observed.Resource = barrier.Aliasing.pResourceAfter;
			break;
		}
		call.Barriers.push_back(observed);
	}
}

// Names for the resources a check's messages mention.
struct SResourceName
{
	ID3D12Resource* Resource;
	const char* Name;
};

std::string Describe (const SObservedBarrier& Barrier, const std::vector<SResourceName>& Names)
{
	const char* name = "?";
	for (const SResourceName& entry : Names)
	{
		name = entry.Resource == Barrier.Resource ? entry.Name : name;
	}
	char text[160];
	if (Barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV)
	{
		std::snprintf(text, sizeof(text), "UAV %s", name);
	}
	else if (Barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
	{
		std::snprintf(text, sizeof(text), "%s 0x%X->0x%X%s", name, unsigned(Barrier.Before), unsigned(Barrier.After),
			Barrier.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ? "" : " (one subresource)");
	}
	else
	{
		std::snprintf(text, sizeof(text), "type %d %s", int(Barrier.Type), name);
	}
	if (Barrier.Flags != D3D12_RESOURCE_BARRIER_FLAG_NONE)
	{
		const size_t length = std::strlen(text);
		std::snprintf(text + length, sizeof(text) - length, " flags 0x%X", unsigned(Barrier.Flags));
	}
	return text;
}

std::string Describe (const std::vector<SBarrierCall>& Calls, const std::vector<SResourceName>& Names)
{
	if (Calls.empty())
	{
		return "no ResourceBarrier call";
	}
	std::string text;
	for (size_t i = 0u; i < Calls.size(); ++i)
	{
		text += i == 0u ? "[" : "; [";
		for (size_t j = 0u; j < Calls[i].Barriers.size(); ++j)
		{
			text += (j == 0u ? "" : ", ") + Describe(Calls[i].Barriers[j], Names);
		}
		text += "]";
	}
	return text;
}

ID3D12Resource* NativeResource (nvrhi::IResource* Resource)
{
	return Resource ? static_cast<ID3D12Resource*>(Resource->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource)) : nullptr;
}

void ExecuteAndWait (nvrhi::IDevice* Device, nvrhi::ICommandList* CommandList)
{
	Device->executeCommandList(CommandList);
	Device->waitForIdle();
	Device->runGarbageCollection();
}

// ---- Check 9: the barrier observer --------------------------------------------------------------

// What the replay of known requests works on.
struct SReplayResources
{
	nvrhi::TextureHandle Texture;            // created in ShaderResource
	nvrhi::BufferHandle Buffer;              // a plain buffer
	nvrhi::BufferHandle UavBuffer;           // a buffer that stays in UnorderedAccess
	nvrhi::BufferHandle Vertices;
	nvrhi::BufferHandle Indices;
	nvrhi::rt::GeometryDesc Geometry;
	nvrhi::rt::AccelStructHandle Blas;       // at nvrhi's home for a BLAS, AccelStructBuildBlas
};

bool CreateReplayResources (nvrhi::IDevice* Device, SReplayResources& Out)
{
	nvrhi::TextureDesc textureDesc;
	textureDesc.setWidth(64u).setHeight(64u).setFormat(nvrhi::Format::RGBA8_UNORM).setIsUAV(true)
		.setInitialState(nvrhi::ResourceStates::ShaderResource).setDebugName("ObserverTexture");
	Out.Texture = Device->createTexture(textureDesc);

	nvrhi::BufferDesc bufferDesc;
	bufferDesc.byteSize = 256u;
	bufferDesc.debugName = "ObserverBuffer";
	Out.Buffer = Device->createBuffer(bufferDesc);

	nvrhi::BufferDesc uavDesc;
	uavDesc.byteSize = 256u;
	uavDesc.canHaveUAVs = true;
	uavDesc.debugName = "ObserverUavBuffer";
	Out.UavBuffer = Device->createBuffer(uavDesc);

	// One triangle for a BLAS build inside the bracket. Its buffers rest in AccelStructBuildInput.
	const float vertices[] = { -0.5f, -0.5f, 0.0f, 0.5f, -0.5f, 0.0f, 0.0f, 0.5f, 0.0f };
	const uint32_t indices[] = { 0u, 1u, 2u };
	auto makeInput = [&] (uint64_t Size, const char* Name)
	{
		nvrhi::BufferDesc desc;
		desc.byteSize = Size;
		desc.isAccelStructBuildInput = true;
		desc.debugName = Name;
		desc.initialState = nvrhi::ResourceStates::AccelStructBuildInput;
		desc.keepInitialState = true;
		return Device->createBuffer(desc);
	};
	Out.Vertices = makeInput(sizeof(vertices), "ObserverVertices");
	Out.Indices = makeInput(sizeof(indices), "ObserverIndices");
	if (!Out.Texture || !Out.Buffer || !Out.UavBuffer || !Out.Vertices || !Out.Indices)
	{
		return false;
	}
	nvrhi::rt::GeometryTriangles triangles;
	triangles.setVertexBuffer(Out.Vertices).setVertexFormat(nvrhi::Format::RGB32_FLOAT).setVertexStride(12u).setVertexCount(3u)
		.setIndexBuffer(Out.Indices).setIndexFormat(nvrhi::Format::R32_UINT).setIndexCount(3u);
	Out.Geometry.setTriangles(triangles).setFlags(nvrhi::rt::GeometryFlags::Opaque);
	nvrhi::rt::AccelStructDesc blasDesc;
	blasDesc.addBottomLevelGeometry(Out.Geometry).setBuildFlags(nvrhi::rt::AccelStructBuildFlags::PreferFastTrace).setDebugName("ObserverBlas");
	Out.Blas = Device->createAccelStruct(blasDesc);
	if (!Out.Blas)
	{
		return false;
	}

	nvrhi::CommandListHandle upload = Device->createCommandList();
	upload->open();
	upload->writeBuffer(Out.Vertices, vertices, sizeof(vertices));
	upload->writeBuffer(Out.Indices, indices, sizeof(indices));
	upload->close();
	ExecuteAndWait(Device, upload);
	return true;
}

// The known requests, recorded with automatic barriers off as the port's CBarrierBatch::Flush replays them
// (brief 2.6): beginTracking*State, then set*State, then one commit.
void RecordReplay (nvrhi::ICommandList* CommandList, SReplayResources& Resources)
{
	using EStates = nvrhi::ResourceStates;
	CommandList->setEnableAutomaticBarriers(false);

	// 1. A buffer transition, then a texture transition, in one commit.
	CommandList->beginTrackingBufferState(Resources.Buffer, EStates::CopyDest);
	CommandList->setBufferState(Resources.Buffer, EStates::ShaderResource);
	CommandList->beginTrackingTextureState(Resources.Texture, nvrhi::AllSubresources, EStates::ShaderResource);
	CommandList->setTextureState(Resources.Texture, nvrhi::AllSubresources, EStates::UnorderedAccess);
	CommandList->commitBarriers();

	// 2. UAV barriers: UnorderedAccess required again of the texture, and of a buffer already in it.
	CommandList->setTextureState(Resources.Texture, nvrhi::AllSubresources, EStates::UnorderedAccess);
	CommandList->beginTrackingBufferState(Resources.UavBuffer, EStates::UnorderedAccess);
	CommandList->setBufferState(Resources.UavBuffer, EStates::UnorderedAccess);
	CommandList->commitBarriers();

	// 3. The build bracket of W5 on a BLAS at its home: Write, commit, build, home (Write -> home), commit.
	// With automatic barriers off the build's own commits find nothing pending.
	CommandList->setAccelStructState(Resources.Blas, EStates::AccelStructWrite);
	CommandList->commitBarriers();
	CommandList->buildBottomLevelAccelStruct(Resources.Blas, &Resources.Geometry, 1u, Resources.Blas->getDesc().buildFlags);
	CommandList->setAccelStructState(Resources.Blas, EStates::AccelStructBuildBlas);
	CommandList->commitBarriers();

	// 4. A request for the state the buffer is already in: no barrier, so no call.
	CommandList->setBufferState(Resources.Buffer, EStates::ShaderResource);
	CommandList->commitBarriers();
}

// The replay leaves the texture in UnorderedAccess. A list moving it back from there is a state mismatch for
// the D3D12 debug layer unless the replay's own transition reached ResourceBarrier.
void ReturnTexture (nvrhi::IDevice* Device, nvrhi::ITexture* Texture)
{
	nvrhi::CommandListHandle commandList = Device->createCommandList();
	commandList->open();
	commandList->setEnableAutomaticBarriers(false);
	commandList->beginTrackingTextureState(Texture, nvrhi::AllSubresources, nvrhi::ResourceStates::UnorderedAccess);
	commandList->setTextureState(Texture, nvrhi::AllSubresources, nvrhi::ResourceStates::ShaderResource);
	commandList->commitBarriers();
	commandList->close();
	ExecuteAndWait(Device, commandList);
}

void TestBarrierObserver (nvrhi::IDevice* Observed, nvrhi::IDevice* Unobserved, CBarrierRecorder& Recorder, CReport& Report)
{
	SReplayResources resources;
	if (!CreateReplayResources(Observed, resources))
	{
		Report.Check(false, "barrier observer (check 9): replay resources created");
		return;
	}
	ID3D12Resource* texture = NativeResource(resources.Texture);
	ID3D12Resource* buffer = NativeResource(resources.Buffer);
	ID3D12Resource* uavBuffer = NativeResource(resources.UavBuffer);
	ID3D12Resource* blas = NativeResource(resources.Blas);
	const std::vector<SResourceName> names = {
		{ texture, "ObserverTexture" }, { buffer, "ObserverBuffer" }, { uavBuffer, "ObserverUavBuffer" }, { blas, "ObserverBlas" },
	};

	nvrhi::CommandListHandle commandList = Observed->createCommandList();
	commandList->open();
	Recorder.Calls.clear();
	Recorder.bArmed = true;
	RecordReplay(commandList, resources);
	commandList->close();
	Recorder.bArmed = false;
	ExecuteAndWait(Observed, commandList);
	ReturnTexture(Observed, resources.Texture);

	// What d3d12-state-tracking.cpp:216-290 writes for the requests: per commit one call, texture barriers
	// before buffer barriers; equal legacy states with UnorderedAccess after them become a UAV barrier
	// (:255-260, :285); a structure's Write and its Write -> home become UAV barriers (:282-283); close()
	// adds nothing, since no resource of the list keeps an initial state away from home.
	std::vector<SBarrierCall> expected(4u);
	expected[0].Barriers = { Transition(texture, kShaderResourceStates, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
		Transition(buffer, D3D12_RESOURCE_STATE_COPY_DEST, kShaderResourceStates) };
	expected[1].Barriers = { Uav(texture), Uav(uavBuffer) };
	expected[2].Barriers = { Uav(blas) };
	expected[3].Barriers = { Uav(blas) };
	Report.Info("barrier observer (check 9): the replay produced %s", Describe(Recorder.Calls, names).c_str());
	Report.Check(Recorder.Calls == expected, "barrier observer (check 9): the replay of a texture transition, a buffer transition, "
		"UAV barriers and a BLAS build bracket reports exactly the %zu expected ResourceBarrier calls (%zu observed)",
		expected.size(), Recorder.Calls.size());

	// Comparator control: the comparison is not trivially true, an expectation with one wrong state fails it.
	std::vector<SBarrierCall> wrong = expected;
	wrong[0].Barriers[0].After = D3D12_RESOURCE_STATE_COPY_DEST;
	Report.Check(Recorder.Calls != wrong, "barrier observer (check 9) comparator control: an expectation with the texture "
		"transition's after state changed to COPY_DEST does not match the observed calls");

	// The same replay on a device created without an observer still records its barriers: otherwise the debug
	// layer reports the return list's transition of the texture from a state it is not in (shown once by hand,
	// GpuChecks.md). That device cannot reach the recorder at all, so this half is a no-harm check.
	SReplayResources plain;
	if (!CreateReplayResources(Unobserved, plain))
	{
		Report.Check(false, "barrier observer (check 9): replay resources created on the device without an observer");
		return;
	}
	const size_t callsBefore = Recorder.Calls.size();
	const uint32_t disarmedBefore = Recorder.CallsWhileDisarmed;
	const uint32_t errorsBefore = GetMessageCallback().Errors;
	nvrhi::CommandListHandle plainList = Unobserved->createCommandList();
	plainList->open();
	RecordReplay(plainList, plain);
	plainList->close();
	ExecuteAndWait(Unobserved, plainList);
	ReturnTexture(Unobserved, plain.Texture);
	Report.Check(Recorder.Calls.size() == callsBefore && Recorder.CallsWhileDisarmed == disarmedBefore && GetMessageCallback().Errors == errorsBefore,
		"barrier observer (check 9): without an observer the same replay still reaches ResourceBarrier: the debug layer accepts "
		"the texture's return (%u errors)", GetMessageCallback().Errors - errorsBefore);
}

// With enhanced barriers nvrhi records ID3D12GraphicsCommandList7::Barrier instead, and the observer, which
// sees legacy ResourceBarrier calls only, must stay silent: the replay that yields 4 calls in the legacy pass
// yields none here.
void TestObserverSilentWithEnhancedBarriers (ID3D12Device* Native, ID3D12CommandQueue* Queue, bool bValidation, CReport& Report)
{
	CBarrierRecorder recorder;
	nvrhi::d3d12::DeviceDesc desc;
	desc.errorCB = &GetMessageCallback();
	desc.pDevice = Native;
	desc.pGraphicsCommandQueue = Queue;
	desc.enableEnhancedBarriers = true;
	desc.barrierObserver = &CBarrierRecorder::Observe;
	desc.barrierObserverContext = &recorder;
	nvrhi::DeviceHandle observed = Native && Queue ? nvrhi::d3d12::createDevice(desc) : nullptr;
	if (observed && bValidation)
	{
		observed = nvrhi::validation::createValidationLayer(observed);
	}
	SReplayResources resources;
	if (!observed || !observed->queryFeatureSupport(nvrhi::Feature::EnhancedBarriers) || !CreateReplayResources(observed, resources))
	{
		Report.Check(false, "barrier observer (check 9): a second nvrhi device with enhanced barriers and the observer, and its replay resources");
		return;
	}
	// No return list here: a list of barriers alone draws a debug-layer warning under enhanced barriers.
	nvrhi::CommandListHandle commandList = observed->createCommandList();
	commandList->open();
	recorder.bArmed = true;
	RecordReplay(commandList, resources);
	commandList->close();
	recorder.bArmed = false;
	ExecuteAndWait(observed, commandList);
	observed->waitForIdle();
	Report.Check(recorder.Calls.empty() && recorder.CallsWhileDisarmed == 0u,
		"barrier observer (check 9): with enhanced barriers the same replay never calls the observer (%zu calls, %u more outside the replay)",
		recorder.Calls.size(), recorder.CallsWhileDisarmed);
}

// ---- Check 8: setPermanentBufferState -----------------------------------------------------------

void TestPermanentBufferState (nvrhi::IDevice* Device, CBarrierRecorder& Recorder, CReport& Report)
{
	// Two buffers that keep their initial state CopyDest: one becomes permanently ShaderResource, the other
	// only moves there, so close() must move it back home. That move shows the observer sees close().
	auto makeBuffer = [&] (const char* Name)
	{
		nvrhi::BufferDesc desc;
		desc.byteSize = 256u;
		desc.debugName = Name;
		desc.initialState = nvrhi::ResourceStates::CopyDest;
		desc.keepInitialState = true;
		return Device->createBuffer(desc);
	};
	nvrhi::BufferHandle permanent = makeBuffer("PermanentBuffer");
	nvrhi::BufferHandle control = makeBuffer("KeepInitialStateBuffer");
	ID3D12Resource* nativePermanent = NativeResource(permanent);
	ID3D12Resource* nativeControl = NativeResource(control);
	if (!nativePermanent || !nativeControl)
	{
		Report.Check(false, "setPermanentBufferState (check 8): buffers created");
		return;
	}
	const std::vector<SResourceName> names = { { nativePermanent, "PermanentBuffer" }, { nativeControl, "KeepInitialStateBuffer" } };

	nvrhi::CommandListHandle commandList = Device->createCommandList();
	commandList->open();
	Recorder.Calls.clear();
	Recorder.bArmed = true;
	commandList->setPermanentBufferState(permanent, nvrhi::ResourceStates::ShaderResource);
	commandList->setBufferState(control, nvrhi::ResourceStates::ShaderResource);
	commandList->commitBarriers();
	const std::vector<SBarrierCall> beforeClose = Recorder.Calls;
	Recorder.Calls.clear();
	commandList->close();
	Recorder.bArmed = false;
	const std::vector<SBarrierCall> atClose = Recorder.Calls;
	ExecuteAndWait(Device, commandList);

	uint32_t permanentAtClose = 0u, controlHome = 0u, otherAtClose = 0u;
	for (const SBarrierCall& call : atClose)
	{
		for (const SObservedBarrier& barrier : call.Barriers)
		{
			if (barrier.Resource == nativePermanent)
			{
				++permanentAtClose;
			}
			else if (barrier == Transition(nativeControl, kShaderResourceStates, D3D12_RESOURCE_STATE_COPY_DEST))
			{
				++controlHome;
			}
			else
			{
				++otherAtClose;
			}
		}
	}
	SBarrierCall expectedCommit;
	expectedCommit.Barriers = { Transition(nativePermanent, D3D12_RESOURCE_STATE_COPY_DEST, kShaderResourceStates),
		Transition(nativeControl, D3D12_RESOURCE_STATE_COPY_DEST, kShaderResourceStates) };
	Report.Info("setPermanentBufferState (check 8): the commit produced %s; close() produced %s",
		Describe(beforeClose, names).c_str(), Describe(atClose, names).c_str());
	Report.Check(beforeClose.size() == 1u && beforeClose[0] == expectedCommit,
		"setPermanentBufferState (check 8): the commit moves both buffers from CopyDest to ShaderResource");
	Report.Check(permanentAtClose == 0u && otherAtClose == 0u,
		"setPermanentBufferState (check 8): close() leaves the buffer made permanent in this list where it is (%u barriers on it at close)",
		permanentAtClose);
	Report.Check(controlHome == 1u,
		"setPermanentBufferState (check 8) control: close() moves the buffer that only keeps its initial state back home (%u such barriers)",
		controlHome);
}

// ---- UTF-8 debug names -------------------------------------------------------------------------

bool ReadDebugName (ID3D12Object* Object, std::wstring& OutName)
{
	UINT size = 0u;
	if (!Object || FAILED(Object->GetPrivateData(kDebugObjectNameW, &size, nullptr)) || size < sizeof(wchar_t))
	{
		return false;
	}
	std::vector<wchar_t> text(size / sizeof(wchar_t) + 1u, L'\0');
	if (FAILED(Object->GetPrivateData(kDebugObjectNameW, &size, text.data())))
	{
		return false;
	}
	OutName.assign(text.data());
	return true;
}

std::string HexUtf16 (const std::wstring& Text)
{
	std::string hex;
	char unit[8];
	for (const wchar_t character : Text)
	{
		std::snprintf(unit, sizeof(unit), hex.empty() ? "%04X" : " %04X", unsigned(character));
		hex += unit;
	}
	return hex;
}

// Reads Object's debug name and compares it with Expected; ByteWidened is what widening the UTF-8 bytes one by
// one would have produced, named in the message when the name read back is exactly that.
bool CheckDebugName (nvrhi::IResource* Resource, const std::wstring& Expected, const std::wstring& ByteWidened, const char* What, CReport& Report)
{
	ID3D12Resource* native = NativeResource(Resource);
	std::wstring name;
	if (!ReadDebugName(native, name))
	{
		return Report.Check(false, "UTF-8 debug names: %s: no debug name on the native object", What);
	}
	const bool bExact = name == Expected;
	if (!bExact)
	{
		Report.Info("UTF-8 debug names: %s reads back as %s%s; expected %s", What, HexUtf16(name).c_str(),
			name == ByteWidened ? " (the UTF-8 bytes widened one by one)" : "", HexUtf16(Expected).c_str());
	}
	return Report.Check(bExact, "UTF-8 debug names: %s: the native object's name is the UTF-16 of its UTF-8 debugName (%zu UTF-16 units)",
		What, name.size());
}

void TestUtf8DebugNames (nvrhi::IDevice* Device, CReport& Report)
{
	const std::wstring expected = kUtf16Name;
	const std::string utf8 = kUtf8Name;
	const std::wstring widened(utf8.begin(), utf8.end());   // what the unpatched backend did with the bytes
	Report.Check(widened != expected && expected.size() == 12u,
		"UTF-8 debug names control: the name is not ASCII, so widening its bytes one by one would not give its UTF-16");

	nvrhi::BufferDesc bufferDesc;
	bufferDesc.byteSize = 256u;
	bufferDesc.debugName = utf8;
	nvrhi::BufferHandle buffer = Device->createBuffer(bufferDesc);
	CheckDebugName(buffer, expected, widened, "buffer", Report);

	nvrhi::TextureDesc textureDesc;
	textureDesc.setWidth(64u).setHeight(64u).setFormat(nvrhi::Format::RGBA8_UNORM)
		.setInitialState(nvrhi::ResourceStates::ShaderResource).setDebugName(utf8);
	nvrhi::TextureHandle texture = Device->createTexture(textureDesc);
	CheckDebugName(texture, expected, widened, "texture", Report);

	// The sampler-feedback texture is named after its paired texture, behind a prefix.
	if (!Device->queryFeatureSupport(nvrhi::Feature::SamplerFeedback))
	{
		Report.Info("UTF-8 debug names: sampler feedback unsupported, its texture name not checked");
		return;
	}
	nvrhi::SamplerFeedbackTextureDesc feedbackDesc;
	feedbackDesc.samplerFeedbackFormat = nvrhi::SamplerFeedbackFormat::MinMipOpaque;
	feedbackDesc.samplerFeedbackMipRegionX = 4u;
	feedbackDesc.samplerFeedbackMipRegionY = 4u;
	feedbackDesc.samplerFeedbackMipRegionZ = 1u;
	feedbackDesc.initialState = nvrhi::ResourceStates::UnorderedAccess;
	nvrhi::SamplerFeedbackTextureHandle feedback = Device->createSamplerFeedbackTexture(texture, feedbackDesc);
	const std::wstring prefix = L"Sampler Feedback Texture: ";
	CheckDebugName(feedback, prefix + expected, prefix + widened, "sampler-feedback texture", Report);
}
}

void RunPatchChecks (nvrhi::IDevice* Device, const std::filesystem::path& ShaderDir, bool bValidation, CReport& Report)
{
	// The observer is set when an nvrhi device is created: a second nvrhi device over the same D3D12 device
	// and queue carries it, and Device, without one, runs the replay for the unset case.
	ID3D12Device* native = static_cast<ID3D12Device*>(Device->getNativeObject(nvrhi::ObjectTypes::D3D12_Device));
	ID3D12CommandQueue* queue = static_cast<ID3D12CommandQueue*>(Device->getNativeQueue(nvrhi::ObjectTypes::D3D12_CommandQueue, nvrhi::CommandQueue::Graphics));
	if (Device->queryFeatureSupport(nvrhi::Feature::EnhancedBarriers))
	{
		TestObserverSilentWithEnhancedBarriers(native, queue, bValidation, Report);
		Report.Info("nvrhi patch checks: the others run in the legacy-barrier pass, as the port keeps enhanced barriers off (Q1)");
		return;
	}
	TestCompaction(Device, ShaderDir, Report);
	TestUtf8DebugNames(Device, Report);

	CBarrierRecorder recorder;
	nvrhi::d3d12::DeviceDesc desc;
	desc.errorCB = &GetMessageCallback();
	desc.pDevice = native;
	desc.pGraphicsCommandQueue = queue;
	desc.enableEnhancedBarriers = false;
	desc.barrierObserver = &CBarrierRecorder::Observe;
	desc.barrierObserverContext = &recorder;
	nvrhi::DeviceHandle observed = native && queue ? nvrhi::d3d12::createDevice(desc) : nullptr;
	if (!observed)
	{
		Report.Check(false, "nvrhi patch checks: a second nvrhi device with the barrier observer over the same D3D12 device");
		return;
	}
	if (bValidation)
	{
		observed = nvrhi::validation::createValidationLayer(observed);
	}
	TestBarrierObserver(observed, Device, recorder, Report);
	TestPermanentBufferState(observed, recorder, Report);
	observed->waitForIdle();
	observed = nullptr;

	// Last, as the controls make deliberate misuses: should a refusal regress, the misuse reaches D3D12, which
	// can end the process (a wild postbuild address did, before validation's range check was fixed).
	TestCompactionControls(Device, Report);
	TestGbvCoverage(Device, ShaderDir, Report);
	TestCommandListResults(Device, Report);
	TestRayTracingPipelineRelease(Device, ShaderDir, Report);
}
}
