/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#pragma once

#include "GeometryQueryValue.h"
#include <optional>

BEGIN_BENTLEY_DGN_NAMESPACE

namespace GeometryQuery {

namespace Tolerance {
inline constexpr double Distance = 1.0e-9;        // Query coordinate units
inline constexpr double ProjectedArea = 1.0e-12; // Square units
inline constexpr double Volume = 1.0e-12;        // Cubic units
inline constexpr double Determinant = 1.0e-12;
inline constexpr double Scale = 1.0e-12;
inline constexpr double ParallelSine = 1.0e-12;
inline constexpr double RelativeArea = 1.0e-7;
inline constexpr double RayHit = 1.0e-7;
inline constexpr double BRepPropertyRelative = 1.0e-6;
inline constexpr double MinCurveChordRatio = 1.0e-9;
inline constexpr double MinSurfaceChordRatio = 1.0e-6;

inline double Fraction(double length) {return Distance / length;}

inline double NearestCutoff(double distance)
    {
    // A snapped zero can still tie a closer element with a smaller ID.
    return distance == 0.0 ? Distance : distance + 1.0e-12;
    }
} // namespace Tolerance

inline bool TransformRange3d(TransformCR transform, DRange3dCR inRange, DRange3dR outRange)
    {
    if (transform.IsIdentity())
        outRange = inRange;
    else
        transform.Multiply(outRange, inRange);
    return !outRange.IsNull();
    }

inline Transform FlattenXYTransform()
    {
    return Transform::FromRowValues(
        1.0, 0.0, 0.0, 0.0,
        0.0, 1.0, 0.0, 0.0,
        0.0, 0.0, 0.0, 0.0);
    }

//=======================================================================================
// Pure, stateless, interruptible geometry operations over PreparedGeometry / GeometryQueryValue.
// Every function validates frame compatibility, coordinate dimension, and representation rules
// strictly without silent approximation or hidden fallback.
//=======================================================================================

//! Compute exact minimum distance between two 3D axis-aligned bounding boxes (0 if overlapping/touching).
double BoxDistance3d(DRange3dCR a, DRange3dCR b);

//! Compute exact minimum XY distance between two axis-aligned bounding boxes (0 if overlapping/touching in XY).
double BoxDistance2d(DRange3dCR a, DRange3dCR b);

//! Verify two geometry values belong to the same coordinate frame; returns actionable error on mismatch.
bool ValidateSameFrame(GeometryFrame const& a, GeometryFrame const& b, Utf8StringR err);

//! Explicitly associate an unframed (or already matching) geometry value with a named frame ("spatial3d", "model3d:<id>", "model2d:<id>").
bool AssociateFrame(GeometryQueryValue const& input, Utf8StringCR frameIdStr, GeometryQueryValue& outValue, Utf8StringR err);

//! Explicit conversion to OGC Simple Features ("exact"/"lossless", "linearize", or "footprint").
bool ConvertToOgc(
    PreparedGeometry const& input,
    Utf8StringCR representation,
    double chordTolerance,
    GeometryQueryValue& outValue,
    InterruptCheck const& isInterrupted,
    Utf8StringR err);

//! Explicit 2D XY occupied-area footprint projection (preserves holes via AreaUnion; never returns a bbox).
bool ComputeFootprint(
    PreparedGeometry const& input,
    double chordTolerance,
    GeometryQueryValue& outValue,
    InterruptCheck const& isInterrupted,
    Utf8StringR err);

//! Explicit boundary tessellation into Polyface entries with user-supplied positive chordTolerance.
bool TessellateGeometry(
    PreparedGeometry const& input,
    double chordTolerance,
    GeometryQueryValue& outValue,
    InterruptCheck const& isInterrupted,
    Utf8StringR err);

// --- 2D OGC Predicates & Metrics (strict XY semantics) ---

bool ValidateOgc2dQueryGeometry(PreparedGeometry const& geom, Utf8CP opName, InterruptCheck const& isInterrupted, Utf8StringR err);
bool OgcDistance2d(PreparedGeometry const& a, PreparedGeometry const& b, std::optional<double>& outDist, InterruptCheck const& isInterrupted, Utf8StringR err);
bool OgcDWithin2d(PreparedGeometry const& a, PreparedGeometry const& b, double maxDistance, bool& outResult, InterruptCheck const& isInterrupted, Utf8StringR err);
bool OgcIntersects2d(PreparedGeometry const& a, PreparedGeometry const& b, bool& outResult, InterruptCheck const& isInterrupted, Utf8StringR err);
bool OgcContains2d(PreparedGeometry const& a, PreparedGeometry const& b, bool& outResult, InterruptCheck const& isInterrupted, Utf8StringR err);
bool OgcWithin2d(PreparedGeometry const& a, PreparedGeometry const& b, bool& outResult, InterruptCheck const& isInterrupted, Utf8StringR err);
bool OgcLength2d(PreparedGeometry const& a, double& outLength, InterruptCheck const& isInterrupted, Utf8StringR err);
bool OgcArea2d(PreparedGeometry const& a, double& outArea, InterruptCheck const& isInterrupted, Utf8StringR err);
bool OgcCentroid2d(PreparedGeometry const& a, GeometryQueryValue& outValue, InterruptCheck const& isInterrupted, Utf8StringR err);
bool OgcConvexHull2d(PreparedGeometry const& a, GeometryQueryValue& outValue, InterruptCheck const& isInterrupted, Utf8StringR err);
bool OgcLineLocatePoint2d(PreparedGeometry const& line, PreparedGeometry const& point, std::optional<double>& outFraction, InterruptCheck const& isInterrupted, Utf8StringR err);
bool OgcLineInterpolatePoint(PreparedGeometry const& line, double fraction, GeometryQueryValue& outValue, InterruptCheck const& isInterrupted, Utf8StringR err);
bool OgcIntersection2d(PreparedGeometry const& a, PreparedGeometry const& b, GeometryQueryValue& outValue, InterruptCheck const& isInterrupted, Utf8StringR err);
bool OgcDifference2d(PreparedGeometry const& a, PreparedGeometry const& b, GeometryQueryValue& outValue, InterruptCheck const& isInterrupted, Utf8StringR err);
bool OgcUnion2d(PreparedGeometry const& a, PreparedGeometry const& b, GeometryQueryValue& outValue, InterruptCheck const& isInterrupted, Utf8StringR err);
bool OgcBuffer2d(PreparedGeometry const& a, double distance, double chordToleranceOrZero, GeometryQueryValue& outValue, InterruptCheck const& isInterrupted, Utf8StringR err);
bool OgcTransform(PreparedGeometry const& a, BeSQLite::DbR db, std::optional<int32_t> targetSrid, bool targetSpatial3d, GeometryQueryValue& outValue, InterruptCheck const& isInterrupted, Utf8StringR err);

// --- 3D OGC Predicates & Metrics (true XYZ semantics; rejects mixed 2D/3D missing Z) ---

bool ValidateOgc3dQueryGeometry(PreparedGeometry const& geom, Utf8CP opName, InterruptCheck const& isInterrupted, Utf8StringR err);
bool Ogc3DDistance(PreparedGeometry const& a, PreparedGeometry const& b, std::optional<double>& outDist, InterruptCheck const& isInterrupted, Utf8StringR err);
bool Ogc3DDWithin(PreparedGeometry const& a, PreparedGeometry const& b, double maxDistance, bool& outResult, InterruptCheck const& isInterrupted, Utf8StringR err);
bool Ogc3DIntersects(PreparedGeometry const& a, PreparedGeometry const& b, bool& outResult, InterruptCheck const& isInterrupted, Utf8StringR err);
bool Ogc3DLength(PreparedGeometry const& a, double& outLength, InterruptCheck const& isInterrupted, Utf8StringR err);

// --- Strict Native Engineering Solid Operations (iModel_*) ---

bool NativeIsSolid(PreparedGeometry const& input, bool& outIsSolid, InterruptCheck const& isInterrupted, Utf8StringR err);
bool NativeIsSolidMode(PreparedGeometry const& input, Utf8StringCR mode, bool& outIsSolid, InterruptCheck const& isInterrupted, Utf8StringR err);
bool NativeIsOgc(PreparedGeometry const& input, bool& outIsOgc, InterruptCheck const& isInterrupted, Utf8StringR err);
bool NativeEntryCount(PreparedGeometry const& input, size_t& outCount, InterruptCheck const& isInterrupted, Utf8StringR err);
bool NativeCanFootprint(PreparedGeometry const& input, bool& outCanFootprint, InterruptCheck const& isInterrupted, Utf8StringR err);
bool NativeVolume(PreparedGeometry const& input, double& outVolume, InterruptCheck const& isInterrupted, Utf8StringR err);
bool NativeSurfaceArea(PreparedGeometry const& input, double& outArea, InterruptCheck const& isInterrupted, Utf8StringR err);
bool NativeSolidDistance(PreparedGeometry const& a, PreparedGeometry const& b, double maxCutoffOrNeg, std::optional<double>& outDist, InterruptCheck const& isInterrupted, Utf8StringR err);
bool NativeSolidIntersects(PreparedGeometry const& a, PreparedGeometry const& b, bool& outResult, InterruptCheck const& isInterrupted, Utf8StringR err);
bool NativeSolidDWithin(PreparedGeometry const& a, PreparedGeometry const& b, double maxDistance, bool& outResult, InterruptCheck const& isInterrupted, Utf8StringR err);

enum class ConvexOperation { Contains, Within, PenetrationDepth, ClosestPoints };
bool EvaluateConvexPair(PreparedGeometry const&, PreparedGeometry const&, ConvexOperation, double& result,
    GeometryQueryValue& witnesses, InterruptCheck const&, Utf8StringR err);

// --- Explicit-Tolerance Mixed-Geometry 3D Distance (for GeomVLib.Nearest3d with chordTolerance) ---

struct General3dGeometrySet;
struct GeometryStreamCursorReader;
using General3dGeometrySetPtr = std::shared_ptr<General3dGeometrySet>;

bool PrepareGeneral3dGeometry(
    PreparedGeometry const& input,
    double chordTolerance,
    General3dGeometrySetPtr& outSet,
    bool& outHasAnyMath,
    InterruptCheck const& isInterrupted,
    Utf8StringR err,
    GeometryStreamCursorReader* reader = nullptr,
    DgnElementId elementId = DgnElementId());

bool ComputeGeneral3dDistance(
    General3dGeometrySet const& a,
    General3dGeometrySet const& b,
    double maxCutoffOrNeg,
    std::optional<double>& outDist,
    InterruptCheck const& isInterrupted,
    Utf8StringR err);

bool ComputeGeneral2dDistance(
    General3dGeometrySet const& a,
    General3dGeometrySet const& b,
    double maxCutoffOrNeg,
    std::optional<double>& outDist,
    InterruptCheck const& isInterrupted,
    Utf8StringR err);

// --- Ray & Corridor Discovery Helpers (for GeomVLib.RayHits and GeomVLib.Corridor) ---

struct RayAabbQuery
{
    DPoint3d m_origin;
    DPoint3d m_target;
};

struct CorridorAabbHeader
{
    double   m_radius     = 0.0;
    uint32_t m_pointCount = 0;
    uint32_t m_reserved   = 0;
    DRange3d m_overallBox = DRange3d::NullRange();
};

//! Exact Kay-Kajiya slab intersection test for segment P(t) = origin + t*(target - origin), t in [0, maxT].
//! On hit, writes entry parameter tMin clamped to [0, maxT].
bool SegmentIntersectsAabb(DPoint3dCR origin, DPoint3dCR target, DRange3dCR box, double maxT, double& outTMin);

//! Validate a framed 3D 2-point LineString ray segment and extract its endpoints and positive length.
bool ExtractRaySegment3d(
    PreparedGeometry const& input,
    DPoint3dR outOrigin,
    DPoint3dR outTarget,
    double& outLength,
    InterruptCheck const& isInterrupted,
    Utf8StringR err);

//! Find earliest intersection distance along ray segment [0, maxHitDist] against a General3dGeometrySet.
bool ComputeRayHitGeneral3d(
    DPoint3dCR origin,
    DPoint3dCR target,
    double rayLength,
    General3dGeometrySet const& targetSet,
    double maxHitDist,
    std::optional<double>& outHitDist,
    InterruptCheck const& isInterrupted,
    Utf8StringR err);

//! Extract a single continuous 3D centerline polyline and cumulative arc lengths from a linear geometry.
bool ExtractCorridorCenterline(
    PreparedGeometry const& input,
    double chordTolerance,
    bvector<DPoint3d>& outPoints,
    bvector<double>& outCumLen,
    DRange3dR outBox,
    InterruptCheck const& isInterrupted,
    Utf8StringR err);

//! Serialize centerline segments into a compact blob for iModel_spatial_corridor_aabb.
void BuildCorridorAabbBlob(
    bvector<DPoint3d> const& points,
    DRange3dCR overallBox,
    double radius,
    bvector<Byte>& outBlob);

//! Conservative check whether any centerline segment passes within radius (L-inf) of an AABB.
bool CorridorSegmentsIntersectAabb(
    bvector<DPoint3d> const& points,
    DRange3dCR overallBox,
    double radius,
    DRange3dCR nodeBox);

//! Compute minimum 3D distance (if <= maxRadius) and closest station along centerline to a target element.
bool ComputeCorridorClosest(
    bvector<DPoint3d> const& centerline,
    bvector<double> const& cumLen,
    DRange3dCR centerlineBox,
    General3dGeometrySet const& targetSet,
    double maxRadius,
    std::optional<double>& outDist,
    double& outStation,
    InterruptCheck const& isInterrupted,
    Utf8StringR err);

bool NativeGeneral3dDistance(
    PreparedGeometry const& a,
    PreparedGeometry const& b,
    double chordTolerance,
    double maxCutoffOrNeg,
    std::optional<double>& outDist,
    InterruptCheck const& isInterrupted,
    Utf8StringR err);

bool NativeGeneral3dIntersects(
    PreparedGeometry const& a,
    PreparedGeometry const& b,
    double chordTolerance,
    bool& outResult,
    InterruptCheck const& isInterrupted,
    Utf8StringR err);

bool NativeGeneral3dDWithin(
    PreparedGeometry const& a,
    PreparedGeometry const& b,
    double maxDistance,
    double chordTolerance,
    bool& outResult,
    InterruptCheck const& isInterrupted,
    Utf8StringR err);

//! Create a per-worker-thread RAII context for ConcurrentQuery worker threads that lazily installs
//! and deterministically tears down the read-only Parasolid worker error handler before thread exit.
std::shared_ptr<void> CreateGeometryQueryWorkerContext();

} // namespace GeometryQuery

END_BENTLEY_DGN_NAMESPACE
