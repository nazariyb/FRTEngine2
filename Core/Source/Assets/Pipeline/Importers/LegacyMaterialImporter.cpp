#include "Assets/Pipeline/Importers/ImporterUtils.h"

#include <memory>
#include <utility>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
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
 * One legacy texture reference (§4.4 "Legacy path references"): a path relative to the material's folder (the legacy
 * runtime's join, Meta/LegacyMaterialReader.h's ResolveLegacyTexturePath), which ConvertLegacyMaterialTree returns instead
 * of writing it into the tree. It becomes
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
		report(
			ESeverity::Warning,
			FString::Format(
				"the texture '{}' in {} is not recorded: {}", Reference.Text, Reference.FieldPath,
				DescribeReferenceProblem(problem)),
			0u);
		return;
	}
	report(
		ESeverity::Info,
		FString::Format(
			"legacy path reference '{}' in {} (resolves to {}); `FRT.bat assets migrate material-refs` will convert it",
			Reference.Text, Reference.FieldPath, Reference.MountPath),
		Ref007);
	SEdgeDecl& edge = Out.Edges.emplace_back();
	edge.TargetPath = Reference.MountPath;
	edge.Flags = EDepFlags::Build | EDepFlags::Path;
	edge.FieldPath = Reference.FieldPath;
}


/**
 * Material.Legacy (§14.1; M7 decisions 15, 20): the legacy `.frtmat.yml` material, read as the legacy runtime dispatched
 * it - by its version (text::GetTextAssetVersionFromText: the first key decides) - and analyzed as the frt.Material
 * document it becomes. Versions 2 and 3, and decision 16's v4 body under a legacy header, are YAML (ParseYaml); version 1
 * is `key = value` lines (not YAML), read into a CDataTree as the deleted v1 serializer read them (ReadKeyValueTree).
 * ConvertLegacyMaterialTree (no resolver) turns the tree into the v4 tree and returns the legacy texture paths; the type's
 * upgraders (none) and GatherFromTree then run over it as over a `.frt` document - tags, Soft edges for the `$asset` maps
 * of a v4 body, TYPE003 for keys no field has - beside the legacy paths' Build | Path edges and REF007 notices. The
 * record's asset type and reflected type are frt.Material. A file outside FRT's YAML subset (a duplicate key, an alias),
 * one that is no YAML, and one the conversion refuses (a malformed colour, a texture that is no string) keep their record
 * with an error (code 0): nothing reads a `.frtmat.yml` any more, so no failure is a mere warning (AnalyzeFile's rule).
 * Analyze only since piece C7d: it names no build (IAssetImporter's default, as Texture's until M8), so nothing loads a
 * `.frtmat.yml`. A project behind is MIG001 and its legacy materials render the Failed placeholder with one LOAD001 each
 * until `FRT.bat assets migrate --all`; a stray in a migrated root is MIG002 (Meta/Validation.cpp). Its records, tags and
 * REF007 notices are what MIG002 and both migrations read.
 */
class CLegacyMaterialImporter final : public IAssetImporter
{
public:
	virtual const SImporterDesc& GetInfo () const noexcept override
	{
		static const SImporterDesc* const desc = FindImporter("Material.Legacy");
		return *desc;
	}

	virtual bool Analyze (
		const SAnalyzeInput& In,
		const SResolvedSettings& /*Settings*/,
		SAnalyzeResult& Out) const override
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
				// An error either way (AnalyzeFile's rule): nothing reads the file, and both migrations refuse what ParseYaml does.
				SDiagnostic diagnostic = MakeFileDiagnostic(
					In, ESeverity::Error,
					failure == reflect::EYamlFailure::Subset
						? FString::Format(
							"the material is outside FRT's YAML subset ({}): nothing reads a .frtmat.yml since M7, and the "
							"material migrations (`FRT.bat assets migrate`) refuse it until it is rewritten inside the subset",
							error.Message)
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
			Out.Diagnostics.push_back(MakeFileDiagnostic(
				In, ESeverity::Error,
				version == 0
					? FString(
						"the material does not start with a `version:` key, so no reader takes it (versions 1 to 4 have one)")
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
};
}


const IAssetImporter& GetLegacyMaterialImporter () noexcept
{
	static const CLegacyMaterialImporter importer;
	return importer;
}
}
