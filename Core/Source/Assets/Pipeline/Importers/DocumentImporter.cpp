#include "Assets/Pipeline/Importers/DocumentImporter.h"

#include <memory>
#include <utility>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Gather.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/ImporterUtils.h"
#include "Assets/Pipeline/TreeCache.h"
#include "Assets/Registry/TypeNames.h"
#include "Input/InputBindingText.h"
#include "Platform/Timestamp.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeEdit.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/DocumentHeader.h"
#include "Reflect/TypeRegistry.h"
#include "Reflect/Upgrade.h"


namespace frt::assets
{
namespace
{
using reflect::CTypeRegistry;
using reflect::ETypeRole;
using reflect::STypeInfo;
using reflect::TypeId;

[[nodiscard]] FStringView DescribeRole (ETypeRole Role) noexcept
{
	switch (Role)
	{
	case ETypeRole::TableRow: return "a row type (the rows of a frt.DataTable)";
	case ETypeRole::ImporterSettings: return "an importer's settings type";
	case ETypeRole::Component: return "a component type";
	default: return "a nested struct type";
	}
}

// Milliseconds since Start, and Start moved to now.
double Lap (uint64& Start) noexcept
{
	const uint64 now = platform::ReadTimestamp();
	const double milliseconds = platform::TimestampToSeconds(now - Start) * 1000.0;
	Start = now;
	return milliseconds;
}

[[nodiscard]] FStringView GetRootText (const reflect::CDataTree& Tree, FStringView Key) noexcept
{
	const reflect::HDataNode node = Tree.GetRoot().FindChild(Key);
	return node.IsScalar() && !node.IsNull() ? node.GetText() : FStringView();
}

/**
 * The binding texts of an input map's document (Input/InputBindingText.h), each a DATA007 at its own line: an error for one
 * that is no binding, a warning for the options that count for nothing. Core's types declare no validators of their own
 * (TypeRegistry.cpp), so the check is the importer's, over the tree, where the lines still are.
 */
void CheckInputBindings (const reflect::CDataTree& Tree, const SAnalyzeInput& In, SAnalyzeResult& Out)
{
	const reflect::HDataNode actions = Tree.GetRoot().FindChild("Actions");
	if (actions.IsSequence())
	{
		// The gatherer walks a keyed array written so, but the cook takes only a map by its key (CookArray, TreeWalkers.cpp).
		SDiagnostic diagnostic = importers::MakeFileDiagnostic(In, ESeverity::Error, FString("expected a map keyed by Name, found a sequence"), Data009);
		diagnostic.FieldPath = "Actions";
		diagnostic.Line = actions.GetLine();
		diagnostic.Column = actions.GetColumn();
		Out.Diagnostics.push_back(std::move(diagnostic));
		return;
	}
	if (!actions.IsMap())
	{
		return;   // none, or something the gatherer reports
	}
	for (uint32 i = 0u; i < actions.GetCount(); ++i)
	{
		const reflect::HDataNode bindings = actions.GetValue(i).FindChild("Bindings");
		if (!bindings.IsSequence())
		{
			continue;
		}
		const FStringView owner = actions.GetKey(i);
		for (uint32 b = 0u; b < bindings.GetCount(); ++b)
		{
			const reflect::HDataNode node = bindings.GetValue(b);
			if (!node.IsScalar() && !node.IsNull())
			{
				continue;   // a map or a list: the gatherer reports it
			}
			// An entry without a value has no text, and the cook writes it as an empty one.
			const FStringView text = node.IsNull() ? FStringView() : node.GetText();
			const auto report = [&] (ESeverity Severity, FStringView What)
			{
				SDiagnostic diagnostic = importers::MakeFileDiagnostic(In, Severity, FString::Format("the binding '{}': {}", text, What), Data007);
				diagnostic.FieldPath = FString::Format("Actions.{}.Bindings.{}", owner, b);
				diagnostic.Line = node.GetLine();
				diagnostic.Column = node.GetColumn();
				Out.Diagnostics.push_back(std::move(diagnostic));
			};
			input::SInputBinding binding;
			input::SInputBindingIssues issues;
			if (!input::ParseInputBinding(text, binding, &issues))
			{
				report(ESeverity::Error, issues.Error);
			}
			if (!issues.Ignored.empty())
			{
				// In one: validate shows one problem of a code at a field.
				FString ignored;
				for (const FString& option : issues.Ignored)
				{
					ignored += ignored.IsEmpty() ? FStringView() : FStringView("; ");
					ignored += option;
				}
				report(ESeverity::Warning, ignored);
			}
		}
	}
}

/**
 * `.frt` documents (DocumentImporter.h). Settings: none (§6.2: a document's meta holds identity and asset-level fields,
 * never settings).
 */
class CDocumentImporter final : public IAssetImporter
{
public:
	const SImporterDesc& GetInfo () const noexcept override
	{
		static const SImporterDesc* const desc = FindImporter("Document");
		return *desc;
	}

	bool Analyze (const SAnalyzeInput& In, const SResolvedSettings& /*Settings*/, SAnalyzeResult& Out) const override
	{
		static const SAnalyzeContext noContext;
		const SAnalyzeContext& context = In.Context != nullptr ? *In.Context : noContext;
		SDocumentTimings scratch;
		SDocumentTimings& timings = context.Timings != nullptr ? *context.Timings : scratch;
		++timings.Analyzed;
		uint64 clock = platform::ReadTimestamp();

		std::optional<std::vector<uint8>> bytes = importers::ReadWholeFileHashed(In, Out, MaxDocumentBytes);
		timings.ReadHash += Lap(clock);
		if (!bytes.has_value())
		{
			return false;
		}

		// Routing from the header alone (decision 3): a document the Types filter excludes is never parsed.
		const FStringView raw(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size()));
		const reflect::SDocumentHeader header = reflect::ScanDocumentHeader(raw);
		std::optional<SDocumentRoute> route;
		if (header.bTypeFirst && header.bComplete)
		{
			route = RouteDocument(header.Type, header.RowType);
		}
		timings.Header += Lap(clock);
		bool bRouteReported = false;
		if (route.has_value() && route->Type != reflect::InvalidTypeId)
		{
			SetTypes(*route, In, Out);
			if (!context.Includes(route->Type))
			{
				return true;   // TypeExcluded (the registry flags it): registered, never parsed
			}
		}
		if (route.has_value() && route->Type == reflect::core_types::Get().DataTable && header.RowType.IsEmpty())
		{
			// A table whose header holds no $rowType: the header ends at the first field, so a $rowType written after one
			// is not seen there (DocumentHeader.h). The full parse confirms the missing fact before TYPE001 is reported.
			route.reset();
		}
		if (route.has_value() && !route->IsRouted())
		{
			// The header's verdict stands whatever the body holds (the parse below only finds its edges).
			ReportRoute(*route, nullptr, In, Out);
			MarkUnrouted(*route, Out);
			bRouteReported = true;
		}

		reflect::CDataTree tree;
		bool bCached = false;
		if (context.TreeCache != nullptr && Out.ContentHash.has_value())
		{
			bCached = context.TreeCache->TryGet(*Out.ContentHash, tree);
			timings.CacheGet += Lap(clock);
		}
		if (bCached)
		{
			++timings.CacheHits;
		}
		else
		{
			std::optional<FString> text = importers::DecodeSourceText(std::move(*bytes), In, Out);
			if (!text.has_value())
			{
				return false;
			}
			SDiagnostic error;
			const bool bParsed = reflect::ParseYaml(text->View(), tree, &error);
			++timings.Parsed;
			timings.Parse += Lap(clock);
			if (!bParsed)
			{
				SDiagnostic diagnostic = importers::MakeFileDiagnostic(In, ESeverity::Error, FString::Format("not a YAML document: {}", error.Message));
				diagnostic.Line = error.Line;
				diagnostic.Column = error.Column;
				Out.Diagnostics.push_back(std::move(diagnostic));
				return false;
			}
			if (context.TreeCache != nullptr && Out.ContentHash.has_value())
			{
				(void)context.TreeCache->Put(*Out.ContentHash, tree);
				timings.CachePut += Lap(clock);
			}
		}
		if (!tree.GetRoot().IsMap())
		{
			Out.Diagnostics.push_back(importers::MakeFileDiagnostic(In, ESeverity::Error, "a .frt document is a map whose first key is $type", Type001));
			return false;
		}

		if (!route.has_value())
		{
			route = RouteDocument(GetRootText(tree, "$type"), GetRootText(tree, "$rowType"));
			if (route->Type != reflect::InvalidTypeId)
			{
				SetTypes(*route, In, Out);
				if (!context.Includes(route->Type))
				{
					return true;
				}
			}
		}
		if (!route->IsRouted())
		{
			if (!bRouteReported)
			{
				ReportRoute(*route, &tree, In, Out);
				MarkUnrouted(*route, Out);
			}
			GatherSchemaFree(tree, In, Out);
			return true;
		}

		bool bRedirect = route->bThroughRedirect;
		reflect::SUpgradeOptions upgrade;
		upgrade.Subject = In.FileMountPath;
		if (reflect::NeedsUpgraders(route->Type, tree.GetRoot(), upgrade))
		{
			reflect::CDataTreeEdit edit(tree);
			reflect::SUpgradeResult result = reflect::RunUpgraders(route->Type, edit, upgrade);
			for (SDiagnostic& diagnostic : result.Diagnostics)
			{
				diagnostic.Subject = In.FileMountPath;
				diagnostic.File = In.SourceFile;
				Out.Diagnostics.push_back(std::move(diagnostic));
			}
			bRedirect = bRedirect || result.bThroughRedirect || result.bUpgraded;
			reflect::CDataTree upgraded;
			SDiagnostic error;
			if (edit.Finish(upgraded, &error))
			{
				tree = std::move(upgraded);
			}
			else
			{
				Out.Diagnostics.push_back(importers::MakeFileDiagnostic(In, ESeverity::Error,
					FString::Format("the upgraded document could not be finished: {}", error.Message)));
			}
		}
		timings.Upgrade += Lap(clock);

		GatherFromTree(route->Type, route->RowType, tree, In, Out);
		if (route->Type == reflect::core_types::Get().InputActionMap)
		{
			CheckInputBindings(tree, In, Out);
		}
		timings.Gather += Lap(clock);
		Out.bThroughRedirect = Out.bThroughRedirect || bRedirect;
		if (Out.bComputedTagsDeferred)
		{
			Out.DeferredRowType = route->RowType;
			Out.DeferredTree = std::make_shared<const reflect::CDataTree>(std::move(tree));
		}
		return true;
	}

	// The routed asset type's builder (M7 decision 21): DataAsset for every data asset kind (IsDataAssetKind), else the
	// DocumentBuilder of the asset type that names the document's type. A document no asset type took (TYPE001's) has none.
	void GetBuilds (const SAnalyzeResult& Analysis, std::vector<SBuildRequest>& Out) const override
	{
		if (IsDataAssetKind(Analysis.AssetType))
		{
			Out.push_back(SBuildRequest { DataAssetBuilderName, 0u });
			return;
		}
		const SAssetTypeEntry& entry = CAssetTypeRegistry::Get().Get(Analysis.AssetType);   // frt.Unknown's for Invalid
		if (!entry.DocumentType.IsEmpty())
		{
			Out.push_back(SBuildRequest { entry.DocumentBuilder, 0u });
		}
	}

private:
	// The record's types, and whether it is Primary (§10.2: a meta::Primary data asset, or a document of a primary asset
	// type, a table), as soon as the route is known (the header, else the parse): before the Types filter and whatever the
	// body holds, as the CSV importer does, so that a table with a mid-edit typo or a Types-excluded one keeps its
	// `DataTable:<stem>` in the Alias:Name index (FindPrimary, NAME001) like an equal CSV.
	static void SetTypes (const SDocumentRoute& Route, const SAnalyzeInput& In, SAnalyzeResult& Out)
	{
		Out.Type = Route.Type;
		Out.AssetType = Route.AssetType;
		const STypeInfo* type = CTypeRegistry::Get().Get(Route.Type);
		if ((type != nullptr && !type->PrimaryAlias.IsEmpty()) || CAssetTypeRegistry::Get().Get(Route.AssetType).Role == EAssetRole::Primary)
		{
			Out.Flags |= ERecordFlags::Primary;
			Out.PrimaryName = FString(GetAssetStem(GetMountPathLeaf(In.FileMountPath)));
		}
	}

	// Schemaless; StaleTags too only where a module registering a name may route the document later (a `$type` or a table's
	// `$rowType` that names no registered type), so the next scan of its folder analyzes it again and validate without the
	// module counts it as waiting (Validation.cpp). A missing `$type` or `$rowType` and a wrong role stay wrong whatever
	// loads: TYPE001 errors, never waiting (as the CSV importer flags them).
	static void MarkUnrouted (const SDocumentRoute& Route, SAnalyzeResult& Out)
	{
		Out.Flags |= ERecordFlags::Schemaless;
		if (Route.bUnknownName)
		{
			Out.Flags |= ERecordFlags::StaleTags;
		}
	}

	// TYPE001 about Route's ProblemField, at its value in Tree (null: the header's verdict, before any parse).
	static void ReportRoute (const SDocumentRoute& Route, const reflect::CDataTree* Tree, const SAnalyzeInput& In, SAnalyzeResult& Out)
	{
		SDiagnostic diagnostic = importers::MakeFileDiagnostic(In, ESeverity::Error, FString::Format("{}: the data is preserved", Route.Problem), Type001);
		diagnostic.FieldPath = FString(Route.ProblemField);
		const reflect::HDataNode root = Tree != nullptr ? Tree->GetRoot() : reflect::HDataNode();
		if (const std::optional<uint32> index = root.IsMap() ? root.FindKeyIndex(Route.ProblemField) : std::nullopt; index.has_value())
		{
			const reflect::SDataChild child = root.GetChild(*index);
			diagnostic.Line = child.Value.GetLine();
			diagnostic.Column = child.Value.GetColumn();
		}
		Out.Diagnostics.push_back(std::move(diagnostic));
	}
};
}


SDocumentRoute RouteDocument (FStringView TypeName, FStringView RowTypeName)
{
	SDocumentRoute route;
	if (TypeName.IsEmpty())
	{
		route.Problem = FString("the document has no $type");
		return route;
	}
	bool bRedirect = false;
	const STypeInfo* type = FindBoundType(TypeName, &bRedirect);
	if (type == nullptr)
	{
		route.bUnknownName = true;
		route.Problem = FString::Format("$type names no registered type '{}' (the game module not built or loaded, the type removed or renamed, a typo)", TypeName);
		return route;
	}
	route.bThroughRedirect = bRedirect;
	const std::optional<EAssetTypeIndex> document = CAssetTypeRegistry::Get().FindByDocumentType(type->Id);
	if (document.has_value())
	{
		route.AssetType = *document;
	}
	else if (type->Role == ETypeRole::DataAsset && type->Kind == reflect::EKind::Struct)
	{
		route.AssetType = EAssetTypeIndex::DataAsset;
	}
	else
	{
		route.Problem = FString::Format("{} is {}, not a data asset: no document can be one", type->Name, DescribeRole(type->Role));
		return route;
	}
	route.Type = type->Id;
	if (type->Id != reflect::core_types::Get().DataTable)
	{
		return route;
	}

	route.ProblemField = "$rowType";
	if (RowTypeName.IsEmpty())
	{
		route.Problem = FString("the table has no $rowType: its rows are gathered without their type");
		return route;
	}
	bool bRowRedirect = false;
	const STypeInfo* row = FindBoundType(RowTypeName, &bRowRedirect);
	if (row == nullptr)
	{
		route.bUnknownName = true;
		route.Problem = FString::Format("$rowType names no registered type '{}' (the game module not built or loaded, the type removed or renamed, a typo)",
			RowTypeName);
		return route;
	}
	if (row->Role != ETypeRole::TableRow || row->Kind != reflect::EKind::Struct)
	{
		route.Problem = FString::Format("$rowType: {} is no row type (role TableRow)", row->Name);
		return route;
	}
	route.RowType = row->Id;
	route.bThroughRedirect = route.bThroughRedirect || bRowRedirect;
	route.ProblemField = "$type";
	return route;
}

namespace importers
{
const IAssetImporter& GetDocumentImporter () noexcept
{
	static const CDocumentImporter importer;
	return importer;
}
}
}
