#include "Assets/Tools/ToolProtocol.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>

#include "Diagnostics/Diagnostics.h"
#include "Platform/Process.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeJson.h"
#include "Text/JsonWriter.h"


namespace frt::assets
{
namespace
{
constexpr uint32 FrameHeaderBytes = 4u;

// ---- Reading a message's fields (every failure names the field) ----


class CFieldReader
{
public:
	CFieldReader (reflect::HDataNode InNode, FStringView InWhere, FString& InError)
		: Node(InNode)
		, Where(InWhere)
		, Error(InError)
	{}

	[[nodiscard]] bool Fail (FStringView Field, FStringView What)
	{
		if (Error.IsEmpty())
		{
			Error = FString::Format("{}: '{}' {}", Where, Field, What);
		}
		return false;
	}

	// A JSON string.
	[[nodiscard]] bool String (FStringView Field, FString& Out)
	{
		const reflect::HDataNode node = Node.FindChild(Field);
		return StringOf(node, Field, Out);
	}

	[[nodiscard]] bool StringOf (reflect::HDataNode Value, FStringView Field, FString& Out)
	{
		if (!Value.IsValid())
		{
			return Fail(Field, "is missing");
		}
		if (!Value.IsScalar() || Value.GetScalarStyle() == reflect::EScalarStyle::Plain)
		{
			return Fail(Field, "is not a string");
		}
		Out = FString(Value.GetText());
		return true;
	}

	// A non-negative JSON integer of up to 64 bits (an id, a size, an inode).
	[[nodiscard]] bool UInt (FStringView Field, uint64& Out)
	{
		const reflect::HDataNode node = Node.FindChild(Field);
		if (!node.IsValid())
		{
			return Fail(Field, "is missing");
		}
		if (!node.IsScalar() || node.GetScalarStyle() != reflect::EScalarStyle::Plain)
		{
			return Fail(Field, "is not a number");
		}
		const std::optional<uint64> value = node.GetText().ToUInt64();
		if (!value.has_value())
		{
			return Fail(Field, "is not an unsigned 64-bit integer");
		}
		Out = *value;
		return true;
	}

	[[nodiscard]] bool Int (FStringView Field, int64& Out)
	{
		const reflect::HDataNode node = Node.FindChild(Field);
		if (!node.IsValid())
		{
			return Fail(Field, "is missing");
		}
		const std::optional<int64> value = node.AsInt64();
		if (!value.has_value())
		{
			return Fail(Field, "is not a 64-bit integer");
		}
		Out = *value;
		return true;
	}

	[[nodiscard]] bool Bool (FStringView Field, bool& Out)
	{
		const reflect::HDataNode node = Node.FindChild(Field);
		if (!node.IsValid())
		{
			return Fail(Field, "is missing");
		}
		const std::optional<bool> value = node.AsBool();
		if (!value.has_value())
		{
			return Fail(Field, "is not true or false");
		}
		Out = *value;
		return true;
	}

	// An array (its items are read by the caller); a missing one is an error, an empty one is fine.
	[[nodiscard]] bool Array (FStringView Field, reflect::HDataNode& Out)
	{
		Out = Node.FindChild(Field);
		if (!Out.IsValid())
		{
			return Fail(Field, "is missing");
		}
		if (!Out.IsSequence())
		{
			return Fail(Field, "is not an array");
		}
		return true;
	}

	[[nodiscard]] bool StringArray (FStringView Field, std::vector<FString>& Out)
	{
		reflect::HDataNode array;
		if (!Array(Field, array))
		{
			return false;
		}
		Out.clear();
		for (const reflect::SDataChild& item : array.GetChildren())
		{
			FString text;
			if (!StringOf(item.Value, Field, text))
			{
				return false;
			}
			Out.push_back(std::move(text));
		}
		return true;
	}

	[[nodiscard]] bool Has (FStringView Field) const noexcept { return Node.FindChild(Field).IsValid(); }

private:
	reflect::HDataNode Node;
	FStringView Where;
	FString& Error;
};


// Json's root object, or false with OutError.
[[nodiscard]] bool ParseRoot (FStringView Json, reflect::CDataTree& Tree, FString& OutError)
{
	SDiagnostic error;
	if (!reflect::ParseJson(Json, Tree, &error))
	{
		OutError = FString::Format("not JSON: {} (line {}, column {})", error.Message, error.Line, error.Column);
		return false;
	}
	if (!Tree.GetRoot().IsMap())
	{
		OutError = FString("not a JSON object");
		return false;
	}
	return true;
}

// The root's "type", checked against Expected (empty: any of the given ones is the caller's to check).
[[nodiscard]] bool ReadType (const reflect::CDataTree& Tree, FString& OutType, FString& OutError)
{
	CFieldReader fields(Tree.GetRoot(), "a tool message", OutError);
	return fields.String("type", OutType);
}

[[nodiscard]] bool IsAbsolutePathText (FStringView Text)
{
	const std::optional<std::filesystem::path> path = Text.TryToPath();
	return path.has_value() && path->is_absolute();
}

[[nodiscard]] FStringView TrimLineEnd (FStringView Line) noexcept
{
	return Line.TrimEnd("\r\n");
}

[[nodiscard]] bool IsMarkerLine (FStringView Line) noexcept
{
	return TrimLineEnd(Line).StartsWith(FStringView(ToolLogMarkerPrefix));
}

// A name Windows gives a device whatever its extension ("CON", "nul.png", "COM1.bin"; the reserved names of Windows' file
// naming rules, COM and LPT with a superscript 1-3 included, plus the console's own CONIN$ and CONOUT$): no listing of a
// folder yields it, and opening it would open the device (a console read would never end), so it is no file a tool wrote.
[[nodiscard]] bool IsDeviceName (FStringView Segment) noexcept
{
	const FStringView stem = Segment.Left(Segment.Find('.')).TrimEnd(" ");
	for (const FStringView device : {
		FStringView("CON"), FStringView("PRN"), FStringView("AUX"), FStringView("NUL"), FStringView("CONIN$"),
		FStringView("CONOUT$")
	})
	{
		if (stem.Equals<ESearchCase::IgnoreCase>(device))
		{
			return true;
		}
	}
	// Byte-wise: the stem may be any UTF-8 name, and its first three bytes need not end a code point.
	if (stem.Len() < 4u
		|| !(
			stem.StartsWith<ESearchCase::IgnoreCaseAscii>(FStringView("COM"))
			|| stem.StartsWith<ESearchCase::IgnoreCaseAscii>(FStringView("LPT"))))
	{
		return false;
	}
	if (stem.Len() == 4u)
	{
		return stem[3u] >= '0' && stem[3u] <= '9';
	}
	// U+00B9, U+00B2, U+00B3 (superscript one, two, three) in UTF-8.
	const auto byte = [&stem] (uint32 Index) { return static_cast<uint8>(stem[Index]); };
	return stem.Len() == 5u && byte(3u) == 0xC2u && (byte(4u) == 0xB9u || byte(4u) == 0xB2u || byte(4u) == 0xB3u);
}
}


// ---------------- Framing ----------------

std::vector<uint8> EncodeToolFrame (FStringView Json)
{
	if (Json.IsEmpty() || Json.Len() > ToolFrameMaxBytes)
	{
		return {};
	}
	std::vector<uint8> frame;
	frame.reserve(FrameHeaderBytes + Json.Len());
	const uint32 length = Json.Len();
	for (uint32 i = 0u; i < FrameHeaderBytes; ++i)
	{
		frame.push_back(static_cast<uint8>(length >> (8u * i)));
	}
	const std::span<const uint8> bytes = Json.AsBytes();
	frame.insert(frame.end(), bytes.begin(), bytes.end());
	return frame;
}

bool WriteToolFrame (platform::IToolPipe& Pipe, FStringView Json)
{
	const std::vector<uint8> frame = EncodeToolFrame(Json);
	return !frame.empty() && Pipe.Write(frame);
}

EToolFrameRead ReadToolFrame (platform::IToolPipe& Pipe, uint32 TimeoutMs, FString& OutJson)
{
	OutJson.Clear();
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(TimeoutMs);
	const auto remaining = [&deadline] () -> uint32
	{
		const auto left =
			std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
		return left > 0 ? static_cast<uint32>((std::min)(left, static_cast<decltype(left)>(UINT32_MAX))) : 0u;
	};
	const auto toFrameRead = [] (platform::EPipeRead Read)
	{
		switch (Read)
		{
			case platform::EPipeRead::Ok: return EToolFrameRead::Ok;
			case platform::EPipeRead::Timeout: return EToolFrameRead::Timeout;
			case platform::EPipeRead::Closed: return EToolFrameRead::Closed;
			case platform::EPipeRead::Error: break;
		}
		return EToolFrameRead::Error;
	};

	uint8 header[FrameHeaderBytes] = {};
	if (const platform::EPipeRead read = Pipe.ReadExact(header, TimeoutMs); read != platform::EPipeRead::Ok)
	{
		return toFrameRead(read);
	}
	uint32 length = 0u;
	for (uint32 i = 0u; i < FrameHeaderBytes; ++i)
	{
		length |= static_cast<uint32>(header[i]) << (8u * i);
	}
	if (length == 0u || length > ToolFrameMaxBytes)
	{
		return EToolFrameRead::TooLarge;
	}
	std::vector<uint8> payload(length);
	if (const platform::EPipeRead read = Pipe.ReadExact(payload, remaining()); read != platform::EPipeRead::Ok)
	{
		return toFrameRead(read);
	}
	OutJson = FString(FStringView(reinterpret_cast<const char*>(payload.data()), length));
	return EToolFrameRead::Ok;
}


// ---------------- The messages ----------------

FString WriteToolHello (const SToolHello& Hello)
{
	json::CJsonObject object;
	object.AddString("type", ToolHelloType);
	object.AddString("version_string", Hello.VersionString);
	object.AddString("build_hash", Hello.BuildHash);
	object.AddString("exporter_version", Hello.ExporterVersion);
	object.AddString("python", Hello.Python);
	object.AddInt("hash_randomization", Hello.HashRandomization);
	object.AddStringArray("missing_arguments", Hello.MissingArguments);
	return object.ToString();
}

FString WriteToolExport (const SToolExportMessage& Export)
{
	json::CJsonObject settings;
	for (const auto& [name, value] : Export.Settings)
	{
		settings.AddString(name, value);
	}
	json::CJsonObject object;
	object.AddString("type", ToolExportType);
	object.AddUInt("id", Export.Id);
	object.AddString("source", Export.Source);
	object.AddString("out_dir", Export.OutDir);
	object.AddObject("settings", settings);
	if (Export.DelayMs != 0u)
	{
		object.AddUInt("delay_ms", Export.DelayMs);
	}
	if (Export.bCrash)
	{
		object.AddBool("crash", true);
	}
	return object.ToString();
}

FString WriteToolReply (const SToolReply& Reply)
{
	json::CJsonObject object;
	if (Reply.Kind == EToolReplyKind::Failed)
	{
		object.AddString("type", ToolFailedType);
		object.AddUInt("id", Reply.Id);
		object.AddString("message", Reply.Message);
		return object.ToString();
	}
	std::vector<json::CJsonObject> inputs;
	inputs.reserve(Reply.Inputs.size());
	for (const SToolInput& input : Reply.Inputs)
	{
		json::CJsonObject& item = inputs.emplace_back();
		item.AddString("path", input.AbsolutePath);
		item.AddBool("exists", input.bExists);
		item.AddUInt("size", input.Size);
		item.AddInt("mtime_ns", input.LastWriteTimeNs);
		item.AddUInt("ino", input.FileIndex);
	}
	std::vector<json::CJsonObject> passThrough;
	passThrough.reserve(Reply.PassThrough.size());
	for (const SToolPassThrough& image : Reply.PassThrough)
	{
		json::CJsonObject& item = passThrough.emplace_back();
		item.AddString("file", image.File);
		item.AddString("source", image.Source);
	}
	object.AddString("type", ToolExportedType);
	object.AddUInt("id", Reply.Id);
	object.AddStringArray("files", Reply.Files);
	object.AddObjectArray("inputs", inputs);
	object.AddObjectArray("passthrough", passThrough);
	object.AddStringArray("warnings", Reply.Warnings);
	return object.ToString();
}

std::optional<FString> ReadToolMessageType (FStringView Json, FString* OutError)
{
	reflect::CDataTree tree;
	FString error;
	FString type;
	if (!ParseRoot(Json, tree, error) || !ReadType(tree, type, error))
	{
		if (OutError != nullptr)
		{
			*OutError = std::move(error);
		}
		return std::nullopt;
	}
	return type;
}

bool ParseToolHello (FStringView Json, SToolHello& Out, FString& OutError)
{
	Out = SToolHello {};
	OutError.Clear();
	reflect::CDataTree tree;
	FString type;
	if (!ParseRoot(Json, tree, OutError) || !ReadType(tree, type, OutError))
	{
		return false;
	}
	if (type != FStringView(ToolHelloType))
	{
		OutError = FString::Format("expected a hello, got '{}'", type);
		return false;
	}
	CFieldReader fields(tree.GetRoot(), "hello", OutError);
	return fields.String("version_string", Out.VersionString) && fields.String("build_hash", Out.BuildHash)
		&& fields.String("exporter_version", Out.ExporterVersion) && fields.String("python", Out.Python)
		&& fields.Int("hash_randomization", Out.HashRandomization)
		&& fields.StringArray("missing_arguments", Out.MissingArguments);
}

bool ParseToolExport (FStringView Json, SToolExportMessage& Out, FString& OutError)
{
	Out = SToolExportMessage {};
	OutError.Clear();
	reflect::CDataTree tree;
	FString type;
	if (!ParseRoot(Json, tree, OutError) || !ReadType(tree, type, OutError))
	{
		return false;
	}
	if (type != FStringView(ToolExportType))
	{
		OutError = FString::Format("expected an export, got '{}'", type);
		return false;
	}
	const reflect::HDataNode root = tree.GetRoot();
	CFieldReader fields(root, "export", OutError);
	if (!fields.UInt("id", Out.Id) || !fields.String("source", Out.Source) || !fields.String("out_dir", Out.OutDir))
	{
		return false;
	}
	const reflect::HDataNode settings = root.FindChild("settings");
	if (!settings.IsValid() || !settings.IsMap())
	{
		return fields.Fail("settings", settings.IsValid() ? "is not an object" : "is missing");
	}
	for (const reflect::SDataChild& setting : settings.GetChildren())
	{
		FString value;
		if (!fields.StringOf(setting.Value, setting.Key, value))
		{
			return false;
		}
		Out.Settings.emplace_back(FString(setting.Key), std::move(value));
	}
	if (fields.Has("delay_ms"))
	{
		uint64 delay = 0u;
		if (!fields.UInt("delay_ms", delay) || delay > UINT32_MAX)
		{
			return fields.Fail("delay_ms", "is not a delay in milliseconds");
		}
		Out.DelayMs = static_cast<uint32>(delay);
	}
	if (fields.Has("crash") && !fields.Bool("crash", Out.bCrash))
	{
		return false;
	}
	return true;
}

bool ParseToolReply (FStringView Json, uint64 ExpectedId, SToolReply& Out, FString& OutError)
{
	Out = SToolReply {};
	OutError.Clear();
	reflect::CDataTree tree;
	FString type;
	if (!ParseRoot(Json, tree, OutError) || !ReadType(tree, type, OutError))
	{
		return false;
	}
	const reflect::HDataNode root = tree.GetRoot();
	if (type == FStringView(ToolFailedType))
	{
		Out.Kind = EToolReplyKind::Failed;
	}
	else if (type == FStringView(ToolExportedType))
	{
		Out.Kind = EToolReplyKind::Exported;
	}
	else
	{
		OutError = FString::Format("expected an exported or failed reply, got '{}'", type);
		return false;
	}
	CFieldReader fields(root, type, OutError);
	if (!fields.UInt("id", Out.Id))
	{
		return false;
	}
	if (Out.Id != ExpectedId)
	{
		OutError = FString::Format("a reply to request {} while request {} was sent", Out.Id, ExpectedId);
		return false;
	}
	if (Out.Kind == EToolReplyKind::Failed)
	{
		return fields.String("message", Out.Message);
	}

	if (!fields.StringArray("files", Out.Files) || !fields.StringArray("warnings", Out.Warnings))
	{
		return false;
	}
	for (const FString& file : Out.Files)
	{
		if (!IsSafeToolFileName(file))
		{
			OutError = FString::Format("exported: the file name '{}' is not relative to the export directory", file);
			return false;
		}
	}

	reflect::HDataNode inputs;
	if (!fields.Array("inputs", inputs))
	{
		return false;
	}
	for (const reflect::SDataChild& item : inputs.GetChildren())
	{
		if (!item.Value.IsMap())
		{
			return fields.Fail("inputs", "holds an item that is not an object");
		}
		CFieldReader input(item.Value, "exported input", OutError);
		SToolInput& out = Out.Inputs.emplace_back();
		if (!input.String("path", out.AbsolutePath) || !input.Bool("exists", out.bExists)
			|| !input.UInt("size", out.Size) || !input.Int("mtime_ns", out.LastWriteTimeNs)
			|| !input.UInt("ino", out.FileIndex))
		{
			return false;
		}
		if (!IsAbsolutePathText(out.AbsolutePath))
		{
			OutError = FString::Format("exported: the input '{}' is not an absolute path", out.AbsolutePath);
			return false;
		}
	}

	reflect::HDataNode passThrough;
	if (!fields.Array("passthrough", passThrough))
	{
		return false;
	}
	for (const reflect::SDataChild& item : passThrough.GetChildren())
	{
		if (!item.Value.IsMap())
		{
			return fields.Fail("passthrough", "holds an item that is not an object");
		}
		CFieldReader image(item.Value, "exported pass-through", OutError);
		SToolPassThrough& out = Out.PassThrough.emplace_back();
		if (!image.String("file", out.File) || !image.String("source", out.Source))
		{
			return false;
		}
		if (!IsSafeToolFileName(out.File) || std::find(Out.Files.begin(), Out.Files.end(), out.File) == Out.Files.end())
		{
			OutError =
				FString::Format("exported: the pass-through file '{}' is not one of the files written", out.File);
			return false;
		}
		if (!IsAbsolutePathText(out.Source))
		{
			OutError = FString::Format("exported: the pass-through source '{}' is not an absolute path", out.Source);
			return false;
		}
	}
	return true;
}

bool IsSafeToolFileName (FStringView Name) noexcept
{
	if (Name.IsEmpty())
	{
		return false;
	}
	for (const char c : Name)
	{
		if (static_cast<uint8>(c) < 0x20u || c == 0x7f || c == '\\' || c == ':')
		{
			return false;   // a control character, a backslash (a second separator) or a colon (a drive, an NTFS stream)
		}
	}
	for (const FStringView segment : Name.Split('/'))
	{
		if (segment.IsEmpty() || segment == "." || segment == ".." || IsDeviceName(segment))
		{
			return false;   // a leading '/' (absolute), "a//b", "./a", "a/../b", "CON.png"
		}
	}
	return true;
}


// ---------------- Log attribution ----------------

FString MakeToolLogMarker (uint64 Id)
{
	return FString::Format("{}{}", FStringView(ToolLogMarkerPrefix), Id);
}

bool TakeToolRequestLog (std::vector<FString>& Pending, uint64 Id, std::vector<FString>& Out)
{
	const FString marker = MakeToolLogMarker(Id);
	const auto found = std::find_if(
		Pending.begin(), Pending.end(),
		[&marker] (const FString& Line) { return TrimLineEnd(Line) == FStringView(marker); });
	if (found == Pending.end())
	{
		return false;
	}
	auto first = Pending.begin();
	for (auto line = Pending.begin(); line != found; ++line)
	{
		if (IsMarkerLine(*line))
		{
			first = line + 1;   // an earlier request's marker: its late lines are not this request's
		}
	}
	Out.insert(Out.end(), std::make_move_iterator(first), std::make_move_iterator(found));
	Pending.erase(Pending.begin(), found + 1);
	return true;
}
}
