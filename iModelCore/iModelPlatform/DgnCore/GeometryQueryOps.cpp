/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include "DgnPlatformInternal.h"
#include "GeometryQueryOps.h"
#include <Geom/capi/polygon3d_capi.h>
#include <Vu/VuApi.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <list>
#include <unordered_map>
#include <unordered_set>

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
    size_t              m_vertexCount = 1; // Work-budget weight for pairwise exact evaluation
    mutable PolyfaceHeaderPtr               m_triMesh;  // Lazily built exact triangulation (Polygon, 3D ops)
    mutable PolyfaceIndexedHeapRangeTreePtr m_triTree;
};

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
                if (m.m_kind == LinearOgcMember::Kind::Point)
                    {
                    OgcAtom atom;
                    atom.m_kind = OgcAtomKind::Point;
                    atom.m_point = m.m_point;
                    atom.m_box = DRange3d::From(m.m_point);
                    outAtoms.push_back(std::move(atom));
                    }
                else if (m.m_kind == LinearOgcMember::Kind::LineString)
                    {
                    if (m.m_linePoints.size() < 2)
                        continue;
                    OgcAtom atom;
                    atom.m_kind = OgcAtomKind::LineString;
                    atom.m_linePoints = std::move(m.m_linePoints);
                    atom.m_curveVector = CurveVector::CreateLinear(atom.m_linePoints, CurveVector::BOUNDARY_TYPE_Open);
                    atom.m_curveVector->GetRange(atom.m_box);
                    atom.m_curveVectorXY = atom.m_curveVector->Clone(flatten);
                    outAtoms.push_back(std::move(atom));
                    }
                else if (m.m_kind == LinearOgcMember::Kind::Polygon)
                    {
                    if (!m.m_polygonCv.IsValid())
                        continue;
                    OgcAtom atom;
                    atom.m_kind = OgcAtomKind::Polygon;
                    atom.m_curveVector = m.m_polygonCv;
                    atom.m_curveVector->GetRange(atom.m_box);
                    atom.m_curveVectorXY = atom.m_curveVector->Clone(flatten);
                    outAtoms.push_back(std::move(atom));
                    }
                if (outAtoms.size() > kMaxEntriesPerValue)
                    {
                    err = "Expanded OGC atom count exceeds work budget.";
                    return false;
                    }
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
    for (OgcAtom& atom : outAtoms)
        {
        if (atom.m_kind == OgcAtomKind::LineString)
            atom.m_vertexCount = atom.m_linePoints.size();
        else if (atom.m_kind == OgcAtomKind::Polygon)
            atom.m_vertexCount = CountCurveVectorPoints(*atom.m_curveVector);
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
        outAtoms = static_cast<bvector<OgcAtom> const*>(prep.m_ogcAtomCache.get());
        return true;
        }
    auto atoms = std::make_shared<bvector<OgcAtom>>();
    if (!ExtractOgcAtoms(prep, opName, *atoms, isInterrupted, err))
        return false;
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
// Local-origin faceting helpers:
// IPolyfaceConstruction::AddTriangulation deduplicates cap vertices with AlmostEqual(), whose
// tolerance scales with coordinate magnitude. At State Plane coordinates (~1e6-1e7 m), small
// profile segments can collapse on caps while staying intact on swept side walls, breaking
// IsClosedByEdgePairing(). Shifting geometry to its local bbox center before faceting and
// shifting the resulting mesh back restores full double precision.
//=======================================================================================
static bool ShouldShiftRangeToLocalOrigin(DRange3dCR range, DPoint3dR outCenter)
    {
    outCenter = DPoint3d::FromZero();
    if (range.IsNull())
        return false;
    DPoint3d center = DPoint3d::FromInterpolate(range.low, 0.5, range.high);
    if (!std::isfinite(center.x) || !std::isfinite(center.y) || !std::isfinite(center.z))
        return false;
    if (center.Magnitude() <= 1.0)
        return false;
    outCenter = center;
    return true;
    }

static void RepairClosedSolidFacetMesh(PolyfaceHeaderPtr& mesh)
    {
    if (!mesh.IsValid() || mesh->IsClosedByEdgePairing())
        return;

    PolyfaceHeaderPtr compressed = mesh->Clone();
    if (!compressed.IsValid())
        return;

    compressed->Compress();
    if (compressed->IsClosedByEdgePairing())
        {
        mesh = compressed;
        return;
        }

    // Some valid closed sweeps (e.g. ParityRegion extrusions whose first loop is a CW hole)
    // emit caps with inverted winding relative to side walls; reorienting via MTG restores
    // consistent manifold orientation without inventing new faces.
    PolyfaceHeaderPtr oriented = compressed->CloneWithConsistentlyOrientedFacets();
    if (oriented.IsValid() && oriented->IsClosedByEdgePairing())
        {
        oriented->SetTwoSided(mesh->GetTwoSided());
        mesh = oriented;
        }
    }

static bool FacetSolidPrimitiveAtLocalOrigin(
    ISolidPrimitiveCR solid,
    DRange3dCR localRange,
    IFacetOptionsR opts,
    bool attemptCompressIfUnclosed,
    PolyfaceHeaderPtr& outMesh)
    {
    outMesh = nullptr;
    DRange3d range = localRange;
    if (range.IsNull())
        solid.GetRange(range);

    DPoint3d center;
    bool const shifted = ShouldShiftRangeToLocalOrigin(range, center);
    ISolidPrimitivePtr target;
    if (shifted)
        {
        target = solid.Clone();
        if (!target.IsValid() || !target->TransformInPlace(Transform::From(-center.x, -center.y, -center.z)))
            return false;
        }

    IPolyfaceConstructionPtr builder = IPolyfaceConstruction::Create(opts);
    if (!builder.IsValid() || !builder->AddSolidPrimitive(shifted ? *target : solid))
        return false;

    PolyfaceHeaderPtr mesh = builder->GetClientMeshPtr();
    if (!mesh.IsValid())
        return false;

    if (attemptCompressIfUnclosed && solid.IsClosedVolume())
        RepairClosedSolidFacetMesh(mesh);

    if (shifted)
        mesh->Transform(Transform::From(center.x, center.y, center.z));

    outMesh = mesh;
    return true;
    }

static bool FacetSurfaceAtLocalOrigin(
    MSBsplineSurfaceCR surf,
    DRange3dCR localRange,
    IFacetOptionsR opts,
    PolyfaceHeaderPtr& outMesh)
    {
    outMesh = nullptr;
    DRange3d range = localRange;
    if (range.IsNull())
        surf.GetPoleRange(range);

    DPoint3d center;
    bool const shifted = ShouldShiftRangeToLocalOrigin(range, center);
    MSBsplineSurfacePtr target;
    if (shifted)
        {
        target = surf.CreateCopyTransformed(Transform::From(-center.x, -center.y, -center.z));
        if (!target.IsValid())
            return false;
        }

    IPolyfaceConstructionPtr builder = IPolyfaceConstruction::Create(opts);
    if (!builder.IsValid())
        return false;
    builder->Add(shifted ? *target : surf);

    PolyfaceHeaderPtr mesh = builder->GetClientMeshPtr();
    if (!mesh.IsValid())
        return false;

    if (shifted)
        mesh->Transform(Transform::From(center.x, center.y, center.z));

    outMesh = mesh;
    return true;
    }

static bool FacetRegionAtLocalOrigin(
    CurveVectorCR cv,
    DRange3dCR localRange,
    IFacetOptionsR opts,
    PolyfaceHeaderPtr& outMesh)
    {
    outMesh = nullptr;
    DRange3d range = localRange;
    if (range.IsNull())
        cv.GetRange(range);

    DPoint3d center;
    bool const shifted = ShouldShiftRangeToLocalOrigin(range, center);
    CurveVectorPtr target;
    if (shifted)
        {
        target = cv.Clone(Transform::From(-center.x, -center.y, -center.z));
        if (!target.IsValid())
            return false;
        }

    IPolyfaceConstructionPtr builder = IPolyfaceConstruction::Create(opts);
    if (!builder.IsValid())
        return false;
    builder->AddRegion(shifted ? *target : cv);

    PolyfaceHeaderPtr mesh = builder->GetClientMeshPtr();
    if (!mesh.IsValid())
        return false;

    if (shifted)
        mesh->Transform(Transform::From(center.x, center.y, center.z));

    outMesh = mesh;
    return true;
    }

static bool FacetBRepAtLocalOrigin(
    IBRepEntityR entity,
    DRange3dCR worldBox,
    IFacetOptionsCR opts,
    bool attemptCompressIfUnclosed,
    bool retryFinerIfSolidUnclosed,
    PolyfaceHeaderPtr& outMesh)
    {
    outMesh = nullptr;
    DPoint3d center = DPoint3d::FromZero();
    bool const shifted = ShouldShiftRangeToLocalOrigin(worldBox, center);

    struct EntityShiftGuard
        {
        IBRepEntityR m_entity;
        DPoint3d m_center;
        bool m_shifted;
        EntityShiftGuard(IBRepEntityR e, DPoint3dCR c, bool s) : m_entity(e), m_center(c), m_shifted(s)
            {
            if (m_shifted)
                m_entity.PreMultiplyEntityTransformInPlace(Transform::From(-m_center.x, -m_center.y, -m_center.z));
            }
        ~EntityShiftGuard()
            {
            if (m_shifted)
                m_entity.PreMultiplyEntityTransformInPlace(Transform::From(m_center.x, m_center.y, m_center.z));
            }
        EntityShiftGuard(EntityShiftGuard const&) = delete;
        EntityShiftGuard& operator=(EntityShiftGuard const&) = delete;
        };

    EntityShiftGuard shiftGuard(entity, center, shifted);
    bool const isSolid = (entity.GetEntityType() == IBRepEntity::EntityType::Solid);

    auto facetOnce = [&](IFacetOptionsCR curOpts) -> PolyfaceHeaderPtr
        {
        PolyfaceHeaderPtr m;
        try
            {
            m = T_HOST.GetBRepGeometryAdmin()._FacetEntity(entity, curOpts);
            }
        catch (std::exception const&)
            {
            return nullptr;
            }
        if (!m.IsValid())
            return nullptr;
        if (attemptCompressIfUnclosed && isSolid)
            RepairClosedSolidFacetMesh(m);
        return m;
        };

    PolyfaceHeaderPtr mesh = facetOnce(opts);
    if (!mesh.IsValid())
        return false;

    // Coarse chord tolerances on thin curved Parasolid solids can collapse small faces or edges
    // and break IsClosedByEdgePairing(). Because chordTolerance is an upper bound on chord error,
    // retrying with a tighter tolerance (within the vertex budget) preserves solid closure.
    if (retryFinerIfSolidUnclosed && isSolid && !mesh->IsClosedByEdgePairing())
        {
        double curTol = opts.GetChordTolerance();
        if (std::isfinite(curTol) && curTol > 1.0e-4)
            {
            for (int attempt = 0; attempt < 3; ++attempt)
                {
                curTol = std::max(curTol * 0.2, 1.0e-4);
                IFacetOptionsPtr retryOpts = opts.Clone();
                if (!retryOpts.IsValid())
                    break;
                retryOpts->SetChordTolerance(curTol);
                PolyfaceHeaderPtr refined = facetOnce(*retryOpts);
                if (!refined.IsValid() || refined->GetPointCount() == 0)
                    break;
                if (refined->GetPointCount() > kMaxFacetCount * 3)
                    break;
                if (refined->IsClosedByEdgePairing())
                    {
                    mesh = refined;
                    break;
                    }
                if (curTol <= 1.0e-4)
                    break;
                }
            }
        }

    if (shifted)
        mesh->Transform(Transform::From(center.x, center.y, center.z));

    outMesh = mesh;
    return true;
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
    return true;
    }

static PolyfaceIndexedHeapRangeTreePtr GetPolygonMeshRangeTree(OgcAtom const& poly)
    {
    if (!poly.m_triTree.IsValid() && poly.m_triMesh.IsValid())
        poly.m_triTree = PolyfaceIndexedHeapRangeTree::CreateForPolyface(*poly.m_triMesh, true, true, true);
    return poly.m_triTree;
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
        if (DistXY(start, end) <= kGeomEps)
            continue; // Closed ring LineString has empty boundary under OGC mod-2 rule.
        endpoints.push_back(ToXY(start));
        endpoints.push_back(ToXY(end));
        }

    // Sweep in X order; each endpoint joins the first representative within kGeomEps (mod-2 boundary rule).
    std::sort(endpoints.begin(), endpoints.end(), [](DPoint3dCR p, DPoint3dCR q) {return p.x < q.x || (p.x == q.x && p.y < q.y);});
    struct EndpointCount { DPoint3d m_pt; size_t m_count; };
    bvector<EndpointCount> reps; // Appended in nondecreasing X order.
    size_t ops = 0;
    for (DPoint3dCR p : endpoints)
        {
        auto it = std::lower_bound(reps.begin(), reps.end(), p.x - kGeomEps,
            [](EndpointCount const& ec, double x) {return ec.m_pt.x < x;});
        bool matched = false;
        for (; it != reps.end(); ++it)
            {
            if ((++ops & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                return false;
            if (DistXY(it->m_pt, p) <= kGeomEps)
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
    PolyfaceIndexedHeapRangeTree* tree,
    bool& outInside,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    outInside = false;
    DRange3d range = mesh.PointRange();
    if (range.IsNull() || !range.IsContained(pt))
        return true;

    // 3 nearly-axis-aligned irrational-slope ray directions:
    // - Nonzero incommensurate transverse components avoid grazing axis-aligned edges and vertices.
    // - Tight ray bounding tubes prune O(F) facet scans down to O(log F) via PolyfaceIndexedHeapRangeTree.
    static DVec3d const kRays[3] = {
        DVec3d::From(1.0, 1.3719283e-5, 2.9182736e-5),
        DVec3d::From(2.3194817e-5, 1.0, -1.7382914e-5),
        DVec3d::From(-1.9728391e-5, 2.7182818e-5, 1.0)
    };

    PolyfaceVisitorPtr visitor = PolyfaceVisitor::Attach(mesh, false);
    if (!visitor.IsValid())
        return true;

    double const maxRayDist = range.low.Distance(range.high) + 1.0;
    bvector<size_t> candidateFacets;
    int insideVotes = 0;
    for (int r = 0; r < 3; ++r)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        DRay3d const ray = DRay3d::FromOriginAndVector(pt, kRays[r]);
        bvector<double> hitParams;
        FacetLocationDetail detail;
        size_t hitOps = 0;
        if (tree != nullptr)
            {
            DPoint3d const rayEnd = DPoint3d::FromSumOf(pt, kRays[r], maxRayDist);
            DRange3d const rayBox = DRange3d::From(pt, rayEnd);
            candidateFacets.clear();
            tree->CollectInRange(candidateFacets, rayBox, kGeomEps);
            for (size_t readIdx : candidateFacets)
                {
                if ((++hitOps & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                    return false;
                if (visitor->MoveToFacetByReadIndex(readIdx)
                    && visitor->TryDRay3dIntersectionToFacetLocationDetail(ray, detail)
                    && detail.a > kGeomEps)
                    {
                    hitParams.push_back(detail.a);
                    }
                }
            }
        else
            {
            visitor->Reset();
            while (visitor->AdvanceToFacetBySearchRay(ray, detail))
                {
                if ((++hitOps & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                    return false;
                if (detail.a > kGeomEps)
                    hitParams.push_back(detail.a);
                }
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
            // Ray-facet containment requires convex/triangulated facets; triangulating planar polygons is exact
            // and cached once on PreparedEntry alongside its range tree.
            if (!ref.m_entry->m_exactTriMesh.IsValid())
                {
                PolyfaceHeaderPtr triMesh = mesh->Clone();
                if (!triMesh.IsValid() || SUCCESS != triMesh->Triangulate() || !triMesh->IsClosedByEdgePairing())
                    {
                    err = "Failed to triangulate closed Polyface mesh for exact solid operations.";
                    return false;
                    }
                ref.m_entry->m_exactTriMesh = triMesh;
                }
            if (!ref.m_entry->m_exactTriRangeTree.IsValid())
                ref.m_entry->m_exactTriRangeTree = PolyfaceIndexedHeapRangeTree::CreateForPolyface(*ref.m_entry->m_exactTriMesh, true, true, true);
            outSolid.m_mesh = ref.m_entry->m_exactTriMesh;
            outSolid.m_cachedTree = ref.m_entry->m_exactTriRangeTree.get();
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
        // faceting planar faces is mathematically exact (zero chord approximation) and cached once in local space.
        if (!ref.m_entry->m_exactTriMesh.IsValid())
            {
            IFacetOptionsPtr opts = IFacetOptions::Create();
            opts->SetMaxPerFace(3);
            opts->SetConvexFacetsRequired(true);
            DRange3d localRange = DRange3d::NullRange();
            geom->TryGetRange(localRange);
            PolyfaceHeaderPtr mesh;
            if (!FacetSolidPrimitiveAtLocalOrigin(*solid, localRange, *opts, true, mesh))
                {
                err = "Failed to extract exact polyhedral boundary from planar SolidPrimitive.";
                return false;
                }
            if (!mesh.IsValid() || !mesh->IsClosedByEdgePairing())
                {
                err = "Planar SolidPrimitive did not yield a closed manifold boundary.";
                return false;
                }
            ref.m_entry->m_exactTriMesh = mesh;
            }
        if (!ref.m_entry->m_exactTriRangeTree.IsValid())
            ref.m_entry->m_exactTriRangeTree = PolyfaceIndexedHeapRangeTree::CreateForPolyface(*ref.m_entry->m_exactTriMesh, true, true, true);
        outSolid.m_mesh = ref.m_entry->m_exactTriMesh;
        outSolid.m_cachedTree = ref.m_entry->m_exactTriRangeTree.get();
        outSolid.m_meshToWorld = ref.m_isPart ? ref.m_transform : Transform::FromIdentity();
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
        if (!IsPointStrictlyInsideClosedMesh(pt, *evalB, evalTreeB, inside, isInterrupted, err))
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
        if (!IsPointStrictlyInsideClosedMesh(pt, *evalA, evalTreeA, inside, isInterrupted, err))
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

// Per-ConcurrentQuery-worker RAII slot for the read-only Parasolid worker thread error handler.
// Null on the main thread (PlatformLib forbids creating a worker error handler on the main thread)
// and lazily initialized on the first BRep op on a worker so non-BRep queries pay zero overhead.
// NOTE: A cleaner long-term solution in imodel-native-internal would provide self-guarded worker
// marks/partitions if mutable BRep operations are ever needed on query workers.
struct GeometryQueryWorkerBRepContext final
{
    RefCountedPtr<IRefCounted> m_errorHandler;

    static GeometryQueryWorkerBRepContext*& CurrentSlot()
        {
        thread_local GeometryQueryWorkerBRepContext* s_current = nullptr;
        return s_current;
        }

    GeometryQueryWorkerBRepContext()
        {
        BeAssert(CurrentSlot() == nullptr);
        CurrentSlot() = this;
        }

    ~GeometryQueryWorkerBRepContext()
        {
        m_errorHandler = nullptr;
        CurrentSlot() = nullptr;
        }

    void EnsureInitialized()
        {
        if (m_errorHandler.IsValid())
            return;
        if (T_HOST.GetBRepGeometryAdmin()._IsSessionStarted())
            m_errorHandler = T_HOST.GetBRepGeometryAdmin()._CreateWorkerThreadErrorHandler();
        }
};

static void EnsureWorkerBRepErrorHandler()
    {
    if (auto* ctx = GeometryQueryWorkerBRepContext::CurrentSlot())
        ctx->EnsureInitialized();
    }

static Transform ComputeBRepTotalTransform(ResolvedEntryRef const& ref)
    {
    return ref.m_isPart
        ? Transform::FromProduct(ref.m_transform, ref.m_entry->m_source->m_transform)
        : ref.m_entry->m_source->m_transform;
    }

static bool RestoreBRepForEntry(ResolvedEntryRef const& ref, IBRepEntityPtr& outEntity, Utf8StringR err)
    {
    auto const& payload = ref.m_entry->m_source->m_payload;
    if (payload.empty())
        {
        err = "Empty BRep payload.";
        return false;
        }
    try
        {
        EnsureWorkerBRepErrorHandler();
        outEntity = GeometryStreamIO::Reader::ReadBRepEntity(payload.data(), payload.size());
        EnsureWorkerBRepErrorHandler();
        }
    catch (std::exception const& ex)
        {
        err.Sprintf("BRep geometry kernel failed while restoring BRepEntity: %s", ex.what());
        return false;
        }
    if (!outEntity.IsValid())
        {
        err = "BRep geometry kernel is unavailable or failed to restore BRepEntity on this host.";
        return false;
        }
    Transform totalXform = ComputeBRepTotalTransform(ref);
    if (!totalXform.IsIdentity())
        outEntity->PreMultiplyEntityTransformInPlace(totalXform);
    return true;
    }

struct BRepMassProperties
{
    IBRepEntity::EntityType m_entityType        = IBRepEntity::EntityType::Invalid;
    bool                    m_hasSolidMassProps = false;
    double                  m_solidVolume       = 0.0;
    double                  m_solidArea         = 0.0;
    bool                    m_hasSheetArea      = false;
    double                  m_sheetArea         = 0.0;
};

enum class BRepPropRequest : uint8_t
{
    EntityTypeOnly = 0, // iModel_is_solid(..., 'any')
    SolidMassProps = 1, // iModel_is_solid(..., 'volume') and iModel_volume(...)
    SurfaceArea    = 2, // iModel_surface_area(...) (Solid via _GetVolumeProperties, Sheet via _GetAreaProperties)
};

// Bounded thread_local LRU cache of BRep entity classification & exact mass properties keyed by
// (exact serialized BRep payload, exact normalized 3x4 world transform). Avoids restoring and
// calling Parasolid _GetVolumeProperties 3x per row for queries combining iModel_is_solid,
// iModel_volume, and iModel_surface_area without retaining any live kernel handles.
class BRepPropertiesLruCache
{
public:
    static constexpr size_t kMaxEntries    = 32;
    static constexpr size_t kMaxItemBytes  = 2u * 1024u * 1024u;
    static constexpr size_t kMaxTotalBytes = 8u * 1024u * 1024u;

    using TransformBits = std::array<uint64_t, 12>;

    static bool TryBuildKey(TransformCR xform, bvector<Byte> const& payload, TransformBits& outBits, Hash128& outHash)
        {
        if (payload.empty() || payload.size() > kMaxItemBytes)
            return false;
        size_t k = 0;
        for (int r = 0; r < 3; ++r)
            {
            for (int c = 0; c < 4; ++c)
                {
                double const v = xform.form3d[r][c];
                if (!std::isfinite(v))
                    return false;
                outBits[k++] = CanonicalDoubleBits(v);
                }
            }
        outHash = Hash128();
        outHash.MixBytes(outBits.data(), sizeof(outBits));
        outHash.MixBytes(payload.data(), payload.size());
        return true;
        }

    BRepMassProperties* Lookup(bvector<Byte> const& payload, TransformBits const& xformBits, Hash128 const& hash)
        {
        auto bucketIt = m_buckets.find(hash.m_h1);
        if (bucketIt == m_buckets.end())
            return nullptr;
        for (auto const& listIt : bucketIt->second)
            {
            if (listIt->m_h2 == hash.m_h2
                && listIt->m_xformBits == xformBits
                && listIt->m_payload.size() == payload.size()
                && std::memcmp(listIt->m_payload.data(), payload.data(), payload.size()) == 0)
                {
                m_lru.splice(m_lru.begin(), m_lru, listIt);
                return &listIt->m_props;
                }
            }
        return nullptr;
        }

    void Upsert(bvector<Byte> const& payload, TransformBits const& xformBits, Hash128 const& hash, BRepMassProperties const& props)
        {
        if (BRepMassProperties* existing = Lookup(payload, xformBits, hash))
            {
            existing->m_entityType = props.m_entityType;
            if (props.m_hasSolidMassProps)
                {
                existing->m_hasSolidMassProps = true;
                existing->m_solidVolume = props.m_solidVolume;
                existing->m_solidArea = props.m_solidArea;
                }
            if (props.m_hasSheetArea)
                {
                existing->m_hasSheetArea = true;
                existing->m_sheetArea = props.m_sheetArea;
                }
            return;
            }

        size_t const weight = payload.size() + sizeof(Node);
        if (payload.empty() || payload.size() > kMaxItemBytes || weight > kMaxTotalBytes)
            return;

        while (!m_lru.empty() && (m_lru.size() >= kMaxEntries || m_totalBytes + weight > kMaxTotalBytes))
            EvictBack();

        Node node;
        node.m_h1 = hash.m_h1;
        node.m_h2 = hash.m_h2;
        node.m_xformBits = xformBits;
        node.m_payload = payload;
        node.m_props = props;
        node.m_weight = weight;
        m_lru.push_front(std::move(node));
        m_buckets[hash.m_h1].push_back(m_lru.begin());
        m_totalBytes += weight;
        }

private:
    struct Node
        {
        uint64_t           m_h1 = 0;
        uint64_t           m_h2 = 0;
        TransformBits      m_xformBits = {};
        bvector<Byte>      m_payload;
        BRepMassProperties m_props;
        size_t             m_weight = 0;
        };
    using ListType = std::list<Node>;
    using ListIt   = ListType::iterator;

    void EvictBack()
        {
        ListIt victim = std::prev(m_lru.end());
        uint64_t const h1 = victim->m_h1;
        size_t const weight = victim->m_weight;
        auto bucketIt = m_buckets.find(h1);
        if (bucketIt != m_buckets.end())
            {
            auto& vec = bucketIt->second;
            for (size_t i = 0; i < vec.size(); ++i)
                {
                if (vec[i] == victim)
                    {
                    vec[i] = vec.back();
                    vec.pop_back();
                    break;
                    }
                }
            if (vec.empty())
                m_buckets.erase(bucketIt);
            }
        m_totalBytes = (m_totalBytes >= weight) ? (m_totalBytes - weight) : 0;
        m_lru.erase(victim);
        }

    ListType                                      m_lru;
    std::unordered_map<uint64_t, bvector<ListIt>> m_buckets;
    size_t                                        m_totalBytes = 0;
};

static BRepPropertiesLruCache& GetThreadBRepPropertiesCache()
    {
    static thread_local BRepPropertiesLruCache s_cache;
    return s_cache;
    }

static bool BRepPropsSatisfyRequest(BRepMassProperties const& props, BRepPropRequest req)
    {
    switch (req)
        {
        case BRepPropRequest::EntityTypeOnly:
            return true;
        case BRepPropRequest::SolidMassProps:
            return props.m_entityType != IBRepEntity::EntityType::Solid || props.m_hasSolidMassProps;
        case BRepPropRequest::SurfaceArea:
            if (props.m_entityType == IBRepEntity::EntityType::Solid)
                return props.m_hasSolidMassProps;
            if (props.m_entityType == IBRepEntity::EntityType::Sheet)
                return props.m_hasSheetArea;
            return true;
        }
    return false;
    }

static bool GetOrComputeBRepProperties(
    ResolvedEntryRef const& ref,
    BRepPropRequest req,
    BRepMassProperties& outProps,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    outProps = BRepMassProperties();
    if (!CheckInterrupt(isInterrupted, err))
        return false;

    auto const& payload = ref.m_entry->m_source->m_payload;
    if (payload.empty())
        {
        err = "Empty BRep payload.";
        return false;
        }

    Transform const totalXform = ComputeBRepTotalTransform(ref);
    BRepPropertiesLruCache::TransformBits xformBits = {};
    Hash128 hash;
    bool const cacheable = BRepPropertiesLruCache::TryBuildKey(totalXform, payload, xformBits, hash);
    if (cacheable)
        {
        if (BRepMassProperties* cached = GetThreadBRepPropertiesCache().Lookup(payload, xformBits, hash))
            {
            if (BRepPropsSatisfyRequest(*cached, req))
                {
                outProps = *cached;
                return true;
                }
            }
        }

    IBRepEntityPtr entity;
    if (!RestoreBRepForEntry(ref, entity, err))
        return false;

    auto const entityType = entity->GetEntityType();
    outProps.m_entityType = entityType;

    if (req == BRepPropRequest::EntityTypeOnly)
        {
        if (cacheable)
            GetThreadBRepPropertiesCache().Upsert(payload, xformBits, hash, outProps);
        return true;
        }

    if (req == BRepPropRequest::SolidMassProps)
        {
        if (entityType != IBRepEntity::EntityType::Solid)
            {
            if (cacheable)
                GetThreadBRepPropertiesCache().Upsert(payload, xformBits, hash, outProps);
            return true;
            }
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        double volume = 0.0, area = 0.0, iXY = 0.0, iXZ = 0.0, iYZ = 0.0;
        DPoint3d centroid, moments;
        try
            {
            if (SUCCESS != T_HOST.GetBRepGeometryAdmin()._GetVolumeProperties(*entity, volume, area, centroid, moments, iXY, iXZ, iYZ, 1.0e-6)
                || !std::isfinite(volume) || !std::isfinite(area))
                {
                err = "Host BRepGeometryAdmin failed to compute BRep volume properties.";
                return false;
                }
            }
        catch (std::exception const& ex)
            {
            err.Sprintf("BRep volume computation failed: %s", ex.what());
            return false;
            }
        outProps.m_hasSolidMassProps = true;
        outProps.m_solidVolume = std::fabs(volume);
        outProps.m_solidArea = std::fabs(area);
        if (cacheable)
            GetThreadBRepPropertiesCache().Upsert(payload, xformBits, hash, outProps);
        return true;
        }

    // BRepPropRequest::SurfaceArea
    if (entityType != IBRepEntity::EntityType::Solid && entityType != IBRepEntity::EntityType::Sheet)
        {
        if (cacheable)
            GetThreadBRepPropertiesCache().Upsert(payload, xformBits, hash, outProps);
        return true;
        }
    if (!CheckInterrupt(isInterrupted, err))
        return false;
    try
        {
        double area = 0.0, iXY = 0.0, iXZ = 0.0, iYZ = 0.0;
        DPoint3d centroid, moments;
        if (entityType == IBRepEntity::EntityType::Solid)
            {
            // Use _GetVolumeProperties for solids instead of _GetAreaProperties: Parasolid's
            // _GetAreaProperties converts solids via ConvertSolidToSheet (global PK_MARK_create),
            // which is not thread-safe on concurrent query workers, whereas _GetVolumeProperties
            // evaluates exact surface area directly via read-only mass properties.
            double volume = 0.0;
            if (SUCCESS != T_HOST.GetBRepGeometryAdmin()._GetVolumeProperties(*entity, volume, area, centroid, moments, iXY, iXZ, iYZ, 1.0e-6)
                || !std::isfinite(volume) || !std::isfinite(area))
                {
                err = "Host BRepGeometryAdmin failed to compute BRep solid surface area properties.";
                return false;
                }
            outProps.m_hasSolidMassProps = true;
            outProps.m_solidVolume = std::fabs(volume);
            outProps.m_solidArea = std::fabs(area);
            }
        else
            {
            double perimeter = 0.0;
            if (SUCCESS != T_HOST.GetBRepGeometryAdmin()._GetAreaProperties(*entity, area, perimeter, centroid, moments, iXY, iXZ, iYZ, 1.0e-6)
                || !std::isfinite(area))
                {
                err = "Host BRepGeometryAdmin failed to compute BRep sheet surface area properties.";
                return false;
                }
            outProps.m_hasSheetArea = true;
            outProps.m_sheetArea = std::fabs(area);
            }
        }
    catch (std::exception const& ex)
        {
        err.Sprintf("BRep surface area computation failed: %s", ex.what());
        return false;
        }
    if (cacheable)
        GetThreadBRepPropertiesCache().Upsert(payload, xformBits, hash, outProps);
    return true;
    }

} // anonymous namespace

std::shared_ptr<void> CreateGeometryQueryWorkerContext()
    {
    return std::make_shared<GeometryQueryWorkerBRepContext>();
    }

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

    // Shift all XY projection & RG boolean work to local bbox center to avoid precision loss
    // at State Plane / large-offset coordinates (~1e6-1e7 m), where RG's 1e-10 vertex tolerance
    // falls below floating-point ULP scale.
    double centerX = 0.0;
    double centerY = 0.0;
    DRange3d xyExtent = DRange3d::NullRange();
    if (input.m_value.m_hasBBox && !input.m_value.m_bbox.IsNull())
        xyExtent = input.m_value.m_bbox;
    else
        {
        for (ResolvedEntryRef const& ref : refs)
            {
            if (ref.m_hasBox && !ref.m_worldBox.IsNull())
                xyExtent.Extend(ref.m_worldBox);
            }
        }
    if (!xyExtent.IsNull())
        {
        double const mx = 0.5 * (xyExtent.low.x + xyExtent.high.x);
        double const my = 0.5 * (xyExtent.low.y + xyExtent.high.y);
        if (std::isfinite(mx) && std::isfinite(my) && (std::fabs(mx) > 1.0 || std::fabs(my) > 1.0))
            {
            centerX = mx;
            centerY = my;
            }
        }

    Transform const flattenCentered = Transform::FromRowValues(
        1.0, 0.0, 0.0, -centerX,
        0.0, 1.0, 0.0, -centerY,
        0.0, 0.0, 0.0, 0.0);

    // Exact opposite-half-edge canceller + 3D connected-sheet decomposition + hierarchical
    // disjoint-cluster binary-tree Vu union:
    // - Closed 2-manifold meshes (IsClosedByEdgePairing) cover 100% of their exact XY shadow
    //   with upward-projected facets alone (cross2 > 0), halving facet work and eliminating
    //   coincident top/bottom cap edge duplication.
    // - Grouping facets by 3D vertex connectivity separates vertically stacked sheets (e.g.
    //   ribbed insulators) so each sheet cancels its own interior edges and identical sheets
    //   deduplicate before entering Vu.
    // - Disjoint XY bbox clusters bypass cross-union Vu work entirely, and overlapping clusters
    //   merge via a balanced binary tree so Vu only ever merges small clean polygons.
    struct XYBitKey
        {
        uint64_t m_xBits = 0;
        uint64_t m_yBits = 0;
        bool operator==(XYBitKey const& rhs) const {return m_xBits == rhs.m_xBits && m_yBits == rhs.m_yBits;}
        bool operator<(XYBitKey const& rhs) const
            {
            return (m_xBits != rhs.m_xBits) ? (m_xBits < rhs.m_xBits) : (m_yBits < rhs.m_yBits);
            }
        };
    struct XYBitKeyHash
        {
        size_t operator()(XYBitKey const& k) const noexcept
            {
            uint64_t h = k.m_xBits ^ (k.m_yBits * 0x9e3779b97f4a7c15ULL + 0x9e3779b9ULL + (k.m_xBits << 6) + (k.m_xBits >> 2));
            return static_cast<size_t>(h);
            }
        };
    struct XYZBitKey
        {
        uint64_t m_xBits = 0;
        uint64_t m_yBits = 0;
        uint64_t m_zBits = 0;
        bool operator==(XYZBitKey const& rhs) const
            {
            return m_xBits == rhs.m_xBits && m_yBits == rhs.m_yBits && m_zBits == rhs.m_zBits;
            }
        };
    struct XYZBitKeyHash
        {
        size_t operator()(XYZBitKey const& k) const noexcept
            {
            uint64_t h = k.m_xBits;
            h ^= k.m_yBits * 0x9e3779b97f4a7c15ULL + 0x9e3779b9ULL + (h << 6) + (h >> 2);
            h ^= k.m_zBits * 0xbf58476d1ce4e5b9ULL + 0x9e3779b9ULL + (h << 6) + (h >> 2);
            return static_cast<size_t>(h);
            }
        };
    struct CanonEdge
        {
        uint64_t m_x0 = 0;
        uint64_t m_y0 = 0;
        uint64_t m_x1 = 0;
        uint64_t m_y1 = 0;
        int32_t m_count = 0;
        bool operator==(CanonEdge const& rhs) const
            {
            return m_x0 == rhs.m_x0 && m_y0 == rhs.m_y0 && m_x1 == rhs.m_x1 && m_y1 == rhs.m_y1 && m_count == rhs.m_count;
            }
        bool operator<(CanonEdge const& rhs) const
            {
            if (m_x0 != rhs.m_x0) return m_x0 < rhs.m_x0;
            if (m_y0 != rhs.m_y0) return m_y0 < rhs.m_y0;
            if (m_x1 != rhs.m_x1) return m_x1 < rhs.m_x1;
            if (m_y1 != rhs.m_y1) return m_y1 < rhs.m_y1;
            return m_count < rhs.m_count;
            }
        };
    struct CanonEdgeVecHash
        {
        size_t operator()(bvector<CanonEdge> const& edges) const noexcept
            {
            uint64_t h = edges.size() * 0x9e3779b97f4a7c15ULL;
            for (CanonEdge const& e : edges)
                {
                h ^= e.m_x0 + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
                h ^= e.m_y0 + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
                h ^= e.m_x1 + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
                h ^= e.m_y1 + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
                h ^= static_cast<uint64_t>(static_cast<uint32_t>(e.m_count)) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
                }
            return static_cast<size_t>(h);
            }
        };
    struct XYRingVecHash
        {
        size_t operator()(bvector<XYBitKey> const& ring) const noexcept
            {
            uint64_t h = ring.size() * 0x9e3779b97f4a7c15ULL;
            for (XYBitKey const& k : ring)
                {
                h ^= k.m_xBits + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
                h ^= k.m_yBits + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
                }
            return static_cast<size_t>(h);
            }
        };
    struct DisjointSet
        {
        bvector<uint32_t> m_parent;
        explicit DisjointSet(size_t n) : m_parent(n)
            {
            for (size_t i = 0; i < n; ++i)
                m_parent[i] = static_cast<uint32_t>(i);
            }
        uint32_t Find(uint32_t x)
            {
            uint32_t root = x;
            while (m_parent[root] != root)
                root = m_parent[root];
            while (m_parent[x] != root)
                {
                uint32_t next = m_parent[x];
                m_parent[x] = root;
                x = next;
                }
            return root;
            }
        void Unite(uint32_t a, uint32_t b)
            {
            uint32_t ra = Find(a);
            uint32_t rb = Find(b);
            if (ra != rb)
                m_parent[rb] = ra;
            }
        };
    struct VuSetGuard
        {
        VuSetP m_graph = nullptr;
        explicit VuSetGuard(VuSetP g) : m_graph(g) {}
        ~VuSetGuard() {if (m_graph != nullptr) vu_freeVuSet(m_graph);}
        VuSetGuard(VuSetGuard const&) = delete;
        VuSetGuard& operator=(VuSetGuard const&) = delete;
        };
    struct CenteredFootprintPiece
        {
        CurveVectorPtr m_region;
        DRange2d m_xyRange = DRange2d::NullRange();
        };

    auto doubleToCanonicalBits = [](double v) -> uint64_t
        {
        double const c = (v == 0.0) ? 0.0 : v;
        uint64_t bits = 0;
        std::memcpy(&bits, &c, sizeof(uint64_t));
        return bits;
        };

    double const originScale = std::max({std::fabs(centerX), std::fabs(centerY), 1.0});
    double const absTol = std::max(1.0e-10, 1.0e-14 * originScale);
    double const relTol = 1.0e-10;
    double const clusterTol = std::max(absTol * 16.0, 1.0e-9);

    auto boxesOverlapTol = [clusterTol](DRange2dCR a, DRange2dCR b) -> bool
        {
        return a.low.x <= b.high.x + clusterTol && b.low.x <= a.high.x + clusterTol
            && a.low.y <= b.high.y + clusterTol && b.low.y <= a.high.y + clusterTol;
        };

    auto appendUnpackedPieces = [](CurveVectorPtr const& cv, bvector<CenteredFootprintPiece>& out)
        {
        if (!cv.IsValid() || cv->empty())
            return;
        auto pushSingle = [&out](CurveVectorPtr const& single)
            {
            if (!single.IsValid() || single->empty())
                return;
            DRange3d r3 = DRange3d::NullRange();
            if (!single->GetRange(r3) || r3.IsNull())
                return;
            CenteredFootprintPiece piece;
            piece.m_region = single;
            piece.m_xyRange = DRange2d::From(r3.low.x, r3.low.y, r3.high.x, r3.high.y);
            out.push_back(std::move(piece));
            };
        if (cv->GetBoundaryType() == CurveVector::BOUNDARY_TYPE_UnionRegion)
            {
            for (ICurvePrimitivePtr const& child : *cv)
                {
                auto childCv = child.IsValid() ? child->GetChildCurveVectorCP() : nullptr;
                if (childCv != nullptr)
                    pushSingle(childCv->Clone());
                }
            }
        else
            {
            pushSingle(cv);
            }
        };

    auto runVuUnion = [&](auto&& feedEdges, bvector<CenteredFootprintPiece>& outPieces) -> bool
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;

        VuSetGuard graphGuard(vu_newVuSet(0));
        VuSetP graph = graphGuard.m_graph;
        if (graph == nullptr)
            {
            err = "iModel_footprint failed to allocate planar union graph.";
            return false;
            }
        vu_setTol(graph, absTol, relTol);

        static constexpr VuMask kSingleExteriorMask = VU_RULE_EDGE;
        static constexpr VuMask kLeftMask = VU_BOUNDARY_EDGE;
        static constexpr VuMask kRightMask = VU_BOUNDARY_EDGE | kSingleExteriorMask;

        DRange3d centeredRange = DRange3d::NullRange();
        size_t addedEdgeCount = 0;

        auto addVuDirectedEdge = [&](DPoint3dCR p0, DPoint3dCR p1)
            {
            if (vu_addEdgeXYTol(graph, p0, p1, absTol, kLeftMask, kRightMask) != nullptr)
                {
                centeredRange.Extend(p0);
                centeredRange.Extend(p1);
                ++addedEdgeCount;
                }
            };

        if (!feedEdges(addVuDirectedEdge))
            return false;

        if (addedEdgeCount == 0 || vu_emptyGraph(graph))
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

        double const areaTol = std::max(1.0e-12, DPoint3dOps::AreaToleranceXY(centeredRange, absTol));
        CurveVectorPtr cleanParity = CurveVector::Create(CurveVector::BOUNDARY_TYPE_ParityRegion);
        size_t outerLoopCount = 0;
        double maxOuterMeanThickness = 0.0;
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
            if (!std::isfinite(faceArea) || std::fabs(faceArea) <= areaTol)
                continue;

            bvector<DPoint3d> ring;
            VU_REVERSE_FACE_LOOP(node, faceSeed)
                {
                DPoint3d xyz;
                vu_getDPoint3d(&xyz, node);
                xyz.z = 0.0;
                ring.push_back(xyz);
                }
            END_VU_REVERSE_FACE_LOOP(node, faceSeed)
            if (ring.size() < 3)
                continue;
            ring.push_back(ring.front());
            if (faceArea < 0.0)
                {
                ++outerLoopCount;
                double perimeter = 0.0;
                for (size_t k = 1; k < ring.size(); ++k)
                    perimeter += ring[k - 1].DistanceXY(ring[k]);
                if (perimeter > 0.0)
                    maxOuterMeanThickness = std::max(maxOuterMeanThickness, 2.0 * (-faceArea) / perimeter);
                }
            CurveVectorPtr loop = CurveVector::CreateLinear(
                ring,
                faceArea > 0.0 ? CurveVector::BOUNDARY_TYPE_Inner : CurveVector::BOUNDARY_TYPE_Outer);
            if (loop.IsValid())
                cleanParity->push_back(ICurvePrimitive::CreateChildCurveVector(loop));
            }
        END_VU_SET_LOOP(faceSeed, graph)
        vu_returnMask(graph, visitMask);

        if (cleanParity->empty() || outerLoopCount == 0)
            return true;

        if (!CheckInterrupt(isInterrupted, err))
            return false;

        CurveVectorPtr unionRegion = CurveVector::ReduceToCCWAreas(*cleanParity);
        if (!unionRegion.IsValid() || unionRegion->empty())
            {
            // A near-vertical face can project to a sub-10-micron hairline sliver that survives
            // Vu's 1e-9 merge tolerance but legitimately collapses to zero area inside RG.
            if (maxOuterMeanThickness <= 1.0e-5)
                return true;
            err = "iModel_footprint failed to assemble projected XY footprint regions.";
            return false;
            }
        appendUnpackedPieces(unionRegion, outPieces);
        return true;
        };

    auto unionPiecesWithVu = [&](bvector<CenteredFootprintPiece> const& inputPieces, bvector<CenteredFootprintPiece>& outPieces) -> bool
        {
        return runVuUnion([&](auto&& addVuDirectedEdge) -> bool
            {
            std::function<void(CurveVectorCR)> appendLoops = [&](CurveVectorCR cv)
                {
                if (cv.IsClosedPath())
                    {
                    bvector<bvector<DPoint3d>> loops;
                    if (!cv.CollectLinearGeometry(loops))
                        {
                        IFacetOptionsPtr strokeOpts = IFacetOptions::CreateForCurves();
                        if (chordTolerance > 0.0)
                            strokeOpts->SetChordTolerance(chordTolerance);
                        loops.clear();
                        cv.CollectLinearGeometry(loops, strokeOpts.get());
                        }
                    bool const wantHoleCW = (cv.GetBoundaryType() == CurveVector::BOUNDARY_TYPE_Inner);
                    for (bvector<DPoint3d>& ring : loops)
                        {
                        if (ring.size() < 3)
                            continue;
                        for (DPoint3d& p : ring)
                            p.z = 0.0;
                        double const area = PolygonOps::AreaXY(ring);
                        if (!std::isfinite(area) || std::fabs(area) <= 1.0e-12)
                            continue;
                        if ((wantHoleCW && area > 0.0) || (!wantHoleCW && area < 0.0))
                            std::reverse(ring.begin(), ring.end());
                        for (size_t k = 1; k < ring.size(); ++k)
                            addVuDirectedEdge(ring[k - 1], ring[k]);
                        addVuDirectedEdge(ring.back(), ring.front());
                        }
                    return;
                    }
                for (ICurvePrimitivePtr const& child : cv)
                    {
                    auto childCv = child.IsValid() ? child->GetChildCurveVectorCP() : nullptr;
                    if (childCv != nullptr)
                        appendLoops(*childCv);
                    }
                };

            for (size_t i = 0; i < inputPieces.size(); ++i)
                {
                if ((i & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                    return false;
                if (inputPieces[i].m_region.IsValid())
                    appendLoops(*inputPieces[i].m_region);
                }
            return true;
            }, outPieces);
        };

    bvector<CenteredFootprintPiece> allPieces;
    std::unordered_set<bvector<CanonEdge>, CanonEdgeVecHash> seenSheetEdgeSets;
    size_t totalFacetCount = 0;

    auto addMeshFootprint = [&](PolyfaceQueryCR mesh) -> bool
        {
        PolyfaceVisitorPtr visitor = PolyfaceVisitor::Attach(mesh, false);
        if (!visitor.IsValid())
            return true;

        // Every connected shell in an edge-paired closed polyface is a consistently oriented
        // closed 2-manifold, so upward-projected facets (cross2 > 0) alone cover 100% of its
        // exact XY shadow (top surface for outward shells, bottom surface for inward shells).
        bool const isClosedSolid = mesh.IsClosedByEdgePairing();

        struct ProjectedFacet
            {
            uint32_t m_v3dOffset = 0;
            uint32_t m_xyOffset = 0;
            uint32_t m_count = 0;
            };
        bvector<uint32_t> facetV3dPool;
        bvector<DPoint2d> facetXYPool;
        bvector<ProjectedFacet> facets;
        std::unordered_map<XYZBitKey, uint32_t, XYZBitKeyHash> vertex3dIds;

        auto intern3d = [&](DPoint3dCR p) -> uint32_t
            {
            XYZBitKey key;
            key.m_xBits = doubleToCanonicalBits(p.x - centerX);
            key.m_yBits = doubleToCanonicalBits(p.y - centerY);
            key.m_zBits = doubleToCanonicalBits(p.z);
            auto it = vertex3dIds.find(key);
            if (it != vertex3dIds.end())
                return it->second;
            uint32_t const id = static_cast<uint32_t>(vertex3dIds.size());
            vertex3dIds.emplace(key, id);
            return id;
            };

        while (visitor->AdvanceToNextFace())
            {
            if ((++totalFacetCount & 0x3ffu) == 0 && !CheckInterrupt(isInterrupted, err))
                return false;
            if (totalFacetCount > kMaxFacetCount)
                {
                err = "iModel_footprint facet count exceeds work budget.";
                return false;
                }
            auto const& pts = visitor->Point();
            size_t const n = pts.size();
            if (n < 3)
                continue;

            if (n == 3)
                {
                double x0 = pts[0].x - centerX, y0 = pts[0].y - centerY;
                double x1 = pts[1].x - centerX, y1 = pts[1].y - centerY;
                double x2 = pts[2].x - centerX, y2 = pts[2].y - centerY;
                double const cross2 = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0);
                if (!std::isfinite(cross2) || std::fabs(cross2) <= 2.0e-12)
                    continue;
                if (isClosedSolid)
                    {
                    if (cross2 <= 2.0e-12)
                        continue;
                    }
                else if (cross2 < 0.0)
                    {
                    std::swap(x1, x2);
                    std::swap(y1, y2);
                    }
                uint32_t const v3dOffset = static_cast<uint32_t>(facetV3dPool.size());
                uint32_t const xyOffset = static_cast<uint32_t>(facetXYPool.size());
                facetV3dPool.push_back(intern3d(pts[0]));
                facetV3dPool.push_back(intern3d(pts[1]));
                facetV3dPool.push_back(intern3d(pts[2]));
                facetXYPool.push_back(DPoint2d::From(x0, y0));
                facetXYPool.push_back(DPoint2d::From(x1, y1));
                facetXYPool.push_back(DPoint2d::From(x2, y2));
                facets.push_back(ProjectedFacet{v3dOffset, xyOffset, 3});
                continue;
                }

            double area2 = 0.0;
            for (size_t i = 0; i < n; ++i)
                {
                DPoint3dCR a = pts[i];
                DPoint3dCR b = pts[(i + 1) % n];
                area2 += (a.x - centerX) * (b.y - centerY) - (b.x - centerX) * (a.y - centerY);
                }
            if (!std::isfinite(area2) || std::fabs(area2) <= 2.0e-12)
                continue;
            if (isClosedSolid && area2 <= 2.0e-12)
                continue;

            uint32_t const v3dOffset = static_cast<uint32_t>(facetV3dPool.size());
            uint32_t const xyOffset = static_cast<uint32_t>(facetXYPool.size());
            if (area2 > 0.0)
                {
                for (size_t i = 0; i < n; ++i)
                    {
                    facetV3dPool.push_back(intern3d(pts[i]));
                    facetXYPool.push_back(DPoint2d::From(pts[i].x - centerX, pts[i].y - centerY));
                    }
                }
            else
                {
                for (size_t i = n; i-- > 0;)
                    {
                    facetV3dPool.push_back(intern3d(pts[i]));
                    facetXYPool.push_back(DPoint2d::From(pts[i].x - centerX, pts[i].y - centerY));
                    }
                }
            facets.push_back(ProjectedFacet{v3dOffset, xyOffset, static_cast<uint32_t>(n)});
            }

        if (facets.empty())
            return true;

        // Partition facets into 3D connected sheets so vertically stacked layers (e.g. insulator
        // sheds) cancel their interior edges independently and deduplicate before Vu.
        DisjointSet dsu(vertex3dIds.size());
        for (ProjectedFacet const& f : facets)
            {
            uint32_t const base = facetV3dPool[f.m_v3dOffset];
            for (uint32_t k = 1; k < f.m_count; ++k)
                dsu.Unite(base, facetV3dPool[f.m_v3dOffset + k]);
            }

        std::unordered_map<uint32_t, size_t> rootToSheet;
        bvector<bvector<size_t>> sheets;
        for (size_t fi = 0; fi < facets.size(); ++fi)
            {
            uint32_t const root = dsu.Find(facetV3dPool[facets[fi].m_v3dOffset]);
            auto it = rootToSheet.find(root);
            if (it == rootToSheet.end())
                {
                size_t const idx = sheets.size();
                rootToSheet.emplace(root, idx);
                sheets.push_back(bvector<size_t>{fi});
                }
            else
                {
                sheets[it->second].push_back(fi);
                }
            }

        // Batch tiny isolated dust components (< 4 facets) when a disconnected triangle soup has
        // many components, avoiding thousands of tiny Vu invocations.
        bvector<bvector<size_t>> workGroups;
        if (sheets.size() > 16)
            {
            bvector<size_t> dustBatch;
            for (bvector<size_t>& sheet : sheets)
                {
                if (sheet.size() >= 4)
                    workGroups.push_back(std::move(sheet));
                else
                    {
                    dustBatch.insert(dustBatch.end(), sheet.begin(), sheet.end());
                    if (dustBatch.size() >= 128)
                        {
                        workGroups.push_back(std::move(dustBatch));
                        dustBatch.clear();
                        }
                    }
                }
            if (!dustBatch.empty())
                workGroups.push_back(std::move(dustBatch));
            }
        else
            {
            workGroups = std::move(sheets);
            }

        for (bvector<size_t> const& group : workGroups)
            {
            if (!CheckInterrupt(isInterrupted, err))
                return false;

            bvector<DPoint2d> sheetVertices;
            std::unordered_map<XYBitKey, uint32_t, XYBitKeyHash> sheetVertexIds;
            std::unordered_map<uint64_t, int32_t> directedEdgeCounts;

            auto internSheetXY = [&](double x, double y) -> uint32_t
                {
                XYBitKey key{doubleToCanonicalBits(x), doubleToCanonicalBits(y)};
                auto it = sheetVertexIds.find(key);
                if (it != sheetVertexIds.end())
                    return it->second;
                uint32_t const id = static_cast<uint32_t>(sheetVertices.size());
                sheetVertices.push_back(DPoint2d::From(x, y));
                sheetVertexIds.emplace(key, id);
                return id;
                };

            auto addDirectedEdge = [&](uint32_t u, uint32_t v)
                {
                if (u == v)
                    return;
                uint32_t const lo = std::min(u, v);
                uint32_t const hi = std::max(u, v);
                uint64_t const key = (static_cast<uint64_t>(lo) << 32) | static_cast<uint64_t>(hi);
                int32_t const delta = (u < v) ? 1 : -1;
                auto it = directedEdgeCounts.find(key);
                if (it == directedEdgeCounts.end())
                    directedEdgeCounts.emplace(key, delta);
                else
                    {
                    it->second += delta;
                    if (it->second == 0)
                        directedEdgeCounts.erase(it);
                    }
                };

            for (size_t fi : group)
                {
                ProjectedFacet const& f = facets[fi];
                if (f.m_count == 3)
                    {
                    DPoint2d const& p0 = facetXYPool[f.m_xyOffset];
                    DPoint2d const& p1 = facetXYPool[f.m_xyOffset + 1];
                    DPoint2d const& p2 = facetXYPool[f.m_xyOffset + 2];
                    uint32_t const v0 = internSheetXY(p0.x, p0.y);
                    uint32_t const v1 = internSheetXY(p1.x, p1.y);
                    uint32_t const v2 = internSheetXY(p2.x, p2.y);
                    if (v0 == v1 || v1 == v2 || v2 == v0)
                        continue;
                    addDirectedEdge(v0, v1);
                    addDirectedEdge(v1, v2);
                    addDirectedEdge(v2, v0);
                    }
                else
                    {
                    uint32_t prev = internSheetXY(facetXYPool[f.m_xyOffset].x, facetXYPool[f.m_xyOffset].y);
                    uint32_t const first = prev;
                    for (uint32_t k = 1; k < f.m_count; ++k)
                        {
                        DPoint2d const& pk = facetXYPool[f.m_xyOffset + k];
                        uint32_t const curr = internSheetXY(pk.x, pk.y);
                        addDirectedEdge(prev, curr);
                        prev = curr;
                        }
                    addDirectedEdge(prev, first);
                    }
                }

            if (directedEdgeCounts.empty())
                continue;

            // Skip exact duplicate surviving boundary-edge sets (e.g., identical stacked sheds).
            if (directedEdgeCounts.size() <= 4096)
                {
                bvector<CanonEdge> canon;
                canon.reserve(directedEdgeCounts.size());
                for (auto const& kv : directedEdgeCounts)
                    {
                    int32_t const count = kv.second;
                    if (count == 0)
                        continue;
                    uint32_t const lo = static_cast<uint32_t>(kv.first >> 32);
                    uint32_t const hi = static_cast<uint32_t>(kv.first & 0xffffffffULL);
                    DPoint2d const& a = (count > 0) ? sheetVertices[lo] : sheetVertices[hi];
                    DPoint2d const& b = (count > 0) ? sheetVertices[hi] : sheetVertices[lo];
                    canon.push_back(CanonEdge{
                        doubleToCanonicalBits(a.x), doubleToCanonicalBits(a.y),
                        doubleToCanonicalBits(b.x), doubleToCanonicalBits(b.y),
                        std::abs(count)});
                    }
                std::sort(canon.begin(), canon.end());
                if (!seenSheetEdgeSets.emplace(std::move(canon)).second)
                    continue;
                }

            if (!runVuUnion([&](auto&& addVuDirectedEdge) -> bool
                {
                size_t edgeOps = 0;
                for (auto const& kv : directedEdgeCounts)
                    {
                    if ((++edgeOps & 0x3ffu) == 0 && !CheckInterrupt(isInterrupted, err))
                        return false;
                    uint32_t const lo = static_cast<uint32_t>(kv.first >> 32);
                    uint32_t const hi = static_cast<uint32_t>(kv.first & 0xffffffffULL);
                    int32_t const count = kv.second;
                    if (count == 0)
                        continue;
                    DPoint3d const pLo = DPoint3d::FromXYZ(sheetVertices[lo].x, sheetVertices[lo].y, 0.0);
                    DPoint3d const pHi = DPoint3d::FromXYZ(sheetVertices[hi].x, sheetVertices[hi].y, 0.0);
                    if (count > 0)
                        {
                        for (int32_t c = 0; c < count; ++c)
                            addVuDirectedEdge(pLo, pHi);
                        }
                    else
                        {
                        for (int32_t c = 0; c < -count; ++c)
                            addVuDirectedEdge(pHi, pLo);
                        }
                    }
                return true;
                }, allPieces))
                return false;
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
            CurveVectorPtr flat = cv->Clone(flattenCentered);
            if (!flat.IsValid())
                {
                err = "Failed to project CurveVector onto XY in iModel_footprint.";
                return false;
                }
            auto addProjectedRegionIfPositiveArea = [&](CurveVectorPtr const& region)
                {
                if (!region.IsValid() || region->empty())
                    return;
                CurveVectorPtr reduced = CurveVector::ReduceToCCWAreas(*region);
                if (!reduced.IsValid() || reduced->empty())
                    return;
                DPoint3d centroid;
                double area = 0.0;
                if (reduced->CentroidAreaXY(centroid, area) && std::fabs(area) > 1.0e-12)
                    appendUnpackedPieces(reduced, allPieces);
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
            DRange3d localRange = DRange3d::NullRange();
            g->TryGetRange(localRange);
            IFacetOptionsPtr opts = IFacetOptions::Create();
            if (chordTolerance > 0.0)
                {
                double localTol = chordTolerance;
                if (!ComputeEffectiveChordTolerance(chordTolerance, ref.m_transform, ref.m_isPart, localRange, hasCurves, localTol, err))
                    return false;
                opts->SetChordTolerance(localTol);
                }
            opts->SetMaxPerFace(3);
            opts->SetConvexFacetsRequired(true);
            PolyfaceHeaderPtr mesh;
            if (!FacetSolidPrimitiveAtLocalOrigin(*solid, localRange, *opts, true, mesh))
                {
                err = "Failed to facet SolidPrimitive for iModel_footprint.";
                return false;
                }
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
            PolyfaceHeaderPtr mesh;
            if (!FacetSurfaceAtLocalOrigin(*surf, localRange, *opts, mesh))
                {
                err = "Failed to facet BsplineSurface for iModel_footprint.";
                return false;
                }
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
            if (!CheckInterrupt(isInterrupted, err))
                return false;
            IFacetOptionsPtr opts = IFacetOptions::Create();
            opts->SetChordTolerance(effectiveTol);
            opts->SetMaxPerFace(3);
            PolyfaceHeaderPtr mesh;
            if (!FacetBRepAtLocalOrigin(*entity, ref.m_worldBox, *opts, true, false, mesh))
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

    // Exact single-outer-polygon deduplication before clustering (collapses identical
    // stacked primitives such as repeated cylinders/pads in O(N)).
    bvector<CenteredFootprintPiece> dedupedPieces;
    dedupedPieces.reserve(allPieces.size());
    std::unordered_set<bvector<XYBitKey>, XYRingVecHash> seenOuterRings;
    for (CenteredFootprintPiece& piece : allPieces)
        {
        if (!piece.m_region.IsValid() || piece.m_region->empty())
            continue;
        if (piece.m_region->GetBoundaryType() == CurveVector::BOUNDARY_TYPE_Outer)
            {
            bvector<bvector<DPoint3d>> loops;
            if (piece.m_region->CollectLinearGeometry(loops) && loops.size() == 1)
                {
                bvector<DPoint3d> const& pts = loops[0];
                size_t nPts = pts.size();
                if (nPts >= 2 && pts.front().DistanceXY(pts.back()) <= 1.0e-15)
                    --nPts;
                if (nPts >= 3 && nPts <= 512)
                    {
                    bvector<XYBitKey> keys;
                    keys.reserve(nPts);
                    size_t minIdx = 0;
                    for (size_t k = 0; k < nPts; ++k)
                        {
                        keys.push_back(XYBitKey{doubleToCanonicalBits(pts[k].x), doubleToCanonicalBits(pts[k].y)});
                        if (keys[k] < keys[minIdx])
                            minIdx = k;
                        }
                    if (minIdx != 0)
                        std::rotate(keys.begin(), keys.begin() + static_cast<ptrdiff_t>(minIdx), keys.end());
                    if (!seenOuterRings.emplace(std::move(keys)).second)
                        continue;
                    }
                }
            }
        dedupedPieces.push_back(std::move(piece));
        }

    if (dedupedPieces.empty())
        {
        outValue.m_isEmpty = true;
        outValue.m_ogcRootType = OgcType::Polygon;
        outValue.RecomputeFlagsAndBBox();
        return true;
        }

    // Group pieces into disjoint XY bbox clusters via sweep-line on X so non-overlapping
    // components never enter a shared Vu graph, then merge each overlapping cluster via a
    // balanced binary tree where only mutually touching polygons are unioned at each step.
    bvector<CenteredFootprintPiece> finalPieces;
    if (dedupedPieces.size() == 1)
        {
        finalPieces.push_back(std::move(dedupedPieces[0]));
        }
    else
        {
        size_t const nPieces = dedupedPieces.size();
        bvector<uint32_t> order(nPieces);
        for (size_t i = 0; i < nPieces; ++i)
            order[i] = static_cast<uint32_t>(i);
        std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b)
            {
            return dedupedPieces[a].m_xyRange.low.x < dedupedPieces[b].m_xyRange.low.x;
            });

        DisjointSet clusterDsu(nPieces);
        for (size_t i = 0; i < nPieces; ++i)
            {
            if ((i & 0x3ffu) == 0 && !CheckInterrupt(isInterrupted, err))
                return false;
            uint32_t const idxA = order[i];
            DRange2dCR boxA = dedupedPieces[idxA].m_xyRange;
            double const maxX = boxA.high.x + clusterTol;
            for (size_t j = i + 1; j < nPieces; ++j)
                {
                uint32_t const idxB = order[j];
                DRange2dCR boxB = dedupedPieces[idxB].m_xyRange;
                if (boxB.low.x > maxX)
                    break;
                if (boxA.low.y <= boxB.high.y + clusterTol && boxB.low.y <= boxA.high.y + clusterTol)
                    clusterDsu.Unite(idxA, idxB);
                }
            }

        std::unordered_map<uint32_t, size_t> rootToCluster;
        bvector<bvector<uint32_t>> clusters;
        for (size_t i = 0; i < nPieces; ++i)
            {
            uint32_t const root = clusterDsu.Find(static_cast<uint32_t>(i));
            auto it = rootToCluster.find(root);
            if (it == rootToCluster.end())
                {
                size_t const idx = clusters.size();
                rootToCluster.emplace(root, idx);
                clusters.push_back(bvector<uint32_t>{static_cast<uint32_t>(i)});
                }
            else
                {
                clusters[it->second].push_back(static_cast<uint32_t>(i));
                }
            }

        for (bvector<uint32_t>& cluster : clusters)
            {
            if (!CheckInterrupt(isInterrupted, err))
                return false;
            if (cluster.size() == 1)
                {
                finalPieces.push_back(std::move(dedupedPieces[cluster[0]]));
                continue;
                }

            // Sort cluster pieces spatially by bbox center so nearby overlapping polygons pair up
            // and collapse immediately at the leaves of the merge tree.
            std::sort(cluster.begin(), cluster.end(), [&](uint32_t a, uint32_t b)
                {
                DRange2dCR ra = dedupedPieces[a].m_xyRange;
                DRange2dCR rb = dedupedPieces[b].m_xyRange;
                double const ax = ra.low.x + ra.high.x;
                double const bx = rb.low.x + rb.high.x;
                if (ax != bx)
                    return ax < bx;
                return (ra.low.y + ra.high.y) < (rb.low.y + rb.high.y);
                });

            bvector<bvector<CenteredFootprintPiece>> level;
            level.reserve(cluster.size());
            for (uint32_t idx : cluster)
                {
                bvector<CenteredFootprintPiece> leaf;
                leaf.push_back(std::move(dedupedPieces[idx]));
                level.push_back(std::move(leaf));
                }

            while (level.size() > 1)
                {
                if (!CheckInterrupt(isInterrupted, err))
                    return false;
                bvector<bvector<CenteredFootprintPiece>> nextLevel;
                nextLevel.reserve((level.size() + 1) / 2);
                for (size_t i = 0; i < level.size(); i += 2)
                    {
                    if (i + 1 == level.size())
                        {
                        nextLevel.push_back(std::move(level[i]));
                        break;
                        }
                    bvector<CenteredFootprintPiece>& groupA = level[i];
                    bvector<CenteredFootprintPiece>& groupB = level[i + 1];
                    bvector<bool> aTouches(groupA.size(), false);
                    bvector<bool> bTouches(groupB.size(), false);
                    bool anyTouch = false;
                    for (size_t ia = 0; ia < groupA.size(); ++ia)
                        {
                        for (size_t ib = 0; ib < groupB.size(); ++ib)
                            {
                            if (boxesOverlapTol(groupA[ia].m_xyRange, groupB[ib].m_xyRange))
                                {
                                aTouches[ia] = true;
                                bTouches[ib] = true;
                                anyTouch = true;
                                }
                            }
                        }

                    bvector<CenteredFootprintPiece> combined;
                    combined.reserve(groupA.size() + groupB.size());
                    if (!anyTouch)
                        {
                        for (CenteredFootprintPiece& p : groupA)
                            combined.push_back(std::move(p));
                        for (CenteredFootprintPiece& p : groupB)
                            combined.push_back(std::move(p));
                        }
                    else
                        {
                        bvector<CenteredFootprintPiece> toUnion;
                        for (size_t ia = 0; ia < groupA.size(); ++ia)
                            (aTouches[ia] ? toUnion : combined).push_back(std::move(groupA[ia]));
                        for (size_t ib = 0; ib < groupB.size(); ++ib)
                            (bTouches[ib] ? toUnion : combined).push_back(std::move(groupB[ib]));
                        if (!unionPiecesWithVu(toUnion, combined))
                            return false;
                        }
                    nextLevel.push_back(std::move(combined));
                    }
                level.swap(nextLevel);
                }

            for (CenteredFootprintPiece& p : level[0])
                finalPieces.push_back(std::move(p));
            }
        }

    if (finalPieces.empty())
        {
        outValue.m_isEmpty = true;
        outValue.m_ogcRootType = OgcType::Polygon;
        outValue.RecomputeFlagsAndBBox();
        return true;
        }

    auto emitPolygon = [&](CurveVectorPtr const& poly)
        {
        GeometryEntry entry;
        entry.m_kind = EntryKind::Polygon;
        entry.m_ogcType = OgcType::Polygon;
        entry.m_liveGeom = IGeometry::Create(poly);
        BentleyGeometryFlatBuffer::GeometryToBytes(*entry.m_liveGeom, entry.m_payload);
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

    for (CenteredFootprintPiece& piece : finalPieces)
        {
        if (!piece.m_region.IsValid() || piece.m_region->empty())
            continue;
        if (centerX != 0.0 || centerY != 0.0)
            piece.m_region->TransformInPlace(Transform::From(centerX, centerY, 0.0));
        emitPolygon(piece.m_region);
        }

    if (outValue.m_entries.empty())
        {
        outValue.m_isEmpty = true;
        outValue.m_ogcRootType = OgcType::Polygon;
        }
    else
        {
        outValue.m_ogcRootType = (outValue.m_entries.size() == 1) ? OgcType::Polygon : OgcType::MultiPolygon;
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
            if (!FacetSolidPrimitiveAtLocalOrigin(*solid, localRange, *opts, true, mesh))
                {
                err = "Failed to tessellate SolidPrimitive.";
                return false;
                }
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
            if (!FacetSurfaceAtLocalOrigin(*surf, localRange, *opts, mesh))
                {
                err = "Failed to tessellate BsplineSurface.";
                return false;
                }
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
            if (!CheckInterrupt(isInterrupted, err))
                return false;
            IFacetOptionsPtr opts = createTriOpts(effectiveTol);
            if (!FacetBRepAtLocalOrigin(*entity, ref.m_worldBox, *opts, true, true, mesh))
                {
                err = "Host BRepGeometryAdmin failed to tessellate BRepEntity.";
                return false;
                }
            }
        else if (kind == EntryKind::Polygon || kind == EntryKind::CurveVector)
            {
            IGeometryPtr g = ref.m_entry->GetGeometry();
            CurveVectorPtr cv = g.IsValid() ? g->GetAsCurveVector() : nullptr;
            if (!cv.IsValid() || !cv->IsAnyRegionType())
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
            if (!FacetRegionAtLocalOrigin(*cv, localRange, *opts, mesh))
                {
                err = "Failed to tessellate CurveVector region.";
                return false;
                }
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
        entry.m_liveGeom = IGeometry::Create(mesh);
        BentleyGeometryFlatBuffer::GeometryToBytes(*entry.m_liveGeom, entry.m_payload);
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

    // Element-level bounding-box prune before any atom extraction or pairwise exact tests.
    if (a.m_value.m_hasBBox && b.m_value.m_hasBBox && BoxDistance2d(a.m_value.m_bbox, b.m_value.m_bbox) > maxDistance + kGeomEps)
        return true;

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
            if (BoxDistance2d(ga.m_box, gb.m_box) > maxDistance + kGeomEps)
                continue;
            if (!budget.ChargePair(ga, gb, "ST_DWithin", err))
                return false;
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
    if (boxB.low.x < boxA.low.x - kGeomEps || boxB.high.x > boxA.high.x + kGeomEps
        || boxB.low.y < boxA.low.y - kGeomEps || boxB.high.y > boxA.high.y + kGeomEps)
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

    DRange3d const centeredBoxA = DRange3d::From(
        boxA.low.x - centerX, boxA.low.y - centerY, 0.0,
        boxA.high.x - centerX, boxA.high.y - centerY, 0.0);
    double const areaTol = std::max(1.0e-9, DPoint3dOps::AreaToleranceXY(centeredBoxA, kGeomEps));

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
            DPoint3d centroid;
            double bArea = 0.0;
            if (!gb.m_curveVectorXY->CentroidAreaXY(centroid, bArea) || !std::isfinite(bArea))
                {
                err = "Failed to compute polygon area during ST_Contains evaluation.";
                return false;
                }
            double const absBArea = std::fabs(bArea);
            // Exact area difference B \ A must have zero area; note GeomLibs returns nullptr when B \ A is empty,
            // so we also verify Area(B \cap A) == Area(B) to distinguish true containment from RG boolean failure.
            CurveVectorPtr diff = CurveVector::AreaDifference(*gb.m_curveVectorXY, *unionPolyA);
            double diffArea = 0.0;
            if (diff.IsValid() && !diff->empty() && diff->CentroidAreaXY(centroid, diffArea) && std::fabs(diffArea) > areaTol)
                return true;
            if (absBArea > areaTol)
                {
                CurveVectorPtr inter = CurveVector::AreaIntersection(*gb.m_curveVectorXY, *unionPolyA);
                double interArea = 0.0;
                if (!inter.IsValid() || inter->empty() || !inter->CentroidAreaXY(centroid, interArea))
                    {
                    err = "Failed to evaluate exact polygon boolean during ST_Contains.";
                    return false;
                    }
                double const matchTol = std::max(areaTol * 4.0, 1.0e-7 * absBArea);
                if (std::fabs(std::fabs(interArea) - absBArea) > matchTol)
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

    // Element-level bounding-box prune before any atom extraction or pairwise exact tests.
    if (a.m_value.m_hasBBox && b.m_value.m_hasBBox && BoxDistance3d(a.m_value.m_bbox, b.m_value.m_bbox) > maxDistance + kGeomEps)
        return true;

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
            if (BoxDistance3d(ga.m_box, gb.m_box) > maxDistance + kGeomEps)
                continue;
            if (!budget.ChargePair(ga, gb, "ST_3DDWithin", err))
                return false;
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

//=======================================================================================
// Strict Native Engineering Solid Operations (iModel_*)
//=======================================================================================
bool NativeIsSolidMode(
    PreparedGeometry const& input,
    Utf8StringCR mode,
    bool& outIsSolid,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    outIsSolid = false;
    Utf8String norm = mode;
    norm.Trim();
    norm.ToLower();

    enum class SolidCheckMode : uint8_t { Any, Exact, Volume };
    SolidCheckMode checkMode = SolidCheckMode::Any;
    if (norm.empty() || norm == "any")
        checkMode = SolidCheckMode::Any;
    else if (norm == "exact" || norm == "polyhedral")
        checkMode = SolidCheckMode::Exact;
    else if (norm == "volume")
        checkMode = SolidCheckMode::Volume;
    else
        {
        err.Sprintf("Unsupported iModel_is_solid mode '%s'. Supported: 'any', 'exact', 'volume'.", mode.c_str());
        return false;
        }

    if (input.m_value.m_isEmpty)
        return true;

    bvector<ResolvedEntryRef> refs;
    if (!CollectResolvedEntries(input, refs, isInterrupted, err))
        return false;
    if (refs.empty())
        return true;
    if (checkMode == SolidCheckMode::Volume && refs.size() != 1)
        return true;

    for (ResolvedEntryRef const& ref : refs)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;

        if (checkMode == SolidCheckMode::Exact)
            {
            ValidatedSolidMesh sm;
            Utf8String dummyErr;
            if (!ValidateAndGetExactSolidMesh(ref, sm, dummyErr))
                return true;
            // Also enforce non-zero enclosed volume on polyfaces (matching 1-arg iModel_is_solid).
            if (ref.m_entry->m_source->m_kind == EntryKind::Polyface)
                {
                double detScale = 1.0;
                if (ref.m_isPart && !ref.m_transform.IsIdentity())
                    {
                    RotMatrix mat;
                    ref.m_transform.GetMatrix(mat);
                    detScale = std::fabs(mat.Determinant());
                    }
                ValidatedDouble vol = sm.m_mesh->ValidatedVolume();
                if (!vol.IsValid() || std::fabs(vol.Value()) * detScale <= 1.0e-12)
                    return true;
                }
            continue;
            }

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
            if (checkMode == SolidCheckMode::Volume)
                {
                double vol = 0.0;
                DVec3d centroid, moments;
                RotMatrix axes;
                if (!solid->ComputePrincipalMoments(vol, centroid, axes, moments) || !std::isfinite(vol))
                    return true;
                }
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
            BRepMassProperties props;
            if (checkMode == SolidCheckMode::Volume)
                {
                Utf8String brepErr;
                if (!GetOrComputeBRepProperties(ref, BRepPropRequest::SolidMassProps, props, isInterrupted, brepErr))
                    {
                    if (isInterrupted && isInterrupted())
                        {
                        err = brepErr;
                        return false;
                        }
                    return true;
                    }
                if (props.m_entityType != IBRepEntity::EntityType::Solid || !props.m_hasSolidMassProps)
                    return true;
                }
            else
                {
                if (!GetOrComputeBRepProperties(ref, BRepPropRequest::EntityTypeOnly, props, isInterrupted, err))
                    return false;
                if (props.m_entityType != IBRepEntity::EntityType::Solid)
                    return true;
                }
            }
        else
            {
            return true;
            }
        }

    outIsSolid = true;
    return true;
    }

bool NativeIsSolid(PreparedGeometry const& input, bool& outIsSolid, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    return NativeIsSolidMode(input, "any", outIsSolid, isInterrupted, err);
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
        BRepMassProperties props;
        if (!GetOrComputeBRepProperties(ref, BRepPropRequest::SolidMassProps, props, isInterrupted, err))
            return false;
        if (props.m_entityType != IBRepEntity::EntityType::Solid || !props.m_hasSolidMassProps)
            {
            err = "iModel_volume rejected BRepEntity: entity is not a solid body.";
            return false;
            }
        outVolume = props.m_solidVolume;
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
        if (cv->GetBoundaryType() == CurveVector::BOUNDARY_TYPE_ParityRegion
            || cv->GetBoundaryType() == CurveVector::BOUNDARY_TYPE_UnionRegion)
            {
            Transform localToWorld, worldToLocal;
            DRange3d localRange;
            CurveVectorPtr localCv = cv->CloneInLocalCoordinates(
                LOCAL_COORDINATE_SCALE_UnitAxesAtLowerLeft, localToWorld, worldToLocal, localRange);
            if (localCv.IsValid() && std::fabs(localRange.high.z - localRange.low.z) <= 1.0e-7)
                {
                CurveVectorPtr reduced = CurveVector::ReduceToCCWAreas(*localCv);
                if (!reduced.IsValid() || reduced->empty())
                    {
                    outArea = 0.0;
                    return true;
                    }
                DPoint3d localCentroid;
                double localArea = 0.0;
                if (reduced->CentroidAreaXY(localCentroid, localArea))
                    {
                    outArea = std::fabs(localArea);
                    return true;
                    }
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
        BRepMassProperties props;
        if (!GetOrComputeBRepProperties(ref, BRepPropRequest::SurfaceArea, props, isInterrupted, err))
            return false;
        if (props.m_entityType == IBRepEntity::EntityType::Solid && props.m_hasSolidMassProps)
            {
            outArea = props.m_solidArea;
            return true;
            }
        if (props.m_entityType == IBRepEntity::EntityType::Sheet && props.m_hasSheetArea)
            {
            outArea = props.m_sheetArea;
            return true;
            }
        err = "iModel_surface_area requires a BRep solid or sheet body.";
        return false;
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

bool NativeIsOgc(PreparedGeometry const& input, bool& outIsOgc, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    outIsOgc = false;
    if (input.m_value.m_isEmpty)
        {
        outIsOgc = true;
        return true;
        }

    bvector<ResolvedEntryRef> refs;
    if (!CollectResolvedEntries(input, refs, isInterrupted, err))
        return false;

    for (ResolvedEntryRef const& ref : refs)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        EntryKind const kind = ref.m_entry->m_source->m_kind;
        if (kind == EntryKind::Point
            || kind == EntryKind::MultiPoint
            || kind == EntryKind::LineString
            || kind == EntryKind::Polygon)
            continue;
        if (kind == EntryKind::CurveVector)
            {
            IGeometryPtr g = ref.m_entry->GetGeometry();
            CurveVectorPtr cv = g.IsValid() ? g->GetAsCurveVector() : nullptr;
            OgcType inferred = OgcType::None;
            if (cv.IsValid() && InferLinearCurveVectorOgcType(*cv, inferred))
                continue;
            }
        return true;
        }

    outIsOgc = true;
    return true;
    }

bool NativeEntryCount(PreparedGeometry const& input, size_t& outCount, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    outCount = 0;
    if (input.m_value.m_isEmpty)
        return true;

    bvector<ResolvedEntryRef> refs;
    if (!CollectResolvedEntries(input, refs, isInterrupted, err))
        return false;

    outCount = refs.size();
    return true;
    }

bool NativeCanFootprint(PreparedGeometry const& input, bool& outCanFootprint, InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    outCanFootprint = false;
    if (input.m_value.m_isEmpty)
        {
        outCanFootprint = true;
        return true;
        }

    bvector<ResolvedEntryRef> refs;
    if (!CollectResolvedEntries(input, refs, isInterrupted, err))
        return false;

    for (ResolvedEntryRef const& ref : refs)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        EntryKind const kind = ref.m_entry->m_source->m_kind;
        if (kind == EntryKind::Polyface
            || kind == EntryKind::SolidPrimitive
            || kind == EntryKind::BsplineSurface
            || kind == EntryKind::BRepEntity
            || kind == EntryKind::Polygon)
            continue;
        if (kind == EntryKind::CurveVector)
            {
            IGeometryPtr g = ref.m_entry->GetGeometry();
            CurveVectorPtr cv = g.IsValid() ? g->GetAsCurveVector() : nullptr;
            if (!cv.IsValid())
                return true;
            auto const bt = cv->GetBoundaryType();
            if (bt == CurveVector::BOUNDARY_TYPE_Outer
                || bt == CurveVector::BOUNDARY_TYPE_Inner
                || bt == CurveVector::BOUNDARY_TYPE_ParityRegion
                || bt == CurveVector::BOUNDARY_TYPE_UnionRegion)
                continue;
            return true;
            }
        return true;
        }

    outCanFootprint = true;
    return true;
    }

//=======================================================================================
// Explicit-Tolerance Mixed-Geometry 3D Representation & Distance
//=======================================================================================
struct General3dPolyline
{
    bvector<DPoint3d> m_points;
    DRange3d          m_box = DRange3d::NullRange();
};

struct SharedRangeTreeHolder
{
    PolyfaceIndexedHeapRangeTreePtr m_tree;
};

struct General3dMesh
{
    PolyfaceHeaderPtr                      m_mesh;
    std::shared_ptr<SharedRangeTreeHolder> m_sharedTree;
    PolyfaceIndexedHeapRangeTree*          m_borrowedTree = nullptr;
    Transform                              m_meshToWorld = Transform::FromIdentity();
    Transform                              m_worldToMesh = Transform::FromIdentity();
    double                                 m_distScale = 1.0;
    DRange3d                               m_box = DRange3d::NullRange();
    bool                                   m_isClosedSolid = false;

    PolyfaceIndexedHeapRangeTree* GetOrBuildTree() const
        {
        if (m_borrowedTree != nullptr)
            return m_borrowedTree;
        if (m_sharedTree != nullptr)
            {
            if (!m_sharedTree->m_tree.IsValid() && m_mesh.IsValid())
                m_sharedTree->m_tree = PolyfaceIndexedHeapRangeTree::CreateForPolyface(*m_mesh, true, true, true);
            return m_sharedTree->m_tree.get();
            }
        return nullptr;
        }
};

struct General3dGeometrySet
{
    GeometryFrame              m_frame;
    bvector<DPoint3d>          m_points;
    bvector<General3dPolyline> m_polylines;
    bvector<General3dMesh>     m_meshes;

    bool IsEmpty() const {return m_points.empty() && m_polylines.empty() && m_meshes.empty();}
};

static void CollectStrokedCurveVectorPrimitives(
    CurveVectorCR cv,
    bvector<DPoint3d>& outPoints,
    bvector<General3dPolyline>& outPolylines)
    {
    for (ICurvePrimitivePtr const& prim : cv)
        {
        if (!prim.IsValid())
            continue;
        auto const pt = prim->GetCurvePrimitiveType();
        if (pt == ICurvePrimitive::CURVE_PRIMITIVE_TYPE_CurveVector)
            {
            auto child = prim->GetChildCurveVectorCP();
            if (child != nullptr)
                CollectStrokedCurveVectorPrimitives(*child, outPoints, outPolylines);
            continue;
            }
        if (pt == ICurvePrimitive::CURVE_PRIMITIVE_TYPE_PointString)
            {
            auto pts = prim->GetPointStringCP();
            if (pts != nullptr)
                {
                for (DPoint3dCR p : *pts)
                    outPoints.push_back(p);
                }
            continue;
            }
        bvector<DPoint3d> segPts;
        if (TryExtractLineStringPoints(*prim, segPts))
            {
            if (segPts.size() == 1)
                outPoints.push_back(segPts[0]);
            else if (segPts.size() >= 2)
                {
                General3dPolyline pl;
                pl.m_box = DRange3d::NullRange();
                for (DPoint3dCR p : segPts)
                    pl.m_box.Extend(p);
                pl.m_points = std::move(segPts);
                outPolylines.push_back(std::move(pl));
                }
            }
        }
    }

bool PrepareGeneral3dGeometry(
    PreparedGeometry const& input,
    double chordTolerance,
    bool skipNonMathematical,
    General3dGeometrySetPtr& outSet,
    bool& outHasAnyMath,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    outSet.reset();
    outHasAnyMath = false;

    if (!IsFinitePositive(chordTolerance))
        {
        err = "Mixed-geometry 3D distance requires a finite positive chordTolerance.";
        return false;
        }

    auto result = std::make_shared<General3dGeometrySet>();
    result->m_frame = input.m_value.m_frame;

    if (input.m_value.m_isEmpty)
        {
        outSet = std::move(result);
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

    size_t totalVertices = 0;
    auto pushWorldMesh = [&](PolyfaceHeaderPtr mesh, bool isClosedSolid) -> bool
        {
        if (!mesh.IsValid() || mesh->GetPointCount() == 0)
            return true;
        totalVertices += mesh->GetPointCount();
        if (totalVertices > kMaxFacetCount * 3)
            {
            err = "Mixed-geometry 3D tessellation exceeds vertex budget; increase chordTolerance.";
            return false;
            }
        General3dMesh gm;
        gm.m_box = mesh->PointRange();
        if (gm.m_box.IsNull())
            return true;
        gm.m_mesh = std::move(mesh);
        gm.m_sharedTree = std::make_shared<SharedRangeTreeHolder>();
        gm.m_isClosedSolid = isClosedSolid;
        result->m_meshes.push_back(std::move(gm));
        return true;
        };

    // Per-call cache of part-local tessellations keyed by (PreparedEntry*, quantized localChordTol)
    // so multi-instance GeometryPart assemblies with rigid-scale placements facet once and share one BVH.
    struct PartTessKey
        {
        PreparedEntry const* m_entry = nullptr;
        uint64_t             m_tolBits = 0;
        bool operator==(PartTessKey const& o) const {return m_entry == o.m_entry && m_tolBits == o.m_tolBits;}
        };
    struct PartTessKeyHash
        {
        size_t operator()(PartTessKey const& k) const noexcept
            {
            uint64_t const p = reinterpret_cast< uintptr_t >(k.m_entry);
            return static_cast<size_t>(p ^ (k.m_tolBits * 0x9e3779b97f4a7c15ULL + (p << 6) + (p >> 2)));
            }
        };
    struct CachedLocalMeshTess
        {
        PolyfaceHeaderPtr                      m_localMesh;
        std::shared_ptr<SharedRangeTreeHolder> m_sharedTree;
        DRange3d                               m_localRange = DRange3d::NullRange();
        bool                                   m_isClosedSolid = false;
        };
    std::unordered_map<PartTessKey, CachedLocalMeshTess, PartTessKeyHash> partMeshCache;

    auto doubleBits = [](double v) -> uint64_t
        {
        uint64_t b = 0;
        std::memcpy(&b, &v, sizeof(b));
        return b;
        };

    auto tryGetRigidPartTransform = [](ResolvedEntryRef const& ref, Transform& outWorldToLocal, double& outScale) -> bool
        {
        if (!ref.m_isPart || ref.m_transform.IsIdentity())
            {
            outWorldToLocal = Transform::FromIdentity();
            outScale = 1.0;
            return true;
            }
        RotMatrix cols;
        double signedScale = 1.0;
        if (!ref.m_transform.Matrix().IsRigidSignedScale(cols, signedScale) || std::fabs(signedScale) <= 1.0e-12)
            return false;
        if (!outWorldToLocal.InverseOf(ref.m_transform))
            return false;
        outScale = std::fabs(signedScale);
        return true;
        };

    auto pushInstancedLocalMesh = [&](
        PolyfaceHeaderPtr const& localMesh,
        DRange3dCR localBox,
        std::shared_ptr<SharedRangeTreeHolder> const& sharedTree,
        PolyfaceIndexedHeapRangeTree* borrowedTree,
        bool isClosedSolid,
        ResolvedEntryRef const& ref,
        bool countFullVertices) -> bool
        {
        if (!localMesh.IsValid() || localMesh->GetPointCount() == 0 || localBox.IsNull())
            return true;
        if (countFullVertices)
            {
            totalVertices += localMesh->GetPointCount();
            if (totalVertices > kMaxFacetCount * 3)
                {
                err = "Mixed-geometry 3D tessellation exceeds vertex budget; increase chordTolerance.";
                return false;
                }
            }
        Transform worldToMesh;
        double distScale = 1.0;
        if (tryGetRigidPartTransform(ref, worldToMesh, distScale))
            {
            General3dMesh gm;
            gm.m_mesh = localMesh;
            gm.m_sharedTree = sharedTree;
            gm.m_borrowedTree = borrowedTree;
            gm.m_meshToWorld = ref.m_isPart ? ref.m_transform : Transform::FromIdentity();
            gm.m_worldToMesh = worldToMesh;
            gm.m_distScale = distScale;
            if (!TransformRange3d(gm.m_meshToWorld, localBox, gm.m_box))
                return true;
            gm.m_isClosedSolid = isClosedSolid;
            result->m_meshes.push_back(std::move(gm));
            return true;
            }
        // General non-rigid shear/anisotropic transform: clone and transform to world space.
        PolyfaceHeaderPtr worldMesh = localMesh->Clone();
        if (!worldMesh.IsValid())
            return true;
        worldMesh->Transform(ref.m_transform);
        return pushWorldMesh(std::move(worldMesh), isClosedSolid);
        };

    for (ResolvedEntryRef const& ref : refs)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;

        EntryKind const kind = ref.m_entry->m_source->m_kind;
        if (kind == EntryKind::TextString || kind == EntryKind::Image)
            {
            if (skipNonMathematical)
                continue;
            err.Sprintf("Cannot evaluate non-mathematical %s entry.", EntryKindToString(kind));
            return false;
            }

        if (kind == EntryKind::Point || kind == EntryKind::MultiPoint || kind == EntryKind::LineString)
            {
            IGeometryPtr g = ref.m_entry->GetGeometry();
            if (!g.IsValid())
                continue;
            if (ref.m_isPart && !ref.m_transform.IsIdentity())
                {
                g = g->Clone();
                if (!g.IsValid() || !g->TryTransformInPlace(ref.m_transform))
                    continue;
                }
            if (kind == EntryKind::Point)
                {
                auto cp = g->GetAsICurvePrimitive();
                DPoint3d pt;
                if (cp.IsValid() && TryExtractSinglePoint(*cp, pt))
                    result->m_points.push_back(pt);
                }
            else if (kind == EntryKind::MultiPoint)
                {
                auto cp = g->GetAsICurvePrimitive();
                auto pts = cp.IsValid() ? cp->GetPointStringCP() : nullptr;
                if (pts != nullptr)
                    {
                    for (DPoint3dCR p : *pts)
                        result->m_points.push_back(p);
                    }
                }
            else if (kind == EntryKind::LineString)
                {
                if (g->GetGeometryType() == IGeometry::GeometryType::CurvePrimitive)
                    {
                    auto cp = g->GetAsICurvePrimitive();
                    bvector<DPoint3d> pts;
                    if (cp.IsValid() && TryExtractLineStringPoints(*cp, pts) && pts.size() >= 2)
                        {
                        General3dPolyline pl;
                        for (DPoint3dCR p : pts)
                            pl.m_box.Extend(p);
                        pl.m_points = std::move(pts);
                        result->m_polylines.push_back(std::move(pl));
                        }
                    }
                else if (g->GetGeometryType() == IGeometry::GeometryType::CurveVector)
                    {
                    auto cv = g->GetAsCurveVector();
                    if (cv.IsValid())
                        CollectStrokedCurveVectorPrimitives(*cv, result->m_points, result->m_polylines);
                    }
                }
            continue;
            }

        if (kind == EntryKind::CurvePrimitive)
            {
            IGeometryPtr g = ref.m_entry->GetGeometry();
            ICurvePrimitivePtr cp = g.IsValid() ? g->GetAsICurvePrimitive() : nullptr;
            if (!cp.IsValid())
                continue;
            CurveVectorPtr cv = CurveVector::Create(CurveVector::BOUNDARY_TYPE_Open);
            cv->push_back(cp->Clone());
            if (ref.m_isPart && !ref.m_transform.IsIdentity())
                cv = cv->Clone(ref.m_transform);
            if (!cv.IsValid())
                continue;
            DRange3d worldRange = DRange3d::NullRange();
            cv->GetRange(worldRange);
            double effectiveTol = chordTolerance;
            if (!ComputeEffectiveChordTolerance(chordTolerance, Transform::FromIdentity(), false, worldRange, false, effectiveTol, err))
                return false;
            IFacetOptionsPtr opts = IFacetOptions::CreateForCurves();
            opts->SetChordTolerance(effectiveTol);
            CurveVectorPtr stroked = cv->Stroke(*opts);
            if (stroked.IsValid())
                {
                totalVertices += CountCurveVectorPoints(*stroked);
                if (totalVertices > kMaxFacetCount * 3)
                    {
                    err = "Mixed-geometry 3D stroked curve exceeds vertex budget; increase chordTolerance.";
                    return false;
                    }
                CollectStrokedCurveVectorPrimitives(*stroked, result->m_points, result->m_polylines);
                }
            continue;
            }

        if (kind == EntryKind::Polygon || kind == EntryKind::CurveVector)
            {
            IGeometryPtr g = ref.m_entry->GetGeometry();
            CurveVectorPtr cv = g.IsValid() ? g->GetAsCurveVector() : nullptr;
            if (!cv.IsValid())
                continue;
            if (ref.m_isPart && !ref.m_transform.IsIdentity())
                cv = cv->Clone(ref.m_transform);
            if (!cv.IsValid())
                continue;

            DRange3d worldRange = DRange3d::NullRange();
            cv->GetRange(worldRange);
            if (!IsLinearCurveVector(*cv))
                {
                double effectiveTol = chordTolerance;
                if (!ComputeEffectiveChordTolerance(chordTolerance, Transform::FromIdentity(), false, worldRange, false, effectiveTol, err))
                    return false;
                IFacetOptionsPtr opts = IFacetOptions::CreateForCurves();
                opts->SetChordTolerance(effectiveTol);
                cv = cv->Stroke(*opts);
                if (!cv.IsValid())
                    continue;
                totalVertices += CountCurveVectorPoints(*cv);
                if (totalVertices > kMaxFacetCount * 3)
                    {
                    err = "Mixed-geometry 3D stroked curve exceeds vertex budget; increase chordTolerance.";
                    return false;
                    }
                }

            auto const bt = cv->GetBoundaryType();
            bool const isAreal = (bt == CurveVector::BOUNDARY_TYPE_Outer
                || bt == CurveVector::BOUNDARY_TYPE_Inner
                || bt == CurveVector::BOUNDARY_TYPE_ParityRegion
                || bt == CurveVector::BOUNDARY_TYPE_UnionRegion);
            if (isAreal)
                {
                IFacetOptionsPtr triOpts = createTriOpts(chordTolerance);
                PolyfaceHeaderPtr mesh;
                if (FacetRegionAtLocalOrigin(*cv, worldRange, *triOpts, mesh) && mesh.IsValid() && mesh->GetPointCount() > 0)
                    {
                    if (!pushWorldMesh(std::move(mesh), false))
                        return false;
                    continue;
                    }
                }
            CollectStrokedCurveVectorPrimitives(*cv, result->m_points, result->m_polylines);
            continue;
            }

        if (kind == EntryKind::Polyface)
            {
            PolyfaceHeaderPtr mesh = ref.m_entry->GetMesh();
            if (!mesh.IsValid() || mesh->GetPointCount() == 0)
                continue;
            if (mesh->IsTriangulated())
                {
                DRange3d const localRange = ref.m_entry->GetRange();
                bool const isClosed = mesh->IsClosedByEdgePairing();
                if (!pushInstancedLocalMesh(mesh, localRange, nullptr, ref.m_entry->GetOrBuildRangeTree(), isClosed, ref, true))
                    return false;
                continue;
                }
            PartTessKey const cacheKey{ ref.m_entry, 0ULL };
            auto cachedIt = partMeshCache.find(cacheKey);
            if (cachedIt == partMeshCache.end())
                {
                PolyfaceHeaderPtr triMesh = mesh->Clone();
                if (!triMesh.IsValid())
                    continue;
                triMesh->Triangulate();
                CachedLocalMeshTess entry;
                entry.m_localRange = triMesh->PointRange();
                entry.m_isClosedSolid = triMesh->IsClosedByEdgePairing();
                entry.m_localMesh = std::move(triMesh);
                entry.m_sharedTree = std::make_shared<SharedRangeTreeHolder>();
                cachedIt = partMeshCache.emplace(cacheKey, std::move(entry)).first;
                if (!pushInstancedLocalMesh(cachedIt->second.m_localMesh, cachedIt->second.m_localRange, cachedIt->second.m_sharedTree, nullptr, cachedIt->second.m_isClosedSolid, ref, true))
                    return false;
                }
            else
                {
                if (!pushInstancedLocalMesh(cachedIt->second.m_localMesh, cachedIt->second.m_localRange, cachedIt->second.m_sharedTree, nullptr, cachedIt->second.m_isClosedSolid, ref, false))
                    return false;
                }
            continue;
            }

        if (kind == EntryKind::SolidPrimitive)
            {
            IGeometryPtr g = ref.m_entry->GetGeometry();
            ISolidPrimitivePtr solid = g.IsValid() ? g->GetAsISolidPrimitive() : nullptr;
            if (!solid.IsValid())
                continue;
            DRange3d localRange = DRange3d::NullRange();
            g->TryGetRange(localRange);
            bool const hasCurves = solid->HasCurvedFaceOrEdge();
            double localTol = chordTolerance;
            if (!ComputeEffectiveChordTolerance(chordTolerance, ref.m_transform, ref.m_isPart, localRange, hasCurves, localTol, err))
                return false;
            PartTessKey const cacheKey{ ref.m_entry, hasCurves ? doubleBits(localTol) : 0ULL };
            auto cachedIt = partMeshCache.find(cacheKey);
            if (cachedIt == partMeshCache.end())
                {
                IFacetOptionsPtr opts = createTriOpts(localTol);
                PolyfaceHeaderPtr mesh;
                if (!FacetSolidPrimitiveAtLocalOrigin(*solid, localRange, *opts, true, mesh) || !mesh.IsValid() || mesh->GetPointCount() == 0)
                    continue;
                CachedLocalMeshTess entry;
                entry.m_localRange = mesh->PointRange();
                entry.m_isClosedSolid = solid->IsClosedVolume() && mesh->IsClosedByEdgePairing();
                entry.m_localMesh = std::move(mesh);
                entry.m_sharedTree = std::make_shared<SharedRangeTreeHolder>();
                cachedIt = partMeshCache.emplace(cacheKey, std::move(entry)).first;
                if (!pushInstancedLocalMesh(cachedIt->second.m_localMesh, cachedIt->second.m_localRange, cachedIt->second.m_sharedTree, nullptr, cachedIt->second.m_isClosedSolid, ref, true))
                    return false;
                }
            else
                {
                if (!pushInstancedLocalMesh(cachedIt->second.m_localMesh, cachedIt->second.m_localRange, cachedIt->second.m_sharedTree, nullptr, cachedIt->second.m_isClosedSolid, ref, false))
                    return false;
                }
            continue;
            }

        if (kind == EntryKind::BsplineSurface)
            {
            IGeometryPtr g = ref.m_entry->GetGeometry();
            MSBsplineSurfacePtr surf = g.IsValid() ? g->GetAsMSBsplineSurface() : nullptr;
            if (!surf.IsValid())
                continue;
            DRange3d localRange = DRange3d::NullRange();
            g->TryGetRange(localRange);
            double localTol = chordTolerance;
            if (!ComputeEffectiveChordTolerance(chordTolerance, ref.m_transform, ref.m_isPart, localRange, true, localTol, err))
                return false;
            PartTessKey const cacheKey{ ref.m_entry, doubleBits(localTol) };
            auto cachedIt = partMeshCache.find(cacheKey);
            if (cachedIt == partMeshCache.end())
                {
                IFacetOptionsPtr opts = createTriOpts(localTol);
                PolyfaceHeaderPtr mesh;
                if (!FacetSurfaceAtLocalOrigin(*surf, localRange, *opts, mesh) || !mesh.IsValid() || mesh->GetPointCount() == 0)
                    continue;
                CachedLocalMeshTess entry;
                entry.m_localRange = mesh->PointRange();
                entry.m_isClosedSolid = false;
                entry.m_localMesh = std::move(mesh);
                entry.m_sharedTree = std::make_shared<SharedRangeTreeHolder>();
                cachedIt = partMeshCache.emplace(cacheKey, std::move(entry)).first;
                if (!pushInstancedLocalMesh(cachedIt->second.m_localMesh, cachedIt->second.m_localRange, cachedIt->second.m_sharedTree, nullptr, false, ref, true))
                    return false;
                }
            else
                {
                if (!pushInstancedLocalMesh(cachedIt->second.m_localMesh, cachedIt->second.m_localRange, cachedIt->second.m_sharedTree, nullptr, false, ref, false))
                    return false;
                }
            continue;
            }

        if (kind == EntryKind::BRepEntity)
            {
            double effectiveTol = chordTolerance;
            if (!ComputeEffectiveChordTolerance(chordTolerance, Transform::FromIdentity(), false, ref.m_worldBox, true, effectiveTol, err))
                return false;
            IBRepEntityPtr entity;
            if (!RestoreBRepForEntry(ref, entity, err))
                {
                if (isInterrupted && isInterrupted())
                    return false;
                if (skipNonMathematical)
                    {
                    err.clear();
                    continue;
                    }
                return false;
                }
            if (!CheckInterrupt(isInterrupted, err))
                return false;
            IFacetOptionsPtr opts = createTriOpts(effectiveTol);
            PolyfaceHeaderPtr mesh;
            if (!FacetBRepAtLocalOrigin(*entity, ref.m_worldBox, *opts, true, true, mesh) || !mesh.IsValid() || mesh->GetPointCount() == 0)
                continue;
            bool const isClosed = (entity->GetEntityType() == IBRepEntity::EntityType::Solid) && mesh->IsClosedByEdgePairing();
            if (!pushWorldMesh(std::move(mesh), isClosed))
                return false;
            continue;
            }
        }

    outHasAnyMath = !result->IsEmpty();
    outSet = std::move(result);
    return true;
    }

static bool ComputePointToMeshDistance3d(
    DPoint3dCR worldPt,
    General3dMesh const& mesh,
    double maxCutoffOrNeg,
    double& outDist,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    if (!CheckInterrupt(isInterrupted, err))
        return false;

    DPoint3d localPt = worldPt;
    if (!mesh.m_worldToMesh.IsIdentity())
        mesh.m_worldToMesh.Multiply(localPt, worldPt);

    PolyfaceIndexedHeapRangeTree* tree = mesh.GetOrBuildTree();
    if (mesh.m_isClosedSolid)
        {
        bool inside = false;
        if (!IsPointStrictlyInsideClosedMesh(localPt, *mesh.m_mesh, tree, inside, isInterrupted, err))
            return false;
        if (inside)
            {
            outDist = 0.0;
            return true;
            }
        }

    PolyfaceVisitorPtr visitor = PolyfaceVisitor::Attach(*mesh.m_mesh, false);
    if (tree != nullptr && visitor.IsValid())
        {
        double localBest = DBL_MAX;
        double searchRadius = 0.0;
        if (maxCutoffOrNeg >= 0.0)
            {
            searchRadius = (maxCutoffOrNeg / mesh.m_distScale) + kGeomEps;
            }
        else
            {
            visitor->Reset();
            if (visitor->AdvanceToNextFace() && visitor->Point().size() >= 3)
                {
                DPoint3d seedClosest;
                auto const& fPts = visitor->Point();
                if (bsiPolygon_closestPoint(&seedClosest, fPts.data(), static_cast<int>(fPts.size()), &localPt) >= 0)
                    localBest = localPt.Distance(seedClosest);
                else
                    localBest = localPt.Distance(fPts[0]);
                if (localBest <= kGeomEps)
                    {
                    outDist = 0.0;
                    return true;
                    }
                searchRadius = localBest + kGeomEps;
                }
            }

        if (maxCutoffOrNeg >= 0.0 || localBest < DBL_MAX)
            {
            DRange3d const ptBox = DRange3d::From(localPt);
            bvector<size_t> hits;
            tree->CollectInRange(hits, ptBox, searchRadius);
            size_t facetOps = 0;
            for (size_t readIdx : hits)
                {
                if ((++facetOps & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                    return false;
                if (!visitor->MoveToFacetByReadIndex(readIdx))
                    continue;
                auto const& fPts = visitor->Point();
                if (fPts.size() < 3)
                    continue;
                DRange3d const fBox = DRange3d::From(fPts.data(), static_cast<int>(fPts.size()));
                if (BoxDistance3d(ptBox, fBox) >= localBest)
                    continue;
                DPoint3d closestPt;
                if (bsiPolygon_closestPoint(&closestPt, fPts.data(), static_cast<int>(fPts.size()), &localPt) >= 0)
                    {
                    double const d = localPt.Distance(closestPt);
                    if (d <= kGeomEps)
                        {
                        outDist = 0.0;
                        return true;
                        }
                    if (d < localBest)
                        localBest = d;
                    }
                }
            if (localBest < DBL_MAX)
                {
                double const worldDist = localBest * mesh.m_distScale;
                outDist = (worldDist <= kGeomEps) ? 0.0 : worldDist;
                return true;
                }
            outDist = (maxCutoffOrNeg >= 0.0) ? (maxCutoffOrNeg + 1.0) : DBL_MAX;
            return true;
            }
        }

    bvector<DPoint3d> ptLine = { localPt, localPt };
    DSegment3d seg;
    if (PolyfaceQuery::SearchClosestApproachToLinestring(*mesh.m_mesh, ptLine, seg))
        {
        double const worldDist = seg.Length() * mesh.m_distScale;
        outDist = (worldDist <= kGeomEps) ? 0.0 : worldDist;
        return true;
        }
    outDist = DBL_MAX;
    return true;
    }

static bool ComputePolylineToMeshDistance3d(
    General3dPolyline const& pl,
    General3dMesh const& mesh,
    double maxCutoffOrNeg,
    double& outDist,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    if (pl.m_points.empty())
        {
        outDist = DBL_MAX;
        return true;
        }

    bvector<DPoint3d> transformedPts;
    bvector<DPoint3d> const* evalPts = &pl.m_points;
    if (!mesh.m_worldToMesh.IsIdentity())
        {
        transformedPts.resize(pl.m_points.size());
        mesh.m_worldToMesh.Multiply(transformedPts.data(), pl.m_points.data(), static_cast<int>(pl.m_points.size()));
        evalPts = &transformedPts;
        }

    PolyfaceIndexedHeapRangeTree* tree = mesh.GetOrBuildTree();
    if (mesh.m_isClosedSolid)
        {
        bool inside = false;
        if (!IsPointStrictlyInsideClosedMesh(evalPts->front(), *mesh.m_mesh, tree, inside, isInterrupted, err))
            return false;
        if (inside)
            {
            outDist = 0.0;
            return true;
            }
        }

    PolyfaceVisitorPtr visitor = PolyfaceVisitor::Attach(*mesh.m_mesh, false);
    if (tree != nullptr && visitor.IsValid())
        {
        DRange3d const localMeshBox = mesh.m_mesh->PointRange();
        double localBest = DBL_MAX;
        if (maxCutoffOrNeg < 0.0)
            {
            visitor->Reset();
            if (visitor->AdvanceToNextFace() && visitor->Point().size() >= 3)
                {
                DPoint3d ptA, ptB;
                auto const& fPts = visitor->Point();
                if (bsiPolygon_closestApproachBetweenPolygonAndLineString(
                        ptA, ptB, fPts.data(), static_cast<int>(fPts.size()), evalPts->data(), static_cast<int>(evalPts->size())))
                    {
                    localBest = ptA.Distance(ptB);
                    if (localBest <= kGeomEps)
                        {
                        outDist = 0.0;
                        return true;
                        }
                    }
                }
            }

        double const localMaxCutoff = (maxCutoffOrNeg >= 0.0) ? (maxCutoffOrNeg / mesh.m_distScale) : -1.0;
        bvector<size_t> hits;
        size_t facetOps = 0;
        for (size_t i = 0; i + 1 < evalPts->size(); ++i)
            {
            if ((i & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                return false;
            DPoint3dCR p0 = (*evalPts)[i];
            DPoint3dCR p1 = (*evalPts)[i + 1];
            DRange3d const segBox = DRange3d::From(p0, p1);

            double activeRadius = localBest;
            if (localMaxCutoff >= 0.0 && localMaxCutoff < activeRadius)
                activeRadius = localMaxCutoff;
            if (activeRadius < DBL_MAX && BoxDistance3d(segBox, localMeshBox) > activeRadius + kGeomEps)
                continue;

            double const queryExpansion = (activeRadius < DBL_MAX) ? (activeRadius + kGeomEps) : 0.0;
            hits.clear();
            tree->CollectInRange(hits, segBox, queryExpansion);
            if (hits.empty())
                continue;

            double const segLen = p0.Distance(p1);
            bool const hasRay = (segLen > kGeomEps);
            DRay3d const ray = hasRay ? DRay3d::FromOriginAndTarget(p0, p1) : DRay3d();
            double const fracEps = hasRay ? (kGeomEps / segLen) : 0.0;
            DPoint3d const segPair[2] = { p0, p1 };

            for (size_t readIdx : hits)
                {
                if ((++facetOps & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                    return false;
                if (!visitor->MoveToFacetByReadIndex(readIdx))
                    continue;
                auto const& fPts = visitor->Point();
                if (fPts.size() < 3)
                    continue;
                DRange3d const fBox = DRange3d::From(fPts.data(), static_cast<int>(fPts.size()));
                if (BoxDistance3d(segBox, fBox) >= localBest)
                    continue;

                if (hasRay)
                    {
                    FacetLocationDetail detail;
                    if (visitor->TryDRay3dIntersectionToFacetLocationDetail(ray, detail)
                        && detail.a >= -fracEps && detail.a <= 1.0 + fracEps)
                        {
                        outDist = 0.0;
                        return true;
                        }
                    }

                DPoint3d ptA, ptB;
                if (bsiPolygon_closestApproachBetweenPolygonAndLineString(
                        ptA, ptB, fPts.data(), static_cast<int>(fPts.size()), segPair, 2))
                    {
                    double const d = ptA.Distance(ptB);
                    if (d <= kGeomEps)
                        {
                        outDist = 0.0;
                        return true;
                        }
                    if (d < localBest)
                        localBest = d;
                    }
                }
            }

        if (localBest < DBL_MAX)
            {
            double const worldDist = localBest * mesh.m_distScale;
            outDist = (worldDist <= kGeomEps) ? 0.0 : worldDist;
            return true;
            }
        if (maxCutoffOrNeg >= 0.0)
            {
            outDist = maxCutoffOrNeg + 1.0;
            return true;
            }
        }

    if (visitor.IsValid())
        {
        size_t rayHits = 0;
        for (size_t i = 0; i + 1 < evalPts->size(); ++i)
            {
            if ((i & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                return false;
            DPoint3dCR p0 = (*evalPts)[i];
            DPoint3dCR p1 = (*evalPts)[i + 1];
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
    if (PolyfaceQuery::SearchClosestApproachToLinestring(*mesh.m_mesh, *evalPts, seg))
        {
        double const worldDist = seg.Length() * mesh.m_distScale;
        outDist = (worldDist <= kGeomEps) ? 0.0 : worldDist;
        return true;
        }
    outDist = DBL_MAX;
    return true;
    }

static bool ComputeMeshToMeshDistance3d(
    General3dMesh const& meshA,
    General3dMesh const& meshB,
    double maxCutoffOrNeg,
    double& outDist,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    if (!CheckInterrupt(isInterrupted, err))
        return false;

    PolyfaceHeaderPtr evalA = meshA.m_mesh;
    PolyfaceHeaderPtr evalB = meshB.m_mesh;
    PolyfaceIndexedHeapRangeTree* evalTreeA = meshA.GetOrBuildTree();
    PolyfaceIndexedHeapRangeTree* evalTreeB = meshB.GetOrBuildTree();
    PolyfaceIndexedHeapRangeTreePtr tempTreeA, tempTreeB;
    double distScale = 1.0;

    if (meshA.m_meshToWorld.IsIdentity() && meshB.m_meshToWorld.IsIdentity())
        {
        // Both already in world space; reuse both cached range trees directly.
        }
    else if (evalTreeA != nullptr)
        {
        Transform const bToA = Transform::FromProduct(meshA.m_worldToMesh, meshB.m_meshToWorld);
        if (!bToA.IsIdentity())
            {
            evalB = meshB.m_mesh->Clone();
            evalB->Transform(bToA);
            evalTreeB = nullptr;
            }
        distScale = meshA.m_distScale;
        }
    else if (evalTreeB != nullptr)
        {
        Transform const aToB = Transform::FromProduct(meshB.m_worldToMesh, meshA.m_meshToWorld);
        if (!aToB.IsIdentity())
            {
            evalA = meshA.m_mesh->Clone();
            evalA->Transform(aToB);
            evalTreeA = nullptr;
            }
        distScale = meshB.m_distScale;
        }
    else
        {
        if (!meshA.m_meshToWorld.IsIdentity()) { evalA = meshA.m_mesh->Clone(); evalA->Transform(meshA.m_meshToWorld); }
        if (!meshB.m_meshToWorld.IsIdentity()) { evalB = meshB.m_mesh->Clone(); evalB->Transform(meshB.m_meshToWorld); }
        }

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

    if (evalTreeA != nullptr && evalTreeB != nullptr)
        {
        bvector<DSegment3dSizeSize> segs;
        if (PolyfaceQuery::SearchIntersectionSegments(*evalA, *evalB, *evalTreeA, *evalTreeB, segs)
            && HasTransverseIntersectionSegment(segs))
            {
            outDist = 0.0;
            return true;
            }
        }

    if (meshB.m_isClosedSolid)
        {
        bvector<DPoint3d> repsA;
        if (!CollectConnectedShellRepresentatives(*evalA, repsA, isInterrupted, err))
            return false;
        for (DPoint3dCR pt : repsA)
            {
            bool inside = false;
            if (!IsPointStrictlyInsideClosedMesh(pt, *evalB, evalTreeB, inside, isInterrupted, err))
                return false;
            if (inside)
                {
                outDist = 0.0;
                return true;
                }
            }
        }

    if (meshA.m_isClosedSolid)
        {
        bvector<DPoint3d> repsB;
        if (!CollectConnectedShellRepresentatives(*evalB, repsB, isInterrupted, err))
            return false;
        for (DPoint3dCR pt : repsB)
            {
            bool inside = false;
            if (!IsPointStrictlyInsideClosedMesh(pt, *evalA, evalTreeA, inside, isInterrupted, err))
                return false;
            if (inside)
                {
                outDist = 0.0;
                return true;
                }
            }
        }

    if (!CheckInterrupt(isInterrupted, err))
        return false;

    double localCutoff = 0.0;
    if (maxCutoffOrNeg >= 0.0)
        localCutoff = std::max((maxCutoffOrNeg / distScale) + kGeomEps, kGeomEps);

    DSegment3d closestSeg;
    if (!PolyfaceQuery::SearchClosestApproach(*evalA, *evalB, localCutoff, closestSeg, evalTreeA, evalTreeB))
        {
        if (maxCutoffOrNeg >= 0.0)
            {
            outDist = maxCutoffOrNeg + 1.0;
            return true;
            }
        outDist = DBL_MAX;
        return true;
        }

    double const d = closestSeg.Length() * distScale;
    outDist = (d <= kGeomEps) ? 0.0 : d;
    return true;
    }

bool ComputeGeneral3dDistance(
    General3dGeometrySet const& a,
    General3dGeometrySet const& b,
    double maxCutoffOrNeg,
    std::optional<double>& outDist,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    outDist.reset();
    if (!ValidateSameFrame(a.m_frame, b.m_frame, err))
        return false;
    if (a.IsEmpty() || b.IsEmpty())
        return true;

    double best = DBL_MAX;
    auto currentCutoff = [&]() -> double
        {
        if (best < DBL_MAX)
            return (maxCutoffOrNeg >= 0.0) ? std::min(maxCutoffOrNeg, best) : best;
        return maxCutoffOrNeg;
        };
    auto canPruneBox = [&](DRange3dCR boxA, DRange3dCR boxB) -> bool
        {
        double const lb = BoxDistance3d(boxA, boxB);
        if (lb >= best)
            return true;
        if (maxCutoffOrNeg >= 0.0 && lb > maxCutoffOrNeg + kGeomEps)
            return true;
        return false;
        };

    // 1. Point vs Point
    for (size_t i = 0; i < a.m_points.size(); ++i)
        {
        if ((i & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
            return false;
        for (DPoint3dCR pb : b.m_points)
            {
            double const d = a.m_points[i].Distance(pb);
            if (d <= kGeomEps) { outDist = 0.0; return true; }
            if (d < best) best = d;
            }
        }

    // 2. Point vs Polyline (both directions)
    auto evalPointsVsPolylines = [&](bvector<DPoint3d> const& pts, bvector<General3dPolyline> const& pls) -> bool
        {
        for (DPoint3dCR p : pts)
            {
            DRange3d const pBox = DRange3d::From(p);
            for (General3dPolyline const& pl : pls)
                {
                if (canPruneBox(pBox, pl.m_box))
                    continue;
                for (size_t i = 0; i + 1 < pl.m_points.size(); ++i)
                    {
                    if ((i & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                        return false;
                    double const d = PointToSegmentDistance3d(p, pl.m_points[i], pl.m_points[i + 1]);
                    if (d <= kGeomEps) { best = 0.0; return true; }
                    if (d < best) best = d;
                    }
                }
            }
        return true;
        };
    if (!evalPointsVsPolylines(a.m_points, b.m_polylines) || !evalPointsVsPolylines(b.m_points, a.m_polylines))
        return false;
    if (best <= kGeomEps) { outDist = 0.0; return true; }

    // 3. Polyline vs Polyline
    size_t segOps = 0;
    for (General3dPolyline const& pla : a.m_polylines)
        {
        for (General3dPolyline const& plb : b.m_polylines)
            {
            if (canPruneBox(pla.m_box, plb.m_box))
                continue;
            for (size_t i = 0; i + 1 < pla.m_points.size(); ++i)
                {
                for (size_t j = 0; j + 1 < plb.m_points.size(); ++j)
                    {
                    if ((++segOps & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                        return false;
                    double const d = SegmentToSegmentDistance3d(pla.m_points[i], pla.m_points[i + 1], plb.m_points[j], plb.m_points[j + 1]);
                    if (d <= kGeomEps) { outDist = 0.0; return true; }
                    if (d < best) best = d;
                    }
                }
            }
        }

    // 4. Point vs Mesh (both directions)
    auto evalPointsVsMeshes = [&](bvector<DPoint3d> const& pts, bvector<General3dMesh> const& meshes) -> bool
        {
        for (DPoint3dCR p : pts)
            {
            DRange3d const pBox = DRange3d::From(p);
            for (General3dMesh const& m : meshes)
                {
                if (canPruneBox(pBox, m.m_box))
                    continue;
                double d = DBL_MAX;
                if (!ComputePointToMeshDistance3d(p, m, currentCutoff(), d, isInterrupted, err))
                    return false;
                if (d <= kGeomEps) { best = 0.0; return true; }
                if (d < best) best = d;
                }
            }
        return true;
        };
    if (!evalPointsVsMeshes(a.m_points, b.m_meshes) || !evalPointsVsMeshes(b.m_points, a.m_meshes))
        return false;
    if (best <= kGeomEps) { outDist = 0.0; return true; }

    // 5. Polyline vs Mesh (both directions)
    auto evalPolylinesVsMeshes = [&](bvector<General3dPolyline> const& pls, bvector<General3dMesh> const& meshes) -> bool
        {
        for (General3dPolyline const& pl : pls)
            {
            for (General3dMesh const& m : meshes)
                {
                if (canPruneBox(pl.m_box, m.m_box))
                    continue;
                double d = DBL_MAX;
                if (!ComputePolylineToMeshDistance3d(pl, m, currentCutoff(), d, isInterrupted, err))
                    return false;
                if (d <= kGeomEps) { best = 0.0; return true; }
                if (d < best) best = d;
                }
            }
        return true;
        };
    if (!evalPolylinesVsMeshes(a.m_polylines, b.m_meshes) || !evalPolylinesVsMeshes(b.m_polylines, a.m_meshes))
        return false;
    if (best <= kGeomEps) { outDist = 0.0; return true; }

    // 6. Mesh vs Mesh
    for (General3dMesh const& ma : a.m_meshes)
        {
        for (General3dMesh const& mb : b.m_meshes)
            {
            if (canPruneBox(ma.m_box, mb.m_box))
                continue;
            double d = DBL_MAX;
            if (!ComputeMeshToMeshDistance3d(ma, mb, currentCutoff(), d, isInterrupted, err))
                return false;
            if (d <= kGeomEps) { outDist = 0.0; return true; }
            if (d < best) best = d;
            }
        }

    if (best < DBL_MAX)
        outDist = (best <= kGeomEps) ? 0.0 : best;
    return true;
    }

} // namespace GeometryQuery

END_BENTLEY_DGN_NAMESPACE
