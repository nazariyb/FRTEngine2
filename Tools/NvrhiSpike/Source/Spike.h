// The nvrhi feasibility spike (Premake/Projects/nvrhi-spike.lua says what it checks).
#pragma once

#include <nvrhi/nvrhi.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>


namespace spike
{
enum class EBackend
{
	D3D12,
	Vulkan,
};

const char* BackendName (EBackend Backend);


// Collects nvrhi's messages, the validation layer's and the API debug layer's: an error fails the run.
class CMessageCallback final : public nvrhi::IMessageCallback
{
public:
	virtual void message (nvrhi::MessageSeverity Severity, const char* Text) override;

	uint32_t Errors = 0;
	uint32_t Warnings = 0;
};


CMessageCallback& GetMessageCallback ();


// Pass/fail bookkeeping, printed as it goes.
class CReport
{
public:
	bool Check (bool bCondition, const char* Format, ...);
	void Info (const char* Format, ...);

	int Passed = 0;
	int Failed = 0;
};


// A shader binary compiled at run time by the vendored DXC: DXIL for D3D12, SPIR-V (with nvrhi's
// register shifts and the resource heap at set 1, binding 0) for Vulkan.
struct SShaderSource
{
	const wchar_t* File;         // under the Shaders directory
	const wchar_t* EntryPoint;   // empty for a library
	const wchar_t* Profile;
	std::vector<std::wstring> Defines;
};


bool CompileShader (
	EBackend Backend,
	const std::filesystem::path& ShaderDir,
	const SShaderSource& Source,
	std::vector<uint8_t>& OutBinary,
	std::string& OutErrors);


struct STestOptions
{
	EBackend Backend = EBackend::D3D12;
	nvrhi::IDevice* Device = nullptr;
	std::filesystem::path ShaderDir;
	bool bSerVariant = false;   // the device supports SM 6.9 HitObject: test the lib_6_9 variant too
};


// What the backend-independent tests leave for the backend-specific ones.
struct STestScene
{
	nvrhi::BindingLayoutHandle GlobalLayout;     // the engine's root layout: b0 push, b1/b2 volatile CBs, t0 TLAS
	nvrhi::BindingLayoutHandle BindlessLayout;   // ResourceDescriptorHeap
	nvrhi::DescriptorTableHandle Table;
	nvrhi::BindingSetHandle GlobalSet;
	nvrhi::BufferHandle FrameConstants;
	nvrhi::BufferHandle PassConstants;
	nvrhi::ComputePipelineHandle BindlessPipeline;
	nvrhi::BufferHandle Input;   // 256 floats, i * 0.25
	nvrhi::rt::AccelStructHandle Blas;
	nvrhi::rt::AccelStructHandle Tlas;
};


// Runs the backend-independent checks; fills Scene for the interop checks that follow.
void RunCommonTests (const STestOptions& Options, CReport& Report, STestScene& Scene);

// The bindless compute dispatch the interop checks reuse: Input -> Output (a structured float UAV
// written into table slot OutputSlot), checked by reading Output back.
bool RunBindlessDispatch (
	nvrhi::IDevice* Device,
	STestScene& Scene,
	nvrhi::IBuffer* Output,
	uint32_t OutputSlot,
	CReport& Report,
	const char* What);

// Copies a buffer to a CPU-readable one and returns its bytes.
std::vector<uint8_t> ReadBack (nvrhi::IDevice* Device, nvrhi::IBuffer* Buffer, uint64_t ByteSize);

// Backends: each creates its device, runs the common tests and its own, and returns false when the
// device could not be created at all.
bool RunD3D12 (
	const std::filesystem::path& ShaderDir,
	bool bDebugLayer,
	bool bValidation,
	bool bEnhancedBarriers,
	CReport& Report);
bool RunVulkan (const std::filesystem::path& ShaderDir, bool bValidation, CReport& Report);

// The checks of nvrhi's FRT: patches, on a D3D12 device (PatchChecks.cpp).
void RunPatchChecks (nvrhi::IDevice* Device, const std::filesystem::path& ShaderDir, bool bValidation, CReport& Report);
}
