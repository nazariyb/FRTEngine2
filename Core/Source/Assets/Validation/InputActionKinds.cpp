#include "Assets/Validation/InputActionKinds.h"

#include <map>
#include <utility>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Registry/RegistryView.h"
#include "Input/InputActionData.h"


namespace frt::assets
{
void ValidateInputActionKinds (
	const CRegistryView& View,
	SRecordId Record,
	const reflect::CDataTree& Document,
	TFunctionRef<void(const SDiagnostic&)> Sink)
{
	SAssetData map;
	const reflect::HDataNode actions = Document.GetRoot().FindChild("Actions");
	if (!actions.IsMap() || actions.GetCount() == 0u || !View.GetRecord(Record, map))
	{
		return;   // no actions, or a list of them, which the import reports (DATA009)
	}
	// Each entry's action as the registry resolved it, whatever form the reference is written in.
	std::map<FString, SRecordId> targets;
	View.ForEachDependency(Record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
	{
		if (Edge.To.IsValid())
		{
			targets.emplace(FString(Edge.FieldPath), Edge.To);
		}
	});
	for (uint32 i = 0u; i < actions.GetCount(); ++i)
	{
		const reflect::HDataNode node = actions.GetValue(i).FindChild("KindOverride");
		input::EInputActionKind kind = input::EInputActionKind::Button;
		if (!node.IsScalar() || node.IsNull() || !enum_::TryParse(node.GetText(), &kind, false))
		{
			continue;   // none, or a name the import reports (DATA004)
		}
		const FStringView name = actions.GetKey(i);
		const auto target = targets.find(FString::Format("Actions.{}.Action", name));
		SAssetData action;
		STagValue own;
		if (target == targets.end() || !View.GetRecord(target->second, action)
			|| !View.GetTag(target->second, "Kind", own) || own.Type != ETagType::Enum)
		{
			continue;
		}
		const input::EInputActionKind actionKind = static_cast<input::EInputActionKind>(own.Bits);
		SDiagnostic result;
		result.Severity = ESeverity::Warning;
		result.Code = Data010;
		result.Subject = map.MountPath;
		result.FieldPath = FString::Format("Actions.{}.KindOverride", name);
		result.Line = node.GetLine();
		result.Column = node.GetColumn();
		result.Message = kind == actionKind
			? FString::Format(
				"{}: '{}' repeats the kind its action '{}' has ({}): remove the KindOverride",
				InputActionKindsValidator, name, action.MountPath, enum_::ToString(kind))
			: FString::Format(
				"{}: '{}' is used as {}, but its action '{}' is of kind {}: set the action's Kind and remove the KindOverride, unless "
				"another map needs {}",
				InputActionKindsValidator, name, enum_::ToString(kind), action.MountPath, enum_::ToString(actionKind),
				enum_::ToString(actionKind));
		Sink(result);
	}
}
}
