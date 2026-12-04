/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#pragma once

#include "GeometryQueryValue.h"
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
// Cached entry for a nonindexed spatial 3D element (loaded at most once per cursor).
//=======================================================================================
struct NonIndexedSpatialElement
{
    DgnElementId m_elementId;
    DgnModelId   m_modelId;
    bool         m_hasRange = false;
    DRange3d     m_range    = DRange3d::NullRange();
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
    DgnDbR                         m_db;
    BeSQLite::SnappyFromMemory     m_snappy;

    // Cursor-owned non-cached raw SQLite statements (lazily prepared on first use).
    BeSQLite::Statement            m_elem3dMetaStmt;
    BeSQLite::Statement            m_elem3dStreamStmt;
    BeSQLite::Statement            m_elem2dMetaStmt;
    BeSQLite::Statement            m_elem2dStreamStmt;
    BeSQLite::Statement            m_partStmt;
    ECClassId                      m_geometryPartClassId;

    // Once-per-cursor model spatial-location classification cache.
    bool                           m_spatialModelsLoaded = false;
    std::unordered_set<uint64_t>   m_spatialModelIds;

    // Once-per-cursor nonindexed spatial 3D element cache (prevents O(N^2) scans in spatial joins).
    bool                           m_nonIndexedLoaded = false;
    bvector<NonIndexedSpatialElement> m_nonIndexedElements;

    // Cursor-scoped bounded cache of decoded part-local PartDefinitions keyed by GeometryPartId.
    std::unordered_map<uint64_t, std::shared_ptr<PartDefinition>> m_partCache;
    size_t                         m_partCacheBytes = 0;

    // Diagnostic counters (per cursor execution).
    size_t                         m_streamDecodesCount = 0;
    size_t                         m_partCacheHits      = 0;

    bool EnsureSpatialModelsLoaded(Utf8StringR err);
    bool EnsureElem3dMetaStmt(Utf8StringR err);
    bool EnsureElem3dStreamStmt(Utf8StringR err);
    bool EnsureElem2dMetaStmt(Utf8StringR err);
    bool EnsureElem2dStreamStmt(Utf8StringR err);
    bool EnsurePartStmt(Utf8StringR err);

    bool DecodeStreamBuffer(
        uint8_t const* rawData,
        size_t rawSize,
        DgnCategoryId categoryId,
        TransformCR baseTransform,
        bool is2d,
        bool allowPartInstances,
        Utf8CP pathPrefix,
        bvector<PartDefinition>& ioParts,
        std::unordered_map<uint64_t, uint32_t>& ioPartIndexById,
        bvector<GeometryEntry>& outEntries,
        InterruptCheck const& isInterrupted,
        Utf8StringR err);

public:
    explicit GeometryStreamCursorReader(DgnDbR db) : m_db(db) {}
    ~GeometryStreamCursorReader() {Reset();}

    DgnDbR GetDb() const {return m_db;}

    //! Clear all statements and transient cursor caches.
    void Reset();

    //! Check whether a 3D model is in the shared spatial 3D frame (neither template nor IsNotSpatiallyLocated).
    bool IsModelSpatiallyLocated(DgnModelId modelId, Utf8StringR err);

    //! Read cheap element metadata and placement AABB WITHOUT reading or decompressing GeometryStream.
    //! Returns true if found as a 2D or 3D geometric element, false if not found (with err empty) or on error (err non-empty).
    bool ReadElementMetadata(DgnElementId elementId, ElementGeometryMeta& outMeta, Utf8StringR err);

    //! Read and decode the full self-contained GeometryQueryValue for an element (parts deduplicated in part-local space).
    bool ReadElementGeometryValue(ElementGeometryMeta const& meta, GeometryQueryValue& outValue, InterruptCheck const& isInterrupted, Utf8StringR err);

    //! Read and decode a GeometryPart in part-local coordinates (cached in cursor memory under kMaxCursorCacheBytes).
    bool ReadPartDefinition(DgnGeometryPartId partId, std::shared_ptr<PartDefinition>& outPart, InterruptCheck const& isInterrupted, Utf8StringR err);

    //! Load and cache all nonindexed spatial 3D elements at most once per cursor.
    bool GetNonIndexedSpatialElements(bvector<NonIndexedSpatialElement> const*& outList, InterruptCheck const& isInterrupted, Utf8StringR err);

    size_t GetStreamDecodeCount() const {return m_streamDecodesCount;}
    size_t GetPartCacheHitCount() const {return m_partCacheHits;}
};

} // namespace GeometryQuery

END_BENTLEY_DGN_NAMESPACE
