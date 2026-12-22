/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/

#include "../TestFixture/DgnDbTestFixtures.h"
#include <ECDb/ConcurrentQueryManager.h>
#include <GeomSerialization/GeomSerializationApi.h>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>
#include <vector>

USING_NAMESPACE_BENTLEY_DGN
USING_NAMESPACE_BENTLEY_SQLITE
USING_NAMESPACE_BENTLEY_SQLITE_EC

//=======================================================================================
// @bsiclass
//=======================================================================================
struct GeometryQueryTests : public DgnDbTestFixture
    {
    DgnElementId InsertSolidBox(PhysicalModelR model, DgnCategoryId categoryId, DPoint3dCR center, DPoint3dCR size, bool capped = true)
        {
        auto elem = GenericPhysicalObject::Create(model, categoryId);
        if (!elem.IsValid())
            return DgnElementId();

        GeometryBuilderPtr builder = GeometryBuilder::Create(model, categoryId, DPoint3d::FromZero());
        ISolidPrimitivePtr box = ISolidPrimitive::CreateDgnBox(DgnBoxDetail::InitFromCenterAndSize(center, size, capped));
        if (!box.IsValid() || !builder->Append(*box))
            return DgnElementId();
        if (SUCCESS != builder->Finish(*elem->ToGeometrySourceP()))
            return DgnElementId();

        auto inserted = m_db->Elements().Insert(*elem);
        return inserted.IsValid() ? inserted->GetElementId() : DgnElementId();
        }

    DgnElementId InsertLineElement(PhysicalModelR model, DgnCategoryId categoryId, DPoint3dCR p0, DPoint3dCR p1)
        {
        auto elem = GenericPhysicalObject::Create(model, categoryId);
        if (!elem.IsValid())
            return DgnElementId();

        GeometryBuilderPtr builder = GeometryBuilder::Create(model, categoryId, DPoint3d::FromZero());
        ICurvePrimitivePtr seg = ICurvePrimitive::CreateLine(DSegment3d::From(p0, p1));
        if (!seg.IsValid() || !builder->Append(*seg))
            return DgnElementId();
        if (SUCCESS != builder->Finish(*elem->ToGeometrySourceP()))
            return DgnElementId();

        auto inserted = m_db->Elements().Insert(*elem);
        return inserted.IsValid() ? inserted->GetElementId() : DgnElementId();
        }

    DgnElementId InsertRectangleElement(PhysicalModelR model, DgnCategoryId categoryId, double x0, double y0, double x1, double y1, double z)
        {
        auto elem = GenericPhysicalObject::Create(model, categoryId);
        if (!elem.IsValid())
            return DgnElementId();

        GeometryBuilderPtr builder = GeometryBuilder::Create(model, categoryId, DPoint3d::FromZero());
        CurveVectorPtr rect = CurveVector::CreateRectangle(x0, y0, x1, y1, z, CurveVector::BOUNDARY_TYPE_Outer);
        if (!rect.IsValid() || !builder->Append(*rect))
            return DgnElementId();
        if (SUCCESS != builder->Finish(*elem->ToGeometrySourceP()))
            return DgnElementId();

        auto inserted = m_db->Elements().Insert(*elem);
        return inserted.IsValid() ? inserted->GetElementId() : DgnElementId();
        }

    DgnElementId InsertPolyfaceBox(PhysicalModelR model, DgnCategoryId categoryId, DPoint3dCR center, DPoint3dCR size, bool closed)
        {
        auto elem = GenericPhysicalObject::Create(model, categoryId);
        if (!elem.IsValid())
            return DgnElementId();

        IFacetOptionsPtr opts = IFacetOptions::Create();
        IPolyfaceConstructionPtr builderMesh = IPolyfaceConstruction::Create(*opts);
        ISolidPrimitivePtr box = ISolidPrimitive::CreateDgnBox(DgnBoxDetail::InitFromCenterAndSize(center, size, closed));
        if (!box.IsValid() || !builderMesh.IsValid() || !builderMesh->AddSolidPrimitive(*box))
            return DgnElementId();

        PolyfaceHeaderPtr mesh = builderMesh->GetClientMeshPtr();
        if (!mesh.IsValid())
            return DgnElementId();

        GeometryBuilderPtr builder = GeometryBuilder::Create(model, categoryId, DPoint3d::FromZero());
        if (!builder->Append(*mesh))
            return DgnElementId();
        if (SUCCESS != builder->Finish(*elem->ToGeometrySourceP()))
            return DgnElementId();

        auto inserted = m_db->Elements().Insert(*elem);
        return inserted.IsValid() ? inserted->GetElementId() : DgnElementId();
        }

    DgnElementId InsertDrawingRect(DrawingModelR model, DgnCategoryId categoryId, double x0, double y0, double x1, double y1)
        {
        auto elem = DrawingGraphic::Create(model, categoryId);
        if (!elem.IsValid())
            return DgnElementId();

        GeometryBuilderPtr builder = GeometryBuilder::Create(model, categoryId, DPoint2d::FromZero());
        CurveVectorPtr rect = CurveVector::CreateRectangle(x0, y0, x1, y1, 0.0, CurveVector::BOUNDARY_TYPE_Outer);
        if (!rect.IsValid() || !builder->Append(*rect))
            return DgnElementId();
        if (SUCCESS != builder->Finish(*elem->ToGeometrySourceP()))
            return DgnElementId();

        auto inserted = m_db->Elements().Insert(*elem);
        return inserted.IsValid() ? inserted->GetElementId() : DgnElementId();
        }

    DgnCategoryId InsertCategory(Utf8CP name)
        {
        DefinitionModelR dict = m_db->GetDictionaryModel();
        SpatialCategory cat(dict, name, DgnCategory::Rank::Domain);
        DgnSubCategory::Appearance appearance;
        auto inserted = cat.Insert(appearance);
        return inserted.IsValid() ? inserted->GetCategoryId() : DgnCategoryId();
        }
    };

//---------------------------------------------------------------------------------------
// Experimental gate blocks GeomVLib TVFs and ST_*/new iModel_* functions by default,
// and enables them via ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES or ECSqlConfig/PRAGMA.
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, ExperimentalGate)
    {
    SetupSeedProject();
    PhysicalModelPtr model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());

    DgnElementId boxId = InsertSolidBox(*model, GetDefaultCategoryId(), DPoint3d::From(1, 1, 1), DPoint3d::From(2, 2, 2));
    ASSERT_TRUE(boxId.IsValid());
    m_db->SaveChanges();

    // 1. Default (gate OFF): TVF and ST_* and new iModel_* functions fail to prepare.
    {
    ECSqlStatement stmt;
    EXPECT_NE(ECSqlStatus::Success, stmt.Prepare(*m_db, "SELECT g.ElementId FROM GeomVLib.ElementGeometry(?) g"));
    EXPECT_NE(ECSqlStatus::Success, stmt.Prepare(*m_db, "SELECT ST_AsText(ST_GeomFromText('POINT(1 2)')) FROM BisCore.Subject LIMIT 1"));
    EXPECT_NE(ECSqlStatus::Success, stmt.Prepare(*m_db, "SELECT iModel_is_solid(NULL) FROM BisCore.Subject LIMIT 1"));
    EXPECT_NE(ECSqlStatus::Success, stmt.Prepare(*m_db, "SELECT Name FROM GeomVLib.Capabilities(NULL)"));
    EXPECT_NE(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT rt.ECInstanceId FROM BisCore.SpatialIndex rt WHERE rt.ECInstanceId MATCH iModel_spatial_overlap_aabb_xy(iModel_bbox(0, 0, 0, 2, 2, 2))"));
    EXPECT_NE(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT rt.ECInstanceId FROM BisCore.SpatialIndex rt WHERE rt.ECInstanceId MATCH iModel_spatial_distance_aabb(iModel_bbox(0, 0, 0, 2, 2, 2))"));
    }

    // 2. Existing iModel_bbox / iModel_point / iModel_spatial_overlap_aabb functions remain unaffected when gate is OFF.
    {
    ECSqlStatement stmt;
    EXPECT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db, "SELECT iModel_bbox(0, 0, 0, 1, 1, 1) FROM BisCore.Subject LIMIT 1"));
    EXPECT_EQ(BE_SQLITE_ROW, stmt.Step());

    ECSqlStatement legacyMatch;
    ASSERT_EQ(ECSqlStatus::Success, legacyMatch.Prepare(*m_db,
        "SELECT rt.ECInstanceId FROM BisCore.SpatialIndex rt WHERE rt.ECInstanceId MATCH iModel_spatial_overlap_aabb(iModel_bbox(0, 0, 0, 2, 2, 2))"));
    bool foundLegacy = false;
    while (BE_SQLITE_ROW == legacyMatch.Step())
        foundLegacy = foundLegacy || (boxId == legacyMatch.GetValueId<DgnElementId>(0));
    EXPECT_TRUE(foundLegacy);
    }

    // 2b. The new XY R-tree matcher prepares and runs once experimental features are enabled.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT rt.ECInstanceId FROM BisCore.SpatialIndex rt "
        "WHERE rt.ECInstanceId MATCH iModel_spatial_overlap_aabb_xy(iModel_bbox(0, 0, 100, 2, 2, 101)) "
        "ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES"));
    bool foundXy = false;
    while (BE_SQLITE_ROW == stmt.Step())
        foundXy = foundXy || (boxId == stmt.GetValueId<DgnElementId>(0));
    EXPECT_TRUE(foundXy);
    }

    // 3. Per-statement ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES enables both TVFs and functions.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT g.ElementId, g.ModelId, g.FrameId, g.CoordinateDimension "
        "FROM GeomVLib.ElementGeometry(?) g "
        "ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES"));
    stmt.BindId(1, boxId);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(boxId, stmt.GetValueId<DgnElementId>(0));
    EXPECT_EQ(model->GetModelId(), stmt.GetValueId<DgnModelId>(1));
    EXPECT_STREQ("spatial3d", stmt.GetValueText(2));
    EXPECT_EQ(3, stmt.GetValueInt(3));
    EXPECT_EQ(BE_SQLITE_DONE, stmt.Step());
    }

    // 4. Capabilities TVF reports implemented functions and TVFs (NULL = all, or kind filter).
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT COUNT(*) FROM GeomVLib.Capabilities(NULL) ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_GT(stmt.GetValueInt(0), 25);

    ECSqlStatement tvfStmt;
    ASSERT_EQ(ECSqlStatus::Success, tvfStmt.Prepare(*m_db,
        "SELECT COUNT(*) FROM GeomVLib.Capabilities('tvf') ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES"));
    ASSERT_EQ(BE_SQLITE_ROW, tvfStmt.Step());
    EXPECT_EQ(9, tvfStmt.GetValueInt(0));
    }
    }

//---------------------------------------------------------------------------------------
// WKT / WKB 2D & 3D round-trip, EMPTY, NULL, type/dimension/SRID inspection.
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, WktWkbRoundTripAndNullEmpty)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);

    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT "
        "  ST_AsText(ST_GeomFromText('POINT(1 2)')), "
        "  ST_AsText(ST_GeomFromWKB(ST_AsBinary(ST_GeomFromText('LINESTRING Z (0 0 1, 3 4 1)')))), "
        "  ST_GeometryType(ST_GeomFromText('POLYGON((0 0, 4 0, 4 4, 0 4, 0 0))')), "
        "  ST_CoordDim(ST_GeomFromText('POINT Z (1 2 3)')), "
        "  ST_CoordDim(ST_GeomFromText('POINT(1 2)')), "
        "  ST_SRID(ST_GeomFromText('POINT(1 2)', 4326)), "
        "  ST_IsEmpty(ST_GeomFromText('POINT EMPTY')), "
        "  ST_IsEmpty(ST_GeomFromText('POINT(1 2)')), "
        "  ST_Distance(NULL, ST_GeomFromText('POINT(0 0)')), "
        "  ST_Distance(ST_GeomFromText('POINT EMPTY'), ST_GeomFromText('POINT(0 0)')) "
        "FROM BisCore.Subject LIMIT 1"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());

    EXPECT_STREQ("POINT(1 2)", stmt.GetValueText(0));
    EXPECT_STREQ("LINESTRING Z (0 0 1,3 4 1)", stmt.GetValueText(1));
    EXPECT_STREQ("ST_Polygon", stmt.GetValueText(2));
    EXPECT_EQ(3, stmt.GetValueInt(3));
    EXPECT_EQ(2, stmt.GetValueInt(4));
    EXPECT_EQ(4326, stmt.GetValueInt(5));
    EXPECT_EQ(1, stmt.GetValueInt(6));
    EXPECT_EQ(0, stmt.GetValueInt(7));
    EXPECT_TRUE(stmt.IsValueNull(8));
    EXPECT_TRUE(stmt.IsValueNull(9));

    // Malformed WKT raises an error (not NULL).
    ECSqlStatement badStmt;
    ASSERT_EQ(ECSqlStatus::Success, badStmt.Prepare(*m_db, "SELECT ST_GeomFromText('NOT_A_GEOMETRY') FROM BisCore.Subject LIMIT 1"));
    EXPECT_EQ(BE_SQLITE_ERROR, badStmt.Step());
    }

//---------------------------------------------------------------------------------------
// 2D vs 3D predicates/metrics: XY crossing at different Z elevations, polygon holes,
// boundary semantics, and mixed 2D/3D rejection in ST_3D*.
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, Ogc2dVs3dSemanticsAndMixedZError)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);
    PhysicalModelPtr model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());

    // Two 3D lines that cross in XY at (5,5) but are 10m apart in Z.
    DgnElementId lineLow = InsertLineElement(*model, GetDefaultCategoryId(), DPoint3d::From(0, 5, 0), DPoint3d::From(10, 5, 0));
    DgnElementId lineHigh = InsertLineElement(*model, GetDefaultCategoryId(), DPoint3d::From(5, 0, 10), DPoint3d::From(5, 10, 10));
    DgnElementId rect = InsertRectangleElement(*model, GetDefaultCategoryId(), 0, 0, 4, 3, 2);
    ASSERT_TRUE(lineLow.IsValid() && lineHigh.IsValid() && rect.IsValid());
    m_db->SaveChanges();

    // 2D vs 3D separation check (plan §7 B).
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_Distance(a.Geometry, b.Geometry), "
        "       ST_3DDistance(a.Geometry, b.Geometry), "
        "       ST_Intersects(a.Geometry, b.Geometry), "
        "       ST_3DIntersects(a.Geometry, b.Geometry), "
        "       ST_DWithin(a.Geometry, b.Geometry, 0.1), "
        "       ST_3DDWithin(a.Geometry, b.Geometry, 9.9), "
        "       ST_3DDWithin(a.Geometry, b.Geometry, 10.0), "
        "       ST_3DLength(a.Geometry), "
        "       ST_Length(a.Geometry) "
        "FROM GeomVLib.ElementGeometry(?) a, GeomVLib.ElementGeometry(?) b"));
    stmt.BindId(1, lineLow);
    stmt.BindId(2, lineHigh);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_NEAR(0.0, stmt.GetValueDouble(0), 1e-9);
    EXPECT_NEAR(10.0, stmt.GetValueDouble(1), 1e-9);
    EXPECT_EQ(1, stmt.GetValueInt(2));
    EXPECT_EQ(0, stmt.GetValueInt(3));
    EXPECT_EQ(1, stmt.GetValueInt(4));
    EXPECT_EQ(0, stmt.GetValueInt(5));
    EXPECT_EQ(1, stmt.GetValueInt(6));
    EXPECT_NEAR(10.0, stmt.GetValueDouble(7), 1e-9);
    EXPECT_NEAR(10.0, stmt.GetValueDouble(8), 1e-9);
    }

    // Polygon area, hole containment, and boundary semantics.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_Area(r.Geometry), "
        "       ST_Area(ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0),(3 3,7 3,7 7,3 7,3 3))')), "
        "       ST_Contains(ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0),(3 3,7 3,7 7,3 7,3 3))'), ST_GeomFromText('POINT(5 5)')), "
        "       ST_Contains(ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0),(3 3,7 3,7 7,3 7,3 3))'), ST_GeomFromText('POINT(1 1)')), "
        "       ST_Contains(ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0))'), ST_GeomFromText('POINT(0 5)')), "
        "       ST_Intersects(ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0))'), ST_GeomFromText('POINT(0 5)')), "
        "       ST_Within(ST_GeomFromText('POINT(1 1)'), ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0))')) "
        "FROM GeomVLib.ElementGeometry(?) r"));
    stmt.BindId(1, rect);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_NEAR(12.0, stmt.GetValueDouble(0), 1e-9);
    EXPECT_NEAR(84.0, stmt.GetValueDouble(1), 1e-9);
    EXPECT_EQ(0, stmt.GetValueInt(2)); // inside hole -> not contained
    EXPECT_EQ(1, stmt.GetValueInt(3)); // inside ring -> contained
    EXPECT_EQ(0, stmt.GetValueInt(4)); // point on polygon boundary -> not strictly contained per OGC
    EXPECT_EQ(1, stmt.GetValueInt(5)); // point on polygon boundary -> intersects
    EXPECT_EQ(1, stmt.GetValueInt(6)); // point strictly inside -> within
    }

    // Missing Z in ST_3DDistance must error (never silently lift Z=0).
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_3DDistance(ST_GeomFromText('POINT(0 0)'), ST_GeomFromText('POINT Z (0 0 5)')) FROM BisCore.Subject LIMIT 1"));
    EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step());
    }

    // Frame mismatch error: unframed WKT vs spatial3d element must error unless iModel_in_frame is applied.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_Distance(a.Geometry, ST_GeomFromText('POINT(5 5)')) FROM GeomVLib.ElementGeometry(?) a"));
    stmt.BindId(1, lineLow);
    EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step());

    ECSqlStatement framedStmt;
    ASSERT_EQ(ECSqlStatus::Success, framedStmt.Prepare(*m_db,
        "SELECT ST_Distance(a.Geometry, iModel_in_frame(ST_GeomFromText('POINT(5 5)'), a.FrameId)) FROM GeomVLib.ElementGeometry(?) a"));
    framedStmt.BindId(1, lineLow);
    ASSERT_EQ(BE_SQLITE_ROW, framedStmt.Step());
    EXPECT_NEAR(0.0, framedStmt.GetValueDouble(0), 1e-9);
    }
    }

//---------------------------------------------------------------------------------------
// ST_Contains/ST_Within must not reject on the placement range, which for a rotated
// placement is looser than the exact geometry extent.
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, ContainsIgnoresLoosePlacementRange)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);
    PhysicalModelPtr model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());

    DgnElementId square = InsertRectangleElement(*model, GetDefaultCategoryId(), 0, 0, 10, 10, 0);
    ASSERT_TRUE(square.IsValid());

    // Local triangle (-3,-3),(3,-3),(0,0) yawed 45 degrees at (5,9): its world vertices stay within
    // y <= 9, but the rotated element-aligned box spans y up to ~11.12, outside the square.
    auto triangleElem = GenericPhysicalObject::Create(*model, GetDefaultCategoryId());
    ASSERT_TRUE(triangleElem.IsValid());
    GeometryBuilderPtr builder = GeometryBuilder::Create(*model, GetDefaultCategoryId(), DPoint3d::From(5, 9, 0), YawPitchRollAngles::FromDegrees(45, 0, 0));
    bvector<DPoint3d> triangle = {DPoint3d::From(-3, -3, 0), DPoint3d::From(3, -3, 0), DPoint3d::From(0, 0, 0), DPoint3d::From(-3, -3, 0)};
    CurveVectorPtr trianglePolygon = CurveVector::CreateLinear(triangle, CurveVector::BOUNDARY_TYPE_Outer);
    ASSERT_TRUE(trianglePolygon.IsValid() && builder->Append(*trianglePolygon));
    ASSERT_EQ(SUCCESS, builder->Finish(*triangleElem->ToGeometrySourceP()));
    auto insertedTriangle = m_db->Elements().Insert(*triangleElem);
    ASSERT_TRUE(insertedTriangle.IsValid());
    DgnElementId rotatedTriangle = insertedTriangle->GetElementId();
    m_db->SaveChanges();

    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_Contains(a.Geometry, b.Geometry), ST_Within(b.Geometry, a.Geometry), ST_Contains(b.Geometry, a.Geometry), "
        "       a.BBox, b.BBox "
        "FROM GeomVLib.ElementGeometry(?) a, GeomVLib.ElementGeometry(?) b"));
    stmt.BindId(1, square);
    stmt.BindId(2, rotatedTriangle);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(1, stmt.GetValueInt(0));
    EXPECT_EQ(1, stmt.GetValueInt(1));
    EXPECT_EQ(0, stmt.GetValueInt(2));

    // Precondition for the regression: the triangle's placement range extends beyond the square's.
    int squareBoxBytes = 0;
    int triangleBoxBytes = 0;
    void const* squareBoxBlob = stmt.GetValueBlob(3, &squareBoxBytes);
    void const* triangleBoxBlob = stmt.GetValueBlob(4, &triangleBoxBytes);
    ASSERT_TRUE(squareBoxBlob != nullptr && squareBoxBytes == static_cast<int>(sizeof(DRange3d)));
    ASSERT_TRUE(triangleBoxBlob != nullptr && triangleBoxBytes == static_cast<int>(sizeof(DRange3d)));
    DRange3d squareBox;
    DRange3d triangleBox;
    std::memcpy(&squareBox, squareBoxBlob, sizeof(squareBox));
    std::memcpy(&triangleBox, triangleBoxBlob, sizeof(triangleBox));
    EXPECT_GT(triangleBox.high.y, squareBox.high.y + 1.0);
    }

TEST_F(GeometryQueryTests, ContainmentUsesTargetScaleAndPhysicalSegmentLengths)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);
    auto check = [&](Utf8CP container, Utf8CP target, int expected)
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
            "SELECT ST_Contains(ST_GeomFromText(:a), ST_GeomFromText(:b)), "
            "ST_Within(ST_GeomFromText(:b), ST_GeomFromText(:a)) FROM BisCore.Subject LIMIT 1"));
        ASSERT_EQ(ECSqlStatus::Success, stmt.BindText(1, container, IECSqlBinder::MakeCopy::Yes));
        ASSERT_EQ(ECSqlStatus::Success, stmt.BindText(2, target, IECSqlBinder::MakeCopy::Yes));
        ASSERT_EQ(BE_SQLITE_ROW, stmt.Step()) << m_db->GetLastError().c_str();
        EXPECT_EQ(expected, stmt.GetValueInt(0)) << target;
        EXPECT_EQ(expected, stmt.GetValueInt(1)) << target;
        };
    Utf8CP small = "POLYGON((1 1,1.01 1,1.01 1.01,1 1.01,1 1))";
    check("POLYGON((0 0,100 0,100 100,0 100,0 0))", small, 1);
    check("POLYGON((0 0,1000000 0,1000000 1000000,0 1000000,0 0))", small, 1);
    check("POLYGON((0 0,1000000 0,1000000 1000000,0 1000000,0 0))",
        "POLYGON((1 1,1.001 1,1.001 1.001,1 1.001,1 1))", 1);
    Utf8CP withHole = "POLYGON((0 0,1000000 0,1000000 10,0 10,0 0),"
                      "(500000 4,500000 6,500000.0005 6,500000.0005 4,500000 4))";
    check(withHole, "LINESTRING(499999 5,500001 5)", 0);
    check(withHole, "LINESTRING(1 5,999999 5)", 0);
    check(withHole, "LINESTRING(1 3,999999 3)", 1);
    check(withHole, "POLYGON((499999.99 5,500000.01 5,500000.01 5.01,499999.99 5.01,499999.99 5))", 0);
    }

TEST_F(GeometryQueryTests, ModelLocalSearchRequiresAnExistingNonSpatial3dModel)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);
    auto model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());
    ASSERT_TRUE(InsertLineElement(*model, GetDefaultCategoryId(), DPoint3d::FromZero(), DPoint3d::From(1, 0, 0)).IsValid());
    Utf8String const spatialModel = Utf8PrintfString("model3d:%s", model->GetModelId().ToHexStr().c_str());
    auto local = DgnDbTestUtils::InsertPhysicalModel(*m_db, "LocalGeometry");
    ASSERT_TRUE(local.IsValid());
    local->SetNotSpatiallyLocated();
    ASSERT_EQ(DgnDbStatus::Success, local->Update());
    auto localLine = InsertLineElement(*local, GetDefaultCategoryId(), DPoint3d::FromZero(), DPoint3d::From(1, 0, 0));
    ASSERT_TRUE(localLine.IsValid());
    Utf8String const localFrame = Utf8PrintfString("model3d:%s", local->GetModelId().ToHexStr().c_str());
    for (Utf8CP tvf : {"Candidates2d", "Candidates3d", "Nearest3d"})
        {
        Utf8PrintfString sql("SELECT ElementId FROM GeomVLib.%s(iModel_in_frame(ST_GeomFromText('POINT Z(0 0 0)'), ?), 1)", tvf);
        ECSqlStatement valid;
        ASSERT_EQ(ECSqlStatus::Success, valid.Prepare(*m_db, sql.c_str()));
        valid.BindText(1, localFrame.c_str(), IECSqlBinder::MakeCopy::Yes);
        ASSERT_EQ(BE_SQLITE_ROW, valid.Step()) << tvf << ": " << m_db->GetLastError().c_str();
        EXPECT_EQ(localLine, valid.GetValueId<DgnElementId>(0));
        EXPECT_EQ(BE_SQLITE_DONE, valid.Step());
        for (Utf8CP frame : {spatialModel.c_str(), "model3d:0x7fffffffffffffff"})
            {
            ECSqlStatement stmt;
            ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db, sql.c_str()));
            stmt.BindText(1, frame, IECSqlBinder::MakeCopy::Yes);
            EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step()) << tvf << " " << frame;
            EXPECT_TRUE(m_db->GetLastError().ContainsI("model3d")) << m_db->GetLastError().c_str();
            }
        }
    ECSqlStatement sameFrame;
    ASSERT_EQ(ECSqlStatus::Success, sameFrame.Prepare(*m_db,
        "SELECT ST_SRID(iModel_in_frame(iModel_in_frame(ST_GeomFromText('POINT(1 2)', 3857), 'spatial3d'), 'spatial3d'))"));
    ASSERT_EQ(BE_SQLITE_ROW, sameFrame.Step());
    EXPECT_EQ(3857, sameFrame.GetValueInt(0));
    }

//---------------------------------------------------------------------------------------
// Strict native engineering solids: volume, surface area, solid distance/intersects/dwithin,
// containment vs touching, open mesh rejection, multi-solid volume rejection, explicit conversions.
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, StrictNativeSolidsAndExplicitConversions)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);
    PhysicalModelPtr model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());

    // Box A: [0,2] x [0,2] x [0,2] (volume=8, surface area=24)
    DgnElementId boxA = InsertSolidBox(*model, GetDefaultCategoryId(), DPoint3d::From(1, 1, 1), DPoint3d::From(2, 2, 2), true);
    // Box B: strictly contained inside Box A: [0.5,1.5]^3
    DgnElementId boxInside = InsertSolidBox(*model, GetDefaultCategoryId(), DPoint3d::From(1, 1, 1), DPoint3d::From(1, 1, 1), true);
    // Box C: touching Box A at x=2: [2,4] x [0,2] x [0,2]
    DgnElementId boxTouching = InsertSolidBox(*model, GetDefaultCategoryId(), DPoint3d::From(3, 1, 1), DPoint3d::From(2, 2, 2), true);
    // Box D: separated by 1.5m along X: [3.5,5.5] x [0,2] x [0,2]
    DgnElementId boxSeparated = InsertSolidBox(*model, GetDefaultCategoryId(), DPoint3d::From(4.5, 1, 1), DPoint3d::From(2, 2, 2), true);
    // Open uncapped mesh: must NOT be treated as a solid.
    DgnElementId openMesh = InsertPolyfaceBox(*model, GetDefaultCategoryId(), DPoint3d::From(10, 1, 1), DPoint3d::From(2, 2, 2), false);
    ASSERT_TRUE(boxA.IsValid() && boxInside.IsValid() && boxTouching.IsValid() && boxSeparated.IsValid() && openMesh.IsValid());
    m_db->SaveChanges();

    for (Utf8CP predicate : {"ST_Intersects(a.Geometry, b.Geometry)", "ST_DWithin(a.Geometry, b.Geometry, 1)",
                             "ST_3DIntersects(a.Geometry, b.Geometry)", "ST_3DDWithin(a.Geometry, b.Geometry, 1)"})
        {
        ECSqlStatement stmt;
        Utf8PrintfString sql("SELECT %s FROM GeomVLib.ElementGeometry(?) a, GeomVLib.ElementGeometry(?) b", predicate);
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db, sql.c_str()));
        stmt.BindId(1, boxA);
        stmt.BindId(2, boxSeparated);
        EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step()) << predicate;
        EXPECT_TRUE(m_db->GetLastError().ContainsI("lossless OGC")) << m_db->GetLastError().c_str();
        }

    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT iModel_3d_contains(a.Geometry,b.Geometry), iModel_3d_within(b.Geometry,a.Geometry), "
        "iModel_3d_contains(b.Geometry,a.Geometry), iModel_3d_penetration_depth(a.Geometry,b.Geometry), "
        "iModel_3d_penetration_depth(a.Geometry,c.Geometry), iModel_3d_penetration_depth(a.Geometry,d.Geometry), "
        "ST_3DLength(iModel_3d_closest_points(a.Geometry,d.Geometry)), "
        "ST_3DLength(iModel_3d_closest_points(a.Geometry,b.Geometry)), iModel_3d_contains(a.Geometry,a.Geometry) "
        "FROM GeomVLib.ElementGeometry(?) a, GeomVLib.ElementGeometry(?) b, "
        "GeomVLib.ElementGeometry(?) c, GeomVLib.ElementGeometry(?) d"));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindId(1, boxA));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindId(2, boxInside));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindId(3, boxTouching));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindId(4, boxSeparated));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step()) << m_db->GetLastError().c_str();
    for (int i = 0; i < 9; ++i)
        ASSERT_FALSE(stmt.IsValueNull(i));
    EXPECT_EQ(1, stmt.GetValueInt(0));
    EXPECT_EQ(1, stmt.GetValueInt(1));
    EXPECT_EQ(0, stmt.GetValueInt(2));
    EXPECT_NEAR(1.5, stmt.GetValueDouble(3), 1e-9);
    EXPECT_EQ(0.0, stmt.GetValueDouble(4));
    EXPECT_EQ(0.0, stmt.GetValueDouble(5));
    EXPECT_NEAR(1.5, stmt.GetValueDouble(6), 1e-9);
    EXPECT_EQ(0.0, stmt.GetValueDouble(7));
    EXPECT_EQ(1, stmt.GetValueInt(8));
    }
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT iModel_3d_penetration_depth(a.Geometry,b.Geometry) "
        "FROM GeomVLib.ElementGeometry(?) a, GeomVLib.ElementGeometry(?) b"));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindId(1, boxA));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindId(2, openMesh));
    EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step());
    EXPECT_TRUE(m_db->GetLastError().ContainsI("closed"));
    }

    // Volume, surface area, is_solid, containment, touching, separation.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT iModel_is_solid(a.Geometry), "
        "       iModel_volume(a.Geometry), "
        "       iModel_surface_area(a.Geometry), "
        "       iModel_solid_distance(a.Geometry, b.Geometry), "
        "       iModel_solid_intersects(a.Geometry, b.Geometry), "
        "       iModel_solid_distance(a.Geometry, c.Geometry), "
        "       iModel_solid_intersects(a.Geometry, c.Geometry), "
        "       iModel_solid_distance(a.Geometry, d.Geometry), "
        "       iModel_solid_dwithin(a.Geometry, d.Geometry, 1.4), "
        "       iModel_solid_dwithin(a.Geometry, d.Geometry, 1.6), "
        "       iModel_is_solid(o.Geometry) "
        "FROM GeomVLib.ElementGeometry(?) a, "
        "     GeomVLib.ElementGeometry(?) b, "
        "     GeomVLib.ElementGeometry(?) c, "
        "     GeomVLib.ElementGeometry(?) d, "
        "     GeomVLib.ElementGeometry(?) o"));
    stmt.BindId(1, boxA);
    stmt.BindId(2, boxInside);
    stmt.BindId(3, boxTouching);
    stmt.BindId(4, boxSeparated);
    stmt.BindId(5, openMesh);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());

    EXPECT_EQ(1, stmt.GetValueInt(0));
    EXPECT_NEAR(8.0, stmt.GetValueDouble(1), 1e-6);
    EXPECT_NEAR(24.0, stmt.GetValueDouble(2), 1e-6);
    EXPECT_NEAR(0.0, stmt.GetValueDouble(3), 1e-6); // contained solid -> distance 0
    EXPECT_EQ(1, stmt.GetValueInt(4));               // contained solid -> intersects
    EXPECT_NEAR(0.0, stmt.GetValueDouble(5), 1e-6); // touching solid -> distance 0
    EXPECT_EQ(1, stmt.GetValueInt(6));               // touching solid -> intersects
    EXPECT_NEAR(1.5, stmt.GetValueDouble(7), 1e-5); // separated by 1.5
    EXPECT_EQ(0, stmt.GetValueInt(8));               // 1.5 > 1.4
    EXPECT_EQ(1, stmt.GetValueInt(9));               // 1.5 <= 1.6
    EXPECT_EQ(0, stmt.GetValueInt(10));              // open mesh is NOT a solid
    }

    // Passing a solid directly to ST_Area or an open mesh to iModel_volume must error (no silent conversion).
    {
    ECSqlStatement badSt;
    ASSERT_EQ(ECSqlStatus::Success, badSt.Prepare(*m_db, "SELECT ST_Area(a.Geometry) FROM GeomVLib.ElementGeometry(?) a"));
    badSt.BindId(1, boxA);
    EXPECT_EQ(BE_SQLITE_ERROR, badSt.Step());

    ECSqlStatement badVol;
    ASSERT_EQ(ECSqlStatus::Success, badVol.Prepare(*m_db, "SELECT iModel_volume(o.Geometry) FROM GeomVLib.ElementGeometry(?) o"));
    badVol.BindId(1, openMesh);
    EXPECT_EQ(BE_SQLITE_ERROR, badVol.Step());
    }

    // Explicit iModel_footprint and iModel_tessellate conversions succeed with positive chordTolerance.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_Area(iModel_footprint(a.Geometry, 0.05)), "
        "       iModel_volume(iModel_tessellate(a.Geometry, 0.05)), "
        "       ST_Area(iModel_to_ogc(a.Geometry, 'footprint', 0.05)) "
        "FROM GeomVLib.ElementGeometry(?) a"));
    stmt.BindId(1, boxA);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_NEAR(4.0, stmt.GetValueDouble(0), 1e-4);
    EXPECT_NEAR(8.0, stmt.GetValueDouble(1), 1e-4);
    EXPECT_NEAR(4.0, stmt.GetValueDouble(2), 1e-4);
    }
    }

//---------------------------------------------------------------------------------------
// iModel_to_ogc('exact') expands GeometryPart instances into query space and assigns an OGC
// root type, so part-based and multi-entry elements can be exported and inspected.
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, ToOgcExactExpandsPartsAndAssignsRootType)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);
    PhysicalModelPtr model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());

    // Unit-square polygon part placed at (0,0,0) and (5,0,0).
    GeometryBuilderPtr partBuilder = GeometryBuilder::CreateGeometryPart(*m_db, true);
    CurveVectorPtr unitSquare = CurveVector::CreateRectangle(0, 0, 1, 1, 0, CurveVector::BOUNDARY_TYPE_Outer);
    ASSERT_TRUE(unitSquare.IsValid() && partBuilder->Append(*unitSquare));
    DgnGeometryPartPtr part = DgnGeometryPart::Create(m_db->GetDictionaryModel(), "UnitSquarePart");
    ASSERT_EQ(SUCCESS, partBuilder->Finish(*part));
    ASSERT_TRUE(m_db->Elements().Insert<DgnGeometryPart>(*part).IsValid());

    auto partHostElem = GenericPhysicalObject::Create(*model, GetDefaultCategoryId());
    ASSERT_TRUE(partHostElem.IsValid());
    GeometryBuilderPtr hostBuilder = GeometryBuilder::Create(*model, GetDefaultCategoryId(), DPoint3d::FromZero());
    ASSERT_TRUE(hostBuilder->Append(part->GetId(), DPoint3d::From(0, 0, 0)));
    ASSERT_TRUE(hostBuilder->Append(part->GetId(), DPoint3d::From(5, 0, 0)));
    ASSERT_EQ(SUCCESS, hostBuilder->Finish(*partHostElem->ToGeometrySourceP()));
    auto insertedHost = m_db->Elements().Insert(*partHostElem);
    ASSERT_TRUE(insertedHost.IsValid());
    DgnElementId partHost = insertedHost->GetElementId();

    // Element with two lossless entries of different OGC types and no parts.
    auto mixedElem = GenericPhysicalObject::Create(*model, GetDefaultCategoryId());
    ASSERT_TRUE(mixedElem.IsValid());
    GeometryBuilderPtr mixedBuilder = GeometryBuilder::Create(*model, GetDefaultCategoryId(), DPoint3d::FromZero());
    ICurvePrimitivePtr segment = ICurvePrimitive::CreateLine(DSegment3d::From(DPoint3d::From(0, 3, 0), DPoint3d::From(2, 3, 0)));
    CurveVectorPtr rectangle = CurveVector::CreateRectangle(0, 4, 2, 6, 0, CurveVector::BOUNDARY_TYPE_Outer);
    ASSERT_TRUE(segment.IsValid() && mixedBuilder->Append(*segment));
    ASSERT_TRUE(rectangle.IsValid() && mixedBuilder->Append(*rectangle));
    ASSERT_EQ(SUCCESS, mixedBuilder->Finish(*mixedElem->ToGeometrySourceP()));
    auto insertedMixed = m_db->Elements().Insert(*mixedElem);
    ASSERT_TRUE(insertedMixed.IsValid());
    DgnElementId mixed = insertedMixed->GetElementId();

    // Probes inside the translated second part instance and in the gap between both instances.
    DgnElementId insideSecond = InsertRectangleElement(*model, GetDefaultCategoryId(), 5.25, 0.25, 5.75, 0.75, 0);
    DgnElementId inGap = InsertRectangleElement(*model, GetDefaultCategoryId(), 2.25, 0.25, 2.75, 0.75, 0);
    ASSERT_TRUE(insideSecond.IsValid() && inGap.IsValid());
    m_db->SaveChanges();

    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_GeometryType(iModel_to_ogc(h.Geometry, 'exact')), "
        "       ST_AsText(iModel_to_ogc(h.Geometry, 'exact')), "
        "       ST_Area(iModel_to_ogc(h.Geometry, 'exact')), "
        "       ST_Contains(iModel_to_ogc(h.Geometry, 'exact'), p.Geometry), "
        "       ST_Contains(iModel_to_ogc(h.Geometry, 'exact'), q.Geometry), "
        "       ST_GeometryType(iModel_to_ogc(m.Geometry, 'exact')), "
        "       ST_AsText(iModel_to_ogc(m.Geometry, 'exact')) "
        "FROM GeomVLib.ElementGeometry(?) h, GeomVLib.ElementGeometry(?) p, GeomVLib.ElementGeometry(?) q, GeomVLib.ElementGeometry(?) m"));
    stmt.BindId(1, partHost);
    stmt.BindId(2, insideSecond);
    stmt.BindId(3, inGap);
    stmt.BindId(4, mixed);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_STREQ("ST_MultiPolygon", stmt.GetValueText(0));
    EXPECT_TRUE(Utf8String(stmt.GetValueText(1)).StartsWith("MULTIPOLYGON Z ("));
    EXPECT_NEAR(2.0, stmt.GetValueDouble(2), 1e-9);
    EXPECT_EQ(1, stmt.GetValueInt(3));
    EXPECT_EQ(0, stmt.GetValueInt(4));
    EXPECT_STREQ("ST_GeometryCollection", stmt.GetValueText(5));
    EXPECT_TRUE(Utf8String(stmt.GetValueText(6)).StartsWith("GEOMETRYCOLLECTION Z ("));
    }

//---------------------------------------------------------------------------------------
// GeometryEntries with repeated & rotated GeometryParts, IGeometry output, and
// ElementGeometry NULL/non-geometric join semantics.
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, GeometryEntriesWithRepeatedPartsAndNullJoins)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);
    PhysicalModelPtr model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());

    // Build a 1x1x1 box GeometryPart centered at (0.5, 0.5, 0.5).
    GeometryBuilderPtr partBuilder = GeometryBuilder::CreateGeometryPart(*m_db, true);
    ISolidPrimitivePtr unitBox = ISolidPrimitive::CreateDgnBox(DgnBoxDetail::InitFromCenterAndSize(DPoint3d::From(0.5, 0.5, 0.5), DPoint3d::From(1, 1, 1), true));
    ASSERT_TRUE(partBuilder->Append(*unitBox));
    DgnGeometryPartPtr part = DgnGeometryPart::Create(m_db->GetDictionaryModel(), "ValveBoxPart");
    ASSERT_EQ(SUCCESS, partBuilder->Finish(*part));
    ASSERT_TRUE(m_db->Elements().Insert<DgnGeometryPart>(*part).IsValid());
    DgnGeometryPartId partId = part->GetId();

    // Place the same part twice at two distinct positions (0,0,0) and (10,0,0) with 90-degree yaw rotation;
    // the second occurrence uses a non-default sub-category that its part entries must inherit.
    DgnSubCategory trimSubCategory(DgnSubCategory::CreateParams(*m_db, GetDefaultCategoryId(), "ValveTrim", DgnSubCategory::Appearance()));
    DgnSubCategoryCPtr insertedTrim = trimSubCategory.Insert();
    ASSERT_TRUE(insertedTrim.IsValid());
    DgnSubCategoryId const expectedSubCategories[] = {DgnCategory::GetDefaultSubCategoryId(GetDefaultCategoryId()), insertedTrim->GetSubCategoryId()};

    auto elem = GenericPhysicalObject::Create(*model, GetDefaultCategoryId());
    GeometryBuilderPtr builder = GeometryBuilder::Create(*model, GetDefaultCategoryId(), DPoint3d::FromZero());
    ASSERT_TRUE(builder->Append(partId, DPoint3d::From(0, 0, 0)));
    ASSERT_TRUE(builder->Append(insertedTrim->GetSubCategoryId()));
    ASSERT_TRUE(builder->Append(partId, DPoint3d::From(10, 0, 0), YawPitchRollAngles::FromDegrees(90.0, 0.0, 0.0)));
    ASSERT_EQ(SUCCESS, builder->Finish(*elem->ToGeometrySourceP()));
    auto inserted = m_db->Elements().Insert(*elem);
    ASSERT_TRUE(inserted.IsValid());
    DgnElementId multiPartElemId = inserted->GetElementId();
    m_db->SaveChanges();

    // GeometryEntries yields 2 occurrences referencing the same PartId, each with volume=1, non-null IGeometry,
    // and the sub-category of its own part instance.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT p.EntryPath, p.NativeType, p.PartId, iModel_volume(p.Geometry), p.IGeometry, p.SubCategoryId "
        "FROM GeomVLib.GeometryEntries(?) p ORDER BY p.EntryPath"));
    stmt.BindId(1, multiPartElemId);
    int rows = 0;
    while (BE_SQLITE_ROW == stmt.Step())
        {
        EXPECT_STREQ("SolidPrimitive", stmt.GetValueText(1));
        EXPECT_EQ(partId, stmt.GetValueId<DgnGeometryPartId>(2));
        EXPECT_NEAR(1.0, stmt.GetValueDouble(3), 1e-6);
        EXPECT_FALSE(stmt.IsValueNull(4));
        if (rows < 2)
            EXPECT_EQ(expectedSubCategories[rows], stmt.GetValueId<DgnSubCategoryId>(5));
        ++rows;
        }
    EXPECT_EQ(2, rows);
    }

    // Whole-element iModel_volume rejects multi-solid element (must select entries via GeometryEntries).
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db, "SELECT iModel_volume(g.Geometry) FROM GeomVLib.ElementGeometry(?) g"));
    stmt.BindId(1, multiPartElemId);
    EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step());
    }

    // NULL ID and non-geometric ID (RootSubject) yield 0 rows (ordinary join semantics).
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db, "SELECT g.ElementId FROM GeomVLib.ElementGeometry(?) g"));
    stmt.BindNull(1);
    EXPECT_EQ(BE_SQLITE_DONE, stmt.Step());

    stmt.Reset();
    stmt.ClearBindings();
    stmt.BindId(1, DgnElementId(1ULL)); // BisCore.Subject (non-geometric)
    EXPECT_EQ(BE_SQLITE_DONE, stmt.Step());
    }
    }

TEST_F(GeometryQueryTests, GeometryEntriesReadsOnlyRequestedOccurrences)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);
    auto model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());
    auto partBuilder = GeometryBuilder::CreateGeometryPart(*m_db, true);
    auto line = ICurvePrimitive::CreateLine(DSegment3d::From(DPoint3d::FromZero(), DPoint3d::From(1, 0, 0)));
    ASSERT_TRUE(partBuilder->Append(*line));
    auto part = DgnGeometryPart::Create(m_db->GetDictionaryModel(), "RemovedPart");
    ASSERT_EQ(SUCCESS, partBuilder->Finish(*part));
    ASSERT_TRUE(m_db->Elements().Insert<DgnGeometryPart>(*part).IsValid());

    auto elem = GenericPhysicalObject::Create(*model, GetDefaultCategoryId());
    auto const origin = DPoint3d::From(20, 30, 40);
    auto const angles = YawPitchRollAngles::FromDegrees(90, 0, 0);
    auto builder = GeometryBuilder::Create(*model, GetDefaultCategoryId(), origin, angles);
    ASSERT_TRUE(builder->Append(*line));
    ASSERT_TRUE(builder->Append(part->GetId(), DPoint3d::From(10, 0, 0)));
    ASSERT_EQ(SUCCESS, builder->Finish(*elem->ToGeometrySourceP()));
    auto inserted = m_db->Elements().Insert(*elem);
    ASSERT_TRUE(inserted.IsValid());

    {
    DgnDb::PurgeOperation purge(*m_db);
    ASSERT_EQ(DgnDbStatus::Success, m_db->Elements().Delete(part->GetId()));
    }

    // Neither output representation should advance the cursor or apply placement twice.
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT EntryPath, ST_AsText(Geometry), IGeometry FROM GeomVLib.GeometryEntries(?) LIMIT ?"));
    for (int limit : {1, 2})
        {
        SCOPED_TRACE(limit);
        ASSERT_EQ(ECSqlStatus::Success, stmt.BindId(1, inserted->GetElementId()));
        ASSERT_EQ(ECSqlStatus::Success, stmt.BindInt(2, limit));
        ASSERT_EQ(BE_SQLITE_ROW, stmt.Step()) << m_db->GetLastError().c_str();
        EXPECT_STREQ("0", stmt.GetValueText(0));
        EXPECT_STREQ("LINESTRING Z (20 30 40,20 31 40)", stmt.GetValueText(1));
        EXPECT_FALSE(stmt.IsValueNull(2));
        EXPECT_EQ(limit == 1 ? BE_SQLITE_DONE : BE_SQLITE_ERROR, stmt.Step());
        if (limit == 2)
            EXPECT_TRUE(m_db->GetLastError().ContainsI("does not exist")) << m_db->GetLastError().c_str();
        stmt.Reset();
        }
    }

TEST_F(GeometryQueryTests, GeometryEntriesStreamsLargePart)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);
    auto model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());
    auto partBuilder = GeometryBuilder::CreateGeometryPart(*m_db, true);
    auto line = ICurvePrimitive::CreateLine(DSegment3d::From(DPoint3d::FromZero(), DPoint3d::From(1, 0, 0)));
    // One more child than the full-part decode budget. Reading a prefix must still succeed.
    for (size_t i = 0; i < 250001; ++i)
        ASSERT_TRUE(partBuilder->Append(*line));
    auto part = DgnGeometryPart::Create(m_db->GetDictionaryModel(), "LargePart");
    ASSERT_EQ(SUCCESS, partBuilder->Finish(*part));
    ASSERT_TRUE(m_db->Elements().Insert<DgnGeometryPart>(*part).IsValid());
    auto host = GenericPhysicalObject::Create(*model, GetDefaultCategoryId());
    auto builder = GeometryBuilder::Create(*model, GetDefaultCategoryId(), DPoint3d::From(20, 30, 40), YawPitchRollAngles::FromDegrees(90, 0, 0));
    ASSERT_TRUE(builder->Append(part->GetId(), DPoint3d::From(2, 0, 0)));
    ASSERT_EQ(SUCCESS, builder->Finish(*host->ToGeometrySourceP()));
    auto inserted = m_db->Elements().Insert(*host);
    ASSERT_TRUE(inserted.IsValid());

    ECSqlStatement first;
    ASSERT_EQ(ECSqlStatus::Success, first.Prepare(*m_db,
        "SELECT EntryPath, ST_AsText(Geometry), IGeometry FROM GeomVLib.GeometryEntries(?) LIMIT 1"));
    first.BindId(1, inserted->GetElementId());
    ASSERT_EQ(BE_SQLITE_ROW, first.Step()) << m_db->GetLastError().c_str();
    EXPECT_STREQ("0/0", first.GetValueText(0));
    EXPECT_STREQ("LINESTRING Z (20 32 40,20 33 40)", first.GetValueText(1));
    EXPECT_FALSE(first.IsValueNull(2));
    EXPECT_EQ(BE_SQLITE_DONE, first.Step());

    ECSqlStatement all;
    ASSERT_EQ(ECSqlStatus::Success, all.Prepare(*m_db, "SELECT COUNT(*) FROM GeomVLib.GeometryEntries(?)"));
    all.BindId(1, inserted->GetElementId());
    EXPECT_EQ(BE_SQLITE_ERROR, all.Step());
    EXPECT_TRUE(m_db->GetLastError().ContainsI("GeometryPart entry count")) << m_db->GetLastError().c_str();
    }

TEST_F(GeometryQueryTests, DisjointPredicatesDoNotExpandRepeatedParts)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);
    auto model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());
    bvector<DPoint3d> points;
    for (int i = 0; i < 500; ++i)
        points.push_back(DPoint3d::From(i, 0, 0));

    // The same 250,500 points exceed either the atom or the resolved-entry budget.
    for (size_t pointsPerEntry : {500u, 1u})
        {
        SCOPED_TRACE(pointsPerEntry);
        bool const pointString = pointsPerEntry == points.size();
        auto partBuilder = GeometryBuilder::CreateGeometryPart(*m_db, true);
        for (size_t i = 0; i < points.size(); i += pointsPerEntry)
            ASSERT_TRUE(partBuilder->Append(*ICurvePrimitive::CreatePointString(&points[i], pointsPerEntry)));
        auto part = DgnGeometryPart::Create(m_db->GetDictionaryModel(), pointString ? "MultiPointPart" : "SeparatePointsPart");
        ASSERT_EQ(SUCCESS, partBuilder->Finish(*part));
        ASSERT_TRUE(m_db->Elements().Insert<DgnGeometryPart>(*part).IsValid());

        auto host = GenericPhysicalObject::Create(*model, GetDefaultCategoryId());
        auto builder = GeometryBuilder::Create(*model, GetDefaultCategoryId(), DPoint3d::FromZero());
        for (int i = 0; i < 501; ++i)
            ASSERT_TRUE(builder->Append(part->GetId(), DPoint3d::From(0, i, 0)));
        ASSERT_EQ(SUCCESS, builder->Finish(*host->ToGeometrySourceP()));
        auto inserted = m_db->Elements().Insert(*host);
        ASSERT_TRUE(inserted.IsValid());

        ECSqlStatement disjoint;
        ASSERT_EQ(ECSqlStatus::Success, disjoint.Prepare(*m_db,
            "SELECT ST_DWithin(g.Geometry, iModel_in_frame(ST_GeomFromText('POINT Z(1000 1000 0)'), g.FrameId), 1),"
            " ST_3DDWithin(iModel_in_frame(ST_GeomFromText('POINT Z(1000 1000 0)'), g.FrameId), g.Geometry, 1),"
            " iModel_is_ogc(g.Geometry) FROM GeomVLib.ElementGeometry(?) g"));
        ASSERT_EQ(ECSqlStatus::Success, disjoint.BindId(1, inserted->GetElementId()));
        ASSERT_EQ(BE_SQLITE_ROW, disjoint.Step()) << m_db->GetLastError().c_str();
        EXPECT_FALSE(disjoint.IsValueNull(0));
        EXPECT_FALSE(disjoint.IsValueNull(1));
        EXPECT_EQ(0, disjoint.GetValueInt(0));
        EXPECT_EQ(0, disjoint.GetValueInt(1));
        EXPECT_EQ(1, disjoint.GetValueInt(2));
        ASSERT_EQ(BE_SQLITE_DONE, disjoint.Step());

        ECSqlStatement full;
        ASSERT_EQ(ECSqlStatus::Success, full.Prepare(*m_db, "SELECT ST_Length(Geometry) FROM GeomVLib.ElementGeometry(?)"));
        ASSERT_EQ(ECSqlStatus::Success, full.BindId(1, inserted->GetElementId()));
        EXPECT_EQ(BE_SQLITE_ERROR, full.Step());
        EXPECT_TRUE(m_db->GetLastError().ContainsI(pointString ? "Expanded OGC" : "Expanded geometry entry")) << m_db->GetLastError().c_str();

        if (pointString)
            {
            ECSqlStatement entries;
            ASSERT_EQ(ECSqlStatus::Success, entries.Prepare(*m_db, "SELECT COUNT(*) FROM GeomVLib.GeometryEntries(?)"));
            ASSERT_EQ(ECSqlStatus::Success, entries.BindId(1, inserted->GetElementId()));
            ASSERT_EQ(BE_SQLITE_ROW, entries.Step());
            EXPECT_EQ(501, entries.GetValueInt(0));
            }
        }
    }

//---------------------------------------------------------------------------------------
// Candidates3d, Candidates2d (XY ignoring Z + 2D DrawingModel), Nearest3d (best-first
// exact ordering with tie-break and pre-k filters), and correlated spatial clash join.
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, IndexCandidatesNearestAndCorrelatedClashJoin)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);
    PhysicalModelPtr model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());

    DgnCategoryId pipingCat = InsertCategory("PipingCat");
    DgnCategoryId steelCat = InsertCategory("SteelCat");
    ASSERT_TRUE(pipingCat.IsValid() && steelCat.IsValid());

    // Pipe at [0,2]x[0,2]x[0,2]
    DgnElementId pipe1 = InsertSolidBox(*model, pipingCat, DPoint3d::From(1, 1, 1), DPoint3d::From(2, 2, 2));
    // Steel 1: overlapping pipe1 at [1.5,3.5]x[0,2]x[0,2] (gap = 0)
    DgnElementId steelHit = InsertSolidBox(*model, steelCat, DPoint3d::From(2.5, 1, 1), DPoint3d::From(2, 2, 2));
    // Steel 2: 0.4m away from pipe1 at [2.4,4.4]x[0,2]x[0,2] (gap = 0.4)
    DgnElementId steelNear = InsertSolidBox(*model, steelCat, DPoint3d::From(3.4, 1, 1), DPoint3d::From(2, 2, 2));
    // Steel 3: same XY as pipe1 but 50m higher in Z: [0,2]x[0,2]x[50,52]
    DgnElementId steelHighZ = InsertSolidBox(*model, steelCat, DPoint3d::From(1, 1, 51), DPoint3d::From(2, 2, 2));
    // Steel 4: far away at [100,102]x[100,102]x[0,2]
    DgnElementId steelFar = InsertSolidBox(*model, steelCat, DPoint3d::From(101, 101, 1), DPoint3d::From(2, 2, 2));
    ASSERT_TRUE(pipe1.IsValid() && steelHit.IsValid() && steelNear.IsValid() && steelHighZ.IsValid() && steelFar.IsValid());

    // Also add a 2D DrawingModel with two 2D elements to verify model-local 2D Candidates2d frame isolation.
    DgnCategoryId drawCat = DgnDbTestUtils::InsertDrawingCategory(*m_db, "GeomQueryDrawCat");
    DocumentListModelPtr docList = DgnDbTestUtils::InsertDocumentListModel(*m_db, "GeomQueryDrawList");
    DrawingPtr drawing = DgnDbTestUtils::InsertDrawing(*docList, "GeomQueryDrawing");
    DrawingModelPtr drawingModel = DgnDbTestUtils::InsertDrawingModel(*drawing);
    ASSERT_TRUE(drawingModel.IsValid());
    DgnElementId drawNear = InsertDrawingRect(*drawingModel, drawCat, 0, 0, 2, 2);
    DgnElementId drawFar = InsertDrawingRect(*drawingModel, drawCat, 50, 50, 52, 52);
    ASSERT_TRUE(drawNear.IsValid() && drawFar.IsValid());

    m_db->SaveChanges();

    // 1. Candidates3d with cheap ga.BBox includes steelHit & steelNear at clearance 0.5, excludes steelHighZ & steelFar.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT c.ElementId FROM GeomVLib.ElementGeometry(?) g, GeomVLib.Candidates3d(g.BBox, 0.5) c "
        "WHERE c.ElementId <> ? ORDER BY c.ElementId"));
    stmt.BindId(1, pipe1);
    stmt.BindId(2, pipe1);
    bset<DgnElementId> found;
    while (BE_SQLITE_ROW == stmt.Step())
        found.insert(stmt.GetValueId<DgnElementId>(0));

    EXPECT_TRUE(found.find(steelHit) != found.end());
    EXPECT_TRUE(found.find(steelNear) != found.end());
    EXPECT_TRUE(found.find(steelHighZ) == found.end());
    EXPECT_TRUE(found.find(steelFar) == found.end());
    }

    // 2. Candidates2d ignores Z separation: steelHighZ (50m above in Z, overlapping XY) MUST be returned!
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT c.ElementId FROM GeomVLib.ElementGeometry(?) g, GeomVLib.Candidates2d(g.BBox, 0.0) c "
        "WHERE c.ElementId <> ?"));
    stmt.BindId(1, pipe1);
    stmt.BindId(2, pipe1);
    bset<DgnElementId> found;
    while (BE_SQLITE_ROW == stmt.Step())
        found.insert(stmt.GetValueId<DgnElementId>(0));

    EXPECT_TRUE(found.find(steelHit) != found.end());
    EXPECT_TRUE(found.find(steelHighZ) != found.end());
    EXPECT_TRUE(found.find(steelFar) == found.end());
    EXPECT_TRUE(found.find(drawNear) == found.end()); // different frame!
    }

    // 3. Candidates2d on 2D DrawingModel finds only drawNear in that model's frame.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT c.ElementId FROM GeomVLib.ElementGeometry(?) g, GeomVLib.Candidates2d(g.BBox, 0.5) c"));
    stmt.BindId(1, drawNear);
    bset<DgnElementId> found;
    while (BE_SQLITE_ROW == stmt.Step())
        found.insert(stmt.GetValueId<DgnElementId>(0));

    EXPECT_EQ(1U, found.size());
    EXPECT_TRUE(found.find(drawNear) != found.end());
    EXPECT_TRUE(found.find(drawFar) == found.end());
    }

    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT iModel_3d_distance(g.Geometry, g.Geometry, 0.01) FROM GeomVLib.ElementGeometry(?) g"));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindId(1, drawNear));
    EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step());
    EXPECT_TRUE(m_db->GetLastError().ContainsI("2D model frames"));
    }

    // 4. Correlated clash join (plan §7 F): piping vs steel using ga.BBox + iModel_solid_distance.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT PipeId, SteelId, Gap "
        "FROM ("
        "  SELECT a.ECInstanceId AS PipeId, "
        "         b.ECInstanceId AS SteelId, "
        "         iModel_solid_distance(ga.Geometry, gb.Geometry) AS Gap "
        "  FROM BisCore.PhysicalElement a, "
        "       GeomVLib.ElementGeometry(a.ECInstanceId) ga, "
        "       GeomVLib.Candidates3d(ga.BBox, 0.5) c, "
        "       BisCore.PhysicalElement b, "
        "       GeomVLib.ElementGeometry(b.ECInstanceId) gb "
        "  WHERE a.Category.Id = ? "
        "    AND b.ECInstanceId = c.ElementId "
        "    AND b.Category.Id = ?"
        ") "
        "WHERE Gap <= 0.5 "
        "ORDER BY Gap, PipeId, SteelId"));
    stmt.BindId(1, pipingCat);
    stmt.BindId(2, steelCat);

    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(pipe1, stmt.GetValueId<DgnElementId>(0));
    EXPECT_EQ(steelHit, stmt.GetValueId<DgnElementId>(1));
    EXPECT_NEAR(0.0, stmt.GetValueDouble(2), 1e-5);

    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(pipe1, stmt.GetValueId<DgnElementId>(0));
    EXPECT_EQ(steelNear, stmt.GetValueId<DgnElementId>(1));
    EXPECT_NEAR(0.4, stmt.GetValueDouble(2), 1e-5);

    EXPECT_EQ(BE_SQLITE_DONE, stmt.Step());
    }

    // 5. Nearest3d returns exact best-first nearest-k on OGC 3D geometries with self-exclusion,
    //    model filter, and deterministic ElementId tie-breaking; rejects native solids strictly.
    {
    PhysicalModelPtr ogcModel = DgnDbTestUtils::InsertPhysicalModel(*m_db, "NearestOgcModel");
    ASSERT_TRUE(ogcModel.IsValid());

    DgnElementId targetLine = InsertLineElement(*ogcModel, GetDefaultCategoryId(), DPoint3d::From(0, 0, 0), DPoint3d::From(2, 0, 0));
    DgnElementId nearLine   = InsertLineElement(*ogcModel, GetDefaultCategoryId(), DPoint3d::From(0, 1, 0), DPoint3d::From(2, 1, 0));   // dist = 1
    DgnElementId tieLineA   = InsertLineElement(*ogcModel, GetDefaultCategoryId(), DPoint3d::From(0, 3, 0), DPoint3d::From(2, 3, 0));   // dist = 3
    DgnElementId tieLineB   = InsertLineElement(*ogcModel, GetDefaultCategoryId(), DPoint3d::From(0, -3, 0), DPoint3d::From(2, -3, 0)); // dist = 3
    DgnElementId farLine    = InsertLineElement(*ogcModel, GetDefaultCategoryId(), DPoint3d::From(0, 50, 0), DPoint3d::From(2, 50, 0)); // dist = 50
    ASSERT_TRUE(targetLine.IsValid() && nearLine.IsValid() && tieLineA.IsValid() && tieLineB.IsValid() && farLine.IsValid());
    m_db->SaveChanges();

    DgnElementId expectedTieFirst = (tieLineA.GetValue() < tieLineB.GetValue()) ? tieLineA : tieLineB;

    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT n.ElementId, n.Distance "
        "FROM GeomVLib.ElementGeometry(?) t, "
        "     GeomVLib.Nearest3d(t.Geometry, 2, ?, ?) n "
        "ORDER BY n.Distance, n.ElementId"));
    stmt.BindId(1, targetLine);
    stmt.BindId(2, targetLine);
    stmt.BindId(3, ogcModel->GetModelId());

    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(nearLine, stmt.GetValueId<DgnElementId>(0));
    EXPECT_NEAR(1.0, stmt.GetValueDouble(1), 1e-6);

    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(expectedTieFirst, stmt.GetValueId<DgnElementId>(0));
    EXPECT_NEAR(3.0, stmt.GetValueDouble(1), 1e-6);

    EXPECT_EQ(BE_SQLITE_DONE, stmt.Step());

    // Nearest3d is strictly OGC 3D: native solids must return an error, not silently approximate.
    ECSqlStatement solidNearest;
    ASSERT_EQ(ECSqlStatus::Success, solidNearest.Prepare(*m_db,
        "SELECT n.ElementId, n.Distance "
        "FROM GeomVLib.ElementGeometry(?) t, "
        "     GeomVLib.Nearest3d(t.Geometry, 2, ?, ?) n"));
    solidNearest.BindId(1, pipe1);
    solidNearest.BindId(2, pipe1);
    solidNearest.BindId(3, model->GetModelId());
    EXPECT_EQ(BE_SQLITE_ERROR, solidNearest.Step());
    }
    }

TEST_F(GeometryQueryTests, FilteredNearestKeepsSnappedTiesAcrossIndexStrategies)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);
    auto model = DgnDbTestUtils::InsertPhysicalModel(*m_db, "SnappedTies");
    ASSERT_TRUE(model.IsValid());
    auto const category = GetDefaultCategoryId();
    auto const end = DPoint3d::From(1, 0, 0);
    // The true zero is visited first by box distance. Both distances report zero,
    // so the slightly farther line must win on its smaller element ID.
    auto const almost = InsertLineElement(*model, category, DPoint3d::From(5e-10, 0, 0), end);
    auto const exact = InsertLineElement(*model, category, DPoint3d::FromZero(), end);
    ASSERT_TRUE(almost.IsValid() && exact.IsValid());
    ASSERT_LT(almost.GetValue(), exact.GetValue());

    auto check = [&]()
        {
        for (bool mixed : {false, true})
            {
            ECSqlStatement stmt;
            ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db, "SELECT ElementId, Distance FROM GeomVLib.Nearest3d("
                "iModel_in_frame(ST_GeomFromText('POINT Z(0 0 0)'), 'spatial3d'), 1, NULL, ?, ?)"));
            ASSERT_EQ(ECSqlStatus::Success, stmt.BindId(1, model->GetModelId()));
            ASSERT_EQ(ECSqlStatus::Success, mixed ? stmt.BindDouble(2, 0.01) : stmt.BindNull(2));
            ASSERT_EQ(BE_SQLITE_ROW, stmt.Step()) << m_db->GetLastError().c_str();
            EXPECT_EQ(almost, stmt.GetValueId<DgnElementId>(0));
            EXPECT_EQ(0.0, stmt.GetValueDouble(1));
            EXPECT_EQ(BE_SQLITE_DONE, stmt.Step());
            }
        };
    check();
    // Outgrow the model probe. A matching element beyond its prefix must still be found.
    for (int i = 0; i < 40; ++i)
        ASSERT_TRUE(InsertLineElement(*model, category, DPoint3d::From(0, 10 + i, 0), DPoint3d::From(1, 10 + i, 0)).IsValid());
    check();
    ECSqlStatement candidates;
    ASSERT_EQ(ECSqlStatus::Success, candidates.Prepare(*m_db,
        "SELECT COUNT(*) FROM GeomVLib.Candidates3d(iModel_bbox(-1, 48.9, -1, 2, 49.1, 1), 0) WHERE ModelId = ?"));
    ASSERT_EQ(ECSqlStatus::Success, candidates.BindId(1, model->GetModelId()));
    ASSERT_EQ(BE_SQLITE_ROW, candidates.Step());
    EXPECT_EQ(1, candidates.GetValueInt(0));
    }

//---------------------------------------------------------------------------------------
// Interrupt check stops spatial operations with an error instead of returning partial rows.
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, InterruptReturnsError)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);

    // Keep an active statement open so SQLite preserves the interrupt flag across steps
    // (sqlite3_step clears isInterrupted only when db->nVdbeActive == 0).
    ECSqlStatement activeStmt;
    ASSERT_EQ(ECSqlStatus::Success, activeStmt.Prepare(*m_db, "SELECT Name FROM GeomVLib.Capabilities(NULL)"));
    ASSERT_EQ(BE_SQLITE_ROW, activeStmt.Step());

    // Prepare before interrupting: ECSQL class resolution may run schema SQL, which the interrupt would abort.
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_Distance(ST_GeomFromText('POINT(0 0)'), ST_GeomFromText('POINT(3 4)')) FROM BisCore.Subject LIMIT 1"));

    m_db->Interrupt();
    EXPECT_TRUE(m_db->IsInterrupted());

    DbResult res = stmt.Step();
    EXPECT_EQ(BE_SQLITE_INTERRUPT, res);

    // Reset active statements before TearDown so SaveChanges starts with nVdbeActive == 0.
    stmt.Reset();
    activeStmt.Reset();
    }

//---------------------------------------------------------------------------------------
// Regression coverage for coplanar 3D distance/intersection, 3D line piercing a polygon
// interior, multi-shell closed polyface containment, and non-triangulated concave solids.
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, Coplanar3dDistanceLinePiercingAndMultiShellContainment)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);
    PhysicalModelPtr model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());

    // 1. Coplanar disjoint 3D polygons (z = 0): exact distance sqrt(2), not false 0.0.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_3DDistance(ST_GeomFromText('POLYGON Z ((0 0 0, 1 0 0, 1 1 0, 0 1 0, 0 0 0))'), "
        "                     ST_GeomFromText('POLYGON Z ((2 2 0, 3 2 0, 3 3 0, 2 3 0, 2 2 0))')), "
        "       ST_3DIntersects(ST_GeomFromText('POLYGON Z ((0 0 0, 1 0 0, 1 1 0, 0 1 0, 0 0 0))'), "
        "                       ST_GeomFromText('POLYGON Z ((2 2 0, 3 2 0, 3 3 0, 2 3 0, 2 2 0))')), "
        "       ST_3DDistance(ST_GeomFromText('POLYGON Z ((0 0 0, 2 0 0, 2 2 0, 0 2 0, 0 0 0))'), "
        "                     ST_GeomFromText('POLYGON Z ((1 1 0, 3 1 0, 3 3 0, 1 3 0, 1 1 0))')), "
        "       ST_3DIntersects(ST_GeomFromText('POLYGON Z ((0 0 0, 2 0 0, 2 2 0, 0 2 0, 0 0 0))'), "
        "                       ST_GeomFromText('POLYGON Z ((1 1 0, 3 1 0, 3 3 0, 1 3 0, 1 1 0))')) "
        "FROM BisCore.Subject LIMIT 1"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_NEAR(std::sqrt(2.0), stmt.GetValueDouble(0), 1e-6);
    EXPECT_EQ(0, stmt.GetValueInt(1));
    EXPECT_NEAR(0.0, stmt.GetValueDouble(2), 1e-6);
    EXPECT_EQ(1, stmt.GetValueInt(3));
    }

    // 2. 3D LineString transversely piercing a 3D Polygon interior (away from all edges).
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_3DDistance(ST_GeomFromText('LINESTRING Z (0.5 0.5 -1, 0.5 0.5 1)'), "
        "                     ST_GeomFromText('POLYGON Z ((0 0 0, 1 0 0, 1 1 0, 0 1 0, 0 0 0))')), "
        "       ST_3DIntersects(ST_GeomFromText('LINESTRING Z (0.5 0.5 -1, 0.5 0.5 1)'), "
        "                       ST_GeomFromText('POLYGON Z ((0 0 0, 1 0 0, 1 1 0, 0 1 0, 0 0 0))')) "
        "FROM BisCore.Subject LIMIT 1"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_NEAR(0.0, stmt.GetValueDouble(0), 1e-6);
    EXPECT_EQ(1, stmt.GetValueInt(1));
    }

    // 3. Coplanar disjoint 3D solid boxes sharing the z = 0 plane: exact distance sqrt(2), not false 0.0.
    DgnElementId boxA = InsertSolidBox(*model, GetDefaultCategoryId(), DPoint3d::From(0.5, 0.5, 0.5), DPoint3d::From(1, 1, 1));
    DgnElementId boxB = InsertSolidBox(*model, GetDefaultCategoryId(), DPoint3d::From(2.5, 2.5, 0.5), DPoint3d::From(1, 1, 1));
    ASSERT_TRUE(boxA.IsValid() && boxB.IsValid());

    // 4. Multi-shell closed polyface: shell 0 is outside boxA at [10,11]^3, shell 1 is strictly inside boxA at [0.25,0.75]^3.
    DgnElementId multiShellId;
    {
    IFacetOptionsPtr opts = IFacetOptions::Create();
    opts->SetMaxPerFace(3);
    opts->SetConvexFacetsRequired(true);
    IPolyfaceConstructionPtr meshBuilder = IPolyfaceConstruction::Create(*opts);
    ISolidPrimitivePtr outerShell = ISolidPrimitive::CreateDgnBox(DgnBoxDetail::InitFromCenterAndSize(DPoint3d::From(10.5, 10.5, 0.5), DPoint3d::From(1, 1, 1), true));
    ISolidPrimitivePtr innerShell = ISolidPrimitive::CreateDgnBox(DgnBoxDetail::InitFromCenterAndSize(DPoint3d::From(0.5, 0.5, 0.5), DPoint3d::From(0.5, 0.5, 0.5), true));
    ASSERT_TRUE(meshBuilder->AddSolidPrimitive(*outerShell));
    ASSERT_TRUE(meshBuilder->AddSolidPrimitive(*innerShell));
    PolyfaceHeaderPtr mesh = meshBuilder->GetClientMeshPtr();
    ASSERT_TRUE(mesh.IsValid() && mesh->IsClosedByEdgePairing());

    auto elem = GenericPhysicalObject::Create(*model, GetDefaultCategoryId());
    GeometryBuilderPtr gb = GeometryBuilder::Create(*model, GetDefaultCategoryId(), DPoint3d::FromZero());
    ASSERT_TRUE(gb->Append(*mesh));
    ASSERT_EQ(SUCCESS, gb->Finish(*elem->ToGeometrySourceP()));
    auto inserted = m_db->Elements().Insert(*elem);
    ASSERT_TRUE(inserted.IsValid());
    multiShellId = inserted->GetElementId();
    }

    m_db->SaveChanges();

    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT iModel_solid_distance(a.Geometry, b.Geometry), "
        "       iModel_solid_intersects(a.Geometry, b.Geometry), "
        "       iModel_solid_distance(a.Geometry, m.Geometry), "
        "       iModel_solid_intersects(a.Geometry, m.Geometry) "
        "FROM GeomVLib.ElementGeometry(?) a, GeomVLib.ElementGeometry(?) b, GeomVLib.ElementGeometry(?) m"));
    stmt.BindId(1, boxA);
    stmt.BindId(2, boxB);
    stmt.BindId(3, multiShellId);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_NEAR(std::sqrt(2.0), stmt.GetValueDouble(0), 1e-5);
    EXPECT_EQ(0, stmt.GetValueInt(1));
    EXPECT_NEAR(0.0, stmt.GetValueDouble(2), 1e-5);
    EXPECT_EQ(1, stmt.GetValueInt(3));
    }
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT iModel_3d_contains(a.Geometry, m.Geometry) "
        "FROM GeomVLib.ElementGeometry(?) a, GeomVLib.ElementGeometry(?) m"));
    stmt.BindId(1, boxA);
    stmt.BindId(2, multiShellId);
    EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step());
    EXPECT_TRUE(m_db->GetLastError().ContainsI("non-convex")) << m_db->GetLastError().c_str();
    }
    }

//---------------------------------------------------------------------------------------
// Regression coverage for OGC ST_Contains (MultiLineString mod-2 boundary, gap detection,
// mixed GeometryCollection), CurveVector LineString WKT/WKB export, and GeometryEntries OgcType.
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, OgcContains2dMod2MixedCollectionAndCurveVectorExport)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);
    PhysicalModelPtr model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());

    // 1. MultiLineString mod-2 boundary rule (degree 2 interior vs degree 3 boundary),
    //    H-shaped gap rejection, and mixed GeometryCollection(Polygon, LineString).
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT "
        "  ST_Contains(ST_GeomFromText('MULTILINESTRING((0 0, 1 0), (1 0, 2 0))'), ST_GeomFromText('POINT(1 0)')), "
        "  ST_Contains(ST_GeomFromText('MULTILINESTRING((0 0, 1 0), (1 0, 2 0), (1 0, 1 1))'), ST_GeomFromText('POINT(1 0)')), "
        "  ST_Contains(ST_GeomFromText('MULTILINESTRING((0 0, 0 2), (0 1, 2 1), (2 0, 2 2))'), ST_GeomFromText('LINESTRING(0 0, 2 2)')), "
        "  ST_Contains(ST_GeomFromText('GEOMETRYCOLLECTION(POLYGON((0 0, 2 0, 2 2, 0 2, 0 0)), LINESTRING(2 1, 4 1))'), ST_GeomFromText('LINESTRING(1 1, 3 1)')), "
        "  ST_Contains(ST_GeomFromText('GEOMETRYCOLLECTION(POLYGON((0 0, 2 0, 2 2, 0 2, 0 0)), LINESTRING(2 1, 4 1))'), ST_GeomFromText('LINESTRING(0 0, 2 0)')) "
        "FROM BisCore.Subject LIMIT 1"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(1, stmt.GetValueInt(0));
    EXPECT_EQ(0, stmt.GetValueInt(1));
    EXPECT_EQ(0, stmt.GetValueInt(2));
    EXPECT_EQ(1, stmt.GetValueInt(3));
    EXPECT_EQ(0, stmt.GetValueInt(4));
    }

    // 2. Multi-segment open CurveVector LineString exports via ST_AsText & ST_AsBinary,
    //    and GeometryEntries.Geometry preserves OgcType on individual entries.
    DgnElementId multiSegLineId;
    {
    auto elem = GenericPhysicalObject::Create(*model, GetDefaultCategoryId());
    GeometryBuilderPtr gb = GeometryBuilder::Create(*model, GetDefaultCategoryId(), DPoint3d::FromZero());
    CurveVectorPtr path = CurveVector::Create(CurveVector::BOUNDARY_TYPE_Open);
    path->Add(ICurvePrimitive::CreateLine(DSegment3d::From(DPoint3d::From(0, 0, 0), DPoint3d::From(1, 0, 0))));
    path->Add(ICurvePrimitive::CreateLine(DSegment3d::From(DPoint3d::From(1, 0, 0), DPoint3d::From(1, 2, 0))));
    ASSERT_TRUE(gb->Append(*path));
    ASSERT_EQ(SUCCESS, gb->Finish(*elem->ToGeometrySourceP()));
    auto inserted = m_db->Elements().Insert(*elem);
    ASSERT_TRUE(inserted.IsValid());
    multiSegLineId = inserted->GetElementId();
    }
    m_db->SaveChanges();

    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_AsText(g.Geometry), "
        "       ST_Length(ST_GeomFromWKB(ST_AsBinary(g.Geometry))), "
        "       ST_GeometryType(e.Geometry), "
        "       ST_AsText(e.Geometry) "
        "FROM GeomVLib.ElementGeometry(?) g, GeomVLib.GeometryEntries(?) e"));
    stmt.BindId(1, multiSegLineId);
    stmt.BindId(2, multiSegLineId);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_TRUE(Utf8String(stmt.GetValueText(0)).StartsWith("LINESTRING Z ("));
    EXPECT_NEAR(3.0, stmt.GetValueDouble(1), 1e-6);
    EXPECT_STREQ("ST_LineString", stmt.GetValueText(2));
    EXPECT_TRUE(Utf8String(stmt.GetValueText(3)).StartsWith("LINESTRING Z ("));
    }
    }

//---------------------------------------------------------------------------------------
// Regression coverage for BsplineSurface and mirrored-part surface area, UnionRegion
// linearization in iModel_to_ogc('linearize'), and pathological chordTolerance guards.
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, SurfaceAreaBsplineUnionRegionLinearizeAndToleranceGuards)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);
    PhysicalModelPtr model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());

    // 1. Planar 2x3 BsplineSurface (area = 6.0).
    DgnElementId bsurfId;
    {
    bvector<DPoint3d> poles = {
        DPoint3d::From(0, 0, 0), DPoint3d::From(2, 0, 0),
        DPoint3d::From(0, 3, 0), DPoint3d::From(2, 3, 0)
    };
    MSBsplineSurfacePtr surf = MSBsplineSurface::CreateFromPolesAndOrder(poles, nullptr, nullptr, 2, 2, false, nullptr, 2, 2, false, false);
    ASSERT_TRUE(surf.IsValid());
    auto elem = GenericPhysicalObject::Create(*model, GetDefaultCategoryId());
    GeometryBuilderPtr gb = GeometryBuilder::Create(*model, GetDefaultCategoryId(), DPoint3d::FromZero());
    ASSERT_TRUE(gb->Append(*surf));
    ASSERT_EQ(SUCCESS, gb->Finish(*elem->ToGeometrySourceP()));
    auto inserted = m_db->Elements().Insert(*elem);
    ASSERT_TRUE(inserted.IsValid());
    bsurfId = inserted->GetElementId();
    }

    // 2. Unit-cube SolidPrimitive in a GeometryPart placed with uniform scale 2, plus a left-handed mirrored DgnBoxDetail: area = 6 * 2^2 = 24.
    DgnElementId scaledPartHostId;
    DgnElementId mirroredBoxId;
    {
    GeometryBuilderPtr partBuilder = GeometryBuilder::CreateGeometryPart(*m_db, true);
    ISolidPrimitivePtr unitBox = ISolidPrimitive::CreateDgnBox(DgnBoxDetail::InitFromCenterAndSize(DPoint3d::From(0.5, 0.5, 0.5), DPoint3d::From(1, 1, 1), true));
    ASSERT_TRUE(partBuilder->Append(*unitBox));
    DgnGeometryPartPtr part = DgnGeometryPart::Create(m_db->GetDictionaryModel(), "ScaledUnitBoxPart");
    ASSERT_EQ(SUCCESS, partBuilder->Finish(*part));
    ASSERT_TRUE(m_db->Elements().Insert<DgnGeometryPart>(*part).IsValid());

    auto elem = GenericPhysicalObject::Create(*model, GetDefaultCategoryId());
    GeometryBuilderPtr gb = GeometryBuilder::Create(*model, GetDefaultCategoryId(), DPoint3d::FromZero());
    Transform uniformScale = Transform::FromRowValues(2, 0, 0, 0, 0, 2, 0, 0, 0, 0, 2, 0);
    ASSERT_TRUE(gb->Append(part->GetId(), uniformScale));
    ASSERT_EQ(SUCCESS, gb->Finish(*elem->ToGeometrySourceP()));
    auto inserted = m_db->Elements().Insert(*elem);
    ASSERT_TRUE(inserted.IsValid());
    scaledPartHostId = inserted->GetElementId();

    DgnBoxDetail mirroredDetail(
        DPoint3d::From(0, 0, 0),
        DPoint3d::From(0, 0, 2),
        DVec3d::From(-1, 0, 0),
        DVec3d::From(0, 1, 0),
        2.0, 2.0, 2.0, 2.0, true);
    ISolidPrimitivePtr mirroredBox = ISolidPrimitive::CreateDgnBox(mirroredDetail);
    ASSERT_TRUE(mirroredBox.IsValid());
    auto mirElem = GenericPhysicalObject::Create(*model, GetDefaultCategoryId());
    GeometryBuilderPtr mirGb = GeometryBuilder::Create(*model, GetDefaultCategoryId(), DPoint3d::FromZero());
    ASSERT_TRUE(mirGb->Append(*mirroredBox));
    ASSERT_EQ(SUCCESS, mirGb->Finish(*mirElem->ToGeometrySourceP()));
    auto mirInserted = m_db->Elements().Insert(*mirElem);
    ASSERT_TRUE(mirInserted.IsValid());
    mirroredBoxId = mirInserted->GetElementId();
    }

    // 3. UnionRegion of two curved circular disks linearized via iModel_to_ogc('linearize').
    DgnElementId unionRegionId;
    {
    CurveVectorPtr unionCv = CurveVector::Create(CurveVector::BOUNDARY_TYPE_UnionRegion);
    CurveVectorPtr diskA = CurveVector::CreateDisk(DEllipse3d::FromCenterRadiusXY(DPoint3d::From(0, 0, 0), 1.0));
    CurveVectorPtr diskB = CurveVector::CreateDisk(DEllipse3d::FromCenterRadiusXY(DPoint3d::From(5, 0, 0), 1.0));
    ASSERT_TRUE(diskA.IsValid() && diskB.IsValid());
    unionCv->Add(diskA);
    unionCv->Add(diskB);

    auto elem = GenericPhysicalObject::Create(*model, GetDefaultCategoryId());
    GeometryBuilderPtr gb = GeometryBuilder::Create(*model, GetDefaultCategoryId(), DPoint3d::FromZero());
    ASSERT_TRUE(gb->Append(*unionCv));
    ASSERT_EQ(SUCCESS, gb->Finish(*elem->ToGeometrySourceP()));
    auto inserted = m_db->Elements().Insert(*elem);
    ASSERT_TRUE(inserted.IsValid());
    unionRegionId = inserted->GetElementId();
    }

    m_db->SaveChanges();

    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT iModel_surface_area(b.Geometry), "
        "       iModel_surface_area(m.Geometry), "
        "       ST_GeometryType(iModel_to_ogc(u.Geometry, 'linearize', 0.01)), "
        "       ST_Area(iModel_to_ogc(u.Geometry, 'linearize', 0.01)), "
        "       ST_AsText(iModel_to_ogc(u.Geometry, 'linearize', 0.01)), "
        "       iModel_surface_area(mb.Geometry) "
        "FROM GeomVLib.ElementGeometry(?) b, GeomVLib.ElementGeometry(?) m, GeomVLib.ElementGeometry(?) u, GeomVLib.ElementGeometry(?) mb"));
    stmt.BindId(1, bsurfId);
    stmt.BindId(2, scaledPartHostId);
    stmt.BindId(3, unionRegionId);
    stmt.BindId(4, mirroredBoxId);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_NEAR(6.0, stmt.GetValueDouble(0), 1e-4);
    EXPECT_NEAR(24.0, stmt.GetValueDouble(1), 1e-4);
    EXPECT_STREQ("ST_MultiPolygon", stmt.GetValueText(2));
    EXPECT_NEAR(2.0 * msGeomConst_pi, stmt.GetValueDouble(3), 0.15);
    EXPECT_TRUE(Utf8String(stmt.GetValueText(4)).StartsWith("MULTIPOLYGON Z ("));
    EXPECT_NEAR(24.0, stmt.GetValueDouble(5), 1e-4);
    }

    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT iModel_3d_penetration_depth(a.Geometry, a.Geometry), "
        "       iModel_3d_penetration_depth(a.Geometry, b.Geometry), "
        "       ST_3DLength(iModel_3d_closest_points(a.Geometry, b.Geometry)) "
        "FROM GeomVLib.ElementGeometry(?) a, GeomVLib.ElementGeometry(?) b"));
    stmt.BindId(1, scaledPartHostId);
    stmt.BindId(2, mirroredBoxId);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step()) << m_db->GetLastError().c_str();
    EXPECT_NEAR(2.0, stmt.GetValueDouble(0), 1e-9);
    ASSERT_FALSE(stmt.IsValueNull(1));
    ASSERT_FALSE(stmt.IsValueNull(2));
    EXPECT_EQ(0.0, stmt.GetValueDouble(1));
    EXPECT_NEAR(0.0, stmt.GetValueDouble(2), 1e-9);
    }

    // The smaller triangle is transformed into the scaled box's frame in either argument order.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "WITH pair AS (SELECT g.Geometry AS boxGeom, "
        "iModel_in_frame(ST_GeomFromText('POLYGON Z((0 0 4, 1 0 4, 0 1 4, 0 0 4))'), g.FrameId) AS triGeom "
        "FROM GeomVLib.ElementGeometry(?) g) "
        "SELECT iModel_3d_distance(triGeom, boxGeom, 0.01), iModel_3d_distance(boxGeom, triGeom, 0.01), "
        "iModel_3d_dwithin(triGeom, boxGeom, 1.9, 0.01), iModel_3d_dwithin(triGeom, boxGeom, 2.0, 0.01) FROM pair"));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindId(1, scaledPartHostId));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_NEAR(2.0, stmt.GetValueDouble(0), 1e-9);
    EXPECT_NEAR(2.0, stmt.GetValueDouble(1), 1e-9);
    EXPECT_EQ(0, stmt.GetValueInt(2));
    EXPECT_EQ(1, stmt.GetValueInt(3));
    }

    // 4. Pathologically tiny chordTolerance is rejected before unbounded GeomLibs allocation.
    {
    ECSqlStatement badTess;
    ASSERT_EQ(ECSqlStatus::Success, badTess.Prepare(*m_db,
        "SELECT iModel_tessellate(b.Geometry, 1e-12) FROM GeomVLib.ElementGeometry(?) b"));
    badTess.BindId(1, bsurfId);
    EXPECT_EQ(BE_SQLITE_ERROR, badTess.Step());

    ECSqlStatement badLin;
    ASSERT_EQ(ECSqlStatus::Success, badLin.Prepare(*m_db,
        "SELECT iModel_to_ogc(u.Geometry, 'linearize', 1e-12) FROM GeomVLib.ElementGeometry(?) u"));
    badLin.BindId(1, unionRegionId);
    EXPECT_EQ(BE_SQLITE_ERROR, badLin.Step());
    }
    }

//---------------------------------------------------------------------------------------
// Regression coverage for R-tree MATCH validation, VTab constraint/input validation,
// strict WKT/FrameId parsing, and malformed WKB/IMGQ blob hardening.
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, RTreeMatchVTabConstraintAndParserHardening)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);
    PhysicalModelPtr model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());

    DgnElementId boxId = InsertSolidBox(*model, GetDefaultCategoryId(), DPoint3d::From(1, 1, 1), DPoint3d::From(2, 2, 2));
    ASSERT_TRUE(boxId.IsValid());
    m_db->SaveChanges();

    auto expectStepError = [](DbResult rc)
        {
        EXPECT_EQ(BE_SQLITE_ERROR, rc);
        };

    // 1. R-tree MATCH functions reject non-blob, wrong-size blob, and NaN/inverted boxes,
    //    and return 0 rows cleanly on NullRange.
    {
    ECSqlStatement badType;
    ASSERT_EQ(ECSqlStatus::Success, badType.Prepare(*m_db,
        "SELECT rt.ECInstanceId FROM BisCore.SpatialIndex rt WHERE rt.ECInstanceId MATCH iModel_spatial_overlap_aabb_xy(123)"));
    expectStepError(badType.Step());

    Byte const shortBlob[2] = { 0x01, 0x02 };
    ECSqlStatement badSize;
    ASSERT_EQ(ECSqlStatus::Success, badSize.Prepare(*m_db,
        "SELECT rt.ECInstanceId FROM BisCore.SpatialIndex rt WHERE rt.ECInstanceId MATCH iModel_spatial_distance_aabb(?)"));
    badSize.BindBlob(1, shortBlob, sizeof(shortBlob), IECSqlBinder::MakeCopy::Yes);
    expectStepError(badSize.Step());

    DRange3d nanRange = DRange3d::From(0, 0, 0, 2, 2, 2);
    nanRange.low.x = std::numeric_limits<double>::quiet_NaN();
    ECSqlStatement badNan;
    ASSERT_EQ(ECSqlStatus::Success, badNan.Prepare(*m_db,
        "SELECT rt.ECInstanceId FROM BisCore.SpatialIndex rt WHERE rt.ECInstanceId MATCH iModel_spatial_overlap_aabb_xy(?)"));
    badNan.BindBlob(1, &nanRange, sizeof(nanRange), IECSqlBinder::MakeCopy::Yes);
    expectStepError(badNan.Step());

    DRange3d nullRange = DRange3d::NullRange();
    ECSqlStatement nullBox;
    ASSERT_EQ(ECSqlStatus::Success, nullBox.Prepare(*m_db,
        "SELECT rt.ECInstanceId FROM BisCore.SpatialIndex rt WHERE rt.ECInstanceId MATCH iModel_spatial_overlap_aabb_xy(?)"));
    nullBox.BindBlob(1, &nullRange, sizeof(nullRange), IECSqlBinder::MakeCopy::Yes);
    EXPECT_EQ(BE_SQLITE_DONE, nullBox.Step());
    }

    // 2. Candidates3d validates required query/distance even when pushed-down ModelId EQ constraint is NULL,
    //    and Capabilities works when joined on its optional hidden filter argument.
    {
    ECSqlStatement badDistWithNullModel;
    ASSERT_EQ(ECSqlStatus::Success, badDistWithNullModel.Prepare(*m_db,
        "SELECT c.ElementId FROM GeomVLib.Candidates3d(iModel_bbox(0, 0, 0, 2, 2, 2), -1.0) c WHERE c.ModelId = ?"));
    badDistWithNullModel.BindNull(1);
    expectStepError(badDistWithNullModel.Step());

    DRange3d nanBox = DRange3d::From(0, 0, 0, 2, 2, 2);
    nanBox.high.z = std::numeric_limits<double>::quiet_NaN();
    ECSqlStatement badNanQuery;
    ASSERT_EQ(ECSqlStatus::Success, badNanQuery.Prepare(*m_db,
        "SELECT c.ElementId FROM GeomVLib.Candidates3d(?, 0.0) c"));
    badNanQuery.BindBlob(1, &nanBox, sizeof(nanBox), IECSqlBinder::MakeCopy::Yes);
    expectStepError(badNanQuery.Step());

    ECSqlStatement capJoin;
    ASSERT_EQ(ECSqlStatus::Success, capJoin.Prepare(*m_db,
        "SELECT COUNT(*) FROM (SELECT 'tvf' AS k FROM BisCore.Subject LIMIT 1) p, GeomVLib.Capabilities(p.k) c"));
    ASSERT_EQ(BE_SQLITE_ROW, capJoin.Step());
    EXPECT_EQ(9, capJoin.GetValueInt(0));
    }

    // 3. Strict WKT number grammar, strict FrameId parsing, and hostile WKB/IMGQ blob rejection.
    {
    Utf8CP const badQueries[] = {
        "SELECT ST_GeomFromText('POINT(0x1p4 2)') FROM BisCore.Subject LIMIT 1",
        "SELECT ST_GeomFromText('POINT(nan 2)') FROM BisCore.Subject LIMIT 1",
        "SELECT ST_GeomFromText('POINT(1-2 3)') FROM BisCore.Subject LIMIT 1",
        "SELECT ST_GeomFromText('POINT(1 2)', 'model2d:010') FROM BisCore.Subject LIMIT 1",
        "SELECT ST_GeomFromText('POINT(1 2)', 'model2d:+5') FROM BisCore.Subject LIMIT 1",
        "SELECT ST_GeomFromText('POINT(1 2)', 'model2d:999999999999999999999999') FROM BisCore.Subject LIMIT 1"
    };
    for (Utf8CP sql : badQueries)
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db, sql));
        expectStepError(stmt.Step());
        }

    // Truncated WKB MultiPoint with forged huge count (0x7FFFFFFF) must fail without huge allocation.
    Byte const forgedWkb[9] = { 0x01, 0x04, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0x7F };
    ECSqlStatement badWkb;
    ASSERT_EQ(ECSqlStatus::Success, badWkb.Prepare(*m_db, "SELECT ST_GeomFromWKB(?) FROM BisCore.Subject LIMIT 1"));
    badWkb.BindBlob(1, forgedWkb, sizeof(forgedWkb), IECSqlBinder::MakeCopy::Yes);
    expectStepError(badWkb.Step());

    // Valid IMGQ blob corrupted with a trailing byte and forged huge entry count must both fail cleanly.
    bvector<Byte> validImgq;
    {
    ECSqlStatement getValid;
    ASSERT_EQ(ECSqlStatus::Success, getValid.Prepare(*m_db, "SELECT ST_GeomFromText('POINT(1 2)') FROM BisCore.Subject LIMIT 1"));
    ASSERT_EQ(BE_SQLITE_ROW, getValid.Step());
    int blobLen = 0;
    void const* blobPtr = getValid.GetValueBlob(0, &blobLen);
    ASSERT_TRUE(blobPtr != nullptr && blobLen > 92);
    validImgq.assign(static_cast<Byte const*>(blobPtr), static_cast<Byte const*>(blobPtr) + blobLen);
    }

    bvector<Byte> trailingImgq = validImgq;
    trailingImgq.push_back(0x00);
    ECSqlStatement trailingStmt;
    ASSERT_EQ(ECSqlStatus::Success, trailingStmt.Prepare(*m_db, "SELECT ST_AsText(?) FROM BisCore.Subject LIMIT 1"));
    trailingStmt.BindBlob(1, trailingImgq.data(), static_cast<int>(trailingImgq.size()), IECSqlBinder::MakeCopy::Yes);
    expectStepError(trailingStmt.Step());

    bvector<Byte> forgedImgq(validImgq.begin(), validImgq.begin() + 92);
    // Offset 84 = nParts (0), offset 88 = nEntries (0x7FFFFFFF, truncated).
    forgedImgq[84] = 0x00; forgedImgq[85] = 0x00; forgedImgq[86] = 0x00; forgedImgq[87] = 0x00;
    forgedImgq[88] = 0xFF; forgedImgq[89] = 0xFF; forgedImgq[90] = 0xFF; forgedImgq[91] = 0x7F;
    ECSqlStatement forgedStmt;
    ASSERT_EQ(ECSqlStatus::Success, forgedStmt.Prepare(*m_db, "SELECT ST_AsText(?) FROM BisCore.Subject LIMIT 1"));
    forgedStmt.BindBlob(1, forgedImgq.data(), static_cast<int>(forgedImgq.size()), IECSqlBinder::MakeCopy::Yes);
    expectStepError(forgedStmt.Step());
    }
    }

//---------------------------------------------------------------------------------------
// Regression coverage for footprint edge cases, singular part scale solid validation,
// GeometryEntries 2D part flattening and explicit GeometryClass::Primary preservation,
// strict ParityRegion/PointString OGC classification, and Nearest3d upfront validation.
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, MediumReviewRegressions)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);
    PhysicalModelPtr model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());

    // 1. iModel_footprint rejects open CurveVector and returns POLYGON EMPTY for a vertical polygon.
    DgnElementId openLineId = InsertLineElement(*model, GetDefaultCategoryId(), DPoint3d::From(0, 0, 0), DPoint3d::From(5, 0, 0));
    ASSERT_TRUE(openLineId.IsValid());

    // 2. Closed solid and closed polyface GeometryParts placed with sub-tolerance degenerate scale (det = 1e-15 <= 1e-12).
    DgnElementId singularSolidElemId;
    DgnElementId singularMeshElemId;
    {
    Transform singularScale = Transform::FromRowValues(1e-5, 0, 0, 0, 0, 1e-5, 0, 0, 0, 0, 1e-5, 0);

    GeometryBuilderPtr solidPartBuilder = GeometryBuilder::CreateGeometryPart(*m_db, true);
    ISolidPrimitivePtr unitBox = ISolidPrimitive::CreateDgnBox(DgnBoxDetail::InitFromCenterAndSize(DPoint3d::From(0.5, 0.5, 0.5), DPoint3d::From(1, 1, 1), true));
    ASSERT_TRUE(unitBox.IsValid() && solidPartBuilder->Append(*unitBox));
    DgnGeometryPartPtr solidPart = DgnGeometryPart::Create(m_db->GetDictionaryModel(), "SingularSolidPart");
    ASSERT_EQ(SUCCESS, solidPartBuilder->Finish(*solidPart));
    ASSERT_TRUE(m_db->Elements().Insert<DgnGeometryPart>(*solidPart).IsValid());

    auto solidHost = GenericPhysicalObject::Create(*model, GetDefaultCategoryId());
    GeometryBuilderPtr solidHostGb = GeometryBuilder::Create(*model, GetDefaultCategoryId(), DPoint3d::FromZero());
    ASSERT_TRUE(solidHostGb->Append(solidPart->GetId(), singularScale));
    ASSERT_EQ(SUCCESS, solidHostGb->Finish(*solidHost->ToGeometrySourceP()));
    auto insertedSolidHost = m_db->Elements().Insert(*solidHost);
    ASSERT_TRUE(insertedSolidHost.IsValid());
    singularSolidElemId = insertedSolidHost->GetElementId();

    IFacetOptionsPtr opts = IFacetOptions::Create();
    IPolyfaceConstructionPtr meshCtor = IPolyfaceConstruction::Create(*opts);
    ASSERT_TRUE(meshCtor.IsValid() && meshCtor->AddSolidPrimitive(*unitBox));
    PolyfaceHeaderPtr closedMesh = meshCtor->GetClientMeshPtr();
    ASSERT_TRUE(closedMesh.IsValid());

    GeometryBuilderPtr meshPartBuilder = GeometryBuilder::CreateGeometryPart(*m_db, true);
    ASSERT_TRUE(meshPartBuilder->Append(*closedMesh));
    DgnGeometryPartPtr meshPart = DgnGeometryPart::Create(m_db->GetDictionaryModel(), "SingularMeshPart");
    ASSERT_EQ(SUCCESS, meshPartBuilder->Finish(*meshPart));
    ASSERT_TRUE(m_db->Elements().Insert<DgnGeometryPart>(*meshPart).IsValid());

    auto meshHost = GenericPhysicalObject::Create(*model, GetDefaultCategoryId());
    GeometryBuilderPtr meshHostGb = GeometryBuilder::Create(*model, GetDefaultCategoryId(), DPoint3d::FromZero());
    ASSERT_TRUE(meshHostGb->Append(meshPart->GetId(), singularScale));
    ASSERT_EQ(SUCCESS, meshHostGb->Finish(*meshHost->ToGeometrySourceP()));
    auto insertedMeshHost = m_db->Elements().Insert(*meshHost);
    ASSERT_TRUE(insertedMeshHost.IsValid());
    singularMeshElemId = insertedMeshHost->GetElementId();
    }

    // 3. GeometryEntries preserves explicit Primary (0) in a part placed under Construction (1),
    //    and flattens 3D part entries to Z = 0 when queried from a 2D DrawingModel element.
    DgnElementId classOverrideHostId;
    {
    GeometryBuilderPtr partGb = GeometryBuilder::CreateGeometryPart(*m_db, true);
    ASSERT_TRUE(partGb->Append(*CurveVector::CreateRectangle(0, 0, 1, 1, 7.0, CurveVector::BOUNDARY_TYPE_Outer))); // inherits instance class
    Render::GeometryParams dimParams;
    dimParams.SetGeometryClass(Render::DgnGeometryClass::Dimension);
    ASSERT_TRUE(partGb->Append(dimParams));
    ASSERT_TRUE(partGb->Append(*CurveVector::CreateRectangle(2, 0, 3, 1, 7.0, CurveVector::BOUNDARY_TYPE_Outer))); // explicit Dimension (2)
    Render::GeometryParams primParams;
    primParams.SetGeometryClass(Render::DgnGeometryClass::Primary);
    ASSERT_TRUE(partGb->Append(primParams));
    ASSERT_TRUE(partGb->Append(*CurveVector::CreateRectangle(4, 0, 5, 1, 7.0, CurveVector::BOUNDARY_TYPE_Outer))); // explicit Primary (0)
    DgnGeometryPartPtr classPart = DgnGeometryPart::Create(m_db->GetDictionaryModel(), "GeomClassPart");
    ASSERT_EQ(SUCCESS, partGb->Finish(*classPart));
    ASSERT_TRUE(m_db->Elements().Insert<DgnGeometryPart>(*classPart).IsValid());

    auto host = GenericPhysicalObject::Create(*model, GetDefaultCategoryId());
    GeometryBuilderPtr hostGb = GeometryBuilder::Create(*model, GetDefaultCategoryId(), DPoint3d::FromZero());
    Render::GeometryParams hostParams(GetDefaultCategoryId());
    hostParams.SetGeometryClass(Render::DgnGeometryClass::Construction);
    ASSERT_TRUE(hostGb->Append(hostParams));
    ASSERT_TRUE(hostGb->Append(classPart->GetId(), DPoint3d::FromZero()));
    ASSERT_EQ(SUCCESS, hostGb->Finish(*host->ToGeometrySourceP()));
    auto insertedHost = m_db->Elements().Insert(*host);
    ASSERT_TRUE(insertedHost.IsValid());
    classOverrideHostId = insertedHost->GetElementId();
    }

    DgnCategoryId drawCat = DgnDbTestUtils::InsertDrawingCategory(*m_db, "MedRegDrawCat");
    DocumentListModelPtr docList = DgnDbTestUtils::InsertDocumentListModel(*m_db, "MedRegDrawList");
    DrawingPtr drawing = DgnDbTestUtils::InsertDrawing(*docList, "MedRegDrawing");
    DrawingModelPtr drawingModel = DgnDbTestUtils::InsertDrawingModel(*drawing);
    ASSERT_TRUE(drawingModel.IsValid());

    DgnElementId drawingPartHostId;
    {
    GeometryBuilderPtr part3dGb = GeometryBuilder::CreateGeometryPart(*m_db, true);
    ASSERT_TRUE(part3dGb->Append(*CurveVector::CreateRectangle(0, 0, 2, 2, 7.0, CurveVector::BOUNDARY_TYPE_Outer)));
    DgnGeometryPartPtr part3d = DgnGeometryPart::Create(m_db->GetDictionaryModel(), "ElevatedRectPart");
    ASSERT_EQ(SUCCESS, part3dGb->Finish(*part3d));
    ASSERT_TRUE(m_db->Elements().Insert<DgnGeometryPart>(*part3d).IsValid());

    auto drawElem = DrawingGraphic::Create(*drawingModel, drawCat);
    ASSERT_TRUE(drawElem.IsValid());
    GeometryBuilderPtr drawGb = GeometryBuilder::Create(*drawingModel, drawCat, DPoint2d::From(4, 8), AngleInDegrees::FromDegrees(90));
    ASSERT_TRUE(drawGb->Append(part3d->GetId(), DPoint2d::FromZero()));
    ASSERT_EQ(SUCCESS, drawGb->Finish(*drawElem->ToGeometrySourceP()));
    auto insertedDraw = m_db->Elements().Insert(*drawElem);
    ASSERT_TRUE(insertedDraw.IsValid());
    drawingPartHostId = insertedDraw->GetElementId();
    }

    // 4. Multi-outer ParityRegion and PointString CurveVector are rejected by strict OGC ops.
    DgnElementId multiOuterParityId;
    DgnElementId pointStringElemId;
    {
    CurveVectorPtr parity = CurveVector::Create(CurveVector::BOUNDARY_TYPE_ParityRegion);
    parity->Add(CurveVector::CreateRectangle(0, 0, 2, 2, 0, CurveVector::BOUNDARY_TYPE_Outer));
    parity->Add(CurveVector::CreateRectangle(4, 0, 6, 2, 0, CurveVector::BOUNDARY_TYPE_Outer));
    auto parityElem = GenericPhysicalObject::Create(*model, GetDefaultCategoryId());
    GeometryBuilderPtr parityGb = GeometryBuilder::Create(*model, GetDefaultCategoryId(), DPoint3d::FromZero());
    ASSERT_TRUE(parityGb->Append(*parity));
    ASSERT_EQ(SUCCESS, parityGb->Finish(*parityElem->ToGeometrySourceP()));
    auto insertedParity = m_db->Elements().Insert(*parityElem);
    ASSERT_TRUE(insertedParity.IsValid());
    multiOuterParityId = insertedParity->GetElementId();

    bvector<DPoint3d> pts = { DPoint3d::From(0, 0, 0), DPoint3d::From(1, 0, 0), DPoint3d::From(2, 1, 0) };
    CurveVectorPtr ptCv = CurveVector::Create(CurveVector::BOUNDARY_TYPE_Open);
    ptCv->Add(ICurvePrimitive::CreatePointString(pts));
    ptCv->Add(ICurvePrimitive::CreateLine(DSegment3d::From(3, 0, 0, 4, 0, 0)));
    auto ptElem = GenericPhysicalObject::Create(*model, GetDefaultCategoryId());
    GeometryBuilderPtr ptGb = GeometryBuilder::Create(*model, GetDefaultCategoryId(), DPoint3d::FromZero());
    ASSERT_TRUE(ptGb->Append(*ptCv));
    ASSERT_EQ(SUCCESS, ptGb->Finish(*ptElem->ToGeometrySourceP()));
    auto insertedPt = m_db->Elements().Insert(*ptElem);
    ASSERT_TRUE(insertedPt.IsValid());
    pointStringElemId = insertedPt->GetElementId();
    }

    // Empty physical model for Nearest3d upfront validation test.
    DgnModelId emptyModelId;
    {
    PhysicalPartitionCPtr emptyPart = PhysicalPartition::CreateAndInsert(*m_db->Elements().GetRootSubject(), "EmptyNearestModel");
    ASSERT_TRUE(emptyPart.IsValid());
    PhysicalModelPtr emptyModel = PhysicalModel::CreateAndInsert(*emptyPart);
    ASSERT_TRUE(emptyModel.IsValid());
    emptyModelId = emptyModel->GetModelId();
    }

    DgnElementId solidBoxId = InsertSolidBox(*model, GetDefaultCategoryId(), DPoint3d::From(1, 1, 1), DPoint3d::From(2, 2, 2));
    ASSERT_TRUE(solidBoxId.IsValid());
    m_db->SaveChanges();

    // Verify 1: footprint rejections & vertical polygon -> POLYGON EMPTY.
    {
    ECSqlStatement openFootprint;
    ASSERT_EQ(ECSqlStatus::Success, openFootprint.Prepare(*m_db, "SELECT iModel_footprint(g.Geometry, 0.05) FROM GeomVLib.ElementGeometry(?) g"));
    openFootprint.BindId(1, openLineId);
    EXPECT_EQ(BE_SQLITE_ERROR, openFootprint.Step());

    ECSqlStatement verticalFootprint;
    ASSERT_EQ(ECSqlStatus::Success, verticalFootprint.Prepare(*m_db,
        "SELECT ST_AsText(iModel_footprint(ST_GeomFromText('POLYGON Z ((0 0 0, 2 0 0, 2 0 3, 0 0 3, 0 0 0))'))), "
        "       ST_IsEmpty(iModel_footprint(ST_GeomFromText('POLYGON Z ((0 0 0, 2 0 0, 2 0 3, 0 0 3, 0 0 0))'))) "
        "FROM BisCore.Subject LIMIT 1"));
    ASSERT_EQ(BE_SQLITE_ROW, verticalFootprint.Step());
    EXPECT_STREQ("POLYGON EMPTY", verticalFootprint.GetValueText(0));
    EXPECT_EQ(1, verticalFootprint.GetValueInt(1));
    }

    // Verify 2: singular-scale solid and polyface parts are not valid solids and reject iModel_volume.
    {
    ECSqlStatement isSolidStmt;
    ASSERT_EQ(ECSqlStatus::Success, isSolidStmt.Prepare(*m_db,
        "SELECT iModel_is_solid(a.Geometry), iModel_is_solid(b.Geometry) "
        "FROM GeomVLib.ElementGeometry(?) a, GeomVLib.ElementGeometry(?) b"));
    isSolidStmt.BindId(1, singularSolidElemId);
    isSolidStmt.BindId(2, singularMeshElemId);
    ASSERT_EQ(BE_SQLITE_ROW, isSolidStmt.Step());
    EXPECT_EQ(0, isSolidStmt.GetValueInt(0));
    EXPECT_EQ(0, isSolidStmt.GetValueInt(1));

    ECSqlStatement badSolidVol;
    ASSERT_EQ(ECSqlStatus::Success, badSolidVol.Prepare(*m_db, "SELECT iModel_volume(g.Geometry) FROM GeomVLib.ElementGeometry(?) g"));
    badSolidVol.BindId(1, singularSolidElemId);
    EXPECT_EQ(BE_SQLITE_ERROR, badSolidVol.Step());

    ECSqlStatement badMeshVol;
    ASSERT_EQ(ECSqlStatus::Success, badMeshVol.Prepare(*m_db, "SELECT iModel_volume(g.Geometry) FROM GeomVLib.ElementGeometry(?) g"));
    badMeshVol.BindId(1, singularMeshElemId);
    EXPECT_EQ(BE_SQLITE_ERROR, badMeshVol.Step());
    }

    // Verify 3: GeometryEntries class inheritance + explicit Primary (0), and 2D part Z=0 flattening.
    {
    ECSqlStatement classStmt;
    ASSERT_EQ(ECSqlStatus::Success, classStmt.Prepare(*m_db,
        "SELECT p.GeometryClass FROM GeomVLib.GeometryEntries(?) p ORDER BY p.EntryPath"));
    classStmt.BindId(1, classOverrideHostId);
    bvector<int> classes;
    while (BE_SQLITE_ROW == classStmt.Step())
        classes.push_back(classStmt.GetValueInt(0));
    ASSERT_EQ(3U, classes.size());
    EXPECT_EQ(static_cast<int>(Render::DgnGeometryClass::Construction), classes[0]);
    EXPECT_EQ(static_cast<int>(Render::DgnGeometryClass::Dimension), classes[1]);
    EXPECT_EQ(static_cast<int>(Render::DgnGeometryClass::Primary), classes[2]);

    ECSqlStatement drawStmt;
    ASSERT_EQ(ECSqlStatus::Success, drawStmt.Prepare(*m_db,
        "SELECT p.IGeometry FROM GeomVLib.GeometryEntries(?) p"));
    drawStmt.BindId(1, drawingPartHostId);
    ASSERT_EQ(BE_SQLITE_ROW, drawStmt.Step());
    int fbBytes = 0;
    void const* fbPtr = drawStmt.GetValueBlob(0, &fbBytes);
    ASSERT_TRUE(fbPtr != nullptr && fbBytes > 0);
    bvector<Byte> fbBuf(static_cast<Byte const*>(fbPtr), static_cast<Byte const*>(fbPtr) + fbBytes);
    IGeometryPtr flatGeom = BentleyGeometryFlatBuffer::BytesToGeometry(fbBuf);
    ASSERT_TRUE(flatGeom.IsValid());
    DRange3d flatRange;
    ASSERT_TRUE(flatGeom->TryGetRange(flatRange));
    EXPECT_NEAR(2.0, flatRange.low.x, 1e-9);
    EXPECT_NEAR(4.0, flatRange.high.x, 1e-9);
    EXPECT_NEAR(8.0, flatRange.low.y, 1e-9);
    EXPECT_NEAR(10.0, flatRange.high.y, 1e-9);
    EXPECT_NEAR(0.0, flatRange.low.z, 1e-9);
    EXPECT_NEAR(0.0, flatRange.high.z, 1e-9);
    }

    // Verify 4: multi-outer ParityRegion and PointString rejected by strict OGC ops; footprint still handles multi-outer ParityRegion.
    {
    ECSqlStatement parityWkt;
    ASSERT_EQ(ECSqlStatus::Success, parityWkt.Prepare(*m_db, "SELECT ST_AsText(g.Geometry) FROM GeomVLib.ElementGeometry(?) g"));
    parityWkt.BindId(1, multiOuterParityId);
    EXPECT_EQ(BE_SQLITE_ERROR, parityWkt.Step());

    ECSqlStatement parityArea;
    ASSERT_EQ(ECSqlStatus::Success, parityArea.Prepare(*m_db, "SELECT ST_Area(g.Geometry) FROM GeomVLib.ElementGeometry(?) g"));
    parityArea.BindId(1, multiOuterParityId);
    EXPECT_EQ(BE_SQLITE_ERROR, parityArea.Step());

    ECSqlStatement parityFootprint;
    ASSERT_EQ(ECSqlStatus::Success, parityFootprint.Prepare(*m_db,
        "SELECT ST_Area(iModel_footprint(g.Geometry)), iModel_surface_area(g.Geometry) FROM GeomVLib.ElementGeometry(?) g"));
    parityFootprint.BindId(1, multiOuterParityId);
    ASSERT_EQ(BE_SQLITE_ROW, parityFootprint.Step());
    EXPECT_NEAR(8.0, parityFootprint.GetValueDouble(0), 1e-9);
    EXPECT_NEAR(8.0, parityFootprint.GetValueDouble(1), 1e-9);

    ECSqlStatement ptWkt;
    ASSERT_EQ(ECSqlStatus::Success, ptWkt.Prepare(*m_db, "SELECT ST_AsText(g.Geometry) FROM GeomVLib.ElementGeometry(?) g"));
    ptWkt.BindId(1, pointStringElemId);
    EXPECT_EQ(BE_SQLITE_ERROR, ptWkt.Step());

    ECSqlStatement ptLen;
    ASSERT_EQ(ECSqlStatus::Success, ptLen.Prepare(*m_db, "SELECT ST_Length(g.Geometry) FROM GeomVLib.ElementGeometry(?) g"));
    ptLen.BindId(1, pointStringElemId);
    EXPECT_EQ(BE_SQLITE_ERROR, ptLen.Step());
    }

    // Verify 5: Nearest3d rejects non-OGC and 2D query geometries upfront even with k = 0 or empty model.
    {
    ECSqlStatement solidK0;
    ASSERT_EQ(ECSqlStatus::Success, solidK0.Prepare(*m_db,
        "SELECT n.ElementId FROM GeomVLib.ElementGeometry(?) t, GeomVLib.Nearest3d(t.Geometry, 0) n"));
    solidK0.BindId(1, solidBoxId);
    EXPECT_EQ(BE_SQLITE_ERROR, solidK0.Step());

    ECSqlStatement solidEmptyModel;
    ASSERT_EQ(ECSqlStatus::Success, solidEmptyModel.Prepare(*m_db,
        "SELECT n.ElementId FROM GeomVLib.ElementGeometry(?) t, GeomVLib.Nearest3d(t.Geometry, 5, NULL, ?) n"));
    solidEmptyModel.BindId(1, solidBoxId);
    solidEmptyModel.BindId(2, emptyModelId);
    EXPECT_EQ(BE_SQLITE_ERROR, solidEmptyModel.Step());

    ECSqlStatement drawK0;
    ASSERT_EQ(ECSqlStatus::Success, drawK0.Prepare(*m_db,
        "SELECT n.ElementId FROM GeomVLib.ElementGeometry(?) t, GeomVLib.Nearest3d(t.Geometry, 0) n"));
    drawK0.BindId(1, drawingPartHostId);
    EXPECT_EQ(BE_SQLITE_ERROR, drawK0.Step());
    }
    }

//---------------------------------------------------------------------------------------
// Regression coverage for real-world analytics fixes:
// 1. Empty GeometryStream IS NULL filtering & model-scoped non-indexed scan
// 2. GeomVLib.Nearest3d explicit 5th chordTolerance arg for mixed 3D geometry
// 3. Single-pass footprint union with XY centering (large mesh + State Plane)
// 4. Local-origin faceting for State Plane hollow parity-region extrusions
// 6. Filter/introspection predicates: iModel_is_ogc, iModel_entry_count, iModel_can_footprint
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, RealWorldAnalyticsFixes)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);
    PhysicalModelPtr model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());

    PhysicalModelPtr isolatedModel = DgnDbTestUtils::InsertPhysicalModel(*m_db, "AnalyticsIsolatedModel");
    ASSERT_TRUE(isolatedModel.IsValid());

    // Empty geometric element (NULL GeometryStream, not in SpatialIndex) should never appear in candidates.
    DgnElementId emptyGeomElemId;
    {
    auto emptyElem = GenericPhysicalObject::Create(*isolatedModel, GetDefaultCategoryId());
    ASSERT_TRUE(emptyElem.IsValid());
    auto inserted = m_db->Elements().Insert(*emptyElem);
    ASSERT_TRUE(inserted.IsValid());
    emptyGeomElemId = inserted->GetElementId();
    }

    // State Plane coordinates (~1e6) hollow parity-region extrusion (CW inner hole listed first),
    // adjacent box, partial hole-overlapping union, and mesh with a near-vertical hairline sheet.
    double const spX = 1.25e6;
    double const spY = 4.75e6;
    DgnElementId spHollowExtrusionId;
    DgnElementId spAdjacentBoxId;
    DgnElementId spPartialOverlapId;
    DgnElementId spHairlineSheetMeshId;
    {
    CurveVectorPtr parity = CurveVector::Create(CurveVector::BOUNDARY_TYPE_ParityRegion);
    bvector<DPoint3d> cwHole = {
        DPoint3d::From(spX + 3.0, spY + 3.0, 0.0),
        DPoint3d::From(spX + 3.0, spY + 7.0, 0.0),
        DPoint3d::From(spX + 7.0, spY + 7.0, 0.0),
        DPoint3d::From(spX + 7.0, spY + 3.0, 0.0),
        DPoint3d::From(spX + 3.0, spY + 3.0, 0.0),
    };
    parity->Add(CurveVector::CreateLinear(cwHole, CurveVector::BOUNDARY_TYPE_Inner));
    parity->Add(CurveVector::CreateRectangle(spX, spY, spX + 10.0, spY + 10.0, 0.0, CurveVector::BOUNDARY_TYPE_Outer));
    ISolidPrimitivePtr extrusion = ISolidPrimitive::CreateDgnExtrusion(DgnExtrusionDetail(parity, DVec3d::From(0, 0, 5.0), true));
    ASSERT_TRUE(extrusion.IsValid());

    auto elem = GenericPhysicalObject::Create(*isolatedModel, GetDefaultCategoryId());
    GeometryBuilderPtr gb = GeometryBuilder::Create(*isolatedModel, GetDefaultCategoryId(), DPoint3d::FromZero());
    ASSERT_TRUE(gb->Append(*extrusion));
    ASSERT_EQ(SUCCESS, gb->Finish(*elem->ToGeometrySourceP()));
    auto inserted = m_db->Elements().Insert(*elem);
    ASSERT_TRUE(inserted.IsValid());
    spHollowExtrusionId = inserted->GetElementId();

    spAdjacentBoxId = InsertSolidBox(*isolatedModel, GetDefaultCategoryId(), DPoint3d::From(spX + 13.0, spY + 5.0, 2.5), DPoint3d::From(2.0, 2.0, 5.0), true);
    ASSERT_TRUE(spAdjacentBoxId.IsValid());

    // Multi-entry element: hollow [0..10]^2 minus [3..7]^2 (area 84) + slab [5..12] x [0..10]
    // covering half the hole [5..7]x[3..7] (area 8) + extension [10..12]x[0..10] (area 20) -> 112.
    ISolidPrimitivePtr overlapSlab = ISolidPrimitive::CreateDgnBox(
        DgnBoxDetail::InitFromCenterAndSize(DPoint3d::From(spX + 8.5, spY + 5.0, 2.5), DPoint3d::From(7.0, 10.0, 3.0), true));
    auto overlapElem = GenericPhysicalObject::Create(*isolatedModel, GetDefaultCategoryId());
    GeometryBuilderPtr ogb = GeometryBuilder::Create(*isolatedModel, GetDefaultCategoryId(), DPoint3d::FromZero());
    ASSERT_TRUE(ogb->Append(*extrusion));
    ASSERT_TRUE(ogb->Append(*overlapSlab));
    ASSERT_EQ(SUCCESS, ogb->Finish(*overlapElem->ToGeometrySourceP()));
    auto overlapInserted = m_db->Elements().Insert(*overlapElem);
    ASSERT_TRUE(overlapInserted.IsValid());
    spPartialOverlapId = overlapInserted->GetElementId();

    // Disconnected open mesh combining a near-vertical hairline sheet (y-width 1e-10) + horizontal 2x2 quad.
    PolyfaceHeaderPtr sliverMesh = PolyfaceHeader::CreateVariableSizeIndexed();
    sliverMesh->Point().push_back(DPoint3d::From(spX, spY, 0.0));
    sliverMesh->Point().push_back(DPoint3d::From(spX + 1.0, spY + 1.0e-10, 0.0));
    sliverMesh->Point().push_back(DPoint3d::From(spX + 1.0, spY + 1.0e-10, 1.0));
    sliverMesh->Point().push_back(DPoint3d::From(spX, spY, 1.0));
    sliverMesh->Point().push_back(DPoint3d::From(spX + 5.0, spY + 5.0, 2.0));
    sliverMesh->Point().push_back(DPoint3d::From(spX + 7.0, spY + 5.0, 2.0));
    sliverMesh->Point().push_back(DPoint3d::From(spX + 7.0, spY + 7.0, 2.0));
    sliverMesh->Point().push_back(DPoint3d::From(spX + 5.0, spY + 7.0, 2.0));
    int const idx[] = {1, 2, 3, 0, 1, 3, 4, 0, 5, 6, 7, 0, 5, 7, 8, 0};
    for (int v : idx)
        sliverMesh->PointIndex().push_back(v);
    auto sliverElem = GenericPhysicalObject::Create(*isolatedModel, GetDefaultCategoryId());
    GeometryBuilderPtr sgb = GeometryBuilder::Create(*isolatedModel, GetDefaultCategoryId(), DPoint3d::FromZero());
    ASSERT_TRUE(sgb->Append(*sliverMesh));
    ASSERT_EQ(SUCCESS, sgb->Finish(*sliverElem->ToGeometrySourceP()));
    auto sliverInserted = m_db->Elements().Insert(*sliverElem);
    ASSERT_TRUE(sliverInserted.IsValid());
    spHairlineSheetMeshId = sliverInserted->GetElementId();
    }

    // Large grid mesh (~400 triangles) for footprint union performance & hole preservation.
    DgnElementId largeGridMeshId;
    {
    PolyfaceHeaderPtr mesh = PolyfaceHeader::CreateVariableSizeIndexed();
    int const n = 14;
    for (int iy = 0; iy <= n; ++iy)
        for (int ix = 0; ix <= n; ++ix)
            mesh->Point().push_back(DPoint3d::From(spX + 100.0 + ix, spY + 100.0 + iy, 1.0));
    for (int iy = 0; iy < n; ++iy)
        {
        for (int ix = 0; ix < n; ++ix)
            {
            // Leave a 4x4 hole in the center [5..9) x [5..9).
            if (ix >= 5 && ix < 9 && iy >= 5 && iy < 9)
                continue;
            int const v00 = iy * (n + 1) + ix + 1;
            int const v10 = v00 + 1;
            int const v01 = (iy + 1) * (n + 1) + ix + 1;
            int const v11 = v01 + 1;
            mesh->PointIndex().push_back(v00);
            mesh->PointIndex().push_back(v10);
            mesh->PointIndex().push_back(v11);
            mesh->PointIndex().push_back(0);
            mesh->PointIndex().push_back(v00);
            mesh->PointIndex().push_back(v11);
            mesh->PointIndex().push_back(v01);
            mesh->PointIndex().push_back(0);
            }
        }
    auto elem = GenericPhysicalObject::Create(*isolatedModel, GetDefaultCategoryId());
    GeometryBuilderPtr gb = GeometryBuilder::Create(*isolatedModel, GetDefaultCategoryId(), DPoint3d::FromZero());
    ASSERT_TRUE(gb->Append(*mesh));
    ASSERT_EQ(SUCCESS, gb->Finish(*elem->ToGeometrySourceP()));
    auto inserted = m_db->Elements().Insert(*elem);
    ASSERT_TRUE(inserted.IsValid());
    largeGridMeshId = inserted->GetElementId();
    }

    // Mixed-geometry neighborhood in a separate model for 5-arg Nearest3d & predicate tests.
    PhysicalModelPtr mixedModel = DgnDbTestUtils::InsertPhysicalModel(*m_db, "MixedNearestModel");
    ASSERT_TRUE(mixedModel.IsValid());
    DgnElementId seedBoxId = InsertSolidBox(*mixedModel, GetDefaultCategoryId(), DPoint3d::From(0, 0, 0), DPoint3d::From(2, 2, 2), true);
    DgnElementId nearCylId;
    {
    ISolidPrimitivePtr cyl = ISolidPrimitive::CreateDgnCone(DgnConeDetail(DPoint3d::From(4, 0, -1), DPoint3d::From(4, 0, 1), 1.0, 1.0, true));
    auto elem = GenericPhysicalObject::Create(*mixedModel, GetDefaultCategoryId());
    GeometryBuilderPtr gb = GeometryBuilder::Create(*mixedModel, GetDefaultCategoryId(), DPoint3d::FromZero());
    ASSERT_TRUE(gb->Append(*cyl));
    ASSERT_EQ(SUCCESS, gb->Finish(*elem->ToGeometrySourceP()));
    auto inserted = m_db->Elements().Insert(*elem);
    ASSERT_TRUE(inserted.IsValid());
    nearCylId = inserted->GetElementId();
    }
    DgnElementId farLineId = InsertLineElement(*mixedModel, GetDefaultCategoryId(), DPoint3d::From(7, 0, 0), DPoint3d::From(9, 0, 0));
    DgnElementId textOnlyId;
    {
    auto elem = GenericPhysicalObject::Create(*mixedModel, GetDefaultCategoryId());
    GeometryBuilderPtr gb = GeometryBuilder::Create(*mixedModel, GetDefaultCategoryId(), DPoint3d::FromZero());
    TextStringStylePtr tsStyle = TextStringStyle::Create();
    tsStyle->SetFont(FontId((uint64_t)1));
    tsStyle->SetSize(DPoint2d::From(1.0, 1.0));
    TextStringPtr ts = TextString::Create(*m_db);
    ts->SetText("Annotation");
    ts->SetStyle(*tsStyle);
    ts->SetOrigin(DPoint3d::From(1.5, 0, 0));
    ASSERT_TRUE(gb->Append(*ts));
    ASSERT_EQ(SUCCESS, gb->Finish(*elem->ToGeometrySourceP()));
    auto inserted = m_db->Elements().Insert(*elem);
    ASSERT_TRUE(inserted.IsValid());
    textOnlyId = inserted->GetElementId();
    }
    DgnElementId multiEntryId;
    {
    auto elem = GenericPhysicalObject::Create(*mixedModel, GetDefaultCategoryId());
    GeometryBuilderPtr gb = GeometryBuilder::Create(*mixedModel, GetDefaultCategoryId(), DPoint3d::FromZero());
    ASSERT_TRUE(gb->Append(*ISolidPrimitive::CreateDgnBox(DgnBoxDetail::InitFromCenterAndSize(DPoint3d::From(50, 0, 0), DPoint3d::From(1, 1, 1), true))));
    ASSERT_TRUE(gb->Append(*ISolidPrimitive::CreateDgnBox(DgnBoxDetail::InitFromCenterAndSize(DPoint3d::From(55, 0, 0), DPoint3d::From(1, 1, 1), true))));
    ASSERT_EQ(SUCCESS, gb->Finish(*elem->ToGeometrySourceP()));
    auto inserted = m_db->Elements().Insert(*elem);
    ASSERT_TRUE(inserted.IsValid());
    multiEntryId = inserted->GetElementId();
    }
    m_db->SaveChanges();

    // 1. Empty GeometryStream element is excluded from Candidates3d even when model-filtered.
    {
    ECSqlStatement candStmt;
    ASSERT_EQ(ECSqlStatus::Success, candStmt.Prepare(*m_db,
        "SELECT c.ElementId FROM GeomVLib.Candidates3d(iModel_bbox(?, ?, -10, ?, ?, 10), 1000.0) c WHERE c.ModelId = ?"));
    candStmt.BindDouble(1, spX - 10.0);
    candStmt.BindDouble(2, spY - 10.0);
    candStmt.BindDouble(3, spX + 20.0);
    candStmt.BindDouble(4, spY + 20.0);
    candStmt.BindId(5, isolatedModel->GetModelId());
    bool foundEmpty = false;
    bool foundHollow = false;
    while (BE_SQLITE_ROW == candStmt.Step())
        {
        DgnElementId id = candStmt.GetValueId<DgnElementId>(0);
        if (id == emptyGeomElemId) foundEmpty = true;
        if (id == spHollowExtrusionId) foundHollow = true;
        }
    EXPECT_FALSE(foundEmpty);
    EXPECT_TRUE(foundHollow);
    }

    // 3. State Plane hollow parity-region extrusion (CW hole first) tessellation stays closed solid
    //    with exact volume, solid distance, partial-hole-overlap footprint, and hairline-sliver mesh footprint.
    {
    ECSqlStatement spStmt;
    ASSERT_EQ(ECSqlStatus::Success, spStmt.Prepare(*m_db,
        "SELECT iModel_is_solid(iModel_tessellate(a.Geometry, 0.01)), "
        "       iModel_volume(iModel_tessellate(a.Geometry, 0.01)), "
        "       iModel_solid_distance(iModel_tessellate(a.Geometry, 0.01), b.Geometry), "
        "       ST_Area(iModel_footprint(a.Geometry)), "
        "       ST_Area(iModel_footprint(m.Geometry)), "
        "       ST_Area(iModel_footprint(o.Geometry)), "
        "       ST_Area(iModel_footprint(s.Geometry)) "
        "FROM GeomVLib.ElementGeometry(?) a, GeomVLib.ElementGeometry(?) b, "
        "     GeomVLib.ElementGeometry(?) m, GeomVLib.ElementGeometry(?) o, GeomVLib.ElementGeometry(?) s"));
    spStmt.BindId(1, spHollowExtrusionId);
    spStmt.BindId(2, spAdjacentBoxId);
    spStmt.BindId(3, largeGridMeshId);
    spStmt.BindId(4, spPartialOverlapId);
    spStmt.BindId(5, spHairlineSheetMeshId);
    ASSERT_EQ(BE_SQLITE_ROW, spStmt.Step());
    EXPECT_EQ(1, spStmt.GetValueInt(0));
    EXPECT_NEAR(420.0, spStmt.GetValueDouble(1), 1e-4); // (10*10 - 4*4) * 5 = 420
    EXPECT_NEAR(2.0, spStmt.GetValueDouble(2), 1e-6);
    EXPECT_NEAR(84.0, spStmt.GetValueDouble(3), 1e-6);  // 10*10 - 4*4 = 84
    EXPECT_NEAR(180.0, spStmt.GetValueDouble(4), 1e-6); // 14*14 - 4*4 = 180
    EXPECT_NEAR(112.0, spStmt.GetValueDouble(5), 1e-6); // 84 + 8 + 20 = 112
    EXPECT_NEAR(4.0, spStmt.GetValueDouble(6), 1e-6);   // 2x2 quad; hairline vertical sheet collapses cleanly
    }

    // 4. Nearest3d with explicit 5th chordTolerance evaluates mixed solids/curves and skips text-only candidates,
    //    while 4-arg strict mode still errors on solids and 5-arg rejects text-only query & bad tolerance.
    {
    ECSqlStatement strictSolid;
    ASSERT_EQ(ECSqlStatus::Success, strictSolid.Prepare(*m_db,
        "SELECT n.ElementId FROM GeomVLib.ElementGeometry(?) t, GeomVLib.Nearest3d(t.Geometry, 2, ?, ?) n"));
    strictSolid.BindId(1, seedBoxId);
    strictSolid.BindId(2, seedBoxId);
    strictSolid.BindId(3, mixedModel->GetModelId());
    EXPECT_EQ(BE_SQLITE_ERROR, strictSolid.Step());

    ECSqlStatement mixedNearest;
    ASSERT_EQ(ECSqlStatus::Success, mixedNearest.Prepare(*m_db,
        "SELECT n.ElementId, n.Distance FROM GeomVLib.ElementGeometry(?) t, GeomVLib.Nearest3d(t.Geometry, 2, ?, ?, 0.005) n"));
    mixedNearest.BindId(1, seedBoxId);
    mixedNearest.BindId(2, seedBoxId);
    mixedNearest.BindId(3, mixedModel->GetModelId());
    bvector<std::pair<DgnElementId, double>> hits;
    while (BE_SQLITE_ROW == mixedNearest.Step())
        hits.emplace_back(mixedNearest.GetValueId<DgnElementId>(0), mixedNearest.GetValueDouble(1));
    ASSERT_EQ(2U, hits.size());
    EXPECT_EQ(nearCylId, hits[0].first);
    EXPECT_NEAR(2.0, hits[0].second, 1e-2); // Box [x=-1..1] to cylinder center x=4, r=1 -> gap = 2.0
    EXPECT_EQ(farLineId, hits[1].first);
    EXPECT_NEAR(6.0, hits[1].second, 1e-6); // Box [x=-1..1] to line x=7 -> gap = 6.0

    // Text-only query fails upfront even when k = 0; negative/zero tolerance fails cleanly.
    ECSqlStatement textQuery;
    ASSERT_EQ(ECSqlStatus::Success, textQuery.Prepare(*m_db,
        "SELECT n.ElementId FROM GeomVLib.ElementGeometry(?) t, GeomVLib.Nearest3d(t.Geometry, 0, NULL, ?, 0.01) n"));
    textQuery.BindId(1, textOnlyId);
    textQuery.BindId(2, mixedModel->GetModelId());
    EXPECT_EQ(BE_SQLITE_ERROR, textQuery.Step());

    ECSqlStatement badTol;
    ASSERT_EQ(ECSqlStatus::Success, badTol.Prepare(*m_db,
        "SELECT n.ElementId FROM GeomVLib.ElementGeometry(?) t, GeomVLib.Nearest3d(t.Geometry, 1, NULL, ?, 0.0) n"));
    badTol.BindId(1, seedBoxId);
    badTol.BindId(2, mixedModel->GetModelId());
    EXPECT_EQ(BE_SQLITE_ERROR, badTol.Step());
    }

    // 5. Filter & introspection predicates: iModel_is_ogc, iModel_entry_count, iModel_can_footprint.
    {
    ECSqlStatement predStmt;
    ASSERT_EQ(ECSqlStatus::Success, predStmt.Prepare(*m_db,
        "SELECT "
        "  iModel_is_ogc(l.Geometry), iModel_entry_count(l.Geometry), iModel_can_footprint(l.Geometry), "
        "  iModel_is_ogc(s.Geometry), iModel_entry_count(s.Geometry), iModel_can_footprint(s.Geometry), "
        "  iModel_is_ogc(m.Geometry), iModel_entry_count(m.Geometry), iModel_can_footprint(m.Geometry), "
        "  iModel_is_ogc(tx.Geometry), iModel_entry_count(tx.Geometry), iModel_can_footprint(tx.Geometry), "
        "  iModel_is_ogc(ST_GeomFromText('POINT EMPTY')), iModel_entry_count(ST_GeomFromText('POINT EMPTY')), iModel_can_footprint(ST_GeomFromText('POINT EMPTY')), "
        "  iModel_is_ogc(NULL), iModel_entry_count(NULL), iModel_can_footprint(NULL) "
        "FROM GeomVLib.ElementGeometry(?) l, GeomVLib.ElementGeometry(?) s, GeomVLib.ElementGeometry(?) m, GeomVLib.ElementGeometry(?) tx"));
    predStmt.BindId(1, farLineId);
    predStmt.BindId(2, seedBoxId);
    predStmt.BindId(3, multiEntryId);
    predStmt.BindId(4, textOnlyId);
    ASSERT_EQ(BE_SQLITE_ROW, predStmt.Step());
    // LineString: is_ogc=1, entry_count=1, can_footprint=0
    EXPECT_EQ(1, predStmt.GetValueInt(0));
    EXPECT_EQ(1, predStmt.GetValueInt(1));
    EXPECT_EQ(0, predStmt.GetValueInt(2));
    // SolidBox: is_ogc=0, entry_count=1, can_footprint=1
    EXPECT_EQ(0, predStmt.GetValueInt(3));
    EXPECT_EQ(1, predStmt.GetValueInt(4));
    EXPECT_EQ(1, predStmt.GetValueInt(5));
    // Multi-entry (2 boxes): is_ogc=0, entry_count=2, can_footprint=1
    EXPECT_EQ(0, predStmt.GetValueInt(6));
    EXPECT_EQ(2, predStmt.GetValueInt(7));
    EXPECT_EQ(1, predStmt.GetValueInt(8));
    // Text-only: is_ogc=0, entry_count=1, can_footprint=0
    EXPECT_EQ(0, predStmt.GetValueInt(9));
    EXPECT_EQ(1, predStmt.GetValueInt(10));
    EXPECT_EQ(0, predStmt.GetValueInt(11));
    // EMPTY: is_ogc=1, entry_count=0, can_footprint=1
    EXPECT_EQ(1, predStmt.GetValueInt(12));
    EXPECT_EQ(0, predStmt.GetValueInt(13));
    EXPECT_EQ(1, predStmt.GetValueInt(14));
    // NULL propagation
    EXPECT_TRUE(predStmt.IsValueNull(15));
    EXPECT_TRUE(predStmt.IsValueNull(16));
    EXPECT_TRUE(predStmt.IsValueNull(17));
    }

    // 6. Nearest3d general-3D spatial part-BBox pruning: wide-spanning multi-part elements whose
    //    overall placement BBox overlaps the query (lowerBound == 0) must prune far parts accurately
    //    while still finding any close part instance.
    {
    PhysicalModelPtr partPruneModel = DgnDbTestUtils::InsertPhysicalModel(*m_db, "PartPruneModel");
    ASSERT_TRUE(partPruneModel.IsValid());

    DgnElementId queryBoxId = InsertSolidBox(*partPruneModel, GetDefaultCategoryId(), DPoint3d::From(0, 0, 0), DPoint3d::From(2, 2, 2), true);
    DgnElementId midNeighborId = InsertSolidBox(*partPruneModel, GetDefaultCategoryId(), DPoint3d::From(4, 0, 0), DPoint3d::From(2, 2, 2), true); // gap = 2.0

    auto createUnitBoxPart = [&](Utf8CP name) -> DgnGeometryPartId
        {
        GeometryBuilderPtr pb = GeometryBuilder::CreateGeometryPart(*m_db, true);
        ISolidPrimitivePtr box = ISolidPrimitive::CreateDgnBox(DgnBoxDetail::InitFromCenterAndSize(DPoint3d::FromZero(), DPoint3d::From(1, 1, 1), true));
        EXPECT_TRUE(box.IsValid() && pb->Append(*box));
        DgnGeometryPartPtr part = DgnGeometryPart::Create(m_db->GetDictionaryModel(), name);
        EXPECT_EQ(SUCCESS, pb->Finish(*part));
        EXPECT_TRUE(m_db->Elements().Insert<DgnGeometryPart>(*part).IsValid());
        return part->GetId();
        };

    DgnGeometryPartId farPartLeft = createUnitBoxPart("PruneFarLeft");
    DgnGeometryPartId farPartRight = createUnitBoxPart("PruneFarRight");
    DgnGeometryPartId closePart = createUnitBoxPart("PruneClose");

    // Wide element spanning [-100..+100] with only far parts -> BBox overlaps query, true dist = 98.5.
    DgnElementId farOnlyHostId;
    {
    auto elem = GenericPhysicalObject::Create(*partPruneModel, GetDefaultCategoryId());
    GeometryBuilderPtr gb = GeometryBuilder::Create(*partPruneModel, GetDefaultCategoryId(), DPoint3d::FromZero());
    ASSERT_TRUE(gb->Append(farPartLeft, DPoint3d::From(-100, 0, 0)));
    ASSERT_TRUE(gb->Append(farPartRight, DPoint3d::From(100, 0, 0)));
    ASSERT_EQ(SUCCESS, gb->Finish(*elem->ToGeometrySourceP()));
    auto inserted = m_db->Elements().Insert(*elem);
    ASSERT_TRUE(inserted.IsValid());
    farOnlyHostId = inserted->GetElementId();
    }

    // Wide element spanning [-200..+200] with one close part at x=2.0 ([1.5..2.5]) -> true dist = 0.5.
    DgnElementId mixedPartsHostId;
    {
    auto elem = GenericPhysicalObject::Create(*partPruneModel, GetDefaultCategoryId());
    GeometryBuilderPtr gb = GeometryBuilder::Create(*partPruneModel, GetDefaultCategoryId(), DPoint3d::FromZero());
    ASSERT_TRUE(gb->Append(farPartLeft, DPoint3d::From(-200, 0, 0)));
    ASSERT_TRUE(gb->Append(closePart, DPoint3d::From(2.0, 0, 0)));
    ASSERT_TRUE(gb->Append(farPartRight, DPoint3d::From(200, 0, 0)));
    ASSERT_EQ(SUCCESS, gb->Finish(*elem->ToGeometrySourceP()));
    auto inserted = m_db->Elements().Insert(*elem);
    ASSERT_TRUE(inserted.IsValid());
    mixedPartsHostId = inserted->GetElementId();
    }
    m_db->SaveChanges();

    ECSqlStatement pruneStmt;
    ASSERT_EQ(ECSqlStatus::Success, pruneStmt.Prepare(*m_db,
        "SELECT n.ElementId, n.Distance FROM GeomVLib.ElementGeometry(?) t, GeomVLib.Nearest3d(t.Geometry, 2, ?, ?, 0.01) n"));
    pruneStmt.BindId(1, queryBoxId);
    pruneStmt.BindId(2, queryBoxId);
    pruneStmt.BindId(3, partPruneModel->GetModelId());
    bvector<std::pair<DgnElementId, double>> hits;
    while (BE_SQLITE_ROW == pruneStmt.Step())
        hits.emplace_back(pruneStmt.GetValueId<DgnElementId>(0), pruneStmt.GetValueDouble(1));
    ASSERT_EQ(2U, hits.size());
    EXPECT_EQ(mixedPartsHostId, hits[0].first);
    EXPECT_NEAR(0.5, hits[0].second, 1e-6);
    EXPECT_EQ(midNeighborId, hits[1].first);
    EXPECT_NEAR(2.0, hits[1].second, 1e-6);
    EXPECT_NE(farOnlyHostId, hits[0].first);
    EXPECT_NE(farOnlyHostId, hits[1].first);
    }
    }

//---------------------------------------------------------------------------------------
// Regression coverage for counter-review fixes:
// - Linear UnionRegion & BagOfCurves OGC decomposition + UnionRegion tessellation
// - 2-arg iModel_is_solid('any' | 'exact' | 'volume')
// - State Plane (~1e6) ST_Contains / ST_Within precision & area conservation
// - GeomVLib.GeometryEntries GeometryClass & SubCategoryId predicate pushdown
// - Savepoint rollback invalidation of shared NonIndexedSpatialElement / SpatialModel caches
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, CounterReviewArchitectureAndCorrectnessFixes)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);
    PhysicalModelPtr model = DgnDbTestUtils::InsertPhysicalModel(*m_db, "CounterReviewModel");
    ASSERT_TRUE(model.IsValid());
    DgnCategoryId catId = GetDefaultCategoryId();

    // 1. Linear UnionRegion (two disjoint rectangles) and linear BagOfCurves (line + point string + polygon).
    DgnElementId unionElemId, bagElemId;
    {
    CurveVectorPtr unionCv = CurveVector::Create(CurveVector::BOUNDARY_TYPE_UnionRegion);
    unionCv->Add(CurveVector::CreateRectangle(0.0, 0.0, 2.0, 3.0, 0.0, CurveVector::BOUNDARY_TYPE_Outer));
    unionCv->Add(CurveVector::CreateRectangle(5.0, 0.0, 7.0, 4.0, 0.0, CurveVector::BOUNDARY_TYPE_Outer));
    auto uElem = GenericPhysicalObject::Create(*model, catId);
    GeometryBuilderPtr uGb = GeometryBuilder::Create(*model, catId, DPoint3d::FromZero());
    ASSERT_TRUE(uGb->Append(*unionCv));
    ASSERT_EQ(SUCCESS, uGb->Finish(*uElem->ToGeometrySourceP()));
    auto uIns = m_db->Elements().Insert(*uElem);
    ASSERT_TRUE(uIns.IsValid());
    unionElemId = uIns->GetElementId();

    CurveVectorPtr bagCv = CurveVector::Create(CurveVector::BOUNDARY_TYPE_None);
    bagCv->Add(ICurvePrimitive::CreateLine(DSegment3d::From(0, 0, 0, 3, 4, 0)));
    bagCv->Add(CurveVector::CreateRectangle(10.0, 0.0, 12.0, 2.0, 0.0, CurveVector::BOUNDARY_TYPE_Outer));
    auto bElem = GenericPhysicalObject::Create(*model, catId);
    GeometryBuilderPtr bGb = GeometryBuilder::Create(*model, catId, DPoint3d::FromZero());
    ASSERT_TRUE(bGb->Append(*bagCv));
    ASSERT_EQ(SUCCESS, bGb->Finish(*bElem->ToGeometrySourceP()));
    auto bIns = m_db->Elements().Insert(*bElem);
    ASSERT_TRUE(bIns.IsValid());
    bagElemId = bIns->GetElementId();
    }

    // 2. Solids for 2-arg iModel_is_solid modes: box (exact+volume), cylinder (any+volume, not exact), multi-box (exact+any, not volume).
    DgnElementId exactBoxId = InsertSolidBox(*model, catId, DPoint3d::From(20, 0, 1), DPoint3d::From(2, 2, 2), true);
    ASSERT_TRUE(exactBoxId.IsValid());

    DgnElementId cylId, multiBoxId;
    {
    auto cylElem = GenericPhysicalObject::Create(*model, catId);
    GeometryBuilderPtr cylGb = GeometryBuilder::Create(*model, catId, DPoint3d::FromZero());
    ISolidPrimitivePtr cone = ISolidPrimitive::CreateDgnCone(
        DgnConeDetail(DPoint3d::From(30, 0, 0), DPoint3d::From(30, 0, 4), 1.0, 1.0, true));
    ASSERT_TRUE(cone.IsValid() && cylGb->Append(*cone));
    ASSERT_EQ(SUCCESS, cylGb->Finish(*cylElem->ToGeometrySourceP()));
    auto cylIns = m_db->Elements().Insert(*cylElem);
    ASSERT_TRUE(cylIns.IsValid());
    cylId = cylIns->GetElementId();

    auto multiElem = GenericPhysicalObject::Create(*model, catId);
    GeometryBuilderPtr multiGb = GeometryBuilder::Create(*model, catId, DPoint3d::FromZero());
    ISolidPrimitivePtr b1 = ISolidPrimitive::CreateDgnBox(DgnBoxDetail::InitFromCenterAndSize(DPoint3d::From(40, 0, 1), DPoint3d::From(2, 2, 2), true));
    ISolidPrimitivePtr b2 = ISolidPrimitive::CreateDgnBox(DgnBoxDetail::InitFromCenterAndSize(DPoint3d::From(45, 0, 1), DPoint3d::From(2, 2, 2), true));
    ASSERT_TRUE(b1.IsValid() && b2.IsValid() && multiGb->Append(*b1) && multiGb->Append(*b2));
    ASSERT_EQ(SUCCESS, multiGb->Finish(*multiElem->ToGeometrySourceP()));
    auto multiIns = m_db->Elements().Insert(*multiElem);
    ASSERT_TRUE(multiIns.IsValid());
    multiBoxId = multiIns->GetElementId();
    }

    // 3. Multi-entry element with distinct GeometryClass and SubCategoryId for pushdown verification.
    DgnSubCategoryId defaultSubCatId = DgnCategory::GetDefaultSubCategoryId(catId);
    DgnSubCategory::Appearance subApp;
    DgnSubCategory subCat(DgnSubCategory::CreateParams(*m_db, catId, "PushdownTrim", subApp));
    auto insertedSubCat = subCat.Insert();
    ASSERT_TRUE(insertedSubCat.IsValid());
    DgnSubCategoryId trimSubCatId = insertedSubCat->GetSubCategoryId();

    DgnElementId pushdownElemId;
    {
    auto pElem = GenericPhysicalObject::Create(*model, catId);
    GeometryBuilderPtr pGb = GeometryBuilder::Create(*model, catId, DPoint3d::FromZero());

    Render::GeometryParams p0(catId, defaultSubCatId);
    p0.SetGeometryClass(Render::DgnGeometryClass::Primary);
    ASSERT_TRUE(pGb->Append(p0));
    ASSERT_TRUE(pGb->Append(*ICurvePrimitive::CreateLine(DSegment3d::From(0, 0, 0, 1, 0, 0))));

    Render::GeometryParams p1(catId, trimSubCatId);
    p1.SetGeometryClass(Render::DgnGeometryClass::Construction);
    ASSERT_TRUE(pGb->Append(p1));
    ASSERT_TRUE(pGb->Append(*CurveVector::CreateRectangle(0, 0, 2, 2, 0, CurveVector::BOUNDARY_TYPE_Outer)));

    Render::GeometryParams p2(catId, trimSubCatId);
    p2.SetGeometryClass(Render::DgnGeometryClass::Dimension);
    ASSERT_TRUE(pGb->Append(p2));
    ASSERT_TRUE(pGb->Append(*ICurvePrimitive::CreateLine(DSegment3d::From(0, 0, 0, 0, 5, 0))));

    ASSERT_EQ(SUCCESS, pGb->Finish(*pElem->ToGeometrySourceP()));
    auto pIns = m_db->Elements().Insert(*pElem);
    ASSERT_TRUE(pIns.IsValid());
    pushdownElemId = pIns->GetElementId();
    }

    m_db->SaveChanges();

    // Verify 1: Linear UnionRegion & BagOfCurves OGC predicates, metrics, and tessellation.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT iModel_is_ogc(u.Geometry), ST_GeometryType(u.Geometry), ST_Area(u.Geometry), "
        "       ST_Area(iModel_footprint(iModel_tessellate(u.Geometry, 0.05))), "
        "       iModel_is_ogc(b.Geometry), ST_GeometryType(b.Geometry), ST_Area(b.Geometry), ST_Length(b.Geometry) "
        "FROM GeomVLib.ElementGeometry(?) u, GeomVLib.ElementGeometry(?) b"));
    stmt.BindId(1, unionElemId);
    stmt.BindId(2, bagElemId);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(1, stmt.GetValueInt(0));
    EXPECT_STREQ("ST_MultiPolygon", stmt.GetValueText(1));
    EXPECT_NEAR(14.0, stmt.GetValueDouble(2), 1e-9);
    EXPECT_NEAR(14.0, stmt.GetValueDouble(3), 1e-6);
    EXPECT_EQ(1, stmt.GetValueInt(4));
    EXPECT_STREQ("ST_GeometryCollection", stmt.GetValueText(5));
    EXPECT_NEAR(4.0, stmt.GetValueDouble(6), 1e-9);
    EXPECT_NEAR(5.0, stmt.GetValueDouble(7), 1e-9);
    }

    // Verify 2: 2-arg iModel_is_solid modes ('any', 'exact', 'volume') + invalid mode error.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT iModel_is_solid(bx.Geometry, 'any'), iModel_is_solid(bx.Geometry, 'exact'), iModel_is_solid(bx.Geometry, 'volume'), "
        "       iModel_is_solid(cy.Geometry, 'any'), iModel_is_solid(cy.Geometry, 'exact'), iModel_is_solid(cy.Geometry, 'volume'), "
        "       iModel_is_solid(mb.Geometry, 'any'), iModel_is_solid(mb.Geometry, 'exact'), iModel_is_solid(mb.Geometry, 'volume') "
        "FROM GeomVLib.ElementGeometry(?) bx, GeomVLib.ElementGeometry(?) cy, GeomVLib.ElementGeometry(?) mb"));
    stmt.BindId(1, exactBoxId);
    stmt.BindId(2, cylId);
    stmt.BindId(3, multiBoxId);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(1, stmt.GetValueInt(0));
    EXPECT_EQ(1, stmt.GetValueInt(1));
    EXPECT_EQ(1, stmt.GetValueInt(2));
    EXPECT_EQ(1, stmt.GetValueInt(3));
    EXPECT_EQ(0, stmt.GetValueInt(4));
    EXPECT_EQ(1, stmt.GetValueInt(5));
    EXPECT_EQ(1, stmt.GetValueInt(6));
    EXPECT_EQ(1, stmt.GetValueInt(7));
    EXPECT_EQ(0, stmt.GetValueInt(8));

    ECSqlStatement badMode;
    ASSERT_EQ(ECSqlStatus::Success, badMode.Prepare(*m_db,
        "SELECT iModel_is_solid(g.Geometry, 'bogus') FROM GeomVLib.ElementGeometry(?) g"));
    badMode.BindId(1, exactBoxId);
    EXPECT_EQ(BE_SQLITE_ERROR, badMode.Step());
    }

    // Verify 3: State Plane (~2e6) ST_Contains / ST_Within precision for polygon containment and near-boundary points.
    {
    ECSqlStatement spStmt;
    ASSERT_EQ(ECSqlStatus::Success, spStmt.Prepare(*m_db,
        "SELECT ST_Contains("
        "  ST_GeomFromText('POLYGON ((2500000 5500000, 2500100 5500000, 2500100 5500100, 2500000 5500100, 2500000 5500000))'),"
        "  ST_GeomFromText('POLYGON ((2500010 5500010, 2500090 5500010, 2500090 5500090, 2500010 5500090, 2500010 5500010))')"
        "), "
        "ST_Contains("
        "  ST_GeomFromText('POLYGON ((2500000 5500000, 2500100 5500000, 2500100 5500100, 2500000 5500100, 2500000 5500000))'),"
        "  ST_GeomFromText('POLYGON ((2500090 5500010, 2500110 5500010, 2500110 5500090, 2500090 5500090, 2500090 5500010))')"
        ") FROM BisCore.Subject LIMIT 1"));
    ASSERT_EQ(BE_SQLITE_ROW, spStmt.Step());
    EXPECT_EQ(1, spStmt.GetValueInt(0));
    EXPECT_EQ(0, spStmt.GetValueInt(1));
    }

    // Verify 4: GeometryEntries GeometryClass & SubCategoryId pushdown preserves EntryPath and values,
    // plus strict interior solid containment via BVH readIndex resolution.
    {
    ECSqlStatement pushStmt;
    ASSERT_EQ(ECSqlStatus::Success, pushStmt.Prepare(*m_db,
        "SELECT p.EntryPath, p.NativeType, ST_Area(p.Geometry) "
        "FROM GeomVLib.GeometryEntries(?) p "
        "WHERE p.GeometryClass = ? AND p.SubCategoryId = ?"));
    pushStmt.BindId(1, pushdownElemId);
    pushStmt.BindInt(2, static_cast<int>(Render::DgnGeometryClass::Construction));
    pushStmt.BindId(3, trimSubCatId);
    ASSERT_EQ(BE_SQLITE_ROW, pushStmt.Step());
    EXPECT_STREQ("1", pushStmt.GetValueText(0));
    EXPECT_STREQ("Polygon", pushStmt.GetValueText(1));
    EXPECT_NEAR(4.0, pushStmt.GetValueDouble(2), 1e-9);
    EXPECT_EQ(BE_SQLITE_DONE, pushStmt.Step());

    DgnElementId innerBoxId = InsertSolidBox(*model, catId, DPoint3d::From(20, 0, 1), DPoint3d::From(1, 1, 1), true);
    ASSERT_TRUE(innerBoxId.IsValid());
    ECSqlStatement containStmt;
    ASSERT_EQ(ECSqlStatus::Success, containStmt.Prepare(*m_db,
        "SELECT iModel_solid_intersects(a.Geometry, b.Geometry), iModel_solid_distance(a.Geometry, b.Geometry) "
        "FROM GeomVLib.ElementGeometry(?) a, GeomVLib.ElementGeometry(?) b"));
    containStmt.BindId(1, exactBoxId);
    containStmt.BindId(2, innerBoxId);
    ASSERT_EQ(BE_SQLITE_ROW, containStmt.Step());
    EXPECT_EQ(1, containStmt.GetValueInt(0));
    EXPECT_NEAR(0.0, containStmt.GetValueDouble(1), 1e-9);
    }

    // Verify 5: Savepoint rollback (AbandonChanges) bumps GetLocalMutationEpoch() and invalidates
    // cached non-indexed spatial elements even though PRAGMA data_version and sqlite3_total_changes64()
    // do not advance on SQLite ROLLBACK.
    {
    ASSERT_EQ(BE_SQLITE_OK, m_db->SaveChanges());

    auto countAllCandidates = [&]() -> int
        {
        ECSqlStatement cStmt;
        if (ECSqlStatus::Success != cStmt.Prepare(*m_db,
            "SELECT COUNT(*) FROM GeomVLib.Candidates3d(iModel_bbox(-1000, -1000, -1000, 1000, 1000, 1000), 0.0) c"))
            return -1;
        return BE_SQLITE_ROW == cStmt.Step() ? cStmt.GetValueInt(0) : -1;
        };

    int const baselineCount = countAllCandidates();
    ASSERT_GE(baselineCount, 5);

    DgnElementId ghostElemId = InsertSolidBox(*model, catId, DPoint3d::From(0, 0, 0), DPoint3d::From(1, 1, 1), true);
    ASSERT_TRUE(ghostElemId.IsValid());

    // Mark InSpatialIndex = 0 (firing bis_GeometricElement3d trigger to drop its R-tree entry)
    // so ghostElemId enters the shared NonIndexedSpatialElement cache.
    {
    Statement unindexStmt;
    ASSERT_EQ(BE_SQLITE_OK, unindexStmt.Prepare(*m_db, "UPDATE bis_GeometricElement3d SET InSpatialIndex = 0 WHERE ElementId = ?"));
    unindexStmt.BindId(1, ghostElemId);
    ASSERT_EQ(BE_SQLITE_DONE, unindexStmt.Step());
    }

    // Populate the shared NonIndexedSpatialElement cache inside the uncommitted savepoint.
    EXPECT_EQ(baselineCount + 1, countAllCandidates());

    uint64_t const epochBeforeRollback = m_db->GetLocalMutationEpoch();
    ASSERT_EQ(BE_SQLITE_OK, m_db->AbandonChanges());
    EXPECT_GT(m_db->GetLocalMutationEpoch(), epochBeforeRollback);

    EXPECT_EQ(baselineCount, countAllCandidates());
    }
    }



//---------------------------------------------------------------------------------------
// Review fixes: model-scoped Nearest3d with k > model size, exact-work budget errors,
// nested collection rejection, degenerate ST_Area, and header/entry consistency.
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, PerformanceAndParserReviewFixes)
    {
    SetupSeedProject();
    PhysicalModelPtr model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());

    DgnElementId queryLineId = InsertLineElement(*model, GetDefaultCategoryId(), DPoint3d::From(0, 0, 0), DPoint3d::From(1, 0, 0));
    DgnElementId nearDefaultId = InsertLineElement(*model, GetDefaultCategoryId(), DPoint3d::From(0, 1, 0), DPoint3d::From(1, 1, 0));
    ASSERT_TRUE(queryLineId.IsValid() && nearDefaultId.IsValid());

    PhysicalPartitionCPtr farPart = PhysicalPartition::CreateAndInsert(*m_db->Elements().GetRootSubject(), "FarNearestModel");
    ASSERT_TRUE(farPart.IsValid());
    PhysicalModelPtr farModel = PhysicalModel::CreateAndInsert(*farPart);
    ASSERT_TRUE(farModel.IsValid());
    DgnElementId farId = InsertLineElement(*farModel, GetDefaultCategoryId(), DPoint3d::From(0, 100, 0), DPoint3d::From(1, 100, 0));
    ASSERT_TRUE(farId.IsValid());
    m_db->SaveChanges();

    // 1. Model-scoped Nearest3d with k larger than the model returns only that model's elements, not closer ones elsewhere.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT n.ElementId, n.Distance FROM GeomVLib.ElementGeometry(?) t, GeomVLib.Nearest3d(t.Geometry, 10, ?, ?) n "
        "ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES"));
    stmt.BindId(1, queryLineId);
    stmt.BindId(2, queryLineId);
    stmt.BindId(3, farModel->GetModelId());
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(farId, stmt.GetValueId<DgnElementId>(0));
    EXPECT_NEAR(100.0, stmt.GetValueDouble(1), 1e-6);
    EXPECT_EQ(BE_SQLITE_DONE, stmt.Step());
    }

    auto makeZigZag = [](size_t n, double yOffset)
        {
        Utf8String wkt("LINESTRING(");
        for (size_t i = 0; i < n; ++i)
            {
            Utf8PrintfString pt("%s%zu %g", i == 0 ? "" : ",", i, yOffset + ((i & 1) ? 0.25 : 0.0));
            wkt.append(pt);
            }
        wkt.append(")");
        return wkt;
        };

    // 2. ST_Distance on overlapping very large linestrings fails with a budget error instead of running unbounded.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_Distance(ST_GeomFromText(?), ST_GeomFromText(?)) FROM BisCore.Subject LIMIT 1 ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES"));
    Utf8String a = makeZigZag(5000, 0.0);
    Utf8String b = makeZigZag(5000, 1.0);
    stmt.BindText(1, a.c_str(), IECSqlBinder::MakeCopy::Yes);
    stmt.BindText(2, b.c_str(), IECSqlBinder::MakeCopy::Yes);
    EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step());
    Utf8String const budgetErr = m_db->GetLastError();
    EXPECT_TRUE(budgetErr.Contains("work budget")) << budgetErr.c_str();

    ECSqlStatement small;
    ASSERT_EQ(ECSqlStatus::Success, small.Prepare(*m_db,
        "SELECT ST_Distance(ST_GeomFromText(?), ST_GeomFromText(?)) FROM BisCore.Subject LIMIT 1 ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES"));
    Utf8String sa = makeZigZag(200, 0.0);
    Utf8String sb = makeZigZag(200, 1.0);
    small.BindText(1, sa.c_str(), IECSqlBinder::MakeCopy::Yes);
    small.BindText(2, sb.c_str(), IECSqlBinder::MakeCopy::Yes);
    ASSERT_EQ(BE_SQLITE_ROW, small.Step());
    EXPECT_NEAR(1.0 / std::sqrt(1.0625), small.GetValueDouble(0), 1e-9); // parallel zig-zags offset by 1 in y
    }

    // 3. Nested collections are rejected (WKT and WKB) because entries are stored flat; flat collections still parse.
    {
    ECSqlStatement nestedWkt;
    ASSERT_EQ(ECSqlStatus::Success, nestedWkt.Prepare(*m_db,
        "SELECT ST_AsText(ST_GeomFromText('GEOMETRYCOLLECTION(POINT(0 0), MULTIPOINT((1 1),(2 2)))')) FROM BisCore.Subject LIMIT 1 ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES"));
    EXPECT_EQ(BE_SQLITE_ERROR, nestedWkt.Step());

    ECSqlStatement nestedGc;
    ASSERT_EQ(ECSqlStatus::Success, nestedGc.Prepare(*m_db,
        "SELECT ST_AsText(ST_GeomFromText('GEOMETRYCOLLECTION(GEOMETRYCOLLECTION(POINT(0 0)))')) FROM BisCore.Subject LIMIT 1 ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES"));
    EXPECT_EQ(BE_SQLITE_ERROR, nestedGc.Step());

    // Little-endian WKB: GeometryCollection{ MultiPoint{ Point(1 2) } }
    bvector<Byte> wkb;
    auto putU8 = [&](uint8_t v) { wkb.push_back(v); };
    auto putU32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) wkb.push_back(static_cast<Byte>((v >> (8 * i)) & 0xff)); };
    auto putF64 = [&](double v) { uint64_t bits; std::memcpy(&bits, &v, 8); for (int i = 0; i < 8; ++i) wkb.push_back(static_cast<Byte>((bits >> (8 * i)) & 0xff)); };
    putU8(1); putU32(7); putU32(1);
    putU8(1); putU32(4); putU32(1);
    putU8(1); putU32(1); putF64(1.0); putF64(2.0);
    ECSqlStatement nestedWkb;
    ASSERT_EQ(ECSqlStatus::Success, nestedWkb.Prepare(*m_db,
        "SELECT ST_AsText(ST_GeomFromWKB(?)) FROM BisCore.Subject LIMIT 1 ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES"));
    nestedWkb.BindBlob(1, wkb.data(), static_cast<int>(wkb.size()), IECSqlBinder::MakeCopy::Yes);
    EXPECT_EQ(BE_SQLITE_ERROR, nestedWkb.Step());

    ECSqlStatement emptyMember;
    ASSERT_EQ(ECSqlStatus::Success, emptyMember.Prepare(*m_db,
        "SELECT ST_GeomFromText('GEOMETRYCOLLECTION(POINT EMPTY,POINT(1 2))') FROM BisCore.Subject LIMIT 1 ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES"));
    EXPECT_EQ(BE_SQLITE_ERROR, emptyMember.Step());
    EXPECT_TRUE(m_db->GetLastError().ContainsI("empty member"));

    for (uint32_t type : {4u, 7u})
        {
        wkb.clear();
        putU8(1); putU32(type); putU32(2);
        putU8(1); putU32(1); putF64(1.0); putF64(2.0);
        putU8(1); putU32(1); putF64(std::numeric_limits<double>::quiet_NaN()); putF64(std::numeric_limits<double>::quiet_NaN());
        nestedWkb.Reset();
        nestedWkb.BindBlob(1, wkb.data(), static_cast<int>(wkb.size()), IECSqlBinder::MakeCopy::Yes);
        EXPECT_EQ(BE_SQLITE_ERROR, nestedWkb.Step());
        EXPECT_TRUE(m_db->GetLastError().ContainsI("empty member"));
        }

    ECSqlStatement flat;
    ASSERT_EQ(ECSqlStatus::Success, flat.Prepare(*m_db,
        "SELECT ST_AsText(ST_GeomFromText('GEOMETRYCOLLECTION(POINT(0 0), LINESTRING(0 0, 1 1))')) FROM BisCore.Subject LIMIT 1 ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES"));
    ASSERT_EQ(BE_SQLITE_ROW, flat.Step());
    EXPECT_STREQ("GEOMETRYCOLLECTION(POINT(0 0),LINESTRING(0 0,1 1))", flat.GetValueText(0));
    }

    // 4. ST_Area of a polygon with no XY area is 0 (PostGIS semantics), not an error.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_Area(ST_GeomFromText('POLYGON Z((0 0 0, 1 0 0, 1 0 1, 0 0 1, 0 0 0))')) FROM BisCore.Subject LIMIT 1 ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(0.0, stmt.GetValueDouble(0));
    }

    // 5. A value whose header empty flag contradicts its entries is rejected.
    {
    ECSqlStatement make;
    ASSERT_EQ(ECSqlStatus::Success, make.Prepare(*m_db,
        "SELECT ST_GeomFromText('POINT(1 2)') FROM BisCore.Subject LIMIT 1 ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES"));
    ASSERT_EQ(BE_SQLITE_ROW, make.Step());
    int blobSize = 0;
    Byte const* blob = static_cast<Byte const*>(make.GetValueBlob(0, &blobSize));
    ASSERT_GT(blobSize, 11);
    bvector<Byte> tampered(blob, blob + blobSize);
    tampered[10] |= 0x02; // kFlagIsEmpty

    ECSqlStatement check;
    ASSERT_EQ(ECSqlStatus::Success, check.Prepare(*m_db,
        "SELECT ST_AsText(?) FROM BisCore.Subject LIMIT 1 ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES"));
    check.BindBlob(1, tampered.data(), static_cast<int>(tampered.size()), IECSqlBinder::MakeCopy::Yes);
    EXPECT_EQ(BE_SQLITE_ERROR, check.Step());
    }
    }

//---------------------------------------------------------------------------------------
// End-to-end ConcurrentQuery worker execution for GeomVLib, ST_*, and iModel_* queries:
// opt-in gating, CTE ECSQLOPTIONS inheritance, dynamic PRAGMA invalidation, multi-worker
// concurrency, and read-only DgnDb execution (frontend RPC backend path).
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, ConcurrentQueryWorkerEndToEndAndMultiThread)
    {
    SetupSeedProject();

    PhysicalModelPtr model = DgnDbTestUtils::InsertPhysicalModel(*m_db, "CQGeomModel");
    ASSERT_TRUE(model.IsValid());
    DgnCategoryId catId = InsertCategory("CQGeomCategory");
    ASSERT_TRUE(catId.IsValid());

    DgnElementId boxSmall = InsertSolidBox(*model, catId, DPoint3d::From(1.0, 1.0, 1.0), DPoint3d::From(2.0, 2.0, 2.0));
    DgnElementId boxLarge = InsertSolidBox(*model, catId, DPoint3d::From(10.0, 10.0, 2.0), DPoint3d::From(4.0, 4.0, 4.0));
    DgnElementId meshBox = InsertPolyfaceBox(*model, catId, DPoint3d::From(20.0, 0.0, 1.0), DPoint3d::From(2.0, 2.0, 2.0), true);
    DgnElementId lineId = InsertLineElement(*model, catId, DPoint3d::From(0.0, 0.0, 0.0), DPoint3d::From(5.0, 0.0, 0.0));
    ASSERT_TRUE(boxSmall.IsValid() && boxLarge.IsValid() && meshBox.IsValid() && lineId.IsValid());
    ASSERT_EQ(BE_SQLITE_OK, m_db->SaveChanges());

    auto runWorker = [](DgnDbR db, Utf8CP ecsql, ECSqlParams params = ECSqlParams()) -> QueryResponse::Ptr
        {
        QueryResponse::Ptr response;
        ConcurrentQueryMgr::WithInstance(db, [&](ConcurrentQueryMgr& mgr)
            {
            auto req = ECSqlRequest::MakeRequest(ecsql, params);
            req->SetUsePrimaryConnection(false);
            response = mgr.Enqueue(std::move(req)).Get();
            });
        return response;
        };

    // 1. Experimental gate enforced on worker connections by default.
    {
    auto r = runWorker(*m_db, "SELECT ElementId FROM GeomVLib.ElementGeometry(?)", ECSqlParams().BindId(1, boxSmall));
    EXPECT_EQ(QueryResponse::Status::Error_ECSql_PreparedFailed, r->GetStatus()) << r->GetError();

    auto rFn = runWorker(*m_db, "SELECT ST_AsText(ST_GeomFromText('POINT(1 2)')) FROM BisCore.Subject LIMIT 1");
    EXPECT_EQ(QueryResponse::Status::Error_ECSql_PreparedFailed, rFn->GetStatus()) << rFn->GetError();
    }

    // 2. WITH CTE + ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES executes on worker thread.
    {
    Utf8CP const cteSql =
        "WITH g AS (SELECT ElementId, Geometry FROM GeomVLib.ElementGeometry(?)) "
        "SELECT g.ElementId, iModel_volume(g.Geometry), iModel_surface_area(g.Geometry), ST_AsText(iModel_footprint(g.Geometry)) "
        "FROM g ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES";
    auto r = runWorker(*m_db, cteSql, ECSqlParams().BindId(1, boxSmall));
    ASSERT_EQ(QueryResponse::Status::Done, r->GetStatus()) << r->GetError();
    BeJsDocument rows(r->GetAsConst<ECSqlResponse>().asJsonString());
    ASSERT_EQ(1u, rows.size());
    EXPECT_NEAR(8.0, rows[0][1].asDouble(), 1e-6);
    EXPECT_NEAR(24.0, rows[0][2].asDouble(), 1e-6);
    EXPECT_FALSE(rows[0][3].asString().empty());
    }

    // 3. Spatial index TVFs (Candidates3d, Nearest3d), GeometryEntries, and Capabilities on worker.
    {
    auto rCand = runWorker(*m_db,
        "SELECT ElementId FROM GeomVLib.Candidates3d(iModel_bbox(0, 0, 0, 3, 3, 3), 0.0) "
        "ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES");
    ASSERT_EQ(QueryResponse::Status::Done, rCand->GetStatus()) << rCand->GetError();
    BeJsDocument rows(rCand->GetAsConst<ECSqlResponse>().asJsonString());
    EXPECT_GE(rows.size(), 1u);

    auto rNear = runWorker(*m_db,
        "SELECT n.ElementId, n.Distance FROM GeomVLib.ElementGeometry(?) g, "
        "GeomVLib.Nearest3d(iModel_in_frame(ST_GeomFromText('POINT Z(1 1 1)'), g.FrameId), 2, NULL, ?, 0.01) n "
        "ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES",
        ECSqlParams().BindId(1, boxSmall).BindId(2, model->GetModelId()));
    ASSERT_EQ(QueryResponse::Status::Done, rNear->GetStatus()) << rNear->GetError();
    BeJsDocument nearRows(rNear->GetAsConst<ECSqlResponse>().asJsonString());
    ASSERT_EQ(2u, nearRows.size());
    EXPECT_NEAR(0.0, nearRows[0][1].asDouble(), 1e-6);

    auto rEntries = runWorker(*m_db,
        "SELECT EntryPath, NativeType, iModel_volume(Geometry) FROM GeomVLib.GeometryEntries(?) "
        "ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES",
        ECSqlParams().BindId(1, meshBox));
    ASSERT_EQ(QueryResponse::Status::Done, rEntries->GetStatus()) << rEntries->GetError();
    BeJsDocument entryRows(rEntries->GetAsConst<ECSqlResponse>().asJsonString());
    ASSERT_EQ(1u, entryRows.size());
    EXPECT_NEAR(8.0, entryRows[0][2].asDouble(), 1e-5);

    auto rCaps = runWorker(*m_db,
        "SELECT COUNT(*) FROM GeomVLib.Capabilities(NULL) ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES");
    ASSERT_EQ(QueryResponse::Status::Done, rCaps->GetStatus()) << rCaps->GetError();
    BeJsDocument capRows(rCaps->GetAsConst<ECSqlResponse>().asJsonString());
    ASSERT_EQ(1u, capRows.size());
    EXPECT_GT(capRows[0][0].asInt(), 25);
    }

    // 4. Primary PRAGMA experimental_features_enabled toggles worker access and invalidates cache.
    {
    {
        ECSqlStatement pragmaOn;
        ASSERT_EQ(ECSqlStatus::Success, pragmaOn.Prepare(*m_db, "PRAGMA experimental_features_enabled=true"));
        ASSERT_EQ(BE_SQLITE_ROW, pragmaOn.Step());
    }
    auto rEnabled = runWorker(*m_db,
        "SELECT iModel_volume(Geometry) FROM GeomVLib.ElementGeometry(?)",
        ECSqlParams().BindId(1, boxLarge));
    ASSERT_EQ(QueryResponse::Status::Done, rEnabled->GetStatus()) << rEnabled->GetError();
    BeJsDocument rows(rEnabled->GetAsConst<ECSqlResponse>().asJsonString());
    ASSERT_EQ(1u, rows.size());
    EXPECT_NEAR(64.0, rows[0][0].asDouble(), 1e-6);

    {
        ECSqlStatement pragmaOff;
        ASSERT_EQ(ECSqlStatus::Success, pragmaOff.Prepare(*m_db, "PRAGMA experimental_features_enabled=false"));
        ASSERT_EQ(BE_SQLITE_ROW, pragmaOff.Step());
    }
    auto rDisabled = runWorker(*m_db,
        "SELECT iModel_volume(Geometry) FROM GeomVLib.ElementGeometry(?)",
        ECSqlParams().BindId(1, boxLarge));
    EXPECT_EQ(QueryResponse::Status::Error_ECSql_PreparedFailed, rDisabled->GetStatus())
        << "Disabling experimental features must invalidate cached worker statements";
    }

    // 5. Multi-worker concurrent execution (16 parallel requests).
    ConcurrentQueryMgr::WithInstance(*m_db, [&](ConcurrentQueryMgr& mgr)
        {
        std::vector<QueryResponse::Future> futures;
        futures.reserve(16);
        for (int i = 0; i < 16; ++i)
            {
            DgnElementId const targetId = (i % 2 == 0) ? boxSmall : boxLarge;
            auto params = ECSqlParams().BindId(1, targetId);
            auto req = ECSqlRequest::MakeRequest(
                "WITH g AS (SELECT Geometry FROM GeomVLib.ElementGeometry(?)) "
                "SELECT iModel_volume(g.Geometry), iModel_surface_area(g.Geometry), "
                "ST_Area(iModel_footprint(g.Geometry)) FROM g ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES",
                params);
            req->SetUsePrimaryConnection(false);
            futures.push_back(mgr.Enqueue(std::move(req)));
            }

        for (int i = 0; i < 16; ++i)
            {
            auto r = futures[i].Get();
            ASSERT_EQ(QueryResponse::Status::Done, r->GetStatus()) << "index " << i << ": " << r->GetError();
            BeJsDocument rows(r->GetAsConst<ECSqlResponse>().asJsonString());
            ASSERT_EQ(1u, rows.size());
            double const expectedVol = (i % 2 == 0) ? 8.0 : 64.0;
            double const expectedArea = (i % 2 == 0) ? 24.0 : 96.0;
            double const expectedFootprintArea = (i % 2 == 0) ? 4.0 : 16.0;
            EXPECT_NEAR(expectedVol, rows[0][0].asDouble(), 1e-6);
            EXPECT_NEAR(expectedArea, rows[0][1].asDouble(), 1e-6);
            EXPECT_NEAR(expectedFootprintArea, rows[0][2].asDouble(), 1e-6);
            }
        });

    ConcurrentQueryMgr::Shutdown(*m_db);

    // 6. Read-only DgnDb (mirrors frontend IModelConnection.createQueryReader -> IModelReadRpcImpl).
    {
    BeFileName const dbPath(m_db->GetDbFileName());
    m_db->CloseDb();
    m_db = nullptr;

    DbResult openStatus = BE_SQLITE_ERROR;
    DgnDbPtr roDb = DgnDb::OpenIModelDb(&openStatus, dbPath, DgnDb::OpenParams(Db::OpenMode::Readonly));
    ASSERT_EQ(BE_SQLITE_OK, openStatus);
    ASSERT_TRUE(roDb.IsValid());

    auto r = runWorker(*roDb,
        "SELECT iModel_volume(Geometry), iModel_surface_area(Geometry) FROM GeomVLib.ElementGeometry(?) "
        "ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES",
        ECSqlParams().BindId(1, boxSmall));
    ASSERT_EQ(QueryResponse::Status::Done, r->GetStatus()) << r->GetError();
    BeJsDocument rows(r->GetAsConst<ECSqlResponse>().asJsonString());
    ASSERT_EQ(1u, rows.size());
    EXPECT_NEAR(8.0, rows[0][0].asDouble(), 1e-6);
    EXPECT_NEAR(24.0, rows[0][1].asDouble(), 1e-6);

    ConcurrentQueryMgr::Shutdown(*roDb);
    roDb->CloseDb();
    }
    }

//---------------------------------------------------------------------------------------
// @bsitest
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, MixedGeneral3dDistanceFunctions)
    {
    SetupSeedProject();
    {
    ECSqlStatement pragmaOn;
    ASSERT_EQ(ECSqlStatus::Success, pragmaOn.Prepare(*m_db, "PRAGMA experimental_features_enabled=true"));
    ASSERT_EQ(BE_SQLITE_ROW, pragmaOn.Step());
    }

    PhysicalModelPtr model = DgnDbTestUtils::InsertPhysicalModel(*m_db, "MixedGeneral3dModel");
    ASSERT_TRUE(model.IsValid());
    DgnCategoryId catId = GetDefaultCategoryId();

    // Closed solid box: [-1,-1,-1]..[1,1,1]
    DgnElementId solidBoxId = InsertSolidBox(*model, catId, DPoint3d::From(0, 0, 0), DPoint3d::From(2, 2, 2), true);

    // Open uncapped cylinder (isSolid = 0) centered at x=4, radius=1, z in [-1,1] -> distance to box x=1 is 2.0
    DgnElementId openCylId;
    {
    ISolidPrimitivePtr openCyl = ISolidPrimitive::CreateDgnCone(
        DgnConeDetail(DPoint3d::From(4, 0, -1), DPoint3d::From(4, 0, 1), 1.0, 1.0, false));
    auto elem = GenericPhysicalObject::Create(*model, catId);
    GeometryBuilderPtr gb = GeometryBuilder::Create(*model, catId, DPoint3d::FromZero());
    ASSERT_TRUE(gb->Append(*openCyl));
    ASSERT_EQ(SUCCESS, gb->Finish(*elem->ToGeometrySourceP()));
    auto inserted = m_db->Elements().Insert(*elem);
    ASSERT_TRUE(inserted.IsValid());
    openCylId = inserted->GetElementId();
    }

    // Mixed element: open cylinder + 3D line segment reaching x=1.5 + TextString annotation -> distance to box x=1 is 0.5
    DgnElementId mixedElemId;
    {
    ISolidPrimitivePtr openCyl = ISolidPrimitive::CreateDgnCone(
        DgnConeDetail(DPoint3d::From(4, 0, -1), DPoint3d::From(4, 0, 1), 1.0, 1.0, false));
    auto line = ICurvePrimitive::CreateLine(DSegment3d::From(1.5, 0, 0, 3.0, 0, 0));
    TextStringStylePtr tsStyle = TextStringStyle::Create();
    tsStyle->SetFont(FontId((uint64_t)1));
    tsStyle->SetSize(DPoint2d::From(0.5, 0.5));
    TextStringPtr ts = TextString::Create(*m_db);
    ts->SetText("BreakerTag");
    ts->SetStyle(*tsStyle);
    ts->SetOrigin(DPoint3d::From(0, 0, 0));

    auto elem = GenericPhysicalObject::Create(*model, catId);
    GeometryBuilderPtr gb = GeometryBuilder::Create(*model, catId, DPoint3d::FromZero());
    ASSERT_TRUE(gb->Append(*openCyl));
    ASSERT_TRUE(gb->Append(*line));
    ASSERT_TRUE(gb->Append(*ts));
    ASSERT_EQ(SUCCESS, gb->Finish(*elem->ToGeometrySourceP()));
    auto inserted = m_db->Elements().Insert(*elem);
    ASSERT_TRUE(inserted.IsValid());
    mixedElemId = inserted->GetElementId();
    }

    // Line completely inside the closed solid box -> distance 0 (solid containment)
    DgnElementId insideLineId = InsertLineElement(*model, catId, DPoint3d::From(-0.2, 0, 0), DPoint3d::From(0.2, 0, 0));

    // Text-only element -> no mathematical 3D geometry -> distance NULL, intersects/dwithin 0
    DgnElementId textOnlyId;
    {
    auto elem = GenericPhysicalObject::Create(*model, catId);
    GeometryBuilderPtr gb = GeometryBuilder::Create(*model, catId, DPoint3d::FromZero());
    TextStringStylePtr tsStyle = TextStringStyle::Create();
    tsStyle->SetFont(FontId((uint64_t)1));
    tsStyle->SetSize(DPoint2d::From(0.5, 0.5));
    TextStringPtr ts = TextString::Create(*m_db);
    ts->SetText("OnlyText");
    ts->SetStyle(*tsStyle);
    ts->SetOrigin(DPoint3d::From(0, 0, 0));
    ASSERT_TRUE(gb->Append(*ts));
    ASSERT_EQ(SUCCESS, gb->Finish(*elem->ToGeometrySourceP()));
    auto inserted = m_db->Elements().Insert(*elem);
    ASSERT_TRUE(inserted.IsValid());
    textOnlyId = inserted->GetElementId();
    }

    m_db->SaveChanges();

    // 1. Capabilities matrix exposes all three functions.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT COUNT(*) FROM GeomVLib.Capabilities('function') "
        "WHERE Name IN ('iModel_3d_distance', 'iModel_3d_intersects', 'iModel_3d_dwithin')"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(3, stmt.GetValueInt(0));
    }

    // 2. Open uncapped cylinder (isSolid = 0) vs closed box: distance ~2.0, intersects=0, dwithin(1.5)=0, dwithin(2.1)=1.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT iModel_is_solid(o.Geometry), "
        "       iModel_3d_distance(b.Geometry, o.Geometry, 0.005), "
        "       iModel_3d_intersects(b.Geometry, o.Geometry, 0.005), "
        "       iModel_3d_dwithin(b.Geometry, o.Geometry, 1.5, 0.005), "
        "       iModel_3d_dwithin(b.Geometry, o.Geometry, 2.1, 0.005) "
        "FROM GeomVLib.ElementGeometry(?) b, GeomVLib.ElementGeometry(?) o"));
    stmt.BindId(1, solidBoxId);
    stmt.BindId(2, openCylId);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(0, stmt.GetValueInt(0));
    EXPECT_NEAR(2.0, stmt.GetValueDouble(1), 0.01);
    EXPECT_EQ(0, stmt.GetValueInt(2));
    EXPECT_EQ(0, stmt.GetValueInt(3));
    EXPECT_EQ(1, stmt.GetValueInt(4));
    }

    // 3. Mixed element (open cylinder + curve + text) vs closed box: closest part is curve at x=1.5 -> distance 0.5.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT iModel_3d_distance(b.Geometry, m.Geometry, 0.005), "
        "       iModel_3d_intersects(b.Geometry, m.Geometry, 0.005), "
        "       iModel_3d_dwithin(b.Geometry, m.Geometry, 0.5, 0.005), "
        "       iModel_3d_dwithin(b.Geometry, m.Geometry, 0.4, 0.005) "
        "FROM GeomVLib.ElementGeometry(?) b, GeomVLib.ElementGeometry(?) m"));
    stmt.BindId(1, solidBoxId);
    stmt.BindId(2, mixedElemId);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_NEAR(0.5, stmt.GetValueDouble(0), 1e-6);
    EXPECT_EQ(0, stmt.GetValueInt(1));
    EXPECT_EQ(1, stmt.GetValueInt(2));
    EXPECT_EQ(0, stmt.GetValueInt(3));
    }

    // 4. Curve contained inside closed solid box -> distance 0, intersects 1.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT iModel_3d_distance(b.Geometry, l.Geometry, 0.005), "
        "       iModel_3d_intersects(b.Geometry, l.Geometry, 0.005) "
        "FROM GeomVLib.ElementGeometry(?) b, GeomVLib.ElementGeometry(?) l"));
    stmt.BindId(1, solidBoxId);
    stmt.BindId(2, insideLineId);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_NEAR(0.0, stmt.GetValueDouble(0), 1e-9);
    EXPECT_EQ(1, stmt.GetValueInt(1));
    }

    // 5. Text-only and EMPTY geometries -> distance NULL, intersects/dwithin 0.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT iModel_3d_distance(b.Geometry, t.Geometry, 0.01), "
        "       iModel_3d_intersects(b.Geometry, t.Geometry, 0.01), "
        "       iModel_3d_dwithin(b.Geometry, t.Geometry, 10.0, 0.01), "
        "       iModel_3d_distance(b.Geometry, iModel_in_frame(ST_GeomFromText('POINT Z EMPTY'), b.FrameId), 0.01), "
        "       iModel_3d_intersects(b.Geometry, iModel_in_frame(ST_GeomFromText('POINT Z EMPTY'), b.FrameId), 0.01) "
        "FROM GeomVLib.ElementGeometry(?) b, GeomVLib.ElementGeometry(?) t"));
    stmt.BindId(1, solidBoxId);
    stmt.BindId(2, textOnlyId);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_TRUE(stmt.IsValueNull(0));
    EXPECT_EQ(0, stmt.GetValueInt(1));
    EXPECT_EQ(0, stmt.GetValueInt(2));
    EXPECT_TRUE(stmt.IsValueNull(3));
    EXPECT_EQ(0, stmt.GetValueInt(4));
    }

    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT iModel_3d_distance(NULL, g.Geometry, 0.01), "
        "       iModel_3d_intersects(g.Geometry, NULL, 0.01), "
        "       iModel_3d_dwithin(g.Geometry, g.Geometry, NULL, 0.01), "
        "       iModel_3d_distance(g.Geometry, g.Geometry, NULL), "
        "       iModel_3d_intersects(g.Geometry, g.Geometry, NULL), "
        "       iModel_3d_dwithin(g.Geometry, g.Geometry, 1.0, NULL) "
        "FROM GeomVLib.ElementGeometry(?) g"));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindId(1, solidBoxId));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    for (int i = 0; i < 6; ++i)
        EXPECT_TRUE(stmt.IsValueNull(i));
    }

    // A text entry has no payload. Retag it as a BRep to exercise restore failure without a kernel.
    {
    ECSqlStatement source;
    ASSERT_EQ(ECSqlStatus::Success, source.Prepare(*m_db, "SELECT Geometry FROM GeomVLib.ElementGeometry(?)"));
    ASSERT_EQ(ECSqlStatus::Success, source.BindId(1, textOnlyId));
    ASSERT_EQ(BE_SQLITE_ROW, source.Step());
    int size = 0;
    auto blob = static_cast<Byte const*>(source.GetValueBlob(0, &size));
    ASSERT_GT(size, 92);
    bvector<Byte> broken(blob, blob + size);
    ASSERT_EQ(11, broken[92]); // First entry after IMGQ header and part/entry counts.
    broken[92] = 10;
    for (Utf8CP sql : {
        "SELECT iModel_3d_distance(?, g.Geometry, 0.01) FROM GeomVLib.ElementGeometry(?) g",
        "SELECT iModel_3d_intersects(?, g.Geometry, 0.01) FROM GeomVLib.ElementGeometry(?) g",
        "SELECT iModel_3d_dwithin(?, g.Geometry, 1.0, 0.01) FROM GeomVLib.ElementGeometry(?) g"})
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db, sql));
        ASSERT_EQ(ECSqlStatus::Success, stmt.BindBlob(1, broken.data(), size, IECSqlBinder::MakeCopy::Yes));
        ASSERT_EQ(ECSqlStatus::Success, stmt.BindId(2, solidBoxId));
        EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step());
        EXPECT_TRUE(m_db->GetLastError().ContainsI("Empty BRep payload"));
        }
    }

    // Warm the scalar LRU, switch tolerances, then ensure a cached mesh cannot bypass the facet budget.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT iModel_3d_distance(g.Geometry, iModel_in_frame(ST_GeomFromText('POINT Z(4.8 0.6 0)'), g.FrameId), ?) "
        "FROM GeomVLib.ElementGeometry(?) g"));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindId(2, openCylId));
    // A unit circle needs 223 chords at 1e-4, below the faceter's default 600-chord cap.
    constexpr double fineTol = 1e-4;
    constexpr double coarseTol = 0.05;
    std::optional<double> coarse;
    for (double tol : {coarseTol, coarseTol, fineTol, coarseTol, fineTol})
        {
        ASSERT_EQ(ECSqlStatus::Success, stmt.BindDouble(1, tol));
        ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
        ASSERT_FALSE(stmt.IsValueNull(0));
        double const distance = stmt.GetValueDouble(0);
        EXPECT_NEAR(0.0, distance, tol + 1e-9);
        if (tol == coarseTol)
            {
            if (!coarse)
                coarse = distance;
            else
                EXPECT_NEAR(*coarse, distance, 1e-9);
            }
        else
            EXPECT_LT(distance, *coarse);
        ASSERT_EQ(ECSqlStatus::Success, stmt.Reset());
        }
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindDouble(1, 1e-12));
    EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step());
    EXPECT_TRUE(m_db->GetLastError().ContainsI("tessellation budget"));
    }

    // Invalid chordTolerance, negative clearance, 2D OGC input, and mismatched frames return errors.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT iModel_3d_distance(b.Geometry, o.Geometry, 0.0) "
        "FROM GeomVLib.ElementGeometry(?) b, GeomVLib.ElementGeometry(?) o"));
    stmt.BindId(1, solidBoxId);
    stmt.BindId(2, openCylId);
    EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step());
    }
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT iModel_3d_dwithin(b.Geometry, o.Geometry, -1.0, 0.01) "
        "FROM GeomVLib.ElementGeometry(?) b, GeomVLib.ElementGeometry(?) o"));
    stmt.BindId(1, solidBoxId);
    stmt.BindId(2, openCylId);
    EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step());
    }
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT iModel_3d_distance(b.Geometry, iModel_in_frame(ST_GeomFromText('POINT(0 0)'), b.FrameId), 0.01) "
        "FROM GeomVLib.ElementGeometry(?) b"));
    stmt.BindId(1, solidBoxId);
    EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step());
    }
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT iModel_3d_distance(b.Geometry, ST_GeomFromText('POINT Z(0 0 0)'), 0.01) "
        "FROM GeomVLib.ElementGeometry(?) b"));
    stmt.BindId(1, solidBoxId);
    EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step());
    }
    }

//---------------------------------------------------------------------------------------
// P1: ST_Centroid (2D OGC centroid: polygon area, holes, line length, points, empty,
// frame/SRID preservation, strict rejection of non-OGC solids).
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, STCentroid2d)
    {
    SetupSeedProject();
    PhysicalModelPtr model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());
    DgnElementId boxId = InsertSolidBox(*model, GetDefaultCategoryId(), DPoint3d::From(1, 1, 1), DPoint3d::From(2, 2, 2));
    ASSERT_TRUE(boxId.IsValid());
    m_db->SaveChanges();

    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);

    // Basic polygon, polygon with asymmetric hole, multipolygon area weighting,
    // linestring length weighting, multipoint average, mixed GeometryCollection (highest dim wins).
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_Distance(ST_Centroid(ST_GeomFromText('POLYGON((0 0, 4 0, 4 2, 0 2, 0 0))')), ST_GeomFromText('POINT(2 1)')),"
        "       ST_Distance(ST_Centroid(ST_GeomFromText('POLYGON((0 0, 4 0, 4 4, 0 4, 0 0), (0 0, 2 0, 2 4, 0 4, 0 0))')), ST_GeomFromText('POINT(3 2)')),"
        "       ST_Distance(ST_Centroid(ST_GeomFromText('LINESTRING(0 0, 2 0, 2 6)')), ST_GeomFromText('POINT(1.75 2.25)')),"
        "       ST_Distance(ST_Centroid(ST_GeomFromText('MULTIPOINT((0 0), (6 0), (6 9))')), ST_GeomFromText('POINT(4 3)')),"
        "       ST_Distance(ST_Centroid(ST_GeomFromText('GEOMETRYCOLLECTION(POINT(100 100), POLYGON((0 0, 2 0, 2 2, 0 2, 0 0)))')), ST_GeomFromText('POINT(1 1)')),"
        "       ST_AsText(ST_Centroid(ST_GeomFromText('POLYGON((0 0, 4 0, 4 2, 0 2, 0 0))')))"
        " FROM BisCore.Subject LIMIT 1"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    // 4x2 rectangle -> (2, 1)
    EXPECT_NEAR(0.0, stmt.GetValueDouble(0), 1e-9);
    // 4x4 square minus left half (0..2 x 0..4) leaves right half (2..4 x 0..4) -> (3, 2)
    EXPECT_NEAR(0.0, stmt.GetValueDouble(1), 1e-9);
    // Line segments: len 2 at mid (1,0) + len 6 at mid (2,3) -> (1.75, 2.25)
    EXPECT_NEAR(0.0, stmt.GetValueDouble(2), 1e-9);
    // MultiPoint average -> (4, 3)
    EXPECT_NEAR(0.0, stmt.GetValueDouble(3), 1e-9);
    // Highest dimension wins: Polygon (1,1) ignores Point(100,100)
    EXPECT_NEAR(0.0, stmt.GetValueDouble(4), 1e-9);
    EXPECT_STREQ("POINT(2 1)", stmt.GetValueText(5));
    }

    // Empty geometry -> POINT EMPTY; NULL -> NULL; frame & SRID preserved.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_IsEmpty(ST_Centroid(ST_GeomFromText('POLYGON EMPTY'))),"
        "       ST_GeometryType(ST_Centroid(ST_GeomFromText('POLYGON EMPTY'))),"
        "       ST_Centroid(NULL),"
        "       ST_SRID(ST_Centroid(ST_GeomFromText('POLYGON((0 0, 2 0, 2 2, 0 2, 0 0))', 4326))),"
        "       ST_Distance(ST_Centroid(iModel_in_frame(ST_GeomFromText('POLYGON((0 0, 2 0, 2 2, 0 2, 0 0))'), 'spatial3d')),"
        "                   iModel_in_frame(ST_GeomFromText('POINT(1 1)'), 'spatial3d'))"
        " FROM BisCore.Subject LIMIT 1"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(1, stmt.GetValueInt(0));
    EXPECT_STREQ("ST_Point", stmt.GetValueText(1));
    EXPECT_TRUE(stmt.IsValueNull(2));
    EXPECT_EQ(4326, stmt.GetValueInt(3));
    EXPECT_NEAR(0.0, stmt.GetValueDouble(4), 1e-9);
    }

    // Strict rejection of non-OGC solid geometry.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_Centroid(g.Geometry) FROM GeomVLib.ElementGeometry(?) g"));
    stmt.BindId(1, boxId);
    EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step());
    }
    }

//---------------------------------------------------------------------------------------
// P1: GeomVLib.Nearest2d (spatial3d ignoring Z + model2d) and pre-limit categoryId /
// classFilter on both Nearest3d and Nearest2d.
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, Nearest2dAndPreLimitFilters)
    {
    SetupSeedProject();
    PhysicalModelPtr model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());

    DgnCategoryId catA = InsertCategory("NearestFilterCatA");
    DgnCategoryId catB = InsertCategory("NearestFilterCatB");
    ASSERT_TRUE(catA.IsValid() && catB.IsValid());

    // Rectangles at varying XY distances and very different Z elevations.
    DgnElementId rCatAClose = InsertRectangleElement(*model, catA, 2, 0, 3, 1, 0.0);    // XY dist from (0,0) = 2, 3D dist = 2
    DgnElementId rCatAHighZ = InsertRectangleElement(*model, catA, 1, 0, 2, 1, 100.0);  // XY dist = 1, 3D dist > 100
    DgnElementId rCatBMid   = InsertRectangleElement(*model, catB, 4, 0, 5, 1, 0.0);    // XY dist = 4, 3D dist = 4
    DgnElementId rCatBFar   = InsertRectangleElement(*model, catB, 8, 0, 9, 1, 0.0);    // XY dist = 8, 3D dist = 8
    DgnElementId boxCatB    = InsertSolidBox(*model, catB, DPoint3d::From(6.5, 0.5, 50.0), DPoint3d::From(1, 1, 1)); // XY dist = 6
    ASSERT_TRUE(rCatAClose.IsValid() && rCatAHighZ.IsValid() && rCatBMid.IsValid() && rCatBFar.IsValid() && boxCatB.IsValid());

    // 2D DrawingModel elements.
    DgnCategoryId drawCatA = DgnDbTestUtils::InsertDrawingCategory(*m_db, "Nearest2dDrawCatA");
    DgnCategoryId drawCatB = DgnDbTestUtils::InsertDrawingCategory(*m_db, "Nearest2dDrawCatB");
    DocumentListModelPtr docList = DgnDbTestUtils::InsertDocumentListModel(*m_db, "Nearest2dDrawList");
    DrawingPtr drawing = DgnDbTestUtils::InsertDrawing(*docList, "Nearest2dDrawing");
    DrawingModelPtr drawingModel = DgnDbTestUtils::InsertDrawingModel(*drawing);
    ASSERT_TRUE(drawingModel.IsValid());
    DgnElementId dCloseA = InsertDrawingRect(*drawingModel, drawCatA, 1, 0, 2, 1); // dist 1
    DgnElementId dMidB   = InsertDrawingRect(*drawingModel, drawCatB, 3, 0, 4, 1); // dist 3
    DgnElementId dFarB   = InsertDrawingRect(*drawingModel, drawCatB, 9, 0, 10, 1); // dist 9
    ASSERT_TRUE(dCloseA.IsValid() && dMidB.IsValid() && dFarB.IsValid());

    m_db->SaveChanges();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);

    // 1. Nearest2d in spatial3d ignores Z (rCatAHighZ at Z=100 is closest in XY!) and supports mixed mode.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ElementId, Distance FROM GeomVLib.Nearest2d("
        "  iModel_in_frame(ST_GeomFromText('POINT(0 0)'), 'spatial3d'), 3, NULL, ?, 0.01)"));
    stmt.BindId(1, model->GetModelId());
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(rCatAHighZ, stmt.GetValueId<DgnElementId>(0));
    EXPECT_NEAR(1.0, stmt.GetValueDouble(1), 1e-6);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(rCatAClose, stmt.GetValueId<DgnElementId>(0));
    EXPECT_NEAR(2.0, stmt.GetValueDouble(1), 1e-6);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(rCatBMid, stmt.GetValueId<DgnElementId>(0));
    EXPECT_NEAR(4.0, stmt.GetValueDouble(1), 1e-6);
    EXPECT_EQ(BE_SQLITE_DONE, stmt.Step());
    }

    // 2. Pre-limit categoryId filter on Nearest2d: requesting k=2 for catB skips closer catA items
    //    and returns BOTH rCatBMid (4.0) and boxCatB (6.0).
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ElementId, Distance FROM GeomVLib.Nearest2d("
        "  iModel_in_frame(ST_GeomFromText('POINT(0 0)'), 'spatial3d'), 2, NULL, ?, 0.01, ?)"));
    stmt.BindId(1, model->GetModelId());
    stmt.BindId(2, catB);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(rCatBMid, stmt.GetValueId<DgnElementId>(0));
    EXPECT_NEAR(4.0, stmt.GetValueDouble(1), 1e-6);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(boxCatB, stmt.GetValueId<DgnElementId>(0));
    EXPECT_NEAR(6.0, stmt.GetValueDouble(1), 1e-6);
    EXPECT_EQ(BE_SQLITE_DONE, stmt.Step());
    }

    // 3. Pre-limit categoryId + polymorphic & ONLY classFilter on Nearest3d.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ElementId, Distance FROM GeomVLib.Nearest3d("
        "  iModel_in_frame(ST_GeomFromText('POINT Z(0 0 0)'), 'spatial3d'), 2, NULL, ?, 0.01, ?, 'BisCore:PhysicalElement')"));
    stmt.BindId(1, model->GetModelId());
    stmt.BindId(2, catB);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(rCatBMid, stmt.GetValueId<DgnElementId>(0));
    EXPECT_NEAR(4.0, stmt.GetValueDouble(1), 1e-6);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(rCatBFar, stmt.GetValueId<DgnElementId>(0));
    EXPECT_NEAR(8.0, stmt.GetValueDouble(1), 1e-6);
    EXPECT_EQ(BE_SQLITE_DONE, stmt.Step());
    }

    // ONLY BisCore:PhysicalElement excludes subclasses (Generic:PhysicalObject -> 0 rows).
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ElementId FROM GeomVLib.Nearest3d("
        "  iModel_in_frame(ST_GeomFromText('POINT Z(0 0 0)'), 'spatial3d'), 5, NULL, ?, 0.01, NULL, 'ONLY BisCore:PhysicalElement')"));
    stmt.BindId(1, model->GetModelId());
    EXPECT_EQ(BE_SQLITE_DONE, stmt.Step());
    }

    // Unknown classFilter produces a deterministic error.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ElementId FROM GeomVLib.Nearest3d("
        "  iModel_in_frame(ST_GeomFromText('POINT Z(0 0 0)'), 'spatial3d'), 5, NULL, ?, 0.01, NULL, 'BisCore:NoSuchClass')"));
    stmt.BindId(1, model->GetModelId());
    EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step());
    }

    // 4. Nearest2d in model2d:<drawingModelId> with pre-limit categoryId filter.
    {
    Utf8PrintfString frameId("model2d:0x%" PRIx64, drawingModel->GetModelId().GetValue());
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ElementId, Distance FROM GeomVLib.Nearest2d("
        "  iModel_in_frame(ST_GeomFromText('POINT(0 0)'), ?), 2, NULL, NULL, NULL, ?)"));
    stmt.BindText(1, frameId.c_str(), IECSqlBinder::MakeCopy::Yes);
    stmt.BindId(2, drawCatB);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(dMidB, stmt.GetValueId<DgnElementId>(0));
    EXPECT_NEAR(3.0, stmt.GetValueDouble(1), 1e-6);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(dFarB, stmt.GetValueId<DgnElementId>(0));
    EXPECT_NEAR(9.0, stmt.GetValueDouble(1), 1e-6);
    EXPECT_EQ(BE_SQLITE_DONE, stmt.Step());
    }
    }

//---------------------------------------------------------------------------------------
// P1: GeomVLib.RayHits (ordered hits, HitPoint, maxHits=1 early exit, inside-solid t=0,
// line/curve hits, pre-limit filters, validation errors).
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, RayHits3d)
    {
    SetupSeedProject();
    PhysicalModelPtr model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());

    DgnCategoryId catWall = InsertCategory("RayCatWall");
    DgnCategoryId catPipe = InsertCategory("RayCatPipe");
    ASSERT_TRUE(catWall.IsValid() && catPipe.IsValid());

    // Three boxes along +X at x=[4..6], x=[10..12], x=[18..20], plus one off-ray box at y=10.
    DgnElementId box1   = InsertSolidBox(*model, catWall, DPoint3d::From(5, 0, 0), DPoint3d::From(2, 2, 2));
    DgnElementId box2   = InsertSolidBox(*model, catPipe, DPoint3d::From(11, 0, 0), DPoint3d::From(2, 2, 2));
    DgnElementId box3   = InsertSolidBox(*model, catWall, DPoint3d::From(19, 0, 0), DPoint3d::From(2, 2, 2));
    DgnElementId boxOff = InsertSolidBox(*model, catWall, DPoint3d::From(8, 10, 0), DPoint3d::From(2, 2, 2));
    DgnElementId lineCrossing = InsertLineElement(*model, catPipe, DPoint3d::From(8, -2, 0), DPoint3d::From(8, 2, 0));
    ASSERT_TRUE(box1.IsValid() && box2.IsValid() && box3.IsValid() && boxOff.IsValid() && lineCrossing.IsValid());

    m_db->SaveChanges();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);

    // 1. All hits along ray (0,0,0) -> (20,0,0): box1 (d=4), lineCrossing (d=8), box2 (d=10), box3 (d=18).
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ElementId, Distance, Fraction, ST_AsText(HitPoint), "
        "       ST_3DDistance(HitPoint, iModel_in_frame(ST_GeomFromText('POINT Z(0 0 0)'), 'spatial3d')) "
        "FROM GeomVLib.RayHits(iModel_in_frame(ST_GeomFromText('LINESTRING Z(0 0 0, 20 0 0)'), 'spatial3d'), 0.01, NULL, NULL, ?)"));
    stmt.BindId(1, model->GetModelId());

    struct Expected { DgnElementId id; double dist; Utf8CP wkt; };
    Expected expected[] = {
        {box1, 4.0, "POINT Z (4 0 0)"},
        {lineCrossing, 8.0, "POINT Z (8 0 0)"},
        {box2, 10.0, "POINT Z (10 0 0)"},
        {box3, 18.0, "POINT Z (18 0 0)"},
    };
    for (Expected const& exp : expected)
        {
        ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
        EXPECT_EQ(exp.id, stmt.GetValueId<DgnElementId>(0));
        EXPECT_NEAR(exp.dist, stmt.GetValueDouble(1), 1e-5);
        EXPECT_NEAR(exp.dist / 20.0, stmt.GetValueDouble(2), 1e-6);
        EXPECT_STREQ(exp.wkt, stmt.GetValueText(3));
        EXPECT_NEAR(exp.dist, stmt.GetValueDouble(4), 1e-5);
        }
    EXPECT_EQ(BE_SQLITE_DONE, stmt.Step());
    }

    // 2. maxHits = 1 with category filter returns only the closest catPipe hit (lineCrossing at d=8).
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ElementId, Distance FROM GeomVLib.RayHits("
        "  iModel_in_frame(ST_GeomFromText('LINESTRING Z(0 0 0, 20 0 0)'), 'spatial3d'), 0.01, 1, NULL, ?, ?)"));
    stmt.BindId(1, model->GetModelId());
    stmt.BindId(2, catPipe);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(lineCrossing, stmt.GetValueId<DgnElementId>(0));
    EXPECT_NEAR(8.0, stmt.GetValueDouble(1), 1e-5);
    EXPECT_EQ(BE_SQLITE_DONE, stmt.Step());
    }

    // 3. Ray starting strictly inside box1 reports Distance = 0, Fraction = 0, HitPoint = origin.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ElementId, Distance, Fraction, ST_AsText(HitPoint) FROM GeomVLib.RayHits("
        "  iModel_in_frame(ST_GeomFromText('LINESTRING Z(5 0 0, 20 0 0)'), 'spatial3d'), 0.01, 1, NULL, ?)"));
    stmt.BindId(1, model->GetModelId());
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(box1, stmt.GetValueId<DgnElementId>(0));
    EXPECT_NEAR(0.0, stmt.GetValueDouble(1), 1e-9);
    EXPECT_NEAR(0.0, stmt.GetValueDouble(2), 1e-9);
    EXPECT_STREQ("POINT Z (5 0 0)", stmt.GetValueText(3));
    EXPECT_EQ(BE_SQLITE_DONE, stmt.Step());
    }

    // 4. Error cases: 3-point linestring, zero-length ray, 2D ray, unframed ray.
    for (Utf8CP wkt : {
        "iModel_in_frame(ST_GeomFromText('LINESTRING Z(0 0 0, 5 0 0, 10 0 0)'), 'spatial3d')",
        "iModel_in_frame(ST_GeomFromText('LINESTRING Z(1 1 1, 1 1 1)'), 'spatial3d')",
        "iModel_in_frame(ST_GeomFromText('LINESTRING(0 0, 10 0)'), 'spatial3d')",
        "ST_GeomFromText('LINESTRING Z(0 0 0, 10 0 0)')"})
        {
        Utf8PrintfString sql("SELECT ElementId FROM GeomVLib.RayHits(%s, 0.01)", wkt);
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db, sql.c_str()));
        EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step());
        }
    }

//---------------------------------------------------------------------------------------
// P1: GeomVLib.Corridor (diagonal pruning, curved centerline stroking, exact Distance /
// Station / Fraction, deterministic ordering, categoryId & classFilter).
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, Corridor3d)
    {
    SetupSeedProject();
    PhysicalModelPtr model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());

    DgnCategoryId catUtility = InsertCategory("CorridorCatUtility");
    DgnCategoryId catSign    = InsertCategory("CorridorCatSign");
    ASSERT_TRUE(catUtility.IsValid() && catSign.IsValid());

    // Diagonal alignment from (0,0,0) -> (100,100,0) (total length = 100*sqrt(2) ~= 141.421356).
    // Place boxes:
    // - nearStart: centered at (10,10,0), size 2x2x2 -> intersects centerline around station ~ 10*sqrt(2) - sqrt(2)
    // - nearMid:   centered at (50,53,0), size 2x2x2 -> perpendicular distance from y=x is (3/sqrt(2) - sqrt(2)) ~= 0.707 (within radius 3)
    // - offCorner: centered at (10,90,0), size 2x2x2 -> inside diagonal's overall AABB [0..100]^2, but ~56m from alignment!
    DgnElementId nearStart = InsertSolidBox(*model, catUtility, DPoint3d::From(10, 10, 0), DPoint3d::From(2, 2, 2));
    DgnElementId nearMid   = InsertSolidBox(*model, catSign,    DPoint3d::From(50, 53, 0), DPoint3d::From(2, 2, 2));
    DgnElementId offCorner = InsertSolidBox(*model, catUtility, DPoint3d::From(10, 90, 0), DPoint3d::From(2, 2, 2));

    // Also insert a curved arc alignment element: quarter circle of radius 10 in XY from (10,0,0) to (0,10,0), center (0,0,0).
    auto arcElem = GenericPhysicalObject::Create(*model, catUtility);
    ASSERT_TRUE(arcElem.IsValid());
    {
    GeometryBuilderPtr gb = GeometryBuilder::Create(*model, catUtility, DPoint3d::FromZero());
    DEllipse3d arc = DEllipse3d::From(0, 0, 0, 10, 0, 0, 0, 10, 0, 0.0, msGeomConst_piOver2);
    ASSERT_TRUE(gb->Append(*ICurvePrimitive::CreateArc(arc)));
    ASSERT_EQ(SUCCESS, gb->Finish(*arcElem->ToGeometrySourceP()));
    }
    auto insertedArc = m_db->Elements().Insert(*arcElem);
    ASSERT_TRUE(insertedArc.IsValid());
    DgnElementId arcElemId = insertedArc->GetElementId();
    // Element right outside midpoint of quarter circle: angle 45 deg is at (7.071, 7.071, 0), station = 5*pi/2 ~= 7.854.
    DgnElementId arcNeighbor = InsertLineElement(*model, catSign, DPoint3d::From(7.0710678, 7.0710678, 1.0), DPoint3d::From(7.0710678, 7.0710678, 2.0));
    ASSERT_TRUE(nearStart.IsValid() && nearMid.IsValid() && offCorner.IsValid() && arcNeighbor.IsValid());

    m_db->SaveChanges();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);

    // 1. Diagonal corridor (radius 3.0): finds arcNeighbor (station 10, d=1), nearStart (station 9*sqrt(2), d=0),
    //    then nearMid (station 51.5*sqrt(2), d=1/sqrt(2)) ordered by Station ASC, and excludes offCorner.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ElementId, Distance, Station, Fraction "
        "FROM GeomVLib.Corridor("
        "  iModel_in_frame(ST_GeomFromText('LINESTRING Z(0 0 0, 100 100 0)'), 'spatial3d'), 3.0, 0.05, ?, ?)"));
    stmt.BindId(1, arcElemId);
    stmt.BindId(2, model->GetModelId());

    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(arcNeighbor, stmt.GetValueId<DgnElementId>(0));
    EXPECT_NEAR(1.0, stmt.GetValueDouble(1), 1e-5);
    EXPECT_NEAR(10.0, stmt.GetValueDouble(2), 1e-4);

    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(nearStart, stmt.GetValueId<DgnElementId>(0));
    EXPECT_NEAR(0.0, stmt.GetValueDouble(1), 1e-6);
    EXPECT_NEAR(9.0 * std::sqrt(2.0), stmt.GetValueDouble(2), 1e-4);
    EXPECT_NEAR(0.09, stmt.GetValueDouble(3), 1e-4);

    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(nearMid, stmt.GetValueId<DgnElementId>(0));
    // Box [49..51]x[52..54]x[-1..1]: closest corner to y=x is (51, 52, 0), distance = 1/sqrt(2), closest pt on y=x is (51.5, 51.5, 0) -> station 51.5*sqrt(2).
    EXPECT_NEAR(1.0 / std::sqrt(2.0), stmt.GetValueDouble(1), 1e-4);
    EXPECT_NEAR(51.5 * std::sqrt(2.0), stmt.GetValueDouble(2), 1e-3);
    EXPECT_NEAR(0.515, stmt.GetValueDouble(3), 1e-4);

    EXPECT_EQ(BE_SQLITE_DONE, stmt.Step());
    }

    // 2. Curved element centerline (arcElemId) stroked at chordTolerance=0.01 finds arcNeighbor at distance 1.0 and station ~ pi*5/2.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT c.ElementId, c.Distance, c.Station, c.Fraction "
        "FROM GeomVLib.ElementGeometry(?) a, "
        "     GeomVLib.Corridor(a.Geometry, 1.5, 0.01, ?, ?, ?) c"));
    stmt.BindId(1, arcElemId);
    stmt.BindId(2, arcElemId);
    stmt.BindId(3, model->GetModelId());
    stmt.BindId(4, catSign);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(arcNeighbor, stmt.GetValueId<DgnElementId>(0));
    EXPECT_NEAR(1.0, stmt.GetValueDouble(1), 0.02);
    EXPECT_NEAR(0.5 * (msGeomConst_piOver2 * 10.0), stmt.GetValueDouble(2), 0.1);
    EXPECT_NEAR(0.5, stmt.GetValueDouble(3), 0.02);
    EXPECT_EQ(BE_SQLITE_DONE, stmt.Step());
    }

    // 3. Validation errors: negative radius, zero chordTolerance, non-line centerline.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ElementId FROM GeomVLib.Corridor("
        "  iModel_in_frame(ST_GeomFromText('LINESTRING Z(0 0 0, 10 0 0)'), 'spatial3d'), -1.0, 0.01)"));
    EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step());
    }
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ElementId FROM GeomVLib.Corridor("
        "  iModel_in_frame(ST_GeomFromText('POINT Z(0 0 0)'), 'spatial3d'), 1.0, 0.01)"));
    EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step());
    }
    }

//---------------------------------------------------------------------------------------
// P2: GeoJSON interchange (ST_GeomFromGeoJSON / ST_AsGeoJSON) and Capabilities entries.
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, P2GeoJsonAndCapabilities)
    {
    SetupSeedProject();
    PhysicalModelPtr model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());
    DgnElementId boxId = InsertSolidBox(*model, GetDefaultCategoryId(), DPoint3d::From(0, 0, 0), DPoint3d::From(2, 2, 2));
    ASSERT_TRUE(boxId.IsValid());
    m_db->SaveChanges();

    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);

    // 1. All 10 P2 functions are registered in GeomVLib.Capabilities as experimental.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT COUNT(*) FROM GeomVLib.Capabilities('function') "
        "WHERE Status = 'experimental' AND Name IN ("
        "  'ST_AsGeoJSON', 'ST_GeomFromGeoJSON', 'ST_ConvexHull', "
        "  'ST_LineLocatePoint', 'ST_LineInterpolatePoint', "
        "  'ST_Intersection', 'ST_Difference', 'ST_Union', 'ST_Buffer', 'ST_Transform'"
        ")"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(10, stmt.GetValueInt(0));
    }

    // 2. Default SRID=4326, custom SRID override, and round-trip across all 7 OGC geometry types (2D & 3D).
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_SRID(ST_GeomFromGeoJSON('{\"type\":\"Point\",\"coordinates\":[-75.5,40.1]}')),"
        "       ST_SRID(ST_GeomFromGeoJSON('{\"type\":\"Point\",\"coordinates\":[10,20]}', 3857)),"
        "       ST_CoordDim(ST_GeomFromGeoJSON('{\"type\":\"Point\",\"coordinates\":[1,2,3]}')),"
        "       ST_AsText(ST_GeomFromGeoJSON('{\"type\":\"Point\",\"coordinates\":[1,2,3]}')),"
        "       ST_AsText(ST_GeomFromGeoJSON(ST_AsGeoJSON(ST_GeomFromText('LINESTRING(0 0, 5 5, 10 0)')))),"
        "       ST_Area(ST_GeomFromGeoJSON('{\"type\":\"Polygon\",\"coordinates\":[[[0,0],[10,0],[10,10],[0,10],[0,0]],[[2,2],[4,2],[4,4],[2,4],[2,2]]]}')),"
        "       ST_GeometryType(ST_GeomFromGeoJSON(ST_AsGeoJSON(ST_GeomFromText('MULTIPOINT((0 0),(3 4))')))),"
        "       ST_Length(ST_GeomFromGeoJSON(ST_AsGeoJSON(ST_GeomFromText('MULTILINESTRING((0 0, 3 0),(0 4, 0 8))')))),"
        "       ST_Area(ST_GeomFromGeoJSON(ST_AsGeoJSON(ST_GeomFromText('MULTIPOLYGON(((0 0,2 0,2 2,0 2,0 0)),((5 5,8 5,8 8,5 8,5 5)))')))),"
        "       ST_GeometryType(ST_GeomFromGeoJSON(ST_AsGeoJSON(ST_GeomFromText('GEOMETRYCOLLECTION(POINT(1 2),LINESTRING(0 0,4 0))'))))"
        " FROM BisCore.Subject LIMIT 1"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(4326, stmt.GetValueInt(0));
    EXPECT_EQ(3857, stmt.GetValueInt(1));
    EXPECT_EQ(3, stmt.GetValueInt(2));
    EXPECT_STREQ("POINT Z (1 2 3)", stmt.GetValueText(3));
    EXPECT_STREQ("LINESTRING(0 0,5 5,10 0)", stmt.GetValueText(4));
    EXPECT_NEAR(96.0, stmt.GetValueDouble(5), 1e-9);
    EXPECT_STREQ("ST_MultiPoint", stmt.GetValueText(6));
    EXPECT_NEAR(7.0, stmt.GetValueDouble(7), 1e-9);
    EXPECT_NEAR(13.0, stmt.GetValueDouble(8), 1e-9);
    EXPECT_STREQ("ST_GeometryCollection", stmt.GetValueText(9));
    }

    // 3. Empty geometries round-trip & NULL propagation.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_IsEmpty(ST_GeomFromGeoJSON(ST_AsGeoJSON(ST_GeomFromText('POINT EMPTY')))),"
        "       ST_IsEmpty(ST_GeomFromGeoJSON(ST_AsGeoJSON(ST_GeomFromText('POLYGON EMPTY')))),"
        "       ST_IsEmpty(ST_GeomFromGeoJSON(ST_AsGeoJSON(ST_GeomFromText('GEOMETRYCOLLECTION EMPTY')))),"
        "       ST_AsGeoJSON(NULL),"
        "       ST_GeomFromGeoJSON(NULL),"
        "       ST_GeomFromGeoJSON('{\"type\":\"Point\",\"coordinates\":[0,0]}', NULL)"
        " FROM BisCore.Subject LIMIT 1"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(1, stmt.GetValueInt(0));
    EXPECT_EQ(1, stmt.GetValueInt(1));
    EXPECT_EQ(1, stmt.GetValueInt(2));
    EXPECT_TRUE(stmt.IsValueNull(3));
    EXPECT_TRUE(stmt.IsValueNull(4));
    EXPECT_TRUE(stmt.IsValueNull(5));
    }

    // 4. Validation errors: Feature, FeatureCollection, malformed JSON, mixed 2D/3D, unclosed ring, non-OGC native solid.
    Utf8CP badGeoJsonSql[] =
        {
        "SELECT ST_GeomFromGeoJSON('{\"type\":\"Feature\",\"geometry\":{\"type\":\"Point\",\"coordinates\":[0,0]}}') FROM BisCore.Subject LIMIT 1",
        "SELECT ST_GeomFromGeoJSON('{\"type\":\"FeatureCollection\",\"features\":[]}') FROM BisCore.Subject LIMIT 1",
        "SELECT ST_GeomFromGeoJSON('{not json') FROM BisCore.Subject LIMIT 1",
        "SELECT ST_GeomFromGeoJSON('{\"type\":\"LineString\",\"coordinates\":[[0,0],[1,1,2]]}') FROM BisCore.Subject LIMIT 1",
        "SELECT ST_GeomFromGeoJSON('{\"type\":\"Polygon\",\"coordinates\":[[[0,0],[1,0],[1,1],[0,1]]]}') FROM BisCore.Subject LIMIT 1",
        "SELECT ST_GeomFromGeoJSON('{\"type\":\"Point\",\"coordinates\":[0,0]}', -1) FROM BisCore.Subject LIMIT 1",
        };
    for (Utf8CP sql : badGeoJsonSql)
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db, sql)) << sql;
        EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step()) << sql;
        }
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db, "SELECT ST_AsGeoJSON(g.Geometry) FROM GeomVLib.ElementGeometry(?) g"));
    stmt.BindId(1, boxId);
    EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step());
    }
    }

//---------------------------------------------------------------------------------------
// P2: ST_ConvexHull, ST_LineLocatePoint, ST_LineInterpolatePoint.
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, P2ConvexHullAndLinearReferencing)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);

    // 1. ST_ConvexHull: concave L-polygon -> square hull, collinear -> LineString, single point -> Point, empty -> empty,
    //    State Plane precision & frame/SRID preservation.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_GeometryType(ST_ConvexHull(ST_GeomFromText('POLYGON((0 0, 4 0, 4 1, 1 1, 1 4, 0 4, 0 0))'))),"
        "       ST_Area(ST_ConvexHull(ST_GeomFromText('POLYGON((0 0, 4 0, 4 1, 1 1, 1 4, 0 4, 0 0))'))),"
        "       ST_GeometryType(ST_ConvexHull(ST_GeomFromText('MULTIPOINT((0 0),(2 2),(5 5))'))),"
        "       ST_Length(ST_ConvexHull(ST_GeomFromText('MULTIPOINT((0 0),(2 2),(5 5))'))),"
        "       ST_GeometryType(ST_ConvexHull(ST_GeomFromText('POINT(3 4)'))),"
        "       ST_IsEmpty(ST_ConvexHull(ST_GeomFromText('POINT EMPTY'))),"
        "       ST_SRID(ST_ConvexHull(ST_GeomFromText('MULTIPOINT((0 0),(10 0),(5 5))', 3857))),"
        "       ST_Area(ST_ConvexHull(ST_GeomFromText('MULTIPOINT((2500000 5500000),(2500010 5500000),(2500005 5500002),(2500000 5500010),(2500010 5500010))')))"
        " FROM BisCore.Subject LIMIT 1"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    // L-shape hull vertices: (0,0), (4,0), (4,1), (1,4), (0,4) -> 16 - 0.5*3*3 = 11.5
    EXPECT_STREQ("ST_Polygon", stmt.GetValueText(0));
    EXPECT_NEAR(11.5, stmt.GetValueDouble(1), 1e-9);
    EXPECT_STREQ("ST_LineString", stmt.GetValueText(2));
    EXPECT_NEAR(std::sqrt(50.0), stmt.GetValueDouble(3), 1e-9);
    EXPECT_STREQ("ST_Point", stmt.GetValueText(4));
    EXPECT_EQ(1, stmt.GetValueInt(5));
    EXPECT_EQ(3857, stmt.GetValueInt(6));
    EXPECT_NEAR(100.0, stmt.GetValueDouble(7), 1e-6);
    }

    // 2. ST_LineLocatePoint & ST_LineInterpolatePoint (2D & 3D, off-line projection, clamping, degenerate line, empty/NULL).
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_LineLocatePoint(ST_GeomFromText('LINESTRING(0 0, 10 0, 10 10)'), ST_GeomFromText('POINT(0 0)')),"
        "       ST_LineLocatePoint(ST_GeomFromText('LINESTRING(0 0, 10 0, 10 10)'), ST_GeomFromText('POINT(5 3)')),"
        "       ST_LineLocatePoint(ST_GeomFromText('LINESTRING(0 0, 10 0, 10 10)'), ST_GeomFromText('POINT(10 0)')),"
        "       ST_LineLocatePoint(ST_GeomFromText('LINESTRING(0 0, 10 0, 10 10)'), ST_GeomFromText('POINT(15 5)')),"
        "       ST_LineLocatePoint(ST_GeomFromText('LINESTRING(0 0, 10 0, 10 10)'), ST_GeomFromText('POINT(10 20)')),"
        "       ST_LineLocatePoint(ST_GeomFromText('LINESTRING(5 5, 5 5)'), ST_GeomFromText('POINT(9 9)')),"
        "       ST_LineLocatePoint(ST_GeomFromText('LINESTRING EMPTY'), ST_GeomFromText('POINT(0 0)')),"
        "       ST_AsText(ST_LineInterpolatePoint(ST_GeomFromText('LINESTRING(0 0, 10 0, 10 10)'), 0.25)),"
        "       ST_AsText(ST_LineInterpolatePoint(ST_GeomFromText('LINESTRING Z(0 0 0, 10 0 10, 10 10 30)'), 0.75)),"
        "       ST_CoordDim(ST_LineInterpolatePoint(ST_GeomFromText('LINESTRING Z(0 0 0, 10 0 10)'), 0.5)),"
        "       ST_IsEmpty(ST_LineInterpolatePoint(ST_GeomFromText('LINESTRING EMPTY'), 0.5))"
        " FROM BisCore.Subject LIMIT 1"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_NEAR(0.0, stmt.GetValueDouble(0), 1e-9);
    EXPECT_NEAR(0.25, stmt.GetValueDouble(1), 1e-9);
    EXPECT_NEAR(0.5, stmt.GetValueDouble(2), 1e-9);
    EXPECT_NEAR(0.75, stmt.GetValueDouble(3), 1e-9);
    EXPECT_NEAR(1.0, stmt.GetValueDouble(4), 1e-9);
    EXPECT_NEAR(0.0, stmt.GetValueDouble(5), 1e-9);
    EXPECT_TRUE(stmt.IsValueNull(6));
    EXPECT_STREQ("POINT(5 0)", stmt.GetValueText(7));
    EXPECT_STREQ("POINT Z (10 5 20)", stmt.GetValueText(8));
    EXPECT_EQ(3, stmt.GetValueInt(9));
    EXPECT_EQ(1, stmt.GetValueInt(10));
    }

    // 3. Validation errors: out-of-range fraction, wrong geometry types, frame mismatch.
    Utf8CP badLinearSql[] =
        {
        "SELECT ST_LineInterpolatePoint(ST_GeomFromText('LINESTRING(0 0, 10 0)'), -0.1) FROM BisCore.Subject LIMIT 1",
        "SELECT ST_LineInterpolatePoint(ST_GeomFromText('LINESTRING(0 0, 10 0)'), 1.1) FROM BisCore.Subject LIMIT 1",
        "SELECT ST_LineInterpolatePoint(ST_GeomFromText('POINT(0 0)'), 0.5) FROM BisCore.Subject LIMIT 1",
        "SELECT ST_LineLocatePoint(ST_GeomFromText('POINT(0 0)'), ST_GeomFromText('POINT(1 1)')) FROM BisCore.Subject LIMIT 1",
        "SELECT ST_LineLocatePoint(ST_GeomFromText('LINESTRING(0 0, 10 0)'), ST_GeomFromText('LINESTRING(0 0, 1 0)')) FROM BisCore.Subject LIMIT 1",
        "SELECT ST_LineLocatePoint(ST_GeomFromText('LINESTRING(0 0, 10 0)', 4326), ST_GeomFromText('POINT(5 0)', 3857)) FROM BisCore.Subject LIMIT 1",
        };
    for (Utf8CP sql : badLinearSql)
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db, sql)) << sql;
        EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step()) << sql;
        }
    }

//---------------------------------------------------------------------------------------
// P2: 2D OGC Set Operations (ST_Intersection, ST_Difference, ST_Union).
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, P2SetOperations2d)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);

    // Retain input order and the first representative, even for vertical point sets.
    {
    Utf8String points("MULTIPOINT((0 2),(0 0),(0 1)");
    for (int i = 3; i < 40; ++i)
        points.append(Utf8PrintfString(",(0 %d)", i));
    points.append(",(0 1),(0 2))");
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_AsText(ST_Intersection(ST_GeomFromText(:pts), ST_GeomFromText('MULTIPOINT((0 1),(0 2))'))),"
        "       ST_AsText(ST_Difference(ST_GeomFromText('MULTIPOINT((0 2),(0 41))'), ST_GeomFromText(:pts))),"
        "       iModel_entry_count(ST_Union(ST_GeomFromText(:pts), ST_GeomFromText('POINT(0 1)')))"
        " FROM BisCore.Subject LIMIT 1"));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindText(1, points.c_str(), IECSqlBinder::MakeCopy::Yes));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step()) << m_db->GetLastError().c_str();
    EXPECT_STREQ("MULTIPOINT((0 2),(0 1))", stmt.GetValueText(0));
    EXPECT_STREQ("POINT(0 41)", stmt.GetValueText(1));
    EXPECT_EQ(40, stmt.GetValueInt(2));
    }

    // 1. Overlapping squares [0,4]x[0,4] and [2,6]x[2,6]: Area(A)=16, Area(B)=16, Inter=4, Diff=12, Union=28.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_Area(ST_Intersection(ST_GeomFromText('POLYGON((0 0,4 0,4 4,0 4,0 0))'), ST_GeomFromText('POLYGON((2 2,6 2,6 6,2 6,2 2))'))),"
        "       ST_Area(ST_Difference(ST_GeomFromText('POLYGON((0 0,4 0,4 4,0 4,0 0))'), ST_GeomFromText('POLYGON((2 2,6 2,6 6,2 6,2 2))'))),"
        "       ST_Area(ST_Union(ST_GeomFromText('POLYGON((0 0,4 0,4 4,0 4,0 0))'), ST_GeomFromText('POLYGON((2 2,6 2,6 6,2 6,2 2))'))),"
        // Disjoint squares -> Intersection EMPTY, Union MultiPolygon with area 8
        "       ST_IsEmpty(ST_Intersection(ST_GeomFromText('POLYGON((0 0,2 0,2 2,0 2,0 0))'), ST_GeomFromText('POLYGON((5 5,7 5,7 7,5 7,5 5))'))),"
        "       ST_GeometryType(ST_Union(ST_GeomFromText('POLYGON((0 0,2 0,2 2,0 2,0 0))'), ST_GeomFromText('POLYGON((5 5,7 5,7 7,5 7,5 5))'))),"
        "       ST_Area(ST_Union(ST_GeomFromText('POLYGON((0 0,2 0,2 2,0 2,0 0))'), ST_GeomFromText('POLYGON((5 5,7 5,7 7,5 7,5 5))')))"
        " FROM BisCore.Subject LIMIT 1"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_NEAR(4.0, stmt.GetValueDouble(0), 1e-9);
    EXPECT_NEAR(12.0, stmt.GetValueDouble(1), 1e-9);
    EXPECT_NEAR(28.0, stmt.GetValueDouble(2), 1e-9);
    EXPECT_EQ(1, stmt.GetValueInt(3));
    EXPECT_STREQ("ST_MultiPolygon", stmt.GetValueText(4));
    EXPECT_NEAR(8.0, stmt.GetValueDouble(5), 1e-9);
    }

    // 2. Boundary-touching polygons: shared edge -> LineString (len 4); shared corner -> Point.
    //    Hole creation (Difference) and hole filling (Union).
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_GeometryType(ST_Intersection(ST_GeomFromText('POLYGON((0 0,4 0,4 4,0 4,0 0))'), ST_GeomFromText('POLYGON((4 0,8 0,8 4,4 4,4 0))'))),"
        "       ST_Length(ST_Intersection(ST_GeomFromText('POLYGON((0 0,4 0,4 4,0 4,0 0))'), ST_GeomFromText('POLYGON((4 0,8 0,8 4,4 4,4 0))'))),"
        "       ST_GeometryType(ST_Intersection(ST_GeomFromText('POLYGON((0 0,4 0,4 4,0 4,0 0))'), ST_GeomFromText('POLYGON((4 4,8 4,8 8,4 8,4 4))'))),"
        "       ST_Distance(ST_Intersection(ST_GeomFromText('POLYGON((0 0,4 0,4 4,0 4,0 0))'), ST_GeomFromText('POLYGON((4 4,8 4,8 8,4 8,4 4))')), ST_GeomFromText('POINT(4 4)')),"
        "       ST_Area(ST_Difference(ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0))'), ST_GeomFromText('POLYGON((3 3,7 3,7 7,3 7,3 3))'))),"
        "       ST_Area(ST_Union(ST_Difference(ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0))'), ST_GeomFromText('POLYGON((3 3,7 3,7 7,3 7,3 3))')), ST_GeomFromText('POLYGON((3 3,7 3,7 7,3 7,3 3))')))"
        " FROM BisCore.Subject LIMIT 1"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_STREQ("ST_LineString", stmt.GetValueText(0));
    EXPECT_NEAR(4.0, stmt.GetValueDouble(1), 1e-9);
    EXPECT_STREQ("ST_Point", stmt.GetValueText(2));
    EXPECT_NEAR(0.0, stmt.GetValueDouble(3), 1e-9);
    EXPECT_NEAR(84.0, stmt.GetValueDouble(4), 1e-9);
    EXPECT_NEAR(100.0, stmt.GetValueDouble(5), 1e-9);
    }

    // 3. Lower-dimension mixes (Line x Polygon, Line x Line crossing & overlap, Point x Polygon) + State Plane precision.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_Length(ST_Intersection(ST_GeomFromText('LINESTRING(-5 5, 15 5)'), ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0))'))),"
        "       ST_Length(ST_Difference(ST_GeomFromText('LINESTRING(-5 5, 15 5)'), ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0))'))),"
        "       ST_Distance(ST_Intersection(ST_GeomFromText('LINESTRING(0 0, 10 10)'), ST_GeomFromText('LINESTRING(0 10, 10 0)')), ST_GeomFromText('POINT(5 5)')),"
        "       ST_Length(ST_Intersection(ST_GeomFromText('LINESTRING(0 0, 10 0)'), ST_GeomFromText('LINESTRING(4 0, 14 0)'))),"
        "       ST_IsEmpty(ST_Difference(ST_GeomFromText('POINT(5 5)'), ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0))'))),"
        "       ST_Area(ST_Intersection("
        "         ST_GeomFromText('POLYGON((2500000 5500000, 2500010 5500000, 2500010 5500010, 2500000 5500010, 2500000 5500000))'),"
        "         ST_GeomFromText('POLYGON((2500005 5500005, 2500015 5500005, 2500015 5500015, 2500005 5500015, 2500005 5500005))')))"
        " FROM BisCore.Subject LIMIT 1"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_NEAR(10.0, stmt.GetValueDouble(0), 1e-6);
    EXPECT_NEAR(10.0, stmt.GetValueDouble(1), 1e-6);
    EXPECT_NEAR(0.0, stmt.GetValueDouble(2), 1e-9);
    EXPECT_NEAR(6.0, stmt.GetValueDouble(3), 1e-9);
    EXPECT_EQ(1, stmt.GetValueInt(4));
    EXPECT_NEAR(25.0, stmt.GetValueDouble(5), 1e-6);
    }

    // 3b. 2-mask VuSet edge cases: identical polygons and polygon-with-hole covered by coincident-outer polygon.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_Area(ST_Intersection(ST_GeomFromText('POLYGON((0 0,4 0,4 4,0 4,0 0))'), ST_GeomFromText('POLYGON((0 0,4 0,4 4,0 4,0 0))'))),"
        "       ST_IsEmpty(ST_Difference(ST_GeomFromText('POLYGON((0 0,4 0,4 4,0 4,0 0))'), ST_GeomFromText('POLYGON((0 0,4 0,4 4,0 4,0 0))'))),"
        "       ST_Area(ST_Union(ST_GeomFromText('POLYGON((0 0,4 0,4 4,0 4,0 0))'), ST_GeomFromText('POLYGON((0 0,4 0,4 4,0 4,0 0))'))),"
        "       ST_Area(ST_Union(ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0),(2 2,8 2,8 8,2 8,2 2))'), ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0))'))),"
        "       ST_Contains(ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0))'), ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0),(2 2,8 2,8 8,2 8,2 2))'))"
        " FROM BisCore.Subject LIMIT 1"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_NEAR(16.0, stmt.GetValueDouble(0), 1e-9);
    EXPECT_EQ(1, stmt.GetValueInt(1));
    EXPECT_NEAR(16.0, stmt.GetValueDouble(2), 1e-9);
    EXPECT_NEAR(100.0, stmt.GetValueDouble(3), 1e-9);
    EXPECT_EQ(1, stmt.GetValueInt(4));
    }

    // 4. Frame mismatch errors.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_Union(ST_GeomFromText('POINT(0 0)', 4326), ST_GeomFromText('POINT(1 1)', 3857)) FROM BisCore.Subject LIMIT 1"));
    EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step());
    }
    }

//---------------------------------------------------------------------------------------
// P2: ST_Buffer (2D rounded-cap/rounded-join buffer, positive & negative, chordTolerance).
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, P2Buffer2d)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);

    // 1. Point buffer, LineString stadium buffer, Polygon positive expansion, negative erosion, excessive erosion -> EMPTY.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_Area(ST_Buffer(ST_GeomFromText('POINT(0 0)'), 5.0)),"
        "       ST_Area(ST_Buffer(ST_GeomFromText('POINT(0 0)'), 5.0, 0.001)),"
        "       ST_Area(ST_Buffer(ST_GeomFromText('LINESTRING(0 0, 10 0)'), 2.0)),"
        "       ST_Area(ST_Buffer(ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0))'), 1.0)),"
        "       ST_Area(ST_Buffer(ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0))'), -1.0)),"
        "       ST_IsEmpty(ST_Buffer(ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0))'), -6.0)),"
        // Polygon with hole: 10x10 minus 4x4 (area 84); positive buffer +0.5 shrinks hole to 3x3 (area 9) and expands outer to 100+20+0.25*pi
        "       ST_Area(ST_Buffer(ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0),(3 3,7 3,7 7,3 7,3 3))'), 0.5)),"
        // Negative buffer -0.5 shrinks outer to 9x9 (81) and expands hole to 5x5 (25) with rounded corners? No, expanding hole = union with B(dHole, 0.5) => 16 + 8 + 0.25*pi = 24 + 0.25*pi => 81 - (24 + 0.25*pi)
        "       ST_Area(ST_Buffer(ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0),(3 3,7 3,7 7,3 7,3 3))'), -0.5)),"
        "       ST_Area(ST_Buffer(ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0))'), 0.0)),"
        "       ST_IsEmpty(ST_Buffer(ST_GeomFromText('POINT(0 0)'), 0.0))"
        " FROM BisCore.Subject LIMIT 1"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    double const pi = msGeomConst_pi;
    double const circleAreaDefault = stmt.GetValueDouble(0);
    double const circleAreaFine = stmt.GetValueDouble(1);
    EXPECT_NEAR(25.0 * pi, circleAreaDefault, 0.6);
    EXPECT_NEAR(25.0 * pi, circleAreaFine, 0.05);
    EXPECT_LT(std::abs(circleAreaFine - 25.0 * pi), std::abs(circleAreaDefault - 25.0 * pi));
    // Stadium: 2 * 2 * 10 + pi * 4 = 40 + 4*pi
    EXPECT_NEAR(40.0 + 4.0 * pi, stmt.GetValueDouble(2), 0.25);
    // Rounded square: 100 + 40*1 + pi*1
    EXPECT_NEAR(140.0 + pi, stmt.GetValueDouble(3), 0.15);
    // Eroded square: 8 * 8 = 64
    EXPECT_NEAR(64.0, stmt.GetValueDouble(4), 1e-4);
    EXPECT_EQ(1, stmt.GetValueInt(5));
    // Outer +0.5 (100 + 20 + 0.25*pi) minus shrunk hole 3x3 (9) = 111 + 0.25*pi
    EXPECT_NEAR(111.0 + 0.25 * pi, stmt.GetValueDouble(6), 0.15);
    // Outer -0.5 (81) minus expanded hole (16 + 8 + 0.25*pi) = 57 - 0.25*pi
    EXPECT_NEAR(57.0 - 0.25 * pi, stmt.GetValueDouble(7), 0.15);
    EXPECT_NEAR(100.0, stmt.GetValueDouble(8), 1e-9);
    EXPECT_EQ(1, stmt.GetValueInt(9));
    }

    // 2. Real-world stress regressions: collinear subdivided polygon (State Plane coords), tiny annulus,
    //    non-convex L-shape (+ and -), and multi-segment LineString with 90-degree bend.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        // Collinear-subdivided 0.18m x 0.09m flange at State Plane coordinates (formerly hung RG AreaUnion)
        "SELECT ST_Area(ST_Buffer(ST_GeomFromText("
        "         'POLYGON((255703.648521771 5366089.10280566,255703.636988075 5366089.08380764,"
        "                   255703.625454379 5366089.06480963,255703.617011127 5366089.05090212,"
        "                   255703.613920682 5366089.04581162,255703.77108763 5366088.95039554,"
        "                   255703.774178075 5366088.95548604,255703.782621326 5366088.96939355,"
        "                   255703.794155023 5366088.98839156,255703.805688719 5366089.00738958,"
        "                   255703.814131971 5366089.02129709,255703.817222416 5366089.02638759,"
        "                   255703.660055468 5366089.12180367,255703.656965023 5366089.11671317,"
        "                   255703.648521771 5366089.10280566))'), 1.0)),"
        // Tiny 4cm annulus buffered by +1.0m (hole completely closes) and eroded by -0.1m (EMPTY)
        "       ST_Area(ST_Buffer(ST_GeomFromText("
        "         'POLYGON((0.02 0,0 0.02,-0.02 0,0 -0.02,0.02 0),(0.01 0,0 -0.01,-0.01 0,0 0.01,0.01 0))'), 1.0)),"
        "       ST_IsEmpty(ST_Buffer(ST_GeomFromText("
        "         'POLYGON((0.02 0,0 0.02,-0.02 0,0 -0.02,0.02 0),(0.01 0,0 -0.01,-0.01 0,0 0.01,0.01 0))'), -0.1)),"
        // Non-convex L-shape [0..10]x[0..4] U [0..4]x[4..10] (area = 40 + 24 = 64):
        //   +1.0m buffer: original 64 + outer strips (40 - 2*1? exact: 64 + 10+4+6+6+4+10? Wait: concave corner overlaps 1x1!)
        //   exact area(+1): 64 + (10+4+6+6+4+10)*1 - 1 + (5/4)*pi = 103 + 1.25*pi
        //   exact area(-1): [1..9]x[1..3] (16) + [1..3]x[3..9] (12) + ([3..4]x[3..4] \ QuarterDisk((4,4),1)) (1 - pi/4) = 29 - pi/4
        "       ST_Area(ST_Buffer(ST_GeomFromText('POLYGON((0 0,10 0,10 4,4 4,4 10,0 10,0 0))'), 1.0)),"
        "       ST_Area(ST_Buffer(ST_GeomFromText('POLYGON((0 0,10 0,10 4,4 4,4 10,0 10,0 0))'), -1.0)),"
        // Multi-segment L-shaped LineString (0,0)->(10,0)->(10,10) buffered by +1.0:
        //   two 10x2 strips (40) - overlap at inside corner (1) + 2 end semicircles (pi) + 1 outer quarter circle (pi/4) = 39 + 1.25*pi
        "       ST_Area(ST_Buffer(ST_GeomFromText('LINESTRING(0 0, 10 0, 10 10)'), 1.0))"
        " FROM BisCore.Subject LIMIT 1"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    double const pi = msGeomConst_pi;
    // 0.184m x 0.089m rectangle buffered by 1.0m: area ~ 0.0163 + 2*(0.184+0.089)*1 + pi*1 ~ 3.70
    EXPECT_NEAR(3.70, stmt.GetValueDouble(0), 0.1);
    EXPECT_NEAR(pi + 0.08 * std::sqrt(2.0), stmt.GetValueDouble(1), 0.1);
    EXPECT_EQ(1, stmt.GetValueInt(2));
    EXPECT_NEAR(103.0 + 1.25 * pi, stmt.GetValueDouble(3), 0.2);
    EXPECT_NEAR(29.0 - 0.25 * pi, stmt.GetValueDouble(4), 0.05);
    EXPECT_NEAR(39.0 + 1.25 * pi, stmt.GetValueDouble(5), 0.2);
    }

    // 3. Invalid chordTolerance <= 0 errors; NULL propagates.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_Buffer(ST_GeomFromText('POINT(0 0)'), 1.0, 0.0) FROM BisCore.Subject LIMIT 1"));
    EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step());
    }
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_Buffer(ST_GeomFromText('POINT(0 0)'), NULL) FROM BisCore.Subject LIMIT 1"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_TRUE(stmt.IsValueNull(0));
    }
    }

//---------------------------------------------------------------------------------------
// P2: ST_Transform (EPSG <-> EPSG and 'spatial3d' <-> EPSG, including ConcurrentQuery).
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, P2TransformAndConcurrentQuery)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);

    // 1. Un-georeferenced iModel errors when transforming to/from 'spatial3d'.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_Transform(ST_GeomFromText('POINT(-75.6 40.0)', 4326), 'spatial3d') FROM BisCore.Subject LIMIT 1"));
    EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step());
    }

    // 2. EPSG:4326 <-> EPSG:3857 round-trip (Point, LineString, Polygon).
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_SRID(ST_Transform(ST_GeomFromText('POINT(-75.6 40.0)', 4326), 3857)),"
        "       ST_Distance(ST_Transform(ST_GeomFromText('POINT(-75.6 40.0)', 4326), 3857),"
        "                   ST_GeomFromText('POINT(-8415753.204 4865942.279)', 3857)),"
        "       ST_Distance(ST_Transform(ST_Transform(ST_GeomFromText('POINT(-75.6 40.0)', 4326), 3857), 4326),"
        "                   ST_GeomFromText('POINT(-75.6 40.0)', 4326)),"
        "       ST_GeometryType(ST_Transform(ST_GeomFromText('POLYGON((-75.61 40.00,-75.59 40.00,-75.59 40.02,-75.61 40.02,-75.61 40.00))', 4326), 3857))"
        " FROM BisCore.Subject LIMIT 1"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(3857, stmt.GetValueInt(0));
    EXPECT_LT(stmt.GetValueDouble(1), 1.0); // within 1m of reference Web Mercator coords
    EXPECT_LT(stmt.GetValueDouble(2), 1e-7); // round-trip degree precision
    EXPECT_STREQ("ST_Polygon", stmt.GetValueText(3));
    }

    // 3. Configure a real GCS (UTM84-18N) + project origin on the iModel, insert a spatial element,
    //    and verify 'spatial3d' <-> EPSG:4326 round-trip & GeoJSON polygon query against the element.
    GeoCoordinates::BaseGCSPtr utm18n = GeoCoordinates::BaseGCS::CreateGCS("UTM84-18N");
    ASSERT_TRUE(utm18n.IsValid() && utm18n->IsValid());
    m_db->GeoLocation().SetGCS(utm18n.get());
    // Cartesian = UOR - GlobalOrigin, so negative GlobalOrigin places spatial (0,0,0) at UTM (450000, 4430000, 100).
    m_db->GeoLocation().SetGlobalOrigin(DPoint3d::From(-450000.0, -4430000.0, -100.0));
    m_db->GeoLocation().Save();

    PhysicalModelPtr model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());
    // Box centered at spatial (10, 20, 5) -> UTM (450010, 4430020, 105)
    DgnElementId boxId = InsertSolidBox(*model, GetDefaultCategoryId(), DPoint3d::From(10, 20, 5), DPoint3d::From(4, 4, 4));
    ASSERT_TRUE(boxId.IsValid());
    m_db->SaveChanges();

    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_SRID(ST_Transform(iModel_in_frame(ST_GeomFromText('POINT Z(10 20 5)'), 'spatial3d'), 4326)),"
        "       ST_3DDistance("
        "         ST_Transform(ST_Transform(iModel_in_frame(ST_GeomFromText('POINT Z(10 20 5)'), 'spatial3d'), 4326), 'spatial3d'),"
        "         iModel_in_frame(ST_GeomFromText('POINT Z(10 20 5)'), 'spatial3d')),"
        "       ST_SRID(ST_Transform(ST_GeomFromGeoJSON('{\"type\":\"Point\",\"coordinates\":[-75.58,40.02]}'), 'spatial3d')),"
        // Build a WGS84 buffer around the element's transformed center, transform back to 'spatial3d', and intersect with box footprint!
        "       ST_Intersects("
        "         iModel_footprint(g.Geometry),"
        "         ST_Transform(ST_Buffer(ST_Transform(iModel_in_frame(ST_GeomFromText('POINT(10 20)'), 'spatial3d'), 4326), 0.001), 'spatial3d'))"
        " FROM GeomVLib.ElementGeometry(?) g"));
    stmt.BindId(1, boxId);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(4326, stmt.GetValueInt(0));
    EXPECT_LT(stmt.GetValueDouble(1), 1e-3); // sub-millimeter 3D round-trip
    EXPECT_EQ(0, stmt.GetValueInt(2));
    EXPECT_EQ(1, stmt.GetValueInt(3));
    }

    // 4. Verify ST_Transform ('spatial3d' <-> 4326) and other P2 functions work on ConcurrentQuery read-only workers!
    {
    using namespace BeSQLite::EC;
    ConcurrentQueryMgr::WithInstance(*m_db, [&](ConcurrentQueryMgr& mgr)
        {
        auto req = ECSqlRequest::MakeRequest(
            "SELECT ST_SRID(ST_Transform(iModel_in_frame(ST_GeomFromText('POINT Z(10 20 5)'), 'spatial3d'), 4326)),"
            "       ST_3DDistance("
            "         ST_Transform(ST_Transform(iModel_in_frame(ST_GeomFromText('POINT Z(10 20 5)'), 'spatial3d'), 4326), 'spatial3d'),"
            "         iModel_in_frame(ST_GeomFromText('POINT Z(10 20 5)'), 'spatial3d')),"
            "       ST_Area(ST_Buffer(ST_GeomFromText('POINT(0 0)'), 2.0))"
            " FROM BisCore.Subject LIMIT 1 ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES");
        req->SetUsePrimaryConnection(false);
        auto resp = mgr.Enqueue(std::move(req)).Get();
        ASSERT_EQ(QueryResponse::Status::Done, resp->GetStatus()) << resp->GetError();
        BeJsDocument rows(resp->GetAsConst<ECSqlResponse>().asJsonString());
        ASSERT_EQ(1u, rows.size());
        EXPECT_EQ(4326, rows[0][0].asInt());
        EXPECT_LT(rows[0][1].asDouble(), 1e-3);
        EXPECT_NEAR(4.0 * msGeomConst_pi, rows[0][2].asDouble(), 0.2);
        });
    ConcurrentQueryMgr::Shutdown(*m_db);
    }

    // 5. Validation errors: SRID 0 source, unknown EPSG, invalid text target.
    Utf8CP badTransformSql[] =
        {
        "SELECT ST_Transform(ST_GeomFromText('POINT(0 0)'), 4326) FROM BisCore.Subject LIMIT 1",
        "SELECT ST_Transform(ST_GeomFromText('POINT(0 0)', 4326), 9999999) FROM BisCore.Subject LIMIT 1",
        "SELECT ST_Transform(ST_GeomFromText('POINT(0 0)', 4326), 'invalid_frame') FROM BisCore.Subject LIMIT 1",
        "SELECT ST_Transform(ST_GeomFromText('POINT(0 0)', 4326), 0) FROM BisCore.Subject LIMIT 1",
        };
    for (Utf8CP sql : badTransformSql)
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db, sql)) << sql;
        EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step()) << sql;
        }
    }

//---------------------------------------------------------------------------------------
// Open vs closed indexed-triangle mesh containment (bidirectional ray-parity pre-screen
// + direct indexed-triangle scan for Point/Corridor/RayHits).
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(GeometryQueryTests, OpenAndClosedMeshPointContainment)
    {
    SetupSeedProject();
    PhysicalModelPtr model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());
    DgnCategoryId catId = GetDefaultCategoryId();

    auto insertPolyface = [&](PolyfaceHeaderR mesh) -> DgnElementId
        {
        GenericPhysicalObjectPtr elem = GenericPhysicalObject::Create(*model, catId);
        EXPECT_TRUE(elem.IsValid());
        GeometryBuilderPtr gb = GeometryBuilder::Create(*model, catId, DPoint3d::FromZero());
        EXPECT_TRUE(gb->Append(mesh));
        EXPECT_EQ(SUCCESS, gb->Finish(*elem->ToGeometrySourceP()));
        auto inserted = m_db->Elements().Insert(*elem);
        EXPECT_TRUE(inserted.IsValid());
        return inserted.IsValid() ? inserted->GetElementId() : DgnElementId();
        };

    // 1. Open sloped terrain mesh spanning [0..10]x[0..10]x[0..4] (z = 0.4 * x).
    PolyfaceHeaderPtr terrain = PolyfaceHeader::CreateVariableSizeIndexed();
    terrain->Point().push_back(DPoint3d::From(0, 0, 0));
    terrain->Point().push_back(DPoint3d::From(10, 0, 4));
    terrain->Point().push_back(DPoint3d::From(10, 10, 4));
    terrain->Point().push_back(DPoint3d::From(0, 10, 0));
    terrain->PointIndex().push_back(1); terrain->PointIndex().push_back(2); terrain->PointIndex().push_back(3); terrain->PointIndex().push_back(0);
    terrain->PointIndex().push_back(1); terrain->PointIndex().push_back(3); terrain->PointIndex().push_back(4); terrain->PointIndex().push_back(0);
    DgnElementId terrainId = insertPolyface(*terrain);

    // 2. Two parallel open horizontal slabs at z=0 and z=4 (sandwiches (5,5,2) along +-Z, but open along +-X/+-Y and not closed).
    PolyfaceHeaderPtr twoSlabs = PolyfaceHeader::CreateVariableSizeIndexed();
    twoSlabs->Point().push_back(DPoint3d::From(20, 0, 0));
    twoSlabs->Point().push_back(DPoint3d::From(30, 0, 0));
    twoSlabs->Point().push_back(DPoint3d::From(30, 10, 0));
    twoSlabs->Point().push_back(DPoint3d::From(20, 10, 0));
    twoSlabs->Point().push_back(DPoint3d::From(20, 0, 4));
    twoSlabs->Point().push_back(DPoint3d::From(30, 0, 4));
    twoSlabs->Point().push_back(DPoint3d::From(30, 10, 4));
    twoSlabs->Point().push_back(DPoint3d::From(20, 10, 4));
    twoSlabs->PointIndex().push_back(1); twoSlabs->PointIndex().push_back(2); twoSlabs->PointIndex().push_back(3); twoSlabs->PointIndex().push_back(0);
    twoSlabs->PointIndex().push_back(1); twoSlabs->PointIndex().push_back(3); twoSlabs->PointIndex().push_back(4); twoSlabs->PointIndex().push_back(0);
    twoSlabs->PointIndex().push_back(5); twoSlabs->PointIndex().push_back(6); twoSlabs->PointIndex().push_back(7); twoSlabs->PointIndex().push_back(0);
    twoSlabs->PointIndex().push_back(5); twoSlabs->PointIndex().push_back(7); twoSlabs->PointIndex().push_back(8); twoSlabs->PointIndex().push_back(0);
    DgnElementId twoSlabsId = insertPolyface(*twoSlabs);

    // 3. Closed triangulated box mesh at [40..50]x[0..10]x[0..4].
    DgnBoxDetail boxDetail = DgnBoxDetail::InitFromCenterAndSize(DPoint3d::From(45, 5, 2), DPoint3d::From(10, 10, 4), true);
    IFacetOptionsPtr opts = IFacetOptions::Create();
    opts->SetMaxPerFace(3);
    IPolyfaceConstructionPtr builder = IPolyfaceConstruction::Create(*opts);
    builder->AddSolidPrimitive(*ISolidPrimitive::CreateDgnBox(boxDetail));
    PolyfaceHeaderPtr closedBox = builder->GetClientMeshPtr();
    ASSERT_TRUE(closedBox.IsValid() && closedBox->IsClosedByEdgePairing());
    DgnElementId closedBoxId = insertPolyface(*closedBox);

    ASSERT_TRUE(terrainId.IsValid() && twoSlabsId.IsValid() && closedBoxId.IsValid());
    m_db->SaveChanges();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);

    // Point (5,5,0.5) is inside terrain's AABB [0..10]x[0..10]x[0..4] and below z=2.0 -> distance > 0 (not solid interior!).
    // Point (25,5,2) is sandwiched between the two parallel open slabs at z=0 and z=4 -> exact distance = 2.0 (not solid interior!).
    // Point (45,5,2) is strictly inside the closed box mesh -> distance = 0.0!
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT iModel_3d_distance(g1.Geometry, iModel_in_frame(ST_GeomFromText('POINT Z(5 5 0.5)'), 'spatial3d'), 0.01),"
        "       iModel_3d_distance(g2.Geometry, iModel_in_frame(ST_GeomFromText('POINT Z(25 5 2)'), 'spatial3d'), 0.01),"
        "       iModel_3d_distance(g3.Geometry, iModel_in_frame(ST_GeomFromText('POINT Z(45 5 2)'), 'spatial3d'), 0.01)"
        " FROM GeomVLib.ElementGeometry(?) g1, GeomVLib.ElementGeometry(?) g2, GeomVLib.ElementGeometry(?) g3"));
    stmt.BindId(1, terrainId);
    stmt.BindId(2, twoSlabsId);
    stmt.BindId(3, closedBoxId);
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    // Distance from (5,5,0.5) to plane z = 0.4*x (normal (-0.4, 0, 1)) is |0.5 - 2.0| / sqrt(1.16) ~= 1.3927.
    EXPECT_NEAR(1.5 / std::sqrt(1.16), stmt.GetValueDouble(0), 1e-4);
    EXPECT_NEAR(2.0, stmt.GetValueDouble(1), 1e-5);
    EXPECT_NEAR(0.0, stmt.GetValueDouble(2), 1e-6);
    }

    // RayHits starting at (25,5,2) upward along +Z hits the upper slab at d=2.0 (NOT d=0);
    // RayHits starting at (45,5,2) inside the closed box reports d=0.0.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ElementId, Distance FROM GeomVLib.RayHits("
        "  iModel_in_frame(ST_GeomFromText('LINESTRING Z(25 5 2, 25 5 10)'), 'spatial3d'), 0.01, 1, NULL, ?)"));
    stmt.BindId(1, model->GetModelId());
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(twoSlabsId, stmt.GetValueId<DgnElementId>(0));
    EXPECT_NEAR(2.0, stmt.GetValueDouble(1), 1e-5);
    }
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ElementId, Distance FROM GeomVLib.RayHits("
        "  iModel_in_frame(ST_GeomFromText('LINESTRING Z(45 5 2, 60 5 2)'), 'spatial3d'), 0.01, 1, NULL, ?)"));
    stmt.BindId(1, model->GetModelId());
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(closedBoxId, stmt.GetValueId<DgnElementId>(0));
    EXPECT_NEAR(0.0, stmt.GetValueDouble(1), 1e-6);
    }
    }



TEST_F(GeometryQueryTests, ScaledPartDistancesUseWorldTolerance)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);
    auto model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());
    auto partBuilder = GeometryBuilder::CreateGeometryPart(*m_db, true);
    auto box = ISolidPrimitive::CreateDgnBox(DgnBoxDetail::InitFromCenterAndSize(
        DPoint3d::From(0.5, 0.5, 0.5), DPoint3d::From(1, 1, 1), true));
    ASSERT_TRUE(partBuilder->Append(*box));
    auto part = DgnGeometryPart::Create(m_db->GetDictionaryModel(), "DistanceToleranceBox");
    ASSERT_EQ(SUCCESS, partBuilder->Finish(*part));
    ASSERT_TRUE(m_db->Elements().Insert<DgnGeometryPart>(*part).IsValid());

    auto place = [&](double s) -> DgnElementId
        {
        auto elem = GenericPhysicalObject::Create(*model, GetDefaultCategoryId());
        auto gb = GeometryBuilder::Create(*model, GetDefaultCategoryId(), DPoint3d::FromZero());
        EXPECT_TRUE(gb->Append(part->GetId(), Transform::FromRowValues(s, 0, 0, 0, 0, s, 0, 0, 0, 0, s, 0)));
        EXPECT_EQ(SUCCESS, gb->Finish(*elem->ToGeometrySourceP()));
        auto inserted = m_db->Elements().Insert(*elem);
        return inserted.IsValid() ? inserted->GetElementId() : DgnElementId();
        };
    auto large = place(1000.0);
    auto small = place(0.25);
    auto other = InsertSolidBox(*model, GetDefaultCategoryId(), DPoint3d::From(1.375, 0.125, 0.125), DPoint3d::From(0.25, 0.25, 0.25));
    ASSERT_TRUE(large.IsValid() && small.IsValid() && other.IsValid());
    m_db->SaveChanges();

    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT iModel_3d_distance(a.Geometry, iModel_in_frame(ST_GeomFromText('POINT Z(250 500 -0.0000005)'), a.FrameId), 0.01), "
        "iModel_3d_dwithin(b.Geometry, iModel_in_frame(ST_GeomFromText('POINT Z(0.1 0.1 -1)'), b.FrameId), 0.999999999, 0.01), "
        "iModel_solid_dwithin(b.Geometry, c.Geometry, 0.9999999995), "
        "iModel_solid_dwithin(c.Geometry, b.Geometry, 0.9999999995), "
        "iModel_solid_dwithin(b.Geometry, c.Geometry, 0.999999998) "
        "FROM GeomVLib.ElementGeometry(?) a, GeomVLib.ElementGeometry(?) b, GeomVLib.ElementGeometry(?) c"));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindId(1, large));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindId(2, small));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindId(3, other));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_NEAR(5.0e-7, stmt.GetValueDouble(0), 1.0e-12);
    EXPECT_EQ(1, stmt.GetValueInt(1));
    EXPECT_EQ(1, stmt.GetValueInt(2));
    EXPECT_EQ(1, stmt.GetValueInt(3));
    EXPECT_EQ(0, stmt.GetValueInt(4));
    }

TEST_F(GeometryQueryTests, ThinClosedWallsDoNotFillCavity)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);
    auto model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());
    auto opts = IFacetOptions::Create();
    opts->SetMaxPerFace(3);
    PolyfaceHeaderPtr mesh;
    for (double side : {2.0, 1.9999999})
        {
        // Build separately so the builder's point deduplication cannot weld the two shells.
        auto builder = IPolyfaceConstruction::Create(*opts);
        builder->SetReverseNewFacetIndexOrder(side < 2.0);
        auto box = ISolidPrimitive::CreateDgnBox(DgnBoxDetail::InitFromCenterAndSize(
            DPoint3d::FromZero(), DPoint3d::From(side, side, side), true));
        ASSERT_TRUE(builder->AddSolidPrimitive(*box));
        if (!mesh.IsValid())
            mesh = builder->GetClientMeshPtr();
        else
            ASSERT_TRUE(mesh->AddIfMatchedLayout(*builder->GetClientMeshPtr()));
        }
    ASSERT_TRUE(mesh.IsValid() && mesh->IsClosedByEdgePairing());
    auto elem = GenericPhysicalObject::Create(*model, GetDefaultCategoryId());
    auto gb = GeometryBuilder::Create(*model, GetDefaultCategoryId(), DPoint3d::FromZero());
    ASSERT_TRUE(gb->Append(*mesh));
    ASSERT_EQ(SUCCESS, gb->Finish(*elem->ToGeometrySourceP()));
    auto inserted = m_db->Elements().Insert(*elem);
    ASSERT_TRUE(inserted.IsValid());
    auto inner = InsertSolidBox(*model, GetDefaultCategoryId(), DPoint3d::FromZero(), DPoint3d::From(1, 1, 1));
    ASSERT_TRUE(inner.IsValid());
    m_db->SaveChanges();

    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT iModel_3d_distance(a.Geometry, iModel_in_frame(ST_GeomFromText('POINT Z(0 0 0)'), a.FrameId), 0.01), "
        "iModel_solid_distance(a.Geometry, b.Geometry) "
        "FROM GeomVLib.ElementGeometry(?) a, GeomVLib.ElementGeometry(?) b"));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindId(1, inserted->GetElementId()));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindId(2, inner));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_NEAR(0.99999995, stmt.GetValueDouble(0), 1.0e-9);
    EXPECT_NEAR(0.49999995, stmt.GetValueDouble(1), 1.0e-9);
    }

TEST_F(GeometryQueryTests, RayMissesLongTriangleBeyondDiagonal)
    {
    SetupSeedProject();
    m_db->GetECSqlConfig().SetExperimentalFeaturesEnabled(true);
    auto model = GetDefaultPhysicalModel();
    ASSERT_TRUE(model.IsValid());
    auto mesh = PolyfaceHeader::CreateVariableSizeIndexed();
    mesh->Point().push_back(DPoint3d::FromZero());
    mesh->Point().push_back(DPoint3d::From(1000, 0, 0));
    mesh->Point().push_back(DPoint3d::From(0, 1000, 0));
    for (int index : {1, 2, 3, 0})
        mesh->PointIndex().push_back(index);
    auto elem = GenericPhysicalObject::Create(*model, GetDefaultCategoryId());
    auto gb = GeometryBuilder::Create(*model, GetDefaultCategoryId(), DPoint3d::FromZero());
    ASSERT_TRUE(gb->Append(*mesh));
    ASSERT_EQ(SUCCESS, gb->Finish(*elem->ToGeometrySourceP()));
    auto inserted = m_db->Elements().Insert(*elem);
    ASSERT_TRUE(inserted.IsValid());
    m_db->SaveChanges();

    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ElementId FROM GeomVLib.RayHits("
        "iModel_in_frame(ST_GeomFromText('LINESTRING Z(500 500.0000005 -1, 500 500.0000005 1)'), 'spatial3d'), 0.01, 1, NULL, ?)"));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindId(1, model->GetModelId()));
    EXPECT_EQ(BE_SQLITE_DONE, stmt.Step());
    }

