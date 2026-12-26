// Port checks 3 and 4 (Port-Brief.md 4.1 W0c, R23 and R35): writeTexture against today's footprint upload, and the row
// pitch of nvrhi's staging textures against GetCopyableFootprints'.
#include "PortChecks.h"

#include <algorithm>
#include <cstdio>
#include <cstring>


namespace spike
{
namespace
{
uint32 MipCountOf (uint32 Width, uint32 Height)
{
	uint32 count = 1u;
	while ((std::max)(Width, Height) >> count)
	{
		++count;
	}
	return count;
}

uint32 MipSize (uint32 Size, uint32 Mip)
{
	return (std::max)(Size >> Mip, 1u);
}
}


// Check 3 (R23). The texture manager uploads each texture's CPU mip chain with tight rows (TextureManager.cpp, Device.cpp
// UploadTexture). W2 replaces the footprint copy by writeTexture per mip with rowPitch = mip width x 4 (Q13), which
// copies min(rowPitch, rowSize) bytes per row into rows at the footprint pitch (d3d12-texture.cpp:1508). RGBA8 mip
// chains whose widths are not multiples of 64 have footprint pitches wider than their rows at every mip.
// Both uploads go into typeless RGBA8 textures, as the engine creates them, and are read back mip by mip.
// Negative control: writeTexture given the footprint pitch, with the data where a caller would have it, must differ.
void CheckWriteTexture (SPortContext& Context, CReport& Report)
{
	nvrhi::IDevice* device = Context.Device;
	struct SSize
	{
		uint32 Width;
		uint32 Height;
	};
	const SSize sizes[] = { { 333u, 217u }, { 1000u, 600u }, { 75u, 300u } };
	for (const SSize& size : sizes)
	{
		const uint32 mipCount = MipCountOf(size.Width, size.Height);
		std::vector<std::vector<uint8_t>> mips(mipCount);
		std::vector<std::vector<uint8_t>> padded(mipCount);   // the negative control's rows at the footprint pitch
		for (uint32 mip = 0u; mip < mipCount; ++mip)
		{
			const uint32 width = MipSize(size.Width, mip);
			const uint32 height = MipSize(size.Height, mip);
			mips[mip].resize(size_t(width) * height * 4u);
			FillRandom(mips[mip], 0x51ED270Bu + size.Width * 31u + mip);
			padded[mip].assign(size_t(PortAlignUp(width * 4u, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT)) * height, 0u);
			std::memcpy(padded[mip].data(), mips[mip].data(), mips[mip].size());
		}

		nvrhi::TextureDesc desc;
		desc.setWidth(size.Width)
			.setHeight(size.Height)
			.setMipLevels(mipCount)
			.setFormat(nvrhi::Format::RGBA8_UNORM)
			.setIsTypeless(true)
			.setInitialState(nvrhi::ResourceStates::CopyDest)
			.setKeepInitialState(true);
		desc.setDebugName("WriteTextureToday");
		nvrhi::TextureHandle today = device->createTexture(desc);
		desc.setDebugName("WriteTexturePort");
		nvrhi::TextureHandle port = device->createTexture(desc);
		desc.setDebugName("WriteTextureNegative");
		nvrhi::TextureHandle negative = device->createTexture(desc);
		SNativeStaging staging;
		ID3D12Resource* todayResource =
			today ? static_cast<ID3D12Resource*>(today->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource)) : nullptr;
		if (!today || !port || !negative || !todayResource
			|| !CreateNativeStaging(
				Context.NativeDevice, GetTodayUploadBytes(Context.NativeDevice, todayResource, mipCount), staging))
		{
			Report.Check(false, "writeTexture check: textures and the staging chunk created");
			return;
		}

		nvrhi::TextureHandle textures[3] = { today, port, negative };
		nvrhi::StagingTextureHandle readbacks[3];
		nvrhi::CommandListHandle commandList = device->createCommandList();
		commandList->open();
		commandList->setTextureState(today, nvrhi::AllSubresources, nvrhi::ResourceStates::CopyDest);
		commandList->commitBarriers();
		ID3D12GraphicsCommandList* native = commandList->getNativeObject(nvrhi::ObjectTypes::D3D12_GraphicsCommandList);
		const bool bRecorded =
			native && RecordTodayTextureUpload(Context.NativeDevice, native, staging, todayResource, mips);
		commandList->clearState();
		for (uint32 mip = 0u; mip < mipCount; ++mip)
		{
			const size_t tightPitch = size_t(MipSize(size.Width, mip)) * 4u;
			commandList->writeTexture(port, 0u, mip, mips[mip].data(), tightPitch, 0u);
			commandList->writeTexture(
				negative, 0u, mip, padded[mip].data(),
				size_t(PortAlignUp(tightPitch, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT)), 0u);
		}
		for (uint32 i = 0u; i < 3u; ++i)
		{
			readbacks[i] = device->createStagingTexture(textures[i]->getDesc(), nvrhi::CpuAccessMode::Read);
			for (uint32 mip = 0u; mip < mipCount; ++mip)
			{
				const nvrhi::TextureSlice slice = nvrhi::TextureSlice().setMipLevel(mip);
				commandList->copyTexture(readbacks[i], slice, textures[i], slice);
			}
		}
		commandList->close();
		device->executeCommandList(commandList);
		device->waitForIdle();
		if (!bRecorded)
		{
			Report.Check(false, "writeTexture check: today's upload recorded");
			return;
		}

		uint64_t bytes = 0u, portDiffer = 0u, todayDiffer = 0u;
		uint32 negativeMips = 0u, paddedMips = 0u;
		for (uint32 mip = 0u; mip < mipCount; ++mip)
		{
			const uint32 width = MipSize(size.Width, mip);
			const uint32 height = MipSize(size.Height, mip);
			const size_t rowBytes = size_t(width) * 4u;
			const nvrhi::TextureSlice slice = nvrhi::TextureSlice().setMipLevel(mip);
			const uint8_t* rows[3] = {};
			size_t pitches[3] = {};
			for (uint32 i = 0u; i < 3u; ++i)
			{
				rows[i] = static_cast<const uint8_t*>(
					device->mapStagingTexture(readbacks[i], slice, nvrhi::CpuAccessMode::Read, &pitches[i]));
			}
			if (rows[0] && rows[1] && rows[2])
			{
				uint64_t negativeDiffer = 0u;
				for (uint32 y = 0u; y < height; ++y)
				{
					const uint8_t* source = mips[mip].data() + y * rowBytes;
					for (size_t x = 0u; x < rowBytes; ++x)
					{
						todayDiffer += rows[0][y * pitches[0] + x] != source[x] ? 1u : 0u;
						portDiffer += rows[1][y * pitches[1] + x] != rows[0][y * pitches[0] + x] ? 1u : 0u;
						negativeDiffer += rows[2][y * pitches[2] + x] != rows[0][y * pitches[0] + x] ? 1u : 0u;
					}
				}
				bytes += uint64_t(rowBytes) * height;
				negativeMips += negativeDiffer > 0u ? 1u : 0u;
				paddedMips += (rowBytes % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT) != 0u && height > 1u ? 1u : 0u;
			}
			else
			{
				todayDiffer += 1u;
			}
			for (uint32 i = 0u; i < 3u; ++i)
			{
				if (rows[i])
				{
					device->unmapStagingTexture(readbacks[i]);
				}
			}
		}
		Report.Check(
			todayDiffer == 0u && portDiffer == 0u,
			"writeTexture (rowPitch = mip width x 4) equals today's footprint upload: RGBA8 %ux%u, %u mips, %llu bytes: %llu differ "
			"(today's upload against the source: %llu)",
			size.Width, size.Height, mipCount, (unsigned long long)bytes, (unsigned long long)portDiffer,
			(unsigned long long)todayDiffer);
		Report.Check(
			negativeMips == paddedMips && negativeMips > 0u,
			"writeTexture negative control: the footprint pitch given as rowPitch changes %u of the %u mips whose footprint rows are padded",
			negativeMips, paddedMips);
		device->runGarbageCollection();
	}
}

// Check 4 (R35). FrameCapture reads a capture through the footprint of the source's subresource 0 (FrameCapture.cpp:95,
// 132-202); W4 reads it from a staging texture of the source's description with the pitch mapStagingTexture returns.
// For every width 1-1920 in the four capture formats, each texture is filled through today's footprint upload, copied
// to a staging texture with copyTexture, and mapped: the pitch must equal GetCopyableFootprints' for the texture and the
// rows must be exactly the source's. Heights cycle through 1-5, so unpadded widths get several rows too. Negative
// control: the same rows read at the tight pitch must mismatch wherever the footprint pads a row and there is more than one.
void CheckStagingPitch (SPortContext& Context, CReport& Report)
{
	nvrhi::IDevice* device = Context.Device;
	struct SFormat
	{
		nvrhi::Format Format;
		const char* Name;
		uint32 BytesPerPixel;
	};
	const SFormat formats[] = {
		{ nvrhi::Format::RGBA8_UNORM, "RGBA8", 4u },
		{ nvrhi::Format::RGBA16_FLOAT, "RGBA16F", 8u },
		{ nvrhi::Format::RGBA32_FLOAT, "RGBA32F", 16u },
		{ nvrhi::Format::R32_FLOAT, "R32F", 4u },
	};
	constexpr uint32 kMaxWidth = 1920u;
	constexpr uint32 kBatch = 240u;
	uint32 negativeMismatches = 0u, negativeExpected = 0u;
	for (const SFormat& format : formats)
	{
		uint32 pitchSame = 0u, contentExact = 0u, firstPitchFailure = 0u, firstContentFailure = 0u;
		size_t failedPitch = 0u, expectedPitch = 0u;
		for (uint32 first = 1u; first <= kMaxWidth; first += kBatch)
		{
			const uint32 last = (std::min)(first + kBatch - 1u, kMaxWidth);
			struct SEntry
			{
				uint32 Width = 0u;
				uint32 Height = 0u;
				nvrhi::TextureHandle Texture;
				nvrhi::StagingTextureHandle Staging;
				std::vector<std::vector<uint8_t>> Data;
			};
			std::vector<SEntry> entries(last - first + 1u);
			uint64_t uploadBytes = 0u;
			for (uint32 width = first; width <= last; ++width)
			{
				SEntry& entry = entries[width - first];
				entry.Width = width;
				entry.Height = 1u + width % 5u;
				nvrhi::TextureDesc desc;
				desc.setWidth(width)
					.setHeight(entry.Height)
					.setFormat(format.Format)
					.setInitialState(nvrhi::ResourceStates::CopyDest)
					.setKeepInitialState(true)
					.setDebugName("StagingPitchSource");
				entry.Texture = device->createTexture(desc);
				entry.Staging = device->createStagingTexture(desc, nvrhi::CpuAccessMode::Read);
				if (!entry.Texture || !entry.Staging)
				{
					Report.Check(
						false, "staging pitch check: %s %ux%u texture and staging texture created", format.Name, width,
						entry.Height);
					return;
				}
				entry.Data.resize(1u);
				entry.Data[0].resize(size_t(width) * entry.Height * format.BytesPerPixel);
				FillRandom(entry.Data[0], 0x9E3779B9u ^ (width * 2654435761u) ^ uint32(format.Format));
				uploadBytes += GetTodayUploadBytes(
					Context.NativeDevice,
					static_cast<ID3D12Resource*>(entry.Texture->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource)),
					1u);
			}
			SNativeStaging staging;
			if (!CreateNativeStaging(Context.NativeDevice, uploadBytes, staging))
			{
				Report.Check(
					false, "staging pitch check: staging chunk of %llu bytes created", (unsigned long long)uploadBytes);
				return;
			}

			nvrhi::CommandListHandle commandList = device->createCommandList();
			commandList->open();
			for (SEntry& entry : entries)
			{
				commandList->setTextureState(entry.Texture, nvrhi::AllSubresources, nvrhi::ResourceStates::CopyDest);
			}
			commandList->commitBarriers();
			ID3D12GraphicsCommandList* native =
				commandList->getNativeObject(nvrhi::ObjectTypes::D3D12_GraphicsCommandList);
			bool bRecorded = native != nullptr;
			for (SEntry& entry : entries)
			{
				bRecorded = bRecorded
					&& RecordTodayTextureUpload(
						Context.NativeDevice, native, staging,
						static_cast<ID3D12Resource*>(
							entry.Texture->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource)),
						entry.Data);
			}
			commandList->clearState();
			for (SEntry& entry : entries)
			{
				commandList->copyTexture(entry.Staging, nvrhi::TextureSlice(), entry.Texture, nvrhi::TextureSlice());
			}
			commandList->close();
			device->executeCommandList(commandList);
			device->waitForIdle();
			if (!bRecorded)
			{
				Report.Check(false, "staging pitch check: today's uploads recorded");
				return;
			}

			for (SEntry& entry : entries)
			{
				ID3D12Resource* resource =
					static_cast<ID3D12Resource*>(entry.Texture->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource));
				const D3D12_RESOURCE_DESC resourceDesc = resource->GetDesc();
				D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
				UINT64 totalBytes = 0u;
				Context.NativeDevice->GetCopyableFootprints(
					&resourceDesc, 0, 1, 0, &footprint, nullptr, nullptr, &totalBytes);

				size_t rowPitch = 0u;
				const uint8_t* mapped = static_cast<const uint8_t*>(device->mapStagingTexture(
					entry.Staging, nvrhi::TextureSlice(), nvrhi::CpuAccessMode::Read, &rowPitch));
				if (!mapped)
				{
					Report.Check(false, "staging pitch check: %s width %u mapped", format.Name, entry.Width);
					return;
				}
				const size_t rowBytes = size_t(entry.Width) * format.BytesPerPixel;
				bool bExact = true, bTightMatches = true;
				for (uint32 y = 0u; y < entry.Height; ++y)
				{
					const uint8_t* source = entry.Data[0].data() + y * rowBytes;
					bExact = bExact && std::memcmp(mapped + y * rowPitch, source, rowBytes) == 0;
					bTightMatches = bTightMatches && std::memcmp(mapped + y * rowBytes, source, rowBytes) == 0;
				}
				device->unmapStagingTexture(entry.Staging);

				if (rowPitch == footprint.Footprint.RowPitch)
				{
					++pitchSame;
				}
				else if (firstPitchFailure == 0u)
				{
					firstPitchFailure = entry.Width;
					failedPitch = rowPitch;
					expectedPitch = footprint.Footprint.RowPitch;
				}
				if (bExact)
				{
					++contentExact;
				}
				else if (firstContentFailure == 0u)
				{
					firstContentFailure = entry.Width;
				}
				if (rowPitch != rowBytes && entry.Height > 1u)
				{
					++negativeExpected;
					negativeMismatches += bTightMatches ? 0u : 1u;
				}
			}
			device->runGarbageCollection();
		}
		char failures[160] = "";
		if (firstPitchFailure != 0u || firstContentFailure != 0u)
		{
			std::snprintf(
				failures, sizeof(failures),
				" (first pitch failure at width %u: %zu, expected %zu; first content failure at width %u)",
				firstPitchFailure, failedPitch, expectedPitch, firstContentFailure);
		}
		Report.Check(
			pitchSame == kMaxWidth && contentExact == kMaxWidth,
			"staging %s, widths 1-%u, heights 1-5: the mapped row pitch equals GetCopyableFootprints' for %u, the rows are the source's for %u%s",
			format.Name, kMaxWidth, pitchSame, contentExact, failures);
	}
	Report.Check(
		negativeExpected > 0u && negativeMismatches == negativeExpected,
		"staging negative control: rows read at the tight pitch mismatch for %u of the %u textures whose rows the footprint pads",
		negativeMismatches, negativeExpected);
}
}
