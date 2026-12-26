// The ray-tracing pipeline's description, checked without a device (brief 4.8): MakeRayTracingPipelineDesc's translation
// of a program into nvrhi's description, every field, through a fake shader library that records the entries asked of
// it; and, where the passes are compiled, the path tracer's three program descriptions, the compile keys the DXIL, the
// shader cache and the payload-qualifier workaround depend on (R27), whose sizes keep nvrhi's default payload of 0 from
// the GPU. nvrhi's validation layer forwards a ray-tracing pipeline's description unchecked (brief Q24): this is its
// check.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <filesystem>
#include <vector>

#include <nvrhi/nvrhi.h>

#include "Graphics/Render/RHI/Pipelines.h"

#if !defined(FRT_HEADLESS)
#include "Graphics/Render/Passes/PathTracer.h"
#endif

using namespace frt;
using namespace frt::graphics;


namespace
{
// An entry of a library, as nvrhi's getShader makes one: the entry name and the shader type it was asked for.
class CFakeShader final : public nvrhi::RefCounter<nvrhi::IShader>
{
public:
	CFakeShader (const char* EntryName, nvrhi::ShaderType Type)
	{
		Desc.entryName = EntryName;
		Desc.shaderType = Type;
	}

	virtual const nvrhi::ShaderDesc& getDesc () const override { return Desc; }

	virtual void getBytecode (const void** ppBytecode, size_t* pSize) const override
	{
		if (ppBytecode)
		{
			*ppBytecode = nullptr;
		}
		if (pSize)
		{
			*pSize = 0u;
		}
	}

private:
	nvrhi::ShaderDesc Desc;
};


// A library with no bytecode that hands out a fake entry for every getShader call and keeps them, in call order.
class CFakeShaderLibrary final : public nvrhi::RefCounter<nvrhi::IShaderLibrary>
{
public:
	virtual void getBytecode (const void** ppBytecode, size_t* pSize) const override
	{
		if (ppBytecode)
		{
			*ppBytecode = nullptr;
		}
		if (pSize)
		{
			*pSize = 0u;
		}
	}

	virtual nvrhi::ShaderHandle getShader (const char* EntryName, nvrhi::ShaderType Type) override
	{
		const nvrhi::ShaderHandle shader = nvrhi::ShaderHandle::Create(new CFakeShader(EntryName, Type));
		Calls.push_back(shader);
		return shader;
	}

	std::vector<nvrhi::ShaderHandle> Calls;
};


// A binding layout only told apart from another by its address.
class CFakeLayout final : public nvrhi::RefCounter<nvrhi::IBindingLayout>
{
public:
	virtual const nvrhi::BindingLayoutDesc* getDesc () const override { return nullptr; }
	virtual const nvrhi::BindlessLayoutDesc* getBindlessDesc () const override { return nullptr; }
};


// Whether Shader is the entry EntryName of type Type, one the library handed out.
::testing::AssertionResult IsEntry (
	const nvrhi::ShaderHandle& Shader,
	const char* EntryName,
	nvrhi::ShaderType Type,
	const CFakeShaderLibrary& Library)
{
	if (!Shader)
	{
		return ::testing::AssertionFailure() << "no shader where " << EntryName << " belongs";
	}
	bool bHandedOut = false;
	for (const nvrhi::ShaderHandle& call : Library.Calls)
	{
		bHandedOut = bHandedOut || call.Get() == Shader.Get();
	}
	if (!bHandedOut)
	{
		return ::testing::AssertionFailure() << EntryName << ": a shader the library never handed out";
	}
	const nvrhi::ShaderDesc& desc = Shader->getDesc();
	if (!(desc.entryName == EntryName) || desc.shaderType != Type)
	{
		return ::testing::AssertionFailure() << "the entry " << desc.entryName.c_str() << " of type 0x" << std::hex
			<< static_cast<uint32>(desc.shaderType) << " where " << EntryName
			<< " of type 0x" << static_cast<uint32>(Type) << " belongs";
	}
	return ::testing::AssertionSuccess();
}
}


// The program's library made into ray generation, miss and one triangle hit group, each shader an entry of that library
// asked for with its type, none with a local layout, on the layouts given, with the program's sizes and no NVAPI slot,
// micromaps or clusters: every field of nvrhi's description.
TEST(RayTracingPipeline, TheDescriptionTakesEveryShaderFromTheLibraryAndSetsEveryField)
{
	const rhi::SRayTracingPipelineDesc program;   // the sizes' defaults: 32, 8 and 1
	const nvrhi::RefCountPtr<CFakeShaderLibrary> library =
		nvrhi::RefCountPtr<CFakeShaderLibrary>::Create(new CFakeShaderLibrary());
	const nvrhi::BindingLayoutHandle global = nvrhi::BindingLayoutHandle::Create(new CFakeLayout());
	const nvrhi::BindingLayoutHandle bindless = nvrhi::BindingLayoutHandle::Create(new CFakeLayout());
	nvrhi::BindingLayoutVector layouts;
	layouts.push_back(global);
	layouts.push_back(bindless);

	const nvrhi::rt::PipelineDesc desc = rhi::MakeRayTracingPipelineDesc(program, *library, layouts);

	// Exactly the four entries: no other getShader call, so no shader of the description comes from elsewhere.
	EXPECT_EQ(library->Calls.size(), 4u);

	ASSERT_EQ(desc.shaders.size(), 2u);
	EXPECT_EQ(desc.shaders[0].exportName, "RayGen");
	EXPECT_TRUE(IsEntry(desc.shaders[0].shader, "RayGen", nvrhi::ShaderType::RayGeneration, *library));
	EXPECT_TRUE(desc.shaders[0].bindingLayout.Get() == nullptr);
	EXPECT_EQ(desc.shaders[1].exportName, "Miss");
	EXPECT_TRUE(IsEntry(desc.shaders[1].shader, "Miss", nvrhi::ShaderType::Miss, *library));
	EXPECT_TRUE(desc.shaders[1].bindingLayout.Get() == nullptr);

	ASSERT_EQ(desc.hitGroups.size(), 1u);
	const nvrhi::rt::PipelineHitGroupDesc& hitGroup = desc.hitGroups[0];
	EXPECT_EQ(hitGroup.exportName, "HitGroup");
	EXPECT_TRUE(IsEntry(hitGroup.closestHitShader, "ClosestHit", nvrhi::ShaderType::ClosestHit, *library));
	EXPECT_TRUE(IsEntry(hitGroup.anyHitShader, "AnyHit", nvrhi::ShaderType::AnyHit, *library));
	EXPECT_TRUE(hitGroup.intersectionShader.Get() == nullptr);
	EXPECT_TRUE(hitGroup.bindingLayout.Get() == nullptr);
	EXPECT_FALSE(hitGroup.isProceduralPrimitive);

	ASSERT_EQ(desc.globalBindingLayouts.size(), 2u);
	EXPECT_TRUE(desc.globalBindingLayouts[0].Get() == global.Get());
	EXPECT_TRUE(desc.globalBindingLayouts[1].Get() == bindless.Get());

	EXPECT_EQ(desc.maxPayloadSize, 32u);
	EXPECT_EQ(desc.maxAttributeSize, 8u);
	EXPECT_EQ(desc.maxRecursionDepth, 1u);
	EXPECT_EQ(desc.hlslExtensionsUAV, -1);
	EXPECT_FALSE(desc.allowOpacityMicromaps);
	EXPECT_FALSE(desc.allowClusters);
}

// The sizes are the program's, not constants of the translation: nvrhi's own payload default is 0.
TEST(RayTracingPipeline, TheSizesAreTheProgramsOwn)
{
	rhi::SRayTracingPipelineDesc program;
	program.MaxPayloadBytes = 48u;
	program.MaxAttributeBytes = 16u;
	program.MaxRecursionDepth = 2u;
	const nvrhi::RefCountPtr<CFakeShaderLibrary> library =
		nvrhi::RefCountPtr<CFakeShaderLibrary>::Create(new CFakeShaderLibrary());

	const nvrhi::rt::PipelineDesc desc = rhi::MakeRayTracingPipelineDesc(program, *library, {});

	EXPECT_EQ(desc.maxPayloadSize, 48u);
	EXPECT_EQ(desc.maxAttributeSize, 16u);
	EXPECT_EQ(desc.maxRecursionDepth, 2u);
	EXPECT_TRUE(desc.globalBindingLayouts.empty());
	EXPECT_EQ(library->Calls.size(), 4u);
}


#if !defined(FRT_HEADLESS)

namespace
{
// Whether Path ends in the shader root's relative path Relative (MakeShaderDesc puts the absolute shader root first).
bool EndsWith (const std::filesystem::path& Path, const std::filesystem::path& Relative)
{
	auto path = Path.end();
	for (auto relative = Relative.end(); relative != Relative.begin();)
	{
		--relative;
		if (path == Path.begin())
		{
			return false;
		}
		--path;
		if (*path != *relative)
		{
			return false;
		}
	}
	return true;
}
}


// The plain library: lib_6_8 with FRT_SER=0, as before the port, and IEEE strictness (MakeIeeeStrictShaderDesc) its one
// argument of its own.
TEST(RayTracingPipeline, ThePathTracersLibraryIsCompiledAsBefore)
{
	const rhi::SRayTracingPipelineDesc desc = CPathTracer::MakeRayTracingDesc(false);

	EXPECT_TRUE(EndsWith(desc.Library.SourcePath, FStringView("PathTracing/PathTracer.hlsl").ToPath()));
	EXPECT_TRUE(desc.Library.EntryPoint.IsEmpty());
	EXPECT_EQ(desc.Library.Profile, "lib_6_8");
	ASSERT_EQ(desc.Library.Defines.size(), 1u);
	EXPECT_EQ(desc.Library.Defines[0].Name, "FRT_SER");
	EXPECT_EQ(desc.Library.Defines[0].Value, "0");
	ASSERT_EQ(desc.Library.ExtraArguments.size(), 1u);
	EXPECT_EQ(desc.Library.ExtraArguments[0], FString(IeeeStrictArgument));
	EXPECT_EQ(desc.MaxPayloadBytes, 32u);
	EXPECT_EQ(desc.MaxAttributeBytes, 8u);
	EXPECT_EQ(desc.MaxRecursionDepth, 1u);
}

// The SER library: lib_6_9 with FRT_SER=1, IEEE strictness, its payload access qualifiers off (with them plain TraceRay
// returned the caller's initial payload on RTX 40 and Agility 1.619) and their warning silenced, exactly those three
// arguments.
TEST(RayTracingPipeline, TheSerLibraryIsCompiledAsBeforeWithoutPayloadQualifiers)
{
	const rhi::SRayTracingPipelineDesc desc = CPathTracer::MakeRayTracingDesc(true);

	EXPECT_TRUE(EndsWith(desc.Library.SourcePath, FStringView("PathTracing/PathTracer.hlsl").ToPath()));
	EXPECT_TRUE(desc.Library.EntryPoint.IsEmpty());
	EXPECT_EQ(desc.Library.Profile, "lib_6_9");
	ASSERT_EQ(desc.Library.Defines.size(), 1u);
	EXPECT_EQ(desc.Library.Defines[0].Name, "FRT_SER");
	EXPECT_EQ(desc.Library.Defines[0].Value, "1");
	ASSERT_EQ(desc.Library.ExtraArguments.size(), 3u);
	EXPECT_EQ(desc.Library.ExtraArguments[0], FString(IeeeStrictArgument));
	EXPECT_EQ(desc.Library.ExtraArguments[1], "-disable-payload-qualifiers");
	EXPECT_EQ(desc.Library.ExtraArguments[2], "-Wno-payload-access-qualifier");
	EXPECT_EQ(desc.MaxPayloadBytes, 32u);
	EXPECT_EQ(desc.MaxAttributeBytes, 8u);
	EXPECT_EQ(desc.MaxRecursionDepth, 1u);
}

// The remodulation pipeline: Remodulate.hlsl's main as cs_6_6, no define, IEEE strictness its one argument.
TEST(RayTracingPipeline, TheRemodulationPipelineIsCompiledAsBefore)
{
	const rhi::SShaderCompileDesc desc = CPathTracer::MakeRemodulateDesc();

	EXPECT_TRUE(EndsWith(desc.SourcePath, FStringView("PathTracing/Remodulate.hlsl").ToPath()));
	EXPECT_EQ(desc.EntryPoint, "main");
	EXPECT_EQ(desc.Profile, "cs_6_6");
	EXPECT_TRUE(desc.Defines.empty());
	ASSERT_EQ(desc.ExtraArguments.size(), 1u);
	EXPECT_EQ(desc.ExtraArguments[0], FString(IeeeStrictArgument));
}

#endif
