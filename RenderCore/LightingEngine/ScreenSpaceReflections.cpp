// Distributed under the MIT License (See
// accompanying file "LICENSE" or the website
// http://www.opensource.org/licenses/mit-license.php)

#include "ScreenSpaceReflections.h"
#include "BlueNoiseGenerator.h"
#include "SequenceIterator.h"
#include "RenderStepFragments.h"
#include "../Techniques/RenderPass.h"
#include "../Techniques/PipelineOperators.h"
#include "../Techniques/ParsingContext.h"
#include "../Techniques/DeferredShaderResource.h"
#include "../Techniques/CommonBindings.h"
#include "../Techniques/CommonResources.h"
#include "../Techniques/Services.h"
#include "../BufferUploads/IBufferUploads.h"
#include "../Assets/PredefinedCBLayout.h"
#include "../Assets/PredefinedPipelineLayout.h"
#include "../Metal/DeviceContext.h"
#include "../Metal/Resource.h"
#include "../IAnnotator.h"
#include "../../Math/Transformations.h"
#include "../../Assets/Continuation.h"
#include "../../Assets/Assets.h"
#include "../../Utility/ArithmeticUtils.h"
#include "../../xleres/FileList.h"

using namespace Utility::Literals;

namespace RenderCore { namespace LightingEngine
{
	struct ScreenSpaceReflectionsOperator::ResolutionDependentResources
	{
	public:
		std::shared_ptr<IResource> _rayListBuffer;
		std::shared_ptr<IResource> _tileMetaDataMask;
		std::shared_ptr<IResource> _tileTemporalVarianceMask;
		std::shared_ptr<IResource> _rayLengthsTexture;

		std::shared_ptr<IResourceView> _rayListBufferUAV;
		std::shared_ptr<IResourceView> _rayListBufferSRV;
		std::shared_ptr<IResourceView> _tileMetaDataMaskUAV;
		std::shared_ptr<IResourceView> _tileMetaDataMaskSRV;
		std::shared_ptr<IResourceView> _tileTemporalVarianceMaskUAV;
		std::shared_ptr<IResourceView> _tileTemporalVarianceMaskSRV;
		std::shared_ptr<IResourceView> _rayLengthsUAV;
		std::shared_ptr<IResourceView> _rayLengthsSRV;

		bool _pendingCompleteInitialization = false;
		
		void CompleteInitialization(Metal::DeviceContext& metalContext)
		{
			Metal::CompleteInitialization(metalContext, { _rayLengthsTexture.get() });
			_pendingCompleteInitialization = false;

			// Ensure the image is cleared
			VkMemoryBarrier barrier = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
			barrier.pNext = nullptr;
			barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			barrier.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
			vkCmdPipelineBarrier(
				metalContext.GetActiveCommandList().GetUnderlying().get(),
				VK_PIPELINE_STAGE_TRANSFER_BIT,
				VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
				0,
				1, &barrier,
				0, nullptr,
				0, nullptr);
		}

		ResolutionDependentResources(IDevice& device, const FrameBufferProperties& fbProps)
		: _pendingCompleteInitialization(true)
		{
			_rayLengthsTexture = device.CreateResource(
				CreateDesc(
					BindFlag::TransferDst | BindFlag::UnorderedAccess | BindFlag::ShaderResource,
					TextureDesc::Plain2D(fbProps._width, fbProps._height, Format::R16_FLOAT)),
				"ssr-ray-lengths");
			_rayLengthsUAV = _rayLengthsTexture->CreateTextureView(BindFlag::UnorderedAccess);
			_rayLengthsSRV = _rayLengthsTexture->CreateTextureView(BindFlag::ShaderResource);

			auto tileCount = ((fbProps._width+7)/8)*((fbProps._height+7)/8);
			auto pixelCount = fbProps._width*fbProps._height;
			uint32_t ray_list_element_count = pixelCount;

			_rayListBuffer = device.CreateResource(
				CreateDesc(
					BindFlag::TexelBuffer | BindFlag::UnorderedAccess | BindFlag::ShaderResource,
					LinearBufferDesc::Create(ray_list_element_count*sizeof(uint32_t))),
				"ssr-ray-list");
			_rayListBufferUAV = _rayListBuffer->CreateTextureView(BindFlag::UnorderedAccess, TextureViewDesc{TextureViewDesc::FormatFilter{Format::R32_UINT}});
			_rayListBufferSRV = _rayListBuffer->CreateTextureView(BindFlag::ShaderResource, TextureViewDesc{TextureViewDesc::FormatFilter{Format::R32_UINT}});

			_tileMetaDataMask = device.CreateResource(
				CreateDesc(
					BindFlag::UnorderedAccess | BindFlag::ShaderResource,
					LinearBufferDesc::Create(tileCount*sizeof(uint32_t))),
				"ssr-tile-meta-data");
			_tileMetaDataMaskUAV = _tileMetaDataMask->CreateBufferView(BindFlag::UnorderedAccess);
			_tileMetaDataMaskSRV = _tileMetaDataMask->CreateBufferView(BindFlag::ShaderResource);

			_tileTemporalVarianceMask = device.CreateResource(
				CreateDesc(
					BindFlag::UnorderedAccess | BindFlag::ShaderResource,
					LinearBufferDesc::Create(tileCount*2*sizeof(uint32_t))),
				"ssr-tile-temporal-variance");
			_tileTemporalVarianceMaskUAV = _tileTemporalVarianceMask->CreateBufferView(BindFlag::UnorderedAccess);
			_tileTemporalVarianceMaskSRV = _tileTemporalVarianceMask->CreateBufferView(BindFlag::ShaderResource);
		}
		ResolutionDependentResources() {};
	};

	constexpr uint64_t SSRReflections = "SSReflection"_h;
	constexpr uint64_t SSRConfidence = "SSRConfidence"_h;
	constexpr uint64_t SSRConfidenceInt = "SSRConfidenceInt"_h;
	constexpr uint64_t SSRInt = "SSRInt"_h;
	constexpr uint64_t SSRDebug = "SSRDebug"_h;

	constexpr unsigned s_nfb_outputUAV = 0;
	constexpr unsigned s_nfb_outputSRV = 1;

	constexpr unsigned s_nfb_hierarchicalDepthsSRV = 2;
	constexpr unsigned s_nfb_fullResolutionDepthSRV = 3;
	constexpr unsigned s_nfb_gbufferMotionSRV = 4;
	constexpr unsigned s_nfb_gbufferNormalSRV = 5;
	constexpr unsigned s_nfb_gbufferNormalPrevSRV = 6;
	constexpr unsigned s_nfb_colorHDRSRV = 7;

	constexpr unsigned s_nfb_intUAV = 8;
	constexpr unsigned s_nfb_intSRV = 9;

	// depending on whether the find blur is enabled, you'll get one of the following
	constexpr unsigned s_nfb_intPrevSRV = 10;
	constexpr unsigned s_nfb_SSRPrevSRV = 10;

	constexpr unsigned s_nfb_debugUAV = 11;

	constexpr unsigned s_nfb_confidenceUAV = 12;
	constexpr unsigned s_nfb_confidenceSRV = 13;
	constexpr unsigned s_nfb_confidencePrevSRV = 14;
	constexpr unsigned s_nfb_confidenceIntUAV = 15;
	constexpr unsigned s_nfb_confidenceIntSRV = 16;

	void ScreenSpaceReflectionsOperator::Execute(LightingEngine::SequenceIterator& iterator)
	{
		assert(_secondStageConstructionState == 2);
		assert(_classifyTiles && _prepareIndirectArgs && _intersect && _resolveSpatial && _resolveTemporal);
		assert(!_desc._enableFinalBlur || _reflectionsBlur);

		if (_pendingCompleteInit)
			CompleteInitialization(*iterator._threadContext);

		auto& metalContext = *Metal::DeviceContext::Get(*iterator._threadContext);

		_paramsBufferCounter = (_paramsBufferCounter+1)%dimof(_paramsBuffer);
		if (_paramsBufferCopyCountdown) {
			metalContext.BeginBlitEncoder().Write(
				CopyPartial_Dest{*_paramsBuffer[0]->GetResource(), unsigned(_paramsBufferCounter*_paramsBufferData.size())},
				_paramsBufferData);
			_paramsBufferCopyCountdown--;
		}

		iterator._rpi.AutoNonFrameBufferBarrier({
			{s_nfb_fullResolutionDepthSRV, BindFlag::ShaderResource, ShaderStage::Compute}		// MultisampleDepth to ShaderResource
		});

		IResourceView* rvs[36];
		rvs[0] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_outputUAV).get();			// g_denoised_reflections
		rvs[3] = _res->_rayListBufferUAV.get();													// g_ray_list
		rvs[4] = _res->_rayListBufferSRV.get();													// g_ray_list_read
		rvs[5] = _rayCounterBufferUAV.get();													// g_ray_counter
		rvs[6] = _res->_rayLengthsUAV.get();													// g_ray_lengths
		rvs[7] = _res->_rayLengthsSRV.get();													// g_ray_lengths_read
		rvs[8] = _res->_tileMetaDataMaskUAV.get();												// g_tile_meta_data_mask
		rvs[9] = _res->_tileMetaDataMaskSRV.get();												// g_tile_meta_data_mask_read
		rvs[10] = _res->_tileTemporalVarianceMaskUAV.get();										// g_temporal_variance_mask
		rvs[11] = _res->_tileTemporalVarianceMaskSRV.get();										// g_temporal_variance_mask_read
		if (_desc._enableFinalBlur) {
			rvs[1] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_intUAV).get();			// g_intersection_result
			rvs[2] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_intSRV).get();			// g_intersection_result_read
			rvs[12] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_intUAV).get(); 		// g_temporally_denoised_reflections
			rvs[13] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_intSRV).get();		// g_temporally_denoised_reflections_read
			rvs[14] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_intPrevSRV).get();	// g_temporally_denoised_reflections_history
			rvs[15] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_outputUAV).get();		// g_spatially_denoised_reflections
			rvs[16] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_outputSRV).get();		// g_spatially_denoised_reflections_read
		} else {
			rvs[1] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_outputUAV).get();		// g_intersection_result
			rvs[2] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_outputSRV).get();		// g_intersection_result_read
			rvs[12] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_outputUAV).get(); 	// g_temporally_denoised_reflections
			rvs[13] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_outputSRV).get();		// g_temporally_denoised_reflections_read
			rvs[14] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_SSRPrevSRV).get();	// g_temporally_denoised_reflections_history
			rvs[15] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_intUAV).get();		// g_spatially_denoised_reflections
			rvs[16] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_intSRV).get();		// g_spatially_denoised_reflections_read
		}
		rvs[17] = _indirectArgsBufferUAV.get();													// g_intersect_args

		rvs[18] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_hierarchicalDepthsSRV).get();		// HierarchicalDepths
		rvs[19] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_fullResolutionDepthSRV).get();	// FullResolutionDepths
		rvs[20] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_gbufferMotionSRV).get();			// GBufferMotion
		rvs[21] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_gbufferNormalSRV).get();			// GBufferNormal
		rvs[22] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_gbufferNormalPrevSRV).get();		// GBufferNormalPrev
		rvs[23] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_colorHDRSRV).get();				// LastFrameLit

		rvs[24] = _blueNoiseRes->_sobolBufferView.get();
		rvs[25] = _blueNoiseRes->_rankingTileBufferView.get();
		rvs[26] = _blueNoiseRes->_scramblingTileBufferView.get();

		rvs[27] = _skyCubeSRV ? _skyCubeSRV.get() : Techniques::Services::GetCommonResources()->_blackCubeSRV.get();

		rvs[28] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_debugUAV).get();			// SSRDebug

		rvs[29] = _paramsBuffer[_paramsBufferCounter].get();

		if (_desc._splitConfidence) {
			rvs[30] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_confidenceUAV).get();		// g_confidence_result
			rvs[31] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_confidenceSRV).get();		// g_confidence_result_read
			rvs[32] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_confidenceIntUAV).get();	// g_spatially_denoised_confidence

			rvs[33] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_confidencePrevSRV).get();	// g_temporally_denoised_confidence_history
			rvs[34] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_confidenceUAV).get();		// g_temporally_denoised_confidence
			rvs[35] = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_confidenceIntSRV).get();	// g_spatially_denoised_confidence_read
		}

		UInt2 outputDims { iterator._rpi.GetFrameBufferDesc().GetProperties()._width, iterator._rpi.GetFrameBufferDesc().GetProperties()._height };
		struct ExtendedTransforms
		{
			Float4x4 _clipToView, _clipToWorld, _worldToView;
			Float4x4 _viewToWorld, _viewToProj, _prevWorldToClip;
			Float2 _negativeReciprocalScreenSize;
			unsigned _dummy[2];
		} extendedTransforms;
		auto& projDesc = iterator._parsingContext->GetProjectionDesc();
		extendedTransforms._clipToView = Inverse(projDesc._cameraToProjection);
		extendedTransforms._clipToWorld = Inverse(projDesc._worldToProjection);
		extendedTransforms._worldToView = InvertOrthonormalTransform(projDesc._cameraToWorld);
		extendedTransforms._viewToWorld = projDesc._cameraToWorld;
		extendedTransforms._viewToProj = projDesc._cameraToProjection;
		if (iterator._parsingContext->GetEnablePrevProjectionDesc()) {
			extendedTransforms._prevWorldToClip = iterator._parsingContext->GetPrevProjectionDesc()._worldToProjection;
		} else {
			extendedTransforms._prevWorldToClip = iterator._parsingContext->GetProjectionDesc()._worldToProjection;
		}
		extendedTransforms._negativeReciprocalScreenSize = {-1.0f/outputDims[0], -1.0f/outputDims[1]};
		struct FrameId
		{
			unsigned _frameId; unsigned _dummy[3];
		} frameId { _pingPongCounter, {0, 0, 0} };
		UniformsStream::ImmediateData immData[] { MakeOpaqueIteratorRange(extendedTransforms), MakeOpaqueIteratorRange(frameId) };

		UniformsStream us;
		us._resourceViews = MakeIteratorRange(rvs);
		us._immediateData = MakeIteratorRange(immData);

		_classifyTiles->Dispatch(
			*iterator._parsingContext,
			(outputDims[0]+7) / 8, (outputDims[1]+7) / 8, 1,
			&_usi, us);

		{
			VkMemoryBarrier barrier = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
			barrier.pNext = nullptr;
			barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
			barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
			vkCmdPipelineBarrier(
				metalContext.GetActiveCommandList().GetUnderlying().get(),
				VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
				VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
				0,
				1, &barrier,
				0, nullptr,
				0, nullptr);
		}

		_prepareIndirectArgs->Dispatch(
			*iterator._parsingContext,
			1, 1, 1,
			&_usi, us);

		{
			VkMemoryBarrier barrier = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
			barrier.pNext = nullptr;
			barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
			barrier.dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
			vkCmdPipelineBarrier(
				metalContext.GetActiveCommandList().GetUnderlying().get(),
				VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
				VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
				0,
				1, &barrier,
				0, nullptr,
				0, nullptr);
		}

		_intersect->BeginDispatches(*iterator._parsingContext, &_usi, us)->DispatchIndirect(*_indirectArgsBuffer);

		{
			auto* res = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_intSRV)->GetResource().get();
			Metal::Internal::CaptureForBind cap0{metalContext, *res, BindFlag::ShaderResource};
			_resolveSpatial->Dispatch(
				*iterator._parsingContext,
				(outputDims[0]+7) / 8, (outputDims[1]+7) / 8, 1,
				&_usi, us);
		}

		{
			// note: s_nfb_intPrevSRV will transition from BindFlag::ShaderResource -> BindFlag::UnorderedAccess for this (as a result of the end of the previous capture)
			auto* res = iterator._rpi.GetNonFrameBufferAttachmentView(s_nfb_intPrevSRV)->GetResource().get();
			Metal::Internal::CaptureForBind cap0{metalContext, *res, BindFlag::ShaderResource};
			Metal::Internal::CaptureForBind cap1{metalContext, *_res->_rayLengthsTexture, BindFlag::ShaderResource};
			_resolveTemporal->Dispatch(
				*iterator._parsingContext,
				(outputDims[0]+7) / 8, (outputDims[1]+7) / 8, 1,
				&_usi, us);
		}

		if (_desc._enableFinalBlur)
			_reflectionsBlur->Dispatch(
				*iterator._parsingContext,
				(outputDims[0]+7) / 8, (outputDims[1]+7) / 8, 1,
				&_usi, us);

		++_pingPongCounter;
	}

	LightingEngine::RenderStepFragmentInterface ScreenSpaceReflectionsOperator::CreateFragment(const FrameBufferProperties& fbProps)
	{
		assert(_secondStageConstructionState == 0);
		LightingEngine::RenderStepFragmentInterface result{PipelineType::Compute};
		Techniques::FrameBufferDescFragment::SubpassDesc spDesc;
		auto outputReflections = result.DefineAttachment(SSRReflections).NoInitialState().FinalState(BindFlag::ShaderResource);
		spDesc.AppendNonFrameBufferAttachmentView(outputReflections, BindFlag::UnorderedAccess);
		spDesc.AppendNonFrameBufferAttachmentView(outputReflections, BindFlag::ShaderResource);
		spDesc.AppendNonFrameBufferAttachmentView(result.DefineAttachment(Techniques::AttachmentSemantics::HierarchicalDepths), BindFlag::ShaderResource);
		spDesc.AppendNonFrameBufferAttachmentView(result.DefineAttachment(Techniques::AttachmentSemantics::MultisampleDepth).FinalState(BindFlag::ShaderResource), BindFlag::ShaderResource, TextureViewDesc { TextureViewDesc::Aspect::Depth });
		spDesc.AppendNonFrameBufferAttachmentView(result.DefineAttachment(Techniques::AttachmentSemantics::GBufferMotion), BindFlag::ShaderResource);
		spDesc.AppendNonFrameBufferAttachmentView(result.DefineAttachment(Techniques::AttachmentSemantics::GBufferNormal), BindFlag::ShaderResource);
		spDesc.AppendNonFrameBufferAttachmentView(result.DefineAttachment(Techniques::AttachmentSemantics::GBufferNormalPrev), BindFlag::ShaderResource);
		spDesc.AppendNonFrameBufferAttachmentView(result.DefineAttachment(Techniques::AttachmentSemantics::ColorHDRPrev).Discard(), BindFlag::ShaderResource);		// discard ColorHDRPrev to encourage reuse of that large target

		auto intAttachment = result.DefineAttachment(SSRInt).NoInitialState().FinalState(BindFlag::ShaderResource);
		spDesc.AppendNonFrameBufferAttachmentView(intAttachment, BindFlag::UnorderedAccess);
		spDesc.AppendNonFrameBufferAttachmentView(intAttachment, BindFlag::ShaderResource);
		if (_desc._enableFinalBlur) {
			auto intPrevAttachment = result.DefineAttachment(SSRInt+1).InitialState(BindFlag::ShaderResource).Discard();
			spDesc.AppendNonFrameBufferAttachmentView(intPrevAttachment, BindFlag::ShaderResource);
		} else {
			auto SRRPrevAttachment = result.DefineAttachment(SSRReflections+1).InitialState(BindFlag::ShaderResource).Discard();
			spDesc.AppendNonFrameBufferAttachmentView(SRRPrevAttachment, BindFlag::ShaderResource);
		}

		auto debugAttachment = result.DefineAttachment(SSRDebug).NoInitialState().FinalState(BindFlag::ShaderResource);
		spDesc.AppendNonFrameBufferAttachmentView(debugAttachment, BindFlag::UnorderedAccess);

		if (_desc._splitConfidence) {
			auto confidenceAttachment = result.DefineAttachment(SSRConfidence).NoInitialState().FinalState(BindFlag::ShaderResource);
			auto confidencePrevAttachment = result.DefineAttachment(SSRConfidence+1).InitialState(BindFlag::ShaderResource).Discard();
			auto confidenceIntAttachment = result.DefineAttachment(SSRConfidenceInt).NoInitialState().FinalState(BindFlag::ShaderResource);
			spDesc.AppendNonFrameBufferAttachmentView(confidenceAttachment, BindFlag::UnorderedAccess);
			spDesc.AppendNonFrameBufferAttachmentView(confidenceAttachment, BindFlag::ShaderResource);
			spDesc.AppendNonFrameBufferAttachmentView(confidencePrevAttachment, BindFlag::ShaderResource);
			spDesc.AppendNonFrameBufferAttachmentView(confidenceIntAttachment, BindFlag::UnorderedAccess);
			spDesc.AppendNonFrameBufferAttachmentView(confidenceIntAttachment, BindFlag::ShaderResource);
		}

		spDesc.SetName("ssr-operator");
		result.AddSubpass(
			std::move(spDesc),
			[op=shared_from_this()](LightingEngine::SequenceIterator& iterator) {
				op->Execute(iterator);
			});
		_res = std::make_unique<ResolutionDependentResources>(*_device, fbProps);
		return result;
	}

	void ScreenSpaceReflectionsOperator::PreregisterAttachments(Techniques::FragmentStitchingContext& stitchingContext, const FrameBufferProperties& fbProps) 
	{
		UInt2 fbSize{fbProps._width, fbProps._height};
		const auto colorFormat = Format::R11G11B10_FLOAT;
		if (_desc._enableFinalBlur) {	/////////////////////////////////////////////
			Techniques::PreregisteredAttachment attachments[] {
				Techniques::PreregisteredAttachment {
					SSRReflections,
					CreateDesc(
						BindFlag::UnorderedAccess | BindFlag::ShaderResource | BindFlag::TransferDst,
						TextureDesc::Plain2D(fbSize[0], fbSize[1], colorFormat)),
					"ssr-reflections",
					Techniques::PreregisteredAttachment::State::Uninitialized
				},
				Techniques::PreregisteredAttachment {
					SSRInt,
					CreateDesc(
						BindFlag::UnorderedAccess | BindFlag::ShaderResource | BindFlag::TransferDst,
						TextureDesc::Plain2D(fbSize[0], fbSize[1], colorFormat)),
					"ssr-intermediate",
					Techniques::PreregisteredAttachment::State::Uninitialized
				}
			};
			for (const auto& a:attachments)
				stitchingContext.DefineAttachment(a);
			stitchingContext.DefineDoubleBufferAttachment(SSRInt, MakeClearValue(0,0,0,0), BindFlag::ShaderResource);
		} else {	/////////////////////////////////////////////
			Techniques::PreregisteredAttachment attachments[] {
				Techniques::PreregisteredAttachment {
					SSRReflections,
					CreateDesc(
						BindFlag::UnorderedAccess | BindFlag::ShaderResource | BindFlag::TransferDst,
						TextureDesc::Plain2D(fbSize[0], fbSize[1], colorFormat)),
					"ssr-reflections0",
					Techniques::PreregisteredAttachment::State::Uninitialized
				},
				Techniques::PreregisteredAttachment {
					SSRInt,
					CreateDesc(
						BindFlag::UnorderedAccess | BindFlag::ShaderResource | BindFlag::TransferDst,
						TextureDesc::Plain2D(fbSize[0], fbSize[1], colorFormat)),
					"ssr-intermediate",
					Techniques::PreregisteredAttachment::State::Uninitialized
				}
			};
			for (const auto& a:attachments)
				stitchingContext.DefineAttachment(a);
			stitchingContext.DefineDoubleBufferAttachment(SSRReflections, MakeClearValue(0,0,0,0), BindFlag::ShaderResource);
		}	/////////////////////////////////////////////

		if (_desc._splitConfidence) {
			Techniques::PreregisteredAttachment attachments[] {
				Techniques::PreregisteredAttachment {
					SSRConfidence,
					CreateDesc(
						BindFlag::UnorderedAccess | BindFlag::ShaderResource,
						TextureDesc::Plain2D(fbSize[0], fbSize[1], Format::R8_UNORM)),
					"ssr-confidence0",
					Techniques::PreregisteredAttachment::State::Uninitialized
				},
				Techniques::PreregisteredAttachment {
					SSRConfidenceInt,
					CreateDesc(
						BindFlag::UnorderedAccess | BindFlag::ShaderResource,
						TextureDesc::Plain2D(fbSize[0], fbSize[1], Format::R8_UNORM)),
					"ssr-confidence-intermediate",
					Techniques::PreregisteredAttachment::State::Uninitialized
				}
			};
			for (const auto& a:attachments)
				stitchingContext.DefineAttachment(a);
			stitchingContext.DefineDoubleBufferAttachment(SSRConfidence, MakeClearValue(0,0,0,0), BindFlag::ShaderResource);
		}

		Techniques::PreregisteredAttachment attachments[] {
			Techniques::PreregisteredAttachment {
				SSRDebug,
				CreateDesc(
					BindFlag::UnorderedAccess | BindFlag::ShaderResource,
					TextureDesc::Plain2D(fbSize[0], fbSize[1], Format::R32G32B32A32_FLOAT)),
				"ssr-debug",
				Techniques::PreregisteredAttachment::State::Uninitialized
			}
		};
		for (const auto& a:attachments)
			stitchingContext.DefineAttachment(a);

		// We need last frame buffers for some of the biggest render targets (unfortunately)
		stitchingContext.DefineDoubleBufferAttachment(Techniques::AttachmentSemantics::GBufferNormal, MakeClearValue(0,0,0,0), BindFlag::ShaderResource);
		stitchingContext.DefineDoubleBufferAttachment(Techniques::AttachmentSemantics::ColorHDR, MakeClearValue(0,0,0,0), BindFlag::ShaderResource);
	}

	void ScreenSpaceReflectionsOperator::ResetAccumulation() { _pingPongCounter = ~0u; }

	void ScreenSpaceReflectionsOperator::CompleteInitialization(IThreadContext& threadContext)
	{
		auto& metalContext = *Metal::DeviceContext::Get(threadContext);
		_res->CompleteInitialization(metalContext);

		if (_pendingCompleteInit) {
			vkCmdFillBuffer(
				metalContext.GetActiveCommandList().GetUnderlying().get(),
				checked_cast<Metal::Resource*>(_rayCounterBufferUAV->GetResource().get())->GetBuffer(), 
				0, VK_WHOLE_SIZE, 0);
			
			_blueNoiseRes->CompleteInitialization(threadContext);
			_pendingCompleteInit = false;
		}
	}

	void ScreenSpaceReflectionsOperator::SetSpecularIBL(std::shared_ptr<IResourceView> inputView)
	{
		if (!_integrationParams._specularIBLEnabled) return;
		_skyCubeSRV = inputView;
	}

	static void ConfigureParameterBox(ParameterBox& pBox, const IScreenSpaceReflections::QualityParameters& params);

	void ScreenSpaceReflectionsOperator::SetQualityParameters(const QualityParameters& params)
	{
		assert(_secondStageConstructionState == 2);

		_qualityParameters = params;

		// prepare the data via the cb layout & start the copy countdown
		ParameterBox pBox;
		ConfigureParameterBox(pBox, _qualityParameters);
		_paramsBufferData = _paramsCBLayout.BuildCBDataAsVector(pBox, Techniques::GetDefaultShaderLanguage());

		// have to respect alignment rules for offsets
		const auto cbAlignmentRules = _device->GetDeviceLimits()._constantBufferOffsetAlignment;
		auto alignedParamsBufferSize = CeilToMultiple(_paramsBufferData.size(), cbAlignmentRules);
		if (alignedParamsBufferSize > _paramsBufferData.size())
			_paramsBufferData.resize(alignedParamsBufferSize, 0);

		_paramsBufferCopyCountdown = 3;
	}

	auto ScreenSpaceReflectionsOperator::GetQualityParameters() const -> QualityParameters { return _qualityParameters; }

	ScreenSpaceReflectionsOperator::ScreenSpaceReflectionsOperator(
		std::shared_ptr<Techniques::PipelineCollection> pipelinePool,
		const ScreenSpaceReflectionsOperatorDesc& desc,
		const IntegrationParams& integrationParams)
	: _desc(desc)
	, _pipelinePool(std::move(pipelinePool))
	, _integrationParams(integrationParams)
	{
		_device = _pipelinePool->GetDevice();
		_blueNoiseRes = std::make_unique<BlueNoiseGeneratorTables>(*_device);
	}

	ScreenSpaceReflectionsOperator::~ScreenSpaceReflectionsOperator() {}

	static const RenderCore::Assets::PredefinedCBLayout& FindCBLayout(const RenderCore::Assets::PredefinedPipelineLayout& layout, StringSection<> name)
	{
		for (const auto& l:layout._descriptorSets)
			for (const auto& cb:l._descSet->_slots)
				if (XlEqString(name, cb._name) && cb._type == DescriptorType::UniformBuffer && cb._cbIdx != ~0u)
					return *l._descSet->_constantBuffers[cb._cbIdx];
		Throw(std::runtime_error("Missing CBLayout named (" + name.AsString() + ")"));
	}

	void ScreenSpaceReflectionsOperator::SecondStageConstruction(
		std::promise<std::shared_ptr<ScreenSpaceReflectionsOperator>>&& promise,
		const Techniques::FrameBufferTarget& fbTarget)
	{
		assert(_secondStageConstructionState == 0);
		_secondStageConstructionState = 1;

		_usi = {};
		_usi.BindResourceView(0, "g_denoised_reflections"_h);

		_usi.BindResourceView(1, "g_intersection_result"_h);
		_usi.BindResourceView(2, "g_intersection_result_read"_h);

		_usi.BindResourceView(3, "g_ray_list"_h);
		_usi.BindResourceView(4, "g_ray_list_read"_h);
		_usi.BindResourceView(5, "g_ray_counter"_h);
		_usi.BindResourceView(6, "g_ray_lengths"_h);
		_usi.BindResourceView(7, "g_ray_lengths_read"_h);

		_usi.BindResourceView(8, "g_tile_meta_data_mask"_h);
		_usi.BindResourceView(9, "g_tile_meta_data_mask_read"_h);

		_usi.BindResourceView(10, "g_temporal_variance_mask"_h);
		_usi.BindResourceView(11, "g_temporal_variance_mask_read"_h);
		_usi.BindResourceView(12, "g_temporally_denoised_reflections"_h);
		_usi.BindResourceView(13, "g_temporally_denoised_reflections_read"_h);
		_usi.BindResourceView(14, "g_temporally_denoised_reflections_history"_h);
		_usi.BindResourceView(15, "g_spatially_denoised_reflections"_h);
		_usi.BindResourceView(16, "g_spatially_denoised_reflections_read"_h);

		_usi.BindResourceView(17, "g_intersect_args"_h);

		_usi.BindResourceView(18, "DownsampleDepths"_h);
		_usi.BindResourceView(19, "FullResolutionDepths"_h);
		_usi.BindResourceView(20, "GBufferMotion"_h);
		_usi.BindResourceView(21, "GBufferNormal"_h);
		_usi.BindResourceView(22, "GBufferNormalPrev"_h);
		_usi.BindResourceView(23, "LastFrameLit"_h);

		_usi.BindResourceView(24, "BN_Sobol"_h);
		_usi.BindResourceView(25, "BN_Ranking"_h);
		_usi.BindResourceView(26, "BN_Scrambling"_h);

		_usi.BindResourceView(27, "SkyCube"_h);

		_usi.BindResourceView(28, "SSRDebug"_h);
		_usi.BindResourceView(29, "SSRConfiguration"_h);

		if (_desc._splitConfidence) {
			_usi.BindResourceView(30, "g_confidence_result"_h);
			_usi.BindResourceView(31, "g_confidence_result_read"_h);
			_usi.BindResourceView(32, "g_spatially_denoised_confidence"_h);
			_usi.BindResourceView(33, "g_temporally_denoised_confidence_history"_h);
			_usi.BindResourceView(34, "g_temporally_denoised_confidence"_h);
			_usi.BindResourceView(35, "g_spatially_denoised_confidence_read"_h);
		}

		_usi.BindImmediateData(0, "ExtendedTransforms"_h);
		_usi.BindImmediateData(1, "FrameIdBuffer"_h);

		ParameterBox selectors;
		selectors.SetParameter("DEBUGGING_PRODUCTS", 1);
		if (_desc._splitConfidence)
			selectors.SetParameter("SPLIT_CONFIDENCE", 1);
		if (_integrationParams._specularIBLEnabled)
			selectors.SetParameter("HAS_SPECULAR_IBL", 1);
		auto classifyTiles = Techniques::CreateComputeOperator(
			_pipelinePool,
			SSR_CLASSIFY_TILES_HLSL ":ClassifyTiles",
			selectors,
			SSR_PIPELINE ":Main");

		auto prepareIndirectArgs = Techniques::CreateComputeOperator(
			_pipelinePool,
			SSR_CLASSIFY_TILES_HLSL ":PrepareIndirectArgs",
			selectors,
			SSR_PIPELINE ":Main");

		auto intersect = Techniques::CreateComputeOperator(
			_pipelinePool,
			SSR_INTERSECT_HLSL ":SSRIntersect",
			selectors,
			SSR_PIPELINE ":Main");

		auto resolveSpatial = Techniques::CreateComputeOperator(
			_pipelinePool,
			SSR_RESOLVE_SPATIAL_HLSL ":ResolveSpatial",
			selectors,
			SSR_PIPELINE ":Main");

		auto resolveTemporal = Techniques::CreateComputeOperator(
			_pipelinePool,
			SSR_RESOLVE_TEMPORAL_HLSL ":ResolveTemporal",
			selectors,
			SSR_PIPELINE ":Main");

		auto reflectionsBlur = Techniques::CreateComputeOperator(
			_pipelinePool,
			SSR_REFLECTIONS_BLUR_HLSL ":ReflectionsBlur",
			selectors,
			SSR_PIPELINE ":Main");

		auto pipelineLayoutFuture = ::Assets::GetAssetFuturePtr<RenderCore::Assets::PredefinedPipelineLayout>(SSR_PIPELINE ":Main");

		::Assets::WhenAll(classifyTiles, prepareIndirectArgs, intersect, resolveSpatial, resolveTemporal, reflectionsBlur, pipelineLayoutFuture).ThenConstructToPromise(
			std::move(promise), 
			[strongThis=shared_from_this()](auto classifyTiles, auto prepareIndirectArgs, auto intersect, auto resolveSpatial, auto resolveTemporal, auto reflectionsBlur, auto pipelineLayout) { 
				assert(strongThis->_secondStageConstructionState == 1);

				::Assets::DependencyValidationMarker subDepVals[] {
					classifyTiles->GetDependencyValidation(),
					prepareIndirectArgs->GetDependencyValidation(),
					intersect->GetDependencyValidation(),
					resolveSpatial->GetDependencyValidation(),
					resolveTemporal->GetDependencyValidation(),
					reflectionsBlur->GetDependencyValidation(),
					pipelineLayout->GetDependencyValidation()
				};
				strongThis->_depVal = ::Assets::GetDepValSys().MakeOrReuse(subDepVals);

				strongThis->_classifyTiles = std::move(classifyTiles);
				strongThis->_prepareIndirectArgs = std::move(prepareIndirectArgs);
				strongThis->_intersect = std::move(intersect);
				strongThis->_resolveSpatial = std::move(resolveSpatial);
				strongThis->_resolveTemporal = std::move(resolveTemporal);
				strongThis->_reflectionsBlur = std::move(reflectionsBlur);
				strongThis->_reflectionsBlur = std::move(reflectionsBlur);

				{
					strongThis->_paramsCBLayout = FindCBLayout(*pipelineLayout, "SSRConfiguration");
					ParameterBox pBox;
					ConfigureParameterBox(pBox, strongThis->_qualityParameters);
					strongThis->_paramsBufferData = strongThis->_paramsCBLayout.BuildCBDataAsVector(pBox, Techniques::GetDefaultShaderLanguage());
				}

				const auto cbAlignmentRules = strongThis->_device->GetDeviceLimits()._constantBufferOffsetAlignment;
				auto alignedParamsBufferSize = CeilToMultiple(strongThis->_paramsBufferData.size(), cbAlignmentRules);
				if (alignedParamsBufferSize > strongThis->_paramsBufferData.size())
					strongThis->_paramsBufferData.resize(alignedParamsBufferSize, 0);

				auto paramsBufferSize = strongThis->_paramsBufferData.size();
				auto paramsBuffer = strongThis->_device->CreateResource(CreateDesc(BindFlag::ConstantBuffer|BindFlag::TransferDst, LinearBufferDesc::Create((unsigned)paramsBufferSize*3)), "ssr-config");
				for (unsigned c=0; c<dimof(strongThis->_paramsBuffer); ++c)
					strongThis->_paramsBuffer[c] = paramsBuffer->CreateBufferView(BindFlag::ConstantBuffer, unsigned(c*paramsBufferSize), (unsigned)paramsBufferSize);
				strongThis->_paramsBufferCounter = 0;
				strongThis->_paramsBufferCopyCountdown = 3;

				///////////////////

				auto rayCounterBuffer = strongThis->_device->CreateResource(
					CreateDesc(
						BindFlag::TransferDst | BindFlag::UnorderedAccess | BindFlag::ShaderResource | BindFlag::TexelBuffer,
						LinearBufferDesc::Create(2*sizeof(uint32_t))),
					"ssr-ray-counter");
				strongThis->_rayCounterBufferUAV = rayCounterBuffer->CreateTextureView(BindFlag::UnorderedAccess, TextureViewDesc{TextureViewDesc::FormatFilter{Format::R32_UINT}});
				strongThis->_rayCounterBufferSRV = rayCounterBuffer->CreateTextureView(BindFlag::ShaderResource, TextureViewDesc{TextureViewDesc::FormatFilter{Format::R32_UINT}});

				///////////////////

				strongThis->_indirectArgsBuffer = strongThis->_device->CreateResource(
					CreateDesc(
						BindFlag::DrawIndirectArgs | BindFlag::UnorderedAccess | BindFlag::TexelBuffer,
						LinearBufferDesc::Create(3*sizeof(uint32_t))),
					"ssr-indirect-args");
				strongThis->_indirectArgsBufferUAV = strongThis->_indirectArgsBuffer->CreateTextureView(BindFlag::UnorderedAccess, TextureViewDesc{TextureViewDesc::FormatFilter{Format::R32_UINT}});

				strongThis->_secondStageConstructionState = 2;

				return strongThis;
			});
	}

	uint64_t ScreenSpaceReflectionsOperatorDesc::GetHash(uint64_t seed) const
	{
		uint32_t value = (_enableFinalBlur<<1) | (_splitConfidence<<0);
		return rotl64(seed, value);
	}

	void ConfigureParameterBox(ParameterBox& pBox, const IScreenSpaceReflections::QualityParameters& params)
	{
		// names for the values in pBox must match how they appear in the pipeline file (srr.pipeline)
		pBox.SetParameter("g_most_detailed_mip"_h, params._mostDetailedMip);
		pBox.SetParameter("g_min_traversal_occupancy"_h, params._minTraversalOccupancy);
		pBox.SetParameter("g_max_traversal_intersections"_h, params._maxTraversalIntersections);

		pBox.SetParameter("g_depth_buffer_thickness"_h, params._depthBufferThickness);

		pBox.SetParameter("g_temporal_variance_guided_tracing_enabled"_h, params._temporalVarianceGuidanceEnabled);
		pBox.SetParameter("g_samples_per_quad"_h, params._samplesPerQuad);

		pBox.SetParameter("g_temporal_stability_factor"_h, params._temporalStabilityFactor);
		pBox.SetParameter("g_temporal_variance_threshold"_h, params._temporalVarianceThreshold);

		pBox.SetParameter("g_depth_sigma"_h, params._depthSigma);
		pBox.SetParameter("g_roughness_sigma_min"_h, params._roughnessSigmaxMin);
		pBox.SetParameter("g_roughness_sigma_max"_h, params._roughnessSigmaMax);
	}

	IScreenSpaceReflections::~IScreenSpaceReflections() {}

	/*
		Reference for some of the main shader inputs:

		With blur step
		==========================================================================

			intersect
			------------------------------------------
			_rayListBuffer in "g_ray_list_read" -> intermediate[0] in "g_intersection_result"

			spatial
			------------------------------------------
			intermediate[0] in "g_intersection_result_read" -> SSRReflections in "g_spatially_denoised_reflections"

			temporal
			------------------------------------------
			SSRReflections in "g_spatially_denoised_reflections_read" 
			& intermediate[1] in "g_temporally_denoised_reflections_history" -> intermediate[0] in "g_temporally_denoised_reflections"

			blur
			------------------------------------------
			intermediate[0] "g_temporally_denoised_reflections_read" -> SSRReflections in "g_denoised_reflections"


		With blur step
		==========================================================================

			intersect
			------------------------------------------
			_rayListBuffer in "g_ray_list_read" -> SSRReflections[0] in "g_intersection_result"

			spatial
			------------------------------------------
			SSRReflections[0] in "g_intersection_result_read" -> intermediate in "g_spatially_denoised_reflections"

			temporal
			------------------------------------------
			intermediate in "g_spatially_denoised_reflections_read" 
			& SSRReflections[1] in "g_temporally_denoised_reflections_history" -> SSRReflections[0] in "g_temporally_denoised_reflections"
	*/
	
}}

