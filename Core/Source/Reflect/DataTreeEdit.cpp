#include "Reflect/DataTreeEdit.h"

#include "Diagnostics/Diagnostics.h"


namespace frt::reflect
{
namespace
{
[[nodiscard]] bool ParseIndex (FStringView Segment, uint32& Out) noexcept
{
	if (Segment.IsEmpty() || Segment.Len() > 9u)
	{
		return false;
	}
	uint32 value = 0u;
	for (const char ch : Segment)
	{
		if (ch < '0' || ch > '9')
		{
			return false;
		}
		value = value * 10u + static_cast<uint32>(ch - '0');
	}
	Out = value;
	return true;
}
}


CDataTreeEdit::CDataTreeEdit () noexcept = default;

CDataTreeEdit::CDataTreeEdit (const CDataTree& Source)
{
	Reset(Source);
}

CDataTreeEdit::~CDataTreeEdit () = default;
CDataTreeEdit::CDataTreeEdit (const CDataTreeEdit& Other) = default;
CDataTreeEdit::CDataTreeEdit (CDataTreeEdit&& Other) noexcept = default;
CDataTreeEdit& CDataTreeEdit::operator= (const CDataTreeEdit& Other) = default;
CDataTreeEdit& CDataTreeEdit::operator= (CDataTreeEdit&& Other) noexcept = default;

void CDataTreeEdit::Reset (const CDataTree& Source)
{
	Nodes.clear();
	Root = InvalidNode;
	if (!Source.IsEmpty())
	{
		Nodes.reserve(Source.GetNodeCount());
		Root = Import(Source.GetRoot());
	}
}

uint32 CDataTreeEdit::ResetToMap ()
{
	Nodes.clear();
	Root = AddNode(EDataNodeKind::Map, static_cast<uint8>(ECollectionStyle::Block), 0u, 0u);
	return Root;
}

bool CDataTreeEdit::IsEmpty () const noexcept
{
	return Root == InvalidNode;
}

uint32 CDataTreeEdit::GetRoot () const noexcept
{
	return Root;
}

SDataNodeRef CDataTreeEdit::Ref (uint32 Node) noexcept
{
	return SDataNodeRef { this, Node };
}

uint32 CDataTreeEdit::GetIdCount () const noexcept
{
	return static_cast<uint32>(Nodes.size());
}

const CDataTreeEdit::SNode* CDataTreeEdit::Live (uint32 Node) const noexcept
{
	return Node < Nodes.size() && Nodes[Node].bAlive ? &Nodes[Node] : nullptr;
}

CDataTreeEdit::SNode* CDataTreeEdit::LiveMap (uint32 Node) noexcept
{
	return Node < Nodes.size() && Nodes[Node].bAlive && Nodes[Node].Kind == EDataNodeKind::Map ? &Nodes[Node] : nullptr;
}

CDataTreeEdit::SNode* CDataTreeEdit::LiveSequence (uint32 Node) noexcept
{
	return Node < Nodes.size() && Nodes[Node].bAlive && Nodes[Node].Kind == EDataNodeKind::Sequence
		? &Nodes[Node]
		: nullptr;
}

uint32 CDataTreeEdit::AddNode (EDataNodeKind Kind, uint8 Style, uint32 Line, uint32 Column)
{
	SNode node;
	node.Kind = Kind;
	node.Style = Style;
	node.Line = Line;
	node.Column = Column;
	Nodes.push_back(std::move(node));
	return static_cast<uint32>(Nodes.size() - 1u);
}

uint32 CDataTreeEdit::Import (HDataNode Source)
{
	const EDataNodeKind kind = Source.GetKind();
	uint8 style = 0u;
	if (kind == EDataNodeKind::Scalar)
	{
		style = static_cast<uint8>(Source.GetScalarStyle());
	}
	else if (kind == EDataNodeKind::Map || kind == EDataNodeKind::Sequence)
	{
		style = static_cast<uint8>(Source.GetCollectionStyle());
	}
	const uint32 id = AddNode(kind, style, Source.GetLine(), Source.GetColumn());
	if (kind == EDataNodeKind::Scalar || kind == EDataNodeKind::Raw)
	{
		Nodes[id].Text = FString(Source.GetText());
	}
	else if (kind == EDataNodeKind::Map || kind == EDataNodeKind::Sequence)
	{
		const uint32 count = Source.GetCount();
		std::vector<SEntry> children;
		children.reserve(count);
		for (uint32 i = 0u; i < count; ++i)
		{
			const SDataChild child = Source.GetChild(i);
			SEntry entry;
			entry.Key = FString(child.Key);
			entry.KeyLine = child.KeyLine;
			entry.KeyColumn = child.KeyColumn;
			entry.Value = Import(child.Value);
			children.push_back(std::move(entry));
		}
		Nodes[id].Children = std::move(children);
	}
	return id;
}

void CDataTreeEdit::Kill (uint32 Node) noexcept
{
	std::vector<uint32> pending { Node };
	while (!pending.empty())
	{
		const uint32 id = pending.back();
		pending.pop_back();
		if (id >= Nodes.size() || !Nodes[id].bAlive)
		{
			continue;
		}
		SNode& node = Nodes[id];
		node.bAlive = false;
		for (const SEntry& child : node.Children)
		{
			pending.push_back(child.Value);
		}
		node.Children.clear();
		DropIndex(node);
		node.Text = FString();
	}
}

bool CDataTreeEdit::IsValid (uint32 Node) const noexcept
{
	return Live(Node) != nullptr;
}

EDataNodeKind CDataTreeEdit::GetKind (uint32 Node) const noexcept
{
	const SNode* node = Live(Node);
	return node != nullptr ? node->Kind : EDataNodeKind::Null;
}

bool CDataTreeEdit::IsNull (uint32 Node) const noexcept
{
	const SNode* node = Live(Node);
	if (node == nullptr)
	{
		return false;
	}
	if (node->Kind == EDataNodeKind::Null)
	{
		return true;
	}
	if (node->Kind != EDataNodeKind::Scalar || node->Style != static_cast<uint8>(EScalarStyle::Plain))
	{
		return false;
	}
	const FStringView text = node->Text.View();
	return text.IsEmpty() || text == "~" || text == "null";
}

EScalarStyle CDataTreeEdit::GetScalarStyle (uint32 Node) const noexcept
{
	const SNode* node = Live(Node);
	return node != nullptr && node->Kind == EDataNodeKind::Scalar
		? static_cast<EScalarStyle>(node->Style)
		: EScalarStyle::Plain;
}

ECollectionStyle CDataTreeEdit::GetCollectionStyle (uint32 Node) const noexcept
{
	const SNode* node = Live(Node);
	return node != nullptr && (node->Kind == EDataNodeKind::Map || node->Kind == EDataNodeKind::Sequence)
		? static_cast<ECollectionStyle>(node->Style)
		: ECollectionStyle::Block;
}

FStringView CDataTreeEdit::GetText (uint32 Node) const noexcept
{
	const SNode* node = Live(Node);
	return node != nullptr && (node->Kind == EDataNodeKind::Scalar || node->Kind == EDataNodeKind::Raw)
		? node->Text.View()
		: FStringView();
}

uint32 CDataTreeEdit::GetLine (uint32 Node) const noexcept
{
	const SNode* node = Live(Node);
	return node != nullptr ? node->Line : 0u;
}

uint32 CDataTreeEdit::GetColumn (uint32 Node) const noexcept
{
	const SNode* node = Live(Node);
	return node != nullptr ? node->Column : 0u;
}

uint32 CDataTreeEdit::GetCount (uint32 Node) const noexcept
{
	const SNode* node = Live(Node);
	return node != nullptr ? static_cast<uint32>(node->Children.size()) : 0u;
}

FStringView CDataTreeEdit::GetKey (uint32 Node, uint32 Index) const noexcept
{
	const SNode* node = Live(Node);
	return node != nullptr && node->Kind == EDataNodeKind::Map && Index < node->Children.size()
		? node->Children[Index].Key.View()
		: FStringView();
}

uint32 CDataTreeEdit::GetValue (uint32 Node, uint32 Index) const noexcept
{
	const SNode* node = Live(Node);
	return node != nullptr && Index < node->Children.size() ? node->Children[Index].Value : InvalidNode;
}

size_t CDataTreeEdit::HashKey (FStringView Key) noexcept
{
	return std::hash<FStringView> {}(Key);
}

void CDataTreeEdit::DropIndex (const SNode& Map) noexcept
{
	Map.KeyIndex.clear();
	Map.bIndexed = false;
}

std::optional<uint32> CDataTreeEdit::FindKeyIndex (uint32 Map, FStringView Key) const noexcept
{
	const SNode* node = Live(Map);
	if (node == nullptr || node->Kind != EDataNodeKind::Map)
	{
		return std::nullopt;
	}
	if (node->Children.size() > IndexMinEntries)
	{
		if (!node->bIndexed)
		{
			node->KeyIndex.clear();
			node->KeyIndex.reserve(node->Children.size());
			for (uint32 i = 0u; i < node->Children.size(); ++i)
			{
				node->KeyIndex.emplace(HashKey(node->Children[i].Key.View()), i);
			}
			node->bIndexed = true;
		}
		const auto [first, last] = node->KeyIndex.equal_range(HashKey(Key));
		for (auto it = first; it != last; ++it)
		{
			if (node->Children[it->second].Key.View() == Key)
			{
				return it->second;
			}
		}
		return std::nullopt;
	}
	for (uint32 i = 0u; i < node->Children.size(); ++i)
	{
		if (node->Children[i].Key.View() == Key)
		{
			return i;
		}
	}
	return std::nullopt;
}

uint32 CDataTreeEdit::FindChild (uint32 Map, FStringView Key) const noexcept
{
	const std::optional<uint32> index = FindKeyIndex(Map, Key);
	return index ? Nodes[Map].Children[*index].Value : InvalidNode;
}

uint32 CDataTreeEdit::Find (uint32 Node, FStringView Path) const noexcept
{
	uint32 current = Live(Node) != nullptr ? Node : InvalidNode;
	FStringView rest = Path;
	while (current != InvalidNode && !rest.IsEmpty())
	{
		const uint32 dot = rest.Find('.');
		const FStringView segment = dot == FStringView::NotFound ? rest : rest.Left(dot);
		rest = dot == FStringView::NotFound ? FStringView() : rest.RightChop(dot + 1u);
		const SNode& node = Nodes[current];
		if (node.Kind == EDataNodeKind::Map)
		{
			current = FindChild(current, segment);
		}
		else if (node.Kind == EDataNodeKind::Sequence)
		{
			uint32 index = 0u;
			current =
				ParseIndex(segment, index) && index < node.Children.size() ? node.Children[index].Value : InvalidNode;
		}
		else
		{
			current = InvalidNode;
		}
	}
	return current;
}

std::optional<CDataTree> CDataTreeEdit::ScalarTree (uint32 Node) const
{
	const SNode* node = Live(Node);
	if (node == nullptr || node->Kind != EDataNodeKind::Scalar)
	{
		return std::nullopt;
	}
	CDataTreeBuilder builder(1u);
	CDataTree tree;
	if (!builder.Scalar(node->Text.View(), static_cast<EScalarStyle>(node->Style), node->Line, node->Column)
		|| !builder.Finish(tree))
	{
		return std::nullopt;
	}
	return tree;
}

std::optional<bool> CDataTreeEdit::AsBool (uint32 Node, SDiagnostic* OutError) const
{
	const std::optional<CDataTree> tree = ScalarTree(Node);
	return tree ? tree->GetRoot().AsBool(OutError) : HDataNode().AsBool(OutError);
}

std::optional<int64> CDataTreeEdit::AsInt64 (uint32 Node, SDiagnostic* OutError) const
{
	const std::optional<CDataTree> tree = ScalarTree(Node);
	return tree ? tree->GetRoot().AsInt64(OutError) : HDataNode().AsInt64(OutError);
}

std::optional<double> CDataTreeEdit::AsDouble (uint32 Node, SDiagnostic* OutError) const
{
	const std::optional<CDataTree> tree = ScalarTree(Node);
	return tree ? tree->GetRoot().AsDouble(OutError) : HDataNode().AsDouble(OutError);
}

uint32 CDataTreeEdit::PlaceInMap (uint32 Map, FStringView Key, uint32 Value)
{
	// Key may point into a node's text: copy it before anything moves.
	const FString key(Key);
	if (const std::optional<uint32> index = FindKeyIndex(Map, key.View()))
	{
		SEntry& entry = Nodes[Map].Children[*index];
		const uint32 old = entry.Value;
		entry.Value = Value;
		Kill(old);
		return Value;
	}
	SNode& map = Nodes[Map];
	SEntry entry;
	entry.Key = key;
	entry.Value = Value;
	map.Children.push_back(std::move(entry));
	if (map.bIndexed)
	{
		map.KeyIndex.emplace(HashKey(key.View()), static_cast<uint32>(map.Children.size() - 1u));
	}
	return Value;
}

uint32 CDataTreeEdit::PlaceInSequence (uint32 Sequence, uint32 Value)
{
	SEntry entry;
	entry.Value = Value;
	Nodes[Sequence].Children.push_back(std::move(entry));
	return Value;
}

uint32 CDataTreeEdit::SetScalar (uint32 Map, FStringView Key, FStringView Text, EScalarStyle Style)
{
	if (LiveMap(Map) == nullptr)
	{
		return InvalidNode;
	}
	FString text(Text);
	const FString key(Key);
	const uint32 id = AddNode(EDataNodeKind::Scalar, static_cast<uint8>(Style), 0u, 0u);
	Nodes[id].Text = std::move(text);
	return PlaceInMap(Map, key.View(), id);
}

uint32 CDataTreeEdit::SetNull (uint32 Map, FStringView Key)
{
	if (LiveMap(Map) == nullptr)
	{
		return InvalidNode;
	}
	const FString key(Key);
	return PlaceInMap(Map, key.View(), AddNode(EDataNodeKind::Null, 0u, 0u, 0u));
}

uint32 CDataTreeEdit::SetMap (uint32 Map, FStringView Key, ECollectionStyle Style)
{
	if (LiveMap(Map) == nullptr)
	{
		return InvalidNode;
	}
	const FString key(Key);
	return PlaceInMap(Map, key.View(), AddNode(EDataNodeKind::Map, static_cast<uint8>(Style), 0u, 0u));
}

uint32 CDataTreeEdit::SetSequence (uint32 Map, FStringView Key, ECollectionStyle Style)
{
	if (LiveMap(Map) == nullptr)
	{
		return InvalidNode;
	}
	const FString key(Key);
	return PlaceInMap(Map, key.View(), AddNode(EDataNodeKind::Sequence, static_cast<uint8>(Style), 0u, 0u));
}

uint32 CDataTreeEdit::SetSubtree (uint32 Map, FStringView Key, HDataNode Source)
{
	if (LiveMap(Map) == nullptr || !Source.IsValid())
	{
		return InvalidNode;
	}
	const FString key(Key);
	return PlaceInMap(Map, key.View(), Import(Source));
}

uint32 CDataTreeEdit::SetSubtree (uint32 Map, FStringView Key, uint32 SourceNode)
{
	CDataTree copy;
	if (LiveMap(Map) == nullptr || !FinishSubtree(SourceNode, copy))
	{
		return InvalidNode;
	}
	return SetSubtree(Map, Key, copy.GetRoot());
}

bool CDataTreeEdit::Remove (uint32 Map, FStringView Key)
{
	const std::optional<uint32> index = FindKeyIndex(Map, Key);
	return index && RemoveAt(Map, *index);
}

bool CDataTreeEdit::Rename (uint32 Map, FStringView Key, FStringView NewKey)
{
	if (LiveMap(Map) == nullptr || NewKey.IsEmpty())
	{
		return false;
	}
	const FString newKey(NewKey);
	const std::optional<uint32> index = FindKeyIndex(Map, Key);
	if (!index || FindKeyIndex(Map, newKey.View()))
	{
		return false;
	}
	SNode& map = Nodes[Map];
	SEntry& entry = map.Children[*index];
	if (map.bIndexed)
	{
		const auto [first, last] = map.KeyIndex.equal_range(HashKey(entry.Key.View()));
		for (auto it = first; it != last; ++it)
		{
			if (it->second == *index)
			{
				map.KeyIndex.erase(it);
				break;
			}
		}
		map.KeyIndex.emplace(HashKey(newKey.View()), *index);
	}
	entry.Key = newKey;
	entry.KeyLine = 0u;
	entry.KeyColumn = 0u;
	return true;
}

uint32 CDataTreeEdit::AppendScalar (uint32 Sequence, FStringView Text, EScalarStyle Style)
{
	if (LiveSequence(Sequence) == nullptr)
	{
		return InvalidNode;
	}
	FString text(Text);
	const uint32 id = AddNode(EDataNodeKind::Scalar, static_cast<uint8>(Style), 0u, 0u);
	Nodes[id].Text = std::move(text);
	return PlaceInSequence(Sequence, id);
}

uint32 CDataTreeEdit::AppendNull (uint32 Sequence)
{
	return LiveSequence(Sequence) != nullptr
		? PlaceInSequence(Sequence, AddNode(EDataNodeKind::Null, 0u, 0u, 0u))
		: InvalidNode;
}

uint32 CDataTreeEdit::AppendMap (uint32 Sequence, ECollectionStyle Style)
{
	return LiveSequence(Sequence) != nullptr
		? PlaceInSequence(Sequence, AddNode(EDataNodeKind::Map, static_cast<uint8>(Style), 0u, 0u))
		: InvalidNode;
}

uint32 CDataTreeEdit::AppendSequence (uint32 Sequence, ECollectionStyle Style)
{
	return LiveSequence(Sequence) != nullptr
		? PlaceInSequence(Sequence, AddNode(EDataNodeKind::Sequence, static_cast<uint8>(Style), 0u, 0u))
		: InvalidNode;
}

uint32 CDataTreeEdit::AppendSubtree (uint32 Sequence, HDataNode Source)
{
	return LiveSequence(Sequence) != nullptr && Source.IsValid()
		? PlaceInSequence(Sequence, Import(Source))
		: InvalidNode;
}

uint32 CDataTreeEdit::AppendSubtree (uint32 Sequence, uint32 SourceNode)
{
	CDataTree copy;
	if (LiveSequence(Sequence) == nullptr || !FinishSubtree(SourceNode, copy))
	{
		return InvalidNode;
	}
	return AppendSubtree(Sequence, copy.GetRoot());
}

uint32 CDataTreeEdit::SetSubtreeAt (uint32 Node, uint32 Index, HDataNode Source)
{
	const SNode* node = Live(Node);
	if (node == nullptr || Index >= node->Children.size() || !Source.IsValid())
	{
		return InvalidNode;
	}
	const uint32 value = Import(Source);
	const uint32 old = Nodes[Node].Children[Index].Value;
	Nodes[Node].Children[Index].Value = value;
	Kill(old);
	return value;
}

bool CDataTreeEdit::RemoveAt (uint32 Node, uint32 Index)
{
	const SNode* node = Live(Node);
	if (node == nullptr || Index >= node->Children.size())
	{
		return false;
	}
	std::vector<SEntry>& children = Nodes[Node].Children;
	const uint32 value = children[Index].Value;
	children.erase(children.begin() + Index);
	DropIndex(Nodes[Node]);   // every later entry moved
	Kill(value);
	return true;
}

bool CDataTreeEdit::Clear (uint32 Node)
{
	const SNode* node = Live(Node);
	if (node == nullptr || (node->Kind != EDataNodeKind::Map && node->Kind != EDataNodeKind::Sequence))
	{
		return false;
	}
	std::vector<SEntry> children = std::move(Nodes[Node].Children);
	Nodes[Node].Children.clear();
	DropIndex(Nodes[Node]);
	for (const SEntry& child : children)
	{
		Kill(child.Value);
	}
	return true;
}

bool CDataTreeEdit::SetEntryOrder (uint32 Node, std::span<const uint32> Order)
{
	const SNode* node = Live(Node);
	if (node == nullptr || Order.size() != node->Children.size())
	{
		return false;
	}
	std::vector<bool> seen(Order.size(), false);
	for (const uint32 index : Order)
	{
		if (index >= Order.size() || seen[index])
		{
			return false;
		}
		seen[index] = true;
	}
	std::vector<SEntry>& children = Nodes[Node].Children;
	std::vector<SEntry> ordered;
	ordered.reserve(children.size());
	for (const uint32 index : Order)
	{
		ordered.push_back(std::move(children[index]));
	}
	children = std::move(ordered);
	DropIndex(Nodes[Node]);
	return true;
}

bool CDataTreeEdit::SetScalarText (uint32 Node, FStringView Text, EScalarStyle Style)
{
	const SNode* node = Live(Node);
	if (node == nullptr || node->Kind != EDataNodeKind::Scalar)
	{
		return false;
	}
	FString text(Text);
	Nodes[Node].Text = std::move(text);
	Nodes[Node].Style = static_cast<uint8>(Style);
	return true;
}

bool CDataTreeEdit::SetCollectionStyle (uint32 Node, ECollectionStyle Style)
{
	const SNode* node = Live(Node);
	if (node == nullptr || (node->Kind != EDataNodeKind::Map && node->Kind != EDataNodeKind::Sequence))
	{
		return false;
	}
	Nodes[Node].Style = static_cast<uint8>(Style);
	return true;
}

bool CDataTreeEdit::Emit (uint32 Node, CDataTreeBuilder& Builder) const
{
	const SNode& node = Nodes[Node];
	switch (node.Kind)
	{
		case EDataNodeKind::Null: return Builder.Null(node.Line, node.Column);
		case EDataNodeKind::Scalar:
			return Builder.Scalar(node.Text.View(), static_cast<EScalarStyle>(node.Style), node.Line, node.Column);
		case EDataNodeKind::Raw: return Builder.Raw(node.Text.View(), node.Line, node.Column);
		case EDataNodeKind::Map:
		{
			if (!Builder.BeginMap(node.Line, node.Column, static_cast<ECollectionStyle>(node.Style)))
			{
				return false;
			}
			for (const SEntry& entry : node.Children)
			{
				if (!Builder.Key(entry.Key.View(), entry.KeyLine, entry.KeyColumn) || !Emit(entry.Value, Builder))
				{
					return false;
				}
			}
			return Builder.End();
		}
		case EDataNodeKind::Sequence:
		{
			if (!Builder.BeginSequence(node.Line, node.Column, static_cast<ECollectionStyle>(node.Style)))
			{
				return false;
			}
			for (const SEntry& entry : node.Children)
			{
				if (!Emit(entry.Value, Builder))
				{
					return false;
				}
			}
			return Builder.End();
		}
	}
	return false;
}

bool CDataTreeEdit::FinishSubtree (uint32 Node, CDataTree& Out, SDiagnostic* OutError) const
{
	Out = CDataTree();
	if (Live(Node) == nullptr)
	{
		if (OutError != nullptr)
		{
			OutError->Severity = ESeverity::Error;
			OutError->Message = FString("no such node in the tree being edited");
		}
		return false;
	}
	CDataTreeBuilder builder;
	if (!Emit(Node, builder))
	{
		(void)builder.Finish(Out, OutError);
		Out = CDataTree();
		return false;
	}
	return builder.Finish(Out, OutError);
}

bool CDataTreeEdit::Finish (CDataTree& Out, SDiagnostic* OutError) const
{
	if (Root == InvalidNode)
	{
		Out = CDataTree();
		return true;
	}
	return FinishSubtree(Root, Out, OutError);
}

CDataTree CDataTreeEdit::Finish () const
{
	CDataTree tree;
	(void)Finish(tree);
	return tree;
}
}
