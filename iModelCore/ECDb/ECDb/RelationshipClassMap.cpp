/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include "ECDbPch.h"
#include <array>
USING_NAMESPACE_BENTLEY_EC

BEGIN_BENTLEY_SQLITE_EC_NAMESPACE

//************************ RelationshipClassMap **********************************
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
RelationshipClassMap::RelationshipClassMap(ECDb const& ecdb, TableSpaceSchemaManager const& manager, Type type, ECN::ECClassCR ecRelClass, MapStrategyExtendedInfo const& mapStrategy)
    : ClassMap(ecdb, manager, type, ecRelClass, mapStrategy), m_sourceConstraintMap( ecRelClass.GetRelationshipClassCP()->GetSource()), m_targetConstraintMap( ecRelClass.GetRelationshipClassCP()->GetTarget())
    {
    BeAssert(ecRelClass.IsRelationshipClass());
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
RelationshipConstraintMap const& RelationshipClassMap::GetConstraintMap(ECN::ECRelationshipEnd constraintEnd) const
    {
    return constraintEnd == ECRelationshipEnd_Source ? m_sourceConstraintMap : m_targetConstraintMap;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
RelationshipConstraintMap& RelationshipClassMap::GetConstraintMapR(ECN::ECRelationshipEnd constraintEnd)
    {
    return constraintEnd == ECRelationshipEnd_Source ? m_sourceConstraintMap : m_targetConstraintMap;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ConstraintECInstanceIdPropertyMap const* RelationshipClassMap::GetConstraintECInstanceIdPropMap(ECRelationshipEnd constraintEnd) const
    {
    if (constraintEnd == ECRelationshipEnd_Source)
        return GetSourceECInstanceIdPropMap();

    return GetTargetECInstanceIdPropMap();
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ConstraintECClassIdPropertyMap const* RelationshipClassMap::GetConstraintECClassIdPropMap(ECRelationshipEnd constraintEnd) const
    {
    if (constraintEnd == ECRelationshipEnd_Source)
        return GetSourceECClassIdPropMap();

    return GetTargetECClassIdPropMap();
    }




//************************ RelationshipClassEndTableMap **********************************
//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
RelationshipClassEndTableMap const* RelationshipClassEndTableMap::GetBaseClassMap(SchemaImportContext* ctx) const
    {
    if (!GetClass().HasBaseClasses())
        return nullptr;

    BeAssert(GetClass().GetBaseClasses().size() == 1);
    ECRelationshipClassCP relationshipClass = static_cast<ECRelationshipClassCP>(GetClass().GetBaseClasses().front());
    if (ClassMap const* classMap = GetSchemaManager().GetClassMap(*relationshipClass))
        return &classMap->GetAs<RelationshipClassEndTableMap>();

    BeAssert(false);
    return nullptr;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
ECN::ECRelationshipEnd RelationshipClassEndTableMap::GetReferencedEnd() const
    {
    return GetForeignEnd() == ECRelationshipEnd_Source ? ECRelationshipEnd_Target : ECRelationshipEnd_Source;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
ECN::ECRelationshipEnd RelationshipClassEndTableMap::GetForeignEnd() const
    {
    return GetMapStrategy().GetStrategy() == MapStrategy::ForeignKeyRelationshipInSourceTable ? ECRelationshipEnd_Source : ECRelationshipEnd_Target;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
ClassMappingStatus RelationshipClassEndTableMap::_Map(ClassMappingContext& ctx)
    {
    RelationshipClassEndTableMap const* baseClassMap = GetBaseClassMap(&ctx.GetImportCtx());
    if (baseClassMap != nullptr)
        return MapSubClass(*baseClassMap);

    //End table relationship is always mapped to virtual table.
    //we use nav properties to generate views dynamically
    if (SUCCESS != DbMappingManager::Tables::CreateVirtualTableForFkRelationship(ctx.GetImportCtx(), *this, ctx.GetClassMappingInfo()))
        return ClassMappingStatus::Error;

    if (SUCCESS != MapSystemColumns())
        return ClassMappingStatus::Error;
    
    DbTable* vtable = GetTables().front();
    {////////SourceECInstanceId
    DbColumn const* sourceIdCol = vtable->AddColumn(ECDBSYS_PROP_SourceECInstanceId, DbColumn::Type::Integer, DbColumn::Kind::Default, PersistenceType::Virtual);
    RefCountedPtr<ConstraintECInstanceIdPropertyMap> propMap = ConstraintECInstanceIdPropertyMap::CreateInstance(*this, ECRelationshipEnd_Source, {sourceIdCol});
    if (propMap == nullptr || sourceIdCol == nullptr)
        {
        BeAssert(false && "Failed to create SourceECInstanceId PropertyMap");
        return ClassMappingStatus::Error;
        }

    if (GetPropertyMapsR().Insert(propMap, 2) != SUCCESS)
        return ClassMappingStatus::Error;

    GetConstraintMapR(ECRelationshipEnd_Source).SetECInstanceIdPropMap(propMap.get());
    }/////////////////////////

    {////////SourceECClassId
    DbColumn const* sourceClassIdCol = vtable->AddColumn(ECDBSYS_PROP_SourceECClassId, DbColumn::Type::Integer, DbColumn::Kind::Default, PersistenceType::Virtual);
    RefCountedPtr<ConstraintECClassIdPropertyMap> propMap = ConstraintECClassIdPropertyMap::CreateInstance(*this, ECRelationshipEnd_Source, {sourceClassIdCol});
    if (propMap == nullptr || sourceClassIdCol == nullptr)
        {
        BeAssert(false && "Failed to create SourceECClassId PropertyMap");
        return ClassMappingStatus::Error;
        }

    if (GetPropertyMapsR().Insert(propMap, 3) != SUCCESS)
        return ClassMappingStatus::Error;

    GetConstraintMapR(ECRelationshipEnd_Source).SetECClassIdPropMap(propMap.get());
    }/////////////////////////

    {////////TargetECInstanceId
    DbColumn const* targetIdCol = vtable->AddColumn(ECDBSYS_PROP_TargetECInstanceId, DbColumn::Type::Integer, DbColumn::Kind::Default, PersistenceType::Virtual);
    RefCountedPtr<ConstraintECInstanceIdPropertyMap> propMap = ConstraintECInstanceIdPropertyMap::CreateInstance(*this, ECRelationshipEnd_Target, {targetIdCol});
    if (propMap == nullptr || targetIdCol == nullptr)
        {
        BeAssert(false && "Failed to create PropertyMap TargetECInstanceId");
        return ClassMappingStatus::Error;
        }

    if (GetPropertyMapsR().Insert(propMap, 4) != SUCCESS)
        return ClassMappingStatus::Error;

    GetConstraintMapR(ECRelationshipEnd_Target).SetECInstanceIdPropMap(propMap.get());
    }/////////////////////////

    {////////TargetECClassId
    DbColumn const* targetEClassIdCol = vtable->AddColumn(ECDBSYS_PROP_TargetECClassId, DbColumn::Type::Integer, DbColumn::Kind::Default, PersistenceType::Virtual);
    RefCountedPtr<ConstraintECClassIdPropertyMap> propMap = ConstraintECClassIdPropertyMap::CreateInstance(*this, ECRelationshipEnd_Target, {targetEClassIdCol});
    if (propMap == nullptr || targetEClassIdCol == nullptr)
        {
        BeAssert(false && "Failed to create PropertyMap TargetECClassId");
        return ClassMappingStatus::Error;
        }

    if (GetPropertyMapsR().Insert(propMap, 5) != SUCCESS)
        return ClassMappingStatus::Error;

    GetConstraintMapR(ECRelationshipEnd_Target).SetECClassIdPropMap(propMap.get());
    }/////////////////////////

    return ClassMappingStatus::Success;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
ClassMappingStatus RelationshipClassEndTableMap::MapSubClass(RelationshipClassEndTableMap const& baseRelClassMap)
    {
    //ECInstanceId property map
    SystemPropertyMap const* basePropMap = baseRelClassMap.GetECInstanceIdPropertyMap();
    if (basePropMap == nullptr)
        {
        BeAssert(false);
        return ClassMappingStatus::Error;
        }

    if (GetPropertyMapsR().Insert(PropertyMapCopier::CreateCopy(*basePropMap, *this)) != SUCCESS)
        return ClassMappingStatus::Error;

    //ECClassId property map
    SystemPropertyMap const* classIdPropertyMap = baseRelClassMap.GetECClassIdPropertyMap();
    if (classIdPropertyMap == nullptr)
        {
        BeAssert(false);
        return ClassMappingStatus::Error;
        }

    if (GetPropertyMapsR().Insert(PropertyMapCopier::CreateCopy(*classIdPropertyMap, *this)) != SUCCESS)
        return ClassMappingStatus::Error;


    //Source
    RelationshipConstraintMap const& baseSourceConstraintMap = baseRelClassMap.GetConstraintMap(ECRelationshipEnd::ECRelationshipEnd_Source);
    if (baseSourceConstraintMap.GetECInstanceIdPropMap() == nullptr ||
        baseSourceConstraintMap.GetECClassIdPropMap() == nullptr)
        {
        BeAssert(false);
        return ClassMappingStatus::Error;
        }

    RelationshipConstraintMap& sourceConstraintMap = GetConstraintMapR(ECRelationshipEnd::ECRelationshipEnd_Source);

    //Source ECInstanceId prop map
    RefCountedPtr<SystemPropertyMap> clonedConstraintInstanceId = PropertyMapCopier::CreateCopy(*baseSourceConstraintMap.GetECInstanceIdPropMap(), *this);
    if (clonedConstraintInstanceId == nullptr)
        return ClassMappingStatus::Error;

    if (GetPropertyMapsR().Insert(clonedConstraintInstanceId) != SUCCESS)
        return ClassMappingStatus::Error;

    sourceConstraintMap.SetECInstanceIdPropMap(&clonedConstraintInstanceId->GetAs<ConstraintECInstanceIdPropertyMap>());

    GetTablesPropertyMapVisitor tableDisp;
    clonedConstraintInstanceId->AcceptVisitor(tableDisp);
    for (DbTable const* table : tableDisp.GetTables())
        {
        AddTable(*const_cast<DbTable *>(table));
        }

    //Source ECClassId prop map
    RefCountedPtr<SystemPropertyMap> clonedConstraintClassId = PropertyMapCopier::CreateCopy(*baseSourceConstraintMap.GetECClassIdPropMap(), *this);
    if (clonedConstraintClassId == nullptr)
        return ClassMappingStatus::Error;

    if (GetPropertyMapsR().Insert(clonedConstraintClassId) != SUCCESS)
        return ClassMappingStatus::Error;

    sourceConstraintMap.SetECClassIdPropMap(&clonedConstraintClassId->GetAs<ConstraintECClassIdPropertyMap>());

    //Target
    RelationshipConstraintMap const& baseTargetEndConstraintMap = baseRelClassMap.GetConstraintMap(ECRelationshipEnd::ECRelationshipEnd_Target);
    if (baseTargetEndConstraintMap.GetECInstanceIdPropMap() == nullptr ||
        baseTargetEndConstraintMap.GetECClassIdPropMap() == nullptr)
        {
        BeAssert(false);
        return ClassMappingStatus::Error;
        }

    RelationshipConstraintMap& targetEndConstraintMap = GetConstraintMapR(ECRelationshipEnd::ECRelationshipEnd_Target);

    //Target ECInstanceId prop map
    clonedConstraintInstanceId = PropertyMapCopier::CreateCopy(*baseTargetEndConstraintMap.GetECInstanceIdPropMap(), *this);
    if (clonedConstraintInstanceId == nullptr)
        return ClassMappingStatus::Error;

    if (GetPropertyMapsR().Insert(clonedConstraintInstanceId) != SUCCESS)
        return ClassMappingStatus::Error;

    targetEndConstraintMap.SetECInstanceIdPropMap(&clonedConstraintInstanceId->GetAs<ConstraintECInstanceIdPropertyMap>());

    //Target ECClassId prop map
    clonedConstraintClassId = PropertyMapCopier::CreateCopy(*baseTargetEndConstraintMap.GetECClassIdPropMap(), *this);
    if (clonedConstraintClassId == nullptr)
        return ClassMappingStatus::Error;
    if (GetPropertyMapsR().Insert(clonedConstraintClassId) != SUCCESS)
        return ClassMappingStatus::Error;

    targetEndConstraintMap.SetECClassIdPropMap(&clonedConstraintClassId->GetAs<ConstraintECClassIdPropertyMap>());

    return ClassMappingStatus::Success;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
BentleyStatus RelationshipClassEndTableMap::_Load(ClassMapLoadContext& ctx, DbClassMapLoadContext const& mapInfo)
    {
    if (SUCCESS != ClassMap::_Load(ctx, mapInfo))
        return ERROR;

    //SourceECInstanceId
    std::vector<DbColumn const*> const* mapColumns = mapInfo.FindColumnByAccessString(ECDBSYS_PROP_SourceECInstanceId);
    if (mapColumns == nullptr)
        {
        BeAssert(false);
        return ERROR;
        }

    RefCountedPtr<ConstraintECInstanceIdPropertyMap> sourceECInstanceIdPropMap = ConstraintECInstanceIdPropertyMap::CreateInstance(*this, ECRelationshipEnd_Source, *mapColumns);
    if (sourceECInstanceIdPropMap == nullptr)
        {
        BeAssert(false);
        return ERROR;
        }

    if (GetPropertyMapsR().Insert(sourceECInstanceIdPropMap) != SUCCESS)
        return ERROR;

    m_sourceConstraintMap.SetECInstanceIdPropMap(sourceECInstanceIdPropMap.get());

    //SourceECClassId
    mapColumns = mapInfo.FindColumnByAccessString(ECDBSYS_PROP_SourceECClassId);
    if (mapColumns == nullptr)
        {
        BeAssert(false);
        return ERROR;
        }

    RefCountedPtr<ConstraintECClassIdPropertyMap> sourceClassIdPropMap = ConstraintECClassIdPropertyMap::CreateInstance(*this, ECRelationshipEnd_Source, *mapColumns);
    if (sourceClassIdPropMap == nullptr)
        {
        BeAssert(false);
        return ERROR;
        }

    if (GetPropertyMapsR().Insert(sourceClassIdPropMap) != SUCCESS)
        return ERROR;

    m_sourceConstraintMap.SetECClassIdPropMap(sourceClassIdPropMap.get());

    //TargetECInstanceId
    mapColumns = mapInfo.FindColumnByAccessString(ECDBSYS_PROP_TargetECInstanceId);
    if (mapColumns == nullptr)
        {
        BeAssert(false);
        return ERROR;
        }

    RefCountedPtr<ConstraintECInstanceIdPropertyMap> targetECInstanceIdPropMap = ConstraintECInstanceIdPropertyMap::CreateInstance(*this, ECRelationshipEnd_Target, *mapColumns);
    if (targetECInstanceIdPropMap == nullptr)
        {
        BeAssert(false);
        return ERROR;
        }

    if (GetPropertyMapsR().Insert(targetECInstanceIdPropMap) != SUCCESS)
        return ERROR;

    m_targetConstraintMap.SetECInstanceIdPropMap(targetECInstanceIdPropMap.get());

    //TargetECClassId
    mapColumns = mapInfo.FindColumnByAccessString(ECDBSYS_PROP_TargetECClassId);
    if (mapColumns == nullptr)
        {
        BeAssert(false);
        return ERROR;
        }

    RefCountedPtr<ConstraintECClassIdPropertyMap> targetClassIdPropMap = ConstraintECClassIdPropertyMap::CreateInstance(*this, ECRelationshipEnd_Target, *mapColumns);
    if (targetClassIdPropMap == nullptr)
        {
        BeAssert(false);
        return ERROR;
        }

    if (GetPropertyMapsR().Insert(targetClassIdPropMap) != SUCCESS)
        return ERROR;

    m_targetConstraintMap.SetECClassIdPropMap(targetClassIdPropMap.get());
    return SUCCESS;
    }

//******************************************************************************************************
// ForeignKeyPartitionView
//******************************************************************************************************

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ForeignKeyPartitionView::ForeignKeyPartitionView(TableSpaceSchemaManager const& manager, ECN::ECRelationshipClassCR relationship, MapStrategy mapStrategy)
    :m_schemaManager(manager), m_relationshipClass(relationship), m_mapStrategy(mapStrategy)
    {
    BeAssert(m_mapStrategy == MapStrategy::ForeignKeyRelationshipInSourceTable ||
             m_mapStrategy == MapStrategy::ForeignKeyRelationshipInTargetTable);
    }


//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
//static
std::unique_ptr<ForeignKeyPartitionView> ForeignKeyPartitionView::CreateReadonly(TableSpaceSchemaManager const& schemaManager, ECN::ECRelationshipClassCR relationship)
    {
    MapStrategy mapStrategy;
    if (GetMapStrategy(mapStrategy, schemaManager, relationship) != SUCCESS)
        return nullptr;

    BeAssert(mapStrategy == MapStrategy::ForeignKeyRelationshipInSourceTable ||
             mapStrategy == MapStrategy::ForeignKeyRelationshipInTargetTable);

    return Create(schemaManager, relationship, mapStrategy, true);
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
//static
std::unique_ptr<ForeignKeyPartitionView> ForeignKeyPartitionView::Create(TableSpaceSchemaManager const& schemaManager, ECN::ECRelationshipClassCR relationship, MapStrategy mapStrategy)
    {
    MapStrategy persistedMapStrategy;
    if (GetMapStrategy(persistedMapStrategy, schemaManager, relationship) == SUCCESS)
        {
        BeAssert(mapStrategy == persistedMapStrategy);
        if (mapStrategy != persistedMapStrategy)
            return nullptr;
        }

    return Create(schemaManager, relationship, mapStrategy, false);
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
//static
std::unique_ptr<ForeignKeyPartitionView> ForeignKeyPartitionView::Create(TableSpaceSchemaManager const& schemaManager, ECN::ECRelationshipClassCR relationship, MapStrategy mapStrategy, bool readonly)
    {
    // Following code modify state of schemaManager.GetDbSchema(). DbSchema hold not mutex.
    BeMutexHolder lock(schemaManager.GetECDb().GetImpl().GetMutex());

    Utf8CP tableSpace = schemaManager.GetTableSpace().GetName().c_str();
    ECClassId const rootRelClassId = GetRootClass(relationship).GetId();

    // Fast path: aggregate per (Property, PropertyPath, Column) first so single-partition
    // relationships (the common case, including large Element-level hierarchies) return only a
    // handful of rows and avoid collecting per-class mapped IDs or running a per-class GROUP BY.
    Utf8String summarySql;
    summarySql.Sprintf(
        "WITH ColCounts AS ("
        "  SELECT P.Id AS PropId, PP.Id AS PropPathId, PM.ColumnId, "
        "         COUNT(*) AS RowCount, MIN(PM.ClassId) AS MinClassId, MAX(PM.ClassId) AS MaxClassId "
        "  FROM [%s].ec_Property P "
        "  INNER JOIN [%s].ec_PropertyPath PP ON PP.RootPropertyId = P.Id "
        "  INNER JOIN [%s].ec_PropertyMap PM ON PM.PropertyPathId = PP.Id "
        "  WHERE P.NavigationRelationshipClassId = ?1 "
        "  GROUP BY P.Id, PP.Id, PM.ColumnId"
        ") "
        "SELECT CC.PropId, "
        "       CASE SUBSTR(PP.AccessString, INSTR(PP.AccessString, '.') + 1) "
        "         WHEN 'Id' THEN 1 "
        "         WHEN 'RelECClassId' THEN 2 "
        "         ELSE 3 "
        "       END AS Kind, "
        "       T.Name, C.Name, CC.RowCount, CC.MinClassId, CC.MaxClassId "
        "FROM ColCounts CC "
        "INNER JOIN [%s].ec_PropertyPath PP ON PP.Id = CC.PropPathId "
        "INNER JOIN [%s].ec_Column C ON C.Id = CC.ColumnId "
        "INNER JOIN [%s].ec_Table T ON T.Id = C.TableId "
        "ORDER BY T.Id, CC.PropId, Kind, C.Id",
        tableSpace, tableSpace, tableSpace, tableSpace, tableSpace, tableSpace);

    CachedStatementPtr summaryStmt = schemaManager.GetECDb().GetImpl().GetCachedSqliteStatement(summarySql.c_str());
    if (summaryStmt == nullptr || BE_SQLITE_OK != summaryStmt->BindId(1, rootRelClassId))
        {
        BeAssert(false);
        return nullptr;
        }

    struct PropTableSummary
        {
        bvector<DbColumn const*> m_idCols;
        bvector<DbColumn const*> m_relCols;
        int64_t m_idRowCount = 0;
        int64_t m_relRowCount = 0;
        int64_t m_idMinClassId = 0;
        int64_t m_idMaxClassId = 0;
        int64_t m_relMinClassId = 0;
        int64_t m_relMaxClassId = 0;
        };

    bvector<bpair<ECPropertyId, DbTable const*>> groupOrder;
    bmap<bpair<ECPropertyId, DbTable const*>, PropTableSummary> groups;
    while (summaryStmt->Step() == BE_SQLITE_ROW)
        {
        int const kind = summaryStmt->GetValueInt(1);
        if (kind != 1 && kind != 2)
            return nullptr;

        DbTable const* table = schemaManager.GetDbSchema().FindTable(summaryStmt->GetValueText(2));
        if (table == nullptr)
            return nullptr;

        DbColumn const* col = table->FindColumn(summaryStmt->GetValueText(3));
        if (col == nullptr)
            return nullptr;

        ECPropertyId const propId = summaryStmt->GetValueId<ECPropertyId>(0);
        int64_t const rowCount = summaryStmt->GetValueInt64(4);
        int64_t const minClassId = summaryStmt->GetValueInt64(5);
        int64_t const maxClassId = summaryStmt->GetValueInt64(6);

        auto const key = std::make_pair(propId, table);
        auto it = groups.find(key);
        if (it == groups.end())
            {
            groupOrder.push_back(key);
            it = groups.emplace(key, PropTableSummary()).first;
            }

        PropTableSummary& group = it->second;
        if (kind == 1)
            {
            group.m_idCols.push_back(col);
            group.m_idRowCount += rowCount;
            group.m_idMinClassId = minClassId;
            group.m_idMaxClassId = maxClassId;
            }
        else
            {
            group.m_relCols.push_back(col);
            group.m_relRowCount += rowCount;
            group.m_relMinClassId = minClassId;
            group.m_relMaxClassId = maxClassId;
            }
        }

    bool needsPerClassLoad = false;
    for (auto const& key : groupOrder)
        {
        PropTableSummary const& group = groups[key];
        if (group.m_idCols.empty() || group.m_relCols.empty() || group.m_idRowCount != group.m_relRowCount)
            return nullptr;

        if (group.m_idCols.size() > 1 || group.m_relCols.size() > 1)
            {
            needsPerClassLoad = true;
            }
        else if (group.m_idMinClassId != group.m_relMinClassId || group.m_idMaxClassId != group.m_relMaxClassId)
            {
            return nullptr;
            }
        }

    std::unique_ptr<ForeignKeyPartitionView> partitionView(new ForeignKeyPartitionView(schemaManager, relationship, mapStrategy));
    if (!needsPerClassLoad)
        {
        bmap<bpair<DbColumn const*, DbColumn const*>, Partition*> partitionsByCols;
        for (auto const& key : groupOrder)
            {
            PropTableSummary const& group = groups[key];
            DbColumn const* refIdCol = group.m_idCols.front();
            DbColumn const* refRelECClassIdCol = group.m_relCols.front();
            auto const colKey = std::make_pair(refIdCol, refRelECClassIdCol);
            if (partitionsByCols.find(colKey) != partitionsByCols.end())
                continue;

            std::unique_ptr<Partition> partition = Partition::Create(*partitionView, *refIdCol, *refRelECClassIdCol);
            if (partition == nullptr)
                return nullptr;

            partition->MarkPersisted();
            Partition* partitionPtr = partition.get();
            if (partitionView->Insert(std::move(partition)) != SUCCESS)
                return nullptr;

            partitionsByCols[colKey] = partitionPtr;
            }

        if (partitionView->UpdateFromECClassIdColumn() != SUCCESS)
            return nullptr;

        // Mapped class IDs are only needed when multiple physical concrete partitions overlap in
        // the same table hierarchy (e.g., primary + overflow split or multiple properties on one table).
        if (readonly && partitionView->m_partitions.size() > 1)
            {
            for (std::unique_ptr<Partition> const& partition : partitionView->m_partitions)
                {
                if (partitionView->HasOverlappingPartition(*partition, true, true))
                    {
                    needsPerClassLoad = true;
                    break;
                    }
                }
            }
        }

    if (needsPerClassLoad)
        {
        partitionView.reset(new ForeignKeyPartitionView(schemaManager, relationship, mapStrategy));
        Utf8String detailedSql;
        detailedSql.Sprintf(
            "WITH PropPaths AS ("
            "  SELECT P.Id AS PropId, PP.Id AS PropPathId, "
            "         CASE SUBSTR(PP.AccessString, INSTR(PP.AccessString, '.') + 1) "
            "           WHEN 'Id' THEN 1 "
            "           WHEN 'RelECClassId' THEN 2 "
            "           ELSE 3 "
            "         END AS Kind "
            "  FROM [%s].ec_Property P "
            "  INNER JOIN [%s].ec_PropertyPath PP ON PP.RootPropertyId = P.Id "
            "  WHERE P.NavigationRelationshipClassId = ?1"
            "), "
            "ClassPartitions AS ("
            "  SELECT PP.PropId, PM.ClassId, "
            "         MAX(CASE WHEN PP.Kind = 1 THEN PM.ColumnId END) AS IdColId, "
            "         MAX(CASE WHEN PP.Kind = 2 THEN PM.ColumnId END) AS RelColId, "
            "         COUNT(DISTINCT CASE WHEN PP.Kind = 1 THEN PM.ColumnId END) AS IdColCount, "
            "         COUNT(DISTINCT CASE WHEN PP.Kind = 2 THEN PM.ColumnId END) AS RelColCount, "
            "         SUM(CASE WHEN PP.Kind = 3 THEN 1 ELSE 0 END) AS UnknownCount "
            "  FROM PropPaths PP "
            "  INNER JOIN [%s].ec_PropertyMap PM ON PM.PropertyPathId = PP.PropPathId "
            "  GROUP BY PP.PropId, PM.ClassId"
            ") "
            "SELECT T1.Name, C1.Name, T2.Name, C2.Name, "
            "       CP.ClassId, CP.IdColCount, CP.RelColCount, CP.UnknownCount "
            "FROM ClassPartitions CP "
            "LEFT JOIN [%s].ec_Column C1 ON C1.Id = CP.IdColId "
            "LEFT JOIN [%s].ec_Table T1 ON T1.Id = C1.TableId "
            "LEFT JOIN [%s].ec_Column C2 ON C2.Id = CP.RelColId "
            "LEFT JOIN [%s].ec_Table T2 ON T2.Id = C2.TableId "
            "ORDER BY T1.Id, C1.Id, C2.Id",
            tableSpace, tableSpace, tableSpace, tableSpace, tableSpace, tableSpace, tableSpace);

        CachedStatementPtr stmt = schemaManager.GetECDb().GetImpl().GetCachedSqliteStatement(detailedSql.c_str());
        if (stmt == nullptr || BE_SQLITE_OK != stmt->BindId(1, rootRelClassId))
            {
            BeAssert(false);
            return nullptr;
            }

        bmap<bpair<DbColumn const*, DbColumn const*>, Partition*> partitionsByCols;
        while (stmt->Step() == BE_SQLITE_ROW)
            {
            if (stmt->GetValueInt(5) != 1 || stmt->GetValueInt(6) != 1 || stmt->GetValueInt(7) != 0)
                return nullptr;

            if (stmt->IsColumnNull(0) || stmt->IsColumnNull(1) || stmt->IsColumnNull(2) || stmt->IsColumnNull(3))
                return nullptr;

            Utf8CP tableName = stmt->GetValueText(0);
            DbTable const* table = schemaManager.GetDbSchema().FindTable(tableName);
            if (table == nullptr)
                return nullptr;

            DbColumn const* refIdCol = table->FindColumn(stmt->GetValueText(1));
            if (refIdCol == nullptr)
                return nullptr;

            Utf8CP relECClassIdTableName = stmt->GetValueText(2);
            if (!table->GetName().EqualsIAscii(relECClassIdTableName))
                return nullptr;

            DbColumn const* refRelECClassIdCol = table->FindColumn(stmt->GetValueText(3));
            if (refRelECClassIdCol == nullptr)
                return nullptr;

            ECClassId const mappedClassId = stmt->GetValueId<ECClassId>(4);
            bpair<DbColumn const*, DbColumn const*> const key(refIdCol, refRelECClassIdCol);
            Partition* partitionPtr = nullptr;
            auto const it = partitionsByCols.find(key);
            if (it == partitionsByCols.end())
                {
                std::unique_ptr<Partition> partition = Partition::Create(*partitionView, *refIdCol, *refRelECClassIdCol);
                if (partition == nullptr)
                    return nullptr;

                partition->MarkPersisted();
                partitionPtr = partition.get();
                if (partitionView->Insert(std::move(partition)) != SUCCESS)
                    return nullptr;

                partitionsByCols[key] = partitionPtr;
                }
            else
                {
                partitionPtr = it->second;
                }

            partitionPtr->AddMappedClassId(mappedClassId);
            }

        if (partitionView->UpdateFromECClassIdColumn() != SUCCESS)
            return nullptr;
        }

    CachedStatementPtr navClassStmt = schemaManager.GetECDb().GetImpl().GetCachedSqliteStatement(Utf8PrintfString(
        "WITH ColPaths AS ("
        "  SELECT DISTINCT PropertyPathId FROM [%s].ec_PropertyMap WHERE ColumnId=?1"
        ") "
        "SELECT DISTINCT P.NavigationRelationshipClassId, P.ClassId "
        "FROM ColPaths CP "
        "JOIN [%s].ec_PropertyPath PP ON PP.Id=CP.PropertyPathId "
        "JOIN [%s].ec_Property P ON P.Id=PP.RootPropertyId "
        "WHERE P.NavigationRelationshipClassId IS NOT NULL "
        "AND SUBSTR(PP.AccessString, INSTR(PP.AccessString, '.') + 1)='Id'",
        tableSpace, tableSpace, tableSpace).c_str());
    if (navClassStmt != nullptr)
        {
        for (std::unique_ptr<Partition> const& partition : partitionView->m_partitions)
            {
            navClassStmt->Reset();
            navClassStmt->ClearBindings();
            navClassStmt->BindId(1, partition->GetNavigationColumns().GetIdColumn().GetId());
            while (navClassStmt->Step() == BE_SQLITE_ROW)
                partition->AddNavigationProperty(navClassStmt->GetValueId<ECClassId>(0), navClassStmt->GetValueId<ECClassId>(1));
            }
        }

    partitionView->m_readonly = readonly;
    return partitionView;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
//static
BentleyStatus ForeignKeyPartitionView::GetMapStrategy(MapStrategy& mapStrategy, TableSpaceSchemaManager const& schemaManager, ECN::ECRelationshipClassCR rel)
    {
    CachedStatementPtr stmt = schemaManager.GetECDb().GetImpl().GetCachedSqliteStatement(Utf8PrintfString("SELECT MapStrategy FROM [%s]." TABLE_ClassMap " WHERE ClassId=?",
                                                                                                          schemaManager.GetTableSpace().GetName().c_str()).c_str());
    stmt->BindId(1, rel.GetId());
    if (stmt->Step() == BE_SQLITE_DONE)
        return ERROR;

    mapStrategy = Enum::FromInt<MapStrategy>(stmt->GetValueInt(0));
    return SUCCESS;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ECN::ECRelationshipClassCR ForeignKeyPartitionView::GetRootClass(ECN::ECRelationshipClassCR ecRelationshipClass)
    {
    if (!ecRelationshipClass.HasBaseClasses())
        return ecRelationshipClass;

    BeAssert(ecRelationshipClass.GetBaseClasses().size() == 1 && ecRelationshipClass.GetBaseClasses().front()->GetRelationshipClassCP() != nullptr);
    return GetRootClass(*ecRelationshipClass.GetBaseClasses().front()->GetRelationshipClassCP());
    }


//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
std::vector<ForeignKeyPartitionView::Partition const*> ForeignKeyPartitionView::GetPartitions(bool onlyPhysical, bool onlyConcrete) const
    {
    std::vector<Partition const*> result;
    for (std::unique_ptr<Partition> const& partition : m_partitions)
        {
        if (onlyPhysical && !partition->IsPhysical())
            continue;

        if (onlyConcrete && !partition->IsConcrete())
            continue;

        result.push_back(partition.get());
        }

    return result;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
std::vector<ForeignKeyPartitionView::Partition const*> ForeignKeyPartitionView::GetPartitions(DbTable const& table, bool onlyPhysical, bool onlyConcrete) const
    {
    std::vector<Partition const*> result;
    for (Partition const* partition : GetPartitions(onlyPhysical, onlyConcrete))
        {
        if (partition->GetECInstanceIdColumn().GetTable() == table)
            result.push_back(partition);
        }

    return result;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
bool ForeignKeyPartitionView::HasOverlappingPartition(Partition const& partition, bool onlyPhysical, bool onlyConcrete) const
    {
    auto isSameOrAncestor = [](DbTable const& candidateAncestor, DbTable const& table) -> bool
        {
        for (DbTable::LinkNode const* node = &table.GetLinkNode(); node != nullptr; node = node->GetParent())
            {
            if (&node->GetTable() == &candidateAncestor)
                return true;
            }
        return false;
        };

    DbTable const& partTable = partition.GetTable();
    for (Partition const* other : GetPartitions(onlyPhysical, onlyConcrete))
        {
        if (other == &partition)
            continue;

        DbTable const& otherTable = other->GetTable();
        if (isSameOrAncestor(partTable, otherTable) || isSameOrAncestor(otherTable, partTable))
            return true;
        }

    return false;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
BentleyStatus ForeignKeyPartitionView::UpdateFromECClassIdColumn()
    {
    BeAssert(Readonly() == false);
    if (Readonly())
        return ERROR;

    DbColumn const* fromECClassIdColumn;
    if (TryGetFromECClassIdColumn(fromECClassIdColumn) != SUCCESS)
        return ERROR;

    for (std::unique_ptr<Partition> const& partition : m_partitions)
        partition->SetFromECClassIdColumn(fromECClassIdColumn);

    return SUCCESS;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
bool ForeignKeyPartitionView::Contains(ForeignKeyPartitionView::Partition const& partition) const
    {
    for (std::unique_ptr<Partition> const& existingPartition : m_partitions)
        if (partition.GetHashCode() == existingPartition->GetHashCode())
            return true;

    return false;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ForeignKeyPartitionView::Partition const* ForeignKeyPartitionView::FindCompatiblePartiton(NavigationPropertyMap const& navigationPropertyMap, SchemaImportContext& ctx) const
    {
    ECN::NavigationECPropertyCR navProp = static_cast<ECN::NavigationECPropertyCR>(navigationPropertyMap.GetProperty());
    bool const hasFreedColumns = ctx.RemapManager().HasFreedColumns();
    for (std::unique_ptr<Partition> const& partition : m_partitions)
        {
        const ClassMap& navClassMap = navigationPropertyMap.GetClassMap();
        const DbTable& partitionTable = partition->GetECInstanceIdColumn().GetTable();
        NavigationInfo navColumns = partition->GetNavigationColumns();
        if (navClassMap.GetColumnFactory().IsColumnInUse(navColumns.GetIdColumn()))
            continue;

        if (navClassMap.GetColumnFactory().IsColumnInUse(navColumns.GetRelECClassIdColumn()))
            continue;

        if (hasFreedColumns)
            {
            if (ctx.RemapManager().IsColumnFreed(navColumns.GetIdColumn()) &&
                !navClassMap.GetColumnFactory().IsColumnOfBaseClassProperty(navigationPropertyMap.GetAccessString() + "." ECDBSYS_PROP_NavPropId, navColumns.GetIdColumn()))
                continue;

            if (navColumns.GetRelECClassIdColumn().GetPersistenceType() == PersistenceType::Physical &&
                ctx.RemapManager().IsColumnFreed(navColumns.GetRelECClassIdColumn()) &&
                !navClassMap.GetColumnFactory().IsColumnOfBaseClassProperty(navigationPropertyMap.GetAccessString() + "." ECDBSYS_PROP_NavPropRelECClassId, navColumns.GetRelECClassIdColumn()))
                continue;
            }

        if (navClassMap.GetColumnFactory().IsColumnUsedByAnyDerivedClassForOtherProperty(navColumns.GetIdColumn(), navProp, ctx))
            continue;

        if (navColumns.GetRelECClassIdColumn().GetPersistenceType() == PersistenceType::Physical &&
            navClassMap.GetColumnFactory().IsColumnUsedByAnyDerivedClassForOtherProperty(navColumns.GetRelECClassIdColumn(), navProp, ctx))
            continue;

        if (!navClassMap.IsMappedTo(partitionTable))
            {
            if (navClassMap.GetOverflowTable() == nullptr && partitionTable.GetType() == DbTable::Type::Overflow)
                {
                const DbTable::LinkNode* linkNode = navClassMap.GetJoinedOrPrimaryTable().GetLinkNode().FindOverflowTable();
                if (linkNode && &linkNode->GetTable() == &partitionTable)
                    {
                    if (const_cast<ClassMap&>(navClassMap).SetOverflowTable(linkNode->GetTableR()) != SUCCESS)
                        {
                        BeAssert(false && "SetOverflowTable() failed");
                        return nullptr;
                        }

                    return partition.get();
                    }
                }

            continue;
            }

        return partition.get();
        }

    return nullptr;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
BentleyStatus ForeignKeyPartitionView::Insert(std::unique_ptr<Partition> partition)
    {
    BeAssert(Readonly() == false);
    if (Readonly())
        return ERROR;

    BeAssert(partition != nullptr);
    if (partition == nullptr)
        return ERROR;

    const bool contains = Contains(*partition);
    BeAssert(contains == false);
    if (contains)
        return ERROR;

    m_partitions.push_back(std::move(partition));
    if (m_updateFromECClassIdColumnOnInsert)
        return UpdateFromECClassIdColumn();

    return SUCCESS;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
BentleyStatus ForeignKeyPartitionView::TryGetFromECClassIdColumn(DbColumn const*& column) const
    {
    DbTable const* otherEndTable = nullptr;
    if (SUCCESS != TryGetOtherEndTable(otherEndTable, m_schemaManager, m_relationshipClass, m_mapStrategy))
        return ERROR;

    column = otherEndTable != nullptr ? otherEndTable->FindFirst(DbColumn::Kind::ECClassId) : nullptr;
    return SUCCESS;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
//static
BentleyStatus ForeignKeyPartitionView::TryGetOtherEndTable(DbTable const*& otherEndTable, TableSpaceSchemaManager const& schemaManager, ECRelationshipClassCR relationshipClass, MapStrategy strategy)
    {
    if (strategy != MapStrategy::ForeignKeyRelationshipInSourceTable &&
        strategy != MapStrategy::ForeignKeyRelationshipInTargetTable)
        {
        BeAssert(false && " May only call this for end table relationships");
        return ERROR;
        }

    ECRelationshipConstraintCR otherEndConstraint = ECRelationshipEnd::ECRelationshipEnd_Source ? relationshipClass.GetSource() : relationshipClass.GetTarget();

    Utf8CP tableSpace = schemaManager.GetTableSpace().GetName().c_str();
    Utf8String sql = otherEndConstraint.GetIsPolymorphic() ?
        Utf8PrintfString("SELECT DISTINCT CHT.TableId FROM [%s].ec_RelationshipConstraintClass RCC "
        "INNER JOIN [%s].ec_RelationshipConstraint RC ON RC.Id=RCC.ConstraintId "
        "INNER JOIN [%s].ec_Table T ON T.Id=CHT.TableId "
        "INNER JOIN [%s].ec_cache_ClassHierarchy CH ON CH.BaseClassId=RCC.ClassId "
        "INNER JOIN [%s].ec_cache_ClassHasTables CHT ON CHT.ClassId=CH.ClassId "
        "WHERE  RC.RelationshipClassId = ?  AND RC.RelationshipEnd=? AND T.Type!=" SQLVAL_DbTable_Type_Joined " AND T.Type!=" SQLVAL_DbTable_Type_Overflow,
                         tableSpace, tableSpace, tableSpace, tableSpace, tableSpace)
        : Utf8PrintfString("SELECT DISTINCT CHT.TableId FROM [%s].ec_RelationshipConstraintClass RCC "
        "INNER JOIN [%s].ec_RelationshipConstraint RC ON RC.Id=RCC.ConstraintId "
        "INNER JOIN [%s].ec_Table T ON T.Id=CHT.TableId "
        "INNER JOIN [%s].ec_cache_ClassHasTables CHT ON CHT.ClassId=RCC.ClassId "
        "WHERE  RC.RelationshipClassId=? AND RC.RelationshipEnd=? AND T.Type!=" SQLVAL_DbTable_Type_Joined " AND T.Type!=" SQLVAL_DbTable_Type_Overflow,
                    tableSpace, tableSpace, tableSpace, tableSpace);

    CachedStatementPtr stmt = schemaManager.GetECDb().GetImpl().GetCachedSqliteStatement(sql.c_str());
    if (stmt == nullptr)
        {
        BeAssert(false);
        return ERROR;
        }

    stmt->BindId(1, GetRootClass(relationshipClass).GetId());
    const ECRelationshipEnd otherEnd = strategy == MapStrategy::ForeignKeyRelationshipInSourceTable ? ECRelationshipEnd::ECRelationshipEnd_Target : ECRelationshipEnd::ECRelationshipEnd_Source;
    stmt->BindInt(2, Enum::ToInt(otherEnd));

    std::vector<DbTable const*> list;
    std::vector<DbTable const*> nvlist;
    while (stmt->Step() == BE_SQLITE_ROW)
        {
        if (DbTable const* table = schemaManager.GetDbSchema().FindTable(stmt->GetValueId<DbTableId>(0)))
            {
            list.push_back(table);
            if (table->GetType() != DbTable::Type::Virtual)
                nvlist.push_back(table);
            }
        else
            {
            BeAssert(false);
            return ERROR;
            }
        }

    if (!nvlist.empty())
        {
        if (nvlist.size() > 1)
            return ERROR;

        otherEndTable = nvlist[0];
        return SUCCESS;
        }

    if (list.size() > 1)
        return ERROR;

    if (list.empty())
        otherEndTable = nullptr;
    else
        otherEndTable = list[0];

    return SUCCESS;
    }

//******************************************************************************************************
// ForeignKeyPartitionView::Partition
//******************************************************************************************************
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void ForeignKeyPartitionView::Partition::SetFromECClassIdColumn(DbColumn const* column)
    {
    SetColumn(m_fkInfo.GetPersistedEnd() == PersistedEnd::TargetTable ? ColumnId::SourceECClassId : ColumnId::TargetECClassId, column);
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
bool ForeignKeyPartitionView::Partition::IsConcrete() const
    {
    for (DbColumn const* col : m_cols)
        {
        if (!col)
            return false;
        }

    return true;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
bool ForeignKeyPartitionView::Partition::IsPhysical() const { return GetECInstanceIdColumn().GetTable().GetType() != DbTable::Type::Virtual; }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
uint64_t ForeignKeyPartitionView::Partition::QuickHash64(Utf8CP str, uint64_t mix)
    {
    const uint64_t mulp = 2654435789;
    mix ^= 104395301;
    while (*str)
        mix += (*str++ * mulp) ^ (mix >> 23);

    return mix ^ (mix << 37);
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
DbColumn const* ForeignKeyPartitionView::Partition::GetColumn(ColumnId columnId) const { return m_cols[(int) columnId]; }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
BentleyStatus ForeignKeyPartitionView::Partition::SetColumn(ColumnId columnId, DbColumn const* column)
    {
    m_cols[(int) columnId] = column;
    UpdateHash();
    return SUCCESS;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void ForeignKeyPartitionView::Partition::UpdateHash()
    {
    m_hashCode = 0;
    for (DbColumn const* col : m_cols)
        {
        if (col != nullptr)
            {
            m_hashCode = QuickHash64(col->GetTable().GetName().c_str(), m_hashCode);
            m_hashCode = QuickHash64(col->GetName().c_str(), m_hashCode);
            }
        }
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ForeignKeyPartitionView::Partition::Partition(ForeignKeyPartitionView const& fkInfo) : m_fkInfo(fkInfo), m_cols() {}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void ForeignKeyPartitionView::Partition::AddNavigationProperty(ECN::ECClassId relationshipClassId, ECN::ECClassId declaringClassId)
    {
    auto const descriptor = std::make_pair(relationshipClassId, declaringClassId);
    if (std::find(m_navigationProperties.begin(), m_navigationProperties.end(), descriptor) == m_navigationProperties.end())
        m_navigationProperties.push_back(descriptor);
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void ForeignKeyPartitionView::Partition::AddMappedClassId(ECN::ECClassId classId)
    {
    if (classId.IsValid())
        m_mappedClassIds.insert(classId);
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
bool ForeignKeyPartitionView::Partition::TryGetNavigationFallback(ECN::ECClassId& relationshipClassId, bvector<ECN::ECClassId>& declaringClassIds,
                                                                  ECRelationshipClassCR queriedRelationship, bool polymorphic) const
    {
    relationshipClassId = ECN::ECClassId();
    declaringClassIds.clear();

    for (auto const& descriptor : m_navigationProperties)
        {
        ECClassCP declaredClass = m_fkInfo.m_schemaManager.GetClass(descriptor.first);
        ECRelationshipClassCP declaredRelationship = declaredClass == nullptr ? nullptr : declaredClass->GetRelationshipClassCP();
        bool const qualifies = declaredRelationship != nullptr &&
            (polymorphic ? declaredRelationship->Is(&queriedRelationship) : descriptor.first == queriedRelationship.GetId());
        if (!qualifies)
            continue;

        if (relationshipClassId.IsValid() && relationshipClassId != descriptor.first)
            return false;

        relationshipClassId = descriptor.first;
        if (std::find(declaringClassIds.begin(), declaringClassIds.end(), descriptor.second) == declaringClassIds.end())
            declaringClassIds.push_back(descriptor.second);
        }

    return relationshipClassId.IsValid() && !declaringClassIds.empty();
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
std::unique_ptr<ForeignKeyPartitionView::Partition> ForeignKeyPartitionView::Partition::Create(ForeignKeyPartitionView const& info, DbColumn const& navId, DbColumn const& navRelECClassId)
    {
    DbTable const& table = navId.GetTable();
    if (&table != &navRelECClassId.GetTable())
        return nullptr;

    std::unique_ptr<Partition> partition = std::unique_ptr<Partition>(new Partition(info));
    DbColumn const* instanceId = table.FindFirst(DbColumn::Kind::ECInstanceId);
    DbColumn const* classId = table.FindFirst(DbColumn::Kind::ECClassId);
    if (instanceId == nullptr || classId == nullptr)
        return nullptr;

    if (partition->SetColumn(ColumnId::ECInstanceId, instanceId) == ERROR)
        return nullptr;

    const bool persistedInSource = info.GetPersistedEnd() == PersistedEnd::SourceTable;
    //ToECInstanceId
    if (partition->SetColumn((persistedInSource ? ColumnId::SourceECInstanceId : ColumnId::TargetECInstanceId), instanceId) == ERROR)
        return nullptr;

    //ToECClassId
    if (partition->SetColumn(persistedInSource ? ColumnId::SourceECClassId : ColumnId::TargetECClassId, classId) == ERROR)
        return nullptr;

    if (partition->SetColumn(ColumnId::ECClassId, &navRelECClassId) == ERROR)
        return nullptr;

    //FromECInstanceId
    if (partition->SetColumn(persistedInSource ? ColumnId::TargetECInstanceId : ColumnId::SourceECInstanceId, &navId) == ERROR)
        return nullptr;

    return partition;
    }



//************************** RelationshipClassLinkTableMap *****************************************
/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
RelationshipClassLinkTableMap::RelationshipClassLinkTableMap(ECDb const& ecdb, TableSpaceSchemaManager const& manager, ECN::ECClassCR ecRelClass, MapStrategyExtendedInfo const& mapStrategy)
    : RelationshipClassMap(ecdb, manager, Type::RelationshipLinkTable, ecRelClass, mapStrategy)
    {}

//---------------------------------------------------------------------------------------
//@bsimethod
//---------------------------------------------------------------------------------------
ClassMappingStatus RelationshipClassLinkTableMap::_Map(ClassMappingContext& ctx)
    {
    BeAssert(!MapStrategyExtendedInfo::IsForeignKeyMapping(GetMapStrategy()) &&
             "RelationshipClassLinkTableMap is not meant to be used with other map strategies.");

    ClassMappingStatus stat = DoMapPart1(ctx);
    if (stat != ClassMappingStatus::Success)
        return stat;

    if (GetRelationshipClass().HasBaseClasses())
        return MapSubClass(ctx);

    ECRelationshipConstraintCR sourceConstraint = GetRelationshipClass().GetSource();
    ECRelationshipConstraintCR targetConstraint = GetRelationshipClass().GetTarget();

    LinkTableRelationshipMapCustomAttribute ca;
    ECDbMapCustomAttributeHelper::TryGetLinkTableRelationshipMap(ca, GetRelationshipClass());

    //*** root rel class
    //Table retrieval is only needed for the root rel class. Subclasses will use the tables of its base class
    //TODO: How should we handle this properly?
    std::set<DbTable const*> sourceTables = ctx.GetImportCtx().GetSchemaManager().GetRelationshipConstraintPrimaryTables(ctx.GetImportCtx(), sourceConstraint);
    std::set<DbTable const*> targetTables = ctx.GetImportCtx().GetSchemaManager().GetRelationshipConstraintPrimaryTables(ctx.GetImportCtx(), targetConstraint);

    if (sourceTables.empty() || targetTables.empty())
        {
        Issues().ReportV(
            IssueSeverity::Error,
            IssueCategory::BusinessProperties,
            IssueType::ECDbIssue,
            ECDbIssueId::ECDb_0242,
            "Failed to map ECRelationshipClass '%s'. Source or target constraint classes are abstract without subclasses. Consider applying the MapStrategy 'TablePerHierarchy' to the abstract constraint class.",
            GetClass().GetFullName()
        );
        return ClassMappingStatus::Error;
        }

    const size_t sourceTableCount = sourceTables.size();
    const size_t targetTableCount = targetTables.size();
    if (sourceTableCount > 1 || targetTableCount > 1)
        {
        Utf8CP constraintStr = nullptr;
        if (sourceTableCount > 1 && targetTableCount > 1)
            constraintStr = "source and target constraints are";
        else if (sourceTableCount > 1)
            constraintStr = "source constraint is";
        else
            constraintStr = "target constraint is";

        Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0243,
            "Failed to map ECRelationshipClass '%s'. It is mapped to a link table, but the %s mapped to more than one table, which is not supported for link tables.", GetClass().GetFullName(), constraintStr);

        return ClassMappingStatus::Error;
        }

    //**** Constraint columns and prop maps
    bool addSourceECClassIdColumnToTable = false;
    DetermineConstraintClassIdColumnHandling(addSourceECClassIdColumnToTable, sourceConstraint);

    bool addTargetECClassIdColumnToTable = false;
    DetermineConstraintClassIdColumnHandling(addTargetECClassIdColumnToTable, targetConstraint);
    stat = CreateConstraintPropMaps(ctx.GetImportCtx(), ca, addSourceECClassIdColumnToTable, addTargetECClassIdColumnToTable);
    if (stat != ClassMappingStatus::Success)
        return stat;

    stat = DoMapPart2(ctx);
    if (stat != ClassMappingStatus::Success)
        return stat;

    // The link table's foreign keys to the source and target tables are added by
    // DerivedDbStructures, which reads the same LinkTableRelationshipMap custom attribute.

    Nullable<bool> allowDuplicateRelationships;
    if (ca.IsValid())
        {
        if (SUCCESS != ca.TryGetAllowDuplicateRelationships(allowDuplicateRelationships))
            return ClassMappingStatus::Error;
       
        if (!allowDuplicateRelationships.IsNull())
            {
            GetECDb().GetImpl().Issues().ReportV(
                IssueSeverity::Error,
                IssueCategory::BusinessProperties,
                IssueType::ECDbIssue,
                ECDbIssueId::ECDb_0244,
                "Warning: ECRelationshipClass '%s': has set deprecated property 'AllowDuplicateRelationships' of mapping customattribute LinkTableRelationshipMap. The value of 'AllowDuplicateRelationships' will be ignored.",
                GetClass().GetFullName()
            );
            }
        }

    if (!GetMapStrategy().GetTphInfo().IsValid())
        AddIndices(ctx.GetImportCtx(), GetAllowDuplicateRelationshipsFlag(allowDuplicateRelationships));
    else
        AddDefaultIndexes(ctx.GetImportCtx());

    return ClassMappingStatus::Success;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
ClassMappingStatus RelationshipClassLinkTableMap::MapSubClass(ClassMappingContext& ctx)
    {
    if (GetClass().GetBaseClasses().size() != 1)
        {
        BeAssert(false && "Multi-inheritance of ECRelationshipclasses should have been caught before already");
        return ClassMappingStatus::Error;
        }

    ECClassCP baseClass = GetClass().GetBaseClasses()[0];
    ClassMap const* baseClassMap = ctx.GetImportCtx().GetSchemaManager().GetClassMap(*baseClass);
    if (baseClassMap == nullptr || baseClassMap->GetType() != ClassMap::Type::RelationshipLinkTable)
        {
        BeAssert(false && "Could not find class map of base ECRelationship class or is not of right type");
        return ClassMappingStatus::Error;
        }

    RelationshipClassLinkTableMap const& baseRelClassMap = baseClassMap->GetAs<RelationshipClassLinkTableMap>();

    //SourceECInstanceId prop map
    RefCountedPtr<SystemPropertyMap> clonedSourceECInstanceIdPropMap = PropertyMapCopier::CreateCopy(*baseRelClassMap.GetSourceECInstanceIdPropMap(), *this);
    if (GetPropertyMapsR().Insert(clonedSourceECInstanceIdPropMap) != SUCCESS)
        return ClassMappingStatus::Error;

    m_sourceConstraintMap.SetECInstanceIdPropMap(&clonedSourceECInstanceIdPropMap->GetAs<ConstraintECInstanceIdPropertyMap>());

    //SourceECClassId prop map
    RefCountedPtr<SystemPropertyMap> clonedSourceECClassIdPropMap = PropertyMapCopier::CreateCopy(*baseRelClassMap.GetSourceECClassIdPropMap(), *this);
    if (GetPropertyMapsR().Insert(clonedSourceECClassIdPropMap) != SUCCESS)
        return ClassMappingStatus::Error;

    m_sourceConstraintMap.SetECClassIdPropMap(&clonedSourceECClassIdPropMap->GetAs<ConstraintECClassIdPropertyMap>());

    //TargetECInstanceId prop map
    RefCountedPtr<SystemPropertyMap> clonedTargetECInstanceIdPropMap = PropertyMapCopier::CreateCopy(*baseRelClassMap.GetTargetECInstanceIdPropMap(), *this);
    if (GetPropertyMapsR().Insert(clonedTargetECInstanceIdPropMap) != SUCCESS)
        return ClassMappingStatus::Error;

    m_targetConstraintMap.SetECInstanceIdPropMap(&clonedTargetECInstanceIdPropMap->GetAs<ConstraintECInstanceIdPropertyMap>());

    //TargetECClassId prop map
    RefCountedPtr<SystemPropertyMap> clonedTargetECClassIdPropMap = PropertyMapCopier::CreateCopy(*baseRelClassMap.GetTargetECClassIdPropMap(), *this);
    if (GetPropertyMapsR().Insert(clonedTargetECClassIdPropMap) != SUCCESS)
        return ClassMappingStatus::Error;

    m_targetConstraintMap.SetECClassIdPropMap(&clonedTargetECClassIdPropMap->GetAs<ConstraintECClassIdPropertyMap>());

    ClassMappingStatus stat = DoMapPart2(ctx);
    if (stat != ClassMappingStatus::Success)
        return stat;


    if (!GetMapStrategy().GetTphInfo().IsValid())
        AddIndices(ctx.GetImportCtx(), DetermineAllowDuplicateRelationshipsFlagFromRoot(*baseClass->GetRelationshipClassCP()));

    return ClassMappingStatus::Success;
    }

//---------------------------------------------------------------------------------------
//@bsimethod
//---------------------------------------------------------------------------------------
DbColumn* RelationshipClassLinkTableMap::ConfigureForeignECClassIdKey(SchemaImportContext& ctx, LinkTableRelationshipMapCustomAttribute const& ca, ECRelationshipEnd relationshipEnd)
    {
    DbColumn* endECClassIdColumn = nullptr;
    ECRelationshipConstraintCR foreignEndConstraint = relationshipEnd == ECRelationshipEnd_Source ? GetRelationshipClass().GetSource() : GetRelationshipClass().GetTarget();
    ECClass const* foreignEndClass = foreignEndConstraint.GetConstraintClasses()[0];
    ClassMap const* foreignEndClassMap = ctx.GetSchemaManager().GetClassMap(*foreignEndClass);
    size_t foreignEndTableCount = ctx.GetSchemaManager().GetRelationshipConstraintTableCount(ctx, foreignEndConstraint);

    Utf8String columnName = DetermineConstraintECClassIdColumnName(ca, relationshipEnd);
    if (columnName.empty())
        return nullptr;

    if (GetPrimaryTable().FindColumn(columnName.c_str()) != nullptr &&
        !GetMapStrategy().IsTablePerHierarchy() && GetMapStrategy().GetStrategy() != MapStrategy::ExistingTable)
        {
        //Following error occurs in Upgrading ECSchema but is not fatal.
        LOG.errorv("Failed to map ECRelationshipClass '%s': Table '%s' already contains column named '%s'.",
                   GetClass().GetFullName(), GetPrimaryTable().GetName().c_str(), columnName.c_str());
        return nullptr;
        }

    if (foreignEndTableCount > 1)
        {
        //! We will create ECClassId column in this case
        endECClassIdColumn = CreateConstraintColumn(columnName.c_str(), PersistenceType::Physical);
        BeAssert(endECClassIdColumn != nullptr);
        }
    else
        {
        //! We will use JOIN to otherTable to get the ECClassId (if any)
        endECClassIdColumn = const_cast<DbColumn*>(foreignEndClassMap->GetPrimaryTable().FindFirst(DbColumn::Kind::ECClassId));
        if (endECClassIdColumn == nullptr)
            endECClassIdColumn = CreateConstraintColumn(columnName.c_str(), PersistenceType::Virtual);
        }

    return endECClassIdColumn;
    }


//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
ClassMappingStatus RelationshipClassLinkTableMap::CreateConstraintPropMaps(SchemaImportContext& ctx, LinkTableRelationshipMapCustomAttribute const& ca, bool addSourceECClassIdColumnToTable,
    bool addTargetECClassIdColumnToTable)
    {
    auto validateColumnName = [&] (Utf8StringCR name, Utf8CP caPropertyName)
        {
        if (name.empty() || ECNameValidation::IsValidName(name.c_str()))
            return true;

        ctx.Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0750,
            "Failed to map ECRelationshipClass '%s': The %s '%s' in its LinkTableRelationshipMap custom attribute is invalid. It may only contain letters, digits and underscores and must not start with a digit.",
            GetClass().GetFullName(), caPropertyName, name.c_str());
        return false;
        };

    //**** SourceECInstanceId prop map 
    Utf8String columnName = DetermineConstraintECInstanceIdColumnName(ca, ECRelationshipEnd_Source);
    if (!validateColumnName(columnName, "SourceECInstanceIdColumn"))
        return ClassMappingStatus::Error;

    if (columnName.empty() || GetPrimaryTable().FindColumn(columnName.c_str()) != nullptr && !GetMapStrategy().IsTablePerHierarchy() && GetMapStrategy().GetStrategy() != MapStrategy::ExistingTable)
        {
        ctx.Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECDbIssue, ECDbIssueId::ECDb_0245,
            "Failed to map ECRelationshipClass '%s': Table '%s' already contains " ECDBSYS_PROP_SourceECInstanceId " column named '%s'.", GetClass().GetFullName(), GetPrimaryTable().GetName().c_str(), columnName.c_str());
        return ClassMappingStatus::Error;
        }

    DbColumn const* sourceECInstanceIdColumn = CreateConstraintColumn(columnName.c_str(), PersistenceType::Physical);
    if (sourceECInstanceIdColumn == nullptr)
        return ClassMappingStatus::Error;

    auto sourceECInstanceIdPropMap = ConstraintECInstanceIdPropertyMap::CreateInstance(*this, ECRelationshipEnd_Source, {sourceECInstanceIdColumn});
    PRECONDITION(sourceECInstanceIdPropMap.IsValid(), ClassMappingStatus::Error);
    if (GetPropertyMapsR().Insert(sourceECInstanceIdPropMap) != SUCCESS)
        return ClassMappingStatus::Error;

    m_sourceConstraintMap.SetECInstanceIdPropMap(sourceECInstanceIdPropMap.get());

    //**** SourceECClassId prop map
    DbColumn const* sourceECClassIdColumn = ConfigureForeignECClassIdKey(ctx, ca, ECRelationshipEnd_Source);
    auto sourceECClassIdPropMap = ConstraintECClassIdPropertyMap::CreateInstance(*this, ECRelationshipEnd_Source, {sourceECClassIdColumn} );
    PRECONDITION(sourceECClassIdPropMap.IsValid(), ClassMappingStatus::Error);
    if (GetPropertyMapsR().Insert(sourceECClassIdPropMap) != SUCCESS)
        return ClassMappingStatus::Error;

    m_sourceConstraintMap.SetECClassIdPropMap(sourceECClassIdPropMap.get());


    //**** TargetECInstanceId prop map 
    columnName = DetermineConstraintECInstanceIdColumnName(ca, ECRelationshipEnd_Target);
    if (!validateColumnName(columnName, "TargetECInstanceIdColumn"))
        return ClassMappingStatus::Error;

    if (columnName.empty() || GetPrimaryTable().FindColumn(columnName.c_str()) != nullptr && !GetMapStrategy().IsTablePerHierarchy() && GetMapStrategy().GetStrategy() != MapStrategy::ExistingTable)
        {
        LOG.errorv("Failed to map ECRelationshipClass '%s': Table '%s' already contains " ECDBSYS_PROP_TargetECInstanceId " column named '%s'.",
                   GetClass().GetFullName(), GetPrimaryTable().GetName().c_str(), columnName.c_str());
        return ClassMappingStatus::Error;
        }

    DbColumn const* targetECInstanceIdColumn = CreateConstraintColumn(columnName.c_str(), PersistenceType::Physical);
    if (targetECInstanceIdColumn == nullptr)
        return ClassMappingStatus::Error;

    auto targetECInstanceIdPropMap = ConstraintECInstanceIdPropertyMap::CreateInstance(*this, ECRelationshipEnd_Target, {targetECInstanceIdColumn});
    PRECONDITION(targetECInstanceIdPropMap.IsValid(), ClassMappingStatus::Error);
    if (GetPropertyMapsR().Insert(targetECInstanceIdPropMap) != SUCCESS)
        return ClassMappingStatus::Error;

    m_targetConstraintMap.SetECInstanceIdPropMap(targetECInstanceIdPropMap.get());


    //**** TargetECClassId prop map
    DbColumn const* targetECClassIdColumn = ConfigureForeignECClassIdKey(ctx, ca, ECRelationshipEnd_Target);
    auto targetECClassIdPropMap = ConstraintECClassIdPropertyMap::CreateInstance(*this , ECRelationshipEnd_Target, {targetECClassIdColumn});
    if (targetECClassIdPropMap == nullptr)
        {
        BeAssert(false);
        return ClassMappingStatus::Error;
        }

    if (GetPropertyMapsR().Insert(targetECClassIdPropMap) != SUCCESS)
        return ClassMappingStatus::Error;

    m_targetConstraintMap.SetECClassIdPropMap(targetECClassIdPropMap.get());
    return ClassMappingStatus::Success;
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
void RelationshipClassLinkTableMap::AddIndices(SchemaImportContext& ctx, bool allowDuplicateRelationships)
    {
    if (GetPrimaryTable().GetType() == DbTable::Type::Existing)
        return;

    // Add indices on the source and target based on cardinality
    //(the many side can be unique, but the one side must never be unique)
    const bool sourceIsUnique = !allowDuplicateRelationships && (GetRelationshipClass().GetTarget().GetMultiplicity().GetUpperLimit() <= 1);
    const bool targetIsUnique = !allowDuplicateRelationships && (GetRelationshipClass().GetSource().GetMultiplicity().GetUpperLimit() <= 1);

    AddIndex(ctx, RelationshipIndexSpec::Source, sourceIsUnique);
    AddIndex(ctx, RelationshipIndexSpec::Target, targetIsUnique);

    if (!allowDuplicateRelationships)
        AddIndex(ctx, RelationshipClassLinkTableMap::RelationshipIndexSpec::SourceAndTarget, true);
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
void RelationshipClassLinkTableMap::AddDefaultIndexes(SchemaImportContext& ctx)
    {
    if (GetPrimaryTable().GetType() == DbTable::Type::Existing)
        return;
    
    //1. Unique index on (source,target,classid)
    AddIndex(ctx, RelationshipIndexSpec::SourceAndTargetAndClassId, true);
    //2. None unique index on (target);
    AddIndex(ctx, RelationshipIndexSpec::Target, false);
    }
/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
void RelationshipClassLinkTableMap::AddIndex(SchemaImportContext& schemaImportContext, RelationshipIndexSpec spec, bool isUniqueIndex)
    {
    // Setup name of the index
    Utf8String name(isUniqueIndex ? "uix_" : "ix_");
    name.append(GetClass().GetSchema().GetAlias()).append("_").append(GetClass().GetName()).append("_");

    switch (spec)
        {
            case RelationshipIndexSpec::Source:
                name.append("source");
                break;
            case RelationshipIndexSpec::Target:
                name.append("target");
                break;
            case RelationshipIndexSpec::SourceAndTarget:
                name.append("sourcetarget");
                break;
            case RelationshipIndexSpec::SourceAndTargetAndClassId:
                name.append("sourcetargetclassid");
                break;
            default:
                BeAssert(false);
                break;
        }

    auto sourceECInstanceIdColumn = &GetSourceECInstanceIdPropMap()->FindDataPropertyMap(GetPrimaryTable())->GetColumn();
    auto sourceECClassIdColumn = GetSourceECClassIdPropMap()->FindDataPropertyMap(GetPrimaryTable()) != nullptr ? &GetSourceECClassIdPropMap()->FindDataPropertyMap(GetPrimaryTable())->GetColumn() : nullptr;
    auto targetECInstanceIdColumn = &GetTargetECInstanceIdPropMap()->FindDataPropertyMap(GetPrimaryTable())->GetColumn();
    auto targetECClassIdColumn = GetTargetECClassIdPropMap()->FindDataPropertyMap(GetPrimaryTable()) != nullptr ? &GetTargetECClassIdPropMap()->FindDataPropertyMap(GetPrimaryTable())->GetColumn() : nullptr;
    auto classId = &GetECClassIdPropertyMap()->FindDataPropertyMap(GetPrimaryTable())->GetColumn();

    std::vector<DbColumn const*> columns;
    switch (spec)
        {
            case RelationshipIndexSpec::Source:
                GenerateIndexColumnList(columns, sourceECInstanceIdColumn, sourceECClassIdColumn, nullptr, nullptr, nullptr);
                break;
            case RelationshipIndexSpec::Target:
                GenerateIndexColumnList(columns, targetECInstanceIdColumn, targetECClassIdColumn, nullptr, nullptr, nullptr);
                break;
            case RelationshipIndexSpec::SourceAndTarget:
                GenerateIndexColumnList(columns, sourceECInstanceIdColumn, sourceECClassIdColumn, targetECInstanceIdColumn, targetECClassIdColumn, nullptr);
                break;
            case RelationshipIndexSpec::SourceAndTargetAndClassId:
                GenerateIndexColumnList(columns, sourceECInstanceIdColumn, sourceECClassIdColumn, targetECInstanceIdColumn, targetECClassIdColumn, classId);
                break;
            default:
                BeAssert(false);
                break;
        }

    if (SUCCESS != DbMappingManager::Tables::CreateIndex(schemaImportContext, GetPrimaryTable(), name, isUniqueIndex, columns, false, true, GetClass().GetId(),
                                                         //if a partial index is created, it must only apply to this class,
                                                         //not to subclasses, as constraints are not inherited by relationships
                                                         false))
        {
        BeAssert(false && "Failed to create index for link table relationship");
        }
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
void RelationshipClassLinkTableMap::GenerateIndexColumnList(std::vector<DbColumn const*>& columns, DbColumn const* col1, DbColumn const* col2, DbColumn const* col3, DbColumn const* col4, DbColumn const* col5)
    {
    if (nullptr != col1 && col1->GetPersistenceType() == PersistenceType::Physical)
        columns.push_back(col1);

    if (nullptr != col2 && col2->GetPersistenceType() == PersistenceType::Physical)
        columns.push_back(col2);

    if (nullptr != col3 && col3->GetPersistenceType() == PersistenceType::Physical)
        columns.push_back(col3);

    if (nullptr != col4 && col4->GetPersistenceType() == PersistenceType::Physical)
        columns.push_back(col4);

    if (nullptr != col5 && col5->GetPersistenceType() == PersistenceType::Physical)
        columns.push_back(col5);
    }


/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
//static
Utf8String RelationshipClassLinkTableMap::DetermineConstraintECInstanceIdColumnName(LinkTableRelationshipMapCustomAttribute const& ca, ECN::ECRelationshipEnd end)
    {
    Utf8String colName;
    switch (end)
        {
            case ECRelationshipEnd_Source:
            {
            Nullable<Utf8String> sourceIdColName;
            if (ca.IsValid())
                {
                if (SUCCESS != ca.TryGetSourceECInstanceIdColumn(sourceIdColName))
                    return Utf8String();
                }

            if (sourceIdColName.IsNull())
                colName.assign(COL_DEFAULTNAME_SourceId);
            else
                colName.assign(sourceIdColName.Value());

            break;
            }
            case ECRelationshipEnd_Target:
            {
            Nullable<Utf8String> targetIdColName;
            if (ca.IsValid())
                {
                if (SUCCESS != ca.TryGetTargetECInstanceIdColumn(targetIdColName))
                    return Utf8String();
                }

            if (targetIdColName.IsNull())
                colName.assign(COL_DEFAULTNAME_TargetId);
            else
                colName.assign(targetIdColName.Value());

            break;
            }

            default:
                BeAssert(false);
                break;
        }

    BeAssert(!colName.empty());
    return colName;
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
//static
Utf8String RelationshipClassLinkTableMap::DetermineConstraintECClassIdColumnName(LinkTableRelationshipMapCustomAttribute const& ca, ECN::ECRelationshipEnd end)
    {
    Utf8String colName;
    Nullable<Utf8String> idColName;
    switch (end)
        {
            case ECRelationshipEnd_Source:
            {
            if (ca.IsValid())
                {
                if (SUCCESS != ca.TryGetSourceECInstanceIdColumn(idColName))
                    return Utf8String();
                }

            if (idColName.IsNull())
                colName.assign(COL_SourceECClassId);

            break;
            }

            case ECRelationshipEnd_Target:
            {
            if (ca.IsValid())
                {
                if (SUCCESS != ca.TryGetTargetECInstanceIdColumn(idColName))
                    return Utf8String();
                }

            if (idColName.IsNull())
                colName.assign(COL_TargetECClassId);
            
            break;
            }

            default:
                BeAssert(false);
                break;
        }

    if (!idColName.IsNull())
        {
        if (!idColName.Value().EndsWithIAscii("id"))
            colName.assign(idColName.Value());
        else
            colName.assign(idColName.Value().substr(0, idColName.Value().size() - 2));

        colName.append("ClassId");
        }

    BeAssert(!colName.empty());
    return colName;
    }

//----------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+-
//static
bool RelationshipClassLinkTableMap::DetermineAllowDuplicateRelationshipsFlagFromRoot(ECRelationshipClassCR baseRelClass)
    {
    LinkTableRelationshipMapCustomAttribute linkRelMap;
    if (ECDbMapCustomAttributeHelper::TryGetLinkTableRelationshipMap(linkRelMap, baseRelClass))
        {
        //default for AllowDuplicateRelationships: false
        Nullable<bool> allowDuplicateRels;
        linkRelMap.TryGetAllowDuplicateRelationships(allowDuplicateRels);
        if (GetAllowDuplicateRelationshipsFlag(allowDuplicateRels))
            return true;
        }

    if (!baseRelClass.HasBaseClasses())
        return false;

    BeAssert(baseRelClass.GetBaseClasses()[0]->GetRelationshipClassCP() != nullptr);
    return DetermineAllowDuplicateRelationshipsFlagFromRoot(*baseRelClass.GetBaseClasses()[0]->GetRelationshipClassCP());
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
BentleyStatus RelationshipClassLinkTableMap::_Load(ClassMapLoadContext& ctx, DbClassMapLoadContext const& mapInfo)
    {
    if (ClassMap::_Load(ctx, mapInfo) != SUCCESS)
        return ERROR;

    std::vector<DbColumn const*> const* mapColumns = mapInfo.FindColumnByAccessString(Utf8String(ECDBSYS_PROP_SourceECInstanceId));
    if (mapColumns == nullptr)
        {
        BeAssert(false && "Failed to deserialize property map");
        return ERROR;
        }


    RefCountedPtr<ConstraintECInstanceIdPropertyMap> sourceECInstanceIdPropMap = ConstraintECInstanceIdPropertyMap::CreateInstance(*this, ECRelationshipEnd_Source, *mapColumns);
    if (sourceECInstanceIdPropMap == nullptr)
        {
        BeAssert(false);
        return ERROR;
        }

    if (GetPropertyMapsR().Insert(sourceECInstanceIdPropMap) != SUCCESS)
        return ERROR;

    m_sourceConstraintMap.SetECInstanceIdPropMap(sourceECInstanceIdPropMap.get());

    mapColumns = mapInfo.FindColumnByAccessString(Utf8String(ECDBSYS_PROP_SourceECClassId));
    if (mapColumns == nullptr)
        {
        BeAssert(false && "Failed to deserialize property map");
        return ERROR;
        }


    RefCountedPtr<ConstraintECClassIdPropertyMap> sourceECClassIdPropMap = ConstraintECClassIdPropertyMap::CreateInstance(*this, ECRelationshipEnd_Source, *mapColumns);
    if (sourceECClassIdPropMap == nullptr)
        {
        BeAssert(false);
        return ERROR;
        }

    if (GetPropertyMapsR().Insert(sourceECClassIdPropMap) != SUCCESS)
        return ERROR;

    m_sourceConstraintMap.SetECClassIdPropMap(sourceECClassIdPropMap.get());

    mapColumns = mapInfo.FindColumnByAccessString(Utf8String(ECDBSYS_PROP_TargetECInstanceId));
    if (mapColumns == nullptr)
        {
        BeAssert(false && "Failed to deserialize property map");
        return ERROR;
        }

    RefCountedPtr<ConstraintECInstanceIdPropertyMap>  targetECInstanceIdPropMap = ConstraintECInstanceIdPropertyMap::CreateInstance(*this, ECRelationshipEnd_Target, *mapColumns);
    if (targetECInstanceIdPropMap == nullptr)
        {
        BeAssert(false);
        return ERROR;
        }

    if (GetPropertyMapsR().Insert(targetECInstanceIdPropMap) != SUCCESS)
        return ERROR;

    m_targetConstraintMap.SetECInstanceIdPropMap(targetECInstanceIdPropMap.get());

    mapColumns = mapInfo.FindColumnByAccessString(Utf8String(ECDBSYS_PROP_TargetECClassId));
    if (mapColumns == nullptr)
        {
        BeAssert(false && "Failed to deserialize property map");
        return ERROR;
        }

    RefCountedPtr<ConstraintECClassIdPropertyMap> targetECClassIdPropMap = ConstraintECClassIdPropertyMap::CreateInstance(*this, ECRelationshipEnd_Target, *mapColumns);
    if (targetECClassIdPropMap == nullptr)
        {
        BeAssert(false);
        return ERROR;
        }    
    
    if (GetPropertyMapsR().Insert(targetECClassIdPropMap) != SUCCESS)
        return ERROR;

    m_targetConstraintMap.SetECClassIdPropMap(targetECClassIdPropMap.get());
    return SUCCESS;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
DbColumn* RelationshipClassLinkTableMap::CreateConstraintColumn(Utf8CP columnName, PersistenceType persType)
    {
    DbTable& table = GetPrimaryTable();
    const bool wasEditMode = table.GetEditHandle().CanEdit();
    if (!wasEditMode)
        table.GetEditHandleR().BeginEdit();

    DbColumn* column = table.FindColumnP(columnName);
    if (column != nullptr)
        return column;

    persType = table.GetType() != DbTable::Type::Existing ? persType : PersistenceType::Virtual;
    //Following protect creating virtual id/fk columns in persisted tables.
    if (table.GetType() != DbTable::Type::Virtual && persType == PersistenceType::Virtual)
        {
        LOG.errorv("Failed to map ECRelationshipClass '%s': No columns found for " ECDBSYS_PROP_SourceECInstanceId " or " ECDBSYS_PROP_TargetECInstanceId " in table '%s'. Consider applying the LinkTableRelationshipMap custom attribute to the ECRelationshipClass.",
                   GetClass().GetFullName(), table.GetName().c_str());
        return nullptr;
        }
        
    column = table.AddColumn(Utf8String(columnName), DbColumn::Type::Integer, DbColumn::Kind::Default, persType);

    if (!wasEditMode)
        table.GetEditHandleR().EndEdit();

    return column;
    }


//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void RelationshipClassLinkTableMap::DetermineConstraintClassIdColumnHandling(bool& addConstraintClassIdColumnNeeded, ECRelationshipConstraintCR constraint) const
    {
    //A constraint class id column is needed if 
    // * the map strategy implies that multiple classes are stored in the same table or
    // * it has more than one classes including subclasses in case of a polymorphic constraint. 
    //So we first determine whether a constraint class id column is needed
    ECRelationshipConstraintClassList const& constraintClasses = constraint.GetConstraintClasses();
    addConstraintClassIdColumnNeeded = constraintClasses.size() > 1 ;
    //if constraint is polymorphic, and if addConstraintClassIdColumnNeeded is not true yet,
    //we also need to check if the constraint classes have subclasses. If there is at least one, addConstraintClassIdColumnNeeded
    //is set to true;
    if (!addConstraintClassIdColumnNeeded && constraint.GetIsPolymorphic())
        addConstraintClassIdColumnNeeded = true;
    }


END_BENTLEY_SQLITE_EC_NAMESPACE
