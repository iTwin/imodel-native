/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include "DgnHandlersTests.h"
#include <UnitTests/BackDoor/DgnPlatform/DgnDbTestUtils.h>
#include "../TestFixture/DgnDbTestFixtures.h"
#include <DgnPlatform/DgnGeoCoord.h>
#include <Bentley/Desktop/FileSystem.h>
#include <Bentley/md5.h>
#include <algorithm>
#include <stdexcept>

/*--------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
bool InitGeoCoord()
    {
    if (!GeoCoordinates::BaseGCS::IsLibraryInitialized())
        {
        BeFileName moduleFileName = Desktop::FileSystem::GetExecutableDir();

        BeFileName path(BeFileName::GetDirectoryName(moduleFileName).c_str());

        path.AppendToPath(L"Assets\\DgnGeoCoord");

        GeoCoordinates::BaseGCS::Initialize(path.GetNameUtf8().c_str());
        path.AppendToPath(L"allEarth.itwin-workspace");
        GeoCoordinates::BaseGCS::AddWorkspaceDb(path.GetNameUtf8(), nullptr, 0);
        }

    return GeoCoordinates::BaseGCS::IsLibraryInitialized();
    }


/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
class BaseDgnGeoCoordTest : public DgnDbTestFixture
    {
    };

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
TEST_F(BaseDgnGeoCoordTest, GeneralTestsOneDb)
    {
    Utf8String errorMessage;

    ASSERT_TRUE(InitGeoCoord());

    DgnDbPtr dgnProj;

    BeFileName dgndbFileName;
    BeTest::GetHost().GetOutputRoot(dgndbFileName);
    dgndbFileName.AppendToPath(L"MyTestFile.ibim");

    if (BeFileName::DoesPathExist(dgndbFileName))
        BeFileName::BeDeleteFile(dgndbFileName);

    DbResult status;
    CreateDgnDbParams params("Test");
    dgnProj = DgnDb::CreateIModel(&status, BeFileName(dgndbFileName.GetNameUtf8().c_str()), params);

    GeoCoordinates::BaseGCSPtr theNewGCS = GeoCoordinates::BaseGCS::CreateGCS("UTM84-10N");

    ASSERT_TRUE(theNewGCS.IsValid() && theNewGCS->IsValid());

    auto& geolocation = dgnProj->GeoLocation();

    geolocation.SetGCS(theNewGCS.get());

    geolocation.Save();

    dgnProj->SaveChanges();
    dgnProj->CloseDb();

    DgnDbPtr reOpenedProj = DgnDb::OpenIModelDb(&status, BeFileName(dgndbFileName.GetNameUtf8().c_str()), DgnDb::OpenParams(Db::OpenMode::Readonly));

    DgnGeoLocation& storedGeoLocation = reOpenedProj->GeoLocation();

    DgnGCS* theGCS = storedGeoLocation.GetDgnGCS();

    //---------------------------------------------
    DgnGCS* sameGCS = DgnGCS::FromProject(*reOpenedProj);

    EXPECT_EQ(theGCS, sameGCS); // Should be same pointer on reload

    //---------------------------------------------
    EXPECT_EQ(theGCS->GetPaperScale(), 1.0);

    //---------------------------------------------
    Utf8String displayName;
    EXPECT_STREQ(theGCS->GetDisplayName(displayName), "UTM84-10N");

    //---------------------------------------------
    GeoCoordinates::BaseGCSPtr firstGCS = GeoCoordinates::BaseGCS::CreateGCS("UTM84-11N");

    ASSERT_TRUE(firstGCS.IsValid() && firstGCS->IsValid());

    Transform tfReproject;

    // Define NULL extent
    DRange3d extent;
    extent.low.x = 0.0;
    extent.low.y = 0.0;
    extent.low.z = 0.0;

    extent.high.x = 0.0;
    extent.high.y = 0.0;
    extent.high.z = 0.0;

    double maxError;
    double meanError;

    // Null extent will result in an error
    ASSERT_FALSE(REPROJECT_Success == theGCS->GetLinearTransformToBaseGCS(&tfReproject, extent, *firstGCS, &maxError, &meanError));

    //---------------------------------------------
    extent.high.x = 0.001; // x dim extent too small
    extent.high.y = 0.01;
    extent.high.z = 0.01;

    // too small extent will result in an error
    ASSERT_FALSE(REPROJECT_Success == theGCS->GetLinearTransform(&tfReproject, extent, *firstGCS, &maxError, &meanError));

    //---------------------------------------------
    extent.high.x = 0.01;
    extent.high.y = 0.001; // y extent too small

    // too small extent will result in an error
    ASSERT_FALSE(REPROJECT_Success == theGCS->GetLinearTransform(&tfReproject, extent, *firstGCS, &maxError, &meanError));

    //---------------------------------------------
    GeoCoordinates::BaseGCSPtr secondGCS = GeoCoordinates::BaseGCS::CreateGCS("UTM84-11N");

    ASSERT_TRUE(secondGCS.IsValid() && secondGCS->IsValid());

    extent.low.x = 1011760.9129999126;
    extent.low.y = 7056097.8990061926;
    extent.low.z = 350.0;
    extent.high.x = 1011934.5129998885;
    extent.high.y = 7056793.8990063900;
    extent.high.z = 990.0;

    ASSERT_TRUE(REPROJECT_Success == theGCS->GetLinearTransform(&tfReproject, extent, *secondGCS, &maxError, &meanError));

    ASSERT_TRUE(maxError < 2.0);
    ASSERT_TRUE(meanError < 0.5);

    //---------------------------------------------
    GeoPoint2d inLatLong;
    DPoint2d outUors;
    inLatLong.latitude = 32.714938;
    inLatLong.longitude = -117.1612;

    EXPECT_TRUE(REPROJECT_Success == theGCS->UorsFromLatLong2D(outUors, inLatLong));
    EXPECT_NEAR(outUors.x, 1047580.0068159207, 0.001);
    EXPECT_NEAR(outUors.y, 3634796.9022512850, 0.001);

    //---------------------------------------------
    GeoPoint2d outLatLong;

    EXPECT_TRUE(REPROJECT_Success == theGCS->LatLongFromUors2D(outLatLong, outUors));

    EXPECT_NEAR(outLatLong.latitude, inLatLong.latitude, 0.0000001);
    EXPECT_NEAR(outLatLong.longitude, inLatLong.longitude, 0.0000001);

    //---------------------------------------------
    GeoPoint inLatLong3d;
    DPoint3d outUors3d;
    inLatLong3d.latitude = 32.714938;
    inLatLong3d.longitude = -117.1612;
    inLatLong3d.elevation = 10.23;

    EXPECT_TRUE(REPROJECT_Success == theGCS->UorsFromLatLong(outUors3d, inLatLong3d));
    EXPECT_NEAR(outUors3d.x, 1047580.0068159207, 0.001);
    EXPECT_NEAR(outUors3d.y, 3634796.9022512850, 0.001);
    EXPECT_NEAR(outUors3d.z, inLatLong3d.elevation, 0.0000001);
    EXPECT_NEAR(outUors.x, outUors3d.x, 0.00000001);
    EXPECT_NEAR(outUors.y, outUors3d.y, 0.00000001);

    //---------------------------------------------
    GeoPoint outLatLong3d;

    EXPECT_TRUE(REPROJECT_Success == theGCS->LatLongFromUors(outLatLong3d, outUors3d));

    EXPECT_NEAR(outLatLong3d.latitude, inLatLong3d.latitude, 0.0000001);
    EXPECT_NEAR(outLatLong3d.longitude, inLatLong3d.longitude, 0.0000001);
    EXPECT_NEAR(outLatLong3d.elevation, inLatLong3d.elevation, 0.0000001);

    EXPECT_NEAR(outLatLong3d.latitude, inLatLong.latitude, 0.0000001);
    EXPECT_NEAR(outLatLong3d.longitude, inLatLong.longitude, 0.0000001);
    }

    /*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
TEST_F(BaseDgnGeoCoordTest, GeneralTestsTwoDb)
    {
    Utf8String errorMessage;

    ASSERT_TRUE(InitGeoCoord());

    //---------------------------------------------
    DgnDbPtr dgnProj1;

    BeFileName dgndbFileName1;
    BeTest::GetHost().GetOutputRoot(dgndbFileName1);
    dgndbFileName1.AppendToPath(L"MyTestFile1.ibim");

    if (BeFileName::DoesPathExist(dgndbFileName1))
        BeFileName::BeDeleteFile(dgndbFileName1);

    DbResult status;
    CreateDgnDbParams params1("Test1");
    dgnProj1 = DgnDb::CreateIModel(&status, BeFileName(dgndbFileName1.GetNameUtf8().c_str()), params1);

    GeoCoordinates::BaseGCSPtr theNewGCS1 = GeoCoordinates::BaseGCS::CreateGCS("UTM84-10N");

    ASSERT_TRUE(theNewGCS1.IsValid() && theNewGCS1->IsValid());

    auto& geolocation1 = dgnProj1->GeoLocation();

    geolocation1.SetGCS(theNewGCS1.get());

    geolocation1.Save();

    dgnProj1->SaveChanges();
    dgnProj1->CloseDb();

        //---------------------------------------------
    DgnDbPtr dgnProj2;

    BeFileName dgndbFileName2;
    BeTest::GetHost().GetOutputRoot(dgndbFileName2);
    dgndbFileName2.AppendToPath(L"MyTestFile2.ibim");

    if (BeFileName::DoesPathExist(dgndbFileName2))
        BeFileName::BeDeleteFile(dgndbFileName2);

    CreateDgnDbParams params2("Test2");
    dgnProj2 = DgnDb::CreateIModel(&status, BeFileName(dgndbFileName2.GetNameUtf8().c_str()), params2);

    GeoCoordinates::BaseGCSPtr theNewGCS2 = GeoCoordinates::BaseGCS::CreateGCS("UTM84-11N");

    ASSERT_TRUE(theNewGCS2.IsValid() && theNewGCS2->IsValid());

    auto& geolocation2 = dgnProj2->GeoLocation();

    geolocation2.SetGCS(theNewGCS2.get());

    geolocation2.Save();

    dgnProj2->SaveChanges();
    dgnProj2->CloseDb();

    //---------------------------------------------

    DgnDbPtr reOpenedProj1 = DgnDb::OpenIModelDb(&status, BeFileName(dgndbFileName1.GetNameUtf8().c_str()), DgnDb::OpenParams(Db::OpenMode::Readonly));

    DgnGeoLocation& storedGeoLocation1 = reOpenedProj1->GeoLocation();

    DgnGCS* theGCS1 = storedGeoLocation1.GetDgnGCS();


    DgnDbPtr reOpenedProj2 = DgnDb::OpenIModelDb(&status, BeFileName(dgndbFileName2.GetNameUtf8().c_str()), DgnDb::OpenParams(Db::OpenMode::Readonly));

    DgnGeoLocation& storedGeoLocation2 = reOpenedProj2->GeoLocation();

    DgnGCS* theGCS2 = storedGeoLocation2.GetDgnGCS();

    //---------------------------------------------
    EXPECT_TRUE(theGCS1->UnitsIdentical(*theGCS2));

    //---------------------------------------------
    Transform tfReproject;

    DPoint3d extent;
    DPoint3d elementOrigin;
    elementOrigin.x = 1011760.9129999126;
    elementOrigin.y = 7056097.8990061926;
    elementOrigin.z = 350.0;

    double maxError = 0.0;;
    double meanError = 0.0;
    extent.x = 10.5129998885;
    extent.y = 20.8990063900;
    extent.z = 990.0;

    EXPECT_TRUE(REPROJECT_Success == theGCS1->GetLocalTransform(&tfReproject, elementOrigin, &extent, true, true, GeoCoordInterpretation::Cartesian, *theGCS2));

    EXPECT_TRUE(!tfReproject.IsIdentity());
    ASSERT_TRUE(maxError < 2.0);
    ASSERT_TRUE(meanError < 0.5);


    //---------------------------------------------
    DPoint2d outUorDest;
    GeoPoint2d outLatLongDest;
    GeoPoint2d outLatLongSrc;
    DPoint2d inUor;

    inUor.x = 1047580.0068159207;
    inUor.y = 3634796.9022512850;

    EXPECT_TRUE(REPROJECT_Success ==  theGCS1->ReprojectUors2D(&outUorDest, &outLatLongDest, &outLatLongSrc, &inUor, 1, *theGCS2));

    EXPECT_NEAR(outLatLongSrc.latitude, 32.714938, 0.0000001);
    EXPECT_NEAR(outLatLongSrc.longitude, -117.1612, 0.0000001);

    EXPECT_NEAR(outLatLongDest.latitude, 32.714938, 0.0000001);
    EXPECT_NEAR(outLatLongDest.longitude, -117.1612, 0.0000001);

    EXPECT_NEAR(outUorDest.x, 484893.12168253760, 0.0000001);
    EXPECT_NEAR(outUorDest.y, 3619697.1492840736, 0.0000001);

    //---------------------------------------------
    DPoint3d outUorDest3d;
    GeoPoint outLatLongDest3d;
    GeoPoint outLatLongSrc3d;
    DPoint3d inUor3d;

    inUor3d.x = 1047580.0068159207;
    inUor3d.y = 3634796.9022512850;
    inUor3d.z = 350.0;

    EXPECT_TRUE(REPROJECT_Success ==  theGCS1->ReprojectUors(&outUorDest3d, &outLatLongDest3d, &outLatLongSrc3d, &inUor3d, 1, *theGCS2));

    EXPECT_NEAR(outLatLongSrc3d.latitude, 32.714938, 0.0000001);
    EXPECT_NEAR(outLatLongSrc3d.longitude, -117.1612, 0.0000001);
    EXPECT_NEAR(outLatLongSrc3d.elevation, 350.0, 0.0000001);

    EXPECT_NEAR(outLatLongDest3d.latitude, 32.714938, 0.0000001);
    EXPECT_NEAR(outLatLongDest3d.longitude, -117.1612, 0.0000001);
    EXPECT_NEAR(outLatLongDest3d.elevation, 350.0, 0.0000001);

    EXPECT_NEAR(outUorDest3d.x, 484893.12168253760, 0.0000001);
    EXPECT_NEAR(outUorDest3d.y, 3619697.1492840736, 0.0000001);
    EXPECT_NEAR(outUorDest3d.z, 350.0, 0.0000001);

    //---------------------------------------------
    DPoint2d outUorDestMat[4];
    GeoPoint2d outLatLongDestMat[4];
    GeoPoint2d outLatLongSrcMat[4];
    DPoint2d inUorMat[4];

    inUorMat[0].x = 1047580.0068159207;
    inUorMat[0].y = 3634796.9022512850;

    inUorMat[1].x = 1047591.0068159207;
    inUorMat[1].y = 3634784.8022512850;

    inUorMat[2].x = 1047571.0068159207;
    inUorMat[2].y = 3634774.8022512850;

    inUorMat[3].x = 1047574.5068159207;
    inUorMat[3].y = 3634769.7022512850;

    EXPECT_TRUE(REPROJECT_Success ==  theGCS1->ReprojectUors2D(outUorDestMat, outLatLongDestMat, outLatLongSrcMat, inUorMat, 4, *theGCS2));

    EXPECT_NEAR(outLatLongSrcMat[0].latitude, 32.714938, 0.0000001);
    EXPECT_NEAR(outLatLongSrcMat[0].longitude, -117.1612, 0.0000001);

    EXPECT_NEAR(outLatLongDestMat[0].latitude, 32.714938, 0.0000001);
    EXPECT_NEAR(outLatLongDestMat[0].longitude, -117.1612, 0.0000001);

    EXPECT_NEAR(outUorDestMat[0].x, 484893.12168253760, 0.0000001);
    EXPECT_NEAR(outUorDestMat[0].y, 3619697.1492840736, 0.0000001);

    EXPECT_NEAR(outLatLongSrcMat[3].latitude, 32.714696628919121, 0.0000001);
    EXPECT_NEAR(outLatLongSrcMat[3].longitude, -117.16127433906790, 0.0000001);

    EXPECT_NEAR(outLatLongDestMat[3].latitude, 32.714696628919121, 0.0000001);
    EXPECT_NEAR(outLatLongDestMat[3].longitude, -117.16127433906790, 0.0000001);

    EXPECT_NEAR(outUorDestMat[3].x, 484886.11411265371, 0.0000001);
    EXPECT_NEAR(outUorDestMat[3].y, 3619670.4038204621, 0.0000001);

    //---------------------------------------------
    DPoint3d outUorDest3dMat[4];
    GeoPoint outLatLongDest3dMat[4];
    GeoPoint outLatLongSrc3dMat[4];
    DPoint3d inUor3dMat[4];

    inUor3d.x = 1047580.0068159207;
    inUor3d.y = 3634796.9022512850;
    inUor3d.z = 350.0;

    inUor3dMat[0].x = 1047580.0068159207;
    inUor3dMat[0].y = 3634796.9022512850;
    inUor3dMat[0].z = 363.902;

    inUor3dMat[1].x = 1047591.0068159207;
    inUor3dMat[1].y = 3634784.8022512850;
    inUor3dMat[1].z = 362.82;

    inUor3dMat[2].x = 1047571.0068159207;
    inUor3dMat[2].y = 3634774.8022512850;
    inUor3dMat[2].z = 163.102;

    inUor3dMat[3].x = 1047574.5068159207;
    inUor3dMat[3].y = 3634769.7022512850;
    inUor3dMat[3].z = 261.502;

    EXPECT_TRUE(REPROJECT_Success ==  theGCS1->ReprojectUors(outUorDest3dMat, outLatLongDest3dMat, outLatLongSrc3dMat, inUor3dMat, 4, *theGCS2));

    EXPECT_NEAR(outLatLongSrc3dMat[0].latitude, 32.714938, 0.0000001);
    EXPECT_NEAR(outLatLongSrc3dMat[0].longitude, -117.1612, 0.0000001);
    EXPECT_NEAR(outLatLongSrc3dMat[0].elevation, 363.902, 0.0000001);

    EXPECT_NEAR(outLatLongDest3dMat[0].latitude, 32.714938, 0.0000001);
    EXPECT_NEAR(outLatLongDest3dMat[0].longitude, -117.1612, 0.0000001);
    EXPECT_NEAR(outLatLongDest3dMat[0].elevation, 363.902, 0.0000001);

    EXPECT_NEAR(outUorDest3dMat[0].x, 484893.12168253760, 0.0000001);
    EXPECT_NEAR(outUorDest3dMat[0].y, 3619697.1492840736, 0.0000001);
    EXPECT_NEAR(outUorDest3dMat[0].z, 363.902, 0.0000001);

    // No need testing intermediate points

    EXPECT_NEAR(outLatLongSrc3dMat[3].latitude, 32.714696628919121, 0.0000001);
    EXPECT_NEAR(outLatLongSrc3dMat[3].longitude, -117.16127433906790, 0.0000001);
    EXPECT_NEAR(outLatLongSrc3dMat[3].elevation, 261.502, 0.0000001);

    EXPECT_NEAR(outLatLongDest3dMat[3].latitude, 32.714696628919121, 0.0000001);
    EXPECT_NEAR(outLatLongDest3dMat[3].longitude, -117.16127433906790, 0.0000001);
    EXPECT_NEAR(outLatLongDest3dMat[3].elevation, 261.502, 0.0000001);

    EXPECT_NEAR(outUorDest3dMat[3].x, 484886.11411265371, 0.0000001);
    EXPECT_NEAR(outUorDest3dMat[3].y, 3619670.4038204621, 0.0000001);
    EXPECT_NEAR(outUorDest3dMat[3].z, 261.502, 0.0000001);
    }


/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
class BaseECEFLocationTests : public DgnDbTestFixture
    {};

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
TEST_F(BaseECEFLocationTests, ECEFLocationIsInvalidWithoutGCS)
    {
    WString errorMessage;

    ASSERT_TRUE(InitGeoCoord());

    SetupSeedProject();

    EXPECT_FALSE(m_db->GeoLocation().GetEcefLocation().m_isValid);
}

struct EcefLocationTestData
    {
    // Setup data
    WString description;
    Utf8String gcsCode;
    DPoint3d origin;

    // Ecef location data
    DPoint3d ecefOrigin;
    double yaw;
    double pitch;
    double roll;
    DPoint3d xVector;
    DPoint3d yVector;

    // Linear projection data
    Transform dbToEcef;
    DPoint3d ecefOriginProjected;
    double ecefElevation;

    // Tolerances for comparisons
    double positionTolerance;
    double ecefNearTolerance;
    double ecefFarTolerance;
    double ecefVeryFarTolerance;
    };

#if 1
EcefLocationTestData ecefLocationTestData[] = {
        {
        L"",
        "UTM84-10N",
        {525179.58, 4649776.22, 1113.0},
        {-4701293.9485125579, -6320797.9838896338, 789540.41246992536},
        {-32.832084943108939},
        {-0.15119091233930054},
        {48.000209611989945},
        {0.84058987395837903, -0.54238966898992658, -0.0026398114860057831},
        {0.36457771807909012, 0.56140045681968331, 0.74343626108020544},
        {0.84058987395837903, 0.36457771807909012, -0.40143508633631564, -4701293.9485125579,
         -0.54238966898992658, 0.56140045681968331, -0.62539656146327050, -6320797.9838896338,
         -0.0026398114860057831, 0.74343626108020544, 0.66912555799944784, 789540.41246992536},
         {-2564701.9206129969, -3995552.6334454701, 4246315.3356936639},
         1113.0000002011657,
         5.e-3,
         1.e-3,
         1.2,
         5.7e1
        },
        {
        L"Lambert conic, Montana",
        "MT83/2011",
        {405991.628, 264405.235, 1215},
        {-2091112.4372350213, -4107209.3719788459, 4420673.5772885066},
        {-20.687295155753521},
        {1.2738285634471911},
        {43.383358237590329},
        {0.93601174908690155, -0.35345219867303967, 0.022247797809541225},
        {0.24264744529500604, 0.68583620339632034, 0.68723615445196629},
        {0.93601586972363293, 0.24264566623605788, -0.25775973153953391, -2091112.4372350213,
         -0.35344717185944319, 0.68583197426050901, -0.63688980599754874, -4107209.3719788459,
         0.022241326048970222, 0.68724382948130369, 0.72658880793270708, 4420673.5772885066},
         {-1647254.2241230316, -4070142.2214834802, 4612297.0410979493},
         1215,
         5.e-3,
         2.e-3,
         1.6e-0,
         7.8e+1
        },
        {
        L"Near equator, low distortion, WGS84 World Mercator",
        "EPSG:3395",
        {-8751072.679, -18796.871, 4032.0},
        {9843535.7036586441, -4523630.3364648549, 11.851752660259081},
        {11.387785583778546},
        {0.0},
        {90.169979356396638},
        {0.98092871555127203, 0.19757231511175632, 0.00000000000000000},
        {0.00058613927103579044, -0.0029101287946105003, 1.0006276436361077},
        {0.98092871555127203, 0.00058613927103579044, 0.19744749103508713, 9843535.7036586441,
         0.19757231511175632, -0.0029101287946105003, -0.98030897527476768, -4523630.3364648549,
         0.00000000000000000, 1.0006276436361077, -0.0029666950777395510, 11.851752660259081},
         {1260142.3116509318, -6256497.9298388865, -18808.778698355072},
         4032.0,
         5.e-3,
         1.e-2,
         1.3e+0,
         6.2e+2
        },
        {
        L"Northern region, high distortion, WGS84 World Mercator",
        "EPSG:3395",
        {-7926041.535, 5886717.295, 8.0},
        {7496905.8920612894, -5172216.1156419171, 1872346.9924495001},
        {18.799166448450375},
        {0.0},
        {43.148261468983833},
        {0.64856322994455695, 0.22077840426936746, 0.00000000000000000},
        {-0.16107689356431365, 0.47318295249715447, 0.46853969432413578},
        {0.64856322994455695, -0.16107689356431365, 0.22038440451633756, 7496905.8920612894,
         0.22077840426936746, 0.47318295249715447, -0.64740580807955128, -5172216.1156419171,
         0.00000000000000000, 0.46853969432413578, 0.72958648144743088, 1872346.9924495001},
         {1408154.4213522915, -4136625.8269942468, 4630513.5511132553},
         8.0,
         5.e-3,
         5.e-1,
         1.e+3,
         5.e+5
        },
        {
        L"Southern region, Australia",
        "MGA2020-54",
        {280407.849, 6133690.198, 25},
        {-1015292.1714535691, 1465267.4172233185, -8651862.3947606832},
        {-130.61583357974490},
        {-1.1285774816020400},
        {124.92324674609067},
        {-0.65073381597176194, -0.75879968842491508, -0.019692369271069765},
        {-0.44499175343662500, 0.36034705303609371, 0.81960455281659961},
        {-0.65073381597176194, -0.44499175343662500, -0.61505376208818452, -1015292.1714535691,
         -0.75879968842491508, 0.36034705303609371, 0.54231381583680882, 1465267.4172233185,
         -0.019692369271069765, 0.81960455281659961, -0.57236753480057767, -8651862.3947606832},
         {-3927219.9736508843, 3462764.7737012878, -3630198.1870107166},
         25,
         5.e-3,
         1.e-3,
         4.e-1,
         2.e+1
        }
    };
#else
    EcefLocationTestData ecefLocationTestData[] = {
        {
        L"Melbourne Australia",
        L"VictoriaGrid",
        {2498417.353,4410667.407,0.0},
        {-1015292.1714535691, 1465267.4172233185, -8651862.3947606832},
        {-130.61583357974490},
        {-1.1285774816020400},
        {124.92324674609067},
        {-0.65073381597176194, -0.75879968842491508, -0.019692369271069765},
        {-0.44499175343662500, 0.36034705303609371, 0.81960455281659961},
        {-0.65073381597176194, -0.44499175343662500, -0.61505376208818452, -1015292.1714535691,
         -0.75879968842491508, 0.36034705303609371, 0.54231381583680882, 1465267.4172233185,
         -0.019692369271069765, 0.81960455281659961, -0.57236753480057767, -8651862.3947606832},
         {-3927219.9736508843, 3462764.7737012878, -3630198.1870107166},
         25,
         1.e-3,
         4.e-1,
         2.e+1
        }
        };
#endif
/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
    TEST_F(BaseECEFLocationTests, GeoreferencedDbReturnsValidECEFLocation)
        {
        // Initialize the project
        WString errorMessage;

        ASSERT_TRUE(InitGeoCoord());

        for (const auto& baseline : ecefLocationTestData)
            {

            SetupSeedProject();

            GeoCoordinates::BaseGCSPtr theGCS = GeoCoordinates::BaseGCS::CreateGCS(baseline.gcsCode.c_str());

            ASSERT_TRUE(theGCS.IsValid() && theGCS->IsValid());

            theGCS->SetVerticalDatumCode(GeoCoordinates::vdcEllipsoid);

            // Set GCS to the project
            {
            m_db->GeoLocation().SetGCS(theGCS.get());
            m_db->GeoLocation().Save();
            m_db->SaveChanges();
            }

            // Add geometry to the project
            DPoint3d dbOrigin = baseline.origin;
            AngleInDegrees zeroDegrees = AngleInDegrees::FromDegrees(0);
            Placement3d placement(dbOrigin, YawPitchRollAngles(zeroDegrees, zeroDegrees, zeroDegrees));
            {
            auto model = DgnDbTestUtils::InsertPhysicalModel(*m_db, "ECEFLocationTest");

            DgnCategoryId cat = DgnDbTestUtils::GetFirstSpatialCategoryId(*m_db);
            DgnClassId classId(m_db->Schemas().GetClassId(GENERIC_DOMAIN_NAME, GENERIC_CLASS_PhysicalObject));
            auto elem = GenericPhysicalObject::Create(GenericPhysicalObject::CreateParams(*m_db, model->GetModelId(), classId, cat, placement));

            auto builder = GeometryBuilder::Create(*elem->ToGeometrySource());
            builder->Append(*ICurvePrimitive::CreateLine(DSegment3d::From(DPoint3d::FromZero(), DPoint3d::From(1, 2, 0))));
            builder->Finish(*elem->ToGeometrySourceP());

            DgnElementId elemId;
            auto newElem = m_db->Elements().Insert(*elem);
            if (newElem.IsValid())
                elemId = newElem->GetElementId();
            }

            // Project should have valid ECEFLocation
            auto& geolocation = m_db->GeoLocation();
            const auto& ecefLocation = geolocation.GetEcefLocation();
            EXPECT_TRUE(ecefLocation.m_isValid);

            // Check ECEFLocation origin
            EXPECT_NEAR(ecefLocation.m_origin.x, baseline.ecefOrigin.x, baseline.positionTolerance);
            EXPECT_NEAR(ecefLocation.m_origin.y, baseline.ecefOrigin.y, baseline.positionTolerance);
            EXPECT_NEAR(ecefLocation.m_origin.z, baseline.ecefOrigin.z, baseline.positionTolerance);

            // Verify ECEFLocation angles
            EXPECT_NEAR(ecefLocation.m_angles.GetYaw().Degrees(),  baseline.yaw , baseline.positionTolerance);
            EXPECT_NEAR(ecefLocation.m_angles.GetPitch().Degrees(),baseline.pitch , baseline.positionTolerance);
            EXPECT_NEAR(ecefLocation.m_angles.GetRoll().Degrees(), baseline.roll , baseline.positionTolerance);

            // Check vectors
            EXPECT_TRUE(ecefLocation.m_haveVectors);
            EXPECT_NEAR(ecefLocation.m_xVector.x, baseline.xVector.x, baseline.positionTolerance);
            EXPECT_NEAR(ecefLocation.m_xVector.y, baseline.xVector.y, baseline.positionTolerance);
            EXPECT_NEAR(ecefLocation.m_xVector.z, baseline.xVector.z, baseline.positionTolerance);
            EXPECT_NEAR(ecefLocation.m_yVector.x, baseline.yVector.x, baseline.positionTolerance);
            EXPECT_NEAR(ecefLocation.m_yVector.y, baseline.yVector.y, baseline.positionTolerance);
            EXPECT_NEAR(ecefLocation.m_yVector.z, baseline.yVector.z, baseline.positionTolerance);

            // Project extents should be computed correctly (DB contains a segment (0,0,0) -> (1,2,0) starting from dbOrigin)
            auto extents = geolocation.ComputeProjectExtents();
            EXPECT_NEAR(extents.low.x, dbOrigin.x, baseline.positionTolerance);
            EXPECT_NEAR(extents.low.y, dbOrigin.y, baseline.positionTolerance);
            EXPECT_NEAR(extents.low.z, dbOrigin.z, baseline.positionTolerance);
            EXPECT_NEAR(extents.high.x, dbOrigin.x + 1.0, baseline.positionTolerance);
            EXPECT_NEAR(extents.high.y, dbOrigin.y + 2.0, baseline.positionTolerance);
            EXPECT_NEAR(extents.high.z, dbOrigin.z, baseline.positionTolerance);

            // Check cartographic origin
            EXPECT_TRUE(ecefLocation.m_haveCartographicOrigin);

            GeoPoint cartographicOrigin;
            EXPECT_TRUE(SUCCESS == geolocation.LatLongFromXyz(cartographicOrigin, extents.GetCenter()));

            EXPECT_NEAR(cartographicOrigin.latitude, ecefLocation.m_cartographicOrigin.latitude, baseline.positionTolerance);
            EXPECT_NEAR(cartographicOrigin.longitude, ecefLocation.m_cartographicOrigin.longitude, baseline.positionTolerance);

            // Transform at project center should be computed correctly
            Transform dbToECEF;
            geolocation.GetEcefTransformAtPoint(dbToECEF, extents.GetCenter());

            for (int i = 0; i < 3; i++)
                for (int j = 0; j < 3; j++)
                    EXPECT_NEAR(dbToECEF.form3d[i][j], baseline.dbToEcef.form3d[i][j], baseline.positionTolerance);
            for (int i = 0; i < 3; i++)
                EXPECT_NEAR(dbToECEF.form3d[i][3], baseline.dbToEcef.form3d[i][3], baseline.positionTolerance);

            // Check reprojected origin using transform
            DPoint3d ecefOrigin;
            dbToECEF.Multiply(ecefOrigin, dbOrigin);
            EXPECT_NEAR(ecefOrigin.x, baseline.ecefOriginProjected.x, baseline.positionTolerance);
            EXPECT_NEAR(ecefOrigin.y, baseline.ecefOriginProjected.y, baseline.positionTolerance);
            EXPECT_NEAR(ecefOrigin.z, baseline.ecefOriginProjected.z, baseline.positionTolerance);

            // Consistent lat-long values from DB and ECEF origins
            GeoPoint outLatLong3d, outLatLong3dXYZ;
            auto wgs84GCS = DgnGCS::CreateGCS("LL84", *m_db);
            wgs84GCS->SetVerticalDatumCode(GeoCoordinates::vdcEllipsoid);

            EXPECT_TRUE(REPROJECT_Success == wgs84GCS->LatLongFromUorsXYZ(outLatLong3dXYZ, ecefOrigin));

            DgnGCS* theDGNGCS = geolocation.GetDgnGCS();
            EXPECT_TRUE(REPROJECT_Success == theDGNGCS->LatLongFromUors(outLatLong3d, dbOrigin));
            EXPECT_TRUE(REPROJECT_Success == theDGNGCS->LatLongFromLatLong(outLatLong3d, outLatLong3d, *wgs84GCS));

            EXPECT_NEAR(outLatLong3dXYZ.latitude, outLatLong3d.latitude,   baseline.positionTolerance);
            EXPECT_NEAR(outLatLong3dXYZ.longitude, outLatLong3d.longitude, baseline.positionTolerance);
            EXPECT_NEAR(outLatLong3dXYZ.elevation, baseline.ecefElevation, baseline.positionTolerance);

            auto testPositionAndDistanceHelper = [&] (DPoint3dCR arbitraryDBPoint, const double& positionTolerance, const double& distanceTolerance) -> double
                {
                DPoint3d arbitraryEcefPoint;
                dbToECEF.Multiply(arbitraryEcefPoint, arbitraryDBPoint);

                EXPECT_TRUE(REPROJECT_Success == theDGNGCS->LatLongFromUors(outLatLong3d, arbitraryDBPoint));
                EXPECT_TRUE(REPROJECT_Success == theDGNGCS->LatLongFromLatLong(outLatLong3d, outLatLong3d, *wgs84GCS));
                DPoint3d trueECEFPoint;
                EXPECT_TRUE(REPROJECT_Success == wgs84GCS->XYZFromLatLong(trueECEFPoint, outLatLong3d));
                double error = trueECEFPoint.Distance(arbitraryEcefPoint);
                EXPECT_TRUE(error < positionTolerance);

                EXPECT_NEAR(arbitraryDBPoint.Distance(dbOrigin), arbitraryEcefPoint.Distance(ecefOrigin), distanceTolerance);
                return error;
                };

            // Computed transform should reproject (approximately) DB coordinates to ECEF coordinates:
            // At project center, approximation should be tight
            DPoint3d arbitraryDBPoint;
            double previousError;
            {
            arbitraryDBPoint = extents.GetCenter();
            double error = testPositionAndDistanceHelper(arbitraryDBPoint, baseline.positionTolerance, baseline.ecefNearTolerance);
            EXPECT_TRUE(error < 1.e-3 * baseline.positionTolerance);
            previousError = error;
            }
            // Near project center, approximation should be tight
            {
            //=====
            arbitraryDBPoint = DPoint3d::From(1.0, 1.0, 0.0);
            placement.GetTransform().Multiply(arbitraryDBPoint, arbitraryDBPoint);
            double error = testPositionAndDistanceHelper(arbitraryDBPoint, baseline.positionTolerance, baseline.ecefNearTolerance);
            EXPECT_TRUE(error > previousError);
            double newError = std::max(previousError, error);

            //=====
            arbitraryDBPoint = DPoint3d::From(1.0, 0.0, 0.0);
            placement.GetTransform().Multiply(arbitraryDBPoint, arbitraryDBPoint);
            error = testPositionAndDistanceHelper(arbitraryDBPoint, baseline.positionTolerance, baseline.ecefNearTolerance);
            EXPECT_TRUE(error > previousError);
            newError = std::max(previousError, error);

            //=====
            arbitraryDBPoint = DPoint3d::From(0.0, 1.0, 0.0);
            placement.GetTransform().Multiply(arbitraryDBPoint, arbitraryDBPoint);
            error = testPositionAndDistanceHelper(arbitraryDBPoint, baseline.positionTolerance, baseline.ecefNearTolerance);
            EXPECT_TRUE(error > previousError);
            newError = std::max(previousError, error);

            previousError = newError;
            }
            // Far from project center, approximation should be less accurate
            {
            arbitraryDBPoint = DPoint3d::From(2000.0, 0.0, 0.0);
            placement.GetTransform().Multiply(arbitraryDBPoint, arbitraryDBPoint);
            double error = testPositionAndDistanceHelper(arbitraryDBPoint, 1.e+3 * baseline.positionTolerance, baseline.ecefFarTolerance);
            EXPECT_TRUE(error > previousError);
            double newError = std::max(previousError, error);

            arbitraryDBPoint = DPoint3d::From(0.0, 2000.0, 0.0);
            placement.GetTransform().Multiply(arbitraryDBPoint, arbitraryDBPoint);
            error = testPositionAndDistanceHelper(arbitraryDBPoint, 1.e+3 * baseline.positionTolerance, baseline.ecefFarTolerance);
            EXPECT_TRUE(error > previousError);
            newError = std::max(previousError, error);

            previousError = newError;
            }
            // Very far from project center, approximation should be alot less accurate
            {
            arbitraryDBPoint = DPoint3d::From(100000.0, 0.0, 0.0);
            placement.GetTransform().Multiply(arbitraryDBPoint, arbitraryDBPoint);
            double error = testPositionAndDistanceHelper(arbitraryDBPoint, 1.e+6 * baseline.positionTolerance, baseline.ecefVeryFarTolerance);
            EXPECT_TRUE(error > previousError);

            arbitraryDBPoint = DPoint3d::From(0.0, 100000.0, 0.0);
            placement.GetTransform().Multiply(arbitraryDBPoint, arbitraryDBPoint);
            error = testPositionAndDistanceHelper(arbitraryDBPoint, 1.e+6 * baseline.positionTolerance, baseline.ecefVeryFarTolerance);
            EXPECT_TRUE(error > previousError);
            }
            }
        }

struct LocationTestData
    {
    // Setup data
    WString description;
    Utf8String gcsCode;
    DPoint3d origin;

    double originTolerance;
    double testPointToleranceNonRigid; // yields to more accurate results
    double testPointToleranceNormalizedAndRigid;
    };

LocationTestData locations[] = {
        {
        L"GCS with strong distortions, origin somewhere in Salt Lake City",
        "EPSG:3857",
        {-12460190.505, 4972163.139, 1289.287},
        0.001,
        0.2,
        340.0
        },
        {
        L"Normally used GCS, origin somewhere in Salt Lake City",
        "UTM84-12N",
        {421310.659, 4508873.947, 1289.296},
        0.001,
        0.2,
        0.7
        }
    };
/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
TEST_F(BaseECEFLocationTests, EffectOfNormalizationAndOrthogonalization)
    {
    ASSERT_TRUE(InitGeoCoord());

    for (const auto& baseline : locations)
        {
        GeoCoordinates::BaseGCSPtr theGCS = GeoCoordinates::BaseGCS::CreateGCS(baseline.gcsCode.c_str());
        theGCS->SetVerticalDatumCode(GeoCoordinates::vdcGeoid);

        ASSERT_TRUE(theGCS.IsValid() && theGCS->IsValid());

        auto modelOrigin = baseline.origin;
        auto modelTestPoint = DPoint3d::From(modelOrigin.x + 1000.0, modelOrigin.y + 1000.0, baseline.origin.z);

        GeoPoint modelOriginLatLong;
        theGCS->LatLongFromCartesian(modelOriginLatLong, modelOrigin);

        // Compute ground truth ECEF points
        DPoint3d ecefOrigin, ecefTestPoint;
        theGCS->ECEFFromCartesian(ecefOrigin, modelOrigin);
        theGCS->ECEFFromCartesian(ecefTestPoint, modelTestPoint);

        // Compute model coordinates to ECEF transforms...
        // ... non rigid transform
        EcefLocation ecefLocation(modelOriginLatLong, modelOrigin, &*theGCS);
        DVec3d zVector = DVec3d::FromNormalizedCrossProduct(ecefLocation.m_xVector, ecefLocation.m_yVector);
        auto rMatrix = RotMatrix::FromColumnVectors(ecefLocation.m_xVector, ecefLocation.m_yVector, zVector);
        auto ecefTransNonRigid = Transform::From(rMatrix, ecefLocation.m_origin);

        auto rawEcefTransform = ecefTransNonRigid;
        rawEcefTransform.TranslateInLocalCoordinates(rawEcefTransform, modelOrigin.x, modelOrigin.y, modelOrigin.z);


        // ... rigid transform
        auto rigidMatrix = rMatrix;
        rigidMatrix.SquareAndNormalizeColumns(rigidMatrix, 0, 1);
        auto ecefTransRigid = rawEcefTransform;
        ecefTransRigid.SetMatrix(rigidMatrix);
        ecefTransRigid.TranslateInLocalCoordinates(ecefTransRigid, -modelOrigin.x, -modelOrigin.y, -modelOrigin.z);

        // ... normalized transform
        auto xVectorNorm = ecefLocation.m_xVector;
        xVectorNorm.Normalize();
        auto yVectorNorm = ecefLocation.m_yVector;
        yVectorNorm.Normalize();
        zVector = DVec3d::FromNormalizedCrossProduct(xVectorNorm, yVectorNorm);
        auto normalizedMatrix = RotMatrix::FromColumnVectors(xVectorNorm, yVectorNorm, zVector);
        auto ecefTransNormalized = rawEcefTransform;
        ecefTransNormalized.SetMatrix(normalizedMatrix);
        ecefTransNormalized.TranslateInLocalCoordinates(ecefTransNormalized, -modelOrigin.x, -modelOrigin.y, -modelOrigin.z);

        // Compute ECEF origin from computed linear transforms (no error)
        DPoint3d ecefOriginNonRigid, ecefOriginRigid, ecefOriginNormalized;
        ecefTransNonRigid.Multiply(ecefOriginNonRigid, modelOrigin);
        ecefTransRigid.Multiply(ecefOriginRigid, modelOrigin);
        ecefTransNormalized.Multiply(ecefOriginNormalized, modelOrigin);

        EXPECT_NEAR(ecefOriginNonRigid.Distance(ecefOrigin),   0.0, baseline.originTolerance);
        EXPECT_NEAR(ecefOriginRigid.Distance(ecefOrigin),      0.0, baseline.originTolerance);
        EXPECT_NEAR(ecefOriginNormalized.Distance(ecefOrigin), 0.0, baseline.originTolerance);

        // Compute ECEF test point from computed linear transforms (errors due to earth curvature, distortions, etc...)
        DPoint3d ecefTestPointNonRigid, ecefTestPointRigid, ecefTestPointNormalized;
        ecefTransNonRigid.Multiply(ecefTestPointNonRigid, modelTestPoint);
        ecefTransRigid.Multiply(ecefTestPointRigid, modelTestPoint);
        ecefTransNormalized.Multiply(ecefTestPointNormalized, modelTestPoint);

        EXPECT_LT(ecefTestPointNonRigid.Distance(ecefTestPoint), baseline.testPointToleranceNonRigid);
        EXPECT_GT(ecefTestPointRigid.Distance(ecefTestPoint), baseline.testPointToleranceNormalizedAndRigid);
        EXPECT_GT(ecefTestPointNormalized.Distance(ecefTestPoint), baseline.testPointToleranceNormalizedAndRigid);

        // Compare transforms relative to baseline ECEF test point (non rigid is more accurate)
        auto nonRigidDistance = ecefTestPointNonRigid.Distance(ecefTestPoint);
        auto rigidDistance = ecefTestPointRigid.Distance(ecefTestPoint);
        auto normalizedDistance = ecefTestPointNormalized.Distance(ecefTestPoint);

        EXPECT_TRUE(nonRigidDistance < rigidDistance);
        EXPECT_TRUE(nonRigidDistance < normalizedDistance);
        }
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
TEST_F(BaseECEFLocationTests, EffectOfTangentVSSecantPlanes)
    {

    // This test compares a few ways to compute ECEF location starting from a specified GCS and an
    // origin point within this GCS. The following details are adapted from the text found here:
    // https://www.geometrictools.com/Documentation/ConvertingBetweenCoordinateSystems.pdf
    // The tests below all begin by computing an affine transformation from GCS coordinates to ECEF
    // coordinates by first computing a list of linearly independent directions from the selected model
    // origin which forms a basis for R^3. Then any point p in R^3 can be written as p = A*x where the columns of A
    // are the 3 linearly independent directions and x is a vector reprensenting the coordinates of the point
    // in the local frame. If we repeat this process to compute a local frame in ECEF, then any point y in R^3 can
    // be expressed as y = A_ECEF * x (the local frame is being scaled, rotated and translated by using the same
    // coefficient vector x). Combining this with p = A*x we get y = A_ECEF * A^(-1) * p. The matrix
    // A_ECEF * A^-1 reprensents a linear transform form local GCS coordinates to ECEF coordinates.

    ASSERT_TRUE(InitGeoCoord());

    for (const auto& baseline : locations)
        {
        GeoCoordinates::BaseGCSPtr theGCS = GeoCoordinates::BaseGCS::CreateGCS(baseline.gcsCode.c_str());
        theGCS->SetVerticalDatumCode(GeoCoordinates::vdcGeoid);

        ASSERT_TRUE(theGCS.IsValid() && theGCS->IsValid());

        Transform tangent1, tangent2, secant;
        auto modelOrigin = baseline.origin;
        { // secant plane (PowerPlatform computes frame based on root node extent which could be large)
        auto eastPoint = DPoint3d::From(modelOrigin.x + 5000.0, modelOrigin.y, baseline.origin.z);
        auto northPoint = DPoint3d::From(modelOrigin.x, modelOrigin.y + 5000.0, baseline.origin.z);
        auto elevationPoint = DPoint3d::From(modelOrigin.x, modelOrigin.y, baseline.origin.z + 5000.0);

        DPoint3d ecefOrigin, ecefX, ecefY, ecefZ;
        theGCS->ECEFFromCartesian(ecefOrigin, modelOrigin);
        theGCS->ECEFFromCartesian(ecefX, eastPoint);
        theGCS->ECEFFromCartesian(ecefY, northPoint);
        theGCS->ECEFFromCartesian(ecefZ, elevationPoint);

        Transform frameA, frameAInverse;
        frameA.InitFrom4Points(modelOrigin, eastPoint, northPoint, elevationPoint);
        frameAInverse.InverseOf(frameA);

        secant.InitFrom4Points(ecefOrigin, ecefX, ecefY, ecefZ);

        secant = secant.FromProduct(secant, frameAInverse);
        }
        { // tangent plane version 1 (PowerPlatform's formula)
        auto eastPoint = DPoint3d::From(modelOrigin.x + 1.0, modelOrigin.y, baseline.origin.z);
        auto northPoint = DPoint3d::From(modelOrigin.x, modelOrigin.y + 1.0, baseline.origin.z);
        auto elevationPoint = DPoint3d::From(modelOrigin.x, modelOrigin.y, baseline.origin.z + 1.0);

        DPoint3d ecefOrigin, ecefX, ecefY, ecefZ;
        theGCS->ECEFFromCartesian(ecefOrigin, modelOrigin);
        theGCS->ECEFFromCartesian(ecefX, eastPoint);
        theGCS->ECEFFromCartesian(ecefY, northPoint);
        theGCS->ECEFFromCartesian(ecefZ, elevationPoint);

        Transform frameA, frameAInverse;
        frameA.InitFrom4Points(modelOrigin, eastPoint, northPoint, elevationPoint);
        frameAInverse.InverseOf(frameA);

        tangent1.InitFrom4Points(ecefOrigin, ecefX, ecefY, ecefZ);

        tangent1 = tangent1.FromProduct(tangent1, frameAInverse);
        }
        { // tangent plane version 2 (connector's formula, equivalent to version 1, optimised to avoid matrix inversion)
        auto eastPoint = DPoint3d::From(modelOrigin.x + 1.0, modelOrigin.y, baseline.origin.z);
        auto northPoint = DPoint3d::From(modelOrigin.x, modelOrigin.y + 1.0, baseline.origin.z);
        auto elevationPoint = DPoint3d::From(modelOrigin.x, modelOrigin.y, baseline.origin.z + 1.0);

        DPoint3d ecefOrigin, ecefX, ecefY;
        theGCS->ECEFFromCartesian(ecefOrigin, modelOrigin);
        theGCS->ECEFFromCartesian(ecefX, eastPoint);
        theGCS->ECEFFromCartesian(ecefY, northPoint);

        DVec3d xVector, yVector, zVector;
        xVector.DifferenceOf(ecefX, ecefOrigin);
        yVector.DifferenceOf(ecefY, ecefOrigin);
        zVector = DVec3d::FromNormalizedCrossProduct(xVector, yVector);
        RotMatrix rMatrix = RotMatrix::FromColumnVectors(xVector, yVector, zVector);

        tangent2 = Transform::From(rMatrix, ecefOrigin);
        tangent2.TranslateInLocalCoordinates(tangent2, -modelOrigin.x, -modelOrigin.y, -modelOrigin.z);
        }

        // Compare values at distant point. Tangent plane should be more precise close to the
        // chosen origin point (first part), up to about half way through the distance chosen to compute
        // the secant plane in the positive direction, where the earth surface begins to curve back
        // towards the secant plane (second part).
        {
        auto modelTestPoint = DPoint3d::From(modelOrigin.x + 1000.0, modelOrigin.y + 1000.0, baseline.origin.z);
        DPoint3d secantTestPoint, tangent1TestPoint, tangent2TestPoint, groundTruthTestPoint;
        secant.Multiply(secantTestPoint, modelTestPoint);
        tangent1.Multiply(tangent1TestPoint, modelTestPoint);
        tangent2.Multiply(tangent2TestPoint, modelTestPoint);
        theGCS->ECEFFromCartesian(groundTruthTestPoint, modelTestPoint);

        auto secantError = secantTestPoint.Distance(groundTruthTestPoint);
        auto tangentError1 = tangent1TestPoint.Distance(groundTruthTestPoint);
        auto tangentError2 = tangent2TestPoint.Distance(groundTruthTestPoint);

        EXPECT_TRUE(tangentError1 < secantError);
        EXPECT_TRUE(tangentError2 < secantError);
        EXPECT_NEAR(tangentError1, tangentError2, 0.0001);
        }
        {
        auto modelTestPoint = DPoint3d::From(modelOrigin.x + 3000.0, modelOrigin.y + 3000.0, baseline.origin.z);
        DPoint3d secantTestPoint, tangent1TestPoint, tangent2TestPoint, groundTruthTestPoint;
        secant.Multiply(secantTestPoint, modelTestPoint);
        tangent1.Multiply(tangent1TestPoint, modelTestPoint);
        tangent2.Multiply(tangent2TestPoint, modelTestPoint);
        theGCS->ECEFFromCartesian(groundTruthTestPoint, modelTestPoint);

        auto secantError = secantTestPoint.Distance(groundTruthTestPoint);
        auto tangentError1 = tangent1TestPoint.Distance(groundTruthTestPoint);
        auto tangentError2 = tangent2TestPoint.Distance(groundTruthTestPoint);

        EXPECT_TRUE(tangentError1 > secantError);
        EXPECT_TRUE(tangentError2 > secantError);
        EXPECT_NEAR(tangentError1, tangentError2, 0.0001);
        }
        }

    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
TEST_F(BaseECEFLocationTests, EffectOfElevation)
    {
    ASSERT_TRUE(InitGeoCoord());

    for (const auto& baseline : locations)
        {
        GeoCoordinates::BaseGCSPtr theGCS = GeoCoordinates::BaseGCS::CreateGCS(baseline.gcsCode.c_str());
        theGCS->SetVerticalDatumCode(GeoCoordinates::vdcGeoid);

        ASSERT_TRUE(theGCS.IsValid() && theGCS->IsValid());

        // t: tangent plane at model origin point
        // t_g: tangent plane using ground elevation ( z = 0 )
        Transform t, t_g;
        auto modelOrigin = baseline.origin;

        { // Compute tangent plane at model origin point
        auto eastPoint =        DPoint3d::From(modelOrigin.x + 1.0, modelOrigin.y,  modelOrigin.z);
        auto northPoint =       DPoint3d::From(modelOrigin.x, modelOrigin.y + 1.0,  modelOrigin.z);
        auto elevationPoint =   DPoint3d::From(modelOrigin.x, modelOrigin.y,        modelOrigin.z + 1.0);

        DPoint3d ecefOrigin, ecefX, ecefY, ecefZ;
        theGCS->ECEFFromCartesian(ecefOrigin, modelOrigin);
        theGCS->ECEFFromCartesian(ecefX, eastPoint);
        theGCS->ECEFFromCartesian(ecefY, northPoint);
        theGCS->ECEFFromCartesian(ecefZ, elevationPoint);

        Transform frameA, frameAInverse;
        frameA.InitFrom4Points(modelOrigin, eastPoint, northPoint, elevationPoint);
        frameAInverse.InverseOf(frameA);

        t.InitFrom4Points(ecefOrigin, ecefX, ecefY, ecefZ);

        t = t.FromProduct(t, frameAInverse);
        }

        { // Compute tangent plane using ground elevation ( z = 0 )
        auto origin = modelOrigin;
        origin.z = 0.0;

        auto eastPoint = DPoint3d::From(origin.x + 1.0, origin.y, origin.z);
        auto northPoint = DPoint3d::From(origin.x, origin.y + 1.0, origin.z);
        auto elevationPoint = DPoint3d::From(origin.x, origin.y, origin.z + 1.0);

        DPoint3d ecefOrigin, ecefX, ecefY, ecefZ;
        theGCS->ECEFFromCartesian(ecefOrigin, origin);
        theGCS->ECEFFromCartesian(ecefX, eastPoint);
        theGCS->ECEFFromCartesian(ecefY, northPoint);
        theGCS->ECEFFromCartesian(ecefZ, elevationPoint);

        Transform frameA, frameAInverse;
        frameA.InitFrom4Points(origin, eastPoint, northPoint, elevationPoint);
        frameAInverse.InverseOf(frameA);

        t_g.InitFrom4Points(ecefOrigin, ecefX, ecefY, ecefZ);

        t_g = t_g.FromProduct(t_g, frameAInverse);
        }

        // Transforms should reproject the model origin at the ECEF model origin
        DPoint3d modelOrigin_ecef, modelOrigin_ecef_g, groundTruthModelOrigin_ecef;
        t.Multiply(modelOrigin_ecef, modelOrigin);
        t_g.Multiply(modelOrigin_ecef_g, modelOrigin);
        theGCS->ECEFFromCartesian(groundTruthModelOrigin_ecef, modelOrigin);

        EXPECT_NEAR(modelOrigin_ecef.Distance(modelOrigin_ecef_g), 0.0, 0.0001);
        EXPECT_NEAR(modelOrigin_ecef.Distance(groundTruthModelOrigin_ecef), 0.0, 0.0001);

        // Test transforms at distant point...
        // ... setup data
        auto testPoint = DPoint3d::From(modelOrigin.x + 1000.0, modelOrigin.y + 1000.0, modelOrigin.z);
        auto groundTestPoint = DPoint3d::From(testPoint.x, testPoint.y, 0.0);
        DPoint3d testPoint_ecef, testPoint_ecef_g, groundTruthTestPoint_ecef;
        t.Multiply(testPoint_ecef, testPoint);
        t_g.Multiply(testPoint_ecef_g, testPoint);
        theGCS->ECEFFromCartesian(groundTruthTestPoint_ecef, testPoint);

        // ... Transform t yields more precise results than t_g with respect to the ellipsoid passing through the model origin
        auto error_t = testPoint_ecef.Distance(groundTruthTestPoint_ecef);
        auto error_t_g = testPoint_ecef_g.Distance(groundTruthTestPoint_ecef);
        EXPECT_TRUE(error_t < error_t_g);

        // ... Elevation vector is perpendicular to both tangent planes
        DPoint3d groundTestPoint_ecef_g;
        t_g.Multiply(groundTestPoint_ecef_g, groundTestPoint);

        DVec3d elevation_v;
        elevation_v.DifferenceOf(testPoint_ecef_g, groundTestPoint_ecef_g);
        {
        auto tangent_direction = t_g.ColumnX();
        auto dot = tangent_direction.DotProduct(elevation_v) / ( tangent_direction.Magnitude() * elevation_v.Magnitude() );
        EXPECT_NEAR(dot, 0.0, 0.0001);
        }
        {
        auto tangent_direction = t_g.ColumnY();
        auto dot = tangent_direction.DotProduct(elevation_v) / ( tangent_direction.Magnitude() * elevation_v.Magnitude() );
        EXPECT_NEAR(dot, 0.0, 0.0001);
        }

        // ... Because of the previous fact, t_g maps to points that are closer than those mapped by t
        EXPECT_TRUE(testPoint_ecef.Distance(modelOrigin_ecef) > testPoint_ecef_g.Distance(modelOrigin_ecef));

        // t and t_g have near parallel axes...
        { // ...X
        auto tangent_direction = t.ColumnX();
        auto tangent_direction_g = t_g.ColumnX();
        auto dot = tangent_direction.DotProduct(tangent_direction_g) / ( tangent_direction.Magnitude() * tangent_direction_g.Magnitude() );
        EXPECT_NEAR(dot, 1.0, 1.e-6);
        }
        { // ...Y
        auto tangent_direction = t.ColumnY();
        auto tangent_direction_g = t_g.ColumnY();
        auto dot = tangent_direction.DotProduct(tangent_direction_g) / ( tangent_direction.Magnitude() * tangent_direction_g.Magnitude() );
        EXPECT_NEAR(dot, 1.0, 1.e-6);
        }
        { // ...Z
        auto tangent_direction = t.ColumnZ();
        auto tangent_direction_g = t_g.ColumnZ();
        auto dot = tangent_direction.DotProduct(tangent_direction_g) / ( tangent_direction.Magnitude() * tangent_direction_g.Magnitude() );
        EXPECT_NEAR(dot, 1.0, 1.e-6);
        }

        // The projection on the tangent plane is simply the extension of the line passing through the
        // center of the earth and the expected ECEF point all the way to the intersection point on the
        // tangent plane t(P). Therefore the test point vector is parallel to the expected test point vector.
        auto testPointAngle = testPoint_ecef.DotProduct(groundTruthTestPoint_ecef) / ( testPoint_ecef.Magnitude() * groundTruthTestPoint_ecef.Magnitude());
        EXPECT_NEAR(testPointAngle, 1.0, 1.e-6);

        // Tangent plane based on the model origin height will be more precise relative to the model origin height ellipsoid as long as the
        // ratio of the error computed here is less than 0.5. This can be shown by using the Pythagorean theorem on the right angle triangle formed
        // by t(P), t_g(P) and t_g((Px, Py, 0).
        auto deltaTestPointECEFGroundTruthECEF = testPoint_ecef.Distance(groundTruthTestPoint_ecef);
        auto deltaTestPointGroundECEFGroundTruthECEF = groundTestPoint_ecef_g.Distance(groundTruthTestPoint_ecef);
        auto ratio1 = deltaTestPointECEFGroundTruthECEF / ( deltaTestPointECEFGroundTruthECEF + deltaTestPointGroundECEFGroundTruthECEF );
        auto ratio2 = deltaTestPointGroundECEFGroundTruthECEF / ( deltaTestPointECEFGroundTruthECEF + deltaTestPointGroundECEFGroundTruthECEF );

        EXPECT_TRUE(ratio1 < 0.5 && ratio1 < ratio2);
        }

    }

Utf8String testValuesCorrect[] = {
R"X({"horizontalCRS" : {"id" : "UTM84-10N"}, "verticalCRS" : {"id" : "GEOID"}})X",
R"X({"horizontalCRS" : {"id" : "UTM83-10"}, "verticalCRS" : {"id" : "NAVD88"}})X",
R"X({"horizontalCRS" : {"id" : "UTM84-10N"}, "verticalCRS" : {"id" : "GEOID"}})X",
R"X({"horizontalCRS" : {"epsg" : 27700} , "verticalCRS" : {"id" : "GEOID"}})X",
R"X({"horizontalCRS" : {"epsg" : 3857}, "verticalCRS" : {"id" : "ELLIPSOID"}})X",
R"X({"horizontalCRS" : {"id" : "GRMNY-S5"}, "verticalCRS" : {"id" : "LOCAL_ELLIPSOID"}})X",
// NOTE: the comma above was missing, so this literal used to be concatenated onto the previous one
// and this case silently never ran - which is also why the malformed JSON below (a trailing comma
// after "UTM84-10N" and a missing closing brace) went unnoticed. Both are fixed here; trailing
// content after the first complete value is rejected with kParseErrorDocumentRootNotSingular.
R"X({
   "additionalTransform" : {
      "helmert2DWithZOffset" : {
         "rotDeg" : 90.0,
         "scale" : 1.0,
         "translationX" : 0.0,
         "translationY" : -20.0,
         "translationZ" : 300.0
      }
   },
   "horizontalCRS" : {
      "id" : "UTM84-10N"
   },
   "verticalCRS" : {
      "id" : "GEOID"
   }})X",
R"X({ "horizontalCRS": {
    "id": "TESTGCS7",
        "description" : "USES CUSTOM DATUM (TEST-GRID)",
        "source" : "EPSG:2165",
        "deprecated" : false,
        "epsg" : 0,
        "datumId" : "TEST-GRID",
        "datum" : {
        "id": "TEST-GRID",
            "description" : "TEST GRID - Uses custom ell but custom transfo",
            "deprecated" : false,
            "source" : "Emmo",
            "epsg" : 0,
            "ellipsoidId" : "CustomEllipsoid1",
            "ellipsoid" : {
            "id": "CustomEllipsoid1",
                "description" : "Custom Ellipsoid1 Description",
                "source" : "Custom Ellipsoid1 Source",
                "equatorialRadius" : 6378171.0,
                "polarRadius" : 6356795.719195306
            },
            "transforms": [
                {
                "method": "GridFiles",
                    "sourceEllipsoidId" : "CustomEllipsoid1",
                    "sourceEllipsoid" : {
                    "id": "CustomEllipsoid1",
                        "equatorialRadius" : 6378171.0,
                        "polarRadius" : 6356795.719195306
                    },
                    "targetEllipsoidId" : "WGS84",
                    "targetEllipsoid" : {
                        "id": "WGS84"
                    },
                    "gridFile" : {
                            "files": [
                            {
                                "fileName": "./Australia/Agd66/A66National(13.09.01).gsb",
                                    "format" : "NTv2",
                                    "direction" : "Direct"
                            }
                            ]
                        }
            }
            ]
    },
        "unit": "Meter",
        "projection" : {
        "method": "TransverseMercator",
            "centralMeridian" : 143,
            "latitudeOfOrigin" : 0,
            "scaleFactor" : 0.9996,
            "falseEasting" : 500000.0,
            "falseNorthing" : 10000000.0
    },
    "extent": {
      "southWest": {
        "latitude": 3.9,
        "longitude": -7.55
      },
      "northEast": {
        "latitude": 5.13,
        "longitude": -2.75
      }
    }
},
   "verticalCRS" : {
      "id" : "GEOID"
   }} )X"
};
/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
class SetAndGetDgnGeoCoord : public DgnDbTestFixture
    {
protected:
    static void VerifyCachedHorizontalCrs(DgnDbR db, Utf8CP expected)
        {
        auto gcs = db.GeoLocation().GetDgnGCS();
        EXPECT_EQ(gcs, DgnGCS::FromProject(db));
        if (nullptr == expected)
            EXPECT_EQ(nullptr, gcs);
        else
            {
            ASSERT_NE(nullptr, gcs);
            Utf8String name;
            EXPECT_STREQ(expected, gcs->GetDisplayName(name));
            }
        }

    DbResult FailGeolocationUnitsWrite()
        {
        return m_db->ExecuteDdl("CREATE TEMP TRIGGER fail_geolocation_units BEFORE INSERT ON be_Prop "
            "WHEN NEW.Namespace='dgn_Db' AND NEW.Name='Units' BEGIN SELECT RAISE(ABORT,'test write failure'); END");
        }

    static GeoCoordinates::BaseGCSPtr CreateCustomVerticalGcs(Utf8CP name)
        {
        BeJsDocument verticalCrs;
        verticalCrs["crsName"] = name;
        verticalCrs["datumName"] = name;
        verticalCrs["type"] = "GEOID";
        verticalCrs["units"] = "Meter";
        verticalCrs["extent"]["southWest"]["latitude"] = -90.0;
        verticalCrs["extent"]["southWest"]["longitude"] = -180.0;
        verticalCrs["extent"]["northEast"]["latitude"] = 90.0;
        verticalCrs["extent"]["northEast"]["longitude"] = 180.0;
        verticalCrs["transforms"][0]["target"] = "WGS84";
        verticalCrs["transforms"][0]["nullTransform"].SetNull();

        auto gcs = GeoCoordinates::BaseGCS::CreateGCS("LL84");
        Utf8String errorMessage;
        if (!gcs.IsValid() || SUCCESS != gcs->FromVerticalJson(verticalCrs, errorMessage))
            return nullptr;

        return gcs;
        }
    };

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
TEST_F(SetAndGetDgnGeoCoord, SetAndGetAndCompare)
    {

    for (Utf8String theJson : testValuesCorrect)
        {
        Utf8String errorMessage;

        ASSERT_TRUE(InitGeoCoord());

        DgnDbPtr dgnProj;

        BeFileName dgndbFileName;
        BeTest::GetHost().GetOutputRoot(dgndbFileName);
        dgndbFileName.AppendToPath(L"MyFile.ibim");

        if (BeFileName::DoesPathExist(dgndbFileName))
            BeFileName::BeDeleteFile(dgndbFileName);

        DbResult status;
        CreateDgnDbParams params("Test");
        dgnProj = DgnDb::CreateIModel(&status, BeFileName(dgndbFileName.GetNameUtf8().c_str()), params);

        GeoCoordinates::BaseGCSPtr theNewGCS = GeoCoordinates::BaseGCS::CreateGCS();

        ASSERT_TRUE(theNewGCS.IsValid());

        BeJsDocument theJsonDoc;
        theJsonDoc.Parse(theJson);
        ASSERT_TRUE(SUCCESS == theNewGCS->FromJson(theJsonDoc, errorMessage));

        ASSERT_TRUE(theNewGCS->IsValid());

        auto& geolocation = dgnProj->GeoLocation();
        ASSERT_EQ(nullptr, geolocation.GetDgnGCS());

        geolocation.SetGCS(theNewGCS.get());

        geolocation.Save();
        ASSERT_NE(nullptr, geolocation.GetDgnGCS());

        dgnProj->SaveChanges();
        dgnProj->CloseDb();

        DgnDbPtr reOpenedProj = DgnDb::OpenIModelDb(&status, BeFileName(dgndbFileName.GetNameUtf8().c_str()), DgnDb::OpenParams(Db::OpenMode::Readonly));

        DgnGeoLocation& storedGeoLocation = reOpenedProj->GeoLocation();

        DgnGCS* theGCS = storedGeoLocation.GetDgnGCS();

        ASSERT_TRUE(theGCS->IsEquivalent(*theNewGCS));
        }

    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
TEST_F(SetAndGetDgnGeoCoord, ReadsLegacyHorizontalCrsFixtures)
    {
    ASSERT_TRUE(InitGeoCoord());
    auto namedHeight = CreateCustomVerticalGcs("Legacy fixture height");
    ASSERT_TRUE(namedHeight.IsValid());
    BeJsDocument vertical;
    ASSERT_EQ(SUCCESS, namedHeight->ToVerticalJson(vertical["verticalCRS"]));

    for (bool withVerticalJson : {false, true})
        {
        BeFileName fileName;
        BeTest::GetHost().GetOutputRoot(fileName);
        fileName.AppendToPath(withVerticalJson ? L"Type66WithVerticalJson.ibim" : L"Type66Only.ibim");
        if (BeFileName::DoesPathExist(fileName))
            BeFileName::BeDeleteFile(fileName);

        DbResult dbStatus;
        auto project = DgnDb::CreateIModel(&dbStatus, fileName, CreateDgnDbParams("Legacy horizontal CRS"));
        ASSERT_TRUE(project.IsValid());
        DPoint3d origin = DPoint3d::From(100, 200, 300);
        project->GeoLocation().SetGlobalOrigin(origin);
        project->GeoLocation().Save();

        auto source = DgnGCS::CreateGCS("UTM84-10N", *project);
        ASSERT_TRUE(source.IsValid() && source->IsValid());
        Utf8String error;
        ASSERT_EQ(SUCCESS, source->FromVerticalJson(vertical["verticalCRS"], error));
        ASSERT_EQ(SUCCESS, source->SetPaperScale(2.5, *project));
        // Write the legacy layout directly so the fixtures do not depend on the current Store implementation.
        short blob[2000];
        uint32_t size;
        ASSERT_EQ(SUCCESS, source->CreateGeoCoordType66(blob, size, *project, true));
        ASSERT_EQ(BE_SQLITE_OK, project->SaveProperty(DgnProjectProperty::DgnGCS(), blob, size));
        if (withVerticalJson)
            {
            MD5 hash;
            vertical["type66Hash"] = hash(blob, size);
            ASSERT_EQ(BE_SQLITE_OK, project->SavePropertyString(DgnProjectProperty::DgnGCSVerticalCRS(), vertical.Stringify()));
            }
        ASSERT_EQ(BE_SQLITE_OK, project->SaveChanges());
        project->CloseDb();

        project = DgnDb::OpenIModelDb(&dbStatus, fileName, DgnDb::OpenParams(Db::OpenMode::Readonly));
        ASSERT_TRUE(project.IsValid());
        auto stored = project->GeoLocation().GetDgnGCS();
        ASSERT_NE(nullptr, stored);
        EXPECT_EQ(2.5, stored->GetPaperScale());
        DPoint3d cartesian;
        stored->CartesianFromUors(cartesian, DPoint3d::From(101, 202, 303));
        EXPECT_NEAR(0.0, cartesian.Distance(DPoint3d::From(1, 2, 3)), 1.0e-9);
        GeoPoint meridian = {-123.0, 0.0, 0.0};
        ASSERT_EQ(REPROJECT_Success, stored->CartesianFromLatLong(cartesian, meridian));
        EXPECT_NEAR(500000.0, cartesian.x, 1.0e-6);
        EXPECT_NEAR(0.0, cartesian.y, 1.0e-6);
        BeJsDocument storedVertical;
        ASSERT_EQ(SUCCESS, stored->ToVerticalJson(storedVertical));
        EXPECT_EQ(withVerticalJson, storedVertical["crsName"].asString().Equals("Legacy fixture height"));
        project->CloseDb();

        project = DgnDb::OpenIModelDb(&dbStatus, fileName, DgnDb::OpenParams(Db::OpenMode::ReadWrite));
        ASSERT_TRUE(project.IsValid());
        ASSERT_NE(nullptr, project->GeoLocation().GetDgnGCS());
        ASSERT_EQ(BE_SQLITE_OK, project->SavePropertyString(DgnProjectProperty::Description(), "Unrelated edit"));
        ASSERT_EQ(BE_SQLITE_OK, project->SaveChanges());
        project->CloseDb();

        project = DgnDb::OpenIModelDb(&dbStatus, fileName, DgnDb::OpenParams(Db::OpenMode::Readonly));
        ASSERT_TRUE(project.IsValid());
        EXPECT_FALSE(project->HasProperty(DgnProjectProperty::DgnGCSHorizontalCRS()));
        uint32_t savedSize;
        ASSERT_EQ(BE_SQLITE_ROW, project->QueryPropertySize(savedSize, DgnProjectProperty::DgnGCS()));
        ASSERT_EQ(size, savedSize);
        bvector<Byte> savedBlob(savedSize);
        ASSERT_EQ(BE_SQLITE_ROW, project->QueryProperty(savedBlob.data(), savedSize, DgnProjectProperty::DgnGCS()));
        EXPECT_EQ(0, memcmp(blob, savedBlob.data(), size));
        EXPECT_EQ(withVerticalJson, project->HasProperty(DgnProjectProperty::DgnGCSVerticalCRS()));
        if (withVerticalJson)
            {
            Utf8String savedVertical;
            ASSERT_EQ(BE_SQLITE_ROW, project->QueryProperty(savedVertical, DgnProjectProperty::DgnGCSVerticalCRS()));
            EXPECT_EQ(vertical.Stringify(), savedVertical);
            }
        project->CloseDb();
        }
    }

static Utf8CP const s_twoStepCrs = R"json({
        "horizontalCRS": {
            "id": "TwoStepTM", "unit": "Meter", "datumId": "TwoStepDatum",
            "projection": {"method":"TransverseMercator","centralMeridian":0,"latitudeOfOrigin":0,
                           "scaleFactor":1,"falseEasting":0,"falseNorthing":0},
            "datum": {"id":"TwoStepDatum","ellipsoidId":"WGS84","transforms":[
                {"method":"Geocentric","sourceEllipsoid":{"id":"WGS84"},"targetEllipsoid":{"id":"WGS84"},
                 "geocentric":{"delta":{"x":0,"y":100,"z":0}}},
                {"method":"Geocentric","sourceEllipsoid":{"id":"WGS84"},"targetEllipsoid":{"id":"WGS84"},
                 "geocentric":{"delta":{"x":0,"y":200,"z":0}}}
            ]}
        },
        "verticalCRS": {"id":"ELLIPSOID"},
        "additionalTransform": {"helmert2DWithZOffset":{
            "rotDeg":0,"scale":1,"translationX":10,"translationY":20,"translationZ":30}}
    })json";

TEST_F(SetAndGetDgnGeoCoord, TwoStepHorizontalDatumCannotBeEncodedInType66)
    {
    ASSERT_TRUE(InitGeoCoord());
    SetupSeedProject();
    ASSERT_TRUE(m_db.IsValid());
    BeJsDocument definition(s_twoStepCrs);
    auto gcs = DgnGCS::CreateGCS(*m_db);
    ASSERT_TRUE(gcs.IsValid());
    Utf8String error;
    ASSERT_EQ(SUCCESS, gcs->FromJson(definition, error));
    ASSERT_TRUE(gcs->IsValid());
    auto target = GeoCoordinates::BaseGCS::CreateGCS("LL84");
    ASSERT_TRUE(target.IsValid() && target->IsValid());
    GeoPoint start = {0, 0, 0}, result;
    ASSERT_EQ(REPROJECT_Success, gcs->LatLongFromLatLong(result, start, *target));
    // At the equator and prime meridian, the two translations move ECEF (6378137, 0, 0) to (6378137, 300, 0).
    EXPECT_NEAR(0.00269494585, result.longitude, 1.0e-9);
    EXPECT_NEAR(0.0, result.latitude, 1.0e-9);
    DPoint3d local;
    ASSERT_EQ(REPROJECT_Success, gcs->CartesianFromLatLong(local, start));
    EXPECT_NEAR(0.0, local.Distance(DPoint3d::From(-10, -20, -30)), 1.0e-6);
    short blob[2000];
    uint32_t size;
    EXPECT_EQ(ERROR, gcs->CreateGeoCoordType66(blob, size, *m_db, true));

    ASSERT_EQ(BE_SQLITE_DONE, m_db->DeleteProperty(DgnProjectProperty::DgnGCS()));
    BeJsDocument vertical;
    vertical["verticalCRS"].From(definition["verticalCRS"]);
    vertical["type66Hash"] = "";
    ASSERT_EQ(BE_SQLITE_OK, m_db->SavePropertyString(DgnProjectProperty::DgnGCSVerticalCRS(), vertical.Stringify()));
    definition.removeMember("verticalCRS");
    definition["type66Hash"] = "";
    definition["paperScale"] = 2.5;
    ASSERT_EQ(BE_SQLITE_OK, m_db->SavePropertyString(DgnProjectProperty::DgnGCSHorizontalCRS(), definition.Stringify()));
    DgnGCS::InvalidateCache(*m_db);
    auto stored = DgnGCS::FromProject(*m_db);
    ASSERT_NE(nullptr, stored);
    EXPECT_EQ(2.5, stored->GetPaperScale());
    ASSERT_EQ(REPROJECT_Success, stored->LatLongFromLatLong(result, start, *target));
    EXPECT_NEAR(0.00269494585, result.longitude, 1.0e-9);
    ASSERT_EQ(REPROJECT_Success, stored->CartesianFromLatLong(local, start));
    EXPECT_NEAR(0.0, local.Distance(DPoint3d::From(-10, -20, -30)), 1.0e-6);
    }

TEST_F(SetAndGetDgnGeoCoord, WritesRepresentableAndJsonOnlyCrs)
    {
    ASSERT_TRUE(InitGeoCoord());
    SetupSeedProject();
    ASSERT_TRUE(m_db.IsValid());
    auto legacy = CreateCustomVerticalGcs("Writer fixture height");
    ASSERT_TRUE(legacy.IsValid());
    auto writeRepresentable = [&]()
        {
        m_db->GeoLocation().SetGCS(legacy.get());
        m_db->GeoLocation().Save();
        uint32_t size;
        ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryPropertySize(size, DgnProjectProperty::DgnGCS()));
        bvector<Byte> blob(size);
        ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryProperty(blob.data(), size, DgnProjectProperty::DgnGCS()));
        auto hash = MD5()(blob.data(), size);
        Utf8String text;
        ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryProperty(text, DgnProjectProperty::DgnGCSHorizontalCRS()));
        BeJsDocument horizontal(text);
        EXPECT_EQ(hash, horizontal["type66Hash"].asString());
        EXPECT_FALSE(horizontal.hasMember("verticalCRS"));
        EXPECT_FALSE(horizontal.hasMember("additionalTransform"));
        EXPECT_FALSE(horizontal.hasMember("paperScale"));
        ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryProperty(text, DgnProjectProperty::DgnGCSVerticalCRS()));
        BeJsDocument vertical(text);
        EXPECT_EQ(hash, vertical["type66Hash"].asString());
        EXPECT_STREQ("Writer fixture height", vertical["verticalCRS"]["crsName"].asCString());
        };
    writeRepresentable();

    auto rich = DgnGCS::CreateGCS(*m_db);
    ASSERT_TRUE(rich.IsValid());
    BeJsDocument definition(s_twoStepCrs);
    Utf8String error;
    ASSERT_EQ(SUCCESS, rich->FromJson(definition, error));
    ASSERT_EQ(SUCCESS, rich->SetVerticalDatumCode(GeoCoordinates::vdcGeoid));
    ASSERT_EQ(SUCCESS, rich->SetPaperScale(2.5, *m_db));
    ASSERT_EQ(SUCCESS, rich->Store(*m_db));
    ASSERT_EQ(BE_SQLITE_OK, m_db->SaveChanges());
    auto fileName = m_db->GetFileName();
    CloseDb();
    DbResult rc;
    m_db = DgnDb::OpenIModelDb(&rc, fileName, DgnDb::OpenParams(Db::OpenMode::ReadWrite));
    ASSERT_TRUE(m_db.IsValid());
    EXPECT_FALSE(m_db->HasProperty(DgnProjectProperty::DgnGCS()));
    Utf8String text;
    ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryProperty(text, DgnProjectProperty::DgnGCSHorizontalCRS()));
    BeJsDocument horizontal(text);
    EXPECT_STREQ("", horizontal["type66Hash"].asCString());
    EXPECT_FALSE(horizontal.hasMember("verticalCRS"));
    ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryProperty(text, DgnProjectProperty::DgnGCSVerticalCRS()));
    BeJsDocument vertical(text);
    EXPECT_STREQ("", vertical["type66Hash"].asCString());
    EXPECT_STREQ("GEOID", vertical["verticalCRS"]["id"].asCString());
    auto stored = DgnGCS::FromProject(*m_db);
    ASSERT_NE(nullptr, stored);
    EXPECT_EQ(2.5, stored->GetPaperScale());
    EXPECT_EQ(GeoCoordinates::vdcGeoid, stored->GetNetVerticalDatumCode());
    GeoPoint start = {0, 0, 0}, result;
    stored->SetReprojectElevation(false); // test the horizontal conversion without requiring geoid grid files
    ASSERT_EQ(REPROJECT_Success, stored->LatLongFromLatLong(result, start, *legacy));
    EXPECT_NEAR(0.00269494585, result.longitude, 1.0e-9);
    DPoint3d local;
    ASSERT_EQ(REPROJECT_Success, stored->CartesianFromLatLong(local, start));
    EXPECT_NEAR(0.0, local.Distance(DPoint3d::From(-10, -20, -30)), 1.0e-6);
    writeRepresentable();
    }

TEST_F(SetAndGetDgnGeoCoord, StoresType66WhenHorizontalJsonCannotRepresentUnits)
    {
    ASSERT_TRUE(InitGeoCoord());
    SetupSeedProject();
    ASSERT_TRUE(m_db.IsValid());
    auto rich = DgnGCS::CreateGCS(*m_db);
    ASSERT_TRUE(rich.IsValid());
    BeJsDocument definition(s_twoStepCrs);
    Utf8String error;
    ASSERT_EQ(SUCCESS, rich->FromJson(definition, error));
    ASSERT_EQ(SUCCESS, rich->Store(*m_db));

    auto trinidad = DgnGCS::CreateGCS("TrinidadGrid", *m_db);
    ASSERT_TRUE(trinidad.IsValid() && trinidad->IsValid());
    ASSERT_EQ(SUCCESS, trinidad->Store(*m_db));
    EXPECT_FALSE(m_db->HasProperty(DgnProjectProperty::DgnGCSHorizontalCRS()));
    uint32_t size;
    ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryPropertySize(size, DgnProjectProperty::DgnGCS()));
    bvector<Byte> original(size);
    ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryProperty(original.data(), size, DgnProjectProperty::DgnGCS()));
    Utf8String originalVertical;
    bool hasVertical = m_db->HasProperty(DgnProjectProperty::DgnGCSVerticalCRS());
    if (hasVertical)
        {
        ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryProperty(originalVertical, DgnProjectProperty::DgnGCSVerticalCRS()));
        }

    // Neither format can store the two-step datum in miles. Leave TrinidadGrid intact.
    ASSERT_EQ(SUCCESS, rich->SetUnitByKeyname("MILE"));
    EXPECT_NE(SUCCESS, rich->Store(*m_db));
    ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryPropertySize(size, DgnProjectProperty::DgnGCS()));
    ASSERT_EQ(original.size(), size);
    bvector<Byte> current(size);
    ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryProperty(current.data(), size, DgnProjectProperty::DgnGCS()));
    EXPECT_EQ(original, current);
    EXPECT_FALSE(m_db->HasProperty(DgnProjectProperty::DgnGCSHorizontalCRS()));
    ASSERT_EQ(hasVertical, m_db->HasProperty(DgnProjectProperty::DgnGCSVerticalCRS()));
    if (hasVertical)
        {
        Utf8String currentVertical;
        ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryProperty(currentVertical, DgnProjectProperty::DgnGCSVerticalCRS()));
        EXPECT_EQ(originalVertical, currentVertical);
        }
    DgnGCS::InvalidateCache(*m_db);
    auto stored = DgnGCS::FromProject(*m_db);
    ASSERT_NE(nullptr, stored);
    EXPECT_STREQ("TrinidadGrid", stored->GetName());
    }

TEST_F(SetAndGetDgnGeoCoord, PreservesEditedProjectionWithDictionaryIdAfterReopen)
    {
    ASSERT_TRUE(InitGeoCoord());
    SetupSeedProject();
    ASSERT_TRUE(m_db.IsValid());
    auto source = GeoCoordinates::BaseGCS::CreateGCS("IN83-W");
    ASSERT_TRUE(source.IsValid() && source->IsValid());
    GeoPoint point = {-87.0, 40.0, 0.0};
    DPoint3d original, edited;
    ASSERT_EQ(REPROJECT_Success, source->CartesianFromLatLong(original, point));
    double const falseEasting = source->GetFalseEasting() + 1000.0;
    ASSERT_EQ(SUCCESS, source->SetFalseEasting(falseEasting));
    ASSERT_EQ(SUCCESS, source->DefinitionComplete());
    ASSERT_EQ(REPROJECT_Success, source->CartesianFromLatLong(edited, point));
    ASSERT_NEAR(1000.0, edited.x - original.x, 1.0e-6);

    m_db->GeoLocation().SetGCS(source.get());
    m_db->GeoLocation().Save();
    ASSERT_TRUE(m_db->HasProperty(DgnProjectProperty::DgnGCS()));
    ASSERT_TRUE(m_db->HasProperty(DgnProjectProperty::DgnGCSHorizontalCRS()));
    ASSERT_EQ(BE_SQLITE_OK, m_db->SaveChanges());
    auto fileName = m_db->GetFileName();
    CloseDb();
    DbResult rc;
    m_db = DgnDb::OpenIModelDb(&rc, fileName, DgnDb::OpenParams(Db::OpenMode::Readonly));
    ASSERT_TRUE(m_db.IsValid());
    auto stored = m_db->GeoLocation().GetDgnGCS();
    ASSERT_NE(nullptr, stored);
    EXPECT_STREQ("IN83-W", stored->GetName());
    EXPECT_EQ(falseEasting, stored->GetFalseEasting());
    DPoint3d reopened;
    ASSERT_EQ(REPROJECT_Success, stored->CartesianFromLatLong(reopened, point));
    EXPECT_NEAR(0.0, edited.Distance(reopened), 1.0e-6);
    }

TEST_F(SetAndGetDgnGeoCoord, PreservesNonstandardQuadrantThroughType66)
    {
    ASSERT_TRUE(InitGeoCoord());
    SetupSeedProject();
    ASSERT_TRUE(m_db.IsValid());
    auto gcs = DgnGCS::CreateGCS("UTM84-10N", *m_db);
    ASSERT_TRUE(gcs.IsValid() && gcs->IsValid());
    ASSERT_EQ(SUCCESS, gcs->SetQuadrant(2));
    ASSERT_EQ(SUCCESS, gcs->Store(*m_db));
    EXPECT_FALSE(m_db->HasProperty(DgnProjectProperty::DgnGCSHorizontalCRS()));
    auto stored = DgnGCS::FromProject(*m_db);
    ASSERT_NE(nullptr, stored);
    EXPECT_EQ(2, stored->GetQuadrant());
    }

TEST_F(SetAndGetDgnGeoCoord, FailedCrsWritePreservesPropertiesAndCanBeRetried)
    {
    ASSERT_TRUE(InitGeoCoord());
    SetupSeedProject(Db::OpenMode::ReadWrite, true);
    ASSERT_TRUE(m_db.IsValid());
    ASSERT_TRUE(m_db->Txns().IsTracking());
    auto oldCrs = CreateCustomVerticalGcs("Original height");
    auto newCrs = GeoCoordinates::BaseGCS::CreateGCS("UTM84-11N");
    ASSERT_TRUE(oldCrs.IsValid() && newCrs.IsValid());
    ASSERT_EQ(SUCCESS, newCrs->SetVerticalDatumCode(GeoCoordinates::vdcGeoid));
    auto& geo = m_db->GeoLocation();
    geo.SetGCS(oldCrs.get());
    geo.Save();
    ASSERT_EQ(BE_SQLITE_OK, m_db->SaveChanges());
    Utf8String oldHorizontal, oldVertical, oldUnits;
    ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryProperty(oldHorizontal, DgnProjectProperty::DgnGCSHorizontalCRS()));
    ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryProperty(oldVertical, DgnProjectProperty::DgnGCSVerticalCRS()));
    ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryProperty(oldUnits, DgnProjectProperty::Units()));

    ASSERT_EQ(BE_SQLITE_OK, m_db->SavePropertyString(DgnProjectProperty::Description(), "uncommitted edit"));
    ASSERT_EQ(BE_SQLITE_OK, FailGeolocationUnitsWrite());

    // An atomic update must undo the earlier CRS and extents writes, not leave a pending edit for the next save.
    auto oldExtent = geo.GetProjectExtents();
    auto oldOrigin = geo.GetGlobalOrigin();
    auto oldEcef = geo.GetEcefLocation();
    auto oldGcs = geo.GetDgnGCS();
    auto newExtent = AxisAlignedBox3d(DRange3d::From(-100, -200, -300, 400, 500, 600));
    auto newOrigin = DPoint3d::From(1, 2, 3);
    EcefLocation newEcef(newOrigin, YawPitchRollAngles::FromDegrees(0, 0, 0));
    try
        {
        geo.UpdateAndSave(&newExtent, &newOrigin, &newEcef, newCrs.get());
        FAIL() << "Expected the atomic update to fail at the Units write";
        }
    catch (std::runtime_error const& ex)
        {
        EXPECT_NE(Utf8String::npos, Utf8String(ex.what()).find("Cannot save geographic coordinate system"));
        }
    EXPECT_EQ(oldGcs, geo.GetDgnGCS());
    EXPECT_TRUE(oldOrigin.IsEqual(geo.GetGlobalOrigin()));
    EXPECT_TRUE(oldExtent.IsEqual(geo.GetProjectExtents()));
    EXPECT_EQ(oldEcef.m_isValid, geo.GetEcefLocation().m_isValid);
    EXPECT_TRUE(oldExtent.IsEqual(geo.GetProjectExtents("pullMerge")));

    // Direct native setters, in contrast, deliberately retain a pending edit for retry.
    geo.SetGCS(newCrs.get());
    geo.SetGlobalOrigin(DPoint3d::From(1, 2, 3));
    auto pending = geo.GetDgnGCS();
    try
        {
        geo.Save();
        FAIL() << "Expected the Units write to fail";
        }
    catch (std::runtime_error const& ex)
        {
        EXPECT_NE(Utf8String::npos, Utf8String(ex.what()).find("Cannot save geographic coordinate system"));
        }
    EXPECT_EQ(pending, geo.GetDgnGCS());
    Utf8String text;
    ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryProperty(text, DgnProjectProperty::Description()));
    EXPECT_STREQ("uncommitted edit", text.c_str());
    ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryProperty(text, DgnProjectProperty::Units()));
    EXPECT_EQ(oldUnits, text);
    ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryProperty(text, DgnProjectProperty::DgnGCSHorizontalCRS()));
    EXPECT_EQ(oldHorizontal, text);
    ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryProperty(text, DgnProjectProperty::DgnGCSVerticalCRS()));
    EXPECT_EQ(oldVertical, text);
    uint32_t size;
    ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryPropertySize(size, DgnProjectProperty::DgnGCS()));
    bvector<Byte> blob(size);
    ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryProperty(blob.data(), size, DgnProjectProperty::DgnGCS()));
    EXPECT_EQ(BeJsDocument(oldHorizontal)["type66Hash"].asString(), MD5()(blob.data(), size));
    ASSERT_EQ(BE_SQLITE_OK, m_db->ExecuteDdl("DROP TRIGGER fail_geolocation_units"));
    geo.Save();
    ASSERT_NE(nullptr, geo.GetDgnGCS());
    EXPECT_STREQ("UTM84-11N", geo.GetDgnGCS()->GetName());
    EXPECT_FALSE(m_db->HasProperty(DgnProjectProperty::DgnGCSVerticalCRS()));
    ASSERT_EQ(BE_SQLITE_OK, m_db->AbandonChanges());
    ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryProperty(text, DgnProjectProperty::DgnGCSHorizontalCRS()));
    EXPECT_EQ(oldHorizontal, text);
    }

TEST_F(SetAndGetDgnGeoCoord, FailedGeolocationUpdateLeavesNoChangesetRows)
    {
    ASSERT_TRUE(InitGeoCoord());
    SetupSeedProject(Db::OpenMode::ReadWrite, true);
    ASSERT_TRUE(m_db.IsValid());
    auto& txns = m_db->Txns();
    ASSERT_TRUE(txns.IsTracking());
    auto const description = DgnProjectProperty::Description();
    ASSERT_EQ(BE_SQLITE_OK, m_db->SavePropertyString(description, "Rollback baseline"));
    ASSERT_EQ(BE_SQLITE_OK, FailGeolocationUnitsWrite());
    ASSERT_EQ(BE_SQLITE_OK, m_db->SaveChanges());
    ASSERT_TRUE(txns.StartCreateChangeset().IsValid());
    txns.FinishCreateChangeset(-1);

    auto crs = CreateCustomVerticalGcs("Rolled back height");
    ASSERT_TRUE(crs.IsValid());
    auto extents = AxisAlignedBox3d(DRange3d::From(-100, -200, -300, 400, 500, 600));
    auto origin = DPoint3d::From(1, 2, 3);
    try
        {
        m_db->GeoLocation().UpdateAndSave(&extents, &origin, nullptr, crs.get());
        FAIL() << "Expected the Units write to fail after writing CRS and extents";
        }
    catch (std::runtime_error const& ex)
        {
        EXPECT_NE(Utf8String::npos, Utf8String(ex.what()).find("Cannot save geographic coordinate system"));
        }

    // Commit an unrelated edit without retrying or abandoning the failed update.
    ASSERT_EQ(BE_SQLITE_OK, m_db->SavePropertyString(description, "Unrelated edit"));
    ASSERT_EQ(BE_SQLITE_OK, m_db->SaveChanges());
    auto changeset = txns.StartCreateChangeset("-rollback");
    ASSERT_TRUE(changeset.IsValid());
    ChangesetFileReader reader(changeset->GetFileName(), m_db.get());
    size_t projectPropertyCount = 0;
    for (auto const& change : reader.GetChanges())
        {
        if (!change.GetTableName().EqualsIAscii(BEDB_TABLE_Property))
            continue;

        // be_Prop keys start with Namespace and Name. Updates and deletes carry the key in the old row.
        auto stage = change.IsInsert() ? Changes::Change::Stage::New : Changes::Change::Stage::Old;
        if (!Utf8String(change.GetValue(0, stage).GetValueText()).Equals(description.GetNamespace()))
            continue;
        ++projectPropertyCount;
        EXPECT_STREQ(description.GetName(), change.GetValue(1, stage).GetValueText());
        EXPECT_TRUE(change.IsUpdate());
        }
    EXPECT_EQ(1u, projectPropertyCount);
    txns.FinishCreateChangeset(-1);
    }

TEST_F(SetAndGetDgnGeoCoord, SelectsHorizontalAndVerticalRecordsIndependently)
    {
    ASSERT_TRUE(InitGeoCoord());
    SetupSeedProject();
    ASSERT_TRUE(m_db.IsValid());
    auto legacy = DgnGCS::CreateGCS("UTM84-10N", *m_db);
    ASSERT_TRUE(legacy.IsValid() && legacy->IsValid());
    ASSERT_EQ(SUCCESS, legacy->SetVerticalDatumCode(GeoCoordinates::vdcGeoid));
    short blob[2000];
    uint32_t size;
    ASSERT_EQ(SUCCESS, legacy->CreateGeoCoordType66(blob, size, *m_db, true));
    ASSERT_EQ(BE_SQLITE_OK, m_db->SaveProperty(DgnProjectProperty::DgnGCS(), blob, size));
    auto hash = MD5()(blob, size);
    for (bool useHorizontal : {false, true})
        for (bool useVertical : {false, true})
            {
            BeJsDocument horizontal, vertical;
            horizontal["horizontalCRS"]["id"] = useHorizontal ? "UTM84-11N" : "Invalid stale CRS";
            horizontal["type66Hash"] = useHorizontal ? hash.c_str() : "";
            if (!useHorizontal)
                {
                horizontal["verticalCRS"]["id"] = "ELLIPSOID";
                horizontal["additionalTransform"] = "invalid";
                horizontal["paperScale"] = "invalid";
                }
            vertical["verticalCRS"]["id"] = useVertical ? "ELLIPSOID" : "Invalid stale CRS";
            vertical["type66Hash"] = useVertical ? hash.c_str() : "";
            ASSERT_EQ(BE_SQLITE_OK, m_db->SavePropertyString(DgnProjectProperty::DgnGCSHorizontalCRS(), horizontal.Stringify()));
            ASSERT_EQ(BE_SQLITE_OK, m_db->SavePropertyString(DgnProjectProperty::DgnGCSVerticalCRS(), vertical.Stringify()));
            DgnGCS::InvalidateCache(*m_db);
            auto stored = DgnGCS::FromProject(*m_db);
            ASSERT_NE(nullptr, stored);
            Utf8String displayName;
            EXPECT_STREQ(useHorizontal ? "UTM84-11N" : "UTM84-10N", stored->GetDisplayName(displayName));
            EXPECT_EQ(useVertical ? GeoCoordinates::vdcEllipsoid : GeoCoordinates::vdcGeoid, stored->GetNetVerticalDatumCode());
            }

    ASSERT_EQ(BE_SQLITE_DONE, m_db->DeleteProperty(DgnProjectProperty::DgnGCS()));
    DgnGCS::InvalidateCache(*m_db);
    EXPECT_EQ(nullptr, DgnGCS::FromProject(*m_db));
    }

TEST_F(SetAndGetDgnGeoCoord, IgnoresUnsupportedLegacyType66Version)
    {
    ASSERT_TRUE(InitGeoCoord());
    SetupSeedProject();
    ASSERT_TRUE(m_db.IsValid());
    auto legacy = DgnGCS::CreateGCS("UTM84-10N", *m_db);
    ASSERT_TRUE(legacy.IsValid() && legacy->IsValid());
    short blob[2000];
    uint32_t size;
    ASSERT_EQ(SUCCESS, legacy->CreateGeoCoordType66(blob, size, *m_db, true));
    // The version follows the primary/alternate flag and the 32-bit record size.
    int32_t version = INT32_MAX;
    memcpy(reinterpret_cast<Byte*>(blob) + sizeof(short) + sizeof(int32_t), &version, sizeof(version));
    ASSERT_EQ(BE_SQLITE_OK, m_db->SaveProperty(DgnProjectProperty::DgnGCS(), blob, size));
    DgnGCS::InvalidateCache(*m_db);
    EXPECT_EQ(nullptr, DgnGCS::FromProject(*m_db));
    }

TEST_F(SetAndGetDgnGeoCoord, ReadsType66VerticalCodeWithoutResolvingLegacyDatum)
    {
    ASSERT_TRUE(InitGeoCoord());
    SetupSeedProject();
    ASSERT_TRUE(m_db.IsValid());
    auto legacy = DgnGCS::CreateGCS("UTM84-10N", *m_db);
    ASSERT_TRUE(legacy.IsValid() && legacy->IsValid());
    ASSERT_EQ(SUCCESS, legacy->SetVerticalDatumCode(GeoCoordinates::vdcGeoid));
    short blob[2000];
    uint32_t size;
    ASSERT_EQ(SUCCESS, legacy->CreateGeoCoordType66(blob, size, *m_db, true));

    // Replace the dictionary key without changing the vertical code or the record layout.
    auto bytes = reinterpret_cast<char*>(blob);
    char const key[] = "WGS84";
    auto datum = std::search(bytes, bytes + size, key, key + sizeof(key));
    ASSERT_NE(bytes + size, datum);
    *datum = 'X';
    ASSERT_EQ(BE_SQLITE_OK, m_db->SaveProperty(DgnProjectProperty::DgnGCS(), blob, size));
    ASSERT_EQ(BE_SQLITE_DONE, m_db->DeleteProperty(DgnProjectProperty::DgnGCSVerticalCRS()));
    ASSERT_EQ(BE_SQLITE_DONE, m_db->DeleteProperty(DgnProjectProperty::DgnGCSHorizontalCRS()));
    DgnGCS::InvalidateCache(*m_db);
    EXPECT_EQ(nullptr, DgnGCS::FromProject(*m_db));

    BeJsDocument horizontal;
    horizontal["horizontalCRS"]["id"] = "UTM84-11N";
    horizontal["type66Hash"] = MD5()(blob, size);
    ASSERT_EQ(BE_SQLITE_OK, m_db->SavePropertyString(DgnProjectProperty::DgnGCSHorizontalCRS(), horizontal.Stringify()));
    DgnGCS::InvalidateCache(*m_db);
    auto stored = DgnGCS::FromProject(*m_db);
    ASSERT_NE(nullptr, stored);
    EXPECT_STREQ("UTM84-11N", stored->GetName());
    EXPECT_EQ(GeoCoordinates::vdcGeoid, stored->GetVerticalDatumCode());
    }

TEST_F(SetAndGetDgnGeoCoord, RejectsInvalidHorizontalRecordsWithoutCachingFailure)
    {
    ASSERT_TRUE(InitGeoCoord());
    SetupSeedProject();
    ASSERT_TRUE(m_db.IsValid());
    ASSERT_EQ(BE_SQLITE_DONE, m_db->DeleteProperty(DgnProjectProperty::DgnGCS()));
    ASSERT_EQ(BE_SQLITE_OK, m_db->SavePropertyString(DgnProjectProperty::DgnGCSVerticalCRS(),
        R"json({"verticalCRS":{"id":"GEOID"},"type66Hash":""})json"));
    DgnGCS::InvalidateCache(*m_db);
    EXPECT_EQ(nullptr, DgnGCS::FromProject(*m_db));
    DgnGCS::InvalidateCache(*m_db);

    for (Utf8CP json : {R"json({"horizontalCRS":{"id":"LL84"}})json",
                        R"json({"horizontalCRS":null,"type66Hash":"stale"})json",
                        R"json({"horizontalCRS":{"id":"LL84","epsg":4326,"projection":{"method":"None"}},"type66Hash":""})json",
                        R"json({"horizontalCRS":{"id":"LL84"},"type66Hash":"","verticalCRS":{"id":"ELLIPSOID"}})json",
                        R"json({"horizontalCRS":{"id":"LL84"},"type66Hash":"","paperScale":"2"})json",
                        R"json({"horizontalCRS":{"id":"LL84"},"type66Hash":"","paperScale":0})json",
                        R"json({"horizontalCRS":{"id":"Not-a-real-CRS"},"type66Hash":""})json"})
        {
        ASSERT_EQ(BE_SQLITE_OK, m_db->SavePropertyString(DgnProjectProperty::DgnGCSHorizontalCRS(), json));
        try
            {
            DgnGCS::FromProject(*m_db);
            FAIL() << "Expected invalid horizontal CRS read to fail";
            }
        catch (std::runtime_error const& ex)
            {
            EXPECT_NE(Utf8String::npos, Utf8String(ex.what()).find("DgnGCSHorizontalCRS"));
            }
        }

    ASSERT_EQ(BE_SQLITE_OK, m_db->SavePropertyString(DgnProjectProperty::DgnGCSHorizontalCRS(),
        R"json({"horizontalCRS":{"id":"LL84"},"type66Hash":""})json"));
    auto stored = DgnGCS::FromProject(*m_db);
    ASSERT_NE(nullptr, stored);
    EXPECT_EQ(1.0, stored->GetPaperScale());
    EXPECT_EQ(GeoCoordinates::vdcGeoid, stored->GetNetVerticalDatumCode());
    }

TEST_F(SetAndGetDgnGeoCoord, RefreshesHorizontalCrsAfterUndoRedo)
    {
    ASSERT_TRUE(InitGeoCoord());
    SetupSeedProject(Db::OpenMode::ReadWrite, true);
    ASSERT_TRUE(m_db.IsValid());
    auto& txns = m_db->Txns();
    ASSERT_TRUE(txns.IsTracking());
    auto const& property = DgnProjectProperty::DgnGCSHorizontalCRS();
    ASSERT_EQ(BE_SQLITE_DONE, m_db->DeleteProperty(property));
    ASSERT_EQ(BE_SQLITE_DONE, m_db->DeleteProperty(DgnProjectProperty::DgnGCSVerticalCRS()));
    ASSERT_EQ(BE_SQLITE_DONE, m_db->DeleteProperty(DgnProjectProperty::DgnGCS()));
    ASSERT_EQ(BE_SQLITE_OK, m_db->SaveChanges());

    for (bool withBlob : {false, true})
        {
        BeJsDocument horizontal;
        horizontal["type66Hash"] = "";
        if (withBlob)
            {
            auto legacy = DgnGCS::CreateGCS("UTM84-10N", *m_db);
            ASSERT_TRUE(legacy.IsValid() && legacy->IsValid());
            short blob[2000];
            uint32_t size;
            ASSERT_EQ(SUCCESS, legacy->CreateGeoCoordType66(blob, size, *m_db, true));
            ASSERT_EQ(BE_SQLITE_OK, m_db->SaveProperty(DgnProjectProperty::DgnGCS(), blob, size));
            ASSERT_EQ(BE_SQLITE_OK, m_db->SaveChanges());
            horizontal["type66Hash"] = MD5()(blob, size);
            }

        for (Utf8CP name : {"UTM84-11N", "UTM84-12N"})
            {
            horizontal["horizontalCRS"]["id"] = name;
            ASSERT_EQ(BE_SQLITE_OK, m_db->SavePropertyString(property, horizontal.Stringify()));
            ASSERT_EQ(BE_SQLITE_OK, m_db->SaveChanges());
            }
        ASSERT_EQ(BE_SQLITE_DONE, m_db->DeleteProperty(property));
        ASSERT_EQ(BE_SQLITE_OK, m_db->SaveChanges());

        // Warm both caches once. Only transaction replay may refresh them from here.
        DgnGCS::InvalidateCache(*m_db);
        Utf8CP fallback = withBlob ? "UTM84-10N" : nullptr;
        VerifyCachedHorizontalCrs(*m_db, fallback);
        for (Utf8CP expected : {"UTM84-12N", "UTM84-11N", fallback})
            {
            ASSERT_EQ(DgnDbStatus::Success, txns.ReverseSingleTxn());
            VerifyCachedHorizontalCrs(*m_db, expected);
            }
        for (Utf8CP expected : {"UTM84-11N", "UTM84-12N", fallback})
            {
            ASSERT_EQ(DgnDbStatus::Success, txns.ReinstateTxn());
            VerifyCachedHorizontalCrs(*m_db, expected);
            }
        }
    }

TEST_F(SetAndGetDgnGeoCoord, RefreshesHorizontalCrsAfterChangesetMerge)
    {
    ASSERT_TRUE(InitGeoCoord());
    SetupSeedProject(Db::OpenMode::ReadWrite, true);
    ASSERT_TRUE(m_db.IsValid());
    auto& txns = m_db->Txns();
    ASSERT_TRUE(txns.IsTracking());
    auto const& property = DgnProjectProperty::DgnGCSHorizontalCRS();
    ASSERT_EQ(BE_SQLITE_DONE, m_db->DeleteProperty(property));
    ASSERT_EQ(BE_SQLITE_DONE, m_db->DeleteProperty(DgnProjectProperty::DgnGCSVerticalCRS()));
    ASSERT_EQ(BE_SQLITE_DONE, m_db->DeleteProperty(DgnProjectProperty::DgnGCS()));
    // Reversing the first horizontal change needs a parent even when the seed already has no CRS.
    ASSERT_EQ(BE_SQLITE_OK, m_db->SavePropertyString(DgnProjectProperty::Description(), "Horizontal CRS merge baseline"));
    ASSERT_EQ(BE_SQLITE_OK, m_db->SaveChanges());
    ASSERT_TRUE(txns.StartCreateChangeset().IsValid());
    txns.FinishCreateChangeset(-1);

    for (bool withBlob : {false, true})
        {
        BeJsDocument horizontal;
        horizontal["type66Hash"] = "";
        if (withBlob)
            {
            auto legacy = DgnGCS::CreateGCS("UTM84-10N", *m_db);
            ASSERT_TRUE(legacy.IsValid() && legacy->IsValid());
            ASSERT_EQ(SUCCESS, legacy->Store(*m_db));
            ASSERT_EQ(BE_SQLITE_OK, m_db->SaveChanges());
            ASSERT_TRUE(txns.StartCreateChangeset().IsValid());
            txns.FinishCreateChangeset(-1);
            Utf8String json;
            ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryProperty(json, property));
            BeJsDocument committed(json);
            horizontal["type66Hash"] = committed["type66Hash"].asString();
            ASSERT_FALSE(horizontal["type66Hash"].asString().empty());
            }

        horizontal["horizontalCRS"]["id"] = "UTM84-11N";
        ASSERT_EQ(BE_SQLITE_OK, m_db->SavePropertyString(property, horizontal.Stringify()));
        ASSERT_EQ(BE_SQLITE_OK, m_db->SaveChanges());
        auto changeset = txns.StartCreateChangeset("-horizontal");
        ASSERT_TRUE(changeset.IsValid());
        txns.FinishCreateChangeset(-1, true);

        // Return to the parent, then warm both caches before applying only the horizontal row.
        txns.ReverseChangeset(*changeset);
        VerifyCachedHorizontalCrs(*m_db, withBlob ? "UTM84-10N" : nullptr);
        ASSERT_EQ(ChangesetStatus::Success, txns.MergeChangeset(*changeset, false));
        VerifyCachedHorizontalCrs(*m_db, "UTM84-11N");
        BeFileName::BeDeleteFile(changeset->GetFileName());
        }
    }

TEST_F(SetAndGetDgnGeoCoord, RefreshesVerticalCrsAfterUndoRedo)
    {
    ASSERT_TRUE(InitGeoCoord());
    SetupSeedProject(Db::OpenMode::ReadWrite, true);
    ASSERT_TRUE(m_db.IsValid());
    ASSERT_TRUE(m_db->Txns().IsTracking());
    ASSERT_EQ(BE_SQLITE_DONE, m_db->DeleteProperty(DgnProjectProperty::DgnGCS()));
    ASSERT_EQ(BE_SQLITE_DONE, m_db->DeleteProperty(DgnProjectProperty::DgnGCSVerticalCRS()));
    DgnGCS::InvalidateCache(*m_db);
    ASSERT_EQ(BE_SQLITE_OK, m_db->SaveChanges());

    auto& geolocation = m_db->GeoLocation();
    ASSERT_EQ(nullptr, geolocation.GetDgnGCS());
    ASSERT_EQ(nullptr, DgnGCS::FromProject(*m_db));

    auto verifyName = [&](Utf8CP expectedName)
        {
        auto gcs = geolocation.GetDgnGCS();
        ASSERT_NE(nullptr, gcs);
        EXPECT_EQ(gcs, DgnGCS::FromProject(*m_db));
        Utf8String name;
        ASSERT_EQ(SUCCESS, gcs->GetFullVerticalDatumName(name));
        EXPECT_STREQ(expectedName, name.c_str());
        };

    auto gcs = CreateCustomVerticalGcs("First test height");
    ASSERT_TRUE(gcs.IsValid());
    geolocation.SetGCS(gcs.get());
    geolocation.Save();
    ASSERT_EQ(BE_SQLITE_OK, m_db->SaveChanges("Set first Vertical CRS"));
    verifyName("First test height");

    ASSERT_EQ(DgnDbStatus::Success, m_db->Txns().ReverseSingleTxn());
    EXPECT_EQ(nullptr, geolocation.GetDgnGCS());
    EXPECT_EQ(nullptr, DgnGCS::FromProject(*m_db));
    ASSERT_EQ(DgnDbStatus::Success, m_db->Txns().ReinstateTxn());
    verifyName("First test height");

    Utf8String storedJson;
    ASSERT_EQ(BE_SQLITE_ROW, m_db->QueryProperty(storedJson, DgnProjectProperty::DgnGCSVerticalCRS()));
    BeJsDocument storedVerticalCrs(storedJson);
    storedVerticalCrs["verticalCRS"]["crsName"] = "Second test height";
    ASSERT_EQ(BE_SQLITE_OK, m_db->SavePropertyString(DgnProjectProperty::DgnGCSVerticalCRS(), storedVerticalCrs.Stringify()));
    ASSERT_EQ(BE_SQLITE_OK, m_db->SaveChanges("Change only named Vertical CRS metadata"));
    DgnGCS::InvalidateCache(*m_db);
    verifyName("Second test height");

    ASSERT_EQ(DgnDbStatus::Success, m_db->Txns().ReverseSingleTxn());
    verifyName("First test height");
    ASSERT_EQ(DgnDbStatus::Success, m_db->Txns().ReinstateTxn());
    verifyName("Second test height");
    }

TEST_F(SetAndGetDgnGeoCoord, RefreshesHorizontalCrsAfterAbandonWithoutTableHandlers)
    {
    ASSERT_TRUE(InitGeoCoord());
    BeFileName fileName;
    BeTest::GetHost().GetOutputRoot(fileName);
    fileName.AppendToPath(L"AbandonHorizontalCrsWithoutTableHandlers.ibim");
    if (BeFileName::DoesPathExist(fileName))
        BeFileName::BeDeleteFile(fileName);

    DbResult dbStatus;
    auto project = DgnDb::CreateIModel(&dbStatus, fileName, CreateDgnDbParams("Horizontal CRS rollback cache"));
    ASSERT_TRUE(project.IsValid());
    auto& txns = project->Txns();
    ASSERT_FALSE(txns.IsTracking());
    auto const& property = DgnProjectProperty::DgnGCSHorizontalCRS();
    BeJsDocument horizontal;
    horizontal["type66Hash"] = "";
    horizontal["horizontalCRS"]["id"] = "UTM84-10N";
    ASSERT_EQ(BE_SQLITE_OK, project->SavePropertyString(property, horizontal.Stringify()));
    ASSERT_EQ(BE_SQLITE_OK, project->SaveChanges());

    txns.EnableTracking(true);
    ASSERT_TRUE(txns.IsTracking());
    horizontal["horizontalCRS"]["id"] = "UTM84-11N";
    ASSERT_EQ(BE_SQLITE_OK, project->SavePropertyString(property, horizontal.Stringify()));
    ASSERT_TRUE(txns.HasDataChanges());
    DgnGCS::InvalidateCache(*project);
    VerifyCachedHorizontalCrs(*project, "UTM84-11N");
    ASSERT_EQ(BE_SQLITE_OK, project->AbandonChanges());
    ASSERT_FALSE(txns.HasDataChanges());
    VerifyCachedHorizontalCrs(*project, "UTM84-10N");
    project->CloseDb();
    BeFileName::BeDeleteFile(fileName);
    }

TEST_F(SetAndGetDgnGeoCoord, RefreshesVerticalCrsAfterAbandonWithoutTableHandlers)
    {
    ASSERT_TRUE(InitGeoCoord());
    BeFileName fileName;
    BeTest::GetHost().GetOutputRoot(fileName);
    fileName.AppendToPath(L"AbandonVerticalCrsWithoutTableHandlers.ibim");
    if (BeFileName::DoesPathExist(fileName))
        BeFileName::BeDeleteFile(fileName);

    DbResult dbStatus;
    auto project = DgnDb::CreateIModel(&dbStatus, fileName, CreateDgnDbParams("Vertical CRS rollback cache"));
    ASSERT_TRUE(project.IsValid());
    auto& txns = project->Txns();
    ASSERT_FALSE(txns.IsTracking());
    auto originalGcs = CreateCustomVerticalGcs("Committed rollback test height");
    ASSERT_TRUE(originalGcs.IsValid());
    project->GeoLocation().SetGCS(originalGcs.get());
    project->GeoLocation().Save();
    ASSERT_EQ(BE_SQLITE_OK, project->SaveChanges());
    Utf8String committedJson;
    ASSERT_EQ(BE_SQLITE_ROW, project->QueryProperty(committedJson, DgnProjectProperty::DgnGCSVerticalCRS()));
    DgnGCS::InvalidateCache(*project);

    auto verifyName = [&](Utf8CP expectedName)
        {
        auto cachedGcs = project->GeoLocation().GetDgnGCS();
        ASSERT_NE(nullptr, cachedGcs);
        EXPECT_EQ(cachedGcs, DgnGCS::FromProject(*project));
        Utf8String name;
        ASSERT_EQ(SUCCESS, cachedGcs->GetFullVerticalDatumName(name));
        EXPECT_STREQ(expectedName, name.c_str());
        };
    verifyName("Committed rollback test height");

    txns.EnableTracking(true);
    ASSERT_TRUE(txns.IsTracking());
    ASSERT_FALSE(txns.HasDataChanges());
    BeJsDocument pendingCrs(committedJson);
    ASSERT_FALSE(pendingCrs.hasParseError());
    pendingCrs["verticalCRS"]["crsName"] = "Abandoned rollback test height";
    ASSERT_EQ(BE_SQLITE_OK, project->SavePropertyString(DgnProjectProperty::DgnGCSVerticalCRS(), pendingCrs.Stringify()));
    ASSERT_TRUE(txns.HasDataChanges());
    DgnGCS::InvalidateCache(*project);
    verifyName("Abandoned rollback test height");

    project->AbandonChanges();
    ASSERT_FALSE(txns.HasDataChanges());
    Utf8String restoredJson;
    ASSERT_EQ(BE_SQLITE_ROW, project->QueryProperty(restoredJson, DgnProjectProperty::DgnGCSVerticalCRS()));
    EXPECT_EQ(committedJson, restoredJson);
    verifyName("Committed rollback test height");
    project->CloseDb();

    project = DgnDb::OpenIModelDb(&dbStatus, fileName, DgnDb::OpenParams(Db::OpenMode::Readonly));
    ASSERT_TRUE(project.IsValid());
    verifyName("Committed rollback test height");
    project->CloseDb();
    BeFileName::BeDeleteFile(fileName);
    }

TEST_F(SetAndGetDgnGeoCoord, PreservesUnstoredGcsAfterUndoRedo)
    {
    ASSERT_TRUE(InitGeoCoord());
    SetupSeedProject(Db::OpenMode::ReadWrite, true);
    ASSERT_TRUE(m_db.IsValid());
    ASSERT_TRUE(m_db->Txns().IsTracking());

    auto storedGcs = CreateCustomVerticalGcs("Stored test height");
    ASSERT_TRUE(storedGcs.IsValid());
    auto& geolocation = m_db->GeoLocation();
    geolocation.SetGCS(storedGcs.get());
    geolocation.Save();
    ASSERT_EQ(BE_SQLITE_OK, m_db->SaveChanges("Set stored Vertical CRS"));
    ASSERT_NE(nullptr, geolocation.GetDgnGCS());

    auto pendingGcs = CreateCustomVerticalGcs("Pending test height");
    ASSERT_TRUE(pendingGcs.IsValid());
    geolocation.SetGCS(pendingGcs.get());
    auto pendingDgnGcs = geolocation.GetDgnGCS();
    ASSERT_NE(nullptr, pendingDgnGcs);

    ASSERT_EQ(DgnDbStatus::Success, m_db->Txns().ReverseSingleTxn());
    EXPECT_EQ(pendingDgnGcs, geolocation.GetDgnGCS());
    ASSERT_EQ(DgnDbStatus::Success, m_db->Txns().ReinstateTxn());
    EXPECT_EQ(pendingDgnGcs, geolocation.GetDgnGCS());
    Utf8String name;
    ASSERT_EQ(SUCCESS, geolocation.GetDgnGCS()->GetFullVerticalDatumName(name));
    EXPECT_STREQ("Pending test height", name.c_str());
    auto persistedGcs = DgnGCS::FromProject(*m_db);
    ASSERT_NE(nullptr, persistedGcs);
    ASSERT_EQ(SUCCESS, persistedGcs->GetFullVerticalDatumName(name));
    EXPECT_STREQ("Stored test height", name.c_str());
    }

TEST_F(SetAndGetDgnGeoCoord, RejectsInvalidPersistedVerticalCrsWrappers)
    {
    ASSERT_TRUE(InitGeoCoord());
    auto gcs = CreateCustomVerticalGcs("Wrapper validation test height");
    ASSERT_TRUE(gcs.IsValid());

    BeFileName fileName;
    BeTest::GetHost().GetOutputRoot(fileName);
    fileName.AppendToPath(L"InvalidVerticalCrsWrappers.ibim");
    if (BeFileName::DoesPathExist(fileName))
        BeFileName::BeDeleteFile(fileName);

    DbResult dbStatus;
    auto project = DgnDb::CreateIModel(&dbStatus, fileName, CreateDgnDbParams("Vertical CRS wrapper validation"));
    ASSERT_TRUE(project.IsValid());
    project->GeoLocation().SetGCS(gcs.get());
    project->GeoLocation().Save();
    Utf8String validStoredJson;
    ASSERT_EQ(BE_SQLITE_ROW, project->QueryProperty(validStoredJson, DgnProjectProperty::DgnGCSVerticalCRS()));
    ASSERT_EQ(BE_SQLITE_OK, project->SaveChanges());
    project->CloseDb();

    struct WrapperCase
        {
        Utf8CP label;
        Utf8CP json;
        };
    WrapperCase const cases[] =
        {
        {"malformed JSON", "{"},
        {"null wrapper", "null"},
        {"array wrapper", "[]"},
        {"missing vertical CRS", R"json({"type66Hash":"stale"})json"},
        {"null vertical CRS", R"json({"verticalCRS":null,"type66Hash":"stale"})json"},
        {"array vertical CRS", R"json({"verticalCRS":[],"type66Hash":"stale"})json"},
        {"missing hash", R"json({"verticalCRS":{}})json"},
        {"null hash", R"json({"verticalCRS":{},"type66Hash":null})json"},
        {"numeric hash", R"json({"verticalCRS":{},"type66Hash":42})json"},
        };
    for (auto const& testCase : cases)
        {
#if defined (USE_GTEST)
        SCOPED_TRACE(testCase.label);
#endif
        project = DgnDb::OpenIModelDb(&dbStatus, fileName, DgnDb::OpenParams(Db::OpenMode::ReadWrite));
        ASSERT_TRUE(project.IsValid());
        ASSERT_EQ(BE_SQLITE_OK, project->SavePropertyString(DgnProjectProperty::DgnGCSVerticalCRS(), testCase.json));
        ASSERT_EQ(BE_SQLITE_OK, project->SaveChanges());
        project->CloseDb();

        project = DgnDb::OpenIModelDb(&dbStatus, fileName, DgnDb::OpenParams(Db::OpenMode::Readonly));
        ASSERT_TRUE(project.IsValid());
        bool threw = false;
        try
            {
            project->GeoLocation().GetDgnGCS();
            }
        catch (std::runtime_error const& error)
            {
            threw = true;
            EXPECT_NE(Utf8String::npos, Utf8String(error.what()).find("Invalid DgnGCSVerticalCRS property"));
            }
        catch (...)
            {
            FAIL() << "Expected std::runtime_error";
            }
        EXPECT_TRUE(threw);
        project->CloseDb();
        }

    project = DgnDb::OpenIModelDb(&dbStatus, fileName, DgnDb::OpenParams(Db::OpenMode::ReadWrite));
    ASSERT_TRUE(project.IsValid());
    ASSERT_EQ(BE_SQLITE_OK, project->SavePropertyString(DgnProjectProperty::DgnGCSVerticalCRS(), validStoredJson));
    ASSERT_EQ(BE_SQLITE_OK, project->SaveChanges());
    project->CloseDb();
    project = DgnDb::OpenIModelDb(&dbStatus, fileName, DgnDb::OpenParams(Db::OpenMode::Readonly));
    ASSERT_TRUE(project.IsValid());
    auto restoredGcs = project->GeoLocation().GetDgnGCS();
    ASSERT_NE(nullptr, restoredGcs);
    Utf8String name;
    ASSERT_EQ(SUCCESS, restoredGcs->GetFullVerticalDatumName(name));
    EXPECT_STREQ("Wrapper validation test height", name.c_str());
    project->CloseDb();
    BeFileName::BeDeleteFile(fileName);
    }

TEST_F(SetAndGetDgnGeoCoord, RejectsInvalidPersistedVerticalCrsDefinitionsWithMatchingHash)
    {
    ASSERT_TRUE(InitGeoCoord());
    auto gcs = CreateCustomVerticalGcs("Definition validation test height");
    ASSERT_TRUE(gcs.IsValid());

    BeFileName fileName;
    BeTest::GetHost().GetOutputRoot(fileName);
    fileName.AppendToPath(L"InvalidVerticalCrsDefinitions.ibim");
    if (BeFileName::DoesPathExist(fileName))
        BeFileName::BeDeleteFile(fileName);

    DbResult dbStatus;
    auto project = DgnDb::CreateIModel(&dbStatus, fileName, CreateDgnDbParams("Vertical CRS definition validation"));
    ASSERT_TRUE(project.IsValid());
    project->GeoLocation().SetGCS(gcs.get());
    project->GeoLocation().Save();
    Utf8String validStoredJson;
    ASSERT_EQ(BE_SQLITE_ROW, project->QueryProperty(validStoredJson, DgnProjectProperty::DgnGCSVerticalCRS()));
    BeJsDocument validStoredCrs(validStoredJson);
    ASSERT_TRUE(validStoredCrs["type66Hash"].isString());
    ASSERT_EQ(BE_SQLITE_OK, project->SaveChanges());
    project->CloseDb();

    struct DefinitionCase
        {
        Utf8CP label;
        Utf8CP json;
        };
    DefinitionCase const cases[] =
        {
        {"empty definition", "{}"},
        {"unknown named datum", R"json({"crsName":"Missing persisted test height"})json"},
        {"invalid EPSG", R"json({"epsg":-1})json"},
        {"invalid legacy ID", R"json({"id":"Invalid persisted legacy ID"})json"},
        {"invalid datum type", R"json({"crsName":"Invalid persisted type height","type":"INVALID","units":"Meter"})json"},
        {"invalid units", R"json({"crsName":"Invalid persisted units height","type":"GEOID","units":"Invalid unit"})json"},
        {"invalid extent", R"json({"crsName":"Invalid persisted extent height","type":"GEOID","units":"Meter","extent":{"southWest":{"latitude":10,"longitude":-20},"northEast":{"latitude":-10,"longitude":20}}})json"},
        };
    for (auto const& testCase : cases)
        {
#if defined (USE_GTEST)
        SCOPED_TRACE(testCase.label);
#endif
        BeJsDocument storedCrs(validStoredJson);
        BeJsDocument invalidDefinition(testCase.json);
        ASSERT_FALSE(invalidDefinition.hasParseError());
        storedCrs["verticalCRS"].From(invalidDefinition);
        ASSERT_TRUE(storedCrs["verticalCRS"].isObject());
        ASSERT_STREQ(validStoredCrs["type66Hash"].asCString(), storedCrs["type66Hash"].asCString());

        project = DgnDb::OpenIModelDb(&dbStatus, fileName, DgnDb::OpenParams(Db::OpenMode::ReadWrite));
        ASSERT_TRUE(project.IsValid());
        ASSERT_EQ(BE_SQLITE_OK, project->SavePropertyString(DgnProjectProperty::DgnGCSVerticalCRS(), storedCrs.Stringify()));
        ASSERT_EQ(BE_SQLITE_OK, project->SaveChanges());
        project->CloseDb();

        project = DgnDb::OpenIModelDb(&dbStatus, fileName, DgnDb::OpenParams(Db::OpenMode::Readonly));
        ASSERT_TRUE(project.IsValid());
        bool threw = false;
        try
            {
            project->GeoLocation().GetDgnGCS();
            }
        catch (std::runtime_error const& error)
            {
            threw = true;
            EXPECT_NE(Utf8String::npos, Utf8String(error.what()).find("Invalid Vertical CRS definition in DgnGCSVerticalCRS property"));
            }
        catch (...)
            {
            FAIL() << "Expected std::runtime_error";
            }
        EXPECT_TRUE(threw);
        project->CloseDb();
        }

    project = DgnDb::OpenIModelDb(&dbStatus, fileName, DgnDb::OpenParams(Db::OpenMode::ReadWrite));
    ASSERT_TRUE(project.IsValid());
    ASSERT_EQ(BE_SQLITE_OK, project->SavePropertyString(DgnProjectProperty::DgnGCSVerticalCRS(), validStoredJson));
    ASSERT_EQ(BE_SQLITE_OK, project->SaveChanges());
    project->CloseDb();
    project = DgnDb::OpenIModelDb(&dbStatus, fileName, DgnDb::OpenParams(Db::OpenMode::Readonly));
    ASSERT_TRUE(project.IsValid());
    auto restoredGcs = project->GeoLocation().GetDgnGCS();
    ASSERT_NE(nullptr, restoredGcs);
    Utf8String name;
    ASSERT_EQ(SUCCESS, restoredGcs->GetFullVerticalDatumName(name));
    EXPECT_STREQ("Definition validation test height", name.c_str());
    project->CloseDb();
    BeFileName::BeDeleteFile(fileName);
    }

TEST_F(SetAndGetDgnGeoCoord, IgnoresStalePersistedVerticalCrsAfterType66Rewrite)
    {
    ASSERT_TRUE(InitGeoCoord());
    auto originalGcs = CreateCustomVerticalGcs("Stale metadata test height");
    ASSERT_TRUE(originalGcs.IsValid());

    BeFileName fileName;
    BeTest::GetHost().GetOutputRoot(fileName);
    fileName.AppendToPath(L"StaleVerticalCrsMetadata.ibim");
    if (BeFileName::DoesPathExist(fileName))
        BeFileName::BeDeleteFile(fileName);

    DbResult dbStatus;
    auto project = DgnDb::CreateIModel(&dbStatus, fileName, CreateDgnDbParams("Stale Vertical CRS metadata"));
    ASSERT_TRUE(project.IsValid());
    project->GeoLocation().SetGCS(originalGcs.get());
    project->GeoLocation().Save();
    Utf8String originalStoredJson;
    ASSERT_EQ(BE_SQLITE_ROW, project->QueryProperty(originalStoredJson, DgnProjectProperty::DgnGCSVerticalCRS()));
    BeJsDocument originalStoredCrs(originalStoredJson);
    ASSERT_TRUE(originalStoredCrs["type66Hash"].isString());

    auto replacementGcs = GeoCoordinates::BaseGCS::CreateGCS("LL84");
    ASSERT_TRUE(replacementGcs.IsValid());
    ASSERT_EQ(SUCCESS, replacementGcs->SetVerticalDatumCode(GeoCoordinates::vdcEllipsoid));
    project->GeoLocation().SetGCS(replacementGcs.get());
    project->GeoLocation().Save();
    Utf8String replacementStoredJson;
    ASSERT_EQ(BE_SQLITE_ROW, project->QueryProperty(replacementStoredJson, DgnProjectProperty::DgnGCSVerticalCRS()));
    BeJsDocument replacementStoredCrs(replacementStoredJson);
    ASSERT_TRUE(replacementStoredCrs["type66Hash"].isString());
    ASSERT_STRNE(originalStoredCrs["type66Hash"].asCString(), replacementStoredCrs["type66Hash"].asCString());
    ASSERT_EQ(BE_SQLITE_DONE, project->DeleteProperty(DgnProjectProperty::DgnGCSVerticalCRS()));
    ASSERT_EQ(BE_SQLITE_OK, project->SaveChanges());
    project->CloseDb();

    project = DgnDb::OpenIModelDb(&dbStatus, fileName, DgnDb::OpenParams(Db::OpenMode::Readonly));
    ASSERT_TRUE(project.IsValid());
    auto type66Gcs = project->GeoLocation().GetDgnGCS();
    ASSERT_NE(nullptr, type66Gcs);
    ASSERT_EQ(GeoCoordinates::vdcEllipsoid, type66Gcs->GetNetVerticalDatumCode());
    BeJsDocument type66VerticalCrs;
    ASSERT_EQ(SUCCESS, type66Gcs->ToVerticalJson(type66VerticalCrs));
    project->CloseDb();

    struct StaleCase
        {
        Utf8CP label;
        Utf8CP definition;
        };
    StaleCase const cases[] =
        {
        {"valid stale named definition", nullptr},
        {"empty stale definition", "{}"},
        {"invalid stale legacy ID", R"json({"id":"Invalid persisted legacy ID"})json"},
        };
    for (auto const& testCase : cases)
        {
#if defined (USE_GTEST)
        SCOPED_TRACE(testCase.label);
#endif
        BeJsDocument staleCrs(originalStoredJson);
        if (nullptr != testCase.definition)
            {
            BeJsDocument definition(testCase.definition);
            ASSERT_FALSE(definition.hasParseError());
            staleCrs["verticalCRS"].From(definition);
            }
        ASSERT_STREQ(originalStoredCrs["type66Hash"].asCString(), staleCrs["type66Hash"].asCString());
        Utf8String staleJson = staleCrs.Stringify();
        project = DgnDb::OpenIModelDb(&dbStatus, fileName, DgnDb::OpenParams(Db::OpenMode::ReadWrite));
        ASSERT_TRUE(project.IsValid());
        ASSERT_EQ(BE_SQLITE_OK, project->SavePropertyString(DgnProjectProperty::DgnGCSVerticalCRS(), staleJson));
        ASSERT_EQ(BE_SQLITE_OK, project->SaveChanges());
        project->CloseDb();

        project = DgnDb::OpenIModelDb(&dbStatus, fileName, DgnDb::OpenParams(Db::OpenMode::Readonly));
        ASSERT_TRUE(project.IsValid());
        auto fallbackGcs = project->GeoLocation().GetDgnGCS();
        ASSERT_NE(nullptr, fallbackGcs);
        EXPECT_EQ(GeoCoordinates::vdcEllipsoid, fallbackGcs->GetNetVerticalDatumCode());
        BeJsDocument fallbackVerticalCrs;
        ASSERT_EQ(SUCCESS, fallbackGcs->ToVerticalJson(fallbackVerticalCrs));
        EXPECT_EQ(type66VerticalCrs.Stringify(), fallbackVerticalCrs.Stringify());

        GeoPoint input = {23.700523, 37.944210, 123.5};
        GeoPoint output;
        ASSERT_EQ(REPROJECT_Success, fallbackGcs->LatLongFromLatLong(output, input, *replacementGcs));
        EXPECT_NEAR(input.longitude, output.longitude, 1.0e-9);
        EXPECT_NEAR(input.latitude, output.latitude, 1.0e-9);
        EXPECT_NEAR(input.elevation, output.elevation, 1.0e-9);
        Utf8String persistedJson;
        ASSERT_EQ(BE_SQLITE_ROW, project->QueryProperty(persistedJson, DgnProjectProperty::DgnGCSVerticalCRS()));
        EXPECT_EQ(staleJson, persistedJson);
        project->CloseDb();
        }

    BeFileName::BeDeleteFile(fileName);
    }

TEST_F(SetAndGetDgnGeoCoord, PersistsCompleteCustomVerticalCrs)
    {
    ASSERT_TRUE(InitGeoCoord());

    BeJsDocument verticalCrs;
    verticalCrs["crsName"] = "Custom test height";
    verticalCrs["datumName"] = "Custom test datum";
    verticalCrs["type"] = "GEOID";
    verticalCrs["units"] = "meter";
    verticalCrs["description"] = "Custom persisted Vertical CRS";
    verticalCrs["extent"]["southWest"]["latitude"] = -90.0;
    verticalCrs["extent"]["southWest"]["longitude"] = -180.0;
    verticalCrs["extent"]["northEast"]["latitude"] = 90.0;
    verticalCrs["extent"]["northEast"]["longitude"] = 180.0;
    verticalCrs["transforms"][0]["target"] = "WGS84";
    verticalCrs["transforms"][0]["nullTransform"].SetNull();

    Utf8String errorMessage;
    GeoCoordinates::BaseGCSPtr gcs = GeoCoordinates::BaseGCS::CreateGCS("LL84");
    ASSERT_TRUE(gcs.IsValid());
    ASSERT_EQ(SUCCESS, gcs->FromVerticalJson(verticalCrs, errorMessage));

    BeFileName fileName;
    BeTest::GetHost().GetOutputRoot(fileName);
    fileName.AppendToPath(L"CustomVerticalCrs.ibim");
    if (BeFileName::DoesPathExist(fileName))
        BeFileName::BeDeleteFile(fileName);

    DbResult dbStatus;
    DgnDbPtr project = DgnDb::CreateIModel(&dbStatus, fileName, CreateDgnDbParams("Custom Vertical CRS"));
    ASSERT_TRUE(project.IsValid());
    project->GeoLocation().SetGCS(gcs.get());
    project->GeoLocation().Save();

    Utf8String storedJson;
    ASSERT_EQ(BeSQLite::BE_SQLITE_ROW, project->QueryProperty(storedJson, DgnProjectProperty::DgnGCSVerticalCRS()));
    BeJsDocument storedVerticalCrs(storedJson);
    ASSERT_TRUE(storedVerticalCrs["type66Hash"].isString());
    ASSERT_TRUE(storedVerticalCrs["verticalCRS"].isObject());
    EXPECT_STREQ("Custom test height", storedVerticalCrs["verticalCRS"]["crsName"].asCString());
    EXPECT_STREQ("Custom test datum", storedVerticalCrs["verticalCRS"]["datumName"].asCString());
    EXPECT_STREQ("Custom persisted Vertical CRS", storedVerticalCrs["verticalCRS"]["description"].asCString());
    ASSERT_TRUE(storedVerticalCrs["verticalCRS"]["transforms"].isArray());
    EXPECT_EQ(1, storedVerticalCrs["verticalCRS"]["transforms"].size());

    storedVerticalCrs["verticalCRS"]["id"] = "ELLIPSOID";
    ASSERT_EQ(BeSQLite::BE_SQLITE_OK, project->SavePropertyString(DgnProjectProperty::DgnGCSVerticalCRS(), storedVerticalCrs.Stringify()));

    project->SaveChanges();
    project->CloseDb();

    project = DgnDb::OpenIModelDb(&dbStatus, fileName, DgnDb::OpenParams(Db::OpenMode::Readonly));
    ASSERT_TRUE(project.IsValid());
    DgnGCSP storedGcs = project->GeoLocation().GetDgnGCS();
    ASSERT_NE(nullptr, storedGcs);

    BeJsDocument reopenedVerticalCrs;
    ASSERT_EQ(SUCCESS, storedGcs->ToVerticalJson(reopenedVerticalCrs));
    EXPECT_STREQ("Custom test height", reopenedVerticalCrs["crsName"].asCString());
    EXPECT_STREQ("Custom test datum", reopenedVerticalCrs["datumName"].asCString());
    EXPECT_STREQ("Custom persisted Vertical CRS", reopenedVerticalCrs["description"].asCString());
    ASSERT_TRUE(reopenedVerticalCrs["transforms"].isArray());
    EXPECT_EQ(1, reopenedVerticalCrs["transforms"].size());

    project->CloseDb();

    project = DgnDb::OpenIModelDb(&dbStatus, fileName, DgnDb::OpenParams(Db::OpenMode::ReadWrite));
    ASSERT_TRUE(project.IsValid());
    ASSERT_EQ(BeSQLite::BE_SQLITE_OK, project->SavePropertyString(DgnProjectProperty::DgnGCSVerticalCRS(), R"json({"crsName":"Custom test height","id":"GEOID","type66Hash":"unused"})json"));
    project->SaveChanges();
    project->CloseDb();

    project = DgnDb::OpenIModelDb(&dbStatus, fileName, DgnDb::OpenParams(Db::OpenMode::Readonly));
    ASSERT_TRUE(project.IsValid());
    bool threw = false;
    try
        {
        project->GeoLocation().GetDgnGCS();
        }
    catch (std::runtime_error const&)
        {
        threw = true;
        }
    catch (...)
        {
        FAIL() << "Expected std::runtime_error";
        }
    EXPECT_TRUE(threw);
    project->CloseDb();

    BeFileName::BeDeleteFile(fileName);
    }

// INSTANTIATE_TEST_SUITE_P (DgnGeoCoordTest,
//                         SetAndGetDgnGeoCoord,
//                         ::testing::ValuesIn (testValuesCorrect)
//                         );



// The following, although perfectly valid cannot be stored in a DGN file for diverse reasons such as
// More than one transform to WGS84 or grid file name more than 75 characters long.
// We will want those to be storable to an iModel though but this will require changes to the way
// the GCS is stored... upcoming later.
Utf8String testValuesNotStorableYet[] = {
R"X({ "horizontalCRS": {
    "id": "TESTGCS9",
    "description" : "USES CUSTOM DATUM (TESTDATUM3)",
    "source" : "EPSG:2165",
    "deprecated" : false,
    "epsg" : 0,
    "datumId" : "TEST-GRID",
    "datum" : {
        "id": "TEST-GRID",
        "description" : "TEST DATUM 3 - Uses custom ell but custom transfo",
        "deprecated" : false,
        "source" : "Emmo",
        "epsg" : 0,
        "ellipsoidId" : "CustomEllipsoid1",
        "ellipsoid" : {
            "id": "CustomEllipsoid1",
            "description" : "Custom Ellipsoid1 Description",
            "source" : "Custom Ellipsoid1 Source",
            "equatorialRadius" : 6378171.0,
            "polarRadius" : 6356795.719195306
        },
        "transforms": [
        {
            "method": "GridFiles",
            "sourceEllipsoidId" : "CustomEllipsoid1",
            "sourceEllipsoid" : {
                "id": "CustomEllipsoid1",
                "equatorialRadius" : 6378171.0,
                "polarRadius" : 6356795.719195306
            },
            "targetEllipsoidId" : "CustomEllipsoid2",
            "targetEllipsoid" : {
                "id": "CustomEllipsoid2",
                "equatorialRadius" : 6378171.1,
                "polarRadius" : 6356795.8
            },
            "gridFile" : {
                "files": [
                    {
                       "fileName": "./Australia/Agd66/A66National(13.09.01).gsb",
                       "format" : "NTv2",
                       "direction" : "Direct"
                    }
                ]
            }
        },
        {
            "method": "Geocentric",
            "sourceEllipsoidId" : "CustomEllipsoid2",
            "sourceEllipsoid" : {
                "id": "CustomEllipsoid2",
                "equatorialRadius" : 6378171.1,
                "polarRadius" : 6356795.8
            },
            "targetEllipsoidId" : "CustomEllipsoid3",
            "targetEllipsoid" : {
                "id": "CustomEllipsoid3",
                "equatorialRadius" : 6378174.1,
                "polarRadius" : 6356796.1
            },
            "geocentric" : {
                "delta": {
                    "x": -115,
                    "y" : 118,
                    "z" : 426
                }
            }
        },
        {
            "method": "PositionalVector",
            "geocentric" : null,
            "positionalVector" : {
                "scalePPM": 2.4985,
                "delta" : {
                    "x": -120.271,
                    "y" : -64.543,
                    "z" : 161.632
                },
                "rotation" : {
                    "x": 0.2175,
                    "y" : -0.0672,
                    "z" : -0.1291
                }
            },
            "sourceEllipsoidId": "CustomEllipsoid3",
            "sourceEllipsoid" : {
                "id": "CustomEllipsoid3",
                "equatorialRadius" : 6378174.1,
                "polarRadius" : 6356796.1
            },
            "targetEllipsoidId" : "WGS84",
            "targetEllipsoid" : {
                "id": "WGS84",
                "equatorialRadius" : 6378137.0,
                "polarRadius" : 6356752.3142
            }
        }
        ]
    },
    "unit": "Meter",
    "projection" : {
    "method": "TransverseMercator",
        "centralMeridian" : 143,
        "latitudeOfOrigin" : 0,
        "scaleFactor" : 0.9996,
        "falseEasting" : 500000.0,
        "falseNorthing" : 10000000.0
    },
    "extent": {
        "southWest": {
            "latitude": 3.9,
            "longitude": -7.55
        },
        "northEast": {
            "latitude": 5.13,
            "longitude": -2.75
        }
    }
},
"verticalCRS" : {
      "id" : "GEOID"
}} )X",
R"X({ "horizontalCRS": {
    "id": "TESTGCS10",
    "description" : "USES CUSTOM DATUM (TESTDATUM3)",
    "source" : "EPSG:2165",
    "deprecated" : false,
    "epsg" : 0,
    "datumId" : "TEST-GRID2",
    "datum" : {
        "id": "TEST-GRID2",
        "description" : "TEST DATUM 3 - Uses custom ell but custom transfo",
        "deprecated" : false,
        "source" : "Emmo",
        "epsg" : 0,
        "ellipsoidId" : "CustomEllipsoid1",
        "ellipsoid" : {
            "id": "CustomEllipsoid1",
             "description" : "Custom Ellipsoid1 Description",
             "source" : "Custom Ellipsoid1 Source",
             "equatorialRadius" : 6378171.0,
             "polarRadius" : 6356795.719195306
        },
        "transforms": [
        {
            "method": "GridFiles",
            "sourceEllipsoidId" : "CustomEllipsoid1",
            "sourceEllipsoid" : {
                "id": "CustomEllipsoid1",
                "equatorialRadius" : 6378171.0,
                "polarRadius" : 6356795.719195306
            },
            "targetEllipsoidId" : "WGS84",
                "targetEllipsoid" : {
                "id": "WGS84"
            },
            "gridFile" : {
                "files": [
                {
                    "fileName": "./MiddleLandNearMordor/County/Underhill/TooLongAPathThatCannotBeStroedInADGNFIleUnderAnyCircumstances/IA66National(13.09.01).gsb",
                    "format" : "NTv2",
                    "direction" : "Direct"
                }
                ]
            }
        }
        ]
    },
    "unit": "Meter",
    "projection" : {
        "method": "TransverseMercator",
        "centralMeridian" : 143,
        "latitudeOfOrigin" : 0,
        "scaleFactor" : 0.9996,
        "falseEasting" : 500000.0,
        "falseNorthing" : 10000000.0
    },
    "extent": {
        "southWest": {
            "latitude": 3.9,
            "longitude": -7.55
        },
        "northEast": {
            "latitude": 5.13,
            "longitude": -2.75
        }
    }
},
"verticalCRS" : {
    "id" : "GEOID"
}} )X"
};
