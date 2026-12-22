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

bool CollectResolvedEntries(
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
            if (part.m_entries.size() > kMaxEntriesPerValue - outRefs.size())
                {
                err = "Expanded geometry entry count exceeds work budget.";
                return false;
                }
            for (PreparedEntry const& child : part.m_entries)
                {
                if ((outRefs.size() & 0x3ffu) == 0 && !CheckInterrupt(isInterrupted, err))
                    return false;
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
                }
            }
        else
            {
            if (outRefs.size() >= kMaxEntriesPerValue)
                {
                err = "Expanded geometry entry count exceeds work budget.";
                return false;
                }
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

size_t CountCurveVectorPoints(CurveVectorCR cv)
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

double PointToSegmentDistance3d(DPoint3dCR p, DPoint3dCR a, DPoint3dCR b)
    {
    DSegment3d seg = DSegment3d::From(a, b);
    DPoint3d closest;
    double param = 0.0;
    seg.ProjectPointBounded(closest, param, p);
    return p.Distance(closest);
    }

double SegmentToSegmentDistance3d(DPoint3dCR a0, DPoint3dCR a1, DPoint3dCR b0, DPoint3dCR b1)
    {
    DSegment3d sA = DSegment3d::From(a0, a1);
    DSegment3d sB = DSegment3d::From(b0, b1);
    double fA = 0.0, fB = 0.0;
    DPoint3d pA, pB;
    DSegment3d::ClosestApproachBounded(fA, fB, pA, pB, sA, sB);
    return pA.Distance(pB);
    }

bool HasTransverseIntersectionSegment(bvector<DSegment3dSizeSize> const& segs, DSegment3d* witness)
    {
    uint32_t const transverseBit = static_cast<uint32_t>(DSegment3dOnFacets::HistoryBit::Transverse);
    for (DSegment3dSizeSize const& seg : segs)
        {
        if ((seg.GetCR().m_history & transverseBit) != 0)
            {
            if (witness)
                *witness = DSegment3d::From(seg.GetCR().point[0], seg.GetCR().point[0]);
            return true;
            }
        }
    return false;
    }

//=======================================================================================
// Closed Mesh Ray-Parity Point-In-Solid Test (multi-ray majority vote avoids edge grazing)
//=======================================================================================
static bool TryRayTriangleIntersectUnbounded(
    DPoint3dCR orig,
    DVec3dCR dir,
    DPoint3dCR v0,
    DPoint3dCR v1,
    DPoint3dCR v2,
    double dirMagSq,
    double& outT)
    {
    DVec3d const e1 = DVec3d::FromStartEnd(v0, v1);
    DVec3d const e2 = DVec3d::FromStartEnd(v0, v2);
    DVec3d const h = DVec3d::FromCrossProduct(dir, e2);
    double const a = e1.DotProduct(h);
    double const e1Sq = e1.MagnitudeSquared();
    double const e2Sq = e2.MagnitudeSquared();
    if (a * a <= 1e-24 * dirMagSq * e1Sq * e2Sq)
        return false;
    double const f = 1.0 / a;
    DVec3d const s = DVec3d::FromStartEnd(v0, orig);
    double const u = f * s.DotProduct(h);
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

static size_t CountUniqueSortedHits(bvector<double>& hits)
    {
    std::sort(hits.begin(), hits.end());
    size_t uniqueHits = 0;
    double lastUnique = 0.0;
    for (double hit : hits)
        {
        // A fixed ray-hit window can collapse both sides of a thin wall into one crossing.
        double const roundoff = 64.0 * std::numeric_limits<double>::epsilon() * hit;
        if (uniqueHits == 0 || hit - lastUnique > std::clamp(roundoff, Tolerance::Distance, Tolerance::RayHit))
            {
            ++uniqueHits;
            lastUnique = hit;
            }
        }
    return uniqueHits;
    }

bool IsPointStrictlyInsideClosedMesh(
    DPoint3dCR pt,
    PolyfaceQueryCR mesh,
    PolyfaceIndexedHeapRangeTree* tree,
    bool& outInside,
    InterruptCheck const& isInterrupted,
    Utf8StringR err,
    bool requireBidirectional)
    {
    outInside = false;
    DRange3d range = mesh.PointRange();
    if (range.IsNull() || !range.IsContained(pt))
        return true;

    // 3 nearly-axis-aligned irrational-slope ray directions:
    // - Nonzero incommensurate transverse components avoid grazing axis-aligned edges and vertices.
    // - Tight ray bounding tubes prune O(F) facet scans down to O(log F) via PolyfaceIndexedHeapRangeTree
    //   and reject >99.9% of triangles with 4 float compares on direct indexed-triangle scans.
    static DVec3d const kRays[3] = {
        DVec3d::From(1.0, 1.3719283e-5, 2.9182736e-5),
        DVec3d::From(2.3194817e-5, 1.0, -1.7382914e-5),
        DVec3d::From(-1.9728391e-5, 2.7182818e-5, 1.0)
    };
    static double const kRayMagSq[3] = {
        kRays[0].MagnitudeSquared(),
        kRays[1].MagnitudeSquared(),
        kRays[2].MagnitudeSquared()
    };

    double const maxRayDist = range.low.Distance(range.high) + 1.0;

    // Single-pass direct indexed-triangle fast path when no range tree is built.
    // Avoids 3 full PolyfaceVisitor passes and per-face copies on large terrain/site meshes.
    if (tree == nullptr
        && mesh.GetMeshStyle() == MESH_ELM_STYLE_INDEXED_FACE_LOOPS
        && mesh.GetPointCP() != nullptr
        && mesh.GetPointIndexCP() != nullptr)
        {
        uint32_t const numPerFace = mesh.GetNumPerFace();
        if (numPerFace == 3 || numPerFace == 0)
            {
            DPoint3dCP const pts = mesh.GetPointCP();
            size_t const nPts = mesh.GetPointCount();
            int32_t const* const idx = mesh.GetPointIndexCP();
            size_t const nIdx = mesh.GetPointIndexCount();
            double const tubeMargin = 4e-5 * maxRayDist + 1e-4;
            double const xLo = pt.x - tubeMargin, xHi = pt.x + tubeMargin;
            double const yLo = pt.y - tubeMargin, yHi = pt.y + tubeMargin;
            double const zLo = pt.z - tubeMargin, zHi = pt.z + tubeMargin;

            bvector<double> fwdHits[3];
            bvector<double> bwdHits[3];
            bool allTriangles = true;

            auto testTriangle = [&](DPoint3dCR p0, DPoint3dCR p1, DPoint3dCR p2)
                {
                double const minX = std::min({p0.x, p1.x, p2.x});
                double const maxX = std::max({p0.x, p1.x, p2.x});
                double const minY = std::min({p0.y, p1.y, p2.y});
                double const maxY = std::max({p0.y, p1.y, p2.y});
                double const minZ = std::min({p0.z, p1.z, p2.z});
                double const maxZ = std::max({p0.z, p1.z, p2.z});

                // Ray 0 (~+X)
                if (minY <= yHi && maxY >= yLo && minZ <= zHi && maxZ >= zLo
                    && (requireBidirectional || maxX >= pt.x - Tolerance::Distance))
                    {
                    double t = 0.0;
                    if (TryRayTriangleIntersectUnbounded(pt, kRays[0], p0, p1, p2, kRayMagSq[0], t))
                        {
                        if (t > Tolerance::Distance)
                            fwdHits[0].push_back(t);
                        else if (requireBidirectional && t < -Tolerance::Distance)
                            bwdHits[0].push_back(-t);
                        }
                    }
                // Ray 1 (~+Y)
                if (minX <= xHi && maxX >= xLo && minZ <= zHi && maxZ >= zLo
                    && (requireBidirectional || maxY >= pt.y - Tolerance::Distance))
                    {
                    double t = 0.0;
                    if (TryRayTriangleIntersectUnbounded(pt, kRays[1], p0, p1, p2, kRayMagSq[1], t))
                        {
                        if (t > Tolerance::Distance)
                            fwdHits[1].push_back(t);
                        else if (requireBidirectional && t < -Tolerance::Distance)
                            bwdHits[1].push_back(-t);
                        }
                    }
                // Ray 2 (~+Z)
                if (minX <= xHi && maxX >= xLo && minY <= yHi && maxY >= yLo
                    && (requireBidirectional || maxZ >= pt.z - Tolerance::Distance))
                    {
                    double t = 0.0;
                    if (TryRayTriangleIntersectUnbounded(pt, kRays[2], p0, p1, p2, kRayMagSq[2], t))
                        {
                        if (t > Tolerance::Distance)
                            fwdHits[2].push_back(t);
                        else if (requireBidirectional && t < -Tolerance::Distance)
                            bwdHits[2].push_back(-t);
                        }
                    }
                };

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
                    testTriangle(pts[i0], pts[i1], pts[i2]);
                    }
                }
            else
                {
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
                    if (faceLen != 3)
                        {
                        allTriangles = false;
                        break;
                        }
                    if ((++faceOps & 0x3ffu) == 0 && !CheckInterrupt(isInterrupted, err))
                        return false;
                    int32_t const i0 = std::abs(idx[start]) - 1;
                    int32_t const i1 = std::abs(idx[start + 1]) - 1;
                    int32_t const i2 = std::abs(idx[start + 2]) - 1;
                    if (i0 < 0 || i1 < 0 || i2 < 0
                        || static_cast<size_t>(i0) >= nPts
                        || static_cast<size_t>(i1) >= nPts
                        || static_cast<size_t>(i2) >= nPts)
                        continue;
                    testTriangle(pts[i0], pts[i1], pts[i2]);
                    }
                }

            if (allTriangles)
                {
                int insideVotes = 0;
                for (int r = 0; r < 3; ++r)
                    {
                    size_t const fwdUnique = CountUniqueSortedHits(fwdHits[r]);
                    if (requireBidirectional)
                        {
                        size_t const bwdUnique = CountUniqueSortedHits(bwdHits[r]);
                        if ((fwdUnique & 1u) != 0u && (bwdUnique & 1u) != 0u)
                            ++insideVotes;
                        }
                    else if ((fwdUnique & 1u) != 0u)
                        {
                        ++insideVotes;
                        }
                    }
                outInside = (insideVotes >= 2);
                return true;
                }
            }
        }

    PolyfaceVisitorPtr visitor = PolyfaceVisitor::Attach(mesh, false);
    if (!visitor.IsValid())
        return true;

    bvector<size_t> candidateFacets;
    int insideVotes = 0;
    for (int r = 0; r < 3; ++r)
        {
        if (!CheckInterrupt(isInterrupted, err))
            return false;
        DRay3d const ray = DRay3d::FromOriginAndVector(pt, kRays[r]);
        bvector<double> fwdParams;
        bvector<double> bwdParams;
        FacetLocationDetail detail;
        size_t hitOps = 0;
        if (tree != nullptr)
            {
            DPoint3d const rayEnd = DPoint3d::FromSumOf(pt, kRays[r], maxRayDist);
            DPoint3d const rayStart = requireBidirectional
                ? DPoint3d::FromSumOf(pt, kRays[r], -maxRayDist)
                : pt;
            DRange3d const rayBox = DRange3d::From(rayStart, rayEnd);
            candidateFacets.clear();
            tree->CollectInRange(candidateFacets, rayBox, Tolerance::Distance);
            for (size_t readIdx : candidateFacets)
                {
                if ((++hitOps & 0x3fu) == 0 && !CheckInterrupt(isInterrupted, err))
                    return false;
                if (visitor->MoveToFacetByReadIndex(readIdx)
                    && visitor->TryDRay3dIntersectionToFacetLocationDetail(ray, detail))
                    {
                    if (detail.a > Tolerance::Distance)
                        fwdParams.push_back(detail.a);
                    else if (requireBidirectional && detail.a < -Tolerance::Distance)
                        bwdParams.push_back(-detail.a);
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
                if (detail.a > Tolerance::Distance)
                    fwdParams.push_back(detail.a);
                else if (requireBidirectional && detail.a < -Tolerance::Distance)
                    bwdParams.push_back(-detail.a);
                }
            }
        // Deduplicate nearly identical hit parameters caused by shared triangle edges.
        size_t const fwdUnique = CountUniqueSortedHits(fwdParams);
        if (requireBidirectional)
            {
            size_t const bwdUnique = CountUniqueSortedHits(bwdParams);
            if ((fwdUnique & 1u) != 0u && (bwdUnique & 1u) != 0u)
                ++insideVotes;
            }
        else if ((fwdUnique & 1u) != 0u)
            {
            ++insideVotes;
            }
        }
    outInside = (insideVotes >= 2);
    return true;
    }

// Collect one referenced vertex per connected shell component of a closed polyface,
// ignoring unreferenced orphan points in the vertex array.
bool CollectConnectedShellRepresentatives(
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

bool ComputeEffectiveChordTolerance(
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
        if (!std::isfinite(maxScale) || maxScale <= Tolerance::Scale)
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
        double const minRatio = isSurfaceOrSolid ? Tolerance::MinSurfaceChordRatio : Tolerance::MinCurveChordRatio;
        if (std::isfinite(diag) && diag > 0.0 && outLocalTol < diag * minRatio)
            {
            err = "chordTolerance is too small relative to geometry extent and exceeds the tessellation budget.";
            return false;
            }
        }
    return true;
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

bool FacetSolidPrimitiveAtLocalOrigin(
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

bool FacetSurfaceAtLocalOrigin(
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

bool FacetRegionAtLocalOrigin(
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

bool FacetBRepAtLocalOrigin(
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

namespace {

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

} // anonymous namespace

Transform ComputeBRepTotalTransform(ResolvedEntryRef const& ref)
    {
    return ref.m_isPart
        ? Transform::FromProduct(ref.m_transform, ref.m_entry->m_source->m_transform)
        : ref.m_entry->m_source->m_transform;
    }

bool RestoreBRepForEntry(ResolvedEntryRef const& ref, IBRepEntityPtr& outEntity, Utf8StringR err)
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
    targetFrame.m_srid = input.m_frame.m_srid;
    if (input.m_frame.m_kind != FrameKind::UnframedOgc && input.m_frame != targetFrame)
        {
        err.Sprintf("Cannot reassign geometry already in frame '%s' to different frame '%s'; iModel_in_frame does not reproject.",
            input.m_frame.ToFrameIdString().c_str(), targetFrame.ToFrameIdString().c_str());
        return false;
        }
    outValue = input;
    outValue.m_frame = targetFrame;
    return true;
    }

} // namespace GeometryQuery

END_BENTLEY_DGN_NAMESPACE
