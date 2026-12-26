#include "Reflect/DataTreeArchive.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <optional>

#include "Asserts.h"
#include "Unicode/Ascii.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/CanonicalEmitter.h"


namespace frt::reflect
{
namespace
{
constexpr FStringLiteral AssetKey = "$asset";
constexpr FStringLiteral SubKey = "sub";
constexpr FStringLiteral RowKey = "row";
constexpr FStringLiteral IdKey = "id";
constexpr FStringLiteral PathKey = "path";

// "$" and 16 hex digits.
constexpr uint32 NativeIdTextLength = 17u;

constexpr char Base64Alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

// The value of a base64 symbol, or -1.
int32 DecodeBase64Symbol (char Ch) noexcept
{
	if (Ch >= 'A' && Ch <= 'Z')
	{
		return Ch - 'A';
	}
	if (Ch >= 'a' && Ch <= 'z')
	{
		return Ch - 'a' + 26;
	}
	if (Ch >= '0' && Ch <= '9')
	{
		return Ch - '0' + 52;
	}
	if (Ch == '+')
	{
		return 62;
	}
	if (Ch == '/')
	{
		return 63;
	}
	return -1;
}

// "$" and 16 hex digits (either case), as a SubId: 0 becomes 1, as MakeSubId does, so no reference names the main asset
// through a native id.
std::optional<uint64> ParseNativeId (FStringView Text) noexcept
{
	if (Text.Len() != NativeIdTextLength || Text[0] != '$')
	{
		return std::nullopt;
	}
	const FStringView digits = Text.RightChop(1u);
	for (uint32 i = 0u; i < digits.Len(); ++i)
	{
		if (!ascii::IsHexDigit(digits[i]))
		{
			return std::nullopt;
		}
	}
	const std::optional<uint64> value = digits.ToUInt64(16u);
	if (!value)
	{
		return std::nullopt;
	}
	return *value != 0u ? *value : 1u;
}

FString FormatNativeId (uint64 Id)
{
	return FString::Format("${:016x}", Id);
}

FString FormatValueForMessage (FStringView Text)
{
	return FString::Format("'{}'", Text);
}

void FillError (SDiagnostic* OutError, HDataNode At, FStringView FieldPath, FStringView Message)
{
	if (OutError != nullptr)
	{
		*OutError = SDiagnostic {};
		OutError->Severity = ESeverity::Error;
		OutError->Line = At.GetLine();
		OutError->Column = At.GetColumn();
		OutError->FieldPath = FString(FieldPath);
		OutError->Message = FString(Message);
	}
}

// An importer label's shape, "kind:name": never a native id's '$'.
bool IsSubLabel (FStringView Text) noexcept
{
	return !Text.StartsWith('$') && Text.Contains(':');
}

// The id of a row with the key "": no row has it (§4.3: a key has one character at least), so a SubId equal to it can
// only be a row reference that lost its key (MakeRow with an empty one), and no writer or reader takes it as a native id.
uint64 GetEmptyRowKeyId ()
{
	return assets::MakeSubId("row:");
}

// Whether Ref is one ReadAssetRefNode could give back, so a writer may write it; OutError says why not.
bool ValidateAssetRef (const assets::SArchiveRef& Ref, FString* OutError)
{
	const auto fail = [OutError] (FString Message)
	{
		if (OutError != nullptr)
		{
			*OutError = std::move(Message);
		}
		return false;
	};

	if (Ref.IsNull())
	{
		return true;
	}
	if (!Ref.Sub.IsEmpty() && !Ref.Row.IsEmpty())
	{
		return fail("a reference has 'sub' or 'row', not both");
	}
	for (const auto& [key, text] :
		{ std::pair { SubKey, &Ref.Sub }, std::pair { RowKey, &Ref.Row }, std::pair { PathKey, &Ref.Path } })
	{
		if (!text->IsValidUtf8())
		{
			return fail(FString::Format("the reference's '{}' is not valid UTF-8", key));
		}
	}
	if (!Ref.Path.IsEmpty() && !assets::IsWellFormedMountPath(Ref.Path))
	{
		return fail(FString::Format("the path hint {} is not a mount path", FormatValueForMessage(Ref.Path)));
	}
	if (Ref.IsRow())
	{
		if (Ref.Id.SubId == 0u)
		{
			return fail(FString::Format("the row reference '{}' has no id", Ref.Row));
		}
		return true;
	}
	if (!Ref.Sub.IsEmpty())
	{
		if (!IsSubLabel(Ref.Sub))
		{
			return fail(FString::Format(
				"the sub-asset {} is no label (kind:name); a native id goes in Id.SubId alone",
				FormatValueForMessage(Ref.Sub)));
		}
		if (assets::MakeSubId(Ref.Sub) != Ref.Id.SubId)
		{
			return fail(FString::Format(
				"the sub-asset {} does not name the reference's SubId {}", FormatValueForMessage(Ref.Sub),
				FormatNativeId(Ref.Id.SubId)));
		}
		return true;
	}
	if (Ref.Id.SubId == GetEmptyRowKeyId())
	{
		return fail("the reference names a row without a key (a row key is not empty)");
	}
	return true;
}

template <typename T>
FString FormatInteger (T Value)
{
	char buffer[32] = {};
	const std::to_chars_result result = std::to_chars(buffer, buffer + sizeof(buffer), Value);
	return FString(FStringView(buffer, static_cast<uint32>(result.ptr - buffer)));
}
}


void AppendBase64 (FString& Out, std::span<const uint8> Bytes)
{
	size_t i = 0u;
	for (; i + 3u <= Bytes.size(); i += 3u)
	{
		const uint32 group = (uint32(Bytes[i]) << 16u) | (uint32(Bytes[i + 1u]) << 8u) | uint32(Bytes[i + 2u]);
		Out.AppendChar(Base64Alphabet[(group >> 18u) & 63u]);
		Out.AppendChar(Base64Alphabet[(group >> 12u) & 63u]);
		Out.AppendChar(Base64Alphabet[(group >> 6u) & 63u]);
		Out.AppendChar(Base64Alphabet[group & 63u]);
	}
	const size_t rest = Bytes.size() - i;
	if (rest == 1u)
	{
		const uint32 group = uint32(Bytes[i]) << 16u;
		Out.AppendChar(Base64Alphabet[(group >> 18u) & 63u]);
		Out.AppendChar(Base64Alphabet[(group >> 12u) & 63u]);
		Out.Append("==");
	}
	else if (rest == 2u)
	{
		const uint32 group = (uint32(Bytes[i]) << 16u) | (uint32(Bytes[i + 1u]) << 8u);
		Out.AppendChar(Base64Alphabet[(group >> 18u) & 63u]);
		Out.AppendChar(Base64Alphabet[(group >> 12u) & 63u]);
		Out.AppendChar(Base64Alphabet[(group >> 6u) & 63u]);
		Out.AppendChar('=');
	}
}

bool DecodeBase64 (FStringView Text, std::vector<uint8>& Out)
{
	Out.clear();
	if (Text.Len() % 4u != 0u)
	{
		return false;
	}
	Out.reserve(Text.Len() / 4u * 3u);
	for (uint32 i = 0u; i < Text.Len(); i += 4u)
	{
		const bool bLast = i + 4u == Text.Len();
		// Padding: only in the last group, as its last one or two symbols.
		uint32 padding = 0u;
		if (bLast && Text[i + 3u] == '=')
		{
			padding = Text[i + 2u] == '=' ? 2u : 1u;
		}
		int32 symbols[4] = {};
		for (uint32 j = 0u; j < 4u - padding; ++j)
		{
			symbols[j] = DecodeBase64Symbol(Text[i + j]);
			if (symbols[j] < 0)
			{
				Out.clear();
				return false;
			}
		}
		const uint32 group =
			(uint32(symbols[0]) << 18u) | (uint32(symbols[1]) << 12u) | (uint32(symbols[2]) << 6u) | uint32(symbols[3]);
		// The bits padding leaves unused must be zero: "Zh==" is no second spelling of "Zg==".
		if ((padding == 1u && (group & 0xFFu) != 0u) || (padding == 2u && (group & 0xFFFFu) != 0u))
		{
			Out.clear();
			return false;
		}
		Out.push_back(static_cast<uint8>(group >> 16u));
		if (padding < 2u)
		{
			Out.push_back(static_cast<uint8>(group >> 8u));
		}
		if (padding < 1u)
		{
			Out.push_back(static_cast<uint8>(group));
		}
	}
	return true;
}


bool ReadAssetRefNode (HDataNode Node, assets::SArchiveRef& Out, SDiagnostic* OutError)
{
	if (!Node)
	{
		FillError(OutError, Node, {}, "expected a reference, found nothing");
		return false;
	}
	if (Node.IsNull())
	{
		Out = assets::SArchiveRef {};
		return true;
	}
	if (!Node.IsMap())
	{
		FillError(OutError, Node, {}, "a reference is a map with $asset, or null");
		return false;
	}
	const HDataNode guidNode = Node.FindChild(AssetKey);
	if (!guidNode)
	{
		FillError(OutError, Node, {}, "the map has no $asset: it is no reference");
		return false;
	}
	if (guidNode.IsNull())
	{
		Out = assets::SArchiveRef {};
		return true;
	}

	// A key's text: nullopt when absent or null; false from bOk when present and no scalar.
	bool bOk = true;
	const auto getText = [&] (FStringLiteral Key) -> std::optional<FStringView>
	{
		const HDataNode value = Node.FindChild(Key);
		if (!value || value.IsNull())
		{
			return std::nullopt;
		}
		if (!value.IsScalar())
		{
			if (bOk)
			{
				FillError(OutError, value, Key, FString::Format("the reference's '{}' is not text", Key));
			}
			bOk = false;
			return std::nullopt;
		}
		return value.GetText();
	};

	const std::optional<FStringView> guidText = getText(AssetKey);
	const std::optional<FStringView> sub = getText(SubKey);
	const std::optional<FStringView> row = getText(RowKey);
	const std::optional<FStringView> pin = getText(IdKey);
	const std::optional<FStringView> hint = getText(PathKey);
	if (!bOk || !guidText)
	{
		return false;
	}

	const std::optional<assets::SGuid> guid = assets::SGuid::Parse(*guidText);
	if (!guid || !guid->IsValid())
	{
		FillError(
			OutError, guidNode, AssetKey,
			FString::Format("{} is not an asset GUID (32 hex digits)", FormatValueForMessage(*guidText)));
		return false;
	}

	assets::SArchiveRef ref;
	ref.Id.Guid = *guid;
	if (sub && row)
	{
		FillError(OutError, Node, {}, "the reference has both 'sub' and 'row'");
		return false;
	}
	if (pin && !row)
	{
		FillError(OutError, Node.FindChild(IdKey), IdKey, "the reference has an 'id' pin but no 'row'");
		return false;
	}
	if (sub)
	{
		if (IsSubLabel(*sub))
		{
			ref.Id.SubId = assets::MakeSubId(*sub);
			ref.Sub = FString(*sub);
		}
		else
		{
			// A native id: Id.SubId alone, so "$3F9C..." and "$3f9c..." are one reference, and its text comes back lowercase.
			const std::optional<uint64> nativeId = ParseNativeId(*sub);
			if (!nativeId)
			{
				FillError(
					OutError, Node.FindChild(SubKey), SubKey,
					FString::Format(
						"the sub-asset {} is neither a label (kind:name) nor $ and 16 hex digits",
						FormatValueForMessage(*sub)));
				return false;
			}
			if (*nativeId == GetEmptyRowKeyId())
			{
				FillError(
					OutError, Node.FindChild(SubKey), SubKey,
					FString::Format("the sub-asset {} is the id of a row without a key", FormatValueForMessage(*sub)));
				return false;
			}
			ref.Id.SubId = *nativeId;
		}
	}
	else if (row)
	{
		if (row->IsEmpty())
		{
			FillError(OutError, Node.FindChild(RowKey), RowKey, "the row key is empty");
			return false;
		}
		if (pin)
		{
			const std::optional<uint64> pinned = ParseNativeId(*pin);
			if (!pinned)
			{
				FillError(
					OutError, Node.FindChild(IdKey), IdKey,
					FString::Format("the row id {} is not $ and 16 hex digits", FormatValueForMessage(*pin)));
				return false;
			}
			ref.Id.SubId = *pinned;
		}
		else
		{
			ref.Id.SubId = assets::MakeSubId(FString::Format("row:{}", *row));
		}
		ref.Row = FString(*row);
	}
	if (hint)
	{
		if (!assets::IsWellFormedMountPath(*hint))
		{
			FillError(
				OutError, Node.FindChild(PathKey), PathKey,
				FString::Format("the path hint {} is not a mount path", FormatValueForMessage(*hint)));
			return false;
		}
		ref.Path = FString(*hint);
	}
	Out = std::move(ref);
	return true;
}

bool WriteAssetRefNode (CDataTreeBuilder& Builder, const assets::SArchiveRef& Ref, FString* OutError)
{
	if (!ValidateAssetRef(Ref, OutError))
	{
		return false;
	}
	if (Ref.IsNull())
	{
		return Builder.Null(0u, 0u);
	}

	bool bOk = Builder.BeginMap(0u, 0u, ECollectionStyle::Flow);
	bOk = bOk && Builder.Key(AssetKey, 0u, 0u) && Builder.Scalar(Ref.Id.Guid.ToString(), EScalarStyle::Plain, 0u, 0u);
	if (Ref.IsRow())
	{
		bOk = bOk && Builder.Key(RowKey, 0u, 0u) && Builder.Scalar(Ref.Row, EScalarStyle::DoubleQuoted, 0u, 0u);
		// §4.4: `id` only when the row's id is not the hash of its key (a renamed row's pin).
		if (Ref.Id.SubId != assets::MakeSubId(FString::Format("row:{}", Ref.Row)))
		{
			bOk = bOk && Builder.Key(IdKey, 0u, 0u)
				&& Builder.Scalar(FormatNativeId(Ref.Id.SubId), EScalarStyle::Plain, 0u, 0u);
		}
	}
	else if (!Ref.Sub.IsEmpty())
	{
		bOk = bOk && Builder.Key(SubKey, 0u, 0u) && Builder.Scalar(Ref.Sub, EScalarStyle::DoubleQuoted, 0u, 0u);
	}
	else if (Ref.Id.SubId != 0u)
	{
		bOk = bOk && Builder.Key(SubKey, 0u, 0u)
			&& Builder.Scalar(FormatNativeId(Ref.Id.SubId), EScalarStyle::Plain, 0u, 0u);
	}
	if (!Ref.Path.IsEmpty())
	{
		bOk = bOk && Builder.Key(PathKey, 0u, 0u) && Builder.Scalar(Ref.Path, EScalarStyle::DoubleQuoted, 0u, 0u);
	}
	bOk = bOk && Builder.End();
	return bOk;
}


// ---------------- CTreeReadArchive ----------------

CTreeReadArchive::CTreeReadArchive (HDataNode Root)
{
	Frames.push_back(SFrame { Root, EFrame::Root, false });
}

HDataNode CTreeReadArchive::GetChild (FStringView Name) const noexcept
{
	const HDataNode top = Frames.back().Node;
	if (Name.IsEmpty())
	{
		return top;
	}
	return top.IsMap() ? top.FindChild(Name) : HDataNode();
}

HDataNode CTreeReadArchive::GetValue (FStringView Name) const noexcept
{
	const HDataNode node = GetChild(Name);
	return (node && !node.IsNull()) ? node : HDataNode();
}

void CTreeReadArchive::LocateField (FStringView Name, uint32& OutLine, uint32& OutColumn) const
{
	HDataNode node = GetChild(Name);
	if (!node)
	{
		node = Frames.back().Node;
	}
	OutLine = node.GetLine();
	OutColumn = node.GetColumn();
}

template <typename T, typename TConvert>
bool CTreeReadArchive::ReadScalar (FStringLiteral Name, T& V, TConvert&& Convert)
{
	const HDataNode node = GetValue(Name);
	if (!node)
	{
		return false;
	}
	SDiagnostic error;
	const std::optional<T> value = Convert(node, error);
	if (!value)
	{
		AddDiagnostic(std::move(error), Name);
		return false;
	}
	V = *value;
	return true;
}


namespace
{
// A value of the node's position that the strict read took but the field's type cannot hold.
void SetRangeError (SDiagnostic& Out, HDataNode Node, FStringView Message)
{
	Out = SDiagnostic {};
	Out.Severity = ESeverity::Error;
	Out.Line = Node.GetLine();
	Out.Column = Node.GetColumn();
	Out.Message = FString(Message);
}

template <typename T>
std::optional<T> ReadInteger (HDataNode Node, SDiagnostic& Error, FStringLiteral TypeName)
{
	const std::optional<int64> value = Node.AsInt64(&Error);
	if (!value)
	{
		return std::nullopt;
	}
	if (*value < static_cast<int64>(std::numeric_limits<T>::min())
		|| *value > static_cast<int64>(std::numeric_limits<T>::max()))
	{
		SetRangeError(
			Error, Node,
			FString::Format(
				"the integer {} is outside the range of {} ({}..{})", *value, TypeName, std::numeric_limits<T>::min(),
				std::numeric_limits<T>::max()));
		return std::nullopt;
	}
	return static_cast<T>(*value);
}
}


bool CTreeReadArchive::Read (FStringLiteral Name, bool& V)
{
	return ReadScalar(Name, V, [] (HDataNode Node, SDiagnostic& Error) { return Node.AsBool(&Error); });
}

bool CTreeReadArchive::Read (FStringLiteral Name, int32& V)
{
	return ReadScalar(
		Name, V, [] (HDataNode Node, SDiagnostic& Error) { return ReadInteger<int32>(Node, Error, "int32"); });
}

bool CTreeReadArchive::Read (FStringLiteral Name, uint32& V)
{
	return ReadScalar(
		Name, V, [] (HDataNode Node, SDiagnostic& Error) { return ReadInteger<uint32>(Node, Error, "uint32"); });
}

bool CTreeReadArchive::Read (FStringLiteral Name, int64& V)
{
	return ReadScalar(Name, V, [] (HDataNode Node, SDiagnostic& Error) { return Node.AsInt64(&Error); });
}

bool CTreeReadArchive::Read (FStringLiteral Name, uint64& V)
{
	return ReadScalar(Name, V, [] (HDataNode Node, SDiagnostic& Error) -> std::optional<uint64>
	{
		// Past int64's maximum the strict read gives up, so a plain run of digits is read here; anything else gets
		// the strict read's verdict.
		if (Node.IsScalar() && Node.GetScalarStyle() == EScalarStyle::Plain)
		{
			const FStringView text = Node.GetText();
			const FStringView digits = text.StartsWith('+') ? text.RightChop(1u) : text;
			if (!digits.IsEmpty()
				&& std::all_of(digits.begin(), digits.end(), [] (char Ch) { return Ch >= '0' && Ch <= '9'; }))
			{
				if (const std::optional<uint64> value = digits.ToUInt64())
				{
					return value;
				}
				SetRangeError(
					Error, Node,
					FString::Format(
						"the integer '{}' is outside the range of uint64 (0..{})", text,
						std::numeric_limits<uint64>::max()));
				return std::nullopt;
			}
		}
		// What else the strict read takes ("-0", "-00", a negative number): the value decides.
		const std::optional<int64> value = Node.AsInt64(&Error);
		if (!value)
		{
			return std::nullopt;
		}
		if (*value < 0)
		{
			SetRangeError(
				Error, Node,
				FString::Format(
					"the integer {} is outside the range of uint64 (0..{})", *value,
					std::numeric_limits<uint64>::max()));
			return std::nullopt;
		}
		return static_cast<uint64>(*value);
	});
}

bool CTreeReadArchive::Read (FStringLiteral Name, float& V)
{
	return ReadScalar(Name, V, [] (HDataNode Node, SDiagnostic& Error) -> std::optional<float>
	{
		// The strict read decides what is a number; a finite one is then converted from its text straight to float,
		// never through double: double rounding could miss the float the shortest text names (a float field's writer
		// prints the shortest text that reads back as the same float, and 3.4028235e+38 is FLT_MAX, above it as a
		// double).
		const std::optional<double> value = Node.AsDouble(&Error);
		if (!value)
		{
			return std::nullopt;
		}
		if (!std::isfinite(*value))
		{
			return static_cast<float>(*value);
		}
		const FStringView text = Node.GetText().StartsWith('+') ? Node.GetText().RightChop(1u) : Node.GetText();
		float result = 0.0f;
		const std::from_chars_result parsed =
			std::from_chars(text.GetData(), text.GetData() + text.Len(), result, std::chars_format::general);
		if (parsed.ec != std::errc() || parsed.ptr != text.GetData() + text.Len())
		{
			SetRangeError(
				Error, Node, FString::Format("the number '{}' is outside the range of a float", Node.GetText()));
			return std::nullopt;
		}
		return result;
	});
}

bool CTreeReadArchive::Read (FStringLiteral Name, double& V)
{
	return ReadScalar(Name, V, [] (HDataNode Node, SDiagnostic& Error) { return Node.AsDouble(&Error); });
}

bool CTreeReadArchive::Read (FStringLiteral Name, FString& V)
{
	return ReadScalar(Name, V, [] (HDataNode Node, SDiagnostic& Error) -> std::optional<FString>
	{
		const std::optional<FStringView> text = Node.AsText(&Error);
		return text ? std::optional<FString>(FString(*text)) : std::nullopt;
	});
}

bool CTreeReadArchive::Has (FStringLiteral Name) const
{
	return GetValue(Name).IsValid();
}

bool CTreeReadArchive::Enter (FStringLiteral Name, EFrame Kind, uint32& OutCount)
{
	OutCount = 0u;
	const HDataNode node = GetValue(Name);
	if (!node)
	{
		return false;
	}
	const bool bSequence = Kind == EFrame::Array;
	if (bSequence ? !node.IsSequence() : !node.IsMap())
	{
		Report(ESeverity::Error, Name, bSequence ? "expected a sequence" : "expected a map");
		return false;
	}
	const bool bPush = !Name.IsEmpty();
	if (bPush)
	{
		PushFieldPath(Name);
	}
	Frames.push_back(SFrame { node, Kind, bPush });
	OutCount = node.GetCount();
	return true;
}

void CTreeReadArchive::Leave (EFrame Kind)
{
	frt_assert(Frames.size() > 1u && Frames.back().Kind == Kind)
	(void)Kind;
	if (Frames.size() <= 1u)
	{
		return;
	}
	if (Frames.back().bPushedPath)
	{
		PopFieldPath();
	}
	Frames.pop_back();
}

bool CTreeReadArchive::BeginGroup (FStringLiteral Name)
{
	uint32 count = 0u;
	return Enter(Name, EFrame::Group, count);
}

void CTreeReadArchive::EndGroup ()
{
	Leave(EFrame::Group);
}

bool CTreeReadArchive::BeginArray (FStringLiteral Name, uint32& OutCount)
{
	return Enter(Name, EFrame::Array, OutCount);
}

void CTreeReadArchive::EndArray ()
{
	Leave(EFrame::Array);
}

bool CTreeReadArchive::BeginMap (FStringLiteral Name, uint32& OutCount)
{
	return Enter(Name, EFrame::Map, OutCount);
}

void CTreeReadArchive::EndMap ()
{
	Leave(EFrame::Map);
}

FStringView CTreeReadArchive::GetKey (uint32 Index) const
{
	// The innermost open map, also from inside one of its entries.
	for (auto frame = Frames.rbegin(); frame != Frames.rend(); ++frame)
	{
		if (frame->Kind == EFrame::Map)
		{
			return Index < frame->Node.GetCount() ? frame->Node.GetKey(Index) : FStringView();
		}
	}
	return FStringView();
}

bool CTreeReadArchive::BeginItem (uint32 Index)
{
	const SFrame& top = Frames.back();
	if ((top.Kind != EFrame::Array && top.Kind != EFrame::Map) || Index >= top.Node.GetCount())
	{
		frt_assert(top.Kind == EFrame::Array || top.Kind == EFrame::Map)   // BeginItem belongs inside BeginArray or BeginMap
		Report(ESeverity::Error, {}, FString::Format("no item {} here", Index));
		return false;
	}
	const HDataNode item = top.Node.GetValue(Index);
	if (top.Kind == EFrame::Map)
	{
		PushFieldPath(top.Node.GetKey(Index));
	}
	else
	{
		PushFieldPath(Index);
	}
	Frames.push_back(SFrame { item, EFrame::Item, true });
	return true;
}

void CTreeReadArchive::EndItem ()
{
	Leave(EFrame::Item);
}

bool CTreeReadArchive::ReadBlob (FStringLiteral Name, std::vector<uint8>& Out)
{
	const HDataNode node = GetValue(Name);
	if (!node)
	{
		return false;
	}
	SDiagnostic error;
	const std::optional<FStringView> text = node.AsText(&error);
	if (!text)
	{
		AddDiagnostic(std::move(error), Name);
		return false;
	}
	std::vector<uint8> bytes;
	if (!DecodeBase64(*text, bytes))
	{
		Report(ESeverity::Error, Name, "expected bytes in base64 (RFC 4648, padded), found other text");
		return false;
	}
	Out = std::move(bytes);
	return true;
}

bool CTreeReadArchive::ReadSubtree (FStringLiteral Name, CDataTree& Out)
{
	Out = CDataTree();
	const HDataNode node = GetValue(Name);
	if (!node)
	{
		return false;
	}
	CDataTreeBuilder builder;
	SDiagnostic error;
	if (!builder.Subtree(node) || !builder.Finish(Out, &error))
	{
		AddDiagnostic(std::move(error), Name);
		return false;
	}
	return true;
}

bool CTreeReadArchive::ReadAssetRef (FStringLiteral Name, assets::SArchiveRef& Out)
{
	const HDataNode node = GetChild(Name);
	if (!node)
	{
		return false;
	}
	SDiagnostic error;
	if (!ReadAssetRefNode(node, Out, &error))
	{
		AddDiagnostic(std::move(error), Name);
		return false;
	}
	return true;
}


// ---------------- CTreeWriteArchive ----------------

CTreeWriteArchive::CTreeWriteArchive ()
{
	Builder.BeginMap(0u, 0u);
	Frames.push_back(SFrame {});
}

FString CTreeWriteArchive::GetSegment (FStringView Name) const
{
	const SFrame& top = Frames.back();
	switch (top.Kind)
	{
		case EFrame::Array: return FormatInteger(top.Written);
		case EFrame::Map: return top.PendingKey;
		case EFrame::Root:
		case EFrame::Group:
		default: return FString(Name);
	}
}

void CTreeWriteArchive::Misuse (FStringView Name, FStringView Message)
{
	Report(ESeverity::Error, Name, Message);
	Builder.Fail(Message, 0u, 0u);
}

bool CTreeWriteArchive::BeginValue (FStringView Name)
{
	// A misuse is reported where the value would have gone ("Items.0", "Modes.Burst").
	const FString segment = GetSegment(Name);
	if (bFinished)
	{
		Misuse(segment, "the archive is finished: nothing more is written");
		return false;
	}
	SFrame& top = Frames.back();
	switch (top.Kind)
	{
		case EFrame::Root:
		case EFrame::Group:
			if (Name.IsEmpty())
			{
				Misuse(segment, "a value of a group needs a name (\"\" names an array item or a map entry's value)");
				return false;
			}
			if (!top.Keys.emplace(Name).second)
			{
				Misuse(segment, FString::Format("the key '{}' is in the map already", Name));
				return false;
			}
			return Builder.Key(Name, 0u, 0u);

		case EFrame::Array:
			if (!Name.IsEmpty())
			{
				Misuse(segment, FString::Format("an array item has no name: write it with \"\", not '{}'", Name));
				return false;
			}
			++top.Written;
			return true;

		case EFrame::Map:
			if (!Name.IsEmpty())
			{
				Misuse(
					segment,
					FString::Format("a map entry's value is written with \"\" after its Key, not as '{}'", Name));
				return false;
			}
			if (!top.bKeyPending)
			{
				Misuse(segment, "a map entry's value needs its Key first");
				return false;
			}
			top.bKeyPending = false;
			return true;
	}
	return false;
}

void CTreeWriteArchive::WriteScalar (FStringLiteral Name, FStringView Text, EScalarStyle Style)
{
	const FString segment = GetSegment(Name);
	if (!BeginValue(Name))
	{
		return;
	}
	if (!Text.IsValidUtf8())
	{
		Misuse(segment, "the text is not valid UTF-8");
		return;
	}
	Builder.Scalar(Text, Style, 0u, 0u);
}

void CTreeWriteArchive::Write (FStringLiteral Name, bool V)
{
	WriteScalar(Name, V ? FStringView("true") : FStringView("false"), EScalarStyle::Plain);
}

void CTreeWriteArchive::Write (FStringLiteral Name, int32 V)
{
	WriteScalar(Name, FormatInteger(V), EScalarStyle::Plain);
}

void CTreeWriteArchive::Write (FStringLiteral Name, uint32 V)
{
	WriteScalar(Name, FormatInteger(V), EScalarStyle::Plain);
}

void CTreeWriteArchive::Write (FStringLiteral Name, int64 V)
{
	WriteScalar(Name, FormatInteger(V), EScalarStyle::Plain);
}

void CTreeWriteArchive::Write (FStringLiteral Name, uint64 V)
{
	WriteScalar(Name, FormatInteger(V), EScalarStyle::Plain);
}

void CTreeWriteArchive::Write (FStringLiteral Name, float V)
{
	FString text;
	AppendCanonicalNumber(text, V);
	WriteScalar(Name, text, EScalarStyle::Plain);
}

void CTreeWriteArchive::Write (FStringLiteral Name, double V)
{
	FString text;
	AppendCanonicalNumber(text, V);
	WriteScalar(Name, text, EScalarStyle::Plain);
}

void CTreeWriteArchive::Write (FStringLiteral Name, FStringView V)
{
	WriteScalar(Name, V, EScalarStyle::DoubleQuoted);
}

void CTreeWriteArchive::Open (FStringLiteral Name, EFrame Kind, uint32 Count, ECollectionStyle Style)
{
	const FString segment = GetSegment(Name);
	if (!BeginValue(Name))
	{
		return;
	}
	if (Kind == EFrame::Array)
	{
		Builder.BeginSequence(0u, 0u, Style);
	}
	else
	{
		Builder.BeginMap(0u, 0u, Style);
	}
	SFrame frame;
	frame.Kind = Kind;
	frame.Expected = Count;
	frame.bPushedPath = !segment.IsEmpty();
	if (frame.bPushedPath)
	{
		PushFieldPath(segment);
	}
	Frames.push_back(std::move(frame));
}

void CTreeWriteArchive::Close (EFrame Kind)
{
	if (Frames.size() <= 1u || Frames.back().Kind != Kind)
	{
		Misuse({}, "an End without its Begin");
		return;
	}
	const SFrame& top = Frames.back();
	if (top.Kind == EFrame::Map && top.bKeyPending)
	{
		Misuse({}, FString::Format("the key '{}' has no value", top.PendingKey));
	}
	if ((top.Kind == EFrame::Array || top.Kind == EFrame::Map) && top.Written != top.Expected)
	{
		Misuse(
			{},
			FString::Format(
				"{} {} written, {} declared", top.Written, top.Kind == EFrame::Array ? "items" : "entries",
				top.Expected));
	}
	Builder.End();
	if (top.bPushedPath)
	{
		PopFieldPath();
	}
	Frames.pop_back();
}

void CTreeWriteArchive::BeginGroup (FStringLiteral Name)
{
	Open(Name, EFrame::Group, 0u, ECollectionStyle::Block);
}

void CTreeWriteArchive::BeginGroupFlow (FStringLiteral Name)
{
	Open(Name, EFrame::Group, 0u, ECollectionStyle::Flow);
}

void CTreeWriteArchive::EndGroup ()
{
	Close(EFrame::Group);
}

void CTreeWriteArchive::BeginArray (FStringLiteral Name, uint32 Count)
{
	Open(Name, EFrame::Array, Count, ECollectionStyle::Block);
}

void CTreeWriteArchive::EndArray ()
{
	Close(EFrame::Array);
}

void CTreeWriteArchive::BeginMap (FStringLiteral Name, uint32 Count)
{
	Open(Name, EFrame::Map, Count, ECollectionStyle::Block);
}

void CTreeWriteArchive::EndMap ()
{
	Close(EFrame::Map);
}

void CTreeWriteArchive::Key (FStringView Key)
{
	SFrame& top = Frames.back();
	if (bFinished || top.Kind != EFrame::Map)
	{
		Misuse({}, FString::Format("Key('{}') outside a map begun with BeginMap", Key));
		return;
	}
	if (top.bKeyPending)
	{
		Misuse({}, FString::Format("the key '{}' has no value before the key '{}'", top.PendingKey, Key));
		return;
	}
	if (Key.IsEmpty() || !Key.IsValidUtf8())
	{
		Misuse({}, Key.IsEmpty() ? FString("an empty key") : FString("a key that is not valid UTF-8"));
		return;
	}
	if (!top.Keys.emplace(Key).second)
	{
		Misuse(Key, FString::Format("the key '{}' is in the map already", Key));
		return;
	}
	++top.Written;
	top.bKeyPending = true;
	top.PendingKey = FString(Key);
	Builder.Key(Key, 0u, 0u);
}

void CTreeWriteArchive::WriteBlob (FStringLiteral Name, std::span<const uint8> Bytes)
{
	FString text;
	AppendBase64(text, Bytes);
	// Quoted: base64 can spell a number ("1234"); the emitter drops the quotes where none are needed.
	WriteScalar(Name, text, EScalarStyle::DoubleQuoted);
}

void CTreeWriteArchive::WriteSubtree (FStringLiteral Name, HDataNode Node)
{
	if (!BeginValue(Name))
	{
		return;
	}
	if (!Node)
	{
		Builder.Null(0u, 0u);
		return;
	}
	Builder.Subtree(Node);
}

void CTreeWriteArchive::WriteAssetRef (FStringLiteral Name, const assets::SArchiveRef& Ref)
{
	const FString segment = GetSegment(Name);
	// Checked before anything is written, so a refused reference leaves no half-written value.
	FString error;
	if (!ValidateAssetRef(Ref, &error))
	{
		Misuse(segment, error);
		return;
	}
	if (!BeginValue(Name))
	{
		return;
	}
	(void)WriteAssetRefNode(Builder, Ref);
}

bool CTreeWriteArchive::Finish (CDataTree& Out, SDiagnostic* OutError)
{
	Out = CDataTree();
	if (bFinished)
	{
		Misuse({}, "the archive is finished already");
		if (OutError != nullptr)
		{
			*OutError = SDiagnostic {};
			OutError->Message = "the archive is finished already";
		}
		return false;
	}
	bFinished = true;
	if (Frames.size() != 1u)
	{
		Report(ESeverity::Error, {}, FString::Format("{} groups, arrays or maps are still open", Frames.size() - 1u));
		Builder.Fail("a group, array or map is still open", 0u, 0u);
	}
	else
	{
		Builder.End();
	}
	SDiagnostic error;
	if (!Builder.Finish(Out, &error))
	{
		if (!HasErrors())
		{
			// The builder's own refusal, not reported yet (the archive refuses a duplicate key itself, with its path).
			AddDiagnostic(error, {});
		}
		if (OutError != nullptr)
		{
			*OutError = std::move(error);
		}
		return false;
	}
	return true;
}
}
