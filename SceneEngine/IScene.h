// Distributed under the MIT License (See
// accompanying file "LICENSE" or the website
// http://www.opensource.org/licenses/mit-license.php)

#pragma once

#include "../RenderCore/Techniques/TechniqueUtils.h"
#include "../RenderCore/LightingEngine/StandardLightOperators.h"
#include "../RenderCore/LightingEngine/StandardLightScene.h"
#include "../RenderCore/LightingEngine/ForwardLightingDelegate.h"
#include "../RenderCore/LightingEngine/DeferredLightingDelegate.h"
#include "../RenderCore/LightingEngine/UtilityLightingDelegate.h"
#include "../RenderCore/LightingEngine/ToneMapOperator.h"
#include "../RenderCore/LightingEngine/SkyOperator.h"
#include "../RenderCore/LightingEngine/ScreenSpaceReflections.h"
#include "../RenderCore/LightingEngine/SSAOOperator.h"
#include "../RenderCore/LightingEngine/AAOperators.h"
#include "../RenderCore/LightingEngine/PostProcessOperators.h"
#include "../RenderCore/LightingEngine/ShadowPreparer.h"        // to reserve ShadowOperatorDesc
#include "../RenderCore/LightingEngine/SimpleOperators.h"

namespace RenderCore { class IThreadContext; }
namespace RenderCore { namespace Techniques { class ProjectionDesc; class DrawablesPacket; class ParsingContext; class IDrawableSubmitter; class DeformersPacket; } }
namespace RenderCore { namespace LightingEngine { class ILightScene; struct ShadowOperatorDesc; class IProbeRenderingInstance; }}
namespace RenderOverlays { class FontRenderingManager; class IOverlayContext; }
namespace Assets { class DependencyValidation; }
namespace XLEMath { class ArbitraryConvexVolumeTester; }
namespace RenderCore { namespace BufferUploads { using CommandListID = uint32_t; }}
namespace Assets { class OperationContext; }
namespace std { template<typename T> class future; }

#if defined(_DEBUG) && !defined(XLE_PENDING_OVERLAYS)
    #define XLE_PENDING_OVERLAYS 1
#endif

namespace SceneEngine
{
    class ExecuteSceneContext
    {
    public:
        IteratorRange<RenderCore::Techniques::DrawablesPacket**> _destinationPkts;
        RenderCore::Techniques::DeformersPacket* _deformersPacket = nullptr;
        IteratorRange<const RenderCore::Techniques::ProjectionDesc*> _views;
		const XLEMath::ArbitraryConvexVolumeTester* _complexCullingVolume = nullptr;
        char _quickMetrics[4096];
        RenderCore::BufferUploads::CommandListID _completionCmdList = 0;

        #if XLE_PENDING_OVERLAYS
            std::vector<std::function<void(RenderOverlays::IOverlayContext&)>> _pendingOverlays;
        #endif

        void RequireCommandList(RenderCore::BufferUploads::CommandListID);

        void* GetService(uint64_t);
        void AttachService(uint64_t, void*);
        template<typename Type>
            Type* GetService() { return (Type*)GetService(typeid(std::decay_t<Type>).hash_code()); }
        template<typename Type>
            void AttachService2(Type& type) { AttachService(typeid(std::decay_t<Type>).hash_code(), &type); }

        ExecuteSceneContext(
            IteratorRange<RenderCore::Techniques::DrawablesPacket**> destinationPkts,
            RenderCore::Techniques::DeformersPacket* deformersPacket,
            IteratorRange<const RenderCore::Techniques::ProjectionDesc*> views,
		    const XLEMath::ArbitraryConvexVolumeTester* complexCullingVolume = nullptr)
        :  _destinationPkts(destinationPkts), _deformersPacket(deformersPacket), _views(views), _complexCullingVolume(complexCullingVolume)
        { _quickMetrics[0] = '\0'; }
        ExecuteSceneContext() { _quickMetrics[0] = '\0'; }

    private:
        std::vector<std::pair<uint64_t, void*>> _services;
    };

    uint32_t ViewMaskForWorldSpaceBoundingSphere(ExecuteSceneContext&, const Float3& center, float radius);

#pragma warning(push)
#pragma warning(disable:4324)          // structure was padded due to alignment specifier
    class PrepareForViewContext
    {
    public:
        std::optional<RenderCore::Techniques::ProjectionDesc> _mainCamera;
        IteratorRange<const RenderCore::Techniques::ProjectionDesc*> _shadowViews;
        IteratorRange<const RenderCore::Techniques::ProjectionDesc*> _extraViews;
    };
#pragma warning(pop)

    class IScene
    {
    public:
        virtual void ExecuteScene(
            RenderCore::IThreadContext& threadContext,
            ExecuteSceneContext& executeContext) const = 0;
        virtual std::future<void> PrepareForView(
            PrepareForViewContext& prepareContext) const;
		virtual ~IScene();
	};

    class ISceneOverlay
    {
    public:
        virtual void ExecuteOverlay(
            RenderCore::Techniques::ParsingContext&,
            RenderCore::Techniques::IDrawableSubmitter&,
            RenderOverlays::FontRenderingManager*) = 0;
        virtual ~ISceneOverlay();
    };

    class MergedLightingEngineCfg
    {
    public:
        using LightOperatorId = unsigned;
        LightOperatorId Register(const RenderCore::LightingEngine::PositionalLightOperatorDesc&, const RenderCore::LightingEngine::ShadowOperatorDesc&);
        LightOperatorId Register(const RenderCore::LightingEngine::PositionalLightOperatorDesc&);
        LightOperatorId Register(const RenderCore::LightingEngine::AmbientLightOperatorDesc&);
        LightOperatorId Register(const RenderCore::LightingEngine::DecalLightOperatorDesc&);

        void SetOperator(const RenderCore::LightingEngine::ForwardLightingTechniqueDesc&);
        void SetOperator(const RenderCore::LightingEngine::DeferredLightingTechniqueDesc&);
        void SetOperator(const RenderCore::LightingEngine::UtilityLightingTechniqueDesc&);
        void SetOperator(const RenderCore::LightingEngine::ToneMapAcesOperatorDesc&);
        void SetOperator(const RenderCore::LightingEngine::MultiSampleOperatorDesc&);
        void SetOperator(const RenderCore::LightingEngine::SkyOperatorDesc&);
        void SetOperator(const RenderCore::LightingEngine::SkyTextureProcessorDesc&);
        void SetOperator(const RenderCore::LightingEngine::ScreenSpaceReflectionsOperatorDesc&);
        void SetOperator(const RenderCore::LightingEngine::AmbientOcclusionOperatorDesc&);
        void SetOperator(const RenderCore::LightingEngine::TAAOperatorDesc&);
        void SetOperator(const RenderCore::LightingEngine::SharpenOperatorDesc&);
        void SetOperator(const RenderCore::LightingEngine::FilmGrainDesc&);
        void SetOperator(const RenderCore::LightingEngine::RefractionBufferOperatorDesc&);
        void SetOperator(const RenderCore::LightingEngine::DecalPassDesc&);

        template<typename T>
            void SetOperator(const T&);

        const RenderCore::LightingEngine::ChainedOperatorDesc* GetChainedGlobalOperators() const { return _firstChainedOperator; }

        MergedLightingEngineCfg();
        ~MergedLightingEngineCfg();
        MergedLightingEngineCfg(MergedLightingEngineCfg&&) = delete;
        MergedLightingEngineCfg& operator=(MergedLightingEngineCfg&&) = delete;
    private:
        std::vector<uint64_t> _lightOperatorHashes;

        template<typename T> using ChainingTemplate = RenderCore::LightingEngine::ChainedOperatorTemplate<T>;
        ChainingTemplate<RenderCore::LightingEngine::ForwardLightingTechniqueDesc> _forwardLightingOperator;
        ChainingTemplate<RenderCore::LightingEngine::DeferredLightingTechniqueDesc> _deferredLightingOperator;
        ChainingTemplate<RenderCore::LightingEngine::UtilityLightingTechniqueDesc> _utilityLightingOperator;
        ChainingTemplate<RenderCore::LightingEngine::ToneMapAcesOperatorDesc> _toneMapAcesOperator;
        ChainingTemplate<RenderCore::LightingEngine::MultiSampleOperatorDesc> _msaaOperator;
        ChainingTemplate<RenderCore::LightingEngine::SkyOperatorDesc> _skyOperator;
        ChainingTemplate<RenderCore::LightingEngine::SkyTextureProcessorDesc> _skyTextureProcessor;
        ChainingTemplate<RenderCore::LightingEngine::ScreenSpaceReflectionsOperatorDesc> _ssr;
        ChainingTemplate<RenderCore::LightingEngine::AmbientOcclusionOperatorDesc> _ssao;
        ChainingTemplate<RenderCore::LightingEngine::TAAOperatorDesc> _taaOperator;
        ChainingTemplate<RenderCore::LightingEngine::SharpenOperatorDesc> _sharpenOperator;
        ChainingTemplate<RenderCore::LightingEngine::FilmGrainDesc> _filmGrainOperator;
        ChainingTemplate<RenderCore::LightingEngine::RefractionBufferOperatorDesc> _refractionBufferOperator;
        ChainingTemplate<RenderCore::LightingEngine::DecalPassDesc> _decalPassDesc;
        ChainingTemplate<RenderCore::LightingEngine::LightOperatorAssignment<RenderCore::LightingEngine::PositionalLightOperatorDesc>> _reservedLightOperators[8];
        ChainingTemplate<RenderCore::LightingEngine::LightOperatorAssignment<RenderCore::LightingEngine::ShadowOperatorDesc>> _reservedShadowOperators[8];
        unsigned _reservedLightOperatorCount = 0, _reservedShadowOperatorCount = 0;
        std::vector<std::shared_ptr<void>> _typeErasedOperators;
        RenderCore::LightingEngine::ChainedOperatorDesc* _firstChainedOperator = nullptr;

        void AddToOperatorList(RenderCore::LightingEngine::ChainedOperatorDesc& op);
    };

	class ILightingStateDelegate
	{
	public:
        virtual void        PreRender(
            const RenderCore::Techniques::ProjectionDesc& mainSceneCameraDesc, 
            RenderCore::LightingEngine::ILightScene& lightScene) = 0;
        virtual void        PostRender(RenderCore::LightingEngine::ILightScene& lightScene) = 0;

        virtual void        BindScene(RenderCore::LightingEngine::ILightScene& lightScene, std::shared_ptr<::Assets::OperationContext> =nullptr) = 0;
        virtual void        UnbindScene(RenderCore::LightingEngine::ILightScene& lightScene) = 0;

        virtual void        BindCfg(MergedLightingEngineCfg& cfg) = 0;

        virtual std::shared_ptr<RenderCore::LightingEngine::IProbeRenderingInstance> BeginPrepareStep(
            RenderCore::LightingEngine::ILightScene& lightScene, RenderCore::IThreadContext& threadContext) = 0;

		virtual ~ILightingStateDelegate() = default;
    };

    template<typename T>
        void MergedLightingEngineCfg::SetOperator(const T& op)
    {
        using ChainedType = ChainingTemplate<T>;
        auto copied = std::make_shared<ChainedType>();
        _typeErasedOperators.emplace_back(copied);
        copied->_desc = op;
        AddToOperatorList(*copied);
    }

    inline void ExecuteSceneContext::RequireCommandList(RenderCore::BufferUploads::CommandListID cmdList)
    {
        assert(cmdList != ~0u);
        _completionCmdList = std::max(cmdList, _completionCmdList);
        assert(_completionCmdList != ~0u);
    }
}
