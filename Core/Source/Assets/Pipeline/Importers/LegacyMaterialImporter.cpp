#include "Assets/Pipeline/Importers/ImporterUtils.h"

#include <memory>
#include <utility>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/MaterialBuilder.h"
#include "Assets/Pipeline/Gather.h"
#include "Assets/Pipeline/Importers/LegacyMaterialTree.h"
#include "Assets/Pipeline/Importers/LegacyTextReader.h"
#include "Assets/TextAssetIO.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeEdit.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/TypeRegistry.h"
#include "Reflect/Upgrade.h"


namespace frt::assets::importers
{
namespace
{
/**
 * One legacy texture reference (§4.4 "Legacy path references"): a path relative to the material's folder
 * (SMaterial::ResolveTexturePath), which ConvertLegacyMaterialTree returns instead of writing it into the tree. It becomes
 * a Build | Path edge - resolved at commit through the registry's path index, Unresolved only while no record matches -
 * flags the record LegacyReferences, and adds a REF007 notice until `migrate material-refs` converts it. A reference the
 * runtime would read as a machine path (a drive, a rooted path, a '..' above the mount: no mount path) is no edge, only a
 * warning - but it is a legacy path reference all the same, the one most in need of migrating, so it flags the record
 * LegacyReferences too (`is:legacy-ref`). Both point at the value in the file.
 */
void AddLegacyReference (const SAnalyzeInput& In, const SLegacyTextureRef& Reference, SAnalyzeResult& Out)
{
	const auto report = [&] (ESeverity Severity, FString Message, uint32 Code)
	{
		SDiagnostic diagnostic = MakeFileDiagnostic(In, Severity, std::move(Message), Code);
		diagnostic.Line = Reference.Line;
		diagnostic.Column = Reference.Column;
		diagnostic.FieldPath = Reference.FieldPath;
		Out.Diagnostics.push_back(std::move(diagnostic));
	};
	Out.Flags |= ERecordFlags::LegacyReferences;
	if (Reference.MountPath.IsEmpty())
	{
		EReferenceProblem problem = EReferenceProblem::None;
		(void)ResolveRelativeReference(In.FileMountPath, Reference.Text.View(), &problem);
		report(ESeverity::Warning, FString::Format("the texture '{}' in {} is not recorded: {}", Reference.Text, Reference.FieldPath,
			DescribeReferenceProblem(problem)), 0u);
		return;
	}
	report(ESeverity::Info, FString::Format("legacy path reference '{}' in {} (resolves to {}); `FRT.bat assets migrate material-refs` will convert it",
		Reference.Text, Reference.FieldPath, Reference.MountPath), Ref007);
	SEdgeDecl& edge = Out.Edges.emplace_back();
	edge.TargetPath = Reference.MountPath;
	edge.Flags = EDepFlags::Build | EDepFlags::Path;
	edge.FieldPath = Reference.FieldPath;
}

/**
 * Material.Legacy (§14.1; M7 decision 15): the legacy `.frtmat.yml` material, read as the runtime dispatches it - by its
 * version (text::GetTextAssetVersionFromText: the first key decides) - and analyzed as the frt.Material document it
 * becomes. Versions 2 and 3, and decision 16's v4 body under a legacy header, are YAML (ParseYaml); version 1 is
 * `key = value` lines (not YAML), read as CMaterialLegacyTextSerializer reads them into a CDataTree
 * (ReadKeyValueTree). ConvertLegacyMaterialTree (no resolver) turns the tree into the v4 tree and returns the legacy
 * texture paths; the type's upgraders (none) and GatherFromTree then run over it as over a `.frt` document - tags, Soft
 * edges for the `$asset` maps of a v4 body, TYPE003 for keys no field has - beside today's Build | Path edges and REF007
 * notices for the legacy paths. The record's asset type and reflected type are frt.Material. A YAML file that yaml-cpp
 * reads but FRT's subset refuses (a duplicate key, an alias) keeps its record with a warning: the runtime still loads it.
 * A file the conversion refuses (a malformed colour, a texture that is no string) keeps its record with the error.
 * Its builds: the Material builder (decision 21), until C7d reduces this importer to Analyze.
 */
class CLegacyMaterialImporter final : public IAssetImporter
{
public:
	const SImporterDesc& GetInfo () const noexcept override
	{
		static const SImporterDesc* const desc = FindImporter("Material.Legacy");
		return *desc;
	}

	bool Analyze (const SAnalyzeInput& In, const SResolvedSettings& /*Settings*/, SAnalyzeResult& Out) const override
	{
		std::optional<std::vector<uint8>> bytes = ReadWholeFileHashed(In, Out, MaxSourceTextBytes);
		if (!bytes)
		{
			return false;
		}
		const std::optional<FString> text = DecodeSourceText(std::move(*bytes), In, Out);
		if (!text)
		{
			return false;
		}

		const int32 version = text::GetTextAssetVersionFromText(*text);
		reflect::CDataTree legacy;
		if (version >= 2 && version <= 4)
		{
			SDiagnostic error;
			reflect::EYamlFailure failure = reflect::EYamlFailure::None;
			if (!reflect::ParseYaml(*text, legacy, &error, &failure))
			{
				const bool bSubset = failure == reflect::EYamlFailure::Subset;
				SDiagnostic diagnostic = MakeFileDiagnostic(In, bSubset ? ESeverity::Warning : ESeverity::Error, bSubset
					? FString::Format("the material is outside FRT's YAML subset ({}); the runtime still reads it, but its references are not recorded", error.Message)
					: FString::Format("the material is not valid YAML: {}", error.Message));
				diagnostic.Line = error.Line;
				diagnostic.Column = error.Column;
				Out.Diagnostics.push_back(std::move(diagnostic));
				return false;
			}
		}
		else if (version == 1)
		{
			legacy = ReadKeyValueTree(*text);
		}
		else
		{
			Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, version == 0
				? FString("the material does not start with a `version:` key, so no reader takes it (versions 1 to 4 have one)")
				: FString::Format("the material's version {} has no reader (versions 1 to 4 have one)", version)));
			return false;
		}

		SLegacyMaterialRead read = ConvertLegacyMaterialTree(legacy, In.FileMountPath);
		if (read.Error.has_value())
		{
			SDiagnostic diagnostic = MakeFileDiagnostic(In, ESeverity::Error, std::move(read.Error->Message));
			diagnostic.Line = read.Error->Line;
			diagnostic.Column = read.Error->Column;
			diagnostic.FieldPath = std::move(read.Error->FieldPath);
			Out.Diagnostics.push_back(std::move(diagnostic));
			return false;
		}
		for (const SLegacyTextureRef& reference : read.LegacyRefs)
		{
			AddLegacyReference(In, reference, Out);
		}

		// The document's pipeline from here: the type's upgraders (frt.Material has none; a tree at its version skips them),
		// then the gather, as the Document importer runs them.
		const reflect::TypeId type = reflect::core_types::Get().Material;
		reflect::CDataTree tree = std::move(read.Tree);
		reflect::SUpgradeOptions upgrade;
		upgrade.Subject = In.FileMountPath;
		if (reflect::NeedsUpgraders(type, tree.GetRoot(), upgrade))
		{
			reflect::CDataTreeEdit edit(tree);
			reflect::SUpgradeResult result = reflect::RunUpgraders(type, edit, upgrade);
			for (SDiagnostic& diagnostic : result.Diagnostics)
			{
				diagnostic.Subject = In.FileMountPath;
				diagnostic.File = In.SourceFile;
				Out.Diagnostics.push_back(std::move(diagnostic));
			}
			Out.bThroughRedirect = Out.bThroughRedirect || result.bThroughRedirect || result.bUpgraded;
			reflect::CDataTree upgraded;
			if (edit.Finish(upgraded))
			{
				tree = std::move(upgraded);
			}
		}
		GatherFromTree(type, reflect::InvalidTypeId, tree, In, Out);
		if (Out.bComputedTagsDeferred)
		{
			Out.DeferredTree = std::make_shared<const reflect::CDataTree>(std::move(tree));
		}
		return true;
	}

	// The Material builder builds it (M7 decision 21) - until C7d, which reduces Material.Legacy to Analyze.
	void GetBuilds (const SAnalyzeResult& Analysis, std::vector<SBuildRequest>& Out) const override
	{
		if (Analysis.AssetType == EAssetTypeIndex::Material)
		{
			Out.push_back(SBuildRequest { MaterialBuilderName, 0u });
		}
	}
};
}

const IAssetImporter& GetLegacyMaterialImporter () noexcept
{
	static const CLegacyMaterialImporter importer;
	return importer;
}
}
