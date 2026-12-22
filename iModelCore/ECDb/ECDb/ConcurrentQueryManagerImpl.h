/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#pragma once
#include <ECDb/ConcurrentQueryManager.h>
#include <BeSQLite/CloudSqlite.h>
#include "ECSqlRowRenderer.h"
#include <queue>
#include <map>
#include <thread>
#include <future>
#include <random>
#include <chrono>
#include <iterator>

#define DEFAULT_DONOT_USE_PRIMARY_CONN_TO_PREPARE   false
#define DEFAULT_IGNORE_DELAY                        true
#define DEFAULT_IGNORE_PRIORITY                     false
#define DEFAULT_MONITOR_POLL_INTERVAL               5000 // ms
#define DEFAULT_PROGRESS_OP_COUNT                   5000
#define DEFAULT_QUERY_DELAY_MAX_TIME                std::chrono::seconds(10)
#define DEFAULT_QUOTA_MAX_MEM                       0x800000
#define DEFAULT_QUOTA_MAX_TIME                      std::chrono::seconds(60)
#define DEFAULT_REQUEST_QUERY_SIZE                  2000
#define DEFAULT_SHUTDOWN_WHEN_IDLE_FOR_SECONDS      60*30
#define DEFAULT_STATEMENT_CACHE_SIZE_PER_WORKER     40
#define DEFAULT_WORKER_THREAD_COUNT                 std::min(4u, std::thread::hardware_concurrency())
#define MAX_PROGRESS_OP_COUNT                       50000
#define MAX_REQUEST_QUERY_SIZE                      4000
#define MAX_STATEMENT_CACHE_SIZE_PER_WORKER         100
#define MIN_MONITOR_POLL_INTERVAL                   1000
#define MIN_PROGRESS_OP_COUNT                       500
#define MIN_WORKER_THREAD_COUNT                     1
#define QUERY_WORKER_RESULT_RESERVE_BYTES           1024*4  // 4Kb and its cached buffer on for each thread.
#define V8_MAX_STRING_SIZE                          0x3B9ACA00ul // 1GB - Max string size for V8 
BEGIN_BENTLEY_SQLITE_EC_NAMESPACE
using namespace std::chrono_literals;

using mutex_t = std::mutex;
using guard_t = std::lock_guard<mutex_t>;
using unique_lock_t = std::unique_lock<mutex_t>;
using recursive_mutex_t = std::recursive_mutex;
using recursive_guard_t = std::lock_guard<recursive_mutex_t>;

struct CachedConnection;
struct ConnectionCache;
struct QueryAdaptorCache;
//=======================================================================================
//! @bsiclass
//=======================================================================================
struct ErrorListenerScope final: ECN::IIssueListener {
    private:
        mutable std::string m_lastError;
        ECDb& m_ecdb;
        BeMutexHolder m_lock;
        void _OnIssueReported(ECN::IssueSeverity severity, ECN::IssueCategory category, ECN::IssueType type, ECN::IssueId id, Utf8CP message) const override;
    public:
        explicit ErrorListenerScope (ECDb& ecdb);
        ~ErrorListenerScope();
        std::string const& GetLastError() { return m_lastError; }
};

//=======================================================================================
//! @bsiclass
//=======================================================================================
struct CachedQueryAdaptor final: std::enable_shared_from_this<CachedQueryAdaptor> {
    friend struct CachedConnection;
    friend struct QueryAdaptorCache;
    private:
        ECSqlStatement m_stmt;
        std::unique_ptr<ECSqlRowAdaptor> m_adaptor;
        PreparedECSqlRowRenderer m_rowRenderer;
        std::string m_cachedString;
        ECDb const* m_conn;
        bool m_usePrimaryConn;
        struct Cursor {
            std::string m_id;
            std::string m_query;
            std::string m_args;
            std::string m_restartToken;
            QueryLimit m_nextLimit;
            std::chrono::steady_clock::time_point m_lastUsed;
            bool Matches(ECSqlRequest const&, std::string const& argsKey) const;
            bool IsExpired(std::chrono::seconds timeout) const { return std::chrono::steady_clock::now() - m_lastUsed >= timeout; }
        };
        std::optional<Cursor> m_cursor;
        // Set while an ECSqlStatementLease holds this entry; cleared when it is returned or invalidated.
        QueryAdaptorCache* m_leaseOwner = nullptr;
        uint64_t m_statementId = 0;
        uint64_t m_leaseGeneration = 0;
        bool m_forLease = false;
    public:
        CachedQueryAdaptor() :m_usePrimaryConn(false) {}
        ECSqlStatement& GetStatement() { return m_stmt; }
        bool IsForLease() const { return m_forLease; }
        QueryAdaptorCache* GetLeaseOwner() const { return m_leaseOwner; }
        uint64_t GetStatementId() const { return m_statementId; }
        void Invalidate();
        ECSqlRowAdaptor& GetJsonAdaptor();
        PreparedECSqlRowRenderer& GetRowRenderer() { return m_rowRenderer; }
        std::string& ClearAndGetCachedString() { m_cachedString.clear(); return m_cachedString; }
        bool GetUsePrimaryConn() const { return m_usePrimaryConn; }
        void SetUsePrimaryConn(bool val) { m_usePrimaryConn = val; }
        Db const* GetWorkerConn() const { return m_conn; }
        void SetWorkerConn(ECDb const& conn) { m_conn = &conn; }
        void ReleaseMemory();
        void ReleaseResultMemory();
        bool IsParked() const { return m_cursor.has_value(); }
        bool MatchesCursor(ECSqlRequest const&, std::string const& argsKey) const;
        void Park(ECSqlRequest const&, std::string const& argsKey, uint32_t rowCount);
        void ClearParkedCursor() { m_cursor.reset(); }
        void ResetCursor();
        bool IsCursorExpired(std::chrono::seconds timeout) const;
        bool HasRestartToken(std::string const& token) const { return m_cursor && m_cursor->m_restartToken == token; }
        bool HasCursorId(std::string const& id) const { return m_cursor && !id.empty() && m_cursor->m_id == id; }
        std::shared_ptr<CachedQueryAdaptor> Shared() { return shared_from_this(); }
        static std::shared_ptr<CachedQueryAdaptor> Make() {
            return std::make_shared<CachedQueryAdaptor>();
        }
};

struct RunnableRequestQueue;

struct RunnableRequestQueue;

//=======================================================================================
//! @bsiclass
//=======================================================================================
struct QueryAdaptorCache final {
    friend struct CachedConnection;
    private:
            std::vector<std::shared_ptr<CachedQueryAdaptor>> m_cache;
            // Entries checked out by ECSqlStatementLease; never in m_cache while leased.
            std::vector<std::shared_ptr<CachedQueryAdaptor>> m_leased;
            recursive_mutex_t m_mutex;
            CachedConnection& m_conn;
            uint32_t m_maxEntries;
            uint32_t m_maxCursors;
            std::chrono::seconds m_cursorIdleTimeout;
            uint64_t m_syncedConfigGeneration = 0;
            bool m_hasAttachedData = false;
            uint64_t SyncConfig();
            void CacheStatement(std::shared_ptr<CachedQueryAdaptor> entry);
    public:
        QueryAdaptorCache(CachedConnection& conn);
        ~QueryAdaptorCache(){ InvalidateLeases(); }
        std::shared_ptr<CachedQueryAdaptor> TryGet(Utf8CP ecsql, ECSqlRequest const& request, std::string const& argsKey, bool& resumed, ECSqlStatus& status, std::string& ecsql_error, RunnableRequestQueue& queue, bool & isShutDownInProgress);
        // Leased entries are owned by their leases; only the idle cache is cleared.
        void Reset() { m_cache.clear(); }
        std::shared_ptr<CachedQueryAdaptor> Lease(Utf8CP ecsql, bool logErrors, ECSqlStatus& status, std::string& error);
        void ReturnLease(CachedQueryAdaptor&);
        void InvalidateLeases();
        size_t LeasedCount() const { return m_leased.size(); }
        void ResetCursors() { for (auto const& entry : m_cache) if (entry->IsParked()) entry->ResetCursor(); }
        size_t Size() const { return m_cache.size(); }
        size_t ParkedCount() const { return static_cast<size_t>(std::count_if(m_cache.begin(), m_cache.end(), [](auto const& entry) { return entry->IsParked(); })); }
        CachedConnection& GetConnection() {return m_conn;}
        bool CanPark() const { return m_maxCursors > 0 && !m_hasAttachedData; }
        void RefreshCursorConfig();
        void SetHasAttachedData(bool attached) { m_hasAttachedData = attached; }
        void Park(CachedQueryAdaptor&, ECSqlRequest const&, std::string const& argsKey, uint32_t rowCount);
        bool HasCursor(ECSqlRequest const&, std::string const& argsKey) const;
        void ExpireCursors(QueryRequest const* incoming = nullptr, std::string const& argsKey = "");
        void DropCursors(std::string const& restartToken);
};

//=======================================================================================
// @bsiclass
//=======================================================================================

struct QueryRetryHandler final : BeSQLite::BusyRetry {
    using Ptr = RefCountedPtr<QueryRetryHandler>;
    private:
        std::chrono::milliseconds m_maxTime;
        std::chrono::milliseconds m_sleepTime;
        mutable std::chrono::steady_clock::time_point m_start;
        QueryRetryHandler(std::chrono::milliseconds maxTime, std::chrono::milliseconds sleepTime):
            m_sleepTime(sleepTime),m_maxTime(maxTime) {}
        virtual int _OnBusy(int count) const;
    public:
        static Ptr Create(std::chrono::milliseconds maxTime, std::chrono::milliseconds sleepTime= 100ms) { return new QueryRetryHandler(maxTime, sleepTime); }
};

struct RunnableRequestBase;
//=======================================================================================
//! @bsiclass
//=======================================================================================
struct CachedConnection final : std::enable_shared_from_this<CachedConnection> {
    friend struct QueryAdaptorCache;
    private:
        enum ConnectionAction {
            Opening,
            Closing
        };
        struct FunctionInfo {
            private:
                std::string m_name;
                int m_numArgs;
                DbFunction *m_func;
            public:
                FunctionInfo(std::string name, int numArgs, DbFunction* func): m_name(name), m_numArgs(numArgs), m_func(func) {}
                std::string const& GetName() const {return m_name;}
                int GetNumArgs() const {return m_numArgs;}
                DbFunction* GetFunction() const {return m_func;}
        };

        ConnectionCache& m_cache;
        ECDb m_db;
        recursive_mutex_t m_mutexReq;
        mutex_t m_stepMutex;
        bool m_stepping = false;
        std::unique_ptr<RunnableRequestBase> m_request;
        std::vector<std::string> m_pendingRestarts;
        // Owned routing metadata may be inspected while the worker mutates its statement cache.
        std::vector<CachedQueryAdaptor::Cursor> m_cursorHints;
        bool m_clearCursorsOnCompletion = false;
        uint16_t m_id;
        uint64_t m_dataVersion = 0;
        uint64_t m_syncedConfigGeneration = 0;
        QueryAdaptorCache m_adaptorCache;
        QueryRetryHandler::Ptr m_retryHandler;
        void UpdateSqlFunctions(ConnectionAction);
        CachedConnection(const CachedConnection&)=delete;
        CachedConnection(CachedConnection&&)=delete;
        CachedConnection& operator = (const CachedConnection&)=delete;
        CachedConnection& operator = (CachedConnection&&)=delete;
        std::vector<FunctionInfo> GetPrimaryDbSqlFunctions() const;
        void SetRequest(std::unique_ptr<RunnableRequestBase> request);
        std::unique_ptr<RunnableRequestBase> ClearRequest();
    public:
        CachedConnection(ConnectionCache& cache, uint16_t id):m_cache(cache), m_id(id), m_adaptorCache(*this),m_retryHandler(QueryRetryHandler::Create(60s)){}
        recursive_mutex_t& GetMutex() { return m_mutexReq; }
        QueryAdaptorCache const& GetAdaptorCache() const { return m_adaptorCache; }
        QueryAdaptorCache& GetAdaptorCacheR() { return m_adaptorCache; }
        ~CachedConnection();
        void SyncAttachDbs(std::vector<AttachFileInfo> const* preloadedPrimaryAttachDbs = nullptr);
        ECDB_EXPORT void Execute(std::function<void(QueryAdaptorCache&,RunnableRequestBase&)>, std::unique_ptr<RunnableRequestBase>, std::unique_ptr<RunnableRequestBase>* completedRequest = nullptr);
        void Reset(bool detachDbs);
        void InterruptIf(std::function<bool(RunnableRequestBase const&)>,bool cancel);
        void SetStepping(bool stepping);
        void InterruptDb();
        uint64_t GetSyncedConfigGeneration() const { return m_syncedConfigGeneration; }
        void SetSyncedConfigGeneration(uint64_t gen) { m_syncedConfigGeneration = gen; }
        bool IsSync() const { return m_id == 0; }
        ECDb const& GetPrimaryDb() const;
        ECDb const& GetDb() const {return m_db; }
        ECDb& GetDbR() {return m_db; }
        // Returns the shared schema-source connection used to parse/resolve schemas for worker
        // prepares (lazily created), or nullptr if it cannot be opened. See ConnectionCache.
        CachedConnection* GetSchemaSourceConnection();
        // Reset statements before schemas when the primary or independent observer sees a commit.
        void RefreshIfPrimaryChanged(uint64_t dataVersion);
        void SyncCursorHints();
        bool HasCursor(ECSqlRequest const&, std::string const& argsKey);
        void ExpireCursors(QueryRequest const* incoming = nullptr, std::string const& argsKey = "");
        void ExpireCursors(uint64_t dataVersion);
        uint16_t Id() const { return m_id; }
        std::shared_ptr<CachedConnection> Shared() { return  shared_from_this(); }
        static std::shared_ptr<CachedConnection> Make(ConnectionCache&,uint16_t);
};

//=======================================================================================
//! @bsiclass
//=======================================================================================
struct ConnectionCache final {
    private:
        std::vector<std::shared_ptr<CachedConnection>> m_conns;
        std::shared_ptr<CachedConnection> m_syncConn;
        // Dedicated read-only connection used ONLY to parse/resolve schemas for worker prepares.
        // All workers share its warm schema cache while binding/stepping against their own connection.
        // It is never used to step user queries, so the main thread's primary locks are never involved
        // here, breaking the worker/main-thread deadlock without losing the shared-cache performance.
        std::shared_ptr<CachedConnection> m_schemaConn;
        // Dedicated read-only connection that only steps PRAGMA data_version. Guarded by m_versionMutex
        // (never m_mutex) so version checks do not contend with the pool lock or schema-source prepares.
        std::shared_ptr<CachedConnection> m_observerConn;
        mutex_t m_versionMutex;
        bool m_observerOpenFailed = false;
        ECDb const& m_primaryDb;
        recursive_mutex_t m_mutex;
        recursive_mutex_t m_primaryQueryMutex;
        uint32_t m_poolSize;
        uint64_t m_primaryAttachFileHash = 0;
        uint32_t m_primaryDataVersion = 0; // guarded by m_versionMutex
        int64_t m_observerDataVersion = 0; // guarded by m_versionMutex
        uint64_t m_dataVersion = 0; // guarded by m_versionMutex
        bool m_enableCursors;
        std::atomic_bool m_observerAvailable{false};
        // Guarded by m_mutex, together with m_syncConn.
        bool m_primaryConnectionBlocked = false;
    public:
        ECDB_EXPORT ConnectionCache(ECDb const& primaryDb, uint32_t pool_size);
        // Only read-only, worker-only managers may auto-shutdown. Blocks primary use atomically with that decision.
        ECDB_EXPORT bool TryBlockPrimaryConnectionForShutdown();
        ECDb const& GetPrimaryDb() const { return m_primaryDb; }
        recursive_mutex_t& GetPrimaryQueryMutex() { return m_primaryQueryMutex; }
        ECDB_EXPORT std::shared_ptr<CachedConnection> GetConnection(RunnableRequestBase&);
        ECDB_EXPORT CachedConnection* TryGetSyncConnection();
        // Lazily creates and returns the shared schema-source connection, or nullptr if it cannot be
        // opened (callers then fall back to preparing against the worker's own connection).
        CachedConnection* GetSchemaSourceConnection();
        ECDB_EXPORT void InterruptIf(std::function<bool(RunnableRequestBase const&)> predicate, bool cancel);
        void SyncAttachDbs();
        void ExpireCursors();
        uint64_t GetDataVersion();
        bool GetEnableCursors() const { return m_enableCursors && m_observerAvailable.load(); }
        bool IsCursorRoutingEnabled() const;
        bool HasAvailableConnection();
};

//=======================================================================================
//! @bsiclass
//=======================================================================================
struct RunnableRequestBase {
    private:
        QueryRequest::Ptr m_request;
        uint32_t m_id;
        std::atomic_bool m_isCompleted;
        bool m_isDequeued;
        std::chrono::time_point<std::chrono::steady_clock> m_dequeuedOn;
        std::chrono::time_point<std::chrono::steady_clock> m_submittedOn;
        RunnableRequestQueue& m_queue;
        QueryQuota m_quota;
        std::shared_ptr<std::atomic_bool> m_cancelled;
        uint32_t m_executorId;
        uint32_t m_connId;
        std::atomic_bool m_interrupted;
        std::chrono::steady_clock::duration m_prepareTime;
        CloudSqliteTiming m_cloudTiming;
        std::unique_ptr<CloudSqliteTiming::Scope> m_cloudTimingScope;
        bool m_resumed = false;
        std::optional<std::string> m_argsKey;
        std::optional<std::chrono::steady_clock::time_point> m_cursorAffinityWaitStarted;
        QueryResponse::Ptr m_pendingResponse;
        virtual void _SetResponse(QueryResponse::Ptr response) = 0;
    public:
        static constexpr auto kCursorAffinityWait = 10ms;
        bool ShouldWaitForCursor(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
            if (!m_cursorAffinityWaitStarted)
                m_cursorAffinityWaitStarted = now;
            return now - *m_cursorAffinityWaitStarted < kCursorAffinityWait;
        }
        RunnableRequestBase(RunnableRequestQueue& queue, QueryRequest::Ptr request, QueryQuota quota, uint32_t id)
            :m_queue(queue), m_request(std::move(request)), m_id(id), m_isCompleted(false),m_dequeuedOn(0s),m_isDequeued(false), m_interrupted(false),
             m_quota(quota), m_submittedOn(std::chrono::steady_clock::now()), m_cancelled(std::make_shared<std::atomic_bool>(false)), m_executorId(0), m_connId(0),m_prepareTime(0){}
        virtual ~RunnableRequestBase(){}
        QueryRequest const& GetRequest() const {return *m_request;}
        uint32_t GetId() const {return m_id; }
        ECDB_EXPORT void SetResponse(QueryResponse::Ptr response);
        void StageResponse(QueryResponse::Ptr response);
        void PublishPendingResponse();
        void SetPrepareTime(std::chrono::steady_clock::duration time) { m_prepareTime = time; }
        void BeginCloudSqliteTiming(Db const& db) {
            if (GetRequest().GetKind() == QueryRequest::Kind::ECSql && GetRequest().GetAsConst<ECSqlRequest>().GetCollectCloudSqliteStats()) {
                m_cloudTiming.Reset(true);
                m_cloudTimingScope = std::make_unique<CloudSqliteTiming::Scope>(m_cloudTiming, &db);
            }
        }
        void SetResumed(bool resumed) { m_resumed = resumed; }
        std::string const& GetArgsKey() {
            if (!m_argsKey)
                m_argsKey = GetRequest().GetAsConst<ECSqlRequest>().GetArgs().GetCacheKey();
            return *m_argsKey;
        }
        bool IsCompleted() const {return m_isCompleted.load(); }
        RunnableRequestQueue& GetQueue() { return m_queue;}
        bool IsInterrupted() const { return m_interrupted; }
        void Cancel() { m_cancelled->store(true, std::memory_order_release); }
        bool IsReady() const { return GetTotalTime() >= m_request->GetDelay(); }
        bool IsCancelled () const {return m_cancelled->load(std::memory_order_acquire); }
        std::shared_ptr<std::atomic_bool> GetCancelFlag() const { return m_cancelled; }
        bool IsTimeExceeded() const { return m_quota.MaxTimeAllowed() == 0s ? false : GetTotalTime() >  std::chrono::duration_cast<std::chrono::milliseconds>(m_quota.MaxTimeAllowed());}
        bool IsMemoryExceeded(std::string const& result) const { return m_quota.MaxMemoryAllowed() == 0 ? false : result.size() > m_quota.MaxMemoryAllowed(); }
        bool IsTimeOrMemoryExceeded(std::string const& result) const { return IsTimeExceeded() || IsMemoryExceeded(result);}
        void Interrupt(CachedConnection& conn);
        void OnDequeued()  { m_isDequeued = true; m_dequeuedOn = std::chrono::steady_clock::now(); }
        uint32_t GetExecutorId() const {return m_executorId; }
        uint32_t GetConnectionId() const {return m_connId; }
        void SetExecutorContext(uint32_t executorId, uint32_t connId) { m_executorId = executorId;  m_connId = connId;}
        std::chrono::milliseconds GetTotalTime() const { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - m_submittedOn);}
        std::chrono::duration<double, std::milli> GetTotalTimeForStats() const { return std::chrono::steady_clock::now() - m_submittedOn; }
        // As the logic evidently suggests that this method is used to find the time diff between when the method is called and when the request was dequeued. But that means if the request is not yet dequeued, it should return 0.
        std::chrono::microseconds GetCpuTime() const { return m_isDequeued ? std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - m_dequeuedOn) : std::chrono::microseconds::zero();} 
        QueryResponse::Ptr CreateErrorResponse(QueryResponse::Status status, std::string error) const;
        ECDB_EXPORT QueryResponse::Ptr CreateTimeoutResponse() const;
        QueryResponse::Ptr CreateCancelResponse() const;
        QueryResponse::Ptr CreateBlobIOResponse(std::vector<uint8_t>& meta, bool done, uint32_t rawBlobSize) const;
        QueryResponse::Ptr CreateShutDownResponse() const;
        QueryResponse::Ptr CreateECSqlResponse(std::string& result, ECSqlRowProperty::List& meta, uint32_t rowcount, bool done) const;
        static QueryResponse::Ptr CreateQueueFullResponse() ;

};

//=======================================================================================
//! @bsiclass
//=======================================================================================
struct RunnableRequestWithPromise final : RunnableRequestBase  {
    private:
        std::promise<QueryResponse::Ptr> m_promise;
        virtual void _SetResponse(QueryResponse::Ptr response) override { m_promise.set_value(std::move(response)); }
    public:
        RunnableRequestWithPromise(RunnableRequestQueue& queue, QueryRequest::Ptr request, QueryQuota quota, uint32_t id): RunnableRequestBase(queue, std::move(request), quota, id){}
        virtual ~RunnableRequestWithPromise(){}
        ECDB_EXPORT QueryResponse::Future GetFuture(ConnectionCache* conns = nullptr);
};

//=======================================================================================
//! @bsiclass
//=======================================================================================
struct RunnableRequestWithCallback final : RunnableRequestBase {
    private:
        ConcurrentQueryMgr::OnCompletion m_callback;
        virtual void _SetResponse(QueryResponse::Ptr response) override { m_callback(response); }
    public:
        RunnableRequestWithCallback(RunnableRequestQueue& queue, QueryRequest::Ptr request, QueryQuota quota, uint32_t id, ConcurrentQueryMgr::OnCompletion& callback): RunnableRequestBase(queue, std::move(request), quota, id), m_callback(callback){}
        virtual ~RunnableRequestWithCallback(){}
};

struct QueryExecutor;
//=======================================================================================
//! @bsiclass
//=======================================================================================
struct RunnableRequestQueue final {
    const static uint32_t kDefaultQueueSize = 1024;
    const static uint32_t kMinQueueSize = 40;
    friend struct QueryExecutor;
    friend struct RunnableRequestWithPromise;
    enum class State {
        Paused,
        Stop,
        Running
    };

    private:
        // Futures may outlive the queue. Serialize cancellation and detachment using the queue lock.
        struct CancellationState {
            recursive_mutex_t m_mutex;
            RunnableRequestQueue* m_queue = nullptr;
        };
        std::shared_ptr<CancellationState> m_cancellation = std::make_shared<CancellationState>();
        recursive_mutex_t& m_mutex = m_cancellation->m_mutex;
        std::condition_variable_any m_cond;
        std::atomic<State> m_state;
        uint32_t m_maxQueueSize;
        uint32_t m_nextId;
        QueryQuota m_quota;
        std::vector<std::unique_ptr<RunnableRequestBase>> m_requests;
        ECDbCR m_ecdb;
        std::chrono::seconds m_shutdownWhenIdleFor;
        std::chrono::time_point<std::chrono::steady_clock> m_lastDequeueTime;

    private:
        //! Takes ownership of the request unless the queue is full, then returns false and leaves the request untouched.
        bool TryInsertSorted(ConnectionCache&, std::unique_ptr<RunnableRequestBase>& request);
        uint32_t GetNextId ();
        std::unique_ptr<RunnableRequestBase> Dequeue(ConnectionCache&, std::shared_ptr<CachedConnection>&);
        std::unique_ptr<RunnableRequestBase> WaitForDequeue(ConnectionCache&, std::shared_ptr<CachedConnection>&, bool workerReady);
        QueryQuota AdjustQuota(QueryQuota const& quota) const;
        void ExecuteSynchronously(ConnectionCache&, std::unique_ptr<RunnableRequestBase>);
    public:
        ECDB_EXPORT explicit RunnableRequestQueue(ECDbCR ecdb);
        ~RunnableRequestQueue() { Stop();}
        bool CancelRequest(uint32_t id, ConnectionCache* conns = nullptr);
        ECDbCR GetECDb() const { return m_ecdb; }
        void RemoveIf (std::function<bool(RunnableRequestBase&)> predicate);
        State GetState() const { return m_state.load(); }
        QueryResponse::Future Enqueue(ConnectionCache&,QueryRequest::Ptr);
        void Enqueue(ConnectionCache&,QueryRequest::Ptr, ConcurrentQueryMgr::OnCompletion onComplete);
        uint32_t Count();
        ECDB_EXPORT bool Stop();
        void IfReadyForAutoShutdown(std::function<void()> shutdownCb);
};
//=======================================================================================
//! @bsiclass
//=======================================================================================
struct QueryExecutor final {
    private:
        RunnableRequestQueue& m_queue;
        ConnectionCache m_connCache;
        std::vector<std::thread> m_threads;
        uint32_t m_maxPoolSize;
        std::atomic<uint32_t> m_threadCount;

    public:
        QueryExecutor(RunnableRequestQueue& queue, ECDbCR primaryDb, uint32_t pool_size = 0);
        ~QueryExecutor();
        ConnectionCache& GetConnectionCache() {return m_connCache; }
};

//=======================================================================================
//! @bsiclass
//=======================================================================================
struct QueryHelper final {
    private:
        static std::string FormatQuery(const char* query);
        static void BindLimits(ECSqlStatement& stmt, QueryLimit const& limit);
        static void Execute(QueryAdaptorCache& adaptorCache, CachedQueryAdaptor& cachedAdaptor, std::string const& argsKey, RunnableRequestBase& request);
        static void ReadBlob(ECDbCR conn, RunnableRequestBase& request);
    public:
        ECDB_EXPORT static void Execute(QueryAdaptorCache& adaptorCache, RunnableRequestBase& request);
};

//=======================================================================================
//! @bsiclass
//=======================================================================================
struct QueryResponse::Future::Impl {
    private:
        std::future<QueryResponse::Ptr> m_future;
        std::function<void()> m_cancelCallback;
    public:
        Impl(std::function<void()> cancelCallback, std::future<QueryResponse::Ptr> future): m_cancelCallback(std::move(cancelCallback)), m_future(std::move(future)){}
        void Cancel() { m_cancelCallback();}
        std::future<QueryResponse::Ptr>& GetFuture() {return m_future;}
};

//=======================================================================================
//! @bsiclass
//=======================================================================================
struct QueryMonitor {
    private:
        std::thread m_thread;
        std::condition_variable m_queryMonitorCv;
        std::mutex m_queryMonitorMutex;
        std::atomic_bool m_stop;
        RunnableRequestQueue& m_queue;
        QueryExecutor& m_executor;
        std::chrono::milliseconds m_pollInterval;

    public:
        QueryMonitor(RunnableRequestQueue& queue, QueryExecutor& executor);
        ~QueryMonitor();
};

//=======================================================================================
//! @bsiclass
//=======================================================================================
struct ConcurrentQueryMgr::Impl  {
    private:
        RunnableRequestQueue m_queue;
        QueryExecutor m_executor;
        QueryMonitor m_monitor;
    public:
        Impl(ECDbCR ecdb);
        ~Impl();
        QueryResponse::Future Enqueue(QueryRequest::Ptr request) { return m_queue.Enqueue(m_executor.GetConnectionCache(), std::move(request)); }
        void Enqueue(QueryRequest::Ptr request, OnCompletion completion) { m_queue.Enqueue(m_executor.GetConnectionCache(), std::move(request), completion); }
        std::shared_ptr<CachedQueryAdaptor> LeaseStatement(Utf8CP ecsql, bool logErrors, ECSqlStatus& status, std::string& error, bool& shuttingDown);

};

//=======================================================================================
//! @bsiclass
//=======================================================================================
struct ConcurrentQueryAppData : Db::AppData {
    private:
        mutable ConcurrentQueryMgr m_concurrentQuery;
    public:
        ConcurrentQueryAppData(ECDbCR ecdb):m_concurrentQuery(ecdb){}
        static Db::AppData::Key& GetKey() {
            static Db::AppData::Key s_key;
            return s_key;
        }
        ConcurrentQueryMgr& GetConcurrentQuery() const { return m_concurrentQuery; }
        static RefCountedPtr<ConcurrentQueryAppData> Create(ECDbCR ecdb) {
            return new ConcurrentQueryAppData(ecdb);
        }
};

END_BENTLEY_SQLITE_EC_NAMESPACE
