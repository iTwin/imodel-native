/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include "ECDbPublishedTests.h"

USING_NAMESPACE_BENTLEY_EC

BEGIN_ECDBUNITTESTS_NAMESPACE

//---------------------------------------------------------------------------------------
// @bsiclass
//+---------------+---------------+---------------+---------------+---------------+------
struct ECDbVirtualTableTests : ECDbTestFixture {};

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(ECDbVirtualTableTests, BuiltInVirtualSchemasRemainIndependentAcrossReopen) {
    ASSERT_EQ(BE_SQLITE_OK, SetupECDb("builtin_virtual_schemas.ecdb"));
    ECDb otherDb;
    ASSERT_EQ(BE_SQLITE_OK, CreateECDb(otherDb, "builtin_virtual_schemas_other.ecdb"));

    auto checkBuiltInTables = [](ECDbCR db) {
        for (Utf8CP tableName : {"json_each", "json_tree"}) {
            ECSqlStatement stmt;
            Utf8PrintfString sql("SELECT s.[key], s.[value] FROM json1.%s('{\"answer\":\"value\"}') s WHERE s.[key]='answer'", tableName);
            ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(db, sql.c_str())) << sql;
            ECClassCR rootClass = stmt.GetColumnInfo(0).GetRootClass().GetClass();
            EXPECT_TRUE(rootClass.GetId().IsValid());
            EXPECT_TRUE(rootClass.GetSchema().GetId().IsValid());
            EXPECT_TRUE(rootClass.IsDefinedLocal("ECDbVirtual", "VirtualType"));
            EXPECT_TRUE(rootClass.GetSchema().IsDefined("ECDbVirtual", "VirtualSchema"));
            ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
            EXPECT_STREQ("answer", stmt.GetValueText(0));
            EXPECT_STREQ("value", stmt.GetValueText(1));
            ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
        }
    };

    checkBuiltInTables(m_ecdb);
    checkBuiltInTables(otherDb);
    {
        ECSqlStatement firstStmt;
        ECSqlStatement secondStmt;
        Utf8CP sql = "SELECT key FROM json1.json_each('{\"answer\":\"value\"}')";
        ASSERT_EQ(ECSqlStatus::Success, firstStmt.Prepare(m_ecdb, sql));
        ASSERT_EQ(ECSqlStatus::Success, secondStmt.Prepare(otherDb, sql));
        EXPECT_NE(&firstStmt.GetColumnInfo(0).GetRootClass().GetClass().GetSchema(),
                  &secondStmt.GetColumnInfo(0).GetRootClass().GetClass().GetSchema());
    }

    ASSERT_EQ(BE_SQLITE_OK, ReopenECDb());
    checkBuiltInTables(m_ecdb);
    checkBuiltInTables(otherDb);
}

//=======================================================================================
//! Virtual Table to tokenize string
// @bsiclass
//=======================================================================================
struct TokenizeModule : ECDbModule {
    struct TokenizeTable : ECDbVirtualTable {
        struct TokenizeCursor : ECDbCursor {
            enum class Columns{
                Token = 0,
                Text = 1,
                Delimiter =2,
            };
            private:
                int64_t m_iRowid = 0;
                Utf8String m_text;
                Utf8String m_delimiter;
                bvector<Utf8String> m_tokens;

            public:
                TokenizeCursor(TokenizeTable& vt): ECDbCursor(vt){}
                bool Eof() final { return m_iRowid < 1 || m_iRowid > (int64_t)m_tokens.size() ; }
                DbResult Next() final {
                    ++m_iRowid;
                    return BE_SQLITE_OK;
                }
                DbResult GetColumn(int i, Context& ctx) final {
                    Utf8CP x = 0;
                    switch( (Columns)i ){
                        case Columns::Text: x = m_text.c_str(); break;
                        case Columns::Delimiter: x = m_delimiter.c_str(); break;
                        default: x = m_tokens[m_iRowid - 1].c_str(); break;
                    }
                    ctx.SetResultText(x, (int)strlen(x), Context::CopyData::Yes);
                    return BE_SQLITE_OK;
                }
                DbResult GetRowId(int64_t& rowId) final {
                    rowId = m_iRowid;
                    return BE_SQLITE_OK;
                }
                DbResult Filter(int idxNum, const char *idxStr, int argc, DbValue* argv) final {
                    int i = 0;
                    if( idxNum & 1 ){
                        m_text = argv[i++].GetValueText();
                    }else{
                        m_text = "";
                    }
                    if( idxNum & 2 ){
                        m_delimiter = argv[i++].GetValueText();
                    }else{
                        m_delimiter = ";";
                    }
                    m_tokens.clear();
                    BeStringUtilities::Split(m_text.c_str(), m_delimiter.c_str(), m_tokens);
                    if (idxNum & 8)
                        std:: sort(m_tokens.begin(), m_tokens.end(), std::greater <>());
                    else if (idxNum & 16)
                        std:: sort(m_tokens.begin(), m_tokens.end(), std::less <>());

                    m_iRowid = 1;
                    return BE_SQLITE_OK;
                }
        };
        public:
            TokenizeTable(TokenizeModule& module): ECDbVirtualTable(module) {}
            DbResult Open(DbCursor*& cur) override {
                cur = new TokenizeCursor(*this);
                return BE_SQLITE_OK;
            }
             DbResult BestIndex(IndexInfo& indexInfo) final {
                 int i, j;              /* Loop over constraints */
                int idxNum = 0;        /* The query plan bitmask */
                int unusableMask = 0;  /* Mask of unusable constraints */
                int nArg = 0;          /* Number of arguments that seriesFilter() expects */
                int aIdx[2];           /* Constraints on start, stop, and step */
                const int SQLITE_SERIES_CONSTRAINT_VERIFY = 0;
                aIdx[0] = aIdx[1] = -1;
                int nConstraint = indexInfo.GetConstraintCount();

                for(i=0; i<nConstraint; i++){
                    auto pConstraint = indexInfo.GetConstraint(i);
                    int iCol;    /* 0 for start, 1 for stop, 2 for step */
                    int iMask;   /* bitmask for those column */
                    if( pConstraint->GetColumn()< (int)TokenizeCursor::Columns::Text) continue;
                    iCol = pConstraint->GetColumn() - (int)TokenizeCursor::Columns::Text;
                    iMask = 1 << iCol;
                    if (!pConstraint->IsUsable()){
                        unusableMask |=  iMask;
                        continue;
                    } else if (pConstraint->GetOp() == IndexInfo::Operator::EQ ){
                        idxNum |= iMask;
                        aIdx[iCol] = i;
                    }
                }
                for( i = 0; i < 2; i++) {
                    if( (j = aIdx[i]) >= 0 ) {
                        indexInfo.GetConstraintUsage(j)->SetArgvIndex(++nArg);
                        indexInfo.GetConstraintUsage(j)->SetOmit(!SQLITE_SERIES_CONSTRAINT_VERIFY);
                    }
                }

                if ((unusableMask & ~idxNum)!=0 ){
                    return BE_SQLITE_CONSTRAINT;
                }

                indexInfo.SetEstimatedCost(2.0);
                indexInfo.SetEstimatedRows(1000);
                if( indexInfo.GetIndexOrderByCount() >= 1 && indexInfo.GetOrderBy(0)->GetColumn() == 0 ) {
                    if( indexInfo.GetOrderBy(0) ->GetDesc()){
                        idxNum |= 8;
                    } else {
                        idxNum |= 16;
                    }
                    indexInfo.SetOrderByConsumed(true);
                }
                indexInfo.SetIdxNum(idxNum);
                return BE_SQLITE_OK;
             }
    };
    public:
        TokenizeModule(ECDbR db, Utf8CP schemaName = "test", Utf8CP name = "tokenize_text"): ECDbModule(
            db,
            name,
            "CREATE TABLE x(token,buffer hidden,delimiter hidden)",
            Utf8PrintfString(R"xml(<?xml version="1.0" encoding="utf-8" ?>
            <ECSchema
                    schemaName="%s"
                    alias="test"
                    version="1.0.0"
                    xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
                <ECSchemaReference name="ECDbVirtual" version="01.00.00" alias="ecdbvir" />
                <ECCustomAttributes>
                    <VirtualSchema xmlns="ECDbVirtual.01.00.00"/>
                </ECCustomAttributes>
                <ECEntityClass typeName="%s" modifier="Abstract">
                    <ECCustomAttributes>
                        <VirtualType xmlns="ECDbVirtual.01.00.00"/>
                    </ECCustomAttributes>
                    <ECProperty propertyName="token"  typeName="string"/>
                </ECEntityClass>
            </ECSchema>)xml", schemaName, name).c_str()) {}
        DbResult Connect(DbVirtualTable*& out, Config& conf, int argc, const char* const* argv) final {
            out = new TokenizeTable(*this);
            conf.SetTag(Config::Tags::Innocuous);
            return BE_SQLITE_OK;
        }
};

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(ECDbVirtualTableTests, TokenizeModuleTest) {
    ASSERT_EQ(BE_SQLITE_OK, SetupECDb("vtab.ecdb"));
    (new TokenizeModule(m_ecdb))->Register();
    if ("unsorted") {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT token FROM test.tokenize_text('The quick brown fox jumps over the lazy dog', ' ')"));
        auto expected = std::vector<std::string>{"The", "quick", "brown", "fox", "jumps", "over", "the", "lazy", "dog"};
        int i = 0;
        while(stmt.Step() == BE_SQLITE_ROW) {
            ASSERT_STREQ(expected[i++].c_str(), stmt.GetValueText(0));
        }
        ASSERT_EQ(i, 9);
    }
    if ("sorted ascending") {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT token FROM test.tokenize_text('the quick brown fox jumps over the lazy dog', ' ') ORDER BY token"));
        auto expected = std::vector<std::string>{"brown", "dog", "fox", "jumps", "lazy", "over", "quick", "the", "the"};
        int i = 0;
        while(stmt.Step() == BE_SQLITE_ROW) {
            ASSERT_STREQ(expected[i++].c_str(), stmt.GetValueText(0));
        }
        ASSERT_EQ(i, 9);
    }
    if ("sorted descending") {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT token FROM test.tokenize_text('the quick brown fox jumps over the lazy dog', ' ') ORDER BY token DESC"));
        auto expected = std::vector<std::string>{"the", "the", "quick", "over", "lazy", "jumps", "fox", "dog", "brown"};
        int i = 0;
        while(stmt.Step() == BE_SQLITE_ROW) {
            ASSERT_STREQ(expected[i++].c_str(), stmt.GetValueText(0));
        }
        ASSERT_EQ(i, 9);
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(ECDbVirtualTableTests, BuiltInModuleSchemasMergeWithExternalModulesAcrossReopen) {
    ASSERT_EQ(BE_SQLITE_OK, SetupECDb("builtin_module_schemas.ecdb"));

    auto checkModules = [](ECDbCR db) {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(db, "SELECT id FROM ECVLib.IdSet('[3,1,2,2]')"));
        ECClassCR idSetClass = stmt.GetColumnInfo(0).GetRootClass().GetClass();
        ECSchemaCR schema = idSetClass.GetSchema();
        ECClassCP relationsClass = schema.GetClassCP("Relations");
        ASSERT_NE(nullptr, relationsClass);
        EXPECT_TRUE(schema.GetId().IsValid());
        EXPECT_TRUE(idSetClass.GetId().IsValid());
        EXPECT_TRUE(relationsClass->GetId().IsValid());
        EXPECT_NE(idSetClass.GetId(), relationsClass->GetId());
        EXPECT_TRUE(schema.IsDefined("ECDbVirtual", "VirtualSchema"));
        EXPECT_TRUE(idSetClass.IsDefinedLocal("ECDbVirtual", "VirtualType"));
        EXPECT_TRUE(relationsClass->IsDefinedLocal("ECDbVirtual", "VirtualType"));
        for (int64_t expected : {1, 2, 3}) {
            ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
            EXPECT_EQ(expected, stmt.GetValueInt64(0));
        }
        ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
    };

    auto registerExternalModule = [](ECDbR db) {
        ASSERT_EQ(BE_SQLITE_OK, (new TokenizeModule(db, "ECVLib", "tokenize_extra"))->Register());
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(db, "SELECT token FROM ECVLib.tokenize_extra('one two', ' ')"));
        ECSchemaCR schema = stmt.GetColumnInfo(0).GetRootClass().GetClass().GetSchema();
        EXPECT_NE(nullptr, schema.GetClassCP("IdSet"));
        EXPECT_NE(nullptr, schema.GetClassCP("Relations"));
        ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
        EXPECT_STREQ("one", stmt.GetValueText(0));
        ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
        EXPECT_STREQ("two", stmt.GetValueText(0));
        ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
    };

    checkModules(m_ecdb);
    registerExternalModule(m_ecdb);
    checkModules(m_ecdb);
    ASSERT_EQ(BE_SQLITE_OK, ReopenECDb());
    checkModules(m_ecdb);
    registerExternalModule(m_ecdb);
    checkModules(m_ecdb);
}

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(ECDbVirtualTableTests, VirtualSchemaMergeIgnoresNameCase) {
    ASSERT_EQ(BE_SQLITE_OK, SetupECDb("vtab_schema_case.ecdb"));
    ASSERT_EQ(BE_SQLITE_OK, (new TokenizeModule(m_ecdb, "test"))->Register());

    ECSchemaCP originalSchema = nullptr;
    {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT token FROM test.tokenize_text('one two', ' ')"));
        originalSchema = &stmt.GetColumnInfo(0).GetRootClass().GetClass().GetSchema();
    }

    ASSERT_EQ(BE_SQLITE_OK, (new TokenizeModule(m_ecdb, "TEST", "tokenize_other"))->Register());
    for (Utf8CP schemaName : {"test", "TEST", "TeSt"}) {
        for (Utf8CP className : {"tokenize_text", "tokenize_other"}) {
            ECSqlStatement stmt;
            Utf8PrintfString sql("SELECT token FROM %s.%s('one two', ' ')", schemaName, className);
            ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, sql.c_str())) << sql;
            EXPECT_EQ(originalSchema, &stmt.GetColumnInfo(0).GetRootClass().GetClass().GetSchema());
            ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
            EXPECT_STREQ("one", stmt.GetValueText(0));
            ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
            EXPECT_STREQ("two", stmt.GetValueText(0));
            ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
        }
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(ECDbVirtualTableTests, VirtualSchemaMergeRejectsDuplicateClassAcrossNameCase) {
    ASSERT_EQ(BE_SQLITE_OK, SetupECDb("vtab_schema_case_duplicate.ecdb"));
    ASSERT_EQ(BE_SQLITE_OK, (new TokenizeModule(m_ecdb, "test"))->Register());

    auto duplicate = std::make_unique<TokenizeModule>(m_ecdb, "TEST");
    DbResult result = duplicate->Register();
    if (result == BE_SQLITE_OK)
        duplicate.release();
    ASSERT_EQ(BE_SQLITE_ERROR, result);

    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT token FROM test.tokenize_text('original', ' ')"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_STREQ("original", stmt.GetValueText(0));
    ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
}

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(ECDbVirtualTableTests, TokenizeModuleTestWithMultipleVTabs) {
    ASSERT_EQ(BE_SQLITE_OK, SetupECDb("vtab.ecdb"));
    (new TokenizeModule(m_ecdb))->Register();
    if ("multiple vtabs should work") {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT a.token, b.token FROM test.tokenize_text('The quick brown fox jumps over the lazy dog', ' ') a, test.tokenize_text('The quick brown fox jumps over the lazy dog', ' ') b"));
        auto expected = std::vector<std::string>{"The", "quick", "brown", "fox", "jumps", "over", "the", "lazy", "dog"};
        int i = -1;
        int j = 0;
        int rowCnt = 0;
        while(stmt.Step() == BE_SQLITE_ROW) {
            if(j % 9 == 0) 
            {
                i++; j=0;
            } 
            std::string expectedFirstValue = expected[i];
            std::string expectedSecondValue = expected[j++];
            ASSERT_STREQ(expectedFirstValue.c_str(), stmt.GetValueText(0));
            ASSERT_STREQ(expectedSecondValue.c_str(), stmt.GetValueText(1));
            rowCnt++;
        }
        ASSERT_EQ(rowCnt, 81);

    }
    if ("multiple vtabs with column alias should work") {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT a.token x, b.token y FROM test.tokenize_text('The quick brown fox jumps over the lazy dog', ' ') a, test.tokenize_text('The quick brown fox jumps over the lazy dog', ' ') b"));
        auto expected = std::vector<std::string>{"The", "quick", "brown", "fox", "jumps", "over", "the", "lazy", "dog"};
        int i = -1;
        int j = 0;
        int rowCnt = 0;
        while(stmt.Step() == BE_SQLITE_ROW) {
            if(j % 9 == 0) 
            {
                i++; j=0;
            } 
            std::string expectedFirstValue = expected[i];
            std::string expectedSecondValue = expected[j++];
            ASSERT_STREQ(expectedFirstValue.c_str(), stmt.GetValueText(0));
            ASSERT_STREQ(expectedSecondValue.c_str(), stmt.GetValueText(1));
            rowCnt++;
        }
        ASSERT_EQ(rowCnt, 81);

        ASSERT_EQ(stmt.GetColumnCount(), 2);
        ASSERT_STREQ("x", stmt.GetColumnInfo(0).GetProperty()->GetName().c_str());
        ASSERT_STREQ("y", stmt.GetColumnInfo(1).GetProperty()->GetName().c_str());
    }
    if ("multiple json_each vtabs should work") {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT * FROM json_each('[1,2,3,4,5]') a, json_each('[1,2,3,4,5]') b"));
        auto expected = std::vector<std::string>{"1", "2", "3", "4", "5"};
        int i = -1;
        int j = 0;
        int rowCnt = 0;
        while(stmt.Step() == BE_SQLITE_ROW) {
            if(j % 5 == 0) 
            {
                i++; j=0;
            } 
            std::string expectedFirstValue = expected[i];
            std::string expectedSecondValue = expected[j++];
            ASSERT_STREQ(expectedFirstValue.c_str(), stmt.GetValueText(1)); // value column
            ASSERT_STREQ(expectedSecondValue.c_str(), stmt.GetValueText(8)); // value column
            rowCnt++;
        }
        ASSERT_EQ(rowCnt, 25);
        
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(ECDbVirtualTableTests, ParametersInSelectAndFromTvf) {
    ASSERT_EQ(BE_SQLITE_OK, SetupECDb("vtab_params.ecdb"));
    ASSERT_EQ(BE_SQLITE_OK, (new TokenizeModule(m_ecdb))->Register());

    // Named parameters appearing in both SELECT and FROM TVF arguments must bind to their own slots.
    {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT :prefix || t.token FROM test.tokenize_text(:buf, :delim) t"));
        ASSERT_EQ(ECSqlStatus::Success, stmt.BindText(stmt.GetParameterIndex("prefix"), "p:", IECSqlBinder::MakeCopy::No));
        ASSERT_EQ(ECSqlStatus::Success, stmt.BindText(stmt.GetParameterIndex("buf"), "alpha,beta", IECSqlBinder::MakeCopy::No));
        ASSERT_EQ(ECSqlStatus::Success, stmt.BindText(stmt.GetParameterIndex("delim"), ",", IECSqlBinder::MakeCopy::No));
        ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
        EXPECT_STREQ("p:alpha", stmt.GetValueText(0));
        ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
        EXPECT_STREQ("p:beta", stmt.GetValueText(0));
        ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
    }

    // Positional '?' parameters must follow SQL textual order (SELECT first, then FROM TVF arguments).
    {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT ? || t.token FROM test.tokenize_text(?, ?) t"));
        ASSERT_EQ(ECSqlStatus::Success, stmt.BindText(1, "q:", IECSqlBinder::MakeCopy::No));
        ASSERT_EQ(ECSqlStatus::Success, stmt.BindText(2, "one|two", IECSqlBinder::MakeCopy::No));
        ASSERT_EQ(ECSqlStatus::Success, stmt.BindText(3, "|", IECSqlBinder::MakeCopy::No));
        ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
        EXPECT_STREQ("q:one", stmt.GetValueText(0));
        ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
        EXPECT_STREQ("q:two", stmt.GetValueText(0));
        ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
    }

    // Repeated named parameter shared between SELECT and FROM TVF must reuse the same binder.
    {
        ECSqlStatement stmt;
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT t.token || :delim FROM test.tokenize_text(:buf, :delim) t"));
        ASSERT_EQ(ECSqlStatus::Success, stmt.BindText(stmt.GetParameterIndex("buf"), "x;y", IECSqlBinder::MakeCopy::No));
        ASSERT_EQ(ECSqlStatus::Success, stmt.BindText(stmt.GetParameterIndex("delim"), ";", IECSqlBinder::MakeCopy::No));
        ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
        EXPECT_STREQ("x;", stmt.GetValueText(0));
        ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
        EXPECT_STREQ("y;", stmt.GetValueText(0));
        ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
    }
}

END_ECDBUNITTESTS_NAMESPACE
