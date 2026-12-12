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

static bool TransformRange(TransformCR xform, DRange3dCR inRange, DRange3dR outRange)
    {
    if (inRange.IsNull())
        {
        outRange = DRange3d::NullRange();
        return false;
        }
    if (xform.IsIdentity())
        {
        outRange = inRange;
        return true;
        }
    DPoint3d corners[8];
    inRange.Get8Corners(corners);
    outRange = DRange3d::NullRange();
    for (int i = 0; i < 8; ++i)
        {
        DPoint3d p;
        xform.Multiply(p, corners[i]);
        outRange.Extend(p);
        }
    return !outRange.IsNull();
    }

static bool FlattenTo2dZZero(IGeometryR geom)
    {
    // Keep Z=0 in 2D model-local coordinates.
    Transform flatten = Transform::FromRowValues(
        1.0, 0.0, 0.0, 0.0,
        0.0, 1.0, 0.0, 0.0,
        0.0, 0.0, 0.0, 0.0);
    return geom.TryTransformInPlace(flatten);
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

    if (!transform.IsIdentity())
        {
        if (!geom->TryTransformInPlace(transform))
            {
            err = "Failed to apply element/part placement transform to geometry primitive.";
            return false;
            }
        }
    if (is2d)
        FlattenTo2dZZero(*geom);

    DRange3d range;
    if (geom->TryGetRange(range) && !range.IsNull())
        {
        if (is2d)
            {
            range.low.z = 0.0;
            range.high.z = 0.0;
            }
        entry.m_subRange = range;
        entry.m_hasSubRange = true;
        }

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
void GeometryStreamCursorReader::Reset()
    {
    m_elem3dMetaStmt.Finalize();
    m_elem3dStreamStmt.Finalize();
    m_elem2dMetaStmt.Finalize();
    m_elem2dStreamStmt.Finalize();
    m_partStmt.Finalize();
    m_partBBoxStmt.Finalize();
    m_geometryPartClassId.Invalidate();
    m_nonIndexedByModelStmt.Finalize();
    m_hasCursorStamp = false;
    m_cursorStamp = DbMutationStamp();
    m_spatialModelsLoaded = false;
    m_spatialModelsHolder.reset();
    m_nonIndexedLoaded = false;
    m_nonIndexedElementsHolder.reset();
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
            && m_sharedNonIndexedCache->m_spatialModelIds != nullptr)
            {
            m_spatialModelsHolder = m_sharedNonIndexedCache->m_spatialModelIds;
            m_spatialModelsLoaded = true;
            return true;
            }
        }

    auto loadedModels = std::make_shared<std::unordered_set<uint64_t>>();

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

        if (modelId.IsValid() && !isTemplate && !isNotSpatial)
            loadedModels->insert(modelId.GetValue());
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
            m_sharedNonIndexedCache->m_spatialModelIds = loadedModels;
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
    return m_spatialModelsHolder != nullptr && m_spatialModelsHolder->find(modelId.GetValue()) != m_spatialModelsHolder->end();
    }

bool GeometryStreamCursorReader::EnsureElem3dMetaStmt(Utf8StringR err)
    {
    if (m_elem3dMetaStmt.IsPrepared())
        return true;
    DbResult rc = m_elem3dMetaStmt.Prepare(m_db,
        "SELECT e.ModelId, g.CategoryId, g.InSpatialIndex,"
        " g.Origin_X, g.Origin_Y, g.Origin_Z, g.Yaw, g.Pitch, g.Roll,"
        " g.BBoxLow_X, g.BBoxLow_Y, g.BBoxLow_Z, g.BBoxHigh_X, g.BBoxHigh_Y, g.BBoxHigh_Z,"
        " (g.GeometryStream IS NOT NULL)"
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
        " (g.GeometryStream IS NOT NULL)"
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
    sql.Sprintf("SELECT %s, %s, %s, %s, %s, %s, %s FROM bis_Element e",
        selectExprs[0].c_str(),
        selectExprs[1].c_str(), selectExprs[2].c_str(), selectExprs[3].c_str(),
        selectExprs[4].c_str(), selectExprs[5].c_str(), selectExprs[6].c_str());
    for (ExtraJoinTable const& jt : extraTables)
        sql.append(Utf8PrintfString(" LEFT JOIN [%s] %s ON %s.[%s] = e.Id", jt.m_tableName.c_str(), jt.m_alias.c_str(), jt.m_alias.c_str(), jt.m_pkColumn.c_str()));
    sql.append(" WHERE e.Id = ? AND e.ECClassId IN (SELECT ClassId FROM ec_cache_ClassHierarchy WHERE BaseClassId = ?)");

    DbResult rc = m_partStmt.Prepare(m_db, sql.c_str());
    if (rc != BE_SQLITE_OK)
        {
        err = (rc == BE_SQLITE_INTERRUPT || m_db.IsInterrupted())
            ? "Geometry query interrupted while preparing GeometryPart read statement."
            : "Failed to prepare BisCore.GeometryPart read statement.";
        return false;
        }

    Utf8String bboxSql;
    bboxSql.Sprintf("SELECT %s, %s, %s, %s, %s, %s FROM bis_Element e",
        selectExprs[1].c_str(), selectExprs[2].c_str(), selectExprs[3].c_str(),
        selectExprs[4].c_str(), selectExprs[5].c_str(), selectExprs[6].c_str());
    for (ExtraJoinTable const& jt : extraTables)
        {
        if (jt.m_usedForBBox)
            bboxSql.append(Utf8PrintfString(" LEFT JOIN [%s] %s ON %s.[%s] = e.Id", jt.m_tableName.c_str(), jt.m_alias.c_str(), jt.m_alias.c_str(), jt.m_pkColumn.c_str()));
        }
    bboxSql.append(" WHERE e.Id = ? AND e.ECClassId IN (SELECT ClassId FROM ec_cache_ClassHierarchy WHERE BaseClassId = ?)");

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
    m_partBBoxStmt.BindId(2, m_geometryPartClassId);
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

    static constexpr size_t kMaxPartBBoxCacheEntries = 65536u;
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

bool GeometryStreamCursorReader::DecodeStreamBuffer(
    uint8_t const* rawData,
    size_t rawSize,
    DgnCategoryId categoryId,
    TransformCR baseTransform,
    bool is2d,
    bool allowPartInstances,
    bool deferPayloadSerialization,
    Utf8CP pathPrefix,
    bvector<PartDefinition>& ioParts,
    std::unordered_map<uint64_t, uint32_t>& ioPartIndexById,
    bvector<GeometryEntry>& outEntries,
    InterruptCheck const& isInterrupted,
    Utf8StringR err,
    SpatialRangeFilter const* rangeFilter,
    bool* outDeferredByBudget,
    EntryFilter const* entryFilter)
    {
    GeometryStreamIO::Reader reader(nullptr);
    // Always populate a valid category so Reader::Get(egOp, geomParams) never calls
    // DgnSubCategory::QueryCategoryId (which uses a cached ECSQL statement and risks deadlock).
    // For part-local streams (where categoryId is invalid) a sentinel ID suffices because we only
    // read subCategoryId / geometryClass and never call Resolve(). GeometryPart streams don't persist
    // a sub-category, so leave it unset there; part entries then inherit the instance's sub-category.
    Render::GeometryParams geomParams;
    geomParams.SetCategoryId(categoryId.IsValid() ? categoryId : DgnCategoryId(1ULL));
    if (!categoryId.IsValid())
        geomParams.SetSubCategoryId(DgnSubCategoryId());

    DRange3d currentSubRange = DRange3d::NullRange();
    bool hasCurrentSubRange = false;
    bool hasExplicitGeometryClass = false;
    size_t entrySeq = 0;
    size_t scannedOps = 0;
    static constexpr size_t kMaxScannedStreamOps = 4000000u;

    auto isPrunedByFilter = [&](DRange3dCR worldBox) -> bool
        {
        return rangeFilter != nullptr && !worldBox.IsNull() && !rangeFilter->m_queryBox.IsNull()
            && BoxDistance3d(rangeFilter->m_queryBox, worldBox) > rangeFilter->m_maxDistance;
        };

    auto matchesTopLevelEntryFilter = [&](uint64_t subCatId, uint32_t geomClass) -> bool
        {
        if (entryFilter == nullptr || !allowPartInstances)
            return true;
        if (entryFilter->m_hasSubCategoryId && subCatId != entryFilter->m_subCategoryId)
            return false;
        if (entryFilter->m_hasGeometryClass && geomClass != entryFilter->m_geometryClass)
            return false;
        return true;
        };

    auto partMatchesEntryFilter = [&](PartDefinition const& part, uint64_t instSubCatId, uint32_t instGeomClass) -> bool
        {
        if (entryFilter == nullptr || !allowPartInstances)
            return true;
        for (GeometryEntry const& pe : part.m_entries)
            {
            uint64_t const resolvedSubCat = (pe.m_subCategoryId != 0) ? pe.m_subCategoryId : instSubCatId;
            uint32_t const resolvedClass = pe.m_hasExplicitGeometryClass ? pe.m_geometryClass : instGeomClass;
            if (entryFilter->m_hasSubCategoryId && resolvedSubCat != entryFilter->m_subCategoryId)
                continue;
            if (entryFilter->m_hasGeometryClass && resolvedClass != entryFilter->m_geometryClass)
                continue;
            return true;
            }
        return false;
        };

    auto checkEntryBudget = [&]() -> bool
        {
        if (outEntries.size() >= kMaxEntriesPerValue)
            {
            if (outDeferredByBudget != nullptr)
                *outDeferredByBudget = true;
            err = "GeometryStream entry count exceeds work budget.";
            return false;
            }
        return true;
        };

    GeometryStreamIO::Collection collection(rawData, rawSize);
    for (GeometryStreamIO::Operation const& egOp : collection)
        {
        if (++scannedOps > kMaxScannedStreamOps)
            {
            err = "GeometryStream operation count exceeds work budget.";
            return false;
            }
        if (((scannedOps & 0x3ffu) == 0 || rangeFilter == nullptr) && isInterrupted && isInterrupted())
            {
            err = "Geometry query interrupted during stream decode.";
            return false;
            }

        switch (egOp.m_opCode)
            {
            case GeometryStreamIO::OpCode::Header:
                break;

            case GeometryStreamIO::OpCode::BasicSymbology:
                // Update GeometryParams metadata (subcategory / geometry class) WITHOUT calling Resolve().
                reader.Get(egOp, geomParams);
                hasExplicitGeometryClass = true;
                break;

            case GeometryStreamIO::OpCode::Material:
            case GeometryStreamIO::OpCode::Pattern:
            case GeometryStreamIO::OpCode::AreaFill:
            case GeometryStreamIO::OpCode::LineStyleModifiers:
                // Update GeometryParams metadata WITHOUT calling Resolve().
                reader.Get(egOp, geomParams);
                break;

            case GeometryStreamIO::OpCode::SubGraphicRange:
                {
                DRange3d localSubRange;
                if (reader.Get(egOp, localSubRange) && !localSubRange.IsNull())
                    {
                    currentSubRange = localSubRange;
                    hasCurrentSubRange = true;
                    }
                else
                    {
                    hasCurrentSubRange = false;
                    }
                break;
                }

            case GeometryStreamIO::OpCode::GeometryPartInstance:
                {
                if (!allowPartInstances)
                    {
                    err = "Nested GeometryPartInstance inside a GeometryPart is not supported.";
                    return false;
                    }

                DgnGeometryPartId partId;
                Transform partToElem = Transform::FromIdentity();
                if (!reader.Get(egOp, partId, partToElem) || !partId.IsValid())
                    {
                    err = "Malformed GeometryPartInstance entry in GeometryStream.";
                    return false;
                    }

                Transform const instTransform = Transform::FromProduct(baseTransform, partToElem);
                auto it = ioPartIndexById.find(partId.GetValue());

                if (rangeFilter != nullptr)
                    {
                    DRange3d instWorldBox = DRange3d::NullRange();
                    bool hasInstWorldBox = false;
                    if (hasCurrentSubRange)
                        {
                        hasInstWorldBox = TransformRange(baseTransform, currentSubRange, instWorldBox);
                        }
                    else if (it != ioPartIndexById.end())
                        {
                        if (!ioParts[it->second].m_localBox.IsNull())
                            hasInstWorldBox = TransformRange(instTransform, ioParts[it->second].m_localBox, instWorldBox);
                        }
                    else
                        {
                        DRange3d partLocalBox = DRange3d::NullRange();
                        bool hasPartLocalBox = false;
                        if (!ReadPartLocalBBox(partId, partLocalBox, hasPartLocalBox, err))
                            return false;
                        if (hasPartLocalBox)
                            hasInstWorldBox = TransformRange(instTransform, partLocalBox, instWorldBox);
                        }

                    if (hasInstWorldBox && isPrunedByFilter(instWorldBox))
                        {
                        hasCurrentSubRange = false;
                        break;
                        }
                    }

                if (!checkEntryBudget())
                    return false;

                size_t const thisEntrySeq = entrySeq++;
                uint64_t const instSubCatId = geomParams.GetSubCategoryId().GetValueUnchecked();
                uint32_t const instGeomClass = static_cast<uint32_t>(geomParams.GetGeometryClass());

                uint32_t partIdx = UINT32_MAX;
                if (it != ioPartIndexById.end())
                    {
                    partIdx = it->second;
                    if (!partMatchesEntryFilter(ioParts[partIdx], instSubCatId, instGeomClass))
                        {
                        hasCurrentSubRange = false;
                        break;
                        }
                    }
                else
                    {
                    std::shared_ptr<PartDefinition> cachedPart;
                    if (!ReadPartDefinition(partId, cachedPart, isInterrupted, err, deferPayloadSerialization))
                        return false;
                    if (!partMatchesEntryFilter(*cachedPart, instSubCatId, instGeomClass))
                        {
                        hasCurrentSubRange = false;
                        break;
                        }
                    if (ioParts.size() >= kMaxPartDefinitionsPerValue)
                        {
                        if (outDeferredByBudget != nullptr)
                            *outDeferredByBudget = true;
                        err = "Referenced GeometryPart count exceeds budget.";
                        return false;
                        }
                    partIdx = static_cast<uint32_t>(ioParts.size());
                    ioPartIndexById.emplace(partId.GetValue(), partIdx);
                    ioParts.push_back(*cachedPart);
                    }

                GeometryEntry inst;
                inst.m_kind = EntryKind::PartInstance;
                inst.m_partIndex = partIdx;
                inst.m_subCategoryId = instSubCatId;
                inst.m_geometryClass = instGeomClass;
                inst.m_hasExplicitGeometryClass = hasExplicitGeometryClass;
                inst.m_transform = instTransform;
                inst.m_entryPath.Sprintf("%s%zu", pathPrefix, thisEntrySeq);
                if (hasCurrentSubRange)
                    {
                    inst.m_hasSubRange = TransformRange(baseTransform, currentSubRange, inst.m_subRange);
                    if (is2d && inst.m_hasSubRange)
                        {
                        inst.m_subRange.low.z = 0.0;
                        inst.m_subRange.high.z = 0.0;
                        }
                    }
                else if (!ioParts[partIdx].m_localBox.IsNull())
                    {
                    inst.m_hasSubRange = TransformRange(inst.m_transform, ioParts[partIdx].m_localBox, inst.m_subRange);
                    if (is2d && inst.m_hasSubRange)
                        {
                        inst.m_subRange.low.z = 0.0;
                        inst.m_subRange.high.z = 0.0;
                        }
                    }
                outEntries.push_back(std::move(inst));
                hasCurrentSubRange = false;
                break;
                }

            case GeometryStreamIO::OpCode::ParasolidBRep:
                {
                DRange3d subWorldBox = DRange3d::NullRange();
                bool const hasSubWorldBox = hasCurrentSubRange && TransformRange(baseTransform, currentSubRange, subWorldBox);
                if (hasSubWorldBox && isPrunedByFilter(subWorldBox))
                    {
                    hasCurrentSubRange = false;
                    break;
                    }
                size_t const thisEntrySeq = entrySeq++;
                uint64_t const subCatId = geomParams.GetSubCategoryId().GetValueUnchecked();
                uint32_t const geomClass = static_cast<uint32_t>(geomParams.GetGeometryClass());
                if (!matchesTopLevelEntryFilter(subCatId, geomClass))
                    {
                    hasCurrentSubRange = false;
                    break;
                    }
                if (!checkEntryBudget())
                    return false;

                GeometryEntry entry;
                entry.m_kind = EntryKind::BRepEntity;
                entry.m_subCategoryId = subCatId;
                entry.m_geometryClass = geomClass;
                entry.m_hasExplicitGeometryClass = hasExplicitGeometryClass;
                entry.m_transform = baseTransform;
                entry.m_entryPath.Sprintf("%s%zu", pathPrefix, thisEntrySeq);
                if (egOp.m_data == nullptr || egOp.m_dataSize == 0)
                    {
                    err = "Empty ParasolidBRep payload in GeometryStream.";
                    return false;
                    }
                entry.m_payload.assign(egOp.m_data, egOp.m_data + egOp.m_dataSize);
                if (hasSubWorldBox)
                    {
                    entry.m_hasSubRange = true;
                    entry.m_subRange = subWorldBox;
                    }
                outEntries.push_back(std::move(entry));
                hasCurrentSubRange = false;
                break;
                }

            case GeometryStreamIO::OpCode::TextString:
                {
                if (rangeFilter != nullptr)
                    {
                    hasCurrentSubRange = false;
                    break;
                    }
                size_t const thisEntrySeq = entrySeq++;
                uint64_t const subCatId = geomParams.GetSubCategoryId().GetValueUnchecked();
                uint32_t const geomClass = static_cast<uint32_t>(geomParams.GetGeometryClass());
                if (!matchesTopLevelEntryFilter(subCatId, geomClass))
                    {
                    hasCurrentSubRange = false;
                    break;
                    }
                if (!checkEntryBudget())
                    return false;
                // Do NOT call Reader::Get(egOp, TextStringR) / TextString::Create(m_db),
                // which would access DgnDb fonts/caches. Record non-mathematical metadata cleanly.
                GeometryEntry entry;
                entry.m_kind = EntryKind::TextString;
                entry.m_subCategoryId = subCatId;
                entry.m_geometryClass = geomClass;
                entry.m_hasExplicitGeometryClass = hasExplicitGeometryClass;
                entry.m_entryPath.Sprintf("%s%zu", pathPrefix, thisEntrySeq);
                if (hasCurrentSubRange)
                    entry.m_hasSubRange = TransformRange(baseTransform, currentSubRange, entry.m_subRange);
                outEntries.push_back(std::move(entry));
                hasCurrentSubRange = false;
                break;
                }

            case GeometryStreamIO::OpCode::Image:
                {
                if (rangeFilter != nullptr)
                    {
                    hasCurrentSubRange = false;
                    break;
                    }
                size_t const thisEntrySeq = entrySeq++;
                uint64_t const subCatId = geomParams.GetSubCategoryId().GetValueUnchecked();
                uint32_t const geomClass = static_cast<uint32_t>(geomParams.GetGeometryClass());
                if (!matchesTopLevelEntryFilter(subCatId, geomClass))
                    {
                    hasCurrentSubRange = false;
                    break;
                    }
                if (!checkEntryBudget())
                    return false;
                GeometryEntry entry;
                entry.m_kind = EntryKind::Image;
                entry.m_subCategoryId = subCatId;
                entry.m_geometryClass = geomClass;
                entry.m_hasExplicitGeometryClass = hasExplicitGeometryClass;
                entry.m_entryPath.Sprintf("%s%zu", pathPrefix, thisEntrySeq);
                if (hasCurrentSubRange)
                    entry.m_hasSubRange = TransformRange(baseTransform, currentSubRange, entry.m_subRange);
                outEntries.push_back(std::move(entry));
                hasCurrentSubRange = false;
                break;
                }

            case GeometryStreamIO::OpCode::PointPrimitive2d:
            case GeometryStreamIO::OpCode::PointPrimitive:
            case GeometryStreamIO::OpCode::ArcPrimitive:
            case GeometryStreamIO::OpCode::CurvePrimitive:
            case GeometryStreamIO::OpCode::CurveVector:
            case GeometryStreamIO::OpCode::Polyface:
            case GeometryStreamIO::OpCode::SolidPrimitive:
            case GeometryStreamIO::OpCode::BsplineSurface:
                {
                DRange3d subWorldBox = DRange3d::NullRange();
                bool const hasSubWorldBox = hasCurrentSubRange && TransformRange(baseTransform, currentSubRange, subWorldBox);
                if (hasSubWorldBox && isPrunedByFilter(subWorldBox))
                    {
                    hasCurrentSubRange = false;
                    break;
                    }
                size_t const thisEntrySeq = entrySeq++;
                uint64_t const subCatId = geomParams.GetSubCategoryId().GetValueUnchecked();
                uint32_t const geomClass = static_cast<uint32_t>(geomParams.GetGeometryClass());
                if (!matchesTopLevelEntryFilter(subCatId, geomClass))
                    {
                    hasCurrentSubRange = false;
                    break;
                    }
                if (!checkEntryBudget())
                    return false;

                GeometricPrimitivePtr prim;
                if (!reader.Get(egOp, prim, true) || !prim.IsValid())
                    {
                    err = "Failed to decode geometry primitive from GeometryStream.";
                    return false;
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

                GeometryEntry entry;
                entry.m_subCategoryId = subCatId;
                entry.m_geometryClass = geomClass;
                entry.m_hasExplicitGeometryClass = hasExplicitGeometryClass;
                entry.m_entryPath.Sprintf("%s%zu", pathPrefix, thisEntrySeq);
                if (!ClassifyAndPackIGeometry(igeom, baseTransform, is2d, deferPayloadSerialization, entry, err))
                    return false;
                if (hasSubWorldBox && !entry.m_hasSubRange)
                    {
                    entry.m_hasSubRange = true;
                    entry.m_subRange = subWorldBox;
                    }
                if (entry.m_hasSubRange && isPrunedByFilter(entry.m_subRange))
                    {
                    hasCurrentSubRange = false;
                    break;
                    }
                outEntries.push_back(std::move(entry));
                hasCurrentSubRange = false;
                break;
                }

            default:
                break;
            }
        }

    return true;
    }

bool GeometryStreamCursorReader::ReadPartDefinition(
    DgnGeometryPartId partId,
    std::shared_ptr<PartDefinition>& outPart,
    InterruptCheck const& isInterrupted,
    Utf8StringR err,
    bool deferPayloadSerialization)
    {
    uint64_t const partKey = partId.GetValue();
    auto it = m_partCache.find(partKey);
    if (it != m_partCache.end())
        {
        ++m_partCacheHits;
        m_partLru.splice(m_partLru.begin(), m_partLru, it->second);
        if (!deferPayloadSerialization)
            {
            for (GeometryEntry& pe : it->second->m_part->m_entries)
                {
                if (pe.m_payload.empty() && pe.m_liveGeom.IsValid())
                    {
                    size_t const before = pe.EstimateMemoryBytes();
                    BentleyGeometryFlatBuffer::GeometryToBytes(*pe.m_liveGeom, pe.m_payload);
                    if (pe.m_payload.empty())
                        {
                        err = "Failed to serialize cached GeometryPart entry to FlatBuffer.";
                        return false;
                        }
                    size_t const after = pe.EstimateMemoryBytes();
                    if (after > before)
                        {
                        size_t const delta = after - before;
                        it->second->m_bytes += delta;
                        m_partCacheBytes += delta;
                        }
                    }
                }
            while (m_partLru.size() > 1 && m_partCacheBytes > kMaxCursorCacheBytes)
                {
                auto const& victim = m_partLru.back();
                m_partCacheBytes = (m_partCacheBytes >= victim.m_bytes) ? (m_partCacheBytes - victim.m_bytes) : 0;
                m_partCache.erase(victim.m_partId);
                m_partLru.pop_back();
                }
            }
        outPart = it->second->m_part;
        return true;
        }

    if (!EnsurePartStmt(err))
        return false;

    m_partStmt.Reset();
    m_partStmt.ClearBindings();
    m_partStmt.BindId(1, partId);
    m_partStmt.BindId(2, m_geometryPartClassId);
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

    auto part = std::make_shared<PartDefinition>();
    part->m_partId = partId.GetValue();
    if (!m_partStmt.IsColumnNull(1) && !m_partStmt.IsColumnNull(2) && !m_partStmt.IsColumnNull(3)
        && !m_partStmt.IsColumnNull(4) && !m_partStmt.IsColumnNull(5) && !m_partStmt.IsColumnNull(6))
        {
        part->m_localBox = DRange3d::From(
            DPoint3d::FromXYZ(m_partStmt.GetValueDouble(1), m_partStmt.GetValueDouble(2), m_partStmt.GetValueDouble(3)),
            DPoint3d::FromXYZ(m_partStmt.GetValueDouble(4), m_partStmt.GetValueDouble(5), m_partStmt.GetValueDouble(6)));
        }

    GeometryStream stream;
    bool hasStream = false;
    if (!m_partStmt.IsColumnNull(0))
        {
        int const blobSize = m_partStmt.GetColumnBytes(0);
        void const* blob = m_partStmt.GetValueBlob(0);
        if (blob != nullptr && blobSize > 0)
            {
            if (DgnDbStatus::Success != stream.ReadGeometryStream(m_snappy, blob, blobSize))
                {
                m_partStmt.Reset();
                m_partStmt.ClearBindings();
                err.Sprintf("Failed to decompress GeometryStream for GeometryPart 0x%" PRIx64 ".", partId.GetValue());
                return false;
                }
            hasStream = true;
            ++m_streamDecodesCount;
            }
        }
    m_partStmt.Reset();
    m_partStmt.ClearBindings();

    if (hasStream)
        {
        bvector<PartDefinition> unusedParts;
        std::unordered_map<uint64_t, uint32_t> unusedMap;
        // Parts are decoded in part-local coordinates (Identity transform) and reused across all instances.
        if (!DecodeStreamBuffer(
                stream.GetData(),
                stream.GetSize(),
                DgnCategoryId(),
                Transform::FromIdentity(),
                false,
                false, // nested GeometryPartInstance inside GeometryPart is unsupported
                deferPayloadSerialization,
                "",
                unusedParts,
                unusedMap,
                part->m_entries,
                isInterrupted,
                err))
            return false;

        if (part->m_localBox.IsNull())
            {
            for (auto const& pe : part->m_entries)
                {
                if (pe.m_hasSubRange && !pe.m_subRange.IsNull())
                    part->m_localBox.Extend(pe.m_subRange);
                }
            }
        }

    size_t const partBytes = part->EstimateMemoryBytes();
    if (partBytes <= kMaxCursorCacheBytes)
        {
        while (!m_partLru.empty() && m_partCacheBytes + partBytes > kMaxCursorCacheBytes)
            {
            auto const& victim = m_partLru.back();
            m_partCacheBytes = (m_partCacheBytes >= victim.m_bytes) ? (m_partCacheBytes - victim.m_bytes) : 0;
            m_partCache.erase(victim.m_partId);
            m_partLru.pop_back();
            }
        m_partLru.push_front(PartCacheEntry{partKey, partBytes, part});
        m_partCache.emplace(partKey, m_partLru.begin());
        m_partCacheBytes += partBytes;
        }

    outPart = std::move(part);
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
    EntryFilter const* entryFilter)
    {
    if (outDeferredByBudget != nullptr)
        *outDeferredByBudget = false;

    // Part caches are validated once per element read rather than per part lookup;
    // no writes can occur on this connection while a single element is decoded.
    SyncCursorMutationStamp();

    outValue = GeometryQueryValue();
    outValue.m_frame = meta.m_frame;
    outValue.m_coordDim = meta.m_coordDim;
    outValue.m_sourceKind = SourceKind::ElementStream;
    if (meta.m_hasPlacement && !meta.m_placementRange.IsNull())
        {
        outValue.m_bbox = meta.m_placementRange;
        outValue.m_hasBBox = true;
        }

    if (!meta.m_hasGeometryStream)
        {
        outValue.RecomputeFlagsAndBBox();
        return true;
        }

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
        outValue.RecomputeFlagsAndBBox();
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
        outValue.RecomputeFlagsAndBBox();
        return true;
        }

    int blobSize = streamStmt->GetColumnBytes(0);
    void const* blob = streamStmt->GetValueBlob(0);
    if (blob == nullptr || blobSize <= 0)
        {
        streamStmt->Reset();
        streamStmt->ClearBindings();
        outValue.RecomputeFlagsAndBBox();
        return true;
        }

    GeometryStream stream;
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

    // Fast opcode pre-check before touching SQLite for huge elements when no spatial cutoff exists yet:
    // if total geometry entries exceed kMaxEntriesPerValue or distinct GeometryPart references exceed
    // kMaxPartDefinitionsPerValue, defer immediately in ~1-2 ms so the caller can establish a tight
    // distance bound and re-evaluate with spatial pruning.
    if (rangeFilter == nullptr && outDeferredByBudget != nullptr && stream.GetSize() > 65536u)
        {
        size_t entryOps = 0;
        size_t partInstOps = 0;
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
                    ++partInstOps;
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

    std::unordered_map<uint64_t, uint32_t> partIndexById;
    if (!DecodeStreamBuffer(
            stream.GetData(),
            stream.GetSize(),
            meta.m_categoryId,
            meta.m_hasPlacement ? meta.m_placementTransform : Transform::FromIdentity(),
            !meta.m_is3d,
            true,
            deferPayloadSerialization,
            "",
            outValue.m_parts,
            partIndexById,
            outValue.m_entries,
            isInterrupted,
            err,
            rangeFilter,
            outDeferredByBudget,
            entryFilter))
        return false;

    // Infer OGC root type when element contains a single lossless OGC primitive.
    if (outValue.m_parts.empty() && outValue.m_entries.size() == 1 && outValue.m_entries[0].m_ogcType != OgcType::None)
        outValue.m_ogcRootType = outValue.m_entries[0].m_ogcType;

    outValue.RecomputeFlagsAndBBox();
    return true;
    }

static void PopulateNonIndexedSpatialElement(
    BeSQLite::Statement& stmt,
    DgnModelId modelId,
    NonIndexedSpatialElement& item)
    {
    item.m_elementId = stmt.GetValueId<DgnElementId>(0);
    item.m_modelId = modelId;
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
        item.m_range = placement.CalculateRange();
        item.m_hasRange = !item.m_range.IsNull();
        }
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
        " g.BBoxLow_X, g.BBoxLow_Y, g.BBoxLow_Z, g.BBoxHigh_X, g.BBoxHigh_Y, g.BBoxHigh_Z"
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
        if (m_spatialModelsHolder == nullptr || m_spatialModelsHolder->find(modelId.GetValue()) == m_spatialModelsHolder->end())
            continue;

        if (loaded->size() >= kMaxCandidateRows)
            {
            err = "Nonindexed spatial element count exceeds query candidate budget.";
            return false;
            }

        NonIndexedSpatialElement item;
        PopulateNonIndexedSpatialElement(stmt, modelId, item);
        loaded->push_back(item);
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
                m_sharedNonIndexedCache->m_spatialModelIds.reset();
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
    if (m_spatialModelsHolder == nullptr || m_spatialModelsHolder->find(modelKey) == m_spatialModelsHolder->end())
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
        for (NonIndexedSpatialElement const& elem : *m_nonIndexedElementsHolder)
            {
            if (elem.m_modelId == modelId)
                filtered.push_back(elem);
            }
        if (m_nonIndexedByModel.size() >= 256u || m_nonIndexedByModelTotal + filtered.size() > kMaxCandidateRows)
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
            " g.BBoxLow_X, g.BBoxLow_Y, g.BBoxLow_Z, g.BBoxHigh_X, g.BBoxHigh_Y, g.BBoxHigh_Z"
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
        NonIndexedSpatialElement item;
        PopulateNonIndexedSpatialElement(m_nonIndexedByModelStmt, modelId, item);
        items.push_back(item);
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

    if (m_nonIndexedByModel.size() >= 256u || m_nonIndexedByModelTotal + items.size() > kMaxCandidateRows)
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
