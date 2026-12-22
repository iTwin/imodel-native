/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include "DgnPlatformInternal.h"
#include "GeometryQueryOpsInternal.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <list>
#include <unordered_map>

BEGIN_BENTLEY_DGN_NAMESPACE

namespace GeometryQuery {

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

namespace {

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
        if (!std::isfinite(detScale) || detScale <= Tolerance::Determinant)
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
                ref.m_entry->SetExactTriMesh(triMesh);
                }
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
            ref.m_entry->SetExactTriMesh(mesh);
            }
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
    Utf8StringR err,
    DSegment3d* witness = nullptr)
    {
    // SubGraphicRange broad-phase lower bound check before touching meshes/range trees.
    if (maxCutoffOrNeg >= 0.0 && solidA.m_hasBox && solidB.m_hasBox)
        {
        double boxDist = BoxDistance3d(solidA.m_worldBox, solidB.m_worldBox);
        if (boxDist > maxCutoffOrNeg + Tolerance::Distance)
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
    else if (xformA.Matrix().IsRigidSignedScale(rigidColsA, signedScaleA) && std::fabs(signedScaleA) > Tolerance::Scale)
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
    else if (xformB.Matrix().IsRigidSignedScale(rigidColsB, signedScaleB) && std::fabs(signedScaleB) > Tolerance::Scale)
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
        if (PolyfaceQuery::SearchIntersectionSegments(*evalA, *evalB, *evalTreeA, *evalTreeB, segs) && HasTransverseIntersectionSegment(segs, witness))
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
            if (witness)
                *witness = DSegment3d::From(pt, pt);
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
            if (witness)
                *witness = DSegment3d::From(pt, pt);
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
        // SearchClosestApproach tests d < cutoff, whereas DWithin includes the tolerance boundary.
        localCutoff = std::nextafter((maxCutoffOrNeg + Tolerance::Distance) / distScale, DBL_MAX);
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

    if (witness)
        *witness = closestSeg;
    double worldDist = closestSeg.Length() * distScale;
    outDist = (worldDist <= Tolerance::Distance) ? 0.0 : worldDist;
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
            if (SUCCESS != T_HOST.GetBRepGeometryAdmin()._GetVolumeProperties(*entity, volume, area, centroid, moments, iXY, iXZ, iYZ, Tolerance::BRepPropertyRelative)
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
            if (SUCCESS != T_HOST.GetBRepGeometryAdmin()._GetVolumeProperties(*entity, volume, area, centroid, moments, iXY, iXZ, iYZ, Tolerance::BRepPropertyRelative)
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
            if (SUCCESS != T_HOST.GetBRepGeometryAdmin()._GetAreaProperties(*entity, area, perimeter, centroid, moments, iXY, iXZ, iYZ, Tolerance::BRepPropertyRelative)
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
                if (!vol.IsValid() || std::fabs(vol.Value()) * detScale <= Tolerance::Volume)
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
            if (!std::isfinite(detScale) || detScale <= Tolerance::Determinant)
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
            if (!vol.IsValid() || std::fabs(vol.Value()) * detScale <= Tolerance::Volume)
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
        if (!std::isfinite(detScale) || detScale <= Tolerance::Determinant)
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

struct ConvexOperand
{
    ValidatedSolidMesh m_solid;
    bvector<DPoint3d> m_vertices;
    bvector<DVec3d> m_edges;
    ConvexClipPlaneSet m_planes;
    bool m_ownsTransformedMesh = false;

    bool Load(PreparedGeometry const& input, InterruptCheck const& interrupted, Utf8StringR err)
        {
        bvector<ResolvedEntryRef> refs;
        if (!CollectResolvedEntries(input, refs, interrupted, err))
            return false;
        if (refs.size() != 1)
            {
            err = "Expected one closed convex polyhedral solid per input.";
            return false;
            }
        if (!ValidateAndGetExactSolidMesh(refs.front(), m_solid, err))
            return false;
        if (!m_solid.m_meshToWorld.IsIdentity())
            {
            auto copy = m_solid.m_mesh->Clone();
            if (!copy.IsValid())
                {
                err = "Failed to clone the polyhedral solid.";
                return false;
                }
            copy->Transform(m_solid.m_meshToWorld);
            m_solid.m_mesh = copy;
            m_ownsTransformedMesh = true;
            m_solid.m_cachedTree = nullptr;
            m_solid.m_meshToWorld = Transform::FromIdentity();
            }

        auto& mesh = *m_solid.m_mesh;
        auto volume = mesh.ValidatedVolume();
        auto visitor = PolyfaceVisitor::Attach(mesh, false);
        if (!volume.IsValid() || !std::isfinite(volume.Value()) || std::fabs(volume.Value()) <= Tolerance::Volume || !visitor.IsValid())
            {
            err = "Expected a nondegenerate closed polyhedral solid.";
            return false;
            }
        mesh.BuildConvexClipPlaneSet(m_planes);
        bvector<bool> seen(mesh.GetPointCount(), false);
        size_t faces = 0;
        while (visitor->AdvanceToNextFace())
            {
            if (!CheckInterrupt(interrupted, err))
                return false;
            auto const& points = visitor->Point();
            auto const& indices = visitor->ClientPointIndex();
            if (points.size() != 3 || indices.size() != 3 || ++faces > m_planes.size())
                {
                err = "Expected nondegenerate triangular faces on a convex solid.";
                return false;
                }
            for (size_t i = 0; i < 3; ++i)
                {
                size_t const index = static_cast<size_t>(indices[i]);
                size_t const next = (i + 1) % 3;
                if (index >= seen.size())
                    {
                    err = "Invalid vertex index on convex solid.";
                    return false;
                    }
                if (!seen[index])
                    {
                    m_vertices.push_back(points[i]);
                    seen[index] = true;
                    }
                // Paired edges have opposite directions. Keep just one occurrence.
                if (index < static_cast<size_t>(indices[next]))
                    m_edges.push_back(DVec3d::FromStartEndNormalize(points[i], points[next]));
                }
            }
        if (faces < 4 || faces != m_planes.size() || m_vertices.size() < 4 || m_edges.empty())
            {
            err = "Invalid convex polyhedron boundary.";
            return false;
            }
        return true;
        }
};

bool EvaluateConvexPair(PreparedGeometry const& a, PreparedGeometry const& b, ConvexOperation op,
    double& result, GeometryQueryValue& witnesses, InterruptCheck const& interrupted, Utf8StringR err)
    {
    if (!ValidateSameFrame(a.m_value.m_frame, b.m_value.m_frame, err))
        return false;
    if (a.m_value.m_coordDim != 3 || b.m_value.m_coordDim != 3 || a.m_value.m_frame.m_kind == FrameKind::ModelLocal2d)
        {
        err = "Convex solid operations require 3D inputs.";
        return false;
        }
    size_t remaining = kMaxExactWorkUnits;
    auto charge = [&](size_t count)
        {
        if (count > remaining)
            {
            err = "Convex solid comparison exceeds the exact geometry work budget.";
            return false;
            }
        remaining -= count;
        return CheckInterrupt(interrupted, err);
        };
    auto contains = [&](ConvexOperand const& solid, ConvexOperand const& other, bool& inside)
        {
        inside = false;
        for (auto const& plane : solid.m_planes)
            {
            if (!charge(other.m_vertices.size()))
                return false;
            for (auto const& point : other.m_vertices)
                if (plane.GetNormal().DotProduct(point) < plane.GetDistance() - Tolerance::Distance)
                    return true;
            }
        inside = true;
        return true;
        };
    auto prepare = [&](PreparedGeometry const& input)
        {
        if (input.m_convexCache)
            {
            // Keep the work limit independent of cache history.
            auto const& cached = *input.m_convexCache;
            return charge(cached.m_planes.size() * cached.m_vertices.size());
            }
        auto solid = std::make_shared<ConvexOperand>();
        if (!solid->Load(input, interrupted, err))
            return false;
        bool convex;
        if (!contains(*solid, *solid, convex))
            return false;
        if (!convex)
            {
            err = "Non-convex solids are not supported.";
            return false;
            }
        if (input.m_pendingCacheBytes)
            {
            *input.m_pendingCacheBytes += sizeof(ConvexOperand) + solid->m_vertices.capacity() * sizeof(DPoint3d)
                + solid->m_edges.capacity() * sizeof(DVec3d) + solid->m_planes.capacity() * sizeof(ClipPlane);
            if (solid->m_ownsTransformedMesh)
                input.AccountMesh(*solid->m_solid.m_mesh);
            }
        input.m_convexCache = std::move(solid);
        return true;
        };
    if (!prepare(a) || !prepare(b))
        return false;
    auto const& left = *a.m_convexCache;
    auto const& right = *b.m_convexCache;
    if (op == ConvexOperation::Contains || op == ConvexOperation::Within)
        {
        bool inside;
        if (!(op == ConvexOperation::Contains ? contains(left, right, inside) : contains(right, left, inside)))
            return false;
        result = inside ? 1.0 : 0.0;
        return true;
        }
    if (op == ConvexOperation::ClosestPoints)
        {
        DSegment3d pair;
        if (!ComputeSolidPairDistance(left.m_solid, right.m_solid, -1.0, result, interrupted, err, &pair))
            return false;
        return witnesses.SetLineString(a.m_value.m_frame, pair.point[0], pair.point[1], err);
        }

    // Separating axes for convex polyhedra are face normals and edge cross products.
    // Compare both escape distances, not the interval intersection length (containment).
    result = DBL_MAX;
    auto project = [&](ConvexOperand const& solid, DVec3dCR axis)
        {
        double low = DBL_MAX, high = -DBL_MAX;
        for (auto const& point : solid.m_vertices)
            {
            double const d = axis.DotProduct(DVec3d::FromStartEnd(left.m_vertices.front(), point));
            low = std::min(low, d);
            high = std::max(high, d);
            }
        return std::make_pair(low, high);
        };
    auto testAxis = [&](DVec3dCR axis)
        {
        if (!charge(left.m_vertices.size() + right.m_vertices.size()))
            return false;
        auto const x = project(left, axis);
        auto const y = project(right, axis);
        result = std::min({result, x.second - y.first, y.second - x.first});
        if (result <= Tolerance::Distance)
            result = 0.0;
        return true;
        };
    for (auto solid : {&left, &right})
        for (auto const& plane : solid->m_planes)
            {
            if (!testAxis(plane.GetNormal()))
                return false;
            if (result == 0.0)
                return true;
            }
    for (auto const& u : left.m_edges)
        {
        if (!charge(right.m_edges.size()))
            return false;
        for (auto const& v : right.m_edges)
            {
            auto axis = DVec3d::FromCrossProduct(u, v);
            if (axis.Normalize() <= Tolerance::ParallelSine)
                continue;
            if (!testAxis(axis))
                return false;
            if (result == 0.0)
                return true;
            }
        }
    return true;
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
        if (elemBoxDist > maxCutoffOrNeg + Tolerance::Distance)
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
                if (activeCutoff >= 0.0 && subDist > activeCutoff + Tolerance::Distance)
                    continue;
                }

            double d = 0.0;
            double pairCutoff = (best < DBL_MAX)
                ? (activeCutoff >= 0.0 ? std::min(activeCutoff, best) : best)
                : activeCutoff;
            if (!ComputeSolidPairDistance(sa, sb, pairCutoff, d, isInterrupted, err))
                return false;

            if (d <= Tolerance::Distance)
                {
                outDist = 0.0;
                return true;
                }
            if (d < best)
                best = d;
            if (maxCutoffOrNeg >= 0.0 && best <= maxCutoffOrNeg + Tolerance::Distance)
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
    outResult = dist.has_value() && (*dist <= maxDistance + Tolerance::Distance);
    return true;
    }

} // namespace GeometryQuery

END_BENTLEY_DGN_NAMESPACE
