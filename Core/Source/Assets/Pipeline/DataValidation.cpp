#include "Assets/Pipeline/DataValidation.h"

#include <cmath>
#include <cstring>
#include <new>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Pipeline/Importers/ImporterUtils.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets::validation
{
namespace
{
using reflect::CTypeRegistry;
using reflect::EKind;
using reflect::STypeInfo;
using reflect::TypeId;

[[nodiscard]] const STypeInfo* GetBound (TypeId Type) noexcept
{
	const STypeInfo* info = CTypeRegistry::Get().Get(Type);
	return info != nullptr && info->bBound && info->Desc != nullptr ? info : nullptr;
}

FString JoinPath (FStringView Prefix, FStringView Name)
{
	if (Prefix.IsEmpty())
	{
		return FString(Name);
	}
	FString path(Prefix);
	path += '.';
	path += Name;
	return path;
}

// What a validator said, as a diagnostic about the file.
void Report (
	const SAnalyzeInput& In,
	const reflect::SValidateContext& Context,
	FStringView DefaultPath,
	std::vector<SDiagnostic>& Out)
{
	SDiagnostic diagnostic = importers::MakeFileDiagnostic(
		In, Context.Severity, Context.Message.IsEmpty() ? FString("validation failed") : Context.Message,
		Context.Code != 0u ? Context.Code : Data007);
	diagnostic.FieldPath = Context.FieldPath.IsEmpty() ? FString(DefaultPath) : Context.FieldPath;
	Out.push_back(std::move(diagnostic));
}


class CValidatorWalk
{
public:
	CValidatorWalk (
		const reflect::SValidateLookup* InLookup,
		const SAnalyzeInput& InInput,
		std::vector<SDiagnostic>& InOut)
		: Lookup(InLookup)
		, In(InInput)
		, Out(InOut)
	{}

	// Every level of Type's inheritance chain, root first: each level's own fields, then that level's type validator. A base
	// lies at offset 0 (meta::Base names a single non-virtual base), so every level reads the same Object.
	void Struct (TypeId Type, const void* Object, FStringView Path, uint32 Depth)
	{
		const STypeInfo* info = GetBound(Type);
		if (info == nullptr || info->Kind != EKind::Struct || Depth > reflect::MaxWalkDepth)
		{
			return;
		}
		if (info->Base != reflect::InvalidTypeId)
		{
			Struct(info->Base, Object, Path, Depth + 1u);
		}
		Fields(Type, Object, Path, Depth);
		if (info->Desc->ValidateObject != nullptr)
		{
			reflect::SValidateContext context;
			context.FieldPath = FString(Path);
			context.Lookup = Lookup;
			if (!info->Desc->ValidateObject(Object, context))
			{
				Report(In, context, Path, Out);
			}
		}
	}

private:
	void Fields (TypeId Type, const void* Object, FStringView Path, uint32 Depth)
	{
		const STypeInfo* info = GetBound(Type);
		if (info == nullptr)
		{
			return;
		}
		for (uint32 i = 0u; i < info->Fields.size(); ++i)
		{
			const reflect::SFieldInfo& field = info->Fields[i];
			if (field.Type == reflect::InvalidTypeId || HasAnyFlags(field.Flags, reflect::EFieldFlags::Transient))
			{
				continue;
			}
			const void* value = static_cast<const uint8*>(Object) + field.Offset;
			const FString path = JoinPath(Path, field.Name);
#if FRT_WITH_EDITOR_DATA
			const reflect::SFieldDesc& desc = info->Desc->Fields[i];
			if (desc.Meta != nullptr && desc.Meta->Validate != nullptr)
			{
				reflect::SValidateContext context;
				context.FieldPath = path;
				context.Lookup = Lookup;
				if (!desc.Meta->Validate(value, context))
				{
					Report(In, context, path.View(), Out);
				}
			}
#endif
			Value(field.Type, value, path.View(), Depth + 1u);
		}
	}

	void Value (TypeId Type, const void* Object, FStringView Path, uint32 Depth)
	{
		const STypeInfo* info = GetBound(Type);
		if (info == nullptr || Depth > reflect::MaxWalkDepth)
		{
			return;
		}
		switch (info->Kind)
		{
			case EKind::Struct: Struct(Type, Object, Path, Depth); break;
			case EKind::Array:
			case EKind::Optional:
			case EKind::StringMap:
			{
				const reflect::SContainerOps* ops = info->Desc->Container;
				const STypeInfo* element = GetBound(info->Element);
				if (ops == nullptr || ops->ForEach == nullptr || element == nullptr
					|| element->Kind != EKind::Struct && !reflect::detail::IsContainerKind(element->Kind))
				{
					break;
				}
				struct SVisit
				{
					CValidatorWalk* Walk;
					TypeId Element;
					FStringView Path;
					uint32 Depth;
					uint32 Index;
				};
				SVisit visit { this, info->Element, Path, Depth, 0u };
				ops->ForEach(Object, &visit, [] (void* User, FStringView Key, const void* Element)
				{
					SVisit& v = *static_cast<SVisit*>(User);
					const FString path = JoinPath(v.Path, Key.IsEmpty() ? FString::FromNumber(v.Index).View() : Key);
					++v.Index;
					v.Walk->Value(v.Element, Element, path.View(), v.Depth + 1u);
				});
				break;
			}
			default: break;
		}
	}

	const reflect::SValidateLookup* Lookup;
	const SAnalyzeInput& In;
	std::vector<SDiagnostic>& Out;
};


bool HasValidators (TypeId Type) noexcept
{
	const STypeInfo* info = GetBound(Type);
	if (info == nullptr || info->Kind != EKind::Struct)
	{
		return false;
	}
	if (info->Desc->ValidateObject != nullptr)
	{
		return true;
	}
#if FRT_WITH_EDITOR_DATA
	for (const reflect::SFieldDesc& field : info->Desc->Fields)
	{
		if (field.Meta != nullptr && field.Meta->Validate != nullptr)
		{
			return true;
		}
	}
#endif
	return false;
}


// ---- The view lookups ----

const CRegistryView& ViewOf (void* Context) noexcept
{
	return *static_cast<const CRegistryView*>(Context);
}

/**
 * The whole id behind Asset, the 64 bits a validator has of it: what a record or sub-entry has now, else one retired (a consolidated
 * GUID and its sub-assets, a renamed sub-asset's new label, a line of the id ledger). No index goes from the 64 bits of a
 * retired id to it, so the alias entries are read; only a lookup by an id that nothing has comes that far. RowId: the row of the
 * asset that is asked for, since the ledger may have a line for that row alone.
 */
SAssetId FindWholeId (const SRegistryTables& Tables, SAssetId64 Asset, uint64 RowId)
{
	if (const uint32 value = FindRecordValueById64(Tables, Asset.Value); value != InvalidRow)
	{
		const uint32 entry = value & ~SubEntryBit;
		return value == entry
			? SAssetId { Tables.Assets.Guid[value], 0u }
			: SAssetId { Tables.Assets.Guid[Tables.SubEntries.Owner[entry]], Tables.SubEntries.SubId[entry] };
	}
	for (uint32 i = 0u; i < Tables.AliasEntries.Size(); ++i)
	{
		const SAliasEntry& alias = Tables.AliasEntries[i];
		if (alias.Record == InvalidRow || Tables.Assets.File[alias.Record] == InvalidRow)
		{
			continue;
		}
		if (MakeAssetId64(alias.Id) == Asset)
		{
			return alias.Id;
		}
		if (RowId != 0u && alias.Id.SubId == RowId && MakeAssetId64(SAssetId { alias.Id.Guid, 0u }) == Asset)
		{
			return SAssetId { alias.Id.Guid, 0u };
		}
		for (uint32 sub = 0u; RowId == 0u && alias.Id.SubId == 0u && sub < Tables.Assets.NumSubs[alias.Record]; ++sub)
		{
			const SAssetId id { alias.Id.Guid, Tables.SubEntries.SubId[Tables.Assets.FirstSub[alias.Record] + sub] };
			if (MakeAssetId64(id) == Asset)
			{
				return id;
			}
		}
	}
	return {};
}

/**
 * The record a validator names: the asset Asset, or one of its rows or sub-assets. Leads where a reference by the same id does
 * (FindReferencedValue; REF002 and REF006 say of it what the registry's edges say). By RowId: the entry's own SubId, else the
 * alias index (the current key's id of a pinned row, a CSV row renamed through SubAssets.Renamed, an id ledger entry). By Key: a
 * row's key (exact), else the row whose id is derived from it (the key a pinned row had before a rename, §4.3), as a reference
 * by name leads.
 */
std::optional<SRecordId> FindNamed (const CRegistryView& View, SAssetId64 Asset, FStringView Key, uint64 RowId)
{
	const SRegistryTables& tables = GetTables(View);
	const uint64 rowId = Key.IsEmpty() ? RowId : 0u;
	const SAssetId id = Asset.IsValid() ? FindWholeId(tables, Asset, rowId) : SAssetId {};
	if (!id.Guid.IsValid() || (id.SubId != 0u && (!Key.IsEmpty() || rowId != 0u)))
	{
		return std::nullopt;
	}
	uint32 value = FindReferencedValue(tables, rowId != 0u ? SAssetId { id.Guid, rowId } : id);
	if (value != InvalidRow && !Key.IsEmpty())
	{
		bool bRedirected = false;
		const uint32 row = FindTableRowRedirected(tables, value, Key, bRedirected);
		value = row != InvalidRow ? SubEntryBit | row : InvalidRow;
	}
	return value != InvalidRow
		? std::optional<SRecordId>(SRecordId { value, static_cast<uint32>(View.GetRevision()) })
		: std::nullopt;
}

// The primary directory (CRegistryView::FindPrimary, the per-commit Alias:Name index).
bool FindPrimary (void* Context, FStringView Alias, FStringView Name, SAssetId64* OutAsset)
{
	const CRegistryView& view = ViewOf(Context);
	const std::optional<SRecordId> record = view.FindPrimary(Alias, Name);
	if (!record.has_value())
	{
		return false;
	}
	if (OutAsset != nullptr)
	{
		*OutAsset = SAssetId64 { GetTables(view).Assets.AssetId64[record->Value] };
	}
	return true;
}

// A table's row by key (Key not empty) or by RowId: FindNamed.
bool FindRow (void* Context, SAssetId64 Table, FStringView Key, uint64 RowId, uint64* OutRowId)
{
	const CRegistryView& view = ViewOf(Context);
	const std::optional<SRecordId> row = FindNamed(view, Table, Key, RowId);
	if (!row.has_value() || !row->IsSubEntry() || (Key.IsEmpty() && RowId == 0u))
	{
		return false;
	}
	if (OutRowId != nullptr)
	{
		*OutRowId = GetTables(view).SubEntries.SubId[row->Value & ~SubEntryBit];
	}
	return true;
}

bool GetTag (void* Context, SAssetId64 Asset, uint64 RowId, FStringView Key, reflect::SComputedValue* OutValue)
{
	const CRegistryView& view = ViewOf(Context);
	const std::optional<SRecordId> record = FindNamed(view, Asset, FStringView(), RowId);
	STagValue value;
	if (!record.has_value() || !view.GetTag(*record, Key, value))
	{
		return false;
	}
	if (OutValue != nullptr)
	{
		OutValue->Bits = value.Bits;
		OutValue->Text = value.Text;
	}
	return true;
}
}


bool CheckRange (TypeId Owner, uint32 FieldIndex, double Value, FString& OutMessage)
{
#if FRT_WITH_EDITOR_DATA
	const STypeInfo* info = GetBound(Owner);
	if (info == nullptr || FieldIndex >= info->Desc->Fields.size())
	{
		return true;
	}
	const reflect::SFieldMeta* meta = info->Desc->Fields[FieldIndex].Meta;
	if (meta == nullptr)
	{
		return true;
	}
	const bool bBelow = !std::isnan(meta->Min) && Value < meta->Min;
	const bool bAbove = !std::isnan(meta->Max) && Value > meta->Max;
	if (!bBelow && !bAbove)
	{
		return true;
	}
	FString range;
	range += std::isnan(meta->Min) ? FString("-inf") : FString::Format("{}", meta->Min);
	range += " .. ";
	range += std::isnan(meta->Max) ? FString("inf") : FString::Format("{}", meta->Max);
	OutMessage = FString::Format("{} is outside its range [{}]", Value, range);
	return false;
#else
	(void)Owner;
	(void)FieldIndex;
	(void)Value;
	(void)OutMessage;
	return true;
#endif
}

const FString* CUniqueValues::Add (uint32 Field, FStringView Text, FStringView RowKey)
{
	TStringMap<FString>& seen = Seen[Field];
	const auto [it, bInserted] = seen.try_emplace(FString(Text), FString(RowKey));
	return bInserted ? nullptr : &it->second;
}

bool NeedsTypedInstance (TypeId Type) noexcept
{
	const STypeInfo* info = GetBound(Type);
	if (info == nullptr)
	{
		return false;
	}
	if (!info->ComputedTags.empty())
	{
		return true;
	}
	for (const TypeId type : info->CodeTypeClosure)
	{
		if (HasValidators(type))
		{
			return true;
		}
	}
	return HasValidators(Type);
}

CTemporaryInstance::CTemporaryInstance (TypeId InType) noexcept
	: Type(InType)
{
	const STypeInfo* info = GetBound(Type);
	if (info == nullptr || info->Kind != EKind::Struct || info->Desc->Construct == nullptr
		|| info->Desc->Destruct == nullptr)
	{
		return;
	}
	Alignment = info->Alignment == 0u ? 1u : info->Alignment;
	const size_t size = info->Size == 0u ? 1u : info->Size;
	Object = ::operator new(size, std::align_val_t { Alignment }, std::nothrow);
	if (Object != nullptr)
	{
		std::memset(Object, 0, size);
		info->Desc->Construct(Object);
	}
}

CTemporaryInstance::~CTemporaryInstance ()
{
	if (Object == nullptr)
	{
		return;
	}
	if (const STypeInfo* info = GetBound(Type); info != nullptr)
	{
		info->Desc->Destruct(Object);
	}
	::operator delete(Object, std::align_val_t { Alignment });
}

void ComputeTags (TypeId Type, const void* Object, std::vector<STagDecl>& Out)
{
	const STypeInfo* info = GetBound(Type);
	if (info == nullptr || Object == nullptr)
	{
		return;
	}
	for (const reflect::STagKeyInfo& key : info->TagKeys)
	{
		if (key.ComputedTag < 0 || static_cast<uint32>(key.ComputedTag) >= info->Desc->ComputedTags.size())
		{
			continue;
		}
		const reflect::SComputedTagDesc& tag = info->Desc->ComputedTags[static_cast<uint32>(key.ComputedTag)];
		reflect::SComputedValue value;
		if (tag.Compute == nullptr || !tag.Compute(Object, value))
		{
			continue;
		}
		STagDecl& decl = Out.emplace_back();
		decl.Key = FString(key.Name);
		decl.Value.Type = key.Type;
		if (key.Type == ETagType::Name || key.Type == ETagType::String)
		{
			decl.Value.Text = std::move(value.Text);
		}
		else
		{
			decl.Value.Bits = key.Type == ETagType::Bool ? (value.Bits != 0u ? 1u : 0u) : value.Bits;
		}
	}
}

void RunValidators (
	TypeId Type,
	const void* Object,
	const reflect::SValidateLookup* Lookup,
	FStringView FieldPrefix,
	const SAnalyzeInput& In,
	std::vector<SDiagnostic>& Out)
{
	if (Object != nullptr)
	{
		CValidatorWalk(Lookup, In, Out).Struct(Type, Object, FieldPrefix, 0u);
	}
}

std::optional<SRecordId> FindLookedUp (const CRegistryView& View, SAssetId64 Asset)
{
	return FindNamed(View, Asset, FStringView(), 0u);
}

reflect::SValidateLookup MakeViewLookup (const CRegistryView& View) noexcept
{
	reflect::SValidateLookup lookup;
	lookup.Context = const_cast<CRegistryView*>(&View);
	lookup.FindPrimary = &FindPrimary;
	lookup.FindRow = &FindRow;
	lookup.GetTag = &GetTag;
	return lookup;
}
}
