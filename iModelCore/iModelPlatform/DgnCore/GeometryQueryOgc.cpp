/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include "DgnPlatformInternal.h"
#include "GeometryQueryOpsInternal.h"
#include <algorithm>
#include <limits>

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
            // Exact area difference B \ A must have zero area; note GeomLibs returns nullptr when B \ A is empty,
            // so we also verify Area(B \cap A) == Area(B) to distinguish true containment from RG boolean failure.
            CurveVectorPtr diff = CurveVector::AreaDifference(*gb.m_curveVectorXY, *unionPolyA);
            double diffArea = 0.0;
            if (diff.IsValid() && !diff->empty() && diff->CentroidAreaXY(centroid, diffArea) && std::fabs(diffArea) > areaTol)
                return true;
            if (absBArea > 0.0)
                {
                CurveVectorPtr inter = CurveVector::AreaIntersection(*gb.m_curveVectorXY, *unionPolyA);
                double interArea = 0.0;
                if (!inter.IsValid() || inter->empty() || !inter->CentroidAreaXY(centroid, interArea) || !std::isfinite(interArea))
                    {
                    err = "Failed to evaluate exact polygon boolean during ST_Contains.";
                    return false;
                    }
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
