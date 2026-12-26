#include "Assets/Pipeline/Gather.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <map>
#include <optional>
#include <unordered_map>

#include "Asserts.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "Assets/Pipeline/DataValidation.h"
#include "Assets/Pipeline/Importers/ImporterUtils.h"
#include "Containers/StringMap.h"
#include "Reflect/CookedWriter.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeArchive.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"
#include "Unicode/Ascii.h"


/**
 * GatherFromTree (design §5.5 step 2-3, §6.5, §6.8 layer 1): one walk of the document's tree along the reflected type,
 * through the registry's copy of it (STypeInfo; a module's descriptor only for computed tags, validators, custom ops and
 * editor metadata, while bound).
 *
 * The walk reads the effective value (§6.5) without building a merged tree: a struct level looks each field up in every
 * layer (a data asset: the document; a row: the table's `Defaults:` under the row), and the field's merge unit
 * (reflect::GetMergeUnit, the one switch) decides what the layers give it: the topmost value whole, or the layers' maps
 * merged per field or per key. The null rule is TreeWalkers.h's, through reflect::IsNullValueKind: a null on an optional
 * or reference field is its empty value (no tag, no edge); any other null is a tombstone (the C++ default).
 *
 * The C++ defaults are the bottom layer, as for ReadEffective (MergeLayers over [C++ defaults, Defaults:, own]): each
 * struct level carries the C++ default of the object being read (the type's default tree, CTypeRegistry::
 * GetDefaultsTree, for the record and for a container's element; the field's own default inside it), and
 * - a scalar no layer holds takes the type's precomputed default tag value (STagKeyInfo::bHasDefault), so a query on a
 *   default matches files that never wrote it;
 * - a container, a flag set or a struct no layer holds is walked from that default, for the multi-value tags below it
 *   (FireModes.Name of a default entry, the RoundsPerMinute a keyed entry leaves out), with no problem, edge or Unique
 *   value from it (a typed reference has no text form in a default: no edge either, and its null there is no empty
 *   value, so a scalar reference key keeps STagKeyInfo's default); only a field with a tag key below it is walked so
 *   (SPlanField::bMultiBelow, bTagBelow), and inside a default only such fields;
 * - an optional the document engages is engaged afresh by a read (TOptionalOps::Add), so below it the payload type's
 *   default holds, not the optional's C++ default, unless it merges per field over an engaged default (MergeLayers'
 *   defaults layer); there the scalar keys are tagged from the walked default too (bScalarDefaults), since STagKeyInfo's
 *   default is the record's default instance's (a reference key there keeps it: no text form, see above);
 * - a keyed array or string map on a per-field path from the record (the record, Instanceable and Component structs)
 *   merges per key over its default's entries, as MergeLayers' defaults layer does; one under a whole struct or an
 *   element replaces its default, as ReadTyped's refill does;
 * - Required counts the default (a container whose C++ default has entries is not empty).
 * Layers: at most two come in (the row and its table's Defaults:), and the C++ default adds one, so MaxLayers holds every
 * level's values.
 *
 * A plan is built once per call from the type's tag keys and reference fields (their FieldPaths): one node per serialized
 * field reachable from the type, carrying the tag key and reference its leaf is, so the per-row walk does no lookups by
 * path. Unknown keys (TYPE003) are found by a second, cheap pass over each raw layer (the table's `Defaults:` once), so
 * positions are the file's.
 *
 * `base` is a reserved document key, never a field (§6.4): a frt.Material document's root `base:` is one Build | Declared
 * edge (GatherMaterialBase; M7 decision 14), recognised by the type's TypeId as frt.DataTable is; on every other type it
 * is still an unknown key.
 */
namespace frt::assets
{
namespace
{
using reflect::CTypeRegistry;
using reflect::EFieldFlags;
using reflect::EKind;
using reflect::EMergeUnit;
using reflect::HDataNode;
using reflect::SFieldInfo;
using reflect::STagKeyInfo;
using reflect::STypeInfo;
using reflect::TypeId;
using reflect::detail::IsContainerKind;

constexpr uint32 MaxPlanDepth = 16u;   // nested struct levels the plan follows (a struct holding arrays of itself)
constexpr uint32 MaxLayers = 4u;       // the layers a gather takes (two) and the C++ default (one), with room
constexpr uint32 MaxInputLayers = MaxLayers - 1u;
constexpr FStringLiteral NativeIdKey = "$id";
// The reserved document key of a material's base (§6.4; M7 decision 14).
constexpr FStringLiteral MaterialBaseKey = "base";

using reflect::IsReferenceKind;

[[nodiscard]] bool IsRowReferenceKind (EKind Kind) noexcept
{
	return Kind == EKind::RowRef || Kind == EKind::SoftRowRef;
}

[[nodiscard]] int64 SignExtend (uint64 Bits, EKind Kind) noexcept
{
	switch (Kind)
	{
		case EKind::Int8: return static_cast<int64>(static_cast<int8>(Bits));
		case EKind::Int16: return static_cast<int64>(static_cast<int16>(Bits));
		case EKind::Int32: return static_cast<int64>(static_cast<int32>(Bits));
		case EKind::UInt8: return static_cast<int64>(Bits & 0xFFu);
		case EKind::UInt16: return static_cast<int64>(Bits & 0xFFFFu);
		case EKind::UInt32: return static_cast<int64>(Bits & 0xFFFFFFFFu);
		default: return static_cast<int64>(Bits);
	}
}

[[nodiscard]] bool IsSignedKind (EKind Kind) noexcept
{
	return Kind >= EKind::Int8 && Kind <= EKind::Int64;
}


// ---- The plan ----


struct SPlanField
{
	const SFieldInfo* Field = nullptr;
	TypeId Owner = reflect::InvalidTypeId;   // the struct whose Fields[Index] it is (a base's for an inherited field)
	uint32 Index = 0u;
	EMergeUnit Unit = EMergeUnit::Whole;
	int32 Tag = -1;         // the tag key its leaf value is (scalars, enums, references, custom)
	int32 Reference = -1;   // its reference field (STypeInfo::References) when the leaf is a reference
	int32 Struct = -1;      // the plan of its leaf struct (through containers)
	uint32 Id = 0u;         // unique in the plan (Unique's field)
	// What lies at or below the field (through its leaf struct's plan), for walking a C++ default (CPlan::MarkBelow): a
	// default yields nothing but tags, so one is walked only where a tag key can be met.
	bool bMultiBelow = false;      // a multi-value tag key: what a default yields anywhere
	bool bTagBelow = false;        // any tag key: what a default yields below a freshly engaged optional
	bool bRequiredBelow = false;   // a Required field: its check counts the default
	bool bReferenceLeaf = false;   // the value (through optionals) is a typed reference: null in a default tree
};


struct SPlanStruct
{
	TypeId Type = reflect::InvalidTypeId;
	reflect::HDataNode Defaults;   // the type's C++ default value (CTypeRegistry::GetDefaultsTree)
	std::vector<SPlanField> Fields;
	bool bMultiBelow = false;   // any field's, as SPlanField's
	bool bTagBelow = false;
	bool bRequiredBelow = false;
};


class CPlan
{
public:
	CPlan (const CTypeRegistry& InTypes, TypeId Root)
		: Types(InTypes)
	{
		const STypeInfo& root = *Types.Get(Root);
		for (uint32 i = 0u; i < root.TagKeys.size(); ++i)
		{
			const STagKeyInfo& key = root.TagKeys[i];
			if (key.ComputedTag < 0)
			{
				TagByPath.emplace(
					std::vector<uint16>(key.FieldPath.begin(), key.FieldPath.end()), static_cast<int32>(i));
			}
		}
		for (uint32 i = 0u; i < root.References.size(); ++i)
		{
			const reflect::SReferenceInfo& reference = root.References[i];
			ReferenceByPath.emplace(
				std::vector<uint16>(reference.FieldPath.begin(), reference.FieldPath.end()), static_cast<int32>(i));
		}
		std::vector<uint16> path;
		(void)AddStruct(Root, path, 0u);
		MarkBelow(root);
		TagByPath.clear();
		ReferenceByPath.clear();
		Visiting.clear();
		UntaggedOf.clear();
	}

	std::vector<SPlanStruct> Structs;   // [0]: the root type's
	uint32 FieldCount = 0u;

private:
	// SPlanField's and SPlanStruct's *Below flags, to a fixed point (a cycle runs through untagged plans only, whose
	// fields carry no tag key; the flags only rise, so the loop ends).
	void MarkBelow (const STypeInfo& Root)
	{
		for (bool bChanged = true; bChanged;)
		{
			bChanged = false;
			for (SPlanStruct& plan : Structs)
			{
				for (SPlanField& field : plan.Fields)
				{
					bool bMulti = field.Tag >= 0
						&& HasAnyFlags(Root.TagKeys[static_cast<size_t>(field.Tag)].Flags, ETagFlags::MultiValue);
					bool bTag = field.Tag >= 0;
					bool bRequired = HasAnyFlags(field.Field->Flags, EFieldFlags::Required);
					if (field.Struct >= 0)
					{
						const SPlanStruct& below = Structs[static_cast<size_t>(field.Struct)];
						bMulti = bMulti || below.bMultiBelow;
						bTag = bTag || below.bTagBelow;
						bRequired = bRequired || below.bRequiredBelow;
					}
					bChanged = bChanged || bMulti != field.bMultiBelow || bTag != field.bTagBelow
						|| bRequired != field.bRequiredBelow;
					field.bMultiBelow = bMulti;
					field.bTagBelow = bTag;
					field.bRequiredBelow = bRequired;
					bChanged = bChanged || (bMulti && !plan.bMultiBelow) || (bTag && !plan.bTagBelow)
						|| (bRequired && !plan.bRequiredBelow);
					plan.bMultiBelow = plan.bMultiBelow || bMulti;
					plan.bTagBelow = plan.bTagBelow || bTag;
					plan.bRequiredBelow = plan.bRequiredBelow || bRequired;
				}
			}
		}
	}

	/**
	 * A struct reached again below itself (a node holding arrays of nodes) is the registry's re-entry rule
	 * (TypeRegistry.cpp: its tag and reference paths stop there): below it the plan serves only the walk's checks
	 * (Required, enum values, value shapes), so one untagged plan per type stands for every re-entry, its own nested
	 * structs untagged the same way. The plan stays linear in the number of fields (a cycle points back to a plan already
	 * made; the walk follows the document's data, which is finite, and stops at MaxPlanDepth).
	 */
	int32 AddStruct (TypeId Type, std::vector<uint16>& Path, uint32 Depth)
	{
		const int32 index = static_cast<int32>(Structs.size());
		Structs.emplace_back().Type = Type;
		Structs.back().Defaults = Types.GetDefaultsTree(Type);
		Visiting.push_back(Type);
		std::vector<SPlanField> fields;
		AddFields(Type, &Path, Depth, fields);
		Visiting.pop_back();
		Structs[static_cast<size_t>(index)].Fields = std::move(fields);
		return index;
	}

	int32 AddUntaggedStruct (TypeId Type)
	{
		if (const auto it = UntaggedOf.find(Type); it != UntaggedOf.end())
		{
			return it->second;
		}
		const int32 index = static_cast<int32>(Structs.size());
		Structs.emplace_back().Type = Type;
		Structs.back().Defaults = Types.GetDefaultsTree(Type);
		UntaggedOf.emplace(Type, index);
		std::vector<SPlanField> fields;
		AddFields(Type, nullptr, 0u, fields);
		Structs[static_cast<size_t>(index)].Fields = std::move(fields);
		return index;
	}

	// Path null: an untagged plan (below a re-entry), whose fields carry no tag key or reference.
	void AddFields (TypeId Owner, std::vector<uint16>* Path, uint32 Depth, std::vector<SPlanField>& Out)
	{
		const STypeInfo* info = Types.Get(Owner);
		if (info == nullptr || info->Kind != EKind::Struct)
		{
			return;
		}
		if (info->Base != reflect::InvalidTypeId)
		{
			if (Path != nullptr)
			{
				Path->push_back(reflect::FieldPathBaseStep);
			}
			AddFields(info->Base, Path, Depth, Out);
			if (Path != nullptr)
			{
				Path->pop_back();
			}
		}
		for (uint32 i = 0u; i < info->Fields.size(); ++i)
		{
			const SFieldInfo& field = info->Fields[i];
			if (field.Type == reflect::InvalidTypeId || HasAnyFlags(field.Flags, EFieldFlags::Transient))
			{
				continue;
			}
			if (Path != nullptr)
			{
				Path->push_back(static_cast<uint16>(i));
			}
			SPlanField plan;
			plan.Field = &field;
			plan.Owner = Owner;
			plan.Index = i;
			plan.Id = FieldCount++;
			reflect::SWalkOptions options;
			options.Registry = const_cast<CTypeRegistry*>(&Types);
			plan.Unit = reflect::GetMergeUnit(field.Type, field.Flags, !field.KeyField.IsEmpty(), options);
			if (Path != nullptr)
			{
				if (const auto tag = TagByPath.find(*Path); tag != TagByPath.end())
				{
					plan.Tag = tag->second;
				}
				if (const auto reference = ReferenceByPath.find(*Path); reference != ReferenceByPath.end())
				{
					plan.Reference = reference->second;
				}
			}
			TypeId value = field.Type;
			for (uint32 guard = 0u; guard < reflect::MaxWalkDepth && value != reflect::InvalidTypeId
				&& Types.Get(value)->Kind == EKind::Optional;
				++guard)
			{
				value = Types.Get(value)->Element;
			}
			if (const STypeInfo* valueInfo = Types.Get(value); valueInfo != nullptr)
			{
				plan.bReferenceLeaf = IsReferenceKind(valueInfo->Kind);
			}
			TypeId leaf = field.Type;
			for (uint32 guard = 0u; guard < reflect::MaxWalkDepth && leaf != reflect::InvalidTypeId
				&& IsContainerKind(Types.Get(leaf)->Kind);
				++guard)
			{
				leaf = Types.Get(leaf)->Element;
			}
			if (leaf != reflect::InvalidTypeId && Types.Get(leaf)->Kind == EKind::Struct)
			{
				if (Path == nullptr || std::find(Visiting.begin(), Visiting.end(), leaf) != Visiting.end())
				{
					plan.Struct = AddUntaggedStruct(leaf);
				}
				else if (Depth + 1u < MaxPlanDepth)
				{
					plan.Struct = AddStruct(leaf, *Path, Depth + 1u);
				}
			}
			Out.push_back(plan);
			if (Path != nullptr)
			{
				Path->pop_back();
			}
		}
	}

	const CTypeRegistry& Types;
	std::map<std::vector<uint16>, int32> TagByPath;
	std::map<std::vector<uint16>, int32> ReferenceByPath;
	std::vector<TypeId> Visiting;                   // the structs on the path being planned (the re-entry rule)
	std::unordered_map<TypeId, int32> UntaggedOf;   // each type's untagged plan, made once
};


// ---- The walk ----

enum class ESlot : uint8
{
	Unset,
	Value,
	Empty
};


// A key field's value that a keyed mapping gives as the entry's key instead of a key in the element.
struct SInjectedKey
{
	FStringView Field;
	FStringView Text;
	uint32 Line = 0u;
	uint32 Column = 0u;
};


// SCustomBuffer's alignas(16) pads CGatherer to a multiple of 16 bytes, as intended (C4324 says so in Release).
#pragma warning(push)
#pragma warning(disable : 4324)


class CGatherer
{
public:
	CGatherer (const CTypeRegistry& InTypes, TypeId InType, const SAnalyzeInput& InInput, SAnalyzeResult& InOut)
		: Types(InTypes)
		, Type(InType)
		, Info(*InTypes.Get(InType))
		, Plan(InTypes, InType)
		, In(InInput)
		, Out(InOut)
	{
		Slots.resize(Info.TagKeys.size());
		SlotStates.resize(Info.TagKeys.size());
		Path.Reserve(128u);
	}

	// One record's (or row's) tags and edges: Layers bottom to top (maps, or invalid), FromSub its SubId (0: the record).
	void GatherRecord (
		std::span<const HDataNode> Layers,
		uint64 InFromSub,
		std::vector<STagDecl>& Tags,
		validation::CUniqueValues* InUnique = nullptr,
		FStringView InRowKey = {})
	{
		frt_assert(Layers.size() <= MaxInputLayers);
		FromSub = InFromSub;
		Unique = InUnique;
		RowKey = InRowKey;
		std::fill(SlotStates.begin(), SlotStates.end(), ESlot::Unset);
		Multi.clear();
		WalkStruct(
			0, Layers.first(std::min<size_t>(Layers.size(), MaxInputLayers)), Plan.Structs.front().Defaults, true, 0u,
			nullptr);
		EmitTags(Tags);
	}

	// Unknown keys (TYPE003) of a raw map of type StructType at Path, at every depth the descriptors reach. ReservedKey is
	// a key of this map (not below it) that is no unknown key: a material's root `base`.
	void CheckKeys (TypeId StructType, HDataNode Map, uint32 Depth = 0u, FStringView ReservedKey = {})
	{
		if (!Map.IsMap() || Depth > reflect::MaxWalkDepth)
		{
			return;
		}
		for (const reflect::SDataChild& child : Map.GetChildren())
		{
			if (child.Key.StartsWith('$') || (!ReservedKey.IsEmpty() && child.Key == ReservedKey))
			{
				continue;
			}
			bool bFormer = false;
			const SFieldInfo* field = reflect::FindSerializedField(Types, StructType, child.Key, &bFormer);
			const uint32 length = PushPath(child.Key);
			if (field == nullptr)
			{
				const STypeInfo* type = Types.Get(StructType);
				Report(
					ESeverity::Warning, Type003, child.KeyLine, child.KeyColumn,
					FString::Format(
						"'{}' is no field of {}: preserved and written back", child.Key,
						type != nullptr ? type->Name : FStringView("?")));
			}
			else if (bFormer && Map.FindChild(field->Name).IsValid())
			{
				// The field's current name stands beside it, so it is read and no upgrader renames this key (Upgrade.cpp):
				// an unknown key the writer keeps.
				Report(
					ESeverity::Warning, Type003, child.KeyLine, child.KeyColumn,
					FString::Format(
						"'{}' is a former name of '{}', which stands beside it: '{}' is read, '{}' is preserved and written back",
						child.Key, field->Name, field->Name, child.Key));
			}
			else
			{
				CheckValueKeys(field->Type, child.Value, !field->KeyField.IsEmpty(), Depth + 1u);
			}
			PopPath(length);
		}
	}

	FString Path;   // the current field path ("Rows.Rifle556.Damage"); callers set the prefix

	uint32 PushPath (FStringView Name)
	{
		const uint32 length = Path.Len();
		if (length != 0u)
		{
			Path += '.';
		}
		Path += Name;
		return length;
	}

	void PopPath (uint32 Length) { Path.Resize(Length); }

	void Report (ESeverity Severity, uint32 Code, uint32 Line, uint32 Column, FString Message)
	{
		if (bInDefault)
		{
			return;   // a C++ default is the code's, never the document's problem
		}
		SDiagnostic diagnostic = importers::MakeFileDiagnostic(In, Severity, std::move(Message), Code);
		diagnostic.Line = Line;
		diagnostic.Column = Column;
		diagnostic.FieldPath = Path;
		Out.Diagnostics.push_back(std::move(diagnostic));
	}

	void Report (ESeverity Severity, uint32 Code, const HDataNode& Node, FString Message)
	{
		Report(Severity, Code, Node.GetLine(), Node.GetColumn(), std::move(Message));
	}

	const STypeInfo& GetInfo () const noexcept { return Info; }

private:
	void CheckValueKeys (TypeId ValueType, HDataNode Node, bool bKeyed, uint32 Depth)
	{
		const STypeInfo* info = Types.Get(ValueType);
		if (info == nullptr || Depth > reflect::MaxWalkDepth || !Node.IsValid())
		{
			return;
		}
		switch (info->Kind)
		{
			case EKind::Struct: CheckKeys(ValueType, Node, Depth); break;
			case EKind::Optional: CheckValueKeys(info->Element, Node, false, Depth + 1u); break;
			case EKind::Array:
			case EKind::StringMap:
			{
				const STypeInfo* element = Types.Get(info->Element);
				if (element == nullptr || (element->Kind != EKind::Struct && !IsContainerKind(element->Kind)))
				{
					break;
				}
				if (Node.IsMap() && (bKeyed || info->Kind == EKind::StringMap))
				{
					for (const reflect::SDataChild& child : Node.GetChildren())
					{
						const uint32 length = PushPath(child.Key);
						CheckValueKeys(info->Element, child.Value, false, Depth + 1u);
						PopPath(length);
					}
				}
				else if (Node.IsSequence())
				{
					for (uint32 i = 0u; i < Node.GetCount(); ++i)
					{
						const uint32 length = PushPath(FString::FromNumber(i).View());
						CheckValueKeys(info->Element, Node.GetValue(i), false, Depth + 1u);
						PopPath(length);
					}
				}
				break;
			}
			default: break;
		}
	}

	// A field's node in one layer: by its name, else by a FormerName (a tree RunUpgraders did not see).
	[[nodiscard]] static HDataNode FindFieldNode (HDataNode Map, const SFieldInfo& Field) noexcept
	{
		if (!Map.IsMap())
		{
			return {};
		}
		if (const HDataNode node = Map.FindChild(Field.Name); node.IsValid())
		{
			return node;
		}
		for (const FStringView former : Field.FormerNames)
		{
			if (const HDataNode node = Map.FindChild(former); node.IsValid())
			{
				return node;
			}
		}
		return {};
	}


	// Sets one of the walk's flags for a scope: bInDefault (a C++ default is walked: no problem, edge or Unique value comes
	// from it, and only multi-value tags, a scalar key's default being STagKeyInfo's, EmitTags'), or bScalarDefaults (below
	// an optional the document engages afresh: a default's scalar keys are tagged too).
	class CFlagScope
	{
	public:
		explicit CFlagScope (bool& InFlag) noexcept
			: Flag(InFlag)
			, bWas(InFlag)
		{
			Flag = true;
		}

		~CFlagScope () { Flag = bWas; }
		CFlagScope (const CFlagScope&) = delete;
		CFlagScope& operator= (const CFlagScope&) = delete;

	private:
		bool& Flag;
		bool bWas;
	};


	// Whether a C++ default of Field can yield anything here: a tag key at or below it (a multi-value one, unless scalar keys
	// are tagged from defaults here).
	[[nodiscard]] bool DefaultYields (const SPlanField& Field) const noexcept
	{
		return bScalarDefaults ? Field.bTagBelow : Field.bMultiBelow;
	}

	// A null of Field read in a C++ default empties its scalar slot only where defaults set scalar keys at all, and never
	// for a typed reference, which a default tree writes as null whatever it holds (no text form).
	[[nodiscard]] bool DefaultNullEmpties (const SPlanField& Field) const noexcept
	{
		return bScalarDefaults && !Field.bReferenceLeaf;
	}

	// The C++ default of a struct level's object: Defaults when it is a map (the field's own default), else the plan's
	// type default (a container's element, an optional engaged by the document).
	[[nodiscard]] HDataNode StructDefaults (int32 PlanStruct, HDataNode Defaults) const noexcept
	{
		if (Defaults.IsMap())
		{
			return Defaults;
		}
		return PlanStruct >= 0 ? Plan.Structs[static_cast<size_t>(PlanStruct)].Defaults : HDataNode();
	}

	/**
	 * One struct level. Layers: the document's maps of this object, bottom to top; Defaults: the object's C++ default
	 * (a map, or invalid); bMergeDefaults: the level lies on a per-field path from the record, where a keyed array or
	 * string map merges per key over its default's entries.
	 */
	void WalkStruct (
		int32 PlanStruct,
		std::span<const HDataNode> Layers,
		HDataNode Defaults,
		bool bMergeDefaults,
		uint32 Depth,
		const SInjectedKey* Injected)
	{
		if (PlanStruct < 0 || Depth > MaxPlanDepth)
		{
			return;
		}
		const HDataNode anchor = Layers.empty() ? HDataNode() : Layers.back();
		for (const SPlanField& field : Plan.Structs[static_cast<size_t>(PlanStruct)].Fields)
		{
			if (bInDefault && !DefaultYields(field))
			{
				continue;   // a default yields tags only, and none lies below this field
			}
			const uint32 length = PushPath(field.Field->Name);
			if (Injected != nullptr && field.Field->Name == Injected->Field)
			{
				KeyText(field, *Injected);
				PopPath(length);
				continue;
			}

			// Each layer's value, bottom to top (one per layer: at most MaxInputLayers); a tombstone (a null that is no empty
			// value) cuts what lies below it.
			HDataNode values[MaxLayers];
			uint32 count = 0u;
			bool bEmpty = false;   // the topmost value is a null that empties an optional or a reference
			for (const HDataNode& layer : Layers)
			{
				const HDataNode value = FindFieldNode(layer, *field.Field);
				if (!value.IsValid())
				{
					continue;
				}
				if (value.IsNull())
				{
					count = 0u;
					bEmpty = reflect::IsNullValueKind(Types.Get(field.Field->Type));
					continue;
				}
				bEmpty = false;
				values[count++] = value;
			}
			// The field's C++ default, where it can yield a tag (a default entry's key, an element's sub-fields; the scalars
			// below a fresh optional) or a Required check counts it.
			const bool bWalkDefault = DefaultYields(field);
			const HDataNode fieldDefault = (bWalkDefault || (field.bRequiredBelow && !bInDefault)) && Defaults.IsMap()
				? Defaults.FindChild(field.Field->Name)
				: HDataNode();

			if (bEmpty)
			{
				if (!bInDefault || DefaultNullEmpties(field))
				{
					EmptySlots(field, Depth);
				}
				CheckRequiredEmpty(field, anchor);
			}
			else if (count == 0u)
			{
				CheckRequiredAbsent(field, anchor, fieldDefault);
				if (bWalkDefault && fieldDefault.IsValid() && !fieldDefault.IsNull())
				{
					// The C++ default holds: its tags.
					const CFlagScope inDefault(bInDefault);
					WalkValue(
						field, field.Field->Type, std::span<const HDataNode>(&fieldDefault, 1u), HDataNode(), false,
						Depth, true);
				}
				else if (bWalkDefault && fieldDefault.IsNull() && DefaultNullEmpties(field))
				{
					EmptySlots(field, Depth);   // a disengaged optional in a fresh payload's default
				}
			}
			else
			{
				const uint32 first = field.Unit == EMergeUnit::Whole ? count - 1u : 0u;
				WalkValue(
					field, field.Field->Type, std::span<const HDataNode>(values + first, count - first), fieldDefault,
					bMergeDefaults && field.Unit != EMergeUnit::Whole, Depth, true);
			}
			PopPath(length);
		}
	}

	// An empty optional or reference: its scalar key, and every scalar key below an optional struct, has no value (not
	// STagKeyInfo's default, which an engaged C++ default may give).
	void EmptySlots (const SPlanField& Field, uint32 Depth)
	{
		if (Field.Tag >= 0)
		{
			SlotStates[static_cast<size_t>(Field.Tag)] = ESlot::Empty;
		}
		if (Field.Struct >= 0 && Field.bTagBelow && Depth < MaxPlanDepth)
		{
			for (const SPlanField& below : Plan.Structs[static_cast<size_t>(Field.Struct)].Fields)
			{
				EmptySlots(below, Depth + 1u);
			}
		}
	}

	void CheckRequiredEmpty (const SPlanField& Field, const HDataNode& Anchor)
	{
		if (HasAnyFlags(Field.Field->Flags, EFieldFlags::Required))
		{
			Report(
				ESeverity::Error, Data001, Anchor, FString::Format("'{}' is required: it is empty", Field.Field->Name));
		}
	}

	void CheckRequiredAbsent (const SPlanField& Field, const HDataNode& Anchor, const HDataNode& Default)
	{
		if (!HasAnyFlags(Field.Field->Flags, EFieldFlags::Required))
		{
			return;
		}
		// The C++ default holds: set when the type's default tag value says so (a string or a reference), or when the
		// default value is a container with entries.
		if (Field.Tag >= 0 && Info.TagKeys[static_cast<size_t>(Field.Tag)].bHasDefault)
		{
			return;
		}
		if ((Default.IsSequence() || Default.IsMap()) && Default.GetCount() != 0u)
		{
			return;
		}
		const STypeInfo* type = Types.Get(Field.Field->Type);
		if (type == nullptr
			|| !(type->Kind == EKind::String || IsReferenceKind(type->Kind) || IsContainerKind(type->Kind)))
		{
			return;   // Required speaks of references, strings and arrays only
		}
		Report(
			ESeverity::Error, Data001, Anchor,
			FString::Format("'{}' is required: no value is given", Field.Field->Name));
	}

	// Layers: bottom to top, none null; the effective value is Layers.back() for a whole unit. Defaults: the value's C++
	// default (invalid: none known, or a container's element, whose type default the struct level takes);
	// bMergeDefaults: a keyed array or string map here merges per key over Defaults' entries.
	void WalkValue (
		const SPlanField& Field,
		TypeId ValueType,
		std::span<const HDataNode> Layers,
		HDataNode Defaults,
		bool bMergeDefaults,
		uint32 Depth,
		bool bFieldLevel)
	{
		const STypeInfo* info = Types.Get(ValueType);
		if (info == nullptr || Layers.empty() || Depth > reflect::MaxWalkDepth)
		{
			return;
		}
		const HDataNode node = Layers.back();
		switch (info->Kind)
		{
			case EKind::Optional:
				if (!node.IsNull())
				{
					// A read engages the optional afresh (TOptionalOps::Add), so its payload's type default holds below it, unless
					// it merges per field over an engaged C++ default (MergeLayers' defaults layer, on a per-field path). Afresh,
					// the payload's scalar keys differ from STagKeyInfo's defaults (the record's default instance): tagged from
					// the walked default.
					if (bMergeDefaults && Defaults.IsMap())
					{
						WalkValue(Field, info->Element, Layers, Defaults, bMergeDefaults, Depth + 1u, bFieldLevel);
					}
					else
					{
						std::optional<CFlagScope> fresh;
						if (!bInDefault)
						{
							fresh.emplace(bScalarDefaults);
						}
						WalkValue(Field, info->Element, Layers, HDataNode(), false, Depth + 1u, bFieldLevel);
					}
				}
				return;
			case EKind::Struct:
			{
				HDataNode maps[MaxLayers];
				uint32 count = 0u;
				for (const HDataNode& layer : Layers)
				{
					if (layer.IsMap() && count < MaxLayers)
					{
						maps[count++] = layer;
					}
				}
				if (!node.IsMap())
				{
					Report(
						ESeverity::Error, Data009, node,
						FString::Format("expected a map of the fields of {}", info->Name));
					return;
				}
				WalkStruct(
					Field.Struct, std::span<const HDataNode>(maps, count), StructDefaults(Field.Struct, Defaults),
					bMergeDefaults, Depth + 1u, nullptr);
				return;
			}
			case EKind::Array:
			case EKind::StringMap:
				WalkContainer(Field, *info, Layers, Defaults, bMergeDefaults, Depth, bFieldLevel);
				return;
			case EKind::AssetRef:
			case EKind::SoftAssetRef:
			case EKind::RowRef:
			case EKind::SoftRowRef:
				if (!bInDefault)
				{
					WalkReference(Field, *info, node, bFieldLevel);   // a typed reference's default has no text form, so no edge
				}
				return;
			case EKind::Custom: WalkCustom(Field, *info, node); return;
			default: WalkScalar(Field, *info, node, bFieldLevel); return;
		}
	}

	void WalkContainer (
		const SPlanField& Field,
		const STypeInfo& Container,
		std::span<const HDataNode> Layers,
		HDataNode Defaults,
		bool bMergeDefaults,
		uint32 Depth,
		bool bFieldLevel)
	{
		const HDataNode node = Layers.back();
		const bool bKeyed = Container.Kind == EKind::Array && bFieldLevel && !Field.Field->KeyField.IsEmpty();
		const STypeInfo* element = Types.Get(Container.Element);
		if (element == nullptr)
		{
			return;
		}
		uint32 entries = 0u;
		if (bKeyed || Container.Kind == EKind::StringMap)
		{
			if (!node.IsMap())
			{
				// A keyed array written as a list names its elements' keys too, but the cook takes a map alone (CookArray,
				// TreeWalkers.cpp): without a word here the document would validate clean, and then not build.
				Report(
					ESeverity::Error, Data009, node,
					Container.Kind == EKind::StringMap
						? FString("expected a map")
						: FString::Format(
							"expected a map keyed by {}, found {}", Field.Field->KeyField,
							node.IsSequence() ? "a sequence" : "a scalar"));
				return;
			}
			// Per key across the layers: an upper layer's entry replaces the lower one's whole (the element's own
			// unit merges a struct per field), a null entry removes it. On a per-field path the C++ default's entries
			// are the bottom layer (MergeLayers' defaults layer), kept apart: an entry only they give is walked as a
			// default, and under a document's entry the default entry is the element's own default.
			struct SEntry
			{
				FStringView Key;
				uint32 Line;
				uint32 Column;
				HDataNode Values[MaxLayers];
				uint32 Count;
				HDataNode Default;
			};
			std::vector<SEntry> merged;
			const EMergeUnit elementUnit = reflect::GetMergeUnit(Container.Element, EFieldFlags::None, false);
			if (bMergeDefaults && Defaults.IsMap())
			{
				for (const reflect::SDataChild& child : Defaults.GetChildren())
				{
					if (!child.Value.IsNull())
					{
						merged.push_back(SEntry { child.Key, 0u, 0u, {}, 0u, child.Value });
					}
				}
			}
			for (const HDataNode& layer : Layers)
			{
				if (!layer.IsMap())
				{
					merged.clear();
					continue;
				}
				for (const reflect::SDataChild& child : layer.GetChildren())
				{
					auto it = std::find_if(
						merged.begin(), merged.end(), [&] (const SEntry& Entry) { return Entry.Key == child.Key; });
					if (child.Value.IsNull())
					{
						if (it != merged.end())
						{
							merged.erase(it);
						}
						continue;
					}
					if (it == merged.end())
					{
						it = merged.insert(
							merged.end(), SEntry { child.Key, child.KeyLine, child.KeyColumn, {}, 0u, HDataNode() });
					}
					if (elementUnit == EMergeUnit::Whole)
					{
						it->Count = 0u;
						it->Default = HDataNode();   // replaced whole: a fresh element, its type's default
					}
					it->Values[it->Count++] = child.Value;   // one per layer: at most MaxInputLayers
					it->Line = child.KeyLine;
					it->Column = child.KeyColumn;
				}
			}
			entries = static_cast<uint32>(merged.size());
			for (const SEntry& entry : merged)
			{
				const uint32 length = PushPath(entry.Key);
				std::optional<CFlagScope> inDefault;
				std::span<const HDataNode> values(entry.Values, entry.Count);
				HDataNode elementDefault = entry.Default;
				if (entry.Count == 0u)
				{
					// The C++ default's entry alone: walked as a default.
					inDefault.emplace(bInDefault);
					values = std::span<const HDataNode>(&entry.Default, 1u);
					elementDefault = HDataNode();
				}
				if (bKeyed && element->Kind == EKind::Struct)
				{
					HDataNode maps[MaxLayers];
					uint32 count = 0u;
					for (const HDataNode& value : values)
					{
						if (value.IsMap())
						{
							maps[count++] = value;
						}
					}
					if (!values.back().IsMap())
					{
						Report(
							ESeverity::Error, Data009, values.back(),
							FString::Format("expected a map of the fields of {}", element->Name));
					}
					else
					{
						const SInjectedKey key { Field.Field->KeyField, entry.Key, entry.Line, entry.Column };
						WalkStruct(
							Field.Struct, std::span<const HDataNode>(maps, count),
							StructDefaults(Field.Struct, elementDefault), elementDefault.IsMap(), Depth + 1u, &key);
					}
				}
				else
				{
					WalkValue(
						Field, Container.Element, values, elementDefault, elementDefault.IsMap(), Depth + 1u, false);
				}
				PopPath(length);
			}
		}
		else if (node.IsSequence())
		{
			entries = node.GetCount();
			for (uint32 i = 0u; i < entries; ++i)
			{
				const HDataNode item = node.GetValue(i);
				if (item.IsNull())
				{
					continue;
				}
				const uint32 length = PushPath(FString::FromNumber(i).View());
				WalkValue(
					Field, Container.Element, std::span<const HDataNode>(&item, 1u), HDataNode(), false, Depth + 1u,
					false);
				PopPath(length);
			}
		}
		else
		{
			Report(ESeverity::Error, Data009, node, FString("expected a sequence"));
			return;
		}
		if (bFieldLevel && entries == 0u && HasAnyFlags(Field.Field->Flags, EFieldFlags::Required))
		{
			Report(
				ESeverity::Error, Data001, node, FString::Format("'{}' is required: it is empty", Field.Field->Name));
		}
	}

	void AddTag (const SPlanField& Field, STagValue Value)
	{
		if (Field.Tag < 0)
		{
			return;
		}
		const size_t key = static_cast<size_t>(Field.Tag);
		if (bInDefault && !HasAnyFlags(Info.TagKeys[key].Flags, ETagFlags::MultiValue))
		{
			if (!bScalarDefaults)
			{
				return;   // a scalar key's default is STagKeyInfo's (EmitTags), the same value
			}
			if ((Value.Type == ETagType::String || Value.Type == ETagType::Name) && Value.Text.IsEmpty())
			{
				SlotStates[key] = ESlot::Empty;   // an empty string is no value (as STagKeyInfo's default reads it)
				return;
			}
		}
		if (HasAnyFlags(Info.TagKeys[key].Flags, ETagFlags::MultiValue))
		{
			Multi.emplace_back(static_cast<uint32>(key), std::move(Value));
		}
		else
		{
			Slots[key] = std::move(Value);
			SlotStates[key] = ESlot::Value;
		}
	}

	void CheckUnique (const SPlanField& Field, FStringView Text, const HDataNode& Node, bool bFieldLevel)
	{
		if (Unique == nullptr || !bFieldLevel || bInDefault || !HasAnyFlags(Field.Field->Flags, EFieldFlags::Unique))
		{
			return;
		}
		if (const FString* earlier = Unique->Add(Field.Id, Text, RowKey); earlier != nullptr)
		{
			Report(
				ESeverity::Error, Data003, Node,
				FString::Format(
					"'{}' must be unique in the table: the row '{}' has the value {} too", Field.Field->Name, *earlier,
					Text));
		}
	}

	// The key of a keyed mapping's entry as its element's key field.
	void KeyText (const SPlanField& Field, const SInjectedKey& Key)
	{
		const STypeInfo* type = Types.Get(Field.Field->Type);
		if (type == nullptr || type->Kind != EKind::String || Field.Tag < 0)
		{
			return;
		}
		AddTag(
			Field,
			Info.TagKeys[static_cast<size_t>(Field.Tag)].Type == ETagType::Name
				? STagValue::FromName(Key.Text)
				: STagValue::FromString(Key.Text));
	}

	void WalkScalar (const SPlanField& Field, const STypeInfo& Leaf, const HDataNode& Node, bool bFieldLevel)
	{
		if (!Node.IsScalar() && Leaf.Kind != EKind::Flags)
		{
			Report(ESeverity::Error, Data009, Node, FString::Format("expected a {} value", Leaf.Name));
			return;
		}
		switch (Leaf.Kind)
		{
			case EKind::String:
			{
				const FStringView text = Node.GetText();
				if (bFieldLevel && text.IsEmpty() && HasAnyFlags(Field.Field->Flags, EFieldFlags::Required))
				{
					Report(
						ESeverity::Error, Data001, Node,
						FString::Format("'{}' is required: it is empty", Field.Field->Name));
				}
				CheckUnique(Field, text, Node, bFieldLevel);
				if (Field.Tag >= 0)
				{
					AddTag(
						Field,
						Info.TagKeys[static_cast<size_t>(Field.Tag)].Type == ETagType::Name
							? STagValue::FromName(text)
							: STagValue::FromString(text));
				}
				return;
			}
			case EKind::Enum:
			{
				const FStringView text = Node.GetText();
				const reflect::SEnumEntryInfo* entry = FindEnumEntry(Leaf, text);
				if (entry == nullptr)
				{
					Report(
						ESeverity::Error, Data004, Node, FString::Format("'{}' names no value of {}", text, Leaf.Name));
					return;
				}
				// A former name is the entry: Unique compares the entry's name, as files written today say it.
				CheckUnique(Field, entry->Name, Node, bFieldLevel);
				STagValue value;
				value.Type = ETagType::Enum;
				value.Bits = static_cast<uint64>(entry->Value);
				AddTag(Field, std::move(value));
				return;
			}
			case EKind::Flags:
			{
				const auto one = [&] (const HDataNode& Name)
				{
					const reflect::SEnumEntryInfo* entry =
						Name.IsScalar() ? FindEnumEntry(Leaf, Name.GetText()) : nullptr;
					if (entry == nullptr)
					{
						Report(
							ESeverity::Error, Data004, Name,
							FString::Format("'{}' names no flag of {}", Name.GetText(), Leaf.Name));
						return;
					}
					STagValue value;
					value.Type = ETagType::Enum;
					value.Bits = static_cast<uint64>(entry->Value);
					AddTag(Field, std::move(value));
				};
				if (Node.IsSequence())
				{
					for (uint32 i = 0u; i < Node.GetCount(); ++i)
					{
						one(Node.GetValue(i));
					}
				}
				else
				{
					one(Node);
				}
				return;
			}
			default: break;
		}

		uint64 bits = 0u;
		FString message;
		if (!reflect::ReadScalarAs(Node, Leaf.Kind, bits, &message))
		{
			Report(ESeverity::Error, Data009, Node, FString::Format("{}: {}", Leaf.Name, message));
			return;
		}
		STagValue value;
		double numeric = 0.0;
		switch (Leaf.Kind)
		{
			case EKind::Bool: value = STagValue::FromBool(bits != 0u); break;
			case EKind::Float:
			{
				float f = 0.f;
				const uint32 single = static_cast<uint32>(bits);
				std::memcpy(&f, &single, sizeof(f));
				numeric = static_cast<double>(f);
				value = STagValue::FromDouble(numeric);
				break;
			}
			case EKind::Double:
				numeric = std::bit_cast<double>(bits);
				value = STagValue::FromDouble(numeric);
				break;
			default:
			{
				const int64 v = SignExtend(bits, Leaf.Kind);
				numeric =
					IsSignedKind(Leaf.Kind) ? static_cast<double>(v) : static_cast<double>(static_cast<uint64>(v));
				value = STagValue::FromInt64(v);
				break;
			}
		}
		if (Leaf.Kind != EKind::Bool)
		{
			if (FString range; !validation::CheckRange(Field.Owner, Field.Index, numeric, range))
			{
				Report(ESeverity::Error, Data002, Node, FString::Format("'{}': {}", Field.Field->Name, range));
			}
		}
		if (Unique != nullptr && bFieldLevel && !bInDefault && HasAnyFlags(Field.Field->Flags, EFieldFlags::Unique))
		{
			FString text;
			reflect::AppendScalarText(text, Leaf.Kind, bits);
			CheckUnique(Field, text.View(), Node, bFieldLevel);
		}
		AddTag(Field, std::move(value));
	}

	// An entry by its name or a former name (reflect::FindEnumEntry, M6 decision 8): read through a former name, the record
	// is LoadedThroughRedirect (is:redirected), as for a field's former name.
	[[nodiscard]] const reflect::SEnumEntryInfo* FindEnumEntry (const STypeInfo& Enum, FStringView Name) noexcept
	{
		bool bFormer = false;
		const reflect::SEnumEntryInfo* entry = reflect::FindEnumEntry(Enum, Name, &bFormer);
		if (entry != nullptr && bFormer)
		{
			Out.bThroughRedirect = true;
		}
		return entry;
	}

	// bFieldLevel: Node is the field's own value (not an element), where Required applies.
	void WalkReference (const SPlanField& Field, const STypeInfo& Reference, const HDataNode& Node, bool bFieldLevel)
	{
		if (Node.IsNull())
		{
			return;
		}
		const bool bRow = IsRowReferenceKind(Reference.Kind);
		SEdgeDecl edge;
		edge.FromSub = FromSub;
		edge.FieldPath = Path;
		edge.ExpectedType = Reference.Target;
		// The cook's rule (Reflect/CookedWriter.h): the registry's edge has the flags the cook sink sees for the same
		// field, Declared besides.
		EDepFlags inherited = EDepFlags::Declared;
		if (Field.Reference >= 0)
		{
			const reflect::SReferenceInfo& info = Info.References[static_cast<size_t>(Field.Reference)];
			inherited = reflect::cooked::GetFieldDepFlags(inherited, info.Flags, !info.Bundle.IsEmpty());
		}
		edge.Flags = reflect::cooked::GetReferenceDepFlags(Reference.Kind, inherited);

		if (Node.IsMap())
		{
			SArchiveRef ref;
			SDiagnostic error;
			if (!reflect::ReadAssetRefNode(Node, ref, &error))
			{
				const uint32 length = error.FieldPath.IsEmpty() ? Path.Len() : PushPath(error.FieldPath.View());
				Report(
					ESeverity::Error, Data009, error.Line != 0u ? error.Line : Node.GetLine(),
					error.Line != 0u ? error.Column : Node.GetColumn(),
					FString::Format("the reference is malformed: {}", error.Message));
				PopPath(length);
				return;
			}
			if (ref.IsNull())
			{
				// `{ $asset: null }` is the empty reference, as `~` is (DataTreeArchive.h): a Required field's DATA001 too.
				if (bFieldLevel && HasAnyFlags(Field.Field->Flags, EFieldFlags::Required))
				{
					Report(
						ESeverity::Error, Data001, Node,
						FString::Format("'{}' is required: it is empty", Field.Field->Name));
				}
				return;
			}
			if (bRow != ref.IsRow())
			{
				Report(
					ESeverity::Error, Data009, Node,
					bRow
						? FString("a row reference names a row ('row:')")
						: FString("an asset reference names no row"));
				return;
			}
			edge.Target = ref.Id;
			if (!ref.Path.IsEmpty() && IsWellFormedMountPath(ref.Path.View()))
			{
				edge.TargetPath = std::move(ref.Path);
			}
			STagValue value;
			value.Type = bRow ? ETagType::RowRef : ETagType::AssetRef;
			value.Bits = MakeAssetId64(edge.Target).Value;
			AddTag(Field, std::move(value));
			Out.Edges.push_back(std::move(edge));
			return;
		}
		if (Node.IsScalar())
		{
			// The text forms (§4.4, decision 7): a mount path, `Alias:Name`, `DataTable:Table#Row`.
			const FStringView text = Node.GetText();
			if (text.StartsWith('/'))
			{
				if (bRow || !IsWellFormedMountPath(text))
				{
					Report(
						ESeverity::Error, Data009, Node,
						bRow
							? FString::Format("'{}': a row reference names its row as DataTable:Table#Row", text)
							: FString::Format("'{}' is not a mount path", text));
					return;
				}
				edge.TargetPath = FString(text);
				edge.Flags |= EDepFlags::Path;
				Out.Edges.push_back(std::move(edge));
				return;
			}
			const uint32 colon = text.Find(':');
			const bool bHasRow = text.Contains('#');
			if (colon == FStringView::NotFound || colon == 0u || colon + 1u == text.Len() || bHasRow != bRow)
			{
				Report(
					ESeverity::Error, Data009, Node,
					bRow
						? FString::Format("'{}' is no row reference (DataTable:Table#Row, or a $asset map)", text)
						: FString::Format("'{}' is no reference (a mount path, Alias:Name, or a $asset map)", text));
				return;
			}
			edge.TargetName = FString(text);
			Out.Edges.push_back(std::move(edge));
			return;
		}
		Report(ESeverity::Error, Data009, Node, FString("expected a reference ({ $asset: ... })"));
	}

	void WalkCustom (const SPlanField& Field, const STypeInfo& Leaf, const HDataNode& Node)
	{
		const reflect::SCustomOps* ops = Leaf.Desc != nullptr ? Leaf.Desc->Custom : nullptr;
		if (ops == nullptr || ops->ReadTree == nullptr || Leaf.Size > sizeof(CustomBuffer)
			|| Leaf.Alignment > alignof(SCustomBuffer))
		{
			return;
		}
		void* value = CustomBuffer.Bytes;
		std::memset(value, 0, Leaf.Size);
		if (Leaf.Desc->Construct != nullptr)
		{
			Leaf.Desc->Construct(value);
		}
		FString message;
		if (!ops->ReadTree(Node, value, &message))
		{
			Report(
				ESeverity::Error, Data009, Node,
				FString::Format("{}: {}", Leaf.Name, message.IsEmpty() ? FString("cannot be read") : message));
		}
		else if (Field.Tag >= 0 && ops->GetTag != nullptr)
		{
			reflect::SComputedValue tag;
			if (ops->GetTag(value, tag))
			{
				STagValue result;
				result.Type = Info.TagKeys[static_cast<size_t>(Field.Tag)].Type;
				if (result.Type == ETagType::String || result.Type == ETagType::Name)
				{
					result.Text = std::move(tag.Text);
				}
				else
				{
					result.Bits = tag.Bits;
				}
				AddTag(Field, std::move(result));
			}
		}
		if (Leaf.Desc->Destruct != nullptr)
		{
			Leaf.Desc->Destruct(value);
		}
	}

	void EmitTags (std::vector<STagDecl>& Tags)
	{
		std::stable_sort(Multi.begin(), Multi.end(), [] (const auto& A, const auto& B) { return A.first < B.first; });
		size_t multi = 0u;
		for (uint32 i = 0u; i < Info.TagKeys.size(); ++i)
		{
			const STagKeyInfo& key = Info.TagKeys[i];
			if (key.ComputedTag >= 0)
			{
				continue;
			}
			if (HasAnyFlags(key.Flags, ETagFlags::MultiValue))
			{
				for (; multi < Multi.size() && Multi[multi].first == i; ++multi)
				{
					Tags.push_back(STagDecl { FString(key.Name), std::move(Multi[multi].second) });
				}
				continue;
			}
			switch (SlotStates[i])
			{
				case ESlot::Value: Tags.push_back(STagDecl { FString(key.Name), std::move(Slots[i]) }); break;
				case ESlot::Unset:
					if (key.bHasDefault)
					{
						STagValue value;
						value.Type = key.Type;
						if (key.Type == ETagType::String || key.Type == ETagType::Name)
						{
							value.Text = FString(key.DefaultText);
						}
						else
						{
							value.Bits = key.DefaultBits;
						}
						Tags.push_back(STagDecl { FString(key.Name), std::move(value) });
					}
					break;
				case ESlot::Empty: break;
			}
		}
	}


	struct alignas(16) SCustomBuffer
	{
		uint8 Bytes[256];
	};


	const CTypeRegistry& Types;
	TypeId Type;
	const STypeInfo& Info;
	CPlan Plan;
	const SAnalyzeInput& In;
	SAnalyzeResult& Out;
	std::vector<STagValue> Slots;
	std::vector<ESlot> SlotStates;
	std::vector<std::pair<uint32, STagValue>> Multi;
	uint64 FromSub = 0u;
	validation::CUniqueValues* Unique = nullptr;
	FStringView RowKey;
	bool bInDefault = false;        // a C++ default is being walked (CFlagScope)
	bool bScalarDefaults = false;   // below an optional the document engages afresh: a default's scalar keys are tagged too
	SCustomBuffer CustomBuffer;
};


#pragma warning(pop)

// The worker's typed half (GatherTypedObject), with the lookup of the view the gather was issued under.
void GatherTyped (
	TypeId Type,
	std::span<const HDataNode> Layers,
	const SAnalyzeInput& In,
	FStringView FieldPrefix,
	std::vector<STagDecl>& Tags,
	std::vector<SDiagnostic>& Diagnostics)
{
	GatherTypedObject(
		Type, Layers, In, In.Context != nullptr ? In.Context->Lookup : nullptr, FieldPrefix, Tags, Diagnostics);
}

void ReportType001 (const SAnalyzeInput& In, SAnalyzeResult& Out, FString Message)
{
	SDiagnostic diagnostic = importers::MakeFileDiagnostic(In, ESeverity::Error, std::move(Message), Type001);
	diagnostic.FieldPath = FString("$rowType");
	Out.Diagnostics.push_back(std::move(diagnostic));
}

/**
 * A material's root `base:` (design §6.4, §14.1; M7 decisions 13 and 14): the reserved document key naming the material
 * this one inherits from, as a reference map (`{ $asset, path? }`), gathered into one edge Build | Declared to it - field
 * path `base`, no Path flag (it names an id; a hint only helps people), never Hard or Soft, so no cook closure follows it
 * (the base's values are built into each dependent's payload, so no cooked material needs its base at run time); cook v0
 * still cooks every included material, a base among them. It is no field (registration refuses one serialized `base`) and
 * no tag; the Material builder reads its target through IBuildContext::GetUpstream. A null `base:` or `{ $asset: null }`
 * names no base; anything else that is no reference map to an asset is DATA009. Only a frt.Material document has one: on
 * every other type a root `base:` is an unknown key (TYPE003) until data-asset inheritance (§16.4).
 */
void GatherMaterialBase (CGatherer& Gatherer, HDataNode Root, SAnalyzeResult& Out)
{
	const std::optional<uint32> index = Root.FindKeyIndex(MaterialBaseKey);
	if (!index.has_value())
	{
		return;
	}
	const HDataNode node = Root.GetValue(*index);
	if (node.IsNull())
	{
		return;
	}
	// The gatherer's Path is the record's (empty) around this: the walk after it builds its field paths on it.
	const auto report = [&] (uint32 Line, uint32 Column, FString Message)
	{
		Gatherer.Path = FString(MaterialBaseKey);
		Gatherer.Report(ESeverity::Error, Data009, Line, Column, std::move(Message));
		Gatherer.Path = FString();
	};
	if (!node.IsMap())
	{
		report(
			node.GetLine(), node.GetColumn(),
			FString("base: names the material this one inherits from, as a reference map ({ $asset: ... })"));
		return;
	}
	SArchiveRef ref;
	SDiagnostic error;
	if (!reflect::ReadAssetRefNode(node, ref, &error))
	{
		report(
			error.Line != 0u ? error.Line : node.GetLine(), error.Line != 0u ? error.Column : node.GetColumn(),
			FString::Format("base: the reference is malformed: {}", error.Message));
		return;
	}
	if (ref.IsNull())
	{
		return;
	}
	if (ref.IsRow())
	{
		report(node.GetLine(), node.GetColumn(), FString("base: names a table row; a base is a material"));
		return;
	}
	SEdgeDecl& edge = Out.Edges.emplace_back();
	edge.Target = ref.Id;
	if (!ref.Path.IsEmpty() && IsWellFormedMountPath(ref.Path.View()))
	{
		edge.TargetPath = std::move(ref.Path);
	}
	edge.Flags = EDepFlags::Build | EDepFlags::Declared;
	edge.FieldPath = FString(MaterialBaseKey);
}

void GatherDataAsset (
	const CTypeRegistry& Types,
	TypeId Type,
	HDataNode Root,
	const SAnalyzeInput& In,
	SAnalyzeResult& Out)
{
	CGatherer gatherer(Types, Type, In, Out);
	const bool bMaterial = Type == reflect::core_types::Get().Material;
	gatherer.CheckKeys(Type, Root, 0u, bMaterial ? FStringView(MaterialBaseKey) : FStringView());
	if (bMaterial)
	{
		GatherMaterialBase(gatherer, Root, Out);
	}
	const HDataNode layers[] = { Root };
	gatherer.GatherRecord(layers, 0u, Out.Tags);
	if (validation::NeedsTypedInstance(Type))
	{
		if (gatherer.GetInfo().bWorkerConstructible)
		{
			GatherTyped(Type, layers, In, FStringView(), Out.Tags, Out.Diagnostics);
		}
		else
		{
			Out.bComputedTagsDeferred = true;
			Out.Flags |= ERecordFlags::TagsPending;
		}
	}
}

void GatherTable (
	const CTypeRegistry& Types,
	TypeId RowType,
	HDataNode Root,
	const SAnalyzeInput& In,
	SAnalyzeResult& Out)
{
	const STypeInfo* row = Types.Get(RowType);
	if (row == nullptr || !row->bBound || row->Role != reflect::ETypeRole::TableRow)
	{
		ReportType001(
			In, Out,
			row == nullptr
				? FString("the table names no registered row type ($rowType)")
				: FString::Format("{} is no row type (role TableRow): its rows are not gathered", row->Name));
		return;
	}
	Out.RowType = RowType;   // before the rows: a table without any keeps its type
	CGatherer gatherer(Types, RowType, In, Out);
	const auto report =
		[&] (ESeverity Severity, uint32 Code, uint32 Line, uint32 Column, FStringView FieldPath, FString Message)
	{
		gatherer.Path = FString(FieldPath);
		gatherer.Report(Severity, Code, Line, Column, std::move(Message));
	};

	// The document's own keys: `$`-keys, Defaults and Rows; anything else is no part of a table.
	for (const reflect::SDataChild& child : Root.GetChildren())
	{
		if (child.Key == "$rowIdMode"
			&& !(child.Value.IsScalar() && (child.Value.GetText() == "Derived" || child.Value.GetText() == "Random")))
		{
			report(
				ESeverity::Warning, 0u, child.Value.GetLine(), child.Value.GetColumn(), "$rowIdMode",
				FString::Format(
					"$rowIdMode is Derived or Random, not '{}': rows keep their ids either way",
					child.Value.GetText()));
		}
		if (!child.Key.StartsWith('$') && child.Key != "Defaults" && child.Key != "Rows")
		{
			report(
				ESeverity::Warning, Type003, child.KeyLine, child.KeyColumn, child.Key,
				FString::Format("'{}' is no part of a table (Defaults, Rows): preserved and written back", child.Key));
		}
	}
	HDataNode defaults = Root.FindChild("Defaults");
	if (defaults.IsValid() && !defaults.IsMap() && !defaults.IsNull())
	{
		report(
			ESeverity::Error, Data009, defaults.GetLine(), defaults.GetColumn(), "Defaults",
			FString::Format("Defaults is a map of {}'s fields", row->Name));
	}
	if (!defaults.IsMap() || defaults.GetCount() == 0u)
	{
		defaults = HDataNode();
	}
	else
	{
		gatherer.Path = FString("Defaults");
		gatherer.CheckKeys(RowType, defaults);
	}
	const HDataNode rows = Root.FindChild("Rows");
	if (!rows.IsValid() || rows.IsNull())
	{
		return;
	}
	if (!rows.IsMap())
	{
		report(
			ESeverity::Error, Data009, rows.GetLine(), rows.GetColumn(), "Rows",
			FString("Rows is a map of row keys to rows"));
		return;
	}

	const bool bTyped = validation::NeedsTypedInstance(RowType);
	const bool bTypedHere = bTyped && row->bWorkerConstructible;
	if (bTyped && !bTypedHere)
	{
		Out.bComputedTagsDeferred = true;
		Out.Flags |= ERecordFlags::TagsPending;
	}
	importers::CTableRowIds rowIds(rows.GetCount());
	Out.SubEntries.reserve(Out.SubEntries.size() + rows.GetCount());
	validation::CUniqueValues unique;
	FString prefix;
	for (const reflect::SDataChild& child : rows.GetChildren())
	{
		prefix = "Rows.";
		prefix += child.Key;
		if (!rowIds.AcceptKey(child.Key, child.KeyLine, child.KeyColumn, prefix.View(), In, Out.Diagnostics)
			|| !rowIds.AcceptValue(child.Key, child.Value, prefix.View(), In, Out.Diagnostics))
		{
			continue;
		}
		const std::optional<importers::CTableRowIds::SRowId> rowId = rowIds.AssignId(
			child.Key, child.KeyLine, child.KeyColumn,
			child.Value.IsMap() ? child.Value.FindChild(NativeIdKey) : HDataNode(), prefix.View(), In, Out.Diagnostics);
		if (!rowId.has_value())
		{
			continue;
		}
		const uint64 subId = rowId->SubId;
		const ERecordFlags flags = rowId->bPinned ? ERecordFlags::PinnedId : ERecordFlags::None;

		SSubEntryDecl& sub = Out.SubEntries.emplace_back();
		sub.Label = FString(child.Key);
		sub.SubId = subId;
		sub.Type = RowType;
		sub.Flags = flags | (bTyped && !bTypedHere ? ERecordFlags::TagsPending : ERecordFlags::None);
		gatherer.Path = prefix;
		gatherer.CheckKeys(RowType, child.Value);
		HDataNode layers[2];
		uint32 count = 0u;
		if (defaults.IsValid())
		{
			layers[count++] = defaults;
		}
		if (child.Value.IsMap())
		{
			layers[count++] = child.Value;
		}
		gatherer.Path = prefix;
		gatherer.GatherRecord(std::span<const HDataNode>(layers, count), subId, sub.Tags, &unique, child.Key);
		if (bTypedHere)
		{
			GatherTyped(
				RowType, std::span<const HDataNode>(layers, count), In, prefix.View(), sub.Tags, Out.Diagnostics);
		}
	}
}
}


void GatherTypedObject (
	reflect::TypeId Type,
	std::span<const reflect::HDataNode> Layers,
	const SAnalyzeInput& In,
	const reflect::SValidateLookup* Lookup,
	FStringView FieldPrefix,
	std::vector<STagDecl>& Tags,
	std::vector<SDiagnostic>& Diagnostics)
{
	validation::CTemporaryInstance instance(Type);
	if (!instance.IsValid())
	{
		return;
	}
	reflect::SWalkOptions options;
	options.Subject = In.FileMountPath;
	reflect::SWalkReport report;   // what it cannot read the untyped walk reported already
	(void)reflect::ReadEffective(Type, Layers, instance.Get(), options, &report);
	validation::ComputeTags(Type, instance.Get(), Tags);
	validation::RunValidators(Type, instance.Get(), Lookup, FieldPrefix, In, Diagnostics);
}

void GatherFromTree (
	reflect::TypeId Type,
	reflect::TypeId RowType,
	const reflect::CDataTree& Tree,
	const SAnalyzeInput& In,
	SAnalyzeResult& Out)
{
	const CTypeRegistry& types = CTypeRegistry::Get();
	const HDataNode root = Tree.GetRoot();
	const STypeInfo* info = types.Get(Type);
	if (!root.IsMap() || info == nullptr || !info->bBound)
	{
		return;
	}
	// TYPE004: a `$type` that is not the document's first key loads, but the next save moves it first.
	if (const std::optional<uint32> typeKey = root.FindKeyIndex("$type"); typeKey.has_value() && *typeKey != 0u)
	{
		const reflect::SDataChild child = root.GetChild(*typeKey);
		SDiagnostic diagnostic = importers::MakeFileDiagnostic(
			In, ESeverity::Warning, FString("$type is not the first key: not canonical, the next save moves it first"),
			Type004);
		diagnostic.Line = child.KeyLine;
		diagnostic.Column = child.KeyColumn;
		diagnostic.FieldPath = FString("$type");
		Out.Diagnostics.push_back(std::move(diagnostic));
	}
	if (Type == reflect::core_types::Get().DataTable)
	{
		GatherTable(types, RowType, root, In, Out);
	}
	else if (info->Kind == EKind::Struct)
	{
		GatherDataAsset(types, Type, root, In, Out);
	}
}
}
