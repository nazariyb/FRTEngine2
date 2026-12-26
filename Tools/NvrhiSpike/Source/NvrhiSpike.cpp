// NvrhiSpike [--backend=d3d12|vulkan|all] [--no-debug-layer] [--no-validation] [--shaders=<dir>]
//
// Runs the spike's GPU checks (Premake/Projects/nvrhi-spike.lua): D3D12 with enhanced barriers,
// D3D12 with legacy barriers, then Vulkan. Exit code 0 when every check passed and nothing - nvrhi,
// its validation layer, the D3D12 debug layer or the Vulkan debug messenger - reported an error.
#include "Spike.h"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

// The Agility SDK runtime beside the executable, as every engine host (Engine/HostEntry.h).
extern "C"
{
	__declspec(dllexport) extern const unsigned int D3D12SDKVersion = 619u;
}
extern "C"
{
	__declspec(dllexport) extern const char* D3D12SDKPath = ".\\D3D12\\";
}


namespace spike
{
const char* BackendName (EBackend Backend)
{
	return Backend == EBackend::D3D12 ? "D3D12" : "Vulkan";
}

void CMessageCallback::message (nvrhi::MessageSeverity Severity, const char* Text)
{
	switch (Severity)
	{
		case nvrhi::MessageSeverity::Error:
		case nvrhi::MessageSeverity::Fatal:
			++Errors;
			std::printf("    [error] %s\n", Text);
			break;
		case nvrhi::MessageSeverity::Warning:
			++Warnings;
			std::printf("    [warning] %s\n", Text);
			break;
		default: break;
	}
}

CMessageCallback& GetMessageCallback ()
{
	static CMessageCallback callback;
	return callback;
}

bool CReport::Check (bool bCondition, const char* Format, ...)
{
	char text[1024];
	va_list args;
	va_start(args, Format);
	std::vsnprintf(text, sizeof(text), Format, args);
	va_end(args);
	std::printf("  %s %s\n", bCondition ? "PASS" : "FAIL", text);
	(bCondition ? Passed : Failed) += 1;
	return bCondition;
}

void CReport::Info (const char* Format, ...)
{
	char text[1024];
	va_list args;
	va_start(args, Format);
	std::vsnprintf(text, sizeof(text), Format, args);
	va_end(args);
	std::printf("  .... %s\n", text);
}
}


int main (int Argc, char** Argv)
{
	using namespace spike;
	std::setvbuf(stdout, nullptr, _IONBF, 0);   // a crash keeps everything printed before it
	std::string backend = "all";
	bool bDebugLayer = true;
	bool bValidation = true;
	wchar_t exePath[MAX_PATH] = {};
	GetModuleFileNameW(nullptr, exePath, MAX_PATH);
	std::filesystem::path shaderDir = std::filesystem::path(exePath).parent_path() / "../../Tools/NvrhiSpike/Shaders";
	for (int i = 1; i < Argc; ++i)
	{
		const std::string arg = Argv[i];
		if (arg.rfind("--backend=", 0) == 0)
		{
			backend = arg.substr(10);
		}
		else if (arg == "--no-debug-layer")
		{
			bDebugLayer = false;
		}
		else if (arg == "--no-validation")
		{
			bValidation = false;
		}
		else if (arg.rfind("--shaders=", 0) == 0)
		{
			shaderDir = arg.substr(10);
		}
		else
		{
			std::printf("unknown argument %s\n", arg.c_str());
			return 2;
		}
	}
	shaderDir = std::filesystem::weakly_canonical(shaderDir);

	CReport report;
	auto runChecked = [&] (const char* Title, auto&& Run)
	{
		std::printf("== %s\n", Title);
		const uint32_t errorsBefore = GetMessageCallback().Errors;
		const bool bRan = Run();
		report.Check(bRan, "%s: device created and checks ran", Title);
		report.Check(
			GetMessageCallback().Errors == errorsBefore,
			"%s: no errors from nvrhi, its validation layer or the API's debug layer (%u)", Title,
			GetMessageCallback().Errors - errorsBefore);
	};
	if (backend == "all" || backend == "d3d12")
	{
		runChecked(
			"D3D12, enhanced barriers", [&] { return RunD3D12(shaderDir, bDebugLayer, bValidation, true, report); });
		runChecked(
			"D3D12, legacy barriers", [&] { return RunD3D12(shaderDir, bDebugLayer, bValidation, false, report); });
	}
	if (backend == "all" || backend == "vulkan")
	{
		runChecked("Vulkan", [&] { return RunVulkan(shaderDir, bValidation, report); });
	}
	std::printf(
		"\n%d passed, %d failed; %u errors and %u warnings reported\n", report.Passed, report.Failed,
		GetMessageCallback().Errors, GetMessageCallback().Warnings);
	return report.Failed == 0 ? 0 : 1;
}
