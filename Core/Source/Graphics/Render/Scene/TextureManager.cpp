#include "Graphics/Render/Scene/TextureManager.h"

#include <algorithm>
#include <cstdio>
#include <optional>

#include "Assets/Pipeline/Builders/TextureKernel.h"
#include "Containers/String.h"
#include "Jobs/WorkerPool.h"
#include "Platform/Platform.h"


namespace frt::graphics
{
void CTextureManager::Initialize (rhi::CDevice& InDevice, jobs::CWorkerPool& InWorkerPool)
{
	Device = &InDevice;
	WorkerPool = &InWorkerPool;
	DecodeGroup = WorkerPool->CreateCancelGroup();
}

void CTextureManager::Shutdown ()
{
	// Queued decodes are dropped and running ones see the cancel; a decode writes only its own slot,
	// never its entry, so the entries can go.
	if (WorkerPool != nullptr)
	{
		WorkerPool->Cancel(DecodeGroup);
	}
	for (std::unique_ptr<SEntry>& entry : Entries)
	{
		if (entry->Texture.IsValid())
		{
			Device->Destroy(entry->Texture);
		}
	}
	Entries.clear();
	for (TPathMap<HTexture>& byPath : Lookup)
	{
		byPath.clear();
	}
	ResidentBytes = 0u;
}

void CTextureManager::Decode (const std::filesystem::path& Path, assets::ETextureColorSpace ColorSpace, SDecoded& Out)
{
	// The file's bytes, read by its UTF-16 name, then the texture kernel (M8 decision 20): the decoder and the mips the
	// Texture builder makes too.
	assets::STextureImage image;
	{
		FString readError;
		const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path, &readError);
		if (!bytes)
		{
			std::fprintf(stderr, "[texture] failed to open %s: %s\n", FString::FromPath(Path).CStr(), readError.CStr());
			Out.bFinished = true;
			return;
		}
		FString error;
		if (!assets::DecodeTextureImage(*bytes, image, error))
		{
			std::fprintf(stderr, "[texture] failed to load %s: %s\n", FString::FromPath(Path).CStr(), error.CStr());
			Out.bFinished = true;
			return;
		}
	}
	if (jobs::CWorkerPool::IsCancelled())
	{
		// The manager shut down or the pool is draining: no answer, the texture is decoded again if
		// anyone still wants it.
		return;
	}

	assets::STextureMips mips;
	if (!assets::BuildTextureMips(image, ColorSpace, assets::STextureMipOptions {}, mips))
	{
		std::fprintf(stderr, "[texture] failed to load %s: no mips for a %ux%u image\n", FString::FromPath(Path).CStr(), image.Width,
			image.Height);
		Out.bFinished = true;
		return;
	}
	Out.Width = mips.Width;
	Out.Height = mips.Height;
	Out.Mips = std::move(mips.Mips);
	// The mean colour of the 1x1 mip, in the filtering space.
	Out.Average = { mips.MeanColor[0], mips.MeanColor[1], mips.MeanColor[2], mips.MeanColor[3] };
	Out.bValid = true;
	Out.bFinished = true;
}

#if FRT_WITH_DEV_TOOLS
bool CTextureManager::DecodeForTest (const std::filesystem::path& Path, assets::ETextureColorSpace ColorSpace, assets::STextureMips& Out)
{
	Out = assets::STextureMips {};
	SDecoded decoded;
	Decode(Path, ColorSpace, decoded);
	if (!decoded.bValid)
	{
		return false;
	}
	Out.Width = decoded.Width;
	Out.Height = decoded.Height;
	Out.Mips = std::move(decoded.Mips);
	Out.MeanColor[0] = decoded.Average.x;
	Out.MeanColor[1] = decoded.Average.y;
	Out.MeanColor[2] = decoded.Average.z;
	Out.MeanColor[3] = decoded.Average.w;
	return true;
}
#endif

bool CTextureManager::SubmitDecode (SEntry& Entry)
{
	// The work holds the slot through a guard that marks it done when the work callable dies: on the
	// worker right after the decode, or wherever the pool drops the task unrun. No completion: the
	// slot is the hand-over, so Update sees a decode without waiting for a pump. The work holds no
	// pointer to the entry, so a decode still running after Shutdown writes only its own slot.
	struct SSlotGuard
	{
		std::shared_ptr<SDecoded> Slot;

		explicit SSlotGuard (std::shared_ptr<SDecoded> InSlot) : Slot(std::move(InSlot)) {}
		SSlotGuard (SSlotGuard&&) noexcept = default;
		SSlotGuard& operator= (SSlotGuard&&) = delete;
		~SSlotGuard ()
		{
			if (Slot)
			{
				Slot->bDone.store(true, std::memory_order_release);
			}
		}
	};

	Entry.Pending = std::make_shared<SDecoded>();
	const uint64 sequence = WorkerPool->Submit(jobs::EWorkPriority::Normal, DecodeGroup,
		[guard = SSlotGuard(Entry.Pending), path = Entry.Path, colorSpace = Entry.ColorSpace] ()
		{
			Decode(path, colorSpace, *guard.Slot);
		});
	return sequence != 0u;
}

bool CTextureManager::PollDecode (SEntry& Entry)
{
	if (Entry.Ready)
	{
		return true;
	}
	if (Entry.Pending && !Entry.Pending->bDone.load(std::memory_order_acquire))
	{
		return false;
	}
	if (Entry.Pending && Entry.Pending->bFinished)
	{
		Entry.Ready = std::move(Entry.Pending);
		return true;
	}
	// Cancelled while it ran, or dropped before it started (a drain): decode it again.
	SubmitDecode(Entry);
	return false;
}

void CTextureManager::WaitForDecode (SEntry& Entry)
{
	for (;;)
	{
		const std::shared_ptr<SDecoded> slot = Entry.Pending;
		const bool bBack = WorkerPool->PumpUntil([&slot] () { return slot->bDone.load(std::memory_order_acquire); });
		if (bBack && slot->bFinished)
		{
			Entry.Ready = std::move(Entry.Pending);
			return;
		}
		if (!bBack || !SubmitDecode(Entry))
		{
			// The pool went idle without filling the slot, or will not take the decode again (it is
			// draining): the texture fails instead of the frame waiting forever.
			Entry.Pending.reset();
			Entry.Ready = std::make_shared<SDecoded>();
			return;
		}
	}
}

CTextureManager::HTexture CTextureManager::Request (const std::filesystem::path& Path, assets::ETextureColorSpace ColorSpace)
{
	if (Path.empty())
	{
		return InvalidHandle;
	}
	std::error_code ec;
	const std::filesystem::path normal = std::filesystem::weakly_canonical(Path, ec);
	const std::filesystem::path& resolved = ec ? Path : normal;
	// A path key: one texture per file however the request spells it (case, separators).
	FString key = FString::FromPath(resolved, EPathStyle::Generic);
	TPathMap<HTexture>& byPath = Lookup[static_cast<size_t>(ColorSpace)];
	if (const auto it = byPath.find(key); it != byPath.end())
	{
		return it->second;
	}

	auto entry = std::make_unique<SEntry>();
	entry->Path = resolved;
	entry->ColorSpace = ColorSpace;
	SubmitDecode(*entry);
	const HTexture handle = static_cast<HTexture>(Entries.size());
	Entries.push_back(std::move(entry));
	byPath.emplace(std::move(key), handle);
	return handle;
}

uint32 CTextureManager::GetSrv (HTexture Handle) const
{
	if (Handle >= Entries.size() || !Entries[Handle]->bResident)
	{
		return rhi::InvalidDescriptorIndex;
	}
	return Entries[Handle]->Texture.Srv;
}

DirectX::XMFLOAT4 CTextureManager::GetAverageColor (HTexture Handle) const
{
	if (Handle >= Entries.size() || !Entries[Handle]->bResident)
	{
		return { 1.0f, 1.0f, 1.0f, 1.0f };
	}
	return Entries[Handle]->Average;
}

uint32 CTextureManager::GetPendingCount () const
{
	uint32 count = 0u;
	for (const std::unique_ptr<SEntry>& entry : Entries)
	{
		count += (!entry->bResident && !entry->bFailed) ? 1u : 0u;
	}
	return count;
}

uint32 CTextureManager::GetResidentCount () const
{
	uint32 count = 0u;
	for (const std::unique_ptr<SEntry>& entry : Entries)
	{
		count += entry->bResident ? 1u : 0u;
	}
	return count;
}

bool CTextureManager::Update (nvrhi::ICommandList* CommandList, uint64 UploadBudgetBytes)
{
	bool bAnyResident = false;
	uint64 uploaded = 0u;

	for (std::unique_ptr<SEntry>& entry : Entries)
	{
		if (entry->bResident || entry->bFailed)
		{
			continue;
		}
		// Interactive: the decode is taken once its slot is done, as the std::future's wait_for(0) took
		// it. Deterministic: wait for it, pumping.
		if (!PollDecode(*entry))
		{
			if (!bDeterministic)
			{
				continue;
			}
			WaitForDecode(*entry);
		}
		if (!entry->Ready || !entry->Ready->bValid)
		{
			entry->bFailed = true;
			entry->Ready.reset();
			continue;
		}

		uint64 bytes = 0u;
		for (const std::vector<uint8>& mip : entry->Ready->Mips)
		{
			bytes += mip.size();
		}
		// Always let at least one texture through so a huge one cannot stall forever.
		if (uploaded > 0u && uploaded + bytes > UploadBudgetBytes)
		{
			break;
		}

		const SDecoded& decoded = *entry->Ready;
		// RGBA8 typeless, read through an sRGB or a linear SRV by the texture's colour space, and named after its file.
		// Created in CopyDest, so that its upload makes one request, CopyDest to ShaderResource (brief 4.7).
		nvrhi::TextureDesc desc;
		desc.setWidth(decoded.Width).setHeight(decoded.Height).setMipLevels(static_cast<uint32>(decoded.Mips.size()))
			.setFormat(nvrhi::Format::RGBA8_UNORM).setIsTypeless(true)
			.setInitialState(nvrhi::ResourceStates::CopyDest).setKeepInitialState(false);
		desc.isShaderResource = true;
		const FString nameUtf8 = FString::FromPath(entry->Path.filename());
		desc.debugName = nameUtf8.CStr();
		rhi::STextureViews views;
		views.SrvFormat = entry->ColorSpace == assets::ETextureColorSpace::Srgb ? nvrhi::Format::SRGBA8_UNORM : nvrhi::Format::RGBA8_UNORM;
		entry->Texture = Device->CreateTexture(desc, views);

		const void* mipData[rhi::MaxTextureMips] = {};
		for (size_t mip = 0; mip < decoded.Mips.size(); ++mip)
		{
			mipData[mip] = decoded.Mips[mip].data();
		}
		Device->UploadTexture(CommandList, entry->Texture, mipData, static_cast<uint32>(decoded.Mips.size()),
			nvrhi::ResourceStates::ShaderResource);

		entry->Average = decoded.Average;
		entry->Ready.reset();
		entry->bResident = true;
		uploaded += bytes;
		ResidentBytes += bytes;
		bAnyResident = true;
	}
	return bAnyResident;
}
}
