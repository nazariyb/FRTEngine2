#include "Reflect/TypeRegistry.h"

#include <optional>

#include "Containers/Array.h"
#include "Containers/String.h"
#include "Assets/AssetTypes.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Graphics/Render/MaterialData.h"
#include "Input/InputActionData.h"
#include "Reflect/ReflectMacros.h"


/**
 * Core's reflected types (design §6.2, M5 decision 9), registered once by CEngine::StartUp (and Core-Test's main) before
 * any module registers, in this order: the builtin scalars, the custom value types, frt.DataTable, the import-facts
 * types, then the asset types (assets::RegisterCoreAssetTypes), then the importers' settings types
 * (assets::RegisterImporterSettingsTypes: frt.TextureSettings, frt.GltfSettings, frt.CsvTableSettings and their enums, then
 * M9c's frt.BlenderSettings). M7's
 * frt.Material groups and frt.AlphaMode cannot come last, though M7 decision 2 asked for that so that no TypeId would move:
 * a struct registers the closure of its field types with it (CTypeRegistry::RegisterCore), so they take the TypeIds right
 * after frt.Material's own, and every Core type registered after frt.Material - frt.InputActionMap, frt.InputAction, the
 * importers' settings types - has a larger TypeId than in M6 (frt.InputActionMap registers frt.InputActionEntry and
 * frt.InputActionKind with it the same way). The list at the end names them once more and changes nothing
 * (a type registered already keeps its TypeId). No TypeId is persisted, so the shift is invisible outside one process:
 * records, snapshots, journals, cooked registries and the schema lock name types, and a snapshot's types are remapped by
 * name.
 *
 * The import-facts types describe what an importer's Analyze records for its assets: their Searchable fields are M4's
 * static tag keys exactly (name, ETagType, flags, column order; Name tags through meta::TagAsName), so a record's type
 * table keeps its columns when the static table goes. They are Plain (never a .frt document type) and their scalar facts are
 * optional: an importer that recorded no value leaves the tag absent, never zero. frt.Material, frt.InputActionMap and
 * frt.InputAction are document types, in what were import-facts slots: graphics::SMaterialData
 * (Graphics/Render/MaterialData.h; role DataAsset, version 4), input::SInputActionMapData and input::SInputActionData
 * (Input/InputActionData.h; role DataAsset, version 2, the map primary). frt.DataTable has no fields: the Document
 * importer, GatherFromTree, EmitDocument and the JSON Schema writer recognise it by its TypeId
 * (core_types::Get().DataTable).
 *
 * Core types declare no functions (M5 decision 17: registration refuses and asserts it), frt.Material included: its legacy
 * versions 1-3 are the legacy reader's (M7 decision 15), so it has no upgraders.
 */
namespace frt::reflect::core_facts
{
struct SUnknownFacts
{};


struct SRawFacts
{};


struct STextureFacts
{
	std::optional<int64> Width;
	std::optional<int64> Height;
	std::optional<int64> Channels;
	std::optional<bool> HasAlpha;
};


// Counts summed over the glTF file's accessors. BlenderVersion (M9c decision 35, appended so no tag key's index moves): the
// Blender version that saved a .blend ("5.1", "2.79"), from its header, a Name tag; a glTF record has none. It is an FString:
// meta::TagAsName takes no std::optional, and a tag nobody recorded is absent anyway.
struct SModelFacts
{
	std::optional<int64> MeshCount;
	std::optional<int64> MaterialCount;
	std::optional<int64> ImageCount;
	std::optional<int64> VertexCount;
	std::optional<int64> TriangleCount;
	FString BlenderVersion;
};


struct SMeshFacts
{
	std::optional<int64> VertexCount;
	std::optional<int64> TriangleCount;
};


struct SDataTableDocument
{};
}


FRT_DECLARE_TYPE(frt::reflect::core_facts::SUnknownFacts, "frt.Unknown");
FRT_DECLARE_TYPE(frt::reflect::core_facts::SRawFacts, "frt.Raw");
FRT_DECLARE_TYPE(frt::reflect::core_facts::STextureFacts, "frt.Texture");
FRT_DECLARE_TYPE(frt::reflect::core_facts::SModelFacts, "frt.Model");
FRT_DECLARE_TYPE(frt::reflect::core_facts::SMeshFacts, "frt.Mesh");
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
	FRT_FIELD(BlenderVersion, meta::Searchable, meta::TagAsName)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::reflect::core_facts::SMeshFacts)
	FRT_FIELD(VertexCount, meta::Searchable)
	FRT_FIELD(TriangleCount, meta::Searchable)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::reflect::core_facts::SDataTableDocument)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::input::SInputActionData, meta::DataAsset, meta::Version(2))
	FRT_FIELD(Kind, meta::Searchable)
FRT_REFLECT_END()

// Not searchable: an override is a map's own business (assets validate reports it), and a binding is text nobody asks for.
FRT_REFLECT_STRUCT(frt::input::SInputActionEntry)
	FRT_FIELD(Name, meta::Searchable, meta::TagAsName)
	FRT_FIELD(Action, meta::Searchable, meta::Required)
	FRT_FIELD(KindOverride, meta::NotSearchable)
	FRT_FIELD(Bindings, meta::NotSearchable)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::input::SInputActionMapData, meta::Primary("InputMap"), meta::Version(2))
	FRT_FIELD(Actions, meta::Keyed("Name"))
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
		&TTypeTraits<graphics::SMaterialData>::Desc,   // frt.Material, in the import-facts slot (M7 decision 2)
		&TTypeTraits<input::SInputActionMapData>::Desc,   // frt.InputActionMap and frt.InputAction, in theirs
		&TTypeTraits<input::SInputActionData>::Desc,
	};
	for (const STypeDesc* type : types)
	{
		(void)registry.RegisterCore(*type);
	}
	// The asset types follow (design §6.2): F5's cross-owner line, approved by the orchestrator.
	assets::RegisterCoreAssetTypes(assets::CAssetTypeRegistry::Get());
	// The importers' settings types, after every Core type before them (M5 decision 8): ImporterTable.cpp declares them.
	assets::RegisterImporterSettingsTypes();
	// M7's types (decision 2): frt.Material's groups and its alpha mode. frt.Material's registration above registered them
	// already, right after it (a struct's field types register with it: see the header comment); naming them here keeps
	// the list complete and gives no TypeId.
	const STypeDesc* const materialTypes[] = {
		&TTypeTraits<graphics::SMaterialAlbedo>::Desc,
		&TTypeTraits<graphics::SMaterialEmissive>::Desc,
		&TTypeTraits<graphics::SMaterialNormal>::Desc,
		&TTypeTraits<graphics::SMaterialOcclusion>::Desc,
		&TTypeTraits<graphics::SMaterialAlpha>::Desc,
		&TTypeTraits<graphics::SMaterialSpecular>::Desc,
		TTypeDescOf<graphics::EAlphaMode>::Value,
	};
	for (const STypeDesc* type : materialTypes)
	{
		(void)registry.RegisterCore(*type);
	}
}
}
