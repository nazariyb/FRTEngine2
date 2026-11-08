// Shared by the checks of nvrhi's FRT: patches (PatchChecks.cpp, CompactionCheck.cpp, GbvCheck.cpp,
// CommandListResultCheck.cpp).
#pragma once

#include "Spike.h"

namespace spike
{
// BLAS layout and compaction, built natively and through nvrhi, compared on the GPU (CompactionCheck.cpp).
void TestCompaction (nvrhi::IDevice* Device, const std::filesystem::path& ShaderDir, CReport& Report);

// The misuses of the compaction patch that validation, or the D3D12 backend without it, refuses: each must be
// reported with exactly one error, on devices of their own whose messages the check counts (CompactionCheck.cpp).
void TestCompactionControls (nvrhi::IDevice* Device, CReport& Report);

// With FRT_GBV=1: which wrong resource states GPU-based validation reports, a texture's and a buffer's
// (GbvCheck.cpp).
void TestGbvCoverage (nvrhi::IDevice* Device, const std::filesystem::path& ShaderDir, CReport& Report);

// The command list HRESULTs nvrhi reports (W2 checkpoint 0): a failed Close and a failed Reset of a pooled allocator and
// list, provoked natively, each reported as one error naming the call, on devices of their own (CommandListResultCheck.cpp).
void TestCommandListResults (nvrhi::IDevice* Device, CReport& Report);
}
