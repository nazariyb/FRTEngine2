#include "Assets/Yaml/YamlArchive.h"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <yaml-cpp/yaml.h>

#include "Asserts.h"
#include "Containers/Array.h"
#include "Assets/Yaml/YamlString.h"
#include "Platform/Platform.h"
#include "Reflect/CanonicalEmitter.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeArchive.h"


namespace frt::assets::yaml
{
namespace
{
uint32 ToPosition (int Mark) noexcept
{
	return Mark >= 0 ? static_cast<uint32>(Mark) + 1u : 0u;
}

// A yaml-cpp node as builder events: what ReadSubtree and ReadAssetRef read through. False when the builder refused
// (a duplicate or complex key) or the node is undefined.
bool BuildFromYaml (const YAML::Node& Node, reflect::CDataTreeBuilder& Builder)
{
	const YAML::Mark mark = Node.Mark();
	const uint32 line = ToPosition(mark.line);
	const uint32 column = ToPosition(mark.column);
	switch (Node.Type())
	{
		case YAML::NodeType::Null:
			return Builder.Null(line, column);

		case YAML::NodeType::Scalar:
			// yaml-cpp tags a quoted or block scalar "!" and a plain one "?"; a node built in memory has no tag.
			return Builder.Scalar(FStringView(Node.Scalar()), Node.Tag() == "!" ? reflect::EScalarStyle::DoubleQuoted : reflect::EScalarStyle::Plain,
				line, column);

		case YAML::NodeType::Sequence:
		{
			const reflect::ECollectionStyle style = Node.Style() == YAML::EmitterStyle::Flow ? reflect::ECollectionStyle::Flow : reflect::ECollectionStyle::Block;
			if (!Builder.BeginSequence(line, column, style))
			{
				return false;
			}
			for (const YAML::Node& item : Node)
			{
				if (!BuildFromYaml(item, Builder))
				{
					return false;
				}
			}
			return Builder.End();
		}

		case YAML::NodeType::Map:
		{
			const reflect::ECollectionStyle style = Node.Style() == YAML::EmitterStyle::Flow ? reflect::ECollectionStyle::Flow : reflect::ECollectionStyle::Block;
			if (!Builder.BeginMap(line, column, style))
			{
				return false;
			}
			for (const auto& entry : Node)
			{
				const YAML::Mark keyMark = entry.first.Mark();
				if (!entry.first.IsScalar())
				{
					Builder.Fail("a map key that is not a scalar", ToPosition(keyMark.line), ToPosition(keyMark.column));
					return false;
				}
				if (!Builder.Key(FStringView(entry.first.Scalar()), ToPosition(keyMark.line), ToPosition(keyMark.column)) || !BuildFromYaml(entry.second, Builder))
				{
					return false;
				}
			}
			return Builder.End();
		}

		case YAML::NodeType::Undefined:
		default:
			return false;
	}
}

bool ToTree (const YAML::Node& Node, reflect::CDataTree& Out, SDiagnostic& OutError)
{
	reflect::CDataTreeBuilder builder;
	if (!BuildFromYaml(Node, builder))
	{
		builder.Fail("the value cannot be read as a tree", 0u, 0u);
	}
	return builder.Finish(Out, &OutError);
}

// Whether quoted text would come back as a boolean or a number: yaml-cpp decides quoting by the text alone and writes
// such text plain, so the strict reads would take it as that type. The null spellings ("", "~", "null") are not among
// them: yaml-cpp quotes those itself (IsNullString), and they read back as text.
bool WouldReadAsBoolOrNumber (FStringView Text)
{
	reflect::CDataTreeBuilder builder;
	reflect::CDataTree tree;
	if (!builder.Scalar(Text, reflect::EScalarStyle::Plain, 0u, 0u) || !builder.Finish(tree))
	{
		return false;
	}
	const reflect::HDataNode node = tree.GetRoot();
	return !node.IsNull() && (node.AsBool().has_value() || node.AsInt64().has_value() || node.AsDouble().has_value());
}

// What ToYaml does with a quoted scalar yaml-cpp would write plain as a boolean or number.
enum class ERetypedText : uint8
{
	Refuse,   // a raw subtree: its reader would get another type back
	Keep,     // a reference: its reader takes every value as text, whatever it spells (a row key `true`)
};

// A tree node as a yaml-cpp node: what WriteSubtree and WriteAssetRef store. False with Error set for what yaml-cpp
// would not give back: text it would alter (IsYamlStorable), a quoted scalar it would write plain and read as another
// type (unless Retyped keeps it), a Raw node.
bool ToYaml (reflect::HDataNode Node, YAML::Node& Out, FString& Error, ERetypedText Retyped = ERetypedText::Refuse)
{
	switch (Node.GetKind())
	{
		case reflect::EDataNodeKind::Null:
			Out = YAML::Node(YAML::NodeType::Null);
			return true;

		case reflect::EDataNodeKind::Scalar:
		{
			const FStringView text = Node.GetText();
			if (Node.GetScalarStyle() == reflect::EScalarStyle::Plain && Node.IsNull())
			{
				Out = YAML::Node(YAML::NodeType::Null);
				return true;
			}
			if (!IsYamlStorable(text))
			{
				Error = "text cannot be stored in YAML (invalid UTF-8 or a noncharacter)";
				return false;
			}
			if (Retyped == ERetypedText::Refuse && Node.GetScalarStyle() != reflect::EScalarStyle::Plain && WouldReadAsBoolOrNumber(text))
			{
				Error = FString::Format("the quoted text '{}' would be written plain and read back as a number or boolean", text);
				return false;
			}
			Out = YAML::Node(text.ToStdString());
			return true;
		}

		case reflect::EDataNodeKind::Sequence:
		{
			Out = YAML::Node(YAML::NodeType::Sequence);
			if (Node.GetCollectionStyle() == reflect::ECollectionStyle::Flow)
			{
				Out.SetStyle(YAML::EmitterStyle::Flow);
			}
			for (uint32 i = 0u; i < Node.GetCount(); ++i)
			{
				YAML::Node item;
				if (!ToYaml(Node.GetValue(i), item, Error, Retyped))
				{
					return false;
				}
				Out.push_back(item);
			}
			return true;
		}

		case reflect::EDataNodeKind::Map:
		{
			Out = YAML::Node(YAML::NodeType::Map);
			if (Node.GetCollectionStyle() == reflect::ECollectionStyle::Flow)
			{
				Out.SetStyle(YAML::EmitterStyle::Flow);
			}
			for (uint32 i = 0u; i < Node.GetCount(); ++i)
			{
				if (!IsYamlStorable(Node.GetKey(i)))
				{
					Error = "a key cannot be stored in YAML (invalid UTF-8 or a noncharacter)";
					return false;
				}
				YAML::Node value;
				if (!ToYaml(Node.GetValue(i), value, Error, Retyped))
				{
					return false;
				}
				Out[Node.GetKey(i).ToStdString()] = value;
			}
			return true;
		}

		case reflect::EDataNodeKind::Raw:
		default:
			Error = "a raw node has no YAML value to store";
			return false;
	}
}
}


// ---------------- CYamlReadArchive ----------------

struct CYamlReadArchive::SFrame
{
	YAML::Node Node;
	EFrame Kind = EFrame::Root;
	bool bPushedPath = false;
	std::vector<std::pair<std::string, YAML::Node>> Entries;   // Map: the entries in source order
};

struct CYamlReadArchive::SState
{
	YAML::Node RootNode;
	TArray<SFrame> Stack;
};

// No cursor until LoadFromFile, LoadFromText or SetRoot, as before: the cursor is a TArray, and constructing an archive
// allocates nothing.
CYamlReadArchive::CYamlReadArchive ()
	: State(std::make_unique<SState>())
{}

CYamlReadArchive::~CYamlReadArchive () = default;

void CYamlReadArchive::Reset (const YAML::Node& Root)
{
	// reset rebinds the handle; operator= would write Root's data into the node the old handle names.
	State->RootNode.reset(Root);
	State->Stack.Clear();
	ResetFieldPath();
	(void)TakeDiagnostics();
	SFrame root;
	root.Node = State->RootNode;
	State->Stack.Add(std::move(root));
}

bool CYamlReadArchive::LoadFromFile (const std::filesystem::path& Path)
{
	Reset(YAML::Node());

	// Read through the UTF-16 path, then parsed as text: YAML::LoadFile takes the file name as
	// narrow text, which the CRT decodes with the process code page.
	const std::optional<FString> text = platform::ReadFileText(Path);
	if (!text)
	{
		return false;
	}

	YAML::Node root;
	try
	{
		root = YAML::Load(text->ToStdString());
	}
	catch (const YAML::Exception&)
	{
		return false;
	}

	Reset(root);
	return State->RootNode.IsDefined() && !State->RootNode.IsNull();
}

bool CYamlReadArchive::LoadFromText (FStringView Text)
{
	Reset(YAML::Node());
	YAML::Node root;
	try
	{
		root = YAML::Load(Text.ToStdString());
	}
	catch (const YAML::Exception&)
	{
		return false;
	}
	Reset(root);
	return State->RootNode.IsDefined() && !State->RootNode.IsNull();
}

void CYamlReadArchive::SetRoot (const YAML::Node& Root)
{
	Reset(Root);
}

const YAML::Node& CYamlReadArchive::Top () const
{
	frt_assert(!State->Stack.IsEmpty());
	return State->Stack[State->Stack.Count() - 1u].Node;
}

YAML::Node CYamlReadArchive::GetChild (FStringView Name) const
{
	const YAML::Node& top = Top();
	if (Name.IsEmpty())
	{
		return top;
	}
	if (!top.IsDefined() || !top.IsMap())
	{
		return YAML::Node(YAML::NodeType::Undefined);
	}
	return top[Name.ToStdString()];
}

void CYamlReadArchive::LocateField (FStringView Name, uint32& OutLine, uint32& OutColumn) const
{
	// Copies of handles, never assignments: a missing key's node is a zombie that operator= throws on.
	const YAML::Node child = GetChild(Name);
	const YAML::Node& top = Top();
	const YAML::Mark mark = child.IsDefined() ? child.Mark() : top.IsDefined() ? top.Mark() : YAML::Mark::null_mark();
	OutLine = ToPosition(mark.line);
	OutColumn = ToPosition(mark.column);
}

template <typename T>
bool CYamlReadArchive::ReadAs (FStringLiteral Name, T& OutValue)
{
	const YAML::Node child = GetChild(Name);
	if (!child.IsDefined() || child.IsNull())
	{
		return false;
	}

	try
	{
		OutValue = child.as<T>();
		return true;
	}
	catch (const YAML::Exception&)
	{
		Report(ESeverity::Error, Name, child.IsScalar() ? FString::Format("the value '{}' cannot be read as this field's type", FStringView(child.Scalar()))
			: FString("expected a scalar"));
		return false;
	}
}

bool CYamlReadArchive::Read (FStringLiteral Name, bool& V)    { return ReadAs(Name, V); }
bool CYamlReadArchive::Read (FStringLiteral Name, int32& V)   { return ReadAs(Name, V); }
bool CYamlReadArchive::Read (FStringLiteral Name, uint32& V)  { return ReadAs(Name, V); }
bool CYamlReadArchive::Read (FStringLiteral Name, int64& V)   { return ReadAs(Name, V); }
bool CYamlReadArchive::Read (FStringLiteral Name, uint64& V)  { return ReadAs(Name, V); }
bool CYamlReadArchive::Read (FStringLiteral Name, float& V)   { return ReadAs(Name, V); }
bool CYamlReadArchive::Read (FStringLiteral Name, double& V)  { return ReadAs(Name, V); }
bool CYamlReadArchive::Read (FStringLiteral Name, FString& V) { return ReadAs(Name, V); }

bool CYamlReadArchive::Has (FStringLiteral Name) const
{
	const YAML::Node child = GetChild(Name);
	return child.IsDefined() && !child.IsNull();
}

bool CYamlReadArchive::Enter (FStringLiteral Name, EFrame Kind, uint32& OutCount)
{
	OutCount = 0u;
	const YAML::Node child = GetChild(Name);
	if (!child.IsDefined() || child.IsNull())
	{
		return false;
	}
	const bool bSequence = Kind == EFrame::Array;
	if (bSequence ? !child.IsSequence() : !child.IsMap())
	{
		// A group that is no map stays quiet, as it always did: the material reader probes groups.
		if (Kind != EFrame::Group)
		{
			Report(ESeverity::Error, Name, bSequence ? "expected a sequence" : "expected a map");
		}
		return false;
	}

	SFrame frame;
	frame.Node = child;
	frame.Kind = Kind;
	if (Kind == EFrame::Map)
	{
		for (const auto& entry : child)
		{
			if (!entry.first.IsScalar())
			{
				Report(ESeverity::Error, Name, "a map key that is not a scalar");
				return false;
			}
			frame.Entries.emplace_back(entry.first.Scalar(), entry.second);
		}
	}
	frame.bPushedPath = !Name.IsEmpty();
	if (frame.bPushedPath)
	{
		PushFieldPath(Name);
	}
	OutCount = static_cast<uint32>(Kind == EFrame::Map ? frame.Entries.size() : child.size());
	State->Stack.Add(std::move(frame));
	return true;
}

void CYamlReadArchive::Leave (EFrame Kind)
{
	frt_assert(State->Stack.Count() > 1u && State->Stack[State->Stack.Count() - 1u].Kind == Kind);
	(void)Kind;
	if (State->Stack.Count() <= 1u)
	{
		return;
	}
	if (State->Stack[State->Stack.Count() - 1u].bPushedPath)
	{
		PopFieldPath();
	}
	State->Stack.RemoveAt(State->Stack.Count() - 1u);
}

bool CYamlReadArchive::BeginGroup (FStringLiteral Name)
{
	uint32 count = 0u;
	return Enter(Name, EFrame::Group, count);
}

void CYamlReadArchive::EndGroup ()
{
	Leave(EFrame::Group);
}

bool CYamlReadArchive::BeginArray (FStringLiteral Name, uint32& OutCount)
{
	return Enter(Name, EFrame::Array, OutCount);
}

void CYamlReadArchive::EndArray ()
{
	Leave(EFrame::Array);
}

bool CYamlReadArchive::BeginMap (FStringLiteral Name, uint32& OutCount)
{
	return Enter(Name, EFrame::Map, OutCount);
}

void CYamlReadArchive::EndMap ()
{
	Leave(EFrame::Map);
}

FStringView CYamlReadArchive::GetKey (uint32 Index) const
{
	// The innermost open map, also from inside one of its entries.
	for (uint32 i = State->Stack.Count(); i > 0u; --i)
	{
		const SFrame& frame = State->Stack[i - 1u];
		if (frame.Kind == EFrame::Map)
		{
			return Index < frame.Entries.size() ? FStringView(frame.Entries[Index].first) : FStringView();
		}
	}
	return FStringView();
}

bool CYamlReadArchive::BeginItem (uint32 Index)
{
	const SFrame& top = State->Stack[State->Stack.Count() - 1u];
	const uint32 count = static_cast<uint32>(top.Kind == EFrame::Map ? top.Entries.size() : top.Node.size());
	if ((top.Kind != EFrame::Array && top.Kind != EFrame::Map) || Index >= count)
	{
		frt_assert(top.Kind == EFrame::Array || top.Kind == EFrame::Map)   // BeginItem belongs inside BeginArray or BeginMap
		Report(ESeverity::Error, {}, FString::Format("no item {} here", Index));
		return false;
	}

	SFrame frame;
	frame.Kind = EFrame::Item;
	frame.bPushedPath = true;
	if (top.Kind == EFrame::Map)
	{
		frame.Node = top.Entries[Index].second;
		PushFieldPath(FStringView(top.Entries[Index].first));
	}
	else
	{
		frame.Node = top.Node[static_cast<size_t>(Index)];
		PushFieldPath(Index);
	}
	State->Stack.Add(std::move(frame));
	return true;
}

void CYamlReadArchive::EndItem ()
{
	Leave(EFrame::Item);
}

bool CYamlReadArchive::ReadBlob (FStringLiteral Name, std::vector<uint8>& Out)
{
	FString text;
	if (!ReadAs(Name, text))
	{
		return false;
	}
	std::vector<uint8> bytes;
	if (!reflect::DecodeBase64(text, bytes))
	{
		Report(ESeverity::Error, Name, "expected bytes in base64 (RFC 4648, padded), found other text");
		return false;
	}
	Out = std::move(bytes);
	return true;
}

bool CYamlReadArchive::ReadSubtree (FStringLiteral Name, reflect::CDataTree& Out)
{
	Out = reflect::CDataTree();
	const YAML::Node child = GetChild(Name);
	if (!child.IsDefined() || child.IsNull())
	{
		return false;
	}
	SDiagnostic error;
	if (!ToTree(child, Out, error))
	{
		AddDiagnostic(std::move(error), Name);
		return false;
	}
	return true;
}

bool CYamlReadArchive::ReadAssetRef (FStringLiteral Name, SArchiveRef& Out)
{
	const YAML::Node child = GetChild(Name);
	if (!child.IsDefined())
	{
		return false;
	}
	if (child.IsNull())
	{
		Out = SArchiveRef {};
		return true;
	}
	reflect::CDataTree tree;
	SDiagnostic error;
	if (!ToTree(child, tree, error) || !reflect::ReadAssetRefNode(tree.GetRoot(), Out, &error))
	{
		AddDiagnostic(std::move(error), Name);
		return false;
	}
	return true;
}


// ---------------- CYamlWriteArchive ----------------

struct CYamlWriteArchive::SFrame
{
	YAML::Node Node;
	EFrame Kind = EFrame::Root;
	uint32 Expected = 0u;
	uint32 Written = 0u;
	bool bKeyPending = false;
	bool bPushedPath = false;
	std::string PendingKey;
};

struct CYamlWriteArchive::SState
{
	YAML::Node RootNode;
	TArray<SFrame> Stack;
};

CYamlWriteArchive::CYamlWriteArchive ()
	: State(std::make_unique<SState>())
{
	State->RootNode = YAML::Node(YAML::NodeType::Map);
	SFrame root;
	root.Node = State->RootNode;
	State->Stack.Add(std::move(root));
}

CYamlWriteArchive::~CYamlWriteArchive () = default;

const YAML::Node& CYamlWriteArchive::GetRoot () const
{
	return State->RootNode;
}

YAML::Node& CYamlWriteArchive::Top ()
{
	frt_assert(!State->Stack.IsEmpty());
	return State->Stack[State->Stack.Count() - 1u].Node;
}

bool CYamlWriteArchive::SaveToText (FString& Out) const
{
	Out = FString();
	if (!Error.IsEmpty())
	{
		return false;
	}

	YAML::Emitter emitter;
	emitter << State->RootNode;
	// The emitter leaves the last line unterminated.
	Out = FStringView(emitter.c_str(), emitter.size()) + "\n";
	return true;
}

bool CYamlWriteArchive::SaveToFile (const std::filesystem::path& Path) const
{
	FString text;
	return SaveToText(text) && platform::WriteFileText(Path, text);
}

void CYamlWriteArchive::Refuse (FStringView Name, FStringView Message)
{
	Report(ESeverity::Error, Name, Message);
	if (Error.IsEmpty())
	{
		const FString path = MakeFieldPath(Name);
		Error = path.IsEmpty() ? FString(Message) : FString::Format("{}: {}", path, Message);
	}
}

FString CYamlWriteArchive::GetSegment (FStringView Name) const
{
	const SFrame& top = State->Stack[State->Stack.Count() - 1u];
	switch (top.Kind)
	{
		case EFrame::Array:
			return FString::Format("{}", top.Written);
		case EFrame::Map:
			return FString(FStringView(top.PendingKey));
		case EFrame::Root:
		case EFrame::Group:
		default:
			return FString(Name);
	}
}

bool CYamlWriteArchive::BeginValue (FStringView Name)
{
	// A misuse is reported where the value would have gone ("Items.0", "Modes.Burst").
	const FString segment = GetSegment(Name);
	SFrame& top = State->Stack[State->Stack.Count() - 1u];
	switch (top.Kind)
	{
		case EFrame::Root:
		case EFrame::Group:
			if (Name.IsEmpty())
			{
				Refuse(segment, "a value of a group needs a name (\"\" names an array item or a map entry's value)");
				return false;
			}
			{
				// Through a const node: the non-const operator[] would insert the key.
				const YAML::Node& map = top.Node;
				if (map[Name.ToStdString()].IsDefined())
				{
					Refuse(segment, FString::Format("the key '{}' is in the map already", Name));
					return false;
				}
			}
			return true;

		case EFrame::Array:
			if (!Name.IsEmpty())
			{
				Refuse(segment, FString::Format("an array item has no name: write it with \"\", not '{}'", Name));
				return false;
			}
			++top.Written;
			return true;

		case EFrame::Map:
			if (!Name.IsEmpty() || !top.bKeyPending)
			{
				Refuse(segment, !Name.IsEmpty() ? FString::Format("a map entry's value is written with \"\" after its Key, not as '{}'", Name)
					: FString("a map entry's value needs its Key first"));
				return false;
			}
			top.bKeyPending = false;
			return true;
	}
	return false;
}

YAML::Node CYamlWriteArchive::Store (FStringView Name, const YAML::Node& Value)
{
	SFrame& top = State->Stack[State->Stack.Count() - 1u];
	switch (top.Kind)
	{
		case EFrame::Array:
			top.Node.push_back(Value);
			// Re-fetch through the parent so the node returned is the actual subtree, not a detached copy.
			return top.Node[top.Node.size() - 1u];
		case EFrame::Map:
			top.Node[top.PendingKey] = Value;
			return top.Node[top.PendingKey];
		case EFrame::Root:
		case EFrame::Group:
		default:
		{
			const std::string key = Name.ToStdString();
			top.Node[key] = Value;
			return top.Node[key];
		}
	}
}

template <typename T>
void CYamlWriteArchive::Put (FStringLiteral Name, const T& Value)
{
	if (!BeginValue(Name))
	{
		return;
	}
	SFrame& top = State->Stack[State->Stack.Count() - 1u];
	switch (top.Kind)
	{
		case EFrame::Array:
			top.Node.push_back(Value);
			break;
		case EFrame::Map:
			top.Node[top.PendingKey] = Value;
			break;
		case EFrame::Root:
		case EFrame::Group:
		default:
			top.Node[Name.CStr()] = Value;
			break;
	}
}

void CYamlWriteArchive::Write (FStringLiteral Name, bool V)   { Put(Name, V); }
void CYamlWriteArchive::Write (FStringLiteral Name, int32 V)  { Put(Name, V); }
void CYamlWriteArchive::Write (FStringLiteral Name, uint32 V) { Put(Name, V); }
void CYamlWriteArchive::Write (FStringLiteral Name, int64 V)  { Put(Name, static_cast<long long>(V)); }
void CYamlWriteArchive::Write (FStringLiteral Name, uint64 V) { Put(Name, static_cast<unsigned long long>(V)); }
void CYamlWriteArchive::Write (FStringLiteral Name, float V)  { Put(Name, V); }

void CYamlWriteArchive::Write (FStringLiteral Name, double V)
{
	FString text;
	reflect::AppendCanonicalNumber(text, V);
	Put(Name, text.ToStdString());
}

void CYamlWriteArchive::Write (FStringLiteral Name, FStringView V)
{
	if (!IsYamlStorable(V))
	{
		Refuse(GetSegment(Name), "text cannot be stored in YAML (invalid UTF-8 or a noncharacter)");
		return;
	}
	Put(Name, V.ToStdString());
}

void CYamlWriteArchive::Open (FStringLiteral Name, EFrame Kind, uint32 Count, bool bFlow)
{
	const FString segment = GetSegment(Name);
	if (!BeginValue(Name))
	{
		return;
	}
	YAML::Node child(Kind == EFrame::Array ? YAML::NodeType::Sequence : YAML::NodeType::Map);
	if (bFlow)
	{
		child.SetStyle(YAML::EmitterStyle::Flow);
	}
	SFrame frame;
	frame.Node = Store(Name, child);
	frame.Kind = Kind;
	frame.Expected = Count;
	frame.bPushedPath = !segment.IsEmpty();
	if (frame.bPushedPath)
	{
		PushFieldPath(segment);
	}
	State->Stack.Add(std::move(frame));
}

void CYamlWriteArchive::Close (EFrame Kind)
{
	if (State->Stack.Count() <= 1u || State->Stack[State->Stack.Count() - 1u].Kind != Kind)
	{
		Refuse({}, "an End without its Begin");
		return;
	}
	const SFrame& top = State->Stack[State->Stack.Count() - 1u];
	if (top.Kind == EFrame::Map && top.bKeyPending)
	{
		Refuse({}, FString::Format("the key '{}' has no value", FStringView(top.PendingKey)));
	}
	if ((top.Kind == EFrame::Array || top.Kind == EFrame::Map) && top.Written != top.Expected)
	{
		Refuse({}, FString::Format("{} {} written, {} declared", top.Written, top.Kind == EFrame::Array ? "items" : "entries", top.Expected));
	}
	if (top.bPushedPath)
	{
		PopFieldPath();
	}
	State->Stack.RemoveAt(State->Stack.Count() - 1u);
}

void CYamlWriteArchive::BeginGroup (FStringLiteral Name)
{
	Open(Name, EFrame::Group, 0u, false);
}

void CYamlWriteArchive::BeginGroupFlow (FStringLiteral Name)
{
	Open(Name, EFrame::Group, 0u, true);
}

void CYamlWriteArchive::EndGroup ()
{
	Close(EFrame::Group);
}

void CYamlWriteArchive::BeginArray (FStringLiteral Name, uint32 Count)
{
	Open(Name, EFrame::Array, Count, false);
}

void CYamlWriteArchive::EndArray ()
{
	Close(EFrame::Array);
}

void CYamlWriteArchive::BeginMap (FStringLiteral Name, uint32 Count)
{
	Open(Name, EFrame::Map, Count, false);
}

void CYamlWriteArchive::EndMap ()
{
	Close(EFrame::Map);
}

void CYamlWriteArchive::Key (FStringView Key)
{
	SFrame& top = State->Stack[State->Stack.Count() - 1u];
	if (top.Kind != EFrame::Map)
	{
		Refuse({}, FString::Format("Key('{}') outside a map begun with BeginMap", Key));
		return;
	}
	if (top.bKeyPending)
	{
		Refuse({}, FString::Format("the key '{}' has no value before the key '{}'", FStringView(top.PendingKey), Key));
		return;
	}
	if (Key.IsEmpty() || !IsYamlStorable(Key))
	{
		Refuse({}, Key.IsEmpty() ? FString("an empty key") : FString("a key that cannot be stored in YAML (invalid UTF-8 or a noncharacter)"));
		return;
	}
	const std::string key = Key.ToStdString();
	// Through a const node: the non-const operator[] would insert the key.
	const YAML::Node& map = top.Node;
	if (map[key].IsDefined())
	{
		Refuse(Key, FString::Format("the key '{}' is in the map already", Key));
		return;
	}
	++top.Written;
	top.bKeyPending = true;
	top.PendingKey = key;
}

void CYamlWriteArchive::WriteBlob (FStringLiteral Name, std::span<const uint8> Bytes)
{
	FString text;
	reflect::AppendBase64(text, Bytes);
	Put(Name, text.ToStdString());
}

void CYamlWriteArchive::WriteSubtree (FStringLiteral Name, reflect::HDataNode Node)
{
	const FString segment = GetSegment(Name);
	YAML::Node value;
	FString error;
	if (!Node)
	{
		value = YAML::Node(YAML::NodeType::Null);
	}
	else if (!ToYaml(Node, value, error))
	{
		Refuse(segment, error);
		return;
	}
	if (BeginValue(Name))
	{
		Store(Name, value);
	}
}

void CYamlWriteArchive::WriteAssetRef (FStringLiteral Name, const SArchiveRef& Ref)
{
	const FString segment = GetSegment(Name);
	reflect::CDataTreeBuilder builder;
	reflect::CDataTree tree;
	FString error;
	if (!reflect::WriteAssetRefNode(builder, Ref, &error))
	{
		Refuse(segment, error);
		return;
	}
	YAML::Node value;
	if (!builder.Finish(tree) || !ToYaml(tree.GetRoot(), value, error, ERetypedText::Keep))
	{
		Refuse(segment, error.IsEmpty() ? FString("the reference cannot be stored") : error);
		return;
	}
	if (BeginValue(Name))
	{
		Store(Name, value);
	}
}
}
