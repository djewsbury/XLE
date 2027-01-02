// Distributed under the MIT License (See
// accompanying file "LICENSE" or the website
// http://www.opensource.org/licenses/mit-license.php)

#include "PipelineAccelerator.h"
#include "Assets/AssetHeap.h"
#include "ConsoleRig/AttachablePtr.h"
#include "PipelineAcceleratorInternal.h"
#include "PipelineCollection.h"
#include "DescriptorSetAccelerator.h"
#include "ShaderPatchInstantiationUtil.h"
#include "ShaderVariationSet.h"
#include "PipelineOperators.h"		// for CompiledPipelineLayoutAsset & DescriptorSetLayoutAndBinding
#include "DeformAccelerator.h"		// for UniformDeformerToRendererBinding
#include "PipelineLayoutDelegate.h"
#include "Drawables.h"				// for IDrawablesPool & protected destroy
#include "ResourceConstructionContext.h"
#include "CommonBindings.h"
#include "../FrameBufferDesc.h"
#include "../Format.h"
#include "../Assets/RawMaterial.h"
#include "../Assets/PredefinedPipelineLayout.h"
#include "../Assets/ScaffoldCmdStream.h"
#include "../../Assets/Continuation.h"
#include "../../Assets/Assets.h"
#include "../../Utility/MemoryUtils.h"
#include "../../Utility/StringFormat.h"
#include <sstream>
#include <iomanip>
#include <thread>

#define PA_SEPARATE_CONTINUATIONS 1		// Set to use a dedicated continuation executor for internal pipeline accelerator pool work. This can help by avoiding interfering with the continuation executor
#if defined(PA_SEPARATE_CONTINUATIONS)
	#include "../Assets/ContinuationExecutor.h"
	#include "thousandeyes/futures/then.h"
#endif

#if defined(_DEBUG)
	#define PA_ADDITIONAL_THREADING_CHECKS 1
#endif

using namespace Utility::Literals;

namespace RenderCore { namespace Techniques
{
	using InternalSequencerConfigId = uint64_t;
	class PipelineAcceleratorPool;

	class InternalSequencerConfig
	{
	public:
		InternalSequencerConfigId _cfgId = ~0ull;

		std::shared_ptr<ITechniqueDelegate> _delegate;
		std::shared_ptr<Assets::PredefinedPipelineLayout> _pipelineLayout;
		std::shared_ptr<ICompiledPipelineLayout> _compiledPipelineLayout;
		ParameterBox _sequencerSelectors;

		FrameBufferDesc _fbDesc;
		unsigned _subpassIdx = 0;
		uint64_t _fbRelevanceValue = 0;
		std::string _name;

		unsigned _frontFaceStencilRef = 0;
		unsigned _backFaceStencilRef = 0;

		#if defined(PA_ADDITIONAL_THREADING_CHECKS)
			PipelineAcceleratorPool* _ownerPool = nullptr;
		#endif
	};

	class SequencerConfig : public std::enable_shared_from_this<SequencerConfig>
	{
	public:
		// note -- we should only access this from the main thread / visibility barrier thread -- because there's not explicit threading checks
		InternalSequencerConfigId _internalConfigId = ~0ull;
		std::shared_ptr<InternalSequencerConfig> _internalConfig;
		std::shared_future<std::shared_ptr<ITechniqueDelegate>> _futureDelegate;
		std::shared_ptr<ITechniqueDelegate> _actualDelegate;
		ParameterBox _sequencerSelectors;
		FrameBufferDesc _fbDesc;
		unsigned _subpassIdx = 0;
		std::string _name;
		VisibilityMarkerId _visibilityMarker = ~VisibilityMarkerId(0);
		::Assets::Blob _actualizationLog;

		std::vector<std::pair<std::promise<VisibilityMarkerId>, std::weak_ptr<PipelineAccelerator>>> _pendingVisibilityMarkers;

		// _internalConfigId is read from outside of the lock, but other members should be protected by this lock
		// do not lock this mutex while already holding _constructionLock, because we sometimes take the locks in the other order
		mutable Threading::Mutex _lock;
	};

	#if defined(PA_ADDITIONAL_THREADING_CHECKS)
		void AssertPipelineUsageLock(const PipelineAcceleratorPool& pool);
	#endif

	class PipelineAccelerator : public std::enable_shared_from_this<PipelineAccelerator>
	{
	public:
		PipelineAccelerator(
			unsigned ownerPoolId,
			const std::shared_ptr<Assets::ShaderPatchCollection>& shaderPatches,
			const std::shared_ptr<RenderCore::Assets::PredefinedDescriptorSetLayout>& matDescSet,
			const ParameterBox& materialSelectors,
			IteratorRange<const InputElementDesc*> inputAssembly,
			Topology topology,
			const Assets::RenderStateSet& stateSet);
		PipelineAccelerator(
			unsigned ownerPoolId,
			const std::shared_ptr<Assets::ShaderPatchCollection>& shaderPatches,
			const std::shared_ptr<RenderCore::Assets::PredefinedDescriptorSetLayout>& matDescSet,
			const ParameterBox& materialSelectors,
			IteratorRange<const MiniInputElementDesc*> inputAssembly,
			Topology topology,
			const Assets::RenderStateSet& stateSet);
		~PipelineAccelerator();
	
		// "_completedPipelines" is protected by the _pipelineUsageLock lock in the pipeline accelerator pool
		using Pipeline = IPipelineAcceleratorPool::Pipeline;
		struct CompletedPipeline
		{
			volatile VisibilityMarkerId _visibilityMarker = ~VisibilityMarkerId(0);
			volatile VisibilityMarkerId _invalidVisibilityMarker = ~VisibilityMarkerId(0);
			Pipeline _pipeline; 
			::Assets::DependencyValidation _depVal;
			const ::Assets::DependencyValidation& GetDependencyValidation() const { return _depVal; }

			CompletedPipeline() = default;
			CompletedPipeline(CompletedPipeline&&) = default;
			CompletedPipeline& operator=(CompletedPipeline&&) = default;
		};
		std::vector<CompletedPipeline> _completedPipelines;

		// "_pendingPipelines" is protected by the _constructionLock in the pipeline accelerator pool
		using FuturePipeline = std::shared_future<Pipeline>;
		std::vector<std::pair<uint32_t, FuturePipeline>> _pendingPipelines;		// sequencer index -> FuturePipeline
		std::vector<bool> _hasCompletedPipelineConstructionLock;				// parallel to _completedPipelines, but protected by the _constructionLock, not the _pipelineUsageLock

		std::shared_future<Pipeline> BeginPrepareForSequencerStateAlreadyLocked(
			std::shared_ptr<InternalSequencerConfig> cfg,
			const ParameterBox& globalSelectors,
			const std::shared_ptr<PipelineCollection>& pipelineCollection, const std::shared_ptr<IPipelineLayoutDelegate>& layoutDelegate);

		void BeginPrepareForSequencerStateInternal(
			std::promise<IPipelineAcceleratorPool::Pipeline>&& resultPromise,
			std::shared_ptr<ShaderPatchInstantiationUtil> compiledPatchCollection,
			PipelineCollection& pipelineCollection, IPipelineLayoutDelegate& layoutDelegate,
			const ParameterBox& globalSelectors, std::shared_ptr<InternalSequencerConfig> cfg);

		bool HasCurrentOrFuturePipeline(const InternalSequencerConfig& cfg) const;

		static PipelineLayoutOptions PatchPipelineLayout(
			IPipelineLayoutDelegate& layoutDelegate, const InternalSequencerConfig& cfg,
			std::shared_ptr<Assets::PredefinedDescriptorSetLayout> materialDescSet);

		Pipeline* TryGetPipeline(InternalSequencerConfigId seqCfgId, VisibilityMarkerId visibilityMarker, bool& pendingFlag);
	
		std::shared_ptr<Assets::ShaderPatchCollection> _shaderPatches;
		std::shared_ptr<RenderCore::Assets::PredefinedDescriptorSetLayout> _matDescSet;
		ParameterBox _materialSelectors;
		ParameterBox _geoSelectors;
		std::vector<InputElementDesc> _inputAssembly;
		std::vector<MiniInputElementDesc> _miniInputAssembly;
		Topology _topology;
		Assets::RenderStateSet _stateSet;

		unsigned _ownerPoolId;
	};

	static std::vector<uint64_t> MakeIAAttributes(IteratorRange<const InputElementDesc*> inputAssembly, IteratorRange<const MiniInputElementDesc*> miniInputAssembly)
	{
		std::vector<uint64_t> result; 
		if (inputAssembly.size() > miniInputAssembly.size()) {
			result.reserve(inputAssembly.size());
			for (const auto& q:inputAssembly) result.push_back(Hash64(q._semanticName)+q._semanticIndex);
		} else {
			result.reserve(miniInputAssembly.size());
			for (const auto& q:miniInputAssembly) result.push_back(q._semanticHash);
		}
		return result;
	}

	void PipelineAccelerator::BeginPrepareForSequencerStateInternal(
		std::promise<IPipelineAcceleratorPool::Pipeline>&& resultPromise,
		std::shared_ptr<ShaderPatchInstantiationUtil> compiledPatchCollection,
		PipelineCollection& pipelineCollection, IPipelineLayoutDelegate& layoutDelegate,
		const ParameterBox& globalSelectors, std::shared_ptr<InternalSequencerConfig> cfg)
	{
		auto iaAttributes = MakeIAAttributes(_inputAssembly, _miniInputAssembly);
		auto pipelineDesc = cfg->_delegate->GetPipelineDesc(compiledPatchCollection, iaAttributes, _stateSet);
		if (!pipelineDesc) {
			IPipelineAcceleratorPool::Pipeline result;
			if (compiledPatchCollection) result._depVal = compiledPatchCollection->GetDependencyValidation();
			resultPromise.set_value(std::move(result));
			return;
		}

		std::promise<Techniques::GraphicsPipelineAndLayout> metalPipelinePromise;
		auto metalPipelineFuture = metalPipelinePromise.get_future();

		const ParameterBox* paramBoxes[] = {
			&cfg->_sequencerSelectors,
			&_geoSelectors,
			&_materialSelectors,
			&globalSelectors
		};
		VertexInputStates vis { _inputAssembly, _miniInputAssembly, _topology };
		assert(compiledPatchCollection);
		auto patchedLayout = PatchPipelineLayout(layoutDelegate, *cfg, compiledPatchCollection->GetInterface().GetMaterialDescriptorSetPtr());

		pipelineCollection.CreateGraphicsPipeline(
			std::move(metalPipelinePromise),
			std::move(patchedLayout), pipelineDesc,
			MakeIteratorRange(paramBoxes), 
			vis, FrameBufferTarget{&cfg->_fbDesc, cfg->_subpassIdx});

		std::weak_ptr<PipelineAccelerator> weakThis = shared_from_this();
		::Assets::WhenAll(std::move(metalPipelineFuture)).ThenConstructToPromise(
			std::move(resultPromise),
			[cfg=std::move(cfg), weakThis, dv=compiledPatchCollection->GetDependencyValidation(), dv2=layoutDelegate.GetDependencyValidation()](GraphicsPipelineAndLayout metalPipeline) {
				auto containingPipelineAccelerator = weakThis.lock();
				if (!containingPipelineAccelerator)
					Throw(std::runtime_error("Containing GraphicsPipeline builder has been destroyed"));

				IPipelineAcceleratorPool::Pipeline result;
				result._metalPipeline = std::move(metalPipeline._pipeline);
				::Assets::DependencyValidationMarker depVals[] { metalPipeline._depVal, dv, dv2 };
				result._depVal = ::Assets::GetDepValSys().MakeOrReuse(depVals);
				result._pipelineLayout = std::move(metalPipeline._layout);
				#if defined(_DEBUG)
					result._vsDescription = metalPipeline._debugInfo._vsDescription;
					result._psDescription = metalPipeline._debugInfo._psDescription;
					result._gsDescription = metalPipeline._debugInfo._gsDescription;
					result._msDescription = metalPipeline._debugInfo._msDescription;
				#endif
				return result;
			});
	}

	auto PipelineAccelerator::BeginPrepareForSequencerStateAlreadyLocked(
		std::shared_ptr<InternalSequencerConfig> cfg,
		const ParameterBox& globalSelectors,
		const std::shared_ptr<PipelineCollection>& pipelineCollection, const std::shared_ptr<IPipelineLayoutDelegate>& layoutDelegate) -> std::shared_future<Pipeline>
	{
		std::promise<Pipeline> pipelinePromise;
		std::shared_future<Pipeline> futurePipeline = pipelinePromise.get_future();
		ParameterBox copyGlobalSelectors = globalSelectors;
		auto weakThis = weak_from_this();
		auto patchCollectionFuture = layoutDelegate->CompileShaderPatchCollection(_shaderPatches, _matDescSet);
		unsigned sequencerIdx = unsigned(cfg->_cfgId);

		// Note there may be an issue here in that if the shader compile fails, the dep val for the s
		// final pipeline will only contain the dependencies for the shader. So if the root problem
		// is actually something about the configuration, we won't get the proper recompile functionality 
		std::shared_ptr<ShaderPatchInstantiationUtil> immediatePatchCollection; ::Assets::DependencyValidation patchCollectionDepVal; ::Assets::Blob patchCollectionLog;
		if (patchCollectionFuture->CheckStatusBkgrnd(immediatePatchCollection, patchCollectionDepVal, patchCollectionLog) == ::Assets::AssetState::Ready) {
			TRY {
				BeginPrepareForSequencerStateInternal(
					std::move(pipelinePromise),
					immediatePatchCollection, *pipelineCollection, *layoutDelegate, copyGlobalSelectors, std::move(cfg));
			} CATCH(...) {
				pipelinePromise.set_exception(std::current_exception());
			} CATCH_END
		} else {
			::Assets::WhenAll(patchCollectionFuture).ThenConstructToPromise(
				std::move(pipelinePromise),
				[pipelineCollection, layoutDelegate, copyGlobalSelectors, cfg=std::move(cfg), weakThis](
					auto&& resultPromise,
					std::shared_ptr<ShaderPatchInstantiationUtil> compiledPatchCollection) mutable {

					TRY {
						auto containingPipelineAccelerator = weakThis.lock();
						if (!containingPipelineAccelerator)
							Throw(std::runtime_error("Containing GraphicsPipeline builder has been destroyed"));
						containingPipelineAccelerator->BeginPrepareForSequencerStateInternal(
							std::move(resultPromise),
							compiledPatchCollection, *pipelineCollection, *layoutDelegate, copyGlobalSelectors, std::move(cfg));
					} CATCH(...) {
						resultPromise.set_exception(std::current_exception());
					} CATCH_END
				});
		}

		auto i = std::find_if(_pendingPipelines.begin(), _pendingPipelines.end(), [sequencerIdx](const auto& p) { return p.first == sequencerIdx; });
		if (i != _pendingPipelines.end()) {
			i->second = futurePipeline;
		} else 
			_pendingPipelines.emplace_back(sequencerIdx, futurePipeline);
		return futurePipeline;
	}

	bool PipelineAccelerator::HasCurrentOrFuturePipeline(const InternalSequencerConfig& cfg) const
	{
		#if defined(_DEBUG)
			unsigned poolId = unsigned(cfg._cfgId >> 32ull);
			if (poolId != _ownerPoolId)
				Throw(std::runtime_error("Mixing a pipeline accelerator from an incorrect pool"));
		#endif

		// we must have _constructionLock here, but we don't need _pipelineUsageLock

		// If we have something in _hasCompletedPipelineConstructionLock return true
		unsigned sequencerIdx = unsigned(cfg._cfgId);
		if (sequencerIdx < _hasCompletedPipelineConstructionLock.size() && _hasCompletedPipelineConstructionLock[sequencerIdx])
			return true;

		// If we have a pipeline currently in pending state, also return true
		auto i = std::find_if(_pendingPipelines.begin(), _pendingPipelines.end(), [sequencerIdx](const auto& p) { return p.first == sequencerIdx; });
		if (i != _pendingPipelines.end())
			return true;

		return false;
	}

	auto PipelineAccelerator::TryGetPipeline(InternalSequencerConfigId seqCfgId, VisibilityMarkerId visibilityMarker, bool& pendingFlag) -> Pipeline*
	{
		#if defined(_DEBUG)
			unsigned poolId = unsigned(seqCfgId >> 32ull);
			if (poolId != _ownerPoolId)
				Throw(std::runtime_error("Mixing a pipeline accelerator from an incorrect pool"));
		#endif

		#if defined(PA_ADDITIONAL_THREADING_CHECKS)
			// we can't make this test anymore because we only have the seqCfgId, we can't find our way back to the PipelineAcceleratorPool
			// AssertPipelineUsageLock(*this);
		#endif

		unsigned sequencerIdx = unsigned(seqCfgId);
		bool ready = sequencerIdx < _completedPipelines.size() && _completedPipelines[sequencerIdx]._visibilityMarker <= visibilityMarker;
		if (expect_evaluation(ready, true))
			return &_completedPipelines[sequencerIdx]._pipeline;

		bool invalid = sequencerIdx < _completedPipelines.size() && _completedPipelines[sequencerIdx]._invalidVisibilityMarker <= visibilityMarker;
		pendingFlag |= !invalid;		// if we're not yet marked invalid or ready, we're still pending
		return nullptr;
	}

	PipelineLayoutOptions PipelineAccelerator::PatchPipelineLayout(
		IPipelineLayoutDelegate& layoutDelegate, const InternalSequencerConfig& sequencerCfg,
		std::shared_ptr<Assets::PredefinedDescriptorSetLayout> materialDescSet)
	{
		if (!materialDescSet)
			return sequencerCfg._compiledPipelineLayout;

		PipelineLayoutOptions result;
		IPipelineLayoutDelegate::PatchInDescriptorSet patchIn[] {
			{ "Material", std::move(materialDescSet) }
		};
		auto patchedLayout = layoutDelegate.BuildPatchedLayout(*sequencerCfg._pipelineLayout, MakeIteratorRange(patchIn));

		auto hash = patchedLayout->CalculateHash();
		return { std::move(patchedLayout), hash, Concatenate(sequencerCfg._name, "-patched") };
	}

	PipelineAccelerator::PipelineAccelerator(
		unsigned ownerPoolId,
		const std::shared_ptr<Assets::ShaderPatchCollection>& shaderPatches,
		const std::shared_ptr<RenderCore::Assets::PredefinedDescriptorSetLayout>& matDescSet,
		const ParameterBox& materialSelectors,
		IteratorRange<const InputElementDesc*> inputAssembly,
		Topology topology,
		const Assets::RenderStateSet& stateSet)
	: _shaderPatches(shaderPatches)
	, _matDescSet(matDescSet)
	, _materialSelectors(materialSelectors)
	, _topology(topology)
	, _stateSet(stateSet)
	, _ownerPoolId(ownerPoolId)
	{
		_inputAssembly = {inputAssembly.begin(), inputAssembly.end()};
		std::vector<InputElementDesc> sortedIA = _inputAssembly;
		std::sort(
			sortedIA.begin(), sortedIA.end(),
			[](const InputElementDesc& lhs, const InputElementDesc& rhs) {
				if (lhs._semanticName < rhs._semanticName) return true;
				if (lhs._semanticName > rhs._semanticName) return false;
				return lhs._semanticIndex > rhs._semanticIndex;	// note -- reversing order
			});

		// Build up the geometry selectors. 
		for (auto i = sortedIA.begin(); i!=sortedIA.end(); ++i) {
			StringMeld<256> meld;
			meld << "GEO_HAS_" << i->_semanticName;
			if (i->_semanticIndex != 0)
				meld << i->_semanticIndex;
			_geoSelectors.SetParameter(meld.AsStringSection(), 1);
		}

		// If we have no IA elements at all, force on GEO_HAS_VERTEX_ID. Shaders will almost always
		// require it in this case, because there's no other way to distinguish one vertex from
		// the next.
		if (sortedIA.empty())
			_geoSelectors.SetParameter("GEO_HAS_VERTEX_ID", 1);
	}

	PipelineAccelerator::PipelineAccelerator(
		unsigned ownerPoolId,
		const std::shared_ptr<Assets::ShaderPatchCollection>& shaderPatches,
		const std::shared_ptr<RenderCore::Assets::PredefinedDescriptorSetLayout>& matDescSet,
		const ParameterBox& materialSelectors,
		IteratorRange<const MiniInputElementDesc*> miniInputAssembly,
		Topology topology,
		const Assets::RenderStateSet& stateSet)
	: _shaderPatches(shaderPatches)
	, _matDescSet(matDescSet)
	, _materialSelectors(materialSelectors)
	, _topology(topology)
	, _stateSet(stateSet)
	, _ownerPoolId(ownerPoolId)
	{
		_miniInputAssembly = {miniInputAssembly.begin(), miniInputAssembly.end()};
		std::vector<MiniInputElementDesc> sortedIA = _miniInputAssembly;
		std::sort(
			sortedIA.begin(), sortedIA.end(),
			[](const MiniInputElementDesc& lhs, const MiniInputElementDesc& rhs) {
				return lhs._semanticHash < rhs._semanticHash;
			});

		// Build up the geometry selectors. 
		for (auto i = sortedIA.begin(); i!=sortedIA.end(); ++i) {
			StringMeld<256> meld;
			auto basicSemantic = CommonSemantics::TryDehash(i->_semanticHash);
			if (basicSemantic.first) {
				meld << "GEO_HAS_" << basicSemantic.first;
				if (basicSemantic.second != 0)
					meld << basicSemantic.second;
				_geoSelectors.SetParameter(meld.AsStringSection(), 1);
			} else {
				// The MiniInputElementDesc is not all-knowing, unfortunately. We can only dehash the
				// "common" semantics
				meld << "GEO_HAS_" << std::hex << i->_semanticHash;
				_geoSelectors.SetParameter(meld.AsStringSection(), 1);
			}
		}

		// If we have no IA elements at all, force on GEO_HAS_VERTEX_ID. Shaders will almost always
		// require it in this case, because there's no other way to distinguish one vertex from
		// the next.
		if (sortedIA.empty())
			_geoSelectors.SetParameter("GEO_HAS_VERTEX_ID", 1);
	}

	PipelineAccelerator::~PipelineAccelerator()
	{}

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
		//		D E S C R I P T O R S E T
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

	class DescriptorSetAccelerator
	{
	public:
		volatile VisibilityMarkerId _visibilityMarker = ~VisibilityMarkerId(0);
		volatile VisibilityMarkerId _invalidVisibilityMarker = ~VisibilityMarkerId(0);
		ActualizedDescriptorSet _completed;

		std::shared_future<std::vector<ActualizedDescriptorSet>> _pending;
		::Assets::DependencyValidation _depVal;		// filled in after _pending has completed
		DescriptorSetBindingInfo _bindingInfo;

		#if defined(PA_ADDITIONAL_THREADING_CHECKS)
			PipelineAcceleratorPool* _ownerPool = nullptr;
		#endif
		uint64_t _constructionContextGuid = 0;
		std::string _name;
	};

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
		//		P   O   O   L
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

	class PipelineAcceleratorPool : public IPipelineAcceleratorPool, public std::enable_shared_from_this<PipelineAcceleratorPool>
	{
	public:
		std::shared_ptr<PipelineAccelerator> CreatePipelineAccelerator(
			const std::shared_ptr<Assets::ShaderPatchCollection>& shaderPatches,
			const std::shared_ptr<RenderCore::Assets::PredefinedDescriptorSetLayout>& matDescSet,
			const ParameterBox& materialSelectors,
			IteratorRange<const InputElementDesc*> inputAssembly,
			Topology topology,
			const Assets::RenderStateSet& stateSet) override;

		std::shared_ptr<PipelineAccelerator> CreatePipelineAccelerator(
			const std::shared_ptr<Assets::ShaderPatchCollection>& shaderPatches,
			const std::shared_ptr<RenderCore::Assets::PredefinedDescriptorSetLayout>& matDescSet,
			const ParameterBox& materialSelectors,
			IteratorRange<const MiniInputElementDesc*> inputAssembly,
			Topology topology,
			const Assets::RenderStateSet& stateSet) override;

		std::shared_ptr<DescriptorSetAccelerator> CreateDescriptorSetAccelerator(
			const std::shared_ptr<ResourceConstructionContext>& constructionContext,
			const std::shared_ptr<Assets::ShaderPatchCollection>& shaderPatches,
			const std::shared_ptr<RenderCore::Assets::PredefinedDescriptorSetLayout>& matDescSet,
			IteratorRange<Assets::ScaffoldCmdIterator> materialMachine,
			std::shared_ptr<void> memoryHolder,
			std::string&& name,
			const std::shared_ptr<DeformerToDescriptorSetBinding>& deformBinding) override;

		std::shared_ptr<SequencerConfig> CreateSequencerConfig(const std::string& name, const ParameterBox& sequencerSelectors) override;
		void SetTechniqueDelegate(SequencerConfig&, std::shared_ptr<ITechniqueDelegate>) override;
		void SetTechniqueDelegate(SequencerConfig&, std::shared_future<std::shared_ptr<ITechniqueDelegate>>) override;
		void SetFrameBufferDesc(SequencerConfig&, const FrameBufferDesc& fbDesc, unsigned subpassIndex) override;

		std::future<VisibilityMarkerId> GetPipelineMarker(PipelineAccelerator& pipelineAccelerator, const SequencerConfig& sequencerConfig) const override;
		std::future<std::pair<VisibilityMarkerId, BufferUploads::CommandListID>> GetDescriptorSetMarker(DescriptorSetAccelerator& accelerator) const override;

		void			SetGlobalSelector(StringSection<> name, IteratorRange<const void*> data, const ImpliedTyping::TypeDesc& type) override;
		T1(Type) void   SetGlobalSelector(StringSection<> name, Type value);
		void			RemoveGlobalSelector(StringSection<> name) override;

		VisibilityMarkerId VisibilityBarrier(VisibilityMarkerId expectedVisibility) override;

		void 			LockForReading() const override;
		void 			UnlockForReading() const override;

		Records LogRecords() const override;

		const std::shared_ptr<IDevice>& GetDevice() const override;

		PipelineAcceleratorPool(
			std::shared_ptr<IDevice> device,
			std::shared_ptr<IDrawablesPool> drawablesPool,
			std::shared_ptr<PipelineCollection> pipelineCollection,
			std::shared_ptr<IPipelineLayoutDelegate> patchCollectionPool,
			PipelineAcceleratorPoolFlags::BitField flags);
		~PipelineAcceleratorPool();
		PipelineAcceleratorPool(const PipelineAcceleratorPool&) = delete;
		PipelineAcceleratorPool& operator=(const PipelineAcceleratorPool&) = delete;

	protected:
		//
		// Two main locks:
		//		1. _constructionLock
		//		2. _pipelineUsageLock
		//
		// _constructionLock is used for all construction operations; CreatePipelineAccelerator, ReuseOrCreateSequencerConfig, etc
		// _pipelineUsageLock is used for actually retrieving the pipeline/descriptor set with TryGetPipeline, etc
		// Construction operations can happen in parallel with pipeline usage operations, so different kinds of clients won't
		// interfere with each other. 
		//
		// We do take both locks frequently in VisibilityBarrier, however for other operations we should prefer to take
		// only one
		//
		mutable Threading::Mutex _constructionLock;
		mutable std::shared_mutex _pipelineUsageLock;
		ParameterBox _globalSelectors;
		std::vector<std::pair<uint64_t, std::weak_ptr<InternalSequencerConfig>>> _sequencerConfigs;
		std::vector<std::pair<uint64_t, std::weak_ptr<PipelineAccelerator>>> _pipelineAccelerators;
		std::vector<std::pair<uint64_t, std::weak_ptr<DescriptorSetAccelerator>>> _descriptorSetAccelerators;

		InternalSequencerConfig MakeInternalSequencerConfig(
			/*out*/ uint64_t& hash,
			std::shared_ptr<ITechniqueDelegate> delegate,
			const ParameterBox& sequencerSelectors,
			const FrameBufferDesc& fbDesc,
			unsigned subpassIndex);

		std::shared_ptr<InternalSequencerConfig> ReuseOrCreateSequencerConfigAlreadyLocked(
			const std::string& name,
			std::shared_ptr<ITechniqueDelegate> delegate,
			const ParameterBox& sequencerSelectors,
			const FrameBufferDesc& fbDesc,
			unsigned subpassIndex = 0);

		void ReassignInternalSequencerConfig(SequencerConfig& cfg);

		void RebuildAllPipelinesAlreadyLocked(unsigned poolGuid);
		void RebuildAllPipelinesAlreadyLocked(unsigned poolGuid, PipelineAccelerator& pipeline, uint64_t pipelineHash);

		void GetPipelineMarkerInternal(std::promise<VisibilityMarkerId>&&, PipelineAccelerator& pipelineAccelerator, InternalSequencerConfigId sequencerConfigId) const;

		std::shared_ptr<SamplerPool> _samplerPool;
		std::shared_ptr<PipelineCollection> _pipelineCollection;
		std::shared_ptr<IDrawablesPool> _drawablesPool;
		std::shared_ptr<IPipelineLayoutDelegate> _layoutDelegate;
		PipelineAcceleratorPoolFlags::BitField _flags;

		struct FuturesToCheckHelper
		{
			std::atomic<VisibilityMarkerId> _lastPublishedVisibilityMarker;
			Threading::Mutex _lock;
			std::vector<std::pair<uint64_t, InternalSequencerConfigId>> _pipelineFuturesToCheck;
			std::vector<uint64_t> _descSetFuturesToCheck;
		};
		std::shared_ptr<FuturesToCheckHelper> _futuresToCheckHelper;

		std::vector<bool> _lastFrameSequencerConfigExpired;
		unsigned _lastSequencerCfgHotReloadCheck = 0;
		unsigned _lastPipelineAcceleratorHotReloadCheck = 0;

		struct NewlyQueued
		{
			std::shared_future<PipelineAccelerator::Pipeline> _future; uint64_t _acceleratorHash; InternalSequencerConfigId _cfgId; 
			NewlyQueued() = default;
			NewlyQueued(std::shared_future<PipelineAccelerator::Pipeline> future, uint64_t acceleratorHash, InternalSequencerConfigId cfgId) : _future(std::move(future)), _acceleratorHash(acceleratorHash), _cfgId(cfgId) {}
		};
		void SetupNewlyQueuedAlreadyLocked(IteratorRange<const NewlyQueued*>);

		#if defined(PA_SEPARATE_CONTINUATIONS)
			std::shared_ptr<thousandeyes::futures::Executor> _continuationExecutor;
		#endif
	};

	#if defined(PA_ADDITIONAL_THREADING_CHECKS)
		static std::vector<const PipelineAcceleratorPool*>* CreatePoolsLockedForThread()
		{
			struct PADebugHelper
			{
				using ResultType = std::vector<const PipelineAcceleratorPool*>;
				std::vector<std::pair<std::thread::id, std::unique_ptr<ResultType>>> _recordedResults;
				Threading::Mutex _lock;
			};
			
			static ConsoleRig::AttachablePtr<PADebugHelper> helper;
			if (!helper) helper = std::make_shared<PADebugHelper>();		// not perfectly thread safe
			ScopedLock(helper->_lock);
			auto id = std::this_thread::get_id();
			auto i = std::find_if(helper->_recordedResults.begin(), helper->_recordedResults.end(), [id](const auto& q) { return q.first == id; });
			if (i != helper->_recordedResults.end())
				return i->second.get();
			helper->_recordedResults.emplace_back(id, std::make_unique<PADebugHelper::ResultType>());
			return helper->_recordedResults.back().second.get();
		}
		static thread_local std::vector<const PipelineAcceleratorPool*>* s_poolsLockedForThread = nullptr;
	#endif

	void PipelineAcceleratorPool::LockForReading() const
	{
		_pipelineUsageLock.lock_shared();
		#if defined(PA_ADDITIONAL_THREADING_CHECKS)
			if (!s_poolsLockedForThread) s_poolsLockedForThread = CreatePoolsLockedForThread();
			assert(std::find(s_poolsLockedForThread->begin(), s_poolsLockedForThread->end(), this) == s_poolsLockedForThread->end());
			s_poolsLockedForThread->push_back(this);
		#endif
	}

	void PipelineAcceleratorPool::UnlockForReading() const
	{
		#if defined(PA_ADDITIONAL_THREADING_CHECKS)
			if (!s_poolsLockedForThread) s_poolsLockedForThread = CreatePoolsLockedForThread();
			auto i = std::find(s_poolsLockedForThread->begin(), s_poolsLockedForThread->end(), this);
			assert(i != s_poolsLockedForThread->end());
			s_poolsLockedForThread->erase(i);
		#endif
		_pipelineUsageLock.unlock_shared();	
	}

	#if defined(PA_ADDITIONAL_THREADING_CHECKS)
		void AssertPipelineUsageLock(const PipelineAcceleratorPool& pool)
		{
			if (!s_poolsLockedForThread) s_poolsLockedForThread = CreatePoolsLockedForThread();
			assert(std::find(s_poolsLockedForThread->begin(), s_poolsLockedForThread->end(), &pool) != s_poolsLockedForThread->end());
		}
	#endif

	template<typename ContinuationFn, typename PromisedType, typename... FutureTypes>
		static std::unique_ptr<::Assets::Internal::FlexTimedWaitableWithContinuation<ContinuationFn, PromisedType, std::decay_t<FutureTypes>...>> MakeTimedWaitable(
			std::promise<PromisedType>&& p,
			ContinuationFn&& continuation,
			FutureTypes... futures)
	{
		return std::make_unique<::Assets::Internal::FlexTimedWaitableWithContinuation<ContinuationFn, PromisedType, std::decay_t<FutureTypes>...>>(
			std::chrono::hours(1), std::tuple<std::decay_t<FutureTypes>...>{std::forward<FutureTypes>(futures)...}, std::move(continuation), std::move(p));
	}

	template<typename ContinuationFn, typename... FutureTypes>
		static std::unique_ptr<::Assets::Internal::FlexTimedWaitableJustContinuation<ContinuationFn, std::decay_t<FutureTypes>...>> MakeTimedWaitableJustContinuation(
			ContinuationFn&& continuation,
			FutureTypes... futures)
	{
		return std::make_unique<::Assets::Internal::FlexTimedWaitableJustContinuation<ContinuationFn, std::decay_t<FutureTypes>...>>(
			std::chrono::hours(1), std::tuple<std::decay_t<FutureTypes>...>{std::forward<FutureTypes>(futures)...}, std::move(continuation));
	}

	std::future<VisibilityMarkerId> PipelineAcceleratorPool::GetPipelineMarker(PipelineAccelerator& pipelineAccelerator, const SequencerConfig& cfg) const
	{
		std::promise<VisibilityMarkerId> promise;
		auto future = promise.get_future();

		auto sequencerConfigId = cfg._internalConfigId;
		if (sequencerConfigId == ~0ull) {
			ScopedLock(cfg._lock);
			const_cast<SequencerConfig&>(cfg)._pendingVisibilityMarkers.emplace_back(std::move(promise), pipelineAccelerator.weak_from_this());
		} else
			GetPipelineMarkerInternal(std::move(promise), pipelineAccelerator, sequencerConfigId);
		return future;
	}

	void PipelineAcceleratorPool::GetPipelineMarkerInternal(std::promise<VisibilityMarkerId>&& promise, PipelineAccelerator& pipelineAccelerator, InternalSequencerConfigId sequencerConfigId) const
	{
		// We must lock both "_constructionLock" & "_pipelineUsageLock" for this -- so it's less advisable to call this often
		// TryGetPipeline doesn't take a lock and is more efficient to call frequently
		// This will also return nullptr if the pipeline has already been completed and is accessible via TryGetPipeline
		// See notes in VisibilityBarrier for lock ordering
		ScopedLock(_pipelineUsageLock);		// (exclusive lock here)
		ScopedLock(_constructionLock);

		#if defined(PA_ADDITIONAL_THREADING_CHECKS)
			if (!s_poolsLockedForThread) s_poolsLockedForThread = CreatePoolsLockedForThread();
			assert(std::find(s_poolsLockedForThread->begin(), s_poolsLockedForThread->end(), this) == s_poolsLockedForThread->end());
			s_poolsLockedForThread->push_back(this);
			auto cleanup = AutoCleanup(
				[this]() {
					auto i = std::find(s_poolsLockedForThread->begin(), s_poolsLockedForThread->end(), this);
					assert(i != s_poolsLockedForThread->end());
					s_poolsLockedForThread->erase(i);
				});
		#endif

		#if defined(_DEBUG)
			unsigned poolId = unsigned(sequencerConfigId >> 32ull);
			if (poolId != _guid || pipelineAccelerator._ownerPoolId != _guid)
				Throw(std::runtime_error("Mixing a pipeline accelerator from an incorrect pool"));
		#endif

		auto pending = std::find_if(
			pipelineAccelerator._pendingPipelines.begin(), pipelineAccelerator._pendingPipelines.end(),
			[seqIndex=uint32_t(sequencerConfigId)](const auto& p) { return p.first == seqIndex; });
		if (pending != pipelineAccelerator._pendingPipelines.end()) {
			#if !defined(PA_SEPARATE_CONTINUATIONS)
				::Assets::WhenAll(pending->second).ThenConstructToPromise(
					std::move(promise),
					[helper=_futuresToCheckHelper](const auto&) {
						// the visibility marker should always be the next one
						return helper->_lastPublishedVisibilityMarker.load()+1;
					});
			#else
				_continuationExecutor->watch(
					MakeTimedWaitable(
						std::move(promise),
						[helper=_futuresToCheckHelper](auto&& promise, auto&&) {
							// the visibility marker should always be the next one
							promise.set_value(helper->_lastPublishedVisibilityMarker.load()+1);
						},
						pending->second));
			#endif
			return;
		}

		#if defined(PA_ADDITIONAL_THREADING_CHECKS)
			AssertPipelineUsageLock(*this);
		#endif
		
		auto seqIndex = unsigned(sequencerConfigId);
		if (seqIndex >= pipelineAccelerator._completedPipelines.size()) {
			promise.set_exception(std::make_exception_ptr(std::runtime_error("Bad seqIndex in pipeline accelerator pool")));
			return;
		}

		auto& completed = pipelineAccelerator._completedPipelines[seqIndex];
		promise.set_value((VisibilityMarkerId)std::min(completed._visibilityMarker, completed._invalidVisibilityMarker)); // includes invalid, & not pending case
	}

	std::future<std::pair<VisibilityMarkerId, BufferUploads::CommandListID>> PipelineAcceleratorPool::GetDescriptorSetMarker(DescriptorSetAccelerator& accelerator) const
	{
		ScopedLock(_constructionLock);

		if (accelerator._pending.valid()) {
			std::promise<std::pair<VisibilityMarkerId, BufferUploads::CommandListID>> newPromise;
			auto result = newPromise.get_future();
			#if !defined(PA_SEPARATE_CONTINUATIONS)
				::Assets::WhenAll(accelerator._pending).ThenConstructToPromise(
					std::move(newPromise),
					[helper=_futuresToCheckHelper](const auto& descSetActualQ) {
						// the visibility marker should always be the next one
						auto& descSetActual = *descSetActualQ.begin();
						assert(descSetActual._completionCommandList != ~0u);		// use zero when not required
						return std::make_pair(helper->_lastPublishedVisibilityMarker.load()+1, descSetActual._completionCommandList);
					});
			#else
				_continuationExecutor->watch(
					MakeTimedWaitable(
						std::move(newPromise),
						[helper=_futuresToCheckHelper](auto&& promise, auto&& descSetActualQ) {
								// the visibility marker should always be the next one
							TRY {
								auto& descSetActual = *std::get<0>(descSetActualQ).get().begin();
								assert(descSetActual._completionCommandList != ~0u);		// use zero when not required
								promise.set_value(std::make_pair(helper->_lastPublishedVisibilityMarker.load()+1, descSetActual._completionCommandList));
							} CATCH(...) {
								promise.set_exception(std::current_exception());
							} CATCH_END
						},
						accelerator._pending));
			#endif
			return result;
		}

		std::promise<std::pair<VisibilityMarkerId, BufferUploads::CommandListID>> immediatePromise;
		assert(accelerator._completed._completionCommandList != ~0u);		// use zero when not required
		immediatePromise.set_value(std::make_pair((VisibilityMarkerId)std::min(accelerator._visibilityMarker, accelerator._invalidVisibilityMarker), accelerator._completed._completionCommandList));
		return immediatePromise.get_future();
	}

	const IPipelineAcceleratorPool::Pipeline* TryGetPipeline(
		PipelineAccelerator& pipelineAccelerator,
		const SequencerConfig& sequencerConfig,
		VisibilityMarkerId visibilityMarker,
		bool& pendingFlag)
	{
		auto seqCfg = sequencerConfig._internalConfigId;
		if (seqCfg == ~0ull) return nullptr;
		#if defined(PA_ADDITIONAL_THREADING_CHECKS)
			// we can't make this test anymore because we only have the seqCfgId, we can't find our way back to the PipelineAcceleratorPool
			// assert(sequencerConfig._ownerPool);
			// AssertPipelineUsageLock(*sequencerConfig._ownerPool);
		#endif
		#if defined(_DEBUG)
			unsigned poolId = unsigned(seqCfg >> 32ull);
			if (poolId != pipelineAccelerator._ownerPoolId)
				Throw(std::runtime_error("Mixing a pipeline accelerator from an incorrect pool"));
		#endif
		
		return pipelineAccelerator.TryGetPipeline(seqCfg, visibilityMarker, pendingFlag);
	}

	const ActualizedDescriptorSet* TryGetDescriptorSet(DescriptorSetAccelerator& accelerator, VisibilityMarkerId visibilityMarker, bool& pendingFlag)
	{
		#if defined(PA_ADDITIONAL_THREADING_CHECKS)
			assert(accelerator._ownerPool);
			AssertPipelineUsageLock(*accelerator._ownerPool);
		#endif
		if (expect_evaluation(accelerator._visibilityMarker <= visibilityMarker, true))
			return &accelerator._completed;

		bool invalid = accelerator._invalidVisibilityMarker <= visibilityMarker;
		pendingFlag |= !invalid;
		return nullptr;
	}

#if 0
	bool IsInvalid_UnreliableTest(DescriptorSetAccelerator& accelerator, VisibilityMarkerId visibilityMarker)
	{
		// This is not ideal because we're just checking a pool in "accelerator". There are potential issues with
		// cache flushes and other things. It's fine if we're not triggering essential behaviour from the result
		// (eg, scheduling a screen refresh after TryGetDescriptorSet() returns nullptr) but the return valid should
		// be considered unreliable
		#if defined(PA_ADDITIONAL_THREADING_CHECKS)
			assert(accelerator._ownerPool);
			AssertPipelineUsageLock(*accelerator._ownerPool);
		#endif
		if (accelerator._visibilityMarker <= visibilityMarker) return false;
		return accelerator._invalidUnreliable;
	}
#endif

	::Assets::DependencyValidation TryGetDependencyValidation(DescriptorSetAccelerator& accelerator)
	{
		// only valid after the actualized descriptor set has completed
		return accelerator._depVal;
	}

	ICompiledPipelineLayout* TryGetCompiledPipelineLayout(const SequencerConfig& sequencerConfig, VisibilityMarkerId visibilityMarker)
	{
		ScopedLock(sequencerConfig._lock);
		if (!sequencerConfig._internalConfig)
			return nullptr;

		#if defined(PA_ADDITIONAL_THREADING_CHECKS)
			assert(sequencerConfig._internalConfig->_ownerPool);
		#endif
		return sequencerConfig._internalConfig->_compiledPipelineLayout.get();
	}

	std::pair<unsigned, unsigned> GetStencilRefValues(const SequencerConfig& sequencerConfig)
	{
		ScopedLock(sequencerConfig._lock);
		if (!sequencerConfig._internalConfig)
			return { ~0u, ~0u };
		return { sequencerConfig._internalConfig->_frontFaceStencilRef, sequencerConfig._internalConfig->_backFaceStencilRef };
	}

	InternalSequencerConfig PipelineAcceleratorPool::MakeInternalSequencerConfig(
		/*out*/ uint64_t& hash,
		std::shared_ptr<ITechniqueDelegate> delegate,
		const ParameterBox& sequencerSelectors,
		const FrameBufferDesc& fbDesc,
		unsigned subpassIndex)
	{
		// Search for an identical sequencer config already registered, and return it
		// if it's here already. Other create it and return the result
		assert(!fbDesc.GetSubpasses().empty());

		InternalSequencerConfig cfg;
		cfg._delegate = std::move(delegate);
		cfg._sequencerSelectors = sequencerSelectors;

		cfg._fbDesc = fbDesc;
		cfg._subpassIdx = subpassIndex;

		// In Vulkan, the "subpass index" value (and subpass count of the containing pipeline layout) is
		// important when building a pipeline. That if there are 2 render passes that contain identical 
		// subpasses, just at different subpass indices, then we can't use the same pipelines in both
		// those subpasses (ie, pipelines created for one aren't compatible with the other)
		//
		// However, we can get away with this on other APIs... When we can, we can use this trick to
		// take advantage of it
		const bool apiSupportsSeparatingSubpasses = false;
		if ((subpassIndex != 0 || fbDesc.GetSubpasses().size() > 1) && apiSupportsSeparatingSubpasses) {
			cfg._fbDesc = SeparateSingleSubpass(fbDesc, subpassIndex);
			cfg._subpassIdx = 0;
		}

		cfg._fbRelevanceValue = Metal::GraphicsPipelineBuilder::CalculateFrameBufferRelevance(cfg._fbDesc, cfg._subpassIdx);

		cfg._frontFaceStencilRef = sequencerSelectors.GetParameter<unsigned>("FRONT_STENCIL_REF"_h, cfg._frontFaceStencilRef);
		cfg._backFaceStencilRef = sequencerSelectors.GetParameter<unsigned>("BACK_STENCIL_REF"_h, cfg._backFaceStencilRef);

		hash = HashCombine(sequencerSelectors.GetHash(), sequencerSelectors.GetParameterNamesHash());
		hash = HashCombine(cfg._fbRelevanceValue, hash);

		// We must take into account the delegate itself; it must impact the hash
		// without requiring every technique delegate to implement some kind of way of generating
		// a unique hash, we just have to relying on a unique counter in the delegate object
		hash = HashCombine(cfg._delegate->GetGUID(), hash);

		return cfg;
	}

	std::shared_ptr<PipelineAccelerator> PipelineAcceleratorPool::CreatePipelineAccelerator(
		const std::shared_ptr<Assets::ShaderPatchCollection>& shaderPatches,
		const std::shared_ptr<RenderCore::Assets::PredefinedDescriptorSetLayout>& matDescSet,
		const ParameterBox& materialSelectors,
		IteratorRange<const InputElementDesc*> inputAssembly,
		Topology topology,
		const Assets::RenderStateSet& stateSet)
	{
		ScopedLock(_constructionLock);

		uint64_t hash = HashCombine(materialSelectors.GetHash(), materialSelectors.GetParameterNamesHash());
		hash = HashInputAssembly(inputAssembly, hash);
		hash = HashCombine((unsigned)topology, hash);
		hash = HashCombine(stateSet.GetHash(), hash);
		if (shaderPatches)
			hash = HashCombine(shaderPatches->GetHash(), hash);
		if (matDescSet)
			hash = matDescSet->CalculateHash(hash);

		// If it already exists in the cache, just return it now
		auto i = LowerBound(_pipelineAccelerators, hash);
		if (i != _pipelineAccelerators.end() && i->first == hash) {
			auto l = i->second.lock();
			if (l)
				return l;
		}

		std::shared_ptr<PipelineAccelerator> newAccelerator;
		if (_drawablesPool) {
			newAccelerator = _drawablesPool->MakeProtectedPtr<PipelineAccelerator>(
				_guid,
				shaderPatches, matDescSet, materialSelectors,
				inputAssembly, topology,
				stateSet);
		} else {
			newAccelerator = std::make_shared<PipelineAccelerator>(
				_guid,
				shaderPatches, matDescSet, materialSelectors,
				inputAssembly, topology,
				stateSet);
		}

		if (i != _pipelineAccelerators.end() && i->first == hash) {
			i->second = newAccelerator;		// (we replaced one that expired)
		} else {
			_pipelineAccelerators.insert(i, std::make_pair(hash, newAccelerator));
		}

		RebuildAllPipelinesAlreadyLocked(_guid, *newAccelerator, hash);

		return newAccelerator;
	}

	std::shared_ptr<PipelineAccelerator> PipelineAcceleratorPool::CreatePipelineAccelerator(
		const std::shared_ptr<Assets::ShaderPatchCollection>& shaderPatches,
		const std::shared_ptr<RenderCore::Assets::PredefinedDescriptorSetLayout>& matDescSet,
		const ParameterBox& materialSelectors,
		IteratorRange<const MiniInputElementDesc*> inputAssembly,
		Topology topology,
		const Assets::RenderStateSet& stateSet)
	{
		ScopedLock(_constructionLock);

		uint64_t hash = HashCombine(materialSelectors.GetHash(), materialSelectors.GetParameterNamesHash());
		hash = HashInputAssembly(inputAssembly, hash);
		hash = HashCombine((unsigned)topology, hash);
		hash = HashCombine(stateSet.GetHash(), hash);
		if (shaderPatches)
			hash = HashCombine(shaderPatches->GetHash(), hash);
		if (matDescSet)
			hash = matDescSet->CalculateHash(hash);

		// If it already exists in the cache, just return it now
		auto i = LowerBound(_pipelineAccelerators, hash);
		if (i != _pipelineAccelerators.end() && i->first == hash) {
			auto l = i->second.lock();
			if (l)
				return l;
		}

		std::shared_ptr<PipelineAccelerator> newAccelerator;
		if (_drawablesPool) {
			newAccelerator = _drawablesPool->MakeProtectedPtr<PipelineAccelerator>(
				_guid,
				shaderPatches, matDescSet, materialSelectors,
				inputAssembly, topology,
				stateSet);
		} else {
			newAccelerator = std::make_shared<PipelineAccelerator>(
				_guid,
				shaderPatches, matDescSet, materialSelectors,
				inputAssembly, topology,
				stateSet);
		}

		if (i != _pipelineAccelerators.end() && i->first == hash) {
			i->second = newAccelerator;		// (we replaced one that expired)
		} else {
			_pipelineAccelerators.insert(i, std::make_pair(hash, newAccelerator));
		}

		RebuildAllPipelinesAlreadyLocked(_guid, *newAccelerator, hash);

		return newAccelerator;
	}

	std::shared_ptr<DescriptorSetAccelerator> PipelineAcceleratorPool::CreateDescriptorSetAccelerator(
		const std::shared_ptr<ResourceConstructionContext>& constructionContext,
		const std::shared_ptr<Assets::ShaderPatchCollection>& shaderPatches,
		const std::shared_ptr<RenderCore::Assets::PredefinedDescriptorSetLayout>& matDescSet,
		IteratorRange<Assets::ScaffoldCmdIterator> materialMachine,
		std::shared_ptr<void> memoryHolder,
		std::string&& name,
		const std::shared_ptr<DeformerToDescriptorSetBinding>& deformBinding)
	{
		auto constructionContextGuid = constructionContext ? constructionContext->GetGUID() : 0;
		std::shared_ptr<DescriptorSetAccelerator> result;
		std::promise<std::vector<ActualizedDescriptorSet>> promise;
		{
			ScopedLock(_constructionLock);

			uint64_t hash = HashMaterialMachine(materialMachine);
			if (shaderPatches)
				hash = HashCombine(shaderPatches->GetHash(), hash);
			if (deformBinding)
				hash = HashCombine(deformBinding->GetHash(), hash);
			if (matDescSet)
				hash = matDescSet->CalculateHash(hash);

			// If it already exists in the cache, just return it now
			auto cachei = LowerBound(_descriptorSetAccelerators, hash);
			if (cachei != _descriptorSetAccelerators.end() && cachei->first == hash)
				if (auto l = cachei->second.lock()) {
					if (l->_constructionContextGuid != constructionContextGuid)
						Throw(std::runtime_error("Identical DescriptorSetAccelerator initialized for 2 different ConstructionContexts. This is unsafe, because either context could cancel the load"));
					// It's a little confusing when two identical descriptor set accelerators have the same name -- the actual descriptor set will be named after the
					// first request. But since this situation can easily happen, there isn't a particularly great way to handle it
					if (l->_depVal.GetValidationIndex() == 0)
						return l;
				}

			if (_drawablesPool) {
				result = _drawablesPool->MakeProtectedPtr<DescriptorSetAccelerator>();
			} else
				result = std::make_shared<DescriptorSetAccelerator>();

			result->_pending = promise.get_future();
			if (cachei != _descriptorSetAccelerators.end() && cachei->first == hash) {
				cachei->second = result;		// (we replaced one that expired)
			} else {
				_descriptorSetAccelerators.insert(cachei, std::make_pair(hash, result));
			}

			result->_constructionContextGuid = constructionContextGuid;
			result->_name = name;
			#if defined(PA_ADDITIONAL_THREADING_CHECKS)
				result->_ownerPool = this;
			#endif

			#if !defined(PA_SEPARATE_CONTINUATIONS)
				::Assets::WhenAll(result->_pending).Then(
					[helper=_futuresToCheckHelper, hash](const auto&) {
						ScopedLock(helper->_lock);
						helper->_descSetFuturesToCheck.emplace_back(hash);
					});
			#else
				_continuationExecutor->watch(
					MakeTimedWaitableJustContinuation(
						[helper=_futuresToCheckHelper, hash](auto&&) {
							ScopedLock(helper->_lock);
							helper->_descSetFuturesToCheck.emplace_back(hash);
						},
						result->_pending));
			#endif
		}

		// We don't need to have "_constructionLock" after we've added the Marker to _descriptorSetAccelerators, so let's do the
		// rest outside of the lock

		bool generateBindingInfo = !!(_flags & PipelineAcceleratorPoolFlags::RecordDescriptorSetBindingInfo);
		auto patchCollectionFuture = _layoutDelegate->CompileShaderPatchCollection(shaderPatches, matDescSet);

		// Most of the time, it will be ready immediately, and we can avoid some of the overhead of the
		// future continuation functions
		std::shared_ptr<ShaderPatchInstantiationUtil> patchCollection; ::Assets::DependencyValidation patchCollectionDepVal; ::Assets::Blob patchCollectionLog;
		if (patchCollectionFuture->CheckStatusBkgrnd(patchCollection, patchCollectionDepVal, patchCollectionLog) == ::Assets::AssetState::Ready) {
			if (!patchCollection->GetInterface().GetMaterialDescriptorSet().IsEmpty()) {
				ConstructDescriptorSetHelper helper{_device, _samplerPool.get(), PipelineType::Graphics, generateBindingInfo};
				helper.Construct(
					constructionContext.get(),
					patchCollection->GetInterface().GetMaterialDescriptorSet(),
					materialMachine, deformBinding.get(), std::move(name));
				helper.CompleteToPromise(std::move(promise));
			} else
				promise.set_value({});	// we're assuming that the material desc set will be patched out of the pipeline layout; meaning it will never be queried
		} else {
			std::weak_ptr<IDevice> weakDevice = _device;
			::Assets::WhenAll(patchCollectionFuture).ThenConstructToPromise(
				std::move(promise),
				[materialMachine, memoryHolder, weakDevice, generateBindingInfo, samplerPool=std::weak_ptr<SamplerPool>(_samplerPool), deformBinding, result, constructionContext, name=std::move(name)](
					std::promise<std::vector<ActualizedDescriptorSet>>&& promise,
					std::shared_ptr<ShaderPatchInstantiationUtil> patchCollection) mutable {

					auto d = weakDevice.lock();
					if (!d)
						Throw(std::runtime_error("Device has been destroyed"));
					
					if (!patchCollection->GetInterface().GetMaterialDescriptorSet().IsEmpty()) {
						ConstructDescriptorSetHelper helper{d, samplerPool.lock().get(), PipelineType::Graphics, generateBindingInfo};
						helper.Construct(
							constructionContext.get(),
							patchCollection->GetInterface().GetMaterialDescriptorSet(),
							materialMachine, deformBinding.get(), std::move(name));
						helper.CompleteToPromise(std::move(promise));
					} else
						promise.set_value({});	// we're assuming that the material desc set will be patched out of the pipeline layout; meaning it will never be queried
				});
		}

		return result;
	}

	std::shared_ptr<SequencerConfig> PipelineAcceleratorPool::CreateSequencerConfig(const std::string& name, const ParameterBox& sequencerSelectors)
	{
		auto cfg = std::make_shared<SequencerConfig>();
		cfg->_name = name;
		cfg->_sequencerSelectors = sequencerSelectors;
		return cfg;
	}

	void PipelineAcceleratorPool::SetTechniqueDelegate(SequencerConfig& cfg, std::shared_ptr<ITechniqueDelegate> techDel)
	{
		ScopedLock(cfg._lock);
		cfg._actualDelegate = std::move(techDel);
		cfg._futureDelegate = {};
	}

	void PipelineAcceleratorPool::SetTechniqueDelegate(SequencerConfig& cfg, std::shared_future<std::shared_ptr<ITechniqueDelegate>> futureTechDel)
	{
		ScopedLock(cfg._lock);
		if (futureTechDel.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
			SetTechniqueDelegate(cfg, futureTechDel.get());
		} else {
			cfg._actualDelegate = nullptr;
			cfg._futureDelegate = std::move(futureTechDel);
			ReassignInternalSequencerConfig(cfg);
		}
	}

	void PipelineAcceleratorPool::SetFrameBufferDesc(SequencerConfig& cfg, const FrameBufferDesc& fbDesc, unsigned subpassIndex)
	{
		ScopedLock(cfg._lock);
		cfg._fbDesc = fbDesc;
		cfg._subpassIdx = subpassIndex;
		ReassignInternalSequencerConfig(cfg);
	}

	void PipelineAcceleratorPool::ReassignInternalSequencerConfig(SequencerConfig& cfg)
	{
		// expecting cfg._lock to be taken, regardless
		if (cfg._fbDesc.GetSubpasses().empty()) {
			cfg._internalConfig = nullptr;
			cfg._internalConfigId = ~0ull;
			return;
		}
		if (!cfg._actualDelegate) {
			if (cfg._futureDelegate.valid()) {

				auto continuation = [helper=_futuresToCheckHelper, weakCfg=cfg.weak_from_this(), weakThis=weak_from_this()](auto&&) mutable {
					auto l = weakThis.lock();
					auto cfg = weakCfg.lock();
					if (!l || !cfg) return;

					ScopedLock(cfg->_lock);
					if (!cfg->_actualDelegate) {
						assert(cfg->_futureDelegate.valid());
						cfg->_actualDelegate = cfg->_futureDelegate.get();		// using this future, even if it's not the one our continuation is associated with
						cfg->_futureDelegate = {};
						std::shared_ptr<InternalSequencerConfig> newInternalCfg;
						ScopedLock(l->_constructionLock);
						newInternalCfg = l->ReuseOrCreateSequencerConfigAlreadyLocked(
							cfg->_name,
							cfg->_actualDelegate,
							cfg->_sequencerSelectors, cfg->_fbDesc, cfg->_subpassIdx);

						cfg->_internalConfigId = newInternalCfg->_cfgId;
						cfg->_internalConfig = std::move(newInternalCfg);
					} else {
						assert(!cfg->_futureDelegate.valid());
						cfg->_futureDelegate = {};
					}

					// Now that we have an assigned sequencer cfg, proceed with the next step of 
					std::vector<std::pair<std::promise<VisibilityMarkerId>, std::weak_ptr<PipelineAccelerator>>> pendingVisibilityMarkers;
					std::swap(pendingVisibilityMarkers, cfg->_pendingVisibilityMarkers);
					for (auto& p:pendingVisibilityMarkers)
						if (auto pa = p.second.lock())
							l->GetPipelineMarkerInternal(std::move(p.first), *pa, cfg->_internalConfigId);
				};

				#if !defined(PA_SEPARATE_CONTINUATIONS)
					::Assets::WhenAll(cfg->_futureDelegate).Then(std::move(continuation));
				#else
					_continuationExecutor->watch(MakeTimedWaitableJustContinuation(std::move(continuation), cfg._futureDelegate));
				#endif

				return;
			} else {
				cfg._internalConfig = nullptr;
				cfg._internalConfigId = ~0ull;
				return;
			}
		}

		std::shared_ptr<InternalSequencerConfig> newInternalCfg;
		{
			ScopedLock(_constructionLock);
			newInternalCfg = ReuseOrCreateSequencerConfigAlreadyLocked(
				cfg._name,
				cfg._actualDelegate,
				cfg._sequencerSelectors, cfg._fbDesc,  cfg._subpassIdx);
		}

		cfg._internalConfigId = newInternalCfg->_cfgId;
		cfg._internalConfig = std::move(newInternalCfg);		// careful we don't drop the reference when assigning back to what it was
	}

	auto PipelineAcceleratorPool::ReuseOrCreateSequencerConfigAlreadyLocked(
		const std::string& name,
		std::shared_ptr<ITechniqueDelegate> delegate,
		const ParameterBox& sequencerSelectors,
		const FrameBufferDesc& fbDesc,
		unsigned subpassIndex) -> std::shared_ptr<InternalSequencerConfig>
	{
		std::vector<NewlyQueued> newlyQueued;

		uint64_t hash = 0;
		auto cfg = MakeInternalSequencerConfig(hash, delegate, sequencerSelectors, fbDesc, subpassIndex);

		// Look for an existing configuration with the same settings
		for (auto i=_sequencerConfigs.begin(); i!=_sequencerConfigs.end(); ++i) {
			if (i->first == hash) {
				auto cfgId = InternalSequencerConfigId(i - _sequencerConfigs.begin()) | (InternalSequencerConfigId(_guid) << 32ull);
				
				auto result = i->second.lock();

				// The configuration may have expired. In this case, we should just create it again, and reset
				// our pointer. Note that we only even hold a weak pointer, so if the caller doesn't hold
				// onto the result, it's just going to expire once more
				if (!result) {
					result = std::make_shared<InternalSequencerConfig>(std::move(cfg));
					result->_name = name;
					result->_pipelineLayout = result->_delegate->GetPipelineLayout();
					auto layoutInitializer = result->_pipelineLayout->MakePipelineLayoutInitializerWithAutoMatching(
						IteratorRange<const PipelineLayoutInitializer**>{},
						GetDefaultShaderLanguage(), _samplerPool.get());
					result->_compiledPipelineLayout = _pipelineCollection->CreatePipelineLayout(layoutInitializer, result->_name);
					result->_cfgId = cfgId;
					#if defined(PA_ADDITIONAL_THREADING_CHECKS)
						result->_ownerPool = this;
					#endif
					i->second = result;

					// If a pipeline accelerator was added while this sequencer config was expired, the pipeline
					// accelerator would not have been configured. We have to check for this case and construct
					// as necessary -- 
					for (auto& accelerator:_pipelineAccelerators) {
						auto a = accelerator.second.lock();
						if (a && !a->HasCurrentOrFuturePipeline(*result)) {
							auto future = a->BeginPrepareForSequencerStateAlreadyLocked(result, _globalSelectors, _pipelineCollection, _layoutDelegate);
							newlyQueued.emplace_back(std::move(future), accelerator.first, cfgId);
						}
					}
				} else {
					if (!name.empty() && !XlFindString(result->_name, name))
						result->_name += "|" + name;		// we're repurposing the same cfg for something else
				}

				_lastFrameSequencerConfigExpired[i - _sequencerConfigs.begin()] = false;

				SetupNewlyQueuedAlreadyLocked(newlyQueued);
				return result;
			}
		}

		auto cfgId = InternalSequencerConfigId(_sequencerConfigs.size()) | (InternalSequencerConfigId(_guid) << 32ull);
		auto result = std::make_shared<InternalSequencerConfig>(std::move(cfg));
		result->_name = name;
		result->_pipelineLayout = result->_delegate->GetPipelineLayout();
		// Pass in empty auto initializers to allow pipeline layouts with AutoDescriptorSet, but act as if the shader
		// doesn't use anything in those descriptor sets
		auto layoutInitializer = result->_pipelineLayout->MakePipelineLayoutInitializerWithAutoMatching(
			IteratorRange<const PipelineLayoutInitializer**>{},
			GetDefaultShaderLanguage(), _samplerPool.get());
		result->_compiledPipelineLayout = _pipelineCollection->CreatePipelineLayout(layoutInitializer, result->_name);
		result->_cfgId = cfgId;
		#if defined(PA_ADDITIONAL_THREADING_CHECKS)
			result->_ownerPool = this;
		#endif

		_sequencerConfigs.emplace_back(std::make_pair(hash, result));		// (note; only holding onto a weak pointer here)
		_lastFrameSequencerConfigExpired.push_back(false);

		// trigger creation of pipeline states for all accelerators
		for (auto& accelerator:_pipelineAccelerators) {
			auto a = accelerator.second.lock();
			if (a) {
				auto future = a->BeginPrepareForSequencerStateAlreadyLocked(result, _globalSelectors, _pipelineCollection, _layoutDelegate);
				newlyQueued.emplace_back(std::move(future), accelerator.first, cfgId);
			}
		}

		SetupNewlyQueuedAlreadyLocked(newlyQueued);
		return result;
	}

	void PipelineAcceleratorPool::RebuildAllPipelinesAlreadyLocked(unsigned poolGuid, PipelineAccelerator& pipeline, uint64_t acceleratorHash)
	{
		// We can't touch _completedPipelines here -- because we have _constructionLock, but not _pipelineUsageLock

		std::vector<NewlyQueued> newlyQueued;

		for (unsigned c=0; c<_sequencerConfigs.size(); ++c) {
			auto cfgId = InternalSequencerConfigId(c) | (InternalSequencerConfigId(poolGuid) << 32ull);
			if (auto l = _sequencerConfigs[c].second.lock()) {
				assert(unsigned(l->_cfgId) == c);
				auto future = pipeline.BeginPrepareForSequencerStateAlreadyLocked(l, _globalSelectors, _pipelineCollection, _layoutDelegate);
				newlyQueued.emplace_back(std::move(future), acceleratorHash, cfgId);
			}
		}

		SetupNewlyQueuedAlreadyLocked(newlyQueued);
	}

	void PipelineAcceleratorPool::RebuildAllPipelinesAlreadyLocked(unsigned poolGuid)
	{
		for (auto& accelerator:_pipelineAccelerators) {
			auto a = accelerator.second.lock();
			if (a)
				RebuildAllPipelinesAlreadyLocked(poolGuid, *a, accelerator.first);
		}
	}

	VisibilityMarkerId PipelineAcceleratorPool::VisibilityBarrier(VisibilityMarkerId expectedVisibility)
	{
		// We're locking 2 lock here, so we have to be a little careful of deadlocks here
		// _constructionLock will be locked for short durations of arbitrary threads -- including the main thread and threadpool threads
		//   This lock isn't exposed to the user, and fully controlled by this system
		// _pipelineUsageLock is locked at least once every frame, and will typically only be used by a smaller number of threads. However,
		//   since the client can control this lock with LockForReading() and UnlockForReading(), there are a wider range of different things
		//   that can happen while a thread holds this lock
		// 
		// Let's lock _pipelineUsageLock first and then _constructionLock. This means:
		// * If a thread has the _constructionLock, it should never attempt to lock _pipelineUsageLock, or wait on a thread that has _pipelineUsageLock
		// * On the flip side, if you have _pipelineUsageLock, you can, technically, wait on _constructionLock -- even if this isn't really advisable
		// This way around should be more easily controllable for us
		ScopedLock(_pipelineUsageLock);		// (exclusive lock here)
		ScopedLock(_constructionLock);

		#if defined(PA_ADDITIONAL_THREADING_CHECKS)
			if (!s_poolsLockedForThread) s_poolsLockedForThread = CreatePoolsLockedForThread();
			assert(std::find(s_poolsLockedForThread->begin(), s_poolsLockedForThread->end(), this) == s_poolsLockedForThread->end());
			s_poolsLockedForThread->push_back(this);
			auto cleanup = AutoCleanup(
				[this]() {
					auto i = std::find(s_poolsLockedForThread->begin(), s_poolsLockedForThread->end(), this);
					assert(i != s_poolsLockedForThread->end());
					s_poolsLockedForThread->erase(i);
				});
		#endif

		// We can make the barrier optional by setting "expectedVisibility" to something other than the default (which is ~0u)
		// This can allow us to early out if we find that the required visibility is already achieved
		auto current = _futuresToCheckHelper->_lastPublishedVisibilityMarker.load();
		if (current >= expectedVisibility)
			return current;

		auto newVisibilityMarker = ++_futuresToCheckHelper->_lastPublishedVisibilityMarker;
		std::vector<NewlyQueued> newlyQueued;

		// Look through every pipeline registered in this pool, and 
		// trigger a rebuild of any that appear to be out of date.
		// This allows us to support hotreloading when files change, etc
		_lastFrameSequencerConfigExpired.resize(_sequencerConfigs.size(), true);
		// VLA(unsigned, invalidSequencerIndices, _sequencerConfigs.size());
		// unsigned invalidSequencerCount = 0;
		VLA(unsigned, newlyExpiredSequencerIndices, _sequencerConfigs.size());
		unsigned newlyExpiredSequencerCount = 0;

		for (unsigned c=0; c<_sequencerConfigs.size(); ++c) {
			if (_lastFrameSequencerConfigExpired[c]) {
				assert(_sequencerConfigs[c].second.expired());
				continue;
			}

			if (_sequencerConfigs[c].second.expired()) {
				newlyExpiredSequencerIndices[newlyExpiredSequencerCount++] = c;
				_lastFrameSequencerConfigExpired[c] = true;
			}
		}

		{
			// pipeline invalidation behaviour & releasing unneeded pipelines
			// check only 1 sequencer cfg per frame, and just a few pipeline accelerators, but rotate through
			// also don't do it if we've also invalidated a full sequencer cfg this frame
			const bool checkForInvalidatedAccelerators = true;
			if (checkForInvalidatedAccelerators && !_sequencerConfigs.empty()) {
				std::shared_ptr<InternalSequencerConfig> seqCfg;
				for (unsigned c=0; c<_sequencerConfigs.size(); ++c) {
					auto idx = (c+_lastSequencerCfgHotReloadCheck)%_sequencerConfigs.size();
					seqCfg = _sequencerConfigs[idx].second.lock();
					if (seqCfg) {
						assert(unsigned(seqCfg->_cfgId) == idx);
						_lastSequencerCfgHotReloadCheck = (unsigned)idx;
						if (c!=0) _lastPipelineAcceleratorHotReloadCheck=0;
						break;
					}
				}

				if (seqCfg) {
					unsigned acceleratorsToCheckCountDown = 32;	// only check a few accelerators; doesn't matter if it takes a few frames to get through all of them
					for (; _lastPipelineAcceleratorHotReloadCheck<_pipelineAccelerators.size(); ++_lastPipelineAcceleratorHotReloadCheck) {
						if (!acceleratorsToCheckCountDown--) break;
						auto a = _pipelineAccelerators[_lastPipelineAcceleratorHotReloadCheck].second.lock();
						if (!a) continue;
						if (_lastSequencerCfgHotReloadCheck < a->_completedPipelines.size() && a->_completedPipelines[_lastSequencerCfgHotReloadCheck].GetDependencyValidation().GetValidationIndex() != 0) {
							// Don't attempt hotreload if we already have a pending pipeline here (if the hotreload is already out of date it will still get rebuilt after finishing)
							auto existing = std::find_if(a->_pendingPipelines.begin(), a->_pendingPipelines.end(), [c=_lastSequencerCfgHotReloadCheck](const auto& p) { return p.first == c; });
							if (existing != a->_pendingPipelines.end()) continue;
							auto future = a->BeginPrepareForSequencerStateAlreadyLocked(seqCfg, _globalSelectors, _pipelineCollection, _layoutDelegate);
							newlyQueued.emplace_back(std::move(future), _pipelineAccelerators[_lastPipelineAcceleratorHotReloadCheck].first, seqCfg->_cfgId);
						}
					}
					if (_lastPipelineAcceleratorHotReloadCheck >= _pipelineAccelerators.size()) {
						_lastPipelineAcceleratorHotReloadCheck = 0;
						++_lastSequencerCfgHotReloadCheck;
					}
				}

				// We can't automatically reload descriptor sets quite so easily -- because we don't hold onto
				// the construction information. In theory we could do that; but it would mean duplicating a
				// fair bit of data...
			}
		}

		// Release pipeline accelerators for any sequencers that have just been dropped
		if (newlyExpiredSequencerCount) {
			for (auto& accelerator:_pipelineAccelerators)
				if (auto a = accelerator.second.lock())
					for (auto newlyExpired:MakeIteratorRange(newlyExpiredSequencerIndices, &newlyExpiredSequencerIndices[newlyExpiredSequencerCount]))
						if (newlyExpired < a->_completedPipelines.size()) {
							a->_completedPipelines[newlyExpired] = {};
							a->_hasCompletedPipelineConstructionLock[newlyExpired] = false;
						}
		}

		// check for completed futures
		std::vector<std::pair<uint64_t, InternalSequencerConfigId>> thisTimePipelinesToCheck;
		std::vector<uint64_t> thisTimeDescSetsToCheck;
		{
			ScopedLock(_futuresToCheckHelper->_lock);
			std::swap(_futuresToCheckHelper->_pipelineFuturesToCheck, thisTimePipelinesToCheck);
			std::swap(_futuresToCheckHelper->_descSetFuturesToCheck, thisTimeDescSetsToCheck);
		}

		for (auto& futureToCheck:thisTimePipelinesToCheck) {
			auto a = LowerBound(_pipelineAccelerators, futureToCheck.first);
			if (a == _pipelineAccelerators.end() || a->first != futureToCheck.first) continue;	// pipeline accelerator removed?

			auto accelerator = a->second.lock();
			if (!accelerator) continue;

			// lazy updating of _completedPipelines' size
			if (accelerator->_completedPipelines.size() < _sequencerConfigs.size()) {
				accelerator->_completedPipelines.resize(_sequencerConfigs.size());
				accelerator->_hasCompletedPipelineConstructionLock.resize(_sequencerConfigs.size());
			}
			auto seqIdx = uint32_t(futureToCheck.second);
			assert(seqIdx < _sequencerConfigs.size());

			auto p = std::find_if(
				accelerator->_pendingPipelines.begin(), accelerator->_pendingPipelines.end(),
				[seqIdx](const auto& q) { return q.first == seqIdx; });
			if (p == accelerator->_pendingPipelines.end()) continue;

			auto state = p->second.wait_for(std::chrono::milliseconds(0));
			if (state == std::future_status::timeout) continue;
			assert(state == std::future_status::ready);

			auto pendingPipeline = std::move(*p);
			accelerator->_pendingPipelines.erase(p);

			if (_sequencerConfigs[seqIdx].second.expired()) continue;		// don't keep a pipeline for an expired sequencer config

			TRY
			{
				auto pipeline = pendingPipeline.second.get();
				accelerator->_completedPipelines[seqIdx]._depVal = pipeline.GetDependencyValidation();
				accelerator->_completedPipelines[seqIdx]._pipeline = std::move(pipeline);
				accelerator->_completedPipelines[seqIdx]._visibilityMarker = newVisibilityMarker;
				accelerator->_completedPipelines[seqIdx]._invalidVisibilityMarker = ~VisibilityMarkerId(0);
				accelerator->_hasCompletedPipelineConstructionLock[seqIdx] = true;
			} CATCH(const ::Assets::Exceptions::ConstructionError& e) {
				// we've gone invalid
				Log(Warning) << "PipelineAccelerator invalid: " << e.what() << std::endl;
				accelerator->_completedPipelines[seqIdx]._depVal = e.GetDependencyValidation();
				accelerator->_completedPipelines[seqIdx]._pipeline = {};
				accelerator->_completedPipelines[seqIdx]._visibilityMarker = ~VisibilityMarkerId(0);
				accelerator->_completedPipelines[seqIdx]._invalidVisibilityMarker = newVisibilityMarker;
				accelerator->_hasCompletedPipelineConstructionLock[seqIdx] = false;
			} CATCH(const ::Assets::Exceptions::InvalidAsset& e) {
				// we've gone invalid
				Log(Warning) << "PipelineAccelerator invalid: " << e.what() << std::endl;
				accelerator->_completedPipelines[seqIdx]._depVal = e.GetDependencyValidation();
				accelerator->_completedPipelines[seqIdx]._pipeline = {};
				accelerator->_completedPipelines[seqIdx]._visibilityMarker = ~VisibilityMarkerId(0);
				accelerator->_completedPipelines[seqIdx]._invalidVisibilityMarker = newVisibilityMarker;
				accelerator->_hasCompletedPipelineConstructionLock[seqIdx] = false;
			} CATCH(const std::exception& e) {
				// we've gone invalid (no dep val)
				Log(Warning) << "PipelineAccelerator invalid: " << e.what() << std::endl;
				accelerator->_completedPipelines[seqIdx]._depVal = {};
				accelerator->_completedPipelines[seqIdx]._pipeline = {};
				accelerator->_completedPipelines[seqIdx]._visibilityMarker = ~VisibilityMarkerId(0);
				accelerator->_completedPipelines[seqIdx]._invalidVisibilityMarker = newVisibilityMarker;
				accelerator->_hasCompletedPipelineConstructionLock[seqIdx] = false;
			} CATCH_END
		}

		for (auto futureToCheck:thisTimeDescSetsToCheck) {
			auto a = LowerBound(_descriptorSetAccelerators, futureToCheck);
			if (a == _descriptorSetAccelerators.end() || a->first != futureToCheck) continue;

			auto descSet = a->second.lock();
			if (!descSet) continue;

			if (!descSet->_pending.valid()) continue;

			auto state = descSet->_pending.wait_for(std::chrono::milliseconds(0));
			if (state == std::future_status::timeout) continue;
			assert(state == std::future_status::ready);

			TRY
			{
				auto completed = descSet->_pending.get();
				if (!completed.empty()) {
					descSet->_depVal = completed.begin()->GetDependencyValidation();
					descSet->_completed = std::move(*completed.begin());
				} else descSet->_completed = {};		// null desc set (ie, expecting to be used with a pipeline layout with no material desc set entry) -- but no depVal tracking
				descSet->_visibilityMarker = newVisibilityMarker;
				descSet->_invalidVisibilityMarker = ~VisibilityMarkerId(0);
				descSet->_pending = {};
			} CATCH(const ::Assets::Exceptions::ConstructionError& e) {
				// we've gone invalid
				Log(Warning) << "DescriptorSetAccelerator invalid: " << e.what() << std::endl;
				descSet->_depVal = e.GetDependencyValidation();
				descSet->_completed = {};
				descSet->_visibilityMarker = ~VisibilityMarkerId(0);
				descSet->_invalidVisibilityMarker = newVisibilityMarker;
				descSet->_pending = {};
			} CATCH(const ::Assets::Exceptions::InvalidAsset& e) {
				// we've gone invalid
				Log(Warning) << "DescriptorSetAccelerator invalid: " << e.what() << std::endl;
				descSet->_depVal = e.GetDependencyValidation();
				descSet->_completed = {};
				descSet->_visibilityMarker = ~VisibilityMarkerId(0);
				descSet->_invalidVisibilityMarker = newVisibilityMarker;
				descSet->_pending = {};
			} CATCH(const std::exception& e) {
				// we've gone invalid (no dep val)
				Log(Warning) << "DescriptorSetAccelerator invalid: " << e.what() << std::endl;
				descSet->_depVal = {};
				descSet->_completed = {};
				descSet->_visibilityMarker = ~VisibilityMarkerId(0);
				descSet->_invalidVisibilityMarker = newVisibilityMarker;
				descSet->_pending = {};
			} CATCH_END
		}

		SetupNewlyQueuedAlreadyLocked(newlyQueued);

		return newVisibilityMarker;
	}

	void PipelineAcceleratorPool::SetupNewlyQueuedAlreadyLocked(IteratorRange<const NewlyQueued*> newlyQueued)
	{
		// after the newly queued futures are completed, make a record so we know to come and check them
		for (const auto& q:newlyQueued) {
			#if !defined(PA_SEPARATE_CONTINUATIONS)
				::Assets::WhenAll(std::move(q._future)).Then(
					[helper=_futuresToCheckHelper, acceleratorHash=q._acceleratorHash, cfgId=q._cfgId](const auto&) {
						ScopedLock(helper->_lock);
						helper->_pipelineFuturesToCheck.emplace_back(acceleratorHash, cfgId);
					});
			#else
				_continuationExecutor->watch(
					MakeTimedWaitableJustContinuation(
						[helper=_futuresToCheckHelper, acceleratorHash=q._acceleratorHash, cfgId=q._cfgId](auto&&) {
							ScopedLock(helper->_lock);
							helper->_pipelineFuturesToCheck.emplace_back(acceleratorHash, cfgId);
						},
						std::move(q._future)));
			#endif
		}
	}

	void PipelineAcceleratorPool::SetGlobalSelector(StringSection<> name, IteratorRange<const void*> data, const ImpliedTyping::TypeDesc& type)
	{
		ScopedLock(_constructionLock);
		_globalSelectors.SetParameter(name, data, type);
		RebuildAllPipelinesAlreadyLocked(_guid);
	}

	void PipelineAcceleratorPool::RemoveGlobalSelector(StringSection<> name)
	{
		ScopedLock(_constructionLock);
		_globalSelectors.RemoveParameter(name);
		RebuildAllPipelinesAlreadyLocked(_guid);
	}

	static std::string AsString(const ParameterBox& selectors, unsigned countPerLine)
	{
		std::stringstream str;
		str.fill('0');
		bool first = true;
		for (auto e:selectors) {
			if (!first) str << ", ";
			first = false;
			str << "{color:" << std::hex << std::setw(6) << (e.HashName() & 0xffffff) << std::setw(0) << "}";
			str << e.Name() << ":" << e.ValueAsString();
		};
		return str.str();
	}

	auto PipelineAcceleratorPool::LogRecords() const -> Records
	{
		ScopedLock(_constructionLock);
		Records result;
		result._pipelineAccelerators.reserve(_pipelineAccelerators.size());
		for (const auto&pa:_pipelineAccelerators) {
			auto l = pa.second.lock();
			if (!l) continue;

			PipelineAcceleratorRecord record;
			record._shaderPatchesHash = l->_shaderPatches ? l->_shaderPatches->GetHash() : 0ull;
			record._materialSelectors = AsString(l->_materialSelectors, 4);
			record._geoSelectors = AsString(l->_geoSelectors, 2);
			record._stateSetHash = l->_stateSet.GetHash();
			if (!l->_miniInputAssembly.empty())
				record._inputAssemblyHash = HashInputAssembly(l->_miniInputAssembly, DefaultSeed64);
			else
				record._inputAssemblyHash = HashInputAssembly(l->_inputAssembly, DefaultSeed64);
			result._pipelineAccelerators.push_back(std::move(record));
		}

		result._sequencerConfigs.reserve(_sequencerConfigs.size());
		for (const auto&cfg:_sequencerConfigs) {
			auto l = cfg.second.lock();
			if (!l) continue;

			SequencerConfigRecord record;
			record._name = l->_name;
			record._sequencerSelectors = AsString(l->_sequencerSelectors, 2);
			record._fbRelevanceValue = l->_fbRelevanceValue;
			result._sequencerConfigs.push_back(record);
		}
		result._descriptorSetAcceleratorCount = _descriptorSetAccelerators.size();

		auto collectionMetrics = _pipelineCollection->GetMetrics();
		result._metalPipelineCount = collectionMetrics._graphicsPipelineCount;
		result._pipelineLayoutCount = collectionMetrics._pipelineLayoutCount;

		return result;
	}

	const std::shared_ptr<IDevice>& PipelineAcceleratorPool::GetDevice() const { return _device; }

	static unsigned s_nextPipelineAcceleratorPoolGUID = 1;

	namespace Internal
	{
		struct InvokerImmediate
		{
			template<typename Fn>
				void operator()(Fn&& f) { f(); }
		};
	}
	
	PipelineAcceleratorPool::PipelineAcceleratorPool(
		std::shared_ptr<IDevice> device,
		std::shared_ptr<IDrawablesPool> drawablesPool,
		std::shared_ptr<PipelineCollection> pipelineCollection,
		std::shared_ptr<IPipelineLayoutDelegate> layoutDelegate,
		PipelineAcceleratorPoolFlags::BitField flags)
	: _samplerPool(std::make_shared<SamplerPool>(*device))
	, _pipelineCollection(std::move(pipelineCollection))
	, _layoutDelegate(std::move(layoutDelegate))
	, _drawablesPool(std::move(drawablesPool))
	{
		assert(_pipelineCollection);
		assert(_layoutDelegate);
		// _drawablesPool can be nullptr

		_guid = s_nextPipelineAcceleratorPoolGUID++;
		_device = std::move(device);
		_flags = flags;
		_futuresToCheckHelper = std::make_shared<FuturesToCheckHelper>();
		_futuresToCheckHelper->_lastPublishedVisibilityMarker.store(0);

		#if defined(PA_SEPARATE_CONTINUATIONS)
			using SimpleExecutor = thousandeyes::futures::PollingExecutor<
				thousandeyes::futures::detail::InvokerWithNewThread,
				Internal::InvokerImmediate>;
			_continuationExecutor = std::make_shared<SimpleExecutor>(
				std::chrono::microseconds(2000),
				thousandeyes::futures::detail::InvokerWithNewThread{},
				Internal::InvokerImmediate{});
		#endif
	}

	PipelineAcceleratorPool::~PipelineAcceleratorPool() {}
	IPipelineAcceleratorPool::~IPipelineAcceleratorPool() {}

	std::shared_ptr<IPipelineAcceleratorPool> CreatePipelineAcceleratorPool(
		const std::shared_ptr<IDevice>& device, 
		const std::shared_ptr<IDrawablesPool>& drawablesPool,
		const std::shared_ptr<PipelineCollection>& pipelineCollection,
		const std::shared_ptr<IPipelineLayoutDelegate>& layoutDelegate,
		PipelineAcceleratorPoolFlags::BitField flags)
	{
		return std::make_shared<PipelineAcceleratorPool>(device, drawablesPool, pipelineCollection, layoutDelegate, flags);
	}

}}
