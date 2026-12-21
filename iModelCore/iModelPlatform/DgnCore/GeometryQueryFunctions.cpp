/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include "DgnPlatformInternal.h"
#include "GeometryQueryFunctions.h"
#include "GeometryQueryVTabs.h"
#include <BeSQLite/RTreeMatch.h>
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <list>
#include <unordered_map>

#include <ECDb/ConcurrentQueryManager.h>

BEGIN_BENTLEY_DGN_NAMESPACE

namespace GeometryQuery {

namespace {

using SharedPreparedGeometry = std::shared_ptr<PreparedGeometry>;

void DestroySharedPreparedGeometry(void* ptr)
    {
    delete static_cast<SharedPreparedGeometry*>(ptr);
    }

void SetOperationError(DbFunction::Context& ctx, Utf8StringCR err)
    {
    Utf8CP msg = err.empty() ? "Geometry query operation failed." : err.c_str();
    ctx.SetResultError(msg);
    if (ctx.IsInterrupted() || err.ContainsI("interrupted"))
        ctx.SetResultError_code(BE_SQLITE_INTERRUPT);
    }

bool CheckInterrupted(DbFunction::Context& ctx)
    {
    if (!ctx.IsInterrupted())
        return false;
    ctx.SetResultError("Geometry query interrupted.");
    ctx.SetResultError_code(BE_SQLITE_INTERRUPT);
    return true;
    }

InterruptCheck MakeInterruptCheck(DbFunction::Context& ctx)
    {
    return [&ctx]() { return ctx.IsInterrupted(); };
    }

//=======================================================================================
// 128-bit dual-lane hash + exact byte-compare thread_local LRU caches.
//
// SQLite's sqlite3_get_auxdata only retains state for expressions that are SQL-constant
// across the entire query; outer-join columns (e.g. zone.Geometry) and nested derived
// expressions (e.g. iModel_tessellate(pipe.Geometry, 0.01)) miss auxdata on every inner
// row. These bounded thread-local caches eliminate repeated FlatBuffer decoding, BVH
// construction, and tessellation/footprint/OGC derivation across inner-loop rows with
// zero lock contention, zero heap allocations on hits, and zero hash-collision risk.
//=======================================================================================
class PreparedGeometryLruCache
{
public:
    static constexpr size_t kMaxEntries    = 32;
    static constexpr size_t kMaxItemBytes  = 4 * 1024 * 1024;
    static constexpr size_t kMaxTotalBytes = 32 * 1024 * 1024;

    std::shared_ptr<PreparedGeometry> Lookup(Byte const* bytes, size_t len, Hash128 const& hash)
        {
        auto bucketIt = m_buckets.find(hash.m_h1);
        if (bucketIt == m_buckets.end())
            return nullptr;

        for (auto const& listIt : bucketIt->second)
            {
            if (listIt->m_h2 == hash.m_h2
                && listIt->m_blob.size() == len
                && std::memcmp(listIt->m_blob.data(), bytes, len) == 0)
                {
                m_lru.splice(m_lru.begin(), m_lru, listIt);
                return listIt->m_prepared;
                }
            }
        return nullptr;
        }

    //! Admission filter: a blob is only copied into the cache the second time its hash is seen
    //! within the recent window, so per-row unique values (the common scan case) never pay for a copy.
    bool ShouldAdmit(Hash128 const& hash)
        {
        for (uint64_t const recent : m_recentHashes)
            {
            if (recent == hash.m_h1)
                return true;
            }
        m_recentHashes[m_recentNext] = hash.m_h1;
        m_recentNext = (m_recentNext + 1) % kRecentWindow;
        return false;
        }

    void Insert(Byte const* bytes, size_t len, Hash128 const& hash, std::shared_ptr<PreparedGeometry> const& prepared)
        {
        if (prepared == nullptr || len == 0 || len > kMaxItemBytes)
            return;

        size_t const weight = len + prepared->EstimateBaseBytes();
        if (weight > kMaxTotalBytes)
            return;

        while (!m_lru.empty() && (m_lru.size() >= kMaxEntries || m_totalBytes + weight > kMaxTotalBytes))
            Evict(std::prev(m_lru.end()));

        Node node;
        node.m_h1 = hash.m_h1;
        node.m_h2 = hash.m_h2;
        node.m_blob.assign(bytes, bytes + len);
        node.m_prepared = prepared;
        node.m_weight = weight;
        prepared->m_pendingCacheBytes = 0;
        m_lru.push_front(std::move(node));
        m_buckets[hash.m_h1].push_back(m_lru.begin());
        m_totalBytes += weight;
        }

    void UpdateWeight(PreparedGeometry& prepared)
        {
        size_t const generalBytes = prepared.GetGeneral3dCacheBytes();
        size_t const growth = *prepared.m_pendingCacheBytes;
        if (growth == 0 && generalBytes == prepared.m_chargedGeneral3dBytes)
            return;
        auto it = std::find_if(m_lru.begin(), m_lru.end(), [&](auto const& node) {return node.m_prepared.get() == &prepared;});
        if (it == m_lru.end())
            return;
        size_t const retained = it->m_weight - prepared.m_chargedGeneral3dBytes;
        if (growth > kMaxTotalBytes - retained || generalBytes > kMaxTotalBytes - retained - growth)
            {
            Evict(it);
            return;
            }
        prepared.m_pendingCacheBytes = 0;
        prepared.m_chargedGeneral3dBytes = generalBytes;
        m_totalBytes -= it->m_weight;
        it->m_weight = retained + growth + generalBytes;
        m_totalBytes += it->m_weight;
        while (m_totalBytes > kMaxTotalBytes)
            Evict(std::prev(m_lru.end()));
        }

private:
    struct Node
        {
        uint64_t                          m_h1 = 0;
        uint64_t                          m_h2 = 0;
        bvector<Byte>                     m_blob;
        std::shared_ptr<PreparedGeometry> m_prepared;
        size_t                            m_weight = 0;
        };
    using ListType = std::list<Node>;
    using ListIt   = ListType::iterator;

    void Evict(ListIt victim)
        {
        victim->m_prepared->m_pendingCacheBytes.reset();
        uint64_t const h1 = victim->m_h1;
        size_t const bytes = victim->m_weight;
        auto bucketIt = m_buckets.find(h1);
        if (bucketIt != m_buckets.end())
            {
            auto& vec = bucketIt->second;
            for (size_t i = 0; i < vec.size(); ++i)
                {
                if (vec[i] == victim)
                    {
                    vec[i] = vec.back();
                    vec.pop_back();
                    break;
                    }
                }
            if (vec.empty())
                m_buckets.erase(bucketIt);
            }
        m_totalBytes = (m_totalBytes >= bytes) ? (m_totalBytes - bytes) : 0;
        m_lru.erase(victim);
        }

    static constexpr size_t kRecentWindow = 64;

    ListType                                m_lru;
    std::unordered_map<uint64_t, bvector<ListIt>> m_buckets;
    size_t                                  m_totalBytes = 0;
    uint64_t                                m_recentHashes[kRecentWindow] = {};
    size_t                                  m_recentNext = 0;
};

PreparedGeometryLruCache& GetThreadPreparedGeometryCache()
    {
    static thread_local PreparedGeometryLruCache s_cache;
    return s_cache;
    }

enum class DerivedOp : uint8_t
{
    ToOgc      = 1,
    Footprint  = 2,
    Tessellate = 3,
};

class DerivedGeometryLruCache
{
public:
    static constexpr size_t kMaxEntries    = 32;
    static constexpr size_t kMaxItemBytes  = 4 * 1024 * 1024;
    static constexpr size_t kMaxTotalBytes = 32 * 1024 * 1024;

    static Hash128 ComputeHash(DerivedOp op, uint8_t nArgs, Utf8CP rep, size_t repLen, uint64_t tolBits, Byte const* blob, size_t blobLen)
        {
        Hash128 h;
        uint64_t const tag = (static_cast<uint64_t>(op) << 8) | static_cast<uint64_t>(nArgs);
        h.MixUInt64(tag);
        h.MixUInt64(tolBits);
        if (repLen > 0 && rep != nullptr)
            h.MixBytes(rep, repLen);
        h.MixBytes(blob, blobLen);
        return h;
        }

    bvector<Byte> const* Lookup(
        DerivedOp op,
        uint8_t nArgs,
        Utf8CP rep,
        size_t repLen,
        uint64_t tolBits,
        Byte const* blob,
        size_t blobLen,
        Hash128 const& hash)
        {
        auto bucketIt = m_buckets.find(hash.m_h1);
        if (bucketIt == m_buckets.end())
            return nullptr;

        for (auto const& listIt : bucketIt->second)
            {
            if (listIt->m_h2 == hash.m_h2
                && listIt->m_op == op
                && listIt->m_nArgs == nArgs
                && listIt->m_tolBits == tolBits
                && listIt->m_rep.size() == repLen
                && (repLen == 0 || std::memcmp(listIt->m_rep.c_str(), rep, repLen) == 0)
                && listIt->m_inputBlob.size() == blobLen
                && std::memcmp(listIt->m_inputBlob.data(), blob, blobLen) == 0)
                {
                m_lru.splice(m_lru.begin(), m_lru, listIt);
                return &listIt->m_outputBlob;
                }
            }
        return nullptr;
        }

    void Insert(
        DerivedOp op,
        uint8_t nArgs,
        Utf8CP rep,
        size_t repLen,
        uint64_t tolBits,
        Byte const* blob,
        size_t blobLen,
        Hash128 const& hash,
        bvector<Byte>&& outputBlob)
        {
        if (blobLen == 0 || blobLen > kMaxItemBytes || outputBlob.empty() || outputBlob.size() > kMaxItemBytes)
            return;
        size_t const entryWeight = blobLen + repLen + outputBlob.size();
        if (entryWeight > kMaxTotalBytes)
            return;

        while (!m_lru.empty() && (m_lru.size() >= kMaxEntries || m_totalBytes + entryWeight > kMaxTotalBytes))
            EvictBack();

        Node node;
        node.m_h1 = hash.m_h1;
        node.m_h2 = hash.m_h2;
        node.m_op = op;
        node.m_nArgs = nArgs;
        node.m_tolBits = tolBits;
        if (repLen > 0 && rep != nullptr)
            node.m_rep.assign(rep, repLen);
        node.m_inputBlob.assign(blob, blob + blobLen);
        node.m_outputBlob = std::move(outputBlob);
        node.m_weight = entryWeight;
        m_lru.push_front(std::move(node));
        m_buckets[hash.m_h1].push_back(m_lru.begin());
        m_totalBytes += entryWeight;
        }

private:
    struct Node
        {
        uint64_t      m_h1 = 0;
        uint64_t      m_h2 = 0;
        DerivedOp     m_op = DerivedOp::ToOgc;
        uint8_t       m_nArgs = 0;
        uint64_t      m_tolBits = 0;
        Utf8String    m_rep;
        bvector<Byte> m_inputBlob;
        bvector<Byte> m_outputBlob;
        size_t        m_weight = 0;
        };
    using ListType = std::list<Node>;
    using ListIt   = ListType::iterator;

    void EvictBack()
        {
        ListIt victim = std::prev(m_lru.end());
        uint64_t const h1 = victim->m_h1;
        size_t const weight = victim->m_weight;
        auto bucketIt = m_buckets.find(h1);
        if (bucketIt != m_buckets.end())
            {
            auto& vec = bucketIt->second;
            for (size_t i = 0; i < vec.size(); ++i)
                {
                if (vec[i] == victim)
                    {
                    vec[i] = vec.back();
                    vec.pop_back();
                    break;
                    }
                }
            if (vec.empty())
                m_buckets.erase(bucketIt);
            }
        m_totalBytes = (m_totalBytes >= weight) ? (m_totalBytes - weight) : 0;
        m_lru.erase(victim);
        }

    ListType                                      m_lru;
    std::unordered_map<uint64_t, bvector<ListIt>> m_buckets;
    size_t                                        m_totalBytes = 0;
};

DerivedGeometryLruCache& GetThreadDerivedGeometryCache()
    {
    static thread_local DerivedGeometryLruCache s_cache;
    return s_cache;
    }

//=======================================================================================
// RAII helper for PreparedGeometry argument loading.
//
// 1. SQLite auxdata (retained only for SQL-constant arguments) is checked first, so constant
//    query geometries are decoded once per statement without hashing on every row.
// 2. Blobs up to 4 MB then use the thread-local PreparedGeometryLruCache so outer-join columns
//    and nested derived expressions reuse decoded IGeometry values and range trees. A blob is
//    admitted to the cache only when it recurs, so per-row unique values are never copied.
//=======================================================================================
struct PreparedArgGuard : NonCopyableClass
{
    DbFunction::Context&              m_ctx;
    int                               m_argIndex = -1;
    std::shared_ptr<PreparedGeometry> m_shared;
    bool                              m_offerAuxData = false;

    PreparedArgGuard(DbFunction::Context& ctx, int argIndex) : m_ctx(ctx), m_argIndex(argIndex) {}

    ~PreparedArgGuard()
        {
        if (m_shared && m_shared->m_pendingCacheBytes)
            GetThreadPreparedGeometryCache().UpdateWeight(*m_shared);
        if (m_offerAuxData && m_shared != nullptr)
            m_ctx.SetAuxData(m_argIndex, new SharedPreparedGeometry(m_shared), &DestroySharedPreparedGeometry);
        }

    bool Load(DbValue const& val, Utf8StringR err)
        {
        if (val.IsNull())
            {
            err = "Unexpected NULL geometry argument.";
            return false;
            }
        if (val.GetValueType() != DbValueType::BlobVal)
            {
            err = "Expected a binary geometry value produced by GeomVLib or ST_GeomFrom*.";
            return false;
            }

        if (void* existing = m_ctx.GetAuxData(m_argIndex))
            {
            m_shared = *static_cast<SharedPreparedGeometry*>(existing);
            return true;
            }

        int const rawLen = val.GetValueBytes();
        Byte const* rawBytes = static_cast<Byte const*>(val.GetValueBlob());
        bool const cacheable = rawLen > 0 && rawBytes != nullptr && static_cast<size_t>(rawLen) <= PreparedGeometryLruCache::kMaxItemBytes;
        Hash128 hash;
        if (cacheable)
            {
            hash.MixBytes(rawBytes, static_cast<size_t>(rawLen));
            if (auto cached = GetThreadPreparedGeometryCache().Lookup(rawBytes, static_cast<size_t>(rawLen), hash))
                {
                m_shared = std::move(cached);
                m_offerAuxData = true;
                return true;
                }
            }

        auto created = PreparedGeometry::CreateFromBlob(rawBytes, rawLen, err);
        if (created == nullptr)
            return false;
        m_shared = std::shared_ptr<PreparedGeometry>(std::move(created));
        m_offerAuxData = true;

        if (cacheable)
            {
            auto& cache = GetThreadPreparedGeometryCache();
            if (cache.ShouldAdmit(hash))
                cache.Insert(rawBytes, static_cast<size_t>(rawLen), hash, m_shared);
            }
        return true;
        }

    PreparedGeometry const* Get() const {return m_shared.get();}
};

bool TryGetFiniteDouble(DbValue const& val, double& outValue, Utf8CP argName, Utf8StringR err)
    {
    DbValueType const type = val.GetValueType();
    if (type != DbValueType::FloatVal && type != DbValueType::IntegerVal)
        {
        err.Sprintf("Argument '%s' must be a finite numeric value.", argName);
        return false;
        }
    double const v = val.GetValueDouble();
    if (!std::isfinite(v))
        {
        err.Sprintf("Argument '%s' must be finite.", argName);
        return false;
        }
    outValue = v;
    return true;
    }

bool TryGetSridArg(DbValue const& val, int32_t& outSrid, Utf8StringR err)
    {
    if (val.GetValueType() != DbValueType::IntegerVal)
        {
        err = "SRID argument must be an integer.";
        return false;
        }
    int64_t const raw = val.GetValueInt64();
    if (raw < 0 || raw > INT32_MAX)
        {
        err = "SRID must be a non-negative 32-bit integer.";
        return false;
        }
    outSrid = static_cast<int32_t>(raw);
    return true;
    }

void SetSerializedGeometryResult(DbFunction::Context& ctx, GeometryQueryValue const& value)
    {
    bvector<Byte> bytes;
    Utf8String err;
    if (!value.Serialize(bytes, err))
        {
        SetOperationError(ctx, err);
        return;
        }
    ctx.SetResultBlob(bytes.data(), static_cast<int>(bytes.size()), DbFunction::Context::CopyData::Yes);
    }

//=======================================================================================
// OGC Constructors & Interchange
//=======================================================================================
struct Func_ST_GeomFromText final : ScalarFunction
{
    Func_ST_GeomFromText(int nArgs) : ScalarFunction("ST_GeomFromText", nArgs, DbValueType::BlobVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || (nArgs == 2 && args[1].IsNull()))
            {
            ctx.SetResultNull();
            return;
            }
        if (args[0].GetValueType() != DbValueType::TextVal)
            {
            ctx.SetResultError("ST_GeomFromText expects WKT text as its first argument.");
            return;
            }

        Utf8String err;
        int32_t srid = 0;
        if (nArgs == 2 && !TryGetSridArg(args[1], srid, err))
            {
            ctx.SetResultError(err.c_str());
            return;
            }

        GeometryQueryValue geomVal;
        if (!ParseWkt(args[0].GetValueText(), srid, geomVal, err))
            {
            ctx.SetResultError(err.c_str());
            return;
            }
        SetSerializedGeometryResult(ctx, geomVal);
        }
};

struct Func_ST_GeomFromWKB final : ScalarFunction
{
    Func_ST_GeomFromWKB(int nArgs) : ScalarFunction("ST_GeomFromWKB", nArgs, DbValueType::BlobVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || (nArgs == 2 && args[1].IsNull()))
            {
            ctx.SetResultNull();
            return;
            }
        if (args[0].GetValueType() != DbValueType::BlobVal)
            {
            ctx.SetResultError("ST_GeomFromWKB expects a WKB blob as its first argument.");
            return;
            }

        Utf8String err;
        int32_t srid = 0;
        if (nArgs == 2 && !TryGetSridArg(args[1], srid, err))
            {
            ctx.SetResultError(err.c_str());
            return;
            }

        GeometryQueryValue geomVal;
        Byte const* bytes = static_cast<Byte const*>(args[0].GetValueBlob());
        int const len = args[0].GetValueBytes();
        if (len <= 0 || bytes == nullptr || !ParseWkb(bytes, static_cast<size_t>(len), srid, geomVal, err))
            {
            ctx.SetResultError(err.empty() ? "ST_GeomFromWKB: invalid WKB blob." : err.c_str());
            return;
            }
        SetSerializedGeometryResult(ctx, geomVal);
        }
};

struct Func_ST_AsText final : ScalarFunction
{
    Func_ST_AsText() : ScalarFunction("ST_AsText", 1, DbValueType::TextVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard g(ctx, 0);
        if (!g.Load(args[0], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        Utf8String wkt;
        if (!WriteWkt(g.Get()->m_value, wkt, err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultText(wkt.c_str(), static_cast<int>(wkt.size()), Context::CopyData::Yes);
        }
};

struct Func_ST_AsBinary final : ScalarFunction
{
    Func_ST_AsBinary() : ScalarFunction("ST_AsBinary", 1, DbValueType::BlobVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard g(ctx, 0);
        if (!g.Load(args[0], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        bvector<Byte> wkb;
        if (!WriteWkb(g.Get()->m_value, wkb, err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultBlob(wkb.data(), static_cast<int>(wkb.size()), Context::CopyData::Yes);
        }
};

struct Func_ST_GeomFromGeoJSON final : ScalarFunction
{
    Func_ST_GeomFromGeoJSON(int nArgs) : ScalarFunction("ST_GeomFromGeoJSON", nArgs, DbValueType::BlobVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || (nArgs == 2 && args[1].IsNull()))
            {
            ctx.SetResultNull();
            return;
            }
        if (args[0].GetValueType() != DbValueType::TextVal)
            {
            ctx.SetResultError("ST_GeomFromGeoJSON expects GeoJSON text as its first argument.");
            return;
            }

        Utf8String err;
        int32_t srid = 4326; // RFC 7946 default WGS84 SRID
        if (nArgs == 2 && !TryGetSridArg(args[1], srid, err))
            {
            ctx.SetResultError(err.c_str());
            return;
            }

        GeometryQueryValue geomVal;
        if (!ParseGeoJson(args[0].GetValueText(), srid, geomVal, err))
            {
            ctx.SetResultError(err.c_str());
            return;
            }
        SetSerializedGeometryResult(ctx, geomVal);
        }
};

struct Func_ST_AsGeoJSON final : ScalarFunction
{
    Func_ST_AsGeoJSON() : ScalarFunction("ST_AsGeoJSON", 1, DbValueType::TextVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard g(ctx, 0);
        if (!g.Load(args[0], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        Utf8String json;
        if (!WriteGeoJson(g.Get()->m_value, json, err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultText(json.c_str(), static_cast<int>(json.size()), Context::CopyData::Yes);
        }
};

//=======================================================================================
// OGC Inspection (fast header-only O(1) checks)
//=======================================================================================
struct Func_ST_GeometryType final : ScalarFunction
{
    Func_ST_GeometryType() : ScalarFunction("ST_GeometryType", 1, DbValueType::TextVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        if (args[0].GetValueType() != DbValueType::BlobVal)
            {
            ctx.SetResultError("ST_GeometryType expects a geometry value.");
            return;
            }
        GeometryQueryValue::HeaderInfo header;
        Utf8String err;
        if (!GeometryQueryValue::TryExtractHeader(args[0].GetValueBlob(), args[0].GetValueBytes(), header, err))
            {
            SetOperationError(ctx, err);
            return;
            }
        if (!header.m_isOgcCompatible || header.m_ogcRootType == OgcType::None)
            {
            ctx.SetResultError("ST_GeometryType: input is a native iModel geometry value, not an OGC Simple Feature; convert explicitly with iModel_to_ogc.");
            return;
            }
        Utf8CP typeName = OgcTypeToPostGisName(header.m_ogcRootType);
        ctx.SetResultText(typeName, static_cast<int>(strlen(typeName)), Context::CopyData::No);
        }
};

struct Func_ST_CoordDim final : ScalarFunction
{
    Func_ST_CoordDim() : ScalarFunction("ST_CoordDim", 1, DbValueType::IntegerVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        if (args[0].GetValueType() != DbValueType::BlobVal)
            {
            ctx.SetResultError("ST_CoordDim expects a geometry value.");
            return;
            }
        GeometryQueryValue::HeaderInfo header;
        Utf8String err;
        if (!GeometryQueryValue::TryExtractHeader(args[0].GetValueBlob(), args[0].GetValueBytes(), header, err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultInt(static_cast<int>(header.m_coordDim));
        }
};

struct Func_ST_SRID final : ScalarFunction
{
    Func_ST_SRID() : ScalarFunction("ST_SRID", 1, DbValueType::IntegerVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        if (args[0].GetValueType() != DbValueType::BlobVal)
            {
            ctx.SetResultError("ST_SRID expects a geometry value.");
            return;
            }
        GeometryQueryValue::HeaderInfo header;
        Utf8String err;
        if (!GeometryQueryValue::TryExtractHeader(args[0].GetValueBlob(), args[0].GetValueBytes(), header, err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultInt(header.m_frame.m_srid);
        }
};

struct Func_ST_IsEmpty final : ScalarFunction
{
    Func_ST_IsEmpty() : ScalarFunction("ST_IsEmpty", 1, DbValueType::IntegerVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        if (args[0].GetValueType() != DbValueType::BlobVal)
            {
            ctx.SetResultError("ST_IsEmpty expects a geometry value.");
            return;
            }
        GeometryQueryValue::HeaderInfo header;
        Utf8String err;
        if (!GeometryQueryValue::TryExtractHeader(args[0].GetValueBlob(), args[0].GetValueBytes(), header, err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultInt(header.m_isEmpty ? 1 : 0);
        }
};

//=======================================================================================
// 2D OGC Predicates & Metrics (strict XY semantics)
//=======================================================================================
struct Func_ST_Intersects final : ScalarFunction
{
    Func_ST_Intersects() : ScalarFunction("ST_Intersects", 2, DbValueType::IntegerVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard a(ctx, 0), b(ctx, 1);
        if (!a.Load(args[0], err) || !b.Load(args[1], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        bool result = false;
        if (!OgcIntersects2d(*a.Get(), *b.Get(), result, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultInt(result ? 1 : 0);
        }
};

struct Func_ST_Contains final : ScalarFunction
{
    Func_ST_Contains() : ScalarFunction("ST_Contains", 2, DbValueType::IntegerVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard a(ctx, 0), b(ctx, 1);
        if (!a.Load(args[0], err) || !b.Load(args[1], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        bool result = false;
        if (!OgcContains2d(*a.Get(), *b.Get(), result, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultInt(result ? 1 : 0);
        }
};

struct Func_ST_Within final : ScalarFunction
{
    Func_ST_Within() : ScalarFunction("ST_Within", 2, DbValueType::IntegerVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard a(ctx, 0), b(ctx, 1);
        if (!a.Load(args[0], err) || !b.Load(args[1], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        bool result = false;
        if (!OgcWithin2d(*a.Get(), *b.Get(), result, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultInt(result ? 1 : 0);
        }
};

struct Func_ST_DWithin final : ScalarFunction
{
    Func_ST_DWithin() : ScalarFunction("ST_DWithin", 3, DbValueType::IntegerVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull() || args[2].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        double maxDist = 0.0;
        if (!TryGetFiniteDouble(args[2], maxDist, "distance", err))
            {
            ctx.SetResultError(err.c_str());
            return;
            }
        PreparedArgGuard a(ctx, 0), b(ctx, 1);
        if (!a.Load(args[0], err) || !b.Load(args[1], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        bool result = false;
        if (!OgcDWithin2d(*a.Get(), *b.Get(), maxDist, result, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultInt(result ? 1 : 0);
        }
};

struct Func_ST_Distance final : ScalarFunction
{
    Func_ST_Distance() : ScalarFunction("ST_Distance", 2, DbValueType::FloatVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard a(ctx, 0), b(ctx, 1);
        if (!a.Load(args[0], err) || !b.Load(args[1], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        std::optional<double> dist;
        if (!OgcDistance2d(*a.Get(), *b.Get(), dist, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        if (!dist.has_value())
            ctx.SetResultNull();
        else
            ctx.SetResultDouble(*dist);
        }
};

struct Func_ST_Length final : ScalarFunction
{
    Func_ST_Length() : ScalarFunction("ST_Length", 1, DbValueType::FloatVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard g(ctx, 0);
        if (!g.Load(args[0], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        double len = 0.0;
        if (!OgcLength2d(*g.Get(), len, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultDouble(len);
        }
};

struct Func_ST_Area final : ScalarFunction
{
    Func_ST_Area() : ScalarFunction("ST_Area", 1, DbValueType::FloatVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard g(ctx, 0);
        if (!g.Load(args[0], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        double area = 0.0;
        if (!OgcArea2d(*g.Get(), area, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultDouble(area);
        }
};

struct Func_ST_Centroid final : ScalarFunction
{
    Func_ST_Centroid() : ScalarFunction("ST_Centroid", 1, DbValueType::BlobVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard g(ctx, 0);
        if (!g.Load(args[0], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        GeometryQueryValue outVal;
        if (!OgcCentroid2d(*g.Get(), outVal, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        SetSerializedGeometryResult(ctx, outVal);
        }
};

struct Func_ST_ConvexHull final : ScalarFunction
{
    Func_ST_ConvexHull() : ScalarFunction("ST_ConvexHull", 1, DbValueType::BlobVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard g(ctx, 0);
        if (!g.Load(args[0], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        GeometryQueryValue outVal;
        if (!OgcConvexHull2d(*g.Get(), outVal, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        SetSerializedGeometryResult(ctx, outVal);
        }
};

struct Func_ST_LineLocatePoint final : ScalarFunction
{
    Func_ST_LineLocatePoint() : ScalarFunction("ST_LineLocatePoint", 2, DbValueType::FloatVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard line(ctx, 0), pt(ctx, 1);
        if (!line.Load(args[0], err) || !pt.Load(args[1], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        std::optional<double> frac;
        if (!OgcLineLocatePoint2d(*line.Get(), *pt.Get(), frac, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        if (!frac.has_value())
            ctx.SetResultNull();
        else
            ctx.SetResultDouble(*frac);
        }
};

struct Func_ST_LineInterpolatePoint final : ScalarFunction
{
    Func_ST_LineInterpolatePoint() : ScalarFunction("ST_LineInterpolatePoint", 2, DbValueType::BlobVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        double fraction = 0.0;
        if (!TryGetFiniteDouble(args[1], fraction, "fraction", err))
            {
            ctx.SetResultError(err.c_str());
            return;
            }
        PreparedArgGuard line(ctx, 0);
        if (!line.Load(args[0], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        GeometryQueryValue outVal;
        if (!OgcLineInterpolatePoint(*line.Get(), fraction, outVal, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        SetSerializedGeometryResult(ctx, outVal);
        }
};

struct Func_ST_Intersection final : ScalarFunction
{
    Func_ST_Intersection() : ScalarFunction("ST_Intersection", 2, DbValueType::BlobVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard a(ctx, 0), b(ctx, 1);
        if (!a.Load(args[0], err) || !b.Load(args[1], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        GeometryQueryValue outVal;
        if (!OgcIntersection2d(*a.Get(), *b.Get(), outVal, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        SetSerializedGeometryResult(ctx, outVal);
        }
};

struct Func_ST_Difference final : ScalarFunction
{
    Func_ST_Difference() : ScalarFunction("ST_Difference", 2, DbValueType::BlobVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard a(ctx, 0), b(ctx, 1);
        if (!a.Load(args[0], err) || !b.Load(args[1], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        GeometryQueryValue outVal;
        if (!OgcDifference2d(*a.Get(), *b.Get(), outVal, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        SetSerializedGeometryResult(ctx, outVal);
        }
};

struct Func_ST_Union final : ScalarFunction
{
    Func_ST_Union() : ScalarFunction("ST_Union", 2, DbValueType::BlobVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard a(ctx, 0), b(ctx, 1);
        if (!a.Load(args[0], err) || !b.Load(args[1], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        GeometryQueryValue outVal;
        if (!OgcUnion2d(*a.Get(), *b.Get(), outVal, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        SetSerializedGeometryResult(ctx, outVal);
        }
};

struct Func_ST_Buffer final : ScalarFunction
{
    Func_ST_Buffer(int nArgs) : ScalarFunction("ST_Buffer", nArgs, DbValueType::BlobVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull() || (nArgs == 3 && args[2].IsNull()))
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        double distance = 0.0;
        if (!TryGetFiniteDouble(args[1], distance, "distance", err))
            {
            ctx.SetResultError(err.c_str());
            return;
            }
        double chordTol = 0.0;
        if (nArgs == 3)
            {
            if (!TryGetFiniteDouble(args[2], chordTol, "chordTolerance", err))
                {
                ctx.SetResultError(err.c_str());
                return;
                }
            if (chordTol <= 0.0)
                {
                ctx.SetResultError("ST_Buffer chordTolerance must be finite and positive.");
                return;
                }
            }
        PreparedArgGuard g(ctx, 0);
        if (!g.Load(args[0], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        GeometryQueryValue outVal;
        if (!OgcBuffer2d(*g.Get(), distance, chordTol, outVal, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        SetSerializedGeometryResult(ctx, outVal);
        }
};

struct Func_ST_Transform final : ScalarFunction
{
    BeSQLite::DbR m_db;

    explicit Func_ST_Transform(BeSQLite::DbR db)
        : ScalarFunction("ST_Transform", 2, DbValueType::BlobVal), m_db(db) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull())
            {
            ctx.SetResultNull();
            return;
            }

        Utf8String err;
        std::optional<int32_t> targetSrid;
        bool targetSpatial3d = false;
        DbValueType const targetType = args[1].GetValueType();
        if (targetType == DbValueType::IntegerVal)
            {
            int64_t const v = args[1].GetValueInt64();
            if (v <= 0 || v > INT32_MAX)
                {
                ctx.SetResultError("ST_Transform target SRID must be a positive 32-bit integer EPSG code.");
                return;
                }
            targetSrid = static_cast<int32_t>(v);
            }
        else if (targetType == DbValueType::TextVal)
            {
            Utf8String s(args[1].GetValueText());
            s.Trim();
            s.ToLower();
            if (s == "spatial3d")
                targetSpatial3d = true;
            else
                {
                ctx.SetResultError("ST_Transform text target must be 'spatial3d' (or pass a positive integer EPSG SRID).");
                return;
                }
            }
        else
            {
            ctx.SetResultError("ST_Transform target must be a positive integer EPSG SRID or 'spatial3d'.");
            return;
            }

        PreparedArgGuard g(ctx, 0);
        if (!g.Load(args[0], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        GeometryQueryValue outVal;
        if (!OgcTransform(*g.Get(), m_db, targetSrid, targetSpatial3d, outVal, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        SetSerializedGeometryResult(ctx, outVal);
        }
};

struct GeometryQueryDbFunctionsAppData final : BeSQLite::Db::AppData
{
    std::unique_ptr<Func_ST_Transform> m_transformFunc;

    static Key const& GetKey()
        {
        static Key s_key;
        return s_key;
        }

    explicit GeometryQueryDbFunctionsAppData(BeSQLite::DbR db)
        : m_transformFunc(std::make_unique<Func_ST_Transform>(db)) {}
};

//=======================================================================================
// 3D OGC Predicates & Metrics (true XYZ semantics)
//=======================================================================================
struct Func_ST_3DIntersects final : ScalarFunction
{
    Func_ST_3DIntersects() : ScalarFunction("ST_3DIntersects", 2, DbValueType::IntegerVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard a(ctx, 0), b(ctx, 1);
        if (!a.Load(args[0], err) || !b.Load(args[1], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        bool result = false;
        if (!Ogc3DIntersects(*a.Get(), *b.Get(), result, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultInt(result ? 1 : 0);
        }
};

struct Func_ST_3DDWithin final : ScalarFunction
{
    Func_ST_3DDWithin() : ScalarFunction("ST_3DDWithin", 3, DbValueType::IntegerVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull() || args[2].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        double maxDist = 0.0;
        if (!TryGetFiniteDouble(args[2], maxDist, "distance", err))
            {
            ctx.SetResultError(err.c_str());
            return;
            }
        PreparedArgGuard a(ctx, 0), b(ctx, 1);
        if (!a.Load(args[0], err) || !b.Load(args[1], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        bool result = false;
        if (!Ogc3DDWithin(*a.Get(), *b.Get(), maxDist, result, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultInt(result ? 1 : 0);
        }
};

struct Func_ST_3DDistance final : ScalarFunction
{
    Func_ST_3DDistance() : ScalarFunction("ST_3DDistance", 2, DbValueType::FloatVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard a(ctx, 0), b(ctx, 1);
        if (!a.Load(args[0], err) || !b.Load(args[1], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        std::optional<double> dist;
        if (!Ogc3DDistance(*a.Get(), *b.Get(), dist, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        if (!dist.has_value())
            ctx.SetResultNull();
        else
            ctx.SetResultDouble(*dist);
        }
};

struct Func_ST_3DLength final : ScalarFunction
{
    Func_ST_3DLength() : ScalarFunction("ST_3DLength", 1, DbValueType::FloatVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard g(ctx, 0);
        if (!g.Load(args[0], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        double len = 0.0;
        if (!Ogc3DLength(*g.Get(), len, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultDouble(len);
        }
};

//=======================================================================================
// Explicit iModel Frame, Conversion & Derivation Functions
//=======================================================================================
struct Func_iModel_in_frame final : ScalarFunction
{
    Func_iModel_in_frame() : ScalarFunction("iModel_in_frame", 2, DbValueType::BlobVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        if (args[1].GetValueType() != DbValueType::TextVal)
            {
            ctx.SetResultError("iModel_in_frame expects a frameId text string as its second argument.");
            return;
            }
        Utf8String err;
        PreparedArgGuard g(ctx, 0);
        if (!g.Load(args[0], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        GeometryQueryValue outVal;
        if (!AssociateFrame(g.Get()->m_value, Utf8String(args[1].GetValueText()), outVal, err))
            {
            SetOperationError(ctx, err);
            return;
            }
        SetSerializedGeometryResult(ctx, outVal);
        }
};

struct Func_iModel_to_ogc final : ScalarFunction
{
    Func_iModel_to_ogc(int nArgs) : ScalarFunction("iModel_to_ogc", nArgs, DbValueType::BlobVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull() || (nArgs == 3 && args[2].IsNull()))
            {
            ctx.SetResultNull();
            return;
            }
        if (args[1].GetValueType() != DbValueType::TextVal)
            {
            ctx.SetResultError("iModel_to_ogc expects a representation string ('exact', 'linearize', or 'footprint').");
            return;
            }
        Utf8String err;
        double chordTolerance = 0.0;
        if (nArgs == 3 && !TryGetFiniteDouble(args[2], chordTolerance, "chordTolerance", err))
            {
            ctx.SetResultError(err.c_str());
            return;
            }

        Utf8CP const repPtr = args[1].GetValueText();
        size_t const repLen = repPtr != nullptr ? std::strlen(repPtr) : 0;
        uint64_t const tolBits = CanonicalDoubleBits(chordTolerance);
        int const inLen = (args[0].GetValueType() == DbValueType::BlobVal) ? args[0].GetValueBytes() : 0;
        Byte const* inBytes = (inLen > 0) ? static_cast<Byte const*>(args[0].GetValueBlob()) : nullptr;
        bool const canCache = inBytes != nullptr && static_cast<size_t>(inLen) <= DerivedGeometryLruCache::kMaxItemBytes;
        Hash128 cacheHash;
        if (canCache)
            {
            cacheHash = DerivedGeometryLruCache::ComputeHash(
                DerivedOp::ToOgc, static_cast<uint8_t>(nArgs), repPtr, repLen, tolBits, inBytes, static_cast<size_t>(inLen));
            if (bvector<Byte> const* cached = GetThreadDerivedGeometryCache().Lookup(
                DerivedOp::ToOgc, static_cast<uint8_t>(nArgs), repPtr, repLen, tolBits, inBytes, static_cast<size_t>(inLen), cacheHash))
                {
                ctx.SetResultBlob(cached->data(), static_cast<int>(cached->size()), Context::CopyData::Yes);
                return;
                }
            }

        PreparedArgGuard g(ctx, 0);
        if (!g.Load(args[0], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        GeometryQueryValue outVal;
        if (!ConvertToOgc(*g.Get(), Utf8String(repPtr != nullptr ? repPtr : ""), chordTolerance, outVal, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        bvector<Byte> outBytes;
        if (!outVal.Serialize(outBytes, err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultBlob(outBytes.data(), static_cast<int>(outBytes.size()), Context::CopyData::Yes);
        if (canCache)
            {
            GetThreadDerivedGeometryCache().Insert(
                DerivedOp::ToOgc, static_cast<uint8_t>(nArgs), repPtr, repLen, tolBits, inBytes, static_cast<size_t>(inLen), cacheHash, std::move(outBytes));
            }
        }
};

struct Func_iModel_footprint final : ScalarFunction
{
    Func_iModel_footprint(int nArgs) : ScalarFunction("iModel_footprint", nArgs, DbValueType::BlobVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || (nArgs == 2 && args[1].IsNull()))
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        double chordTolerance = 0.0;
        if (nArgs == 2 && !TryGetFiniteDouble(args[1], chordTolerance, "chordTolerance", err))
            {
            ctx.SetResultError(err.c_str());
            return;
            }

        uint64_t const tolBits = CanonicalDoubleBits(chordTolerance);
        int const inLen = (args[0].GetValueType() == DbValueType::BlobVal) ? args[0].GetValueBytes() : 0;
        Byte const* inBytes = (inLen > 0) ? static_cast<Byte const*>(args[0].GetValueBlob()) : nullptr;
        bool const canCache = inBytes != nullptr && static_cast<size_t>(inLen) <= DerivedGeometryLruCache::kMaxItemBytes;
        Hash128 cacheHash;
        if (canCache)
            {
            cacheHash = DerivedGeometryLruCache::ComputeHash(
                DerivedOp::Footprint, static_cast<uint8_t>(nArgs), nullptr, 0, tolBits, inBytes, static_cast<size_t>(inLen));
            if (bvector<Byte> const* cached = GetThreadDerivedGeometryCache().Lookup(
                DerivedOp::Footprint, static_cast<uint8_t>(nArgs), nullptr, 0, tolBits, inBytes, static_cast<size_t>(inLen), cacheHash))
                {
                ctx.SetResultBlob(cached->data(), static_cast<int>(cached->size()), Context::CopyData::Yes);
                return;
                }
            }

        PreparedArgGuard g(ctx, 0);
        if (!g.Load(args[0], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        GeometryQueryValue outVal;
        if (!ComputeFootprint(*g.Get(), chordTolerance, outVal, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        bvector<Byte> outBytes;
        if (!outVal.Serialize(outBytes, err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultBlob(outBytes.data(), static_cast<int>(outBytes.size()), Context::CopyData::Yes);
        if (canCache)
            {
            GetThreadDerivedGeometryCache().Insert(
                DerivedOp::Footprint, static_cast<uint8_t>(nArgs), nullptr, 0, tolBits, inBytes, static_cast<size_t>(inLen), cacheHash, std::move(outBytes));
            }
        }
};

struct Func_iModel_tessellate final : ScalarFunction
{
    Func_iModel_tessellate() : ScalarFunction("iModel_tessellate", 2, DbValueType::BlobVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        double chordTolerance = 0.0;
        if (!TryGetFiniteDouble(args[1], chordTolerance, "chordTolerance", err))
            {
            ctx.SetResultError(err.c_str());
            return;
            }

        uint64_t const tolBits = CanonicalDoubleBits(chordTolerance);
        int const inLen = (args[0].GetValueType() == DbValueType::BlobVal) ? args[0].GetValueBytes() : 0;
        Byte const* inBytes = (inLen > 0) ? static_cast<Byte const*>(args[0].GetValueBlob()) : nullptr;
        bool const canCache = inBytes != nullptr && static_cast<size_t>(inLen) <= DerivedGeometryLruCache::kMaxItemBytes;
        Hash128 cacheHash;
        if (canCache)
            {
            cacheHash = DerivedGeometryLruCache::ComputeHash(
                DerivedOp::Tessellate, 2, nullptr, 0, tolBits, inBytes, static_cast<size_t>(inLen));
            if (bvector<Byte> const* cached = GetThreadDerivedGeometryCache().Lookup(
                DerivedOp::Tessellate, 2, nullptr, 0, tolBits, inBytes, static_cast<size_t>(inLen), cacheHash))
                {
                ctx.SetResultBlob(cached->data(), static_cast<int>(cached->size()), Context::CopyData::Yes);
                return;
                }
            }

        PreparedArgGuard g(ctx, 0);
        if (!g.Load(args[0], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        GeometryQueryValue outVal;
        if (!TessellateGeometry(*g.Get(), chordTolerance, outVal, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        bvector<Byte> outBytes;
        if (!outVal.Serialize(outBytes, err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultBlob(outBytes.data(), static_cast<int>(outBytes.size()), Context::CopyData::Yes);
        if (canCache)
            {
            GetThreadDerivedGeometryCache().Insert(
                DerivedOp::Tessellate, 2, nullptr, 0, tolBits, inBytes, static_cast<size_t>(inLen), cacheHash, std::move(outBytes));
            }
        }
};

//=======================================================================================
// Strict Native Engineering Solid Extensions
//=======================================================================================
struct Func_iModel_is_solid final : ScalarFunction
{
    explicit Func_iModel_is_solid(int nArgs) : ScalarFunction("iModel_is_solid", nArgs, DbValueType::IntegerVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || (nArgs == 2 && args[1].IsNull()))
            {
            ctx.SetResultNull();
            return;
            }

        Utf8String modeStr("any");
        if (nArgs == 2)
            {
            if (args[1].GetValueType() != DbValueType::TextVal)
                {
                ctx.SetResultError("iModel_is_solid expects a mode string ('any', 'exact', or 'volume') as its second argument.");
                return;
                }
            modeStr.AssignOrClear(args[1].GetValueText());
            }

        Utf8String err;
        PreparedArgGuard g(ctx, 0);
        if (!g.Load(args[0], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        bool isSolid = false;
        if (!NativeIsSolidMode(*g.Get(), modeStr, isSolid, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultInt(isSolid ? 1 : 0);
        }
};

struct Func_iModel_volume final : ScalarFunction
{
    Func_iModel_volume() : ScalarFunction("iModel_volume", 1, DbValueType::FloatVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard g(ctx, 0);
        if (!g.Load(args[0], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        double volume = 0.0;
        if (!NativeVolume(*g.Get(), volume, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultDouble(volume);
        }
};

struct Func_iModel_surface_area final : ScalarFunction
{
    Func_iModel_surface_area() : ScalarFunction("iModel_surface_area", 1, DbValueType::FloatVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard g(ctx, 0);
        if (!g.Load(args[0], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        double area = 0.0;
        if (!NativeSurfaceArea(*g.Get(), area, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultDouble(area);
        }
};

struct Func_iModel_solid_intersects final : ScalarFunction
{
    Func_iModel_solid_intersects() : ScalarFunction("iModel_solid_intersects", 2, DbValueType::IntegerVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard a(ctx, 0), b(ctx, 1);
        if (!a.Load(args[0], err) || !b.Load(args[1], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        bool intersects = false;
        if (!NativeSolidIntersects(*a.Get(), *b.Get(), intersects, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultInt(intersects ? 1 : 0);
        }
};

struct Func_iModel_solid_distance final : ScalarFunction
{
    Func_iModel_solid_distance() : ScalarFunction("iModel_solid_distance", 2, DbValueType::FloatVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard a(ctx, 0), b(ctx, 1);
        if (!a.Load(args[0], err) || !b.Load(args[1], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        std::optional<double> dist;
        if (!NativeSolidDistance(*a.Get(), *b.Get(), -1.0, dist, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        if (!dist.has_value())
            ctx.SetResultNull();
        else
            ctx.SetResultDouble(*dist);
        }
};

struct Func_iModel_solid_dwithin final : ScalarFunction
{
    Func_iModel_solid_dwithin() : ScalarFunction("iModel_solid_dwithin", 3, DbValueType::IntegerVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull() || args[2].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        double maxDist = 0.0;
        if (!TryGetFiniteDouble(args[2], maxDist, "clearance", err))
            {
            ctx.SetResultError(err.c_str());
            return;
            }
        PreparedArgGuard a(ctx, 0), b(ctx, 1);
        if (!a.Load(args[0], err) || !b.Load(args[1], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        bool result = false;
        if (!NativeSolidDWithin(*a.Get(), *b.Get(), maxDist, result, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultInt(result ? 1 : 0);
        }
};

struct ConvexPairFunction final : ScalarFunction
{
    ConvexOperation const m_operation;

    ConvexPairFunction(Utf8CP name, ConvexOperation operation)
        : ScalarFunction(name, 2, operation == ConvexOperation::ClosestPoints ? DbValueType::BlobVal :
            operation == ConvexOperation::PenetrationDepth ? DbValueType::FloatVal : DbValueType::IntegerVal),
          m_operation(operation) {}

    void _ComputeScalar(Context& ctx, int, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        PreparedArgGuard a(ctx, 0), b(ctx, 1);
        Utf8String err;
        double result = 0.0;
        GeometryQueryValue witnesses;
        if (!a.Load(args[0], err) || !b.Load(args[1], err) ||
            !EvaluateConvexPair(*a.Get(), *b.Get(), m_operation, result, witnesses, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        if (m_operation == ConvexOperation::ClosestPoints)
            SetSerializedGeometryResult(ctx, witnesses);
        else if (m_operation == ConvexOperation::PenetrationDepth)
            ctx.SetResultDouble(result);
        else
            ctx.SetResultInt(result != 0.0 ? 1 : 0);
        }
};

struct Func_iModel_3d_intersects final : ScalarFunction
{
    Func_iModel_3d_intersects() : ScalarFunction("iModel_3d_intersects", 3, DbValueType::IntegerVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull() || args[2].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        double chordTol = 0.0;
        if (!TryGetFiniteDouble(args[2], chordTol, "chordTolerance", err))
            {
            ctx.SetResultError(err.c_str());
            return;
            }
        PreparedArgGuard a(ctx, 0), b(ctx, 1);
        if (!a.Load(args[0], err) || !b.Load(args[1], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        bool intersects = false;
        if (!NativeGeneral3dIntersects(*a.Get(), *b.Get(), chordTol, intersects, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultInt(intersects ? 1 : 0);
        }
};

struct Func_iModel_3d_distance final : ScalarFunction
{
    Func_iModel_3d_distance() : ScalarFunction("iModel_3d_distance", 3, DbValueType::FloatVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull() || args[2].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        double chordTol = 0.0;
        if (!TryGetFiniteDouble(args[2], chordTol, "chordTolerance", err))
            {
            ctx.SetResultError(err.c_str());
            return;
            }
        PreparedArgGuard a(ctx, 0), b(ctx, 1);
        if (!a.Load(args[0], err) || !b.Load(args[1], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        std::optional<double> dist;
        if (!NativeGeneral3dDistance(*a.Get(), *b.Get(), chordTol, -1.0, dist, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        if (!dist.has_value())
            ctx.SetResultNull();
        else
            ctx.SetResultDouble(*dist);
        }
};

struct Func_iModel_3d_dwithin final : ScalarFunction
{
    Func_iModel_3d_dwithin() : ScalarFunction("iModel_3d_dwithin", 4, DbValueType::IntegerVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull() || args[1].IsNull() || args[2].IsNull() || args[3].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        double maxDist = 0.0;
        if (!TryGetFiniteDouble(args[2], maxDist, "clearance", err))
            {
            ctx.SetResultError(err.c_str());
            return;
            }
        double chordTol = 0.0;
        if (!TryGetFiniteDouble(args[3], chordTol, "chordTolerance", err))
            {
            ctx.SetResultError(err.c_str());
            return;
            }
        PreparedArgGuard a(ctx, 0), b(ctx, 1);
        if (!a.Load(args[0], err) || !b.Load(args[1], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        bool result = false;
        if (!NativeGeneral3dDWithin(*a.Get(), *b.Get(), maxDist, chordTol, result, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultInt(result ? 1 : 0);
        }
};

struct Func_iModel_is_ogc final : ScalarFunction
{
    Func_iModel_is_ogc() : ScalarFunction("iModel_is_ogc", 1, DbValueType::IntegerVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard g(ctx, 0);
        if (!g.Load(args[0], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        bool isOgc = false;
        if (!NativeIsOgc(*g.Get(), isOgc, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultInt(isOgc ? 1 : 0);
        }
};

struct Func_iModel_entry_count final : ScalarFunction
{
    Func_iModel_entry_count() : ScalarFunction("iModel_entry_count", 1, DbValueType::IntegerVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard g(ctx, 0);
        if (!g.Load(args[0], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        size_t count = 0;
        if (!NativeEntryCount(*g.Get(), count, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultInt64(static_cast<int64_t>(count));
        }
};

struct Func_iModel_can_footprint final : ScalarFunction
{
    Func_iModel_can_footprint() : ScalarFunction("iModel_can_footprint", 1, DbValueType::IntegerVal) {}

    void _ComputeScalar(Context& ctx, int nArgs, DbValue* args) override
        {
        if (CheckInterrupted(ctx))
            return;
        if (args[0].IsNull())
            {
            ctx.SetResultNull();
            return;
            }
        Utf8String err;
        PreparedArgGuard g(ctx, 0);
        if (!g.Load(args[0], err))
            {
            SetOperationError(ctx, err);
            return;
            }
        bool canFootprint = false;
        if (!NativeCanFootprint(*g.Get(), canFootprint, MakeInterruptCheck(ctx), err))
            {
            SetOperationError(ctx, err);
            return;
            }
        ctx.SetResultInt(canFootprint ? 1 : 0);
        }
};

//=======================================================================================
// R-tree Match Functions: XY-only overlap and monotone 3D lower-bound distance score
//=======================================================================================
static bool IsExactNullRange(DRange3dCR r)
    {
    return r.low.x == DBL_MAX && r.low.y == DBL_MAX && r.low.z == DBL_MAX
        && r.high.x == -DBL_MAX && r.high.y == -DBL_MAX && r.high.z == -DBL_MAX;
    }

static bool ReadRTreeQueryBox(RTreeMatchFunction::QueryInfo const& info, DRange3dR outBox, bool& outIsNullRange)
    {
    outIsNullRange = false;
    if (info.m_nParam != 1 || info.m_args == nullptr || info.m_coords == nullptr)
        return false;
    if (info.m_args[0].GetValueType() != DbValueType::BlobVal
        || info.m_args[0].GetValueBytes() != static_cast<int>(sizeof(DRange3d)))
        return false;
    void const* blob = info.m_args[0].GetValueBlob();
    if (blob == nullptr)
        return false;
    std::memcpy(&outBox, blob, sizeof(DRange3d));
    if (IsExactNullRange(outBox))
        {
        outIsNullRange = true;
        return true;
        }
    return true;
    }

struct RTree_spatial_overlap_aabb_xy final : RTreeMatchFunction
{
    RTree_spatial_overlap_aabb_xy() : RTreeMatchFunction("iModel_spatial_overlap_aabb_xy", 1) {}

    int _TestRange(QueryInfo const& info) override
        {
        DRange3d queryBox;
        bool isNullRange = false;
        if (info.m_nCoord < 4 || !ReadRTreeQueryBox(info, queryBox, isNullRange))
            return BE_SQLITE_ERROR;

        info.m_within = Within::Outside;
        if (isNullRange)
            return BE_SQLITE_OK;

        if (!std::isfinite(queryBox.low.x) || !std::isfinite(queryBox.high.x)
            || !std::isfinite(queryBox.low.y) || !std::isfinite(queryBox.high.y)
            || queryBox.low.x > queryBox.high.x || queryBox.low.y > queryBox.high.y)
            return BE_SQLITE_ERROR;

        double const minX = info.m_coords[0];
        double const maxX = info.m_coords[1];
        double const minY = info.m_coords[2];
        double const maxY = info.m_coords[3];

        bool const passedTest = (info.m_parentWithin == Within::Inside)
            ? true
            : (queryBox.low.x <= maxX && queryBox.high.x >= minX
                && queryBox.low.y <= maxY && queryBox.high.y >= minY);
        if (!passedTest)
            return BE_SQLITE_OK;

        if (info.m_level > 0)
            {
            bool const containedXY = (info.m_parentWithin == Within::Inside)
                || (queryBox.low.x <= minX && queryBox.high.x >= maxX
                    && queryBox.low.y <= minY && queryBox.high.y >= maxY);
            info.m_score = info.m_level;
            info.m_within = containedXY ? Within::Inside : Within::Partly;
            }
        else
            {
            info.m_score = 0.0;
            info.m_within = Within::Partly;
            }
        return BE_SQLITE_OK;
        }
};

struct RTree_spatial_distance_aabb final : RTreeMatchFunction
{
    RTree_spatial_distance_aabb() : RTreeMatchFunction("iModel_spatial_distance_aabb", 1) {}

    int _TestRange(QueryInfo const& info) override
        {
        DRange3d queryBox;
        bool isNullRange = false;
        if (info.m_nCoord < 6 || !ReadRTreeQueryBox(info, queryBox, isNullRange))
            return BE_SQLITE_ERROR;

        if (isNullRange)
            {
            info.m_within = Within::Outside;
            return BE_SQLITE_OK;
            }

        if (!std::isfinite(queryBox.low.x) || !std::isfinite(queryBox.low.y) || !std::isfinite(queryBox.low.z)
            || !std::isfinite(queryBox.high.x) || !std::isfinite(queryBox.high.y) || !std::isfinite(queryBox.high.z)
            || queryBox.low.x > queryBox.high.x || queryBox.low.y > queryBox.high.y || queryBox.low.z > queryBox.high.z)
            return BE_SQLITE_ERROR;

        DRange3d const nodeRange = DRange3d::From(
            info.m_coords[0], info.m_coords[2], info.m_coords[4],
            info.m_coords[1], info.m_coords[3], info.m_coords[5]);

        // Child boxes are contained in parent boxes, so BoxDistance3d is a valid monotone
        // lower bound; SQLite pops its priority queue in nondecreasing m_score order.
        info.m_within = Within::Partly;
        info.m_score = BoxDistance3d(queryBox, nodeRange);
        return BE_SQLITE_OK;
        }
};

struct RTree_spatial_distance_aabb_xy final : RTreeMatchFunction
{
    RTree_spatial_distance_aabb_xy() : RTreeMatchFunction("iModel_spatial_distance_aabb_xy", 1) {}

    int _TestRange(QueryInfo const& info) override
        {
        DRange3d queryBox;
        bool isNullRange = false;
        if (info.m_nCoord < 4 || !ReadRTreeQueryBox(info, queryBox, isNullRange))
            return BE_SQLITE_ERROR;

        if (isNullRange)
            {
            info.m_within = Within::Outside;
            return BE_SQLITE_OK;
            }

        if (!std::isfinite(queryBox.low.x) || !std::isfinite(queryBox.high.x)
            || !std::isfinite(queryBox.low.y) || !std::isfinite(queryBox.high.y)
            || queryBox.low.x > queryBox.high.x || queryBox.low.y > queryBox.high.y)
            return BE_SQLITE_ERROR;

        DRange3d const nodeRange = DRange3d::From(
            info.m_coords[0], info.m_coords[2], 0.0,
            info.m_coords[1], info.m_coords[3], 0.0);

        info.m_within = Within::Partly;
        info.m_score = BoxDistance2d(queryBox, nodeRange);
        return BE_SQLITE_OK;
        }
};

struct RTree_spatial_ray_aabb final : RTreeMatchFunction
{
    RTree_spatial_ray_aabb() : RTreeMatchFunction("iModel_spatial_ray_aabb", 1) {}

    int _TestRange(QueryInfo const& info) override
        {
        if (info.m_nCoord < 6 || info.m_nParam != 1 || info.m_args == nullptr || info.m_coords == nullptr)
            return BE_SQLITE_ERROR;
        if (info.m_args[0].GetValueType() != DbValueType::BlobVal
            || info.m_args[0].GetValueBytes() != static_cast<int>(sizeof(RayAabbQuery)))
            return BE_SQLITE_ERROR;
        void const* blob = info.m_args[0].GetValueBlob();
        if (blob == nullptr)
            return BE_SQLITE_ERROR;

        RayAabbQuery q;
        std::memcpy(&q, blob, sizeof(q));
        if (!std::isfinite(q.m_origin.x) || !std::isfinite(q.m_origin.y) || !std::isfinite(q.m_origin.z)
            || !std::isfinite(q.m_target.x) || !std::isfinite(q.m_target.y) || !std::isfinite(q.m_target.z))
            return BE_SQLITE_ERROR;

        DRange3d const nodeRange = DRange3d::From(
            info.m_coords[0], info.m_coords[2], info.m_coords[4],
            info.m_coords[1], info.m_coords[3], info.m_coords[5]);

        double tMin = 0.0;
        if (!SegmentIntersectsAabb(q.m_origin, q.m_target, nodeRange, 1.0, tMin))
            {
            info.m_within = Within::Outside;
            return BE_SQLITE_OK;
            }

        // Child AABBs are contained in parent AABBs, so entry parameter tMin is monotone nondecreasing.
        info.m_within = Within::Partly;
        info.m_score = tMin;
        return BE_SQLITE_OK;
        }
};

struct RTree_spatial_corridor_aabb final : RTreeMatchFunction
{
    RTree_spatial_corridor_aabb() : RTreeMatchFunction("iModel_spatial_corridor_aabb", 1) {}

    int _TestRange(QueryInfo const& info) override
        {
        if (info.m_nCoord < 6 || info.m_nParam != 1 || info.m_args == nullptr || info.m_coords == nullptr)
            return BE_SQLITE_ERROR;
        if (info.m_args[0].GetValueType() != DbValueType::BlobVal)
            return BE_SQLITE_ERROR;
        int const blobLen = info.m_args[0].GetValueBytes();
        if (blobLen < static_cast<int>(sizeof(CorridorAabbHeader)))
            return BE_SQLITE_ERROR;
        Byte const* blob = static_cast<Byte const*>(info.m_args[0].GetValueBlob());
        if (blob == nullptr)
            return BE_SQLITE_ERROR;

        CorridorAabbHeader hdr;
        std::memcpy(&hdr, blob, sizeof(hdr));
        if (!std::isfinite(hdr.m_radius) || hdr.m_radius < 0.0)
            return BE_SQLITE_ERROR;
        size_t const expectedLen = sizeof(CorridorAabbHeader) + static_cast<size_t>(hdr.m_pointCount) * sizeof(DPoint3d);
        if (static_cast<size_t>(blobLen) != expectedLen)
            return BE_SQLITE_ERROR;

        DRange3d const nodeRange = DRange3d::From(
            info.m_coords[0], info.m_coords[2], info.m_coords[4],
            info.m_coords[1], info.m_coords[3], info.m_coords[5]);

        if (hdr.m_overallBox.IsNull() || BoxDistance3d(hdr.m_overallBox, nodeRange) > hdr.m_radius + Tolerance::Distance)
            {
            info.m_within = Within::Outside;
            return BE_SQLITE_OK;
            }

        if (hdr.m_pointCount >= 2)
            {
            DRange3d expanded = nodeRange;
            expanded.low.x -= hdr.m_radius;
            expanded.low.y -= hdr.m_radius;
            expanded.low.z -= hdr.m_radius;
            expanded.high.x += hdr.m_radius;
            expanded.high.y += hdr.m_radius;
            expanded.high.z += hdr.m_radius;

            Byte const* ptBase = blob + sizeof(CorridorAabbHeader);
            DPoint3d p0, p1;
            std::memcpy(&p0, ptBase, sizeof(DPoint3d));
            bool hit = false;
            double dummyT = 0.0;
            for (uint32_t i = 1; i < hdr.m_pointCount; ++i)
                {
                std::memcpy(&p1, ptBase + static_cast<size_t>(i) * sizeof(DPoint3d), sizeof(DPoint3d));
                if (SegmentIntersectsAabb(p0, p1, expanded, 1.0, dummyT))
                    {
                    hit = true;
                    break;
                    }
                p0 = p1;
                }
            if (!hit)
                {
                info.m_within = Within::Outside;
                return BE_SQLITE_OK;
                }
            }

        info.m_within = Within::Partly;
        info.m_score = (info.m_level > 0) ? static_cast<double>(info.m_level) : 0.0;
        return BE_SQLITE_OK;
        }
};

} // anonymous namespace

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
bvector<CapabilityEntry> const& GetCapabilities()
    {
    static bvector<CapabilityEntry> const s_caps =
        {
        // Virtual tables (GeomVLib)
        {"GeomVLib.ElementGeometry", "tvf", "(elementId)", "Lazy read-only element geometry metadata, cheap placement BBox, and on-demand IMGQ value.", "exact", "experimental"},
        {"GeomVLib.GeometryEntries", "tvf", "(elementId)", "Read-only stream entry iterator expanding PartInstance occurrences with EntryPath, NativeType, PartId, SubCategoryId, GeometryClass, Geometry, and IGeometry.", "exact", "experimental"},
        {"GeomVLib.Candidates3d",    "tvf", "(queryRangeOrGeometry, distance)", "Conservative XYZ overlap using spatial index boxes plus nonindexed elements, or placements in a non-spatial 3D model.", "conservative_broad_phase", "experimental"},
        {"GeomVLib.Candidates2d",    "tvf", "(queryRangeOrGeometry, distance)", "Conservative XY overlap ignoring Z, using spatial index boxes plus nonindexed elements, or model-local placements.", "conservative_broad_phase", "experimental"},
        {"GeomVLib.Nearest3d",       "tvf", "(queryGeometry, k [, excludeElementId [, modelId [, chordTolerance [, categoryId [, classFilter]]]]])", "Nearest-k in a 3D frame with optional pre-limit exclude/model/category/class filtering. Omitted or NULL chordTolerance uses exact OGC 3D distance; positive chordTolerance enables mixed geometry.", "exact_or_explicit_tolerance", "experimental"},
        {"GeomVLib.Nearest2d",       "tvf", "(queryGeometry, k [, excludeElementId [, modelId [, chordTolerance [, categoryId [, classFilter]]]]])", "Nearest-k in XY across spatial3d, model3d:<id>, or model2d:<id> frames with optional pre-limit exclude/model/category/class filtering. Omitted or NULL chordTolerance uses exact OGC 2D distance; positive chordTolerance enables mixed geometry.", "exact_or_explicit_tolerance", "experimental"},
        {"GeomVLib.RayHits",         "tvf", "(raySegment, chordTolerance [, maxHits [, excludeElementId [, modelId [, categoryId [, classFilter]]]]])", "3D ray intersection along a 2-point framed LINESTRING Z segment using ray-ordered R-tree pruning, returning earliest hit distance, fraction, and HitPoint per element.", "explicit_tolerance", "experimental"},
        {"GeomVLib.Corridor",        "tvf", "(centerlineGeometry, radius, chordTolerance [, excludeElementId [, modelId [, categoryId [, classFilter]]]])", "Discover 3D elements within radius of a continuous linear centerline using segment-chain R-tree pruning, returning 3D Distance, Station, and Fraction ordered along the alignment.", "explicit_tolerance", "experimental"},
        {"GeomVLib.Capabilities",    "tvf", "(kindFilter)", "Queryable capability matrix for registered geometry query functions, TVFs, and R-tree match functions (pass NULL or 'all', or filter by 'tvf'/'function'/'rtree_match').", "metadata", "experimental"},

        // OGC Construction & Interchange
        {"ST_GeomFromText",    "function", "(wkt [, srid])",     "Parse XY/XYZ WKT including top-level EMPTY. Collections cannot contain empty or nested collection members.", "exact", "experimental"},
        {"ST_GeomFromWKB",     "function", "(wkb [, srid])",     "Parse XY/XYZ ISO WKB or EWKB including top-level EMPTY. Collections cannot contain empty or nested collection members.", "exact", "experimental"},
        {"ST_GeomFromGeoJSON", "function", "(geojson [, srid])", "Parse RFC 7946 XY/XYZ GeoJSON Geometry object (default SRID 4326).", "exact", "experimental"},
        {"ST_AsText",          "function", "(geom)",             "Export supported OGC geometry value to WKT (errors on non-OGC native geometry).", "exact", "experimental"},
        {"ST_AsBinary",        "function", "(geom)",             "Export supported OGC geometry value to ISO WKB (errors on non-OGC native geometry).", "exact", "experimental"},
        {"ST_AsGeoJSON",       "function", "(geom)",             "Export supported OGC geometry value to RFC 7946 GeoJSON (errors on non-OGC native geometry).", "exact", "experimental"},
        {"ST_GeometryType",    "function", "(geom)",             "PostGIS-style OGC geometry type name (e.g. ST_Point, ST_Polygon).", "metadata", "experimental"},
        {"ST_CoordDim",        "function", "(geom)",             "Coordinate dimension (2 or 3).", "metadata", "experimental"},
        {"ST_SRID",            "function", "(geom)",             "Associated SRID metadata (independent of iModel frame identity).", "metadata", "experimental"},
        {"ST_IsEmpty",         "function", "(geom)",             "Returns 1 if geometry is EMPTY, 0 otherwise.", "metadata", "experimental"},

        // 2D OGC Predicates, Metrics, Set Operations, Linear Referencing & CRS Transform
        {"ST_Intersects",           "function", "(geomA, geomB)",                     "Strict 2D XY OGC intersection predicate (ignores Z).", "exact", "experimental"},
        {"ST_Contains",             "function", "(geomA, geomB)",                     "Strict 2D XY OGC containment predicate (distinguishes boundaries and holes).", "exact", "experimental"},
        {"ST_Within",               "function", "(geomA, geomB)",                     "Strict 2D XY OGC within predicate (equivalent to ST_Contains(geomB, geomA)).", "exact", "experimental"},
        {"ST_DWithin",              "function", "(geomA, geomB, distance)",           "Strict 2D XY distance threshold predicate (distance <= threshold).", "exact", "experimental"},
        {"ST_Distance",             "function", "(geomA, geomB)",                     "Strict 2D XY Euclidean distance (NULL if either input is EMPTY).", "exact", "experimental"},
        {"ST_Length",               "function", "(geom)",                             "Strict 2D XY length of linear OGC geometries (0 for non-linear).", "exact", "experimental"},
        {"ST_Area",                 "function", "(geom)",                             "Strict 2D XY projected area of polygonal OGC geometries (0 for non-areal).", "exact", "experimental"},
        {"ST_Centroid",             "function", "(geom)",                             "Strict 2D XY OGC centroid (highest dimension wins: area-weighted Polygon > length-weighted LineString > Point average; POINT EMPTY for empty).", "exact", "experimental"},
        {"ST_ConvexHull",           "function", "(geom)",                             "Strict 2D XY OGC convex hull (Polygon, LineString for collinear points, Point for single point, or GEOMETRYCOLLECTION EMPTY).", "exact", "experimental"},
        {"ST_Intersection",         "function", "(geomA, geomB)",                     "Strict 2D XY OGC set intersection returning exact shared areas, lines, or points.", "exact", "experimental"},
        {"ST_Difference",           "function", "(geomA, geomB)",                     "Strict 2D XY OGC set difference (geomA minus geomB).", "exact", "experimental"},
        {"ST_Union",                "function", "(geomA, geomB)",                     "Strict 2D XY OGC set union of two geometries.", "exact", "experimental"},
        {"ST_Buffer",               "function", "(geom, distance [, chordTolerance])","2D XY buffer with rounded caps and joins (supports positive expansion and negative polygon erosion; explicit or default chordTolerance).", "explicit_tolerance", "experimental"},
        {"ST_LineLocatePoint",      "function", "(line, point)",                      "Fraction in [0, 1] along a 2D OGC LineString closest to a Point.", "exact", "experimental"},
        {"ST_LineInterpolatePoint", "function", "(line, fraction)",                   "Interpolate a Point at fraction in [0, 1] along an OGC LineString (preserves Z for 3D lines).", "exact", "experimental"},
        {"ST_Transform",            "function", "(geom, targetSridOrFrame)",          "Reproject OGC geometry between EPSG SRIDs or between an EPSG SRID and the iModel 'spatial3d' GCS frame.", "exact", "experimental"},

        // 3D OGC Predicates & Metrics
        {"ST_3DIntersects",  "function", "(geomA, geomB)",           "True 3D XYZ intersection predicate (rejects mixed 2D/3D missing Z).", "exact", "experimental"},
        {"ST_3DDWithin",     "function", "(geomA, geomB, distance)", "True 3D XYZ distance threshold predicate.", "exact", "experimental"},
        {"ST_3DDistance",    "function", "(geomA, geomB)",           "True 3D XYZ Euclidean distance (NULL if either input is EMPTY).", "exact", "experimental"},
        {"ST_3DLength",      "function", "(geom)",                   "True 3D XYZ length of linear geometries.", "exact", "experimental"},

        // Explicit iModel frame, conversion, and engineering solid extensions
        {"iModel_in_frame",        "function", "(ogcGeom, frameId)",                         "Associate an unframed or matching-frame geometry with an iModel frameId (no reprojection).", "exact", "experimental"},
        {"iModel_to_ogc",          "function", "(geom, representation [, chordTolerance])",  "Explicit conversion to OGC ('exact'/'lossless', 'linearize', or 'footprint').", "explicit_tolerance", "experimental"},
        {"iModel_footprint",       "function", "(geom [, chordTolerance])",                  "Explicit 2D XY occupied-area footprint polygon/multipolygon preserving holes.", "explicit_tolerance", "experimental"},
        {"iModel_tessellate",      "function", "(geom, chordTolerance)",                     "Explicit boundary tessellation of solids, surfaces, or BReps into Polyface meshes.", "explicit_tolerance", "experimental"},
        {"iModel_is_solid",        "function", "(geom [, mode])",                            "Returns 1 iff value represents valid closed solid(s) for the requested mode ('any' default, 'exact' polyhedral for iModel_solid_*, or 'volume' single solid for iModel_volume).", "exact", "experimental"},
        {"iModel_is_ogc",          "function", "(geom)",                                     "Returns 1 iff value is empty or all resolved entries are lossless OGC primitives (Point, MultiPoint, LineString, Polygon).", "exact", "experimental"},
        {"iModel_entry_count",     "function", "(geom)",                                     "Returns the number of resolved geometry entries after GeometryPart expansion (0 for empty).", "metadata", "experimental"},
        {"iModel_can_footprint",   "function", "(geom)",                                     "Returns 1 iff value is empty or all resolved entries support iModel_footprint (solids, meshes, surfaces, BReps, areal curves/polygons).", "exact", "experimental"},
        {"iModel_volume",          "function", "(geom)",                                     "Strict closed-solid volume for a single validated solid (errors on open meshes or multi-solid unions).", "exact", "experimental"},
        {"iModel_surface_area",    "function", "(geom)",                                     "True 3D surface area of a single solid, mesh, surface, or closed planar region entry (solid closure not required; errors on multi-entry values).", "exact", "experimental"},
        {"iModel_solid_intersects","function", "(geomA, geomB)",                             "Strict occupied-solid intersection including touching and containment.", "exact", "experimental"},
        {"iModel_solid_distance",  "function", "(geomA, geomB)",                             "Strict occupied-solid distance (0 when overlapping, touching, or contained).", "exact", "experimental"},
        {"iModel_solid_dwithin",   "function", "(geomA, geomB, clearance)",                  "Strict occupied-solid clearance check (solid distance <= clearance).", "exact", "experimental"},
        {"iModel_3d_intersects",   "function", "(geomA, geomB, chordTolerance)",             "Mixed-geometry 3D intersection (closed solids, open surfaces/meshes, and curves) with explicit chordTolerance.", "explicit_tolerance", "experimental"},
        {"iModel_3d_distance",     "function", "(geomA, geomB, chordTolerance)",             "Mixed-geometry 3D distance across closed solids, open surfaces/meshes, and curves with explicit chordTolerance (NULL if empty or non-mathematical).", "explicit_tolerance", "experimental"},
        {"iModel_3d_dwithin",      "function", "(geomA, geomB, clearance, chordTolerance)",  "Mixed-geometry 3D clearance check (3D distance <= clearance) with explicit chordTolerance.", "explicit_tolerance", "experimental"},

        {"iModel_3d_contains", "function", "(outerSolid, innerSolid)", "Boundary-inclusive containment of two convex polyhedral solids.", "exact", "experimental"},
        {"iModel_3d_within", "function", "(innerSolid, outerSolid)", "Inverse of iModel_3d_contains for convex polyhedral solids.", "exact", "experimental"},
        {"iModel_3d_penetration_depth", "function", "(solidA, solidB)", "Minimum translation to separate convex polyhedral solids; zero for contact or separation.", "exact", "experimental"},
        {"iModel_3d_closest_points", "function", "(solidA, solidB)", "Shortest XYZ segment from convex polyhedral solid A to B; coincident endpoints on overlap.", "exact", "experimental"},

        // R-tree Match Functions
        {"iModel_spatial_overlap_aabb_xy",  "rtree_match", "(bbox)",         "XY-only R-tree broad-phase overlap ignoring Z.", "conservative_broad_phase", "experimental"},
        {"iModel_spatial_distance_aabb",    "rtree_match", "(bbox)",         "Monotone 3D lower-bound distance scorer for best-first R-tree nearest search.", "conservative_broad_phase", "experimental"},
        {"iModel_spatial_distance_aabb_xy", "rtree_match", "(bbox)",         "Monotone 2D XY lower-bound distance scorer for best-first R-tree nearest search.", "conservative_broad_phase", "experimental"},
        {"iModel_spatial_ray_aabb",         "rtree_match", "(raySegment)",   "Monotone ray-entry-parameter R-tree traversal and pruning for 3D ray casting.", "conservative_broad_phase", "experimental"},
        {"iModel_spatial_corridor_aabb",    "rtree_match", "(corridorBlob)", "Segment-chain inflated-AABB R-tree broad-phase pruning along a 3D centerline.", "conservative_broad_phase", "experimental"},
        };
    return s_caps;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void RegisterGeometryQueryExtensions(BeSQLite::EC::ECDbR db)
    {
    static DbFunction* s_stFuncs[] =
        {
        new Func_ST_GeomFromText(1),
        new Func_ST_GeomFromText(2),
        new Func_ST_GeomFromWKB(1),
        new Func_ST_GeomFromWKB(2),
        new Func_ST_GeomFromGeoJSON(1),
        new Func_ST_GeomFromGeoJSON(2),
        new Func_ST_AsText(),
        new Func_ST_AsBinary(),
        new Func_ST_AsGeoJSON(),
        new Func_ST_GeometryType(),
        new Func_ST_CoordDim(),
        new Func_ST_SRID(),
        new Func_ST_IsEmpty(),
        new Func_ST_Intersects(),
        new Func_ST_Contains(),
        new Func_ST_Within(),
        new Func_ST_DWithin(),
        new Func_ST_Distance(),
        new Func_ST_Length(),
        new Func_ST_Area(),
        new Func_ST_Centroid(),
        new Func_ST_ConvexHull(),
        new Func_ST_LineLocatePoint(),
        new Func_ST_LineInterpolatePoint(),
        new Func_ST_Intersection(),
        new Func_ST_Difference(),
        new Func_ST_Union(),
        new Func_ST_Buffer(2),
        new Func_ST_Buffer(3),
        new Func_ST_3DIntersects(),
        new Func_ST_3DDWithin(),
        new Func_ST_3DDistance(),
        new Func_ST_3DLength(),
        };

    static DbFunction* s_imodelGeomFuncs[] =
        {
        new Func_iModel_in_frame(),
        new Func_iModel_to_ogc(2),
        new Func_iModel_to_ogc(3),
        new Func_iModel_footprint(1),
        new Func_iModel_footprint(2),
        new Func_iModel_tessellate(),
        new Func_iModel_is_solid(1),
        new Func_iModel_is_solid(2),
        new Func_iModel_is_ogc(),
        new Func_iModel_entry_count(),
        new Func_iModel_can_footprint(),
        new Func_iModel_volume(),
        new Func_iModel_surface_area(),
        new Func_iModel_solid_intersects(),
        new Func_iModel_solid_distance(),
        new Func_iModel_solid_dwithin(),
        new Func_iModel_3d_intersects(),
        new Func_iModel_3d_distance(),
        new Func_iModel_3d_dwithin(),
        new ConvexPairFunction("iModel_3d_contains", ConvexOperation::Contains),
        new ConvexPairFunction("iModel_3d_within", ConvexOperation::Within),
        new ConvexPairFunction("iModel_3d_penetration_depth", ConvexOperation::PenetrationDepth),
        new ConvexPairFunction("iModel_3d_closest_points", ConvexOperation::ClosestPoints),
        };

    static RTreeMatchFunction* s_matchFuncs[] =
        {
        new RTree_spatial_overlap_aabb_xy(),
        new RTree_spatial_distance_aabb(),
        new RTree_spatial_distance_aabb_xy(),
        new RTree_spatial_ray_aabb(),
        new RTree_spatial_corridor_aabb(),
        };

    auto& ecsqlConfig = db.GetECSqlConfig();
    auto& expFuncs = ecsqlConfig.GetExperimentalFunctions();

    for (DbFunction* func : s_stFuncs)
        {
        db.AddFunction(*func);
        expFuncs.Add(func->GetName());
        }

    auto* dbFuncData = static_cast<GeometryQueryDbFunctionsAppData*>(db.FindAppData(GeometryQueryDbFunctionsAppData::GetKey()).get());
    if (dbFuncData == nullptr)
        {
        dbFuncData = new GeometryQueryDbFunctionsAppData(db);
        db.AddAppData(GeometryQueryDbFunctionsAppData::GetKey(), dbFuncData);
        }
    db.AddFunction(*dbFuncData->m_transformFunc);
    expFuncs.Add(dbFuncData->m_transformFunc->GetName());

    for (DbFunction* func : s_imodelGeomFuncs)
        {
        db.AddFunction(*func);
        expFuncs.Add(func->GetName());
        }

    for (RTreeMatchFunction* matchFunc : s_matchFuncs)
        {
        db.AddRTreeMatchFunction(*matchFunc);
        expFuncs.Add(matchFunc->GetName());
        }

    DbResult const vtabRc = RegisterGeometryQueryVTabs(db);
    if (vtabRc == BE_SQLITE_OK)
        ecsqlConfig.GetExperimentalVirtualSchemas().Add("GeomVLib");
    else
        LOG.errorv("One or more GeomVLib virtual table modules failed to register (DbResult=%d).", static_cast<int>(vtabRc));
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void RegisterGeometryQueryConcurrentQueryHooks(BeSQLite::EC::ECDbR primaryDb)
    {
    BeSQLite::EC::ConcurrentQueryMgr::ExtensionHooks hooks;
    hooks.m_key = "DgnPlatform.GeometryQuery";
    hooks.m_onConnectionOpened = [](BeSQLite::EC::ECDbR conn, BeSQLite::EC::ConcurrentQueryMgr::ConnectionRole role)
        {
        if (role == BeSQLite::EC::ConcurrentQueryMgr::ConnectionRole::Observer)
            return;
        RegisterGeometryQueryExtensions(conn);
        };
    hooks.m_createWorkerContext = []() -> std::shared_ptr<void>
        {
        return CreateGeometryQueryWorkerContext();
        };
    BeSQLite::EC::ConcurrentQueryMgr::RegisterExtensionHooks(primaryDb, std::move(hooks));
    }

} // namespace GeometryQuery

END_BENTLEY_DGN_NAMESPACE
