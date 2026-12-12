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

//=======================================================================================
// Models with at most this many elements are scanned through the bis_Element ModelId index
// (joining dgn_SpatialIndex by rowid) instead of walking the whole R-tree and discarding
// entries from other models.
//=======================================================================================
static constexpr int64_t kSmallModelScanThreshold = 50000;

bool IsSmallModel(BeSQLite::EC::ECDbR db, uint64_t modelId, bool& outIsSmall, Utf8StringR err)
    {
    outIsSmall = false;
    BeSQLite::Statement stmt;
    if (stmt.Prepare(db, "SELECT COUNT(*) FROM (SELECT 1 FROM bis_Element WHERE ModelId = ? LIMIT ?)") != BE_SQLITE_OK)
        {
        err = "Failed to prepare model size query.";
        return false;
        }
    stmt.BindUInt64(1, modelId);
    stmt.BindInt64(2, kSmallModelScanThreshold + 1);
    DbResult const step = stmt.Step();
    if (step != BE_SQLITE_ROW)
        {
        err = (step == BE_SQLITE_INTERRUPT || db.IsInterrupted()) ? "Geometry query interrupted." : "Failed to evaluate model size query.";
        return false;
        }
    outIsSmall = stmt.GetValueInt64(0) <= kSmallModelScanThreshold;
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
        struct FlattenedRow
        {
            uint64_t      m_partId = 0;
            GeometryEntry m_entry;
            bool          m_serializedValid = false;
            bvector<Byte> m_serializedGeom;
        };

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
            bvector<FlattenedRow>      m_rows;
            size_t                     m_index = 0;

            explicit Cursor(Table& vt)
                : ECDbCursor(vt),
                  m_reader(
                      static_cast<GeometryEntriesModule&>(vt.GetModule()).GetECDb(),
                      static_cast<GeometryEntriesModule&>(vt.GetModule()).m_sharedNonIndexedCache)
                {}

            bool Eof() final {return m_index >= m_rows.size();}

            DbResult Close() final
                {
                m_reader.Reset();
                m_rows.clear();
                m_index = 0;
                return BE_SQLITE_OK;
                }

            DbResult Next() final
                {
                if (m_reader.GetDb().IsInterrupted())
                    {
                    GetTable().SetError("Geometry query interrupted.");
                    return BE_SQLITE_INTERRUPT;
                    }
                if (m_index < m_rows.size())
                    ++m_index;
                return BE_SQLITE_OK;
                }

            DbResult GetRowId(int64_t& rowId) final
                {
                rowId = static_cast<int64_t>(m_index + 1);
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
                m_rows.clear();
                m_index = 0;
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

                EntryFilter entryFilter;
                bool hasEntryFilter = false;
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
                        entryFilter.m_hasGeometryClass = true;
                        entryFilter.m_geometryClass = static_cast<uint32_t>(v);
                        hasEntryFilter = true;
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
                        entryFilter.m_hasSubCategoryId = true;
                        entryFilter.m_subCategoryId = static_cast<uint64_t>(v);
                        hasEntryFilter = true;
                        }
                    }

                if (elemIdArg.IsNull() || elemIdArg.GetValueType() != DbValueType::IntegerVal)
                    return BE_SQLITE_OK;

                DgnElementId const elemId(static_cast<uint64_t>(elemIdArg.GetValueInt64()));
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
                    return BE_SQLITE_OK;
                    }

                if (!m_meta.m_hasGeometryStream)
                    return BE_SQLITE_OK;

                m_frameIdStr = m_meta.m_frame.ToFrameIdString();

                GeometryQueryValue geomVal;
                auto isInt = MakeDbInterruptCheck(m_reader.GetDb());
                if (!m_reader.ReadElementGeometryValue(
                        m_meta, geomVal, isInt, err, nullptr, nullptr, true, hasEntryFilter ? &entryFilter : nullptr))
                    {
                    bool const interrupted = m_reader.GetDb().IsInterrupted() || err.ContainsI("interrupted");
                    GetTable().SetError(err.empty() ? "Failed to decode element GeometryStream." : err.c_str());
                    return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                    }

                for (GeometryEntry const& topEntry : geomVal.m_entries)
                    {
                    if (isInt())
                        {
                        GetTable().SetError("Geometry query interrupted.");
                        return BE_SQLITE_INTERRUPT;
                        }

                    if (topEntry.m_kind != EntryKind::PartInstance)
                        {
                        if (m_rows.size() >= kMaxEntriesPerValue)
                            {
                            GetTable().SetError("GeometryEntries exceeded maximum entry count limit.");
                            return BE_SQLITE_ERROR;
                            }
                        FlattenedRow row;
                        row.m_partId = 0;
                        row.m_entry = topEntry;
                        m_rows.push_back(std::move(row));
                        continue;
                        }

                    if (topEntry.m_partIndex >= geomVal.m_parts.size())
                        {
                        GetTable().SetError("GeometryEntries encountered an out-of-range GeometryPart reference.");
                        return BE_SQLITE_ERROR;
                        }

                    PartDefinition const& part = geomVal.m_parts[topEntry.m_partIndex];
                    for (GeometryEntry const& partEntry : part.m_entries)
                        {
                        if (isInt())
                            {
                            GetTable().SetError("Geometry query interrupted.");
                            return BE_SQLITE_INTERRUPT;
                            }

                        uint64_t const effSubCat = (partEntry.m_subCategoryId == 0) ? topEntry.m_subCategoryId : partEntry.m_subCategoryId;
                        uint32_t const effGeomClass = partEntry.m_hasExplicitGeometryClass ? partEntry.m_geometryClass : topEntry.m_geometryClass;
                        if (entryFilter.m_hasGeometryClass && effGeomClass != entryFilter.m_geometryClass)
                            continue;
                        if (entryFilter.m_hasSubCategoryId && effSubCat != entryFilter.m_subCategoryId)
                            continue;

                        if (m_rows.size() >= kMaxEntriesPerValue)
                            {
                            GetTable().SetError("GeometryEntries exceeded maximum entry count limit.");
                            return BE_SQLITE_ERROR;
                            }

                        FlattenedRow row;
                        row.m_partId = part.m_partId;
                        row.m_entry = partEntry;
                        row.m_entry.m_entryPath = topEntry.m_entryPath;
                        if (!partEntry.m_entryPath.empty())
                            {
                            row.m_entry.m_entryPath.append("/");
                            row.m_entry.m_entryPath.append(partEntry.m_entryPath);
                            }
                        row.m_entry.m_subCategoryId = effSubCat;
                        row.m_entry.m_geometryClass = effGeomClass;

                        if (IsIGeometryBackedKind(partEntry.m_kind)
                            && (partEntry.m_liveGeom.IsValid() || !partEntry.m_payload.empty()))
                            {
                            IGeometryPtr geom = partEntry.m_liveGeom.IsValid()
                                ? partEntry.m_liveGeom->Clone()
                                : BentleyGeometryFlatBuffer::BytesToGeometry(partEntry.m_payload);
                            if (!geom.IsValid() || !geom->TryTransformInPlace(topEntry.m_transform))
                                {
                                GetTable().SetError("GeometryEntries failed to transform GeometryPart entry into query space.");
                                return BE_SQLITE_ERROR;
                                }
                            if (!m_meta.m_is3d)
                                {
                                Transform const flatten = Transform::FromRowValues(
                                    1.0, 0.0, 0.0, 0.0,
                                    0.0, 1.0, 0.0, 0.0,
                                    0.0, 0.0, 0.0, 0.0);
                                geom->TryTransformInPlace(flatten);
                                }
                            row.m_entry.m_liveGeom = geom;
                            row.m_entry.m_payload.clear();
                            row.m_entry.m_transform = Transform::FromIdentity();
                            DRange3d range;
                            if (geom->TryGetRange(range) && !range.IsNull())
                                {
                                if (!m_meta.m_is3d)
                                    {
                                    range.low.z = 0.0;
                                    range.high.z = 0.0;
                                    }
                                row.m_entry.m_subRange = range;
                                row.m_entry.m_hasSubRange = true;
                                }
                            else
                                {
                                row.m_entry.m_hasSubRange = false;
                                }
                            }
                        else
                            {
                            row.m_entry.m_transform = Transform::FromProduct(topEntry.m_transform, partEntry.m_transform);
                            if (partEntry.m_hasSubRange && !partEntry.m_subRange.IsNull())
                                {
                                DPoint3d corners[8];
                                partEntry.m_subRange.Get8Corners(corners);
                                topEntry.m_transform.Multiply(corners, 8);
                                DRange3d r = DRange3d::From(corners, 8);
                                if (!m_meta.m_is3d)
                                    {
                                    r.low.z = 0.0;
                                    r.high.z = 0.0;
                                    }
                                row.m_entry.m_subRange = r;
                                row.m_entry.m_hasSubRange = true;
                                }
                            }

                        m_rows.push_back(std::move(row));
                        }
                    }

                return BE_SQLITE_OK;
                }

            DbResult GetColumn(int i, Context& ctx) final
                {
                FlattenedRow& row = m_rows[m_index];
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
                        ctx.SetResultText(row.m_entry.m_entryPath.c_str(), static_cast<int>(row.m_entry.m_entryPath.size()), CopyData::Yes);
                        return BE_SQLITE_OK;

                    case Columns::NativeType:
                        {
                        Utf8CP t = EntryKindToString(row.m_entry.m_kind);
                        ctx.SetResultText(t, static_cast<int>(strlen(t)), CopyData::No);
                        return BE_SQLITE_OK;
                        }

                    case Columns::PartId:
                        if (row.m_partId == 0)
                            ctx.SetResultNull();
                        else
                            ctx.SetResultInt64(static_cast<int64_t>(row.m_partId));
                        return BE_SQLITE_OK;

                    case Columns::SubCategoryId:
                        if (row.m_entry.m_subCategoryId == 0)
                            ctx.SetResultNull();
                        else
                            ctx.SetResultInt64(static_cast<int64_t>(row.m_entry.m_subCategoryId));
                        return BE_SQLITE_OK;

                    case Columns::GeometryClass:
                        ctx.SetResultInt(static_cast<int>(row.m_entry.m_geometryClass));
                        return BE_SQLITE_OK;

                    case Columns::Geometry:
                        {
                        if (!row.m_serializedValid)
                            {
                            GeometryQueryValue singleVal;
                            singleVal.m_frame = m_meta.m_frame;
                            singleVal.m_coordDim = m_meta.m_coordDim;
                            singleVal.m_sourceKind = SourceKind::SingleEntry;
                            singleVal.m_ogcRootType = row.m_entry.m_ogcType;
                            singleVal.m_entries.push_back(row.m_entry);
                            singleVal.RecomputeFlagsAndBBox();
                            Utf8String err;
                            if (!singleVal.Serialize(row.m_serializedGeom, err))
                                {
                                ctx.SetResultError(err.c_str());
                                return BE_SQLITE_ERROR;
                                }
                            row.m_serializedValid = true;
                            }
                        ctx.SetResultBlob(row.m_serializedGeom.data(), static_cast<int>(row.m_serializedGeom.size()), CopyData::Yes);
                        return BE_SQLITE_OK;
                        }

                    case Columns::IGeometryCol:
                        if (IsIGeometryBackedKind(row.m_entry.m_kind))
                            {
                            if (row.m_entry.m_payload.empty() && row.m_entry.m_liveGeom.IsValid())
                                BentleyGeometryFlatBuffer::GeometryToBytes(*row.m_entry.m_liveGeom, row.m_entry.m_payload);
                            if (!row.m_entry.m_payload.empty())
                                {
                                ctx.SetResultBlob(row.m_entry.m_payload.data(), static_cast<int>(row.m_entry.m_payload.size()), CopyData::Yes);
                                return BE_SQLITE_OK;
                                }
                            }
                        ctx.SetResultNull();
                        return BE_SQLITE_OK;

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
// - Streams R-tree hits incrementally via CROSS JOIN (guarantees R-tree outer loop).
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
        BeSQLite::Statement                      m_rtreeStmt;
        BeSQLite::Statement                      m_rtreeModelStmt;   // R-tree driven, ModelId filtered in SQL
        BeSQLite::Statement                      m_modelRTreeStmt;   // ModelId index driven (small models)
        BeSQLite::Statement*                     m_activeRTreeStmt = nullptr;
        BeSQLite::Statement                      m_modelLocal3dStmt;
        BeSQLite::Statement                      m_modelLocal2dStmt;

        Phase                                    m_phase = Phase::Done;
        DRange3d                                 m_searchRange = DRange3d::NullRange();
        GeometryFrame                            m_queryFrame;
        bool                                     m_hasModelFilter = false;
        uint64_t                                 m_modelFilter = 0;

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
                  static_cast<GeometryQueryModuleBase&>(vt.GetModule()).m_sharedNonIndexedCache)
            {}

        bool Eof() final {return m_phase == Phase::Done;}

        DbResult Close() final
            {
            m_rtreeStmt.Finalize();
            m_rtreeModelStmt.Finalize();
            m_modelRTreeStmt.Finalize();
            m_activeRTreeStmt = nullptr;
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

        //! Selects and binds the spatial-index statement for the current search:
        //! no model filter -> R-tree MATCH; small filtered model -> ModelId index + R-tree rowid lookup
        //! with a box overlap test; large filtered model -> R-tree MATCH with ModelId filtered in SQL.
        DbResult PrepareRTreeScan()
            {
            BeSQLite::EC::ECDbR db = m_reader.GetDb();
            m_activeRTreeStmt = nullptr;
            bool smallModel = false;
            if (m_hasModelFilter)
                {
                Utf8String err;
                if (!IsSmallModel(db, m_modelFilter, smallModel, err))
                    {
                    GetTable().SetError(err.c_str());
                    return db.IsInterrupted() ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                    }
                }

            if (m_hasModelFilter && smallModel)
                {
                if (!m_modelRTreeStmt.IsPrepared())
                    {
                    Utf8CP sql = m_is2d
                        ? "SELECT r.ElementId, e.ModelId"
                          " FROM bis_Element e CROSS JOIN dgn_SpatialIndex r ON r.ElementId = e.Id"
                          " WHERE e.ModelId = ? AND r.MinX <= ? AND r.MaxX >= ? AND r.MinY <= ? AND r.MaxY >= ?"
                        : "SELECT r.ElementId, e.ModelId"
                          " FROM bis_Element e CROSS JOIN dgn_SpatialIndex r ON r.ElementId = e.Id"
                          " WHERE e.ModelId = ? AND r.MinX <= ? AND r.MaxX >= ? AND r.MinY <= ? AND r.MaxY >= ?"
                          " AND r.MinZ <= ? AND r.MaxZ >= ?";
                    if (m_modelRTreeStmt.Prepare(db, sql) != BE_SQLITE_OK)
                        {
                        GetTable().SetError("Failed to prepare model-scoped spatial index candidate query.");
                        return BE_SQLITE_ERROR;
                        }
                    }
                m_modelRTreeStmt.BindUInt64(1, m_modelFilter);
                m_modelRTreeStmt.BindDouble(2, m_searchRange.high.x);
                m_modelRTreeStmt.BindDouble(3, m_searchRange.low.x);
                m_modelRTreeStmt.BindDouble(4, m_searchRange.high.y);
                m_modelRTreeStmt.BindDouble(5, m_searchRange.low.y);
                if (!m_is2d)
                    {
                    m_modelRTreeStmt.BindDouble(6, m_searchRange.high.z);
                    m_modelRTreeStmt.BindDouble(7, m_searchRange.low.z);
                    }
                m_activeRTreeStmt = &m_modelRTreeStmt;
                return BE_SQLITE_OK;
                }

            BeSQLite::Statement& stmt = m_hasModelFilter ? m_rtreeModelStmt : m_rtreeStmt;
            if (!stmt.IsPrepared())
                {
                Utf8String sql("SELECT r.ElementId, e.ModelId"
                               " FROM dgn_SpatialIndex r CROSS JOIN bis_Element e ON e.Id = r.ElementId"
                               " WHERE r.ElementId MATCH ");
                sql.append(m_is2d ? "iModel_spatial_overlap_aabb_xy(?)" : "iModel_spatial_overlap_aabb(?)");
                if (m_hasModelFilter)
                    sql.append(" AND e.ModelId = ?");
                if (stmt.Prepare(db, sql.c_str()) != BE_SQLITE_OK)
                    {
                    GetTable().SetError("Failed to prepare spatial index candidate query.");
                    return BE_SQLITE_ERROR;
                    }
                }
            stmt.BindBlob(1, &m_searchRange, static_cast<int>(sizeof(DRange3d)), BeSQLite::Statement::MakeCopy::Yes);
            if (m_hasModelFilter)
                stmt.BindUInt64(2, m_modelFilter);
            m_activeRTreeStmt = &stmt;
            return BE_SQLITE_OK;
            }

        DbResult EnsureModelLocal3dStmt()
            {
            if (m_modelLocal3dStmt.IsPrepared())
                return BE_SQLITE_OK;
            DbResult rc = m_modelLocal3dStmt.Prepare(m_reader.GetDb(),
                "SELECT e.Id, e.ModelId,"
                " g.Origin_X, g.Origin_Y, g.Origin_Z, g.Yaw, g.Pitch, g.Roll,"
                " g.BBoxLow_X, g.BBoxLow_Y, g.BBoxLow_Z, g.BBoxHigh_X, g.BBoxHigh_Y, g.BBoxHigh_Z"
                " FROM bis_Element e JOIN bis_GeometricElement3d g ON g.ElementId = e.Id"
                " WHERE e.ModelId = ? AND g.GeometryStream IS NOT NULL");
            if (rc != BE_SQLITE_OK)
                GetTable().SetError("Failed to prepare model-local 3D candidate query.");
            return rc;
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
                        BeSQLite::Statement& stmt = *m_activeRTreeStmt;
                        DbResult step = stmt.Step();
                        if (step == BE_SQLITE_ROW)
                            {
                            m_curElementId = stmt.GetValueUInt64(0);
                            m_curModelId = stmt.GetValueUInt64(1);
                            m_curInSpatialIndex = 1;
                            ++m_emittedCount;
                            return BE_SQLITE_OK;
                            }
                        stmt.Reset();
                        stmt.ClearBindings();
                        m_activeRTreeStmt = nullptr;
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
                        bool const gotNonIndexed = m_hasModelFilter
                            ? m_reader.GetNonIndexedSpatialElementsForModel(DgnModelId(m_modelFilter), m_nonIndexedList, isInt, err)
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
                        if (m_hasModelFilter && elem.m_modelId.GetValue() != m_modelFilter)
                            continue;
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
                            if (!m_modelLocal3dStmt.IsColumnNull(2) && !m_modelLocal3dStmt.IsColumnNull(8))
                                {
                                DPoint3d origin = DPoint3d::From(
                                    m_modelLocal3dStmt.GetValueDouble(2),
                                    m_modelLocal3dStmt.GetValueDouble(3),
                                    m_modelLocal3dStmt.GetValueDouble(4));
                                YawPitchRollAngles angles = YawPitchRollAngles::FromDegrees(
                                    m_modelLocal3dStmt.GetValueDouble(5),
                                    m_modelLocal3dStmt.GetValueDouble(6),
                                    m_modelLocal3dStmt.GetValueDouble(7));
                                ElementAlignedBox3d localBox(
                                    m_modelLocal3dStmt.GetValueDouble(8),
                                    m_modelLocal3dStmt.GetValueDouble(9),
                                    m_modelLocal3dStmt.GetValueDouble(10),
                                    m_modelLocal3dStmt.GetValueDouble(11),
                                    m_modelLocal3dStmt.GetValueDouble(12),
                                    m_modelLocal3dStmt.GetValueDouble(13));
                                Placement3d placement(origin, angles, localBox);
                                AxisAlignedBox3d elemRange = placement.CalculateRange();
                                if (!elemRange.IsNull())
                                    {
                                    bool const overlaps = m_is2d
                                        ? RangesIntersectXY(elemRange, m_searchRange)
                                        : elemRange.IntersectsWith(m_searchRange);
                                    if (!overlaps)
                                        continue;
                                    }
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
            for (BeSQLite::Statement* stmt : {&m_rtreeStmt, &m_rtreeModelStmt, &m_modelRTreeStmt})
                {
                if (stmt->IsPrepared())
                    {
                    stmt->Reset();
                    stmt->ClearBindings();
                    }
                }
            m_activeRTreeStmt = nullptr;
            if (m_modelLocal3dStmt.IsPrepared())
                {
                m_modelLocal3dStmt.Reset();
                m_modelLocal3dStmt.ClearBindings();
                }
            if (m_modelLocal2dStmt.IsPrepared())
                {
                m_modelLocal2dStmt.Reset();
                m_modelLocal2dStmt.ClearBindings();
                }

            m_phase = Phase::Done;
            m_nonIndexedList = nullptr;
            m_nonIndexedIdx = 0;
            m_emittedCount = 0;
            m_hasModelFilter = false;
            m_modelFilter = 0;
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
                    queryRange, m_queryFrame, isEmpty, err))
                {
                GetTable().SetError(err.c_str());
                return BE_SQLITE_ERROR;
                }

            if ((idxNum & 4) != 0 && argc >= 3)
                {
                if (argv[2].IsNull())
                    return BE_SQLITE_OK;
                if (argv[2].GetValueType() == DbValueType::IntegerVal)
                    {
                    m_hasModelFilter = true;
                    m_modelFilter = static_cast<uint64_t>(argv[2].GetValueInt64());
                    }
                else if (argv[2].GetValueType() == DbValueType::FloatVal)
                    {
                    double const d = argv[2].GetValueDouble();
                    if (!std::isfinite(d) || std::trunc(d) != d
                        || d < static_cast<double>(std::numeric_limits<int64_t>::min())
                        || d >= 9223372036854775808.0)
                        return BE_SQLITE_OK;
                    m_hasModelFilter = true;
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
                DbResult rc = PrepareRTreeScan();
                if (rc != BE_SQLITE_OK)
                    return rc;
                m_phase = Phase::RTreeScan;
                return Advance();
                }

            if (m_queryFrame.m_kind == FrameKind::ModelLocal3d)
                {
                if (m_hasModelFilter && m_modelFilter != m_queryFrame.m_modelId)
                    return BE_SQLITE_OK;
                DbResult rc = EnsureModelLocal3dStmt();
                if (rc != BE_SQLITE_OK)
                    return rc;
                m_modelLocal3dStmt.BindUInt64(1, m_queryFrame.m_modelId);
                m_phase = Phase::ModelLocal3dScan;
                return Advance();
                }

            if (m_queryFrame.m_kind == FrameKind::ModelLocal2d)
                {
                if (m_hasModelFilter && m_modelFilter != m_queryFrame.m_modelId)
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
// 5. GeomVLib.Nearest3d(queryGeometry, k [, excludeElementId [, modelId]])
//    - Exact global nearest-k via score-ordered R-tree best-first search
//      (iModel_spatial_distance_aabb) + once-per-cursor cached nonindexed elements folded
//      into the monotone stopping bound.
//    - Filters (excludeElementId, modelId) applied BEFORE the k limit.
//    - Deterministic ordering by (Distance ASC, ElementId ASC).
//=======================================================================================
struct Nearest3dModule final : GeometryQueryModuleBase
{
    static constexpr Utf8CP NAME = "Nearest3d";

    struct Table final : ECDbVirtualTable
    {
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
            };

            GeometryStreamCursorReader m_reader;
            BeSQLite::Statement        m_rtreeDistStmt;
            BeSQLite::Statement        m_rtreeDistModelStmt; // Score-ordered R-tree, ModelId filtered in SQL
            BeSQLite::Statement        m_modelSpatialStmt;   // ModelId index driven scan of indexed elements (small models)
            BeSQLite::Statement        m_modelLocal3dStmt;
            bvector<NearestResult>     m_results;
            size_t                     m_index = 0;

            EchoedArg                  m_inputQuery;
            EchoedArg                  m_inputK;
            EchoedArg                  m_inputExcludeId;
            EchoedArg                  m_inputModelId;
            EchoedArg                  m_inputChordTolerance;

            explicit Cursor(Table& vt)
                : ECDbCursor(vt),
                  m_reader(
                      static_cast<Nearest3dModule&>(vt.GetModule()).GetECDb(),
                      static_cast<Nearest3dModule&>(vt.GetModule()).m_sharedNonIndexedCache)
                {}

            bool Eof() final {return m_index >= m_results.size();}

            DbResult Close() final
                {
                m_rtreeDistStmt.Finalize();
                m_rtreeDistModelStmt.Finalize();
                m_modelSpatialStmt.Finalize();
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

            static void InsertTopK(bvector<NearestResult>& results, size_t k, NearestResult const& cand)
                {
                if (results.size() >= k && !(cand < results.back()))
                    return;
                results.insert(std::upper_bound(results.begin(), results.end(), cand), cand);
                if (results.size() > k)
                    results.pop_back();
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

            static SpatialRangeFilter MakeSpatialRangeFilter(DRange3dCR queryBox, double currentCutoff)
                {
                double const maxCoord = std::max(
                    std::max(std::fabs(queryBox.low.x), std::fabs(queryBox.high.x)),
                    std::max(
                        std::max(std::fabs(queryBox.low.y), std::fabs(queryBox.high.y)),
                        std::max(std::fabs(queryBox.low.z), std::fabs(queryBox.high.z))));
                double const slack = std::max(1e-6, 1e-9 * (maxCoord + std::max(0.0, currentCutoff)));
                return SpatialRangeFilter{queryBox, currentCutoff + slack};
                }

            bool EvaluateCandidate(
                PreparedGeometry const& queryPrepared,
                General3dGeometrySet const* queryGeneralSet,
                double chordTolerance,
                DgnElementId candElemId,
                uint64_t candModelId,
                size_t k,
                bool allowDefer,
                bool& outDeferred,
                bool& outHadCutoff,
                double& outUsedCutoff,
                InterruptCheck const& isInt,
                Utf8StringR err)
                {
                outDeferred = false;
                outHadCutoff = false;
                outUsedCutoff = -1.0;

                ElementGeometryMeta meta;
                if (!m_reader.ReadElementMetadata(candElemId, meta, err))
                    return err.empty(); // Skip non-geometric row if no error
                if (!meta.m_hasGeometryStream)
                    return true;

                static constexpr double kCutoffEps = 1e-12;
                SpatialRangeFilter rangeFilter;
                SpatialRangeFilter const* rangeFilterPtr = nullptr;
                bool* deferFlagPtr = nullptr;
                if (queryGeneralSet != nullptr)
                    {
                    if (m_results.size() == k)
                        {
                        outHadCutoff = true;
                        outUsedCutoff = m_results.back().m_distance + kCutoffEps;
                        rangeFilter = MakeSpatialRangeFilter(queryPrepared.m_value.m_bbox, outUsedCutoff);
                        rangeFilterPtr = &rangeFilter;
                        }
                    if (allowDefer)
                        deferFlagPtr = &outDeferred;
                    }

                GeometryQueryValue candVal;
                if (!m_reader.ReadElementGeometryValue(meta, candVal, isInt, err, rangeFilterPtr, deferFlagPtr, true))
                    {
                    if (outDeferred)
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
                    if (!PrepareGeneral3dGeometry(*candPrepared, chordTolerance, true, candGeneralSet, candHasMath, isInt, err))
                        return false;
                    if (!candHasMath || candGeneralSet == nullptr)
                        return true;
                    double const currentCutoff = (m_results.size() == k) ? (m_results.back().m_distance + kCutoffEps) : -1.0;
                    if (!ComputeGeneral3dDistance(*queryGeneralSet, *candGeneralSet, currentCutoff, dist, isInt, err))
                        return false;
                    }
                else
                    {
                    if (!Ogc3DDistance(queryPrepared, *candPrepared, dist, isInt, err))
                        return false;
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

                BeSQLite::EC::ECDbR db = m_reader.GetDb();
                if (db.IsInterrupted())
                    {
                    GetTable().SetError("Geometry query interrupted.");
                    return BE_SQLITE_INTERRUPT;
                    }

                if ((idxNum & 3) != 3 || argc < 2)
                    {
                    GetTable().SetError("GeomVLib.Nearest3d() requires (queryGeometry, k [, excludeElementId [, modelId [, chordTolerance]]]).");
                    return BE_SQLITE_ERROR;
                    }

                int argIdx = 0;
                m_inputQuery.Assign(argv[argIdx]);
                DbValue const& queryArg = argv[argIdx++];
                m_inputK.Assign(argv[argIdx]);
                DbValue const& kArg = argv[argIdx++];

                bool hasExclude = false;
                uint64_t excludeId = 0;
                if ((idxNum & 4) != 0 && argIdx < argc)
                    {
                    m_inputExcludeId.Assign(argv[argIdx]);
                    if (!argv[argIdx].IsNull())
                        {
                        if (argv[argIdx].GetValueType() != DbValueType::IntegerVal)
                            {
                            GetTable().SetError("GeomVLib.Nearest3d(): excludeElementId must be an integer ID or NULL.");
                            return BE_SQLITE_ERROR;
                            }
                        hasExclude = true;
                        excludeId = static_cast<uint64_t>(argv[argIdx].GetValueInt64());
                        }
                    ++argIdx;
                    }

                bool hasModel = false;
                uint64_t modelFilter = 0;
                if ((idxNum & 8) != 0 && argIdx < argc)
                    {
                    m_inputModelId.Assign(argv[argIdx]);
                    if (!argv[argIdx].IsNull())
                        {
                        if (argv[argIdx].GetValueType() != DbValueType::IntegerVal)
                            {
                            GetTable().SetError("GeomVLib.Nearest3d(): modelId must be an integer ID or NULL.");
                            return BE_SQLITE_ERROR;
                            }
                        hasModel = true;
                        modelFilter = static_cast<uint64_t>(argv[argIdx].GetValueInt64());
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
                            GetTable().SetError("GeomVLib.Nearest3d(): chordTolerance must be a finite positive number or NULL.");
                            return BE_SQLITE_ERROR;
                            }
                        hasChordTolerance = true;
                        }
                    ++argIdx;
                    }

                if (queryArg.IsNull() || kArg.IsNull())
                    return BE_SQLITE_OK;

                if (queryArg.GetValueType() != DbValueType::BlobVal)
                    {
                    GetTable().SetError("GeomVLib.Nearest3d(): queryGeometry must be a Geometry binary value.");
                    return BE_SQLITE_ERROR;
                    }

                if (kArg.GetValueType() != DbValueType::IntegerVal)
                    {
                    GetTable().SetError("GeomVLib.Nearest3d(): k must be a non-negative integer.");
                    return BE_SQLITE_ERROR;
                    }
                int64_t const kSigned = kArg.GetValueInt64();
                if (kSigned < 0 || static_cast<size_t>(kSigned) > kMaxCandidateRows)
                    {
                    GetTable().SetError("GeomVLib.Nearest3d(): k must be non-negative and within limits.");
                    return BE_SQLITE_ERROR;
                    }
                size_t const k = static_cast<size_t>(kSigned);

                Utf8String err;
                auto queryPrepared = PreparedGeometry::CreateFromBlob(queryArg.GetValueBlob(), queryArg.GetValueBytes(), err);
                if (queryPrepared == nullptr)
                    {
                    GetTable().SetError(err.c_str());
                    return BE_SQLITE_ERROR;
                    }

                GeometryQueryValue const& qv = queryPrepared->m_value;
                if (qv.m_frame.m_kind == FrameKind::UnframedOgc)
                    {
                    GetTable().SetError("GeomVLib.Nearest3d() requires a framed geometry value; associate a frame with iModel_in_frame(geom, frameId).");
                    return BE_SQLITE_ERROR;
                    }
                if (qv.m_frame.m_kind == FrameKind::ModelLocal2d)
                    {
                    GetTable().SetError("GeomVLib.Nearest3d() cannot search a 2D model frame.");
                    return BE_SQLITE_ERROR;
                    }

                auto isInt = MakeDbInterruptCheck(db);
                General3dGeometrySetPtr queryGeneralSet;
                if (hasChordTolerance)
                    {
                    if (!qv.m_isEmpty)
                        {
                        if (qv.m_coordDim == 2)
                            {
                            GetTable().SetError("GeomVLib.Nearest3d() requires 3D queryGeometry (2D OGC geometry has no Z coordinate).");
                            return BE_SQLITE_ERROR;
                            }
                        bool queryHasMath = false;
                        if (!PrepareGeneral3dGeometry(*queryPrepared, chordTolerance, true, queryGeneralSet, queryHasMath, isInt, err))
                            {
                            bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                            GetTable().SetError(err.c_str());
                            return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                            }
                        if (!queryHasMath || queryGeneralSet == nullptr)
                            {
                            GetTable().SetError("GeomVLib.Nearest3d() queryGeometry contains no mathematical 3D geometry.");
                            return BE_SQLITE_ERROR;
                            }
                        }
                    }
                else
                    {
                    // Upfront validation so non-OGC or 2D query geometries error deterministically even on empty models or k=0.
                    if (!ValidateOgc3dQueryGeometry(*queryPrepared, "GeomVLib.Nearest3d", isInt, err))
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
                static constexpr double kTieEps = 1e-12;
                size_t inspected = 0;
                bvector<DeferredCandidate> deferredCandidates;

                auto evalAndMaybeDefer = [&](DgnElementId candId, uint64_t candModelId, double lowerBound) -> bool
                    {
                    bool deferred = false;
                    bool hadCutoff = false;
                    double usedCutoff = -1.0;
                    if (!EvaluateCandidate(*queryPrepared, queryGeneralSet.get(), chordTolerance, candId, candModelId, k, queryGeneralSet != nullptr, deferred, hadCutoff, usedCutoff, isInt, err))
                        return false;
                    if (deferred)
                        {
                        deferredCandidates.push_back(DeferredCandidate{candId.GetValue(), candModelId, lowerBound, hadCutoff, usedCutoff, err});
                        err.clear();
                        }
                    return true;
                    };

                if (qv.m_frame.m_kind == FrameKind::Spatial3d)
                    {
                    // Step 1: Fold once-per-cursor cached nonindexed spatial elements into the top-k bound first.
                    bvector<NonIndexedSpatialElement> const* nonIndexed = nullptr;
                    bool const gotNonIndexed = hasModel
                        ? m_reader.GetNonIndexedSpatialElementsForModel(DgnModelId(modelFilter), nonIndexed, isInt, err)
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
                            if (hasExclude && elem.m_elementId.GetValue() == excludeId)
                                continue;
                            if (hasModel && elem.m_modelId.GetValue() != modelFilter)
                                continue;
                            if (++inspected > kMaxCandidateRows)
                                {
                                GetTable().SetError("GeomVLib.Nearest3d() exceeded candidate inspection limit.");
                                return BE_SQLITE_ERROR;
                                }
                            double lb = 0.0;
                            if (elem.m_hasRange && !elem.m_range.IsNull())
                                {
                                lb = BoxDistance3d(queryBox, elem.m_range);
                                if (m_results.size() == k && lb > m_results.back().m_distance + kTieEps)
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

                    // Step 2: Visit spatially indexed candidates in nondecreasing box lower-bound order.
                    // Returns 1 to continue, 0 to stop (no later candidate can improve the top-k), -1 on error.
                    auto visitIndexed = [&](uint64_t candId, uint64_t candModelId, double lowerBound) -> int
                        {
                        // Monotone stopping condition: no subsequent candidate can beat the k-th exact distance.
                        if (m_results.size() == k && lowerBound > m_results.back().m_distance + kTieEps)
                            return 0;
                        if (hasExclude && candId == excludeId)
                            return 1;
                        if (++inspected > kMaxCandidateRows)
                            {
                            err = "GeomVLib.Nearest3d() exceeded candidate inspection limit.";
                            return -1;
                            }
                        return evalAndMaybeDefer(DgnElementId(candId), candModelId, lowerBound) ? 1 : -1;
                        };
                    auto readEntryBox = [](BeSQLite::Statement& stmt) -> DRange3d
                        {
                        return DRange3d::From(
                            stmt.GetValueDouble(1), stmt.GetValueDouble(3), stmt.GetValueDouble(5),
                            stmt.GetValueDouble(2), stmt.GetValueDouble(4), stmt.GetValueDouble(6));
                        };
                    auto failStep = [&](BeSQLite::Statement& stmt, DbResult step) -> DbResult
                        {
                        stmt.Reset();
                        stmt.ClearBindings();
                        bool const interrupted = (step == BE_SQLITE_INTERRUPT) || db.IsInterrupted() || err.ContainsI("interrupted");
                        GetTable().SetError(!err.empty() ? err.c_str() : interrupted ? "Geometry query interrupted." : "Error stepping R-tree nearest query.");
                        return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                        };

                    bool smallModel = false;
                    if (hasModel && !IsSmallModel(db, modelFilter, smallModel, err))
                        {
                        GetTable().SetError(err.c_str());
                        return db.IsInterrupted() ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                        }

                    if (smallModel)
                        {
                        // Small model: read its indexed boxes via the ModelId index, then visit in lower-bound order.
                        if (!m_modelSpatialStmt.IsPrepared()
                            && m_modelSpatialStmt.Prepare(db,
                                "SELECT r.ElementId, r.MinX, r.MaxX, r.MinY, r.MaxY, r.MinZ, r.MaxZ, e.ModelId"
                                " FROM bis_Element e CROSS JOIN dgn_SpatialIndex r ON r.ElementId = e.Id"
                                " WHERE e.ModelId = ?") != BE_SQLITE_OK)
                            {
                            GetTable().SetError("Failed to prepare model-scoped nearest query.");
                            return BE_SQLITE_ERROR;
                            }
                        struct IndexedCandidate { double m_lowerBound; uint64_t m_elementId; uint64_t m_modelId; };
                        bvector<IndexedCandidate> modelCandidates;
                        m_modelSpatialStmt.Reset();
                        m_modelSpatialStmt.ClearBindings();
                        m_modelSpatialStmt.BindUInt64(1, modelFilter);
                        DbResult step = BE_SQLITE_OK;
                        while ((step = m_modelSpatialStmt.Step()) == BE_SQLITE_ROW)
                            {
                            if (isInt())
                                return failStep(m_modelSpatialStmt, BE_SQLITE_INTERRUPT);
                            modelCandidates.push_back({BoxDistance3d(queryBox, readEntryBox(m_modelSpatialStmt)),
                                m_modelSpatialStmt.GetValueUInt64(0), m_modelSpatialStmt.GetValueUInt64(7)});
                            }
                        if (step != BE_SQLITE_DONE)
                            return failStep(m_modelSpatialStmt, step);
                        m_modelSpatialStmt.Reset();
                        m_modelSpatialStmt.ClearBindings();

                        std::sort(modelCandidates.begin(), modelCandidates.end(),
                            [](IndexedCandidate const& x, IndexedCandidate const& y)
                                {return x.m_lowerBound < y.m_lowerBound || (x.m_lowerBound == y.m_lowerBound && x.m_elementId < y.m_elementId);});
                        for (IndexedCandidate const& cand : modelCandidates)
                            {
                            if (isInt())
                                {
                                GetTable().SetError("Geometry query interrupted.");
                                return BE_SQLITE_INTERRUPT;
                                }
                            int const visit = visitIndexed(cand.m_elementId, cand.m_modelId, cand.m_lowerBound);
                            if (visit == 0)
                                break;
                            if (visit < 0)
                                {
                                bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                                GetTable().SetError(err.c_str());
                                return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                                }
                            }
                        }
                    else
                        {
                        // Best-first score-ordered R-tree traversal.
                        // CROSS JOIN forces SQLite to drive from dgn_SpatialIndex in nondecreasing m_score order.
                        BeSQLite::Statement& stmt = hasModel ? m_rtreeDistModelStmt : m_rtreeDistStmt;
                        if (!stmt.IsPrepared())
                            {
                            Utf8String sql("SELECT r.ElementId, r.MinX, r.MaxX, r.MinY, r.MaxY, r.MinZ, r.MaxZ, e.ModelId"
                                           " FROM dgn_SpatialIndex r CROSS JOIN bis_Element e ON e.Id = r.ElementId"
                                           " WHERE r.ElementId MATCH iModel_spatial_distance_aabb(?)");
                            if (hasModel)
                                sql.append(" AND e.ModelId = ?");
                            DbResult rc = stmt.Prepare(db, sql.c_str());
                            if (rc != BE_SQLITE_OK)
                                {
                                GetTable().SetError("Failed to prepare score-ordered R-tree nearest query.");
                                return rc;
                                }
                            }
                        stmt.Reset();
                        stmt.ClearBindings();
                        stmt.BindBlob(1, &queryBox, static_cast<int>(sizeof(DRange3d)), BeSQLite::Statement::MakeCopy::Yes);
                        if (hasModel)
                            stmt.BindUInt64(2, modelFilter);

                        DbResult step = BE_SQLITE_OK;
                        while ((step = stmt.Step()) == BE_SQLITE_ROW)
                            {
                            if (isInt())
                                return failStep(stmt, BE_SQLITE_INTERRUPT);
                            int const visit = visitIndexed(stmt.GetValueUInt64(0), stmt.GetValueUInt64(7), BoxDistance3d(queryBox, readEntryBox(stmt)));
                            if (visit == 0)
                                break;
                            if (visit < 0)
                                return failStep(stmt, BE_SQLITE_ERROR);
                            }
                        if (step != BE_SQLITE_DONE && step != BE_SQLITE_ROW)
                            return failStep(stmt, step);
                        stmt.Reset();
                        stmt.ClearBindings();
                        }
                    }
                else if (qv.m_frame.m_kind == FrameKind::ModelLocal3d)
                    {
                    if (hasModel && modelFilter != qv.m_frame.m_modelId)
                        return BE_SQLITE_OK;

                    if (!m_modelLocal3dStmt.IsPrepared())
                        {
                        DbResult rc = m_modelLocal3dStmt.Prepare(db,
                            "SELECT e.Id, e.ModelId,"
                            " g.Origin_X, g.Origin_Y, g.Origin_Z, g.Yaw, g.Pitch, g.Roll,"
                            " g.BBoxLow_X, g.BBoxLow_Y, g.BBoxLow_Z, g.BBoxHigh_X, g.BBoxHigh_Y, g.BBoxHigh_Z"
                            " FROM bis_Element e JOIN bis_GeometricElement3d g ON g.ElementId = e.Id"
                            " WHERE e.ModelId = ? AND g.GeometryStream IS NOT NULL");
                        if (rc != BE_SQLITE_OK)
                            {
                            GetTable().SetError("Failed to prepare model-local 3D nearest query.");
                            return rc;
                            }
                        }
                    m_modelLocal3dStmt.Reset();
                    m_modelLocal3dStmt.ClearBindings();
                    m_modelLocal3dStmt.BindUInt64(1, qv.m_frame.m_modelId);

                    DbResult step = BE_SQLITE_OK;
                    while ((step = m_modelLocal3dStmt.Step()) == BE_SQLITE_ROW)
                        {
                        if (isInt())
                            {
                            m_modelLocal3dStmt.Reset();
                            m_modelLocal3dStmt.ClearBindings();
                            GetTable().SetError("Geometry query interrupted.");
                            return BE_SQLITE_INTERRUPT;
                            }
                        if (++inspected > kMaxCandidateRows)
                            {
                            m_modelLocal3dStmt.Reset();
                            m_modelLocal3dStmt.ClearBindings();
                            GetTable().SetError("GeomVLib.Nearest3d() exceeded candidate inspection limit.");
                            return BE_SQLITE_ERROR;
                            }

                        uint64_t const candId = m_modelLocal3dStmt.GetValueUInt64(0);
                        uint64_t const candModelId = m_modelLocal3dStmt.GetValueUInt64(1);
                        if (hasExclude && candId == excludeId)
                            continue;

                        double lb = 0.0;
                        if (!m_modelLocal3dStmt.IsColumnNull(2) && !m_modelLocal3dStmt.IsColumnNull(8))
                            {
                            DPoint3d origin = DPoint3d::From(
                                m_modelLocal3dStmt.GetValueDouble(2),
                                m_modelLocal3dStmt.GetValueDouble(3),
                                m_modelLocal3dStmt.GetValueDouble(4));
                            YawPitchRollAngles angles = YawPitchRollAngles::FromDegrees(
                                m_modelLocal3dStmt.GetValueDouble(5),
                                m_modelLocal3dStmt.GetValueDouble(6),
                                m_modelLocal3dStmt.GetValueDouble(7));
                            ElementAlignedBox3d localBox(
                                m_modelLocal3dStmt.GetValueDouble(8),
                                m_modelLocal3dStmt.GetValueDouble(9),
                                m_modelLocal3dStmt.GetValueDouble(10),
                                m_modelLocal3dStmt.GetValueDouble(11),
                                m_modelLocal3dStmt.GetValueDouble(12),
                                m_modelLocal3dStmt.GetValueDouble(13));
                            Placement3d placement(origin, angles, localBox);
                            AxisAlignedBox3d elemRange = placement.CalculateRange();
                            if (!elemRange.IsNull())
                                {
                                lb = BoxDistance3d(queryBox, elemRange);
                                if (m_results.size() == k && lb > m_results.back().m_distance + kTieEps)
                                    continue;
                                }
                            }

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

                // Step 3: Evaluate deferred high-entry/high-part candidates using the tightest top-k cutoff
                // established by all other elements, pruning far parts/primitives by BBox before decode.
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
                        double const nowCutoff = hasNowCutoff ? (m_results.back().m_distance + kTieEps) : -1.0;
                        if (hasNowCutoff && def.m_lowerBound > nowCutoff)
                            continue;
                        if (!hasNowCutoff || (def.m_hadFailedCutoff && nowCutoff >= def.m_failedCutoff))
                            {
                            GetTable().SetError(def.m_budgetError.c_str());
                            return BE_SQLITE_ERROR;
                            }

                        bool unusedDeferred = false;
                        bool unusedHadCutoff = false;
                        double unusedUsedCutoff = -1.0;
                        err.clear();
                        if (!EvaluateCandidate(*queryPrepared, queryGeneralSet.get(), chordTolerance, DgnElementId(def.m_elementId), def.m_modelId, k, false, unusedDeferred, unusedHadCutoff, unusedUsedCutoff, isInt, err))
                            {
                            bool const interrupted = db.IsInterrupted() || err.ContainsI("interrupted");
                            GetTable().SetError(err.c_str());
                            return interrupted ? BE_SQLITE_INTERRUPT : BE_SQLITE_ERROR;
                            }
                        }
                    }

                std::sort(m_results.begin(), m_results.end());
                return BE_SQLITE_OK;
                }

            DbResult GetColumn(int i, Context& ctx) final
                {
                NearestResult const& r = m_results[m_index];
                switch (static_cast<Columns>(i))
                    {
                    case Columns::ElementId:
                        ctx.SetResultInt64(static_cast<int64_t>(r.m_elementId));
                        return BE_SQLITE_OK;
                    case Columns::ModelId:
                        ctx.SetResultInt64(static_cast<int64_t>(r.m_modelId));
                        return BE_SQLITE_OK;
                    case Columns::Distance:
                        ctx.SetResultDouble(r.m_distance);
                        return BE_SQLITE_OK;
                    case Columns::InputQuery:
                        m_inputQuery.Emit(ctx);
                        return BE_SQLITE_OK;
                    case Columns::InputK:
                        m_inputK.Emit(ctx);
                        return BE_SQLITE_OK;
                    case Columns::InputExcludeElementId:
                        m_inputExcludeId.Emit(ctx);
                        return BE_SQLITE_OK;
                    case Columns::InputModelId:
                        m_inputModelId.Emit(ctx);
                        return BE_SQLITE_OK;
                    case Columns::InputChordTolerance:
                        m_inputChordTolerance.Emit(ctx);
                        return BE_SQLITE_OK;
                    }
                ctx.SetResultNull();
                return BE_SQLITE_OK;
                }
        };

        explicit Table(Nearest3dModule& module) : ECDbVirtualTable(module) {}

        DbResult Open(DbCursor*& cur) override
            {
            cur = new Cursor(*this);
            return BE_SQLITE_OK;
            }

        DbResult BestIndex(IndexInfo& indexInfo) final
            {
            int queryIdx = -1;
            int kIdx = -1;
            int excludeIdx = -1;
            int modelIdx = -1;
            int chordTolIdx = -1;

            for (int i = 0; i < indexInfo.GetConstraintCount(); ++i)
                {
                auto pConstraint = indexInfo.GetConstraint(i);
                if (pConstraint->GetOp() != IndexInfo::Operator::EQ)
                    continue;
                int const col = pConstraint->GetColumn();
                bool const isHiddenArg = col == static_cast<int>(Cursor::Columns::InputQuery)
                    || col == static_cast<int>(Cursor::Columns::InputK)
                    || col == static_cast<int>(Cursor::Columns::InputExcludeElementId)
                    || col == static_cast<int>(Cursor::Columns::InputModelId)
                    || col == static_cast<int>(Cursor::Columns::InputChordTolerance);
                if (!pConstraint->IsUsable())
                    {
                    // Never drop an unusable EQ on a hidden TVF argument; force SQLite to pick
                    // a join order where all supplied TVF arguments are bound before Filter().
                    if (isHiddenArg)
                        return BE_SQLITE_CONSTRAINT;
                    continue;
                    }
                if (col == static_cast<int>(Cursor::Columns::InputQuery) && queryIdx < 0)
                    queryIdx = i;
                else if (col == static_cast<int>(Cursor::Columns::InputK) && kIdx < 0)
                    kIdx = i;
                else if (col == static_cast<int>(Cursor::Columns::InputExcludeElementId) && excludeIdx < 0)
                    excludeIdx = i;
                else if (col == static_cast<int>(Cursor::Columns::InputModelId) && modelIdx < 0)
                    modelIdx = i;
                else if (col == static_cast<int>(Cursor::Columns::InputChordTolerance) && chordTolIdx < 0)
                    chordTolIdx = i;
                }

            if (queryIdx < 0 || kIdx < 0)
                return BE_SQLITE_CONSTRAINT;

            int idxNum = 1 | 2;
            int nArg = 0;
            indexInfo.GetConstraintUsage(queryIdx)->SetArgvIndex(++nArg);
            indexInfo.GetConstraintUsage(queryIdx)->SetOmit(true);
            indexInfo.GetConstraintUsage(kIdx)->SetArgvIndex(++nArg);
            indexInfo.GetConstraintUsage(kIdx)->SetOmit(true);

            if (excludeIdx >= 0)
                {
                idxNum |= 4;
                indexInfo.GetConstraintUsage(excludeIdx)->SetArgvIndex(++nArg);
                indexInfo.GetConstraintUsage(excludeIdx)->SetOmit(true);
                }
            if (modelIdx >= 0)
                {
                idxNum |= 8;
                indexInfo.GetConstraintUsage(modelIdx)->SetArgvIndex(++nArg);
                indexInfo.GetConstraintUsage(modelIdx)->SetOmit(true);
                }
            if (chordTolIdx >= 0)
                {
                idxNum |= 16;
                indexInfo.GetConstraintUsage(chordTolIdx)->SetArgvIndex(++nArg);
                indexInfo.GetConstraintUsage(chordTolIdx)->SetOmit(true);
                }

            // Results are always emitted in (Distance ASC, ElementId ASC) order.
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

    explicit Nearest3dModule(BeSQLite::EC::ECDbR db)
        : GeometryQueryModuleBase(
            db,
            NAME,
            "CREATE TABLE x(ElementId, ModelId, Distance, InputQuery HIDDEN, InputK HIDDEN, InputExcludeElementId HIDDEN, InputModelId HIDDEN, InputChordTolerance HIDDEN)",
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
    recordErr(RegisterModule<CapabilitiesModule>(db, sharedNonIndexedCache));
    return firstErr;
    }

} // namespace GeometryQuery

END_BENTLEY_DGN_NAMESPACE
