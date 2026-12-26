// Vulkan: the same checks through nvrhi's Vulkan backend, with SPIR-V compiled by DXC from the same
// HLSL. The instance and device are created here, as an engine would; nvrhi wraps them. Ray
// tracing pipelines, ray queries and ResourceDescriptorHeap (VK_EXT_mutable_descriptor_type) are
// required; the SER variant is not built (DXC's SPIR-V backend lacks dx::HitObject).
#include "Spike.h"

#define VULKAN_HPP_DISPATCH_LOADER_DYNAMIC 1
#include <vulkan/vulkan.hpp>

#include <nvrhi/vulkan.h>
#include <nvrhi/validation.h>

#include <cstdio>
#include <cstring>

VULKAN_HPP_DEFAULT_DISPATCH_LOADER_DYNAMIC_STORAGE


namespace spike
{
namespace
{
VKAPI_ATTR VkBool32 VKAPI_CALL OnVulkanMessage (
	VkDebugUtilsMessageSeverityFlagBitsEXT Severity,
	VkDebugUtilsMessageTypeFlagsEXT,
	const VkDebugUtilsMessengerCallbackDataEXT* Data,
	void*)
{
	if (Severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)
	{
		GetMessageCallback().message(nvrhi::MessageSeverity::Error, Data->pMessage);
	}
	else if (Severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT)
	{
		GetMessageCallback().message(nvrhi::MessageSeverity::Warning, Data->pMessage);
	}
	return VK_FALSE;
}

// nvrhi's FRT: BLAS compaction patch (ThirdParty/nvrhi/VERSION.txt): rt::AccelStructDesc::compactedSize sizes a
// compaction destination on Vulkan as well, the data buffer and the VkAccelerationStructureKHR, although the
// compacted-size output and compactAccelStruct wait for the Vulkan port. Without it the destination would be
// sized for its description's geometries, of which it has none.
void TestCompactionDestinationSize (vk::Device Device, nvrhi::IDevice* NvrhiDevice, CReport& Report)
{
	constexpr vk::DeviceSize kCompactedSize = 65536u;
	nvrhi::rt::AccelStructDesc desc;
	desc.setCompactedSize(kCompactedSize)
		.setDebugName("CompactionDestination")
		.setBuildFlags(
			nvrhi::rt::AccelStructBuildFlags::PreferFastTrace | nvrhi::rt::AccelStructBuildFlags::AllowCompaction);
	nvrhi::rt::AccelStructHandle destination = NvrhiDevice->createAccelStruct(desc);
	VkBuffer buffer = destination
		? static_cast<VkBuffer>(destination->getNativeObject(nvrhi::ObjectTypes::VK_Buffer).pointer)
		: VK_NULL_HANDLE;
	const vk::DeviceSize size =
		buffer != VK_NULL_HANDLE ? Device.getBufferMemoryRequirements(vk::Buffer(buffer)).size : 0u;
	Report.Check(
		size >= kCompactedSize && size < 2u * kCompactedSize,
		"BLAS compaction (check 2), Vulkan: a structure created with compactedSize %llu has a data buffer of that size (%llu bytes of memory)",
		(unsigned long long)kCompactedSize, (unsigned long long)size);
}

bool HasExtension (const std::vector<vk::ExtensionProperties>& Extensions, const char* Name)
{
	for (const vk::ExtensionProperties& extension : Extensions)
	{
		if (std::strcmp(extension.extensionName, Name) == 0)
		{
			return true;
		}
	}
	return false;
}
}


bool RunVulkan (const std::filesystem::path& ShaderDir, bool bValidation, CReport& Report)
{
	try
	{
		vk::detail::DynamicLoader loader;
		const PFN_vkGetInstanceProcAddr getInstanceProcAddr =
			loader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr");
		if (!getInstanceProcAddr)
		{
			Report.Info("Vulkan: no vulkan-1.dll");
			return false;
		}
		VULKAN_HPP_DEFAULT_DISPATCHER.init(getInstanceProcAddr);

		std::vector<const char*> layers;
		if (bValidation)
		{
			for (const vk::LayerProperties& layer : vk::enumerateInstanceLayerProperties())
			{
				if (std::strcmp(layer.layerName, "VK_LAYER_KHRONOS_validation") == 0)
				{
					layers.push_back("VK_LAYER_KHRONOS_validation");
				}
			}
		}
		std::vector<const char*> instanceExtensions;
		const std::vector<vk::ExtensionProperties> availableInstanceExtensions =
			vk::enumerateInstanceExtensionProperties();
		const bool bDebugUtils = HasExtension(availableInstanceExtensions, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
		if (bDebugUtils)
		{
			instanceExtensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
		}

		const vk::ApplicationInfo application("NvrhiSpike", 1u, "FRTEngine2", 1u, VK_API_VERSION_1_3);
		vk::Instance instance =
			vk::createInstance(vk::InstanceCreateInfo({}, &application, layers, instanceExtensions));
		VULKAN_HPP_DEFAULT_DISPATCHER.init(instance);

		vk::DebugUtilsMessengerEXT messenger;
		if (bDebugUtils)
		{
			messenger = instance.createDebugUtilsMessengerEXT(vk::DebugUtilsMessengerCreateInfoEXT(
				{},
				vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning | vk::DebugUtilsMessageSeverityFlagBitsEXT::eError,
				vk::DebugUtilsMessageTypeFlagBitsEXT::eGeneral | vk::DebugUtilsMessageTypeFlagBitsEXT::eValidation,
				reinterpret_cast<vk::PFN_DebugUtilsMessengerCallbackEXT>(&OnVulkanMessage)));
		}

		const char* requiredExtensions[] = {
			VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
			VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME,
			VK_KHR_RAY_QUERY_EXTENSION_NAME,
			VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
			VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME,
			// nvrhi always chains a (empty) VkPipelineLibraryCreateInfoKHR into ray tracing pipelines,
			// valid only with this extension on - NVIDIA's Donut framework enables it too.
			VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME,
		};

		vk::PhysicalDevice physical;
		uint32_t queueFamily = ~0u;
		for (const vk::PhysicalDevice& candidate : instance.enumeratePhysicalDevices())
		{
			const std::vector<vk::ExtensionProperties> extensions = candidate.enumerateDeviceExtensionProperties();
			bool bAll = true;
			for (const char* name : requiredExtensions)
			{
				bAll = bAll && HasExtension(extensions, name);
			}
			if (!bAll)
			{
				continue;
			}
			const std::vector<vk::QueueFamilyProperties> families = candidate.getQueueFamilyProperties();
			for (uint32_t i = 0u; i < families.size(); ++i)
			{
				if ((families[i].queueFlags & vk::QueueFlagBits::eGraphics)
					&& (families[i].queueFlags & vk::QueueFlagBits::eCompute))
				{
					physical = candidate;
					queueFamily = i;
					break;
				}
			}
			if (physical && candidate.getProperties().deviceType == vk::PhysicalDeviceType::eDiscreteGpu)
			{
				break;
			}
		}
		if (!physical)
		{
			Report.Check(false, "Vulkan: a device with ray tracing pipelines, ray queries and mutable descriptors");
			instance.destroy();
			return false;
		}
		const vk::PhysicalDeviceProperties properties = physical.getProperties();
		Report.Info(
			"Vulkan on %s, API %u.%u.%u, driver 0x%x, validation layer %s", properties.deviceName.data(),
			VK_API_VERSION_MAJOR(properties.apiVersion), VK_API_VERSION_MINOR(properties.apiVersion),
			VK_API_VERSION_PATCH(properties.apiVersion), properties.driverVersion,
			layers.empty() ? "not installed" : "on");

		// Every feature the device has in these structures, except robust buffer access.
		auto features = physical.getFeatures2<
			vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan11Features, vk::PhysicalDeviceVulkan12Features,
			vk::PhysicalDeviceVulkan13Features, vk::PhysicalDeviceAccelerationStructureFeaturesKHR,
			vk::PhysicalDeviceRayTracingPipelineFeaturesKHR, vk::PhysicalDeviceRayQueryFeaturesKHR,
			vk::PhysicalDeviceMutableDescriptorTypeFeaturesEXT>();
		features.get<vk::PhysicalDeviceFeatures2>().features.robustBufferAccess = VK_FALSE;
		const vk::PhysicalDeviceVulkan12Features& features12 = features.get<vk::PhysicalDeviceVulkan12Features>();
		const bool bRequired = features12.bufferDeviceAddress && features12.timelineSemaphore
			&& features12.descriptorIndexing && features.get<vk::PhysicalDeviceVulkan13Features>().synchronization2
			&& features.get<vk::PhysicalDeviceAccelerationStructureFeaturesKHR>().accelerationStructure
			&& features.get<vk::PhysicalDeviceRayTracingPipelineFeaturesKHR>().rayTracingPipeline
			&& features.get<vk::PhysicalDeviceRayQueryFeaturesKHR>().rayQuery
			&& features.get<vk::PhysicalDeviceMutableDescriptorTypeFeaturesEXT>().mutableDescriptorType;
		Report.Check(
			bRequired,
			"Vulkan: buffer device address, timeline semaphores, descriptor indexing, synchronization2, RT, ray query, mutable descriptors");

		const float priority = 1.0f;
		const vk::DeviceQueueCreateInfo queueInfo({}, queueFamily, 1u, &priority);
		std::vector<const char*> deviceExtensions(std::begin(requiredExtensions), std::end(requiredExtensions));
		vk::DeviceCreateInfo deviceInfo({}, queueInfo, {}, deviceExtensions);
		deviceInfo.setPNext(&features.get<vk::PhysicalDeviceFeatures2>());
		vk::Device device = physical.createDevice(deviceInfo);
		VULKAN_HPP_DEFAULT_DISPATCHER.init(device);
		vk::Queue queue = device.getQueue(queueFamily, 0u);

		nvrhi::vulkan::DeviceDesc deviceDesc;
		deviceDesc.errorCB = &GetMessageCallback();
		deviceDesc.instance = static_cast<VkInstance>(instance);
		deviceDesc.physicalDevice = static_cast<VkPhysicalDevice>(physical);
		deviceDesc.device = static_cast<VkDevice>(device);
		deviceDesc.graphicsQueue = static_cast<VkQueue>(queue);
		deviceDesc.graphicsQueueIndex = int(queueFamily);
		deviceDesc.instanceExtensions = instanceExtensions.data();
		deviceDesc.numInstanceExtensions = instanceExtensions.size();
		deviceDesc.deviceExtensions = deviceExtensions.data();
		deviceDesc.numDeviceExtensions = deviceExtensions.size();
		deviceDesc.bufferDeviceAddressSupported = true;
		deviceDesc.descriptorBindingUniformBufferUpdateAfterBind =
			features12.descriptorBindingUniformBufferUpdateAfterBind == VK_TRUE;
		nvrhi::DeviceHandle nvrhiDevice = nvrhi::vulkan::createDevice(deviceDesc);
		if (!nvrhiDevice)
		{
			Report.Check(false, "nvrhi::vulkan::createDevice");
		}
		else
		{
			if (bValidation)
			{
				nvrhiDevice = nvrhi::validation::createValidationLayer(nvrhiDevice);
			}
			STestOptions options;
			options.Backend = EBackend::Vulkan;
			options.Device = nvrhiDevice;
			options.ShaderDir = ShaderDir;
			options.bSerVariant = false;
			{
				STestScene scene;
				RunCommonTests(options, Report, scene);
				nvrhiDevice->waitForIdle();
			}
			TestCompactionDestinationSize(device, nvrhiDevice, Report);
			nvrhiDevice = nullptr;
		}

		device.waitIdle();
		device.destroy();
		if (messenger)
		{
			instance.destroyDebugUtilsMessengerEXT(messenger);
		}
		instance.destroy();
		return true;
	}
	catch (const std::exception& exception)
	{
		Report.Check(false, "Vulkan: %s", exception.what());
		return false;
	}
}
}
