#include "Reflect/DocumentIO.h"

#include <algorithm>
#include <cstring>
#include <new>

#include "Diagnostics/Diagnostics.h"
#include "Reflect/DataTreeEdit.h"
#include "Reflect/TypeRegistry.h"


namespace frt::reflect
{
namespace
{
// Rules nest no deeper than this (a struct reaching itself through an array would recurse forever otherwise).
constexpr uint32 MaxRuleDepth = 12u;

constexpr FStringLiteral DefaultsKey = "Defaults";
constexpr FStringLiteral RowsKey = "Rows";
constexpr FStringLiteral TableKeyOrder[] = { DefaultsKey, RowsKey };
constexpr FStringLiteral VersionKeys[] = { "$version", "$rowVersion" };

[[nodiscard]] CTypeRegistry& GetRegistry (const SWalkOptions& Options) noexcept
{
	return Options.Registry != nullptr ? *Options.Registry : CTypeRegistry::Get();
}

[[nodiscard]] FString JoinPath (FStringView Path, FStringView Segment)
{
	if (Path.IsEmpty())
	{
		return FString(Segment);
	}
	FString joined(Path);
	joined += '.';
	joined += Segment;
	return joined;
}

// Collects the rules of a document type, depth first, into specs (the policy's spans are made once all exist).
class CRuleCollector
{
public:
	struct SSpec
	{
		FString Path;
		std::vector<FStringLiteral> KeyOrder;
		bool bFlow = false;
		bool bSortKeys = false;
	};

	explicit CRuleCollector (const CTypeRegistry& InRegistry) noexcept
		: Registry(InRegistry)
	{}

	// A value of Type at Path, held by a field with Flags (and its key field, for a keyed array).
	void AddValue (FStringView Path, TypeId Type, EFieldFlags Flags, FStringView KeyField, uint32 Depth)
	{
		const STypeInfo* info = Registry.Get(Type);
		for (uint32 level = 0u; info != nullptr && info->Kind == EKind::Optional && level < MaxRuleDepth; ++level)
		{
			info = Registry.Get(info->Element);
		}
		if (info == nullptr || Depth > MaxRuleDepth)
		{
			return;
		}
		const bool bFlow = HasAnyFlags(Flags, EFieldFlags::Flow);
		switch (info->Kind)
		{
		case EKind::Struct:
			AddStruct(Path, info->Id, bFlow, {}, Depth);
			return;
		case EKind::Array:
		{
			if (!KeyField.IsEmpty())
			{
				Specs.push_back({ FString(Path), {}, bFlow, true });
				AddStruct(JoinPath(Path, "*").View(), info->Element, false, KeyField, Depth + 1u);
				return;
			}
			if (bFlow)
			{
				Specs.push_back({ FString(Path), {}, true, false });
			}
			AddValue(JoinPath(Path, "*").View(), info->Element, EFieldFlags::None, {}, Depth + 1u);
			return;
		}
		case EKind::StringMap:
			Specs.push_back({ FString(Path), {}, bFlow, true });
			AddValue(JoinPath(Path, "*").View(), info->Element, EFieldFlags::None, {}, Depth + 1u);
			return;
		case EKind::Flags: case EKind::Custom:
			// A flags list and a custom value ([r, g, b, a], { Translation: [...] }) are written in flow style (§6.3.3).
			Specs.push_back({ FString(Path), {}, true, false });
			return;
		default:
			if (bFlow)
			{
				Specs.push_back({ FString(Path), {}, true, false });
			}
			return;
		}
	}

	// A struct's map at Path: its fields in descriptor order (a base's first; SkipField, a keyed element's key, left out),
	// flow when the field or the type says so; then each field's own rules.
	void AddStruct (FStringView Path, TypeId Type, bool bFieldFlow, FStringView SkipField, uint32 Depth)
	{
		const STypeInfo* info = Registry.Get(Type);
		if (info == nullptr || info->Kind != EKind::Struct || Depth > MaxRuleDepth)
		{
			return;
		}
		SSpec spec;
		spec.Path = FString(Path);
		spec.bFlow = bFieldFlow || HasAnyFlags(info->Flags, EFieldFlags::Flow);
		std::vector<std::pair<const SFieldInfo*, FStringLiteral>> fields;
		CollectFields(Type, SkipField, fields, 0u);
		for (const auto& field : fields)
		{
			spec.KeyOrder.push_back(field.second);
		}
		const bool bFlow = spec.bFlow;
		Specs.push_back(std::move(spec));
		if (bFlow)
		{
			return;   // everything below a flow node is flow, and its keys keep the struct's order there too
		}
		for (const auto& field : fields)
		{
			AddValue(JoinPath(Path, field.first->Name).View(), field.first->Type, field.first->Flags, field.first->KeyField,
				Depth + 1u);
		}
	}

	std::vector<SSpec> Specs;

private:
	// Serialized fields with the descriptor's own FStringLiteral names (the key order is a span of them), a base's first.
	void CollectFields (TypeId Type, FStringView SkipField, std::vector<std::pair<const SFieldInfo*, FStringLiteral>>& Out,
		uint32 Depth) const
	{
		const STypeInfo* info = Registry.Get(Type);
		if (info == nullptr || info->Kind != EKind::Struct || Depth > MaxRuleDepth)
		{
			return;
		}
		if (info->Base != InvalidTypeId)
		{
			CollectFields(info->Base, SkipField, Out, Depth + 1u);
		}
		const STypeDesc* desc = info->bBound ? info->Desc : nullptr;
		if (desc == nullptr || desc->Fields.size() != info->Fields.size())
		{
			return;   // a released type: no names to order by
		}
		for (size_t i = 0u; i < info->Fields.size(); ++i)
		{
			const SFieldInfo& field = info->Fields[i];
			if (HasAnyFlags(field.Flags, EFieldFlags::Transient) || (!SkipField.IsEmpty() && field.Name == SkipField))
			{
				continue;
			}
			Out.emplace_back(&field, desc->Fields[i].Name);
		}
	}

	const CTypeRegistry& Registry;
};


// Re-texts the scalars that have a descriptor, walking the source tree and its working copy together (the copy's
// structure is the source's: re-texting changes no shape, only scalar texts and custom values in place).
class CRetexter
{
public:
	CRetexter (CTypeRegistry& InRegistry, CDataTreeEdit& InEdit) noexcept
		: Registry(InRegistry)
		, Edit(InEdit)
	{}

	// Value (Source) at Node of Edit, which is entry Index of Parent (for a custom value's replacement).
	void Value (TypeId Type, HDataNode Source, uint32 Node, uint32 Parent, uint32 Index, FStringView KeyField, uint32 Depth)
	{
		const STypeInfo* info = Registry.Get(Type);
		if (info == nullptr || Depth > 64u || Source.IsNull())
		{
			return;
		}
		switch (info->Kind)
		{
		case EKind::Bool: case EKind::Int8: case EKind::Int16: case EKind::Int32: case EKind::Int64:
		case EKind::UInt8: case EKind::UInt16: case EKind::UInt32: case EKind::UInt64: case EKind::Float: case EKind::Double:
		{
			uint64 bits = 0u;
			if (!Source.IsScalar() || !ReadScalarAs(Source, info->Kind, bits))
			{
				return;   // left as written: the gatherer reports what its field cannot read
			}
			FString text;
			AppendScalarText(text, info->Kind, bits);
			if (text.View() != Source.GetText() || Source.GetScalarStyle() != EScalarStyle::Plain)
			{
				(void)Edit.SetScalarText(Node, text.View(), EScalarStyle::Plain);
			}
			return;
		}
		case EKind::Optional:
			Value(info->Element, Source, Node, Parent, Index, KeyField, Depth + 1u);
			return;
		case EKind::Struct:
			Struct(Type, Source, Node, Depth);
			return;
		case EKind::Array:
			if (Source.IsMap() && !KeyField.IsEmpty())
			{
				for (uint32 i = 0u; i < Source.GetCount(); ++i)
				{
					Struct(info->Element, Source.GetValue(i), Edit.GetValue(Node, i), Depth + 1u);
				}
			}
			else if (Source.IsSequence())
			{
				for (uint32 i = 0u; i < Source.GetCount(); ++i)
				{
					Value(info->Element, Source.GetValue(i), Edit.GetValue(Node, i), Node, i, {}, Depth + 1u);
				}
			}
			return;
		case EKind::StringMap:
			if (Source.IsMap())
			{
				for (uint32 i = 0u; i < Source.GetCount(); ++i)
				{
					Value(info->Element, Source.GetValue(i), Edit.GetValue(Node, i), Node, i, {}, Depth + 1u);
				}
			}
			return;
		case EKind::Custom:
			Custom(*info, Source, Parent, Index);
			return;
		default:
			return;   // strings and enum names are text; references keep their bytes (decision 15)
		}
	}

	void Struct (TypeId Type, HDataNode Source, uint32 Node, uint32 Depth)
	{
		if (!Source.IsMap() || Edit.GetKind(Node) != EDataNodeKind::Map)
		{
			return;
		}
		for (uint32 i = 0u; i < Source.GetCount(); ++i)
		{
			const FStringView key = Source.GetKey(i);
			if (key.StartsWith('$'))
			{
				continue;
			}
			const SFieldInfo* field = FindField(Type, key);
			if (field != nullptr)
			{
				Value(field->Type, Source.GetValue(i), Edit.GetValue(Node, i), Node, i, field->KeyField, Depth + 1u);
			}
		}
	}

private:
	[[nodiscard]] const SFieldInfo* FindField (TypeId Type, FStringView Key) const noexcept
	{
		for (uint32 pass = 0u; pass < 2u; ++pass)
		{
			TypeId current = Type;
			for (uint32 depth = 0u; depth < 64u && current != InvalidTypeId; ++depth)
			{
				const STypeInfo* info = Registry.Get(current);
				if (info == nullptr || info->Kind != EKind::Struct)
				{
					break;
				}
				for (const SFieldInfo& field : info->Fields)
				{
					if (HasAnyFlags(field.Flags, EFieldFlags::Transient))
					{
						continue;
					}
					if (pass == 0u ? field.Name == Key
						: std::find(field.FormerNames.begin(), field.FormerNames.end(), Key) != field.FormerNames.end())
					{
						return &field;
					}
				}
				current = info->Base;
			}
		}
		return nullptr;
	}

	// A custom value read by its ops and written back by them: its canonical form. One its ops cannot read stays.
	void Custom (const STypeInfo& Info, HDataNode Source, uint32 Parent, uint32 Index)
	{
		const STypeDesc* desc = Info.bBound ? Info.Desc : nullptr;
		const SCustomOps* ops = desc != nullptr ? desc->Custom : nullptr;
		if (ops == nullptr || ops->ReadTree == nullptr || ops->WriteTree == nullptr || desc->Construct == nullptr
			|| desc->Destruct == nullptr || Parent == CDataTreeEdit::InvalidNode)
		{
			return;
		}
		const size_t size = Info.Size == 0u ? 1u : Info.Size;
		const std::align_val_t alignment { Info.Alignment == 0u ? 1u : Info.Alignment };
		void* value = ::operator new(size, alignment);
		std::memset(value, 0, size);
		desc->Construct(value);
		CDataTree canonical;
		if (ops->ReadTree(Source, value, nullptr))
		{
			CDataTreeBuilder builder;
			if (!ops->WriteTree(value, builder) || !builder.Finish(canonical))
			{
				canonical = CDataTree();
			}
		}
		desc->Destruct(value);
		::operator delete(value, alignment);
		if (!canonical.IsEmpty())
		{
			CDataTree source;
			CDataTreeBuilder copy;
			if (copy.Subtree(Source) && copy.Finish(source) && !IsSameContent(source, canonical))
			{
				(void)Edit.SetSubtreeAt(Parent, Index, canonical.GetRoot());
			}
		}
	}

	CTypeRegistry& Registry;
	CDataTreeEdit& Edit;
};
}

CEmitPolicy::CEmitPolicy (std::vector<SRule> InRules)
	: Specs(std::move(InRules))
{
	// The spans point into Specs, which no longer changes (a move of the policy keeps its buffers).
	Rules.reserve(Specs.size());
	for (const SRule& spec : Specs)
	{
		SEmitRule rule;
		rule.Path = spec.Path.View();
		rule.KeyOrder = std::span<const FStringLiteral>(spec.KeyOrder.data(), spec.KeyOrder.size());
		rule.bFlow = spec.bFlow;
		rule.bSortKeys = spec.bSortKeys;
		Rules.push_back(rule);
	}
	Policy.Rules = std::span<const SEmitRule>(Rules.data(), Rules.size());
}

namespace
{
void CollectTypeRules (CRuleCollector& Collector, TypeId Type, TypeId RowType)
{
	const bool bTable = Type != InvalidTypeId && Type == core_types::Get().DataTable;
	if (bTable)
	{
		CRuleCollector::SSpec root;
		root.KeyOrder.assign(std::begin(TableKeyOrder), std::end(TableKeyOrder));
		Collector.Specs.push_back(std::move(root));
		Collector.Specs.push_back({ FString(RowsKey), {}, false, true });
		Collector.AddStruct(DefaultsKey, RowType, false, {}, 1u);
		Collector.AddStruct("Rows.*", RowType, false, {}, 1u);
	}
	else
	{
		Collector.AddStruct({}, Type, false, {}, 0u);
	}
}

std::vector<CEmitPolicy::SRule> TakeRules (CRuleCollector& Collector)
{
	std::vector<CEmitPolicy::SRule> rules;
	rules.reserve(Collector.Specs.size());
	for (CRuleCollector::SSpec& spec : Collector.Specs)
	{
		rules.push_back({ std::move(spec.Path), std::move(spec.KeyOrder), spec.bFlow, spec.bSortKeys });
	}
	return rules;
}

// The paths of the mappings keyed by $-ids that no descriptor names (below unknown keys): sorted by key like a string
// map ([G4], [G5]). Typed positions are followed through their descriptors; a key holding a '.' cannot be named by a
// rule path, so nothing below it is collected.
class CDollarMapCollector
{
public:
	explicit CDollarMapCollector (const CTypeRegistry& InRegistry) noexcept
		: Registry(InRegistry)
	{}

	void Typed (HDataNode Node, TypeId Type, FStringView KeyField, const FString& Path, uint32 Depth)
	{
		const STypeInfo* info = Registry.Get(Type);
		for (uint32 level = 0u; info != nullptr && info->Kind == EKind::Optional && level < MaxRuleDepth; ++level)
		{
			info = Registry.Get(info->Element);
		}
		if (info == nullptr || Depth > 64u)
		{
			Untyped(Node, Path, Depth);
			return;
		}
		switch (info->Kind)
		{
		case EKind::Struct:
			Struct(Node, info->Id, Path, Depth);
			return;
		case EKind::Array:
			if (Node.IsMap() && !KeyField.IsEmpty())
			{
				for (uint32 i = 0u; i < Node.GetCount(); ++i)
				{
					if (!Node.GetKey(i).Contains('.'))
					{
						Struct(Node.GetValue(i), info->Element, JoinPath(Path.View(), Node.GetKey(i)), Depth + 1u);
					}
				}
			}
			else if (Node.IsSequence())
			{
				for (uint32 i = 0u; i < Node.GetCount(); ++i)
				{
					Typed(Node.GetValue(i), info->Element, {}, JoinPath(Path.View(), FString::Format("{}", i).View()), Depth + 1u);
				}
			}
			return;
		case EKind::StringMap:
			for (uint32 i = 0u; i < Node.GetCount(); ++i)
			{
				if (!Node.GetKey(i).Contains('.'))
				{
					Typed(Node.GetValue(i), info->Element, {}, JoinPath(Path.View(), Node.GetKey(i)), Depth + 1u);
				}
			}
			return;
		default:
			return;
		}
	}

	void Struct (HDataNode Node, TypeId Type, const FString& Path, uint32 Depth)
	{
		if (!Node.IsMap())
		{
			return;
		}
		for (uint32 i = 0u; i < Node.GetCount(); ++i)
		{
			const FStringView key = Node.GetKey(i);
			if (key.Contains('.'))
			{
				continue;
			}
			const SFieldInfo* field = key.StartsWith('$') ? nullptr : FindField(Type, key);
			const FString path = JoinPath(Path.View(), key);
			if (field != nullptr)
			{
				Typed(Node.GetValue(i), field->Type, field->KeyField, path, Depth + 1u);
			}
			else
			{
				Untyped(Node.GetValue(i), path, Depth + 1u);
			}
		}
	}

	void Untyped (HDataNode Node, const FString& Path, uint32 Depth)
	{
		if (!Node.IsMap() || Depth > 64u)
		{
			return;
		}
		bool bDollarIds = Node.GetCount() > 0u;
		for (uint32 i = 0u; i < Node.GetCount(); ++i)
		{
			bDollarIds = bDollarIds && IsDollarIdKey(Node.GetKey(i));
			if (!Node.GetKey(i).Contains('.'))
			{
				Untyped(Node.GetValue(i), JoinPath(Path.View(), Node.GetKey(i)), Depth + 1u);
			}
		}
		if (bDollarIds)
		{
			Paths.push_back(Path);
		}
	}

	std::vector<FString> Paths;

private:
	[[nodiscard]] const SFieldInfo* FindField (TypeId Type, FStringView Key) const noexcept
	{
		TypeId current = Type;
		for (uint32 depth = 0u; depth < 64u && current != InvalidTypeId; ++depth)
		{
			const STypeInfo* info = Registry.Get(current);
			if (info == nullptr || info->Kind != EKind::Struct)
			{
				return nullptr;
			}
			for (const SFieldInfo& field : info->Fields)
			{
				if (!HasAnyFlags(field.Flags, EFieldFlags::Transient)
					&& (field.Name == Key || std::find(field.FormerNames.begin(), field.FormerNames.end(), Key) != field.FormerNames.end()))
				{
					return &field;
				}
			}
			current = info->Base;
		}
		return nullptr;
	}

	const CTypeRegistry& Registry;
};
}

CEmitPolicy MakeEmitPolicy (TypeId Type, TypeId RowType, const SWalkOptions& Options)
{
	CRuleCollector collector(GetRegistry(Options));
	CollectTypeRules(collector, Type, RowType);
	return CEmitPolicy(TakeRules(collector));
}

bool EmitDocument (const CDataTree& Tree, TypeId Type, FString& Out, SDiagnostic* OutError, const SWalkOptions& Options)
{
	Out.Clear();
	const HDataNode root = Tree.GetRoot();
	if (!root.IsMap())
	{
		if (OutError != nullptr)
		{
			OutError->Severity = ESeverity::Error;
			OutError->Line = root.GetLine();
			OutError->Column = root.GetColumn();
			OutError->Message = FString("a .frt document is a map");
		}
		return false;
	}
	CTypeRegistry& registry = GetRegistry(Options);
	CDataTreeEdit edit(Tree);
	const uint32 editRoot = edit.GetRoot();

	const bool bTable = Type != InvalidTypeId && Type == core_types::Get().DataTable;
	TypeId rowType = InvalidTypeId;
	if (bTable)
	{
		if (const HDataNode name = root.FindChild("$rowType"); name.IsScalar())
		{
			rowType = registry.Find(name.GetText()).Type;
		}
	}

	// Canonical scalars (decision 14), on the working copy.
	CRetexter retexter(registry, edit);
	if (bTable)
	{
		for (uint32 i = 0u; i < root.GetCount(); ++i)
		{
			const FStringView key = root.GetKey(i);
			const HDataNode value = root.GetValue(i);
			if (key == DefaultsKey)
			{
				retexter.Struct(rowType, value, edit.GetValue(editRoot, i), 1u);
			}
			else if (key == RowsKey && value.IsMap())
			{
				const uint32 rows = edit.GetValue(editRoot, i);
				for (uint32 r = 0u; r < value.GetCount(); ++r)
				{
					retexter.Struct(rowType, value.GetValue(r), edit.GetValue(rows, r), 2u);
				}
			}
		}
	}
	else
	{
		retexter.Struct(Type, root, editRoot, 0u);
	}

	// `$version` and `$rowVersion` only when above 1 (§3.8).
	for (const FStringLiteral key : VersionKeys)
	{
		const uint32 node = edit.FindChild(editRoot, key);
		if (node != CDataTreeEdit::InvalidNode && edit.AsInt64(node) == std::optional<int64>(1))
		{
			(void)edit.Remove(editRoot, key);
		}
	}

	CDataTree canonical;
	if (!edit.Finish(canonical, OutError))
	{
		return false;
	}
	// The rules: first the untyped mappings keyed by $-ids this document holds (sorted by key), then the type's.
	CRuleCollector collector(registry);
	CDollarMapCollector dollarMaps(registry);
	const HDataNode finishedRoot = canonical.GetRoot();
	if (bTable)
	{
		for (uint32 i = 0u; i < finishedRoot.GetCount(); ++i)
		{
			const FStringView key = finishedRoot.GetKey(i);
			const HDataNode value = finishedRoot.GetValue(i);
			if (key == DefaultsKey)
			{
				dollarMaps.Struct(value, rowType, FString(key), 1u);
			}
			else if (key == RowsKey && value.IsMap())
			{
				for (uint32 r = 0u; r < value.GetCount(); ++r)
				{
					if (!value.GetKey(r).Contains('.'))
					{
						dollarMaps.Struct(value.GetValue(r), rowType, JoinPath(key, value.GetKey(r)), 2u);
					}
				}
			}
			else if (!key.StartsWith('$') && !key.Contains('.'))
			{
				dollarMaps.Untyped(value, FString(key), 1u);
			}
		}
	}
	else
	{
		dollarMaps.Struct(finishedRoot, Type, FString(), 0u);
	}
	for (FString& path : dollarMaps.Paths)
	{
		collector.Specs.push_back({ std::move(path), {}, false, true });
	}
	CollectTypeRules(collector, Type, rowType);
	const CEmitPolicy policy(TakeRules(collector));
	return EmitCanonical(canonical, policy.Get(), Out, OutError);
}
}
