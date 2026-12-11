/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include "ECDbPublishedTests.h"
#include <ECDb/ConcurrentQueryManager.h>
USING_NAMESPACE_BENTLEY_EC

BEGIN_ECDBUNITTESTS_NAMESPACE

//---------------------------------------------------------------------------------------
// @bsiclass
//+---------------+---------------+---------------+---------------+---------------+------
struct ECDbIdSetVirtualTableTestFixture : ECDbTestFixture {};

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(ECDbIdSetVirtualTableTestFixture, IdSetModuleTest) {
    ASSERT_EQ(BE_SQLITE_OK, SetupECDb("vtab.ecdb"));
    m_ecdb.Analyze();
    ReopenECDb();
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM ECVLib.IdSet('[1,2,3,4,5]')"));

        int i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ((1+i++), stmt.GetValueInt64(0));
            }
        ASSERT_EQ(i, 5);
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[1,2,3,4,5]') where id = 1"));

        int i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ((1+i++), stmt.GetValueInt64(0));
            }
        ASSERT_EQ(i, 1);
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[1,2,3,4,5]') where id > 1"));

        int i = 1;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ((1+i++), stmt.GetValueInt64(0));
            }
        ASSERT_EQ(i, 5);
        }
        {
        std::vector<Utf8String> hexIds = std::vector<Utf8String>{"0x1", "0x2", "0x3", "4", "5"};

        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet(?)"));
        IECSqlBinder& arrayBinder = stmt.GetBinder(1);
        for(int i =0;i<hexIds.size();i++)
            {
            IECSqlBinder& elementBinder = arrayBinder.AddArrayElement();
            ASSERT_EQ(ECSqlStatus::Success, elementBinder.BindText(hexIds[i].c_str(), IECSqlBinder::MakeCopy::No));
            }
        int i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ(BeStringUtilities::ParseHex(hexIds[i++].c_str()), stmt.GetValueInt64(0));
            }
        ASSERT_EQ(i, hexIds.size());
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[\"0x1\",\"0x2\",3,4,5]')"));
    
        int i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ((1+i), stmt.GetValueInt64(0));
            i++;
            }
        ASSERT_EQ(i, 5);
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[0x1,0x2,\"3\",\"4\",\"5\"]')"));

        // Should fail while converting to json array because hex values with quotes are required so should be empty table and should log error
        ASSERT_EQ(BE_SQLITE_ERROR, stmt.Step());
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM ECVLib.IdSet('[1,\"2\",3, 4.0, 5.0]')"));
        int i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ((1+i), stmt.GetValueInt64(0));
            i++;
            }
        ASSERT_EQ(i, 5);
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[1,\"2\",3, 4.5, 5.6]')"));
        
        // Will not take into account 4.5 and 5.6 because they are decimal values so should be empty table and log error
        ASSERT_EQ(BE_SQLITE_ERROR, stmt.Step());
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet(?)"));
        ASSERT_EQ(ECSqlStatus::Error,stmt.BindText(1, "[1,\"2\",3, \"abc\"]", IECSqlBinder::MakeCopy::No));

        // no binding as we use array ecsql binder so need to call AddArrayElement first
        ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet(?)"));

        // no binding so no data
        ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet(?)"));
        IECSqlBinder& arrayBinder = stmt.GetBinder(1);
        IECSqlBinder& elementBinder = arrayBinder.AddArrayElement();
        ASSERT_EQ(ECSqlStatus::Error, elementBinder.BindText( "[1,\"2\",3, \"abc\"]", IECSqlBinder::MakeCopy::No));

        // EmptyArray is Binded so should be empty table and should log error because the ultimate json text which will be binded will be an empty json array and that is not allowed
        ASSERT_EQ(BE_SQLITE_ERROR, stmt.Step());
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet(?)"));
        IECSqlBinder& arrayBinder = stmt.GetBinder(1);
        for(int i = 1;i<=10;i++)
            {
            IECSqlBinder& elementBinder = arrayBinder.AddArrayElement();
            ASSERT_EQ(ECSqlStatus::Success, elementBinder.BindInt(i));
            }

        int i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ((1+i), stmt.GetValueInt64(0));
            i++;
            }
        ASSERT_EQ(i, 10);
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet(?)"));
        IECSqlBinder& arrayBinder = stmt.GetBinder(1);
        for(int i = 1;i<=10;i++)
            {
            IECSqlBinder& elementBinder = arrayBinder.AddArrayElement();
            ASSERT_EQ(ECSqlStatus::Success, elementBinder.BindDouble(i));
            }

        int i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ((1+i), stmt.GetValueInt64(0));
            i++;
            }
        ASSERT_EQ(i, 10);
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet(?)"));
        IECSqlBinder& arrayBinder = stmt.GetBinder(1);
        IECSqlBinder& elementBinder = arrayBinder.AddArrayElement();
        ASSERT_EQ(ECSqlStatus::Success, elementBinder.BindNull());
        for(int i = 1;i<=10;i++)
            {
            IECSqlBinder& elementBinder = arrayBinder.AddArrayElement();
            ASSERT_EQ(ECSqlStatus::Success, elementBinder.BindDouble(i));
            }

        // having null as an element so should be empty table and should log error
        ASSERT_EQ(BE_SQLITE_ERROR, stmt.Step());
        }
        {
        DPoint2d pArrayOfST1_P2D[] = {DPoint2d::From(-21, 22.1),DPoint2d::From(-85.34, 35.36),DPoint2d::From(-31.34, 12.35)};
        DPoint3d pArrayOfST1_P3D[] = {DPoint3d::From(-12.11, -74.1, 12.3),DPoint3d::From(-12.53, 21.76, -32.22),DPoint3d::From(-41.14, -22.45, -31.16)};
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM ECVLib.IdSet(?)"));
        IECSqlBinder& arrayBinder = stmt.GetBinder(1);
        for(int i = 0;i<=2;i++)
            {
            IECSqlBinder& elementBinder = arrayBinder.AddArrayElement();
            ASSERT_EQ(ECSqlStatus::Error, elementBinder.BindPoint2d(pArrayOfST1_P2D[i]));
            }
        for(int i = 0;i<=2;i++)
            {
            IECSqlBinder& elementBinder = arrayBinder.AddArrayElement();
            ASSERT_EQ(ECSqlStatus::Error, elementBinder.BindPoint3d(pArrayOfST1_P3D[i]));
            }

        // EmptyArray is Binded so should be empty table and should log error because the ultimate json text which will be binded will be an empty json array and that is not allowed
        ASSERT_EQ(BE_SQLITE_ERROR, stmt.Step());
        }
        {
        DPoint2d pArrayOfST1_P2D[] = {DPoint2d::From(-21, 22.1),DPoint2d::From(-85.34, 35.36),DPoint2d::From(-31.34, 12.35)};
        DPoint3d pArrayOfST1_P3D[] = {DPoint3d::From(-12.11, -74.1, 12.3),DPoint3d::From(-12.53, 21.76, -32.22),DPoint3d::From(-41.14, -22.45, -31.16)};
        double pST1P_ST2P_D2 = 431231.3432;
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet(?)"));
        IECSqlBinder& arrayBinder = stmt.GetBinder(1);
        for(int i = 0;i<=2;i++)
            {
            IECSqlBinder& elementBinder = arrayBinder.AddArrayElement();
            ASSERT_EQ(ECSqlStatus::Error, elementBinder["D1"].BindDouble(pST1P_ST2P_D2));
            ASSERT_EQ(ECSqlStatus::Error, elementBinder["P2D"].BindPoint2d(pArrayOfST1_P2D[i]));
            }
        for(int i = 0;i<=2;i++)
            {
            IECSqlBinder& elementBinder = arrayBinder.AddArrayElement();
            ASSERT_EQ(ECSqlStatus::Error, elementBinder["D1"].BindDouble(pST1P_ST2P_D2));
            ASSERT_EQ(ECSqlStatus::Error, elementBinder["P3D"].BindPoint3d(pArrayOfST1_P3D[i]));
            }

        // EmptyArray is Binded so should be empty table and should log error because the ultimate json text which will be binded will be an empty json array and that is not allowed
        ASSERT_EQ(BE_SQLITE_ERROR, stmt.Step());
        }
        {
        const std::vector<std::vector<uint8_t>> bi_array = {
            {0x48, 0x65, 0x6},
            {0x48, 0x65, 0x6},
            {0x48, 0x65, 0x6}
        };
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet(?)"));
        IECSqlBinder& arrayBinder = stmt.GetBinder(1);
        for(auto& m : bi_array)
            ASSERT_EQ(ECSqlStatus::Success, arrayBinder.AddArrayElement().BindBlob((void const*)&m[0], (int)m.size(), IECSqlBinder::MakeCopy::No));

        // Binary is Binded so should be empty table and error should be thrown
        ASSERT_EQ(BE_SQLITE_ERROR, stmt.Step());
        }
        {
        const auto dt = DateTime(DateTime::Kind::Unspecified, 2017, 1, 17, 0, 0);
        const auto dtUtc = DateTime(DateTime::Kind::Utc, 2018, 2, 17, 0, 0);
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet(?)"));
        IECSqlBinder& arrayBinder = stmt.GetBinder(1);
        for(int i = 0;i<=1;i++)
            {
            ASSERT_EQ(ECSqlStatus::Error, arrayBinder.AddArrayElement().BindDateTime(dt));
            ASSERT_EQ(ECSqlStatus::Error, arrayBinder.AddArrayElement().BindDateTime(dtUtc));
            }

        // EmptyArray is Binded so should be empty table and should log error because the ultimate json text which will be binded will be an empty json array and that is not allowed
        ASSERT_EQ(BE_SQLITE_ERROR, stmt.Step());
        }
        {
        auto geom = IGeometry::Create(ICurvePrimitive::CreateLine(DSegment3d::From(0.0, 0.0, 0.0, 1.0, 1.0, 1.0)));
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet(?)"));
        IECSqlBinder& arrayBinder = stmt.GetBinder(1);
        for(int i = 0;i<=1;i++)
            {
            ASSERT_EQ(ECSqlStatus::Success, arrayBinder.AddArrayElement().BindGeometry(*geom));
            }

        // Binary is Binded because BindGeometry internally calls so should be empty table and error should be thrown
        ASSERT_EQ(BE_SQLITE_ERROR, stmt.Step());
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet(?)"));
        IECSqlBinder& arrayBinder = stmt.GetBinder(1);
        for(int i = 0;i<=1;i++)
            {
            ASSERT_EQ(ECSqlStatus::Error, arrayBinder.AddArrayElement().BindText("ABC",IECSqlBinder::MakeCopy::No));
            }

        // EmptyArray is Binded so should be empty table and should log error because the ultimate json text which will be binded will be an empty json array and that is not allowed
        ASSERT_EQ(BE_SQLITE_ERROR, stmt.Step());
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM ECVLib.IdSet(?)"));
        IECSqlBinder& arrayBinder = stmt.GetBinder(1);
        for(int i = 0;i<=1;i++)
            {
            ASSERT_EQ(ECSqlStatus::Error, arrayBinder.AddArrayElement().BindText("[abc]",IECSqlBinder::MakeCopy::No));
            }

        // EmptyArray is Binded so should be empty table and should log error because the ultimate json text which will be binded will be an empty json array and that is not allowed
        ASSERT_EQ(BE_SQLITE_ERROR, stmt.Step());
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet(?)"));
        IECSqlBinder& arrayBinder = stmt.GetBinder(1);
        for(int i = 0;i<=1;i++)
            {
            ASSERT_EQ(ECSqlStatus::Error, arrayBinder.AddArrayElement().BindText("[\"abc\"]",IECSqlBinder::MakeCopy::No));
            }

        // EmptyArray is Binded so should be empty table and should log error because the ultimate json text which will be binded will be an empty json array and that is not allowed
        ASSERT_EQ(BE_SQLITE_ERROR, stmt.Step());
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT x FROM IdSet('[1,2,3,4,5]'), (with cte(x) as(select ECInstanceId from meta.ECClassDef) select x from cte) where id = x group by x"));
        int i = 1;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ((i++), stmt.GetValueInt64(0));
            }
        ASSERT_EQ(i, 6);
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT x FROM  (with cte(x) as(select ECInstanceId from meta.ECClassDef) select x from cte), IdSet('[1,2,3,4,5]') where id = x group by x"));
        int i = 1;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ((i++), stmt.GetValueInt64(0));
            }
        ASSERT_EQ(i, 6);
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT ECInstanceId FROM IdSet('[1,2,3,4,5]'), meta.ECClassDef where ECInstanceId = id group by ECInstanceId"));
        // With id=? optimization, the planner probes IdSet per row rather than scanning it
        auto explainResult1 = m_ecdb.ExplainQuery(stmt.GetNativeSql(), true);
        ASSERT_EQ(true, explainResult1.Contains("SCAN IdSet VIRTUAL TABLE INDEX 3"));
        ASSERT_EQ(true, explainResult1.Contains("SCAN main.ec_Class"));
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT ECClassId FROM IdSet('[1,2,3,4,5]'), meta.ECClassDef where ECClassId = id group by ECClassId"));
        auto explainResult2 = m_ecdb.ExplainQuery(stmt.GetNativeSql(), true);
        ASSERT_EQ(true, explainResult2.Contains("SCAN IdSet VIRTUAL TABLE INDEX 3"));
        ASSERT_EQ(true, explainResult2.Contains("SCAN main.ec_Class"));
        }
        {
        std::vector<Utf8String> hexIds = std::vector<Utf8String>{"0x1", "0x2", "0x3", "4", "5"};

        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT ECInstanceId FROM IdSet(?), meta.ECClassDef where ECInstanceId = id group by ECInstanceId"));
        IECSqlBinder& arrayBinder = stmt.GetBinder(1);
        for(int i =0;i<hexIds.size();i++)
            {
            IECSqlBinder& elementBinder = arrayBinder.AddArrayElement();
            ASSERT_EQ(ECSqlStatus::Success, elementBinder.BindText(hexIds[i].c_str(), IECSqlBinder::MakeCopy::No));
            }
        int i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ(BeStringUtilities::ParseHex(hexIds[i++].c_str()), stmt.GetValueInt64(0));
            }
        ASSERT_EQ(i, hexIds.size());

        ASSERT_EQ(ECSqlStatus::Success, stmt.Reset());
        ASSERT_EQ(ECSqlStatus::Success, stmt.ClearBindings());

        IECSqlBinder& arrayBinder_two = stmt.GetBinder(1);
        for(int i =0;i<hexIds.size();i++)
            {
            IECSqlBinder& elementBinder = arrayBinder_two.AddArrayElement();
            ASSERT_EQ(ECSqlStatus::Success, elementBinder.BindText(hexIds[i].c_str(), IECSqlBinder::MakeCopy::No));
            }
        i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ(BeStringUtilities::ParseHex(hexIds[i++].c_str()), stmt.GetValueInt64(0));
            }
        ASSERT_EQ(i, hexIds.size());
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::InvalidECSql, stmt.Prepare(m_ecdb, "SELECT ECClassId FROM IdSet(?,?), meta.ECClassDef where ECClassId = id group by ECClassId"));
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[1,1,1,1]')"));
        
        int i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ(i+1, stmt.GetValueInt64(0));
            i++;
            }
        ASSERT_EQ(i, 1);
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[-1,-2,3,-4,5]')"));
        // negative int64 numbers are ids with the high bit set (how SQLite stores them), so they are reinterpreted as unsigned
        for (int64_t expected : {INT64_C(3), INT64_C(5), INT64_C(-4), INT64_C(-2), INT64_C(-1)})
            {
            ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
            ASSERT_EQ(expected, stmt.GetValueInt64(0));
            }
        ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
        }
        {
        std::vector<int> ids = std::vector<int>{0,1,1,2};
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet(?)"));
        IECSqlBinder& binder = stmt.GetBinder(1);

        for(auto& i : ids)
            {
            ASSERT_EQ(ECSqlStatus::Success, binder.AddArrayElement().BindInt(i));
            }
        // 0 is not allowed so empty table and dhould log error
        ASSERT_EQ(BE_SQLITE_ERROR, stmt.Step());
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[\"-1\",\"-2\",\"3\",\"-4\",\"5\"]')"));
        // negative values are not allowed so empty table and should log error
        ASSERT_EQ(BE_SQLITE_ERROR, stmt.Step());
        }
        {
        std::vector<Utf8String> stringIds = std::vector<Utf8String>{"-1", "-2", "3", "-4", "5"};
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet(?)"));
        IECSqlBinder& binder = stmt.GetBinder(1);

        for(auto& i : stringIds)
            {
            if(i.EqualsIAscii("3") || i.EqualsIAscii("5"))
                ASSERT_EQ(ECSqlStatus::Success, binder.AddArrayElement().BindText(i.c_str(), IECSqlBinder::MakeCopy::No));
            else
                ASSERT_EQ(ECSqlStatus::Error, binder.AddArrayElement().BindText(i.c_str(), IECSqlBinder::MakeCopy::No));
            }
        // Binding negative values will fail so for the negative values binder.AddArrayElement().BindText() will be empty array element which are not allowed so empty table and should log error
        ASSERT_EQ(BE_SQLITE_ERROR, stmt.Step());
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[\"0xFFFFFFFF\",3,4,5]')"));
        int i = 3;
        while (i<=5)
            {
            ASSERT_EQ(BE_SQLITE_ROW,  stmt.Step());
            ASSERT_EQ(i, stmt.GetValueInt64(0));
            i++;
            }
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[\"0x0\",3,4,5]')"));
        // 0 values are not allowed so empty table and should log error
        ASSERT_EQ(BE_SQLITE_ERROR, stmt.Step());
        }
        {
        std::vector<Utf8String> hexIds = std::vector<Utf8String>{"0x1", "0x2", "0x3", "4", "5"};

        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT ECInstanceId FROM IdSet(?), meta.ECClassDef where ECInstanceId = id group by ECInstanceId"));
        IECSqlBinder& arrayBinder = stmt.GetBinder(1);
        for(int i =0;i<hexIds.size();i++)
            {
            IECSqlBinder& elementBinder = arrayBinder.AddArrayElement();
            ASSERT_EQ(ECSqlStatus::Success, elementBinder.BindText(hexIds[i].c_str(), IECSqlBinder::MakeCopy::No));
            }
        int i = 0;
        while (i<=2)
            {
            ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
            ASSERT_EQ(BeStringUtilities::ParseHex(hexIds[i++].c_str()), stmt.GetValueInt64(0));
            }

        ASSERT_EQ(ECSqlStatus::Success, stmt.ClearBindings());

        ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
        ASSERT_EQ(BeStringUtilities::ParseHex(hexIds[i++].c_str()), stmt.GetValueInt64(0));

        ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
        ASSERT_EQ(BeStringUtilities::ParseHex(hexIds[i++].c_str()), stmt.GetValueInt64(0));

        ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
        }
        {
        std::vector<Utf8String> ids = std::vector<Utf8String>{"0x1", "0x2", "0x3", "4.5", "5.5"};

        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT ECInstanceId FROM ECVLib.IdSet(?), meta.ECClassDef where ECInstanceId = id group by ECInstanceId"));
        IECSqlBinder& arrayBinder = stmt.GetBinder(1);
        for(int i =0;i<ids.size();i++)
            {
            IECSqlBinder& elementBinder = arrayBinder.AddArrayElement();
            if(i == 3 || i == 4)
                ASSERT_EQ(ECSqlStatus::Error, elementBinder.BindText(ids[i].c_str(), IECSqlBinder::MakeCopy::No));
            else
                ASSERT_EQ(ECSqlStatus::Success, elementBinder.BindText(ids[i].c_str(), IECSqlBinder::MakeCopy::No));
            }

        // "4.5" and "5.5" are not allowed to bind so empty array element so should fail and log error
        ASSERT_EQ(BE_SQLITE_ERROR, stmt.Step());

        ECSqlStatus stat = stmt.Reset();
        ASSERT_EQ(stat.IsSQLiteError(), true ); // As we are not stepping successfully in the statement so reset fails from sqlite side
        ASSERT_EQ(ECSqlStatus::Success, stmt.ClearBindings());

        std::vector<double> dec_ids = std::vector<double>{1, 2, 4.5, 3, 5.5};
        IECSqlBinder& arrayBinder_two = stmt.GetBinder(1);
        for(int i =0;i<dec_ids.size();i++)
            {
            IECSqlBinder& elementBinder = arrayBinder_two.AddArrayElement();
            ASSERT_EQ(ECSqlStatus::Success, elementBinder.BindDouble(dec_ids[i]));
            }
        
        // 4.5 and 5.5 are not allowed so should fail and log error
        ASSERT_EQ(BE_SQLITE_ERROR, stmt.Step());
        }
        {
        std::vector<Utf8String> ids = std::vector<Utf8String>{"0x1", "0x2", "0x3", "4.5", "5.5"};

        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT ECInstanceId FROM IdSet(?), meta.ECClassDef where ECInstanceId = id group by ECInstanceId"));
        IECSqlBinder& arrayBinder = stmt.GetBinder(1);
        for(int i =0;i<ids.size();i++)
            {
            IECSqlBinder& elementBinder = arrayBinder.AddArrayElement();
            if(i == 3 || i == 4)
                ASSERT_EQ(ECSqlStatus::Error, elementBinder.BindText(ids[i].c_str(), IECSqlBinder::MakeCopy::No));
            else
                ASSERT_EQ(ECSqlStatus::Success, elementBinder.BindText(ids[i].c_str(), IECSqlBinder::MakeCopy::No));
            }

        // "4.5" and "5.5" are not allowed to bind so empty array element so should fail and log error
        ASSERT_EQ(BE_SQLITE_ERROR, stmt.Step());

        ECSqlStatus stat = stmt.Reset();
        ASSERT_EQ(stat.IsSQLiteError(), true ); // As we are not stepping successfully in the statement so reset fails from sqlite side
        ASSERT_EQ(ECSqlStatus::Success, stmt.ClearBindings());

        std::vector<double> dec_ids = std::vector<double>{1, 2, 4.0, 3, 5.0};
        IECSqlBinder& arrayBinder_two = stmt.GetBinder(1);
        for(int i =0;i<dec_ids.size();i++)
            {
            IECSqlBinder& elementBinder = arrayBinder_two.AddArrayElement();
            ASSERT_EQ(ECSqlStatus::Success, elementBinder.BindDouble(dec_ids[i]));
            }
        
        int i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ((1+i++), stmt.GetValueInt64(0));
            }
        ASSERT_EQ(i, 5);
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT ECInstanceId FROM IdSet(?), meta.ECClassDef where ECInstanceId = id group by ECInstanceId"));

        std::vector<double> dec_ids = std::vector<double>{1, 2, 4.0, 3, 5.0};
        IECSqlBinder& arrayBinder = stmt.GetBinder(1);
        for(int i =0;i<dec_ids.size();i++)
            {
            IECSqlBinder& elementBinder = arrayBinder.AddArrayElement();
            ASSERT_EQ(ECSqlStatus::Success, elementBinder.BindDouble(dec_ids[i]));
            }
        
        int i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ((1+i++), stmt.GetValueInt64(0));
            }
        ASSERT_EQ(i, 5);

        ASSERT_EQ(ECSqlStatus::Success, stmt.Reset());

        i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ((1+i++), stmt.GetValueInt64(0));
            }
        ASSERT_EQ(i, 5);        
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT ECInstanceId FROM IdSet(?), meta.ECClassDef where ECInstanceId = id group by ECInstanceId"));

        std::vector<double> dec_ids = std::vector<double>{0,1,2,3.0};
        IECSqlBinder& arrayBinder = stmt.GetBinder(1);
        for(int i =0;i<dec_ids.size();i++)
            {
            IECSqlBinder& elementBinder = arrayBinder.AddArrayElement();
            ASSERT_EQ(ECSqlStatus::Success, elementBinder.BindDouble(dec_ids[i]));
            }
        
        // 0 is not allowed in IdSet VT so should fail and log error
        ASSERT_EQ(BE_SQLITE_ERROR, stmt.Step());      
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT ECInstanceId FROM IdSet(?), meta.ECClassDef where ECInstanceId = id group by ECInstanceId"));

        std::vector<Utf8String> dec_ids = std::vector<Utf8String>{"0","1","2","3.0"};
        IECSqlBinder& arrayBinder = stmt.GetBinder(1);
        for(int i =0;i<dec_ids.size();i++)
            {
            IECSqlBinder& elementBinder = arrayBinder.AddArrayElement();
            if(i == dec_ids.size() - 1)
                ASSERT_EQ(ECSqlStatus::Error, elementBinder.BindText(dec_ids[i].c_str(), IECSqlBinder::MakeCopy::No));
            else
                ASSERT_EQ(ECSqlStatus::Success, elementBinder.BindText(dec_ids[i].c_str(), IECSqlBinder::MakeCopy::No));
            }
        
        // "0" are not allowed to bind so empty array element so should fail and log error
        ASSERT_EQ(BE_SQLITE_ERROR, stmt.Step());      
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT ECInstanceId FROM IdSet('[\"0\",\"1\",\"2\",\"3.0\"]'), meta.ECClassDef where ECInstanceId = id group by ECInstanceId"));
        
        // "0" is not allowed in IdSet VT so should fail and log error
        ASSERT_EQ(BE_SQLITE_ERROR, stmt.Step());      
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT ECInstanceId FROM IdSet('[\"1\",\"2\",\"3.0\"]'), meta.ECClassDef where ECInstanceId = id group by ECInstanceId"));
        
        // "3.0" is not allowed in IdSet VT so should fail and log error
        ASSERT_EQ(BE_SQLITE_ERROR, stmt.Step());      
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::InvalidECSql, stmt.Prepare(m_ecdb, "SELECT id FROM  .IdSet('[1,2,3,4,5]')"));
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::InvalidECSql, stmt.Prepare(m_ecdb, "SELECT id FROM .IdSet('[1,2,3,4,5]')"));
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::InvalidECSql, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet"));
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT a.id FROM ECVLib.IdSet('[1,2,3,4,5]') a, ECVLib.IdSet('[1,2,3,4,5]') b where a.id = b.id"));

        int i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ((1+i++), stmt.GetValueInt64(0));
            }
        ASSERT_EQ(i, 5);
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT a.id, b.id FROM ECVLib.IdSet('[1,2,3,4,5]') a, ECVLib.IdSet('[1,2,3,4,5]') b where a.id = b.id"));

        int i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            int64_t expectedValue = 1 + i++;
            ASSERT_EQ(expectedValue, stmt.GetValueInt64(0));
            ASSERT_EQ(expectedValue, stmt.GetValueInt64(1));
            }
        ASSERT_EQ(i, 5);
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT a.id x, b.id y FROM ECVLib.IdSet('[1,2,3,4,5]') a, ECVLib.IdSet('[1,2,3,4,5]') b where a.id = b.id"));

        int i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            int64_t expectedValue = 1 + i++;
            ASSERT_EQ(expectedValue, stmt.GetValueInt64(0));
            ASSERT_EQ(expectedValue, stmt.GetValueInt64(1));
            }
        ASSERT_EQ(i, 5);
        ASSERT_EQ(stmt.GetColumnCount(), 2);
        ASSERT_STREQ("x", stmt.GetColumnInfo(0).GetProperty()->GetName().c_str());
        ASSERT_STREQ("y", stmt.GetColumnInfo(1).GetProperty()->GetName().c_str());
        }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(ECDbIdSetVirtualTableTestFixture, IdSetWithJOINS) {
    ASSERT_EQ(BentleyStatus::SUCCESS, SetupECDb("IdSet_with_JOINS.ecdb", SchemaItem(R"xml(<?xml version='1.0' encoding='utf-8'?>
    <ECSchema schemaName='TestSchema' alias='ts' version='10.10.10' xmlns='http://www.bentley.com/schemas/Bentley.ECXML.3.1'>
        <ECEntityClass typeName='A' >
            <ECProperty propertyName="str_prop" typeName="string" />
            <ECProperty propertyName="int_prop" typeName="int" />
        </ECEntityClass>
        </ECSchema>)xml")));

    std::vector<BeInt64Id> listOfIds;
    std::vector<Utf8CP> listOfStringVal = {"str1", "str2", "str3", "str4","str5", "str6", "str7", "str8", "str9", "str10"};
    ECSqlStatement insertStmt;
    ASSERT_EQ(ECSqlStatus::Success, insertStmt.Prepare(m_ecdb, "INSERT INTO ts.A(str_prop, int_prop) VALUES(?,?)"));
    for(int i =1;i<=10;i++)
        {
        insertStmt.BindText(1, listOfStringVal[i-1], IECSqlBinder::MakeCopy::No);
        insertStmt.BindInt(2, i);
        ECInstanceKey key;
        if(insertStmt.Step(key) != BE_SQLITE_DONE)
            break;
        listOfIds.push_back((BeInt64Id)key.GetInstanceId());
        insertStmt.ClearBindings();
        insertStmt.Reset();
        }
    ASSERT_EQ(10, listOfIds.size());
    if("testing normal joins with IdSet")
        {
        ECSqlStatement selectStmt;
        ASSERT_EQ(ECSqlStatus::Success, selectStmt.Prepare(m_ecdb, "Select test.str_prop, test.int_prop, v.id from ts.A test JOIN IdSet(?) v on test.ECInstanceId = v.id"));
        IECSqlBinder& binder = selectStmt.GetBinder(1);
        ASSERT_EQ(ECSqlStatus::Success,binder.AddArrayElement().BindId(listOfIds[3]));
        ASSERT_EQ(ECSqlStatus::Success,binder.AddArrayElement().BindId(listOfIds[6]));
        ASSERT_EQ(ECSqlStatus::Success,binder.AddArrayElement().BindId(listOfIds[7]));
        ASSERT_STREQ("str_prop", selectStmt.GetColumnInfo(0).GetProperty()->GetName().c_str());
        ASSERT_STREQ("int_prop", selectStmt.GetColumnInfo(1).GetProperty()->GetName().c_str());
        ASSERT_STREQ("id", selectStmt.GetColumnInfo(2).GetProperty()->GetName().c_str());
        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str4", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(4, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(listOfIds[3], selectStmt.GetValueId<BeInt64Id>(2)) << "id";

        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str7", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(7, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(listOfIds[6], selectStmt.GetValueId<BeInt64Id>(2)) << "id";

        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str8", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(8, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(listOfIds[7], selectStmt.GetValueId<BeInt64Id>(2)) << "id";

        ASSERT_EQ(BE_SQLITE_DONE, selectStmt.Step());

        ASSERT_STREQ("SELECT [test].[str_prop],[test].[int_prop],v.id FROM (SELECT [Id] ECInstanceId,88 ECClassId,[str_prop],[int_prop] FROM [main].[ts_A]) [test] INNER JOIN IdSet(:_ecdb_sqlparam_ix1_col1) v ON [test].[ECInstanceId]=v.id ", selectStmt.GetNativeSql());
        }
    if("testing inner join with IdSet")
        {
        ECSqlStatement selectStmt;
        ASSERT_EQ(ECSqlStatus::Success, selectStmt.Prepare(m_ecdb, "Select test.str_prop, test.int_prop, v.id from ts.A test INNER JOIN IdSet(?) v on test.ECInstanceId = v.id"));
        IECSqlBinder& binder = selectStmt.GetBinder(1);
        ASSERT_EQ(ECSqlStatus::Success,binder.AddArrayElement().BindId(listOfIds[3]));
        ASSERT_EQ(ECSqlStatus::Success,binder.AddArrayElement().BindId(listOfIds[6]));
        ASSERT_EQ(ECSqlStatus::Success,binder.AddArrayElement().BindId(listOfIds[7]));
        ASSERT_STREQ("str_prop", selectStmt.GetColumnInfo(0).GetProperty()->GetName().c_str());
        ASSERT_STREQ("int_prop", selectStmt.GetColumnInfo(1).GetProperty()->GetName().c_str());
        ASSERT_STREQ("id", selectStmt.GetColumnInfo(2).GetProperty()->GetName().c_str());
        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str4", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(4, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(listOfIds[3], selectStmt.GetValueId<BeInt64Id>(2)) << "id";

        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str7", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(7, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(listOfIds[6], selectStmt.GetValueId<BeInt64Id>(2)) << "id";

        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str8", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(8, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(listOfIds[7], selectStmt.GetValueId<BeInt64Id>(2)) << "id";

        ASSERT_EQ(BE_SQLITE_DONE, selectStmt.Step());
        ASSERT_STREQ("SELECT [test].[str_prop],[test].[int_prop],v.id FROM (SELECT [Id] ECInstanceId,88 ECClassId,[str_prop],[int_prop] FROM [main].[ts_A]) [test] INNER JOIN IdSet(:_ecdb_sqlparam_ix1_col1) v ON [test].[ECInstanceId]=v.id ", selectStmt.GetNativeSql());
        }
    if("testing right outer join with IdSet")
        {
        ECSqlStatement selectStmt;
        ASSERT_EQ(ECSqlStatus::Success, selectStmt.Prepare(m_ecdb, "Select test.str_prop, test.int_prop, v.id from ts.A test RIGHT OUTER JOIN IdSet(?) v on test.ECInstanceId = v.id"));
        IECSqlBinder& binder = selectStmt.GetBinder(1);
        ASSERT_EQ(ECSqlStatus::Success,binder.AddArrayElement().BindId(listOfIds[3]));
        ASSERT_EQ(ECSqlStatus::Success,binder.AddArrayElement().BindId(listOfIds[6]));
        ASSERT_EQ(ECSqlStatus::Success,binder.AddArrayElement().BindId(listOfIds[7]));
        ASSERT_STREQ("str_prop", selectStmt.GetColumnInfo(0).GetProperty()->GetName().c_str());
        ASSERT_STREQ("int_prop", selectStmt.GetColumnInfo(1).GetProperty()->GetName().c_str());
        ASSERT_STREQ("id", selectStmt.GetColumnInfo(2).GetProperty()->GetName().c_str());
        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str4", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(4, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(listOfIds[3], selectStmt.GetValueId<BeInt64Id>(2)) << "id";

        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str7", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(7, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(listOfIds[6], selectStmt.GetValueId<BeInt64Id>(2)) << "id";

        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str8", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(8, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(listOfIds[7], selectStmt.GetValueId<BeInt64Id>(2)) << "id";

        ASSERT_EQ(BE_SQLITE_DONE, selectStmt.Step());
        ASSERT_STREQ("SELECT [test].[str_prop],[test].[int_prop],v.id FROM (SELECT [Id] ECInstanceId,88 ECClassId,[str_prop],[int_prop] FROM [main].[ts_A]) [test] RIGHT OUTER JOIN IdSet(:_ecdb_sqlparam_ix1_col1) v ON [test].[ECInstanceId]=v.id ", selectStmt.GetNativeSql());
        }
    if("testing left outer join with IdSet")
        {
        ECSqlStatement selectStmt;
        ASSERT_EQ(ECSqlStatus::Success, selectStmt.Prepare(m_ecdb, "Select test.str_prop, test.int_prop, v.id from ts.A test LEFT OUTER JOIN IdSet(?) v on test.ECInstanceId = v.id"));
        IECSqlBinder& binder = selectStmt.GetBinder(1);
        ASSERT_EQ(ECSqlStatus::Success,binder.AddArrayElement().BindId(listOfIds[3]));
        ASSERT_EQ(ECSqlStatus::Success,binder.AddArrayElement().BindId(listOfIds[6]));
        ASSERT_EQ(ECSqlStatus::Success,binder.AddArrayElement().BindId(listOfIds[7]));
        ASSERT_STREQ("str_prop", selectStmt.GetColumnInfo(0).GetProperty()->GetName().c_str());
        ASSERT_STREQ("int_prop", selectStmt.GetColumnInfo(1).GetProperty()->GetName().c_str());
        ASSERT_STREQ("id", selectStmt.GetColumnInfo(2).GetProperty()->GetName().c_str());
        
        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str1", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(1, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(selectStmt.IsValueNull(2), true) << "id";

        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str2", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(2, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(selectStmt.IsValueNull(2), true) << "id";

        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str3", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(3, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(selectStmt.IsValueNull(2), true) << "id";

        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str4", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(4, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(listOfIds[3], selectStmt.GetValueId<BeInt64Id>(2)) << "id";

        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str5", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(5, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(selectStmt.IsValueNull(2), true) << "id";

        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str6", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(6, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(selectStmt.IsValueNull(2), true) << "id";

        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str7", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(7, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(listOfIds[6], selectStmt.GetValueId<BeInt64Id>(2)) << "id";

        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str8", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(8, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(listOfIds[7], selectStmt.GetValueId<BeInt64Id>(2)) << "id";

        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str9", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(9, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(selectStmt.IsValueNull(2), true) << "id";

        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str10", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(10, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(selectStmt.IsValueNull(2), true) << "id";

        ASSERT_EQ(BE_SQLITE_DONE, selectStmt.Step());
        ASSERT_STREQ("SELECT [test].[str_prop],[test].[int_prop],v.id FROM (SELECT [Id] ECInstanceId,88 ECClassId,[str_prop],[int_prop] FROM [main].[ts_A]) [test] LEFT OUTER JOIN IdSet(:_ecdb_sqlparam_ix1_col1) v ON [test].[ECInstanceId]=v.id ", selectStmt.GetNativeSql());
        }
    if("testing left outer join with IdSet")
        {
        ECSqlStatement selectStmt;
        ASSERT_EQ(ECSqlStatus::InvalidECSql, selectStmt.Prepare(m_ecdb, "Select test.str_prop, test.int_prop, v.id from ts.A test OUTER JOIN IdSet(?) v on test.ECInstanceId = v.id"));
        }
} 
//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(ECDbIdSetVirtualTableTestFixture, Testing_casing_of_IdSet) {
    ASSERT_EQ(BentleyStatus::SUCCESS, SetupECDb("IdSet_with_JOINS.ecdb", SchemaItem(R"xml(<?xml version='1.0' encoding='utf-8'?>
    <ECSchema schemaName='TestSchema' alias='ts' version='10.10.10' xmlns='http://www.bentley.com/schemas/Bentley.ECXML.3.1'>
        <ECEntityClass typeName='A' >
            <ECProperty propertyName="str_prop" typeName="string" />
            <ECProperty propertyName="int_prop" typeName="int" />
        </ECEntityClass>
        </ECSchema>)xml")));

    std::vector<BeInt64Id> listOfIds;
    std::vector<Utf8CP> listOfStringVal = {"str1", "str2", "str3", "str4","str5", "str6", "str7", "str8", "str9", "str10"};
    ECSqlStatement insertStmt;
    ASSERT_EQ(ECSqlStatus::Success, insertStmt.Prepare(m_ecdb, "INSERT INTO ts.A(str_prop, int_prop) VALUES(?,?)"));
    for(int i =1;i<=10;i++)
        {
        insertStmt.BindText(1, listOfStringVal[i-1], IECSqlBinder::MakeCopy::No);
        insertStmt.BindInt(2, i);
        ECInstanceKey key;
        if(insertStmt.Step(key) != BE_SQLITE_DONE)
            break;
        listOfIds.push_back((BeInt64Id)key.GetInstanceId());
        insertStmt.ClearBindings();
        insertStmt.Reset();
        }
    ASSERT_EQ(10, listOfIds.size());
    if("testing normal joins with IdSet")
        {
        ECSqlStatement selectStmt;
        ASSERT_EQ(ECSqlStatus::Success, selectStmt.Prepare(m_ecdb, "Select test.str_prop, test.int_prop, v.id from ts.A test JOIN idset(?) v on test.ECInstanceId = v.id"));
        IECSqlBinder& binder = selectStmt.GetBinder(1);
        ASSERT_EQ(ECSqlStatus::Success,binder.AddArrayElement().BindId(listOfIds[3]));
        ASSERT_EQ(ECSqlStatus::Success,binder.AddArrayElement().BindId(listOfIds[6]));
        ASSERT_EQ(ECSqlStatus::Success,binder.AddArrayElement().BindId(listOfIds[7]));
        ASSERT_STREQ("str_prop", selectStmt.GetColumnInfo(0).GetProperty()->GetName().c_str());
        ASSERT_STREQ("int_prop", selectStmt.GetColumnInfo(1).GetProperty()->GetName().c_str());
        ASSERT_STREQ("id", selectStmt.GetColumnInfo(2).GetProperty()->GetName().c_str());
        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str4", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(4, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(listOfIds[3], selectStmt.GetValueId<BeInt64Id>(2)) << "id";

        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str7", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(7, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(listOfIds[6], selectStmt.GetValueId<BeInt64Id>(2)) << "id";

        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str8", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(8, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(listOfIds[7], selectStmt.GetValueId<BeInt64Id>(2)) << "id";

        ASSERT_EQ(BE_SQLITE_DONE, selectStmt.Step());

        ASSERT_STREQ("SELECT [test].[str_prop],[test].[int_prop],v.id FROM (SELECT [Id] ECInstanceId,88 ECClassId,[str_prop],[int_prop] FROM [main].[ts_A]) [test] INNER JOIN idset(:_ecdb_sqlparam_ix1_col1) v ON [test].[ECInstanceId]=v.id ", selectStmt.GetNativeSql());
        }
    if("testing right outer join with IdSet")
        {
        ECSqlStatement selectStmt;
        ASSERT_EQ(ECSqlStatus::Success, selectStmt.Prepare(m_ecdb, "Select test.str_prop, test.int_prop, v.id from ts.A test RIGHT OUTER JOIN idSet(?) v on test.ECInstanceId = v.id"));
        IECSqlBinder& binder = selectStmt.GetBinder(1);
        ASSERT_EQ(ECSqlStatus::Success,binder.AddArrayElement().BindId(listOfIds[3]));
        ASSERT_EQ(ECSqlStatus::Success,binder.AddArrayElement().BindId(listOfIds[6]));
        ASSERT_EQ(ECSqlStatus::Success,binder.AddArrayElement().BindId(listOfIds[7]));
        ASSERT_STREQ("str_prop", selectStmt.GetColumnInfo(0).GetProperty()->GetName().c_str());
        ASSERT_STREQ("int_prop", selectStmt.GetColumnInfo(1).GetProperty()->GetName().c_str());
        ASSERT_STREQ("id", selectStmt.GetColumnInfo(2).GetProperty()->GetName().c_str());
        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str4", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(4, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(listOfIds[3], selectStmt.GetValueId<BeInt64Id>(2)) << "id";

        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str7", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(7, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(listOfIds[6], selectStmt.GetValueId<BeInt64Id>(2)) << "id";

        ASSERT_EQ(BE_SQLITE_ROW, selectStmt.Step());
        ASSERT_STREQ("str8", selectStmt.GetValueText(0)) << "str_prop";
        ASSERT_EQ(8, selectStmt.GetValueInt(1)) << "int_prop";
        ASSERT_EQ(listOfIds[7], selectStmt.GetValueId<BeInt64Id>(2)) << "id";

        ASSERT_EQ(BE_SQLITE_DONE, selectStmt.Step());
        ASSERT_STREQ("SELECT [test].[str_prop],[test].[int_prop],v.id FROM (SELECT [Id] ECInstanceId,88 ECClassId,[str_prop],[int_prop] FROM [main].[ts_A]) [test] RIGHT OUTER JOIN idSet(:_ecdb_sqlparam_ix1_col1) v ON [test].[ECInstanceId]=v.id ", selectStmt.GetNativeSql());
        }
        {
        std::vector<Utf8String> hexIds = std::vector<Utf8String>{"0x1", "0x2", "0x3", "4", "5"};

        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT ECInstanceId FROM ECVLib.IDset(?), meta.ECClassDef where ECInstanceId = id group by ECInstanceId"));
        IECSqlBinder& arrayBinder = stmt.GetBinder(1);
        for(int i =0;i<hexIds.size();i++)
            {
            IECSqlBinder& elementBinder = arrayBinder.AddArrayElement();
            ASSERT_EQ(ECSqlStatus::Success, elementBinder.BindText(hexIds[i].c_str(), IECSqlBinder::MakeCopy::No));
            }
        int i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ(BeStringUtilities::ParseHex(hexIds[i++].c_str()), stmt.GetValueInt64(0));
            }
        ASSERT_EQ(i, hexIds.size());

        ASSERT_EQ(ECSqlStatus::Success, stmt.Reset());
        ASSERT_EQ(ECSqlStatus::Success, stmt.ClearBindings());

        IECSqlBinder& arrayBinder_two = stmt.GetBinder(1);
        for(int i =0;i<hexIds.size();i++)
            {
            IECSqlBinder& elementBinder = arrayBinder_two.AddArrayElement();
            ASSERT_EQ(ECSqlStatus::Success, elementBinder.BindText(hexIds[i].c_str(), IECSqlBinder::MakeCopy::No));
            }
        i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ(BeStringUtilities::ParseHex(hexIds[i++].c_str()), stmt.GetValueInt64(0));
            }
        ASSERT_EQ(i, hexIds.size());
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM idset('[1,1,1,1]')"));
        
        int i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ(i+1, stmt.GetValueInt64(0));
            i++;
            }
        ASSERT_EQ(i, 1);
        }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(ECDbIdSetVirtualTableTestFixture, IdSetWithCTE) {
    ASSERT_EQ(BE_SQLITE_OK, SetupECDb("vtab.ecdb"));
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "WITH cte(InstanceId) AS (SELECT id FROM ECVLib.IdSet('[1,2,3,4,5]')) SELECT * FROM cte"));

        int i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ((1+i++), stmt.GetValueInt64(0));
            }
        ASSERT_EQ(i, 5);
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "WITH cte(InstanceId) AS (SELECT id FROM ECVLib.IdSet('[1,2,3,4,5]')) SELECT InstanceId FROM cte"));

        int i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ((1+i++), stmt.GetValueInt64(0));
            }
        ASSERT_EQ(i, 5);
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "WITH cte AS (SELECT id FROM ECVLib.IdSet('[1,2,3,4,5]')) SELECT * FROM cte"));

        int i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ((1+i++), stmt.GetValueInt64(0));
            }
        ASSERT_EQ(i, 5);
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "WITH cte(InstanceId) AS (SELECT * FROM ECVLib.IdSet('[1,2,3,4,5]')) SELECT * FROM cte"));

        int i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ((1+i++), stmt.GetValueInt64(0));
            }
        ASSERT_EQ(i, 5);
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "WITH cte(InstanceId) AS (SELECT * FROM ECVLib.IdSet('[1,2,3,4,5]')) SELECT * FROM cte, IdSet('[3,4,5,6,7,8]') WHERE InstanceId = id"));

        int i = 2;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ((1+i++), stmt.GetValueInt64(0));
            }
        ASSERT_EQ(i, 5);
        }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(ECDbIdSetVirtualTableTestFixture, IdSetWithUnion) {
    ASSERT_EQ(BE_SQLITE_OK, SetupECDb("vtab.ecdb"));
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM ECVLib.IdSet('[1,2,3,4,5]') UNION SELECT id FROM ECVLib.IdSet('[1,2,3,4,5]')"));

        int i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ((1+i++), stmt.GetValueInt64(0));
            }
        ASSERT_EQ(i, 5);
        }
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT Id from IdSet('[\"1\"]') UNION SELECT Id from IdSet('[\"1\"]')"));

        int i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ((1+i++), stmt.GetValueInt64(0));
            }
        ASSERT_EQ(i, 1);
        }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(ECDbIdSetVirtualTableTestFixture, IdSetWithUnionAndCte) {
    ASSERT_EQ(BE_SQLITE_OK, SetupECDb("vtab.ecdb"));
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "WITH cte (ECInstanceId) AS (SELECT Id from IdSet('[\"1\"]') UNION SELECT Id from IdSet('[\"1\"]')) SELECT * FROM cte"));

        int i = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ((1+i++), stmt.GetValueInt64(0));
            }
        ASSERT_EQ(i, 1);
        }
}


//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(ECDbIdSetVirtualTableTestFixture, PointLookupOptimization) {
    ASSERT_EQ(BE_SQLITE_OK, SetupECDb("idset_point_lookup.ecdb"));
    m_ecdb.Analyze();
    ReopenECDb();

    // Point lookup: id found in set
    if ("point lookup - id found")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[1,2,3,4,5]') WHERE id = 3"));
        int count = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ(3, stmt.GetValueInt64(0));
            count++;
            }
        ASSERT_EQ(1, count);
        }

    // Point lookup: id NOT in set — expect 0 rows
    if ("point lookup - id not found")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[1,2,3,4,5]') WHERE id = 999"));
        ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
        }

    // Point lookup: first element in set
    if ("point lookup - first element")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[10,20,30]') WHERE id = 10"));
        ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
        ASSERT_EQ(10, stmt.GetValueInt64(0));
        ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
        }

    // Point lookup: last element in set
    if ("point lookup - last element")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[10,20,30]') WHERE id = 30"));
        ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
        ASSERT_EQ(30, stmt.GetValueInt64(0));
        ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
        }

    // Point lookup: single-element set, found
    if ("point lookup - single element found")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[42]') WHERE id = 42"));
        ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
        ASSERT_EQ(42, stmt.GetValueInt64(0));
        ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
        }

    // Point lookup: single-element set, not found
    if ("point lookup - single element not found")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[42]') WHERE id = 99"));
        ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
        }

    // Point lookup: verify query plan uses INDEX 3 (both json + id EQ constraints)
    if ("point lookup - verify query plan")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[1,2,3,4,5]') WHERE id = 3"));
        auto explain = m_ecdb.ExplainQuery(stmt.GetNativeSql(), true);
        ASSERT_TRUE(explain.Contains("SCAN IdSet VIRTUAL TABLE INDEX 3"));
        }

    // Full scan: verify query plan uses SCAN (index 1 = only json)
    if ("full scan - verify query plan")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[1,2,3,4,5]')"));
        auto explain = m_ecdb.ExplainQuery(stmt.GetNativeSql(), true);
        ASSERT_TRUE(explain.Contains("SCAN IdSet VIRTUAL TABLE INDEX 1"));
        }

    // Point lookup with duplicates in set — should still return one row
    if ("point lookup - duplicates in set")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[5,5,5,5,5]') WHERE id = 5"));
        ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
        ASSERT_EQ(5, stmt.GetValueInt64(0));
        ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
        }

    // Point lookup with unsorted input — binary search should still work after SortAndDedupe
    if ("point lookup - unsorted input")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[50,10,30,20,40]') WHERE id = 30"));
        ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
        ASSERT_EQ(30, stmt.GetValueInt64(0));
        ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
        }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(ECDbIdSetVirtualTableTestFixture, PointLookupWithJoin) {
    ASSERT_EQ(BentleyStatus::SUCCESS, SetupECDb("idset_point_lookup_join.ecdb", SchemaItem(R"xml(<?xml version='1.0' encoding='utf-8'?>
    <ECSchema schemaName='TestSchema' alias='ts' version='10.10.10' xmlns='http://www.bentley.com/schemas/Bentley.ECXML.3.1'>
        <ECEntityClass typeName='Element' >
            <ECProperty propertyName="label" typeName="string" />
        </ECEntityClass>
        </ECSchema>)xml")));

    // Insert 20 rows
    ECSqlStatement insertStmt;
    ASSERT_EQ(ECSqlStatus::Success, insertStmt.Prepare(m_ecdb, "INSERT INTO ts.Element(label) VALUES(?)"));
    std::vector<BeInt64Id> allIds;
    for (int i = 1; i <= 20; i++)
        {
        Utf8PrintfString label("elem_%d", i);
        insertStmt.BindText(1, label.c_str(), IECSqlBinder::MakeCopy::Yes);
        ECInstanceKey key;
        ASSERT_EQ(BE_SQLITE_DONE, insertStmt.Step(key));
        allIds.push_back((BeInt64Id)key.GetInstanceId());
        insertStmt.ClearBindings();
        insertStmt.Reset();
        }
    ASSERT_EQ(20u, allIds.size());
    m_ecdb.SaveChanges();

    // JOIN with IdSet — should use point lookup optimization (scan real table, probe IdSet)
    if ("JOIN uses point lookup")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT e.label FROM ts.Element e JOIN IdSet(?) v ON e.ECInstanceId = v.id"));
        IECSqlBinder& binder = stmt.GetBinder(1);
        ASSERT_EQ(ECSqlStatus::Success, binder.AddArrayElement().BindId(allIds[2]));
        ASSERT_EQ(ECSqlStatus::Success, binder.AddArrayElement().BindId(allIds[9]));
        ASSERT_EQ(ECSqlStatus::Success, binder.AddArrayElement().BindId(allIds[14]));

        std::vector<Utf8String> results;
        while (stmt.Step() == BE_SQLITE_ROW)
            results.push_back(stmt.GetValueText(0));

        ASSERT_EQ(3u, results.size());
        ASSERT_STREQ("elem_3", results[0].c_str());
        ASSERT_STREQ("elem_10", results[1].c_str());
        ASSERT_STREQ("elem_15", results[2].c_str());
        }

    // JOIN with IdSet containing IDs not in the table — should return only matching rows
    if ("JOIN with non-existent IDs")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT e.label FROM ts.Element e JOIN IdSet('[999,1000,1001]') v ON e.ECInstanceId = v.id"));

        int count = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            count++;
        ASSERT_EQ(0, count);
        }

    // Cross-join with WHERE id = col — same as implicit join, point lookup should kick in
    if ("cross join with WHERE clause")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT e.label FROM ts.Element e, IdSet(?) v WHERE e.ECInstanceId = v.id"));
        IECSqlBinder& binder = stmt.GetBinder(1);
        ASSERT_EQ(ECSqlStatus::Success, binder.AddArrayElement().BindId(allIds[0]));
        ASSERT_EQ(ECSqlStatus::Success, binder.AddArrayElement().BindId(allIds[19]));

        std::vector<Utf8String> results;
        while (stmt.Step() == BE_SQLITE_ROW)
            results.push_back(stmt.GetValueText(0));

        ASSERT_EQ(2u, results.size());
        ASSERT_STREQ("elem_1", results[0].c_str());
        ASSERT_STREQ("elem_20", results[1].c_str());
        }

    // IdSet used in IN subquery — should work correctly
    if ("IdSet in IN subquery")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT label FROM ts.Element WHERE ECInstanceId IN (SELECT id FROM IdSet('[1,2,3]'))"));

        int count = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            count++;
        // Expect up to 3 rows (depends on actual ECInstanceId values assigned)
        ASSERT_TRUE(count > 0 && count <= 3);
        }

    // Reuse prepared statement with different bindings — verify caching works
    if ("reuse with different bindings")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT e.label FROM ts.Element e JOIN IdSet(?) v ON e.ECInstanceId = v.id"));

        // First execution with 2 IDs
        IECSqlBinder& binder1 = stmt.GetBinder(1);
        ASSERT_EQ(ECSqlStatus::Success, binder1.AddArrayElement().BindId(allIds[0]));
        ASSERT_EQ(ECSqlStatus::Success, binder1.AddArrayElement().BindId(allIds[1]));

        int count1 = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            count1++;
        ASSERT_EQ(2, count1);

        // Reset and rebind with different IDs
        ASSERT_EQ(ECSqlStatus::Success, stmt.Reset());
        ASSERT_EQ(ECSqlStatus::Success, stmt.ClearBindings());

        IECSqlBinder& binder2 = stmt.GetBinder(1);
        ASSERT_EQ(ECSqlStatus::Success, binder2.AddArrayElement().BindId(allIds[5]));
        ASSERT_EQ(ECSqlStatus::Success, binder2.AddArrayElement().BindId(allIds[10]));
        ASSERT_EQ(ECSqlStatus::Success, binder2.AddArrayElement().BindId(allIds[15]));

        int count2 = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            count2++;
        ASSERT_EQ(3, count2);
        }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(ECDbIdSetVirtualTableTestFixture, SortedDeduplication) {
    ASSERT_EQ(BE_SQLITE_OK, SetupECDb("idset_sorted_dedup.ecdb"));

    // Full scan should return sorted, deduplicated IDs
    if ("unsorted input returns sorted output")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[5,3,1,4,2]')"));

        std::vector<int64_t> results;
        while (stmt.Step() == BE_SQLITE_ROW)
            results.push_back(stmt.GetValueInt64(0));

        ASSERT_EQ(5u, results.size());
        for (size_t i = 0; i < results.size(); i++)
            ASSERT_EQ((int64_t)(i + 1), results[i]) << "Results should be sorted";
        }

    // Duplicates are removed
    if ("duplicates removed")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[3,1,2,3,1,2,3]')"));

        std::vector<int64_t> results;
        while (stmt.Step() == BE_SQLITE_ROW)
            results.push_back(stmt.GetValueInt64(0));

        ASSERT_EQ(3u, results.size());
        ASSERT_EQ(1, results[0]);
        ASSERT_EQ(2, results[1]);
        ASSERT_EQ(3, results[2]);
        }

    // Large set with duplicates
    if ("large set deduplication")
        {
        // Build a JSON array with 100 IDs where many are duplicates
        Utf8String json = "[";
        for (int i = 0; i < 100; i++)
            {
            if (i > 0) json.append(",");
            Utf8PrintfString val("%d", (i % 20) + 1);
            json.append(val);
            }
        json.append("]");

        Utf8PrintfString ecsql("SELECT id FROM IdSet('%s')", json.c_str());
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, ecsql.c_str()));

        int count = 0;
        int64_t prev = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            int64_t val = stmt.GetValueInt64(0);
            ASSERT_GT(val, prev) << "Results should be strictly increasing (sorted and deduped)";
            prev = val;
            count++;
            }
        ASSERT_EQ(20, count) << "Should have exactly 20 unique IDs";
        }
}
#if 0
//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(ECDbIdSetVirtualTableTestFixture, PointLookupPerformanceGain) {
    GTEST_SKIP() << "This test is designed to measure performance difference between point lookup and full scan on IdSet. It may be flaky and is intended for manual runs when optimizing the IdSet implementation.";
    ASSERT_EQ(BE_SQLITE_OK, SetupECDb("idset_perf.ecdb"));

    // Build a large IdSet JSON array with 10,000 unique IDs
    Utf8String largeJson = "[";
    for (int i = 1; i <= 10000; i++)
        {
        if (i > 1) largeJson.append(",");
        Utf8PrintfString val("%d", i);
        largeJson.append(val);
        }
    largeJson.append("]");

    const int iterations = 1000;

    // Measure point lookup: WHERE id = <value> (binary search, O(log n))
    double pointLookupMs;
    if ("point lookup timing")
        {
        Utf8PrintfString ecsql("SELECT id FROM IdSet('%s') WHERE id = 5000", largeJson.c_str());
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, ecsql.c_str()));

        // Verify correctness first
        ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
        ASSERT_EQ(5000, stmt.GetValueInt64(0));
        ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
        stmt.Reset();

        // Verify query plan uses point lookup (INDEX 3)
        auto explain = m_ecdb.ExplainQuery(stmt.GetNativeSql(), true);
        ASSERT_TRUE(explain.Contains("VIRTUAL TABLE INDEX 3")) << "Expected point lookup plan (INDEX 3), got: " << explain.c_str();

        StopWatch timer(true);
        for (int i = 0; i < iterations; i++)
            {
            while (stmt.Step() == BE_SQLITE_ROW) {}
            stmt.Reset();
            }
        timer.Stop();
        pointLookupMs = timer.GetElapsedSeconds() * 1000.0;
        }

    // Measure full scan: no WHERE clause, iterates all 10,000 rows (O(n))
    double fullScanMs;
    if ("full scan timing")
        {
        Utf8PrintfString ecsql("SELECT id FROM IdSet('%s')", largeJson.c_str());
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, ecsql.c_str()));

        // Verify query plan uses full scan (INDEX 1)
        auto explain = m_ecdb.ExplainQuery(stmt.GetNativeSql(), true);
        ASSERT_TRUE(explain.Contains("VIRTUAL TABLE INDEX 1")) << "Expected full scan plan (INDEX 1), got: " << explain.c_str();

        StopWatch timer(true);
        for (int i = 0; i < iterations; i++)
            {
            while (stmt.Step() == BE_SQLITE_ROW) {}
            stmt.Reset();
            }
        timer.Stop();
        fullScanMs = timer.GetElapsedSeconds() * 1000.0;
        }

    // Point lookup should be significantly faster than full scan
    printf("  IdSet performance (10k ids, %d iterations):\n", iterations);
    printf("    Point lookup (id=5000): %.2f ms\n", pointLookupMs);
    printf("    Full scan (all 10k):    %.2f ms\n", fullScanMs);
    printf("    Speedup:                %.1fx\n", fullScanMs / pointLookupMs);

    // Point lookup via binary search on 10k elements should be much faster than scanning all 10k
    ASSERT_LT(pointLookupMs, fullScanMs) << "Point lookup should be faster than full scan";
    // With 10k elements, expect at least 5x speedup (binary search = ~14 comparisons vs 10k iterations)
    ASSERT_GT(fullScanMs / pointLookupMs, 5.0) << "Expected at least 5x speedup from point lookup optimization";

    // Measure join plan improvement: IdSet probed per-row instead of scanned
    if ("join query plan uses point lookup")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT ECInstanceId FROM meta.ECClassDef, IdSet('[1,2,3,4,5]') WHERE ECInstanceId = id"));
        auto explain = m_ecdb.ExplainQuery(stmt.GetNativeSql(), true);
        // With cost=1 for point lookup, planner should scan the real table and probe IdSet per row
        ASSERT_TRUE(explain.Contains("VIRTUAL TABLE INDEX 3")) << "Join should use point lookup (INDEX 3), got: " << explain.c_str();
        ASSERT_TRUE(explain.Contains("SCAN main.ec_Class")) << "Should scan real table, got: " << explain.c_str();
        }
}
#endif
//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(ECDbIdSetVirtualTableTestFixture, InAllAtOnceOptimization) {
    ASSERT_EQ(BE_SQLITE_OK, SetupECDb("idset_in.ecdb"));

    // Basic IN query — should use all-at-once optimization (INDEX 5 = json + IN)
    if ("basic IN returns matching ids")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[1,2,3,4,5,6,7,8,9,10]') WHERE id IN (3, 5, 7)"));
        bset<int64_t> results;
        while (stmt.Step() == BE_SQLITE_ROW)
            results.insert(stmt.GetValueInt64(0));
        ASSERT_EQ(3u, results.size());
        ASSERT_TRUE(results.count(3));
        ASSERT_TRUE(results.count(5));
        ASSERT_TRUE(results.count(7));
        }

    // IN with no matches
    if ("IN with no matches returns empty")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[1,2,3]') WHERE id IN (10, 20, 30)"));
        ASSERT_EQ(BE_SQLITE_DONE, stmt.Step()) << "No ids should match";
        }

    // IN with all matches
    if ("IN where all values match")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[10,20,30]') WHERE id IN (10, 20, 30)"));
        bset<int64_t> results;
        while (stmt.Step() == BE_SQLITE_ROW)
            results.insert(stmt.GetValueInt64(0));
        ASSERT_EQ(3u, results.size());
        ASSERT_TRUE(results.count(10));
        ASSERT_TRUE(results.count(20));
        ASSERT_TRUE(results.count(30));
        }

    // IN with single value — degenerates to point lookup behavior
    if ("IN with single value")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[1,2,3,4,5]') WHERE id IN (3)"));
        ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
        ASSERT_EQ(3, stmt.GetValueInt64(0));
        ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
        }

    // IN with duplicate values in the IN list
    if ("IN with duplicates in list")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[1,2,3]') WHERE id IN (2, 2, 2)"));
        int count = 0;
        while (stmt.Step() == BE_SQLITE_ROW)
            {
            ASSERT_EQ(2, stmt.GetValueInt64(0));
            count++;
            }
        // Binary search finds match for each duplicate, so we may get duplicates — that's acceptable
        ASSERT_GE(count, 1) << "Should find at least one match for id=2";
        }

    // Query plan verification — IN should use INDEX 5 (json=1 + IN=4)
    if ("query plan uses IN optimization")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[1,2,3,4,5]') WHERE id IN (2, 4)"));
        auto explain = m_ecdb.ExplainQuery(stmt.GetNativeSql(), true);
        ASSERT_TRUE(explain.Contains("VIRTUAL TABLE INDEX 5")) << "Expected IN plan (INDEX 5), got: " << explain.c_str();
        }
}

//---------------------------------------------------------------------------------------
// IDs with the high bit set (e.g. SchemaSync-reserved 0xfffff6...) are stored by SQLite as
// negative int64 values. IdSet must accept them on every path while still rejecting 0.
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(ECDbIdSetVirtualTableTestFixture, HighBitIds) {
    ASSERT_EQ(BentleyStatus::SUCCESS, SetupECDb("idset_high_bit_ids.ecdb", SchemaItem(R"xml(<?xml version='1.0' encoding='utf-8'?>
    <ECSchema schemaName='TestSchema' alias='ts' version='10.10.10' xmlns='http://www.bentley.com/schemas/Bentley.ECXML.3.1'>
        <ECEntityClass typeName='Element' >
            <ECProperty propertyName="label" typeName="string" />
        </ECEntityClass>
        </ECSchema>)xml")));

    const BeInt64Id lowId(UINT64_C(0x7fffff0000000001));
    const BeInt64Id highId(UINT64_C(0x8000000000000001));
    const BeInt64Id reservedId(UINT64_C(0xfffff60000000001));
    const BeInt64Id missingHighId(UINT64_C(0xfffff60000000002));

    {
    ECSqlStatement insertStmt;
    ASSERT_EQ(ECSqlStatus::Success, insertStmt.Prepare(m_ecdb, "INSERT INTO ts.Element(ECInstanceId, label) VALUES(?, ?)"));
    for (auto const& entry : std::vector<std::pair<BeInt64Id, Utf8CP>>{{lowId, "low"}, {highId, "high"}, {reservedId, "reserved"}})
        {
        ASSERT_EQ(ECSqlStatus::Success, insertStmt.BindId(1, entry.first));
        ASSERT_EQ(ECSqlStatus::Success, insertStmt.BindText(2, entry.second, IECSqlBinder::MakeCopy::No));
        ASSERT_EQ(BE_SQLITE_DONE, insertStmt.Step());
        insertStmt.ClearBindings();
        insertStmt.Reset();
        }
    m_ecdb.SaveChanges();
    }

    auto bindHighIds = [&](ECSqlStatement& stmt) {
        IECSqlBinder& binder = stmt.GetBinder(1);
        EXPECT_EQ(ECSqlStatus::Success, binder.AddArrayElement().BindId(highId));
        EXPECT_EQ(ECSqlStatus::Success, binder.AddArrayElement().BindId(reservedId));
    };
    // Steps to completion; returns the first column of every row as an unsigned id and records the final step result.
    auto readIds = [](ECSqlStatement& stmt) {
        std::set<uint64_t> ids;
        DbResult rc;
        while ((rc = stmt.Step()) == BE_SQLITE_ROW)
            ids.insert(stmt.GetValueId<BeInt64Id>(0).GetValueUnchecked());
        EXPECT_EQ(BE_SQLITE_DONE, rc) << stmt.GetECSql();
        return ids;
    };
    const std::set<uint64_t> expectedIds {highId.GetValueUnchecked(), reservedId.GetValueUnchecked()};

    if ("ECSqlStatement array binding with BindId")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet(?)"));
        bindHighIds(stmt);
        EXPECT_EQ(expectedIds, readIds(stmt)) << "BindId";
        }

    if ("ECSqlStatement array binding with hex strings")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet(?)"));
        IECSqlBinder& binder = stmt.GetBinder(1);
        EXPECT_EQ(ECSqlStatus::Success, binder.AddArrayElement().BindText("0x8000000000000001", IECSqlBinder::MakeCopy::No));
        EXPECT_EQ(ECSqlStatus::Success, binder.AddArrayElement().BindText("0xfffff60000000001", IECSqlBinder::MakeCopy::No));
        EXPECT_EQ(expectedIds, readIds(stmt)) << "BindText";
        }

    if ("JSON text forms: hex strings, unsigned and signed int64 numbers")
        {
        for (Utf8CP ecsql : {
                "SELECT id FROM IdSet('[\"0x8000000000000001\",\"0xfffff60000000001\"]')",
                "SELECT id FROM IdSet('[9223372036854775809,18446733078593273857]')",
                "SELECT id FROM IdSet('[-9223372036854775807,-10995116277759]')"})
            {
            ECSqlStatement stmt;
            ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, ecsql));
            EXPECT_EQ(expectedIds, readIds(stmt)) << ecsql;
            }
        }

    if ("zero is still rejected alongside high-bit ids")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[-9223372036854775807,0]')"));
        EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step());
        }

    if ("non-integer numbers are still rejected")
        {
        for (Utf8CP ecsql : {"SELECT id FROM IdSet('[1.5]')", "SELECT id FROM IdSet('[-1.5]')"})
            {
            ECSqlStatement stmt;
            ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, ecsql));
            EXPECT_EQ(BE_SQLITE_ERROR, stmt.Step()) << ecsql;
            }
        }

    if ("plain join")
        {
        for (Utf8CP ecsql : {
                "SELECT e.label FROM ts.Element e JOIN IdSet(?) v ON e.ECInstanceId = v.id ORDER BY e.label",
                "SELECT e.label FROM IdSet(?) v JOIN ts.Element e ON e.ECInstanceId = v.id ORDER BY e.label",
                "SELECT e.label FROM ts.Element e, IdSet(?) v WHERE e.ECInstanceId = v.id ORDER BY e.label"})
            {
            ECSqlStatement stmt;
            ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, ecsql));
            bindHighIds(stmt);
            std::vector<Utf8String> labels;
            DbResult rc;
            while ((rc = stmt.Step()) == BE_SQLITE_ROW)
                labels.push_back(stmt.GetValueText(0));
            EXPECT_EQ(BE_SQLITE_DONE, rc) << ecsql;
            EXPECT_EQ((std::vector<Utf8String>{"high", "reserved"}), labels) << ecsql;
            }
        }

    if ("id IN (...)")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet(?) WHERE id IN (?, ?, ?)"));
        ASSERT_TRUE(m_ecdb.ExplainQuery(stmt.GetNativeSql(), true).Contains("VIRTUAL TABLE INDEX 5"));
        bindHighIds(stmt);
        EXPECT_EQ(ECSqlStatus::Success, stmt.BindId(2, highId));
        EXPECT_EQ(ECSqlStatus::Success, stmt.BindId(3, reservedId));
        EXPECT_EQ(ECSqlStatus::Success, stmt.BindId(4, missingHighId));
        EXPECT_EQ(expectedIds, readIds(stmt)) << "id IN (...)";
        }

    if ("id IN (...) and id = ? with a set that parses without the numeric fix")
        {
        // Unsigned JSON numbers already parse, so these isolate the signed-value checks in Filter().
        ECSqlStatement inStmt;
        ASSERT_EQ(ECSqlStatus::Success, inStmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[9223372036854775809,18446733078593273857]') WHERE id IN (?, ?)"));
        EXPECT_EQ(ECSqlStatus::Success, inStmt.BindId(1, highId));
        EXPECT_EQ(ECSqlStatus::Success, inStmt.BindId(2, reservedId));
        EXPECT_EQ(expectedIds, readIds(inStmt)) << "unsigned JSON, id IN (...)";

        ECSqlStatement eqStmt;
        ASSERT_EQ(ECSqlStatus::Success, eqStmt.Prepare(m_ecdb, "SELECT id FROM IdSet('[9223372036854775809,18446733078593273857]') WHERE id = ?"));
        EXPECT_EQ(ECSqlStatus::Success, eqStmt.BindId(1, reservedId));
        EXPECT_EQ(std::set<uint64_t>{reservedId.GetValueUnchecked()}, readIds(eqStmt)) << "unsigned JSON, id = ?";
        }

    if ("id = ?")
        {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT id FROM IdSet(?) WHERE id = ?"));
        ASSERT_TRUE(m_ecdb.ExplainQuery(stmt.GetNativeSql(), true).Contains("VIRTUAL TABLE INDEX 3"));
        for (BeInt64Id const& id : {highId, reservedId, missingHighId})
            {
            stmt.Reset();
            stmt.ClearBindings();
            bindHighIds(stmt);
            EXPECT_EQ(ECSqlStatus::Success, stmt.BindId(2, id));
            std::set<uint64_t> expected;
            if (id != missingHighId)
                expected.insert(id.GetValueUnchecked());
            EXPECT_EQ(expected, readIds(stmt)) << "id = " << id.ToHexStr().c_str();
            }
        }

    if ("concurrent query BindIdSet")
        {
        BeIdSet idSet;
        idSet.insert(highId);
        idSet.insert(reservedId);
        ConcurrentQueryMgr::WithInstance(m_ecdb, [&](auto& mgr) {
            for (Utf8CP ecsql : {
                    "SELECT id FROM IdSet(?)",
                    "SELECT e.ECInstanceId FROM ts.Element e JOIN IdSet(?) v ON e.ECInstanceId = v.id"})
                {
                ECSqlReader reader(mgr, ecsql, ECSqlParams().BindIdSet(1, idSet));
                std::set<uint64_t> ids;
                try {
                    while (reader.Next())
                        ids.insert(BeInt64Id::FromString(reader.GetRow()[0].asString().c_str()).GetValueUnchecked());
                } catch (std::runtime_error const& e) {
                    ADD_FAILURE() << ecsql << ": " << e.what();
                }
                EXPECT_EQ(expectedIds, ids) << ecsql;
                }
        });
        }

    if ("concurrent query args in the JSON form core's QueryBinder.bindIdSet sends")
        {
        // Values are CompressedId64Set.compressArray() output from @itwin/core-bentley for the sorted ids.
        for (auto const& entry : std::vector<std::pair<Utf8CP, std::set<uint64_t>>>{
                {"+8000000000000001", {highId.GetValueUnchecked()}},
                {"+FFFFF60000000001", {reservedId.GetValueUnchecked()}},
                {"+7FFFFF0000000001+10000000000+7FFFF60000000000", {lowId.GetValueUnchecked(), highId.GetValueUnchecked(), reservedId.GetValueUnchecked()}}})
            {
            BeJsDocument args;
            args.Parse(Utf8PrintfString(R"json({"ids":{"type":3,"value":"%s"}})json", entry.first).c_str());
            ConcurrentQueryMgr::WithInstance(m_ecdb, [&](auto& mgr) {
                ECSqlReader reader(mgr, "SELECT id FROM IdSet(:ids)", ECSqlParams(args));
                std::set<uint64_t> ids;
                try {
                    while (reader.Next())
                        ids.insert(BeInt64Id::FromString(reader.GetRow()[0].asString().c_str()).GetValueUnchecked());
                } catch (std::runtime_error const& e) {
                    ADD_FAILURE() << entry.first << ": " << e.what();
                }
                EXPECT_EQ(entry.second, ids) << entry.first;
            });
            }
        }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(ECDbIdSetVirtualTableTestFixture, SelectAndIdSetNamedParameters) {
    ASSERT_EQ(BentleyStatus::SUCCESS, SetupECDb("idset_select_named_params.ecdb", SchemaItem(R"xml(<?xml version='1.0' encoding='utf-8'?>
    <ECSchema schemaName='TestSchema' alias='ts' version='01.00.00' xmlns='http://www.bentley.com/schemas/Bentley.ECXML.3.2'>
        <ECEntityClass typeName='Element'>
            <ECProperty propertyName="d" typeName="double" />
        </ECEntityClass>
    </ECSchema>)xml")));

    ECInstanceKey key1, key2;
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(key1, "INSERT INTO ts.Element(d) VALUES(2.1)"));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(key2, "INSERT INTO ts.Element(d) VALUES(5.5)"));
    m_ecdb.SaveChanges();

    Utf8CP ecsql = "SELECT e.d * :factor AS Scaled FROM IdSet(:ids) v JOIN ts.Element e ON e.ECInstanceId = v.id";
    BeIdSet idSet;
    idSet.insert(key1.GetInstanceId());

    ConcurrentQueryMgr::WithInstance(m_ecdb, [&](auto& mgr) {
        {
        ECSqlReader reader(mgr, ecsql, ECSqlParams().BindDouble("factor", 10.0).BindIdSet("ids", idSet));
        ASSERT_TRUE(reader.Next());
        EXPECT_DOUBLE_EQ(21.0, reader.GetRow()[0].asDouble());
        EXPECT_FALSE(reader.Next());
        }

        {
        ECSqlReader reader(mgr, ecsql, ECSqlParams().BindDouble(1, 10.0).BindIdSet(2, idSet));
        ASSERT_TRUE(reader.Next());
        EXPECT_DOUBLE_EQ(21.0, reader.GetRow()[0].asDouble());
        EXPECT_FALSE(reader.Next());
        }
    });
}

END_ECDBUNITTESTS_NAMESPACE
