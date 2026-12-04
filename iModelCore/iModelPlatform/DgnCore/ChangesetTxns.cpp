/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include <DgnPlatformInternal.h>
#include <Bentley/SHA1.h>
#include <DgnPlatform/DgnChangeSummary.h>
#include <ECDb/ChangeIterator.h>
#include <folly/ProducerConsumerQueue.h>
#include <thread>

USING_NAMESPACE_BENTLEY_SQLITE

#define CURRENT_CS_END_TXN_ID "CurrentChangeSetEndTxnId"
#define PARENT_CS_ID "ParentChangeSetId"
#define PARENT_CHANGESET "parentChangeset"

BEGIN_BENTLEY_DGNPLATFORM_NAMESPACE

#define THROW_JS_TYPE_EXCEPTION(str) BeNapi::ThrowJsTypeException(info.Env(), str);
#define THROW_JS_DGN_DB_EXCEPTION(env, str, status) BeNapi::ThrowJsException(env, str, (int)status, DgnDbStatusHelper::GetITwinError(status));

#define ARGUMENT_IS_PRESENT(i) (info.Length() > (i))
#define ARGUMENT_IS_NUMBER(i) (ARGUMENT_IS_PRESENT(i) && info[i].IsNumber())
#define ARGUMENT_IS_NOT_NUMBER(i) !ARGUMENT_IS_NUMBER(i)
#define REQUIRE_ARGUMENT_INTEGER(i, var)\
    if (ARGUMENT_IS_NOT_NUMBER(i)) {\
        THROW_JS_TYPE_EXCEPTION("Argument " #i " must be a number")\
    }\
    int32_t var = info[i].As<Napi::Number>().Int32Value();

/*---------------------------------------------------------------------------------**//**
* Under schema sync both briefcases get their ec_ rows from the same authority, so a row being
* re-inserted under an id we already hold should be the row we already hold. Differing values mean
* the authority handed the same id to two different rows, which it is designed never to do.
* Returns false when the comparison cannot be made, so an unknown never reads as a divergence.
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
static bool ConflictingRowDiffers(DgnDbR db, Changes::Change const& change) {
    const auto tableName = change.GetTableName();
    const auto columnCount = change.GetColumnCount();

    bvector<Utf8String> columns;
    if (!db.GetColumns(columns, tableName.c_str()) || (int) columns.size() != columnCount)
        return false;

    Utf8String sql("SELECT 1 FROM [");
    sql.append(tableName).append("] WHERE ");
    for (int i = 0; i < columnCount; ++i) {
        if (i > 0)
            sql.append(" AND ");

        sql.append("[").append(columns[i]).append("] IS ?"); // IS rather than = so that nulls compare
    }

    auto stmt = db.GetCachedStatement(sql.c_str());
    if (!stmt.IsValid())
        return false;

    for (int i = 0; i < columnCount; ++i) {
        const auto val = change.GetValue(i, Changes::Change::Stage::New);
        if (!val.IsValid() || BE_SQLITE_OK != stmt->BindDbValue(i + 1, val))
            return false;
    }
    return BE_SQLITE_ROW != stmt->Step();
}

//=======================================================================================
// Under schema sync, SynchronousChannel.Reservations gives every briefcase the same id for an element
// with a given federationGuid, under the briefcase id BeBriefcaseId::SchemaSyncElementReserved. Two
// briefcases can then each insert that element, together with the same aspects and link-table
// relationships (iTwin/itwinjs-core#9892). When a local txn is replayed onto pulled changes:
//  - the element's own rows collide on their reserved primary key. LocalChangeSet::_OnConflict skips them,
//    once IsSameElement confirms that the row in bis_Element is the same element.
//  - its aspects and relationships get ids from each briefcase's own range and never collide. This
//    filter picks out the ones that refer to a reserved id and have the values of a row another
//    briefcase inserted, in every column but their own id. A briefcase's own rows are never matched,
//    so its deliberate repeats stay.
//
// BIS maps every aspect to one of two tables, and requires link-table relationships between elements
// to derive from ElementRefersToElements or ElementDrivesElement. So these four tables hold them all.
// One instance serves all txns of a rebase, so each table is looked up once.
// @bsiclass
//=======================================================================================
struct ReservedElementRebaseFilter {
private:
    struct TableSpec {
        Utf8CP m_name;
        Utf8CP m_keys[2]; // the columns that refer to elements
    };

    static constexpr int IdColumn = 0;

    struct Table {
        int m_columnCount = -1;
        bvector<int> m_keyColumns;   // empty: inserts into this table are always applied
        bvector<int> m_boundColumns; // in the order m_sql binds them
        Utf8String m_sql;
    };

    DgnDbR m_db;
    std::map<Utf8String, Table> m_tables;
    bool m_elementIdentityLoaded = false;
    bvector<int> m_elementIdentityColumns; // Id first, in the order m_elementIdentitySql binds them; empty: never the same element
    Utf8String m_elementIdentitySql;

    void LoadTable(Table&, Utf8StringCR tableName);
    void LoadElementIdentity();

public:
    explicit ReservedElementRebaseFilter(DgnDbR db) : m_db(db) {}

    //! Whether this insert is an aspect or link-table relationship another briefcase already inserted.
    bool DuplicatesAnotherBriefcase(Changes::Change const&);

    //! Whether this insert, which conflicts on its reserved primary key, is for the element already held
    //! under that id. For bis_Element, the columns that identify an element must match. The other rows of
    //! an element (its joined tables, the model it models) go with it and are not compared.
    bool IsSameElement(Changes::Change const&);
};

static uint64_t BriefcaseOf(uint64_t id) { return id / BeBriefcaseBasedId::MaxLocal(); }

static bool IsReservedId(DbValue const& value) {
    return value.IsValid() && DbValueType::IntegerVal == value.GetValueType() && BriefcaseOf(value.GetValueUInt64()) == BeBriefcaseId::SchemaSyncElementReserved();
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
std::shared_ptr<ReservedElementRebaseFilter> CreateReservedElementRebaseFilter(DgnDbR db) {
    return std::make_shared<ReservedElementRebaseFilter>(db);
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void ReservedElementRebaseFilter::LoadTable(Table& table, Utf8StringCR tableName) {
    static TableSpec const s_tables[] = {
        {BIS_TABLE(BIS_CLASS_ElementMultiAspect), {"ElementId", nullptr}},
        {BIS_TABLE(BIS_CLASS_ElementUniqueAspect), {"ElementId", nullptr}},
        {BIS_TABLE(BIS_REL_ElementRefersToElements), {"SourceId", "TargetId"}},
        {BIS_TABLE(BIS_REL_ElementDrivesElement), {"SourceId", "TargetId"}},
    };

    auto spec = std::find_if(std::begin(s_tables), std::end(s_tables), [&tableName](TableSpec const& candidate) { return tableName.EqualsIAscii(candidate.m_name); });
    bvector<Utf8String> columns;
    if (std::end(s_tables) == spec || !m_db.GetColumns(columns, tableName.c_str()) || columns.size() <= IdColumn || !columns[IdColumn].EqualsIAscii("Id"))
        return;

    table.m_columnCount = (int) columns.size();

    // Known limitation, left for a follow-up: values in the table's overflow table are not compared, so an
    // instance with an overflow row is not told apart from one without. Collapsing it orphans its overflow
    // row, and the rebase fails with a foreign key error.
    // The key columns are matched with =, so an index on them finds the rows: the one on ElementId for an
    // aspect, the unique one on (SourceId,TargetId,...) for a relationship. The unary + keeps SQLite from
    // using an index on the other columns. Without ANALYZE statistics it tends to pick the ECClassId index
    // instead, which makes a large rebase quadratic. IS takes NULL as equal to NULL.
    Utf8String where;
    for (Utf8CP keyName : spec->m_keys) {
        auto keyColumn = std::find_if(columns.begin(), columns.end(), [keyName](Utf8StringCR column) { return nullptr != keyName && column.EqualsIAscii(keyName); });
        if (columns.end() == keyColumn)
            continue;

        table.m_keyColumns.push_back((int) (keyColumn - columns.begin()));
        table.m_boundColumns.push_back(table.m_keyColumns.back());
        where.append(where.empty() ? "" : " AND ").append("a.[").append(*keyColumn).append("]=?");
    }

    if (table.m_keyColumns.empty())
        return;

    for (int i = 0; i < (int) columns.size(); ++i) {
        if (i == IdColumn || table.m_keyColumns.end() != std::find(table.m_keyColumns.begin(), table.m_keyColumns.end(), i))
            continue;

        where.append(" AND +a.[").append(columns[i]).append("] IS ? COLLATE BINARY");
        table.m_boundColumns.push_back(i);
    }

    table.m_sql.Sprintf("SELECT a.[Id] FROM [%s] a WHERE %s", tableName.c_str(), where.c_str());
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
bool ReservedElementRebaseFilter::DuplicatesAnotherBriefcase(Changes::Change const& change) {
    auto inserted = m_tables.insert(std::make_pair(change.GetTableName(), Table()));
    Table& table = inserted.first->second;
    if (inserted.second)
        LoadTable(table, change.GetTableName());

    // A txn recorded before a schema change added columns to the table has fewer columns than the table.
    if (table.m_keyColumns.empty() || change.GetColumnCount() != table.m_columnCount)
        return false;

    if (std::none_of(table.m_keyColumns.begin(), table.m_keyColumns.end(), [&change](int column) { return IsReservedId(change.GetNewValue(column)); }))
        return false;

    const auto id = change.GetNewValue(IdColumn);
    if (!id.IsValid() || DbValueType::IntegerVal != id.GetValueType())
        return false;

    auto stmt = m_db.GetCachedStatement(table.m_sql.c_str());
    if (!stmt.IsValid())
        return false;

    int param = 0;
    for (int column : table.m_boundColumns) {
        const auto value = change.GetNewValue(column);
        if (!value.IsValid() || BE_SQLITE_OK != stmt->BindDbValue(++param, value))
            return false;
    }

    const auto briefcase = BriefcaseOf(id.GetValueUInt64());
    while (BE_SQLITE_ROW == stmt->Step()) {
        if (BriefcaseOf(stmt->GetValueUInt64(0)) != briefcase)
            return true;
    }
    return false;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void ReservedElementRebaseFilter::LoadElementIdentity() {
    m_elementIdentityLoaded = true;

    // A reservation hands out an id for a federationGuid. A local insert under that id is the element
    // already held only if it agrees on what identifies an element. LastMod, JsonProperties and the like
    // may well differ between two briefcases inserting the same element.
    static Utf8CP const s_identity[] = {"Id", "ECClassId", "FederationGuid", "CodeSpecId", "CodeScopeId", "CodeValue"};
    bvector<Utf8String> columns;
    if (!m_db.GetColumns(columns, BIS_TABLE(BIS_CLASS_Element)))
        return;

    bvector<int> identityColumns;
    Utf8String where;
    for (Utf8CP name : s_identity) {
        auto column = std::find_if(columns.begin(), columns.end(), [name](Utf8StringCR candidate) { return candidate.EqualsIAscii(name); });
        if (columns.end() == column)
            return;

        identityColumns.push_back((int) (column - columns.begin()));
        // IS takes NULL as equal to NULL. BINARY so that codes differing only in case are told apart.
        where.append(where.empty() ? "" : " AND ").append("[").append(*column).append(where.empty() ? "]=?" : "] IS ? COLLATE BINARY");
    }

    m_elementIdentityColumns = identityColumns;
    m_elementIdentitySql.Sprintf("SELECT 1 FROM [%s] WHERE %s", BIS_TABLE(BIS_CLASS_Element), where.c_str());
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
bool ReservedElementRebaseFilter::IsSameElement(Changes::Change const& change) {
    if (!change.GetTableName().EqualsIAscii(BIS_TABLE(BIS_CLASS_Element)))
        return true;

    if (!m_elementIdentityLoaded)
        LoadElementIdentity();

    if (m_elementIdentityColumns.empty())
        return false;

    auto stmt = m_db.GetCachedStatement(m_elementIdentitySql.c_str());
    if (!stmt.IsValid())
        return false;

    int param = 0;
    for (int column : m_elementIdentityColumns) {
        if (column >= change.GetColumnCount())
            return false;

        const auto value = change.GetNewValue(column);
        if (!value.IsValid() || BE_SQLITE_OK != stmt->BindDbValue(++param, value))
            return false;
    }
    return BE_SQLITE_ROW == stmt->Step();
}

//---------------------------------------------------------------------------------------
// Runs for every row of every replayed txn, so anything but an insert under schema sync is let through at once.
// @bsimethod
//---------------------------------------------------------------------------------------
ChangeStream::FilterChangeAction LocalChangeSet::_FilterChange(Changes::Change const& change) {
    if (nullptr == m_reservedElementFilter || !change.IsInsert() || !m_reservedElementFilter->DuplicatesAnotherBriefcase(change))
        return FilterChangeAction::Accept;

    ++m_skippedRows[change.GetTableName()];
    return FilterChangeAction::Skip;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void LocalChangeSet::LogSkippedRows() const {
    if (m_skippedRows.empty())
        return;

    uint64_t total = 0;
    Utf8String tables;
    for (auto const& skipped : m_skippedRows) {
        total += skipped.second;
        tables.append(tables.empty() ? "" : ", ").append(Utf8PrintfString("%s: %" PRIu64, skipped.first.c_str(), skipped.second));
    }

    LOG.infov("Schema sync: rebasing local txn %s skipped %" PRIu64 " inserted rows the pulled changes already hold under reserved element ids (%s)",
        BeInt64Id(m_id.GetValue()).ToHexStr().c_str(), total, tables.c_str());
}

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
void LocalChangeSet::DetermineSchemaSyncPrecedence() {
    m_ecChangesSupersedeBriefcase = false;

    auto const& schemaSync = m_dgndb.Schemas().GetSchemaSync();
    if (!schemaSync.IsEnabled())
        return;

    SchemaSync::DataVer txnDataVer = 0;
    for (auto& change : GetChanges()) {
        if (SchemaSync::IsLocalDbInfoChange(change) && SchemaSync::TryGetDataVersion(txnDataVer, change))
            break;
    }

    // The incoming changesets are already applied by the time a local txn is replayed, so what the
    // briefcase holds now is the version they brought.
    m_ecChangesSupersedeBriefcase = txnDataVer != 0 && txnDataVer > schemaSync.GetInfo().GetDataVersion();
}

/*---------------------------------------------------------------------------------**//**
* The rows an insert conflict could not write in place. FKNOACTION covers a whole apply rather than
* one change, so they go in as an apply of their own: it holds nothing but these rows, so the delete
* inside Replace has no children to cascade to and the row is back before the deferred check runs.
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
DbResult LocalChangeSet::ApplySupersedingRows() {
    if (!m_hasSupersedingRows)
        return BE_SQLITE_OK;

    ChangeSet rows;
    auto rc = rows.FromChangeGroup(m_supersedingRows);
    if (rc != BE_SQLITE_OK)
        return rc;

    auto args = ApplyChangesArgs::Default()
        .SetFkNoAction(true)
        .SetConflictHandler([](ChangeStream::ConflictCause, Changes::Change) { return ChangeStream::ConflictResolution::Replace; });
    return rows.ApplyChanges(m_dgndb, args);
}

//---------------------------------------------------------------------------------------
// Returns an invalid value if the column index or stage is out of range.
// @bsimethod
//---------------------------------------------------------------------------------------
static DbValue GetConflictValue(Napi::CallbackInfo const& info, Changes::Change const& change) {
    REQUIRE_ARGUMENT_INTEGER(0, columnIdx);
    REQUIRE_ARGUMENT_INTEGER(1, stage);
    if (columnIdx < 0 || columnIdx >= change.GetColumnCount() || (stage != 0 && stage != 1))
        return DbValue(nullptr);

    return change.GetValue(columnIdx, (Changes::Change::Stage) stage);
}

//=======================================================================================
// Creates the argument objects passed to a JavaScript changeset conflict handler.
// The functions are created once per apply and shared by the argument objects of all its conflicts.
// Each conflict gets its own argument object, whose functions only work while the handler for that conflict runs.
// @bsiclass
//=======================================================================================
struct JsChangesetConflictArgs {
private:
    // The conflict being handled. Only set while its JavaScript handler runs.
    struct Conflict {
        DgnDb* m_db = nullptr;
        Changes::Change const* m_change = nullptr;
        Utf8String* m_lastErrorMessage = nullptr;
        napi_value m_jsArgs = nullptr;

        // The functions are shared by the argument objects of all conflicts, so they check that they
        // were called on the argument object of the conflict being handled.
        Changes::Change const& GetChange(Napi::CallbackInfo const& info) const {
            if (nullptr == m_change || !info.This().StrictEquals(Napi::Value(info.Env(), m_jsArgs)))
                THROW_JS_DGN_DB_EXCEPTION(info.Env(), "Changeset conflict arguments may only be used during the conflict handler call", DgnDbStatus::BadRequest);

            return *m_change;
        }
    };

    // The functions share ownership of the conflict, so calling them after this object is gone
    // throws instead of reading freed memory.
    std::shared_ptr<Conflict> m_conflict = std::make_shared<Conflict>();
    std::vector<std::pair<Utf8CP, Napi::FunctionReference>> m_functions;

public:
    explicit JsChangesetConflictArgs(Napi::Env);

    // Call `handler` for the conflict on `change`. Must be called inside a Napi::HandleScope.
    // `contextName` and `contextValue` add a property that tells the handler where the conflict comes from.
    Napi::Value CallHandler(Napi::Function handler, Napi::Object receiver, DgnDbR db, ChangeSet::ConflictCause cause, Changes::Change const& change, Utf8StringR lastErrorMessage, Utf8CP contextName, Napi::Value contextValue);
};

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
JsChangesetConflictArgs::JsChangesetConflictArgs(Napi::Env env) {
    auto conflict = m_conflict;
    auto addFunction = [&](Utf8CP name, auto callback) {
        m_functions.emplace_back(name, Napi::Persistent(Napi::Function::New(env, callback, name)));
    };

    addFunction("getForeignKeyConflicts", [conflict](Napi::CallbackInfo const& info) -> Napi::Value {
        return Napi::Number::New(info.Env(), conflict->GetChange(info).GetForeignKeyConflicts());
    });
    addFunction("getColumnNames", [conflict](Napi::CallbackInfo const& info) -> Napi::Value {
        auto const& change = conflict->GetChange(info);
        auto array = Napi::Array::New(info.Env());
        bvector<Utf8String> columns;
        if (conflict->m_db->GetColumns(columns, change.GetTableName().c_str())) {
            for (uint32_t i = 0; i < (uint32_t) columns.size(); ++i)
                array.Set(i, Napi::String::New(info.Env(), columns[i].c_str()));
        }
        return array;
    });
    addFunction("getPrimaryKeyColumns", [conflict](Napi::CallbackInfo const& info) -> Napi::Value {
        auto const& change = conflict->GetChange(info);
        auto array = Napi::Array::New(info.Env());
        uint32_t k = 0;
        for (int i = 0; i < change.GetPrimaryKeyColumnCount(); ++i) {
            if (change.IsPrimaryKeyColumn(i))
                array.Set(k++, Napi::Number::New(info.Env(), i));
        }
        return array;
    });
    addFunction("getValueType", [conflict](Napi::CallbackInfo const& info) -> Napi::Value {
        auto val = GetConflictValue(info, conflict->GetChange(info));
        if (!val.IsValid())
            return info.Env().Undefined();

        return Napi::Number::New(info.Env(), (int) val.GetValueType());
    });
    addFunction("getValueBinary", [conflict](Napi::CallbackInfo const& info) -> Napi::Value {
        auto val = GetConflictValue(info, conflict->GetChange(info));
        if (!val.IsValid())
            return info.Env().Undefined();

        if (val.IsNull())
            return info.Env().Null();

        auto nBytes = val.GetValueBytes();
        auto blob = Napi::Uint8Array::New(info.Env(), nBytes);
        memcpy(blob.Data(), val.GetValueBlob(), nBytes);
        return blob;
    });
    addFunction("getValueText", [conflict](Napi::CallbackInfo const& info) -> Napi::Value {
        auto val = GetConflictValue(info, conflict->GetChange(info));
        if (!val.IsValid())
            return info.Env().Undefined();

        if (val.IsNull())
            return info.Env().Null();

        return Napi::String::New(info.Env(), val.GetValueText());
    });
    addFunction("getValueId", [conflict](Napi::CallbackInfo const& info) -> Napi::Value {
        auto val = GetConflictValue(info, conflict->GetChange(info));
        if (!val.IsValid())
            return info.Env().Undefined();

        if (val.IsNull())
            return info.Env().Null();

        return Napi::String::New(info.Env(), val.GetValueUInt64() == 0 ? "0x0" : BeInt64Id(val.GetValueUInt64()).ToHexStr());
    });
    addFunction("isValueNull", [conflict](Napi::CallbackInfo const& info) -> Napi::Value {
        auto val = GetConflictValue(info, conflict->GetChange(info));
        if (!val.IsValid())
            return info.Env().Undefined();

        return Napi::Boolean::New(info.Env(), val.IsNull());
    });
    addFunction("getValueInteger", [conflict](Napi::CallbackInfo const& info) -> Napi::Value {
        auto val = GetConflictValue(info, conflict->GetChange(info));
        if (!val.IsValid())
            return info.Env().Undefined();

        if (val.IsNull())
            return info.Env().Null();

        return Napi::Number::New(info.Env(), static_cast<double>(val.GetValueInt64()));
    });
    addFunction("getValueDouble", [conflict](Napi::CallbackInfo const& info) -> Napi::Value {
        auto val = GetConflictValue(info, conflict->GetChange(info));
        if (!val.IsValid())
            return info.Env().Undefined();

        if (val.IsNull())
            return info.Env().Null();

        return Napi::Number::New(info.Env(), val.GetValueDouble());
    });
    addFunction("dump", [conflict](Napi::CallbackInfo const& info) -> void {
        conflict->GetChange(info).Dump(*conflict->m_db, false, 1);
    });
    addFunction("setLastError", [conflict](Napi::CallbackInfo const& info) -> void {
        conflict->GetChange(info);
        if (info.Length() != 1 || !info[0].IsString())
            THROW_JS_DGN_DB_EXCEPTION(info.Env(), "setLastError() Expect a string type arg", DgnDbStatus::BadArg);

        *conflict->m_lastErrorMessage = info[0].As<Napi::String>().Utf8Value();
    });
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
Napi::Value JsChangesetConflictArgs::CallHandler(Napi::Function handler, Napi::Object receiver, DgnDbR db, ChangeSet::ConflictCause cause, Changes::Change const& change, Utf8StringR lastErrorMessage, Utf8CP contextName, Napi::Value contextValue) {
    auto env = handler.Env();
    auto args = Napi::Object::New(env);
    for (auto const& function : m_functions)
        args.Set(function.first, function.second.Value());

    args.Set("cause", Napi::Number::New(env, (int) cause));
    args.Set("opcode", Napi::Number::New(env, (int) change.GetOpcode()));
    args.Set("indirect", Napi::Boolean::New(env, change.IsIndirect()));
    args.Set("tableName", Napi::String::New(env, change.GetTableName()));
    args.Set("columnCount", Napi::Number::New(env, change.GetColumnCount()));
    args.Set(contextName, contextValue);

    struct ConflictBinding {
        Conflict& m_conflict;
        ConflictBinding(Conflict& conflict, DgnDbR db, Changes::Change const& change, Utf8StringR lastErrorMessage, Napi::Object args) : m_conflict(conflict) {
            m_conflict.m_db = &db;
            m_conflict.m_change = &change;
            m_conflict.m_lastErrorMessage = &lastErrorMessage;
            m_conflict.m_jsArgs = args;
        }
        ~ConflictBinding() { m_conflict = Conflict(); }
    } binding(*m_conflict, db, change, lastErrorMessage, args);

    return handler.Call(receiver, {args});
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
static bool HasReservedPrimaryKey(Changes::Change const& change) {
    bool any = false;
    for (int i = 0; i < change.GetColumnCount(); ++i) {
        if (!change.IsPrimaryKeyColumn(i))
            continue;

        if (!IsReservedId(change.GetNewValue(i)))
            return false;

        any = true;
    }
    return any;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ChangeSet::ConflictResolution LocalChangeSet::_OnConflict(ChangeSet::ConflictCause cause, Changes::Change iter) {
    if (m_dgndb.Schemas().GetSchemaSync().IsEnabled() && (iter.GetTableName().StartsWithIAscii("ec_") || SchemaSync::IsLocalDbInfoChange(iter))) {
        // Timeline order and sync db order can differ: two briefcases importing off the same schema
        // are serialized by the sync db, but they can push in the other order. So keep whichever side
        // was produced against the later sync db state rather than whichever pushed first.
        if (cause == ChangeSet::ConflictCause::Data && !iter.IsIndirect())
            return m_ecChangesSupersedeBriefcase ? ChangeSet::ConflictResolution::Replace : ChangeSet::ConflictResolution::Skip;

        // An insert conflict keeps the row this briefcase holds. A superseding row is written once the
        // whole txn has been applied, by ApplySupersedingRows.
        if (cause == ChangeSet::ConflictCause::Conflict) {
            if (iter.GetTableName().StartsWithIAscii("ec_") && ConflictingRowDiffers(m_dgndb, iter)) {
                if (m_ecChangesSupersedeBriefcase && BE_SQLITE_OK == m_supersedingRows.AddChange(iter))
                    m_hasSupersedingRows = true;
                else {
                    LOG.errorv("Schema sync: replayed local row in %s differs from the one this briefcase holds under the same id. Keeping the existing row.", iter.GetTableName().c_str());
                    iter.Dump(m_dgndb, false, 1);
                }
            }
            return ChangeSet::ConflictResolution::Skip;
        }
    }

    // Another briefcase pushed this element under the same reserved id first, and its row stays. A row
    // held under the id for a different element is not ours to drop: the conflict handler decides.
    if (nullptr != m_reservedElementFilter && cause == ChangeSet::ConflictCause::Conflict && iter.IsInsert() && HasReservedPrimaryKey(iter)) {
        if (m_reservedElementFilter->IsSameElement(iter)) {
            ++m_skippedRows[iter.GetTableName()];
            return ChangeSet::ConflictResolution::Skip;
        }

        LOG.warningv("Schema sync: replayed local insert into %s has a reserved id another element already holds, with a different class, federationGuid or code. Not skipping it.", iter.GetTableName().c_str());
    }

    const auto jsIModelDb = m_dgndb.GetJsIModelDb();
    if (nullptr == jsIModelDb) {
        return ChangeSet::ConflictResolution::Abort;
    }

    const auto env = jsIModelDb->Env();
    Napi::HandleScope scope(env);
    const auto jsTxns = m_dgndb.GetJsTxns();
    const auto onRebaseLocalTxnConflict = jsTxns.Get("_onRebaseLocalTxnConflict");
    if (!onRebaseLocalTxnConflict.IsFunction()) {
        THROW_JS_DGN_DB_EXCEPTION(env, "_onRebaseLocalTxnConflict() does not exists", DgnDbStatus::BadArg);
    }

    auto txnInfo = Napi::Object::New(env);
    txnInfo.Set("id", Napi::String::New(env, m_id.GetValue() == 0 ? "0x0" : BeInt64Id(m_id.GetValue()).ToHexStr()));
    txnInfo.Set("descr", Napi::String::New(env, m_descr));
    txnInfo.Set("type" , Napi::String::New(env, m_type == TxnType::Data? "Data" : "Schema"));

    if (nullptr == m_jsConflictArgs)
        m_jsConflictArgs = std::make_shared<JsChangesetConflictArgs>(env);

    const auto resJsVal = m_jsConflictArgs->CallHandler(onRebaseLocalTxnConflict.As<Napi::Function>(), jsTxns, m_dgndb, cause, iter, m_lastErrorMessage, "txn", txnInfo);
    if (resJsVal.IsUndefined())
        THROW_JS_DGN_DB_EXCEPTION(env, "_onRebaseLocalTxnConflict must return a resolution", DgnDbStatus::BadArg);

    if (!resJsVal.IsNumber())
        THROW_JS_DGN_DB_EXCEPTION(env, "_onRebaseLocalTxnConflict did not return a number", DgnDbStatus::BadArg);

    const auto resolution = (ChangeSet::ConflictResolution)resJsVal.As<Napi::Number>().Int32Value();
    if (resolution != ChangeSet::ConflictResolution::Abort  && resolution != ChangeSet::ConflictResolution::Replace && resolution != ChangeSet::ConflictResolution::Skip )
        THROW_JS_DGN_DB_EXCEPTION(env, "_onRebaseLocalTxnConflict returned unsupported value for conflict resolution", DgnDbStatus::BadArg);

    return resolution;
}

//---------------------------------------------------------------------------------------
// `dgn_Domain` holds one bookkeeping row per BIS domain present in the briefcase. The row is
// created automatically by `DgnDomains::SyncWithSchemas()` as soon as the domain's schema is
// imported, so merging a changeset that registers a domain inserts a row that was just
// created locally. Both rows describe the same domain and the incoming one is authoritative.
// Only a primary-key collision on an INSERT is benign. An UPDATE/DELETE whose "before"
// values do not match (`ConflictCause::Data`) is a real divergence and must not be
// silently replaced here.
// @bsimethod
//---------------------------------------------------------------------------------------
static bool IsBenignDomainInsertConflict(Changes::Change const& iter) {
    return iter.GetOpcode() == DbOpcode::Insert && iter.GetTableName().EqualsIAscii(DGN_TABLE_Domain);
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ChangeSet::ConflictResolution ChangesetFileReader::_OnConflict(ChangeSet::ConflictCause cause, Changes::Change iter) {
    if (!m_dgndb){
        BeAssert(false && "DgnDb is not set");
        return ChangeSet::ConflictResolution::Abort;
    }

    const auto jsIModelDb = m_dgndb->GetJsIModelDb();
    if (nullptr != jsIModelDb) {
        const auto env = jsIModelDb->Env();
        Napi::HandleScope scope(env);
        const auto jsDgnDb = jsIModelDb->Value();
        const auto onChangesetConflict = jsDgnDb.Get("onChangesetConflict");
        if (onChangesetConflict.IsFunction()) {
            if (nullptr == m_jsConflictArgs)
                m_jsConflictArgs = std::make_shared<JsChangesetConflictArgs>(env);

            const auto changesetFile = Napi::String::New(env, GetFiles().front().GetNameUtf8());
            const auto resolutionJsVal = m_jsConflictArgs->CallHandler(onChangesetConflict.As<Napi::Function>(), jsDgnDb, *m_dgndb, cause, iter, m_lastErrorMessage, "changesetFile", changesetFile);

            // if handler return undefined we revert to native handler.
            if (!resolutionJsVal.IsUndefined()) {
                if (!resolutionJsVal.IsNumber())
                    THROW_JS_DGN_DB_EXCEPTION(env, "onChangesetConflict did not return a number", DgnDbStatus::BadArg);

                const auto resolution = (ChangeSet::ConflictResolution)resolutionJsVal.As<Napi::Number>().Int32Value();
                if (resolution != ChangeSet::ConflictResolution::Abort  && resolution != ChangeSet::ConflictResolution::Replace && resolution != ChangeSet::ConflictResolution::Skip )
                    THROW_JS_DGN_DB_EXCEPTION(env, "onChangesetConflict returned unsupported value for conflict resolution", DgnDbStatus::BadArg);

                return resolution;
            }
        }
    }

    // sqlite_stat1 contains query-planner statistics, not iModel state. Its values can
    // legitimately differ between briefcases and are safe to replace with the incoming values.
    if (iter.GetTableName().EqualsIAscii("sqlite_stat1")
        && (cause == ChangeSet::ConflictCause::Conflict || cause == ChangeSet::ConflictCause::Data)) {
        LOG.warning("sqlite_stat1 conflict - resolved by replacing the existing row with the incoming row");
        iter.Dump(*m_dgndb, false, 1);
        return ChangeSet::ConflictResolution::Replace;
    }

    if (cause == ChangeSet::ConflictCause::Data && !iter.IsIndirect()) {
/*
        * From SQLite Docs CHANGESET_DATA as the second argument
        * when processing a DELETE or UPDATE change if a row with the required
        * PRIMARY KEY fields is present in the database, but one or more other
        * (non primary-key) fields modified by the update do not contain the
        * expected "before" values.
        *
        * The conflicting row, in this case, is the database row with the matching
        * primary key.
        *
        * Another reason this will be invoked is when SQLITE_CHANGESETAPPLY_FKNOACTION
        * is passed ApplyChangeset(). The flag will disable CASCADE action and treat
        * them as CASCADE NONE resulting in conflict handler been called.
        */

        // Changesets arrive in timeline order, which is not the order the sync db decided things in,
        // so the incoming version is not automatically the newer one. Take the higher of the two.
        if (SchemaSync::IsLocalDbInfoChange(iter)) {
            SchemaSync::DataVer incomingDataVer = 0;
            const auto heldDataVer = m_dgndb->Schemas().GetSchemaSync().GetInfo().GetDataVersion();
            return SchemaSync::TryGetDataVersion(incomingDataVer, iter) && incomingDataVer > heldDataVer
                ? ChangeSet::ConflictResolution::Replace
                : ChangeSet::ConflictResolution::Skip;
        }

        if (!m_dgndb->Txns().HasPendingTxns()) {
            // This changeset is bad. However, it is already in the timeline. We must allow services such as
            // checkpoint-creation, change history, and other apps to apply any changeset that is in the timeline.
        LOG.warning("UPDATE/DELETE before value do not match with one in db or CASCADE action was triggered.");
        iter.Dump(*m_dgndb, false, 1);
    } else {
            if (iter.GetTableName().StartsWithIAscii("ec_")) {
                return ChangeSet::ConflictResolution::Skip;
            }

            m_lastErrorMessage = "UPDATE/DELETE before value do not match with one in db or CASCADE action was triggered.";
            LOG.fatal(m_lastErrorMessage.c_str());
            iter.Dump(*m_dgndb, false, 1);
            return ChangeSet::ConflictResolution::Abort;
        }
    }
    // Handle some special cases
    if (cause == ChangeSet::ConflictCause::Conflict) {
// From the SQLite docs: "CHANGESET_CONFLICT is passed as the second argument to the conflict handler while processing an INSERT change if the operation would result in duplicate primary key values."
        // Duplicate inserts on dgn_Domain are benign (see IsBenignDomainInsertConflict), and so are ec_ rows
        // under schema sync (below). Any other primary-key collision is fatal: it can happen only if the app
        // started with a briefcase that is behind the tip and then uses the same primary key values (e.g.,
        // ElementIds) that have already been used by some other app using the SAME briefcase ID that recently
        // pushed changes. That can happen only if the app makes changes without first pulling and acquiring locks.
        if (IsBenignDomainInsertConflict(iter)) {
            LOG.warning("PRIMARY KEY INSERT CONFLICT on " DGN_TABLE_Domain " - resolved by replacing the existing row with the incoming row");
            iter.Dump(*m_dgndb, false, 1);
            return ChangeSet::ConflictResolution::Replace;
        }

        // Under schema sync, every briefcase gets its ec_ rows from the same authority, so a changeset
        // re-inserting rows this briefcase already holds is the ordinary case rather than a sign of
        // trouble, and the row this briefcase holds is kept. The branch below already skips these when
        // there are local changes; a briefcase that has already pushed needs the same treatment, and gets it here.
        if (iter.GetTableName().StartsWithIAscii("ec_") && m_dgndb->Schemas().GetSchemaSync().IsEnabled()) {
            if (ConflictingRowDiffers(*m_dgndb, iter)) {
                LOG.errorv("Schema sync: incoming row in %s differs from the one this briefcase holds under the same id. Keeping the existing row.", iter.GetTableName().c_str());
                iter.Dump(*m_dgndb, false, 1);
            }
            return ChangeSet::ConflictResolution::Skip;
        }

        if (!m_dgndb->Txns().HasPendingTxns()) {
            // This changeset is bad. However, it is already in the timeline. We must allow services such as
            // checkpoint-creation, change history, and other apps to apply any changeset that is in the timeline.
        LOG.warning("PRIMARY KEY INSERT CONFLICT - resolved by replacing the existing row with the incoming row");
iter.Dump(*m_dgndb, false, 1);
        } else {
            if (iter.GetTableName().StartsWithIAscii("ec_")) {
                return ChangeSet::ConflictResolution::Skip;
            }
            m_lastErrorMessage = "PRIMARY KEY INSERT CONFLICT - rejecting this changeset";
            LOG.fatal(m_lastErrorMessage.c_str());
            iter.Dump(*m_dgndb, false, 1);
            return ChangeSet::ConflictResolution::Abort;
        }
    }

    if (cause == ChangeSet::ConflictCause::ForeignKey) {
// Note: No current or conflicting row information is provided if it's a FKey conflict
        // Since we abort on FKey conflicts, always try and provide details about the error
        int nConflicts = iter.GetForeignKeyConflicts();

        uint64_t notUsed;
        // Note: There is no performance implication of follow code as it happen toward end of
        // apply_changeset only once so we be querying value for 'DebugAllowFkViolations' only once.
        if (m_dgndb->QueryBriefcaseLocalValue(notUsed, "DebugAllowFkViolations") == BE_SQLITE_ROW) {
            LOG.errorv("Detected %d foreign key conflicts in changeset. Continuing merge as 'DebugAllowFkViolations' flag is set. Run 'PRAGMA foreign_key_check' to get list of violations.", nConflicts);
            return ChangeSet::ConflictResolution::Skip;
        } else {

            m_lastErrorMessage = Utf8PrintfString("Detected %d foreign key conflicts in ChangeSet. Aborting merge.", nConflicts);
            LOG.error(m_lastErrorMessage.c_str());
            return ChangeSet::ConflictResolution::Abort;
        }
    }

    if (cause == ChangeSet::ConflictCause::NotFound) {
/*
         * Note: If ConflictCause = NotFound, the primary key was not found, and returning ConflictResolution::Replace is
         * not an option at all - this will cause a BE_SQLITE_MISUSE error.
         */
        return ChangeSet::ConflictResolution::Skip;
    }

    if (ChangeSet::ConflictCause::Constraint == cause) {
        if (LOG.isSeverityEnabled(NativeLogging::LOG_INFO)) {
            LOG.infov("------------------------------------------------------------------");
            LOG.infov("Conflict detected - Cause: %s", ChangeSet::InterpretConflictCause(cause, 1));
            iter.Dump(*m_dgndb, false, 1);
        }

        LOG.warning("Constraint conflict handled by rejecting incoming change. Constraint conflicts are NOT expected. These happen most often when two clients both insert elements with the same code. That indicates a bug in the client or the code server.");
        return ChangeSet::ConflictResolution::Skip;
    }

/*
     * If we don't have a control, we always accept the incoming revision in cases of conflicts:
     *
     * + In a briefcase with no local changes, the state of a row in the Db (i.e., the final state of a previous revision)
     *   may not exactly match the initial state of the incoming revision. This will cause a conflict.
     *      - The final state of the incoming (later) revision will always be setup exactly right to accommodate
     *        cases where dependency handlers won't be available (for instance on the server), and we have to rely on
     *        the revision to correctly set the final state of the row in the Db. Therefore it's best to resolve the
     *        conflict in favor of the incoming change.
     * + In a briefcase with local changes, the state of relevant dependent properties (due to propagated indirect changes)
     *   may not correspond with the initial state of these properties in an incoming revision. This will cause a conflict.
     *      - Resolving the conflict in favor of the incoming revision may cause some dependent properties to be set
     *        incorrectly, but the dependency handlers will run anyway and set this right. The new changes will be part of
     *        a subsequent revision generated from that briefcase.
     *
     * + Note that conflicts can NEVER happen between direct changes made locally and direct changes in the incoming revision.
     *      - Only one user can make a direct change at one time, and the next user has to pull those changes before getting a
     *        lock to the same element
     *
     * + Also see comments in TxnManager::MergeDataChanges()
     */
    if (LOG.isSeverityEnabled(NativeLogging::LOG_INFO)) {
        LOG.infov("------------------------------------------------------------------");
        LOG.infov("Conflict detected - Cause: %s", ChangeSet::InterpretConflictCause(cause, 1));
        iter.Dump(*m_dgndb, false, 1);
        LOG.infov("Conflicting resolved by replacing the existing entry with the change");
    }
    return ChangeSet::ConflictResolution::Replace;
}

//=======================================================================================
// @bsiclass
//=======================================================================================
struct ChangesetIdGenerator : ChangeStream {
    SHA1 m_hash;

    //---------------------------------------------------------------------------------------
    // @bsimethod
    //---------------------------------------------------------------------------------------
    static int HexCharToInt(char input) {
        if (input >= '0' && input <= '9')
            return input - '0';
        if (input >= 'A' && input <= 'F')
            return input - 'A' + 10;
        if (input >= 'a' && input <= 'f')
            return input - 'a' + 10;

        BeAssert(false);
        return 0;
    }

    //---------------------------------------------------------------------------------------
    // @bsimethod
    //---------------------------------------------------------------------------------------
    void AddStringToHash(Utf8StringCR hashString) {
        Byte hashValue[SHA1::HashBytes];
        if (hashString.empty()) {
            memset(hashValue, 0, SHA1::HashBytes);
        } else {
            BeAssert(hashString.length() == SHA1::HashBytes * 2);
            for (int ii = 0; ii < SHA1::HashBytes; ii++) {
                char hexChar1 = hashString.at(2 * ii);
                char hexChar2 = hashString.at(2 * ii + 1);
                hashValue[ii] = (Byte)(16 * HexCharToInt(hexChar1) + HexCharToInt(hexChar2));
            }
        }

        m_hash.Add(hashValue, SHA1::HashBytes);
    }

    //---------------------------------------------------------------------------------------
    // @bsimethod
    //---------------------------------------------------------------------------------------
    DbResult _Append(Byte const* pData, int nData) override {
        m_hash.Add(pData, nData);
        return BE_SQLITE_OK;
    }

    //---------------------------------------------------------------------------------------
    // @bsimethod
    //---------------------------------------------------------------------------------------
    ChangeSet::ConflictResolution _OnConflict(ChangeSet::ConflictCause cause, Changes::Change iter) override {
        return ChangeSet::ConflictResolution::Abort;
    }

public:
    bool _IsEmpty() const override final { return false; }
    RefCountedPtr<Changes::Reader> _GetReader() const override { return nullptr; }

    //---------------------------------------------------------------------------------------
    // @bsimethod
    //---------------------------------------------------------------------------------------
    static Utf8String GenerateId(Utf8StringCR parentRevId, BeFileNameCR changesetFile, DgnDbR dgndb) {
        return GenerateId(parentRevId, changesetFile, dgndb.m_private_iModelDbJs.Env());
    }

    //---------------------------------------------------------------------------------------
    // @bsimethod
    //---------------------------------------------------------------------------------------
    static Utf8String GenerateId(Utf8StringCR parentRevId, BeFileNameCR changesetFile, Napi::Env env) {
        auto throwError = [&env](const char* message, ChangesetStatus status) {
            if(env== nullptr) {
                throw std::runtime_error(message);
            }
            BeNapi::ThrowJsException(env, message, (int)status);
        };

        if (parentRevId.length() != SHA1::HashBytes * 2 && !parentRevId.empty()) {
            throwError("Invalid parent changeset id. Expect empty or SHA1 hash", ChangesetStatus::BadVersionId);
        }

        if (!changesetFile.DoesPathExist()) {
            throwError("Invalid changeset file. File not not found.", ChangesetStatus::FileNotFound);
        }

        ChangesetIdGenerator idGen;
        idGen.AddStringToHash(parentRevId);

        ChangesetFileReader fs(changesetFile, nullptr);
        auto reader = fs.MakeReader();

        DbResult result;
        Utf8StringCR prefix = reader->GetPrefix(result);
        if (BE_SQLITE_OK != result) {
            if (result == BE_SQLITE_ERROR_InvalidChangeSetVersion) {
                throwError("Unsupported changeset persistence file version", ChangesetStatus::InvalidVersion);
            } else {
                throwError("Corrupted changeset file", ChangesetStatus::CorruptedChangeStream);
            }
        }

        if (!prefix.empty()) {
            idGen._Append((Byte const*)prefix.c_str(), (int)prefix.SizeInBytes());
        }

        result = idGen.ReadFrom(*reader);
        if (BE_SQLITE_OK != result)
            throwError("Corrupted changeset file", ChangesetStatus::CorruptedChangeStream);

        return idGen.m_hash.GetHashString();
    }
};

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
Utf8String ChangesetProps::ComputeChangesetId(Utf8StringCR parentRevId, BeFileNameCR changesetFile, Napi::Env env){
    return ChangesetIdGenerator::GenerateId(parentRevId, changesetFile, env);
}


//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void ChangesetProps::Dump(DgnDbR dgndb) const {
// Don't log "sensitive" information in production builds.
#if !defined(NDEBUG)
    LOG.infov("Id : %s", m_id.c_str());
    LOG.infov("ParentId : %s", m_parentId.c_str());
    LOG.infov("DbGuid: %s", m_dbGuid.c_str());
    LOG.infov("User Name: %s", m_userName.c_str());
    LOG.infov("Summary: %s", m_summary.c_str());
    LOG.infov("File: %ls", m_fileName.GetNameUtf8().c_str());
    LOG.infov("DateTime: %s", m_dateTime.ToString().c_str());

    ChangesetFileReader reader(m_fileName, &dgndb);

    bool containsSchemaChanges;
    DdlChanges ddlChanges;
    DbResult result = reader.MakeReader()->GetSchemaChanges(containsSchemaChanges, ddlChanges);
    UNUSED_VARIABLE(result);
    BeAssert(result == BE_SQLITE_OK);

    LOG.infov("Contains Schema Changes: %s", containsSchemaChanges ? "yes" : "no");
    LOG.infov("Contains Ddl Changes: %s", (ddlChanges.GetSize() > 0) ? "yes" : "no");
    if (ddlChanges.GetSize() > 0)
        ddlChanges.Dump("DDL: ");

    reader.Dump("ChangeSet:\n", dgndb, false, 0);
#endif
}

/**
 * validate the content of a changeset props to ensure it is from the right iModel and its checksum is valid
 */
void ChangesetProps::ValidateContent(DgnDbR dgndb) const {
    if (m_dbGuid != dgndb.GetDbGuid().ToString())
        dgndb.ThrowException("changeset did not originate from this iModel", (int) ChangesetStatus::WrongDgnDb);

    if (!m_fileName.DoesPathExist())
        dgndb.ThrowException("changeset file does not exist", (int) ChangesetStatus::FileNotFound);

    const auto startMs = BeTimeUtilities::QueryMillisecondsCounterUInt32();
    if (m_id != ChangesetIdGenerator::GenerateId(m_parentId, m_fileName, dgndb))
      dgndb.ThrowException("incorrect id for changeset", (int) ChangesetStatus::CorruptedChangeStream);
    SetSha1ValidationTime(BeTimeUtilities::QueryMillisecondsCounterUInt32() - startMs);
}

/**
 * determine whether the Changeset has schema changes.
 */
bool ChangesetProps::ContainsDdlChanges(DgnDbR dgndb) const {
    ChangesetFileReader changeStream(m_fileName, &dgndb);
    bool containsSchemaChanges;
    DdlChanges ddlChanges;
    DbResult result = changeStream.MakeReader()->GetSchemaChanges(containsSchemaChanges, ddlChanges);
    if (BE_SQLITE_OK != result)
        dgndb.ThrowException("error reading changeset data", result);

    return containsSchemaChanges;
}

/**
 * clear the iModel-specific briefcase local values for changesets. Called when an iModel's guid changes.
 */
void TxnManager::ClearSavedChangesetValues() {
    m_dgndb.DeleteBriefcaseLocalValue(PARENT_CHANGESET);
    m_dgndb.DeleteBriefcaseLocalValue(PARENT_CS_ID);

    // these are just cruft from old versions.
    m_dgndb.DeleteBriefcaseLocalValue(CURRENT_CS_END_TXN_ID);
    m_dgndb.DeleteBriefcaseLocalValue("ReversedChangeSetId");
}

/**
 * save the parent-changeset-id in the briefcase local values table. This enables us to tell the most recently applied changes for a briefcase.
 */
void TxnManager::SaveParentChangeset(Utf8StringCR revisionId, int32_t changesetIndex) {
    if (revisionId.length() != SHA1::HashBytes * 2)
        m_dgndb.ThrowException("invalid changesetId", (int)ChangesetStatus::BadVersionId);

    // Early versions of iModels didn't save the changesetIndex, which is unfortunate since that's what we usually need. You can
    // get it by a round-trip query to IModelHub, but it's often convenient to know it locally, so we now store it in the be_local table.

    // Its value can only be used if the id in the PARENT_CHANGESET matches PARENT_CS_ID, since older software may update the latter without
    // updating the former. Eventually, we should be able to remove this, since it's redundant with the value stored in PARENT_CHANGESET. We set it
    // here for backwards compatibility for old apps before changesetIndex was persisted, and so we can tell that PARENT_CHANGESET is valid.
    m_dgndb.SaveBriefcaseLocalValue(PARENT_CS_ID, revisionId);

    // A changesetIndex value greater than 0 means that we obtained the value from iModelHub successfully. Old apps didn't save this value
    // so we can't rely on it. This can only be used if the value of "id" matches the value in PARENT_CS_ID
    if (changesetIndex > 0) {
        BeJsDocument parentChangeset;
        parentChangeset["id"] = revisionId;
        parentChangeset["index"] = changesetIndex;
        auto jsonStr = parentChangeset.Stringify();
        m_dgndb.SaveBriefcaseLocalValue(PARENT_CHANGESET, jsonStr);
    } else {
        // the application hasn't been converted to supply changesetIndex. Remove any values saved by other apps, because it's now out of sync.
        m_dgndb.DeleteBriefcaseLocalValue(PARENT_CHANGESET);
    }
}

/**
 * get the parent-changeset-id from the briefcase local values table. This identifies the most recently applied changeset for a briefcase.
 */
Utf8String TxnManager::GetParentChangesetId() const {
    Utf8String revisionId;
    DbResult result = m_dgndb.QueryBriefcaseLocalValue(revisionId, PARENT_CS_ID);
    return (BE_SQLITE_ROW == result) ? revisionId : "";
}

/*---------------------------------------------------------------------------------**//**
 @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
void TxnManager::GetParentChangesetIndex(int32_t& index, Utf8StringR id) const {
    id = GetParentChangesetId();
    index = id.empty() ? 0 : -1; // not known

    // the PARENT_CHANGESET member may or may not exist. If it does, and only if its id member is equal to parentId, use it's index value
    Utf8String json;
    if (BE_SQLITE_ROW != m_dgndb.QueryBriefcaseLocalValue(json, PARENT_CHANGESET))
        return;

    BeJsDocument jsonObj(json);
    if (jsonObj.isStringMember("id") && jsonObj.isNumericMember("index") && id.Equals(jsonObj["id"].asString()))
        index = jsonObj["index"].GetInt();
}

/**
 * Write the changes from:
 *  1) the DdlChanges
 *  2) data changes
 *
 * into a file about to become a changeset file.
 */
void TxnManager::WriteChangesToFile(BeFileNameCR pathname, DdlChangesCR ddlChanges, ChangeGroupCR dataChangeGroup) {
    ChangesetFileWriter writer(pathname, dataChangeGroup.ContainsEcSchemaChanges(), ddlChanges, &m_dgndb);

    if (BE_SQLITE_OK !=  writer.Initialize())
        m_dgndb.ThrowException("unable to initialize change writer", (int) ChangesetStatus::FileWriteError);

    if (BE_SQLITE_OK != writer.FromChangeGroup(dataChangeGroup))
        m_dgndb.ThrowException("unable to save changes to file", (int) ChangesetStatus::FileWriteError);

    if (BE_SQLITE_OK != writer.Finish())
        m_dgndb.ThrowException("unable to finish saving changes to file", (int) ChangesetStatus::FileWriteError);

    if (!pathname.DoesPathExist())
        m_dgndb.ThrowException("changeset file not created", (int) ChangesetStatus::FileWriteError);
}

/**
 * Create changeset from in-memory changes
 */
std::unique_ptr<ChangeSet> TxnManager::CreateChangesetFromInMemoryChanges() {
    DbResult rc;
    if (!HasDataChanges()) {
        return nullptr;
    }
    ChangeSet inMemChangeSet;
    rc = inMemChangeSet.FromChangeTrack(*this);
    if (BE_SQLITE_OK != rc)
        m_dgndb.ThrowException("fail to add in memory changes", (int) rc);

    return std::make_unique<ChangeSet>(std::move(inMemChangeSet));
}

/**
 * Create changeset from local changes
*/
std::unique_ptr<ChangeSet> TxnManager::CreateChangesetFromLocalChanges(bool includeInMemoryChanges){
    DbResult rc;
    includeInMemoryChanges = includeInMemoryChanges && HasDataChanges();
    if (!HasPendingTxns() && !includeInMemoryChanges) {
        return nullptr;
    }
 // Group all local txn
    auto endTxnId = GetCurrentTxnId();
    auto startTxnId = QueryNextTxnId(TxnId(0));
    DdlChanges ddlChanges;
    ChangeGroup dataChangeGroup;
    for (auto currTxnId = startTxnId; currTxnId < endTxnId; currTxnId = QueryNextTxnId(currTxnId)) {
        if (TxnType::Data != GetTxnType(currTxnId))
            continue;

        ChangeSet sqlChangeSet;
        if (BE_SQLITE_OK != ReadDataChanges(sqlChangeSet, currTxnId, TxnAction::None))
            m_dgndb.ThrowException("unable to read data changes", (int) ChangesetStatus::CorruptedTxn);

        rc = sqlChangeSet.AddToChangeGroup(dataChangeGroup);
        if (BE_SQLITE_OK != rc)
            m_dgndb.ThrowException("add to changes failed", (int) rc);
    }

    // Include change that has not been persisted using Db::SaveChanges()
    if (includeInMemoryChanges && HasDataChanges()) {
        ChangeSet inMemChangeSet;
        rc = inMemChangeSet.FromChangeTrack(*this);
        if (BE_SQLITE_OK != rc)
            m_dgndb.ThrowException("fail to add in memory changes", (int) rc);

        inMemChangeSet.AddToChangeGroup(dataChangeGroup);
        if (BE_SQLITE_OK != rc)
            m_dgndb.ThrowException("add to changes failed", (int) rc);
    }

    // Create changeset from change group
    auto cs = std::make_unique<ChangeSet>();
    rc = cs->FromChangeGroup(dataChangeGroup);
    if (BE_SQLITE_OK != rc)
        m_dgndb.ThrowException("failed to create changeset from change group", (int) rc);


    return cs;
}

/**
 * open txn
*/
std::unique_ptr<ChangeSet> TxnManager::OpenLocalTxn(TxnManager::TxnId id){
    auto cs = std::make_unique<ChangeSet>();
    const auto rc = ReadDataChanges(*cs, id, TxnAction::None);
    if (BE_SQLITE_OK != rc) {
        m_dgndb.ThrowException(SqlPrintfString("failed to read txn (id:%s)", BeInt64Id(id.GetValue()).ToHexStr().c_str()).GetUtf8CP(), (int) rc);
    }
    return cs;
}

/**
 * Iterate over local txn and notify changed instance keys and change type.
 * rootClassFilter is optional but if provided iterator will only iterate over
 * changes if it to one of root class or any of its derived class.
 *
 * Note: For large set of changes this function may consume a lot of none contigious memory.
 */
void TxnManager::ForEachLocalChange(std::function<void(ECInstanceKey const&, DbOpcode)> cb, bvector<Utf8String> const& rootClassFilter, bool includeInMemoryChanges) {
    DbResult rc;

    includeInMemoryChanges = includeInMemoryChanges && HasDataChanges();
    if (!HasPendingTxns() && !includeInMemoryChanges) {
        return;
    }

    // Expand root class filter into all possible derived classes including root class
    bset<ECClassId> allowedClasses;
    if (!rootClassFilter.empty()) {
        bvector<Utf8String> classIdFilter;
        for(auto& qualifiedName : rootClassFilter) {
            if (auto classP = m_dgndb.Schemas().FindClass(qualifiedName)) {
                classIdFilter.push_back(classP->GetId().ToHexStr());
            } else {
                m_dgndb.ThrowException(SqlPrintfString("unknown class '%s' provided as filter", qualifiedName.c_str()).GetUtf8CP(), (int) BE_SQLITE_ERROR);
            }
        }
        if (!classIdFilter.empty()) {
            auto filterStmt = m_dgndb.GetCachedStatement(SqlPrintfString("SELECT [ClassId] FROM [ec_cache_ClassHierarchy] WHERE [BaseClassId] IN (%s) GROUP BY [ClassId]", BeStringUtilities::Join(classIdFilter, ",").c_str()).GetUtf8CP());
            while(filterStmt->Step() == BE_SQLITE_ROW) {
                allowedClasses.insert(filterStmt->GetValueId<ECClassId>(0));
            }
        }
    }

    // cache TableName/ExclusiveRootClassId map
    bmap<Utf8String, ECClassId> dataTables;
    auto tblStmt = m_dgndb.GetCachedStatement(R"x(
        SELECT [t].[Name],
               COALESCE ([t].[ExclusiveRootClassId], [p].[ExclusiveRootClassId]) [ExclusiveRootClassId]
        FROM   [ec_Table] [t]
            LEFT JOIN [ec_Table] [p] ON [t].[ParentTableId] = [p].[Id]
        WHERE  [t].[Type] IN (0, 1, 3) AND [t].[Name] NOT LIKE 'ecdbf_%')x");

    while(tblStmt->Step() == BE_SQLITE_ROW) {
        dataTables[tblStmt->GetValueText(0)] = tblStmt->GetValueId<ECClassId>(1);
    }

    auto cs = CreateChangesetFromLocalChanges(includeInMemoryChanges);

    // Optimization based on fact that in changeset change to same table is contigious
    struct {
        Utf8String zTab;
        int iPk = -1;
        int iClassId = -1;
        bool isECDataTable = false;
        ECClassId rootClassId;
        Statement classIdStmt;
    } current;

    // Set of key we already notified va callback
    bset<ECInstanceKey> instanceKeysAlreadyNotified;

    // Iterate over changeset and notify each change if it meet filter criteria
    for(auto& change : cs->GetChanges()) {
        Utf8CP zTab;
        int nCol;
        DbOpcode op;

        rc = change.GetOperation(&zTab, &nCol, &op, nullptr);
        if (BE_SQLITE_OK != rc) {
            m_dgndb.ThrowException("failed to read changeset", (int) rc);
        }

        // if new table then we need to figure out pk and classid column including root classid for table
        if (0 != strcmp(current.zTab.c_str(), zTab)) {
            current.zTab = zTab;
            auto it = dataTables.find(current.zTab);
            current.isECDataTable = it != dataTables.end();
            if (current.classIdStmt.IsPrepared()) {
                current.classIdStmt.Finalize();
            }
            if (current.isECDataTable) {
                auto stmt = m_dgndb.GetCachedStatement(R"x(
                    SELECT
                        (SELECT [cid] FROM PRAGMA_TABLE_INFO (?1) WHERE [pk] = 1),
                        (SELECT [cid] FROM PRAGMA_TABLE_INFO (?1) WHERE [name] = 'ECClassId')
                )x");

                stmt->BindText(1, zTab, Statement::MakeCopy::No);
                rc = stmt->Step();
                if (BE_SQLITE_ROW != rc)
                    m_dgndb.ThrowException("failed to read changeset", (int) rc);

                // Column index of ECInstanceId column in table.
                current.iPk = stmt->IsColumnNull(0) ? -1 : stmt->GetValueInt(0);

                // Column index of ECClassId column in table if it has one.
                current.iClassId = stmt->IsColumnNull(1) ? -1 : stmt->GetValueInt(1);

                // ExclusiveRootClassId for table which is used when ECClassId column does not exist in table
                current.rootClassId = it->second;

                // if iClassId is not pointing to a column id then do not attempt to prepare classid.
                if (current.iClassId != -1) {
                    rc = current.classIdStmt.Prepare(m_dgndb, SqlPrintfString("SELECT [ECClassId] FROM [%s] WHERE ROWID=?", zTab).GetUtf8CP());
                    if (BE_SQLITE_OK != rc)
                        m_dgndb.ThrowException("failed to read changeset", (int) rc);
                }
            } else {
                current.iPk = -1;
                current.iClassId = -1;
                current.rootClassId = ECClassId();
            }
        }
        if (!current.isECDataTable) {
            continue;
        }
        if (current.iPk < 0) {
            m_dgndb.ThrowException(SqlPrintfString("no integer primary key in '%s'", current.zTab.c_str()).GetUtf8CP(), (int) BE_SQLITE_ERROR);
        }

        ECInstanceId id;
        ECClassId classId = current.rootClassId;

        // read primary key or ECInstanceId
        DbValue valId = op == DbOpcode::Insert ? change.GetNewValue(current.iPk) : change.GetOldValue(current.iPk);
        if (!valId.IsValid())
            m_dgndb.ThrowException("failed to read local changes", (int) BE_SQLITE_ERROR);
        id = ECInstanceId(valId.GetValueUInt64());

        // It is possible ECClassId column may not exist in a table and in case we fall back to ExclusiveRootClassId for that table.
        if (current.iClassId != -1) {
            DbValue valClassId = op == DbOpcode::Insert ? change.GetNewValue(current.iClassId) : change.GetOldValue(current.iClassId);
            if (valClassId.IsValid()) {
                classId = ECClassId(valClassId.GetValueUInt64());
            } else {
                if (op == DbOpcode::Update) {
                    current.classIdStmt.Reset();
                    current.classIdStmt.ClearBindings();
                    current.classIdStmt.BindId(1, id);
                    if (current.classIdStmt.Step() == BE_SQLITE_ROW) {
                        classId = current.classIdStmt.GetValueId<ECClassId>(0);
                    }
                } else {
                    m_dgndb.ThrowException(SqlPrintfString("failed to read classid form table '%s' for row '%s'",
                        current.zTab.c_str(), id.ToHexStr().c_str()).GetUtf8CP(), (int) BE_SQLITE_ERROR);
                }
            }
        }

        // If root class filter was provided make sure current classid is part of
        // filter class or one of its derived class else skip to next change
        if (!allowedClasses.empty()) {
            if (allowedClasses.find(classId) == allowedClasses.end()) {
                continue;
            }
        }

        auto key = ECInstanceKey(classId, id);

        // Skip if we already seen this instance key e.g. first as bis_Element and later in bis_GeometricElement3d
        if (instanceKeysAlreadyNotified.find(key) != instanceKeysAlreadyNotified.end())
            continue;

        cb(key, op);
        instanceKeysAlreadyNotified.insert(key);
    }
}

/**
 * Create a new changeset file from all of the Txns in this briefcase. After this function returns, the
 * changeset is "in-progress" and its file must be uploaded to iModelHub. After that succeeds, the Txns included
 * in the changeset are deleted in the call to `FinishCreateChangeset`.
 *
 * The changeset file name is the "tempFileNameBase" of the briefcase with ".changeset" appended. For tests, this method
 * takes a "extension" argument that is appended to the filename before ".changeset" is added. That's so tests
 * can save more than one changeset while they work (without mocking iModelHub.)
 */
ChangesetPropsPtr TxnManager::StartCreateChangeset(Utf8CP extension) {
    if (m_changesetInProgress.IsValid())
        m_dgndb.ThrowException("a changeset is currently in progress", (int) ChangesetStatus::IsCreatingChangeset);

    if (!IsTracking())
        m_dgndb.ThrowException("change tracking not enabled", (int) ChangesetStatus::ChangeTrackingNotEnabled);

    if (HasChanges())
        m_dgndb.ThrowException("local uncommitted changes present", (int) ChangesetStatus::HasUncommittedChanges);

    // make sure there's nothing undone before we start to create a changeset
    DeleteReversedTxns();

    if (!HasPendingTxns())
        m_dgndb.ThrowException("no changes are present", (int) ChangesetStatus::NoTransactions);

    TxnManager::TxnId endTxnId = GetCurrentTxnId();
    TxnId startTxnId = QueryNextTxnId(TxnId(0));

    DdlChanges ddlChangeGroup;
    ChangeGroup dataChangeGroup(m_dgndb);
    size_t uncompressedSize = 0;
    for (TxnId currTxnId = startTxnId; currTxnId < endTxnId; currTxnId = QueryNextTxnId(currTxnId)) {
        auto txnType = GetTxnType(currTxnId);
        if (txnType == TxnType::EcSchema) // if we have EcSchema changes, set the flag on the change group
            dataChangeGroup.SetContainsEcSchemaChanges();

        if (txnType == TxnType::Ddl) {
            DdlChanges ddlChange;
            if (ZIP_SUCCESS != ReadChanges(ddlChange, currTxnId))
                m_dgndb.ThrowException("unable to read schema changes", (int) ChangesetStatus::CorruptedTxn);

            for(auto& ddl : ddlChange.GetDDLs())
                ddlChangeGroup.AddDDL(ddl.c_str());

            uncompressedSize = ddlChange.m_data.m_size;
        } else {
            ChangeSet sqlChangeSet;
            if (BE_SQLITE_OK != ReadDataChanges(sqlChangeSet, currTxnId, TxnAction::None))
                m_dgndb.ThrowException("unable to read data changes", (int) ChangesetStatus::CorruptedTxn);

            DbResult result = sqlChangeSet.AddToChangeGroup(dataChangeGroup);
            if (BE_SQLITE_OK != result)
                m_dgndb.ThrowException("add to changes failed", (int) result);
            uncompressedSize = sqlChangeSet.m_data.m_size;
        }
    }

    BeFileName changesetFileName((m_dgndb.GetTempFileBaseName() + (extension ? extension : "") +  ".changeset").c_str());
    WriteChangesToFile(changesetFileName, ddlChangeGroup, dataChangeGroup);

    auto parentRevId = GetParentChangesetId();
    auto revId = ChangesetIdGenerator::GenerateId(parentRevId, changesetFileName, m_dgndb);
    auto dbGuid = m_dgndb.GetDbGuid().ToString();

    auto changesetType = ChangesetProps::ChangesetType::Regular;
    if (dataChangeGroup.ContainsEcSchemaChanges()) {
        changesetType = m_dgndb.Schemas().GetSchemaSync().IsEnabled() ? ChangesetProps::ChangesetType::SchemaSync : ChangesetProps::ChangesetType::Schema;
    }

    m_changesetInProgress = new ChangesetProps(revId, -1, parentRevId, dbGuid, changesetFileName, changesetType);
    m_changesetInProgress->m_endTxnId = endTxnId;
    m_changesetInProgress->SetUncompressedSize(uncompressedSize);

    // clean this cruft up from older versions.
    m_dgndb.DeleteBriefcaseLocalValue(CURRENT_CS_END_TXN_ID);

    auto rc = m_dgndb.SaveChanges();
    if (BE_SQLITE_OK != rc)
        m_dgndb.ThrowException("cannot save changes to start changeset", rc);

    // We've just saved all the local Txns together into a changeset file that can now be pushed to iModelHub. Only after that succeeds we can delete
    // the Txns from this changeset. In the meantime, we can allow further changes to this briefcase that will be included in the *next* changeset.
    // However, we cannot allow the changes we've just included in the changeset to be undone. Therefore, we start a new "session" which
    // makes the current Txns unreachable for undo/redo.
    StartNewSession();
    BeAssert(!IsUndoPossible());
    BeAssert(!IsRedoPossible());

    return m_changesetInProgress;
}

/**
 * This method is called after an in-progress changeset file, created in this session, was successfully uploaded to iModelHub. We can now delete
 * all of the Txns up to the last one included in the changeset.
 * Note: If the upload fails for any reason, or we crashed before it succeeds, a new one must be recreated from the current state of the briefcase.
 */
void TxnManager::FinishCreateChangeset(int32_t changesetIndex, bool keepFile) {
    if (!IsChangesetInProgress())
        m_dgndb.ThrowException("no changeset in progress", (int) ChangesetStatus::IsNotCreatingChangeset);

    TxnId endTxnId = m_changesetInProgress->m_endTxnId;
    if (!endTxnId.IsValid())
        m_dgndb.ThrowException("changeset in progress is not valid", (int) ChangesetStatus::IsNotCreatingChangeset);

    m_dgndb.Txns().DeleteFromStartTo(endTxnId);
    m_changesetInProgress->SetChangesetIndex(changesetIndex);

    SaveParentChangeset(m_changesetInProgress->GetChangesetId(), changesetIndex);

    auto rc = m_dgndb.SaveChanges();
    if (BE_SQLITE_OK != rc)
        m_dgndb.ThrowException("cannot save changes to complete changeset", rc);

    // if there were no *new* changes during the process of uploading the changeset (which is very likely), we can
    // restart the session id back to 0. Otherwise just leave it alone so undo/redo of those changes is still possible.
    if (!HasPendingTxns())
        Initialize();

    m_changesetInProgress->SetDateTime(DateTime::GetCurrentTimeUtc());
    StopCreateChangeset(keepFile);
}

/**
 * free the in-progress ChangesetProps, if present, and optionally delete its changeset file.
 */
void TxnManager::StopCreateChangeset(bool keepFile) {
    if (!keepFile && m_changesetInProgress.IsValid() && m_changesetInProgress->m_fileName.DoesPathExist())
        m_changesetInProgress->m_fileName.BeDeleteFile();

    m_changesetInProgress = nullptr;
}


//--------------------------------------------------------------------------------------
// @bsimethod
// UNUSED_CODE
//--------------------------------------------------------------------------------------
ChangesetStatus TxnManager::ProcessRevisions(bvector<ChangesetPropsCP> const &revisions, RevisionProcessOption processOptions) {
    ChangesetStatus status;
    switch (processOptions) {
    case RevisionProcessOption::Merge:
        PullMergeBegin();
        for (ChangesetPropsCP revision : revisions) {
            status = MergeChangeset(*revision, false);
            if (ChangesetStatus::Success != status) {
                PullMergeEnd();
                return status;
            }
        }
        break;
    case RevisionProcessOption::Reverse:
        PullMergeBegin();
        for (ChangesetPropsCP revision : revisions) {
            ReverseChangeset(*revision);
        }
        break;
    default:
        BeAssert(false && "Invalid revision process option");
    }
    PullMergeEnd();
    return ChangesetStatus::Success;
}

END_BENTLEY_DGNPLATFORM_NAMESPACE
