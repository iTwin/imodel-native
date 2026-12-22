/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include "DgnPlatformInternal.h"
#include "GeometryQueryOpsInternal.h"
#include "GeometryQueryReader.h"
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
    PreparedEntry const*                   m_sourceEntry = nullptr;
    PolyfaceIndexedHeapRangeTree*          m_borrowedTree = nullptr;
    Transform                              m_meshToWorld = Transform::FromIdentity();
    Transform                              m_worldToMesh = Transform::FromIdentity();
    double                                 m_distScale = 1.0;
    DRange3d                               m_box = DRange3d::NullRange();
    mutable int8_t                         m_closedSolidState = -1; // -1=unknown (lazy), 0=open, 1=closed

    bool IsClosedSolid() const
        {
        if (m_closedSolidState < 0)
            m_closedSolidState = (m_mesh.IsValid() && m_mesh->IsClosedByEdgePairing()) ? 1 : 0;
        return m_closedSolidState == 1;
        }

    // Exact check for whether localPt is strictly inside this mesh as a closed solid.
    // When closedness is unknown, runs a fast bidirectional 3-axis ray-parity pre-screen
    // first so open terrain/shell meshes avoid the O(E log E) IsClosedByEdgePairing() sort.
    bool ContainsPointIfClosed(
        DPoint3dCR localPt,
        DRange3dCR localMeshBox,
        PolyfaceIndexedHeapRangeTree* tree,
        bool& outInside,
        InterruptCheck const& isInterrupted,
        Utf8StringR err) const
        {
        outInside = false;
        if (!m_mesh.IsValid() || m_closedSolidState == 0 || !localMeshBox.IsContained(localPt))
            return true;
        if (m_closedSolidState == 1)
            return IsPointStrictlyInsideClosedMesh(localPt, *m_mesh, tree, outInside, isInterrupted, err, false);

        bool maybeInside = false;
        if (!IsPointStrictlyInsideClosedMesh(localPt, *m_mesh, tree, maybeInside, isInterrupted, err, true))
            return false;
        if (!maybeInside)
            return true;
        outInside = IsClosedSolid();
        return true;
        }

    PolyfaceIndexedHeapRangeTree* PeekTree() const
        {
        if (m_borrowedTree != nullptr)
            return m_borrowedTree;
        if (m_sourceEntry != nullptr)
            return m_sourceEntry->m_rangeTree.get();
        if (m_sharedTree != nullptr)
            return m_sharedTree->m_tree.get();
        return nullptr;
        }

    PolyfaceIndexedHeapRangeTree* GetOrBuildTree() const
        {
        if (m_borrowedTree != nullptr)
            return m_borrowedTree;
        if (m_sourceEntry != nullptr)
            return m_sourceEntry->GetOrBuildRangeTree();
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
    Utf8StringR err,
    GeometryStreamCursorReader* reader,
    DgnElementId elementId)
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
    auto pushWorldMesh = [&](PolyfaceHeaderPtr mesh, int8_t closedSolidState) -> bool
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
        gm.m_closedSolidState = closedSolidState;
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
        int8_t                                 m_closedSolidState = -1;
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
        PreparedEntry const* sourceEntry,
        int8_t closedSolidState,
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
            gm.m_sourceEntry = sourceEntry;
            gm.m_meshToWorld = ref.m_isPart ? ref.m_transform : Transform::FromIdentity();
            gm.m_worldToMesh = worldToMesh;
            gm.m_distScale = distScale;
            if (!TransformRange3d(gm.m_meshToWorld, localBox, gm.m_box))
                return true;
            gm.m_closedSolidState = closedSolidState;
            result->m_meshes.push_back(std::move(gm));
            return true;
            }
        // General non-rigid shear/anisotropic transform: clone and transform to world space.
        PolyfaceHeaderPtr worldMesh = localMesh->Clone();
        if (!worldMesh.IsValid())
            return true;
        worldMesh->Transform(ref.m_transform);
        return pushWorldMesh(std::move(worldMesh), closedSolidState);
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
                if (!pushInstancedLocalMesh(mesh, localRange, nullptr, ref.m_entry, -1, ref, true))
                    return false;
                continue;
                }
            PartTessKey const cacheKey{ ref.m_entry, 0ULL };
            auto cachedIt = partMeshCache.find(cacheKey);
            if (cachedIt == partMeshCache.end())
                {
                PolyfaceHeaderPtr triMesh = mesh->Clone();
                if (!triMesh.IsValid() || SUCCESS != triMesh->Triangulate())
                    {
                    err = "Failed to triangulate Polyface mesh for mixed-geometry distance.";
                    return false;
                    }
                CachedLocalMeshTess entry;
                entry.m_localRange = triMesh->PointRange();
                entry.m_closedSolidState = -1;
                entry.m_localMesh = std::move(triMesh);
                entry.m_sharedTree = std::make_shared<SharedRangeTreeHolder>(result->m_bytes);
                cachedIt = partMeshCache.emplace(cacheKey, std::move(entry)).first;
                if (!pushInstancedLocalMesh(cachedIt->second.m_localMesh, cachedIt->second.m_localRange, cachedIt->second.m_sharedTree, nullptr, cachedIt->second.m_closedSolidState, ref, true))
                    return false;
                }
            else
                {
                if (!pushInstancedLocalMesh(cachedIt->second.m_localMesh, cachedIt->second.m_localRange, cachedIt->second.m_sharedTree, nullptr, cachedIt->second.m_closedSolidState, ref, false))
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
                entry.m_closedSolidState = solid->IsClosedVolume() ? -1 : 0;
                entry.m_localMesh = std::move(mesh);
                entry.m_sharedTree = std::make_shared<SharedRangeTreeHolder>(result->m_bytes);
                cachedIt = partMeshCache.emplace(cacheKey, std::move(entry)).first;
                if (!pushInstancedLocalMesh(cachedIt->second.m_localMesh, cachedIt->second.m_localRange, cachedIt->second.m_sharedTree, nullptr, cachedIt->second.m_closedSolidState, ref, true))
                    return false;
                }
            else
                {
                if (!pushInstancedLocalMesh(cachedIt->second.m_localMesh, cachedIt->second.m_localRange, cachedIt->second.m_sharedTree, nullptr, cachedIt->second.m_closedSolidState, ref, false))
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
                entry.m_closedSolidState = 0;
                entry.m_localMesh = std::move(mesh);
                entry.m_sharedTree = std::make_shared<SharedRangeTreeHolder>(result->m_bytes);
                cachedIt = partMeshCache.emplace(cacheKey, std::move(entry)).first;
                if (!pushInstancedLocalMesh(cachedIt->second.m_localMesh, cachedIt->second.m_localRange, cachedIt->second.m_sharedTree, nullptr, 0, ref, true))
                    return false;
                }
            else
                {
                if (!pushInstancedLocalMesh(cachedIt->second.m_localMesh, cachedIt->second.m_localRange, cachedIt->second.m_sharedTree, nullptr, 0, ref, false))
                    return false;
                }
            continue;
            }

        if (kind == EntryKind::BRepEntity)
            {
            double effectiveTol = chordTolerance;
            if (!ComputeEffectiveChordTolerance(chordTolerance, Transform::FromIdentity(), false, ref.m_worldBox, true, effectiveTol, err))
                return false;
            auto const& path = ref.m_entry->m_source->m_entryPath;
            bool const cacheable = reader && elementId.IsValid() && !ref.m_isPart && !path.empty();
            int8_t closedState = -1;
            if (cacheable)
                {
                auto cached = reader->FindBRepFacets(elementId, path, effectiveTol, closedState);
                if (cached.IsValid())
                    {
                    if (!pushWorldMesh(std::move(cached), closedState))
                        return false;
                    continue;
                    }
                }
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
            closedState = (entity->GetEntityType() == IBRepEntity::EntityType::Solid) ? -1 : 0;
            if (cacheable)
                reader->CacheBRepFacets(elementId, path, effectiveTol, mesh, closedState);
            if (!pushWorldMesh(std::move(mesh), closedState))
                return false;
            continue;
            }
        }

    outHasAnyMath = !result->IsEmpty();
    outSet = std::move(result);
    return true;
    }

static bool CanScanDirectIndexedTriangles(PolyfaceQueryCR mesh)
    {
    if (mesh.GetMeshStyle() != MESH_ELM_STYLE_INDEXED_FACE_LOOPS)
        return false;
    uint32_t const numPerFace = mesh.GetNumPerFace();
    return (numPerFace == 3 || numPerFace == 0)
        && mesh.GetPointCP() != nullptr
        && mesh.GetPointIndexCP() != nullptr;
    }

static bool TryRayTriangleHitParam(
    DPoint3dCR orig,
    DVec3dCR dir,
    double dirMagSq,
    DPoint3dCR v0,
    DPoint3dCR v1,
    DPoint3dCR v2,
    double& outT)
    {
    DVec3d const e1 = DVec3d::FromStartEnd(v0, v1);
    DVec3d const e2 = DVec3d::FromStartEnd(v0, v2);
    DVec3d const h = DVec3d::FromCrossProduct(dir, e2);
    double const a = e1.DotProduct(h);
    if (a * a <= 1e-24 * dirMagSq * e1.MagnitudeSquared() * e2.MagnitudeSquared())
        return false;
    double const f = 1.0 / a;
    DVec3d const s = DVec3d::FromStartEnd(v0, orig);
    double const u = f * s.DotProduct(h);
    // Match the dimensionless edge snap used by PolyfaceVisitor::TryDRay3dIntersectionToFacetLocationDetail.
    constexpr double edgeSnap = 1.0e-12;
    if (u < -edgeSnap || u > 1.0 + edgeSnap)
        return false;
    DVec3d const q = DVec3d::FromCrossProduct(s, e1);
    double const v = f * dir.DotProduct(q);
    if (v < -edgeSnap || v > 1.0 + edgeSnap || u + v > 1.0 + edgeSnap)
        return false;
    outT = f * e2.DotProduct(q);
    return std::isfinite(outT);
    }

// Direct single-pass triangle scan over raw PolyfaceHeader point/index buffers,
// avoiding PolyfaceVisitor per-face vector copies on large meshes.
// Visitor returns: 0 = continue, 1 = stop early (success), -1 = abort with error.
template <typename Fn>
static bool ScanDirectIndexedTriangles(
    PolyfaceQueryCR mesh,
    InterruptCheck const& isInterrupted,
    Utf8StringR err,
    Fn&& onTri)
    {
    DPoint3dCP const pts = mesh.GetPointCP();
    size_t const nPts = mesh.GetPointCount();
    int32_t const* const idx = mesh.GetPointIndexCP();
    size_t const nIdx = mesh.GetPointIndexCount();
    uint32_t const numPerFace = mesh.GetNumPerFace();
    size_t faceOps = 0;

    if (numPerFace == 3)
        {
        for (size_t i = 0; i + 2 < nIdx; i += 3)
            {
            if ((++faceOps & 0x3ffu) == 0 && !CheckInterrupt(isInterrupted, err))
                return false;
            int32_t const i0 = std::abs(idx[i]) - 1;
            int32_t const i1 = std::abs(idx[i + 1]) - 1;
            int32_t const i2 = std::abs(idx[i + 2]) - 1;
            if (i0 < 0 || i1 < 0 || i2 < 0
                || static_cast<size_t>(i0) >= nPts
                || static_cast<size_t>(i1) >= nPts
                || static_cast<size_t>(i2) >= nPts)
                continue;
            int const status = onTri(pts[i0], pts[i1], pts[i2]);
            if (status < 0)
                return false;
            if (status > 0)
                return true;
            }
        return true;
        }

    size_t i = 0;
    while (i < nIdx)
        {
        while (i < nIdx && idx[i] == 0)
            ++i;
        size_t const start = i;
        while (i < nIdx && idx[i] != 0)
            ++i;
        size_t const faceLen = i - start;
        if (faceLen < 3)
            continue;
        if ((++faceOps & 0x3ffu) == 0 && !CheckInterrupt(isInterrupted, err))
            return false;
        int32_t const i0 = std::abs(idx[start]) - 1;
        if (i0 < 0 || static_cast<size_t>(i0) >= nPts)
            continue;
        for (size_t k = 1; k + 1 < faceLen; ++k)
            {
            int32_t const ik1 = std::abs(idx[start + k]) - 1;
            int32_t const ik2 = std::abs(idx[start + k + 1]) - 1;
            if (ik1 < 0 || ik2 < 0
                || static_cast<size_t>(ik1) >= nPts
                || static_cast<size_t>(ik2) >= nPts)
                continue;
            int const status = onTri(pts[i0], pts[ik1], pts[ik2]);
            if (status < 0)
                return false;
            if (status > 0)
                return true;
            }
        }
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

    DRange3d const localMeshBox = mesh.m_mesh->PointRange();
    PolyfaceIndexedHeapRangeTree* tree = mesh.PeekTree();
    bool inside = false;
    if (!mesh.ContainsPointIfClosed(localPt, localMeshBox, tree, inside, isInterrupted, err))
        return false;
    if (inside)
        {
        outDist = 0.0;
        return true;
        }

    PolyfaceVisitorPtr visitor = PolyfaceVisitor::Attach(*mesh.m_mesh, false);
    if (visitor.IsValid())
        {
        double localBest = DBL_MAX;
        double const localTolerance = Tolerance::Distance / mesh.m_distScale;
        double const localMaxCutoff = (maxCutoffOrNeg >= 0.0) ? ((maxCutoffOrNeg + Tolerance::Distance) / mesh.m_distScale) : -1.0;
        DRange3d const ptBox = DRange3d::From(localPt);

        if (tree != nullptr)
            {
            double searchRadius = 0.0;
            if (localMaxCutoff >= 0.0)
                {
                searchRadius = localMaxCutoff;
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
                    if (localBest <= localTolerance)
                        {
                        outDist = 0.0;
                        return true;
                        }
                    searchRadius = localBest + localTolerance;
                    }
                }

            if (localMaxCutoff >= 0.0 || localBest < DBL_MAX)
                {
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
                        if (d <= localTolerance)
                            {
                            outDist = 0.0;
                            return true;
                            }
                        if (d < localBest)
                            localBest = d;
                        }
                    }
                }
            }
        else if (CanScanDirectIndexedTriangles(*mesh.m_mesh))
            {
            bool hitZero = false;
            double activeLimit = (localMaxCutoff >= 0.0) ? localMaxCutoff : DBL_MAX;
            if (!ScanDirectIndexedTriangles(*mesh.m_mesh, isInterrupted, err, [&](DPoint3dCR p0, DPoint3dCR p1, DPoint3dCR p2) -> int
                {
                double const minX = std::min({p0.x, p1.x, p2.x});
                double const maxX = std::max({p0.x, p1.x, p2.x});
                double const dx = (localPt.x < minX) ? (minX - localPt.x) : (localPt.x > maxX ? (localPt.x - maxX) : 0.0);
                if (dx > activeLimit)
                    return 0;
                double const minY = std::min({p0.y, p1.y, p2.y});
                double const maxY = std::max({p0.y, p1.y, p2.y});
                double const dy = (localPt.y < minY) ? (minY - localPt.y) : (localPt.y > maxY ? (localPt.y - maxY) : 0.0);
                if (dy > activeLimit)
                    return 0;
                double const minZ = std::min({p0.z, p1.z, p2.z});
                double const maxZ = std::max({p0.z, p1.z, p2.z});
                double const dz = (localPt.z < minZ) ? (minZ - localPt.z) : (localPt.z > maxZ ? (localPt.z - maxZ) : 0.0);
                if (dz > activeLimit)
                    return 0;
                if (dx * dx + dy * dy + dz * dz > activeLimit * activeLimit)
                    return 0;
                DPoint3d const tri[3] = { p0, p1, p2 };
                DPoint3d closestPt;
                if (bsiPolygon_closestPoint(&closestPt, tri, 3, &localPt) >= 0)
                    {
                    double const d = localPt.Distance(closestPt);
                    if (d <= localTolerance)
                        {
                        hitZero = true;
                        return 1;
                        }
                    if (d < localBest && (localMaxCutoff < 0.0 || d <= localMaxCutoff))
                        {
                        localBest = d;
                        if (d < activeLimit)
                            activeLimit = d;
                        }
                    }
                return 0;
                }))
                return false;
            if (hitZero)
                {
                outDist = 0.0;
                return true;
                }
            }
        else
            {
            // Direct single-pass facet scan with per-facet AABB rejection avoids building a throwaway range tree.
            visitor->Reset();
            size_t facetOps = 0;
            while (visitor->AdvanceToNextFace())
                {
                if ((++facetOps & 0xffu) == 0 && !CheckInterrupt(isInterrupted, err))
                    return false;
                auto const& fPts = visitor->Point();
                if (fPts.size() < 3)
                    continue;
                DRange3d const fBox = DRange3d::From(fPts.data(), static_cast<int>(fPts.size()));
                double const lb = BoxDistance3d(ptBox, fBox);
                if (lb >= localBest || (localMaxCutoff >= 0.0 && lb > localMaxCutoff))
                    continue;
                DPoint3d closestPt;
                if (bsiPolygon_closestPoint(&closestPt, fPts.data(), static_cast<int>(fPts.size()), &localPt) >= 0)
                    {
                    double const d = localPt.Distance(closestPt);
                    if (d <= localTolerance)
                        {
                        outDist = 0.0;
                        return true;
                        }
                    if (d < localBest && (localMaxCutoff < 0.0 || d <= localMaxCutoff))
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
        outDist = (maxCutoffOrNeg >= 0.0) ? (maxCutoffOrNeg + 1.0) : DBL_MAX;
        return true;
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

    DRange3d const localMeshBox = mesh.m_mesh->PointRange();
    PolyfaceIndexedHeapRangeTree* tree = (evalPts->size() >= 16) ? mesh.GetOrBuildTree() : mesh.PeekTree();
    bool inside = false;
    if (!mesh.ContainsPointIfClosed(evalPts->front(), localMeshBox, tree, inside, isInterrupted, err))
        return false;
    if (inside)
        {
        outDist = 0.0;
        return true;
        }

    double const localTolerance = Tolerance::Distance / mesh.m_distScale;
    PolyfaceVisitorPtr visitor = PolyfaceVisitor::Attach(*mesh.m_mesh, false);
    if (tree != nullptr && visitor.IsValid())
        {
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
                    if (localBest <= localTolerance)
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
            if (activeRadius < DBL_MAX && BoxDistance3d(segBox, localMeshBox) > activeRadius + localTolerance)
                continue;

            double const queryExpansion = (activeRadius < DBL_MAX) ? (activeRadius + localTolerance) : 0.0;
            hits.clear();
            tree->CollectInRange(hits, segBox, queryExpansion);
            if (hits.empty())
                continue;

            double const segLen = p0.Distance(p1);
            bool const hasRay = (segLen > localTolerance);
            DRay3d const ray = hasRay ? DRay3d::FromOriginAndTarget(p0, p1) : DRay3d();
            double const fracEps = hasRay ? localTolerance / segLen : 0.0;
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
                    if (d <= localTolerance)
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
            if (segLen <= localTolerance)
                continue;
            DRay3d const ray = DRay3d::FromOriginAndTarget(p0, p1);
            double const fracEps = localTolerance / segLen;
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

    if (mayOverlap && meshB.m_closedSolidState != 0)
        {
        DRange3d const boxB = evalB->PointRange();
        bvector<DPoint3d> repsA;
        if (!CollectConnectedShellRepresentatives(*evalA, repsA, isInterrupted, err))
            return false;
        for (DPoint3dCR pt : repsA)
            {
            if (!boxB.IsContained(pt))
                continue;
            bool inside = false;
            if (meshB.m_closedSolidState == 1)
                {
                if (!IsPointStrictlyInsideClosedMesh(pt, *evalB, evalTreeB, inside, isInterrupted, err, false))
                    return false;
                }
            else
                {
                bool maybeInside = false;
                if (!IsPointStrictlyInsideClosedMesh(pt, *evalB, evalTreeB, maybeInside, isInterrupted, err, true))
                    return false;
                if (maybeInside)
                    inside = meshB.IsClosedSolid();
                }
            if (inside)
                {
                outDist = 0.0;
                return true;
                }
            if (meshB.m_closedSolidState == 0)
                break;
            }
        }

    if (mayOverlap && meshA.m_closedSolidState != 0)
        {
        DRange3d const boxA = evalA->PointRange();
        bvector<DPoint3d> repsB;
        if (!CollectConnectedShellRepresentatives(*evalB, repsB, isInterrupted, err))
            return false;
        for (DPoint3dCR pt : repsB)
            {
            if (!boxA.IsContained(pt))
                continue;
            bool inside = false;
            if (meshA.m_closedSolidState == 1)
                {
                if (!IsPointStrictlyInsideClosedMesh(pt, *evalA, evalTreeA, inside, isInterrupted, err, false))
                    return false;
                }
            else
                {
                bool maybeInside = false;
                if (!IsPointStrictlyInsideClosedMesh(pt, *evalA, evalTreeA, maybeInside, isInterrupted, err, true))
                    return false;
                if (maybeInside)
                    inside = meshA.IsClosedSolid();
                }
            if (inside)
                {
                outDist = 0.0;
                return true;
                }
            if (meshA.m_closedSolidState == 0)
                break;
            }
        }

    if (!CheckInterrupt(isInterrupted, err))
        return false;

    double localCutoff = 0.0;
    if (maxCutoffOrNeg >= 0.0)
        localCutoff = std::nextafter((maxCutoffOrNeg + Tolerance::Distance) / distScale, DBL_MAX);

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

//=======================================================================================
// P1: General 2D Mixed Distance, Ray Casting, and Corridor Centerline Operations
//=======================================================================================

bool SegmentIntersectsAabb(DPoint3dCR origin, DPoint3dCR target, DRange3dCR box, double maxT, double& outTMin)
    {
    outTMin = 0.0;
    if (box.IsNull() || maxT < 0.0)
        return false;

    double tMin = 0.0;
    double tMax = maxT;
    double const d[3] = { target.x - origin.x, target.y - origin.y, target.z - origin.z };
    double const o[3] = { origin.x, origin.y, origin.z };
    double const bLow[3] = { box.low.x - Tolerance::Distance, box.low.y - Tolerance::Distance, box.low.z - Tolerance::Distance };
    double const bHigh[3] = { box.high.x + Tolerance::Distance, box.high.y + Tolerance::Distance, box.high.z + Tolerance::Distance };

    for (int axis = 0; axis < 3; ++axis)
        {
        if (std::fabs(d[axis]) <= 1.0e-15)
            {
            if (o[axis] < bLow[axis] || o[axis] > bHigh[axis])
                return false;
            continue;
            }
        double const invD = 1.0 / d[axis];
        double t0 = (bLow[axis] - o[axis]) * invD;
        double t1 = (bHigh[axis] - o[axis]) * invD;
        if (t0 > t1)
            std::swap(t0, t1);
        if (t0 > tMin)
            tMin = t0;
        if (t1 < tMax)
            tMax = t1;
        if (tMin > tMax)
            return false;
        }

    outTMin = (tMin < 0.0) ? 0.0 : tMin;
    return true;
    }

static double DistXY(DPoint3dCR a, DPoint3dCR b)
    {
    return std::hypot(a.x - b.x, a.y - b.y);
    }

static double PointToSegmentDistance2d(DPoint3dCR p, DPoint3dCR a, DPoint3dCR b)
    {
    double const dx = b.x - a.x;
    double const dy = b.y - a.y;
    double const len2 = dx * dx + dy * dy;
    if (len2 <= 0.0)
        return DistXY(p, a);
    double t = ((p.x - a.x) * dx + (p.y - a.y) * dy) / len2;
    t = std::clamp(t, 0.0, 1.0);
    return std::hypot(p.x - (a.x + t * dx), p.y - (a.y + t * dy));
    }

static double SegmentToSegmentDistance2d(DPoint3dCR a0, DPoint3dCR a1, DPoint3dCR b0, DPoint3dCR b1)
    {
    DSegment3d const s0 = DSegment3d::From(DPoint3d::From(a0.x, a0.y, 0.0), DPoint3d::From(a1.x, a1.y, 0.0));
    DSegment3d const s1 = DSegment3d::From(DPoint3d::From(b0.x, b0.y, 0.0), DPoint3d::From(b1.x, b1.y, 0.0));
    double f0 = 0.0, f1 = 0.0;
    DPoint3d p0, p1;
    DSegment3d::ClosestApproachBoundedXY(f0, f1, p0, p1, s0, s1);
    return DistXY(p0, p1);
    }

static bool PointInPolygon2d(DPoint3dCR p, bvector<DPoint3d> const& poly)
    {
    size_t const n = poly.size();
    if (n < 3)
        return false;
    bool inside = false;
    for (size_t i = 0, j = n - 1; i < n; j = i++)
        {
        DPoint3dCR pi = poly[i];
        DPoint3dCR pj = poly[j];
        if (PointToSegmentDistance2d(p, pj, pi) <= Tolerance::Distance)
            return true;
        bool const intersect = ((pi.y > p.y) != (pj.y > p.y))
            && (p.x < (pj.x - pi.x) * (p.y - pi.y) / (pj.y - pi.y) + pi.x);
        if (intersect)
            inside = !inside;
        }
    return inside;
    }

struct ProjectedFacet2d
{
    bvector<DPoint3d> m_pts;
    DRange3d          m_box = DRange3d::NullRange();
};

static bool CollectProjectedFacets2d(
    General3dMesh const& mesh,
    bvector<ProjectedFacet2d>& outFacets,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    PolyfaceVisitorPtr visitor = PolyfaceVisitor::Attach(*mesh.m_mesh, false);
    if (!visitor.IsValid())
        return true;
    visitor->Reset();
    bool const xform = !mesh.m_meshToWorld.IsIdentity();
    size_t count = 0;
    while (visitor->AdvanceToNextFace())
        {
        if ((++count & 0xffu) == 0 && !CheckInterrupt(isInterrupted, err))
            return false;
        auto const& fPts = visitor->Point();
        if (fPts.size() < 3)
            continue;
        ProjectedFacet2d pf;
        pf.m_pts.resize(fPts.size());
        for (size_t i = 0; i < fPts.size(); ++i)
            {
            DPoint3d wp = fPts[i];
            if (xform)
                mesh.m_meshToWorld.Multiply(wp, fPts[i]);
            wp.z = 0.0;
            pf.m_pts[i] = wp;
            pf.m_box.Extend(wp);
            }
        outFacets.push_back(std::move(pf));
        }
    return true;
    }

static double PointToFacetDistance2d(DPoint3dCR p, ProjectedFacet2d const& f)
    {
    if (PointInPolygon2d(p, f.m_pts))
        return 0.0;
    double best = DBL_MAX;
    size_t const n = f.m_pts.size();
    for (size_t i = 0, j = n - 1; i < n; j = i++)
        {
        double const d = PointToSegmentDistance2d(p, f.m_pts[j], f.m_pts[i]);
        if (d < best)
            best = d;
        }
    return best;
    }

static double SegmentToFacetDistance2d(DPoint3dCR s0, DPoint3dCR s1, ProjectedFacet2d const& f)
    {
    if (PointInPolygon2d(s0, f.m_pts) || PointInPolygon2d(s1, f.m_pts))
        return 0.0;
    double best = DBL_MAX;
    size_t const n = f.m_pts.size();
    for (size_t i = 0, j = n - 1; i < n; j = i++)
        {
        double const d = SegmentToSegmentDistance2d(s0, s1, f.m_pts[j], f.m_pts[i]);
        if (d <= Tolerance::Distance)
            return 0.0;
        if (d < best)
            best = d;
        }
    return best;
    }

static double FacetToFacetDistance2d(ProjectedFacet2d const& a, ProjectedFacet2d const& b)
    {
    for (DPoint3dCR pa : a.m_pts)
        if (PointInPolygon2d(pa, b.m_pts))
            return 0.0;
    for (DPoint3dCR pb : b.m_pts)
        if (PointInPolygon2d(pb, a.m_pts))
            return 0.0;
    double best = DBL_MAX;
    size_t const na = a.m_pts.size();
    size_t const nb = b.m_pts.size();
    for (size_t i = 0, pi = na - 1; i < na; pi = i++)
        {
        for (size_t j = 0, pj = nb - 1; j < nb; pj = j++)
            {
            double const d = SegmentToSegmentDistance2d(a.m_pts[pi], a.m_pts[i], b.m_pts[pj], b.m_pts[j]);
            if (d <= Tolerance::Distance)
                return 0.0;
            if (d < best)
                best = d;
            }
        }
    return best;
    }

bool ComputeGeneral2dDistance(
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
    auto canPruneBox2d = [&](DRange3dCR boxA, DRange3dCR boxB) -> bool
        {
        double const lb = BoxDistance2d(boxA, boxB);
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
            double const d = DistXY(a.m_points[i], pb);
            if (d <= Tolerance::Distance) { outDist = 0.0; return true; }
            if (d < best) best = d;
            }
        }

    // 2. Point vs Polyline
    auto evalPtsVsPls = [&](bvector<DPoint3d> const& pts, bvector<General3dPolyline> const& pls) -> bool
        {
        for (DPoint3dCR p : pts)
            {
            DRange3d const pBox = DRange3d::From(p);
            for (General3dPolyline const& pl : pls)
                {
                if (canPruneBox2d(pBox, pl.m_box))
                    continue;
                for (size_t i = 0; i + 1 < pl.m_points.size(); ++i)
                    {
                    if ((i & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                        return false;
                    double const d = PointToSegmentDistance2d(p, pl.m_points[i], pl.m_points[i + 1]);
                    if (d <= Tolerance::Distance) { best = 0.0; return true; }
                    if (d < best) best = d;
                    }
                }
            }
        return true;
        };
    if (!evalPtsVsPls(a.m_points, b.m_polylines) || !evalPtsVsPls(b.m_points, a.m_polylines))
        return false;
    if (best <= Tolerance::Distance) { outDist = 0.0; return true; }

    // 3. Polyline vs Polyline
    size_t ops = 0;
    for (General3dPolyline const& pla : a.m_polylines)
        {
        for (General3dPolyline const& plb : b.m_polylines)
            {
            if (canPruneBox2d(pla.m_box, plb.m_box))
                continue;
            for (size_t i = 0; i + 1 < pla.m_points.size(); ++i)
                {
                for (size_t j = 0; j + 1 < plb.m_points.size(); ++j)
                    {
                    if ((++ops & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                        return false;
                    double const d = SegmentToSegmentDistance2d(pla.m_points[i], pla.m_points[i + 1], plb.m_points[j], plb.m_points[j + 1]);
                    if (d <= Tolerance::Distance) { outDist = 0.0; return true; }
                    if (d < best) best = d;
                    }
                }
            }
        }

    // 4. Projected Mesh/Region Facets: direct zero-allocation visitor scan (or range-tree XY query
    // when an identity-placed mesh already has a built tree) instead of copying all facets to heap.
    ProjectedFacet2d scratchFacet;
    auto projectVisitorFacet = [&](General3dMesh const& m, PolyfaceVisitor& visitor) -> bool
        {
        auto const& fPts = visitor.Point();
        if (fPts.size() < 3)
            return false;
        scratchFacet.m_pts.resize(fPts.size());
        scratchFacet.m_box = DRange3d::NullRange();
        bool const xform = !m.m_meshToWorld.IsIdentity();
        for (size_t i = 0; i < fPts.size(); ++i)
            {
            DPoint3d wp = fPts[i];
            if (xform)
                m.m_meshToWorld.Multiply(wp, fPts[i]);
            wp.z = 0.0;
            scratchFacet.m_pts[i] = wp;
            scratchFacet.m_box.Extend(wp);
            }
        return true;
        };

    auto evalPtsVsMeshes = [&](bvector<DPoint3d> const& pts, bvector<General3dMesh> const& meshes) -> bool
        {
        if (pts.empty() || meshes.empty())
            return true;
        for (General3dMesh const& m : meshes)
            {
            if (!m.m_mesh.IsValid())
                continue;
            bool anyPtNear = false;
            for (DPoint3dCR p : pts)
                if (!canPruneBox2d(DRange3d::From(p), m.m_box)) { anyPtNear = true; break; }
            if (!anyPtNear)
                continue;
            PolyfaceVisitorPtr visitor = PolyfaceVisitor::Attach(*m.m_mesh, false);
            if (!visitor.IsValid())
                continue;

            PolyfaceIndexedHeapRangeTree* tree = m.m_meshToWorld.IsIdentity() ? m.PeekTree() : nullptr;
            if (tree != nullptr)
                {
                DRange3d const zRange = m.m_mesh->PointRange();
                bvector<size_t> hits;
                size_t facetOps = 0;
                for (DPoint3dCR p : pts)
                    {
                    DRange3d const pBox = DRange3d::From(p);
                    if (canPruneBox2d(pBox, m.m_box))
                        continue;
                    double activeRadius = best;
                    if (maxCutoffOrNeg >= 0.0 && maxCutoffOrNeg < activeRadius)
                        activeRadius = maxCutoffOrNeg;
                    DRange3d qBox = DRange3d::From(p.x, p.y, zRange.low.z, p.x, p.y, zRange.high.z);
                    double const expand = (activeRadius < DBL_MAX) ? (activeRadius + Tolerance::Distance) : 0.0;
                    if (activeRadius < DBL_MAX)
                        {
                        hits.clear();
                        tree->CollectInRange(hits, qBox, expand);
                        for (size_t readIdx : hits)
                            {
                            if ((++facetOps & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                                return false;
                            if (!visitor->MoveToFacetByReadIndex(readIdx) || !projectVisitorFacet(m, *visitor))
                                continue;
                            if (canPruneBox2d(pBox, scratchFacet.m_box))
                                continue;
                            double const d = PointToFacetDistance2d(p, scratchFacet);
                            if (d <= Tolerance::Distance) { best = 0.0; return true; }
                            if (d < best) best = d;
                            }
                        continue;
                        }
                    // No finite cutoff yet: fall through to direct scan below.
                    tree = nullptr;
                    break;
                    }
                if (tree != nullptr)
                    continue;
                }

            visitor->Reset();
            size_t fi = 0;
            while (visitor->AdvanceToNextFace())
                {
                if ((++fi & 0xffu) == 0 && !CheckInterrupt(isInterrupted, err))
                    return false;
                if (!projectVisitorFacet(m, *visitor))
                    continue;
                for (DPoint3dCR p : pts)
                    {
                    DRange3d const pBox = DRange3d::From(p);
                    if (canPruneBox2d(pBox, scratchFacet.m_box))
                        continue;
                    double const d = PointToFacetDistance2d(p, scratchFacet);
                    if (d <= Tolerance::Distance) { best = 0.0; return true; }
                    if (d < best) best = d;
                    }
                }
            }
        return true;
        };

    auto evalPlsVsMeshes = [&](bvector<General3dPolyline> const& pls, bvector<General3dMesh> const& meshes) -> bool
        {
        if (pls.empty() || meshes.empty())
            return true;
        for (General3dMesh const& m : meshes)
            {
            if (!m.m_mesh.IsValid())
                continue;
            bool anyPlNear = false;
            for (General3dPolyline const& pl : pls)
                if (!canPruneBox2d(pl.m_box, m.m_box)) { anyPlNear = true; break; }
            if (!anyPlNear)
                continue;
            PolyfaceVisitorPtr visitor = PolyfaceVisitor::Attach(*m.m_mesh, false);
            if (!visitor.IsValid())
                continue;

            visitor->Reset();
            size_t fi = 0;
            while (visitor->AdvanceToNextFace())
                {
                if ((++fi & 0xffu) == 0 && !CheckInterrupt(isInterrupted, err))
                    return false;
                if (!projectVisitorFacet(m, *visitor))
                    continue;
                for (General3dPolyline const& pl : pls)
                    {
                    if (canPruneBox2d(pl.m_box, scratchFacet.m_box))
                        continue;
                    for (size_t i = 0; i + 1 < pl.m_points.size(); ++i)
                        {
                        DRange3d const segBox = DRange3d::From(pl.m_points[i], pl.m_points[i + 1]);
                        if (canPruneBox2d(segBox, scratchFacet.m_box))
                            continue;
                        double const d = SegmentToFacetDistance2d(pl.m_points[i], pl.m_points[i + 1], scratchFacet);
                        if (d <= Tolerance::Distance) { best = 0.0; return true; }
                        if (d < best) best = d;
                        }
                    }
                }
            }
        return true;
        };

    if (!evalPtsVsMeshes(a.m_points, b.m_meshes) || !evalPtsVsMeshes(b.m_points, a.m_meshes))
        return false;
    if (best <= Tolerance::Distance) { outDist = 0.0; return true; }

    if (!evalPlsVsMeshes(a.m_polylines, b.m_meshes) || !evalPlsVsMeshes(b.m_polylines, a.m_meshes))
        return false;
    if (best <= Tolerance::Distance) { outDist = 0.0; return true; }

    // 5. Mesh vs Mesh in XY
    if (!a.m_meshes.empty() && !b.m_meshes.empty())
        {
        bvector<bvector<ProjectedFacet2d>> facetsA(a.m_meshes.size()), facetsB(b.m_meshes.size());
        for (size_t ia = 0; ia < a.m_meshes.size(); ++ia)
            {
            for (size_t ib = 0; ib < b.m_meshes.size(); ++ib)
                {
                if (canPruneBox2d(a.m_meshes[ia].m_box, b.m_meshes[ib].m_box))
                    continue;
                if (facetsA[ia].empty() && !CollectProjectedFacets2d(a.m_meshes[ia], facetsA[ia], isInterrupted, err))
                    return false;
                if (facetsB[ib].empty() && !CollectProjectedFacets2d(b.m_meshes[ib], facetsB[ib], isInterrupted, err))
                    return false;
                size_t pairOps = 0;
                for (ProjectedFacet2d const& fa : facetsA[ia])
                    {
                    if (canPruneBox2d(fa.m_box, b.m_meshes[ib].m_box))
                        continue;
                    for (ProjectedFacet2d const& fb : facetsB[ib])
                        {
                        if ((++pairOps & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                            return false;
                        if (canPruneBox2d(fa.m_box, fb.m_box))
                            continue;
                        double const d = FacetToFacetDistance2d(fa, fb);
                        if (d <= Tolerance::Distance) { outDist = 0.0; return true; }
                        if (d < best) best = d;
                        }
                    }
                }
            }
        }

    if (best < DBL_MAX)
        outDist = (best <= Tolerance::Distance) ? 0.0 : best;
    return true;
    }

bool ExtractRaySegment3d(
    PreparedGeometry const& input,
    DPoint3dR outOrigin,
    DPoint3dR outTarget,
    double& outLength,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    outOrigin = DPoint3d::FromZero();
    outTarget = DPoint3d::FromZero();
    outLength = 0.0;

    GeometryQueryValue const& v = input.m_value;
    if (v.m_frame.m_kind == FrameKind::UnframedOgc)
        {
        err = "GeomVLib.RayHits() requires a framed 3D ray segment; associate a frame with iModel_in_frame(geom, frameId).";
        return false;
        }
    if (v.m_frame.m_kind == FrameKind::ModelLocal2d)
        {
        err = "GeomVLib.RayHits() requires a 3D frame (cannot cast rays in a 2D model frame).";
        return false;
        }
    if (v.m_isEmpty)
        {
        err = "GeomVLib.RayHits() raySegment cannot be EMPTY.";
        return false;
        }
    if (v.m_coordDim != 3)
        {
        err = "GeomVLib.RayHits() requires a 3D LINESTRING Z raySegment with 2 distinct endpoints.";
        return false;
        }

    bvector<ResolvedEntryRef> refs;
    if (!CollectResolvedEntries(input, refs, isInterrupted, err))
        return false;
    if (refs.size() != 1)
        {
        err = "GeomVLib.RayHits() requires a single 2-point 3D LINESTRING Z raySegment.";
        return false;
        }

    ResolvedEntryRef const& ref = refs[0];
    EntryKind const kind = ref.m_entry->m_source->m_kind;
    if (kind != EntryKind::LineString && kind != EntryKind::CurvePrimitive && kind != EntryKind::CurveVector)
        {
        err = "GeomVLib.RayHits() requires a 2-point 3D LINESTRING Z raySegment.";
        return false;
        }
    IGeometryPtr g = ref.m_entry->GetGeometry();
    if (!g.IsValid())
        {
        err = "Failed to decode raySegment geometry.";
        return false;
        }
    if (ref.m_isPart && !ref.m_transform.IsIdentity())
        {
        g = g->Clone();
        if (!g.IsValid() || !g->TryTransformInPlace(ref.m_transform))
            {
            err = "Failed to transform raySegment geometry.";
            return false;
            }
        }

    bvector<DPoint3d> pts;
    if (g->GetGeometryType() == IGeometry::GeometryType::CurvePrimitive)
        {
        auto cp = g->GetAsICurvePrimitive();
        if (!cp.IsValid() || !TryExtractLineStringPoints(*cp, pts))
            {
            err = "GeomVLib.RayHits() raySegment must be a linear 2-point 3D segment.";
            return false;
            }
        }
    else if (g->GetGeometryType() == IGeometry::GeometryType::CurveVector)
        {
        auto cv = g->GetAsCurveVector();
        if (!cv.IsValid() || !cv->IsOpenPath() || !TryExtractCurveVectorLinePoints(*cv, pts))
            {
            err = "GeomVLib.RayHits() raySegment must be a linear 2-point 3D segment.";
            return false;
            }
        }
    else
        {
        err = "GeomVLib.RayHits() raySegment must be a 2-point 3D LINESTRING Z.";
        return false;
        }

    if (pts.size() != 2)
        {
        err = "GeomVLib.RayHits() raySegment must have exactly 2 endpoints (origin and target).";
        return false;
        }

    double const len = pts[0].Distance(pts[1]);
    if (!std::isfinite(len) || len <= Tolerance::Distance)
        {
        err = "GeomVLib.RayHits() raySegment must have positive length.";
        return false;
        }

    outOrigin = pts[0];
    outTarget = pts[1];
    outLength = len;
    return true;
    }

bool ComputeRayHitGeneral3d(
    DPoint3dCR origin,
    DPoint3dCR target,
    double rayLength,
    General3dGeometrySet const& targetSet,
    double maxHitDist,
    std::optional<double>& outHitDist,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    outHitDist.reset();
    if (targetSet.IsEmpty() || rayLength <= Tolerance::Distance || maxHitDist < 0.0)
        return true;

    double bestU = std::min(1.0, maxHitDist / rayLength);
    bool hasHit = false;
    DSegment3d const raySeg = DSegment3d::From(origin, target);
    double const fracEps = Tolerance::Fraction(rayLength);

    auto recordHitU = [&](double u)
        {
        double const clamped = std::clamp(u, 0.0, 1.0);
        if (!hasHit || clamped < bestU)
            {
            bestU = clamped;
            hasHit = true;
            }
        };

    // 1. Points
    for (size_t i = 0; i < targetSet.m_points.size(); ++i)
        {
        if ((i & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
            return false;
        DPoint3d closest;
        double u = 0.0;
        if (raySeg.ProjectPointBounded(closest, u, targetSet.m_points[i]))
            {
            if (u <= bestU + fracEps && closest.Distance(targetSet.m_points[i]) <= Tolerance::Distance)
                recordHitU(u);
            }
        }
    if (hasHit && bestU * rayLength <= Tolerance::Distance)
        {
        outHitDist = 0.0;
        return true;
        }

    // 2. Polylines
    for (General3dPolyline const& pl : targetSet.m_polylines)
        {
        double boxT = 0.0;
        if (!SegmentIntersectsAabb(origin, target, pl.m_box, bestU, boxT))
            continue;
        for (size_t i = 0; i + 1 < pl.m_points.size(); ++i)
            {
            if ((i & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                return false;
            DPoint3dCR s0 = pl.m_points[i];
            DPoint3dCR s1 = pl.m_points[i + 1];
            double segT = 0.0;
            if (!SegmentIntersectsAabb(origin, target, DRange3d::From(s0, s1), bestU, segT))
                continue;
            DSegment3d const seg = DSegment3d::From(s0, s1);
            double u = 0.0, v = 0.0;
            DPoint3d pRay, pSeg;
            DSegment3d::ClosestApproachBounded(u, v, pRay, pSeg, raySeg, seg);
            if (pRay.Distance(pSeg) <= Tolerance::Distance && u <= bestU + fracEps)
                {
                double earliestU = u;
                // Handle collinear overlap: pick earliest endpoint on the ray segment.
                DPoint3d c0, c1;
                double u0 = 0.0, u1 = 0.0;
                if (raySeg.ProjectPointBounded(c0, u0, s0) && c0.Distance(s0) <= Tolerance::Distance)
                    earliestU = std::min(earliestU, u0);
                if (raySeg.ProjectPointBounded(c1, u1, s1) && c1.Distance(s1) <= Tolerance::Distance)
                    earliestU = std::min(earliestU, u1);
                recordHitU(earliestU);
                if (bestU * rayLength <= Tolerance::Distance)
                    {
                    outHitDist = 0.0;
                    return true;
                    }
                }
            }
        }

    // 3. Meshes
    for (General3dMesh const& mesh : targetSet.m_meshes)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        double boxT = 0.0;
        if (!SegmentIntersectsAabb(origin, target, mesh.m_box, bestU, boxT))
            continue;

        DPoint3d localOrigin = origin;
        DPoint3d localTarget = target;
        if (!mesh.m_worldToMesh.IsIdentity())
            {
            mesh.m_worldToMesh.Multiply(localOrigin, origin);
            mesh.m_worldToMesh.Multiply(localTarget, target);
            }

        DRange3d const localMeshBox = mesh.m_mesh->PointRange();
        PolyfaceIndexedHeapRangeTree* tree = mesh.PeekTree();
        bool inside = false;
        if (!mesh.ContainsPointIfClosed(localOrigin, localMeshBox, tree, inside, isInterrupted, err))
            return false;
        if (inside)
            {
            outHitDist = 0.0;
            return true;
            }

        PolyfaceVisitorPtr visitor = PolyfaceVisitor::Attach(*mesh.m_mesh, false);
        if (!visitor.IsValid())
            continue;

        DRay3d const localRay = DRay3d::FromOriginAndTarget(localOrigin, localTarget);
        DPoint3d const localEnd = DPoint3d::FromInterpolate(localOrigin, bestU, localTarget);
        DRange3d const localRayBox = DRange3d::From(localOrigin, localEnd);

        auto testCurrentFacet = [&]()
            {
            auto const& fPts = visitor->Point();
            if (fPts.size() < 3)
                return;
            double fT = 0.0;
            DRange3d const fBox = DRange3d::From(fPts.data(), static_cast<int>(fPts.size()));
            if (!SegmentIntersectsAabb(localOrigin, localTarget, fBox, bestU, fT))
                return;
            FacetLocationDetail detail;
            if (visitor->TryDRay3dIntersectionToFacetLocationDetail(localRay, detail))
                {
                if (detail.a >= -fracEps && detail.a <= bestU + fracEps)
                    recordHitU(detail.a);
                }
            };

        if (tree != nullptr)
            {
            bvector<size_t> hits;
            tree->CollectInRange(hits, localRayBox, Tolerance::Distance);
            size_t ops = 0;
            for (size_t readIdx : hits)
                {
                if ((++ops & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                    return false;
                if (!visitor->MoveToFacetByReadIndex(readIdx))
                    continue;
                testCurrentFacet();
                if (hasHit && bestU * rayLength <= Tolerance::Distance)
                    {
                    outHitDist = 0.0;
                    return true;
                    }
                }
            }
        else if (CanScanDirectIndexedTriangles(*mesh.m_mesh))
            {
            DVec3d const rayDir = DVec3d::FromStartEnd(localOrigin, localTarget);
            double const rayDirMagSq = rayDir.MagnitudeSquared();
            bool hitZero = false;
            if (!ScanDirectIndexedTriangles(*mesh.m_mesh, isInterrupted, err, [&](DPoint3dCR p0, DPoint3dCR p1, DPoint3dCR p2) -> int
                {
                DRange3d fBox;
                fBox.low.x = std::min({p0.x, p1.x, p2.x});
                fBox.high.x = std::max({p0.x, p1.x, p2.x});
                fBox.low.y = std::min({p0.y, p1.y, p2.y});
                fBox.high.y = std::max({p0.y, p1.y, p2.y});
                fBox.low.z = std::min({p0.z, p1.z, p2.z});
                fBox.high.z = std::max({p0.z, p1.z, p2.z});
                double fT = 0.0;
                if (!SegmentIntersectsAabb(localOrigin, localTarget, fBox, bestU, fT))
                    return 0;
                double hitU = 0.0;
                if (TryRayTriangleHitParam(localOrigin, rayDir, rayDirMagSq, p0, p1, p2, hitU)
                    && hitU >= -fracEps && hitU <= bestU + fracEps)
                    {
                    recordHitU(hitU);
                    if (hasHit && bestU * rayLength <= Tolerance::Distance)
                        {
                        hitZero = true;
                        return 1;
                        }
                    }
                return 0;
                }))
                return false;
            if (hitZero)
                {
                outHitDist = 0.0;
                return true;
                }
            }
        else
            {
            visitor->Reset();
            size_t ops = 0;
            while (visitor->AdvanceToNextFace())
                {
                if ((++ops & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                    return false;
                testCurrentFacet();
                if (hasHit && bestU * rayLength <= Tolerance::Distance)
                    {
                    outHitDist = 0.0;
                    return true;
                    }
                }
            }
        }

    if (hasHit)
        {
        double const dist = bestU * rayLength;
        if (dist <= maxHitDist + Tolerance::Distance)
            outHitDist = (dist <= Tolerance::Distance) ? 0.0 : dist;
        }
    return true;
    }

bool ExtractCorridorCenterline(
    PreparedGeometry const& input,
    double chordTolerance,
    bvector<DPoint3d>& outPoints,
    bvector<double>& outCumLen,
    DRange3dR outBox,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    outPoints.clear();
    outCumLen.clear();
    outBox = DRange3d::NullRange();

    GeometryQueryValue const& v = input.m_value;
    if (v.m_frame.m_kind == FrameKind::UnframedOgc)
        {
        err = "GeomVLib.Corridor() requires a framed 3D linear centerline; associate a frame with iModel_in_frame(geom, frameId).";
        return false;
        }
    if (v.m_frame.m_kind == FrameKind::ModelLocal2d)
        {
        err = "GeomVLib.Corridor() requires a 3D frame (cannot evaluate a 2D model frame).";
        return false;
        }
    if (v.m_isEmpty)
        return true;
    if (v.m_coordDim != 3)
        {
        err = "GeomVLib.Corridor() requires a 3D linear centerline (2D OGC geometry has no Z coordinate).";
        return false;
        }

    bvector<ResolvedEntryRef> refs;
    if (!CollectResolvedEntries(input, refs, isInterrupted, err))
        return false;

    bvector<General3dPolyline> polylines;
    bvector<DPoint3d> ignoredPts;
    size_t totalVerts = 0;

    for (ResolvedEntryRef const& ref : refs)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        EntryKind const kind = ref.m_entry->m_source->m_kind;
        if (kind == EntryKind::TextString || kind == EntryKind::Image)
            continue;
        if (kind != EntryKind::LineString && kind != EntryKind::CurvePrimitive && kind != EntryKind::CurveVector)
            {
            err = "GeomVLib.Corridor() centerline must be a single continuous 3D linear path (LineString or open curve).";
            return false;
            }

        IGeometryPtr g = ref.m_entry->GetGeometry();
        if (!g.IsValid())
            continue;
        CurveVectorPtr cv;
        if (g->GetGeometryType() == IGeometry::GeometryType::CurvePrimitive)
            {
            auto cp = g->GetAsICurvePrimitive();
            if (cp.IsValid())
                {
                cv = CurveVector::Create(CurveVector::BOUNDARY_TYPE_Open);
                cv->push_back(cp->Clone());
                }
            }
        else if (g->GetGeometryType() == IGeometry::GeometryType::CurveVector)
            {
            cv = g->GetAsCurveVector();
            if (cv.IsValid())
                cv = cv->Clone();
            }
        if (!cv.IsValid())
            continue;
        if (ref.m_isPart && !ref.m_transform.IsIdentity())
            cv = cv->Clone(ref.m_transform);
        if (!cv.IsValid())
            continue;

        if (!cv->IsOpenPath())
            {
            err = "GeomVLib.Corridor() centerline must be a single continuous open 3D linear path.";
            return false;
            }

        if (!IsLinearCurveVector(*cv))
            {
            DRange3d worldRange = DRange3d::NullRange();
            cv->GetRange(worldRange);
            double effectiveTol = chordTolerance;
            if (!ComputeEffectiveChordTolerance(chordTolerance, Transform::FromIdentity(), false, worldRange, false, effectiveTol, err))
                return false;
            IFacetOptionsPtr opts = IFacetOptions::CreateForCurves();
            opts->SetChordTolerance(effectiveTol);
            cv = cv->Stroke(*opts);
            if (!cv.IsValid())
                continue;
            }

        totalVerts += CountCurveVectorPoints(*cv);
        if (totalVerts > kMaxFacetCount * 3)
            {
            err = "GeomVLib.Corridor() stroked centerline exceeds vertex budget; increase chordTolerance.";
            return false;
            }
        CollectStrokedCurveVectorPrimitives(*cv, ignoredPts, polylines);
        }

    if (polylines.empty())
        {
        err = "GeomVLib.Corridor() centerline must be a continuous 3D linear path with at least 2 points.";
        return false;
        }

    // Stitch consecutive connected sub-polylines into one continuous vertex chain.
    for (size_t pi = 0; pi < polylines.size(); ++pi)
        {
        bvector<DPoint3d> const& pts = polylines[pi].m_points;
        if (pts.size() < 2)
            continue;
        if (outPoints.empty())
            {
            outPoints.insert(outPoints.end(), pts.begin(), pts.end());
            }
        else if (outPoints.back().Distance(pts.front()) <= Tolerance::Distance * 100.0)
            {
            outPoints.insert(outPoints.end(), pts.begin() + 1, pts.end());
            }
        else
            {
            err = "GeomVLib.Corridor() centerline must be a single continuous path (disconnected multi-line paths are not supported).";
            return false;
            }
        }

    // Collapse adjacent duplicate vertices and build cumulative arc-length table.
    bvector<DPoint3d> cleaned;
    cleaned.reserve(outPoints.size());
    for (DPoint3dCR p : outPoints)
        {
        if (cleaned.empty() || cleaned.back().Distance(p) > Tolerance::Distance)
            cleaned.push_back(p);
        }
    if (cleaned.size() < 2)
        {
        err = "GeomVLib.Corridor() centerline must have positive length.";
        return false;
        }

    outPoints = std::move(cleaned);
    outCumLen.resize(outPoints.size(), 0.0);
    outBox.Extend(outPoints[0]);
    for (size_t i = 1; i < outPoints.size(); ++i)
        {
        outCumLen[i] = outCumLen[i - 1] + outPoints[i - 1].Distance(outPoints[i]);
        outBox.Extend(outPoints[i]);
        }
    return true;
    }

void BuildCorridorAabbBlob(
    bvector<DPoint3d> const& points,
    DRange3dCR overallBox,
    double radius,
    bvector<Byte>& outBlob)
    {
    static constexpr size_t kMaxCorridorBlobPoints = 16384u;
    CorridorAabbHeader hdr;
    hdr.m_radius = radius;
    hdr.m_overallBox = overallBox;
    hdr.m_pointCount = (points.size() <= kMaxCorridorBlobPoints) ? static_cast<uint32_t>(points.size()) : 0u;

    size_t const ptsBytes = static_cast<size_t>(hdr.m_pointCount) * sizeof(DPoint3d);
    outBlob.resize(sizeof(CorridorAabbHeader) + ptsBytes);
    std::memcpy(outBlob.data(), &hdr, sizeof(hdr));
    if (hdr.m_pointCount > 0)
        std::memcpy(outBlob.data() + sizeof(hdr), points.data(), ptsBytes);
    }

bool CorridorSegmentsIntersectAabb(
    bvector<DPoint3d> const& points,
    DRange3dCR overallBox,
    double radius,
    DRange3dCR nodeBox)
    {
    if (overallBox.IsNull() || nodeBox.IsNull())
        return false;
    double const r = radius + Tolerance::Distance;
    if (BoxDistance3d(overallBox, nodeBox) > r)
        return false;
    if (points.size() < 2)
        return true;

    DRange3d expanded = nodeBox;
    expanded.low.x -= radius;
    expanded.low.y -= radius;
    expanded.low.z -= radius;
    expanded.high.x += radius;
    expanded.high.y += radius;
    expanded.high.z += radius;

    double dummyT = 0.0;
    for (size_t i = 0; i + 1 < points.size(); ++i)
        {
        if (SegmentIntersectsAabb(points[i], points[i + 1], expanded, 1.0, dummyT))
            return true;
        }
    return false;
    }

bool ComputeCorridorClosest(
    bvector<DPoint3d> const& centerline,
    bvector<double> const& cumLen,
    DRange3dCR centerlineBox,
    General3dGeometrySet const& targetSet,
    double maxRadius,
    std::optional<double>& outDist,
    double& outStation,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    outDist.reset();
    outStation = 0.0;
    if (centerline.size() < 2 || targetSet.IsEmpty() || maxRadius < 0.0)
        return true;

    double bestDist = DBL_MAX;
    double bestStation = 0.0;

    auto updateBest = [&](double dist, double station)
        {
        double const snapped = (dist <= Tolerance::Distance) ? 0.0 : dist;
        if (snapped > maxRadius + Tolerance::Distance)
            return;
        if (snapped + Tolerance::Distance < bestDist
            || (std::fabs(snapped - bestDist) <= Tolerance::Distance && station < bestStation))
            {
            bestDist = snapped;
            bestStation = station;
            }
        };

    auto activeCutoff = [&]() -> double
        {
        return (bestDist < maxRadius) ? bestDist : maxRadius;
        };

    // 1. Points
    for (size_t i = 0; i + 1 < centerline.size(); ++i)
        {
        if ((i & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
            return false;
        DPoint3dCR c0 = centerline[i];
        DPoint3dCR c1 = centerline[i + 1];
        double const segStart = cumLen[i];
        double const segLen = cumLen[i + 1] - segStart;
        DSegment3d const cSeg = DSegment3d::From(c0, c1);
        DRange3d const cBox = DRange3d::From(c0, c1);

        for (DPoint3dCR pt : targetSet.m_points)
            {
            if (BoxDistance3d(cBox, DRange3d::From(pt)) > activeCutoff() + Tolerance::Distance)
                continue;
            DPoint3d closest;
            double frac = 0.0;
            if (cSeg.ProjectPointBounded(closest, frac, pt))
                {
                double const d = closest.Distance(pt);
                updateBest(d, segStart + std::clamp(frac, 0.0, 1.0) * segLen);
                }
            }
        }

    // 2. Polylines
    for (General3dPolyline const& pl : targetSet.m_polylines)
        {
        if (BoxDistance3d(centerlineBox, pl.m_box) > activeCutoff() + Tolerance::Distance)
            continue;
        for (size_t i = 0; i + 1 < centerline.size(); ++i)
            {
            if ((i & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                return false;
            DPoint3dCR c0 = centerline[i];
            DPoint3dCR c1 = centerline[i + 1];
            DRange3d const cBox = DRange3d::From(c0, c1);
            if (BoxDistance3d(cBox, pl.m_box) > activeCutoff() + Tolerance::Distance)
                continue;
            double const segStart = cumLen[i];
            double const segLen = cumLen[i + 1] - segStart;
            DSegment3d const cSeg = DSegment3d::From(c0, c1);

            for (size_t j = 0; j + 1 < pl.m_points.size(); ++j)
                {
                DRange3d const pBox = DRange3d::From(pl.m_points[j], pl.m_points[j + 1]);
                if (BoxDistance3d(cBox, pBox) > activeCutoff() + Tolerance::Distance)
                    continue;
                double f0 = 0.0, f1 = 0.0;
                DPoint3d pA, pB;
                DSegment3d::ClosestApproachBounded(f0, f1, pA, pB, cSeg, DSegment3d::From(pl.m_points[j], pl.m_points[j + 1]));
                updateBest(pA.Distance(pB), segStart + std::clamp(f0, 0.0, 1.0) * segLen);
                }
            }
        }

    // 3. Meshes
    bvector<DPoint3d> localCenterline;
    for (General3dMesh const& mesh : targetSet.m_meshes)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        if (BoxDistance3d(centerlineBox, mesh.m_box) > activeCutoff() + Tolerance::Distance)
            continue;

        bvector<DPoint3d> const* evalPts = &centerline;
        if (!mesh.m_worldToMesh.IsIdentity())
            {
            localCenterline.resize(centerline.size());
            mesh.m_worldToMesh.Multiply(localCenterline.data(), centerline.data(), static_cast<int>(centerline.size()));
            evalPts = &localCenterline;
            }

        PolyfaceIndexedHeapRangeTree* tree = (evalPts->size() >= 16) ? mesh.GetOrBuildTree() : mesh.PeekTree();
        PolyfaceVisitorPtr visitor = PolyfaceVisitor::Attach(*mesh.m_mesh, false);
        if (!visitor.IsValid())
            continue;

        DRange3d const localMeshBox = mesh.m_mesh->PointRange();
        bvector<size_t> hits;
        size_t facetOps = 0;

        for (size_t i = 0; i + 1 < evalPts->size(); ++i)
            {
            if ((i & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                return false;
            DPoint3dCR p0 = (*evalPts)[i];
            DPoint3dCR p1 = (*evalPts)[i + 1];
            double const segStart = cumLen[i];
            double const segLen = cumLen[i + 1] - segStart;

            // If we already found a 0-distance hit at an earlier station, later segments cannot improve it.
            if (bestDist == 0.0 && segStart >= bestStation)
                break;

            double const localCut = (activeCutoff() + Tolerance::Distance) / mesh.m_distScale;
            DRange3d const segBox = DRange3d::From(p0, p1);
            if (BoxDistance3d(segBox, localMeshBox) > localCut)
                continue;

            bool inside = false;
            if (!mesh.ContainsPointIfClosed(p0, localMeshBox, tree, inside, isInterrupted, err))
                return false;
            if (inside)
                {
                updateBest(0.0, segStart);
                continue;
                }

            DSegment3d const localSeg = DSegment3d::From(p0, p1);
            bool const hasRay = segLen > Tolerance::Distance;
            DRay3d const localRay = hasRay ? DRay3d::FromOriginAndTarget(p0, p1) : DRay3d();
            double const fracEps = hasRay ? Tolerance::Fraction(segLen) : 0.0;
            DPoint3d const segPair[2] = { p0, p1 };

            auto evalFacet = [&]()
                {
                auto const& fPts = visitor->Point();
                if (fPts.size() < 3)
                    return;
                DRange3d const fBox = DRange3d::From(fPts.data(), static_cast<int>(fPts.size()));
                if (BoxDistance3d(segBox, fBox) > (activeCutoff() + Tolerance::Distance) / mesh.m_distScale)
                    return;

                if (hasRay)
                    {
                    FacetLocationDetail detail;
                    if (visitor->TryDRay3dIntersectionToFacetLocationDetail(localRay, detail)
                        && detail.a >= -fracEps && detail.a <= 1.0 + fracEps)
                        {
                        updateBest(0.0, segStart + std::clamp(detail.a, 0.0, 1.0) * segLen);
                        return;
                        }
                    }

                DPoint3d ptPoly, ptSeg;
                if (bsiPolygon_closestApproachBetweenPolygonAndLineString(
                        ptPoly, ptSeg, fPts.data(), static_cast<int>(fPts.size()), segPair, 2))
                    {
                    double const worldD = ptPoly.Distance(ptSeg) * mesh.m_distScale;
                    if (worldD <= activeCutoff() + Tolerance::Distance)
                        {
                        DPoint3d proj;
                        double frac = 0.0;
                        localSeg.ProjectPointBounded(proj, frac, ptSeg);
                        updateBest(worldD, segStart + std::clamp(frac, 0.0, 1.0) * segLen);
                        }
                    }
                };

            if (tree != nullptr)
                {
                hits.clear();
                tree->CollectInRange(hits, segBox, localCut);
                for (size_t readIdx : hits)
                    {
                    if ((++facetOps & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                        return false;
                    if (!visitor->MoveToFacetByReadIndex(readIdx))
                        continue;
                    evalFacet();
                    }
                }
            else if (CanScanDirectIndexedTriangles(*mesh.m_mesh))
                {
                DVec3d const segDir = DVec3d::FromStartEnd(p0, p1);
                double const segDirMagSq = segDir.MagnitudeSquared();
                if (!ScanDirectIndexedTriangles(*mesh.m_mesh, isInterrupted, err, [&](DPoint3dCR v0, DPoint3dCR v1, DPoint3dCR v2) -> int
                    {
                    double const curLocalCut = (activeCutoff() + Tolerance::Distance) / mesh.m_distScale;
                    double const minX = std::min({v0.x, v1.x, v2.x});
                    double const maxX = std::max({v0.x, v1.x, v2.x});
                    if (maxX < segBox.low.x - curLocalCut || minX > segBox.high.x + curLocalCut)
                        return 0;
                    double const minY = std::min({v0.y, v1.y, v2.y});
                    double const maxY = std::max({v0.y, v1.y, v2.y});
                    if (maxY < segBox.low.y - curLocalCut || minY > segBox.high.y + curLocalCut)
                        return 0;
                    double const minZ = std::min({v0.z, v1.z, v2.z});
                    double const maxZ = std::max({v0.z, v1.z, v2.z});
                    if (maxZ < segBox.low.z - curLocalCut || minZ > segBox.high.z + curLocalCut)
                        return 0;

                    if (hasRay)
                        {
                        double hitU = 0.0;
                        if (TryRayTriangleHitParam(p0, segDir, segDirMagSq, v0, v1, v2, hitU)
                            && hitU >= -fracEps && hitU <= 1.0 + fracEps)
                            {
                            updateBest(0.0, segStart + std::clamp(hitU, 0.0, 1.0) * segLen);
                            return 0;
                            }
                        }

                    DPoint3d const tri[3] = { v0, v1, v2 };
                    DPoint3d ptPoly, ptSeg;
                    if (bsiPolygon_closestApproachBetweenPolygonAndLineString(
                            ptPoly, ptSeg, tri, 3, segPair, 2))
                        {
                        double const worldD = ptPoly.Distance(ptSeg) * mesh.m_distScale;
                        if (worldD <= activeCutoff() + Tolerance::Distance)
                            {
                            DPoint3d proj;
                            double frac = 0.0;
                            localSeg.ProjectPointBounded(proj, frac, ptSeg);
                            updateBest(worldD, segStart + std::clamp(frac, 0.0, 1.0) * segLen);
                            }
                        }
                    return 0;
                    }))
                    return false;
                }
            else
                {
                visitor->Reset();
                while (visitor->AdvanceToNextFace())
                    {
                    if ((++facetOps & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                        return false;
                    evalFacet();
                    }
                }
            }
        }

    if (bestDist <= maxRadius + Tolerance::Distance)
        {
        outDist = bestDist;
        outStation = bestStation;
        }
    return true;
    }

} // namespace GeometryQuery

END_BENTLEY_DGN_NAMESPACE
