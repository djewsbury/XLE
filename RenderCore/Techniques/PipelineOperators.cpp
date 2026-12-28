// Distributed under the MIT License (See
// accompanying file "LICENSE" or the website
// http://www.opensource.org/licenses/mit-license.php)

#include "PipelineOperators.h"
#include "RenderPass.h"
#include "ParsingContext.h"
#include "PipelineLayoutDelegate.h"
#include "DrawablesInternal.h"
#include "DrawableDelegates.h"
#include "PipelineAcceleratorInternal.h"		// for BoundUniformsPool
#include "../Assets/PredefinedPipelineLayout.h"
#include "../Metal/DeviceContext.h"
#include "../Metal/InputLayout.h"
#include "../Metal/Shader.h"
#include "../Metal/ObjectFactory.h"
#include "../ShaderService.h"		// for ShaderCompileResourceName::CalculateHash
#include "../../Assets/Assets.h"
#include "../../Assets/Marker.h"
#include "../../Assets/Continuation.h"
#include "../../xleres/FileList.h"

namespace RenderCore { namespace Techniques
{
	static const UniformsStreamInterface s_usiNull;

	class VertexGeneratorOperator : public IShaderOperator
	{
	public:
		std::shared_ptr<Metal::GraphicsPipeline> _pipeline;
		std::shared_ptr<ICompiledPipelineLayout> _pipelineLayout;
		BoundUniformsPool _boundUniforms;
		std::shared_ptr<Assets::PredefinedPipelineLayout> _predefinedPipelineLayout;

		::Assets::DependencyValidation GetDependencyValidation() const override { return _depVal; }
		::Assets::DependencyValidation _depVal;

		virtual void Draw(
			ParsingContext& parsingContext,
			unsigned vertexCount,
			const UniformsStreamInterface* usi, const UniformsStream& us, IteratorRange<const IDescriptorSet* const*> descSets) override
		{
			auto& sysUsi = parsingContext.GetUniformDelegateManager()->GetInterfaceGraphics();
			auto& boundUniforms = usi ? _boundUniforms.Get(*_pipeline, sysUsi, *usi) : _boundUniforms.Get(*_pipeline, sysUsi);

			auto& metalContext = *Metal::DeviceContext::Get(parsingContext.GetThreadContext());
			auto encoder = metalContext.BeginGraphicsEncoder(*_pipelineLayout);

			// A little awkward, but mirroring what we do in Drawables::Draw(), we set the viewport immediately after beginning
			// the encoder. This might be better if we made this a DeviceContext function, rather than an encoder function
			//	-- and just called it after beginning the render pass
			auto viewport = parsingContext.GetViewport();
			Rect2D scissorRect { (int)viewport._x, (int)viewport._y, (unsigned)viewport._width, (unsigned)viewport._height };
			encoder.Bind(MakeIteratorRange(&viewport, &viewport+1), MakeIteratorRange(&scissorRect, &scissorRect+1));

			ApplyUniformsGraphics(*parsingContext.GetUniformDelegateManager(), metalContext, encoder, parsingContext, boundUniforms, 0);
			if (!descSets.empty())
				boundUniforms.ApplyDescriptorSets(metalContext, encoder, descSets, 1);
			boundUniforms.ApplyLooseUniforms(metalContext, encoder, us, 1);
			
			encoder.Draw(*_pipeline, vertexCount);
		}

		virtual void Draw(
			IThreadContext& threadContext,
			unsigned vertexCount,
			const UniformsStreamInterface* usi, const UniformsStream& us, IteratorRange<const IDescriptorSet* const*> descSets) override
		{
			auto& metalContext = *Metal::DeviceContext::Get(threadContext);
			auto encoder = metalContext.BeginGraphicsEncoder(*_pipelineLayout);

			if (usi) {
				auto& boundUniforms = _boundUniforms.Get(*_pipeline, *usi);
				if (!descSets.empty())
					boundUniforms.ApplyDescriptorSets(metalContext, encoder, descSets, 0);
				boundUniforms.ApplyLooseUniforms(metalContext, encoder, us, 0);
			} else {
				auto& boundUniforms = _boundUniforms.Get(*_pipeline, s_usiNull);
				boundUniforms.ApplyLooseUniforms(metalContext, encoder, us, 0);
			}
			
			encoder.Draw(*_pipeline, vertexCount);
		}

		virtual const Assets::PredefinedPipelineLayout& GetPredefinedPipelineLayout() const override
		{
			if (!_predefinedPipelineLayout)
				Throw(std::runtime_error("Cannot get a predefined pipeline layout from a shader operator that was constructed directly from a compiled pipeline layout"));
			return *_predefinedPipelineLayout;
		}

		// ICompiledPipelineLayout
		static void ConstructToPromise(
			std::promise<std::shared_ptr<VertexGeneratorOperator>>&& promise,
			const std::shared_ptr<PipelineCollection>& pool,
			const std::shared_ptr<GraphicsPipelineDesc>& pipelineDesc,
			const ParameterBox& selectors,
			const std::shared_ptr<ICompiledPipelineLayout>& pipelineLayout,
			Topology topology,
			const FrameBufferTarget& fbTarget)
		{
			assert(pool);
			VertexInputStates vInputStates { {}, {}, topology };
			const ParameterBox* selectorList[] { &selectors };
			auto pipelineFuture = std::make_shared<::Assets::Marker<Techniques::GraphicsPipelineAndLayout>>();
			pool->CreateGraphicsPipeline(pipelineFuture->AdoptPromise(), pipelineLayout, pipelineDesc, MakeIteratorRange(selectorList), vInputStates, fbTarget);
			::Assets::WhenAll(pipelineFuture).ThenConstructToPromise(
				std::move(promise),
				[pipelineLayout=pipelineLayout](auto pipelineAndLayout) {
					auto op = std::make_shared<VertexGeneratorOperator>();
					op->_depVal = pipelineAndLayout.GetDependencyValidation();
					op->_pipelineLayout = std::move(pipelineAndLayout._layout);
					op->_pipeline = std::move(pipelineAndLayout._pipeline);
					return op;
				});
		}

		// just auto pipeline layout
		static void ConstructToPromise(
			std::promise<std::shared_ptr<VertexGeneratorOperator>>&& promise,
			const std::shared_ptr<PipelineCollection>& pool,
			const std::shared_ptr<GraphicsPipelineDesc>& pipelineDesc,
			const ParameterBox& selectors,
			Topology topology,
			const FrameBufferTarget& fbTarget)
		{
			assert(pool);
			VertexInputStates vInputStates { {}, {}, topology };
			const ParameterBox* selectorList[] { &selectors };
			auto pipelineFuture = std::make_shared<::Assets::Marker<Techniques::GraphicsPipelineAndLayout>>();
			pool->CreateGraphicsPipeline(pipelineFuture->AdoptPromise(), {}, pipelineDesc, MakeIteratorRange(selectorList), vInputStates, fbTarget);
			::Assets::WhenAll(pipelineFuture).ThenConstructToPromise(
				std::move(promise),
				[](auto pipelineAndLayout) {
					auto op = std::make_shared<VertexGeneratorOperator>();
					op->_depVal = pipelineAndLayout.GetDependencyValidation();
					op->_pipelineLayout = std::move(pipelineAndLayout._layout);
					op->_pipeline = std::move(pipelineAndLayout._pipeline);
					return op;
				});
		}

		// pipeline layout asset (by name)
		static void ConstructToPromise(
			std::promise<std::shared_ptr<VertexGeneratorOperator>>&& promise,
			const std::shared_ptr<PipelineCollection>& pool,
			const std::shared_ptr<GraphicsPipelineDesc>& pipelineDesc,
			const ParameterBox& selectors,
			StringSection<> pipelineLayoutAssetName,
			Topology topology,
			const FrameBufferTarget& fbTarget)
		{
			assert(pool);
			auto futurePipelineLayout = ::Assets::GetAssetFuturePtr<RenderCore::Assets::PredefinedPipelineLayout>(pipelineLayoutAssetName);
			::Assets::WhenAll(std::move(futurePipelineLayout)).ThenConstructToPromise(
				std::move(promise),
				[pool, selectors, plname=pipelineLayoutAssetName.AsString(), pipelineDesc, topology, fbDesc=*fbTarget._fbDesc, spIdx=fbTarget._subpassIdx](auto&& promise, const auto& predefinedPipelineLayout) {
					
					auto pipelineFuture = std::make_shared<::Assets::Marker<Techniques::GraphicsPipelineAndLayout>>();
					const ParameterBox* selectorList[] { &selectors };
					VertexInputStates vInputStates { {}, {}, topology };
					pool->CreateGraphicsPipeline(pipelineFuture->AdoptPromise(), {predefinedPipelineLayout, Hash64(plname), std::string{plname}}, pipelineDesc, MakeIteratorRange(selectorList), vInputStates, FrameBufferTarget{&fbDesc, spIdx});

					::Assets::WhenAll(pipelineFuture).ThenConstructToPromise(
						std::move(promise),
						[predefinedPipelineLayout](auto pipelineAndLayout) {
							auto op = std::make_shared<VertexGeneratorOperator>();
							::Assets::DependencyValidationMarker depVals[] { pipelineAndLayout.GetDependencyValidation(), predefinedPipelineLayout->GetDependencyValidation() };
							op->_depVal = ::Assets::GetDepValSys().MakeOrReuse(MakeIteratorRange(depVals));
							op->_pipelineLayout = std::move(pipelineAndLayout._layout);
							op->_pipeline = std::move(pipelineAndLayout._pipeline);
							op->_predefinedPipelineLayout = predefinedPipelineLayout;
							return op;
						});
				});
		}
	};

	static std::shared_ptr<GraphicsPipelineDesc> CreatePipelineDesc(ShaderCompileResourceName&& vertexShader, ShaderCompileResourceName&& pixelShader, const PixelOutputStates& po)
	{
		auto pipelineDesc = std::make_shared<GraphicsPipelineDesc>();
		pipelineDesc->_shaders[(unsigned)ShaderStage::Vertex] = std::move(vertexShader);
		pipelineDesc->_shaders[(unsigned)ShaderStage::Pixel] = std::move(pixelShader);
		pipelineDesc->_depthStencil = po._depthStencilState;
		pipelineDesc->_rasterization = po._rasterizationState;
		pipelineDesc->_blend = {po._attachmentBlendStates.begin(), po._attachmentBlendStates.end()};
		while (pipelineDesc->_blend.size() < po._fbDesc->GetSubpasses()[po._subpassIdx].GetOutputs().size())
			pipelineDesc->_blend.push_back(AttachmentBlendDesc{});		// fill in remaining with defaults
		return pipelineDesc;
	}

	static std::shared_ptr<GraphicsPipelineDesc> CreatePipelineDesc(FullViewportOperatorSubType subType, ShaderCompileResourceName&& pixelShader, const PixelOutputStates& po)
	{
		ShaderCompileResourceName vs;
		if (subType == FullViewportOperatorSubType::DisableDepth) {
			vs = ShaderCompileResourceName{BASIC2D_VERTEX_HLSL, "fullscreen_viewfrustumvector"};
		} else if (subType == FullViewportOperatorSubType::Flip) {
			vs = ShaderCompileResourceName{BASIC2D_VERTEX_HLSL, "fullscreen_flip_viewfrustumvector"};
		} else {
			assert(subType == FullViewportOperatorSubType::MaxDepth);
			vs = ShaderCompileResourceName{BASIC2D_VERTEX_HLSL, "fullscreen_viewfrustumvector_deep"};
		}

		return CreatePipelineDesc(std::move(vs), std::move(pixelShader), po);
	}

	::Assets::PtrToMarkerPtr<IShaderOperator> CreateFullViewportOperator(
		const std::shared_ptr<PipelineCollection>& pool,
		FullViewportOperatorSubType subType,
		StringSection<> pixelShader,
		const ParameterBox& selectors,
		const std::shared_ptr<ICompiledPipelineLayout>& pipelineLayout,
		const PixelOutputStates& po)
	{
		assert(!pixelShader.IsEmpty());
		auto pipelineDesc = CreatePipelineDesc(subType, MakeShaderCompileResourceName(pixelShader), po);
		auto op = ::Assets::GetAssetMarkerPtr<VertexGeneratorOperator>(pool, pipelineDesc, selectors, pipelineLayout, Topology::TriangleStrip, FrameBufferTarget{po._fbDesc, po._subpassIdx});
		return *reinterpret_cast<::Assets::PtrToMarkerPtr<IShaderOperator>*>(&op);
	}

	::Assets::PtrToMarkerPtr<IShaderOperator> CreateFullViewportOperator(
		const std::shared_ptr<PipelineCollection>& pool,
		FullViewportOperatorSubType subType,
		StringSection<> pixelShader,
		const ParameterBox& selectors,
		StringSection<> pipelineLayoutAssetName,
		const PixelOutputStates& po)
	{
		assert(!pixelShader.IsEmpty());
		auto pipelineDesc = CreatePipelineDesc(subType, MakeShaderCompileResourceName(pixelShader), po);
		auto op = ::Assets::GetAssetMarkerPtr<VertexGeneratorOperator>(pool, pipelineDesc, selectors, pipelineLayoutAssetName, Topology::TriangleStrip, FrameBufferTarget{po._fbDesc, po._subpassIdx});
		return *reinterpret_cast<::Assets::PtrToMarkerPtr<IShaderOperator>*>(&op);
	}

	::Assets::PtrToMarkerPtr<IShaderOperator> CreateVertexGeneratorOperator(
		const std::shared_ptr<PipelineCollection>& pool,
		StringSection<> vertexShader,
		StringSection<> pixelShader,
		const ParameterBox& selectors,
		const std::shared_ptr<ICompiledPipelineLayout>& pipelineLayout,
		const PixelOutputStates& po,
		Topology topology)
	{
		assert(!pixelShader.IsEmpty());
		auto pipelineDesc = CreatePipelineDesc(MakeShaderCompileResourceName(vertexShader), MakeShaderCompileResourceName(pixelShader), po);
		auto op = ::Assets::GetAssetMarkerPtr<VertexGeneratorOperator>(pool, pipelineDesc, selectors, pipelineLayout, topology, FrameBufferTarget{po._fbDesc, po._subpassIdx});
		return *reinterpret_cast<::Assets::PtrToMarkerPtr<IShaderOperator>*>(&op);
	}

	::Assets::PtrToMarkerPtr<IShaderOperator> CreateVertexGeneratorOperator(
		const std::shared_ptr<PipelineCollection>& pool,
		StringSection<> vertexShader,
		StringSection<> pixelShader,
		const ParameterBox& selectors,
		StringSection<> pipelineLayoutAssetName,
		const PixelOutputStates& po,
		Topology topology)
	{
		assert(!pixelShader.IsEmpty());
		auto pipelineDesc = CreatePipelineDesc(MakeShaderCompileResourceName(vertexShader), MakeShaderCompileResourceName(pixelShader), po);
		auto op = ::Assets::GetAssetMarkerPtr<VertexGeneratorOperator>(pool, pipelineDesc, selectors, pipelineLayoutAssetName, topology, FrameBufferTarget{po._fbDesc, po._subpassIdx});
		return *reinterpret_cast<::Assets::PtrToMarkerPtr<IShaderOperator>*>(&op);
	}

	class ComputeOperator : public Techniques::IComputeShaderOperator
	{
	public:
		std::shared_ptr<Metal::ComputePipeline> _pipeline;
		std::shared_ptr<ICompiledPipelineLayout> _pipelineLayout;
		BoundUniformsPool _boundUniforms;
		std::shared_ptr<Assets::PredefinedPipelineLayout> _predefinedPipelineLayout;

		::Assets::DependencyValidation GetDependencyValidation() const override { return _depVal; }
		::Assets::DependencyValidation _depVal;

		void BeginDispatchesInternal(
			ParsingContext& parsingContext,
			RenderCore::Metal::ComputeEncoder& activeEncoder,
			RenderCore::Metal::CapturedStates& capturedStates,
			const UniformsStreamInterface* usi, const UniformsStream& us, IteratorRange<const IDescriptorSet* const*> descSets,
			uint64_t pushConstantsBinding = 0)
		{
			auto& sysUsi = parsingContext.GetUniformDelegateManager()->GetInterfaceCompute();
			UniformsStreamInterface pushConstantsUSI;
			if (pushConstantsBinding) pushConstantsUSI.BindImmediateData(0, pushConstantsBinding);
			auto& boundUniforms = _boundUniforms.Get(*_pipeline, sysUsi, usi?*usi:s_usiNull, pushConstantsUSI);

			auto& metalContext = *Metal::DeviceContext::Get(parsingContext.GetThreadContext());
			capturedStates = {};
			activeEncoder = {};
			activeEncoder = metalContext.BeginComputeEncoder(*_pipelineLayout);
			activeEncoder.BeginStateCapture(capturedStates);

			ApplyUniformsCompute(*parsingContext.GetUniformDelegateManager(), metalContext, activeEncoder, parsingContext, boundUniforms, 0);
			if (!descSets.empty())
				boundUniforms.ApplyDescriptorSets(metalContext, activeEncoder, descSets, 1);
			boundUniforms.ApplyLooseUniforms(metalContext, activeEncoder, us, 1);
		}

		void BeginDispatchesInternal(
			IThreadContext& threadContext, 
			RenderCore::Metal::ComputeEncoder& activeEncoder,
			RenderCore::Metal::CapturedStates& capturedStates,
			const UniformsStreamInterface* usi, const UniformsStream& us, IteratorRange<const IDescriptorSet* const*> descSets, 
			uint64_t pushConstantsBinding = 0)
		{
			UniformsStreamInterface pushConstantsUSI;
			if (pushConstantsBinding) pushConstantsUSI.BindImmediateData(0, pushConstantsBinding);
			auto& boundUniforms = _boundUniforms.Get(*_pipeline, {}, usi?*usi:s_usiNull, pushConstantsUSI);
			auto& metalContext = *Metal::DeviceContext::Get(threadContext);
			capturedStates = {};
			activeEncoder = {};
			activeEncoder = metalContext.BeginComputeEncoder(*_pipelineLayout);
			activeEncoder.BeginStateCapture(capturedStates);
			if (!descSets.empty())
				boundUniforms.ApplyDescriptorSets(metalContext, activeEncoder, descSets, 1);
			boundUniforms.ApplyLooseUniforms(metalContext, activeEncoder, us, 1);
		}

		void BeginDispatchesInternal(
			ParsingContext& parsingContext,
			RenderCore::Metal::ComputeEncoder& activeEncoder,
			RenderCore::Metal::CapturedStates& capturedStates,
			const UniformsStreamInterface* usi0, const UniformsStream& us0,
			const UniformsStreamInterface* usi1, const UniformsStream& us1,
			IteratorRange<const IDescriptorSet* const*> descSets,
			uint64_t pushConstantsBinding = 0)
		{
			assert(usi0); assert(usi1);		// if you're using this variant, you should pass both
			auto& sysUsi = parsingContext.GetUniformDelegateManager()->GetInterfaceCompute();
			UniformsStreamInterface pushConstantsUSI;
			if (pushConstantsBinding) pushConstantsUSI.BindImmediateData(0, pushConstantsBinding);
			auto& boundUniforms = _boundUniforms.Get(*_pipeline, sysUsi, *usi0, *usi1, pushConstantsUSI);

			auto& metalContext = *Metal::DeviceContext::Get(parsingContext.GetThreadContext());
			capturedStates = {};
			activeEncoder = {};
			activeEncoder = metalContext.BeginComputeEncoder(*_pipelineLayout);
			activeEncoder.BeginStateCapture(capturedStates);

			ApplyUniformsCompute(*parsingContext.GetUniformDelegateManager(), metalContext, activeEncoder, parsingContext, boundUniforms, 0);
			if (!descSets.empty()) {
				boundUniforms.ApplyDescriptorSets(metalContext, activeEncoder, descSets, 1);
				boundUniforms.ApplyDescriptorSets(metalContext, activeEncoder, descSets, 2);
			}
			boundUniforms.ApplyLooseUniforms(metalContext, activeEncoder, us0, 1);
			boundUniforms.ApplyLooseUniforms(metalContext, activeEncoder, us1, 2);
		}

		void BeginDispatchesInternal(
			IThreadContext& threadContext,
			RenderCore::Metal::ComputeEncoder& activeEncoder,
			RenderCore::Metal::CapturedStates& capturedStates,
			const UniformsStreamInterface* usi0, const UniformsStream& us0,
			const UniformsStreamInterface* usi1, const UniformsStream& us1,
			IteratorRange<const IDescriptorSet* const*> descSets, 
			uint64_t pushConstantsBinding = 0)
		{
			assert(usi0); assert(usi1);		// if you're using this variant, you should pass both
			UniformsStreamInterface pushConstantsUSI;
			if (pushConstantsBinding) pushConstantsUSI.BindImmediateData(0, pushConstantsBinding);
			auto& boundUniforms = _boundUniforms.Get(*_pipeline, {}, *usi0, *usi1, pushConstantsUSI);
			auto& metalContext = *Metal::DeviceContext::Get(threadContext);
			capturedStates = {};
			activeEncoder = {};
			activeEncoder = metalContext.BeginComputeEncoder(*_pipelineLayout);
			activeEncoder.BeginStateCapture(capturedStates);

			if (!descSets.empty()) {
				boundUniforms.ApplyDescriptorSets(metalContext, activeEncoder, descSets, 1);
				boundUniforms.ApplyDescriptorSets(metalContext, activeEncoder, descSets, 2);
			}
			boundUniforms.ApplyLooseUniforms(metalContext, activeEncoder, us0, 1);
			boundUniforms.ApplyLooseUniforms(metalContext, activeEncoder, us1, 2);
		}

		virtual void Dispatch(
			ParsingContext& parsingContext,
			unsigned countX, unsigned countY, unsigned countZ, 
			const UniformsStreamInterface* usi, const UniformsStream& us, IteratorRange<const IDescriptorSet* const*> descSets) override
		{
			RenderCore::Metal::ComputeEncoder activeEncoder;
			RenderCore::Metal::CapturedStates capturedStates;
			BeginDispatchesInternal(parsingContext, activeEncoder, capturedStates, usi, us, descSets);
			activeEncoder.Dispatch(*_pipeline, countX, countY, countZ);
		}

		virtual void Dispatch(
			IThreadContext& threadContext,
			unsigned countX, unsigned countY, unsigned countZ,
			const UniformsStreamInterface* usi, const UniformsStream& us, IteratorRange<const IDescriptorSet* const*> descSets) override
		{
			RenderCore::Metal::ComputeEncoder activeEncoder;
			RenderCore::Metal::CapturedStates capturedStates;
			BeginDispatchesInternal(threadContext, activeEncoder, capturedStates, usi, us, descSets);
			activeEncoder.Dispatch(*_pipeline, countX, countY, countZ);
		}

		virtual void Dispatch(
			ParsingContext& parsingContext,
			unsigned countX, unsigned countY, unsigned countZ, 
			const UniformsStreamInterface* usi0, const UniformsStream& us0,
			const UniformsStreamInterface* usi1, const UniformsStream& us1,
			IteratorRange<const IDescriptorSet* const*> descSets) override
		{
			RenderCore::Metal::ComputeEncoder activeEncoder;
			RenderCore::Metal::CapturedStates capturedStates;
			BeginDispatchesInternal(parsingContext, activeEncoder, capturedStates, usi0, us0, usi1, us1, descSets);
			activeEncoder.Dispatch(*_pipeline, countX, countY, countZ);
		}

		virtual void Dispatch(
			IThreadContext& threadContext,
			unsigned countX, unsigned countY, unsigned countZ,
			const UniformsStreamInterface* usi0, const UniformsStream& us0,
			const UniformsStreamInterface* usi1, const UniformsStream& us1,
			IteratorRange<const IDescriptorSet* const*> descSets) override
		{
			RenderCore::Metal::ComputeEncoder activeEncoder;
			RenderCore::Metal::CapturedStates capturedStates;
			BeginDispatchesInternal(threadContext, activeEncoder, capturedStates, usi0, us0, usi1, us1, descSets);
			activeEncoder.Dispatch(*_pipeline, countX, countY, countZ);
		}

		struct RealSubEncoder
		{
			RenderCore::Metal::ComputeEncoder _activeEncoder;
			RenderCore::Metal::CapturedStates _capturedStates;
			ComputeOperator* _attachedOperator = nullptr;
		};

		virtual std::unique_ptr<SubEncoder, void(*)(SubEncoder*)> BeginDispatches(
			ParsingContext& parsingContext,
			const UniformsStreamInterface* usi, const UniformsStream& us, IteratorRange<const IDescriptorSet* const*> descSets,
			uint64_t pushConstantsBinding = 0) override
		{
			auto subEncoder = std::make_unique<RealSubEncoder>();
			subEncoder->_attachedOperator = this;
			BeginDispatchesInternal(parsingContext, subEncoder->_activeEncoder, subEncoder->_capturedStates, usi, us, descSets, pushConstantsBinding);
			return std::unique_ptr<SubEncoder, void(*)(SubEncoder*)>(
				(SubEncoder*)subEncoder.release(),
				[](SubEncoder* ptr) { delete (RealSubEncoder*)ptr; });
		}

		virtual std::unique_ptr<SubEncoder, void(*)(SubEncoder*)> BeginDispatches(IThreadContext& threadContext, const UniformsStreamInterface* usi, const UniformsStream& us, IteratorRange<const IDescriptorSet* const*> descSets, uint64_t pushConstantsBinding = 0) override
		{
			auto subEncoder = std::make_unique<RealSubEncoder>();
			subEncoder->_attachedOperator = this;
			BeginDispatchesInternal(threadContext, subEncoder->_activeEncoder, subEncoder->_capturedStates, usi, us, descSets, pushConstantsBinding);
			return std::unique_ptr<SubEncoder, void(*)(SubEncoder*)>(
				(SubEncoder*)subEncoder.release(),
				[](SubEncoder* ptr) { delete (RealSubEncoder*)ptr; });
		}

		virtual const Assets::PredefinedPipelineLayout& GetPredefinedPipelineLayout() const override
		{
			if (!_predefinedPipelineLayout)
				Throw(std::runtime_error("Cannot get a predefined pipeline layout from a shader operator that was constructed directly from a compiled pipeline layout"));
			return *_predefinedPipelineLayout;
		}

		static void ConstructToPromise(
			std::promise<std::shared_ptr<ComputeOperator>>&& promise,
			const std::shared_ptr<PipelineCollection>& pool,
			PipelineLayoutOptions&& pipelineLayout,
			const Internal::ShaderVariant& computeShader,
			const ParameterBox& selectors)
		{
			assert(pool);
			const ParameterBox* selectorList[] { &selectors };
			auto pipelineFuture = std::make_shared<::Assets::Marker<Techniques::ComputePipelineAndLayout>>();
			pool->CreateComputePipeline(pipelineFuture->AdoptPromise(), std::move(pipelineLayout), computeShader, MakeIteratorRange(selectorList));
			::Assets::WhenAll(pipelineFuture).ThenConstructToPromise(
				std::move(promise),
				[pipelineLayout](auto pipelineAndLayout) {
					auto op = std::make_shared<ComputeOperator>();
					op->_depVal = pipelineAndLayout.GetDependencyValidation();
					op->_pipelineLayout = std::move(pipelineAndLayout._layout);
					op->_pipeline = std::move(pipelineAndLayout._pipeline);
					assert(op->_pipeline);
					return op;
				});
		}

		static void ConstructToPromise(
			std::promise<std::shared_ptr<ComputeOperator>>&& promise,
			const std::shared_ptr<PipelineCollection>& pool,
			StringSection<> pipelineLayoutAssetName,
			const Internal::ShaderVariant& computeShader,
			const ParameterBox& selectors)
		{
			assert(pool);
			auto futurePipelineLayout = ::Assets::GetAssetFuturePtr<RenderCore::Assets::PredefinedPipelineLayout>(pipelineLayoutAssetName);
			::Assets::WhenAll(std::move(futurePipelineLayout)).ThenConstructToPromise(
				std::move(promise),
				[pool, selectors, plname=pipelineLayoutAssetName.AsString(), computeShader](auto&& promise, auto pipelineLayout) mutable {
					ConstructToPromise(
						std::move(promise),
						pool,
						PipelineLayoutOptions{pipelineLayout, Hash64(plname), plname},
						computeShader, selectors);
				});
		}
	};

	void IComputeShaderOperator::SubEncoder::EndDispatches()
	{
		auto* realThis = (ComputeOperator::RealSubEncoder*)this;
		realThis->_activeEncoder = {};
	}

	void IComputeShaderOperator::SubEncoder::Dispatch(unsigned countX, unsigned countY, unsigned countZ, IteratorRange<const void*> pushConstants)
	{
		auto* realThis = (ComputeOperator::RealSubEncoder*)this;
		if (!pushConstants.empty())
			realThis->_activeEncoder.PushConstants(VK_SHADER_STAGE_COMPUTE_BIT, 0, pushConstants);
		realThis->_activeEncoder.Dispatch(*realThis->_attachedOperator->_pipeline, countX, countY, countZ);
	}

	void IComputeShaderOperator::SubEncoder::DispatchIndirect(const IResource& indirectArgsBuffer, unsigned offset, IteratorRange<const void*> pushConstants)
	{
		auto* realThis = (ComputeOperator::RealSubEncoder*)this;
		realThis->_activeEncoder.DispatchIndirect(*realThis->_attachedOperator->_pipeline, indirectArgsBuffer, offset);
	}

	IComputeShaderOperator::SubEncoder::SubEncoder() { assert(0); }		// these shouldn't be called. SubEncoder is a dummy type intended to hide ComputeOperator::RealSubEncoder
	IComputeShaderOperator::SubEncoder::~SubEncoder() { assert(0); }

	::Assets::PtrToMarkerPtr<IComputeShaderOperator> CreateComputeOperator(
		const std::shared_ptr<PipelineCollection>& pool,
		const std::shared_ptr<ICompiledPipelineLayout>& pipelineLayout,
		StringSection<> computeShader,
		const ParameterBox& selectors)
	{
		assert(pipelineLayout);
		assert(!computeShader.IsEmpty());
		auto op = ::Assets::GetAssetMarkerPtr<ComputeOperator>(pool, pipelineLayout, MakeShaderCompileResourceName(computeShader), selectors);
		return *reinterpret_cast<::Assets::PtrToMarkerPtr<IComputeShaderOperator>*>(&op);
	}

	::Assets::PtrToMarkerPtr<IComputeShaderOperator> CreateComputeOperator(
		const std::shared_ptr<PipelineCollection>& pool,
		StringSection<> computeShader,
		const ParameterBox& selectors,
		StringSection<> pipelineLayoutAssetName)
	{
		auto op = ::Assets::GetAssetMarkerPtr<ComputeOperator>(pool, pipelineLayoutAssetName, MakeShaderCompileResourceName(computeShader), selectors);
		return *reinterpret_cast<::Assets::PtrToMarkerPtr<IComputeShaderOperator>*>(&op);
	}

	::Assets::PtrToMarkerPtr<IComputeShaderOperator> CreateComputeOperator(
		const std::shared_ptr<PipelineCollection>& pool,
		const Internal::ShaderVariant& computeShader,
		const ParameterBox& selectors,
		StringSection<> pipelineLayoutAssetName)
	{
		auto op = ::Assets::GetAssetMarkerPtr<ComputeOperator>(pool, pipelineLayoutAssetName, computeShader, selectors);
		return *reinterpret_cast<::Assets::PtrToMarkerPtr<IComputeShaderOperator>*>(&op);
	}

	::Assets::PtrToMarkerPtr<IComputeShaderOperator> CreateComputeOperator(
		const std::shared_ptr<PipelineCollection>& pool,
		StringSection<> computeShader,
		const ParameterBox& selectors,
		const PipelineLayoutOptions& pl)
	{
		auto op = ::Assets::GetAssetMarkerPtr<ComputeOperator>(pool, pl, MakeShaderCompileResourceName(computeShader), selectors);
		return *reinterpret_cast<::Assets::PtrToMarkerPtr<IComputeShaderOperator>*>(&op);
	}

	::Assets::PtrToMarkerPtr<IComputeShaderOperator> CreateComputeOperator(
		const std::shared_ptr<PipelineCollection>& pool,
		const Internal::ShaderVariant& computeShader,
		const ParameterBox& selectors,
		const PipelineLayoutOptions& pl)
	{
		auto op = ::Assets::GetAssetMarkerPtr<ComputeOperator>(pool, pl, computeShader, selectors);
		return *reinterpret_cast<::Assets::PtrToMarkerPtr<IComputeShaderOperator>*>(&op);
	}

	uint64_t PixelOutputStates::GetHash() const 
	{
		assert(_subpassIdx < _fbDesc->GetSubpasses().size());
		auto result = RenderCore::Metal::GraphicsPipelineBuilder::CalculateFrameBufferRelevance(*_fbDesc, _subpassIdx); 
		result = HashCombine(_depthStencilState.HashDepthAspect(), result);
		result = HashCombine(_depthStencilState.HashStencilAspect(), result);
		result = HashCombine(_rasterizationState.Hash(), result);
		auto relevantBlendStateCount = _fbDesc->GetSubpasses()[_subpassIdx].GetOutputs().size();
		unsigned c=0;
		for (; c<std::min(relevantBlendStateCount, _attachmentBlendStates.size()); ++c)
			result = HashCombine(_attachmentBlendStates[c].Hash(), result);
		for (; c<relevantBlendStateCount; ++c)
			result = HashCombine(AttachmentBlendDesc{}.Hash(), result);		// fill remainder with defaults
		return result;
	}

	void PixelOutputStates::Bind(const FrameBufferDesc& fbDesc, unsigned subpassIdx) 
	{ 
		_fbDesc = &fbDesc; 
		_subpassIdx = subpassIdx; 
		assert(_subpassIdx < _fbDesc->GetSubpasses().size());
	}

	void PixelOutputStates::Bind(const RenderPassInstance& rpi)
	{
		Bind(rpi.GetFrameBufferDesc(), rpi.GetCurrentSubpassIndex());
	}

	void PixelOutputStates::Bind(const DepthStencilDesc& depthStencilState)
	{
		_depthStencilState = depthStencilState;
	}

	void PixelOutputStates::Bind(const RasterizationDesc& rasterizationState)
	{
		_rasterizationState = rasterizationState;
	}

	void PixelOutputStates::Bind(IteratorRange<const AttachmentBlendDesc*> blendStates)
	{
		_attachmentBlendStates = blendStates;
	}

	IShaderOperator::~IShaderOperator() {}
	IComputeShaderOperator::~IComputeShaderOperator() {}

}}
