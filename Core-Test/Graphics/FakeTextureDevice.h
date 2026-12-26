#pragma once

/**
 * What the texture runtime's tests feed and run on (M8 decisions 5, 23; piece R8a). Header-only.
 *
 * MakeSyntheticTexture, in every configuration (the texture asset type compiles into Headless too): a cooked texture's
 * chunks - its Header through WriteCookedTextureHeader and each bulk chunk through WriteTextureChunk, the Texture builder's
 * own writers (Assets/Types/TextureTypes.h) - over seeded tight mips, so a test knows every byte the GPU should receive.
 *
 * CFakeTextureDevice (not Headless): the GpuTextures pool's device side without a GPU, so Core-Test proves the
 * pool (Graphics/Render/Scene/GpuTexturePool.h) over it. The pool's tests and benchmarks use it with
 * CFakeIoBackend (Assets/Runtime/FakeIoBackend.h), whose GPU writes land in the CFakeGpuTexture this device creates.
 *
 * Create makes a CFakeGpuTexture of the description's size and mips (zero bytes) and hands out a fresh SRV index (1000 +
 * the texture's index, never reused: a test names a texture by it) and the texture as NativeForIo; FailCreates makes the
 * next creates fail (no SRV, no native resource), as a device that cannot create one. Publish records the publication and
 * the fence it waits on, appends that fence to the context's ExternalWaits as the renderer's device side does, and counts
 * a publication whose fence was not reached yet (the GPU-batch contract: a reported batch's fence is reached). Release
 * marks the texture released and remembers how many writes had landed in it, so a write that lands after the release (the
 * pool released a resource its batch still writes) is counted. Every texture lives as long as the device, so a late write
 * never touches freed memory. Every call is recorded in Ops, in order.
 *
 * Main thread, like the pool; the fake I/O backend writes the textures under its own lock, and a test reads them once the
 * writes' groups reported. Headless builds compile no pool, so this header is guarded like its users.
 */
#include <gtest/gtest.h>

#include <array>
#include <memory>
#include <span>
#include <vector>

#include "Assets/Types/TextureTypes.h"
#include "Containers/String.h"


namespace frt::test
{
// A cooked texture: Chunks[0] its Header, then its bulk chunks in chunk order; TightMips what each mip holds.
struct SSyntheticTexture
{
	assets::STexturePlan Plan;
	assets::SCookedTexture Cooked;
	std::vector<std::vector<uint8>> TightMips;
	std::vector<std::vector<uint8>> Chunks;

	// The chunks as the test world's AddAsset takes them (bytes in FStrings).
	[[nodiscard]] std::vector<FString> GetChunkTexts () const
	{
		std::vector<FString> texts;
		for (const std::vector<uint8>& chunk : Chunks)
		{
			texts.push_back(FString(FStringView(reinterpret_cast<const char*>(chunk.data()), chunk.size())));
		}
		return texts;
	}

	[[nodiscard]] uint64 GetBulkBytes () const
	{
		uint64 bytes = 0u;
		for (size_t i = 1u; i < Chunks.size(); ++i)
		{
			bytes += Chunks[i].size();
		}
		return bytes;
	}
};


/**
 * A Width x Height texture of MipCount mips (0: its full chain) in Space, its texels a pure function of Seed, its mean colour
 * (Seed / 256, 0.25, 0.5, 1). Fails the calling test (and returns no chunk) when the size plans no texture.
 */
[[nodiscard]] inline SSyntheticTexture MakeSyntheticTexture (
	uint32 Width,
	uint32 Height,
	uint32 MipCount = 0u,
	assets::ETextureColorSpace Space = assets::ETextureColorSpace::Srgb,
	uint32 Seed = 1u)
{
	SSyntheticTexture texture;
	FString error;
	const uint32 mips = MipCount != 0u ? MipCount : assets::ComputeTextureMipCount(Width, Height);
	if (!assets::PlanTextureChunks(Width, Height, mips, texture.Plan, &error))
	{
		ADD_FAILURE() << "no texture plan for " << Width << "x" << Height << ": " << error.CStr();
		return texture;
	}
	uint64 state = 0x9E3779B97F4A7C15ull * (Seed + 1u);
	for (const assets::SCookedTextureMip& mip : texture.Plan.Mips)
	{
		std::vector<uint8>& tight =
			texture.TightMips.emplace_back(static_cast<size_t>(mip.Width) * mip.Height * assets::TextureBytesPerTexel);
		for (uint8& byte : tight)
		{
			state = state * 6364136223846793005ull + 1442695040888963407ull;
			byte = static_cast<uint8>(state >> 56u);
		}
	}
	texture.Cooked = assets::MakeCookedTexture(texture.Plan, Space);
	const float mean[4] = { static_cast<float>(Seed % 256u) / 256.0f, 0.25f, 0.5f, 1.0f };
	texture.Cooked.SetMeanColor(mean);
	std::vector<uint8>& header = texture.Chunks.emplace_back();
	if (!assets::WriteCookedTextureHeader(texture.Cooked, header, &error))
	{
		ADD_FAILURE() << "the header of a " << Width << "x" << Height << " texture: " << error.CStr();
		texture.Chunks.clear();
		return texture;
	}
	for (const assets::STextureChunk& chunk : texture.Plan.Chunks)
	{
		std::vector<uint8>& bytes = texture.Chunks.emplace_back();
		if (!assets::WriteTextureChunk(texture.Plan, chunk, texture.TightMips, bytes))
		{
			ADD_FAILURE() << "a chunk of a " << Width << "x" << Height << " texture";
			texture.Chunks.clear();
			return texture;
		}
	}
	return texture;
}
}


#if !defined(FRT_HEADLESS)

#include "Assets/Runtime/FakeIoBackend.h"

#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/Scene/GpuTexturePool.h"
#include "Platform/IoBackend.h"


namespace frt::test
{
class CFakeTextureDevice final : public graphics::ITextureDeviceOps
{
public:
	static constexpr uint32 FirstSrv = 1000u;

	enum class EOp : uint8
	{
		Create,
		Publish,
		Release,
	};


	struct SOp
	{
		EOp Op = EOp::Create;
		uint32 Index = ~0u;
		uint32 Srv = ~0u;
		FString Name;
		platform::SNativeFence Fence;
	};


	struct STexture
	{
		std::unique_ptr<CFakeGpuTexture> Gpu;
		FString Name;
		uint32 Srv = ~0u;
		assets::ETextureColorSpace ColorSpace = assets::ETextureColorSpace::Srgb;
		bool bPublished = false;
		bool bReleased = false;
		uint32 WritesAtRelease = 0u;
	};


	// ---- graphics::ITextureDeviceOps ----

	virtual graphics::STextureGpu Create (const graphics::STextureCreateDesc& Desc) override
	{
		const uint32 index = static_cast<uint32>(Textures.size());
		Ops.push_back(SOp { EOp::Create, index, ~0u, FString(Desc.DebugName), {} });
		if (FailCreates > 0u)
		{
			--FailCreates;
			++FailedCreates;
			return {};
		}
		STexture& texture = Textures.emplace_back();
		texture.Gpu = std::make_unique<CFakeGpuTexture>(Desc.Width, Desc.Height, Desc.MipCount);
		texture.Name = FString(Desc.DebugName);
		texture.Srv = FirstSrv + index;
		texture.ColorSpace = Desc.ColorSpace;
		Ops.back().Srv = texture.Srv;
		return graphics::STextureGpu { index, texture.Srv, texture.Gpu->GetNative() };
	}

	virtual void Publish (
		graphics::STextureGpu Texture,
		const platform::SNativeFence& Fence,
		graphics::CRenderContext& Render) override
	{
		STexture* const texture = Find(Texture);
		Ops.push_back(
			SOp { EOp::Publish, Texture.Index, Texture.Srv, texture != nullptr ? texture->Name : FString(), Fence });
		if (texture == nullptr || texture->bReleased || texture->bPublished)
		{
			++Violations;
			return;
		}
		if (Fence.Fence == nullptr || GetFakeFenceCompletedValue(Fence) < Fence.Value)
		{
			++PublishedBeforeFence;
		}
		texture->bPublished = true;
		if (Render.ExternalWaits != nullptr)
		{
			Render.ExternalWaits->push_back(Fence);
		}
	}

	virtual void Release (graphics::STextureGpu Texture) override
	{
		STexture* const texture = Find(Texture);
		Ops.push_back(
			SOp { EOp::Release, Texture.Index, Texture.Srv, texture != nullptr ? texture->Name : FString(), {} });
		if (texture == nullptr || texture->bReleased)
		{
			++Violations;
			return;
		}
		texture->bReleased = true;
		texture->WritesAtRelease = texture->Gpu->WritesLanded;
	}

	// ---- What tests read ----

	// Textures created and not released.
	[[nodiscard]] uint32 GetLiveCount () const
	{
		uint32 count = 0u;
		for (const STexture& texture : Textures)
		{
			count += texture.bReleased ? 0u : 1u;
		}
		return count;
	}

	// Writes that landed in a texture after it was released (each a pool that released a resource still being written).
	[[nodiscard]] uint32 CountWritesAfterRelease () const
	{
		uint32 count = 0u;
		for (const STexture& texture : Textures)
		{
			count += texture.bReleased ? texture.Gpu->WritesLanded - texture.WritesAtRelease : 0u;
		}
		return count;
	}

	[[nodiscard]] uint32 CountOps (EOp Op) const
	{
		uint32 count = 0u;
		for (const SOp& op : Ops)
		{
			count += op.Op == Op ? 1u : 0u;
		}
		return count;
	}

	// The texture an SRV names; null for one this device never handed out.
	[[nodiscard]] const STexture* FindBySrv (uint32 Srv) const
	{
		return Srv >= FirstSrv && Srv - FirstSrv < Textures.size() ? &Textures[Srv - FirstSrv] : nullptr;
	}

	// The names of the textures published, in publication order.
	[[nodiscard]] std::vector<FString> GetPublishedNames () const
	{
		std::vector<FString> names;
		for (const SOp& op : Ops)
		{
			if (op.Op == EOp::Publish)
			{
				names.push_back(op.Name);
			}
		}
		return names;
	}

	std::vector<STexture> Textures;
	std::vector<SOp> Ops;
	uint32 FailCreates = 0u;
	uint32 FailedCreates = 0u;
	uint32 PublishedBeforeFence = 0u;
	uint32 Violations = 0u;   // a publication or release of an unknown, released or (publication) published texture

private:
	[[nodiscard]] STexture* Find (graphics::STextureGpu Texture)
	{
		return Texture.Index < Textures.size() && Textures[Texture.Index].Srv == Texture.Srv
			? &Textures[Texture.Index]
			: nullptr;
	}
};
}

#endif
