#include "Assets/Pipeline/Importers/LegacyInputReader.h"

#include <utility>

#include "Assets/AssetTypes.h"
#include "Assets/Pipeline/Importers/LegacyTextReader.h"
#include "Input/InputBindingText.h"


namespace frt::assets::importers
{
namespace
{
using reflect::CDataTreeBuilder;

constexpr FStringLiteral InputFolder = "Input";
constexpr FStringLiteral WriterComment = "# FRT input ";

/**
 * Calls Visit(SLegacyLine) for every `key: value` line of Text and notes the others: a comment (the engine writer's own
 * apart), and a line that is no `key: value` at all.
 */
template <typename F>
void ReadNotedLines (FStringView Text, std::vector<SLegacyInputNote>& Notes, F&& Visit)
{
	uint32 lineNumber = 0u;
	for (const FStringView line : Text.Lines())
	{
		++lineNumber;
		SLegacyLine value;
		if (ReadLegacyLine(line, lineNumber, value))
		{
			Visit(value);
			continue;
		}
		const FStringView trimmed = line.TrimStartAndEnd();
		if (trimmed.IsEmpty() || trimmed.StartsWith(WriterComment))
		{
			continue;
		}
		if (trimmed.StartsWith('#') || trimmed.StartsWith("//"))
		{
			Notes.push_back({ .Line = lineNumber, .Text = FString::Format("the comment '{}'", trimmed) });
			continue;
		}
		Notes.push_back({
			.Line = lineNumber,
			.Text = FString::Format("'{}' is no 'key: value' line", trimmed),
			.bUnreadable = true
		});
	}
}

// `version:` and whatever key the format does not have; true for a line that was one of them.
bool NoteOtherKey (const SLegacyLine& Line, std::vector<SLegacyInputNote>& Notes)
{
	if (Line.Key == "version")
	{
		if (Line.Value.ToInt32() != 1)
		{
			Notes.push_back({
				.Line = Line.Line,
				.Text = FString::Format("version '{}' is not the one this format has (1)", Line.Value),
				.bUnreadable = true
			});
		}
		return true;
	}
	if (Line.Key == "action" || Line.Key == "type" || Line.Key == "bind")
	{
		return false;
	}
	Notes.push_back({ .Line = Line.Line, .Text = FString::Format("'{}' is no key of this format", Line.Key) });
	return true;
}

// A `type:` line: one that says neither Button nor Axis keeps the kind an earlier line set.
void ReadKind (const SLegacyLine& Line, input::EInputActionKind& Kind, std::vector<SLegacyInputNote>& Notes)
{
	if (!input::ParseInputActionKind(Line.Value, Kind))
	{
		Notes.push_back({
			.Line = Line.Line,
			.Text = FString::Format("the action type '{}' is neither Button nor Axis", Line.Value),
			.bUnreadable = true,
			.bUnknownKind = true
		});
	}
}
}


bool IsLegacyInputActionPath (FStringView MountPath) noexcept
{
	return MountPath.EndsWith<ESearchCase::IgnoreCaseAscii>(LegacyInputActionExtension);
}

bool IsLegacyInputMapPath (FStringView MountPath) noexcept
{
	return MountPath.EndsWith<ESearchCase::IgnoreCaseAscii>(LegacyInputMapExtension);
}

std::optional<FString> MakeActionMountPath (FStringView MapMountPath, FStringView Name, EReferenceProblem& OutProblem)
{
	FStringView mountName;
	FStringView relative;
	if (!SplitMountPath(MapMountPath, mountName, relative))
	{
		OutProblem = EReferenceProblem::NotRelative;
		return std::nullopt;
	}
	std::optional<FString> path = ResolveFolderReference(JoinMountPath(mountName, InputFolder), Name, &OutProblem);
	if (!path)
	{
		return std::nullopt;
	}
	const FStringView leaf = GetMountPathLeaf(*path);
	const uint32 dot = leaf.FindLast('.');
	if (dot == FStringView::NotFound || dot == 0u)
	{
		*path += LegacyInputActionExtension;
	}
	return path;
}

reflect::CDataTree ReadInputMapTree (FStringView Text)
{
	struct SAction
	{
		SLegacyLine Name;
		std::optional<SLegacyLine> Type;
		std::vector<SLegacyLine> Binds;
	};
	std::optional<SLegacyLine> version;
	std::vector<SAction> actions;
	uint32 lineNumber = 0u;
	for (const FStringView line : Text.Lines())
	{
		SLegacyLine value;
		if (!ReadLegacyLine(line, ++lineNumber, value))
		{
			continue;
		}
		if (value.Key == "version")
		{
			version = value;
		}
		else if (value.Key == "action")
		{
			actions.push_back(SAction { value, std::nullopt, {} });
		}
		else if (actions.empty())
		{
			continue;
		}
		else if (value.Key == "type")
		{
			actions.back().Type = value;
		}
		else if (value.Key == "bind")
		{
			actions.back().Binds.push_back(value);
		}
	}

	CDataTreeBuilder builder;
	builder.BeginMap(1u, 1u);
	if (version)
	{
		AddLegacyEntry(builder, "version", *version);
	}
	if (!actions.empty())
	{
		const SLegacyLine& first = actions.front().Name;
		builder.Key("actions", first.Line, first.KeyColumn);
		builder.BeginSequence(first.Line, first.KeyColumn);
		for (const SAction& action : actions)
		{
			builder.BeginMap(action.Name.Line, action.Name.KeyColumn);
			AddLegacyEntry(builder, "action", action.Name);
			if (action.Type)
			{
				AddLegacyEntry(builder, "type", *action.Type);
			}
			if (!action.Binds.empty())
			{
				builder.Key("bind", action.Binds.front().Line, action.Binds.front().KeyColumn);
				builder.BeginSequence(action.Binds.front().Line, action.Binds.front().KeyColumn);
				for (const SLegacyLine& bind : action.Binds)
				{
					builder.Scalar(
						bind.Value, bind.Style, bind.Line, bind.ValueColumn != 0u ? bind.ValueColumn : bind.KeyColumn);
				}
				builder.End();
			}
			builder.End();
		}
		builder.End();
	}
	builder.End();
	reflect::CDataTree tree;
	return builder.Finish(tree) ? std::move(tree) : reflect::CDataTree();
}

SLegacyInputAction ReadLegacyInputAction (FStringView Text)
{
	SLegacyInputAction action;
	ReadNotedLines(Text, action.Notes, [&] (const SLegacyLine& Line)
	{
		if (NoteOtherKey(Line, action.Notes))
		{
			return;
		}
		if (Line.Key == "action")
		{
			action.Name = FString(Line.Value);
			action.NameLine = Line.Line;
		}
		else if (Line.Key == "type")
		{
			ReadKind(Line, action.Kind, action.Notes);
		}
		else
		{
			action.Notes.push_back({
				.Line = Line.Line,
				.Text = FString("a binding belongs to a map, not to an action"),
				.bUnreadable = true
			});
		}
	});
	return action;
}

SLegacyInputMap ReadLegacyInputMap (FStringView Text)
{
	SLegacyInputMap map;
	ReadNotedLines(Text, map.Notes, [&] (const SLegacyLine& Line)
	{
		if (NoteOtherKey(Line, map.Notes))
		{
			return;
		}
		if (Line.Key == "action")
		{
			map.Actions.push_back({ .Name = FString(Line.Value), .Line = Line.Line });
			return;
		}
		if (map.Actions.empty())
		{
			map.Notes.push_back({
				.Line = Line.Line,
				.Text = FString::Format("'{}: {}' stands before the first action", Line.Key, Line.Value),
				.bUnreadable = true
			});
			return;
		}
		SLegacyInputMap::SAction& action = map.Actions.back();
		if (Line.Key == "type")
		{
			ReadKind(Line, action.Kind, map.Notes);
			return;
		}
		input::SInputBinding binding;
		input::SInputBindingIssues issues;
		if (!input::ParseInputBinding(Line.Value, binding, &issues))
		{
			map.Notes.push_back({
				.Line = Line.Line,
				.Text = FString::Format("the binding '{}' does not parse: {}", Line.Value, issues.Error),
				.bUnreadable = true
			});
			return;
		}
		for (const FString& ignored : issues.Ignored)
		{
			map.Notes.push_back(
				{ .Line = Line.Line, .Text = FString::Format("the binding '{}': {}", Line.Value, ignored) });
		}
		action.Bindings.push_back(issues.Ignored.empty() ? FString(Line.Value) : input::FormatInputBinding(binding));
	});
	return map;
}
}
