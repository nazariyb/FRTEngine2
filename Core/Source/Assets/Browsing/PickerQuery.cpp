#include "Assets/Browsing/PickerQuery.h"

#include <algorithm>
#include <utility>

#include "Assets/AssetTypes.h"
#include "Assets/Browsing/AssetTile.h"
#include "Assets/Registry/DataView.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryView.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/CanonicalEmitter.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeArchive.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/TypeRegistry.h"


#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
namespace
{
[[nodiscard]] FString JoinTypes (std::span<const reflect::TypeId> Types)
{
	FString text;
	for (size_t i = 0u; i < Types.size(); ++i)
	{
		text.Append(i == 0u ? "" : i + 1u == Types.size() ? " or " : ", ")
			.Append(GetShortTypeName(GetTypeName(Types[i])));
	}
	return text;
}
}


SAssetQuery MakePickerQuery (const PickerRequest_D& Request)
{
	SAssetQuery query;
	if (Request.bRow)
	{
		query.Scope(ERecordScope::Rows);
	}
	else if (Request.Target != reflect::InvalidTypeId)
	{
		query.Scope(ERecordScope::All);
	}
	if (Request.Target != reflect::InvalidTypeId)
	{
		query.OfType(GetTypeName(Request.Target));
	}
	if (!Request.Folder.IsEmpty())
	{
		query.InFolder(Request.Folder);
	}
	if (!Request.AllowedTypes.empty())
	{
		std::vector<SAssetQuery> allowed;
		for (const reflect::TypeId type : Request.AllowedTypes)
		{
			allowed.push_back(SAssetQuery().OfType(GetTypeName(type)));
		}
		query.AnyOf(std::move(allowed));
	}
	return query;
}

bool IsPickable (const CRegistryView& View, SRecordId Record)
{
	SAssetData data;
	if (!View.GetRecord(Record, data))
	{
		return false;
	}
	return !Record.IsSubEntry() || !data.Name.View().StartsWith("image:")
		|| HasAnyFlags(data.Flags, ERecordFlags::Embedded);
}

std::function<bool(const CRegistryView& View, SRecordId Record)> MakePickerFilter (const PickerRequest_D& Request)
{
	if (!Request.bExact && Request.Excluded.empty())
	{
		return IsPickable;
	}
	return [Request] (const CRegistryView& View, SRecordId Record) { return CanPick(View, Request, Record); };
}

bool CanPick (const CRegistryView& View, const PickerRequest_D& Request, SRecordId Record, FString* OutRefusal)
{
	const auto refuse = [OutRefusal] (FString Why)
	{
		if (OutRefusal != nullptr)
		{
			*OutRefusal = std::move(Why);
		}
		return false;
	};
	SAssetData data;
	if (!View.GetRecord(Record, data))
	{
		return refuse("it is not there any more");
	}
	const reflect::STypeInfo* const type = reflect::CTypeRegistry::Get().Get(data.Type);
	const bool bRow = Record.IsSubEntry() && type != nullptr && type->Role == reflect::ETypeRole::TableRow;
	const auto isOf = [&] (reflect::TypeId Type) { return View.IsOfType(Record, GetTypeName(Type)); };
	if (bRow != Request.bRow || (Request.Target != reflect::InvalidTypeId && !isOf(Request.Target))
		|| (Request.bExact && data.Type != Request.Target)
		|| (!Request.AllowedTypes.empty() && std::ranges::none_of(Request.AllowedTypes, isOf)))
	{
		const FString what = DescribeAssetType(View, Record);
		return refuse(FString::Format("wants {}, this is {}{}", DescribePicked(Request), bRow ? "row of " : "", what));
	}
	if (std::ranges::find(Request.Excluded, data.Id) != Request.Excluded.end())
	{
		return refuse("it is among those whose place is taken");
	}
	if (!IsPickable(View, Record))
	{
		return refuse("this image is a file beside the model: take the file");
	}
	return true;
}

std::vector<SRecordId> FindPickable (
	const CRegistryView& View,
	const PickerRequest_D& Request,
	std::span<const SAssetId> Assets,
	const SAssetQuery& Typed,
	std::shared_ptr<const VcsSnapshot_D> Vcs)
{
	std::vector<SRecordId> found;
	SAssetQuery query = Typed;
	SAssetQuery scope = MakePickerQuery(Request);
	for (const SAssetId& asset : Assets)
	{
		// By its present id: the one that was noted may be an old one, which leads there.
		const std::optional<SRecordId> record = View.Find(asset);
		SAssetData data;
		if (record && View.GetRecord(*record, data) && CanPick(View, Request, *record)
			&& std::ranges::find(found, *record) == found.end())
		{
			found.push_back(*record);
			scope.WithId(data.Id);
		}
	}
	if (found.empty())
	{
		return found;
	}
	RestrictQuery(query, scope);
	query.Order.reset();
	query.LimitCount = 0u;
	query.OffsetCount = 0u;
	SCompiledQuery compiled;
	std::vector<SRecordId> matched;
	if (!CompileQuery(View, query, std::move(Vcs), compiled))
	{
		return {};
	}
	(void)View.Run(compiled, matched);
	std::erase_if(found, [&] (SRecordId Record) { return std::ranges::find(matched, Record) == matched.end(); });
	return found;
}

SArchiveRef MakeReference (const CRegistryView& View, SRecordId Record)
{
	SAssetData data;
	if (!View.GetRecord(Record, data))
	{
		return {};
	}
	if (!Record.IsSubEntry())
	{
		return SArchiveRef::MakeAsset(data.Id.Guid, data.MountPath);
	}
	SAssetData owner;
	(void)View.GetRecord(View.GetOwner(Record), owner);
	const reflect::STypeInfo* const type = reflect::CTypeRegistry::Get().Get(data.Type);
	if (type != nullptr && type->Role == reflect::ETypeRole::TableRow)
	{
		const uint64 pin = data.Id.SubId != MakeRowId(data.Name) ? data.Id.SubId : 0u;
		return SArchiveRef::MakeRow(data.Id.Guid, data.Name, owner.MountPath, pin);
	}
	const bool bByLabel = View.Find(SAssetId { data.Id.Guid, MakeSubId(data.Name) }) == Record;
	return bByLabel
		? SArchiveRef::MakeSub(data.Id.Guid, data.Name, owner.MountPath)
		: SArchiveRef::MakeNative(data.Id, owner.MountPath);
}

FString MakeReferenceText (const CRegistryView& View, SRecordId Record)
{
	// As the value of a key, since only a reference below a document's root is written as one.
	constexpr FStringView key = "Reference";
	const SArchiveRef reference = MakeReference(View, Record);
	reflect::CDataTreeBuilder builder;
	reflect::CDataTree tree;
	FString text;
	if (reference.IsNull() || !builder.BeginMap(0u, 0u) || !builder.Key(key, 0u, 0u)
		|| !reflect::WriteAssetRefNode(builder, reference) || !builder.End() || !builder.Finish(tree)
		|| !reflect::EmitCanonical(tree, {}, text))
	{
		return {};
	}
	return FString(text.View().RightChop(key.Len() + 1u).TrimStartAndEnd());
}

std::optional<SRecordId> FindByReferenceText (const CRegistryView& View, FStringView Text)
{
	const FStringView text = Text.TrimStartAndEnd();
	if (text.StartsWith('{'))
	{
		reflect::CDataTree tree;
		SArchiveRef reference;
		if (!reflect::ParseYaml(text, tree) || !reflect::ReadAssetRefNode(tree.GetRoot(), reference)
			|| reference.IsNull())
		{
			return std::nullopt;
		}
		return View.Find(reference.Id);
	}
	return text.StartsWith('/') ? View.FindByPath(text)
		: text.Contains(':') ? View.FindPrimaryText(text)
		: std::nullopt;
}

FString DescribePicked (const PickerRequest_D& Request)
{
	const FString types = !Request.AllowedTypes.empty() ? JoinTypes(Request.AllowedTypes)
		: Request.Target != reflect::InvalidTypeId ? FString(GetShortTypeName(GetTypeName(Request.Target)))
		: FString("asset");
	return Request.bRow ? FString::Format("row of {}", types) : types;
}

std::vector<FString> FindRowColumns (reflect::TypeId RowType, uint32 MaxColumns)
{
	std::vector<FString> columns;
	for (const reflect::STagKeyInfo& key : GetTagKeys(RowType))
	{
		if (columns.size() >= MaxColumns)
		{
			break;
		}
		if (HasAnyFlags(key.Flags, ETagFlags::Hidden))
		{
			continue;
		}
		switch (key.Type)
		{
			case ETagType::Int64:
			case ETagType::Double:
			case ETagType::Enum:
			case ETagType::Name:
			case ETagType::String: columns.emplace_back(key.Name); break;
			case ETagType::None:
			case ETagType::Bool:
			case ETagType::AssetRef:
			case ETagType::RowRef: break;
		}
	}
	return columns;
}
}
#endif
