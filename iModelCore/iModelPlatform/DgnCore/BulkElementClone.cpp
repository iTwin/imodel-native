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

    enum class AspectClassDisposition {Exclude, Native, NotNative};

    struct AspectClassInfo
        {
        AspectClassDisposition disposition = AspectClassDisposition::NotNative;
        ECN::ECClassCP sourceClass = nullptr;
        ECN::ECClassCP targetClass = nullptr;
        bvector<Utf8String> navPropNames; //!< Navigation properties other than Element.
        };

    struct SourceAspect
        {
        DgnElement::Aspect const* aspect;
        AspectClassInfo const* info;
        };

    std::map<ECN::ECClassId, AspectClassInfo> m_aspectClasses; // not bmap: SourceAspect keeps pointers to the values

    static bool IsDefaultAspectHandler(DgnDbR db, DgnClassId classId)
        {
        dgn_AspectHandler::Aspect* handler = dgn_AspectHandler::Aspect::FindHandler(db, classId);
        return nullptr == handler || handler == &dgn_AspectHandler::Aspect::GetHandler();
        }

    AspectClassDisposition ComputeAspectClassDisposition(AspectClassInfo& info)
        {
        ECN::ECClassCR sourceClass = *info.sourceClass;
        for (DgnClassId excludedId : m_opts.excludedAspectClassIds)
            {
            ECN::ECClassCP excludedClass = m_sourceDb.Schemas().GetClass(excludedId);
            if (nullptr != excludedClass && sourceClass.Is(excludedClass))
                return AspectClassDisposition::Exclude;
            }

        // DgnElement::Aspect::_CloneForImport copies only generic aspects, remapping their navigation properties.
        info.targetClass = m_targetDb.Schemas().GetClass(sourceClass.GetSchema().GetName(), sourceClass.GetName());
        if (nullptr == info.targetClass ||
            !IsDefaultAspectHandler(m_sourceDb, DgnClassId(sourceClass.GetId().GetValue())) ||
            !IsDefaultAspectHandler(m_targetDb, DgnClassId(info.targetClass->GetId().GetValue())))
            return AspectClassDisposition::NotNative;

        for (ECN::ECPropertyCP prop : sourceClass.GetProperties(true))
            {
            if (ECN::PrimitiveECPropertyCP primitive = prop->GetAsPrimitiveProperty())
                {
                if (primitive->GetExtendedTypeName().EqualsI("Id"))
                    return AspectClassDisposition::NotNative;
                }
            else if (ECN::PrimitiveArrayECPropertyCP primitiveArray = prop->GetAsPrimitiveArrayProperty())
                {
                if (primitiveArray->GetExtendedTypeName().EqualsI("Id"))
                    return AspectClassDisposition::NotNative;
                }
            else if (nullptr != prop->GetAsNavigationProperty() && !prop->GetName().Equals("Element"))
                {
                info.navPropNames.push_back(prop->GetName());
                }
            }

        if (m_opts.allowNativeAspectClass && !m_opts.allowNativeAspectClass(*info.targetClass))
            return AspectClassDisposition::NotNative;

        return AspectClassDisposition::Native;
        }

    AspectClassInfo const* GetAspectClassInfo(ECN::ECClassId sourceClassId)
        {
        auto found = m_aspectClasses.find(sourceClassId);
        if (found != m_aspectClasses.end())
            return &found->second;

        AspectClassInfo info;
        info.sourceClass = m_sourceDb.Schemas().GetClass(sourceClassId);
        if (nullptr != info.sourceClass)
            info.disposition = ComputeAspectClassDisposition(info);
        return &(m_aspectClasses[sourceClassId] = info);
        }

    bool AspectRefersToUnmappedElement(SourceAspect const& sourceAspect, DgnElementId ownerId)
        {
        for (Utf8StringCR name : sourceAspect.info->navPropNames)
            {
            ECN::ECValue value;
            if (DgnDbStatus::Success != sourceAspect.aspect->GetPropertyValue(value, name.c_str()) || value.IsNull())
                continue;

            DgnElementId referencedId = value.GetNavigationInfo().GetId<DgnElementId>();
            if (referencedId.IsValid() && referencedId != ownerId && !m_context.FindElementId(referencedId).IsValid())
                return true;
            }
        return false;
        }

    //! Loads the source element's aspects that BulkCloneAspects::Native copies. Returns false if they cannot all be copied.
    bool GetNativeAspects(bvector<SourceAspect>& aspects, DgnElementCR source)
        {
        DgnElementId sourceId = source.GetElementId();
        CachedStatementPtr stmt = m_sourceDb.GetCachedStatement(
            "SELECT Id, ECClassId, 0 FROM " BIS_TABLE(BIS_CLASS_ElementMultiAspect) " WHERE ElementId=?1"
            " UNION ALL SELECT Id, ECClassId, 1 FROM " BIS_TABLE(BIS_CLASS_ElementUniqueAspect) " WHERE ElementId=?1");
        stmt->BindId(1, sourceId);
        while (BE_SQLITE_ROW == stmt->Step())
            {
            AspectClassInfo const* info = GetAspectClassInfo(stmt->GetValueId<ECN::ECClassId>(1));
            if (AspectClassDisposition::Exclude == info->disposition)
                continue;
            if (AspectClassDisposition::Native != info->disposition)
                return false;

            DgnElement::Aspect const* aspect = 0 != stmt->GetValueInt(2) ?
                static_cast<DgnElement::Aspect const*>(DgnElement::UniqueAspect::GetAspect(source, *info->sourceClass)) :
                static_cast<DgnElement::Aspect const*>(DgnElement::MultiAspect::GetAspect(source, *info->sourceClass, stmt->GetValueId<ECInstanceId>(0)));
            if (nullptr == aspect)
                return false;

            aspects.push_back({aspect, info});
            }

        for (SourceAspect const& aspect : aspects)
            {
            if (AspectRefersToUnmappedElement(aspect, sourceId))
                return false;
            }
        return true;
        }

    //! Copies the aspects of a source element to its inserted clone. Returns false if nothing was written because an aspect
    //! could not be cloned, and an error if a write failed.
    bool InsertNativeAspects(DgnDbStatus& status, bvector<SourceAspect> const& aspects, DgnElementCR source, DgnElementCR inserted)
        {
        status = DgnDbStatus::Success;

        // Clone after the owner is inserted and mapped, so that each clone's Element property refers to it.
        bvector<RefCountedPtr<DgnElement::Aspect>> clones;
        clones.reserve(aspects.size());
        for (SourceAspect const& aspect : aspects)
            {
            RefCountedPtr<DgnElement::Aspect> clone = aspect.aspect->_CloneForImport(source, m_context);
            if (!clone.IsValid())
                return false;
            clones.push_back(clone);
            }

        for (size_t i = 0; i < clones.size(); ++i)
            {
            DgnElement::Aspect& clone = *clones[i];
            auto write = [&clone, &inserted]() {return clone.InsertThis(inserted);};
            status = m_opts.insertAspect ? m_opts.insertAspect(inserted, *aspects[i].info->targetClass, write) : write();
            if (DgnDbStatus::Success != status)
                return true;
            }
        return true;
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

            bvector<SourceAspect> nativeAspects;
            bool copyAspects = hasAspects && BulkCloneAspects::Native == m_opts.aspects && GetNativeAspects(nativeAspects, *source);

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
            if (copyAspects)
                {
                copyAspects = InsertNativeAspects(status, nativeAspects, *source, *inserted);
                if (DgnDbStatus::Success != status)
                    {
                    result.status = status;
                    result.failedSourceId = sourceId;
                    return result;
                    }
                if (copyAspects)
                    result.aspectCount += nativeAspects.size();
                }

            result.inserted.push_back(make_bpair(sourceId, targetId));
            if (hasAspects && !copyAspects)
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
