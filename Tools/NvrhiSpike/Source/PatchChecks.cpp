// The GPU checks of nvrhi's FRT: patches (ThirdParty/nvrhi/VERSION.txt lists them), from wave 0 of the
// nvrhi port (lane W0c; the results are in Local/Design/RHI/Port/GpuChecks.md):
// - setPermanentBufferState marks its transition permanent, so close() no longer moves the buffer home: nvrhi's
//   tracker still holds the buffer in its permanent state after close();
// - debug names reach D3D12 as UTF-16 converted from UTF-8, not widened byte by byte;
// - BLAS compaction without RTXMU, against the engine's native build, and the misuses it refuses
//   (CompactionCheck.cpp);
// - with FRT_GBV=1, which wrong resource states GPU-based validation reports (GbvCheck.cpp, risk R21).
// Later waves added the checks of their patches: the command list HRESULTs (CommandListResultCheck.cpp, W2) and the
// release of a ray-tracing pipeline nvrhi fails to create (RayTracingPipelineCheck.cpp, W7).
// They run in the D3D12 legacy-barrier pass: the port keeps enhanced barriers off (decision Q1).
#include "PatchChecks.h"

#include <windows.h>
#include <d3d12.h>

#include <nvrhi/d3d12.h>

#include <cstdio>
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
constexpr wchar_t kUtf16Name[] = {
	0x0422, 0x0435, 0x0441, 0x0442, 0x0020, 0x00FC, 0x00E9, 0x0020, 0x2713, 0x0020, 0xD83D, 0xDE00, 0
};

ID3D12Resource* NativeResource (nvrhi::IResource* Resource)
{
	return Resource
		? static_cast<ID3D12Resource*>(Resource->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource))
		: nullptr;
}

void ExecuteAndWait (nvrhi::IDevice* Device, nvrhi::ICommandList* CommandList)
{
	Device->executeCommandList(CommandList);
	Device->waitForIdle();
	Device->runGarbageCollection();
}

// ---- Check 8: setPermanentBufferState -----------------------------------------------------------

// The state nvrhi's tracker of CommandList holds for Buffer, read through the list's D3D12 object: the D3D12 backend's
// list itself (getNativeObject(Nvrhi_D3D12_CommandList), d3d12-commandlist.cpp:82-83), which the validation layer's
// wrapper forwards (validation-commandlist.cpp:131-134), as the wrapper's own getBufferState refuses a closed list
// (1156-1162). The backend's list keeps its tracker after close() until the list executes, whose commandListSubmitted
// clears it (state-tracking.cpp:404; d3d12-commandlist.cpp:397). Unknown for a buffer the list does not track.
nvrhi::ResourceStates GetTrackedBufferState (nvrhi::ICommandList* CommandList, nvrhi::IBuffer* Buffer)
{
	nvrhi::d3d12::ICommandList* const tracker =
		CommandList->getNativeObject(nvrhi::ObjectTypes::Nvrhi_D3D12_CommandList);
	return tracker ? tracker->getBufferState(Buffer) : nvrhi::ResourceStates::Unknown;
}

void TestPermanentBufferState (nvrhi::IDevice* Device, CReport& Report)
{
	// Two buffers that keep their initial state CopyDest: one becomes permanently ShaderResource, the other only moves
	// there. close() requires every such buffer's initial state again (keepBufferInitialStates,
	// state-tracking.cpp:338-350), which moves the other one back home, showing that it ran, and must leave the
	// permanent one where it is: the patch's line marks its transition permanent (state-tracking.cpp:133-134).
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
	if (!permanent || !control)
	{
		Report.Check(false, "setPermanentBufferState (check 8): buffers created");
		return;
	}

	// The tracker is read after the commit and after close(), before the list executes.
	nvrhi::CommandListHandle commandList = Device->createCommandList();
	commandList->open();
	commandList->setPermanentBufferState(permanent, nvrhi::ResourceStates::ShaderResource);
	commandList->setBufferState(control, nvrhi::ResourceStates::ShaderResource);
	commandList->commitBarriers();
	const nvrhi::ResourceStates permanentBeforeClose = GetTrackedBufferState(commandList, permanent);
	const nvrhi::ResourceStates controlBeforeClose = GetTrackedBufferState(commandList, control);
	commandList->close();
	const nvrhi::ResourceStates permanentAfterClose = GetTrackedBufferState(commandList, permanent);
	const nvrhi::ResourceStates controlAfterClose = GetTrackedBufferState(commandList, control);
	ExecuteAndWait(Device, commandList);

	using EStates = nvrhi::ResourceStates;
	Report.Info(
		"setPermanentBufferState (check 8): nvrhi's tracker holds PermanentBuffer in 0x%X and "
		"KeepInitialStateBuffer in 0x%X after the commit, in 0x%X and 0x%X after close()",
		unsigned(permanentBeforeClose), unsigned(controlBeforeClose), unsigned(permanentAfterClose),
		unsigned(controlAfterClose));
	Report.Check(
		permanentBeforeClose == EStates::ShaderResource && controlBeforeClose == EStates::ShaderResource,
		"setPermanentBufferState (check 8): the commit moves both buffers from CopyDest to ShaderResource");
	Report.Check(
		controlAfterClose == EStates::CopyDest,
		"setPermanentBufferState (check 8) control: close() moves the buffer that only keeps its initial state "
		"back home (0x%X after close)",
		unsigned(controlAfterClose));
	Report.Check(
		permanentAfterClose == EStates::ShaderResource,
		"setPermanentBufferState (check 8): close() leaves the buffer made permanent in this list where it is "
		"(0x%X after close)",
		unsigned(permanentAfterClose));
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
bool CheckDebugName (
	nvrhi::IResource* Resource,
	const std::wstring& Expected,
	const std::wstring& ByteWidened,
	const char* What,
	CReport& Report)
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
		Report.Info(
			"UTF-8 debug names: %s reads back as %s%s; expected %s", What, HexUtf16(name).c_str(),
			name == ByteWidened ? " (the UTF-8 bytes widened one by one)" : "", HexUtf16(Expected).c_str());
	}
	return Report.Check(
		bExact,
		"UTF-8 debug names: %s: the native object's name is the UTF-16 of its UTF-8 debugName (%zu UTF-16 units)", What,
		name.size());
}

void TestUtf8DebugNames (nvrhi::IDevice* Device, CReport& Report)
{
	const std::wstring expected = kUtf16Name;
	const std::string utf8 = kUtf8Name;
	const std::wstring widened(utf8.begin(), utf8.end());   // what the unpatched backend did with the bytes
	Report.Check(
		widened != expected && expected.size() == 12u,
		"UTF-8 debug names control: the name is not ASCII, so widening its bytes one by one would not give its UTF-16");

	nvrhi::BufferDesc bufferDesc;
	bufferDesc.byteSize = 256u;
	bufferDesc.debugName = utf8;
	nvrhi::BufferHandle buffer = Device->createBuffer(bufferDesc);
	CheckDebugName(buffer, expected, widened, "buffer", Report);

	nvrhi::TextureDesc textureDesc;
	textureDesc.setWidth(64u)
		.setHeight(64u)
		.setFormat(nvrhi::Format::RGBA8_UNORM)
		.setInitialState(nvrhi::ResourceStates::ShaderResource)
		.setDebugName(utf8);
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


void RunPatchChecks (
	nvrhi::IDevice* Device,
	const std::filesystem::path& ShaderDir,
	bool /*bValidation*/,
	CReport& Report)
{
	if (Device->queryFeatureSupport(nvrhi::Feature::EnhancedBarriers))
	{
		Report.Info(
			"nvrhi patch checks: they run in the legacy-barrier pass, as the port keeps enhanced barriers off "
			"(Q1)");
		return;
	}
	TestCompaction(Device, ShaderDir, Report);
	TestUtf8DebugNames(Device, Report);
	TestPermanentBufferState(Device, Report);

	// Last, as the controls make deliberate misuses: should a refusal regress, the misuse reaches D3D12, which
	// can end the process (a wild postbuild address did, before validation's range check was fixed).
	TestCompactionControls(Device, Report);
	TestGbvCoverage(Device, ShaderDir, Report);
	TestCommandListResults(Device, Report);
	TestRayTracingPipelineRelease(Device, ShaderDir, Report);
}
}
