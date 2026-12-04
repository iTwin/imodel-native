/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include "DgnPlatformInternal.h"
#include "GeometryQueryOps.h"
#include <algorithm>
#include <cmath>
#include <limits>

BEGIN_BENTLEY_DGN_NAMESPACE

namespace GeometryQuery {

namespace {

static constexpr double kGeomEps = 1.0e-9;

static bool IsFiniteNonNegative(double v)
    {
    return std::isfinite(v) && v >= 0.0;
    }

static bool IsFinitePositive(double v)
    {
    return std::isfinite(v) && v > 0.0;
    }

static bool CheckInterrupt(InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    if (isInterrupted && isInterrupted())
        {
        err = "Geometry operation interrupted.";
        return false;
        }
    return true;
    }

static bool TransformRange3d(TransformCR xform, DRange3dCR inRange, DRange3dR outRange)
    {
    if (inRange.IsNull())
        {
        outRange = DRange3d::NullRange();
        return false;
        }
    if (xform.IsIdentity())
        {
        outRange = inRange;
        return true;
        }
    DPoint3d corners[8];
    inRange.Get8Corners(corners);
    outRange = DRange3d::NullRange();
    for (int i = 0; i < 8; ++i)
        {
        DPoint3d p;
        xform.Multiply(p, corners[i]);
        outRange.Extend(p);
        }
    return !outRange.IsNull();
    }

static Transform FlattenXYTransform()
    {
    return Transform::FromRowValues(
        1.0, 0.0, 0.0, 0.0,
        0.0, 1.0, 0.0, 0.0,
        0.0, 0.0, 0.0, 0.0);
    }

static DPoint3d ToXY(DPoint3dCR p)
    {
    return DPoint3d::FromXYZ(p.x, p.y, 0.0);
    }

static double DistXY(DPoint3dCR a, DPoint3dCR b)
    {
    double dx = a.x - b.x;
    double dy = a.y - b.y;
    return std::sqrt(dx * dx + dy * dy);
    }

//=======================================================================================
// Resolved atomic entry reference: points to either a direct PreparedEntry (world space)
// or a part-local PreparedEntry + its instance transform (avoiding eager vertex copy).
//=======================================================================================
struct ResolvedEntryRef
{
    PreparedEntry const* m_entry     = nullptr;
    Transform            m_transform = Transform::FromIdentity();
    bool                 m_isPart    = false;
    DRange3d             m_worldBox  = DRange3d::NullRange();
    bool                 m_hasBox    = false;
};

static bool CollectResolvedEntries(
    PreparedGeometry const& prep,
    bvector<ResolvedEntryRef>& outRefs,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    outRefs.clear();
    size_t const n = prep.m_entries.size();
    for (size_t i = 0; i < n; ++i)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        PreparedEntry const& pe = prep.m_entries[i];
        if (pe.m_source->m_kind == EntryKind::PartInstance)
            {
            uint32_t partIdx = pe.m_source->m_partIndex;
            if (partIdx >= prep.m_parts.size())
                {
                err = "Invalid part index referenced by PartInstance.";
                return false;
                }
            PreparedPart const& part = prep.m_parts[partIdx];
            for (PreparedEntry const& child : part.m_entries)
                {
                ResolvedEntryRef ref;
                ref.m_entry = &child;
                ref.m_transform = pe.m_source->m_transform;
                ref.m_isPart = true;
                if (child.m_source->m_hasSubRange && !child.m_source->m_subRange.IsNull())
                    ref.m_hasBox = TransformRange3d(ref.m_transform, child.m_source->m_subRange, ref.m_worldBox);
                else if (pe.m_source->m_hasSubRange && !pe.m_source->m_subRange.IsNull())
                    {
                    ref.m_worldBox = pe.m_source->m_subRange;
                    ref.m_hasBox = true;
                    }
                outRefs.push_back(ref);
                if (outRefs.size() > kMaxEntriesPerValue)
                    {
                    err = "Expanded geometry entry count exceeds work budget.";
                    return false;
                    }
                }
            }
        else
            {
            ResolvedEntryRef ref;
            ref.m_entry = &pe;
            ref.m_transform = Transform::FromIdentity();
            ref.m_isPart = false;
            if (pe.m_source->m_hasSubRange && !pe.m_source->m_subRange.IsNull())
                {
                ref.m_worldBox = pe.m_source->m_subRange;
                ref.m_hasBox = true;
                }
            outRefs.push_back(ref);
            }
        }
    return true;
    }

//=======================================================================================
// OGC atomic shape extraction (strict lossless only — rejects solids/meshes/BReps/curves/text)
//=======================================================================================
enum class OgcAtomKind : uint8_t
{
    Point      = 1,
    LineString = 2,
    Polygon    = 3,
};

struct OgcAtom
{
    OgcAtomKind         m_kind = OgcAtomKind::Point;
    DRange3d            m_box  = DRange3d::NullRange();
    DPoint3d            m_point = DPoint3d::FromZero();
    bvector<DPoint3d>   m_linePoints;  // for LineString
    CurveVectorPtr      m_curveVector; // world-space 3D CurveVector (for LineString or Polygon)
    CurveVectorPtr      m_curveVectorXY; // Z=0 projection for 2D XY operations
};

static bool ExtractOgcAtoms(
    PreparedGeometry const& prep,
    Utf8CP opName,
    bvector<OgcAtom>& outAtoms,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    outAtoms.clear();
    if (prep.m_value.m_isEmpty)
        return true;

    bvector<ResolvedEntryRef> refs;
    if (!CollectResolvedEntries(prep, refs, isInterrupted, err))
        return false;

    Transform const flatten = FlattenXYTransform();

    for (ResolvedEntryRef const& ref : refs)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        EntryKind kind = ref.m_entry->m_source->m_kind;
        if (kind == EntryKind::SolidPrimitive || kind == EntryKind::Polyface || kind == EntryKind::BRepEntity || kind == EntryKind::BsplineSurface)
            {
            err.Sprintf("%s requires lossless OGC Simple Features geometry, but input contains %s. "
                        "Use iModel_solid_* for native solids, iModel_footprint(geom, tol) for XY footprints, "
                        "or iModel_to_ogc(geom, representation, tol) for explicit conversion.",
                opName, EntryKindToString(kind));
            return false;
            }
        if (kind == EntryKind::CurvePrimitive || kind == EntryKind::CurveVector)
            {
            err.Sprintf("%s requires linear OGC geometry, but input contains curved %s. "
                        "Use explicit iModel_to_ogc(geom, 'linearize', chordTolerance) or iModel_footprint(geom, chordTolerance).",
                opName, EntryKindToString(kind));
            return false;
            }
        if (kind == EntryKind::TextString || kind == EntryKind::Image)
            {
            err.Sprintf("%s cannot evaluate non-mathematical %s entry. Filter entries via GeomVLib.GeometryEntries.",
                opName, EntryKindToString(kind));
            return false;
            }

        IGeometryPtr geom = ref.m_entry->GetGeometry();
        if (!geom.IsValid())
            {
            err.Sprintf("%s encountered unreadable geometry entry.", opName);
            return false;
            }

        if (ref.m_isPart && !ref.m_transform.IsIdentity())
            {
            geom = geom->Clone();
            if (!geom.IsValid() || !geom->TryTransformInPlace(ref.m_transform))
                {
                err = "Failed to transform part entry geometry.";
                return false;
                }
            }

        if (kind == EntryKind::Point)
            {
            auto cp = geom->GetAsICurvePrimitive();
            DPoint3d pt;
            if (!cp.IsValid() || !TryExtractSinglePoint(*cp, pt))
                {
                err = "Malformed Point geometry entry.";
                return false;
                }
            OgcAtom atom;
            atom.m_kind = OgcAtomKind::Point;
            atom.m_point = pt;
            atom.m_box = DRange3d::From(pt);
            outAtoms.push_back(std::move(atom));
            }
        else if (kind == EntryKind::MultiPoint)
            {
            auto cp = geom->GetAsICurvePrimitive();
            bvector<DPoint3d> const* pts = cp.IsValid() ? cp->GetPointStringCP() : nullptr;
            if (pts == nullptr)
                {
                err = "Malformed MultiPoint geometry entry.";
                return false;
                }
            for (DPoint3dCR pt : *pts)
                {
                OgcAtom atom;
                atom.m_kind = OgcAtomKind::Point;
                atom.m_point = pt;
                atom.m_box = DRange3d::From(pt);
                outAtoms.push_back(std::move(atom));
                }
            }
        else if (kind == EntryKind::LineString)
            {
            OgcAtom atom;
            atom.m_kind = OgcAtomKind::LineString;
            if (geom->GetGeometryType() == IGeometry::GeometryType::CurvePrimitive)
                {
                auto cp = geom->GetAsICurvePrimitive();
                if (!TryExtractLineStringPoints(*cp, atom.m_linePoints) || atom.m_linePoints.size() < 2)
                    {
                    err = "Malformed LineString geometry entry.";
                    return false;
                    }
                atom.m_curveVector = CurveVector::CreateLinear(atom.m_linePoints, CurveVector::BOUNDARY_TYPE_Open);
                }
            else if (geom->GetGeometryType() == IGeometry::GeometryType::CurveVector)
                {
                auto cv = geom->GetAsCurveVector();
                if (!cv.IsValid() || !IsLinearCurveVector(*cv))
                    {
                    err = "Non-linear CurveVector encountered where linear LineString expected.";
                    return false;
                    }
                for (ICurvePrimitivePtr const& child : *cv)
                    {
                    bvector<DPoint3d> segPts;
                    if (!child.IsValid() || !TryExtractLineStringPoints(*child, segPts))
                        {
                        err = "Malformed linear CurveVector child.";
                        return false;
                        }
                    for (DPoint3dCR p : segPts)
                        {
                        if (atom.m_linePoints.empty() || atom.m_linePoints.back().Distance(p) > 0.0)
                            atom.m_linePoints.push_back(p);
                        }
                    }
                atom.m_curveVector = cv->Clone();
                }
            if (!atom.m_curveVector.IsValid() || atom.m_linePoints.size() < 2)
                {
                err = "LineString must contain at least 2 coordinates.";
                return false;
                }
            atom.m_curveVector->GetRange(atom.m_box);
            atom.m_curveVectorXY = atom.m_curveVector->Clone(flatten);
            outAtoms.push_back(std::move(atom));
            }
        else if (kind == EntryKind::Polygon)
            {
            auto cv = geom->GetAsCurveVector();
            if (!cv.IsValid() || !IsSingleOgcPolygonCurveVector(*cv))
                {
                err = "Malformed Polygon geometry entry.";
                return false;
                }
            OgcAtom atom;
            atom.m_kind = OgcAtomKind::Polygon;
            atom.m_curveVector = cv->Clone();
            atom.m_curveVector->GetRange(atom.m_box);
            atom.m_curveVectorXY = atom.m_curveVector->Clone(flatten);
            outAtoms.push_back(std::move(atom));
            }
        else
            {
            err.Sprintf("%s does not support entry type %s.", opName, EntryKindToString(kind));
            return false;
            }
        }
    return true;
    }

//=======================================================================================
// 2D XY Atom Primitives (exact Point / LineString / Polygon geometry math)
//=======================================================================================
static double PointToSegmentDistance2d(DPoint3dCR p, DPoint3dCR a, DPoint3dCR b)
    {
    double vx = b.x - a.x;
    double vy = b.y - a.y;
    double wx = p.x - a.x;
    double wy = p.y - a.y;
    double lenSq = vx * vx + vy * vy;
    double t = (lenSq > 0.0) ? std::clamp((wx * vx + wy * vy) / lenSq, 0.0, 1.0) : 0.0;
    double cx = a.x + t * vx;
    double cy = a.y + t * vy;
    double dx = p.x - cx;
    double dy = p.y - cy;
    return std::sqrt(dx * dx + dy * dy);
    }

static double PointToSegmentDistance3d(DPoint3dCR p, DPoint3dCR a, DPoint3dCR b)
    {
    DSegment3d seg = DSegment3d::From(a, b);
    DPoint3d closest;
    double param = 0.0;
    seg.ProjectPointBounded(closest, param, p);
    return p.Distance(closest);
    }

static double SegmentToSegmentDistance2d(DPoint3dCR a0, DPoint3dCR a1, DPoint3dCR b0, DPoint3dCR b1)
    {
    DSegment3d sA = DSegment3d::From(ToXY(a0), ToXY(a1));
    DSegment3d sB = DSegment3d::From(ToXY(b0), ToXY(b1));
    double fA = 0.0, fB = 0.0;
    DPoint3d pA, pB;
    DSegment3d::ClosestApproachBoundedXY(fA, fB, pA, pB, sA, sB);
    return DistXY(pA, pB);
    }

static double SegmentToSegmentDistance3d(DPoint3dCR a0, DPoint3dCR a1, DPoint3dCR b0, DPoint3dCR b1)
    {
    DSegment3d sA = DSegment3d::From(a0, a1);
    DSegment3d sB = DSegment3d::From(b0, b1);
    double fA = 0.0, fB = 0.0;
    DPoint3d pA, pB;
    DSegment3d::ClosestApproachBounded(fA, fB, pA, pB, sA, sB);
    return pA.Distance(pB);
    }

static double PointToCurveBoundaryDist2d(DPoint3dCR pt, CurveVectorCR cvXY)
    {
    CurveLocationDetail loc;
    if (cvXY.ClosestPointBoundedXY(ToXY(pt), nullptr, loc))
        return DistXY(pt, loc.point);
    return DBL_MAX;
    }

static bool AtomDistance2d(OgcAtom const& a, OgcAtom const& b, double& outDist, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    if (a.m_kind == OgcAtomKind::Point && b.m_kind == OgcAtomKind::Point)
        {
        outDist = DistXY(a.m_point, b.m_point);
        return true;
        }

    if (a.m_kind == OgcAtomKind::Point && b.m_kind == OgcAtomKind::LineString)
        {
        double best = DBL_MAX;
        for (size_t i = 0; i + 1 < b.m_linePoints.size(); ++i)
            {
            if ((i & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                return false;
            best = std::min(best, PointToSegmentDistance2d(a.m_point, b.m_linePoints[i], b.m_linePoints[i + 1]));
            }
        outDist = best;
        return true;
        }
    if (b.m_kind == OgcAtomKind::Point && a.m_kind == OgcAtomKind::LineString)
        return AtomDistance2d(b, a, outDist, isInterrupted, err);

    if (a.m_kind == OgcAtomKind::Point && b.m_kind == OgcAtomKind::Polygon)
        {
        auto cls = b.m_curveVectorXY->PointInOnOutXY(ToXY(a.m_point));
        if (cls == CurveVector::INOUT_In || cls == CurveVector::INOUT_On)
            {
            outDist = 0.0;
            return true;
            }
        outDist = PointToCurveBoundaryDist2d(a.m_point, *b.m_curveVectorXY);
        return true;
        }
    if (b.m_kind == OgcAtomKind::Point && a.m_kind == OgcAtomKind::Polygon)
        return AtomDistance2d(b, a, outDist, isInterrupted, err);

    if (a.m_kind == OgcAtomKind::LineString && b.m_kind == OgcAtomKind::LineString)
        {
        double best = DBL_MAX;
        size_t ops = 0;
        for (size_t i = 0; i + 1 < a.m_linePoints.size(); ++i)
            {
            for (size_t j = 0; j + 1 < b.m_linePoints.size(); ++j)
                {
                if ((++ops & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                    return false;
                double d = SegmentToSegmentDistance2d(a.m_linePoints[i], a.m_linePoints[i + 1], b.m_linePoints[j], b.m_linePoints[j + 1]);
                if (d <= kGeomEps)
                    {
                    outDist = 0.0;
                    return true;
                    }
                if (d < best)
                    best = d;
                }
            }
        outDist = best;
        return true;
        }

    if (a.m_kind == OgcAtomKind::LineString && b.m_kind == OgcAtomKind::Polygon)
        {
        // Check if any vertex of the LineString lies inside or on the Polygon.
        for (size_t i = 0; i < a.m_linePoints.size(); ++i)
            {
            if ((i & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                return false;
            auto cls = b.m_curveVectorXY->PointInOnOutXY(ToXY(a.m_linePoints[i]));
            if (cls == CurveVector::INOUT_In || cls == CurveVector::INOUT_On)
                {
                outDist = 0.0;
                return true;
                }
            }
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        // Check boundary intersection in XY.
        CurveVectorPtr interA = CurveVector::Create(CurveVector::BOUNDARY_TYPE_None);
        CurveVectorPtr interB = CurveVector::Create(CurveVector::BOUNDARY_TYPE_None);
        CurveCurve::IntersectionsXY(*interA, *interB, *a.m_curveVectorXY, *b.m_curveVectorXY, nullptr);
        if (!interA->empty())
            {
            outDist = 0.0;
            return true;
            }
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        // Otherwise distance equals closest boundary approach in XY.
        CurveLocationDetail locA, locB;
        if (CurveCurve::ClosestApproach(locA, locB, *a.m_curveVectorXY, *b.m_curveVectorXY))
            {
            outDist = DistXY(locA.point, locB.point);
            return true;
            }
        outDist = DBL_MAX;
        return true;
        }
    if (b.m_kind == OgcAtomKind::LineString && a.m_kind == OgcAtomKind::Polygon)
        return AtomDistance2d(b, a, outDist, isInterrupted, err);

    // Polygon vs Polygon in XY:
    // 1. Check area overlap via CurveCurve::IntersectionsXY + vertex-in-polygon tests.
    if (!CheckInterrupt(isInterrupted, err))
        return false;
    CurveVectorPtr interA = CurveVector::Create(CurveVector::BOUNDARY_TYPE_None);
    CurveVectorPtr interB = CurveVector::Create(CurveVector::BOUNDARY_TYPE_None);
    CurveCurve::IntersectionsXY(*interA, *interB, *a.m_curveVectorXY, *b.m_curveVectorXY, nullptr);
    if (!interA->empty())
        {
        outDist = 0.0;
        return true;
        }

    // Check containment (a inside b or b inside a): sample a point on each boundary ring.
    auto checkAnyBoundaryPointInside = [](CurveVectorCR src, CurveVectorCR target) -> bool
        {
        DPoint3d startPt, endPt;
        if (src.GetStartEnd(startPt, endPt))
            {
            auto cls = target.PointInOnOutXY(ToXY(startPt));
            if (cls == CurveVector::INOUT_In || cls == CurveVector::INOUT_On)
                return true;
            }
        for (ICurvePrimitivePtr const& prim : src)
            {
            if (!prim.IsValid())
                continue;
            if (prim->GetCurvePrimitiveType() == ICurvePrimitive::CURVE_PRIMITIVE_TYPE_CurveVector)
                {
                auto child = prim->GetChildCurveVectorCP();
                if (child != nullptr && child->GetStartEnd(startPt, endPt))
                    {
                    auto cls = target.PointInOnOutXY(ToXY(startPt));
                    if (cls == CurveVector::INOUT_In || cls == CurveVector::INOUT_On)
                        return true;
                    }
                }
            else if (prim->GetStartEnd(startPt, endPt))
                {
                auto cls = target.PointInOnOutXY(ToXY(startPt));
                if (cls == CurveVector::INOUT_In || cls == CurveVector::INOUT_On)
                    return true;
                }
            }
        return false;
        };

    if (checkAnyBoundaryPointInside(*a.m_curveVectorXY, *b.m_curveVectorXY)
        || checkAnyBoundaryPointInside(*b.m_curveVectorXY, *a.m_curveVectorXY))
        {
        outDist = 0.0;
        return true;
        }

    if (!CheckInterrupt(isInterrupted, err))
        return false;
    CurveLocationDetail locA, locB;
    if (CurveCurve::ClosestApproach(locA, locB, *a.m_curveVectorXY, *b.m_curveVectorXY))
        {
        outDist = DistXY(locA.point, locB.point);
        return true;
        }
    outDist = DBL_MAX;
    return true;
    }

//=======================================================================================
// 3D Atom Primitives (exact Point / LineString / Planar Polygon 3D distance & intersection)
//=======================================================================================
static bool ExtractPolygonPlaneAndMesh(OgcAtom const& poly, PolyfaceHeaderPtr& outMesh, Utf8StringR err)
    {
    // A planar linear polygon has an exact zero-approximation triangulation.
    IFacetOptionsPtr opts = IFacetOptions::Create();
    opts->SetMaxPerFace(3);
    opts->SetConvexFacetsRequired(true);
    IPolyfaceConstructionPtr builder = IPolyfaceConstruction::Create(*opts);
    builder->AddRegion(*poly.m_curveVector);
    outMesh = builder->GetClientMeshPtr();
    if (!outMesh.IsValid() || outMesh->GetPointCount() == 0)
        {
        err = "Failed to triangulate planar Polygon for 3D evaluation.";
        return false;
        }
    return true;
    }

static bool HasTransverseIntersectionSegment(bvector<DSegment3dSizeSize> const& segs)
    {
    uint32_t const transverseBit = static_cast<uint32_t>(DSegment3dOnFacets::HistoryBit::Transverse);
    for (DSegment3dSizeSize const& seg : segs)
        {
        if ((seg.GetCR().m_history & transverseBit) != 0)
            return true;
        }
    return false;
    }

static bool AtomDistance3d(OgcAtom const& a, OgcAtom const& b, double& outDist, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    if (a.m_kind == OgcAtomKind::Point && b.m_kind == OgcAtomKind::Point)
        {
        outDist = a.m_point.Distance(b.m_point);
        return true;
        }

    if (a.m_kind == OgcAtomKind::Point && b.m_kind == OgcAtomKind::LineString)
        {
        double best = DBL_MAX;
        for (size_t i = 0; i + 1 < b.m_linePoints.size(); ++i)
            {
            if ((i & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                return false;
            best = std::min(best, PointToSegmentDistance3d(a.m_point, b.m_linePoints[i], b.m_linePoints[i + 1]));
            }
        outDist = best;
        return true;
        }
    if (b.m_kind == OgcAtomKind::Point && a.m_kind == OgcAtomKind::LineString)
        return AtomDistance3d(b, a, outDist, isInterrupted, err);

    if (a.m_kind == OgcAtomKind::LineString && b.m_kind == OgcAtomKind::LineString)
        {
        double best = DBL_MAX;
        size_t ops = 0;
        for (size_t i = 0; i + 1 < a.m_linePoints.size(); ++i)
            {
            for (size_t j = 0; j + 1 < b.m_linePoints.size(); ++j)
                {
                if ((++ops & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                    return false;
                double d = SegmentToSegmentDistance3d(a.m_linePoints[i], a.m_linePoints[i + 1], b.m_linePoints[j], b.m_linePoints[j + 1]);
                if (d <= kGeomEps)
                    {
                    outDist = 0.0;
                    return true;
                    }
                if (d < best)
                    best = d;
                }
            }
        outDist = best;
        return true;
        }

    // Polygon involved in 3D: triangulate planar polygon exactly (zero approximation for linear polygons).
    if (a.m_kind == OgcAtomKind::Point && b.m_kind == OgcAtomKind::Polygon)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        PolyfaceHeaderPtr meshB;
        if (!ExtractPolygonPlaneAndMesh(b, meshB, err))
            return false;
        bvector<DPoint3d> ptLine = { a.m_point, a.m_point };
        DSegment3d seg;
        if (PolyfaceQuery::SearchClosestApproachToLinestring(*meshB, ptLine, seg))
            {
            outDist = seg.Length();
            return true;
            }
        // Fallback to exact boundary distance if degenerate.
        CurveLocationDetail loc;
        if (b.m_curveVector->ClosestPointBounded(a.m_point, loc))
            {
            outDist = a.m_point.Distance(loc.point);
            return true;
            }
        err = "Unable to compute 3D Point-to-Polygon distance.";
        return false;
        }
    if (b.m_kind == OgcAtomKind::Point && a.m_kind == OgcAtomKind::Polygon)
        return AtomDistance3d(b, a, outDist, isInterrupted, err);

    if (a.m_kind == OgcAtomKind::LineString && b.m_kind == OgcAtomKind::Polygon)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        PolyfaceHeaderPtr meshB;
        if (!ExtractPolygonPlaneAndMesh(b, meshB, err))
            return false;
        // SearchClosestApproachToLinestring computes polygon-edge and vertex approaches but can miss
        // a 3D segment transversely piercing the interior of the polygon; check triangulated facets first.
        PolyfaceVisitorPtr visitor = PolyfaceVisitor::Attach(*meshB, false);
        if (visitor.IsValid())
            {
            size_t rayHits = 0;
            for (size_t i = 0; i + 1 < a.m_linePoints.size(); ++i)
                {
                if ((i & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                    return false;
                DPoint3dCR p0 = a.m_linePoints[i];
                DPoint3dCR p1 = a.m_linePoints[i + 1];
                double const segLen = p0.Distance(p1);
                if (segLen <= kGeomEps)
                    continue;
                DRay3d const ray = DRay3d::FromOriginAndTarget(p0, p1);
                double const fracEps = kGeomEps / segLen;
                visitor->Reset();
                FacetLocationDetail detail;
                while (visitor->AdvanceToFacetBySearchRay(ray, detail))
                    {
                    if ((++rayHits & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                        return false;
                    if (detail.a >= -fracEps && detail.a <= 1.0 + fracEps)
                        {
                        outDist = 0.0;
                        return true;
                        }
                    }
                }
            }
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        DSegment3d seg;
        if (PolyfaceQuery::SearchClosestApproachToLinestring(*meshB, a.m_linePoints, seg))
            {
            outDist = seg.Length();
            return true;
            }
        err = "Unable to compute 3D LineString-to-Polygon distance.";
        return false;
        }
    if (b.m_kind == OgcAtomKind::LineString && a.m_kind == OgcAtomKind::Polygon)
        return AtomDistance3d(b, a, outDist, isInterrupted, err);

    // Polygon vs Polygon in 3D:
    if (!CheckInterrupt(isInterrupted, err))
        return false;
    PolyfaceHeaderPtr meshA, meshB;
    if (!ExtractPolygonPlaneAndMesh(a, meshA, err) || !ExtractPolygonPlaneAndMesh(b, meshB, err))
        return false;
    bvector<DSegment3dSizeSize> segs;
    if (PolyfaceQuery::SearchIntersectionSegments(*meshA, *meshB, segs) && HasTransverseIntersectionSegment(segs))
        {
        outDist = 0.0;
        return true;
        }
    if (!CheckInterrupt(isInterrupted, err))
        return false;
    DSegment3d closestSeg;
    if (PolyfaceQuery::SearchClosestApproach(*meshA, *meshB, 0.0, closestSeg))
        {
        outDist = closestSeg.Length();
        return true;
        }
    err = "Unable to compute 3D Polygon-to-Polygon distance.";
    return false;
    }

//=======================================================================================
// 2D OGC Boundary & Interior Helpers for ST_Contains (DE-9IM exact for Point/Line/Polygon)
//=======================================================================================
static bool CollectOddLineEndpoints2d(
    bvector<OgcAtom> const& atoms,
    bvector<DPoint3d>& outOddEndpoints,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    struct EndpointCount { DPoint3d m_pt; size_t m_count; };
    bvector<EndpointCount> counts;
    size_t ops = 0;
    auto addEndpoint = [&](DPoint3dCR p) -> bool
        {
        for (EndpointCount& ec : counts)
            {
            if ((++ops & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                return false;
            if (DistXY(ec.m_pt, p) <= kGeomEps)
                {
                ++ec.m_count;
                return true;
                }
            }
        counts.push_back({ ToXY(p), 1 });
        return true;
        };

    for (size_t i = 0; i < atoms.size(); ++i)
        {
        if ((i & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
            return false;
        OgcAtom const& a = atoms[i];
        if (a.m_kind != OgcAtomKind::LineString || a.m_linePoints.size() < 2)
            continue;
        DPoint3dCR start = a.m_linePoints.front();
        DPoint3dCR end = a.m_linePoints.back();
        if (DistXY(start, end) <= kGeomEps)
            continue; // Closed ring LineString has empty boundary under OGC mod-2 rule.
        if (!addEndpoint(start) || !addEndpoint(end))
            return false;
        }

    outOddEndpoints.clear();
    for (EndpointCount const& ec : counts)
        {
        if ((ec.m_count & 1u) != 0u)
            outOddEndpoints.push_back(ec.m_pt);
        }
    return true;
    }

static bool IsPointOnAnyLine2d(DPoint3dCR p, bvector<OgcAtom> const& atoms)
    {
    for (OgcAtom const& a : atoms)
        {
        if (a.m_kind != OgcAtomKind::LineString)
            continue;
        for (size_t i = 0; i + 1 < a.m_linePoints.size(); ++i)
            {
            if (PointToSegmentDistance2d(p, a.m_linePoints[i], a.m_linePoints[i + 1]) <= kGeomEps)
                return true;
            }
        }
    return false;
    }

static bool IsPointNearAny2d(DPoint3dCR p, bvector<DPoint3d> const& pts)
    {
    for (DPoint3dCR q : pts)
        {
        if (DistXY(p, q) <= kGeomEps)
            return true;
        }
    return false;
    }

static bool TrySegmentCrossingFraction2d(DPoint3dCR p0, DPoint3dCR p1, DPoint3dCR q0, DPoint3dCR q1, double& outT)
    {
    double const rx = p1.x - p0.x, ry = p1.y - p0.y;
    double const sx = q1.x - q0.x, sy = q1.y - q0.y;
    double const rxs = rx * sy - ry * sx;
    double const scale = std::hypot(rx, ry) * std::hypot(sx, sy);
    if (scale <= kGeomEps * kGeomEps || std::fabs(rxs) <= 1.0e-12 * scale)
        return false;
    double const qpx = q0.x - p0.x, qpy = q0.y - p0.y;
    double const t = (qpx * sy - qpy * sx) / rxs;
    double const u = (qpx * ry - qpy * rx) / rxs;
    if (t >= -1.0e-9 && t <= 1.0 + 1.0e-9 && u >= -1.0e-9 && u <= 1.0 + 1.0e-9)
        {
        outT = std::clamp(t, 0.0, 1.0);
        return true;
        }
    return false;
    }

static bool ClassifyPointInGeometry2d(
    DPoint3dCR p,
    CurveVectorPtr const& unionPolyA,
    bvector<OgcAtom> const& atomsA,
    bvector<DPoint3d> const& oddLineEndpointsA,
    bool& outInInterior)
    {
    bool onBoundary = false;
    outInInterior = false;

    if (unionPolyA.IsValid())
        {
        auto cls = unionPolyA->PointInOnOutXY(ToXY(p));
        if (cls == CurveVector::INOUT_In)
            {
            outInInterior = true;
            return true;
            }
        if (cls == CurveVector::INOUT_On)
            onBoundary = true;
        }

    if (IsPointOnAnyLine2d(p, atomsA))
        {
        if (!IsPointNearAny2d(p, oddLineEndpointsA))
            {
            outInInterior = true;
            return true;
            }
        onBoundary = true;
        }

    for (OgcAtom const& a : atomsA)
        {
        if (a.m_kind == OgcAtomKind::Point && DistXY(p, a.m_point) <= kGeomEps)
            {
            outInInterior = true;
            return true;
            }
        }

    return onBoundary;
    }

static bool UnionPolygonsXY(
    bvector<OgcAtom> const& atoms,
    CurveVectorPtr& outUnion,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    outUnion = nullptr;
    for (OgcAtom const& a : atoms)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        if (a.m_kind != OgcAtomKind::Polygon || !a.m_curveVectorXY.IsValid())
            continue;
        if (!outUnion.IsValid())
            outUnion = a.m_curveVectorXY->Clone();
        else
            {
            CurveVectorPtr merged = CurveVector::AreaUnion(*outUnion, *a.m_curveVectorXY);
            if (!merged.IsValid())
                {
                err = "Failed to union polygon regions during 2D containment evaluation.";
                return false;
                }
            outUnion = merged;
            }
        }
    return true;
    }

//=======================================================================================
// Closed Mesh Ray-Parity Point-In-Solid Test (multi-ray majority vote avoids edge grazing)
//=======================================================================================
static bool IsPointStrictlyInsideClosedMesh(
    DPoint3dCR pt,
    PolyfaceQueryCR mesh,
    bool& outInside,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    outInside = false;
    DRange3d range = mesh.PointRange();
    if (range.IsNull() || !range.IsContained(pt))
        return true;

    // 3 non-axis-aligned ray directions to avoid hitting axis-aligned edges/vertices.
    static DVec3d const kRays[3] = {
        DVec3d::From(0.8192319205190405, 0.4383711467890774, 0.3697643019825612),
        DVec3d::From(-0.3511234415883917, 0.8778086039709792, 0.3257828340587518),
        DVec3d::From(0.4129182311738123, -0.3712841298123412, 0.8316420123456789)
    };

    PolyfaceVisitorPtr visitor = PolyfaceVisitor::Attach(mesh, false);
    if (!visitor.IsValid())
        return true;

    int insideVotes = 0;
    for (int r = 0; r < 3; ++r)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        DRay3d ray = DRay3d::FromOriginAndVector(pt, kRays[r]);
        visitor->Reset();
        bvector<double> hitParams;
        FacetLocationDetail detail;
        size_t hitOps = 0;
        while (visitor->AdvanceToFacetBySearchRay(ray, detail))
            {
            if ((++hitOps & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                return false;
            if (detail.a > kGeomEps)
                hitParams.push_back(detail.a);
            }
        // Deduplicate nearly identical hit parameters caused by shared triangle edges.
        std::sort(hitParams.begin(), hitParams.end());
        size_t uniqueHits = 0;
        for (size_t i = 0; i < hitParams.size(); ++i)
            {
            if (i == 0 || (hitParams[i] - hitParams[i - 1]) > 1.0e-7)
                ++uniqueHits;
            }
        if ((uniqueHits & 1u) != 0u)
            ++insideVotes;
        }
    outInside = (insideVotes >= 2);
    return true;
    }

//=======================================================================================
// Exact Mesh Extraction for Validated Solid Entries (NO silent approximation!)
//=======================================================================================
struct ValidatedSolidMesh
{
    PolyfaceHeaderPtr               m_mesh;
    PolyfaceIndexedHeapRangeTree*   m_cachedTree = nullptr;
    Transform                       m_meshToWorld = Transform::FromIdentity();
    bool                            m_hasBox = false;
    DRange3d                        m_worldBox = DRange3d::NullRange();
};

// Collect one referenced vertex per connected shell component of a closed polyface,
// ignoring unreferenced orphan points in the vertex array.
static bool CollectConnectedShellRepresentatives(
    PolyfaceQueryCR mesh,
    bvector<DPoint3d>& outReps,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    outReps.clear();
    size_t const nPts = mesh.GetPointCount();
    DPoint3dCP pts = mesh.GetPointCP();
    PolyfaceVisitorPtr visitor = PolyfaceVisitor::Attach(mesh, false);
    if (!visitor.IsValid() || nPts == 0 || pts == nullptr)
        return true;

    bvector<size_t> parent(nPts);
    bvector<uint8_t> referenced(nPts, 0);
    for (size_t i = 0; i < nPts; ++i)
        parent[i] = i;

    auto findRoot = [&](size_t x) -> size_t
        {
        while (parent[x] != x)
            {
            parent[x] = parent[parent[x]];
            x = parent[x];
            }
        return x;
        };
    auto unite = [&](size_t a, size_t b)
        {
        size_t ra = findRoot(a);
        size_t rb = findRoot(b);
        if (ra != rb)
            parent[rb] = ra;
        };

    bool usedClientIndices = false;
    DPoint3d fallbackPt = DPoint3d::FromZero();
    bool hasFallback = false;
    size_t faceCount = 0;

    while (visitor->AdvanceToNextFace())
        {
        if ((++faceCount & 0x3ffu) == 0 && !CheckInterrupt(isInterrupted, err))
            return false;
        auto const& clientIdx = visitor->ClientPointIndex();
        if (!clientIdx.empty())
            {
            size_t firstValid = nPts;
            for (int32_t rawIdx : clientIdx)
                {
                if (rawIdx < 0 || static_cast<size_t>(rawIdx) >= nPts)
                    continue;
                size_t idx = static_cast<size_t>(rawIdx);
                referenced[idx] = 1;
                if (firstValid == nPts)
                    firstValid = idx;
                else
                    unite(firstValid, idx);
                usedClientIndices = true;
                }
            }
        else if (!hasFallback && !visitor->Point().empty())
            {
            fallbackPt = visitor->Point()[0];
            hasFallback = true;
            }
        }

    if (usedClientIndices)
        {
        for (size_t i = 0; i < nPts; ++i)
            {
            if ((i & 0x3ffu) == 0 && !CheckInterrupt(isInterrupted, err))
                return false;
            if (referenced[i] && findRoot(i) == i)
                outReps.push_back(pts[i]);
            }
        }
    else if (hasFallback)
        {
        outReps.push_back(fallbackPt);
        }
    return true;
    }

static bool ValidateAndGetExactSolidMesh(
    ResolvedEntryRef const& ref,
    ValidatedSolidMesh& outSolid,
    Utf8StringR err)
    {
    outSolid = ValidatedSolidMesh();
    outSolid.m_hasBox = ref.m_hasBox;
    outSolid.m_worldBox = ref.m_worldBox;

    if (ref.m_isPart && !ref.m_transform.IsIdentity())
        {
        RotMatrix mat;
        ref.m_transform.GetMatrix(mat);
        double const detScale = std::fabs(mat.Determinant());
        if (!std::isfinite(detScale) || detScale <= 1.0e-12)
            {
            err = "Solid GeometryPart instance has a singular or degenerate transform (zero volume).";
            return false;
            }
        }

    EntryKind kind = ref.m_entry->m_source->m_kind;
    if (kind == EntryKind::Polyface)
        {
        PolyfaceHeaderPtr mesh = ref.m_entry->GetMesh();
        if (!mesh.IsValid())
            {
            err = "Unreadable Polyface entry.";
            return false;
            }
        if (!mesh->IsClosedByEdgePairing())
            {
            err = "Polyface mesh is not a closed manifold solid (failed IsClosedByEdgePairing).";
            return false;
            }
        if (mesh->IsTriangulated())
            {
            outSolid.m_mesh = mesh;
            outSolid.m_cachedTree = ref.m_entry->GetOrBuildRangeTree();
            }
        else
            {
            // Ray-facet containment requires convex/triangulated facets; triangulating planar polygons is exact.
            PolyfaceHeaderPtr triMesh = mesh->Clone();
            if (!triMesh.IsValid() || SUCCESS != triMesh->Triangulate() || !triMesh->IsClosedByEdgePairing())
                {
                err = "Failed to triangulate closed Polyface mesh for exact solid operations.";
                return false;
                }
            outSolid.m_mesh = triMesh;
            outSolid.m_cachedTree = nullptr;
            }
        outSolid.m_meshToWorld = ref.m_isPart ? ref.m_transform : Transform::FromIdentity();
        return true;
        }

    if (kind == EntryKind::SolidPrimitive)
        {
        IGeometryPtr geom = ref.m_entry->GetGeometry();
        ISolidPrimitivePtr solid = geom.IsValid() ? geom->GetAsISolidPrimitive() : nullptr;
        if (!solid.IsValid())
            {
            err = "Unreadable SolidPrimitive entry.";
            return false;
            }
        if (!solid->IsClosedVolume())
            {
            err = "SolidPrimitive is open (uncapped) and not a closed solid volume.";
            return false;
            }
        if (solid->HasCurvedFaceOrEdge())
            {
            err = "Exact solid distance/intersection for curved SolidPrimitive requires explicit "
                  "iModel_tessellate(geom, chordTolerance); silent faceting is disabled.";
            return false;
            }
        // Planar polyhedral SolidPrimitive (e.g., DgnBox, planar DgnExtrusion, planar DgnRuledSweep):
        // faceting planar faces is mathematically exact (zero chord approximation).
        IFacetOptionsPtr opts = IFacetOptions::Create();
        opts->SetMaxPerFace(3);
        opts->SetConvexFacetsRequired(true);
        IPolyfaceConstructionPtr builder = IPolyfaceConstruction::Create(*opts);
        if (!builder->AddSolidPrimitive(*solid))
            {
            err = "Failed to extract exact polyhedral boundary from planar SolidPrimitive.";
            return false;
            }
        PolyfaceHeaderPtr mesh = builder->GetClientMeshPtr();
        if (!mesh.IsValid() || !mesh->IsClosedByEdgePairing())
            {
            err = "Planar SolidPrimitive did not yield a closed manifold boundary.";
            return false;
            }
        if (ref.m_isPart && !ref.m_transform.IsIdentity())
            mesh->Transform(ref.m_transform);
        outSolid.m_mesh = mesh;
        outSolid.m_meshToWorld = Transform::FromIdentity();
        return true;
        }

    if (kind == EntryKind::BRepEntity)
        {
        err = "Exact solid distance/intersection on BRepEntity is not available because the host "
              "BRepGeometryAdmin has no distance/interference API. Use explicit iModel_tessellate(geom, chordTolerance).";
        return false;
        }

    err.Sprintf("Solid operation requires validated closed solids, but input contains %s. "
                "Filter with iModel_is_solid(p.Geometry) = 1.", EntryKindToString(kind));
    return false;
    }

static bool ComputeSolidPairDistance(
    ValidatedSolidMesh const& solidA,
    ValidatedSolidMesh const& solidB,
    double maxCutoffOrNeg,
    double& outDist,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    // SubGraphicRange broad-phase lower bound check before touching meshes/range trees.
    if (maxCutoffOrNeg >= 0.0 && solidA.m_hasBox && solidB.m_hasBox)
        {
        double boxDist = BoxDistance3d(solidA.m_worldBox, solidB.m_worldBox);
        if (boxDist > maxCutoffOrNeg + kGeomEps)
            {
            outDist = boxDist;
            return true;
            }
        }

    PolyfaceHeaderPtr const& meshA = solidA.m_mesh;
    PolyfaceHeaderPtr const& meshB = solidB.m_mesh;
    PolyfaceIndexedHeapRangeTree* treeA = solidA.m_cachedTree;
    PolyfaceIndexedHeapRangeTree* treeB = solidB.m_cachedTree;
    Transform const& xformA = solidA.m_meshToWorld;
    Transform const& xformB = solidB.m_meshToWorld;

    // Choose evaluation frame to maximize reuse of prebuilt part-local PolyfaceIndexedHeapRangeTree:
    // Case 1: Both meshes share identity transform -> use both cached range trees directly!
    // Case 2: xformA is rigid-scale -> transform meshB into A's local frame so treeA is reused without copying A!
    // Case 3: xformB is rigid-scale -> transform meshA into B's local frame so treeB is reused without copying B!
    // Case 4: General affine transforms -> transform both to world space.
    PolyfaceHeaderPtr evalA = meshA;
    PolyfaceHeaderPtr evalB = meshB;
    PolyfaceIndexedHeapRangeTreePtr tempTreeA, tempTreeB;
    PolyfaceIndexedHeapRangeTree* evalTreeA = treeA;
    PolyfaceIndexedHeapRangeTree* evalTreeB = treeB;
    double distScale = 1.0;

    RotMatrix rigidColsA, rigidColsB;
    double signedScaleA = 1.0, signedScaleB = 1.0;
    if (xformA.IsIdentity() && xformB.IsIdentity())
        {
        // Zero copies! Both cached trees reusable.
        }
    else if (xformA.Matrix().IsRigidSignedScale(rigidColsA, signedScaleA) && std::fabs(signedScaleA) > 1.0e-12)
        {
        Transform invA;
        if (invA.InverseOf(xformA))
            {
            Transform bToA = Transform::FromProduct(invA, xformB);
            if (!bToA.IsIdentity())
                {
                evalB = meshB->Clone();
                evalB->Transform(bToA);
                evalTreeB = nullptr;
                }
            distScale = std::fabs(signedScaleA);
            }
        else
            {
            if (!xformA.IsIdentity()) { evalA = meshA->Clone(); evalA->Transform(xformA); evalTreeA = nullptr; }
            if (!xformB.IsIdentity()) { evalB = meshB->Clone(); evalB->Transform(xformB); evalTreeB = nullptr; }
            }
        }
    else if (xformB.Matrix().IsRigidSignedScale(rigidColsB, signedScaleB) && std::fabs(signedScaleB) > 1.0e-12)
        {
        Transform invB;
        if (invB.InverseOf(xformB))
            {
            Transform aToB = Transform::FromProduct(invB, xformA);
            if (!aToB.IsIdentity())
                {
                evalA = meshA->Clone();
                evalA->Transform(aToB);
                evalTreeA = nullptr;
                }
            distScale = std::fabs(signedScaleB);
            }
        else
            {
            if (!xformA.IsIdentity()) { evalA = meshA->Clone(); evalA->Transform(xformA); evalTreeA = nullptr; }
            if (!xformB.IsIdentity()) { evalB = meshB->Clone(); evalB->Transform(xformB); evalTreeB = nullptr; }
            }
        }
    else
        {
        if (!xformA.IsIdentity()) { evalA = meshA->Clone(); evalA->Transform(xformA); evalTreeA = nullptr; }
        if (!xformB.IsIdentity()) { evalB = meshB->Clone(); evalB->Transform(xformB); evalTreeB = nullptr; }
        }

    // Build any missing range trees once for this evaluation.
    if (evalTreeA == nullptr)
        {
        tempTreeA = PolyfaceIndexedHeapRangeTree::CreateForPolyface(*evalA, true, true, true);
        evalTreeA = tempTreeA.get();
        }
    if (evalTreeB == nullptr)
        {
        tempTreeB = PolyfaceIndexedHeapRangeTree::CreateForPolyface(*evalB, true, true, true);
        evalTreeB = tempTreeB.get();
        }

    // 1. Check exact transverse boundary-boundary intersection segments first (fast via prebuilt range trees!).
    // Non-transverse segments can be emitted for coplanar-but-disjoint facets; those are handled exactly by SearchClosestApproach below.
    if (evalTreeA != nullptr && evalTreeB != nullptr)
        {
        bvector<DSegment3dSizeSize> segs;
        if (PolyfaceQuery::SearchIntersectionSegments(*evalA, *evalB, *evalTreeA, *evalTreeB, segs) && HasTransverseIntersectionSegment(segs))
            {
            outDist = 0.0;
            return true;
            }
        }

    // 2. Occupied-solid containment check across every connected shell component:
    // If boundaries do not transversely intersect, either the solids are disjoint, touching/coplanar,
    // or at least one connected shell of one mesh lies strictly inside the other.
    bvector<DPoint3d> repsA, repsB;
    if (!CollectConnectedShellRepresentatives(*evalA, repsA, isInterrupted, err))
        return false;
    for (DPoint3dCR pt : repsA)
        {
        bool inside = false;
        if (!IsPointStrictlyInsideClosedMesh(pt, *evalB, inside, isInterrupted, err))
            return false;
        if (inside)
            {
            outDist = 0.0;
            return true;
            }
        }
    if (!CollectConnectedShellRepresentatives(*evalB, repsB, isInterrupted, err))
        return false;
    for (DPoint3dCR pt : repsB)
        {
        bool inside = false;
        if (!IsPointStrictlyInsideClosedMesh(pt, *evalA, inside, isInterrupted, err))
            return false;
        if (inside)
            {
            outDist = 0.0;
            return true;
            }
        }

    if (!CheckInterrupt(isInterrupted, err))
        return false;

    // 3. Disjoint boundary closest approach with safe maxDistance handling!
    // CRITICAL: PolyfaceQuery::SearchClosestApproach treats maxDistance == 0 as "consider ALL pairs",
    // NOT as a zero cutoff! When caller passes maxCutoffOrNeg == 0 (pure intersection/touch check),
    // pass a tiny positive epsilon cutoff so the range tree prunes immediately.
    double localCutoff = 0.0; // 0.0 means unbounded search
    if (maxCutoffOrNeg >= 0.0)
        {
        localCutoff = (maxCutoffOrNeg / distScale) + kGeomEps;
        if (localCutoff <= 0.0)
            localCutoff = kGeomEps;
        }

    DSegment3d closestSeg;
    if (!PolyfaceQuery::SearchClosestApproach(*evalA, *evalB, localCutoff, closestSeg, evalTreeA, evalTreeB))
        {
        if (maxCutoffOrNeg >= 0.0)
            {
            // No pair within cutoff!
            outDist = maxCutoffOrNeg + 1.0;
            return true;
            }
        err = "PolyfaceQuery::SearchClosestApproach failed to find closest approach between closed meshes.";
        return false;
        }

    double worldDist = closestSeg.Length() * distScale;
    outDist = (worldDist <= kGeomEps) ? 0.0 : worldDist;
    return true;
    }

static bool RestoreBRepForEntry(ResolvedEntryRef const& ref, IBRepEntityPtr& outEntity, Utf8StringR err)
    {
    auto const& payload = ref.m_entry->m_source->m_payload;
    if (payload.empty())
        {
        err = "Empty BRep payload.";
        return false;
        }
    outEntity = GeometryStreamIO::Reader::ReadBRepEntity(payload.data(), payload.size());
    if (!outEntity.IsValid())
        {
        err = "BRep geometry kernel is unavailable or failed to restore BRepEntity on this host.";
        return false;
        }
    Transform totalXform = ref.m_isPart
        ? Transform::FromProduct(ref.m_transform, ref.m_entry->m_source->m_transform)
        : ref.m_entry->m_source->m_transform;
    if (!totalXform.IsIdentity())
        outEntity->PreMultiplyEntityTransformInPlace(totalXform);
    return true;
    }

} // anonymous namespace

//=======================================================================================
// Public Operations
//=======================================================================================
double BoxDistance3d(DRange3dCR a, DRange3dCR b)
    {
    if (a.IsNull() || b.IsNull())
        return 0.0;
    double dx = std::max({ 0.0, a.low.x - b.high.x, b.low.x - a.high.x });
    double dy = std::max({ 0.0, a.low.y - b.high.y, b.low.y - a.high.y });
    double dz = std::max({ 0.0, a.low.z - b.high.z, b.low.z - a.high.z });
    return std::sqrt(dx * dx + dy * dy + dz * dz);
    }

double BoxDistance2d(DRange3dCR a, DRange3dCR b)
    {
    if (a.IsNull() || b.IsNull())
        return 0.0;
    double dx = std::max({ 0.0, a.low.x - b.high.x, b.low.x - a.high.x });
    double dy = std::max({ 0.0, a.low.y - b.high.y, b.low.y - a.high.y });
    return std::sqrt(dx * dx + dy * dy);
    }

bool ValidateSameFrame(GeometryFrame const& a, GeometryFrame const& b, Utf8StringR err)
    {
    return GeometryFrame::AreCompatible(a, b, err);
    }

bool AssociateFrame(GeometryQueryValue const& input, Utf8StringCR frameIdStr, GeometryQueryValue& outValue, Utf8StringR err)
    {
    GeometryFrame targetFrame;
    if (!GeometryFrame::TryParseFrameId(frameIdStr.c_str(), targetFrame, err))
        return false;
    if (input.m_frame.m_kind != FrameKind::UnframedOgc && input.m_frame != targetFrame)
        {
        err.Sprintf("Cannot reassign geometry already in frame '%s' to different frame '%s'; iModel_in_frame does not reproject.",
            input.m_frame.ToFrameIdString().c_str(), targetFrame.ToFrameIdString().c_str());
        return false;
        }
    outValue = input;
    outValue.m_frame = targetFrame;
    outValue.m_frame.m_srid = input.m_frame.m_srid;
    return true;
    }

//---------------------------------------------------------------------------------------
// Copies a lossless OGC entry (Point/MultiPoint/LineString/Polygon) into query space,
// applying its GeometryPart instance transform.
//---------------------------------------------------------------------------------------
static bool AppendQuerySpaceOgcEntry(ResolvedEntryRef const& ref, bvector<GeometryEntry>& outEntries, Utf8StringR err)
    {
    IGeometryPtr g = ref.m_entry->GetGeometry();
    if (!g.IsValid())
        {
        err = "Unreadable geometry entry during iModel_to_ogc.";
        return false;
        }
    if (ref.m_isPart && !ref.m_transform.IsIdentity())
        {
        g = g->Clone();
        if (!g.IsValid() || !g->TryTransformInPlace(ref.m_transform))
            {
            err = "Failed to transform part entry geometry.";
            return false;
            }
        }
    GeometryEntry copy = *ref.m_entry->m_source;
    copy.m_transform = Transform::FromIdentity();
    copy.m_payload.clear();
    BentleyGeometryFlatBuffer::GeometryToBytes(*g, copy.m_payload);
    DRange3d r;
    if (g->TryGetRange(r) && !r.IsNull())
        {
        copy.m_subRange = r;
        copy.m_hasSubRange = true;
        }
    outEntries.push_back(std::move(copy));
    return true;
    }

//---------------------------------------------------------------------------------------
// Same root type WriteWkt/WriteWkb infer for a value without an explicit OGC root type.
//---------------------------------------------------------------------------------------
static OgcType InferOgcRootType(bvector<GeometryEntry> const& entries)
    {
    if (entries.empty())
        return OgcType::GeometryCollection;
    if (entries.size() == 1)
        return entries[0].m_ogcType;
    bool allPoints = true, allLines = true, allPolys = true;
    for (GeometryEntry const& e : entries)
        {
        allPoints = allPoints && (e.m_kind == EntryKind::Point);
        allLines  = allLines  && (e.m_kind == EntryKind::LineString);
        allPolys  = allPolys  && (e.m_kind == EntryKind::Polygon);
        }
    if (allPoints)
        return OgcType::MultiPoint;
    if (allLines)
        return OgcType::MultiLineString;
    if (allPolys)
        return OgcType::MultiPolygon;
    return OgcType::GeometryCollection;
    }

static bool ComputeEffectiveChordTolerance(
    double worldChordTol,
    TransformCR partXform,
    bool isPart,
    DRange3dCR localRange,
    bool isSurfaceOrSolid,
    double& outLocalTol,
    Utf8StringR err)
    {
    outLocalTol = worldChordTol;
    if (isPart && !partXform.IsIdentity())
        {
        DVec3d colX, colY, colZ;
        partXform.Matrix().GetColumns(colX, colY, colZ);
        double const maxScale = std::max({ colX.Magnitude(), colY.Magnitude(), colZ.Magnitude() });
        if (!std::isfinite(maxScale) || maxScale <= 1.0e-12)
            {
            err = "Part instance transform is singular or degenerate.";
            return false;
            }
        outLocalTol = worldChordTol / maxScale;
        }
    if (!IsFinitePositive(outLocalTol))
        {
        err = "Effective chordTolerance after applying part transform is not a finite positive number.";
        return false;
        }
    if (!localRange.IsNull())
        {
        double const diag = localRange.low.Distance(localRange.high);
        // Reject pathological chordTolerance before invoking GeomLibs faceters/strokers so callers
        // cannot trigger unbounded memory allocation prior to post-tessellation work-budget checks.
        double const minRatio = isSurfaceOrSolid ? 1.0e-6 : 1.0e-9;
        if (std::isfinite(diag) && diag > 0.0 && outLocalTol < diag * minRatio)
            {
            err = "chordTolerance is too small relative to geometry extent and exceeds the tessellation budget.";
            return false;
            }
        }
    return true;
    }

static size_t CountCurveVectorPoints(CurveVectorCR cv)
    {
    size_t total = 0;
    for (ICurvePrimitivePtr const& prim : cv)
        {
        if (!prim.IsValid())
            continue;
        if (prim->GetCurvePrimitiveType() == ICurvePrimitive::CURVE_PRIMITIVE_TYPE_Line)
            total += 2;
        else if (prim->GetCurvePrimitiveType() == ICurvePrimitive::CURVE_PRIMITIVE_TYPE_LineString)
            {
            auto pts = prim->GetLineStringCP();
            if (pts != nullptr)
                total += pts->size();
            }
        else if (prim->GetCurvePrimitiveType() == ICurvePrimitive::CURVE_PRIMITIVE_TYPE_CurveVector)
            {
            auto child = prim->GetChildCurveVectorCP();
            if (child != nullptr)
                total += CountCurveVectorPoints(*child);
            }
        }
    return total;
    }

static bool AppendLinearizedCurveVectorEntries(
    CurveVectorPtr const& stroked,
    bvector<GeometryEntry>& outEntries,
    Utf8StringR err)
    {
    if (!stroked.IsValid())
        {
        err = "Linearized curve vector is empty or invalid.";
        return false;
        }

    auto appendEntry = [&](CurveVectorPtr const& cv, EntryKind kind, OgcType ogcType) -> bool
        {
        if (outEntries.size() >= kMaxEntriesPerValue)
            {
            err = "iModel_to_ogc('linearize') entry count exceeds maximum allowed per geometry value.";
            return false;
            }
        GeometryEntry entry;
        entry.m_kind = kind;
        entry.m_ogcType = ogcType;
        BentleyGeometryFlatBuffer::GeometryToBytes(*IGeometry::Create(cv), entry.m_payload);
        DRange3d r;
        if (cv->GetRange(r) && !r.IsNull())
            {
            entry.m_subRange = r;
            entry.m_hasSubRange = true;
            }
        outEntries.push_back(std::move(entry));
        return true;
        };

    auto const btype = stroked->GetBoundaryType();
    if (btype == CurveVector::BOUNDARY_TYPE_UnionRegion)
        {
        for (ICurvePrimitivePtr const& child : *stroked)
            {
            if (!child.IsValid() || child->GetCurvePrimitiveType() != ICurvePrimitive::CURVE_PRIMITIVE_TYPE_CurveVector)
                continue;
            auto childCv = child->GetChildCurveVectorCP();
            if (childCv == nullptr)
                continue;
            if (!AppendLinearizedCurveVectorEntries(childCv->Clone(), outEntries, err))
                return false;
            }
        return true;
        }
    if (btype == CurveVector::BOUNDARY_TYPE_None)
        {
        for (ICurvePrimitivePtr const& child : *stroked)
            {
            if (!child.IsValid())
                continue;
            if (child->GetCurvePrimitiveType() == ICurvePrimitive::CURVE_PRIMITIVE_TYPE_CurveVector)
                {
                auto childCv = child->GetChildCurveVectorCP();
                if (childCv != nullptr && !AppendLinearizedCurveVectorEntries(childCv->Clone(), outEntries, err))
                    return false;
                }
            else
                {
                CurveVectorPtr openCv = CurveVector::Create(CurveVector::BOUNDARY_TYPE_Open, child->Clone());
                if (!appendEntry(openCv, EntryKind::LineString, OgcType::LineString))
                    return false;
                }
            }
        return true;
        }
    if (stroked->IsClosedPath() || btype == CurveVector::BOUNDARY_TYPE_ParityRegion)
        return appendEntry(stroked, EntryKind::Polygon, OgcType::Polygon);

    return appendEntry(stroked, EntryKind::LineString, OgcType::LineString);
    }

static bool ConvertLinearizedCurveEntry(
    ResolvedEntryRef const& ref,
    double chordTolerance,
    bvector<GeometryEntry>& outEntries,
    Utf8StringR err)
    {
    IGeometryPtr g = ref.m_entry->GetGeometry();
    if (!g.IsValid())
        {
        err = "Unreadable curve entry during iModel_to_ogc('linearize').";
        return false;
        }
    if (ref.m_isPart && !ref.m_transform.IsIdentity())
        {
        g = g->Clone();
        if (!g.IsValid() || !g->TryTransformInPlace(ref.m_transform))
            {
            err = "Failed to transform curve geometry for iModel_to_ogc('linearize').";
            return false;
            }
        }
    DRange3d worldRange = DRange3d::NullRange();
    g->TryGetRange(worldRange);
    double effectiveTol = chordTolerance;
    if (!ComputeEffectiveChordTolerance(chordTolerance, Transform::FromIdentity(), false, worldRange, false, effectiveTol, err))
        return false;

    CurveVectorPtr cv;
    if (g->GetGeometryType() == IGeometry::GeometryType::CurvePrimitive)
        cv = CurveVector::Create(CurveVector::BOUNDARY_TYPE_Open, g->GetAsICurvePrimitive());
    else
        cv = g->GetAsCurveVector();

    IFacetOptionsPtr strokeOpts = IFacetOptions::CreateForCurves();
    strokeOpts->SetChordTolerance(effectiveTol);
    CurveVectorPtr stroked = cv.IsValid() ? cv->Stroke(*strokeOpts) : nullptr;
    if (!stroked.IsValid())
        {
        err = "Failed to linearize curve geometry with the supplied chordTolerance.";
        return false;
        }
    if (CountCurveVectorPoints(*stroked) > kMaxFacetCount * 3)
        {
        err = "Linearized curve exceeds vertex budget; increase chordTolerance.";
        return false;
        }
    return AppendLinearizedCurveVectorEntries(stroked, outEntries, err);
    }

bool ConvertToOgc(
    PreparedGeometry const& input,
    Utf8StringCR representation,
    double chordTolerance,
    GeometryQueryValue& outValue,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    Utf8String rep = representation;
    rep.Trim();
    rep.ToLower();

    if (rep == "footprint")
        return ComputeFootprint(input, chordTolerance, outValue, isInterrupted, err);

    bool const exact = (rep == "exact" || rep == "lossless");
    if (!exact && rep != "linearize" && rep != "linear")
        {
        err.Sprintf("Unsupported iModel_to_ogc representation '%s'. Supported: 'exact', 'linearize', 'footprint'.", representation.c_str());
        return false;
        }

    if (exact)
        {
        // Verify strictly that every entry is already lossless OGC without approximating anything.
        bvector<OgcAtom> atoms;
        if (!ExtractOgcAtoms(input, "iModel_to_ogc('exact')", atoms, isInterrupted, err))
            return false;
        }
    else if (!IsFinitePositive(chordTolerance))
        {
        err = "iModel_to_ogc('linearize') requires a finite positive chordTolerance.";
        return false;
        }

    // Both representations expand GeometryPart instances into query-space entries, since OGC values cannot reference parts.
    outValue = GeometryQueryValue();
    outValue.m_frame = input.m_value.m_frame;
    outValue.m_coordDim = input.m_value.m_coordDim;
    outValue.m_sourceKind = SourceKind::Ogc;
    outValue.m_approximationTolerance = exact ? input.m_value.m_approximationTolerance : chordTolerance;

    if (input.m_value.m_isEmpty)
        {
        outValue.m_ogcRootType = input.m_value.m_ogcRootType;
        outValue.RecomputeFlagsAndBBox();
        return true;
        }

    bvector<ResolvedEntryRef> refs;
    if (!CollectResolvedEntries(input, refs, isInterrupted, err))
        return false;

    for (ResolvedEntryRef const& ref : refs)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        EntryKind kind = ref.m_entry->m_source->m_kind;
        if (kind == EntryKind::Point || kind == EntryKind::MultiPoint || kind == EntryKind::LineString || kind == EntryKind::Polygon)
            {
            if (!AppendQuerySpaceOgcEntry(ref, outValue.m_entries, err))
                return false;
            continue;
            }

        if (!exact && (kind == EntryKind::CurvePrimitive || kind == EntryKind::CurveVector))
            {
            if (!ConvertLinearizedCurveEntry(ref, chordTolerance, outValue.m_entries, err))
                return false;
            continue;
            }

        err.Sprintf("iModel_to_ogc('%s') cannot convert %s; use iModel_footprint or iModel_tessellate explicitly.", exact ? "exact" : "linearize", EntryKindToString(kind));
        return false;
        }

    if (exact)
        outValue.m_ogcRootType = (input.m_value.m_ogcRootType != OgcType::None) ? input.m_value.m_ogcRootType : InferOgcRootType(outValue.m_entries);
    else
        outValue.m_ogcRootType = InferOgcRootType(outValue.m_entries);

    outValue.RecomputeFlagsAndBBox();
    return true;
    }

bool ComputeFootprint(
    PreparedGeometry const& input,
    double chordTolerance,
    GeometryQueryValue& outValue,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    if (!IsFiniteNonNegative(chordTolerance))
        {
        err = "iModel_footprint requires a finite nonnegative chordTolerance.";
        return false;
        }

    outValue = GeometryQueryValue();
    outValue.m_frame = input.m_value.m_frame;
    outValue.m_coordDim = 2;
    outValue.m_sourceKind = SourceKind::DerivedFootprint;
    outValue.m_approximationTolerance = chordTolerance;

    if (input.m_value.m_isEmpty)
        {
        outValue.m_isEmpty = true;
        outValue.m_ogcRootType = OgcType::Polygon;
        return true;
        }

    bvector<ResolvedEntryRef> refs;
    if (!CollectResolvedEntries(input, refs, isInterrupted, err))
        return false;

    Transform const flatten = FlattenXYTransform();
    bvector<CurveVectorPtr> regionsXY;

    auto addMeshFootprint = [&](PolyfaceQueryCR mesh) -> bool
        {
        PolyfaceVisitorPtr visitor = PolyfaceVisitor::Attach(mesh, false);
        if (!visitor.IsValid())
            return true;
        size_t facetCount = 0;
        while (visitor->AdvanceToNextFace())
            {
            if ((++facetCount & 0x3ffu) == 0 && !CheckInterrupt(isInterrupted, err))
                return false;
            if (facetCount > kMaxFacetCount)
                {
                err = "iModel_footprint facet count exceeds work budget.";
                return false;
                }
            auto const& pts = visitor->Point();
            if (pts.size() < 3)
                continue;
            bvector<DPoint3d> ring;
            ring.reserve(pts.size() + 1);
            for (DPoint3dCR p : pts)
                ring.push_back(ToXY(p));
            if (ring.front().Distance(ring.back()) > kGeomEps)
                ring.push_back(ring.front());
            CurveVectorPtr loop = CurveVector::CreateLinear(ring, CurveVector::BOUNDARY_TYPE_Outer);
            if (!loop.IsValid())
                continue;
            DPoint3d centroid;
            double area = 0.0;
            if (loop->CentroidAreaXY(centroid, area) && std::fabs(area) > 1.0e-12)
                regionsXY.push_back(loop);
            }
        return true;
        };

    for (ResolvedEntryRef const& ref : refs)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        EntryKind kind = ref.m_entry->m_source->m_kind;
        if (kind == EntryKind::TextString || kind == EntryKind::Image)
            {
            err.Sprintf("iModel_footprint cannot project non-mathematical %s entry.", EntryKindToString(kind));
            return false;
            }
        if (kind == EntryKind::Polygon || kind == EntryKind::CurveVector)
            {
            IGeometryPtr g = ref.m_entry->GetGeometry();
            CurveVectorPtr cv = g.IsValid() ? g->GetAsCurveVector() : nullptr;
            if (!cv.IsValid())
                {
                err = "Unreadable CurveVector in iModel_footprint.";
                return false;
                }
            auto const bt = cv->GetBoundaryType();
            bool const isArealRegion = (bt == CurveVector::BOUNDARY_TYPE_Outer
                || bt == CurveVector::BOUNDARY_TYPE_Inner
                || bt == CurveVector::BOUNDARY_TYPE_ParityRegion
                || bt == CurveVector::BOUNDARY_TYPE_UnionRegion);
            if (!isArealRegion)
                {
                err = "iModel_footprint requires areal or volumetric geometry, got open/non-areal CurveVector.";
                return false;
                }
            if (ref.m_isPart && !ref.m_transform.IsIdentity())
                cv = cv->Clone(ref.m_transform);
            if (!cv.IsValid())
                {
                err = "Failed to transform CurveVector in iModel_footprint.";
                return false;
                }
            if (!IsLinearCurveVector(*cv))
                {
                if (!IsFinitePositive(chordTolerance))
                    {
                    err = "iModel_footprint requires a positive chordTolerance for curved geometry.";
                    return false;
                    }
                DRange3d worldRange = DRange3d::NullRange();
                cv->GetRange(worldRange);
                double effectiveTol = chordTolerance;
                if (!ComputeEffectiveChordTolerance(chordTolerance, Transform::FromIdentity(), false, worldRange, false, effectiveTol, err))
                    return false;
                IFacetOptionsPtr opts = IFacetOptions::CreateForCurves();
                opts->SetChordTolerance(effectiveTol);
                cv = cv->Stroke(*opts);
                if (!cv.IsValid())
                    {
                    err = "Failed to stroke curved CurveVector in iModel_footprint.";
                    return false;
                    }
                if (CountCurveVectorPoints(*cv) > kMaxFacetCount * 3)
                    {
                    err = "iModel_footprint stroked curve exceeds vertex budget; increase chordTolerance.";
                    return false;
                    }
                }
            CurveVectorPtr flat = cv->Clone(flatten);
            if (!flat.IsValid())
                {
                err = "Failed to project CurveVector onto XY in iModel_footprint.";
                return false;
                }
            auto addProjectedRegionIfPositiveArea = [&](CurveVectorPtr const& region)
                {
                if (!region.IsValid() || region->empty())
                    return;
                DPoint3d centroid;
                double area = 0.0;
                if (region->CentroidAreaXY(centroid, area) && std::fabs(area) > 1.0e-12)
                    regionsXY.push_back(region);
                };
            if (flat->GetBoundaryType() == CurveVector::BOUNDARY_TYPE_UnionRegion)
                {
                for (ICurvePrimitivePtr const& child : *flat)
                    {
                    auto childCv = child.IsValid() ? child->GetChildCurveVectorCP() : nullptr;
                    if (childCv != nullptr)
                        addProjectedRegionIfPositiveArea(childCv->Clone());
                    }
                }
            else
                {
                addProjectedRegionIfPositiveArea(flat);
                }
            continue;
            }
        if (kind == EntryKind::Polyface)
            {
            PolyfaceHeaderPtr mesh = ref.m_entry->GetMesh();
            if (!mesh.IsValid())
                {
                err = "Unreadable Polyface in iModel_footprint.";
                return false;
                }
            if (ref.m_isPart && !ref.m_transform.IsIdentity())
                {
                mesh = mesh->Clone();
                mesh->Transform(ref.m_transform);
                }
            if (!addMeshFootprint(*mesh))
                return false;
            continue;
            }
        if (kind == EntryKind::SolidPrimitive)
            {
            IGeometryPtr g = ref.m_entry->GetGeometry();
            ISolidPrimitivePtr solid = g.IsValid() ? g->GetAsISolidPrimitive() : nullptr;
            if (!solid.IsValid())
                {
                err = "Unreadable SolidPrimitive in iModel_footprint.";
                return false;
                }
            bool const hasCurves = solid->HasCurvedFaceOrEdge();
            if (hasCurves && !IsFinitePositive(chordTolerance))
                {
                err = "iModel_footprint requires a positive chordTolerance for curved SolidPrimitive.";
                return false;
                }
            IFacetOptionsPtr opts = IFacetOptions::Create();
            if (chordTolerance > 0.0)
                {
                DRange3d localRange = DRange3d::NullRange();
                g->TryGetRange(localRange);
                double localTol = chordTolerance;
                if (!ComputeEffectiveChordTolerance(chordTolerance, ref.m_transform, ref.m_isPart, localRange, hasCurves, localTol, err))
                    return false;
                opts->SetChordTolerance(localTol);
                }
            opts->SetMaxPerFace(3);
            opts->SetConvexFacetsRequired(true);
            IPolyfaceConstructionPtr builder = IPolyfaceConstruction::Create(*opts);
            if (!builder->AddSolidPrimitive(*solid))
                {
                err = "Failed to facet SolidPrimitive for iModel_footprint.";
                return false;
                }
            PolyfaceHeaderPtr mesh = builder->GetClientMeshPtr();
            if (mesh.IsValid())
                {
                if (ref.m_isPart && !ref.m_transform.IsIdentity())
                    mesh->Transform(ref.m_transform);
                if (!addMeshFootprint(*mesh))
                    return false;
                }
            continue;
            }
        if (kind == EntryKind::BsplineSurface)
            {
            if (!IsFinitePositive(chordTolerance))
                {
                err = "iModel_footprint requires a positive chordTolerance for BsplineSurface.";
                return false;
                }
            IGeometryPtr g = ref.m_entry->GetGeometry();
            MSBsplineSurfacePtr surf = g.IsValid() ? g->GetAsMSBsplineSurface() : nullptr;
            if (!surf.IsValid())
                {
                err = "Unreadable BsplineSurface in iModel_footprint.";
                return false;
                }
            DRange3d localRange = DRange3d::NullRange();
            g->TryGetRange(localRange);
            double localTol = chordTolerance;
            if (!ComputeEffectiveChordTolerance(chordTolerance, ref.m_transform, ref.m_isPart, localRange, true, localTol, err))
                return false;
            IFacetOptionsPtr opts = IFacetOptions::Create();
            opts->SetChordTolerance(localTol);
            opts->SetMaxPerFace(3);
            IPolyfaceConstructionPtr builder = IPolyfaceConstruction::Create(*opts);
            builder->Add(*surf);
            PolyfaceHeaderPtr mesh = builder->GetClientMeshPtr();
            if (mesh.IsValid())
                {
                if (ref.m_isPart && !ref.m_transform.IsIdentity())
                    mesh->Transform(ref.m_transform);
                if (!addMeshFootprint(*mesh))
                    return false;
                }
            continue;
            }
        if (kind == EntryKind::BRepEntity)
            {
            if (!IsFinitePositive(chordTolerance))
                {
                err = "iModel_footprint requires a positive chordTolerance for BRepEntity.";
                return false;
                }
            double effectiveTol = chordTolerance;
            if (!ComputeEffectiveChordTolerance(chordTolerance, Transform::FromIdentity(), false, ref.m_worldBox, true, effectiveTol, err))
                return false;
            IBRepEntityPtr entity;
            if (!RestoreBRepForEntry(ref, entity, err))
                return false;
            IFacetOptionsPtr opts = IFacetOptions::Create();
            opts->SetChordTolerance(effectiveTol);
            opts->SetMaxPerFace(3);
            PolyfaceHeaderPtr mesh = T_HOST.GetBRepGeometryAdmin()._FacetEntity(*entity, *opts);
            if (!mesh.IsValid())
                {
                err = "Host BRepGeometryAdmin failed to facet BRepEntity for iModel_footprint.";
                return false;
                }
            if (!addMeshFootprint(*mesh))
                return false;
            continue;
            }
        if (kind == EntryKind::Point || kind == EntryKind::MultiPoint || kind == EntryKind::LineString || kind == EntryKind::CurvePrimitive)
            {
            // Zero-area entries have no occupied 2D area footprint; reject unless caller explicitly selected area/solid entries.
            err.Sprintf("iModel_footprint requires areal or volumetric geometry, got %s.", EntryKindToString(kind));
            return false;
            }
        }

    if (regionsXY.empty())
        {
        outValue.m_isEmpty = true;
        outValue.m_ogcRootType = OgcType::Polygon;
        outValue.RecomputeFlagsAndBBox();
        return true;
        }

    // Union projected XY polygons iteratively (preserving holes accurately via AreaUnion).
    CurveVectorPtr unionRegion = regionsXY[0];
    if (regionsXY.size() == 1 && !IsSingleOgcPolygonCurveVector(*unionRegion))
        {
        CurveVectorPtr reduced = CurveVector::ReduceToCCWAreas(*unionRegion);
        if (!reduced.IsValid() || reduced->empty())
            {
            // Parity cancellation can legitimately yield zero net occupied area.
            outValue.m_isEmpty = true;
            outValue.m_ogcRootType = OgcType::Polygon;
            outValue.RecomputeFlagsAndBBox();
            return true;
            }
        unionRegion = reduced;
        }
    for (size_t i = 1; i < regionsXY.size(); ++i)
        {
        if ((i & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
            return false;
        CurveVectorPtr merged = CurveVector::AreaUnion(*unionRegion, *regionsXY[i]);
        if (!merged.IsValid() || merged->empty())
            {
            err = "iModel_footprint failed to union projected XY regions.";
            return false;
            }
        unionRegion = merged;
        }

    auto emitPolygon = [&](CurveVectorPtr const& poly)
        {
        GeometryEntry entry;
        entry.m_kind = EntryKind::Polygon;
        entry.m_ogcType = OgcType::Polygon;
        BentleyGeometryFlatBuffer::GeometryToBytes(*IGeometry::Create(poly), entry.m_payload);
        DRange3d r;
        if (poly->GetRange(r) && !r.IsNull())
            {
            r.low.z = 0.0;
            r.high.z = 0.0;
            entry.m_subRange = r;
            entry.m_hasSubRange = true;
            }
        outValue.m_entries.push_back(std::move(entry));
        };

    if (unionRegion->GetBoundaryType() == CurveVector::BOUNDARY_TYPE_UnionRegion)
        {
        for (ICurvePrimitivePtr const& child : *unionRegion)
            {
            if (child.IsValid() && child->GetCurvePrimitiveType() == ICurvePrimitive::CURVE_PRIMITIVE_TYPE_CurveVector)
                {
                auto childCv = child->GetChildCurveVectorCP();
                if (childCv != nullptr)
                    emitPolygon(childCv->Clone());
                }
            }
        if (outValue.m_entries.empty())
            {
            err = "iModel_footprint failed to emit projected polygon entries.";
            return false;
            }
        outValue.m_ogcRootType = (outValue.m_entries.size() == 1) ? OgcType::Polygon : OgcType::MultiPolygon;
        }
    else
        {
        emitPolygon(unionRegion);
        outValue.m_ogcRootType = OgcType::Polygon;
        }

    outValue.RecomputeFlagsAndBBox();
    return true;
    }

bool TessellateGeometry(
    PreparedGeometry const& input,
    double chordTolerance,
    GeometryQueryValue& outValue,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    if (!IsFinitePositive(chordTolerance))
        {
        err = "iModel_tessellate requires a finite positive chordTolerance.";
        return false;
        }

    outValue = GeometryQueryValue();
    outValue.m_frame = input.m_value.m_frame;
    outValue.m_coordDim = input.m_value.m_coordDim;
    outValue.m_sourceKind = SourceKind::DerivedTessellated;
    outValue.m_approximationTolerance = chordTolerance;

    if (input.m_value.m_isEmpty)
        {
        outValue.m_isEmpty = true;
        return true;
        }

    bvector<ResolvedEntryRef> refs;
    if (!CollectResolvedEntries(input, refs, isInterrupted, err))
        return false;

    auto createTriOpts = [](double tol) -> IFacetOptionsPtr
        {
        IFacetOptionsPtr opts = IFacetOptions::Create();
        opts->SetChordTolerance(tol);
        opts->SetMaxPerFace(3);
        opts->SetConvexFacetsRequired(true);
        return opts;
        };

    for (ResolvedEntryRef const& ref : refs)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        EntryKind kind = ref.m_entry->m_source->m_kind;
        PolyfaceHeaderPtr mesh;

        if (kind == EntryKind::Polyface)
            {
            mesh = ref.m_entry->GetMesh();
            if (!mesh.IsValid())
                {
                err = "Unreadable Polyface in iModel_tessellate.";
                return false;
                }
            if (ref.m_isPart && !ref.m_transform.IsIdentity())
                {
                mesh = mesh->Clone();
                mesh->Transform(ref.m_transform);
                }
            }
        else if (kind == EntryKind::SolidPrimitive)
            {
            IGeometryPtr g = ref.m_entry->GetGeometry();
            ISolidPrimitivePtr solid = g.IsValid() ? g->GetAsISolidPrimitive() : nullptr;
            if (!solid.IsValid())
                {
                err = "Unreadable SolidPrimitive in iModel_tessellate.";
                return false;
                }
            DRange3d localRange = DRange3d::NullRange();
            g->TryGetRange(localRange);
            double localTol = chordTolerance;
            if (!ComputeEffectiveChordTolerance(chordTolerance, ref.m_transform, ref.m_isPart, localRange, solid->HasCurvedFaceOrEdge(), localTol, err))
                return false;
            IFacetOptionsPtr opts = createTriOpts(localTol);
            IPolyfaceConstructionPtr builder = IPolyfaceConstruction::Create(*opts);
            if (!builder->AddSolidPrimitive(*solid))
                {
                err = "Failed to tessellate SolidPrimitive.";
                return false;
                }
            mesh = builder->GetClientMeshPtr();
            if (mesh.IsValid() && ref.m_isPart && !ref.m_transform.IsIdentity())
                mesh->Transform(ref.m_transform);
            }
        else if (kind == EntryKind::BsplineSurface)
            {
            IGeometryPtr g = ref.m_entry->GetGeometry();
            MSBsplineSurfacePtr surf = g.IsValid() ? g->GetAsMSBsplineSurface() : nullptr;
            if (!surf.IsValid())
                {
                err = "Unreadable BsplineSurface in iModel_tessellate.";
                return false;
                }
            DRange3d localRange = DRange3d::NullRange();
            g->TryGetRange(localRange);
            double localTol = chordTolerance;
            if (!ComputeEffectiveChordTolerance(chordTolerance, ref.m_transform, ref.m_isPart, localRange, true, localTol, err))
                return false;
            IFacetOptionsPtr opts = createTriOpts(localTol);
            IPolyfaceConstructionPtr builder = IPolyfaceConstruction::Create(*opts);
            builder->Add(*surf);
            mesh = builder->GetClientMeshPtr();
            if (mesh.IsValid() && ref.m_isPart && !ref.m_transform.IsIdentity())
                mesh->Transform(ref.m_transform);
            }
        else if (kind == EntryKind::BRepEntity)
            {
            double effectiveTol = chordTolerance;
            if (!ComputeEffectiveChordTolerance(chordTolerance, Transform::FromIdentity(), false, ref.m_worldBox, true, effectiveTol, err))
                return false;
            IBRepEntityPtr entity;
            if (!RestoreBRepForEntry(ref, entity, err))
                return false;
            IFacetOptionsPtr opts = createTriOpts(effectiveTol);
            mesh = T_HOST.GetBRepGeometryAdmin()._FacetEntity(*entity, *opts);
            if (!mesh.IsValid())
                {
                err = "Host BRepGeometryAdmin failed to tessellate BRepEntity.";
                return false;
                }
            }
        else if (kind == EntryKind::Polygon || kind == EntryKind::CurveVector)
            {
            IGeometryPtr g = ref.m_entry->GetGeometry();
            CurveVectorPtr cv = g.IsValid() ? g->GetAsCurveVector() : nullptr;
            if (!cv.IsValid() || (!cv->IsClosedPath() && cv->GetBoundaryType() != CurveVector::BOUNDARY_TYPE_ParityRegion))
                {
                err = "iModel_tessellate only accepts closed regions, surfaces, or solids.";
                return false;
                }
            DRange3d localRange = DRange3d::NullRange();
            g->TryGetRange(localRange);
            double localTol = chordTolerance;
            if (!ComputeEffectiveChordTolerance(chordTolerance, ref.m_transform, ref.m_isPart, localRange, !IsLinearCurveVector(*cv), localTol, err))
                return false;
            IFacetOptionsPtr opts = createTriOpts(localTol);
            IPolyfaceConstructionPtr builder = IPolyfaceConstruction::Create(*opts);
            builder->AddRegion(*cv);
            mesh = builder->GetClientMeshPtr();
            if (mesh.IsValid() && ref.m_isPart && !ref.m_transform.IsIdentity())
                mesh->Transform(ref.m_transform);
            }
        else
            {
            err.Sprintf("iModel_tessellate does not support %s.", EntryKindToString(kind));
            return false;
            }

        if (!mesh.IsValid() || mesh->GetPointCount() == 0)
            {
            err = "Tessellation produced an empty mesh.";
            return false;
            }
        if (mesh->GetPointCount() > kMaxFacetCount * 3)
            {
            err = "Tessellated mesh exceeds vertex budget; increase chordTolerance.";
            return false;
            }

        GeometryEntry entry;
        entry.m_kind = EntryKind::Polyface;
        entry.m_ogcType = OgcType::None;
        BentleyGeometryFlatBuffer::GeometryToBytes(*IGeometry::Create(mesh), entry.m_payload);
        DRange3d r = mesh->PointRange();
        if (!r.IsNull())
            {
            entry.m_subRange = r;
            entry.m_hasSubRange = true;
            }
        outValue.m_entries.push_back(std::move(entry));
        }

    outValue.RecomputeFlagsAndBBox();
    return true;
    }

//=======================================================================================
// 2D OGC Predicates & Metrics
//=======================================================================================
bool OgcDistance2d(PreparedGeometry const& a, PreparedGeometry const& b, std::optional<double>& outDist, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    outDist.reset();
    if (!ValidateSameFrame(a.m_value.m_frame, b.m_value.m_frame, err))
        return false;

    bvector<OgcAtom> atomsA, atomsB;
    if (!ExtractOgcAtoms(a, "ST_Distance", atomsA, isInterrupted, err)
        || !ExtractOgcAtoms(b, "ST_Distance", atomsB, isInterrupted, err))
        return false;

    if (atomsA.empty() || atomsB.empty())
        return true; // PostGIS: ST_Distance with EMPTY returns NULL

    double best = DBL_MAX;
    for (OgcAtom const& ga : atomsA)
        {
        for (OgcAtom const& gb : atomsB)
            {
            if (!CheckInterrupt(isInterrupted, err))
                return false;
            if (BoxDistance2d(ga.m_box, gb.m_box) >= best)
                continue;
            double d = 0.0;
            if (!AtomDistance2d(ga, gb, d, isInterrupted, err))
                return false;
            if (d <= kGeomEps)
                {
                outDist = 0.0;
                return true;
                }
            if (d < best)
                best = d;
            }
        }
    outDist = (best <= kGeomEps) ? 0.0 : best;
    return true;
    }

bool OgcDWithin2d(PreparedGeometry const& a, PreparedGeometry const& b, double maxDistance, bool& outResult, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    outResult = false;
    if (!IsFiniteNonNegative(maxDistance))
        {
        err = "ST_DWithin requires a finite nonnegative distance.";
        return false;
        }
    if (!ValidateSameFrame(a.m_value.m_frame, b.m_value.m_frame, err))
        return false;

    bvector<OgcAtom> atomsA, atomsB;
    if (!ExtractOgcAtoms(a, "ST_DWithin", atomsA, isInterrupted, err)
        || !ExtractOgcAtoms(b, "ST_DWithin", atomsB, isInterrupted, err))
        return false;
    if (atomsA.empty() || atomsB.empty())
        return true;

    // Element-level XY bounding-box prune before pairwise exact tests.
    if (a.m_value.m_hasBBox && b.m_value.m_hasBBox && BoxDistance2d(a.m_value.m_bbox, b.m_value.m_bbox) > maxDistance + kGeomEps)
        return true;

    for (OgcAtom const& ga : atomsA)
        {
        for (OgcAtom const& gb : atomsB)
            {
            if (!CheckInterrupt(isInterrupted, err))
                return false;
            if (BoxDistance2d(ga.m_box, gb.m_box) > maxDistance + kGeomEps)
                continue;
            double d = 0.0;
            if (!AtomDistance2d(ga, gb, d, isInterrupted, err))
                return false;
            if (d <= maxDistance + kGeomEps)
                {
                outResult = true;
                return true;
                }
            }
        }
    return true;
    }

bool OgcIntersects2d(PreparedGeometry const& a, PreparedGeometry const& b, bool& outResult, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    return OgcDWithin2d(a, b, 0.0, outResult, isInterrupted, err);
    }

bool OgcContains2d(PreparedGeometry const& a, PreparedGeometry const& b, bool& outResult, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    outResult = false;
    if (!ValidateSameFrame(a.m_value.m_frame, b.m_value.m_frame, err))
        return false;

    bvector<OgcAtom> atomsA, atomsB;
    if (!ExtractOgcAtoms(a, "ST_Contains", atomsA, isInterrupted, err)
        || !ExtractOgcAtoms(b, "ST_Contains", atomsB, isInterrupted, err))
        return false;

    // PostGIS / OGC: EMPTY contains nothing and is contained by nothing.
    if (atomsA.empty() || atomsB.empty())
        return true;

    // Quick XY reject on exact atom extents (m_value.m_bbox may be a looser placement range).
    DRange3d boxA = DRange3d::NullRange();
    DRange3d boxB = DRange3d::NullRange();
    for (OgcAtom const& ga : atomsA)
        boxA.Extend(ga.m_box);
    for (OgcAtom const& gb : atomsB)
        boxB.Extend(gb.m_box);
    if (boxB.low.x < boxA.low.x - kGeomEps || boxB.high.x > boxA.high.x + kGeomEps
        || boxB.low.y < boxA.low.y - kGeomEps || boxB.high.y > boxA.high.y + kGeomEps)
        return true;

    // Check every atom of B against A:
    // 1. Every point of B must lie inside or on boundary of A.
    // 2. At least one interior point of B must lie in the INTERIOR of A.
    bool anyBInteriorInAInterior = false;
    CurveVectorPtr unionPolyA;
    if (!UnionPolygonsXY(atomsA, unionPolyA, isInterrupted, err))
        return false;
    bvector<DPoint3d> oddLineEndpointsA;
    if (!CollectOddLineEndpoints2d(atomsA, oddLineEndpointsA, isInterrupted, err))
        return false;

    for (OgcAtom const& gb : atomsB)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;

        if (gb.m_kind == OgcAtomKind::Point)
            {
            bool inInterior = false;
            if (!ClassifyPointInGeometry2d(gb.m_point, unionPolyA, atomsA, oddLineEndpointsA, inInterior))
                return true;
            if (inInterior)
                anyBInteriorInAInterior = true;
            }
        else if (gb.m_kind == OgcAtomKind::LineString)
            {
            bool hasNonDegenerateSeg = false;
            bool degenerateInInterior = false;
            for (size_t i = 0; i + 1 < gb.m_linePoints.size(); ++i)
                {
                if ((i & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                    return false;
                DPoint3dCR p0 = gb.m_linePoints[i];
                DPoint3dCR p1 = gb.m_linePoints[i + 1];
                bool inInt0 = false, inInt1 = false;
                if (!ClassifyPointInGeometry2d(p0, unionPolyA, atomsA, oddLineEndpointsA, inInt0)
                    || !ClassifyPointInGeometry2d(p1, unionPolyA, atomsA, oddLineEndpointsA, inInt1))
                    return true;

                double const segLen = DistXY(p0, p1);
                if (segLen <= kGeomEps)
                    {
                    if (inInt0)
                        degenerateInInterior = true;
                    continue;
                    }
                hasNonDegenerateSeg = true;

                // Partition [0, 1] at every intersection with A's polygon boundaries and A's LineString vertices/crossings
                // so every sub-segment is homogeneous across polygons, lines, and mixed GeometryCollections.
                bvector<double> fracs = { 0.0, 1.0 };
                double const invLenSq = 1.0 / (segLen * segLen);
                auto projectOntoSeg = [&](DPoint3dCR q) -> double
                    {
                    double const t = ((q.x - p0.x) * (p1.x - p0.x) + (q.y - p0.y) * (p1.y - p0.y)) * invLenSq;
                    return std::clamp(t, 0.0, 1.0);
                    };

                if (unionPolyA.IsValid())
                    {
                    CurveVectorPtr segCv = CurveVector::CreateLinear(bvector<DPoint3d>{ ToXY(p0), ToXY(p1) }, CurveVector::BOUNDARY_TYPE_Open);
                    CurveVectorPtr interSeg = CurveVector::Create(CurveVector::BOUNDARY_TYPE_None);
                    CurveVectorPtr interPoly = CurveVector::Create(CurveVector::BOUNDARY_TYPE_None);
                    CurveCurve::IntersectionsXY(*interSeg, *interPoly, *segCv, *unionPolyA, nullptr);
                    for (ICurvePrimitivePtr const& hit : *interSeg)
                        {
                        DPoint3d hs, he;
                        if (hit.IsValid() && hit->GetStartEnd(hs, he))
                            {
                            fracs.push_back(projectOntoSeg(hs));
                            fracs.push_back(projectOntoSeg(he));
                            }
                        }
                    }

                size_t crossOps = 0;
                for (OgcAtom const& ga : atomsA)
                    {
                    if (ga.m_kind != OgcAtomKind::LineString)
                        continue;
                    for (size_t j = 0; j + 1 < ga.m_linePoints.size(); ++j)
                        {
                        if ((++crossOps & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                            return false;
                        DPoint3dCR q0 = ga.m_linePoints[j];
                        DPoint3dCR q1 = ga.m_linePoints[j + 1];
                        if (PointToSegmentDistance2d(q0, p0, p1) <= kGeomEps)
                            fracs.push_back(projectOntoSeg(q0));
                        if (PointToSegmentDistance2d(q1, p0, p1) <= kGeomEps)
                            fracs.push_back(projectOntoSeg(q1));
                        double crossT = 0.0;
                        if (TrySegmentCrossingFraction2d(p0, p1, q0, q1, crossT))
                            fracs.push_back(crossT);
                        }
                    }

                std::sort(fracs.begin(), fracs.end());
                for (size_t k = 0; k + 1 < fracs.size(); ++k)
                    {
                    if ((k & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                        return false;
                    if (fracs[k + 1] - fracs[k] <= 1.0e-9)
                        continue;
                    double const fm = 0.5 * (fracs[k] + fracs[k + 1]);
                    DPoint3d const sample = DPoint3d::FromInterpolate(p0, fm, p1);
                    bool sampleInInterior = false;
                    if (!ClassifyPointInGeometry2d(sample, unionPolyA, atomsA, oddLineEndpointsA, sampleInInterior))
                        return true;
                    if (sampleInInterior)
                        anyBInteriorInAInterior = true;
                    }
                }
            if (!hasNonDegenerateSeg && degenerateInInterior)
                anyBInteriorInAInterior = true;
            }
        else if (gb.m_kind == OgcAtomKind::Polygon)
            {
            if (!unionPolyA.IsValid())
                return true; // A 0D/1D geometry cannot contain a 2D Polygon.
            // Exact area difference B \ A must have zero area, and B \cap A must have positive area!
            CurveVectorPtr diff = CurveVector::AreaDifference(*gb.m_curveVectorXY, *unionPolyA);
            DPoint3d centroid;
            double diffArea = 0.0;
            if (diff.IsValid() && !diff->empty() && diff->CentroidAreaXY(centroid, diffArea) && std::fabs(diffArea) > 1.0e-9)
                return true;
            double bArea = 0.0;
            if (gb.m_curveVectorXY->CentroidAreaXY(centroid, bArea) && std::fabs(bArea) > 1.0e-9)
                anyBInteriorInAInterior = true;
            }
        }

    outResult = anyBInteriorInAInterior;
    return true;
    }

bool OgcWithin2d(PreparedGeometry const& a, PreparedGeometry const& b, bool& outResult, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    return OgcContains2d(b, a, outResult, isInterrupted, err);
    }

bool OgcLength2d(PreparedGeometry const& a, double& outLength, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    outLength = 0.0;
    bvector<OgcAtom> atoms;
    if (!ExtractOgcAtoms(a, "ST_Length", atoms, isInterrupted, err))
        return false;
    for (OgcAtom const& atom : atoms)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        if (atom.m_kind == OgcAtomKind::LineString)
            {
            for (size_t i = 0; i + 1 < atom.m_linePoints.size(); ++i)
                outLength += DistXY(atom.m_linePoints[i], atom.m_linePoints[i + 1]);
            }
        }
    return true;
    }

bool OgcArea2d(PreparedGeometry const& a, double& outArea, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    outArea = 0.0;
    bvector<OgcAtom> atoms;
    if (!ExtractOgcAtoms(a, "ST_Area", atoms, isInterrupted, err))
        return false;
    for (OgcAtom const& atom : atoms)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        if (atom.m_kind == OgcAtomKind::Polygon && atom.m_curveVectorXY.IsValid())
            {
            DPoint3d centroid;
            double area = 0.0;
            if (atom.m_curveVectorXY->CentroidAreaXY(centroid, area))
                outArea += std::fabs(area);
            }
        }
    return true;
    }

//=======================================================================================
// 3D OGC Predicates & Metrics
//=======================================================================================
static bool Validate3dDimensionCompatibility(PreparedGeometry const& a, PreparedGeometry const& b, Utf8CP opName, Utf8StringR err)
    {
    if (a.m_value.m_coordDim != b.m_value.m_coordDim)
        {
        err.Sprintf("%s rejects mixed %uD and %uD inputs without silently lifting missing Z to 0.",
            opName, a.m_value.m_coordDim, b.m_value.m_coordDim);
        return false;
        }
    return true;
    }

bool ValidateOgc3dQueryGeometry(PreparedGeometry const& geom, Utf8CP opName, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    if (geom.m_value.m_coordDim != 3)
        {
        err.Sprintf("%s requires 3D OGC-compatible geometry (got %uD).", opName, geom.m_value.m_coordDim);
        return false;
        }
    if (geom.m_value.m_isEmpty)
        return true;
    bvector<OgcAtom> atoms;
    return ExtractOgcAtoms(geom, opName, atoms, isInterrupted, err);
    }

bool Ogc3DDistance(PreparedGeometry const& a, PreparedGeometry const& b, std::optional<double>& outDist, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    outDist.reset();
    if (!ValidateSameFrame(a.m_value.m_frame, b.m_value.m_frame, err))
        return false;
    if (!Validate3dDimensionCompatibility(a, b, "ST_3DDistance", err))
        return false;

    bvector<OgcAtom> atomsA, atomsB;
    if (!ExtractOgcAtoms(a, "ST_3DDistance", atomsA, isInterrupted, err)
        || !ExtractOgcAtoms(b, "ST_3DDistance", atomsB, isInterrupted, err))
        return false;
    if (atomsA.empty() || atomsB.empty())
        return true;

    double best = DBL_MAX;
    for (OgcAtom const& ga : atomsA)
        {
        for (OgcAtom const& gb : atomsB)
            {
            if (!CheckInterrupt(isInterrupted, err))
                return false;
            if (BoxDistance3d(ga.m_box, gb.m_box) >= best)
                continue;
            double d = 0.0;
            if (!AtomDistance3d(ga, gb, d, isInterrupted, err))
                return false;
            if (d <= kGeomEps)
                {
                outDist = 0.0;
                return true;
                }
            if (d < best)
                best = d;
            }
        }
    outDist = (best <= kGeomEps) ? 0.0 : best;
    return true;
    }

bool Ogc3DDWithin(PreparedGeometry const& a, PreparedGeometry const& b, double maxDistance, bool& outResult, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    outResult = false;
    if (!IsFiniteNonNegative(maxDistance))
        {
        err = "ST_3DDWithin requires a finite nonnegative distance.";
        return false;
        }
    if (!ValidateSameFrame(a.m_value.m_frame, b.m_value.m_frame, err))
        return false;
    if (!Validate3dDimensionCompatibility(a, b, "ST_3DDWithin", err))
        return false;

    bvector<OgcAtom> atomsA, atomsB;
    if (!ExtractOgcAtoms(a, "ST_3DDWithin", atomsA, isInterrupted, err)
        || !ExtractOgcAtoms(b, "ST_3DDWithin", atomsB, isInterrupted, err))
        return false;
    if (atomsA.empty() || atomsB.empty())
        return true;

    if (a.m_value.m_hasBBox && b.m_value.m_hasBBox && BoxDistance3d(a.m_value.m_bbox, b.m_value.m_bbox) > maxDistance + kGeomEps)
        return true;

    for (OgcAtom const& ga : atomsA)
        {
        for (OgcAtom const& gb : atomsB)
            {
            if (!CheckInterrupt(isInterrupted, err))
                return false;
            if (BoxDistance3d(ga.m_box, gb.m_box) > maxDistance + kGeomEps)
                continue;
            double d = 0.0;
            if (!AtomDistance3d(ga, gb, d, isInterrupted, err))
                return false;
            if (d <= maxDistance + kGeomEps)
                {
                outResult = true;
                return true;
                }
            }
        }
    return true;
    }

bool Ogc3DIntersects(PreparedGeometry const& a, PreparedGeometry const& b, bool& outResult, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    return Ogc3DDWithin(a, b, 0.0, outResult, isInterrupted, err);
    }

bool Ogc3DLength(PreparedGeometry const& a, double& outLength, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    outLength = 0.0;
    bvector<OgcAtom> atoms;
    if (!ExtractOgcAtoms(a, "ST_3DLength", atoms, isInterrupted, err))
        return false;
    for (OgcAtom const& atom : atoms)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        if (atom.m_kind == OgcAtomKind::LineString)
            {
            for (size_t i = 0; i + 1 < atom.m_linePoints.size(); ++i)
                outLength += atom.m_linePoints[i].Distance(atom.m_linePoints[i + 1]);
            }
        }
    return true;
    }

//=======================================================================================
// Strict Native Engineering Solid Operations (iModel_*)
//=======================================================================================
bool NativeIsSolid(PreparedGeometry const& input, bool& outIsSolid, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    outIsSolid = false;
    if (input.m_value.m_isEmpty)
        return true;

    bvector<ResolvedEntryRef> refs;
    if (!CollectResolvedEntries(input, refs, isInterrupted, err))
        return false;
    if (refs.empty())
        return true;

    for (ResolvedEntryRef const& ref : refs)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        double detScale = 1.0;
        if (ref.m_isPart && !ref.m_transform.IsIdentity())
            {
            RotMatrix mat;
            ref.m_transform.GetMatrix(mat);
            detScale = std::fabs(mat.Determinant());
            if (!std::isfinite(detScale) || detScale <= 1.0e-12)
                return true;
            }
        EntryKind kind = ref.m_entry->m_source->m_kind;
        if (kind == EntryKind::SolidPrimitive)
            {
            IGeometryPtr g = ref.m_entry->GetGeometry();
            ISolidPrimitivePtr solid = g.IsValid() ? g->GetAsISolidPrimitive() : nullptr;
            if (!solid.IsValid() || !solid->IsClosedVolume())
                return true;
            }
        else if (kind == EntryKind::Polyface)
            {
            PolyfaceHeaderPtr mesh = ref.m_entry->GetMesh();
            if (!mesh.IsValid() || !mesh->IsClosedByEdgePairing())
                return true;
            ValidatedDouble vol = mesh->ValidatedVolume();
            if (!vol.IsValid() || std::fabs(vol.Value()) * detScale <= 1.0e-12)
                return true;
            }
        else if (kind == EntryKind::BRepEntity)
            {
            IBRepEntityPtr entity;
            if (!RestoreBRepForEntry(ref, entity, err))
                return false;
            if (entity->GetEntityType() != IBRepEntity::EntityType::Solid)
                return true;
            }
        else
            {
            return true;
            }
        }

    outIsSolid = true;
    return true;
    }

bool NativeVolume(PreparedGeometry const& input, double& outVolume, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    outVolume = 0.0;
    if (input.m_value.m_isEmpty)
        {
        err = "iModel_volume requires a validated closed solid, got EMPTY geometry.";
        return false;
        }

    bvector<ResolvedEntryRef> refs;
    if (!CollectResolvedEntries(input, refs, isInterrupted, err))
        return false;

    if (refs.size() != 1)
        {
        err.Sprintf("iModel_volume requires a single validated solid entry (got %zu entries; overlapping solids are not implicitly unioned). "
                    "Query individual entries with GeomVLib.GeometryEntries and iModel_is_solid(p.Geometry) = 1.",
            refs.size());
        return false;
        }

    ResolvedEntryRef const& ref = refs[0];
    EntryKind kind = ref.m_entry->m_source->m_kind;
    double detScale = 1.0;
    if (ref.m_isPart && !ref.m_transform.IsIdentity())
        {
        RotMatrix mat;
        ref.m_transform.GetMatrix(mat);
        detScale = std::fabs(mat.Determinant());
        if (!std::isfinite(detScale) || detScale <= 1.0e-12)
            {
            err = "iModel_volume rejected GeometryPart instance with singular or degenerate transform (zero volume).";
            return false;
            }
        }

    if (kind == EntryKind::SolidPrimitive)
        {
        IGeometryPtr g = ref.m_entry->GetGeometry();
        ISolidPrimitivePtr solid = g.IsValid() ? g->GetAsISolidPrimitive() : nullptr;
        if (!solid.IsValid() || !solid->IsClosedVolume())
            {
            err = "iModel_volume requires a closed SolidPrimitive.";
            return false;
            }
        double vol = 0.0;
        DVec3d centroid, moments;
        RotMatrix axes;
        if (!solid->ComputePrincipalMoments(vol, centroid, axes, moments))
            {
            err = "Exact analytic volume is unavailable for this SolidPrimitive (no silent faceting). "
                  "Use explicit iModel_tessellate(geom, chordTolerance) if faceted volume is acceptable.";
            return false;
            }
        outVolume = std::fabs(vol) * detScale;
        return true;
        }

    if (kind == EntryKind::Polyface)
        {
        PolyfaceHeaderPtr mesh = ref.m_entry->GetMesh();
        if (!mesh.IsValid() || !mesh->IsClosedByEdgePairing())
            {
            err = "iModel_volume rejected Polyface: mesh is not closed by edge pairing.";
            return false;
            }
        ValidatedDouble vol = mesh->ValidatedVolume();
        if (!vol.IsValid())
            {
            err = "iModel_volume rejected Polyface: ValidatedVolume failed closure check.";
            return false;
            }
        outVolume = std::fabs(vol.Value()) * detScale;
        return true;
        }

    if (kind == EntryKind::BRepEntity)
        {
        IBRepEntityPtr entity;
        if (!RestoreBRepForEntry(ref, entity, err))
            return false;
        if (entity->GetEntityType() != IBRepEntity::EntityType::Solid)
            {
            err = "iModel_volume rejected BRepEntity: entity is not a solid body.";
            return false;
            }
        double volume = 0.0, area = 0.0, iXY = 0.0, iXZ = 0.0, iYZ = 0.0;
        DPoint3d centroid, moments;
        if (SUCCESS != T_HOST.GetBRepGeometryAdmin()._GetVolumeProperties(*entity, volume, area, centroid, moments, iXY, iXZ, iYZ, 1.0e-6))
            {
            err = "Host BRepGeometryAdmin failed to compute BRep volume properties.";
            return false;
            }
        outVolume = std::fabs(volume);
        return true;
        }

    err.Sprintf("iModel_volume requires a validated closed solid, got %s.", EntryKindToString(kind));
    return false;
    }

bool NativeSurfaceArea(PreparedGeometry const& input, double& outArea, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    outArea = 0.0;
    if (input.m_value.m_isEmpty)
        {
        err = "iModel_surface_area requires a surface or solid entry, got EMPTY geometry.";
        return false;
        }

    bvector<ResolvedEntryRef> refs;
    if (!CollectResolvedEntries(input, refs, isInterrupted, err))
        return false;

    if (refs.size() != 1)
        {
        err.Sprintf("iModel_surface_area requires a single surface or solid entry (got %zu entries). "
                    "Query individual entries with GeomVLib.GeometryEntries.",
            refs.size());
        return false;
        }

    ResolvedEntryRef const& ref = refs[0];
    EntryKind kind = ref.m_entry->m_source->m_kind;
    RotMatrix rigidCols;
    double signedScale = 1.0;
    bool isRigidScale = !ref.m_isPart || ref.m_transform.IsIdentity() || ref.m_transform.Matrix().IsRigidSignedScale(rigidCols, signedScale);

    if (kind == EntryKind::SolidPrimitive)
        {
        IGeometryPtr g = ref.m_entry->GetGeometry();
        ISolidPrimitivePtr solid = g.IsValid() ? g->GetAsISolidPrimitive() : nullptr;
        if (!solid.IsValid())
            {
            err = "Unreadable SolidPrimitive in iModel_surface_area.";
            return false;
            }
        if (ref.m_isPart && !isRigidScale)
            {
            solid = solid->Clone();
            if (!solid.IsValid() || !solid->TransformInPlace(ref.m_transform))
                {
                err = "Exact analytic surface area cannot apply this non-rigid part transform to SolidPrimitive; "
                      "use explicit iModel_tessellate(geom, chordTolerance).";
                return false;
                }
            signedScale = 1.0;
            }
        double area = 0.0;
        DVec3d centroid, moments;
        RotMatrix axes;
        if (!solid->ComputePrincipalAreaMoments(area, centroid, axes, moments) || !std::isfinite(area))
            {
            err = "Exact analytic surface area is unavailable for this SolidPrimitive (no silent faceting). "
                  "Use explicit iModel_tessellate(geom, chordTolerance) if faceted area is acceptable.";
            return false;
            }
        outArea = std::fabs(area) * signedScale * signedScale;
        return true;
        }

    if (kind == EntryKind::Polyface)
        {
        PolyfaceHeaderPtr mesh = ref.m_entry->GetMesh();
        if (!mesh.IsValid())
            {
            err = "Unreadable Polyface in iModel_surface_area.";
            return false;
            }
        if (ref.m_isPart && !isRigidScale)
            {
            mesh = mesh->Clone();
            mesh->Transform(ref.m_transform);
            signedScale = 1.0;
            }
        outArea = std::fabs(mesh->SumFacetAreas()) * signedScale * signedScale;
        return true;
        }

    if (kind == EntryKind::BsplineSurface)
        {
        IGeometryPtr g = ref.m_entry->GetGeometry();
        MSBsplineSurfacePtr surf = g.IsValid() ? g->GetAsMSBsplineSurface() : nullptr;
        if (!surf.IsValid())
            {
            err = "Unreadable BsplineSurface in iModel_surface_area.";
            return false;
            }
        if (ref.m_isPart && !isRigidScale)
            {
            surf = surf->CreateCopyTransformed(ref.m_transform);
            if (!surf.IsValid())
                {
                err = "Failed to apply part transform to BsplineSurface in iModel_surface_area.";
                return false;
                }
            signedScale = 1.0;
            }
        double area = 0.0;
        DVec3d centroid, moments;
        RotMatrix axes;
        if (!surf->ComputePrincipalAreaMoments(area, centroid, axes, moments) || !std::isfinite(area))
            {
            err = "Unable to compute surface area for BsplineSurface.";
            return false;
            }
        outArea = std::fabs(area) * signedScale * signedScale;
        return true;
        }

    if (kind == EntryKind::Polygon || kind == EntryKind::CurveVector)
        {
        IGeometryPtr g = ref.m_entry->GetGeometry();
        CurveVectorPtr cv = g.IsValid() ? g->GetAsCurveVector() : nullptr;
        if (!cv.IsValid())
            {
            err = "Unreadable CurveVector in iModel_surface_area.";
            return false;
            }
        if (ref.m_isPart && !ref.m_transform.IsIdentity())
            {
            cv = cv->Clone(ref.m_transform);
            if (!cv.IsValid())
                {
                err = "Failed to apply part transform to CurveVector in iModel_surface_area.";
                return false;
                }
            }
        DPoint3d centroid;
        DVec3d normal;
        double area = 0.0;
        if (!cv->CentroidNormalArea(centroid, normal, area))
            {
            err = "iModel_surface_area requires a closed planar region for CurveVector.";
            return false;
            }
        outArea = std::fabs(area);
        return true;
        }

    if (kind == EntryKind::BRepEntity)
        {
        IBRepEntityPtr entity;
        if (!RestoreBRepForEntry(ref, entity, err))
            return false;
        if (entity->GetEntityType() != IBRepEntity::EntityType::Solid && entity->GetEntityType() != IBRepEntity::EntityType::Sheet)
            {
            err = "iModel_surface_area requires a BRep solid or sheet body.";
            return false;
            }
        double area = 0.0, perimeter = 0.0, iXY = 0.0, iXZ = 0.0, iYZ = 0.0;
        DPoint3d centroid, moments;
        if (SUCCESS != T_HOST.GetBRepGeometryAdmin()._GetAreaProperties(*entity, area, perimeter, centroid, moments, iXY, iXZ, iYZ, 1.0e-6))
            {
            err = "Host BRepGeometryAdmin failed to compute BRep surface area properties.";
            return false;
            }
        outArea = std::fabs(area);
        return true;
        }

    err.Sprintf("iModel_surface_area requires a solid, mesh, B-spline surface, or closed region, got %s.", EntryKindToString(kind));
    return false;
    }

bool NativeSolidDistance(
    PreparedGeometry const& a,
    PreparedGeometry const& b,
    double maxCutoffOrNeg,
    std::optional<double>& outDist,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    outDist.reset();
    if (!ValidateSameFrame(a.m_value.m_frame, b.m_value.m_frame, err))
        return false;
    if (a.m_value.m_isEmpty || b.m_value.m_isEmpty)
        return true;

    bvector<ResolvedEntryRef> refsA, refsB;
    if (!CollectResolvedEntries(a, refsA, isInterrupted, err)
        || !CollectResolvedEntries(b, refsB, isInterrupted, err))
        return false;
    if (refsA.empty() || refsB.empty())
        return true;

    // Validate and prepare all entries strictly once before pruning so non-solid / unsupported BRep
    // inputs never silently return false/large distance, and planar SolidPrimitives are not re-faceted per pair.
    bvector<ValidatedSolidMesh> solidsA;
    solidsA.reserve(refsA.size());
    for (ResolvedEntryRef const& r : refsA)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        ValidatedSolidMesh sm;
        if (!ValidateAndGetExactSolidMesh(r, sm, err))
            return false;
        solidsA.push_back(std::move(sm));
        }

    bvector<ValidatedSolidMesh> solidsB;
    solidsB.reserve(refsB.size());
    for (ResolvedEntryRef const& r : refsB)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        ValidatedSolidMesh sm;
        if (!ValidateAndGetExactSolidMesh(r, sm, err))
            return false;
        solidsB.push_back(std::move(sm));
        }

    // Element-level AABB prune when a finite cutoff is supplied (DWithin / Intersects).
    if (maxCutoffOrNeg >= 0.0 && a.m_value.m_hasBBox && b.m_value.m_hasBBox)
        {
        double elemBoxDist = BoxDistance3d(a.m_value.m_bbox, b.m_value.m_bbox);
        if (elemBoxDist > maxCutoffOrNeg + kGeomEps)
            {
            outDist = elemBoxDist;
            return true;
            }
        }

    double best = DBL_MAX;
    double activeCutoff = maxCutoffOrNeg;

    for (ValidatedSolidMesh const& sa : solidsA)
        {
        for (ValidatedSolidMesh const& sb : solidsB)
            {
            if (!CheckInterrupt(isInterrupted, err))
                return false;

            // Prune entry pair using SubGraphicRange against current best / cutoff!
            if (sa.m_hasBox && sb.m_hasBox)
                {
                double subDist = BoxDistance3d(sa.m_worldBox, sb.m_worldBox);
                if (subDist >= best)
                    continue;
                if (activeCutoff >= 0.0 && subDist > activeCutoff + kGeomEps)
                    continue;
                }

            double d = 0.0;
            double pairCutoff = (best < DBL_MAX)
                ? (activeCutoff >= 0.0 ? std::min(activeCutoff, best) : best)
                : activeCutoff;
            if (!ComputeSolidPairDistance(sa, sb, pairCutoff, d, isInterrupted, err))
                return false;

            if (d <= kGeomEps)
                {
                outDist = 0.0;
                return true;
                }
            if (d < best)
                best = d;
            if (maxCutoffOrNeg >= 0.0 && best <= maxCutoffOrNeg + kGeomEps)
                {
                outDist = best;
                return true; // Early exit for DWithin!
                }
            }
        }

    outDist = (best < DBL_MAX) ? best : (maxCutoffOrNeg >= 0.0 ? maxCutoffOrNeg + 1.0 : 0.0);
    return true;
    }

bool NativeSolidIntersects(PreparedGeometry const& a, PreparedGeometry const& b, bool& outResult, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    return NativeSolidDWithin(a, b, 0.0, outResult, isInterrupted, err);
    }

bool NativeSolidDWithin(PreparedGeometry const& a, PreparedGeometry const& b, double maxDistance, bool& outResult, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    outResult = false;
    if (!IsFiniteNonNegative(maxDistance))
        {
        err = "iModel_solid_dwithin requires a finite nonnegative distance.";
        return false;
        }
    std::optional<double> dist;
    if (!NativeSolidDistance(a, b, maxDistance, dist, isInterrupted, err))
        return false;
    outResult = dist.has_value() && (*dist <= maxDistance + kGeomEps);
    return true;
    }

} // namespace GeometryQuery

END_BENTLEY_DGN_NAMESPACE
