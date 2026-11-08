#include "Reflect/TypeRegistry.h"

#include <optional>

#include "Containers/Array.h"
#include "Containers/String.h"
#include "Assets/AssetTypes.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Reflect/ReflectMacros.h"


/**
 * Core's reflected types (design §6.2, M5 decision 9), registered once by CEngine::StartUp (and Core-Test's main) before
 * any module registers, in this order: the builtin scalars, the custom value types, frt.DataTable, the import-facts
 * types, then the asset types (assets::RegisterCoreAssetTypes), then the importers' settings types
 * (assets::RegisterImporterSettingsTypes: frt.TextureSettings, frt.GltfSettings, frt.CsvTableSettings and their enums), last,
 * so that no earlier TypeId moves.
 *
 * The import-facts types describe what an importer's Analyze records for its assets: their Searchable fields are M4's
 * static tag keys exactly (name, ETagType, flags, column order; Name tags through meta::TagAsName), so a record's type
 * table keeps its columns when the static table goes. They are Plain (never a .frt document type until frt.Material
 * becomes one in M7 and the input types in M10) and their scalar facts are optional: an importer that recorded no
 * value leaves the tag absent, never zero. frt.DataTable has no fields: the Document importer, GatherFromTree,
 * EmitDocument and the JSON Schema writer recognise it by its TypeId (core_types::Get().DataTable).
 *
 * Core types declare no functions in M5 (decision 17: registration refuses and asserts it).
 */
namespace frt::reflect::core_facts
{
struct SUnknownFacts {};
struct SRawFacts {};

struct STextureFacts
{
	std::optional<int64> Width;
	std::optional<int64> Height;
	std::optional<int64> Channels;
	std::optional<bool> HasAlpha;
};

// Counts summed over the glTF file's accessors.
struct SModelFacts
{
	std::optional<int64> MeshCount;
	std::optional<int64> MaterialCount;
	std::optional<int64> ImageCount;
	std::optional<int64> VertexCount;
	std::optional<int64> TriangleCount;
};

struct SMeshFacts
{
	std::optional<int64> VertexCount;
	std::optional<int64> TriangleCount;
};

struct SMaterialFacts {};

struct SInputActionMapFacts
{
	TArray<FString> Actions;
};

// "Button" or "Axis".
struct SInputActionFacts
{
	FString ValueType;
};

struct SDataTableDocument {};
}

FRT_DECLARE_TYPE(frt::reflect::core_facts::SUnknownFacts, "frt.Unknown");
FRT_DECLARE_TYPE(frt::reflect::core_facts::SRawFacts, "frt.Raw");
FRT_DECLARE_TYPE(frt::reflect::core_facts::STextureFacts, "frt.Texture");
FRT_DECLARE_TYPE(frt::reflect::core_facts::SModelFacts, "frt.Model");
FRT_DECLARE_TYPE(frt::reflect::core_facts::SMeshFacts, "frt.Mesh");
FRT_DECLARE_TYPE(frt::reflect::core_facts::SMaterialFacts, "frt.Material");
FRT_DECLARE_TYPE(frt::reflect::core_facts::SInputActionMapFacts, "frt.InputActionMap");
FRT_DECLARE_TYPE(frt::reflect::core_facts::SInputActionFacts, "frt.InputAction");
FRT_DECLARE_TYPE(frt::reflect::core_facts::SDataTableDocument, "frt.DataTable");

FRT_REFLECT_STRUCT(frt::reflect::core_facts::SUnknownFacts)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::reflect::core_facts::SRawFacts)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::reflect::core_facts::STextureFacts)
	FRT_FIELD(Width, meta::Searchable)
	FRT_FIELD(Height, meta::Searchable)
	FRT_FIELD(Channels, meta::Searchable)
	FRT_FIELD(HasAlpha, meta::Searchable)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::reflect::core_facts::SModelFacts)
	FRT_FIELD(MeshCount, meta::Searchable)
	FRT_FIELD(MaterialCount, meta::Searchable)
	FRT_FIELD(ImageCount, meta::Searchable)
	FRT_FIELD(VertexCount, meta::Searchable)
	FRT_FIELD(TriangleCount, meta::Searchable)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::reflect::core_facts::SMeshFacts)
	FRT_FIELD(VertexCount, meta::Searchable)
	FRT_FIELD(TriangleCount, meta::Searchable)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::reflect::core_facts::SMaterialFacts)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::reflect::core_facts::SInputActionMapFacts)
	FRT_FIELD(Actions, meta::Searchable, meta::TagAsName)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::reflect::core_facts::SInputActionFacts)
	FRT_FIELD(ValueType, meta::Searchable, meta::TagAsName)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::reflect::core_facts::SDataTableDocument)
FRT_REFLECT_END()


namespace frt::reflect
{
void RegisterCoreTypes ()
{
	CTypeRegistry& registry = CTypeRegistry::Get();
	const STypeDesc* const builtins[] = {
		&BoolTypeDesc, &Int8TypeDesc, &Int16TypeDesc, &Int32TypeDesc, &Int64TypeDesc, &UInt8TypeDesc, &UInt16TypeDesc,
		&UInt32TypeDesc, &UInt64TypeDesc, &FloatTypeDesc, &DoubleTypeDesc, &StringTypeDesc,
	};
	for (const STypeDesc* type : builtins)
	{
		(void)registry.RegisterCore(*type);
	}
	for (const STypeDesc* type : CustomValueTypeDescs)
	{
		(void)registry.RegisterCore(*type);
	}
	const STypeDesc* const types[] = {
		&TTypeTraits<core_facts::SDataTableDocument>::Desc,
		&TTypeTraits<core_facts::SUnknownFacts>::Desc,
		&TTypeTraits<core_facts::SRawFacts>::Desc,
		&TTypeTraits<core_facts::STextureFacts>::Desc,
		&TTypeTraits<core_facts::SModelFacts>::Desc,
		&TTypeTraits<core_facts::SMeshFacts>::Desc,
		&TTypeTraits<core_facts::SMaterialFacts>::Desc,
		&TTypeTraits<core_facts::SInputActionMapFacts>::Desc,
		&TTypeTraits<core_facts::SInputActionFacts>::Desc,
	};
	for (const STypeDesc* type : types)
	{
		(void)registry.RegisterCore(*type);
	}
	// The asset types follow (design §6.2): F5's cross-owner line, approved by the orchestrator.
	assets::RegisterCoreAssetTypes(assets::CAssetTypeRegistry::Get());
	// The importers' settings types, after every other Core type (M5 decision 8): ImporterTable.cpp declares them.
	assets::RegisterImporterSettingsTypes();
}
}
