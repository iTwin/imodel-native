/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include "DgnPlatformInternal.h"
#include "GeometryQueryOpsInternal.h"
#include <Geom/capi/polygon3d_capi.h>
#include <algorithm>
#include <cstring>
#include <limits>
#include <unordered_map>
#include <unordered_set>

BEGIN_BENTLEY_DGN_NAMESPACE

namespace GeometryQuery {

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
    size_t& m_setBytes;

    explicit SharedRangeTreeHolder(size_t& setBytes) : m_setBytes(setBytes) {}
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
                {
                m_sharedTree->m_tree = PolyfaceIndexedHeapRangeTree::CreateForPolyface(*m_mesh, true, true, true);
                if (m_sharedTree->m_tree.IsValid())
                    m_sharedTree->m_setBytes += EstimateRangeTreeBytes(*m_sharedTree->m_tree);
                }
            return m_sharedTree->m_tree.get();
            }
        return nullptr;
        }
};

struct General3dGeometrySet : NonCopyableClass
{
    GeometryFrame              m_frame;
    double                     m_chordTolerance = 0.0;
    size_t                     m_bytes = 0;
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
    result->m_chordTolerance = chordTolerance;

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
        gm.m_sharedTree = std::make_shared<SharedRangeTreeHolder>(result->m_bytes);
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
        if (!ref.m_transform.Matrix().IsRigidSignedScale(cols, signedScale) || std::fabs(signedScale) <= Tolerance::Scale)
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
            continue;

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
                entry.m_sharedTree = std::make_shared<SharedRangeTreeHolder>(result->m_bytes);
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
                entry.m_sharedTree = std::make_shared<SharedRangeTreeHolder>(result->m_bytes);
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
                entry.m_sharedTree = std::make_shared<SharedRangeTreeHolder>(result->m_bytes);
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
                return false;
            if (!CheckInterrupt(isInterrupted, err))
                return false;
            IFacetOptionsPtr opts = createTriOpts(effectiveTol);
            PolyfaceHeaderPtr mesh;
            if (!FacetBRepAtLocalOrigin(*entity, ref.m_worldBox, *opts, true, true, mesh) || !mesh.IsValid() || mesh->GetPointCount() == 0)
                {
                err = "Failed to tessellate BRepEntity for mixed-geometry 3D distance.";
                return false;
                }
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
            searchRadius = (maxCutoffOrNeg / mesh.m_distScale) + Tolerance::Distance;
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
                if (localBest <= Tolerance::Distance)
                    {
                    outDist = 0.0;
                    return true;
                    }
                searchRadius = localBest + Tolerance::Distance;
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
                    if (d <= Tolerance::Distance)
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
                outDist = (worldDist <= Tolerance::Distance) ? 0.0 : worldDist;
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
        outDist = (worldDist <= Tolerance::Distance) ? 0.0 : worldDist;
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
                    if (localBest <= Tolerance::Distance)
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
            if (activeRadius < DBL_MAX && BoxDistance3d(segBox, localMeshBox) > activeRadius + Tolerance::Distance)
                continue;

            double const queryExpansion = (activeRadius < DBL_MAX) ? (activeRadius + Tolerance::Distance) : 0.0;
            hits.clear();
            tree->CollectInRange(hits, segBox, queryExpansion);
            if (hits.empty())
                continue;

            double const segLen = p0.Distance(p1);
            bool const hasRay = (segLen > Tolerance::Distance);
            DRay3d const ray = hasRay ? DRay3d::FromOriginAndTarget(p0, p1) : DRay3d();
            double const fracEps = hasRay ? (Tolerance::Fraction(segLen)) : 0.0;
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
                    if (d <= Tolerance::Distance)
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
            outDist = (worldDist <= Tolerance::Distance) ? 0.0 : worldDist;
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
    if (PolyfaceQuery::SearchClosestApproachToLinestring(*mesh.m_mesh, *evalPts, seg))
        {
        double const worldDist = seg.Length() * mesh.m_distScale;
        outDist = (worldDist <= Tolerance::Distance) ? 0.0 : worldDist;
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
    PolyfaceIndexedHeapRangeTreePtr tempTreeA, tempTreeB;
    double distScale = 1.0;

    if (!meshA.m_meshToWorld.IsIdentity() || !meshB.m_meshToWorld.IsIdentity())
        {
        // Prepared meshes have rigid-scale placements. Keep the larger tree in its own
        // frame rather than rebuilding it for every small facet group in the other set.
        bool const keepA = evalA->GetPointIndexCount() >= evalB->GetPointIndexCount();
        auto const& fixed = keepA ? meshA : meshB;
        auto const& moving = keepA ? meshB : meshA;
        Transform const relative = Transform::FromProduct(fixed.m_worldToMesh, moving.m_meshToWorld);
        if (!relative.IsIdentity())
            {
            auto& transformed = keepA ? evalB : evalA;
            transformed = moving.m_mesh->Clone();
            if (!transformed.IsValid())
                {
                err = "Failed to clone mesh for mixed-geometry 3D distance.";
                return false;
                }
            transformed->Transform(relative);
            }
        distScale = fixed.m_distScale;
        }

    auto* evalTreeA = evalA.get() == meshA.m_mesh.get() ? meshA.GetOrBuildTree() : nullptr;
    auto* evalTreeB = evalB.get() == meshB.m_mesh.get() ? meshB.GetOrBuildTree() : nullptr;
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

    bool const mayOverlap = meshA.m_box.IntersectsWith(meshB.m_box);
    if (mayOverlap && evalTreeA != nullptr && evalTreeB != nullptr)
        {
        bvector<DSegment3dSizeSize> segs;
        if (PolyfaceQuery::SearchIntersectionSegments(*evalA, *evalB, *evalTreeA, *evalTreeB, segs)
            && HasTransverseIntersectionSegment(segs))
            {
            outDist = 0.0;
            return true;
            }
        }

    if (mayOverlap && meshB.m_isClosedSolid)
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

    if (mayOverlap && meshA.m_isClosedSolid)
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
        localCutoff = std::max((maxCutoffOrNeg / distScale) + Tolerance::Distance, Tolerance::Distance);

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
    outDist = (d <= Tolerance::Distance) ? 0.0 : d;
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
        if (maxCutoffOrNeg >= 0.0 && lb > maxCutoffOrNeg + Tolerance::Distance)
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
            if (d <= Tolerance::Distance) { outDist = 0.0; return true; }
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
                    if (d <= Tolerance::Distance) { best = 0.0; return true; }
                    if (d < best) best = d;
                    }
                }
            }
        return true;
        };
    if (!evalPointsVsPolylines(a.m_points, b.m_polylines) || !evalPointsVsPolylines(b.m_points, a.m_polylines))
        return false;
    if (best <= Tolerance::Distance) { outDist = 0.0; return true; }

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
                    if (d <= Tolerance::Distance) { outDist = 0.0; return true; }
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
                if (d <= Tolerance::Distance) { best = 0.0; return true; }
                if (d < best) best = d;
                }
            }
        return true;
        };
    if (!evalPointsVsMeshes(a.m_points, b.m_meshes) || !evalPointsVsMeshes(b.m_points, a.m_meshes))
        return false;
    if (best <= Tolerance::Distance) { outDist = 0.0; return true; }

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
                if (d <= Tolerance::Distance) { best = 0.0; return true; }
                if (d < best) best = d;
                }
            }
        return true;
        };
    if (!evalPolylinesVsMeshes(a.m_polylines, b.m_meshes) || !evalPolylinesVsMeshes(b.m_polylines, a.m_meshes))
        return false;
    if (best <= Tolerance::Distance) { outDist = 0.0; return true; }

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
            if (d <= Tolerance::Distance) { outDist = 0.0; return true; }
            if (d < best) best = d;
            }
        }

    if (best < DBL_MAX)
        outDist = (best <= Tolerance::Distance) ? 0.0 : best;
    return true;
    }

static bool ValidateGeneral3dInput(PreparedGeometry const& geom, Utf8StringR err)
    {
    if (geom.m_value.m_frame.m_kind == FrameKind::ModelLocal2d)
        {
        err = "Mixed-geometry 3D distance requires 3D geometry (cannot evaluate 2D model frames).";
        return false;
        }
    if (!geom.m_value.m_isEmpty && geom.m_value.m_coordDim == 2)
        {
        err = "Mixed-geometry 3D distance requires 3D geometry (2D OGC geometry has no Z coordinate).";
        return false;
        }
    return true;
    }

static size_t EstimateGeneral3dSetBytes(General3dGeometrySet const& set)
    {
    size_t bytes = sizeof(set) + set.m_points.capacity() * sizeof(DPoint3d)
        + set.m_polylines.capacity() * sizeof(General3dPolyline) + set.m_meshes.capacity() * sizeof(General3dMesh);
    for (General3dPolyline const& pl : set.m_polylines)
        bytes += pl.m_points.capacity() * sizeof(DPoint3d);
    // Instanced meshes share one holder. Borrowed meshes are charged by PreparedEntry.
    std::unordered_set<SharedRangeTreeHolder const*> seen;
    for (General3dMesh const& m : set.m_meshes)
        if (m.m_sharedTree && seen.insert(m.m_sharedTree.get()).second)
            bytes += sizeof(SharedRangeTreeHolder) + EstimateMeshBytes(*m.m_mesh);
    return bytes;
    }

size_t PreparedGeometry::GetGeneral3dCacheBytes() const
    {
    return m_general3dCache ? m_general3dCache->m_bytes : 0;
    }

static bool GetOrPrepareGeneral3dGeometry(
    PreparedGeometry const& input,
    double chordTolerance,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    if (input.m_general3dCache && input.m_general3dCache->m_chordTolerance == chordTolerance)
        return true;

    General3dGeometrySetPtr prepared;
    bool hasMath = false;
    if (!PrepareGeneral3dGeometry(input, chordTolerance, prepared, hasMath, isInterrupted, err))
        return false;

    if (input.m_pendingCacheBytes)
        prepared->m_bytes = EstimateGeneral3dSetBytes(*prepared);
    input.m_general3dCache = std::move(prepared);
    return true;
    }

bool NativeGeneral3dDistance(
    PreparedGeometry const& a,
    PreparedGeometry const& b,
    double chordTolerance,
    double maxCutoffOrNeg,
    std::optional<double>& outDist,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    outDist.reset();
    if (!IsFinitePositive(chordTolerance))
        {
        err = "Mixed-geometry 3D distance requires a finite positive chordTolerance.";
        return false;
        }
    if (!ValidateSameFrame(a.m_value.m_frame, b.m_value.m_frame, err))
        return false;
    if (!ValidateGeneral3dInput(a, err) || !ValidateGeneral3dInput(b, err))
        return false;
    if (a.m_value.m_isEmpty || b.m_value.m_isEmpty)
        return true;

    if (!GetOrPrepareGeneral3dGeometry(a, chordTolerance, isInterrupted, err)
        || !GetOrPrepareGeneral3dGeometry(b, chordTolerance, isInterrupted, err))
        return false;

    return ComputeGeneral3dDistance(*a.m_general3dCache, *b.m_general3dCache, maxCutoffOrNeg, outDist, isInterrupted, err);
    }

bool NativeGeneral3dIntersects(
    PreparedGeometry const& a,
    PreparedGeometry const& b,
    double chordTolerance,
    bool& outResult,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    return NativeGeneral3dDWithin(a, b, 0.0, chordTolerance, outResult, isInterrupted, err);
    }

bool NativeGeneral3dDWithin(
    PreparedGeometry const& a,
    PreparedGeometry const& b,
    double maxDistance,
    double chordTolerance,
    bool& outResult,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    outResult = false;
    if (!IsFiniteNonNegative(maxDistance))
        {
        err = "iModel_3d_dwithin requires a finite nonnegative distance.";
        return false;
        }
    std::optional<double> dist;
    if (!NativeGeneral3dDistance(a, b, chordTolerance, maxDistance, dist, isInterrupted, err))
        return false;
    outResult = dist.has_value() && (*dist <= maxDistance + Tolerance::Distance);
    return true;
    }

} // namespace GeometryQuery

END_BENTLEY_DGN_NAMESPACE
