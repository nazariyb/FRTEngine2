#include "Assets/Meta/IdLedger.h"

#include <algorithm>
#include <charconv>
#include <iterator>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Vcs/VcsFileOps.h"
#include "Assets/Vcs/VcsProvider.h"
#include "Platform/FileSystem.h"
#include "Reflect/CanonicalEmitter.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeYaml.h"
#include "Unicode/DisplayText.h"


namespace frt::assets
{
namespace
{
constexpr FStringLiteral RootKeys[] = { "FormatVersion", "Entries" };
constexpr FStringLiteral EntryKeys[] = { "Retired", "Canonical", "Kind" };
constexpr reflect::SEmitRule LedgerRules[] = {
	{ .Path = "", .KeyOrder = RootKeys, .bKeyOrderOnly = true },
	{ .Path = "Entries.*", .KeyOrder = EntryKeys, .bFlow = true, .bKeyOrderOnly = true },
};

bool Refuse (SDiagnostic* OutError, FString Message, uint32 Line = 0u, uint32 Column = 0u)
{
	if (OutError != nullptr)
	{
		*OutError = SDiagnostic {};
		OutError->Severity = ESeverity::Error;
		OutError->File = FString(IdLedgerFile);
		OutError->Line = Line;
		OutError->Column = Column;
		OutError->Message = std::move(Message);
	}
	return false;
}

[[nodiscard]] FStringLiteral GetKindName (EIdLedgerKind Kind) noexcept
{
	for (const auto& entry : enum_::TEnumTraits<EIdLedgerKind>::Entries)
	{
		if (entry.first == Kind)
		{
			return entry.second;
		}
	}
	return "Alias";
}

[[nodiscard]] std::optional<EIdLedgerKind> FindKind (FStringView Name) noexcept
{
	for (const auto& entry : enum_::TEnumTraits<EIdLedgerKind>::Entries)
	{
		if (Name == FStringView(entry.second))
		{
			return entry.first;
		}
	}
	return std::nullopt;
}

[[nodiscard]] bool IsLowerHex (FStringView Text) noexcept
{
	for (uint32 i = 0u; i < Text.Len(); ++i)
	{
		const char c = Text.GetData()[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
		{
			return false;
		}
	}
	return true;
}


// The ordering key of an entry: its Retired text, its Canonical text, its kind.
struct SSortKey
{
	FString Retired;
	FString Canonical;
	uint8 Kind = 0u;

	[[nodiscard]] bool operator< (const SSortKey& Other) const noexcept
	{
		if (Retired.View() != Other.Retired.View())
		{
			return Retired.View() < Other.Retired.View();
		}
		if (Canonical.View() != Other.Canonical.View())
		{
			return Canonical.View() < Other.Canonical.View();
		}
		return Kind < Other.Kind;
	}

	[[nodiscard]] bool operator== (const SSortKey& Other) const noexcept
	{
		return Retired.View() == Other.Retired.View() && Canonical.View() == Other.Canonical.View()
			&& Kind == Other.Kind;
	}
};


// A cheap total order on entries (ids by value, no text), for set differences; SortIdLedger's order is the file's.
struct SEntryLess
{
	[[nodiscard]] bool operator() (const SIdLedgerEntry& A, const SIdLedgerEntry& B) const noexcept
	{
		if (A.Retired != B.Retired)
		{
			return A.Retired < B.Retired;
		}
		if (A.RetiredName.View() != B.RetiredName.View())
		{
			return A.RetiredName.View() < B.RetiredName.View();
		}
		if (A.Canonical != B.Canonical)
		{
			return A.Canonical < B.Canonical;
		}
		return A.Kind < B.Kind;
	}
};


// The former names of a record's meta that find it now, as ledger entries (CollectLiveRedirects); those only the ledger
// keeps are in it already.
void AppendRecordNames (const CRegistryView& View, SRecordId Record, std::vector<SIdLedgerEntry>& Out)
{
	const SRegistryTables& tables = GetTables(View);
	View.ForEachFormerName(Record, [&] (FStringView Name, EFormerNameSource Source, bool bResolves)
	{
		if (Source == EFormerNameSource::Meta && bResolves)
		{
			SIdLedgerEntry entry;
			entry.Kind = EIdLedgerKind::FormerName;
			entry.RetiredName = FString::Format(
				"{}:{}", GetPrimaryAlias(tables.Assets.AssetType[Record.Value], tables.Assets.Type[Record.Value]),
				Name);
			entry.Canonical = SAssetId { tables.Assets.Guid[Record.Value], 0u };
			Out.push_back(std::move(entry));
		}
	});
}

// The ids a record's alias entries redirect, as ledger entries (CollectLiveRedirects).
void AppendRecordRedirects (const SRegistryTables& Tables, uint32 Row, std::vector<SIdLedgerEntry>& Out)
{
	const uint32 redirect = Tables.Assets.Redirect[Row];
	if (redirect == InvalidRow)
	{
		return;
	}
	const SGuid guid = Tables.Assets.Guid[Row];
	const SPoolRange aliases = Tables.Redirects.Aliases[redirect];
	for (uint32 i = aliases.Begin; i < aliases.Begin + aliases.Count; ++i)
	{
		const SAliasEntry& alias = Tables.AliasEntries[i];
		SIdLedgerEntry entry;
		entry.Retired = alias.Id;
		if (alias.Id.Guid != guid)
		{
			entry.Kind = EIdLedgerKind::Consolidation;
			entry.Canonical = SAssetId { guid, alias.Id.SubId };
		}
		else
		{
			const uint32 sub = FindSubEntryRow(Tables, Row, alias.TargetSub);
			entry.Kind = sub != InvalidRow && HasAnyFlags(Tables.SubEntries.Flags[sub], ERecordFlags::PinnedId)
				? EIdLedgerKind::Pin
				: EIdLedgerKind::Alias;
			entry.Canonical = SAssetId { guid, alias.TargetSub };
		}
		Out.push_back(std::move(entry));
	}
}
}


FString FormatLedgerId (const SAssetId& Id)
{
	FString text = Id.Guid.ToString();
	if (Id.SubId != 0u)
	{
		text.AppendFormat("#{:016x}", Id.SubId);
	}
	return text;
}

std::optional<SAssetId> ParseLedgerId (FStringView Text) noexcept
{
	const uint32 hash = Text.Find('#');
	const bool bSub = hash != FStringView::NotFound;
	const FStringView guidText = bSub ? Text.Left(hash) : Text;
	if (guidText.Len() != SGuid::TextLength || !IsLowerHex(guidText))
	{
		return std::nullopt;
	}
	const std::optional<SGuid> guid = SGuid::Parse(guidText);
	if (!guid.has_value() || !guid->IsValid())
	{
		return std::nullopt;
	}
	SAssetId id { *guid, 0u };
	if (bSub)
	{
		const FStringView sub = Text.RightChop(hash + 1u);
		uint64 value = 0u;
		if (sub.Len() != 16u || !IsLowerHex(sub)
			|| std::from_chars(sub.GetData(), sub.GetData() + sub.Len(), value, 16).ec != std::errc() || value == 0u)
		{
			return std::nullopt;
		}
		id.SubId = value;
	}
	return id;
}

FString FormatLedgerRetired (const SIdLedgerEntry& Entry)
{
	return Entry.Kind == EIdLedgerKind::FormerName ? Entry.RetiredName : FormatLedgerId(Entry.Retired);
}

void SortIdLedger (std::vector<SIdLedgerEntry>& Entries)
{
	std::vector<std::pair<SSortKey, SIdLedgerEntry>> keyed;
	keyed.reserve(Entries.size());
	for (SIdLedgerEntry& entry : Entries)
	{
		SSortKey key { FormatLedgerRetired(entry), FormatLedgerId(entry.Canonical), static_cast<uint8>(entry.Kind) };
		keyed.emplace_back(std::move(key), std::move(entry));
	}
	std::sort(keyed.begin(), keyed.end(), [] (const auto& A, const auto& B) { return A.first < B.first; });
	keyed.erase(
		std::unique(keyed.begin(), keyed.end(), [] (const auto& A, const auto& B) { return A.first == B.first; }),
		keyed.end());
	Entries.clear();
	for (auto& [key, entry] : keyed)
	{
		Entries.push_back(std::move(entry));
	}
}

std::vector<SIdLedgerEntry> MergeIdLedgers (std::span<const SIdLedgerEntry> A, std::span<const SIdLedgerEntry> B)
{
	std::vector<SIdLedgerEntry> merged(A.begin(), A.end());
	merged.insert(merged.end(), B.begin(), B.end());
	SortIdLedger(merged);
	return merged;
}

std::filesystem::path GetIdLedgerPath (const std::filesystem::path& Root)
{
	return Root / "Schemas" / "Ids.lock.yml";
}

bool ParseIdLedger (FStringView Bytes, SIdLedger& Out, SDiagnostic* OutError)
{
	Out.Entries.clear();
	reflect::CDataTree tree;
	SDiagnostic parseError;
	if (!reflect::ParseYaml(Bytes, tree, &parseError))
	{
		if (const uint32 conflict = FindConflictLine(Bytes); conflict != 0u)
		{
			return Refuse(OutError, FString::Format("{} {}", IdLedgerFile, DescribeConflict(conflict)), conflict, 1u);
		}
		return Refuse(
			OutError, FString::Format("{} is not YAML: {}", IdLedgerFile, parseError.Message), parseError.Line,
			parseError.Column);
	}
	const reflect::HDataNode root = tree.GetRoot();
	if (!root.IsMap())
	{
		return Refuse(OutError, FString::Format("{} holds no map", IdLedgerFile));
	}
	const reflect::HDataNode version = root.FindChild("FormatVersion");
	const std::optional<int64> number = version ? version.AsInt64() : std::nullopt;
	if (!number.has_value() || *number < 1)
	{
		return Refuse(
			OutError, FString::Format("{} has no FormatVersion", IdLedgerFile), version ? version.GetLine() : 0u);
	}
	if (*number > static_cast<int64>(IdLedgerFormatVersion))
	{
		return Refuse(
			OutError,
			FString::Format(
				"{} is FormatVersion {}, newer than this engine's {}: written by a newer engine", IdLedgerFile, *number,
				IdLedgerFormatVersion),
			version.GetLine(), version.GetColumn());
	}
	const reflect::HDataNode entries = root.FindChild("Entries");
	if (!entries || entries.IsNull())
	{
		return true;
	}
	if (!entries.IsSequence())
	{
		return Refuse(
			OutError, FString::Format("{}: Entries is not a list", IdLedgerFile), entries.GetLine(),
			entries.GetColumn());
	}
	for (const reflect::SDataChild& item : entries.GetChildren())
	{
		const reflect::HDataNode node = item.Value;
		const auto text = [&] (FStringLiteral Key) -> std::optional<FStringView>
		{
			const reflect::HDataNode child = node.IsMap() ? node.FindChild(Key) : reflect::HDataNode();
			return child && child.IsScalar() ? child.AsText() : std::nullopt;
		};
		const std::optional<FStringView> retired = text("Retired");
		const std::optional<FStringView> canonical = text("Canonical");
		const std::optional<FStringView> kindName = text("Kind");
		const std::optional<EIdLedgerKind> kind = kindName.has_value() ? FindKind(*kindName) : std::nullopt;
		const std::optional<SAssetId> canonicalId = canonical.has_value() ? ParseLedgerId(*canonical) : std::nullopt;
		if (!retired.has_value() || !canonicalId.has_value() || !kind.has_value())
		{
			return Refuse(
				OutError,
				FString::Format(
					"{}: an entry is not {{ Retired, Canonical, Kind: Alias|Pin|FormerName|Consolidation }}",
					IdLedgerFile),
				node.GetLine(), node.GetColumn());
		}
		SIdLedgerEntry entry;
		entry.Kind = *kind;
		entry.Canonical = *canonicalId;
		if (*kind == EIdLedgerKind::FormerName)
		{
			if (retired->IsEmpty() || !retired->Contains(':'))
			{
				return Refuse(
					OutError,
					FString::Format(
						"{}: a FormerName entry's Retired '{}' is no primary id (Alias:Name)", IdLedgerFile, *retired),
					node.GetLine(), node.GetColumn());
			}
			entry.RetiredName = FString(*retired);
		}
		else
		{
			const std::optional<SAssetId> retiredId = ParseLedgerId(*retired);
			if (!retiredId.has_value())
			{
				return Refuse(
					OutError,
					FString::Format(
						"{}: Retired '{}' is no id (32 hex digits, then '#' and 16 for a sub-asset or a row)",
						IdLedgerFile, *retired),
					node.GetLine(), node.GetColumn());
			}
			entry.Retired = *retiredId;
		}
		Out.Entries.push_back(std::move(entry));
	}
	SortIdLedger(Out.Entries);
	return true;
}

bool ReadIdLedger (const std::filesystem::path& Root, SIdLedger& Out, SDiagnostic* OutError)
{
	Out = SIdLedger {};
	const std::filesystem::path path = GetIdLedgerPath(Root);
	const std::optional<platform::SFileStat> stat = platform::Stat(path);
	if (!stat.has_value())
	{
		return true;
	}
	Out.bExists = true;
	FString error;
	const std::optional<std::vector<uint8>> bytes =
		stat->bDirectory ? std::nullopt : platform::ReadFileBytesUncached(path, &error);
	if (!bytes.has_value())
	{
		return Refuse(
			OutError,
			FString::Format(
				"{} cannot be read: {}", unicode::ToDisplayText(FString::FromPath(path)),
				error.IsEmpty() ? FStringView("a directory") : error.View()));
	}
	return ParseIdLedger(
		FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())), Out, OutError);
}

bool EmitIdLedger (std::span<const SIdLedgerEntry> Entries, FString& Out, SDiagnostic* OutError)
{
	std::vector<SIdLedgerEntry> sorted(Entries.begin(), Entries.end());
	SortIdLedger(sorted);

	reflect::CDataTreeBuilder builder;
	builder.BeginMap(0u, 0u);
	builder.Key("FormatVersion", 0u, 0u);
	FString version;
	version.AppendNumber(IdLedgerFormatVersion);
	builder.Scalar(version.View(), reflect::EScalarStyle::Plain, 0u, 0u);
	builder.Key("Entries", 0u, 0u);
	builder.BeginSequence(0u, 0u);
	for (const SIdLedgerEntry& entry : sorted)
	{
		// Quoted in, so an id that spells a number stays text; the emitter drops quotes nothing needs.
		builder.BeginMap(0u, 0u);
		builder.Key("Retired", 0u, 0u);
		builder.Scalar(FormatLedgerRetired(entry).View(), reflect::EScalarStyle::DoubleQuoted, 0u, 0u);
		builder.Key("Canonical", 0u, 0u);
		builder.Scalar(FormatLedgerId(entry.Canonical).View(), reflect::EScalarStyle::DoubleQuoted, 0u, 0u);
		builder.Key("Kind", 0u, 0u);
		builder.Scalar(FStringView(GetKindName(entry.Kind)), reflect::EScalarStyle::Plain, 0u, 0u);
		builder.End();
	}
	builder.End();
	builder.End();
	reflect::CDataTree tree;
	if (!builder.Finish(tree, OutError))
	{
		return false;
	}
	const reflect::SEmitPolicy policy = { .Rules = LedgerRules };
	return reflect::EmitCanonical(tree, policy, Out, OutError);
}

std::vector<SIdLedgerEntry> CollectLiveRedirects (const CRegistryView& View, std::span<const MountId> Mounts)
{
	const SRegistryTables& tables = GetTables(View);
	std::vector<SIdLedgerEntry> live;
	for (uint32 row = 0u; row < tables.Assets.File.Size(); ++row)
	{
		const uint32 file = tables.Assets.File[row];
		if (file == InvalidRow || tables.Assets.Redirect[row] == InvalidRow)
		{
			continue;
		}
		const MountId mount = tables.Folders.Mount[tables.Files.Folder[file]];
		if (std::find(Mounts.begin(), Mounts.end(), mount) != Mounts.end())
		{
			AppendRecordRedirects(tables, row, live);
			AppendRecordNames(View, SRecordId { row, static_cast<uint32>(tables.Revision) }, live);
		}
	}
	SortIdLedger(live);
	return live;
}

std::vector<SIdLedgerEntry> FindMissingLedgerEntries (std::span<const SIdLedgerEntry> Live, const SIdLedger& Ledger)
{
	// One sort of each side by value and a merge: no text formatted per comparison, no scan of the ledger per live entry.
	std::vector<SIdLedgerEntry> live(Live.begin(), Live.end());
	std::vector<SIdLedgerEntry> held(Ledger.Entries.begin(), Ledger.Entries.end());
	std::sort(live.begin(), live.end(), SEntryLess {});
	std::sort(held.begin(), held.end(), SEntryLess {});
	std::vector<SIdLedgerEntry> missing;
	std::set_difference(live.begin(), live.end(), held.begin(), held.end(), std::back_inserter(missing), SEntryLess {});
	SortIdLedger(missing);
	return missing;
}

SDiagnostic MakeIdLedgerGap (
	std::span<const SIdLedgerEntry> Missing,
	FStringView RootMountPath,
	bool bEngine,
	FStringView Failure)
{
	SDiagnostic gap;
	gap.Severity = ESeverity::Warning;
	gap.Code = Meta010;
	gap.Subject = FString(RootMountPath);
	gap.File = FString(IdLedgerFile);
	if (Missing.empty())
	{
		gap.Message = FString::Format("{} cannot be checked (Safety.IdLedger is on): {}", IdLedgerFile, Failure);
		return gap;
	}
	gap.Message = FString::Format(
		"{} lacks {} of the live aliases, row pins and former names (Safety.IdLedger is on), the first {} -> {}; run {}",
		IdLedgerFile, Missing.size(), FormatLedgerRetired(Missing[0]), FormatLedgerId(Missing[0].Canonical),
		bEngine ? FStringView("FRT.bat assets fix --engine") : FStringView("FRT.bat assets fix"));
	if (!Failure.IsEmpty())
	{
		gap.Message.AppendFormat(" (the append failed: {})", Failure);
	}
	return gap;
}

std::optional<SDiagnostic> FindIdLedgerGap (
	const CRegistryView& View,
	std::span<const MountId> Mounts,
	const SIdLedger& Ledger,
	FStringView RootMountPath,
	bool bEngine)
{
	const std::vector<SIdLedgerEntry> missing = FindMissingLedgerEntries(CollectLiveRedirects(View, Mounts), Ledger);
	if (missing.empty())
	{
		return std::nullopt;
	}
	return MakeIdLedgerGap(missing, RootMountPath, bEngine);
}

SIdLedgerUpdate UpdateIdLedger (
	const std::filesystem::path& Root,
	const CRegistryView& View,
	std::span<const MountId> Mounts,
	IVcsProvider* Provider)
{
	SIdLedgerUpdate update;
	SIdLedger ledger;
	SDiagnostic error;
	if (!ReadIdLedger(Root, ledger, &error))
	{
		update.Error = error.Message;
		return update;
	}
	return AppendIdLedger(Root, FindMissingLedgerEntries(CollectLiveRedirects(View, Mounts), ledger), Provider);
}

SIdLedgerUpdate AppendIdLedger (
	const std::filesystem::path& Root,
	std::span<const SIdLedgerEntry> Missing,
	IVcsProvider* Provider)
{
	SIdLedgerUpdate update;
	if (Missing.empty())
	{
		return update;
	}
	uint32 added = 0u;
	const auto make = [&Root, &Missing, &added] (FString& OutError) -> std::optional<FString>
	{
		SIdLedger ledger;
		SDiagnostic error;
		FString text;
		if (!ReadIdLedger(Root, ledger, &error))
		{
			OutError = error.Message;
			return std::nullopt;
		}
		const std::vector<SIdLedgerEntry> missing = FindMissingLedgerEntries(Missing, ledger);
		added = static_cast<uint32>(missing.size());
		if (missing.empty())
		{
			return std::nullopt;   // somebody else has added them all
		}
		if (!EmitIdLedger(MergeIdLedgers(ledger.Entries, missing), text, &error))
		{
			OutError = error.Message;
			return std::nullopt;
		}
		return text;
	};
	update.bWritten = AddToSharedFile(GetIdLedgerPath(Root), Provider, make, update.Error) && added != 0u;
	update.Added = update.bWritten ? added : 0u;
	return update;
}

std::vector<SIdLedgerAlias> GetLedgerAliases (const SIdLedger& Ledger)
{
	std::vector<SIdLedgerAlias> aliases;
	for (const SIdLedgerEntry& entry : Ledger.Entries)
	{
		if (entry.Kind != EIdLedgerKind::FormerName && entry.Retired.IsValid() && entry.Canonical.IsValid()
			&& entry.Retired != entry.Canonical)
		{
			aliases.push_back(SIdLedgerAlias { entry.Retired, entry.Canonical });
		}
	}
	return aliases;
}

std::vector<SIdLedgerName> GetLedgerNames (const SIdLedger& Ledger)
{
	std::vector<SIdLedgerName> names;
	for (const SIdLedgerEntry& entry : Ledger.Entries)
	{
		FStringView alias;
		FStringView name;
		FStringView row;
		if (entry.Kind == EIdLedgerKind::FormerName && entry.Canonical.IsValid()
			&& SplitPrimaryText(entry.RetiredName, alias, name, row) && row.IsEmpty())
		{
			names.push_back(SIdLedgerName { FString(alias), FString(name), entry.Canonical.Guid });
		}
	}
	return names;
}

std::optional<SRowPinFix> FindRowPinFix (const CRegistryView& View, const SDiagnostic& Problem)
{
	const std::optional<SRowPinText> text =
		Problem.Code == Ref002 ? ParseRowPinText(Problem.Message.View()) : std::nullopt;
	if (!text.has_value())
	{
		return std::nullopt;
	}
	SRowPinFix fix { FString(text->Table), FString(text->Row), text->Pin };
	const uint64 pin = fix.Pin;
	const std::optional<SRecordId> table = View.FindByPath(fix.Table.View());
	if (!table.has_value() || table->IsSubEntry())
	{
		return std::nullopt;
	}
	const std::optional<SRecordId> row = View.FindRow(*table, fix.Row.View());
	SAssetData data;
	if (!row.has_value() || !View.GetRecord(*row, data) || data.Id.SubId == pin
		|| HasAnyFlags(data.Flags, ERecordFlags::PinnedId) || View.FindRow(*table, pin).has_value())
	{
		return std::nullopt;
	}
	return fix;
}
}
