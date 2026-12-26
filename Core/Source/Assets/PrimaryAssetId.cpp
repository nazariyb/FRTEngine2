#include "Assets/PrimaryAssetId.h"

#include <array>
#include <atomic>
#include <memory>


namespace frt::assets
{
namespace
{
/**
 * The alias table: chunks that are never moved or freed while the process runs, and a count that is published after the
 * entry it covers is whole. A reader loads the count, then reads entries below it, which nothing writes again. Only the
 * main thread adds.
 */
class CPrimaryAliasTable
{
public:
	static constexpr uint32 ChunkSize = 64u;
	static constexpr uint32 MaxChunks = 256u;

	[[nodiscard]] static CPrimaryAliasTable& Get ()
	{
		static CPrimaryAliasTable table;
		return table;
	}

	[[nodiscard]] uint32 GetCount () const noexcept { return Count.load(std::memory_order_acquire); }

	// Index: below a GetCount() of this thread.
	[[nodiscard]] FStringView GetName (uint32 Index) const noexcept
	{
		return Chunks[Index / ChunkSize]->Names[Index % ChunkSize].View();
	}

	[[nodiscard]] std::optional<uint32> Find (FStringView Alias) const noexcept
	{
		const SStringEqualIgnoreCase equal;
		const uint32 count = GetCount();
		for (uint32 i = 0u; i < count; ++i)
		{
			if (equal(GetName(i), Alias))
			{
				return i;
			}
		}
		return std::nullopt;
	}

	uint32 Add (FStringView Alias)
	{
		const uint32 index = Count.load(std::memory_order_relaxed);
		const bool bFull = index >= ChunkSize * MaxChunks;
		frt_assert(!bFull);
		if (bFull)
		{
			return ~0u;
		}
		std::unique_ptr<SChunk>& chunk = Chunks[index / ChunkSize];
		if (chunk == nullptr)
		{
			chunk = std::make_unique<SChunk>();
		}
		chunk->Names[index % ChunkSize] = FString(Alias);
		Count.store(index + 1u, std::memory_order_release);
		return index;
	}

private:
	struct SChunk
	{
		std::array<FString, ChunkSize> Names;
	};


	std::array<std::unique_ptr<SChunk>, MaxChunks> Chunks {};
	std::atomic<uint32> Count { 0u };
};
}


uint32 InternPrimaryAlias (FStringView Alias)
{
	if (Alias.IsEmpty())
	{
		return ~0u;
	}
	CPrimaryAliasTable& table = CPrimaryAliasTable::Get();
	const std::optional<uint32> found = table.Find(Alias);
	return found ? *found : table.Add(Alias);
}

std::optional<uint32> FindPrimaryAlias (FStringView Alias) noexcept
{
	return Alias.IsEmpty() ? std::nullopt : CPrimaryAliasTable::Get().Find(Alias);
}

FStringView GetPrimaryAliasName (uint32 AliasId) noexcept
{
	const CPrimaryAliasTable& table = CPrimaryAliasTable::Get();
	return AliasId < table.GetCount() ? table.GetName(AliasId) : FStringView();
}

std::optional<SPrimaryAssetId> SPrimaryAssetId::Parse (FStringView Text)
{
	const uint32 colon = Text.Find(':');
	if (colon == FStringView::NotFound)
	{
		return std::nullopt;
	}
	const FStringView name = Text.RightChop(colon + 1u);
	const std::optional<uint32> alias = FindPrimaryAlias(Text.Left(colon));
	if (!alias || name.IsEmpty())
	{
		return std::nullopt;
	}
	return SPrimaryAssetId { *alias, FString(name) };
}

void SPrimaryAssetId::AppendText (FString& Out) const
{
	if (IsValid())
	{
		Out += GetPrimaryAliasName(AliasId);
		Out += ':';
		Out += Name;
	}
}

bool SPrimaryAssetId::IsValid () const noexcept
{
	return !Name.IsEmpty() && !GetPrimaryAliasName(AliasId).IsEmpty();
}

bool SPrimaryAssetId::operator== (const SPrimaryAssetId& Other) const noexcept
{
	return AliasId == Other.AliasId && SStringEqualIgnoreCase {}(Name.View(), Other.Name.View());
}
}
