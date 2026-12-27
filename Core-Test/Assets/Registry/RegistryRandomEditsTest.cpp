// Random edits of a small world, judged by six rules that hold after every commit, whatever the order of what came before:
// - the live store says the same as a store that adopts its exported image, and as a new store given the final records in one
//   delta: edges and what they resolve to, problems and their texts, reference tags, primary, former and retired names;
// - a record whose validators ran is flagged for a new Analyze (StaleTags, its file in RevalidateFiles) when what one of its
//   references leads to came, went or moved since the view they looked in, also when that view is some commits old, and a
//   record that passed is not flagged for less;
// - analyzing the flagged records again, until none is flagged, ends after a few rounds with every stored verdict what the
//   present view gives;
// - a validator's own lookups (validation::MakeViewLookup) find what the test says a reference leads to;
// - each reference has the missing reference problem that what it leads to gives it (REF001, REF002, REF005, REF006 for a row's
//   former key), and none has a REF001, a REF005 or such a REF006 before its process's initial scan is over;
// - an id leads where the files, their metas and the id ledgers lead it by the test's own walk of them, a chain of consolidated
//   assets to its end, a circle to nothing;
// - a record of which a reference leads elsewhere after a commit is among the changes that the commit lists;
// - after a crash the last full write and the journal give a store that says the same and flags the same records, also when the
//   processes since that write were several, each with commits that no journal holds.
// The world: tables with pinned and renamed rows, some with references of their own; models with sub-assets, some renamed, some
// images in files of their own, with a buffer beside them, now and then with labels that wait, a failed Analyze or no importer;
// images, some with a reference to a sub-asset of a model, which no validator judges; weapons that reference by id, path, label,
// name, row, former path, former name, alias and retired id, or by what is not there. What goes leaves a tombstone, or none.
// The deltas: one to four records in random order, new, edited in place, rewritten, moved, removed (with their file or
// without), re-GUIDed or made twins; the same records with other metas alone, committed again from a view some commits old and
// validated by nobody, as a scan re-evaluates them; the results of main-thread steps, each judged in the view it began with;
// and the id ledgers. The end of the initial scan, compactions, full writes, restarts and crashes come between them.
//
// A failure is replayed without steps, edits and references until nothing more can go, and what is left is printed with its
// seed. FRT_RANDOM_EDITS=<first seed>:<count>[:<steps>] runs other seeds than the few of every run, and prints one line
// each 100 seeds.
//
// Left out, because the engine says so elsewhere: the key and the candidates of a REF002, and the label of a REF005 (a restarted
// store has forgotten which key a row or a sub-asset that is gone had, RegistryStore.cpp MakeDanglingRowProblem and
// MakeLostSubAssetProblem; only that a pin it offers fits is checked), and a record
// that passed without what it names, when that comes (nobody looks again: MarkStaleValidations; the model's validator fails
// then). The references to one GUID carry the same path hint each time: the graph keeps one a target, the first it was given, so
// with several it would go by the order. A crash is a plain restart while an id ledger says anything: no journal has a ledger,
// so what a reference led to through one is not known to a replay. A name whose record shares its GUID with another file's is
// not compared with a validator's lookup, which goes on by the GUID.
//
// Left out, and tested where it says:
// - types this process lacks, and a type table dropped or refreshed between two commits (RegistryTypeTablesTest);
// - what gives a record pending labels, and what a load does meanwhile (LabelsPendingTest);
// - folder removes, a companion's own class and history, and two files whose paths differ in case alone, PATH001
//   (RegistryStoreTest);
// - a table's main-thread step, whose rows get their tags in several slices, and a record of more edges than are compared one
//   by one (ComputedTagsTest: ATableWithManyEdgesRewritesItsEdgesExactlyWhenTheirDeclarationsChange);
// - what the service makes of its scans, their batches and their order (AssetRegistryTest, ValidatorRecheckTest).
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "Assets/Documents/DocumentTestTypes.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "Assets/Meta/IdLedger.h"
#include "Assets/Pipeline/DataValidation.h"
#include "Assets/Registry/Journal.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Registry/Snapshot.h"
#include "Hash/StableHash.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::registry_test;
using namespace frt::test::documents;


namespace
{
// ---------------- The world ----------------

enum class EKind : uint8
{
	Table,
	Model,
	Weapon,
	Image
};

constexpr uint32 KindCount = 4u;

enum class EForm : uint8
{
	Id,
	Path,
	Name
};


// A reference: by id (Guid, Sub), or by Text, a path with or without a label, or an "Alias:Name[#Row]".
struct SRef
{
	FString Field;
	EForm Form = EForm::Id;
	FString Text;
	SGuid Guid;
	uint64 Sub = 0u;
	bool bHard = false;
};


// A row or a sub-asset: IdOf is the key or label whose id it keeps, empty for its own.
struct SEntry
{
	FString Key;
	FString IdOf;
	bool bPinned = false;
	bool bOtherType = false;
	int64 Value = 0;
	std::vector<SRef> Refs;
	FString File;   // a model's image that lives in this file: an entry without a build of its own
};


// The buffer beside a model that its record names (CompanionOf): with bFile the file is there too.
enum class Buffer_E : uint8
{
	None,
	Named,
	File
};


struct SRecord
{
	EKind Kind = EKind::Weapon;
	SGuid Guid;
	FString PrimaryName;
	int64 Value = 0;
	std::vector<SEntry> Entries;
	std::vector<SRef> Refs;
	std::vector<SGuid> Aliases;
	std::vector<FString> FormerPaths;
	std::vector<FString> FormerNames;
	EImportStatus Status = EImportStatus::Analyzed;
	bool bLabelsPending = false;
	Buffer_E Buffer = Buffer_E::None;
	uint32 Content = 0u;   // which bytes the file holds; 0: its hash is not known
};


using FWorld = std::map<FString, SRecord>;


// One record's change: what its path holds afterwards (nothing: removed). bReplace: the file goes and comes in one delta.
// bFileStays: a removed record's file does not go with it. bNoTombstone: nor does anything say that it was there. bMainThread: the
// validators run after the commit, in the main-thread step of the record's computed tags.
struct SEdit
{
	FString Path;
	std::optional<SRecord> Record;
	bool bReplace = false;
	bool bFileStays = false;
	bool bNoTombstone = false;
	bool bMainThread = false;
};


struct SStep
{
	std::vector<SEdit> Edits;
	bool bMetaOnly = false;   // the records are not analyzed: committed again from the older view with what a meta gives them
	std::optional<std::vector<SIdLedgerSet>> Ledgers;
	uint32 ViewAge = 0u;       // the validators of this delta's records looked in the view of so many commits ago
	bool bReanalyze = false;   // the records flagged before that view come with this delta
	bool bEndSteps = true;     // the main-thread steps that wait end after this delta, each judged in the view it began with
	bool bSettle = true;       // the flagged records are analyzed again before the next step
	bool bCompact = false;
	bool bReloadLedgers = false;   // the id ledgers are committed alone before, as they are: no journal holds that commit
	bool bSnapshot = false;        // a full write: the journal starts again at this state
	bool bRestart = false;
	bool bCrash = false;      // a restart from the last full write and the journal of the commits since
	bool bContinue = false;   // the process after the crash goes on with that journal, without a full write
	bool bEndScan = false;    // the initial scan of this process is over after this delta, unless it was already
	bool bCompareFresh = false;
};


const std::vector<FString>& PathsOf (EKind Kind)
{
	// The last table's is a weapon's too: its file changes kind in place.
	static const std::vector<FString> paths[KindCount] = {
		{
			"/Project/A/Ammo.frt", "/Project/B/Ammo.frt", "/Project/A/Perks.frt", "/Project/B/Coins.frt",
			"/Project/W/Bow.frt"
		},
		{ "/Project/A/Hero.gltf", "/Project/B/Hero.gltf", "/Project/A/Tree.gltf" },
		{
			"/Project/V/Carbine.frt", "/Project/V/Rifle.frt", "/Project/W/Rifle.frt", "/Project/W/Musket.frt",
			"/Project/W/Sniper.frt", "/Project/W/Bow.frt"
		},
		{ "/Project/T/Oak.png", "/Project/T/Elm.png", "/Project/A/Oak.png" }
	};
	return paths[static_cast<uint32>(Kind)];
}

const std::vector<FString>& NamesOf (EKind Kind)
{
	static const std::vector<FString> names[KindCount] = {
		{ "Ammo", "Perks", "Coins", "ammo" },
		{},
		{ "Carbine", "Rifle", "Musket", "rifle", "Bow" },
		{}
	};
	return names[static_cast<uint32>(Kind)];
}

FStringView AliasOf (EKind Kind)
{
	return Kind == EKind::Table ? FStringView("DataTable") : FStringView("Weapon");
}

const std::vector<FString>& KeysOf (EKind Kind)
{
	static const std::vector<FString> rows { "Rifle", "Rifle556", "Money", "Gold", "Tin", "money" };
	static const std::vector<FString> labels { "image:Oak", "image:Elm", "image:Pine", "image:oak", "mesh:Body" };
	return Kind == EKind::Table ? rows : labels;
}

bool HasEntries (EKind Kind)
{
	return Kind == EKind::Table || Kind == EKind::Model;
}

// The buffer beside a model.
FString CompanionOf (FStringView ModelPath)
{
	return FString(ModelPath.SplitLast('.').Left) + ".bin";
}

SGuid GuidOf (EKind Kind, uint32 Index)
{
	return MakeProvisionalGuid(FString::Format("guid {} {}", static_cast<uint32>(Kind), Index).View());
}

constexpr uint32 GuidCount = 5u;

// The path hint every reference by a GUID carries, a path where assets of its kind come and go: a target keeps the hint its first
// reference gave it, so two references to one id with two hints would show the order they came in.
FString HintOf (const SGuid& Guid)
{
	for (uint32 kind = 0u; kind < KindCount; ++kind)
	{
		const std::vector<FString>& paths = PathsOf(static_cast<EKind>(kind));
		for (uint32 i = 0u; i < GuidCount; ++i)
		{
			if (GuidOf(static_cast<EKind>(kind), i) == Guid)
			{
				return paths[i % paths.size()];
			}
		}
	}
	return FString();
}

// A tag's value that tells one record or entry from another, whatever Value adds.
int64 ValueOf (FStringView Path, FStringView Key, int64 Value)
{
	uint32 sum = 0u;
	for (const FStringView text : { Path, Key })
	{
		for (uint32 i = 0u; i < text.Len(); ++i)
		{
			sum = sum * 31u + static_cast<uint8>(text[i]);
		}
	}
	return static_cast<int64>(sum % 100000u) * 1000 + Value;
}

uint64 IdOfKey (EKind Kind, FStringView Key)
{
	return Kind == EKind::Table ? MakeRowId(Key) : MakeSubId(Key);
}

uint64 IdOf (EKind Kind, const SEntry& Entry)
{
	return IdOfKey(Kind, Entry.IdOf.IsEmpty() ? Entry.Key.View() : Entry.IdOf.View());
}

// ---------------- The world as a delta ----------------


struct STypes
{
	test::CScopedTestTypes Types {
		test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SGearRow>(), test::TypeDescOf<SWeaponData>()
	};
	reflect::TypeId Ammo = test::CScopedTestTypes::Find<SAmmoRow>();
	reflect::TypeId Gear = test::CScopedTestTypes::Find<SGearRow>();
	reflect::TypeId Weapon = test::CScopedTestTypes::Find<SWeaponData>();
};


SEdgeDecl MakeEdge (const STypes& Types, const SRef& Ref, uint64 FromSub, FStringView RowKey)
{
	SEdgeDecl edge;
	edge.FromSub = FromSub;
	edge.Flags = EDepFlags::Declared;
	const bool bRow = Ref.Field == "Ammo";
	if (bRow)
	{
		edge.Flags |= EDepFlags::Row;
	}
	if (Ref.bHard)
	{
		edge.Flags |= EDepFlags::Hard;
	}
	switch (Ref.Form)
	{
		case EForm::Id:
			edge.Target = SAssetId { Ref.Guid, Ref.Sub };
			edge.TargetPath = HintOf(Ref.Guid);
			break;
		case EForm::Path:
			edge.TargetPath = Ref.Text;
			edge.Flags |= EDepFlags::Path;
			break;
		case EForm::Name: edge.TargetName = Ref.Text; break;
	}
	edge.FieldPath = RowKey.IsEmpty() ? Ref.Field : FString::Format("Rows.{}.{}", RowKey, Ref.Field);
	edge.ExpectedType = bRow ? Types.Ammo : Ref.Field == "Icon" ? reflect::core_types::Get().Texture : Types.Weapon;
	return edge;
}

// The tag a reference by id has from the gatherer; those by text have theirs from the store.
void AddReferenceTag (const SRef& Ref, std::vector<STagDecl>& Out)
{
	if (Ref.Form == EForm::Id)
	{
		STagDecl tag { Ref.Field, {} };
		tag.Value.Type = Ref.Field == "Ammo" ? ETagType::RowRef : ETagType::AssetRef;
		tag.Value.Bits = MakeAssetId64(SAssetId { Ref.Guid, Ref.Sub }).Value;
		Out.push_back(std::move(tag));
	}
}

SFileUpsert MakeFileOf (const FString& Path, const SRecord& Record)
{
	SFileUpsert file = MakeFile(Path);
	const uint8 bytes[] = { static_cast<uint8>(Record.Content) };
	file.ContentHash = Record.Content != 0u ? hash::HashContent(bytes) : hash::SContentHash {};
	return file;
}

STagDecl MakeDps (const SRecord& Record)
{
	return MakeIntTag("DPS", 100 + Record.Value);
}

// What the record's meta gives it, as the registry sets it (SetMetaRedirects).
void SetRedirects (SRecordUpsert& Upsert, const SRecord& Record)
{
	Upsert.Guid = Record.Guid;
	Upsert.Aliases.clear();
	for (const SGuid& alias : Record.Aliases)
	{
		Upsert.Aliases.push_back(SAssetId { alias, 0u });
	}
	AppendRenamedSubAliases(Upsert.Guid, Upsert.SubEntries, Upsert.Aliases);
	Upsert.FormerPaths = Record.FormerPaths;
	Upsert.FormerNames = Record.FormerNames;
}

// bStepWaits: as Analyze leaves a record of a type that no worker may construct, without its computed tag.
SRecordUpsert MakeUpsert (const STypes& Types, const FString& Path, const SRecord& Record, bool bStepWaits)
{
	const auto& core = reflect::core_types::Get();
	const reflect::TypeId kinds[KindCount] = { core.DataTable, core.Model, Types.Weapon, core.Texture };
	const FStringView importers[KindCount] = { "Document", "Model.Gltf", "Document", "Texture" };
	SRecordUpsert upsert =
		MakeRecord(Path, kinds[static_cast<uint32>(Record.Kind)], importers[static_cast<uint32>(Record.Kind)]);
	upsert.Flags = (Record.Kind == EKind::Table ? ERecordFlags::Primary : ERecordFlags::None)
		| (bStepWaits ? ERecordFlags::TagsPending : ERecordFlags::None)
		| (Record.bLabelsPending ? ERecordFlags::LabelsPending : ERecordFlags::None);
	upsert.ImportStatus = Record.Status;
	if (Record.Buffer != Buffer_E::None)
	{
		upsert.Companions.push_back(CompanionOf(Path));
	}
	upsert.PrimaryName = Record.PrimaryName;
	upsert.AnalyzeStamp = 1u;
	if (Record.Kind == EKind::Table)
	{
		upsert.RowType = Types.Ammo;
	}
	else if (Record.Kind == EKind::Weapon)
	{
		upsert.Tags.push_back(MakeIntTag("Damage", ValueOf(Path, FStringView(), Record.Value)));
		if (!bStepWaits)
		{
			upsert.Tags.push_back(MakeDps(Record));
		}
	}
	else
	{
		upsert.Tags.push_back(MakeIntTag(
			Record.Kind == EKind::Model ? "MeshCount" : "Width", ValueOf(Path, FStringView(), Record.Value)));
	}
	for (const SEntry& entry : Record.Entries)
	{
		SSubEntryDecl sub;
		sub.Label = entry.Key;
		sub.SubId = IdOf(Record.Kind, entry);
		sub.Flags = entry.bPinned ? ERecordFlags::PinnedId : ERecordFlags::None;
		sub.Type = Record.Kind == EKind::Table
			? (entry.bOtherType ? Types.Gear : Types.Ammo)
			: (entry.bOtherType ? core.Mesh : core.Texture);
		sub.Tags.push_back(MakeIntTag(
			Record.Kind == EKind::Table
				? (entry.bOtherType ? "Level" : "Damage")
				: (entry.bOtherType ? "VertexCount" : "Width"),
			ValueOf(Path, entry.Key, entry.Value)));
		for (const SRef& ref : entry.Refs)
		{
			upsert.Edges.push_back(MakeEdge(Types, ref, sub.SubId, entry.Key));
			AddReferenceTag(ref, sub.Tags);
		}
		if (!entry.File.IsEmpty())   // as the glTF importer declares it: the entry names the image file's own record
		{
			upsert.Edges.push_back(
				MakePathEdge(entry.File, EDepFlags::Build | EDepFlags::Path | EDepFlags::Declared, "images"));
			upsert.Edges.back().FromSub = sub.SubId;
		}
		upsert.SubEntries.push_back(std::move(sub));
	}
	for (const SRef& ref : Record.Refs)
	{
		upsert.Edges.push_back(MakeEdge(Types, ref, 0u, FStringView()));
		if (Record.Kind != EKind::Image)   // a texture has no tag of that key
		{
			AddReferenceTag(ref, upsert.Tags);
		}
	}
	SetRedirects(upsert, Record);
	return upsert;
}

// ---------------- The validators ----------------

FString PathOfRecord (const CRegistryView& View, SRecordId Record)
{
	SAssetData data;
	return Record.IsValid() && View.GetRecord(Record, data) ? data.MountPath : FString();
}

// The record that a file has, by its path as spelled (FindRecord follows former paths and other spellings).
SRecordId RecordAt (const CRegistryView& View, FStringView Path)
{
	const std::optional<SStoredFile> file = FindStoredFile(View, Path);
	return file ? file->Record : SRecordId {};
}

// What a reference leads to in a view. By an id: the entry of the GUID's record, else the one of it that an alias of that id
// names; with no such record, what an alias gives. CompareLookups holds a validator's own lookups against it.
std::optional<SRecordId> FindLead (const CRegistryView& View, const SRef& Ref)
{
	std::optional<SRecordId> found;
	if (Ref.Form == EForm::Path)
	{
		found = View.FindByPath(Ref.Text);
	}
	else if (Ref.Form == EForm::Name)
	{
		found = View.FindPrimaryText(Ref.Text);
	}
	else
	{
		bool bOwnerRedirected = false;
		found = View.Find(SAssetId { Ref.Guid, 0u }, &bOwnerRedirected);
		if (Ref.Sub != 0u)
		{
			const std::optional<SRecordId> owner = bOwnerRedirected ? std::nullopt : found;
			found.reset();
			const auto find = [&] (SRecordId Owner, uint64 SubId)
			{
				View.ForEachSubEntry(Owner, [&] (SRecordId Sub)
				{
					SAssetData data;
					if (View.GetRecord(Sub, data) && data.Id.SubId == SubId)
					{
						found = Sub;
					}
				});
			};
			if (owner)
			{
				find(*owner, Ref.Sub);
			}
			uint32 aliased = InvalidRow;
			uint64 aliasedSub = 0u;
			if (!found && ResolveAlias(GetTables(View), SAssetId { Ref.Guid, Ref.Sub }, aliased, aliasedSub)
				&& (!owner || owner->Value == aliased))
			{
				find(SRecordId { aliased, static_cast<uint32>(View.GetRevision()) }, aliasedSub);
			}
		}
	}
	return found;
}

// As "path#id"; empty for nothing.
FString LeadOf (const CRegistryView& View, const SRef& Ref)
{
	const std::optional<SRecordId> found = FindLead(View, Ref);
	SAssetData data;
	if (!found || !View.GetRecord(*found, data))
	{
		return FString();
	}
	return FString::Format("{}#{:016x}", PathOfRecord(View, View.GetOwner(*found)), data.Id.SubId);
}

/**
 * What a validator finds by the reference (validation::MakeViewLookup: it has the 64 bits of an asset's id, a row's id or key)
 * against FindLead: the row's id and each tag, whose value tells the entries of the world apart. Empty when they are the same.
 * A path is no lookup's argument.
 */
FString CompareLookups (const CRegistryView& View, const SRef& Ref)
{
	if (Ref.Form == EForm::Path)
	{
		return {};
	}
	const reflect::SValidateLookup lookup = validation::MakeViewLookup(View);
	const std::optional<SRecordId> lead = FindLead(View, Ref);
	SAssetData data;
	const uint64 leadSub = lead && View.GetRecord(*lead, data) ? data.Id.SubId : 0u;
	FString out;
	const auto compareRow = [&] (SAssetId64 Asset, FStringView Key, uint64 RowId)
	{
		uint64 row = 0u;
		if (!lookup.FindRow(lookup.Context, Asset, Key, RowId, &row))
		{
			row = 0u;
		}
		if (row != leadSub)
		{
			out += FString::Format("FindRow gives {:016x}, not {:016x}; ", row, leadSub);
		}
	};
	const auto compareTags = [&] (SAssetId64 Asset, uint64 RowId)
	{
		for (const FStringView key : {
			FStringView("Damage"), FStringView("Level"), FStringView("Width"), FStringView("VertexCount"),
			FStringView("MeshCount")
		})
		{
			STagValue wanted;
			const bool bWanted = lead && View.GetTag(*lead, key, wanted);
			reflect::SComputedValue value;
			const bool bGot = lookup.GetTag(lookup.Context, Asset, RowId, key, &value);
			if (bGot != bWanted || (bGot && value.Bits != wanted.Bits))
			{
				out += FString::Format(
					"GetTag {} gives {}, not {}; ", key, bGot ? static_cast<int64>(value.Bits) : -1,
					bWanted ? static_cast<int64>(wanted.Bits) : -1);
			}
		}
	};
	if (Ref.Form == EForm::Id)
	{
		const SAssetId64 asset = MakeAssetId64(SAssetId { Ref.Guid, 0u });
		if (Ref.Sub != 0u)
		{
			compareRow(asset, FStringView(), Ref.Sub);
			compareTags(asset, Ref.Sub);
		}
		if (Ref.Field != "Ammo")
		{
			compareTags(MakeAssetId64(SAssetId { Ref.Guid, Ref.Sub }), 0u);
		}
		return out;
	}
	FStringView alias;
	FStringView name;
	FStringView key;
	SAssetId64 asset;
	if (SplitPrimaryText(Ref.Text, alias, name, key) && lookup.FindPrimary(lookup.Context, alias, name, &asset))
	{
		const std::optional<SRecordId> named = View.FindPrimary(alias, name);
		if (View.GetRecord(*named, data) && View.Find(SAssetId { data.Id.Guid, 0u }) != named)
		{
			return {};   // the id it gives is another file's too, and leads to that one
		}
		if (!key.IsEmpty())
		{
			compareRow(asset, key, 0u);
		}
		else
		{
			compareTags(asset, 0u);
		}
	}
	else if (lead)
	{
		out += "FindPrimary gives nothing; ";
	}
	return out;
}

// Calls Visit(reference, its field path).
template <typename TVisit>
void ForEachRef (const SRecord& Record, TVisit&& Visit)
{
	for (const SRef& ref : Record.Refs)
	{
		Visit(ref, ref.Field);
	}
	for (const SEntry& entry : Record.Entries)
	{
		for (const SRef& ref : entry.Refs)
		{
			Visit(ref, FString::Format("Rows.{}.{}", entry.Key, ref.Field));
		}
	}
}

// The same for the references whose source runs validators: a weapon's, an ammo row's.
template <typename TVisit>
void ForEachJudgedRef (const SRecord& Record, TVisit&& Visit)
{
	if (Record.Kind != EKind::Image)
	{
		ForEachRef(Record, std::forward<TVisit>(Visit));
	}
}

// The validator: a reference that leads nowhere fails, and so does one that leads to one of a third of the places there are.
std::vector<SDiagnostic> Judge (const CRegistryView& View, const FString& Path, const SRecord& Record)
{
	std::vector<SDiagnostic> problems;
	ForEachJudgedRef(Record, [&] (const SRef& Ref, const FString& FieldPath)
	{
		const FString lead = LeadOf(View, Ref);
		uint32 sum = 0u;
		for (uint32 i = 0u; i < lead.Len(); ++i)
		{
			sum = sum * 31u + static_cast<uint8>(lead[i]);
		}
		if (lead.IsEmpty() || sum % 3u == 0u)
		{
			problems.push_back(SDiagnostic {
				ESeverity::Error, Data007, Path, FString(), 0u, 0u, FieldPath,
				lead.IsEmpty() ? FString("leads nowhere") : FString::Format("does not like {}", lead)
			});
		}
	});
	return problems;
}

FString TextOf (const std::vector<SDiagnostic>& Problems)
{
	FString text;
	for (const SDiagnostic& problem : Problems)
	{
		text += problem.FieldPath + " " + problem.Message + "; ";
	}
	return text.IsEmpty() ? FString("passes") : text;
}

// ---------------- Where an id leads, and what a reference that leads nowhere gets ----------------


// What an id leads to by the files, their metas and the id ledgers alone. No file: nowhere. bThere: the file has the entry too.
struct Walked_D
{
	FString File;
	uint64 Sub = 0u;
	bool bThere = false;
};


bool HasIdOf (const SRecord& Record, uint64 SubId)
{
	return std::any_of(
		Record.Entries.begin(), Record.Entries.end(),
		[&] (const SEntry& Entry) { return IdOf(Record.Kind, Entry) == SubId; });
}

// The first file of a GUID, as the store prefers them (World is in the order of the files).
FWorld::const_iterator FindHolder (const FWorld& World, const SGuid& Guid)
{
	return std::find_if(World.begin(), World.end(), [&] (const auto& Entry) { return Entry.second.Guid == Guid; });
}

/**
 * The walk of an id whose GUID a file has ends there. One that no file has goes on: to the file whose meta lists it, else by the
 * last line of the ledgers that leads somewhere, else, for an entry, to the entry of that id of what its asset as a whole was made
 * into, and on from there. Via: the ids that the walk came through, so a circle leads nowhere.
 */
Walked_D Walk (
	const FWorld& World,
	const std::set<std::pair<SAssetId, SAssetId>>& Lines,
	const SAssetId& Id,
	std::vector<SAssetId> Via = {})
{
	if (std::find(Via.begin(), Via.end(), Id) != Via.end() || Via.size() >= 32u)
	{
		return {};
	}
	Via.push_back(Id);
	if (const auto holder = FindHolder(World, Id.Guid); holder != World.end())
	{
		return Walked_D { holder->first, Id.SubId, Id.SubId == 0u || HasIdOf(holder->second, Id.SubId) };
	}
	Walked_D last;
	SAssetId by;   // where the line that counts leads first
	const auto follow = [&] (const SAssetId& Retired)
	{
		for (const auto& [retired, canonical] : Lines)
		{
			const Walked_D line = retired == Retired ? Walk(World, Lines, canonical, Via) : Walked_D {};
			if (!line.File.IsEmpty() && (line.bThere || !last.bThere))
			{
				last = line;
				by = canonical;
			}
		}
	};
	if (Id.SubId != 0u)
	{
		follow(Id);
		if (last.bThere)
		{
			return last;
		}
	}
	for (const auto& [path, record] : World)
	{
		if (std::find(record.Aliases.begin(), record.Aliases.end(), Id.Guid) != record.Aliases.end())
		{
			return Walked_D { path, Id.SubId, Id.SubId == 0u || HasIdOf(record, Id.SubId) };
		}
	}
	const Walked_D lost = std::exchange(last, Walked_D {});
	follow(SAssetId { Id.Guid, 0u });
	if (Id.SubId != 0u && !last.File.IsEmpty())
	{
		last = Walk(World, Lines, SAssetId { by.Guid, Id.SubId }, Via);
	}
	return last.File.IsEmpty() ? lost : last;
}

// "path#id" of what a lookup by the id has to find; empty for nothing.
FString LeadOfId (const FWorld& World, const std::set<std::pair<SAssetId, SAssetId>>& Lines, const SAssetId& Id)
{
	Walked_D lead = Walk(World, Lines, Id);
	const auto holder = FindHolder(World, Id.Guid);
	if (holder != World.end() && !lead.bThere)
	{
		// The file that has the GUID answers for its own entries alone: one whose key gives the id and that kept another, else what
		// a line of the ledgers made of it.
		lead = Walked_D {};
		for (const SEntry& entry : holder->second.Entries)
		{
			if (IdOfKey(holder->second.Kind, entry.Key) == Id.SubId)
			{
				lead = Walked_D { holder->first, IdOf(holder->second.Kind, entry), true };
			}
		}
		if (!lead.bThere)
		{
			for (const auto& [retired, canonical] : Lines)
			{
				if (const Walked_D line = retired == Id ? Walk(World, Lines, canonical, { Id }) : Walked_D {};
					line.bThere || !lead.bThere)
				{
					lead = line.File.IsEmpty() ? lead : line;
				}
			}
			if (lead.File != holder->first)
			{
				lead = Walked_D {};
			}
		}
	}
	return lead.bThere ? FString::Format("{}#{:016x}", lead.File, lead.Sub) : FString();
}

// The missing reference problem that a reference has once the initial scan is over; 0 for none.
uint32 CodeOf (const CRegistryView& View, const FWorld& World, const SRef& Ref)
{
	const SRegistryTables& tables = GetTables(View);
	const auto upToDate = [&] (SRecordId Record)   // whether the labels of the record's file are known
	{
		const SRecord& record = World.at(PathOfRecord(View, Record));
		return record.Status == EImportStatus::Analyzed && !record.bLabelsPending;
	};
	const uint32 label = Ref.Text.Find('#');
	if (const std::optional<SRecordId> lead = FindLead(View, Ref))
	{
		const SRecordId owner = View.GetOwner(*lead);
		SAssetData data;
		if (owner != *lead && View.GetRecord(*lead, data))
		{
			for (const SEntry& entry : World.at(PathOfRecord(View, owner)).Entries)
			{
				if (data.Name == entry.Key && !entry.File.IsEmpty() && data.Name.StartsWith("image:"))
				{
					return upToDate(owner) ? kRef005 : 0u;
				}
			}
		}
		SDiagnostic notice;
		(void)(Ref.Form == EForm::Path ? View.FindByPath(Ref.Text, nullptr, &notice) : std::nullopt);
		return notice.Message.Contains("former key") ? Ref006 : 0u;
	}
	std::optional<SRecordId> file;
	if (Ref.Form == EForm::Id)
	{
		file = View.Find(SAssetId { Ref.Guid, 0u });
		uint32 row = InvalidRow;
		uint64 sub = 0u;
		if (FindHolder(World, Ref.Guid) == World.end()
			&& ResolveAlias(tables, SAssetId { Ref.Guid, Ref.Sub }, row, sub))
		{
			file = SRecordId { row, static_cast<uint32>(View.GetRevision()) };
		}
	}
	else if (label != FStringView::NotFound)
	{
		const FStringView text = Ref.Text.View().Left(label);
		file = Ref.Form == EForm::Path ? View.FindByPath(text) : View.FindPrimaryText(text);
	}
	if (file)
	{
		return Ref.Field == "Ammo" ? Ref002 : upToDate(*file) ? kRef005 : 0u;
	}
	const std::optional<SStoredFile> stored =
		Ref.Form == EForm::Path ? FindStoredFile(View, Ref.Text) : std::optional<SStoredFile>();
	return stored && stored->Class == EFileClass::Companion ? 0u : kRef001;
}

// ---------------- What a store says ----------------

// Everything that one store is compared with another by, as text. StaleTags is what a commit's past leaves, and TagsPending
// what no image keeps, so they are no part of it.
FString Describe (const CRegistryView& View)
{
	FString text = Dump(View, EDumpFlags::NoFolders | EDumpFlags::NoProblems);
	for (const FString& flag : { FString("StaleTags"), FString("TagsPending") })
	{
		text.ReplaceInline("|" + flag, "");
		text.ReplaceInline(flag + "|", "");
		text.ReplaceInline("flags=" + flag, "flags=-");
	}
	const auto line = [&] (const FString& Line)
	{
		text += Line;
		text += '\n';
	};

	std::vector<FString> facts;
	View.ForEachProblem([&] (FStringView Subject, EProblemSource Source, const SDiagnostic& Diagnostic)
	{
		FString message = Diagnostic.Message;
		if (Diagnostic.Code == Ref002)
		{
			message.LeftInline(message.Find('#'));   // without the key and the candidates (the file's head)
		}
		if (Diagnostic.Code == kRef005 && message.Contains(" has no sub-asset "))
		{
			message.LeftInline(message.Find(" has no sub-asset "));   // without the label
		}
		facts.push_back(FString::Format(
			"problem {} {} {} {} {}: {}", Subject, static_cast<uint32>(Source), FormatDiagnosticCode(Diagnostic.Code),
			static_cast<uint32>(Diagnostic.Severity), Diagnostic.FieldPath, message));
	});
	View.ForEachRecord([&] (SRecordId Record)
	{
		const FString path = PathOfRecord(View, Record);
		View.ForEachDependency(Record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
		{
			facts.push_back(FString::Format(
				"edge {} {} '{}' {{{}}}#{:016x} -> {}#{:016x}{}{}", PathOfRecord(View, Edge.From), Edge.FieldPath,
				Edge.TargetPath, Edge.TargetId.Guid.ToString(), Edge.TargetId.SubId,
				Edge.To.IsValid() ? PathOfRecord(View, Edge.To) : FString("nothing"), Edge.TargetSub,
				Edge.bRedirected ? " redirected" : "", Edge.bAmbiguous ? " ambiguous" : ""));
		});
		const auto tags = [&] (SRecordId Tagged)
		{
			View.ForEachTag(Tagged, [&] (FStringView Key, const STagValue& Value)
			{
				facts.push_back(FString::Format(
					"tag {} {} {} {:016x} '{}'", PathOfRecord(View, Tagged), Key, static_cast<uint32>(Value.Type),
					Value.Bits, Value.Text));
			});
		};
		tags(Record);
		View.ForEachSubEntry(Record, [&] (SRecordId Sub)
		{
			tags(Sub);
			facts.push_back(FString::Format("referrers {} {}", PathOfRecord(View, Sub), View.GetRowReferrerCount(Sub)));
		});
		View.ForEachFormerName(Record, [&] (FStringView Name, EFormerNameSource Source, bool bResolves)
		{
			facts.push_back(
				FString::Format("former name {} '{}' {} {}", path, Name, static_cast<uint32>(Source), bResolves));
		});
	});
	View.ForEachRetiredId([&] (const SAssetId& Id)
	{
		const std::optional<SRecordId> record = View.Find(Id);
		facts.push_back(FString::Format(
			"retired {{{}}}#{:016x} -> {}", Id.Guid.ToString(), Id.SubId,
			record ? PathOfRecord(View, *record) : FString("nothing")));
	});
	std::sort(facts.begin(), facts.end());
	for (const FString& fact : facts)
	{
		text += fact;
		text += '\n';
	}

	for (const EKind kind : { EKind::Table, EKind::Weapon })
	{
		for (const FString& name : NamesOf(kind))
		{
			SDiagnostic notice;
			const std::optional<SRecordId> record = View.FindPrimary(AliasOf(kind), name, &notice);
			line(FString::Format(
				"name {}:{} -> {} {}", AliasOf(kind), name, record ? PathOfRecord(View, *record) : FString("nothing"),
				notice.Message));
		}
	}
	for (const EKind kind : { EKind::Table, EKind::Model, EKind::Weapon, EKind::Image })
	{
		for (const FString& path : PathsOf(kind))
		{
			SDiagnostic notice;
			const std::optional<SRecordId> record = View.FindByPath(path, nullptr, &notice);
			line(FString::Format(
				"path {} -> {} {}", path, record ? PathOfRecord(View, *record) : FString("nothing"), notice.Message));
		}
	}
	return text;
}

// The lines only one of the two texts has.
FString DifferenceOf (FStringView Live, FStringView Other, FStringView OtherName)
{
	const auto lines = [] (FStringView Text)
	{
		std::vector<FStringView> out;
		for (const FStringView line : Text.Lines())
		{
			out.push_back(line);
		}
		return out;
	};
	const std::vector<FStringView> live = lines(Live);
	const std::vector<FStringView> other = lines(Other);
	FString out;
	uint32 count = 0u;
	const auto only =
		[&] (const std::vector<FStringView>& Of, const std::vector<FStringView>& Without, FStringView Name)
	{
		for (const FStringView text : Of)
		{
			if (std::count(Of.begin(), Of.end(), text) != std::count(Without.begin(), Without.end(), text)
				&& ++count <= 16u)
			{
				out.AppendFormat("    {}: {}\n", Name, text);
			}
		}
	};
	only(live, other, "live");
	only(other, live, OtherName);
	return out;
}

// ---------------- A run ----------------


struct SFailure
{
	size_t Step = 0u;
	FString Kind;   // what a shorter script must still fail by
	FString Text;
};


// A commit as its process journaled it.
struct SJournaled
{
	uint64 Revision = 0u;
	SRegistryDelta Delta;
	uint32 Seen = 0u;      // how many of the journal's commits its validators' view held (SJournalContents::ValidatedAfter)
	bool bStart = false;   // another process's first one
};


class CRun
{
public:
	explicit CRun (const STypes& InTypes)
		: Types(InTypes)
		, Store(std::make_unique<CRegistryStore>())
	{
		Store->Commit(MakeMountsDelta());
		History.push_back(Store->Acquire());
		WriteSnapshot();
	}

	std::optional<SFailure> Play (const std::vector<SStep>& Steps)
	{
		for (size_t i = 0u; i < Steps.size() && !Failure; ++i)
		{
			Step = i;
			Apply(Steps[i]);
		}
		return Failure;
	}

private:
	void Fail (FString Kind, FString Text)
	{
		if (!Failure)
		{
			Failure = SFailure { Step, std::move(Kind), std::move(Text) };
		}
	}

	// The view of so many commits ago, or the first one since that knows a record's last commit.
	std::shared_ptr<const CRegistryView> ViewOf (uint32 Age) const
	{
		return History[History.size() - 1u - (std::min)(static_cast<size_t>(Age), History.size() - 1u)];
	}

	// As its Analyze gives it; bMainThread: without what a main-thread step adds, the validators' verdict too.
	void AddRecord (
		SRegistryDelta& Delta,
		const FString& Path,
		const std::shared_ptr<const CRegistryView>& View,
		bool bMainThread = false)
	{
		const SRecord& record = World.at(Path);
		Delta.FileUpserts.push_back(MakeFileOf(Path, record));
		if (const FString buffer = CompanionOf(Path);
			record.Buffer == Buffer_E::File && BareFiles.emplace(buffer, EFileClass::Unclaimed).second)
		{
			Delta.FileUpserts.push_back(MakeFile(buffer, 100u, EFileClass::Unclaimed));
		}
		Delta.RecordUpserts.push_back(MakeUpsert(Types, Path, record, bMainThread));
		Verdicts[Path] = bMainThread ? std::vector<SDiagnostic>() : Judge(*View, Path, record);
		JudgedIn[Path] = View;
		AnalyzedIn[Path] = View->GetRevision();
		WrittenAt[Path] = Store->GetRevision() + 1u;
		Waiting.erase(Path);
		if (bMainThread)
		{
			Waiting[Path] = nullptr;
		}
		Delta.Problems.push_back(SProblemsSet { Path, EProblemSource::Analyze, Verdicts[Path] });
	}

	// As a scan commits a record whose meta or rules changed and whose file did not (CAssetRegistry's conversion): from the
	// view the scan began with, the record's later marks kept. Nothing validates it.
	void AddReEvaluated (SRegistryDelta& Delta, const FString& Path, const SRecord& Meta, const CRegistryView& View)
	{
		SRecord& record = World.at(Path);
		record.Guid = Meta.Guid;
		record.Aliases = Meta.Aliases;
		record.FormerPaths = Meta.FormerPaths;
		record.FormerNames = Meta.FormerNames;
		SRecordUpsert upsert = MakeRecordUpsertFromView(View, RecordAt(View, Path));
		SetRedirects(upsert, record);
		KeepLiveState(Store->Live(), upsert);
		Delta.FileUpserts.push_back(MakeFileOf(Path, record));
		Delta.RecordUpserts.push_back(std::move(upsert));
		WrittenAt[Path] = Store->GetRevision() + 1u;
	}

	// What a removed file's producer says was there (CAssetRegistry's MakeTombstone).
	void AddTombstone (SRegistryDelta& Delta, const FString& Path) const
	{
		const SRecord& record = World.at(Path);
		const hash::SContentHash content = MakeFileOf(Path, record).ContentHash.value_or(hash::SContentHash {});
		Delta.Tombstones.push_back(STombstone { record.Guid, Path, content, {}, 1 });
	}

	void Forget (const FString& Path)
	{
		World.erase(Path);
		Verdicts.erase(Path);
		Waiting.erase(Path);
	}

	// Whether Record, which a delta brings without knowing its file's labels, keeps those that the record of its asset had there
	// (CRegistryStore's KeepLabelsOfPendingResults). One that this delta moves keeps them too, spelled at its new path, which is
	// LabelsPendingTest's: here it knows them.
	static bool KeepLabels (const FWorld& Before, const FString& Path, SRecord& Record)
	{
		if (!Record.bLabelsPending || !Record.Entries.empty())
		{
			return false;
		}
		const auto there = Before.find(Path);
		if (there == Before.end())
		{
			Record.bLabelsPending = FindHolder(Before, Record.Guid) == Before.end();
			return false;
		}
		if (there->second.Guid == Record.Guid)
		{
			Record.Entries = there->second.Entries;
		}
		return !Record.Entries.empty();
	}

	void Apply (const SStep& InStep)
	{
		if (InStep.bCompact)
		{
			Store->CompactTables();
		}
		if (InStep.bSnapshot)
		{
			WriteSnapshot();
		}
		if (InStep.bCrash && !bLedgers)
		{
			Crash(InStep.bContinue);
		}
		else if (InStep.bRestart || InStep.bCrash)
		{
			Restart();
		}
		if (InStep.bReloadLedgers)
		{
			SRegistryDelta reload;
			reload.IdLedgers = Ledgers;
			Commit(std::move(reload));
		}
		// A record's Analyze never commits after one that began later (CAssetRegistry drops its result), and a scan that commits
		// it as its view has it began after its last commit (a mount has one at a time).
		uint64 oldest = ViewOf(InStep.ViewAge)->GetRevision();
		for (const SEdit& edit : InStep.Edits)
		{
			const auto& known = InStep.bMetaOnly ? WrittenAt : AnalyzedIn;
			const auto last = known.find(edit.Path);
			oldest = (std::max)(oldest, last != known.end() ? last->second : 0u);
		}
		const std::shared_ptr<const CRegistryView> view = *std::find_if(
			History.begin(), History.end() - 1,
			[&] (const std::shared_ptr<const CRegistryView>& View) { return View->GetRevision() >= oldest; });
		SRegistryDelta delta;
		if (!InStep.bMetaOnly)
		{
			delta.ValidatedAtRevision = view->GetRevision();
			delta.ValidatedIn = view;
		}
		std::set<FString> brought;
		const FWorld before = World;
		for (const SEdit& edit : InStep.Edits)
		{
			const bool bThere = World.contains(edit.Path);
			if (bThere && !edit.Record && !edit.bNoTombstone)
			{
				AddTombstone(delta, edit.Path);
			}
			if (InStep.bMetaOnly && edit.Record)
			{
				if (bThere)
				{
					AddReEvaluated(delta, edit.Path, *edit.Record, *view);
				}
				continue;
			}
			if (bThere && !edit.Record && edit.bFileStays)
			{
				delta.RecordRemoves.push_back(edit.Path);
				BareFiles.emplace(edit.Path, EFileClass::Asset);
			}
			else if (bThere && (!edit.Record || edit.bReplace))
			{
				delta.FileRemoves.push_back(edit.Path);
				delta.ProblemClears.push_back(SProblemsClear { edit.Path, EProblemSource::Analyze });
			}
			if (!edit.Record)
			{
				Forget(edit.Path);
				continue;
			}
			SRecord& record = World[edit.Path] = *edit.Record;
			const bool bKept = KeepLabels(before, edit.Path, record);
			BareFiles.erase(edit.Path);
			brought.insert(edit.Path);
			AddRecord(delta, edit.Path, view, edit.bMainThread);
			if (bKept)
			{
				SRecord asAnalyzed = record;
				asAnalyzed.Entries.clear();
				delta.RecordUpserts.back() = MakeUpsert(Types, edit.Path, asAnalyzed, edit.bMainThread);
			}
		}
		if (InStep.bReanalyze && !InStep.bMetaOnly)
		{
			for (const auto& [path, revision] : FlaggedAt)
			{
				if (World.contains(path) && !brought.contains(path) && revision <= view->GetRevision())
				{
					AddRecord(delta, path, view);
				}
			}
		}
		if (InStep.Ledgers)
		{
			Ledgers = *InStep.Ledgers;
			bLedgers = bLedgers || HasLedgers();
			delta.IdLedgers = Ledgers;
		}
		Commit(
			std::move(delta),
			std::any_of(InStep.Edits.begin(), InStep.Edits.end(), [] (const SEdit& Edit) { return Edit.bReplace; }));
		if (InStep.bEndSteps)
		{
			EndSteps();
		}
		if (InStep.bEndScan)
		{
			EndScan();
		}
		CompareWithAdopted();
		if (InStep.bCompareFresh)
		{
			CompareWithFresh();
		}
		if (InStep.bSettle)
		{
			Settle();
		}
	}

	// The main-thread steps that wait, as CAssetRegistry commits them: those that began in one view together, and none of a record
	// flagged since (its Analyze to come brings another).
	void EndSteps ()
	{
		while (!Waiting.empty() && !Failure)
		{
			const std::shared_ptr<const CRegistryView> began = std::min_element(
				Waiting.begin(), Waiting.end(), [] (const auto& A, const auto& B)
			{
				return A.second->GetRevision() < B.second->GetRevision();
			})->second;
			SRegistryDelta delta;
			delta.ValidatedAtRevision = began->GetRevision();
			delta.ValidatedIn = began;
			for (auto it = Waiting.begin(); it != Waiting.end();)
			{
				if (it->second != began)
				{
					++it;
					continue;
				}
				const FString path = it->first;
				it = Waiting.erase(it);
				SAssetData data;
				if (!Store->Live().GetRecord(RecordAt(Store->Live(), path), data)
					|| HasAnyFlags(data.Flags, ERecordFlags::StaleTags))
				{
					continue;
				}
				SComputedTagsSet& computed = delta.ComputedTags.emplace_back();
				computed.FileMountPath = path;
				computed.Type = Types.Weapon;
				computed.Tags = { MakeDps(World.at(path)) };
				Verdicts[path] = Judge(*began, path, World.at(path));
				JudgedIn[path] = began;
				delta.Problems.push_back(SProblemsSet { path, EProblemSource::Analyze, Verdicts[path] });
			}
			if (!delta.ComputedTags.empty())
			{
				Commit(std::move(delta));
			}
		}
	}

	// The initial scan of this process is over: a commit of the store's own, which no journal holds.
	void EndScan ()
	{
		const uint64 before = Store->GetRevision();
		Store->CompleteInitialScan();
		if (Store->GetRevision() != before)
		{
			AddView();
		}
		CheckCodes(Store->Live());
	}

	void Commit (SRegistryDelta&& Delta, bool bReplaced = false)
	{
		std::vector<SIdLedgerSet> ledgers = std::exchange(Delta.IdLedgers, {});
		if (!Delta.IsEmpty())   // as CAssetRegistry: a delta of id ledgers alone is not journaled
		{
			const uint32 before = static_cast<uint32>(Journal.size());
			const auto held = Delta.ValidatedIn != nullptr ? Held.find(Delta.ValidatedIn->GetRevision()) : Held.end();
			Journal.push_back(SJournaled {
				Store->GetRevision() + 1u, Delta,
				Delta.ValidatedIn == nullptr ? before : held != Held.end() ? held->second : ViewBeforeJournal
			});
		}
		Delta.IdLedgers = std::move(ledgers);
		Store->Commit(std::move(Delta));
		const CRegistryView& live = Store->Live();
		for (const FString& path : Store->GetLastCommitStats().RevalidateFiles)
		{
			// A record that passed is flagged for a change of what a reference of its leads to, no less. (A file that went and
			// came in one delta is another record to the store, so its referrers are.) One whose main-thread step is under way
			// counts as what the step will find.
			const auto step = Waiting.find(path);
			const bool bUnderWay = step != Waiting.end() && step->second != nullptr;
			const CRegistryView& judged = bUnderWay ? *step->second : *JudgedIn[path];
			bool bMoved = bReplaced || !World.contains(path) || FlaggedAt.contains(path)
				|| !(bUnderWay ? Judge(judged, path, World[path]) : Verdicts[path]).empty();
			if (!bMoved)
			{
				ForEachJudgedRef(World[path], [&] (const SRef& Ref, const FString&)
				{
					bMoved = bMoved || LeadOf(judged, Ref) != LeadOf(live, Ref);
				});
			}
			if (!bMoved)
			{
				Fail(
					"needless",
					path + " passed, and every reference of it leads where it led, yet it is analyzed again\n");
			}
		}
		std::map<FString, uint64> flagged;
		for (const auto& [path, record] : World)
		{
			SAssetData data;
			if (!live.GetRecord(RecordAt(live, path), data))
			{
				Fail("missing", path + " has no record\n");
				return;
			}
			ForEachJudgedRef(record, [&] (const SRef& Ref, const FString& FieldPath)
			{
				if (const FString different = CompareLookups(live, Ref); !different.IsEmpty())
				{
					Fail(
						"lookup differs",
						path + " " + FieldPath + ", which leads to '" + LeadOf(live, Ref) + "': " + different + "\n");
				}
			});
			const std::vector<FString>& listed = Store->GetLastCommitStats().RevalidateFiles;
			const bool bListed = std::find(listed.begin(), listed.end(), path) != listed.end();
			if (HasAnyFlags(data.Flags, ERecordFlags::StaleTags))
			{
				const auto before = FlaggedAt.find(path);
				if (!bListed && before == FlaggedAt.end())
				{
					Fail("unlisted", path + " is flagged and no file to analyze again\n");
				}
				flagged[path] = bListed || before == FlaggedAt.end() ? live.GetRevision() : before->second;
				continue;
			}
			if (HasAnyFlags(data.Flags, ERecordFlags::TagsPending) != Waiting.contains(path))
			{
				Fail(
					"step",
					path + (Waiting.contains(path)
						? " waits for its main-thread step no more\n"
						: " waits for a main-thread step that ended\n"));
			}
			if (Waiting.contains(path))
			{
				continue;   // nothing validated it yet
			}
			const FString present = TextOf(Judge(live, path, record));
			const FString stored = TextOf(Verdicts[path]);
			if (present != stored)
			{
				Fail(
					"unflagged",
					path + " is not analyzed again\n    stored: " + stored + "\n    now:    " + present + "\n");
			}
		}
		FlaggedAt = std::move(flagged);
		CheckPins(live);
		CheckCodes(live);
		CheckIds(live);
		CheckListed(live);
		AddView();
		for (auto& [path, began] : Waiting)
		{
			began = began != nullptr ? began : History.back();   // a step begins once its record is in
		}
		if (History.size() > 5u)
		{
			History.erase(History.begin());
		}
	}

	// The view of the last commit, and how much of the journal it holds.
	void AddView ()
	{
		History.push_back(Store->Acquire());
		Held[History.back()->GetRevision()] = static_cast<uint32>(Journal.size());
	}

	// A pin that a REF002 offers is one its table can take.
	void CheckPins (const CRegistryView& Live)
	{
		Live.ForEachProblem([&] (FStringView Subject, EProblemSource, const SDiagnostic& Diagnostic)
		{
			if (Diagnostic.Code == Ref002 && ParseRowPinText(Diagnostic.Message) && !FindRowPinFix(Live, Diagnostic))
			{
				Fail("pin", FString(Subject) + " is offered a pin that does not fit: " + Diagnostic.Message + "\n");
			}
		});
	}

	// Every reference has the missing reference problem that CodeOf gives it, and no other; none before the initial scan is over
	// but the REF002 that says what a row reference lost.
	void CheckCodes (const CRegistryView& Live)
	{
		std::set<FString> wanted;
		for (const auto& [path, record] : World)
		{
			ForEachRef(record, [&] (const SRef& Ref, const FString& FieldPath)
			{
				const uint32 code = CodeOf(Live, World, Ref);
				if (code == Ref002 || (code != 0u && Store->IsInitialScanComplete()))
				{
					wanted.insert(FString::Format("{} {} {}", path, FieldPath, FormatDiagnosticCode(code)));
				}
			});
		}
		std::set<FString> found;
		Live.ForEachProblem([&] (FStringView Subject, EProblemSource, const SDiagnostic& Diagnostic)
		{
			// Not the REF002 of a ledger's line ("Rows"), nor the REF006 of anything but a row's former key named by a path.
			const bool bFormerKey = Diagnostic.Code == Ref006 && Diagnostic.Message.StartsWith("reference '/")
				&& Diagnostic.Message.Contains(" through ") && !Diagnostic.Message.Contains("(FormerPaths)");
			if ((Diagnostic.Code == Ref002 && Diagnostic.FieldPath != "Rows") || Diagnostic.Code == kRef001
				|| Diagnostic.Code == kRef005 || bFormerKey)
			{
				found.insert(
					FString::Format("{} {} {}", Subject, Diagnostic.FieldPath, FormatDiagnosticCode(Diagnostic.Code)));
			}
		});
		FString text;
		for (const auto& [these, others, what] :
			{ std::tuple(&wanted, &found, "lacks"), std::tuple(&found, &wanted, "has") })
		{
			for (const FString& line : *these)
			{
				if (!others->contains(line))
				{
					text.AppendFormat("    {} {}\n", what, line);
				}
			}
		}
		if (!text.IsEmpty())
		{
			Fail(
				"codes",
				FString(Store->IsInitialScanComplete() ? "after" : "before") + " the initial scan's end the list\n"
					+ text);
		}
	}

	// A record of which a reference leads to something else than before the commit is one that the commit changed: what loads by
	// it goes by the change ring alone.
	void CheckListed (const CRegistryView& Live)
	{
		const CRegistryView& before = *History.back();
		std::set<FString> listed;
		if (!Store->ForEachChangeSince(
			before.GetRevision(), [&] (const SRecordChange& Change) { listed.insert(Change.MountPath); }))
		{
			return;
		}
		for (const auto& [path, record] : World)
		{
			ForEachRef(record, [&] (const SRef& Ref, const FString& FieldPath)
			{
				if (!listed.contains(path) && LeadOf(before, Ref) != LeadOf(Live, Ref))
				{
					Fail(
						"not listed",
						path + " " + FieldPath + " led to '" + LeadOf(before, Ref) + "' and leads to '"
							+ LeadOf(Live, Ref) + "', and no change of it is listed\n");
				}
			});
		}
	}

	// A lookup by any id of the pools finds what the walk of the files and the ledgers finds; not asked of a GUID that two files have,
	// whose lookup goes on with the second file's entries.
	void CheckIds (const CRegistryView& Live)
	{
		std::set<std::pair<SAssetId, SAssetId>> lines;
		for (const SIdLedgerSet& set : Ledgers)
		{
			for (const SIdLedgerAlias& alias : set.Aliases)
			{
				lines.emplace(alias.Retired, alias.Canonical);
			}
		}
		std::map<SGuid, uint32> holders;
		for (const auto& [path, record] : World)
		{
			++holders[record.Guid];
		}
		const auto check = [&] (const SAssetId& Id)
		{
			SAssetData data;
			const std::optional<SRecordId> found = Live.Find(Id);
			const FString got = found && Live.GetRecord(*found, data)
				? FString::Format("{}#{:016x}", PathOfRecord(Live, Live.GetOwner(*found)), data.Id.SubId)
				: FString();
			if (const FString wanted = LeadOfId(World, lines, Id); got != wanted)
			{
				Fail(
					"id",
					FString::Format(
						"{{{}}}#{:016x} leads to '{}', not to '{}'\n", Id.Guid.ToString(), Id.SubId, got, wanted));
			}
		};
		for (uint32 kind = 0u; kind < KindCount; ++kind)
		{
			for (uint32 i = 0u; i < GuidCount; ++i)
			{
				const SGuid guid = GuidOf(static_cast<EKind>(kind), i);
				if (const auto held = holders.find(guid); held != holders.end() && held->second > 1u)
				{
					continue;
				}
				check(SAssetId { guid, 0u });
				for (const FString& key :
					HasEntries(static_cast<EKind>(kind)) ? KeysOf(static_cast<EKind>(kind)) : std::vector<FString>())
				{
					check(SAssetId { guid, IdOfKey(static_cast<EKind>(kind), key) });
				}
			}
		}
	}

	// bAsLive: its initial scan is over too when the live store's is, before it adopts the image or after, in turns. Else it is the
	// store of a process that starts.
	std::unique_ptr<CRegistryStore> Adopt (bool bAsLive) const
	{
		const bool bComplete = bAsLive && Store->IsInitialScanComplete();
		const bool bFirst = Store->GetRevision() % 2u == 0u;
		auto adopted = std::make_unique<CRegistryStore>();
		if (bComplete && bFirst)
		{
			adopted->CompleteInitialScan();
		}
		adopted->AdoptImage(Store->Live().ExportImage({}), Store->Live().GetRevision());
		SRegistryDelta delta;   // the ledger is no part of an image: its file is read again
		delta.IdLedgers = Ledgers;
		adopted->Commit(std::move(delta));
		if (bComplete && !bFirst)
		{
			adopted->CompleteInitialScan();
		}
		return adopted;
	}

	void CompareWithAdopted ()
	{
		if (Failure)
		{
			return;
		}
		const FString live = Describe(Store->Live());
		const FString adopted = Describe(Adopt(true)->Live());
		if (live != adopted)
		{
			Fail(
				"adopted",
				"a store that adopts the image says something else\n" + DifferenceOf(live, adopted, "adopted"));
		}
	}

	void CompareWithFresh ()
	{
		if (Failure)
		{
			return;
		}
		SRegistryDelta delta = MakeMountsDelta();
		for (const auto& [path, fileClass] : BareFiles)
		{
			delta.FileUpserts.push_back(MakeFile(path, 100u, fileClass));
		}
		Store->Live().ForEachTombstone([&] (const STombstoneView& Tombstone)
		{
			delta.Tombstones.push_back(STombstone {
				Tombstone.Guid, FString(Tombstone.LastPath), Tombstone.Hash, Tombstone.Identity,
				Tombstone.RemovedFileTime
			});
		});
		for (const auto& [path, record] : World)
		{
			STagValue dps;
			const bool bStepWaits =
				record.Kind == EKind::Weapon && !Store->Live().GetTag(RecordAt(Store->Live(), path), "DPS", dps);
			delta.FileUpserts.push_back(MakeFileOf(path, record));
			delta.RecordUpserts.push_back(MakeUpsert(Types, path, record, bStepWaits));
			delta.Problems.push_back(SProblemsSet { path, EProblemSource::Analyze, Verdicts[path] });
		}
		delta.IdLedgers = Ledgers;
		CRegistryStore fresh;
		if (Store->IsInitialScanComplete())
		{
			fresh.CompleteInitialScan();
		}
		fresh.Commit(std::move(delta));
		const FString live = Describe(Store->Live());
		const FString other = Describe(fresh.Live());
		if (live != other)
		{
			Fail(
				"fresh",
				"a new store given the same records says something else\n" + DifferenceOf(live, other, "fresh"));
		}
	}

	[[nodiscard]] bool HasLedgers () const
	{
		return std::any_of(
			Ledgers.begin(), Ledgers.end(),
			[] (const SIdLedgerSet& Set) { return !Set.Aliases.empty() || !Set.Names.empty(); });
	}

	void WriteSnapshot ()
	{
		Image = Store->Live().ExportImage({});
		ImageRevision = Store->GetRevision();
		Journal.clear();
		Held.clear();
		Held[ImageRevision] = 0u;
		bLedgers = HasLedgers();
	}

	/**
	 * The process ends without a full write: the next one loads the last and its journal (real files: what a commit's
	 * validators saw is told by revisions that only the journal has), and flags the records this one had flagged, no more and no
	 * less; those a main-thread step was to end are stored flagged. A delta whose view is older than the full write cannot be
	 * judged, so its records may be flagged beside those. The journal says of every other which of its commits that view held,
	 * whichever process it was.
	 */
	void Crash (bool bContinue)
	{
		const std::filesystem::path path = std::filesystem::temp_directory_path()
			/ FString::Format("FRT random edits {}.snapshot", platform::GetCurrentProcessId()).ToPath();
		const SGuid project = GuidOf(EKind::Table, 0u);
		std::error_code ec;
		std::filesystem::remove(GetJournalPath(path), ec);
		FString error;
		bool bWritten = platform::WriteFileBytes(path, EncodeSnapshot(Image, project, ImageRevision, 0u), true, &error);
		std::set<FString> unknown;
		{
			CRegistryJournal journal;
			for (const SJournaled& commit : Journal)
			{
				bWritten = bWritten
					&& ((journal.IsOpen() && !commit.bStart)
						|| journal.Open(GetJournalPath(path), project, ImageRevision, {}, &error))
					&& journal.Append(commit.Delta, commit.Revision, &error);
				if (commit.Seen == ViewBeforeJournal)
				{
					for (const SRecordUpsert& upsert : commit.Delta.RecordUpserts)
					{
						unknown.insert(upsert.FileMountPath);
					}
					for (const SComputedTagsSet& computed : commit.Delta.ComputedTags)
					{
						unknown.insert(computed.FileMountPath);
					}
				}
			}
		}
		auto loaded = std::make_unique<CRegistryStore>();
		const SSnapshotSource sources[] = { SSnapshotSource { path, project } };
		const SSnapshotFileReport report = LoadSnapshots(*loaded, sources).Files[0];
		CRegistryStore asLive;   // loaded is the next process's, whose initial scan has yet to end: compared is one that says as much
		if (Store->IsInitialScanComplete())
		{
			asLive.CompleteInitialScan();
			LoadSnapshots(asLive, sources);
		}
		const std::vector<uint32> seen = ReadJournal(GetJournalPath(path)).ValidatedAfter;
		std::filesystem::remove(path, ec);
		std::filesystem::remove(GetJournalPath(path), ec);
		if (!bWritten || report.State != ESnapshotFileState::Loaded || report.JournalCommits != Journal.size())
		{
			Fail(
				"journal",
				FString::Format(
					"{}{}{}; {} commits of {} are read\n", error, report.Message, report.JournalMessage,
					report.JournalCommits, Journal.size()));
			return;
		}
		for (const auto& [file, record] : World)
		{
			SAssetData live;
			SAssetData replayed;
			if (!Store->Live().GetRecord(RecordAt(Store->Live(), file), live)
				|| !loaded->Live().GetRecord(RecordAt(loaded->Live(), file), replayed))
			{
				Fail("crash missing", file + " has no record after a crash\n");
				return;
			}
			const bool bWas = HasAnyFlags(live.Flags, ERecordFlags::StaleTags | ERecordFlags::TagsPending);
			const bool bIs = HasAnyFlags(replayed.Flags, ERecordFlags::StaleTags);
			if (bWas != bIs && !(bIs && unknown.contains(file)))
			{
				Fail(
					bIs ? "crash needless" : "crash unflagged",
					file + (bIs
						? " is analyzed again after a crash alone\n"
						: " is not analyzed again after a crash\n"));
			}
		}
		const FString before = Describe(Store->Live());
		const FString after = Describe((Store->IsInitialScanComplete() ? asLive : *loaded).Live());
		if (before != after)
		{
			Fail(
				"crash differs",
				"the next process says something else after a crash\n" + DifferenceOf(before, after, "after"));
		}
		for (size_t i = 0u; i < seen.size(); ++i)
		{
			if (seen[i] != Journal[i].Seen)
			{
				Fail(
					"crash view",
					FString::Format(
						"commit {} of the journal, at revision {}, was validated after {} of its commits, and the journal says {}\n",
						i, Journal[i].Revision, Journal[i].Seen, seen[i]));
			}
		}
		Begin(std::move(loaded), bContinue);
	}

	void Restart () { Begin(Adopt(false), false); }

	// The next process, over what the last one left. bContinue: with its journal, else after a full write.
	void Begin (std::unique_ptr<CRegistryStore>&& Next, bool bContinue)
	{
		Store = std::move(Next);
		if (bContinue)
		{
			// The first commit of every start (CAssetRegistry::OnLoaded): it is journaled, and a replay leaves it out.
			Journal.push_back(
				SJournaled { Store->GetRevision() + 1u, MakeMountsDelta(), static_cast<uint32>(Journal.size()), true });
			Store->Commit(MakeMountsDelta());
		}
		else
		{
			WriteSnapshot();
		}
		WrittenAt.clear();
		AnalyzedIn.clear();
		Waiting.clear();
		History.clear();
		Held.clear();   // the next process numbers its commits anew
		AddView();
		for (auto& [path, view] : JudgedIn)
		{
			view = History.back();
		}
		FlaggedAt.clear();   // those the image had, and those the ledger's delta flagged
		for (const auto& [path, record] : World)
		{
			SAssetData data;
			if (Store->Live().GetRecord(RecordAt(Store->Live(), path), data)
				&& HasAnyFlags(data.Flags, ERecordFlags::StaleTags))
			{
				FlaggedAt[path] = History.back()->GetRevision();
			}
		}
	}

	void Settle ()
	{
		constexpr uint32 MaxRounds = 5u;
		EndSteps();
		for (uint32 round = 0u; !FlaggedAt.empty() && !Failure; ++round)
		{
			if (round == MaxRounds)
			{
				Fail("endless", FlaggedAt.begin()->first + " is flagged again after every Analyze\n");
				return;
			}
			SRegistryDelta delta;
			delta.ValidatedAtRevision = History.back()->GetRevision();
			delta.ValidatedIn = History.back();
			for (const auto& [path, revision] : FlaggedAt)
			{
				AddRecord(delta, path, History.back());
			}
			Commit(std::move(delta));
		}
		CompareWithAdopted();
	}

	const STypes& Types;
	std::unique_ptr<CRegistryStore> Store;
	std::vector<std::shared_ptr<const CRegistryView>> History;   // the last commits' views, the newest last
	FWorld World;
	std::map<FString, std::vector<SDiagnostic>> Verdicts;               // as stored
	std::map<FString, std::shared_ptr<const CRegistryView>> JudgedIn;   // the view each was made in
	std::map<FString, uint64> AnalyzedIn;                               // the revision of the view each record's Analyze had
	std::map<FString, uint64> WrittenAt;                                // the commit that brought each record last
	std::map<FString, std::shared_ptr<const CRegistryView>> Waiting;    // the TagsPending records, and the view their steps began in
	std::map<FString, EFileClass> BareFiles;                            // files without a record: theirs went, or a model's buffer
	std::map<FString, uint64> FlaggedAt;                                // the StaleTags records, and since which revision
	std::vector<SIdLedgerSet> Ledgers { SIdLedgerSet { "Project", {}, {} }, SIdLedgerSet { "Engine", {}, {} } };
	SRegistryImage Image;        // the last full write, the commits since, and whether
	uint64 ImageRevision = 0u;   // a ledger said anything meanwhile
	std::vector<SJournaled> Journal;
	std::map<uint64, uint32> Held;   // how many of the Journal's each view of this process holds, by revision
	bool bLedgers = false;
	std::optional<SFailure> Failure;
	size_t Step = 0u;
};


// ---------------- The generator ----------------


class CGenerator
{
public:
	explicit CGenerator (uint32 Seed)
		: Random(Seed)
		, bWithLedgers(OneIn(2u))
	{}

	std::vector<SStep> Make (uint32 Count)
	{
		std::vector<SStep> steps;
		for (uint32 i = 0u; i < Count; ++i)
		{
			steps.push_back(MakeStep(i < 3u ? 4u : 1u + Below(4u)));
			steps.back().bCompareFresh = i % 4u == 3u;
			steps.back().bSettle = steps.back().bSettle || i + 1u == Count;
		}
		return steps;
	}

private:
	uint32 Below (uint32 Count) { return static_cast<uint32>(Random() % Count); }
	bool OneIn (uint32 Count) { return Below(Count) == 0u; }
	template <typename T>
	const T& Pick (const std::vector<T>& From) { return From[Below(static_cast<uint32>(From.size()))]; }

	std::vector<FString> RecordsOf (EKind Kind) const
	{
		std::vector<FString> paths;
		for (const auto& [path, record] : World)
		{
			if (record.Kind == Kind)
			{
				paths.push_back(path);
			}
		}
		return paths;
	}

	// What a reference of Kind names: a record that is there three times of four, and one of its entries as often.
	SRef MakeRef (EKind Kind, FStringView Field, bool bEntry)
	{
		SRef ref;
		ref.Field = FString(Field);
		ref.Form = static_cast<EForm>(Below(NamesOf(Kind).empty() ? 2u : 3u));
		const std::vector<FString> there = RecordsOf(Kind);
		const SRecord* record = nullptr;
		FString path = Pick(PathsOf(Kind));
		if (!there.empty() && !OneIn(4u))
		{
			path = Pick(there);
			record = &World.at(path);
		}
		FString key = Pick(KeysOf(HasEntries(Kind) ? Kind : EKind::Table));
		uint64 sub = bEntry ? IdOfKey(Kind, key) : 0u;
		if (record != nullptr && bEntry && !record->Entries.empty() && !OneIn(4u))
		{
			const SEntry& entry = Pick(record->Entries);
			key = OneIn(3u) && !entry.IdOf.IsEmpty() ? entry.IdOf : entry.Key;
			sub = OneIn(3u) ? IdOfKey(Kind, key) : IdOf(Kind, entry);
		}
		switch (ref.Form)
		{
			case EForm::Id:
				ref.Guid = record == nullptr ? GuidOf(Kind, Below(GuidCount))
					: !record->Aliases.empty() && OneIn(3u) ? Pick(record->Aliases)
					: record->Guid;
				ref.Sub = sub;
				break;
			case EForm::Path:
				if (record != nullptr && !record->FormerPaths.empty() && OneIn(3u))
				{
					path = Pick(record->FormerPaths);
				}
				ref.Text = bEntry ? FString::Format("{}#{}", path, key) : path;
				break;
			case EForm::Name:
			{
				FString name = record == nullptr ? Pick(NamesOf(Kind)) : NameOf(path, *record);
				if (record != nullptr && !record->FormerNames.empty() && OneIn(3u))
				{
					name = Pick(record->FormerNames);
				}
				ref.Text = bEntry
					? FString::Format("{}:{}#{}", AliasOf(Kind), name, key)
					: FString::Format("{}:{}", AliasOf(Kind), name);
				break;
			}
		}
		return ref;
	}

	static FString NameOf (const FString& Path, const SRecord& Record)
	{
		if (!Record.PrimaryName.IsEmpty())
		{
			return Record.PrimaryName;
		}
		return FString(Path.SplitLast('/').Right.SplitLast('.').Left);
	}

	std::vector<SRef> MakeWeaponRefs ()
	{
		std::vector<SRef> refs;
		if (!OneIn(4u))
		{
			refs.push_back(MakeRef(EKind::Table, "Ammo", true));
		}
		if (OneIn(2u))
		{
			refs.push_back(
				OneIn(4u) ? MakeRef(EKind::Image, "Icon", false) : MakeRef(EKind::Model, "Icon", !OneIn(6u)));
			if (OneIn(12u))
			{
				refs.back().Form = EForm::Path;   // the buffer beside a model, which has no record
				refs.back().Text = CompanionOf(Pick(PathsOf(EKind::Model)));
			}
		}
		if (OneIn(3u))
		{
			refs.push_back(MakeRef(EKind::Weapon, "Upgrade", false));
			refs.back().bHard = OneIn(3u);
		}
		return refs;
	}

	std::vector<SRef> MakeImageRefs ()
	{
		std::vector<SRef> refs;
		if (OneIn(2u))
		{
			refs.push_back(MakeRef(EKind::Model, "Icon", true));
		}
		return refs;
	}

	bool HasEntry (const SRecord& Record, FStringView Key, uint64 Id, const SEntry* Except = nullptr) const
	{
		return std::any_of(Record.Entries.begin(), Record.Entries.end(), [&] (const SEntry& Entry)
		{
			return &Entry != Except && (Entry.Key == Key || IdOf(Record.Kind, Entry) == Id);
		});
	}

	void AddEntry (SRecord& Record)
	{
		SEntry entry;
		entry.Key = Pick(KeysOf(Record.Kind));
		if (OneIn(3u))
		{
			entry.IdOf = Pick(KeysOf(Record.Kind));
			entry.bPinned = Record.Kind == EKind::Table && OneIn(2u);
		}
		entry.bOtherType = OneIn(8u);
		entry.Value = Below(3u);
		if (Record.Kind == EKind::Model && OneIn(4u))
		{
			entry.File = Pick(PathsOf(EKind::Image));
		}
		if (Record.Kind == EKind::Table && !entry.bOtherType && OneIn(3u))
		{
			entry.Refs.push_back(MakeRef(EKind::Weapon, "Tracer", false));
		}
		if (!HasEntry(Record, entry.Key, IdOf(Record.Kind, entry)))
		{
			Record.Entries.insert(
				Record.Entries.begin() + Below(static_cast<uint32>(Record.Entries.size()) + 1u), std::move(entry));
		}
	}

	void EditEntries (SRecord& Record)
	{
		if (Record.Entries.empty() || OneIn(5u))
		{
			AddEntry(Record);
			return;
		}
		const uint32 index = Below(static_cast<uint32>(Record.Entries.size()));
		SEntry& entry = Record.Entries[index];
		switch (Below(8u))
		{
			case 0u: Record.Entries.erase(Record.Entries.begin() + index); break;
			case 1u:
			case 2u:   // another key under the id it has
			{
				const FString key = Pick(KeysOf(Record.Kind));
				if (!HasEntry(Record, key, 0u, &entry))
				{
					if (entry.IdOf.IsEmpty())
					{
						entry.IdOf = entry.Key;
					}
					entry.Key = key;
					entry.bPinned = Record.Kind == EKind::Table && OneIn(2u);
				}
				break;
			}
			case 3u:   // another key and its id
			{
				const FString key = Pick(KeysOf(Record.Kind));
				if (!HasEntry(Record, key, IdOfKey(Record.Kind, key), &entry))
				{
					entry.Key = key;
					entry.IdOf = FString();
					entry.bPinned = false;
				}
				break;
			}
			case 4u:   // the pin instead of SubAssets.Renamed, and back
				entry.bPinned = Record.Kind == EKind::Table && !entry.IdOf.IsEmpty() && !entry.bPinned;
				break;
			case 5u: std::swap(entry, Record.Entries[Below(static_cast<uint32>(Record.Entries.size()))]); break;
			case 6u:
				if (OneIn(3u))
				{
					entry.bOtherType = !entry.bOtherType;
					entry.Refs.clear();
				}
				else if (Record.Kind == EKind::Model)   // taken out of the model into a file of its own, and back
				{
					entry.File = entry.File.IsEmpty() ? Pick(PathsOf(EKind::Image)) : FString();
				}
				else if (Record.Kind == EKind::Table && !entry.bOtherType)
				{
					entry.Refs = { MakeRef(EKind::Weapon, "Tracer", false) };
				}
				break;
			default: entry.Value += 1; break;
		}
	}

	SRecord MakeRecord (EKind Kind)
	{
		SRecord record;
		record.Kind = Kind;
		record.Guid = GuidOf(Kind, Below(GuidCount));
		// Two holders of one GUID are the exception.
		for (uint32 i = 0u; i < 4u && !OneIn(8u) && IsGuidTaken(record.Guid); ++i)
		{
			record.Guid = GuidOf(Kind, Below(GuidCount));
		}
		record.Content = Below(4u);
		if (Kind == EKind::Weapon)
		{
			record.Refs = MakeWeaponRefs();
		}
		else if (Kind == EKind::Image)
		{
			record.Refs = MakeImageRefs();
		}
		else if (HasEntries(Kind))
		{
			if (OneIn(3u))
			{
				EditState(record);
			}
			for (uint32 i = 1u + Below(3u); i != 0u; --i)
			{
				AddEntry(record);
			}
		}
		if (OneIn(3u))
		{
			EditRedirects(record);
		}
		return record;
	}

	// What an importer says of a model beside its labels: whether they are its own yet, and the buffer.
	void EditState (SRecord& Record)
	{
		if (Record.Kind != EKind::Model)
		{
			return;
		}
		constexpr EImportStatus states[] = {
			EImportStatus::Analyzed, EImportStatus::Analyzed, EImportStatus::AnalyzeFailed,
			EImportStatus::ImporterUnavailable
		};
		switch (Below(3u))
		{
			case 0u: Record.bLabelsPending = !Record.bLabelsPending; break;
			case 1u: Record.Status = states[Below(4u)]; break;
			default: Record.Buffer = static_cast<Buffer_E>(Below(3u)); break;
		}
	}

	bool IsGuidTaken (const SGuid& Guid) const
	{
		return std::any_of(World.begin(), World.end(), [&] (const auto& Entry) { return Entry.second.Guid == Guid; });
	}

	void EditRedirects (SRecord& Record)
	{
		switch (Below(4u))
		{
			case 0u:
				Record.Aliases.clear();
				if (!OneIn(4u))
				{
					const SGuid alias = GuidOf(Record.Kind, Below(GuidCount));
					if (alias != Record.Guid)
					{
						Record.Aliases.push_back(alias);
					}
				}
				break;
			case 1u:
				Record.FormerPaths.clear();
				for (uint32 i = Below(3u); i != 0u; --i)
				{
					Record.FormerPaths.push_back(Pick(PathsOf(Record.Kind)));
				}
				break;
			case 2u:
				if (!NamesOf(Record.Kind).empty())
				{
					Record.FormerNames.clear();
					for (uint32 i = Below(3u); i != 0u; --i)
					{
						Record.FormerNames.push_back(Pick(NamesOf(Record.Kind)));
					}
				}
				break;
			default:
				if (!NamesOf(Record.Kind).empty())
				{
					Record.PrimaryName = OneIn(3u) ? FString() : Pick(NamesOf(Record.Kind));
				}
				break;
		}
	}

	std::vector<SIdLedgerSet> MakeLedgers ()
	{
		std::vector<SIdLedgerSet> sets;
		for (const FStringView root : { FStringView("Project"), FStringView("Engine") })
		{
			SIdLedgerSet& set = sets.emplace_back();
			set.Root = FString(root);
			for (uint32 i = Below(root == "Project" ? 5u : 2u); i != 0u; --i)
			{
				const EKind kind = static_cast<EKind>(Below(KindCount));
				SIdLedgerAlias line;
				line.Retired.Guid = GuidOf(kind, Below(GuidCount));
				line.Canonical.Guid = OneIn(2u) ? line.Retired.Guid : GuidOf(kind, Below(GuidCount));
				if (!set.Aliases.empty() && OneIn(3u))   // an asset that was consolidated into the one before, or the one before it
				{
					const SAssetId& before = OneIn(4u) ? set.Aliases.back().Retired : set.Aliases.back().Canonical;
					(OneIn(2u) ? line.Retired.Guid : line.Canonical.Guid) = before.Guid;
				}
				if (HasEntries(kind) && (OneIn(2u) || line.Retired.Guid == line.Canonical.Guid))
				{
					line.Retired.SubId = IdOfKey(kind, Pick(KeysOf(kind)));
					line.Canonical.SubId = IdOfKey(kind, Pick(KeysOf(kind)));
				}
				if (!(line.Retired == line.Canonical))
				{
					set.Aliases.push_back(line);
				}
			}
			if (OneIn(2u))
			{
				const EKind kind = OneIn(2u) ? EKind::Table : EKind::Weapon;
				set.Names.push_back(
					SIdLedgerName { FString(AliasOf(kind)), Pick(NamesOf(kind)), GuidOf(kind, Below(GuidCount)) });
			}
		}
		return sets;
	}

	SStep MakeStep (uint32 Count)
	{
		SStep step;
		std::map<FString, bool> changed;   // path -> it went and came again
		step.bMetaOnly = !World.empty() && OneIn(5u);
		const auto set = [&] (const FString& Path, SRecord Record, bool bReplace = false)
		{
			World[Path] = std::move(Record);
			changed[Path] = bReplace;
		};
		for (; Count != 0u; --Count)
		{
			const EKind kind = static_cast<EKind>(Below(5u) < 2u ? 2u : Below(KindCount));
			const std::vector<FString> there = RecordsOf(kind);
			if (step.bMetaOnly && there.empty())
			{
				continue;
			}
			if (!step.bMetaOnly && (there.size() < 2u || OneIn(8u)))
			{
				const FString path = Pick(PathsOf(kind));
				SRecord made = MakeRecord(kind);   // before the next draw: arguments are evaluated in any order
				const bool bReplace = OneIn(2u);
				set(path, std::move(made), bReplace);
				continue;
			}
			const FString path = Pick(there);
			SRecord record = World.at(path);
			if (step.bMetaOnly)
			{
				if (OneIn(6u))
				{
					World.erase(path);
					changed[path] = false;
					continue;
				}
				if (OneIn(3u))
				{
					record.Guid = GuidOf(kind, Below(GuidCount));
					std::erase(record.Aliases, record.Guid);
				}
				else
				{
					const FString name = record.PrimaryName;   // the producer's, not the meta's
					EditRedirects(record);
					record.PrimaryName = name;
				}
				set(path, std::move(record));
				continue;
			}
			switch (Below(10u))
			{
				case 0u:
				case 9u:
					World.erase(path);
					changed[path] = false;
					continue;
				case 1u:   // moved, as a rename in the content browser and one outside it
				{
					const FString to = Pick(PathsOf(kind));
					if (to != path)
					{
						if (!OneIn(3u))
						{
							record.FormerPaths.push_back(path);
							if (!NamesOf(kind).empty())
							{
								record.FormerNames.push_back(NameOf(path, record));
							}
						}
						World.erase(path);
						changed[path] = false;
						set(to, std::move(record));
					}
					continue;
				}
				case 2u:
					record.Guid = GuidOf(kind, Below(GuidCount));
					std::erase(record.Aliases, record.Guid);
					break;
				case 3u: EditRedirects(record); break;
				default:
					if (kind == EKind::Weapon)
					{
						if (OneIn(4u))
						{
							record.Value += 1;
						}
						else
						{
							record.Refs = MakeWeaponRefs();
						}
					}
					else if (kind == EKind::Image && OneIn(2u))
					{
						record.Refs = MakeImageRefs();
					}
					else if (kind == EKind::Image || OneIn(8u))
					{
						record.Content = Below(4u);   // other bytes
					}
					else if (kind == EKind::Model && OneIn(3u))
					{
						EditState(record);
					}
					else
					{
						EditEntries(record);
					}
					break;
			}
			set(path, std::move(record), OneIn(12u));
		}
		for (const auto& [path, bReplace] : changed)
		{
			const auto found = World.find(path);
			SEdit& edit = step.Edits.emplace_back();
			edit.Path = path;
			edit.bReplace = bReplace;
			if (found != World.end())
			{
				edit.Record = found->second;
				edit.bMainThread = found->second.Kind == EKind::Weapon && OneIn(5u);
			}
			else
			{
				edit.bFileStays = OneIn(4u);
				edit.bNoTombstone = OneIn(4u);
			}
		}
		std::shuffle(step.Edits.begin(), step.Edits.end(), Random);
		if (bWithLedgers && OneIn(5u))
		{
			step.Ledgers = MakeLedgers();
		}
		step.ViewAge = OneIn(3u) ? 1u + Below(3u) : 0u;
		step.bReanalyze = OneIn(3u);
		step.bEndSteps = !OneIn(3u);
		step.bSettle = !OneIn(4u);
		step.bCompact = OneIn(25u);
		step.bSnapshot = OneIn(10u);
		step.bRestart = OneIn(25u);
		step.bCrash = OneIn(CrashOneIn);
		step.bContinue = !OneIn(4u);
		step.bReloadLedgers = OneIn(3u);
		step.bEndScan = OneIn(3u);
		if (step.bCrash)
		{
			CrashOneIn = step.bContinue ? 4u : 12u;   // soon again, before a full write ends the journal of several processes
		}
		return step;
	}

	std::mt19937 Random;
	const bool bWithLedgers;
	uint32 CrashOneIn = 12u;
	FWorld World;
};


// ---------------- A script made short, and printed ----------------

std::optional<SFailure> PlaySteps (const STypes& Types, const std::vector<SStep>& Steps)
{
	return CRun(Types).Play(Steps);
}

// Leaves out whatever the failure does not need: steps, edits, options, entries, references, redirects. Bounded by Budget runs.
std::vector<SStep> Shorten (const STypes& Types, std::vector<SStep> Steps, const FString& Kind, uint32 Budget = 4000u)
{
	const auto keeps = [&] (const std::vector<SStep>& Shorter)
	{
		if (Budget == 0u)
		{
			return false;
		}
		Budget -= 1u;
		const std::optional<SFailure> failure = PlaySteps(Types, Shorter);
		return failure && failure->Kind == Kind;
	};
	const auto attempt = [&] (auto&& Change)
	{
		std::vector<SStep> shorter = Steps;
		if (!Change(shorter) || !keeps(shorter))
		{
			return false;
		}
		Steps = std::move(shorter);
		return true;
	};
	const auto eraseEach = [&] (auto&& GetList)
	{
		bool bAny = false;
		for (size_t i = GetList(Steps).size(); i-- > 0u;)
		{
			bAny |= attempt([&] (std::vector<SStep>& Shorter)
			{
				auto& list = GetList(Shorter);
				list.erase(list.begin() + static_cast<ptrdiff_t>(i));
				return true;
			});
		}
		return bAny;
	};
	for (bool bAny = true; bAny && Budget != 0u;)
	{
		bAny = eraseEach([] (std::vector<SStep>& All) -> std::vector<SStep>& { return All; });
		for (size_t s = 0u; s < Steps.size(); ++s)
		{
			bAny |= eraseEach([s] (std::vector<SStep>& All) -> std::vector<SEdit>& { return All[s].Edits; });
			bAny |= attempt([s] (std::vector<SStep>& All)
			{
				return std::exchange(All[s].Ledgers, std::nullopt).has_value();
			});
			bAny |= attempt([s] (std::vector<SStep>& All) { return std::exchange(All[s].ViewAge, 0u) != 0u; });
			bAny |= attempt([s] (std::vector<SStep>& All) { return std::exchange(All[s].bReanalyze, false); });
			bAny |= attempt([s] (std::vector<SStep>& All) { return !std::exchange(All[s].bSettle, true); });
			bAny |= attempt([s] (std::vector<SStep>& All) { return std::exchange(All[s].bCompact, false); });
			bAny |= attempt([s] (std::vector<SStep>& All) { return std::exchange(All[s].bReloadLedgers, false); });
			bAny |= attempt([s] (std::vector<SStep>& All) { return !std::exchange(All[s].bEndSteps, true); });
			bAny |= attempt([s] (std::vector<SStep>& All) { return std::exchange(All[s].bSnapshot, false); });
			bAny |= attempt([s] (std::vector<SStep>& All) { return std::exchange(All[s].bRestart, false); });
			bAny |= attempt([s] (std::vector<SStep>& All) { return std::exchange(All[s].bCrash, false); });
			bAny |= attempt([s] (std::vector<SStep>& All) { return std::exchange(All[s].bContinue, false); });
			bAny |= attempt([s] (std::vector<SStep>& All) { return std::exchange(All[s].bCompareFresh, false); });
			bAny |= attempt([s] (std::vector<SStep>& All) { return std::exchange(All[s].bEndScan, false); });
			for (size_t l = 0u; Steps[s].Ledgers && l < Steps[s].Ledgers->size(); ++l)
			{
				bAny |= eraseEach([s, l] (std::vector<SStep>& All) -> std::vector<SIdLedgerAlias>&
				{
					return (*All[s].Ledgers)[l].Aliases;
				});
				bAny |= eraseEach([s, l] (std::vector<SStep>& All) -> std::vector<SIdLedgerName>&
				{
					return (*All[s].Ledgers)[l].Names;
				});
			}
			for (size_t e = 0u; e < Steps[s].Edits.size(); ++e)
			{
				bAny |= attempt([s, e] (std::vector<SStep>& All)
				{
					return std::exchange(All[s].Edits[e].bReplace, false);
				});
				bAny |= attempt([s, e] (std::vector<SStep>& All)
				{
					return std::exchange(All[s].Edits[e].bFileStays, false);
				});
				bAny |= attempt([s, e] (std::vector<SStep>& All)
				{
					return std::exchange(All[s].Edits[e].bMainThread, false);
				});
				bAny |= attempt([s, e] (std::vector<SStep>& All)
				{
					return !std::exchange(All[s].Edits[e].bNoTombstone, true);
				});
				if (!Steps[s].Edits[e].Record)
				{
					continue;
				}
				bAny |= eraseEach([s, e] (std::vector<SStep>& All) -> std::vector<SEntry>&
				{
					return All[s].Edits[e].Record->Entries;
				});
				bAny |= eraseEach(
					[s, e] (std::vector<SStep>& All) -> std::vector<SRef>& { return All[s].Edits[e].Record->Refs; });
				bAny |= eraseEach([s, e] (std::vector<SStep>& All) -> std::vector<SGuid>&
				{
					return All[s].Edits[e].Record->Aliases;
				});
				bAny |= eraseEach([s, e] (std::vector<SStep>& All) -> std::vector<FString>&
				{
					return All[s].Edits[e].Record->FormerPaths;
				});
				bAny |= eraseEach([s, e] (std::vector<SStep>& All) -> std::vector<FString>&
				{
					return All[s].Edits[e].Record->FormerNames;
				});
				bAny |= attempt([s, e] (std::vector<SStep>& All)
				{
					return !std::exchange(All[s].Edits[e].Record->PrimaryName, FString()).IsEmpty();
				});
				bAny |= attempt([s, e] (std::vector<SStep>& All)
				{
					return std::exchange(All[s].Edits[e].Record->Content, 0u) != 0u;
				});
				bAny |= attempt([s, e] (std::vector<SStep>& All)
				{
					return std::exchange(All[s].Edits[e].Record->Buffer, Buffer_E::None) != Buffer_E::None;
				});
				bAny |= attempt([s, e] (std::vector<SStep>& All)
				{
					return std::exchange(All[s].Edits[e].Record->bLabelsPending, false);
				});
				bAny |= attempt([s, e] (std::vector<SStep>& All)
				{
					return std::exchange(All[s].Edits[e].Record->Status, EImportStatus::Analyzed)
						!= EImportStatus::Analyzed;
				});
				for (size_t i = 0u; i < Steps[s].Edits[e].Record->Entries.size(); ++i)
				{
					bAny |= attempt([s, e, i] (std::vector<SStep>& All)
					{
						return !std::exchange(All[s].Edits[e].Record->Entries[i].File, FString()).IsEmpty();
					});
					bAny |= eraseEach([s, e, i] (std::vector<SStep>& All) -> std::vector<SRef>&
					{
						return All[s].Edits[e].Record->Entries[i].Refs;
					});
				}
			}
		}
	}
	return Steps;
}

// An id of the pools by the name it has there: "Table 2", "Rifle".
FString NameGuid (const SGuid& Guid)
{
	for (uint32 kind = 0u; kind < KindCount; ++kind)
	{
		for (uint32 i = 0u; i < GuidCount; ++i)
		{
			if (GuidOf(static_cast<EKind>(kind), i) == Guid)
			{
				constexpr FStringView names[KindCount] = { "Table", "Model", "Weapon", "Image" };
				return FString::Format("{}Guid{}", names[kind], i);
			}
		}
	}
	return Guid.ToString();
}

FString NameId (const SAssetId& Id)
{
	FString text = NameGuid(Id.Guid);
	for (const EKind kind : { EKind::Table, EKind::Model })
	{
		for (const FString& key : KeysOf(kind))
		{
			if (Id.SubId != 0u && IdOfKey(kind, key) == Id.SubId)
			{
				return text + "+id(" + key + ")";
			}
		}
	}
	return text;
}

FString TextOf (const SRef& Ref)
{
	return Ref.Field + (Ref.bHard ? " (hard)" : "") + " = " + (Ref.Form == EForm::Id
		? NameId(SAssetId { Ref.Guid, Ref.Sub })
		: (Ref.Form == EForm::Path ? "path " : "name ") + Ref.Text);
}

FString TextOf (const std::vector<SStep>& Steps)
{
	FString text;
	for (size_t i = 0u; i < Steps.size(); ++i)
	{
		const SStep& step = Steps[i];
		text += FString::Format("  step {}", i)
			+ (step.ViewAge != 0u ? FString::Format(" validated {} commits ago", step.ViewAge) : FString())
			+ (step.bMetaOnly ? ", the metas alone" : "") + (step.bReanalyze ? " with the flagged records" : "")
			+ (step.bEndSteps ? "" : ", main-thread steps still wait") + (step.bSettle ? "" : ", not settled")
			+ (step.bEndScan ? ", ends the initial scan" : "") + (step.bCompact ? ", after a compaction" : "")
			+ (step.bSnapshot ? ", after a full write" : "")
			+ (step.bCrash ? ", after a crash" : step.bRestart ? ", after a restart" : "")
			+ (step.bCrash && step.bContinue ? " whose journal goes on" : "")
			+ (step.bReloadLedgers ? ", after the ledgers alone" : "")
			+ (step.bCompareFresh ? ", compared with a new store" : "") + "\n";
		for (const SEdit& edit : step.Edits)
		{
			text += "    " + edit.Path;
			if (!edit.Record)
			{
				text += edit.bFileStays ? " removed, the file stays" : " removed";
				text += edit.bNoTombstone ? " and no tombstone\n" : "\n";
				continue;
			}
			const SRecord& record = *edit.Record;
			text += FString(edit.bReplace ? " replaced" : "") + (edit.bMainThread ? " with a main-thread step: " : ": ")
				+ NameGuid(record.Guid);
			for (const SGuid& alias : record.Aliases)
			{
				text += " alias " + NameGuid(alias);
			}
			for (const FString& path : record.FormerPaths)
			{
				text += " former path " + path;
			}
			for (const FString& name : record.FormerNames)
			{
				text += " former name " + name;
			}
			if (!record.PrimaryName.IsEmpty())
			{
				text += " named " + record.PrimaryName;
			}
			if (record.Content != 0u)
			{
				text.AppendFormat(" of bytes {}", record.Content);
			}
			text += record.bLabelsPending ? " labels pending" : "";
			text += record.Status == EImportStatus::Analyzed ? ""
				: record.Status == EImportStatus::AnalyzeFailed ? " failed"
				: " without its importer";
			text += record.Buffer == Buffer_E::None ? ""
				: record.Buffer == Buffer_E::Named ? " names its buffer"
				: " and its buffer";
			for (const SEntry& entry : record.Entries)
			{
				text += " [" + entry.Key
					+ (entry.IdOf.IsEmpty()
						? FString()
						: (entry.bPinned ? " pinned to " : " renamed from ") + entry.IdOf)
					+ (entry.bOtherType ? " of another type " : " ") + FString::FromNumber(entry.Value)
					+ (entry.File.IsEmpty() ? FString() : " in " + entry.File);
				for (const SRef& ref : entry.Refs)
				{
					text += ", " + TextOf(ref);
				}
				text += "]";
			}
			for (const SRef& ref : record.Refs)
			{
				text += " {" + TextOf(ref) + "}";
			}
			text += "\n";
		}
		if (step.Ledgers)
		{
			text += "    ledgers:";
			for (const SIdLedgerSet& set : *step.Ledgers)
			{
				for (const SIdLedgerAlias& alias : set.Aliases)
				{
					text += " " + set.Root + " " + NameId(alias.Retired) + " -> " + NameId(alias.Canonical) + ";";
				}
				for (const SIdLedgerName& name : set.Names)
				{
					text += " " + set.Root + " " + name.Alias + ":" + name.Name + " -> " + NameGuid(name.Asset) + ";";
				}
			}
			text += "\n";
		}
	}
	return text;
}

// Runs one seed; on a failure makes it short and says how to run it again.
bool RunSeed (const STypes& Types, uint32 Seed, uint32 StepCount)
{
	std::vector<SStep> steps = CGenerator(Seed).Make(StepCount);
	const std::optional<SFailure> failure = PlaySteps(Types, steps);
	if (!failure)
	{
		return true;
	}
	// Making it short plays it thousands of times and may be ended before it is done.
	std::printf(
		"[random edits] seed %u of %u steps fails at step %u: %s; it is made short now\n", Seed, StepCount,
		static_cast<uint32>(failure->Step), failure->Kind.CStr());
	std::fflush(stdout);
	steps.resize(failure->Step + 1u);
	const std::vector<SStep> shorter = Shorten(Types, steps, failure->Kind);
	const std::optional<SFailure> last = PlaySteps(Types, shorter);
	ADD_FAILURE() << "seed " << Seed << " (FRT_RANDOM_EDITS=" << Seed << ":1:" << StepCount << "), step "
		<< failure->Step << ", " << failure->Kind << ": " << failure->Text << "made short:\n"
		<< TextOf(shorter) << "  " << (last ? last->Text : FString("does not fail any more"));
	return false;
}
}


TEST(RegistryRandomEditsTest, AnySequenceOfCommitsSaysWhatAnAdoptedImageAndANewStoreSayAndAnalyzesAgainWhatChanged)
{
	const STypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	uint32 first = 1u;
	uint32 count = 24u;
	uint32 steps = 40u;
	const std::optional<FString> text = platform::GetEnvironmentValue("FRT_RANDOM_EDITS");
	const bool bGiven = text.has_value();
	if (bGiven)
	{
		uint32* const settings[] = { &first, &count, &steps };
		size_t given = 0u;
		for (const FStringView number : text->Split(':'))
		{
			const std::optional<uint32> value = number.TryParse<uint32>();
			ASSERT_TRUE(value.has_value() && given < std::size(settings))
				<< "FRT_RANDOM_EDITS is <first seed>:<count>[:<steps>], not " << *text;
			*settings[given++] = *value;
		}
	}
	uint32 failed = 0u;
	for (uint32 seed = first; seed < first + count && failed < (bGiven ? 400u : 1u); ++seed)
	{
		failed += RunSeed(types, seed, steps) ? 0u : 1u;
		if (bGiven && (seed - first + 1u) % 100u == 0u)
		{
			std::printf("[random edits] %u seeds, %u failed\n", seed - first + 1u, failed);
			std::fflush(stdout);
		}
	}
}
