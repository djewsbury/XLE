#include "SpriteTechnique.h"
#include "ShaderPatchInstantiationUtil.h"
#include "../../ShaderParser/NodeGraphSignature.h"
#include "../../ShaderParser/ParseHLSL.h"
#include "../../Utility/MemoryUtils.h"
#include "../../Utility/FastParseValue.h"
#include "../../Utility/StringFormat.h"
#include <sstream>

// #define XLE_SPRITE_TECHNIQUE_LOG_SHADERS 1
#if XLE_SPRITE_TECHNIQUE_LOG_SHADERS
	#include <iostream>
#endif

using namespace Utility::Literals;

namespace Utility
{
	static bool operator==(StringSection<> lhs, StringSection<> rhs) { return XlEqString(lhs, rhs); }
	static bool operator!=(StringSection<> lhs, StringSection<> rhs) { return !XlEqString(lhs, rhs); }
}

namespace RenderCore { namespace Techniques
{
	namespace Internal
	{
		struct WorkingAttribute
		{
			StringSection<> _semantic;
			unsigned _semanticIdx = 0;
			StringSection<> _type;
		};

		static std::pair<StringSection<>, unsigned> SplitSemanticAndIdx(StringSection<> input)
		{
			auto i  = input.end();
			while (i != input.begin() && (*(i-1) >= '0' && *(i-1) <= '9')) --i;
			unsigned idx = 0;
			FastParseValue(MakeStringSection(i, input.end()), idx);
			return {{input.begin(), i}, idx};
		}

		static bool CompareSemantic(std::pair<StringSection<>, unsigned> lhs, std::pair<StringSection<>, unsigned> rhs)
		{
			return lhs.second == rhs.second && XlEqString(lhs.first, rhs.first);
		}

		static bool CompareSemantic(const WorkingAttribute& lhs, StringSection<> p)
		{
			auto s = SplitSemanticAndIdx(p);
			return s.second == lhs._semanticIdx && XlEqString(s.first, lhs._semantic);
		}

		static bool CompareSemantic(StringSection<> lhs, StringSection<> rhs)
		{
			auto lhsS = SplitSemanticAndIdx(lhs), rhsS = SplitSemanticAndIdx(rhs);
			return lhsS.second == rhsS.second && XlEqString(lhsS.first, rhsS.first);
		}
		
		static bool CompareSemantic(const WorkingAttribute& lhs, const GraphLanguage::NodeGraphSignature::Parameter& p)
		{
			return CompareSemantic(lhs, p._semantic);
		}

		static std::vector<WorkingAttribute>::iterator Find(std::vector<WorkingAttribute>& v, std::pair<StringSection<>, unsigned> s)
		{
			return std::find_if(b2e(v), [s](const auto& q) { return q._semanticIdx == s.second && XlEqString(s.first, q._semantic); });
		}

		static WorkingAttribute MakeWorkingAttribute(const GraphLanguage::NodeGraphSignature::Parameter& p)
		{
			auto s = SplitSemanticAndIdx(p._semantic);
			if (s.first.size() == p._semantic.size())  { assert(s.second == 0); }
			return { s.first, s.second, p._type };
		}

		static bool UpdateActiveAttributesBackwards(
			std::vector<WorkingAttribute>& result,
			const GraphLanguage::NodeGraphSignature& signature,
			IteratorRange<const WorkingAttribute*> postActiveAttributes,
			bool suppressReadAndWriteNodes)
		{
			// If the entry point writes to any of the active attributes, we must activate it
			// and propagate the new active attributes backwards
			using namespace GraphLanguage;
			bool active = false;
			result.clear();
			for (const auto& p:signature.GetParameters()) {
				if (p._direction != ParameterDirection::Out) continue;
				
				// always accept system values written out
				if (XlBeginsWith(p._semantic.AsStringSection(), "SV_")) {
					active = true;
					break;
				}

				auto i = std::find_if(b2e(postActiveAttributes),
					[&p](const auto& q) { return CompareSemantic(q, p); });
				if (i != postActiveAttributes.end()) {
					active = true;
					break;
				}
			}
			if (!active) {
				result.insert(result.end(), b2e(postActiveAttributes));
				return false;
			}

			// All attributes in "postActiveAttributes" go into result, except if they are written to.
			result.reserve(postActiveAttributes.size() + signature.GetParameters().size());
			for (const auto& a:postActiveAttributes) {
				auto i = std::find_if(b2e(signature.GetParameters()),
					[&a](const auto& q) { return q._direction == ParameterDirection::Out && CompareSemantic(a, q); });
				if (i == signature.GetParameters().end())
					result.emplace_back(a);
			}
			
			for (const auto& p:signature.GetParameters()) {
				if  (p._direction != ParameterDirection::In) continue;
				auto i = std::find_if(b2e(result),
					[&p](const auto& q) { return CompareSemantic(q, p); });
				if (i == result.end()) {

					// If the patch *also writes* this same parameter, we exclude it here
					// This is an attempt to avoid awkward scenarios were alternatives (such as ExpandClipSpacePosition) stack on top of each other
					if (suppressReadAndWriteNodes) {
						auto i2 = std::find_if(b2e(signature.GetParameters()),
							[&p](const auto& q) { return q._direction == ParameterDirection::Out && CompareSemantic(q._semantic, p._semantic); });
						if (i2 != signature.GetParameters().end()) continue;
					}

					result.emplace_back(MakeWorkingAttribute(p));
				}
			}

			return true;
		}

		static std::string SemanticAndIdx(StringSection<> semantic, unsigned semanticIdx)
		{
			std::stringstream str;
			str << semantic;
			if (semanticIdx != 0) str << semanticIdx;
			return str.str();
		}
		
		static std::string SemanticAndIdx(const WorkingAttribute& a) { return SemanticAndIdx(a._semantic, a._semanticIdx); }

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

		class FragmentWriter
		{
		public:
			void WriteInputParameter(StringSection<> semantic, unsigned semanticIdx, StringSection<> type);
			void WriteGSInputParameter(StringSection<> semantic, unsigned semanticIdx, StringSection<> type, unsigned primitiveCount);
			void WriteOutputParameter(StringSection<> semantic, unsigned semanticIdx, StringSection<> type);

			void WriteCall(StringSection<> callName, const GraphLanguage::NodeGraphSignature& sig);
			void WriteGSPredicateCall(StringSection<> callName, const GraphLanguage::NodeGraphSignature& sig);

			GraphLanguage::NodeGraphSignature WriteFragment(std::stringstream& str, StringSection<> name);
			GraphLanguage::NodeGraphSignature WriteGSFragment_PointInput(std::stringstream& str, StringSection<> name, unsigned vertexCount);
			GraphLanguage::NodeGraphSignature WriteGSFragment_TriangleInput(std::stringstream& str, StringSection<> name);

			bool HasAttributeFor(StringSection<> semantic, unsigned semanticIdx);

			std::stringstream  _body;

			// _gsVertexCount is non-zero when the attribute is part of the GS input interface (ie, it will typically be part of a vertex structure with a "triangle" tag, or similar)
			struct WorkingAttributeWithName : public WorkingAttribute { std::string _name; unsigned _gsVertexCount = 0; };
			std::vector<WorkingAttributeWithName> _workingAttributes;
			GraphLanguage::NodeGraphSignature _signature;
			unsigned _nextWorkingAttributeIdx = 0;

		private:
			void WriteCallParametersInternal(std::ostream& temp, const GraphLanguage::NodeGraphSignature& sig);
			void WriteCallParameterInternal(std::ostream& temp, const GraphLanguage::NodeGraphSignature::Parameter& p);
		};

		void FragmentWriter::WriteInputParameter(StringSection<> semantic, unsigned semanticIdx, StringSection<> type)
		{
			assert(SplitSemanticAndIdx(semantic).first.size() == semantic.size());
			auto i = std::find_if(b2e(_workingAttributes), [semantic, semanticIdx](const auto& q) { return q._semantic == semantic && q._semanticIdx == semanticIdx; });
			if (i != _workingAttributes.end())
				Throw(std::runtime_error("Input attribute " + semantic.AsString() + " specified multiple times"));

			auto semanticAndIdx = SemanticAndIdx(semantic, semanticIdx);
			auto newName = Concatenate(semantic, "_gen_", std::to_string(_nextWorkingAttributeIdx++));
			_signature.AddParameter({SerializableString{b2e(type)}, newName, GraphLanguage::ParameterDirection::In, semanticAndIdx});
			_workingAttributes.emplace_back(WorkingAttributeWithName{semantic, semanticIdx, type, newName});
		}

		void FragmentWriter::WriteGSInputParameter(StringSection<> semantic, unsigned semanticIdx, StringSection<> type, unsigned primitiveCount)
		{
			assert(primitiveCount > 0);
			assert(SplitSemanticAndIdx(semantic).first.size() == semantic.size());
			auto i = std::find_if(b2e(_workingAttributes), [semantic, semanticIdx](const auto& q) { return q._semantic == semantic && q._semanticIdx == semanticIdx; });
			if (i != _workingAttributes.end())
				Throw(std::runtime_error("Input attribute " + semantic.AsString() + " specified multiple times"));

			auto semanticAndIdx = SemanticAndIdx(semantic, semanticIdx);
			auto newName = Concatenate(semantic, "_gen_", std::to_string(_nextWorkingAttributeIdx++));
			_signature.AddParameter({SerializableString{b2e(type)}, newName, GraphLanguage::ParameterDirection::In, semanticAndIdx});
			_workingAttributes.emplace_back(WorkingAttributeWithName{semantic, semanticIdx, type, newName, primitiveCount});
		}

		void FragmentWriter::WriteOutputParameter(StringSection<> semantic, unsigned semanticIdx, StringSection<> type)
		{
			assert(SplitSemanticAndIdx(semantic).first.size() == semantic.size());

			if (std::find_if(b2e(_signature.GetParameters()),
					[semantic, semanticIdx](const auto& q) { auto s = SplitSemanticAndIdx(q._semantic); return XlEqString(s.first, semantic) && s.second == semanticIdx && q._direction == GraphLanguage::ParameterDirection::Out; } 
				) != _signature.GetParameters().end())
				return;		// already have an output for this semantic

			auto semanticAndIdx = SemanticAndIdx(semantic, semanticIdx);
			auto newName = Concatenate("out_", semantic, "_gen_", std::to_string(_nextWorkingAttributeIdx++));
			_signature.AddParameter({SerializableString{b2e(type)}, newName, GraphLanguage::ParameterDirection::Out, semanticAndIdx});
		}

		static void WriteCastOrAssignExpression(
			std::ostream& str,
			FragmentWriter::WorkingAttributeWithName& attribute,
			StringSection<> requiredType,
			unsigned gsInputVertex)
		{
			if (attribute._type != requiredType) str << "Cast_" << attribute._type << "_to_" << requiredType << "(";

			if (attribute._gsVertexCount == 0) {
				str << attribute._name;
			} else {
				str << "input[" << std::min(gsInputVertex, attribute._gsVertexCount-1) << "]." << attribute._name;
			}

			if (attribute._type != requiredType) str << ")";
		}

		static void WriteDefaultValueExpression(
			std::ostream& str,
			StringSection<> requiredType)
		{
			str << "DefaultValue_" << requiredType << "()";
		}

		void FragmentWriter::WriteCallParameterInternal(std::ostream& temp, const GraphLanguage::NodeGraphSignature::Parameter& p)
		{
			unsigned gsInputVertexIdx = 0;
			auto s = SplitSemanticAndIdx(p._semantic);
			auto i = std::find_if(b2e(_workingAttributes), [s](const auto& q) { return s.second == q._semanticIdx && XlEqString(s.first, q._semantic); });

			// if we don't find it, look for semantic idx 0 input, reusing the requested semantic idx as a gs primitive idx
			if (p._direction == GraphLanguage::ParameterDirection::In && i == _workingAttributes.end() && s.second != 0) {
				i = std::find_if(b2e(_workingAttributes), [s](const auto& q) { return 0 == q._semanticIdx && XlEqString(s.first, q._semantic) && q._gsVertexCount > s.second; });
				gsInputVertexIdx = s.second;
			}

			if (p._direction == GraphLanguage::ParameterDirection::In) {
				if (i != _workingAttributes.end()) {
					WriteCastOrAssignExpression(temp, *i, p._type, gsInputVertexIdx);
				} else {
					WriteDefaultValueExpression(temp, p._type);
				}
			} else {
				// we will attempt to reuse the existing working attribute if we can. Otherwise we just create a new one
				if (i == _workingAttributes.end()) {
					auto newName = Concatenate(s.first, "_gen_", std::to_string(_nextWorkingAttributeIdx++));
					_body << "\t" << p._type << " " << newName << ";" << std::endl;
					i = _workingAttributes.insert(_workingAttributes.end(), WorkingAttributeWithName{s.first, s.second, p._type, newName});
				} else if (i->_type != p._type) {
					auto newName = Concatenate(s.first, "_gen_", std::to_string(_nextWorkingAttributeIdx++));
					_body << "\t" << p._type << " " << newName << ";" << std::endl;
					*i = WorkingAttributeWithName{s.first, s.second, p._type, newName};
				}
				if (i->_gsVertexCount > 0) temp << "input[" << std::min(gsInputVertexIdx, i->_gsVertexCount-1) << "].";
				temp << i->_name;
			}
		}

		void FragmentWriter::WriteCallParametersInternal(std::ostream& temp, const GraphLanguage::NodeGraphSignature& sig)
		{
			bool pendingComma = false;
			for (const auto&p:sig.GetParameters()) {
				if (pendingComma) temp << ", ";
				if (p._direction == GraphLanguage::ParameterDirection::Out && XlEqString(p._name.AsStringSection(), "result")) continue;
				WriteCallParameterInternal(temp, p);
				pendingComma = true;
			}
		}

		void FragmentWriter::WriteCall(StringSection<> callName, const GraphLanguage::NodeGraphSignature& sig)
		{
			std::stringstream temp;
			temp << "\t";

			auto i = std::find_if(b2e(sig.GetParameters()), [](const auto& p) { return p._direction == GraphLanguage::ParameterDirection::Out && XlEqString<char>(p._name, "result"); });
			if (i != sig.GetParameters().end()) {
				WriteCallParameterInternal(temp, *i);
				temp << " = ";
			}

			temp << callName << "(";
			WriteCallParametersInternal(temp, sig);
			_body << temp.str() << ");" << std::endl;
		}

		void FragmentWriter::WriteGSPredicateCall(StringSection<> callName, const GraphLanguage::NodeGraphSignature& sig)
		{
			std::stringstream temp;
			temp << "\tif (!" << callName << "(";
			WriteCallParametersInternal(temp, sig);
			_body << temp.str() << ")) return;" << std::endl;
		}

		GraphLanguage::NodeGraphSignature FragmentWriter::WriteFragment(std::stringstream& str, StringSection<> name)
		{
			str << "void " << name << "(";

			bool pendingComma = false;
			for (const auto& p:_signature.GetParameters()) {
				if (pendingComma) str << ", ";
				if (p._direction == GraphLanguage::ParameterDirection::Out) str << "out ";
				str << p._type << " " << p._name << ":" << p._semantic;
				pendingComma = true;
			}
			str << ")" << std::endl << "{" << std::endl;
			str << _body.str() << std::endl;

			// Write to the output parameters as they were declared in the signature
			for (const auto& p:_signature.GetParameters()) {
				if (p._direction != GraphLanguage::ParameterDirection::Out) continue;
				str << "\t" << p._name << " = ";
				auto s = SplitSemanticAndIdx(p._semantic);
				auto i = std::find_if(b2e(_workingAttributes), [s](const auto& q) { return q._semanticIdx == s.second && XlEqString(s.first, q._semantic); });
				if (i != _workingAttributes.end()) {
					str << i->_name;
				} else {
					str << "DefaultValue_" << p._type << "()";		// we never actually got anything to write to this semantic
				}
				str << ";" << std::endl;
			}

			str << "}" << std::endl;
			return _signature;
		}

		static const char* s_VSToGS = "VS_TO_GS";
		static const char* s_GSToPS = "GS_TO_PS";

		GraphLanguage::NodeGraphSignature FragmentWriter::WriteGSFragment_PointInput(std::stringstream& str, StringSection<> name, unsigned vertexCount)
		{
			// (note -- some SV_ values might still need to be direct function parameters?)
			str << "struct " << name << "_" << s_VSToGS << std::endl << "{" << std::endl;
			for (const auto& p:_signature.GetParameters()) {
				if (p._direction != GraphLanguage::ParameterDirection::In) continue;
				str << "\t" << p._type << " " << p._name << ":" << p._semantic << ";" << std::endl;
			}
			str << "};" << std::endl << std::endl;

			str << "struct " << name << "_" << s_GSToPS << std::endl << "{" << std::endl;
			for (const auto& p:_signature.GetParameters()) {
				if (p._direction != GraphLanguage::ParameterDirection::Out) continue;
				str << "\t" << p._type << " " << p._name << ":" << p._semantic << ";" << std::endl;
			}
			str << "};" << std::endl << std::endl;

			str << "[maxvertexcount(" << vertexCount << ")]" << std::endl;
			str << "\tvoid " << name << "(point " << name << "_" << s_VSToGS << " input[1], inout TriangleStream<" << name << "_" << s_GSToPS << "> outputStream)" << std::endl;
			str << "{" << std::endl;
			str << _body.str();

			// write the code that should move values from the working attributes into the output vertices
			for (unsigned vIdx=0; vIdx<vertexCount; ++vIdx) {
				str << "\t" << name << "_" << s_GSToPS << " output" << vIdx << ";" << std::endl;
				for (const auto& p:_signature.GetParameters()) {
					if (p._direction != GraphLanguage::ParameterDirection::Out) continue;
					str << "\t" << "output" << vIdx << "." << p._name << " = ";
					// look for the working parameter that matches the semantic (consider cases where we have separate values for each vertex
					auto s = SplitSemanticAndIdx(p._semantic);
					assert(s.second == 0);		// funny things happen if this is not zero
					auto i = std::find_if(b2e(_workingAttributes), [s, vIdx](const auto& q) { return q._semanticIdx == vIdx && XlEqString(s.first, q._semantic); });
					if (i == _workingAttributes.end() && vIdx != 0)
						i = std::find_if(b2e(_workingAttributes), [s](const auto& q) { return q._semanticIdx == 0 && XlEqString(s.first, q._semantic); });

					if (i != _workingAttributes.end()) {
						WriteCastOrAssignExpression(str, *i, p._type, vIdx);
					} else {
						WriteDefaultValueExpression(str, p._type);
					}
					str << ";" << std::endl;
				}
				str << "\toutputStream.Append(output" << vIdx << ");" << std::endl;
			}

			str << "}" << std::endl;
			return _signature;
		}

		GraphLanguage::NodeGraphSignature FragmentWriter::WriteGSFragment_TriangleInput(std::stringstream& str, StringSection<> name)
		{
			// (note -- some SV_ values might still need to be direct function parameters?)
			str << "struct " << name << "_" << s_VSToGS << std::endl << "{" << std::endl;
			for (const auto& p:_signature.GetParameters()) {
				if (p._direction != GraphLanguage::ParameterDirection::In) continue;
				str << "\t" << p._type << " " << p._name << ":" << p._semantic << ";" << std::endl;
			}
			str << "};" << std::endl << std::endl;

			str << "struct " << name << "_" << s_GSToPS << std::endl << "{" << std::endl;
			for (const auto& p:_signature.GetParameters()) {
				if (p._direction != GraphLanguage::ParameterDirection::Out) continue;
				str << "\t" << p._type << " " << p._name << ":" << p._semantic << ";" << std::endl;
			}
			str << "};" << std::endl << std::endl;

			const unsigned vertexCount = 3;
			str << "[maxvertexcount(" << vertexCount << ")]" << std::endl;
			str << "\tvoid " << name << "(triangle " << name << "_" << s_VSToGS << " input[" << vertexCount << "], inout TriangleStream<" << name << "_" << s_GSToPS << "> outputStream)" << std::endl;
			str << "{" << std::endl;
			str << _body.str();

			// write the code that should move values from the working attributes into the output vertices
			for (unsigned vIdx=0; vIdx<vertexCount; ++vIdx) {
				str << "\t" << name << "_" << s_GSToPS << " output" << vIdx << ";" << std::endl;
				for (const auto& p:_signature.GetParameters()) {
					if (p._direction != GraphLanguage::ParameterDirection::Out) continue;
					str << "\t" << "output" << vIdx << "." << p._name << " = ";
					// look for the working parameter that matches the semantic (consider cases where we have separate values for each vertex
					auto s = SplitSemanticAndIdx(p._semantic);
					// Funny things happen if this is not zero. We use the semantic for GS functions to represent which output vertex it should go to -- but if the pixel shader actually takes inputs 
					// with higher semantic indices, we create ambiguity.
					assert(s.second == 0);
					auto i = std::find_if(b2e(_workingAttributes), [s, vIdx](const auto& q) { return q._semanticIdx == vIdx && XlEqString(s.first, q._semantic); });
					if (i == _workingAttributes.end() && vIdx != 0)
						i = std::find_if(b2e(_workingAttributes), [s](const auto& q) { return q._semanticIdx == 0 && XlEqString(s.first, q._semantic); });

					if (i != _workingAttributes.end()) {
						WriteCastOrAssignExpression(str, *i, p._type, vIdx);
					} else {
						WriteDefaultValueExpression(str, p._type);
					}
					str << ";" << std::endl;
				}
				str << "\toutputStream.Append(output" << vIdx << ");" << std::endl;
			}

			str << "}" << std::endl;
			return _signature;
		}

		bool FragmentWriter::HasAttributeFor(StringSection<> semantic, unsigned semanticIdx)
		{
			auto i = std::find_if(b2e(_workingAttributes),
				[semantic, semanticIdx](const auto& q) { return semanticIdx == q._semanticIdx && XlEqString(semantic, q._semantic); });
			return i != _workingAttributes.end();
		}

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

		// https://learn.microsoft.com/en-us/windows/win32/direct3dhlsl/dx-graphics-hlsl-semantics
		static constexpr std::pair<const char*, const char*> s_validVSInputSystemValues[] {
			{"SV_InstanceID", "uint"},
			{"SV_VertexID", "uint"}
		};

		static constexpr std::pair<const char*, const char*> s_validGSInputSystemValues[] {
			{"SV_ClipDistance", "float"},		// multiple indices
			{"SV_CullDistance", "float"},		// multiple indices
			{"SV_InstanceID", "uint"},
			{"SV_PrimitiveID", "uint"}
		};

		static constexpr std::pair<const char*, const char*> s_validPSInputSystemValues[] {
			{"SV_ClipDistance", "float"},		// multiple indices
			{"SV_CullDistance", "float"},		// multiple indices
			{"SV_InstanceID", "uint"},
			{"SV_PrimitiveID", "uint"},
			{"SV_Coverage", "uint"},
			{"SV_InnerCoverage", "uint"},
			{"SV_IsFrontFace", "bool"},
			{"SV_Position", "float4"},
			{"SV_PrimitiveID", "uint"},
			{"SV_RenderTargetArrayIndex", "uint"},
			{"SV_SampleIndex", "uint"},
			{"SV_ViewportArrayIndex", "uint"},
			{"SV_ShadingRate", "uint"},
			{"SV_Barycentrics", "float3"}
		};

		static void AddPSInputSystemAttributes(std::vector<WorkingAttribute>& result)
		{
			constexpr const char* svPositionAttribute = "SV_Position";
			if (std::find_if(b2e(result), [svPositionAttribute](const auto& q) { return q._semantic == svPositionAttribute && q._semanticIdx == 0; }) == result.end())
				result.emplace_back(Internal::WorkingAttribute{svPositionAttribute, 0, "float4"});
		}

		static bool TryWriteVSSystemInput(FragmentWriter& writer, StringSection<> semantic, unsigned semanticIdx)
		{
			if (!XlBeginsWith(semantic, "SV_")) return false;
			for (const auto& q:s_validVSInputSystemValues)
				if (XlEqString(semantic, q.first)) {
					writer.WriteInputParameter(semantic, semanticIdx, q.second);
					return true;
				}
			return false;
		}

		static bool IsVSInputSystemAttributes(StringSection<> semantic, unsigned semanticIdx)
		{
			if (!XlBeginsWith(semantic, "SV_")) return false;
			for (const auto& s:s_validVSInputSystemValues)
				if (XlEqString(semantic, s.first))
					return true;
			return false;
		}

		static bool TryWriteGSSystemInput(FragmentWriter& writer, StringSection<> semantic, unsigned semanticIdx)
		{
			if (!XlBeginsWith(semantic, "SV_")) return false;
			for (const auto& q:s_validGSInputSystemValues)
				if (XlEqString(semantic, q.first)) {
					writer.WriteInputParameter(semantic, semanticIdx, q.second);
					return true;
				}
			return false;
		}

		static bool IsGSInputSystemAttributes(StringSection<> semantic, unsigned semanticIdx)
		{
			if (!XlBeginsWith(semantic, "SV_")) return false;
			for (const auto& s:s_validGSInputSystemValues)
				if (XlEqString(semantic, s.first))
					return true;
			return false;
		}

		static bool VSCanProvideAttribute(IteratorRange<const PatchDelegateInput*> patches, StringSection<> semantic, unsigned semanticIdx)
		{
			for (unsigned ep=0; ep<patches.size(); ++ep)
				if (patches[ep]._implementsHash == "SV_SpriteVS"_h || patches[ep]._implementsHash == "SV_AutoVS"_h)
					for (const auto&p:patches[ep]._signature->GetParameters()) {
						if (p._direction != GraphLanguage::ParameterDirection::Out) continue;
						if (CompareSemantic({semantic, semanticIdx}, SplitSemanticAndIdx(p._semantic)))
							return true;
					}
			return false;
		}

		static bool GSCanProvideAttribute(IteratorRange<const PatchDelegateInput*> patches, StringSection<> semantic, unsigned semanticIdx)
		{
			for (unsigned ep=0; ep<patches.size(); ++ep)
				if (patches[ep]._implementsHash == "SV_SpriteGS"_h || patches[ep]._implementsHash == "SV_SpriteGS4"_h || patches[ep]._implementsHash == "SV_SpriteGS6"_h || patches[ep]._implementsHash == "SV_SpriteGS8"_h
					|| patches[ep]._implementsHash == "SV_AutoGS"_h)
					for (const auto&p:patches[ep]._signature->GetParameters()) {
						if (p._direction != GraphLanguage::ParameterDirection::Out) continue;
						if (CompareSemantic({semantic, semanticIdx}, SplitSemanticAndIdx(p._semantic)))
							return true;
					}
			return false;
		}

		static bool TryWritePSSystemInput(FragmentWriter& writer, StringSection<> semantic, unsigned semanticIdx)
		{
			if (!XlBeginsWith(semantic, "SV_")) return false;
			for (const auto& q:s_validPSInputSystemValues)
				if (XlEqString(semantic, q.first)) {
					writer.WriteInputParameter(semantic, semanticIdx, q.second);
					return true;
				}
			return false;
		}

		static bool IsPSInputSystemAttributes(StringSection<> semantic, unsigned semanticIdx)
		{
			// SV_Position is always generated in the VS (and so can be removed from this point)
			if (!XlBeginsWith(semantic, "SV_")) return false;
			for (const auto& s:s_validPSInputSystemValues)
				if (XlEqString(semantic, s.first))
					return true;
			return false;
		}

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

		class FragmentArranger
		{
		public:
			void AddStep(std::string name, const GraphLanguage::NodeGraphSignature& signature, uint64_t originalPatchCode=0);		// add in reverse order
			void AddFragmentOutput(const WorkingAttribute& a);

			std::vector<WorkingAttribute> RebuildInputAttributes(bool internalShaderStage=false);
			std::vector<WorkingAttribute> CalculateAvailableInputsAtStep(unsigned stepIdx);
			unsigned CalculateInsertPosition(const GraphLanguage::NodeGraphSignature& signature);

			struct Step
			{
				std::string _name;
				const GraphLanguage::NodeGraphSignature* _signature;
				bool _enabled = false;
				uint64_t _implementsHash = 0;
				uint64_t _patchCodeForExpansions = 0;
			};
			std::vector<Step> _steps;

			std::vector<WorkingAttribute> _fragmentOutput;
		};

		void FragmentArranger::AddStep(std::string name, const GraphLanguage::NodeGraphSignature& signature, uint64_t implementsHash)
		{
			auto nameHash = Hash64(name);
			_steps.emplace_back(Step{std::move(name), &signature, false, implementsHash, nameHash});
		}

		void FragmentArranger::AddFragmentOutput(const WorkingAttribute& a)
		{
			for (const auto& q:_fragmentOutput)
				if (q._semantic == a._semantic && q._semanticIdx == a._semanticIdx)
					return;	// suppress dupes
			_fragmentOutput.emplace_back(a);
		}

		std::vector<WorkingAttribute> FragmentArranger::RebuildInputAttributes(bool internalShaderStage)
		{
			// Walk backwards through the patches, updating the list of active attributes as we go
			// this is only actually required for filtering out the steps that are not required by downstream steps
			std::vector<WorkingAttribute> activeAttributes = _fragmentOutput;
			for (auto r=_steps.rbegin(); r!=_steps.rend(); ++r) {
				auto postActiveAttributes = std::move(activeAttributes);
				r->_enabled = UpdateActiveAttributesBackwards(activeAttributes, *r->_signature, postActiveAttributes, internalShaderStage);
			}
			return activeAttributes;
		}

		unsigned FragmentArranger::CalculateInsertPosition(const GraphLanguage::NodeGraphSignature& signature)
		{
			// calculate the correct place to insert this
			// We must return the location before any step that uses any of it's outputs
			std::vector<std::pair<StringSection<>, unsigned>> outputs;
			for (const auto& p:signature.GetParameters())
				if (p._direction == GraphLanguage::ParameterDirection::Out)
					outputs.emplace_back(SplitSemanticAndIdx(p._semantic));

			for (unsigned idx=0; idx<(unsigned)_steps.size(); ++idx) {
				bool overlap = false;
				for (const auto& p:_steps[idx]._signature->GetParameters()) {
					if (p._direction != GraphLanguage::ParameterDirection::In) continue;
					auto s = SplitSemanticAndIdx(p._semantic);
					auto i = std::find_if(
						b2e(outputs),
						[s](const auto&q) { return q.second == s.second && XlEqString(q.first, s.first); });
					overlap |= i!=outputs.end();
				}
				if (overlap) return idx;		// insert before this step
			}
			return (unsigned)_steps.size();
		}

		std::vector<WorkingAttribute> FragmentArranger::CalculateAvailableInputsAtStep(unsigned stepIdx)
		{
			std::vector<WorkingAttribute> result;
			// Calculate the input attributes that are going to be available by the given step
			assert(stepIdx <= _steps.size());
			for (const auto& step:MakeIteratorRange(AsPointer(_steps.begin()), AsPointer(_steps.begin())+stepIdx)) {
				for (const auto& p:step._signature->GetParameters()) {
					if (p._direction != GraphLanguage::ParameterDirection::Out) continue;
					if (Find(result, SplitSemanticAndIdx(p._semantic)) == result.end())
						result.emplace_back(MakeWorkingAttribute(p));
				}
			}
			return result;
		}

		static void RemoveActiveAttribute(std::vector<WorkingAttribute>& activeAttributes, StringSection<> semantic, unsigned semanticIdx)
		{
			auto i = std::remove_if(b2e(activeAttributes),
				[semantic, semanticIdx](const auto& q) { return q._semanticIdx == semanticIdx && XlEqString(semantic, q._semantic); });
			activeAttributes.erase(i, activeAttributes.end());
		}

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

		static void ConnectSystemPatches(
			FragmentArranger& arranger,
			IteratorRange<const PatchDelegateInput*> systemPatches,
			std::function<bool(StringSection<>, unsigned)>&& isProvidedFn)
		{
			unsigned attemptCount = 0;
			for (;;) {
				// protect against infinite loops
				if (attemptCount++ > 32u) Throw(std::runtime_error("Suspected infinite loop awhile attempting to construct sprite pipeline"));

				auto unprovidedAttributes = arranger.RebuildInputAttributes(true);
				{
					auto i = std::remove_if(b2e(unprovidedAttributes), [&isProvidedFn](const auto& q) { return isProvidedFn(q._semantic, q._semanticIdx); });
					unprovidedAttributes.erase(i, unprovidedAttributes.end());
				}

				// We must attempt to get the attributes in unprovidedAttributes from system patches
				// we should place the new step as late in the order as possible, just before the point
				// it is required.
				//
				// However, the step we add might have new inputs it requires, as well -- and so we need to 
				// be prepared to satisfy those as well
				//
				// We'll prioritize the list of system patches by the order they appear in the file
				// We also need to prioritize based on the number of matched and unmatched inputs
				struct ProspectivePatch
				{
					unsigned _matchedInputs = 0, _unmatchedInputs = 0;
					unsigned _insertionPt = ~0u;
					StringSection<> _name;
					const GraphLanguage::NodeGraphSignature* _signature = nullptr;
					uint64_t _implementsHash = ~0ull;
				};
				std::vector<ProspectivePatch> prospectivePatches;
				for (const auto& e:systemPatches) {
					bool isUseful = false;
					for (const auto&p:e._signature->GetParameters()) {
						if (p._direction != GraphLanguage::ParameterDirection::Out) continue;
						auto s = Internal::SplitSemanticAndIdx(p._semantic);
						if (Internal::Find(unprovidedAttributes, s) != unprovidedAttributes.end()) {
							// if the function both outputs and inputs the parameter, it's not considered a generator, and so is not useful
							// this is particularly input for some gs system patches which expand an attribute into four
							// without this check we can get infinite loops
							auto i = std::find_if(b2e(e._signature->GetParameters()),
								[s](const auto& q) { return q._direction == GraphLanguage::ParameterDirection::In && CompareSemantic(Internal::SplitSemanticAndIdx(q._semantic), s); });
							isUseful = i == e._signature->GetParameters().end();
						}
					}
					if (!isUseful) continue;

					// we have to figure out where this step would be added in the order, and find the input attributes available there
					// unfortunately, it's a lot of extra work to make these calculations
					auto insertPt = arranger.CalculateInsertPosition(*e._signature);
					auto availableInputs = arranger.CalculateAvailableInputsAtStep(insertPt);
					unsigned matchedInputs = 0, unmatchedInputs = 0;
					for (const auto& p:e._signature->GetParameters()) {
						if (p._direction != GraphLanguage::ParameterDirection::In) continue;
						auto s = Internal::SplitSemanticAndIdx(p._semantic);
						auto matched = (Internal::Find(availableInputs, s) != availableInputs.end()) || isProvidedFn(s.first, s.second);
						matchedInputs += matched;
						unmatchedInputs += !matched;
					}

					prospectivePatches.emplace_back(ProspectivePatch{matchedInputs, unmatchedInputs, insertPt, e._name, e._signature, e._implementsHash});
				}

				if (prospectivePatches.empty()) {
					// finished -- system patches cannot improve things further
					break;
				}

				std::stable_sort(
					b2e(prospectivePatches),
					[](const auto& lhs, const auto& rhs) { 
						if (lhs._matchedInputs > rhs._matchedInputs) return true;
						if (lhs._matchedInputs < rhs._matchedInputs) return false;
						return lhs._unmatchedInputs < rhs._unmatchedInputs;
					});

				// add the best patch into the list of steps
				auto& winner = *prospectivePatches.begin();
				arranger._steps.insert(arranger._steps.begin()+winner._insertionPt, Internal::FragmentArranger::Step{winner._name.AsString(), winner._signature, true, winner._implementsHash, (winner._implementsHash==~0ull)?~0ull:Hash64(winner._name)});
			}
		}

	}

	constexpr const char* s_vsSystemPatches = R"--(

#include "xleres/TechniqueLibrary/Framework/SystemUniforms.hlsl"
#include "xleres/TechniqueLibrary/Utility/Colour.hlsl"

#define NDC_POSITIVE 1
#define NDC_POSITIVE_RIGHT_HANDED 2
#define NDC_POSITIVE_REVERSEZ 3
#define NDC_POSITIVE_RIGHT_HANDED_REVERSEZ 4

#if VULKAN
	#define NDC NDC_POSITIVE_RIGHT_HANDED_REVERSEZ
#else
	#define NDC NDC_POSITIVE_REVERSEZ
#endif

void LocalToWorldP3D(
	out float3 worldPosition : WORLDPOSITION,
	float3 position : POSITION)
{
	worldPosition = mul(SysUniform_GetLocalToWorld(), float4(position,1));
}

void LocalToWorldP3D_ViaTransform(
	out float3 worldPosition : WORLDPOSITION,
	float3 position : LOCALPOSITION)
{
	worldPosition = mul(SysUniform_GetLocalToWorld(), float4(position,1));
}

void LocalToWorldN3D_ViaTransform(out float3 worldNormal : WORLDNORMAL, float3 normal : NORMAL) { worldNormal = mul(SysUniform_GetLocalToWorld(), float4(normal,0)); }
void LocalToWorldT3D_ViaTransform(out float4 worldTangent : WORLDTANGENT, float4 tangent : TEXTANGENT) { worldTangent = float4(mul(SysUniform_GetLocalToWorld(), float4(tangent.xyz,0)), tangent.w); }
void LocalToWorldBT3D_ViaTransform(out float3 worldBitangent : WORLDBITANGENT, float3 bitangent : TEXBITANGENT) { worldBitangent = mul(SysUniform_GetLocalToWorld(), float4(bitangent,0)); }

void WorldToClip3D(
	out float4 clipPosition : SV_Position,
	float3 worldPosition : WORLDPOSITION)
{
	clipPosition = mul(SysUniform_GetWorldToClip(), float4(worldPosition,1));
}

#if VERTEX_ID_VIEW_INSTANCING
	cbuffer MultiViewProperties BIND_SEQ_B4
	{
		row_major float4x4 MultiViewWorldToClip[32];
	}
	uint GetMultiViewIndex(uint instanceId)
	{
		// Find the position of the instanceId'th bit set in the view mask
		// this has a little processing to the vertex shader, but we gain something
		// by avoiding having to store an array of view indices in LocalTransform 
		uint mask = SystemUniforms_GetViewMask();
		while (instanceId) {
			mask ^= 1u << firstbithigh(mask);
			--instanceId;
		}
		return firstbithigh(mask);
	}
#endif

// WorldToClip3D_ShadowInstancing won't be used yet by the pipeline, because it doesn't
// understand that it's required when VERTEX_ID_VIEW_INSTANCING is set to true
// possibly we could force it to be integrated by including SV_InstanceID as an input
// when VERTEX_ID_VIEW_INSTANCING is enabled?
void WorldToClip3D_ShadowInstancing(
	out float4 clipPosition : SV_Postion,
	out nointerpolation uint renderTargetIndex : SV_RenderTargetArrayIndex,
	float3 worldPosition : WORLDPOSITION,
	uint instanceId : SV_InstanceID)
{
	#if VERTEX_ID_VIEW_INSTANCING
		uint viewIdx = GetMultiViewIndex(instanceId);
		clipPosition = mul(MultiViewWorldToClip[viewIdx], float4(worldPosition,1));

		#if SHADOW_ORTHOGONAL_CLIP_TO_NEAR
			// this happens to work in orthogonal projections; but we can capture all shadows behind the shadow
			// camera by preventing the Z value from going behind the near plane.
			// see more notes in shadow.geo.hlsl
			// specialized for ReverseZ
			clipPosition.z = min(1, clipPosition.z);
		#endif

		// shadow gen requires writing to the SV_RenderTargetArrayIndex variable
		renderTargetIndex = viewIdx;
	#else
		clipPosition = mul(SysUniform_GetWorldToClip(), float4(worldPosition,1));
		renderTargetIndex = 0;
	#endif
}

float4 PixelCoordToSVPosition(float2 pixelCoord)
{
	// This is a kind of viewport transform -- unfortunately it needs to
	// be customized for vulkan because of the different NDC space
#if (NDC == NDC_POSITIVE_RIGHT_HANDED)
	return float4(	pixelCoord.x * SysUniform_ReciprocalViewportDimensions().x *  2.f - 1.f,
					pixelCoord.y * SysUniform_ReciprocalViewportDimensions().y *  2.f - 1.f,
					0.f, 1.f);
#elif (NDC == NDC_POSITIVE_RIGHT_HANDED_REVERSEZ)
	return float4(	pixelCoord.x * SysUniform_ReciprocalViewportDimensions().x *  2.f - 1.f,
					pixelCoord.y * SysUniform_ReciprocalViewportDimensions().y *  2.f - 1.f,
					1.f, 1.f);
#elif (NDC == NDC_POSITIVE_REVERSEZ)
	return float4(	pixelCoord.x * SysUniform_ReciprocalViewportDimensions().x *  2.f - 1.f,
					pixelCoord.y * SysUniform_ReciprocalViewportDimensions().y * -2.f + 1.f,
					1.f, 1.f);
#else
	return float4(	pixelCoord.x * SysUniform_ReciprocalViewportDimensions().x *  2.f - 1.f,
					pixelCoord.y * SysUniform_ReciprocalViewportDimensions().y * -2.f + 1.f,
					0.f, 1.f);
#endif
}

void PixelPositionOutput(
	out float4 clipPosition : SV_Position,
	float2 pixelPosition : PIXELPOSITION)
{
	clipPosition = PixelCoordToSVPosition(pixelPosition);
}

void ColorSRGBToColorLinear(out float4 colorLinear : COLOR, float4 colorSRGB : COLOR_SRGB)
{
	colorLinear.rgb = SRGBToLinear_Formal(colorSRGB.rgb);
	colorLinear.a = colorSRGB.a;
}

void ColorSRGBToColorLinear1(out float4 colorLinear : COLOR1, float4 colorSRGB : COLOR_SRGB1)
{
	colorLinear.rgb = SRGBToLinear_Formal(colorSRGB.rgb);
	colorLinear.a = colorSRGB.a;
}

)--";

	constexpr const char* s_gsSpriteSystemPatches = R"--(

#include "xleres/TechniqueLibrary/Framework/SystemUniforms.hlsl"

void ExpandClipSpacePosition_RadRot(
	out float4 pos0 : SV_Position0,
	out float4 pos1 : SV_Position1,
	out float4 pos2 : SV_Position2,
	out float4 pos3 : SV_Position3,
	float4 inputPos : SV_Position,			// note that since SV_Position is written and read, there are some awkward scenarios were multiple alternatives of ExpandClipSpacePosition are stacked on top of each other
	float radius : RADIUS,
	float rotation : ROTATION)
{
	const float hradius = radius * SysUniform_GetMinimalProjection()[0];
	const float vradius = radius * -SysUniform_GetMinimalProjection()[1];
	float2 sc; sincos(rotation, sc.x, sc.y);
	float2 h = float2(sc.y, -sc.x);
	float2 v = float2(sc.x, sc.y);
	h.x *= hradius; h.y *= vradius;
	v.x *= hradius; v.y *= vradius;

	pos0 = float4(inputPos.xy + -h-v, inputPos.zw);
	pos1 = float4(inputPos.xy + -h+v, inputPos.zw);
	pos2 = float4(inputPos.xy +  h-v, inputPos.zw);
	pos3 = float4(inputPos.xy +  h+v, inputPos.zw);
}

void ExpandClipSpacePosition_Rad(
	out float4 pos0 : SV_Position0,
	out float4 pos1 : SV_Position1,
	out float4 pos2 : SV_Position2,
	out float4 pos3 : SV_Position3,
	float4 inputPos : SV_Position,			// note that since SV_Position is written and read, there are some awkward scenarios were multiple alternatives of ExpandClipSpacePosition are stacked on top of each other
	float radius : RADIUS)
{
	const float h = radius * SysUniform_GetMinimalProjection()[0];
	const float v = radius * -SysUniform_GetMinimalProjection()[1];
	pos0 = float4(inputPos.xy + float2(-h, -v), inputPos.zw);
	pos1 = float4(inputPos.xy + float2(-h, +v), inputPos.zw);
	pos2 = float4(inputPos.xy + float2( h, -v), inputPos.zw);
	pos3 = float4(inputPos.xy + float2( h, +v), inputPos.zw);
}

void ExpandClipSpacePosition_RadRotNormal(
	out float4 pos0 : SV_Position0,
	out float4 pos1 : SV_Position1,
	out float4 pos2 : SV_Position2,
	out float4 pos3 : SV_Position3,
	float3 wsCenter : WORLDPOSITION,
	float3 normal : SPRITENORMAL,
	float radius : RADIUS,
	float rotation : ROTATION)
{
	float3 up = (abs(normal).y < 0.5f) ? float3(0,1,0) : float3(1,0,0);
    float3 tangentX = normalize(cross(up, normal));
    float3 tangentY = cross(normal, tangentX);

	float2 sc; sincos(rotation, sc.x, sc.y);
	sc *= radius;
	const float3 h = tangentX * sc.y + tangentY * sc.x;
	const float3 v = tangentX * sc.x + tangentY * -sc.y;

	pos0 = mul(SysUniform_GetWorldToClip(), float4(wsCenter -h -v, 1));
	pos1 = mul(SysUniform_GetWorldToClip(), float4(wsCenter -h +v, 1));
	pos2 = mul(SysUniform_GetWorldToClip(), float4(wsCenter +h -v, 1));
	pos3 = mul(SysUniform_GetWorldToClip(), float4(wsCenter +h +v, 1));
}

	)--";

	constexpr const char* s_gsTriangleSystemPatches = R"--(

void WriteBarycentricCoords(
	out float3 bary0 : BARYCENTRIC0,
	out float3 bary1 : BARYCENTRIC1,
	out float3 bary2 : BARYCENTRIC2)
{
	bary0 = float3(1,0,0);
	bary1 = float3(0,1,0);
	bary2 = float3(0,0,1);
}

	)--";

	std::vector<PatchDelegateOutput> BuildSpritePipeline(IteratorRange<const PatchDelegateInput*> patches, IteratorRange<const uint64_t*> iaAttributes)
	{
		std::vector<Internal::WorkingAttribute> psEntryAttributes, gsEntryAttributes, vsEntryAttributes;
		auto vsSystemPatchesParse = ShaderSourceParser::ParseHLSL(s_vsSystemPatches);
		auto gsSystemPatchesParse = ShaderSourceParser::ParseHLSL(s_gsSpriteSystemPatches);
		std::vector<PatchDelegateInput> vsSystemPatches, gsSystemPatches, psSystemPatches;
		for (const auto& patch:vsSystemPatchesParse._functions) vsSystemPatches.emplace_back(PatchDelegateInput{patch.first.AsString(), &patch.second});
		for (const auto& patch:gsSystemPatchesParse._functions) gsSystemPatches.emplace_back(PatchDelegateInput{patch.first.AsString(), &patch.second});

		unsigned gsPrimitiveVertexCount = 4;
		std::vector<Internal::FragmentArranger::Step> psSteps, gsSteps, vsSteps;
		{
			{
				Internal::FragmentArranger arranger;
				arranger.AddFragmentOutput(Internal::WorkingAttribute{"SV_Target", 0, "float4"});		// todo -- typing on this
				bool atLeastOnePSStep = false;
				for (unsigned ep=0; ep<patches.size(); ++ep) {
					if (patches[ep]._implementsHash == "SV_SpritePS"_h) {
						arranger.AddStep(patches[ep]._name, *patches[ep]._signature, patches[ep]._implementsHash);
						atLeastOnePSStep = true;
					} else if (patches[ep]._implementsHash == "SV_SystemPS"_h) {
						psSystemPatches.emplace_back(patches[ep]);
					}
				}
				if (!atLeastOnePSStep)
					Throw(std::runtime_error("Cannot generate sprite pipeline because we must have at least one SV_SpritePS entrypoint"));

				if (!psSystemPatches.empty())
					Internal::ConnectSystemPatches(
						arranger, psSystemPatches,
						[&iaAttributes, patches](StringSection<> semantic, unsigned semanticIdx) {
							auto ia = std::find(b2e(iaAttributes), Hash64(semantic)+semanticIdx);
							if (ia != iaAttributes.end()) return true;
							return Internal::IsPSInputSystemAttributes(semantic, semanticIdx)
								|| Internal::VSCanProvideAttribute(patches, semantic, semanticIdx)
								|| Internal::GSCanProvideAttribute(patches, semantic, semanticIdx);
						});

				psEntryAttributes = arranger.RebuildInputAttributes();
				Internal::AddPSInputSystemAttributes(psEntryAttributes);
				psSteps = std::move(arranger._steps);
			}

			{
				Internal::FragmentArranger arranger;
				for (unsigned ep=0; ep<patches.size(); ++ep)
					if (patches[ep]._implementsHash == "SV_SpriteGSPredicate"_h)
						arranger.AddStep(patches[ep]._name, *patches[ep]._signature, patches[ep]._implementsHash);

				for (unsigned ep=0; ep<patches.size(); ++ep) {
					if (patches[ep]._implementsHash == "SV_SpriteGS"_h || patches[ep]._implementsHash == "SV_SpriteGS4"_h) {
						arranger.AddStep(patches[ep]._name, *patches[ep]._signature, patches[ep]._implementsHash);
					} else if (patches[ep]._implementsHash == "SV_SpriteGS6"_h) {
						arranger.AddStep(patches[ep]._name, *patches[ep]._signature, patches[ep]._implementsHash);
						gsPrimitiveVertexCount = 6;
					} else if (patches[ep]._implementsHash == "SV_SpriteGS8"_h) {
						arranger.AddStep(patches[ep]._name, *patches[ep]._signature, patches[ep]._implementsHash);
						gsPrimitiveVertexCount = 8;
					}
				}

				for (unsigned c=0; c<gsPrimitiveVertexCount; ++c)
					arranger.AddFragmentOutput(Internal::WorkingAttribute{"SV_Position", c, "float4"});
				for (auto& a:psEntryAttributes) arranger.AddFragmentOutput(a);

				Internal::ConnectSystemPatches(
					arranger, gsSystemPatches,
					[patches](StringSection<> semantic, unsigned semanticIdx) {
						return Internal::IsGSInputSystemAttributes(semantic, semanticIdx)
							|| Internal::VSCanProvideAttribute(patches, semantic, semanticIdx);
					});

				gsEntryAttributes = arranger.RebuildInputAttributes();
				gsSteps = std::move(arranger._steps);

				// In the GS case, the semantic index is often used to represents the vertex index; so there can be some ambiguity, unless
				// we remove input attributes other than semantic idx == 0
				gsEntryAttributes.erase(
					std::remove_if(b2e(gsEntryAttributes), [](const auto &a) { return a._semanticIdx != 0; }),
					gsEntryAttributes.end());
			}

			{
				Internal::FragmentArranger arranger;
				for (auto& a:gsEntryAttributes) arranger.AddFragmentOutput(a);

				for (unsigned ep=0; ep<patches.size(); ++ep)
					if (patches[ep]._implementsHash == "SV_SpriteVS"_h)
						arranger.AddStep(patches[ep]._name, *patches[ep]._signature, patches[ep]._implementsHash);

				Internal::ConnectSystemPatches(
					arranger, vsSystemPatches,
					[&iaAttributes](StringSection<> semantic, unsigned semanticIdx) {
						auto ia = std::find(b2e(iaAttributes), Hash64(semantic)+semanticIdx);
						if (ia != iaAttributes.end()) return true;
						return Internal::IsVSInputSystemAttributes(semantic, semanticIdx);
					});
				
				vsEntryAttributes = arranger.RebuildInputAttributes();
				vsSteps = std::move(arranger._steps);
			}
		}

		// Now we have the work through in the opposite direction. We will build the actual fragment function that
		// should perform all of the steps
		//
		// During this phase, we may also need to generate some custom patches for system values and required transformations
		std::stringstream vs, gs, ps;
		GraphLanguage::NodeGraphSignature vsSignature, gsSignature, psSignature;

		{
			Internal::FragmentWriter writerHelper;
			for (const auto& a:vsEntryAttributes) {
				auto ia = std::find(b2e(iaAttributes), Hash64(a._semantic)+a._semanticIdx);
				if (ia != iaAttributes.end()) {
					writerHelper.WriteInputParameter(a._semantic, a._semanticIdx, a._type);
				} else {
					Internal::TryWriteVSSystemInput(writerHelper, a._semantic, a._semanticIdx);
				}
			}

			for (const auto& step:vsSteps)
				if (step._enabled)
					writerHelper.WriteCall(step._name, *step._signature);

			for (const auto& a:gsEntryAttributes) {
				if (XlBeginsWith(a._semantic, "SV_") && !XlEqString(a._semantic, "SV_Position")) continue;

				// If the writer helper never actually got anything for this semantic, it will not become an output
				if (writerHelper.HasAttributeFor(a._semantic, a._semanticIdx))
					writerHelper.WriteOutputParameter(a._semantic, a._semanticIdx, a._type);	// early cast to type expected by gs
			}

			vsSignature = writerHelper.WriteFragment(vs, "VSEntry");
		}

		{
			Internal::FragmentWriter writerHelper;
			for (const auto& a:gsEntryAttributes) {
				auto gsin = std::find_if(b2e(vsSignature.GetParameters()), [&a](const auto&q) { return Internal::CompareSemantic(a, q); });
				if (gsin != vsSignature.GetParameters().end()) {
					writerHelper.WriteGSInputParameter(a._semantic, a._semanticIdx, a._type, 1);		// in this pipeline, we always take "point" input -- ie, one primitive input per invocation
				} else {
					Internal::TryWriteGSSystemInput(writerHelper, a._semantic, a._semanticIdx);
				}
			}

			for (auto& step:gsSteps)
				if (step._implementsHash == "SV_SpriteGSPredicate"_h) {
					step._enabled = true;		// force it on
					writerHelper.WriteGSPredicateCall(step._name, *step._signature);
				} else if (step._enabled)
					writerHelper.WriteCall(step._name, *step._signature);

			for (const auto& a:psEntryAttributes) {
				if (XlBeginsWith(a._semantic, "SV_") && !XlEqString(a._semantic, "SV_Position")) continue;

				// If the writer helper never actually got anything for this semantic, it will not become an output
				if (writerHelper.HasAttributeFor(a._semantic, a._semanticIdx))
					writerHelper.WriteOutputParameter(a._semantic, a._semanticIdx, a._type);	// early cast to type expected by gs
			}

			// GS signature isn't strictly the signature of a particular function, but contains the members of the
			// vertex input and output structures
			gsSignature = writerHelper.WriteGSFragment_PointInput(gs, "GSEntry", gsPrimitiveVertexCount);
		}

		{
			Internal::FragmentWriter writerHelper;
			for (const auto& a:psEntryAttributes) {
				auto gsin = std::find_if(b2e(gsSignature.GetParameters()),
					[&a](const auto&q) { return Internal::CompareSemantic(a, q); });
				if (gsin != gsSignature.GetParameters().end()) {
					writerHelper.WriteInputParameter(a._semantic, a._semanticIdx, a._type);
				} else {
					Internal::TryWritePSSystemInput(writerHelper, a._semantic, a._semanticIdx);
				}
			}

			std::vector<Internal::WorkingAttribute> psOutputAttributes;
			for (const auto& step:psSteps)
				if (step._enabled) {
					writerHelper.WriteCall(step._name, *step._signature);

					// any SV_ values that are actually written one of the patches are considered
					// outputs of the final fragment shader
					for (const auto& p:step._signature->GetParameters()) {
						if (p._direction != GraphLanguage::ParameterDirection::Out) continue;
						if (!XlBeginsWith(p._semantic.AsStringSection(), "SV_")) continue;
						auto existing = Internal::Find(psOutputAttributes, Internal::SplitSemanticAndIdx(p._semantic));
						if (existing != psOutputAttributes.end()) {
							existing->_type = p._type;
						} else {
							psOutputAttributes.emplace_back(Internal::MakeWorkingAttribute(p));
						}
					}
				}

			for (const auto& a:psOutputAttributes)
				if (writerHelper.HasAttributeFor(a._semantic, a._semanticIdx))
					writerHelper.WriteOutputParameter(a._semantic, a._semanticIdx, a._type);

			ps << "#if !defined(NOEARLYDEPTHSTENCIL) || !NOEARLYDEPTHSTENCIL" << std::endl << "[earlydepthstencil]" << std::endl << "#endif" << std::endl;
			psSignature = writerHelper.WriteFragment(ps, "PSEntry");
		}

		PatchDelegateOutput vsOutput, gsOutput, psOutput;
		vsOutput._stage = ShaderStage::Vertex;
		vsOutput._resource._postPatchesFragments.emplace_back(s_vsSystemPatches);
		vsOutput._resource._postPatchesFragments.emplace_back(vs.str());
		vsOutput._resource._entrypoint._entryPoint = "VSEntry";
		vsOutput._resource._entrypoint._shaderModel = s_SMVS;
		vsOutput._entryPointSignature = std::make_unique<GraphLanguage::NodeGraphSignature>(vsSignature);
		for (auto& s:vsSteps) if (s._enabled && s._patchCodeForExpansions && s._patchCodeForExpansions != ~0ull) vsOutput._resource._patchCollectionExpansions.emplace_back(s._patchCodeForExpansions);

		gsOutput._stage = ShaderStage::Geometry;
		gsOutput._resource._postPatchesFragments.emplace_back(s_gsSpriteSystemPatches);
		gsOutput._resource._postPatchesFragments.emplace_back(gs.str());
		gsOutput._resource._entrypoint._entryPoint = "GSEntry";
		gsOutput._resource._entrypoint._shaderModel = s_SMGS;
		for (auto& s:gsSteps) if (s._enabled && s._patchCodeForExpansions && s._patchCodeForExpansions != ~0ull) gsOutput._resource._patchCollectionExpansions.emplace_back(s._patchCodeForExpansions);

		psOutput._stage = ShaderStage::Pixel;
		psOutput._resource._postPatchesFragments.emplace_back(ps.str());
		psOutput._resource._entrypoint._entryPoint = "PSEntry";
		psOutput._resource._entrypoint._shaderModel = s_SMPS;
		psOutput._entryPointSignature = std::make_unique<GraphLanguage::NodeGraphSignature>(psSignature);
		for (auto& s:psSteps) if (s._enabled && s._patchCodeForExpansions && s._patchCodeForExpansions != ~0ull) psOutput._resource._patchCollectionExpansions.emplace_back(s._patchCodeForExpansions);

#if XLE_SPRITE_TECHNIQUE_LOG_SHADERS
		std::cout << "----- VS ----" << std::endl;
		std::cout << vs.str() << std::endl;
		std::cout << "----- GS ----" << std::endl;
		std::cout << gs.str() << std::endl;
		std::cout << "----- PS ----" << std::endl;
		std::cout << ps.str() << std::endl;
#endif

		std::vector<PatchDelegateOutput> result;
		result.emplace_back(std::move(vsOutput));
		result.emplace_back(std::move(psOutput));
		result.emplace_back(std::move(gsOutput));
		return result;
	}


///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

	std::vector<PatchDelegateOutput> BuildAutoPipeline(IteratorRange<const PatchDelegateInput*> patches, IteratorRange<const uint64_t*> iaAttributes)
	{
		std::vector<Internal::WorkingAttribute> psEntryAttributes, gsEntryAttributes, vsEntryAttributes;
		auto vsSystemPatchesParse = ShaderSourceParser::ParseHLSL(s_vsSystemPatches);
		auto gsSystemPatchesParse = ShaderSourceParser::ParseHLSL(s_gsTriangleSystemPatches);
		std::vector<PatchDelegateInput> vsSystemPatches, gsSystemPatches, psSystemPatches;
		for (const auto& patch:vsSystemPatchesParse._functions) vsSystemPatches.emplace_back(PatchDelegateInput{patch.first.AsString(), &patch.second});
		for (const auto& patch:gsSystemPatchesParse._functions) gsSystemPatches.emplace_back(PatchDelegateInput{patch.first.AsString(), &patch.second});

		std::vector<Internal::FragmentArranger::Step> psSteps, gsSteps, vsSteps;
		{
			{
				Internal::FragmentArranger arranger;
				arranger.AddFragmentOutput(Internal::WorkingAttribute{"SV_Target", 0, "float4"});		// todo -- typing on this
				bool atLeastOnePSStep = false;
				for (unsigned ep=0; ep<patches.size(); ++ep) {
					if (patches[ep]._implementsHash == "SV_AutoPS"_h) {
						arranger.AddStep(patches[ep]._name, *patches[ep]._signature, patches[ep]._implementsHash);
						atLeastOnePSStep = true;
					} else if (patches[ep]._implementsHash == "SV_SystemPS"_h) {
						psSystemPatches.emplace_back(patches[ep]);
					}
				}
				if (!atLeastOnePSStep)
					Throw(std::runtime_error("Cannot generate auto pipeline because we must have at least one SV_AutoPS entrypoint"));

				if (!psSystemPatches.empty())
					Internal::ConnectSystemPatches(
						arranger, psSystemPatches,
						[&iaAttributes, patches](StringSection<> semantic, unsigned semanticIdx) {
							auto ia = std::find(b2e(iaAttributes), Hash64(semantic)+semanticIdx);
							if (ia != iaAttributes.end()) return true;
							return Internal::IsPSInputSystemAttributes(semantic, semanticIdx)
								|| Internal::VSCanProvideAttribute(patches, semantic, semanticIdx)
								|| Internal::GSCanProvideAttribute(patches, semantic, semanticIdx);
						});

				psEntryAttributes = arranger.RebuildInputAttributes();
				Internal::AddPSInputSystemAttributes(psEntryAttributes);
				psSteps = std::move(arranger._steps);
			}

			{
				Internal::FragmentArranger arranger;
				for (auto& a:psEntryAttributes) arranger.AddFragmentOutput(a);

				for (unsigned ep=0; ep<patches.size(); ++ep) {
					if (patches[ep]._implementsHash == "SV_AutoGS"_h) {
						arranger.AddStep(patches[ep]._name, *patches[ep]._signature, patches[ep]._implementsHash);
					} else if (patches[ep]._implementsHash == "SV_SystemGS"_h) {
						gsSystemPatches.emplace_back(patches[ep]);
					}
				}

				Internal::ConnectSystemPatches(
					arranger, gsSystemPatches,
					[patches](StringSection<> semantic, unsigned semanticIdx) {
						return Internal::IsGSInputSystemAttributes(semantic, semanticIdx)
							|| Internal::VSCanProvideAttribute(patches, semantic, semanticIdx);
					});

				gsEntryAttributes = arranger.RebuildInputAttributes();
				gsSteps = std::move(arranger._steps);

				// In the GS case, the semantic index is often used to represents the vertex index; so there can be some ambiguity, unless
				// we remove input attributes other than semantic idx == 0
				gsEntryAttributes.erase(
					std::remove_if(b2e(gsEntryAttributes), [](const auto &a) { return a._semanticIdx != 0; }),
					gsEntryAttributes.end());
			}

			{
				Internal::FragmentArranger arranger;
				for (auto& a:psEntryAttributes) arranger.AddFragmentOutput(a);
				for (auto& a:gsEntryAttributes) arranger.AddFragmentOutput(a);

				for (unsigned ep=0; ep<patches.size(); ++ep)
					if (patches[ep]._implementsHash == "SV_AutoVS"_h) {
						arranger.AddStep(patches[ep]._name, *patches[ep]._signature, patches[ep]._implementsHash);
					} else if (patches[ep]._implementsHash == "SV_SystemVS"_h) {
						vsSystemPatches.emplace_back(patches[ep]);
					}

				Internal::ConnectSystemPatches(
					arranger, vsSystemPatches,
					[&iaAttributes](StringSection<> semantic, unsigned semanticIdx) {
						auto ia = std::find(b2e(iaAttributes), Hash64(semantic)+semanticIdx);
						if (ia != iaAttributes.end()) return true;
						return Internal::IsVSInputSystemAttributes(semantic, semanticIdx);
					});
				
				vsEntryAttributes = arranger.RebuildInputAttributes();
				vsSteps = std::move(arranger._steps);
			}
		}

		// Now we have the work through in the opposite direction. We will build the actual fragment function that
		// should perform all of the steps
		//
		// During this phase, we may also need to generate some custom patches for system values and required transformations
		std::stringstream vs, gs, ps;
		GraphLanguage::NodeGraphSignature vsSignature, gsSignature, psSignature;
		bool gsEnabled = false;

		{
			Internal::FragmentWriter writerHelper;
			for (const auto& a:vsEntryAttributes) {
				auto ia = std::find(b2e(iaAttributes), Hash64(a._semantic)+a._semanticIdx);
				if (ia != iaAttributes.end()) {
					writerHelper.WriteInputParameter(a._semantic, a._semanticIdx, a._type);
				} else {
					Internal::TryWriteVSSystemInput(writerHelper, a._semantic, a._semanticIdx);
				}
			}

			for (const auto& step:vsSteps)
				if (step._enabled)
					writerHelper.WriteCall(step._name, *step._signature);

			for (const auto& a:psEntryAttributes) {
				if (XlBeginsWith(a._semantic, "SV_") && !XlEqString(a._semantic, "SV_Position")) continue;

				// If the writer helper never actually got anything for this semantic, it will not become an output
				if (writerHelper.HasAttributeFor(a._semantic, a._semanticIdx))
					writerHelper.WriteOutputParameter(a._semantic, a._semanticIdx, a._type);	// early cast to type expected by gs
			}

			for (const auto& a:gsEntryAttributes) {
				if (XlBeginsWith(a._semantic, "SV_") && !XlEqString(a._semantic, "SV_Position")) continue;

				// If the writer helper never actually got anything for this semantic, it will not become an output
				if (writerHelper.HasAttributeFor(a._semantic, a._semanticIdx))
					writerHelper.WriteOutputParameter(a._semantic, a._semanticIdx, a._type);	// early cast to type expected by gs
			}

			vsSignature = writerHelper.WriteFragment(vs, "VSEntry");
		}

		{
			const unsigned gsPrimitiveVertexCount = 3;		// always going through WriteGSFragment_TriangleInput path here

			Internal::FragmentWriter writerHelper;
			for (const auto& a:gsEntryAttributes) {
				auto gsin = std::find_if(b2e(vsSignature.GetParameters()), [&a](const auto&q) { return Internal::CompareSemantic(a, q); });
				if (gsin != vsSignature.GetParameters().end()) {
					writerHelper.WriteGSInputParameter(a._semantic, a._semanticIdx, a._type, gsPrimitiveVertexCount);
				} else {
					Internal::TryWriteGSSystemInput(writerHelper, a._semantic, a._semanticIdx);
				}
			}

			for (auto& step:gsSteps)
				if (step._enabled) {
					writerHelper.WriteCall(step._name, *step._signature);
					gsEnabled = true;
				}

			if (gsEnabled) {
				for (const auto& a:psEntryAttributes) {
					if (XlBeginsWith(a._semantic, "SV_") && !XlEqString(a._semantic, "SV_Position")) continue;

					// If the writer helper never actually got anything for this semantic, it will not become an output
					if (writerHelper.HasAttributeFor(a._semantic, a._semanticIdx))
						writerHelper.WriteOutputParameter(a._semantic, a._semanticIdx, a._type);	// early cast to type expected by gs
				}

				// GS signature isn't strictly the signature of a particular function, but contains the members of the
				// vertex input and output structures
				gsSignature = writerHelper.WriteGSFragment_TriangleInput(gs, "GSEntry");
			}
		}

		{
			Internal::FragmentWriter writerHelper;
			for (const auto& a:psEntryAttributes) {
				if (!gsEnabled) {
					auto vsin = std::find_if(b2e(vsSignature.GetParameters()), [&a](const auto&q) { return Internal::CompareSemantic(a, q); });
					if (vsin != vsSignature.GetParameters().end()) {
						writerHelper.WriteInputParameter(a._semantic, a._semanticIdx, a._type);
						continue;
					}
				} else {
					auto gsin = std::find_if(b2e(gsSignature.GetParameters()), [&a](const auto&q) { return Internal::CompareSemantic(a, q); });
					if (gsin != gsSignature.GetParameters().end()) {
						writerHelper.WriteInputParameter(a._semantic, a._semanticIdx, a._type);
						continue;
					}
				}

				Internal::TryWritePSSystemInput(writerHelper, a._semantic, a._semanticIdx);
			}

			std::vector<Internal::WorkingAttribute> psOutputAttributes;
			for (const auto& step:psSteps)
				if (step._enabled) {
					writerHelper.WriteCall(step._name, *step._signature);

					// any SV_ values that are actually written one of the patches are considered
					// outputs of the final fragment shader
					for (const auto& p:step._signature->GetParameters()) {
						if (p._direction != GraphLanguage::ParameterDirection::Out) continue;
						if (!XlBeginsWith(p._semantic.AsStringSection(), "SV_")) continue;
						auto existing = Internal::Find(psOutputAttributes, Internal::SplitSemanticAndIdx(p._semantic));
						if (existing != psOutputAttributes.end()) {
							existing->_type = p._type;
						} else {
							psOutputAttributes.emplace_back(Internal::MakeWorkingAttribute(p));
						}
					}
				}

			for (const auto& a:psOutputAttributes)
				if (writerHelper.HasAttributeFor(a._semantic, a._semanticIdx))
					writerHelper.WriteOutputParameter(a._semantic, a._semanticIdx, a._type);

			ps << "#if !defined(NOEARLYDEPTHSTENCIL) || !NOEARLYDEPTHSTENCIL" << std::endl << "[earlydepthstencil]" << std::endl << "#endif" << std::endl;
			psSignature = writerHelper.WriteFragment(ps, "PSEntry");
		}

		PatchDelegateOutput vsOutput, gsOutput, psOutput;
		vsOutput._stage = ShaderStage::Vertex;
		vsOutput._resource._postPatchesFragments.emplace_back(s_vsSystemPatches);
		vsOutput._resource._postPatchesFragments.emplace_back(vs.str());
		vsOutput._resource._entrypoint._entryPoint = "VSEntry";
		vsOutput._resource._entrypoint._shaderModel = s_SMVS;
		vsOutput._entryPointSignature = std::make_unique<GraphLanguage::NodeGraphSignature>(vsSignature);
		for (auto& s:vsSteps) if (s._enabled && s._patchCodeForExpansions && s._patchCodeForExpansions != ~0ull) vsOutput._resource._patchCollectionExpansions.emplace_back(s._patchCodeForExpansions);

		if (gsEnabled) {
			gsOutput._stage = ShaderStage::Geometry;
			gsOutput._resource._postPatchesFragments.emplace_back(s_gsTriangleSystemPatches);
			gsOutput._resource._postPatchesFragments.emplace_back(gs.str());
			gsOutput._resource._entrypoint._entryPoint = "GSEntry";
			gsOutput._resource._entrypoint._shaderModel = s_SMGS;
			for (auto& s:gsSteps) if (s._enabled && s._patchCodeForExpansions && s._patchCodeForExpansions != ~0ull) gsOutput._resource._patchCollectionExpansions.emplace_back(s._patchCodeForExpansions);
		}

		psOutput._stage = ShaderStage::Pixel;
		psOutput._resource._postPatchesFragments.emplace_back(ps.str());
		psOutput._resource._entrypoint._entryPoint = "PSEntry";
		psOutput._resource._entrypoint._shaderModel = s_SMPS;
		psOutput._entryPointSignature = std::make_unique<GraphLanguage::NodeGraphSignature>(psSignature);
		for (auto& s:psSteps) if (s._enabled && s._patchCodeForExpansions && s._patchCodeForExpansions != ~0ull) psOutput._resource._patchCollectionExpansions.emplace_back(s._patchCodeForExpansions);

#if XLE_SPRITE_TECHNIQUE_LOG_SHADERS
		std::cout << "----- VS ----" << std::endl;
		std::cout << vs.str() << std::endl;
		std::cout << "----- GS ----" << std::endl;
		std::cout << gs.str() << std::endl;
		std::cout << "----- PS ----" << std::endl;
		std::cout << ps.str() << std::endl;
#endif

		std::vector<PatchDelegateOutput> result;
		result.emplace_back(std::move(vsOutput));
		result.emplace_back(std::move(psOutput));
		if (gsEnabled) result.emplace_back(std::move(gsOutput));
		return result;
	}

}}
