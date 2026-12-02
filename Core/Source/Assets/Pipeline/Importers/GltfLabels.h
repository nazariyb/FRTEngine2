#pragma once

#include <span>
#include <unordered_map>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Containers/String.h"
#include "Containers/StringMap.h"
#include "Reflect/TypeDesc.h"


// cgltf's document type; cgltf.h itself stays inside Core's .cpp files (GltfLabels.cpp includes it).
struct cgltf_data;


/**
 * The labels of a glTF's sub-assets and Assimp's material order (AssetManager-Design §3.2, §4.3, §14.3 step 2; M9a decisions
 * 9, 10; piece S0b, complete): the one place the `Model.Gltf` importer's Analyze, its Translate step, the `model-materials`
 * migration and MIG002's static check get a label from - no other label or material-order function exists (§16.1 item 6).
 *
 * Labels (§3.2): "kind:<name>" for a named object (its JSON name, escapes decoded), "kind:#<index>" for an unnamed one, and
 * "#2", "#3" appended to the second and third use of one label in document order; SubIds are MakeSubId of the label. Two
 * more labels are reserved and declared first, for every glTF (decisions 9, 10): FlatMeshLabel, the one flattened mesh
 * under `Hierarchy: Flatten`, and DefaultMaterialLabel, the default material Assimp's glTF importer appends after the
 * imported ones. A glTF object whose label equals one of them gets CLabelMaker's collision error (its `#`-word cannot
 * collide with the `#<index>` label of an unnamed object).
 *
 * A label is declared - Analyze gives it a sub-entry - only when no earlier label of the file has its SubId; a later
 * object with that SubId gets the collision error and no sub-entry. Its label text is then another object's: a glTF
 * material named "#default" has the reserved entry's, and of materials named "a", "a", "a#2" the third has the second's
 * ("material:a#2"). Such a material has no sub-asset, so the single-label functions below give it no label (empty): a
 * caller that matched by text would take another entry's sub-asset for it. Translate refuses (BUILD001) an import of a
 * material with no label; the migration and MIG002 skip one.
 *
 * Assimp's material index is not the glTF document's (decision 10): Assimp's glTF2 importer numbers materials in the order
 * it first retrieves them (LazyDict::Retrieve, glTF2Asset.inl), and Asset::Load retrieves the default scene (`scene`, else
 * scene 0) and its nodes depth first, each node once, a node's children before its own mesh, each mesh once with its
 * primitives' materials in order; then every skin's joints and every animation channel's target node, in document order
 * (node retrievals, which retrieve their meshes the same way). A glTF material none of those reaches is not imported.
 * GltfAssimpMaterialOrder replays it on the JSON.
 *
 * Dev pipeline only (never in a runtime path): a builder source of the Translate:Model.Gltf row (decision 48), so pure:
 * no file access, no global state, no iteration of a hash table. Any thread.
 */
namespace frt::assets
{
inline constexpr FStringLiteral FlatMeshLabel = "mesh:#flat";
inline constexpr FStringLiteral DefaultMaterialLabel = "material:#default";

/**
 * A glTF JSON string (a name or a URI as cgltf keeps it: as written) with its escapes decoded: "é", "\/" and the rest.
 * Not cgltf_decode_string, which turns every \uXXXX into UTF-8 on its own: an escaped surrogate pair (how Python's
 * json.dumps writes U+1F600) would become CESU-8 - invalid UTF-8 whose label and SubId differ from the same name written
 * unescaped, and a URI that no longer names the file Assimp's JSON reader opens. Here a high surrogate followed by an
 * escaped low one is one 4-byte sequence; a lone surrogate (or a malformed escape) becomes U+FFFD and sets bOutReplaced.
 * Raw null: empty.
 */
[[nodiscard]] FRT_CORE_API FString DecodeGltfJsonString (const char* Raw, bool& bOutReplaced);

// A glTF material's label (the label rule above) and whether Analyze declares it (see above: false when an earlier label of
// the file has its SubId, so Label is another entry's and the material has no sub-asset).
struct SGltfMaterialLabel
{
	FString Label;
	bool bDeclared = false;
};

/**
 * Every glTF material's label in document order (index = glTF material index), as Analyze gives them, and whether Analyze
 * declares each: its declarations replayed in its order (the reserved labels, every mesh's, then every material's) through
 * the same CLabelSet rules.
 */
[[nodiscard]] FRT_CORE_API std::vector<SGltfMaterialLabel> GltfMaterialLabels (const cgltf_data& Data);
// The label of glTF material GltfIndex when Analyze declares it; empty when it does not (its label is another entry's) and
// past the document's materials.
[[nodiscard]] FRT_CORE_API FString GltfMaterialLabel (const cgltf_data& Data, uint32 GltfIndex);

/**
 * For each Assimp material index below the imported count, the glTF material it is (see the replay above): Order[N] is the
 * glTF index of Assimp's material N. Order.size() is the number Assimp imports; Assimp's default material is index
 * Order.size().
 */
[[nodiscard]] FRT_CORE_API std::vector<uint32> GltfAssimpMaterialOrder (const cgltf_data& Data);

/**
 * The label of Assimp's material AssimpIndex: GltfMaterialLabel(Data, Order[AssimpIndex]) below Order.size() (empty for a
 * glTF material Analyze declares no sub-entry for), DefaultMaterialLabel at Order.size(), empty past it. Order is
 * GltfAssimpMaterialOrder(Data).
 */
[[nodiscard]] FRT_CORE_API FString GltfMaterialLabelOfAssimpIndex (const cgltf_data& Data, std::span<const uint32> Order, uint32 AssimpIndex);
}


namespace frt::assets::importers
{
/**
 * The label rule and the declaration rule of one file's labels, with no output (see above): Next makes an object's label,
 * counting its uses; Claim declares a label unless an earlier label of the set has its SubId. CLabelMaker declares an
 * Analyze's labels through one, and GltfMaterialLabels replays the glTF Analyze's declarations through another, so both
 * decide alike. Internal to Core.
 */
class CLabelSet
{
public:
	// The label of the object Index of Kind named Name (decoded; empty: unnamed): "kind:<name>" or "kind:#<index>", then
	// "#<n>" for its n-th use in this set.
	[[nodiscard]] FString Next (FStringView Kind, FStringView Name, uint64 Index);
	// Declares Label, whose SubId (MakeSubId(Label)) is SubId: null when no earlier label of the set has that SubId (Label is
	// declared), else that earlier label (Label is not).
	[[nodiscard]] const FString* Claim (const FString& Label, uint64 SubId);

private:
	TStringMap<uint32> Uses;
	std::unordered_map<uint64, FString> Labels;
};

/**
 * The labels of one file's imported objects as an Analyze declares them, in the order it declares them (see the label rule
 * above): Add makes an object's label and its sub-entry; AddReserved declares FlatMeshLabel or DefaultMaterialLabel. Two
 * labels of one file with the same SubId are an import error (a diagnostic about the file), and the later object gets no
 * sub-entry. Internal to Core (the importers' Analyze).
 */
class CLabelMaker
{
public:
	CLabelMaker (const SAnalyzeInput& InInput, SAnalyzeResult& InResult)
		: In(InInput)
		, Out(InResult)
	{}

	// The new sub-entry of the object Index of Kind named Name (decoded; empty: unnamed), or nullptr when its SubId collides.
	SSubEntryDecl* Add (FStringView Kind, FStringView Name, uint64 Index, reflect::TypeId Type);
	// The sub-entry of a reserved label (FlatMeshLabel, DefaultMaterialLabel), declared before any object's; nullptr when its
	// SubId collides.
	SSubEntryDecl* AddReserved (FStringView Label, reflect::TypeId Type);

private:
	SSubEntryDecl* Declare (FString Label, FStringView Kind, uint64 Index, reflect::TypeId Type);

	const SAnalyzeInput& In;
	SAnalyzeResult& Out;
	CLabelSet Labels;
};
}
