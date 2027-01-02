// Distributed under the MIT License (See
// accompanying file "LICENSE" or the website
// http://www.opensource.org/licenses/mit-license.php)

#pragma once

#include "IncludeVulkan.h"
#include "VulkanCore.h"

namespace RenderCore { class DeviceFeatures; }

namespace RenderCore { namespace Metal_Vulkan
{
    struct VulkanDeviceFeatures
    {
        bool _renderPass2 = false;
        bool _hasSwapchainMaintenance1 = false;
    };

    class ExtensionFunctions
    {
    public:
        PFN_vkCmdBeginTransformFeedbackEXT _beginTransformFeedback = nullptr;
        PFN_vkCmdBindTransformFeedbackBuffersEXT _bindTransformFeedbackBuffers = nullptr;
        PFN_vkCmdEndTransformFeedbackEXT _endTransformFeedback = nullptr;
        PFN_vkCmdDrawMeshTasksEXT _drawMeshTasks = nullptr;

        #if defined(VULKAN_ENABLE_DEBUG_EXTENSIONS)
            PFN_vkSetDebugUtilsObjectNameEXT _setObjectName = nullptr;
            PFN_vkCmdBeginDebugUtilsLabelEXT _beginLabel = nullptr;
            PFN_vkCmdEndDebugUtilsLabelEXT _endLabel = nullptr;
        #endif

        PFN_vkGetSemaphoreCounterValueKHR _getSemaphoreCounterValue = nullptr;
        PFN_vkSignalSemaphoreKHR _signalSemaphore = nullptr;
        PFN_vkWaitSemaphoresKHR _waitSemaphores = nullptr;

        PFN_vkCreateRenderPass2KHR _createRenderPass2 = nullptr;

        VkInstance _instance = nullptr;

        ExtensionFunctions(VkInstance instance, const DeviceFeatures& xleFeatures, const VulkanDeviceFeatures& vulkanFeatures);
    };
}}
