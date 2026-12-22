/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include "ECDbPch.h"
#include <regex>
#include <string>
#include <ECObjects/ECJsonUtilities.h>
#include <Bentley/Logging.h>
#include <GeomSerialization/GeomSerializationApi.h>
#include <GeomSerialization/GeomLibsSerialization.h>
#include <optional>
#include <mutex>
#include <cstddef>
#include <cmath>

BEGIN_BENTLEY_SQLITE_EC_NAMESPACE
using namespace std::chrono_literals;
using namespace std::chrono;
#define LIMIT_VAR_COUNT "sys_ecdb_count"
#define LIMIT_VAR_OFFSET "sys_ecdb_offset"

static NativeLogging::CategoryLogger s_logger("ECDb.ConcurrentQuery");

#ifndef NDEBUG
    #define log_trace(...) s_logger.tracev(__VA_ARGS__)
    #define log_debug(...) s_logger.debugv(__VA_ARGS__)
#else
    #define log_trace(...)
    #define log_debug(...)
#endif

#define log_info(...)  s_logger.infov(__VA_ARGS__)
#define log_warn(...)  s_logger.warningv(__VA_ARGS__)
#define log_error(...) s_logger.errorv(__VA_ARGS__)

static Utf8String GetTimestamp() {
    return DateTime::GetCurrentTime().ToTimestampString();
}

// Reserved connection id for the shared schema-source connection. Worker connections are numbered
// 1..poolSize and the synchronous connection is 0, so UINT16_MAX never collides with either and the
// schema-source connection is never handed out by ConnectionCache::GetConnection().
static constexpr uint16_t SCHEMA_SOURCE_CONN_ID = UINT16_MAX;
// Reserved connection id for the data-  observer connection. Only steps PRAGMA data_version.
static constexpr uint16_t OBSERVER_CONN_ID = UINT16_MAX - 1;

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
int QueryRetryHandler::_OnBusy(int count) const {
    const auto kFailWithBusyError = 0;
    const auto kRetryOperation = 1;
    if (count <= 1) {
        m_start = std::chrono::steady_clock::now();
        return kRetryOperation;
    }
    if (m_maxTime != 0s) {
        const auto timeElapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - m_start);
        if (timeElapsed > m_maxTime) {
            return kFailWithBusyError;
        }
    }
    std::this_thread::sleep_for(m_sleepTime);
    std::this_thread::yield();
    return kRetryOperation;
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
uint64_t QueryAdaptorCache::SyncConfig() {
    const uint64_t primaryConfigGen = m_conn.GetPrimaryDb().GetECSqlConfig().GetGeneration();
    if (m_syncedConfigGeneration != primaryConfigGen) {
        {
            recursive_guard_t lock(m_conn.GetMutex());
            m_cache.clear();
            m_conn.SyncCursorHints();
        }
        if (!m_conn.IsSync()) {
            m_conn.GetDbR().GetECSqlConfig().CopyDynamicSettingsFrom(m_conn.GetPrimaryDb().GetECSqlConfig());
        }
        m_syncedConfigGeneration = primaryConfigGen;
    }
    return primaryConfigGen;
}

void QueryAdaptorCache::CacheStatement(std::shared_ptr<CachedQueryAdaptor> entry) {
    // PRAGMAs have no native statement: their side effects and results are computed at prepare time.
    if (m_maxEntries == 0 || Utf8String::IsNullOrEmpty(entry->GetStatement().GetNativeSql()))
        return;
    while (m_cache.size() >= m_maxEntries) {
        auto idle = std::find_if(m_cache.rbegin(), m_cache.rend(), [](auto const& cached) { return !cached->IsParked(); });
        if (idle == m_cache.rend())
            m_cache.pop_back();
        else
            m_cache.erase(std::next(idle).base());
    }
    m_cache.insert(m_cache.begin(), std::move(entry));
}

std::shared_ptr<CachedQueryAdaptor> QueryAdaptorCache::TryGet(Utf8CP ecsql, ECSqlRequest const& request, std::string const& argsKey, bool& resumed, ECSqlStatus& status, std::string& ecsql_error, RunnableRequestQueue& queue, bool& isShutDownInProgress) {
    const auto usePrimaryConn = request.UsePrimaryConnection();
    const auto suppressLogError = request.GetSuppressLogErrors();
    resumed = false;
    const uint64_t primaryConfigGen = SyncConfig();
    ExpireCursors(&request, argsKey);
    auto const hashCode = ECSqlStatement::GetHashCode(ecsql);
    auto sameQuery = [&](std::shared_ptr<CachedQueryAdaptor> const& entry) {
        return !entry->IsForLease() && entry->GetUsePrimaryConn() == usePrimaryConn && entry->GetStatement().GetHashCode() == hashCode && strcmp(entry->GetStatement().GetECSql(), ecsql) == 0;
    };
    auto iter = std::find_if(m_cache.begin(), m_cache.end(), [&](auto const& entry) {
        return sameQuery(entry) && entry->MatchesCursor(request, argsKey);
    });
    resumed = iter != m_cache.end();
    if (!resumed)
        iter = std::find_if(m_cache.begin(), m_cache.end(), [&](auto const& entry) { return sameQuery(entry) && !entry->IsParked(); });

    if (iter != m_cache.end()) {
        std::shared_ptr<CachedQueryAdaptor> entry = (*iter);
        if (m_cache.front().get() != entry.get()) {
            m_cache.erase(iter);
            m_cache.insert(m_cache.begin(), entry);
        }
        if (resumed) {
            entry->ClearParkedCursor();
        } else {
            entry->GetStatement().Reset();
            entry->GetStatement().ClearBindings();
        }
        return entry;
    }

    auto newCachedAdaptor = CachedQueryAdaptor::Make();
    newCachedAdaptor->SetWorkerConn(m_conn.GetDb());
    newCachedAdaptor->SetUsePrimaryConn(usePrimaryConn);

    if (usePrimaryConn) {
        // When using primary connection, we must hold the ECDb mutex to serialize access
        // to the primary's issue listener and schema manager.
        BeMutex& ecdbMutex = m_conn.GetPrimaryDb().GetImpl().GetMutex();
        while(!ecdbMutex.try_lock()) {
            if(queue.GetState() == RunnableRequestQueue::State::Stop) {
                status = ECSqlStatus::Error;
                isShutDownInProgress = true;
                ecsql_error = "Queue is shut down, cannot go ahead with the request.";
                return nullptr;
            }
            std::this_thread::yield();
        }
        ErrorListenerScope err_scope(const_cast<ECDb&>(m_conn.GetPrimaryDb()));
        status = newCachedAdaptor->GetStatement().Prepare(m_conn.GetPrimaryDb(), ecsql, !suppressLogError);
        if (status != ECSqlStatus::Success) {
            ecsql_error = err_scope.GetLastError();
            ecdbMutex.unlock();
            return nullptr;
        }
        ecdbMutex.unlock();
    } else {
        // For worker connections, parse/resolve schemas against a dedicated, shared schema-source
        // connection (a warm cache shared by all workers) while binding/stepping against the worker's
        // own read-only connection. This restores the shared-cache performance of the old design
        // without the deadlock: the schema-source connection has its own ECDb impl mutex and its own
        // SQLite handle, both disjoint from the primary's. The main thread's deadlock partner
        // (primary SQLite mutex held by sqlite3_step + primary ECDb mutex needed by ExtractInstFunc)
        // therefore never shares a lock with this prepare path. The schema-source connection is never
        // stepped with ExtractInstFunc, so it has no SQLite->ECDb ordering of its own either.
        //
        // Invalidation invariant: the shared schema cache must only be cleared when no worker is
        // stepping against it (in-flight row adaptors hold raw references into it). All schema changes
        // on the primary go through ECDb::ClearECDbCache, which calls ConcurrentQueryMgr::Shutdown --
        // draining/joining all workers and tearing down this whole connection cache (including the
        // schema-source connection) -- before the primary's own schema manager is cleared. The
        // schema-source connection is therefore rebuilt fresh on the next query, and we never clear its
        // cache here. (Pure data-version changes that do NOT touch schema go through the per-request
        // CachedConnection::Execute refresh on the worker connection; the shared schema cache stays
        // valid because the schema is unchanged.) The schema-source connection also carries no attached
        // table spaces, so queries that target one (or are otherwise invalid against it) fall back to
        // the worker's own connection below.
        bool preparedAgainstSchemaSource = false;
        if (CachedConnection* schemaSource = m_conn.GetSchemaSourceConnection()) {
            ECDb const& schemaDb = schemaSource->GetDb();
            // Serialize access to the shared schema cache on the schema-source connection's OWN ECDb
            // impl mutex (a std::recursive_mutex, so the dispatcher's inner locks on the same thread are
            // fine). This is a different mutex than the primary's, so it cannot form an AB-BA cycle with
            // the main thread. Hold it across the whole prepare so concurrent worker prepares can't
            // interleave their lazy schema loads.
            BeMutex& schemaMutex = schemaDb.GetImpl().GetMutex();
            while (!schemaMutex.try_lock()) {
                if (queue.GetState() == RunnableRequestQueue::State::Stop) {
                    status = ECSqlStatus::Error;
                    isShutDownInProgress = true;
                    ecsql_error = "Queue is shut down, cannot go ahead with the request.";
                    return nullptr;
                }
                std::this_thread::yield();
            }
            {
                // RAII unlock so the shared schema mutex is released on every exit path, including an
                // exception thrown from schema loading (which would otherwise leak the lock and wedge
                // all future worker prepares).
                struct SchemaLockGuard final { BeMutex& m_mutex; ~SchemaLockGuard() { m_mutex.unlock(); } } guard{ schemaMutex };
                // Re-check shutdown now that we hold the schema mutex: Shutdown() may have arrived
                // while we were spinning to acquire it. Bail before starting a (potentially slow)
                // Prepare so we don't stall Shutdown() under concurrent prepare load. The guard above
                // releases the mutex on this early return. Mirrors the primary-conn spin path.
                if (queue.GetState() == RunnableRequestQueue::State::Stop) {
                    status = ECSqlStatus::Error;
                    isShutDownInProgress = true;
                    ecsql_error = "Queue is shut down, cannot go ahead with the request.";
                    return nullptr;
                }
                if (schemaSource->GetSyncedConfigGeneration() != primaryConfigGen) {
                    schemaSource->GetDbR().GetECSqlConfig().CopyDynamicSettingsFrom(m_conn.GetPrimaryDb().GetECSqlConfig());
                    schemaSource->SetSyncedConfigGeneration(primaryConfigGen);
                }
                // Suppress logging on this attempt: a failure is expected for queries targeting an
                // attached table space (the schema-source connection has none) or for genuinely invalid
                // ECSQL; both are retried against the worker's own connection below, which reports
                // errors normally.
                CloudSqliteTiming::Scope schemaTiming(schemaDb);
                status = newCachedAdaptor->GetStatement().Prepare(schemaDb.Schemas(), m_conn.GetDb(), ecsql, false);
            }
            preparedAgainstSchemaSource = status == ECSqlStatus::Success;
        }

        if (!preparedAgainstSchemaSource) {
            // Either the shared schema-source connection is unavailable, or the ECSQL could not be
            // prepared against it (attached table space, or a genuine error). Prepare against the
            // worker's own connection, which has the synced attachments and reports errors normally.
            // This never touches the primary's locks, so it remains deadlock-free. (Slower than the
            // shared path, but only for these uncommon queries, and the result is then cached.)
            ErrorListenerScope err_scope(const_cast<ECDb&>(m_conn.GetDb()));
            status = newCachedAdaptor->GetStatement().Prepare(m_conn.GetDb(), ecsql, !suppressLogError);
            if (status != ECSqlStatus::Success) {
                ecsql_error = err_scope.GetLastError();
                return nullptr;
            }
        }
    }

    CacheStatement(newCachedAdaptor);
    return newCachedAdaptor;
}

static std::atomic<uint64_t> s_nextLeasedStatementId{0};

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void CachedQueryAdaptor::Invalidate() {
    m_leaseOwner = nullptr;
    m_adaptor.reset();
    m_cursor.reset();
    m_stmt.Finalize();
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
std::shared_ptr<CachedQueryAdaptor> QueryAdaptorCache::Lease(Utf8CP ecsql, bool logErrors, ECSqlStatus& status, std::string& error) {
    BeAssert(m_conn.IsSync());
    uint64_t generation;
    std::shared_ptr<CachedQueryAdaptor> entry;
    {
        recursive_guard_t lock(m_conn.GetMutex());
        generation = SyncConfig();
        auto const hashCode = ECSqlStatement::GetHashCode(ecsql);
        auto iter = std::find_if(m_cache.begin(), m_cache.end(), [&](auto const& cached) {
            return cached->IsForLease() && cached->GetStatement().GetHashCode() == hashCode && strcmp(cached->GetStatement().GetECSql(), ecsql) == 0;
        });
        if (iter != m_cache.end()) {
            entry = std::move(*iter);
            m_cache.erase(iter);
            entry->m_leaseOwner = this;
            m_leased.push_back(entry);
            status = ECSqlStatus::Success;
            return entry;
        }
    }

    if (entry == nullptr) {
        // Prepare without holding the connection mutex: Shutdown holds the primary mutex while tearing this cache down.
        entry = CachedQueryAdaptor::Make();
        entry->SetWorkerConn(m_conn.GetDb());
        entry->SetUsePrimaryConn(true);
        entry->m_forLease = true;
        entry->m_leaseGeneration = generation;
        ECDb& primaryDb = const_cast<ECDb&>(m_conn.GetPrimaryDb());
        ErrorListenerScope errScope(primaryDb);
        status = entry->GetStatement().Prepare(primaryDb, ecsql, logErrors);
        if (status != ECSqlStatus::Success) {
            error = errScope.GetLastError();
            return nullptr;
        }
        entry->m_statementId = ++s_nextLeasedStatementId;
    }

    recursive_guard_t lock(m_conn.GetMutex());
    entry->m_leaseOwner = this;
    m_leased.push_back(entry);
    status = ECSqlStatus::Success;
    return entry;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void QueryAdaptorCache::ReturnLease(CachedQueryAdaptor& entry) {
    recursive_guard_t lock(m_conn.GetMutex());
    auto iter = std::find_if(m_leased.begin(), m_leased.end(), [&](auto const& leased) { return leased.get() == &entry; });
    if (iter == m_leased.end())
        return;

    auto returned = std::move(*iter);
    m_leased.erase(iter);
    returned->m_leaseOwner = nullptr;
    // A nested query can change the config while this statement is checked out.
    if (returned->m_leaseGeneration != m_conn.GetPrimaryDb().GetECSqlConfig().GetGeneration())
        return;
    returned->GetStatement().Reset();
    returned->GetStatement().ClearBindings();
    CacheStatement(std::move(returned));
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void QueryAdaptorCache::InvalidateLeases() {
    // Runs while the connection cache is torn down; leases keep their entries but can no longer step them.
    for (auto const& entry : m_leased)
        entry->Invalidate();
    m_leased.clear();
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ECSqlRowAdaptor& CachedQueryAdaptor::GetJsonAdaptor() {
    if (!m_adaptor) {
        // GetECDb() is the shared preparation connection; rendering must use worker-local
        // schema lookup and decompression state instead of serializing on its mutex.
        auto const& renderDb = m_usePrimaryConn ? *m_stmt.GetECDb() : *m_conn;
        m_adaptor = std::make_unique<ECSqlRowAdaptor>(renderDb);
    }
    return *m_adaptor.get();
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
bool CachedQueryAdaptor::Cursor::Matches(ECSqlRequest const& request, std::string const& argsKey) const {
    return !request.UsePrimaryConnection() &&
        m_id == request.GetCursorId() &&
        m_query == request.GetQuery() && m_args == argsKey &&
        m_nextLimit.GetOffset() == std::max<int64_t>(0, request.GetLimit().GetOffset()) &&
        m_nextLimit.GetCount() == (request.GetLimit().GetCount() < 0 ? -1 : request.GetLimit().GetCount());
}

bool CachedQueryAdaptor::MatchesCursor(ECSqlRequest const& request, std::string const& argsKey) const {
    return m_cursor && m_cursor->Matches(request, argsKey);
}

void CachedQueryAdaptor::Park(ECSqlRequest const& request, std::string const& argsKey, uint32_t rowCount) {
    auto count = request.GetLimit().GetCount();
    auto offset = std::max<int64_t>(0, request.GetLimit().GetOffset());
    // Do not retain the VM once its finite LIMIT has been consumed, or overflow an offset.
    if ((count >= 0 && count <= rowCount) || offset > std::numeric_limits<int64_t>::max() - rowCount) {
        ResetCursor();
        return;
    }
    m_cursor = Cursor{request.GetCursorId(), request.GetQuery(), argsKey, request.GetRestartToken(),
        QueryLimit(count < 0 ? -1 : count - rowCount, offset + rowCount), std::chrono::steady_clock::now()};
    ReleaseResultMemory();
}

void CachedQueryAdaptor::ResetCursor() {
    m_cursor.reset();
    m_stmt.Reset();
    m_stmt.ClearBindings();
}

bool CachedQueryAdaptor::IsCursorExpired(std::chrono::seconds timeout) const {
    return m_cursor && m_cursor->IsExpired(timeout);
}

void CachedQueryAdaptor::ReleaseResultMemory() {
    m_cachedString.clear();
    m_cachedString.shrink_to_fit();
}

bool QueryAdaptorCache::HasCursor(ECSqlRequest const& request, std::string const& argsKey) const {
    return std::any_of(m_cache.begin(), m_cache.end(), [&](auto const& entry) {
        return !entry->IsCursorExpired(m_cursorIdleTimeout) && entry->MatchesCursor(request, argsKey);
    });
}

void QueryAdaptorCache::ExpireCursors(QueryRequest const* incoming, std::string const& argsKey) {
    RefreshCursorConfig();
    ECSqlRequest const* incomingECSql = incoming && incoming->GetKind() == QueryRequest::Kind::ECSql ? &incoming->GetAsConst<ECSqlRequest>() : nullptr;
    for (auto const& entry : m_cache) {
        if (!entry->IsParked())
            continue;
        bool restarted = incoming && !incoming->GetRestartToken().empty() && entry->HasRestartToken(incoming->GetRestartToken()) &&
            (incomingECSql == nullptr || !entry->MatchesCursor(*incomingECSql, argsKey));
        // A reader issues one page at a time, so a non-matching page with the same cursor id means
        // the reader moved on (reset/seek); its old cursor can never be resumed.
        bool superseded = incomingECSql != nullptr && entry->HasCursorId(incomingECSql->GetCursorId()) && !entry->MatchesCursor(*incomingECSql, argsKey);
        if (entry->IsCursorExpired(m_cursorIdleTimeout) || restarted || superseded)
            entry->ResetCursor();
    }
}

void QueryAdaptorCache::DropCursors(std::string const& restartToken) {
    for (auto const& entry : m_cache)
        if (entry->HasRestartToken(restartToken))
            entry->ResetCursor();
}

void QueryAdaptorCache::Park(CachedQueryAdaptor& adaptor, ECSqlRequest const& request, std::string const& argsKey, uint32_t rowCount) {
    RefreshCursorConfig();
    if (!CanPark() || request.UsePrimaryConnection() ||
        adaptor.GetStatement().TryGetParameterIndex(LIMIT_VAR_COUNT) <= 0 ||
        adaptor.GetStatement().TryGetParameterIndex(LIMIT_VAR_OFFSET) <= 0) {
        adaptor.ResetCursor();
        return;
    }
    uint32_t parked = 0;
    for (auto const& entry : m_cache)
        if (entry.get() != &adaptor && entry->IsParked())
            ++parked;
    for (auto it = m_cache.rbegin(); parked >= m_maxCursors && it != m_cache.rend(); ++it) {
        if (it->get() != &adaptor && (*it)->IsParked()) {
            (*it)->ResetCursor();
            --parked;
        }
    }
    adaptor.Park(request, argsKey, rowCount);
}

void CachedQueryAdaptor::CachedQueryAdaptor::ReleaseMemory() {
    ResetCursor();
    m_rowRenderer = PreparedECSqlRowRenderer();
    m_adaptor.reset();
    ReleaseResultMemory();
    if (m_conn){
        m_conn->FreeMemory();
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void CachedConnection::SyncAttachDbs(std::vector<AttachFileInfo> const* preloadedPrimaryAttachDbs) {
    if (IsSync())
        return;

    // Acquire primary attachment list outside m_mutexReq (or use preloaded snapshot from ConnectionCache)
    // to preserve lock order: m_primaryQueryMutex -> m_mutex -> m_mutexReq.
    std::vector<AttachFileInfo> localPrimaryAttachDbs;
    if (preloadedPrimaryAttachDbs == nullptr) {
        recursive_guard_t primaryLock(m_cache.GetPrimaryQueryMutex());
        localPrimaryAttachDbs = GetPrimaryDb().GetAttachedDbs();
        preloadedPrimaryAttachDbs = &localPrimaryAttachDbs;
    }

    recursive_guard_t lock(m_mutexReq);
    if (m_request != nullptr || !m_db.IsDbOpen()) {
        // cannot sync attach dbs if request is pending.
        return;
    }

    // simple fast way to verify if attach file have changed or not.
    const auto& primaryAttachDbs = *preloadedPrimaryAttachDbs;
    m_adaptorCache.SetHasAttachedData(std::any_of(primaryAttachDbs.begin(), primaryAttachDbs.end(), [](auto const& file) {
        return file.m_type != AttachFileType::Main && file.m_type != AttachFileType::Temp && file.m_type != AttachFileType::SchemaSync;
    }));
    const auto thisAttachDbs = GetDb().GetAttachedDbs();
    std::once_flag cachedClearFlag;
    auto reset = [&]() {
        m_adaptorCache.Reset();
        SyncCursorHints();
        m_db.ClearECDbCache();
    };

    // detach dbs that does not exist on primary connection
    for (auto& attachFile : thisAttachDbs) {
        if (attachFile.m_type == AttachFileType::Main || attachFile.m_type == AttachFileType::Temp) {
            continue;
        }

        BeAssert(attachFile.m_type != AttachFileType::SchemaSync);

        auto it = std::find_if(primaryAttachDbs.begin(), primaryAttachDbs.end(),
        [&attachFile](auto& primaryAttach) {
            return primaryAttach.m_alias.EqualsIAscii(attachFile.m_alias) &&
                primaryAttach.m_fileName.EqualsIAscii(attachFile.m_fileName);
        });

        if (it == primaryAttachDbs.end()) {
            std::call_once(cachedClearFlag, reset);
            if (attachFile.m_type == AttachFileType::ECChangeCache)
                m_db.DetachChangeCache();
            else
                m_db.DetachDb(attachFile.m_alias.c_str());
        }
    }

    // attach dbs that exist on primary connection but not on cached connection.
    for (auto& attachFile : primaryAttachDbs) {
        if (attachFile.m_type == AttachFileType::SchemaSync || attachFile.m_type == AttachFileType::Main || attachFile.m_type == AttachFileType::Temp) {
            continue;
        }

        auto it = std::find_if(thisAttachDbs.begin(), thisAttachDbs.end(),
        [&attachFile](auto& thisAttach) {
            return thisAttach.m_alias.EqualsIAscii(attachFile.m_alias) && thisAttach.m_fileName.EqualsIAscii(attachFile.m_fileName);
        });

        if (it == thisAttachDbs.end()) {
            std::call_once(cachedClearFlag, reset);
            if (attachFile.m_type == AttachFileType::ECChangeCache)
                m_db.AttachChangeCache(BeFileName(attachFile.m_fileName.c_str()));
            else
                m_db.AttachDb(attachFile.m_fileName.c_str(), attachFile.m_alias.c_str());
        }
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void CachedConnection::Execute(std::function<void(QueryAdaptorCache&,RunnableRequestBase&)> cb, std::unique_ptr<RunnableRequestBase> request, std::unique_ptr<RunnableRequestBase>* completedRequest) {
    // Drop this connection's caches if the primary's file data version changed (schema import /
    // changeset apply) so the worker re-prepares against current schemas.
    // A query executor thread must never let an exception escape: an unhandled exception on a worker
    // thread terminates the process, and the request's promise would never be satisfied, so callers
    // blocked in Future::Get()/Wait() would hang forever. Convert any failure into an error response.
    auto finishRequest = [&]() {
        auto done = ClearRequest();
        if (completedRequest != nullptr)
            *completedRequest = std::move(done);
        else if (done != nullptr)
            done->PublishPendingResponse();
    };
    try {
        auto dataVersion = m_cache.GetDataVersion();
        SyncAttachDbs();
        {
            recursive_guard_t lock(m_mutexReq);
            SetRequest(std::move(request));
            RefreshIfPrimaryChanged(dataVersion);
        }
        cb(m_adaptorCache, *m_request);
        finishRequest();
        return;
    } catch (std::exception const& ex) {
        {
            recursive_guard_t lock(m_mutexReq);
            m_adaptorCache.Reset();
        }
        if (m_request != nullptr && !m_request->IsCompleted())
            m_request->StageResponse(m_request->CreateErrorResponse(QueryResponse::Status::Error, ex.what()));
        else if (request != nullptr && !request->IsCompleted()) {
            request->StageResponse(request->CreateErrorResponse(QueryResponse::Status::Error, ex.what()));
            SetRequest(std::move(request));
        }
        log_error("%s unhandled exception while executing query: %s", GetTimestamp().c_str(), ex.what());
    } catch (...) {
        {
            recursive_guard_t lock(m_mutexReq);
            m_adaptorCache.Reset();
        }
        if (m_request != nullptr && !m_request->IsCompleted())
            m_request->StageResponse(m_request->CreateErrorResponse(QueryResponse::Status::Error, "unknown error while executing query"));
        else if (request != nullptr && !request->IsCompleted()) {
            request->StageResponse(request->CreateErrorResponse(QueryResponse::Status::Error, "unknown error while executing query"));
            SetRequest(std::move(request));
        }
        log_error("%s unhandled non-standard exception while executing query.", GetTimestamp().c_str());
    }
    finishRequest();
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
std::unique_ptr<RunnableRequestBase> CachedConnection::ClearRequest() {
    recursive_guard_t lock(m_mutexReq);
    // Only drop retained cursors; keep the prepared statements so later queries avoid a re-prepare.
    if (m_clearCursorsOnCompletion || (m_request && (m_request->IsCancelled() || m_request->IsInterrupted())))
        m_adaptorCache.ResetCursors();
    for (auto const& token : m_pendingRestarts)
        m_adaptorCache.DropCursors(token);
    m_pendingRestarts.clear();
    m_clearCursorsOnCompletion = false;
    SyncCursorHints();
    return std::move(m_request);
}

void CachedConnection::SyncCursorHints() {
    recursive_guard_t lock(m_mutexReq);
    size_t hints = 0;
    for (auto const& entry : m_adaptorCache.m_cache) {
        if (!entry->m_cursor)
            continue;
        if (hints < m_cursorHints.size())
            m_cursorHints[hints] = *entry->m_cursor;
        else
            m_cursorHints.push_back(*entry->m_cursor);
        ++hints;
    }
    m_cursorHints.resize(hints);
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void CachedConnection::SetRequest(std::unique_ptr<RunnableRequestBase> request) {
    recursive_guard_t lock(m_mutexReq);
    m_request= std::move(request);
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void CachedConnection::InterruptIf(std::function<bool(RunnableRequestBase const&)> cb, bool cancel) {
    recursive_guard_t lock(m_mutexReq);
    if (m_request != nullptr && !m_request->IsCompleted()) {
        if (cb(*m_request)) {
            if (cancel) {
                m_request->Cancel();
            }
            m_request->Interrupt(*this);
        }
    }
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void CachedConnection::SetStepping(bool stepping) {
    guard_t lock(m_stepMutex);
    m_stepping = stepping;
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void CachedConnection::InterruptDb() {
    guard_t lock(m_stepMutex);
    if (m_stepping && m_db.IsDbOpen()) {
        m_db.Interrupt();
    }
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
CachedConnection::~CachedConnection() {
    m_adaptorCache.InvalidateLeases();
    if (m_id != OBSERVER_CONN_ID)
        UpdateSqlFunctions(ConnectionAction::Closing);
    m_adaptorCache.Reset();
    m_db.CloseDb();
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void CachedConnection::Reset(bool detachDbs) {
    recursive_guard_t lock(m_mutexReq);
    m_adaptorCache.Reset();
    SyncCursorHints();
    m_db.ClearECDbCache();
    if (detachDbs) {
        m_db.DetachChangeCache();
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void CachedConnection::RefreshIfPrimaryChanged(uint64_t dataVersion) {
    if (!m_db.IsDbOpen())
        return;

    if (dataVersion > m_dataVersion) {
        // Row adaptors hold schema references; destroy them before clearing the schema cache.
        m_adaptorCache.Reset();
        SyncCursorHints();
        m_db.ClearECDbCache();
        m_db.ClearDbCache();
        m_dataVersion = dataVersion;
    }
}

bool CachedConnection::HasCursor(ECSqlRequest const& request, std::string const& argsKey) {
    recursive_guard_t lock(m_mutexReq);
    if (m_request == nullptr)
        return m_adaptorCache.HasCursor(request, argsKey);
    if (m_clearCursorsOnCompletion)
        return false;
    auto timeout = ConcurrentQueryMgr::Config::Get().GetCursorIdleTimeout();
    return std::any_of(m_cursorHints.begin(), m_cursorHints.end(), [&](auto const& cursor) {
        return !cursor.IsExpired(timeout) && cursor.Matches(request, argsKey) &&
            std::find(m_pendingRestarts.begin(), m_pendingRestarts.end(), cursor.m_restartToken) == m_pendingRestarts.end();
    });
}

void CachedConnection::ExpireCursors(QueryRequest const* incoming, std::string const& argsKey) {
    recursive_guard_t lock(m_mutexReq);
    if (m_request == nullptr) {
        m_adaptorCache.ExpireCursors(incoming, argsKey);
        SyncCursorHints();
    } else if (incoming && !incoming->GetRestartToken().empty() &&
        std::find(m_pendingRestarts.begin(), m_pendingRestarts.end(), incoming->GetRestartToken()) == m_pendingRestarts.end()) {
        // Never touch statements being stepped by another thread, or accumulate unbounded restart tokens.
        if (m_pendingRestarts.size() < MAX_STATEMENT_CACHE_SIZE_PER_WORKER)
            m_pendingRestarts.push_back(incoming->GetRestartToken());
        else
            m_clearCursorsOnCompletion = true;
    }
}

void CachedConnection::ExpireCursors(uint64_t dataVersion) {
    recursive_guard_t lock(m_mutexReq);
    if (m_request == nullptr) {
        RefreshIfPrimaryChanged(dataVersion);
        m_adaptorCache.ExpireCursors();
        SyncCursorHints();
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
CachedConnection* CachedConnection::GetSchemaSourceConnection() { return m_cache.GetSchemaSourceConnection(); }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void CachedConnection::UpdateSqlFunctions(ConnectionAction action) {
    if (action == ConnectionAction::Opening) {
        for (auto& info : GetPrimaryDbSqlFunctions()) {
            DbFunction *tmpFunc;
            if (!m_db.TryGetSqlFunction(tmpFunc, info.GetName().c_str(), info.GetNumArgs())) {
                if (auto rtreeFunc = dynamic_cast<RTreeMatchFunction*>(info.GetFunction()))
                    m_db.AddRTreeMatchFunction(*rtreeFunc);
                else
                    m_db.AddFunction(*info.GetFunction());
            }
        }
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
std::vector<CachedConnection::FunctionInfo> CachedConnection::GetPrimaryDbSqlFunctions() const {
    std::vector<FunctionInfo> funcs;
    std::regex funcFilter("^imodel_\\w*", std::regex_constants::ECMAScript | std::regex_constants::icase);
    if (!m_cache.GetPrimaryDb().IsDbOpen())
        return funcs;

    auto const& experimentalFuncs = m_cache.GetPrimaryDb().GetECSqlConfig().GetExperimentalFunctions();
    for(auto func : m_cache.GetPrimaryDb().GetSqlFunctions()) {
        // Experimental functions are registered per secondary connection via extension hooks
        // so each connection owns its own state and preserves experimental opt-in gating.
        if (experimentalFuncs.Exists(func->GetName()))
            continue;
        FunctionInfo info(func->GetName(), func->GetNumArgs(), func);
        if (std::regex_match(info.GetName(), funcFilter)) {
            funcs.push_back(info);
        }
    }
    return funcs;
}


//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
std::shared_ptr<CachedConnection> CachedConnection::Make(ConnectionCache& cache, uint16_t id) {
    auto newConn = std::make_shared<CachedConnection>(cache, id);
    if (id > 0) {
        if (BE_SQLITE_OK != cache.GetPrimaryDb().OpenSecondaryConnection(newConn->m_db,
        ECDb::OpenParams(Db::OpenMode::Readonly, DefaultTxn::No, newConn->m_retryHandler.get()))) {
            return nullptr;
        }
        const auto role = id == SCHEMA_SOURCE_CONN_ID
            ? ConcurrentQueryMgr::ConnectionRole::SchemaSource
            : (id == OBSERVER_CONN_ID ? ConcurrentQueryMgr::ConnectionRole::Observer : ConcurrentQueryMgr::ConnectionRole::Worker);
        if (role != ConcurrentQueryMgr::ConnectionRole::Observer) {
            newConn->UpdateSqlFunctions(ConnectionAction::Opening);
            const auto primaryConfigGen = cache.GetPrimaryDb().GetECSqlConfig().GetGeneration();
            newConn->m_db.GetECSqlConfig().CopyDynamicSettingsFrom(cache.GetPrimaryDb().GetECSqlConfig());
            newConn->SetSyncedConfigGeneration(primaryConfigGen);
        }
        for (auto const& hooks : cache.GetPrimaryDb().GetImpl().GetConcurrentQueryExtensionHooks()) {
            if (hooks.m_onConnectionOpened)
                hooks.m_onConnectionOpened(newConn->m_db, role);
        }
        // Workers have no default transaction; connection-local PRAGMAs do not require one.
        const auto config = ConcurrentQueryMgr::Config::Get();
        const auto mmsize = config.GetMemoryMapFileSize();
        const auto rc = newConn->m_db.TryExecuteSql(SqlPrintfString("PRAGMA mmap_size=%" PRIu32, mmsize));
        if (rc != BE_SQLITE_OK)
            log_error("failed to configure concurrent query mmap_size=%" PRIu32 " on connection %" PRIu16 ": %s",
                mmsize, id, newConn->m_db.GetLastError().c_str());
        if (auto size = config.GetCacheSizeInKB()) {
            const auto cacheRc = newConn->m_db.TryExecuteSql(SqlPrintfString("PRAGMA cache_size=-%" PRIu32, *size));
            if (cacheRc != BE_SQLITE_OK)
                log_error("failed to configure concurrent query cache_size on connection %" PRIu16 ": %s",
                    id, newConn->m_db.GetLastError().c_str());
        }
    }

    return newConn;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void ConnectionCache::SyncAttachDbs() {
    std::vector<AttachFileInfo> primaryAttachDbs;
    {
        // Skip monitor poll while a synchronous primary-connection query is running so we neither
        // stall the monitor thread nor clobber primaryDb's SQLite error state.
        std::unique_lock<recursive_mutex_t> primaryLock(m_primaryQueryMutex, std::try_to_lock);
        if (!primaryLock.owns_lock())
            return;
        primaryAttachDbs = GetPrimaryDb().GetAttachedDbs();
    }

    FNV1HashBuilder builder;
    for (auto& file : primaryAttachDbs) {
        if (file.m_type == AttachFileType::SchemaSync  || file.m_type == AttachFileType::Main || file.m_type == AttachFileType::Temp) {
            continue;
        }
        builder.UpdateString(file.m_alias);
        builder.UpdateString(file.m_fileName);
    }

    const auto hashCode = builder.GetHashCode();
    if (hashCode == m_primaryAttachFileHash) {
        return;
    }

    recursive_guard_t lock(m_mutex);
    m_primaryAttachFileHash = hashCode;
    for (auto& conn: m_conns) {
        if (conn != nullptr)
            conn->SyncAttachDbs(&primaryAttachDbs);
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void ConnectionCache::InterruptIf(std::function<bool(RunnableRequestBase const&)> predicate, bool cancel) {
    recursive_guard_t lock(m_mutex);
    for (auto& conn: m_conns) {
        if (conn != nullptr)
            conn->InterruptIf(predicate, cancel);
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ConnectionCache::ConnectionCache(ECDb const& primaryDb, uint32_t pool_size): m_primaryDb(primaryDb), m_poolSize(pool_size),
    m_enableCursors(true) {
    if (!primaryDb.IsDbOpen())
        throw std::runtime_error("primary db connection must be open");
    if (!primaryDb.IsWalMode()) {
        log_trace("cursor retention disabled for non-WAL database");
        m_enableCursors = false;
    }

    if (m_poolSize < 1) {
        m_poolSize = ConcurrentQueryMgr::Config::Get().GetWorkerThreadCount();
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
std::shared_ptr<CachedConnection> ConnectionCache::GetConnection(RunnableRequestBase& runnableRequest) {
    if (!m_primaryDb.IsDbOpen())
        throw std::runtime_error("primary db connection must be open");

    auto const& request = runnableRequest.GetRequest();
    std::string const* argsKey = nullptr;
    if (IsCursorRoutingEnabled() && request.GetKind() == QueryRequest::Kind::ECSql)
        argsKey = &runnableRequest.GetArgsKey();
    recursive_guard_t lock(m_mutex);
    if (argsKey != nullptr) {
        auto const& ecsqlRequest = request.GetAsConst<ECSqlRequest>();
        for (auto const& conn : m_conns)
            conn->ExpireCursors(&request, *argsKey);
        bool busyOwner = false;
        for (auto const& conn : m_conns) {
            if (conn->HasCursor(ecsqlRequest, *argsKey)) {
                if (conn.use_count() == 1)
                    return conn;
                busyOwner = true;
            }
        }
        if (busyOwner && runnableRequest.ShouldWaitForCursor())
            return nullptr;
    }
    for (auto& it : m_conns) {
        if (it.use_count() == 1)  {
            return it;
        }
    }
    if (m_conns.size() < m_poolSize) {
        // Worker connection ids must never collide with SCHEMA_SOURCE_CONN_ID or OBSERVER_CONN_ID. The
        // default pool size makes this unreachable, but assert the invariant explicitly.
        BeAssert(m_conns.size() + 1 < OBSERVER_CONN_ID);
        auto connection = CachedConnection::Make(*this, (uint16_t)m_conns.size() + 1);
        if (connection == nullptr)
            throw std::runtime_error("failed to open concurrent query worker connection");
        m_conns.push_back(std::move(connection));
        return m_conns.back();
    }

    return nullptr;
}

bool ConnectionCache::IsCursorRoutingEnabled() const {
    if (!m_enableCursors)
        return false;
    auto config = ConcurrentQueryMgr::Config::Get();
    return config.GetEnableCursors() && config.GetMaxCursorsPerWorker() != 0 && config.GetStatementCacheSizePerWorker() > 0;
}

bool ConnectionCache::HasAvailableConnection() {
    recursive_guard_t lock(m_mutex);
    return m_conns.size() < m_poolSize || std::any_of(m_conns.begin(), m_conns.end(), [](auto const& conn) { return conn.use_count() == 1; });
}

void ConnectionCache::ExpireCursors() {
    if (!m_enableCursors)
        return;
    {
        recursive_guard_t lock(m_mutex);
        for (auto const& conn : m_conns)
            if (conn.use_count() == 1)
                conn->ExpireCursors();
    }
    auto dataVersion = GetDataVersion();
    recursive_guard_t lock(m_mutex);
    for (auto const& conn : m_conns)
        if (conn.use_count() == 1)
            conn->ExpireCursors(dataVersion);
}

uint64_t ConnectionCache::GetDataVersion() {
    // Deliberately does not take m_mutex (the pool lock, reachable from the JS thread via the queue
    // lock) nor the schema-source mutex (held across slow worker prepares). The dedicated observer
    // connection and the version bookkeeping are guarded by their own short-lived mutex.
    guard_t lock(m_versionMutex);
    int64_t observerVersion = 0;
    if (IsCursorRoutingEnabled()) {
        if (m_observerConn == nullptr && !m_observerOpenFailed && m_primaryDb.IsDbOpen()) {
            m_observerConn = CachedConnection::Make(*this, OBSERVER_CONN_ID);
            m_observerOpenFailed = m_observerConn == nullptr;
            if (m_observerOpenFailed)
                log_warn("cannot observe database changes; concurrent query cursors are disabled");
        }
        if (m_observerConn == nullptr) {
            m_observerAvailable = false;
        } else {
            // The primary and worker may both hold old snapshots. A short PRAGMA on an unpinned
            // connection observes external commits too, even when the primary is read-only.
            auto stmt = m_observerConn->GetDb().GetCachedStatement("PRAGMA data_version");
            if (stmt == nullptr || stmt->Step() != BE_SQLITE_ROW) {
                m_observerAvailable = false;
                throw std::runtime_error("failed to observe data version for concurrent query cursors");
            }
            observerVersion = stmt->GetValueInt64(0);
            m_observerAvailable = true;
        }
    }
    uint32_t primaryVersion;
    if (GetPrimaryDb().GetFileDataVersion(primaryVersion) != BE_SQLITE_OK) {
        m_observerAvailable = false;
        throw std::runtime_error("failed to read primary data version for concurrent query");
    }
    if (m_dataVersion == 0 || primaryVersion != m_primaryDataVersion || observerVersion != m_observerDataVersion) {
        ++m_dataVersion;
        m_primaryDataVersion = primaryVersion;
        m_observerDataVersion = observerVersion;
    }
    return m_dataVersion;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
CachedConnection* ConnectionCache::TryGetSyncConnection() {
    recursive_guard_t lock(m_mutex);
    if (m_primaryConnectionBlocked)
        return nullptr;
    if (m_syncConn == nullptr) {
        m_syncConn = CachedConnection::Make(*this, 0);
    }
    return m_syncConn.get();
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
bool ConnectionCache::TryBlockPrimaryConnectionForShutdown() {
    recursive_guard_t lock(m_mutex);
    // Even idle primary statements must not be finalized on the auto-shutdown thread: Shutdown holds
    // the ECDb mutex, while another primary statement can hold SQLite's mutex and need the ECDb mutex.
    // Keep the manager until explicit shutdown once its primary cache has been created.
    if (!m_primaryDb.IsReadonly() || m_syncConn != nullptr)
        return false;
    m_primaryConnectionBlocked = true;
    return true;
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
CachedConnection* ConnectionCache::GetSchemaSourceConnection() {
    if (!m_primaryDb.IsDbOpen())
        return nullptr;

    recursive_guard_t lock(m_mutex);
    if (m_schemaConn == nullptr) {
        m_schemaConn = CachedConnection::Make(*this, SCHEMA_SOURCE_CONN_ID);
        if (m_schemaConn == nullptr)
            return nullptr;

        // The schema-source connection deliberately carries NO attached table spaces: it is used only
        // to resolve main-table-space schemas (the common, performance-critical case). Queries that
        // target an attached table space fail to prepare against it and fall back to the worker's own
        // connection (see QueryAdaptorCache::TryGet). Not syncing attachments here is what lets us
        // avoid ever clearing this shared cache mid-flight (which would be a use-after-free for
        // in-flight row adaptors).
    }
    return m_schemaConn.get();
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void ErrorListenerScope::_OnIssueReported(ECN::IssueSeverity severity, ECN::IssueCategory category, ECN::IssueType type, ECN::IssueId id, Utf8CP message) const{
    if (severity == ECN::IssueSeverity::Error)
        m_lastError = message;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ErrorListenerScope::ErrorListenerScope (ECDb& ecdb): m_ecdb(ecdb), m_lock(ecdb.GetImpl().GetMutex()) {
    m_ecdb.AddIssueListener(*this);
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ErrorListenerScope::~ErrorListenerScope() {
     m_ecdb.RemoveIssueListener();
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ECDb const& CachedConnection::GetPrimaryDb() const { return m_cache.GetPrimaryDb(); }


//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void QueryLimit::ToJs(BeJsValue& v) const{
    v.toObject();
    v[kCount] = m_count;
    v[kOffset] = m_offset;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
QueryLimit QueryLimit::FromJs(BeJsConst const& v) noexcept {
    QueryLimit limit;
    if (v.hasMember(kCount))
       limit. m_count = v[kCount].asInt64();

    if (v.hasMember(kOffset))
        limit.m_offset = v[kOffset].asInt64();

    return limit;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void QueryQuota::ToJs(BeJsValue& v) const{
    v.toObject();;
    v[kTime] = (int64_t)m_timeLimit.count();
    v[kMemory] = m_memoryLimit;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
QueryQuota QueryQuota::FromJs(BeJsConst const& v) noexcept{
    QueryQuota quota(DEFAULT_QUOTA_MAX_TIME, DEFAULT_QUOTA_MAX_MEM);
    if (v.hasMember(kTime))
        quota.m_timeLimit = std::chrono::seconds(v[kTime].asUInt64());

    if (v.hasMember(kMemory))
        quota.m_memoryLimit = (uint32_t)v[kMemory].asUInt();
    return quota;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
QueryResponse::Ptr RunnableRequestBase::CreateQueueFullResponse() {
    return std::make_shared<QueryResponse>(
        QueryResponse::Kind::NoResult,
        QueryResponse::Stats(),
        QueryResponse::Status::QueueFull,
        ""
        );
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void RunnableRequestBase::Interrupt(CachedConnection& conn) {
    m_interrupted = true;
    if (!conn.IsSync()) {
        conn.InterruptDb();
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
QueryResponse::Ptr RunnableRequestBase::CreateErrorResponse(QueryResponse::Status status,std::string error) const {
    BeAssert((int)status >= (int)QueryResponse::Status::Error);
    if ((int)status < (int)QueryResponse::Status::Error) {
        return nullptr;
    }
    return std::make_shared<QueryResponse>(
        ECSqlResponse::Kind::NoResult,
        QueryResponse::Stats(GetCpuTime(), GetTotalTimeForStats(), 0, m_quota, m_prepareTime),
        status,
        error
        );
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
QueryResponse::Ptr RunnableRequestBase::CreateTimeoutResponse() const {
    return std::make_shared<QueryResponse>(
        ECSqlResponse::Kind::NoResult,
        QueryResponse::Stats(GetCpuTime(), GetTotalTimeForStats(), 0, m_quota, m_prepareTime),
        QueryResponse::Status::Timeout,
        ""
        );
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
QueryResponse::Ptr RunnableRequestBase::CreateCancelResponse() const {
    return std::make_shared<QueryResponse>(
        ECSqlResponse::Kind::NoResult,
        QueryResponse::Stats( GetCpuTime(), GetTotalTimeForStats(), 0, m_quota, m_prepareTime),
        QueryResponse::Status::Cancel,
        ""
        );
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
QueryResponse::Ptr RunnableRequestBase::CreateBlobIOResponse(std::vector<uint8_t>& buffer, bool done, uint32_t blobSize) const {
    const auto memUsed = (uint32_t)buffer.size();
    return std::make_shared<BlobIOResponse>(
        QueryResponse::Stats(GetCpuTime(), GetTotalTimeForStats(), memUsed, m_quota, m_prepareTime),
        done? QueryResponse::Status::Done:QueryResponse::Status::Partial,
        "",
        buffer,
        blobSize);
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
QueryResponse::Ptr RunnableRequestBase::CreateECSqlResponse(std::string& resultJson, ECSqlRowProperty::List& meta, uint32_t rowCount, bool done) const {
    const auto memUsed = (uint32_t)(resultJson.size());
    return std::make_shared<ECSqlResponse>(
        QueryResponse::Stats(GetCpuTime(), GetTotalTimeForStats(), memUsed,m_quota, m_prepareTime, m_resumed),
        done? QueryResponse::Status::Done:QueryResponse::Status::Partial,
        "",
        resultJson,
        meta,
        rowCount);
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
QueryResponse::Ptr RunnableRequestBase::CreateShutDownResponse() const {
    return std::make_shared<QueryResponse>(
        QueryResponse::Kind::NoResult,
        QueryResponse::Stats( GetCpuTime(), GetTotalTimeForStats(), 0, m_quota, m_prepareTime),
        QueryResponse::Status::ShuttingDown,
        ""
        );
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
RunnableRequestQueue::RunnableRequestQueue(ECDbCR ecdb): m_nextId(0), m_state(State::Running),m_ecdb(ecdb) {
    m_cancellation->m_queue = this;
    auto env = ConcurrentQueryMgr::Config::Get();
    m_quota = env.GetQuota();
    m_maxQueueSize = env.GetRequestQueueSize();
    m_shutdownWhenIdleFor = env.GetAutoShutdownWhenIdleForSeconds();
    m_lastDequeueTime = std::chrono::time_point_cast<std::chrono::seconds>(std::chrono::steady_clock::now());
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
uint32_t RunnableRequestQueue::GetNextId () {
    recursive_guard_t lock(m_mutex);
    constexpr auto kMax = std::numeric_limits<uint32_t>::max() - 0xff;
    constexpr auto kMin = std::numeric_limits<uint32_t>::min();
    if (m_nextId  >  kMax)
        m_nextId = kMin;
    else
        ++m_nextId;
    return m_nextId;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
bool RunnableRequestQueue::TryInsertSorted(ConnectionCache& conns, std::unique_ptr<RunnableRequestBase>& request) {
    recursive_guard_t lock(m_mutex);
    if (m_requests.size() >= m_maxQueueSize)
        return false;

    log_trace("%s enqueuing request [id=%" PRIu32 "]", GetTimestamp().c_str(), request->GetId());
    auto& restartToken = request->GetRequest().GetRestartToken();
    if (!restartToken.empty()) {
        log_trace("%s request [id=%" PRIu32 "] has restart token '%s', attempting to cancel any existing request in queue.",GetTimestamp().c_str(), request->GetId(), restartToken.c_str());
        for (auto it = m_requests.begin(); it != m_requests.end();) {
            auto& existingRestartToken = (*it)->GetRequest().GetRestartToken();
            if (restartToken == existingRestartToken) {
                 log_trace("%s found request [id=%" PRIu32 "] with restart token '%s' and will be cancelled in response to request [id=%" PRIu32 "]",
                    GetTimestamp().c_str(),
                    (*it)->GetId(),
                    restartToken.c_str(),
                    request->GetId());
                (*it)->SetResponse((*it)->CreateCancelResponse());
                it = m_requests.erase(it);
            } else {
                ++it;
            }
        }
        log_trace("%s request [id=%" PRIu32 "] has restart token '%s', attempting to interrupt any running query.",GetTimestamp().c_str(), request->GetId(), restartToken.c_str());
        conns.InterruptIf([&](RunnableRequestBase const& rrb){
            if (rrb.GetRequest().GetRestartToken() == restartToken) {
                log_trace("%s found running request [id=%" PRIu32 "] with restart token '%s' and will be cancelled in response to request [id=%" PRIu32 "]",
                    GetTimestamp().c_str(),
                    rrb.GetId(),
                    restartToken.c_str(),
                    request->GetId());
                return true;
            }
            return false;
        }, true);
    }
    const auto priority = request->GetRequest().GetPriority();
    for (auto it = m_requests.begin(); it != m_requests.end(); ++ it) {
        auto cur_priority = it->get()->GetRequest().GetPriority();
        if (cur_priority > priority) {
             m_requests.insert( it, std::move(request));
             return true;
        }
    }
    log_trace("%s enqueuing request [id=%" PRIu32 "] complete", GetTimestamp().c_str(), request->GetId());
    m_requests.insert( m_requests.end(), std::move(request));
    return true;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void RunnableRequestQueue::IfReadyForAutoShutdown(std::function<void()> shutdownCb) {
    recursive_guard_t lock(m_mutex);
    if (m_shutdownWhenIdleFor == 0s || !m_requests.empty() || m_state.load() != State::Running)
        return;

    const auto elapsedSinceLastRequest = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - m_lastDequeueTime);
    if (elapsedSinceLastRequest > m_shutdownWhenIdleFor) {
        shutdownCb();
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
std::unique_ptr<RunnableRequestBase> RunnableRequestQueue::Dequeue(ConnectionCache& conns, std::shared_ptr<CachedConnection>& connection) {
    // Avoid per-request cursor routing work while every worker is busy; still expire timed-out requests.
    const bool canAssign = conns.HasAvailableConnection();
    for (size_t i = m_requests.size(); i > 0; --i) {
        auto& request = m_requests[i - 1];
        if (request->IsTimeExceeded()) {
            request->SetResponse(request->CreateTimeoutResponse());
            m_requests.erase(m_requests.begin() + i - 1);
            continue;
        }
        if (!canAssign || !request->IsReady())
            continue;
        try {
            connection = conns.GetConnection(*request);
        } catch (std::exception const& ex) {
            log_error("failed to assign concurrent query connection: %s", ex.what());
            request->SetResponse(request->CreateErrorResponse(QueryResponse::Status::Error, ex.what()));
            m_requests.erase(m_requests.begin() + i - 1);
            continue;
        }
        if (connection == nullptr)
            continue;
        auto result = std::move(request);
        m_requests.erase(m_requests.begin() + i - 1);
        m_lastDequeueTime = std::chrono::steady_clock::now();
        log_trace("%s dequeued request [id=%" PRIu32 "]", GetTimestamp().c_str(), result->GetId());
        result->OnDequeued();
        return result;
    }
    return nullptr;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
std::unique_ptr<RunnableRequestBase> RunnableRequestQueue::WaitForDequeue(ConnectionCache& conns, std::shared_ptr<CachedConnection>& connection, bool workerReady) {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    m_cond.wait(lock, [&](){
        return !m_requests.empty() || m_state.load() != State::Running;
    });

    // If paused, wait until state changes to something else, if we return immediately, this would
    // cause the caller to immediately call again and loop infinitely.
    if (m_state.load() == State::Paused) {
        m_cond.wait(lock, [&](){ return m_state.load() != State::Paused; });
    }

    if (m_state.load() == State::Running) {
        if (!workerReady && !m_requests.empty()) {
            auto request = std::move(m_requests.back());
            m_requests.pop_back();
            return request;
        }
        auto request = Dequeue(conns, connection);
        if (request == nullptr && !m_requests.empty())
            m_cond.wait_for(lock, 1ms);
        return request;
    }

    return nullptr;
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
QueryQuota RunnableRequestQueue::AdjustQuota(QueryQuota const& requestedQuota) const {
    auto maxMem = requestedQuota.MaxMemoryAllowed();
    auto maxTime = requestedQuota.MaxTimeAllowed();
    if (m_quota.MaxMemoryAllowed() < maxMem || maxMem <= 32000)
        maxMem = m_quota.MaxMemoryAllowed() ;
    if (m_quota.MaxTimeAllowed() < maxTime || maxTime <= std::chrono::seconds(10))
        maxTime = m_quota.MaxTimeAllowed();

    return QueryQuota(maxTime, maxMem);
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void RunnableRequestQueue::ExecuteSynchronously(ConnectionCache& conns, std::unique_ptr<RunnableRequestBase> runnableReq) {
    // sync connection must be called on main thread.
    auto conn = conns.TryGetSyncConnection();
    if (conn == nullptr) {
        runnableReq->SetResponse(runnableReq->CreateShutDownResponse());
        return;
    }
    recursive_guard_t primaryGuard(conns.GetPrimaryQueryMutex());
    log_trace("%s executing query synchronously [id=%" PRIu32 "] started.", GetTimestamp().c_str(), runnableReq->GetId());
    runnableReq->OnDequeued();
    conn->Execute([](QueryAdaptorCache& adaptorCache, RunnableRequestBase& runnableQuery) {
        QueryHelper::Execute(adaptorCache, runnableQuery);
        log_trace("%s executing query synchronously [id=%" PRIu32 "] ended.",GetTimestamp().c_str(), runnableQuery.GetId());
    }, std::move(runnableReq));
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
QueryResponse::Future RunnableRequestQueue::Enqueue(ConnectionCache& conns, QueryRequest::Ptr request) {
    // Put a upper limit on query delay to make it safe.
    const auto& conf = ConcurrentQueryMgr::Config::Get();
    if (conf.GetIgnoreDelay()) {
        request->SetDelay(0ms);
    } else {
        const auto maxDelayAllowed = (std::chrono::milliseconds)DEFAULT_QUERY_DELAY_MAX_TIME;
        if (request->GetDelay() >  maxDelayAllowed) {
            request->SetDelay(maxDelayAllowed);
        }
    }

    auto adjustedQuota = AdjustQuota(request->GetQuota());
    auto runnableReq = std::unique_ptr<RunnableRequestBase>(new RunnableRequestWithPromise(*this, std::move(request), adjustedQuota, GetNextId()));
    auto future = ((RunnableRequestWithPromise*)runnableReq.get())->GetFuture(&conns);
    if (m_state.load()==State::Stop) {
        log_error("%s concurrent query shuting down, rejecting request [id=%" PRIu32 "]", GetTimestamp().c_str(), runnableReq->GetId());
        runnableReq->SetResponse(runnableReq->CreateShutDownResponse());
    } else if (runnableReq->GetRequest().UsePrimaryConnection()) {
        ExecuteSynchronously(conns, std::move(runnableReq));
    } else {
        // Hash bound args on the caller's thread rather than under the queue lock in Dequeue.
        if (runnableReq->GetRequest().GetKind() == QueryRequest::Kind::ECSql && conns.IsCursorRoutingEnabled())
            runnableReq->GetArgsKey();
        if (TryInsertSorted(conns, runnableReq)) {
            m_cond.notify_one();
        } else {
            log_warn("%s queue is full, rejecting request [id=%" PRIu32 "]", GetTimestamp().c_str(), runnableReq->GetId());
            runnableReq->SetResponse(RunnableRequestBase::CreateQueueFullResponse());
        }
    }
    return future;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void RunnableRequestQueue::Enqueue(ConnectionCache& conns, QueryRequest::Ptr request, ConcurrentQueryMgr::OnCompletion onComplete) {
    // Put a upper limit on query delay to make it safe.
    const auto& conf = ConcurrentQueryMgr::Config::Get();
    if (conf.GetIgnoreDelay()) {
        request->SetDelay(0ms);
    } else {
        const auto maxDelayAllowed = (std::chrono::milliseconds)DEFAULT_QUERY_DELAY_MAX_TIME;
        if (request->GetDelay() >  maxDelayAllowed) {
            request->SetDelay(maxDelayAllowed);
        }
    }

    auto adjustedQuota = AdjustQuota(request->GetQuota());
    auto runnableReq = std::unique_ptr<RunnableRequestBase>(new RunnableRequestWithCallback(*this, std::move(request), adjustedQuota, GetNextId(), onComplete));
    if (m_state.load()==State::Stop) {
        log_error("%s concurrent query shuting down, rejecting request [id=%" PRIu32 "]", GetTimestamp().c_str(), runnableReq->GetId());
        runnableReq->SetResponse(runnableReq->CreateShutDownResponse());
    } else if (runnableReq->GetRequest().UsePrimaryConnection()) {
        ExecuteSynchronously(conns, std::move(runnableReq));
    } else {
        // Hash bound args on the caller's thread rather than under the queue lock in Dequeue.
        if (runnableReq->GetRequest().GetKind() == QueryRequest::Kind::ECSql && conns.IsCursorRoutingEnabled())
            runnableReq->GetArgsKey();
        if (TryInsertSorted(conns, runnableReq)) {
            m_cond.notify_one();
        } else {
            log_warn("%s queue is full, rejecting request [id=%" PRIu32 "]", GetTimestamp().c_str(), runnableReq->GetId());
            runnableReq->SetResponse(RunnableRequestBase::CreateQueueFullResponse());
        }
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
uint32_t RunnableRequestQueue::Count() {
    recursive_guard_t lock(m_mutex);
    return (uint32_t)m_requests.size();
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
bool RunnableRequestQueue::Stop() {
    recursive_guard_t lock(m_mutex);
    if (m_state.load() == State::Stop)
        return false;

    log_trace("%s stopping request queue.", GetTimestamp().c_str());
    m_state.store(State::Stop);

    m_cancellation->m_queue = nullptr;
    for(auto & request : m_requests) {
        log_error("%s cancelling request [id=%" PRIu32 "] due to shutdown.", GetTimestamp().c_str(), request->GetId());
        request->SetResponse(request->CreateShutDownResponse());
    }
    m_cond.notify_all();
    log_trace("%s request queue stopped.", GetTimestamp().c_str());
    return true;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void RunnableRequestQueue::RemoveIf (std::function<bool(RunnableRequestBase&)> predicate) {
    recursive_guard_t lock(m_mutex);
    auto it = m_requests.begin();
    while(it != m_requests.end()) {
        if (predicate(*(*it))) {
            it = m_requests.erase(it);
        } else {
            ++it;
        }
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
bool RunnableRequestQueue::CancelRequest(uint32_t id, ConnectionCache* conns) {
    recursive_guard_t lock(m_mutex);
    log_trace("%s request to cancel [id=%" PRIu32 "]", GetTimestamp().c_str(), id);
    auto it = std::find_if(std::begin(m_requests), std::end(m_requests), [id](std::unique_ptr<RunnableRequestBase>& v){
        return v->GetId() == id;
    });
    if (it != std::end(m_requests)) {
        log_trace("%s request [id=%" PRIu32 "] cancelled", GetTimestamp().c_str(), id);
        (*it)->SetResponse((*it)->CreateCancelResponse());
        m_requests.erase(it);
        return true;
    }
    if (conns != nullptr && m_state.load() != State::Stop) {
        bool interrupted = false;
        conns->InterruptIf([id, &interrupted](RunnableRequestBase const& rrb) {
            if (rrb.GetId() == id) {
                interrupted = true;
                return true;
            }
            return false;
        }, true);
        if (interrupted)
            log_trace("%s running request [id=%" PRIu32 "] interrupted for cancel", GetTimestamp().c_str(), id);
        return interrupted;
    }
    return false;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void RunnableRequestBase::StageResponse(QueryResponse::Ptr response) {
    if (GetRequest().GetKind() == QueryRequest::Kind::ECSql && GetRequest().GetAsConst<ECSqlRequest>().GetCollectCloudSqliteStats()) {
        if (!m_cloudTimingScope) {
            response->SetCloudSqliteTiming("notExecuted");
        } else {
            m_cloudTimingScope->Finish();
            double downloadTime, executionTime;
            uint64_t downloadBlocks, downloadBytes;
            if (m_cloudTiming.TryGet(downloadTime, executionTime, downloadBlocks, downloadBytes))
                response->SetCloudSqliteTiming("measured", downloadTime, executionTime, downloadBlocks, downloadBytes);
            else
                response->SetCloudSqliteTiming("unavailable");
        }
    }
    // Mark completed before parking/releasing the connection so concurrent restarts do not
    // interrupt an already-finished request, then publish once the connection is idle.
    if (m_isCompleted.exchange(true))
        throw std::runtime_error("already responded");
    m_pendingResponse = std::move(response);
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void RunnableRequestBase::PublishPendingResponse() {
    if (m_pendingResponse == nullptr)
        return;
    auto response = std::move(m_pendingResponse);
    try { _SetResponse(std::move(response)); } catch(std::exception) {}
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void RunnableRequestBase::SetResponse(QueryResponse::Ptr response) {
    StageResponse(std::move(response));
    PublishPendingResponse();
}


//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
QueryResponse::Future RunnableRequestWithPromise::GetFuture(ConnectionCache* conns) {
   auto state = GetQueue().m_cancellation;
   const auto id = GetId();
   std::weak_ptr<std::atomic_bool> cancelFlag = GetCancelFlag();
   return QueryResponse::Future( new QueryResponse::Future::Impl([state, conns, id, cancelFlag](){
       recursive_guard_t lock(state->m_mutex);
       if (state->m_queue == nullptr)
           return;
       if (auto flag = cancelFlag.lock()) {
           // Also cover a request dequeued but not yet assigned to its connection.
           flag->store(true, std::memory_order_release);
           state->m_queue->CancelRequest(id, conns);
       }
   }, m_promise.get_future()));
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
QueryResponse::Future::Future(Future&& rhs){
    m_impl = std::move(rhs.m_impl);
    rhs.m_impl= nullptr;
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
QueryResponse::Future::~Future(){
    if (m_impl != nullptr)
        delete m_impl;
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void QueryResponse::Future::Cancel(){
    if (m_impl == nullptr)
        throw std::runtime_error("query response future impl is null");

    return m_impl->Cancel();
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
QueryResponse::Ptr QueryResponse::Future::Get(){
    if (m_impl == nullptr)
        throw std::runtime_error("query response future impl is null");

    return m_impl->GetFuture().get();
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void QueryResponse::Future::Wait(){
    if (m_impl == nullptr)
        throw std::runtime_error("query response future impl is null");

    return m_impl->GetFuture().wait();;
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
bool QueryResponse::Future::Valid(){
    if (m_impl == nullptr)
        throw std::runtime_error("query response future impl is null");

    return m_impl->GetFuture().valid();;
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
QueryResponse::Future& QueryResponse::Future::operator =(Future&& rhs) {
    if(this != &rhs){
        m_impl = std::move(rhs.m_impl);
        rhs.m_impl = nullptr;
    }
    return *this;
}
namespace {
    // This function has been brought over from delComment() in the parser which deletes the comments from an ECSql statement.
    // delComment has an early exit check when no comments are found.
    Utf8String RemoveCommentsFromECSql(Utf8String const& query) {
        if (query.find("--") == Utf8String::npos && query.find("//") == Utf8String::npos && query.find("/*") == Utf8String::npos)
            return query;

        const char* pCopy = query.c_str();
        size_t nQueryLen = query.size();
        bool bIsText1  = false;     // "text"
        bool bIsText2  = false;     // 'text'
        bool bComment2 = false;     // /* comment */
        bool bComment  = false;     // -- or // comment
        Utf8String result;
        result.reserve(nQueryLen);
        
        for (size_t i = 0; i < nQueryLen; ++i) {
            if (bComment2) {
                if ((i + 1) < nQueryLen) {
                    if (pCopy[i] == '*' && pCopy[i + 1] == '/') {
                        bComment2 = false;
                        ++i;
                    }
                }
                continue;
            }
            
            if (pCopy[i] == '\n')
                bComment = false;
            else if (!bComment) {
                if (pCopy[i] == '\"' && !bIsText2)
                    bIsText1 = !bIsText1;
                else if (pCopy[i] == '\'' && !bIsText1)
                    bIsText2 = !bIsText2;
                    
                if (!bIsText1 && !bIsText2 && (i + 1) < nQueryLen) {
                    if ((pCopy[i] == '-' && pCopy[i + 1] == '-') || (pCopy[i] == '/' && pCopy[i + 1] == '/'))
                        bComment = true;
                    else if (pCopy[i] == '/' && pCopy[i + 1] == '*')
                        bComment2 = true;
                }
            }
            
            if (!bComment && !bComment2)
                result.append(&pCopy[i], 1);
        }
        return result;
    }
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
std::string QueryHelper::FormatQuery(const char* query) {
    // Practical workaround!
    // The + 0 expressions work around SQLite recompiling cached statements when LIMIT is rebound.
    // This is an optimization introduced in SQLite 3.47 which actually significantly hurt performance in some cases.
    Utf8String trimmedECSql = query;
    trimmedECSql.Trim();
    Utf8Char c;
    while (!trimmedECSql.empty() && (c = trimmedECSql[trimmedECSql.size() - 1])  && (c == ';' || isspace(c)))
        trimmedECSql.erase(trimmedECSql.size() - 1);
    if (trimmedECSql.StartsWithIAscii("with")) {
        trimmedECSql = RemoveCommentsFromECSql(trimmedECSql);
        std::regex rx("\\)\\s*select", std::regex_constants::ECMAScript | std::regex_constants::icase);
        std::match_results<Utf8String::const_iterator> matches;
        if (std::regex_search<Utf8String::const_iterator>(trimmedECSql.begin(), trimmedECSql.end(), matches, rx)) {
            auto n = matches.position();
            Utf8String prefix = trimmedECSql.substr(0, n + 1);
            Utf8String select = trimmedECSql.substr(n + 2);
            return Utf8PrintfString("%s select * from (%s \n) limit :" LIMIT_VAR_COUNT " + 0 offset :" LIMIT_VAR_OFFSET " + 0", prefix.c_str(), select.c_str());
        }
    }
    if (trimmedECSql.StartsWithIAscii("pragma")) {
        return std::move(trimmedECSql);
    }
    return Utf8PrintfString("select * from (%s \n) limit :" LIMIT_VAR_COUNT " + 0 offset :" LIMIT_VAR_OFFSET " + 0", trimmedECSql.c_str());
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void QueryHelper::BindLimits(ECSqlStatement& stmt, QueryLimit const& limit) {
    // A PRAGMA (or any statement FormatQuery left unwrapped) has no LIMIT/OFFSET parameters.
    // TryGetParameterIndex probes for them without logging a "No parameter index found" error each time.
    const auto idxCount = stmt.TryGetParameterIndex(LIMIT_VAR_COUNT);
    const auto idxOffset = stmt.TryGetParameterIndex(LIMIT_VAR_OFFSET);
    if (idxCount < 0 || idxOffset < 0)
        return; // PRAGMA or other statement without LIMIT/OFFSET parameters
    stmt.BindInt64(idxCount, limit.GetCount());
    stmt.BindInt64(idxOffset, limit.GetOffset());
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ECSqlRowProperty const& ECSqlRowProperty::List::GetPropertyInfo(std::string const& name) const {
    static ECSqlRowProperty kNull;
    for(auto& info: *this) {
        if (info.GetJsonName() == name)
            return this->at(info.GetIndex());
    }
    return kNull;
}


//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
std::string IJsSerializable::Stringify(StringifyFormat format) const {
    BeJsDocument doc;
    ToJs(doc);
    return doc.Stringify(format);
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void ECSqlRowProperty::ToJs(BeJsValue& val) const {
    val.toObject();
    val[JClass]=m_className;
    val[JAccessString]=m_accessString;
    val[JGenerated]=m_isGenerated;
    val[JIndex]=m_index;
    val[JJsonName]=m_jsonName;
    val[JName]=m_name;
    val[JExtendedType]=m_extendedType;
    val[JType]=m_typeName;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void ECSqlRowProperty::List::ToJs(BeJsValue& val) const {
    val.toArray();
    for(auto it = begin(); it != end(); ++it) {
        auto newEl = val.appendValue();
        (*it).ToJs(newEl);
    }
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void ECSqlRowProperty::List::append(std::string className, std::string accessString, std::string jsonName, std::string name, std::string typeName, bool generated, std::string extendedType, int index) {
    emplace_back(ECSqlRowProperty(className, accessString, jsonName, name, typeName, generated, extendedType, index));
}

//---------------------------------------------------------------------------------------
// @bsimethod
// static
//---------------------------------------------------------------------------------------
Utf8CP QueryResponse::StatusToString(QueryResponse::Status status) {
    switch(status) {
        case QueryResponse::Status::Cancel:
            return "Cancel";
        case QueryResponse::Status::Done:
            return "Done";
        case QueryResponse::Status::Error:
            return "Error";
        case QueryResponse::Status::Error_BlobIO_OpenFailed:
            return "Error_BlobIO_OpenFailed";
        case QueryResponse::Status::Error_BlobIO_OutOfRange:
            return "Error_BlobIO_OutOfRange";
        case QueryResponse::Status::Error_ECSql_BindingFailed:
            return "Error_ECSql_BindingFailed";
        case QueryResponse::Status::Error_ECSql_PreparedFailed:
            return "Error_ECSql_PreparedFailed";
        case QueryResponse::Status::Error_ECSql_RowToJsonFailed:
            return "Error_ECSql_RowToJsonFailed";
        case QueryResponse::Status::Error_ECSql_StepFailed:
            return "Error_ECSql_StepFailed";
        case QueryResponse::Status::Partial:
            return "Partial";
        case QueryResponse::Status::QueueFull:
            return "QueueFull";
        case QueryResponse::Status::Timeout:
            return "Timeout";
        case QueryResponse::Status::ShuttingDown:
            return "ShuttingDown";
    };
    return "Unknow QueryResponse::Status code";
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void QueryHelper::Execute(QueryAdaptorCache& adaptorCache, CachedQueryAdaptor& cachedAdaptor, std::string const& argsKey, RunnableRequestBase& runnableRequest) {
    enum class status { partial, done };
    auto& request= runnableRequest.GetRequest().GetAsConst<ECSqlRequest>();
    struct InterruptCleanupGuard final {
        QueryAdaptorCache& m_adaptorCache;
        Db const* m_conn;
        bool m_isPrimary;
        ~InterruptCleanupGuard() {
            if (!m_isPrimary && m_conn != nullptr && m_conn->IsDbOpen() && m_conn->IsInterrupted()) {
                m_adaptorCache.ResetCursors();
                m_adaptorCache.GetConnection().SyncCursorHints();
                if (m_conn->IsInterrupted()) {
                    // sqlite3_interrupt may race after the last active VDBE halted; preparing a
                    // trivial statement with nVdbeActive == 0 clears db->u1.isInterrupted before
                    // Savepoint::~Savepoint executes RELEASE SAVEPOINT.
                    Statement clearStmt;
                    clearStmt.Prepare(*m_conn, "SELECT 1");
                }
            }
        }
    } interruptCleanupGuard{adaptorCache, cachedAdaptor.GetWorkerConn(), request.UsePrimaryConnection()};
    struct StatementGuard final {
        CachedQueryAdaptor& m_adaptor;
        bool m_keepCursor = false;
        ~StatementGuard() {
            if (!m_keepCursor) {
                m_adaptor.ResetCursor();
            }
        }
    } statementGuard{cachedAdaptor};
    const auto abbreviateBlobs = request.GetAbbreviateBlobs();
    const auto includeMetaData= request.GetIncludeMetaData();
    const auto classIdToClassNames = request.GetConvertClassIdsToClassNames();
    const auto doNotConvertClassIdsToClassNamesWhenAliased = request.GetDoNotConvertClassIdsToClassNamesWhenAliased();
    auto& stmt = cachedAdaptor.GetStatement();
    auto& adaptor = cachedAdaptor.GetJsonAdaptor();
    auto& options = adaptor.GetOptions();
    auto conn = cachedAdaptor.GetWorkerConn();
    // RAII: guarantees the progress handler installed below (which captures this stack frame and the
    // request by reference) is removed on every exit path - normal completion, error, or exception.
    // If it were left installed, it would fire the next time this connection is reused and dereference
    // freed memory (a production crash).
    struct ProgressHandlerGuard final {
        Db const* m_conn;
        ~ProgressHandlerGuard() { if (m_conn != nullptr && m_conn->IsDbOpen()) m_conn->SetProgressHandler(nullptr); }
    } progressHandlerGuard{ conn };
    options.SetAbbreviateBlobs(abbreviateBlobs);
    options.SetConvertClassIdsToClassNames(classIdToClassNames);
    options.SetUseJsNames(request.GetValueFormat() == ECSqlRequest::ECSqlValueFormat::JsNames);
    options.SetDoNotConvertClassIdsToClassNamesWhenAliased(doNotConvertClassIdsToClassNamesWhenAliased);
    auto& rowRenderer = cachedAdaptor.GetRowRenderer();
    rowRenderer.BeginPage(stmt, adaptor);
    const bool writeDirectly = rowRenderer.CanRender(adaptor);
    ECSqlRowProperty::List props;
    if (includeMetaData)
        adaptor.GetMetaData(props, stmt);
    uint32_t row_count = 0;
    std::string& result = cachedAdaptor.ClearAndGetCachedString();
    result.reserve(QUERY_WORKER_RESULT_RESERVE_BYTES);
    result.append("[");
    auto finalizeCursor = [&](bool canPark) {
        if (canPark && !runnableRequest.IsCancelled() && !runnableRequest.IsInterrupted() &&
            runnableRequest.GetQueue().GetState() == RunnableRequestQueue::State::Running) {
            adaptorCache.Park(cachedAdaptor, request, argsKey, row_count);
            statementGuard.m_keepCursor = cachedAdaptor.IsParked();
        } else {
            cachedAdaptor.ResetCursor();
            statementGuard.m_keepCursor = true;
        }
        adaptorCache.GetConnection().SyncCursorHints();
    };
    auto setResult = [&](status st, bool canPark) {
        result.append("]");
        QueryResponse::Ptr response;
        if (runnableRequest.IsCancelled()) {
            response = runnableRequest.CreateCancelResponse();
            runnableRequest.StageResponse(std::move(response));
            finalizeCursor(false);
        } else {
            response = runnableRequest.CreateECSqlResponse(result, props, row_count, st == status::done);
            runnableRequest.StageResponse(std::move(response));
            finalizeCursor(canPark);
        }
    };
    auto setError = [&] (QueryResponse::Status status, std::string err) {
        runnableRequest.StageResponse(runnableRequest.CreateErrorResponse(status, err));
        finalizeCursor(false);
        log_error("%s. (%s)", err.c_str(), QueryResponse::StatusToString(status));
    };

    if(conn->IsDbOpen()) {
        conn->SetProgressHandler([&](){
            if (runnableRequest.IsTimeExceeded()) {
                log_trace("%s time exceeded for query [id=%" PRIu32 "]", GetTimestamp().c_str(), runnableRequest.GetId());
                return DbProgressAction::Interrupt;
            }

            if(runnableRequest.IsInterrupted()) {
                log_trace("%s query cancelled [id=%" PRIu32 "]", GetTimestamp().c_str(), runnableRequest.GetId());
                return DbProgressAction::Interrupt;
            }
            return DbProgressAction::Continue;
        }, static_cast<int>(ConcurrentQueryMgr::Config::Get().GetProgressOpCount()));
    }
    // go over each row and serialize result
    // The first chunk survives Clear(); larger rows overflow to heap chunks freed on the next row.
    alignas(std::max_align_t) char rowBuffer[4096];
    rapidjson::MemoryPoolAllocator<> rowAllocator(rowBuffer, sizeof(rowBuffer));
    rapidjson::Document rowsDoc(&rowAllocator);
    rapidjson::StringBuffer rowJson;
    rapidjson::Writer<rapidjson::StringBuffer> rowWriter(rowJson);
    struct StepScope final {
        CachedConnection& m_conn;
        bool m_active = true;
        explicit StepScope(CachedConnection& conn) : m_conn(conn) { m_conn.SetStepping(true); }
        void End() {
            if (m_active) {
                m_conn.SetStepping(false);
                m_active = false;
            }
        }
        ~StepScope() { End(); }
    };
    DbResult rc = BE_SQLITE_DONE;
    {
        StepScope stepScope(adaptorCache.GetConnection());
        if (runnableRequest.IsInterrupted() || runnableRequest.IsCancelled() || runnableRequest.IsTimeExceeded()) {
            rc = BE_SQLITE_INTERRUPT;
        } else {
            rc = stmt.Step();
            while (rc == BE_SQLITE_ROW) {
                rowJson.Clear();
                rowWriter.Reset(rowJson);
                bool written;
                if (writeDirectly) {
                    written = rowRenderer.WriteRow(rowWriter, stmt, adaptor);
                } else {
                    rowsDoc.SetNull();
                    rowAllocator.Clear();
                    BeJsValue rows(rowsDoc);
                    written = adaptor.RenderRowAsArray(rows, ECSqlStatementRow(stmt)) == SUCCESS && rowsDoc.Accept(rowWriter);
                }
                if (!written) {
                    stepScope.End();
                    setError(QueryResponse::Status::Error_ECSql_RowToJsonFailed, "failed to serialize ecsql statement row to json");
                    return;
                }
                ++row_count;
                if (row_count > 1)
                    result.push_back(',');
                result.append(rowJson.GetString(), rowJson.GetSize());

                if (result.size() > V8_MAX_STRING_SIZE) {
                    stepScope.End();
                    cachedAdaptor.ReleaseMemory();
                    statementGuard.m_keepCursor = true;
                    log_trace("%s result size exceeded V8_MAX_STRING_SIZE [id=%" PRIu32 "]",GetTimestamp().c_str(), runnableRequest.GetId());
                    setError(QueryResponse::Status::Error, "result size exceeded maximum allowed size");
                    return;
                }

                if (runnableRequest.IsTimeOrMemoryExceeded(result)) {
                    stepScope.End();
                    log_trace("%s time or memory exceeded for request [id=%" PRIu32 "]",GetTimestamp().c_str(), runnableRequest.GetId());
                    // Never park a cursor if sqlite3_interrupt fired on this connection; resetting clears isInterrupted before Savepoint release.
                    setResult(status::partial, !conn->IsInterrupted());
                    return;
                }
                rc = stmt.Step();
            }
        }
    }

    if (rc == BE_SQLITE_INTERRUPT || rc == BE_SQLITE_BUSY) {
        setResult(status::partial, false);
    } else if (rc != BE_SQLITE_DONE) {
        DbResult lastError = BE_SQLITE_OK;
        Db const* stepConn = (cachedAdaptor.GetUsePrimaryConn() && stmt.GetECDb() != nullptr)
            ? static_cast<Db const*>(stmt.GetECDb())
            : static_cast<Db const*>(cachedAdaptor.GetWorkerConn());
        std::string sqlStepError = (stepConn != nullptr) ? stepConn->GetLastError(&lastError) : std::string();
        if (lastError != BE_SQLITE_OK) {
            setError(QueryResponse::Status::Error_ECSql_StepFailed, SqlPrintfString("concurrent query step() failed: %s", sqlStepError.c_str()).GetUtf8CP());
        }
        else {
            setError(QueryResponse::Status::Error_ECSql_StepFailed, "concurrent query step() failed");
        }
    } else {
        setResult(status::done, false);
    }
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void QueryHelper::ReadBlob(ECDbCR conn, RunnableRequestBase& runnableRequest) {
    auto setError = [&] (QueryResponse::Status status, std::string err) {
        runnableRequest.StageResponse(runnableRequest.CreateErrorResponse(status, err));
      log_error("%s. (%s)", err.c_str(), QueryResponse::StatusToString(status));
    };
    auto& request  =runnableRequest.GetRequest().GetAsConst<BlobIORequest>();
    BlobIO blobIo;

    auto classCP = conn.Schemas().FindClass(request.GetClassName().c_str());
    if (classCP == nullptr) {
        setError(QueryResponse::Status::Error_BlobIO_OpenFailed, SqlPrintfString("BlobIO: unable to find classname '%s'", request.GetClassName().c_str()).GetUtf8CP());
        return;
    }
    if (conn.OpenBlobIO(blobIo, *classCP, request.GetAccessString().c_str(), request.GetInstanceId(), false) != SUCCESS) {
        setError(QueryResponse::Status::Error_BlobIO_OpenFailed, SqlPrintfString("BlobIO: unable to open blob for classname '%s' , accessString '%s' for instanceId '%s'",
            request.GetClassName().c_str(), request.GetAccessString().c_str(), request.GetInstanceId().ToHexStr().c_str()).GetUtf8CP());
        return;
    }
    const auto blobLength = (uint32_t)blobIo.GetNumBytes();
    std::vector<uint8_t> buffer;
    if (blobLength == 0) {
        runnableRequest.StageResponse(runnableRequest.CreateBlobIOResponse(buffer, true, blobLength));
        return;
    }

    const auto offset = (uint32_t)(request.GetRange().GetOffset() < 0 ? 0 : request.GetRange().GetOffset());
    auto length = (uint32_t)(request.GetRange().GetCount() <= 0 ? blobLength : request.GetRange().GetCount());
    if (offset > blobLength) {
        setError(QueryResponse::Status::Error_BlobIO_OutOfRange, "BlobIO: offset provided is greater then size of blob");
        return;
    }
    if ((offset + length) > blobLength) {
        setError(QueryResponse::Status::Error_BlobIO_OutOfRange,"BlobIO: offset + length provided is greater then size of blob");
        return;
    }
    const auto maxSize = request.GetQuota().MaxMemoryAllowed();
    auto numBytes = maxSize > 0 ? std::min(length, maxSize): length;
    buffer.resize(numBytes);
    auto rc = blobIo.Read(&buffer[0], (int)numBytes, offset);
    if (rc == BE_SQLITE_OK) {
        runnableRequest.StageResponse(runnableRequest.CreateBlobIOResponse(buffer, true, blobLength));
        return;
    }
    setError(QueryResponse::Status::Error, "BlobIO: unable to read blob due to sqlite error");
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void QueryHelper::Execute(QueryAdaptorCache& adaptorCache, RunnableRequestBase& runnableRequest) {

    auto setError = [&] (QueryResponse::Status status, std::string err) {
        runnableRequest.StageResponse(runnableRequest.CreateErrorResponse(status, err));
    };
    if (runnableRequest.IsCancelled()) {
        runnableRequest.StageResponse(runnableRequest.CreateCancelResponse());
        return;
    }
    if (runnableRequest.IsTimeExceeded()) {
        runnableRequest.StageResponse(runnableRequest.CreateTimeoutResponse());
        return;
    }
    if (runnableRequest.GetRequest().GetKind() == QueryRequest::Kind::BlobIO) {
        auto& request = runnableRequest.GetRequest().GetAsConst<BlobIORequest>();
        auto& conn = request.UsePrimaryConnection() ? adaptorCache.GetConnection().GetPrimaryDb() : adaptorCache.GetConnection().GetDb();
        QueryHelper::ReadBlob(conn, runnableRequest);
    } else if (runnableRequest.GetRequest().GetKind() == QueryRequest::Kind::ECSql) {
        auto& request = runnableRequest.GetRequest().GetAsConst<ECSqlRequest>();
        auto& connection = adaptorCache.GetConnection();
        runnableRequest.BeginCloudSqliteTiming(request.UsePrimaryConnection() ? connection.GetPrimaryDb() : connection.GetDb());
        std::string sql = QueryHelper::FormatQuery(request.GetQuery().c_str());
        ECSqlStatus status;
        std::string err;
        bool isShutDownInProgress = false;
        bool resumed = false;
        adaptorCache.RefreshCursorConfig();
        std::string const emptyArgs;
        auto const& argsKey = adaptorCache.CanPark() ? runnableRequest.GetArgsKey() : emptyArgs;
        const auto prepareTimeStart = std::chrono::steady_clock::now();
        auto recordPrepareTime = [&]() {
            runnableRequest.SetPrepareTime(std::chrono::steady_clock::now() - prepareTimeStart);
        };

        auto adaptor = adaptorCache.TryGet(sql.c_str(), request, argsKey, resumed, status, err, runnableRequest.GetQueue(), isShutDownInProgress);
        if (adaptor == nullptr) {
            recordPrepareTime();
            if(isShutDownInProgress) {
                log_error("%s cancelling request [id=%" PRIu32 "] because %s.", GetTimestamp().c_str(), runnableRequest.GetId(), err.c_str());
                runnableRequest.StageResponse(runnableRequest.CreateShutDownResponse());
                return;
            }
            if (status.IsSQLiteError()) {
                if (status.GetSQLiteError() == BE_SQLITE_INTERRUPT) {
                    if (runnableRequest.IsCancelled()) {
                        runnableRequest.StageResponse(runnableRequest.CreateCancelResponse());
                        return;
                    } else if (runnableRequest.IsTimeExceeded()){
                        runnableRequest.StageResponse(runnableRequest.CreateTimeoutResponse());
                        return;
                    }
                }
            }
            setError(QueryResponse::Status::Error_ECSql_PreparedFailed, err);
            return;
        }
        runnableRequest.SetResumed(resumed);
        if (!resumed) {
            if (!request.GetArgs().TryBindTo(adaptor->GetStatement(), err)) {
                recordPrepareTime();
                adaptor->ResetCursor();
                adaptorCache.GetConnection().SyncCursorHints();
                setError(QueryResponse::Status::Error_ECSql_BindingFailed, err);
                return;
            }
            BindLimits(adaptor->GetStatement(), request.GetLimit());
        }
        recordPrepareTime();
        QueryHelper::Execute(adaptorCache, *adaptor, argsKey, runnableRequest);
    } else {
        setError(QueryResponse::Status::Error, "unsupported kind of request");
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
QueryExecutor::QueryExecutor(RunnableRequestQueue& queue, ECDbCR primaryDb, uint32_t pool_size) :m_queue(queue), m_connCache(primaryDb, pool_size),m_maxPoolSize(pool_size),m_threadCount(0) {
    if (pool_size < 1) {
        pool_size = ConcurrentQueryMgr::Config::Get().GetWorkerThreadCount();
    }
    for (uint32_t i = 0; i < pool_size; ++i) {
        m_threads.emplace_back(std::thread([&](){
            thread_local const auto execId = m_threadCount.fetch_add(1);
            std::vector<std::shared_ptr<void>> workerContexts;
            std::string startupError;
            try {
                for (auto const& hooks : m_connCache.GetPrimaryDb().GetImpl().GetConcurrentQueryExtensionHooks()) {
                    if (hooks.m_createWorkerContext) {
                        if (auto ctx = hooks.m_createWorkerContext())
                            workerContexts.push_back(std::move(ctx));
                    }
                }
            } catch (std::exception const& ex) {
                startupError = std::string("failed to initialize concurrent query worker: ") + ex.what();
            } catch (...) {
                startupError = "failed to initialize concurrent query worker";
            }
            log_trace("%s executor started [id=%" PRIu32 "]",GetTimestamp().c_str(), execId);
            do {
                std::shared_ptr<CachedConnection> conn;
                auto runnableQuery = m_queue.WaitForDequeue(m_connCache, conn, startupError.empty());
                if (runnableQuery != nullptr) {
                    if (!startupError.empty()) {
                        runnableQuery->SetResponse(runnableQuery->CreateErrorResponse(QueryResponse::Status::Error, startupError));
                        continue;
                    }
                    log_trace("%s executor [id=%" PRIu32 "] dequeued request [id=%" PRIu32 "]", GetTimestamp().c_str(), execId, runnableQuery->GetId());
                    runnableQuery->SetExecutorContext(execId, conn->Id());
                    log_trace("%s executor [id=%" PRIu32 "] with request [id=%" PRIu32 "] is assigned connection [id=%" PRIu32 "]",
                        GetTimestamp().c_str(),
                        runnableQuery->GetExecutorId(),
                        runnableQuery->GetId(),
                        runnableQuery->GetConnectionId());

                    std::unique_ptr<RunnableRequestBase> completedQuery;
                    conn->Execute([](QueryAdaptorCache& adaptorCache, RunnableRequestBase& runnableQuery) {
                        log_trace("%s executing [exec_id=%" PRIu32 ", conn_id=%" PRIu32 ", req_id=%" PRIu32 "] started.",
                            GetTimestamp().c_str() ,
                            runnableQuery.GetExecutorId(),
                            runnableQuery.GetConnectionId(),
                            runnableQuery.GetId());

                        if (runnableQuery.GetRequest().UsePrimaryConnection()) {
                            // Primary-connection requests must run synchronously on the caller thread
                            // (see RunnableRequestQueue::Enqueue -> ExecuteSynchronously). Executing them
                            // here on a worker thread would prepare against the primary connection while
                            // holding the primary ECDb mutex, reintroducing the worker/main-thread deadlock
                            // fixed in QueryAdaptorCache::TryGet (primary ECDb mutex held while accessing
                            // primary SQLite, vs. main thread holding primary SQLite and needing the ECDb mutex).
                            BeAssert(false && "primary-connection request must not run on a worker thread");
                            log_error("%s primary-connection request [id=%" PRIu32 "] reached worker thread; refusing to avoid deadlock.",
                                GetTimestamp().c_str(), runnableQuery.GetId());
                            runnableQuery.StageResponse(runnableQuery.CreateErrorResponse(
                                QueryResponse::Status::Error,
                                "primary-connection request must be executed synchronously on the caller thread"));
                        } else {
                            Savepoint txn(adaptorCache.GetConnection().GetDbR(), "concurrent_query");
                            QueryHelper::Execute(adaptorCache, runnableQuery);
                        }
                        log_trace("%s executing [exec_id=%" PRIu32 ", conn_id=%" PRIu32 ", req_id=%" PRIu32 "] ended.",
                            GetTimestamp().c_str(),
                            runnableQuery.GetExecutorId(),
                            runnableQuery.GetConnectionId(),
                            runnableQuery.GetId());

                    }, std::move(runnableQuery), &completedQuery);
                    conn.reset();
                    if (completedQuery != nullptr)
                        completedQuery->PublishPendingResponse();
                    m_queue.m_cond.notify_all();
                }
            } while(m_queue.GetState() != RunnableRequestQueue::State::Stop);
            workerContexts.clear();
            m_threadCount.fetch_sub(1);
            log_trace("%s executor stopped Id=%" PRIu32, GetTimestamp().c_str(), execId);
        }));
        // wait for atleast one thread to startup.
        while(m_threadCount.load() == 0) {
            std::this_thread::yield();
        }
    }
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
QueryExecutor::~QueryExecutor() {
    for (auto& th : m_threads) {
        if (th.joinable())
            th.join();
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
QueryMonitor::QueryMonitor(RunnableRequestQueue& queue, QueryExecutor& executor)
    :m_stop(false), m_queue(queue), m_executor(executor) {
    const auto& config = ConcurrentQueryMgr::Config::Get();
    m_pollInterval = config.GetMonitorPollInterval();
    auto notifyThreadHasStarted = std::make_unique<std::promise<void>>();
    log_trace("%s monitor started.", GetTimestamp().c_str());
    m_thread = std::thread([&](std::promise<void>* notifyWhenThreadStarted) {
        if (notifyWhenThreadStarted != nullptr) {
            notifyWhenThreadStarted->set_value();
        }
        do {
            m_queue.RemoveIf([&](RunnableRequestBase& request) {
                if (!request.IsTimeExceeded()) {
                    return false;
                }
                // send respond to client
                request.SetResponse(request.CreateTimeoutResponse());
                log_trace("%s monitor interrupt query [id=%" PRIu32 "] with timeout", GetTimestamp().c_str(), request.GetId());
                return true;
                });

            m_executor.GetConnectionCache().InterruptIf([](RunnableRequestBase const& request) {
                return request.IsTimeExceeded();
            }, false);

            m_executor.GetConnectionCache().SyncAttachDbs();
            try {
                m_executor.GetConnectionCache().ExpireCursors();
            } catch (std::exception const& ex) {
                log_error("failed to expire concurrent query cursors: %s", ex.what());
            }
            m_queue.IfReadyForAutoShutdown([&](){
                if (!m_executor.GetConnectionCache().TryBlockPrimaryConnectionForShutdown())
                    return;
                m_queue.Stop();
                log_trace("%s monitor invoking autoshutdown.", GetTimestamp().c_str());
                std::thread([&]() {
                    ConcurrentQueryMgr::Shutdown(m_queue.GetECDb());
                }).detach();
            });

            std::unique_lock<std::mutex> lock(m_queryMonitorMutex);
            m_queryMonitorCv.wait_for(lock,m_pollInterval,[&]{ return m_stop.load() == true; });
            m_queryMonitorCv.notify_all();
            std::this_thread::yield();
        } while (m_stop.load() == false);
        log_trace("%s monitor stopped.", GetTimestamp().c_str());
    }, notifyThreadHasStarted.get());
    notifyThreadHasStarted->get_future().get();
    notifyThreadHasStarted = nullptr;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
QueryMonitor::~QueryMonitor() {
    m_stop.store(true);
    m_queryMonitorCv.notify_all();
    if (m_thread.joinable())
        m_thread.join();
}

ConcurrentQueryMgr::ConcurrentQueryMgr(ECDbCR ecdb){ m_impl = new Impl(ecdb);}
ConcurrentQueryMgr::~ConcurrentQueryMgr(){ delete m_impl;}
QueryResponse::Future ConcurrentQueryMgr::Enqueue(QueryRequest::Ptr request) { return m_impl->Enqueue(std::move(request)); }
void ConcurrentQueryMgr::Enqueue(QueryRequest::Ptr request, OnCompletion onCompletion){ m_impl->Enqueue(std::move(request), onCompletion); }
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------

ECSqlReader::ECSqlReader(ConcurrentQueryMgr& mgr, std::string ecsql,  ECSqlParams const& args)
    :m_mgr(mgr), m_ecsql(ecsql), m_args(args),m_globalOffset(0),m_done(false),m_it(0) {
    m_cursorId = BeGuid(true).ToString();
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
bool ECSqlReader::Next() {
    if (m_it < m_rows.size())
        ++m_it;
    if (m_it >= m_rows.size()) {
        if (m_done || Read() == 0) {
            return false;
        }
        m_it = 0;
    }
    return true;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
uint32_t ECSqlReader::Read() {
    if (m_done) {
        return 0;
    }
    const auto readMeta  = m_columns.empty();
    auto request = ECSqlRequest::MakeRequest(m_ecsql);
    request->SetArgs(m_args);
    request->SetCursorId(m_cursorId);
    request->SetIncludeMetaData(readMeta);
    request->SetConvertClassIdsToClassNames(true);
    m_globalOffset += m_rows.size();
    request->SetLimit(QueryLimit(-1, m_globalOffset));
    auto future = m_mgr.Enqueue(std::move(request));
    auto response = future.Get();
    if (response->IsError())
        throw std::runtime_error(response->GetError());

    auto& ecsqlResp = response->GetAsRef<ECSqlResponse>();
    // Parse replaces the root but does not reclaim the preceding batch's pooled allocations.
    m_rows = BeJsDocument();
    m_rows.Parse(ecsqlResp.asJsonString());
    m_done = ecsqlResp.IsDone();
    if (readMeta) {
        m_columns = std::move(ecsqlResp.GetProperties());
    }
    return ecsqlResp.GetRowCount();
}


//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
BeJsConst ECSqlReader::Row::GetValue(int index) const {
    if (index < 0 || index >= (int)m_row.size())
        return BeJsDocument::Null();
    return m_row[(BeJsConst::ArrayIndex)index];
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
BeJsConst ECSqlReader::Row::GetValue(std::string const& name) const {
    const auto& col  = m_columns[name];
    if (!col.IsValid())
        return BeJsDocument::Null();
    return GetValue(col.GetIndex());
}


//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
BeJsDocument ECSqlReader::Row::ToJson(Format fmt) const {
    BeJsDocument v;
    v.toObject();
    for (auto& col : m_columns ){
        if (fmt== Format::UseJsonName)
            v[col.GetJsonName()].From(GetValue(col.GetIndex()));
        else
            v[col.GetName()].From(GetValue(col.GetIndex()));
    }
    return v;
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void QueryResponse::Stats::ToJs(BeJsValue& v) const {
    v.toObject();
    v[kCpuTime] = (int64_t)m_cpuTime.count();
    v[kTotalTime] = m_totalTime.count();
    v[kTimeLimit] = (int64_t)m_timeLimit.count();
    v[kMemLimit] = m_memLimit;
    v[kMemUsed] = m_memUsed;
    v[kPrepareTime] = m_prepareTime.count();
    v["resumed"] = m_resumed;
    if (!m_cloudSqliteTimingState.empty()) {
        v["cloudSqliteTimingState"] = m_cloudSqliteTimingState;
        if (m_cloudSqliteTimingState == "measured") {
            v["downloadTime"] = m_downloadTime;
            v["executionTime"] = m_executionTime;
            v["downloadBlocks"] = m_downloadBlocks;
            v["downloadBytes"] = m_downloadBytes;
        }
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ConcurrentQueryMgr::Impl::Impl(ECDbCR ecdb): m_executor(m_queue, ecdb),m_monitor(m_queue, m_executor),m_queue(ecdb) {

}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ConcurrentQueryMgr::Impl::~Impl() {
    m_queue.Stop();
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
std::shared_ptr<CachedQueryAdaptor> ConcurrentQueryMgr::Impl::LeaseStatement(Utf8CP ecsql, bool logErrors, ECSqlStatus& status, std::string& error, bool& shuttingDown) {
    auto& connCache = m_executor.GetConnectionCache();
    if (m_queue.GetState() == RunnableRequestQueue::State::Stop) {
        shuttingDown = true;
        return nullptr;
    }
    auto conn = connCache.TryGetSyncConnection();
    if (conn == nullptr) {
        shuttingDown = true;
        return nullptr;
    }
    return conn->GetAdaptorCacheR().Lease(ecsql, logErrors, status, error);
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ECSqlStatementLease::~ECSqlStatementLease() { Release(); }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ECSqlStatement* ECSqlStatementLease::GetStatement() const {
    if (m_entry == nullptr || m_entry->GetLeaseOwner() == nullptr || !m_entry->GetStatement().IsPrepared())
        return nullptr;
    return &m_entry->GetStatement();
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
uint64_t ECSqlStatementLease::GetStatementId() const {
    return m_entry == nullptr ? 0 : m_entry->GetStatementId();
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ECSqlRowAdaptor* ECSqlStatementLease::ConfigureRowAdaptor(JsReadOptions const& options) {
    auto stmt = GetStatement();
    if (stmt == nullptr)
        return nullptr;
    auto& adaptor = m_entry->GetJsonAdaptor();
    adaptor.GetOptions() = options;
    m_entry->GetRowRenderer().BeginPage(*stmt, adaptor);
    return &adaptor;
}

ECSqlRowAdaptor* ECSqlStatementLease::GetRowAdaptor() const {
    return GetStatement() == nullptr ? nullptr : &m_entry->GetJsonAdaptor();
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ECSqlStatementLease::JsonRowResult ECSqlStatementLease::WriteRowAsJson(rapidjson::StringBuffer& json, size_t maxBytes) {
    auto stmt = GetStatement();
    if (stmt == nullptr)
        return JsonRowResult::RequiresDirectRendering;
    auto& adaptor = m_entry->GetJsonAdaptor();
    auto& renderer = m_entry->GetRowRenderer();
    BoundedECSqlJsonWriter writer(json, maxBytes);
    bool written;
    if (renderer.CanRender(adaptor)) {
        written = renderer.WriteRow(writer, *stmt, adaptor);
    } else {
        alignas(std::max_align_t) char rowBuffer[4096];
        rapidjson::MemoryPoolAllocator<> rowAllocator(rowBuffer, sizeof(rowBuffer));
        rapidjson::Document rowDoc(&rowAllocator);
        BeJsValue rowJson(rowDoc);
        written = adaptor.RenderRowAsArray(rowJson, ECSqlStatementRow(*stmt)) == SUCCESS && rowDoc.Accept(writer);
    }
    if (writer.LimitExceeded())
        return JsonRowResult::SizeLimitExceeded;
    return written ? JsonRowResult::Success : JsonRowResult::RequiresDirectRendering;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void ECSqlStatementLease::Release() {
    if (m_entry == nullptr)
        return;
    if (auto owner = m_entry->GetLeaseOwner())
        owner->ReturnLease(*m_entry);
    m_entry = nullptr;
}

//---------------------------------------------------------------------------------------
// @bsimethod
// static
//---------------------------------------------------------------------------------------
std::unique_ptr<ECSqlStatementLease> ConcurrentQueryMgr::LeaseStatement(ECDbCR ecdb, Utf8CP ecsql, bool logErrors, ECSqlStatus& status, std::string& error) {
    // An idle auto-shutdown may be tearing down the current instance; wait for it and lease from the next one.
    std::optional<std::chrono::steady_clock::time_point> deadline;
    while (true) {
        std::shared_ptr<CachedQueryAdaptor> entry;
        bool shuttingDown = false;
        status = ECSqlStatus::Error;
        error.clear();
        WithInstance(ecdb, [&](ConcurrentQueryMgr& mgr) {
            entry = mgr.m_impl->LeaseStatement(ecsql, logErrors, status, error, shuttingDown);
        });
        if (entry != nullptr)
            return std::make_unique<ECSqlStatementLease>(std::move(entry));
        if (!shuttingDown)
            return nullptr;
        auto const now = std::chrono::steady_clock::now();
        if (!deadline)
            deadline = now + 10s;
        if (now >= *deadline) {
            error = "Concurrent query is shutting down, cannot lease a statement.";
            return nullptr;
        }
        std::this_thread::sleep_for(1ms);
    }
}

ConcurrentQueryMgr::Config ConcurrentQueryMgr::Config::s_config = ConcurrentQueryMgr::Config::GetFromEnv();

//---------------------------------------------------------------------------------------
// @bsimethod
// static
//---------------------------------------------------------------------------------------
// Serializes access to the global s_config snapshot. Config can be reset at runtime from the JS
// main thread (ConcurrentQueryResetConfig) while worker threads read it during query execution, so
// Get() returns a copy taken under this lock rather than a reference into the shared global.
static std::mutex& GetConfigMutex() {
    static std::mutex s_configMutex;
    return s_configMutex;
}

ConcurrentQueryMgr::Config ConcurrentQueryMgr::Config::Get() {
    std::lock_guard<std::mutex> lock(GetConfigMutex());
    return s_config;
}

//---------------------------------------------------------------------------------------
// @bsimethod
// static
//---------------------------------------------------------------------------------------
ConcurrentQueryMgr::Config ConcurrentQueryMgr::Config::Reset(std::optional<Config> conf) {
    // Compute the (possibly env-derived) new config outside the lock; only the swap needs protection.
    Config newConf = conf.value_or(ConcurrentQueryMgr::Config::GetFromEnv());
    std::lock_guard<std::mutex> lock(GetConfigMutex());
    s_config = newConf;
    return s_config;
}


//---------------------------------------------------------------------------------------
// @bsimethod
// static
//---------------------------------------------------------------------------------------
void ConcurrentQueryMgr::WithInstance(ECDbCR ecdb, std::function<void(ConcurrentQueryMgr&)> cb) {
    if (!ecdb.IsDbOpen()) {
        throw std::runtime_error("ecdb is closed or not open");
    }

    auto& appKey = ConcurrentQueryAppData::GetKey();
    RefCountedPtr<ConcurrentQueryAppData> appData;
    if(true) {
        BeMutexHolder lock (ecdb.GetImpl().GetMutex());
        appData = ecdb.FindAppDataOfType<ConcurrentQueryAppData>(appKey);
        if (appData.IsNull()) {
            appData = ConcurrentQueryAppData::Create(ecdb);
            ecdb.AddAppData(appKey, appData.get());
        }
    }
    cb (appData->GetConcurrentQuery());
}

//---------------------------------------------------------------------------------------
// @bsimethod
// static
//---------------------------------------------------------------------------------------
void ConcurrentQueryMgr::Shutdown(ECDbCR ecdb) {
    if (!ecdb.IsDbOpen()) {
        throw std::runtime_error("ecdb is closed or not open");
    }

    BeMutexHolder lock (ecdb.GetImpl().GetMutex());
    const auto& appKey = ConcurrentQueryAppData::GetKey();
    if (ecdb.FindAppDataOfType<ConcurrentQueryAppData>(appKey).IsValid()) {
        ecdb.DropAppData(appKey);
    }
}
//---------------------------------------------------------------------------------------
// @bsimethod
// static
//---------------------------------------------------------------------------------------
void ConcurrentQueryMgr::RegisterExtensionHooks(ECDbCR ecdb, ExtensionHooks hooks) {
    ecdb.GetImpl().RegisterConcurrentQueryExtensionHooks(std::move(hooks));
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void QueryRequest::FromJs(BeJsConst const& val) {
    if (auto value = val[JQuota]; value.isObject()) {
        m_quota = QueryQuota::FromJs(value);
    }
    if (auto value = val[JPriority]; value.isNumeric()) {
        m_priority = value.asInt();
    }
    if (auto value = val[JUsePrimaryConn]; value.isBool()) {
        m_usePrimaryConn = value.asBool();
    }
    if (auto value = val[JKind]; value.isNumeric()) {
        m_kind = (Kind)value.asInt();
    }
    if (auto value = val[JRestartToken]; value.isString()) {
        m_restartToken = value.asCString();
    }
    if (auto value = val[JDelay]; value.isNumeric()) {
        m_delay = std::chrono::milliseconds(value.asInt());
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void BlobIORequest::FromJs(BeJsConst const& val) {
    QueryRequest::FromJs(val);
    if (GetKind() != QueryRequest::Kind::BlobIO) {
        throw std::runtime_error("expecting BlobIORequest");
    }
    if (val.isStringMember(JClassName)) {
        m_className = val[JClassName].asCString();
    }
    if (val.isStringMember(JAccessString)) {
        m_accessString = val[JAccessString].asCString();
    }
    if (val.isStringMember(JInstanceId)) {
        m_ecInstanceId = BeInt64Id::FromString(val[JInstanceId].asCString()).GetValueUnchecked();
    }
    if (val.isObjectMember(JRange)) {
        m_range = QueryLimit::FromJs(val[JRange]);
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void ECSqlRequest::FromJs(BeJsConst const& val) {
    QueryRequest::FromJs(val);
    if (val.isBoolMember("collectCloudSqliteStats"))
        m_collectCloudSqliteStats = val["collectCloudSqliteStats"].asBool();
    if (GetKind() != QueryRequest::Kind::ECSql) {
        throw std::runtime_error("expecting ECSqlRequest");
    }
    if (auto value = val[JQuery]; value.isString()) {
        m_query = value.asCString();
    }
    if (auto value = val[JCursorId]; value.isString()) {
        m_cursorId = value.asCString();
    }
    if (auto value = val[JArgs]; value.isObject()) {
        m_args.FromJs(value);
    }
    if (auto value = val[JSuppressLogErrors]; value.isBool()) {
        m_suppressLogErrors = value.asBool();
    }
    if (auto value = val[JIncludeMetaData]; value.isBool()) {
        m_includeMetaData = value.asBool();
    }
    if (auto value = val[JAbbreviateBlobs]; value.isBool()) {
        m_abbreviateBlobs = value.asBool();
    }
    if (auto value = val[JConvertClassIdsToClassNames]; value.isBool()) {
        m_convertClassIdsToClassNames = value.asBool();
    }
    if (auto value = val[JLimit]; value.isObject()) {
        m_limit = QueryLimit::FromJs(value);
    }
    if (auto value = val[JValueFormat]; value.isNumeric()) {
        m_valueFmt = (ECSqlValueFormat)value.asInt();
    }
    if (auto value = val[JsReadOptions::JDoNotConvertClassIdsToClassNamesWhenAliased]; value.isBool()) {
        m_doNotConvertClassIdsToClassNamesWhenAliased = value.asBool();
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
QueryRequest::Ptr QueryRequest::Deserialize(BeJsValue const& val) {
    Kind kind;
    if (auto value = val[JKind]; value.isNumeric()) {
        kind = (Kind)value.asInt();
    } else {
        throw std::runtime_error("concurrent query: unsupported query request type");
    }

    QueryRequest::Ptr ptr;
    if (kind == Kind::BlobIO) {
        ptr = BlobIORequest::MakeRequest("", "", 0);
    } else if (kind == Kind::ECSql) {
        ptr = ECSqlRequest::MakeRequest("");
    } else {
        throw std::runtime_error("concurrent query: unsupported query request type");
    }
    ptr->FromJs(val);
    return ptr;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void QueryResponse::ToJs(BeJsValue& v, bool includeData) const {
    v.toObject();
    v[JKind] = (int)m_kind;
    v[JError] = m_error;
    v[JStatus] = (int)m_status;
    auto stats = v[JStats];
    m_stats.ToJs(stats);
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void ECSqlResponse::ToJs(BeJsValue& v, bool includeData) const {
    QueryResponse::ToJs(v, includeData);
    v[JRowCount] = m_rowCount;
    if (includeData) {
        v[JData] = m_dataJson;
    }
    auto meta = v[JMeta];
    m_properties.ToJs(meta);
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void BlobIOResponse::ToJs(BeJsValue& v, bool includeData) const {
    QueryResponse::ToJs(v, includeData);
    if (includeData) {
        v[JData].SetBinary(GetData(), GetLength());
    }
    v[JBlobSize]= GetRawBlobSize();
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
BeInt64Id ECSqlParams::ECSqlParam::GetValueId() const {
    BeAssert(m_type == Type::Id);
    return BeInt64Id::FromString(m_val.asCString());
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
std::string ECSqlParams::ECSqlParam::GetValueString() const {
    BeAssert(m_type == Type::String);
    return m_val.asCString();
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
double ECSqlParams::ECSqlParam::GetValueDouble() const {
    BeAssert(m_type == Type::Double);
    return m_val.asDouble();
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
int64_t ECSqlParams::ECSqlParam::GetValueLong() const {
    BeAssert(m_type == Type::Long);
    return m_val.asInt64();
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
int ECSqlParams::ECSqlParam::GetValueInt() const {
    BeAssert(m_type == Type::Integer);
    return m_val.asInt();
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
bool ECSqlParams::ECSqlParam::GetValueBool() const {
    BeAssert(m_type == Type::Boolean);
    return m_val.asBool();
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
DPoint2d ECSqlParams::ECSqlParam::GetValuePoint2d() const {
    BeAssert(m_type == Type::Point2d);
    return DPoint2d::From(m_val[Jx].asDouble(), m_val[Jy].asDouble());
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
DPoint3d ECSqlParams::ECSqlParam::GetValuePoint3d() const {
    BeAssert(m_type == Type::Point3d);
    return DPoint3d::From(m_val[Jx].asDouble(), m_val[Jy].asDouble(), m_val[Jz].asDouble() );
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
bvector<Byte> ECSqlParams::ECSqlParam::GetValueBlob() const {
    bvector<Byte> byteArray;
    std::string base64 = m_val.asCString();
    Base64Utilities::Decode(byteArray, base64.c_str(), base64.size());
    return byteArray;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
BeIdSet ECSqlParams::ECSqlParam::GetValueIdSet() const {
    BeAssert(m_type == Type::IdSet);
    uint64_t count;
    std::string err;
    Utf8CP str = m_val.asCString();
    if (!TryCountIdSet(str, count, err))
        throw std::runtime_error(err);
    if (count > MaxIdSetCount)
        throw std::runtime_error(SqlPrintfString("IdSet parameter holds more than the maximum of %" PRIu64 " Ids", MaxIdSetCount).GetUtf8CP());
    BeIdSet set;
    set.FromString(str);
    return set;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
static bool ParseIdSetHex(Utf8CP& p, uint64_t& value) {
    // Uppercase only, as in BeIdSet::FromCompactString.
    value = 0;
    Utf8CP start = p;
    for (; (*p >= '0' && *p <= '9') || (*p >= 'A' && *p <= 'F'); ++p) {
        if ((value >> 60) != 0)
            return false;
        value = (value << 4) | static_cast<uint64_t>(*p >= 'A' ? *p - 'A' + 10 : *p - '0');
    }
    return p != start;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
static bool ParseIdSetDecimal(Utf8CP& p, uint64_t& value) {
    // A leading '-' wraps, as strtoull does in BeIdSet::FromReadableString. BeIdSet::ToReadableString
    // writes Ids with the high bit set as negative numbers.
    const bool negative = *p == '-';
    if (negative)
        ++p;
    value = 0;
    Utf8CP start = p;
    for (; *p >= '0' && *p <= '9'; ++p) {
        const uint64_t digit = static_cast<uint64_t>(*p - '0');
        if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10)
            return false;
        value = value * 10 + digit;
    }
    if (negative)
        value = 0 - value;
    return p != start;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
bool ECSqlParams::TryCountIdSet(Utf8CP idSet, uint64_t& count, std::string& err) {
    count = 0;
    if (idSet == nullptr || *idSet == '\0')
        return true;

    auto malformed = [&]() {
        err = "IdSet parameter value is not a valid Id set string";
        return false;
    };
    const uint64_t maxCount = std::numeric_limits<uint64_t>::max();

    Utf8CP p = idSet;
    if (*p == '+') {
        // Compact form: +increment[*multiplier]... where each run adds `multiplier` Ids, each `increment` past the previous.
        // The count cannot overflow: each Id is at least 1 past the previous, and the last Id is checked below.
        uint64_t prev = 0;
        ++p;
        while (true) {
            uint64_t increment, mult = 1;
            if (!ParseIdSetHex(p, increment) || increment == 0)
                return malformed();
            if (*p == '*') {
                ++p;
                if (!ParseIdSetHex(p, mult) || mult == 0)
                    return malformed();
            }
            if (increment > (maxCount - prev) / mult)
                return malformed();
            prev += increment * mult;
            count += mult;
            if (*p == '\0')
                return true;
            if (*p++ != '+')
                return malformed();
        }
    }

    // Readable form: comma separated values and inclusive ranges, e.g. 1-3,5.
    while (true) {
        uint64_t first, last;
        if (!ParseIdSetDecimal(p, first))
            return malformed();
        last = first;
        if (*p == '-') {
            ++p;
            if (!ParseIdSetDecimal(p, last))
                return malformed();
        }
        if (last < first)
            std::swap(first, last);
        // The range holds last - first + 1 Ids; compare without adding 1, which can overflow.
        if (last - first >= maxCount - count)
            return malformed();
        count += last - first + 1;
        if (*p == '\0')
            return true;
        if (*p++ != ',')
            return malformed();
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ECSqlParams::ECSqlParam::ECSqlParam(std::string const& name, DPoint2d const& val): m_type(Type::Point2d),  m_name(name){
    m_val.toObject();
    m_val[Jx]= val.x;
    m_val[Jy]= val.y;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ECSqlParams::ECSqlParam::ECSqlParam(std::string const& name, DPoint3d const& val): m_type(Type::Point3d), m_name(name){
    m_val.toObject();
    m_val[Jx]= val.x;
    m_val[Jy]= val.y;
    m_val[Jz]= val.z;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ECSqlParams::ECSqlParam::ECSqlParam(std::string const& name, bvector<Byte> const& val): m_type(Type::Blob), m_name(name){
    Utf8String base64;
    Base64Utilities::Encode(base64, &val[0], val.size());
    m_val.SetString(base64);
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
static int ParseParameterIndex(Utf8CP name) {
    const intmax_t num = strtoimax(name, nullptr, 10);
    if ((num == INTMAX_MAX && errno == ERANGE) || num == 0) {
        return -1;
    }
    return (int)num;
}

int ECSqlParams::ECSqlParam::GetIndex() const {
    return ParseParameterIndex(m_name.c_str());
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
std::vector<std::string> ECSqlParams::GetKeys() const {
    std::vector<std::string> keys;
    for(auto& p : m_params){
        keys.push_back(p.first);
    }
    return keys;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void ECSqlParams::ToJs(BeJsValue val) {
    val.toObject();
    for(auto& p : m_params) {
        auto param = val[p.first.c_str()];
        param[JType] = (int)p.second.GetType();
        param[JValue].From(p.second.GetValue());
    }
}

std::string ECSqlParams::GetCacheKey() const {
    BeJsDocument val;
    val.toObject();
    // The map fixes parameter order. Compare the full typed serialization, not just a hash.
    for (auto const& p : m_params) {
        auto param = val[p.first.c_str()];
        param[JType] = (int)p.second.GetType();
        param[JValue].From(p.second.GetValue());
    }
    return val.Stringify();
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void ECSqlParams::FromJs(BeJsConst val) {
    m_params.clear();
    val.ForEachProperty([&](Utf8CP name, BeJsConst param) {
        if (param.isMember(JType) && param.isMember(JValue))
            m_params[name] = ECSqlParam(name, (ECSqlParam::Type)param[JType].asInt(), param[JValue]);

        return false;
    });
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
bool ECSqlParams::TryBindTo(ECSqlStatement& stmt, std::string& err) const {
    uint64_t idSetBudget = MaxIdSetCount;
    for (auto const& kp : m_params) {
        auto const& param = kp.second;
        if (!TryBindParameter(stmt, param.GetName(), param.GetType(), param.GetValue(), idSetBudget, err))
            return false;
    }
    return true;
}

bool ECSqlParams::TryBindParameter(ECSqlStatement& stmt, std::string const& name, ECSqlParam::Type type, BeJsConst value, uint64_t& idSetBudget, std::string& err) {
    const int parsedIndex = ParseParameterIndex(name.c_str());
    const bool isIndexed = parsedIndex != -1;
    int index = isIndexed ? parsedIndex : stmt.GetParameterIndex(name.c_str());
    if (index < 1) {
        if (isIndexed)
            err = "expecting binding index to be > 0";
        else
            err = SqlPrintfString("fail to find param index for named param '%s'", name.c_str()).GetUtf8CP();
        return false;
    }
    ECSqlStatus st;
    switch(type) {
        case ECSqlParam::Type::Boolean:
            st = stmt.BindBoolean(index, value.asBool()); break;
        case ECSqlParam::Type::Double:
            st = stmt.BindDouble(index, value.asDouble()); break;
        case ECSqlParam::Type::Id:
            st = stmt.BindId(index, BeInt64Id::FromString(value.asCString())); break;
        case ECSqlParam::Type::IdSet: {
            uint64_t idCount;
            if (!TryCountIdSet(value.asCString(), idCount, err)) {
                err = SqlPrintfString("failed to bind param '%s': %s", name.c_str(), err.c_str()).GetUtf8CP();
                return false;
            }
            if (idCount > idSetBudget) {
                err = SqlPrintfString("failed to bind param '%s': IdSet parameters hold more than the maximum of %" PRIu64 " Ids", name.c_str(), MaxIdSetCount).GetUtf8CP();
                return false;
            }
            idSetBudget -= idCount;
            BeIdSet values;
            values.FromString(value.asCString());
            BinderInfo const& binderInfo = stmt.GetBinderInfo(index);
            if(binderInfo.GetType() == BinderInfo::BinderType::VirtualSet) {
                std::shared_ptr<IdSet<BeInt64Id>> idSet = std::make_shared<IdSet<BeInt64Id>>(std::move(values));
                st = stmt.BindVirtualSet(index, idSet);
            }
            else if(binderInfo.GetType() == BinderInfo::BinderType::Array && binderInfo.IsForIdSet()) {
                bool allElementsAdded = true;
                IECSqlBinder& binder = stmt.GetBinder(index);
                IdSet<BeInt64Id> set(std::move(values));
                for(auto& ids: set) {
                    if(!ids.IsValid()) {
                        allElementsAdded = false;
                        break;
                    }
                    st = binder.AddArrayElement().BindInt64((int64_t) ids.GetValue());
                    if(!st.IsSuccess()) {
                        allElementsAdded = false;
                        break;
                    }
                }
                st = allElementsAdded ? ECSqlStatus::Success : ECSqlStatus::Error;
            }
            else
                st = ECSqlStatus::Error;
            break;
        }
        case ECSqlParam::Type::Integer:
            st = stmt.BindInt(index, value.asInt()); break;
        case ECSqlParam::Type::Long:
            st = stmt.BindInt64(index, value.asInt64()); break;
        case ECSqlParam::Type::Null:
            st = stmt.BindNull(index); break;
        case ECSqlParam::Type::Point2d:
            st = stmt.BindPoint2d(index, DPoint2d::From(value["x"].asDouble(), value["y"].asDouble())); break;
        case ECSqlParam::Type::Point3d:
            st = stmt.BindPoint3d(index, DPoint3d::From(value["x"].asDouble(), value["y"].asDouble(), value["z"].asDouble())); break;
        case ECSqlParam::Type::String:
            st = stmt.BindText(index, value.asCString(), IECSqlBinder::MakeCopy::Yes); break;
        case ECSqlParam::Type::Blob: {
            bvector<Byte> buffer;
            std::string base64 = value.asCString();
            Base64Utilities::Decode(buffer, base64.c_str(), base64.size());
            st = stmt.BindBlob(index, buffer.data(), (int)buffer.size(), IECSqlBinder::MakeCopy::Yes); break;
        }
        case ECSqlParam::Type::Struct: {
            err = "Struct type binding not supported";
            return false;
        }
        default: {
            err = SqlPrintfString("unsupported parameter type '%d'", (int)type).GetUtf8CP();
            return false;
        }
    }
    // Preserve TryBindTo's existing behavior: individual binder statuses do not fail the request.
    (void) st;
    return true;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ECSqlParams::ECSqlParam& ECSqlParams::ECSqlParam::operator = (ECSqlParam && rhs) {
    if (this != &rhs) {
        m_val = std::move(rhs.m_val);
        m_type = std::move(rhs.m_type);
        m_name = std::move(rhs.m_name);
    }
    return *this;
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ECSqlParams::ECSqlParam& ECSqlParams::ECSqlParam::operator = (const ECSqlParam & rhs) {
    if (this != &rhs) {
        m_val.From(rhs.m_val);
        m_type = rhs.m_type;
        m_name = rhs.m_name;
    }
    return *this;
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ECSqlParams& ECSqlParams::operator = (ECSqlParams && rhs) {
    if (this != &rhs) {
        m_params = std::move(rhs.m_params);
    }
    return *this;
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ECSqlParams& ECSqlParams::operator = (const ECSqlParams & rhs) {
    if (this != &rhs) {
        m_params = rhs.m_params;
    }
    return *this;
}
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ConcurrentQueryMgr::Config::Config():
    m_quota(DEFAULT_QUOTA_MAX_TIME, DEFAULT_QUOTA_MAX_MEM),
    m_workerThreadCount(DEFAULT_WORKER_THREAD_COUNT),
    m_requestQueueSize(DEFAULT_REQUEST_QUERY_SIZE),
    m_ignorePriority(DEFAULT_IGNORE_PRIORITY),
    m_ignoreDelay(DEFAULT_IGNORE_DELAY),
    m_doNotUsePrimaryConnToPrepare(DEFAULT_DONOT_USE_PRIMARY_CONN_TO_PREPARE),
    m_autoShutdownWhenIdleForSeconds(DEFAULT_SHUTDOWN_WHEN_IDLE_FOR_SECONDS),
    m_monitorPollInterval(std::chrono::milliseconds(DEFAULT_MONITOR_POLL_INTERVAL)),
    m_progressOpCount(DEFAULT_PROGRESS_OP_COUNT),
    m_statementCacheSizePerWorker(DEFAULT_STATEMENT_CACHE_SIZE_PER_WORKER), m_memoryMapFileSize(0){
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ConcurrentQueryMgr::Config& ConcurrentQueryMgr::Config::SetCacheSizeInKB(uint32_t size) {
    if (size > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
        throw std::invalid_argument("cacheSizeInKB must not exceed 2147483647");
    m_cacheSizeInKB = size;
    return *this;
}

bool ConcurrentQueryMgr::Config::Equals(Config const& rhs) const {
    if (m_quota.MaxMemoryAllowed() != rhs.GetQuota().MaxMemoryAllowed())
        return false;
    if (m_quota.MaxTimeAllowed() != rhs.GetQuota().MaxTimeAllowed())
        return false;
    if (m_workerThreadCount != rhs.GetWorkerThreadCount())
        return false;
    if (m_requestQueueSize != rhs.GetRequestQueueSize())
        return false;
    if (m_ignorePriority != rhs.GetIgnorePriority())
        return false;
    if (m_ignoreDelay != rhs.GetIgnoreDelay())
        return false;
    if (m_doNotUsePrimaryConnToPrepare != rhs.GetDoNotUsePrimaryConnToPrepare())
        return false;
    if (m_autoShutdownWhenIdleForSeconds != rhs.GetAutoShutdownWhenIdleForSeconds())
        return false;
    if (m_statementCacheSizePerWorker != rhs.GetStatementCacheSizePerWorker())
        return false;
    if (m_monitorPollInterval != rhs.GetMonitorPollInterval())
        return false;
    if (m_memoryMapFileSize != rhs.GetMemoryMapFileSize())
        return false;
    if (m_cacheSizeInKB != rhs.GetCacheSizeInKB())
        return false;
    if (m_enableCursors != rhs.GetEnableCursors() || m_maxCursorsPerWorker != rhs.GetMaxCursorsPerWorker() ||
        m_cursorIdleTimeout != rhs.GetCursorIdleTimeout())
        return false;
    return true;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ConcurrentQueryMgr::Config const& ConcurrentQueryMgr::Config::GetDefault() {
    static Config s_config;
    return s_config;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ConcurrentQueryMgr::Config ConcurrentQueryMgr::Config::From(std::string const& json) {
    if (json.empty()) {
        return Config::GetDefault();
    }
    LOG.infov("config from env: %s", json.c_str());
    BeJsDocument val(json);
    if (!val.isObject()) {
        return Config::GetDefault();
    }
    return From(val);
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void ConcurrentQueryMgr::Config::To(BeJsValue val) const {
    if (!val.isObject()) {
        val.toObject();
    }
    val[Config::JThreads] = GetWorkerThreadCount();
    val[Config::JQueueSize] = GetRequestQueueSize();
    val[Config::JIgnorePriority] = GetIgnorePriority();
    val[Config::JIgnoreDelay] = GetIgnoreDelay();
    val[Config::JDoNotUsePrimaryConnToPrepare] = GetDoNotUsePrimaryConnToPrepare();
    val[Config::JAutoShutdownWhenIdleForSeconds] =static_cast<uint32_t>(GetAutoShutdownWhenIdleForSeconds().count());
    val[Config::JStatementCacheSizePerWorker] = GetStatementCacheSizePerWorker();
    val[Config::JMonitorPollInterval] = static_cast<uint32_t>(GetMonitorPollInterval().count());
    val[Config::JMemoryMapFileSize] = GetMemoryMapFileSize();
    if (m_cacheSizeInKB)
        val[Config::JCacheSizeInKB] = *m_cacheSizeInKB;
    else
        val.removeMember(Config::JCacheSizeInKB);
    val[Config::JProgressOpCount] = GetProgressOpCount();
    val[Config::JEnableCursors] = GetEnableCursors();
    val[Config::JMaxCursorsPerWorker] = GetMaxCursorsPerWorker();
    val[Config::JCursorIdleTimeout] = static_cast<uint32_t>(GetCursorIdleTimeout().count());
    auto quota = val[Config::JQuota];
    m_quota.ToJs(quota);
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ConcurrentQueryMgr::Config ConcurrentQueryMgr::Config::From(BeJsValue val) {
    if (!val.isObject()) {
        return GetFromEnv();
    }
    auto defaultConfig = Config::GetFromEnv();
    Config config = defaultConfig;
    if (val.isNumericMember(Config::JThreads)) {
        auto threads = val[Config::JThreads].asUInt(defaultConfig.GetWorkerThreadCount());
        if (threads > std::thread::hardware_concurrency() || threads < MIN_WORKER_THREAD_COUNT) {
            threads = Config::GetDefault().GetWorkerThreadCount();
        }
        config.SetWorkerThreadCount(threads);
    }
    if(val.isNumericMember(Config::JProgressOpCount)){
        auto progressOpCount = val[Config::JProgressOpCount].asUInt(defaultConfig.GetProgressOpCount());
        if (progressOpCount < MIN_PROGRESS_OP_COUNT || progressOpCount > MAX_PROGRESS_OP_COUNT) {
            progressOpCount = Config::GetDefault().GetProgressOpCount();
        }
        config.SetProgressOpCount(progressOpCount);
    }
    if (val.isNumericMember(Config::JQueueSize)) {
        auto queueSize = val[Config::JQueueSize].asUInt(defaultConfig.GetRequestQueueSize());
        if (queueSize < RunnableRequestQueue::kMinQueueSize || queueSize > MAX_REQUEST_QUERY_SIZE) {
            queueSize = Config::GetDefault().GetRequestQueueSize();
        }
        config.SetRequestQueueSize(queueSize);
    }
    if (val.isBoolMember(Config::JIgnorePriority)) {
        const auto ignorePriority = val[Config::JIgnorePriority].asBool(defaultConfig.GetIgnorePriority());
        config.SetIgnorePriority(ignorePriority);
    }
    if (val.isBoolMember(Config::JIgnoreDelay)) {
        const auto ignoreDelay = val[Config::JIgnoreDelay].asBool(defaultConfig.GetIgnoreDelay());
        config.SetIgnoreDelay(ignoreDelay);
    }
    if (val.isObjectMember(Config::JQuota)) {
        auto quota = defaultConfig.GetQuota();
        quota = QueryQuota::FromJs(val[Config::JQuota]);
        config.SetQuota(quota);
    }
    if (val.isBoolMember(Config::JDoNotUsePrimaryConnToPrepare)) {
        const auto doNotUsePrimaryConnToPrepare = val[Config::JDoNotUsePrimaryConnToPrepare].asBool(defaultConfig.GetDoNotUsePrimaryConnToPrepare());
        config.SetDoNotUsePrimaryConnToPrepare(doNotUsePrimaryConnToPrepare);
    }
    if (val.isNumericMember(Config::JAutoShutdownWhenIdleForSeconds)) {
        const auto autoShutdownWhenIdleForSeconds = val[Config::JAutoShutdownWhenIdleForSeconds].asUInt64(defaultConfig.GetAutoShutdownWhenIdleForSeconds().count());
        config.SetAutoShutdownWhenIdleForSeconds(std::chrono::seconds(autoShutdownWhenIdleForSeconds));
    }
    if (val.isNumericMember(Config::JStatementCacheSizePerWorker)) {
        auto statementCacheSizePerWorker = val[Config::JStatementCacheSizePerWorker].asUInt(defaultConfig.GetStatementCacheSizePerWorker());
        if (statementCacheSizePerWorker> MAX_STATEMENT_CACHE_SIZE_PER_WORKER)
            statementCacheSizePerWorker = MAX_STATEMENT_CACHE_SIZE_PER_WORKER;
        config.SetStatementCacheSizePerWorker(statementCacheSizePerWorker);
    }
    if (val.isNumericMember(Config::JMonitorPollInterval)) {
        auto pollInterval = val[Config::JMonitorPollInterval].asInt64(defaultConfig.GetMonitorPollInterval().count());
        if (pollInterval < MIN_MONITOR_POLL_INTERVAL)
            pollInterval = MIN_MONITOR_POLL_INTERVAL;

        const auto maxTimeAllowed = std::chrono::duration_cast<std::chrono::milliseconds>(config.GetQuota().MaxTimeAllowed()).count();
        if (pollInterval > maxTimeAllowed)
            pollInterval = maxTimeAllowed;

        config.SetMonitorPollInterval(std::chrono::milliseconds(pollInterval));
    }
    if (val.isNumericMember(Config::JMemoryMapFileSize)) {
        uint32_t memoryMapFileSize = (uint32_t)val[Config::JMemoryMapFileSize].asUInt(defaultConfig.GetMemoryMapFileSize());
        config.SetMemoryMapFileSize(memoryMapFileSize);
    }
    if (val.isMember(Config::JCacheSizeInKB)) {
        if (!val.isNumericMember(Config::JCacheSizeInKB)) {
            log_error("cacheSizeInKB must be a non-negative integer no greater than 2147483647");
        } else {
            const auto size = val[Config::JCacheSizeInKB].asDouble();
            if (!std::isfinite(size) || size < 0 || size > std::numeric_limits<int32_t>::max() || std::floor(size) != size)
                log_error("cacheSizeInKB must be a non-negative integer no greater than 2147483647");
            else
                config.SetCacheSizeInKB(static_cast<uint32_t>(size));
        }
    }
    if (val.isBoolMember(Config::JEnableCursors))
        config.SetEnableCursors(val[Config::JEnableCursors].asBool());
    if (val.isNumericMember(Config::JMaxCursorsPerWorker)) {
        const auto count = val[Config::JMaxCursorsPerWorker].asDouble();
        if (!std::isfinite(count) || count < -1 || std::floor(count) != count)
            log_error("maxCursorsPerWorker must be -1 or a non-negative integer");
        else
            config.SetMaxCursorsPerWorker(static_cast<int32_t>(std::min<double>(count, MAX_STATEMENT_CACHE_SIZE_PER_WORKER)));
    }
    if (val.isNumericMember(Config::JCursorIdleTimeout)) {
        const auto timeout = val[Config::JCursorIdleTimeout].asDouble();
        if (!std::isfinite(timeout) || timeout <= 0 || timeout > std::numeric_limits<uint32_t>::max() || std::floor(timeout) != timeout)
            log_error("cursorIdleTimeout must be a positive integer number of seconds");
        else
            config.SetCursorIdleTimeout(std::chrono::seconds(static_cast<int64_t>(timeout)));
    }
    return config;
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------

QueryAdaptorCache::QueryAdaptorCache(CachedConnection& conn):m_conn(conn){
    auto config = ConcurrentQueryMgr::Config::Get();
    m_maxEntries = config.GetStatementCacheSizePerWorker();
    RefreshCursorConfig();
}

void QueryAdaptorCache::RefreshCursorConfig() {
    auto config = ConcurrentQueryMgr::Config::Get();
    auto count = config.GetMaxCursorsPerWorker();
    m_maxCursors = !config.GetEnableCursors() || !m_conn.m_cache.GetEnableCursors() || m_conn.IsSync() || config.GetCursorIdleTimeout() <= 0s ? 0 :
        std::min(m_maxEntries, count < 0 ? (m_conn.GetPrimaryDb().IsReadonly() ? m_maxEntries : 4u) : static_cast<uint32_t>(count));
    m_cursorIdleTimeout = config.GetCursorIdleTimeout();
    uint32_t parked = 0;
    for (auto const& entry : m_cache)
        parked += entry->IsParked() ? 1 : 0;
    for (auto it = m_cache.rbegin(); parked > m_maxCursors && it != m_cache.rend(); ++it) {
        if ((*it)->IsParked()) {
            (*it)->ResetCursor();
            --parked;
        }
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
ConcurrentQueryMgr::Config ConcurrentQueryMgr::Config::GetFromEnv() {
#if defined(BENTLEY_WIN32)
    char* buffer = 0;
    size_t count;
    // {"globalQuota": {"memory": 123, "time":123}, "workerThreads": 2, "requestQueueSize":233,"ignorePriority": false}
    _dupenv_s(&buffer, &count, "CONCURRENT_QUERY_CONFIG");
    if (buffer != nullptr || count == 0) {
        std::string str(buffer, count);
        free(buffer);
        return Config::From(str);
    }
#else
    char* buffer = std::getenv("CONCURRENT_QUERY_CONFIG");
    if (buffer != nullptr) {
        return Config::From(buffer);
    }
#endif
    return Config::GetDefault();
}

END_BENTLEY_SQLITE_EC_NAMESPACE
