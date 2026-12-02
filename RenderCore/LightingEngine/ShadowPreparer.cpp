// Distributed under the MIT License (See
// accompanying file "LICENSE" or the website
// http://www.opensource.org/licenses/mit-license.php)

#include "ShadowPreparer.h"
#include "ShadowUniforms.h"
#include "StandardLightScene.h"
#include "RenderStepFragments.h"
#include "LightingEngineApparatus.h"
#include "Sequence.h"
#include "../Techniques/PipelineAccelerator.h"
#include "../Techniques/ParsingContext.h"
#include "../Techniques/RenderPass.h"
#include "../Techniques/TechniqueDelegates.h"
#include "../Techniques/DrawableDelegates.h"
#include "../Techniques/CommonBindings.h"
#include "../Techniques/CommonResources.h"
#include "../Techniques/SubFrameUtil.h"
#include "../Techniques/Services.h"
#include "../Metal/DeviceContext.h"
#include "../Assets/PredefinedDescriptorSetLayout.h"
#include "../Assets/Continuation.h"
#include "../IDevice.h"
#include "../../Assets/Marker.h"
#include <vector>

using namespace Utility::Literals;

namespace RenderCore { namespace LightingEngine
{
	class PreparedShadowResult : public IPreparedShadowResult
	{
	public:
		IDescriptorSet* _graphicsDescriptorSet = nullptr, *_computeDescriptorSet = nullptr;
		IDescriptorSet* GetDescriptorSet() const override { assert(_graphicsDescriptorSet); return _graphicsDescriptorSet; }
		IDescriptorSet* GetComputeDescriptorSet() const override { assert(_computeDescriptorSet); return _computeDescriptorSet; }
	};

	IPreparedShadowResult::~IPreparedShadowResult() {}

	class DMShadowPreparer : public IShadowPreparer
	{
	public:
		Techniques::RenderPassInstance Begin(
			Techniques::ParsingContext& parsingContext,
			Internal::ILightBase& projection,
			Techniques::IFrameBufferPool& shadowGenFrameBufferPool,
			Techniques::IAttachmentPool& shadowGenAttachmentPool,
			ViewPool& viewPool) override;

		void End(
			Techniques::ParsingContext& parsingContext,
			Techniques::RenderPassInstance& rpi,
			IPreparedShadowResult& res) override;

		std::pair<std::shared_ptr<Techniques::SequencerConfig>, std::shared_ptr<Techniques::IShaderResourceDelegate>> GetSequencerConfig() override;
		std::shared_ptr<IPreparedShadowResult> CreatePreparedShadowResult() override;
		void SetDescriptorSetLayout(const std::shared_ptr<RenderCore::Assets::PredefinedDescriptorSetLayout>& descSetLayout, PipelineType pipelineType) override;

		DMShadowPreparer(
			const ShadowOperatorDesc& desc,
			const std::shared_ptr<Techniques::IPipelineAcceleratorPool>& pipelineAccelerators,
			const std::shared_ptr<Techniques::ITechniqueDelegate>& shadowGenDelegate);
		~DMShadowPreparer();

	private:
		std::shared_ptr<Techniques::IPipelineAcceleratorPool> _pipelineAccelerators;

		Techniques::FragmentStitchingContext::StitchResult _fbDesc;
		std::shared_ptr<Techniques::SequencerConfig> _sequencerConfigs;
		std::shared_ptr<Techniques::IShaderResourceDelegate> _uniformDelegate;

		Techniques::ProjectionDesc _savedProjectionDesc;
		ViewportDesc _savedViewport;

		Internal::PreparedDMShadowFrustum _workingDMFrustum;

		Techniques::SubFrameDescriptorSetHeap _graphicsDescSetHeap;
		Techniques::SubFrameDescriptorSetHeap _computeDescSetHeap;
		std::vector<DescriptorSetInitializer::BindTypeAndIdx> _graphicsDescSetSlotBindings;
		std::vector<DescriptorSetInitializer::BindTypeAndIdx> _computeDescSetSlotBindings;
		bool _graphicsDescSetGood = false, _computeDescSetGood = false;
		float _shadowTextureSize = 0.f;
		unsigned _maxFrustumCount = 0;
		ViewPool* _viewPool = nullptr;

		class UniformDelegate : public Techniques::IShaderResourceDelegate
		{
		public:
			void WriteImmediateData(Techniques::ParsingContext& context, const void* objectContext, unsigned idx, IteratorRange<void*> dst) override
			{
				switch (idx) {
				case 0:
					if (!_preparer->_workingDMFrustum._cbSource.size()) {
						std::memset(dst.begin(), 0, dst.size()); // dummy values
					} else {
						assert(_preparer->_workingDMFrustum._cbSource.size() == dst.size());
						std::memcpy(dst.begin(), _preparer->_workingDMFrustum._cbSource.begin(), dst.size());
					}
					break;
				case 1:
					{
						#if defined(_DEBUG)
							unsigned projCount = _preparer->_workingDMFrustum._frustumCount;
							if (_preparer->_workingDMFrustum._enableNearCascade) ++projCount;
							assert(dst.size() == sizeof(Float4x4)*std::max(1u, projCount));
						#endif
						std::memcpy(dst.begin(), _preparer->_workingDMFrustum._multiViewWorldToClip, dst.size());
					}
					break;
				default:
					UNREACHABLE();
					break;
				}
			}

			size_t GetImmediateDataSize(Techniques::ParsingContext& context, const void* objectContext, unsigned idx) override
			{
				switch (idx) {
				case 0: 
					if (!_preparer->_workingDMFrustum._cbSource.size())		// we can hit this when the subprojection count is 0
						return 1024;
					return _preparer->_workingDMFrustum._cbSource.size();
				case 1:
					{
						unsigned projCount = _preparer->_workingDMFrustum._frustumCount;
						if (_preparer->_workingDMFrustum._enableNearCascade) ++projCount;
						return sizeof(Float4x4)*std::max(1u, projCount);
					}
				default:
					UNREACHABLE();
					return 0;
				}
			}
		
			UniformDelegate(DMShadowPreparer& preparer) : _preparer(&preparer)
			{
				BindImmediateData(0, "ShadowProjection"_h, {});
				BindImmediateData(1, "MultiViewProperties"_h, {});
			}
			DMShadowPreparer* _preparer;
		};
	};

	IShadowPreparer::~IShadowPreparer() {}

	namespace Internal
	{
		class StandardShadowProjection : public Internal::ILightBase, public IDepthTextureResolve, public IArbitraryShadowProjections, public IOrthoShadowProjections, public INearShadowProjection
		{
		public:
			using Projections = MultiProjection<MaxShadowTexturesPerLight>;
			Projections     _projections;

			float           _worldSpaceResolveBias = 0.f;
			float           _tanBlurAngle = 0.00436f;
			float           _minBlurSearchPixels = 0.5f, _maxBlurSearchPixels = 25.f;
			float			_casterDistanceExtraBias = 0.f;

			bool 			_multiViewInstancingPath = false;

			virtual void SetDesc(const Desc& newDesc) override
			{
				_worldSpaceResolveBias = newDesc._worldSpaceResolveBias;
				_tanBlurAngle = newDesc._tanBlurAngle;
				_minBlurSearchPixels = newDesc._minBlurSearch;
				_maxBlurSearchPixels = newDesc._maxBlurSearch;
				_casterDistanceExtraBias = newDesc._casterDistanceExtraBias;
			}
			virtual Desc GetDesc() const override
			{
				return Desc { _worldSpaceResolveBias, _tanBlurAngle, _minBlurSearchPixels, _maxBlurSearchPixels, _casterDistanceExtraBias };
			}

			virtual void SetArbitrarySubProjections(
				IteratorRange<const Float4x4*> worldToCamera,
				IteratorRange<const Float4x4*> cameraToProjection) override
			{
				assert(_projections._mode == ShadowProjectionMode::Arbitrary || _projections._mode == ShadowProjectionMode::ArbitraryCubeMap);
				assert(worldToCamera.size() <= Internal::MaxShadowTexturesPerLight);
				assert(!worldToCamera.empty());
				assert(worldToCamera.size() == cameraToProjection.size());
				auto projCount = std::min((size_t)Internal::MaxShadowTexturesPerLight, worldToCamera.size());
				assert(projCount <= _projections._operatorNormalProjCount);     // a mis-match here means it does not agree with the operator
				for (unsigned c=0; c<projCount; ++c) {
					_projections._fullProj[c]._worldToProjTransform = Combine(worldToCamera[c], cameraToProjection[c]);
					_projections._minimalProjection[c] = ExtractMinimalProjection(cameraToProjection[c]);
				}
				_projections._normalProjCount = (unsigned)projCount;
			}

			virtual void SetWorldToOrthoView(const Float4x4& worldToCamera) override
			{
				assert(_projections._mode == ShadowProjectionMode::Ortho);
				assert(IsOrthonormal(Truncate3x3(worldToCamera)));
				_projections._definitionViewMatrix = worldToCamera;
			}

			virtual void SetOrthoSubProjections(IteratorRange<const OrthoSubProjection*> projections) override
			{
				assert(_projections._mode == ShadowProjectionMode::Ortho);
				assert(projections.size() < Internal::MaxShadowTexturesPerLight);
				auto projCount = std::min((size_t)Internal::MaxShadowTexturesPerLight, projections.size());
				assert(projCount <= _projections._operatorNormalProjCount);     // a mis-match here means it does not agree with the operator
				for (unsigned c=0; c<projCount; ++c) {
					_projections._orthoSub[c]._leftTopFront = projections[c]._leftTopFront;
					_projections._orthoSub[c]._rightBottomBack = projections[c]._rightBottomBack;

					auto projTransform = OrthogonalProjection(
						projections[c]._leftTopFront[0], projections[c]._leftTopFront[1], 
						projections[c]._rightBottomBack[0], projections[c]._rightBottomBack[1], 
						projections[c]._leftTopFront[2], projections[c]._rightBottomBack[2],
						GeometricCoordinateSpace::RightHanded, Techniques::GetDefaultClipSpaceType());
					_projections._fullProj[c]._worldToProjTransform = Combine(_projections._definitionViewMatrix, projTransform);
					_projections._minimalProjection[c] = ExtractMinimalProjection(projTransform);
				}
				_projections._normalProjCount = (unsigned)projCount;
			}

			virtual Float4x4 GetWorldToOrthoView() const override
			{
				assert(_projections._mode == ShadowProjectionMode::Ortho);
				return _projections._definitionViewMatrix;
			}

			virtual std::vector<OrthoSubProjection> GetOrthoSubProjections() const override
			{
				assert(_projections._mode == ShadowProjectionMode::Ortho);
				std::vector<OrthoSubProjection> result;
				result.reserve(_projections._normalProjCount);
				for (unsigned c=0; c<_projections._normalProjCount; ++c)
					result.push_back(OrthoSubProjection{_projections._orthoSub[c]._leftTopFront, _projections._orthoSub[c]._rightBottomBack});
				return result;
			}

			virtual void SetProjection(const Float4x4& nearWorldToProjection) override
			{
				assert(_projections._useNearProj);
				_projections._specialNearProjection = nearWorldToProjection;
				_projections._specialNearMinimalProjection = ExtractMinimalProjection(nearWorldToProjection);
			}

			virtual void* QueryInterface(uint64_t interfaceTypeCode) override
			{
				switch (interfaceTypeCode) {
				case TypeHashCode<IDepthTextureResolve>:
					return (IDepthTextureResolve*)this;
				case TypeHashCode<IArbitraryShadowProjections>:
					if (_projections._mode == ShadowProjectionMode::Arbitrary || _projections._mode == ShadowProjectionMode::ArbitraryCubeMap)
						return (IArbitraryShadowProjections*)this;
					return nullptr;
				case TypeHashCode<IOrthoShadowProjections>:
					if (_projections._mode == ShadowProjectionMode::Ortho)
						return (IOrthoShadowProjections*)this;
					return nullptr;
				case TypeHashCode<INearShadowProjection>:
					if (_projections._useNearProj)
						return (INearShadowProjection*)this;
					return nullptr;
				case TypeHashCode<StandardShadowProjection>:
					return this;
				}
				return nullptr;
			}
		};
	}

	SequenceParseId CreateShadowParseInSequence(
		SequenceIterator& iterator,
		Sequence& sequence,
		Internal::ILightBase& proj,
		std::shared_ptr<XLEMath::ArbitraryConvexVolumeTester> volumeTester)
	{
		auto& standardProj = *checked_cast<Internal::StandardShadowProjection*>(&proj);
		if (standardProj._multiViewInstancingPath) {
			std::vector<Techniques::ProjectionDesc> projDescs;
			projDescs.resize(standardProj._projections.Count());
			CalculateProjections(MakeIteratorRange(projDescs), standardProj._projections);
			return sequence.CreateMultiViewParseScene(Techniques::BatchFlags::Opaque, std::move(projDescs), std::move(volumeTester));
		} else {
			if (volumeTester) {
				return sequence.CreateParseScene(Techniques::BatchFlags::Opaque, std::move(volumeTester));
			} else
				return sequence.CreateParseScene(Techniques::BatchFlags::Opaque);
		}
	}

	static Internal::PreparedDMShadowFrustum SetupPreparedDMShadowFrustum(
		Internal::ILightBase& projectionBase, float shadowTextureSize, unsigned operatorMaxFrustumCount)
	{
		assert(projectionBase.QueryInterface(TypeHashCode<Internal::StandardShadowProjection>) == &projectionBase);
		auto& projection = *(Internal::StandardShadowProjection*)&projectionBase;
		auto projectionCount = std::min(projection._projections.Count(), Internal::MaxShadowTexturesPerLight);
		if (!projectionCount)
			return Internal::PreparedDMShadowFrustum{};

		Internal::PreparedDMShadowFrustum preparedResult;
		preparedResult.InitialiseConstants(projection._projections, operatorMaxFrustumCount, projection._maxBlurSearchPixels / shadowTextureSize);
		preparedResult._resolveParameters._worldSpaceResolveBias = projection._worldSpaceResolveBias;
		preparedResult._resolveParameters._tanBlurAngle = projection._tanBlurAngle;
		preparedResult._resolveParameters._minBlurSearchNorm = projection._minBlurSearchPixels / shadowTextureSize;
		preparedResult._resolveParameters._maxBlurSearchNorm = projection._maxBlurSearchPixels / shadowTextureSize;
		preparedResult._resolveParameters._shadowTextureSize = shadowTextureSize;
		preparedResult._resolveParameters._casterDistanceExtraBias = projection._casterDistanceExtraBias;
		XlZeroMemory(preparedResult._resolveParameters._dummy);

		return preparedResult;
	}

	Techniques::RenderPassInstance DMShadowPreparer::Begin(
		Techniques::ParsingContext& parsingContext,
		Internal::ILightBase& projectionBase,
		Techniques::IFrameBufferPool& shadowGenFrameBufferPool,
		Techniques::IAttachmentPool& shadowGenAttachmentPool,
		ViewPool& viewPool)
	{
		assert(projectionBase.QueryInterface(TypeHashCode<Internal::StandardShadowProjection>) == &projectionBase);
		auto& projection = *(Internal::StandardShadowProjection*)&projectionBase;
		_workingDMFrustum = SetupPreparedDMShadowFrustum(projection, _shadowTextureSize, _maxFrustumCount);
		assert(_workingDMFrustum.IsReady());
		assert(!_fbDesc._fbDesc.GetSubpasses().empty());
		_savedProjectionDesc = parsingContext.GetProjectionDesc();
		_savedViewport = parsingContext.GetViewport();
		auto rpi = Techniques::RenderPassInstance{
			parsingContext.GetThreadContext(),
			_fbDesc._fbDesc, _fbDesc._fullAttachmentDescriptions,
			shadowGenFrameBufferPool, shadowGenAttachmentPool, nullptr, {}};
		parsingContext.GetViewport() = rpi.GetDefaultViewport();
		_viewPool = &viewPool;
		return rpi;
	}

	static IteratorRange<const void*> GetDummyCBSourcePkt()
	{
		static std::vector<uint8_t> result(1024, 0);
		return result;
	}

	void DMShadowPreparer::End(
		Techniques::ParsingContext& parsingContext,
		Techniques::RenderPassInstance& rpi,
		IPreparedShadowResult& res)
	{
		assert(_graphicsDescSetGood || _computeDescSetGood);

		DescriptorSetInitializer descSetInit;
		auto srv = _viewPool->GetTextureView(rpi.GetDepthStencilAttachmentResource(), BindFlag::ShaderResource, {});
		const IResourceView* srvs[] = { srv.get() };
		IteratorRange<const void*> immediateData[3];
		if (_workingDMFrustum._cbSource.size() > 0) immediateData[0] = {_workingDMFrustum._cbSource.begin(), _workingDMFrustum._cbSource.end()};
		else immediateData[0] = GetDummyCBSourcePkt();
		immediateData[1] = MakeOpaqueIteratorRange(_workingDMFrustum._resolveParameters);
		auto screenToShadow = Internal::BuildScreenToShadowProjection(
			_workingDMFrustum._mode,
			_workingDMFrustum._frustumCount,
			_workingDMFrustum._cbSource,
			_savedProjectionDesc._cameraToWorld,
			_savedProjectionDesc._cameraToProjection);
		immediateData[2] = {screenToShadow.begin(), screenToShadow.end()};
		descSetInit._bindItems._resourceViews = MakeIteratorRange(srvs);
		descSetInit._bindItems._immediateData = MakeIteratorRange(immediateData);

		// We can only use this descriptor set during this frame -- but there's no protections for this, we're on our own
		if (_graphicsDescSetGood) {
			descSetInit._slotBindings = _graphicsDescSetSlotBindings;
			auto* descSet = _graphicsDescSetHeap.Allocate();
			assert(descSet);
			Techniques::WriteWithSubframeImmediates(parsingContext.GetThreadContext(), *descSet, descSetInit);
			checked_cast<PreparedShadowResult*>(&res)->_graphicsDescriptorSet = descSet;
		}

		if (_computeDescSetGood) {
			auto* descSet = _computeDescSetHeap.Allocate();
			descSetInit._slotBindings = _computeDescSetSlotBindings;
			assert(descSet);
			Techniques::WriteWithSubframeImmediates(parsingContext.GetThreadContext(), *descSet, descSetInit);
			checked_cast<PreparedShadowResult*>(&res)->_computeDescriptorSet = descSet;
		}

		parsingContext.GetProjectionDesc() = _savedProjectionDesc;
		parsingContext.GetViewport() = _savedViewport;
	}

	std::pair<std::shared_ptr<Techniques::SequencerConfig>, std::shared_ptr<Techniques::IShaderResourceDelegate>> DMShadowPreparer::GetSequencerConfig()
	{
		return std::make_pair(_sequencerConfigs, _uniformDelegate);
	}

	std::shared_ptr<IPreparedShadowResult> DMShadowPreparer::CreatePreparedShadowResult()
	{
		return std::make_shared<PreparedShadowResult>();
	}

	static const auto s_shadowCascadeModeString = "SHADOW_CASCADE_MODE";
    static const auto s_shadowEnableNearCascadeString = "SHADOW_ENABLE_NEAR_CASCADE";
	static const auto s_shadowSubProjectionCountString = "SHADOW_SUB_PROJECTION_COUNT";
	static const auto s_shadowOrthogonalClipToNearString = "SHADOW_ORTHOGONAL_CLIP_TO_NEAR";

	void DMShadowPreparer::SetDescriptorSetLayout(
		const std::shared_ptr<RenderCore::Assets::PredefinedDescriptorSetLayout>& descSetLayout,
		PipelineType pipelineType)
	{
		auto& commonResources = *Techniques::Services::GetCommonResources();
		auto* heap = pipelineType == PipelineType::Graphics ? &_graphicsDescSetHeap : &_computeDescSetHeap;
		auto* bindings = pipelineType == PipelineType::Graphics ? &_graphicsDescSetSlotBindings : &_computeDescSetSlotBindings;
		*heap = Techniques::SubFrameDescriptorSetHeap {
			*_pipelineAccelerators->GetDevice(),
			descSetLayout->MakeDescriptorSetSignature(&commonResources._samplerPool),
			pipelineType,
			"DMShadowPreparer" };
		bindings->clear();
		bindings->reserve(descSetLayout->_slots.size());
		for (unsigned c=0; c<descSetLayout->_slots.size(); ++c) {
			const auto& s = descSetLayout->_slots[c];
			if (s._nameHash == "DMShadow"_h64) {
				bindings->push_back({DescriptorSetInitializer::BindType::ResourceView, 0, c});
			} else if (s._nameHash == "ShadowProjection"_h64) {
				bindings->push_back({DescriptorSetInitializer::BindType::ImmediateData, 0, c});
			} else if (s._nameHash == "ShadowResolveParameters"_h64) {
				bindings->push_back({DescriptorSetInitializer::BindType::ImmediateData, 1, c});
			} else if (s._nameHash == "ScreenToShadowProjection"_h64) {
				bindings->push_back({DescriptorSetInitializer::BindType::ImmediateData, 2, c});
			}
		}
		_graphicsDescSetGood |= pipelineType == PipelineType::Graphics;
		_computeDescSetGood |= pipelineType == PipelineType::Compute;
	}

	DMShadowPreparer::DMShadowPreparer(
		const ShadowOperatorDesc& desc,
		const std::shared_ptr<Techniques::IPipelineAcceleratorPool>& pipelineAccelerators,
		const std::shared_ptr<Techniques::ITechniqueDelegate>& shadowGenDelegate)
	: _pipelineAccelerators(pipelineAccelerators)
	{
		assert(desc._resolveType == ShadowResolveType::DepthTexture);

		unsigned arrayCount = 0u;
		if (desc._projectionMode != ShadowProjectionMode::ArbitraryCubeMap) {
			arrayCount = desc._normalProjCount + (desc._enableNearCascade ? 1 : 0);
			assert(arrayCount);
		}

		ParameterBox sequencerSelectors;
		if (desc._projectionMode == ShadowProjectionMode::Ortho) {
			sequencerSelectors.SetParameter(s_shadowCascadeModeString, 2);
			sequencerSelectors.SetParameter(s_shadowOrthogonalClipToNearString, 1u);		// cheap solution for geometry behind the shadow camera in orthogonal modes
		} else if (desc._projectionMode == ShadowProjectionMode::ArbitraryCubeMap) {
			sequencerSelectors.SetParameter(s_shadowCascadeModeString, 3);
		} else {
			assert(desc._projectionMode == ShadowProjectionMode::Arbitrary);
			sequencerSelectors.SetParameter(s_shadowCascadeModeString, 1);
		}
		sequencerSelectors.SetParameter(s_shadowEnableNearCascadeString, desc._enableNearCascade?1:0);
		sequencerSelectors.SetParameter(s_shadowSubProjectionCountString, desc._normalProjCount);

		///////////////////////////////
		Techniques::FrameBufferDescFragment fragment;
		{
			SubpassDesc subpass;
			auto attach = fragment.DefineAttachment(Techniques::AttachmentSemantics::ShadowDepthMap)
				.Clear().FinalState(BindFlag::ShaderResource);
			subpass.SetDepthStencil(attach);
			subpass.SetName("prepare-shadow");
			fragment.AddSubpass(std::move(subpass));
		}
		///////////////////////////////
		
		Techniques::FragmentStitchingContext stitchingContext;
		
		// Create a preregistered attachment so we can specify a full resource desc
		// for the shadow texture. This helps distinguish between drawing to a cubemap
		// vs drawing to texture array
		Techniques::PreregisteredAttachment pregAttach;
		pregAttach._semantic = Techniques::AttachmentSemantics::ShadowDepthMap;
		pregAttach._layout = BindFlag::ShaderResource;
		pregAttach._state = Techniques::PreregisteredAttachment::State::Uninitialized;
		if (desc._projectionMode == ShadowProjectionMode::ArbitraryCubeMap) {
			pregAttach._desc = CreateDesc(
				BindFlag::ShaderResource | BindFlag::DepthStencil | BindFlag::TransferDst,
				TextureDesc::PlainCube(desc._width, desc._height, desc._format));
			pregAttach._name = "shadow-map-cube";
		} else {
			pregAttach._desc = CreateDesc(
				BindFlag::ShaderResource | BindFlag::DepthStencil | BindFlag::TransferDst,
				TextureDesc::Plain2D(desc._width, desc._height, desc._format, 1, arrayCount));
			pregAttach._name = "shadow-map";
		}
		stitchingContext.DefineAttachment(pregAttach);

		FrameBufferProperties fbProps { desc._width, desc._height };
		_fbDesc = stitchingContext.TryStitchFrameBufferDesc(MakeIteratorRange(&fragment, &fragment+1), fbProps);

		_sequencerConfigs = pipelineAccelerators->CreateSequencerConfig("shadow-prepare", sequencerSelectors);
		pipelineAccelerators->SetTechniqueDelegate(*_sequencerConfigs, shadowGenDelegate);
		pipelineAccelerators->SetFrameBufferDesc(*_sequencerConfigs, _fbDesc._fbDesc, 0);
		_uniformDelegate = std::make_shared<UniformDelegate>(*this);

		_graphicsDescSetGood = _computeDescSetGood = false;
		_shadowTextureSize = (float)std::min(desc._width, desc._height);
		_maxFrustumCount = desc._normalProjCount;
	}

	DMShadowPreparer::~DMShadowPreparer() {}

	std::future<std::shared_ptr<IShadowPreparer>> CreateCompiledShadowPreparer(
		const ShadowOperatorDesc& desc,
		const std::shared_ptr<Techniques::IPipelineAcceleratorPool>& pipelineAccelerators,
		const std::shared_ptr<SharedTechniqueDelegateBox>& delegatesBox)
	{
		auto shadowGenDelegateFuture = delegatesBox->GetShadowGenTechniqueDelegate(
			desc._multiViewInstancingPath ? Techniques::ShadowGenType::VertexIdViewInstancing : Techniques::ShadowGenType::GSAmplify,
			desc._singleSidedBias, desc._doubleSidedBias, desc._cullMode);

		std::promise<std::shared_ptr<IShadowPreparer>> promise;
		auto result = promise.get_future();
		::Assets::WhenAll(shadowGenDelegateFuture).ThenConstructToPromise(
			std::move(promise),
			[desc, pipelineAccelerators, delegatesBox](auto shadowGenDelegate) mutable {
				return std::make_shared<DMShadowPreparer>(desc, pipelineAccelerators, std::move(shadowGenDelegate));
			});
		return result;
	}

	std::unique_ptr<Internal::ILightBase> CreateStandardShadowProjectionInterface(const ShadowOperatorDesc& desc)
	{
		auto result = std::make_unique<Internal::StandardShadowProjection>();
		result->_projections._mode = desc._projectionMode;
		result->_projections._useNearProj = desc._enableNearCascade;
		result->_projections._operatorNormalProjCount = desc._normalProjCount;
		result->_multiViewInstancingPath = desc._multiViewInstancingPath;
		assert(desc._projectionMode != ShadowProjectionMode::ArbitraryCubeMap || desc._normalProjCount == 6);		// set _normalProjCount to 6 for cube maps
		return result;
	}

	template<int BitCount, typename Input>
		static uint64_t GetBits(Input i)
	{
		auto mask = (1ull<<uint64_t(BitCount))-1ull;
		assert((uint64_t(i) & ~mask) == 0);
		return uint64_t(i) & mask;
	}

	inline uint32_t FloatBits(float i) { return *(uint32_t*)&i; }

	uint64_t ShadowOperatorDesc::GetHash(uint64_t seed) const
	{
		uint64_t h0 = 
			  (GetBits<13>(_width)					<< 0ull)
			| (GetBits<13>(_height)					<< 13ull)
			| (GetBits<8>(_format)					<< 28ull)
			| (GetBits<4>(_normalProjCount)			<< 34ull)
			| (GetBits<4>(_projectionMode)			<< 38ull)
			| (GetBits<4>(_cullMode)				<< 42ull)
			| (GetBits<4>(_resolveType)				<< 46ull)
			| (GetBits<1>(_enableNearCascade)  		<< 50ull)
			| (GetBits<2>(_filterModel)  			<< 51ull)
			| (GetBits<1>(_enableContactHardening)	<< 53ull)
			| (GetBits<1>(_multiViewInstancingPath)	<< 54ull)
			;

		uint64_t h1 = 
				uint64_t(FloatBits(_singleSidedBias._slopeScaledBias))
			|  (uint64_t(FloatBits(_singleSidedBias._depthBiasClamp)) << 32ull)
			;

		uint64_t h2 = 
				uint64_t(FloatBits(_doubleSidedBias._slopeScaledBias))
			|  (uint64_t(FloatBits(_doubleSidedBias._depthBiasClamp)) << 32ull)
			;

		uint64_t h3 = 
				uint64_t(_singleSidedBias._depthBias)
			|  (uint64_t(_doubleSidedBias._depthBias) << 32ull)
			;

		return HashCombine(h0, HashCombine(h1, HashCombine(h2, HashCombine(h3, seed))));
	}

	namespace Internal
	{
		void ShadowResolveParam::WriteShaderSelectors(ParameterBox& selectors) const
		{
			if (_shadowing != ShadowResolveParam::Shadowing::NoShadows) {
				if (_shadowing != ShadowResolveParam::Shadowing::Probe) {
					if (_shadowing == ShadowResolveParam::Shadowing::OrthShadows || _shadowing == ShadowResolveParam::Shadowing::OrthShadowsNearCascade || _shadowing == ShadowResolveParam::Shadowing::OrthHybridShadows) {
						selectors.SetParameter(s_shadowCascadeModeString, 2u);
					} else if (_shadowing == ShadowResolveParam::Shadowing::CubeMapShadows) {
						selectors.SetParameter(s_shadowCascadeModeString, 3u);
					} else
						selectors.SetParameter(s_shadowCascadeModeString, 1u);
					selectors.SetParameter(s_shadowSubProjectionCountString, _normalProjCount);
					selectors.SetParameter(s_shadowEnableNearCascadeString, _shadowing == ShadowResolveParam::Shadowing::OrthShadowsNearCascade ? 1u : 0u);
					selectors.SetParameter("SHADOW_FILTER_MODEL", unsigned(_filterModel));
					selectors.SetParameter("SHADOW_FILTER_CONTACT_HARDENING", _enableContactHardening);
					selectors.SetParameter("SHADOW_RT_HYBRID", unsigned(_shadowing == ShadowResolveParam::Shadowing::OrthHybridShadows));
				} else {
					selectors.SetParameter("SHADOW_PROBE", 1);
				}
			}
		}

		ShadowResolveParam MakeShadowResolveParam(const ShadowOperatorDesc& shadowOp)
		{
			ShadowResolveParam param;
			param._filterModel = shadowOp._filterModel;
			if (shadowOp._resolveType != ShadowResolveType::SemiStaticProbe && shadowOp._resolveType != ShadowResolveType::SemiStaticAndDynamicProbe && shadowOp._resolveType != ShadowResolveType::DynamicProbe) {
				switch (shadowOp._projectionMode) {
				case ShadowProjectionMode::Arbitrary:
					param._shadowing = ShadowResolveParam::Shadowing::PerspectiveShadows;
					assert(!shadowOp._enableNearCascade);
					break;
				case ShadowProjectionMode::Ortho:
					param._shadowing = shadowOp._enableNearCascade ? ShadowResolveParam::Shadowing::OrthShadowsNearCascade : ShadowResolveParam::Shadowing::OrthShadows;
					break;
				case ShadowProjectionMode::ArbitraryCubeMap:
					param._shadowing = ShadowResolveParam::Shadowing::CubeMapShadows;
					assert(!shadowOp._enableNearCascade);
					break;
				}
				param._normalProjCount = shadowOp._normalProjCount;
				param._enableContactHardening = shadowOp._enableContactHardening;
			} else {
				param._shadowing = ShadowResolveParam::Shadowing::Probe;
			}
			return param;
		}
	}

	const char* AsString(ShadowProjectionMode input)
	{
		switch (input) {
		case ShadowProjectionMode::Arbitrary: return "Arbitrary";
		case ShadowProjectionMode::Ortho: return "Ortho";
		case ShadowProjectionMode::ArbitraryCubeMap: return "ArbitraryCubeMap";
		default:
			return nullptr;
		}
	}

	std::optional<ShadowProjectionMode> AsShadowProjectionMode(StringSection<> input)
	{
		if (XlEqString(input, "Arbitrary")) return ShadowProjectionMode::Arbitrary;
		if (XlEqString(input, "Ortho")) return ShadowProjectionMode::Ortho;
		if (XlEqString(input, "ArbitraryCubeMap")) return ShadowProjectionMode::ArbitraryCubeMap;
		return {};
	}

	const char* AsString(ShadowResolveType input)
	{
		switch (input) {
		case ShadowResolveType::DepthTexture: return "DepthTexture";
		case ShadowResolveType::RayTraced: return "RayTraced";
		case ShadowResolveType::SemiStaticProbe: return "SemiStaticProbe";
		case ShadowResolveType::SemiStaticAndDynamicProbe: return "SemiStaticAndDynamicProbe";
		case ShadowResolveType::DynamicProbe: return "DynamicProbe";
		default:
			return nullptr;
		}
	}

	std::optional<ShadowResolveType> AsShadowResolveType(StringSection<> input)
	{
		if (XlEqString(input, "DepthTexture")) return ShadowResolveType::DepthTexture;
		if (XlEqString(input, "RayTraced")) return ShadowResolveType::RayTraced;
		if (XlEqString(input, "SemiStaticProbe")) return ShadowResolveType::SemiStaticProbe;
		if (XlEqString(input, "SemiStaticAndDynamicProbe")) return ShadowResolveType::SemiStaticAndDynamicProbe;
		if (XlEqString(input, "DynamicProbe")) return ShadowResolveType::DynamicProbe;
		return {};
	}

	const char* AsString(ShadowFilterModel input)
	{
		switch (input) {
		case ShadowFilterModel::None: return "None";
		case ShadowFilterModel::PoissonDisc: return "PoissonDisc";
		case ShadowFilterModel::Smooth: return "Smooth";
		default:
			return nullptr;
		}
	}

	std::optional<ShadowFilterModel> AsShadowFilterModel(StringSection<> input)
	{
		if (XlEqString(input, "None")) return ShadowFilterModel::None;
		if (XlEqString(input, "PoissonDisc")) return ShadowFilterModel::PoissonDisc;
		if (XlEqString(input, "Smooth")) return ShadowFilterModel::Smooth;
		return {};
	}

}}

