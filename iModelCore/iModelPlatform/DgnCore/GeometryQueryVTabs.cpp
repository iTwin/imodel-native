/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include "DgnPlatformInternal.h"
#include "GeometryQueryVTabs.h"
#include "GeometryQueryReader.h"
#include "GeometryQueryOps.h"
#include "GeometryQueryFunctions.h"
#include <ECDb/ECDbVirtualTab.h>
#include <algorithm>
#include <cmath>
#include <limits>

BEGIN_BENTLEY_DGN_NAMESPACE

namespace GeometryQuery {

namespace {

using CopyData = DbModule::DbVirtualTable::DbCursor::Context::CopyData;

//=======================================================================================
// Stored hidden-argument value so GetColumn faithfully echoes hidden inputs if SQLite
// chooses not to omit the synthetic equality constraint.
//=======================================================================================
struct EchoedArg
{
    DbValueType   m_type   = DbValueType::NullVal;
    int64_t       m_int64  = 0;
    double        m_double = 0.0;
    Utf8String    m_text;
    bvector<Byte> m_blob;

    void Clear()
        {
        m_type = DbValueType::NullVal;
        m_int64 = 0;
        m_double = 0.0;
        m_text.clear();
        m_blob.clear();
        }

    void Assign(DbValue const& val)
        {
        Clear();
        if (val.IsNull())
            return;
        m_type = val.GetValueType();
        switch (m_type)
            {
            case DbValueType::IntegerVal:
                m_int64 = val.GetValueInt64();
                break;
            case DbValueType::FloatVal:
                m_double = val.GetValueDouble();
                break;
            case DbValueType::TextVal:
                if (Utf8CP t = val.GetValueText())
                    m_text.assign(t, static_cast<size_t>(val.GetValueBytes()));
                break;
            case DbValueType::BlobVal:
                {
                int const len = val.GetValueBytes();
                if (len > 0 && val.GetValueBlob() != nullptr)
                    {
                    Byte const* p = static_cast<Byte const*>(val.GetValueBlob());
                    m_blob.assign(p, p + len);
                    }
                break;
                }
            default:
                m_type = DbValueType::NullVal;
                break;
            }
        }

    void Emit(DbModule::DbVirtualTable::DbCursor::Context& ctx) const
        {
        switch (m_type)
            {
            case DbValueType::IntegerVal:
                ctx.SetResultInt64(m_int64);
                break;
            case DbValueType::FloatVal:
                ctx.SetResultDouble(m_double);
                break;
            case DbValueType::TextVal:
                ctx.SetResultText(m_text.c_str(), static_cast<int>(m_text.size()), CopyData::Yes);
                break;
            case DbValueType::BlobVal:
                ctx.SetResultBlob(m_blob.data(), static_cast<int>(m_blob.size()), CopyData::Yes);
                break;
            default:
                ctx.SetResultNull();
                break;
            }
        }
};

bool RangesIntersectXY(DRange3dCR a, DRange3dCR b)
    {
    if (a.IsNull() || b.IsNull())
        return false;
    return a.low.x <= b.high.x && a.high.x >= b.low.x
        && a.low.y <= b.high.y && a.high.y >= b.low.y;
    }

bool IsIGeometryBackedKind(EntryKind kind)
    {
    switch (kind)
        {
        case EntryKind::Point:
        case EntryKind::MultiPoint:
        case EntryKind::LineString:
        case EntryKind::Polygon:
        case EntryKind::CurvePrimitive:
        case EntryKind::CurveVector:
        case EntryKind::SolidPrimitive:
        case EntryKind::Polyface:
        case EntryKind::BsplineSurface:
            return true;
        default:
            return false;
        }
    }

bool TryReadNumericDouble(DbValue const& val, double& outVal, Utf8CP argName, Utf8StringR err)
    {
    DbValueType const type = val.GetValueType();
    if (type != DbValueType::FloatVal && type != DbValueType::IntegerVal)
        {
        err.Sprintf("Argument '%s' must be a finite numeric value.", argName);
        return false;
        }
    double const v = val.GetValueDouble();
    if (!std::isfinite(v))
        {
        err.Sprintf("Argument '%s' must be finite.", argName);
        return false;
        }
    outVal = v;
    return true;
    }

InterruptCheck MakeDbInterruptCheck(BeSQLite::EC::ECDbR db)
    {
    return [&db]() { return db.IsInterrupted(); };
    }

enum class SpatialSearch { Overlap2d, Overlap3d, Nearest3d, Nearest2d };

struct SpatialIndexScan : NonCopyableClass
{
    struct Hit
        {
        uint64_t m_elementId;
        uint64_t m_modelId;
        double   m_lowerBound;
        uint64_t m_classId = 0;
        uint64_t m_categoryId = 0;
        };

private:
    SpatialSearch const m_search;
    BeSQLite::Statement m_stmt;
    BeSQLite::Statement m_catStmt;
    bool                m_useCatStmt = false;
    DRange3d            m_queryBox;
    bvector<Hit>        m_hits;
    size_t              m_next = 0;
    bool                m_buffered = false;

public:
    explicit SpatialIndexScan(SpatialSearch search) : m_search(search) {}

    void Finalize()
        {
        m_stmt.Finalize();
        m_catStmt.Finalize();
        }

    void Reset()
        {
        if (m_stmt.IsPrepared())
            {
            m_stmt.Reset();
            m_stmt.ClearBindings();
            }
        if (m_catStmt.IsPrepared())
            {
            m_catStmt.Reset();
            m_catStmt.ClearBindings();
            }
        m_useCatStmt = false;
        m_hits.clear();
        m_next = 0;
        m_buffered = false;
        }

    DbResult Start(GeometryStreamCursorReader& reader, DRange3dCR box, std::optional<uint64_t> modelId, bool withCategoryId = false)
        {
        m_queryBox = box;
        bool const isNearest3d = m_search == SpatialSearch::Nearest3d;
        bool const isNearest2d = m_search == SpatialSearch::Nearest2d;
        bool const nearest = isNearest3d || isNearest2d;
        if (modelId && !withCategoryId)
            {
            bvector<IndexedSpatialElement> const* boxes;
            DbResult const rc = reader.GetBufferedModelIndex(*modelId, boxes);
            if (rc != BE_SQLITE_OK)
                return rc;
            if (boxes != nullptr)
                {
                m_buffered = true;
                for (auto const& entry : *boxes)
                    {
                    if (!nearest && !(m_search == SpatialSearch::Overlap2d
                        ? RangesIntersectXY(box, entry.m_range) : box.IntersectsWith(entry.m_range)))
                        continue;
                    double const lb = isNearest3d ? BoxDistance3d(box, entry.m_range)
                        : (isNearest2d ? BoxDistance2d(box, entry.m_range) : 0.0);
                    m_hits.push_back({entry.m_elementId, *modelId, lb, entry.m_classId, 0ULL});
                    }
                if (nearest)
                    std::sort(m_hits.begin(), m_hits.end(), [](Hit const& a, Hit const& b) {return a.m_lowerBound < b.m_lowerBound;});
                return BE_SQLITE_OK;
                }
            }

        m_useCatStmt = (nearest && withCategoryId);
        BeSQLite::Statement& activeStmt = m_useCatStmt ? m_catStmt : m_stmt;

        // CROSS JOIN keeps MATCH as the outer loop. For nearest, expose other models'
        // lower bounds too, so a sparse model/category filter cannot hide the stopping point.
        if (!activeStmt.IsPrepared())
            {
            Utf8String sql("SELECT r.ElementId, e.ModelId");
            if (nearest)
                sql.append(", r.MinX, r.MaxX, r.MinY, r.MaxY, r.MinZ, r.MaxZ, e.ECClassId");
            if (m_useCatStmt)
                sql.append(", g.CategoryId");
            sql.append(" FROM dgn_SpatialIndex r CROSS JOIN bis_Element e ON e.Id = r.ElementId");
            if (m_useCatStmt)
                sql.append(" CROSS JOIN bis_GeometricElement3d g ON g.ElementId = r.ElementId");
            sql.append(" WHERE r.ElementId MATCH ");
            if (isNearest3d)
                sql.append("iModel_spatial_distance_aabb(?)");
            else if (isNearest2d)
                sql.append("iModel_spatial_distance_aabb_xy(?)");
            else
                {
                sql.append(m_search == SpatialSearch::Overlap2d ? "iModel_spatial_overlap_aabb_xy(?)" : "iModel_spatial_overlap_aabb(?)");
                sql.append(" AND (?2 IS NULL OR e.ModelId = ?2)");
                }
            DbResult const rc = activeStmt.Prepare(reader.GetDb(), sql.c_str());
            if (rc != BE_SQLITE_OK)
                return rc;
            }
        DbResult const rc = activeStmt.BindBlob(1, &box, static_cast<int>(sizeof(box)), BeSQLite::Statement::MakeCopy::Yes);
        if (rc != BE_SQLITE_OK || nearest)
            return rc;
        return modelId ? activeStmt.BindUInt64(2, *modelId) : activeStmt.BindNull(2);
        }

    DbResult Next(Hit& hit)
        {
        if (m_buffered)
            {
            if (m_next == m_hits.size())
                return BE_SQLITE_DONE;
            hit = m_hits[m_next++];
            return BE_SQLITE_ROW;
            }
        BeSQLite::Statement& activeStmt = m_useCatStmt ? m_catStmt : m_stmt;
        DbResult const rc = activeStmt.Step();
        if (rc == BE_SQLITE_ROW)
            {
            bool const isNearest3d = m_search == SpatialSearch::Nearest3d;
            bool const isNearest2d = m_search == SpatialSearch::Nearest2d;
            double const lowerBound = isNearest3d
                ? BoxDistance3d(m_queryBox, GeometryStreamCursorReader::ReadSpatialIndexRange(activeStmt))
                : (isNearest2d ? BoxDistance2d(m_queryBox, GeometryStreamCursorReader::ReadSpatialIndexRange(activeStmt)) : 0.0);
            uint64_t const classId = (isNearest3d || isNearest2d) ? activeStmt.GetValueUInt64(8) : 0ULL;
            uint64_t const catId = (m_useCatStmt && !activeStmt.IsColumnNull(9)) ? activeStmt.GetValueUInt64(9) : 0ULL;
            hit = {activeStmt.GetValueUInt64(0), activeStmt.GetValueUInt64(1), lowerBound, classId, catId};
            }
        return rc;
        }
};

struct ElementPreFilter
{
    std::optional<uint64_t>      m_excludeElementId;
    std::optional<uint64_t>      m_modelId;
    std::optional<uint64_t>      m_categoryId;
    bool                         m_hasClassFilter = false;
    std::unordered_set<uint64_t> m_allowedClassIds;

    void Clear()
        {
        m_excludeElementId.reset();
        m_modelId.reset();
        m_categoryId.reset();
        m_hasClassFilter = false;
        m_allowedClassIds.clear();
        }

    bool MatchesElement(uint64_t id) const {return !m_excludeElementId || id != *m_excludeElementId;}
    bool MatchesModel(uint64_t id) const {return !m_modelId || id == *m_modelId;}
    bool MatchesCategory(uint64_t id) const {return !m_categoryId || id == *m_categoryId;}
    bool MatchesClass(uint64_t id) const {return !m_hasClassFilter || m_allowedClassIds.count(id) != 0;}
};

bool ParseOptionalIdArg(DbValue const& val, std::optional<uint64_t>& outId, Utf8CP fnName, Utf8CP argName, Utf8StringR err)
    {
    outId.reset();
    if (val.IsNull())
        return true;
    if (val.GetValueType() != DbValueType::IntegerVal)
        {
        err.Sprintf("%s: %s must be an integer ID or NULL.", fnName, argName);
        return false;
        }
    outId = static_cast<uint64_t>(val.GetValueInt64());
    return true;
    }

//=======================================================================================
// Base class for geometry query virtual table modules.
// Tracks destruction via an optional registration-time flag so RegisterModule can clean
// up without leaking if _OnRegister() fails and without double-freeing if
// sqlite3_create_module_v2() fails after invoking its xDestroy callback.
//=======================================================================================
struct GeometryQueryModuleBase : BeSQLite::EC::ECDbModule
{
    bool* m_destroyedFlag = nullptr;
    std::shared_ptr<SharedNonIndexedSpatialCache> m_sharedNonIndexedCache;

    GeometryQueryModuleBase(ECDbR db, Utf8CP name, Utf8CP tableDecl, Utf8CP ecSchema)
        : ECDbModule(db, name, tableDecl, ecSchema)
        {}

    ~GeometryQueryModuleBase() override
        {
        if (m_destroyedFlag != nullptr)
            *m_destroyedFlag = true;
        }
};

template <typename TModule>
DbResult RegisterModule(BeSQLite::EC::ECDbR db, std::shared_ptr<SharedNonIndexedSpatialCache> const& sharedNonIndexedCache = nullptr)
    {
    bool destroyed = false;
    TModule* mod = new TModule(db);
    mod->m_destroyedFlag = &destroyed;
    mod->m_sharedNonIndexedCache = sharedNonIndexedCache;
    DbResult const rc = mod->Register();
    if (rc == BE_SQLITE_OK)
        {
        mod->m_destroyedFlag = nullptr;
        return BE_SQLITE_OK;
        }

    if (!destroyed)
        {
        mod->m_destroyedFlag = nullptr;
        delete mod;
        }
    LOG.errorv("Failed to register GeomVLib.%s virtual table module (DbResult=%d)", TModule::NAME, static_cast<int>(rc));
    BeAssert(false);
    return rc;
    }

//=======================================================================================
// 1. GeomVLib.ElementGeometry(elementId)
//    - Cheap placement BBox and metadata read with ZERO GeometryStream decompression.
//    - Geometry column decoded & serialized LAZILY only when GetColumn(Geometry) is called.
//=======================================================================================
struct ElementGeometryModule final : GeometryQueryModuleBase
{
    static constexpr Utf8CP NAME = "ElementGeometry";

    struct Table final : ECDbVirtualTable
    {
        struct Cursor final : ECDbCursor
        {
            enum class Columns
            {
                ElementId           = 0,
                ModelId             = 1,
                FrameId             = 2,
                CoordinateDimension = 3,
                Representation      = 4,
                BBox                = 5,
                Geometry            = 6,
                InputElementId      = 7, // HIDDEN
            };

            GeometryStreamCursorReader m_reader;
            ElementGeometryMeta        m_meta;
            Utf8String                 m_frameIdStr;
            EchoedArg                  m_inputElementId;
            bool                       m_eof = true;
            bool                       m_geometryDecoded = false;
            bool                       m_geometryHasValue = false;
            bvector<Byte>              m_serializedGeometry;

            explicit Cursor(Table& vt)
                : ECDbCursor(vt),
                  m_reader(
                      static_cast<ElementGeometryModule&>(vt.GetModule()).GetECDb(),
                      static_cast<ElementGeometryModule&>(vt.GetModule()).m_sharedNonIndexedCache)
                {}

            bool Eof() final {return m_eof;}

            DbResult Close() final
                {
                m_reader.Reset();
                m_serializedGeometry.clear();
                m_eof = true;
                return BE_SQLITE_OK;
                }

            DbResult Next() final
                {
                m_eof = true;
                return BE_SQLITE_OK;
                }

            DbResult GetRowId(int64_t& rowId) final
                {
                rowId = static_cast<int64_t>(m_meta.m_elementId.GetValue());
                return BE_SQLITE_OK;
                }

            DbResult Filter(int idxNum, const char* idxStr, int argc, DbValue* argv) final
                {
                m_eof = true;
                m_geometryDecoded = false;
                m_geometryHasValue = false;
                m_serializedGeometry.clear();
                m_meta = ElementGeometryMeta();
                m_frameIdStr.clear();
                m_inputElementId.Clear();

                if (m_reader.GetDb().IsInterrupted())
                    {
                    GetTable().SetError("Geometry query interrupted.");
                    return BE_SQLITE_INTERRUPT;
                    }

                if ((idxNum & 1) == 0 || argc < 1)
                    {
                    GetTable().SetError("GeomVLib.ElementGeometry() requires an elementId argument.");
                    return BE_SQLITE_ERROR;
                    }

                m_inputElementId.Assign(argv[0]);
                if (argv[0].IsNull() || argv[0].GetValueType() != DbValueType::IntegerVal)
                    return BE_SQLITE_OK; // NULL or non-integer ID yields 0 rows (ordinary join semantics)

                DgnElementId const elemId(static_cast<uint64_t>(argv[0].GetValueInt64()));
                if (!elemId.IsValid())
                    return BE_SQLITE_OK;

                Utf8String err;
                if (!m_reader.ReadElementMetadata(elemId, m_meta, err))
                    {
                    if (!err.empty())
                        {
                        GetTable().SetError(err.c_str());
                        return BE_SQLITE_ERROR;
                        }
                    return BE_SQLITE_OK; // Non-geometric element -> 0 rows
                    }

                m_frameIdStr = m_meta.m_frame.ToFrameIdString();
                m_eof = false;
                return BE_SQLITE_OK;
                }

            DbResult GetColumn(int i, Context& ctx) final
                {
                switch (static_cast<Columns>(i))
                    {
                    case Columns::ElementId:
                        ctx.SetResultInt64(static_cast<int64_t>(m_meta.m_elementId.GetValue()));
                        return BE_SQLITE_OK;

                    case Columns::ModelId:
                        ctx.SetResultInt64(static_cast<int64_t>(m_meta.m_modelId.GetValue()));
                        return BE_SQLITE_OK;

                    case Columns::FrameId:
                        ctx.SetResultText(m_frameIdStr.c_str(), static_cast<int>(m_frameIdStr.size()), CopyData::Yes);
                        return BE_SQLITE_OK;

                    case Columns::CoordinateDimension:
                        ctx.SetResultInt(static_cast<int>(m_meta.m_coordDim));
                        return BE_SQLITE_OK;

                    case Columns::Representation:
                        {
                        Utf8CP rep = m_meta.m_hasGeometryStream ? "native_stream" : "none";
                        ctx.SetResultText(rep, static_cast<int>(strlen(rep)), CopyData::No);
                        return BE_SQLITE_OK;
                        }

                    case Columns::BBox:
                        if (!m_meta.m_hasPlacement || m_meta.m_placementRange.IsNull())
                            ctx.SetResultNull();
                        else if (m_meta.m_frame.m_kind == FrameKind::Spatial3d)
                            ctx.SetResultBlob(&m_meta.m_placementRange, static_cast<int>(sizeof(DRange3d)), CopyData::Yes);
                        else
                            {
                            bvector<Byte> framedBBox;
                            GeometryQueryValue::SerializeFramedBBox(m_meta.m_frame, m_meta.m_placementRange, framedBBox);
                            ctx.SetResultBlob(framedBBox.data(), static_cast<int>(framedBBox.size()), CopyData::Yes);
                            }
                        return BE_SQLITE_OK;

                    case Columns::Geometry:
                        {
                        if (!m_meta.m_hasGeometryStream)
                            {
                            ctx.SetResultNull();
                            return BE_SQLITE_OK;
                            }
                        if (!m_geometryDecoded)
                            {
                            if (m_reader.GetDb().IsInterrupted())
                                {
                                ctx.SetResultError("Geometry query interrupted.");
                                ctx.SetResultError_code(BE_SQLITE_INTERRUPT);
                                return BE_SQLITE_INTERRUPT;
                                }
                            GeometryQueryValue geomVal;
                            Utf8String err;
                            auto isInt = MakeDbInterruptCheck(m_reader.GetDb());
                            if (!m_reader.ReadElementGeometryValue(m_meta, geomVal, isInt, err))
                                {
                                bool const interrupted = m_reader.GetDb().IsInterrupted() || err.ContainsI("interrupted");
                                ctx.SetResultError(err.empty() ? "Failed to decode element GeometryStream." : err.c_str());
                                if (interrupted)
                                    ctx.SetResultError_code(BE_SQLITE_INTERRUPT);
                                return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                                }
                            if (!geomVal.Serialize(m_serializedGeometry, err))
                                {
                                ctx.SetResultError(err.c_str());
                                return BE_SQLITE_ERROR;
                                }
                            m_geometryDecoded = true;
                            m_geometryHasValue = true;
                            }
                        if (!m_geometryHasValue)
                            ctx.SetResultNull();
                        else
                            ctx.SetResultBlob(m_serializedGeometry.data(), static_cast<int>(m_serializedGeometry.size()), CopyData::Yes);
                        return BE_SQLITE_OK;
                        }

                    case Columns::InputElementId:
                        m_inputElementId.Emit(ctx);
                        return BE_SQLITE_OK;
                    }
                ctx.SetResultNull();
                return BE_SQLITE_OK;
                }
        };

        explicit Table(ElementGeometryModule& module) : ECDbVirtualTable(module) {}

        DbResult Open(DbCursor*& cur) override
            {
            cur = new Cursor(*this);
            return BE_SQLITE_OK;
            }

        DbResult BestIndex(IndexInfo& indexInfo) final
            {
            int elemIdIdx = -1;
            for (int i = 0; i < indexInfo.GetConstraintCount(); ++i)
                {
                auto pConstraint = indexInfo.GetConstraint(i);
                if (!pConstraint->IsUsable() || pConstraint->GetOp() != IndexInfo::Operator::EQ)
                    continue;
                if (pConstraint->GetColumn() == static_cast<int>(Cursor::Columns::InputElementId) && elemIdIdx < 0)
                    elemIdIdx = i;
                }

            if (elemIdIdx < 0)
                return BE_SQLITE_CONSTRAINT;

            indexInfo.GetConstraintUsage(elemIdIdx)->SetArgvIndex(1);
            indexInfo.GetConstraintUsage(elemIdIdx)->SetOmit(true);
            indexInfo.SetIdxNum(1);
            indexInfo.SetIdxFlags(IndexInfo::ScanFlags::UNIQUE);
            indexInfo.SetEstimatedCost(2.0);
            indexInfo.SetEstimatedRows(1);
            return BE_SQLITE_OK;
            }
    };

    explicit ElementGeometryModule(BeSQLite::EC::ECDbR db)
        : GeometryQueryModuleBase(
            db,
            NAME,
            "CREATE TABLE x(ElementId, ModelId, FrameId, CoordinateDimension, Representation, BBox, Geometry, InputElementId HIDDEN)",
            R"xml(<?xml version="1.0" encoding="utf-8" ?>
            <ECSchema schemaName="GeomVLib" alias="GeomVLib" version="1.0.0" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
                <ECSchemaReference name="ECDbVirtual" version="01.00.00" alias="ecdbvir" />
                <ECCustomAttributes>
                    <VirtualSchema xmlns="ECDbVirtual.01.00.00"/>
                </ECCustomAttributes>
                <ECEntityClass typeName="ElementGeometry" modifier="Abstract">
                    <ECCustomAttributes>
                        <VirtualType xmlns="ECDbVirtual.01.00.00"/>
                    </ECCustomAttributes>
                    <ECProperty propertyName="ElementId" typeName="long" extendedTypeName="Id"/>
                    <ECProperty propertyName="ModelId" typeName="long" extendedTypeName="Id"/>
                    <ECProperty propertyName="FrameId" typeName="string"/>
                    <ECProperty propertyName="CoordinateDimension" typeName="int"/>
                    <ECProperty propertyName="Representation" typeName="string"/>
                    <ECProperty propertyName="BBox" typeName="binary"/>
                    <ECProperty propertyName="Geometry" typeName="binary"/>
                </ECEntityClass>
            </ECSchema>)xml")
        {}

    DbResult Connect(DbVirtualTable*& out, Config& conf, int argc, const char* const* argv) final
        {
        out = new Table(*this);
        conf.SetTag(Config::Tags::Innocuous);
        return BE_SQLITE_OK;
        }
};

//=======================================================================================
// 2. GeomVLib.GeometryEntries(elementId)
//    - Expands PartInstance occurrences in query coordinates preserving EntryPath & PartId.
//    - Emits self-contained IMGQ value (Geometry) and lossless FlatBuffer (IGeometry) column.
//=======================================================================================
struct GeometryEntriesModule final : GeometryQueryModuleBase
{
    static constexpr Utf8CP NAME = "GeometryEntries";

    struct Table final : ECDbVirtualTable
    {
        struct Cursor final : ECDbCursor
        {
            enum class Columns
            {
                ElementId      = 0,
                ModelId        = 1,
                FrameId        = 2,
                EntryPath      = 3,
                NativeType     = 4,
                PartId         = 5,
                SubCategoryId  = 6,
                GeometryClass  = 7,
                Geometry       = 8,
                IGeometryCol   = 9,
                InputElementId = 10, // HIDDEN
            };

            GeometryStreamCursorReader m_reader;
            ElementGeometryMeta        m_meta;
            Utf8String                 m_frameIdStr;
            EchoedArg                  m_inputElementId;
            GeometryStream             m_stream;
            std::optional<GeometryStreamEntryIterator> m_entries;
            EntryFilter                m_filter;
            GeometryEntry              m_top;
            std::optional<GeometryPartCursor> m_part;
            std::unordered_set<uint64_t> m_partIds;
            size_t                     m_emitted = 0;
            size_t                     m_visited = 0;
            GeometryEntry const*       m_current = nullptr;
            uint64_t                   m_subCategoryId = 0;
            uint32_t                   m_geometryClass = 0;
            GeometryQueryValue         m_single;
            bvector<Byte>              m_serialized;

            explicit Cursor(Table& vt)
                : ECDbCursor(vt),
                  m_reader(
                      static_cast<GeometryEntriesModule&>(vt.GetModule()).GetECDb(),
                      static_cast<GeometryEntriesModule&>(vt.GetModule()).m_sharedNonIndexedCache)
                {}

            bool Eof() final {return m_current == nullptr;}

            void ResetStream()
                {
                m_current = nullptr;
                m_entries.reset();
                m_stream.Clear();
                m_filter = EntryFilter();
                m_top = GeometryEntry();
                m_part.reset();
                m_partIds.clear();
                m_emitted = m_visited = 0;
                m_single = GeometryQueryValue();
                m_serialized.clear();
                }

            DbResult Close() final
                {
                ResetStream();
                m_reader.Reset();
                return BE_SQLITE_OK;
                }

            DbResult Fail(Utf8StringCR err)
                {
                GetTable().SetError(err.c_str());
                return m_reader.GetDb().IsInterrupted() || err.ContainsI("interrupted") ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                }

            DbResult Next() final
                {
                m_current = nullptr;
                m_single.m_entries.clear();
                m_serialized.clear();
                Utf8String err;
                auto isInt = MakeDbInterruptCheck(m_reader.GetDb());
                while (m_entries)
                    {
                    if (isInt())
                        return Fail("Geometry query interrupted.");
                    GeometryEntry const* current = &m_top;
                    if (m_part)
                        {
                        DbResult const rc = m_reader.NextPartEntry(*m_part, current, isInt, err);
                        if (rc == BE_SQLITE_DONE)
                            {
                            m_part.reset();
                            continue;
                            }
                        if (rc != BE_SQLITE_ROW)
                            return Fail(err);
                        }
                    else
                        {
                        DgnGeometryPartId partId;
                        DbResult const rc = m_entries->NextLocal(m_top, partId, isInt, err, m_filter);
                        if (rc == BE_SQLITE_DONE)
                            return BE_SQLITE_OK;
                        if (rc != BE_SQLITE_ROW)
                            return Fail(err);
                        if (m_top.m_kind == EntryKind::PartInstance)
                            {
                            m_partIds.insert(partId.GetValue());
                            if (m_partIds.size() > kMaxPartDefinitionsPerValue)
                                return Fail("Referenced GeometryPart count exceeds budget.");
                            if (!m_reader.OpenPart(partId, m_part.emplace(), err))
                                return Fail(err);
                            continue;
                            }
                        }

                    if (++m_visited > kMaxExactWorkUnits)
                        return Fail("GeometryEntries exceeded the expanded entry work budget.");
                    m_subCategoryId = current->m_subCategoryId ? current->m_subCategoryId : m_top.m_subCategoryId;
                    m_geometryClass = current->m_hasExplicitGeometryClass ? current->m_geometryClass : m_top.m_geometryClass;
                    if (!m_filter.Matches(m_subCategoryId, m_geometryClass))
                        continue;
                    if (++m_emitted > kMaxEntriesPerValue)
                        return Fail("GeometryEntries exceeded maximum entry count limit.");
                    m_current = current;
                    break;
                    }
                return BE_SQLITE_OK;
                }

            DbResult GetRowId(int64_t& rowId) final
                {
                rowId = static_cast<int64_t>(m_emitted);
                return BE_SQLITE_OK;
                }

            static void ClassifyIntegralFilterArg(DbValue const& val, bool& outImpossible, bool& outExactInt, int64_t& outInt)
                {
                outImpossible = false;
                outExactInt = false;
                outInt = 0;
                if (val.IsNull())
                    {
                    outImpossible = true; // SQL '=' against NULL is never true.
                    return;
                    }
                DbValueType const type = val.GetValueType();
                if (type == DbValueType::IntegerVal)
                    {
                    outExactInt = true;
                    outInt = val.GetValueInt64();
                    return;
                    }
                if (type == DbValueType::FloatVal)
                    {
                    double const d = val.GetValueDouble();
                    if (!std::isfinite(d) || std::trunc(d) != d
                        || d < static_cast<double>(std::numeric_limits<int64_t>::min())
                        || d >= 9223372036854775808.0)
                        {
                        outImpossible = true;
                        return;
                        }
                    outExactInt = true;
                    outInt = static_cast<int64_t>(d);
                    }
                }

            DbResult Filter(int idxNum, const char* idxStr, int argc, DbValue* argv) final
                {
                ResetStream();
                m_meta = ElementGeometryMeta();
                m_frameIdStr.clear();
                m_inputElementId.Clear();

                if (m_reader.GetDb().IsInterrupted())
                    {
                    GetTable().SetError("Geometry query interrupted.");
                    return BE_SQLITE_INTERRUPT;
                    }

                if ((idxNum & 1) == 0 || argc < 1)
                    {
                    GetTable().SetError("GeomVLib.GeometryEntries() requires an elementId argument.");
                    return BE_SQLITE_ERROR;
                    }

                int argIdx = 0;
                m_inputElementId.Assign(argv[argIdx]);
                DbValue const& elemIdArg = argv[argIdx++];

                if ((idxNum & 2) != 0 && argIdx < argc)
                    {
                    bool impossible = false, exactInt = false;
                    int64_t v = 0;
                    ClassifyIntegralFilterArg(argv[argIdx++], impossible, exactInt, v);
                    if (impossible)
                        return BE_SQLITE_OK;
                    if (exactInt)
                        {
                        if (v < 0 || v > 255)
                            return BE_SQLITE_OK;
                        m_filter.m_hasGeometryClass = true;
                        m_filter.m_geometryClass = static_cast<uint32_t>(v);
                        }
                    }

                if ((idxNum & 4) != 0 && argIdx < argc)
                    {
                    bool impossible = false, exactInt = false;
                    int64_t v = 0;
                    ClassifyIntegralFilterArg(argv[argIdx++], impossible, exactInt, v);
                    if (impossible)
                        return BE_SQLITE_OK;
                    if (exactInt)
                        {
                        // SubCategoryId = 0 is emitted as SQL NULL, so SubCategoryId = 0 never matches.
                        if (v == 0)
                            return BE_SQLITE_OK;
                        m_filter.m_hasSubCategoryId = true;
                        m_filter.m_subCategoryId = static_cast<uint64_t>(v);
                        }
                    }

                if (elemIdArg.IsNull() || elemIdArg.GetValueType() != DbValueType::IntegerVal)
                    return BE_SQLITE_OK;

                DgnElementId const elemId(static_cast<uint64_t>(elemIdArg.GetValueInt64()));
                if (!elemId.IsValid())
                    return BE_SQLITE_OK;

                Utf8String err;
                if (!m_reader.ReadElementMetadata(elemId, m_meta, err))
                    return err.empty() ? BE_SQLITE_OK : Fail(err);

                if (!m_meta.m_hasGeometryStream)
                    return BE_SQLITE_OK;

                m_frameIdStr = m_meta.m_frame.ToFrameIdString();
                if (!m_reader.ReadElementStream(m_meta, m_stream, err))
                    return Fail(err);
                m_entries.emplace(m_stream, m_meta.m_categoryId);
                return Next();
                }

            Utf8String EntryPath() const
                {
                if (!m_part || m_current->m_entryPath.empty())
                    return m_top.m_entryPath;
                return Utf8PrintfString("%s/%s", m_top.m_entryPath.c_str(), m_current->m_entryPath.c_str());
                }

            bool Materialize(Utf8StringR err)
                {
                if (!m_single.m_entries.empty())
                    return true;
                Transform const transform = m_part
                    ? Transform::FromProduct(m_meta.m_placementTransform, m_top.m_transform)
                    : m_meta.m_placementTransform;
                GeometryEntry entry = *m_current;
                entry.m_entryPath = EntryPath();
                entry.m_subCategoryId = m_subCategoryId;
                entry.m_geometryClass = m_geometryClass;
                if (!GeometryStreamCursorReader::TransformEntry(entry, transform, !m_meta.m_is3d, err))
                    return false;
                if (entry.m_liveGeom.IsValid() && entry.m_payload.empty())
                    {
                    BentleyGeometryFlatBuffer::GeometryToBytes(*entry.m_liveGeom, entry.m_payload);
                    if (entry.m_payload.empty())
                        {
                        err = "Failed to serialize GeometryEntries primitive.";
                        return false;
                        }
                    }
                m_single.m_frame = m_meta.m_frame;
                m_single.m_coordDim = m_meta.m_coordDim;
                m_single.m_sourceKind = SourceKind::SingleEntry;
                m_single.m_ogcRootType = entry.m_ogcType;
                m_single.m_hasBBox = false;
                m_single.m_bbox = DRange3d::NullRange();
                m_single.m_entries.push_back(std::move(entry));
                return true;
                }

            DbResult GetColumn(int i, Context& ctx) final
                {
                switch (static_cast<Columns>(i))
                    {
                    case Columns::ElementId:
                        ctx.SetResultInt64(static_cast<int64_t>(m_meta.m_elementId.GetValue()));
                        return BE_SQLITE_OK;

                    case Columns::ModelId:
                        ctx.SetResultInt64(static_cast<int64_t>(m_meta.m_modelId.GetValue()));
                        return BE_SQLITE_OK;

                    case Columns::FrameId:
                        ctx.SetResultText(m_frameIdStr.c_str(), static_cast<int>(m_frameIdStr.size()), CopyData::Yes);
                        return BE_SQLITE_OK;

                    case Columns::EntryPath:
                        {
                        Utf8String const path = EntryPath();
                        ctx.SetResultText(path.c_str(), static_cast<int>(path.size()), CopyData::Yes);
                        return BE_SQLITE_OK;
                        }

                    case Columns::NativeType:
                        {
                        Utf8CP t = EntryKindToString(m_current->m_kind);
                        ctx.SetResultText(t, static_cast<int>(strlen(t)), CopyData::No);
                        return BE_SQLITE_OK;
                        }

                    case Columns::PartId:
                        if (!m_part)
                            ctx.SetResultNull();
                        else
                            ctx.SetResultInt64(static_cast<int64_t>(m_part->m_part->m_partId));
                        return BE_SQLITE_OK;

                    case Columns::SubCategoryId:
                        if (m_subCategoryId == 0)
                            ctx.SetResultNull();
                        else
                            ctx.SetResultInt64(static_cast<int64_t>(m_subCategoryId));
                        return BE_SQLITE_OK;

                    case Columns::GeometryClass:
                        ctx.SetResultInt(static_cast<int>(m_geometryClass));
                        return BE_SQLITE_OK;

                    case Columns::Geometry:
                    case Columns::IGeometryCol:
                        {
                        bool const native = static_cast<Columns>(i) == Columns::IGeometryCol;
                        if (native && !IsIGeometryBackedKind(m_current->m_kind))
                            {
                            ctx.SetResultNull();
                            return BE_SQLITE_OK;
                            }
                        Utf8String err;
                        if (!Materialize(err))
                            {
                            ctx.SetResultError(err.c_str());
                            return BE_SQLITE_ERROR;
                            }
                        if (!native && m_serialized.empty())
                            {
                            m_single.RecomputeFlagsAndBBox();
                            if (!m_single.Serialize(m_serialized, err))
                                {
                                ctx.SetResultError(err.c_str());
                                return BE_SQLITE_ERROR;
                                }
                            }
                        auto const& blob = native ? m_single.m_entries.front().m_payload : m_serialized;
                        ctx.SetResultBlob(blob.data(), static_cast<int>(blob.size()), CopyData::Yes);
                        return BE_SQLITE_OK;
                        }

                    case Columns::InputElementId:
                        m_inputElementId.Emit(ctx);
                        return BE_SQLITE_OK;
                    }
                ctx.SetResultNull();
                return BE_SQLITE_OK;
                }
        };

        explicit Table(GeometryEntriesModule& module) : ECDbVirtualTable(module) {}

        DbResult Open(DbCursor*& cur) override
            {
            cur = new Cursor(*this);
            return BE_SQLITE_OK;
            }

        DbResult BestIndex(IndexInfo& indexInfo) final
            {
            int elemIdIdx = -1;
            int geomClassIdx = -1;
            int subCatIdx = -1;
            for (int i = 0; i < indexInfo.GetConstraintCount(); ++i)
                {
                auto pConstraint = indexInfo.GetConstraint(i);
                if (!pConstraint->IsUsable() || pConstraint->GetOp() != IndexInfo::Operator::EQ)
                    continue;
                int const col = pConstraint->GetColumn();
                if (col == static_cast<int>(Cursor::Columns::InputElementId) && elemIdIdx < 0)
                    elemIdIdx = i;
                else if (col == static_cast<int>(Cursor::Columns::GeometryClass) && geomClassIdx < 0)
                    geomClassIdx = i;
                else if (col == static_cast<int>(Cursor::Columns::SubCategoryId) && subCatIdx < 0)
                    subCatIdx = i;
                }

            if (elemIdIdx < 0)
                return BE_SQLITE_CONSTRAINT;

            int idxNum = 1;
            int nArg = 0;
            indexInfo.GetConstraintUsage(elemIdIdx)->SetArgvIndex(++nArg);
            indexInfo.GetConstraintUsage(elemIdIdx)->SetOmit(true);

            if (geomClassIdx >= 0)
                {
                idxNum |= 2;
                indexInfo.GetConstraintUsage(geomClassIdx)->SetArgvIndex(++nArg);
                }
            if (subCatIdx >= 0)
                {
                idxNum |= 4;
                indexInfo.GetConstraintUsage(subCatIdx)->SetArgvIndex(++nArg);
                }

            indexInfo.SetIdxNum(idxNum);
            indexInfo.SetEstimatedCost((idxNum != 1) ? 6.0 : 10.0);
            indexInfo.SetEstimatedRows((idxNum != 1) ? 2 : 4);
            return BE_SQLITE_OK;
            }
    };

    explicit GeometryEntriesModule(BeSQLite::EC::ECDbR db)
        : GeometryQueryModuleBase(
            db,
            NAME,
            "CREATE TABLE x(ElementId, ModelId, FrameId, EntryPath, NativeType, PartId, SubCategoryId, GeometryClass, Geometry, IGeometry, InputElementId HIDDEN)",
            R"xml(<?xml version="1.0" encoding="utf-8" ?>
            <ECSchema schemaName="GeomVLib" alias="GeomVLib" version="1.0.0" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
                <ECSchemaReference name="ECDbVirtual" version="01.00.00" alias="ecdbvir" />
                <ECCustomAttributes>
                    <VirtualSchema xmlns="ECDbVirtual.01.00.00"/>
                </ECCustomAttributes>
                <ECEntityClass typeName="GeometryEntries" modifier="Abstract">
                    <ECCustomAttributes>
                        <VirtualType xmlns="ECDbVirtual.01.00.00"/>
                    </ECCustomAttributes>
                    <ECProperty propertyName="ElementId" typeName="long" extendedTypeName="Id"/>
                    <ECProperty propertyName="ModelId" typeName="long" extendedTypeName="Id"/>
                    <ECProperty propertyName="FrameId" typeName="string"/>
                    <ECProperty propertyName="EntryPath" typeName="string"/>
                    <ECProperty propertyName="NativeType" typeName="string"/>
                    <ECProperty propertyName="PartId" typeName="long" extendedTypeName="Id"/>
                    <ECProperty propertyName="SubCategoryId" typeName="long" extendedTypeName="Id"/>
                    <ECProperty propertyName="GeometryClass" typeName="int"/>
                    <ECProperty propertyName="Geometry" typeName="binary"/>
                    <ECProperty propertyName="IGeometry" typeName="Bentley.Geometry.Common.IGeometry"/>
                </ECEntityClass>
            </ECSchema>)xml")
        {}

    DbResult Connect(DbVirtualTable*& out, Config& conf, int argc, const char* const* argv) final
        {
        out = new Table(*this);
        conf.SetTag(Config::Tags::Innocuous);
        return BE_SQLITE_OK;
        }
};

//=======================================================================================
// Shared implementation for Candidates3d and Candidates2d
// - Streams R-tree hits or probes the cached index boxes of a tiny model.
// - Scans nonindexed spatial 3D complement AT MOST ONCE per cursor via GeometryStreamCursorReader.
// - Supports ModelLocal3d and (for Candidates2d) ModelLocal2d frames explicitly.
//=======================================================================================
struct CandidatesTableBase : BeSQLite::EC::ECDbModule::ECDbVirtualTable
{
    bool m_is2d = false;

    struct Cursor final : ECDbCursor
    {
        enum class Columns
        {
            ElementId      = 0,
            ModelId        = 1,
            InSpatialIndex = 2,
            InputQuery     = 3, // HIDDEN
            InputDistance  = 4, // HIDDEN
        };

        enum class Phase
        {
            Done,
            RTreeScan,
            NonIndexedSpatial,
            ModelLocal3dScan,
            ModelLocal2dScan,
        };

        bool                                     m_is2d = false;
        GeometryStreamCursorReader               m_reader;
        SpatialIndexScan                         m_indexScan;
        BeSQLite::Statement                      m_modelLocal3dStmt;
        BeSQLite::Statement                      m_modelLocal2dStmt;

        Phase                                    m_phase = Phase::Done;
        DRange3d                                 m_searchRange = DRange3d::NullRange();
        GeometryFrame                            m_queryFrame;
        std::optional<uint64_t>                  m_modelFilter;

        bvector<NonIndexedSpatialElement> const* m_nonIndexedList = nullptr;
        size_t                                   m_nonIndexedIdx = 0;

        uint64_t                                 m_curElementId = 0;
        uint64_t                                 m_curModelId = 0;
        int                                      m_curInSpatialIndex = 0;
        size_t                                   m_emittedCount = 0;

        EchoedArg                                m_inputQuery;
        EchoedArg                                m_inputDistance;

        Cursor(CandidatesTableBase& vt, bool is2d)
            : ECDbCursor(vt), m_is2d(is2d),
              m_reader(
                  static_cast<GeometryQueryModuleBase&>(vt.GetModule()).GetECDb(),
                  static_cast<GeometryQueryModuleBase&>(vt.GetModule()).m_sharedNonIndexedCache),
              m_indexScan(is2d ? SpatialSearch::Overlap2d : SpatialSearch::Overlap3d)
            {}

        bool Eof() final {return m_phase == Phase::Done;}

        DbResult Close() final
            {
            m_indexScan.Finalize();
            m_modelLocal3dStmt.Finalize();
            m_modelLocal2dStmt.Finalize();
            m_reader.Reset();
            m_phase = Phase::Done;
            return BE_SQLITE_OK;
            }

        DbResult GetRowId(int64_t& rowId) final
            {
            rowId = static_cast<int64_t>(m_curElementId);
            return BE_SQLITE_OK;
            }

        DbResult EnsureModelLocal2dStmt()
            {
            if (m_modelLocal2dStmt.IsPrepared())
                return BE_SQLITE_OK;
            DbResult rc = m_modelLocal2dStmt.Prepare(m_reader.GetDb(),
                "SELECT e.Id, e.ModelId,"
                " g.Origin_X, g.Origin_Y, g.Rotation,"
                " g.BBoxLow_X, g.BBoxLow_Y, g.BBoxHigh_X, g.BBoxHigh_Y"
                " FROM bis_Element e JOIN bis_GeometricElement2d g ON g.ElementId = e.Id"
                " WHERE e.ModelId = ? AND g.GeometryStream IS NOT NULL");
            if (rc != BE_SQLITE_OK)
                GetTable().SetError("Failed to prepare model-local 2D candidate query.");
            return rc;
            }

        DbResult Advance()
            {
            BeSQLite::EC::ECDbR db = m_reader.GetDb();
            for (;;)
                {
                if (db.IsInterrupted())
                    {
                    m_phase = Phase::Done;
                    GetTable().SetError("Geometry query interrupted.");
                    return BE_SQLITE_INTERRUPT;
                    }

                if (m_emittedCount >= kMaxCandidateRows)
                    {
                    m_phase = Phase::Done;
                    GetTable().SetError("Candidate query exceeded maximum candidate row limit.");
                    return BE_SQLITE_ERROR;
                    }

                switch (m_phase)
                    {
                    case Phase::Done:
                        return BE_SQLITE_OK;

                    case Phase::RTreeScan:
                        {
                        SpatialIndexScan::Hit hit;
                        DbResult step = m_indexScan.Next(hit);
                        if (step == BE_SQLITE_ROW)
                            {
                            m_curElementId = hit.m_elementId;
                            m_curModelId = hit.m_modelId;
                            m_curInSpatialIndex = 1;
                            ++m_emittedCount;
                            return BE_SQLITE_OK;
                            }
                        m_indexScan.Reset();
                        if (step != BE_SQLITE_DONE)
                            {
                            m_phase = Phase::Done;
                            bool const interrupted = (step == BE_SQLITE_INTERRUPT) || db.IsInterrupted();
                            GetTable().SetError(interrupted ? "Geometry query interrupted." : "Error stepping spatial index R-tree.");
                            return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                            }

                        // Transition to once-per-cursor cached nonindexed spatial 3D elements.
                        Utf8String err;
                        auto isInt = MakeDbInterruptCheck(db);
                        bool const gotNonIndexed = m_modelFilter
                            ? m_reader.GetNonIndexedSpatialElementsForModel(DgnModelId(*m_modelFilter), m_nonIndexedList, isInt, err)
                            : m_reader.GetNonIndexedSpatialElements(m_nonIndexedList, isInt, err);
                        if (!gotNonIndexed)
                            {
                            m_phase = Phase::Done;
                            bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                            GetTable().SetError(err.empty() ? "Failed to read nonindexed spatial elements." : err.c_str());
                            return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                            }
                        m_nonIndexedIdx = 0;
                        m_phase = Phase::NonIndexedSpatial;
                        continue;
                        }

                    case Phase::NonIndexedSpatial:
                        {
                        if (m_nonIndexedList == nullptr || m_nonIndexedIdx >= m_nonIndexedList->size())
                            {
                            m_phase = Phase::Done;
                            return BE_SQLITE_OK;
                            }
                        NonIndexedSpatialElement const& elem = (*m_nonIndexedList)[m_nonIndexedIdx++];
                        if (elem.m_hasRange && !elem.m_range.IsNull())
                            {
                            bool const overlaps = m_is2d
                                ? RangesIntersectXY(elem.m_range, m_searchRange)
                                : elem.m_range.IntersectsWith(m_searchRange);
                            if (!overlaps)
                                continue;
                            }
                        m_curElementId = elem.m_elementId.GetValue();
                        m_curModelId = elem.m_modelId.GetValue();
                        m_curInSpatialIndex = 0;
                        ++m_emittedCount;
                        return BE_SQLITE_OK;
                        }

                    case Phase::ModelLocal3dScan:
                        {
                        DbResult step = m_modelLocal3dStmt.Step();
                        if (step == BE_SQLITE_ROW)
                            {
                            DRange3d const elemRange = GeometryStreamCursorReader::ReadPlacementRange3d(m_modelLocal3dStmt);
                            if (!elemRange.IsNull())
                                {
                                bool const overlaps = m_is2d
                                    ? RangesIntersectXY(elemRange, m_searchRange)
                                    : elemRange.IntersectsWith(m_searchRange);
                                if (!overlaps)
                                    continue;
                                }
                            m_curElementId = m_modelLocal3dStmt.GetValueUInt64(0);
                            m_curModelId = m_modelLocal3dStmt.GetValueUInt64(1);
                            m_curInSpatialIndex = 0;
                            ++m_emittedCount;
                            return BE_SQLITE_OK;
                            }
                        m_modelLocal3dStmt.Reset();
                        m_modelLocal3dStmt.ClearBindings();
                        m_phase = Phase::Done;
                        if (step != BE_SQLITE_DONE)
                            {
                            bool const interrupted = (step == BE_SQLITE_INTERRUPT) || db.IsInterrupted();
                            GetTable().SetError(interrupted ? "Geometry query interrupted." : "Error scanning model-local 3D candidates.");
                            return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                            }
                        return BE_SQLITE_OK;
                        }

                    case Phase::ModelLocal2dScan:
                        {
                        DbResult step = m_modelLocal2dStmt.Step();
                        if (step == BE_SQLITE_ROW)
                            {
                            if (!m_modelLocal2dStmt.IsColumnNull(2) && !m_modelLocal2dStmt.IsColumnNull(5))
                                {
                                DPoint2d origin = DPoint2d::From(
                                    m_modelLocal2dStmt.GetValueDouble(2),
                                    m_modelLocal2dStmt.GetValueDouble(3));
                                Angle rot = Angle::FromDegrees(m_modelLocal2dStmt.GetValueDouble(4));
                                ElementAlignedBox2d localBox(
                                    m_modelLocal2dStmt.GetValueDouble(5),
                                    m_modelLocal2dStmt.GetValueDouble(6),
                                    m_modelLocal2dStmt.GetValueDouble(7),
                                    m_modelLocal2dStmt.GetValueDouble(8));
                                Placement2d placement(origin, rot, localBox);
                                AxisAlignedBox3d elemRange = placement.CalculateRange();
                                if (!elemRange.IsNull() && !RangesIntersectXY(elemRange, m_searchRange))
                                    continue;
                                }
                            m_curElementId = m_modelLocal2dStmt.GetValueUInt64(0);
                            m_curModelId = m_modelLocal2dStmt.GetValueUInt64(1);
                            m_curInSpatialIndex = 0;
                            ++m_emittedCount;
                            return BE_SQLITE_OK;
                            }
                        m_modelLocal2dStmt.Reset();
                        m_modelLocal2dStmt.ClearBindings();
                        m_phase = Phase::Done;
                        if (step != BE_SQLITE_DONE)
                            {
                            bool const interrupted = (step == BE_SQLITE_INTERRUPT) || db.IsInterrupted();
                            GetTable().SetError(interrupted ? "Geometry query interrupted." : "Error scanning model-local 2D candidates.");
                            return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                            }
                        return BE_SQLITE_OK;
                        }
                    }
                }
            }

        DbResult Next() final {return Advance();}

        DbResult Filter(int idxNum, const char* idxStr, int argc, DbValue* argv) final
            {
            m_indexScan.Reset();
            for (auto stmt : {&m_modelLocal3dStmt, &m_modelLocal2dStmt})
                {
                if (stmt->IsPrepared())
                    {
                    stmt->Reset();
                    stmt->ClearBindings();
                    }
                }

            m_phase = Phase::Done;
            m_nonIndexedList = nullptr;
            m_nonIndexedIdx = 0;
            m_emittedCount = 0;
            m_modelFilter.reset();
            m_inputQuery.Clear();
            m_inputDistance.Clear();

            if (m_reader.GetDb().IsInterrupted())
                {
                GetTable().SetError("Geometry query interrupted.");
                return BE_SQLITE_INTERRUPT;
                }

            if ((idxNum & 3) != 3 || argc < 2)
                {
                GetTable().SetError(m_is2d
                    ? "GeomVLib.Candidates2d() requires (queryRangeOrGeometry, distance)."
                    : "GeomVLib.Candidates3d() requires (queryRangeOrGeometry, distance).");
                return BE_SQLITE_ERROR;
                }

            m_inputQuery.Assign(argv[0]);
            m_inputDistance.Assign(argv[1]);

            // Always validate required TVF arguments before short-circuiting on optional ModelId filter.
            if (argv[0].IsNull() || argv[1].IsNull())
                return BE_SQLITE_OK;

            if (argv[0].GetValueType() != DbValueType::BlobVal)
                {
                GetTable().SetError("Candidate search query argument must be a BBox or Geometry binary value.");
                return BE_SQLITE_ERROR;
                }

            Utf8String err;
            double distance = 0.0;
            if (!TryReadNumericDouble(argv[1], distance, "distance", err))
                {
                GetTable().SetError(err.c_str());
                return BE_SQLITE_ERROR;
                }
            if (distance < 0.0)
                {
                GetTable().SetError("Candidate search distance must be non-negative.");
                return BE_SQLITE_ERROR;
                }

            DRange3d queryRange = DRange3d::NullRange();
            bool isEmpty = false;
            if (!GeometryQueryValue::TryExtractQueryRangeAndFrame(
                    argv[0].GetValueBlob(), argv[0].GetValueBytes(),
                    queryRange, m_queryFrame, isEmpty, err)
                || !m_reader.ValidateModelLocal3d(m_queryFrame, err))
                {
                GetTable().SetError(err.c_str());
                return m_reader.GetDb().IsInterrupted() || err.ContainsI("interrupted") ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                }

            if ((idxNum & 4) != 0 && argc >= 3)
                {
                if (argv[2].IsNull())
                    return BE_SQLITE_OK;
                if (argv[2].GetValueType() == DbValueType::IntegerVal)
                    {
                    m_modelFilter = static_cast<uint64_t>(argv[2].GetValueInt64());
                    }
                else if (argv[2].GetValueType() == DbValueType::FloatVal)
                    {
                    double const d = argv[2].GetValueDouble();
                    if (!std::isfinite(d) || std::trunc(d) != d
                        || d < static_cast<double>(std::numeric_limits<int64_t>::min())
                        || d >= 9223372036854775808.0)
                        return BE_SQLITE_OK;
                    m_modelFilter = static_cast<uint64_t>(static_cast<int64_t>(d));
                    }
                else
                    {
                    // ModelId values are emitted as Int64 in an untyped vtab column, so text/blob
                    // equality can never match in SQLite; return empty after required args validated.
                    return BE_SQLITE_OK;
                    }
                }

            if (isEmpty || queryRange.IsNull())
                return BE_SQLITE_OK;

            if (!m_is2d && m_queryFrame.m_kind == FrameKind::ModelLocal2d)
                {
                GetTable().SetError("GeomVLib.Candidates3d cannot search a 2D model frame; use GeomVLib.Candidates2d instead.");
                return BE_SQLITE_ERROR;
                }

            m_searchRange = queryRange;
            m_searchRange.low.x -= distance;
            m_searchRange.low.y -= distance;
            m_searchRange.high.x += distance;
            m_searchRange.high.y += distance;
            if (!m_is2d)
                {
                m_searchRange.low.z -= distance;
                m_searchRange.high.z += distance;
                }

            if (m_queryFrame.m_kind == FrameKind::Spatial3d)
                {
                DbResult rc = m_indexScan.Start(m_reader, m_searchRange, m_modelFilter);
                if (rc != BE_SQLITE_OK)
                    {
                    GetTable().SetError("Failed to start spatial index candidate query.");
                    return rc;
                    }
                m_phase = Phase::RTreeScan;
                return Advance();
                }

            if (m_queryFrame.m_kind == FrameKind::ModelLocal3d)
                {
                if (m_modelFilter && *m_modelFilter != m_queryFrame.m_modelId)
                    return BE_SQLITE_OK;
                DbResult rc = m_reader.StartModelLocal3dScan(m_modelLocal3dStmt, m_queryFrame.m_modelId);
                if (rc != BE_SQLITE_OK)
                    {
                    GetTable().SetError("Failed to start model-local 3D candidate query.");
                    return rc;
                    }
                m_phase = Phase::ModelLocal3dScan;
                return Advance();
                }

            if (m_queryFrame.m_kind == FrameKind::ModelLocal2d)
                {
                if (m_modelFilter && *m_modelFilter != m_queryFrame.m_modelId)
                    return BE_SQLITE_OK;
                DbResult rc = EnsureModelLocal2dStmt();
                if (rc != BE_SQLITE_OK)
                    return rc;
                m_modelLocal2dStmt.BindUInt64(1, m_queryFrame.m_modelId);
                m_phase = Phase::ModelLocal2dScan;
                return Advance();
                }

            GetTable().SetError("Candidate search requires a framed geometry value or bounding box.");
            return BE_SQLITE_ERROR;
            }

        DbResult GetColumn(int i, Context& ctx) final
            {
            switch (static_cast<Columns>(i))
                {
                case Columns::ElementId:
                    ctx.SetResultInt64(static_cast<int64_t>(m_curElementId));
                    return BE_SQLITE_OK;
                case Columns::ModelId:
                    ctx.SetResultInt64(static_cast<int64_t>(m_curModelId));
                    return BE_SQLITE_OK;
                case Columns::InSpatialIndex:
                    ctx.SetResultInt(m_curInSpatialIndex);
                    return BE_SQLITE_OK;
                case Columns::InputQuery:
                    m_inputQuery.Emit(ctx);
                    return BE_SQLITE_OK;
                case Columns::InputDistance:
                    m_inputDistance.Emit(ctx);
                    return BE_SQLITE_OK;
                }
            ctx.SetResultNull();
            return BE_SQLITE_OK;
            }
    };

    CandidatesTableBase(BeSQLite::EC::ECDbModule& module, bool is2d)
        : ECDbVirtualTable(module), m_is2d(is2d) {}

    DbResult Open(DbCursor*& cur) override
        {
        cur = new Cursor(*this, m_is2d);
        return BE_SQLITE_OK;
        }

    DbResult BestIndex(IndexInfo& indexInfo) final
        {
        int queryIdx = -1;
        int distIdx = -1;
        int modelIdx = -1;

        for (int i = 0; i < indexInfo.GetConstraintCount(); ++i)
            {
            auto pConstraint = indexInfo.GetConstraint(i);
            if (!pConstraint->IsUsable() || pConstraint->GetOp() != IndexInfo::Operator::EQ)
                continue;
            int const col = pConstraint->GetColumn();
            if (col == static_cast<int>(Cursor::Columns::InputQuery) && queryIdx < 0)
                queryIdx = i;
            else if (col == static_cast<int>(Cursor::Columns::InputDistance) && distIdx < 0)
                distIdx = i;
            else if (col == static_cast<int>(Cursor::Columns::ModelId) && modelIdx < 0)
                modelIdx = i;
            }

        if (queryIdx < 0 || distIdx < 0)
            return BE_SQLITE_CONSTRAINT;

        int idxNum = 1 | 2;
        int nArg = 0;
        indexInfo.GetConstraintUsage(queryIdx)->SetArgvIndex(++nArg);
        indexInfo.GetConstraintUsage(queryIdx)->SetOmit(true);
        indexInfo.GetConstraintUsage(distIdx)->SetArgvIndex(++nArg);
        indexInfo.GetConstraintUsage(distIdx)->SetOmit(true);

        if (modelIdx >= 0)
            {
            idxNum |= 4;
            indexInfo.GetConstraintUsage(modelIdx)->SetArgvIndex(++nArg);
            // Leave SetOmit(false) so SQLite also verifies ModelId cleanly.
            indexInfo.SetEstimatedCost(12.0);
            indexInfo.SetEstimatedRows(10);
            }
        else
            {
            indexInfo.SetEstimatedCost(25.0);
            indexInfo.SetEstimatedRows(32);
            }

        indexInfo.SetIdxNum(idxNum);
        return BE_SQLITE_OK;
        }
};

//=======================================================================================
// 3. GeomVLib.Candidates3d(queryRangeOrGeometry, distance)
//=======================================================================================
struct Candidates3dModule final : GeometryQueryModuleBase
{
    static constexpr Utf8CP NAME = "Candidates3d";

    explicit Candidates3dModule(BeSQLite::EC::ECDbR db)
        : GeometryQueryModuleBase(
            db,
            NAME,
            "CREATE TABLE x(ElementId, ModelId, InSpatialIndex, InputQuery HIDDEN, InputDistance HIDDEN)",
            R"xml(<?xml version="1.0" encoding="utf-8" ?>
            <ECSchema schemaName="GeomVLib" alias="GeomVLib" version="1.0.0" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
                <ECSchemaReference name="ECDbVirtual" version="01.00.00" alias="ecdbvir" />
                <ECCustomAttributes>
                    <VirtualSchema xmlns="ECDbVirtual.01.00.00"/>
                </ECCustomAttributes>
                <ECEntityClass typeName="Candidates3d" modifier="Abstract">
                    <ECCustomAttributes>
                        <VirtualType xmlns="ECDbVirtual.01.00.00"/>
                    </ECCustomAttributes>
                    <ECProperty propertyName="ElementId" typeName="long" extendedTypeName="Id"/>
                    <ECProperty propertyName="ModelId" typeName="long" extendedTypeName="Id"/>
                    <ECProperty propertyName="InSpatialIndex" typeName="int"/>
                </ECEntityClass>
            </ECSchema>)xml")
        {}

    DbResult Connect(DbVirtualTable*& out, Config& conf, int argc, const char* const* argv) final
        {
        out = new CandidatesTableBase(*this, false);
        conf.SetTag(Config::Tags::Innocuous);
        return BE_SQLITE_OK;
        }
};

//=======================================================================================
// 4. GeomVLib.Candidates2d(queryRangeOrGeometry, distance)
//=======================================================================================
struct Candidates2dModule final : GeometryQueryModuleBase
{
    static constexpr Utf8CP NAME = "Candidates2d";

    explicit Candidates2dModule(BeSQLite::EC::ECDbR db)
        : GeometryQueryModuleBase(
            db,
            NAME,
            "CREATE TABLE x(ElementId, ModelId, InSpatialIndex, InputQuery HIDDEN, InputDistance HIDDEN)",
            R"xml(<?xml version="1.0" encoding="utf-8" ?>
            <ECSchema schemaName="GeomVLib" alias="GeomVLib" version="1.0.0" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
                <ECSchemaReference name="ECDbVirtual" version="01.00.00" alias="ecdbvir" />
                <ECCustomAttributes>
                    <VirtualSchema xmlns="ECDbVirtual.01.00.00"/>
                </ECCustomAttributes>
                <ECEntityClass typeName="Candidates2d" modifier="Abstract">
                    <ECCustomAttributes>
                        <VirtualType xmlns="ECDbVirtual.01.00.00"/>
                    </ECCustomAttributes>
                    <ECProperty propertyName="ElementId" typeName="long" extendedTypeName="Id"/>
                    <ECProperty propertyName="ModelId" typeName="long" extendedTypeName="Id"/>
                    <ECProperty propertyName="InSpatialIndex" typeName="int"/>
                </ECEntityClass>
            </ECSchema>)xml")
        {}

    DbResult Connect(DbVirtualTable*& out, Config& conf, int argc, const char* const* argv) final
        {
        out = new CandidatesTableBase(*this, true);
        conf.SetTag(Config::Tags::Innocuous);
        return BE_SQLITE_OK;
        }
};

//=======================================================================================
// 5 & 6. GeomVLib.Nearest3d / GeomVLib.Nearest2d
//    Signature: (queryGeometry, k [, excludeElementId [, modelId [, chordTolerance [, categoryId [, classFilter]]]]])
//    - Score-ordered indexed search plus the nonindexed complement, or a model-local scan.
//    - Filters (excludeElementId, modelId, categoryId, classFilter) applied BEFORE the k limit.
//    - Deterministic ordering by (Distance ASC, ElementId ASC).
//=======================================================================================
struct NearestTableBase final : BeSQLite::EC::ECDbModule::ECDbVirtualTable
{
    bool m_is2d = false;

    struct NearestResult
    {
        double   m_distance  = 0.0;
        uint64_t m_elementId = 0;
        uint64_t m_modelId   = 0;

        bool operator<(NearestResult const& rhs) const
            {
            if (m_distance != rhs.m_distance)
                return m_distance < rhs.m_distance;
            return m_elementId < rhs.m_elementId;
            }
    };

    struct Cursor final : ECDbCursor
    {
        enum class Columns
        {
            ElementId             = 0,
            ModelId               = 1,
            Distance              = 2,
            InputQuery            = 3, // HIDDEN
            InputK                = 4, // HIDDEN
            InputExcludeElementId = 5, // HIDDEN
            InputModelId          = 6, // HIDDEN
            InputChordTolerance   = 7, // HIDDEN
            InputCategoryId       = 8, // HIDDEN
            InputClassFilter      = 9, // HIDDEN
        };

        bool                       m_is2d = false;
        GeometryStreamCursorReader m_reader;
        SpatialIndexScan           m_indexScan;
        BeSQLite::Statement        m_modelLocal3dStmt;
        BeSQLite::Statement        m_modelLocal2dStmt;
        bvector<NearestResult>     m_results;
        size_t                     m_index = 0;

        EchoedArg                  m_inputQuery;
        EchoedArg                  m_inputK;
        EchoedArg                  m_inputExcludeId;
        EchoedArg                  m_inputModelId;
        EchoedArg                  m_inputChordTolerance;
        EchoedArg                  m_inputCategoryId;
        EchoedArg                  m_inputClassFilter;

        explicit Cursor(NearestTableBase& vt)
            : ECDbCursor(vt),
              m_is2d(vt.m_is2d),
              m_reader(
                  static_cast<GeometryQueryModuleBase&>(vt.GetModule()).GetECDb(),
                  static_cast<GeometryQueryModuleBase&>(vt.GetModule()).m_sharedNonIndexedCache),
              m_indexScan(vt.m_is2d ? SpatialSearch::Nearest2d : SpatialSearch::Nearest3d)
            {}

        Utf8CP FnName() const {return m_is2d ? "GeomVLib.Nearest2d()" : "GeomVLib.Nearest3d()";}

        bool Eof() final {return m_index >= m_results.size();}

        DbResult Close() final
            {
            m_indexScan.Finalize();
            m_modelLocal3dStmt.Finalize();
            m_modelLocal2dStmt.Finalize();
            m_reader.Reset();
            m_results.clear();
            m_index = 0;
            return BE_SQLITE_OK;
            }

        DbResult Next() final
            {
            if (m_index < m_results.size())
                ++m_index;
            return BE_SQLITE_OK;
            }

        DbResult GetRowId(int64_t& rowId) final
            {
            rowId = static_cast<int64_t>(m_results[m_index].m_elementId);
            return BE_SQLITE_OK;
            }

        static void InsertTopK(bvector<NearestResult>& results, size_t k, NearestResult const& cand)
            {
            if (results.size() == k)
                {
                if (!(cand < results.front()))
                    return;
                std::pop_heap(results.begin(), results.end());
                results.back() = cand;
                }
            else
                results.push_back(cand);
            std::push_heap(results.begin(), results.end());
            }

        struct DeferredCandidate
            {
            uint64_t   m_elementId = 0;
            uint64_t   m_modelId = 0;
            double     m_lowerBound = 0.0;
            bool       m_hadFailedCutoff = false;
            double     m_failedCutoff = 0.0;
            Utf8String m_budgetError;
            };

        static SpatialRangeFilter MakeSpatialRangeFilter(DRange3dCR queryBox, double currentCutoff, bool is2d)
            {
            double const maxCoord = std::max(
                std::max(std::fabs(queryBox.low.x), std::fabs(queryBox.high.x)),
                std::max(
                    std::max(std::fabs(queryBox.low.y), std::fabs(queryBox.high.y)),
                    std::max(std::fabs(queryBox.low.z), std::fabs(queryBox.high.z))));
            double const slack = std::max(1e-6, 1e-9 * (maxCoord + std::max(0.0, currentCutoff)));
            return SpatialRangeFilter{queryBox, currentCutoff + slack, is2d, nullptr};
            }

        bool EvaluateCandidate(
            PreparedGeometry const& queryPrepared,
            General3dGeometrySet const* queryGeneralSet,
            double chordTolerance,
            ElementPreFilter const& preFilter,
            DgnElementId candElemId,
            uint64_t candModelId,
            size_t k,
            bool allowDefer,
            bool allowSoftDefer,
            bool& outDeferred,
            bool& outSoftDeferred,
            bool& outHadCutoff,
            double& outUsedCutoff,
            InterruptCheck const& isInt,
            Utf8StringR err)
            {
            outDeferred = false;
            outSoftDeferred = false;
            outHadCutoff = false;
            outUsedCutoff = -1.0;

            ElementGeometryMeta meta;
            if (!m_reader.ReadElementMetadata(candElemId, meta, err))
                return err.empty(); // Skip non-geometric row if no error
            if (!preFilter.MatchesClass(meta.m_classId.GetValue())
                || !preFilter.MatchesCategory(meta.m_categoryId.GetValue()))
                return true;
            if (!meta.m_hasGeometryStream)
                return true;

            SpatialRangeFilter rangeFilter;
            SpatialRangeFilter const* rangeFilterPtr = nullptr;
            bool* deferFlagPtr = nullptr;
            bool* softDeferFlagPtr = nullptr;
            if (queryGeneralSet != nullptr)
                {
                if (m_results.size() == k)
                    {
                    outHadCutoff = true;
                    outUsedCutoff = Tolerance::NearestCutoff(m_results.front().m_distance);
                    rangeFilter = MakeSpatialRangeFilter(queryPrepared.m_value.m_bbox, outUsedCutoff, m_is2d);
                    rangeFilterPtr = &rangeFilter;
                    }
                else if (allowSoftDefer)
                    {
                    softDeferFlagPtr = &outSoftDeferred;
                    }
                if (allowDefer)
                    deferFlagPtr = &outDeferred;
                }

            GeometryQueryValue candVal;
            if (!m_reader.ReadElementGeometryValue(meta, candVal, isInt, err, rangeFilterPtr, deferFlagPtr, true, softDeferFlagPtr))
                {
                if (outSoftDeferred || outDeferred)
                    return true;
                return false;
                }

            if (candVal.m_isEmpty)
                return true;

            auto candPrepared = PreparedGeometry::CreateFromValue(std::move(candVal));
            std::optional<double> dist;
            if (queryGeneralSet != nullptr)
                {
                General3dGeometrySetPtr candGeneralSet;
                bool candHasMath = false;
                if (!PrepareGeneral3dGeometry(*candPrepared, chordTolerance, candGeneralSet, candHasMath, isInt, err, &m_reader, candElemId))
                    return false;
                if (!candHasMath || candGeneralSet == nullptr)
                    return true;
                if (m_is2d)
                    {
                    if (!ComputeGeneral2dDistance(*queryGeneralSet, *candGeneralSet, outUsedCutoff, dist, isInt, err))
                        return false;
                    }
                else
                    {
                    if (!ComputeGeneral3dDistance(*queryGeneralSet, *candGeneralSet, outUsedCutoff, dist, isInt, err))
                        return false;
                    }
                }
            else
                {
                if (m_is2d)
                    {
                    if (!OgcDistance2d(queryPrepared, *candPrepared, dist, isInt, err))
                        return false;
                    }
                else
                    {
                    if (!Ogc3DDistance(queryPrepared, *candPrepared, dist, isInt, err))
                        return false;
                    }
                }

            if (dist.has_value())
                InsertTopK(m_results, k, NearestResult{*dist, candElemId.GetValue(), candModelId});
            return true;
            }

        DbResult Filter(int idxNum, const char* idxStr, int argc, DbValue* argv) final
            {
            m_results.clear();
            m_index = 0;
            m_inputQuery.Clear();
            m_inputK.Clear();
            m_inputExcludeId.Clear();
            m_inputModelId.Clear();
            m_inputChordTolerance.Clear();
            m_inputCategoryId.Clear();
            m_inputClassFilter.Clear();

            BeSQLite::EC::ECDbR db = m_reader.GetDb();
            if (db.IsInterrupted())
                {
                GetTable().SetError("Geometry query interrupted.");
                return BE_SQLITE_INTERRUPT;
                }

            if ((idxNum & 3) != 3 || argc < 2)
                {
                Utf8PrintfString msg("%s requires (queryGeometry, k [, excludeElementId [, modelId [, chordTolerance [, categoryId [, classFilter]]]]]).", FnName());
                GetTable().SetError(msg.c_str());
                return BE_SQLITE_ERROR;
                }

            int argIdx = 0;
            m_inputQuery.Assign(argv[argIdx]);
            DbValue const& queryArg = argv[argIdx++];
            m_inputK.Assign(argv[argIdx]);
            DbValue const& kArg = argv[argIdx++];

            Utf8String err;
            ElementPreFilter preFilter;

            if ((idxNum & 4) != 0 && argIdx < argc)
                {
                m_inputExcludeId.Assign(argv[argIdx]);
                if (!ParseOptionalIdArg(argv[argIdx], preFilter.m_excludeElementId, FnName(), "excludeElementId", err))
                    {
                    GetTable().SetError(err.c_str());
                    return BE_SQLITE_ERROR;
                    }
                ++argIdx;
                }

            if ((idxNum & 8) != 0 && argIdx < argc)
                {
                m_inputModelId.Assign(argv[argIdx]);
                if (!ParseOptionalIdArg(argv[argIdx], preFilter.m_modelId, FnName(), "modelId", err))
                    {
                    GetTable().SetError(err.c_str());
                    return BE_SQLITE_ERROR;
                    }
                ++argIdx;
                }

            bool hasChordTolerance = false;
            double chordTolerance = 0.0;
            if ((idxNum & 16) != 0 && argIdx < argc)
                {
                m_inputChordTolerance.Assign(argv[argIdx]);
                if (!argv[argIdx].IsNull())
                    {
                    Utf8String tolErr;
                    if (!TryReadNumericDouble(argv[argIdx], chordTolerance, "chordTolerance", tolErr) || chordTolerance <= 0.0)
                        {
                        Utf8PrintfString msg("%s: chordTolerance must be a finite positive number or NULL.", FnName());
                        GetTable().SetError(msg.c_str());
                        return BE_SQLITE_ERROR;
                        }
                    hasChordTolerance = true;
                    }
                ++argIdx;
                }

            if ((idxNum & 32) != 0 && argIdx < argc)
                {
                m_inputCategoryId.Assign(argv[argIdx]);
                if (!ParseOptionalIdArg(argv[argIdx], preFilter.m_categoryId, FnName(), "categoryId", err))
                    {
                    GetTable().SetError(err.c_str());
                    return BE_SQLITE_ERROR;
                    }
                ++argIdx;
                }

            if ((idxNum & 64) != 0 && argIdx < argc)
                {
                m_inputClassFilter.Assign(argv[argIdx]);
                if (!m_reader.ResolveClassFilter(argv[argIdx], preFilter.m_hasClassFilter, preFilter.m_allowedClassIds, err))
                    {
                    bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                    GetTable().SetError(err.c_str());
                    return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                    }
                ++argIdx;
                }

            if (queryArg.IsNull() || kArg.IsNull())
                return BE_SQLITE_OK;

            if (queryArg.GetValueType() != DbValueType::BlobVal)
                {
                Utf8PrintfString msg("%s: queryGeometry must be a Geometry binary value.", FnName());
                GetTable().SetError(msg.c_str());
                return BE_SQLITE_ERROR;
                }

            if (kArg.GetValueType() != DbValueType::IntegerVal)
                {
                Utf8PrintfString msg("%s: k must be a non-negative integer.", FnName());
                GetTable().SetError(msg.c_str());
                return BE_SQLITE_ERROR;
                }
            int64_t const kSigned = kArg.GetValueInt64();
            if (kSigned < 0 || static_cast<size_t>(kSigned) > kMaxCandidateRows)
                {
                Utf8PrintfString msg("%s: k must be non-negative and within limits.", FnName());
                GetTable().SetError(msg.c_str());
                return BE_SQLITE_ERROR;
                }
            size_t const k = static_cast<size_t>(kSigned);

            auto queryPrepared = PreparedGeometry::CreateFromBlob(queryArg.GetValueBlob(), queryArg.GetValueBytes(), err);
            if (queryPrepared == nullptr)
                {
                GetTable().SetError(err.c_str());
                return BE_SQLITE_ERROR;
                }

            GeometryQueryValue const& qv = queryPrepared->m_value;
            if (qv.m_frame.m_kind == FrameKind::UnframedOgc)
                {
                Utf8PrintfString msg("%s requires a framed geometry value; associate a frame with iModel_in_frame(geom, frameId).", FnName());
                GetTable().SetError(msg.c_str());
                return BE_SQLITE_ERROR;
                }
            if (!m_is2d && qv.m_frame.m_kind == FrameKind::ModelLocal2d)
                {
                GetTable().SetError("GeomVLib.Nearest3d() cannot search a 2D model frame; use GeomVLib.Nearest2d() instead.");
                return BE_SQLITE_ERROR;
                }
            if (!m_reader.ValidateModelLocal3d(qv.m_frame, err))
                {
                GetTable().SetError(err.c_str());
                return db.IsInterrupted() || err.ContainsI("interrupted") ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                }

            auto isInt = MakeDbInterruptCheck(db);
            General3dGeometrySetPtr queryGeneralSet;
            if (hasChordTolerance)
                {
                if (!qv.m_isEmpty)
                    {
                    if (!m_is2d && qv.m_coordDim == 2)
                        {
                        GetTable().SetError("GeomVLib.Nearest3d() requires 3D queryGeometry (2D OGC geometry has no Z coordinate).");
                        return BE_SQLITE_ERROR;
                        }
                    bool queryHasMath = false;
                    if (!PrepareGeneral3dGeometry(*queryPrepared, chordTolerance, queryGeneralSet, queryHasMath, isInt, err))
                        {
                        bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                        GetTable().SetError(err.c_str());
                        return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                        }
                    if (!queryHasMath || queryGeneralSet == nullptr)
                        {
                        Utf8PrintfString msg("%s queryGeometry contains no mathematical geometry.", FnName());
                        GetTable().SetError(msg.c_str());
                        return BE_SQLITE_ERROR;
                        }
                    }
                }
            else
                {
                bool const valid = m_is2d
                    ? ValidateOgc2dQueryGeometry(*queryPrepared, "GeomVLib.Nearest2d", isInt, err)
                    : ValidateOgc3dQueryGeometry(*queryPrepared, "GeomVLib.Nearest3d", isInt, err);
                if (!valid)
                    {
                    bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                    GetTable().SetError(err.c_str());
                    return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                    }
                }

            if (k == 0 || qv.m_isEmpty || !qv.m_hasBBox || qv.m_bbox.IsNull())
                return BE_SQLITE_OK;

            if (!hasChordTolerance && !queryPrepared->EnsureAllDecoded(isInt, err))
                {
                bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                GetTable().SetError(err.c_str());
                return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                }

            DRange3d const queryBox = qv.m_bbox;
            auto boxLowerBound = [&](DRange3dCR r) -> double
                {
                return m_is2d ? BoxDistance2d(queryBox, r) : BoxDistance3d(queryBox, r);
                };

            size_t inspected = 0;
            bvector<DeferredCandidate> softDeferredCandidates;
            bvector<DeferredCandidate> deferredCandidates;
            static constexpr size_t kMaxSoftDeferredCandidates = 64u;

            auto flushSoftDeferred = [&](bool allowHardDefer) -> bool
                {
                if (softDeferredCandidates.empty())
                    return true;
                bvector<DeferredCandidate> batch;
                batch.swap(softDeferredCandidates);
                std::sort(batch.begin(), batch.end(),
                    [](DeferredCandidate const& a, DeferredCandidate const& b)
                        {
                        if (a.m_lowerBound != b.m_lowerBound)
                            return a.m_lowerBound < b.m_lowerBound;
                        return a.m_elementId < b.m_elementId;
                        });
                for (DeferredCandidate const& def : batch)
                    {
                    if (isInt())
                        {
                        err = "Geometry query interrupted.";
                        return false;
                        }
                    if (m_results.size() == k && def.m_lowerBound > Tolerance::NearestCutoff(m_results.front().m_distance))
                        continue;
                    bool deferred = false;
                    bool unusedSoft = false;
                    bool hadCutoff = false;
                    double usedCutoff = -1.0;
                    err.clear();
                    if (!EvaluateCandidate(*queryPrepared, queryGeneralSet.get(), chordTolerance, preFilter,
                            DgnElementId(def.m_elementId), def.m_modelId, k,
                            allowHardDefer, false, deferred, unusedSoft, hadCutoff, usedCutoff, isInt, err))
                        return false;
                    if (deferred)
                        {
                        deferredCandidates.push_back(DeferredCandidate{def.m_elementId, def.m_modelId, def.m_lowerBound, hadCutoff, usedCutoff, err});
                        err.clear();
                        }
                    }
                return true;
                };

            auto evalAndMaybeDefer = [&](DgnElementId candId, uint64_t candModelId, double lowerBound) -> bool
                {
                bool deferred = false;
                bool softDeferred = false;
                bool hadCutoff = false;
                double usedCutoff = -1.0;
                bool const canSoftDefer = queryGeneralSet != nullptr
                    && m_results.size() < k
                    && softDeferredCandidates.size() < kMaxSoftDeferredCandidates;
                if (!EvaluateCandidate(*queryPrepared, queryGeneralSet.get(), chordTolerance, preFilter, candId, candModelId, k,
                        queryGeneralSet != nullptr, canSoftDefer, deferred, softDeferred, hadCutoff, usedCutoff, isInt, err))
                    return false;
                if (softDeferred)
                    {
                    softDeferredCandidates.push_back(DeferredCandidate{candId.GetValue(), candModelId, lowerBound, false, -1.0, Utf8String()});
                    err.clear();
                    return true;
                    }
                if (deferred)
                    {
                    deferredCandidates.push_back(DeferredCandidate{candId.GetValue(), candModelId, lowerBound, hadCutoff, usedCutoff, err});
                    err.clear();
                    return true;
                    }
                if (m_results.size() == k && !softDeferredCandidates.empty())
                    return flushSoftDeferred(true);
                return true;
                };

            if (qv.m_frame.m_kind == FrameKind::Spatial3d)
                {
                bool handledByCategoryIndex = false;
                if (preFilter.m_categoryId.has_value())
                    {
                    bvector<CategorySpatialElement> const* catElems = nullptr;
                    if (!m_reader.GetBufferedCategoryIndex(*preFilter.m_categoryId, catElems, isInt, err))
                        {
                        bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                        GetTable().SetError(err.c_str());
                        return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                        }
                    if (catElems != nullptr)
                        {
                        handledByCategoryIndex = true;
                        struct CatCandidate
                            {
                            double   m_lb = 0.0;
                            uint64_t m_elementId = 0;
                            uint64_t m_modelId = 0;
                            };
                        bvector<CatCandidate> cands;
                        cands.reserve(catElems->size());
                        for (CategorySpatialElement const& elem : *catElems)
                            {
                            if (!preFilter.MatchesModel(elem.m_modelId)
                                || !preFilter.MatchesElement(elem.m_elementId)
                                || !preFilter.MatchesClass(elem.m_classId))
                                continue;
                            double const lb = (elem.m_hasRange && !elem.m_range.IsNull()) ? boxLowerBound(elem.m_range) : 0.0;
                            cands.push_back(CatCandidate{lb, elem.m_elementId, elem.m_modelId});
                            }
                        std::sort(cands.begin(), cands.end(), [](CatCandidate const& a, CatCandidate const& b)
                            {
                            return a.m_lb < b.m_lb;
                            });
                        for (CatCandidate const& c : cands)
                            {
                            if (isInt())
                                {
                                GetTable().SetError("Geometry query interrupted.");
                                return BE_SQLITE_INTERRUPT;
                                }
                            if (m_results.size() == k && c.m_lb > Tolerance::NearestCutoff(m_results.front().m_distance))
                                break;
                            if (++inspected > kMaxCandidateRows)
                                {
                                Utf8PrintfString msg("%s exceeded candidate inspection limit.", FnName());
                                GetTable().SetError(msg.c_str());
                                return BE_SQLITE_ERROR;
                                }
                            if (!evalAndMaybeDefer(DgnElementId(c.m_elementId), c.m_modelId, c.m_lb))
                                {
                                bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                                GetTable().SetError(err.c_str());
                                return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                                }
                            }
                        }
                    }

                if (!handledByCategoryIndex)
                    {
                    bvector<NonIndexedSpatialElement> const* nonIndexed = nullptr;
                    bool const gotNonIndexed = preFilter.m_modelId
                        ? m_reader.GetNonIndexedSpatialElementsForModel(DgnModelId(*preFilter.m_modelId), nonIndexed, isInt, err)
                        : m_reader.GetNonIndexedSpatialElements(nonIndexed, isInt, err);
                    if (!gotNonIndexed)
                        {
                        bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                        GetTable().SetError(err.c_str());
                        return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                        }
                    if (nonIndexed != nullptr)
                        {
                        for (NonIndexedSpatialElement const& elem : *nonIndexed)
                            {
                            if (isInt())
                                {
                                GetTable().SetError("Geometry query interrupted.");
                                return BE_SQLITE_INTERRUPT;
                                }
                            if (!preFilter.MatchesElement(elem.m_elementId.GetValue())
                                || !preFilter.MatchesClass(elem.m_classId)
                                || !preFilter.MatchesCategory(elem.m_categoryId))
                                continue;
                            if (++inspected > kMaxCandidateRows)
                                {
                                Utf8PrintfString msg("%s exceeded candidate inspection limit.", FnName());
                                GetTable().SetError(msg.c_str());
                                return BE_SQLITE_ERROR;
                                }
                            double lb = 0.0;
                            if (elem.m_hasRange && !elem.m_range.IsNull())
                                {
                                lb = boxLowerBound(elem.m_range);
                                if (m_results.size() == k && lb > Tolerance::NearestCutoff(m_results.front().m_distance))
                                    continue;
                                }
                            if (!evalAndMaybeDefer(elem.m_elementId, elem.m_modelId.GetValue(), lb))
                                {
                                bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                                GetTable().SetError(err.c_str());
                                return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                                }
                            }
                        }

                    DbResult step = m_indexScan.Start(m_reader, queryBox, preFilter.m_modelId, preFilter.m_categoryId.has_value());
                    if (step != BE_SQLITE_OK)
                        {
                        GetTable().SetError("Failed to start score-ordered R-tree nearest query.");
                        return step;
                        }
                    SpatialIndexScan::Hit hit;
                    size_t scannedRows = 0;
                    while ((step = m_indexScan.Next(hit)) == BE_SQLITE_ROW)
                        {
                        if ((++scannedRows & 0xffu) == 0 && isInt())
                            {
                            step = BE_SQLITE_INTERRUPT;
                            break;
                            }
                        if (m_results.size() == k && hit.m_lowerBound > Tolerance::NearestCutoff(m_results.front().m_distance))
                            break;
                        if (!preFilter.MatchesModel(hit.m_modelId)
                            || !preFilter.MatchesElement(hit.m_elementId)
                            || !preFilter.MatchesClass(hit.m_classId)
                            || (preFilter.m_categoryId.has_value() && !preFilter.MatchesCategory(hit.m_categoryId)))
                            continue;
                        if (++inspected > kMaxCandidateRows)
                            {
                            err.Sprintf("%s exceeded candidate inspection limit.", FnName());
                            step = BE_SQLITE_ERROR;
                            break;
                            }
                        if (!evalAndMaybeDefer(DgnElementId(hit.m_elementId), hit.m_modelId, hit.m_lowerBound))
                            {
                            step = BE_SQLITE_ERROR;
                            break;
                            }
                        }
                    m_indexScan.Reset();
                    if (step != BE_SQLITE_DONE && step != BE_SQLITE_ROW)
                        {
                        bool const interrupted = step == BE_SQLITE_INTERRUPT || db.IsInterrupted() || err.ContainsI("interrupted");
                        GetTable().SetError(!err.empty() ? err.c_str() : interrupted ? "Geometry query interrupted." : "Error stepping R-tree nearest query.");
                        return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                        }
                    }
                }
            else if (qv.m_frame.m_kind == FrameKind::ModelLocal3d)
                {
                if (!preFilter.MatchesModel(qv.m_frame.m_modelId))
                    return BE_SQLITE_OK;

                DbResult step = m_reader.StartModelLocal3dScan(m_modelLocal3dStmt, qv.m_frame.m_modelId);
                if (step != BE_SQLITE_OK)
                    {
                    GetTable().SetError("Failed to start model-local 3D nearest query.");
                    return step;
                    }

                while ((step = m_modelLocal3dStmt.Step()) == BE_SQLITE_ROW)
                    {
                    if (isInt())
                        {
                        m_modelLocal3dStmt.Reset();
                        m_modelLocal3dStmt.ClearBindings();
                        GetTable().SetError("Geometry query interrupted.");
                        return BE_SQLITE_INTERRUPT;
                        }

                    uint64_t const candId = m_modelLocal3dStmt.GetValueUInt64(0);
                    uint64_t const candModelId = m_modelLocal3dStmt.GetValueUInt64(1);
                    uint64_t const candClassId = m_modelLocal3dStmt.GetValueUInt64(14);
                    uint64_t const candCatId = m_modelLocal3dStmt.IsColumnNull(15) ? 0ULL : m_modelLocal3dStmt.GetValueUInt64(15);
                    if (!preFilter.MatchesElement(candId)
                        || !preFilter.MatchesClass(candClassId)
                        || !preFilter.MatchesCategory(candCatId))
                        continue;

                    if (++inspected > kMaxCandidateRows)
                        {
                        m_modelLocal3dStmt.Reset();
                        m_modelLocal3dStmt.ClearBindings();
                        Utf8PrintfString msg("%s exceeded candidate inspection limit.", FnName());
                        GetTable().SetError(msg.c_str());
                        return BE_SQLITE_ERROR;
                        }

                    DRange3d const elemRange = GeometryStreamCursorReader::ReadPlacementRange3d(m_modelLocal3dStmt);
                    double const lb = elemRange.IsNull() ? 0.0 : boxLowerBound(elemRange);
                    if (m_results.size() == k && lb > Tolerance::NearestCutoff(m_results.front().m_distance))
                        continue;

                    if (!evalAndMaybeDefer(DgnElementId(candId), candModelId, lb))
                        {
                        m_modelLocal3dStmt.Reset();
                        m_modelLocal3dStmt.ClearBindings();
                        bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                        GetTable().SetError(err.c_str());
                        return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                        }
                    }

                m_modelLocal3dStmt.Reset();
                m_modelLocal3dStmt.ClearBindings();
                if (step != BE_SQLITE_DONE)
                    {
                    bool const interrupted = (step == BE_SQLITE_INTERRUPT) || db.IsInterrupted();
                    GetTable().SetError(interrupted ? "Geometry query interrupted." : "Error scanning model-local 3D nearest candidates.");
                    return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                    }
                }
            else if (qv.m_frame.m_kind == FrameKind::ModelLocal2d && m_is2d)
                {
                if (!preFilter.MatchesModel(qv.m_frame.m_modelId))
                    return BE_SQLITE_OK;

                DbResult step = m_reader.StartModelLocal2dScan(m_modelLocal2dStmt, qv.m_frame.m_modelId);
                if (step != BE_SQLITE_OK)
                    {
                    GetTable().SetError("Failed to start model-local 2D nearest query.");
                    return step;
                    }

                while ((step = m_modelLocal2dStmt.Step()) == BE_SQLITE_ROW)
                    {
                    if (isInt())
                        {
                        m_modelLocal2dStmt.Reset();
                        m_modelLocal2dStmt.ClearBindings();
                        GetTable().SetError("Geometry query interrupted.");
                        return BE_SQLITE_INTERRUPT;
                        }

                    uint64_t const candId = m_modelLocal2dStmt.GetValueUInt64(0);
                    uint64_t const candModelId = m_modelLocal2dStmt.GetValueUInt64(1);
                    uint64_t const candClassId = m_modelLocal2dStmt.GetValueUInt64(9);
                    uint64_t const candCatId = m_modelLocal2dStmt.IsColumnNull(10) ? 0ULL : m_modelLocal2dStmt.GetValueUInt64(10);
                    if (!preFilter.MatchesElement(candId)
                        || !preFilter.MatchesClass(candClassId)
                        || !preFilter.MatchesCategory(candCatId))
                        continue;

                    if (++inspected > kMaxCandidateRows)
                        {
                        m_modelLocal2dStmt.Reset();
                        m_modelLocal2dStmt.ClearBindings();
                        GetTable().SetError("GeomVLib.Nearest2d() exceeded candidate inspection limit.");
                        return BE_SQLITE_ERROR;
                        }

                    DRange3d const elemRange = GeometryStreamCursorReader::ReadPlacementRange2d(m_modelLocal2dStmt);
                    double const lb = elemRange.IsNull() ? 0.0 : BoxDistance2d(queryBox, elemRange);
                    if (m_results.size() == k && lb > Tolerance::NearestCutoff(m_results.front().m_distance))
                        continue;

                    if (!evalAndMaybeDefer(DgnElementId(candId), candModelId, lb))
                        {
                        m_modelLocal2dStmt.Reset();
                        m_modelLocal2dStmt.ClearBindings();
                        bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                        GetTable().SetError(err.c_str());
                        return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                        }
                    }

                m_modelLocal2dStmt.Reset();
                m_modelLocal2dStmt.ClearBindings();
                if (step != BE_SQLITE_DONE)
                    {
                    bool const interrupted = (step == BE_SQLITE_INTERRUPT) || db.IsInterrupted();
                    GetTable().SetError(interrupted ? "Geometry query interrupted." : "Error scanning model-local 2D nearest candidates.");
                    return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                    }
                }

            // Flush any remaining soft-deferred large streams (e.g. if fewer than k small elements existed).
            if (!softDeferredCandidates.empty())
                {
                if (!flushSoftDeferred(true))
                    {
                    bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                    GetTable().SetError(err.c_str());
                    return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                    }
                }

            // Evaluate deferred high-entry/high-part candidates using the tightest top-k cutoff.
            if (!deferredCandidates.empty())
                {
                std::sort(deferredCandidates.begin(), deferredCandidates.end(),
                    [](DeferredCandidate const& a, DeferredCandidate const& b)
                        {
                        if (a.m_lowerBound != b.m_lowerBound)
                            return a.m_lowerBound < b.m_lowerBound;
                        return a.m_elementId < b.m_elementId;
                        });

                for (DeferredCandidate const& def : deferredCandidates)
                    {
                    if (isInt())
                        {
                        GetTable().SetError("Geometry query interrupted.");
                        return BE_SQLITE_INTERRUPT;
                        }
                    bool const hasNowCutoff = (m_results.size() == k);
                    double const nowCutoff = hasNowCutoff ? Tolerance::NearestCutoff(m_results.front().m_distance) : -1.0;
                    if (hasNowCutoff && def.m_lowerBound > nowCutoff)
                        continue;
                    if (!hasNowCutoff || (def.m_hadFailedCutoff && nowCutoff >= def.m_failedCutoff))
                        {
                        GetTable().SetError(def.m_budgetError.c_str());
                        return BE_SQLITE_ERROR;
                        }

                    bool unusedDeferred = false;
                    bool unusedSoft = false;
                    bool unusedHadCutoff = false;
                    double unusedUsedCutoff = -1.0;
                    err.clear();
                    if (!EvaluateCandidate(*queryPrepared, queryGeneralSet.get(), chordTolerance, preFilter,
                            DgnElementId(def.m_elementId), def.m_modelId, k, false, false,
                            unusedDeferred, unusedSoft, unusedHadCutoff, unusedUsedCutoff, isInt, err))
                        {
                        bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                        GetTable().SetError(err.c_str());
                        return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                        }
                    }
                }

            std::sort_heap(m_results.begin(), m_results.end());
            return BE_SQLITE_OK;
            }

        DbResult GetColumn(int i, Context& ctx) final
            {
            NearestResult const& r = m_results[m_index];
            switch (static_cast<Columns>(i))
                {
                case Columns::ElementId:             ctx.SetResultInt64(static_cast<int64_t>(r.m_elementId)); return BE_SQLITE_OK;
                case Columns::ModelId:               ctx.SetResultInt64(static_cast<int64_t>(r.m_modelId)); return BE_SQLITE_OK;
                case Columns::Distance:              ctx.SetResultDouble(r.m_distance); return BE_SQLITE_OK;
                case Columns::InputQuery:            m_inputQuery.Emit(ctx); return BE_SQLITE_OK;
                case Columns::InputK:                m_inputK.Emit(ctx); return BE_SQLITE_OK;
                case Columns::InputExcludeElementId: m_inputExcludeId.Emit(ctx); return BE_SQLITE_OK;
                case Columns::InputModelId:          m_inputModelId.Emit(ctx); return BE_SQLITE_OK;
                case Columns::InputChordTolerance:   m_inputChordTolerance.Emit(ctx); return BE_SQLITE_OK;
                case Columns::InputCategoryId:       m_inputCategoryId.Emit(ctx); return BE_SQLITE_OK;
                case Columns::InputClassFilter:      m_inputClassFilter.Emit(ctx); return BE_SQLITE_OK;
                }
            ctx.SetResultNull();
            return BE_SQLITE_OK;
            }
    };

    NearestTableBase(GeometryQueryModuleBase& module, bool is2d)
        : ECDbVirtualTable(module), m_is2d(is2d)
        {}

    DbResult Open(DbCursor*& cur) override
        {
        cur = new Cursor(*this);
        return BE_SQLITE_OK;
        }

    DbResult BestIndex(IndexInfo& indexInfo) final
        {
        int argSlots[7] = { -1, -1, -1, -1, -1, -1, -1 };
        int const firstHidden = static_cast<int>(Cursor::Columns::InputQuery);

        for (int i = 0; i < indexInfo.GetConstraintCount(); ++i)
            {
            auto pConstraint = indexInfo.GetConstraint(i);
            if (pConstraint->GetOp() != IndexInfo::Operator::EQ)
                continue;
            int const col = pConstraint->GetColumn();
            if (col < firstHidden || col >= firstHidden + 7)
                continue;
            if (!pConstraint->IsUsable())
                return BE_SQLITE_CONSTRAINT;
            int const slot = col - firstHidden;
            if (argSlots[slot] < 0)
                argSlots[slot] = i;
            }

        if (argSlots[0] < 0 || argSlots[1] < 0)
            return BE_SQLITE_CONSTRAINT;

        int idxNum = 0;
        int nArg = 0;
        for (int slot = 0; slot < 7; ++slot)
            {
            if (argSlots[slot] >= 0)
                {
                idxNum |= (1 << slot);
                indexInfo.GetConstraintUsage(argSlots[slot])->SetArgvIndex(++nArg);
                indexInfo.GetConstraintUsage(argSlots[slot])->SetOmit(true);
                }
            }

        int const orderCount = indexInfo.GetIndexOrderByCount();
        if (orderCount == 1)
            {
            auto ob0 = indexInfo.GetOrderBy(0);
            if (!ob0->GetDesc() && ob0->GetColumn() == static_cast<int>(Cursor::Columns::Distance))
                indexInfo.SetOrderByConsumed(true);
            }
        else if (orderCount == 2)
            {
            auto ob0 = indexInfo.GetOrderBy(0);
            auto ob1 = indexInfo.GetOrderBy(1);
            if (!ob0->GetDesc() && ob0->GetColumn() == static_cast<int>(Cursor::Columns::Distance)
                && !ob1->GetDesc() && ob1->GetColumn() == static_cast<int>(Cursor::Columns::ElementId))
                indexInfo.SetOrderByConsumed(true);
            }

        indexInfo.SetIdxNum(idxNum);
        indexInfo.SetEstimatedCost(50.0);
        indexInfo.SetEstimatedRows(10);
        return BE_SQLITE_OK;
        }
};

struct Nearest3dModule final : GeometryQueryModuleBase
{
    static constexpr Utf8CP NAME = "Nearest3d";

    explicit Nearest3dModule(BeSQLite::EC::ECDbR db)
        : GeometryQueryModuleBase(
            db,
            NAME,
            "CREATE TABLE x(ElementId, ModelId, Distance, InputQuery HIDDEN, InputK HIDDEN, InputExcludeElementId HIDDEN, InputModelId HIDDEN, InputChordTolerance HIDDEN, InputCategoryId HIDDEN, InputClassFilter HIDDEN)",
            R"xml(<?xml version="1.0" encoding="utf-8" ?>
            <ECSchema schemaName="GeomVLib" alias="GeomVLib" version="1.0.0" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
                <ECSchemaReference name="ECDbVirtual" version="01.00.00" alias="ecdbvir" />
                <ECCustomAttributes>
                    <VirtualSchema xmlns="ECDbVirtual.01.00.00"/>
                </ECCustomAttributes>
                <ECEntityClass typeName="Nearest3d" modifier="Abstract">
                    <ECCustomAttributes>
                        <VirtualType xmlns="ECDbVirtual.01.00.00"/>
                    </ECCustomAttributes>
                    <ECProperty propertyName="ElementId" typeName="long" extendedTypeName="Id"/>
                    <ECProperty propertyName="ModelId" typeName="long" extendedTypeName="Id"/>
                    <ECProperty propertyName="Distance" typeName="double"/>
                </ECEntityClass>
            </ECSchema>)xml")
        {}

    DbResult Connect(DbVirtualTable*& out, Config& conf, int argc, const char* const* argv) final
        {
        out = new NearestTableBase(*this, false);
        conf.SetTag(Config::Tags::Innocuous);
        return BE_SQLITE_OK;
        }
};

struct Nearest2dModule final : GeometryQueryModuleBase
{
    static constexpr Utf8CP NAME = "Nearest2d";

    explicit Nearest2dModule(BeSQLite::EC::ECDbR db)
        : GeometryQueryModuleBase(
            db,
            NAME,
            "CREATE TABLE x(ElementId, ModelId, Distance, InputQuery HIDDEN, InputK HIDDEN, InputExcludeElementId HIDDEN, InputModelId HIDDEN, InputChordTolerance HIDDEN, InputCategoryId HIDDEN, InputClassFilter HIDDEN)",
            R"xml(<?xml version="1.0" encoding="utf-8" ?>
            <ECSchema schemaName="GeomVLib" alias="GeomVLib" version="1.0.0" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
                <ECSchemaReference name="ECDbVirtual" version="01.00.00" alias="ecdbvir" />
                <ECCustomAttributes>
                    <VirtualSchema xmlns="ECDbVirtual.01.00.00"/>
                </ECCustomAttributes>
                <ECEntityClass typeName="Nearest2d" modifier="Abstract">
                    <ECCustomAttributes>
                        <VirtualType xmlns="ECDbVirtual.01.00.00"/>
                    </ECCustomAttributes>
                    <ECProperty propertyName="ElementId" typeName="long" extendedTypeName="Id"/>
                    <ECProperty propertyName="ModelId" typeName="long" extendedTypeName="Id"/>
                    <ECProperty propertyName="Distance" typeName="double"/>
                </ECEntityClass>
            </ECSchema>)xml")
        {}

    DbResult Connect(DbVirtualTable*& out, Config& conf, int argc, const char* const* argv) final
        {
        out = new NearestTableBase(*this, true);
        conf.SetTag(Config::Tags::Innocuous);
        return BE_SQLITE_OK;
        }
};

//=======================================================================================
// 7. GeomVLib.RayHits(raySegment, chordTolerance [, maxHits [, excludeElementId [, modelId [, categoryId [, classFilter]]]]])
//=======================================================================================
struct RayHitsModule final : GeometryQueryModuleBase
{
    static constexpr Utf8CP NAME = "RayHits";

    struct Table final : ECDbVirtualTable
    {
        struct RayHitResult
        {
            double   m_distance  = 0.0;
            double   m_fraction  = 0.0;
            uint64_t m_elementId = 0;
            uint64_t m_modelId   = 0;
            DPoint3d m_hitPoint  = DPoint3d::FromZero();

            bool operator<(RayHitResult const& rhs) const
                {
                if (m_distance != rhs.m_distance)
                    return m_distance < rhs.m_distance;
                return m_elementId < rhs.m_elementId;
                }
        };

        struct Cursor final : ECDbCursor
        {
            enum class Columns
            {
                ElementId             = 0,
                ModelId               = 1,
                Distance              = 2,
                Fraction              = 3,
                HitPoint              = 4,
                InputRay              = 5,  // HIDDEN
                InputChordTolerance   = 6,  // HIDDEN
                InputMaxHits          = 7,  // HIDDEN
                InputExcludeElementId = 8,  // HIDDEN
                InputModelId          = 9,  // HIDDEN
                InputCategoryId       = 10, // HIDDEN
                InputClassFilter      = 11, // HIDDEN
            };

            GeometryStreamCursorReader m_reader;
            BeSQLite::Statement        m_rtreeStmt;
            BeSQLite::Statement        m_modelLocal3dStmt;
            GeometryFrame              m_rayFrame;
            bvector<RayHitResult>      m_results;
            size_t                     m_index = 0;
            bvector<Byte>              m_hitPointBuf;

            EchoedArg                  m_inputArgs[7];

            explicit Cursor(Table& vt)
                : ECDbCursor(vt),
                  m_reader(
                      static_cast<RayHitsModule&>(vt.GetModule()).GetECDb(),
                      static_cast<RayHitsModule&>(vt.GetModule()).m_sharedNonIndexedCache)
                {}

            bool Eof() final {return m_index >= m_results.size();}

            DbResult Close() final
                {
                m_rtreeStmt.Finalize();
                m_modelLocal3dStmt.Finalize();
                m_reader.Reset();
                m_results.clear();
                m_index = 0;
                return BE_SQLITE_OK;
                }

            DbResult Next() final
                {
                if (m_index < m_results.size())
                    ++m_index;
                return BE_SQLITE_OK;
                }

            DbResult GetRowId(int64_t& rowId) final
                {
                rowId = static_cast<int64_t>(m_results[m_index].m_elementId);
                return BE_SQLITE_OK;
                }

            static void InsertHit(bvector<RayHitResult>& results, bool hasMaxHits, size_t maxHits, RayHitResult const& hit)
                {
                if (!hasMaxHits)
                    {
                    results.push_back(hit);
                    return;
                    }
                if (results.size() == maxHits)
                    {
                    if (!(hit < results.front()))
                        return;
                    std::pop_heap(results.begin(), results.end());
                    results.back() = hit;
                    }
                else
                    results.push_back(hit);
                std::push_heap(results.begin(), results.end());
                }

            bool EvaluateCandidate(
                DPoint3dCR origin,
                DPoint3dCR target,
                double rayLength,
                double chordTolerance,
                ElementPreFilter const& preFilter,
                DgnElementId candElemId,
                uint64_t candModelId,
                bool hasMaxHits,
                size_t maxHits,
                InterruptCheck const& isInt,
                Utf8StringR err)
                {
                ElementGeometryMeta meta;
                if (!m_reader.ReadElementMetadata(candElemId, meta, err))
                    return err.empty();
                if (!preFilter.MatchesClass(meta.m_classId.GetValue())
                    || !preFilter.MatchesCategory(meta.m_categoryId.GetValue()))
                    return true;
                if (!meta.m_hasGeometryStream)
                    return true;

                double const activeMaxDist = (hasMaxHits && m_results.size() == maxHits)
                    ? Tolerance::NearestCutoff(m_results.front().m_distance)
                    : rayLength;

                double const activeFrac = (rayLength > Tolerance::Distance)
                    ? std::clamp(activeMaxDist / rayLength, 0.0, 1.0)
                    : 1.0;
                DPoint3d const activeTarget = DPoint3d::FromInterpolate(origin, activeFrac, target);
                bvector<DPoint3d> const rayPts = { origin, activeTarget };
                DRange3d const rayBox = DRange3d::From(origin, activeTarget);
                double const raySlack = std::max(1e-4, chordTolerance * 2.0);
                SpatialRangeFilter const rangeFilter{rayBox, raySlack, false, &rayPts};

                GeometryQueryValue candVal;
                if (!m_reader.ReadElementGeometryValue(meta, candVal, isInt, err, &rangeFilter, nullptr, true))
                    return false;
                if (candVal.m_isEmpty)
                    return true;

                auto candPrepared = PreparedGeometry::CreateFromValue(std::move(candVal));
                General3dGeometrySetPtr candSet;
                bool candHasMath = false;
                if (!PrepareGeneral3dGeometry(*candPrepared, chordTolerance, candSet, candHasMath, isInt, err, &m_reader, candElemId))
                    return false;
                if (!candHasMath || candSet == nullptr)
                    return true;

                std::optional<double> hitDist;
                if (!ComputeRayHitGeneral3d(origin, target, rayLength, *candSet, activeMaxDist, hitDist, isInt, err))
                    return false;
                if (hitDist.has_value())
                    {
                    double const frac = std::clamp(*hitDist / rayLength, 0.0, 1.0);
                    DPoint3d const pt = DPoint3d::FromInterpolate(origin, frac, target);
                    InsertHit(m_results, hasMaxHits, maxHits, RayHitResult{*hitDist, frac, candElemId.GetValue(), candModelId, pt});
                    }
                return true;
                }

            DbResult Filter(int idxNum, const char* idxStr, int argc, DbValue* argv) final
                {
                m_results.clear();
                m_index = 0;
                for (EchoedArg& a : m_inputArgs)
                    a.Clear();

                BeSQLite::EC::ECDbR db = m_reader.GetDb();
                if (db.IsInterrupted())
                    {
                    GetTable().SetError("Geometry query interrupted.");
                    return BE_SQLITE_INTERRUPT;
                    }

                if ((idxNum & 3) != 3 || argc < 2)
                    {
                    GetTable().SetError("GeomVLib.RayHits() requires (raySegment, chordTolerance [, maxHits [, excludeElementId [, modelId [, categoryId [, classFilter]]]]]).");
                    return BE_SQLITE_ERROR;
                    }

                int argIdx = 0;
                m_inputArgs[0].Assign(argv[argIdx]);
                DbValue const& rayArg = argv[argIdx++];
                m_inputArgs[1].Assign(argv[argIdx]);
                DbValue const& tolArg = argv[argIdx++];

                bool hasMaxHits = false;
                size_t maxHits = kMaxCandidateRows;
                if ((idxNum & 4) != 0 && argIdx < argc)
                    {
                    m_inputArgs[2].Assign(argv[argIdx]);
                    if (!argv[argIdx].IsNull())
                        {
                        if (argv[argIdx].GetValueType() != DbValueType::IntegerVal)
                            {
                            GetTable().SetError("GeomVLib.RayHits(): maxHits must be a non-negative integer or NULL.");
                            return BE_SQLITE_ERROR;
                            }
                        int64_t const mh = argv[argIdx].GetValueInt64();
                        if (mh < 0 || static_cast<size_t>(mh) > kMaxCandidateRows)
                            {
                            GetTable().SetError("GeomVLib.RayHits(): maxHits must be non-negative and within limits.");
                            return BE_SQLITE_ERROR;
                            }
                        hasMaxHits = true;
                        maxHits = static_cast<size_t>(mh);
                        }
                    ++argIdx;
                    }

                Utf8String err;
                ElementPreFilter preFilter;

                if ((idxNum & 8) != 0 && argIdx < argc)
                    {
                    m_inputArgs[3].Assign(argv[argIdx]);
                    if (!ParseOptionalIdArg(argv[argIdx], preFilter.m_excludeElementId, "GeomVLib.RayHits()", "excludeElementId", err))
                        {
                        GetTable().SetError(err.c_str());
                        return BE_SQLITE_ERROR;
                        }
                    ++argIdx;
                    }
                if ((idxNum & 16) != 0 && argIdx < argc)
                    {
                    m_inputArgs[4].Assign(argv[argIdx]);
                    if (!ParseOptionalIdArg(argv[argIdx], preFilter.m_modelId, "GeomVLib.RayHits()", "modelId", err))
                        {
                        GetTable().SetError(err.c_str());
                        return BE_SQLITE_ERROR;
                        }
                    ++argIdx;
                    }
                if ((idxNum & 32) != 0 && argIdx < argc)
                    {
                    m_inputArgs[5].Assign(argv[argIdx]);
                    if (!ParseOptionalIdArg(argv[argIdx], preFilter.m_categoryId, "GeomVLib.RayHits()", "categoryId", err))
                        {
                        GetTable().SetError(err.c_str());
                        return BE_SQLITE_ERROR;
                        }
                    ++argIdx;
                    }
                if ((idxNum & 64) != 0 && argIdx < argc)
                    {
                    m_inputArgs[6].Assign(argv[argIdx]);
                    if (!m_reader.ResolveClassFilter(argv[argIdx], preFilter.m_hasClassFilter, preFilter.m_allowedClassIds, err))
                        {
                        bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                        GetTable().SetError(err.c_str());
                        return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                        }
                    ++argIdx;
                    }

                if (rayArg.IsNull() || tolArg.IsNull())
                    return BE_SQLITE_OK;

                if (rayArg.GetValueType() != DbValueType::BlobVal)
                    {
                    GetTable().SetError("GeomVLib.RayHits(): raySegment must be a Geometry binary value.");
                    return BE_SQLITE_ERROR;
                    }

                double chordTolerance = 0.0;
                if (!TryReadNumericDouble(tolArg, chordTolerance, "chordTolerance", err) || chordTolerance <= 0.0)
                    {
                    GetTable().SetError("GeomVLib.RayHits(): chordTolerance must be a finite positive number.");
                    return BE_SQLITE_ERROR;
                    }

                auto rayPrepared = PreparedGeometry::CreateFromBlob(rayArg.GetValueBlob(), rayArg.GetValueBytes(), err);
                if (rayPrepared == nullptr)
                    {
                    GetTable().SetError(err.c_str());
                    return BE_SQLITE_ERROR;
                    }

                auto isInt = MakeDbInterruptCheck(db);
                DPoint3d origin, target;
                double rayLength = 0.0;
                if (!ExtractRaySegment3d(*rayPrepared, origin, target, rayLength, isInt, err))
                    {
                    bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                    GetTable().SetError(err.c_str());
                    return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                    }

                m_rayFrame = rayPrepared->m_value.m_frame;
                if (!m_reader.ValidateModelLocal3d(m_rayFrame, err))
                    {
                    GetTable().SetError(err.c_str());
                    return db.IsInterrupted() || err.ContainsI("interrupted") ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                    }

                if (hasMaxHits && maxHits == 0)
                    return BE_SQLITE_OK;

                size_t inspected = 0;

                if (m_rayFrame.m_kind == FrameKind::Spatial3d)
                    {
                    bvector<NonIndexedSpatialElement> const* nonIndexed = nullptr;
                    bool const gotNonIndexed = preFilter.m_modelId
                        ? m_reader.GetNonIndexedSpatialElementsForModel(DgnModelId(*preFilter.m_modelId), nonIndexed, isInt, err)
                        : m_reader.GetNonIndexedSpatialElements(nonIndexed, isInt, err);
                    if (!gotNonIndexed)
                        {
                        bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                        GetTable().SetError(err.c_str());
                        return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                        }
                    if (nonIndexed != nullptr)
                        {
                        for (NonIndexedSpatialElement const& elem : *nonIndexed)
                            {
                            if (isInt())
                                {
                                GetTable().SetError("Geometry query interrupted.");
                                return BE_SQLITE_INTERRUPT;
                                }
                            if (!preFilter.MatchesElement(elem.m_elementId.GetValue())
                                || !preFilter.MatchesClass(elem.m_classId)
                                || !preFilter.MatchesCategory(elem.m_categoryId))
                                continue;
                            if (elem.m_hasRange && !elem.m_range.IsNull())
                                {
                                double tMin = 0.0;
                                double const maxU = (hasMaxHits && m_results.size() == maxHits)
                                    ? std::min(1.0, Tolerance::NearestCutoff(m_results.front().m_distance) / rayLength)
                                    : 1.0;
                                if (!SegmentIntersectsAabb(origin, target, elem.m_range, maxU, tMin))
                                    continue;
                                }
                            if (++inspected > kMaxCandidateRows)
                                {
                                GetTable().SetError("GeomVLib.RayHits() exceeded candidate inspection limit.");
                                return BE_SQLITE_ERROR;
                                }
                            if (!EvaluateCandidate(origin, target, rayLength, chordTolerance, preFilter,
                                    elem.m_elementId, elem.m_modelId.GetValue(), hasMaxHits, maxHits, isInt, err))
                                {
                                bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                                GetTable().SetError(err.c_str());
                                return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                                }
                            }
                        }

                    bool usedBuffered = false;
                    if (preFilter.m_modelId)
                        {
                        bvector<IndexedSpatialElement> const* boxes = nullptr;
                        DbResult const rc = m_reader.GetBufferedModelIndex(*preFilter.m_modelId, boxes);
                        if (rc != BE_SQLITE_OK)
                            {
                            GetTable().SetError("Failed to read buffered model spatial index for ray query.");
                            return rc;
                            }
                        if (boxes != nullptr)
                            {
                            usedBuffered = true;
                            struct RayBoxEntry { double m_tMin; uint64_t m_elemId; uint64_t m_classId; };
                            bvector<RayBoxEntry> ordered;
                            for (auto const& b : *boxes)
                                {
                                if (!preFilter.MatchesElement(b.m_elementId) || !preFilter.MatchesClass(b.m_classId))
                                    continue;
                                double tMin = 0.0;
                                if (SegmentIntersectsAabb(origin, target, b.m_range, 1.0, tMin))
                                    ordered.push_back({tMin, b.m_elementId, b.m_classId});
                                }
                            std::sort(ordered.begin(), ordered.end(), [](RayBoxEntry const& a, RayBoxEntry const& b)
                                {return a.m_tMin < b.m_tMin;});
                            for (RayBoxEntry const& e : ordered)
                                {
                                if (isInt())
                                    {
                                    GetTable().SetError("Geometry query interrupted.");
                                    return BE_SQLITE_INTERRUPT;
                                    }
                                if (hasMaxHits && m_results.size() == maxHits
                                    && e.m_tMin * rayLength > Tolerance::NearestCutoff(m_results.front().m_distance))
                                    break;
                                if (++inspected > kMaxCandidateRows)
                                    {
                                    GetTable().SetError("GeomVLib.RayHits() exceeded candidate inspection limit.");
                                    return BE_SQLITE_ERROR;
                                    }
                                if (!EvaluateCandidate(origin, target, rayLength, chordTolerance, preFilter,
                                        DgnElementId(e.m_elemId), *preFilter.m_modelId, hasMaxHits, maxHits, isInt, err))
                                    {
                                    bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                                    GetTable().SetError(err.c_str());
                                    return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                                    }
                                }
                            }
                        }

                    if (!usedBuffered)
                        {
                        if (!m_rtreeStmt.IsPrepared())
                            {
                            DbResult const rc = m_rtreeStmt.Prepare(db,
                                "SELECT r.ElementId, e.ModelId, r.MinX, r.MaxX, r.MinY, r.MaxY, r.MinZ, r.MaxZ, e.ECClassId"
                                " FROM dgn_SpatialIndex r CROSS JOIN bis_Element e ON e.Id = r.ElementId"
                                " WHERE r.ElementId MATCH iModel_spatial_ray_aabb(?)");
                            if (rc != BE_SQLITE_OK)
                                {
                                GetTable().SetError("Failed to prepare R-tree ray query.");
                                return rc;
                                }
                            }
                        else
                            {
                            m_rtreeStmt.Reset();
                            m_rtreeStmt.ClearBindings();
                            }

                        RayAabbQuery rayQuery{origin, target};
                        DbResult step = m_rtreeStmt.BindBlob(1, &rayQuery, static_cast<int>(sizeof(rayQuery)), BeSQLite::Statement::MakeCopy::Yes);
                        if (step != BE_SQLITE_OK)
                            {
                            GetTable().SetError("Failed to bind R-tree ray query.");
                            return step;
                            }

                        size_t scannedRows = 0;
                        while ((step = m_rtreeStmt.Step()) == BE_SQLITE_ROW)
                            {
                            if ((++scannedRows & 0xffu) == 0 && isInt())
                                {
                                step = BE_SQLITE_INTERRUPT;
                                break;
                                }
                            DRange3d const elemBox = GeometryStreamCursorReader::ReadSpatialIndexRange(m_rtreeStmt);
                            double tMin = 0.0;
                            if (!SegmentIntersectsAabb(origin, target, elemBox, 1.0, tMin))
                                continue;
                            if (hasMaxHits && m_results.size() == maxHits
                                && tMin * rayLength > Tolerance::NearestCutoff(m_results.front().m_distance))
                                break;

                            uint64_t const candId = m_rtreeStmt.GetValueUInt64(0);
                            uint64_t const candModelId = m_rtreeStmt.GetValueUInt64(1);
                            uint64_t const candClassId = m_rtreeStmt.GetValueUInt64(8);
                            if (!preFilter.MatchesModel(candModelId)
                                || !preFilter.MatchesElement(candId)
                                || !preFilter.MatchesClass(candClassId))
                                continue;

                            if (++inspected > kMaxCandidateRows)
                                {
                                err = "GeomVLib.RayHits() exceeded candidate inspection limit.";
                                step = BE_SQLITE_ERROR;
                                break;
                                }
                            if (!EvaluateCandidate(origin, target, rayLength, chordTolerance, preFilter,
                                    DgnElementId(candId), candModelId, hasMaxHits, maxHits, isInt, err))
                                {
                                step = BE_SQLITE_ERROR;
                                break;
                                }
                            }
                        m_rtreeStmt.Reset();
                        m_rtreeStmt.ClearBindings();
                        if (step != BE_SQLITE_DONE && step != BE_SQLITE_ROW)
                            {
                            bool const interrupted = step == BE_SQLITE_INTERRUPT || db.IsInterrupted() || err.ContainsI("interrupted");
                            GetTable().SetError(!err.empty() ? err.c_str() : interrupted ? "Geometry query interrupted." : "Error stepping R-tree ray query.");
                            return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                            }
                        }
                    }
                else if (m_rayFrame.m_kind == FrameKind::ModelLocal3d)
                    {
                    if (!preFilter.MatchesModel(m_rayFrame.m_modelId))
                        return BE_SQLITE_OK;

                    DbResult step = m_reader.StartModelLocal3dScan(m_modelLocal3dStmt, m_rayFrame.m_modelId);
                    if (step != BE_SQLITE_OK)
                        {
                        GetTable().SetError("Failed to start model-local 3D ray query.");
                        return step;
                        }

                    while ((step = m_modelLocal3dStmt.Step()) == BE_SQLITE_ROW)
                        {
                        if (isInt())
                            {
                            m_modelLocal3dStmt.Reset();
                            m_modelLocal3dStmt.ClearBindings();
                            GetTable().SetError("Geometry query interrupted.");
                            return BE_SQLITE_INTERRUPT;
                            }
                        uint64_t const candId = m_modelLocal3dStmt.GetValueUInt64(0);
                        uint64_t const candModelId = m_modelLocal3dStmt.GetValueUInt64(1);
                        uint64_t const candClassId = m_modelLocal3dStmt.GetValueUInt64(14);
                        uint64_t const candCatId = m_modelLocal3dStmt.IsColumnNull(15) ? 0ULL : m_modelLocal3dStmt.GetValueUInt64(15);
                        if (!preFilter.MatchesElement(candId)
                            || !preFilter.MatchesClass(candClassId)
                            || !preFilter.MatchesCategory(candCatId))
                            continue;

                        DRange3d const elemRange = GeometryStreamCursorReader::ReadPlacementRange3d(m_modelLocal3dStmt);
                        if (!elemRange.IsNull())
                            {
                            double tMin = 0.0;
                            double const maxU = (hasMaxHits && m_results.size() == maxHits)
                                ? std::min(1.0, Tolerance::NearestCutoff(m_results.front().m_distance) / rayLength)
                                : 1.0;
                            if (!SegmentIntersectsAabb(origin, target, elemRange, maxU, tMin))
                                continue;
                            }

                        if (++inspected > kMaxCandidateRows)
                            {
                            m_modelLocal3dStmt.Reset();
                            m_modelLocal3dStmt.ClearBindings();
                            GetTable().SetError("GeomVLib.RayHits() exceeded candidate inspection limit.");
                            return BE_SQLITE_ERROR;
                            }
                        if (!EvaluateCandidate(origin, target, rayLength, chordTolerance, preFilter,
                                DgnElementId(candId), candModelId, hasMaxHits, maxHits, isInt, err))
                            {
                            m_modelLocal3dStmt.Reset();
                            m_modelLocal3dStmt.ClearBindings();
                            bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                            GetTable().SetError(err.c_str());
                            return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                            }
                        }

                    m_modelLocal3dStmt.Reset();
                    m_modelLocal3dStmt.ClearBindings();
                    if (step != BE_SQLITE_DONE)
                        {
                        bool const interrupted = (step == BE_SQLITE_INTERRUPT) || db.IsInterrupted();
                        GetTable().SetError(interrupted ? "Geometry query interrupted." : "Error scanning model-local 3D ray candidates.");
                        return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                        }
                    }

                if (hasMaxHits)
                    std::sort_heap(m_results.begin(), m_results.end());
                else
                    std::sort(m_results.begin(), m_results.end());
                return BE_SQLITE_OK;
                }

            DbResult GetColumn(int i, Context& ctx) final
                {
                RayHitResult const& r = m_results[m_index];
                switch (static_cast<Columns>(i))
                    {
                    case Columns::ElementId: ctx.SetResultInt64(static_cast<int64_t>(r.m_elementId)); return BE_SQLITE_OK;
                    case Columns::ModelId:   ctx.SetResultInt64(static_cast<int64_t>(r.m_modelId)); return BE_SQLITE_OK;
                    case Columns::Distance:  ctx.SetResultDouble(r.m_distance); return BE_SQLITE_OK;
                    case Columns::Fraction:  ctx.SetResultDouble(r.m_fraction); return BE_SQLITE_OK;
                    case Columns::HitPoint:
                        {
                        GeometryQueryValue ptVal;
                        Utf8String err;
                        if (!ptVal.SetPoint(m_rayFrame, 3, r.m_hitPoint, err) || !ptVal.Serialize(m_hitPointBuf, err))
                            {
                            ctx.SetResultError(err.c_str());
                            return BE_SQLITE_ERROR;
                            }
                        ctx.SetResultBlob(m_hitPointBuf.data(), static_cast<int>(m_hitPointBuf.size()), CopyData::Yes);
                        return BE_SQLITE_OK;
                        }
                    default:
                        {
                        int const slot = i - static_cast<int>(Columns::InputRay);
                        if (slot >= 0 && slot < 7)
                            m_inputArgs[slot].Emit(ctx);
                        else
                            ctx.SetResultNull();
                        return BE_SQLITE_OK;
                        }
                    }
                }
        };

        explicit Table(RayHitsModule& module) : ECDbVirtualTable(module) {}

        DbResult Open(DbCursor*& cur) override
            {
            cur = new Cursor(*this);
            return BE_SQLITE_OK;
            }

        DbResult BestIndex(IndexInfo& indexInfo) final
            {
            int argSlots[7] = { -1, -1, -1, -1, -1, -1, -1 };
            int const firstHidden = static_cast<int>(Cursor::Columns::InputRay);

            for (int i = 0; i < indexInfo.GetConstraintCount(); ++i)
                {
                auto pConstraint = indexInfo.GetConstraint(i);
                if (pConstraint->GetOp() != IndexInfo::Operator::EQ)
                    continue;
                int const col = pConstraint->GetColumn();
                if (col < firstHidden || col >= firstHidden + 7)
                    continue;
                if (!pConstraint->IsUsable())
                    return BE_SQLITE_CONSTRAINT;
                int const slot = col - firstHidden;
                if (argSlots[slot] < 0)
                    argSlots[slot] = i;
                }

            if (argSlots[0] < 0 || argSlots[1] < 0)
                return BE_SQLITE_CONSTRAINT;

            int idxNum = 0;
            int nArg = 0;
            for (int slot = 0; slot < 7; ++slot)
                {
                if (argSlots[slot] >= 0)
                    {
                    idxNum |= (1 << slot);
                    indexInfo.GetConstraintUsage(argSlots[slot])->SetArgvIndex(++nArg);
                    indexInfo.GetConstraintUsage(argSlots[slot])->SetOmit(true);
                    }
                }

            int const orderCount = indexInfo.GetIndexOrderByCount();
            if (orderCount == 1)
                {
                auto ob0 = indexInfo.GetOrderBy(0);
                if (!ob0->GetDesc() && ob0->GetColumn() == static_cast<int>(Cursor::Columns::Distance))
                    indexInfo.SetOrderByConsumed(true);
                }
            else if (orderCount == 2)
                {
                auto ob0 = indexInfo.GetOrderBy(0);
                auto ob1 = indexInfo.GetOrderBy(1);
                if (!ob0->GetDesc() && ob0->GetColumn() == static_cast<int>(Cursor::Columns::Distance)
                    && !ob1->GetDesc() && ob1->GetColumn() == static_cast<int>(Cursor::Columns::ElementId))
                    indexInfo.SetOrderByConsumed(true);
                }

            indexInfo.SetIdxNum(idxNum);
            indexInfo.SetEstimatedCost(50.0);
            indexInfo.SetEstimatedRows(10);
            return BE_SQLITE_OK;
            }
    };

    explicit RayHitsModule(BeSQLite::EC::ECDbR db)
        : GeometryQueryModuleBase(
            db,
            NAME,
            "CREATE TABLE x(ElementId, ModelId, Distance, Fraction, HitPoint, InputRay HIDDEN, InputChordTolerance HIDDEN, InputMaxHits HIDDEN, InputExcludeElementId HIDDEN, InputModelId HIDDEN, InputCategoryId HIDDEN, InputClassFilter HIDDEN)",
            R"xml(<?xml version="1.0" encoding="utf-8" ?>
            <ECSchema schemaName="GeomVLib" alias="GeomVLib" version="1.0.0" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
                <ECSchemaReference name="ECDbVirtual" version="01.00.00" alias="ecdbvir" />
                <ECCustomAttributes>
                    <VirtualSchema xmlns="ECDbVirtual.01.00.00"/>
                </ECCustomAttributes>
                <ECEntityClass typeName="RayHits" modifier="Abstract">
                    <ECCustomAttributes>
                        <VirtualType xmlns="ECDbVirtual.01.00.00"/>
                    </ECCustomAttributes>
                    <ECProperty propertyName="ElementId" typeName="long" extendedTypeName="Id"/>
                    <ECProperty propertyName="ModelId" typeName="long" extendedTypeName="Id"/>
                    <ECProperty propertyName="Distance" typeName="double"/>
                    <ECProperty propertyName="Fraction" typeName="double"/>
                    <ECProperty propertyName="HitPoint" typeName="binary"/>
                </ECEntityClass>
            </ECSchema>)xml")
        {}

    DbResult Connect(DbVirtualTable*& out, Config& conf, int argc, const char* const* argv) final
        {
        out = new Table(*this);
        conf.SetTag(Config::Tags::Innocuous);
        return BE_SQLITE_OK;
        }
};

//=======================================================================================
// 8. GeomVLib.Corridor(centerlineGeometry, radius, chordTolerance [, excludeElementId [, modelId [, categoryId [, classFilter]]]])
//=======================================================================================
struct CorridorModule final : GeometryQueryModuleBase
{
    static constexpr Utf8CP NAME = "Corridor";

    struct Table final : ECDbVirtualTable
    {
        struct CorridorResult
        {
            double   m_station   = 0.0;
            double   m_distance  = 0.0;
            double   m_fraction  = 0.0;
            uint64_t m_elementId = 0;
            uint64_t m_modelId   = 0;

            bool operator<(CorridorResult const& rhs) const
                {
                if (m_station != rhs.m_station)
                    return m_station < rhs.m_station;
                if (m_distance != rhs.m_distance)
                    return m_distance < rhs.m_distance;
                return m_elementId < rhs.m_elementId;
                }
        };

        struct Cursor final : ECDbCursor
        {
            enum class Columns
            {
                ElementId             = 0,
                ModelId               = 1,
                Distance              = 2,
                Station               = 3,
                Fraction              = 4,
                InputCenterline       = 5,  // HIDDEN
                InputRadius           = 6,  // HIDDEN
                InputChordTolerance   = 7,  // HIDDEN
                InputExcludeElementId = 8,  // HIDDEN
                InputModelId          = 9,  // HIDDEN
                InputCategoryId       = 10, // HIDDEN
                InputClassFilter      = 11, // HIDDEN
            };

            GeometryStreamCursorReader m_reader;
            BeSQLite::Statement        m_rtreeStmt;
            BeSQLite::Statement        m_modelLocal3dStmt;
            bvector<CorridorResult>    m_results;
            size_t                     m_index = 0;

            EchoedArg                  m_inputArgs[7];

            explicit Cursor(Table& vt)
                : ECDbCursor(vt),
                  m_reader(
                      static_cast<CorridorModule&>(vt.GetModule()).GetECDb(),
                      static_cast<CorridorModule&>(vt.GetModule()).m_sharedNonIndexedCache)
                {}

            bool Eof() final {return m_index >= m_results.size();}

            DbResult Close() final
                {
                m_rtreeStmt.Finalize();
                m_modelLocal3dStmt.Finalize();
                m_reader.Reset();
                m_results.clear();
                m_index = 0;
                return BE_SQLITE_OK;
                }

            DbResult Next() final
                {
                if (m_index < m_results.size())
                    ++m_index;
                return BE_SQLITE_OK;
                }

            DbResult GetRowId(int64_t& rowId) final
                {
                rowId = static_cast<int64_t>(m_results[m_index].m_elementId);
                return BE_SQLITE_OK;
                }

            bool EvaluateCandidate(
                bvector<DPoint3d> const& centerline,
                bvector<double> const& cumLen,
                DRange3dCR centerlineBox,
                double totalLen,
                double radius,
                double chordTolerance,
                ElementPreFilter const& preFilter,
                DgnElementId candElemId,
                uint64_t candModelId,
                InterruptCheck const& isInt,
                Utf8StringR err)
                {
                ElementGeometryMeta meta;
                if (!m_reader.ReadElementMetadata(candElemId, meta, err))
                    return err.empty();
                if (!preFilter.MatchesClass(meta.m_classId.GetValue())
                    || !preFilter.MatchesCategory(meta.m_categoryId.GetValue()))
                    return true;
                if (!meta.m_hasGeometryStream)
                    return true;

                SpatialRangeFilter const rangeFilter{centerlineBox, radius + std::max(1e-6, radius * 1e-6), false, &centerline};
                GeometryQueryValue candVal;
                if (!m_reader.ReadElementGeometryValue(meta, candVal, isInt, err, &rangeFilter, nullptr, true))
                    return false;
                if (candVal.m_isEmpty)
                    return true;

                auto candPrepared = PreparedGeometry::CreateFromValue(std::move(candVal));
                General3dGeometrySetPtr candSet;
                bool candHasMath = false;
                if (!PrepareGeneral3dGeometry(*candPrepared, chordTolerance, candSet, candHasMath, isInt, err, &m_reader, candElemId))
                    return false;
                if (!candHasMath || candSet == nullptr)
                    return true;

                std::optional<double> dist;
                double station = 0.0;
                if (!ComputeCorridorClosest(centerline, cumLen, centerlineBox, *candSet, radius, dist, station, isInt, err))
                    return false;
                if (dist.has_value())
                    {
                    double const frac = (totalLen > 0.0) ? std::clamp(station / totalLen, 0.0, 1.0) : 0.0;
                    m_results.push_back(CorridorResult{station, *dist, frac, candElemId.GetValue(), candModelId});
                    }
                return true;
                }

            DbResult Filter(int idxNum, const char* idxStr, int argc, DbValue* argv) final
                {
                m_results.clear();
                m_index = 0;
                for (EchoedArg& a : m_inputArgs)
                    a.Clear();

                BeSQLite::EC::ECDbR db = m_reader.GetDb();
                if (db.IsInterrupted())
                    {
                    GetTable().SetError("Geometry query interrupted.");
                    return BE_SQLITE_INTERRUPT;
                    }

                if ((idxNum & 7) != 7 || argc < 3)
                    {
                    GetTable().SetError("GeomVLib.Corridor() requires (centerlineGeometry, radius, chordTolerance [, excludeElementId [, modelId [, categoryId [, classFilter]]]]).");
                    return BE_SQLITE_ERROR;
                    }

                int argIdx = 0;
                m_inputArgs[0].Assign(argv[argIdx]);
                DbValue const& lineArg = argv[argIdx++];
                m_inputArgs[1].Assign(argv[argIdx]);
                DbValue const& radiusArg = argv[argIdx++];
                m_inputArgs[2].Assign(argv[argIdx]);
                DbValue const& tolArg = argv[argIdx++];

                Utf8String err;
                ElementPreFilter preFilter;

                if ((idxNum & 8) != 0 && argIdx < argc)
                    {
                    m_inputArgs[3].Assign(argv[argIdx]);
                    if (!ParseOptionalIdArg(argv[argIdx], preFilter.m_excludeElementId, "GeomVLib.Corridor()", "excludeElementId", err))
                        {
                        GetTable().SetError(err.c_str());
                        return BE_SQLITE_ERROR;
                        }
                    ++argIdx;
                    }
                if ((idxNum & 16) != 0 && argIdx < argc)
                    {
                    m_inputArgs[4].Assign(argv[argIdx]);
                    if (!ParseOptionalIdArg(argv[argIdx], preFilter.m_modelId, "GeomVLib.Corridor()", "modelId", err))
                        {
                        GetTable().SetError(err.c_str());
                        return BE_SQLITE_ERROR;
                        }
                    ++argIdx;
                    }
                if ((idxNum & 32) != 0 && argIdx < argc)
                    {
                    m_inputArgs[5].Assign(argv[argIdx]);
                    if (!ParseOptionalIdArg(argv[argIdx], preFilter.m_categoryId, "GeomVLib.Corridor()", "categoryId", err))
                        {
                        GetTable().SetError(err.c_str());
                        return BE_SQLITE_ERROR;
                        }
                    ++argIdx;
                    }
                if ((idxNum & 64) != 0 && argIdx < argc)
                    {
                    m_inputArgs[6].Assign(argv[argIdx]);
                    if (!m_reader.ResolveClassFilter(argv[argIdx], preFilter.m_hasClassFilter, preFilter.m_allowedClassIds, err))
                        {
                        bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                        GetTable().SetError(err.c_str());
                        return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                        }
                    ++argIdx;
                    }

                if (lineArg.IsNull() || radiusArg.IsNull() || tolArg.IsNull())
                    return BE_SQLITE_OK;

                if (lineArg.GetValueType() != DbValueType::BlobVal)
                    {
                    GetTable().SetError("GeomVLib.Corridor(): centerlineGeometry must be a Geometry binary value.");
                    return BE_SQLITE_ERROR;
                    }

                double radius = 0.0;
                if (!TryReadNumericDouble(radiusArg, radius, "radius", err) || radius < 0.0)
                    {
                    GetTable().SetError("GeomVLib.Corridor(): radius must be a finite non-negative number.");
                    return BE_SQLITE_ERROR;
                    }

                double chordTolerance = 0.0;
                if (!TryReadNumericDouble(tolArg, chordTolerance, "chordTolerance", err) || chordTolerance <= 0.0)
                    {
                    GetTable().SetError("GeomVLib.Corridor(): chordTolerance must be a finite positive number.");
                    return BE_SQLITE_ERROR;
                    }

                auto linePrepared = PreparedGeometry::CreateFromBlob(lineArg.GetValueBlob(), lineArg.GetValueBytes(), err);
                if (linePrepared == nullptr)
                    {
                    GetTable().SetError(err.c_str());
                    return BE_SQLITE_ERROR;
                    }

                auto isInt = MakeDbInterruptCheck(db);
                bvector<DPoint3d> centerline;
                bvector<double> cumLen;
                DRange3d centerlineBox = DRange3d::NullRange();
                if (!ExtractCorridorCenterline(*linePrepared, chordTolerance, centerline, cumLen, centerlineBox, isInt, err))
                    {
                    bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                    GetTable().SetError(err.c_str());
                    return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                    }

                GeometryFrame const& frame = linePrepared->m_value.m_frame;
                if (!m_reader.ValidateModelLocal3d(frame, err))
                    {
                    GetTable().SetError(err.c_str());
                    return db.IsInterrupted() || err.ContainsI("interrupted") ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                    }

                if (centerline.size() < 2)
                    return BE_SQLITE_OK;

                double const totalLen = cumLen.back();
                size_t inspected = 0;

                if (frame.m_kind == FrameKind::Spatial3d)
                    {
                    bvector<NonIndexedSpatialElement> const* nonIndexed = nullptr;
                    bool const gotNonIndexed = preFilter.m_modelId
                        ? m_reader.GetNonIndexedSpatialElementsForModel(DgnModelId(*preFilter.m_modelId), nonIndexed, isInt, err)
                        : m_reader.GetNonIndexedSpatialElements(nonIndexed, isInt, err);
                    if (!gotNonIndexed)
                        {
                        bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                        GetTable().SetError(err.c_str());
                        return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                        }
                    if (nonIndexed != nullptr)
                        {
                        for (NonIndexedSpatialElement const& elem : *nonIndexed)
                            {
                            if (isInt())
                                {
                                GetTable().SetError("Geometry query interrupted.");
                                return BE_SQLITE_INTERRUPT;
                                }
                            if (!preFilter.MatchesElement(elem.m_elementId.GetValue())
                                || !preFilter.MatchesClass(elem.m_classId)
                                || !preFilter.MatchesCategory(elem.m_categoryId))
                                continue;
                            if (elem.m_hasRange && !elem.m_range.IsNull()
                                && !CorridorSegmentsIntersectAabb(centerline, centerlineBox, radius, elem.m_range))
                                continue;
                            if (++inspected > kMaxCandidateRows)
                                {
                                GetTable().SetError("GeomVLib.Corridor() exceeded candidate inspection limit.");
                                return BE_SQLITE_ERROR;
                                }
                            if (!EvaluateCandidate(centerline, cumLen, centerlineBox, totalLen, radius, chordTolerance,
                                    preFilter, elem.m_elementId, elem.m_modelId.GetValue(), isInt, err))
                                {
                                bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                                GetTable().SetError(err.c_str());
                                return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                                }
                            }
                        }

                    bool usedBuffered = false;
                    if (preFilter.m_modelId)
                        {
                        bvector<IndexedSpatialElement> const* boxes = nullptr;
                        DbResult const rc = m_reader.GetBufferedModelIndex(*preFilter.m_modelId, boxes);
                        if (rc != BE_SQLITE_OK)
                            {
                            GetTable().SetError("Failed to read buffered model spatial index for corridor query.");
                            return rc;
                            }
                        if (boxes != nullptr)
                            {
                            usedBuffered = true;
                            for (auto const& b : *boxes)
                                {
                                if (isInt())
                                    {
                                    GetTable().SetError("Geometry query interrupted.");
                                    return BE_SQLITE_INTERRUPT;
                                    }
                                if (!preFilter.MatchesElement(b.m_elementId) || !preFilter.MatchesClass(b.m_classId))
                                    continue;
                                if (!CorridorSegmentsIntersectAabb(centerline, centerlineBox, radius, b.m_range))
                                    continue;
                                if (++inspected > kMaxCandidateRows)
                                    {
                                    GetTable().SetError("GeomVLib.Corridor() exceeded candidate inspection limit.");
                                    return BE_SQLITE_ERROR;
                                    }
                                if (!EvaluateCandidate(centerline, cumLen, centerlineBox, totalLen, radius, chordTolerance,
                                        preFilter, DgnElementId(b.m_elementId), *preFilter.m_modelId, isInt, err))
                                    {
                                    bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                                    GetTable().SetError(err.c_str());
                                    return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                                    }
                                }
                            }
                        }

                    if (!usedBuffered)
                        {
                        if (!m_rtreeStmt.IsPrepared())
                            {
                            DbResult const rc = m_rtreeStmt.Prepare(db,
                                "SELECT r.ElementId, e.ModelId, e.ECClassId"
                                " FROM dgn_SpatialIndex r CROSS JOIN bis_Element e ON e.Id = r.ElementId"
                                " WHERE r.ElementId MATCH iModel_spatial_corridor_aabb(?)"
                                "   AND (?2 IS NULL OR e.ModelId = ?2)");
                            if (rc != BE_SQLITE_OK)
                                {
                                GetTable().SetError("Failed to prepare R-tree corridor query.");
                                return rc;
                                }
                            }
                        else
                            {
                            m_rtreeStmt.Reset();
                            m_rtreeStmt.ClearBindings();
                            }

                        bvector<Byte> corridorBlob;
                        BuildCorridorAabbBlob(centerline, centerlineBox, radius, corridorBlob);
                        DbResult step = m_rtreeStmt.BindBlob(1, corridorBlob.data(), static_cast<int>(corridorBlob.size()), BeSQLite::Statement::MakeCopy::Yes);
                        if (step == BE_SQLITE_OK)
                            step = preFilter.m_modelId ? m_rtreeStmt.BindUInt64(2, *preFilter.m_modelId) : m_rtreeStmt.BindNull(2);
                        if (step != BE_SQLITE_OK)
                            {
                            GetTable().SetError("Failed to bind R-tree corridor query.");
                            return step;
                            }

                        size_t scannedRows = 0;
                        while ((step = m_rtreeStmt.Step()) == BE_SQLITE_ROW)
                            {
                            if ((++scannedRows & 0xffu) == 0 && isInt())
                                {
                                step = BE_SQLITE_INTERRUPT;
                                break;
                                }
                            uint64_t const candId = m_rtreeStmt.GetValueUInt64(0);
                            uint64_t const candModelId = m_rtreeStmt.GetValueUInt64(1);
                            uint64_t const candClassId = m_rtreeStmt.GetValueUInt64(2);
                            if (!preFilter.MatchesElement(candId) || !preFilter.MatchesClass(candClassId))
                                continue;
                            if (++inspected > kMaxCandidateRows)
                                {
                                err = "GeomVLib.Corridor() exceeded candidate inspection limit.";
                                step = BE_SQLITE_ERROR;
                                break;
                                }
                            if (!EvaluateCandidate(centerline, cumLen, centerlineBox, totalLen, radius, chordTolerance,
                                    preFilter, DgnElementId(candId), candModelId, isInt, err))
                                {
                                step = BE_SQLITE_ERROR;
                                break;
                                }
                            }
                        m_rtreeStmt.Reset();
                        m_rtreeStmt.ClearBindings();
                        if (step != BE_SQLITE_DONE)
                            {
                            bool const interrupted = step == BE_SQLITE_INTERRUPT || db.IsInterrupted() || err.ContainsI("interrupted");
                            GetTable().SetError(!err.empty() ? err.c_str() : interrupted ? "Geometry query interrupted." : "Error stepping R-tree corridor query.");
                            return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                            }
                        }
                    }
                else if (frame.m_kind == FrameKind::ModelLocal3d)
                    {
                    if (!preFilter.MatchesModel(frame.m_modelId))
                        return BE_SQLITE_OK;

                    DbResult step = m_reader.StartModelLocal3dScan(m_modelLocal3dStmt, frame.m_modelId);
                    if (step != BE_SQLITE_OK)
                        {
                        GetTable().SetError("Failed to start model-local 3D corridor query.");
                        return step;
                        }

                    while ((step = m_modelLocal3dStmt.Step()) == BE_SQLITE_ROW)
                        {
                        if (isInt())
                            {
                            m_modelLocal3dStmt.Reset();
                            m_modelLocal3dStmt.ClearBindings();
                            GetTable().SetError("Geometry query interrupted.");
                            return BE_SQLITE_INTERRUPT;
                            }
                        uint64_t const candId = m_modelLocal3dStmt.GetValueUInt64(0);
                        uint64_t const candModelId = m_modelLocal3dStmt.GetValueUInt64(1);
                        uint64_t const candClassId = m_modelLocal3dStmt.GetValueUInt64(14);
                        uint64_t const candCatId = m_modelLocal3dStmt.IsColumnNull(15) ? 0ULL : m_modelLocal3dStmt.GetValueUInt64(15);
                        if (!preFilter.MatchesElement(candId)
                            || !preFilter.MatchesClass(candClassId)
                            || !preFilter.MatchesCategory(candCatId))
                            continue;

                        DRange3d const elemRange = GeometryStreamCursorReader::ReadPlacementRange3d(m_modelLocal3dStmt);
                        if (!elemRange.IsNull() && !CorridorSegmentsIntersectAabb(centerline, centerlineBox, radius, elemRange))
                            continue;

                        if (++inspected > kMaxCandidateRows)
                            {
                            m_modelLocal3dStmt.Reset();
                            m_modelLocal3dStmt.ClearBindings();
                            GetTable().SetError("GeomVLib.Corridor() exceeded candidate inspection limit.");
                            return BE_SQLITE_ERROR;
                            }
                        if (!EvaluateCandidate(centerline, cumLen, centerlineBox, totalLen, radius, chordTolerance,
                                preFilter, DgnElementId(candId), candModelId, isInt, err))
                            {
                            m_modelLocal3dStmt.Reset();
                            m_modelLocal3dStmt.ClearBindings();
                            bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                            GetTable().SetError(err.c_str());
                            return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                            }
                        }

                    m_modelLocal3dStmt.Reset();
                    m_modelLocal3dStmt.ClearBindings();
                    if (step != BE_SQLITE_DONE)
                        {
                        bool const interrupted = (step == BE_SQLITE_INTERRUPT) || db.IsInterrupted();
                        GetTable().SetError(interrupted ? "Geometry query interrupted." : "Error scanning model-local 3D corridor candidates.");
                        return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                        }
                    }

                std::sort(m_results.begin(), m_results.end());
                return BE_SQLITE_OK;
                }

            DbResult GetColumn(int i, Context& ctx) final
                {
                CorridorResult const& r = m_results[m_index];
                switch (static_cast<Columns>(i))
                    {
                    case Columns::ElementId: ctx.SetResultInt64(static_cast<int64_t>(r.m_elementId)); return BE_SQLITE_OK;
                    case Columns::ModelId:   ctx.SetResultInt64(static_cast<int64_t>(r.m_modelId)); return BE_SQLITE_OK;
                    case Columns::Distance:  ctx.SetResultDouble(r.m_distance); return BE_SQLITE_OK;
                    case Columns::Station:   ctx.SetResultDouble(r.m_station); return BE_SQLITE_OK;
                    case Columns::Fraction:  ctx.SetResultDouble(r.m_fraction); return BE_SQLITE_OK;
                    default:
                        {
                        int const slot = i - static_cast<int>(Columns::InputCenterline);
                        if (slot >= 0 && slot < 7)
                            m_inputArgs[slot].Emit(ctx);
                        else
                            ctx.SetResultNull();
                        return BE_SQLITE_OK;
                        }
                    }
                }
        };

        explicit Table(CorridorModule& module) : ECDbVirtualTable(module) {}

        DbResult Open(DbCursor*& cur) override
            {
            cur = new Cursor(*this);
            return BE_SQLITE_OK;
            }

        DbResult BestIndex(IndexInfo& indexInfo) final
            {
            int argSlots[7] = { -1, -1, -1, -1, -1, -1, -1 };
            int const firstHidden = static_cast<int>(Cursor::Columns::InputCenterline);

            for (int i = 0; i < indexInfo.GetConstraintCount(); ++i)
                {
                auto pConstraint = indexInfo.GetConstraint(i);
                if (pConstraint->GetOp() != IndexInfo::Operator::EQ)
                    continue;
                int const col = pConstraint->GetColumn();
                if (col < firstHidden || col >= firstHidden + 7)
                    continue;
                if (!pConstraint->IsUsable())
                    return BE_SQLITE_CONSTRAINT;
                int const slot = col - firstHidden;
                if (argSlots[slot] < 0)
                    argSlots[slot] = i;
                }

            if (argSlots[0] < 0 || argSlots[1] < 0 || argSlots[2] < 0)
                return BE_SQLITE_CONSTRAINT;

            int idxNum = 0;
            int nArg = 0;
            for (int slot = 0; slot < 7; ++slot)
                {
                if (argSlots[slot] >= 0)
                    {
                    idxNum |= (1 << slot);
                    indexInfo.GetConstraintUsage(argSlots[slot])->SetArgvIndex(++nArg);
                    indexInfo.GetConstraintUsage(argSlots[slot])->SetOmit(true);
                    }
                }

            int const orderCount = indexInfo.GetIndexOrderByCount();
            if (orderCount == 1)
                {
                auto ob0 = indexInfo.GetOrderBy(0);
                if (!ob0->GetDesc() && ob0->GetColumn() == static_cast<int>(Cursor::Columns::Station))
                    indexInfo.SetOrderByConsumed(true);
                }
            else if (orderCount == 2)
                {
                auto ob0 = indexInfo.GetOrderBy(0);
                auto ob1 = indexInfo.GetOrderBy(1);
                if (!ob0->GetDesc() && ob0->GetColumn() == static_cast<int>(Cursor::Columns::Station)
                    && !ob1->GetDesc() && ob1->GetColumn() == static_cast<int>(Cursor::Columns::Distance))
                    indexInfo.SetOrderByConsumed(true);
                }
            else if (orderCount == 3)
                {
                auto ob0 = indexInfo.GetOrderBy(0);
                auto ob1 = indexInfo.GetOrderBy(1);
                auto ob2 = indexInfo.GetOrderBy(2);
                if (!ob0->GetDesc() && ob0->GetColumn() == static_cast<int>(Cursor::Columns::Station)
                    && !ob1->GetDesc() && ob1->GetColumn() == static_cast<int>(Cursor::Columns::Distance)
                    && !ob2->GetDesc() && ob2->GetColumn() == static_cast<int>(Cursor::Columns::ElementId))
                    indexInfo.SetOrderByConsumed(true);
                }

            indexInfo.SetIdxNum(idxNum);
            indexInfo.SetEstimatedCost(50.0);
            indexInfo.SetEstimatedRows(10);
            return BE_SQLITE_OK;
            }
    };

    explicit CorridorModule(BeSQLite::EC::ECDbR db)
        : GeometryQueryModuleBase(
            db,
            NAME,
            "CREATE TABLE x(ElementId, ModelId, Distance, Station, Fraction, InputCenterline HIDDEN, InputRadius HIDDEN, InputChordTolerance HIDDEN, InputExcludeElementId HIDDEN, InputModelId HIDDEN, InputCategoryId HIDDEN, InputClassFilter HIDDEN)",
            R"xml(<?xml version="1.0" encoding="utf-8" ?>
            <ECSchema schemaName="GeomVLib" alias="GeomVLib" version="1.0.0" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
                <ECSchemaReference name="ECDbVirtual" version="01.00.00" alias="ecdbvir" />
                <ECCustomAttributes>
                    <VirtualSchema xmlns="ECDbVirtual.01.00.00"/>
                </ECCustomAttributes>
                <ECEntityClass typeName="Corridor" modifier="Abstract">
                    <ECCustomAttributes>
                        <VirtualType xmlns="ECDbVirtual.01.00.00"/>
                    </ECCustomAttributes>
                    <ECProperty propertyName="ElementId" typeName="long" extendedTypeName="Id"/>
                    <ECProperty propertyName="ModelId" typeName="long" extendedTypeName="Id"/>
                    <ECProperty propertyName="Distance" typeName="double"/>
                    <ECProperty propertyName="Station" typeName="double"/>
                    <ECProperty propertyName="Fraction" typeName="double"/>
                </ECEntityClass>
            </ECSchema>)xml")
        {}

    DbResult Connect(DbVirtualTable*& out, Config& conf, int argc, const char* const* argv) final
        {
        out = new Table(*this);
        conf.SetTag(Config::Tags::Innocuous);
        return BE_SQLITE_OK;
        }
};

//=======================================================================================
// 6. GeomVLib.Capabilities(kindFilter)
//    - Queryable capability matrix of all registered geometry functions, TVFs, and R-tree matches.
//    - Accepts NULL, '', or 'all' for all entries, or a kind filter ('tvf', 'function', 'rtree_match').
//=======================================================================================
struct CapabilitiesModule final : GeometryQueryModuleBase
{
    static constexpr Utf8CP NAME = "Capabilities";

    struct Table final : ECDbVirtualTable
    {
        struct Cursor final : ECDbCursor
        {
            enum class Columns
            {
                Name                = 0,
                Kind                = 1,
                Signature           = 2,
                Semantics           = 3,
                ApproximationPolicy = 4,
                Status              = 5,
                InputFilter         = 6, // HIDDEN
            };

            bvector<CapabilityEntry> const& m_caps;
            bvector<size_t>                 m_matchingIndices;
            size_t                          m_index = 0;
            EchoedArg                       m_inputFilter;

            explicit Cursor(Table& vt) : ECDbCursor(vt), m_caps(GetCapabilities()) {}

            bool Eof() final {return m_index >= m_matchingIndices.size();}

            DbResult Next() final
                {
                if (m_index < m_matchingIndices.size())
                    ++m_index;
                return BE_SQLITE_OK;
                }

            DbResult GetRowId(int64_t& rowId) final
                {
                rowId = static_cast<int64_t>(m_matchingIndices[m_index] + 1);
                return BE_SQLITE_OK;
                }

            DbResult Filter(int idxNum, const char* idxStr, int argc, DbValue* argv) final
                {
                m_matchingIndices.clear();
                m_index = 0;
                m_inputFilter.Clear();

                Utf8String filter;
                if ((idxNum & 1) != 0 && argc >= 1)
                    {
                    m_inputFilter.Assign(argv[0]);
                    if (!argv[0].IsNull())
                        {
                        if (argv[0].GetValueType() != DbValueType::TextVal)
                            {
                            GetTable().SetError("GeomVLib.Capabilities(kindFilter) filter must be NULL or a string ('tvf', 'function', 'rtree_match', or 'all').");
                            return BE_SQLITE_ERROR;
                            }
                        Utf8CP raw = argv[0].GetValueText();
                        if (raw != nullptr)
                            {
                            filter = raw;
                            filter.Trim();
                            }
                        }
                    }

                bool const includeAll = filter.empty() || filter.EqualsIAscii("all");
                m_matchingIndices.reserve(m_caps.size());
                for (size_t i = 0; i < m_caps.size(); ++i)
                    {
                    if (includeAll || Utf8String(m_caps[i].m_kind).EqualsIAscii(filter.c_str()))
                        m_matchingIndices.push_back(i);
                    }
                return BE_SQLITE_OK;
                }

            DbResult GetColumn(int i, Context& ctx) final
                {
                if (static_cast<Columns>(i) == Columns::InputFilter)
                    {
                    m_inputFilter.Emit(ctx);
                    return BE_SQLITE_OK;
                    }
                CapabilityEntry const& e = m_caps[m_matchingIndices[m_index]];
                Utf8CP text = "";
                switch (static_cast<Columns>(i))
                    {
                    case Columns::Name:                text = e.m_name; break;
                    case Columns::Kind:                text = e.m_kind; break;
                    case Columns::Signature:           text = e.m_signature; break;
                    case Columns::Semantics:           text = e.m_semantics; break;
                    case Columns::ApproximationPolicy: text = e.m_approximationPolicy; break;
                    case Columns::Status:              text = e.m_status; break;
                    case Columns::InputFilter:         break;
                    }
                ctx.SetResultText(text, static_cast<int>(strlen(text)), CopyData::No);
                return BE_SQLITE_OK;
                }
        };

        explicit Table(CapabilitiesModule& module) : ECDbVirtualTable(module) {}

        DbResult Open(DbCursor*& cur) override
            {
            cur = new Cursor(*this);
            return BE_SQLITE_OK;
            }

        DbResult BestIndex(IndexInfo& indexInfo) final
            {
            int filterIdx = -1;
            for (int i = 0; i < indexInfo.GetConstraintCount(); ++i)
                {
                auto pConstraint = indexInfo.GetConstraint(i);
                if (pConstraint->GetOp() != IndexInfo::Operator::EQ)
                    continue;
                if (pConstraint->GetColumn() == static_cast<int>(Cursor::Columns::InputFilter))
                    {
                    if (!pConstraint->IsUsable())
                        return BE_SQLITE_CONSTRAINT;
                    if (filterIdx < 0)
                        filterIdx = i;
                    }
                }

            if (filterIdx >= 0)
                {
                indexInfo.GetConstraintUsage(filterIdx)->SetArgvIndex(1);
                indexInfo.GetConstraintUsage(filterIdx)->SetOmit(true);
                indexInfo.SetIdxNum(1);
                }
            else
                {
                indexInfo.SetIdxNum(0);
                }

            indexInfo.SetEstimatedCost(10.0);
            indexInfo.SetEstimatedRows(static_cast<int64_t>(GetCapabilities().size()));
            return BE_SQLITE_OK;
            }
    };

    explicit CapabilitiesModule(BeSQLite::EC::ECDbR db)
        : GeometryQueryModuleBase(
            db,
            NAME,
            "CREATE TABLE x(Name, Kind, Signature, Semantics, ApproximationPolicy, Status, InputFilter HIDDEN)",
            R"xml(<?xml version="1.0" encoding="utf-8" ?>
            <ECSchema schemaName="GeomVLib" alias="GeomVLib" version="1.0.0" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
                <ECSchemaReference name="ECDbVirtual" version="01.00.00" alias="ecdbvir" />
                <ECCustomAttributes>
                    <VirtualSchema xmlns="ECDbVirtual.01.00.00"/>
                </ECCustomAttributes>
                <ECEntityClass typeName="Capabilities" modifier="Abstract">
                    <ECCustomAttributes>
                        <VirtualType xmlns="ECDbVirtual.01.00.00"/>
                    </ECCustomAttributes>
                    <ECProperty propertyName="Name" typeName="string"/>
                    <ECProperty propertyName="Kind" typeName="string"/>
                    <ECProperty propertyName="Signature" typeName="string"/>
                    <ECProperty propertyName="Semantics" typeName="string"/>
                    <ECProperty propertyName="ApproximationPolicy" typeName="string"/>
                    <ECProperty propertyName="Status" typeName="string"/>
                </ECEntityClass>
            </ECSchema>)xml")
        {}

    DbResult Connect(DbVirtualTable*& out, Config& conf, int argc, const char* const* argv) final
        {
        out = new Table(*this);
        conf.SetTag(Config::Tags::Innocuous);
        return BE_SQLITE_OK;
        }
};

} // anonymous namespace

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
DbResult RegisterGeometryQueryVTabs(BeSQLite::EC::ECDbR db)
    {
    DbResult firstErr = BE_SQLITE_OK;
    auto recordErr = [&](DbResult rc)
        {
        if (rc != BE_SQLITE_OK && firstErr == BE_SQLITE_OK)
            firstErr = rc;
        };

    auto sharedNonIndexedCache = std::make_shared<SharedNonIndexedSpatialCache>();
    recordErr(RegisterModule<ElementGeometryModule>(db, sharedNonIndexedCache));
    recordErr(RegisterModule<GeometryEntriesModule>(db, sharedNonIndexedCache));
    recordErr(RegisterModule<Candidates3dModule>(db, sharedNonIndexedCache));
    recordErr(RegisterModule<Candidates2dModule>(db, sharedNonIndexedCache));
    recordErr(RegisterModule<Nearest3dModule>(db, sharedNonIndexedCache));
    recordErr(RegisterModule<Nearest2dModule>(db, sharedNonIndexedCache));
    recordErr(RegisterModule<RayHitsModule>(db, sharedNonIndexedCache));
    recordErr(RegisterModule<CorridorModule>(db, sharedNonIndexedCache));
    recordErr(RegisterModule<CapabilitiesModule>(db, sharedNonIndexedCache));
    return firstErr;
    }

} // namespace GeometryQuery

END_BENTLEY_DGN_NAMESPACE
