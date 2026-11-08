// The archive interfaces (design §15 I18), for the remaining hand-written engine serializers.
//
// What must hold, on every backend (the tree archives over CDataTree, the same tree through the canonical emitter's bytes
// and ParseYaml, and the legacy yaml-cpp archives through yaml-cpp's own text): every kind a serializer writes reads back
// as the same value - bool, int32, uint32, int64, uint64, float and double to the bit (inf, nan, -0, the extremes), text
// whatever it spells, arrays, maps whose keys are data, blobs, raw subtrees and §4.4 references. A value that is present
// but cannot be read as asked is reported with the field path of where the archive was ("FireModes.Burst.RoundsPerMinute")
// and its line and column, and leaves the field as it was; an absent one is not reported. A misuse of the writer fails the
// result instead of writing something else.
//
// IWriteArchive's overload set. Write(bool) is virtual, so it cannot be a template constrained to bool
// (how the engine keeps a bool parameter out of a text overload set): pointer -> bool is a standard
// conversion and beats every user-defined route to FStringView, so text of every spelling needs its own
// overload, and any other pointer must not compile.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "Assets/Archive.h"
#include "Assets/Yaml/YamlArchive.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/CanonicalEmitter.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeArchive.h"
#include "Reflect/DataTreeYaml.h"

using namespace frt;


namespace
{
// What the last Write received, and as which type.
class CRecordingWriteArchive final : public assets::IWriteArchive
{
public:
	using IWriteArchive::Write;
	void Write (FStringLiteral, bool V) override { Last = V ? "bool:true" : "bool:false"; }
	void Write (FStringLiteral, int32 V) override { Last = FString::Format("int32:{}", V); }
	void Write (FStringLiteral, uint32 V) override { Last = FString::Format("uint32:{}", V); }
	void Write (FStringLiteral, int64 V) override { Last = FString::Format("int64:{}", V); }
	void Write (FStringLiteral, uint64 V) override { Last = FString::Format("uint64:{}", V); }
	void Write (FStringLiteral, float V) override { Last = FString::Format("float:{}", V); }
	void Write (FStringLiteral, double V) override { Last = FString::Format("double:{}", V); }
	void Write (FStringLiteral, FStringView V) override { Last = FString::Format("text:{}", V); }
	void BeginGroup (FStringLiteral) override {}
	void EndGroup () override {}
	void BeginArray (FStringLiteral, uint32) override {}
	void EndArray () override {}
	void BeginMap (FStringLiteral, uint32) override {}
	void EndMap () override {}
	void Key (FStringView) override {}
	void WriteBlob (FStringLiteral, std::span<const uint8>) override {}
	void WriteSubtree (FStringLiteral, reflect::HDataNode) override {}
	void WriteAssetRef (FStringLiteral, const assets::SArchiveRef&) override {}

	FString Last;
};

template <typename TArchive, typename TValue>
concept CanWrite = requires (TArchive& Ar, TValue Value) { Ar.Write("key", Value); };

// Text a value may spell, and keys a map may have (at namespace scope: literals in a template trip C7595 on 14.38).
constexpr FStringLiteral ArchiveTexts[] = { "", "plain", "1", "-2.5", "true", "null", "~", " leading", "trailing ", "a: b", "# not a comment",
	"Матеріал", "line\nbreak", "tab\there", "'single' \"double\"", "{ flow }", "[x]", "*alias", "&anchor", "!tag", "$asset" };
constexpr FStringLiteral MapKeys[] = { "Single", "Burst", "a: b", "Ключ", "1", "true" };

constexpr FStringLiteral GuidText = "2d8f1e4a6b3c4d5e8f9a0b1c2d3e4f50";
constexpr FStringLiteral OtherGuidText = "1b2c3d4e5f604182a3b4c5d6e7f80912";

assets::SGuid MakeGuid (FStringView Text)
{
	const std::optional<assets::SGuid> guid = assets::SGuid::Parse(Text);
	EXPECT_TRUE(guid.has_value());
	return guid.value_or(assets::SGuid {});
}

reflect::CDataTree Parse (FStringView Text)
{
	reflect::CDataTree tree;
	SDiagnostic error;
	EXPECT_TRUE(reflect::ParseYaml(Text, tree, &error)) << error.Line << ":" << error.Column << " " << error.Message.CStr();
	return tree;
}

FString Emit (const reflect::CDataTree& Tree)
{
	FString out;
	SDiagnostic error;
	EXPECT_TRUE(reflect::EmitCanonical(Tree, reflect::SEmitPolicy {}, out, &error)) << error.Message.CStr();
	return out;
}

FString DescribeDiagnostics (std::span<const SDiagnostic> Diagnostics)
{
	FString text;
	for (const SDiagnostic& diagnostic : Diagnostics)
	{
		text.Append(FString::Format("{}:{} [{}] {}\n", diagnostic.Line, diagnostic.Column, diagnostic.FieldPath, diagnostic.Message));
	}
	return text;
}


// ---- Backends: write with one archive, read the result with its counterpart ----

// The tree a CTreeWriteArchive built, read as it is.
struct STreeBackend
{
	static constexpr const char* Name = "Tree";

	template <typename TWrite, typename TRead>
	static void RoundTrip (TWrite&& Write, TRead&& Read)
	{
		reflect::CTreeWriteArchive writer;
		Write(writer);
		reflect::CDataTree tree;
		SDiagnostic error;
		ASSERT_TRUE(writer.Finish(tree, &error)) << error.Message.CStr() << "\n" << DescribeDiagnostics(writer.GetDiagnostics()).CStr();
		EXPECT_TRUE(writer.GetDiagnostics().empty()) << DescribeDiagnostics(writer.GetDiagnostics()).CStr();

		reflect::CTreeReadArchive reader(tree.GetRoot());
		Read(reader);
		EXPECT_TRUE(reader.GetDiagnostics().empty()) << DescribeDiagnostics(reader.GetDiagnostics()).CStr();
		EXPECT_TRUE(reader.GetFieldPath().IsEmpty());
	}
};

// The same tree through its canonical bytes and ParseYaml: what a file the engine wrote reads back as.
struct SCanonicalTextBackend
{
	static constexpr const char* Name = "CanonicalText";

	template <typename TWrite, typename TRead>
	static void RoundTrip (TWrite&& Write, TRead&& Read)
	{
		reflect::CTreeWriteArchive writer;
		Write(writer);
		reflect::CDataTree tree;
		SDiagnostic error;
		ASSERT_TRUE(writer.Finish(tree, &error)) << error.Message.CStr() << "\n" << DescribeDiagnostics(writer.GetDiagnostics()).CStr();

		const reflect::CDataTree reparsed = Parse(Emit(tree));
		reflect::CTreeReadArchive reader(reparsed.GetRoot());
		Read(reader);
		EXPECT_TRUE(reader.GetDiagnostics().empty()) << DescribeDiagnostics(reader.GetDiagnostics()).CStr();
	}
};

// The legacy yaml-cpp archives, through yaml-cpp's emitted text.
struct SYamlBackend
{
	static constexpr const char* Name = "Yaml";

	template <typename TWrite, typename TRead>
	static void RoundTrip (TWrite&& Write, TRead&& Read)
	{
		FRT_TEST_MEMORY_POOL();   // the yaml archives keep their cursor in a TArray
		FString text;
		{
			assets::yaml::CYamlWriteArchive writer;
			Write(writer);
			ASSERT_TRUE(writer.GetError().IsEmpty()) << writer.GetError().CStr();
			EXPECT_TRUE(writer.GetDiagnostics().empty()) << DescribeDiagnostics(writer.GetDiagnostics()).CStr();
			ASSERT_TRUE(writer.SaveToText(text));
		}

		assets::yaml::CYamlReadArchive reader;
		ASSERT_TRUE(reader.LoadFromText(text)) << text.CStr();
		Read(reader);
		EXPECT_TRUE(reader.GetDiagnostics().empty()) << DescribeDiagnostics(reader.GetDiagnostics()).CStr() << text.CStr();
	}
};

struct SBackendNames
{
	template <typename T>
	static std::string GetName (int)
	{
		return T::Name;
	}
};

template <typename T>
class ArchiveKinds : public ::testing::Test
{
};

using FBackends = ::testing::Types<STreeBackend, SCanonicalTextBackend, SYamlBackend>;
TYPED_TEST_SUITE(ArchiveKinds, FBackends, SBackendNames);

template <typename T>
auto Bits (T Value)
{
	if constexpr (sizeof(T) == 4u)
	{
		return std::bit_cast<uint32>(Value);
	}
	else
	{
		return std::bit_cast<uint64>(Value);
	}
}
}


static_assert(CanWrite<assets::IWriteArchive, const char*>);
static_assert(CanWrite<assets::IWriteArchive, char*>);
static_assert(CanWrite<assets::IWriteArchive, const char8_t*>);
static_assert(CanWrite<assets::IWriteArchive, FStringView>);
static_assert(CanWrite<assets::IWriteArchive, bool>);
static_assert(CanWrite<assets::IWriteArchive, int64>);
static_assert(CanWrite<assets::IWriteArchive, uint64>);
static_assert(CanWrite<assets::IWriteArchive, size_t>);
static_assert(CanWrite<assets::IWriteArchive, double>);
static_assert(!CanWrite<assets::IWriteArchive, const wchar_t*>);
static_assert(!CanWrite<assets::IWriteArchive, const char16_t*>);
static_assert(!CanWrite<assets::IWriteArchive, const char32_t*>);
static_assert(!CanWrite<assets::IWriteArchive, const void*>);
static_assert(!CanWrite<assets::IWriteArchive, const FString*>);
static_assert(!CanWrite<assets::IWriteArchive, std::string*>);
static_assert(!CanWrite<assets::IWriteArchive, std::nullptr_t>);

TEST(Archive, TextOfEverySpellingIsWrittenAsText)
{
	CRecordingWriteArchive ar;

	ar.Write("k", "literal");
	EXPECT_EQ(ar.Last, "text:literal");

	const char* const pointer = "pointer";
	ar.Write("k", pointer);
	EXPECT_EQ(ar.Last, "text:pointer");

	// u8"...": non-ASCII text as char8_t, UTF-8 whatever the execution character set.
	ar.Write("k", u8"Матеріал");
	EXPECT_EQ(ar.Last, "text:Матеріал");

	const char8_t* const utf8Pointer = u8"Цегла";
	ar.Write("k", utf8Pointer);
	EXPECT_EQ(ar.Last, "text:Цегла");

	ar.Write("k", std::string("std::string"));
	EXPECT_EQ(ar.Last, "text:std::string");

	ar.Write("k", FString("FString"));
	EXPECT_EQ(ar.Last, "text:FString");

	ar.Write("k", true);
	EXPECT_EQ(ar.Last, "bool:true");
}

TEST(Archive, EveryNumberTypeReachesItsOwnOverload)
{
	CRecordingWriteArchive ar;

	ar.Write("k", int32 { -5 });
	EXPECT_EQ(ar.Last, "int32:-5");
	ar.Write("k", 5u);
	EXPECT_EQ(ar.Last, "uint32:5");
	ar.Write("k", int64 { -9000000000 });
	EXPECT_EQ(ar.Last, "int64:-9000000000");
	ar.Write("k", std::numeric_limits<uint64>::max());
	EXPECT_EQ(ar.Last, "uint64:18446744073709551615");
	ar.Write("k", size_t { 7u });
	EXPECT_EQ(ar.Last, "uint64:7");
	ar.Write("k", 0.5f);
	EXPECT_EQ(ar.Last, "float:0.5");
	ar.Write("k", 0.25);
	EXPECT_EQ(ar.Last, "double:0.25");
}


// ---- One case per kind, on every backend ----

TYPED_TEST(ArchiveKinds, BooleansRoundTrip)
{
	TypeParam::RoundTrip(
		[] (assets::IWriteArchive& Ar)
		{
			Ar.Write("Yes", true);
			Ar.Write("No", false);
		},
		[] (assets::IReadArchive& Ar)
		{
			bool yes = false;
			bool no = true;
			EXPECT_TRUE(Ar.Read("Yes", yes));
			EXPECT_TRUE(Ar.Read("No", no));
			EXPECT_TRUE(yes);
			EXPECT_FALSE(no);
		});
}

TYPED_TEST(ArchiveKinds, Int32AndUInt32RoundTripAtTheirExtremes)
{
	TypeParam::RoundTrip(
		[] (assets::IWriteArchive& Ar)
		{
			Ar.Write("Min", std::numeric_limits<int32>::min());
			Ar.Write("Max", std::numeric_limits<int32>::max());
			Ar.Write("Zero", int32 { 0 });
			Ar.Write("UMax", std::numeric_limits<uint32>::max());
		},
		[] (assets::IReadArchive& Ar)
		{
			int32 min = 0;
			int32 max = 0;
			int32 zero = 1;
			uint32 umax = 0u;
			EXPECT_TRUE(Ar.Read("Min", min));
			EXPECT_TRUE(Ar.Read("Max", max));
			EXPECT_TRUE(Ar.Read("Zero", zero));
			EXPECT_TRUE(Ar.Read("UMax", umax));
			EXPECT_EQ(min, std::numeric_limits<int32>::min());
			EXPECT_EQ(max, std::numeric_limits<int32>::max());
			EXPECT_EQ(zero, 0);
			EXPECT_EQ(umax, std::numeric_limits<uint32>::max());
		});
}

TYPED_TEST(ArchiveKinds, Int64AndUInt64RoundTripAtTheirExtremes)
{
	TypeParam::RoundTrip(
		[] (assets::IWriteArchive& Ar)
		{
			Ar.Write("Min", std::numeric_limits<int64>::min());
			Ar.Write("Max", std::numeric_limits<int64>::max());
			Ar.Write("UMax", std::numeric_limits<uint64>::max());
			Ar.Write("UHigh", uint64 { 1u } << 63u);
			Ar.Write("UZero", uint64 { 0u });
		},
		[] (assets::IReadArchive& Ar)
		{
			int64 min = 0;
			int64 max = 0;
			uint64 umax = 0u;
			uint64 uhigh = 0u;
			uint64 uzero = 1u;
			EXPECT_TRUE(Ar.Read("Min", min));
			EXPECT_TRUE(Ar.Read("Max", max));
			EXPECT_TRUE(Ar.Read("UMax", umax));
			EXPECT_TRUE(Ar.Read("UHigh", uhigh));
			EXPECT_TRUE(Ar.Read("UZero", uzero));
			EXPECT_EQ(min, std::numeric_limits<int64>::min());
			EXPECT_EQ(max, std::numeric_limits<int64>::max());
			EXPECT_EQ(umax, std::numeric_limits<uint64>::max());
			EXPECT_EQ(uhigh, uint64 { 1u } << 63u);
			EXPECT_EQ(uzero, 0u);
		});
}

TYPED_TEST(ArchiveKinds, FloatsRoundTripToTheBit)
{
	const float values[] = { 0.1f, -0.0f, 1.0f, std::numeric_limits<float>::max(), std::numeric_limits<float>::lowest(),
		std::numeric_limits<float>::denorm_min(), std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity() };
	TypeParam::RoundTrip(
		[&] (assets::IWriteArchive& Ar)
		{
			Ar.BeginArray("Values", static_cast<uint32>(std::size(values)));
			for (const float value : values)
			{
				Ar.Write("", value);
			}
			Ar.EndArray();
			Ar.Write("NaN", std::numeric_limits<float>::quiet_NaN());
		},
		[&] (assets::IReadArchive& Ar)
		{
			uint32 count = 0u;
			ASSERT_TRUE(Ar.BeginArray("Values", count));
			ASSERT_EQ(count, std::size(values));
			for (uint32 i = 0u; i < count; ++i)
			{
				float value = 12345.0f;
				ASSERT_TRUE(Ar.BeginItem(i));
				EXPECT_TRUE(Ar.Read("", value));
				EXPECT_EQ(Bits(value), Bits(values[i])) << "item " << i;
				Ar.EndItem();
			}
			Ar.EndArray();
			float nan = 0.0f;
			EXPECT_TRUE(Ar.Read("NaN", nan));
			EXPECT_TRUE(std::isnan(nan));
		});
}

TYPED_TEST(ArchiveKinds, DoublesRoundTripToTheBit)
{
	const double values[] = { 0.1, -0.0, 1e300, -2.5e-300, std::numeric_limits<double>::max(), std::numeric_limits<double>::denorm_min(),
		std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(), 1.0 / 3.0 };
	TypeParam::RoundTrip(
		[&] (assets::IWriteArchive& Ar)
		{
			Ar.BeginArray("Values", static_cast<uint32>(std::size(values)));
			for (const double value : values)
			{
				Ar.Write("", value);
			}
			Ar.EndArray();
			Ar.Write("NaN", std::numeric_limits<double>::quiet_NaN());
		},
		[&] (assets::IReadArchive& Ar)
		{
			uint32 count = 0u;
			ASSERT_TRUE(Ar.BeginArray("Values", count));
			ASSERT_EQ(count, std::size(values));
			for (uint32 i = 0u; i < count; ++i)
			{
				double value = 12345.0;
				ASSERT_TRUE(Ar.BeginItem(i));
				EXPECT_TRUE(Ar.Read("", value));
				EXPECT_EQ(Bits(value), Bits(values[i])) << "item " << i;
				Ar.EndItem();
			}
			Ar.EndArray();
			double nan = 0.0;
			EXPECT_TRUE(Ar.Read("NaN", nan));
			EXPECT_TRUE(std::isnan(nan));
		});
}

TYPED_TEST(ArchiveKinds, TextRoundTripsWhateverItSpells)
{
	const auto& texts = ArchiveTexts;
	TypeParam::RoundTrip(
		[&] (assets::IWriteArchive& Ar)
		{
			Ar.BeginArray("Texts", static_cast<uint32>(std::size(texts)));
			for (const FStringLiteral text : texts)
			{
				Ar.Write("", FStringView(text));
			}
			Ar.EndArray();
			Ar.Write("Named", "value");
		},
		[&] (assets::IReadArchive& Ar)
		{
			uint32 count = 0u;
			ASSERT_TRUE(Ar.BeginArray("Texts", count));
			ASSERT_EQ(count, std::size(texts));
			for (uint32 i = 0u; i < count; ++i)
			{
				FString value("unchanged");
				ASSERT_TRUE(Ar.BeginItem(i));
				EXPECT_TRUE(Ar.Read("", value));
				EXPECT_EQ(value, FStringView(texts[i])) << "item " << i;
				Ar.EndItem();
			}
			Ar.EndArray();
			FString named;
			EXPECT_TRUE(Ar.Read("Named", named));
			EXPECT_EQ(named, "value");
		});
}

TYPED_TEST(ArchiveKinds, ArraysOfScalarsGroupsAndArraysRoundTrip)
{
	TypeParam::RoundTrip(
		[] (assets::IWriteArchive& Ar)
		{
			Ar.BeginArray("Weights", 3u);
			Ar.Write("", int32 { 1 });
			Ar.Write("", int32 { 2 });
			Ar.Write("", int32 { 3 });
			Ar.EndArray();

			Ar.BeginArray("Empty", 0u);
			Ar.EndArray();

			Ar.BeginArray("Rules", 2u);
			for (int32 i = 0; i < 2; ++i)
			{
				Ar.BeginGroup("");
				Ar.Write("Match", i == 0 ? "*.png" : "*.gltf");
				Ar.Write("Weight", i + 10);
				Ar.EndGroup();
			}
			Ar.EndArray();

			Ar.BeginArray("Grid", 2u);
			Ar.BeginArray("", 2u);
			Ar.Write("", 1.5f);
			Ar.Write("", 2.5f);
			Ar.EndArray();
			Ar.BeginArray("", 1u);
			Ar.Write("", 3.5f);
			Ar.EndArray();
			Ar.EndArray();
		},
		[] (assets::IReadArchive& Ar)
		{
			uint32 count = 0u;
			ASSERT_TRUE(Ar.BeginArray("Weights", count));
			ASSERT_EQ(count, 3u);
			for (uint32 i = 0u; i < count; ++i)
			{
				int32 value = 0;
				ASSERT_TRUE(Ar.BeginItem(i));
				EXPECT_EQ(Ar.GetFieldPath(), FString::Format("Weights.{}", i));
				EXPECT_TRUE(Ar.Read("", value));
				EXPECT_EQ(value, static_cast<int32>(i) + 1);
				Ar.EndItem();
			}
			EXPECT_EQ(Ar.GetKey(0u), "");   // items have no key
			Ar.EndArray();

			ASSERT_TRUE(Ar.BeginArray("Empty", count));
			EXPECT_EQ(count, 0u);
			Ar.EndArray();

			ASSERT_TRUE(Ar.BeginArray("Rules", count));
			ASSERT_EQ(count, 2u);
			for (uint32 i = 0u; i < count; ++i)
			{
				FString match;
				int32 weight = 0;
				ASSERT_TRUE(Ar.BeginItem(i));
				EXPECT_TRUE(Ar.Read("Match", match));
				EXPECT_TRUE(Ar.Read("Weight", weight));
				EXPECT_EQ(match, i == 0u ? "*.png" : "*.gltf");
				EXPECT_EQ(weight, static_cast<int32>(i) + 10);
				Ar.EndItem();
			}
			Ar.EndArray();

			ASSERT_TRUE(Ar.BeginArray("Grid", count));
			ASSERT_EQ(count, 2u);
			std::vector<std::vector<float>> grid;
			for (uint32 i = 0u; i < count; ++i)
			{
				ASSERT_TRUE(Ar.BeginItem(i));
				uint32 inner = 0u;
				ASSERT_TRUE(Ar.BeginArray("", inner));
				grid.emplace_back();
				for (uint32 j = 0u; j < inner; ++j)
				{
					float value = 0.0f;
					ASSERT_TRUE(Ar.BeginItem(j));
					EXPECT_EQ(Ar.GetFieldPath(), FString::Format("Grid.{}.{}", i, j));
					EXPECT_TRUE(Ar.Read("", value));
					grid.back().push_back(value);
					Ar.EndItem();
				}
				Ar.EndArray();
				Ar.EndItem();
			}
			Ar.EndArray();
			EXPECT_EQ(grid, (std::vector<std::vector<float>> { { 1.5f, 2.5f }, { 3.5f } }));
		});
}

TYPED_TEST(ArchiveKinds, MapsKeepTheirDataKeysInOrder)
{
	const auto& keys = MapKeys;
	TypeParam::RoundTrip(
		[&] (assets::IWriteArchive& Ar)
		{
			Ar.BeginMap("FireModes", static_cast<uint32>(std::size(keys)));
			for (uint32 i = 0u; i < std::size(keys); ++i)
			{
				Ar.Key(keys[i]);
				Ar.BeginGroup("");
				Ar.Write("RoundsPerMinute", static_cast<int32>(100u * (i + 1u)));
				Ar.EndGroup();
			}
			Ar.EndMap();

			Ar.BeginMap("Labels", 2u);
			Ar.Key("en");
			Ar.Write("", "Rifle");
			Ar.Key("uk");
			Ar.Write("", "Гвинтівка");
			Ar.EndMap();

			Ar.BeginMap("None", 0u);
			Ar.EndMap();
		},
		[&] (assets::IReadArchive& Ar)
		{
			uint32 count = 0u;
			ASSERT_TRUE(Ar.BeginMap("FireModes", count));
			ASSERT_EQ(count, std::size(keys));
			for (uint32 i = 0u; i < count; ++i)
			{
				EXPECT_EQ(Ar.GetKey(i), FStringView(keys[i]));
				ASSERT_TRUE(Ar.BeginItem(i));
				EXPECT_EQ(Ar.GetFieldPath(), FString::Format("FireModes.{}", keys[i]));
				// The map's keys stay readable from inside its entries, until EndMap.
				EXPECT_EQ(Ar.GetKey(i), FStringView(keys[i]));
				EXPECT_EQ(Ar.GetKey(0u), FStringView(keys[0]));
				EXPECT_EQ(Ar.GetKey(count), FStringView());
				int32 rate = 0;
				EXPECT_TRUE(Ar.Read("RoundsPerMinute", rate));
				EXPECT_EQ(rate, static_cast<int32>(100u * (i + 1u)));
				Ar.EndItem();
			}
			Ar.EndMap();

			ASSERT_TRUE(Ar.BeginMap("Labels", count));
			ASSERT_EQ(count, 2u);
			FString en;
			FString uk;
			ASSERT_TRUE(Ar.BeginItem(0u));
			EXPECT_TRUE(Ar.Read("", en));
			Ar.EndItem();
			ASSERT_TRUE(Ar.BeginItem(1u));
			EXPECT_TRUE(Ar.Read("", uk));
			Ar.EndItem();
			Ar.EndMap();
			EXPECT_EQ(en, "Rifle");
			EXPECT_EQ(uk, "Гвинтівка");

			ASSERT_TRUE(Ar.BeginMap("None", count));
			EXPECT_EQ(count, 0u);
			Ar.EndMap();
			EXPECT_EQ(Ar.GetKey(0u), FStringView());   // no map open

			// A map read as a group reads its literal keys.
			ASSERT_TRUE(Ar.BeginGroup("Labels"));
			FString again;
			EXPECT_TRUE(Ar.Read("en", again));
			EXPECT_EQ(again, "Rifle");
			Ar.EndGroup();
		});
}

TYPED_TEST(ArchiveKinds, BlobsRoundTrip)
{
	std::vector<std::vector<uint8>> blobs = { {}, { 0x00u }, { 0x01u, 0xFFu }, { 'f', 'o', 'o' }, {} };
	for (uint32 i = 0u; i < 256u; ++i)
	{
		blobs.back().push_back(static_cast<uint8>(i));
	}
	TypeParam::RoundTrip(
		[&] (assets::IWriteArchive& Ar)
		{
			Ar.BeginArray("Blobs", static_cast<uint32>(blobs.size()));
			for (const std::vector<uint8>& blob : blobs)
			{
				Ar.WriteBlob("", blob);
			}
			Ar.EndArray();
			Ar.WriteBlob("Named", blobs[3]);
		},
		[&] (assets::IReadArchive& Ar)
		{
			uint32 count = 0u;
			ASSERT_TRUE(Ar.BeginArray("Blobs", count));
			ASSERT_EQ(count, blobs.size());
			for (uint32 i = 0u; i < count; ++i)
			{
				std::vector<uint8> blob = { 0xAAu };
				ASSERT_TRUE(Ar.BeginItem(i));
				EXPECT_TRUE(Ar.ReadBlob("", blob));
				EXPECT_EQ(blob, blobs[i]) << "item " << i;
				Ar.EndItem();
			}
			Ar.EndArray();
			std::vector<uint8> named;
			EXPECT_TRUE(Ar.ReadBlob("Named", named));
			EXPECT_EQ(named, blobs[3]);
		});
}

TYPED_TEST(ArchiveKinds, RawSubtreesComeBackSayingTheSame)
{
	// Plain scalars only: what the yaml-cpp writer keeps (it decides quoting by the text; RawSubtreeQuotes... has the rest).
	const reflect::CDataTree section = Parse("Mode: fast\nLimits: [1, 2.5, ~, { Deep: [a, b] }]\nTags:\n  - one\n  - two\nEmpty: {}\n");
	TypeParam::RoundTrip(
		[&] (assets::IWriteArchive& Ar)
		{
			Ar.WriteSubtree("Unknown", section.GetRoot());
			Ar.WriteSubtree("Scalar", section.Find("Mode"));
			Ar.WriteSubtree("Nothing", reflect::HDataNode());
		},
		[&] (assets::IReadArchive& Ar)
		{
			reflect::CDataTree unknown;
			ASSERT_TRUE(Ar.ReadSubtree("Unknown", unknown));
			EXPECT_TRUE(reflect::IsSameContent(unknown, section)) << Emit(unknown).CStr();

			reflect::CDataTree scalar;
			ASSERT_TRUE(Ar.ReadSubtree("Scalar", scalar));
			EXPECT_EQ(scalar.GetRoot().GetText(), "fast");

			reflect::CDataTree nothing = section;
			EXPECT_FALSE(Ar.ReadSubtree("Nothing", nothing));   // null, like an absent value
			EXPECT_TRUE(nothing.IsEmpty());
			EXPECT_FALSE(Ar.ReadSubtree("Absent", nothing));
		});
}

TYPED_TEST(ArchiveKinds, ReferencesRoundTripInEveryForm)
{
	const assets::SGuid guid = MakeGuid(GuidText);
	const assets::SGuid other = MakeGuid(OtherGuidText);
	const std::vector<assets::SArchiveRef> refs = {
		assets::SArchiveRef::MakeAsset(guid, "/Project/UI/Icons/rifle.png"),
		assets::SArchiveRef::MakeAsset(guid),
		assets::SArchiveRef::MakeSub(guid, "mesh:Body", "/Project/Characters/Hero/Hero.gltf"),
		[&]
		{
			assets::SArchiveRef ref = assets::SArchiveRef::MakeAsset(guid, "/Project/Characters/Hero/Hero.gltf");
			ref.Id.SubId = 0x3f9c0a7e5d21b864ull;   // a native id: Id.SubId alone
			return ref;
		}(),
		assets::SArchiveRef::MakeRow(other, "Rifle556", "/Project/Data/Ammo.frt"),
		// Row keys §4.3 allows that spell a boolean or null: a reference's values are text whatever they spell.
		assets::SArchiveRef::MakeRow(other, "true", "/Project/Data/Ammo.frt"),
		assets::SArchiveRef::MakeRow(other, "null"),
		assets::SArchiveRef::MakeRow(other, "false", {}, 0x0123456789abcdefull),
		assets::SArchiveRef::MakeRow(other, "Shotgun12ga", "/Project/Data/Ammo.frt", 0x4c1f9e27a05d3b68ull),
		assets::SArchiveRef {},
	};
	TypeParam::RoundTrip(
		[&] (assets::IWriteArchive& Ar)
		{
			Ar.BeginArray("Refs", static_cast<uint32>(refs.size()));
			for (const assets::SArchiveRef& ref : refs)
			{
				Ar.WriteAssetRef("", ref);
			}
			Ar.EndArray();
			Ar.WriteAssetRef("Icon", refs[0]);
		},
		[&] (assets::IReadArchive& Ar)
		{
			uint32 count = 0u;
			ASSERT_TRUE(Ar.BeginArray("Refs", count));
			ASSERT_EQ(count, refs.size());
			for (uint32 i = 0u; i < count; ++i)
			{
				assets::SArchiveRef ref = assets::SArchiveRef::MakeAsset(other, "/Project/Unchanged.png");
				ASSERT_TRUE(Ar.BeginItem(i));
				EXPECT_TRUE(Ar.ReadAssetRef("", ref));
				EXPECT_EQ(ref, refs[i]) << "item " << i;
				Ar.EndItem();
			}
			Ar.EndArray();
			assets::SArchiveRef icon;
			EXPECT_TRUE(Ar.ReadAssetRef("Icon", icon));
			EXPECT_EQ(icon, refs[0]);
			EXPECT_FALSE(Ar.ReadAssetRef("Absent", icon));
		});
}


// ---- The bytes ----

TEST(Archive, TheTreeArchiveWritesWhatTheCanonicalEmitterWantsAndReferencesInTheirFlowForm)
{
	reflect::CTreeWriteArchive ar;
	ar.Write("Version", int32 { 3 });
	ar.Write("Name", "Rifle");
	ar.Write("Code", "007");
	ar.Write("Scale", 1.0f);
	ar.Write("Ratio", 0.1);
	ar.Write("Big", std::numeric_limits<uint64>::max());
	ar.Write("Shiny", true);
	ar.WriteBlob("Hash", std::vector<uint8> { 'f', 'o', 'o', 'b' });
	ar.WriteAssetRef("Icon", assets::SArchiveRef::MakeAsset(MakeGuid(GuidText), "/Project/UI/Icons/rifle.png"));
	ar.WriteAssetRef("Mesh", assets::SArchiveRef::MakeSub(MakeGuid(GuidText), "mesh:Body", "/Project/Characters/Hero/Hero.gltf"));
	ar.WriteAssetRef("Ammo", assets::SArchiveRef::MakeRow(MakeGuid(OtherGuidText), "Rifle556", "/Project/Data/Ammo.frt"));
	ar.WriteAssetRef("Shell", assets::SArchiveRef::MakeRow(MakeGuid(OtherGuidText), "Shotgun12ga", "/Project/Data/Ammo.frt", 0x4c1f9e27a05d3b68ull));
	ar.WriteAssetRef("Decal", assets::SArchiveRef {});
	ar.BeginArray("Weights", 2u);
	ar.Write("", int32 { 1 });
	ar.Write("", int32 { 2 });
	ar.EndArray();
	ar.BeginMap("FireModes", 1u);
	ar.Key("Burst");
	ar.BeginGroup("");
	ar.Write("RoundsPerMinute", int32 { 900 });
	ar.EndGroup();
	ar.EndMap();

	reflect::CDataTree tree;
	ASSERT_TRUE(ar.Finish(tree));
	EXPECT_EQ(Emit(tree),
		"Version: 3\n"
		"Name: Rifle\n"
		"Code: \"007\"\n"
		"Scale: 1\n"
		"Ratio: 0.1\n"
		"Big: 18446744073709551615\n"
		"Shiny: true\n"
		"Hash: Zm9vYg==\n"
		"Icon: { $asset: 2d8f1e4a6b3c4d5e8f9a0b1c2d3e4f50, path: /Project/UI/Icons/rifle.png }\n"
		"Mesh: { $asset: 2d8f1e4a6b3c4d5e8f9a0b1c2d3e4f50, sub: \"mesh:Body\", path: /Project/Characters/Hero/Hero.gltf }\n"
		"Ammo: { $asset: 1b2c3d4e5f604182a3b4c5d6e7f80912, row: Rifle556, path: /Project/Data/Ammo.frt }\n"
		"Shell: { $asset: 1b2c3d4e5f604182a3b4c5d6e7f80912, row: Shotgun12ga, id: $4c1f9e27a05d3b68, path: /Project/Data/Ammo.frt }\n"
		"Decal: null\n"
		"Weights:\n"
		"  - 1\n"
		"  - 2\n"
		"FireModes:\n"
		"  Burst:\n"
		"    RoundsPerMinute: 900\n");
}

TEST(Archive, Base64IsRfc4648AndHasOneSpellingPerByteString)
{
	const std::pair<const char*, const char*> vectors[] = {
		{ "", "" }, { "f", "Zg==" }, { "fo", "Zm8=" }, { "foo", "Zm9v" }, { "foob", "Zm9vYg==" }, { "fooba", "Zm9vYmE=" }, { "foobar", "Zm9vYmFy" },
	};
	for (const auto& [plain, encoded] : vectors)
	{
		const FStringView text(plain);
		FString out;
		reflect::AppendBase64(out, std::span<const uint8>(reinterpret_cast<const uint8*>(text.GetData()), text.Len()));
		EXPECT_EQ(out, encoded);
		std::vector<uint8> decoded = { 0x55u };
		ASSERT_TRUE(reflect::DecodeBase64(encoded, decoded)) << encoded;
		EXPECT_EQ(std::string(decoded.begin(), decoded.end()), plain);
	}

	FString high;
	reflect::AppendBase64(high, std::vector<uint8> { 0xFBu, 0xFFu });
	EXPECT_EQ(high, "+/8=");

	// Not canonical: a wrong length, padding in the middle or too much of it, unused bits set, whitespace, other symbols.
	for (const char* text : { "Zg=", "Zg", "Z===", "Zh==", "Zm9=", "Zm 9v", "Zg==Zg==", "@@@@", "Zm9v\n", "Zm-_" })
	{
		std::vector<uint8> decoded = { 0x55u };
		EXPECT_FALSE(reflect::DecodeBase64(text, decoded)) << text;
		EXPECT_TRUE(decoded.empty()) << text;
	}
}


// ---- Diagnostics with field paths ----

TEST(Archive, AValueThatCannotBeReadIsReportedWithItsFieldPathAndPosition)
{
	const reflect::CDataTree tree = Parse(
		"FireModes:\n"
		"  Burst:\n"
		"    RoundsPerMinute: fast\n"
		"Rules:\n"
		"  - Weight: 1\n"
		"  - Weight: heavy\n");
	reflect::CTreeReadArchive ar(tree.GetRoot());

	uint32 count = 0u;
	ASSERT_TRUE(ar.BeginMap("FireModes", count));
	ASSERT_EQ(count, 1u);
	ASSERT_TRUE(ar.BeginItem(0u));
	int32 rate = 42;
	EXPECT_FALSE(ar.Read("RoundsPerMinute", rate));
	EXPECT_EQ(rate, 42);
	ar.EndItem();
	ar.EndMap();

	ASSERT_TRUE(ar.BeginArray("Rules", count));
	ASSERT_EQ(count, 2u);
	ASSERT_TRUE(ar.BeginItem(1u));
	EXPECT_EQ(ar.GetFieldPath(), "Rules.1");
	int32 weight = 7;
	EXPECT_FALSE(ar.Read("Weight", weight));
	EXPECT_EQ(weight, 7);
	// Absent: the caller's default, not reported.
	int32 speed = 3;
	EXPECT_FALSE(ar.Read("Speed", speed));
	EXPECT_FALSE(ar.Has("Speed"));
	// A serializer's own finding about a field that is not there points at the item.
	ar.Report(ESeverity::Warning, "Speed", "a rule needs a speed");
	ar.EndItem();
	ar.EndArray();
	EXPECT_EQ(ar.GetFieldPath(), "");

	const std::span<const SDiagnostic> diagnostics = ar.GetDiagnostics();
	ASSERT_EQ(diagnostics.size(), 3u) << DescribeDiagnostics(diagnostics).CStr();
	EXPECT_EQ(diagnostics[0].FieldPath, "FireModes.Burst.RoundsPerMinute");
	EXPECT_EQ(diagnostics[0].Severity, ESeverity::Error);
	EXPECT_EQ(diagnostics[0].Line, 3u);
	EXPECT_EQ(diagnostics[0].Column, 22u);
	EXPECT_EQ(diagnostics[0].Code, 0u);   // the caller's to fill, with File and Subject
	EXPECT_TRUE(diagnostics[0].Message.Contains("expected an integer")) << diagnostics[0].Message.CStr();
	EXPECT_EQ(diagnostics[1].FieldPath, "Rules.1.Weight");
	EXPECT_EQ(diagnostics[1].Line, 6u);
	EXPECT_EQ(diagnostics[1].Column, 13u);
	EXPECT_EQ(diagnostics[2].FieldPath, "Rules.1.Speed");
	EXPECT_EQ(diagnostics[2].Severity, ESeverity::Warning);
	EXPECT_EQ(diagnostics[2].Line, 6u);
	EXPECT_EQ(diagnostics[2].Column, 5u);
	EXPECT_TRUE(ar.HasErrors());
}

TEST(Archive, TheYamlArchiveReportsFieldPathsAndPositionsToo)
{
	FRT_TEST_MEMORY_POOL();
	assets::yaml::CYamlReadArchive ar;
	ASSERT_TRUE(ar.LoadFromText(
		"FireModes:\n"
		"  Burst:\n"
		"    RoundsPerMinute: fast\n"
		"Hash: \"not base64!\"\n"
		"Icon: { $asset: 2d8f1e4a6b3c4d5e8f9a0b1c2d3e4f50, sub: Body }\n"));

	uint32 count = 0u;
	ASSERT_TRUE(ar.BeginMap("FireModes", count));
	ASSERT_TRUE(ar.BeginItem(0u));
	int32 rate = 42;
	EXPECT_FALSE(ar.Read("RoundsPerMinute", rate));
	EXPECT_EQ(rate, 42);
	ar.EndItem();
	ar.EndMap();
	std::vector<uint8> hash;
	EXPECT_FALSE(ar.ReadBlob("Hash", hash));
	assets::SArchiveRef icon;
	EXPECT_FALSE(ar.ReadAssetRef("Icon", icon));

	const std::span<const SDiagnostic> diagnostics = ar.GetDiagnostics();
	ASSERT_EQ(diagnostics.size(), 3u) << DescribeDiagnostics(diagnostics).CStr();
	EXPECT_EQ(diagnostics[0].FieldPath, "FireModes.Burst.RoundsPerMinute");
	EXPECT_EQ(diagnostics[0].Line, 3u);
	EXPECT_EQ(diagnostics[0].Column, 22u);
	EXPECT_EQ(diagnostics[1].FieldPath, "Hash");
	EXPECT_EQ(diagnostics[1].Line, 4u);
	EXPECT_EQ(diagnostics[2].FieldPath, "Icon.sub");
	EXPECT_EQ(diagnostics[2].Line, 5u);
}

TEST(Archive, MalformedValuesAreReportedAndLeaveTheFieldAsItWas)
{
	const reflect::CDataTree tree = Parse(
		"Big: 3000000000\n"
		"Negative: -1\n"
		"NegativeWide: -5\n"
		"Huge: 1e39\n"
		"Yes: yes\n"
		"Quoted: '1'\n"
		"TooBig: 18446744073709551616\n"
		"Blob: \"not base64!\"\n"
		"Map: { a: 1 }\n"
		"Seq: [1]\n"
		"Text: hello\n"
		"Null: ~\n"
		"Ref1: { $asset: nothing }\n"
		"Ref2: { $asset: 2d8f1e4a6b3c4d5e8f9a0b1c2d3e4f50, sub: \"x:y\", row: y }\n"
		"Ref3: { $asset: 2d8f1e4a6b3c4d5e8f9a0b1c2d3e4f50, sub: Body }\n"
		"Ref4: { $asset: 2d8f1e4a6b3c4d5e8f9a0b1c2d3e4f50, id: $0123456789abcdef }\n"
		"Ref5: { $asset: 2d8f1e4a6b3c4d5e8f9a0b1c2d3e4f50, path: relative/path.png }\n"
		"Ref6: { sub: \"mesh:Body\" }\n"
		"Ref7: { $asset: 2d8f1e4a6b3c4d5e8f9a0b1c2d3e4f50, row: Rifle, id: $12 }\n"
		"Ref8: 2d8f1e4a6b3c4d5e8f9a0b1c2d3e4f50\n"
		"Ref9: { $asset: [1] }\n"
		"NullRef: { $asset: null, path: /Project/Gone.png }\n"
		"MinusZero: -0\n"
		"MinusZeros: -00\n"
		+ FString::Format("EmptyRowId: {{ $asset: 2d8f1e4a6b3c4d5e8f9a0b1c2d3e4f50, sub: ${:016x} }}\n", assets::MakeSubId("row:")));
	reflect::CTreeReadArchive ar(tree.GetRoot());

	size_t expected = 0u;
	const auto expectReported = [&] (bool bRead, FStringView FieldPath)
	{
		EXPECT_FALSE(bRead) << FieldPath.ToStdString();
		++expected;
		ASSERT_EQ(ar.GetDiagnostics().size(), expected) << FieldPath.ToStdString() << "\n" << DescribeDiagnostics(ar.GetDiagnostics()).CStr();
		EXPECT_EQ(ar.GetDiagnostics().back().FieldPath, FieldPath);
		EXPECT_EQ(ar.GetDiagnostics().back().Severity, ESeverity::Error);
		EXPECT_NE(ar.GetDiagnostics().back().Line, 0u) << FieldPath.ToStdString();
	};

	int32 i32 = 5;
	expectReported(ar.Read("Big", i32), "Big");
	EXPECT_EQ(i32, 5);
	uint32 u32 = 5u;
	expectReported(ar.Read("Negative", u32), "Negative");
	EXPECT_EQ(u32, 5u);
	uint64 u64 = 5u;
	expectReported(ar.Read("NegativeWide", u64), "NegativeWide");
	expectReported(ar.Read("TooBig", u64), "TooBig");
	EXPECT_EQ(u64, 5u);
	float f = 5.0f;
	expectReported(ar.Read("Huge", f), "Huge");
	EXPECT_EQ(f, 5.0f);
	bool b = false;
	expectReported(ar.Read("Yes", b), "Yes");   // strict: yes is text
	EXPECT_FALSE(b);
	expectReported(ar.Read("Quoted", i32), "Quoted");   // a quoted '1' is text
	EXPECT_EQ(i32, 5);
	std::vector<uint8> blob = { 1u };
	expectReported(ar.ReadBlob("Blob", blob), "Blob");
	EXPECT_EQ(blob, std::vector<uint8> { 1u });
	FString text("kept");
	expectReported(ar.Read("Map", text), "Map");
	EXPECT_EQ(text, "kept");
	expectReported(ar.BeginGroup("Seq"), "Seq");
	uint32 count = 9u;
	expectReported(ar.BeginArray("Text", count), "Text");
	EXPECT_EQ(count, 0u);
	expectReported(ar.BeginMap("Seq", count), "Seq");

	// Absent and null are no error.
	EXPECT_FALSE(ar.Read("Null", i32));
	EXPECT_FALSE(ar.Read("Absent", i32));
	EXPECT_FALSE(ar.BeginGroup("Null"));
	EXPECT_FALSE(ar.Has("Null"));
	EXPECT_EQ(ar.GetDiagnostics().size(), expected);

	assets::SArchiveRef ref = assets::SArchiveRef::MakeAsset(MakeGuid(OtherGuidText));
	const assets::SArchiveRef before = ref;
	expectReported(ar.ReadAssetRef("Ref1", ref), "Ref1.$asset");
	expectReported(ar.ReadAssetRef("Ref2", ref), "Ref2");
	expectReported(ar.ReadAssetRef("Ref3", ref), "Ref3.sub");
	expectReported(ar.ReadAssetRef("Ref4", ref), "Ref4.id");
	expectReported(ar.ReadAssetRef("Ref5", ref), "Ref5.path");
	expectReported(ar.ReadAssetRef("Ref6", ref), "Ref6");
	expectReported(ar.ReadAssetRef("Ref7", ref), "Ref7.id");
	expectReported(ar.ReadAssetRef("Ref8", ref), "Ref8");
	expectReported(ar.ReadAssetRef("Ref9", ref), "Ref9.$asset");
	expectReported(ar.ReadAssetRef("EmptyRowId", ref), "EmptyRowId.sub");   // the id of a row without a key
	EXPECT_EQ(ref, before);

	// `null` and `$asset: null` are the null reference.
	EXPECT_TRUE(ar.ReadAssetRef("Null", ref));
	EXPECT_TRUE(ref.IsNull());
	ref = before;
	EXPECT_TRUE(ar.ReadAssetRef("NullRef", ref));
	EXPECT_TRUE(ref.IsNull());

	// "-0" is a YAML 1.2 core integer, and its value 0 fits every integer type, the widest unsigned one too.
	const auto expectZero = [&] (FStringLiteral Name)
	{
		uint64 zero64 = 5u;
		EXPECT_TRUE(ar.Read(Name, zero64)) << Name.CStr();
		EXPECT_EQ(zero64, 0u);
		uint32 zero32 = 5u;
		EXPECT_TRUE(ar.Read(Name, zero32)) << Name.CStr();
		EXPECT_EQ(zero32, 0u);
	};
	expectZero("MinusZero");
	expectZero("MinusZeros");
	EXPECT_EQ(ar.GetDiagnostics().size(), expected) << DescribeDiagnostics(ar.GetDiagnostics()).CStr();
}

TEST(Archive, ReferenceIdsFollowTheTextRules)
{
	const assets::SGuid guid = MakeGuid(GuidText);

	// A native id of zero names a sub-asset, never the main asset: it is 1, as MakeSubId's remap.
	const reflect::CDataTree tree = Parse(
		"Zero: { $asset: 2D8F1E4A-6B3C-4D5E-8F9A-0B1C2D3E4F50, sub: $0000000000000000 }\n"
		"Upper: { $asset: 2d8f1e4a6b3c4d5e8f9a0b1c2d3e4f50, sub: \"$3F9C0A7E5D21B864\" }\n"
		"Lower: { $asset: 2d8f1e4a6b3c4d5e8f9a0b1c2d3e4f50, sub: $3f9c0a7e5d21b864 }\n"
		"Row: { $asset: 2d8f1e4a6b3c4d5e8f9a0b1c2d3e4f50, row: Rifle }\n");
	reflect::CTreeReadArchive reader(tree.GetRoot());
	assets::SArchiveRef zero;
	ASSERT_TRUE(reader.ReadAssetRef("Zero", zero));
	EXPECT_EQ(zero.Id.Guid, guid);   // any spelling SGuid::Parse takes
	EXPECT_EQ(zero.Id.SubId, 1u);
	EXPECT_TRUE(zero.Sub.IsEmpty());
	// One reference, one SArchiveRef: the case of a native id's digits is no part of it.
	assets::SArchiveRef upper;
	assets::SArchiveRef lower;
	ASSERT_TRUE(reader.ReadAssetRef("Upper", upper));
	ASSERT_TRUE(reader.ReadAssetRef("Lower", lower));
	assets::SArchiveRef native = assets::SArchiveRef::MakeAsset(guid);
	native.Id.SubId = 0x3f9c0a7e5d21b864ull;
	EXPECT_EQ(upper, native);
	EXPECT_EQ(lower, native);
	{
		reflect::CTreeWriteArchive again;
		again.WriteAssetRef("Zero", zero);
		again.WriteAssetRef("Upper", upper);
		reflect::CDataTree rewritten;
		ASSERT_TRUE(again.Finish(rewritten));
		EXPECT_EQ(Emit(rewritten),
			"Zero: { $asset: 2d8f1e4a6b3c4d5e8f9a0b1c2d3e4f50, sub: $0000000000000001 }\n"
			"Upper: { $asset: 2d8f1e4a6b3c4d5e8f9a0b1c2d3e4f50, sub: $3f9c0a7e5d21b864 }\n");
	}
	assets::SArchiveRef row;
	ASSERT_TRUE(reader.ReadAssetRef("Row", row));
	EXPECT_EQ(row.Id.SubId, assets::MakeSubId("row:Rifle"));
	EXPECT_EQ(row, assets::SArchiveRef::MakeRow(guid, "Rifle"));

	// A SubId without a label is written as its native id; a pin equal to the key's hash is not written.
	reflect::CTreeWriteArchive writer;
	assets::SArchiveRef unlabelled = assets::SArchiveRef::MakeAsset(guid);
	unlabelled.Id.SubId = 0xABCull;
	writer.WriteAssetRef("Unlabelled", unlabelled);
	writer.WriteAssetRef("Unpinned", assets::SArchiveRef::MakeRow(guid, "Rifle", {}, assets::MakeSubId("row:Rifle")));
	reflect::CDataTree written;
	ASSERT_TRUE(writer.Finish(written));
	EXPECT_EQ(Emit(written),
		"Unlabelled: { $asset: 2d8f1e4a6b3c4d5e8f9a0b1c2d3e4f50, sub: $0000000000000abc }\n"
		"Unpinned: { $asset: 2d8f1e4a6b3c4d5e8f9a0b1c2d3e4f50, row: Rifle }\n");
}


// ---- Misuse of a writer fails its result ----

TEST(Archive, AMisusedTreeWriterReportsWhereAndGivesNoTree)
{
	const auto expectFailure = [] (auto&& Write, FStringView FieldPath, FStringView MessagePart)
	{
		reflect::CTreeWriteArchive ar;
		Write(ar);
		reflect::CDataTree tree = Parse("Stale: 1\n");
		SDiagnostic error;
		EXPECT_FALSE(ar.Finish(tree, &error)) << MessagePart.ToStdString();
		EXPECT_TRUE(tree.IsEmpty());
		ASSERT_FALSE(ar.GetDiagnostics().empty()) << MessagePart.ToStdString();
		EXPECT_EQ(ar.GetDiagnostics().front().FieldPath, FieldPath) << DescribeDiagnostics(ar.GetDiagnostics()).CStr();
		EXPECT_TRUE(ar.GetDiagnostics().front().Message.Contains(MessagePart)) << DescribeDiagnostics(ar.GetDiagnostics()).CStr();
		EXPECT_FALSE(error.Message.IsEmpty());
	};

	expectFailure([] (reflect::CTreeWriteArchive& Ar) { Ar.BeginArray("Items", 1u); Ar.Write("Name", int32 { 1 }); Ar.EndArray(); },
		"Items.0", "an array item has no name");
	expectFailure([] (reflect::CTreeWriteArchive& Ar) { Ar.BeginGroup("Group"); Ar.Write("", int32 { 1 }); Ar.EndGroup(); }, "Group", "needs a name");
	expectFailure([] (reflect::CTreeWriteArchive& Ar) { Ar.BeginMap("Modes", 1u); Ar.Write("", int32 { 1 }); Ar.EndMap(); }, "Modes", "needs its Key first");
	expectFailure([] (reflect::CTreeWriteArchive& Ar) { Ar.BeginMap("Modes", 1u); Ar.Key("Burst"); Ar.EndMap(); }, "Modes", "has no value");
	expectFailure([] (reflect::CTreeWriteArchive& Ar) { Ar.BeginArray("Items", 2u); Ar.Write("", int32 { 1 }); Ar.EndArray(); }, "Items", "1 items written, 2 declared");
	expectFailure([] (reflect::CTreeWriteArchive& Ar) { Ar.BeginGroup("Open"); }, "Open", "still open");
	expectFailure([] (reflect::CTreeWriteArchive& Ar) { Ar.EndGroup(); }, "", "an End without its Begin");
	expectFailure([] (reflect::CTreeWriteArchive& Ar) { Ar.Key("Loose"); }, "", "outside a map");
	expectFailure([] (reflect::CTreeWriteArchive& Ar) { Ar.BeginMap("Modes", 1u); Ar.Key(""); Ar.EndMap(); }, "Modes", "an empty key");
	expectFailure([] (reflect::CTreeWriteArchive& Ar) { Ar.BeginGroup("G"); Ar.Write("Bad", FStringView("\xFF", 1u)); Ar.EndGroup(); }, "G.Bad", "not valid UTF-8");
	expectFailure([] (reflect::CTreeWriteArchive& Ar)
		{
			assets::SArchiveRef ref = assets::SArchiveRef::MakeSub(MakeGuid(GuidText), "mesh:Body");
			ref.Id.SubId = 5u;
			Ar.WriteAssetRef("Mesh", ref);
		}, "Mesh", "does not name");
	expectFailure([] (reflect::CTreeWriteArchive& Ar) { Ar.WriteAssetRef("Icon", assets::SArchiveRef::MakeAsset(MakeGuid(GuidText), "Icons/rifle.png")); },
		"Icon", "not a mount path");
	expectFailure([] (reflect::CTreeWriteArchive& Ar)
		{
			assets::SArchiveRef ref = assets::SArchiveRef::MakeRow(MakeGuid(GuidText), "Rifle");
			ref.Sub = "mesh:Body";
			Ar.BeginArray("Refs", 1u);
			Ar.WriteAssetRef("", ref);
			Ar.EndArray();
		}, "Refs.0", "not both");
	expectFailure([] (reflect::CTreeWriteArchive& Ar) { Ar.WriteAssetRef("Ammo", assets::SArchiveRef::MakeRow(MakeGuid(GuidText), FStringView("\xFF", 1u))); },
		"Ammo", "'row' is not valid UTF-8");
	expectFailure([] (reflect::CTreeWriteArchive& Ar) { Ar.WriteAssetRef("Mesh", assets::SArchiveRef::MakeSub(MakeGuid(GuidText), FStringView("mesh:\xC3", 6u))); },
		"Mesh", "'sub' is not valid UTF-8");
	expectFailure([] (reflect::CTreeWriteArchive& Ar)
		{
			Ar.WriteAssetRef("Icon", assets::SArchiveRef::MakeAsset(MakeGuid(GuidText), FStringView("/Project/\xFF.png", 14u)));
		}, "Icon", "'path' is not valid UTF-8");
	expectFailure([] (reflect::CTreeWriteArchive& Ar)
		{
			// A native id is Id.SubId alone; as Sub it would be a second spelling of the same reference.
			assets::SArchiveRef ref = assets::SArchiveRef::MakeAsset(MakeGuid(GuidText));
			ref.Id.SubId = 0x3f9c0a7e5d21b864ull;
			ref.Sub = "$3f9c0a7e5d21b864";
			Ar.WriteAssetRef("Socket", ref);
		}, "Socket", "no label");
	// A row without a key is no row, and no sub-asset either.
	expectFailure([] (reflect::CTreeWriteArchive& Ar) { Ar.WriteAssetRef("Ammo", assets::SArchiveRef::MakeRow(MakeGuid(GuidText), "")); },
		"Ammo", "a row without a key");

	// A duplicate key is refused where the second one would have gone, by name in a group or by Key in a map.
	expectFailure([] (reflect::CTreeWriteArchive& Ar) { Ar.Write("Same", int32 { 1 }); Ar.Write("Same", int32 { 2 }); }, "Same", "in the map already");
	expectFailure([] (reflect::CTreeWriteArchive& Ar)
		{
			Ar.BeginGroup("Stats");
			Ar.Write("Damage", int32 { 1 });
			Ar.BeginGroup("Damage");
			Ar.EndGroup();
			Ar.EndGroup();
		}, "Stats.Damage", "in the map already");
	expectFailure([] (reflect::CTreeWriteArchive& Ar)
		{
			Ar.BeginMap("FireModes", 2u);
			Ar.Key("Burst");
			Ar.Write("", int32 { 1 });
			Ar.Key("Burst");
			Ar.Write("", int32 { 2 });
			Ar.EndMap();
		}, "FireModes.Burst", "in the map already");
	reflect::CDataTree tree;

	// Once finished, nothing more is written.
	reflect::CTreeWriteArchive finished;
	ASSERT_TRUE(finished.Finish(tree));
	finished.Write("Late", int32 { 1 });
	EXPECT_TRUE(finished.HasErrors());
	EXPECT_FALSE(finished.Finish(tree));
}

TEST(Archive, AMisusedYamlWriterRefusesToSave)
{
	FRT_TEST_MEMORY_POOL();
	{
		assets::yaml::CYamlWriteArchive ar;
		ar.BeginArray("Items", 1u);
		ar.Write("Name", int32 { 1 });
		ar.EndArray();
		EXPECT_FALSE(ar.GetError().IsEmpty());
		ASSERT_FALSE(ar.GetDiagnostics().empty());
		EXPECT_EQ(ar.GetDiagnostics().front().FieldPath, "Items.0");
	}
	{
		assets::yaml::CYamlWriteArchive ar;
		ar.BeginMap("Modes", 2u);
		ar.Key("Burst");
		ar.Write("", int32 { 1 });
		ar.Key("Burst");
		ar.EndMap();
		EXPECT_TRUE(ar.GetError().Contains("in the map already")) << ar.GetError().CStr();
		EXPECT_EQ(ar.GetDiagnostics().front().FieldPath, "Modes.Burst");
	}
	{
		// A named key written twice is refused too, as the tree archive does, instead of overwriting the first.
		assets::yaml::CYamlWriteArchive ar;
		ar.BeginGroup("Stats");
		ar.Write("Damage", int32 { 1 });
		ar.Write("Damage", int32 { 2 });
		ar.EndGroup();
		EXPECT_TRUE(ar.GetError().Contains("in the map already")) << ar.GetError().CStr();
		ASSERT_FALSE(ar.GetDiagnostics().empty());
		EXPECT_EQ(ar.GetDiagnostics().front().FieldPath, "Stats.Damage");
		FString text;
		EXPECT_FALSE(ar.SaveToText(text));
	}
	{
		// yaml-cpp decides quoting by the text: a quoted '1' would come back a number, so it is refused; a quoted word
		// that needs no quotes is stored.
		const reflect::CDataTree quoted = Parse("Number: '1'\n");
		const reflect::CDataTree word = Parse("Word: 'abc'\n");
		assets::yaml::CYamlWriteArchive ar;
		ar.WriteSubtree("Word", word.GetRoot());
		EXPECT_TRUE(ar.GetError().IsEmpty()) << ar.GetError().CStr();
		ar.WriteSubtree("Section", quoted.GetRoot());
		EXPECT_TRUE(ar.GetError().Contains("read back as a number")) << ar.GetError().CStr();
		EXPECT_EQ(ar.GetDiagnostics().back().FieldPath, "Section");
		EXPECT_FALSE(ar.SaveToFile(std::filesystem::temp_directory_path() / "FRT Archive Тест never written.yml"));
	}
}

TEST(Archive, TheYamlArchiveStoresQuotedNullSpellingsAsText)
{
	// yaml-cpp quotes every null spelling itself, so quoted ones are stored and come back as text, not refused.
	FRT_TEST_MEMORY_POOL();
	const reflect::CDataTree section = Parse("Empty: \"\"\nWord: \"null\"\nTilde: '~'\nPlainNull: ~\n");
	FString text;
	{
		assets::yaml::CYamlWriteArchive writer;
		writer.WriteSubtree("Section", section.GetRoot());
		EXPECT_TRUE(writer.GetError().IsEmpty()) << writer.GetError().CStr();
		ASSERT_TRUE(writer.SaveToText(text));
	}
	assets::yaml::CYamlReadArchive reader;
	ASSERT_TRUE(reader.LoadFromText(text)) << text.CStr();
	reflect::CDataTree read;
	ASSERT_TRUE(reader.ReadSubtree("Section", read)) << text.CStr();
	EXPECT_TRUE(reflect::IsSameContent(read, section)) << text.CStr();
	ASSERT_TRUE(reader.BeginGroup("Section"));
	FString value("kept");
	EXPECT_TRUE(reader.Read("Empty", value));
	EXPECT_EQ(value, "");
	EXPECT_TRUE(reader.Read("Word", value));
	EXPECT_EQ(value, "null");
	EXPECT_FALSE(reader.Has("PlainNull"));
	reader.EndGroup();
}

TEST(Archive, AFieldPathTakenEarlierStaysWhatItWas)
{
	// GetFieldPath is a copy: the archive's own path changes with every Begin and End after it.
	const reflect::CDataTree tree = Parse("Outer:\n  A: { x: 1 }\n  B: { x: 2 }\n");
	reflect::CTreeReadArchive ar(tree.GetRoot());
	ASSERT_TRUE(ar.BeginGroup("Outer"));
	ASSERT_TRUE(ar.BeginGroup("A"));
	const auto where = ar.GetFieldPath();
	ar.EndGroup();
	ASSERT_TRUE(ar.BeginGroup("B"));
	EXPECT_EQ(ar.GetFieldPath(), "Outer.B");
	EXPECT_EQ(where, "Outer.A");
	ar.EndGroup();
	ar.EndGroup();
}

TEST(Archive, TheTreeArchiveKeepsARawSubtreesQuotesAndPositions)
{
	const reflect::CDataTree section = Parse("Number: '1'\nFlags: [ \"yes\", no ]\n");
	reflect::CTreeWriteArchive writer;
	writer.WriteSubtree("Section", section.GetRoot());
	reflect::CDataTree written;
	ASSERT_TRUE(writer.Finish(written));
	// The emitter writes its own style (block), whatever the source had; positions and styles stay in the tree.
	EXPECT_EQ(Emit(written), "Section:\n  Number: \"1\"\n  Flags:\n    - \"yes\"\n    - \"no\"\n");

	reflect::CTreeReadArchive reader(written.GetRoot());
	reflect::CDataTree read;
	ASSERT_TRUE(reader.ReadSubtree("Section", read));
	EXPECT_TRUE(read == section);   // positions and styles too: the builder copies them as they are
	ASSERT_TRUE(reader.BeginGroup("Section"));
	int32 number = 0;
	EXPECT_FALSE(reader.Read("Number", number));   // the quoted '1' is still text
	FString text;
	EXPECT_TRUE(reader.Read("Number", text));
	EXPECT_EQ(text, "1");
	reader.EndGroup();
}
