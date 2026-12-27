// A glTF model's closure is its import table (M9a decision 21; orchestrator decision O21, the G1 amendment): the closure walk
// pins what ICatalog::ForEachHardDependency lists (AssetManager-Design §8.5 step 1), so the Model.Gltf importer's Analyze
// declares Hard edges from the record to its own mesh:#flat, to each material Assimp imports and to material:#default
// (importers::AddOwnSubAssetEdge), and a meta's SubAssets.Remap replaces a material's edge by the target's (decision 16).
// Over a scratch project with the real registry and build service (CModelProjectTest; dev builds only), invariants:
// - the dev catalog's ForEachHardDependency of a glTF model lists exactly its mesh:#flat and each material it builds - a
//   remapped label's Remap target instead of its sub-entry, never a material Assimp does not import (NoBuild), an image or
//   a glTF-native mesh - and that set is the Model builder's import table (a zero GUID the model's own, through the alias
//   index: a label renamed with SubAssets.Renamed is its sub-entry's kept id); the record's own edges are Hard | Declared,
//   from the record, resolved to the sub-entries; a Remap of its mesh or of a NoBuild material, which the Model builder
//   never applies, changes no closure (the mesh stays, the target is never loaded), and a glTF without materials has its
//   mesh and Assimp's default;
// - a manager request of the model alone (the test types at the indices of frt.Model, frt.Mesh and frt.Material; the
//   model's text written from its import table, TestAssetTypes.h) loads its mesh and materials first: at its Finalize every
//   import names a Ready slot the model then holds, and the remapped and the NoBuild material are never loaded;
// - decision 37's feed (M6): a Remap added in the meta, then a material renamed in the source, each changes the catalog's
//   closure and lists the model, whose reload pins the new closure (its new payload names the target, then the renamed
//   material's slot).
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <map>
#include <optional>
#include <span>
#include <vector>

#include "Assets/Builders/ModelBuildTestSupport.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/TestAssetTypes.h"

#include "Assets/AssetTypes.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/CookedContainer.h"
#include "Assets/Types/MeshTypes.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::models;
using frt::test::CStreamableTestWorld;
using frt::test::CTestAssetType;
using frt::test::SStreamableWorldDesc;


namespace
{
constexpr FStringLiteral ModelPath = "/Project/Модель/Model.gltf";
constexpr FStringLiteral ModelGuid = "7a1c2b3d4e5f46a7b8c9d0e1f2a3b4c5";
constexpr FStringLiteral RenamedPath = "/Project/Модель/Renamed.gltf";
constexpr FStringLiteral RenamedGuid = "9c3e4d5f607148c9a0e1f2a3b4c5d6e7";
constexpr FStringLiteral TargetPath = "/Project/Цілі/Ціль.frt";
constexpr FStringLiteral TargetGuid = "8b2d3c4e5f6047b8b9d0e1f2a3b4c5d6";
constexpr FStringLiteral OtherPath = "/Project/Цілі/Інша.frt";
constexpr FStringLiteral OtherGuid = "6d4f5e7a8b9c4d1ea2b3c4d5e6f7a8b9";
constexpr FStringLiteral BarePath = "/Project/Модель/Bare.gltf";
constexpr FStringLiteral BareGuid = "5e3a6b7c8d9e4f12b3c4d5e6f7a8b9c0";

// Every label the models here have, for the test Model's "import-own <label>" lines.
constexpr FStringView Labels[] = {
	FlatMeshLabel, "material:A", "material:A2", "material:B", "material:C", DefaultMaterialLabel
};

// Materials A, B and C: mesh 0 draws C, mesh 1 draws A and nothing draws B, so Assimp imports [C, A], then its default
// (decision 10's order), and B is flagged NoBuild.
SGltfDesc MakeModel (FStringView NameOfA = "A")
{
	SGltfDesc desc;
	desc.Materials.resize(3u);
	desc.Materials[0].Name = FString(NameOfA);
	desc.Materials[1].Name = "B";
	desc.Materials[2].Name = "C";
	desc.Meshes.push_back({ MakeQuad(0.0f, 1.0f, 2) });
	desc.Meshes.push_back({ MakeQuad(2.0f, 1.0f, 0) });
	return desc;
}

FString RemapMeta (FStringView Label, FStringView Target)
{
	return FString::Format("SubAssets:\n  Remap:\n    \"{}\": {{ $asset: {} }}\n", Label, Target);
}

FString SubPath (FStringView Model, FStringView Label)
{
	return FString::Format("{}#{}", Model, Label);
}

std::vector<SAssetId64> Sorted (std::vector<SAssetId64> Ids)
{
	std::sort(Ids.begin(), Ids.end(), [] (SAssetId64 X, SAssetId64 Y) { return X.Value < Y.Value; });
	return Ids;
}

// What the catalog lists as Id's hard dependencies, sorted.
std::vector<SAssetId64> ClosureOf (const ICatalog& Catalog, SAssetId64 Id)
{
	std::vector<SAssetId64> ids;
	Catalog.ForEachHardDependency(Id, [&] (SAssetId64 Target, bool /*bRow*/) { ids.push_back(Target); });
	return Sorted(std::move(ids));
}


// The test types at the indices a glTF's records load as (EAssetTypeIndex::Texture, Model, Mesh, Material: a material
// document too); 0 and 1 load nothing.
struct SGltfTestTypes
{
	CTestAssetType Texture { CTestAssetType::EKind::Blob, "Test.TextureBlob" };
	CTestAssetType Model { CTestAssetType::EKind::Model, "Test.GltfModel" };
	CTestAssetType Mesh { CTestAssetType::EKind::Blob, "Test.MeshBlob" };
	CTestAssetType Material { CTestAssetType::EKind::Blob, "Test.MaterialBlob" };
	CAssetTypeRegistry Registry;

	SGltfTestTypes ()
	{
		for (const FStringView name : { FStringView("Test.Unknown"), FStringView("Test.Raw") })
		{
			SAssetTypeInfo none;
			none.Name = name;
			(void)Registry.Register(none);
		}
		for (const CTestAssetType* type : { &Texture, &Model, &Mesh, &Material })
		{
			(void)Registry.Register(type->GetInfoRef());
		}
	}

	[[nodiscard]] bool IsRegistered () const noexcept
	{
		return Registry.GetCount() == 6u && Registry.Get(EAssetTypeIndex::Texture).Runtime == &Texture
			&& Registry.Get(EAssetTypeIndex::Model).Runtime == &Model
			&& Registry.Get(EAssetTypeIndex::Mesh).Runtime == &Mesh
			&& Registry.Get(EAssetTypeIndex::Material).Runtime == &Material;
	}
};


const test::STestModel& ModelOf (HAsset Slot)
{
	return *static_cast<const test::STestModel*>(assets::detail::GetPayload(Slot));
}


class ModelClosure : public CModelProjectTest
{
protected:
	void WriteMaterialDocument (FStringView Relative, FStringView Guid, FStringView Body)
	{
		WriteContent(Relative, FString::Format("$type: frt.Material\n$version: 4\n{}", Body).View());
		WriteMeta(Relative, Guid);
	}

	// The model at Path built through a service of its own (ended after): its cooked import table.
	std::vector<SCookedImport> BuildImports (FStringView Path)
	{
		CBuildService& service = MakeService();
		const SAssetId64 model = IdOf(Path);
		FString failure;
		EXPECT_EQ(Build(service, model, &failure), EEnsureResult::Ready) << failure.CStr();
		const std::vector<std::vector<uint8>> values = ValuesOf(service, model);
		SCookedModel cooked;
		FString error;
		EXPECT_TRUE(values.size() == 1u && ReadCookedModel(values[0], cooked, error)) << error.CStr();
		EndServices();
		return cooked.Imports;
	}

	// The imports of the model whose GUID is Owner as the catalog's canonical ids: a zero GUID the model's own (§4.5), every
	// id through the alias index, as the manager resolves a Finalize's imports.
	static std::vector<SAssetId64> Resolve (
		const ICatalog& Catalog,
		FStringView Owner,
		std::span<const SCookedImport> Imports)
	{
		const SGuid owner = *SGuid::Parse(Owner);
		std::vector<SAssetId64> ids;
		for (const SCookedImport& import : Imports)
		{
			ids.push_back(Catalog.ResolveAlias(
				MakeAssetId64(SAssetId { import.Guid.IsValid() ? import.Guid : owner, import.SubId })));
		}
		return ids;
	}

	// The test Model's text for an import table (TestAssetTypes.h): its own sub-assets as "import-own <label>", another asset
	// as "hard <GUID>".
	static FString ModelText (std::span<const SCookedImport> Imports)
	{
		FString text("model");
		for (const SCookedImport& import : Imports)
		{
			if (import.Guid.IsValid())
			{
				EXPECT_EQ(import.SubId, 0u) << "the test Model's hard lines name whole assets";
				text.AppendFormat("\nhard {}", import.Guid.ToString());
				continue;
			}
			const FStringView* label = std::find_if(
				std::begin(Labels), std::end(Labels),
				[&] (FStringView Label) { return MakeSubId(Label) == import.SubId; });
			EXPECT_NE(label, std::end(Labels)) << import.SubId;
			text.AppendFormat("\nimport-own {}", label != std::end(Labels) ? *label : FStringView("?"));
		}
		return text;
	}

	// Chunks for the model's sub-assets that exist now and for the target document, each once (its label as its text).
	void PublishSubAssets (CStreamableTestWorld& World, std::vector<SAssetId64>& Published)
	{
		std::vector<FString> paths { FString(TargetPath) };
		for (const FStringView label : Labels)
		{
			paths.push_back(SubPath(ModelPath, label));
		}
		for (const FString& path : paths)
		{
			if (!Registry->Live().FindByPath(path).has_value())
			{
				continue;
			}
			const SAssetId64 id = IdOf(path);
			if (std::find(Published.begin(), Published.end(), id) == Published.end())
			{
				World.AddChunks(id, { path });
				Published.push_back(id);
			}
		}
	}

	// The ids the test Model's payload in Slot holds, sorted, and whether each was Ready when it finalized.
	static std::vector<SAssetId64> DepIdsOf (const CStreamableTestWorld& World, HAsset Slot)
	{
		std::vector<SAssetId64> ids;
		for (const HAsset dep : ModelOf(Slot).Deps)
		{
			ids.push_back(World.Table.GetId64(dep));
		}
		return Sorted(std::move(ids));
	}
};
}


// A label that another sub-asset of the file gave its id to (a chain of renames), and two that changed places: the model's
// closure and each use that it declares lead to the material that the source names, and are what its builder imports.
// Fails when: a use is looked for by its label alone, whose id the other material has.
TEST_F(ModelClosure, AModelPinsTheMaterialsWhoseLabelsHaveTakenEachOthersIds)
{
	// Mesh 0 draws C, mesh 1 draws B; what was A is called B now, and what was B is called C.
	SGltfDesc desc = MakeModel("B");
	desc.Materials[1].Name = "D";
	WriteGltf("Модель/Model.gltf", desc);
	const auto usesOf = [this] (SAssetId64 Model)
	{
		std::map<FString, SAssetId64> uses;   // by the field of the source that names the material
		const CRegistryView& view = Registry->Live();
		view.ForEachDependency(*view.Find(Model), EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
		{
			SAssetData to;
			if (Edge.FieldPath.StartsWith("materials.") && view.IsValid(Edge.To) && view.GetRecord(Edge.To, to))
			{
				uses.emplace(FString(Edge.FieldPath), to.Id64);
			}
		});
		return uses;
	};
	const SGuid guid = *SGuid::Parse(ModelGuid);
	const auto idOf = [&guid] (FStringView Label) { return MakeAssetId64(SAssetId { guid, MakeSubId(Label) }); };

	WriteMeta(
		"Модель/Model.gltf", ModelGuid,
		"SubAssets:\n  Renamed:\n    \"material:B\": \"material:A\"\n    \"material:C\": \"material:B\"\n");
	StartRegistry();
	const SAssetId64 model = IdOf(ModelPath);
	const CRegistryCatalog catalog(*Registry);
	const std::vector<SAssetId64> chain =
		Sorted({ idOf(FlatMeshLabel), idOf("material:A"), idOf("material:B"), idOf(DefaultMaterialLabel) });
	EXPECT_EQ(ClosureOf(catalog, model), chain);
	EXPECT_EQ(
		usesOf(model),
		(std::map<FString, SAssetId64> {
			{ FString("materials.0"), idOf("material:A") }, { FString("materials.2"), idOf("material:B") }
		}));
	EXPECT_EQ(Sorted(Resolve(catalog, ModelGuid, BuildImports(ModelPath))), chain) << "the closure is the import table";

	WriteMeta(
		"Модель/Model.gltf", ModelGuid,
		"SubAssets:\n  Renamed:\n    \"material:B\": \"material:C\"\n    \"material:C\": \"material:B\"\n");
	Rescan({ "/Project/Модель" });
	EXPECT_EQ(
		usesOf(model),
		(std::map<FString, SAssetId64> {
			{ FString("materials.0"), idOf("material:C") }, { FString("materials.2"), idOf("material:B") }
		}));
	const std::vector<SAssetId64> swapped =
		Sorted({ idOf(FlatMeshLabel), idOf("material:B"), idOf("material:C"), idOf(DefaultMaterialLabel) });
	EXPECT_EQ(ClosureOf(catalog, model), swapped);
	EXPECT_EQ(Sorted(Resolve(catalog, ModelGuid, BuildImports(ModelPath))), swapped);
}

// The closure over the dev catalog is the import table: the remapped C's target, never C or the NoBuild B; the renamed label's
// sub-entry by the id it keeps.
TEST_F(ModelClosure, TheDevCatalogsClosureOfAGltfModelIsItsModelBuildersImportTable)
{
	WriteGltf("Модель/Model.gltf", MakeModel());
	WriteMeta("Модель/Model.gltf", ModelGuid, RemapMeta("material:C", TargetGuid).View());
	SGltfDesc renamed;
	renamed.Materials.resize(1u);
	renamed.Materials[0].Name = "Body";
	renamed.Meshes.push_back({ MakeQuad(0.0f, 1.0f, 0) });
	renamed.BufferUri = "renamed.bin";
	WriteGltf("Модель/Renamed.gltf", renamed);
	WriteMeta("Модель/Renamed.gltf", RenamedGuid, "SubAssets:\n  Renamed:\n    \"material:Body\": \"material:Old\"\n");
	WriteMaterialDocument("Цілі/Ціль.frt", TargetGuid, "roughness: 0.25\n");
	StartRegistry();
	CRegistryCatalog catalog(*Registry);

	const SAssetId64 model = IdOf(ModelPath);
	const SAssetId64 mesh = IdOf(SubPath(ModelPath, FlatMeshLabel));
	const SAssetId64 a = IdOf(SubPath(ModelPath, "material:A"));
	const SAssetId64 b = IdOf(SubPath(ModelPath, "material:B"));
	const SAssetId64 c = IdOf(SubPath(ModelPath, "material:C"));
	const SAssetId64 fallback = IdOf(SubPath(ModelPath, DefaultMaterialLabel));
	const SAssetId64 target = IdOf(TargetPath);

	// The record's own edges: Hard | Declared from the record, resolved to the sub-entries; none to C (remapped) or B.
	{
		const CRegistryView& view = Registry->Live();
		const std::optional<SRecordId> record = view.Find(model);
		ASSERT_TRUE(record.has_value());
		std::vector<std::pair<FString, FString>> own;   // (target, field)
		bool bRemap = false;
		view.ForEachDependency(*record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
		{
			if (Edge.TargetPath.StartsWith(FString::Format("{}#", ModelPath).View()))
			{
				own.emplace_back(FString(Edge.TargetPath), FString(Edge.FieldPath));
				EXPECT_EQ(Edge.Flags, EDepFlags::Hard | EDepFlags::Declared) << FString(Edge.TargetPath).CStr();
				EXPECT_EQ(Edge.FromSub, 0u) << FString(Edge.TargetPath).CStr();
				EXPECT_EQ(Edge.To, view.FindByPath(Edge.TargetPath)) << FString(Edge.TargetPath).CStr();
			}
			bRemap = bRemap
				|| (Edge.FieldPath == FStringView("SubAssets.Remap.material:C")
					&& Edge.FromSub == MakeSubId("material:C") && Edge.TargetId.Guid == *SGuid::Parse(TargetGuid));
		});
		std::sort(own.begin(), own.end());
		std::vector<std::pair<FString, FString>> expected {
			{ SubPath(ModelPath, FlatMeshLabel), FString("meshes") },
			{ SubPath(ModelPath, "material:A"), FString("materials.0") },
			{ SubPath(ModelPath, DefaultMaterialLabel), FString("materials") }
		};
		std::sort(expected.begin(), expected.end());
		EXPECT_EQ(own, expected) << "the mesh, A and the default: C is remapped, B is NoBuild";
		EXPECT_TRUE(bRemap) << "C's own Remap edge names the target";
	}

	// The closure the manager walks, and the import table the Model builder writes.
	const std::vector<SAssetId64> closure = ClosureOf(catalog, model);
	EXPECT_EQ(closure, Sorted({ mesh, a, fallback, target }));
	EXPECT_EQ(std::count(closure.begin(), closure.end(), c), 0) << "the remapped material is not loaded with the model";
	EXPECT_EQ(std::count(closure.begin(), closure.end(), b), 0) << "nor one Assimp does not import";
	const std::vector<SCookedImport> imports = BuildImports(ModelPath);
	ASSERT_EQ(imports.size(), 4u) << "the mesh, the target in C's place, A, the default";
	EXPECT_EQ(Sorted(Resolve(catalog, ModelGuid, imports)), closure) << "the closure is the import table";

	// A label renamed in the meta: the edge names the label, the sub-entry keeps the old label's id, and the import
	// {zero GUID, SubId(new label)} reaches it through the alias index.
	const SAssetId64 renamedModel = IdOf(RenamedPath);
	const SAssetId64 body = IdOf(SubPath(RenamedPath, "material:Body"));
	EXPECT_EQ(body, MakeAssetId64(SAssetId { *SGuid::Parse(RenamedGuid), MakeSubId("material:Old") }));
	const std::vector<SAssetId64> renamedClosure = ClosureOf(catalog, renamedModel);
	EXPECT_EQ(
		renamedClosure,
		Sorted({ IdOf(SubPath(RenamedPath, FlatMeshLabel)), body, IdOf(SubPath(RenamedPath, DefaultMaterialLabel)) }));
	const std::vector<SCookedImport> renamedImports = BuildImports(RenamedPath);
	EXPECT_EQ(Sorted(Resolve(catalog, RenamedGuid, renamedImports)), renamedClosure);
}

// A request of the model alone pins its mesh and materials before its Finalize, as the manager pins any hard dependency.
TEST_F(ModelClosure, AManagerRequestOfAModelPinsItsMeshAndMaterialsBeforeItsFinalize)
{
	WriteGltf("Модель/Model.gltf", MakeModel());
	WriteMeta("Модель/Model.gltf", ModelGuid, RemapMeta("material:C", TargetGuid).View());
	WriteMaterialDocument("Цілі/Ціль.frt", TargetGuid, "roughness: 0.25\n");
	StartRegistry();
	const std::vector<SCookedImport> imports = BuildImports(ModelPath);
	CRegistryCatalog catalog(*Registry);
	SGltfTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	SStreamableWorldDesc desc;
	desc.Catalog = &catalog;
	desc.AssetTypes = &types.Registry;
	desc.Name = "ModelClosure";
	CStreamableTestWorld world(desc);
	const SAssetId64 model = IdOf(ModelPath);
	world.AddChunks(model, { ModelText(imports) });
	std::vector<SAssetId64> published;
	PublishSubAssets(world, published);
	const std::vector<SAssetId64> expected = Sorted(Resolve(catalog, ModelGuid, imports));
	EXPECT_EQ(ClosureOf(catalog, model), expected) << "the catalog lists the import table (the first case)";

	CStreamableHandle handle = world.Get().Request(std::span<const SAssetId64>(&model, 1u), ELoadPriority::High);
	ASSERT_TRUE(handle.WaitUntilComplete(10.0));
	EXPECT_FALSE(handle.HasFailures());
	const HAsset slot = handle.GetSlot(0u);
	ASSERT_EQ(world.StateOf(slot), EAssetState::Ready);
	EXPECT_EQ(types.Model.Finalizes, 1u);
	EXPECT_TRUE(ModelOf(slot).bDepsSettled) << "every import named a settled slot when the model finalized";
	EXPECT_EQ(DepIdsOf(world, slot), expected) << "its mesh, its materials and the remapped label's target";
	for (const HAsset dep : ModelOf(slot).Deps)
	{
		EXPECT_EQ(world.StateOf(dep), EAssetState::Ready);
		EXPECT_GE(world.CountOf(dep, ESlotCount::Private), 1u) << "the model holds what it imports (§8.7)";
	}
	EXPECT_EQ(types.Mesh.Finalizes, 1u);
	EXPECT_EQ(types.Material.Finalizes, 3u) << "A, the default and the target document";
	EXPECT_FALSE(world.Table.Find(IdOf(SubPath(ModelPath, "material:C"))).IsValid())
		<< "the remapped material is never loaded";
	EXPECT_FALSE(world.Table.Find(IdOf(SubPath(ModelPath, "material:B"))).IsValid())
		<< "nor the one Assimp does not import";

	handle.Release();
	world.ShutDown();
	EXPECT_EQ(world.LeakedSlots, 0u);
}

// Decision 37's feed: a Remap added in the meta, then a material renamed in the source, each reloads the model with the
// closure the catalog lists now pinned.
TEST_F(ModelClosure, ARemapOrARenameOfAModelsMaterialReloadsTheModelWithItsNewClosurePinned)
{
	WriteGltf("Модель/Model.gltf", MakeModel());
	WriteMeta("Модель/Model.gltf", ModelGuid);
	WriteMaterialDocument("Цілі/Ціль.frt", TargetGuid, "roughness: 0.25\n");
	StartRegistry();
	CRegistryCatalog catalog(*Registry);
	SGltfTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	SStreamableWorldDesc desc;
	desc.Catalog = &catalog;
	desc.AssetTypes = &types.Registry;
	desc.Name = "ModelClosureReload";
	CStreamableTestWorld world(desc);
	const SAssetId64 model = IdOf(ModelPath);
	const SAssetId64 mesh = IdOf(SubPath(ModelPath, FlatMeshLabel));
	const SAssetId64 a = IdOf(SubPath(ModelPath, "material:A"));
	const SAssetId64 c = IdOf(SubPath(ModelPath, "material:C"));
	const SAssetId64 fallback = IdOf(SubPath(ModelPath, DefaultMaterialLabel));
	const SAssetId64 target = IdOf(TargetPath);
	std::vector<SAssetId64> published;
	world.AddChunks(model, { ModelText(BuildImports(ModelPath)) });
	PublishSubAssets(world, published);

	CStreamableHandle handle = world.Get().Request(std::span<const SAssetId64>(&model, 1u), ELoadPriority::High);
	ASSERT_TRUE(handle.WaitUntilComplete(10.0));
	const HAsset slot = handle.GetSlot(0u);
	ASSERT_EQ(world.StateOf(slot), EAssetState::Ready);
	EXPECT_EQ(ClosureOf(catalog, model), Sorted({ mesh, c, a, fallback }));
	EXPECT_EQ(DepIdsOf(world, slot), Sorted({ mesh, c, a, fallback }));
	EXPECT_TRUE(ModelOf(slot).bDepsSettled);
	const auto reloadsTo = [&] (uint32 Version)
	{
		return test::WaitUntil([&]
		{
			world.Pump();
			return assets::detail::GetContentVersion(slot) >= Version;
		}, std::chrono::seconds(10));
	};

	// C remapped to the document: the record analyzes again, the closure names the target in C's place, and the model
	// (listed: its edges changed) reloads with the target pinned.
	WriteMeta("Модель/Model.gltf", ModelGuid, RemapMeta("material:C", TargetGuid).View());
	Rescan({ "/Project/Модель" });
	EXPECT_EQ(ClosureOf(catalog, model), Sorted({ mesh, target, a, fallback }));
	world.SetChunks(model, { ModelText(BuildImports(ModelPath)) });
	world.Republish(model);
	ASSERT_TRUE(reloadsTo(2u)) << "the Remap reloads the model";
	EXPECT_EQ(world.StateOf(slot), EAssetState::Ready);
	EXPECT_EQ(DepIdsOf(world, slot), Sorted({ mesh, target, a, fallback }));
	EXPECT_TRUE(ModelOf(slot).bDepsSettled) << "the target was pinned before the reload's Finalize";

	// A renamed A2 in the source (no SubAssets.Renamed): a new sub-entry with a new id, which the closure and the reload
	// take in A's place.
	WriteGltf("Модель/Model.gltf", MakeModel("A2"));
	Rescan({ "/Project/Модель" });
	ASSERT_TRUE(Registry->Live().FindByPath(SubPath(ModelPath, "material:A2")).has_value());
	const SAssetId64 a2 = IdOf(SubPath(ModelPath, "material:A2"));
	EXPECT_NE(a2, a);
	EXPECT_EQ(ClosureOf(catalog, model), Sorted({ mesh, target, a2, fallback }));
	PublishSubAssets(world, published);
	world.SetChunks(model, { ModelText(BuildImports(ModelPath)) });
	world.Republish(model);
	ASSERT_TRUE(reloadsTo(3u)) << "the rename reloads the model";
	EXPECT_EQ(DepIdsOf(world, slot), Sorted({ mesh, target, a2, fallback }));
	EXPECT_TRUE(ModelOf(slot).bDepsSettled) << "the renamed material was pinned before the reload's Finalize";

	handle.Release();
	world.ShutDown();
	EXPECT_EQ(world.LeakedSlots, 0u);
}

// A Remap of the mesh or of the NoBuild B changes no import (the Model builder remaps its materials alone, decision 16), so
// it changes no closure: a request of the model alone still pins its mesh, and the target named for them is never loaded. A
// glTF without materials imports its mesh and the default Assimp appends, which is its closure too.
TEST_F(ModelClosure, ARemapOfItsMeshOrOfAMaterialAssimpDoesNotImportLeavesTheClosureItsImportTable)
{
	WriteGltf("Модель/Model.gltf", MakeModel());
	WriteMeta(
		"Модель/Model.gltf", ModelGuid,
		FString::Format(
			"SubAssets:\n  Remap:\n    \"mesh:#flat\": {{ $asset: {} }}\n    \"material:B\": {{ $asset: {} }}\n",
			OtherGuid, OtherGuid).View());
	SGltfDesc bare;
	bare.Meshes.push_back({ MakeQuad(0.0f, 1.0f, -1) });
	bare.BufferUri = "bare.bin";
	WriteGltf("Модель/Bare.gltf", bare);
	WriteMeta("Модель/Bare.gltf", BareGuid);
	WriteMaterialDocument("Цілі/Інша.frt", OtherGuid, "roughness: 0.5\n");
	StartRegistry();
	CRegistryCatalog catalog(*Registry);

	const SAssetId64 model = IdOf(ModelPath);
	const SAssetId64 mesh = IdOf(SubPath(ModelPath, FlatMeshLabel));
	const SAssetId64 a = IdOf(SubPath(ModelPath, "material:A"));
	const SAssetId64 c = IdOf(SubPath(ModelPath, "material:C"));
	const SAssetId64 fallback = IdOf(SubPath(ModelPath, DefaultMaterialLabel));
	const SAssetId64 other = IdOf(OtherPath);
	const std::vector<SAssetId64> closure = ClosureOf(catalog, model);
	EXPECT_EQ(closure, Sorted({ mesh, c, a, fallback }))
		<< "its mesh and the three materials it imports; never the Remaps' target";
	const std::vector<SCookedImport> imports = BuildImports(ModelPath);
	ASSERT_EQ(imports.size(), 4u) << "the mesh, C, A, the default: neither Remap is applied";
	EXPECT_EQ(Sorted(Resolve(catalog, ModelGuid, imports)), closure) << "the closure is the import table";

	const SAssetId64 bareModel = IdOf(BarePath);
	const std::vector<SAssetId64> bareClosure = ClosureOf(catalog, bareModel);
	EXPECT_EQ(
		bareClosure, Sorted({ IdOf(SubPath(BarePath, FlatMeshLabel)), IdOf(SubPath(BarePath, DefaultMaterialLabel)) }));
	EXPECT_EQ(Sorted(Resolve(catalog, BareGuid, BuildImports(BarePath))), bareClosure)
		<< "the mesh and Assimp's default";

	// The model requested alone: its mesh and materials pinned before its Finalize, the target never loaded.
	SGltfTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	SStreamableWorldDesc desc;
	desc.Catalog = &catalog;
	desc.AssetTypes = &types.Registry;
	desc.Name = "ModelClosureRemapKinds";
	CStreamableTestWorld world(desc);
	world.AddChunks(model, { ModelText(imports) });
	std::vector<SAssetId64> published;
	PublishSubAssets(world, published);
	world.AddChunks(other, { FString(OtherPath) });
	CStreamableHandle handle = world.Get().Request(std::span<const SAssetId64>(&model, 1u), ELoadPriority::High);
	ASSERT_TRUE(handle.WaitUntilComplete(10.0));
	EXPECT_FALSE(handle.HasFailures());
	const HAsset slot = handle.GetSlot(0u);
	ASSERT_EQ(world.StateOf(slot), EAssetState::Ready);
	EXPECT_TRUE(ModelOf(slot).bDepsSettled) << "every import named a pinned slot when the model finalized";
	EXPECT_EQ(DepIdsOf(world, slot), closure);
	EXPECT_EQ(types.Mesh.Finalizes, 1u);
	EXPECT_FALSE(world.Table.Find(other).IsValid()) << "nothing imports the Remaps' target";

	handle.Release();
	world.ShutDown();
	EXPECT_EQ(world.LeakedSlots, 0u);
}
