/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/

#include "../TestFixture/DgnDbTestFixtures.h"
#include <ECDb/ConcurrentQueryManager.h>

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
TEST_F(GeometryQueryTests, ExperimentalGateAndWorkerExclusion)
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
    EXPECT_EQ(6, tvfStmt.GetValueInt(0));
    }

    // 5. ConcurrentQuery worker path (usePrimaryConn = false) rejects GeomVLib, ST_*, and new iModel_* functions,
    //    while existing iModel_bbox remains available on workers.
    ConcurrentQueryMgr::WithInstance(*m_db, [&](ConcurrentQueryMgr& mgr)
        {
        auto reqVtab = ECSqlRequest::MakeRequest("SELECT Name FROM GeomVLib.Capabilities(NULL) ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES");
        reqVtab->SetUsePrimaryConnection(false);
        auto respVtab = mgr.Enqueue(std::move(reqVtab)).Get();
        EXPECT_TRUE(respVtab->IsError());

        auto reqSt = ECSqlRequest::MakeRequest("SELECT ST_AsText(ST_GeomFromText('POINT(1 2)')) FROM BisCore.Subject LIMIT 1 ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES");
        reqSt->SetUsePrimaryConnection(false);
        auto respSt = mgr.Enqueue(std::move(reqSt)).Get();
        EXPECT_TRUE(respSt->IsError());

        auto reqNewIModel = ECSqlRequest::MakeRequest("SELECT iModel_is_solid(NULL) FROM BisCore.Subject LIMIT 1 ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES");
        reqNewIModel->SetUsePrimaryConnection(false);
        auto respNewIModel = mgr.Enqueue(std::move(reqNewIModel)).Get();
        EXPECT_TRUE(respNewIModel->IsError());

        // Existing iModel_bbox stays functional on workers.
        auto reqLegacy = ECSqlRequest::MakeRequest("SELECT iModel_bbox(0, 0, 0, 1, 1, 1) FROM BisCore.Subject LIMIT 1");
        reqLegacy->SetUsePrimaryConnection(false);
        auto respLegacy = mgr.Enqueue(std::move(reqLegacy)).Get();
        EXPECT_TRUE(respLegacy->IsSuccess());

        // Primary connection via ConcurrentQueryMgr (usePrimaryConn = true) succeeds.
        auto reqPrimary = ECSqlRequest::MakeRequest("SELECT ST_AsText(ST_GeomFromText('POINT(1 2)')) FROM BisCore.Subject LIMIT 1 ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES");
        reqPrimary->SetUsePrimaryConnection(true);
        auto respPrimary = mgr.Enqueue(std::move(reqPrimary)).Get();
        EXPECT_TRUE(respPrimary->IsSuccess());
        });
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
    EXPECT_NE(BE_SQLITE_ROW, badStmt.Step());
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
    EXPECT_NE(BE_SQLITE_ROW, stmt.Step());
    }

    // Frame mismatch error: unframed WKT vs spatial3d element must error unless iModel_in_frame is applied.
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(*m_db,
        "SELECT ST_Distance(a.Geometry, ST_GeomFromText('POINT(5 5)')) FROM GeomVLib.ElementGeometry(?) a"));
    stmt.BindId(1, lineLow);
    EXPECT_NE(BE_SQLITE_ROW, stmt.Step());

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
    DRange3d squareBox = *static_cast<DRange3dCP>(squareBoxBlob);
    DRange3d triangleBox = *static_cast<DRange3dCP>(triangleBoxBlob);
    EXPECT_GT(triangleBox.high.y, squareBox.high.y + 1.0);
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
    EXPECT_NE(BE_SQLITE_ROW, badSt.Step());

    ECSqlStatement badVol;
    ASSERT_EQ(ECSqlStatus::Success, badVol.Prepare(*m_db, "SELECT iModel_volume(o.Geometry) FROM GeomVLib.ElementGeometry(?) o"));
    badVol.BindId(1, openMesh);
    EXPECT_NE(BE_SQLITE_ROW, badVol.Step());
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
    EXPECT_NE(BE_SQLITE_ROW, stmt.Step());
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
    EXPECT_NE(BE_SQLITE_ROW, solidNearest.Step());
    }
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
