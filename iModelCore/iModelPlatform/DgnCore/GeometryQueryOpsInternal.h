/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#pragma once

#include "GeometryQueryOps.h"
#include <cmath>

BEGIN_BENTLEY_DGN_NAMESPACE

namespace GeometryQuery {

inline bool IsFiniteNonNegative(double v) {return std::isfinite(v) && v >= 0.0;}
inline bool IsFinitePositive(double v) {return std::isfinite(v) && v > 0.0;}

inline bool CheckInterrupt(InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    if (isInterrupted && isInterrupted())
        {
        err = "Geometry operation interrupted.";
        return false;
        }
    return true;
    }

// References part-local geometry plus its instance transform instead of copying vertices.
struct ResolvedEntryRef
{
    PreparedEntry const* m_entry     = nullptr;
    Transform            m_transform = Transform::FromIdentity();
    bool                 m_isPart    = false;
    DRange3d             m_worldBox  = DRange3d::NullRange();
    bool                 m_hasBox    = false;
};

bool CollectResolvedEntries(PreparedGeometry const&, bvector<ResolvedEntryRef>&, InterruptCheck const&, Utf8StringR err);
size_t CountCurveVectorPoints(CurveVectorCR);
double PointToSegmentDistance3d(DPoint3dCR p, DPoint3dCR a, DPoint3dCR b);
double SegmentToSegmentDistance3d(DPoint3dCR a0, DPoint3dCR a1, DPoint3dCR b0, DPoint3dCR b1);

bool ComputeEffectiveChordTolerance(double worldChordTol, TransformCR partXform, bool isPart, DRange3dCR localRange,
    bool isSurfaceOrSolid, double& outLocalTol, Utf8StringR err);
bool FacetSolidPrimitiveAtLocalOrigin(ISolidPrimitiveCR, DRange3dCR, IFacetOptionsR, bool attemptCompressIfUnclosed, PolyfaceHeaderPtr&);
bool FacetSurfaceAtLocalOrigin(MSBsplineSurfaceCR, DRange3dCR, IFacetOptionsR, PolyfaceHeaderPtr&);
bool FacetRegionAtLocalOrigin(CurveVectorCR, DRange3dCR, IFacetOptionsR, PolyfaceHeaderPtr&);
bool FacetBRepAtLocalOrigin(IBRepEntityR, DRange3dCR, IFacetOptionsCR, bool attemptCompressIfUnclosed, bool retryFinerIfSolidUnclosed, PolyfaceHeaderPtr&);
Transform ComputeBRepTotalTransform(ResolvedEntryRef const&);
bool RestoreBRepForEntry(ResolvedEntryRef const&, IBRepEntityPtr&, Utf8StringR err);

bool HasTransverseIntersectionSegment(bvector<DSegment3dSizeSize> const&, DSegment3d* witness = nullptr);
bool CollectConnectedShellRepresentatives(PolyfaceQueryCR, bvector<DPoint3d>& outReps, InterruptCheck const&, Utf8StringR err);
bool IsPointStrictlyInsideClosedMesh(DPoint3dCR, PolyfaceQueryCR, PolyfaceIndexedHeapRangeTree*, bool& outInside, InterruptCheck const&, Utf8StringR err, bool requireBidirectional = false);

} // namespace GeometryQuery

END_BENTLEY_DGN_NAMESPACE
