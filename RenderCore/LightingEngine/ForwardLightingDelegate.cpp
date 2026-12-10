// Distributed under the MIT License (See
// accompanying file "LICENSE" or the website
// http://www.opensource.org/licenses/mit-license.php)

#include "ForwardLightingDelegate.h"
#include "ForwardPlusLightScene.h"
#include "RenderStepFragments.h"
#include "SkyOperator.h"
#include "ShadowPreparer.h"
#include "HierarchicalDepths.h"
#include "ScreenSpaceReflections.h"
#include "SSAOOperator.h"
#include "AAOperators.h"
#include "ToneMapOperator.h"
#include "LightingDelegateUtil.h"
#include "LightingEngineApparatus.h"
#include "Sequence.h"
#include "SequenceIterator.h"
#include "LightUniforms.h"
#include "GBufferOperator.h"
#include "PostProcessOperators.h"
#include "StandardLightOperators.h"
#include "SimpleOperators.h"
#include "LightTiler.h"
#include "../Techniques/RenderPass.h"
#include "../Techniques/PipelineOperators.h"
#include "../Techniques/CommonBindings.h"
#include "../Techniques/CommonResources.h"
#include "../Techniques/ParsingContext.h"
#include "../Techniques/PipelineAccelerator.h"
#include "../Techniques/DeferredShaderResource.h"
#include "../Techniques/Techniques.h"
#include "../Techniques/DrawableDelegates.h"
#include "../Techniques/DeformAccelerator.h"
#include "../Techniques/Services.h"
#include "../IDevice.h"
#include "../../Assets/Continuation.h"
#include "../../Assets/ContinuationUtil.h"
#include "../../Assets/Assets.h"
#include "../../xleres/FileList.h"
#include "../Utility/MemoryUtils.h"
#include <stdexcept>

using namespace Utility::Literals;

namespace RenderCore { namespace LightingEngine
{

//////////////////////////////////////////////////////////////////////////////////////////////////////////////

	struct OperatorDigest;

	class ForwardLightingCaptures : public std::enable_shared_from_this<ForwardLightingCaptures>
	{
	public:
		std::shared_ptr<ForwardPlusLightScene> _lightScene;
		std::shared_ptr<SkyOperator> _skyOperator;
		std::shared_ptr<HierarchicalDepthsOperator> _hierarchicalDepthsOperator;
		std::shared_ptr<ScreenSpaceReflectionsOperator> _ssrOperator;
		std::shared_ptr<SSAOOperator> _ssaoOperator;
		std::shared_ptr<TAAOperator> _taaOperator;
		std::shared_ptr<PostProcessOperator> _postProcessOperator;
		std::shared_ptr<ToneMapAcesOperator> _acesOperator;
		std::shared_ptr<CopyToneMapOperator> _copyToneMapOperator;
		std::shared_ptr<RefractionBufferOperator> _refractionBufferOperator;
		std::shared_ptr<Techniques::SemiConstantDescriptorSet> _forwardLightingSemiConstant;
		std::shared_ptr<Techniques::SemiConstantDescriptorSet> _forwardLightingDecalSemiConstant;
		std::shared_ptr<ISkyTextureProcessor> _skyTextureProcessor;

		void DoShadowPrepare(SequenceIterator& iterator, Sequence& sequence);
		void SetupCameraJitter(Techniques::ParsingContext& parsingContext, const FrameToFrameProperties& f2fp);
		void ConfigureParsingContext(Techniques::ParsingContext& parsingContext);
		void ReleaseParsingContext(Techniques::ParsingContext& parsingContext);

		OnSkyTextureUpdateFn MakeOnSkyTextureUpdate();

		struct SecondStageConstructionOperators;
		auto ConstructMainSequence(
			CompiledLightingTechnique& lightingTechnique,
			std::shared_ptr<Techniques::IPipelineAcceleratorPool> pipelineAccelerators,
			IteratorRange<const Techniques::PreregisteredAttachment*> preregisteredAttachments,
			const FrameBufferProperties& fbProps,
			const OperatorDigest& digest,
			const std::shared_ptr<Techniques::IShaderResourceDelegate>& sequencerResources,
			std::shared_ptr<Techniques::ITechniqueDelegate> depthMotionNormalRoughnessDelegate,
			std::shared_ptr<Techniques::ITechniqueDelegate> depthMotionDelegate,
			std::shared_ptr<Techniques::ITechniqueDelegate> forwardIllumDelegate_disableDepthWrite,
			std::shared_ptr<Techniques::ITechniqueDelegate> forwardIllumDelegate_equalDepthTest,
			std::shared_ptr<Techniques::ITechniqueDelegate> forwardIllumDelegate_decalPass) -> std::shared_ptr<SecondStageConstructionOperators>;
	};

	void ForwardLightingCaptures::DoShadowPrepare(SequenceIterator& iterator, Sequence& sequence)
	{
		if (_lightScene->_priorityShadowScheduler)
			_lightScene->_priorityShadowScheduler->DoShadowPrepare(iterator, sequence);
		if (_lightScene->_dynamicProbeScheduler)
			_lightScene->_dynamicProbeScheduler->DoShadowPrepare(iterator, sequence);
	}

	void ForwardLightingCaptures::SetupCameraJitter(Techniques::ParsingContext& parsingContext, const FrameToFrameProperties& f2fp)
	{
		if (_taaOperator)
			ApplyTAACameraJitter(parsingContext, f2fp);
	}

	void ForwardLightingCaptures::ConfigureParsingContext(Techniques::ParsingContext& parsingContext)
	{
		_lightScene->ConfigureParsingContext(parsingContext, _ssrOperator != nullptr);
		if (auto* dominantShadow = _lightScene->GetDominantPreparedShadow()) {
			// find the prepared shadow associated with the dominant light (if it exists) and make sure it's descriptor set is accessible
			parsingContext.GetUniformDelegateManager()->BindFixedDescriptorSet("ShadowTemplate"_h, *dominantShadow->GetDescriptorSet());
		}
		assert(_forwardLightingSemiConstant);
		parsingContext.GetUniformDelegateManager()->BindSemiConstantDescriptorSet("ForwardLighting"_h, _forwardLightingSemiConstant);
		if (_forwardLightingDecalSemiConstant) parsingContext.GetUniformDelegateManager()->BindSemiConstantDescriptorSet("DecalPass"_h, _forwardLightingDecalSemiConstant);
	}

	void ForwardLightingCaptures::ReleaseParsingContext(Techniques::ParsingContext& parsingContext)
	{
		if (auto* dominantShadow = _lightScene->GetDominantPreparedShadow())
			parsingContext.GetUniformDelegateManager()->UnbindFixedDescriptorSet(*dominantShadow->GetDescriptorSet());
		if (_forwardLightingDecalSemiConstant) parsingContext.GetUniformDelegateManager()->UnbindSemiConstantDescriptorSet(*_forwardLightingDecalSemiConstant);
		parsingContext.GetUniformDelegateManager()->UnbindSemiConstantDescriptorSet(*_forwardLightingSemiConstant);
		if (_lightScene->_dynamicProbeScheduler)
			_lightScene->_dynamicProbeScheduler->ClearPreparedShadows();
		if (_lightScene->_priorityShadowScheduler)
			_lightScene->_priorityShadowScheduler->ClearPreparedShadows();

		// Remove TAA jitter again, because we've applied the temporal smoothing
		if (_taaOperator)
			RemoveTAACameraJitter(parsingContext);
	}

	OnSkyTextureUpdateFn ForwardLightingCaptures::MakeOnSkyTextureUpdate()
	{
		if (_ssrOperator) {
			return 
				[weakSSROperator=std::weak_ptr<ScreenSpaceReflectionsOperator>(_ssrOperator)](auto texture, auto completion) {
					auto l=weakSSROperator.lock();
					if (l) {
						// Note -- this is getting the full sky texture (not the specular IBL prefiltered texture!)
						if (texture) {
							TextureViewDesc adjustedViewDesc;
							adjustedViewDesc._mipRange._min = 2;
							auto adjustedView = texture->GetResource()->CreateTextureView(BindFlag::ShaderResource, adjustedViewDesc);
							l->SetSpecularIBL(adjustedView);
						} else
							l->SetSpecularIBL(nullptr);
					}
				};
		}
		return {};
	}

	static void PreregisterAttachments(Techniques::FragmentStitchingContext& stitchingContext, const FrameBufferProperties& fbProps)
	{
		UInt2 fbSize{fbProps._width, fbProps._height};
		auto samples = fbProps._samples;
		Techniques::PreregisteredAttachment attachments[] {
			Techniques::PreregisteredAttachment {
				Techniques::AttachmentSemantics::MultisampleDepth,
				CreateDesc(
					BindFlag::DepthStencil | BindFlag::ShaderResource | BindFlag::InputAttachment | BindFlag::TransferDst,
					TextureDesc::Plain2D(fbSize[0], fbSize[1], stitchingContext.GetSystemAttachmentFormat(Techniques::SystemAttachmentFormat::MainDepthStencil), samples)),
				"main-depth"
			},
			Techniques::PreregisteredAttachment {
				Techniques::AttachmentSemantics::GBufferNormal,
				CreateDesc(
					BindFlag::RenderTarget | BindFlag::ShaderResource,
					TextureDesc::Plain2D(fbSize[0], fbSize[1], RenderCore::Format::R8G8B8A8_SNORM, samples)),
				"gbuffer-normal"
			},
			Techniques::PreregisteredAttachment {
				Techniques::AttachmentSemantics::GBufferMotion,
				CreateDesc(
					BindFlag::RenderTarget | BindFlag::ShaderResource,
					TextureDesc::Plain2D(fbSize[0], fbSize[1], RenderCore::Format::R8G8_SINT, samples)),
				"gbuffer-motion"
			}
		};
		for (const auto& a:attachments)
			stitchingContext.DefineAttachment(a);
	}

	static RenderStepFragmentInterface CreateDepthMotionFragment(
		std::shared_ptr<Techniques::ITechniqueDelegate> depthMotionDelegate)
	{
		RenderStepFragmentInterface result { PipelineType::Graphics };
		Techniques::FrameBufferDescFragment::SubpassDesc preDepthSubpass;
		preDepthSubpass.AppendOutput(result.DefineAttachment(Techniques::AttachmentSemantics::GBufferMotion).Clear().FinalState(BindFlag::ShaderResource));
		preDepthSubpass.SetDepthStencil(result.DefineAttachment(Techniques::AttachmentSemantics::MultisampleDepth).Clear().FinalState(BindFlag::ShaderResource));
		preDepthSubpass.SetName("PreDepth");
		Techniques::BatchFlags::BitField batches = Techniques::BatchFlags::Opaque;
		batches |= 1u<<Techniques::Services::GetInstance().ExtendedBatchCode("sky"_h);
		result.AddSubpass(std::move(preDepthSubpass), depthMotionDelegate, batches);
		return result;
	}

	static RenderStepFragmentInterface CreateDepthMotionNormalFragment(
		std::shared_ptr<Techniques::ITechniqueDelegate> depthMotionNormalDelegate)
	{
		RenderStepFragmentInterface result { PipelineType::Graphics };
		Techniques::FrameBufferDescFragment::SubpassDesc preDepthSubpass;
		preDepthSubpass.AppendOutput(result.DefineAttachment(Techniques::AttachmentSemantics::GBufferMotion).Clear().FinalState(BindFlag::ShaderResource));
		preDepthSubpass.AppendOutput(result.DefineAttachment(Techniques::AttachmentSemantics::GBufferNormal).Clear().FinalState(BindFlag::ShaderResource));
		preDepthSubpass.SetDepthStencil(result.DefineAttachment(Techniques::AttachmentSemantics::MultisampleDepth).Clear().FinalState(BindFlag::ShaderResource));
		preDepthSubpass.SetName("PreDepth");
		Techniques::BatchFlags::BitField batches = Techniques::BatchFlags::Opaque;
		batches |= 1u<<Techniques::Services::GetInstance().ExtendedBatchCode("sky"_h);
		result.AddSubpass(std::move(preDepthSubpass), depthMotionNormalDelegate, batches);
		return result;
	}

	class MainSceneResourceDelegate : public Techniques::IShaderResourceDelegate
	{
	public:
		void WriteResourceViews(Techniques::ParsingContext& context, const void* objectContext, uint64_t bindingFlags, IteratorRange<IResourceView**> dst) override
		{
			if (bindingFlags & (1ull<<uint64_t(0))) {
				assert(bindingFlags & (1ull<<uint64_t(1)));
				assert(context._rpi);
				if (_hasSSR) {
					dst[0] = context._rpi->GetNonFrameBufferAttachmentView(0).get();
					dst[1] = context._rpi->GetNonFrameBufferAttachmentView(1).get();
				} else {
					dst[0] = Techniques::Services::GetCommonResources()->_black2DSRV.get();
					dst[1] = Techniques::Services::GetCommonResources()->_black2DSRV.get();
				}
			}
			if (bindingFlags & (1ull<<uint64_t(2))) {
				if (_hasSSAO) {
					dst[2] = context._rpi->GetNonFrameBufferAttachmentView(2).get();
				} else {
					dst[2] = Techniques::Services::GetCommonResources()->_black2DSRV.get();
				}
			}
		}

		MainSceneResourceDelegate(bool hasSSR, bool hasSSAO)
		: _hasSSR(hasSSR), _hasSSAO(hasSSAO)
		{
			_interface.BindResourceView(0, "SSR"_h);
			_interface.BindResourceView(1, "SSRConfidence"_h);
			_interface.BindResourceView(2, "SSAOTexture"_h);
		}

		bool _hasSSR = false, _hasSSAO = false;
	};
	
	static ParameterBox ConfigureMainSceneSelectors(
		bool hasSSR, bool hasSSAO, bool hasDistantIBL,
		const ForwardPlusLightScene::LightOperatorsMapping& lightOperatorMapping)
	{
		std::optional<ShadowOperatorDesc> dominantShadowOperator;
		if (lightOperatorMapping._dominantLightOperator != ~0u)
			if (lightOperatorMapping._dominantLightOperator < lightOperatorMapping._operatorInfos.size() && lightOperatorMapping._operatorInfos[lightOperatorMapping._dominantLightOperator]._shadowPreparerId != ~0u)
				dominantShadowOperator = lightOperatorMapping._priorityShadowPreparers[lightOperatorMapping._operatorInfos[lightOperatorMapping._dominantLightOperator]._shadowPreparerId];

		ParameterBox box;
		if (lightOperatorMapping._dominantLightOperator != ~0u) {
			auto uniformShapeCode = lightOperatorMapping._operatorInfos[lightOperatorMapping._dominantLightOperator]._uniformShapeCode;
			if (dominantShadowOperator) {
				// assume the shadow operator that will be associated is index 0
				Internal::MakeShadowResolveParam(dominantShadowOperator.value()).WriteShaderSelectors(box);
				box.SetParameter("DOMINANT_LIGHT_SHAPE", (unsigned)uniformShapeCode | 0x20u);
			} else {
				box.SetParameter("DOMINANT_LIGHT_SHAPE", (unsigned)uniformShapeCode);
			}
			if (lightOperatorMapping._staticShadowProbesCfg) box.SetParameter("SHADOW_PROBE", 1);
			if (lightOperatorMapping._dynamicShadowProbesCfg) box.SetParameter("DYNAMIC_SHADOW_PROBE", 1);
		}

		if (hasDistantIBL) box.SetParameter("SPECULAR_IBL", 1);
		if (hasSSR) box.SetParameter("SSR", 1);
		if (hasSSAO) box.SetParameter("SSAO", 1);

		return box;
	}

	static RenderStepFragmentInterface CreateForwardSceneFragment(
		std::shared_ptr<ForwardLightingCaptures> captures,
		std::shared_ptr<Techniques::ITechniqueDelegate> forwardIllumDelegate,
		bool includeBlending, bool includeDecals,
		bool hasSSR, bool hasSSAO, bool hasDistantIBL,
		const std::shared_ptr<Techniques::IShaderResourceDelegate>& sequencerResources,
		const ForwardPlusLightScene::LightOperatorsMapping& lightOperatorMapping)
	{
		RenderStepFragmentInterface result { PipelineType::Graphics };
		auto lightResolve = result.DefineAttachment(Techniques::AttachmentSemantics::ColorHDR).NoInitialState();
		auto depth = result.DefineAttachment(Techniques::AttachmentSemantics::MultisampleDepth).InitialState(BindFlag::ShaderResource).FinalState(BindFlag::DepthStencil);
		
		Techniques::FrameBufferDescFragment::SubpassDesc skySubpass;
		skySubpass.AppendOutput(lightResolve);
		skySubpass.SetDepthStencil(depth);
		skySubpass.SetName("Sky");
		if (captures->_skyOperator) {
			result.AddSubpass(
				std::move(skySubpass),
				[weakCaptures = std::weak_ptr<ForwardLightingCaptures>{captures}](SequenceIterator& iterator) {
					auto l = weakCaptures.lock();
					if (l) l->_skyOperator->Execute(iterator);
				});
		} else {
			// This sends a message back to the client to draw the sky
			result.AddSignalSubpass(std::move(skySubpass), "sky"_h);
		}

		Techniques::FrameBufferDescFragment::SubpassDesc mainSubpass;
		mainSubpass.AppendOutput(lightResolve);
		mainSubpass.SetDepthStencil(depth);
		mainSubpass.SetName("MainForward");

		// ShaderResource delegate requires the subpass to have views setup... perhaps we can do this another way if we get the views directly from the attachment reservation in the resource delegate
		if (hasSSR) {
			mainSubpass.AppendNonFrameBufferAttachmentView(result.DefineAttachment("SSReflection"_h).InitialState(BindFlag::ShaderResource));
			mainSubpass.AppendNonFrameBufferAttachmentView(result.DefineAttachment("SSRConfidence"_h).InitialState(BindFlag::ShaderResource));
		}
		if (hasSSAO)
			mainSubpass.AppendNonFrameBufferAttachmentView(result.DefineAttachment("ao-output"_h).InitialState(BindFlag::ShaderResource));
		auto resourceDelegate = std::make_shared<Internal::ShaderResourceSplitter>(
			captures->_lightScene->CreateMainSceneResourceDelegate(),
			std::make_shared<MainSceneResourceDelegate>(hasSSR, hasSSAO),
			sequencerResources);

		//
		Techniques::BatchFlags::BitField batches = Techniques::BatchFlags::Opaque;
		if (includeBlending) batches |= Techniques::BatchFlags::Blending;
		if (includeDecals) batches |= 1u<<Techniques::Services::GetInstance().ExtendedBatchCode("decal"_h);
		batches |= 1u<<Techniques::Services::GetInstance().ExtendedBatchCode("sky"_h);
		result.AddSubpass(
			std::move(mainSubpass), forwardIllumDelegate, batches, ConfigureMainSceneSelectors(hasSSR, hasSSAO, hasDistantIBL, lightOperatorMapping),
			std::move(resourceDelegate));

		return result;
	}

	class DecalPassResourceDelegate : public Techniques::IShaderResourceDelegate
	{
	public:
		void WriteResourceViews(Techniques::ParsingContext& context, const void* objectContext, uint64_t bindingFlags, IteratorRange<IResourceView**> dst) override
		{
			if (bindingFlags & (1ull<<uint64_t(0)))
				dst[0] = context._rpi->GetInputAttachmentView(0).get();
		}

		DecalPassResourceDelegate()
		{
			_interface.BindResourceView(0, "DepthTexture"_h);
		}
	};

	static RenderStepFragmentInterface CreateDecalFragment(
		std::shared_ptr<ForwardLightingCaptures> captures,
		std::shared_ptr<Techniques::ITechniqueDelegate> forwardIllumDelegate,
		const std::shared_ptr<Techniques::IShaderResourceDelegate>& sequencerResources)
	{
		RenderStepFragmentInterface result { PipelineType::Graphics };

		// Special subpass in which the depth buffer is assigned only as a input attachment (ie, we can read from it, but we will never write to it)
		Techniques::FrameBufferDescFragment::SubpassDesc decalSubpass;
		decalSubpass.AppendOutput(result.DefineAttachment(Techniques::AttachmentSemantics::ColorHDR));
		decalSubpass.AppendInput(result.DefineAttachment(Techniques::AttachmentSemantics::MultisampleDepth), TextureViewDesc{TextureViewDesc::Aspect::Depth});
		decalSubpass.SetName("Decal");

		auto resourceDelegate = std::make_shared<Internal::ShaderResourceSplitter>(
			captures->_lightScene->CreateMainSceneResourceDelegate(),
			std::make_shared<DecalPassResourceDelegate>(),
			sequencerResources);

		auto batchFlags = 1u<<Techniques::Services::GetInstance().ExtendedBatchCode("decal"_h);
		result.AddSubpass(
			std::move(decalSubpass), forwardIllumDelegate, batchFlags, {{"DECAL_PASS", "1"}},
			std::move(resourceDelegate));

		return result;
	}
	
	static RenderStepFragmentInterface CreateBlendingFragment(
		std::shared_ptr<ForwardLightingCaptures> captures,
		std::shared_ptr<Techniques::ITechniqueDelegate> forwardIllumDelegate,
		bool hasSSR, bool hasSSAO, bool hasDistantIBL,
		const std::shared_ptr<Techniques::IShaderResourceDelegate>& sequencerResources,
		const ForwardPlusLightScene::LightOperatorsMapping& lightOperatorMapping)
	{
		RenderStepFragmentInterface result { PipelineType::Graphics };

		// HACK -- when combined with the decal pass, there's ambiguity in the render pass for layouts for the depth stencil texture
		// the decal pass specifically asks for the depth aspect, which implies to the underlying code that the attachment only has a depth
		// aspect. We need to reference the stencil aspect here to ensure it's included in the layout flags (even though we technically don't know if there's actually a stencil aspect going to be present)
		Techniques::FrameBufferDescFragment::SubpassDesc mainSubpass;
		mainSubpass.AppendOutput(result.DefineAttachment(Techniques::AttachmentSemantics::ColorHDR));
		mainSubpass.SetDepthStencil(result.DefineAttachment(Techniques::AttachmentSemantics::MultisampleDepth), TextureViewDesc{TextureViewDesc::Aspect::DepthStencil});
		mainSubpass.SetName("MainBlending");

		if (hasSSR) {
			mainSubpass.AppendNonFrameBufferAttachmentView(result.DefineAttachment("SSReflection"_h).InitialState(BindFlag::ShaderResource));
			mainSubpass.AppendNonFrameBufferAttachmentView(result.DefineAttachment("SSRConfidence"_h).InitialState(BindFlag::ShaderResource));
		}
		if (hasSSAO)
			mainSubpass.AppendNonFrameBufferAttachmentView(result.DefineAttachment("ao-output"_h).InitialState(BindFlag::ShaderResource));

		auto resourceDelegate = std::make_shared<Internal::ShaderResourceSplitter>(
			captures->_lightScene->CreateMainSceneResourceDelegate(),
			std::make_shared<MainSceneResourceDelegate>(hasSSR, hasSSAO),
			sequencerResources);

		result.AddSubpass(
			std::move(mainSubpass), forwardIllumDelegate, Techniques::BatchFlags::Blending, ConfigureMainSceneSelectors(hasSSR, hasSSAO, hasDistantIBL, lightOperatorMapping),
			std::move(resourceDelegate));

		return result;
	}

	static ShadowProbes::Configuration MakeShadowProbeConfiguration(const ShadowOperatorDesc& opDesc)
	{
		ShadowProbes::Configuration result;
		assert(opDesc._width == opDesc._height);		// expecting square probe textures
		result._faceDims = opDesc._width;
		result._format = opDesc._format;
		result._singleSidedBias = opDesc._singleSidedBias;
		result._doubleSidedBias = opDesc._doubleSidedBias;
		return result;
	}

	static ForwardPlusLightScene::OperatorInfo AsOperatorInfo(const PositionalLightOperatorDesc& desc)
	{
		bool tilable = !(desc._flags & PositionalLightOperatorDesc::Flags::DominantLight);
		return {tilable ? ForwardPlusLightScene::OperatorInfo::Flags::TileableLight : 0u, Internal::AsUniformShapeCode(desc._shape)};
	}

	struct OperatorDigest
	{
		std::optional<ScreenSpaceReflectionsOperatorDesc> _ssr;
		std::optional<AmbientOcclusionOperatorDesc> _ssao;
		std::optional<TAAOperatorDesc> _taa;
		std::optional<ToneMapAcesOperatorDesc> _tonemapAces;
		std::optional<MultiSampleOperatorDesc> _msaa;
		std::optional<SkyTextureProcessorDesc> _skyTextureProcessor;
		std::optional<SkyOperatorDesc> _sky;
		std::optional<PostProcessOperator::CombinedDesc> _postProcess;
		std::optional<RefractionBufferOperatorDesc> _refractionBuffer;
		std::optional<DecalPassDesc> _decalPass;
		bool _hasPostProcessOperators = false;

		ForwardPlusLightScene::LightOperatorsMapping _lightOperatorsMapping;
		RasterizationLightTileOperatorDesc _tilingConfig;

		OperatorDigest(
			const ChainedOperatorDesc* globalOperatorsChain)
		{
			// Given a partially opaque set of operators, try to digest and interpret them in order so we know how to create
			// the light scene, and what operators to create

			bool gotTiledLightingConfig = false;
			auto* chain = globalOperatorsChain;
			while (chain) {
				switch(chain->_structureType) {
				case TypeHashCode<ScreenSpaceReflectionsOperatorDesc>:
					if (_ssr)
						Throw(std::runtime_error("Multiple SSR operators found, where only one expected"));
					_ssr = Internal::ChainedOperatorCast<ScreenSpaceReflectionsOperatorDesc>(*chain);
					break;

				case TypeHashCode<AmbientOcclusionOperatorDesc>:
					if (_ssao)
						Throw(std::runtime_error("Multiple SSAO operators found, where only one expected"));
					_ssao = Internal::ChainedOperatorCast<AmbientOcclusionOperatorDesc>(*chain);
					break;

				case TypeHashCode<ToneMapAcesOperatorDesc>:
					if (_tonemapAces)
						Throw(std::runtime_error("Multiple tonemap operators found, where only one expected"));
					_tonemapAces = Internal::ChainedOperatorCast<ToneMapAcesOperatorDesc>(*chain);
					break;

				case TypeHashCode<TAAOperatorDesc>:
					if (_taa)
						Throw(std::runtime_error("Multiple TAA operators found, where only one expected"));
					_taa = Internal::ChainedOperatorCast<TAAOperatorDesc>(*chain);
					break;

				case TypeHashCode<MultiSampleOperatorDesc>:
					if (_msaa)
						Throw(std::runtime_error("Multiple antialiasing operators found, where only one expected"));
					_msaa = Internal::ChainedOperatorCast<MultiSampleOperatorDesc>(*chain);
					break;

				case TypeHashCode<SkyOperatorDesc>:
					if (_sky)
						Throw(std::runtime_error("Multiple sky operators found, where only one expected"));
					_sky = Internal::ChainedOperatorCast<SkyOperatorDesc>(*chain);
					break;

				case TypeHashCode<SkyTextureProcessorDesc>:
					if (_skyTextureProcessor)
						Throw(std::runtime_error("Multiple sky operators found, where only one expected"));
					_skyTextureProcessor = Internal::ChainedOperatorCast<SkyTextureProcessorDesc>(*chain);
					break;

				case TypeHashCode<RasterizationLightTileOperatorDesc>:
					if (gotTiledLightingConfig)
						Throw(std::runtime_error("Multiple tiled lighting operators found, where only one expected"));
					_tilingConfig = Internal::ChainedOperatorCast<RasterizationLightTileOperatorDesc>(*chain);
					gotTiledLightingConfig = false;
					break;

				case TypeHashCode<RefractionBufferOperatorDesc>:
					if (_refractionBuffer)
						Throw(std::runtime_error("Multiple refraction buffer operators found, where only one expected"));
					_refractionBuffer = Internal::ChainedOperatorCast<RefractionBufferOperatorDesc>(*chain);
					break;

				case TypeHashCode<DecalPassDesc>:
					if (_decalPass)
						Throw(std::runtime_error("Multiple decal pass operators found, where only one expected"));
					_decalPass = Internal::ChainedOperatorCast<DecalPassDesc>(*chain);
					break;
				}
				chain = chain->_next;
			}

			_postProcess = PostProcessOperator::MakeCombinedDesc(globalOperatorsChain);

			// Map the light and shadow operator ids onto the underlying type of shadow (dynamically generated, shadow probes, etc)
			std::vector<uint64_t> hashedShadowPreparers;
			chain = globalOperatorsChain;
			int maxLightOperatorId = -1;
			while (chain) {
				switch(chain->_structureType) {
				case TypeHashCode<LightOperatorAssignment<PositionalLightOperatorDesc>>:
					{
						auto& op = Internal::ChainedOperatorCast<LightOperatorAssignment<PositionalLightOperatorDesc>>(*chain);

						if (_lightOperatorsMapping._operatorInfos.size() <= op._lightOperatorId)
							_lightOperatorsMapping._operatorInfos.resize(op._lightOperatorId+1);
						_lightOperatorsMapping._operatorInfos[op._lightOperatorId] = AsOperatorInfo(op._desc);

						if (op._desc._flags & PositionalLightOperatorDesc::Flags::DominantLight) {
							if (_lightOperatorsMapping._dominantLightOperator != ~0u)
								Throw(std::runtime_error("Multiple dominant light operators found, where only one expected"));
							_lightOperatorsMapping._dominantLightOperator = op._lightOperatorId;
						}
						maxLightOperatorId = std::max(maxLightOperatorId, int(op._lightOperatorId));
					}
					break;

				case TypeHashCode<LightOperatorAssignment<AmbientLightOperatorDesc>>:
					{
						auto& op = Internal::ChainedOperatorCast<LightOperatorAssignment<AmbientLightOperatorDesc>>(*chain);
						if (_lightOperatorsMapping._ambientLightOperator != ~0u)
							Throw(std::runtime_error("Multiple ambient light operators found, where only one expected"));
						_lightOperatorsMapping._ambientLightOperator = op._lightOperatorId;
						maxLightOperatorId = std::max(maxLightOperatorId, int(op._lightOperatorId));
					}
					break;

				case TypeHashCode<LightOperatorAssignment<ShadowOperatorDesc>>:
					{
						auto& op = Internal::ChainedOperatorCast<LightOperatorAssignment<ShadowOperatorDesc>>(*chain);
						if (op._desc._resolveType == ShadowResolveType::SemiStaticProbe || op._desc._resolveType == ShadowResolveType::SemiStaticAndDynamicProbe) {
							auto probeCfg = MakeShadowProbeConfiguration(op._desc);
							if (_lightOperatorsMapping._staticShadowProbesCfg && !(*_lightOperatorsMapping._staticShadowProbesCfg == probeCfg))
								Throw(std::runtime_error("Shadow probe operators conflict. ALl static shadow probe configurations must be compatible, and all dynamic shadow probe configurations must be compatible."));
							_lightOperatorsMapping._staticShadowProbesCfg = probeCfg;
							if (_lightOperatorsMapping._staticShadowProbeMask.size() <= op._lightOperatorId)
								_lightOperatorsMapping._staticShadowProbeMask.resize(op._lightOperatorId+1, false);
							_lightOperatorsMapping._staticShadowProbeMask[op._lightOperatorId] = true;
						}
						
						if (op._desc._resolveType == ShadowResolveType::DynamicProbe || op._desc._resolveType == ShadowResolveType::SemiStaticAndDynamicProbe) {
							auto probeCfg = MakeShadowProbeConfiguration(op._desc);
							if (_lightOperatorsMapping._dynamicShadowProbesCfg && !(*_lightOperatorsMapping._dynamicShadowProbesCfg == probeCfg))
								Throw(std::runtime_error("Shadow probe operators conflict. ALl static shadow probe configurations must be compatible, and all dynamic shadow probe configurations must be compatible."));
							_lightOperatorsMapping._dynamicShadowProbesCfg = probeCfg;
							if (_lightOperatorsMapping._dynamicShadowProbeMask.size() <= op._lightOperatorId)
								_lightOperatorsMapping._dynamicShadowProbeMask.resize(op._lightOperatorId+1, false);
							_lightOperatorsMapping._dynamicShadowProbeMask[op._lightOperatorId] = true;
						}

						if (op._desc._resolveType == ShadowResolveType::DepthTexture) {
							auto h = op._desc.GetHash();
							auto i = std::find(b2e(hashedShadowPreparers), h);
							if (i == hashedShadowPreparers.end()) {
								i = hashedShadowPreparers.insert(i, h);
								_lightOperatorsMapping._priorityShadowPreparers.push_back(op._desc);
							}

							if (_lightOperatorsMapping._operatorInfos.size() <= op._lightOperatorId)
								_lightOperatorsMapping._operatorInfos.resize(op._lightOperatorId+1);
							_lightOperatorsMapping._operatorInfos[op._lightOperatorId]._shadowPreparerId = unsigned(i-hashedShadowPreparers.begin());
						}
						maxLightOperatorId = std::max(maxLightOperatorId, int(op._lightOperatorId));
					}
					break;

				case TypeHashCode<LightOperatorAssignment<DecalLightOperatorDesc>>:
					{
						auto& op = Internal::ChainedOperatorCast<LightOperatorAssignment<DecalLightOperatorDesc>>(*chain);

						if (_lightOperatorsMapping._operatorInfos.size() <= op._lightOperatorId)
							_lightOperatorsMapping._operatorInfos.resize(op._lightOperatorId+1);
						_lightOperatorsMapping._operatorInfos[op._lightOperatorId] = {ForwardPlusLightScene::OperatorInfo::Flags::TileableDecal, 0};
						maxLightOperatorId = std::max(maxLightOperatorId, int(op._lightOperatorId));
					}
					break;
				}
				chain = chain->_next;
			}

			if (maxLightOperatorId >= 0) {
				_lightOperatorsMapping._operatorInfos.resize(maxLightOperatorId+1);
				_lightOperatorsMapping._staticShadowProbeMask.resize(maxLightOperatorId+1, false);
				_lightOperatorsMapping._dynamicShadowProbeMask.resize(maxLightOperatorId+1, false);
			}
		}
	};

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

	static LightingEngine::RasterizationLightTileOperator* GetLightTiler(LightingEngine::ILightScene& lightScene)
	{
		if (auto* forwardLightScene = (LightingEngine::ForwardPlusLightScene*)lightScene.QueryInterface(typeid(LightingEngine::ForwardPlusLightScene).hash_code()))
			return forwardLightScene->GetLightTiler();
		return nullptr;
	}

	static LightingEngine::Internal::DynamicShadowProbeScheduler* GetDynamicProbeScheduler(LightingEngine::ILightScene& lightScene)
	{
		if (auto* forwardLightScene = (LightingEngine::ForwardPlusLightScene*)lightScene.QueryInterface(typeid(LightingEngine::ForwardPlusLightScene).hash_code()))
			return forwardLightScene->_dynamicProbeScheduler.get();
		return nullptr;
	}

	struct ForwardLightingCaptures::SecondStageConstructionOperators
	{
		std::future<std::shared_ptr<HierarchicalDepthsOperator>> _futureHierarchicalDepths;
		std::future<std::shared_ptr<ScreenSpaceReflectionsOperator>> _futureSSR;
		std::future<std::shared_ptr<SSAOOperator>> _futureSSAO;
		std::future<std::shared_ptr<TAAOperator>> _futureTAA;
		std::future<std::shared_ptr<PostProcessOperator>> _futurePostProcess;
		std::future<std::shared_ptr<ToneMapAcesOperator>> _futureAces;
		std::future<std::shared_ptr<CopyToneMapOperator>> _futureCopyToneMap;
		std::future<std::shared_ptr<SkyOperator>> _futureSky;
		std::future<std::shared_ptr<RefractionBufferOperator>> _futureRefractionBuffer;
	};

	std::shared_ptr<ForwardLightingCaptures::SecondStageConstructionOperators> ForwardLightingCaptures::ConstructMainSequence(
		CompiledLightingTechnique& lightingTechnique,
		std::shared_ptr<Techniques::IPipelineAcceleratorPool> pipelineAccelerators,
		IteratorRange<const Techniques::PreregisteredAttachment*> preregisteredAttachments,
		const FrameBufferProperties& fbProps,
		const OperatorDigest& digest,
		const std::shared_ptr<Techniques::IShaderResourceDelegate>& sequencerResources,
		std::shared_ptr<Techniques::ITechniqueDelegate> depthMotionNormalRoughnessDelegate,
		std::shared_ptr<Techniques::ITechniqueDelegate> depthMotionDelegate,
		std::shared_ptr<Techniques::ITechniqueDelegate> forwardIllumDelegate_disableDepthWrite,
		std::shared_ptr<Techniques::ITechniqueDelegate> forwardIllumDelegate_equalDepthTest,
		std::shared_ptr<Techniques::ITechniqueDelegate> forwardIllumDelegate_decalPass)
	{
		Techniques::FragmentStitchingContext stitchingContext { preregisteredAttachments, Techniques::CalculateDefaultSystemFormats(*pipelineAccelerators->GetDevice()) };
		PreregisterAttachments(stitchingContext, fbProps);
		_hierarchicalDepthsOperator->PreregisterAttachments(stitchingContext, fbProps);
		if (_lightScene->GetLightTiler()) _lightScene->GetLightTiler()->PreregisterAttachments(stitchingContext, fbProps);
		if (_acesOperator) _acesOperator->PreregisterAttachments(stitchingContext, fbProps);
		if (_copyToneMapOperator) _copyToneMapOperator->PreregisterAttachments(stitchingContext, fbProps);
		if (_ssrOperator) _ssrOperator->PreregisterAttachments(stitchingContext, fbProps);
		if (_ssaoOperator) _ssaoOperator->PreregisterAttachments(stitchingContext, fbProps);
		if (_taaOperator) _taaOperator->PreregisterAttachments(stitchingContext, fbProps);
		if (_postProcessOperator) _postProcessOperator->PreregisterAttachments(stitchingContext, fbProps);
		if (_refractionBufferOperator) _refractionBufferOperator->PreregisterAttachments(stitchingContext, fbProps);

		auto& mainSequence = lightingTechnique.CreateSequence();
		mainSequence.CreateStep_CallFunction(
			[captures=shared_from_this()](SequenceIterator& iterator) {
				captures->SetupCameraJitter(*iterator._parsingContext, iterator.GetFrameToFrameProperties());
				if (auto tiler = GetLightTiler(*captures->_lightScene))
					tiler->UpdatePreFragmentUniforms(iterator);
			});

		mainSequence.CreateStep_VertexIABarrier();
		mainSequence.CreateStep_InvalidateUniforms();
		mainSequence.CreateStep_BringUpToDateUniforms();

		// Pre depth
		if (_ssrOperator) {
			mainSequence.CreateStep_RunFragments(CreateDepthMotionNormalFragment(depthMotionNormalRoughnessDelegate));
		} else {
			mainSequence.CreateStep_RunFragments(CreateDepthMotionFragment(depthMotionDelegate));
		}

		// Build hierarchical depths
		auto hierarchicalDepthsReg = mainSequence.CreateStep_RunFragments(_hierarchicalDepthsOperator->CreateFragment(fbProps));

		// Light tiling & configure lighting descriptors
		if (auto tiler = _lightScene->GetLightTiler()) {
			mainSequence.CreateStep_RunFragments(tiler->CreateInitFragment(fbProps));
			mainSequence.CreateStep_RunFragments(tiler->CreateFragment(fbProps));
		}
		mainSequence.ResolvePendingCreateFragmentSteps();

		// Calculate SSR & SSAO
		Sequence::FragmentInterfaceRegistration ssrFragmentReg, ssaoFragmentReg;
		if (_ssrOperator)
			ssrFragmentReg = mainSequence.CreateStep_RunFragments(_ssrOperator->CreateFragment(fbProps));
		if (_ssaoOperator)
			ssaoFragmentReg = mainSequence.CreateStep_RunFragments(_ssaoOperator->CreateFragment(fbProps));

		mainSequence.CreateStep_CallFunction(
			[captures=shared_from_this()](SequenceIterator& iterator) {
				captures->ConfigureParsingContext(*iterator._parsingContext);
				if (auto tiler = GetLightTiler(*captures->_lightScene))
					tiler->BarrierToReadingLayout(*iterator._threadContext);
				if (auto probeScheduler = GetDynamicProbeScheduler(*captures->_lightScene))
					probeScheduler->BarrierToReadingLayout(*iterator._parsingContext);
			});

		// Draw main scene
		Sequence::FragmentInterfaceRegistration mainSceneFragmentRegistration;
		if (!_refractionBufferOperator && !digest._decalPass) {

			// single subpass for opaque, decal & blending
			mainSceneFragmentRegistration = mainSequence.CreateStep_RunFragments(
				CreateForwardSceneFragment(
					shared_from_this(), forwardIllumDelegate_disableDepthWrite,
					true, true, _ssrOperator!=nullptr, _ssaoOperator!=nullptr, digest._skyTextureProcessor.has_value(),
					sequencerResources, digest._lightOperatorsMapping));

		} else {

			// split opaque / decal / blending and sort out copies and subpasses that go inbetween
			mainSceneFragmentRegistration = mainSequence.CreateStep_RunFragments(
				CreateForwardSceneFragment(
					shared_from_this(), forwardIllumDelegate_equalDepthTest,
					false, !digest._decalPass, _ssrOperator!=nullptr, _ssaoOperator!=nullptr, digest._skyTextureProcessor.has_value(),
					sequencerResources, digest._lightOperatorsMapping));

			std::shared_ptr<Techniques::IShaderResourceDelegate> refractionsResourceDelegate;
			if (_refractionBufferOperator) {
				mainSequence.CreateStep_RunFragments(_refractionBufferOperator->CreateFragment(fbProps));

				auto refractionsResourceDelegate=_refractionBufferOperator->CreateShaderResourceDelegate();
				mainSequence.CreateStep_CallFunction([refractionsResourceDelegate](SequenceIterator& iterator) { iterator._parsingContext->GetUniformDelegateManager()->BindShaderResourceDelegate(refractionsResourceDelegate); });
			}

			if (digest._decalPass) {
				if (digest._decalPass->_exposeRefractionBuffer && !_refractionBufferOperator)
					Throw(std::runtime_error("Refraction buffer will not be available for decal pass because a refraction buffer operator was not provided"));

				mainSequence.CreateStep_RunFragments(
					CreateDecalFragment(shared_from_this(), forwardIllumDelegate_decalPass, sequencerResources));
			}

			mainSequence.CreateStep_RunFragments(
				CreateBlendingFragment(
					shared_from_this(), forwardIllumDelegate_disableDepthWrite,
					_ssrOperator!=nullptr, _ssaoOperator!=nullptr, digest._skyTextureProcessor.has_value(),
					sequencerResources, digest._lightOperatorsMapping));

			if (_refractionBufferOperator)
				mainSequence.CreateStep_CallFunction([refractionsResourceDelegate](SequenceIterator& iterator) { iterator._parsingContext->GetUniformDelegateManager()->UnbindShaderResourceDelegate(*refractionsResourceDelegate); });

		}

		// simplify uniforms before going into post processing steps
		mainSequence.CreateStep_CallFunction(
			[captures=shared_from_this()](SequenceIterator& iterator) {
				captures->ReleaseParsingContext(*iterator._parsingContext);	// almost need a "finally" step for this, because it may not be called on exception
			});
		mainSequence.CreateStep_BringUpToDateUniforms();

		// Post processing
		Sequence::FragmentInterfaceRegistration toneMapReg, taaFragmentReg, postProcessReg;
		if (_taaOperator)
			taaFragmentReg = mainSequence.CreateStep_RunFragments(_taaOperator->CreateFragment(fbProps));
		if (_acesOperator) {
			toneMapReg = mainSequence.CreateStep_RunFragments(_acesOperator->CreateFragment(fbProps));
		} else {
			assert(_copyToneMapOperator);
			toneMapReg = mainSequence.CreateStep_RunFragments(_copyToneMapOperator->CreateFragment(fbProps));
		}
		if (_postProcessOperator)
			postProcessReg = mainSequence.CreateStep_RunFragments(_postProcessOperator->CreateFragment(fbProps));

		lightingTechnique.CompleteConstruction(std::move(pipelineAccelerators), stitchingContext, fbProps);

		// Some operators requires a second stage construction, which must be done after we've finalized the frame buffer desc(s)
		// This is because low level graphics pipelines used the FrameBufferDesc as a construction parameter
		// It also gives the operator full context about how it's going to be used
		auto ops = std::make_shared<SecondStageConstructionOperators>();
		if (_skyOperator)
			ops->_futureSky = Internal::SecondStageConstruction(*_skyOperator, Internal::AsFrameBufferTarget(mainSequence, mainSceneFragmentRegistration));
		if (_ssrOperator)
			ops->_futureSSR = Internal::SecondStageConstruction(*_ssrOperator, Internal::AsFrameBufferTarget(mainSequence, ssrFragmentReg));
		if (_ssaoOperator)
			ops->_futureSSAO = Internal::SecondStageConstruction(*_ssaoOperator, Internal::AsFrameBufferTarget(mainSequence, ssaoFragmentReg));
		ops->_futureHierarchicalDepths = Internal::SecondStageConstruction(*_hierarchicalDepthsOperator, Internal::AsFrameBufferTarget(mainSequence, hierarchicalDepthsReg));
		if (_taaOperator)
			ops->_futureTAA = Internal::SecondStageConstruction(*_taaOperator, Internal::AsFrameBufferTarget(mainSequence, taaFragmentReg));
		if (_postProcessOperator)
			ops->_futurePostProcess = Internal::SecondStageConstruction(*_postProcessOperator, Internal::AsFrameBufferTarget(mainSequence, postProcessReg));
		if (_acesOperator)
			ops->_futureAces = Internal::SecondStageConstruction(*_acesOperator, Internal::AsFrameBufferTarget(mainSequence, toneMapReg));
		if (_copyToneMapOperator)
			ops->_futureCopyToneMap = Internal::SecondStageConstruction(*_copyToneMapOperator, Internal::AsFrameBufferTarget(mainSequence, toneMapReg));
		if (_refractionBufferOperator)
			ops->_futureRefractionBuffer = Internal::SecondStageConstruction(*_refractionBufferOperator, Internal::AsFrameBufferTarget(mainSequence, toneMapReg));
		return ops;
	}

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

	void CreateForwardLightingTechnique(
		std::promise<std::shared_ptr<CompiledLightingTechnique>>&& promise,
		const std::shared_ptr<Techniques::IPipelineAcceleratorPool>& pipelineAccelerators,
		const std::shared_ptr<Techniques::PipelineCollection>& pipelinePool,
		const std::shared_ptr<SharedTechniqueDelegateBox>& techDelBox,
		const ChainedOperatorDesc* globalOperators,
		const std::shared_future<std::shared_ptr<ILightScene>>& future,
		IteratorRange<const Techniques::PreregisteredAttachment*> preregisteredAttachmentsInit)
	{
		struct ConstructionHelper
		{
			// main technique delegates
			SharedTechniqueDelegateBox::TechniqueDelegateFuture _depthMotionNormalRoughnessDelegate;
			SharedTechniqueDelegateBox::TechniqueDelegateFuture _depthMotionDelegate;
			SharedTechniqueDelegateBox::TechniqueDelegateFuture _forwardIllumDelegate_disableDepthWrite;
			SharedTechniqueDelegateBox::TechniqueDelegateFuture _forwardIllumDelegate_equalDepthTest;
			SharedTechniqueDelegateBox::TechniqueDelegateFuture _forwardIllumDelegate_decalPass;

			std::shared_future<std::shared_ptr<ILightScene>> _lightSceneFuture;
			std::future<std::shared_ptr<Techniques::IShaderResourceDelegate>> _sequencerResources;
		};
		auto helper = std::make_shared<ConstructionHelper>();

		helper->_lightSceneFuture = future;
		helper->_sequencerResources = Internal::CreateDefaultSequencerResourceDelegate();

		OperatorDigest digest { globalOperators };

		helper->_depthMotionNormalRoughnessDelegate = techDelBox->GetGBufferDelegate(GBufferDelegateType::DepthMotionNormalRoughness);
		helper->_depthMotionDelegate = techDelBox->GetGBufferDelegate(GBufferDelegateType::DepthMotion);
		helper->_forwardIllumDelegate_disableDepthWrite = techDelBox->GetForwardIllumDelegate_DisableDepthWrite();
		helper->_forwardIllumDelegate_equalDepthTest = techDelBox->GetForwardIllumDelegate_EqualDepthTest();
		helper->_forwardIllumDelegate_decalPass = techDelBox->GetForwardIllumDelegate_DecalPass();

		auto resolution = Internal::ExtractOutputResolution(preregisteredAttachmentsInit);

		std::vector<Techniques::PreregisteredAttachment> preregisteredAttachments { preregisteredAttachmentsInit.begin(), preregisteredAttachmentsInit.end() };

		::Assets::PollToPromise(
			std::move(promise),
			[helper](auto timeout) {
				auto timeoutTime = std::chrono::steady_clock::now() + timeout;
				if (Internal::MarkerTimesOut(helper->_lightSceneFuture, timeoutTime)) return ::Assets::PollStatus::Continue;
				if (Internal::MarkerTimesOut(helper->_depthMotionNormalRoughnessDelegate, timeoutTime)) return ::Assets::PollStatus::Continue;
				if (Internal::MarkerTimesOut(helper->_depthMotionDelegate, timeoutTime)) return ::Assets::PollStatus::Continue;
				if (Internal::MarkerTimesOut(helper->_forwardIllumDelegate_disableDepthWrite, timeoutTime)) return ::Assets::PollStatus::Continue;
				if (Internal::MarkerTimesOut(helper->_forwardIllumDelegate_equalDepthTest, timeoutTime)) return ::Assets::PollStatus::Continue;
				if (Internal::MarkerTimesOut(helper->_forwardIllumDelegate_decalPass, timeoutTime)) return ::Assets::PollStatus::Continue;
				if (Internal::MarkerTimesOut(helper->_sequencerResources, timeoutTime)) return ::Assets::PollStatus::Continue;
				return ::Assets::PollStatus::Finish;
			},
			[helper, techDelBox, pipelineAccelerators, pipelinePool, preregisteredAttachments=std::move(preregisteredAttachments), resolution, digest=std::move(digest)]
			(std::promise<std::shared_ptr<CompiledLightingTechnique>>&& thatPromise) {

				TRY {
					auto captures = std::make_shared<ForwardLightingCaptures>();
					captures->_lightScene = checked_pointer_cast<ForwardPlusLightScene>(helper->_lightSceneFuture.get());

					captures->_forwardLightingSemiConstant = Techniques::CreateSemiConstantDescriptorSet(
						*techDelBox->_forwardLightingDescSetTemplate, "ForwardLighting", PipelineType::Graphics, *pipelinePool->GetDevice());
					if (digest._decalPass)
						captures->_forwardLightingDecalSemiConstant = Techniques::CreateSemiConstantDescriptorSet(
							*techDelBox->_decalPassDescSetTemplate, "ForwardLightingDecal", PipelineType::Graphics, *pipelinePool->GetDevice());

					// operators
					auto msaaSamples = digest._msaa ? digest._msaa->_samples : TextureSamples::Create(); 
					captures->_hierarchicalDepthsOperator = std::make_shared<HierarchicalDepthsOperator>(pipelinePool);
					if (digest._sky)
						captures->_skyOperator = std::make_shared<SkyOperator>(pipelinePool, *digest._sky);
					if (digest._ssr)
						captures->_ssrOperator = std::make_shared<ScreenSpaceReflectionsOperator>(pipelinePool, *digest._ssr, ScreenSpaceReflectionsOperator::IntegrationParams{digest._skyTextureProcessor.has_value()});
					if (digest._ssao)
						captures->_ssaoOperator = std::make_shared<SSAOOperator>(pipelinePool, *digest._ssao, SSAOOperator::IntegrationParams{true});
					if (digest._taa)
						captures->_taaOperator = std::make_shared<TAAOperator>(pipelinePool, *digest._taa);
					if (digest._postProcess)
						captures->_postProcessOperator = std::make_shared<PostProcessOperator>(pipelinePool, *digest._postProcess);

					ToneMapIntegrationParams toneMapIntegrationParams;
					toneMapIntegrationParams._inputAttachment = digest._taa.has_value() ? "AAOutput"_h : Techniques::AttachmentSemantics::ColorHDR;
					toneMapIntegrationParams._outputAttachment = Techniques::AttachmentSemantics::ColorLDR;
					if (digest._postProcess.has_value()) {
						toneMapIntegrationParams._outputAttachment = "PostProcessInput"_h;
						toneMapIntegrationParams._outputState = BindFlag::UnorderedAccess;
					}
					toneMapIntegrationParams._preferPixelShaderPath = !digest._taa.has_value() && !digest._postProcess.has_value();
					if (digest._tonemapAces) {
						captures->_acesOperator = std::make_shared<ToneMapAcesOperator>(pipelinePool, *digest._tonemapAces, toneMapIntegrationParams);
					} else {
						captures->_copyToneMapOperator = std::make_shared<CopyToneMapOperator>(pipelinePool, toneMapIntegrationParams);
					}

					if (digest._skyTextureProcessor) {
						captures->_skyTextureProcessor = CreateSkyTextureProcessor(
							*digest._skyTextureProcessor, captures->_skyOperator,
							captures->MakeOnSkyTextureUpdate(),
							nullptr);
						if (captures->_lightScene->_ambientResourcesScheduler)
							captures->_lightScene->_ambientResourcesScheduler->BindSkyTextureProcessor(captures->_skyTextureProcessor);
					}

					if (digest._refractionBuffer)
						captures->_refractionBufferOperator = std::make_shared<RefractionBufferOperator>(pipelinePool, *digest._refractionBuffer);

					auto depthMotionNormalRoughnessDelegate = helper->_depthMotionNormalRoughnessDelegate.get();
					auto depthMotionDelegate = helper->_depthMotionDelegate.get();
					auto forwardIllumDelegate_disableDepthWrite = helper->_forwardIllumDelegate_disableDepthWrite.get();
					auto forwardIllumDelegate_equalDepthTest = helper->_forwardIllumDelegate_equalDepthTest.get();
					auto forwardIllumDelegate_decalPass = helper->_forwardIllumDelegate_decalPass.get();
					auto sequencerResources = helper->_sequencerResources.get();

					auto lightingTechnique = std::make_shared<CompiledLightingTechnique>();
					lightingTechnique->_depVal = ::Assets::GetDepValSys().Make();
					lightingTechnique->_depVal.RegisterDependency(depthMotionNormalRoughnessDelegate->GetDependencyValidation());
					lightingTechnique->_depVal.RegisterDependency(depthMotionDelegate->GetDependencyValidation());
					lightingTechnique->_depVal.RegisterDependency(forwardIllumDelegate_disableDepthWrite->GetDependencyValidation());
					lightingTechnique->_depVal.RegisterDependency(forwardIllumDelegate_equalDepthTest->GetDependencyValidation());
					lightingTechnique->_depVal.RegisterDependency(forwardIllumDelegate_decalPass->GetDependencyValidation());

					captures->_lightScene->_queryInterfaceHelper = lightingTechnique->_queryInterfaceHelper =
						[captures=captures.get()](uint64_t typeCode) -> void* {
							switch (typeCode) {
							case TypeHashCode<IBloom>:
								return (IBloom*)captures->_acesOperator.get();
							case TypeHashCode<IExposure>:
								return (IExposure*)captures->_acesOperator.get();
							case TypeHashCode<ISSAmbientOcclusion>:
								return (ISSAmbientOcclusion*)captures->_ssaoOperator.get();
							case TypeHashCode<ILightScene>:
								return (ILightScene*)captures->_lightScene.get();
							}
							return nullptr;
						};

					// Prepare shadows sequence
					lightingTechnique->CreateDynamicSequence(
						[captures](SequenceIterator& iterator, Sequence& sequence) {
							captures->DoShadowPrepare(iterator, sequence);
							captures->_lightScene->Prerender(*iterator._threadContext);
						});

					// main sequence & setup second stage construction
					FrameBufferProperties fbProps { resolution[0], resolution[1], msaaSamples };
					auto secondStageHelper = captures->ConstructMainSequence(
						*lightingTechnique,
						pipelineAccelerators,
						preregisteredAttachments, fbProps, digest, sequencerResources,
						depthMotionNormalRoughnessDelegate, depthMotionDelegate,
						forwardIllumDelegate_disableDepthWrite, forwardIllumDelegate_equalDepthTest, forwardIllumDelegate_decalPass);

					::Assets::PollToPromise(
						std::move(thatPromise),
						[secondStageHelper](auto timeout) {
							auto timeoutTime = std::chrono::steady_clock::now() + timeout;
							if (secondStageHelper->_futureHierarchicalDepths.valid() && Internal::MarkerTimesOut(secondStageHelper->_futureHierarchicalDepths, timeoutTime)) return ::Assets::PollStatus::Continue;
							if (secondStageHelper->_futureSSR.valid() && Internal::MarkerTimesOut(secondStageHelper->_futureSSR, timeoutTime)) return ::Assets::PollStatus::Continue;
							if (secondStageHelper->_futureSSAO.valid() && Internal::MarkerTimesOut(secondStageHelper->_futureSSAO, timeoutTime)) return ::Assets::PollStatus::Continue;
							if (secondStageHelper->_futureTAA.valid() && Internal::MarkerTimesOut(secondStageHelper->_futureTAA, timeoutTime)) return ::Assets::PollStatus::Continue;
							if (secondStageHelper->_futurePostProcess.valid() && Internal::MarkerTimesOut(secondStageHelper->_futurePostProcess, timeoutTime)) return ::Assets::PollStatus::Continue;
							if (secondStageHelper->_futureAces.valid() && Internal::MarkerTimesOut(secondStageHelper->_futureAces, timeoutTime)) return ::Assets::PollStatus::Continue;
							if (secondStageHelper->_futureCopyToneMap.valid() && Internal::MarkerTimesOut(secondStageHelper->_futureCopyToneMap, timeoutTime)) return ::Assets::PollStatus::Continue;
							if (secondStageHelper->_futureSky.valid() && Internal::MarkerTimesOut(secondStageHelper->_futureSky, timeoutTime)) return ::Assets::PollStatus::Continue;
							if (secondStageHelper->_futureRefractionBuffer.valid() && Internal::MarkerTimesOut(secondStageHelper->_futureRefractionBuffer, timeoutTime)) return ::Assets::PollStatus::Continue;
							return ::Assets::PollStatus::Finish;
						},
						[secondStageHelper, lightingTechnique, captures]() {
							// Shake out any exceptions
							secondStageHelper->_futureHierarchicalDepths.get();
							if (secondStageHelper->_futureSSR.valid()) secondStageHelper->_futureSSR.get();
							if (secondStageHelper->_futureSSAO.valid()) secondStageHelper->_futureSSAO.get();
							if (secondStageHelper->_futureTAA.valid()) secondStageHelper->_futureTAA.get();
							if (secondStageHelper->_futurePostProcess.valid()) secondStageHelper->_futurePostProcess.get();
							if (secondStageHelper->_futureAces.valid()) secondStageHelper->_futureAces.get();
							if (secondStageHelper->_futureCopyToneMap.valid()) secondStageHelper->_futureCopyToneMap.get();
							if (secondStageHelper->_futureSky.valid()) secondStageHelper->_futureSky.get();
							if (secondStageHelper->_futureRefractionBuffer.valid()) secondStageHelper->_futureRefractionBuffer.get();

							// register dep vals for operators after we've done their second-stage-construction
							auto RegisterDep = [dp=lightingTechnique->_depVal](const ::Assets::DependencyValidation& dp2) mutable { if (dp2) dp.RegisterDependency(dp2); };
							RegisterDep(captures->_hierarchicalDepthsOperator->GetDependencyValidation());
							if (captures->_ssrOperator)
								RegisterDep(captures->_ssrOperator->GetDependencyValidation());
							if (captures->_ssaoOperator)
								RegisterDep(captures->_ssaoOperator->GetDependencyValidation());
							if (captures->_taaOperator)
								RegisterDep(captures->_taaOperator->GetDependencyValidation());
							if (captures->_postProcessOperator)
								RegisterDep(captures->_postProcessOperator->GetDependencyValidation());
							if (captures->_acesOperator)
								RegisterDep(captures->_acesOperator->GetDependencyValidation());
							if (captures->_copyToneMapOperator)
								RegisterDep(captures->_copyToneMapOperator->GetDependencyValidation());
							if (captures->_skyOperator)
								RegisterDep(captures->_skyOperator->GetDependencyValidation());
							if (captures->_refractionBufferOperator)
								RegisterDep(captures->_refractionBufferOperator->GetDependencyValidation());

							// Everything finally finished
							return lightingTechnique;
						});
				} CATCH(...) {
					thatPromise.set_exception(std::current_exception());
				} CATCH_END
			});
	}

	void CreateForwardPlusLightScene(
		std::promise<std::shared_ptr<ILightScene>>&& promise,
		const std::shared_ptr<Techniques::IPipelineAcceleratorPool>& pipelineAccelerators,
		const std::shared_ptr<Techniques::PipelineCollection>& pipelinePool,
		const std::shared_ptr<SharedTechniqueDelegateBox>& techDelBox,
		const ChainedOperatorDesc* globalOperators)
	{
		TRY {
			OperatorDigest digest { globalOperators };

			std::promise<std::shared_ptr<ForwardPlusLightScene>> specializedPromise;
			auto specializedFuture = specializedPromise.get_future();
			ForwardPlusLightScene::IntegrationParams integrationParams;
			integrationParams._specularIBLEnabled = digest._skyTextureProcessor.has_value();
			ForwardPlusLightScene::ConstructToPromise(
				std::move(specializedPromise),
				ForwardPlusLightScene::ConstructionServices{pipelineAccelerators, pipelinePool, techDelBox},
				std::move(digest._lightOperatorsMapping),
				digest._tilingConfig, integrationParams);

			// awkwardly convert promise types
			::Assets::WhenAll(std::move(specializedFuture)).ThenConstructToPromise(
				std::move(promise),
				[](auto&& input) { return std::move(input); });
		} CATCH (...) {
			promise.set_exception(std::current_exception());
		} CATCH_END
	}

}}

