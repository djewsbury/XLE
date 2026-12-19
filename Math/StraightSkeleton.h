// Distributed under the MIT License (See
// accompanying file "LICENSE" or the website
// http://www.opensource.org/licenses/mit-license.php)

#pragma once

#include "../Math/Vector.h"
#include "../Utility/IteratorUtils.h"
#include <vector>
#include <limits>
#include <memory>
#include <optional>

namespace XLEMath
{
	//
	//	In our coordinate system, Y is up the page		 (see SPACE_HANDINESS_CLOCKWISE in StraightSkeleton_Internal.h"
	//
	//		^ +Y
	//		|
	//		|
	//		---------> +X
	//
	// counter clockwise order input loop
	// positive inset values represents moving inwards into the polygon
	//
	//						^
	//						| positive direction of travel (inward) as per counter clockwise ordering
	//						|
	//		tail >-----------------------> head
	//
	// on initializing a loop:
	//
	//						   ^
	//		(inside face)	   |	  (outside face)
	//				N-1		   |		0
	//						   ^
	//		N-1 >------------> 0 >------------> 1
	//

	T1(Primitive) class StraightSkeleton
	{
	public:
		enum class EdgeType { VertexPath, Wavefront, OriginalBoundary };
		struct Edge { unsigned _head; unsigned _tail; EdgeType _type; };

		size_t _boundaryPointCount = 0;
		std::vector<Vector3T<Primitive>> _steinerVertices;
		using EdgeSet = std::vector<Edge>;
		EdgeSet _edges;
		std::vector<EdgeSet> _edgesByFace;

		std::vector<unsigned> WavefrontLoops() const;					// vertex count, index0, index1, index2, ..., vertex count, index0, index, ....
		std::vector<unsigned> VertexLoopsForFace(unsigned) const;		// vertex count, index0, index1, index2, ..., vertex count, index0, index, ....
		Primitive LastEventTime() const;
	};

	T1(Primitive) class StraightSkeletonGraph;

	T1(Primitive) class StraightSkeletonCalculator
	{
	public:
		void AddLoop(IteratorRange<const Vector2T<Primitive>*> vertices);
		void AddLoop(size_t count, const Primitive xComponents[], const Primitive yComponents[], size_t byteStride);

		StraightSkeleton<Primitive> Calculate(Primitive maxInset = std::numeric_limits<Primitive>::max());

		StraightSkeletonCalculator();
		~StraightSkeletonCalculator();
	private:
		std::unique_ptr<StraightSkeletonGraph<Primitive>> _graph;
	};

	enum class PolygonLoopProblem
	{
		TooFewVertices,
		CollinearCorner,
		DuplicateVertex,
		EdgeCrossing,
		VertexOnEdge,
		CollinearEdgeOverlap
	};

	struct PolygonLoopProblemInfo { PolygonLoopProblem _problem; unsigned _vertices[4]; };

	/// <summary>Test if a given polygon is valid for generating a straight skeleton</summary>
	/// Some polygon inputs will not generate a valid straight skeleton. This include cases such as
	///  * input edges cross over other edges
	///	 * colinear adjacent edges
	///  * duplicated vertices
	///  * a vertex touching (or nearly touching) another edge
	/// This will check for cases like this and will return a PolygonLoopProblemInfo if the loop is not valid
	/// If there are multiple problems, only the first discovered problem is returned
	T1(Primitive) std::optional<PolygonLoopProblemInfo> ValidatePolygonLoop(IteratorRange<const Vector2T<Primitive>*> vertices);
}
