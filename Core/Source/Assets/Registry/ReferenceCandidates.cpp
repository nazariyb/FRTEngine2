#include "Assets/Registry/ReferenceCandidates.h"


#if FRT_WITH_DEV_TOOLS
#include <algorithm>
#include <cstring>
#include <optional>

#include "Assets/Archive.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
namespace
{
uint64 MakeContentKey (const hash::SContentHash& Content) noexcept
{
	uint64 key = 0u;
	std::memcpy(&key, Content.Bytes, sizeof(key));
	return key;
}


// Which entry of a file a reference names: the file itself, or a sub-asset or row by its id, else by its label.
struct WantedEntry_D
{
	uint64 SubId = 0u;
	FStringView Label;

	[[nodiscard]] bool IsFile () const noexcept { return SubId == 0u && Label.IsEmpty(); }
};


// The SUBENTRY row of the wanted entry in an ASSETS row, or InvalidRow.
uint32 FindWantedEntry (const SRegistryTables& Tables, uint32 Row, const WantedEntry_D& Wanted) noexcept
{
	const uint32 byId = Wanted.SubId != 0u ? FindSubEntryRow(Tables, Row, Wanted.SubId) : InvalidRow;
	if (byId != InvalidRow || Wanted.Label.IsEmpty())
	{
		return byId;
	}
	bool bFormerKey = false;
	return Wanted.Label.Contains(':')
		? FindSubAssetRow(Tables, Row, Wanted.Label)
		: FindTableRowRedirected(Tables, Row, Wanted.Label, bFormerKey);
}

// Whether a place that takes Wanted takes an asset of that type. One whose type is not known here fits no place that asks.
bool FitsType (reflect::TypeId Type, reflect::TypeId Wanted) noexcept
{
	if (Wanted == reflect::InvalidTypeId)
	{
		return true;
	}
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	for (uint32 depth = 0u; Type != reflect::InvalidTypeId && depth < reflect::CTypeRegistry::MaxTypes; ++depth)
	{
		if (Type == Wanted)
		{
			return true;
		}
		const reflect::STypeInfo* info = types.Get(Type);
		Type = info != nullptr ? info->Base : reflect::InvalidTypeId;
	}
	return false;
}

// Visit(FStringView File, FStringView Label) for each way a path may name a file and an entry of it: the whole text, then what
// stands before each '#'. File names may hold one.
template <typename TVisit>
void ForEachReading (FStringView Path, TVisit&& Visit)
{
	Visit(Path, FStringView());
	for (uint32 i = Path.Len(); i > 1u; --i)
	{
		if (Path[i - 1u] == '#')
		{
			Visit(Path.Left(i - 1u), Path.RightChop(i));
		}
	}
}
}


void ReferenceCandidateLists_T::Make (const SRegistryTables& Tables)
{
	if (bMade)
	{
		return;
	}
	++Walks;
	for (uint32 row = 0u; row < Tables.Assets.File.Size(); ++row)
	{
		if (Tables.Assets.File[row] != InvalidRow)
		{
			AddRecord(Tables, row);
		}
	}
	for (uint32 row = 0u; row < Tables.Tombstones.Guid.Size(); ++row)
	{
		if (FindTombstoneRow(Tables, Tables.Tombstones.Guid[row]) == row)
		{
			AddTombstone(Tables, row);
		}
	}
	bMade = true;
}

void ReferenceCandidateLists_T::NoteRecord (const SRegistryTables& Tables, uint32 Row)
{
	if (bMade)
	{
		AddRecord(Tables, Row);
	}
}

void ReferenceCandidateLists_T::ForgetRecord (const SRegistryTables& Tables, uint32 Row)
{
	if (bMade)
	{
		const uint32 file = Tables.Assets.File[Row];
		ByFileName.Remove(HashPortable(GetMountPathLeaf(Tables.Paths.Get(Tables.Files.Path[file]))), Row);
		if (const hash::SContentHash& content = Tables.Files.ContentHash[file]; content.IsValid())
		{
			ByContent.Remove(MakeContentKey(content), Row);
		}
	}
}

void ReferenceCandidateLists_T::NoteTombstone (const SRegistryTables& Tables, uint32 Row)
{
	if (bMade)
	{
		AddTombstone(Tables, Row);
	}
}

void ReferenceCandidateLists_T::ForgetTombstone (const SRegistryTables& Tables, uint32 Row)
{
	if (bMade)
	{
		TombstonesByPath.Remove(HashPortable(Tables.Paths.Get(Tables.Tombstones.LastPath[Row])), Row);
	}
}

void ReferenceCandidateLists_T::Clear () noexcept
{
	bMade = false;
	ByFileName.Clear();
	ByContent.Clear();
	TombstonesByPath.Clear();
}

void ReferenceCandidateLists_T::AddRecord (const SRegistryTables& Tables, uint32 Row)
{
	const uint32 file = Tables.Assets.File[Row];
	ByFileName.Add(HashPortable(GetMountPathLeaf(Tables.Paths.Get(Tables.Files.Path[file]))), Row);
	if (const hash::SContentHash& content = Tables.Files.ContentHash[file]; content.IsValid())
	{
		ByContent.Add(MakeContentKey(content), Row);
	}
}

void ReferenceCandidateLists_T::AddTombstone (const SRegistryTables& Tables, uint32 Row)
{
	TombstonesByPath.Add(HashPortable(Tables.Paths.Get(Tables.Tombstones.LastPath[Row])), Row);
}

std::vector<uint32>::iterator ReferenceCandidateLists_T::List_T::Locate (Entry_D& Entry, uint32 Row)
{
	return std::lower_bound(
		Entry.Rows.begin(), Entry.Rows.end(), Row, [] (uint32 A, uint32 B) { return (A & ~kGoneBit) < B; });
}

void ReferenceCandidateLists_T::List_T::Add (uint64 Key, uint32 Row)
{
	Entry_D& entry = Entries[Key];
	const auto at = Locate(entry, Row);
	if (at == entry.Rows.end() || (*at & ~kGoneBit) != Row)
	{
		entry.Rows.insert(at, Row);
	}
	else if (*at != Row)
	{
		*at = Row;
		--entry.Gone;
	}
}

void ReferenceCandidateLists_T::List_T::Remove (uint64 Key, uint32 Row)
{
	const auto found = Entries.find(Key);
	if (found == Entries.end())
	{
		return;
	}
	Entry_D& entry = found->second;
	const auto at = Locate(entry, Row);
	if (at == entry.Rows.end() || *at != Row)
	{
		return;
	}
	*at |= kGoneBit;
	if (++entry.Gone * 2u < entry.Rows.size())
	{
		return;
	}
	std::erase_if(entry.Rows, [] (uint32 Entry) { return (Entry & kGoneBit) != 0u; });
	entry.Gone = 0u;
	if (entry.Rows.empty())
	{
		Entries.erase(found);
	}
}

size_t ReferenceCandidateLists_T::List_T::Count (uint64 Key) const
{
	const auto it = Entries.find(Key);
	return it != Entries.end() ? it->second.Rows.size() - it->second.Gone : 0u;
}

ReferenceCandidateFinder_T::ReferenceCandidateFinder_T (
	const CRegistryView& InView,
	ReferenceCandidateLists_T& InLists) noexcept
	: View(InView)
	, Tables(GetTables(InView))
	, Lists(InLists)
{}

std::vector<ReferenceCandidate_D> ReferenceCandidateFinder_T::Find (
	const SArchiveRef& Reference,
	reflect::TypeId Type,
	std::vector<Trace_D>* OutTraces)
{
	const bool bById = Reference.Id.IsValid();
	const FStringView ownLabel = !Reference.Sub.IsEmpty() ? Reference.Sub.View() : Reference.Row.View();
	std::vector<ReferenceCandidate_D> found;
	const std::optional<SRecordId> current = bById ? View.Find(Reference.Id)
		: ownLabel.IsEmpty() ? View.FindByPath(Reference.Path)
		: View.FindByPath(FString::Format("{}#{}", Reference.Path, ownLabel));

	// The asset Row, or the entry of it that is wanted, unless it is what the reference leads to or fits no place of the type.
	const auto add = [&] (uint32 Row, const WantedEntry_D& Wanted, ReferenceCandidateReason_E Reason)
	{
		uint32 row = Row;
		uint32 entry = InvalidRow;
		if (!Wanted.IsFile())
		{
			entry = FindWantedEntry(Tables, row, Wanted);
			if (entry == InvalidRow)
			{
				return;
			}
			// An image of a model that lives in its own file has no build: the file is what to refer to.
			if (const uint32 image = FindImageFileTarget(Tables, entry); image != InvalidRow)
			{
				const STargetRow& target = Tables.Graph.Targets[image];
				if (target.State != ETargetState::Resolved)
				{
					return;
				}
				row = target.Resolved;
				entry = InvalidRow;
			}
		}
		const SRecordId record =
			SRecordId { entry != InvalidRow ? SubEntryBit | entry : row, static_cast<uint32>(Tables.Revision) };
		if ((current.has_value() && current->Value == record.Value)
			|| !FitsType(entry != InvalidRow ? Tables.SubEntries.Type[entry] : Tables.Assets.Type[row], Type))
		{
			return;
		}
		ReferenceCandidate_D candidate;
		candidate.Asset =
			SAssetId { Tables.Assets.Guid[row], entry != InvalidRow ? Tables.SubEntries.SubId[entry] : 0u };
		candidate.Path = FString(Tables.Paths.Get(Tables.Files.Path[Tables.Assets.File[row]]));
		if (entry != InvalidRow)
		{
			candidate.Path.AppendFormat("#{}", Tables.Names.Get(Tables.SubEntries.Key[entry]));
		}
		candidate.Reason = Reason;
		found.push_back(std::move(candidate));
	};

	if (current.has_value() && current->IsSubEntry())
	{
		const uint32 entry = current->Value & ~SubEntryBit;
		if (FindImageFileTarget(Tables, entry) != InvalidRow)
		{
			add(Tables.SubEntries.Owner[entry], WantedEntry_D { Tables.SubEntries.SubId[entry], {} },
				ReferenceCandidateReason_E::OwnFile);
			return found;
		}
	}

	// The records that List has under Key, for a name or for bytes, whose files really are alike: none when there are too many.
	const auto addAlike = [&] (
		const auto& List,
		uint64 Key,
		const WantedEntry_D& Wanted,
		ReferenceCandidateReason_E Reason,
		const auto& IsAlike)
	{
		if (List.Count(Key) > kMaxAlikeFiles)
		{
			return;
		}
		const size_t before = found.size();
		List.ForEach(Key, [&] (uint32 Row)
		{
			if (IsAlike(Tables.Assets.File[Row]))
			{
				add(Row, Wanted, Reason);
			}
			return found.size() - before <= kMaxAlikeCandidates;
		});
		if (found.size() - before > kMaxAlikeCandidates)
		{
			found.resize(before);
		}
	};

	const uint32 own = bById ? FindTombstoneRow(Tables, Reference.Id.Guid) : InvalidRow;
	if (own == InvalidRow && Reference.Path.IsEmpty())
	{
		return found;   // an id alone says nothing to look for
	}
	Lists.Make(Tables);
	const auto findFile = [&] (FStringView Path, const hash::SContentHash& Content, const WantedEntry_D& Wanted)
	{
		if (OutTraces != nullptr)
		{
			OutTraces->push_back(Trace_D { FString(Path), Content });
		}
		const uint64 pathKey = HashPortable(Path);
		Tables.Indices.RecordsByPortablePath.ForEach(pathKey, [&] (uint32 Row)
		{
			if (Tables.Assets.File[Row] != InvalidRow
				&& EqualPortable(Tables.Paths.Get(Tables.Files.Path[Tables.Assets.File[Row]]), Path))
			{
				add(Row, Wanted, ReferenceCandidateReason_E::AtPath);
			}
			return true;
		});
		Tables.Indices.RecordsByFormerPath.ForEach(pathKey, [&] (uint32 Row)
		{
			const uint32 redirect = Tables.Assets.File[Row] != InvalidRow ? Tables.Assets.Redirect[Row] : InvalidRow;
			const SPoolRange former = redirect != InvalidRow ? Tables.Redirects.FormerPaths[redirect] : SPoolRange {};
			for (uint32 i = former.Begin; i < former.Begin + former.Count; ++i)
			{
				if (EqualPortable(Tables.Paths.Get(Tables.FormerPaths[i]), Path))
				{
					add(Row, Wanted, ReferenceCandidateReason_E::FormerPath);
				}
			}
			return true;
		});
		if (Content.IsValid())
		{
			addAlike(
				Lists.ByContent, MakeContentKey(Content), Wanted, ReferenceCandidateReason_E::Content,
				[&] (uint32 File) { return Tables.Files.ContentHash[File] == Content; });
		}
		const FStringView name = GetMountPathLeaf(Path);
		addAlike(Lists.ByFileName, HashPortable(name), Wanted, ReferenceCandidateReason_E::FileName, [&] (uint32 File)
		{
			return EqualPortable(GetMountPathLeaf(Tables.Paths.Get(Tables.Files.Path[File])), name);
		});
	};

	if (own != InvalidRow)
	{
		findFile(
			Tables.Paths.Get(Tables.Tombstones.LastPath[own]), Tables.Tombstones.Hash[own],
			WantedEntry_D { Reference.Id.SubId, ownLabel });
	}
	if (!Reference.Path.IsEmpty())
	{
		ForEachReading(Reference.Path, [&] (FStringView File, FStringView Label)
		{
			const WantedEntry_D wanted { Reference.Id.SubId, !ownLabel.IsEmpty() ? ownLabel : Label };
			// The files that are gone from there, whichever ids they had; with none, the path alone says what to look for.
			std::vector<uint32> gone;
			Lists.TombstonesByPath.ForEach(HashPortable(File), [&] (uint32 Row)
			{
				if (Row != own && EqualPortable(Tables.Paths.Get(Tables.Tombstones.LastPath[Row]), File))
				{
					gone.push_back(Row);
				}
				return true;
			});
			findFile(File, hash::SContentHash {}, wanted);
			for (const uint32 row : gone)
			{
				findFile(File, Tables.Tombstones.Hash[row], wanted);
			}
		});
	}

	// Each asset once, with its best reason; of two files with one GUID the one that the id leads to (IsPreferredGuidRow).
	const auto isPathBefore = [] (const ReferenceCandidate_D& A, const ReferenceCandidate_D& B)
	{
		const int32 exact = A.Path.View().Compare(B.Path.View());
		const int32 folded = exact != 0 ? A.Path.FoldCase().View().Compare(B.Path.FoldCase().View()) : 0;
		return folded != 0 ? folded < 0 : exact < 0;
	};
	std::sort(found.begin(), found.end(), [&] (const ReferenceCandidate_D& A, const ReferenceCandidate_D& B)
	{
		return A.Asset != B.Asset ? A.Asset < B.Asset : A.Reason != B.Reason ? A.Reason < B.Reason : isPathBefore(A, B);
	});
	const auto isSameAsset = [] (const ReferenceCandidate_D& A, const ReferenceCandidate_D& B)
	{
		return A.Asset == B.Asset;
	};
	found.erase(std::unique(found.begin(), found.end(), isSameAsset), found.end());
	std::sort(found.begin(), found.end(), [&] (const ReferenceCandidate_D& A, const ReferenceCandidate_D& B)
	{
		return A.Reason != B.Reason ? A.Reason < B.Reason : isPathBefore(A, B);
	});
	return found;
}

std::vector<ReferenceCandidate_D> FindReferenceCandidates (
	const CRegistryView& View,
	const SArchiveRef& Reference,
	reflect::TypeId Type)
{
	ReferenceCandidateLists_T lists;
	return ReferenceCandidateFinder_T(View, lists).Find(Reference, Type);
}
}
#endif
