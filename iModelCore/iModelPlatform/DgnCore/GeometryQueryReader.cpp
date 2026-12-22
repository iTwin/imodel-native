/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include "DgnPlatformInternal.h"
#include "GeometryQueryReader.h"
#include "GeometryQueryOps.h"
#include <cctype>
#include <cmath>

BEGIN_BENTLEY_DGN_NAMESPACE

namespace GeometryQuery {

namespace {

static bool IsSafeSqlIdentifier(Utf8CP name)
    {
    if (name == nullptr || name[0] == '\0')
        return false;
    for (Utf8CP p = name; *p != '\0'; ++p)
        {
        unsigned char const ch = static_cast<unsigned char>(*p);
        if (!(std::isalnum(ch) || ch == '_'))
            return false;
        }
    return true;
    }

static bool CaptureDbMutationStamp(BeSQLite::EC::ECDbR db, DbMutationStamp& outStamp)
    {
    uint32_t dataVersion = 0;
    if (db.GetFileDataVersion(dataVersion) != BE_SQLITE_OK)
        return false;
    outStamp.m_fileDataVersion = dataVersion;
    outStamp.m_totalModifiedRows = db.GetTotalModifiedRowCount64();
    outStamp.m_localMutationEpoch = db.GetLocalMutationEpoch();
    return true;
    }

static bool ApplyPlacement(IGeometryR geom, TransformCR transform, bool is2d, GeometryEntry& entry, Utf8StringR err)
    {
    if ((!transform.IsIdentity() && !geom.TryTransformInPlace(transform)) || (is2d && !geom.TryTransformInPlace(FlattenXYTransform())))
        {
        err = "Failed to apply element/part placement transform to geometry primitive.";
        return false;
        }

    DRange3d range;
    if (geom.TryGetRange(range) && !range.IsNull())
        {
        if (is2d)
            {
            range.low.z = 0.0;
            range.high.z = 0.0;
            }
        entry.m_subRange = range;
        entry.m_hasSubRange = true;
        }
    return true;
    }

static bool ClassifyAndPackIGeometry(
    IGeometryPtr geom,
    TransformCR transform,
    bool is2d,
    bool deferPayloadSerialization,
    GeometryEntry& entry,
    Utf8StringR err)
    {
    if (!geom.IsValid())
        {
        err = "Decoded geometry primitive is null.";
        return false;
        }
    if (!ApplyPlacement(*geom, transform, is2d, entry, err))
        return false;

    switch (geom->GetGeometryType())
        {
        case IGeometry::GeometryType::CurvePrimitive:
            {
            auto cp = geom->GetAsICurvePrimitive();
            DPoint3d pt;
            if (cp.IsValid() && TryExtractSinglePoint(*cp, pt))
                {
                entry.m_kind = EntryKind::Point;
                entry.m_ogcType = OgcType::Point;
                }
            else if (cp.IsValid() && (cp->GetCurvePrimitiveType() == ICurvePrimitive::CURVE_PRIMITIVE_TYPE_Line
                || cp->GetCurvePrimitiveType() == ICurvePrimitive::CURVE_PRIMITIVE_TYPE_LineString))
                {
                entry.m_kind = EntryKind::LineString;
                entry.m_ogcType = OgcType::LineString;
                }
            else if (cp.IsValid() && cp->GetCurvePrimitiveType() == ICurvePrimitive::CURVE_PRIMITIVE_TYPE_PointString)
                {
                entry.m_kind = EntryKind::MultiPoint;
                entry.m_ogcType = OgcType::MultiPoint;
                }
            else
                {
                entry.m_kind = EntryKind::CurvePrimitive;
                entry.m_ogcType = OgcType::None;
                }
            break;
            }

        case IGeometry::GeometryType::CurveVector:
            {
            auto cv = geom->GetAsCurveVector();
            if (cv.IsValid() && IsLinearCurveVector(*cv))
                {
                if (cv->IsOpenPath())
                    {
                    entry.m_kind = EntryKind::LineString;
                    entry.m_ogcType = OgcType::LineString;
                    }
                else if (IsSingleOgcPolygonCurveVector(*cv))
                    {
                    entry.m_kind = EntryKind::Polygon;
                    entry.m_ogcType = OgcType::Polygon;
                    }
                else
                    {
                    entry.m_kind = EntryKind::CurveVector;
                    OgcType inferredOgc = OgcType::None;
                    if (InferLinearCurveVectorOgcType(*cv, inferredOgc))
                        entry.m_ogcType = inferredOgc;
                    else
                        entry.m_ogcType = OgcType::None;
                    }
                }
            else
                {
                entry.m_kind = EntryKind::CurveVector;
                entry.m_ogcType = OgcType::None;
                }
            break;
            }

        case IGeometry::GeometryType::SolidPrimitive:
            entry.m_kind = EntryKind::SolidPrimitive;
            entry.m_ogcType = OgcType::None;
            break;

        case IGeometry::GeometryType::Polyface:
            entry.m_kind = EntryKind::Polyface;
            entry.m_ogcType = OgcType::None;
            break;

        case IGeometry::GeometryType::BsplineSurface:
            entry.m_kind = EntryKind::BsplineSurface;
            entry.m_ogcType = OgcType::None;
            break;

        default:
            err = "Unsupported IGeometry primitive type in GeometryStream.";
            return false;
        }

    entry.m_liveGeom = geom;
    if (!deferPayloadSerialization)
        {
        BentleyGeometryFlatBuffer::GeometryToBytes(*geom, entry.m_payload);
        if (entry.m_payload.empty())
            {
            err = "Failed to serialize geometry entry to FlatBuffer.";
            return false;
            }
        }
    return true;
    }

} // anonymous namespace

//=======================================================================================
// GeometryStreamCursorReader
//=======================================================================================
bool GeometryStreamCursorReader::TransformEntry(GeometryEntry& entry, TransformCR transform, bool is2d, Utf8StringR err)
    {
    if (transform.IsIdentity() && !is2d)
        return true;
    if (entry.m_hasSubRange)
        {
        DRange3d const localRange = entry.m_subRange;
        entry.m_hasSubRange = TransformRange3d(transform, localRange, entry.m_subRange);
        if (entry.m_hasSubRange && is2d)
            entry.m_subRange.low.z = entry.m_subRange.high.z = 0.0;
        }
    if (!entry.m_liveGeom.IsValid())
        {
        entry.m_transform = Transform::FromProduct(transform, entry.m_transform);
        return true;
        }
    // The decoded geometry may belong to a shared part definition.
    entry.m_liveGeom = entry.m_liveGeom->Clone();
    if (!entry.m_liveGeom.IsValid())
        {
        err = "Failed to clone GeometryEntries primitive.";
        return false;
        }
    entry.m_payload.clear();
    return ApplyPlacement(*entry.m_liveGeom, transform, is2d, entry, err);
    }

void GeometryStreamCursorReader::Reset()
    {
    m_elem3dMetaStmt.Finalize();
    m_elem3dStreamStmt.Finalize();
    m_elem2dMetaStmt.Finalize();
    m_elem2dStreamStmt.Finalize();
    m_partStmt.Finalize();
    m_partBBoxStmt.Finalize();
    m_geometryPartClassId.Invalidate();
    m_geometryPartClassIds.clear();
    m_modelIndexProbe.Finalize();
    m_categoryIndexProbe.Finalize();
    m_nonIndexedByModelStmt.Finalize();
    m_hasCursorStamp = false;
    m_cursorStamp = DbMutationStamp();
    m_spatialModelsLoaded = false;
    m_spatialModelsHolder.reset();
    m_nonIndexedLoaded = false;
    m_nonIndexedElementsHolder.reset();
    m_bufferedIndexes.clear();
    m_bufferedCategories.clear();
    m_nonIndexedByModel.clear();
    m_nonIndexedByModelTotal = 0;
    m_partCache.clear();
    m_partLru.clear();
    m_partCacheBytes = 0;
    m_partBBoxCache.clear();
    m_streamDecodesCount = 0;
    m_partCacheHits = 0;
    }

bool GeometryStreamCursorReader::SyncCursorMutationStamp()
    {
    DbMutationStamp now;
    if (!CaptureDbMutationStamp(m_db, now))
        return false;

    if (m_hasCursorStamp && m_cursorStamp != now)
        {
        m_spatialModelsLoaded = false;
        m_spatialModelsHolder.reset();
        m_nonIndexedLoaded = false;
        m_nonIndexedElementsHolder.reset();
        m_bufferedIndexes.clear();
        m_bufferedCategories.clear();
        m_nonIndexedByModel.clear();
        m_nonIndexedByModelTotal = 0;
        m_partCache.clear();
        m_partLru.clear();
        m_partCacheBytes = 0;
        m_partBBoxCache.clear();
        }
    m_cursorStamp = now;
    m_hasCursorStamp = true;
    return true;
    }

bool GeometryStreamCursorReader::EnsureSpatialModelsLoaded(Utf8StringR err)
    {
    bool const hasStamp = SyncCursorMutationStamp();
    if (m_spatialModelsLoaded && m_spatialModelsHolder != nullptr)
        return true;

    DbMutationStamp const stampBefore = m_cursorStamp;
    if (hasStamp && m_sharedNonIndexedCache != nullptr)
        {
        std::lock_guard<std::mutex> lock(m_sharedNonIndexedCache->m_mutex);
        if (m_sharedNonIndexedCache->m_spatialModelsValid
            && m_sharedNonIndexedCache->m_stamp == stampBefore
            && m_sharedNonIndexedCache->m_models3d != nullptr)
            {
            m_spatialModelsHolder = m_sharedNonIndexedCache->m_models3d;
            m_spatialModelsLoaded = true;
            return true;
            }
        }

    auto loadedModels = std::make_shared<SharedNonIndexedSpatialCache::Models3d>();

    // 1. Collect all ECClassIds deriving from BisCore.GeometricModel3d using raw SQLite
    //    metadata tables (never ECSqlStatement, to avoid ECDb::Impl::m_mutex re-entrancy).
    std::unordered_set<uint64_t> geomModel3dClasses;
    {
    BeSQLite::Statement hierarchyStmt;
    DbResult rc = hierarchyStmt.Prepare(m_db,
        "SELECT ch.ClassId"
        " FROM ec_cache_ClassHierarchy ch"
        " JOIN ec_Class bc ON bc.Id = ch.BaseClassId"
        " JOIN ec_Schema bs ON bs.Id = bc.SchemaId"
        " WHERE bs.Name = 'BisCore' AND bc.Name = 'GeometricModel3d'");
    if (rc != BE_SQLITE_OK)
        {
        err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
            ? "Geometry query interrupted while resolving BisCore.GeometricModel3d classes."
            : "Failed to prepare BisCore.GeometricModel3d class hierarchy query.";
        return false;
        }
    while ((rc = hierarchyStmt.Step()) == BE_SQLITE_ROW)
        geomModel3dClasses.insert(hierarchyStmt.GetValueUInt64(0));
    if (rc != BE_SQLITE_DONE)
        {
        err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
            ? "Geometry query interrupted while reading BisCore.GeometricModel3d classes."
            : "Database error reading BisCore.GeometricModel3d class hierarchy.";
        return false;
        }
    }

    if (geomModel3dClasses.empty())
        {
        m_spatialModelsHolder = loadedModels;
        m_spatialModelsLoaded = true;
        return true;
        }

    // 2. Discover physical SQLite column mapping(s) for GeometricModel3d.IsNotSpatiallyLocated.
    //    Pre-BisCore 1.0.8 iModels have no IsNotSpatiallyLocated property and return 0 rows cleanly.
    struct ExtraJoinTable
        {
        Utf8String m_tableName;
        Utf8String m_pkColumn;
        Utf8String m_alias;
        };
    bvector<ExtraJoinTable> extraTables;
    std::unordered_map<std::string, Utf8String> tableAliasByName;
    tableAliasByName.emplace("bis_Model", "m");

    bvector<Utf8String> extraSelectExprs;
    std::unordered_map<std::string, int> exprIndexByKey;
    std::unordered_map<uint64_t, int> notSpatialColIdxByClass;

    {
    BeSQLite::Statement propMapStmt;
    DbResult rc = propMapStmt.Prepare(m_db,
        "SELECT pm.ClassId, t.Name, c.Name,"
        " (SELECT pk.Name FROM ec_Column pk WHERE pk.TableId = t.Id AND pk.OrdinalInPrimaryKey IS NOT NULL"
        "  ORDER BY pk.OrdinalInPrimaryKey ASC LIMIT 1)"
        " FROM ec_PropertyMap pm"
        " JOIN ec_cache_ClassHierarchy ch ON ch.ClassId = pm.ClassId"
        " JOIN ec_Class bc ON bc.Id = ch.BaseClassId"
        " JOIN ec_Schema bs ON bs.Id = bc.SchemaId"
        " JOIN ec_PropertyPath pp ON pp.Id = pm.PropertyPathId"
        " JOIN ec_Property p ON p.Id = pp.RootPropertyId"
        " JOIN ec_Column c ON c.Id = pm.ColumnId"
        " JOIN ec_Table t ON t.Id = c.TableId"
        " WHERE bs.Name = 'BisCore' AND bc.Name = 'GeometricModel3d'"
        "   AND p.Name = 'IsNotSpatiallyLocated'"
        "   AND pp.AccessString = 'IsNotSpatiallyLocated'"
        "   AND c.IsVirtual = 0");
    if (rc != BE_SQLITE_OK)
        {
        err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
            ? "Geometry query interrupted while resolving IsNotSpatiallyLocated mapping."
            : "Failed to prepare IsNotSpatiallyLocated property mapping query.";
        return false;
        }
    while ((rc = propMapStmt.Step()) == BE_SQLITE_ROW)
        {
        uint64_t const classId = propMapStmt.GetValueUInt64(0);
        Utf8CP const tableName = propMapStmt.GetValueText(1);
        Utf8CP const colName = propMapStmt.GetValueText(2);
        Utf8CP const pkName = propMapStmt.IsColumnNull(3) ? nullptr : propMapStmt.GetValueText(3);
        if (!IsSafeSqlIdentifier(tableName) || !IsSafeSqlIdentifier(colName))
            {
            err = "Unexpected SQLite identifier in BisCore.GeometricModel3d property mapping.";
            return false;
            }

        Utf8String alias;
        auto aliasIt = tableAliasByName.find(tableName);
        if (aliasIt != tableAliasByName.end())
            {
            alias = aliasIt->second;
            }
        else
            {
            if (!IsSafeSqlIdentifier(pkName))
                {
                err = "Missing primary key column for overflow/joined BisCore.Model table.";
                return false;
                }
            alias.Sprintf("j%zu", extraTables.size());
            extraTables.push_back(ExtraJoinTable{tableName, pkName, alias});
            tableAliasByName.emplace(tableName, alias);
            }

        std::string key = std::string(tableName) + "." + colName;
        int colIdx = 0;
        auto exprIt = exprIndexByKey.find(key);
        if (exprIt != exprIndexByKey.end())
            {
            colIdx = exprIt->second;
            }
        else
            {
            colIdx = 3 + static_cast<int>(extraSelectExprs.size());
            extraSelectExprs.push_back(Utf8PrintfString("%s.[%s]", alias.c_str(), colName));
            exprIndexByKey.emplace(std::move(key), colIdx);
            }
        notSpatialColIdxByClass[classId] = colIdx;
        }
    if (rc != BE_SQLITE_DONE)
        {
        err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
            ? "Geometry query interrupted while reading IsNotSpatiallyLocated mapping."
            : "Database error reading IsNotSpatiallyLocated property mapping.";
        return false;
        }
    }

    // 3. Scan bis_Model (plus any overflow/joined table) to classify spatially-located 3D models.
    Utf8String sql("SELECT m.Id, m.ECClassId, m.IsTemplate");
    for (Utf8StringCR expr : extraSelectExprs)
        {
        sql.append(", ");
        sql.append(expr);
        }
    sql.append(" FROM bis_Model m");
    for (ExtraJoinTable const& jt : extraTables)
        sql.append(Utf8PrintfString(" LEFT JOIN [%s] %s ON %s.[%s] = m.Id", jt.m_tableName.c_str(), jt.m_alias.c_str(), jt.m_alias.c_str(), jt.m_pkColumn.c_str()));

    BeSQLite::Statement modelStmt;
    DbResult rc = modelStmt.Prepare(m_db, sql.c_str());
    if (rc != BE_SQLITE_OK)
        {
        err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
            ? "Geometry query interrupted while preparing spatial model scan."
            : "Failed to prepare spatial model classification query.";
        return false;
        }

    while ((rc = modelStmt.Step()) == BE_SQLITE_ROW)
        {
        uint64_t const classId = modelStmt.GetValueUInt64(1);
        if (geomModel3dClasses.find(classId) == geomModel3dClasses.end())
            continue;

        DgnModelId const modelId = modelStmt.GetValueId<DgnModelId>(0);
        bool const isTemplate = !modelStmt.IsColumnNull(2) && (modelStmt.GetValueInt(2) != 0);
        bool isNotSpatial = false;
        auto colIt = notSpatialColIdxByClass.find(classId);
        if (colIt != notSpatialColIdxByClass.end())
            isNotSpatial = !modelStmt.IsColumnNull(colIt->second) && (modelStmt.GetValueInt(colIt->second) != 0);

        if (modelId.IsValid())
            (isTemplate || isNotSpatial ? loadedModels->m_local : loadedModels->m_spatial).insert(modelId.GetValue());
        }

    if (rc != BE_SQLITE_DONE)
        {
        err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
            ? "Geometry query interrupted while classifying spatial models."
            : "Database error classifying spatial models.";
        return false;
        }

    m_spatialModelsHolder = loadedModels;
    m_spatialModelsLoaded = true;
    if (hasStamp && m_sharedNonIndexedCache != nullptr)
        {
        DbMutationStamp stampAfter;
        if (CaptureDbMutationStamp(m_db, stampAfter) && stampAfter == stampBefore)
            {
            std::lock_guard<std::mutex> lock(m_sharedNonIndexedCache->m_mutex);
            if (m_sharedNonIndexedCache->m_stamp != stampAfter)
                {
                m_sharedNonIndexedCache->m_stamp = stampAfter;
                m_sharedNonIndexedCache->m_elementsValid = false;
                m_sharedNonIndexedCache->m_elements.reset();
                }
            m_sharedNonIndexedCache->m_models3d = loadedModels;
            m_sharedNonIndexedCache->m_spatialModelsValid = true;
            }
        }
    return true;
    }

bool GeometryStreamCursorReader::IsModelSpatiallyLocated(DgnModelId modelId, Utf8StringR err)
    {
    if (!modelId.IsValid())
        return false;
    if (!EnsureSpatialModelsLoaded(err))
        return false;
    return m_spatialModelsHolder->m_spatial.count(modelId.GetValue()) != 0;
    }

bool GeometryStreamCursorReader::ValidateModelLocal3d(GeometryFrame const& frame, Utf8StringR err)
    {
    if (frame.m_kind != FrameKind::ModelLocal3d)
        return true;
    if (!EnsureSpatialModelsLoaded(err))
        return false;
    if (m_spatialModelsHolder->m_local.count(frame.m_modelId) != 0)
        return true;
    err.Sprintf("Frame '%s' requires an existing non-spatial GeometricModel3d.", frame.ToFrameIdString().c_str());
    return false;
    }

bool GeometryStreamCursorReader::EnsureElem3dMetaStmt(Utf8StringR err)
    {
    if (m_elem3dMetaStmt.IsPrepared())
        return true;
    DbResult rc = m_elem3dMetaStmt.Prepare(m_db,
        "SELECT e.ModelId, g.CategoryId, g.InSpatialIndex,"
        " g.Origin_X, g.Origin_Y, g.Origin_Z, g.Yaw, g.Pitch, g.Roll,"
        " g.BBoxLow_X, g.BBoxLow_Y, g.BBoxLow_Z, g.BBoxHigh_X, g.BBoxHigh_Y, g.BBoxHigh_Z,"
        " (g.GeometryStream IS NOT NULL), e.ECClassId"
        " FROM bis_Element e"
        " JOIN bis_GeometricElement3d g ON g.ElementId = e.Id"
        " WHERE e.Id = ?");
    if (rc != BE_SQLITE_OK)
        {
        err = "Failed to prepare 3D geometric element metadata statement.";
        return false;
        }
    return true;
    }

bool GeometryStreamCursorReader::EnsureElem3dStreamStmt(Utf8StringR err)
    {
    if (m_elem3dStreamStmt.IsPrepared())
        return true;
    DbResult rc = m_elem3dStreamStmt.Prepare(m_db,
        "SELECT GeometryStream FROM bis_GeometricElement3d WHERE ElementId = ?");
    if (rc != BE_SQLITE_OK)
        {
        err = "Failed to prepare 3D GeometryStream read statement.";
        return false;
        }
    return true;
    }

bool GeometryStreamCursorReader::EnsureElem2dMetaStmt(Utf8StringR err)
    {
    if (m_elem2dMetaStmt.IsPrepared())
        return true;
    DbResult rc = m_elem2dMetaStmt.Prepare(m_db,
        "SELECT e.ModelId, g.CategoryId,"
        " g.Origin_X, g.Origin_Y, g.Rotation,"
        " g.BBoxLow_X, g.BBoxLow_Y, g.BBoxHigh_X, g.BBoxHigh_Y,"
        " (g.GeometryStream IS NOT NULL), e.ECClassId"
        " FROM bis_Element e"
        " JOIN bis_GeometricElement2d g ON g.ElementId = e.Id"
        " WHERE e.Id = ?");
    if (rc != BE_SQLITE_OK)
        {
        err = "Failed to prepare 2D geometric element metadata statement.";
        return false;
        }
    return true;
    }

bool GeometryStreamCursorReader::EnsureElem2dStreamStmt(Utf8StringR err)
    {
    if (m_elem2dStreamStmt.IsPrepared())
        return true;
    DbResult rc = m_elem2dStreamStmt.Prepare(m_db,
        "SELECT GeometryStream FROM bis_GeometricElement2d WHERE ElementId = ?");
    if (rc != BE_SQLITE_OK)
        {
        err = "Failed to prepare 2D GeometryStream read statement.";
        return false;
        }
    return true;
    }

bool GeometryStreamCursorReader::EnsurePartStmt(Utf8StringR err)
    {
    if (m_partStmt.IsPrepared() && m_partBBoxStmt.IsPrepared())
        return true;

    m_partStmt.Finalize();
    m_partBBoxStmt.Finalize();

    // Resolve BisCore.GeometryPart ECClassId and physical column mappings using raw SQLite
    // metadata tables (never ECSqlStatement, to avoid ECDb::Impl::m_mutex re-entrancy).
    {
    BeSQLite::Statement clsStmt;
    DbResult rc = clsStmt.Prepare(m_db,
        "SELECT c.Id"
        " FROM ec_Class c"
        " JOIN ec_Schema s ON s.Id = c.SchemaId"
        " WHERE s.Name = 'BisCore' AND c.Name = 'GeometryPart'");
    if (rc != BE_SQLITE_OK)
        {
        err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
            ? "Geometry query interrupted while resolving BisCore.GeometryPart."
            : "Failed to prepare BisCore.GeometryPart class lookup.";
        return false;
        }
    rc = clsStmt.Step();
    if (rc != BE_SQLITE_ROW)
        {
        err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
            ? "Geometry query interrupted while reading BisCore.GeometryPart class id."
            : "BisCore.GeometryPart class is missing from database schema.";
        return false;
        }
    m_geometryPartClassId = clsStmt.GetValueId<ECClassId>(0);
    }

    m_geometryPartClassIds.clear();
    m_geometryPartClassIds.insert(m_geometryPartClassId.GetValue());
    {
    BeSQLite::Statement hierStmt;
    DbResult rc = hierStmt.Prepare(m_db, "SELECT ClassId FROM ec_cache_ClassHierarchy WHERE BaseClassId = ?");
    if (rc != BE_SQLITE_OK)
        {
        err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
            ? "Geometry query interrupted while resolving BisCore.GeometryPart subclasses."
            : "Failed to prepare BisCore.GeometryPart subclass query.";
        return false;
        }
    hierStmt.BindId(1, m_geometryPartClassId);
    while ((rc = hierStmt.Step()) == BE_SQLITE_ROW)
        m_geometryPartClassIds.insert(hierStmt.GetValueUInt64(0));
    if (rc != BE_SQLITE_DONE)
        {
        err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
            ? "Geometry query interrupted while reading BisCore.GeometryPart subclasses."
            : "Database error reading BisCore.GeometryPart subclasses.";
        return false;
        }
    }

    static Utf8CP const kAccessStrings[7] = {
        "GeometryStream",
        "BBoxLow.X", "BBoxLow.Y", "BBoxLow.Z",
        "BBoxHigh.X", "BBoxHigh.Y", "BBoxHigh.Z",
    };

    struct ExtraJoinTable
        {
        Utf8String m_tableName;
        Utf8String m_pkColumn;
        Utf8String m_alias;
        bool       m_usedForBBox = false;
        };
    bvector<ExtraJoinTable> extraTables;
    std::unordered_map<std::string, size_t> extraTableIndexByName;
    Utf8String selectExprs[7];

    {
    BeSQLite::Statement propMapStmt;
    DbResult rc = propMapStmt.Prepare(m_db,
        "SELECT pp.AccessString, t.Name, c.Name,"
        " (SELECT pk.Name FROM ec_Column pk WHERE pk.TableId = t.Id AND pk.OrdinalInPrimaryKey IS NOT NULL"
        "  ORDER BY pk.OrdinalInPrimaryKey ASC LIMIT 1)"
        " FROM ec_PropertyMap pm"
        " JOIN ec_PropertyPath pp ON pp.Id = pm.PropertyPathId"
        " JOIN ec_Column c ON c.Id = pm.ColumnId"
        " JOIN ec_Table t ON t.Id = c.TableId"
        " WHERE pm.ClassId = ?"
        "   AND pp.AccessString IN ('GeometryStream','BBoxLow.X','BBoxLow.Y','BBoxLow.Z','BBoxHigh.X','BBoxHigh.Y','BBoxHigh.Z')"
        "   AND c.IsVirtual = 0");
    if (rc != BE_SQLITE_OK)
        {
        err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
            ? "Geometry query interrupted while resolving BisCore.GeometryPart columns."
            : "Failed to prepare BisCore.GeometryPart property mapping query.";
        return false;
        }
    propMapStmt.BindId(1, m_geometryPartClassId);
    while ((rc = propMapStmt.Step()) == BE_SQLITE_ROW)
        {
        Utf8CP const access = propMapStmt.GetValueText(0);
        Utf8CP const tableName = propMapStmt.GetValueText(1);
        Utf8CP const colName = propMapStmt.GetValueText(2);
        Utf8CP const pkName = propMapStmt.IsColumnNull(3) ? nullptr : propMapStmt.GetValueText(3);
        if (!IsSafeSqlIdentifier(tableName) || !IsSafeSqlIdentifier(colName))
            {
            err = "Unexpected SQLite identifier in BisCore.GeometryPart property mapping.";
            return false;
            }

        int slot = -1;
        for (int i = 0; i < 7; ++i)
            {
            if (0 == BeStringUtilities::StricmpAscii(access, kAccessStrings[i]))
                {
                slot = i;
                break;
                }
            }
        if (slot < 0)
            continue;

        Utf8String alias;
        if (0 == BeStringUtilities::StricmpAscii(tableName, "bis_Element"))
            {
            alias = "e";
            }
        else
            {
            auto idxIt = extraTableIndexByName.find(tableName);
            if (idxIt != extraTableIndexByName.end())
                {
                ExtraJoinTable& jt = extraTables[idxIt->second];
                alias = jt.m_alias;
                if (slot >= 1)
                    jt.m_usedForBBox = true;
                }
            else
                {
                if (!IsSafeSqlIdentifier(pkName))
                    {
                    err = "Missing primary key column for overflow/joined BisCore.GeometryPart table.";
                    return false;
                    }
                size_t const idx = extraTables.size();
                alias.Sprintf("j%zu", idx);
                extraTables.push_back(ExtraJoinTable{tableName, pkName, alias, slot >= 1});
                extraTableIndexByName.emplace(tableName, idx);
                }
            }

        selectExprs[slot].Sprintf("%s.[%s]", alias.c_str(), colName);
        }
    if (rc != BE_SQLITE_DONE)
        {
        err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
            ? "Geometry query interrupted while reading BisCore.GeometryPart columns."
            : "Database error reading BisCore.GeometryPart property mapping.";
        return false;
        }
    }

    for (int i = 0; i < 7; ++i)
        {
        if (selectExprs[i].empty())
            {
            err.Sprintf("Missing SQLite column mapping for BisCore.GeometryPart.%s.", kAccessStrings[i]);
            return false;
            }
        }

    Utf8String sql;
    sql.Sprintf("SELECT %s, %s, %s, %s, %s, %s, %s, e.ECClassId FROM bis_Element e",
        selectExprs[0].c_str(),
        selectExprs[1].c_str(), selectExprs[2].c_str(), selectExprs[3].c_str(),
        selectExprs[4].c_str(), selectExprs[5].c_str(), selectExprs[6].c_str());
    for (ExtraJoinTable const& jt : extraTables)
        sql.append(Utf8PrintfString(" LEFT JOIN [%s] %s ON %s.[%s] = e.Id", jt.m_tableName.c_str(), jt.m_alias.c_str(), jt.m_alias.c_str(), jt.m_pkColumn.c_str()));
    sql.append(" WHERE e.Id = ?");

    DbResult rc = m_partStmt.Prepare(m_db, sql.c_str());
    if (rc != BE_SQLITE_OK)
        {
        err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
            ? "Geometry query interrupted while preparing GeometryPart read statement."
            : "Failed to prepare BisCore.GeometryPart read statement.";
        return false;
        }

    Utf8String bboxSql;
    bboxSql.Sprintf("SELECT %s, %s, %s, %s, %s, %s, e.ECClassId FROM bis_Element e",
        selectExprs[1].c_str(), selectExprs[2].c_str(), selectExprs[3].c_str(),
        selectExprs[4].c_str(), selectExprs[5].c_str(), selectExprs[6].c_str());
    for (ExtraJoinTable const& jt : extraTables)
        {
        if (jt.m_usedForBBox)
            bboxSql.append(Utf8PrintfString(" LEFT JOIN [%s] %s ON %s.[%s] = e.Id", jt.m_tableName.c_str(), jt.m_alias.c_str(), jt.m_alias.c_str(), jt.m_pkColumn.c_str()));
        }
    bboxSql.append(" WHERE e.Id = ?");

    rc = m_partBBoxStmt.Prepare(m_db, bboxSql.c_str());
    if (rc != BE_SQLITE_OK)
        {
        m_partStmt.Finalize();
        err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
            ? "Geometry query interrupted while preparing GeometryPart BBox read statement."
            : "Failed to prepare BisCore.GeometryPart BBox read statement.";
        return false;
        }
    return true;
    }

bool GeometryStreamCursorReader::ReadPartLocalBBox(
    DgnGeometryPartId partId,
    DRange3dR outLocalBox,
    bool& outHasBox,
    Utf8StringR err)
    {
    outLocalBox = DRange3d::NullRange();
    outHasBox = false;

    uint64_t const partKey = partId.GetValue();
    auto partIt = m_partCache.find(partKey);
    if (partIt != m_partCache.end())
        {
        outLocalBox = partIt->second->m_part->m_localBox;
        outHasBox = !outLocalBox.IsNull();
        return true;
        }

    auto bboxIt = m_partBBoxCache.find(partKey);
    if (bboxIt != m_partBBoxCache.end())
        {
        outLocalBox = bboxIt->second.m_localBox;
        outHasBox = bboxIt->second.m_hasBox;
        return true;
        }

    if (!EnsurePartStmt(err))
        return false;

    m_partBBoxStmt.Reset();
    m_partBBoxStmt.ClearBindings();
    m_partBBoxStmt.BindId(1, partId);
    DbResult rc = m_partBBoxStmt.Step();
    if (rc == BE_SQLITE_DONE)
        {
        m_partBBoxStmt.Reset();
        m_partBBoxStmt.ClearBindings();
        err.Sprintf("Referenced GeometryPart 0x%" PRIx64 " does not exist.", partKey);
        return false;
        }
    if (rc != BE_SQLITE_ROW)
        {
        m_partBBoxStmt.Reset();
        m_partBBoxStmt.ClearBindings();
        err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
            ? "Geometry query interrupted while reading GeometryPart bounding box."
            : "Database error reading GeometryPart bounding box.";
        return false;
        }

    uint64_t const rowClassId = m_partBBoxStmt.GetValueUInt64(6);
    if (m_geometryPartClassIds.find(rowClassId) == m_geometryPartClassIds.end())
        {
        m_partBBoxStmt.Reset();
        m_partBBoxStmt.ClearBindings();
        err.Sprintf("Referenced GeometryPart 0x%" PRIx64 " does not exist.", partKey);
        return false;
        }

    if (!m_partBBoxStmt.IsColumnNull(0) && !m_partBBoxStmt.IsColumnNull(1) && !m_partBBoxStmt.IsColumnNull(2)
        && !m_partBBoxStmt.IsColumnNull(3) && !m_partBBoxStmt.IsColumnNull(4) && !m_partBBoxStmt.IsColumnNull(5))
        {
        outLocalBox = DRange3d::From(
            DPoint3d::FromXYZ(m_partBBoxStmt.GetValueDouble(0), m_partBBoxStmt.GetValueDouble(1), m_partBBoxStmt.GetValueDouble(2)),
            DPoint3d::FromXYZ(m_partBBoxStmt.GetValueDouble(3), m_partBBoxStmt.GetValueDouble(4), m_partBBoxStmt.GetValueDouble(5)));
        outHasBox = !outLocalBox.IsNull();
        }
    m_partBBoxStmt.Reset();
    m_partBBoxStmt.ClearBindings();

    static constexpr size_t kMaxPartBBoxCacheEntries = 262144u;
    if (m_partBBoxCache.size() >= kMaxPartBBoxCacheEntries)
        m_partBBoxCache.clear();
    m_partBBoxCache.emplace(partKey, CachedPartBBox{outHasBox, outLocalBox});
    return true;
    }

bool GeometryStreamCursorReader::ReadElementMetadata(DgnElementId elementId, ElementGeometryMeta& outMeta, Utf8StringR err)
    {
    err.clear();
    if (!elementId.IsValid())
        return false;

    if (!EnsureElem3dMetaStmt(err))
        return false;

    m_elem3dMetaStmt.Reset();
    m_elem3dMetaStmt.ClearBindings();
    m_elem3dMetaStmt.BindId(1, elementId);
    DbResult rc = m_elem3dMetaStmt.Step();
    if (rc == BE_SQLITE_ROW)
        {
        outMeta = ElementGeometryMeta();
        outMeta.m_elementId = elementId;
        outMeta.m_modelId = m_elem3dMetaStmt.GetValueId<DgnModelId>(0);
        outMeta.m_categoryId = m_elem3dMetaStmt.GetValueId<DgnCategoryId>(1);
        outMeta.m_classId = m_elem3dMetaStmt.GetValueId<ECClassId>(16);
        outMeta.m_is3d = true;
        outMeta.m_coordDim = 3;
        outMeta.m_inSpatialIndex = !m_elem3dMetaStmt.IsColumnNull(2) && (m_elem3dMetaStmt.GetValueInt(2) != 0);
        outMeta.m_hasGeometryStream = (m_elem3dMetaStmt.GetValueInt(15) != 0);

        if (!m_elem3dMetaStmt.IsColumnNull(3) && !m_elem3dMetaStmt.IsColumnNull(4) && !m_elem3dMetaStmt.IsColumnNull(5))
            {
            DPoint3d origin = DPoint3d::FromXYZ(
                m_elem3dMetaStmt.GetValueDouble(3),
                m_elem3dMetaStmt.GetValueDouble(4),
                m_elem3dMetaStmt.GetValueDouble(5));
            YawPitchRollAngles angles(
                AngleInDegrees::FromDegrees(m_elem3dMetaStmt.IsColumnNull(6) ? 0.0 : m_elem3dMetaStmt.GetValueDouble(6)),
                AngleInDegrees::FromDegrees(m_elem3dMetaStmt.IsColumnNull(7) ? 0.0 : m_elem3dMetaStmt.GetValueDouble(7)),
                AngleInDegrees::FromDegrees(m_elem3dMetaStmt.IsColumnNull(8) ? 0.0 : m_elem3dMetaStmt.GetValueDouble(8)));

            ElementAlignedBox3d localBox;
            bool hasBox = !m_elem3dMetaStmt.IsColumnNull(9) && !m_elem3dMetaStmt.IsColumnNull(10) && !m_elem3dMetaStmt.IsColumnNull(11)
                && !m_elem3dMetaStmt.IsColumnNull(12) && !m_elem3dMetaStmt.IsColumnNull(13) && !m_elem3dMetaStmt.IsColumnNull(14);
            if (hasBox)
                {
                localBox = ElementAlignedBox3d(
                    m_elem3dMetaStmt.GetValueDouble(9),
                    m_elem3dMetaStmt.GetValueDouble(10),
                    m_elem3dMetaStmt.GetValueDouble(11),
                    m_elem3dMetaStmt.GetValueDouble(12),
                    m_elem3dMetaStmt.GetValueDouble(13),
                    m_elem3dMetaStmt.GetValueDouble(14));
                }

            Placement3d placement(origin, angles, localBox);
            outMeta.m_placementTransform = placement.GetTransform();
            outMeta.m_hasPlacement = true;
            if (hasBox)
                outMeta.m_placementRange = placement.CalculateRange();
            }
        m_elem3dMetaStmt.Reset();
        m_elem3dMetaStmt.ClearBindings();

        bool const isSpatialModel = IsModelSpatiallyLocated(outMeta.m_modelId, err);
        if (!err.empty())
            return false;
        outMeta.m_frame = isSpatialModel
            ? GeometryFrame{FrameKind::Spatial3d, 0, 0}
            : GeometryFrame{FrameKind::ModelLocal3d, outMeta.m_modelId.GetValue(), 0};
        return true;
        }
    if (rc != BE_SQLITE_DONE)
        {
        m_elem3dMetaStmt.Reset();
        m_elem3dMetaStmt.ClearBindings();
        err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
            ? "Geometry query interrupted while reading 3D element metadata."
            : "Database error reading 3D element metadata.";
        return false;
        }
    m_elem3dMetaStmt.Reset();
    m_elem3dMetaStmt.ClearBindings();

    // Try 2D geometric element.
    if (!EnsureElem2dMetaStmt(err))
        return false;

    m_elem2dMetaStmt.Reset();
    m_elem2dMetaStmt.ClearBindings();
    m_elem2dMetaStmt.BindId(1, elementId);
    rc = m_elem2dMetaStmt.Step();
    if (rc == BE_SQLITE_ROW)
        {
        outMeta = ElementGeometryMeta();
        outMeta.m_elementId = elementId;
        outMeta.m_modelId = m_elem2dMetaStmt.GetValueId<DgnModelId>(0);
        outMeta.m_categoryId = m_elem2dMetaStmt.GetValueId<DgnCategoryId>(1);
        outMeta.m_classId = m_elem2dMetaStmt.GetValueId<ECClassId>(10);
        outMeta.m_is3d = false;
        outMeta.m_coordDim = 2;
        outMeta.m_inSpatialIndex = false;
        outMeta.m_hasGeometryStream = (m_elem2dMetaStmt.GetValueInt(9) != 0);
        outMeta.m_frame = GeometryFrame{FrameKind::ModelLocal2d, outMeta.m_modelId.GetValue(), 0};

        if (!m_elem2dMetaStmt.IsColumnNull(2) && !m_elem2dMetaStmt.IsColumnNull(3))
            {
            DPoint2d origin = DPoint2d::From(m_elem2dMetaStmt.GetValueDouble(2), m_elem2dMetaStmt.GetValueDouble(3));
            AngleInDegrees angle = AngleInDegrees::FromDegrees(m_elem2dMetaStmt.IsColumnNull(4) ? 0.0 : m_elem2dMetaStmt.GetValueDouble(4));
            ElementAlignedBox2d localBox;
            bool hasBox = !m_elem2dMetaStmt.IsColumnNull(5) && !m_elem2dMetaStmt.IsColumnNull(6)
                && !m_elem2dMetaStmt.IsColumnNull(7) && !m_elem2dMetaStmt.IsColumnNull(8);
            if (hasBox)
                {
                localBox.low.x = m_elem2dMetaStmt.GetValueDouble(5);
                localBox.low.y = m_elem2dMetaStmt.GetValueDouble(6);
                localBox.high.x = m_elem2dMetaStmt.GetValueDouble(7);
                localBox.high.y = m_elem2dMetaStmt.GetValueDouble(8);
                }

            Placement2d placement(origin, angle, localBox);
            outMeta.m_placementTransform = placement.GetTransform();
            outMeta.m_hasPlacement = true;
            if (hasBox)
                {
                DRange3d r = placement.CalculateRange();
                r.low.z = 0.0;
                r.high.z = 0.0;
                outMeta.m_placementRange = r;
                }
            }
        m_elem2dMetaStmt.Reset();
        m_elem2dMetaStmt.ClearBindings();
        return true;
        }
    if (rc != BE_SQLITE_DONE)
        {
        m_elem2dMetaStmt.Reset();
        m_elem2dMetaStmt.ClearBindings();
        err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
            ? "Geometry query interrupted while reading 2D element metadata."
            : "Database error reading 2D element metadata.";
        return false;
        }
    m_elem2dMetaStmt.Reset();
    m_elem2dMetaStmt.ClearBindings();

    return false;
    }

GeometryStreamEntryIterator::GeometryStreamEntryIterator(GeometryStreamCR stream, DgnCategoryId categoryId)
    : m_ops(stream.GetData(), stream.GetSize()), m_next(m_ops.begin())
    {
    // Always populate a valid category so Reader::Get(egOp, geomParams) never calls
    // DgnSubCategory::QueryCategoryId (which uses a cached ECSQL statement and risks deadlock).
    // For part-local streams (where categoryId is invalid) a sentinel ID suffices because we only
    // read subCategoryId / geometryClass and never call Resolve(). GeometryPart streams don't persist
    // a sub-category, so leave it unset there; part entries then inherit the instance's sub-category.
    m_params.SetCategoryId(categoryId.IsValid() ? categoryId : DgnCategoryId(1ULL));
    if (!categoryId.IsValid())
        m_params.SetSubCategoryId(DgnSubCategoryId());
    }

bool SpatialRangeFilter::Prunes(DRange3dCR worldBox) const
    {
    if (worldBox.IsNull() || m_queryBox.IsNull())
        return false;
    if (m_corridorPts != nullptr)
        return BoxDistance3d(m_queryBox, worldBox) > m_maxDistance
            || !CorridorSegmentsIntersectAabb(*m_corridorPts, m_queryBox, m_maxDistance, worldBox);
    double const dist = m_is2d ? BoxDistance2d(m_queryBox, worldBox) : BoxDistance3d(m_queryBox, worldBox);
    return dist > m_maxDistance;
    }

DbResult GeometryStreamEntryIterator::Next(
    GeometryEntry& entry, DgnGeometryPartId& partId, InterruptCheck const& isInterrupted, Utf8StringR err,
    EntryFilter const& filter, TransformCR baseTransform, bool is2d, bool deferPayloadSerialization,
    SpatialRangeFilter const* rangeFilter, bool needEntryPath)
    {
    GeometryStreamIO::Reader reader(nullptr);
    DRange3d currentSubRange = DRange3d::NullRange();
    static constexpr size_t kMaxScannedStreamOps = 4000000u;

    auto isPrunedByFilter = [&](DRange3dCR worldBox) -> bool
        {
        return rangeFilter != nullptr && rangeFilter->Prunes(worldBox);
        };

    while (m_next != m_ops.end())
        {
        if (++m_scannedOps > kMaxScannedStreamOps)
            {
            err = "GeometryStream operation count exceeds work budget.";
            return BE_SQLITE_ERROR;
            }
        if (((m_scannedOps & 0x3ffu) == 0 || rangeFilter == nullptr) && isInterrupted && isInterrupted())
            {
            err = "Geometry query interrupted during stream decode.";
            return BE_SQLITE_INTERRUPT;
            }

        GeometryStreamIO::Operation const egOp = *m_next;
        ++m_next;
        switch (egOp.m_opCode)
            {
            case GeometryStreamIO::OpCode::BasicSymbology:
                m_hasExplicitGeometryClass = true;
                [[fallthrough]];
            case GeometryStreamIO::OpCode::Material:
            case GeometryStreamIO::OpCode::Pattern:
            case GeometryStreamIO::OpCode::AreaFill:
            case GeometryStreamIO::OpCode::LineStyleModifiers:
                reader.Get(egOp, m_params);
                continue;

            case GeometryStreamIO::OpCode::SubGraphicRange:
                if (!reader.Get(egOp, currentSubRange))
                    currentSubRange = DRange3d::NullRange();
                continue;
            default:
                if (egOp.m_opCode != GeometryStreamIO::OpCode::GeometryPartInstance && !egOp.IsGeometryOp())
                    continue;
                break;
            }

        auto const index = m_entrySeq++;
        DRange3d const localRange = currentSubRange;
        currentSubRange = DRange3d::NullRange();
        uint64_t const subCatId = m_params.GetSubCategoryId().GetValueUnchecked();
        uint32_t const geomClass = static_cast<uint32_t>(m_params.GetGeometryClass());
        // A part may override its instance symbology; apply that filter to the child instead.
        if (egOp.m_opCode != GeometryStreamIO::OpCode::GeometryPartInstance && !filter.Matches(subCatId, geomClass))
            continue;

        entry = GeometryEntry();
        if (!localRange.IsNull())
            {
            entry.m_hasSubRange = TransformRange3d(baseTransform, localRange, entry.m_subRange);
            if (is2d && entry.m_hasSubRange)
                entry.m_subRange.low.z = entry.m_subRange.high.z = 0.0;
            if (entry.m_hasSubRange && isPrunedByFilter(entry.m_subRange))
                continue;
            }
        entry.m_subCategoryId = subCatId;
        entry.m_geometryClass = geomClass;
        entry.m_hasExplicitGeometryClass = m_hasExplicitGeometryClass;
        // A filtered stream's vector index is not a stable key for its BRep facets.
        if (needEntryPath || (deferPayloadSerialization && egOp.m_opCode == GeometryStreamIO::OpCode::ParasolidBRep))
            entry.m_entryPath.Sprintf("%zu", index);

        switch (egOp.m_opCode)
            {
            case GeometryStreamIO::OpCode::GeometryPartInstance:
                {
                Transform partToElem = Transform::FromIdentity();
                if (!reader.Get(egOp, partId, partToElem) || !partId.IsValid())
                    {
                    err = "Malformed GeometryPartInstance entry in GeometryStream.";
                    return BE_SQLITE_ERROR;
                    }
                entry.m_kind = EntryKind::PartInstance;
                entry.m_transform = Transform::FromProduct(baseTransform, partToElem);
                return BE_SQLITE_ROW;
                }

            case GeometryStreamIO::OpCode::ParasolidBRep:
                entry.m_kind = EntryKind::BRepEntity;
                entry.m_transform = baseTransform;
                if (egOp.m_data == nullptr || egOp.m_dataSize == 0)
                    {
                    err = "Empty ParasolidBRep payload in GeometryStream.";
                    return BE_SQLITE_ERROR;
                    }
                entry.m_payload.assign(egOp.m_data, egOp.m_data + egOp.m_dataSize);
                return BE_SQLITE_ROW;

            case GeometryStreamIO::OpCode::TextString:
            case GeometryStreamIO::OpCode::Image:
                if (rangeFilter != nullptr)
                    continue;
                // Do not instantiate TextString: it accesses DgnDb font caches.
                entry.m_kind = egOp.m_opCode == GeometryStreamIO::OpCode::Image ? EntryKind::Image : EntryKind::TextString;
                return BE_SQLITE_ROW;

            default:
                {
                GeometricPrimitivePtr prim;
                if (!reader.Get(egOp, prim, true) || !prim.IsValid())
                    {
                    err = "Failed to decode geometry primitive from GeometryStream.";
                    return BE_SQLITE_ERROR;
                    }

                IGeometryPtr igeom;
                switch (prim->GetGeometryType())
                    {
                    case GeometricPrimitive::GeometryType::CurvePrimitive:
                        igeom = IGeometry::Create(prim->GetAsICurvePrimitive());
                        break;
                    case GeometricPrimitive::GeometryType::CurveVector:
                        igeom = IGeometry::Create(prim->GetAsCurveVector());
                        break;
                    case GeometricPrimitive::GeometryType::SolidPrimitive:
                        igeom = IGeometry::Create(prim->GetAsISolidPrimitive());
                        break;
                    case GeometricPrimitive::GeometryType::Polyface:
                        igeom = IGeometry::Create(prim->GetAsPolyfaceHeader());
                        break;
                    case GeometricPrimitive::GeometryType::BsplineSurface:
                        igeom = IGeometry::Create(prim->GetAsMSBsplineSurface());
                        break;
                    default:
                        break;
                    }

                // Prune before in-place vertex transforms when a rangeFilter is active and no SubGraphicRange existed.
                if (rangeFilter != nullptr && !entry.m_hasSubRange && igeom.IsValid())
                    {
                    DRange3d localPrimRange = DRange3d::NullRange();
                    DRange3d worldPrimBox = DRange3d::NullRange();
                    if (igeom->TryGetRange(localPrimRange) && TransformRange3d(baseTransform, localPrimRange, worldPrimBox))
                        {
                        if (is2d)
                            worldPrimBox.low.z = worldPrimBox.high.z = 0.0;
                        if (isPrunedByFilter(worldPrimBox))
                            continue;
                        }
                    }

                if (!ClassifyAndPackIGeometry(igeom, baseTransform, is2d, deferPayloadSerialization, entry, err))
                    return BE_SQLITE_ERROR;
                if (entry.m_hasSubRange && isPrunedByFilter(entry.m_subRange))
                    continue;
                return BE_SQLITE_ROW;
                }
            }
        }
    return BE_SQLITE_DONE;
    }

bool GeometryStreamCursorReader::DecodeElementStream(
    GeometryStreamCR stream, DgnCategoryId categoryId, TransformCR baseTransform, bool is2d,
    bool deferPayloadSerialization, bvector<PartDefinition>& parts, bvector<GeometryEntry>& outEntries,
    InterruptCheck const& isInterrupted, Utf8StringR err, SpatialRangeFilter const* rangeFilter, bool* outDeferredByBudget)
    {
    GeometryStreamEntryIterator entries(stream, categoryId);
    std::unordered_map<uint64_t, uint32_t> partIndexById;
    GeometryEntry entry;
    DgnGeometryPartId partId;
    DbResult rc;
    while (BE_SQLITE_ROW == (rc = entries.Next(entry, partId, isInterrupted, err, {}, baseTransform, is2d, deferPayloadSerialization, rangeFilter, false)))
        {
        if (entry.m_kind == EntryKind::PartInstance)
            {
            auto const it = partIndexById.find(partId.GetValue());
            if (rangeFilter != nullptr && !entry.m_hasSubRange)
                {
                DRange3d localBox = DRange3d::NullRange();
                bool hasBox = false;
                if (it != partIndexById.end())
                    {
                    localBox = parts[it->second].m_localBox;
                    hasBox = !localBox.IsNull();
                    }
                else if (!ReadPartLocalBBox(partId, localBox, hasBox, err))
                    return false;
                DRange3d worldBox;
                if (hasBox && TransformRange3d(entry.m_transform, localBox, worldBox))
                    {
                    if (is2d)
                        worldBox.low.z = worldBox.high.z = 0.0;
                    if (rangeFilter->Prunes(worldBox))
                        continue;
                    }
                }

            if (it != partIndexById.end())
                entry.m_partIndex = it->second;
            else
                {
                if (parts.size() >= kMaxPartDefinitionsPerValue)
                    {
                    if (outDeferredByBudget != nullptr)
                        *outDeferredByBudget = true;
                    err = "Referenced GeometryPart count exceeds budget.";
                    return false;
                    }
                GeometryPartCursor part;
                if (!OpenPart(partId, part, err))
                    return false;
                if (part.m_decoder)
                    {
                    GeometryEntry const* child;
                    auto const mode = deferPayloadSerialization ? PartReadMode::Whole : PartReadMode::Serialized;
                    DbResult step;
                    do
                        step = NextPartEntry(part, child, isInterrupted, err, mode);
                    while (step == BE_SQLITE_ROW);
                    if (step != BE_SQLITE_DONE)
                        return false;
                    }
                entry.m_partIndex = static_cast<uint32_t>(parts.size());
                partIndexById.emplace(partId.GetValue(), entry.m_partIndex);
                parts.push_back(*part.m_part);
                }
            if (!entry.m_hasSubRange)
                {
                entry.m_hasSubRange = TransformRange3d(entry.m_transform, parts[entry.m_partIndex].m_localBox, entry.m_subRange);
                if (entry.m_hasSubRange && is2d)
                    entry.m_subRange.low.z = entry.m_subRange.high.z = 0.0;
                }
            }

        if (outEntries.size() >= kMaxEntriesPerValue)
            {
            if (outDeferredByBudget != nullptr)
                *outDeferredByBudget = true;
            err = "GeometryStream entry count exceeds work budget.";
            return false;
            }
        outEntries.push_back(std::move(entry));
        }
    return rc == BE_SQLITE_DONE;
    }

bool GeometryStreamCursorReader::OpenPart(DgnGeometryPartId partId, GeometryPartCursor& cursor, Utf8StringR err)
    {
    uint64_t const partKey = partId.GetValue();
    auto it = m_partCache.find(partKey);
    if (it != m_partCache.end())
        {
        ++m_partCacheHits;
        m_partLru.splice(m_partLru.begin(), m_partLru, it->second);
        cursor.m_part = it->second->m_part;
        return true;
        }

    if (!EnsurePartStmt(err))
        return false;

    m_partStmt.Reset();
    m_partStmt.ClearBindings();
    m_partStmt.BindId(1, partId);
    DbResult rc = m_partStmt.Step();
    if (rc == BE_SQLITE_DONE)
        {
        m_partStmt.Reset();
        m_partStmt.ClearBindings();
        err.Sprintf("Referenced GeometryPart 0x%" PRIx64 " does not exist.", partId.GetValue());
        return false;
        }
    if (rc != BE_SQLITE_ROW)
        {
        m_partStmt.Reset();
        m_partStmt.ClearBindings();
        err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
            ? "Geometry query interrupted while reading GeometryPart."
            : "Database error reading GeometryPart.";
        return false;
        }

    uint64_t const rowClassId = m_partStmt.GetValueUInt64(7);
    if (m_geometryPartClassIds.find(rowClassId) == m_geometryPartClassIds.end())
        {
        m_partStmt.Reset();
        m_partStmt.ClearBindings();
        err.Sprintf("Referenced GeometryPart 0x%" PRIx64 " does not exist.", partId.GetValue());
        return false;
        }

    auto part = std::make_shared<PartDefinition>();
    part->m_partId = partId.GetValue();
    if (!m_partStmt.IsColumnNull(1) && !m_partStmt.IsColumnNull(2) && !m_partStmt.IsColumnNull(3)
        && !m_partStmt.IsColumnNull(4) && !m_partStmt.IsColumnNull(5) && !m_partStmt.IsColumnNull(6))
        {
        part->m_localBox = DRange3d::From(
            DPoint3d::FromXYZ(m_partStmt.GetValueDouble(1), m_partStmt.GetValueDouble(2), m_partStmt.GetValueDouble(3)),
            DPoint3d::FromXYZ(m_partStmt.GetValueDouble(4), m_partStmt.GetValueDouble(5), m_partStmt.GetValueDouble(6)));
        }

    if (!m_partStmt.IsColumnNull(0))
        {
        int const blobSize = m_partStmt.GetColumnBytes(0);
        void const* blob = m_partStmt.GetValueBlob(0);
        if (blob != nullptr && blobSize > 0)
            {
            if (DgnDbStatus::Success != cursor.m_stream.ReadGeometryStream(m_snappy, blob, blobSize))
                {
                m_partStmt.Reset();
                m_partStmt.ClearBindings();
                err.Sprintf("Failed to decompress GeometryStream for GeometryPart 0x%" PRIx64 ".", partId.GetValue());
                return false;
                }
            ++m_streamDecodesCount;
            }
        }
    m_partStmt.Reset();
    m_partStmt.ClearBindings();

    cursor.m_part = std::move(part);
    cursor.m_decoder.emplace(cursor.m_stream, DgnCategoryId());
    cursor.m_bytes = sizeof(PartCacheEntry) + sizeof(PartDefinition);
    return true;
    }

DbResult GeometryStreamCursorReader::NextPartEntry(GeometryPartCursor& cursor, GeometryEntry const*& entry,
    InterruptCheck const& isInterrupted, Utf8StringR err, PartReadMode mode)
    {
    entry = nullptr;
    auto& part = *cursor.m_part;
    auto& children = part.m_entries;
    if (!cursor.m_decoder)
        {
        if (cursor.m_index >= children.size())
            return BE_SQLITE_DONE;
        entry = &children[cursor.m_index++];
        return BE_SQLITE_ROW;
        }

    GeometryEntry child;
    DgnGeometryPartId nestedId;
    DbResult const rc = cursor.m_decoder->Next(child, nestedId, isInterrupted, err, {}, Transform::FromIdentity(),
        false, mode != PartReadMode::Serialized, nullptr, mode == PartReadMode::Stream);
    if (rc == BE_SQLITE_ROW)
        {
        if (child.m_kind == EntryKind::PartInstance)
            {
            err = "Nested GeometryPartInstance inside a GeometryPart is not supported.";
            return BE_SQLITE_ERROR;
            }
        if (++cursor.m_index > kMaxEntriesPerValue)
            {
            err = "GeometryPart entry count exceeds work budget.";
            return BE_SQLITE_ERROR;
            }

        cursor.m_bytes += child.EstimateMemoryBytes();
        if (mode == PartReadMode::Stream && (cursor.m_bytes > kMaxCursorCacheBytes || cursor.m_stream.GetSize() > kMaxCursorCacheBytes))
            {
            // No future occurrence can reuse this prefix. Retain only the current row.
            if (children.capacity() > 1)
                bvector<GeometryEntry>().swap(children);
            children.clear();
            }
        children.push_back(std::move(child));
        entry = &children.back();
        return BE_SQLITE_ROW;
        }
    if (rc != BE_SQLITE_DONE)
        return rc;

    cursor.m_decoder.reset();
    if (part.m_localBox.IsNull())
        for (auto const& pe : children)
            if (pe.m_hasSubRange && !pe.m_subRange.IsNull())
                part.m_localBox.Extend(pe.m_subRange);

    size_t const partBytes = std::max<size_t>(cursor.m_stream.GetSize(), cursor.m_bytes + (children.capacity() - children.size()) * sizeof(GeometryEntry));
    if (partBytes <= kMaxCursorCacheBytes)
        {
        while (!m_partLru.empty() && m_partCacheBytes + partBytes > kMaxCursorCacheBytes)
            {
            auto const& victim = m_partLru.back();
            m_partCacheBytes = (m_partCacheBytes >= victim.m_bytes) ? (m_partCacheBytes - victim.m_bytes) : 0;
            m_partCache.erase(victim.m_partId);
            m_partLru.pop_back();
            }
        m_partLru.push_front(PartCacheEntry{part.m_partId, partBytes, cursor.m_part});
        m_partCache.emplace(part.m_partId, m_partLru.begin());
        m_partCacheBytes += partBytes;
        }
    return BE_SQLITE_DONE;
    }

PolyfaceHeaderPtr GeometryStreamCursorReader::FindBRepFacets(DgnElementId id, Utf8StringCR path, double tol, int8_t& closedState)
    {
    DbMutationStamp now;
    if (!m_sharedNonIndexedCache || !m_hasCursorStamp || !CaptureDbMutationStamp(m_db, now) || now != m_cursorStamp)
        return nullptr;
    auto& cache = *m_sharedNonIndexedCache;
    std::lock_guard<std::mutex> lock(cache.m_mutex);
    if (cache.m_facetStamp != now)
        return nullptr;
    for (auto it = cache.m_facets.begin(); it != cache.m_facets.end(); ++it)
        {
        if (it->m_elementId == id && it->m_entryPath == path && it->m_chordTolerance == tol)
            {
            cache.m_facets.splice(cache.m_facets.begin(), cache.m_facets, it);
            closedState = it->m_closedState;
            return it->m_mesh;
            }
        }
    return nullptr;
    }

void GeometryStreamCursorReader::CacheBRepFacets(DgnElementId id, Utf8StringCR path, double tol, PolyfaceHeaderPtr mesh, int8_t closedState)
    {
    DbMutationStamp now;
    if (!m_sharedNonIndexedCache || !m_hasCursorStamp || !CaptureDbMutationStamp(m_db, now) || now != m_cursorStamp)
        return;
    size_t const bytes = EstimateMeshBytes(*mesh) + sizeof(SharedNonIndexedSpatialCache::BRepFacets) + path.size();
    if (bytes > kMaxCursorCacheBytes)
        return;
    auto& cache = *m_sharedNonIndexedCache;
    std::lock_guard<std::mutex> lock(cache.m_mutex);
    if (cache.m_facetStamp != now)
        {
        cache.m_facets.clear();
        cache.m_facetBytes = 0;
        cache.m_facetStamp = now;
        }
    static constexpr size_t kMaxFacetEntries = 256;
    while (cache.m_facets.size() >= kMaxFacetEntries || cache.m_facetBytes + bytes > kMaxCursorCacheBytes)
        {
        cache.m_facetBytes -= cache.m_facets.back().m_bytes;
        cache.m_facets.pop_back();
        }
    cache.m_facets.push_front({id, path, tol, std::move(mesh), closedState, bytes});
    cache.m_facetBytes += bytes;
    }

bool GeometryStreamCursorReader::ReadElementStream(ElementGeometryMeta const& meta, GeometryStreamR stream, Utf8StringR err)
    {
    stream.Clear();
    SyncCursorMutationStamp();
    if (!meta.m_hasGeometryStream)
        return true;

    BeSQLite::Statement* streamStmt = nullptr;
    if (meta.m_is3d)
        {
        if (!EnsureElem3dStreamStmt(err))
            return false;
        streamStmt = &m_elem3dStreamStmt;
        }
    else
        {
        if (!EnsureElem2dStreamStmt(err))
            return false;
        streamStmt = &m_elem2dStreamStmt;
        }

    streamStmt->Reset();
    streamStmt->ClearBindings();
    streamStmt->BindId(1, meta.m_elementId);
    DbResult rc = streamStmt->Step();
    if (rc == BE_SQLITE_DONE)
        {
        streamStmt->Reset();
        streamStmt->ClearBindings();
        return true;
        }
    if (rc != BE_SQLITE_ROW)
        {
        streamStmt->Reset();
        streamStmt->ClearBindings();
        err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
            ? "Geometry query interrupted while reading element GeometryStream."
            : "Database error reading element GeometryStream.";
        return false;
        }
    if (streamStmt->IsColumnNull(0))
        {
        streamStmt->Reset();
        streamStmt->ClearBindings();
        return true;
        }

    int blobSize = streamStmt->GetColumnBytes(0);
    void const* blob = streamStmt->GetValueBlob(0);
    if (blob == nullptr || blobSize <= 0)
        {
        streamStmt->Reset();
        streamStmt->ClearBindings();
        return true;
        }

    if (DgnDbStatus::Success != stream.ReadGeometryStream(m_snappy, blob, blobSize))
        {
        streamStmt->Reset();
        streamStmt->ClearBindings();
        err.Sprintf("Failed to decompress GeometryStream for element 0x%" PRIx64 ".", meta.m_elementId.GetValue());
        return false;
        }
    streamStmt->Reset();
    streamStmt->ClearBindings();
    ++m_streamDecodesCount;
    return true;
    }

bool GeometryStreamCursorReader::ReadElementGeometryValue(
    ElementGeometryMeta const& meta,
    GeometryQueryValue& outValue,
    InterruptCheck const& isInterrupted,
    Utf8StringR err,
    SpatialRangeFilter const* rangeFilter,
    bool* outDeferredByBudget,
    bool deferPayloadSerialization,
    bool* outSoftDeferred)
    {
    if (outDeferredByBudget != nullptr)
        *outDeferredByBudget = false;
    if (outSoftDeferred != nullptr)
        *outSoftDeferred = false;

    outValue = GeometryQueryValue();
    outValue.m_frame = meta.m_frame;
    outValue.m_coordDim = meta.m_coordDim;
    outValue.m_sourceKind = SourceKind::ElementStream;
    if (meta.m_hasPlacement && !meta.m_placementRange.IsNull())
        {
        outValue.m_bbox = meta.m_placementRange;
        outValue.m_hasBBox = true;
        }

    GeometryStream stream;
    if (!ReadElementStream(meta, stream, err))
        return false;
    if (!stream.HasGeometry())
        {
        outValue.RecomputeFlagsAndBBox();
        return true;
        }

    // Soft-defer large streams (>16 KB) when the caller has not yet established a spatial distance
    // cutoff, so cheaper nearby elements establish a tight top-k bound first and this element can
    // either be skipped entirely or decoded with spatial part/primitive pruning.
    if (rangeFilter == nullptr && outSoftDeferred != nullptr && stream.GetSize() > 16384u)
        {
        *outSoftDeferred = true;
        return false;
        }

    // Fast opcode pre-check before touching SQLite for huge elements when no spatial cutoff exists yet:
    // if total geometry entries exceed kMaxEntriesPerValue or distinct GeometryPart references exceed
    // kMaxPartDefinitionsPerValue, defer immediately in ~1-2 ms so the caller can establish a tight
    // distance bound and re-evaluate with spatial pruning.
    if (rangeFilter == nullptr && outDeferredByBudget != nullptr && stream.GetSize() > 65536u)
        {
        size_t entryOps = 0;
        size_t scanned = 0;
        std::unordered_set<uint64_t> distinctPartIds;
        GeometryStreamIO::Reader preReader(nullptr);
        GeometryStreamIO::Collection preScan(stream.GetData(), stream.GetSize());
        for (GeometryStreamIO::Operation const& op : preScan)
            {
            if ((++scanned & 0xfffu) == 0 && isInterrupted && isInterrupted())
                {
                err = "Geometry query interrupted during stream decode.";
                return false;
                }
            switch (op.m_opCode)
                {
                case GeometryStreamIO::OpCode::GeometryPartInstance:
                    if (++entryOps > kMaxEntriesPerValue)
                        {
                        *outDeferredByBudget = true;
                        err = "GeometryStream entry count exceeds work budget.";
                        return false;
                        }
                    {
                    DgnGeometryPartId partId;
                    Transform partToElem = Transform::FromIdentity();
                    if (preReader.Get(op, partId, partToElem) && partId.IsValid())
                        {
                        distinctPartIds.insert(partId.GetValue());
                        if (distinctPartIds.size() > kMaxPartDefinitionsPerValue)
                            {
                            *outDeferredByBudget = true;
                            err = "Referenced GeometryPart count exceeds budget.";
                            return false;
                            }
                        }
                    }
                    break;
                case GeometryStreamIO::OpCode::ParasolidBRep:
                case GeometryStreamIO::OpCode::TextString:
                case GeometryStreamIO::OpCode::Image:
                case GeometryStreamIO::OpCode::PointPrimitive2d:
                case GeometryStreamIO::OpCode::PointPrimitive:
                case GeometryStreamIO::OpCode::ArcPrimitive:
                case GeometryStreamIO::OpCode::CurvePrimitive:
                case GeometryStreamIO::OpCode::CurveVector:
                case GeometryStreamIO::OpCode::Polyface:
                case GeometryStreamIO::OpCode::SolidPrimitive:
                case GeometryStreamIO::OpCode::BsplineSurface:
                    if (++entryOps > kMaxEntriesPerValue)
                        {
                        *outDeferredByBudget = true;
                        err = "GeometryStream entry count exceeds work budget.";
                        return false;
                        }
                    break;
                default:
                    break;
                }
            }
        }

    if (!DecodeElementStream(stream, meta.m_categoryId, meta.m_placementTransform, !meta.m_is3d,
            deferPayloadSerialization, outValue.m_parts, outValue.m_entries, isInterrupted, err, rangeFilter, outDeferredByBudget))
        return false;

    // Infer OGC root type when element contains a single lossless OGC primitive.
    if (outValue.m_parts.empty() && outValue.m_entries.size() == 1 && outValue.m_entries[0].m_ogcType != OgcType::None)
        outValue.m_ogcRootType = outValue.m_entries[0].m_ogcType;

    outValue.RecomputeFlagsAndBBox();
    return true;
    }

DbResult GeometryStreamCursorReader::StartModelLocal3dScan(BeSQLite::Statement& stmt, uint64_t modelId)
    {
    if (!stmt.IsPrepared())
        {
        DbResult const rc = stmt.Prepare(m_db,
            "SELECT e.Id, e.ModelId,"
            " g.Origin_X, g.Origin_Y, g.Origin_Z, g.Yaw, g.Pitch, g.Roll,"
            " g.BBoxLow_X, g.BBoxLow_Y, g.BBoxLow_Z, g.BBoxHigh_X, g.BBoxHigh_Y, g.BBoxHigh_Z,"
            " e.ECClassId, g.CategoryId"
            " FROM bis_Element e JOIN bis_GeometricElement3d g ON g.ElementId = e.Id"
            " WHERE e.ModelId = ? AND g.GeometryStream IS NOT NULL");
        if (rc != BE_SQLITE_OK)
            return rc;
        }
    else
        stmt.Reset();
    return stmt.BindUInt64(1, modelId);
    }

DbResult GeometryStreamCursorReader::StartModelLocal2dScan(BeSQLite::Statement& stmt, uint64_t modelId)
    {
    if (!stmt.IsPrepared())
        {
        DbResult const rc = stmt.Prepare(m_db,
            "SELECT e.Id, e.ModelId,"
            " g.Origin_X, g.Origin_Y, g.Rotation,"
            " g.BBoxLow_X, g.BBoxLow_Y, g.BBoxHigh_X, g.BBoxHigh_Y,"
            " e.ECClassId, g.CategoryId"
            " FROM bis_Element e JOIN bis_GeometricElement2d g ON g.ElementId = e.Id"
            " WHERE e.ModelId = ? AND g.GeometryStream IS NOT NULL");
        if (rc != BE_SQLITE_OK)
            return rc;
        }
    else
        stmt.Reset();
    return stmt.BindUInt64(1, modelId);
    }

DRange3d GeometryStreamCursorReader::ReadPlacementRange3d(BeSQLite::Statement& stmt)
    {
    if (!stmt.IsColumnNull(2) && !stmt.IsColumnNull(3) && !stmt.IsColumnNull(4)
        && !stmt.IsColumnNull(8) && !stmt.IsColumnNull(9) && !stmt.IsColumnNull(10)
        && !stmt.IsColumnNull(11) && !stmt.IsColumnNull(12) && !stmt.IsColumnNull(13))
        {
        DPoint3d origin = DPoint3d::FromXYZ(stmt.GetValueDouble(2), stmt.GetValueDouble(3), stmt.GetValueDouble(4));
        YawPitchRollAngles angles(
            AngleInDegrees::FromDegrees(stmt.IsColumnNull(5) ? 0.0 : stmt.GetValueDouble(5)),
            AngleInDegrees::FromDegrees(stmt.IsColumnNull(6) ? 0.0 : stmt.GetValueDouble(6)),
            AngleInDegrees::FromDegrees(stmt.IsColumnNull(7) ? 0.0 : stmt.GetValueDouble(7)));
        ElementAlignedBox3d localBox(
            stmt.GetValueDouble(8), stmt.GetValueDouble(9), stmt.GetValueDouble(10),
            stmt.GetValueDouble(11), stmt.GetValueDouble(12), stmt.GetValueDouble(13));
        Placement3d placement(origin, angles, localBox);
        return placement.CalculateRange();
        }
    return DRange3d::NullRange();
    }

DRange3d GeometryStreamCursorReader::ReadPlacementRange2d(BeSQLite::Statement& stmt)
    {
    if (!stmt.IsColumnNull(2) && !stmt.IsColumnNull(3)
        && !stmt.IsColumnNull(5) && !stmt.IsColumnNull(6)
        && !stmt.IsColumnNull(7) && !stmt.IsColumnNull(8))
        {
        DPoint2d origin = DPoint2d::From(stmt.GetValueDouble(2), stmt.GetValueDouble(3));
        AngleInDegrees angle = AngleInDegrees::FromDegrees(stmt.IsColumnNull(4) ? 0.0 : stmt.GetValueDouble(4));
        ElementAlignedBox2d localBox;
        localBox.low.x = stmt.GetValueDouble(5);
        localBox.low.y = stmt.GetValueDouble(6);
        localBox.high.x = stmt.GetValueDouble(7);
        localBox.high.y = stmt.GetValueDouble(8);
        Placement2d placement(origin, angle, localBox);
        DRange3d r = placement.CalculateRange();
        r.low.z = 0.0;
        r.high.z = 0.0;
        return r;
        }
    return DRange3d::NullRange();
    }

bool GeometryStreamCursorReader::ResolveClassFilter(
    DbValue const& classArg,
    bool& outHasFilter,
    std::unordered_set<uint64_t>& outClassIds,
    Utf8StringR err)
    {
    outHasFilter = false;
    outClassIds.clear();
    if (classArg.IsNull())
        return true;

    uint64_t baseClassId = 0;
    bool exactOnly = false;

    DbValueType const vt = classArg.GetValueType();
    if (vt == DbValueType::IntegerVal)
        {
        baseClassId = static_cast<uint64_t>(classArg.GetValueInt64());
        BeSQLite::Statement checkStmt;
        DbResult rc = checkStmt.Prepare(m_db, "SELECT Id FROM ec_Class WHERE Id = ?");
        if (rc != BE_SQLITE_OK)
            {
            err = "Failed to prepare ECClassId filter validation query.";
            return false;
            }
        checkStmt.BindUInt64(1, baseClassId);
        rc = checkStmt.Step();
        if (rc != BE_SQLITE_ROW)
            {
            if (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
                err = "Geometry query interrupted while resolving classFilter.";
            else
                err.Sprintf("Unknown ECClassId 0x%" PRIx64 " in classFilter.", baseClassId);
            return false;
            }
        }
    else if (vt == DbValueType::TextVal)
        {
        Utf8CP raw = classArg.GetValueText();
        Utf8String spec(raw != nullptr ? raw : "");
        spec.Trim();
        if (spec.empty())
            return true;

        if (spec.size() > 5 && spec.StartsWithIAscii("ONLY "))
            {
            exactOnly = true;
            spec.erase(0, 5);
            spec.Trim();
            }

        size_t sep = spec.find(':');
        if (sep == Utf8String::npos)
            sep = spec.find('.');
        if (sep == Utf8String::npos || sep == 0 || sep + 1 >= spec.size())
            {
            err.Sprintf("Invalid classFilter '%s'; expected 'Schema:Class', 'Schema.Class', 'ONLY Schema:Class', or an integer ECClassId.", spec.c_str());
            return false;
            }

        Utf8String schemaPart(spec.substr(0, sep));
        Utf8String classPart(spec.substr(sep + 1));
        schemaPart.Trim();
        classPart.Trim();
        if (schemaPart.empty() || classPart.empty())
            {
            err.Sprintf("Invalid classFilter '%s'; expected 'Schema:Class' or 'Schema.Class'.", spec.c_str());
            return false;
            }

        BeSQLite::Statement clsStmt;
        DbResult rc = clsStmt.Prepare(m_db,
            "SELECT c.Id FROM ec_Class c JOIN ec_Schema s ON s.Id = c.SchemaId"
            " WHERE (s.Name = ?1 COLLATE NOCASE OR s.Alias = ?1 COLLATE NOCASE)"
            "   AND c.Name = ?2 COLLATE NOCASE"
            " LIMIT 1");
        if (rc != BE_SQLITE_OK)
            {
            err = "Failed to prepare ECClass name lookup for classFilter.";
            return false;
            }
        clsStmt.BindText(1, schemaPart.c_str(), BeSQLite::Statement::MakeCopy::No);
        clsStmt.BindText(2, classPart.c_str(), BeSQLite::Statement::MakeCopy::No);
        rc = clsStmt.Step();
        if (rc != BE_SQLITE_ROW)
            {
            if (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
                err = "Geometry query interrupted while resolving classFilter.";
            else
                err.Sprintf("Unknown ECClass '%s:%s' in classFilter.", schemaPart.c_str(), classPart.c_str());
            return false;
            }
        baseClassId = clsStmt.GetValueUInt64(0);
        }
    else
        {
        err = "classFilter must be NULL, an ECClass name ('Schema:Class' or 'ONLY Schema:Class'), or an integer ECClassId.";
        return false;
        }

    outHasFilter = true;
    if (exactOnly)
        {
        outClassIds.insert(baseClassId);
        return true;
        }

    BeSQLite::Statement hierStmt;
    DbResult rc = hierStmt.Prepare(m_db, "SELECT ClassId FROM ec_cache_ClassHierarchy WHERE BaseClassId = ?");
    if (rc != BE_SQLITE_OK)
        {
        err = "Failed to prepare class hierarchy lookup for classFilter.";
        return false;
        }
    hierStmt.BindUInt64(1, baseClassId);
    while ((rc = hierStmt.Step()) == BE_SQLITE_ROW)
        outClassIds.insert(hierStmt.GetValueUInt64(0));
    if (rc != BE_SQLITE_DONE)
        {
        err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
            ? "Geometry query interrupted while expanding classFilter hierarchy."
            : "Database error expanding classFilter hierarchy.";
        return false;
        }
    outClassIds.insert(baseClassId);
    return true;
    }

DRange3d GeometryStreamCursorReader::ReadSpatialIndexRange(BeSQLite::Statement& stmt)
    {
    return DRange3d::From(stmt.GetValueDouble(2), stmt.GetValueDouble(4), stmt.GetValueDouble(6),
                          stmt.GetValueDouble(3), stmt.GetValueDouble(5), stmt.GetValueDouble(7));
    }

DbResult GeometryStreamCursorReader::GetBufferedModelIndex(uint64_t modelId, bvector<IndexedSpatialElement> const*& boxes)
    {
    boxes = nullptr;
    if (!SyncCursorMutationStamp())
        m_bufferedIndexes.clear();
    auto cached = m_bufferedIndexes.find(modelId);
    if (cached == m_bufferedIndexes.end())
        {
        // Bound the probe by *model rows*, not indexed hits. Even an entirely nonindexed
        // model must not require a full scan to choose a traversal strategy.
        static constexpr size_t maxRows = 32;
        if (!m_modelIndexProbe.IsPrepared())
            {
            DbResult const rc = m_modelIndexProbe.Prepare(m_db,
                "SELECT e.Id, e.ModelId, r.MinX, r.MaxX, r.MinY, r.MaxY, r.MinZ, r.MaxZ, e.ECClassId"
                " FROM bis_Element e LEFT JOIN dgn_SpatialIndex r ON r.ElementId = e.Id"
                " WHERE e.ModelId = ? LIMIT ?");
            if (rc != BE_SQLITE_OK)
                return rc;
            }
        DbResult rc = m_modelIndexProbe.BindUInt64(1, modelId);
        if (rc == BE_SQLITE_OK)
            rc = m_modelIndexProbe.BindInt(2, maxRows + 1);
        std::optional<bvector<IndexedSpatialElement>> sample(std::in_place);
        if (rc == BE_SQLITE_OK)
            {
            size_t rows = 0;
            while ((rc = m_modelIndexProbe.Step()) == BE_SQLITE_ROW)
                {
                if (++rows > maxRows)
                    sample.reset();
                else if (!m_modelIndexProbe.IsColumnNull(2))
                    sample->push_back({m_modelIndexProbe.GetValueUInt64(0), ReadSpatialIndexRange(m_modelIndexProbe), m_modelIndexProbe.GetValueUInt64(8)});
                }
            }
        m_modelIndexProbe.Reset();
        m_modelIndexProbe.ClearBindings();
        if (rc != BE_SQLITE_DONE)
            return rc;
        if (m_bufferedIndexes.size() >= kMaxCachedModels)
            m_bufferedIndexes.clear();
        cached = m_bufferedIndexes.emplace(modelId, std::move(sample)).first;
        }
    if (cached->second)
        boxes = &*cached->second;
    return BE_SQLITE_OK;
    }

bool GeometryStreamCursorReader::GetBufferedCategoryIndex(
    uint64_t categoryId,
    bvector<CategorySpatialElement> const*& outElements,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    outElements = nullptr;
    if (!SyncCursorMutationStamp())
        m_bufferedCategories.clear();
    if (!EnsureSpatialModelsLoaded(err))
        return false;

    auto cached = m_bufferedCategories.find(categoryId);
    if (cached == m_bufferedCategories.end())
        {
        static constexpr size_t kMaxBufferedCategoryRows = 4096;
        if (!m_categoryIndexProbe.IsPrepared())
            {
            DbResult const rc = m_categoryIndexProbe.Prepare(m_db,
                "SELECT g.ElementId, e.ModelId,"
                " g.Origin_X, g.Origin_Y, g.Origin_Z, g.Yaw, g.Pitch, g.Roll,"
                " g.BBoxLow_X, g.BBoxLow_Y, g.BBoxLow_Z, g.BBoxHigh_X, g.BBoxHigh_Y, g.BBoxHigh_Z,"
                " e.ECClassId"
                " FROM bis_GeometricElement3d g"
                " JOIN bis_Element e ON e.Id = g.ElementId"
                " WHERE g.CategoryId = ?1 AND g.GeometryStream IS NOT NULL"
                " LIMIT ?2");
            if (rc != BE_SQLITE_OK)
                {
                err = "Failed to prepare category index probe statement.";
                return false;
                }
            }
        m_categoryIndexProbe.Reset();
        m_categoryIndexProbe.ClearBindings();
        m_categoryIndexProbe.BindUInt64(1, categoryId);
        m_categoryIndexProbe.BindInt(2, static_cast<int>(kMaxBufferedCategoryRows + 1));

        std::optional<bvector<CategorySpatialElement>> sample(std::in_place);
        size_t rows = 0;
        DbResult rc = BE_SQLITE_DONE;
        while ((rc = m_categoryIndexProbe.Step()) == BE_SQLITE_ROW)
            {
            if ((++rows & 0xffu) == 0 && isInterrupted && isInterrupted())
                {
                m_categoryIndexProbe.Reset();
                m_categoryIndexProbe.ClearBindings();
                err = "Geometry query interrupted.";
                return false;
                }
            if (rows > kMaxBufferedCategoryRows)
                {
                sample.reset();
                break;
                }
            uint64_t const modelId = m_categoryIndexProbe.GetValueUInt64(1);
            if (m_spatialModelsHolder->m_spatial.count(modelId) == 0)
                continue;
            DRange3d const r = ReadPlacementRange3d(m_categoryIndexProbe);
            sample->push_back(CategorySpatialElement{
                m_categoryIndexProbe.GetValueUInt64(0),
                modelId,
                m_categoryIndexProbe.GetValueUInt64(14),
                !r.IsNull(),
                r});
            }
        m_categoryIndexProbe.Reset();
        m_categoryIndexProbe.ClearBindings();
        if (rc != BE_SQLITE_DONE && rc != BE_SQLITE_ROW)
            {
            err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
                ? "Geometry query interrupted while probing category index."
                : "Database error probing category index.";
            return false;
            }
        if (m_bufferedCategories.size() >= kMaxCachedModels)
            m_bufferedCategories.clear();
        cached = m_bufferedCategories.emplace(categoryId, std::move(sample)).first;
        }

    if (cached->second)
        outElements = &*cached->second;
    return true;
    }

static NonIndexedSpatialElement ReadNonIndexedSpatialElement(BeSQLite::Statement& stmt, DgnModelId modelId)
    {
    DRange3d const range = GeometryStreamCursorReader::ReadPlacementRange3d(stmt);
    return {
        stmt.GetValueId<DgnElementId>(0),
        modelId,
        !range.IsNull(),
        range,
        stmt.GetValueUInt64(14),
        stmt.IsColumnNull(15) ? 0ULL : stmt.GetValueUInt64(15)
    };
    }

bool GeometryStreamCursorReader::GetNonIndexedSpatialElements(
    bvector<NonIndexedSpatialElement> const*& outList,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    bool const hasStamp = SyncCursorMutationStamp();
    if (m_nonIndexedLoaded && m_nonIndexedElementsHolder != nullptr)
        {
        outList = m_nonIndexedElementsHolder.get();
        return true;
        }

    DbMutationStamp const stampBefore = m_cursorStamp;
    if (hasStamp && m_sharedNonIndexedCache != nullptr)
        {
        std::lock_guard<std::mutex> lock(m_sharedNonIndexedCache->m_mutex);
        if (m_sharedNonIndexedCache->m_elementsValid
            && m_sharedNonIndexedCache->m_stamp == stampBefore
            && m_sharedNonIndexedCache->m_elements != nullptr)
            {
            m_nonIndexedElementsHolder = m_sharedNonIndexedCache->m_elements;
            m_nonIndexedLoaded = true;
            outList = m_nonIndexedElementsHolder.get();
            return true;
            }
        }

    if (!EnsureSpatialModelsLoaded(err))
        return false;

    auto loaded = std::make_shared<bvector<NonIndexedSpatialElement>>();
    BeSQLite::Statement stmt;
    // Check InSpatialIndex / Origin_X (early columns) before GeometryStream (column 16)
    // to skip decoding large BLOB headers on the vast majority of indexed elements.
    DbResult rc = stmt.Prepare(m_db,
        "SELECT e.Id, e.ModelId,"
        " g.Origin_X, g.Origin_Y, g.Origin_Z, g.Yaw, g.Pitch, g.Roll,"
        " g.BBoxLow_X, g.BBoxLow_Y, g.BBoxLow_Z, g.BBoxHigh_X, g.BBoxHigh_Y, g.BBoxHigh_Z,"
        " e.ECClassId, g.CategoryId"
        " FROM bis_GeometricElement3d g"
        " JOIN bis_Element e ON e.Id = g.ElementId"
        " WHERE (g.InSpatialIndex IS NULL OR g.InSpatialIndex = 0 OR g.Origin_X IS NULL)"
        "   AND g.GeometryStream IS NOT NULL");
    if (rc != BE_SQLITE_OK)
        {
        err = "Failed to prepare nonindexed spatial 3D element query.";
        return false;
        }

    size_t rowCount = 0;
    while ((rc = stmt.Step()) == BE_SQLITE_ROW)
        {
        if ((++rowCount & 0x3ffu) == 0 && isInterrupted && isInterrupted())
            {
            err = "Geometry query interrupted while scanning nonindexed spatial elements.";
            return false;
            }
        DgnModelId modelId = stmt.GetValueId<DgnModelId>(1);
        if (m_spatialModelsHolder->m_spatial.count(modelId.GetValue()) == 0)
            continue;

        if (loaded->size() >= kMaxCandidateRows)
            {
            err = "Nonindexed spatial element count exceeds query candidate budget.";
            return false;
            }

        loaded->push_back(ReadNonIndexedSpatialElement(stmt, modelId));
        }

    if (rc != BE_SQLITE_DONE)
        {
        err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
            ? "Geometry query interrupted while scanning nonindexed spatial elements."
            : "Database error scanning nonindexed spatial 3D elements.";
        return false;
        }

    m_nonIndexedElementsHolder = loaded;
    m_nonIndexedLoaded = true;
    if (hasStamp && m_sharedNonIndexedCache != nullptr)
        {
        DbMutationStamp stampAfter;
        if (CaptureDbMutationStamp(m_db, stampAfter) && stampAfter == stampBefore)
            {
            std::lock_guard<std::mutex> lock(m_sharedNonIndexedCache->m_mutex);
            if (m_sharedNonIndexedCache->m_stamp != stampAfter)
                {
                m_sharedNonIndexedCache->m_stamp = stampAfter;
                m_sharedNonIndexedCache->m_spatialModelsValid = false;
                m_sharedNonIndexedCache->m_models3d.reset();
                }
            m_sharedNonIndexedCache->m_elements = loaded;
            m_sharedNonIndexedCache->m_elementsValid = true;
            }
        }
    outList = m_nonIndexedElementsHolder.get();
    return true;
    }

bool GeometryStreamCursorReader::GetNonIndexedSpatialElementsForModel(
    DgnModelId modelId,
    bvector<NonIndexedSpatialElement> const*& outList,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    static bvector<NonIndexedSpatialElement> const s_empty;
    outList = &s_empty;
    bool const hasStamp = SyncCursorMutationStamp();

    uint64_t const modelKey = modelId.GetValue();
    auto cached = m_nonIndexedByModel.find(modelKey);
    if (cached != m_nonIndexedByModel.end())
        {
        outList = &cached->second;
        return true;
        }

    if (!EnsureSpatialModelsLoaded(err))
        return false;
    if (m_spatialModelsHolder->m_spatial.count(modelKey) == 0)
        return true;

    // Adopt the shared cache if another query already populated it for this mutation stamp.
    if (!m_nonIndexedLoaded && hasStamp && m_sharedNonIndexedCache != nullptr)
        {
        std::lock_guard<std::mutex> lock(m_sharedNonIndexedCache->m_mutex);
        if (m_sharedNonIndexedCache->m_elementsValid
            && m_sharedNonIndexedCache->m_stamp == m_cursorStamp
            && m_sharedNonIndexedCache->m_elements != nullptr)
            {
            m_nonIndexedElementsHolder = m_sharedNonIndexedCache->m_elements;
            m_nonIndexedLoaded = true;
            }
        }

    // If the full nonindexed list was already loaded on this cursor (or shared cache), derive this model's slice without rescanning.
    if (m_nonIndexedLoaded && m_nonIndexedElementsHolder != nullptr)
        {
        bvector<NonIndexedSpatialElement> filtered;
        size_t scanned = 0;
        for (NonIndexedSpatialElement const& elem : *m_nonIndexedElementsHolder)
            {
            if ((++scanned & 0x3ffu) == 0 && isInterrupted && isInterrupted())
                {
                err = "Geometry query interrupted while filtering nonindexed spatial elements.";
                return false;
                }
            if (elem.m_modelId == modelId)
                filtered.push_back(elem);
            }
        if (m_nonIndexedByModel.size() >= kMaxCachedModels || m_nonIndexedByModelTotal + filtered.size() > kMaxCandidateRows)
            {
            m_nonIndexedByModel.clear();
            m_nonIndexedByModelTotal = 0;
            }
        m_nonIndexedByModelTotal += filtered.size();
        auto inserted = m_nonIndexedByModel.emplace(modelKey, std::move(filtered));
        outList = &inserted.first->second;
        return true;
        }

    if (!m_nonIndexedByModelStmt.IsPrepared())
        {
        DbResult prepRc = m_nonIndexedByModelStmt.Prepare(m_db,
            "SELECT e.Id, e.ModelId,"
            " g.Origin_X, g.Origin_Y, g.Origin_Z, g.Yaw, g.Pitch, g.Roll,"
            " g.BBoxLow_X, g.BBoxLow_Y, g.BBoxLow_Z, g.BBoxHigh_X, g.BBoxHigh_Y, g.BBoxHigh_Z,"
            " e.ECClassId, g.CategoryId"
            " FROM bis_Element e"
            " JOIN bis_GeometricElement3d g ON g.ElementId = e.Id"
            " WHERE e.ModelId = ?"
            "   AND (g.InSpatialIndex IS NULL OR g.InSpatialIndex = 0 OR g.Origin_X IS NULL)"
            "   AND g.GeometryStream IS NOT NULL");
        if (prepRc != BE_SQLITE_OK)
            {
            err = "Failed to prepare model-scoped nonindexed spatial 3D element query.";
            return false;
            }
        }

    m_nonIndexedByModelStmt.Reset();
    m_nonIndexedByModelStmt.ClearBindings();
    m_nonIndexedByModelStmt.BindUInt64(1, modelKey);

    bvector<NonIndexedSpatialElement> items;
    size_t rowCount = 0;
    DbResult rc = BE_SQLITE_OK;
    while ((rc = m_nonIndexedByModelStmt.Step()) == BE_SQLITE_ROW)
        {
        if ((++rowCount & 0x3ffu) == 0 && isInterrupted && isInterrupted())
            {
            m_nonIndexedByModelStmt.Reset();
            m_nonIndexedByModelStmt.ClearBindings();
            err = "Geometry query interrupted while scanning nonindexed spatial elements.";
            return false;
            }
        if (items.size() >= kMaxCandidateRows)
            {
            m_nonIndexedByModelStmt.Reset();
            m_nonIndexedByModelStmt.ClearBindings();
            err = "Nonindexed spatial element count exceeds query candidate budget.";
            return false;
            }
        items.push_back(ReadNonIndexedSpatialElement(m_nonIndexedByModelStmt, modelId));
        }

    m_nonIndexedByModelStmt.Reset();
    m_nonIndexedByModelStmt.ClearBindings();
    if (rc != BE_SQLITE_DONE)
        {
        err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
            ? "Geometry query interrupted while scanning nonindexed spatial elements."
            : "Database error scanning model-scoped nonindexed spatial 3D elements.";
        return false;
        }

    if (m_nonIndexedByModel.size() >= kMaxCachedModels || m_nonIndexedByModelTotal + items.size() > kMaxCandidateRows)
        {
        m_nonIndexedByModel.clear();
        m_nonIndexedByModelTotal = 0;
        }
    m_nonIndexedByModelTotal += items.size();
    auto inserted = m_nonIndexedByModel.emplace(modelKey, std::move(items));
    outList = &inserted.first->second;
    return true;
    }

} // namespace GeometryQuery

END_BENTLEY_DGN_NAMESPACE
