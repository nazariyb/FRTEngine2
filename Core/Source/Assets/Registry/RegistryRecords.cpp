#include "Assets/Registry/RegistryRecords.h"

#include "Assets/Meta/MetaTypes.h"
#include "Assets/Registry/RegistryTables.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
std::optional<SStoredFile> FindStoredFile (const CRegistryView& View, FStringView MountPath)
{
	const SRegistryTables& tables = GetTables(View);
	const uint32 row = FindFileRowExact(tables, MountPath);
	if (row == InvalidRow)
	{
		return std::nullopt;
	}
	SStoredFile stored;
	stored.FileRow = row;
	stored.Class = tables.Files.Class[row];
	stored.BaseClass = tables.Files.BaseClass[row];
	stored.Stat = SKnownFile { tables.Files.Size[row], tables.Files.MTime[row], tables.Files.Identity[row] };
	stored.MetaState = tables.Files.MetaState[row];
	stored.MetaHash = tables.Files.MetaHash[row];
	const uint32 record = tables.Files.Record[row];
	if (record == InvalidRow)
	{
		return stored;
	}
	const SAssetsTable& assets = tables.Assets;
	stored.Record = SRecordId { record, static_cast<uint32>(tables.Revision) };
	stored.Guid = assets.Guid[record];
	stored.Type = assets.Type[record];
	stored.AssetType = assets.AssetType[record];
	stored.Flags = assets.Flags[record] & ~ERecordFlags::HasProblems;
	const uint16 importer = assets.Importer[record];
	stored.Importer = importer < tables.Importers->size() ? (*tables.Importers)[importer].View() : FStringView();
	stored.ImportStatus = assets.ImportStatus[record];
	stored.AnalyzeStamp = assets.AnalyzeStamp[record];
	if (tables.Pending != nullptr && !tables.Pending->Entries.empty())
	{
		stored.bPendingType = FindPendingTags(tables, assets.AssetId64[record]) != nullptr;
		for (uint32 i = 0u; i < assets.NumSubs[record] && !stored.bPendingType; ++i)
		{
			stored.bPendingType = FindPendingTags(tables, tables.SubEntries.AssetId64[assets.FirstSub[record] + i]) != nullptr;
		}
	}
	// A type a module release left a stub (its table kept, Unbound): the record keeps its tags while it waits too (§5.5
	// step 4), and the Document importer, finding no bound type, would replace them with the schema-free scan's.
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	const auto isStub = [&types] (reflect::TypeId Type) { return Type != reflect::InvalidTypeId && Type < types.GetCount() && !types.IsBound(Type); };
	stored.bPendingType = stored.bPendingType || isStub(stored.Type);
	for (uint32 i = 0u; i < assets.NumSubs[record] && !stored.bPendingType; ++i)
	{
		stored.bPendingType = isStub(tables.SubEntries.Type[assets.FirstSub[record] + i]);
	}
	return stored;
}

bool RuleOutputsDiffer (const CRegistryView& View, SRecordId Record, const SEffectiveFileSettings& Settings, ERecordFlags Flags)
{
	if (!View.IsValid(Record) || Record.IsSubEntry())
	{
		return true;
	}
	const SRegistryTables& tables = GetTables(View);
	const uint32 row = Record.Value;
	if (tables.Assets.CookRule[row] != Settings.CookRule || tables.Assets.Chunk[row] != Settings.Chunk
		|| HasAnyFlags(tables.Assets.Flags[row], ERecordFlags::TypeExcluded) != HasAnyFlags(Flags, ERecordFlags::TypeExcluded))
	{
		return true;
	}
	uint32 ruleIndex = 0u;
	uint32 authoredIndex = 0u;
	bool bChanged = false;
	View.ForEachLabel(Record, [&] (FStringView Label, bool bRule)
	{
		const std::vector<FString>& expected = bRule ? Settings.RuleLabels : Settings.AuthoredLabels;
		uint32& index = bRule ? ruleIndex : authoredIndex;
		bChanged = bChanged || index >= expected.size() || expected[index].View() != Label;
		++index;
	});
	return bChanged || ruleIndex != Settings.RuleLabels.size() || authoredIndex != Settings.AuthoredLabels.size();
}

SRecordUpsert MakeRecordUpsertFromView (const CRegistryView& View, SRecordId Record, const SEffectiveFileSettings& Settings, ERecordFlags Flags)
{
	SRecordUpsert upsert;
	SAssetData data;
	if (!View.GetRecord(Record, data) || Record.IsSubEntry())
	{
		return upsert;
	}
	const SRegistryTables& tables = GetTables(View);
	const uint32 row = Record.Value;
	upsert.FileMountPath = data.MountPath;
	upsert.Guid = data.Id.Guid;
	upsert.Type = data.Type;
	upsert.AssetType = data.AssetType;
	upsert.Importer = FString(View.GetImporterName(Record));
	// The store's own marks of a pending row (SPendingTypeTags::Added) are not the producer's: it adds them again.
	upsert.Flags = Flags & ~ERecordFlags::HasProblems & ~GetPendingAddedFlags(tables.Pending.get(), data.Id64.Value);
	upsert.CookRule = Settings.CookRule;
	upsert.Chunk = Settings.Chunk;
	upsert.RuleLabels = Settings.RuleLabels;
	upsert.AuthoredLabels = Settings.AuthoredLabels;
	if (const uint32 primary = tables.Assets.PrimaryName[row]; primary != InvalidRow)
	{
		upsert.PrimaryName = FString(tables.Names.Get(primary));
	}
	upsert.ImportStatus = tables.Assets.ImportStatus[row];
	upsert.AnalyzeStamp = tables.Assets.AnalyzeStamp[row];
	View.ForEachTag(Record, [&] (FStringView Key, const STagValue& Value) { upsert.Tags.push_back(STagDecl { FString(Key), Value }); });
	if (const SPendingTypeTags::SEntry* pending = FindPendingTags(tables, data.Id64.Value))
	{
		upsert.Pending = tables.Pending->Types[pending->Type];
		upsert.Tags = pending->Tags;
	}
	// The sub-entries' columns read straight from SUBENTRY (GetRecord would build each one's "path#label" too: a 5k-row
	// table's follow-up after the deferred step reads 5,000 of them in one frame).
	const SSubEntryTable& subs = tables.SubEntries;
	upsert.SubEntries.reserve(tables.Assets.NumSubs[row]);
	View.ForEachSubEntry(Record, [&] (SRecordId Sub)
	{
		if (!View.IsValid(Sub))
		{
			return;
		}
		const uint32 sub = Sub.Value & ~SubEntryBit;
		const uint64 id64 = subs.AssetId64[sub];
		SSubEntryDecl& decl = upsert.SubEntries.emplace_back();
		decl.Label = FString(tables.Names.Get(subs.Key[sub]));
		decl.SubId = subs.SubId[sub];
		decl.Type = subs.Type[sub];
		decl.Flags = subs.Flags[sub] & ~ERecordFlags::HasProblems & ~GetPendingAddedFlags(tables.Pending.get(), id64);
		View.ForEachTag(Sub, [&] (FStringView Key, const STagValue& Value) { decl.Tags.push_back(STagDecl { FString(Key), Value }); });
		if (const SPendingTypeTags::SEntry* pending = FindPendingTags(tables, id64))
		{
			decl.Pending = tables.Pending->Types[pending->Type];
			decl.Tags = pending->Tags;
		}
	});
	View.ForEachDependency(Record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
	{
		SEdgeDecl& decl = upsert.Edges.emplace_back();
		decl.FromSub = Edge.FromSub;
		if (Edge.bGuidTarget)
		{
			decl.Target = Edge.TargetId;
		}
		(Edge.bNameTarget ? decl.TargetName : decl.TargetPath) = FString(Edge.TargetPath);
		decl.ExpectedType = Edge.ExpectedType;
		decl.Flags = Edge.Flags & ~EDepFlags::Unresolved;
		decl.FieldPath = FString(Edge.FieldPath);
	});
	View.ForEachCompanion(Record, [&] (FStringView Companion) { upsert.Companions.push_back(FString(Companion)); });
	View.ForEachAlias(Record, [&] (const SAssetId& Alias) { upsert.Aliases.push_back(Alias); });
	View.ForEachFormerPath(Record, [&] (FStringView FormerPath) { upsert.FormerPaths.push_back(FString(FormerPath)); });
	return upsert;
}

SRecordUpsert MakeRecordUpsertFromView (const CRegistryView& View, SRecordId Record)
{
	SEffectiveFileSettings stored;
	ERecordFlags flags = ERecordFlags::None;
	if (View.IsValid(Record) && !Record.IsSubEntry())
	{
		const SRegistryTables& tables = GetTables(View);
		stored.CookRule = tables.Assets.CookRule[Record.Value];
		stored.Chunk = tables.Assets.Chunk[Record.Value];
		flags = tables.Assets.Flags[Record.Value];
		View.ForEachLabel(Record, [&] (FStringView Label, bool bRule)
		{
			(bRule ? stored.RuleLabels : stored.AuthoredLabels).push_back(FString(Label));
		});
	}
	return MakeRecordUpsertFromView(View, Record, stored, flags);
}

void SetMetaRedirects (SRecordUpsert& Upsert, const SAssetMeta& Meta)
{
	Upsert.Aliases.clear();
	AppendRenamedSubAliases(Upsert.Guid, Upsert.SubEntries, Upsert.Aliases);
	for (const SGuid& alias : Meta.Aliases)
	{
		Upsert.Aliases.push_back(SAssetId { alias, 0u });
	}
	Upsert.FormerPaths = Meta.FormerPaths;
}

bool MetaRedirectsDiffer (const CRegistryView& View, SRecordId Record, const SAssetMeta& Meta)
{
	if (!View.IsValid(Record) || Record.IsSubEntry())
	{
		return true;
	}
	// The stored consolidated aliases and former paths against the meta's lists as written; a meta whose lists the
	// store normalises (a repeat, its own GUID or path) differs here every time, which costs only a re-upsert.
	uint32 alias = 0u;
	bool bDiffers = false;
	View.ForEachAlias(Record, [&] (const SAssetId& Stored)
	{
		if (Stored.SubId == 0u)
		{
			bDiffers = bDiffers || alias >= Meta.Aliases.size() || Meta.Aliases[alias] != Stored.Guid;
			++alias;
		}
	});
	uint32 former = 0u;
	View.ForEachFormerPath(Record, [&] (FStringView Stored)
	{
		bDiffers = bDiffers || former >= Meta.FormerPaths.size() || Meta.FormerPaths[former].View() != Stored;
		++former;
	});
	return bDiffers || alias != Meta.Aliases.size() || former != Meta.FormerPaths.size();
}
}
