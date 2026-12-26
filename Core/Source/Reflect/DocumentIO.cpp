#include "Reflect/DocumentIO.h"

#include <algorithm>
#include <cstring>
#include <new>
#include <unordered_set>

#include "Diagnostics/Diagnostics.h"
#include "Reflect/DataTreeEdit.h"
#include "Reflect/TypeRegistry.h"


namespace frt::reflect
{
namespace
{
constexpr FStringLiteral DefaultsKey = "Defaults";
constexpr FStringLiteral RowsKey = "Rows";
// The reserved document key of inheritance (§6.4; M7 decision 14: a material's `base:`): written after the `$`-keys and
// before the fields in every document, whatever its type, so inheritance for more types changes no writer.
constexpr FStringLiteral BaseKey = "base";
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


/**
 * Brings a document's working copy into its canonical form, walking the source tree and the copy together, depth first,
 * as deep as the walkers go (MaxWalkDepth) and at no cost per type path (a struct that reaches itself is followed only as
 * far as the document nests it):
 * - scalars with a descriptor re-texted (decision 14) and custom values re-written by their ops, in place;
 * - every map put in order on the copy itself (SetEntryOrder), after its children: a struct's fields in descriptor order
 *   (a base's first, by exact name), then every other key in its original order (unknown keys, and a former name the
 *   current name stands beside); keyed arrays, string maps, a table's rows and mappings keyed by `$`-ids (typed or not)
 *   by key bytes; a table's root as `Defaults`, `Rows`, then the rest; and at every document's root, whatever its type,
 *   the reserved `base` key (§6.4) before everything else. The emitter keeps a map's order, after its `$`-keys (its own
 *   rule), so the copy's order is the output's: `$type`, `$version`, `base`, then the fields.
 * - the flow positions collected as rule paths with '*' for every key of a keyed array, a string map or the rows and for
 *   every sequence item, so one rule covers a field in every row and element ("Rows.*.Tint"): the patterns that occur,
 *   never one per node or per type path.
 * Re-texting and replacing change no shape and no index, and a map is ordered only after its children, so the source's
 * index of a child is the copy's while the walk is below it.
 */
class CCanonicalizer
{
public:
	CCanonicalizer (const CTypeRegistry& InRegistry, CDataTreeEdit& InEdit) noexcept
		: Registry(InRegistry)
		, Edit(InEdit)
	{}

	void Document (TypeId Type, HDataNode Root)
	{
		const uint32 editRoot = Edit.GetRoot();
		const bool bTable = Type != InvalidTypeId && Type == core_types::Get().DataTable;
		if (!bTable)
		{
			Struct(Type, Root, editRoot, {}, FString(), false, false, 0u);
			BaseFirst(editRoot);
			return;
		}
		TypeId rowType = InvalidTypeId;
		if (const HDataNode name = Root.FindChild("$rowType"); name.IsScalar())
		{
			rowType = Registry.Find(name.GetText()).Type;   // FormerTypeNames resolved
		}
		for (uint32 i = 0u; i < Root.GetCount(); ++i)
		{
			const FStringView key = Root.GetKey(i);
			const HDataNode value = Root.GetValue(i);
			const uint32 node = Edit.GetValue(editRoot, i);
			if (key == DefaultsKey)
			{
				Struct(rowType, value, node, {}, FString(DefaultsKey), false, false, 1u);
			}
			else if (key == RowsKey && value.IsMap())
			{
				const FString rowPattern = JoinPath(RowsKey, "*");
				for (uint32 r = 0u; r < value.GetCount(); ++r)
				{
					Struct(rowType, value.GetValue(r), Edit.GetValue(node, r), {}, rowPattern, false, false, 2u);
				}
				SortByKey(node);
			}
			else
			{
				Untyped(value, node, 1u);
			}
		}
		// `base`, `Defaults`, `Rows`, then the rest in its order.
		std::vector<uint32> order;
		order.reserve(Root.GetCount());
		for (const FStringLiteral key : { BaseKey, DefaultsKey, RowsKey })
		{
			if (const std::optional<uint32> index = Root.FindKeyIndex(key))
			{
				order.push_back(*index);
			}
		}
		for (uint32 i = 0u; i < Root.GetCount(); ++i)
		{
			if (Root.GetKey(i) != BaseKey && Root.GetKey(i) != DefaultsKey && Root.GetKey(i) != RowsKey)
			{
				order.push_back(i);
			}
		}
		(void)Edit.SetEntryOrder(editRoot, order);
	}

	// The rule paths of the flow positions found, each once, in the order found.
	std::vector<FString> FlowPatterns;

private:
	// The root's `base` key first (the emitter puts the `$`-keys before it), the rest in the order the walk gave them.
	void BaseFirst (uint32 Root)
	{
		const std::optional<uint32> base = Edit.FindKeyIndex(Root, BaseKey);
		if (!base.has_value() || *base == 0u)
		{
			return;
		}
		std::vector<uint32> order;
		order.reserve(Edit.GetCount(Root));
		order.push_back(*base);
		for (uint32 i = 0u; i < Edit.GetCount(Root); ++i)
		{
			if (i != *base)
			{
				order.push_back(i);
			}
		}
		(void)Edit.SetEntryOrder(Root, order);
	}

	void AddFlow (const FString& Pattern)
	{
		if (Seen.insert(Pattern).second)
		{
			FlowPatterns.push_back(Pattern);
		}
	}

	// A value of Type held by a field with FieldFlags (and its key field, for a keyed array) at Source / Node, which is
	// entry Index of Parent (for a custom value's replacement); Pattern is its rule path; bUnderFlow: below a flow node.
	void Value (
		TypeId Type,
		EFieldFlags FieldFlags,
		FStringView KeyField,
		HDataNode Source,
		uint32 Node,
		uint32 Parent,
		uint32 Index,
		const FString& Pattern,
		bool bUnderFlow,
		uint32 Depth)
	{
		const STypeInfo* info = Registry.Get(Type);
		for (uint32 level = 0u; info != nullptr && info->Kind == EKind::Optional && level < MaxWalkDepth; ++level)
		{
			info = Registry.Get(info->Element);
		}
		if (Depth > MaxWalkDepth || Source.IsNull())
		{
			return;
		}
		if (info == nullptr)
		{
			Untyped(Source, Node, Depth);
			return;
		}
		const bool bCollection = Source.IsMap() || Source.IsSequence();
		bool bFlow = bUnderFlow;
		if (!bUnderFlow && bCollection && info->Kind != EKind::Struct
			&& (HasAnyFlags(FieldFlags, EFieldFlags::Flow) || info->Kind == EKind::Flags
				|| info->Kind == EKind::Custom))
		{
			// A flags list and a custom value ([r, g, b, a], { Translation: [...] }) are flow (§6.3.3), and so is what a
			// field marks meta::Flow.
			AddFlow(Pattern);
			bFlow = true;
		}
		switch (info->Kind)
		{
			case EKind::Bool:
			case EKind::Int8:
			case EKind::Int16:
			case EKind::Int32:
			case EKind::Int64:
			case EKind::UInt8:
			case EKind::UInt16:
			case EKind::UInt32:
			case EKind::UInt64:
			case EKind::Float:
			case EKind::Double:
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
			case EKind::Struct:
				Struct(
					info->Id, Source, Node, {}, Pattern, HasAnyFlags(FieldFlags, EFieldFlags::Flow), bUnderFlow, Depth);
				return;
			case EKind::Array:
			{
				const FString itemPattern = JoinPath(Pattern.View(), "*");
				if (Source.IsMap() && !KeyField.IsEmpty())
				{
					for (uint32 i = 0u; i < Source.GetCount(); ++i)
					{
						Struct(
							info->Element, Source.GetValue(i), Edit.GetValue(Node, i), KeyField, itemPattern, false,
							bFlow, Depth + 1u);
					}
					SortByKey(Node);
				}
				else if (Source.IsSequence())
				{
					for (uint32 i = 0u; i < Source.GetCount(); ++i)
					{
						Value(
							info->Element, EFieldFlags::None, {}, Source.GetValue(i), Edit.GetValue(Node, i), Node, i,
							itemPattern, bFlow, Depth + 1u);
					}
				}
				return;
			}
			case EKind::StringMap:
				if (Source.IsMap())
				{
					const FString itemPattern = JoinPath(Pattern.View(), "*");
					for (uint32 i = 0u; i < Source.GetCount(); ++i)
					{
						Value(
							info->Element, EFieldFlags::None, {}, Source.GetValue(i), Edit.GetValue(Node, i), Node, i,
							itemPattern, bFlow, Depth + 1u);
					}
					SortByKey(Node);
				}
				return;
			case EKind::Custom: Custom(*info, Source, Parent, Index); return;
			default: return;   // strings and enum names are text; references keep their bytes (decision 15)
		}
	}

	// A struct's map: its fields walked, then put in descriptor order. SkipField, a keyed element's key, is no field here.
	void Struct (
		TypeId Type,
		HDataNode Source,
		uint32 Node,
		FStringView SkipField,
		const FString& Pattern,
		bool bFieldFlow,
		bool bUnderFlow,
		uint32 Depth)
	{
		if (!Source.IsMap() || Edit.GetKind(Node) != EDataNodeKind::Map || Depth > MaxWalkDepth)
		{
			return;
		}
		const STypeInfo* info = Registry.Get(Type);
		if (info == nullptr || info->Kind != EKind::Struct)
		{
			Untyped(Source, Node, Depth);
			return;
		}
		bool bFlow = bUnderFlow;
		if (!bUnderFlow && (bFieldFlow || HasAnyFlags(info->Flags, EFieldFlags::Flow)))
		{
			AddFlow(Pattern);
			bFlow = true;
		}
		for (uint32 i = 0u; i < Source.GetCount(); ++i)
		{
			const FStringView key = Source.GetKey(i);
			const HDataNode value = Source.GetValue(i);
			const uint32 node = Edit.GetValue(Node, i);
			bool bFormer = false;
			const SFieldInfo* field = key.StartsWith('$') || (!SkipField.IsEmpty() && key == SkipField)
				? nullptr
				: FindSerializedField(Registry, Type, key, &bFormer);
			if (field != nullptr && bFormer && Source.FindChild(field->Name).IsValid())
			{
				field = nullptr;   // the current name stands beside it: an unknown key, kept byte for byte
			}
			if (field != nullptr)
			{
				Value(
					field->Type, field->Flags, field->KeyField, value, node, Node, i, JoinPath(Pattern.View(), key),
					bFlow, Depth + 1u);
			}
			else
			{
				Untyped(value, node, Depth + 1u);
			}
		}
		// Fields in descriptor order (a base's first; SkipField and transient fields have no place), then the rest as
		// written.
		std::vector<uint32> order;
		order.reserve(Source.GetCount());
		std::vector<bool> placed(Source.GetCount(), false);
		PlaceFields(Type, Source, SkipField, order, placed, 0u);
		for (uint32 i = 0u; i < Source.GetCount(); ++i)
		{
			if (!placed[i])
			{
				order.push_back(i);
			}
		}
		(void)Edit.SetEntryOrder(Node, order);
	}

	void PlaceFields (
		TypeId Type,
		HDataNode Source,
		FStringView SkipField,
		std::vector<uint32>& Order,
		std::vector<bool>& Placed,
		uint32 Depth) const
	{
		const STypeInfo* info = Registry.Get(Type);
		if (info == nullptr || info->Kind != EKind::Struct || Depth > MaxWalkDepth)
		{
			return;
		}
		if (info->Base != InvalidTypeId)
		{
			PlaceFields(info->Base, Source, SkipField, Order, Placed, Depth + 1u);
		}
		for (const SFieldInfo& field : info->Fields)
		{
			if (HasAnyFlags(field.Flags, EFieldFlags::Transient) || (!SkipField.IsEmpty() && field.Name == SkipField))
			{
				continue;
			}
			if (const std::optional<uint32> index = Source.FindKeyIndex(field.Name); index && !Placed[*index])
			{
				Placed[*index] = true;
				Order.push_back(*index);
			}
		}
	}

	// What no descriptor reaches (unknown keys, `$`-keys, an unknown type): only a mapping keyed by `$`-ids is ordered
	// (by key, [G4], [G5]); everything else keeps its order.
	void Untyped (HDataNode Source, uint32 Node, uint32 Depth)
	{
		if (Depth > MaxWalkDepth || !(Source.IsMap() || Source.IsSequence()))
		{
			return;
		}
		for (uint32 i = 0u; i < Source.GetCount(); ++i)
		{
			Untyped(Source.GetValue(i), Edit.GetValue(Node, i), Depth + 1u);
		}
		if (IsDollarIdMap(Source))
		{
			SortByKey(Node);
		}
	}

	// A map's entries by key bytes (ordinal), on the copy.
	void SortByKey (uint32 Node)
	{
		const uint32 count = Edit.GetCount(Node);
		std::vector<uint32> order(count);
		for (uint32 i = 0u; i < count; ++i)
		{
			order[i] = i;
		}
		std::stable_sort(
			order.begin(), order.end(),
			[this, Node] (uint32 A, uint32 B) { return Edit.GetKey(Node, A) < Edit.GetKey(Node, B); });
		(void)Edit.SetEntryOrder(Node, order);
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

	const CTypeRegistry& Registry;
	CDataTreeEdit& Edit;
	std::unordered_set<FString> Seen;
};


/**
 * EmitDocument's emitter policy: one bFlow rule per flow position the canonicalizer met, owning the paths the
 * SEmitPolicy's spans point at. The order is no rule (it is put on the working copy), so the policy alone is not a
 * writer. Not copyable or movable: the spans point into its own vectors.
 */
class CFlowPolicy
{
public:
	explicit CFlowPolicy (std::vector<FString> InPaths)
		: Paths(std::move(InPaths))
	{
		Rules.reserve(Paths.size());
		for (const FString& path : Paths)
		{
			SEmitRule rule;
			rule.Path = path.View();
			rule.bFlow = true;
			Rules.push_back(rule);
		}
		Policy.Rules = std::span<const SEmitRule>(Rules.data(), Rules.size());
	}

	CFlowPolicy (const CFlowPolicy&) = delete;
	CFlowPolicy& operator= (const CFlowPolicy&) = delete;

	[[nodiscard]] const SEmitPolicy& Get () const noexcept { return Policy; }

private:
	std::vector<FString> Paths;
	std::vector<SEmitRule> Rules;
	SEmitPolicy Policy;
};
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
	CDataTreeEdit edit(Tree);
	const uint32 editRoot = edit.GetRoot();
	CCanonicalizer canonicalizer(GetRegistry(Options), edit);
	canonicalizer.Document(Type, root);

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
	const CFlowPolicy policy(std::move(canonicalizer.FlowPatterns));
	return EmitCanonical(canonical, policy.Get(), Out, OutError);
}
}
