/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#pragma once
#include <Bentley/Bentley.h>
#include <chrono>
#include <string>
#include <memory>
#include <functional>
#include <future>
#include <map>
#include <BeRapidJson/BeJsValue.h>
BEGIN_BENTLEY_SQLITE_EC_NAMESPACE
using namespace std::chrono_literals;
typedef uint32_t TaskId;
struct ECDb;
struct ECSqlStatement;
struct ECSqlStatus;
struct ECSqlRowAdaptor;
struct JsReadOptions;

//=======================================================================================
// @bsiclass
//=======================================================================================
struct QueryLimit final {
    private:
        static constexpr auto kCount = "count";
        static constexpr auto kOffset = "offset";

        int64_t m_count;
        int64_t m_offset;
    public:
        QueryLimit(int64_t count = -1, int64_t offset = -1) : m_count(count), m_offset(offset) {}
        int64_t GetCount() const noexcept { return m_count; }
        int64_t GetOffset() const noexcept { return m_offset; }
        ECDB_EXPORT void ToJs(BeJsValue&) const;
        ECDB_EXPORT static QueryLimit FromJs(BeJsConst const&) noexcept;

    };

//=======================================================================================
// @bsiclass
//=======================================================================================
struct QueryQuota final {
    private:
        static constexpr auto kTime = "time";
        static constexpr auto kMemory = "memory";
        std::chrono::seconds m_timeLimit;
        uint32_t m_memoryLimit;
    public:
        QueryQuota() : m_timeLimit(0), m_memoryLimit(0) {}
        explicit QueryQuota(unsigned int timeLimit) : m_timeLimit(timeLimit), m_memoryLimit(0) {}
        QueryQuota(std::chrono::seconds timeLimit, uint32_t sizeInBytes) : m_timeLimit(timeLimit), m_memoryLimit(sizeInBytes) {}
        std::chrono::seconds MaxTimeAllowed() const noexcept { return m_timeLimit; }
        uint32_t MaxMemoryAllowed() const noexcept { return m_memoryLimit; }
        bool IsEmpty() const noexcept { return m_memoryLimit == 0 && m_timeLimit == std::chrono::seconds(0); }
        ECDB_EXPORT void ToJs(BeJsValue&) const;
        ECDB_EXPORT static QueryQuota FromJs(BeJsConst const&) noexcept;

    };

//=======================================================================================
// @bsiclass
//=======================================================================================
struct QueryRequest {
    using Ptr = std::unique_ptr<QueryRequest>;
    enum class Kind {
        BlobIO=0,
        ECSql=1,
    };
    private:
        static constexpr auto JQuota = "quota";
        static constexpr auto JPriority = "priority";
        static constexpr auto JKind = "kind";
        static constexpr auto JUsePrimaryConn = "usePrimaryConn";
        static constexpr auto JRestartToken = "restartToken";
        static constexpr auto JDelay = "delay";

        QueryQuota m_quota;
        int32_t m_priority;
        Kind m_kind;
        bool m_usePrimaryConn;
        std::string m_restartToken;
        std::chrono::milliseconds m_delay;

    public:
        QueryRequest(Kind kind):m_usePrimaryConn(false), m_priority(0), m_kind(kind), m_delay(0u) {}
        virtual ~QueryRequest(){}
        ECDB_EXPORT QueryRequest(QueryRequest&&) noexcept;
        ECDB_EXPORT QueryRequest(const QueryRequest&) noexcept;
        ECDB_EXPORT QueryRequest& operator = (QueryRequest&&) noexcept;
        ECDB_EXPORT QueryRequest& operator = (const QueryRequest&) noexcept;

        QueryRequest& SetQuota(QueryQuota quota) noexcept { m_quota = quota; return *this;}
        QueryRequest& SetPriority(int32_t priority) noexcept { m_priority = priority;return *this;}
        QueryRequest& SetUsePrimaryConnection(bool usePrimary) { m_usePrimaryConn = usePrimary; return *this;}
        QueryRequest& SetRestartToken(std::string const& token) { m_restartToken = token; return *this;}
        QueryRequest& SetDelay(std::chrono::milliseconds t) noexcept { m_delay = t; return *this;}
        bool UsePrimaryConnection() const noexcept {return m_usePrimaryConn;}
        std::chrono::milliseconds GetDelay() const { return m_delay; }
        QueryQuota const& GetQuota() const noexcept {return m_quota;}
        std::string const& GetRestartToken() const { return m_restartToken; }
        int32_t GetPriority() const noexcept {return m_priority;}
        Kind GetKind() const noexcept {return m_kind;}
        template <class T>
        T const& GetAsConst() const{
            static_assert(std::is_base_of<QueryRequest, T>::value, "T must inherit from QueryRequest");
           // BeAssert(dynamic_cast<T const*>(this) != nullptr);
            return *static_cast<T const*>(this);
        }
        template <class T>
        T& GetAsRef() {
            static_assert(std::is_base_of<QueryRequest, T>::value, "T must inherit from QueryRequest");
            //BeAssert(dynamic_cast<T*>(this) != nullptr);
            return *static_cast<T*>(this);
        }
        ECDB_EXPORT virtual void FromJs(BeJsConst const& val);
        ECDB_EXPORT static Ptr Deserialize(BeJsValue const& val);
};

//=======================================================================================
// @bsiclass
//=======================================================================================
struct BlobIORequest : public QueryRequest{
    using Ptr = std::unique_ptr<BlobIORequest>;
    private:
        static constexpr auto JClassName = "className";
        static constexpr auto JAccessString = "accessString";
        static constexpr auto JInstanceId = "instanceId";
        static constexpr auto JRange = "range";
        std::string m_className;
        std::string m_accessString;
        uint64_t m_ecInstanceId;
        QueryLimit m_range;
    public:
        BlobIORequest(std::string const& className, std::string const& accessString, uint64_t instanceId, QueryLimit const & range)
            :QueryRequest(Kind::BlobIO), m_className(className), m_accessString(accessString), m_ecInstanceId(instanceId), m_range(range) {}
        virtual ~BlobIORequest(){}
        std::string const& GetClassName() const { return m_className; }
        std::string const& GetAccessString() const { return m_accessString; }
        BeInt64Id GetInstanceId() const { return  BeInt64Id(m_ecInstanceId); }
        QueryLimit const& GetRange() const { return m_range;}
        BlobIORequest& SetRange(QueryLimit const& range) { m_range= range; return *this;}
        ECDB_EXPORT static Ptr MakeRequest(std::string const& className, std::string const& propertyName, uint64_t instanceId) {
            return std::make_unique<BlobIORequest>(className, propertyName, instanceId, QueryLimit());
        }
        ECDB_EXPORT static Ptr MakeRequest(std::string const& className, std::string const& propertyName, uint64_t instanceId, QueryLimit const& range) {
            return std::make_unique<BlobIORequest>(className, propertyName, instanceId, range);
        }
        ECDB_EXPORT virtual void FromJs(BeJsConst const& val) override;
};

//=======================================================================================
// @bsiclass
//=======================================================================================
class ECSqlParams final {
    public:
    class ECSqlParam final {
        public:
            enum class Type {
                Boolean=0,
                Double=1,
                Id=2,
                IdSet=3,
                Integer=4,
                Long=5,
                Null=6,
                Point2d=7,
                Point3d=8,
                String=9,
                Blob=10,
                Struct=11,
            };
        private:
            static constexpr auto Jx = "x";
            static constexpr auto Jy = "y";
            static constexpr auto Jz = "z";
            BeJsDocument m_val;
            Type m_type;
            std::string m_name;
        public:
            ECSqlParam(ECSqlParam && rhs):m_val(std::move(rhs.m_val)), m_type(std::move(rhs.m_type)),m_name(std::move(rhs.m_name)){}
            ECDB_EXPORT ECSqlParam& operator = (ECSqlParam && rhs);
            // BeJsDocument is not copyable, so the value has to be deep-copied explicitly.
            ECSqlParam(const ECSqlParam & rhs): m_type(rhs.m_type),m_name(rhs.m_name){ m_val.From(rhs.m_val); }
            ECDB_EXPORT ECSqlParam& operator = (const ECSqlParam & rhs);
            ECSqlParam():m_type(Type::Null){}
            ECSqlParam(std::string const& name, Type type, BeJsConst val): m_type(type), m_name(name){ m_val.From(val); }
            ECSqlParam(std::string const& name): m_type(Type::Null), m_name(name){}
            ECSqlParam(std::string const& name, BeInt64Id const& val): m_type(Type::Id), m_name(name){ m_val.SetString(val.ToHexStr()); }
            ECSqlParam(std::string const& name, std::string const& val): m_type(Type::String), m_name(name){ m_val.SetString(val); }
            ECSqlParam(std::string const& name, double val): m_type(Type::Double), m_name(name){ m_val = val; }
            ECSqlParam(std::string const& name, int val): m_type(Type::Integer), m_name(name){ m_val = val; }
            ECSqlParam(std::string const& name, bool val): m_type(Type::Boolean), m_name(name){ m_val = val; }
            ECSqlParam(std::string const& name, int64_t val): m_type(Type::Long), m_name(name){ m_val = val; }
            ECSqlParam(std::string const& name, BeIdSet const& val): m_type(Type::IdSet), m_name(name){ m_val.SetString(val.ToCompactString()); }
            ECDB_EXPORT ECSqlParam(std::string const& name, DPoint2d const& val);
            ECDB_EXPORT ECSqlParam(std::string const& name, DPoint3d const& val);
            ECDB_EXPORT ECSqlParam(std::string const& name, bvector<Byte> const& val);
            ~ECSqlParam(){} // Class is final, so not virtual
            ECDB_EXPORT int GetIndex() const;
            bool IsNull() const { return m_type == Type::Null;}
            BeJsConst GetValue() const { return m_val; }
            Type GetType() const { return m_type;}
            std::string const& GetName() const { return m_name; }
            bool IsNamed() const { return GetIndex() == -1;}
            bool IsIndexed() const { return !IsNamed(); }
            ECDB_EXPORT BeInt64Id GetValueId() const;
            ECDB_EXPORT std::string GetValueString() const;
            ECDB_EXPORT double GetValueDouble() const;
            ECDB_EXPORT int64_t GetValueLong() const;
            ECDB_EXPORT int GetValueInt() const;
            ECDB_EXPORT bool GetValueBool() const;
            ECDB_EXPORT DPoint2d GetValuePoint2d() const;
            ECDB_EXPORT DPoint3d GetValuePoint3d() const;
            ECDB_EXPORT bvector<Byte> GetValueBlob() const;
            //! Throws std::runtime_error if the value is malformed or holds more than ECSqlParams::MaxIdSetCount Ids.
            ECDB_EXPORT BeIdSet GetValueIdSet() const;
    };
    private:
        static constexpr auto JType = "type";
        static constexpr auto JValue = "value";
        std::map<std::string, ECSqlParam> m_params;
    public:
        //! Maximum number of Ids that the IdSet parameters bound to one statement may hold in total.
        static constexpr uint64_t MaxIdSetCount = 1000000;
        ECSqlParams(){}
        ECSqlParams(ECSqlParams && rhs): m_params(std::move(rhs.m_params)) {}
        ECSqlParams(const ECSqlParams& rhs): m_params(rhs.m_params) {}
        ECDB_EXPORT ECSqlParams& operator = (ECSqlParams && rhs);
        ECDB_EXPORT ECSqlParams& operator = (const ECSqlParams & rhs);
        explicit ECSqlParams(BeJsConst v) { FromJs(v); }
        ~ECSqlParams(){} // Class is final, so not virtual
        bool IsEmpty() const { return m_params.size() == 0; }
        size_t Count() const { return m_params.size(); }
        auto& GetParam(std::string const& name) { return m_params[name]; }
        auto& GetParam(int index) { return m_params[std::to_string(index)]; }
        ECSqlParams& BindBlob(std::string const& name, bvector<Byte> const& val) { m_params[name] = ECSqlParam(name, val); return *this;}
        ECSqlParams& BindBool(std::string const& name, bool val) { m_params[name] = ECSqlParam(name, val); return *this;}
        ECSqlParams& BindDouble(std::string const& name, double val) { m_params[name] = ECSqlParam(name, val); return *this;}
        ECSqlParams& BindId(std::string const& name, BeInt64Id val) { m_params[name] = ECSqlParam(name, val); return *this;}
        ECSqlParams& BindIdSet(std::string const& name, BeIdSet const& val) { m_params[name] = ECSqlParam(name, val); return *this;}
        ECSqlParams& BindInt(std::string const& name, int val) { m_params[name] = ECSqlParam(name, val); return *this;}
        ECSqlParams& BindLong(std::string const& name, int64_t val) { m_params[name] = ECSqlParam(name, val); return *this;}
        ECSqlParams& BindNull(std::string const& name) { m_params[name] = ECSqlParam(name); return *this;}
        ECSqlParams& BindPoint2d(std::string const& name, DPoint2dCR val) { m_params[name] = ECSqlParam(name, val); return *this;}
        ECSqlParams& BindPoint3d(std::string const& name, DPoint3dCR val) { m_params[name] = ECSqlParam(name, val); return *this;}
        ECSqlParams& BindString(std::string const& name, std::string const& val)  { m_params[name] = ECSqlParam(name, val); return *this;}
        ECSqlParams& BindBlob(int index, bvector<Byte> const& val) { BindBlob(std::to_string(index), val); return *this;}
        ECSqlParams& BindBool(int index, bool val) { BindBool(std::to_string(index), val); return *this;}
        ECSqlParams& BindDouble(int index, double val) { BindDouble(std::to_string(index), val); return *this;}
        ECSqlParams& BindId(int index, BeInt64Id val) { BindId(std::to_string(index), val); return *this;}
        ECSqlParams& BindIdSet(int index, BeIdSet const& val) { BindIdSet(std::to_string(index), val); return *this;}
        ECSqlParams& BindInt(int index, int val) { BindInt(std::to_string(index), val); return *this;}
        ECSqlParams& BindLong(int index, int64_t val) { BindLong(std::to_string(index), val); return *this;}
        ECSqlParams& BindNull(int index) { BindNull(std::to_string(index)); return *this;}
        ECSqlParams& BindPoint2d(int index, DPoint2dCR val) { BindPoint2d(std::to_string(index), val); return *this;}
        ECSqlParams& BindPoint3d(int index, DPoint3dCR val) { BindPoint3d(std::to_string(index), val); return *this;}
        ECSqlParams& BindString(int index, std::string const& val) { BindString(std::to_string(index), val); return *this;}
        ECDB_EXPORT void ToJs(BeJsValue val);
        ECDB_EXPORT void FromJs(BeJsConst val);
        ECDB_EXPORT std::vector<std::string> GetKeys() const;
        ECDB_EXPORT bool TryBindTo(ECSqlStatement& stmt, std::string& err) const;
        //! Binds one parameter. IdSet values are counted without being expanded, and fail to bind if they hold more than
        //! @p idSetBudget Ids, which is reduced by the count on success. Share one budget, starting at MaxIdSetCount, across
        //! all parameters of a statement.
        ECDB_EXPORT static bool TryBindParameter(ECSqlStatement& stmt, std::string const& name, ECSqlParam::Type type, BeJsConst value, uint64_t& idSetBudget, std::string& err);
        //! Counts the Ids in a compact ("+1*3+2") or readable ("1-3,5") Id set string, as accepted by BeIdSet::FromString,
        //! without expanding it. Readable ranges are counted without removing duplicates. Returns false, with @p err set, if
        //! the string is malformed, or if the Ids it encodes or their count would overflow 64 bits.
        ECDB_EXPORT static bool TryCountIdSet(Utf8CP idSet, uint64_t& count, std::string& err);
        ECDB_EXPORT std::string GetCacheKey() const;
};

//=======================================================================================
// @bsiclass
//=======================================================================================
struct ECSqlRequest : public QueryRequest{
    using Ptr = std::unique_ptr<ECSqlRequest>;
    enum class ECSqlValueFormat {
        ECSqlNames = 0,
        JsNames = 1
    };
    private:
        static constexpr auto JQuery = "query";
        static constexpr auto JArgs = "args";
        static constexpr auto JSuppressLogErrors = "suppressLogErrors";
        static constexpr auto JIncludeMetaData = "includeMetaData";
        static constexpr auto JAbbreviateBlobs = "abbreviateBlobs";
        static constexpr auto JConvertClassIdsToClassNames = "convertClassIdsToClassNames";
        static constexpr auto JLimit = "limit";
        static constexpr auto JValueFormat = "valueFormat";
        static constexpr auto JCursorId = "cursorId";
        std::string m_query;
        std::string m_cursorId;
        ECSqlParams m_args;
        QueryLimit m_limit;
        bool m_abbreviateBlobs;
        bool m_suppressLogErrors;
        bool m_includeMetaData;
        bool m_collectCloudSqliteStats = false;
        bool m_convertClassIdsToClassNames;
        bool m_doNotConvertClassIdsToClassNamesWhenAliased;
        ECSqlValueFormat m_valueFmt;
    public:
        ECSqlRequest(std::string const& query, ECSqlParams&& args)
            :QueryRequest(Kind::ECSql), m_query(query), m_args(std::move(args)),m_abbreviateBlobs(false), m_suppressLogErrors(false),m_includeMetaData(true), m_convertClassIdsToClassNames(false), m_doNotConvertClassIdsToClassNamesWhenAliased(true), m_valueFmt(ECSqlValueFormat::ECSqlNames){}
        virtual ~ECSqlRequest(){}
        std::string const& GetQuery() const { return m_query; }
        std::string const& GetCursorId() const { return m_cursorId; }
        ECSqlRequest& SetCursorId(std::string const& id) { m_cursorId = id; return *this; }
        ECSqlParams const& GetArgs() const { return  m_args; }
        ECSqlParams const& GetArgsR() { return  m_args; }
        bool GetAbbreviateBlobs() const {return m_abbreviateBlobs; }
        bool GetSuppressLogErrors() const {return m_suppressLogErrors; }
        bool GetIncludeMetaData() const {return m_includeMetaData; }
        bool GetCollectCloudSqliteStats() const { return m_collectCloudSqliteStats; }
        bool GetConvertClassIdsToClassNames() const {return m_convertClassIdsToClassNames; }
        bool GetDoNotConvertClassIdsToClassNamesWhenAliased() const { return m_doNotConvertClassIdsToClassNamesWhenAliased; }
        QueryLimit const& GetLimit() const {return m_limit;}
        ECSqlValueFormat GetValueFormat() const { return m_valueFmt; }
        ECSqlRequest& SetValueFmt(ECSqlValueFormat fmt) noexcept { m_valueFmt = fmt; return *this;}
        ECSqlRequest& SetLimit(QueryLimit limit) noexcept { m_limit = limit; return *this;}
        ECSqlRequest& SetAbbreviateBlobs(bool abbreviateBlobs) { m_abbreviateBlobs = abbreviateBlobs; return *this;}
        ECSqlRequest& SetSuppressLogErrors(bool suppressLogErrors) { m_suppressLogErrors = suppressLogErrors; return *this;}
        ECSqlRequest& SetIncludeMetaData(bool includeMetaData) { m_includeMetaData = includeMetaData; return *this;}
        ECSqlRequest& SetCollectCloudSqliteStats(bool enabled) { m_collectCloudSqliteStats = enabled; return *this; }
        ECSqlRequest& SetConvertClassIdsToClassNames(bool convertClassIdsToClassNames) { m_convertClassIdsToClassNames = convertClassIdsToClassNames; return *this;}
        ECSqlRequest& SetArgs(BeJsConst args) { m_args.FromJs(args); return *this;}
        ECSqlRequest& SetArgs(ECSqlParams const& args) { m_args = args; return *this;}
        static Ptr MakeRequest(std::string const& query) {
            return std::make_unique<ECSqlRequest>(query, ECSqlParams());
        }
        static Ptr MakeRequest(std::string const& query, ECSqlParams&& args) {
            return std::make_unique<ECSqlRequest>(query, std::move(args));
        }
        static Ptr MakeRequest(std::string const& query, ECSqlParams& args) {
            return std::make_unique<ECSqlRequest>(query, std::move(args));
        }
        ECDB_EXPORT virtual void FromJs(BeJsConst const& val) override;
};

//=======================================================================================
// @bsiclass
//=======================================================================================
struct QueryResponse : std::enable_shared_from_this<QueryResponse> {
    using Ptr = std::shared_ptr<QueryResponse>;
    enum class Kind {
        BlobIO=0,
        ECSql=1,
        NoResult=2,
    };
    struct Future final {
        struct Impl; //std::future not compitable with /clr
        private:
            Impl* m_impl;
            Future(Future&) = delete;
            Future& operator =( const Future&) = delete;
        public:
            ECDB_EXPORT Future(Future&&);
            ECDB_EXPORT Future& operator =(Future&&);
            Future(Impl* imp): m_impl(imp){}
            ECDB_EXPORT ~Future();
            ECDB_EXPORT void Cancel();
            ECDB_EXPORT void Wait();
            ECDB_EXPORT bool Valid();
            ECDB_EXPORT Ptr Get();

    };
    struct Stats {
        private:
            static constexpr auto kCpuTime = "cpuTime";
            static constexpr auto kTotalTime = "totalTime";
            static constexpr auto kTimeLimit = "timeLimit";
            static constexpr auto kMemLimit = "memLimit";
            static constexpr auto kMemUsed = "memUsed";
            static constexpr auto kPrepareTime = "prepareTime";
            std::chrono::microseconds m_cpuTime;
            std::chrono::duration<double, std::milli> m_totalTime;
            std::chrono::milliseconds m_timeLimit;
            std::chrono::duration<double, std::milli> m_prepareTime;
            uint32_t m_memLimit;
            uint32_t m_memUsed;
            bool m_resumed = false;
            std::string m_cloudSqliteTimingState;
            double m_downloadTime = 0;
            double m_executionTime = 0;
            uint64_t m_downloadBlocks = 0;
            uint64_t m_downloadBytes = 0;
        public:
            Stats():m_cpuTime(0ms),m_totalTime(0ms), m_timeLimit(0ms),m_prepareTime(0),m_memLimit(0), m_memUsed(0){}
            Stats(std::chrono::microseconds cpuTime, std::chrono::duration<double, std::milli> totalTime, uint32_t memUsed, QueryQuota const& quota, std::chrono::duration<double, std::milli> prepareTime, bool resumed = false):
                m_cpuTime(cpuTime), m_totalTime(totalTime),
                m_timeLimit(std::chrono::duration_cast<std::chrono::milliseconds>(quota.MaxTimeAllowed())), m_prepareTime(prepareTime),
                m_memLimit(quota.MaxMemoryAllowed()),m_memUsed(memUsed),m_resumed(resumed){}
            virtual ~Stats(){}
            std::chrono::microseconds CpuTime() const { return m_cpuTime;}
            std::chrono::milliseconds TotalTime() const { return std::chrono::duration_cast<std::chrono::milliseconds>(m_totalTime);}
            std::chrono::milliseconds TimeLimit() const { return m_timeLimit;}
            std::chrono::milliseconds PrepareTime() const { return std::chrono::duration_cast<std::chrono::milliseconds>(m_prepareTime);}
            void SetCloudSqliteTiming(Utf8CP state, double downloadTime = 0, double executionTime = 0, uint64_t downloadBlocks = 0, uint64_t downloadBytes = 0) {
                m_cloudSqliteTimingState = state;
                m_downloadTime = downloadTime;
                m_executionTime = executionTime;
                m_downloadBlocks = downloadBlocks;
                m_downloadBytes = downloadBytes;
            }
            uint32_t MemLimit() const { return m_memLimit;}
            uint32_t MemUsed() const { return m_memUsed;}
            bool Resumed() const { return m_resumed; }
            ECDB_EXPORT void ToJs(BeJsValue&) const;
    };
    enum class Status {
        Done = 1,  // query ran to completion.
        Cancel = 2, // Requested by user.
        Partial = 3, // query was running but ran out of quota.
        Timeout = 4, // query time quota expired while it was in queue.
        QueueFull = 5, // could not submit the query as queue was full.
        ShuttingDown = 6, // shutdown in progress.
        Error = 100, // generic error
        Error_ECSql_PreparedFailed = Error + 1, // ecsql prepared failed
        Error_ECSql_StepFailed = Error + 2, // ecsql step failed
        Error_ECSql_RowToJsonFailed = Error + 3, // ecsql failed to serialized row to json.
        Error_ECSql_BindingFailed = Error + 4, // ecsql binding failed.
        Error_BlobIO_OpenFailed = Error + 5, // class or property or instance specified was not found or property as not of type blob.
        Error_BlobIO_OutOfRange = Error + 6, // range specified is invalid based on size of blob.
    };
    private:
        static constexpr auto JStatus = "status";
        static constexpr auto JError = "error";
        static constexpr auto JStats = "stats";
        static constexpr auto JKind = "kind";
        Status m_status;
        std::string m_error;
        Stats m_stats;
        Kind m_kind;
    public:
        QueryResponse(Kind kind, Stats stats, Status status, std::string error): m_status(status),m_kind(kind), m_stats(stats), m_error(error) {}
        virtual ~QueryResponse(){}
        Status GetStatus() const noexcept {return m_status;}
        std::string const& GetError() const noexcept {return m_error;}
        Stats const& GetStats() const { return m_stats; }
        void SetCloudSqliteTiming(Utf8CP state, double downloadTime = 0, double executionTime = 0, uint64_t downloadBlocks = 0, uint64_t downloadBytes = 0) {
            m_stats.SetCloudSqliteTiming(state, downloadTime, executionTime, downloadBlocks, downloadBytes);
        }
        bool IsDone() const noexcept { return m_status == Status::Done;}
        bool IsPartial() const noexcept { return m_status == Status::Partial;}
        bool IsSuccess() const noexcept { return m_status == Status::Done || m_status == Status::Partial;}
        bool IsError() const noexcept {return !IsSuccess();}
        Kind GetKind() const {return m_kind;}
        ECDB_EXPORT static Utf8CP StatusToString(QueryResponse::Status status);
        template <class T>
        T const& GetAsConst() const{
            static_assert(std::is_base_of<QueryResponse, T>::value, "T must inherit from QueryResponse");
           // BeAssert(dynamic_cast<T*>(this) != nullptr);
            return *static_cast<T const*>(this);
        }
        template <class T>
        T& GetAsRef() {
            static_assert(std::is_base_of<QueryResponse, T>::value, "T must inherit from QueryResponse");
            //BeAssert(dynamic_cast<T*>(this) != nullptr);
            return *static_cast<T*>(this);
        }
        ECDB_EXPORT void virtual ToJs(BeJsValue& v, bool includeData) const;
};


//=======================================================================================
// @bsiclass
//=======================================================================================
struct ECSqlResponse final : public QueryResponse{
    using Ptr = std::shared_ptr<ECSqlResponse>;
    static constexpr auto JData = "data";
    private:
        static constexpr auto JRowCount = "rowCount";
        static constexpr auto JMeta = "meta";
        std::string m_dataJson;
        uint32_t m_rowCount;
        ECSqlRowProperty::List m_properties;
    public:
        ECSqlResponse(Stats stats, Status status, std::string error, std::string & data, ECSqlRowProperty::List& meta, uint32_t rowCount)
            :QueryResponse(Kind::ECSql,stats, status, error), m_dataJson(std::move(data)), m_properties(std::move(meta)),m_rowCount(rowCount) {}
        virtual ~ECSqlResponse(){}
        ECSqlRowProperty::List const& GetProperties() const { return m_properties; }
        std::string const& asJsonString() const {return m_dataJson; }
        uint32_t GetRowCount() const {return m_rowCount;}
        ECDB_EXPORT void virtual ToJs(BeJsValue& v, bool includeData) const override;
};

//=======================================================================================
// @bsiclass
//=======================================================================================
struct BlobIOResponse : public QueryResponse {
    using Ptr = std::shared_ptr<BlobIOResponse>;
    static constexpr auto JData = "data";
    static constexpr auto JBlobSize = "rawBlobSize";
    private:
        std::vector<uint8_t> m_buffer;
        uint32_t m_rawBlobSize;
    public:
        BlobIOResponse(Stats stats, Status status, std::string error, std::vector<uint8_t>& buffer, uint32_t rawBlobSize)
            : QueryResponse(Kind::BlobIO,stats, status, error), m_buffer(std::move(buffer)), m_rawBlobSize(rawBlobSize){}
        virtual ~BlobIOResponse(){}
        uint8_t const* GetData() const { return &m_buffer[0]; }
        uint32_t GetLength() const {return (uint32_t)m_buffer.size(); }
        uint32_t GetRawBlobSize() const {return m_rawBlobSize;}
        ECDB_EXPORT void virtual ToJs(BeJsValue& v, bool includeData) const override;
};

struct CachedQueryAdaptor;

//=======================================================================================
//! A primary-connection ECSqlStatement leased from the ConcurrentQuery statement cache so it can be
//! stepped synchronously on the thread that owns the primary connection. Releasing or destroying the
//! lease resets the statement and returns it to the cache. While leased, the statement is never handed
//! to another caller. Shutting down the ConcurrentQueryMgr (e.g. ECDb::ClearECDbCache or closing the db)
//! finalizes the statement, after which GetStatement() returns nullptr.
// @bsiclass
//=======================================================================================
struct ECSqlStatementLease final {
    private:
        std::shared_ptr<CachedQueryAdaptor> m_entry;
        ECSqlStatementLease(ECSqlStatementLease const&) = delete;
        ECSqlStatementLease& operator=(ECSqlStatementLease const&) = delete;
    public:
        explicit ECSqlStatementLease(std::shared_ptr<CachedQueryAdaptor> entry) : m_entry(std::move(entry)) {}
        ECDB_EXPORT ~ECSqlStatementLease();
        //! Returns the leased statement, or nullptr if the lease was released or invalidated.
        ECDB_EXPORT ECSqlStatement* GetStatement() const;
        //! Unique id of the prepared statement; changes whenever the cache prepares a new statement.
        ECDB_EXPORT uint64_t GetStatementId() const;
        //! Configures the cached adaptor and renderer for this lease. Returns nullptr for an invalidated lease.
        ECDB_EXPORT ECSqlRowAdaptor* ConfigureRowAdaptor(JsReadOptions const&);
        //! Returns the adaptor, or nullptr if the lease was released or invalidated.
        ECDB_EXPORT ECSqlRowAdaptor* GetRowAdaptor() const;
        enum class JsonRowResult { Success, RequiresDirectRendering, SizeLimitExceeded };
        //! Appends strict JSON without reserving output beyond maxBytes (including existing buffer contents).
        //! On any non-success result, discard partial output and render the current row directly.
        ECDB_EXPORT JsonRowResult WriteRowAsJson(rapidjson::StringBuffer&, size_t maxBytes);
        ECDB_EXPORT void Release();
};

//=======================================================================================
// @bsiclass
//=======================================================================================
struct ConcurrentQueryMgr final {
    using OnCompletion=std::function<void(QueryResponse::Ptr)>;
    using Ptr = std::unique_ptr<ConcurrentQueryMgr>;
    enum class ClearCacheOption { Yes, No};
    enum class DetachAttachDbs { Yes, No};
    struct Config final {
         static constexpr auto JThreads = "workerThreads";
         static constexpr auto JQueueSize = "requestQueueSize";
         static constexpr auto JIgnorePriority = "ignorePriority";
         static constexpr auto JQuota = "globalQuota";
         static constexpr auto JIgnoreDelay = "ignoreDelay";
         static constexpr auto JDoNotUsePrimaryConnToPrepare = "doNotUsePrimaryConnToPrepare";
         static constexpr auto JAutoShutdownWhenIdleForSeconds = "autoShutdownWhenIdleForSeconds";
         static constexpr auto JStatementCacheSizePerWorker = "statementCacheSizePerWorker";
         static constexpr auto JMonitorPollInterval = "monitorPollInterval";
         static constexpr auto JMemoryMapFileSize = "memoryMapFileSize";
         static constexpr auto JCacheSizeInKB = "cacheSizeInKB";
         static constexpr auto JProgressOpCount = "progressOpCount";
         static constexpr auto JEnableCursors = "enableCursors";
         static constexpr auto JMaxCursorsPerWorker = "maxCursorsPerWorker";
         static constexpr auto JCursorIdleTimeout = "cursorIdleTimeout";
     private:
         QueryQuota m_quota;
         uint32_t m_workerThreadCount;
         uint32_t m_requestQueueSize;
         bool m_ignorePriority;
         bool m_ignoreDelay;
         // Deprecated/no-op: worker connections prepare against a shared, dedicated schema-source
         // connection now (falling back to their own connection), see QueryAdaptorCache::TryGet.
         // Retained only for backward-compatible config (de)serialization.
         bool m_doNotUsePrimaryConnToPrepare;
         uint32_t m_statementCacheSizePerWorker;
         std::chrono::milliseconds m_monitorPollInterval;
         std::chrono::seconds m_autoShutdownWhenIdleForSeconds;
         static Config From(std::string const& json);
         uint32_t m_memoryMapFileSize;
         std::optional<uint32_t> m_cacheSizeInKB;
         static Config s_config;
         uint32_t m_progressOpCount;
         bool m_enableCursors = true;
         int32_t m_maxCursorsPerWorker = -1;
         std::chrono::seconds m_cursorIdleTimeout = 30s;
     public:
        ECDB_EXPORT Config();
        ECDB_EXPORT bool Equals(Config const& rhs) const;
        bool operator==(Config const& rhs) { return Equals(rhs); }
        QueryQuota const& GetQuota() const { return m_quota; }
        uint32_t GetWorkerThreadCount() const { return m_workerThreadCount; }
        uint32_t GetRequestQueueSize() const { return m_requestQueueSize; }
        bool GetIgnorePriority() const { return m_ignorePriority; }
        bool GetIgnoreDelay() const { return m_ignoreDelay; }
        uint32_t GetProgressOpCount() const { return m_progressOpCount; }
        bool GetDoNotUsePrimaryConnToPrepare() const { return m_doNotUsePrimaryConnToPrepare; }
        std::chrono::milliseconds GetMonitorPollInterval() const { return m_monitorPollInterval; }
        uint32_t GetStatementCacheSizePerWorker() const { return m_statementCacheSizePerWorker; }
        std::chrono::seconds GetAutoShutdownWhenIdleForSeconds() const { return m_autoShutdownWhenIdleForSeconds; }
        uint32_t GetMemoryMapFileSize() const { return m_memoryMapFileSize; }
        std::optional<uint32_t> GetCacheSizeInKB() const { return m_cacheSizeInKB; }
        //! Sets the page-cache target in KiB for new secondary connections; the default is not overridden.
        ECDB_EXPORT Config& SetCacheSizeInKB(uint32_t cacheSizeInKB);
        bool GetEnableCursors() const { return m_enableCursors; }
        int32_t GetMaxCursorsPerWorker() const { return m_maxCursorsPerWorker; }
        std::chrono::seconds GetCursorIdleTimeout() const { return m_cursorIdleTimeout; }
        Config& SetEnableCursors(bool enabled) { m_enableCursors = enabled; return *this; }
        Config& SetMaxCursorsPerWorker(int32_t count) { m_maxCursorsPerWorker = count; return *this; }
        Config& SetCursorIdleTimeout(std::chrono::seconds timeout) { m_cursorIdleTimeout = timeout; return *this; }
        Config& SetProgressOpCount(uint32_t progressOpCount) { m_progressOpCount = progressOpCount; return *this;}
        Config& SetIgnoreDelay(bool ignoreDelay) {
            m_ignoreDelay = ignoreDelay;
            return *this;
        }
        Config& SetMonitorPollInterval(std::chrono::milliseconds monitorPollInterval) {
            m_monitorPollInterval = monitorPollInterval;
            return *this;
        }
        Config& SetMemoryMapFileSize(uint32_t memoryMapFileSize) {
            m_memoryMapFileSize = memoryMapFileSize;
            return *this;
        }
        Config& SetQuota(QueryQuota const& quota) { m_quota = quota; return *this; }
        Config& SetWorkerThreadCount(uint32_t workerThreadCount) { m_workerThreadCount = workerThreadCount; return *this;}
        Config& SetRequestQueueSize(uint32_t requestQueueSize) { m_requestQueueSize = requestQueueSize; return *this;}
        Config& SetIgnorePriority(bool ignorePriority) { m_ignorePriority = ignorePriority; return *this;}
        //! @deprecated No longer consulted. Worker connections prepare against a shared, dedicated
        //! schema-source connection (with their own connection as a fallback) to avoid an AB-BA lock
        //! ordering deadlock with the primary connection. Kept for backward-compatible config
        //! serialization only; calling it has no effect on behavior.
        Config& SetDoNotUsePrimaryConnToPrepare(bool doNotUsePrimaryConnToPrepare) { m_doNotUsePrimaryConnToPrepare = doNotUsePrimaryConnToPrepare; return *this;}
        //! Applies only to read-only managers that have not used the primary connection for queries or statement leases.
        Config& SetAutoShutdownWhenIdleForSeconds(std::chrono::seconds autoShutdownWhenIdleForSeconds) { m_autoShutdownWhenIdleForSeconds = autoShutdownWhenIdleForSeconds; return *this;}
        Config& SetStatementCacheSizePerWorker(uint32_t statementCacheSizePerWorker) { m_statementCacheSizePerWorker = statementCacheSizePerWorker; return *this;}

        bool IsDefault() const { return this == &Config::GetDefault() || Config::GetDefault().Equals(*this);}
        ECDB_EXPORT static Config const& GetDefault();
        ECDB_EXPORT static Config GetFromEnv();

        ECDB_EXPORT static Config Get();
        ECDB_EXPORT static Config Reset(std::optional<Config> conf);

        ECDB_EXPORT static Config From(BeJsValue);
        ECDB_EXPORT void To(BeJsValue) const;
        void Reset() { *this = GetDefault(); }
    };
    public:
        struct Impl; // prevent circular dependency on ECDb
    private:
        Impl* m_impl;
        ConcurrentQueryMgr(const ConcurrentQueryMgr&) = delete;
        ConcurrentQueryMgr& operator = (const ConcurrentQueryMgr&) = delete;
        ConcurrentQueryMgr(ConcurrentQueryMgr&&) = delete;
        ConcurrentQueryMgr& operator = (ConcurrentQueryMgr&&) = delete;
    public:
        ECDB_EXPORT ConcurrentQueryMgr(ECDb const&);
        ECDB_EXPORT ~ConcurrentQueryMgr();
        ECDB_EXPORT QueryResponse::Future Enqueue(QueryRequest::Ptr);
        ECDB_EXPORT void Enqueue(QueryRequest::Ptr, OnCompletion);

        // change config
        ECDB_EXPORT static void WithInstance(ECDb const&, std::function<void(ConcurrentQueryMgr&)>);
        ECDB_EXPORT static void Shutdown(ECDbCR ecdb);
        //! Role of a secondary connection created by ConcurrentQueryMgr.
        enum class ConnectionRole {
            Worker,
            SchemaSource,
            Observer,
        };
        //! Non-virtual extension hooks registered per primary ECDb to initialize secondary connections
        //! and attach per-worker thread RAII state without modifying ECDb's vtable.
        struct ExtensionHooks final {
            using OnConnectionOpened = std::function<void(ECDbR conn, ConnectionRole role)>;
            using CreateWorkerContext = std::function<std::shared_ptr<void>()>;
            std::string m_key;
            OnConnectionOpened m_onConnectionOpened;
            CreateWorkerContext m_createWorkerContext;
        };
        ECDB_EXPORT static void RegisterExtensionHooks(ECDbCR ecdb, ExtensionHooks hooks);
        //! Leases a cached primary-connection statement for synchronous stepping on the thread that owns the
        //! primary connection. Returns nullptr and sets @p status and @p error if the ECSQL cannot be prepared.
        ECDB_EXPORT static std::unique_ptr<ECSqlStatementLease> LeaseStatement(ECDbCR ecdb, Utf8CP ecsql, bool logErrors, ECSqlStatus& status, std::string& error);
};

//=======================================================================================
// @bsiclass
//=======================================================================================
struct ECSqlReader {
    struct Row {
        enum class Format {
            UseJsonName,
            UseName
        };
        private:
            BeJsConst m_row;
            ECSqlRowProperty::List const& m_columns;
            ECDB_EXPORT BeJsConst GetValue(int index) const;
            ECDB_EXPORT BeJsConst GetValue(std::string const& name) const;
        public:
            Row(BeJsConst row, ECSqlRowProperty::List const& cols):m_row(row), m_columns(cols){}
            ECSqlRowProperty const& GetProperty(int index) const { return m_columns[index]; }
            ECSqlRowProperty const& GetProperty(std::string const& name) const {return m_columns[name]; }
            //=========
            BeJsConst operator [] (std::string const& col) const { return GetValue(col);}
            BeJsConst operator [] (ECSqlRowProperty const& col) const { return GetValue(col.GetIndex());}
            BeJsConst operator [] (int col) const { return GetValue(col); }
            //=========
            size_t Count() const { return m_columns.size();}
            ECDB_EXPORT BeJsDocument ToJson(Format fmt = Format::UseJsonName) const;
    };
    private:
        ConcurrentQueryMgr& m_mgr;
        int64_t m_globalOffset;
        ECSqlParams m_args;
        BeJsDocument m_rows;
        ECSqlRowProperty::List m_columns;
        std::string m_ecsql;
        std::string m_cursorId;
        bool m_done;
        BeJsConst::ArrayIndex m_it;
    private:
        uint32_t Read();
    public:
        ECDB_EXPORT ECSqlReader(ConcurrentQueryMgr& mgr, std::string ecsql, ECSqlParams const& args = ECSqlParams());
        ECSqlParams const& GetArgs() const {return m_args;}
        ECSqlRowProperty::List const& GetColumns() const { return m_columns; }
        //! Returns a view valid until the reader loads another batch or is destroyed.
        Row GetRow() const { return Row(m_rows[m_it],m_columns);}
        ECDB_EXPORT bool Next();
};

END_BENTLEY_SQLITE_EC_NAMESPACE
