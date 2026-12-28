// Distributed under the MIT License (See
// accompanying file "LICENSE" or the website
// http://www.opensource.org/licenses/mit-license.php)

#pragma once

#include "PipelineCollection.h"
#include "TechniqueDelegates.h"
#include "../UniformsStream.h"
#include "../../Assets/AssetsCore.h"
#include "../../Utility/ParameterBox.h"

namespace RenderCore 
{
	class IThreadContext;
	class UniformsStream;
	class UniformsStreamInterface;
	class IDescriptorSet;

	namespace Assets { class PredefinedPipelineLayout; }
}

namespace RenderCore { namespace Techniques
{
	class ParsingContext;

	class IShaderOperator
	{
	public:
		virtual void Draw(ParsingContext&, unsigned vertexCount, const UniformsStreamInterface* =nullptr, const UniformsStream& = {}, IteratorRange<const IDescriptorSet* const*> = {}) = 0;
		virtual void Draw(IThreadContext&, unsigned vertexCount, const UniformsStreamInterface* =nullptr, const UniformsStream& = {}, IteratorRange<const IDescriptorSet* const*> = {}) = 0;

		inline void Draw(ParsingContext& c, const UniformsStreamInterface* usi=nullptr, const UniformsStream& us= {}, IteratorRange<const IDescriptorSet* const*> ds= {}) { Draw(c, 4, usi, us, ds); }
		inline void Draw(IThreadContext& c, const UniformsStreamInterface* usi=nullptr, const UniformsStream& us= {}, IteratorRange<const IDescriptorSet* const*> ds= {}) { Draw(c, 4, usi, us, ds); }

		virtual const Assets::PredefinedPipelineLayout& GetPredefinedPipelineLayout() const = 0;
		virtual ::Assets::DependencyValidation GetDependencyValidation() const = 0;
		virtual ~IShaderOperator();
	};
	
	class IComputeShaderOperator
	{
	public:
		virtual void Dispatch(ParsingContext&, unsigned countX, unsigned countY, unsigned countZ, const UniformsStreamInterface* =nullptr, const UniformsStream& ={}, IteratorRange<const IDescriptorSet* const*> = {}) = 0;
		virtual void Dispatch(IThreadContext&, unsigned countX, unsigned countY, unsigned countZ, const UniformsStreamInterface* =nullptr, const UniformsStream& ={}, IteratorRange<const IDescriptorSet* const*> = {}) = 0;

		virtual void Dispatch(ParsingContext&, unsigned countX, unsigned countY, unsigned countZ, const UniformsStreamInterface*, const UniformsStream&, const UniformsStreamInterface*, const UniformsStream&, IteratorRange<const IDescriptorSet* const*> = {}) = 0;
		virtual void Dispatch(IThreadContext&, unsigned countX, unsigned countY, unsigned countZ, const UniformsStreamInterface*, const UniformsStream&, const UniformsStreamInterface*, const UniformsStream&, IteratorRange<const IDescriptorSet* const*> = {}) = 0;

		struct SubEncoder
		{
			void Dispatch(unsigned countX, unsigned countY, unsigned countZ, IteratorRange<const void*> pushConstants = {});
			void DispatchIndirect(const IResource& indirectArgsBuffer, unsigned offset = 0, IteratorRange<const void*> pushConstants = {});
			void EndDispatches();

			SubEncoder(SubEncoder&&) = delete;
			SubEncoder& operator=(SubEncoder&&) = delete;
			SubEncoder();
			~SubEncoder();
		};
		virtual std::unique_ptr<SubEncoder, void(*)(SubEncoder*)> BeginDispatches(ParsingContext&, const UniformsStreamInterface* =nullptr, const UniformsStream& ={}, IteratorRange<const IDescriptorSet* const*> = {}, uint64_t pushConstantsBinding = 0) = 0;
		virtual std::unique_ptr<SubEncoder, void(*)(SubEncoder*)> BeginDispatches(IThreadContext&, const UniformsStreamInterface* =nullptr, const UniformsStream& ={}, IteratorRange<const IDescriptorSet* const*> = {}, uint64_t pushConstantsBinding = 0) = 0;
		
		virtual const Assets::PredefinedPipelineLayout& GetPredefinedPipelineLayout() const = 0;
		
		virtual ::Assets::DependencyValidation GetDependencyValidation() const = 0;
		virtual ~IComputeShaderOperator();
	};

	class RenderPassInstance;

	enum class FullViewportOperatorSubType { DisableDepth, MaxDepth, Flip };

	struct PixelOutputStates
	{
		const FrameBufferDesc* _fbDesc;
		unsigned _subpassIdx = ~0u;
		DepthStencilDesc _depthStencilState;
		RasterizationDesc _rasterizationState;
		IteratorRange<const AttachmentBlendDesc*> _attachmentBlendStates;

		uint64_t GetHash() const;

		void Bind(const FrameBufferDesc& fbDesc, unsigned subpassIdx);
		void Bind(const RenderPassInstance&);
		void Bind(const DepthStencilDesc& depthStencilState);
		void Bind(const RasterizationDesc& rasterizationState);
		void Bind(IteratorRange<const AttachmentBlendDesc*> blendStates);
	};

	::Assets::PtrToMarkerPtr<IShaderOperator> CreateFullViewportOperator(
		const std::shared_ptr<PipelineCollection>& pool,
		FullViewportOperatorSubType subType,
		StringSection<> pixelShader,
		const ParameterBox& selectors,
		const std::shared_ptr<ICompiledPipelineLayout>& pipelineLayout,
		const PixelOutputStates& fbTarget);

	::Assets::PtrToMarkerPtr<IShaderOperator> CreateFullViewportOperator(
		const std::shared_ptr<PipelineCollection>& pool,
		FullViewportOperatorSubType subType,
		StringSection<> pixelShader,
		const ParameterBox& selectors,
		StringSection<> pipelineLayoutAsset,
		const PixelOutputStates& fbTarget);

	::Assets::PtrToMarkerPtr<IShaderOperator> CreateVertexGeneratorOperator(
		const std::shared_ptr<PipelineCollection>& pool,
		StringSection<> vertexShader,
		StringSection<> pixelShader,
		const ParameterBox& selectors,
		const std::shared_ptr<ICompiledPipelineLayout>& pipelineLayout,
		const PixelOutputStates& fbTarget,
		Topology topology);

	::Assets::PtrToMarkerPtr<IShaderOperator> CreateVertexGeneratorOperator(
		const std::shared_ptr<PipelineCollection>& pool,
		StringSection<> vertexShader,
		StringSection<> pixelShader,
		const ParameterBox& selectors,
		StringSection<> pipelineLayoutAsset,
		const PixelOutputStates& fbTarget,
		Topology topology);

	::Assets::PtrToMarkerPtr<IComputeShaderOperator> CreateComputeOperator(
		const std::shared_ptr<PipelineCollection>& pool,
		const std::shared_ptr<ICompiledPipelineLayout>& pipelineLayout,
		StringSection<> computeShader,
		const ParameterBox& selectors);

	::Assets::PtrToMarkerPtr<IComputeShaderOperator> CreateComputeOperator(
		const std::shared_ptr<PipelineCollection>& pool,
		StringSection<> computeShader,
		const ParameterBox& selectors,
		StringSection<> pipelineLayoutAsset);

	::Assets::PtrToMarkerPtr<IComputeShaderOperator> CreateComputeOperator(
		const std::shared_ptr<PipelineCollection>& pool,
		const Internal::ShaderVariant& computeShader,
		const ParameterBox& selectors,
		StringSection<> pipelineLayoutAsset);

	::Assets::PtrToMarkerPtr<IComputeShaderOperator> CreateComputeOperator(
		const std::shared_ptr<PipelineCollection>& pool,
		StringSection<> computeShader,
		const ParameterBox& selectors = {},
		const PipelineLayoutOptions& = {});

	::Assets::PtrToMarkerPtr<IComputeShaderOperator> CreateComputeOperator(
		const std::shared_ptr<PipelineCollection>& pool,
		const Internal::ShaderVariant& computeShader,
		const ParameterBox& selectors = {},
		const PipelineLayoutOptions& = {});

}}
