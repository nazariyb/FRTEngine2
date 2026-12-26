#include "Assets/Registry/AssetQuery.h"

#include <iterator>
#include <utility>

#include "Assets/Registry/TypedQuery.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
namespace
{
constexpr FStringLiteral SystemPredicateNames[] = {
	"broken-ref", "unused", "legacy-ref", "excluded", "problem", "stale-tags", "primary", "redirected", "unsaved",
	"pending-meta",
};
static_assert(std::size(SystemPredicateNames) == SystemPredicateCount);
}


FStringLiteral GetSystemPredicateName (ESystemPredicate Predicate) noexcept
{
	static constexpr FStringLiteral Unknown = "unknown";
	const uint32 index = static_cast<uint32>(Predicate);
	return index < SystemPredicateCount ? SystemPredicateNames[index] : Unknown;
}

std::optional<ESystemPredicate> FindSystemPredicate (FStringView Name) noexcept
{
	for (uint32 i = 0u; i < SystemPredicateCount; ++i)
	{
		if (Name.Equals<ESearchCase::IgnoreCaseAscii>(SystemPredicateNames[i]))
		{
			return static_cast<ESystemPredicate>(i);
		}
	}
	return std::nullopt;
}

bool HasSystemPredicateData (ESystemPredicate Predicate) noexcept
{
	return Predicate != ESystemPredicate::Unsaved;
}


// ---------------- Builder ----------------

SAssetQuery::SAssetQuery () = default;
SAssetQuery::~SAssetQuery () = default;
SAssetQuery::SAssetQuery (const SAssetQuery& Other) = default;
SAssetQuery::SAssetQuery (SAssetQuery&& Other) noexcept = default;
SAssetQuery& SAssetQuery::operator= (const SAssetQuery& Other) = default;
SAssetQuery& SAssetQuery::operator= (SAssetQuery&& Other) noexcept = default;

SAssetQuery& SAssetQuery::OfType (FStringView TypeName, bool bIncludeDerived)
{
	Types.push_back({ FString(TypeName), bIncludeDerived, 0u });
	return *this;
}

SAssetQuery& SAssetQuery::InFolder (FStringView MountPath, bool bRecursive)
{
	Folders.push_back({ FString(MountPath), bRecursive, 0u });
	return *this;
}

SAssetQuery& SAssetQuery::WithLabel (FStringView Label)
{
	Labels.push_back({ FString(Label), false, 0u });
	return *this;
}

SAssetQuery& SAssetQuery::WithoutLabel (FStringView Label)
{
	Labels.push_back({ FString(Label), true, 0u });
	return *this;
}

SAssetQuery& SAssetQuery::WithId (const SAssetId& Id)
{
	Guids.push_back(Id);
	return *this;
}

SAssetQuery& SAssetQuery::Scope (ERecordScope InRecords)
{
	Records = InRecords;
	return *this;
}

SAssetQuery& SAssetQuery::RowsOf (const SAssetId& Table)
{
	Tables.push_back({ Table, FString(), 0u });
	Records = ERecordScope::Rows;
	return *this;
}

SAssetQuery& SAssetQuery::RowsOf (FStringView TableName)
{
	Tables.push_back({ SAssetId {}, FString(TableName), 0u });
	Records = ERecordScope::Rows;
	return *this;
}

SAssetQuery& SAssetQuery::Where (FStringView TagName, ECompare Op, STagValue Value)
{
	SQueryPredicate predicate;
	predicate.Key = FString(TagName);
	predicate.Op = Op;
	predicate.Values.push_back(std::move(Value));
	Predicates.push_back(std::move(predicate));
	return *this;
}

SAssetQuery& SAssetQuery::Where (FStringView TagName, ECompare Op)
{
	SQueryPredicate predicate;
	predicate.Key = FString(TagName);
	predicate.Op = Op;
	Predicates.push_back(std::move(predicate));
	return *this;
}

SAssetQuery& SAssetQuery::WhereIn (FStringView TagName, std::span<const STagValue> Values)
{
	SQueryPredicate predicate;
	predicate.Key = FString(TagName);
	predicate.Op = ECompare::In;
	predicate.Values.assign(Values.begin(), Values.end());
	Predicates.push_back(std::move(predicate));
	return *this;
}

SAssetQuery& SAssetQuery::AnyOf (std::initializer_list<SAssetQuery> Alternatives)
{
	return AnyOf(std::vector<SAssetQuery>(Alternatives));
}

SAssetQuery& SAssetQuery::AnyOf (std::vector<SAssetQuery> Alternatives)
{
	SQueryAnyOf group;
	group.Alternatives = std::move(Alternatives);
	AnyOfGroups.push_back(std::move(group));
	return *this;
}

SAssetQuery& SAssetQuery::References (const SAssetId& Target, bool bTransitive, EDepFlags Mask)
{
	Graph.push_back({ EQueryGraphDirection::References, Target, FString(), bTransitive, Mask, 0u });
	return *this;
}

SAssetQuery& SAssetQuery::References (FStringView Target, bool bTransitive, EDepFlags Mask)
{
	Graph.push_back({ EQueryGraphDirection::References, SAssetId {}, FString(Target), bTransitive, Mask, 0u });
	return *this;
}

SAssetQuery& SAssetQuery::ReferencedBy (const SAssetId& Source, bool bTransitive, EDepFlags Mask)
{
	Graph.push_back({ EQueryGraphDirection::ReferencedBy, Source, FString(), bTransitive, Mask, 0u });
	return *this;
}

SAssetQuery& SAssetQuery::ReferencedBy (FStringView Source, bool bTransitive, EDepFlags Mask)
{
	Graph.push_back({ EQueryGraphDirection::ReferencedBy, SAssetId {}, FString(Source), bTransitive, Mask, 0u });
	return *this;
}

SAssetQuery& SAssetQuery::Is (ESystemPredicate Predicate)
{
	SystemPredicates.push_back({ Predicate, 0u });
	return *this;
}

SAssetQuery& SAssetQuery::Text (FStringView Substring)
{
	TextTerms.push_back({ FString(Substring), 0u });
	return *this;
}

SAssetQuery& SAssetQuery::OrderBy (FStringView TagName, bool bAscending)
{
	Order = SQueryOrder { FString(TagName), bAscending, 0u };
	return *this;
}

SAssetQuery& SAssetQuery::Limit (uint32 Count, uint32 Offset)
{
	LimitCount = Count;
	OffsetCount = Offset;
	return *this;
}

bool SAssetQuery::IsUnrestricted () const noexcept
{
	return Types.empty() && Folders.empty() && Labels.empty() && Guids.empty() && Tables.empty() && Predicates.empty()
		&& AnyOfGroups.empty() && TextTerms.empty() && Graph.empty() && SystemPredicates.empty();
}


// ---------------- Describe ----------------


namespace
{
// A value as Describe prints it: quoted text in '...', typed values by type.
void AppendValue (FString& Out, const STagValue& Value)
{
	switch (Value.Type)
	{
		case ETagType::None:
			if (Value.IsQuotedLiteral())
			{
				Out += '\'';
				Out += Value.Text;
				Out += '\'';
			}
			else
			{
				Out += Value.Text;
			}
			return;
		case ETagType::Int64: Out.AppendNumber(Value.AsInt64()); return;
		case ETagType::Double: Out.AppendNumber(Value.AsDouble()); return;
		case ETagType::Bool: Out += Value.AsBool() ? "true" : "false"; return;
		case ETagType::Name:
		case ETagType::String:
			Out += '"';
			Out += Value.Text;
			Out += '"';
			return;
		case ETagType::Enum:
		case ETagType::AssetRef:
		case ETagType::RowRef: Out.AppendFormat("{}#{}", enum_::ToString(Value.Type), Value.Bits); return;
	}
}

void AppendId (FString& Out, const SAssetId& Id)
{
	Out += Id.Guid.ToString();
	if (Id.SubId != 0u)
	{
		Out.AppendFormat(":{:016x}", Id.SubId);
	}
}

void AppendSeparator (FString& Out)
{
	if (!Out.IsEmpty())
	{
		Out += ' ';
	}
}

void DescribeInto (const SAssetQuery& Query, FString& Out)
{
	for (const SQueryText& text : Query.TextTerms)
	{
		AppendSeparator(Out);
		Out.AppendFormat("text:\"{}\"", text.Text);
	}
	for (const SQueryType& type : Query.Types)
	{
		AppendSeparator(Out);
		Out.AppendFormat("type{}{}", type.bIncludeDerived ? ":" : "=", type.Name);
	}
	for (const SQueryFolder& folder : Query.Folders)
	{
		AppendSeparator(Out);
		Out.AppendFormat("dir{}{}", folder.bRecursive ? ":" : "=", folder.MountPath);
	}
	for (const SQueryLabel& label : Query.Labels)
	{
		AppendSeparator(Out);
		Out.AppendFormat("{}label:{}", label.bExclude ? "-" : "", label.Label);
	}
	for (const SAssetId& id : Query.Guids)
	{
		AppendSeparator(Out);
		Out += "id:";
		AppendId(Out, id);
	}
	if (Query.Records != ERecordScope::Assets)
	{
		AppendSeparator(Out);
		Out.AppendFormat("records:{}", enum_::ToString(Query.Records));
	}
	for (const SQueryTable& table : Query.Tables)
	{
		AppendSeparator(Out);
		Out += "table:";
		if (table.Table.IsValid())
		{
			AppendId(Out, table.Table);
		}
		else
		{
			Out += table.Name;
		}
	}
	for (const SQueryPredicate& predicate : Query.Predicates)
	{
		AppendSeparator(Out);
		Out.AppendFormat("where:{} {}", predicate.Key, enum_::ToString(predicate.Op));
		if (predicate.Op == ECompare::In)
		{
			Out += " (";
			for (size_t i = 0u; i < predicate.Values.size(); ++i)
			{
				if (i != 0u)
				{
					Out += ',';
				}
				AppendValue(Out, predicate.Values[i]);
			}
			Out += ')';
		}
		else
		{
			for (const STagValue& value : predicate.Values)
			{
				Out += ' ';
				AppendValue(Out, value);
			}
		}
	}
	for (const SQueryGraph& graph : Query.Graph)
	{
		AppendSeparator(Out);
		Out += graph.Direction == EQueryGraphDirection::References ? "ref:" : "dep:";
		if (graph.bTransitive)
		{
			Out += '~';
		}
		if (graph.Target.IsValid())
		{
			AppendId(Out, graph.Target);
		}
		else
		{
			Out += graph.TargetText;
		}
		if (static_cast<uint16>(graph.Mask) != 0u)
		{
			Out.AppendFormat("[mask {:#x}]", static_cast<uint16>(graph.Mask));
		}
	}
	for (const SQuerySystemPredicate& system : Query.SystemPredicates)
	{
		AppendSeparator(Out);
		Out.AppendFormat("is:{}", GetSystemPredicateName(system.Predicate));
	}
	for (const SQueryAnyOf& group : Query.AnyOfGroups)
	{
		AppendSeparator(Out);
		Out += "any(";
		for (size_t i = 0u; i < group.Alternatives.size(); ++i)
		{
			if (i != 0u)
			{
				Out += " | ";
			}
			FString alternative;
			DescribeInto(group.Alternatives[i], alternative);
			Out += alternative;
		}
		Out += ')';
	}
	if (Query.Order)
	{
		AppendSeparator(Out);
		Out.AppendFormat("order:{} {}", Query.Order->Key, Query.Order->bAscending ? "asc" : "desc");
	}
	if (Query.LimitCount != 0u || Query.OffsetCount != 0u)
	{
		AppendSeparator(Out);
		Out.AppendFormat("limit:{}", Query.LimitCount);
		if (Query.OffsetCount != 0u)
		{
			Out.AppendFormat(" offset:{}", Query.OffsetCount);
		}
	}
}
}


FString SAssetQuery::Describe () const
{
	FString text;
	DescribeInto(*this, text);
	return text;
}
}


namespace frt::assets::typed_query
{
FStringView FindFieldKey (FStringView TypeName, uint32 Offset, uint32 Size) noexcept
{
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	const reflect::STypeInfo* info = types.Get(types.Find(TypeName).Type);
	// T's fields, then each base's (a base sits at offset 0, so its fields' offsets are T's), bounded against a cycle.
	for (uint32 depth = 0u; info != nullptr && depth < reflect::CTypeRegistry::MaxTypes; ++depth)
	{
		for (const reflect::SFieldInfo& field : info->Fields)
		{
			if (field.Type != reflect::InvalidTypeId && field.Offset == Offset && field.Size == Size)
			{
				return field.Name;
			}
		}
		info = info->Base != reflect::InvalidTypeId ? types.Get(info->Base) : nullptr;
	}
	return FStringView();
}
}
