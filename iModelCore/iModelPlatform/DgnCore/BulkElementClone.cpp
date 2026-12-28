/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include <DgnPlatformInternal.h>

BEGIN_BENTLEY_DGN_NAMESPACE

//=======================================================================================
//! Per-call state of DgnImportContext::BulkCloneElements.
// @bsiclass
//=======================================================================================
struct BulkElementCloner
    {
private:
    DgnImportContext& m_context;
    BulkCloneElementsOptions const& m_opts;
    DgnDbR m_sourceDb;
    DgnDbR m_targetDb;
    bmap<DgnClassId, bool> m_isDeferredClass;
    bmap<DgnClassId, bvector<Utf8String>> m_navPropNames;
    bmap<DgnModelId, DgnModelPtr> m_targetModels;

    bool IsDeferredClass(DgnElementCR source)
        {
        if (m_opts.deferredClassIds.empty())
            return false;

        DgnClassId classId = source.GetElementClassId();
        auto found = m_isDeferredClass.find(classId);
        if (found != m_isDeferredClass.end())
            return found->second;

        bool deferred = false;
        ECN::ECClassCP ecClass = source.GetElementClass();
        for (DgnClassId deferredId : m_opts.deferredClassIds)
            {
            ECN::ECClassCP deferredClass = m_sourceDb.Schemas().GetClass(deferredId);
            if (nullptr != ecClass && nullptr != deferredClass && ecClass->Is(deferredClass))
                {
                deferred = true;
                break;
                }
            }

        m_isDeferredClass[classId] = deferred;
        return deferred;
        }

    // Navigation properties whose values are element ids that must already be mapped. Model is checked separately, and CodeSpec is not an element.
    bvector<Utf8String> const& GetNavPropNames(DgnElementCR source)
        {
        DgnClassId classId = source.GetElementClassId();
        auto found = m_navPropNames.find(classId);
        if (found != m_navPropNames.end())
            return found->second;

        bvector<Utf8String> names;
        if (ECN::ECClassCP ecClass = source.GetElementClass())
            {
            for (ECN::ECPropertyCP prop : ecClass->GetProperties(true))
                {
                if (nullptr != prop->GetAsNavigationProperty() && !prop->GetName().Equals("Model") && !prop->GetName().Equals("CodeSpec"))
                    names.push_back(prop->GetName());
                }
            }

        return m_navPropNames[classId] = names;
        }

    bool HasUnmappedReference(DgnElementCR source)
        {
        for (Utf8StringCR name : GetNavPropNames(source))
            {
            ECN::ECValue value;
            if (DgnDbStatus::Success != source.GetPropertyValue(value, name.c_str()) || value.IsNull())
                continue;

            DgnElementId referencedId = value.GetNavigationInfo().GetId<DgnElementId>();
            if (referencedId.IsValid() && !m_context.FindElementId(referencedId).IsValid())
                return true;
            }
        return false;
        }

    bool IsFederationGuidInTarget(DgnElementCR source)
        {
        BeGuid federationGuid = source.GetFederationGuid();
        if (!federationGuid.IsValid())
            return false;

        CachedStatementPtr stmt = m_targetDb.GetCachedStatement("SELECT 1 FROM " BIS_TABLE(BIS_CLASS_Element) " WHERE FederationGuid=?");
        stmt->BindGuid(1, federationGuid);
        return BE_SQLITE_ROW == stmt->Step();
        }

    bool HasAspects(DgnElementId sourceId)
        {
        CachedStatementPtr stmt = m_sourceDb.GetCachedStatement(
            "SELECT 1 FROM " BIS_TABLE(BIS_CLASS_ElementMultiAspect) " WHERE ElementId=?1"
            " UNION ALL SELECT 1 FROM " BIS_TABLE(BIS_CLASS_ElementUniqueAspect) " WHERE ElementId=?1 LIMIT 1");
        stmt->BindId(1, sourceId);
        return BE_SQLITE_ROW == stmt->Step();
        }

    //! Returns true and sets reason if the source element must be deferred. Checks run cheapest first.
    bool MustDefer(BulkCloneDeferReason& reason, bool& hasAspects, DgnElementCR source)
        {
        hasAspects = false;
        if (m_context.FindElementId(source.GetElementId()).IsValid())
            reason = BulkCloneDeferReason::AlreadyMapped;
        else if (source.GetModelId() == DgnModel::RepositoryModelId())
            reason = BulkCloneDeferReason::RepositoryModel;
        else if (IsDeferredClass(source))
            reason = BulkCloneDeferReason::DeferredClass;
        else if (!m_context.FindModelId(source.GetModelId()).IsValid())
            reason = BulkCloneDeferReason::ModelNotMapped;
        else if (source.GetCode().IsValid() && !m_context.FindCodeSpecId(source.GetCode().GetCodeSpecId()).IsValid())
            reason = BulkCloneDeferReason::CodeSpecNotMapped;
        else if (HasUnmappedReference(source))
            reason = BulkCloneDeferReason::ReferenceNotMapped;
        else if (IsFederationGuidInTarget(source))
            reason = BulkCloneDeferReason::FederationGuidInTarget;
        else if ((hasAspects = HasAspects(source.GetElementId())) && BulkCloneAspects::Defer == m_opts.aspects)
            reason = BulkCloneDeferReason::HasAspects;
        else
            return false;
        return true;
        }

    DgnModelPtr GetTargetModel(DgnModelId sourceModelId)
        {
        DgnModelId targetModelId = m_context.FindModelId(sourceModelId);
        DgnModelPtr& targetModel = m_targetModels[targetModelId];
        if (!targetModel.IsValid())
            targetModel = m_targetDb.Models().GetModel(targetModelId);
        return targetModel;
        }

public:
    BulkElementCloner(DgnImportContext& context, BulkCloneElementsOptions const& opts)
        : m_context(context), m_opts(opts), m_sourceDb(context.GetSourceDb()), m_targetDb(context.GetDestinationDb()) {}

    BulkCloneElementsResult Run(bvector<DgnElementId> const& sourceIds)
        {
        BulkCloneElementsResult result;
        auto defer = [&](DgnElementId sourceId, BulkCloneDeferReason reason, DgnDbStatus status = DgnDbStatus::Success)
            {
            result.deferred.push_back({sourceId, reason, status});
            };

        for (DgnElementId sourceId : sourceIds)
            {
            DgnElementCPtr source = m_sourceDb.Elements().GetElement(sourceId);
            if (!source.IsValid())
                {
                defer(sourceId, BulkCloneDeferReason::NotFound);
                continue;
                }

            BulkCloneDeferReason reason;
            bool hasAspects;
            if (MustDefer(reason, hasAspects, *source))
                {
                defer(sourceId, reason);
                continue;
                }

            // CloneForImport throws if the element's class is not in the target, so check that first.
            DgnModelPtr targetModel = GetTargetModel(source->GetModelId());
            if (!m_context.RemapClassId(source->GetElementClassId()).IsValid() || !targetModel.IsValid())
                {
                defer(sourceId, BulkCloneDeferReason::CloneFailed, targetModel.IsValid() ? DgnDbStatus::WrongClass : DgnDbStatus::BadModel);
                continue;
                }

            DgnDbStatus status;
            DgnElementPtr clone = source->CloneForImport(&status, *targetModel, m_context);
            if (!clone.IsValid() || DgnDbStatus::Success != status)
                {
                defer(sourceId, BulkCloneDeferReason::CloneFailed, DgnDbStatus::Success == status ? DgnDbStatus::BadRequest : status);
                continue;
                }

            // Insert takes an element id before the code's uniqueness is enforced, so check the code first to avoid using up an id.
            if (m_targetDb.Elements().QueryElementIdByCode(clone->GetCode()).IsValid())
                {
                defer(sourceId, BulkCloneDeferReason::CodeInTarget, DgnDbStatus::DuplicateCode);
                continue;
                }

            // DgnElement::_CopyFrom does not copy the FederationGuid. Like IModelDb.Elements.insertElement, give the clone a new one if the source has none.
            BeGuid federationGuid = source->GetFederationGuid();
            clone->SetFederationGuid(federationGuid.IsValid() ? federationGuid : BeGuid(true));

            // Cloning may legitimately import things such as GeometryParts, so only count changes made by the insert itself.
            int64_t changesBeforeInsert = m_targetDb.GetTotalModifiedRowCount64();
            status = DgnDbStatus::Success;
            DgnElementCPtr inserted = m_opts.insertElement ? m_opts.insertElement(*clone, status) : clone->Insert(&status);
            if (!inserted.IsValid())
                {
                if (DgnDbStatus::Success == status)
                    status = DgnDbStatus::WriteError;

                if (changesBeforeInsert != m_targetDb.GetTotalModifiedRowCount64())
                    {
                    result.status = status;
                    result.failedSourceId = sourceId;
                    return result;
                    }

                defer(sourceId, DgnDbStatus::DuplicateCode == status ? BulkCloneDeferReason::CodeInTarget : BulkCloneDeferReason::InsertFailed, status);
                continue;
                }

            DgnElementId targetId = inserted->GetElementId();
            m_context.AddElementId(sourceId, targetId);
            result.inserted.push_back(make_bpair(sourceId, targetId));
            if (hasAspects)
                result.aspectOwnerIds.push_back(sourceId);

            if (m_opts.dropFromPool)
                {
                m_sourceDb.Elements().DropFromPool(*source);
                m_targetDb.Elements().DropFromPool(*inserted);
                }
            }

        return result;
        }
    };

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
BulkCloneElementsResult DgnImportContext::BulkCloneElements(bvector<DgnElementId> const& sourceIds, BulkCloneElementsOptions const& opts)
    {
    if (!IsBetweenDbs())
        {
        BulkCloneElementsResult result;
        result.status = DgnDbStatus::BadArg;
        return result;
        }

    return BulkElementCloner(*this, opts).Run(sourceIds);
    }

END_BENTLEY_DGN_NAMESPACE
