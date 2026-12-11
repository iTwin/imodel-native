/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include "ECDbPch.h"
#include <vector>

USING_NAMESPACE_BENTLEY_EC

BEGIN_BENTLEY_SQLITE_EC_NAMESPACE

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
BentleyStatus DbMapValidator::ValidateClassViews() const {
    if (!MaintainsDataTables())
        return SUCCESS; // a view's query needs data tables, which do not exist on a sync db.

    return ClassViews::CheckViews(m_schemaImportContext.GetECDb()) ? SUCCESS : ERROR;
}

BentleyStatus DbMapValidator::ValidateCustomAttributeTable() const {
    // We do not enforce forignkey constraint on ec_CustomAttribute.ContainerId and
    // thus it is possible that deleting schema might result in orphan row in this table.
    // This can cause later schema import to fail due to unique constainer and id reused in ec_* tables.
    auto sql =R"sql(
        select
            [ca_id],
            [container_type],
            [container_id]
        from   (select
                    'ECSchema' [container_type],
                    [c].[id] [ca_id],
                    [c].[containerid] [container_id],
                    [t].[id] [related_row]
                from   [ec_CustomAttribute] [c]
                    left join [ec_schema] [t] on [t].[id] = [c].[containerid]
                where  [containerType] = 1
                union
                select
                    'ECClass',
                    [c].[id],
                    [c].[containerid],
                    [t].[id]
                from   [ec_CustomAttribute] [c]
                    left join [ec_class] [t] on [t].[id] = [c].[containerid]
                where  [containerType] = 30
                union
                select
                    'ECProperty',
                    [c].[id],
                    [c].[containerid],
                    [t].[id]
                from   [ec_CustomAttribute] [c]
                    left join [ec_property] [t] on [t].[id] = [c].[containerid]
                where  [containerType] = 992
                union
                select
                    'SourceECRelationshipConstraint',
                    [c].[id],
                    [c].[containerid],
                    [t].[id]
                from   [ec_CustomAttribute] [c]
                    left join [ec_RelationshipConstraint] [t] on [t].[id] = [c].[containerid]
                where  [c].[containerType] = 1024 and [t].[RelationshipEnd] = 0
                union
                select
                    'TargetECRelationshipConstraint',
                    [c].[id],
                    [c].[containerid],
                    [t].[id]
                from   [ec_CustomAttribute] [c]
                    left join [ec_RelationshipConstraint] [t] on [t].[id] = [c].[containerid]
                where  [c].[containerType] = 2048 and [t].[RelationshipEnd] = 1)
        where  [related_row] is null;)sql";

    // Here we determine orphan rows if any and report them and fail the operation.
    Statement caStmt;
    if (BE_SQLITE_OK != caStmt.Prepare(GetECDb(), sql)) {
        BeAssert(false);
        return ERROR;
    }
    // Orphan rows can only originate from history written by older versions of the software. When replaying
    // already accepted timeline changes we must not fail, but we still report the rows so the condition stays
    // diagnosable. See https://github.com/iTwin/itwinjs-backlog/issues/2331
    const auto severity = m_mode == DbMapValidationMode::ChangesetApply ? IssueSeverity::Warning : IssueSeverity::Error;
    int nOrphanRows = 0;
    int remainingIssuesToReport = 3;
    while (caStmt.Step() == BE_SQLITE_ROW) {
        if (remainingIssuesToReport > 0 ) {
            Issues().ReportV(
                severity,
                IssueCategory::BusinessProperties,
                IssueType::ECDbIssue,
                ECDbIssueId::ECDb_0110,
                "Detected orphan custom attribute rows. CustomAttribute with id=%" PRId64 " applied to container of type '%s' with container id=%" PRId64 ".",
                caStmt.GetValueInt64(0),  // ca_id
                caStmt.GetValueText(1),   // container_type
                caStmt.GetValueInt64(2)); // container_id
            --remainingIssuesToReport;
        }
        ++nOrphanRows;
    }
    if (nOrphanRows > 0) {
        Issues().ReportV(severity, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0111, "Detected %d orphan rows in ec_CustomAttributes.", nOrphanRows);
        return m_mode == DbMapValidationMode::ChangesetApply ? SUCCESS : ERROR;
    }
    return SUCCESS;
}
//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
BentleyStatus DbMapValidator::Initialize() const
    {
    if (SUCCESS != GetDbSchema().LoadIndexDefs())
        return ERROR;

    //cache indexes by their columns for later validation
    for (DbTable const* table : GetDbSchema().Tables())
        {
        for (std::unique_ptr<DbIndex> const& index : table->GetIndexes())
            {
            for (DbColumn const* col : index->GetColumns())
                {
                m_indexesByColumnCache[col->GetId()].insert(index.get());
                }
            }
        }

    Statement relStmt;
    if (BE_SQLITE_OK != relStmt.Prepare(GetECDb(), "SELECT DISTINCT RelationshipClassId FROM main.ec_RelationshipConstraint"))
        {
        BeAssert(false);
        return ERROR;
        }

    while (relStmt.Step() == BE_SQLITE_ROW)
        {
        const ECClassId relClassId = relStmt.GetValueId<ECClassId>(0);
        ECClassCP ecClass = GetECDb().Schemas().GetClass(relClassId);
        if (ecClass == nullptr)
            {
            Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0112, "Could not load RelationshipECClass for ECClassId %s from the file.", relClassId.ToString().c_str());
            return ERROR;
            }

        ClassMap const* classMap = GetSchemaManager().GetClassMap(*ecClass);
        if (classMap == nullptr)
            {
            Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0113, "Could not load class map for RelationshipECClass %s from the file.", ecClass->GetFullName());
            return ERROR;
            }
        }

    return SUCCESS;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
BentleyStatus DbMapValidator::CheckDuplicateDataPropertyMap() const {
    // Healthy mappings need no diagnostic column/table joins or string aggregation.
    {
        Statement probe;
        auto rc = probe.Prepare(GetECDb(), R"(
            SELECT 1
                FROM [ec_PropertyMap] [pp]
                    JOIN [ec_PropertyPath] [p] ON [p].[Id] = [pp].[PropertyPathId]
                WHERE [p].[AccessString] != 'ECClassId' AND [p].[AccessString] != 'ECInstanceId'
                GROUP BY [pp].[ClassId], [p].[AccessString]
                HAVING COUNT(*) > 1
                LIMIT 1;)");
        if (rc != BE_SQLITE_OK) {
            Issues().Report(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0114, "Failed to run duplicate data property check");
            return ERROR;
        }
        rc = probe.Step();
        if (rc == BE_SQLITE_DONE)
            return SUCCESS;
        if (rc != BE_SQLITE_ROW) {
            Issues().Report(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0114, "Failed to run duplicate data property check");
            return ERROR;
        }
    }

    // The broader probe can include orphan mappings; retain the original diagnostic joins.
    Statement stmt;
    auto rc = stmt.Prepare(m_schemaImportContext.GetECDb(), R"(
        SELECT [pp].[ClassId], [p].[AccessString], group_concat([t].[Name] || '.' || [c].[Name], ', ')
            FROM [ec_PropertyMap] [pp]
                JOIN [ec_PropertyPath] [p] ON [p].[Id] = [pp].[PropertyPathId]
                JOIN [ec_Column] [c] ON [c].[Id] = [pp].[ColumnId]
                JOIN [ec_Table] [t] ON [t].[Id] = [c].[TableId]
            WHERE  [p].[AccessString] != 'ECClassId' AND [p].[AccessString] != 'ECInstanceId'
            GROUP BY [pp].[ClassId], [p].[AccessString] HAVING COUNT (*) > 1;)");

    if (rc != BE_SQLITE_OK) {
        Issues().Report(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0114, "Failed to run duplicate data property check");
        return ERROR;
    }

    int duplicateCount = 0;
    while(stmt.Step() == BE_SQLITE_ROW) {
        const ECClassId classId = stmt.GetValueId<ECClassId>(0);
        ECClassCP ecClass = GetECDb().Schemas().GetClass(classId);
        if (ecClass == nullptr) {
            Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0115, "Could not load ECClass for ECClassId %s from the file.", classId.ToString().c_str());
            return ERROR;
        }
        ++duplicateCount;
        if (m_mode == DbMapValidationMode::ChangesetApply && duplicateCount > MAX_DETAILED_WARNINGS)
            continue;

        Issues().ReportV(m_mode == DbMapValidationMode::ChangesetApply ? IssueSeverity::Warning : IssueSeverity::Error,
            IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0116,
            "Detected duplicate mapping for ECClass: %s. AccessString '%s' is mapped to '%s'.", ecClass->GetFullName(), stmt.GetValueText(1), stmt.GetValueText(2));
    }

    if (m_mode != DbMapValidationMode::ChangesetApply)
        return duplicateCount > 0 ? ERROR : SUCCESS;

    if (duplicateCount > MAX_DETAILED_WARNINGS) {
        Issues().ReportV(IssueSeverity::Warning, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0747,
            "Detected %d duplicate mappings. Suppressed %d additional duplicate mapping warnings.", duplicateCount, duplicateCount - MAX_DETAILED_WARNINGS);
    }

    return SUCCESS;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
BentleyStatus DbMapValidator::Validate() const
    {
    ECDB_PERF_LOG_SCOPE("Schema import> Validate mappings");
    if (SUCCESS != Initialize())
        return ERROR;

    BentleyStatus result = SUCCESS;
    for (auto validation : {
        &DbMapValidator::ValidateDbSchema,
        &DbMapValidator::ValidateDbMap,
        &DbMapValidator::CheckDuplicateDataPropertyMap,
        &DbMapValidator::ValidateCustomAttributeTable,
        &DbMapValidator::ValidateClassViews})
        {
        if (SUCCESS == (this->*validation)())
            continue;

        result = ERROR;
        if (!m_continueAfterError)
            return result;
        }

    return result;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
BentleyStatus DbMapValidator::ValidateDbSchema() const
    {
    BentleyStatus result = SUCCESS;
    for (DbTable const* table : GetDbSchema().Tables())
        {
        if (SUCCESS != ValidateDbTable(*table))
            {
            result = ERROR;
            if (!m_continueAfterError)
                return result;
            continue;
            }

        for (std::unique_ptr<DbIndex> const& index : table->GetIndexes())
            {
            if (SUCCESS != ValidateDbIndex(*index))
                {
                result = ERROR;
                if (!m_continueAfterError)
                    return result;
                }
            }
        }

    return result;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
BentleyStatus DbMapValidator::ValidateDbTable(DbTable const& table) const
    {
    if (table.GetName().EqualsIAscii(DBSCHEMA_NULLTABLENAME))
        {
        if (!table.GetColumns().empty() || table.GetType() != DbTable::Type::Virtual)
            {
            BeAssert(false && "Programmer error: Null table " DBSCHEMA_NULLTABLENAME " should never have columns and must be virtual");
            Issues().Report(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0117, "DbTable ' " DBSCHEMA_NULLTABLENAME "' should have no column and must be virtual.");
            return ERROR;
            }

        return SUCCESS;
        }

    if (table.GetColumns().size() == 0)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0118, "DbTable '%s' has no columns.", table.GetName().c_str());
        return ERROR;
        }

    bvector<Utf8String> physicalColumns;
    GetECDb().GetColumns(physicalColumns, table.GetName().c_str());
    bset<Utf8String, CompareIUtf8Ascii> physicalColumnsSet(physicalColumns.begin(), physicalColumns.end());
    int nonVirtualColumnCount = 0;
    for (DbColumn const* column : table.GetColumns())
        {
        if (SUCCESS != ValidateDbColumn(*column, physicalColumnsSet))
            return ERROR;

        if (!column->IsVirtual())
            nonVirtualColumnCount++;
        }

    if (table.FindFirst(DbColumn::Kind::ECInstanceId) == nullptr)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0119, "DbTable '%s' does not have a column of kind 'ECInstanceId'", table.GetName().c_str());
        return ERROR;
        }

    if (table.FindFirst(DbColumn::Kind::ECClassId) == nullptr)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0120, "DbTable '%s' does not have a column of kind 'ECClassId'", table.GetName().c_str());
        return ERROR;
        }

    switch (table.GetType())
        {
            case DbTable::Type::Existing:
            {
            if (MaintainsDataTables() && !DbUtilities::TableExists(GetECDb(), table.GetName().c_str(), TABLESPACE_Main))
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0121,
                    "DbTable '%s' is of type 'Existing' and therefore must exist in the file.", table.GetName().c_str());
                return ERROR;
                }

            if (table.GetLinkNode().GetParent() != nullptr)
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0122,
                    "DbTable '%s' is of type 'Existing' and therefore it must not have parent table.", table.GetName().c_str());
                return ERROR;
                }

            break;
            }

            case DbTable::Type::Joined:
            {
            if (MaintainsDataTables() && !DbUtilities::TableExists(GetECDb(), table.GetName().c_str(), TABLESPACE_Main))
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0123,
                    "DbTable '%s' is if type 'Joined' and therefore must exist in the file.", table.GetName().c_str());
                return ERROR;
                }

            if (table.GetLinkNode().GetParent() == nullptr)
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0124,
                    "DbTable '%s' is of type 'Joined' and therefore it must have parent table.", table.GetName().c_str());
                return ERROR;
                }

            if (table.GetLinkNode().GetChildren().size() > 1)
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0125,
                    "DbTable '%s' is of type 'Joined' and therefore it must not have more than one child table.", table.GetName().c_str());
                return ERROR;
                }

            // Extra physical columns are tolerated if they are unused shared columns. Undoing a schema import
            // reverts its ec_ rows but not the columns its DDL added, and UpdateTable reuses them by name.
            // Every mapped column must still exist (ECDb_0137).
            if (MaintainsDataTables() && nonVirtualColumnCount > (int) physicalColumns.size())
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0126,
                    "DbTable '%s' has %d non-virtual columns, but the physical table has only %d columns.", table.GetName().c_str(), nonVirtualColumnCount, (int) physicalColumns.size());
                return ERROR;
                }

            if (MaintainsDataTables() && !m_schemaImportContext.IsSemanticRebasing() && SUCCESS != ValidateUnmappedPhysicalColumns(table, physicalColumns, ECDbIssueId::ECDb_0126))
                return ERROR;

            break;
            }

            case DbTable::Type::Overflow:
            {
            if (MaintainsDataTables() && !DbUtilities::TableExists(GetECDb(), table.GetName().c_str(), TABLESPACE_Main))
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0127, 
                    "DbTable '%s' is if type 'Overflow' and therefore must exist in the file.", table.GetName().c_str());
                return ERROR;
                }


            if (table.GetLinkNode().GetParent() == nullptr)
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0128,
                    "DbTable '%s' is of type 'Overflow' and therefore must have a parent table.", table.GetName().c_str());
                return ERROR;
                }

            if (!table.GetLinkNode().GetChildren().empty())
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0129,
                    "DbTable '%s' is of type 'Overflow' and therefore must not have any child tables.", table.GetName().c_str());
                return ERROR;
                }

            // Extra physical columns are tolerated, see the Joined case above.
            if (MaintainsDataTables() && nonVirtualColumnCount > (int) physicalColumns.size())
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0130,
                    "DbTable '%s' has %d non-virtual columns, but the physical table has only %d columns.", table.GetName().c_str(), nonVirtualColumnCount, (int) physicalColumns.size());
                return ERROR;
                }

            if (MaintainsDataTables() && !m_schemaImportContext.IsSemanticRebasing() && SUCCESS != ValidateUnmappedPhysicalColumns(table, physicalColumns, ECDbIssueId::ECDb_0130))
                return ERROR;

            break;
            }

            case DbTable::Type::Primary:
            {
            if (MaintainsDataTables() && !DbUtilities::TableExists(GetECDb(), table.GetName().c_str(), TABLESPACE_Main))
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0131,
                    "DbTable '%s' is if type 'Primary' and therefore must exist in the file.", table.GetName().c_str());
                return ERROR;
                }

            if (table.GetLinkNode().GetParent() != nullptr)
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0132,
                    "DbTable '%s' is of type 'Primary' and therefore must not have parent table.", table.GetName().c_str());
                return ERROR;
                }

            // Extra physical columns are tolerated, see the Joined case above.
            if (MaintainsDataTables() && nonVirtualColumnCount > (int) physicalColumns.size())
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0133,
                    "DbTable '%s' has %d non-virtual columns, but the physical table has only %d columns.", table.GetName().c_str(), nonVirtualColumnCount, (int) physicalColumns.size());
                return ERROR;
                }

            if (MaintainsDataTables() && !m_schemaImportContext.IsSemanticRebasing() && SUCCESS != ValidateUnmappedPhysicalColumns(table, physicalColumns, ECDbIssueId::ECDb_0133))
                return ERROR;

            break;
            }

            case DbTable::Type::Virtual:
            {
            if (nonVirtualColumnCount != 0)
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0134,
                    "DbTable '%s' is of type 'Virtual' and therefore all its DbColumns must be virtual as well.", table.GetName().c_str());
                return ERROR;
                }

            if (table.GetLinkNode().GetParent() != nullptr && !table.GetLinkNode().GetChildren().empty())
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0135,
                    "DbTable '%s' is of type 'Virtual' and therefore must neither have a parent table nor a child table.", table.GetName().c_str());
                return ERROR;
                }

            break;
            }

            default:
            {
            Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0136,
                "DbTable '%s' has unsupported DbTable::Type: %d.", table.GetName().c_str(), Enum::ToInt(table.GetType()));
            return ERROR;
            }
        }

    if (table.GetPrimaryKeyConstraint() != nullptr)
        {
        if (SUCCESS != ValidateDbConstraint(*table.GetPrimaryKeyConstraint()))
            return ERROR;
        }

    for (DbConstraint const* constraint : table.GetConstraints())
        {
        if (SUCCESS != ValidateDbConstraint(*constraint))
            return ERROR;
        }

    for (DbTrigger const* trigger : table.GetTriggers())
        {
        if (SUCCESS != ValidateDbTrigger(*trigger))
            return ERROR;
        }

    return SUCCESS;
    }

//---------------------------------------------------------------------------------------
// A physical column that no ec_Column row describes is left behind when a schema import is undone,
// because the undo does not reverse DDL. A later import reuses such a column by name, so only tolerate
// columns named like the table's shared columns.
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
BentleyStatus DbMapValidator::ValidateUnmappedPhysicalColumns(DbTable const& table, bvector<Utf8String> const& physicalColumns, ECN::IssueId const& issueId) const
    {
    bset<Utf8String, CompareIUtf8Ascii> mappedColumns;
    for (DbColumn const* column : table.GetColumns())
        mappedColumns.insert(column->GetName());

    Utf8CP prefix = DbTable::GetSharedColumnNamePrefix(table.GetType());
    const size_t prefixLen = strlen(prefix);
    for (Utf8StringCR physicalColumn : physicalColumns)
        {
        if (mappedColumns.find(physicalColumn) != mappedColumns.end())
            continue;

        if (physicalColumn.size() <= prefixLen || !physicalColumn.StartsWithIAscii(prefix) ||
            physicalColumn.find_first_not_of("0123456789", prefixLen) != Utf8String::npos)
            {
            Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, issueId,
                "DbTable '%s' has physical column '%s' with no ec_Column row, which cannot be reused because it is not named like a shared column.", table.GetName().c_str(), physicalColumn.c_str());
            return ERROR;
            }
        }

    return SUCCESS;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
BentleyStatus DbMapValidator::ValidateDbColumn(DbColumn const& column, bset<Utf8String, CompareIUtf8Ascii> const& physicalColumns) const
    {
    DbTable::Type tableType = column.GetTable().GetType();
    if (MaintainsDataTables() && !column.IsVirtual() && tableType != DbTable::Type::Virtual)
        {
        if (physicalColumns.find(column.GetName()) == physicalColumns.end())
            {
            Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0137,
                "Non-virtual DbTable '%s' has non-virtual column '%s' which does not exist in the file.", column.GetTable().GetName().c_str(), column.GetName().c_str());
            return ERROR;
            }
        }

    if (column.IsShared())
        {
        if (tableType == DbTable::Type::Existing || tableType == DbTable::Type::Virtual)
            {
            Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0138,
                "The table '%s' is of type 'Existing' or 'Virtual', but its column '%s' is a shared column. This is invalid.", column.GetTable().GetName().c_str(), column.GetName().c_str());
            return ERROR;
            }

        if (column.GetConstraints().HasNotNullConstraint())
            {
            Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0139,
                "Column '%s.%s' is a shared column and has the 'NOT NULL' constraint. This is not valid for shared columns.", column.GetTable().GetName().c_str(), column.GetName().c_str());
            return ERROR;
            }

        if (column.GetConstraints().HasUniqueConstraint())
            {
            Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0140,
                "Column '%s.%s' is a shared column and has the 'UNIQUE' constraint. This is not valid for shared columns.", column.GetTable().GetName().c_str(), column.GetName().c_str());
            return ERROR;
            }
        }

    if (column.GetType() != DbColumn::Type::Any &&
        column.GetType() != DbColumn::Type::Blob &&
        column.GetType() != DbColumn::Type::Boolean &&
        column.GetType() != DbColumn::Type::Integer &&
        column.GetType() != DbColumn::Type::Real &&
        column.GetType() != DbColumn::Type::Text &&
        column.GetType() != DbColumn::Type::TimeStamp)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0141,
            "DbColumn '%s.%s' has unsupported DbColumn::Type %d.", column.GetTable().GetName().c_str(), column.GetName().c_str(), Enum::ToInt(column.GetType()));
        return ERROR;
        }

    if (column.GetConstraints().GetCollation() != DbColumn::Constraints::Collation::Binary &&
        column.GetConstraints().GetCollation() != DbColumn::Constraints::Collation::NoCase &&
        column.GetConstraints().GetCollation() != DbColumn::Constraints::Collation::RTrim &&
        column.GetConstraints().GetCollation() != DbColumn::Constraints::Collation::Unset)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0142,
            "DbColumn '%s.%s' has unsupported DbColumn::Constraints::Collation %d.", column.GetTable().GetName().c_str(), column.GetName().c_str(), Enum::ToInt(column.GetConstraints().GetCollation()));
        return ERROR;
        }

    //Kind used to be an flags enum, but no longer is. so verify that the kind is on only the discrete enum values
    DbColumn::Kind actualKind = column.GetKind();
    if (actualKind != DbColumn::Kind::Default && actualKind != DbColumn::Kind::ECClassId &&
        actualKind != DbColumn::Kind::ECInstanceId && actualKind != DbColumn::Kind::SharedData)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0143,
            "DbColumn '%s.%s' has an invalid DbColumn::Kind: %d", column.GetTable().GetName().c_str(), column.GetName().c_str(), Enum::ToInt(actualKind));
        return ERROR;
        }

    return SUCCESS;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
BentleyStatus DbMapValidator::ValidateDbConstraint(DbConstraint const& constraint) const
    {
    switch (constraint.GetType())
        {
            case DbConstraint::Type::ForeignKey:
                return ValidateForeignKeyDbConstraint(static_cast<ForeignKeyDbConstraint const&> (constraint));

            case DbConstraint::Type::PrimaryKey:
                return ValidatePrimaryKeyDbConstraint(static_cast<PrimaryKeyDbConstraint const&> (constraint));

            default:
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0144,
                    "DbTable '%s' has unsupported DbColumn::Constraint %d.", constraint.GetTable().GetName().c_str(), Enum::ToInt(constraint.GetType()));
                return ERROR;
        }
    }


//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
BentleyStatus DbMapValidator::ValidateForeignKeyDbConstraint(ForeignKeyDbConstraint const& constraint) const
    {
    if (constraint.GetFkColumns().empty())
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0145,
            "DbTable '%s' has a foreign key constraint without any columns.", constraint.GetTable().GetName().c_str());
        return ERROR;
        }

    if (constraint.GetFkColumns().size() != constraint.GetReferencedTableColumns().size())
        {
        Issues().ReportV(
            IssueSeverity::Error,
            IssueCategory::BusinessProperties,
            IssueType::ECDbIssue,
            ECDbIssueId::ECDb_0146,
            "DbTable '%s' has a foreign key constraint with %d foreign key columns, but %d referenced columns in the referenced table.",
            constraint.GetTable().GetName().c_str(),
            (int) constraint.GetFkColumns().size(),
            (int) constraint.GetReferencedTableColumns().size()
        );
        return ERROR;
        }

    return SUCCESS;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
BentleyStatus DbMapValidator::ValidatePrimaryKeyDbConstraint(PrimaryKeyDbConstraint const& constraint) const
    {
    if (constraint.GetColumns().empty())
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0147,
            "DbTable '%s' has a primary key constraint without any columns.", constraint.GetTable().GetName().c_str());
        return ERROR;
        }

    if (constraint.GetColumns().size() != 1)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0148,
            "DbTable '%s' has a primary key constraint with more than one column. This is not yet supported by ECDb.", constraint.GetTable().GetName().c_str());
        return ERROR;
        }

    if (constraint.GetColumns().front()->GetType() != DbColumn::Type::Integer)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0149,
            "DbTable '%s' has a primary key which is not of type Integer. This is not yet supported by ECDb.", constraint.GetTable().GetName().c_str());
        return ERROR;
        }

    if (constraint.GetColumns().front() != constraint.GetTable().FindFirst(DbColumn::Kind::ECInstanceId))
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0150,
            "DbTable '%s' has a primary key which is not of kind 'ECInstanceId'.", constraint.GetTable().GetName().c_str());
        return ERROR;
        }

    return SUCCESS;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
BentleyStatus DbMapValidator::ValidateDbIndex(DbIndex const& index) const
    {
    if (index.GetColumns().empty())
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0151, "Index '%s' must at least specify one column.", index.GetName().c_str());
        return ERROR;
        }

    if (index.GetTable().GetType() == DbTable::Type::Virtual)
        return SUCCESS;

    bset<DbTable const*> tables;
    for (DbColumn const* col : index.GetColumns())
        {
        if (col->GetPersistenceType() == PersistenceType::Virtual)
            {
            Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0152,
                "Index '%s' is defined on a virtual column (which does not exist): %s.%s.", index.GetName().c_str(), col->GetTable().GetName().c_str(), col->GetName().c_str());
            return ERROR;
            }

        tables.insert(&col->GetTable());
        if (tables.size() > 1)
            {
            Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0153,
                "Index '%s' is defined on columns from different tables.", index.GetName().c_str());
            return ERROR;
            }
        }

    if (!index.IsAutoGenerated() && index.HasClassId())
        {
        ECClassCP ecClass = GetECDb().Schemas().GetClass(index.GetClassId());
        if (ecClass == nullptr)
            {
            BeAssert(false);
            return ERROR;
            }

        ClassMap const* classMap = GetSchemaManager().GetClassMap(*ecClass);
        if (classMap == nullptr)
            {
            BeAssert(false);
            return ERROR;
            }

        if (ecClass->IsEntityClass() && ecClass->GetEntityClassCP()->IsMixin())
            {
            Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0154,
                "Used-defined index '%s' is defined on a mixin class ('%s'). This is not supported.", index.GetName().c_str(), ecClass->GetFullName());
            return ERROR;
            }

        if (classMap->GetType() == ClassMap::Type::RelationshipEndTable)
            {
            Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0155,
                "Used-defined index '%s' is defined on a foreign key type relationship class ('%s'). This is not supported.", index.GetName().c_str(), ecClass->GetFullName());
            return ERROR;
            }

        if (!classMap->GetMapStrategy().IsTablePerHierarchy() && ecClass->GetClassModifier() != ECClassModifier::Sealed)
            {
            Issues().ReportV(
                IssueSeverity::Error,
                IssueCategory::BusinessProperties,
                IssueType::ECDbIssue,
                ECDbIssueId::ECDb_0156,
                "Used-defined index '%s' is defined on class '%s' which is not sealed or which is not mapped with strategy 'TablePerHierarchy'. Indexes can only be defined on sealed classes or on classes mapped as 'TablePerHierarchy'",
                index.GetName().c_str(),
                ecClass->GetFullName()
            );
            return ERROR;
            }
        }

    return SUCCESS;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
BentleyStatus DbMapValidator::ValidateDbMap() const
    {
    BentleyStatus result = SUCCESS;
    Statement stmt;
    if (BE_SQLITE_OK != stmt.Prepare(GetECDb(), "SELECT count(*) FROM main." TABLE_Class))
        {
        BeAssert(false);
        return ERROR;
        }
    if (BE_SQLITE_ROW != stmt.Step())
        {
        BeAssert(false);
        return ERROR;
        }
    const int classCount = stmt.GetValueInt(0);
    stmt.Finalize();
    if (BE_SQLITE_OK != stmt.Prepare(GetECDb(), "SELECT count(*) FROM main." TABLE_ClassMap))
        {
        BeAssert(false);
        return ERROR;
        }
    if (BE_SQLITE_ROW != stmt.Step())
        {
        BeAssert(false);
        return ERROR;
        }
    const int classMapCount = stmt.GetValueInt(0);
    stmt.Finalize();

    if (classCount != classMapCount)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0157,
            "The system tables " TABLE_Class " and " TABLE_ClassMap " must have the same number of rows, but they don't: " TABLE_Class ": %d rows, " TABLE_ClassMap ": %d rows.", classCount, classMapCount);
        result = ERROR;
        if (!m_continueAfterError)
            return result;
        }

    //store class maps from cache in local vector as validation might load more classes into the cache and
    //therefore invalidate the iterator
    std::vector<ClassMap const*> classMaps;
    for (auto& entry : GetSchemaManager().GetClassMapCache())
        {
        classMaps.push_back(entry.second.get());
        }

    int incompleteClassMapCount = 0;
    for (ClassMap const* classMap : classMaps)
        {
        if (SUCCESS != ValidateClassMap(*classMap, incompleteClassMapCount))
            {
            result = ERROR;
            if (!m_continueAfterError)
                break;
            }
        }

    if (incompleteClassMapCount > MAX_DETAILED_WARNINGS)
        {
        Issues().ReportV(IssueSeverity::Warning, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0748,
            "Detected %d classes with incomplete property maps. Suppressed %d additional property map count warnings.", incompleteClassMapCount, incompleteClassMapCount - MAX_DETAILED_WARNINGS);
        }

    return result;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
BentleyStatus DbMapValidator::ValidateClassMap(ClassMap const& classMap, int& incompleteClassMapCount) const
    {
    if (SUCCESS != ValidateMapStrategy(classMap))
        return ERROR;

    if (classMap.GetType() == ClassMap::Type::NotMapped)
        {
        if (classMap.GetPropertyMaps().Size() != 0)
            {
            Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0158,
                "Class '%s' is not mapped and therefore must not have property maps.", classMap.GetClass().GetFullName());
            return ERROR;
            }

        return SUCCESS;
        }

    int dataPropertyMapCount = 0;
    int systemPropertyMapCount = 0;
    bset<Utf8String, CompareIUtf8Ascii> mappedDataPropertyNames;
    for (PropertyMap const* propertyMap : classMap.GetPropertyMaps())
        {
        if (propertyMap->IsData())
            {
            dataPropertyMapCount++;
            mappedDataPropertyNames.emplace(propertyMap->GetProperty().GetName());
            }
        else if (propertyMap->IsSystem())
            systemPropertyMapCount++;
        else
            BeAssert(false);
        }


    switch (classMap.GetType())
        {
            case ClassMap::Type::Class:
            {
            const int expectedSystemPropertyMapCount = 2;
            if (expectedSystemPropertyMapCount != systemPropertyMapCount)
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0159,
                    "The class map for '%s' must have %d system properties, but has %d.", classMap.GetClass().GetFullName(), expectedSystemPropertyMapCount, systemPropertyMapCount);
                return ERROR;
                }

            const int propCount = (int) classMap.GetClass().GetPropertyCount(true);
            if (dataPropertyMapCount != propCount)
                {
                // Changeset apply loads classes beyond those changed by the changeset. Tolerate incomplete
                // data maps in existing files while keeping schema import and the loaded maps' validation strict.
                if (m_mode == DbMapValidationMode::ChangesetApply && dataPropertyMapCount < propCount)
                    {
                    ++incompleteClassMapCount;
                    if (incompleteClassMapCount <= MAX_DETAILED_WARNINGS)
                        {
                        Issues().ReportV(IssueSeverity::Warning, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0160,
                            "The number of property maps for ECClass '%s' does not match the number of properties. Property maps: %d, properties: %d.", classMap.GetClass().GetFullName(), dataPropertyMapCount, propCount);
                        }
                    }
                else
                    {
                    Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0160,
                        "The number of property maps for ECClass '%s' does not match the number of properties. Property maps: %d, properties: %d.", classMap.GetClass().GetFullName(), dataPropertyMapCount, propCount);
                    return ERROR;
                    }
                }
            else
                {
                // With matching counts, comparing names in one direction establishes that every property is mapped.
                for (auto& prop : classMap.GetClass().GetProperties(true))
                    {
                    if (mappedDataPropertyNames.find(prop->GetName()) == mappedDataPropertyNames.end())
                        {
                        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0161,
                            "Mismatch of mapped properties for ECClass '%s'. The count of mapped properties is correct, but property %s is not mapped.", classMap.GetClass().GetFullName(), prop->GetName().c_str());
                        return ERROR;
                        }
                    }
                }

            if (classMap.GetECInstanceIdPropertyMap() == nullptr)
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0162,
                    "The class map of '%s' does not have an " ECDBSYS_PROP_ECInstanceId " property map.", classMap.GetClass().GetFullName());
                return ERROR;
                }

            if (classMap.GetECClassIdPropertyMap() == nullptr)
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0163,
                    "The class map of '%s' does not have an " ECDBSYS_PROP_ECClassId " property map.", classMap.GetClass().GetFullName());
                return ERROR;
                }
            break;
            }
            case ClassMap::Type::RelationshipEndTable:
            {
            const int expectedSystemPropertyMapCount = 6;

            if (expectedSystemPropertyMapCount != systemPropertyMapCount)
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0164,
                    "The class map for the ECRelationshipClass '%s' must have %d system property maps, but has %d.", classMap.GetClass().GetFullName(), expectedSystemPropertyMapCount, systemPropertyMapCount);
                return ERROR;
                }

            if (dataPropertyMapCount != 0)
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0165,
                    "The class map for the foreign key type ECRelationshipClass '%s' must not have data property maps, but has %d.", classMap.GetClass().GetFullName(), dataPropertyMapCount);
                return ERROR;
                }

            if (SUCCESS != ValidateRelationshipClassEndTableMap(classMap.GetAs<RelationshipClassEndTableMap>()))
                return ERROR;

            break;
            }
            case ClassMap::Type::RelationshipLinkTable:
            {
            const int expectedSystemPropertyMapCount = 6;

            if (expectedSystemPropertyMapCount != systemPropertyMapCount)
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0166,
                    "The class map for the ECRelationshipClass '%s' must have %d system property maps, but has %d.", classMap.GetClass().GetFullName(), expectedSystemPropertyMapCount, systemPropertyMapCount);
                return ERROR;
                }

            if (dataPropertyMapCount != classMap.GetClass().GetPropertyCount(true))
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0167,
                    "ECClass '%s' has at least one property for which no property map exists.", classMap.GetClass().GetFullName());
                return ERROR;
                }

            if (SUCCESS != ValidateRelationshipClassLinkTableMap(classMap.GetAs<RelationshipClassLinkTableMap>()))
                return ERROR;

            break;
            }

            default:
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0168,
                    "The class map of '%s' has the unknown ClassMap::Type::%d.", classMap.GetClass().GetFullName(), Enum::ToInt(classMap.GetType()));
                return ERROR;
        }

    bmap<DbColumn const*, SingleColumnDataPropertyMap const*> duplicateColumnMappings;
    for (PropertyMap const* propMap : classMap.GetPropertyMaps())
        {
        if (SUCCESS != ValidatePropertyMap(*propMap, duplicateColumnMappings))
            return ERROR;
        }

    return ValidateOverflowPropertyMaps(classMap);
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
BentleyStatus DbMapValidator::ValidateOverflowPropertyMaps(ClassMap const& classMap) const
    {
    const auto containOverflow = [] (std::vector<DbTable const*> const& tables)
        {
        for (DbTable const* table : tables)
            {
            if (table->GetType() == DbTable::Type::Overflow)
                return true;
            }

        return false;
        };

    bool hasOveflowTable = false;
    bool hasECInstanceIdInOverflowTable = false;
    bool hasECClassIdInOverflowTable = false;
    int nDataPropertyInOverflowTable = 0;
    for (DbTable const* table : classMap.GetTables())
        {
        if (table->GetType() == DbTable::Type::Overflow)
            {
            hasOveflowTable = true;
            break;
            }
        }

    for (PropertyMap const* propertyMap : classMap.GetPropertyMaps())
        {
        if (propertyMap->IsSystem())
            {
            if (!hasECInstanceIdInOverflowTable && propertyMap->GetAccessString().EqualsIAscii(ECDBSYS_PROP_ECInstanceId))
                hasECInstanceIdInOverflowTable = containOverflow(propertyMap->GetAs<SystemPropertyMap>().GetTables());

            if (!hasECClassIdInOverflowTable && propertyMap->GetAccessString().EqualsIAscii(ECDBSYS_PROP_ECClassId))
                hasECClassIdInOverflowTable = containOverflow(propertyMap->GetAs<SystemPropertyMap>().GetTables());
            }
        else
            {
            if (propertyMap->GetAs<DataPropertyMap>().GetTable().GetType() == DbTable::Type::Overflow)
                nDataPropertyInOverflowTable++;
            }
        }

    const bool hasAnyOverflowProperty = hasECInstanceIdInOverflowTable || hasECClassIdInOverflowTable || nDataPropertyInOverflowTable > 0;
    if (hasOveflowTable && !hasAnyOverflowProperty)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0169,
            "The class '%s' point to overflow table but has no property that is persisted in overflow table.", classMap.GetClass().GetFullName());
        return ERROR;
        }

    if (!hasOveflowTable && hasAnyOverflowProperty)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0170,
            "The class '%s has property map that point to overflow table but the classmap tables list does not.", classMap.GetClass().GetFullName());
        return ERROR;
        }

    if (hasECInstanceIdInOverflowTable && !hasECClassIdInOverflowTable)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0171,
            "The class '%s' has ECInstanceId property map that is mapped to overflow table but ECClassId property map is not map to overflow table.", classMap.GetClass().GetFullName());
        return ERROR;
        }

    if (!hasECInstanceIdInOverflowTable && hasECClassIdInOverflowTable)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0172,
            "The class '%s' has ECClassId property map that is mapped to overflow table but ECInstanceId property map is not map to overflow table.", classMap.GetClass().GetFullName());
        return ERROR;
        }

    if (hasAnyOverflowProperty)
        {
        const bool hasSystemPropertyMap = hasECInstanceIdInOverflowTable || hasECClassIdInOverflowTable;
        if (hasSystemPropertyMap && nDataPropertyInOverflowTable == 0)
            {
            // TODO: It might happen that a major schema upgrade deletes all the data properties in the overflow table.
            // This still leaves behind a state where the overflow table still has the system properties mapped to it, but no data properties.
            // Refer test case SchemaRemapTest:MajorVersionUpgradeRemovesDataPropertiesFromOverflowTable
            // It would be worthwhile to look into clearing up those empty data rows and their mappings.
            Issues().ReportV(IssueSeverity::Warning, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0173,
                "The class '%s' ECInstanceId and ECClassId property map point to overflow table but there is no data property that is stored in overflow table.", classMap.GetClass().GetFullName());
            }

        if (!hasSystemPropertyMap && nDataPropertyInOverflowTable > 0)
            {
            Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0174,
                "The class '%s' has data properties that map to overflow table but ECInstanceId/ECClassId properties are not mapped to overflow table.", classMap.GetClass().GetFullName());
            return ERROR;
            }
        }

    return SUCCESS;
    }
//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
BentleyStatus DbMapValidator::ValidateMapStrategy(ClassMap const& classMap) const
    {
    MapStrategyExtendedInfo const& actualStrat = classMap.GetMapStrategy();
    switch (actualStrat.GetStrategy())
        {
            case MapStrategy::ExistingTable:
            {
            if (classMap.GetClass().GetClassModifier() != ECClassModifier::Sealed)
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0175,
                    "The class '%s' has the map strategy 'ExistingTable' but is not sealed. Only sealed classes can be mapped with 'ExistingTable'.", classMap.GetClass().GetFullName());
                return ERROR;
                }

            if (classMap.GetClass().HasBaseClasses())
                {
                ECClassCP baseClass = classMap.GetClass().GetBaseClasses()[0];
                ClassMap const* baseClassMap = GetSchemaManager().GetClassMap(*baseClass);
                BeAssert(baseClassMap != nullptr);

                if (baseClassMap->GetMapStrategy().IsTablePerHierarchy())
                    {
                    Issues().ReportV(
                        IssueSeverity::Error,
                        IssueCategory::BusinessProperties,
                        IssueType::ECDbIssue,
                        ECDbIssueId::ECDb_0176,
                        "The class '%s' has the map strategy 'ExistingTable' but its base class is mapped with strategy '%s'. A class can only be mapped with 'ExistingTable' if its base class is mapped with strategy 'OwnTable'.",
                        classMap.GetClass().GetFullName(),
                        MapStrategyExtendedInfo::ToString(baseClassMap->GetMapStrategy().GetStrategy())
                    );
                    return ERROR;
                    }
                }

            return SUCCESS;
            }

            case MapStrategy::OwnTable:
            {
            if (classMap.GetType() == ClassMap::Type::RelationshipEndTable)
                {
                BeAssert(false && "DbMap validation caught a programmer error");
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0177,
                    "The relationship class '%s' has the map strategy 'OwnTable'. This is not valid for relationship classes mapped as foreign key.", classMap.GetClass().GetFullName());
                return ERROR;
                }

            if (classMap.GetType() == ClassMap::Type::RelationshipLinkTable && classMap.GetClass().GetClassModifier() != ECClassModifier::Sealed)
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0178,
                    "The link table relationship class '%s' has the map strategy 'OwnTable'. This is only valid for sealed link table relationship classes.", classMap.GetClass().GetFullName());
                return ERROR;
                }

            return SUCCESS;
            }

            case MapStrategy::NotMapped:
            {
            if (!classMap.GetClass().IsRelationshipClass())
                {
                CachedStatementPtr stmt = GetECDb().GetImpl().GetCachedSqliteStatement("SELECT 1 FROM main." TABLE_RelationshipConstraint " rc "
                                                                                       "INNER JOIN main." TABLE_ClassMap " relmap on rc.RelationshipClassId = relmap.ClassId "
                                                                                       "INNER JOIN main." TABLE_RelationshipConstraintClass " rcc ON rcc.ConstraintId = rc.Id "
                                                                                       "WHERE rcc.ClassId=? and relMap.MapStrategy<>" SQLVAL_MapStrategy_NotMapped);
                if (stmt == nullptr)
                    {
                    BeAssert(false);
                    return ERROR;
                    }

                stmt->BindId(1, classMap.GetClass().GetId());

                if (BE_SQLITE_DONE != stmt->Step())
                    {
                    Issues().ReportV(
                        IssueSeverity::Error,
                        IssueCategory::BusinessProperties,
                        IssueType::ECDbIssue,
                        ECDbIssueId::ECDb_0179,
                        "The class '%s' has the map strategy 'NotMapped' but is used as constraint class in a ECRelationshipClass with a different MapStrategy. If a constraint class is not mapped, the relationship must also have the strategy 'NotMapped'.",
                        classMap.GetClass().GetFullName());
                    return ERROR;
                    }
                }

            return SUCCESS;
            }

            default:
                return SUCCESS;
        }
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
BentleyStatus DbMapValidator::ValidateRelationshipClassEndTableMap(RelationshipClassEndTableMap const& relMap) const
    {
    if (relMap.GetECInstanceIdPropertyMap() == nullptr)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0180,
            "The class map of '%s' does not have an " ECDBSYS_PROP_ECInstanceId " property map.", relMap.GetClass().GetFullName());
        return ERROR;
        }

    if (relMap.GetECClassIdPropertyMap() == nullptr)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0181,
            "The class map of '%s' does not have an " ECDBSYS_PROP_ECClassId " property map.", relMap.GetClass().GetFullName());
        return ERROR;
        }


    if (relMap.GetPropertyMaps().Find(ECDBSYS_PROP_SourceECInstanceId) == nullptr)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0182,
            "The class map of the ECRelationshipClass '%s' does not have a " ECDBSYS_PROP_SourceECInstanceId " property map.", relMap.GetClass().GetFullName());
        return ERROR;
        }

    if (relMap.GetPropertyMaps().Find(ECDBSYS_PROP_SourceECClassId) == nullptr)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0183,
            "The class map of ECRelationshipClass '%s' does not have a " ECDBSYS_PROP_SourceECClassId " property map.", relMap.GetClass().GetFullName());
        return ERROR;
        }

    if (relMap.GetPropertyMaps().Find(ECDBSYS_PROP_TargetECInstanceId) == nullptr)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0184,
            "The class map of ECRelationshipClass '%s' does not have a " ECDBSYS_PROP_TargetECInstanceId " property map.", relMap.GetClass().GetFullName());
        return ERROR;
        }

    if (relMap.GetPropertyMaps().Find(ECDBSYS_PROP_TargetECClassId) == nullptr)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0185,
            "The class map of ECRelationshipClass '%s' does not have a " ECDBSYS_PROP_TargetECClassId " property map.", relMap.GetClass().GetFullName());
        return ERROR;
        }

    DbTable const* otherEndTable = nullptr;
    if (SUCCESS != ForeignKeyPartitionView::TryGetOtherEndTable(otherEndTable, GetSchemaManager(), relMap.GetRelationshipClass(), relMap.GetMapStrategy().GetStrategy()))
        {
        Issues().ReportV(
            IssueSeverity::Error,
            IssueCategory::BusinessProperties,
            IssueType::ECDbIssue,
            ECDbIssueId::ECDb_0186,
            "The class map for the foreign key type ECRelationshipClass '%s' maps to more than one table on the %s constraint.",
            relMap.GetClass().GetFullName(),
            relMap.GetReferencedEnd() == ECRelationshipEnd_Source ? "source" : "target"
        );
        return ERROR;
        }

    if (relMap.GetTables().size() != 1 || relMap.GetTables().front()->GetType() != DbTable::Type::Virtual)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0187,
            "The foreign key type ECRelationshipClass '%s' does not map to a single virtual table: %s.", relMap.GetClass().GetFullName());
        return ERROR;
        }

    if (!relMap.GetRelationshipClass().HasBaseClasses())
        {
        if (ForeignKeyPartitionView::CreateReadonly(GetSchemaManager(), relMap.GetRelationshipClass()) == nullptr)
            {
            const auto severity = m_mode == DbMapValidationMode::ChangesetApply ? IssueSeverity::Warning : IssueSeverity::Error;
            Issues().ReportV(
                severity,
                IssueCategory::BusinessProperties,
                IssueType::ECDbIssue,
                ECDbIssueId::ECDb_0754,
                "Failed to load foreign key partition view for ECRelationshipClass '%s'.",
                relMap.GetClass().GetFullName());
            if (m_mode != DbMapValidationMode::ChangesetApply)
                return ERROR;
            }

        // Split FK columns in one table can occur legitimately across independent schema imports
        // (e.g., when a later schema adds a subclass implementing an existing mixin on a base class
        // whose shared column is already occupied) or in older iModels. Since split partitions query
        // correctly, only report ECDb_0755 in diagnostic validation (PRAGMA validate_persisted_mappings)
        // rather than logging on every subsequent import or schema changeset apply, and report once
        // per split table instead of once for Id and once for RelECClassId.
        if (m_mode == DbMapValidationMode::Diagnostic)
            {
            CachedStatementPtr stmt = GetECDb().GetImpl().GetCachedSqliteStatement(
                "SELECT "
                "  BaseTableName, "
                "  group_concat(CASE WHEN MemberKind = 'Id' THEN ColumnName END, ', ' ORDER BY ColumnName) AS IdColumns, "
                "  group_concat(CASE WHEN MemberKind = 'RelECClassId' THEN ColumnName END, ', ' ORDER BY ColumnName) AS RelColumns, "
                "  COUNT(DISTINCT CASE WHEN MemberKind = 'Id' THEN ColumnId END) AS IdColCount, "
                "  COUNT(DISTINCT CASE WHEN MemberKind = 'RelECClassId' THEN ColumnId END) AS RelColCount "
                "FROM ("
                "  SELECT DISTINCT "
                "    baseT.Id AS BaseTableId, "
                "    baseT.Name AS BaseTableName, "
                "    SUBSTR(pp.AccessString, INSTR(pp.AccessString, '.') + 1) AS MemberKind, "
                "    c.Id AS ColumnId, "
                "    t.Name || '.' || c.Name AS ColumnName "
                "  FROM main." TABLE_Property " p "
                "  JOIN main." TABLE_PropertyPath " pp ON pp.RootPropertyId = p.Id "
                "  JOIN main." TABLE_PropertyMap " pm ON pm.PropertyPathId = pp.Id "
                "  JOIN main." TABLE_Column " c ON c.Id = pm.ColumnId "
                "  JOIN main." TABLE_Table " t ON t.Id = c.TableId "
                "  JOIN main." TABLE_Table " baseT ON baseT.Id = CASE WHEN t.Type = " SQLVAL_DbTable_Type_Overflow " AND t.ParentTableId IS NOT NULL THEN t.ParentTableId ELSE t.Id END "
                "  WHERE p.NavigationRelationshipClassId = ?1 "
                "    AND t.Type <> " SQLVAL_DbTable_Type_Virtual " "
                ") "
                "GROUP BY BaseTableId "
                "HAVING IdColCount > 1 OR RelColCount > 1");
            if (stmt == nullptr || BE_SQLITE_OK != stmt->BindId(1, relMap.GetRelationshipClass().GetId()))
                {
                BeAssert(false);
                return ERROR;
                }

            while (stmt->Step() == BE_SQLITE_ROW)
                {
                Utf8CP baseTableName = stmt->GetValueText(0);
                int const idColCount = stmt->GetValueInt(3);
                Utf8CP memberKind = idColCount > 1 ? "Id" : "RelECClassId";
                Utf8CP columns = idColCount > 1 ? stmt->GetValueText(1) : stmt->GetValueText(2);
                Issues().ReportV(
                    IssueSeverity::Warning,
                    IssueCategory::BusinessProperties,
                    IssueType::ECDbIssue,
                    ECDbIssueId::ECDb_0755,
                    "The foreign key type ECRelationshipClass '%s' maps its navigation property '%s' to multiple columns in table '%s': %s.",
                    relMap.GetClass().GetFullName(),
                    memberKind,
                    baseTableName,
                    columns);
                }
            }
        }

    return SUCCESS;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
BentleyStatus DbMapValidator::ValidateRelationshipClassLinkTableMap(RelationshipClassLinkTableMap const& relMap) const
    {
    if (relMap.GetECInstanceIdPropertyMap() == nullptr)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0188,
            "The class map of '%s' does not have an " ECDBSYS_PROP_ECInstanceId " property map.", relMap.GetClass().GetFullName());
        return ERROR;
        }

    if (relMap.GetECClassIdPropertyMap() == nullptr)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0189,
            "The class map of '%s' does not have an " ECDBSYS_PROP_ECClassId " property map.", relMap.GetClass().GetFullName());
        return ERROR;
        }


    if (relMap.GetPropertyMaps().Find(ECDBSYS_PROP_SourceECInstanceId) == nullptr)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0190,
            "The class map of the ECRelationshipClass '%s' does not have a " ECDBSYS_PROP_SourceECInstanceId " property map.", relMap.GetClass().GetFullName());
        return ERROR;
        }

    if (relMap.GetPropertyMaps().Find(ECDBSYS_PROP_SourceECClassId) == nullptr)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0191,
            "The class map of ECRelationshipClass '%s' does not have a " ECDBSYS_PROP_SourceECClassId " property map.", relMap.GetClass().GetFullName());
        return ERROR;
        }

    if (relMap.GetPropertyMaps().Find(ECDBSYS_PROP_TargetECInstanceId) == nullptr)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0192,
            "The class map of ECRelationshipClass '%s' does not have a " ECDBSYS_PROP_TargetECInstanceId " property map.", relMap.GetClass().GetFullName());
        return ERROR;
        }

    if (relMap.GetPropertyMaps().Find(ECDBSYS_PROP_TargetECClassId) == nullptr)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0193,
            "The class map of ECRelationshipClass '%s' does not have a " ECDBSYS_PROP_TargetECClassId " property map.", relMap.GetClass().GetFullName());
        return ERROR;
        }


    const std::set<DbTable const*> sourceTables = GetSchemaManager().GetRelationshipConstraintPrimaryTables(m_schemaImportContext, relMap.GetRelationshipClass().GetSource());
    if (sourceTables.size() > 1)
        {
        Utf8String tableStr;
        bool isFirstTable = true;
        for (DbTable const* table : sourceTables)
            {
            if (!isFirstTable)
                tableStr.append(",");

            tableStr.append(table->GetName().c_str());
            isFirstTable = false;
            }

        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0194,
            "The class map for the link table ECRelationshipClass '%s' maps to more than one table on the source constraint: %s.", relMap.GetClass().GetFullName(), tableStr.c_str());
        return ERROR;
        }

    const std::set<DbTable const*> targetTables = GetSchemaManager().GetRelationshipConstraintPrimaryTables(m_schemaImportContext, relMap.GetRelationshipClass().GetTarget());
    if (targetTables.size() > 1)
        {
        Utf8String tableStr;
        bool isFirstTable = true;
        for (DbTable const* table : targetTables)
            {
            if (!isFirstTable)
                tableStr.append(",");

            tableStr.append(table->GetName().c_str());
            isFirstTable = false;
            }

        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0195,
            "The class map for the link table ECRelationshipClass '%s' maps to more than one table on the target constraint: %s.", relMap.GetClass().GetFullName(), tableStr.c_str());
        return ERROR;
        }

    return SUCCESS;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
BentleyStatus DbMapValidator::ValidatePropertyMap(PropertyMap const& propertyMap, bmap<DbColumn const*, SingleColumnDataPropertyMap const*>& duplicateColumnMappings) const
    {
    if (propertyMap.IsSystem())
        {
        if (propertyMap.GetAs<SystemPropertyMap>().GetDataPropertyMaps().empty())
            {
            Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0196,
                "Invalid system property map '%s.%s'. It is not mapped to any column.", propertyMap.GetClassMap().GetClass().GetFullName(), propertyMap.GetAccessString().c_str());
            return ERROR;
            }
        }

    switch (propertyMap.GetType())
        {
            case PropertyMap::Type::ConstraintECInstanceId:
            case PropertyMap::Type::ConstraintECClassId:
            case PropertyMap::Type::NavigationId:
            case PropertyMap::Type::NavigationRelECClassId:
            case PropertyMap::Type::Primitive:
            case PropertyMap::Type::PrimitiveArray:
            case PropertyMap::Type::StructArray:
                break;

            case PropertyMap::Type::ECInstanceId:
            {
            ECInstanceIdPropertyMap const& prop = propertyMap.GetAs<ECInstanceIdPropertyMap>();
            for (SystemPropertyMap::PerTableIdPropertyMap const* perTablePropMap : prop.GetDataPropertyMaps())
                {
                if (perTablePropMap->GetColumn().GetKind() != DbColumn::Kind::ECInstanceId)
                    {
                    Issues().ReportV(
                        IssueSeverity::Error,
                        IssueCategory::BusinessProperties,
                        IssueType::ECDbIssue,
                        ECDbIssueId::ECDb_0197,
                        "The ECInstanceId property map '%s.%s' must map to columns of Kind 'DbColumn::Kind::ECInstanceId'. Violating column: %s.%s ",
                        propertyMap.GetClassMap().GetClass().GetFullName(),
                        propertyMap.GetAccessString().c_str(),
                        perTablePropMap->GetColumn().GetTable().GetName().c_str(),
                        perTablePropMap->GetColumn().GetName().c_str()
                    );
                    return ERROR;
                    }

                if (SUCCESS != ValidatePropertyMap(*perTablePropMap, duplicateColumnMappings))
                    return ERROR;
                }

            break;
            }


            case PropertyMap::Type::ECClassId:
            {
            ECClassIdPropertyMap const& prop = propertyMap.GetAs<ECClassIdPropertyMap>();
            for (SystemPropertyMap::PerTableIdPropertyMap const* perTablePropMap : prop.GetDataPropertyMaps())
                {
                if (perTablePropMap->GetColumn().GetKind() != DbColumn::Kind::ECClassId)
                    {
                    Issues().ReportV(
                        IssueSeverity::Error,
                        IssueCategory::BusinessProperties,
                        IssueType::ECDbIssue,
                        ECDbIssueId::ECDb_0198,
                        "The ECClassId property map '%s.%s' must map to columns of Kind 'DbColumn::Kind::ECClassId'. Violating column: %s.%s ",
                        propertyMap.GetClassMap().GetClass().GetFullName(),
                        propertyMap.GetAccessString().c_str(),
                        perTablePropMap->GetColumn().GetTable().GetName().c_str(),
                        perTablePropMap->GetColumn().GetName().c_str()
                    );
                    return ERROR;
                    }

                if (SUCCESS != ValidatePropertyMap(*perTablePropMap, duplicateColumnMappings))
                    return ERROR;
                }

            break;
            }

            case PropertyMap::Type::Navigation:
            {
            if (SUCCESS != ValidateNavigationPropertyMap(propertyMap.GetAs<NavigationPropertyMap>()))
                return ERROR;

            break;
            }

            case PropertyMap::Type::Point2d:
            {
            Point2dPropertyMap const& propMap = propertyMap.GetAs<Point2dPropertyMap>();
            if (propMap.Find(ECDBSYS_PROP_PointX) == nullptr || propMap.Find(ECDBSYS_PROP_PointY) == nullptr)
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0199,
                    "The Point2d property map '%s.%s' does not have 'X' and 'Y' member property maps.", propertyMap.GetClassMap().GetClass().GetFullName(), propertyMap.GetAccessString().c_str());
                return ERROR;
                }

            break;
            }

            case PropertyMap::Type::Point3d:
            {
            Point3dPropertyMap const& propMap = propertyMap.GetAs<Point3dPropertyMap>();
            if (propMap.Find(ECDBSYS_PROP_PointX) == nullptr || propMap.Find(ECDBSYS_PROP_PointY) == nullptr || propMap.Find(ECDBSYS_PROP_PointY) == nullptr)
                {
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0200,
                    "The Point3d property map '%s.%s' does not have'X', 'Y' and 'Z' member property maps.", propertyMap.GetClassMap().GetClass().GetFullName(), propertyMap.GetAccessString().c_str());
                return ERROR;
                }

            break;
            }

            case PropertyMap::Type::Struct:
            {
            StructPropertyMap const& propMap = propertyMap.GetAs<StructPropertyMap>();
            const size_t expectedPropertyCount = propMap.GetProperty().GetAsStructProperty()->GetType().GetPropertyCount(true);
            if (propMap.Size() != expectedPropertyCount)
                {
                Issues().ReportV(
                    IssueSeverity::Error,
                    IssueCategory::BusinessProperties,
                    IssueType::ECDbIssue,
                    ECDbIssueId::ECDb_0201,
                    "The struct property map '%s.%s' has %d member property maps, although the corresponding struct has %d properties.",
                    propertyMap.GetClassMap().GetClass().GetFullName(),
                    propertyMap.GetAccessString().c_str(),
                    (int) propMap.Size(),
                    (int) expectedPropertyCount
                );
                return ERROR;
                }

            break;
            }

            case PropertyMap::Type::SystemPerTableId:
            case PropertyMap::Type::SystemPerTableClassId:
            {
            DbColumn const& col = propertyMap.GetAs<SystemPropertyMap::PerTableIdPropertyMap>().GetColumn();
            if (col.IsShared())
                {
                Issues().ReportV(
                    IssueSeverity::Error,
                    IssueCategory::BusinessProperties,
                    IssueType::ECDbIssue,
                    ECDbIssueId::ECDb_0202,
                    "The system property map '%s.%s' maps to the shared column '%s.%s' which is invalid.",
                    propertyMap.GetClassMap().GetClass().GetFullName(),
                    propertyMap.GetAccessString().c_str(),
                    col.GetTable().GetName().c_str(),
                    col.GetName().c_str()
                );
                return ERROR;
                }

            //for existing tables, the DbColumn type cannot always be determined
            if (col.GetTable().GetType() != DbTable::Type::Existing && col.GetType() != DbColumn::Type::Integer)
                {
                Issues().ReportV(
                    IssueSeverity::Error,
                    IssueCategory::BusinessProperties,
                    IssueType::ECDbIssue,
                    ECDbIssueId::ECDb_0203,
                    "The system property map '%s.%s' maps to a column which is not of type 'Integer'. Violating column '%s.%s'.",
                    propertyMap.GetClassMap().GetClass().GetFullName(),
                    propertyMap.GetAccessString().c_str(),
                    col.GetTable().GetName().c_str(),
                    col.GetName().c_str()
                );
                return ERROR;
                }
            break;
            }

            default:
                Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0204,
                    "The PropertyMap '%s.%s' has the unknown PropertyMap::Type::%d.", propertyMap.GetClassMap().GetClass().GetFullName(), propertyMap.GetAccessString().c_str(), Enum::ToInt(propertyMap.GetType()));
                return ERROR;
        }


    if (Enum::Contains(PropertyMap::Type::SingleColumnData, propertyMap.GetType()))
        {
        SingleColumnDataPropertyMap const& propMap = propertyMap.GetAs<SingleColumnDataPropertyMap>();
        DbColumn const& column = propMap.GetColumn();
        auto it = duplicateColumnMappings.find(&column);
        if (it == duplicateColumnMappings.end())
            duplicateColumnMappings[&column] = &propMap;
        else
            {
            PropertyMap const* duplicatePropMap = it->second;
            Issues().ReportV(
                IssueSeverity::Error,
                IssueCategory::BusinessProperties,
                IssueType::ECDbIssue,
                ECDbIssueId::ECDb_0205,
                "The column '%s.%s' is used by multiple properties. Conflict between '%s.%s' and '%s.%s'.",
                column.GetTable().GetName().c_str(),
                column.GetName().c_str(),
                propertyMap.GetClassMap().GetClass().GetFullName(),
                propertyMap.GetAccessString().c_str(),
                duplicatePropMap->GetClassMap().GetClass().GetFullName(),
                duplicatePropMap->GetAccessString().c_str()
            );
            return ERROR;
            }
        }
    else if (Enum::Contains(PropertyMap::Type::CompoundData, propertyMap.GetType()))
        {
        for (PropertyMap const* memberPropMap : propertyMap.GetAs<CompoundDataPropertyMap>())
            {
            if (SUCCESS != ValidatePropertyMap(*memberPropMap, duplicateColumnMappings))
                return ERROR;
            }
        }

    return SUCCESS;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
BentleyStatus DbMapValidator::ValidateNavigationPropertyMap(NavigationPropertyMap const& propMap) const
    {
    if (propMap.Find(ECDBSYS_PROP_NavPropId) == nullptr || propMap.Find(ECDBSYS_PROP_NavPropRelECClassId) == nullptr)
        {
        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0206,
            "The navigation property map '%s.%s' does not have 'Id' and 'RelECClassId' member property maps.", propMap.GetClassMap().GetClass().GetFullName(), propMap.GetAccessString().c_str());
        return ERROR;
        }

    //for existing tables we don't create constraints and such, so don't validate them in that case
    if (propMap.GetTable().GetType() == DbTable::Type::Existing)
        {
        if (propMap.HasForeignKeyConstraint())
            {
            Issues().ReportV(
                IssueSeverity::Error,
                IssueCategory::BusinessProperties,
                IssueType::ECDbIssue,
                ECDbIssueId::ECDb_0207,
                "The navigation property map '%s.%s' has the ForeignKeyConstraint custom attribute which is not allowed for classes with MapStrategy 'ExistingTable'.",
                propMap.GetClassMap().GetClass().GetFullName(),
                propMap.GetAccessString().c_str()
            );
            return ERROR;
            }

        return SUCCESS;
        }

    NavigationECPropertyCR navProp = *propMap.GetProperty().GetAsNavigationProperty();
    const MapStrategy expectedRelMapStrategy = NavigationPropertyMap::GetRelationshipEnd(navProp, NavigationPropertyMap::NavigationEnd::From) == ECRelationshipEnd_Source ? MapStrategy::ForeignKeyRelationshipInSourceTable : MapStrategy::ForeignKeyRelationshipInTargetTable;
    MapStrategy actualRelMapStrategy;
    {
    CachedStatementPtr stmt = GetECDb().GetCachedStatement("SELECT MapStrategy FROM main." TABLE_ClassMap " WHERE ClassId=?");
    if (stmt == nullptr)
        {
        BeAssert(false);
        return ERROR;
        }

    if (BE_SQLITE_OK != stmt->BindId(1, navProp.GetRelationshipClass()->GetId()) ||
        BE_SQLITE_ROW != stmt->Step())
        {
        BeAssert(false);
        return ERROR;
        }

    actualRelMapStrategy = Enum::FromInt<MapStrategy>(stmt->GetValueInt(0));
    stmt = nullptr;
    }

    if (expectedRelMapStrategy != actualRelMapStrategy)
        {
        if (actualRelMapStrategy == MapStrategy::NotMapped)
            Issues().ReportV(
                IssueSeverity::Error,
                IssueCategory::BusinessProperties,
                IssueType::ECDbIssue,
                ECDbIssueId::ECDb_0208,
                "The navigation property '%s.%s' is defined for the ECRelationshipClass '%s' which has the map strategy 'NotMapped'. If the navigation property's relationship has this strategy, the navigation property's class must also have it.",
                navProp.GetClass().GetFullName(),
                navProp.GetName().c_str()
            );
        else
            {
            Issues().ReportV(
                IssueSeverity::Error,
                IssueCategory::BusinessProperties,
                IssueType::ECDbIssue,
                ECDbIssueId::ECDb_0209,
                "The navigation property '%s.%s' is defined for the ECRelationshipClass '%s' which has the map strategy '%s'. The expected map strategy however is '%s'",
                navProp.GetClass().GetFullName(),
                navProp.GetName().c_str(),
                MapStrategyExtendedInfo::ToString(actualRelMapStrategy),
                MapStrategyExtendedInfo::ToString(expectedRelMapStrategy)
            );
            BeAssert(false && "Programmer error. Navigation property's relationship class has unexpected map strategy.");
            }

        return ERROR;
        }

    const bool isPhysicalFk = propMap.HasForeignKeyConstraint();
    NavigationPropertyMap::IdPropertyMap const& idPropMap = propMap.GetIdPropertyMap();
    DbColumn const& idCol = idPropMap.GetColumn();

    NavigationPropertyMap::RelECClassIdPropertyMap const& relClassIdPropMap = propMap.GetRelECClassIdPropertyMap();
    DbColumn const& relClassIdCol = relClassIdPropMap.GetColumn();

    if (navProp.GetRelationshipClass()->GetClassModifier() == ECClassModifier::Sealed)
        {
        if (relClassIdCol.GetPersistenceType() == PersistenceType::Physical)
            {
            Issues().ReportV(
                IssueSeverity::Error,
                IssueCategory::BusinessProperties,
                IssueType::ECDbIssue,
                ECDbIssueId::ECDb_0210,
                "The navigation property '%s.%s' has the RelECClassId column '%s.%s' which should not exist because the navigation property's relationship is sealed.",
                propMap.GetClassMap().GetClass().GetFullName(),
                propMap.GetAccessString().c_str(),
                relClassIdCol.GetTable().GetName().c_str(),
                relClassIdCol.GetName().c_str()
            );
            return ERROR;
            }
        }
    else
        {
        //if the table per se is virtual (because it is a mixin or abstract class), then we must not do the check
        if (relClassIdCol.GetTable().GetType() != DbTable::Type::Virtual && relClassIdCol.GetPersistenceType() == PersistenceType::Virtual)
            {
            Issues().ReportV(
                IssueSeverity::Error,
                IssueCategory::BusinessProperties,
                IssueType::ECDbIssue,
                ECDbIssueId::ECDb_0211,
                "The navigation property '%s.%s' has the RelECClassId column '%s.%s' which is virtual, but should exist in the table because the navigation property's relationship is not sealed.",
                propMap.GetClassMap().GetClass().GetFullName(),
                propMap.GetAccessString().c_str(),
                relClassIdCol.GetTable().GetName().c_str(),
                relClassIdCol.GetName().c_str()
            );
            return ERROR;
            }
        }

    if (isPhysicalFk)
        {
        if (idCol.IsShared() || relClassIdCol.IsShared())
            {
            Issues().ReportV(
                IssueSeverity::Error,
                IssueCategory::BusinessProperties,
                IssueType::ECDbIssue,
                ECDbIssueId::ECDb_0212,
                "The navigation property '%s.%s' maps to a physical foreign key. But its foreign key column '%s.%s' or its RelECClassId column '%s.%s' is a shared column which is invalid.",
                propMap.GetClassMap().GetClass().GetFullName(),
                propMap.GetAccessString().c_str(),
                idCol.GetTable().GetName().c_str(),
                idCol.GetName().c_str(),
                relClassIdCol.GetTable().GetName().c_str(),
                relClassIdCol.GetName().c_str()
            );
            return ERROR;
            }
        }

    if (SUCCESS != ValidateNavigationPropertyMapNotNull(propMap, idCol, relClassIdCol, isPhysicalFk))
        return ERROR;

    return ValidateNavigationPropertyMapUniqueness(propMap, idCol, relClassIdCol, isPhysicalFk);
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
BentleyStatus DbMapValidator::ValidateNavigationPropertyMapNotNull(NavigationPropertyMap const& propMap, DbColumn const& idCol, DbColumn const& relClassIdCol, bool isPhysicalFk) const
    {
    if (!isPhysicalFk)
        {
        if (idCol.DoNotAllowDbNull())
            {
            Issues().ReportV(
                IssueSeverity::Error,
                IssueCategory::BusinessProperties,
                IssueType::ECDbIssue,
                ECDbIssueId::ECDb_0213,
                "The navigation property '%s.%s' maps to a logical foreign key. But its foreign column '%s.%s' has a NOT NULL constraint which is invalid for logical foreign keys.",
                propMap.GetClassMap().GetClass().GetFullName(),
                propMap.GetAccessString().c_str(),
                idCol.GetTable().GetName().c_str(),
                idCol.GetName().c_str()
            );
            return ERROR;
            }

        return SUCCESS;
        }

    BeAssert(isPhysicalFk);
    const bool inheritedPropertyMap = propMap.GetClassMap().GetClass().GetId() != propMap.GetProperty().GetClass().GetId();
    if (inheritedPropertyMap)
        return SUCCESS;

    //The FK and RelECClassId can be made NOT NULL if the multiplicity on the referenced end is (1..X) AND
    //if the nav prop's class is the exclusive root of the table. If it wasn't base classes would face NOT NULL constraint violations
    //because they will leave the FK column empty
    const bool isNavPropClassExclusiveRootClass = idCol.GetTable().HasExclusiveRootECClass() && idCol.GetTable().GetExclusiveRootECClassId() == propMap.GetClassMap().GetClass().GetId();
    const bool fkExpectedNotNull = propMap.CardinalityImpliesNotNull() && isNavPropClassExclusiveRootClass;
    if (fkExpectedNotNull)
        {
        if (!idCol.DoNotAllowDbNull())
            {
            Issues().ReportV(
                IssueSeverity::Error,
                IssueCategory::BusinessProperties,
                IssueType::ECDbIssue,
                ECDbIssueId::ECDb_0214,
                "The navigation property '%s.%s' implies a NOT NULL constraint on the foreign key column '%s.%s'. But the column doesn't have one.",
                propMap.GetClassMap().GetClass().GetFullName(),
                propMap.GetAccessString().c_str(),
                idCol.GetTable().GetName().c_str(),
                idCol.GetName().c_str()
            );
            return ERROR;
            }

        if (!relClassIdCol.DoNotAllowDbNull())
            {
            Issues().ReportV(
                IssueSeverity::Error,
                IssueCategory::BusinessProperties,
                IssueType::ECDbIssue,
                ECDbIssueId::ECDb_0215,
                "The navigation property '%s.%s' implies a NOT NULL constraint on the RelECClassId column '%s.%s'. But the column doesn't have one.",
                propMap.GetClassMap().GetClass().GetFullName(),
                propMap.GetAccessString().c_str(),
                relClassIdCol.GetTable().GetName().c_str(),
                relClassIdCol.GetName().c_str()
            );
            return ERROR;
            }

        return SUCCESS;
        }

    //FK expected to be nullable
    if (idCol.DoNotAllowDbNull())
        {
        Issues().ReportV(
            IssueSeverity::Error,
            IssueCategory::BusinessProperties,
            IssueType::ECDbIssue,
            ECDbIssueId::ECDb_0216,
            "The navigation property '%s.%s' implies that the foreign key column is nullable. But the column has a NOT NULL constraint.",
            propMap.GetClassMap().GetClass().GetFullName(),
            propMap.GetAccessString().c_str(),
            idCol.GetTable().GetName().c_str(),
            idCol.GetName().c_str()
        );
        return ERROR;
        }

    if (relClassIdCol.DoNotAllowDbNull())
        {
        Issues().ReportV(
            IssueSeverity::Error,
            IssueCategory::BusinessProperties,
            IssueType::ECDbIssue,
            ECDbIssueId::ECDb_0217,
            "The navigation property '%s.%s' implies that the RelECClassId column is nullable. But the column has a NOT NULL constraint.",
            propMap.GetClassMap().GetClass().GetFullName(),
            propMap.GetAccessString().c_str(),
            relClassIdCol.GetTable().GetName().c_str(),
            relClassIdCol.GetName().c_str()
        );
        return ERROR;
        }

    return SUCCESS;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
BentleyStatus DbMapValidator::ValidateNavigationPropertyMapUniqueness(NavigationPropertyMap const& propMap, DbColumn const& idCol, DbColumn const& relClassIdCol, bool isPhysicalFk) const
    {
    DbTable const& table = idCol.GetTable();

    if (idCol.IsUnique() || relClassIdCol.IsUnique())
        {
        Issues().ReportV(
            IssueSeverity::Error,
            IssueCategory::BusinessProperties,
            IssueType::ECDbIssue,
            ECDbIssueId::ECDb_0218,
            "The navigation property '%s.%s' maps to the foreign key column '%s.%s' and the RelECClassId column '%s.%s'. At least one of them has a UNIQUE constraint. This should never be the case as uniqueness is enforced via a unique index where necessary.",
            propMap.GetClassMap().GetClass().GetFullName(),
            propMap.GetAccessString().c_str(),
            table.GetName().c_str(),
            idCol.GetName().c_str(),
            table.GetName().c_str(),
            relClassIdCol.GetName().c_str()
        );
        return ERROR;
        }


    const bool uniqueIndexExpected = isPhysicalFk && propMap.CardinalityImpliesUnique();
    auto it = m_indexesByColumnCache.find(idCol.GetId());

    int systemIndexCount = 0;

    if (it != m_indexesByColumnCache.end())
        {
        for (DbIndex const* index : it->second)
            {
            //user defined indexes and multi-col indexes are ignored as they are not cardinality driven indexes
            if (!index->IsAutoGenerated() || index->GetColumns().size() > 1)
                continue;

            if (!uniqueIndexExpected && index->GetIsUnique())
                {
                Issues().ReportV(
                    IssueSeverity::Error,
                    IssueCategory::BusinessProperties,
                    IssueType::ECDbIssue,
                    ECDbIssueId::ECDb_0219,
                    "The navigation property '%s.%s' implies that the foreign key column '%s.%s' must not be unique. But there is the unique index '%s' on the column.",
                    propMap.GetClassMap().GetClass().GetFullName(),
                    propMap.GetAccessString().c_str(),
                    table.GetName().c_str(),
                    idCol.GetName().c_str(),
                    index->GetName().c_str()
                );
                return ERROR;
                }

            systemIndexCount++;
            }
        }


    if (uniqueIndexExpected && systemIndexCount == 0)
        {
        Issues().ReportV(
            IssueSeverity::Error,
            IssueCategory::BusinessProperties,
            IssueType::ECDbIssue,
            ECDbIssueId::ECDb_0220,
            "The navigation property '%s.%s' implies that the foreign key column '%s.%s' is unique. But there is no unique index to enforce it.",
            propMap.GetClassMap().GetClass().GetFullName(),
            propMap.GetAccessString().c_str(),
            table.GetName().c_str(),
            idCol.GetName().c_str()
        );
        return ERROR;
        }

    return SUCCESS;
    }

END_BENTLEY_SQLITE_EC_NAMESPACE
