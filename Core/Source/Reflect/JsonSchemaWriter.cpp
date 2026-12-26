#include "Reflect/JsonSchemaWriter.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <vector>

#include "Assets/AssetTypes.h"
#include "Containers/StringMap.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/CanonicalEmitter.h"
#include "Reflect/DataTree.h"
#include "Reflect/TypeRegistry.h"
#include "Text/JsonWriter.h"


/**
 * The schema is built as a CDataTree (the one tree type; its builder also refuses a key written twice in one object)
 * and printed as indented JSON at the end: strings are the tree's quoted scalars, numbers and booleans its plain ones.
 * The writer exists only with editor data (SFieldMeta's Range and Tooltip); a build without
 * it refuses to write (WriteJsonSchema).
 */
namespace frt::reflect
{
#if FRT_WITH_EDITOR_DATA
namespace
{
constexpr FStringLiteral DraftUri = "http://json-schema.org/draft-07/schema#";
// The fixed $defs entries start with '$' and a row type's per-sub-field twin ends in "@row": no reflected type's name
// can (IsValidTypeName: [A-Za-z_][A-Za-z0-9_.-]*), so neither collides with a type's entry.
constexpr FStringLiteral AssetRefDef = "$assetRef";
constexpr FStringLiteral RowRefDef = "$rowRef";
constexpr FStringLiteral RowOverlaySuffix = "@row";
// The document type whose documents may name a base (§6.4, §14.1; M7 decision 14), and the reserved key that names it.
constexpr FStringLiteral MaterialTypeName = "frt.Material";
constexpr FStringLiteral BaseKey = "base";
// §3.6's row key grammar, §4.3's native id, §4.2's GUID (any case, as SGuid::Parse reads it).
constexpr FStringLiteral RowKeyPattern = "^[A-Za-z_][A-Za-z0-9_.-]{0,62}$";
constexpr FStringLiteral NativeIdPattern = "^\\$[0-9a-f]{16}$";
constexpr FStringLiteral GuidPattern = "^[0-9a-fA-F]{32}$";
// A reserved $-key ($note, later $prefab, $instance, ...; [G5]: at any depth) in a map whose other keys are entries; a
// key in §4.3's native id form ($ and 16 hex digits) is an entry keyed by id, so it is not one.
constexpr FStringLiteral ReservedKeyPattern = "^\\$(?![0-9a-f]{16}$)";


// What a field adds to its value's schema.
struct SValueExtras
{
	bool bNullable = false;
	bool bRequired = false;
	// A meta::Instanceable struct field of a table row: overridden per sub-field (§6.5), so it refers to the struct's
	// "@row" twin, whose sub-fields take null as well.
	bool bRowOverlay = false;
	FStringView Description;
	FString Deprecation;
	std::optional<double> Min;
	std::optional<double> Max;
	FStringView KeyField;
};


// The integer range a schema states: the 8- and 16-bit kinds' and the unsigned ones' (int32 and int64 state none, so
// the common integer field carries no noise).
void GetIntegerBounds (EKind Kind, std::optional<double>& OutMin, std::optional<double>& OutMax)
{
	switch (Kind)
	{
		case EKind::Int8:
			OutMin = -128.0;
			OutMax = 127.0;
			break;
		case EKind::Int16:
			OutMin = -32768.0;
			OutMax = 32767.0;
			break;
		case EKind::UInt8:
			OutMin = 0.0;
			OutMax = 255.0;
			break;
		case EKind::UInt16:
			OutMin = 0.0;
			OutMax = 65535.0;
			break;
		case EKind::UInt32:
			OutMin = 0.0;
			OutMax = 4294967295.0;
			break;
		case EKind::UInt64: OutMin = 0.0; break;
		default: break;
	}
}


class CSchemaWriter
{
public:
	CSchemaWriter (const CTypeRegistry& InRegistry, const SJsonSchemaOptions& InOptions)
		: Registry(InRegistry)
		, Options(InOptions)
	{}

	bool Write (FString& Out, SDiagnostic* OutError)
	{
		Collect();

		B.BeginMap(0u, 0u);
		KeyText("$schema", DraftUri);
		KeyText("$comment", "Generated from the reflected types by FRT.bat assets schemas: do not edit.");
		KeyText("title", Options.Title);
		KeyText("type", "object");
		Key("required");
		TextList({ FStringView("$type") });
		Key("properties");
		B.BeginMap(0u, 0u);
		{
			Key("$type");
			WriteNameEnum(DocumentNames);
			Key("$version");
			WriteVersionSchema();
			Key("$note");
			WriteTypeOnly("string");
			Key("$rowIdMode");
			B.BeginMap(0u, 0u);
			Key("enum");
			TextList({ FStringView("Derived"), FStringView("Random") });
			B.End();
		}
		B.End();
		if (!DocumentNames.empty())   // draft-07: allOf holds one schema at least
		{
			Key("allOf");
			B.BeginSequence(0u, 0u);
			for (const SName& name : DocumentNames)
			{
				WriteBranch(
					"$type", name.Name.View(), [&] { KeyText("$ref", DefRef(Registry.Get(name.Type)->Name).View()); });
			}
			B.End();
		}
		KeyBool("additionalProperties", true);
		Key("$defs");
		WriteDefs();
		B.End();

		CDataTree tree;
		if (!B.Finish(tree, OutError))
		{
			Out.Clear();
			return false;
		}
		Out.Clear();
		AppendJson(tree.GetRoot(), 0u, Out);
		Out += '\n';
		return true;
	}

private:
	struct SName
	{
		FString Name;
		TypeId Type = InvalidTypeId;
	};


	// ---- What the schema covers ----

	[[nodiscard]] bool IsCovered (const STypeInfo& Info) const noexcept
	{
		if (!Info.bBound || Info.bRefused)
		{
			return false;
		}
		if (Options.Modules.empty())
		{
			return true;
		}
		return std::any_of(
			Options.Modules.begin(), Options.Modules.end(), [&] (FStringView Module) { return Info.Module == Module; });
	}

	void AddNames (const STypeInfo& Info, std::vector<SName>& Out)
	{
		Out.push_back({ FString(Info.Name), Info.Id });
		for (const FStringView former : Info.FormerTypeNames)
		{
			Out.push_back({ FString(former), Info.Id });
		}
	}

	void Reach (TypeId Type)
	{
		const STypeInfo* info = Registry.Get(Type);
		if (info == nullptr || Type >= Reached.size() || Reached[Type])
		{
			return;
		}
		switch (info->Kind)
		{
			case EKind::Array:
			case EKind::StringMap:
			case EKind::Optional: Reach(info->Element); return;
			case EKind::Struct:
			case EKind::Enum:
			case EKind::Flags:
			case EKind::Custom: break;
			default: return;
		}
		Reached[Type] = true;
		Defs.push_back(Type);
		if (info->Kind != EKind::Struct)
		{
			return;
		}
		Reach(info->Base);
		for (const SFieldInfo& field : info->Fields)
		{
			if (!HasAnyFlags(field.Flags, EFieldFlags::Transient))
			{
				Reach(field.Type);
			}
		}
	}

	// The types whose documents are assets of an asset type of their own (SAssetTypeInfo::DocumentType), by TypeId: such a
	// type needs no role DataAsset. By name, since Registry need not be the process's.
	[[nodiscard]] std::vector<bool> FindDocumentTypes () const
	{
		std::vector<bool> types(Registry.GetCount(), false);
		const assets::CAssetTypeRegistry& assetTypes = assets::CAssetTypeRegistry::Get();
		for (uint32 i = 0u; i < assetTypes.GetCount(); ++i)
		{
			const FStringView name = assetTypes.Get(static_cast<assets::EAssetTypeIndex>(i)).DocumentType;
			const TypeId type = name.IsEmpty() ? InvalidTypeId : Registry.Find(name).Type;
			if (type != InvalidTypeId)
			{
				types[type] = true;
			}
		}
		return types;
	}

	void Collect ()
	{
		DataTable = Registry.Find(core_types::DataTableName).Type;
		MaterialType = Registry.Find(MaterialTypeName).Type;
		const std::vector<bool> documentTypes = FindDocumentTypes();
		Reached.assign(Registry.GetCount(), false);
		for (uint32 i = 0u; i < Registry.GetCount(); ++i)
		{
			const STypeInfo* info = Registry.Get(static_cast<TypeId>(i));
			if (info == nullptr || info->Kind != EKind::Struct || !IsCovered(*info))
			{
				continue;
			}
			if (info->Role == ETypeRole::DataAsset || info->Id == DataTable || documentTypes[i])
			{
				AddNames(*info, DocumentNames);
				Reach(info->Id);
			}
			else if (info->Role == ETypeRole::TableRow)
			{
				AddNames(*info, RowNames);
				Reach(info->Id);
			}
		}
		const auto byName = [] (const SName& A, const SName& B) { return A.Name.View() < B.Name.View(); };
		std::sort(DocumentNames.begin(), DocumentNames.end(), byName);
		std::sort(RowNames.begin(), RowNames.end(), byName);
		Overlaid.assign(Registry.GetCount(), false);
		for (const SName& name : RowNames)
		{
			ReachOverlays(*Registry.Get(name.Type));
		}
	}

	// The meta::Instanceable struct fields of Info, a row type or a row overlay, as GetFieldExtras marks them: each
	// struct gets an "@row" twin, and so do the Instanceable struct fields inside it.
	void ReachOverlays (const STypeInfo& Info)
	{
		std::vector<std::pair<const STypeInfo*, size_t>> fields;
		CollectFields(Info, 0u, fields);
		for (const auto& [owner, index] : fields)
		{
			const SFieldInfo& field = owner->Fields[index];
			const STypeInfo* type = Registry.Get(field.Type);
			if (!HasAnyFlags(field.Flags, EFieldFlags::Instanceable) || type == nullptr || type->Kind != EKind::Struct
				|| field.Type >= Overlaid.size() || Overlaid[field.Type])
			{
				continue;
			}
			Overlaid[field.Type] = true;
			Overlays.push_back(field.Type);
			ReachOverlays(*type);
		}
	}

	[[nodiscard]] static FString GetOverlayName (FStringView TypeName)
	{
		return FString::Format("{}{}", TypeName, RowOverlaySuffix);
	}

	// ---- Builder helpers ----

	void Key (FStringView Name) { B.Key(Name, 0u, 0u); }
	void Text (FStringView Value) { B.Scalar(Value, EScalarStyle::DoubleQuoted, 0u, 0u); }

	void KeyText (FStringView Name, FStringView Value)
	{
		Key(Name);
		Text(Value);
	}

	void KeyBool (FStringView Name, bool bValue)
	{
		Key(Name);
		B.Scalar(bValue ? "true" : "false", EScalarStyle::Plain, 0u, 0u);
	}

	void KeyNumber (FStringView Name, double Value)
	{
		FString text;
		AppendCanonicalNumber(text, Value);
		Key(Name);
		B.Scalar(text.View(), EScalarStyle::Plain, 0u, 0u);
	}

	void TextList (std::initializer_list<FStringView> Values)
	{
		B.BeginSequence(0u, 0u);
		for (const FStringView value : Values)
		{
			Text(value);
		}
		B.End();
	}

	// "type": "integer", or ["integer", "null"].
	void KeyType (FStringView Type, bool bNullable)
	{
		Key("type");
		if (bNullable)
		{
			TextList({ Type, FStringView("null") });
		}
		else
		{
			Text(Type);
		}
	}

	void WriteTypeOnly (FStringView Type)
	{
		B.BeginMap(0u, 0u);
		KeyText("type", Type);
		B.End();
	}

	void WriteVersionSchema ()
	{
		B.BeginMap(0u, 0u);
		KeyText("type", "integer");
		KeyNumber("minimum", 1.0);
		B.End();
	}

	[[nodiscard]] static FString DefRef (FStringView Name) { return FString::Format("#/$defs/{}", Name); }

	// { "enum": [names] }, or { "type": "string" } when there is no name to list (draft-07 wants one at least).
	void WriteNameEnum (const std::vector<SName>& Names)
	{
		B.BeginMap(0u, 0u);
		if (Names.empty())
		{
			KeyText("type", "string");
		}
		else
		{
			Key("enum");
			B.BeginSequence(0u, 0u);
			for (const SName& name : Names)
			{
				Text(name.Name.View());
			}
			B.End();
		}
		B.End();
	}

	// { "if": { "properties": { Key: { "const": Value } }, "required": [Key] }, "then": { ... } }
	template <typename TThen>
	void WriteBranch (FStringView Discriminator, FStringView Value, TThen&& WriteThen)
	{
		B.BeginMap(0u, 0u);
		Key("if");
		B.BeginMap(0u, 0u);
		Key("properties");
		B.BeginMap(0u, 0u);
		Key(Discriminator);
		B.BeginMap(0u, 0u);
		KeyText("const", Value);
		B.End();
		B.End();
		Key("required");
		TextList({ Discriminator });
		B.End();
		Key("then");
		B.BeginMap(0u, 0u);
		WriteThen();
		B.End();
		B.End();
	}

	void WriteAnnotations (const SValueExtras& Extras)
	{
		if (!Extras.Description.IsEmpty())
		{
			KeyText("description", Extras.Description);
		}
		if (!Extras.Deprecation.IsEmpty())
		{
			KeyText("deprecationMessage", Extras.Deprecation.View());
		}
	}

	// A $ref, wrapped when it has company: draft-07 ignores every sibling of a $ref.
	void WriteRef (FStringView Def, const SValueExtras& Extras)
	{
		const FString ref = DefRef(Def);
		B.BeginMap(0u, 0u);
		if (Extras.bNullable)
		{
			Key("anyOf");
			B.BeginSequence(0u, 0u);
			B.BeginMap(0u, 0u);
			KeyText("$ref", ref.View());
			B.End();
			WriteTypeOnly("null");
			B.End();
			WriteAnnotations(Extras);
		}
		else if (!Extras.Description.IsEmpty() || !Extras.Deprecation.IsEmpty())
		{
			Key("allOf");
			B.BeginSequence(0u, 0u);
			B.BeginMap(0u, 0u);
			KeyText("$ref", ref.View());
			B.End();
			B.End();
			WriteAnnotations(Extras);
		}
		else
		{
			KeyText("$ref", ref.View());
		}
		B.End();
	}

	void WriteBounds (std::optional<double> Min, std::optional<double> Max)
	{
		if (Min.has_value() && std::isfinite(*Min))
		{
			KeyNumber("minimum", *Min);
		}
		if (Max.has_value() && std::isfinite(*Max))
		{
			KeyNumber("maximum", *Max);
		}
	}

	// In a map whose keys are entries (a keyed array, a string map): reserved $-keys are no entries, so draft-07's
	// additionalProperties, which applies to the keys patternProperties does not match, leaves them alone.
	void WriteReservedKeys ()
	{
		Key("patternProperties");
		B.BeginMap(0u, 0u);
		Key(ReservedKeyPattern);
		B.BeginMap(0u, 0u);
		B.End();
		B.End();
	}

	// An element below a container: the field's range and nothing else of its annotations.
	[[nodiscard]] static SValueExtras ForElement (const SValueExtras& Extras, bool bNullable)
	{
		SValueExtras element;
		element.bNullable = bNullable;
		element.Min = Extras.Min;
		element.Max = Extras.Max;
		return element;
	}

	// ---- Values ----

	void WriteValue (TypeId Type, const SValueExtras& Extras)
	{
		const STypeInfo* info = Registry.Get(Type);
		if (info == nullptr)
		{
			B.BeginMap(0u, 0u);
			WriteAnnotations(Extras);
			B.End();
			return;
		}
		switch (info->Kind)
		{
			case EKind::Optional:
			{
				SValueExtras value = ForElement(Extras, true);
				value.Description = Extras.Description;
				value.Deprecation = Extras.Deprecation;
				WriteValue(info->Element, value);
				return;
			}
			case EKind::Struct:
			case EKind::Enum:
			case EKind::Flags:
			case EKind::Custom:
				if (Extras.bRowOverlay && info->Kind == EKind::Struct)
				{
					WriteRef(GetOverlayName(info->Name).View(), Extras);
				}
				else
				{
					WriteRef(info->Name, Extras);
				}
				return;
			case EKind::AssetRef:
			case EKind::SoftAssetRef:
			{
				SValueExtras reference = Extras;
				reference.bNullable = false;   // the def takes null itself
				WriteRef(AssetRefDef, reference);
				return;
			}
			case EKind::RowRef:
			case EKind::SoftRowRef:
			{
				SValueExtras reference = Extras;
				reference.bNullable = false;
				WriteRef(RowRefDef, reference);
				return;
			}
			default: break;
		}

		B.BeginMap(0u, 0u);
		switch (info->Kind)
		{
			case EKind::Bool: KeyType("boolean", Extras.bNullable); break;
			case EKind::Float:
			case EKind::Double:
				KeyType("number", Extras.bNullable);
				WriteBounds(Extras.Min, Extras.Max);
				break;
			case EKind::String:
				KeyType("string", Extras.bNullable);
				if (Extras.bRequired)
				{
					KeyNumber("minLength", 1.0);
				}
				break;
			case EKind::Array:
				if (!Extras.KeyField.IsEmpty())
				{
					// meta::Keyed: a mapping keyed by the key field (§6.3.3); an entry may be a tombstone.
					KeyType("object", Extras.bNullable);
					WriteReservedKeys();
					Key("additionalProperties");
					WriteValue(info->Element, ForElement(Extras, true));
				}
				else
				{
					KeyType("array", Extras.bNullable);
					Key("items");
					WriteValue(info->Element, ForElement(Extras, false));
					if (Extras.bRequired)
					{
						KeyNumber("minItems", 1.0);
					}
				}
				break;
			case EKind::StringMap:
				KeyType("object", Extras.bNullable);
				WriteReservedKeys();
				Key("additionalProperties");
				WriteValue(info->Element, ForElement(Extras, true));
				break;
			default:
				if (detail::IsIntegerKind(info->Kind))
				{
					KeyType("integer", Extras.bNullable);
					std::optional<double> min;
					std::optional<double> max;
					GetIntegerBounds(info->Kind, min, max);
					if (Extras.Min.has_value() && std::isfinite(*Extras.Min)
						&& (!min.has_value() || *Extras.Min > *min))
					{
						min = Extras.Min;
					}
					if (Extras.Max.has_value() && std::isfinite(*Extras.Max)
						&& (!max.has_value() || *Extras.Max < *max))
					{
						max = Extras.Max;
					}
					WriteBounds(min, max);
				}
				// Kinds M5 refuses at registration (EntityRef, the gameplay tags) accept anything.
				break;
		}
		WriteAnnotations(Extras);
		B.End();
	}

	// ---- Definitions ----

	// A field of Info (its index in Info.Fields) with what its editor data adds.
	[[nodiscard]] SValueExtras GetFieldExtras (const STypeInfo& Info, size_t Index, bool bRow) const
	{
		const SFieldInfo& field = Info.Fields[Index];
		SValueExtras extras;
		extras.bNullable = bRow;
		extras.bRowOverlay = bRow && HasAnyFlags(field.Flags, EFieldFlags::Instanceable);
		extras.bRequired = HasAnyFlags(field.Flags, EFieldFlags::Required);
		extras.KeyField = field.KeyField;
		if (HasAnyFlags(field.Flags, EFieldFlags::Deprecated))
		{
			extras.Deprecation = FString::Format("{} is deprecated: it is read, but no longer written", field.Name);
		}
		// Editor metadata is not copied into the registry: the bound descriptor holds it (same field order).
		if (Info.bBound && Info.Desc != nullptr && Index < Info.Desc->Fields.size())
		{
			if (const SFieldMeta* meta = Info.Desc->Fields[Index].Meta)
			{
				extras.Description = meta->Tooltip;
				if (!std::isnan(meta->Min))
				{
					extras.Min = meta->Min;
				}
				if (!std::isnan(meta->Max))
				{
					extras.Max = meta->Max;
				}
			}
		}
		return extras;
	}

	void CollectFields (
		const STypeInfo& Info,
		uint32 Depth,
		std::vector<std::pair<const STypeInfo*, size_t>>& Out) const
	{
		if (Info.Base != InvalidTypeId && Depth < CTypeRegistry::MaxTypes)
		{
			if (const STypeInfo* base = Registry.Get(Info.Base))
			{
				CollectFields(*base, Depth + 1u, Out);
			}
		}
		for (size_t i = 0u; i < Info.Fields.size(); ++i)
		{
			if (!HasAnyFlags(Info.Fields[i].Flags, EFieldFlags::Transient) && Info.Fields[i].Type != InvalidTypeId)
			{
				Out.emplace_back(&Info, i);
			}
		}
	}

	// A struct's entry; bOverlay: its "@row" twin, the struct as an Instanceable field of a table row overrides it, per
	// sub-field, so every sub-field also takes null (a `~` drops what Defaults set, §6.5).
	void WriteStructDef (const STypeInfo& Info, bool bOverlay)
	{
		const bool bRowType = !bOverlay && Info.Role == ETypeRole::TableRow;
		const bool bRow = bRowType || bOverlay;
		B.BeginMap(0u, 0u);
		KeyText("type", "object");
		if (bOverlay)
		{
			KeyText(
				"description",
				FString::Format(
					"{} as a table row's meta::Instanceable field: overridden per sub-field, "
					"and a sub-field may be null to drop what Defaults set.",
					Info.Name).View());
		}
		else if (Info.bBound && Info.Desc != nullptr && Info.Desc->Meta != nullptr
			&& !Info.Desc->Meta->Tooltip.IsEmpty())
		{
			KeyText("description", Info.Desc->Meta->Tooltip);
		}
		Key("properties");
		B.BeginMap(0u, 0u);
		FStringSet names;
		if (bRowType)
		{
			Key("$id");
			B.BeginMap(0u, 0u);
			KeyText("type", "string");
			KeyText("pattern", NativeIdPattern);
			KeyText(
				"description",
				"The row's pinned id (§4.3): written when the row was renamed, so referrers keep "
				"resolving.");
			B.End();
			Key("$note");
			WriteTypeOnly("string");
			names.emplace("$id");
			names.emplace("$note");
		}
		if (!bOverlay && Info.Id == MaterialType)
		{
			// The frt.Material branch's `base:` (M7 decision 14): a reserved document key, no field (registration refuses a
			// field serialized `base`), so it is declared here, beside the fields, as the reference map it is.
			SValueExtras extras;
			extras.Description =
				"The material this one inherits from (§6.4, §14.1): what this document leaves out comes from it. "
				"A reserved document key, never a field.";
			Key(BaseKey);
			WriteRef(AssetRefDef, extras);
			names.emplace(BaseKey);
		}
		std::vector<std::pair<const STypeInfo*, size_t>> fields;
		CollectFields(Info, 0u, fields);
		for (const auto& [owner, index] : fields)
		{
			const SFieldInfo& field = owner->Fields[index];
			if (!names.emplace(field.Name).second)
			{
				continue;
			}
			Key(field.Name);
			WriteValue(field.Type, GetFieldExtras(*owner, index, bRow));
		}
		// Former names: read through the alias (LoadedThroughRedirect), so an IDE accepts them and says where they went.
		for (const auto& [owner, index] : fields)
		{
			const SFieldInfo& field = owner->Fields[index];
			for (const FStringView former : field.FormerNames)
			{
				if (!names.emplace(former).second)
				{
					continue;
				}
				SValueExtras extras = GetFieldExtras(*owner, index, bRow);
				const FString description = FString::Format(
					"Former name of {}: read as {}, and the next save writes {}.", field.Name, field.Name, field.Name);
				extras.Description = description.View();
				extras.Deprecation = FString::Format("renamed to {}", field.Name);
				Key(former);
				WriteValue(field.Type, extras);
			}
		}
		B.End();
		KeyBool("additionalProperties", true);
		B.End();
	}

	void WriteDataTableDef ()
	{
		B.BeginMap(0u, 0u);
		KeyText("type", "object");
		KeyText(
			"description",
			"A data table (§3.6): rows of one reflected row type, keyed by row key, storing overrides "
			"of Defaults and the row type's C++ defaults.");
		Key("required");
		TextList({ FStringView("$rowType") });
		Key("properties");
		B.BeginMap(0u, 0u);
		{
			Key("$rowType");
			WriteNameEnum(RowNames);
			Key("$rowVersion");
			WriteVersionSchema();
			Key("Defaults");
			B.BeginMap(0u, 0u);
			KeyType("object", true);
			B.End();
			Key("Rows");
			B.BeginMap(0u, 0u);
			KeyType("object", true);
			Key("propertyNames");
			B.BeginMap(0u, 0u);
			KeyText("pattern", RowKeyPattern);
			B.End();
			B.End();
		}
		B.End();
		if (!RowNames.empty())   // draft-07: allOf holds one schema at least
		{
			Key("allOf");
			B.BeginSequence(0u, 0u);
			for (const SName& name : RowNames)
			{
				const FStringView row = Registry.Get(name.Type)->Name;
				WriteBranch("$rowType", name.Name.View(), [&]
				{
					SValueExtras nullable;
					nullable.bNullable = true;
					Key("properties");
					B.BeginMap(0u, 0u);
					Key("Defaults");
					WriteRef(row, nullable);
					Key("Rows");
					B.BeginMap(0u, 0u);
					Key("additionalProperties");
					WriteRef(row, nullable);
					B.End();
					B.End();
				});
			}
			B.End();
		}
		KeyBool("additionalProperties", true);
		B.End();
	}

	void WriteEnumDef (const STypeInfo& Info)
	{
		// The entries' names in declaration order, then their former names (M6 decision 8), which documents may still say,
		// as the root's `$type` lists FormerTypeNames; each name once.
		const auto writeNames = [&]
		{
			Key("enum");
			B.BeginSequence(0u, 0u);
			std::vector<FStringView> written;
			const auto add = [&] (FStringView Name)
			{
				if (std::find(written.begin(), written.end(), Name) == written.end())
				{
					written.push_back(Name);
					Text(Name);
				}
			};
			for (const SEnumEntryInfo& entry : Info.EnumEntries)
			{
				add(entry.Name);
			}
			for (const SEnumEntryInfo& entry : Info.EnumEntries)
			{
				for (const FStringView former : entry.FormerNames)
				{
					add(former);
				}
			}
			B.End();
		};
		B.BeginMap(0u, 0u);
		if (Info.Kind == EKind::Flags)
		{
			// A flag enum is written as the list of its set flags' names (§6.3.3).
			KeyText("type", "array");
			Key("items");
			B.BeginMap(0u, 0u);
			KeyText("type", "string");
			writeNames();
			B.End();
			KeyBool("uniqueItems", true);
		}
		else
		{
			KeyText("type", "string");
			writeNames();
		}
		B.End();
	}

	void WriteNumberSequence (uint32 MinCount, uint32 MaxCount, FStringView Description)
	{
		B.BeginMap(0u, 0u);
		KeyText("type", "array");
		Key("items");
		WriteTypeOnly("number");
		KeyNumber("minItems", static_cast<double>(MinCount));
		KeyNumber("maxItems", static_cast<double>(MaxCount));
		if (!Description.IsEmpty())
		{
			KeyText("description", Description);
		}
		B.End();
	}

	// The custom value types' text forms (Reflect/CustomOps.h): a flow sequence of numbers, a transform's map, a GUID.
	void WriteCustomDef (const STypeInfo& Info)
	{
		if (Info.Name == "frt.Color")
		{
			WriteNumberSequence(3u, 4u, "A color: [r, g, b] or [r, g, b, a].");
		}
		else if (Info.Name == "frt.Vector2f")
		{
			WriteNumberSequence(2u, 2u, "A 2D vector: [x, y].");
		}
		else if (Info.Name == "frt.Vector3f")
		{
			WriteNumberSequence(3u, 3u, "A 3D vector: [x, y, z].");
		}
		else if (Info.Name == "frt.Transform")
		{
			B.BeginMap(0u, 0u);
			KeyText("type", "object");
			KeyText("description", "A transform: { Translation: [x, y, z], Rotation: [x, y, z], Scale: [x, y, z] }.");
			Key("properties");
			B.BeginMap(0u, 0u);
			for (const FStringView key : { FStringView("Translation"), FStringView("Rotation"), FStringView("Scale") })
			{
				Key(key);
				WriteNumberSequence(3u, 3u, {});
			}
			B.End();
			KeyBool("additionalProperties", true);
			B.End();
		}
		else if (Info.Name == "frt.Guid")
		{
			B.BeginMap(0u, 0u);
			KeyText("type", "string");
			KeyText("pattern", GuidPattern);
			B.End();
		}
		else
		{
			B.BeginMap(0u, 0u);
			KeyText("description", FString::Format("A value of the custom type {}.", Info.Name).View());
			B.End();
		}
	}

	void WriteReferenceDef (bool bRow)
	{
		B.BeginMap(0u, 0u);
		KeyType("object", true);
		KeyText(
			"description",
			bRow
				? FStringView(
					"A reference to a table row (§4.4): the table's GUID, the row key, the row's id when it differs "
					"from the key's hash, and a path hint; or null.")
				: FStringView(
					"A reference to an asset (§4.4): its GUID, a sub-asset label or native id, and a path hint; or "
					"null."));
		Key("required");
		if (bRow)
		{
			TextList({ FStringView("$asset"), FStringView("row") });
		}
		else
		{
			TextList({ FStringView("$asset") });
		}
		Key("properties");
		B.BeginMap(0u, 0u);
		Key("$asset");
		B.BeginMap(0u, 0u);
		KeyType("string", true);
		KeyText("pattern", GuidPattern);
		B.End();
		if (bRow)
		{
			Key("row");
			B.BeginMap(0u, 0u);
			KeyText("type", "string");
			KeyText("pattern", RowKeyPattern);
			B.End();
			Key("id");
			B.BeginMap(0u, 0u);
			KeyText("type", "string");
			KeyText("pattern", NativeIdPattern);
			B.End();
		}
		else
		{
			Key("sub");
			WriteTypeOnly("string");
		}
		Key("path");
		WriteTypeOnly("string");
		B.End();
		KeyBool("additionalProperties", true);
		B.End();
	}

	void WriteDefs ()
	{
		struct SDef
		{
			FString Name;
			TypeId Type = InvalidTypeId;   // InvalidTypeId: $assetRef or $rowRef
			bool bOverlay = false;         // a struct's "@row" twin
		};
		std::vector<SDef> defs;
		for (const TypeId type : Defs)
		{
			defs.push_back({ FString(Registry.Get(type)->Name), type, false });
		}
		for (const TypeId type : Overlays)
		{
			defs.push_back({ GetOverlayName(Registry.Get(type)->Name), type, true });
		}
		defs.push_back({ FString(AssetRefDef), InvalidTypeId, false });
		defs.push_back({ FString(RowRefDef), InvalidTypeId, false });
		std::sort(
			defs.begin(), defs.end(), [] (const SDef& A, const SDef& B) { return A.Name.View() < B.Name.View(); });

		B.BeginMap(0u, 0u);
		for (const SDef& def : defs)
		{
			Key(def.Name.View());
			if (def.Type == InvalidTypeId)
			{
				WriteReferenceDef(def.Name == RowRefDef);
				continue;
			}
			const STypeInfo& info = *Registry.Get(def.Type);
			if (def.bOverlay)
			{
				WriteStructDef(info, true);
			}
			else if (def.Type == DataTable)
			{
				WriteDataTableDef();
			}
			else if (info.Kind == EKind::Struct)
			{
				WriteStructDef(info, false);
			}
			else if (info.Kind == EKind::Enum || info.Kind == EKind::Flags)
			{
				WriteEnumDef(info);
			}
			else
			{
				WriteCustomDef(info);
			}
		}
		B.End();
	}

	// ---- Printing ----

	static void AppendIndent (FString& Out, uint32 Indent) { Out.AppendChars(' ', Indent); }

	static void AppendJson (HDataNode Node, uint32 Indent, FString& Out)
	{
		switch (Node.GetKind())
		{
			case EDataNodeKind::Map:
			case EDataNodeKind::Sequence:
			{
				const bool bMap = Node.IsMap();
				const uint32 count = Node.GetCount();
				if (count == 0u)
				{
					Out += bMap ? "{}" : "[]";
					return;
				}
				Out += bMap ? "{\n" : "[\n";
				for (uint32 i = 0u; i < count; ++i)
				{
					AppendIndent(Out, Indent + 2u);
					if (bMap)
					{
						json::AppendJsonString(Out, Node.GetKey(i));
						Out += ": ";
					}
					AppendJson(Node.GetValue(i), Indent + 2u, Out);
					Out += i + 1u < count ? ",\n" : "\n";
				}
				AppendIndent(Out, Indent);
				Out += bMap ? '}' : ']';
				return;
			}
			case EDataNodeKind::Scalar:
				if (Node.GetScalarStyle() == EScalarStyle::Plain)
				{
					Out += Node.GetText();
				}
				else
				{
					json::AppendJsonString(Out, Node.GetText());
				}
				return;
			default: Out += "null"; return;
		}
	}

	const CTypeRegistry& Registry;
	const SJsonSchemaOptions& Options;
	CDataTreeBuilder B;
	TypeId DataTable = InvalidTypeId;
	TypeId MaterialType = InvalidTypeId;
	std::vector<SName> DocumentNames;
	std::vector<SName> RowNames;
	std::vector<bool> Reached;
	std::vector<TypeId> Defs;
	std::vector<bool> Overlaid;
	std::vector<TypeId> Overlays;   // structs with an "@row" twin
};
}
#endif


bool WriteJsonSchema (
	const CTypeRegistry& Registry,
	const SJsonSchemaOptions& Options,
	FString& Out,
	SDiagnostic* OutError)
{
#if FRT_WITH_EDITOR_DATA
	CSchemaWriter writer(Registry, Options);
	return writer.Write(Out, OutError);
#else
	// Without editor data the descriptors carry no Range or Tooltip: the schema would come out weaker, and overwrite or
	// fail the committed one depending on the build.
	(void)Registry;
	(void)Options;
	Out.Clear();
	if (OutError != nullptr)
	{
		*OutError = SDiagnostic {};
		OutError->Severity = ESeverity::Error;
		OutError->Message = FString(
			"the JSON Schema is written from editor data (Range, Tooltip), which this "
			"build does not have: run a tool build (Development)");
	}
	return false;
#endif
}
}
