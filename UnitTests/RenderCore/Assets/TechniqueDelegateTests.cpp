// Distributed under the MIT License (See
// accompanying file "LICENSE" or the website
// http://www.opensource.org/licenses/mit-license.php)

#include "TechniqueTestsHelper.h"
#include "../ReusableDataFiles.h"
#include "../../UnitTestHelper.h"
#include "../../EmbeddedRes.h"
#include "../Metal/MetalTestHelper.h"
#include "../../../RenderCore/Assets/ShaderPatchCollection.h"
#include "../../../RenderCore/Assets/PredefinedCBLayout.h"
#include "../../../RenderCore/Assets/PredefinedPipelineLayout.h"
#include "../../../RenderCore/Assets/ShaderPatchCollection.h"
#include "../../../RenderCore/Assets/CompiledMaterialSet.h"
#include "../../../RenderCore/Assets/RawMaterial.h"
#include "../../../RenderCore/Assets/ScaffoldCmdStream.h"
#include "../../../RenderCore/Techniques/ShaderPatchInstantiationUtil.h"
#include "../../../RenderCore/Techniques/TechniqueDelegates.h"
#include "../../../RenderCore/Techniques/PipelineAccelerator.h"
#include "../../../RenderCore/Techniques/PipelineAcceleratorInternal.h"
#include "../../../RenderCore/Techniques/TechniqueUtils.h"
#include "../../../RenderCore/Techniques/Services.h"
#include "../../../RenderCore/Techniques/DescriptorSetAccelerator.h"
#include "../../../RenderCore/Techniques/PipelineOperators.h"
#include "../../../RenderCore/Techniques/CommonResources.h"
#include "../../../RenderCore/Techniques/DescriptorSetAccelerator.h"
#include "../../../RenderCore/Techniques/PipelineLayoutDelegate.h"
#include "../../../RenderCore/Techniques/ManualDrawables.h"
#include "../../../RenderCore/Metal/DeviceContext.h"
#include "../../../RenderCore/Metal/InputLayout.h"
#include "../../../RenderCore/Format.h"
#include "../../../RenderCore/BufferView.h"
#include "../../../RenderCore/StateDesc.h"
#include "../../../RenderCore/IDevice.h"
#include "../../../RenderCore/IAnnotator.h"
#include "../../../RenderCore/MinimalShaderSource.h"
#include "../../../RenderCore/BufferUploads/IBufferUploads.h"
#include "../../../ShaderParser/ShaderInstantiation.h"
#include "../../../ShaderParser/DescriptorSetInstantiation.h"
#include "../../../ShaderParser/ShaderAnalysis.h"
#include "../../../ShaderParser/AutomaticSelectorFiltering.h"
#include "../../../Tools/ToolsRig/VisualisationGeo.h"
#include "../../../Assets/IFileSystem.h"
#include "../../../Assets/OSFileSystem.h"
#include "../../../Assets/MountingTree.h"
#include "../../../Assets/MemoryFile.h"
#include "../../../Assets/AssetServices.h"
#include "../../../Assets/AssetTraits.h"
#include "../../../Assets/Assets.h"
#include "../../../Math/Transformations.h"
#include "../../../Math/MathSerialization.h"
#include "../../../ConsoleRig/Console.h"
#include "../../../OSServices/Log.h"
#include "../../../OSServices/FileSystemMonitor.h"
#include "../../../ConsoleRig/AttachablePtr.h"
#include "../../../Formatters/TextFormatter.h"
#include "../../../Formatters/TextOutputFormatter.h"
#include "../../../Utility/Streams/StreamTypes.h"
#include "../../../Utility/MemoryUtils.h"
#include "thousandeyes/futures/then.h"
#include "thousandeyes/futures/DefaultExecutor.h"
#include "catch2/catch_test_macros.hpp"
#include "catch2/catch_approx.hpp"

using namespace Catch::literals;
using namespace Utility::Literals;

namespace UnitTests
{
	static std::unordered_map<std::string, ::Assets::Blob> s_techDelUTData {
		// ---------------------------- minimal_perpixel.graph ----------------------------
		std::make_pair(
			"minimal_perpixel.graph",
			::Assets::AsBlob(R"--(
				import templates = "xleres/Objects/Templates.pixel.hlsl"
				import output = "xleres/Nodes/Output.sh"
				import materialParam = "xleres/Objects/MaterialParam.hlsl"

				auto Minimal_PerPixel(VSOUT geo) implements templates::PerPixel
				{
					return output::Output_PerPixel(
						diffuseAlbedo:"float3(1,1,1)",
						worldSpaceNormal:"float3(0,1,0)",
						material:materialParam::CommonMaterialParam_Default().result,
						blendingAlpha:"1",
						normalMapAccuracy:"1",
						cookedAmbientOcclusion:"1",
						cookedLightOcclusion:"1",
						transmission:"float3(0,0,0)").result;
				}
			)--")),

		// ---------------------------- spherical_prefix.hlsl ----------------------------
		std::make_pair(
			"spherical_prefix.hlsl",
			::Assets::AsBlob(R"--(
				#if !defined(SPHERICAL_PREFIX_HLSL)
				#define SPHERICAL_PREFIX_HLSL

				#include "xleres/TechniqueLibrary/Framework/VSOUT.hlsl"
				float3 SphericalToNormal(float2 coord, float time);
				float4 SphericalToColor(float2 coord, float time);
				float3 DeformPosition(float3 inputPosition, float3 inputNormal, float sphericalParam);

				float3 SphericalToCartesian_YUp(float inc, float theta)
				{
					float s0, c0, s1, c1;
					sincos(inc, s0, c0);
					sincos(theta, s1, c1);
					return float3(c0 * -s1, s0, c0 * c1);
				}

				float3 CartesianToSpherical_YUp(float3 direction)
				{
					float3 result;
					float rDist = rsqrt(dot(direction, direction));
					result[0] = asin(direction.y * rDist);			// inc
					result[1] = atan2(-direction.x, direction.z);	// theta
					result[2] = 1.0f / rDist;
					return result;
				}

				float2 GetSphericalCoord(VSOUT geo)
				{
					#if VSOUT_HAS_TEXCOORD
						return float2(geo.texCoord.x, geo.texCoord.y);
					#else
						return float2(0,0);
					#endif
				}
				#endif
			)--")),

		// ---------------------------- spherical.graph ----------------------------
		std::make_pair(
			"spherical.graph",
			::Assets::AsBlob(R"--(
				import templates = "xleres/Objects/Templates.pixel.hlsl"
				import output = "xleres/Nodes/Output.sh"
				import basic = "xleres/Nodes/Basic.sh"
				import materialParam = "xleres/Objects/MaterialParam.hlsl"
				import spherical_prefix = "spherical_prefix.hlsl"

				GBufferValues PerPixelImplementation(
					VSOUT geo,
					graph<spherical_prefix::SphericalToColor> colorGenerator,
					graph<spherical_prefix::SphericalToNormal> normalGenerator) implements templates::PerPixel
				{
					// We've been given a couple of functions that can produce color and normal information
					// from spherical coordinates. Let's just use these to generate the output per-pixel
					// information
					captures SystemCaptures = (float Time = "0");
					node coord = spherical_prefix::GetSphericalCoord(geo:geo);
					node col = colorGenerator(coord:coord.result, time:SystemCaptures.Time);
					node norm = normalGenerator(coord:coord.result, time:SystemCaptures.Time);
					return output::Output_PerPixel(
						diffuseAlbedo:col.result,
						worldSpaceNormal:norm.result,
						material:materialParam::CommonMaterialParam_Default().result,
						blendingAlpha:"1",
						normalMapAccuracy:"1",
						cookedAmbientOcclusion:"1",
						cookedLightOcclusion:"1",
						transmission:"float3(0,0,0)").result;
				}

				float4 DeformPositionImplementation(float3 inputPosition, float3 inputNormal, float sphericalParam) implements spherical_prefix::DeformPosition
				{
					// return inputPosition + sin(sphericalParam) * 0.5 * inputNormal;
					node extent = basic::Multiply1(lhs:basic::Sine1(x:sphericalParam).result, rhs:"0.25");
					node term2 = basic::Multiply3Scalar(lhs:inputNormal, rhs:extent.result);
					return basic::Add3(lhs:inputPosition, rhs:term2.result).result;
				}
			)--")),

		// ---------------------------- spherical_generators.hlsl ----------------------------
		std::make_pair(
			"spherical_generators.hlsl",
			::Assets::AsBlob(R"--(
				#include "spherical_prefix.hlsl"

				float3 MainSphericalToNormal(float2 coord, float time)
				{
					return SphericalToCartesian_YUp(coord.x, coord.y);
				}

				float4 MainSphericalToColor(float2 coord, float time)
				{
					if ((frac(coord.x) < 0.5) ^ (frac(coord.y) < 0.5)) {
						return float4(0,1,0,1);
					} else
						return float4(0,0,1,1);
				}
			)--")),

		// ---------------------------- spherical_generators_resources.graph ----------------------------
		std::make_pair(
			"spherical_generators_resources.graph",
			::Assets::AsBlob(R"--(
				import basic = "xleres/Nodes/Basic.sh"
				import texture = "xleres/Nodes/Texture.sh"
				import spherical_prefix = "spherical_prefix.hlsl"

				float4 SphericalToColorTexture0(float2 coord, float time) implements spherical_prefix::SphericalToColor
				{
					captures MaterialUniforms = (
						Texture2D InputTexture,
						SamplerState InputSampler,
						float2 TextureAspectDistortion = "{10, 1}"
					);
					node texCoordNode = basic::Multiply2(lhs:coord, rhs:MaterialUniforms.TextureAspectDistortion);
					return texture::SampleWithSampler(
						inputTexture:MaterialUniforms.InputTexture, 
						inputSampler:MaterialUniforms.InputSampler,
						texCoord:texCoordNode.result).result;
				}
			)--")),

		// ---------------------------- framework-entry.vertex.hlsl ----------------------------
		std::make_pair(
			"framework-entry.vertex.hlsl",
			::Assets::AsBlob(R"--(
				#include "xleres/TechniqueLibrary/Framework/SystemUniforms.hlsl"
				#include "xleres/TechniqueLibrary/Framework/VSIN.hlsl"
				#include "xleres/TechniqueLibrary/Framework/VSOUT.hlsl"
				#include "xleres/TechniqueLibrary/Framework/WorkingVertex.hlsl"
				#include "spherical_prefix.hlsl"

				VSOUT frameworkEntry(VSIN input)
				{
					VSOUT output;
					output.position = mul(SysUniform_GetWorldToClip(), float4(input.position,1));
					#if VSOUT_HAS_TEXCOORD
						output.texCoord = CartesianToSpherical_YUp(input.position).xy;
					#endif
					#if VSOUT_HAS_TANGENT_FRAME || VSOUT_HAS_NORMAL
						TangentFrame tf = DeriveWorldTangentFrame(input);
						#if VSOUT_HAS_NORMAL
							output.normal = tf.normal;
						#endif
						#if VSOUT_HAS_TANGENT_FRAME
							output.tangent = tf.tangent;
							output.bitangent = tf.bitangent;
						#endif
					#endif
					return output;
				}

				VSOUT frameworkEntryWithDeform(VSIN input)
				{
					VSOUT output;

					float2 sphericalCoord = CartesianToSpherical_YUp(input.position).xy;
					float3 deformedPosition = DeformPosition(input.position, DeriveLocalNormal(input), 5.0 * (sphericalCoord.x + sphericalCoord.y));
					output.position = mul(SysUniform_GetWorldToClip(), float4(deformedPosition,1));
					#if VSOUT_HAS_TEXCOORD
						output.texCoord = sphericalCoord;
					#endif
					#if VSOUT_HAS_TANGENT_FRAME || VSOUT_HAS_NORMAL
						TangentFrame tf = DeriveWorldTangentFrame(input);
						#if VSOUT_HAS_NORMAL
							output.normal = tf.normal;
						#endif
						#if VSOUT_HAS_TANGENT_FRAME
							output.tangent = tf.tangent;
							output.bitangent = tf.bitangent;
						#endif
					#endif
					return output;
				}
			)--")),

		// ---------------------------- framework-entry.pixel.hlsl ----------------------------
		std::make_pair(
			"framework-entry.pixel.hlsl",
			::Assets::AsBlob(R"--(
				#include "xleres/TechniqueLibrary/Framework/VSOUT.hlsl"
				#include "xleres/Objects/Templates.pixel.hlsl"
				#include "spherical_prefix.hlsl"

				#if (VULKAN!=1)
					[earlydepthstencil]
				#endif
				float4 frameworkEntry(VSOUT geo) : SV_Target0
				{
					GBufferValues sample = PerPixel(geo);

					#if defined(OUTPUT_RED)
						return float4(1, 0, 0, 1);
					#elif VSOUT_HAS_NORMAL
						return float4(0.5.xxx + 0.5 * sample.worldSpaceNormal, sample.blendingAlpha);
					#else
						return float4(sample.diffuseAlbedo, sample.blendingAlpha);
					#endif
				}
			)--")),

		// ---------------------------- unit-test.pipeline ----------------------------
		std::make_pair(
			"unit-test.pipeline",
			::Assets::AsBlob(TechniqueTestApparatus::UnitTestPipelineLayout)),

	};

	class UnitTestTechniqueDelegate : public RenderCore::Techniques::ITechniqueDelegate
	{
	public:
		std::shared_ptr<RenderCore::Techniques::GraphicsPipelineDesc> GetPipelineDesc(
			std::shared_ptr<RenderCore::Techniques::ShaderPatchInstantiationUtil> shaderPatches,
			IteratorRange<const uint64_t*> iaAttributes,
			const RenderCore::Assets::RenderStateSet& input) override
		{
			const uint64_t perPixelPatchName = "PerPixel"_h;
			const uint64_t deformPositionPatchName = "DeformPosition"_h;
			assert(shaderPatches);

			auto perPixelPatch = std::find_if(
				shaderPatches->GetInterface().GetPatches().begin(), shaderPatches->GetInterface().GetPatches().end(),
				[perPixelPatchName](const auto& c) { return c._implementsHash == perPixelPatchName; });
			if (perPixelPatch == shaderPatches->GetInterface().GetPatches().end())
				Throw(std::runtime_error("A patch implementing the PerPixel interface must be implemented"));

			bool hasDeformPosition = std::find_if(
				shaderPatches->GetInterface().GetPatches().begin(), shaderPatches->GetInterface().GetPatches().end(),
				[deformPositionPatchName](const auto& c) { return c._implementsHash == deformPositionPatchName; }) != shaderPatches->GetInterface().GetPatches().end();

			auto desc = std::make_shared<RenderCore::Techniques::GraphicsPipelineDesc>();
			RenderCore::Techniques::ShaderCompilePatchResource vsRes, psRes;
			vsRes._patchCollection = psRes._patchCollection = shaderPatches;
			if (hasDeformPosition) {
				vsRes._entrypoint = RenderCore::ShaderCompileResourceName{"ut-data/framework-entry.vertex.hlsl", "frameworkEntryWithDeform"};
				vsRes._patchCollectionExpansions = { deformPositionPatchName };
			} else
				vsRes._entrypoint = RenderCore::ShaderCompileResourceName{"ut-data/framework-entry.vertex.hlsl", "frameworkEntry"};
			psRes._entrypoint = RenderCore::ShaderCompileResourceName{"ut-data/framework-entry.pixel.hlsl", "frameworkEntry"};
			psRes._patchCollectionExpansions = { perPixelPatchName };

			desc->_shaders[(unsigned)RenderCore::ShaderStage::Vertex] = std::move(vsRes);
			desc->_shaders[(unsigned)RenderCore::ShaderStage::Pixel] = std::move(psRes);
			desc->_blend.push_back(RenderCore::AttachmentBlendDesc{});
			desc->_depthStencil = RenderCore::Techniques::CommonResourceBox::s_dsReadWrite;

			return desc;
		}

		std::shared_ptr<RenderCore::Assets::PredefinedPipelineLayout> GetPipelineLayout() override
		{
			return ::Assets::ActualizeAssetPtr<RenderCore::Assets::PredefinedPipelineLayout>("ut-data/unit-test.pipeline:GraphicsMain");
		}
	};

	static RenderCore::Techniques::GlobalTransformConstants MakeGlobalTransformConstants(const RenderCore::ResourceDesc& targetDesc)
	{
		using namespace RenderCore;
		Techniques::CameraDesc cameraDesc;
		Float3 fwd = Normalize(Float3 { 1.0f, -1.0f, 1.0f });
		cameraDesc._cameraToWorld = MakeCameraToWorld(fwd, Float3{0.f, 1.f, 0.f}, -5.0f * fwd);
		cameraDesc._projection = Techniques::CameraDesc::Projection::Orthogonal;
		cameraDesc._left = -2.0f; cameraDesc._top = -2.0f;
		cameraDesc._right = 2.0f; cameraDesc._bottom = 2.0f;
		auto projDesc = Techniques::BuildProjectionDesc(cameraDesc, targetDesc._textureDesc._width / float(targetDesc._textureDesc._height));
		return Techniques::BuildGlobalTransformConstants(projDesc);
	}

	static void DrawViaPipelineAccelerator(
		const std::shared_ptr<RenderCore::IThreadContext>& threadContext,
		UnitTestFBHelper& fbHelper,
		const RenderCore::Techniques::GlobalTransformConstants& globalTransform,
		const std::shared_ptr<RenderCore::Techniques::IPipelineAcceleratorPool>& pipelinePool,
		const std::shared_ptr<RenderCore::Techniques::PipelineAccelerator>& pipelineAccelerator,
		const std::shared_ptr<RenderCore::Techniques::DescriptorSetAccelerator>& descriptorSetAccelerator,
		const std::shared_ptr<RenderCore::Techniques::SequencerConfig>& cfg,		
		const RenderCore::IResource& vb, size_t vertexCount)
	{
		using namespace RenderCore;
		const Techniques::IPipelineAcceleratorPool::Pipeline* pipeline;
		const Techniques::ActualizedDescriptorSet* descriptorSet = nullptr;
		ICompiledPipelineLayout* pipelineLayout;

		{
			auto pipelineMarker = pipelinePool->GetPipelineMarker(*pipelineAccelerator, *cfg);
			Techniques::PreparedResourcesVisibility visibility;
			visibility._pipelineAcceleratorsVisibility = std::max(pipelineMarker.get(), visibility._pipelineAcceleratorsVisibility);

			if (descriptorSetAccelerator) {
				auto descSetMarker = pipelinePool->GetDescriptorSetMarker(*descriptorSetAccelerator);
				auto descSetVis = descSetMarker.get();
				visibility._pipelineAcceleratorsVisibility = std::max(descSetVis.first, visibility._pipelineAcceleratorsVisibility);
				visibility._bufferUploadsVisibility = std::max(descSetVis.second, visibility._bufferUploadsVisibility);
			}

			auto newVisibility = pipelinePool->VisibilityBarrier(visibility._pipelineAcceleratorsVisibility);
			RenderCore::Techniques::Services::GetBufferUploads().StallAndMarkCommandListDependency(*threadContext, visibility._bufferUploadsVisibility);

			bool pendingFlag = false;
			pipeline = Techniques::TryGetPipeline(*pipelineAccelerator, *cfg, newVisibility, pendingFlag);
			pipelineLayout = Techniques::TryGetCompiledPipelineLayout(*cfg, newVisibility);
			if (descriptorSetAccelerator)
				descriptorSet = Techniques::TryGetDescriptorSet(*descriptorSetAccelerator, newVisibility, pendingFlag);
		}

		using namespace RenderCore;
		UniformsStreamInterface usi;
		usi.BindImmediateData(0, "GlobalTransform"_h);
		if (descriptorSet)
			usi.BindFixedDescriptorSet(0, "Material"_h);
		Metal::BoundUniforms uniforms { *pipeline->_metalPipeline, usi };

		{
			auto rpi = fbHelper.BeginRenderPass(*threadContext);

			auto& metalContext = *Metal::DeviceContext::Get(*threadContext);
			auto encoder = metalContext.BeginGraphicsEncoder(*pipelineLayout);

			UniformsStream::ImmediateData cbvs[] = { MakeOpaqueIteratorRange(globalTransform) };
			UniformsStream uniformsStream;
			uniformsStream._immediateData = cbvs;
			uniforms.ApplyLooseUniforms(metalContext, encoder, uniformsStream);

			if (descriptorSet) {
				IDescriptorSet* descSets[] = { descriptorSet->_descriptorSet.get() };
				uniforms.ApplyDescriptorSets(metalContext, encoder, MakeIteratorRange(descSets));
			}

			VertexBufferView vbvs[] = { &vb };
			encoder.Bind(MakeIteratorRange(vbvs), {});
			encoder.Draw(*pipeline->_metalPipeline, (unsigned)vertexCount);
		}

		static unsigned counter = 0;
		fbHelper.SaveImage(
			*threadContext,
			(StringMeld<MaxPath>{} << "TechniqueDelegateTest-" << std::hex << counter).AsStringSection());
		++counter;
	}

	static std::vector<RenderCore::InputElementDesc> RemoveTangentFrame(IteratorRange<const RenderCore::InputElementDesc*> input)
	{
		std::vector<RenderCore::InputElementDesc> result;
		result.reserve(input.size());
		for (const auto&c:input)
			if (c._semanticName != "NORMAL" && c._semanticName != "TEXTANGENT" && c._semanticName != "TEXTANGENT") {
				result.push_back(c);
			} else {
				auto d = c;
				d._semanticName += "_DUMMY";
				result.push_back(d);
			}
		return result;
	}

	TEST_CASE( "TechniqueDelegates-LegacyTechnique", "[rendercore_techniques]" )
	{
		auto globalServices = ConsoleRig::MakeGlobalServices(GetStartupConfig());
		auto xlresmnt = ::Assets::MainFileSystem::GetMountingTree()->Mount("xleres", UnitTests::CreateEmbeddedResFileSystem());
		auto mnt1 = ::Assets::MainFileSystem::GetMountingTree()->Mount("ut-data", ::Assets::CreateFileSystem_Memory(s_techDelUTData, s_defaultFilenameRules, ::Assets::FileSystemMemoryFlags::EnableChangeMonitoring));

		auto& compilers = ::Assets::Services::GetIntermediateCompilers();
		auto filteringRegistration = ShaderSourceParser::RegisterShaderSelectorFilteringCompiler(compilers);

		auto testHelper = MakeTestHelper();
		TechniqueTestApparatus testApparatus(*testHelper);

		SECTION("Retrieve minimal legacy technique")
		{
			static const char simplePatchCollectionFragments[] = R"--(
			main=~
				ut-data/minimal_perpixel.graph::Minimal_PerPixel
			)--";
			Formatters::TextInputFormatter<utf8> formattr { MakeStringSectionLiteral(simplePatchCollectionFragments) };
			auto patchCollection = std::make_shared<RenderCore::Assets::ShaderPatchCollection>(formattr);
			auto patchCollectionMarker = testApparatus._pipelineLayoutDelegate->CompileShaderPatchCollection(patchCollection, nullptr);
			patchCollectionMarker->StallWhilePending();
			auto compiledPatchCollection = patchCollectionMarker->Actualize();

			{
				std::promise<std::shared_ptr<RenderCore::Techniques::ITechniqueDelegate>> promisedTechDel;
				auto futureTechDel = promisedTechDel.get_future();
				RenderCore::Techniques::CreateTechniqueDelegateLegacy(
					std::move(promisedTechDel),
					0,
					RenderCore::AttachmentBlendDesc{},
					RenderCore::RasterizationDesc{},
					RenderCore::Techniques::CommonResourceBox::s_dsReadWrite);

				RenderCore::Assets::RenderStateSet stateSet;
				auto pipelineDesc = futureTechDel.get()->GetPipelineDesc(compiledPatchCollection, {}, stateSet).get();
				REQUIRE(pipelineDesc);
			}
		}

		SECTION("Retrieve graph based technique")
		{
			using namespace RenderCore;
			auto threadContext = testHelper->_device->GetImmediateContext();
			auto targetDesc = CreateDesc(
				BindFlag::RenderTarget | BindFlag::TransferSrc | BindFlag::TransferDst,
				TextureDesc::Plain2D(1024, 1024, Format::R8G8B8A8_UNORM_SRGB));

			auto pipelinePool = testApparatus._pipelineAccelerators;

			UnitTestFBHelper fbHelper(*testHelper->_device, *threadContext, targetDesc);

			auto sphereGeo = ToolsRig::BuildGeodesicSphere();
			auto sphereVb = testHelper->CreateVB(sphereGeo);
			auto simplifiedVertex3D = RemoveTangentFrame(ToolsRig::Vertex3D_InputLayout);

			auto globalTransform = MakeGlobalTransformConstants(targetDesc);

			SECTION("2x2 combinations")
			{
				std::shared_ptr<RenderCore::Assets::ShaderPatchCollection> patchCollectionNoDeform, patchCollectionWithDeform;

				{
					static const char sphericalCollectionFragmentsNoDeform[] = R"--(
					main=~
						ut-data/spherical.graph::PerPixelImplementation
						colorGenerator=~
							ut-data/spherical_generators.hlsl::MainSphericalToColor
						normalGenerator=~
							ut-data/spherical_generators.hlsl::MainSphericalToNormal
					)--";
					Formatters::TextInputFormatter<utf8> formattr { MakeStringSectionLiteral(sphericalCollectionFragmentsNoDeform) };
					patchCollectionNoDeform = std::make_shared<RenderCore::Assets::ShaderPatchCollection>(formattr);
				}

				{
					static const char sphericalCollectionFragmentsWithDeform[] = R"--(
					main=~
						ut-data/spherical.graph::PerPixelImplementation
						colorGenerator=~
							ut-data/spherical_generators.hlsl::MainSphericalToColor
						normalGenerator=~
							ut-data/spherical_generators.hlsl::MainSphericalToNormal
					deform=~
						ut-data/spherical.graph::DeformPositionImplementation
					)--";
					Formatters::TextInputFormatter<utf8> formattr { MakeStringSectionLiteral(sphericalCollectionFragmentsWithDeform) };
					patchCollectionWithDeform = std::make_shared<RenderCore::Assets::ShaderPatchCollection>(formattr);
				}

				// The final pipeline we want will be determined by two main things:
				//		Properties related to how and when we're rendering the object (ie, render pass, technique delegate)
				//		Properties realted to the object itself (ie, material settings, geometry input)
				// We abstract this into two configuration objects:
				//		SequencerConfig
				//		PipelineAccelerator
				// For each pair, we can generate a pipeline
				// The two change independantly, and we need to mix and match them frequently (eg, rendering the same
				// object in multiple different ways). The PipelineAcceleratorPool takes care of managing that -- including
				// try to maintain in memory only those pipelines that are required
				auto techniqueDelegate = std::make_shared<UnitTestTechniqueDelegate>();
				auto cfg = pipelinePool->CreateSequencerConfig("cfg");
				pipelinePool->SetTechniqueDelegate(*cfg, techniqueDelegate);
				pipelinePool->SetFrameBufferDesc(*cfg, fbHelper.GetDesc(), 0);

				auto cfgOutputRed = pipelinePool->CreateSequencerConfig("cfgOutputRed", ParameterBox{ std::make_pair("OUTPUT_RED", "1") });
				pipelinePool->SetTechniqueDelegate(*cfgOutputRed, techniqueDelegate);
				pipelinePool->SetFrameBufferDesc(*cfgOutputRed, fbHelper.GetDesc(), 0);

				{
					auto pipelineAccelerator = pipelinePool->CreatePipelineAccelerator(
						patchCollectionNoDeform, nullptr,
						ParameterBox{},
						ToolsRig::Vertex3D_InputLayout, Topology::TriangleList,
						RenderCore::Assets::RenderStateSet{});

					DrawViaPipelineAccelerator(
						threadContext, fbHelper, globalTransform, pipelinePool,
						pipelineAccelerator, nullptr, cfg, 
						*sphereVb, sphereGeo.size());
				}

				{
					auto pipelineAccelerator = pipelinePool->CreatePipelineAccelerator(
						patchCollectionNoDeform, nullptr,
						ParameterBox{},
						simplifiedVertex3D, Topology::TriangleList,
						RenderCore::Assets::RenderStateSet{});

					DrawViaPipelineAccelerator(
						threadContext, fbHelper, globalTransform, pipelinePool,
						pipelineAccelerator, nullptr, cfg, 
						*sphereVb, sphereGeo.size());
				}

				{
					auto pipelineAccelerator = pipelinePool->CreatePipelineAccelerator(
						patchCollectionWithDeform, nullptr,
						ParameterBox{},
						ToolsRig::Vertex3D_InputLayout, Topology::TriangleList,
						RenderCore::Assets::RenderStateSet{});

					DrawViaPipelineAccelerator(
						threadContext, fbHelper, globalTransform, pipelinePool,
						pipelineAccelerator, nullptr, cfg, 
						*sphereVb, sphereGeo.size());

					// once again; except with the "OUTPUT_RED" configuration set
					DrawViaPipelineAccelerator(
						threadContext, fbHelper, globalTransform, pipelinePool,
						pipelineAccelerator, nullptr, cfgOutputRed, 
						*sphereVb, sphereGeo.size());
				}
			}

			SECTION("Graph based technique with resources")
			{
				static const char sphericalCollectionFragments[] = R"--(
				main=~
					ut-data/spherical.graph::PerPixelImplementation
					colorGenerator=~
						ut-data/spherical_generators_resources.graph::SphericalToColorTexture0
					normalGenerator=~
						ut-data/spherical_generators.hlsl::MainSphericalToNormal
				)--";
				Formatters::TextInputFormatter<utf8> formattr { MakeStringSectionLiteral(sphericalCollectionFragments) };
				auto patchCollection = std::make_shared<RenderCore::Assets::ShaderPatchCollection>(formattr);
				
				auto techniqueDelegate = std::make_shared<UnitTestTechniqueDelegate>();
				auto cfg = pipelinePool->CreateSequencerConfig("cfg");
				pipelinePool->SetTechniqueDelegate(*cfg, techniqueDelegate);
				pipelinePool->SetFrameBufferDesc(*cfg, fbHelper.GetDesc(), 0);

				auto pipelineAccelerator = pipelinePool->CreatePipelineAccelerator(
					patchCollection, nullptr,
					ParameterBox{},
					simplifiedVertex3D, Topology::TriangleList,
					RenderCore::Assets::RenderStateSet{});

				ParameterBox constantBindings;
				ParameterBox resourceBindings;
				std::vector<std::pair<uint64_t, SamplerDesc>> samplerBindings;
				resourceBindings.SetParameter("InputTexture", "xleres/DefaultResources/waternoise.png");
				samplerBindings.push_back(std::make_pair("InputSampler"_h, SamplerDesc{}));
				constantBindings.SetParameter("TextureAspectDistortion", Float2{0.5f, 3.0f});
				auto matMachine = std::make_shared<RenderCore::Techniques::ManualMaterialMachine>(
					constantBindings, resourceBindings, samplerBindings);
				auto descriptorSetAccelerator = pipelinePool->CreateDescriptorSetAccelerator(
					nullptr, patchCollection, nullptr,
					matMachine->GetMaterialMachine(), matMachine,
					"unittest");

				DrawViaPipelineAccelerator(
					threadContext, fbHelper, globalTransform, pipelinePool,
					pipelineAccelerator, descriptorSetAccelerator, cfg, 
					*sphereVb, sphereGeo.size());
			}
		}

		::Assets::MainFileSystem::GetMountingTree()->Unmount(mnt1);
		::Assets::MainFileSystem::GetMountingTree()->Unmount(xlresmnt);
	}


}

