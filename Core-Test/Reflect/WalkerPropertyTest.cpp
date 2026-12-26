// A seeded property test of the walkers over generated descriptors (M5 brief E5; small: 32 seeds, at most 8 fields):
// for random layouts of every scalar kind and random values, typed -> tree -> typed keeps every value, tree -> cooked
// equals typed -> cooked byte for byte, cooked -> typed reads back the same, a tree that leaves fields out cooks to what
// a typed read of it onto the default instance cooks to, and the inverse diff of two random trees merges back to the
// second. Each seed builds its own local registry, so nothing reaches the process-wide one.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

#include "Reflect/Builtins.h"
#include "Reflect/CookedWriter.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"
#include "WalkerTestTypes.h"

using namespace frt;
using namespace frt::reflect;


namespace
{
// Every generated type lives in one zero-initialized 64-byte blob: its fields are laid out inside at random offsets.
struct alignas(8) SBlob
{
	uint8 Bytes[64] {};
};


constexpr FStringLiteral FieldNames[] = { "F0", "F1", "F2", "F3", "F4", "F5", "F6", "F7" };
constexpr EKind ScalarKinds[] = {
	EKind::Bool, EKind::Int8, EKind::Int16, EKind::Int32, EKind::Int64, EKind::UInt8, EKind::UInt16, EKind::UInt32,
	EKind::UInt64, EKind::Float, EKind::Double
};


struct SGenerated
{
	std::unique_ptr<CTypeRegistry> Registry = std::make_unique<CTypeRegistry>();
	std::array<SFieldDesc, 8> Fields {};
	STypeDesc Desc {};
	uint8 Image[16] = {};
	TypeId Type = InvalidTypeId;
	uint32 FieldCount = 0u;
};


void Generate (SGenerated& G, std::mt19937& Random)
{
	for (const STypeDesc* builtin : {
		&BoolTypeDesc, &Int8TypeDesc, &Int16TypeDesc, &Int32TypeDesc, &Int64TypeDesc, &UInt8TypeDesc,
		&UInt16TypeDesc, &UInt32TypeDesc, &UInt64TypeDesc, &FloatTypeDesc, &DoubleTypeDesc, &StringTypeDesc
	})
	{
		(void)G.Registry->RegisterCore(*builtin);
	}
	G.FieldCount = 1u + Random() % 8u;
	uint32 offset = 0u;
	for (uint32 i = 0u; i < G.FieldCount; ++i)
	{
		const EKind kind = ScalarKinds[Random() % std::size(ScalarKinds)];
		const STypeDesc* type = GetScalarTypeDesc(kind);
		offset = (offset + type->Alignment - 1u) / type->Alignment * type->Alignment;
		offset += (Random() % 2u) * type->Alignment;   // sometimes a gap
		if (offset + type->Size > sizeof(SBlob))
		{
			G.FieldCount = i;
			break;
		}
		G.Fields[i] = SFieldDesc { .Name = FieldNames[i], .Type = type, .Offset = offset };
		offset += type->Size;
	}
	G.Desc.Name = "Gen.Type";
	G.Desc.Kind = EKind::Struct;
	G.Desc.Size = sizeof(SBlob);
	G.Desc.Alignment = alignof(SBlob);
	G.Desc.Fields = std::span<const SFieldDesc>(G.Fields.data(), G.FieldCount);
	G.Desc.Construct = &reflect::detail::TObjectFunctions<SBlob>::Construct;
	G.Desc.Destruct = &reflect::detail::TObjectFunctions<SBlob>::Destruct;
	G.Desc.Copy = &reflect::detail::TObjectFunctions<SBlob>::Copy;
	SRegisterContext context;
	context.Image = platform::SModuleImage { G.Image, G.Image + sizeof(G.Image) };
	context.ModuleName = "Gen.Module";
	G.Type = G.Registry->Register(G.Desc, context);
	G.Registry->Finalize();
}

// A random value of every field (finite floats, the edges of the integer ranges now and then).
void Randomize (const SGenerated& G, SBlob& Blob, std::mt19937_64& Random)
{
	for (uint32 i = 0u; i < G.FieldCount; ++i)
	{
		const SFieldDesc& field = G.Fields[i];
		uint8* at = Blob.Bytes + field.Offset;
		uint64 bits = Random();
		switch (Random() % 4u)
		{
			case 0u: bits = 0u; break;
			case 1u: bits = ~0ull; break;
			default: break;
		}
		switch (field.Type->Kind)
		{
			case EKind::Bool: *reinterpret_cast<bool*>(at) = (bits & 1u) != 0u; break;
			case EKind::Float:
			{
				const float value = std::ldexp(
					static_cast<float>(static_cast<int32>(bits >> 40u)), static_cast<int32>(bits % 60u) - 40);
				std::memcpy(at, &value, sizeof(value));
				break;
			}
			case EKind::Double:
			{
				const double value = std::ldexp(
					static_cast<double>(static_cast<int64>(bits >> 11u)), static_cast<int32>(bits % 600u) - 300);
				std::memcpy(at, &value, sizeof(value));
				break;
			}
			default: std::memcpy(at, &bits, field.Type->Size); break;
		}
	}
}

std::vector<uint8> Cooked (const SGenerated& G, const SBlob& Blob)
{
	std::vector<uint8> bytes;
	EXPECT_TRUE(cooked::WriteValue(*G.Registry, G.Type, &Blob, cooked::EVariant::Cook, {}, bytes));
	return bytes;
}


struct SNoImports final : SCookSink
{
	virtual uint32 ImportIndex (assets::SAssetId64, assets::EDepFlags) override { return 0u; }
};
}


TEST(WalkerPropertyTest, GeneratedDescriptorsRoundTripThroughEveryWalker)
{
	for (uint32 seed = 1u; seed <= 32u; ++seed)
	{
		SCOPED_TRACE(::testing::Message() << "seed " << seed);
		std::mt19937 layoutRandom(seed);
		std::mt19937_64 valueRandom(seed * 7919u);
		SGenerated g;
		Generate(g, layoutRandom);
		ASSERT_NE(g.Type, InvalidTypeId) << FString(g.Registry->GetLastErrorText()).CStr();
		ASSERT_EQ(g.Registry->GetErrorCount(), 0u) << FString(g.Registry->GetLastErrorText()).CStr();
		SWalkOptions options;
		options.Registry = g.Registry.get();

		SBlob original;
		Randomize(g, original, valueRandom);
		const std::vector<uint8> originalBytes = Cooked(g, original);

		// typed -> tree -> typed
		CDataTree tree;
		ASSERT_TRUE(WriteTree(g.Type, &original, nullptr, tree, options));
		SBlob read;
		SWalkReport report;
		ASSERT_TRUE(ReadTyped(g.Type, tree.GetRoot(), &read, options, &report))
			<< (report.Diagnostics.empty() ? "" : report.Diagnostics[0].Message.CStr());
		EXPECT_EQ(Cooked(g, read), originalBytes);

		// tree -> cooked == typed -> cooked; cooked -> typed
		SNoImports sink;
		std::vector<uint8> fromTree;
		const HDataNode treeLayer[] = { tree.GetRoot() };
		ASSERT_TRUE(WriteCookedFromTree(g.Type, treeLayer, sink, fromTree, cooked::EVariant::Cook, options));
		EXPECT_EQ(fromTree, originalBytes);
		SBlob fromCooked;
		EXPECT_EQ(ReadCooked(g.Type, fromTree, &fromCooked, {}, cooked::EVariant::Cook, options), fromTree.size());
		EXPECT_EQ(Cooked(g, fromCooked), originalBytes);

		// A tree that leaves fields out: cooked from it == cooked from its typed read onto the default instance.
		CDataTreeEdit partial(tree);
		for (uint32 i = 0u; i < g.FieldCount; ++i)
		{
			if (valueRandom() % 2u == 0u)
			{
				(void)partial.Remove(partial.GetRoot(), FieldNames[i].View());
			}
		}
		const CDataTree partialTree = partial.Finish();
		SBlob partialTyped;
		ASSERT_TRUE(ReadTyped(g.Type, partialTree.GetRoot(), &partialTyped, options));
		std::vector<uint8> partialCooked;
		const HDataNode partialLayer[] = { partialTree.GetRoot() };
		ASSERT_TRUE(WriteCookedFromTree(g.Type, partialLayer, sink, partialCooked, cooked::EVariant::Cook, options));
		EXPECT_EQ(partialCooked, Cooked(g, partialTyped));

		// The inverse diff of two random trees merges back to the second.
		SBlob other;
		Randomize(g, other, valueRandom);
		CDataTree otherTree;
		ASSERT_TRUE(WriteTree(g.Type, &other, nullptr, otherTree, options));
		const CDataTree overrides = MakeOverrides(g.Type, partialTree.GetRoot(), otherTree.GetRoot(), options);
		const HDataNode layers[] = { partialTree.GetRoot(), overrides.GetRoot() };
		EXPECT_TRUE(walktest::SameIgnoringNulls(MergeLayers(g.Type, layers, options).GetRoot(), otherTree.GetRoot()));
		CDataTree againstBaseline;
		ASSERT_TRUE(WriteTree(g.Type, &other, &original, againstBaseline, options));
		const HDataNode baselineLayers[] = { tree.GetRoot(), againstBaseline.GetRoot() };
		EXPECT_TRUE(
			walktest::SameIgnoringNulls(MergeLayers(g.Type, baselineLayers, options).GetRoot(), otherTree.GetRoot()));
	}
}
