// Copyright 2015 XLGAMES Inc.
//
// Distributed under the MIT License (See
// accompanying file "LICENSE" or the website
// http://www.opensource.org/licenses/mit-license.php)

#include "Shader.h"
#include "ObjectFactory.h"
#include "DeviceContext.h"
#include "PipelineLayout.h"
#include "ShaderReflection.h"
#include "ExtensionFunctions.h"
#include "../../ShaderService.h"
#include "../../Types.h"
#include "../../../Assets/Assets.h"
#include "../../../Assets/DepVal.h"
#include "../../../Assets/Continuation.h"
#include "../../../Assets/IArtifact.h"
#include "../../../Utility/StringUtils.h"
#include "../../../Utility/StringFormat.h"

#pragma warning(disable:4702)

namespace RenderCore { namespace Metal_Vulkan
{
    using ::Assets::ResChar;

	static CompiledShaderByteCode s_null;

	std::vector<uint32_t> AppendSODecorations(IteratorRange<const void*> byteCode);

	static void AssignModuleName(ObjectFactory& factory, VkShaderModule module, StringSection<> name)
	{
		#if defined(VULKAN_ENABLE_DEBUG_EXTENSIONS)
			if (factory.GetExtensionFunctions()._setObjectName && !name.IsEmpty()) {
				VLA(char, nameCopy, name.size()+1);
				XlCopyString(nameCopy, name.size()+1, name);		// copy to get a null terminator
				const VkDebugUtilsObjectNameInfoEXT shaderNameInfo {
					VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT,
					NULL,
					VK_OBJECT_TYPE_SHADER_MODULE,
					(uint64_t)module,
					nameCopy
				};
				factory.GetExtensionFunctions()._setObjectName(factory.GetDevice().get(), &shaderNameInfo);
			}
		#endif
	}

        ////////////////////////////////////////////////////////////////////////////////////////////////

    ShaderProgram::ShaderProgram(   ObjectFactory& factory,
									std::shared_ptr<ICompiledPipelineLayout> pipelineLayout,
									const CompiledShaderByteCode& vs,
									const CompiledShaderByteCode& ps)
    {
		_pipelineLayout = checked_pointer_cast<CompiledPipelineLayout>(pipelineLayout);
		_interfaceBindingHash = DefaultSeed64;

		::Assets::DependencyValidationMarker subDepVals[2];
		unsigned subDepValCount = 0;

		if (vs.GetStage() != ShaderStage::Null) {
			assert(vs.GetStage() == ShaderStage::Vertex);
			auto byteCode = vs.GetByteCode();
            _modules[(unsigned)ShaderStage::Vertex] = factory.CreateShaderModule(byteCode);
			AssignModuleName(factory, _modules[(unsigned)ShaderStage::Vertex].get(), vs.GetIdentifier());
			_compiledCode[(unsigned)ShaderStage::Vertex] = vs;
			assert(_modules[(unsigned)ShaderStage::Vertex]);
			subDepVals[subDepValCount++] = vs.GetDependencyValidation();

			_interfaceBindingHash = Hash64(byteCode.begin(), byteCode.end(), _interfaceBindingHash);
		}

		if (ps.GetStage() != ShaderStage::Null) {
			assert(ps.GetStage() == ShaderStage::Pixel);
            auto byteCode = ps.GetByteCode();
			_modules[(unsigned)ShaderStage::Pixel] = factory.CreateShaderModule(byteCode);
			AssignModuleName(factory, _modules[(unsigned)ShaderStage::Pixel].get(), ps.GetIdentifier());
			_compiledCode[(unsigned)ShaderStage::Pixel] = ps;
			assert(_modules[(unsigned)ShaderStage::Pixel]);
			subDepVals[subDepValCount++] = ps.GetDependencyValidation();

			_interfaceBindingHash = Hash64(byteCode.begin(), byteCode.end(), _interfaceBindingHash);
		}

		_validationCallback = ::Assets::GetDepValSys().MakeOrReuse({subDepVals, &subDepVals[subDepValCount]});
    }
    
    ShaderProgram::ShaderProgram(   ObjectFactory& factory,
									std::shared_ptr<ICompiledPipelineLayout> pipelineLayout,
									const CompiledShaderByteCode& vs,
									const CompiledShaderByteCode& gs,
									const CompiledShaderByteCode& ps,
									StreamOutputInitializers so)
    :   ShaderProgram(factory, pipelineLayout, vs, ps)
    {
		if (gs.GetStage() != ShaderStage::Null) {
			assert(gs.GetStage() == ShaderStage::Geometry);
			auto byteCode = gs.GetByteCode();
			if (!so._outputElements.empty()) {
				auto decorated = PatchUpStreamOutput(byteCode, so);
				_modules[(unsigned)ShaderStage::Geometry] = factory.CreateShaderModule(decorated);
			} else {
				_modules[(unsigned)ShaderStage::Geometry] = factory.CreateShaderModule(byteCode);
			}
			AssignModuleName(factory, _modules[(unsigned)ShaderStage::Geometry].get(), gs.GetIdentifier());
			_compiledCode[(unsigned)ShaderStage::Geometry] = gs;
			assert(_modules[(unsigned)ShaderStage::Geometry]);
			if (auto subDepVal = gs.GetDependencyValidation())
				_validationCallback.RegisterDependency(subDepVal);

			_interfaceBindingHash = Hash64(byteCode.begin(), byteCode.end(), _interfaceBindingHash);
		}
    }

    ShaderProgram::ShaderProgram(   ObjectFactory& factory,
									std::shared_ptr<ICompiledPipelineLayout> pipelineLayout,
									const CompiledShaderByteCode& vs,
									const CompiledShaderByteCode& gs,
									const CompiledShaderByteCode& ps,
									const CompiledShaderByteCode& hs,
									const CompiledShaderByteCode& ds,
									StreamOutputInitializers so)
    :   ShaderProgram(factory, pipelineLayout, vs, gs, ps, so)
    {
		if (hs.GetStage() != ShaderStage::Null) {
			assert(hs.GetStage() == ShaderStage::Hull);
			auto byteCode = hs.GetByteCode();
            _modules[(unsigned)ShaderStage::Hull] = factory.CreateShaderModule(byteCode);
			AssignModuleName(factory, _modules[(unsigned)ShaderStage::Hull].get(), hs.GetIdentifier());
			_compiledCode[(unsigned)ShaderStage::Hull] = hs;
			assert(_modules[(unsigned)ShaderStage::Hull]);
			if (auto subDepVal = hs.GetDependencyValidation())
				_validationCallback.RegisterDependency(subDepVal);

			_interfaceBindingHash = Hash64(byteCode.begin(), byteCode.end(), _interfaceBindingHash);
		}

		if (ds.GetStage() != ShaderStage::Null) {
			assert(ds.GetStage() == ShaderStage::Domain);
			auto byteCode = ds.GetByteCode();
            _modules[(unsigned)ShaderStage::Domain] = factory.CreateShaderModule(byteCode);
			AssignModuleName(factory, _modules[(unsigned)ShaderStage::Domain].get(), ds.GetIdentifier());
			_compiledCode[(unsigned)ShaderStage::Domain] = ds;
			assert(_modules[(unsigned)ShaderStage::Domain]);
			if (auto subDepVal = ds.GetDependencyValidation())
				_validationCallback.RegisterDependency(subDepVal);

			_interfaceBindingHash = Hash64(byteCode.begin(), byteCode.end(), _interfaceBindingHash);
		}
    }

	ShaderProgram ShaderProgram::CreateMeshPipeline(
		ObjectFactory& factory,
		std::shared_ptr<ICompiledPipelineLayout> pipelineLayout,
		const CompiledShaderByteCode& mesh,
		const CompiledShaderByteCode& pixel)
	{
		assert(mesh.GetStage() == ShaderStage::Mesh);
		if (mesh.GetStage() != ShaderStage::Mesh)
			Throw(std::runtime_error("Mesh shader pipeline requires compiled mesh shader bytecode (ms_*)"));
		if (pixel.GetStage() != ShaderStage::Null && pixel.GetStage() != ShaderStage::Pixel)
			Throw(std::runtime_error("Mesh shader pipeline pixel stage requires compiled pixel shader bytecode (ps_*)"));

		ShaderProgram result;
		result._pipelineLayout = checked_pointer_cast<CompiledPipelineLayout>(pipelineLayout);
		result._interfaceBindingHash = DefaultSeed64;

		::Assets::DependencyValidationMarker subDepVals[2];
		unsigned subDepValCount = 0;

		auto meshByteCode = mesh.GetByteCode();
		result._modules[(unsigned)ShaderStage::Mesh] = factory.CreateShaderModule(meshByteCode);
		AssignModuleName(factory, result._modules[(unsigned)ShaderStage::Mesh].get(), mesh.GetIdentifier());
		result._compiledCode[(unsigned)ShaderStage::Mesh] = mesh;
		assert(result._modules[(unsigned)ShaderStage::Mesh]);
		subDepVals[subDepValCount++] = mesh.GetDependencyValidation();
		result._interfaceBindingHash = Hash64(meshByteCode.begin(), meshByteCode.end(), result._interfaceBindingHash);

		if (pixel.GetStage() != ShaderStage::Null && pixel.GetByteCode().size()) {
			auto pixelByteCode = pixel.GetByteCode();
			result._modules[(unsigned)ShaderStage::Pixel] = factory.CreateShaderModule(pixelByteCode);
			AssignModuleName(factory, result._modules[(unsigned)ShaderStage::Pixel].get(), pixel.GetIdentifier());
			result._compiledCode[(unsigned)ShaderStage::Pixel] = pixel;
			assert(result._modules[(unsigned)ShaderStage::Pixel]);
			subDepVals[subDepValCount++] = pixel.GetDependencyValidation();
			result._interfaceBindingHash = Hash64(pixelByteCode.begin(), pixelByteCode.end(), result._interfaceBindingHash);
		}

		result._validationCallback = ::Assets::GetDepValSys().MakeOrReuse({subDepVals, &subDepVals[subDepValCount]});
		return result;
	}

	ShaderProgram::ShaderProgram() {}
    ShaderProgram::~ShaderProgram() {}

    bool ShaderProgram::DynamicLinkingEnabled() const { return false; }

        ////////////////////////////////////////////////////////////////////////////////////////////////

    ComputeShader::ComputeShader(
		ObjectFactory& factory,
		std::shared_ptr<ICompiledPipelineLayout> pipelineLayout,
		const CompiledShaderByteCode& compiledShader)
    : _compiledCode(compiledShader)
    {
		_pipelineLayout = checked_pointer_cast<CompiledPipelineLayout>(pipelineLayout);
		_interfaceBindingHash = 0;

		if (compiledShader.GetStage() != ShaderStage::Null) {
			assert(compiledShader.GetStage() == ShaderStage::Compute);
			auto byteCode = compiledShader.GetByteCode();
            _module = factory.CreateShaderModule(byteCode);
			AssignModuleName(factory, _module.get(), compiledShader.GetIdentifier());
			_interfaceBindingHash = Hash64(byteCode.begin(), byteCode.end());
		}

        _validationCallback = compiledShader.GetDependencyValidation();
    }

    ComputeShader::ComputeShader() {}
    ComputeShader::~ComputeShader() {}

        ////////////////////////////////////////////////////////////////////////////////////////////////

	static std::shared_future<CompiledShaderByteCode> MakeByteCodeFuture(ShaderStage stage, StringSection<> initializer, StringSection<> definesTable)
	{
		char profileStr[] = "?s_";
		switch (stage) {
		case ShaderStage::Vertex: profileStr[0] = 'v'; break;
		case ShaderStage::Geometry: profileStr[0] = 'g'; break;
		case ShaderStage::Pixel: profileStr[0] = 'p'; break;
		case ShaderStage::Domain: profileStr[0] = 'd'; break;
		case ShaderStage::Hull: profileStr[0] = 'h'; break;
		case ShaderStage::Compute: profileStr[0] = 'c'; break;
		case ShaderStage::Mesh: profileStr[0] = 'm'; break;
		default: UNREACHABLE(); break;
		}
		if (!XlFindStringI(initializer, profileStr)) {
			ResChar temp[MaxPath];
			StringMeldInPlace(temp) << initializer << ":" << profileStr << "*";
			return ::Assets::GetAssetFuture<CompiledShaderByteCode>(temp, definesTable);
		}
		else {
			return ::Assets::GetAssetFuture<CompiledShaderByteCode>(initializer, definesTable);
		}
	}

	void ShaderProgram::ConstructToPromise(
		std::promise<std::shared_ptr<ShaderProgram>>&& promise,
		std::shared_ptr<ICompiledPipelineLayout> pipelineLayout,
		StringSection<::Assets::ResChar> vsName,
		StringSection<::Assets::ResChar> psName,
		StringSection<::Assets::ResChar> definesTable)
	{
		auto vsFuture = MakeByteCodeFuture(ShaderStage::Vertex, vsName, definesTable);
		auto psFuture = MakeByteCodeFuture(ShaderStage::Pixel, psName, definesTable);

		::Assets::WhenAll(vsFuture, psFuture).ThenConstructToPromise(
			std::move(promise),
			[pipelineLayout](const CompiledShaderByteCode& vsActual, const CompiledShaderByteCode& psActual) {
				return std::make_shared<ShaderProgram>(GetObjectFactory(), pipelineLayout, vsActual, psActual);
			});
	}

	void ShaderProgram::ConstructToPromise(
		std::promise<std::shared_ptr<ShaderProgram>>&& promise,
		std::shared_ptr<ICompiledPipelineLayout> pipelineLayout,
		StringSection<::Assets::ResChar> vsName,
		StringSection<::Assets::ResChar> gsName,
		StringSection<::Assets::ResChar> psName,
		StringSection<::Assets::ResChar> definesTable)
	{
		auto vsFuture = MakeByteCodeFuture(ShaderStage::Vertex, vsName, definesTable);
		auto gsFuture = MakeByteCodeFuture(ShaderStage::Geometry, gsName, definesTable);
		auto psFuture = MakeByteCodeFuture(ShaderStage::Pixel, psName, definesTable);

		::Assets::WhenAll(vsFuture, gsFuture, psFuture).ThenConstructToPromise(
			std::move(promise),
			[pipelineLayout](const CompiledShaderByteCode& vsActual, const CompiledShaderByteCode& gsActual, const CompiledShaderByteCode& psActual) {
				return std::make_shared<ShaderProgram>(GetObjectFactory(), pipelineLayout, vsActual, gsActual, psActual);
			});
	}

	void ShaderProgram::ConstructToPromise(
		std::promise<std::shared_ptr<ShaderProgram>>&& promise,
		std::shared_ptr<ICompiledPipelineLayout> pipelineLayout,
		StringSection<::Assets::ResChar> vsName,
		StringSection<::Assets::ResChar> gsName,
		StringSection<::Assets::ResChar> psName,
		StringSection<::Assets::ResChar> hsName,
		StringSection<::Assets::ResChar> dsName,
		StringSection<::Assets::ResChar> definesTable)
	{
		auto vsFuture = MakeByteCodeFuture(ShaderStage::Vertex, vsName, definesTable);
		auto gsFuture = MakeByteCodeFuture(ShaderStage::Geometry, gsName, definesTable);
		auto psFuture = MakeByteCodeFuture(ShaderStage::Pixel, psName, definesTable);
		auto hsFuture = MakeByteCodeFuture(ShaderStage::Hull, hsName, definesTable);
		auto dsFuture = MakeByteCodeFuture(ShaderStage::Domain, dsName, definesTable);

		::Assets::WhenAll(vsFuture, gsFuture, psFuture, hsFuture, dsFuture).ThenConstructToPromise(
			std::move(promise),
			[pipelineLayout](const auto& vsActual, const auto& gsActual, const auto& psActual, const auto& hsActual, const auto& dsActual) {
				return std::make_shared<ShaderProgram>(GetObjectFactory(), pipelineLayout, vsActual, gsActual, psActual, hsActual, dsActual);
			});
	}

	void ComputeShader::ConstructToPromise(
		std::promise<std::shared_ptr<ComputeShader>>&& promise,
		std::shared_ptr<ICompiledPipelineLayout> pipelineLayout,
		StringSection<::Assets::ResChar> codeName,
		StringSection<::Assets::ResChar> definesTable)
	{
		auto code = MakeByteCodeFuture(ShaderStage::Compute, codeName, definesTable);

		::Assets::WhenAll(code).ThenConstructToPromise(
			std::move(promise),
			[pipelineLayout](const auto& csActual) {
				return std::make_shared<ComputeShader>(GetObjectFactory(), pipelineLayout, csActual);
			});
	}

}}

