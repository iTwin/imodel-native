/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include "DgnPlatformInternal.h"
#include "GeometryQueryReader.h"
#include <cmath>

BEGIN_BENTLEY_DGN_NAMESPACE

namespace GeometryQuery {

namespace {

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

static bool ClassifyAndPackIGeometry(
    IGeometryPtr geom,
    TransformCR transform,
    bool is2d,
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
                else if (cv->GetBoundaryType() == CurveVector::BOUNDARY_TYPE_Outer
                    || cv->GetBoundaryType() == CurveVector::BOUNDARY_TYPE_ParityRegion)
                    {
                    entry.m_kind = EntryKind::Polygon;
                    entry.m_ogcType = OgcType::Polygon;
                    }
                else
                    {
                    entry.m_kind = EntryKind::CurveVector;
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

    BentleyGeometryFlatBuffer::GeometryToBytes(*geom, entry.m_payload);
    if (entry.m_payload.empty())
        {
        err = "Failed to serialize geometry entry to FlatBuffer.";
        return false;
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
    m_spatialModelsLoaded = false;
    m_spatialModelIds.clear();
    m_nonIndexedLoaded = false;
    m_nonIndexedElements.clear();
    m_partCache.clear();
    m_partCacheBytes = 0;
    m_streamDecodesCount = 0;
    m_partCacheHits = 0;
    }

bool GeometryStreamCursorReader::EnsureSpatialModelsLoaded(Utf8StringR err)
    {
    if (m_spatialModelsLoaded)
        return true;

    ECSqlStatement stmt;
    ECSqlStatus status = stmt.Prepare(m_db, "SELECT ECInstanceId, IsTemplate, IsNotSpatiallyLocated FROM BisCore.GeometricModel3d");
    bool hasNotSpatiallyLocated = status.IsSuccess();
    if (!hasNotSpatiallyLocated)
        {
        // Pre-BisCore 1.0.8 fallback where IsNotSpatiallyLocated does not exist.
        status = stmt.Prepare(m_db, "SELECT ECInstanceId, IsTemplate FROM BisCore.GeometricModel3d");
        if (!status.IsSuccess())
            {
            err = "Failed to query BisCore.GeometricModel3d spatial model classification.";
            return false;
            }
        }

    while (stmt.Step() == BE_SQLITE_ROW)
        {
        DgnModelId modelId = stmt.GetValue(0).GetId<DgnModelId>();
        bool isTemplate = !stmt.GetValue(1).IsNull() && stmt.GetValue(1).GetBoolean();
        bool isNotSpatial = hasNotSpatiallyLocated && !stmt.GetValue(2).IsNull() && stmt.GetValue(2).GetBoolean();
        if (modelId.IsValid() && !isTemplate && !isNotSpatial)
            m_spatialModelIds.insert(modelId.GetValue());
        }

    m_spatialModelsLoaded = true;
    return true;
    }

bool GeometryStreamCursorReader::IsModelSpatiallyLocated(DgnModelId modelId, Utf8StringR err)
    {
    if (!modelId.IsValid())
        return false;
    if (!EnsureSpatialModelsLoaded(err))
        return false;
    return m_spatialModelIds.find(modelId.GetValue()) != m_spatialModelIds.end();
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
    if (m_partStmt.IsPrepared())
        return true;
    ECSqlStatus status = m_partStmt.Prepare(m_db,
        "SELECT GeometryStream, BBoxLow, BBoxHigh FROM BisCore.GeometryPart WHERE ECInstanceId = ?");
    if (!status.IsSuccess())
        {
        err = "Failed to prepare BisCore.GeometryPart read statement.";
        return false;
        }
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

        bool const isSpatialModel = IsModelSpatiallyLocated(outMeta.m_modelId, err);
        if (!err.empty())
            return false;
        outMeta.m_frame = isSpatialModel
            ? GeometryFrame{FrameKind::Spatial3d, 0, 0}
            : GeometryFrame{FrameKind::ModelLocal3d, outMeta.m_modelId.GetValue(), 0};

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
        return true;
        }
    if (rc != BE_SQLITE_DONE)
        {
        err = "Database error reading 3D element metadata.";
        return false;
        }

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
        return true;
        }
    if (rc != BE_SQLITE_DONE)
        {
        err = "Database error reading 2D element metadata.";
        return false;
        }

    return false;
    }

bool GeometryStreamCursorReader::DecodeStreamBuffer(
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
    Utf8StringR err)
    {
    GeometryStreamIO::Reader reader(m_db);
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
    size_t entrySeq = 0;

    GeometryStreamIO::Collection collection(rawData, rawSize);
    for (GeometryStreamIO::Operation const& egOp : collection)
        {
        if (isInterrupted && isInterrupted())
            {
            err = "Geometry query interrupted during stream decode.";
            return false;
            }
        if (outEntries.size() >= kMaxEntriesPerValue)
            {
            err = "GeometryStream entry count exceeds work budget.";
            return false;
            }

        switch (egOp.m_opCode)
            {
            case GeometryStreamIO::OpCode::Header:
                break;

            case GeometryStreamIO::OpCode::BasicSymbology:
            case GeometryStreamIO::OpCode::Material:
            case GeometryStreamIO::OpCode::Pattern:
            case GeometryStreamIO::OpCode::AreaFill:
            case GeometryStreamIO::OpCode::LineStyleModifiers:
                // Update GeometryParams metadata (subcategory / geometry class) WITHOUT calling Resolve().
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

                uint32_t partIdx = UINT32_MAX;
                auto it = ioPartIndexById.find(partId.GetValue());
                if (it != ioPartIndexById.end())
                    {
                    partIdx = it->second;
                    }
                else
                    {
                    if (ioParts.size() >= kMaxPartDefinitionsPerValue)
                        {
                        err = "Referenced GeometryPart count exceeds budget.";
                        return false;
                        }
                    std::shared_ptr<PartDefinition> cachedPart;
                    if (!ReadPartDefinition(partId, cachedPart, isInterrupted, err))
                        return false;
                    partIdx = static_cast<uint32_t>(ioParts.size());
                    ioPartIndexById.emplace(partId.GetValue(), partIdx);
                    ioParts.push_back(*cachedPart);
                    }

                GeometryEntry inst;
                inst.m_kind = EntryKind::PartInstance;
                inst.m_partIndex = partIdx;
                inst.m_subCategoryId = geomParams.GetSubCategoryId().GetValueUnchecked();
                inst.m_geometryClass = static_cast<uint32_t>(geomParams.GetGeometryClass());
                inst.m_transform = Transform::FromProduct(baseTransform, partToElem);
                inst.m_entryPath.Sprintf("%s%zu", pathPrefix, entrySeq++);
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
                GeometryEntry entry;
                entry.m_kind = EntryKind::BRepEntity;
                entry.m_subCategoryId = geomParams.GetSubCategoryId().GetValueUnchecked();
                entry.m_geometryClass = static_cast<uint32_t>(geomParams.GetGeometryClass());
                entry.m_transform = baseTransform;
                entry.m_entryPath.Sprintf("%s%zu", pathPrefix, entrySeq++);
                if (egOp.m_data == nullptr || egOp.m_dataSize == 0)
                    {
                    err = "Empty ParasolidBRep payload in GeometryStream.";
                    return false;
                    }
                entry.m_payload.assign(egOp.m_data, egOp.m_data + egOp.m_dataSize);
                if (hasCurrentSubRange)
                    entry.m_hasSubRange = TransformRange(baseTransform, currentSubRange, entry.m_subRange);
                outEntries.push_back(std::move(entry));
                hasCurrentSubRange = false;
                break;
                }

            case GeometryStreamIO::OpCode::TextString:
                {
                // Do NOT call Reader::Get(egOp, TextStringR) / TextString::Create(m_db),
                // which would access DgnDb fonts/caches. Record non-mathematical metadata cleanly.
                GeometryEntry entry;
                entry.m_kind = EntryKind::TextString;
                entry.m_subCategoryId = geomParams.GetSubCategoryId().GetValueUnchecked();
                entry.m_geometryClass = static_cast<uint32_t>(geomParams.GetGeometryClass());
                entry.m_entryPath.Sprintf("%s%zu", pathPrefix, entrySeq++);
                if (hasCurrentSubRange)
                    entry.m_hasSubRange = TransformRange(baseTransform, currentSubRange, entry.m_subRange);
                outEntries.push_back(std::move(entry));
                hasCurrentSubRange = false;
                break;
                }

            case GeometryStreamIO::OpCode::Image:
                {
                GeometryEntry entry;
                entry.m_kind = EntryKind::Image;
                entry.m_subCategoryId = geomParams.GetSubCategoryId().GetValueUnchecked();
                entry.m_geometryClass = static_cast<uint32_t>(geomParams.GetGeometryClass());
                entry.m_entryPath.Sprintf("%s%zu", pathPrefix, entrySeq++);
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
                entry.m_subCategoryId = geomParams.GetSubCategoryId().GetValueUnchecked();
                entry.m_geometryClass = static_cast<uint32_t>(geomParams.GetGeometryClass());
                entry.m_entryPath.Sprintf("%s%zu", pathPrefix, entrySeq++);
                if (!ClassifyAndPackIGeometry(igeom, baseTransform, is2d, entry, err))
                    return false;
                if (hasCurrentSubRange && !entry.m_hasSubRange)
                    entry.m_hasSubRange = TransformRange(baseTransform, currentSubRange, entry.m_subRange);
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
    Utf8StringR err)
    {
    auto it = m_partCache.find(partId.GetValue());
    if (it != m_partCache.end())
        {
        ++m_partCacheHits;
        outPart = it->second;
        return true;
        }

    if (!EnsurePartStmt(err))
        return false;

    m_partStmt.Reset();
    m_partStmt.ClearBindings();
    m_partStmt.BindId(1, partId);
    DbResult rc = m_partStmt.Step();
    if (rc != BE_SQLITE_ROW)
        {
        err.Sprintf("Referenced GeometryPart 0x%" PRIx64 " does not exist.", partId.GetValue());
        return false;
        }

    int blobSize = 0;
    void const* blob = m_partStmt.GetValue(0).GetBlob(&blobSize);
    auto part = std::make_shared<PartDefinition>();
    part->m_partId = partId.GetValue();
    if (!m_partStmt.GetValue(1).IsNull() && !m_partStmt.GetValue(2).IsNull())
        {
        part->m_localBox = DRange3d::From(m_partStmt.GetValue(1).GetPoint3d(), m_partStmt.GetValue(2).GetPoint3d());
        }

    if (blob != nullptr && blobSize > 0)
        {
        GeometryStream stream;
        if (DgnDbStatus::Success != stream.ReadGeometryStream(m_snappy, m_db, blob, blobSize))
            {
            err.Sprintf("Failed to decompress GeometryStream for GeometryPart 0x%" PRIx64 ".", partId.GetValue());
            return false;
            }
        ++m_streamDecodesCount;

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

    size_t partBytes = part->EstimateMemoryBytes();
    if (partBytes <= kMaxCursorCacheBytes)
        {
        if (m_partCacheBytes + partBytes > kMaxCursorCacheBytes)
            {
            // Evict cache cleanly to stay strictly within cursor memory budget.
            m_partCache.clear();
            m_partCacheBytes = 0;
            }
        m_partCache.emplace(partId.GetValue(), part);
        m_partCacheBytes += partBytes;
        }

    outPart = std::move(part);
    return true;
    }

bool GeometryStreamCursorReader::ReadElementGeometryValue(
    ElementGeometryMeta const& meta,
    GeometryQueryValue& outValue,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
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
    if (streamStmt->Step() != BE_SQLITE_ROW || streamStmt->IsColumnNull(0))
        {
        outValue.RecomputeFlagsAndBBox();
        return true;
        }

    int blobSize = streamStmt->GetColumnBytes(0);
    void const* blob = streamStmt->GetValueBlob(0);
    if (blob == nullptr || blobSize <= 0)
        {
        outValue.RecomputeFlagsAndBBox();
        return true;
        }

    GeometryStream stream;
    if (DgnDbStatus::Success != stream.ReadGeometryStream(m_snappy, m_db, blob, blobSize))
        {
        err.Sprintf("Failed to decompress GeometryStream for element 0x%" PRIx64 ".", meta.m_elementId.GetValue());
        return false;
        }
    ++m_streamDecodesCount;

    std::unordered_map<uint64_t, uint32_t> partIndexById;
    if (!DecodeStreamBuffer(
            stream.GetData(),
            stream.GetSize(),
            meta.m_categoryId,
            meta.m_hasPlacement ? meta.m_placementTransform : Transform::FromIdentity(),
            !meta.m_is3d,
            true,
            "",
            outValue.m_parts,
            partIndexById,
            outValue.m_entries,
            isInterrupted,
            err))
        return false;

    // Infer OGC root type when element contains a single lossless OGC primitive.
    if (outValue.m_parts.empty() && outValue.m_entries.size() == 1 && outValue.m_entries[0].m_ogcType != OgcType::None)
        outValue.m_ogcRootType = outValue.m_entries[0].m_ogcType;

    outValue.RecomputeFlagsAndBBox();
    return true;
    }

bool GeometryStreamCursorReader::GetNonIndexedSpatialElements(
    bvector<NonIndexedSpatialElement> const*& outList,
    InterruptCheck const& isInterrupted,
    Utf8StringR err)
    {
    if (m_nonIndexedLoaded)
        {
        outList = &m_nonIndexedElements;
        return true;
        }

    if (!EnsureSpatialModelsLoaded(err))
        return false;

    m_nonIndexedElements.clear();
    BeSQLite::Statement stmt;
    DbResult rc = stmt.Prepare(m_db,
        "SELECT e.Id, e.ModelId,"
        " g.Origin_X, g.Origin_Y, g.Origin_Z, g.Yaw, g.Pitch, g.Roll,"
        " g.BBoxLow_X, g.BBoxLow_Y, g.BBoxLow_Z, g.BBoxHigh_X, g.BBoxHigh_Y, g.BBoxHigh_Z"
        " FROM bis_GeometricElement3d g"
        " JOIN bis_Element e ON e.Id = g.ElementId"
        " WHERE (g.InSpatialIndex IS NULL OR g.InSpatialIndex = 0 OR g.Origin_X IS NULL)");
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
        if (m_spatialModelIds.find(modelId.GetValue()) == m_spatialModelIds.end())
            continue;

        if (m_nonIndexedElements.size() >= kMaxCandidateRows)
            {
            err = "Nonindexed spatial element count exceeds query candidate budget.";
            return false;
            }

        NonIndexedSpatialElement item;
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
        m_nonIndexedElements.push_back(item);
        }

    if (rc != BE_SQLITE_DONE)
        {
        err = "Database error scanning nonindexed spatial 3D elements.";
        return false;
        }

    m_nonIndexedLoaded = true;
    outList = &m_nonIndexedElements;
    return true;
    }

} // namespace GeometryQuery

END_BENTLEY_DGN_NAMESPACE
