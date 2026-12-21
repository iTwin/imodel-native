/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#pragma once

#include <DgnPlatform/DgnPlatform.h>
#include <DgnPlatform/ElementGeometry.h>
#include <GeomSerialization/GeomLibsFlatBufferApi.h>
#include <cstring>
#include <functional>
#include <optional>

BEGIN_BENTLEY_DGN_NAMESPACE

namespace GeometryQuery {

//=======================================================================================
// 128-bit dual-lane FNV/Murmur-style hash & canonical double-bit helper for thread-local
// geometry LRU caches (always paired with exact key equality comparison).
//=======================================================================================
struct Hash128
{
    uint64_t m_h1 = 14695981039346656037ull;
    uint64_t m_h2 = 0x9e3779b97f4a7c15ull;

    void MixBytes(void const* data, size_t len)
        {
        Byte const* p = static_cast<Byte const*>(data);
        size_t i = 0;
        for (; i + sizeof(uint64_t) <= len; i += sizeof(uint64_t))
            {
            uint64_t word = 0;
            std::memcpy(&word, p + i, sizeof(uint64_t));
            m_h1 = (m_h1 ^ word) * 1099511628211ull;
            m_h2 = (m_h2 ^ (word + 0x517cc1b727220a95ull)) * 0xbf58476d1ce4e5b9ull;
            }
        for (; i < len; ++i)
            {
            m_h1 = (m_h1 ^ static_cast<uint64_t>(p[i])) * 1099511628211ull;
            m_h2 = (m_h2 ^ static_cast<uint64_t>(p[i])) * 0x94d049bb133111ebull;
            }
        m_h1 ^= static_cast<uint64_t>(len);
        m_h2 ^= (static_cast<uint64_t>(len) * 0x9e3779b97f4a7c15ull);
        }

    void MixUInt64(uint64_t v)
        {
        MixBytes(&v, sizeof(v));
        }
};

inline uint64_t CanonicalDoubleBits(double v)
    {
    double const norm = (v == 0.0) ? 0.0 : v;
    uint64_t bits = 0;
    std::memcpy(&bits, &norm, sizeof(bits));
    return bits;
    }

// Explicit resource caps for primary-connection work bounding.
static constexpr size_t kMaxSerializedValueBytes     = 64u * 1024u * 1024u;
static constexpr size_t kMaxEntriesPerValue          = 250000u;
static constexpr size_t kMaxPartDefinitionsPerValue  = 50000u;
static constexpr size_t kMaxCursorCacheBytes         = 64u * 1024u * 1024u;
static constexpr size_t kMaxCandidateRows            = 5000000u;
static constexpr size_t kMaxExactWorkUnits           = 10000000u;
static constexpr size_t kMaxFacetCount               = 1000000u;

using InterruptCheck = std::function<bool()>;

//=======================================================================================
// Coordinate frame identity, carried independently of SRID.
//=======================================================================================
enum class FrameKind : uint8_t
{
    Spatial3d    = 1,
    ModelLocal3d = 2,
    ModelLocal2d = 3,
    UnframedOgc  = 4,
};

struct GeometryFrame
{
    FrameKind m_kind    = FrameKind::UnframedOgc;
    uint64_t  m_modelId = 0; // 0 for Spatial3d / UnframedOgc; DgnModelId raw value for model-local frames.
    int32_t   m_srid    = 0;

    bool operator==(GeometryFrame const& rhs) const
        {
        return m_kind == rhs.m_kind && m_modelId == rhs.m_modelId && m_srid == rhs.m_srid;
        }
    bool operator!=(GeometryFrame const& rhs) const {return !(*this == rhs);}

    Utf8String ToFrameIdString() const;
    static bool TryParseFrameId(Utf8CP text, GeometryFrame& outFrame, Utf8StringR err);
    static bool AreCompatible(GeometryFrame const& a, GeometryFrame const& b, Utf8StringR err);
};

//=======================================================================================
// Provenance and type tags for self-contained geometry values.
//=======================================================================================
enum class SourceKind : uint8_t
{
    ElementStream      = 1,
    SingleEntry        = 2,
    Ogc                = 3,
    DerivedFootprint   = 4,
    DerivedTessellated = 5,
};

enum class OgcType : uint8_t
{
    None               = 0,
    Point              = 1,
    LineString         = 2,
    Polygon            = 3,
    MultiPoint         = 4,
    MultiLineString    = 5,
    MultiPolygon       = 6,
    GeometryCollection = 7,
};

enum class EntryKind : uint8_t
{
    Point           = 1,
    MultiPoint      = 2,
    LineString      = 3,
    Polygon         = 4,
    CurvePrimitive  = 5,
    CurveVector     = 6,
    SolidPrimitive  = 7,
    Polyface        = 8,
    BsplineSurface  = 9,
    BRepEntity      = 10,
    TextString      = 11,
    Image           = 12,
    PartInstance    = 13,
    EmptyOgc        = 14,
};

Utf8CP EntryKindToString(EntryKind kind);
Utf8CP OgcTypeToPostGisName(OgcType type);
Utf8CP SourceKindToString(SourceKind kind);

//=======================================================================================
// A single primitive stored either directly in query space or in part-local space.
//=======================================================================================
struct GeometryEntry
{
    EntryKind        m_kind              = EntryKind::EmptyOgc;
    OgcType          m_ogcType           = OgcType::None;
    uint32_t         m_partIndex         = UINT32_MAX; // Valid when m_kind == EntryKind::PartInstance
    uint64_t         m_subCategoryId            = 0;
    uint32_t         m_geometryClass            = 0;
    bool             m_hasSubRange              = false;
    bool             m_hasExplicitGeometryClass = false;
    DRange3d         m_subRange                 = DRange3d::NullRange();
    Transform        m_transform         = Transform::FromIdentity(); // PartInstance->query or BRep->query
    Utf8String       m_entryPath;
    bvector<Byte>    m_payload;          // BentleyGeometryFlatBuffer (for IGeometry kinds) or FB::BRepData (for BRepEntity)
    IGeometryPtr     m_liveGeom;         // Optional in-memory IGeometry retained to skip FlatBuffer round-trips

    size_t EstimateMemoryBytes() const;
};

//=======================================================================================
// Deduplicated part-local geometry stored at most once per referenced GeometryPartId.
//=======================================================================================
struct PartDefinition
{
    uint64_t               m_partId   = 0;
    DRange3d               m_localBox = DRange3d::NullRange();
    bvector<GeometryEntry> m_entries; // Coordinates in part-local space.

    size_t EstimateMemoryBytes() const
        {
        size_t total = sizeof(*this) + (m_entries.capacity() - m_entries.size()) * sizeof(GeometryEntry);
        for (auto const& entry : m_entries)
            total += entry.EstimateMemoryBytes();
        return total;
        }
};

//=======================================================================================
// Self-contained, versioned Binary value ("IMGQ" v1) passed across ECSQL/SQLite.
// Independent of DgnDb and safe across CTEs, sorting, temp B-trees, and stepAsync.
//=======================================================================================
struct GeometryQueryValue
{
    static constexpr uint16_t kFormatVersion = 1;
    static constexpr uint8_t  kFlagHasBBox         = 1u << 0;
    static constexpr uint8_t  kFlagIsEmpty         = 1u << 1;
    static constexpr uint8_t  kFlagIsOgcCompatible = 1u << 2;

    GeometryFrame           m_frame;
    uint8_t                 m_coordDim               = 3; // 2 or 3
    SourceKind              m_sourceKind             = SourceKind::Ogc;
    OgcType                 m_ogcRootType            = OgcType::None;
    bool                    m_hasBBox                = false;
    bool                    m_isEmpty                = true;
    bool                    m_isOgcCompatible        = false;
    double                  m_approximationTolerance = 0.0;
    DRange3d                m_bbox                   = DRange3d::NullRange();
    bvector<PartDefinition> m_parts;
    bvector<GeometryEntry>  m_entries;

    bool Serialize(bvector<Byte>& outBytes, Utf8StringR err) const;
    static bool Deserialize(Byte const* data, size_t size, GeometryQueryValue& outVal, Utf8StringR err);

    //! Fast O(1) header-only inspection without decoding parts or entry payloads.
    struct HeaderInfo
    {
        GeometryFrame m_frame;
        uint8_t       m_coordDim               = 3;
        SourceKind    m_sourceKind             = SourceKind::Ogc;
        OgcType       m_ogcRootType            = OgcType::None;
        bool          m_hasBBox                = false;
        bool          m_isEmpty                = true;
        bool          m_isOgcCompatible        = false;
        double        m_approximationTolerance = 0.0;
        DRange3d      m_bbox                   = DRange3d::NullRange();
    };

    static bool IsGeometryQueryBlob(void const* data, int size);
    static bool TryExtractHeader(void const* data, int size, HeaderInfo& outHeader, Utf8StringR err);

    //! Serialize a 64-byte framed bounding box ('IMGB') for non-Spatial3d frames
    //! (ModelLocal3d / ModelLocal2d) so ElementGeometry.BBox preserves frame identity.
    static void SerializeFramedBBox(GeometryFrame const& frame, DRange3dCR box, bvector<Byte>& outBytes);

    //! Accept either a 48-byte AxisAlignedBox3d (Spatial3d, e.g. ElementGeometry.BBox / iModel_bbox),
    //! a 64-byte framed bbox ('IMGB'), or a GeometryQueryValue blob ('IMGQ'),
    //! returning its conservative query range and frame.
    static bool TryExtractQueryRangeAndFrame(void const* data, int size, DRange3dR outRange, GeometryFrame& outFrame, bool& outIsEmpty, Utf8StringR err);

    size_t EstimateMemoryBytes() const;
    void RecomputeFlagsAndBBox();
    bool SetLineString(GeometryFrame const&, DPoint3dCR start, DPoint3dCR end, Utf8StringR err);
    bool SetPoint(GeometryFrame const&, uint8_t coordDim, DPoint3dCR pt, Utf8StringR err);
    void SetEmptyPoint(GeometryFrame const&, uint8_t coordDim);
};

//=======================================================================================
// Decoded entry with lazily built acceleration structures (cached via SQLite auxdata or cursor).
//=======================================================================================
struct PreparedGeometry;
struct OgcAtom;
struct General3dGeometrySet;
struct ConvexOperand;

struct PreparedEntry
{
    PreparedGeometry const&                  m_owner;
    GeometryEntry const*                     m_source;
    mutable IGeometryPtr                     m_geom;              // Decoded once for IGeometry-backed kinds
    mutable PolyfaceHeaderPtr                m_mesh;              // Cached PolyfaceHeaderPtr (same pointer as m_geom->GetAsPolyfaceHeader())
    mutable PolyfaceIndexedHeapRangeTreePtr  m_rangeTree;         // Built lazily on first mesh search
    mutable PolyfaceHeaderPtr                m_exactTriMesh;      // Cached exact triangulated mesh (planar SolidPrimitive or untriangulated Polyface)
    mutable PolyfaceIndexedHeapRangeTreePtr  m_exactTriRangeTree; // Built lazily for m_exactTriMesh
    mutable DRange3d                         m_range = DRange3d::NullRange();
    mutable bool                             m_hasRange = false;

    PreparedEntry(PreparedGeometry const&, GeometryEntry const&);
    bool EnsureDecoded(Utf8StringR err) const;
    IGeometryPtr GetGeometry() const;
    PolyfaceHeaderPtr GetMesh() const;
    PolyfaceIndexedHeapRangeTree* GetOrBuildRangeTree() const;
    void SetExactTriMesh(PolyfaceHeaderPtr const&) const;
    DRange3d GetRange() const;
};

struct PreparedPart
{
    PartDefinition const*  m_source = nullptr;
    bvector<PreparedEntry> m_entries;
};

struct PreparedGeometry : NonCopyableClass
{
    GeometryQueryValue     m_value;
    bvector<PreparedPart>  m_parts;
    bvector<PreparedEntry> m_entries;
    mutable std::shared_ptr<bvector<OgcAtom>> m_ogcAtomCache;
    mutable std::shared_ptr<General3dGeometrySet> m_general3dCache;
    mutable std::shared_ptr<ConvexOperand const> m_convexCache;
    size_t GetGeneral3dCacheBytes() const;

    // Engaged only while the scalar LRU retains this value. Charge new allocations
    // once, without walking an unchanged assembly on every cache hit.
    mutable std::optional<size_t> m_pendingCacheBytes;
    size_t m_chargedGeneral3dBytes = 0;
    size_t EstimateBaseBytes() const;
    void AccountMesh(PolyfaceHeaderR mesh) const;
    PolyfaceIndexedHeapRangeTreePtr BuildRangeTree(PolyfaceHeaderR mesh) const;

    static std::unique_ptr<PreparedGeometry> CreateFromBlob(void const* data, int size, Utf8StringR err);
    static std::unique_ptr<PreparedGeometry> CreateFromValue(GeometryQueryValue&& val);

    bool EnsureAllDecoded(InterruptCheck const& isInterrupted, Utf8StringR err);
};

size_t EstimateCurveVectorBytes(CurveVectorCR);
size_t EstimateMeshBytes(PolyfaceHeaderR);
size_t EstimateRangeTreeBytes(PolyfaceIndexedHeapRangeTree&);

//=======================================================================================
// Strict OGC WKT / WKB 2D & 3D interchange (PostGIS 3.5 compatible subset).
//=======================================================================================
bool ParseWkt(Utf8CP wkt, int32_t srid, GeometryQueryValue& outVal, Utf8StringR err);
bool ParseWkb(Byte const* data, size_t size, int32_t srid, GeometryQueryValue& outVal, Utf8StringR err);
bool WriteWkt(GeometryQueryValue const& val, Utf8StringR outWkt, Utf8StringR err);
bool WriteWkb(GeometryQueryValue const& val, bvector<Byte>& outWkb, Utf8StringR err);
bool ParseGeoJson(Utf8CP json, int32_t srid, GeometryQueryValue& outVal, Utf8StringR err);
bool WriteGeoJson(GeometryQueryValue const& val, Utf8StringR outJson, Utf8StringR err);

// Helper for extracting linear polygon/ring coordinates from a CurveVector.
struct LinearOgcMember
{
    enum class Kind : uint8_t
    {
        Point      = 1,
        LineString = 2,
        Polygon    = 3,
    };

    Kind                       m_kind = Kind::Point;
    DPoint3d                   m_point = DPoint3d::FromZero();
    bvector<DPoint3d>          m_linePoints;
    bvector<bvector<DPoint3d>> m_polygonRings;
    CurveVectorPtr             m_polygonCv;
};

IGeometryPtr DecodeEntryIGeometry(GeometryEntry const& entry);
bool IsLinearCurvePrimitive(ICurvePrimitiveCR prim);
bool IsLinearCurveVector(CurveVectorCR cv);
bool IsSingleOgcPolygonCurveVector(CurveVectorCR cv);
bool TryDecomposeLinearCurveVectorToOgc(CurveVectorCR cv, OgcType& outOgcType, bvector<LinearOgcMember>& outMembers, Utf8StringR err);
bool InferLinearCurveVectorOgcType(CurveVectorCR cv, OgcType& outOgcType);
bool TryExtractSinglePoint(ICurvePrimitiveCR prim, DPoint3dR outPt);
bool TryExtractLineStringPoints(ICurvePrimitiveCR prim, bvector<DPoint3d>& outPts);
bool TryExtractCurveVectorLinePoints(CurveVectorCR cv, bvector<DPoint3d>& outPts);

} // namespace GeometryQuery

END_BENTLEY_DGN_NAMESPACE
