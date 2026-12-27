// RewriteReferences (Assets/Meta/ReferenceRewriter.h; design §4.4), on trees alone: a reference changes only where a change
// means it, says all that its new target is, in the canonical order of its keys, and everything beside it stays - the order
// of the keys, keys that no reference has, what a `$note` holds; two assets can change places; a hint is refreshed and never
// added; what a change may mean and cannot be told is named. Over every YAML asset of the engine and both templates: with no
// change, and with each of its references changed and changed back, the writer's bytes are the file's own.
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include "Assets/Archive.h"
#include "Assets/AssetId.h"
#include "Assets/Meta/ReferenceRewriter.h"
#include "Assets/Pipeline/Importers/DocumentImporter.h"
#include "Containers/String.h"
#include "EnginePaths.h"
#include "Platform/Platform.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeArchive.h"
#include "Reflect/DataTreeEdit.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/DocumentIO.h"

using namespace frt;
using namespace frt::assets;


namespace
{
constexpr FStringLiteral kRock = "5c0e1d2f3a4b4c5d8e9f0a1b2c3d4e5f";
constexpr FStringLiteral kSand = "6d1f2e3a4b5c4d6e9f0a1b2c3d4e5f60";
constexpr FStringLiteral kMoss = "7e2a3f4b5c6d4e7f8a0b1c2d3e4f5061";

[[nodiscard]] SGuid GuidOf (FStringView Text)
{
	return SGuid::Parse(Text).value_or(SGuid {});
}

[[nodiscard]] reflect::CDataTree Parse (FStringView Text)
{
	reflect::CDataTree tree;
	SDiagnostic error;
	EXPECT_TRUE(reflect::ParseYaml(Text, tree, &error)) << error.Message.CStr() << "\n" << FString(Text).CStr();
	return tree;
}

// How a writer reads the document at Root (ReadDocumentForWrite); not routed: a meta, or a type of a game.
[[nodiscard]] SDocumentRoute RouteOf (reflect::HDataNode Root)
{
	const reflect::HDataNode type = Root.FindChild("$type");
	const reflect::HDataNode rowType = Root.FindChild("$rowType");
	return RouteDocument(type ? type.GetText() : FStringView(), rowType ? rowType.GetText() : FStringView());
}

// The bytes a document gets; one of no known type has every key as read, so that its order shows.
[[nodiscard]] FString Emit (const reflect::CDataTree& Tree, reflect::TypeId Type = reflect::InvalidTypeId)
{
	FString text;
	SDiagnostic error;
	EXPECT_TRUE(reflect::EmitDocument(Tree, Type, text, &error)) << error.Message.CStr();
	return text;
}


struct Rewritten_D
{
	bool bChanged = false;
	FString Text;
	std::vector<FString> Left;
};


[[nodiscard]] Rewritten_D Rewrite (
	const reflect::CDataTree& Tree,
	std::span<const ReferenceChange_D> Changes,
	reflect::TypeId Type = reflect::InvalidTypeId)
{
	reflect::CDataTreeEdit edit(Tree);
	Rewritten_D result;
	result.bChanged = RewriteReferences(edit, Changes, result.Left);
	result.Text = Emit(edit.Finish(), Type);
	return result;
}

// Every well-formed reference of Node's tree.
void CollectReferences (reflect::HDataNode Node, std::vector<SArchiveRef>& Out)
{
	if (SArchiveRef ref; Node.IsMap() && Node.FindChild("$asset") && reflect::ReadAssetRefNode(Node, ref))
	{
		Out.push_back(std::move(ref));
	}
	if (Node.IsMap() || Node.IsSequence())
	{
		for (uint32 i = 0u; i < Node.GetCount(); ++i)
		{
			CollectReferences(Node.GetChild(i).Value, Out);
		}
	}
}
}


TEST(ReferenceRewriter, EveryYamlAssetOfTheThreeRootsIsTheSameAfterNoChangeAndAfterAChangeAndItsReverse)
{
	const std::filesystem::path engine = paths::GetEngineDir();
	uint32 files = 0u;
	uint32 references = 0u;
	uint32 ofGames = 0u;
	for (const std::filesystem::path& root : {
		engine / "Core" / "Content", engine / "Templates" / "Blank" / "Content",
		engine / "Templates" / "Demo" / "Content"
	})
	{
		std::error_code ec;
		for (std::filesystem::recursive_directory_iterator it(root, ec), end; it != end; it.increment(ec))
		{
			const std::filesystem::path extension = it->path().extension();
			if (!it->is_regular_file() || (extension != ".frt" && extension != ".meta" && extension != ".yml"))
			{
				continue;
			}
			const FString name = FString::FromPath(it->path());
			const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(it->path());
			ASSERT_TRUE(bytes.has_value()) << name.CStr();
			const FStringView text(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size()));
			const reflect::CDataTree tree = Parse(text);
			const SDocumentRoute route = RouteOf(tree.GetRoot());
			const reflect::TypeId type = route.IsRouted() ? route.Type : reflect::InvalidTypeId;
			// Without its game's module nobody can lay out a document of a game's type as its file has it.
			const bool bOfGame = extension == ".frt" && route.bUnknownName;
			const FString first = bOfGame ? Emit(tree, type) : FString(text);
			++files;
			ofGames += bOfGame ? 1u : 0u;

			const Rewritten_D nothing = Rewrite(tree, {}, type);
			EXPECT_FALSE(nothing.bChanged) << name.CStr();
			EXPECT_EQ(nothing.Text, first) << name.CStr() << ": the file's own bytes";
			const ReferenceChange_D elsewhere =
				ReferenceChange_D::OfAsset(GuidOf(kRock), GuidOf(kSand), "/Project/A.png");
			const Rewritten_D untouched = Rewrite(tree, { &elsewhere, 1u }, type);
			EXPECT_FALSE(untouched.bChanged) << name.CStr();
			EXPECT_EQ(untouched.Text, first) << name.CStr();

			std::vector<SArchiveRef> refs;
			CollectReferences(tree.GetRoot(), refs);
			references += static_cast<uint32>(refs.size());
			std::set<SAssetId> seen;
			std::vector<ReferenceChange_D> there;
			std::vector<ReferenceChange_D> back;
			FString expected = first;
			for (const SArchiveRef& ref : refs)
			{
				if (!ref.IsNull() && seen.insert(ref.Id).second)
				{
					SArchiveRef other = ref;
					other.Id.Guid = MakeDerivedGuid(ref.Id.Guid, "reference-rewriter-test", "other");
					there.push_back(ReferenceChange_D::OfReference(ref.Id, other));
					back.push_back(ReferenceChange_D::OfReference(other.Id, ref));
					expected = expected.Replace(
						FString::Format("$asset: {}", ref.Id.Guid.ToString()),
						FString::Format("$asset: {}", other.Id.Guid.ToString()));
				}
			}
			const Rewritten_D changed = Rewrite(tree, there, type);
			EXPECT_EQ(changed.bChanged, !there.empty()) << name.CStr();
			EXPECT_EQ(changed.Text, expected) << name.CStr() << ": only the GUIDs change";
			EXPECT_TRUE(changed.Left.empty()) << name.CStr();
			EXPECT_EQ(Rewrite(Parse(changed.Text), back, type).Text, first) << name.CStr();
		}
		EXPECT_FALSE(ec) << FString::FromPath(root).CStr();
	}
	std::printf("[ files %u, of a game's types %u, references %u ]\n", files, ofGames, references);
	EXPECT_GE(files - ofGames, 100u) << "a walk that finds few found the wrong place";
	EXPECT_GE(references, 50u);
}

TEST(ReferenceRewriter, AReferenceSaysAllThatItsNewTargetIsAndNothingBesideItChanges)
{
	const reflect::CDataTree tree = Parse(FString::Format(
		"$type: X\nZebra: 1\nA: {{ $asset: {0}, path: /Project/Rock.png }}\n"
		"B:\n  - {{ $asset: {0}, sub: \"variant:Linear\", path: /Project/Rock.png, weight: 3 }}\n"
		"C: {{ $asset: {0}, row: Old, path: /Project/Rock.png }}\nApple: 2\n",
		kRock));
	const SAssetId main { GuidOf(kRock), 0u };
	const SArchiveRef linear = SArchiveRef::MakeSub(GuidOf(kRock), "variant:Linear");
	const SArchiveRef row = SArchiveRef::MakeRow(GuidOf(kRock), "Old");

	// The asset itself becomes a sub-asset of another, the sub-asset the asset itself, the row another with a pin.
	const ReferenceChange_D changes[] = {
		ReferenceChange_D::OfReference(main, SArchiveRef::MakeSub(GuidOf(kSand), "mesh:Body", "/Project/Sand.glb")),
		ReferenceChange_D::OfReference(linear.Id, SArchiveRef::MakeAsset(GuidOf(kMoss), "/Project/Moss.png")),
		ReferenceChange_D::OfReference(
			row.Id, SArchiveRef::MakeRow(GuidOf(kRock), "New", "/Project/Rows.frt", row.Id.SubId)),
	};
	const Rewritten_D result = Rewrite(tree, changes);
	EXPECT_TRUE(result.bChanged);
	EXPECT_TRUE(result.Left.empty());
	EXPECT_EQ(
		result.Text,
		Emit(Parse(FString::Format(
			"$type: X\nZebra: 1\nA: {{ $asset: {1}, sub: \"mesh:Body\", path: /Project/Sand.glb }}\n"
			"B:\n  - {{ $asset: {2}, path: /Project/Moss.png, weight: 3 }}\n"
			"C: {{ $asset: {0}, row: New, id: ${3:016x}, path: /Project/Rows.frt }}\nApple: 2\n",
			kRock, kSand, kMoss, row.Id.SubId))));

	// The same changes asked of the result change nothing: none of its references is one that they mean.
	EXPECT_FALSE(Rewrite(Parse(result.Text), changes).bChanged);
}

TEST(ReferenceRewriter, ANoteKeepsWhatItSaysAndAGuidThatIsNoReferencesStays)
{
	const FString text = FString::Format(
		"$type: X\n$note: \"see {0}\"\nText: {0}\nInner:\n  $note: {{ $asset: {0} }}\n  Ref: {{ $asset: {0} }}\n",
		kRock);
	const ReferenceChange_D change = ReferenceChange_D::OfAsset(GuidOf(kRock), GuidOf(kSand));
	const Rewritten_D result = Rewrite(Parse(text), { &change, 1u });
	EXPECT_TRUE(result.bChanged);
	EXPECT_EQ(
		result.Text,
		Emit(Parse(
			text.Replace(FString::Format("Ref: {{ $asset: {}", kRock), FString::Format("Ref: {{ $asset: {}", kSand)))));
}

TEST(ReferenceRewriter, TwoAssetsChangePlacesAndTheChangeOfAReferenceComesBeforeTheOneOfItsAsset)
{
	const reflect::CDataTree tree = Parse(FString::Format(
		"$type: X\nA: {{ $asset: {0}, sub: \"mesh:Body\" }}\nB: {{ $asset: {1} }}\nC: {{ $asset: {0} }}\n", kRock,
		kSand));
	const ReferenceChange_D swap[] = {
		ReferenceChange_D::OfAsset(GuidOf(kRock), GuidOf(kSand)),
		ReferenceChange_D::OfAsset(GuidOf(kSand), GuidOf(kRock)),
		ReferenceChange_D::OfAsset(GuidOf(kSand), GuidOf(kMoss)),   // the first one of an asset counts
		ReferenceChange_D::OfReference(SAssetId { GuidOf(kRock), 0u }, SArchiveRef::MakeAsset(GuidOf(kMoss))),
	};
	const Rewritten_D result = Rewrite(tree, swap);
	EXPECT_EQ(
		result.Text,
		Emit(Parse(FString::Format(
			"$type: X\nA: {{ $asset: {1}, sub: \"mesh:Body\" }}\nB: {{ $asset: {0} }}\nC: {{ $asset: {2} }}\n", kRock,
			kSand, kMoss))));
	EXPECT_TRUE(result.Left.empty());
}

TEST(ReferenceRewriter, AHintIsRefreshedWhereThereIsOneAndNeverAdded)
{
	const reflect::CDataTree tree = Parse(FString::Format(
		"$type: X\nA: {{ $asset: {0}, path: /Project/Old.png }}\nB: {{ $asset: {0} }}\n"
		"C: {{ $asset: {0}, sub: \"variant:Linear\", path: /Project/Old.png }}\n",
		kRock));
	const ReferenceChange_D fresh = ReferenceChange_D::OfAsset(GuidOf(kRock), GuidOf(kRock), "/Project/New.png");
	const Rewritten_D result = Rewrite(tree, { &fresh, 1u });
	EXPECT_TRUE(result.bChanged);
	EXPECT_EQ(result.Text, Emit(tree).Replace("Old.png", "New.png"));
	EXPECT_FALSE(Rewrite(Parse(result.Text), { &fresh, 1u }).bChanged) << "it says so already";

	// With another GUID and no path the hint stays: it names the file that the reference meant.
	const ReferenceChange_D guidOnly = ReferenceChange_D::OfAsset(GuidOf(kRock), GuidOf(kSand));
	EXPECT_EQ(Rewrite(tree, { &guidOnly, 1u }).Text, Emit(tree).Replace(kRock, kSand));

	// A hint that is no text cannot be refreshed: the GUID changes, and the reference is named.
	const reflect::CDataTree list = Parse(FString::Format(
		"$type: X\nA: {{ $asset: {0}, path: [ /Project/Old.png ] }}\nB: {{ $asset: {0}, path: /Project/Old.png }}\n"
		"C: {{ $asset: {0}, path: null }}\n",
		kRock));
	const ReferenceChange_D both = ReferenceChange_D::OfAsset(GuidOf(kRock), GuidOf(kSand), "/Project/New.png");
	const Rewritten_D named = Rewrite(list, { &both, 1u });
	EXPECT_EQ(named.Left, std::vector<FString> { FString("A") });
	EXPECT_EQ(
		named.Text,
		Emit(Parse(FString::Format(
			"$type: X\nA: {{ $asset: {0}, path: [ /Project/Old.png ] }}\nB: {{ $asset: {0}, path: /Project/New.png }}\n"
			"C: {{ $asset: {0}, path: null }}\n",
			kSand))));
	EXPECT_TRUE(Rewrite(list, { &guidOnly, 1u }).Left.empty()) << "no new hint was asked for";
}

TEST(ReferenceRewriter, AReferenceThatAChangeMayMeanAndThatCannotBeReadIsLeftAndNamed)
{
	const reflect::CDataTree tree = Parse(FString::Format(
		"$type: X\nGood: {{ $asset: {0} }}\nList:\n  - {{ Bad: {{ $asset: {0}, sub: \"mesh:Body\", row: Rifle }} }}\n"
		"Other: {{ $asset: {1}, sub: \"mesh:Body\", row: Rifle }}\n",
		kRock, kSand));
	const ReferenceChange_D exact =
		ReferenceChange_D::OfReference(SAssetId { GuidOf(kRock), 0u }, SArchiveRef::MakeAsset(GuidOf(kMoss)));
	const Rewritten_D result = Rewrite(tree, { &exact, 1u });
	EXPECT_TRUE(result.bChanged) << "the good one changes";
	EXPECT_EQ(result.Left, std::vector<FString> { FString("List.0.Bad") });
	EXPECT_EQ(
		result.Text,
		Emit(tree).Replace(
			FString::Format("Good: {{ $asset: {}", kRock), FString::Format("Good: {{ $asset: {}", kMoss)));

	// A change of the whole asset asks for no part, so it can take that one too.
	const ReferenceChange_D whole = ReferenceChange_D::OfAsset(GuidOf(kRock), GuidOf(kMoss));
	const Rewritten_D all = Rewrite(tree, { &whole, 1u });
	EXPECT_TRUE(all.Left.empty());
	EXPECT_EQ(all.Text, Emit(tree).Replace(kRock, kMoss));

	// To nothing: no reference says so, and a dangling one is not this function's to make.
	const ReferenceChange_D null = ReferenceChange_D::OfReference(SAssetId { GuidOf(kRock), 0u }, SArchiveRef {});
	const Rewritten_D none = Rewrite(tree, { &null, 1u });
	EXPECT_FALSE(none.bChanged);
	EXPECT_EQ(none.Left, (std::vector<FString> { FString("Good"), FString("List.0.Bad") }));
}
