/*---------------------------------------------------------------------------------------------
 * Copyright (c) Bentley Systems, Incorporated. All rights reserved.
 * See LICENSE.md in the repository root for full copyright notice.
 *--------------------------------------------------------------------------------------------*/
#pragma once

#include "ClassMap.h"
#include "ECDbLogger.h"
#include "PropertyMap.h"
#include <ECDb/ECDb.h>
#include <ECDb/ECSqlStatement.h>
#include <ECDb/IECSqlBinder.h>
#include <ECDb/InstanceWriter.h>
#include <tuple>

BEGIN_BENTLEY_SQLITE_EC_NAMESPACE
//---------------------------------------------------------------------------------------
// @bsistruct
//---------------------------------------------------------------------------------------
struct InstanceWriter::Impl final {
    using InsertOptions = InstanceWriter::InsertOptions;
    using UpdateOptions = InstanceWriter::UpdateOptions;
    using DeleteOptions = InstanceWriter::DeleteOptions;
    using CustomBindHandler = Options::CustomBindHandler;

    //---------------------------------------------------------------------------------------
    // @bsistruct
    //---------------------------------------------------------------------------------------
    struct MruStatementCache final {
        //---------------------------------------------------------------------------------------
        // @bsistruct
        //---------------------------------------------------------------------------------------
        struct CacheKey final {
        private:
            ECClassId m_classId;
            WriterOp m_op;
            bool m_exactClass;

            std::tuple<ECClassId, int, bool> AsTuple() const { return std::make_tuple(m_classId, (int)m_op, m_exactClass); }

        public:
            CacheKey(ECClassId classId, WriterOp op, bool exactClass = false) : m_classId(classId), m_op(op), m_exactClass(exactClass) {}
            CacheKey(CacheKey const&) = default;
            CacheKey(CacheKey&&) = default;
            CacheKey& operator=(CacheKey const&) = default;
            CacheKey& operator=(CacheKey&&) = default;
            ECClassId GetClassId() const { return m_classId; }
            WriterOp GetOp() const { return m_op; }
            // True when the statement writes only instances of exactly the class, using UPDATE ONLY or DELETE FROM ONLY.
            bool GetExactClass() const { return m_exactClass; }

            bool operator()(CacheKey const& rhs) const { return *this < rhs; }
            bool operator<(CacheKey const& rhs) const { return AsTuple() < rhs.AsTuple(); }
            bool operator>(CacheKey const& rhs) const { return AsTuple() > rhs.AsTuple(); }
            bool operator==(CacheKey const& rhs) const { return AsTuple() == rhs.AsTuple(); }
            bool operator<=(CacheKey const& rhs) const { return AsTuple() <= rhs.AsTuple(); }
            bool operator>=(CacheKey const& rhs) const { return AsTuple() >= rhs.AsTuple(); }
            bool operator!=(CacheKey const& rhs) const { return AsTuple() != rhs.AsTuple(); }
        };
        //---------------------------------------------------------------------------------------
        // @bsistruct
        //---------------------------------------------------------------------------------------
        struct CachedBinder final {
        private:
            PropertyMap const* m_prop = nullptr;
            IECSqlBinder* m_binder = nullptr;

        public:
            CachedBinder(PropertyMap const& prop, IECSqlBinder& binder) : m_prop(&prop), m_binder(&binder) {}
            CachedBinder(CachedBinder const&) = default;
            CachedBinder(CachedBinder&&) = default;
            CachedBinder& operator=(CachedBinder const&) = default;
            CachedBinder& operator=(CachedBinder&&) = default;
            ECPropertyCR GetProperty() const { return m_prop->GetProperty(); }
            PropertyMap const& GetPropertyMap() const { return *m_prop; }
            IECSqlBinder& GetBinder() const { return *m_binder; }
        };

        //---------------------------------------------------------------------------------------
        // @bsistruct
        //---------------------------------------------------------------------------------------
        struct CachedWriteStatement final {
            friend struct MruStatementCache;
            using BinderList = std::vector<CachedBinder>;

        private:
            ClassMap const* m_classMap;
            ECSqlStatement m_stmt;
            BinderList m_propertyBinders = {};
            int m_instanceIdIndex = -1;
            bool m_hasCurrentTimeStampProperty = false;

            // for now us hash table
            std::unordered_map<Utf8String, CachedBinder*> m_propertyIndexMap;
            void BuildPropertyIndexMap(bool addUseJsNameMap);

        public:
            CachedWriteStatement(ClassMap const& cls) : m_classMap(&cls) {}
            Utf8String GetCurrentTimeStampProperty() const;
            bool HasCurrentTimeStampProperty() const { return m_hasCurrentTimeStampProperty; }
            ECClassCR GetClass() const { return m_classMap->GetClass(); }
            ClassMap const& GetClassMap() const { return *m_classMap; }
            ECSqlStatement& GetStatement() { return m_stmt; }
            const CachedBinder* FindBinder(Utf8StringCR name) const;
            const std::vector<CachedBinder>& GetBinders() const { return m_propertyBinders; }
            std::vector<CachedBinder>& GetBinders() { return m_propertyBinders; }
            int GetInstanceIdParameterIndex() const { return m_instanceIdIndex; }
        };

    private:
        std::map<CacheKey, std::unique_ptr<CachedWriteStatement>> m_cache;
        std::vector<CacheKey> m_mru;
        // Incremental update statements that set only some properties, by class, exact class and the indexes of their full-update binders.
        std::map<std::tuple<ECClassId, bool, Utf8String>, std::unique_ptr<CachedWriteStatement>> m_partialCache;
        ECDbCR m_ecdb;
        BeMutex m_mutex;
        uint32_t m_maxCache;
        bool m_addSupportForJsName = true;
        ECSqlStatus PrepareInsert(CachedWriteStatement& cachedStmt);
        ECSqlStatus PrepareUpdate(CachedWriteStatement& cachedStmt, bool exactClass);
        ECSqlStatus PrepareDelete(CachedWriteStatement& cachedStmt, bool exactClass);
        std::unique_ptr<CachedWriteStatement> Prepare(CacheKey key);
        CachedWriteStatement* TryGet(CacheKey key);
        SnappyToBlob m_snappyToBlob;
        SnappyFromBlob m_snappyFromBlob;

    public:
        MruStatementCache(ECDbCR ecdb, uint32_t maxCache) : m_ecdb(ecdb), m_maxCache(maxCache) {
            m_mru.reserve(maxCache);
        }
        void Reset();
        ECDbCR GetECDb() const { return m_ecdb; }
        DbResult WithInsert(ECClassId classId, std::function<DbResult(CachedWriteStatement&)> fn);
        DbResult WithUpdate(ECClassId classId, bool exactClass, std::function<DbResult(CachedWriteStatement&)> fn);
        DbResult WithDelete(ECClassId classId, bool exactClass, std::function<DbResult(CachedWriteStatement&)> fn);
        // The supplied properties of a partial update: binder index in the partial statement and property name in inst.
        // Property names are stored rather than BeJsConst values so N-API handles do not outlive ForEachProperty's HandleScope.
        using PartialProperties = std::vector<std::pair<size_t, Utf8String>>;
        // Calls fn with a statement that updates only the properties that inst supplies. Returns nullopt, without calling fn,
        // when the class has a current-timestamp property (whose base-table trigger must still fire) or the instance supplies
        // no property or a struct object that must be merged with the stored struct.
        // Properties without a binder are ignored, so this must not be used with a UserPropertyHandler.
        std::optional<DbResult> WithPartialUpdate(ECClassId classId, bool exactClass, BeJsConst inst, std::function<DbResult(CachedWriteStatement&, PartialProperties const&)> fn);
    };
    //---------------------------------------------------------------------------------------
    // @bsistruct
    //---------------------------------------------------------------------------------------
    struct BindContext final {
    private:
        InstanceWriter::Impl& m_writer;
        const Options& m_options;
        Utf8String m_error;
        BeJsConst m_instance;

    public:
        BindContext(InstanceWriter::Impl& writer, BeJsConst instance, Options const& opt) : m_options(opt), m_writer(writer), m_instance(instance) {}
        ~BindContext() {
            if (HasError()) {
                m_writer.m_error = m_error;
                LOG.errorv("InstanceWriter error: %s", m_error.c_str());
            }
        }
        Options const& GetOptions() const { return m_options; }
        Utf8StringCR GetLastError() const { return m_error; }
        ECDbCR GetECDb() const { return m_writer.GetECDb(); }
        ECN::ECClassCP FindClass(Utf8StringCR name) const {
            return m_writer.GetECDb().Schemas().FindClass(name);
        }
        bool UseJsNames() const { return m_options.GetUseJsNames(); }
        bool ConvertClassIdsToClassNames() const { return m_options.GetConvertClassIdsToClassNames(); }
        ECSqlStatus NotifyUserProperty(Utf8CP prop, BeJsConst val, InstanceWriter::Impl::MruStatementCache::CachedWriteStatement& stmt) const;
        void SetError(const char* fmt, ...);
        void PrependError(const char* fmt, ...);
        bool HasError() const { return !m_error.empty(); }
        BeJsConst GetInstance() const { return m_instance; }
    };

private:
    MruStatementCache m_cache;
    Utf8String m_error;

    static ECSqlStatus BindDataProperty(BindContext& ctx, ECPropertyCR propMap, IECSqlBinder& binder, BeJsConst val);
    static ECSqlStatus BindNavigationProperty(BindContext& ctx, NavigationECPropertyCR prop, IECSqlBinder& binder, BeJsConst val);
    static ECSqlStatus BindPrimitive(BindContext& ctx, PrimitiveType type, IECSqlBinder& binder, BeJsConst val, Utf8CP propertyName, Utf8StringCR extendType);
    static ECSqlStatus BindPrimitiveArrayProperty(BindContext& ctx, PrimitiveArrayECProperty const& prop, IECSqlBinder& binder, BeJsConst val);
    static ECSqlStatus BindPrimitiveProperty(BindContext& ctx, PrimitiveECPropertyCR prop, IECSqlBinder& binder, BeJsConst val);
    static ECSqlStatus BindRootProperty(BindContext& ctx, PropertyMap const& propMap, IECSqlBinder& binder, BeJsConst val);
    static ECSqlStatus BindStruct(BindContext& ctx, ECStructClassCR structClass, IECSqlBinder& binder, BeJsConst val);
    static ECSqlStatus BindStructArrayProperty(BindContext& ctx, StructArrayECPropertyCR prop, IECSqlBinder& binder, BeJsConst val);
    static ECSqlStatus BindStructProperty(BindContext& ctx, StructECPropertyCR prop, IECSqlBinder& binder, BeJsConst val);
    static ECSqlStatus BindSystemProperty(BindContext& ctx, SystemPropertyMap const& prop, IECSqlBinder& binder, BeJsConst val);

    static bool TryGetECClassId(BindContext& ctx, BeJsConst val, ECClassId& id);
    static bool TryGetECInstanceId(BindContext& ctx, BeJsConst val, ECInstanceId& id);

public:
    Impl(ECDbCR ecdb, uint32_t cacheSize) : m_cache(ecdb, cacheSize) {}
    Impl(Impl const&) = delete;
    Impl& operator=(Impl const&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;
    ~Impl() = default;
    ECDbCR GetECDb() const { return m_cache.GetECDb(); }
    Utf8StringCR GetLastError() const { return m_error; }
    DbResult Insert(BeJsConst inst, InsertOptions const& options, ECInstanceKey& key);
    DbResult Insert(BeJsConst inst, InsertOptions const& options);
    DbResult Update(BeJsConst inst, UpdateOptions const& options);
    DbResult Delete(BeJsConst inst, DeleteOptions const& options);
    DbResult Delete(ECInstanceKeyCR key, DeleteOptions const& options);

    void ToJson(BeJsValue out, ECInstanceId instanceId, ECClassId classId, JsFormat jsFmt) const;
    void ToJson(BeJsValue out, ECInstanceKeyCR key, JsFormat jsFmt) const;
    bool TryGetId(ECInstanceId& instanceId, BeJsConst in, JsFormat jsFmt = JsFormat::Standard) const;
    bool TryGetClassId(ECClassId& classId, BeJsConst in, JsFormat jsFmt = JsFormat::Standard, bool convertClassIdsToClassNames = false) const;
    bool TryGetInstanceKey(ECInstanceKeyR key, BeJsConst in, JsFormat jsFmt = JsFormat::Standard, bool convertClassIdsToClassNames = false) const;
    void Reset();
};

END_BENTLEY_SQLITE_EC_NAMESPACE