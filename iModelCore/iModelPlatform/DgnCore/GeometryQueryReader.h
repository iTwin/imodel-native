/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#pragma once

#include "GeometryQueryValue.h"
#include <list>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>

BEGIN_BENTLEY_DGN_NAMESPACE

namespace GeometryQuery {

//=======================================================================================
// Lightweight element metadata read directly from SQLite tables without loading DgnElement
// or decompressing GeometryStream.
//=======================================================================================
struct ElementGeometryMeta
{
    DgnElementId  m_elementId;
    DgnModelId    m_modelId;
    DgnCategoryId m_categoryId;
    ECClassId     m_classId;
    bool          m_is3d              = true;
    bool          m_inSpatialIndex    = false;
    bool          m_hasPlacement      = false;
    bool          m_hasGeometryStream = false;
    uint8_t       m_coordDim          = 3;
    GeometryFrame m_frame;
    Transform     m_placementTransform = Transform::FromIdentity();
    DRange3d      m_placementRange     = DRange3d::NullRange();
};

//=======================================================================================
// Cached entry for a nonindexed spatial 3D element.
//=======================================================================================
struct NonIndexedSpatialElement
{
    DgnElementId m_elementId;
    DgnModelId   m_modelId;
    bool         m_hasRange   = false;
    DRange3d     m_range      = DRange3d::NullRange();
    uint64_t     m_classId    = 0;
    uint64_t     m_categoryId = 0;
};

struct IndexedSpatialElement
{
    uint64_t m_elementId;
    DRange3d m_range;
    uint64_t m_classId = 0;
};

struct CategorySpatialElement
{
    uint64_t m_elementId = 0;
    uint64_t m_modelId   = 0;
    uint64_t m_classId   = 0;
    bool     m_hasRange  = false;
    DRange3d m_range     = DRange3d::NullRange();
};

//=======================================================================================
// O(1) mutation stamp combining external file changes (SQLITE_FCNTL_DATA_VERSION),
// same-connection row modifications, and BeSQLite transaction/savepoint/changeset epochs.
//=======================================================================================
struct DbMutationStamp
{
    uint32_t m_fileDataVersion    = 0;
    int64_t  m_totalModifiedRows  = 0;
    uint64_t m_localMutationEpoch = 0;

    bool operator==(DbMutationStamp const& rhs) const
        {
        return m_fileDataVersion == rhs.m_fileDataVersion
            && m_totalModifiedRows == rhs.m_totalModifiedRows
            && m_localMutationEpoch == rhs.m_localMutationEpoch;
        }
    bool operator!=(DbMutationStamp const& rhs) const {return !(*this == rhs);}
};

//=======================================================================================
// Per-DgnDb cache of 3D model frames and nonindexed spatial 3D elements,
// invalidated automatically on any external commit, local DML, rollback, or changeset apply.
//=======================================================================================
struct SharedNonIndexedSpatialCache
{
    struct Models3d
        {
        std::unordered_set<uint64_t> m_spatial;
        std::unordered_set<uint64_t> m_local;
        };

    std::mutex                                               m_mutex;
    DbMutationStamp                                          m_stamp;
    bool                                                     m_spatialModelsValid = false;
    std::shared_ptr<Models3d const>                          m_models3d;
    bool                                                     m_elementsValid = false;
    std::shared_ptr<bvector<NonIndexedSpatialElement> const> m_elements;

    // Only direct stream entries: part instances can have different world transforms.
    struct BRepFacets
        {
        DgnElementId m_elementId;
        Utf8String m_entryPath;
        double m_chordTolerance;
        PolyfaceHeaderPtr m_mesh;
        int8_t m_closedState;
        size_t m_bytes;
        };
    DbMutationStamp m_facetStamp;
    std::list<BRepFacets> m_facets;
    size_t m_facetBytes = 0;
};

//=======================================================================================
// Optional spatial range filter used by bounded distance queries (Nearest3d/Nearest2d,
// Corridor) to prune GeometryPart instances and primitives whose world bounding boxes
// lie strictly beyond m_maxDistance (or outside the corridor tube), and to skip
// non-mathematical annotations (TextString/Image).
//=======================================================================================
struct SpatialRangeFilter
{
    DRange3d                 m_queryBox    = DRange3d::NullRange();
    double                   m_maxDistance = 0.0;
    bool                     m_is2d        = false;
    bvector<DPoint3d> const* m_corridorPts = nullptr;

    bool Prunes(DRange3dCR worldBox) const;
};

//=======================================================================================
// Optional symbology filter pushed down from GeomVLib.GeometryEntries WHERE clauses
// so non-matching stream primitives skip decoding and FlatBuffer serialization while
// preserving deterministic EntryPath numbering.
//=======================================================================================
struct EntryFilter
{
    bool     m_hasGeometryClass = false;
    uint32_t m_geometryClass    = 0;
    bool     m_hasSubCategoryId = false;
    uint64_t m_subCategoryId    = 0;

    bool Matches(uint64_t subCategoryId, uint32_t geometryClass) const
        {
        return (!m_hasGeometryClass || geometryClass == m_geometryClass)
            && (!m_hasSubCategoryId || subCategoryId == m_subCategoryId);
        }
};

// Borrows a decompressed stream. Part references are returned without loading their definitions.
struct GeometryStreamEntryIterator : NonCopyableClass
{
private:
    GeometryStreamIO::Collection m_ops;
    GeometryStreamIO::Iterator   m_next;
    Render::GeometryParams       m_params;
    bool                         m_hasExplicitGeometryClass = false;
    size_t                       m_entrySeq = 0;
    size_t                       m_scannedOps = 0;

public:
    GeometryStreamEntryIterator(GeometryStreamCR stream, DgnCategoryId categoryId);

    DbResult Next(GeometryEntry& entry, DgnGeometryPartId& partId, InterruptCheck const& isInterrupted, Utf8StringR err,
        EntryFilter const& filter, TransformCR baseTransform, bool is2d, bool deferPayloadSerialization,
        SpatialRangeFilter const* rangeFilter = nullptr, bool needEntryPath = true);

    DbResult NextLocal(GeometryEntry& entry, DgnGeometryPartId& partId, InterruptCheck const& isInterrupted, Utf8StringR err,
        EntryFilter const& filter = {}, bool needEntryPath = true)
        {
        return Next(entry, partId, isInterrupted, err, filter, Transform::FromIdentity(), false, true, nullptr, needEntryPath);
        }
};

// Only complete part definitions enter the LRU. A stopped scan owns its unfinished prefix.
struct GeometryPartCursor : NonCopyableClass
{
    GeometryStream                             m_stream;
    std::optional<GeometryStreamEntryIterator> m_decoder;
    std::shared_ptr<PartDefinition>            m_part;
    size_t                                     m_index = 0;
    size_t                                     m_bytes = 0;
};

//=======================================================================================
// Cursor-scoped geometry stream reader & cache.
//
// Invariants:
// - NEVER calls DgnElements::GetElement / DgnDb::Elements().Get<...>.
// - NEVER uses CachedStatement / CachedECSqlStatement (avoids StatementCache deadlock).
// - NEVER uses ECSqlStatement (avoids ECDb::Impl::m_mutex re-entrancy inside virtual-table callbacks).
// - NEVER calls Render::GeometryParams::Resolve (no display appearance or subcategory loads).
// - NEVER creates TextString via TextString::Create(m_db).
// - Owns its own SnappyFromMemory decompression buffer and bounded part/nonindexed caches
//   scoped strictly to the owning virtual-table cursor lifetime.
//=======================================================================================
struct GeometryStreamCursorReader : NonCopyableClass
{
private:
    BeSQLite::EC::ECDbR            m_db;
    BeSQLite::SnappyFromMemory     m_snappy;

    // Cursor-owned non-cached raw SQLite statements (lazily prepared on first use).
    BeSQLite::Statement            m_elem3dMetaStmt;
    BeSQLite::Statement            m_elem3dStreamStmt;
    BeSQLite::Statement            m_elem2dMetaStmt;
    BeSQLite::Statement            m_elem2dStreamStmt;
    BeSQLite::Statement            m_partStmt;
    BeSQLite::Statement            m_partBBoxStmt;
    BeSQLite::Statement            m_modelIndexProbe;
    BeSQLite::Statement            m_categoryIndexProbe;
    BeSQLite::Statement            m_nonIndexedByModelStmt;
    ECClassId                      m_geometryPartClassId;
    std::unordered_set<uint64_t>   m_geometryPartClassIds;

    // Cursor mutation stamp used to invalidate cursor-level caches if the DB mutates mid-cursor.
    bool                           m_hasCursorStamp = false;
    DbMutationStamp                m_cursorStamp;

    // Once-per-cursor model spatial-location classification cache (shared across cursors via SharedNonIndexedSpatialCache).
    bool                                                m_spatialModelsLoaded = false;
    std::shared_ptr<SharedNonIndexedSpatialCache::Models3d const> m_spatialModelsHolder;

    // Optional per-DgnDb cache shared across virtual-table modules.
    std::shared_ptr<SharedNonIndexedSpatialCache> m_sharedNonIndexedCache;

    // Once-per-cursor nonindexed spatial 3D element cache (prevents O(N^2) scans in spatial joins).
    bool                           m_nonIndexedLoaded = false;
    std::shared_ptr<bvector<NonIndexedSpatialElement> const> m_nonIndexedElementsHolder;

    // A nullopt remembers that this model/category exceeded the bounded index probe.
    static constexpr size_t kMaxCachedModels = 256;
    std::unordered_map<uint64_t, std::optional<bvector<IndexedSpatialElement>>> m_bufferedIndexes;
    std::unordered_map<uint64_t, std::optional<bvector<CategorySpatialElement>>> m_bufferedCategories;
    std::unordered_map<uint64_t, bvector<NonIndexedSpatialElement>> m_nonIndexedByModel;
    size_t                         m_nonIndexedByModelTotal = 0;

    // Cursor-scoped bounded LRU cache of decoded part-local PartDefinitions keyed by GeometryPartId.
    struct PartCacheEntry
        {
        uint64_t                        m_partId = 0;
        size_t                          m_bytes  = 0;
        std::shared_ptr<PartDefinition> m_part;
        };
    std::list<PartCacheEntry>                                              m_partLru;
    std::unordered_map<uint64_t, std::list<PartCacheEntry>::iterator>      m_partCache;
    size_t                                                                 m_partCacheBytes = 0;

    // Cursor-scoped bounded cache of lightweight part local bounding boxes (without GeometryStream decode).
    struct CachedPartBBox
        {
        bool     m_hasBox   = false;
        DRange3d m_localBox = DRange3d::NullRange();
        };
    std::unordered_map<uint64_t, CachedPartBBox> m_partBBoxCache;

    // Diagnostic counters (per cursor execution).
    size_t                         m_streamDecodesCount = 0;
    size_t                         m_partCacheHits      = 0;

    bool SyncCursorMutationStamp();
    bool EnsureSpatialModelsLoaded(Utf8StringR err);
    bool EnsureElem3dMetaStmt(Utf8StringR err);
    bool EnsureElem3dStreamStmt(Utf8StringR err);
    bool EnsureElem2dMetaStmt(Utf8StringR err);
    bool EnsureElem2dStreamStmt(Utf8StringR err);
    bool EnsurePartStmt(Utf8StringR err);
    bool ReadPartLocalBBox(DgnGeometryPartId partId, DRange3dR outLocalBox, bool& outHasBox, Utf8StringR err);

    bool DecodeElementStream(
        GeometryStreamCR stream,
        DgnCategoryId categoryId,
        TransformCR baseTransform,
        bool is2d,
        bool deferPayloadSerialization,
        bvector<PartDefinition>& parts,
        bvector<GeometryEntry>& outEntries,
        InterruptCheck const& isInterrupted,
        Utf8StringR err,
        SpatialRangeFilter const* rangeFilter = nullptr,
        bool* outDeferredByBudget = nullptr);

public:
    explicit GeometryStreamCursorReader(
        BeSQLite::EC::ECDbR db,
        std::shared_ptr<SharedNonIndexedSpatialCache> sharedNonIndexedCache = nullptr)
        : m_db(db), m_sharedNonIndexedCache(std::move(sharedNonIndexedCache))
        {}
    ~GeometryStreamCursorReader() {Reset();}

    BeSQLite::EC::ECDbR GetDb() const {return m_db;}

    //! Clear all statements and transient cursor caches.
    void Reset();

    //! Check whether a 3D model is in the shared spatial 3D frame (neither template nor IsNotSpatiallyLocated).
    bool IsModelSpatiallyLocated(DgnModelId modelId, Utf8StringR err);
    bool ValidateModelLocal3d(GeometryFrame const& frame, Utf8StringR err);
    DbResult StartModelLocal3dScan(BeSQLite::Statement& stmt, uint64_t modelId);
    DbResult StartModelLocal2dScan(BeSQLite::Statement& stmt, uint64_t modelId);
    static DRange3d ReadPlacementRange3d(BeSQLite::Statement& stmt);
    static DRange3d ReadPlacementRange2d(BeSQLite::Statement& stmt);
    static DRange3d ReadSpatialIndexRange(BeSQLite::Statement& stmt);
    //! Resolve optional class filter (NULL, integer ECClassId, or 'Schema:Class' / 'ONLY Schema:Class') into matching ECClassIds.
    bool ResolveClassFilter(DbValue const& classArg, bool& outHasFilter, std::unordered_set<uint64_t>& outClassIds, Utf8StringR err);
    //! Returns a complete list of indexed boxes for tiny models, or nullptr to use R-tree MATCH.
    DbResult GetBufferedModelIndex(uint64_t modelId, bvector<IndexedSpatialElement> const*& boxes);
    //! Returns all spatial 3D elements (indexed + nonindexed) for selective categories (<= 4096 rows) using the CategoryId index, or nullptr to fall back to R-tree MATCH.
    bool GetBufferedCategoryIndex(uint64_t categoryId, bvector<CategorySpatialElement> const*& outElements, InterruptCheck const& isInterrupted, Utf8StringR err);

    //! Read cheap element metadata and placement AABB WITHOUT reading or decompressing GeometryStream.
    //! Returns true if found as a 2D or 3D geometric element, false if not found (with err empty) or on error (err non-empty).
    bool ReadElementMetadata(DgnElementId elementId, ElementGeometryMeta& outMeta, Utf8StringR err);

    bool ReadElementStream(ElementGeometryMeta const& meta, GeometryStreamR stream, Utf8StringR err);
    PolyfaceHeaderPtr FindBRepFacets(DgnElementId, Utf8StringCR path, double tol, int8_t& closedState);
    void CacheBRepFacets(DgnElementId, Utf8StringCR path, double tol, PolyfaceHeaderPtr mesh, int8_t closedState);
    static bool TransformEntry(GeometryEntry& entry, TransformCR transform, bool is2d, Utf8StringR err);

    //! Read and decode the full self-contained GeometryQueryValue for an element (parts deduplicated in part-local space).
    //! When rangeFilter is provided, parts/sub-ranged primitives strictly beyond rangeFilter->m_maxDistance are pruned
    //! without reading GeometryPart blobs. When outDeferredByBudget is non-null, hitting entry/part budgets sets
    //! *outDeferredByBudget = true so callers can defer and retry with a tighter spatial cutoff.
    bool ReadElementGeometryValue(
        ElementGeometryMeta const& meta,
        GeometryQueryValue& outValue,
        InterruptCheck const& isInterrupted,
        Utf8StringR err,
        SpatialRangeFilter const* rangeFilter = nullptr,
        bool* outDeferredByBudget = nullptr,
        bool deferPayloadSerialization = false,
        bool* outSoftDeferred = nullptr);

    bool OpenPart(DgnGeometryPartId partId, GeometryPartCursor& part, Utf8StringR err);
    enum class PartReadMode { Stream, Whole, Serialized };
    DbResult NextPartEntry(GeometryPartCursor& part, GeometryEntry const*& entry, InterruptCheck const& isInterrupted,
        Utf8StringR err, PartReadMode mode = PartReadMode::Stream);

    //! Load and cache all nonindexed spatial 3D elements at most once per cursor.
    bool GetNonIndexedSpatialElements(bvector<NonIndexedSpatialElement> const*& outList, InterruptCheck const& isInterrupted, Utf8StringR err);

    //! Load and cache nonindexed spatial 3D elements for a single model using the ModelId index.
    bool GetNonIndexedSpatialElementsForModel(DgnModelId modelId, bvector<NonIndexedSpatialElement> const*& outList, InterruptCheck const& isInterrupted, Utf8StringR err);

    size_t GetStreamDecodeCount() const {return m_streamDecodesCount;}
    size_t GetPartCacheHitCount() const {return m_partCacheHits;}
};

} // namespace GeometryQuery

END_BENTLEY_DGN_NAMESPACE
