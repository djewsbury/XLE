// Distributed under the MIT License (See
// accompanying file "LICENSE" or the website
// http://www.opensource.org/licenses/mit-license.php)

#pragma once

#include "VulkanCore.h"
#include "CmdListAttachedStorage.h"
#include "ObjectFactory.h"
#include "IncludeVulkan.h"
#include "../../../Utility/Threading/Mutex.h"
#include "../../../Utility/IteratorUtils.h"
#include <vector>
#include <memory>

namespace RenderCore { namespace Metal_Vulkan
{
	class IAsyncTrackerVulkan;

	class CommandList
	{
	public:
		// --------------- Vulkan specific interface --------------- 
		void UpdateBuffer(
			VkBuffer buffer, VkDeviceSize offset, 
			VkDeviceSize byteCount, const void* data);
		void BindDescriptorSets(
			VkPipelineBindPoint pipelineBindPoint,
			VkPipelineLayout layout,
			uint32_t firstSet,
			uint32_t descriptorSetCount,
			const VkDescriptorSet* pDescriptorSets,
			uint32_t dynamicOffsetCount,
			const uint32_t* pDynamicOffsets);
		void CopyBuffer(
			VkBuffer srcBuffer,
			VkBuffer dstBuffer,
			uint32_t regionCount,
			const VkBufferCopy* pRegions);
		void CopyImage(
			VkImage srcImage,
			VkImageLayout srcImageLayout,
			VkImage dstImage,
			VkImageLayout dstImageLayout,
			uint32_t regionCount,
			const VkImageCopy* pRegions);
		void CopyBufferToImage(
			VkBuffer srcBuffer,
			VkImage dstImage,
			VkImageLayout dstImageLayout,
			uint32_t regionCount,
			const VkBufferImageCopy* pRegions);
		void CopyImageToBuffer(
			VkImage srcImage,
			VkImageLayout srcImageLayout,
			VkBuffer dstBuffer,
			uint32_t regionCount,
			const VkBufferImageCopy* pRegions);
		void ClearColorImage(
			VkImage image,
			VkImageLayout imageLayout,
			const VkClearColorValue* pColor,
			uint32_t rangeCount,
			const VkImageSubresourceRange* pRanges);
		void ClearDepthStencilImage(
			VkImage image,
			VkImageLayout imageLayout,
			const VkClearDepthStencilValue* pDepthStencil,
			uint32_t rangeCount,
			const VkImageSubresourceRange* pRanges);
		void FillBuffer(
			VkBuffer dstBuffer,
			VkDeviceSize dstOffset,
			VkDeviceSize size,
			uint32_t data);
		void PipelineBarrier(
			VkPipelineStageFlags            srcStageMask,
			VkPipelineStageFlags            dstStageMask,
			VkDependencyFlags               dependencyFlags,
			uint32_t                        memoryBarrierCount,
			const VkMemoryBarrier*          pMemoryBarriers,
			uint32_t                        bufferMemoryBarrierCount,
			const VkBufferMemoryBarrier*    pBufferMemoryBarriers,
			uint32_t                        imageMemoryBarrierCount,
			const VkImageMemoryBarrier*     pImageMemoryBarriers);
		void PushConstants(
			VkPipelineLayout layout,
			VkShaderStageFlags stageFlags,
			uint32_t offset,
			uint32_t size,
			const void* pValues);
		void WriteTimestamp(
			VkPipelineStageFlagBits pipelineStage, 
			VkQueryPool queryPool, uint32_t query);
		void BeginQuery(VkQueryPool queryPool, uint32_t query, VkQueryControlFlags flags = 0);
		void EndQuery(VkQueryPool queryPool, uint32_t query);
		void ResetQueryPool(
			VkQueryPool queryPool, uint32_t firstQuery, uint32_t queryCount);
		void SetEvent(VkEvent evnt, VkPipelineStageFlags stageMask);
		void ResetEvent(VkEvent evnt, VkPipelineStageFlags stageMask);

		const VulkanSharedPtr<VkCommandBuffer>& GetUnderlying() const { return _underlying; }
		CmdListAttachedStorage& GetCmdListAttachedStorage() { return _attachedStorage; }

		IAsyncTrackerVulkan& GetAsyncTracker() { return *_asyncTracker; }
		IAsyncTracker::Marker GetPrimaryTrackerMarker() const;

		void RequireResourceVisibility(IteratorRange<const uint64_t*> resourceGuids);
		void RequireResourceVisibilityAlreadySorted(IteratorRange<const uint64_t*> resourceGuids);
		void MakeResourcesVisible(IteratorRange<const uint64_t*> resourceGuids);
		void ValidateCommitToQueue(ObjectFactory& factory);

		/// <summary>Ensure that the given resources are visible to this command list in it's current state</summary>
		///
		/// When VULKAN_VALIDATE_RESOURCE_VISIBILITY is enabled, the system will automatically validate resource visibility
		/// for every command list that is submitted to the queue.
		///
		/// However, this method can be used to run a similar test on demand. This can be useful for detecting visibility
		/// errors closer to the usage point (since at the point of submission to the queue, most context is lost).
		///
		/// Still, executing this method this can produce false negatives, since it's valid for resources to become
		/// visible through another command list submission -- and a relevant submission could occur after this method is called
		/// but before this command list is actually submitted. In certain patterns this case can be quite common.
		/// So be aware of that subtle case.
		///
		void ValidateVisibility(ObjectFactory& factory, IteratorRange<const uint64_t*> resourceGuids);

		void AddWaitBeforeBegin(VulkanSharedPtr<VkSemaphore> semaphore, uint64_t value=0);
		void AddSignalOnCompletion(VulkanSharedPtr<VkSemaphore> semaphore, uint64_t value=0);

		void ExecuteSecondaryCommandList(CommandList&& cmdList);

		uint64_t GetGUID() const { assert(_guid); return _guid; }

		CommandList();
		CommandList(
			VulkanSharedPtr<VkCommandBuffer> underlying,
			std::shared_ptr<IAsyncTrackerVulkan> asyncTracker);
		~CommandList();
		CommandList(CommandList&&);
		CommandList& operator=(CommandList&&);

		#if defined(_DEBUG)
			std::string _name;
		#endif
		
	private:
		VulkanSharedPtr<VkCommandBuffer> _underlying;

		#if defined(VULKAN_VALIDATE_RESOURCE_VISIBILITY)
			std::vector<uint64_t> _resourcesBecomingVisible;
			std::vector<uint64_t> _resourcesThatMustBeVisible;
		#endif

		CmdListAttachedStorage _attachedStorage;
		std::shared_ptr<IAsyncTrackerVulkan> _asyncTracker;
		std::vector<IAsyncTracker::Marker> _asyncTrackerMarkers;

		std::vector<std::pair<VulkanSharedPtr<VkSemaphore>, uint64_t>> _waitBeforeBegin;
		std::vector<std::pair<VulkanSharedPtr<VkSemaphore>, uint64_t>> _signalOnCompletion;

		uint64_t _guid = 0;

		friend class DeviceContext;
		friend class SharedEncoder;
		friend class SubmissionQueue;
	};

	class CommandBufferPool;

	class SubmissionQueue
	{
	public:
		const std::shared_ptr<IAsyncTrackerVulkan>& GetTracker() { return _gpuTracker; }

		void Submit(
			IteratorRange<Metal_Vulkan::CommandList* const*> cmdLists,
			IteratorRange<const std::pair<VkSemaphore, uint64_t>*> waitBeforeBegin,
			IteratorRange<const VkPipelineStageFlags*> waitBeforeBeginStages,
			IteratorRange<const std::pair<VkSemaphore, uint64_t>*> signalOnCompletion,
			VkFence fenceOnCompletion);
		void WaitForFence(IAsyncTracker::Marker marker, std::optional<std::chrono::nanoseconds> timeout = {});
		void WaitIdle();

		void Present(
			VkSwapchainKHR swapChain, unsigned imageIndex, 
			IteratorRange<const VkSemaphore*> waitBeforePresent);

		unsigned GetQueueFamilyIndex() const { return _queueFamilyIndex; }
		const VkQueueFamilyProperties& GetQueueFamilyProperties() const { return _familyProps; }

		SubmissionQueue(
			ObjectFactory& factory,
			VkQueue queue,
			unsigned queueFamilyIndex,
			const VkQueueFamilyProperties& props);
		~SubmissionQueue();
		SubmissionQueue(SubmissionQueue&&) = delete;
		SubmissionQueue& operator=(SubmissionQueue&&) = delete;
	private:
		VkQueue _underlying;
		std::shared_ptr<IAsyncTrackerVulkan> _gpuTracker;
		ObjectFactory* _factory;
		Threading::Mutex _queueLock;
		unsigned _queueFamilyIndex;
		uint64_t _maxInorderActuallySubmitted;
		uint64_t _maxOutOfOrderActuallySubmitted;
		VkQueueFamilyProperties _familyProps;
	};
}}

