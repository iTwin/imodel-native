/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include "DgnPlatformInternal.h"
#include "GeometryQueryOpsInternal.h"
#include <Vu/VuApi.h>
#include <algorithm>
#include <cstring>
#include <limits>
#include <unordered_map>
#include <unordered_set>

BEGIN_BENTLEY_DGN_NAMESPACE

namespace GeometryQuery {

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
    double const clusterTol = std::max(absTol * 16.0, Tolerance::Distance);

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

        double const areaTol = std::max(Tolerance::ProjectedArea, DPoint3dOps::AreaToleranceXY(centeredRange, absTol));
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
                        if (!std::isfinite(area) || std::fabs(area) <= Tolerance::ProjectedArea)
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
                if (!std::isfinite(cross2) || std::fabs(cross2) <= 2.0 * Tolerance::ProjectedArea)
                    continue;
                if (isClosedSolid)
                    {
                    if (cross2 <= 2.0 * Tolerance::ProjectedArea)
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
            if (!std::isfinite(area2) || std::fabs(area2) <= 2.0 * Tolerance::ProjectedArea)
                continue;
            if (isClosedSolid && area2 <= 2.0 * Tolerance::ProjectedArea)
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
                if (reduced->CentroidAreaXY(centroid, area) && std::fabs(area) > Tolerance::ProjectedArea)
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

} // namespace GeometryQuery

END_BENTLEY_DGN_NAMESPACE
