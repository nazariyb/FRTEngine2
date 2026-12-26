#include "Assets/Pipeline/Importers/ImporterUtils.h"

#include <utility>
#include <vector>

#include "Assets/AssetTypes.h"
#include "Assets/Pipeline/Importers/LegacyInputReader.h"
#include "Assets/Pipeline/Importers/LegacyTextReader.h"
#include "Containers/StringMap.h"
#include "Reflect/DataTree.h"


namespace frt::assets::importers
{
namespace
{
using reflect::HDataNode;


/**
 * Input.Legacy (§14.4): `.frtinputmap` and `.frtinputaction`, version 1 of input maps and actions, read as the runtime
 * reads them (LegacyInputReader.h) and searched by the keys their documents have (Input/InputActionData.h). A map is an
 * frt.InputActionMap: an Actions.Name tag per action name, each once, in file order; a Path edge per action to the action
 * file the runtime loads for it; the Primary flag with PrimaryName = the file's stem (§10: input maps are primary assets,
 * type alias InputMap). It writes no Actions.Action tag: that key's value is the action's id, which only a `$asset`
 * reference holds; a name gives the edge alone, as a mount path in a document does. An action is an frt.InputAction with
 * the Kind tag (the runtime's default Button when no `type:` parses). Both trees go through the schema-free scan.
 */
class CLegacyInputImporter final : public IAssetImporter
{
public:
	virtual const SImporterDesc& GetInfo () const noexcept override
	{
		static const SImporterDesc* const desc = FindImporter("Input.Legacy");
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

		if (Out.AssetType == EAssetTypeIndex::InputAction)
		{
			AnalyzeAction(In, *text, Out);
		}
		else
		{
			AnalyzeMap(In, *text, Out);
		}
		return true;
	}

private:
	static void AnalyzeAction (const SAnalyzeInput& In, FStringView Text, SAnalyzeResult& Out)
	{
		const SLegacyInputAction action = ReadLegacyInputAction(Text);
		for (const SLegacyInputNote& note : action.Notes)
		{
			if (note.bUnknownKind)
			{
				SDiagnostic diagnostic = MakeFileDiagnostic(
					In, ESeverity::Warning, FString::Format("{}: the runtime ignores it", note.Text));
				diagnostic.Line = note.Line;
				diagnostic.FieldPath = "type";
				Out.Diagnostics.push_back(std::move(diagnostic));
			}
		}
		STagValue kind;
		kind.Type = ETagType::Enum;
		kind.Bits = static_cast<uint64>(action.Kind);
		Out.Tags.push_back({ "Kind", std::move(kind) });
		// The tree holds only the last line of a repeated key: enough for the scan, not for the kind.
		const reflect::CDataTree tree = ReadKeyValueTree(Text);
		GatherSchemaFree(tree, In, Out);
	}

	static void AnalyzeMap (const SAnalyzeInput& In, FStringView Text, SAnalyzeResult& Out)
	{
		const reflect::CDataTree tree = ReadInputMapTree(Text);
		const HDataNode actions = tree.Find("actions");
		FStringSet names;
		FStringSet targets;
		for (uint32 i = 0u; i < actions.GetCount(); ++i)
		{
			const HDataNode name = actions.GetValue(i).FindChild("action");
			const FString fieldPath = FString::Format("actions.{}.action", i);
			const FStringView text = name.GetText();
			const auto report = [&] (FString Message)
			{
				SDiagnostic diagnostic = MakeFileDiagnostic(In, ESeverity::Warning, std::move(Message));
				diagnostic.Line = name.GetLine();
				diagnostic.Column = name.GetColumn();
				diagnostic.FieldPath = fieldPath;
				Out.Diagnostics.push_back(std::move(diagnostic));
			};
			if (text.IsEmpty())
			{
				report("an action without a name: the runtime loads no action file for it");
				continue;
			}
			if (names.insert(FString(text)).second)
			{
				Out.Tags.push_back({ "Actions.Name", STagValue::FromName(text) });
			}
			EReferenceProblem problem = EReferenceProblem::None;
			std::optional<FString> target = MakeActionMountPath(In.FileMountPath, text, problem);
			if (!target)
			{
				report(FString::Format(
					"the action '{}' names no file in the Input folder: {}", text, DescribeReferenceProblem(problem)));
				continue;
			}
			if (!targets.insert(*target).second)
			{
				continue;
			}
			SEdgeDecl& edge = Out.Edges.emplace_back();
			edge.TargetPath = std::move(*target);
			edge.Flags = EDepFlags::Path;
			edge.FieldPath = fieldPath;
		}
		Out.Flags |= ERecordFlags::Primary;
		Out.PrimaryName = FString(GetAssetStem(GetMountPathLeaf(In.FileMountPath)));
		GatherSchemaFree(tree, In, Out);
	}
};
}


const IAssetImporter& GetLegacyInputImporter () noexcept
{
	static const CLegacyInputImporter importer;
	return importer;
}
}
