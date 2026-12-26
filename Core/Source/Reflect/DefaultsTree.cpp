#include "Reflect/DefaultsTree.h"

#include <algorithm>
#include <vector>

#include "Reflect/CookedWriter.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"


// The defaults tree (DefaultsTree.h). A source of the DataAsset and DataTable builders: no state of its own.
namespace frt::reflect::detail
{
namespace
{
// The references a default value holds, numbered in first-seen order (the image's numbering; none since M6 decision 7).
struct SDefaultImports
{
	std::vector<uint64> Ids;

	static uint32 ImportIndex (void* User, assets::SAssetId64 Target, assets::EDepFlags /*Flags*/)
	{
		std::vector<uint64>& ids = static_cast<SDefaultImports*>(User)->Ids;
		const auto found = std::find(ids.begin(), ids.end(), Target.Value);
		if (found != ids.end())
		{
			return static_cast<uint32>(found - ids.begin());
		}
		ids.push_back(Target.Value);
		return static_cast<uint32>(ids.size() - 1u);
	}
};


struct SNoImports final : SCookSink
{
	virtual uint32 ImportIndex (assets::SAssetId64 /*Target*/, assets::EDepFlags /*Flags*/) override
	{
		return cooked::NullImportIndex;
	}
};
}


std::unique_ptr<CDataTree> MakeDefaultsTree (
	CTypeRegistry& Registry,
	TypeId Type,
	const void* Instance,
	std::span<const uint8> CookImage,
	FString& OutError)
{
	// Both variants are compared: Cook strips EditorOnly fields (CookImage is Cook's), so a field only the Dev variant
	// writes is checked by Dev alone.
	SWalkOptions treeOptions;
	treeOptions.Registry = &Registry;
	SWalkReport treeReport;
	auto tree = std::make_unique<CDataTree>();
	const bool bWritten = WriteDefaultValueTree(Type, Instance, *tree, treeOptions, &treeReport);
	std::vector<uint8> devImage;
	SDefaultImports devImports;
	const bool bDevImage = cooked::WriteValue(
		Registry, Type, Instance, cooked::EVariant::Dev,
		cooked::SReferenceSink { &devImports, &SDefaultImports::ImportIndex }, devImage);
	SNoImports noImports;
	SWalkReport cookReport;
	std::vector<uint8> fromTree;
	const auto cooksTo = [&] (cooked::EVariant Variant, std::span<const uint8> Expected)
	{
		fromTree.clear();
		cookReport = {};
		return WriteCookedFromDefaults(
			Type, tree->GetRoot(), {}, noImports, fromTree, Variant, treeOptions, &cookReport)
			&& std::ranges::equal(fromTree, Expected);
	};
	const bool bCook = bWritten && !tree->IsEmpty() && cooksTo(cooked::EVariant::Cook, CookImage);
	const bool bDev = bCook && bDevImage && cooksTo(cooked::EVariant::Dev, devImage);
	if (bDev)
	{
		return tree;
	}
	// The report of the step that failed: the tree's write, a cook, or none when the Dev write itself failed.
	const SWalkReport& report = !bWritten ? treeReport : cookReport;
	const SDiagnostic* first =
		report.Diagnostics.empty() || (bCook && !bDevImage) ? nullptr : &report.Diagnostics.front();
	OutError = FString::Format(
		"its C++ default value has no faithful text form{} ({}{}{}): the defaults tree workers cook from "
		"would differ from the instance (M6 decision 15)",
		bCook ? FStringView(" in the dev variant, which keeps EditorOnly fields") : FStringView(),
		first != nullptr ? first->FieldPath.View() : FStringView(),
		first != nullptr && !first->FieldPath.IsEmpty() ? FStringView(": ") : FStringView(),
		first != nullptr ? first->Message.View()
			: bCook && !bDevImage ? FStringView("its default value cannot be written in the dev variant")
			: FStringView(
				"its text cooks to other bytes, as a null reference in an engaged optional or a string-map entry does: "
				"written ~, read as absent"));
	return nullptr;
}
}
