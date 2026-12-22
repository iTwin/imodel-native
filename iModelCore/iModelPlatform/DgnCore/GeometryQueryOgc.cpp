/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include "DgnPlatformInternal.h"
#include "GeometryQueryOpsInternal.h"
#include <DgnPlatform/DgnGeoCoord.h>
#include <Vu/VuApi.h>
#include <algorithm>
#include <limits>
#include <mutex>
#include <unordered_map>

BEGIN_BENTLEY_DGN_NAMESPACE

namespace GeometryQuery {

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
    PreparedGeometry const& m_owner;
    OgcAtomKind         m_kind = OgcAtomKind::Point;
    DRange3d            m_box  = DRange3d::NullRange();
    DPoint3d            m_point = DPoint3d::FromZero();
    bvector<DPoint3d>   m_linePoints;  // for LineString
    CurveVectorPtr      m_curveVector; // world-space 3D CurveVector (for LineString or Polygon)
    CurveVectorPtr      m_curveVectorXY; // Z=0 projection for 2D XY operations
    size_t              m_vertexCount = 1; // Work-budget weight for pairwise exact evaluation
    mutable PolyfaceHeaderPtr               m_triMesh;  // Lazily built exact triangulation (Polygon, 3D ops)
    mutable PolyfaceIndexedHeapRangeTreePtr m_triTree;

    explicit OgcAtom(PreparedGeometry const& owner) : m_owner(owner) {}
};

namespace {

//=======================================================================================
// Bounds total pairwise exact work (segment-pair tests) so a single row cannot run unbounded.
//=======================================================================================
struct ExactWorkBudget
{
    size_t m_used = 0;

    bool Charge(size_t units, Utf8CP opName, Utf8StringR err)
        {
        if (units > kMaxExactWorkUnits - std::min(m_used, kMaxExactWorkUnits))
            {
            err.Sprintf("%s exceeds the exact geometry work budget (%zu segment-pair tests). "
                        "Simplify or subdivide the inputs, or prefilter with iModel_bbox / ST_DWithin.",
                opName, kMaxExactWorkUnits);
            return false;
            }
        m_used += units;
        return true;
        }

    bool ChargePair(OgcAtom const& a, OgcAtom const& b, Utf8CP opName, Utf8StringR err)
        {
        size_t const na = std::max<size_t>(1, a.m_vertexCount);
        size_t const nb = std::max<size_t>(1, b.m_vertexCount);
        size_t const units = (na > kMaxExactWorkUnits / nb) ? (kMaxExactWorkUnits + 1) : na * nb;
        return Charge(units, opName, err);
        }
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
    size_t vertices = 0;
    auto append = [&](OgcAtom&& atom)
        {
        if (atom.m_kind == OgcAtomKind::LineString)
            atom.m_vertexCount = atom.m_linePoints.size();
        else if (atom.m_kind == OgcAtomKind::Polygon)
            atom.m_vertexCount = CountCurveVectorPoints(*atom.m_curveVector);
        if (outAtoms.size() >= kMaxEntriesPerValue || atom.m_vertexCount > kMaxExactWorkUnits - vertices)
            {
            err = "Expanded OGC geometry exceeds the atom or vertex work budget.";
            return false;
            }
        vertices += atom.m_vertexCount;
        outAtoms.push_back(std::move(atom));
        return true;
        };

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
        if (kind == EntryKind::CurvePrimitive)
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

        if (kind == EntryKind::CurveVector)
            {
            auto cv = geom->GetAsCurveVector();
            OgcType inferredType = OgcType::None;
            bvector<LinearOgcMember> members;
            Utf8String decomposeErr;
            if (!cv.IsValid() || !TryDecomposeLinearCurveVectorToOgc(*cv, inferredType, members, decomposeErr))
                {
                err.Sprintf("%s requires linear OGC geometry, but input contains curved %s. "
                            "Use explicit iModel_to_ogc(geom, 'linearize', chordTolerance) or iModel_footprint(geom, chordTolerance).",
                    opName, EntryKindToString(kind));
                return false;
                }
            for (LinearOgcMember& m : members)
                {
                OgcAtom atom(prep);
                if (m.m_kind == LinearOgcMember::Kind::Point)
                    {
                    atom.m_kind = OgcAtomKind::Point;
                    atom.m_point = m.m_point;
                    atom.m_box = DRange3d::From(m.m_point);
                    }
                else if (m.m_kind == LinearOgcMember::Kind::LineString)
                    {
                    if (m.m_linePoints.size() < 2)
                        continue;
                    atom.m_kind = OgcAtomKind::LineString;
                    atom.m_linePoints = std::move(m.m_linePoints);
                    atom.m_curveVector = CurveVector::CreateLinear(atom.m_linePoints, CurveVector::BOUNDARY_TYPE_Open);
                    atom.m_curveVector->GetRange(atom.m_box);
                    atom.m_curveVectorXY = atom.m_curveVector->Clone(flatten);
                    }
                else
                    {
                    if (!m.m_polygonCv.IsValid())
                        continue;
                    atom.m_kind = OgcAtomKind::Polygon;
                    atom.m_curveVector = m.m_polygonCv;
                    atom.m_curveVector->GetRange(atom.m_box);
                    atom.m_curveVectorXY = atom.m_curveVector->Clone(flatten);
                    }
                if (!append(std::move(atom)))
                    return false;
                }
            continue;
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
            OgcAtom atom(prep);
            atom.m_kind = OgcAtomKind::Point;
            atom.m_point = pt;
            atom.m_box = DRange3d::From(pt);
            if (!append(std::move(atom)))
                return false;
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
                if ((outAtoms.size() & 0x3ffu) == 0 && !CheckInterrupt(isInterrupted, err))
                    return false;
                OgcAtom atom(prep);
                atom.m_kind = OgcAtomKind::Point;
                atom.m_point = pt;
                atom.m_box = DRange3d::From(pt);
                if (!append(std::move(atom)))
                    return false;
                }
            }
        else if (kind == EntryKind::LineString)
            {
            OgcAtom atom(prep);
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
            if (!append(std::move(atom)))
                return false;
            }
        else if (kind == EntryKind::Polygon)
            {
            auto cv = geom->GetAsCurveVector();
            if (!cv.IsValid() || !IsSingleOgcPolygonCurveVector(*cv))
                {
                err = "Malformed Polygon geometry entry.";
                return false;
                }
            OgcAtom atom(prep);
            atom.m_kind = OgcAtomKind::Polygon;
            atom.m_curveVector = cv->Clone();
            atom.m_curveVector->GetRange(atom.m_box);
            atom.m_curveVectorXY = atom.m_curveVector->Clone(flatten);
            if (!append(std::move(atom)))
                return false;
            }
        else
            {
            err.Sprintf("%s does not support entry type %s.", opName, EntryKindToString(kind));
            return false;
            }
        }
    return true;
    }

//! Returns the OGC atoms of @p prep, building them once and caching them on the PreparedGeometry
//! so constant/cached arguments are not re-extracted on every row. Failures are not cached because
//! their error text names the calling operation.
static bool GetOgcAtoms(
    PreparedGeometry const& prep,
    Utf8CP opName,
    bvector<OgcAtom> const*& outAtoms,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    if (prep.m_ogcAtomCache != nullptr)
        {
        outAtoms = prep.m_ogcAtomCache.get();
        return true;
        }
    auto atoms = std::make_shared<bvector<OgcAtom>>();
    if (!ExtractOgcAtoms(prep, opName, *atoms, isInterrupted, err))
        return false;
    if (prep.m_pendingCacheBytes)
        {
        size_t bytes = sizeof(*atoms) + atoms->capacity() * sizeof(OgcAtom);
        for (auto const& atom : *atoms)
            {
            bytes += atom.m_linePoints.capacity() * sizeof(DPoint3d);
            if (atom.m_curveVector.IsValid())
                bytes += EstimateCurveVectorBytes(*atom.m_curveVector);
            if (atom.m_curveVectorXY.IsValid())
                bytes += EstimateCurveVectorBytes(*atom.m_curveVectorXY);
            }
        *prep.m_pendingCacheBytes += bytes;
        }
    outAtoms = atoms.get();
    prep.m_ogcAtomCache = std::move(atoms);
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

static double SegmentToSegmentDistance2d(DPoint3dCR a0, DPoint3dCR a1, DPoint3dCR b0, DPoint3dCR b1)
    {
    DSegment3d sA = DSegment3d::From(ToXY(a0), ToXY(a1));
    DSegment3d sB = DSegment3d::From(ToXY(b0), ToXY(b1));
    double fA = 0.0, fB = 0.0;
    DPoint3d pA, pB;
    DSegment3d::ClosestApproachBoundedXY(fA, fB, pA, pB, sA, sB);
    return DistXY(pA, pB);
    }

static bool PointToCurveBoundaryDist2d(DPoint3dCR pt, CurveVectorCR cvXY, double& outDist, Utf8StringR err)
    {
    CurveLocationDetail loc;
    if (cvXY.ClosestPointBoundedXY(ToXY(pt), nullptr, loc))
        {
        outDist = DistXY(pt, loc.point);
        return true;
        }
    err = "Unable to compute 2D Point-to-Polygon boundary distance.";
    return false;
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
        return PointToCurveBoundaryDist2d(a.m_point, *b.m_curveVectorXY, outDist, err);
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
                if (d <= Tolerance::Distance)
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
        err = "Unable to compute 2D LineString-to-Polygon distance.";
        return false;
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
    err = "Unable to compute 2D Polygon-to-Polygon distance.";
    return false;
    }

//=======================================================================================
// 3D Atom Primitives (exact Point / LineString / Planar Polygon 3D distance & intersection)
//=======================================================================================
static bool ExtractPolygonPlaneAndMesh(OgcAtom const& poly, PolyfaceHeaderPtr& outMesh, Utf8StringR err)
    {
    if (poly.m_triMesh.IsValid())
        {
        outMesh = poly.m_triMesh;
        return true;
        }
    // A planar linear polygon has an exact zero-approximation triangulation.
    IFacetOptionsPtr opts = IFacetOptions::Create();
    opts->SetMaxPerFace(3);
    opts->SetConvexFacetsRequired(true);
    if (!FacetRegionAtLocalOrigin(*poly.m_curveVector, poly.m_box, *opts, outMesh)
        || !outMesh.IsValid() || outMesh->GetPointCount() == 0)
        {
        err = "Failed to triangulate planar Polygon for 3D evaluation.";
        return false;
        }
    poly.m_triMesh = outMesh;
    poly.m_owner.AccountMesh(*outMesh);
    return true;
    }

static PolyfaceIndexedHeapRangeTreePtr GetPolygonMeshRangeTree(OgcAtom const& poly)
    {
    if (!poly.m_triTree.IsValid() && poly.m_triMesh.IsValid())
        poly.m_triTree = poly.m_owner.BuildRangeTree(*poly.m_triMesh);
    return poly.m_triTree;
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
                if (d <= Tolerance::Distance)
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
                if (segLen <= Tolerance::Distance)
                    continue;
                DRay3d const ray = DRay3d::FromOriginAndTarget(p0, p1);
                double const fracEps = Tolerance::Fraction(segLen);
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
    PolyfaceIndexedHeapRangeTreePtr treeA, treeB;
    if (meshA->GetPointCount() > 24 || meshB->GetPointCount() > 24)
        {
        treeA = GetPolygonMeshRangeTree(a);
        treeB = GetPolygonMeshRangeTree(b);
        }
    bvector<DSegment3dSizeSize> segs;
    bool const foundInter = (treeA.IsValid() && treeB.IsValid())
        ? PolyfaceQuery::SearchIntersectionSegments(*meshA, *meshB, *treeA, *treeB, segs)
        : PolyfaceQuery::SearchIntersectionSegments(*meshA, *meshB, segs);
    if (foundInter && HasTransverseIntersectionSegment(segs))
        {
        outDist = 0.0;
        return true;
        }
    if (!CheckInterrupt(isInterrupted, err))
        return false;
    DSegment3d closestSeg;
    if (PolyfaceQuery::SearchClosestApproach(*meshA, *meshB, 0.0, closestSeg, treeA.get(), treeB.get()))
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
    bvector<DPoint3d> endpoints;
    for (size_t i = 0; i < atoms.size(); ++i)
        {
        if ((i & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
            return false;
        OgcAtom const& a = atoms[i];
        if (a.m_kind != OgcAtomKind::LineString || a.m_linePoints.size() < 2)
            continue;
        DPoint3dCR start = a.m_linePoints.front();
        DPoint3dCR end = a.m_linePoints.back();
        if (DistXY(start, end) <= Tolerance::Distance)
            continue; // Closed ring LineString has empty boundary under OGC mod-2 rule.
        endpoints.push_back(ToXY(start));
        endpoints.push_back(ToXY(end));
        }

    // Sweep in X order; each endpoint joins the first representative within Tolerance::Distance (mod-2 boundary rule).
    std::sort(endpoints.begin(), endpoints.end(), [](DPoint3dCR p, DPoint3dCR q) {return p.x < q.x || (p.x == q.x && p.y < q.y);});
    struct EndpointCount { DPoint3d m_pt; size_t m_count; };
    bvector<EndpointCount> reps; // Appended in nondecreasing X order.
    size_t ops = 0;
    for (DPoint3dCR p : endpoints)
        {
        auto it = std::lower_bound(reps.begin(), reps.end(), p.x - Tolerance::Distance,
            [](EndpointCount const& ec, double x) {return ec.m_pt.x < x;});
        bool matched = false;
        for (; it != reps.end(); ++it)
            {
            if ((++ops & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                return false;
            if (DistXY(it->m_pt, p) <= Tolerance::Distance)
                {
                ++it->m_count;
                matched = true;
                break;
                }
            }
        if (!matched)
            reps.push_back({ p, 1 });
        }

    outOddEndpoints.clear();
    for (EndpointCount const& ec : reps)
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
            if (PointToSegmentDistance2d(p, a.m_linePoints[i], a.m_linePoints[i + 1]) <= Tolerance::Distance)
                return true;
            }
        }
    return false;
    }

static bool IsPointNearAny2d(DPoint3dCR p, bvector<DPoint3d> const& pts)
    {
    for (DPoint3dCR q : pts)
        {
        if (DistXY(p, q) <= Tolerance::Distance)
            return true;
        }
    return false;
    }

static bool TrySegmentCrossingFraction2d(DPoint3dCR p0, DPoint3dCR p1, DPoint3dCR q0, DPoint3dCR q1, double& outT)
    {
    double const rx = p1.x - p0.x, ry = p1.y - p0.y;
    double const sx = q1.x - q0.x, sy = q1.y - q0.y;
    double const rxs = rx * sy - ry * sx;
    double const rLen = std::hypot(rx, ry), sLen = std::hypot(sx, sy);
    if (rLen <= Tolerance::Distance || sLen <= Tolerance::Distance || std::fabs(rxs) <= Tolerance::ParallelSine * rLen * sLen)
        return false;
    double const qpx = q0.x - p0.x, qpy = q0.y - p0.y;
    double const t = (qpx * sy - qpy * sx) / rxs;
    double const u = (qpx * ry - qpy * rx) / rxs;
    double const tTol = Tolerance::Fraction(rLen), uTol = Tolerance::Fraction(sLen);
    if (t >= -tTol && t <= 1.0 + tTol && u >= -uTol && u <= 1.0 + uTol)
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
        if (a.m_kind == OgcAtomKind::Point && DistXY(p, a.m_point) <= Tolerance::Distance)
            {
            outInInterior = true;
            return true;
            }
        }

    return onBoundary;
    }

enum class VuBoolOp { Union, Intersection, Difference };

static bool BoxesOverlapXY(DRange3dCR a, DRange3dCR b, double tol)
    {
    if (a.IsNull() || b.IsNull())
        return false;
    return a.low.x <= b.high.x + tol && b.low.x <= a.high.x + tol
        && a.low.y <= b.high.y + tol && b.low.y <= a.high.y + tol;
    }

static void AppendRegionComponents(CurveVectorCR cv, CurveVectorR dst)
    {
    if (cv.GetBoundaryType() == CurveVector::BOUNDARY_TYPE_UnionRegion)
        {
        for (ICurvePrimitivePtr const& child : cv)
            {
            auto childCv = child.IsValid() ? child->GetChildCurveVectorCP() : nullptr;
            if (childCv != nullptr)
                AppendRegionComponents(*childCv, dst);
            }
        return;
        }
    CurveVectorPtr cloned = cv.Clone();
    if (cloned.IsValid())
        dst.push_back(ICurvePrimitive::CreateChildCurveVector(cloned));
    }

static bool VuBooleanRegions2d(
    CurveVectorCR regionA,
    CurveVectorCR regionB,
    VuBoolOp op,
    CurveVectorPtr& outRegion,
    InterruptCheck const& isInterrupted,
    Utf8StringR err);

static bool VuUnionPolygonList2d(
    bvector<CurveVectorPtr> const& polys,
    CurveVectorPtr& outUnion,
    InterruptCheck const& isInterrupted,
    Utf8StringR err);

static bool UnionPolygonsXY(
    bvector<OgcAtom> const& atoms,
    CurveVectorPtr& outUnion,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    outUnion = nullptr;
    bvector<CurveVectorPtr> polys;
    bvector<DRange3d> ranges;
    for (OgcAtom const& a : atoms)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        if (a.m_kind != OgcAtomKind::Polygon || !a.m_curveVectorXY.IsValid())
            continue;
        polys.push_back(a.m_curveVectorXY);
        DRange3d r = DRange3d::NullRange();
        a.m_curveVectorXY->GetRange(r);
        ranges.push_back(r);
        }

    if (polys.empty())
        return true;
    if (polys.size() == 1)
        {
        outUnion = polys[0]->Clone();
        return true;
        }

    // Fast path: if all polygon components have pairwise disjoint XY bounding boxes,
    // combine them directly into a UnionRegion without running planar merge.
    if (polys.size() <= 64)
        {
        bool anyOverlap = false;
        for (size_t i = 0; i < ranges.size() && !anyOverlap; ++i)
            {
            for (size_t j = i + 1; j < ranges.size(); ++j)
                {
                if (BoxesOverlapXY(ranges[i], ranges[j], Tolerance::Distance))
                    {
                    anyOverlap = true;
                    break;
                    }
                }
            }
        if (!anyOverlap)
            {
            CurveVectorPtr combined = CurveVector::Create(CurveVector::BOUNDARY_TYPE_UnionRegion);
            for (CurveVectorPtr const& p : polys)
                AppendRegionComponents(*p, *combined);
            outUnion = combined;
            return true;
            }
        }

    return VuUnionPolygonList2d(polys, outUnion, isInterrupted, err);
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
    copy.m_liveGeom = g;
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

static bool AppendDecomposedLinearCurveVectorEntries(
    CurveVectorCR cv,
    Utf8CP contextLabel,
    bvector<GeometryEntry>& outEntries,
    Utf8StringR err)
    {
    OgcType inferredType = OgcType::None;
    bvector<LinearOgcMember> members;
    if (!TryDecomposeLinearCurveVectorToOgc(cv, inferredType, members, err))
        return false;

    for (LinearOgcMember& m : members)
        {
        if (outEntries.size() >= kMaxEntriesPerValue)
            {
            err.Sprintf("%s entry count exceeds maximum allowed per geometry value.", contextLabel);
            return false;
            }
        GeometryEntry entry;
        IGeometryPtr ig;
        if (m.m_kind == LinearOgcMember::Kind::Point)
            {
            entry.m_kind = EntryKind::Point;
            entry.m_ogcType = OgcType::Point;
            ig = IGeometry::Create(ICurvePrimitive::CreatePointString(&m.m_point, 1));
            }
        else if (m.m_kind == LinearOgcMember::Kind::LineString)
            {
            if (m.m_linePoints.size() < 2)
                continue;
            entry.m_kind = EntryKind::LineString;
            entry.m_ogcType = OgcType::LineString;
            ig = IGeometry::Create(ICurvePrimitive::CreateLineString(m.m_linePoints));
            }
        else if (m.m_kind == LinearOgcMember::Kind::Polygon)
            {
            if (!m.m_polygonCv.IsValid())
                continue;
            entry.m_kind = EntryKind::Polygon;
            entry.m_ogcType = OgcType::Polygon;
            ig = IGeometry::Create(m.m_polygonCv);
            }
        if (!ig.IsValid())
            continue;
        entry.m_liveGeom = ig;
        BentleyGeometryFlatBuffer::GeometryToBytes(*ig, entry.m_payload);
        DRange3d r;
        if (ig->TryGetRange(r) && !r.IsNull())
            {
            entry.m_subRange = r;
            entry.m_hasSubRange = true;
            }
        outEntries.push_back(std::move(entry));
        }
    return true;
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
    return AppendDecomposedLinearCurveVectorEntries(*stroked, "iModel_to_ogc('linearize')", outEntries, err);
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

} // anonymous namespace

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
        bvector<OgcAtom> const* atoms = nullptr;
        if (!GetOgcAtoms(input, "iModel_to_ogc('exact')", atoms, isInterrupted, err))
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

        if (exact && kind == EntryKind::CurveVector)
            {
            IGeometryPtr g = ref.m_entry->GetGeometry();
            CurveVectorPtr cv = g.IsValid() ? g->GetAsCurveVector() : nullptr;
            if (!cv.IsValid())
                {
                err = "Unreadable CurveVector entry during iModel_to_ogc('exact').";
                return false;
                }
            if (ref.m_isPart && !ref.m_transform.IsIdentity())
                {
                cv = cv->Clone(ref.m_transform);
                if (!cv.IsValid())
                    {
                    err = "Failed to transform part CurveVector geometry.";
                    return false;
                    }
                }
            if (!AppendDecomposedLinearCurveVectorEntries(*cv, "iModel_to_ogc('exact')", outValue.m_entries, err))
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

//=======================================================================================
// 2D OGC Predicates & Metrics
//=======================================================================================
bool OgcDistance2d(PreparedGeometry const& a, PreparedGeometry const& b, std::optional<double>& outDist, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    outDist.reset();
    if (!ValidateSameFrame(a.m_value.m_frame, b.m_value.m_frame, err))
        return false;

    bvector<OgcAtom> const* pAtomsA = nullptr;
    bvector<OgcAtom> const* pAtomsB = nullptr;
    if (!GetOgcAtoms(a, "ST_Distance", pAtomsA, isInterrupted, err)
        || !GetOgcAtoms(b, "ST_Distance", pAtomsB, isInterrupted, err))
        return false;
    bvector<OgcAtom> const& atomsA = *pAtomsA;
    bvector<OgcAtom> const& atomsB = *pAtomsB;

    if (atomsA.empty() || atomsB.empty())
        return true; // PostGIS: ST_Distance with EMPTY returns NULL

    double best = DBL_MAX;
    ExactWorkBudget budget;
    for (OgcAtom const& ga : atomsA)
        {
        for (OgcAtom const& gb : atomsB)
            {
            if (!CheckInterrupt(isInterrupted, err))
                return false;
            if (BoxDistance2d(ga.m_box, gb.m_box) >= best)
                continue;
            if (!budget.ChargePair(ga, gb, "ST_Distance", err))
                return false;
            double d = 0.0;
            if (!AtomDistance2d(ga, gb, d, isInterrupted, err))
                return false;
            if (d <= Tolerance::Distance)
                {
                outDist = 0.0;
                return true;
                }
            if (d < best)
                best = d;
            }
        }
    outDist = (best <= Tolerance::Distance) ? 0.0 : best;
    return true;
    }

// A disjoint box rules out a match, not a type error. Check the entries without
// expanding every point or transforming every curve into query coordinates.
static bool ValidateDisjointOgcInputs(PreparedGeometry const& a, PreparedGeometry const& b, Utf8CP opName, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    for (auto input : {&a, &b})
        {
        bool isOgc = false;
        if (!NativeIsOgc(*input, isOgc, isInterrupted, err))
            return false;
        if (!isOgc)
            {
            err.Sprintf("%s requires lossless OGC Simple Features geometry. Use iModel_to_ogc for explicit conversion or iModel_solid_* for native solids.", opName);
            return false;
            }
        }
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

    if (a.m_value.m_hasBBox && b.m_value.m_hasBBox && BoxDistance2d(a.m_value.m_bbox, b.m_value.m_bbox) > maxDistance + Tolerance::Distance)
        return ValidateDisjointOgcInputs(a, b, "ST_DWithin", isInterrupted, err);

    bvector<OgcAtom> const* pAtomsA = nullptr;
    bvector<OgcAtom> const* pAtomsB = nullptr;
    if (!GetOgcAtoms(a, "ST_DWithin", pAtomsA, isInterrupted, err)
        || !GetOgcAtoms(b, "ST_DWithin", pAtomsB, isInterrupted, err))
        return false;
    bvector<OgcAtom> const& atomsA = *pAtomsA;
    bvector<OgcAtom> const& atomsB = *pAtomsB;
    if (atomsA.empty() || atomsB.empty())
        return true;

    ExactWorkBudget budget;
    for (OgcAtom const& ga : atomsA)
        {
        for (OgcAtom const& gb : atomsB)
            {
            if (!CheckInterrupt(isInterrupted, err))
                return false;
            if (BoxDistance2d(ga.m_box, gb.m_box) > maxDistance + Tolerance::Distance)
                continue;
            if (!budget.ChargePair(ga, gb, "ST_DWithin", err))
                return false;
            double d = 0.0;
            if (!AtomDistance2d(ga, gb, d, isInterrupted, err))
                return false;
            if (d <= maxDistance + Tolerance::Distance)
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

    bvector<OgcAtom> const* pAtomsA = nullptr;
    bvector<OgcAtom> const* pAtomsB = nullptr;
    if (!GetOgcAtoms(a, "ST_Contains", pAtomsA, isInterrupted, err)
        || !GetOgcAtoms(b, "ST_Contains", pAtomsB, isInterrupted, err))
        return false;

    // PostGIS / OGC: EMPTY contains nothing and is contained by nothing.
    if (pAtomsA->empty() || pAtomsB->empty())
        return true;

    // Quick XY reject on exact atom extents (m_value.m_bbox may be a looser placement range).
    DRange3d boxA = DRange3d::NullRange();
    DRange3d boxB = DRange3d::NullRange();
    size_t verticesA = 0;
    for (OgcAtom const& ga : *pAtomsA)
        {
        boxA.Extend(ga.m_box);
        verticesA += std::max<size_t>(1, ga.m_vertexCount);
        }
    for (OgcAtom const& gb : *pAtomsB)
        boxB.Extend(gb.m_box);
    if (boxB.low.x < boxA.low.x - Tolerance::Distance || boxB.high.x > boxA.high.x + Tolerance::Distance
        || boxB.low.y < boxA.low.y - Tolerance::Distance || boxB.high.y > boxA.high.y + Tolerance::Distance)
        return true;

    // Every B vertex/segment is classified against all of A, so exact work is ~ |B| * |A|.
    ExactWorkBudget budget;
    for (OgcAtom const& gb : *pAtomsB)
        {
        size_t const nb = std::max<size_t>(1, gb.m_vertexCount);
        if (!budget.Charge((verticesA > kMaxExactWorkUnits / nb) ? (kMaxExactWorkUnits + 1) : verticesA * nb, "ST_Contains", err))
            return false;
        }

    // Atoms are shifted in place below, so work on copies of the cached atoms.
    bvector<OgcAtom> atomsA = *pAtomsA;
    bvector<OgcAtom> atomsB = *pAtomsB;

    // Shift XY geometries to local bbox center before RG planar booleans (AreaUnion / AreaDifference /
    // AreaIntersection / IntersectionsXY) so State Plane coordinates (~1e6-1e7 m) preserve sub-mm precision.
    double centerX = 0.0;
    double centerY = 0.0;
    double const mx = 0.5 * (boxA.low.x + boxA.high.x);
    double const my = 0.5 * (boxA.low.y + boxA.high.y);
    if (std::isfinite(mx) && std::isfinite(my) && (std::fabs(mx) > 1.0 || std::fabs(my) > 1.0))
        {
        centerX = mx;
        centerY = my;
        }
    if (centerX != 0.0 || centerY != 0.0)
        {
        Transform const shiftXY = Transform::From(-centerX, -centerY, 0.0);
        auto shiftAtoms = [&shiftXY](bvector<OgcAtom>& atoms)
            {
            for (OgcAtom& a : atoms)
                {
                shiftXY.Multiply(a.m_point, a.m_point);
                for (DPoint3d& lp : a.m_linePoints)
                    shiftXY.Multiply(lp, lp);
                if (a.m_curveVectorXY.IsValid())
                    a.m_curveVectorXY = a.m_curveVectorXY->Clone(shiftXY);
                if (!a.m_box.IsNull())
                    {
                    shiftXY.Multiply(a.m_box.low, a.m_box.low);
                    shiftXY.Multiply(a.m_box.high, a.m_box.high);
                    }
                }
            };
        shiftAtoms(atomsA);
        shiftAtoms(atomsB);
        }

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
                if (segLen <= Tolerance::Distance)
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
                        if (PointToSegmentDistance2d(q0, p0, p1) <= Tolerance::Distance)
                            fracs.push_back(projectOntoSeg(q0));
                        if (PointToSegmentDistance2d(q1, p0, p1) <= Tolerance::Distance)
                            fracs.push_back(projectOntoSeg(q1));
                        double crossT = 0.0;
                        if (TrySegmentCrossingFraction2d(p0, p1, q0, q1, crossT))
                            fracs.push_back(crossT);
                        }
                    }

                std::sort(fracs.begin(), fracs.end());
                double const fracTol = Tolerance::Fraction(segLen);
                for (size_t k = 0; k + 1 < fracs.size(); ++k)
                    {
                    if ((k & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                        return false;
                    if (fracs[k + 1] - fracs[k] <= fracTol)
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
            DRange3d rangeA = DRange3d::NullRange();
            unionPolyA->GetRange(rangeA);
            if (!BoxesOverlapXY(gb.m_box, rangeA, Tolerance::Distance))
                return true;
            DPoint3d centroid;
            double bArea = 0.0;
            if (!gb.m_curveVectorXY->CentroidAreaXY(centroid, bArea) || !std::isfinite(bArea))
                {
                err = "Failed to compute polygon area during ST_Contains evaluation.";
                return false;
                }
            double const absBArea = std::fabs(bArea);
            // Bound uncertainty in B's area, independently of the extent of its container.
            double const areaTol = DPoint3dOps::AreaToleranceXY(gb.m_box, Tolerance::Distance);
            // Exact area difference B \ A must have zero area; also verify Area(B \cap A) == Area(B).
            CurveVectorPtr diff;
            if (!VuBooleanRegions2d(*gb.m_curveVectorXY, *unionPolyA, VuBoolOp::Difference, diff, isInterrupted, err))
                return false;
            double diffArea = 0.0;
            if (diff.IsValid() && !diff->empty() && diff->CentroidAreaXY(centroid, diffArea) && std::fabs(diffArea) > areaTol)
                return true;
            if (absBArea > 0.0)
                {
                CurveVectorPtr inter;
                if (!VuBooleanRegions2d(*gb.m_curveVectorXY, *unionPolyA, VuBoolOp::Intersection, inter, isInterrupted, err))
                    return false;
                double interArea = 0.0;
                if (!inter.IsValid() || inter->empty() || !inter->CentroidAreaXY(centroid, interArea) || !std::isfinite(interArea))
                    return true;
                double const matchTol = std::max(areaTol * 4.0, Tolerance::RelativeArea * absBArea);
                if (interArea == 0.0 || std::fabs(std::fabs(interArea) - absBArea) > matchTol)
                    return true;
                anyBInteriorInAInterior = true;
                }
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
    bvector<OgcAtom> const* pAtoms = nullptr;
    if (!GetOgcAtoms(a, "ST_Length", pAtoms, isInterrupted, err))
        return false;
    bvector<OgcAtom> const& atoms = *pAtoms;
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
    bvector<OgcAtom> const* pAtoms = nullptr;
    if (!GetOgcAtoms(a, "ST_Area", pAtoms, isInterrupted, err))
        return false;
    bvector<OgcAtom> const& atoms = *pAtoms;
    for (OgcAtom const& atom : atoms)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        if (atom.m_kind == OgcAtomKind::Polygon && atom.m_curveVectorXY.IsValid())
            {
            DPoint3d centroid;
            double area = 0.0;
            // CentroidAreaXY returns false only for a negligible XY area (vertical or collinear ring) and sets area = 0,
            // which matches PostGIS ST_Area returning 0 for such polygons.
            atom.m_curveVectorXY->CentroidAreaXY(centroid, area);
            if (!std::isfinite(area))
                {
                err = "ST_Area failed to compute the area of a polygon.";
                return false;
                }
            outArea += std::fabs(area);
            }
        }
    return true;
    }

bool ValidateOgc2dQueryGeometry(PreparedGeometry const& geom, Utf8CP opName, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    if (geom.m_value.m_isEmpty)
        return true;
    bvector<OgcAtom> const* atoms = nullptr;
    return GetOgcAtoms(geom, opName, atoms, isInterrupted, err);
    }

bool OgcCentroid2d(PreparedGeometry const& a, GeometryQueryValue& outValue, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    bvector<OgcAtom> const* pAtoms = nullptr;
    if (!GetOgcAtoms(a, "ST_Centroid", pAtoms, isInterrupted, err))
        return false;
    bvector<OgcAtom> const& atoms = *pAtoms;
    if (atoms.empty())
        {
        outValue.SetEmptyPoint(a.m_value.m_frame, 2);
        return true;
        }

    bool hasPoly = false;
    bool hasLine = false;
    for (OgcAtom const& atom : atoms)
        {
        if (atom.m_kind == OgcAtomKind::Polygon)
            hasPoly = true;
        else if (atom.m_kind == OgcAtomKind::LineString)
            hasLine = true;
        }

    double sumX = 0.0;
    double sumY = 0.0;
    double totalWeight = 0.0;

    if (hasPoly)
        {
        for (OgcAtom const& atom : atoms)
            {
            if (!CheckInterrupt(isInterrupted, err))
                return false;
            if (atom.m_kind == OgcAtomKind::Polygon && atom.m_curveVectorXY.IsValid())
                {
                DPoint3d c;
                double area = 0.0;
                if (atom.m_curveVectorXY->CentroidAreaXY(c, area) && std::isfinite(area) && std::isfinite(c.x) && std::isfinite(c.y))
                    {
                    double const w = std::fabs(area);
                    if (w > 0.0)
                        {
                        sumX += c.x * w;
                        sumY += c.y * w;
                        totalWeight += w;
                        }
                    }
                }
            }
        if (totalWeight <= Tolerance::ProjectedArea)
            {
            // Degenerate zero-XY-area polygon(s): fall back to boundary length, then vertices.
            auto collectRings = [](CurveVectorCR cv, bvector<bvector<DPoint3d>>& rings, auto& self) -> void
                {
                for (ICurvePrimitivePtr const& prim : cv)
                    {
                    if (!prim.IsValid())
                        continue;
                    if (auto const* childCv = prim->GetChildCurveVectorCP())
                        self(*childCv, rings, self);
                    else if (auto const* ls = prim->GetLineStringCP())
                        rings.push_back(*ls);
                    else
                        {
                        DSegment3d seg;
                        if (prim->TryGetLine(seg))
                            rings.push_back({seg.point[0], seg.point[1]});
                        }
                    }
                };
            bvector<bvector<DPoint3d>> rings;
            for (OgcAtom const& atom : atoms)
                {
                if (atom.m_kind == OgcAtomKind::Polygon && atom.m_curveVectorXY.IsValid())
                    collectRings(*atom.m_curveVectorXY, rings, collectRings);
                }

            sumX = sumY = totalWeight = 0.0;
            for (bvector<DPoint3d> const& ring : rings)
                {
                for (size_t i = 0; i + 1 < ring.size(); ++i)
                    {
                    double const len = DistXY(ring[i], ring[i + 1]);
                    if (len > 0.0)
                        {
                        sumX += 0.5 * (ring[i].x + ring[i + 1].x) * len;
                        sumY += 0.5 * (ring[i].y + ring[i + 1].y) * len;
                        totalWeight += len;
                        }
                    }
                }
            if (totalWeight <= Tolerance::Distance)
                {
                sumX = sumY = totalWeight = 0.0;
                for (bvector<DPoint3d> const& ring : rings)
                    {
                    size_t const n = (ring.size() > 1) ? (ring.size() - 1) : ring.size();
                    for (size_t i = 0; i < n; ++i)
                        {
                        sumX += ring[i].x;
                        sumY += ring[i].y;
                        totalWeight += 1.0;
                        }
                    }
                }
            }
        }
    else if (hasLine)
        {
        for (OgcAtom const& atom : atoms)
            {
            if (!CheckInterrupt(isInterrupted, err))
                return false;
            if (atom.m_kind != OgcAtomKind::LineString)
                continue;
            for (size_t i = 0; i + 1 < atom.m_linePoints.size(); ++i)
                {
                double const len = DistXY(atom.m_linePoints[i], atom.m_linePoints[i + 1]);
                if (len > 0.0)
                    {
                    sumX += 0.5 * (atom.m_linePoints[i].x + atom.m_linePoints[i + 1].x) * len;
                    sumY += 0.5 * (atom.m_linePoints[i].y + atom.m_linePoints[i + 1].y) * len;
                    totalWeight += len;
                    }
                }
            }
        if (totalWeight <= Tolerance::Distance)
            {
            sumX = sumY = totalWeight = 0.0;
            for (OgcAtom const& atom : atoms)
                {
                if (atom.m_kind != OgcAtomKind::LineString)
                    continue;
                for (DPoint3dCR pt : atom.m_linePoints)
                    {
                    sumX += pt.x;
                    sumY += pt.y;
                    totalWeight += 1.0;
                    }
                }
            }
        }
    else
        {
        for (OgcAtom const& atom : atoms)
            {
            if (!CheckInterrupt(isInterrupted, err))
                return false;
            if (atom.m_kind == OgcAtomKind::Point)
                {
                sumX += atom.m_point.x;
                sumY += atom.m_point.y;
                totalWeight += 1.0;
                }
            }
        }

    if (totalWeight <= 0.0)
        {
        outValue.SetEmptyPoint(a.m_value.m_frame, 2);
        return true;
        }
    double const cx = sumX / totalWeight;
    double const cy = sumY / totalWeight;
    if (!std::isfinite(cx) || !std::isfinite(cy))
        {
        err = "ST_Centroid produced a non-finite coordinate.";
        return false;
        }
    return outValue.SetPoint(a.m_value.m_frame, 2, DPoint3d::From(cx, cy, 0.0), err);
    }

//=======================================================================================
// P2 2D OGC Construction, Set Operations, Linear Referencing, Buffer & CRS Transform
//=======================================================================================
namespace {

static bool AppendOgcPointEntry(DPoint3dCR pt, bvector<GeometryEntry>& outEntries, Utf8StringR err)
    {
    if (outEntries.size() >= kMaxEntriesPerValue)
        {
        err = "Geometry output exceeds maximum entry count.";
        return false;
        }
    IGeometryPtr ig = IGeometry::Create(ICurvePrimitive::CreatePointString(&pt, 1));
    if (!ig.IsValid())
        {
        err = "Failed to build OGC Point entry.";
        return false;
        }
    GeometryEntry entry;
    entry.m_kind = EntryKind::Point;
    entry.m_ogcType = OgcType::Point;
    entry.m_liveGeom = ig;
    BentleyGeometryFlatBuffer::GeometryToBytes(*ig, entry.m_payload);
    entry.m_subRange = DRange3d::From(pt);
    entry.m_hasSubRange = true;
    outEntries.push_back(std::move(entry));
    return true;
    }

static bool AppendOgcLineStringEntry(bvector<DPoint3d> const& pts, bvector<GeometryEntry>& outEntries, Utf8StringR err)
    {
    if (pts.size() < 2)
        return true;
    if (outEntries.size() >= kMaxEntriesPerValue)
        {
        err = "Geometry output exceeds maximum entry count.";
        return false;
        }
    IGeometryPtr ig = IGeometry::Create(ICurvePrimitive::CreateLineString(pts));
    if (!ig.IsValid())
        {
        err = "Failed to build OGC LineString entry.";
        return false;
        }
    GeometryEntry entry;
    entry.m_kind = EntryKind::LineString;
    entry.m_ogcType = OgcType::LineString;
    entry.m_liveGeom = ig;
    BentleyGeometryFlatBuffer::GeometryToBytes(*ig, entry.m_payload);
    DRange3d r;
    if (ig->TryGetRange(r) && !r.IsNull())
        {
        entry.m_subRange = r;
        entry.m_hasSubRange = true;
        }
    outEntries.push_back(std::move(entry));
    return true;
    }

static void CollectCurveVectorRings(CurveVectorCR cv, bvector<bvector<DPoint3d>>& outRings)
    {
    for (ICurvePrimitivePtr const& prim : cv)
        {
        if (!prim.IsValid())
            continue;
        if (auto const* childCv = prim->GetChildCurveVectorCP())
            CollectCurveVectorRings(*childCv, outRings);
        else if (auto const* ls = prim->GetLineStringCP())
            {
            if (ls->size() >= 2)
                outRings.push_back(*ls);
            }
        else
            {
            DSegment3d seg;
            if (prim->TryGetLine(seg))
                outRings.push_back({seg.point[0], seg.point[1]});
            }
        }
    }

static void CollectAtomVerticesXY(bvector<OgcAtom> const& atoms, bvector<DPoint3d>& outPts)
    {
    for (OgcAtom const& atom : atoms)
        {
        if (atom.m_kind == OgcAtomKind::Point)
            outPts.push_back(ToXY(atom.m_point));
        else if (atom.m_kind == OgcAtomKind::LineString)
            {
            for (DPoint3dCR p : atom.m_linePoints)
                outPts.push_back(ToXY(p));
            }
        else if (atom.m_kind == OgcAtomKind::Polygon && atom.m_curveVectorXY.IsValid())
            {
            bvector<bvector<DPoint3d>> rings;
            CollectCurveVectorRings(*atom.m_curveVectorXY, rings);
            for (auto const& ring : rings)
                {
                for (DPoint3dCR p : ring)
                    outPts.push_back(ToXY(p));
                }
            }
        }
    }

static double ComputeSignedRingAreaXY(bvector<DPoint3d> const& pts)
    {
    if (pts.size() < 3)
        return 0.0;
    double area2 = 0.0;
    size_t const n = pts.size();
    for (size_t i = 0; i < n; ++i)
        {
        DPoint3dCR a = pts[i];
        DPoint3dCR b = pts[(i + 1) % n];
        area2 += (a.x * b.y - b.x * a.y);
        }
    return 0.5 * area2;
    }

static bool AppendCleanRegionEntries(
    CurveVectorPtr const& region,
    TransformCR unshift,
    Utf8CP opName,
    bvector<GeometryEntry>& outEntries,
    Utf8StringR err)
    {
    if (!region.IsValid() || region->empty())
        return true;

    DPoint3d c;
    double area = 0.0;
    if (!region->CentroidAreaXY(c, area) || !std::isfinite(area) || std::fabs(area) <= Tolerance::ProjectedArea)
        return true;

    CurveVectorPtr worldCv = unshift.IsIdentity() ? region : region->Clone(unshift);
    if (!worldCv.IsValid())
        {
        err.Sprintf("%s failed to transform output polygon back to world coordinates.", opName);
        return false;
        }
    return AppendDecomposedLinearCurveVectorEntries(*worldCv, opName, outEntries, err);
    }

struct Seg2d
{
    DPoint3d m_a;
    DPoint3d m_b;
};

static void CollectLineSegments2d(bvector<bvector<DPoint3d>> const& lines, bvector<Seg2d>& outSegs)
    {
    for (auto const& line : lines)
        {
        for (size_t i = 0; i + 1 < line.size(); ++i)
            {
            if (DistXY(line[i], line[i + 1]) > Tolerance::Distance)
                outSegs.push_back(Seg2d{ToXY(line[i]), ToXY(line[i + 1])});
            }
        }
    }

static void CollectRegionBoundarySegments2d(CurveVectorPtr const& region, bvector<Seg2d>& outSegs)
    {
    if (!region.IsValid())
        return;
    bvector<bvector<DPoint3d>> rings;
    CollectCurveVectorRings(*region, rings);
    CollectLineSegments2d(rings, outSegs);
    }

// Split a polyline against an XY region, collecting contiguous sub-polylines classified as Inside, On, or Outside.
static bool SplitPolylineByRegion2d(
    bvector<DPoint3d> const& pts,
    CurveVectorR region,
    bvector<bvector<DPoint3d>>* outInside,
    bvector<bvector<DPoint3d>>* outOn,
    bvector<bvector<DPoint3d>>* outOutside,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    enum class Loc : uint8_t { None, Inside, On, Outside };
    Loc curLoc = Loc::None;
    bvector<DPoint3d> curChain;

    auto flushChain = [&]()
        {
        if (curChain.size() >= 2)
            {
            if (curLoc == Loc::Inside && outInside != nullptr)
                outInside->push_back(curChain);
            else if (curLoc == Loc::On && outOn != nullptr)
                outOn->push_back(curChain);
            else if (curLoc == Loc::Outside && outOutside != nullptr)
                outOutside->push_back(curChain);
            }
        curChain.clear();
        curLoc = Loc::None;
        };

    auto pushSubSeg = [&](Loc loc, DPoint3dCR p0, DPoint3dCR p1)
        {
        if (DistXY(p0, p1) <= Tolerance::Distance)
            return;
        if (loc == curLoc && !curChain.empty() && DistXY(curChain.back(), p0) <= Tolerance::Distance)
            {
            curChain.push_back(p1);
            }
        else
            {
            flushChain();
            curLoc = loc;
            curChain.push_back(p0);
            curChain.push_back(p1);
            }
        };

    for (size_t i = 0; i + 1 < pts.size(); ++i)
        {
        if ((i & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
            return false;
        DPoint3d const p0 = ToXY(pts[i]);
        DPoint3d const p1 = ToXY(pts[i + 1]);
        double const segLen = DistXY(p0, p1);
        if (segLen <= Tolerance::Distance)
            continue;

        bvector<double> fracs = {0.0, 1.0};
        double const invLenSq = 1.0 / (segLen * segLen);
        auto proj = [&](DPoint3dCR q) -> double
            {
            return std::clamp(((q.x - p0.x) * (p1.x - p0.x) + (q.y - p0.y) * (p1.y - p0.y)) * invLenSq, 0.0, 1.0);
            };

        CurveVectorPtr segCv = CurveVector::CreateLinear(bvector<DPoint3d>{p0, p1}, CurveVector::BOUNDARY_TYPE_Open);
        CurveVectorPtr interSeg = CurveVector::Create(CurveVector::BOUNDARY_TYPE_None);
        CurveVectorPtr interReg = CurveVector::Create(CurveVector::BOUNDARY_TYPE_None);
        CurveCurve::IntersectionsXY(*interSeg, *interReg, *segCv, region, nullptr);
        for (ICurvePrimitivePtr const& hit : *interSeg)
            {
            DPoint3d hs, he;
            if (hit.IsValid() && hit->GetStartEnd(hs, he))
                {
                fracs.push_back(proj(hs));
                fracs.push_back(proj(he));
                }
            }
        std::sort(fracs.begin(), fracs.end());

        double const fracTol = Tolerance::Fraction(segLen);
        for (size_t k = 0; k + 1 < fracs.size(); ++k)
            {
            if (fracs[k + 1] - fracs[k] <= fracTol)
                continue;
            DPoint3d const sa = DPoint3d::FromInterpolate(p0, fracs[k], p1);
            DPoint3d const sb = DPoint3d::FromInterpolate(p0, fracs[k + 1], p1);
            DPoint3d const mid = DPoint3d::FromInterpolate(sa, 0.5, sb);
            auto const inOut = region.PointInOnOutXY(mid);
            Loc loc = Loc::Outside;
            if (inOut == CurveVector::INOUT_In)
                loc = Loc::Inside;
            else if (inOut == CurveVector::INOUT_On)
                loc = Loc::On;
            pushSubSeg(loc, sa, sb);
            }
        }
    flushChain();
    return true;
    }

// Intersect two 2D segments: outputs either a single crossing point or a collinear overlapping sub-segment.
static void IntersectSegments2d(
    Seg2d const& s0,
    Seg2d const& s1,
    bvector<DPoint3d>& outCrossPoints,
    bvector<Seg2d>& outOverlapSegs)
    {
    double const dx0 = s0.m_b.x - s0.m_a.x, dy0 = s0.m_b.y - s0.m_a.y;
    double const dx1 = s1.m_b.x - s1.m_a.x, dy1 = s1.m_b.y - s1.m_a.y;
    double const len0 = std::hypot(dx0, dy0);
    double const len1 = std::hypot(dx1, dy1);
    if (len0 <= Tolerance::Distance || len1 <= Tolerance::Distance)
        return;

    // Quick AABB reject
    if (std::max(s0.m_a.x, s0.m_b.x) < std::min(s1.m_a.x, s1.m_b.x) - Tolerance::Distance
        || std::max(s1.m_a.x, s1.m_b.x) < std::min(s0.m_a.x, s0.m_b.x) - Tolerance::Distance
        || std::max(s0.m_a.y, s0.m_b.y) < std::min(s1.m_a.y, s1.m_b.y) - Tolerance::Distance
        || std::max(s1.m_a.y, s1.m_b.y) < std::min(s0.m_a.y, s0.m_b.y) - Tolerance::Distance)
        return;

    double const cross = dx0 * dy1 - dy0 * dx1;
    double const sinAngle = std::fabs(cross) / (len0 * len1);
    if (sinAngle <= Tolerance::ParallelSine)
        {
        // Parallel: check collinearity (perpendicular distance from s1.m_a to line s0).
        double const perp = std::fabs((s1.m_a.x - s0.m_a.x) * dy0 - (s1.m_a.y - s0.m_a.y) * dx0) / len0;
        if (perp > Tolerance::Distance)
            return;
        double const invLenSq = 1.0 / (len0 * len0);
        double tA = ((s1.m_a.x - s0.m_a.x) * dx0 + (s1.m_a.y - s0.m_a.y) * dy0) * invLenSq;
        double tB = ((s1.m_b.x - s0.m_a.x) * dx0 + (s1.m_b.y - s0.m_a.y) * dy0) * invLenSq;
        if (tA > tB)
            std::swap(tA, tB);
        double const fracTol = Tolerance::Fraction(len0);
        double const lo = std::max(0.0, tA);
        double const hi = std::min(1.0, tB);
        if (hi < lo - fracTol)
            return;
        if (hi - lo <= fracTol)
            {
            double const tm = std::clamp(0.5 * (lo + hi), 0.0, 1.0);
            outCrossPoints.push_back(DPoint3d::FromInterpolate(s0.m_a, tm, s0.m_b));
            }
        else
            {
            outOverlapSegs.push_back(Seg2d{
                DPoint3d::FromInterpolate(s0.m_a, lo, s0.m_b),
                DPoint3d::FromInterpolate(s0.m_a, hi, s0.m_b)});
            }
        return;
        }

    double const rx = s1.m_a.x - s0.m_a.x;
    double const ry = s1.m_a.y - s0.m_a.y;
    double const t = (rx * dy1 - ry * dx1) / cross;
    double const u = (rx * dy0 - ry * dx0) / cross;
    double const tolT = Tolerance::Fraction(len0);
    double const tolU = Tolerance::Fraction(len1);
    if (t >= -tolT && t <= 1.0 + tolT && u >= -tolU && u <= 1.0 + tolU)
        {
        double const tc = std::clamp(t, 0.0, 1.0);
        outCrossPoints.push_back(DPoint3d::FromInterpolate(s0.m_a, tc, s0.m_b));
        }
    }

// Subtract all collinearly overlapping portions of `subtractSegs` from a polyline, emitting surviving sub-polylines.
static void SubtractCollinearSegmentsFromPolyline2d(
    bvector<DPoint3d> const& pts,
    bvector<Seg2d> const& subtractSegs,
    bvector<bvector<DPoint3d>>& outLines)
    {
    bvector<DPoint3d> curChain;
    auto flush = [&]()
        {
        if (curChain.size() >= 2)
            outLines.push_back(curChain);
        curChain.clear();
        };
    auto pushSeg = [&](DPoint3dCR a, DPoint3dCR b)
        {
        if (DistXY(a, b) <= Tolerance::Distance)
            return;
        if (!curChain.empty() && DistXY(curChain.back(), a) <= Tolerance::Distance)
            curChain.push_back(b);
        else
            {
            flush();
            curChain.push_back(a);
            curChain.push_back(b);
            }
        };

    for (size_t i = 0; i + 1 < pts.size(); ++i)
        {
        DPoint3d const p0 = ToXY(pts[i]);
        DPoint3d const p1 = ToXY(pts[i + 1]);
        double const dx0 = p1.x - p0.x, dy0 = p1.y - p0.y;
        double const len0 = std::hypot(dx0, dy0);
        if (len0 <= Tolerance::Distance)
            continue;
        double const invLenSq = 1.0 / (len0 * len0);
        double const fracTol = Tolerance::Fraction(len0);

        bvector<std::pair<double, double>> removed;
        for (Seg2d const& sub : subtractSegs)
            {
            double const dx1 = sub.m_b.x - sub.m_a.x, dy1 = sub.m_b.y - sub.m_a.y;
            double const len1 = std::hypot(dx1, dy1);
            if (len1 <= Tolerance::Distance)
                continue;
            double const sinAngle = std::fabs(dx0 * dy1 - dy0 * dx1) / (len0 * len1);
            if (sinAngle > Tolerance::ParallelSine)
                continue;
            double const perp = std::fabs((sub.m_a.x - p0.x) * dy0 - (sub.m_a.y - p0.y) * dx0) / len0;
            if (perp > Tolerance::Distance)
                continue;
            double tA = ((sub.m_a.x - p0.x) * dx0 + (sub.m_a.y - p0.y) * dy0) * invLenSq;
            double tB = ((sub.m_b.x - p0.x) * dx0 + (sub.m_b.y - p0.y) * dy0) * invLenSq;
            if (tA > tB)
                std::swap(tA, tB);
            double const lo = std::max(0.0, tA);
            double const hi = std::min(1.0, tB);
            if (hi - lo > fracTol)
                removed.emplace_back(lo, hi);
            }

        if (removed.empty())
            {
            pushSeg(p0, p1);
            continue;
            }
        std::sort(removed.begin(), removed.end());
        double cur = 0.0;
        for (auto const& iv : removed)
            {
            if (iv.first > cur + fracTol)
                pushSeg(DPoint3d::FromInterpolate(p0, cur, p1), DPoint3d::FromInterpolate(p0, iv.first, p1));
            cur = std::max(cur, iv.second);
            }
        if (1.0 > cur + fracTol)
            pushSeg(DPoint3d::FromInterpolate(p0, cur, p1), p1);
        }
    flush();
    }

static bool IsPointCoveredByRegionOrLines2d(
    DPoint3dCR p,
    CurveVectorPtr const& region,
    bvector<bvector<DPoint3d>> const& lines)
    {
    if (region.IsValid())
        {
        auto const io = region->PointInOnOutXY(p);
        if (io == CurveVector::INOUT_In || io == CurveVector::INOUT_On)
            return true;
        }
    for (auto const& line : lines)
        {
        for (size_t i = 0; i + 1 < line.size(); ++i)
            {
            if (PointToSegmentDistance2d(p, line[i], line[i + 1]) <= Tolerance::Distance)
                return true;
            }
        }
    return false;
    }

static void DeduplicatePoints2d(bvector<DPoint3d> const& inPts, bvector<DPoint3d>& outPts)
    {
    outPts.clear();
    for (DPoint3dCR p : inPts)
        {
        bool dup = false;
        for (DPoint3dCR q : outPts)
            {
            if (DistXY(p, q) <= Tolerance::Distance)
                {
                dup = true;
                break;
                }
            }
        if (!dup)
            outPts.push_back(ToXY(p));
        }
    }

// Chain contiguous segments (sharing endpoints within Tolerance::Distance) into clean polylines.
static void ChainSegmentsIntoPolylines2d(bvector<Seg2d> const& segs, bvector<bvector<DPoint3d>>& outLines)
    {
    bvector<Seg2d> filtered;
    for (Seg2d const& s : segs)
        {
        if (DistXY(s.m_a, s.m_b) <= Tolerance::Distance)
            continue;
        bool dup = false;
        for (Seg2d const& f : filtered)
            {
            if ((DistXY(s.m_a, f.m_a) <= Tolerance::Distance && DistXY(s.m_b, f.m_b) <= Tolerance::Distance)
                || (DistXY(s.m_a, f.m_b) <= Tolerance::Distance && DistXY(s.m_b, f.m_a) <= Tolerance::Distance))
                {
                dup = true;
                break;
                }
            }
        if (!dup)
            filtered.push_back(s);
        }

    bvector<bool> used(filtered.size(), false);
    for (size_t i = 0; i < filtered.size(); ++i)
        {
        if (used[i])
            continue;
        used[i] = true;
        bvector<DPoint3d> chain = {filtered[i].m_a, filtered[i].m_b};
        bool extended = true;
        while (extended)
            {
            extended = false;
            for (size_t j = 0; j < filtered.size(); ++j)
                {
                if (used[j])
                    continue;
                if (DistXY(chain.back(), filtered[j].m_a) <= Tolerance::Distance)
                    {
                    chain.push_back(filtered[j].m_b);
                    used[j] = true;
                    extended = true;
                    }
                else if (DistXY(chain.back(), filtered[j].m_b) <= Tolerance::Distance)
                    {
                    chain.push_back(filtered[j].m_a);
                    used[j] = true;
                    extended = true;
                    }
                else if (DistXY(chain.front(), filtered[j].m_b) <= Tolerance::Distance)
                    {
                    chain.insert(chain.begin(), filtered[j].m_a);
                    used[j] = true;
                    extended = true;
                    }
                else if (DistXY(chain.front(), filtered[j].m_a) <= Tolerance::Distance)
                    {
                    chain.insert(chain.begin(), filtered[j].m_b);
                    used[j] = true;
                    extended = true;
                    }
                }
            }
        outLines.push_back(std::move(chain));
        }
    }

static bool FinalizeOgc2dResult(
    GeometryFrame const& frame,
    CurveVectorPtr const& outRegion,
    bvector<bvector<DPoint3d>> const& outLines,
    bvector<DPoint3d> const& outPoints,
    TransformCR unshift,
    double approxTolerance,
    Utf8CP opName,
    GeometryQueryValue& outValue,
    Utf8StringR err)
    {
    outValue = GeometryQueryValue();
    outValue.m_frame = frame;
    outValue.m_coordDim = 2;
    outValue.m_sourceKind = SourceKind::Ogc;
    outValue.m_approximationTolerance = approxTolerance;

    if (!AppendCleanRegionEntries(outRegion, unshift, opName, outValue.m_entries, err))
        return false;

    for (auto const& line : outLines)
        {
        if (line.size() < 2)
            continue;
        bvector<DPoint3d> worldLine;
        worldLine.reserve(line.size());
        for (DPoint3dCR p : line)
            {
            DPoint3d wp;
            unshift.Multiply(wp, p);
            wp.z = 0.0;
            worldLine.push_back(wp);
            }
        if (!AppendOgcLineStringEntry(worldLine, outValue.m_entries, err))
            return false;
        }

    for (DPoint3dCR p : outPoints)
        {
        DPoint3d wp;
        unshift.Multiply(wp, p);
        wp.z = 0.0;
        if (!AppendOgcPointEntry(wp, outValue.m_entries, err))
            return false;
        }

    outValue.m_ogcRootType = outValue.m_entries.empty() ? OgcType::GeometryCollection : InferOgcRootType(outValue.m_entries);
    outValue.RecomputeFlagsAndBBox();
    return true;
    }

static void ComputeLocalOriginXY(bvector<OgcAtom> const& atomsA, bvector<OgcAtom> const* atomsB, double& outCenterX, double& outCenterY)
    {
    outCenterX = 0.0;
    outCenterY = 0.0;
    DRange3d box = DRange3d::NullRange();
    for (OgcAtom const& a : atomsA)
        box.Extend(a.m_box);
    if (atomsB != nullptr)
        {
        for (OgcAtom const& b : *atomsB)
            box.Extend(b.m_box);
        }
    if (!box.IsNull())
        {
        double const mx = 0.5 * (box.low.x + box.high.x);
        double const my = 0.5 * (box.low.y + box.high.y);
        if (std::isfinite(mx) && std::isfinite(my))
            {
            outCenterX = mx;
            outCenterY = my;
            }
        }
    }

static void ShiftAtomsXY(bvector<OgcAtom>& atoms, TransformCR shiftXY)
    {
    if (shiftXY.IsIdentity())
        return;
    for (OgcAtom& a : atoms)
        {
        shiftXY.Multiply(a.m_point, a.m_point);
        for (DPoint3d& lp : a.m_linePoints)
            shiftXY.Multiply(lp, lp);
        if (a.m_curveVectorXY.IsValid())
            a.m_curveVectorXY = a.m_curveVectorXY->Clone(shiftXY);
        if (!a.m_box.IsNull())
            {
            shiftXY.Multiply(a.m_box.low, a.m_box.low);
            shiftXY.Multiply(a.m_box.high, a.m_box.high);
            }
        }
    }

static void ExtractAtomLayersXY(
    bvector<OgcAtom> const& atoms,
    bvector<bvector<DPoint3d>>& outLines,
    bvector<DPoint3d>& outPoints)
    {
    for (OgcAtom const& a : atoms)
        {
        if (a.m_kind == OgcAtomKind::Point)
            outPoints.push_back(ToXY(a.m_point));
        else if (a.m_kind == OgcAtomKind::LineString && a.m_linePoints.size() >= 2)
            {
            bvector<DPoint3d> xy;
            xy.reserve(a.m_linePoints.size());
            for (DPoint3dCR p : a.m_linePoints)
                xy.push_back(ToXY(p));
            outLines.push_back(std::move(xy));
            }
        }
    }

static CurveVectorPtr BuildCirclePolygonXY(DPoint3dCR center, double radius, size_t numSegments)
    {
    bvector<DPoint3d> pts;
    pts.reserve(numSegments + 1);
    double const dTheta = msGeomConst_2pi / static_cast<double>(numSegments);
    for (size_t i = 0; i < numSegments; ++i)
        {
        double const theta = static_cast<double>(i) * dTheta;
        pts.push_back(DPoint3d::FromXYZ(center.x + radius * std::cos(theta), center.y + radius * std::sin(theta), 0.0));
        }
    pts.push_back(pts.front());
    return CurveVector::CreateLinear(pts, CurveVector::BOUNDARY_TYPE_Outer);
    }

static CurveVectorPtr BuildSegmentStadiumXY(DPoint3dCR a, DPoint3dCR b, double radius, size_t circleSegments)
    {
    double const dx = b.x - a.x;
    double const dy = b.y - a.y;
    double const len = std::hypot(dx, dy);
    if (len <= Tolerance::Distance)
        return BuildCirclePolygonXY(a, radius, circleSegments);

    size_t const halfSegs = std::max<size_t>(4, circleSegments / 2);
    double const baseAngle = std::atan2(dy, dx);
    double const step = msGeomConst_pi / static_cast<double>(halfSegs);

    bvector<DPoint3d> pts;
    pts.reserve(2 * halfSegs + 3);
    // Semicircle around b from right normal (baseAngle - pi/2) CCW to left normal (baseAngle + pi/2).
    double const startB = baseAngle - msGeomConst_piOver2;
    for (size_t i = 0; i <= halfSegs; ++i)
        {
        double const theta = startB + static_cast<double>(i) * step;
        pts.push_back(DPoint3d::FromXYZ(b.x + radius * std::cos(theta), b.y + radius * std::sin(theta), 0.0));
        }
    // Semicircle around a from left normal (baseAngle + pi/2) CCW to right normal (baseAngle + 3*pi/2).
    double const startA = baseAngle + msGeomConst_piOver2;
    for (size_t i = 0; i <= halfSegs; ++i)
        {
        double const theta = startA + static_cast<double>(i) * step;
        pts.push_back(DPoint3d::FromXYZ(a.x + radius * std::cos(theta), a.y + radius * std::sin(theta), 0.0));
        }
    pts.push_back(pts.front());
    return CurveVector::CreateLinear(pts, CurveVector::BOUNDARY_TYPE_Outer);
    }

// Thread-safe EPSG -> BaseGCS cache (CS-Map uses global error state so all GCS lookups & reprojections share s_geoCoordMutex).
static std::mutex s_geoCoordMutex;
static std::unordered_map<int32_t, GeoCoordinates::BaseGCSPtr> s_epsgGcsCache;

static GeoCoordinates::BaseGCSPtr ResolveEpsgGcsLocked(int32_t epsgCode, Utf8StringR err)
    {
    if (epsgCode <= 0)
        {
        err.Sprintf("ST_Transform requires a positive EPSG SRID (got %d).", epsgCode);
        return nullptr;
        }
    auto it = s_epsgGcsCache.find(epsgCode);
    if (it != s_epsgGcsCache.end())
        return it->second;

    T_HOST.GetGeoCoordinationAdmin()._GetServices();
    if (!GeoCoordinates::BaseGCS::IsLibraryInitialized())
        {
        err = "ST_Transform: GeoCoord coordinate system library is not initialized.";
        return nullptr;
        }

    GeoCoordinates::BaseGCSPtr gcs = GeoCoordinates::BaseGCS::CreateGCS();
    StatusInt warning = SUCCESS;
    Utf8String msg;
    if (gcs.IsValid() && SUCCESS == gcs->InitFromEPSGCode(&warning, &msg, epsgCode) && gcs->IsValid())
        {
        gcs->SetReprojectElevation(true);
        s_epsgGcsCache.emplace(epsgCode, gcs);
        return gcs;
        }

    // Explicit fallback for WGS84 geographic (EPSG:4326 -> CS-Map "LL84").
    if (epsgCode == 4326)
        {
        GeoCoordinates::BaseGCSPtr ll84 = GeoCoordinates::BaseGCS::CreateGCS("LL84");
        if (ll84.IsValid() && ll84->IsValid())
            {
            ll84->SetReprojectElevation(true);
            s_epsgGcsCache.emplace(epsgCode, ll84);
            return ll84;
            }
        }

    err.Sprintf("ST_Transform: unknown or unsupported EPSG SRID %d%s%s.",
        epsgCode, msg.empty() ? "" : ": ", msg.c_str());
    return nullptr;
    }

static bool IsHardReprojectError(ReprojectStatus st)
    {
    return st != REPROJECT_Success
        && st != REPROJECT_CSMAPERR_OutOfUsefulRange
        && st != REPROJECT_CSMAPERR_VerticalDatumConversionError;
    }

} // anonymous namespace

bool OgcConvexHull2d(PreparedGeometry const& a, GeometryQueryValue& outValue, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    bvector<OgcAtom> const* pAtoms = nullptr;
    if (!GetOgcAtoms(a, "ST_ConvexHull", pAtoms, isInterrupted, err))
        return false;
    bvector<OgcAtom> const& atoms = *pAtoms;

    outValue = GeometryQueryValue();
    outValue.m_frame = a.m_value.m_frame;
    outValue.m_coordDim = 2;
    outValue.m_sourceKind = SourceKind::Ogc;

    if (atoms.empty())
        {
        outValue.m_ogcRootType = OgcType::GeometryCollection;
        outValue.RecomputeFlagsAndBBox();
        return true;
        }

    bvector<DPoint3d> rawPts;
    CollectAtomVerticesXY(atoms, rawPts);
    if (rawPts.empty())
        {
        outValue.m_ogcRootType = OgcType::GeometryCollection;
        outValue.RecomputeFlagsAndBBox();
        return true;
        }

    double centerX = 0.0, centerY = 0.0;
    ComputeLocalOriginXY(atoms, nullptr, centerX, centerY);

    bvector<DPoint3d> shifted;
    shifted.reserve(rawPts.size());
    for (DPoint3dCR p : rawPts)
        shifted.push_back(DPoint3d::FromXYZ(p.x - centerX, p.y - centerY, 0.0));

    bvector<DPoint3d> hull;
    DPoint3dOps::ConvexHullXY(shifted, hull);

    // Strip any duplicate closing vertex or near-coincident consecutive points.
    bvector<DPoint3d> clean;
    clean.reserve(hull.size());
    for (DPoint3dCR p : hull)
        {
        if (clean.empty() || DistXY(clean.back(), p) > Tolerance::Distance)
            clean.push_back(p);
        }
    if (clean.size() > 1 && DistXY(clean.front(), clean.back()) <= Tolerance::Distance)
        clean.pop_back();

    // Shift back to world coordinates.
    for (DPoint3d& p : clean)
        {
        p.x += centerX;
        p.y += centerY;
        p.z = 0.0;
        }

    if (clean.empty())
        {
        outValue.m_ogcRootType = OgcType::GeometryCollection;
        outValue.RecomputeFlagsAndBBox();
        return true;
        }
    if (clean.size() == 1)
        return outValue.SetPoint(a.m_value.m_frame, 2, clean[0], err);

    if (clean.size() == 2)
        {
        if (!AppendOgcLineStringEntry(clean, outValue.m_entries, err))
            return false;
        outValue.m_ogcRootType = OgcType::LineString;
        outValue.RecomputeFlagsAndBBox();
        return true;
        }

    // Check if collinear (zero area): pick extreme endpoints along the hull direction.
    bvector<DPoint3d> shiftedClean;
    shiftedClean.reserve(clean.size());
    for (DPoint3dCR p : clean)
        shiftedClean.push_back(DPoint3d::FromXYZ(p.x - centerX, p.y - centerY, 0.0));
    double const signedArea = ComputeSignedRingAreaXY(shiftedClean);
    if (std::fabs(signedArea) <= Tolerance::ProjectedArea)
        {
        // Find the two furthest points.
        size_t bestI = 0, bestJ = 1;
        double bestDistSq = -1.0;
        for (size_t i = 0; i < clean.size(); ++i)
            {
            for (size_t j = i + 1; j < clean.size(); ++j)
                {
                double const dx = clean[j].x - clean[i].x;
                double const dy = clean[j].y - clean[i].y;
                double const d2 = dx * dx + dy * dy;
                if (d2 > bestDistSq)
                    {
                    bestDistSq = d2;
                    bestI = i;
                    bestJ = j;
                    }
                }
            }
        if (bestDistSq <= Tolerance::Distance * Tolerance::Distance)
            return outValue.SetPoint(a.m_value.m_frame, 2, clean[bestI], err);
        bvector<DPoint3d> seg = {clean[bestI], clean[bestJ]};
        if (!AppendOgcLineStringEntry(seg, outValue.m_entries, err))
            return false;
        outValue.m_ogcRootType = OgcType::LineString;
        outValue.RecomputeFlagsAndBBox();
        return true;
        }

    if (signedArea < 0.0)
        std::reverse(clean.begin(), clean.end());
    clean.push_back(clean.front());

    CurveVectorPtr polyCv = CurveVector::CreateLinear(clean, CurveVector::BOUNDARY_TYPE_Outer);
    if (!polyCv.IsValid())
        {
        err = "ST_ConvexHull failed to construct polygon.";
        return false;
        }
    IGeometryPtr ig = IGeometry::Create(polyCv);
    GeometryEntry entry;
    entry.m_kind = EntryKind::Polygon;
    entry.m_ogcType = OgcType::Polygon;
    entry.m_liveGeom = ig;
    BentleyGeometryFlatBuffer::GeometryToBytes(*ig, entry.m_payload);
    DRange3d r;
    if (ig->TryGetRange(r) && !r.IsNull())
        {
        entry.m_subRange = r;
        entry.m_hasSubRange = true;
        }
    outValue.m_entries.push_back(std::move(entry));
    outValue.m_ogcRootType = OgcType::Polygon;
    outValue.RecomputeFlagsAndBBox();
    return true;
    }

bool OgcLineLocatePoint2d(
    PreparedGeometry const& line,
    PreparedGeometry const& point,
    std::optional<double>& outFraction,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    outFraction.reset();
    if (!ValidateSameFrame(line.m_value.m_frame, point.m_value.m_frame, err))
        return false;

    bvector<OgcAtom> const* pLineAtoms = nullptr;
    bvector<OgcAtom> const* pPointAtoms = nullptr;
    if (!GetOgcAtoms(line, "ST_LineLocatePoint", pLineAtoms, isInterrupted, err)
        || !GetOgcAtoms(point, "ST_LineLocatePoint", pPointAtoms, isInterrupted, err))
        return false;

    if (line.m_value.m_isEmpty || pLineAtoms->empty())
        {
        if (line.m_value.m_ogcRootType != OgcType::LineString && line.m_value.m_ogcRootType != OgcType::None)
            {
            err = "ST_LineLocatePoint requires a LineString as its first argument.";
            return false;
            }
        return true;
        }
    if (point.m_value.m_isEmpty || pPointAtoms->empty())
        {
        if (point.m_value.m_ogcRootType != OgcType::Point && point.m_value.m_ogcRootType != OgcType::None)
            {
            err = "ST_LineLocatePoint requires a Point as its second argument.";
            return false;
            }
        return true;
        }

    if (pLineAtoms->size() != 1 || (*pLineAtoms)[0].m_kind != OgcAtomKind::LineString
        || line.m_value.m_ogcRootType == OgcType::MultiLineString
        || line.m_value.m_ogcRootType == OgcType::GeometryCollection)
        {
        err = "ST_LineLocatePoint requires a single LineString as its first argument.";
        return false;
        }
    if (pPointAtoms->size() != 1 || (*pPointAtoms)[0].m_kind != OgcAtomKind::Point
        || point.m_value.m_ogcRootType == OgcType::MultiPoint
        || point.m_value.m_ogcRootType == OgcType::GeometryCollection)
        {
        err = "ST_LineLocatePoint requires a single Point as its second argument.";
        return false;
        }

    bvector<DPoint3d> const& pts = (*pLineAtoms)[0].m_linePoints;
    DPoint3d const q = ToXY((*pPointAtoms)[0].m_point);

    double totalLen = 0.0;
    double bestDistSq = DBL_MAX;
    double bestStation = 0.0;
    for (size_t i = 0; i + 1 < pts.size(); ++i)
        {
        if ((i & 0x3ffu) == 0 && !CheckInterrupt(isInterrupted, err))
            return false;
        double const ax = pts[i].x, ay = pts[i].y;
        double const bx = pts[i + 1].x, by = pts[i + 1].y;
        double const dx = bx - ax, dy = by - ay;
        double const lenSq = dx * dx + dy * dy;
        double const segLen = std::sqrt(lenSq);
        double t = 0.0;
        if (lenSq > 0.0)
            t = std::clamp(((q.x - ax) * dx + (q.y - ay) * dy) / lenSq, 0.0, 1.0);
        double const cx = ax + t * dx;
        double const cy = ay + t * dy;
        double const d2 = (q.x - cx) * (q.x - cx) + (q.y - cy) * (q.y - cy);
        if (d2 < bestDistSq)
            {
            bestDistSq = d2;
            bestStation = totalLen + t * segLen;
            }
        totalLen += segLen;
        }

    outFraction = (totalLen <= Tolerance::Distance) ? 0.0 : std::clamp(bestStation / totalLen, 0.0, 1.0);
    return true;
    }

bool OgcLineInterpolatePoint(
    PreparedGeometry const& line,
    double fraction,
    GeometryQueryValue& outValue,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    if (!std::isfinite(fraction) || fraction < 0.0 || fraction > 1.0)
        {
        err = "ST_LineInterpolatePoint requires a finite fraction in [0, 1].";
        return false;
        }

    bvector<OgcAtom> const* pLineAtoms = nullptr;
    if (!GetOgcAtoms(line, "ST_LineInterpolatePoint", pLineAtoms, isInterrupted, err))
        return false;

    uint8_t const dim = (line.m_value.m_coordDim == 3) ? 3 : 2;
    if (line.m_value.m_isEmpty || pLineAtoms->empty())
        {
        if (line.m_value.m_ogcRootType != OgcType::LineString && line.m_value.m_ogcRootType != OgcType::None)
            {
            err = "ST_LineInterpolatePoint requires a LineString as its first argument.";
            return false;
            }
        outValue.SetEmptyPoint(line.m_value.m_frame, dim);
        return true;
        }

    if (pLineAtoms->size() != 1 || (*pLineAtoms)[0].m_kind != OgcAtomKind::LineString
        || line.m_value.m_ogcRootType == OgcType::MultiLineString
        || line.m_value.m_ogcRootType == OgcType::GeometryCollection)
        {
        err = "ST_LineInterpolatePoint requires a single LineString as its first argument.";
        return false;
        }

    bvector<DPoint3d> const& pts = (*pLineAtoms)[0].m_linePoints;
    if (pts.empty())
        {
        outValue.SetEmptyPoint(line.m_value.m_frame, dim);
        return true;
        }
    if (fraction == 0.0 || pts.size() == 1)
        {
        DPoint3d p = pts.front();
        if (dim == 2)
            p.z = 0.0;
        return outValue.SetPoint(line.m_value.m_frame, dim, p, err);
        }
    if (fraction == 1.0)
        {
        DPoint3d p = pts.back();
        if (dim == 2)
            p.z = 0.0;
        return outValue.SetPoint(line.m_value.m_frame, dim, p, err);
        }

    double totalLen = 0.0;
    for (size_t i = 0; i + 1 < pts.size(); ++i)
        totalLen += DistXY(pts[i], pts[i + 1]);

    if (totalLen <= Tolerance::Distance)
        {
        DPoint3d p = pts.front();
        if (dim == 2)
            p.z = 0.0;
        return outValue.SetPoint(line.m_value.m_frame, dim, p, err);
        }

    double const target = fraction * totalLen;
    double accum = 0.0;
    DPoint3d interp = pts.back();
    for (size_t i = 0; i + 1 < pts.size(); ++i)
        {
        if ((i & 0x3ffu) == 0 && !CheckInterrupt(isInterrupted, err))
            return false;
        double const segLen = DistXY(pts[i], pts[i + 1]);
        if (segLen > 0.0 && accum + segLen >= target)
            {
            double const localT = std::clamp((target - accum) / segLen, 0.0, 1.0);
            interp = DPoint3d::FromInterpolate(pts[i], localT, pts[i + 1]);
            break;
            }
        accum += segLen;
        }
    if (dim == 2)
        interp.z = 0.0;
    return outValue.SetPoint(line.m_value.m_frame, dim, interp, err);
    }

bool OgcUnion2d(PreparedGeometry const& a, PreparedGeometry const& b, GeometryQueryValue& outValue, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    if (!ValidateSameFrame(a.m_value.m_frame, b.m_value.m_frame, err))
        return false;

    bvector<OgcAtom> const* pAtomsA = nullptr;
    bvector<OgcAtom> const* pAtomsB = nullptr;
    if (!GetOgcAtoms(a, "ST_Union", pAtomsA, isInterrupted, err)
        || !GetOgcAtoms(b, "ST_Union", pAtomsB, isInterrupted, err))
        return false;

    bvector<OgcAtom> atomsA = *pAtomsA;
    bvector<OgcAtom> atomsB = *pAtomsB;
    double centerX = 0.0, centerY = 0.0;
    ComputeLocalOriginXY(atomsA, &atomsB, centerX, centerY);
    Transform const shift = Transform::From(-centerX, -centerY, 0.0);
    Transform const unshift = Transform::From(centerX, centerY, 0.0);
    ShiftAtomsXY(atomsA, shift);
    ShiftAtomsXY(atomsB, shift);

    CurveVectorPtr polyA, polyB;
    if (!UnionPolygonsXY(atomsA, polyA, isInterrupted, err)
        || !UnionPolygonsXY(atomsB, polyB, isInterrupted, err))
        return false;

    CurveVectorPtr outRegion;
    if (polyA.IsValid() && polyB.IsValid())
        {
        DRange3d rangeA = DRange3d::NullRange(), rangeB = DRange3d::NullRange();
        polyA->GetRange(rangeA);
        polyB->GetRange(rangeB);
        if (!BoxesOverlapXY(rangeA, rangeB, Tolerance::Distance))
            {
            outRegion = CurveVector::Create(CurveVector::BOUNDARY_TYPE_UnionRegion);
            AppendRegionComponents(*polyA, *outRegion);
            AppendRegionComponents(*polyB, *outRegion);
            }
        else if (!VuBooleanRegions2d(*polyA, *polyB, VuBoolOp::Union, outRegion, isInterrupted, err))
            return false;
        }
    else
        outRegion = polyA.IsValid() ? polyA : polyB;

    bvector<bvector<DPoint3d>> linesA, linesB;
    bvector<DPoint3d> ptsA, ptsB;
    ExtractAtomLayersXY(atomsA, linesA, ptsA);
    ExtractAtomLayersXY(atomsB, linesB, ptsB);

    // Keep linear portions strictly outside the unioned areal region; deduplicate collinear overlap between B and A.
    bvector<bvector<DPoint3d>> outLines;
    auto collectOutsideLines = [&](bvector<bvector<DPoint3d>> const& src, bvector<bvector<DPoint3d>>& dst) -> bool
        {
        for (auto const& l : src)
            {
            if (outRegion.IsValid())
                {
                if (!SplitPolylineByRegion2d(l, *outRegion, nullptr, nullptr, &dst, isInterrupted, err))
                    return false;
                }
            else
                dst.push_back(l);
            }
        return true;
        };

    bvector<bvector<DPoint3d>> keptA, keptB;
    if (!collectOutsideLines(linesA, keptA) || !collectOutsideLines(linesB, keptB))
        return false;

    bvector<Seg2d> segsA;
    CollectLineSegments2d(keptA, segsA);
    for (auto& l : keptA)
        outLines.push_back(std::move(l));
    for (auto const& l : keptB)
        SubtractCollinearSegmentsFromPolyline2d(l, segsA, outLines);

    // Keep points not covered by the unioned areal or linear parts.
    bvector<DPoint3d> candidatePts;
    for (DPoint3dCR p : ptsA)
        {
        if (!IsPointCoveredByRegionOrLines2d(p, outRegion, outLines))
            candidatePts.push_back(p);
        }
    for (DPoint3dCR p : ptsB)
        {
        if (!IsPointCoveredByRegionOrLines2d(p, outRegion, outLines))
            candidatePts.push_back(p);
        }
    bvector<DPoint3d> outPts;
    DeduplicatePoints2d(candidatePts, outPts);

    return FinalizeOgc2dResult(a.m_value.m_frame, outRegion, outLines, outPts, unshift, 0.0, "ST_Union", outValue, err);
    }

bool OgcIntersection2d(PreparedGeometry const& a, PreparedGeometry const& b, GeometryQueryValue& outValue, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    if (!ValidateSameFrame(a.m_value.m_frame, b.m_value.m_frame, err))
        return false;

    bvector<OgcAtom> const* pAtomsA = nullptr;
    bvector<OgcAtom> const* pAtomsB = nullptr;
    if (!GetOgcAtoms(a, "ST_Intersection", pAtomsA, isInterrupted, err)
        || !GetOgcAtoms(b, "ST_Intersection", pAtomsB, isInterrupted, err))
        return false;

    if (pAtomsA->empty() || pAtomsB->empty())
        return FinalizeOgc2dResult(a.m_value.m_frame, nullptr, {}, {}, Transform::FromIdentity(), 0.0, "ST_Intersection", outValue, err);

    bvector<OgcAtom> atomsA = *pAtomsA;
    bvector<OgcAtom> atomsB = *pAtomsB;
    double centerX = 0.0, centerY = 0.0;
    ComputeLocalOriginXY(atomsA, &atomsB, centerX, centerY);
    Transform const shift = Transform::From(-centerX, -centerY, 0.0);
    Transform const unshift = Transform::From(centerX, centerY, 0.0);
    ShiftAtomsXY(atomsA, shift);
    ShiftAtomsXY(atomsB, shift);

    CurveVectorPtr polyA, polyB;
    if (!UnionPolygonsXY(atomsA, polyA, isInterrupted, err)
        || !UnionPolygonsXY(atomsB, polyB, isInterrupted, err))
        return false;

    CurveVectorPtr outRegion;
    bool polysOverlapBox = false;
    DRange3d polyOverlapBox = DRange3d::NullRange();
    if (polyA.IsValid() && polyB.IsValid())
        {
        DRange3d rangeA = DRange3d::NullRange(), rangeB = DRange3d::NullRange();
        polyA->GetRange(rangeA);
        polyB->GetRange(rangeB);
        polysOverlapBox = BoxesOverlapXY(rangeA, rangeB, Tolerance::Distance);
        if (polysOverlapBox)
            {
            polyOverlapBox.low.x = std::max(rangeA.low.x, rangeB.low.x) - Tolerance::Distance;
            polyOverlapBox.low.y = std::max(rangeA.low.y, rangeB.low.y) - Tolerance::Distance;
            polyOverlapBox.high.x = std::min(rangeA.high.x, rangeB.high.x) + Tolerance::Distance;
            polyOverlapBox.high.y = std::min(rangeA.high.y, rangeB.high.y) + Tolerance::Distance;
            if (!VuBooleanRegions2d(*polyA, *polyB, VuBoolOp::Intersection, outRegion, isInterrupted, err))
                return false;
            if (outRegion.IsValid())
                {
                DPoint3d c;
                double area = 0.0;
                if (!outRegion->CentroidAreaXY(c, area) || !std::isfinite(area) || std::fabs(area) <= Tolerance::ProjectedArea)
                    outRegion = nullptr;
                }
            }
        }

    bvector<bvector<DPoint3d>> linesA, linesB;
    bvector<DPoint3d> ptsA, ptsB;
    ExtractAtomLayersXY(atomsA, linesA, ptsA);
    ExtractAtomLayersXY(atomsB, linesB, ptsB);

    bvector<bvector<DPoint3d>> rawLines;
    bvector<DPoint3d> rawPoints;

    // Sweep-and-prune helper for segment-set intersection (replaces O(N*M) all-pairs loops).
    auto intersectSegmentSets = [&](
        bvector<Seg2d> const& setA,
        bvector<Seg2d> const& setB,
        DRange3d const* clipBox,
        bvector<DPoint3d>& outPts,
        bvector<Seg2d>& outOv) -> bool
        {
        if (setA.empty() || setB.empty())
            return true;
        struct IndexedSeg
            {
            Seg2d const* m_seg;
            double m_minX, m_maxX, m_minY, m_maxY;
            };
        auto buildFiltered = [&](bvector<Seg2d> const& src, bvector<IndexedSeg>& dst)
            {
            dst.reserve(src.size());
            for (Seg2d const& s : src)
                {
                double const minX = std::min(s.m_a.x, s.m_b.x);
                double const maxX = std::max(s.m_a.x, s.m_b.x);
                double const minY = std::min(s.m_a.y, s.m_b.y);
                double const maxY = std::max(s.m_a.y, s.m_b.y);
                if (clipBox != nullptr && (maxX < clipBox->low.x || minX > clipBox->high.x || maxY < clipBox->low.y || minY > clipBox->high.y))
                    continue;
                dst.push_back(IndexedSeg{&s, minX, maxX, minY, maxY});
                }
            };
        bvector<IndexedSeg> filtA, filtB;
        buildFiltered(setA, filtA);
        buildFiltered(setB, filtB);
        if (filtA.empty() || filtB.empty())
            return true;

        std::sort(filtA.begin(), filtA.end(), [](IndexedSeg const& x, IndexedSeg const& y) {return x.m_minX < y.m_minX;});
        std::sort(filtB.begin(), filtB.end(), [](IndexedSeg const& x, IndexedSeg const& y) {return x.m_minX < y.m_minX;});

        double const tol = Tolerance::Distance;
        size_t ops = 0;
        size_t bStart = 0;
        for (IndexedSeg const& sa : filtA)
            {
            while (bStart < filtB.size() && filtB[bStart].m_maxX + tol < sa.m_minX)
                ++bStart;
            for (size_t j = bStart; j < filtB.size(); ++j)
                {
                IndexedSeg const& sb = filtB[j];
                if (sb.m_minX > sa.m_maxX + tol)
                    break;
                if (sa.m_maxY + tol < sb.m_minY || sb.m_maxY + tol < sa.m_minY)
                    continue;
                if ((++ops & 0x3ffu) == 0 && !CheckInterrupt(isInterrupted, err))
                    return false;
                IntersectSegments2d(*sa.m_seg, *sb.m_seg, outPts, outOv);
                }
            }
        return true;
        };

    // 1. Lines of A inside/on polyB, and lines of B inside/on polyA.
    if (polyB.IsValid() && !linesA.empty())
        {
        for (auto const& l : linesA)
            {
            if (!SplitPolylineByRegion2d(l, *polyB, &rawLines, &rawLines, nullptr, isInterrupted, err))
                return false;
            }
        // Boundary-only point contacts of linesA with polyB (e.g. a line touching a polygon vertex).
        bvector<Seg2d> segsLA, segsPB;
        CollectLineSegments2d(linesA, segsLA);
        CollectRegionBoundarySegments2d(polyB, segsPB);
        bvector<Seg2d> dummyOverlap;
        if (!intersectSegmentSets(segsLA, segsPB, nullptr, rawPoints, dummyOverlap))
            return false;
        }
    if (polyA.IsValid() && !linesB.empty())
        {
        for (auto const& l : linesB)
            {
            if (!SplitPolylineByRegion2d(l, *polyA, &rawLines, &rawLines, nullptr, isInterrupted, err))
                return false;
            }
        bvector<Seg2d> segsLB, segsPA;
        CollectLineSegments2d(linesB, segsLB);
        CollectRegionBoundarySegments2d(polyA, segsPA);
        bvector<Seg2d> dummyOverlap;
        if (!intersectSegmentSets(segsLB, segsPA, nullptr, rawPoints, dummyOverlap))
            return false;
        }

    // 2. Line-line intersections (overlapping segments + point crossings).
    bvector<Seg2d> overlapSegs;
    if (!linesA.empty() && !linesB.empty())
        {
        bvector<Seg2d> segsA, segsB;
        CollectLineSegments2d(linesA, segsA);
        CollectLineSegments2d(linesB, segsB);
        if (!intersectSegmentSets(segsA, segsB, nullptr, rawPoints, overlapSegs))
            return false;
        }

    // 3. Polygon-polygon boundary touch (0-area edge or vertex contact not covered by outRegion).
    if (polysOverlapBox)
        {
        bvector<Seg2d> segsPA, segsPB;
        CollectRegionBoundarySegments2d(polyA, segsPA);
        CollectRegionBoundarySegments2d(polyB, segsPB);
        if (!intersectSegmentSets(segsPA, segsPB, &polyOverlapBox, rawPoints, overlapSegs))
            return false;
        }

    if (!overlapSegs.empty())
        ChainSegmentsIntoPolylines2d(overlapSegs, rawLines);

    // Filter out any line pieces already covered by outRegion.
    bvector<bvector<DPoint3d>> outLines;
    if (outRegion.IsValid())
        {
        for (auto const& l : rawLines)
            {
            if (!SplitPolylineByRegion2d(l, *outRegion, nullptr, nullptr, &outLines, isInterrupted, err))
                return false;
            }
        }
    else
        {
        outLines = std::move(rawLines);
        }

    // 4. Points of A covered by B, and points of B covered by A.
    for (DPoint3dCR p : ptsA)
        {
        bool hit = IsPointCoveredByRegionOrLines2d(p, polyB, linesB);
        if (!hit)
            {
            for (DPoint3dCR q : ptsB)
                {
                if (DistXY(p, q) <= Tolerance::Distance)
                    {
                    hit = true;
                    break;
                    }
                }
            }
        if (hit)
            rawPoints.push_back(p);
        }
    for (DPoint3dCR p : ptsB)
        {
        if (IsPointCoveredByRegionOrLines2d(p, polyA, linesA))
            rawPoints.push_back(p);
        }

    // Filter out points already covered by outRegion or outLines, and deduplicate.
    bvector<DPoint3d> filteredPts;
    for (DPoint3dCR p : rawPoints)
        {
        if (!IsPointCoveredByRegionOrLines2d(p, outRegion, outLines))
            filteredPts.push_back(p);
        }
    bvector<DPoint3d> outPts;
    DeduplicatePoints2d(filteredPts, outPts);

    return FinalizeOgc2dResult(a.m_value.m_frame, outRegion, outLines, outPts, unshift, 0.0, "ST_Intersection", outValue, err);
    }

bool OgcDifference2d(PreparedGeometry const& a, PreparedGeometry const& b, GeometryQueryValue& outValue, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    if (!ValidateSameFrame(a.m_value.m_frame, b.m_value.m_frame, err))
        return false;

    bvector<OgcAtom> const* pAtomsA = nullptr;
    bvector<OgcAtom> const* pAtomsB = nullptr;
    if (!GetOgcAtoms(a, "ST_Difference", pAtomsA, isInterrupted, err)
        || !GetOgcAtoms(b, "ST_Difference", pAtomsB, isInterrupted, err))
        return false;

    if (pAtomsA->empty())
        return FinalizeOgc2dResult(a.m_value.m_frame, nullptr, {}, {}, Transform::FromIdentity(), 0.0, "ST_Difference", outValue, err);

    bvector<OgcAtom> atomsA = *pAtomsA;
    bvector<OgcAtom> atomsB = *pAtomsB;
    double centerX = 0.0, centerY = 0.0;
    ComputeLocalOriginXY(atomsA, &atomsB, centerX, centerY);
    Transform const shift = Transform::From(-centerX, -centerY, 0.0);
    Transform const unshift = Transform::From(centerX, centerY, 0.0);
    ShiftAtomsXY(atomsA, shift);
    ShiftAtomsXY(atomsB, shift);

    CurveVectorPtr polyA, polyB;
    if (!UnionPolygonsXY(atomsA, polyA, isInterrupted, err)
        || !UnionPolygonsXY(atomsB, polyB, isInterrupted, err))
        return false;

    CurveVectorPtr outRegion;
    if (polyA.IsValid())
        {
        if (polyB.IsValid())
            {
            DRange3d rangeA = DRange3d::NullRange(), rangeB = DRange3d::NullRange();
            polyA->GetRange(rangeA);
            polyB->GetRange(rangeB);
            if (!BoxesOverlapXY(rangeA, rangeB, Tolerance::Distance))
                {
                outRegion = polyA;
                }
            else
                {
                if (!VuBooleanRegions2d(*polyA, *polyB, VuBoolOp::Difference, outRegion, isInterrupted, err))
                    return false;
                if (outRegion.IsValid())
                    {
                    DPoint3d c;
                    double area = 0.0;
                    if (!outRegion->CentroidAreaXY(c, area) || !std::isfinite(area) || std::fabs(area) <= Tolerance::ProjectedArea)
                        outRegion = nullptr;
                    }
                }
            }
        else
            {
            outRegion = polyA;
            }
        }

    bvector<bvector<DPoint3d>> linesA, linesB;
    bvector<DPoint3d> ptsA, ptsB;
    ExtractAtomLayersXY(atomsA, linesA, ptsA);
    ExtractAtomLayersXY(atomsB, linesB, ptsB);

    // Subtract polyB and collinear segments of linesB from linesA; also exclude pieces covered by outRegion.
    bvector<bvector<DPoint3d>> afterPolyB;
    if (polyB.IsValid())
        {
        for (auto const& l : linesA)
            {
            if (!SplitPolylineByRegion2d(l, *polyB, nullptr, nullptr, &afterPolyB, isInterrupted, err))
                return false;
            }
        }
    else
        {
        afterPolyB = std::move(linesA);
        }

    bvector<Seg2d> segsB;
    CollectLineSegments2d(linesB, segsB);
    bvector<bvector<DPoint3d>> afterLinesB;
    if (!segsB.empty())
        {
        for (auto const& l : afterPolyB)
            SubtractCollinearSegmentsFromPolyline2d(l, segsB, afterLinesB);
        }
    else
        {
        afterLinesB = std::move(afterPolyB);
        }

    bvector<bvector<DPoint3d>> outLines;
    if (outRegion.IsValid())
        {
        for (auto const& l : afterLinesB)
            {
            if (!SplitPolylineByRegion2d(l, *outRegion, nullptr, nullptr, &outLines, isInterrupted, err))
                return false;
            }
        }
    else
        {
        outLines = std::move(afterLinesB);
        }

    // Keep points of A that are not covered by B and not already covered by outRegion / outLines.
    bvector<DPoint3d> candidatePts;
    for (DPoint3dCR p : ptsA)
        {
        if (IsPointCoveredByRegionOrLines2d(p, polyB, linesB))
            continue;
        bool inPtsB = false;
        for (DPoint3dCR q : ptsB)
            {
            if (DistXY(p, q) <= Tolerance::Distance)
                {
                inPtsB = true;
                break;
                }
            }
        if (inPtsB)
            continue;
        if (!IsPointCoveredByRegionOrLines2d(p, outRegion, outLines))
            candidatePts.push_back(p);
        }
    bvector<DPoint3d> outPts;
    DeduplicatePoints2d(candidatePts, outPts);

    return FinalizeOgc2dResult(a.m_value.m_frame, outRegion, outLines, outPts, unshift, 0.0, "ST_Difference", outValue, err);
    }

//=======================================================================================
// Fast VuSet-backed 2D buffer helpers (eliminates RG collinear-arc hangs & O(N^2) unions)
//=======================================================================================
struct BufferVuSetGuard
    {
    VuSetP m_graph = nullptr;
    explicit BufferVuSetGuard(VuSetP g) : m_graph(g) {}
    ~BufferVuSetGuard() {if (m_graph != nullptr) vu_freeVuSet(m_graph);}
    BufferVuSetGuard(BufferVuSetGuard const&) = delete;
    BufferVuSetGuard& operator=(BufferVuSetGuard const&) = delete;
    };

struct OrientedRing2d
    {
    bvector<DPoint3d> m_pts; // Open ring (no duplicate closing vertex), z=0.
    DRange2d m_range = DRange2d::NullRange();
    double m_signedArea = 0.0; // >0 for CCW outer, <0 for CW hole.
    bool m_isHole = false;
    };

static void SimplifyCollinearPolyline2d(bvector<DPoint3d> const& inPts, bvector<DPoint3d>& outPts)
    {
    outPts.clear();
    if (inPts.empty())
        return;

    bvector<DPoint3d> dedup;
    dedup.reserve(inPts.size());
    for (DPoint3dCR raw : inPts)
        {
        DPoint3d const p = ToXY(raw);
        if (dedup.empty() || DistXY(dedup.back(), p) > Tolerance::Distance)
            dedup.push_back(p);
        }
    if (dedup.size() <= 2)
        {
        outPts = std::move(dedup);
        return;
        }

    outPts.reserve(dedup.size());
    outPts.push_back(dedup[0]);
    for (size_t i = 1; i + 1 < dedup.size(); ++i)
        {
        DPoint3dCR a = outPts.back();
        DPoint3dCR b = dedup[i];
        DPoint3dCR c = dedup[i + 1];
        double const ux = b.x - a.x, uy = b.y - a.y;
        double const vx = c.x - b.x, vy = c.y - b.y;
        double const lenU = std::hypot(ux, uy);
        double const lenV = std::hypot(vx, vy);
        if (lenU <= Tolerance::Distance || lenV <= Tolerance::Distance)
            continue;
        double const dot = ux * vx + uy * vy;
        double const cross = ux * vy - uy * vx;
        double const span = std::hypot(c.x - a.x, c.y - a.y);
        double const perpDist = (span > Tolerance::Distance) ? std::fabs((b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x)) / span : 0.0;
        if (dot > 0.0 && std::fabs(cross) <= 1.0e-10 * lenU * lenV && perpDist <= 1.0e-10)
            continue;
        outPts.push_back(b);
        }
    outPts.push_back(dedup.back());
    }

static void SimplifyCollinearRing2d(bvector<DPoint3d> const& inPts, bvector<DPoint3d>& outOpen)
    {
    outOpen.clear();
    if (inPts.size() < 3)
        return;

    bvector<DPoint3d> ring;
    ring.reserve(inPts.size());
    for (DPoint3dCR raw : inPts)
        {
        DPoint3d const p = ToXY(raw);
        if (ring.empty() || DistXY(ring.back(), p) > Tolerance::Distance)
            ring.push_back(p);
        }
    while (ring.size() > 1 && DistXY(ring.front(), ring.back()) <= Tolerance::Distance)
        ring.pop_back();
    if (ring.size() < 3)
        return;

    // Remove strictly collinear intermediate vertices around the closed ring.
    bool changed = true;
    while (changed && ring.size() >= 3)
        {
        changed = false;
        bvector<DPoint3d> next;
        next.reserve(ring.size());
        size_t const n = ring.size();
        for (size_t i = 0; i < n; ++i)
            {
            DPoint3dCR a = next.empty() ? ring[(i + n - 1) % n] : next.back();
            DPoint3dCR b = ring[i];
            DPoint3dCR c = ring[(i + 1) % n];
            double const ux = b.x - a.x, uy = b.y - a.y;
            double const vx = c.x - b.x, vy = c.y - b.y;
            double const lenU = std::hypot(ux, uy);
            double const lenV = std::hypot(vx, vy);
            if (lenU <= Tolerance::Distance || lenV <= Tolerance::Distance)
                {
                changed = true;
                continue;
                }
            double const dot = ux * vx + uy * vy;
            double const cross = ux * vy - uy * vx;
            double const span = std::hypot(c.x - a.x, c.y - a.y);
            double const perpDist = (span > Tolerance::Distance) ? std::fabs((b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x)) / span : 0.0;
            if (dot > 0.0 && std::fabs(cross) <= 1.0e-10 * lenU * lenV && perpDist <= 1.0e-10)
                {
                changed = true;
                continue;
                }
            next.push_back(b);
            }
        ring = std::move(next);
        }
    if (ring.size() >= 3)
        outOpen = std::move(ring);
    }

static void CollectOrientedPolygonRings2d(CurveVectorCR region, bvector<OrientedRing2d>& outRings)
    {
    auto const btype = region.GetBoundaryType();
    if (btype == CurveVector::BOUNDARY_TYPE_Outer || btype == CurveVector::BOUNDARY_TYPE_Inner)
        {
        bvector<bvector<DPoint3d>> loops;
        if (!region.CollectLinearGeometry(loops))
            return;
        bool const isHole = (btype == CurveVector::BOUNDARY_TYPE_Inner);
        for (auto const& raw : loops)
            {
            OrientedRing2d r;
            SimplifyCollinearRing2d(raw, r.m_pts);
            if (r.m_pts.size() < 3)
                continue;
            double area = ComputeSignedRingAreaXY(r.m_pts);
            if (!std::isfinite(area) || std::fabs(area) <= Tolerance::ProjectedArea)
                continue;
            if ((isHole && area > 0.0) || (!isHole && area < 0.0))
                {
                std::reverse(r.m_pts.begin(), r.m_pts.end());
                area = -area;
                }
            r.m_signedArea = area;
            r.m_isHole = isHole;
            for (DPoint3dCR p : r.m_pts)
                r.m_range.Extend(p.x, p.y);
            outRings.push_back(std::move(r));
            }
        return;
        }
    for (ICurvePrimitivePtr const& child : region)
        {
        auto childCv = child.IsValid() ? child->GetChildCurveVectorCP() : nullptr;
        if (childCv != nullptr)
            CollectOrientedPolygonRings2d(*childCv, outRings);
        }
    }

static bool IsConvexCcwRing2d(bvector<DPoint3d> const& pts)
    {
    size_t const n = pts.size();
    if (n < 3)
        return false;
    for (size_t i = 0; i < n; ++i)
        {
        DPoint3dCR a = pts[(i + n - 1) % n];
        DPoint3dCR b = pts[i];
        DPoint3dCR c = pts[(i + 1) % n];
        double const ux = b.x - a.x, uy = b.y - a.y;
        double const vx = c.x - b.x, vy = c.y - b.y;
        double const cross = ux * vy - uy * vx;
        if (cross < -1.0e-12 * std::hypot(ux, uy) * std::hypot(vx, vy))
            return false;
        }
    return true;
    }

static CurveVectorPtr BuildConvexPositiveBufferXY(bvector<DPoint3d> const& ccwPts, double absDist, size_t circleSegs)
    {
    size_t const n = ccwPts.size();
    if (n < 3)
        return nullptr;

    double const maxArcStep = msGeomConst_2pi / static_cast<double>(circleSegs);
    bvector<DPoint3d> out;
    out.reserve(n + circleSegs + 4);

    // Precompute outward unit normals n_i = (dy/L, -dx/L) for each edge i -> (i+1)%n.
    bvector<DVec2d> normals(n);
    for (size_t i = 0; i < n; ++i)
        {
        DPoint3dCR a = ccwPts[i];
        DPoint3dCR b = ccwPts[(i + 1) % n];
        double const dx = b.x - a.x, dy = b.y - a.y;
        double const len = std::hypot(dx, dy);
        if (len <= Tolerance::Distance)
            return nullptr;
        normals[i] = DVec2d::From(dy / len, -dx / len);
        }

    for (size_t i = 0; i < n; ++i)
        {
        DVec2d const& nPrev = normals[(i + n - 1) % n];
        DVec2d const& nCurr = normals[i];
        double const cross = nPrev.x * nCurr.y - nPrev.y * nCurr.x;
        double const dot = nPrev.x * nCurr.x + nPrev.y * nCurr.y;
        double theta = std::atan2(cross, dot);
        if (theta < 0.0)
            theta = 0.0;

        double const startAngle = std::atan2(nPrev.y, nPrev.x);
        size_t const steps = (theta > 1.0e-9)
            ? std::max<size_t>(1u, static_cast<size_t>(std::ceil(theta / maxArcStep)))
            : 0u;
        DPoint3dCR center = ccwPts[i];
        for (size_t s = 0; s <= steps; ++s)
            {
            double const ang = startAngle + (steps > 0 ? theta * (static_cast<double>(s) / static_cast<double>(steps)) : 0.0);
            DPoint3d const p = DPoint3d::FromXYZ(center.x + absDist * std::cos(ang), center.y + absDist * std::sin(ang), 0.0);
            if (out.empty() || DistXY(out.back(), p) > Tolerance::Distance)
                out.push_back(p);
            }
        }
    while (out.size() > 1 && DistXY(out.front(), out.back()) <= Tolerance::Distance)
        out.pop_back();
    if (out.size() < 3)
        return nullptr;
    out.push_back(out.front());
    return CurveVector::CreateLinear(out, CurveVector::BOUNDARY_TYPE_Outer);
    }

static bool RunVuPlanarWindingUnion(
    std::function<bool(std::function<void(DPoint3dCR, DPoint3dCR)> const&)> const& feedEdges,
    double absTol,
    bvector<bvector<DPoint3d>>& outOuterRings,
    bvector<bvector<DPoint3d>>& outInnerRings,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    outOuterRings.clear();
    outInnerRings.clear();

    if (!CheckInterrupt(isInterrupted, err))
        return false;

    BufferVuSetGuard graphGuard(vu_newVuSet(0));
    VuSetP graph = graphGuard.m_graph;
    if (graph == nullptr)
        {
        err = "ST_Buffer failed to allocate planar union graph.";
        return false;
        }
    vu_setTol(graph, absTol, 1.0e-12);

    static constexpr VuMask kSingleExteriorMask = VU_RULE_EDGE;
    static constexpr VuMask kLeftMask = VU_BOUNDARY_EDGE;
    static constexpr VuMask kRightMask = VU_BOUNDARY_EDGE | kSingleExteriorMask;

    size_t addedEdges = 0;

    std::function<void(DPoint3dCR, DPoint3dCR)> addEdge = [&](DPoint3dCR p0, DPoint3dCR p1)
        {
        if (vu_addEdgeXYTol(graph, p0, p1, absTol, kLeftMask, kRightMask) != nullptr)
            ++addedEdges;
        };

    if (!feedEdges(addEdge))
        return false;

    if (addedEdges == 0 || vu_emptyGraph(graph))
        return true;

    if (!CheckInterrupt(isInterrupted, err))
        return false;

    vu_mergeOrUnionLoops(graph, VUUNION_UNION);
    if (!CheckInterrupt(isInterrupted, err))
        return false;
    vu_regularizeGraph(graph);
    if (!CheckInterrupt(isInterrupted, err))
        return false;
    vu_windingFloodFromNegativeAreaFaces(graph, kSingleExteriorMask, VU_EXTERIOR_EDGE, 1);
    vu_freeEdgesByMaskCount(graph, VU_EXTERIOR_EDGE, true, false, true);

    if (vu_emptyGraph(graph))
        return true;

    VuMask const visitMask = vu_grabMask(graph);
    vu_clearMaskInSet(graph, visitMask);
    VU_SET_LOOP(faceSeed, graph)
        {
        if (vu_getMask(faceSeed, visitMask))
            continue;
        vu_setMaskAroundFace(faceSeed, visitMask);
        if (vu_faceLoopSize(faceSeed) < 3 || !vu_getMask(faceSeed, VU_EXTERIOR_EDGE))
            continue;
        double const faceArea = vu_area(faceSeed);
        if (!std::isfinite(faceArea) || std::fabs(faceArea) <= Tolerance::ProjectedArea)
            continue;

        bvector<DPoint3d> ring;
        DRange3d faceRange = DRange3d::NullRange();
        VU_REVERSE_FACE_LOOP(node, faceSeed)
            {
            DPoint3d xyz;
            vu_getDPoint3d(&xyz, node);
            xyz.z = 0.0;
            faceRange.Extend(xyz);
            ring.push_back(xyz);
            }
        END_VU_REVERSE_FACE_LOOP(node, faceSeed)
        if (ring.size() < 3)
            continue;
        double const faceAreaTol = std::max(Tolerance::ProjectedArea, DPoint3dOps::AreaToleranceXY(faceRange, absTol));
        if (std::fabs(faceArea) <= faceAreaTol)
            continue;
        ring.push_back(ring.front());
        if (faceArea < 0.0)
            outOuterRings.push_back(std::move(ring));
        else
            outInnerRings.push_back(std::move(ring));
        }
    END_VU_SET_LOOP(faceSeed, graph)
    vu_returnMask(graph, visitMask);
    return true;
    }

static DPoint3d FindInteriorPointOfRingXY(bvector<DPoint3d> const& closedRing, CurveVectorCR ringCv)
    {
    size_t const n = (closedRing.size() > 1 && DistXY(closedRing.front(), closedRing.back()) <= Tolerance::Distance)
        ? closedRing.size() - 1
        : closedRing.size();
    if (n < 3)
        return closedRing.empty() ? DPoint3d::FromZero() : closedRing[0];

    // Minimum-X (tie-broken by minimum-Y) vertex of any simple polygon is strictly convex.
    size_t minIdx = 0;
    for (size_t i = 1; i < n; ++i)
        {
        if (closedRing[i].x < closedRing[minIdx].x ||
            (closedRing[i].x == closedRing[minIdx].x && closedRing[i].y < closedRing[minIdx].y))
            minIdx = i;
        }

    // Try strictly interior points along the inward bisector of the convex vertex, then ear centroids.
    auto tryConvexVertex = [&](size_t idx, DPoint3dR outPt) -> bool
        {
        DPoint3dCR prev = closedRing[(idx + n - 1) % n];
        DPoint3dCR curr = closedRing[idx];
        DPoint3dCR next = closedRing[(idx + 1) % n];
        DVec2d u0 = DVec2d::From(prev.x - curr.x, prev.y - curr.y);
        DVec2d u1 = DVec2d::From(next.x - curr.x, next.y - curr.y);
        double const l0 = u0.Magnitude();
        double const l1 = u1.Magnitude();
        if (l0 <= Tolerance::Distance || l1 <= Tolerance::Distance)
            return false;
        u0.Scale(1.0 / l0);
        u1.Scale(1.0 / l1);
        DVec2d bis = DVec2d::From(u0.x + u1.x, u0.y + u1.y);
        double const lb = bis.Magnitude();
        if (lb <= 1.0e-12)
            return false;
        bis.Scale(1.0 / lb);
        double const baseStep = 0.25 * std::min(l0, l1);
        for (double frac : {0.5, 0.1, 0.01, 1.0e-4, 1.0e-6})
            {
            DPoint3d const cand = DPoint3d::FromXYZ(curr.x + bis.x * baseStep * frac, curr.y + bis.y * baseStep * frac, 0.0);
            if (ringCv.PointInOnOutXY(cand) == CurveVector::INOUT_In)
                {
                outPt = cand;
                return true;
                }
            }
        return false;
        };

    DPoint3d probe = closedRing[minIdx];
    if (tryConvexVertex(minIdx, probe))
        return probe;
    for (size_t i = 0; i < n; ++i)
        {
        if (i != minIdx && tryConvexVertex(i, probe))
            return probe;
        }
    return closedRing[0];
    }

static CurveVectorPtr AssembleRingsToCurveVector2d(
    bvector<bvector<DPoint3d>>& outerRings,
    bvector<bvector<DPoint3d>>& innerRings)
    {
    if (outerRings.empty())
        return nullptr;

    if (outerRings.size() == 1 && innerRings.empty())
        return CurveVector::CreateLinear(outerRings[0], CurveVector::BOUNDARY_TYPE_Outer);

    struct OuterInfo
        {
        CurveVectorPtr m_cv;
        DRange2d m_range = DRange2d::NullRange();
        double m_area = 0.0;
        bvector<CurveVectorPtr> m_holes;
        };

    bvector<OuterInfo> outers;
    outers.reserve(outerRings.size());
    for (auto const& ring : outerRings)
        {
        CurveVectorPtr cv = CurveVector::CreateLinear(ring, CurveVector::BOUNDARY_TYPE_Outer);
        if (!cv.IsValid())
            continue;
        OuterInfo info;
        info.m_cv = cv;
        info.m_area = std::fabs(ComputeSignedRingAreaXY(ring));
        for (DPoint3dCR p : ring)
            info.m_range.Extend(p.x, p.y);
        outers.push_back(std::move(info));
        }
    if (outers.empty())
        return nullptr;

    for (auto const& holeRing : innerRings)
        {
        CurveVectorPtr holeCv = CurveVector::CreateLinear(holeRing, CurveVector::BOUNDARY_TYPE_Inner);
        if (!holeCv.IsValid())
            continue;
        DPoint3d const probe = FindInteriorPointOfRingXY(holeRing, *holeCv);
        size_t bestOuter = SIZE_MAX;
        double bestArea = std::numeric_limits<double>::infinity();
        for (size_t j = 0; j < outers.size(); ++j)
            {
            if (probe.x < outers[j].m_range.low.x - Tolerance::Distance || probe.x > outers[j].m_range.high.x + Tolerance::Distance ||
                probe.y < outers[j].m_range.low.y - Tolerance::Distance || probe.y > outers[j].m_range.high.y + Tolerance::Distance)
                continue;
            if (outers[j].m_area >= bestArea)
                continue;
            auto const io = outers[j].m_cv->PointInOnOutXY(probe);
            if (io == CurveVector::INOUT_In)
                {
                bestOuter = j;
                bestArea = outers[j].m_area;
                }
            }
        if (bestOuter != SIZE_MAX)
            outers[bestOuter].m_holes.push_back(std::move(holeCv));
        }

    bvector<CurveVectorPtr> components;
    components.reserve(outers.size());
    for (auto& o : outers)
        {
        if (o.m_holes.empty())
            {
            components.push_back(std::move(o.m_cv));
            }
        else
            {
            CurveVectorPtr parity = CurveVector::Create(CurveVector::BOUNDARY_TYPE_ParityRegion);
            parity->push_back(ICurvePrimitive::CreateChildCurveVector(o.m_cv));
            for (auto& h : o.m_holes)
                parity->push_back(ICurvePrimitive::CreateChildCurveVector(h));
            components.push_back(std::move(parity));
            }
        }

    if (components.size() == 1)
        return components[0];

    CurveVectorPtr result = CurveVector::Create(CurveVector::BOUNDARY_TYPE_UnionRegion);
    for (auto& c : components)
        result->push_back(ICurvePrimitive::CreateChildCurveVector(c));
    return result;
    }

namespace {

static bool VuBooleanRegions2d(
    CurveVectorCR regionA,
    CurveVectorCR regionB,
    VuBoolOp op,
    CurveVectorPtr& outRegion,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    outRegion = nullptr;
    if (!CheckInterrupt(isInterrupted, err))
        return false;

    bvector<OrientedRing2d> ringsA, ringsB;
    CollectOrientedPolygonRings2d(regionA, ringsA);
    CollectOrientedPolygonRings2d(regionB, ringsB);
    if (ringsA.empty())
        {
        if (op == VuBoolOp::Union && !ringsB.empty())
            outRegion = regionB.Clone();
        return true;
        }
    if (ringsB.empty())
        {
        if (op != VuBoolOp::Intersection)
            outRegion = regionA.Clone();
        return true;
        }

    DRange3d range = DRange3d::NullRange();
    auto extendRange = [&](bvector<OrientedRing2d> const& rings)
        {
        for (OrientedRing2d const& r : rings)
            {
            range.Extend(r.m_range.low.x, r.m_range.low.y, 0.0);
            range.Extend(r.m_range.high.x, r.m_range.high.y, 0.0);
            }
        };
    extendRange(ringsA);
    extendRange(ringsB);

    double const maxCoord = std::max(
        std::max(std::fabs(range.low.x), std::fabs(range.high.x)),
        std::max(std::fabs(range.low.y), std::fabs(range.high.y)));
    double const absTol = std::max(1.0e-9, 1.0e-13 * maxCoord);

    BufferVuSetGuard graphGuard(vu_newVuSet(0));
    VuSetP graph = graphGuard.m_graph;
    if (graph == nullptr)
        {
        err = "Failed to allocate planar boolean graph.";
        return false;
        }
    vu_setTol(graph, absTol, 1.0e-12);

    static constexpr VuMask kExteriorA = VU_RULE_EDGE;
    static constexpr VuMask kExteriorB = VU_GRID_EDGE;

    size_t addedEdges = 0;
    auto emitRings = [&](bvector<OrientedRing2d> const& rings, VuMask exteriorMask)
        {
        VuMask const leftMask = VU_BOUNDARY_EDGE;
        VuMask const rightMask = VU_BOUNDARY_EDGE | exteriorMask;
        for (OrientedRing2d const& r : rings)
            {
            size_t const n = r.m_pts.size();
            for (size_t i = 0; i < n; ++i)
                {
                if (vu_addEdgeXYTol(graph, r.m_pts[i], r.m_pts[(i + 1) % n], absTol, leftMask, rightMask) != nullptr)
                    ++addedEdges;
                }
            }
        };

    emitRings(ringsA, kExteriorA);
    emitRings(ringsB, kExteriorB);
    if (addedEdges == 0 || vu_emptyGraph(graph))
        return true;

    if (!CheckInterrupt(isInterrupted, err))
        return false;
    vu_mergeOrUnionLoops(graph, VUUNION_UNION);
    if (!CheckInterrupt(isInterrupted, err))
        return false;
    vu_regularizeGraph(graph);
    if (!CheckInterrupt(isInterrupted, err))
        return false;

    VuMask const outMaskA = vu_grabMask(graph);
    VuMask const outMaskB = vu_grabMask(graph);
    vu_windingFloodFromNegativeAreaFaces(graph, kExteriorA, outMaskA, 1);
    vu_windingFloodFromNegativeAreaFaces(graph, kExteriorB, outMaskB, 1);

    VU_SET_LOOP(node, graph)
        {
        bool const outA = (vu_getMask(node, outMaskA) != 0);
        bool const outB = (vu_getMask(node, outMaskB) != 0);
        bool isOut = false;
        switch (op)
            {
            case VuBoolOp::Union:        isOut = outA && outB; break;
            case VuBoolOp::Intersection: isOut = outA || outB; break;
            case VuBoolOp::Difference:   isOut = outA || !outB; break;
            }
        if (isOut)
            vu_setMask(node, VU_EXTERIOR_EDGE);
        else
            vu_clrMask(node, VU_EXTERIOR_EDGE);
        }
    END_VU_SET_LOOP(node, graph)

    vu_returnMask(graph, outMaskB);
    vu_returnMask(graph, outMaskA);
    vu_freeEdgesByMaskCount(graph, VU_EXTERIOR_EDGE, true, false, true);

    if (vu_emptyGraph(graph))
        return true;

    bvector<bvector<DPoint3d>> outerRings, innerRings;
    VuMask const visitMask = vu_grabMask(graph);
    vu_clearMaskInSet(graph, visitMask);
    VU_SET_LOOP(faceSeed, graph)
        {
        if (vu_getMask(faceSeed, visitMask))
            continue;
        vu_setMaskAroundFace(faceSeed, visitMask);
        if (vu_faceLoopSize(faceSeed) < 3 || !vu_getMask(faceSeed, VU_EXTERIOR_EDGE))
            continue;
        double const faceArea = vu_area(faceSeed);
        if (!std::isfinite(faceArea) || std::fabs(faceArea) <= Tolerance::ProjectedArea)
            continue;

        bvector<DPoint3d> ring;
        DRange3d faceRange = DRange3d::NullRange();
        VU_REVERSE_FACE_LOOP(node, faceSeed)
            {
            DPoint3d xyz;
            vu_getDPoint3d(&xyz, node);
            xyz.z = 0.0;
            faceRange.Extend(xyz);
            ring.push_back(xyz);
            }
        END_VU_REVERSE_FACE_LOOP(node, faceSeed)
        if (ring.size() < 3)
            continue;
        double const faceAreaTol = std::max(Tolerance::ProjectedArea, DPoint3dOps::AreaToleranceXY(faceRange, absTol));
        if (std::fabs(faceArea) <= faceAreaTol)
            continue;
        ring.push_back(ring.front());
        if (faceArea < 0.0)
            outerRings.push_back(std::move(ring));
        else
            innerRings.push_back(std::move(ring));
        }
    END_VU_SET_LOOP(faceSeed, graph)
    vu_returnMask(graph, visitMask);

    outRegion = AssembleRingsToCurveVector2d(outerRings, innerRings);
    return true;
    }

static bool VuUnionPolygonList2d(
    bvector<CurveVectorPtr> const& polys,
    CurveVectorPtr& outUnion,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    outUnion = nullptr;
    if (polys.empty())
        return true;
    if (polys.size() == 1)
        {
        outUnion = polys[0]->Clone();
        return true;
        }

    bvector<OrientedRing2d> allRings;
    bool anyHoles = false;
    DRange3d range = DRange3d::NullRange();
    for (CurveVectorPtr const& p : polys)
        {
        if (!p.IsValid())
            continue;
        size_t const start = allRings.size();
        CollectOrientedPolygonRings2d(*p, allRings);
        for (size_t i = start; i < allRings.size(); ++i)
            {
            if (allRings[i].m_isHole)
                anyHoles = true;
            range.Extend(allRings[i].m_range.low.x, allRings[i].m_range.low.y, 0.0);
            range.Extend(allRings[i].m_range.high.x, allRings[i].m_range.high.y, 0.0);
            }
        }
    if (allRings.empty())
        return true;

    // When no polygon has holes, a single-pass VuSet winding union is exact and O(N log N).
    if (!anyHoles)
        {
        double const maxCoord = std::max(
            std::max(std::fabs(range.low.x), std::fabs(range.high.x)),
            std::max(std::fabs(range.low.y), std::fabs(range.high.y)));
        double const absTol = std::max(1.0e-9, 1.0e-13 * maxCoord);
        bvector<bvector<DPoint3d>> outerRings, innerRings;
        auto feed = [&](std::function<void(DPoint3dCR, DPoint3dCR)> const& addEdge) -> bool
            {
            for (OrientedRing2d const& r : allRings)
                {
                if (!CheckInterrupt(isInterrupted, err))
                    return false;
                size_t const n = r.m_pts.size();
                for (size_t i = 0; i < n; ++i)
                    addEdge(r.m_pts[i], r.m_pts[(i + 1) % n]);
                }
            return true;
            };
        if (!RunVuPlanarWindingUnion(feed, absTol, outerRings, innerRings, isInterrupted, err))
            return false;
        outUnion = AssembleRingsToCurveVector2d(outerRings, innerRings);
        return true;
        }

    // With holes, reduce pairwise in a balanced tree using 2-mask VuBooleanRegions2d
    // so holes covered by another polygon with a coincident outer boundary are filled accurately.
    bvector<CurveVectorPtr> current;
    current.reserve(polys.size());
    for (CurveVectorPtr const& p : polys)
        {
        if (p.IsValid())
            current.push_back(p);
        }
    while (current.size() > 1)
        {
        bvector<CurveVectorPtr> next;
        next.reserve((current.size() + 1) / 2);
        for (size_t i = 0; i < current.size(); i += 2)
            {
            if (i + 1 == current.size())
                {
                next.push_back(current[i]);
                continue;
                }
            CurveVectorPtr merged;
            if (!VuBooleanRegions2d(*current[i], *current[i + 1], VuBoolOp::Union, merged, isInterrupted, err))
                return false;
            if (merged.IsValid())
                next.push_back(std::move(merged));
            }
        current = std::move(next);
        }
    if (!current.empty())
        outUnion = current[0]->Clone();
    return true;
    }

} // anonymous namespace

static void EmitClosedLoopToVu(
    bvector<DPoint3d> const& openRing,
    bool reverseOrientation,
    std::function<void(DPoint3dCR, DPoint3dCR)> const& addEdge)
    {
    size_t const n = openRing.size();
    if (n < 3)
        return;
    if (!reverseOrientation)
        {
        for (size_t i = 0; i < n; ++i)
            addEdge(openRing[i], openRing[(i + 1) % n]);
        }
    else
        {
        for (size_t i = 0; i < n; ++i)
            addEdge(openRing[(n - i) % n], openRing[n - 1 - i]);
        }
    }

static void EmitCircleToVu(
    DPoint3dCR center,
    double radius,
    size_t circleSegs,
    std::function<void(DPoint3dCR, DPoint3dCR)> const& addEdge)
    {
    double const dTheta = msGeomConst_2pi / static_cast<double>(circleSegs);
    DPoint3d prev = DPoint3d::FromXYZ(center.x + radius, center.y, 0.0);
    DPoint3d const first = prev;
    for (size_t i = 1; i < circleSegs; ++i)
        {
        double const theta = static_cast<double>(i) * dTheta;
        DPoint3d const curr = DPoint3d::FromXYZ(center.x + radius * std::cos(theta), center.y + radius * std::sin(theta), 0.0);
        addEdge(prev, curr);
        prev = curr;
        }
    addEdge(prev, first);
    }

static void EmitCcwSectorToVu(
    DPoint3dCR center,
    double startAngle,
    double sweepPositive,
    double radius,
    size_t circleSegs,
    std::function<void(DPoint3dCR, DPoint3dCR)> const& addEdge)
    {
    if (sweepPositive <= 1.0e-9)
        return;
    double const maxArcStep = msGeomConst_2pi / static_cast<double>(circleSegs);
    size_t const steps = std::max<size_t>(1u, static_cast<size_t>(std::ceil(sweepPositive / maxArcStep)));
    DPoint3d prev = DPoint3d::FromXYZ(center.x + radius * std::cos(startAngle), center.y + radius * std::sin(startAngle), 0.0);
    addEdge(center, prev);
    for (size_t s = 1; s <= steps; ++s)
        {
        double const ang = startAngle + sweepPositive * (static_cast<double>(s) / static_cast<double>(steps));
        DPoint3d const curr = DPoint3d::FromXYZ(center.x + radius * std::cos(ang), center.y + radius * std::sin(ang), 0.0);
        addEdge(prev, curr);
        prev = curr;
        }
    addEdge(prev, center);
    }

static void EmitQuadCcwToVu(
    DPoint3dCR p0, DPoint3dCR p1, DPoint3dCR p2, DPoint3dCR p3,
    std::function<void(DPoint3dCR, DPoint3dCR)> const& addEdge)
    {
    addEdge(p0, p1);
    addEdge(p1, p2);
    addEdge(p2, p3);
    addEdge(p3, p0);
    }

static void EmitRingOffsetPrimitivesToVu(
    bvector<DPoint3d> const& ringPts,
    double absDist,
    bool outwardFromMaterial,
    size_t circleSegs,
    std::function<void(DPoint3dCR, DPoint3dCR)> const& addEdge)
    {
    size_t const n = ringPts.size();
    if (n < 3)
        return;

    bvector<DVec2d> tangents(n);
    bvector<DVec2d> normals(n); // Outward from material = right of directed edge = (uy, -ux); inward = (-uy, ux).
    double const sideSign = outwardFromMaterial ? 1.0 : -1.0;
    for (size_t i = 0; i < n; ++i)
        {
        DPoint3dCR a = ringPts[i];
        DPoint3dCR b = ringPts[(i + 1) % n];
        double const dx = b.x - a.x, dy = b.y - a.y;
        double const len = std::hypot(dx, dy);
        if (len <= Tolerance::Distance)
            {
            tangents[i] = DVec2d::From(0.0, 0.0);
            normals[i] = DVec2d::From(0.0, 0.0);
            continue;
            }
        double const ux = dx / len, uy = dy / len;
        tangents[i] = DVec2d::From(ux, uy);
        normals[i] = DVec2d::From(sideSign * uy, -sideSign * ux);

        DPoint3d const aOff = DPoint3d::FromXYZ(a.x + normals[i].x * absDist, a.y + normals[i].y * absDist, 0.0);
        DPoint3d const bOff = DPoint3d::FromXYZ(b.x + normals[i].x * absDist, b.y + normals[i].y * absDist, 0.0);
        if (outwardFromMaterial)
            EmitQuadCcwToVu(a, aOff, bOff, b, addEdge);
        else
            EmitQuadCcwToVu(a, b, bOff, aOff, addEdge);
        }

    for (size_t i = 0; i < n; ++i)
        {
        size_t const iPrev = (i + n - 1) % n;
        if (tangents[iPrev].MagnitudeSquared() == 0.0 || tangents[i].MagnitudeSquared() == 0.0)
            continue;
        double const cross = tangents[iPrev].x * tangents[i].y - tangents[iPrev].y * tangents[i].x;
        double const dot = tangents[iPrev].x * tangents[i].x + tangents[iPrev].y * tangents[i].y;
        double const theta = std::atan2(cross, dot);
        if (outwardFromMaterial)
            {
            // Convex outward corner (theta > 0): sweep CCW from nPrev to nCurr.
            if (theta > 1.0e-9)
                EmitCcwSectorToVu(ringPts[i], std::atan2(normals[iPrev].y, normals[iPrev].x), theta, absDist, circleSegs, addEdge);
            }
        else
            {
            // Concave inward corner (theta < 0): sweep CCW from mCurr to mPrev by -theta.
            if (theta < -1.0e-9)
                EmitCcwSectorToVu(ringPts[i], std::atan2(normals[i].y, normals[i].x), -theta, absDist, circleSegs, addEdge);
            }
        }
    }

bool OgcBuffer2d(
    PreparedGeometry const& a,
    double distance,
    double chordToleranceOrZero,
    GeometryQueryValue& outValue,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    if (!std::isfinite(distance))
        {
        err = "ST_Buffer requires a finite buffer distance.";
        return false;
        }
    if (chordToleranceOrZero != 0.0 && !IsFinitePositive(chordToleranceOrZero))
        {
        err = "ST_Buffer chordTolerance must be finite and positive.";
        return false;
        }

    bvector<OgcAtom> const* pAtoms = nullptr;
    if (!GetOgcAtoms(a, "ST_Buffer", pAtoms, isInterrupted, err))
        return false;

    auto setEmptyPolygon = [&](double approxTol)
        {
        outValue = GeometryQueryValue();
        outValue.m_frame = a.m_value.m_frame;
        outValue.m_coordDim = 2;
        outValue.m_sourceKind = SourceKind::Ogc;
        outValue.m_ogcRootType = OgcType::Polygon;
        outValue.m_approximationTolerance = approxTol;
        outValue.RecomputeFlagsAndBBox();
        return true;
        };

    if (pAtoms->empty())
        return setEmptyPolygon(chordToleranceOrZero);

    bvector<OgcAtom> atoms = *pAtoms;
    double centerX = 0.0, centerY = 0.0;
    ComputeLocalOriginXY(atoms, nullptr, centerX, centerY);
    Transform const shift = Transform::From(-centerX, -centerY, 0.0);
    Transform const unshift = Transform::From(centerX, centerY, 0.0);
    ShiftAtomsXY(atoms, shift);

    if (std::fabs(distance) <= Tolerance::Distance)
        {
        CurveVectorPtr polyUnion;
        if (!UnionPolygonsXY(atoms, polyUnion, isInterrupted, err))
            return false;
        if (!polyUnion.IsValid() || polyUnion->empty())
            return setEmptyPolygon(0.0);
        return FinalizeOgc2dResult(a.m_value.m_frame, polyUnion, {}, {}, unshift, 0.0, "ST_Buffer", outValue, err);
        }

    double const absDist = std::fabs(distance);
    // Default ~32 segments per full circle (matches PostGIS quad_segs=8) when chordTolerance is omitted.
    double const effectiveTol = (chordToleranceOrZero > 0.0)
        ? chordToleranceOrZero
        : std::max(absDist * 0.005, Tolerance::Distance);

    double const ratio = std::min(1.0, effectiveTol / absDist);
    double const cosHalf = std::clamp(1.0 - ratio, -1.0, 1.0);
    double const halfAngle = std::acos(cosHalf);
    size_t circleSegs = (halfAngle > 1.0e-4)
        ? static_cast<size_t>(std::ceil(msGeomConst_pi / halfAngle))
        : 1024u;
    circleSegs = std::clamp<size_t>(circleSegs, 8u, 1024u);
    circleSegs = ((circleSegs + 3u) / 4u) * 4u; // Multiple of 4 for exact axis symmetry.

    double const originScale = std::max({std::fabs(centerX), std::fabs(centerY), absDist, 1.0});
    double const vuAbsTol = std::max(1.0e-10, 1.0e-14 * originScale);

    // Fast O(1) paths for single Point or single 1-segment LineString with positive buffer.
    if (distance > 0.0 && atoms.size() == 1)
        {
        if (atoms[0].m_kind == OgcAtomKind::Point)
            {
            CurveVectorPtr disk = BuildCirclePolygonXY(ToXY(atoms[0].m_point), absDist, circleSegs);
            return FinalizeOgc2dResult(a.m_value.m_frame, disk, {}, {}, unshift, effectiveTol, "ST_Buffer", outValue, err);
            }
        if (atoms[0].m_kind == OgcAtomKind::LineString)
            {
            bvector<DPoint3d> simplified;
            SimplifyCollinearPolyline2d(atoms[0].m_linePoints, simplified);
            if (simplified.size() == 1)
                {
                CurveVectorPtr disk = BuildCirclePolygonXY(simplified[0], absDist, circleSegs);
                return FinalizeOgc2dResult(a.m_value.m_frame, disk, {}, {}, unshift, effectiveTol, "ST_Buffer", outValue, err);
                }
            if (simplified.size() == 2)
                {
                CurveVectorPtr stad = BuildSegmentStadiumXY(simplified[0], simplified[1], absDist, circleSegs);
                return FinalizeOgc2dResult(a.m_value.m_frame, stad, {}, {}, unshift, effectiveTol, "ST_Buffer", outValue, err);
                }
            }
        }

    if (distance < 0.0)
        {
        // Negative buffer only applies to polygonal geometry: B(P, -d) = P \ B_inward(boundary(P), +d).
        bvector<OrientedRing2d> rawRings;
        for (OgcAtom const& atom : atoms)
            {
            if (atom.m_kind == OgcAtomKind::Polygon && atom.m_curveVectorXY.IsValid())
                CollectOrientedPolygonRings2d(*atom.m_curveVectorXY, rawRings);
            }
        if (rawRings.empty())
            return setEmptyPolygon(effectiveTol);

        // Normalize input polygons into clean non-overlapping outer + hole rings via VuSet.
        bvector<bvector<DPoint3d>> normOuters, normInners;
        if (!RunVuPlanarWindingUnion(
                [&](auto const& addEdge) -> bool
                    {
                    for (auto const& r : rawRings)
                        EmitClosedLoopToVu(r.m_pts, false, addEdge);
                    return true;
                    },
                vuAbsTol, normOuters, normInners, isInterrupted, err))
            return false;

        if (normOuters.empty())
            return setEmptyPolygon(effectiveTol);

        // Simplify normalized rings and fast-cull any outer ring strictly narrower than 2*|d|.
        bvector<OrientedRing2d> polyOuters, polyInners;
        for (auto const& r : normOuters)
            {
            OrientedRing2d info;
            SimplifyCollinearRing2d(r, info.m_pts);
            if (info.m_pts.size() < 3)
                continue;
            double area = ComputeSignedRingAreaXY(info.m_pts);
            if (area < 0.0)
                {
                std::reverse(info.m_pts.begin(), info.m_pts.end());
                area = -area;
                }
            if (area <= Tolerance::ProjectedArea)
                continue;
            for (DPoint3dCR p : info.m_pts)
                info.m_range.Extend(p.x, p.y);
            if (info.m_range.XLength() <= 2.0 * absDist + Tolerance::Distance ||
                info.m_range.YLength() <= 2.0 * absDist + Tolerance::Distance)
                continue;
            info.m_signedArea = area;
            polyOuters.push_back(std::move(info));
            }
        if (polyOuters.empty())
            return setEmptyPolygon(effectiveTol);

        for (auto const& r : normInners)
            {
            OrientedRing2d info;
            SimplifyCollinearRing2d(r, info.m_pts);
            if (info.m_pts.size() < 3)
                continue;
            double area = ComputeSignedRingAreaXY(info.m_pts);
            if (area > 0.0)
                {
                std::reverse(info.m_pts.begin(), info.m_pts.end());
                area = -area;
                }
            if (std::fabs(area) <= Tolerance::ProjectedArea)
                continue;
            for (DPoint3dCR p : info.m_pts)
                info.m_range.Extend(p.x, p.y);
            info.m_signedArea = area;
            info.m_isHole = true;
            polyInners.push_back(std::move(info));
            }

        size_t totalVerts = 0;
        for (auto const& r : polyOuters)
            totalVerts += r.m_pts.size();
        for (auto const& r : polyInners)
            totalVerts += r.m_pts.size();
        if (totalVerts > kMaxEntriesPerValue)
            {
            err = "ST_Buffer boundary segment count exceeds work budget.";
            return false;
            }

        // Pass 1: Union the inward boundary offset band via VuSet.
        bvector<bvector<DPoint3d>> bandOuters, bandInners;
        if (!RunVuPlanarWindingUnion(
                [&](auto const& addEdge) -> bool
                    {
                    for (auto const& r : polyOuters)
                        {
                        if (!CheckInterrupt(isInterrupted, err))
                            return false;
                        EmitRingOffsetPrimitivesToVu(r.m_pts, absDist, false, circleSegs, addEdge);
                        }
                    for (auto const& r : polyInners)
                        {
                        if (!CheckInterrupt(isInterrupted, err))
                            return false;
                        EmitRingOffsetPrimitivesToVu(r.m_pts, absDist, false, circleSegs, addEdge);
                        }
                    return true;
                    },
                vuAbsTol, bandOuters, bandInners, isInterrupted, err))
            return false;

        // Pass 2: Compute P \ band via exact VuSet winding difference (P with +1, band reversed with -1).
        bvector<bvector<DPoint3d>> erodedOuters, erodedInners;
        if (!RunVuPlanarWindingUnion(
                [&](auto const& addEdge) -> bool
                    {
                    for (auto const& r : polyOuters)
                        EmitClosedLoopToVu(r.m_pts, false, addEdge);
                    for (auto const& r : polyInners)
                        EmitClosedLoopToVu(r.m_pts, false, addEdge);
                    for (auto const& r : bandOuters)
                        {
                        bvector<DPoint3d> openR;
                        SimplifyCollinearRing2d(r, openR);
                        EmitClosedLoopToVu(openR, true, addEdge);
                        }
                    for (auto const& r : bandInners)
                        {
                        bvector<DPoint3d> openR;
                        SimplifyCollinearRing2d(r, openR);
                        EmitClosedLoopToVu(openR, true, addEdge);
                        }
                    return true;
                    },
                vuAbsTol, erodedOuters, erodedInners, isInterrupted, err))
            return false;

        CurveVectorPtr eroded = AssembleRingsToCurveVector2d(erodedOuters, erodedInners);
        if (!eroded.IsValid() || eroded->empty())
            return setEmptyPolygon(effectiveTol);

        DPoint3d c;
        double area = 0.0;
        if (!eroded->CentroidAreaXY(c, area) || !std::isfinite(area) || std::fabs(area) <= Tolerance::ProjectedArea)
            return setEmptyPolygon(effectiveTol);

        return FinalizeOgc2dResult(a.m_value.m_frame, eroded, {}, {}, unshift, effectiveTol, "ST_Buffer", outValue, err);
        }

    // Positive buffer (distance > 0):
    // Fast direct O(N) path for a single convex polygon whose holes (if any) are completely filled shut.
    if (atoms.size() == 1 && atoms[0].m_kind == OgcAtomKind::Polygon && atoms[0].m_curveVectorXY.IsValid())
        {
        bvector<OrientedRing2d> rings;
        CollectOrientedPolygonRings2d(*atoms[0].m_curveVectorXY, rings);
        size_t outerCount = 0;
        size_t outerIdx = 0;
        bool hasSurvivingHole = false;
        for (size_t i = 0; i < rings.size(); ++i)
            {
            if (!rings[i].m_isHole)
                {
                ++outerCount;
                outerIdx = i;
                }
            else if (rings[i].m_range.XLength() > 2.0 * absDist + Tolerance::Distance &&
                     rings[i].m_range.YLength() > 2.0 * absDist + Tolerance::Distance)
                {
                hasSurvivingHole = true;
                }
            }
        if (outerCount == 1 && !hasSurvivingHole && IsConvexCcwRing2d(rings[outerIdx].m_pts))
            {
            CurveVectorPtr direct = BuildConvexPositiveBufferXY(rings[outerIdx].m_pts, absDist, circleSegs);
            if (direct.IsValid() && !direct->empty())
                return FinalizeOgc2dResult(a.m_value.m_frame, direct, {}, {}, unshift, effectiveTol, "ST_Buffer", outValue, err);
            }
        }

    // General positive buffer: single-pass VuSet winding union of all non-overlapping offset primitives.
    size_t workUnits = 0;
    bvector<bvector<DPoint3d>> outOuters, outInners;
    if (!RunVuPlanarWindingUnion(
            [&](auto const& addEdge) -> bool
                {
                for (OgcAtom const& atom : atoms)
                    {
                    if (!CheckInterrupt(isInterrupted, err))
                        return false;
                    if (atom.m_kind == OgcAtomKind::Point)
                        {
                        if (++workUnits > kMaxEntriesPerValue)
                            {
                            err = "ST_Buffer geometry complexity exceeds work budget.";
                            return false;
                            }
                        EmitCircleToVu(ToXY(atom.m_point), absDist, circleSegs, addEdge);
                        }
                    else if (atom.m_kind == OgcAtomKind::LineString)
                        {
                        bvector<DPoint3d> pts;
                        SimplifyCollinearPolyline2d(atom.m_linePoints, pts);
                        if (pts.empty())
                            continue;
                        if (pts.size() == 1)
                            {
                            if (++workUnits > kMaxEntriesPerValue)
                                {
                                err = "ST_Buffer geometry complexity exceeds work budget.";
                                return false;
                                }
                            EmitCircleToVu(pts[0], absDist, circleSegs, addEdge);
                            continue;
                            }
                        size_t const segCount = pts.size() - 1;
                        workUnits += segCount;
                        if (workUnits > kMaxEntriesPerValue)
                            {
                            err = "ST_Buffer geometry complexity exceeds work budget.";
                            return false;
                            }
                        bvector<DVec2d> u(segCount), n(segCount);
                        for (size_t i = 0; i < segCount; ++i)
                            {
                            double const dx = pts[i + 1].x - pts[i].x;
                            double const dy = pts[i + 1].y - pts[i].y;
                            double const len = std::hypot(dx, dy);
                            u[i] = (len > Tolerance::Distance) ? DVec2d::From(dx / len, dy / len) : DVec2d::From(0.0, 0.0);
                            n[i] = DVec2d::From(u[i].y, -u[i].x); // right normal
                            if (len > Tolerance::Distance)
                                {
                                DPoint3d const p0R = DPoint3d::FromXYZ(pts[i].x + n[i].x * absDist, pts[i].y + n[i].y * absDist, 0.0);
                                DPoint3d const p1R = DPoint3d::FromXYZ(pts[i + 1].x + n[i].x * absDist, pts[i + 1].y + n[i].y * absDist, 0.0);
                                DPoint3d const p1L = DPoint3d::FromXYZ(pts[i + 1].x - n[i].x * absDist, pts[i + 1].y - n[i].y * absDist, 0.0);
                                DPoint3d const p0L = DPoint3d::FromXYZ(pts[i].x - n[i].x * absDist, pts[i].y - n[i].y * absDist, 0.0);
                                EmitQuadCcwToVu(p0R, p1R, p1L, p0L, addEdge);
                                }
                            }
                        // Start semicircle cap (from left normal -n[0] CCW by pi to right normal +n[0]).
                        if (u[0].MagnitudeSquared() > 0.0)
                            EmitCcwSectorToVu(pts[0], std::atan2(-n[0].y, -n[0].x), msGeomConst_pi, absDist, circleSegs, addEdge);
                        // End semicircle cap (from right normal +n[last] CCW by pi to left normal -n[last]).
                        if (u[segCount - 1].MagnitudeSquared() > 0.0)
                            EmitCcwSectorToVu(pts[segCount], std::atan2(n[segCount - 1].y, n[segCount - 1].x), msGeomConst_pi, absDist, circleSegs, addEdge);
                        // Exterior rounded joins at interior bend vertices.
                        for (size_t i = 1; i < segCount; ++i)
                            {
                            if (u[i - 1].MagnitudeSquared() == 0.0 || u[i].MagnitudeSquared() == 0.0)
                                continue;
                            double const cross = u[i - 1].x * u[i].y - u[i - 1].y * u[i].x;
                            double const dot = u[i - 1].x * u[i].x + u[i - 1].y * u[i].y;
                            double const theta = std::atan2(cross, dot);
                            if (std::fabs(theta) >= msGeomConst_pi - 1.0e-4)
                                EmitCircleToVu(pts[i], absDist, circleSegs, addEdge);
                            else if (theta > 1.0e-9)
                                EmitCcwSectorToVu(pts[i], std::atan2(n[i - 1].y, n[i - 1].x), theta, absDist, circleSegs, addEdge);
                            else if (theta < -1.0e-9)
                                EmitCcwSectorToVu(pts[i], std::atan2(-n[i].y, -n[i].x), -theta, absDist, circleSegs, addEdge);
                            }
                        }
                    else if (atom.m_kind == OgcAtomKind::Polygon && atom.m_curveVectorXY.IsValid())
                        {
                        bvector<OrientedRing2d> rings;
                        CollectOrientedPolygonRings2d(*atom.m_curveVectorXY, rings);
                        for (auto const& r : rings)
                            {
                            // Cull inner holes guaranteed completely filled shut by +absDist.
                            if (r.m_isHole &&
                                (r.m_range.XLength() <= 2.0 * absDist + Tolerance::Distance ||
                                 r.m_range.YLength() <= 2.0 * absDist + Tolerance::Distance))
                                continue;
                            workUnits += r.m_pts.size();
                            if (workUnits > kMaxEntriesPerValue)
                                {
                                err = "ST_Buffer geometry complexity exceeds work budget.";
                                return false;
                                }
                            EmitClosedLoopToVu(r.m_pts, false, addEdge);
                            EmitRingOffsetPrimitivesToVu(r.m_pts, absDist, true, circleSegs, addEdge);
                            }
                        }
                    }
                return true;
                },
            vuAbsTol, outOuters, outInners, isInterrupted, err))
        return false;

    CurveVectorPtr result = AssembleRingsToCurveVector2d(outOuters, outInners);
    if (!result.IsValid() || result->empty())
        return setEmptyPolygon(effectiveTol);

    return FinalizeOgc2dResult(a.m_value.m_frame, result, {}, {}, unshift, effectiveTol, "ST_Buffer", outValue, err);
    }

bool OgcTransform(
    PreparedGeometry const& a,
    BeSQLite::DbR db,
    std::optional<int32_t> targetSrid,
    bool targetSpatial3d,
    GeometryQueryValue& outValue,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    if (!targetSpatial3d && (!targetSrid.has_value() || *targetSrid <= 0))
        {
        err = "ST_Transform requires a positive target EPSG SRID or 'spatial3d'.";
        return false;
        }

    bvector<OgcAtom> const* pAtoms = nullptr;
    if (!GetOgcAtoms(a, "ST_Transform", pAtoms, isInterrupted, err))
        return false;

    GeometryFrame const& srcFrame = a.m_value.m_frame;
    bool const srcIsSpatial3d = (srcFrame.m_kind == FrameKind::Spatial3d && srcFrame.m_srid == 0);
    bool const srcHasSrid = (srcFrame.m_srid > 0);
    if (!srcIsSpatial3d && !srcHasSrid)
        {
        err = "ST_Transform requires an input geometry with a positive EPSG SRID or in the 'spatial3d' frame.";
        return false;
        }

    GeometryFrame dstFrame;
    if (targetSpatial3d)
        dstFrame = GeometryFrame{FrameKind::Spatial3d, 0, 0};
    else
        dstFrame = GeometryFrame{FrameKind::UnframedOgc, 0, *targetSrid};

    uint8_t const dim = (a.m_value.m_coordDim == 3) ? 3 : 2;

    // Resolve coordinate systems under mutex (CS-Map uses process-global error state).
    std::lock_guard<std::mutex> lock(s_geoCoordMutex);

    GeoCoordinates::BaseGCSPtr srcEpsg;
    GeoCoordinates::BaseGCSPtr dstEpsg;
    DgnGCSPtr projectGcs;

    if (srcIsSpatial3d || targetSpatial3d)
        {
        projectGcs = DgnGCS::FromDbReadOnly(db, err);
        if (!projectGcs.IsValid() || !projectGcs->IsValid())
            {
            if (err.empty())
                err = "ST_Transform: iModel does not define a valid Geographic Coordinate System (GCS).";
            return false;
            }
        }
    if (srcHasSrid)
        {
        srcEpsg = ResolveEpsgGcsLocked(srcFrame.m_srid, err);
        if (!srcEpsg.IsValid())
            return false;
        }
    if (!targetSpatial3d)
        {
        dstEpsg = ResolveEpsgGcsLocked(*targetSrid, err);
        if (!dstEpsg.IsValid())
            return false;
        }

    bool const isIdentity = (srcIsSpatial3d && targetSpatial3d)
        || (srcHasSrid && !targetSpatial3d && srcFrame.m_srid == *targetSrid);

    auto transformPt = [&](DPoint3dCR inPt, DPoint3dR outPt) -> bool
        {
        if (isIdentity)
            {
            outPt = inPt;
            if (dim == 2)
                outPt.z = 0.0;
            return true;
            }

        DPoint3d src = inPt;
        if (dim == 2)
            src.z = 0.0;
        ReprojectStatus st = REPROJECT_Success;

        if (srcIsSpatial3d && !targetSpatial3d)
            {
            st = projectGcs->BaseGCSCartesianFromUors(outPt, src, *dstEpsg);
            }
        else if (srcHasSrid && targetSpatial3d)
            {
            GeoPoint srcLL, dstLL;
            st = srcEpsg->LatLongFromCartesian(srcLL, src);
            if (!IsHardReprojectError(st))
                {
                ReprojectStatus st2 = srcEpsg->LatLongFromLatLong(dstLL, srcLL, *projectGcs);
                if (IsHardReprojectError(st2))
                    st = st2;
                else
                    {
                    ReprojectStatus st3 = projectGcs->UorsFromLatLong(outPt, dstLL);
                    if (IsHardReprojectError(st3))
                        st = st3;
                    }
                }
            }
        else
            {
            if (dim == 2)
                {
                DPoint2d in2 = DPoint2d::From(src.x, src.y);
                DPoint2d out2;
                st = srcEpsg->CartesianFromCartesian2D(out2, in2, *dstEpsg);
                outPt = DPoint3d::FromXYZ(out2.x, out2.y, 0.0);
                }
            else
                {
                st = srcEpsg->CartesianFromCartesian(outPt, src, *dstEpsg);
                }
            }

        if (IsHardReprojectError(st) || !std::isfinite(outPt.x) || !std::isfinite(outPt.y) || (dim == 3 && !std::isfinite(outPt.z)))
            {
            err.Sprintf("ST_Transform coordinate reprojection failed (status=%d).", static_cast<int>(st));
            return false;
            }
        if (dim == 2)
            outPt.z = 0.0;
        return true;
        };

    outValue = GeometryQueryValue();
    outValue.m_frame = dstFrame;
    outValue.m_coordDim = dim;
    outValue.m_sourceKind = SourceKind::Ogc;
    outValue.m_approximationTolerance = a.m_value.m_approximationTolerance;

    if (a.m_value.m_isEmpty || pAtoms->empty())
        {
        outValue.m_ogcRootType = a.m_value.m_ogcRootType;
        outValue.RecomputeFlagsAndBBox();
        return true;
        }

    for (OgcAtom const& atom : *pAtoms)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        if (atom.m_kind == OgcAtomKind::Point)
            {
            DPoint3d tp;
            if (!transformPt(atom.m_point, tp))
                return false;
            if (!AppendOgcPointEntry(tp, outValue.m_entries, err))
                return false;
            }
        else if (atom.m_kind == OgcAtomKind::LineString)
            {
            bvector<DPoint3d> pts;
            pts.reserve(atom.m_linePoints.size());
            for (DPoint3dCR p : atom.m_linePoints)
                {
                DPoint3d tp;
                if (!transformPt(p, tp))
                    return false;
                pts.push_back(tp);
                }
            if (!AppendOgcLineStringEntry(pts, outValue.m_entries, err))
                return false;
            }
        else if (atom.m_kind == OgcAtomKind::Polygon && atom.m_curveVector.IsValid())
            {
            // Transform each ring (outer + optional inner holes) preserving OGC polygon structure.
            auto transformLoop = [&](CurveVectorCR loop, CurveVector::BoundaryType bt) -> CurveVectorPtr
                {
                bvector<DPoint3d> srcPts;
                if (!TryExtractCurveVectorLinePoints(loop, srcPts) || srcPts.size() < 4)
                    return nullptr;
                bvector<DPoint3d> dstPts;
                dstPts.reserve(srcPts.size());
                for (DPoint3dCR p : srcPts)
                    {
                    DPoint3d tp;
                    if (!transformPt(p, tp))
                        return nullptr;
                    dstPts.push_back(tp);
                    }
                dstPts.back() = dstPts.front();
                return CurveVector::CreateLinear(dstPts, bt);
                };

            CurveVectorPtr newPoly;
            if (atom.m_curveVector->GetBoundaryType() == CurveVector::BOUNDARY_TYPE_ParityRegion)
                {
                newPoly = CurveVector::Create(CurveVector::BOUNDARY_TYPE_ParityRegion);
                for (size_t i = 0; i < atom.m_curveVector->size(); ++i)
                    {
                    ICurvePrimitivePtr const& cp = (*atom.m_curveVector)[i];
                    CurveVectorCP child = cp.IsValid() ? cp->GetChildCurveVectorCP() : nullptr;
                    if (child == nullptr)
                        continue;
                    auto const bt = (i == 0) ? CurveVector::BOUNDARY_TYPE_Outer : CurveVector::BOUNDARY_TYPE_Inner;
                    CurveVectorPtr tLoop = transformLoop(*child, bt);
                    if (!tLoop.IsValid())
                        return false;
                    newPoly->Add(tLoop);
                    }
                }
            else
                {
                newPoly = transformLoop(*atom.m_curveVector, CurveVector::BOUNDARY_TYPE_Outer);
                if (!newPoly.IsValid())
                    return false;
                }

            IGeometryPtr ig = IGeometry::Create(newPoly);
            GeometryEntry entry;
            entry.m_kind = EntryKind::Polygon;
            entry.m_ogcType = OgcType::Polygon;
            entry.m_liveGeom = ig;
            BentleyGeometryFlatBuffer::GeometryToBytes(*ig, entry.m_payload);
            DRange3d r;
            if (ig->TryGetRange(r) && !r.IsNull())
                {
                entry.m_subRange = r;
                entry.m_hasSubRange = true;
                }
            outValue.m_entries.push_back(std::move(entry));
            }
        }

    outValue.m_ogcRootType = (a.m_value.m_ogcRootType != OgcType::None)
        ? a.m_value.m_ogcRootType
        : InferOgcRootType(outValue.m_entries);
    outValue.RecomputeFlagsAndBBox();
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
    bvector<OgcAtom> const* atoms = nullptr;
    return GetOgcAtoms(geom, opName, atoms, isInterrupted, err);
    }

bool Ogc3DDistance(PreparedGeometry const& a, PreparedGeometry const& b, std::optional<double>& outDist, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    outDist.reset();
    if (!ValidateSameFrame(a.m_value.m_frame, b.m_value.m_frame, err))
        return false;
    if (!Validate3dDimensionCompatibility(a, b, "ST_3DDistance", err))
        return false;

    bvector<OgcAtom> const* pAtomsA = nullptr;
    bvector<OgcAtom> const* pAtomsB = nullptr;
    if (!GetOgcAtoms(a, "ST_3DDistance", pAtomsA, isInterrupted, err)
        || !GetOgcAtoms(b, "ST_3DDistance", pAtomsB, isInterrupted, err))
        return false;
    bvector<OgcAtom> const& atomsA = *pAtomsA;
    bvector<OgcAtom> const& atomsB = *pAtomsB;
    if (atomsA.empty() || atomsB.empty())
        return true;

    double best = DBL_MAX;
    ExactWorkBudget budget;
    for (OgcAtom const& ga : atomsA)
        {
        for (OgcAtom const& gb : atomsB)
            {
            if (!CheckInterrupt(isInterrupted, err))
                return false;
            if (BoxDistance3d(ga.m_box, gb.m_box) >= best)
                continue;
            if (!budget.ChargePair(ga, gb, "ST_3DDistance", err))
                return false;
            double d = 0.0;
            if (!AtomDistance3d(ga, gb, d, isInterrupted, err))
                return false;
            if (d <= Tolerance::Distance)
                {
                outDist = 0.0;
                return true;
                }
            if (d < best)
                best = d;
            }
        }
    outDist = (best <= Tolerance::Distance) ? 0.0 : best;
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

    if (a.m_value.m_hasBBox && b.m_value.m_hasBBox && BoxDistance3d(a.m_value.m_bbox, b.m_value.m_bbox) > maxDistance + Tolerance::Distance)
        return ValidateDisjointOgcInputs(a, b, "ST_3DDWithin", isInterrupted, err);

    bvector<OgcAtom> const* pAtomsA = nullptr;
    bvector<OgcAtom> const* pAtomsB = nullptr;
    if (!GetOgcAtoms(a, "ST_3DDWithin", pAtomsA, isInterrupted, err)
        || !GetOgcAtoms(b, "ST_3DDWithin", pAtomsB, isInterrupted, err))
        return false;
    bvector<OgcAtom> const& atomsA = *pAtomsA;
    bvector<OgcAtom> const& atomsB = *pAtomsB;
    if (atomsA.empty() || atomsB.empty())
        return true;

    ExactWorkBudget budget;
    for (OgcAtom const& ga : atomsA)
        {
        for (OgcAtom const& gb : atomsB)
            {
            if (!CheckInterrupt(isInterrupted, err))
                return false;
            if (BoxDistance3d(ga.m_box, gb.m_box) > maxDistance + Tolerance::Distance)
                continue;
            if (!budget.ChargePair(ga, gb, "ST_3DDWithin", err))
                return false;
            double d = 0.0;
            if (!AtomDistance3d(ga, gb, d, isInterrupted, err))
                return false;
            if (d <= maxDistance + Tolerance::Distance)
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
    bvector<OgcAtom> const* pAtoms = nullptr;
    if (!GetOgcAtoms(a, "ST_3DLength", pAtoms, isInterrupted, err))
        return false;
    bvector<OgcAtom> const& atoms = *pAtoms;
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

bool NativeIsOgc(PreparedGeometry const& input, bool& outIsOgc, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    outIsOgc = input.m_value.m_isEmpty || input.m_ogcAtomCache;
    if (outIsOgc || !input.m_value.m_isOgcCompatible)
        return true;

    // Confirm a positive header against the stored types. Placement cannot change
    // eligibility, so a part definition needs checking only once, not per occurrence.
    auto isOgcEntry = [](PreparedEntry const& entry)
        {
        EntryKind const kind = entry.m_source->m_kind;
        if (kind != EntryKind::CurveVector)
            return kind == EntryKind::Point || kind == EntryKind::MultiPoint
                || kind == EntryKind::LineString || kind == EntryKind::Polygon;
        auto g = entry.GetGeometry();
        CurveVectorPtr cv = g.IsValid() ? g->GetAsCurveVector() : nullptr;
        OgcType inferred = OgcType::None;
        return cv.IsValid() && InferLinearCurveVectorOgcType(*cv, inferred);
        };

    bvector<bool> checkedParts(input.m_parts.size(), false);
    for (auto const& entry : input.m_entries)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        if (entry.m_source->m_kind != EntryKind::PartInstance)
            {
            if (!isOgcEntry(entry))
                return true;
            continue;
            }
        auto const index = entry.m_source->m_partIndex;
        if (index >= input.m_parts.size())
            {
            err = "Invalid part index referenced by PartInstance.";
            return false;
            }
        if (checkedParts[index])
            continue;
        checkedParts[index] = true;
        for (auto const& child : input.m_parts[index].m_entries)
            {
            if (!CheckInterrupt(isInterrupted, err))
                return false;
            if (!isOgcEntry(child))
                return true;
            }
        }

    outIsOgc = true;
    return true;
    }

} // namespace GeometryQuery

END_BENTLEY_DGN_NAMESPACE
