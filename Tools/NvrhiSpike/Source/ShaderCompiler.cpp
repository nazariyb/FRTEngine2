#include "Spike.h"

#include <windows.h>
#include <wrl/client.h>
#include <dxcapi.h>

#include <fstream>
#include <sstream>

using Microsoft::WRL::ComPtr;


namespace spike
{
bool CompileShader (
	EBackend Backend,
	const std::filesystem::path& ShaderDir,
	const SShaderSource& Source,
	std::vector<uint8_t>& OutBinary,
	std::string& OutErrors)
{
	static ComPtr<IDxcUtils> utils;
	static ComPtr<IDxcCompiler3> compiler;
	static ComPtr<IDxcIncludeHandler> includeHandler;
	if (!compiler)
	{
		if (FAILED(DxcCreateInstance(CLSID_DxcUtils, IID_PPV_ARGS(&utils)))
			|| FAILED(DxcCreateInstance(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)))
			|| FAILED(utils->CreateDefaultIncludeHandler(&includeHandler)))
		{
			OutErrors = "DXC could not be created";
			return false;
		}
	}

	const std::filesystem::path path = ShaderDir / Source.File;
	std::ifstream file(path, std::ios::binary);
	if (!file)
	{
		OutErrors = "cannot open " + path.string();
		return false;
	}
	std::stringstream text;
	text << file.rdbuf();
	const std::string bytes = text.str();

	// The engine's fixed arguments (Core/Source/Graphics/Render/RHI/ShaderCompiler.cpp).
	std::vector<std::wstring> args = {
		path.wstring(), L"-HV", L"2021", L"-Zpc", L"-O3", L"-I", ShaderDir.wstring(), L"-T", Source.Profile
	};
	if (Source.EntryPoint && *Source.EntryPoint)
	{
		args.insert(args.end(), { L"-E", Source.EntryPoint });
	}
	for (const std::wstring& define : Source.Defines)
	{
		args.insert(args.end(), { L"-D", define });
	}
	if (Backend == EBackend::Vulkan)
	{
		// nvrhi's Vulkan binding offsets (VulkanBindingOffsets) per register class, in every space;
		// ResourceDescriptorHeap at set 1 (the bindless layout is the pipeline's second layout).
		args.insert(
			args.end(),
			{
				L"-spirv", L"-fspv-target-env=vulkan1.3",
				L"-fvk-t-shift", L"0", L"all", L"-fvk-s-shift", L"128", L"all",
				L"-fvk-b-shift", L"256", L"all", L"-fvk-u-shift", L"384", L"all",
				L"-fvk-bind-resource-heap", L"0", L"1", L"-D", L"SPIRV"
			});
	}
	std::vector<LPCWSTR> argPointers;
	for (const std::wstring& arg : args)
	{
		argPointers.push_back(arg.c_str());
	}

	DxcBuffer buffer = { bytes.data(), bytes.size(), DXC_CP_UTF8 };
	ComPtr<IDxcResult> result;
	if (FAILED(compiler->Compile(
		&buffer, argPointers.data(), static_cast<UINT32>(argPointers.size()), includeHandler.Get(),
		IID_PPV_ARGS(&result))))
	{
		OutErrors = "DXC Compile call failed";
		return false;
	}
	ComPtr<IDxcBlobUtf8> errors;
	result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), nullptr);
	if (errors && errors->GetStringLength() > 0)
	{
		OutErrors = errors->GetStringPointer();
	}
	HRESULT status = E_FAIL;
	result->GetStatus(&status);
	if (FAILED(status))
	{
		return false;
	}
	ComPtr<IDxcBlob> object;
	result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&object), nullptr);
	if (!object)
	{
		return false;
	}
	const uint8_t* data = static_cast<const uint8_t*>(object->GetBufferPointer());
	OutBinary.assign(data, data + object->GetBufferSize());
	return true;
}
}
