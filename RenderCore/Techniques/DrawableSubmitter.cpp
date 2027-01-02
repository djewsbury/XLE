// Distributed under the MIT License (See
// accompanying file "LICENSE" or the website
// http://www.opensource.org/licenses/mit-license.php)

#include "DrawableSubmitter.h"
#include "PipelineAccelerator.h"
#include "DrawableDelegates.h"
#include "TechniqueDelegates.h"
#include "ShaderPatchInstantiationUtil.h"
#include "Drawables.h"
#include "RenderPass.h"
#include "ParsingContext.h"
#include "PipelineOperators.h"
#include "PipelineLayoutDelegate.h"
#include "../Assets/RawMaterial.h"
#include "../Assets/ShaderPatchCollection.h"
#include "../Format.h"
#include "../FrameBufferDesc.h"
#include "../../Assets/Assets.h"
#include "../../Utility/MemoryUtils.h"
#include "../../Utility/ParameterBox.h"

#include "../Metal/DeviceContext.h"		// for GraphicsPipelineBuilder

using namespace Utility::Literals;

namespace RenderCore { namespace Techniques
{

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

	void ApplyUniforms(const ExecuteDrawableContext& drawContext, const RetainedUniformsStream& uniforms)
	{
		VLA(const IResourceView*, res, uniforms._resourceViews.size());
		for (size_t c=0; c<uniforms._resourceViews.size(); ++c) res[c] = uniforms._resourceViews[c].get();
		VLA_UNSAFE_FORCE(UniformsStream::ImmediateData, immData, uniforms._immediateData.size());
		for (size_t c=0; c<uniforms._immediateData.size(); ++c) immData[c] = uniforms._immediateData[c];
		VLA(const ISampler*, samplers, uniforms._samplers.size());
		for (size_t c=0; c<uniforms._samplers.size(); ++c) samplers[c] = uniforms._samplers[c].get();
		drawContext.ApplyLooseUniforms(
			UniformsStream { 
				MakeIteratorRange(res, &res[uniforms._resourceViews.size()]),
				MakeIteratorRange(immData, &immData[uniforms._immediateData.size()]),
				MakeIteratorRange(samplers, &samplers[uniforms._samplers.size()]) });
	}

	struct DrawableWithVertexCount : public Drawable 
	{ 
		unsigned _vertexCount = 0, _vertexStride = 0, _vertexStartLocation = 0, _vertexBytesAllocated = 0;
		DEBUG_ONLY(bool _userGeo = false;)
		RetainedUniformsStream _uniforms;
		uint64_t _matHash = ~0ull;

		static void ExecuteFn(ParsingContext&, const ExecuteDrawableContext& drawContext, const Drawable& drawable)
		{
			auto* customDrawable = (DrawableWithVertexCount*)&drawable;
			if (drawContext.AtLeastOneBoundLooseUniform())
				ApplyUniforms(drawContext, customDrawable->_uniforms);
			drawContext.Draw(customDrawable->_vertexCount, customDrawable->_vertexStartLocation);
		};

		static void IndexedExecuteFn(ParsingContext&, const ExecuteDrawableContext& drawContext, const Drawable& drawable)
		{
			auto* customDrawable = (DrawableWithVertexCount*)&drawable;
			if (drawContext.AtLeastOneBoundLooseUniform())
				ApplyUniforms(drawContext, customDrawable->_uniforms);
			drawContext.DrawIndexed(customDrawable->_vertexCount, customDrawable->_vertexStartLocation);
		};
	};

	struct DrawableWithInstanceAndVertexCount : public Drawable 
	{ 
		unsigned _vertexCount = 0, _vertexStride = 0, _vertexStartLocation = 0, _bytesAllocated = 0;
		unsigned _instanceCount = 0;
		DEBUG_ONLY(bool _userGeo = false;)
		RetainedUniformsStream _uniforms;
		uint64_t _matHash = ~0ull;

		static void ExecuteFn(ParsingContext&, const ExecuteDrawableContext& drawContext, const Drawable& drawable)
		{
			auto* customDrawable = (DrawableWithInstanceAndVertexCount*)&drawable;
			if (drawContext.AtLeastOneBoundLooseUniform())
				ApplyUniforms(drawContext, customDrawable->_uniforms);
			drawContext.DrawInstances(customDrawable->_vertexCount, customDrawable->_instanceCount, customDrawable->_vertexStartLocation);
		};

		static void IndexedExecuteFn(ParsingContext&, const ExecuteDrawableContext& drawContext, const Drawable& drawable)
		{
			auto* customDrawable = (DrawableWithInstanceAndVertexCount*)&drawable;
			if (drawContext.AtLeastOneBoundLooseUniform())
				ApplyUniforms(drawContext, customDrawable->_uniforms);
			drawContext.DrawIndexedInstances(customDrawable->_vertexCount, customDrawable->_instanceCount, customDrawable->_vertexStartLocation);
		};
	};

	struct DrawableManyWithVertexCount : public Drawable 
	{ 
		unsigned _vertexCount = 0, _vertexStride = 0, _vertexStartLocation = 0, _bytesAllocated = 0;
		DEBUG_ONLY(bool _userGeo = false;)
		std::vector<RetainedUniformsStream> _uniforms;
		uint64_t _matHash = ~0ull;

		static void ExecuteFn(ParsingContext&, const ExecuteDrawableContext& drawContext, const Drawable& drawable)
		{
			auto* customDrawable = (DrawableManyWithVertexCount*)&drawable;
			assert(drawContext.AtLeastOneBoundLooseUniform());
			for (const auto& instance:customDrawable->_uniforms) {
				ApplyUniforms(drawContext, instance);
				drawContext.Draw(customDrawable->_vertexCount, customDrawable->_vertexStartLocation);
			}
		};

		static void IndexedExecuteFn(ParsingContext&, const ExecuteDrawableContext& drawContext, const Drawable& drawable)
		{
			auto* customDrawable = (DrawableManyWithVertexCount*)&drawable;
			assert(drawContext.AtLeastOneBoundLooseUniform());
			for (const auto& instance:customDrawable->_uniforms) {
				ApplyUniforms(drawContext, instance);
				drawContext.DrawIndexed(customDrawable->_vertexCount, customDrawable->_vertexStartLocation);
			}
		};
	};

	struct DrawableMeshTasks : public Drawable
	{
		unsigned _groupCountX = 0, _groupCountY = 0, _groupCountZ = 0;
		RetainedUniformsStream _uniforms;

		static void ExecuteFn(ParsingContext&, const ExecuteDrawableContext& drawContext, const Drawable& drawable)
		{
			auto* customDrawable = (DrawableMeshTasks*)&drawable;
			if (drawContext.AtLeastOneBoundLooseUniform())
				ApplyUniforms(drawContext, customDrawable->_uniforms);
			drawContext.DrawMeshTasks(customDrawable->_groupCountX, customDrawable->_groupCountY, customDrawable->_groupCountZ);
		};
	};

	template<typename Chain>
		struct EncoderStateDrawable
	{
		Chain _chain;
		ExecuteDrawableFn* _chainFn;
		EncoderState _encoderState;

		static void ExecuteFn(ParsingContext& parsingContext, const ExecuteDrawableContext& drawContext, const Drawable& drawable)
		{
			auto& customDrawable = *((EncoderStateDrawable<Chain>*)&drawable);
			if (customDrawable._encoderState._states & (EncoderState::States::Scissor|EncoderState::States::Viewport|EncoderState::States::NoScissor)) {
				ViewportDesc viewport = parsingContext.GetViewport();
				Rect2D scissor { (int)viewport._x, (int)viewport._y, (unsigned)viewport._width, (unsigned)viewport._height };
				if (customDrawable._encoderState._states & EncoderState::States::Viewport)
					viewport = customDrawable._encoderState._viewport;
				if (customDrawable._encoderState._states & EncoderState::States::Scissor)
					scissor = customDrawable._encoderState._scissor;

				drawContext.SetViewports({&viewport, &viewport+1}, {&scissor, &scissor+1});
			}
			if (customDrawable._encoderState._states & EncoderState::States::DepthBounds)
				drawContext.SetDepthBounds(customDrawable._encoderState._depthBounds.first, customDrawable._encoderState._depthBounds.second);
			if (customDrawable._encoderState._states & EncoderState::States::StencilRef)
				drawContext.SetStencilRef(customDrawable._encoderState._stencilRef.first, customDrawable._encoderState._stencilRef.second);

			customDrawable._chainFn(parsingContext, drawContext, customDrawable._chain);
		}
	};

	class DrawableSubmitter : public IDrawableSubmitter
	{
	public:
		template<typename Drawable>
			Drawable* AllocateDrawable(ExecuteDrawableFn* drawableFn)
		{
			if (_pendingEncoderState._states) {
				auto* d = _workingPkt._drawables.Allocate<EncoderStateDrawable<Drawable>>();
				d->_chain._drawFn = &EncoderStateDrawable<Drawable>::ExecuteFn;
				d->_chainFn = drawableFn;
				d->_encoderState = _pendingEncoderState;
				_pendingEncoderState._states = 0;
				return &d->_chain;
			} else {
				auto* d = _workingPkt._drawables.Allocate<Drawable>();
				d->_drawFn = drawableFn;
				return d;
			}
		}

		IteratorRange<void*> QueueDraw(
			size_t vertexCount,
			IteratorRange<const MiniInputElementDesc*> inputAssembly,
			const ImmediateDrawableMaterial& material,
			RetainedUniformsStream&& uniforms,
			Topology topology) override
		{
			auto vStride = CalculateVertexStride(inputAssembly);
			auto vertexDataSize = vertexCount * vStride;
			// if (!vertexDataSize) return {};

			auto pipeline = GetPipelineAccelerator(inputAssembly, material._stateSet, topology, material._shaderSelectors, material._patchCollection);

			// check if we can just merge it into the previous draw call. If so we're just going to
			// increase the vertex count on that draw call
			// note that we're not checking the values of the uniforms in the material when we do this
			// comparison, because that comparison would just be too expensive
			assert(!_lastQueuedDrawable || !_lastQueuedDrawable->_userGeo); 
			bool compatibleWithLastDraw =
				    _lastQueuedDrawable && _lastQueuedDrawable->_pipeline == pipeline && _lastQueuedDrawable->_vertexStride == vStride
				&& topology != Topology::TriangleStrip
				&& topology != Topology::LineStrip
				&& material._combinable
				;
			assert(material._hash != ~0ull);	// used as a sentinel for non-combinable materials
			#if defined(_DEBUG)
				static const auto s_emptyRenderStateHash = RenderCore::Assets::RenderStateSet{}.GetHash();
				// material._hash should be filled in for anything with material settings (unless it's marked as non-combinable)
				assert((!material._uniformStreamInterface && !material._shaderSelectors && material._stateSet.GetHash() == s_emptyRenderStateHash && !material._patchCollection) || !material._combinable || material._hash != 0ull);
			#endif
			if (compatibleWithLastDraw)
				compatibleWithLastDraw &= _lastQueuedDrawable->_matHash == material._hash;

			if (compatibleWithLastDraw) {
				_lastQueuedDrawVertexCountOffset = _lastQueuedDrawable->_vertexCount;
				return UpdateLastDrawCallVertexCount(vertexCount);
			} else {
				auto* drawable = AllocateDrawable<DrawableWithVertexCount>(&DrawableWithVertexCount::ExecuteFn);
				auto* geo = _workingPkt.CreateTemporaryGeo();
				DrawablesPacket::AllocateStorageResult vertexStorage;
				if (vertexDataSize) {
					vertexStorage = _workingPkt.AllocateStorage(DrawablesPacket::Storage::Vertex, vertexDataSize);
					geo->_vertexStreams[0]._type = DrawableGeo::StreamType::PacketStorage;
					geo->_vertexStreams[0]._vbOffset = vertexStorage._startOffset;
					geo->_vertexStreamCount = 1;
				}
				geo->_ibFormat = Format(0);
				drawable->_geo = geo;
				drawable->_pipeline = pipeline;

				drawable->_descriptorSet = nullptr;
				drawable->_vertexCount = (unsigned)vertexCount;
				drawable->_vertexStride = vStride;
				drawable->_vertexBytesAllocated = (unsigned)vertexDataSize;
				drawable->_matHash = material._hash;
				if (material._uniformStreamInterface) {
					drawable->_looseUniformsInterface = ProtectLifetime(*material._uniformStreamInterface);
					drawable->_uniforms = std::move(uniforms);
					drawable->_matHash = HashCombine(drawable->_matHash, drawable->_uniforms._hashForCombining);
				}
				_lastQueuedDrawable = drawable;
				_lastQueuedDrawVertexCountOffset = 0;
				return vertexStorage._data;
			}
		}

		void QueueDraw(
			size_t indexOrVertexCount, size_t indexOrVertexStartLocation,
			DrawableGeo& customGeo,
			IteratorRange<const MiniInputElementDesc*> inputAssembly,
			const ImmediateDrawableMaterial& material,
			RetainedUniformsStream&& uniforms,
			Topology topology) override
		{
			bool indexed = customGeo._ibFormat != Format(0);
			auto* drawable = AllocateDrawable<DrawableWithVertexCount>(indexed ? &DrawableWithVertexCount::IndexedExecuteFn : &DrawableWithVertexCount::ExecuteFn);
			drawable->_geo = &customGeo;
			drawable->_pipeline = GetPipelineAccelerator(inputAssembly, material._stateSet, topology, material._shaderSelectors, material._patchCollection);
			drawable->_vertexCount = (unsigned)indexOrVertexCount;
			drawable->_descriptorSet = nullptr;
			drawable->_vertexStartLocation = (unsigned)indexOrVertexStartLocation;
			drawable->_vertexStride = 0;
			drawable->_vertexBytesAllocated = 0;
			DEBUG_ONLY(drawable->_userGeo = true;)
			drawable->_matHash = material._hash;
			if (material._uniformStreamInterface && material._uniformStreamInterface->GetHash()) {
				drawable->_looseUniformsInterface = ProtectLifetime(*material._uniformStreamInterface);
				drawable->_uniforms = std::move(uniforms);
				drawable->_matHash = HashCombine(drawable->_matHash, drawable->_uniforms._hashForCombining);
			}
			_lastQueuedDrawable = nullptr;		// this is always null, because we can't modify or extend a user geo
			_lastQueuedDrawVertexCountOffset = 0;
		}

		void QueueDraw(
			size_t indexOrVertexCount, size_t indexOrVertexStartLocation,
			DrawableGeo& customGeo,
			IteratorRange<const InputElementDesc*> inputAssembly,
			const ImmediateDrawableMaterial& material,
			RetainedUniformsStream&& uniforms,
			Topology topology) override
		{
			bool indexed = customGeo._ibFormat != Format(0);
			auto* drawable = AllocateDrawable<DrawableWithVertexCount>(indexed ? &DrawableWithVertexCount::IndexedExecuteFn : &DrawableWithVertexCount::ExecuteFn);
			drawable->_geo = &customGeo;
			drawable->_pipeline = GetPipelineAccelerator(inputAssembly, material._stateSet, topology, material._shaderSelectors, material._patchCollection);
			drawable->_descriptorSet = nullptr;
			drawable->_vertexCount = (unsigned)indexOrVertexCount;
			drawable->_vertexStartLocation = (unsigned)indexOrVertexStartLocation;
			drawable->_vertexStride = 0;
			drawable->_vertexBytesAllocated = 0;
			DEBUG_ONLY(drawable->_userGeo = true;)
			drawable->_matHash = material._hash;
			if (material._uniformStreamInterface && material._uniformStreamInterface->GetHash()) {
				drawable->_looseUniformsInterface = ProtectLifetime(*material._uniformStreamInterface);
				drawable->_uniforms = std::move(uniforms);
				drawable->_matHash = HashCombine(drawable->_matHash, drawable->_uniforms._hashForCombining);
			}
			drawable->_matHash = material._hash;
			_lastQueuedDrawable = nullptr;		// this is always null, because we can't modify or extend a user geo
			_lastQueuedDrawVertexCountOffset = 0;
		}

		void QueueDraw(
			size_t vertexCount,
			DrawableGeo& customGeo,
			PipelineAccelerator& pipeline,
			DescriptorSetAccelerator& prebuiltDescriptorSet,
			const UniformsStreamInterface* uniformStreamInterface,
			RetainedUniformsStream&& uniforms,
			Topology topology) override
		{
			bool indexed = customGeo._ibFormat != Format(0);
			auto* drawable = AllocateDrawable<DrawableWithVertexCount>(indexed ? &DrawableWithVertexCount::IndexedExecuteFn : &DrawableWithVertexCount::ExecuteFn);
			drawable->_geo = &customGeo;
			drawable->_pipeline = &pipeline;
			drawable->_descriptorSet = &prebuiltDescriptorSet;
			drawable->_vertexCount = (unsigned)vertexCount;
			drawable->_vertexStride = drawable->_vertexBytesAllocated = 0;
			DEBUG_ONLY(drawable->_userGeo = true;)
			drawable->_matHash = "do-not-combine"_h;
			if (uniformStreamInterface) {
				drawable->_looseUniformsInterface = ProtectLifetime(*uniformStreamInterface);
				drawable->_uniforms = std::move(uniforms);
			}
			_lastQueuedDrawable = nullptr;		// this is always null, because we can't modify or extend a user geo
			_lastQueuedDrawVertexCountOffset = 0;
		}

		void QueueDrawInstanced(
			size_t vertexCount, size_t instanceCount,
			DrawableGeo& customGeo,
			PipelineAccelerator& pipeline,
			DescriptorSetAccelerator& prebuiltDescriptorSet,
			const UniformsStreamInterface* uniformStreamInterface,
			RetainedUniformsStream&& uniforms,
			Topology topology) override
		{
			bool indexed = customGeo._ibFormat != Format(0);
			auto* drawable = AllocateDrawable<DrawableWithInstanceAndVertexCount>(indexed ? &DrawableWithInstanceAndVertexCount::IndexedExecuteFn : &DrawableWithInstanceAndVertexCount::ExecuteFn);
			drawable->_geo = &customGeo;
			drawable->_pipeline = &pipeline;
			drawable->_descriptorSet = &prebuiltDescriptorSet;
			drawable->_vertexCount = (unsigned)vertexCount;
			drawable->_vertexStride = drawable->_bytesAllocated = 0;
			drawable->_instanceCount = instanceCount;
			DEBUG_ONLY(drawable->_userGeo = true;)
			drawable->_matHash = "do-not-combine"_h;
			if (uniformStreamInterface) {
				drawable->_looseUniformsInterface = ProtectLifetime(*uniformStreamInterface);
				drawable->_uniforms = std::move(uniforms);
			}
			_lastQueuedDrawable = nullptr;		// this is always null, because we can't modify or extend a user geo
			_lastQueuedDrawVertexCountOffset = 0;
		}

		IteratorRange<void*> QueueDraw(
			size_t vertexCount, size_t vStride,
			PipelineAccelerator& pipeline,
			DescriptorSetAccelerator& prebuiltDescriptorSet,
			const UniformsStreamInterface* uniformStreamInterface,
			RetainedUniformsStream&& uniforms,
			Topology topology) override
		{
			auto vertexDataSize = vertexCount * vStride;

			auto* drawable = AllocateDrawable<DrawableWithVertexCount>(&DrawableWithVertexCount::ExecuteFn);
			auto* geo = _workingPkt.CreateTemporaryGeo();
			DrawablesPacket::AllocateStorageResult vertexStorage;
			if (vertexDataSize) {
				vertexStorage = _workingPkt.AllocateStorage(DrawablesPacket::Storage::Vertex, vertexDataSize);
				geo->_vertexStreams[0]._type = DrawableGeo::StreamType::PacketStorage;
				geo->_vertexStreams[0]._vbOffset = vertexStorage._startOffset;
				geo->_vertexStreamCount = 1;
			}
			geo->_ibFormat = Format(0);
			drawable->_geo = geo;
			drawable->_pipeline = &pipeline;

			drawable->_descriptorSet = &prebuiltDescriptorSet;
			drawable->_vertexCount = (unsigned)vertexCount;
			drawable->_vertexStride = (unsigned)vStride;
			drawable->_vertexBytesAllocated = (unsigned)vertexDataSize;
			drawable->_matHash = "do-not-combine"_h;
			if (uniformStreamInterface) {
				drawable->_looseUniformsInterface = ProtectLifetime(*uniformStreamInterface);
				drawable->_uniforms = std::move(uniforms);
			}
			_lastQueuedDrawable = drawable;		// we must set this to ensure that we can call UpdateLastDrawCallVertexCount later
			_lastQueuedDrawVertexCountOffset = 0;
			return vertexStorage._data;
		}

		std::pair<IteratorRange<void*>, IteratorRange<void*>> QueueDrawWithIndices(
			size_t vertexCount, size_t vStride, size_t indexCount, size_t iStride,
			PipelineAccelerator& pipeline,
			DescriptorSetAccelerator& prebuiltDescriptorSet,
			const UniformsStreamInterface* uniformStreamInterface,
			RetainedUniformsStream&& uniforms,
			Topology topology) override
		{
			auto vertexDataSize = vertexCount * vStride, indexDataSize = indexCount * iStride;
			assert(iStride == 1 || iStride == 2 || iStride == 4);

			auto* drawable = AllocateDrawable<DrawableWithVertexCount>(&DrawableWithVertexCount::IndexedExecuteFn);
			auto* geo = _workingPkt.CreateTemporaryGeo();
			DrawablesPacket::AllocateStorageResult vertexStorage, indexStorage;
			if (vertexDataSize) {
				vertexStorage = _workingPkt.AllocateStorage(DrawablesPacket::Storage::Vertex, vertexDataSize);
				geo->_vertexStreams[0]._type = DrawableGeo::StreamType::PacketStorage;
				geo->_vertexStreams[0]._vbOffset = vertexStorage._startOffset;
				geo->_vertexStreamCount = 1;
			}
			if (indexDataSize) {
				indexStorage = _workingPkt.AllocateStorage(DrawablesPacket::Storage::Index, indexDataSize);
				geo->_ibStreamType = DrawableGeo::StreamType::PacketStorage;
				geo->_ibOffset = indexStorage._startOffset;
				if (iStride == 4) geo->_ibFormat = Format::R32_UINT;
				else if (iStride == 2) geo->_ibFormat = Format::R16_UINT;
				else geo->_ibFormat = Format::R8_UINT;
			} else
				geo->_ibFormat = Format(0);
			drawable->_geo = geo;
			drawable->_pipeline = &pipeline;

			drawable->_descriptorSet = &prebuiltDescriptorSet;
			drawable->_vertexCount = (unsigned)indexCount;
			drawable->_vertexStride = (unsigned)vStride;
			drawable->_vertexBytesAllocated = (unsigned)vertexDataSize;
			drawable->_matHash = "do-not-combine"_h;
			if (uniformStreamInterface) {
				drawable->_looseUniformsInterface = ProtectLifetime(*uniformStreamInterface);
				drawable->_uniforms = std::move(uniforms);
			}
			_lastQueuedDrawable = drawable;		// we must set this to ensure that we can call UpdateLastDrawCallVertexCount later
			_lastQueuedDrawVertexCountOffset = 0;
			return { vertexStorage._data, indexStorage._data };
		}

		void QueueEncoderState(const EncoderState& encoderState) override
		{
			_pendingEncoderState.MergeIn(encoderState);
			_lastQueuedDrawable = nullptr;
			_lastQueuedDrawVertexCountOffset = 0;
		}

		IteratorRange<void*> UpdateLastDrawCallVertexCount(size_t newVertexCount) override
		{
			if (!_lastQueuedDrawable)
				Throw(std::runtime_error("Calling UpdateLastDrawCallVertexCount, but no previous draw call to update"));

			auto offsetPlusNewCount = _lastQueuedDrawVertexCountOffset + newVertexCount;
			if (offsetPlusNewCount == _lastQueuedDrawable->_vertexCount) {
				// no update necessary			
			} else if (offsetPlusNewCount > _lastQueuedDrawable->_vertexCount) {
				size_t allocationRequired = offsetPlusNewCount * _lastQueuedDrawable->_vertexStride;
				if (allocationRequired <= _lastQueuedDrawable->_vertexBytesAllocated) {
					_lastQueuedDrawable->_vertexCount = (unsigned)offsetPlusNewCount;
				} else {
					auto extraStorage = _workingPkt.AllocateStorage(DrawablesPacket::Storage::Vertex, allocationRequired-_lastQueuedDrawable->_vertexBytesAllocated);
					if (_lastQueuedDrawable->_geo->_vertexStreamCount == 0) {
						const_cast<DrawableGeo*>(_lastQueuedDrawable->_geo)->_vertexStreams[0]._vbOffset = extraStorage._startOffset;
						const_cast<DrawableGeo*>(_lastQueuedDrawable->_geo)->_vertexStreams[0]._type = DrawableGeo::StreamType::PacketStorage;
						const_cast<DrawableGeo*>(_lastQueuedDrawable->_geo)->_vertexStreamCount = 1;
					}
					assert(_lastQueuedDrawable->_geo->_vertexStreams[0]._vbOffset + _lastQueuedDrawable->_vertexBytesAllocated == extraStorage._startOffset);
					_lastQueuedDrawable->_vertexBytesAllocated = (unsigned)allocationRequired;
					_lastQueuedDrawable->_vertexCount = (unsigned)offsetPlusNewCount;
				}
			} else {
				_lastQueuedDrawable->_vertexCount = (unsigned)offsetPlusNewCount;
			}

			auto fullStorage = _workingPkt.GetStorage(DrawablesPacket::Storage::Vertex);
			return MakeIteratorRange(
				const_cast<void*>(PtrAdd(fullStorage.begin(), _lastQueuedDrawable->_geo->_vertexStreams[0]._vbOffset + _lastQueuedDrawVertexCountOffset * _lastQueuedDrawable->_vertexStride)),
				const_cast<void*>(PtrAdd(fullStorage.begin(), _lastQueuedDrawable->_geo->_vertexStreams[0]._vbOffset + offsetPlusNewCount * _lastQueuedDrawable->_vertexStride)));
		}

		void AbandonDraws() override
		{
			_workingPkt.Reset();
			_lastQueuedDrawable = nullptr;
			_lastQueuedDrawVertexCountOffset = 0;
		}

		SequencerConfig& GetSequencerConfig(const std::shared_ptr<ITechniqueDelegate>& techniqueDelegate, const FrameBufferDesc& fbDesc, unsigned subpassIndex)
		{
			auto hash = Metal::GraphicsPipelineBuilder::CalculateFrameBufferRelevance(fbDesc, subpassIndex);
			auto i = LowerBound(_sequencerConfigs, hash);
			if (i==_sequencerConfigs.end() || i->first != hash) {
				auto result = _pipelineAcceleratorPool->CreateSequencerConfig("immediate-drawables");
				_pipelineAcceleratorPool->SetTechniqueDelegate(*result, techniqueDelegate);
				_pipelineAcceleratorPool->SetFrameBufferDesc(*result, fbDesc, subpassIndex);
				i = _sequencerConfigs.insert(i, std::make_pair(hash, std::move(result)));
			}
			return *i->second;
		}

		void ExecuteDraws(
			ParsingContext& parserContext,
			const std::shared_ptr<ITechniqueDelegate>& techniqueDelegate,
			const FrameBufferDesc& fbDesc,
			unsigned subpassIndex) override
		{
			TRY {
				assert(parserContext.GetViewport()._width * parserContext.GetViewport()._height);
				if (!_workingPkt._drawables.empty()) {
					parserContext.GetUniformDelegateManager()->InvalidateUniforms();
					auto& sequencerConfig = GetSequencerConfig(techniqueDelegate, fbDesc, subpassIndex);
					Techniques::DrawOptions options;
					options._pipelineAcceleratorsVisibility = _pipelineAcceleratorsVisibility;
					Draw(
						parserContext,
						*_pipelineAcceleratorPool,
						sequencerConfig,
						_workingPkt,
						options);
				}
			} CATCH(...) {
				AbandonDraws();
				throw;
			} CATCH_END

			AbandonDraws();	// (this just clears out everything prepared)
		}

		void PrepareResources(
			std::promise<PreparedResourcesVisibility>&& promise,
			const std::shared_ptr<ITechniqueDelegate>& techniqueDelegate,
			const FrameBufferDesc& fbDesc,
			unsigned subpassIndex) override
		{
			auto& sequencerConfig = GetSequencerConfig(techniqueDelegate, fbDesc, subpassIndex);
			Techniques::PrepareResources(std::move(promise), *_pipelineAcceleratorPool, sequencerConfig, _workingPkt);
		}

		PreparedResourcesVisibility StallAndPrepareResources(
			const std::shared_ptr<ITechniqueDelegate>& techniqueDelegate,
			const FrameBufferDesc& fbDesc,
			unsigned subpassIndex) override
		{
			std::promise<Techniques::PreparedResourcesVisibility> promisedPrepare;
			auto futurePrepare = promisedPrepare.get_future();
			PrepareResources(std::move(promisedPrepare), techniqueDelegate, fbDesc, subpassIndex);
			YieldToPool(futurePrepare);
			auto prepare = futurePrepare.get();
			_pipelineAcceleratorsVisibility = _pipelineAcceleratorPool->VisibilityBarrier(prepare._pipelineAcceleratorsVisibility);
			return prepare;
		}

		virtual DrawablesPacket* GetDrawablesPacket() override
		{
			return &_workingPkt;
		}

		virtual bool IsEmpty() override
		{
			return _workingPkt._drawables.empty();
		}

		virtual std::shared_ptr<IPipelineAcceleratorPool> GetPipelineAcceleratorPool() override
		{
			return _pipelineAcceleratorPool;
		}

		virtual void OnFrameBarrier() override
		{
			// Removed assertions related to keeping drawable packets empty here. This is because OnFrameBarrier()
			// can be called on a non-framebarrier -- ie, if we just want to advance the visibility barrier for the
			// pipeline accelerators
			_pipelineAcceleratorsVisibility = _pipelineAcceleratorPool->VisibilityBarrier();
		}

		DrawableSubmitter(std::shared_ptr<IPipelineAcceleratorPool> pipelineAccelerators)
		: _pipelineAcceleratorPool(std::move(pipelineAccelerators))
		{
			_lastQueuedDrawable = nullptr;
			_lastQueuedDrawVertexCountOffset = 0;
		}

	protected:
		DrawablesPacket _workingPkt;
		std::shared_ptr<IPipelineAcceleratorPool> _pipelineAcceleratorPool;
		std::vector<std::pair<uint64_t, std::shared_ptr<PipelineAccelerator>>> _pipelineAccelerators;
		DrawableWithVertexCount* _lastQueuedDrawable = nullptr;
		unsigned _lastQueuedDrawVertexCountOffset = 0;
		std::vector<std::pair<uint64_t, std::shared_ptr<SequencerConfig>>> _sequencerConfigs;
		std::vector<std::pair<uint64_t, std::shared_ptr<UniformsStreamInterface>>> _usis;
		VisibilityMarkerId _pipelineAcceleratorsVisibility = 0;
		EncoderState _pendingEncoderState;

		template<typename InputAssemblyType>
			PipelineAccelerator* GetPipelineAccelerator(
				IteratorRange<const InputAssemblyType*> inputAssembly,
				const RenderCore::Assets::RenderStateSet& stateSet,
				Topology topology,
				const ParameterBox* shaderSelectors,
				const std::shared_ptr<RenderCore::Assets::ShaderPatchCollection>& patchCollection)
		{
			uint64_t hashCode = HashInputAssembly(inputAssembly, stateSet.GetHash());
			if (topology != Topology::TriangleList)
				hashCode = HashCombine((uint64_t)topology, hashCode);	// awkward because it's just a small integer value
			if (shaderSelectors && shaderSelectors->GetCount() != 0) {
				hashCode = HashCombine(shaderSelectors->GetParameterNamesHash(), hashCode);
				hashCode = HashCombine(shaderSelectors->GetHash(), hashCode);
			}
			if (patchCollection)
				hashCode = HashCombine(patchCollection->GetHash(), hashCode);

			auto existing = LowerBound(_pipelineAccelerators, hashCode);
			if (existing != _pipelineAccelerators.end() && existing->first == hashCode)
				return existing->second.get();

			auto newAccelerator = _pipelineAcceleratorPool->CreatePipelineAccelerator(
				patchCollection, nullptr,
				shaderSelectors ? *shaderSelectors : ParameterBox{}, inputAssembly,
				topology, stateSet);
			// Note that we keep this pipeline accelerator alive indefinitely 
			_pipelineAccelerators.insert(existing, std::make_pair(hashCode, newAccelerator));
			return newAccelerator.get();
		}

		UniformsStreamInterface* ProtectLifetime(const UniformsStreamInterface& usi)
		{
			auto hash = usi.GetHash();
			assert(hash != 0);
			auto i = LowerBound(_usis, hash);
			if (i != _usis.end() && i->first == hash)
				return i->second.get();
			auto result = std::make_shared<UniformsStreamInterface>(usi);
			_usis.insert(i, std::make_pair(hash, result));
			return result.get();
		}
	};

	std::shared_ptr<IDrawableSubmitter> CreateDrawableSubmitter(std::shared_ptr<IPipelineAcceleratorPool> pipelineAccelerators)
	{
		return std::make_shared<DrawableSubmitter>(std::move(pipelineAccelerators));
	}

	void IDrawableSubmitter::ExecuteDraws(ParsingContext& parsingContext, const std::shared_ptr<ITechniqueDelegate>& techDel, const RenderPassInstance& rpi)
	{
		ExecuteDraws(parsingContext, techDel, rpi.GetFrameBufferDesc(), rpi.GetCurrentSubpassIndex());
	}

	IteratorRange<void*> QueueDraw(
		DrawablesPacket& pkt,
		size_t vertexCount, size_t vStride,
		PipelineAccelerator& pipeline,
		DescriptorSetAccelerator& prebuiltDescriptorSet,
		const UniformsStreamInterface* uniformStreamInterface,
		RetainedUniformsStream&& uniforms,
		Topology topology)
	{
		auto vertexDataSize = vertexCount * vStride;

		auto* drawable = pkt._drawables.Allocate<DrawableWithVertexCount>();
		drawable->_drawFn = &DrawableWithVertexCount::ExecuteFn;
		auto* geo = pkt.CreateTemporaryGeo();
		DrawablesPacket::AllocateStorageResult vertexStorage;
		if (vertexDataSize) {
			vertexStorage = pkt.AllocateStorage(DrawablesPacket::Storage::Vertex, vertexDataSize);
			geo->_vertexStreams[0]._type = DrawableGeo::StreamType::PacketStorage;
			geo->_vertexStreams[0]._vbOffset = vertexStorage._startOffset;
			geo->_vertexStreamCount = 1;
		}
		geo->_ibFormat = Format(0);
		drawable->_geo = geo;
		drawable->_pipeline = &pipeline;
		drawable->_descriptorSet = &prebuiltDescriptorSet;
		drawable->_vertexCount = (unsigned)vertexCount;
		drawable->_vertexStride = (unsigned)vStride;
		drawable->_vertexBytesAllocated = (unsigned)vertexDataSize;
		drawable->_deformInstanceIdx = 0;
		drawable->_matHash = "do-not-combine"_h;
		if (uniformStreamInterface) {
			drawable->_looseUniformsInterface = uniformStreamInterface;		// note lifetime must be preserved by the caller
			drawable->_uniforms = std::move(uniforms);
		}
		return vertexStorage._data;
	}

	VerticesAndIndices QueueDraw(
		DrawablesPacket& pkt,
		size_t vertexCount, size_t vStride,
		size_t indexCount, size_t indexStride,
		PipelineAccelerator& pipeline,
		DescriptorSetAccelerator& prebuiltDescriptorSet,
		const UniformsStreamInterface* uniformStreamInterface,
		RetainedUniformsStream&& uniforms,
		Topology topology)
	{
		assert(indexCount && indexStride);

		auto* drawable = pkt._drawables.Allocate<DrawableWithVertexCount>();
		drawable->_drawFn = &DrawableWithVertexCount::IndexedExecuteFn;
		auto* geo = pkt.CreateTemporaryGeo();
		DrawablesPacket::AllocateStorageResult vertexStorage;
		if (vertexCount * vStride) {
			vertexStorage = pkt.AllocateStorage(DrawablesPacket::Storage::Vertex, vertexCount * vStride);
			geo->_vertexStreams[0]._type = DrawableGeo::StreamType::PacketStorage;
			geo->_vertexStreams[0]._vbOffset = vertexStorage._startOffset;
			geo->_vertexStreamCount = 1;
		}
		auto indexStorage = pkt.AllocateStorage(DrawablesPacket::Storage::Index, indexCount*indexStride);
		geo->_ibStreamType = DrawableGeo::StreamType::PacketStorage;
		geo->_ibOffset = indexStorage._startOffset;
		geo->_ibFormat = Format::R16_UINT;

		drawable->_geo = geo;
		drawable->_pipeline = &pipeline;
		drawable->_descriptorSet = &prebuiltDescriptorSet;
		drawable->_vertexCount = (unsigned)indexCount;
		drawable->_vertexStride = (unsigned)vStride;
		drawable->_vertexBytesAllocated = unsigned(vertexCount * vStride);
		drawable->_deformInstanceIdx = 0;
		drawable->_matHash = "do-not-combine"_h;
		if (uniformStreamInterface) {
			drawable->_looseUniformsInterface = uniformStreamInterface;		// note lifetime must be preserved by the caller
			drawable->_uniforms = std::move(uniforms);
		}
		return { vertexStorage._data, indexStorage._data.Cast<uint16_t*>() };
	}

	IteratorRange<void*> QueueDrawMany(
		DrawablesPacket& pkt,
		size_t vertexCount, size_t vStride,
		PipelineAccelerator& pipeline,
		DescriptorSetAccelerator& prebuiltDescriptorSet,
		const UniformsStreamInterface* uniformStreamInterface,
		std::vector<RetainedUniformsStream>&& uniforms,
		Topology topology)
	{
		auto vertexDataSize = vertexCount * vStride;

		auto* drawable = pkt._drawables.Allocate<DrawableManyWithVertexCount>();
		drawable->_drawFn = &DrawableManyWithVertexCount::ExecuteFn;
		auto* geo = pkt.CreateTemporaryGeo();
		DrawablesPacket::AllocateStorageResult vertexStorage;
		if (vertexDataSize) {
			vertexStorage = pkt.AllocateStorage(DrawablesPacket::Storage::Vertex, vertexDataSize);
			geo->_vertexStreams[0]._type = DrawableGeo::StreamType::PacketStorage;
			geo->_vertexStreams[0]._vbOffset = vertexStorage._startOffset;
			geo->_vertexStreamCount = 1;
		}
		geo->_ibFormat = Format(0);
		drawable->_geo = geo;
		drawable->_pipeline = &pipeline;
		drawable->_descriptorSet = &prebuiltDescriptorSet;
		drawable->_vertexCount = (unsigned)vertexCount;
		drawable->_vertexStride = (unsigned)vStride;
		drawable->_bytesAllocated = (unsigned)vertexDataSize;
		drawable->_deformInstanceIdx = 0;
		drawable->_matHash = "do-not-combine"_h;
		if (uniformStreamInterface) {
			drawable->_looseUniformsInterface = uniformStreamInterface;		// note lifetime must be preserved by the caller
			drawable->_uniforms = std::move(uniforms);
		}
		return vertexStorage._data;
	}

	void QueueDraw(
		DrawablesPacket& pkt,
		size_t vertexCount,
		DrawableGeo& customGeo,
		PipelineAccelerator& pipeline,
		DescriptorSetAccelerator& prebuiltDescriptorSet,
		const UniformsStreamInterface* uniformStreamInterface,
		RetainedUniformsStream&& uniforms,
		Topology topology)
	{
		bool indexed = customGeo._ibFormat != Format(0);
		auto* drawable = pkt._drawables.Allocate<DrawableWithVertexCount>();
		drawable->_drawFn = indexed ? &DrawableWithVertexCount::IndexedExecuteFn : &DrawableWithVertexCount::ExecuteFn;
		drawable->_geo = &customGeo;
		drawable->_pipeline = &pipeline;
		drawable->_descriptorSet = &prebuiltDescriptorSet;
		drawable->_vertexCount = (unsigned)vertexCount;
		drawable->_vertexStride = drawable->_vertexBytesAllocated = 0;
		drawable->_deformInstanceIdx = 0;
		DEBUG_ONLY(drawable->_userGeo = true;)
		drawable->_matHash = "do-not-combine"_h;
		if (uniformStreamInterface) {
			drawable->_looseUniformsInterface = uniformStreamInterface;		// note lifetime must be preserved by the caller
			drawable->_uniforms = std::move(uniforms);
		}
	}

	void QueueDraw(
		DrawablesPacket& pkt,
		unsigned groupCountX, unsigned groupCountY, unsigned groupCountZ,
		PipelineAccelerator& pipeline,
		DescriptorSetAccelerator& prebuiltDescriptorSet,
		const UniformsStreamInterface* uniformStreamInterface,
		RetainedUniformsStream&& uniforms)
	{
		assert(groupCountX && groupCountY && groupCountZ);
		auto* drawable = pkt._drawables.Allocate<DrawableMeshTasks>();
		drawable->_drawFn = &DrawableMeshTasks::ExecuteFn;
		drawable->_groupCountX = groupCountX;
		drawable->_groupCountY = groupCountY;
		drawable->_groupCountZ = groupCountZ;
		drawable->_geo = nullptr;
		drawable->_pipeline = &pipeline;
		drawable->_descriptorSet = &prebuiltDescriptorSet;
		drawable->_deformInstanceIdx = 0;
		if (uniformStreamInterface) {
			drawable->_looseUniformsInterface = uniformStreamInterface;		// note lifetime must be preserved by the caller
			drawable->_uniforms = std::move(uniforms);
		}
	}

	void QueueDrawMany(
		DrawablesPacket& pkt,
		size_t vertexCount,
		DrawableGeo& customGeo,
		PipelineAccelerator& pipeline,
		DescriptorSetAccelerator& prebuiltDescriptorSet,
		const UniformsStreamInterface* uniformStreamInterface,
		std::vector<RetainedUniformsStream>&& uniforms,
		Topology topology)
	{
		bool indexed = customGeo._ibFormat != Format(0);
		auto* drawable = pkt._drawables.Allocate<DrawableManyWithVertexCount>();
		drawable->_drawFn = indexed ? &DrawableManyWithVertexCount::IndexedExecuteFn : &DrawableManyWithVertexCount::ExecuteFn;
		drawable->_geo = &customGeo;
		drawable->_pipeline = &pipeline;
		drawable->_descriptorSet = &prebuiltDescriptorSet;
		drawable->_vertexCount = (unsigned)vertexCount;
		drawable->_vertexStride = drawable->_bytesAllocated = 0;
		drawable->_deformInstanceIdx = 0;
		DEBUG_ONLY(drawable->_userGeo = true;)
		drawable->_matHash = "do-not-combine"_h;
		if (uniformStreamInterface) {
			drawable->_looseUniformsInterface = uniformStreamInterface;		// note lifetime must be preserved by the caller
			drawable->_uniforms = std::move(uniforms);
		}
	}

	void QueueDrawInstanced(
		DrawablesPacket& pkt,
		size_t vertexCount, size_t instanceCount,
		DrawableGeo& customGeo,
		PipelineAccelerator& pipeline,
		DescriptorSetAccelerator& prebuiltDescriptorSet,
		const UniformsStreamInterface* uniformStreamInterface,
		RetainedUniformsStream&& uniforms,
		Topology topology)
	{
		bool indexed = customGeo._ibFormat != Format(0);
		auto* drawable = pkt._drawables.Allocate<DrawableWithInstanceAndVertexCount>();
		drawable->_drawFn = indexed ? &DrawableWithInstanceAndVertexCount::IndexedExecuteFn : &DrawableWithInstanceAndVertexCount::ExecuteFn;
		drawable->_geo = &customGeo;
		drawable->_pipeline = &pipeline;
		drawable->_descriptorSet = &prebuiltDescriptorSet;
		drawable->_vertexCount = (unsigned)vertexCount;
		drawable->_vertexStride = drawable->_bytesAllocated = 0;
		drawable->_instanceCount = instanceCount;
		DEBUG_ONLY(drawable->_userGeo = true;)
		drawable->_matHash = "do-not-combine"_h;
		if (uniformStreamInterface) {
			drawable->_looseUniformsInterface = uniformStreamInterface;		// note lifetime must be preserved by the caller
			drawable->_uniforms = std::move(uniforms);
		}
	}

	IDrawableSubmitter::~IDrawableSubmitter() {}
	RetainedUniformsStream::RetainedUniformsStream() = default;
	RetainedUniformsStream::RetainedUniformsStream(const RetainedUniformsStream&) = default;
	RetainedUniformsStream::RetainedUniformsStream(RetainedUniformsStream&&) = default;
	RetainedUniformsStream& RetainedUniformsStream::operator=(const RetainedUniformsStream&) = default;
	RetainedUniformsStream& RetainedUniformsStream::operator=(RetainedUniformsStream&&) = default;
	RetainedUniformsStream::~RetainedUniformsStream() = default;

}}

